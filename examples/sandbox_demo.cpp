/*
 * SAGE M12 Unified Reference Sandbox (sage_sandbox_demo).
 *
 * Brings together every SAGE subsystem (M0-M12) in one playable coastal-city slice:
 *   - M4/M5 : PBR 3D Renderer + Volumetric Sky & Dynamic Weather (1-5)
 *   - M6    : Pacejka Raycast Vehicle (WASD drive, Space drift -> smoke + skid decals)
 *   - M10   : Ambient City Block Pedestrians & Signaled Lane Traffic
 *   - M11   : Cooperative Script Fiber, Single-Draw GPU HUD Radar/Inspector & SAGEBIN1 Checkpoints
 *   - M12   : Compute/Instanced Particles (rain, tire smoke, sparks, splashes), Projected Decals,
 *             Buoyant Multi-Wave Water Basin (floating crates), & Pre-Fractured Rigid-Body Destruction!
 *
 * Controls:
 *   W/A/S/D or Arrows : Drive vehicle & smash breakable barriers
 *   Space             : Handbrake drift (tire smoke + skid decals)
 *   X                 : Detonate next intact pre-fractured barrier
 *   1..5              : Weather presets (Clear -> Thunderstorm rain & choppy waves)
 *   F5 / F9           : Save / Reload deterministic SAGEBIN1 checkpoint
 *   F1 / T / Esc      : Toggle Dev Inspector / ACES-AgX / Quit
 */
#include "sage/sage_ai.h"
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_script.h"
#include "sage/sage_seq.h"
#include "sage/sage_sky.h"
#include "sage/sage_ui.h"
#include "sage/sage_vehicle.h"
#include "sage/sage_vfx.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

