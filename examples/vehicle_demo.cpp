/*
 * SAGE M6 Raycast Vehicle & Physics Expansion Demo (sage_vehicle_demo).
 *
 * Drive across varied surfaces (asphalt, dirt, ice), launch ramps, a static
 * heightfield hill, and knock over physics crates under the M5 volumetric sky
 * with live wet/dry surface grip, QOA engine/skid/impact audio, chase camera
 * shake, and 3D suspension debug draw.
 *
 * Controls:
 *   W/S or Up/Down     : Throttle / Brake & Reverse
 *   A/D or Left/Right  : Steer
 *   Space              : Handbrake drift
 *   R                  : Reset vehicle
 *   1..5               : Weather preset (Clear..Thunderstorm -> wet/dry grip)
 *   G / T / V / Esc    : Debug suspension/physics / ACES-AgX / V-Sync / Quit
 */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"
#include "sage/sage_vehicle.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

static const uint32_t kNumCrates = 12u;

static void quat_rot(const float q[4], const float v[3], float out[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

static void quat_mul(const float a[4], const float b[4], float out[4]) {
    out[0] = a[3]*b[0] + a[0]*b[3] + a[1]*b[2] - a[2]*b[1];
    out[1] = a[3]*b[1] - a[0]*b[2] + a[1]*b[3] + a[2]*b[0];
    out[2] = a[3]*b[2] + a[0]*b[1] - a[1]*b[0] + a[2]*b[3];
    out[3] = a[3]*b[3] - a[0]*b[0] - a[1]*b[1] - a[2]*b[2];
}

struct VehicleDemoState {
    const char* pack_dir;
    int bench_autopilot;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageVehicle* vehicle;
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;

    SageMesh3D m_ground, m_pad, m_ramp, m_chassis, m_cabin, m_wheel, m_crate, m_pillar;

    SageEntity car_entity;
    SageEntity crate_entities[kNumCrates];
    SageEntity gate_entity;
    SagePhysicsConstraint gate_hinge;

    /* Audio */
    SageAudioMixer* audio;
    SagePlatform* platform;
    SageAudioStem engine_stem, skid_stem, wind_stem, rain_stem;
    SageAudioParameter rpm_param, skid_param, storm_param;
    SageAudioEvent impact_event, thunder_event;
    float *engine_pcm, *skid_pcm, *impact_pcm, *wind_pcm, *rain_pcm, *thunder_pcm;

    float cam_pos[3];
    float sim_time;
    int show_debug;
    SageTonemapMode tonemap;
    int prev_keys[10];
    uint64_t frames_rendered;
    float peak_speed_kmh;
    float peak_skid;
};

static void reset_vehicle_pose(VehicleDemoState* st, SageWorld* world, SagePhysicsWorld* phys) {
    SageTransform tf;
    float zero[3] = { 0.0f, 0.0f, 0.0f };
    sage_transform_identity(&tf);
    tf.position_m[0] = 0.0f; tf.position_m[1] = 1.0f; tf.position_m[2] = 18.0f;
    (void)sage_phys_body_remove(phys, st->car_entity);
    (void)sage_ecs_transform_set(world, st->car_entity, &tf);
    (void)sage_phys_body_add(phys, st->car_entity);
    (void)sage_phys_body_set_velocity(phys, st->car_entity, zero, zero);
}

extern "C" void vehicle_fixed_system(SageWorld* world,
                                     const SageSystemContext* ctx,
                                     void* user_data) {
    VehicleDemoState* st = static_cast<VehicleDemoState*>(user_data);
    SageApp* app = NULL;
    (void)app;
    if (!st || !st->vehicle || !ctx) return;

    SageVehicleInput in = {};
    if (st->bench_autopilot) {
        /* Demo autopilot: launch over ramp, carve a drift turn, brake */
        if (st->sim_time < 1.3f) {
            in.throttle = 1.0f;
        } else if (st->sim_time < 2.2f) {
            in.throttle = 0.9f;
            in.steer = 0.78f;
            in.handbrake = (st->sim_time < 1.75f) ? 1 : 0;
        } else {
            in.throttle = 0.7f;
            in.steer = -0.45f;
        }
    } else {
        /* Input populated on frame tick via st->last_input — handled below */
    }
    (void)world; (void)in;
}

static void submit_vehicle_scene(VehicleDemoState* st, SageApp* app) {
    SageWorld* world = sage_app_world(app);
    const SageTransform* car_tf = sage_ecs_transform_get(world, st->car_entity);
    const SageVehicleTelemetry* tel = sage_vehicle_telemetry(st->vehicle);
    SageCamera3D cam = sage_r3d_camera_default();
    SageSunLight3D sun;
    SagePostConfig3D post = sage_r3d_post_default();
    SageTransform tf;
    SageMaterial3D mat;

    /* Chase camera smoothly trailing behind chassis + impact/drift shake */
    if (car_tf) {
        const float local_back[3] = { 0.0f, 3.1f, 7.6f };
        float world_off[3];
        quat_rot(car_tf->rotation_xyzw, local_back, world_off);
        float target_cam[3] = {
            car_tf->position_m[0] + world_off[0],
            fmaxf(car_tf->position_m[1] + world_off[1], 1.5f),
            car_tf->position_m[2] + world_off[2]
        };
        for (int k = 0; k < 3; ++k) {
            st->cam_pos[k] += (target_cam[k] - st->cam_pos[k]) * 0.14f;
        }
        float shake = tel ? tel->camera_shake : 0.0f;
        cam.position[0] = st->cam_pos[0] + std::sin(st->sim_time * 47.0f) * shake * 0.28f;
        cam.position[1] = st->cam_pos[1] + std::cos(st->sim_time * 59.0f) * shake * 0.22f;
        cam.position[2] = st->cam_pos[2];
        cam.target[0] = car_tf->position_m[0];
        cam.target[1] = car_tf->position_m[1] + 0.9f;
        cam.target[2] = car_tf->position_m[2];
        cam.fov_y_degrees = 58.0f + (tel ? fminf(tel->speed_kmh * 0.12f, 12.0f) : 0.0f);
    }

    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 34.0f;
    post.tonemap = st->tonemap;
    post.exposure = 1.05f;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    /* Main asphalt proving ground */
    sage_transform_identity(&tf);
    mat = sage_r3d_material_default();
    mat.base_color[0] = 0.34f; mat.base_color[1] = 0.35f; mat.base_color[2] = 0.37f;
    mat.roughness = 0.72f;
    (void)sage_r3d_submit_mesh(st->r3d, st->m_ground, &tf, &mat, 0);

    /* Dirt apron (left) & low-friction Ice drift pad (right) */
    sage_transform_identity(&tf);
    tf.position_m[0] = -24.0f; tf.position_m[1] = 0.02f; tf.position_m[2] = 0.0f;
    mat.base_color[0] = 0.56f; mat.base_color[1] = 0.44f; mat.base_color[2] = 0.32f; mat.roughness = 0.88f;
    (void)sage_r3d_submit_mesh(st->r3d, st->m_pad, &tf, &mat, 0);

    tf.position_m[0] = 24.0f;
    mat.base_color[0] = 0.74f; mat.base_color[1] = 0.86f; mat.base_color[2] = 0.94f; mat.roughness = 0.16f;
    (void)sage_r3d_submit_mesh(st->r3d, st->m_pad, &tf, &mat, 0);

    /* Launch jump ramp straight ahead of spawn */
    sage_transform_identity(&tf);
    tf.position_m[0] = 0.0f; tf.position_m[1] = 0.55f; tf.position_m[2] = -2.0f;
    float pitch = 0.19f;
    tf.rotation_xyzw[0] = std::sin(pitch * 0.5f);
    tf.rotation_xyzw[3] = std::cos(pitch * 0.5f);
    mat.base_color[0] = 0.84f; mat.base_color[1] = 0.54f; mat.base_color[2] = 0.18f; mat.roughness = 0.55f;
    (void)sage_r3d_submit_mesh(st->r3d, st->m_ramp, &tf, &mat, 1);

    /* Roadside distance markers (instanced) */
    for (int k = -4; k <= 4; ++k) {
        for (int side = -1; side <= 1; side += 2) {
            sage_transform_identity(&tf);
            tf.position_m[0] = (float)side * 12.0f;
            tf.position_m[1] = 1.2f;
            tf.position_m[2] = (float)k * 10.0f;
            mat.base_color[0] = (k & 1) ? 0.82f : 0.76f;
            mat.base_color[1] = (k & 1) ? 0.28f : 0.76f;
            mat.base_color[2] = (k & 1) ? 0.22f : 0.74f;
            mat.metallic = 0.2f; mat.roughness = 0.45f;
            (void)sage_r3d_submit_mesh(st->r3d, st->m_pillar, &tf, &mat, 1);
        }
    }

    /* Hinged swinging barrier gate */
    if (const SageTransform* gtf = sage_ecs_transform_get(world, st->gate_entity)) {
        mat = sage_r3d_material_default();
        mat.base_color[0] = 0.90f; mat.base_color[1] = 0.74f; mat.base_color[2] = 0.16f;
        mat.metallic = 0.35f; mat.roughness = 0.38f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_crate, gtf, &mat, 1);
    }

    /* Dynamic physics crates to smash through */
    for (uint32_t i = 0u; i < kNumCrates; ++i) {
        const SageTransform* ctf = sage_ecs_transform_get(world, st->crate_entities[i]);
        if (!ctf) continue;
        mat = sage_r3d_material_default();
        mat.base_color[0] = 0.76f; mat.base_color[1] = 0.48f; mat.base_color[2] = 0.24f;
        mat.roughness = 0.62f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_crate, ctf, &mat, 1);
    }

    /* Vehicle chassis + upper cabin + 4 articulated wheels */
    if (car_tf) {
        mat = sage_r3d_material_default();
        mat.base_color[0] = 0.84f; mat.base_color[1] = 0.18f; mat.base_color[2] = 0.16f;
        mat.metallic = 0.72f; mat.roughness = 0.24f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_chassis, car_tf, &mat, 1);

        SageTransform cab = *car_tf;
        const float cab_off[3] = { 0.0f, 0.48f, 0.15f };
        float woff[3];
        quat_rot(car_tf->rotation_xyzw, cab_off, woff);
        cab.position_m[0] += woff[0]; cab.position_m[1] += woff[1]; cab.position_m[2] += woff[2];
        mat.base_color[0] = 0.16f; mat.base_color[1] = 0.20f; mat.base_color[2] = 0.26f;
        mat.metallic = 0.85f; mat.roughness = 0.14f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_cabin, &cab, &mat, 1);

        const SageVehicleConfig* vcfg = sage_vehicle_config(st->vehicle);
        mat.base_color[0] = 0.12f; mat.base_color[1] = 0.12f; mat.base_color[2] = 0.13f;
        mat.metallic = 0.15f; mat.roughness = 0.75f;
        for (uint32_t w = 0u; w < vcfg->wheel_count; ++w) {
            SageTransform wtf;
            float q_steer[4] = { 0.0f, std::sin(tel->wheels[w].steer_angle_rad * 0.5f), 0.0f,
                                 std::cos(tel->wheels[w].steer_angle_rad * 0.5f) };
            sage_transform_identity(&wtf);
            memcpy(wtf.position_m, tel->wheels[w].world_wheel_center_m, sizeof(float) * 3u);
            quat_mul(car_tf->rotation_xyzw, q_steer, wtf.rotation_xyzw);
            (void)sage_r3d_submit_mesh(st->r3d, st->m_wheel, &wtf, &mat, 1);
        }
    }

    if (st->show_debug) {
        const float dyn_c[3] = { 0.14f, 0.88f, 0.36f };
        const float sta_c[3] = { 0.26f, 0.56f, 0.92f };
        sage_vehicle_debug_draw(st->vehicle, st->r3d);
        sage_r3d_debug_physics_world(st->r3d, world, dyn_c, sta_c);
    }
}

