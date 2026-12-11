/*
 * SAGE M5 Volumetric Sky, 24-Hour Timecycle & Storm Arena Demo (sage_sky_demo).
 *
 * Pure sage_platform + sage_asset (SAGEPAK2) + sage_sky + sage_render3d +
 * sage_phys (Jolt/Bullet) + sage_audio (QOA wind/rain stems & thunder cue).
 *
 * Controls:
 *   1..5       : Smoothly blend to Clear / Partly Cloudy / Overcast / Rain / Thunderstorm
 *   R          : Cycle regional timecycle override (GLOBAL / URBAN / COASTAL)
 *   L          : Trigger branching storm lightning + delayed thunder
 *   Space      : Pause / resume 24-hour time-lapse
 *   WASD/Arrows/Drag: Orbit camera (shared examples/raylib/common damped rig), Q/E/Wheel zoom
 *   C          : Cycle camera mode (orbital / free / first person)
 *   F1         : Toggle HUD strip
 *   G / T / V  : Debug physics wireframes / ACES-AgX tonemap / V-Sync
 */
#include "sage/sage_asset.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"
#include "sage/sage_ui.h"

#include "sage_demo.h" /* examples/raylib/common shared harness: damped camera rig + HUD strip */

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

static const uint32_t kNumDynamicBodies = 8u;

struct SkyDemoState {
    const char* pack_dir;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w;
    int32_t ink_h;

    SageMesh3D mesh_floor;
    SageMesh3D mesh_pillar;
    SageMesh3D mesh_crate;
    SageMesh3D mesh_sphere;
    SageMesh3D mesh_gltf_cube;

    SageEntity dynamic_entities[kNumDynamicBodies];
    int dynamic_is_sphere[kNumDynamicBodies];
    SageMaterial3D dynamic_mats[kNumDynamicBodies];

    /* Multi-stem QOA weather audio */
    SageAudioMixer* audio;
    SagePlatform* platform;
    SageAudioStem wind_stem;
    SageAudioStem rain_stem;
    SageAudioParameter storm_param;
    SageAudioEvent thunder_event;
    SageAudioEvent impact_event;
    float* wind_pcm;
    float* rain_pcm;
    float* thunder_pcm;
    float* impact_pcm;

    SageDemoCamera camera; /* damped orbit rig with idle auto-orbit */
    SageUiContext* ui;     /* shared HUD strip (sage_demo_hud) */
    SageShaderAssetView sh_ui_vs, sh_ui_fs;
    int ui_gpu_inited;
    int show_hud;
    float fps_ema;
    float sim_time;
    float time_scale;
    int paused_time;
    int show_debug;
    SageTonemapMode tonemap;
    int auto_weather_cycle;
    float weather_cycle_timer;

    int prev_keys[16];
    uint64_t frames_rendered;
    uint32_t lightning_count;
};