static void quat_rot(const float q[4], const float v[3], float out[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

static const char* kSandboxScript =
    "let smashed = 0;\n"
    "fn sandbox_loop() {\n"
    "    hud_status(\"SANDBOX: DRIVE THROUGH BARRIERS [WASD / SPACE DRIFT]\");\n"
    "    wait_event(\"prop_fractured\");\n"
    "    smashed = smashed + 1;\n"
    "    hud_status(\"BARRIER SHATTERED! [1-5 WEATHER / X DETONATE]\");\n"
    "}\n";

struct SandboxState {
    const char* pack_dir;
    int bench_autopilot;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageVehicle* vehicle;
    SageNavMesh* nav;
    SageAiWorld* ai;
    SageVfxWorld* vfx;
    SageScriptVm* vm;
    SageUiContext* ui;
    SageSequencer* seq;
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;
    SagePlatform* platform;
    SageShaderAssetView sh_ui_vs, sh_ui_fs, sh_vfx_comp;
    int ui_gpu_inited;

    SageMesh3D m_unit_box;
    SageEntity car_entity;
    SageEntity ground_entity;
    SageEntity buoy_crates[3];
    uint32_t prop_ids[3];

    SageUiId ui_panel, ui_title, ui_status, ui_radar;
    char status_text[96];

    float cam_pos[3];
    float sim_time;
    int bench_stage;
    int show_inspector;
    SageTonemapMode tonemap;
    int prev_keys[10];
    uint64_t frames_rendered;
    uint8_t* ck_bytes;
    size_t ck_size;
    uint32_t ck_saves, ck_loads;
};

static SageScriptValue nat_hud_status(SageScriptVm*, uint32_t argc, const SageScriptValue* argv, void* ud) {
    SandboxState* st = static_cast<SandboxState*>(ud);
    if (argc >= 1u && argv[0].type == SAGE_SCRIPT_VAL_STRING) {
        std::snprintf(st->status_text, sizeof(st->status_text), "%s", argv[0].str);
        sage_ui_set_text(st->ui, st->ui_status, st->status_text);
    }
    return sage_script_nil();
}

static void submit_box(SageRender3D* r3d, SageMesh3D mesh,
                       float cx, float cy, float cz,
                       float sx, float sy, float sz,
                       const float* rot_xyzw,
                       float r, float g, float b,
                       float metallic, float roughness,
                       int casts_shadow) {
    SageTransform tf;
    sage_transform_identity(&tf);
    tf.position_m[0] = cx; tf.position_m[1] = cy; tf.position_m[2] = cz;
    tf.scale[0] = sx; tf.scale[1] = sy; tf.scale[2] = sz;
    if (rot_xyzw) memcpy(tf.rotation_xyzw, rot_xyzw, sizeof(float) * 4u);
    SageMaterial3D mat = sage_r3d_material_default();
    mat.base_color[0] = r; mat.base_color[1] = g; mat.base_color[2] = b;
    mat.metallic = metallic; mat.roughness = roughness;
    (void)sage_r3d_submit_mesh(r3d, mesh, &tf, &mat, casts_shadow);
}

static void submit_sandbox_scene(SandboxState* st, SageApp* app) {
    SageWorld* world = sage_app_world(app);
    const SageTransform* car_tf = sage_ecs_transform_get(world, st->car_entity);
    SageCamera3D cam = sage_r3d_camera_default();
    if (car_tf) {
        const float back[3] = { 0.0f, 5.2f, 12.5f };
        float off[3];
        quat_rot(car_tf->rotation_xyzw, back, off);
        for (int k = 0; k < 3; ++k) {
            float tgt = car_tf->position_m[k] + off[k];
            st->cam_pos[k] += (tgt - st->cam_pos[k]) * 0.14f;
        }
        memcpy(cam.position, st->cam_pos, sizeof(float) * 3u);
        cam.target[0] = car_tf->position_m[0];
        cam.target[1] = car_tf->position_m[1] + 1.2f;
        cam.target[2] = car_tf->position_m[2] - 6.0f;
        cam.fov_y_degrees = 58.0f;
        cam.far_plane = 400.0f;
    }

    SageSunLight3D sun;
    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 50.0f;
    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = st->tonemap;
    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    const SageWeatherState* ws = sage_sky_state(st->sky);
    const float wet = ws ? ws->wetness : 0.0f;

    /* Ground slab + asphalt road + corner buildings */
    submit_box(st->r3d, st->m_unit_box, 0.0f, -0.5f, 10.0f, 80.0f, 1.0f, 56.0f,
               NULL, 0.44f, 0.46f, 0.48f, 0.0f, 0.88f - 0.35f * wet, 0);
    submit_box(st->r3d, st->m_unit_box, 0.0f, -0.02f, 10.0f, 14.0f, 0.08f, 56.0f,
               NULL, 0.16f, 0.17f, 0.19f, 0.05f, 0.85f - 0.58f * wet, 0);
    submit_box(st->r3d, st->m_unit_box, -22.0f, 6.0f, 18.0f, 18.0f, 12.0f, 18.0f,
               NULL, 0.58f, 0.50f, 0.44f, 0.08f, 0.78f, 1);
    submit_box(st->r3d, st->m_unit_box,  22.0f, 7.0f, 18.0f, 18.0f, 14.0f, 18.0f,
               NULL, 0.45f, 0.52f, 0.60f, 0.20f, 0.55f, 1);

    /* Player vehicle */
    if (car_tf) {
        submit_box(st->r3d, st->m_unit_box,
                   car_tf->position_m[0], car_tf->position_m[1], car_tf->position_m[2],
                   1.90f, 0.72f, 4.20f, car_tf->rotation_xyzw,
                   0.92f, 0.24f, 0.16f, 0.65f, 0.24f, 1);
    }

    /* Buoyant floating crates in coastal water basin */
    for (int i = 0; i < 3; ++i) {
        const SageTransform* btf = sage_ecs_transform_get(world, st->buoy_crates[i]);
        if (!btf) continue;
        submit_box(st->r3d, st->m_unit_box,
                   btf->position_m[0], btf->position_m[1], btf->position_m[2],
                   1.4f, 1.0f, 1.4f, btf->rotation_xyzw,
                   0.78f, 0.52f, 0.22f, 0.05f, 0.72f, 1);
    }

    /* M10 ambient traffic & pedestrians */
    for (uint32_t c = 0u; c < sage_ai_traffic_count(st->ai); ++c) {
        const SageTrafficCar* car = sage_ai_traffic_at(st->ai, c);
        if (!car || !car->active) continue;
        float q[4] = { 0.0f, std::sin(0.5f * car->yaw_rad), 0.0f, std::cos(0.5f * car->yaw_rad) };
        submit_box(st->r3d, st->m_unit_box, car->pos[0], 0.55f, car->pos[2],
                   1.85f, 0.70f, 4.0f, q, car->color_rgb[0], car->color_rgb[1], car->color_rgb[2], 0.55f, 0.3f, 1);
    }

    /* M12 VFX: animated buoyant water, projected decals, intact/fractured shards & particles */
    sage_vfx_submit_render3d(st->vfx, world, st->r3d, st->m_unit_box);
}

extern "C" SageResult sb_ui_overlay(SageGpuDevice* gpu, SageGpuRenderPass pass,
                                    int32_t w, int32_t h, void* ud) {
    SandboxState* st = static_cast<SandboxState*>(ud);
    if (!st || !st->ui) return SAGE_OK;
    if (!st->ui_gpu_inited &&
        sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK) {
        st->ui_gpu_inited = 1;
    }
    if (st->ui_gpu_inited) return sage_ui_render_gpu(st->ui, gpu, w, h);
    return SAGE_OK;
}

extern "C" SageResult sb_gpu_render(SageApp* app, SageGpuDevice*, int32_t w, int32_t h, float, void* ud) {
    SandboxState* st = static_cast<SandboxState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_sandbox_scene(st, app);
    SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
    }
    return r;
}

extern "C" void sb_ink_blit(float out_rgba[4], float fx, float fy,
                            float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const SandboxState* st = static_cast<const SandboxState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.45f; out_rgba[1] = 0.60f; out_rgba[2] = 0.78f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((fx / (rx > 0.0f ? rx : 1.0f)) * (float)st->ink_w);
    int sy = (int)((1.0f - (fy / (ry > 0.0f ? ry : 1.0f))) * (float)st->ink_h);
    if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
    if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
    const uint8_t* px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
    out_rgba[0] = px[0] * (1.0f / 255.0f); out_rgba[1] = px[1] * (1.0f / 255.0f);
    out_rgba[2] = px[2] * (1.0f / 255.0f); out_rgba[3] = 1.0f;
}

extern "C" void sb_frame(SageApp* app, float dt, void* ud) {
    SandboxState* st = static_cast<SandboxState*>(ud);
    const SageInput* in = sage_app_input(app);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageVehicleInput vin = {};

    st->sim_time += dt;
    if (st->bench_autopilot) {
        vin.throttle = 1.0f;
        if (st->sim_time > 0.9f && st->sim_time < 1.35f) {
            vin.handbrake = 1.0f;
            vin.steer = 0.75f;
        }
        if (st->bench_stage == 0 && st->sim_time > 0.55f) {
            st->bench_stage = 1;
            sage_sky_set_weather(st->sky, SAGE_WEATHER_THUNDERSTORM);
        }
        if (st->bench_stage == 1 && st->sim_time > 1.1f) {
            st->bench_stage = 2;
            float bp[3] = { 0.0f, 1.0f, -6.0f };
            if (sage_vfx_fracture_trigger(st->vfx, world, phys, st->prop_ids[0], bp, 650.0f) == SAGE_OK) {
                sage_script_post_event(st->vm, "prop_fractured");
            }
        }
    } else if (in) {
        if (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP))    vin.throttle = 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_S) || sage_input_key_down(in, SAGE_KEY_DOWN))  vin.brake = 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT))  vin.steer -= 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT)) vin.steer += 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_SPACE)) vin.handbrake = 1.0f;

        int kx = sage_input_key_down(in, SAGE_KEY_X);
        int kf1 = sage_input_key_down(in, SAGE_KEY_F1);
        int kt = sage_input_key_down(in, SAGE_KEY_T);
        if (kx && !st->prev_keys[0]) {
            for (int i = 0; i < 3; ++i) {
                if (sage_vfx_fracture_trigger(st->vfx, world, phys, st->prop_ids[i], NULL, 700.0f) == SAGE_OK) {
                    sage_script_post_event(st->vm, "prop_fractured");
                    break;
                }
            }
        }
        if (kf1 && !st->prev_keys[1]) st->show_inspector = !st->show_inspector;
        if (kt && !st->prev_keys[2]) st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        st->prev_keys[0] = kx; st->prev_keys[1] = kf1; st->prev_keys[2] = kt;

        const SageKey wkeys[5] = { SAGE_KEY_1, SAGE_KEY_2, SAGE_KEY_3, SAGE_KEY_4, SAGE_KEY_5 };
        const SageWeatherPreset wpres[5] = {
            SAGE_WEATHER_CLEAR, SAGE_WEATHER_PARTLY_CLOUDY, SAGE_WEATHER_OVERCAST,
            SAGE_WEATHER_RAIN, SAGE_WEATHER_THUNDERSTORM
        };
        for (int i = 0; i < 5; ++i) {
            int down = sage_input_key_down(in, wkeys[i]);
            if (down && !st->prev_keys[3 + i]) sage_sky_set_weather(st->sky, wpres[i]);
            st->prev_keys[3 + i] = down;
        }
    }

    sage_sky_update(st->sky, dt);
    sage_vehicle_step(st->vehicle, world, phys, st->sky, &vin, dt);

    /* Emit tire smoke & skid decals when drifting/handbraking */
    const SageTransform* car_tf = sage_ecs_transform_get(world, st->car_entity);
    float focus[3] = { 0.0f, 0.0f, 0.0f };
    if (car_tf) {
        memcpy(focus, car_tf->position_m, sizeof(float) * 3u);
        float lv[3] = { 0 }, av[3] = { 0 };
        (void)sage_phys_body_get_velocity(phys, st->car_entity, lv, av);
        float spd = std::sqrt(lv[0]*lv[0] + lv[2]*lv[2]);
        if ((vin.handbrake > 0.5f && spd > 2.0f) || (std::fabs(vin.steer) > 0.6f && spd > 6.0f)) {
            float wpos[3] = { car_tf->position_m[0], 0.05f, car_tf->position_m[2] };
            sage_vfx_emit_tire_smoke(st->vfx, wpos, lv, 0.85f);
            float yaw = std::atan2(lv[0], lv[2]);
            sage_vfx_add_decal(st->vfx, SAGE_DECAL_SKID, wpos, yaw, 0.35f, 1.1f, NULL, 16.0f);
        }
    }

    /* Drain physics contacts -> sparks, impact decals & rigid-body fracture! */
    SageContactEvent contacts[32];
    int32_t nc = sage_phys_contacts_poll(phys, contacts, 32);
    if (nc > 0) {
        uint32_t frac = sage_vfx_ingest_contacts(st->vfx, world, phys, contacts, (uint32_t)nc);
        if (frac > 0u) sage_script_post_event(st->vm, "prop_fractured");
    }

    /* Apply Archimedes buoyancy to floating crates in the coastal basin */
    for (int i = 0; i < 3; ++i) {
        (void)sage_vfx_apply_buoyancy(st->vfx, world, phys, st->buoy_crates[i], 1.8f, dt);
    }

    sage_vfx_update(st->vfx, focus, st->sky, dt);
    sage_ai_update(st->ai, focus, phys, st->sky, NULL, dt);
    sage_script_tick(st->vm, dt);

    /* Update HUD radar & dev inspector */
    int32_t vw = 960, vh = 540; float scale = 1.0f;
    sage_platform_output_size(st->platform, &vw, &vh, &scale);
    if (!sage_app_gpu(app)) { vw = st->ink_w; vh = st->ink_h; }
    sage_ui_set_rect(st->ui, st->ui_radar, { 14.0f, (float)vh - 134.0f, 120.0f, 120.0f });
    sage_ui_radar_set_player(st->ui, st->ui_radar, focus[0], focus[2], 0.0f);
    sage_ui_radar_clear_blips(st->ui, st->ui_radar);
    for (int i = 0; i < 3; ++i) {
        const SageTransform* btf = sage_ecs_transform_get(world, st->buoy_crates[i]);
        if (btf) {
            SageUiRadarBlip bb = { btf->position_m[0], btf->position_m[2], { 0.25f, 0.78f, 0.98f, 1.0f }, 5.0f, 0 };
            sage_ui_radar_add_blip(st->ui, st->ui_radar, &bb);
        }
    }

    SageVfxStats vst; SageAiStats ast; SageScriptStats sst;
    sage_vfx_get_stats(st->vfx, &vst);
    sage_ai_get_stats(st->ai, &ast);
    sage_script_get_stats(st->vm, &sst);
    SageUiDebugMetrics dm = {};
    dm.fps = dt > 1e-4f ? (1.0f / dt) : 60.0f;
    dm.frame_ms = dt * 1000.0f;
    dm.active_fibers = sst.active_fibers;
    dm.active_peds = ast.active_peds;
    dm.active_traffic = ast.active_traffic;
    std::snprintf(dm.status_line, sizeof(dm.status_line), "P:%u D:%u SHARDS:%u",
                  vst.active_particles, vst.active_decals, vst.active_shards);
    sage_ui_set_debug_inspector(st->ui, st->show_inspector, &dm);
    sage_ui_update(st->ui, in, vw, vh, dt);

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_sandbox_scene(st, app);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_ui_rasterize_rgba8(st->ui, st->ink_readback, st->ink_w, st->ink_h, st->ink_w * 4);
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult sb_init(SageApp* app, void* ud) {
    SandboxState* st = static_cast<SandboxState*>(ud);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageGpuDevice* gpu = sage_app_gpu(app);
    st->platform = sage_app_platform(app);
    st->show_inspector = 1;
    st->tonemap = SAGE_TONEMAP_ACES;

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 15.5f;
    scfg.initial_preset = SAGE_WEATHER_PARTLY_CLOUDY;
    st->sky = sage_sky_create(&scfg, NULL);

    static const char* kNames[12] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag",
        "shaders/sky_vol.vert",    "shaders/sky_vol.frag",
        "shaders/sky_comp.vert",   "shaders/sky_comp.frag"
    };
    SageRender3DShaders sh = {};
    SageShaderAssetView* dst[12] = {
        &sh.shadow_vs,  &sh.shadow_fs,  &sh.pbr_vs,      &sh.pbr_fs,
        &sh.debug_vs,   &sh.debug_fs,   &sh.post_vs,     &sh.post_fs,
        &sh.sky_vol_vs, &sh.sky_vol_fs, &sh.sky_comp_vs, &sh.sky_comp_fs
    };
    for (int i = 0; i < 12; ++i) {
        SageAssetHandle h = 0u;
        if (sage_asset_load(st->assets, kNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) return SAGE_ERR_NOT_FOUND;
    }
    SageAssetHandle hui_vs = 0u, hui_fs = 0u, hvfx_c = 0u;
    if (sage_asset_load(st->assets, "shaders/ui.vert", SAGE_ASSET_SHADER, &hui_vs) != SAGE_OK ||
        sage_asset_get_shader(st->assets, hui_vs, &st->sh_ui_vs) != SAGE_OK ||
        sage_asset_load(st->assets, "shaders/ui.frag", SAGE_ASSET_SHADER, &hui_fs) != SAGE_OK ||
        sage_asset_get_shader(st->assets, hui_fs, &st->sh_ui_fs) != SAGE_OK) return SAGE_ERR_NOT_FOUND;
    if (sage_asset_load(st->assets, "shaders/vfx_particles.comp", SAGE_ASSET_SHADER, &hvfx_c) == SAGE_OK) {
        (void)sage_asset_get_shader(st->assets, hvfx_c, &st->sh_vfx_comp);
    }

    int32_t out_w = 960, out_h = 540; float scale = 1.0f;
    sage_platform_output_size(st->platform, &out_w, &out_h, &scale);
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = out_w > 0 ? out_w : 960; rcfg.height = out_h > 0 ? out_h : 540;
    rcfg.shadow_map_size = 1024; rcfg.enable_shadows = 1; rcfg.enable_hdr_post = 1;

    SageGpuDevice* r3d_gpu = gpu;
    if (!r3d_gpu) {
        SageGpuDeviceConfig icfg = sage_gpu_device_config_default();
        icfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        icfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        icfg.surface_width = 480; icfg.surface_height = 270;
        st->ink_gpu = sage_gpu_device_create(&icfg);
        r3d_gpu = st->ink_gpu;
        rcfg.width = 480; rcfg.height = 270; rcfg.use_swapchain = 0;
        st->ink_w = 480; st->ink_h = 270;
        st->ink_readback = static_cast<uint8_t*>(sage_alloc(NULL, (size_t)480 * 270u * 4u));
    } else {
        rcfg.use_swapchain = 1;
    }

    st->r3d = sage_r3d_create(r3d_gpu, &rcfg, &sh, NULL);
    if (!st->r3d) return SAGE_ERR_RENDER;
    sage_r3d_set_sky(st->r3d, st->sky);
    if (sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_unit_box) != SAGE_OK) return SAGE_ERR_RENDER;

    /* Static ground physics collider (stops at coastal water basin Z = -18) */
    st->ground_entity = sage_ecs_entity_create(world);
    SageTransform gtf; sage_transform_identity(&gtf);
    gtf.position_m[0] = 0.0f; gtf.position_m[1] = -0.5f; gtf.position_m[2] = 10.0f;
    SagePhysicsBody gpb = {};
    gpb.shape = SAGE_PHYSICS_SHAPE_BOX; gpb.mass_kg = 0.0f; gpb.friction = 0.85f;
    gpb.collision_layer = SAGE_PHYS_LAYER_STATIC; gpb.collision_mask = SAGE_PHYS_MASK_ALL;
    gpb.dimensions_m[0] = 40.0f; gpb.dimensions_m[1] = 0.5f; gpb.dimensions_m[2] = 28.0f;
    (void)sage_ecs_transform_set(world, st->ground_entity, &gtf);
    (void)sage_ecs_physics_body_set(world, st->ground_entity, &gpb);
    (void)sage_phys_body_add(phys, st->ground_entity);

    /* Player Pacejka vehicle */
    SageVehicleConfig vcfg = sage_vehicle_config_default();
    st->car_entity = sage_ecs_entity_create(world);
    SageTransform ctf; sage_transform_identity(&ctf);
    ctf.position_m[0] = 0.0f; ctf.position_m[1] = 1.05f; ctf.position_m[2] = 14.0f;
    SagePhysicsBody cpb = {};
    cpb.shape = SAGE_PHYSICS_SHAPE_BOX; cpb.mass_kg = vcfg.chassis_mass_kg;
    cpb.friction = 0.3f; cpb.restitution = 0.08f; cpb.material_tag = 10u;
    cpb.collision_layer = SAGE_PHYS_LAYER_VEHICLE; cpb.collision_mask = SAGE_PHYS_MASK_ALL;
    cpb.dimensions_m[0] = 0.92f; cpb.dimensions_m[1] = 0.36f; cpb.dimensions_m[2] = 2.05f;
    (void)sage_ecs_transform_set(world, st->car_entity, &ctf);
    (void)sage_ecs_physics_body_set(world, st->car_entity, &cpb);
    (void)sage_phys_body_add(phys, st->car_entity);
    st->vehicle = sage_vehicle_create(st->car_entity, &vcfg, NULL);
    st->cam_pos[0] = 0.0f; st->cam_pos[1] = 6.5f; st->cam_pos[2] = 26.0f;

    /* M12 VFX: buoyant water basin + optional GPU compute particles + 3 breakable barriers */
    SageWaterConfig wcfg = sage_water_config_default();
    st->vfx = sage_vfx_create(&wcfg, NULL);
    if (r3d_gpu) (void)sage_vfx_init_compute(st->vfx, r3d_gpu, &st->sh_vfx_comp);
    if (st->r3d) (void)sage_vfx_create_decal_images(st->vfx, st->r3d); /* M25 skid/impact/puddle art */

    for (int i = 0; i < 3; ++i) {
        SageFracturePropDesc pd = {};
        pd.center_m[0] = (float)(i - 1) * 4.5f;
        pd.center_m[1] = 0.9f;
        pd.center_m[2] = -6.0f;
        pd.half_extents_m[0] = 1.0f; pd.half_extents_m[1] = 0.9f; pd.half_extents_m[2] = 0.5f;
        pd.total_mass_kg = 60.0f;
        pd.break_impulse_ns = 120.0f;
        pd.shard_grid[0] = 2u; pd.shard_grid[1] = 2u; pd.shard_grid[2] = 2u;
        pd.color_rgb[0] = 0.85f; pd.color_rgb[1] = 0.52f; pd.color_rgb[2] = 0.22f;
        st->prop_ids[i] = sage_vfx_add_fracture_prop(st->vfx, world, phys, &pd);

        /* Buoyant floating crates in water basin (Z = -26) */
        st->buoy_crates[i] = sage_ecs_entity_create(world);
        SageTransform btf; sage_transform_identity(&btf);
        btf.position_m[0] = (float)(i - 1) * 6.0f; btf.position_m[1] = 1.2f; btf.position_m[2] = -26.0f;
        SagePhysicsBody bpb = {};
        bpb.shape = SAGE_PHYSICS_SHAPE_BOX; bpb.mass_kg = 650.0f;
        bpb.friction = 0.5f; bpb.restitution = 0.1f;
        bpb.collision_layer = SAGE_PHYS_LAYER_DEFAULT; bpb.collision_mask = SAGE_PHYS_MASK_ALL;
        bpb.dimensions_m[0] = 0.7f; bpb.dimensions_m[1] = 0.5f; bpb.dimensions_m[2] = 0.7f;
        (void)sage_ecs_transform_set(world, st->buoy_crates[i], &btf);
        (void)sage_ecs_physics_body_set(world, st->buoy_crates[i], &bpb);
        (void)sage_phys_body_add(phys, st->buoy_crates[i]);
    }

    /* M10 AI & M11 UI/Scripting */
    SageAiWorldConfig aicfg = sage_ai_config_default();
    aicfg.max_peds = 10u; aicfg.max_traffic = 4u;
    st->nav = sage_ai_build_city_block_slice(&st->ai, &aicfg, NULL);

    st->ui = sage_ui_create(NULL);
    const float pbg[4] = { 0.05f, 0.08f, 0.13f, 0.82f };
    const float pbdr[4] = { 0.30f, 0.82f, 0.96f, 0.92f };
    const float hdr[4] = { 0.98f, 0.84f, 0.28f, 1.00f };
    const float wht[4] = { 0.96f, 0.98f, 1.00f, 1.00f };
    st->ui_panel = sage_ui_add_panel(st->ui, { 14.0f, 14.0f, 440.0f, 56.0f }, pbg, pbdr);
    st->ui_title = sage_ui_add_label(st->ui, 24.0f, 22.0f, 0.90f, "SAGE M12 UNIFIED REFERENCE SANDBOX", hdr);
    st->ui_status = sage_ui_add_label(st->ui, 24.0f, 44.0f, 0.85f, "READY", wht);
    st->ui_radar = sage_ui_add_radar(st->ui, { 14.0f, 400.0f, 120.0f, 120.0f }, 48.0f);

    st->vm = sage_script_vm_create(NULL, NULL);
    (void)sage_script_register_native(st->vm, "hud_status", nat_hud_status, st);
    (void)sage_script_load_source(st->vm, "sandbox", kSandboxScript);
    (void)sage_script_spawn_fiber(st->vm, "sandbox_loop");
    st->seq = sage_seq_create(NULL);

    if (gpu) {
        sage_r3d_set_overlay_callback(st->r3d, sb_ui_overlay, st);
        sage_app_set_gpu_render(app, sb_gpu_render, st);
    } else {
        (void)sage_renderer_set_shader(sage_app_renderer(app), sb_ink_blit, st);
    }
    return SAGE_OK;
}

