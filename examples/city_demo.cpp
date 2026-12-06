/*
 * SAGE M10 AI, Navigation & Ambient Population City Block Slice Demo (sage_city_demo).
 *
 * Demonstrates a living 4-way urban intersection under the M5 volumetric sky:
 *   - Pure-C99 baked navmesh (sidewalks, crosswalks, roads, corner buildings, NE rain shelter)
 *   - Binary-heap A* pathfinding + line-of-sight string-pulling smoother
 *   - RVO crowd local avoidance + sight-cone/physics-LOS & audio stimulus perception
 *   - Data-oriented utility tree (STROLL / FLEE_DANGER / SEEK_SHELTER / YIELD_CURB)
 *   - Signaled 2-way lane-graph traffic (signal compliance, car following, crosswalk yield, wet slowdown)
 *
 * Controls:
 *   W/A/S/D or Arrows : Orbit / zoom camera around the intersection
 *   H                 : Emit horn stimulus (pedestrians react & flee)
 *   K                 : Emit collision stimulus (traffic emergency-brakes, peds scatter)
 *   1..5              : Weather presets (Clear -> Thunderstorm: peds seek shelter, wet roads slow cars)
 *   G / T / Esc       : Toggle AI debug draw / ACES-AgX tonemap / Quit
 */
#include "sage/sage_ai.h"
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct CityDemoState {
    const char* pack_dir;
    int bench_autopilot;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageNavMesh* nav;
    SageAiWorld* ai;
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;
    SagePlatform* platform;

    SageMesh3D m_unit_box;
    float cam_yaw;
    float cam_dist;
    float cam_height;
    float sim_time;
    int bench_stage;
    int show_debug;
    SageTonemapMode tonemap;
    int prev_keys[10];
    uint64_t frames_rendered;
};

static void submit_box(SageRender3D* r3d, SageMesh3D mesh,
                       float cx, float cy, float cz,
                       float sx, float sy, float sz,
                       float yaw_rad,
                       float r, float g, float b,
                       float metallic, float roughness,
                       int casts_shadow) {
    SageTransform tf;
    sage_transform_identity(&tf);
    tf.position_m[0] = cx;
    tf.position_m[1] = cy;
    tf.position_m[2] = cz;
    tf.scale[0] = sx;
    tf.scale[1] = sy;
    tf.scale[2] = sz;
    if (std::fabs(yaw_rad) > 1e-4f) {
        float half = 0.5f * yaw_rad;
        tf.rotation_xyzw[0] = 0.0f;
        tf.rotation_xyzw[1] = std::sin(half);
        tf.rotation_xyzw[2] = 0.0f;
        tf.rotation_xyzw[3] = std::cos(half);
    }
    SageMaterial3D mat = sage_r3d_material_default();
    mat.base_color[0] = r;
    mat.base_color[1] = g;
    mat.base_color[2] = b;
    mat.metallic = metallic;
    mat.roughness = roughness;
    (void)sage_r3d_submit_mesh(r3d, mesh, &tf, &mat, casts_shadow);
}

