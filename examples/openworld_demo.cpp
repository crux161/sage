/*
 * SAGE M9 Open-World Streaming, LOD/HLOD, MLO & Heightfield Terrain Demo (sage_openworld_demo).
 *
 * Continuous multi-kilometer vehicle / camera traversal across undulating
 * heightfield terrain tiles under the M5 volumetric sky:
 *   - Async cell streaming (SageStreamWorld + SageJobPool) with nested cell sub-packs
 *   - Matching Jolt/Bullet static heightfield physics tiles streamed seamlessly
 *   - Multi-tier SAGEMSH2 LOD0..LOD2 props + distant horizon HLOD clusters
 *   - 6-plane frustum + 64x36 software Hi-Z occlusion culling
 *   - Zero hitching, zero loading screens, flat RAM/VRAM memory usage
 *
 * Controls:
 *   W/S/A/D or Arrows : Drive across the multi-kilometer open world
 *   G / T / Esc       : Toggle debug draw / ACES-AgX / Quit
 */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"
#include "sage/sage_stream.h"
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

struct OpenWorldState {
    const char* pack_dir;
    int bench_autopilot;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageStreamWorld* stream;
    SageVehicle* vehicle;
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;
    SagePlatform* platform;

    SageEntity car_entity;
    SageMesh3D m_chassis;
    SageMesh3D m_prop_lods[3];
    SageMesh3D m_hlod;

    float cam_pos[3];
    float sim_time;
    float distance_traveled_m;
    float prev_pos[3];
    int show_debug;
    SageTonemapMode tonemap;
    int prev_keys[4];
    uint64_t frames_rendered;
};

static void submit_scene(OpenWorldState* st, SageApp* app) {
    SageWorld* world = sage_app_world(app);
    const SageTransform* car_tf = sage_ecs_transform_get(world, st->car_entity);
    SageCamera3D cam = sage_r3d_camera_default();
    SageSunLight3D sun;
    SagePostConfig3D post = sage_r3d_post_default();

    if (car_tf) {
        const float back[3] = { 0.0f, 4.2f, 10.5f };
        float off[3];
        quat_rot(car_tf->rotation_xyzw, back, off);
        for (int k = 0; k < 3; ++k) {
            float tgt = car_tf->position_m[k] + off[k];
            st->cam_pos[k] += (tgt - st->cam_pos[k]) * 0.16f;
        }
        cam.position[0] = st->cam_pos[0];
        cam.position[1] = st->cam_pos[1];
        cam.position[2] = st->cam_pos[2];
        cam.target[0] = car_tf->position_m[0];
        cam.target[1] = car_tf->position_m[1] + 1.2f;
        cam.target[2] = car_tf->position_m[2] - 8.0f;
        cam.fov_y_degrees = 60.0f;
        cam.far_plane = 900.0f;
    }

    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 48.0f;
    post.tonemap = st->tonemap;
    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    SageStreamCuller culler;
    sage_culler_begin(&culler, &cam, 16.0f / 9.0f);
    sage_stream_submit_render3d(st->stream, st->r3d, st->m_prop_lods, st->m_hlod, &culler, NULL);

    if (car_tf) {
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.88f; mat.base_color[1] = 0.24f; mat.base_color[2] = 0.16f;
        mat.metallic = 0.65f; mat.roughness = 0.25f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_chassis, car_tf, &mat, 1);
    }

    if (st->show_debug) {
        sage_vehicle_debug_draw(st->vehicle, st->r3d);
    }
}

