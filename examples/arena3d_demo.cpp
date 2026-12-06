/*
 * SAGE M4 3D Tile-Friendly PBR Arena Demo (sage_arena3d_demo).
 *
 * Zero SDL headers, zero iostream/fstream, zero raw C stdio file I/O — pure sage_platform +
 * sage_asset (SAGEPAK2) + sage_phys (Jolt/Bullet) + sage_audio (QOA) +
 * sage_render3d (Forward+ PBR, D32_FLOAT 3x3 PCF shadows, GPU instancing,
 * single-pass HDR post-processing with ACES/AgX, and live 3D debug draw).
 *
 * Controls:
 *   A / D or Left / Right : Orbit camera yaw
 *   W / S or Up / Down    : Adjust camera elevation
 *   Space                 : Launch dynamic spheres/crates upward
 *   D (Shift+D) / G       : Toggle 3D physics wireframe & grid debug draw
 *   T                     : Toggle ACES / AgX HDR tonemapping
 *   V / F3 / Esc          : V-Sync / Stats / Quit
 */
#include "sage/sage_asset.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

static const uint32_t kNumDynamicBodies = 10u;

struct Arena3DState {
    const char* pack_dir;
    SageAssetManager* assets;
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

    SageAudioMixer* audio;
    SagePlatform* platform;
    SageAudioEvent impact_event;
    float* impact_pcm;

    float cam_yaw;
    float cam_pitch;
    float cam_dist;
    float sim_time;
    int show_debug_wireframes;
    SageTonemapMode tonemap;
    int prev_t_down;
    int prev_g_down;
    int prev_space_down;
    uint64_t frames_rendered;
};