static void submit_city_scene(CityDemoState* st) {
    SageCamera3D cam = sage_r3d_camera_default();
    cam.position[0] = std::sin(st->cam_yaw) * st->cam_dist;
    cam.position[1] = st->cam_height;
    cam.position[2] = std::cos(st->cam_yaw) * st->cam_dist;
    cam.target[0] = 0.0f;
    cam.target[1] = 1.5f;
    cam.target[2] = 0.0f;
    cam.fov_y_degrees = 54.0f;
    cam.far_plane = 350.0f;

    SageSunLight3D sun;
    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 46.0f;
    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = st->tonemap;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    const SageWeatherState* ws = sage_sky_state(st->sky);
    const float wet = ws ? ws->wetness : 0.0f;
    const float road_rough = 0.85f - 0.58f * wet;

    /* Base sidewalk slab & asphalt cross-streets */
    submit_box(st->r3d, st->m_unit_box, 0.0f, -0.20f, 0.0f, 76.0f, 0.40f, 76.0f,
               0.0f, 0.52f, 0.53f, 0.55f, 0.0f, 0.88f - 0.35f * wet, 0);
    submit_box(st->r3d, st->m_unit_box, 0.0f, -0.04f, 0.0f, 14.0f, 0.12f, 74.0f,
               0.0f, 0.16f, 0.17f, 0.19f, 0.05f, road_rough, 0);
    submit_box(st->r3d, st->m_unit_box, 0.0f, -0.03f, 0.0f, 74.0f, 0.12f, 14.0f,
               0.0f, 0.16f, 0.17f, 0.19f, 0.05f, road_rough, 0);

    /* Yellow center lane dividers */
    submit_box(st->r3d, st->m_unit_box, 0.0f, 0.035f, -23.0f, 0.22f, 0.02f, 24.0f,
               0.0f, 0.92f, 0.72f, 0.12f, 0.0f, 0.65f, 0);
    submit_box(st->r3d, st->m_unit_box, 0.0f, 0.035f,  23.0f, 0.22f, 0.02f, 24.0f,
               0.0f, 0.92f, 0.72f, 0.12f, 0.0f, 0.65f, 0);
    submit_box(st->r3d, st->m_unit_box, -23.0f, 0.035f, 0.0f, 24.0f, 0.02f, 0.22f,
               0.0f, 0.92f, 0.72f, 0.12f, 0.0f, 0.65f, 0);
    submit_box(st->r3d, st->m_unit_box,  23.0f, 0.035f, 0.0f, 24.0f, 0.02f, 0.22f,
               0.0f, 0.92f, 0.72f, 0.12f, 0.0f, 0.65f, 0);

    /* Crosswalk zebra stripes on all 4 intersection approaches */
    for (int s = -2; s <= 2; ++s) {
        float off = (float)s * 2.2f;
        submit_box(st->r3d, st->m_unit_box, off, 0.04f, -8.5f, 0.9f, 0.02f, 2.8f,
                   0.0f, 0.90f, 0.90f, 0.90f, 0.0f, 0.75f, 0);
        submit_box(st->r3d, st->m_unit_box, off, 0.04f,  8.5f, 0.9f, 0.02f, 2.8f,
                   0.0f, 0.90f, 0.90f, 0.90f, 0.0f, 0.75f, 0);
        submit_box(st->r3d, st->m_unit_box, -8.5f, 0.04f, off, 2.8f, 0.02f, 0.9f,
                   0.0f, 0.90f, 0.90f, 0.90f, 0.0f, 0.75f, 0);
        submit_box(st->r3d, st->m_unit_box,  8.5f, 0.04f, off, 2.8f, 0.02f, 0.9f,
                   0.0f, 0.90f, 0.90f, 0.90f, 0.0f, 0.75f, 0);
    }

    /* 4 Corner City Buildings matching sage_ai_build_city_block_slice obstacles */
    submit_box(st->r3d, st->m_unit_box, -22.0f, 6.0f, -22.0f, 20.0f, 12.0f, 20.0f,
               0.0f, 0.64f, 0.56f, 0.48f, 0.08f, 0.78f, 1);
    submit_box(st->r3d, st->m_unit_box,  22.0f, 7.0f, -22.0f, 20.0f, 14.0f, 20.0f,
               0.0f, 0.48f, 0.54f, 0.62f, 0.20f, 0.55f, 1);
    submit_box(st->r3d, st->m_unit_box, -22.0f, 5.0f,  22.0f, 20.0f, 10.0f, 20.0f,
               0.0f, 0.58f, 0.44f, 0.40f, 0.05f, 0.82f, 1);
    submit_box(st->r3d, st->m_unit_box,  22.0f, 8.0f,  22.0f, 20.0f, 16.0f, 20.0f,
               0.0f, 0.42f, 0.47f, 0.52f, 0.25f, 0.48f, 1);

    /* NE Corner Rain Shelter Awning ([9..15] x [-12..-8]) */
    submit_box(st->r3d, st->m_unit_box, 12.0f, 3.1f, -10.0f, 6.4f, 0.22f, 4.4f,
               0.0f, 0.20f, 0.52f, 0.74f, 0.30f, 0.35f, 1);
    submit_box(st->r3d, st->m_unit_box,  9.2f, 1.55f,  -8.2f, 0.18f, 3.1f, 0.18f,
               0.0f, 0.30f, 0.32f, 0.36f, 0.65f, 0.35f, 1);
    submit_box(st->r3d, st->m_unit_box, 14.8f, 1.55f,  -8.2f, 0.18f, 3.1f, 0.18f,
               0.0f, 0.30f, 0.32f, 0.36f, 0.65f, 0.35f, 1);
    submit_box(st->r3d, st->m_unit_box,  9.2f, 1.55f, -11.8f, 0.18f, 3.1f, 0.18f,
               0.0f, 0.30f, 0.32f, 0.36f, 0.65f, 0.35f, 1);

    /* Traffic Signal Pillars showing live NS vs EW green phase */
    const SageTrafficIntersection* inter = sage_ai_intersection_at(st->ai, 0u);
    int ns_green = (inter && inter->green_axis == 0) ? 1 : 0;
    const float corners[4][2] = {
        { -7.8f, -7.8f }, { 7.8f, -7.8f }, { -7.8f, 7.8f }, { 7.8f, 7.8f }
    };
    for (int i = 0; i < 4; ++i) {
        submit_box(st->r3d, st->m_unit_box, corners[i][0], 2.2f, corners[i][1],
                   0.24f, 4.4f, 0.24f, 0.0f, 0.22f, 0.24f, 0.26f, 0.7f, 0.35f, 1);
        /* NS signal lamp & EW signal lamp */
        submit_box(st->r3d, st->m_unit_box, corners[i][0], 4.2f, corners[i][1] + (corners[i][1] > 0 ? -0.35f : 0.35f),
                   0.50f, 0.50f, 0.25f, 0.0f,
                   ns_green ? 0.12f : 0.95f, ns_green ? 0.92f : 0.14f, 0.15f, 0.1f, 0.25f, 0);
        submit_box(st->r3d, st->m_unit_box, corners[i][0] + (corners[i][0] > 0 ? -0.35f : 0.35f), 4.2f, corners[i][1],
                   0.25f, 0.50f, 0.50f, 0.0f,
                   ns_green ? 0.95f : 0.12f, ns_green ? 0.14f : 0.92f, 0.15f, 0.1f, 0.25f, 0);
    }

    /* Ambient Traffic Cars */
    for (uint32_t c = 0u; c < sage_ai_traffic_count(st->ai); ++c) {
        const SageTrafficCar* car = sage_ai_traffic_at(st->ai, c);
        if (!car || !car->active) continue;
        float r = car->color_rgb[0], g = car->color_rgb[1], b = car->color_rgb[2];
        if (car->honking) { r = 1.0f; g = 0.92f; b = 0.20f; }
        /* Chassis */
        submit_box(st->r3d, st->m_unit_box, car->pos[0], 0.55f, car->pos[2],
                   1.90f, 0.72f, 4.20f, car->yaw_rad, r, g, b, 0.60f, 0.28f, 1);
        /* Cabin */
        submit_box(st->r3d, st->m_unit_box, car->pos[0], 1.15f, car->pos[2],
                   1.65f, 0.55f, 2.20f, car->yaw_rad,
                   car->stopped_for_signal || car->stopped_for_ped ? 0.92f : 0.20f,
                   car->stopped_for_signal || car->stopped_for_ped ? 0.18f : 0.25f,
                   0.30f, 0.20f, 0.18f, 1);
    }

    /* Ambient Pedestrians (color-coded slightly when fleeing or seeking shelter) */
    for (uint32_t p = 0u; p < sage_ai_ped_count(st->ai); ++p) {
        const SagePedAgent* ped = sage_ai_ped_at(st->ai, p);
        if (!ped || !ped->active) continue;
        float r = ped->color_rgb[0], g = ped->color_rgb[1], b = ped->color_rgb[2];
        if (ped->behavior == SAGE_PED_BEHAVIOR_FLEE_DANGER) { r = 0.96f; g = 0.22f; b = 0.18f; }
        else if (ped->behavior == SAGE_PED_BEHAVIOR_SEEK_SHELTER) { r = 0.22f; g = 0.68f; b = 0.98f; }
        /* Torso + legs */
        submit_box(st->r3d, st->m_unit_box, ped->pos[0], 0.72f, ped->pos[2],
                   0.52f, 1.24f, 0.38f, ped->facing_rad, r, g, b, 0.05f, 0.75f, 1);
        /* Head */
        submit_box(st->r3d, st->m_unit_box, ped->pos[0], 1.54f, ped->pos[2],
                   0.32f, 0.32f, 0.32f, ped->facing_rad, 0.88f, 0.74f, 0.62f, 0.0f, 0.70f, 1);
    }

    if (st->show_debug) {
        sage_ai_debug_draw(st->ai, st->r3d);
    }
}