static void submit_sky_scene(SkyDemoState* st, SageApp* app) {
    SageWorld* world = sage_app_world(app);
    SageCamera3D cam = sage_r3d_camera_default();
    SageSunLight3D sun;
    sage_demo_camera_apply(&st->camera, &cam);
    SagePostConfig3D post = sage_r3d_post_default();
    SagePointLight3D pl;
    SageTransform tf;
    SageMaterial3D mat;
    const SageWeatherState* ws = sage_sky_state(st->sky);

    sage_r3d_sun_from_sky(st->sky, &sun);
    post.tonemap = st->tonemap;
    post.exposure = ws->is_night ? 1.35f : 1.04f;
    post.bloom_threshold = 1.05f;
    post.bloom_strength = 0.30f;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    /* Warm coastal beacon lanterns that glow softly at dusk/night */
    for (int i = 0; i < 2; ++i) {
        memset(&pl, 0, sizeof(pl));
        pl.position[0] = (i == 0) ? -5.5f : 5.5f;
        pl.position[1] = 2.8f;
        pl.position[2] = (i == 0) ? -4.5f : 4.5f;
        pl.radius = 12.0f;
        pl.color[0] = 1.0f; pl.color[1] = 0.68f; pl.color[2] = 0.32f;
        pl.intensity = ws->is_night ? 10.0f : 3.5f;
        (void)sage_r3d_add_point_light(st->r3d, &pl);
    }

    /* Warm coastal limestone plaza floor (receives moving cloud ground shadows!) */
    sage_transform_identity(&tf);
    mat = sage_r3d_material_default();
    mat.base_color[0] = 0.74f; mat.base_color[1] = 0.72f; mat.base_color[2] = 0.66f;
    mat.metallic = 0.0f; mat.roughness = 0.78f;
    (void)sage_r3d_submit_mesh(st->r3d, st->mesh_floor, &tf, &mat, 0);

    /* 28 GPU-instanced coastal colonnade pillars */
    for (int k = 0; k < 28; ++k) {
        float ang = (float)k * (6.283185f / 28.0f);
        sage_transform_identity(&tf);
        tf.position_m[0] = std::cos(ang) * 9.5f;
        tf.position_m[1] = 1.4f;
        tf.position_m[2] = std::sin(ang) * 9.5f;
        mat = sage_r3d_material_default();
        mat.base_color[0] = 0.70f; mat.base_color[1] = 0.68f; mat.base_color[2] = 0.64f;
        mat.metallic = (k % 4 == 0) ? 0.80f : 0.06f;
        mat.roughness = 0.25f + 0.08f * (float)(k % 5);
        (void)sage_r3d_submit_mesh(st->r3d, st->mesh_pillar, &tf, &mat, 1);
    }

    /* Beacon lantern emissive orbs */
    for (int i = 0; i < 2; ++i) {
        sage_transform_identity(&tf);
        tf.position_m[0] = (i == 0) ? -5.5f : 5.5f;
        tf.position_m[1] = 2.8f;
        tf.position_m[2] = (i == 0) ? -4.5f : 4.5f;
        tf.scale[0] = tf.scale[1] = tf.scale[2] = 0.42f;
        mat = sage_r3d_material_default();
        mat.base_color[0] = 1.0f; mat.base_color[1] = 0.72f; mat.base_color[2] = 0.35f;
        mat.emissive = ws->is_night ? 4.2f : 1.6f;
        (void)sage_r3d_submit_mesh(st->r3d, st->mesh_sphere, &tf, &mat, 0);
    }

    /* Dynamic Jolt 3D rigid bodies */
    for (uint32_t i = 0u; i < kNumDynamicBodies; ++i) {
        const SageTransform* body_tf = sage_ecs_transform_get(world, st->dynamic_entities[i]);
        if (!body_tf) continue;
        SageMesh3D mesh = st->dynamic_is_sphere[i]
                              ? st->mesh_sphere
                              : ((i % 2u == 0u && st->mesh_gltf_cube) ? st->mesh_gltf_cube : st->mesh_crate);
        (void)sage_r3d_submit_mesh(st->r3d, mesh, body_tf, &st->dynamic_mats[i], 1);
    }

    if (st->show_debug) {
        const float grid_c[3] = { 0.42f, 0.50f, 0.58f };
        const float dyn_c[3]  = { 0.14f, 0.88f, 0.36f };
        const float sta_c[3]  = { 0.24f, 0.54f, 0.92f };
        sage_r3d_debug_grid(st->r3d, 9.0f, 2.0f, 0.02f, grid_c);
        sage_r3d_debug_physics_world(st->r3d, world, dyn_c, sta_c);
    }
}

extern "C" SageResult sky_overlay_cb(SageGpuDevice* gpu,
                                     SageGpuRenderPass pass,
                                     int32_t width,
                                     int32_t height,
                                     void* user_data) {
    SkyDemoState* st = static_cast<SkyDemoState*>(user_data);
    if (!st || !st->ui || !st->show_hud) return SAGE_OK;
    if (!st->ui_gpu_inited &&
        sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK) {
        st->ui_gpu_inited = 1;
    }
    return st->ui_gpu_inited ? sage_ui_render_gpu(st->ui, gpu, width, height) : SAGE_OK;
}

extern "C" SageResult sky_gpu_render(SageApp* app,
                                     SageGpuDevice* /*gpu*/,
                                     int32_t width,
                                     int32_t height,
                                     float /*time_seconds*/,
                                     void* user_data) {
    SkyDemoState* st = static_cast<SkyDemoState*>(user_data);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, width, height);
    submit_sky_scene(st, app);
    SageResult res = sage_r3d_render(st->r3d);
    if (res == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
    }
    return res;
}