static void build_scene_and_submit(Arena3DState* st, SageApp* app) {
    SageWorld* world = sage_app_world(app);
    SageCamera3D cam = sage_r3d_camera_default();
    SageSunLight3D sun = sage_r3d_sun_default();
    SagePostConfig3D post = sage_r3d_post_default();
    SagePointLight3D pl;
    SageTransform tf;
    SageMaterial3D mat;
    const float cy = std::cos(st->cam_yaw);
    const float sy = std::sin(st->cam_yaw);
    const float cp = std::cos(st->cam_pitch);
    const float sp = std::sin(st->cam_pitch);

    cam.position[0] = st->cam_dist * cp * sy;
    cam.position[1] = 1.2f + st->cam_dist * sp;
    cam.position[2] = st->cam_dist * cp * cy;
    cam.target[0] = 0.0f;
    cam.target[1] = 1.4f;
    cam.target[2] = 0.0f;
    cam.fov_y_degrees = 52.0f;

    sun.direction[0] = -0.52f;
    sun.direction[1] = -0.78f;
    sun.direction[2] = -0.35f;
    sun.color[0] = 1.0f; sun.color[1] = 0.96f; sun.color[2] = 0.88f;
    sun.intensity = 3.1f;
    sun.shadow_extent = 16.0f;
    sun.cast_shadows = 1;

    post.tonemap = st->tonemap;
    post.exposure = 1.05f;
    post.bloom_threshold = 1.15f;
    post.bloom_strength = 0.26f;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    /* Two orbiting warm/cool dynamic point lights */
    memset(&pl, 0, sizeof(pl));
    pl.position[0] = std::cos(st->sim_time * 0.9f) * 5.2f;
    pl.position[1] = 2.6f + 0.5f * std::sin(st->sim_time * 1.6f);
    pl.position[2] = std::sin(st->sim_time * 0.9f) * 5.2f;
    pl.radius = 11.0f;
    pl.color[0] = 1.0f; pl.color[1] = 0.62f; pl.color[2] = 0.28f;
    pl.intensity = 8.5f;
    (void)sage_r3d_add_point_light(st->r3d, &pl);

    pl.position[0] = std::cos(st->sim_time * 0.9f + 3.14159f) * 5.2f;
    pl.position[1] = 2.8f + 0.5f * std::cos(st->sim_time * 1.4f);
    pl.position[2] = std::sin(st->sim_time * 0.9f + 3.14159f) * 5.2f;
    pl.radius = 11.0f;
    pl.color[0] = 0.30f; pl.color[1] = 0.72f; pl.color[2] = 1.0f;
    pl.intensity = 8.0f;
    (void)sage_r3d_add_point_light(st->r3d, &pl);

    /* Warm light-stone arena floor */
    sage_transform_identity(&tf);
    mat = sage_r3d_material_default();
    mat.base_color[0] = 0.78f; mat.base_color[1] = 0.75f; mat.base_color[2] = 0.69f;
    mat.metallic = 0.0f; mat.roughness = 0.80f;
    (void)sage_r3d_submit_mesh(st->r3d, st->mesh_floor, &tf, &mat, 0);

    /* 36 GPU-instanced architectural perimeter pillars (1 batched draw call!) */
    for (int side = 0; side < 4; ++side) {
        for (int k = 0; k < 9; ++k) {
            float u = -8.0f + (float)k * 2.0f;
            float x = 0.0f, z = 0.0f;
            if (side == 0) { x = u;     z = -9.0f; }
            if (side == 1) { x = u;     z =  9.0f; }
            if (side == 2) { x = -9.0f; z = u;     }
            if (side == 3) { x =  9.0f; z = u;     }

            sage_transform_identity(&tf);
            tf.position_m[0] = x;
            tf.position_m[1] = 1.25f;
            tf.position_m[2] = z;
            mat = sage_r3d_material_default();
            mat.base_color[0] = 0.68f - 0.02f * (float)k;
            mat.base_color[1] = 0.66f - 0.01f * (float)side;
            mat.base_color[2] = 0.62f + 0.02f * (float)side;
            mat.metallic = (k % 3 == 0) ? 0.75f : 0.08f;
            mat.roughness = 0.25f + 0.07f * (float)k;
            (void)sage_r3d_submit_mesh(st->r3d, st->mesh_pillar, &tf, &mat, 1);
        }
    }

    /* Emissive light orbs riding the 2 orbiting point lights */
    for (int l = 0; l < 2; ++l) {
        float ang = st->sim_time * 0.9f + (l ? 3.14159f : 0.0f);
        sage_transform_identity(&tf);
        tf.position_m[0] = std::cos(ang) * 5.2f;
        tf.position_m[1] = (l ? 2.8f : 2.6f) + 0.5f * (l ? std::cos(st->sim_time * 1.4f) : std::sin(st->sim_time * 1.6f));
        tf.position_m[2] = std::sin(ang) * 5.2f;
        tf.scale[0] = tf.scale[1] = tf.scale[2] = 0.36f;
        mat = sage_r3d_material_default();
        if (l == 0) {
            mat.base_color[0] = 1.0f; mat.base_color[1] = 0.65f; mat.base_color[2] = 0.30f;
        } else {
            mat.base_color[0] = 0.35f; mat.base_color[1] = 0.78f; mat.base_color[2] = 1.0f;
        }
        mat.emissive = 3.2f;
        (void)sage_r3d_submit_mesh(st->r3d, st->mesh_sphere, &tf, &mat, 0);
    }

    /* Dynamic Jolt 3D rigid bodies */
    for (uint32_t i = 0u; i < kNumDynamicBodies; ++i) {
        const SageTransform* body_tf = sage_ecs_transform_get(world, st->dynamic_entities[i]);
        if (!body_tf) {
            continue;
        }
        SageMesh3D mesh = st->dynamic_is_sphere[i]
                              ? st->mesh_sphere
                              : ((i % 2u == 0u && st->mesh_gltf_cube) ? st->mesh_gltf_cube : st->mesh_crate);
        (void)sage_r3d_submit_mesh(st->r3d, mesh, body_tf, &st->dynamic_mats[i], 1);
    }

    /* Immediate-mode 3D debug draw (physics wireframes + reference grid) */
    if (st->show_debug_wireframes) {
        const float grid_c[3] = { 0.42f, 0.48f, 0.54f };
        const float dyn_c[3]  = { 0.12f, 0.88f, 0.36f };
        const float sta_c[3]  = { 0.24f, 0.54f, 0.92f };
        sage_r3d_debug_grid(st->r3d, 9.0f, 1.5f, 0.02f, grid_c);
        sage_r3d_debug_physics_world(st->r3d, world, dyn_c, sta_c);
    }
}

extern "C" SageResult arena_gpu_render(SageApp* app,
                                       SageGpuDevice* /*gpu*/,
                                       int32_t width,
                                       int32_t height,
                                       float /*time_seconds*/,
                                       void* user_data) {
    Arena3DState* st = static_cast<Arena3DState*>(user_data);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, width, height);
    build_scene_and_submit(st, app);
    SageResult res = sage_r3d_render(st->r3d);
    if (res == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
    }
    return res;
}