extern "C" SageResult city_gpu_render(SageApp*, SageGpuDevice*,
                                      int32_t w, int32_t h, float, void* ud) {
    CityDemoState* st = static_cast<CityDemoState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_city_scene(st);
    SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
    }
    return r;
}

extern "C" void city_ink_blit(float out_rgba[4], float fx, float fy,
                              float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const CityDemoState* st = static_cast<const CityDemoState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.45f; out_rgba[1] = 0.60f; out_rgba[2] = 0.78f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((fx / (rx > 0.0f ? rx : 1.0f)) * (float)st->ink_w);
    int sy = (int)((1.0f - (fy / (ry > 0.0f ? ry : 1.0f))) * (float)st->ink_h);
    if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
    if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
    const uint8_t* px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
    out_rgba[0] = px[0] * (1.0f / 255.0f);
    out_rgba[1] = px[1] * (1.0f / 255.0f);
    out_rgba[2] = px[2] * (1.0f / 255.0f);
    out_rgba[3] = 1.0f;
}

extern "C" void city_frame(SageApp* app, float dt, void* ud) {
    CityDemoState* st = static_cast<CityDemoState*>(ud);
    const SageInput* in = sage_app_input(app);
    SagePhysicsWorld* phys = sage_app_physics(app);

    st->sim_time += dt;
    if (st->bench_autopilot) {
        st->cam_yaw += 0.25f * dt;
        float center[3] = { 0.0f, 0.0f, 0.0f };
        if (st->bench_stage == 0 && st->sim_time >= 0.45f) {
            st->bench_stage = 1;
            sage_ai_emit_stimulus(st->ai, SAGE_STIM_HORN, center, 28.0f, 0.95f, 1.2f);
        } else if (st->bench_stage == 1 && st->sim_time >= 0.95f) {
            st->bench_stage = 2;
            sage_sky_set_weather(st->sky, SAGE_WEATHER_THUNDERSTORM);
        } else if (st->bench_stage == 2 && st->sim_time >= 1.45f) {
            st->bench_stage = 3;
            sage_ai_emit_stimulus(st->ai, SAGE_STIM_COLLISION, center, 32.0f, 1.0f, 1.2f);
        }
    } else if (in) {
        if (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT))  st->cam_yaw -= 1.2f * dt;
        if (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT)) st->cam_yaw += 1.2f * dt;
        if (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP))    st->cam_dist = st->cam_dist > 16.0f ? st->cam_dist - 18.0f * dt : 16.0f;
        if (sage_input_key_down(in, SAGE_KEY_S) || sage_input_key_down(in, SAGE_KEY_DOWN))  st->cam_dist = st->cam_dist < 64.0f ? st->cam_dist + 18.0f * dt : 64.0f;

        float center[3] = { 0.0f, 0.0f, 0.0f };
        int kh = sage_input_key_down(in, SAGE_KEY_H);
        int kk = sage_input_key_down(in, SAGE_KEY_K);
        int kg = sage_input_key_down(in, SAGE_KEY_G);
        int kt = sage_input_key_down(in, SAGE_KEY_T);
        if (kh && !st->prev_keys[0]) sage_ai_emit_stimulus(st->ai, SAGE_STIM_HORN, center, 28.0f, 0.95f, 1.2f);
        if (kk && !st->prev_keys[1]) sage_ai_emit_stimulus(st->ai, SAGE_STIM_COLLISION, center, 32.0f, 1.0f, 1.5f);
        if (kg && !st->prev_keys[2]) st->show_debug = !st->show_debug;
        if (kt && !st->prev_keys[3]) st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        st->prev_keys[0] = kh; st->prev_keys[1] = kk; st->prev_keys[2] = kg; st->prev_keys[3] = kt;

        const SageKey wkeys[5] = { SAGE_KEY_1, SAGE_KEY_2, SAGE_KEY_3, SAGE_KEY_4, SAGE_KEY_5 };
        const SageWeatherPreset wpres[5] = {
            SAGE_WEATHER_CLEAR, SAGE_WEATHER_PARTLY_CLOUDY,
            SAGE_WEATHER_OVERCAST, SAGE_WEATHER_RAIN, SAGE_WEATHER_THUNDERSTORM
        };
        for (int i = 0; i < 5; ++i) {
            int down = sage_input_key_down(in, wkeys[i]);
            if (down && !st->prev_keys[4 + i]) sage_sky_set_weather(st->sky, wpres[i]);
            st->prev_keys[4 + i] = down;
        }
    }

    sage_sky_update(st->sky, dt);
    float focus[3] = { 0.0f, 0.0f, 0.0f };
    sage_ai_update(st->ai, focus, phys, st->sky, NULL, dt);

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_city_scene(st);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult city_init(SageApp* app, void* ud) {
    CityDemoState* st = static_cast<CityDemoState*>(ud);
    st->platform = sage_app_platform(app);
    st->cam_yaw = 0.65f;
    st->cam_dist = 38.0f;
    st->cam_height = 24.0f;
    st->show_debug = 1;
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

    SageSkyConfig sky_cfg = sage_sky_config_default();
    sky_cfg.initial_hour = 14.5f;
    sky_cfg.initial_preset = SAGE_WEATHER_CLEAR;
    st->sky = sage_sky_create(&sky_cfg, NULL);
    if (!st->sky) return SAGE_ERR_NOMEM;

    SageGpuDevice* gpu = sage_app_gpu(app);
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
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) {
            return SAGE_ERR_NOT_FOUND;
        }
    }

    int32_t out_w = 0, out_h = 0; float scale = 1.0f;
    sage_platform_output_size(st->platform, &out_w, &out_h, &scale);
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = out_w > 0 ? out_w : 960;
    rcfg.height = out_h > 0 ? out_h : 540;
    rcfg.shadow_map_size = 1024;
    rcfg.enable_shadows = 1;
    rcfg.enable_hdr_post = 1;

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
    if (sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_unit_box) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    SageAiWorldConfig aicfg = sage_ai_config_default();
    aicfg.max_peds = 20u;
    aicfg.max_traffic = 8u;
    st->nav = sage_ai_build_city_block_slice(&st->ai, &aicfg, NULL);
    if (!st->nav || !st->ai) return SAGE_ERR_NOMEM;

    /* Pre-warm ambient population on frame 0 */
    float focus[3] = { 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < 6; ++i) {
        sage_ai_update(st->ai, focus, sage_app_physics(app), st->sky, NULL, 1.0f / 30.0f);
    }

    if (gpu) sage_app_set_gpu_render(app, city_gpu_render, st);
    else (void)sage_renderer_set_shader(sage_app_renderer(app), city_ink_blit, st);
    return SAGE_OK;
}