extern "C" void sb_shutdown(SageApp*, void* ud) {
    SandboxState* st = static_cast<SandboxState*>(ud);
    if (st->vfx && st->r3d && st->ui) {
        SageVfxStats vs; SageUiStats us; SageRender3DStats rs;
        sage_vfx_get_stats(st->vfx, &vs);
        sage_ui_get_stats(st->ui, &us);
        sage_r3d_get_stats(st->r3d, &rs);
        std::printf("M12 Reference Sandbox Summary: frames=%llu, particles(active=%u total=%llu gpu_comp=%u), "
                    "decals(active=%u total=%llu), fractures=%llu (shards=%u), ui_draws=%u, GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered,
                    vs.active_particles, (unsigned long long)vs.total_particles_spawned, vs.gpu_compute_steps,
                    vs.active_decals, (unsigned long long)vs.total_decals_spawned,
                    (unsigned long long)vs.total_fractures, vs.active_shards,
                    us.draw_calls, rs.gpu_time_ms);
    }
    sage_free(NULL, st->ck_bytes);
    sage_seq_destroy(st->seq);
    sage_script_vm_destroy(st->vm);
    sage_ui_destroy(st->ui);
    sage_vfx_destroy(st->vfx);
    sage_ai_world_destroy(st->ai);
    sage_nav_destroy(st->nav);
    sage_vehicle_destroy(st->vehicle);
    sage_r3d_destroy(st->r3d);
    sage_sky_destroy(st->sky);
    sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_asset_manager_destroy(st->assets);
}

} /* namespace */

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;
#ifdef SAGE_DEFAULT_PACK_DIR
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
#else
    const char* pack_dir = ".";