extern "C" void sky_ink_blit_shader(float out_rgba[4],
                                    float frag_x,
                                    float frag_y,
                                    float resolution_x,
                                    float resolution_y,
                                    float /*time_seconds*/,
                                    const SageRenderScene* /*scene*/,
                                    const void* user_data) {
    const SkyDemoState* st = static_cast<const SkyDemoState*>(user_data);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.65f; out_rgba[1] = 0.78f; out_rgba[2] = 0.88f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((frag_x / (resolution_x > 0.0f ? resolution_x : 1.0f)) * (float)st->ink_w);
    int sy = (int)((1.0f - (frag_y / (resolution_y > 0.0f ? resolution_y : 1.0f))) * (float)st->ink_h);
    if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
    if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
    const uint8_t* px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
    out_rgba[0] = (float)px[0] * (1.0f / 255.0f);
    out_rgba[1] = (float)px[1] * (1.0f / 255.0f);
    out_rgba[2] = (float)px[2] * (1.0f / 255.0f);
    out_rgba[3] = 1.0f;
}

extern "C" void sky_frame(SageApp* app, float dt, void* user_data) {
    SkyDemoState* st = static_cast<SkyDemoState*>(user_data);
    const SageInput* in = sage_app_input(app);
    SagePhysicsWorld* phys = sage_app_physics(app);

    st->sim_time += dt;

    /* Handle keyboard controls (camera keys belong to the shared rig below) */
    if (in) {
        if (sage_input_key_pressed(in, SAGE_KEY_F1)) st->show_hud = !st->show_hud;

        const SageKey pkeys[5] = { SAGE_KEY_1, SAGE_KEY_2, SAGE_KEY_3, SAGE_KEY_4, SAGE_KEY_5 };
        for (int p = 0; p < 5; ++p) {
            int down = sage_input_key_down(in, pkeys[p]);
            if (down && !st->prev_keys[p]) {
                st->auto_weather_cycle = 0;
                sage_sky_transition_to(st->sky, static_cast<SageWeatherPreset>(p), 3.0f);
                std::printf("Weather -> %s\n", sage_sky_preset_name(static_cast<SageWeatherPreset>(p)));
            }
            st->prev_keys[p] = down;
        }
        int r_down = sage_input_key_down(in, SAGE_KEY_R);
        if (r_down && !st->prev_keys[5]) {
            SageSkyRegion next_reg = static_cast<SageSkyRegion>(
                (sage_sky_state(st->sky)->active_region + 1) % SAGE_SKY_REGION_COUNT);
            sage_sky_set_region(st->sky, next_reg, 2.0f);
            std::printf("Region -> %s\n", sage_sky_region_name(next_reg));
        }
        st->prev_keys[5] = r_down;

        int l_down = sage_input_key_down(in, SAGE_KEY_L);
        if (l_down && !st->prev_keys[6]) {
            /* Strike behind the subject, opposite the camera's current orbit angle. */
            const float* cp = st->camera.out_position;
            const float* ct = st->camera.out_target;
            sage_sky_trigger_lightning(st->sky, std::atan2(cp[0] - ct[0], cp[2] - ct[2]) + 3.14159f, 380.0f);
            st->lightning_count++;
        }
        st->prev_keys[6] = l_down;

        int sp_down = sage_input_key_down(in, SAGE_KEY_SPACE);
        if (sp_down && !st->prev_keys[7]) {
            st->paused_time = !st->paused_time;
            sage_sky_set_time_scale(st->sky, st->paused_time ? 0.0f : st->time_scale);
        }
        st->prev_keys[7] = sp_down;

        int g_down = sage_input_key_down(in, SAGE_KEY_G);
        if (g_down && !st->prev_keys[8]) st->show_debug = !st->show_debug;
        st->prev_keys[8] = g_down;

        int t_down = sage_input_key_down(in, SAGE_KEY_T);
        if (t_down && !st->prev_keys[9]) {
            st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        }
        st->prev_keys[9] = t_down;
    }

    /* Gentle camera orbit (rig auto-orbit) + time-lapse weather showcase */
    sage_demo_camera_update(&st->camera, in, dt, 0);
    if (dt > 0.0f) st->fps_ema = st->fps_ema > 0.0f ? st->fps_ema + (1.0f / dt - st->fps_ema) * 0.1f : 1.0f / dt;
    int32_t hud_w = st->ink_readback ? st->ink_w : 1280, hud_h = st->ink_readback ? st->ink_h : 720;
    if (!st->ink_readback) sage_platform_output_size(st->platform, &hud_w, &hud_h, NULL);
    if (st->ui && in) {
        char title[96];
        std::snprintf(title, sizeof(title), "M5 SKY  %s",
                      sage_sky_preset_name(sage_sky_state(st->sky)->target_preset));
        sage_ui_update(st->ui, in, hud_w, hud_h, dt);
        SageDemoHud hud = {};
        hud.title = title;
        hud.fps = st->fps_ema;
        hud.frame_ms = st->fps_ema > 0.0f ? 1000.0f / st->fps_ema : 0.0f;
        hud.camera_mode = sage_demo_camera_mode_name(st->camera.mode);
        hud.camera_key = "C";
        hud.mode_age_s = st->camera.mode_age_s;
        hud.hint = "1-5 WEATHER  L LIGHTNING  SPACE PAUSE  F1 HUD";
        sage_demo_hud_draw(st->ui, hud_w, hud_h, &hud);
    }

    if (st->auto_weather_cycle) {
        st->weather_cycle_timer += dt;
        if (st->weather_cycle_timer >= 6.0f) {
            st->weather_cycle_timer = 0.0f;
            SageWeatherPreset next = static_cast<SageWeatherPreset>(
                (sage_sky_state(st->sky)->target_preset + 1) % SAGE_WEATHER_PRESET_COUNT);
            sage_sky_transition_to(st->sky, next, 3.0f);
        }
    }

    int prev_lit = sage_sky_state(st->sky)->lightning_active;
    sage_sky_update(st->sky, dt);
    if (!prev_lit && sage_sky_state(st->sky)->lightning_active) {
        st->lightning_count++;
    }

    /* Drive multi-stem adaptive weather audio (wind, rain, thunder) */
    if (st->audio && sage_platform_audio_lock(st->platform) == SAGE_OK) {
        sage_sky_apply_audio(st->sky, st->audio,
                             st->wind_stem, st->rain_stem,
                             st->storm_param, st->thunder_event);
        sage_platform_audio_unlock(st->platform);
    }

    /* Periodic impulse so Jolt bodies tumble across wet/dry limestone */
    if (phys && std::fmod(st->sim_time, 4.0f) < dt) {
        uint32_t idx = (uint32_t)(st->sim_time * 0.5f) % kNumDynamicBodies;
        float wind_push = sage_sky_state(st->sky)->wind_speed_mps * 0.18f;
        float vel[3] = {
            sage_sky_state(st->sky)->wind_dir[0] * wind_push + std::sin(st->sim_time) * 2.0f,
            5.8f,
            sage_sky_state(st->sky)->wind_dir[1] * wind_push + std::cos(st->sim_time) * 2.0f
        };
        float avel[3] = { 1.8f, 1.2f, -1.4f };
        (void)sage_phys_body_set_velocity(phys, st->dynamic_entities[idx], vel, avel);
    }

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_sky_scene(st, app);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            if (st->show_hud && st->ui) {
                sage_ui_rasterize_rgba8(st->ui, st->ink_readback, st->ink_w, st->ink_h, st->ink_w * 4);
            }
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult sky_init(SageApp* app, void* user_data) {
    SkyDemoState* st = static_cast<SkyDemoState*>(user_data);
    SageWorld* world = sage_app_world(app);
    SageAudioMixer* audio = sage_app_audio(app);
    SageGpuDevice* gpu = sage_app_gpu(app);

    st->audio = audio;
    st->platform = sage_app_platform(app);
    {
        /* Pre-harness framing: yaw .55, pitch .12, 14.5 m, slightly upward gaze so
         * volumetric clouds, sun/moon and lightning fill the upper frame. */
        SageDemoCameraConfig cc = sage_demo_camera_config_default();
        const float yaw = 0.55f, pitch = 0.12f, dist = 14.5f;
        cc.position[0] = dist * std::cos(pitch) * std::sin(yaw);
        cc.position[1] = 2.0f + dist * std::sin(pitch) * 0.45f;
        cc.position[2] = dist * std::cos(pitch) * std::cos(yaw);
        cc.target[1] = 3.2f;
        cc.fov_y_degrees = 56.0f;
        cc.min_distance = 6.0f;
        cc.max_distance = 40.0f;
        cc.min_elevation_deg = -10.0f;
        cc.max_elevation_deg = 35.0f;
        cc.key_turn_speed = 1.3f;
        cc.auto_orbit_speed = 0.16f;
        sage_demo_camera_init(&st->camera, &cc);
    }
    st->show_hud = 1;
    st->time_scale = 0.80f; /* 30 seconds per full 24h cycle */
    st->auto_weather_cycle = 1;
    st->show_debug = 0;
    st->tonemap = SAGE_TONEMAP_ACES;

    /* Mount demo.sagepack via SageVfs */
    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        std::fprintf(stderr, "Failed to mount %s/demo.sagepack\n", st->pack_dir);
        return SAGE_ERR_NOT_FOUND;
    }

    /* Create SageSky & load SAGEBIN1 timecycle schema */
    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 16.0f; /* Start near golden hour -> sunset -> night -> dawn */
    scfg.time_scale_hours_per_sec = st->time_scale;
    scfg.initial_preset = SAGE_WEATHER_PARTLY_CLOUDY;
    scfg.initial_region = SAGE_SKY_REGION_COASTAL;
    st->sky = sage_sky_create(&scfg, NULL);
    if (!st->sky) return SAGE_ERR_NOMEM;

    SageAssetHandle h_tc = 0u;
    SageSchemaView tc_view = {};
    if (sage_asset_load(st->assets, "config/timecycle", SAGE_ASSET_SCHEMA, &h_tc) == SAGE_OK &&
        sage_asset_get_schema(st->assets, h_tc, &tc_view) == SAGE_OK) {
        (void)sage_sky_load_schema(st->sky, &tc_view);
    }

    /* Shared HUD strip shaders (optional: the demo runs without a HUD if missing) */
    {
        SageAssetHandle hv = 0u, hf = 0u;
        if (sage_asset_load(st->assets, "shaders/ui.vert", SAGE_ASSET_SHADER, &hv) == SAGE_OK &&
            sage_asset_get_shader(st->assets, hv, &st->sh_ui_vs) == SAGE_OK &&
            sage_asset_load(st->assets, "shaders/ui.frag", SAGE_ASSET_SHADER, &hf) == SAGE_OK &&
            sage_asset_get_shader(st->assets, hf, &st->sh_ui_fs) == SAGE_OK) {
            st->ui = sage_ui_create(NULL);
        }
    }

    /* Load all 12 M4+M5 shaders */
    static const char* kShaderNames[12] = {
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
        if (sage_asset_load(st->assets, kShaderNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) {
            std::fprintf(stderr, "Missing M5 shader asset: %s\n", kShaderNames[i]);
            return SAGE_ERR_NOT_FOUND;
        }
    }

    /* Decode multi-stem QOA weather audio (wind, rain, thunder, impact) */
    SageAssetHandle h_bank = 0u;
    SageAudioBankView bv = {};
    if (audio &&
        sage_asset_load(st->assets, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &h_bank) == SAGE_OK &&
        sage_asset_get_audio_bank(st->assets, h_bank, &bv) == SAGE_OK) {
        auto decode = [&](const char* name, float** out_buf, uint32_t* out_fr, uint32_t* out_ch) {
            uint32_t idx = 0u;
            if (sage_audio_bank_find_stream(&bv, name, &idx) != SAGE_OK) return;
            const SageAudioStreamEntry& se = bv.streams[idx];
            float* buf = static_cast<float*>(sage_alloc(NULL, (size_t)se.frame_count * se.channels * sizeof(float)));
            if (!buf) return;
            uint32_t got = 0u;
            if (sage_audio_bank_decode_f32(&bv, idx, 0u, se.frame_count, buf, &got) == SAGE_OK && got > 0u) {
                *out_buf = buf; *out_fr = got; *out_ch = se.channels;
            } else {
                sage_free(NULL, buf);
            }
        };
        uint32_t wf = 0u, wc = 1u, rf = 0u, rc = 1u, tf = 0u, tc = 1u, imf = 0u, imc = 1u;
        decode("wind",    &st->wind_pcm,    &wf,  &wc);
        decode("rain",    &st->rain_pcm,    &rf,  &rc);
        decode("thunder", &st->thunder_pcm, &tf,  &tc);
        decode("impact",  &st->impact_pcm,  &imf, &imc);

        if (sage_platform_audio_lock(st->platform) == SAGE_OK) {
            SageAudioBus wbus = 0u;
            if (sage_audio_bus_create(audio, "weather", &wbus) == SAGE_OK) {
                (void)sage_audio_parameter_create(audio, "storm", 0.0f, &st->storm_param);
                if (st->wind_pcm && wf > 0u) {
                    SageAudioClip c = 0u;
                    if (sage_audio_clip_register(audio, st->wind_pcm, wf, wc, &c) == SAGE_OK) {
                        (void)sage_audio_stem_create(audio, "wind", c, wbus, &st->wind_stem);
                    }
                }
                if (st->rain_pcm && rf > 0u) {
                    SageAudioClip c = 0u;
                    if (sage_audio_clip_register(audio, st->rain_pcm, rf, rc, &c) == SAGE_OK) {
                        (void)sage_audio_stem_create(audio, "rain", c, wbus, &st->rain_stem);
                    }
                }
                if (st->thunder_pcm && tf > 0u) {
                    SageAudioClip c = 0u;
                    if (sage_audio_clip_register(audio, st->thunder_pcm, tf, tc, &c) == SAGE_OK) {
                        (void)sage_audio_event_create(audio, "thunder", c, wbus,
                                                      0.1f, 1.0f, 0.85f, 0.88f, 1.12f, 3u,
                                                      &st->thunder_event);
                    }
                }
                if (st->impact_pcm && imf > 0u) {
                    SageAudioClip c = 0u;
                    if (sage_audio_clip_register(audio, st->impact_pcm, imf, imc, &c) == SAGE_OK &&
                        sage_audio_event_create(audio, "impact", c, wbus,
                                                0.4f, 12.0f, 0.35f, 0.85f, 1.2f, 6u,
                                                &st->impact_event) == SAGE_OK) {
                        SageAudioContactProfile cp = {};
                        cp.material_tag_a = 1u; cp.material_tag_b = 2u;
                        cp.signal = SAGE_AUDIO_CONTACT_IMPULSE;
                        cp.minimum_signal = 0.7f; cp.full_gain_signal = 14.0f;
                        cp.cooldown_seconds = 0.12f; cp.event = st->impact_event;
                        (void)sage_audio_contact_profile_set(audio, &cp);
                    }
                }
                (void)sage_audio_music_start(audio, 1);
            }
            sage_platform_audio_unlock(st->platform);
        }
    }

    /* Static arena floor & walls + 8 dynamic Jolt rigid bodies */
    {
        SageEntity e = sage_ecs_entity_create(world);
        SageTransform tf; SagePhysicsBody pb = {};
        sage_transform_identity(&tf);
        tf.position_m[1] = -0.5f;
        pb.shape = SAGE_PHYSICS_SHAPE_BOX; pb.flags = SAGE_PHYSICS_BODY_STATIC;
        pb.dimensions_m[0] = 11.0f; pb.dimensions_m[1] = 0.5f; pb.dimensions_m[2] = 11.0f;
        pb.restitution = 0.50f; pb.friction = sage_sky_friction_for_surface(st->sky, 0.55f);
        pb.material_tag = 1u;
        (void)sage_ecs_transform_set(world, e, &tf);
        (void)sage_ecs_physics_body_set(world, e, &pb);
    }

    static const float kPalette[4][3] = {
        { 0.86f, 0.34f, 0.26f }, { 0.24f, 0.58f, 0.76f },
        { 0.88f, 0.70f, 0.26f }, { 0.80f, 0.82f, 0.86f }
    };
    for (uint32_t i = 0u; i < kNumDynamicBodies; ++i) {
        SageEntity e = sage_ecs_entity_create(world);
        SageTransform tf; SagePhysicsBody pb = {};
        float ang = (float)i * (6.283185f / (float)kNumDynamicBodies);
        sage_transform_identity(&tf);
        tf.position_m[0] = std::cos(ang) * 3.2f;
        tf.position_m[1] = 1.8f + 0.8f * (float)i;
        tf.position_m[2] = std::sin(ang) * 3.2f;
        st->dynamic_is_sphere[i] = (i % 2u == 1u);
        pb.shape = st->dynamic_is_sphere[i] ? SAGE_PHYSICS_SHAPE_SPHERE : SAGE_PHYSICS_SHAPE_BOX;
        pb.mass_kg = 2.0f; pb.restitution = 0.58f; pb.friction = 0.42f; pb.material_tag = 2u;
        pb.dimensions_m[0] = pb.dimensions_m[1] = pb.dimensions_m[2] = st->dynamic_is_sphere[i] ? 0.58f : 0.52f;
        (void)sage_ecs_transform_set(world, e, &tf);
        (void)sage_ecs_physics_body_set(world, e, &pb);
        st->dynamic_entities[i] = e;

        SageMaterial3D m = sage_r3d_material_default();
        const float* rgb = kPalette[i % 4u];
        m.base_color[0] = rgb[0]; m.base_color[1] = rgb[1]; m.base_color[2] = rgb[2];
        m.metallic = (i % 4u >= 2u) ? 0.85f : 0.10f;
        m.roughness = 0.20f + 0.14f * (float)(i % 4u);
        st->dynamic_mats[i] = m;
    }

    /* Create 3D renderer with M5 volumetric sky attached */
    int32_t out_w = 960, out_h = 540;
    float scale = 1.0f;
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
        if (!st->ink_gpu) return SAGE_ERR_RENDER;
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
    sage_r3d_set_overlay_callback(st->r3d, sky_overlay_cb, st);

    /* Upload SAGETEX1 CloudMapA/B from demo.sagepack */
    SageAssetHandle h_cm = 0u;
    SageTextureAssetView cmv = {};
    if (sage_asset_load(st->assets, "textures/cloud_map", SAGE_ASSET_TEXTURE, &h_cm) == SAGE_OK &&
        sage_asset_get_texture(st->assets, h_cm, &cmv) == SAGE_OK) {
        const uint8_t* rgba = NULL;
        size_t rsz = 0u;
        if (sage_asset_texture_get_mip(&cmv, 0u, SAGE_GPU_FORMAT_RGBA8_UNORM, &rgba, &rsz) == SAGE_OK &&
            rgba && rsz >= (size_t)cmv.width * cmv.height * 4u) {
            (void)sage_r3d_set_cloud_map_rgba8(st->r3d, rgba, cmv.width, cmv.height);
        }
    }

    if (sage_r3d_mesh_create_plane(st->r3d, 22.0f, 22.0f, &st->mesh_floor) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 0.72f, 2.8f, 0.72f, &st->mesh_pillar) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.05f, 1.05f, 1.05f, &st->mesh_crate) != SAGE_OK ||
        sage_r3d_mesh_create_sphere(st->r3d, 0.58f, 16u, 24u, &st->mesh_sphere) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    SageAssetHandle h_mesh = 0u;
    SageMeshAssetView mv = {};
    if (sage_asset_load(st->assets, "meshes/arena_cube", SAGE_ASSET_MESH, &h_mesh) == SAGE_OK &&
        sage_asset_get_mesh(st->assets, h_mesh, &mv) == SAGE_OK) {
        (void)sage_r3d_mesh_create_from_view(st->r3d, &mv, &st->mesh_gltf_cube);
    }

    if (gpu) {
        sage_app_set_gpu_render(app, sky_gpu_render, st);
    } else {
        (void)sage_renderer_set_shader(sage_app_renderer(app), sky_ink_blit_shader, st);
    }
    return SAGE_OK;
}

