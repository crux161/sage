/*
 * SAGE M8 Audio Parity & Tunnel Acoustic Sandbox Demo (sage_audio_demo).
 *
 * Drive a vehicle along a rain-swept coastal highway straight into a concrete
 * mountain tunnel under the M5 volumetric sky:
 *   - Exterior storm/rain/wind ambiance occludes & low-passes inside the tunnel
 *   - 4-line Hadamard FDN tunnel reverb swells dynamically on entry
 *   - 3D spatial Doppler emergency beacon sits near the tunnel portal
 *   - Bar/beat-quantized music stems crossfade smoothly with vehicle speed
 *   - Data-driven in-vehicle radio scheduler (KUMO FM 98.7 / NEKO LO-FI 104.3)
 *
 * Controls:
 *   W/S/A/D or Arrows : Drive / Steer through the tunnel
 *   R                 : Cycle in-vehicle radio stations (OFF -> KUMO FM -> NEKO LO-FI)
 *   B                 : Queue beat-quantized musical stinger
 *   1..5              : Weather preset (Clear..Thunderstorm)
 *   G / T / Esc       : Debug draw / ACES-AgX / Quit
 */
#include "sage/sage_asset.h"
#include "sage/sage_audio.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_radio.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"
#include "sage/sage_vehicle.h"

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

struct AudioDemoState {
    const char* pack_dir;
    int bench_autopilot;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageVehicle* vehicle;
    SageRadio* radio;
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;

    SageMesh3D m_road, m_tunnel_wall, m_tunnel_roof, m_chassis, m_beacon;
    SageEntity car_entity;

    SageAudioMixer* audio;
    SagePlatform* platform;
    SageAudioBus ext_bus, music_bus, radio_bus, sfx_bus;
    SageAudioBankStream *s_wind, *s_rain, *s_cruise, *s_pursuit, *s_beacon, *s_stinger;
    SageAudioStem wind_stem, rain_stem, cruise_stem, pursuit_stem;
    SageAudioParameter speed_param;
    SageAudioEvent stinger_ev, beacon_ev;
    SageAudioVoiceHandle beacon_voice;
    SageAudioReverbZone tunnel_zone;

    float cam_pos[3];
    float sim_time;
    int high_speed_music;
    int show_debug;
    SageTonemapMode tonemap;
    int prev_keys[8];
    uint64_t frames_rendered;
    float peak_tunnel_wet;
    float peak_ext_occ;
};

static void add_static_box(SageWorld* world, SagePhysicsWorld* phys,
                           float x, float y, float z, float hx, float hy, float hz) {
    SageEntity e = sage_ecs_entity_create(world);
    SageTransform tf; sage_transform_identity(&tf);
    tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
    SagePhysicsBody pb = {};
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.flags = SAGE_PHYSICS_BODY_STATIC;
    pb.collision_layer = SAGE_PHYS_LAYER_STATIC;
    pb.collision_mask = SAGE_PHYS_MASK_ALL;
    pb.friction = 0.9f;
    pb.material_tag = 10u;
    pb.dimensions_m[0] = hx; pb.dimensions_m[1] = hy; pb.dimensions_m[2] = hz;
    (void)sage_ecs_transform_set(world, e, &tf);
    (void)sage_ecs_physics_body_set(world, e, &pb);
    (void)sage_phys_body_add(phys, e);
}