extern "C" SageResult vehicle_gpu_render(SageApp* app, SageGpuDevice*,
                                         int32_t w, int32_t h, float, void* ud) {
    VehicleDemoState* st = static_cast<VehicleDemoState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_vehicle_scene(st, app);
    SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
    }
    return r;
}

extern "C" void vehicle_ink_blit(float out_rgba[4], float fx, float fy,
                                 float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const VehicleDemoState* st = static_cast<const VehicleDemoState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.65f; out_rgba[1] = 0.78f; out_rgba[2] = 0.88f; out_rgba[3] = 1.0f;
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

extern "C" void vehicle_frame(SageApp* app, float dt, void* ud) {
    VehicleDemoState* st = static_cast<VehicleDemoState*>(ud);
    const SageInput* in = sage_app_input(app);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageVehicleInput vin = {};

    st->sim_time += dt;
    if (st->bench_autopilot) {
        if (st->sim_time < 1.2f) { vin.throttle = 1.0f; }
        else if (st->sim_time < 1.85f) { vin.throttle = 0.9f; vin.steer = 0.82f; vin.handbrake = 1; }
        else { vin.throttle = 0.75f; vin.steer = -0.35f; }
    } else if (in) {
        if (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP))    vin.throttle = 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_S) || sage_input_key_down(in, SAGE_KEY_DOWN))  vin.brake = 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT))  vin.steer -= 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT)) vin.steer += 1.0f;
        vin.handbrake = sage_input_key_down(in, SAGE_KEY_SPACE) ? 1 : 0;

        const SageKey wkeys[5] = { SAGE_KEY_1, SAGE_KEY_2, SAGE_KEY_3, SAGE_KEY_4, SAGE_KEY_5 };
        for (int k = 0; k < 5; ++k) {
            int dn = sage_input_key_down(in, wkeys[k]);
            if (dn && !st->prev_keys[k]) {
                sage_sky_transition_to(st->sky, static_cast<SageWeatherPreset>(k), 2.5f);
                std::printf("Weather -> %s\n", sage_sky_preset_name(static_cast<SageWeatherPreset>(k)));
            }
            st->prev_keys[k] = dn;
        }
        int r_dn = sage_input_key_down(in, SAGE_KEY_R);
        if (r_dn && !st->prev_keys[5]) reset_vehicle_pose(st, world, phys);
        st->prev_keys[5] = r_dn;

        int g_dn = sage_input_key_down(in, SAGE_KEY_G);
        if (g_dn && !st->prev_keys[6]) st->show_debug = !st->show_debug;
        st->prev_keys[6] = g_dn;

        int t_dn = sage_input_key_down(in, SAGE_KEY_T);
        if (t_dn && !st->prev_keys[7]) st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        st->prev_keys[7] = t_dn;
    }

    sage_sky_update(st->sky, dt);
    sage_vehicle_step(st->vehicle, world, phys, st->sky, &vin, dt);

    const SageVehicleTelemetry* tel = sage_vehicle_telemetry(st->vehicle);
    if (tel->speed_kmh > st->peak_speed_kmh) st->peak_speed_kmh = tel->speed_kmh;
    if (tel->skid_intensity > st->peak_skid) st->peak_skid = tel->skid_intensity;

    if (st->audio && sage_platform_audio_lock(st->platform) == SAGE_OK) {
        sage_vehicle_apply_audio(st->vehicle, st->audio, st->engine_stem, st->skid_stem,
                                 st->rpm_param, st->skid_param);
        sage_sky_apply_audio(st->sky, st->audio, st->wind_stem, st->rain_stem,
                             st->storm_param, st->thunder_event);
        sage_platform_audio_unlock(st->platform);
    }

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_vehicle_scene(st, app);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult vehicle_init(SageApp* app, void* ud) {
    VehicleDemoState* st = static_cast<VehicleDemoState*>(ud);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageAudioMixer* audio = sage_app_audio(app);
    SageGpuDevice* gpu = sage_app_gpu(app);

    st->audio = audio;
    st->platform = sage_app_platform(app);
    st->show_debug = 1;
    st->tonemap = SAGE_TONEMAP_ACES;
    st->cam_pos[0] = 0.0f; st->cam_pos[1] = 4.0f; st->cam_pos[2] = 26.0f;

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    /* M5 Sky */
    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 15.5f;
    scfg.time_scale_hours_per_sec = 0.15f;
    scfg.initial_preset = SAGE_WEATHER_PARTLY_CLOUDY;
    scfg.initial_region = SAGE_SKY_REGION_COASTAL;
    st->sky = sage_sky_create(&scfg, NULL);
    SageAssetHandle h_tc = 0u; SageSchemaView tcv = {};
    if (sage_asset_load(st->assets, "config/timecycle", SAGE_ASSET_SCHEMA, &h_tc) == SAGE_OK &&
        sage_asset_get_schema(st->assets, h_tc, &tcv) == SAGE_OK) {
        (void)sage_sky_load_schema(st->sky, &tcv);
    }

    /* Load all 12 M4+M5 shaders */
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

    /* Audio stems: engine + skid + wind + rain + thunder + impact */
    SageAssetHandle h_bank = 0u; SageAudioBankView bv = {};
    if (audio && sage_asset_load(st->assets, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &h_bank) == SAGE_OK &&
        sage_asset_get_audio_bank(st->assets, h_bank, &bv) == SAGE_OK) {
        auto dec = [&](const char* name, float** ob, uint32_t* of, uint32_t* oc) {
            uint32_t idx = 0u;
            if (sage_audio_bank_find_stream(&bv, name, &idx) != SAGE_OK) return;
            const SageAudioStreamEntry& se = bv.streams[idx];
            float* buf = static_cast<float*>(sage_alloc(NULL, (size_t)se.frame_count * se.channels * sizeof(float)));
            uint32_t got = 0u;
            if (buf && sage_audio_bank_decode_f32(&bv, idx, 0u, se.frame_count, buf, &got) == SAGE_OK && got > 0u) {
                *ob = buf; *of = got; *oc = se.channels;
            } else { sage_free(NULL, buf); }
        };
        uint32_t ef=0,ec=1, sf=0,sc=1, wf=0,wc=1, rf=0,rc=1, tf=0,tc=1, imf=0,imc=1;
        dec("engine", &st->engine_pcm, &ef, &ec);
        dec("skid",   &st->skid_pcm,   &sf, &sc);
        dec("wind",   &st->wind_pcm,   &wf, &wc);
        dec("rain",   &st->rain_pcm,   &rf, &rc);
        dec("thunder",&st->thunder_pcm,&tf, &tc);
        dec("impact", &st->impact_pcm, &imf,&imc);
        if (sage_platform_audio_lock(st->platform) == SAGE_OK) {
            SageAudioBus bus = 0u;
            if (sage_audio_bus_create(audio, "main", &bus) == SAGE_OK) {
                (void)sage_audio_parameter_create(audio, "rpm", 0.0f, &st->rpm_param);
                (void)sage_audio_parameter_create(audio, "skid", 0.0f, &st->skid_param);
                (void)sage_audio_parameter_create(audio, "storm", 0.0f, &st->storm_param);
                auto add_stem = [&](const char* nm, float* pcm, uint32_t fr, uint32_t ch, SageAudioStem* os) {
                    SageAudioClip c = 0u;
                    if (pcm && fr > 0u && sage_audio_clip_register(audio, pcm, fr, ch, &c) == SAGE_OK)
                        (void)sage_audio_stem_create(audio, nm, c, bus, os);
                };
                add_stem("engine", st->engine_pcm, ef, ec, &st->engine_stem);
                add_stem("skid",   st->skid_pcm,   sf, sc, &st->skid_stem);
                add_stem("wind",   st->wind_pcm,   wf, wc, &st->wind_stem);
                add_stem("rain",   st->rain_pcm,   rf, rc, &st->rain_stem);
                if (st->thunder_pcm && tf > 0u) {
                    SageAudioClip c = 0u;
                    if (sage_audio_clip_register(audio, st->thunder_pcm, tf, tc, &c) == SAGE_OK)
                        (void)sage_audio_event_create(audio, "thunder", c, bus, 0.1f, 1.0f, 0.8f, 0.9f, 1.1f, 2u, &st->thunder_event);
                }
                if (st->impact_pcm && imf > 0u) {
                    SageAudioClip c = 0u;
                    if (sage_audio_clip_register(audio, st->impact_pcm, imf, imc, &c) == SAGE_OK &&
                        sage_audio_event_create(audio, "impact", c, bus, 0.4f, 14.0f, 0.45f, 0.85f, 1.2f, 6u, &st->impact_event) == SAGE_OK) {
                        SageAudioContactProfile cp = {};
                        cp.material_tag_a = SAGE_SURFACE_ASPHALT; cp.material_tag_b = 10u;
                        cp.signal = SAGE_AUDIO_CONTACT_IMPULSE; cp.minimum_signal = 1.0f; cp.full_gain_signal = 18.0f;
                        cp.cooldown_seconds = 0.12f; cp.event = st->impact_event;
                        (void)sage_audio_contact_profile_set(audio, &cp);
                    }
                }
                (void)sage_audio_music_start(audio, 1);
            }
            sage_platform_audio_unlock(st->platform);
        }
    }

    /* Static Asphalt Floor + Dirt & Ice Material Pads + Jump Ramp */
    {
        auto add_static_box = [&](float x, float y, float z, float hx, float hy, float hz, float pitch, uint32_t mat_tag) {
            SageEntity e = sage_ecs_entity_create(world);
            SageTransform tf; SagePhysicsBody pb = {};
            sage_transform_identity(&tf);
            tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
            tf.rotation_xyzw[0] = std::sin(pitch * 0.5f);
            tf.rotation_xyzw[3] = std::cos(pitch * 0.5f);
            pb.shape = SAGE_PHYSICS_SHAPE_BOX; pb.flags = SAGE_PHYSICS_BODY_STATIC;
            pb.material_tag = mat_tag; pb.collision_layer = SAGE_PHYS_LAYER_STATIC; pb.collision_mask = SAGE_PHYS_MASK_ALL;
            pb.dimensions_m[0] = hx; pb.dimensions_m[1] = hy; pb.dimensions_m[2] = hz;
            pb.friction = 0.85f;
            (void)sage_ecs_transform_set(world, e, &tf);
            (void)sage_ecs_physics_body_set(world, e, &pb);
            (void)sage_phys_body_add(phys, e);
        };
        add_static_box(0.0f, -0.5f, 0.0f, 120.0f, 0.5f, 120.0f, 0.0f, SAGE_SURFACE_ASPHALT);
        add_static_box(-24.0f, -0.48f, 0.0f, 14.0f, 0.5f, 40.0f, 0.0f, SAGE_SURFACE_DIRT);
        add_static_box( 24.0f, -0.48f, 0.0f, 14.0f, 0.5f, 40.0f, 0.0f, SAGE_SURFACE_ICE);
        add_static_box(0.0f, 0.55f, -2.0f, 3.2f, 0.25f, 4.5f, 0.19f, SAGE_SURFACE_RAMP);
    }

    /* Hinged swinging barrier gate */
    {
        st->gate_entity = sage_ecs_entity_create(world);
        SageTransform tf; SagePhysicsBody pb = {};
        sage_transform_identity(&tf);
        tf.position_m[0] = -4.0f; tf.position_m[1] = 0.8f; tf.position_m[2] = -14.0f;
        pb.shape = SAGE_PHYSICS_SHAPE_BOX; pb.mass_kg = 25.0f;
        pb.dimensions_m[0] = 0.55f; pb.dimensions_m[1] = 0.55f; pb.dimensions_m[2] = 0.55f;
        (void)sage_ecs_transform_set(world, st->gate_entity, &tf);
        (void)sage_ecs_physics_body_set(world, st->gate_entity, &pb);
        (void)sage_phys_body_add(phys, st->gate_entity);

        SagePhysicsConstraintDesc cd = {};
        cd.type = SAGE_CONSTRAINT_HINGE;
        cd.entity_a = st->gate_entity; cd.entity_b = SAGE_NULL_ENTITY;
        cd.anchor_world_m[0] = -5.5f; cd.anchor_world_m[1] = 0.8f; cd.anchor_world_m[2] = -14.0f;
        cd.axis_world[1] = 1.0f; cd.limit_min = -1.5f; cd.limit_max = 1.5f;
        (void)sage_phys_constraint_create(phys, &cd, &st->gate_hinge);
    }

    /* Stack of dynamic crates beyond the jump ramp */
    for (uint32_t i = 0u; i < kNumCrates; ++i) {
        SageEntity e = sage_ecs_entity_create(world);
        SageTransform tf; SagePhysicsBody pb = {};
        sage_transform_identity(&tf);
        tf.position_m[0] = -2.2f + (float)(i % 4u) * 1.4f;
        tf.position_m[1] = 0.6f + (float)(i / 4u) * 1.2f;
        tf.position_m[2] = -22.0f;
        pb.shape = SAGE_PHYSICS_SHAPE_BOX; pb.mass_kg = 18.0f;
        pb.friction = 0.55f; pb.restitution = 0.2f; pb.material_tag = 10u;
        pb.dimensions_m[0] = 0.55f; pb.dimensions_m[1] = 0.55f; pb.dimensions_m[2] = 0.55f;
        (void)sage_ecs_transform_set(world, e, &tf);
        (void)sage_ecs_physics_body_set(world, e, &pb);
        (void)sage_phys_body_add(phys, e);
        st->crate_entities[i] = e;
    }

    /* Vehicle chassis entity & SageVehicle */
    {
        SageVehicleConfig vcfg = sage_vehicle_config_default();
        st->car_entity = sage_ecs_entity_create(world);
        SageTransform tf; SagePhysicsBody pb = {};
        sage_transform_identity(&tf);
        tf.position_m[0] = 0.0f; tf.position_m[1] = 0.95f; tf.position_m[2] = 18.0f;
        pb.shape = SAGE_PHYSICS_SHAPE_BOX; pb.mass_kg = vcfg.chassis_mass_kg;
        pb.friction = 0.25f; pb.restitution = 0.08f; pb.material_tag = 10u;
        pb.collision_layer = SAGE_PHYS_LAYER_VEHICLE; pb.collision_mask = SAGE_PHYS_MASK_ALL;
        pb.dimensions_m[0] = 0.92f; pb.dimensions_m[1] = 0.36f; pb.dimensions_m[2] = 2.05f;
        (void)sage_ecs_transform_set(world, st->car_entity, &tf);
        (void)sage_ecs_physics_body_set(world, st->car_entity, &pb);
        (void)sage_phys_body_add(phys, st->car_entity);
        st->vehicle = sage_vehicle_create(st->car_entity, &vcfg, NULL);
        if (!st->vehicle) return SAGE_ERR_NOMEM;
    }

    /* Create 3D PBR + Volumetric Sky renderer */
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

    if (sage_r3d_mesh_create_plane(st->r3d, 240.0f, 240.0f, &st->m_ground) != SAGE_OK ||
        sage_r3d_mesh_create_plane(st->r3d, 28.0f, 80.0f, &st->m_pad) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 6.4f, 0.5f, 9.0f, &st->m_ramp) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.84f, 0.62f, 4.10f, &st->m_chassis) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.48f, 0.48f, 2.05f, &st->m_cabin) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 0.28f, 0.72f, 0.72f, &st->m_wheel) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.1f, 1.1f, 1.1f, &st->m_crate) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 0.45f, 2.4f, 0.45f, &st->m_pillar) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    if (gpu) sage_app_set_gpu_render(app, vehicle_gpu_render, st);
    else (void)sage_renderer_set_shader(sage_app_renderer(app), vehicle_ink_blit, st);
    return SAGE_OK;
}