extern "C" SageResult ow_gpu_render(SageApp* app, SageGpuDevice*,
                                    int32_t w, int32_t h, float, void* ud) {
    OpenWorldState* st = static_cast<OpenWorldState*>(ud);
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

extern "C" void ow_ink_blit(float out_rgba[4], float fx, float fy,
                            float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const OpenWorldState* st = static_cast<const OpenWorldState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.5f; out_rgba[1] = 0.65f; out_rgba[2] = 0.8f; out_rgba[3] = 1.0f;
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

extern "C" void ow_frame(SageApp* app, float dt, void* ud) {
    OpenWorldState* st = static_cast<OpenWorldState*>(ud);
    const SageInput* in = sage_app_input(app);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageVehicleInput vin = {};

    st->sim_time += dt;
    if (st->bench_autopilot) {
        vin.throttle = 1.0f;
    } else if (in) {
        if (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP)) vin.throttle = 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_S) || sage_input_key_down(in, SAGE_KEY_DOWN)) vin.brake = 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT)) vin.steer -= 1.0f;
        if (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT)) vin.steer += 1.0f;
        int kg = sage_input_key_down(in, SAGE_KEY_G);
        if (kg && !st->prev_keys[0]) st->show_debug = !st->show_debug;
        st->prev_keys[0] = kg;
        int kt = sage_input_key_down(in, SAGE_KEY_T);
        if (kt && !st->prev_keys[1]) st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        st->prev_keys[1] = kt;
    }

    sage_sky_update(st->sky, dt);
    sage_vehicle_step(st->vehicle, world, phys, st->sky, &vin, dt);

    const SageTransform* car_tf = sage_ecs_transform_get(world, st->car_entity);
    if (car_tf) {
        float dx = car_tf->position_m[0] - st->prev_pos[0];
        float dz = car_tf->position_m[2] - st->prev_pos[2];
        st->distance_traveled_m += std::sqrt(dx * dx + dz * dz);
        memcpy(st->prev_pos, car_tf->position_m, sizeof(float) * 3u);

        float lv[3] = {0}, av[3] = {0};
        (void)sage_phys_body_get_velocity(phys, st->car_entity, lv, av);
        sage_stream_update(st->stream, car_tf->position_m, lv, dt);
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

extern "C" SageResult ow_init(SageApp* app, void* ud) {
    OpenWorldState* st = static_cast<OpenWorldState*>(ud);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageGpuDevice* gpu = sage_app_gpu(app);

    st->platform = sage_app_platform(app);
    st->show_debug = 0;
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
    scfg.initial_hour = 14.5f;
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

    if (sage_r3d_mesh_create_box(st->r3d, 1.84f, 0.62f, 4.10f, &st->m_chassis) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_prop_lods[0]) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_prop_lods[1]) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_prop_lods[2]) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_hlod) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    /* Stream world with heightfield terrain tiles + physics colliders + SAGESDF1 proxies */
    SageStreamConfig swcfg = sage_stream_config_default();
    swcfg.cell_size_m = 128.0f;
    swcfg.load_radius_cells = 1;
    swcfg.hlod_radius_cells = 4;
    swcfg.max_resident_cells = 16u;
    swcfg.max_commits_per_frame = 2u;
    swcfg.job_pool = sage_app_jobs(app);
    swcfg.assets = st->assets;
    swcfg.ecs_world = world;
    swcfg.physics = phys;
    swcfg.render3d = st->r3d;
    st->stream = sage_stream_create(&swcfg, NULL);
    if (!st->stream) return SAGE_ERR_NOMEM;

    /* Pre-warm immediate starting cell (0,0) before spawning vehicle on terrain */
    float start_p[3] = { 0.0f, 0.0f, 0.0f };
    float zero_v[3] = { 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < 5; ++i) sage_stream_update(st->stream, start_p, zero_v, 1.0f / 60.0f);

    float start_y = sage_terrain_sample_height(0.0f, 0.0f, swcfg.world_seed) + 1.15f;
    SageVehicleConfig vcfg = sage_vehicle_config_default();
    st->car_entity = sage_ecs_entity_create(world);
    SageTransform tf; sage_transform_identity(&tf);
    tf.position_m[0] = 0.0f; tf.position_m[1] = start_y; tf.position_m[2] = 0.0f;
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

    st->cam_pos[0] = 0.0f; st->cam_pos[1] = start_y + 4.5f; st->cam_pos[2] = 11.0f;
    memcpy(st->prev_pos, tf.position_m, sizeof(float) * 3u);

    if (gpu) sage_app_set_gpu_render(app, ow_gpu_render, st);
    else (void)sage_renderer_set_shader(sage_app_renderer(app), ow_ink_blit, st);
    return SAGE_OK;
}

extern "C" void ow_shutdown(SageApp*, void* ud) {
    OpenWorldState* st = static_cast<OpenWorldState*>(ud);
    if (st->r3d && st->stream) {
        SageRender3DStats rstats;
        SageStreamStats sstats;
        sage_r3d_get_stats(st->r3d, &rstats);
        sage_stream_get_stats(st->stream, &sstats);
        std::printf("M9 OpenWorld Summary: frames=%llu, dist=%.1f m, cells=%u (loads=%u evict=%u "
                    "subpacks=%u hlod=%u), peak_RAM=%.1f KiB, VRAM=%.2f/%.0f MiB, GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered, st->distance_traveled_m,
                    sstats.resident_cells, sstats.total_loads_completed, sstats.total_evictions,
                    sstats.subpacks_mounted, sstats.hlod_cells_drawn,
                    (double)sstats.ram_peak_bytes / 1024.0,
                    (double)rstats.vram_used_bytes / (1024.0 * 1024.0),
                    (double)rstats.vram_budget_bytes / (1024.0 * 1024.0),
                    rstats.gpu_time_ms);
    }
    sage_stream_destroy(st->stream);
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
        std::snprintf(title_buf, sizeof(title_buf), "SAGE M9 · %s + %s (Open-World Streaming & Terrain)",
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
    std::printf("Controls: WASD drive across open world, G debug, T ACES/AgX, Esc quit\n");

    OpenWorldState state = {};
    state.pack_dir = pack_dir;
    state.bench_autopilot = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    const SageResult r = sage_app_run(app, ow_init, ow_frame, ow_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