static void submit_scene(AudioDemoState* st, SageApp* app) {
    SageWorld* world = sage_app_world(app);
    const SageTransform* car_tf = sage_ecs_transform_get(world, st->car_entity);
    SageCamera3D cam = sage_r3d_camera_default();
    SageSunLight3D sun;
    SagePostConfig3D post = sage_r3d_post_default();

    if (car_tf) {
        const float back[3] = { 0.0f, 3.0f, 7.2f };
        float off[3];
        quat_rot(car_tf->rotation_xyzw, back, off);
        for (int k = 0; k < 3; ++k) {
            float target = car_tf->position_m[k] + off[k];
            st->cam_pos[k] += (target - st->cam_pos[k]) * 0.16f;
        }
        cam.position[0] = st->cam_pos[0];
        cam.position[1] = st->cam_pos[1] < 1.5f ? 1.5f : st->cam_pos[1];
        cam.position[2] = st->cam_pos[2];
        cam.target[0] = car_tf->position_m[0];
        cam.target[1] = car_tf->position_m[1] + 0.9f;
        cam.target[2] = car_tf->position_m[2] - 4.0f;
        cam.fov_y_degrees = 58.0f;
    }

    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 42.0f;
    post.tonemap = st->tonemap;
    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    /* Highway */
    {
        SageTransform tf; sage_transform_identity(&tf);
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.22f; mat.base_color[1] = 0.23f; mat.base_color[2] = 0.25f;
        mat.roughness = 0.72f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_road, &tf, &mat, 0);
    }

    /* Concrete tunnel walls & roof (Z in [-52, -10]) */
    {
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.44f; mat.base_color[1] = 0.45f; mat.base_color[2] = 0.47f;
        mat.roughness = 0.85f;
        SageTransform tf;
        sage_transform_identity(&tf);
        tf.position_m[0] = -6.2f; tf.position_m[1] = 2.6f; tf.position_m[2] = -31.0f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_tunnel_wall, &tf, &mat, 1);
        tf.position_m[0] =  6.2f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_tunnel_wall, &tf, &mat, 1);
        sage_transform_identity(&tf);
        tf.position_m[0] = 0.0f; tf.position_m[1] = 5.4f; tf.position_m[2] = -31.0f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_tunnel_roof, &tf, &mat, 1);
    }

    /* Glowing 3D Doppler siren beacon at tunnel entrance */
    {
        SageTransform tf; sage_transform_identity(&tf);
        tf.position_m[0] = 4.5f; tf.position_m[1] = 1.6f; tf.position_m[2] = -8.5f;
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.98f; mat.base_color[1] = 0.22f; mat.base_color[2] = 0.16f;
        mat.emissive = 1.6f + 0.8f * std::sin(st->sim_time * 8.0f);
        (void)sage_r3d_submit_mesh(st->r3d, st->m_beacon, &tf, &mat, 0);
    }

    /* Car chassis */
    if (car_tf) {
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.12f; mat.base_color[1] = 0.52f; mat.base_color[2] = 0.88f;
        mat.metallic = 0.65f; mat.roughness = 0.28f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_chassis, car_tf, &mat, 1);
    }

    if (st->show_debug) {
        sage_vehicle_debug_draw(st->vehicle, st->r3d);
        float zmin[3] = { -5.8f, 0.0f, -52.0f };
        float zmax[3] = {  5.8f, 5.2f, -10.0f };
        float zcol[3] = { 0.95f, 0.55f, 0.15f };
        sage_r3d_debug_aabb(st->r3d, zmin, zmax, zcol);
    }
}

extern "C" SageResult audio_gpu_render(SageApp* app, SageGpuDevice*,
                                       int32_t w, int32_t h, float, void* ud) {
    AudioDemoState* st = static_cast<AudioDemoState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_scene(st, app);
    SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
    }
    return r;
}