extern "C" void arena_frame(SageApp* app, float dt, void* user_data) {
    Arena3DState* st = static_cast<Arena3DState*>(user_data);
    const SageInput* in = sage_app_input(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageWorld* world = sage_app_world(app);

    st->sim_time += dt;
    /* Gentle automatic orbit unless user steers */
    float yaw_input = 0.0f;
    float pitch_input = 0.0f;
    if (in) {
        if (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT))  yaw_input -= 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT)) yaw_input += 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP))    pitch_input += 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_S) || sage_input_key_down(in, SAGE_KEY_DOWN))  pitch_input -= 1.0f;

        int t_down = sage_input_key_down(in, SAGE_KEY_T);
        if (t_down && !st->prev_t_down) {
            st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
            std::printf("Tonemap: %s\n", st->tonemap == SAGE_TONEMAP_ACES ? "ACES" : "AgX");
        }
        st->prev_t_down = t_down;

        int g_down = sage_input_key_down(in, SAGE_KEY_G);
        if (g_down && !st->prev_g_down) {
            st->show_debug_wireframes = !st->show_debug_wireframes;
            std::printf("3D Debug Wireframes: %s\n", st->show_debug_wireframes ? "ON" : "OFF");
        }
        st->prev_g_down = g_down;

        int sp_down = sage_input_key_down(in, SAGE_KEY_SPACE);
        if (sp_down && !st->prev_space_down && phys) {
            for (uint32_t i = 0u; i < kNumDynamicBodies; ++i) {
                float vel[3] = {
                    std::sin((float)i * 1.7f + st->sim_time) * 3.5f,
                    6.8f + 0.4f * (float)(i % 3u),
                    std::cos((float)i * 1.3f + st->sim_time) * 3.5f
                };
                float avel[3] = { 1.5f, -2.0f, 1.2f };
                (void)sage_phys_body_set_velocity(phys, st->dynamic_entities[i], vel, avel);
            }
        }
        st->prev_space_down = sp_down;
    }

    if (std::fabs(yaw_input) > 0.01f) {
        st->cam_yaw += yaw_input * 1.4f * dt;
    } else {
        st->cam_yaw += 0.22f * dt;
    }
    st->cam_pitch += pitch_input * 0.9f * dt;
    if (st->cam_pitch < 0.18f) st->cam_pitch = 0.18f;
    if (st->cam_pitch > 1.15f) st->cam_pitch = 1.15f;

    /* Periodic gentle impulse on settled bodies so the arena stays lively */
    if (phys && world && std::fmod(st->sim_time, 3.5f) < dt) {
        uint32_t idx = (uint32_t)(st->sim_time * 0.5f) % kNumDynamicBodies;
        float vel[3] = { std::sin(st->sim_time) * 2.4f, 6.2f, std::cos(st->sim_time) * 2.4f };
        float avel[3] = { 2.0f, 1.0f, -1.5f };
        (void)sage_phys_body_set_velocity(phys, st->dynamic_entities[idx], vel, avel);
    }

    /* Ink fallback renders into st->ink_readback; sage_app_renderer blits it with HUD. */
    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        build_scene_and_submit(st, app);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
    }
}