extern "C" void sky_shutdown(SageApp* /*app*/, void* user_data) {
    SkyDemoState* st = static_cast<SkyDemoState*>(user_data);
    if (st->r3d && st->sky) {
        SageRender3DStats stats;
        const SageWeatherState* ws = sage_sky_state(st->sky);
        sage_r3d_get_stats(st->r3d, &stats);
        std::printf("M5 Sky Summary: frames=%llu, time=%.2fh, weather=%s (%s), cloud=%.0f%%, "
                    "wet=%.0f%%, lightning=%u, draws=%u, VRAM=%.2f/%.0f MiB, GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered,
                    ws->time_of_day_hours,
                    sage_sky_preset_name(ws->current_preset),
                    sage_sky_region_name(ws->active_region),
                    ws->cloud_coverage * 100.0f,
                    ws->wetness * 100.0f,
                    (unsigned)st->lightning_count,
                    (unsigned)stats.draw_calls,
                    (double)stats.vram_used_bytes / (1024.0 * 1024.0),
                    (double)stats.vram_budget_bytes / (1024.0 * 1024.0),
                    stats.gpu_time_ms);
    }
    if (st->ui) sage_ui_destroy(st->ui);
    sage_r3d_destroy(st->r3d);
    sage_sky_destroy(st->sky);
    sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_asset_manager_destroy(st->assets);
    sage_free(NULL, st->wind_pcm);
    sage_free(NULL, st->rain_pcm);
    sage_free(NULL, st->thunder_pcm);
    sage_free(NULL, st->impact_pcm);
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

    app_cfg.ecs.max_entities = 64u;
    app_cfg.physics.gravity_mps2[0] = 0.0f;
    app_cfg.physics.gravity_mps2[1] = -9.81f;
    app_cfg.physics.gravity_mps2[2] = 0.0f;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) {
            app_cfg.vsync = SAGE_VSYNC_OFF;
        } else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* val = argv[i] + 10;
            if (std::strcmp(val, "vulkan") == 0 || std::strcmp(val, "vk") == 0) requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            else if (std::strcmp(val, "gl") == 0 || std::strcmp(val, "gles") == 0) requested_gpu = SAGE_GPU_BACKEND_GL;
            else if (std::strcmp(val, "ink") == 0) requested_gpu = SAGE_GPU_BACKEND_INK;
            else if (std::strcmp(val, "auto") == 0) requested_gpu = SAGE_GPU_BACKEND_AUTO;
            else return 1;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) {
            pack_dir = argv[i] + 11;
        } else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) {
            app_cfg.bench_seconds = std::atof(argv[i] + 16);
        }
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
    SageGpuBackend active_backend = SAGE_GPU_BACKEND_INK;
    char title_buf[128];

    for (int t = 0; t < try_count && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf),
                      "SAGE M5 · %s + %s (Volumetric Sky & Timecycle)",
                      sage_gpu_backend_name(cand),
                      sage_phys_backend_name());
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

        SagePlatform* platform = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!platform) continue;
        app = sage_app_create(platform, &app_cfg, NULL);
        if (!app) { sage_platform_destroy(platform); continue; }
        active_backend = cand;
    }
    if (!app) {
        std::fprintf(stderr, "SAGE M5 sky demo failed to initialize graphics backend\n");
        return 1;
    }

    if (sage_app_gpu(app)) {
        SageGpuInfo gi;
        sage_gpu_device_info(sage_app_gpu(app), &gi);
        std::printf("GPU backend: %s (%s, %s)\n",
                    sage_gpu_backend_name(gi.backend), gi.device_name, gi.api_version);
    } else {
        std::printf("GPU backend: %s (CPU Ink fallback)\n", sage_gpu_backend_name(active_backend));
    }
    std::printf("Controls: 1-5 weather, R region, L lightning, Space pause 24h, WASD/drag orbit, Q/E/wheel zoom, C camera, F1 HUD, G debug, T ACES/AgX, Esc quit\n");

    SkyDemoState state = {};
    state.pack_dir = pack_dir;
    const SageResult result = sage_app_run(app, sky_init, sky_frame, sky_shutdown, &state);
    sage_app_destroy(app);
    return (result == SAGE_OK) ? 0 : 1;
}