extern "C" void audio_ink_blit(float out_rgba[4], float fx, float fy,
                               float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const AudioDemoState* st = static_cast<const AudioDemoState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.5f; out_rgba[1] = 0.6f; out_rgba[2] = 0.7f; out_rgba[3] = 1.0f;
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

extern "C" void audio_frame(SageApp* app, float dt, void* ud) {
    AudioDemoState* st = static_cast<AudioDemoState*>(ud);
    const SageInput* in = sage_app_input(app);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageVehicleInput vin = {};

    st->sim_time += dt;
    if (st->bench_autopilot) {
        vin.throttle = 1.0f; /* Drive straight into the tunnel! */
    } else if (in) {
        if (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP)) vin.throttle = 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_S) || sage_input_key_down(in, SAGE_KEY_DOWN)) vin.brake = 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT)) vin.steer -= 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT)) vin.steer += 1.0f;

        int kr = sage_input_key_down(in, SAGE_KEY_R);
        if (kr && !st->prev_keys[0] && st->radio) {
            if (sage_platform_audio_lock(st->platform) == SAGE_OK) {
                (void)sage_radio_next_station(st->radio);
                const SageRadioState* rs = sage_radio_state(st->radio);
                std::printf("Radio -> %s (%.1f MHz)\n", rs->station_name, rs->frequency_mhz);
                sage_platform_audio_unlock(st->platform);
            }
        }
        st->prev_keys[0] = kr;

        int kb = sage_input_key_down(in, SAGE_KEY_B);
        if (kb && !st->prev_keys[1] && st->audio) {
            if (sage_platform_audio_lock(st->platform) == SAGE_OK) {
                (void)sage_audio_stinger_queue(st->audio, st->stinger_ev, 1.0f, SAGE_AUDIO_QUANTIZE_NEXT_BEAT);
                sage_platform_audio_unlock(st->platform);
            }
        }
        st->prev_keys[1] = kb;

        int kg = sage_input_key_down(in, SAGE_KEY_G);
        if (kg && !st->prev_keys[2]) st->show_debug = !st->show_debug;
        st->prev_keys[2] = kg;

        int kt = sage_input_key_down(in, SAGE_KEY_T);
        if (kt && !st->prev_keys[3]) {
            st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        }
        st->prev_keys[3] = kt;
    }

    sage_sky_update(st->sky, dt);
    sage_vehicle_step(st->vehicle, world, phys, st->sky, &vin, dt);

    const SageTransform* car_tf = sage_ecs_transform_get(world, st->car_entity);
    const SageVehicleTelemetry* tel = sage_vehicle_telemetry(st->vehicle);

    if (st->audio && car_tf && sage_platform_audio_lock(st->platform) == SAGE_OK) {
        /* Update 3D audio listener from vehicle pose + velocity */
        SageAudioListener lis = sage_audio_listener_default();
        memcpy(lis.position_m, car_tf->position_m, sizeof(float) * 3u);
        lis.position_m[1] += 1.2f;
        float lv[3] = {0}, av[3] = {0};
        (void)sage_phys_body_get_velocity(phys, st->car_entity, lv, av);
        memcpy(lis.velocity_mps, lv, sizeof(float) * 3u);
        const float fwd_l[3] = { 0.0f, 0.0f, -1.0f };
        quat_rot(car_tf->rotation_xyzw, fwd_l, lis.forward);
        (void)sage_audio_listener_set(st->audio, &lis);

        /* Physics raycast occlusion + tunnel FDN reverb zone update */
        sage_audio_occlusion_update(st->audio, phys, SAGE_PHYS_LAYER_STATIC, st->car_entity, dt);

        /* Crossfade music stems with vehicle speed on beat boundaries! */
        float speed_kmh = tel ? tel->speed_kmh : 0.0f;
        (void)sage_audio_parameter_fade(st->audio, st->speed_param, speed_kmh, 0.15f);
        if (speed_kmh > 35.0f && !st->high_speed_music) {
            st->high_speed_music = 1;
            (void)sage_audio_stem_fade_quantized(st->audio, st->pursuit_stem, 0.55f, 0.4f, SAGE_AUDIO_QUANTIZE_NEXT_BEAT);
            (void)sage_audio_stinger_queue(st->audio, st->stinger_ev, 0.9f, SAGE_AUDIO_QUANTIZE_NEXT_BEAT);
        } else if (speed_kmh < 22.0f && st->high_speed_music) {
            st->high_speed_music = 0;
            (void)sage_audio_stem_fade_quantized(st->audio, st->pursuit_stem, 0.0f, 0.5f, SAGE_AUDIO_QUANTIZE_NEXT_BEAT);
        }

        if (st->radio) {
            sage_radio_update(st->radio, st->sky, dt);
        }

        SageAudioStats ast;
        sage_audio_get_stats(st->audio, &ast);
        if (ast.reverb_wet > st->peak_tunnel_wet) st->peak_tunnel_wet = ast.reverb_wet;
        if (ast.exterior_occlusion > st->peak_ext_occ) st->peak_ext_occ = ast.exterior_occlusion;

        sage_platform_audio_unlock(st->platform);
    }

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_scene(st, app);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult audio_init(SageApp* app, void* ud) {
    AudioDemoState* st = static_cast<AudioDemoState*>(ud);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageAudioMixer* audio = sage_app_audio(app);
    SageGpuDevice* gpu = sage_app_gpu(app);

    st->audio = audio;
    st->platform = sage_app_platform(app);
    st->show_debug = 1;
    st->tonemap = SAGE_TONEMAP_ACES;
    st->cam_pos[0] = 0.0f; st->cam_pos[1] = 3.5f; st->cam_pos[2] = 22.0f;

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
    scfg.initial_hour = 17.5f;
    scfg.initial_preset = SAGE_WEATHER_RAIN;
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

    /* Static world colliders: highway floor + concrete tunnel walls + roof */
    add_static_box(world, phys, 0.0f, -0.5f, -20.0f, 30.0f, 0.5f, 90.0f);
    add_static_box(world, phys, -6.2f, 2.6f, -31.0f, 0.5f, 2.6f, 21.0f);
    add_static_box(world, phys,  6.2f, 2.6f, -31.0f, 0.5f, 2.6f, 21.0f);
    add_static_box(world, phys,  0.0f, 5.4f, -31.0f, 6.8f, 0.4f, 21.0f);

    /* Vehicle */
    {
        SageVehicleConfig vcfg = sage_vehicle_config_default();
        st->car_entity = sage_ecs_entity_create(world);
        SageTransform tf; sage_transform_identity(&tf);
        tf.position_m[0] = 0.0f; tf.position_m[1] = 0.95f; tf.position_m[2] = 14.0f;
        SagePhysicsBody pb = {};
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

    /* M8 Streaming Audio Bank + Spatial Reverb Zone + Quantized Stems + Radio */
    SageAssetHandle h_bank = 0u, h_radio = 0u;
    SageAudioBankView bv = {};
    SageSchemaView rv = {};
    if (audio &&
        sage_asset_load(st->assets, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &h_bank) == SAGE_OK &&
        sage_asset_get_audio_bank(st->assets, h_bank, &bv) == SAGE_OK &&
        sage_platform_audio_lock(st->platform) == SAGE_OK) {
        (void)sage_audio_music_set_tempo(audio, 120.0f, 4u);
        (void)sage_audio_bus_create(audio, "exterior", &st->ext_bus);
        (void)sage_audio_bus_set_exterior(audio, st->ext_bus, 1);
        (void)sage_audio_bus_create(audio, "music", &st->music_bus);
        (void)sage_audio_bus_set_reverb_send(audio, st->music_bus, 0.25f);
        (void)sage_audio_bus_create(audio, "radio", &st->radio_bus);
        (void)sage_audio_bus_create(audio, "sfx", &st->sfx_bus);
        (void)sage_audio_parameter_create(audio, "speed_kmh", 0.0f, &st->speed_param);

        SageAudioReverbZoneDesc tz = sage_audio_reverb_zone_default(SAGE_AUDIO_REVERB_TUNNEL);
        tz.aabb_min_m[0] = -5.8f; tz.aabb_min_m[1] = 0.0f; tz.aabb_min_m[2] = -52.0f;
        tz.aabb_max_m[0] =  5.8f; tz.aabb_max_m[1] = 5.2f; tz.aabb_max_m[2] = -10.0f;
        (void)sage_audio_reverb_zone_add(audio, &tz, &st->tunnel_zone);

        SageAudioClip c_wind = 0u, c_rain = 0u, c_cruise = 0u, c_pursuit = 0u, c_beacon = 0u, c_stinger = 0u;
        if (sage_audio_bank_stream_create(audio, &bv, "wind", 1, NULL, &st->s_wind, &c_wind) == SAGE_OK) {
            (void)sage_audio_stem_create(audio, "wind", c_wind, st->ext_bus, &st->wind_stem);
            (void)sage_audio_stem_fade(audio, st->wind_stem, 0.35f, 0.0f);
        }
        if (sage_audio_bank_stream_create(audio, &bv, "rain", 1, NULL, &st->s_rain, &c_rain) == SAGE_OK) {
            (void)sage_audio_stem_create(audio, "rain", c_rain, st->ext_bus, &st->rain_stem);
            (void)sage_audio_stem_fade(audio, st->rain_stem, 0.45f, 0.0f);
        }
        if (sage_audio_bank_stream_create(audio, &bv, "music_cruise", 1, NULL, &st->s_cruise, &c_cruise) == SAGE_OK) {
            (void)sage_audio_stem_create(audio, "cruise", c_cruise, st->music_bus, &st->cruise_stem);
            (void)sage_audio_stem_fade(audio, st->cruise_stem, 0.32f, 0.0f);
        }
        if (sage_audio_bank_stream_create(audio, &bv, "music_pursuit", 1, NULL, &st->s_pursuit, &c_pursuit) == SAGE_OK) {
            (void)sage_audio_stem_create(audio, "pursuit", c_pursuit, st->music_bus, &st->pursuit_stem);
        }
        if (sage_audio_bank_stream_create(audio, &bv, "stinger_hit", 0, NULL, &st->s_stinger, &c_stinger) == SAGE_OK) {
            (void)sage_audio_event_create(audio, "stinger", c_stinger, st->music_bus,
                                          0.0f, 1.0f, 0.55f, 1.0f, 1.0f, 2u, &st->stinger_ev);
        }
        if (sage_audio_bank_stream_create(audio, &bv, "beacon_loop", 1, NULL, &st->s_beacon, &c_beacon) == SAGE_OK) {
            (void)sage_audio_event_create(audio, "beacon", c_beacon, st->sfx_bus,
                                          0.0f, 1.0f, 0.50f, 1.0f, 1.0f, 1u, &st->beacon_ev);
            SageAudioSpatialDesc sp = sage_audio_spatial_default();
            sp.position_m[0] = 4.5f; sp.position_m[1] = 1.6f; sp.position_m[2] = -8.5f;
            sp.min_distance_m = 3.0f; sp.max_distance_m = 45.0f;
            sp.looping = 1; sp.occludable = 1; sp.reverb_send = 0.85f;
            (void)sage_audio_event_emit_3d(audio, st->beacon_ev, 1.0f, &sp, &st->beacon_voice);
        }
        (void)sage_audio_music_start(audio, 1);

        if (sage_asset_load(st->assets, "config/radio", SAGE_ASSET_SCHEMA, &h_radio) == SAGE_OK &&
            sage_asset_get_schema(st->assets, h_radio, &rv) == SAGE_OK) {
            st->radio = sage_radio_create(audio, &bv, &rv, st->radio_bus, NULL);
            if (st->radio) (void)sage_radio_set_station(st->radio, 0);
        }
        sage_platform_audio_unlock(st->platform);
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

    if (sage_r3d_mesh_create_plane(st->r3d, 60.0f, 180.0f, &st->m_road) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.0f, 5.2f, 42.0f, &st->m_tunnel_wall) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 13.6f, 0.8f, 42.0f, &st->m_tunnel_roof) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.84f, 0.62f, 4.10f, &st->m_chassis) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 0.45f, 1.2f, 0.45f, &st->m_beacon) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    if (gpu) sage_app_set_gpu_render(app, audio_gpu_render, st);
    else (void)sage_renderer_set_shader(sage_app_renderer(app), audio_ink_blit, st);
    return SAGE_OK;
}