extern "C" void arena_ink_blit_shader(float out_rgba[4],
                                      float frag_x,
                                      float frag_y,
                                      float resolution_x,
                                      float resolution_y,
                                      float /*time_seconds*/,
                                      const SageRenderScene* /*scene*/,
                                      const void* user_data) {
    const Arena3DState* st = static_cast<const Arena3DState*>(user_data);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.84f; out_rgba[1] = 0.88f; out_rgba[2] = 0.86f; out_rgba[3] = 1.0f;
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

extern "C" SageResult arena_init(SageApp* app, void* user_data) {
    Arena3DState* st = static_cast<Arena3DState*>(user_data);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageAudioMixer* audio = sage_app_audio(app);
    SageGpuDevice* gpu = sage_app_gpu(app);

    st->audio = audio;
    st->platform = sage_app_platform(app);
    st->cam_yaw = 0.65f;
    st->cam_pitch = 0.44f;
    st->cam_dist = 15.5f;
    st->show_debug_wireframes = 1;
    st->tonemap = SAGE_TONEMAP_ACES;

    /* Mount demo.sagepack via SageVfs (no raw fopen) */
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

    /* Load all 8 M4 3D shaders from SAGEPAK2 */
    static const char* kShaderNames[8] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag"
    };
    SageRender3DShaders sh = {};
    SageShaderAssetView* sh_dst[8] = {
        &sh.shadow_vs, &sh.shadow_fs, &sh.pbr_vs, &sh.pbr_fs,
        &sh.debug_vs,  &sh.debug_fs,  &sh.post_vs, &sh.post_fs
    };
    for (int i = 0; i < 8; ++i) {
        SageAssetHandle h = 0u;
        if (sage_asset_load(st->assets, kShaderNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, sh_dst[i]) != SAGE_OK) {
            std::fprintf(stderr, "Missing 3D shader asset: %s\n", kShaderNames[i]);
            return SAGE_ERR_NOT_FOUND;
        }
    }

    /* Optional QOA audio impact cue for 3D physics bounces */
    SageAssetHandle h_bank = 0u;
    if (audio && sage_asset_load(st->assets, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &h_bank) == SAGE_OK) {
        SageAudioBankView bv = {};
        uint32_t sidx = 0u;
        if (sage_asset_get_audio_bank(st->assets, h_bank, &bv) == SAGE_OK &&
            sage_audio_bank_find_stream(&bv, "impact", &sidx) == SAGE_OK) {
            const SageAudioStreamEntry& se = bv.streams[sidx];
            st->impact_pcm = static_cast<float*>(
                sage_alloc(NULL, (size_t)se.frame_count * se.channels * sizeof(float)));
            uint32_t got = 0u;
            if (st->impact_pcm &&
                sage_audio_bank_decode_f32(&bv, sidx, 0u, se.frame_count, st->impact_pcm, &got) == SAGE_OK &&
                got > 0u) {
                if (sage_platform_audio_lock(st->platform) == SAGE_OK) {
                    SageAudioClip clip = 0u;
                    SageAudioBus bus = 0u;
                    if (sage_audio_clip_register(audio, st->impact_pcm, got, se.channels, &clip) == SAGE_OK &&
                        sage_audio_bus_create(audio, "effects", &bus) == SAGE_OK &&
                        sage_audio_event_create(audio, "impact", clip, bus,
                                                0.4f, 12.0f, 0.45f, 0.85f, 1.25f, 8u,
                                                &st->impact_event) == SAGE_OK) {
                        SageAudioContactProfile cp = {};
                        cp.material_tag_a = 1u;
                        cp.material_tag_b = 2u;
                        cp.signal = SAGE_AUDIO_CONTACT_IMPULSE;
                        cp.minimum_signal = 0.6f;
                        cp.full_gain_signal = 14.0f;
                        cp.cooldown_seconds = 0.10f;
                        cp.event = st->impact_event;
                        (void)sage_audio_contact_profile_set(audio, &cp);
                    }
                    sage_platform_audio_unlock(st->platform);
                }
            }
        }
    }

    /* Create static floor + 4 arena boundary walls in Jolt 3D physics */
    {
        const float box_pos[5][3] = {
            { 0.0f, -0.5f, 0.0f },
            { 0.0f,  2.5f, -9.5f },
            { 0.0f,  2.5f,  9.5f },
            { -9.5f, 2.5f,  0.0f },
            {  9.5f, 2.5f,  0.0f }
        };
        const float box_half[5][3] = {
            { 10.5f, 0.5f, 10.5f },
            { 10.5f, 3.0f, 0.5f },
            { 10.5f, 3.0f, 0.5f },
            { 0.5f,  3.0f, 10.5f },
            { 0.5f,  3.0f, 10.5f }
        };
        for (int i = 0; i < 5; ++i) {
            SageEntity e = sage_ecs_entity_create(world);
            SageTransform tf;
            SagePhysicsBody pb = {};
            sage_transform_identity(&tf);
            tf.position_m[0] = box_pos[i][0];
            tf.position_m[1] = box_pos[i][1];
            tf.position_m[2] = box_pos[i][2];
            pb.shape = SAGE_PHYSICS_SHAPE_BOX;
            pb.flags = SAGE_PHYSICS_BODY_STATIC;
            pb.dimensions_m[0] = box_half[i][0];
            pb.dimensions_m[1] = box_half[i][1];
            pb.dimensions_m[2] = box_half[i][2];
            pb.restitution = 0.55f;
            pb.friction = 0.45f;
            pb.material_tag = 1u;
            (void)sage_ecs_transform_set(world, e, &tf);
            (void)sage_ecs_physics_body_set(world, e, &pb);
        }
    }

    /* Spawn 10 dynamic PBR spheres & crates dropping into the arena */
    static const float kPalette[5][3] = {
        { 0.84f, 0.30f, 0.24f }, /* Terracotta */
        { 0.22f, 0.58f, 0.72f }, /* Slate Teal */
        { 0.86f, 0.68f, 0.24f }, /* Brass Gold */
        { 0.36f, 0.66f, 0.42f }, /* Sage Green */
        { 0.78f, 0.78f, 0.82f }  /* Brushed Steel */
    };
    for (uint32_t i = 0u; i < kNumDynamicBodies; ++i) {
        SageEntity e = sage_ecs_entity_create(world);
        SageTransform tf;
        SagePhysicsBody pb = {};
        float ang = (float)i * (6.283185f / (float)kNumDynamicBodies);
        float rad = 2.2f + 1.6f * (float)(i % 3u);

        sage_transform_identity(&tf);
        tf.position_m[0] = std::cos(ang) * rad;
        tf.position_m[1] = 2.0f + 0.9f * (float)i;
        tf.position_m[2] = std::sin(ang) * rad;

        st->dynamic_is_sphere[i] = (i % 2u == 1u);
        pb.shape = st->dynamic_is_sphere[i] ? SAGE_PHYSICS_SHAPE_SPHERE : SAGE_PHYSICS_SHAPE_BOX;
        pb.mass_kg = 2.0f + 0.4f * (float)i;
        pb.restitution = 0.62f;
        pb.friction = 0.38f;
        pb.material_tag = 2u;
        if (st->dynamic_is_sphere[i]) {
            pb.dimensions_m[0] = 0.62f;
        } else {
            pb.dimensions_m[0] = 0.55f;
            pb.dimensions_m[1] = 0.55f;
            pb.dimensions_m[2] = 0.55f;
        }
        (void)sage_ecs_transform_set(world, e, &tf);
        (void)sage_ecs_physics_body_set(world, e, &pb);
        st->dynamic_entities[i] = e;

        SageMaterial3D m = sage_r3d_material_default();
        const float* rgb = kPalette[i % 5u];
        m.base_color[0] = rgb[0]; m.base_color[1] = rgb[1]; m.base_color[2] = rgb[2];
        m.metallic = (i % 5u == 2u || i % 5u == 4u) ? 0.88f : 0.12f;
        m.roughness = 0.18f + 0.14f * (float)(i % 4u);
        st->dynamic_mats[i] = m;
    }

    (void)phys;

    /* Create 3D renderer (swapchain for Vulkan/GL, offscreen Ink fallback for --backend=ink) */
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
        icfg.surface_width = 480;
        icfg.surface_height = 270;
        st->ink_gpu = sage_gpu_device_create(&icfg);
        if (!st->ink_gpu) return SAGE_ERR_RENDER;
        r3d_gpu = st->ink_gpu;
        rcfg.width = 480;
        rcfg.height = 270;
        rcfg.use_swapchain = 0;
        st->ink_w = 480;
        st->ink_h = 270;
        st->ink_readback = static_cast<uint8_t*>(sage_alloc(NULL, (size_t)480 * 270u * 4u));
    } else {
        rcfg.use_swapchain = 1;
    }

    st->r3d = sage_r3d_create(r3d_gpu, &rcfg, &sh, NULL);
    if (!st->r3d) return SAGE_ERR_RENDER;

    /* Create procedural + SAGEMSH2 meshes */
    if (sage_r3d_mesh_create_plane(st->r3d, 20.0f, 20.0f, &st->mesh_floor) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 0.72f, 2.5f, 0.72f, &st->mesh_pillar) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.1f, 1.1f, 1.1f, &st->mesh_crate) != SAGE_OK ||
        sage_r3d_mesh_create_sphere(st->r3d, 0.62f, 16u, 24u, &st->mesh_sphere) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    SageAssetHandle h_mesh = 0u;
    SageMeshAssetView mv = {};
    if (sage_asset_load(st->assets, "meshes/arena_cube", SAGE_ASSET_MESH, &h_mesh) == SAGE_OK &&
        sage_asset_get_mesh(st->assets, h_mesh, &mv) == SAGE_OK) {
        (void)sage_r3d_mesh_create_from_view(st->r3d, &mv, &st->mesh_gltf_cube);
    }

    if (gpu) {
        sage_app_set_gpu_render(app, arena_gpu_render, st);
    } else {
        (void)sage_renderer_set_shader(sage_app_renderer(app), arena_ink_blit_shader, st);
    }
    return SAGE_OK;
}