extern "C" void city_shutdown(SageApp*, void* ud) {
    CityDemoState* st = static_cast<CityDemoState*>(ud);
    if (st->r3d && st->ai) {
        SageRender3DStats rstats;
        SageAiStats astats;
        sage_r3d_get_stats(st->r3d, &rstats);
        sage_ai_get_stats(st->ai, &astats);
        std::printf("M10 City Block Summary: frames=%llu, peds=%u (flee=%u shelter=%u), "
                    "traffic=%u (yielding=%u), reactions(horn=%u crash=%u weather=%u), "
                    "spawns=%u, GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered,
                    astats.active_peds, astats.fleeing_peds, astats.sheltered_peds,
                    astats.active_traffic, astats.cars_yielding,
                    astats.horn_reactions, astats.collision_reactions, astats.weather_reactions,
                    astats.total_spawns, rstats.gpu_time_ms);
    }
    sage_ai_world_destroy(st->ai);
    sage_nav_destroy(st->nav);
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
        std::snprintf(title_buf, sizeof(title_buf), "SAGE M10 · %s + %s (AI, Navmesh & City Block)",
                      sage_gpu_backend_name(cand), sage_phys_backend_name());
        app_cfg.title = title_buf;
        SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
        sdl_cfg.title = app_cfg.title;
        sdl_cfg.width = app_cfg.width;
        sdl_cfg.height = app_cfg.height;
        sdl_cfg.vsync = app_cfg.vsync;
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
    std::printf("Controls: WASD orbit/zoom, H horn, K collision, 1-5 weather, G debug, T ACES/AgX, Esc quit\n");

    CityDemoState state = {};
    state.pack_dir = pack_dir;
    state.bench_autopilot = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    const SageResult r = sage_app_run(app, city_init, city_frame, city_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