#endif
    app_cfg.ecs.max_entities = 256u;
    app_cfg.physics.gravity_mps2[1] = -9.81f;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) app_cfg.vsync = SAGE_VSYNC_OFF;
        else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* v = argv[i] + 10;
            if (std::strcmp(v, "vulkan") == 0 || std::strcmp(v, "vk") == 0) requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            else if (std::strcmp(v, "gl") == 0 || std::strcmp(v, "gles") == 0) requested_gpu = SAGE_GPU_BACKEND_GL;
            else if (std::strcmp(v, "ink") == 0) requested_gpu = SAGE_GPU_BACKEND_INK;
            else if (std::strcmp(v, "auto") == 0) requested_gpu = SAGE_GPU_BACKEND_AUTO;
            else return 1;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) pack_dir = argv[i] + 11;
        else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) app_cfg.bench_seconds = std::atof(argv[i] + 16);
    }

    SageGpuBackend try_order[3];
    int try_count = 0;
    if (requested_gpu == SAGE_GPU_BACKEND_AUTO) {
        try_order[try_count++] = SAGE_GPU_BACKEND_VULKAN;
        try_order[try_count++] = SAGE_GPU_BACKEND_GL;
        try_order[try_count++] = SAGE_GPU_BACKEND_INK;
    } else {
        try_order[try_count++] = requested_gpu;
    }

    SageApp* app = NULL;
    char title_buf[128];
    for (int t = 0; t < try_count && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf), "SAGE M12 · %s + %s (Unified Reference Sandbox)",
                      sage_gpu_backend_name(cand), sage_phys_backend_name());
        app_cfg.title = title_buf;
        SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
        sdl_cfg.title = app_cfg.title; sdl_cfg.width = app_cfg.width;
        sdl_cfg.height = app_cfg.height; sdl_cfg.vsync = app_cfg.vsync;
        if (cand == SAGE_GPU_BACKEND_VULKAN) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
            app_cfg.enable_gpu = 1; app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else if (cand == SAGE_GPU_BACKEND_GL) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            app_cfg.enable_gpu = 1; app_cfg.gpu_backend = SAGE_GPU_BACKEND_GL;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
            app_cfg.enable_gpu = 0; app_cfg.gpu_backend = SAGE_GPU_BACKEND_INK;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        }
        SagePlatform* plat = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!plat) continue;
        app = sage_app_create(plat, &app_cfg, NULL);
        if (!app) { sage_platform_destroy(plat); continue; }
    }
    if (!app) return 1;

    std::printf("Build: %s\n", sage_build_id_string());
    std::printf("Controls: WASD drive, Space drift, X shatter barrier, 1-5 weather, F1 inspector, Esc quit\n");

    SandboxState state = {};
    state.pack_dir = pack_dir;
    state.bench_autopilot = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    const SageResult r = sage_app_run(app, sb_init, sb_frame, sb_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