extern "C" void arena_shutdown(SageApp* /*app*/, void* user_data) {
    Arena3DState* st = static_cast<Arena3DState*>(user_data);
    if (st->r3d) {
        SageRender3DStats stats;
        sage_r3d_get_stats(st->r3d, &stats);
        std::printf("3D PBR Summary: frames=%llu, draws=%u, instances=%u (%u culled), tris=%u, "
                    "debug_lines=%u, VRAM=%.2f/%.0f MiB, mip_bias=%u, GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered,
                    (unsigned)stats.draw_calls,
                    (unsigned)stats.instances_drawn,
                    (unsigned)stats.instances_culled,
                    (unsigned)stats.triangles_drawn,
                    (unsigned)stats.debug_lines,
                    (double)stats.vram_used_bytes / (1024.0 * 1024.0),
                    (double)stats.vram_budget_bytes / (1024.0 * 1024.0),
                    (unsigned)stats.active_mip_bias,
                    stats.gpu_time_ms);
        sage_r3d_destroy(st->r3d);
        st->r3d = NULL;
    }
    if (st->ink_gpu) {
        sage_gpu_device_destroy(st->ink_gpu);
        st->ink_gpu = NULL;
    }
    sage_free(NULL, st->ink_readback);
    st->ink_readback = NULL;
    if (st->assets) {
        sage_asset_manager_destroy(st->assets);
        st->assets = NULL;
    }
    sage_free(NULL, st->impact_pcm);
    st->impact_pcm = NULL;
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
            if (std::strcmp(val, "vulkan") == 0 || std::strcmp(val, "vk") == 0) {
                requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            } else if (std::strcmp(val, "gl") == 0 || std::strcmp(val, "gles") == 0) {
                requested_gpu = SAGE_GPU_BACKEND_GL;
            } else if (std::strcmp(val, "ink") == 0) {
                requested_gpu = SAGE_GPU_BACKEND_INK;
            } else if (std::strcmp(val, "auto") == 0) {
                requested_gpu = SAGE_GPU_BACKEND_AUTO;
            } else {
                std::fprintf(stderr, "--backend must be vulkan, gl, ink, or auto\n");
                return 1;
            }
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
                      "SAGE M4 · %s + %s (3D PBR Arena)",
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
            app_cfg.enable_gpu = 1;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else if (cand == SAGE_GPU_BACKEND_GL) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            app_cfg.enable_gpu = 1;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_GL;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
            app_cfg.enable_gpu = 0;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_INK;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        }

        SagePlatform* platform = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!platform) continue;
        app = sage_app_create(platform, &app_cfg, NULL);
        if (!app) {
            sage_platform_destroy(platform);
            continue;
        }
        active_backend = cand;
    }
    if (!app) {
        std::fprintf(stderr, "SAGE 3D arena demo failed to initialize graphics backend\n");
        return 1;
    }

    if (sage_app_gpu(app)) {
        SageGpuInfo gi;
        sage_gpu_device_info(sage_app_gpu(app), &gi);
        std::printf("GPU backend: %s (%s, %s)\n",
                    sage_gpu_backend_name(gi.backend), gi.device_name, gi.api_version);
    } else {
        std::printf("GPU backend: %s (CPU Ink fallback)\n",
                    sage_gpu_backend_name(active_backend));
    }
    std::printf("Controls: WASD/Arrows orbit, Space launch, G debug wireframes, T ACES/AgX, V V-Sync, Esc quit\n");

    Arena3DState state = {};
    state.pack_dir = pack_dir;
    const SageResult result = sage_app_run(app, arena_init, arena_frame, arena_shutdown, &state);
    sage_app_destroy(app);
    if (result != SAGE_OK) {
        std::fprintf(stderr, "SAGE 3D arena demo failed: %s\n", sage_ecs_result_string(result));
        return 1;
    }
    return 0;
}