extern "C" void vehicle_shutdown(SageApp*, void* ud) {
    VehicleDemoState* st = static_cast<VehicleDemoState*>(ud);
    if (st->r3d && st->vehicle) {
        SageRender3DStats stats;
        const SageVehicleTelemetry* tel = sage_vehicle_telemetry(st->vehicle);
        sage_r3d_get_stats(st->r3d, &stats);
        std::printf("M6 Vehicle Summary: frames=%llu, peak=%.1f km/h, gear=%d, rpm=%.0f, peak_skid=%.2f, "
                    "grounded=%d/4, VRAM=%.2f/%.0f MiB, GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered, st->peak_speed_kmh,
                    tel->gear, tel->rpm, st->peak_skid, tel->grounded_wheels,
                    (double)stats.vram_used_bytes / (1024.0 * 1024.0),
                    (double)stats.vram_budget_bytes / (1024.0 * 1024.0),
                    stats.gpu_time_ms);
    }
    sage_vehicle_destroy(st->vehicle);
    sage_r3d_destroy(st->r3d);
    sage_sky_destroy(st->sky);
    sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_asset_manager_destroy(st->assets);
    sage_free(NULL, st->engine_pcm);
    sage_free(NULL, st->skid_pcm);
    sage_free(NULL, st->impact_pcm);
    sage_free(NULL, st->wind_pcm);
    sage_free(NULL, st->rain_pcm);
    sage_free(NULL, st->thunder_pcm);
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

    app_cfg.ecs.max_entities = 128u;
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
        std::snprintf(title_buf, sizeof(title_buf), "SAGE M6 · %s + %s (Raycast Vehicle)",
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
    std::printf("Controls: WASD/Arrows drive, Space handbrake drift, R reset, 1-5 weather, G debug, T ACES/AgX\n");

    VehicleDemoState state = {};
    state.pack_dir = pack_dir;
    state.bench_autopilot = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    const SageResult r = sage_app_run(app, vehicle_init, vehicle_frame, vehicle_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