extern "C" void audio_shutdown(SageApp*, void* ud) {
    AudioDemoState* st = static_cast<AudioDemoState*>(ud);
    if (st->r3d) {
        SageRender3DStats stats;
        sage_r3d_get_stats(st->r3d, &stats);
        const char* rname = (st->radio && sage_radio_state(st->radio))
                                ? sage_radio_state(st->radio)->station_name
                                : "OFF";
        std::printf("M8 Audio Summary: frames=%llu, radio=\"%s\", peak_tunnel_wet=%.2f, "
                    "peak_ext_occ=%.2f, high_speed_music=%d, VRAM=%.2f/%.0f MiB, GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered, rname,
                    st->peak_tunnel_wet, st->peak_ext_occ, st->high_speed_music,
                    (double)stats.vram_used_bytes / (1024.0 * 1024.0),
                    (double)stats.vram_budget_bytes / (1024.0 * 1024.0),
                    stats.gpu_time_ms);
    }
    if (st->audio && sage_platform_audio_lock(st->platform) == SAGE_OK) {
        sage_radio_destroy(st->radio);
        sage_audio_music_pause(st->audio);
        if (st->beacon_voice) (void)sage_audio_voice_stop(st->audio, st->beacon_voice);
        sage_audio_bank_stream_destroy(st->s_wind);
        sage_audio_bank_stream_destroy(st->s_rain);
        sage_audio_bank_stream_destroy(st->s_cruise);
        sage_audio_bank_stream_destroy(st->s_pursuit);
        sage_audio_bank_stream_destroy(st->s_beacon);
        sage_audio_bank_stream_destroy(st->s_stinger);
        sage_platform_audio_unlock(st->platform);
    }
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

    app_cfg.ecs.max_entities = 64u;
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
        std::snprintf(title_buf, sizeof(title_buf), "SAGE M8 · %s + %s (Tunnel Acoustics & Radio)",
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
    std::printf("Controls: WASD drive into tunnel, R tune radio, B beat stinger, G debug, T ACES/AgX\n");

    AudioDemoState state = {};
    state.pack_dir = pack_dir;
    state.bench_autopilot = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    const SageResult r = sage_app_run(app, audio_init, audio_frame, audio_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
