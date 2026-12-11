// SPDX-License-Identifier: Apache-2.0
/*
 * SAGE x Vibrant ground explosion demo (not part of a numbered milestone).
 *
 * Plays a real EmberGen/JangaFX "Ground Explosion" VDB sequence — CC0 public
 * domain, see https://jangafx.com/software/embergen/download/free-vdb-animations/ —
 * cooked to the Vibrant VBR1 container and rendered through SAGE's M20.5
 * Tier 3 path (vibrant::vk HDDA raymarch over SAGE's borrowed Vulkan device,
 * depth-clipped against the scene and composited in sage_fluid_render).
 *
 *   sage_explosion_demo --volume=ground_explosion.vbr           (interactive)
 *   sage_explosion_demo --volume=... --bench [--frames N]       (headless)
 *
 * Cook the sequence with (see scripts/cook_ground_explosion.sh):
 *   sage_vdb_import --output ground_explosion.vbr --volume-format=vbr \
 *       --brick-budget 64 --fps 30 --density-grid density FRAME_*.vdb
 */
#include "sage/sage_asset.h"
#include "sage/sage_fluid_render.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_seq.h"
#include "sage/sage_ui.h"
#include "sage/sage_volume.h"

#include "sage_demo.h" /* examples/raylib/common shared harness: damped camera rig + HUD strip */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr float kPi = 3.14159265358979323846f;

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

SageTransform make_transform(float x, float y, float z, float scale, float spin) {
    SageTransform t = {};
    sage_transform_identity(&t);
    t.position_m[0] = x;
    t.position_m[1] = y;
    t.position_m[2] = z;
    t.scale[0] = t.scale[1] = t.scale[2] = scale;
    t.rotation_xyzw[1] = std::sin(spin * .5f);
    t.rotation_xyzw[3] = std::cos(spin * .5f);
    return t;
}

struct Rock {
    float x, y, z, scale, spin;
};

struct ExplosionDemo;
SageResult volumetric_cb(SageGpuDevice*, SageGpuTexture, SageGpuTexture, SageGpuTexture,
                         const SageR3DVolumetricView*, void*);
SageResult demo_overlay(SageGpuDevice*, SageGpuRenderPass, int32_t, int32_t, void*);
SageResult demo_gpu_render(SageApp*, SageGpuDevice*, int32_t, int32_t, float, void*);

struct ExplosionDemo {
    std::string pack_dir = SAGE_DEFAULT_PACK_DIR;
    std::string volume_path;
    int width = 1280, height = 720;
    int bench_frames = 60;
    float sigma = .45f; /* extinction per density metre (EmberGen density is ~0..10) */
    float albedo = .9f;
    float rate = 1.0f;
    std::string ppm_path;

    SagePlatform* platform = nullptr;
    SageJobPool* jobs = nullptr;
    SageGpuDevice* gpu = nullptr;
    SageVfs* vfs = nullptr;
    SageVfs* vol_vfs = nullptr;
    SageAssetManager* assets = nullptr;
    SageRender3D* r3d = nullptr;
    SageFluidRender* fr = nullptr;
    SageVolumePlayer* volume = nullptr;
    SageSequencer* seq = nullptr;
    SageSeqVolumeState vol_states[SAGE_SEQ_MAX_VOLUME_TRACKS] = {};

    SageMesh3D mesh_floor = 0, mesh_rock = 0;
    SageMaterial3D mat_floor = {}, mat_rock = {};
    Rock rocks[6] = {};
    int rock_count = 0;

    SageShaderAssetView sh_ui_vs = {}, sh_ui_fs = {};
    SageUiContext* ui = nullptr;
    SageUiId ui_panel = 0, ui_title = 0, ui_stats = 0, ui_hint = 0;
    int ui_gpu_inited = 0;

    SageDemoCamera camera = {}; /* damped orbit rig framed on the volume in init_scene() */
    float floor_y = -5.0f;
    float vol_center[3] = {0, 0, 0};
    float vol_extent = 10.0f;

    int paused = 0, show_hud = 1;
    float fps = 0, fps_accum = 0;
    int fps_frames = 0;
    double last_frame_ms = 0;
    int prev_keys[8] = {};
};

bool key_pressed(ExplosionDemo* st, int slot, int down) {
    int prev = st->prev_keys[slot];
    st->prev_keys[slot] = down ? 1 : 0;
    return down && !prev;
}

bool load_shader(SageAssetManager* assets, const char* path, SageShaderAssetView* out) {
    SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
    return sage_asset_load(assets, path, SAGE_ASSET_SHADER, &h) == SAGE_OK &&
           sage_asset_get_shader(assets, h, out) == SAGE_OK;
}

bool open_volume(ExplosionDemo* st) {
    const size_t slash = st->volume_path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? std::string(".")
                                                       : st->volume_path.substr(0, slash);
    const std::string name = slash == std::string::npos ? st->volume_path
                                                        : st->volume_path.substr(slash + 1);
    SageVolumeConfig cfg;
    SageVolumeInfo info;
    if (!sage_volume_backend_available(SAGE_VOLUME_VIBRANT) ||
        !(st->vol_vfs = sage_vfs_stdio_create(dir.c_str(), nullptr)))
        return false;
    cfg = sage_volume_config_default();
    cfg.backend = SAGE_VOLUME_VIBRANT;
    cfg.memory_budget_bytes = 512ull * 1024ull * 1024ull;
    st->volume = sage_volume_open_vfs(&cfg, st->vol_vfs, name.c_str(), 0, 0, nullptr);
    if (!st->volume || sage_volume_player_backend(st->volume) != SAGE_VOLUME_VIBRANT)
        return false;
    if (sage_volume_seek(st->volume, 0, 1) != SAGE_OK)
        return false;
    sage_volume_info(st->volume, &info);
    float ext[3];
    for (int k = 0; k < 3; ++k)
        ext[k] = (float)info.dimensions[k] * info.voxel_size_m;
    st->vol_extent = std::max(ext[0], std::max(ext[1], ext[2]));
    for (int k = 0; k < 3; ++k)
        st->vol_center[k] = info.origin[k] + ext[k] * .5f;
    st->floor_y = info.origin[1] - .01f * st->vol_extent;
    {
        /* Pre-harness framing: yaw .9, pitch .22, 1.55 extents from the plume. */
        SageDemoCameraConfig cc = sage_demo_camera_config_default();
        const float yaw = .9f, pitch = .22f, dist = st->vol_extent * 1.55f;
        cc.target[0] = st->vol_center[0];
        cc.target[1] = info.origin[1] + ext[1] * .52f;
        cc.target[2] = st->vol_center[2];
        cc.position[0] = cc.target[0] + dist * std::sin(yaw) * std::cos(pitch);
        cc.position[1] = cc.target[1] + dist * std::sin(pitch);
        cc.position[2] = cc.target[2] + dist * std::cos(yaw) * std::cos(pitch);
        cc.fov_y_degrees = 45.0f;
        cc.min_distance = st->vol_extent * .45f;
        cc.max_distance = st->vol_extent * 5.0f;
        cc.min_elevation_deg = 1.0f;
        cc.max_elevation_deg = 77.0f;
        cc.key_turn_speed = .9f;
        cc.key_zoom_speed = .6f;
        cc.move_speed = st->vol_extent * .5f; /* free-fly scale follows the volume */
        sage_demo_camera_init(&st->camera, &cc);
    }

    st->seq = sage_seq_create(nullptr);
    if (!st->seq)
        return false;
    SageSeqVolumeTrack track = {};
    track.player = st->volume;
    track.start_s = 0;
    track.end_s = (float)info.frame_count / info.frames_per_second;
    track.playback_rate = st->rate;
    track.fade_in_s = 0;
    track.fade_out_s = 0;
    track.gain = 1;
    track.loop = 1;
    if (sage_seq_add_volume_track(st->seq, &track) != SAGE_OK)
        return false;
    sage_seq_set_duration(st->seq, track.end_s > .1f ? track.end_s : .1f, 1);
    sage_seq_seek(st->seq, 0);
    sage_seq_play(st->seq);
    return true;
}

void place_rocks(ExplosionDemo* st) {
    const float radius = st->vol_extent * .55f;
    st->rock_count = 0;
    for (int i = 0; i < 6; ++i) {
        const float a = (float)i * (2.0f * kPi / 6.0f) + .35f;
        Rock& r = st->rocks[st->rock_count++];
        r.x = st->vol_center[0] + std::cos(a) * radius;
        r.z = st->vol_center[2] + std::sin(a) * radius;
        r.y = st->floor_y + st->vol_extent * .015f;
        r.scale = st->vol_extent * (.028f + .018f * (float)((i * 7) % 4));
        r.spin = a;
    }
}

bool init_scene(ExplosionDemo* st, SageGpuDevice* gpu, int use_swapchain) {
    SageRender3DShaders sh = {};
    struct ShMap {
        const char* name;
        SageShaderAssetView* dst;
    } maps[] = {
        {"shaders/r3d_shadow.vert", &sh.shadow_vs},
        {"shaders/r3d_shadow.frag", &sh.shadow_fs},
        {"shaders/r3d_depth.vert", &sh.depth_vs},
        {"shaders/r3d_pbr.vert", &sh.pbr_vs},
        {"shaders/r3d_pbr.frag", &sh.pbr_fs},
        {"shaders/r3d_pbr_cutout.frag", &sh.pbr_cutout_fs},
        {"shaders/r3d_pbr_trans.frag", &sh.pbr_trans_fs},
        {"shaders/r3d_pbr_sss_diff.frag", &sh.pbr_sss_diff_fs},
        {"shaders/r3d_pbr_sss_spec.frag", &sh.pbr_sss_spec_fs},
        {"shaders/r3d_ssss.frag", &sh.ssss_fs},
        {"shaders/r3d_blur.vert", &sh.blur_vs},
        {"shaders/r3d_blur.frag", &sh.blur_fs},
        {"shaders/r3d_debug.vert", &sh.debug_vs},
        {"shaders/r3d_debug.frag", &sh.debug_fs},
        {"shaders/r3d_post.vert", &sh.post_vs},
        {"shaders/r3d_post.frag", &sh.post_fs},
        {"shaders/sky_vol.vert", &sh.sky_vol_vs},
        {"shaders/sky_vol.frag", &sh.sky_vol_fs},
        {"shaders/sky_comp.vert", &sh.sky_comp_vs},
        {"shaders/sky_comp.frag", &sh.sky_comp_fs},
        {"shaders/ui.vert", &st->sh_ui_vs},
        {"shaders/ui.frag", &st->sh_ui_fs},
    };
    SageRender3DConfig rc;
    SageFluidRenderConfig fc;
    SageFluidVolumeTuning tuning = {};
    st->gpu = gpu;
    st->vfs = sage_vfs_stdio_create(st->pack_dir.c_str(), nullptr);
    if (!st->vfs)
        return false;
    {
        SageAssetManagerConfig ac = sage_asset_manager_config_default();
        ac.job_pool = st->jobs;
        st->assets = sage_asset_manager_create(&ac, nullptr);
    }
    if (!st->assets || sage_asset_mount_pack(st->assets, st->vfs, "demo.sagepack") != SAGE_OK)
        return false;
    for (auto& m : maps)
        if (!load_shader(st->assets, m.name, m.dst))
            return false;

    rc = sage_r3d_config_default();
    rc.width = st->width;
    rc.height = st->height;
    rc.use_swapchain = use_swapchain;
    rc.enable_shadows = 1;
    rc.enable_hdr_post = 1;
    rc.enable_ssao = 0;
    st->r3d = sage_r3d_create(gpu, &rc, &sh, nullptr);
    if (!st->r3d)
        return false;
    /* Unit ground plane; the volume extent sizes it at submit time. */
    if (sage_r3d_mesh_create_plane(st->r3d, 1.0f, 1.0f, &st->mesh_floor) != SAGE_OK ||
        sage_r3d_mesh_create_sphere(st->r3d, 1.0f, 20, 28, &st->mesh_rock) != SAGE_OK)
        return false;
    {
        SageMaterialDesc d = sage_material_preset(SAGE_MAT_PRESET_ASPHALT);
        d.base_color[0] = .20f;
        d.base_color[1] = .17f;
        d.base_color[2] = .15f;
        d.base_weight = 1.0f;
        d.roughness = .92f;
        st->mat_floor = sage_r3d_material_from_desc(&d);
        d = sage_material_preset(SAGE_MAT_PRESET_COBBLESTONE);
        d.base_color[0] = .30f;
        d.base_color[1] = .27f;
        d.base_color[2] = .24f;
        d.roughness = .88f;
        st->mat_rock = sage_r3d_material_from_desc(&d);
    }

    fc = sage_fluid_render_config_default();
    fc.color_format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    st->fr = sage_fluid_render_create(gpu, &fc, nullptr);
    if (!st->fr)
        return false;
    if (!open_volume(st))
        return false;
    place_rocks(st);
    tuning.sigma_scale = st->sigma;
    tuning.albedo = st->albedo;
    tuning.ambient = .22f;
    tuning.history_blend = .9f;
    tuning.shadow_dim = 64;
    tuning.memory_budget_bytes = 0;
    if (sage_fluid_render_set_volume_tuning(st->fr, &tuning) != SAGE_OK ||
        sage_fluid_render_set_volume(st->fr, st->volume, 0) != SAGE_OK)
        return false;
    sage_r3d_set_volumetric_pass(st->r3d, volumetric_cb, st);
    return true;
}

void submit_scene(ExplosionDemo* st) {
    SageCamera3D cam = sage_r3d_camera_default();
    sage_demo_camera_apply(&st->camera, &cam);
    cam.near_plane = .1f;
    cam.far_plane = std::max(500.0f, sage_demo_camera_distance(&st->camera) * 30.0f);

    SageSunLight3D sun = sage_r3d_sun_default();
    sun.direction[0] = .42f;
    sun.direction[1] = -.58f;
    sun.direction[2] = -.30f;
    sun.color[0] = 1.0f;
    sun.color[1] = .84f;
    sun.color[2] = .66f;
    sun.intensity = 3.4f;
    sun.cast_shadows = 1;

    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = SAGE_TONEMAP_ACES;
    post.exposure = .95f;
    post.bloom_threshold = .85f;
    post.bloom_strength = .42f;

    const float sky_zenith[3] = {.05f, .07f, .13f};
    const float sky_horizon[3] = {.38f, .24f, .17f};
    const float ground[3] = {.07f, .06f, .05f};
    sage_r3d_set_sky_colors(st->r3d, sky_zenith, sky_horizon, ground);
    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    SageTransform floor_tf = make_transform(st->vol_center[0], st->floor_y, st->vol_center[2],
                                           st->vol_extent * 9.0f, 0);
    (void)sage_r3d_submit_mesh(st->r3d, st->mesh_floor, &floor_tf, &st->mat_floor, 0);
    for (int i = 0; i < st->rock_count; ++i) {
        const Rock& r = st->rocks[i];
        SageTransform tf = make_transform(r.x, r.y - r.scale * .35f, r.z, r.scale, r.spin);
        (void)sage_r3d_submit_mesh(st->r3d, st->mesh_rock, &tf, &st->mat_rock, 1);
    }
}

SageResult volumetric_cb(SageGpuDevice* gpu, SageGpuTexture scene_color, SageGpuTexture scene_depth,
                         SageGpuTexture out_color, const SageR3DVolumetricView* vv, void* ud) {
    ExplosionDemo* st = (ExplosionDemo*)ud;
    SageFluidRenderView v = sage_fluid_render_view_default();
    (void)gpu;
    if (!st || !st->fr || !vv)
        return SAGE_ERR_ARGUMENT;
    std::memcpy(v.view_proj, vv->view_proj.m, sizeof(v.view_proj));
    std::memcpy(v.camera_position, vv->camera_position, sizeof(v.camera_position));
    std::memcpy(v.camera_forward, vv->camera_forward, sizeof(v.camera_forward));
    std::memcpy(v.camera_right, vv->camera_right, sizeof(v.camera_right));
    std::memcpy(v.camera_up, vv->camera_up, sizeof(v.camera_up));
    std::memcpy(v.sun_direction, vv->sun_direction, sizeof(v.sun_direction));
    std::memcpy(v.sun_color, vv->sun_color, sizeof(v.sun_color));
    std::memcpy(v.sky_zenith, vv->sky_zenith, sizeof(v.sky_zenith));
    std::memcpy(v.sky_horizon, vv->sky_horizon, sizeof(v.sky_horizon));
    v.near_plane = vv->near_plane;
    v.far_plane = vv->far_plane;
    v.fov_y_radians = vv->fov_y_radians;
    v.aspect = vv->aspect;
    v.sun_intensity = vv->sun_intensity;
    v.exposure = vv->exposure;
    v.time_seconds = vv->time_seconds;
    v.width = vv->width;
    v.height = vv->height;
    return sage_fluid_render_draw(st->fr, scene_color, scene_depth, out_color, &v);
}

SageResult render_frame(ExplosionDemo* st, float dt) {
    const auto t0 = std::chrono::steady_clock::now();
    uint32_t count = 0;
    if (sage_gpu_frame_begin(st->gpu) != SAGE_OK)
        return SAGE_ERR_RENDER;
    if (!st->paused && st->seq) {
        sage_seq_update(st->seq, dt, nullptr, nullptr);
        (void)sage_seq_eval_volumes(st->seq, st->vol_states, SAGE_SEQ_MAX_VOLUME_TRACKS, &count);
    }
    submit_scene(st);
    SageResult r = sage_r3d_render_in_frame(st->r3d);
    SageResult end = sage_gpu_frame_end(st->gpu);
    st->last_frame_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    return r == SAGE_OK ? end : r;
}

void update_hud(ExplosionDemo* st) {
    if (!st->ui)
        return;
    char buf[256];
    SageVolumeInfo vi;
    SageFluidRenderVolumeStats vs;
    if (st->fps_accum > .5f) {
        st->fps = (float)st->fps_frames / st->fps_accum;
        st->fps_accum = 0;
        st->fps_frames = 0;
    }
    sage_volume_info(st->volume, &vi);
    sage_fluid_render_get_volume_stats(st->fr, &vs);
    std::snprintf(buf, sizeof(buf),
                  "frame %u/%u  blend %.2f  |  %u bricks  |  streamed %.1f MB  resident %.1f MB\n"
                  "%.2f ms/frame  %.1f fps  |  sigma %.2f  albedo %.2f",
                  vi.frame_a, vi.frame_count, vi.frame_blend, vs.leaf_count,
                  (double)vs.payload_bytes / 1048576.0, (double)vs.gpu_bytes / 1048576.0,
                  st->last_frame_ms, st->fps, st->sigma, st->albedo);
    sage_ui_set_text(st->ui, st->ui_stats, buf);
}

void update_input(ExplosionDemo* st, const SageInput* in, float dt) {
    if (!in)
        return;
    if (key_pressed(st, 0, sage_input_key_down(in, SAGE_KEY_SPACE)))
        st->paused = !st->paused;
    if (key_pressed(st, 1, sage_input_key_down(in, SAGE_KEY_F1)))
        st->show_hud = !st->show_hud;
    if (key_pressed(st, 2, sage_input_key_down(in, SAGE_KEY_R))) {
        sage_seq_seek(st->seq, 0);
        sage_seq_play(st->seq);
        st->paused = 0;
    }
    const int on_panel = st->show_hud && in->mouse_x < 774.0f && in->mouse_y < 136.0f;
    sage_demo_camera_update(&st->camera, in, dt, on_panel);
}

/* ------------------------------------------------------------ app mode --- */

SageResult demo_init(SageApp* app, void* ud) {
    ExplosionDemo* st = (ExplosionDemo*)ud;
    SageGpuDevice* gpu = sage_app_gpu(app);
    st->platform = sage_app_platform(app);
    st->jobs = sage_app_jobs(app);
    if (!gpu)
        return SAGE_ERR_UNSUPPORTED;
    sage_platform_output_size(st->platform, &st->width, &st->height, nullptr);
    if (!init_scene(st, gpu, 1))
        return SAGE_ERR_NOT_FOUND;
    sage_r3d_set_overlay_callback(st->r3d, demo_overlay, st);
    sage_app_set_gpu_render(app, demo_gpu_render, st);
    st->ui = sage_ui_create(nullptr);
    if (st->ui) {
        const float bg[4] = {.03f, .04f, .07f, .84f};
        const float border[4] = {.9f, .55f, .28f, .9f};
        const float white[4] = {.95f, .97f, 1.0f, 1.0f};
        const float ember[4] = {1.0f, .62f, .28f, 1.0f};
        const float gold[4] = {1.0f, .84f, .38f, 1.0f};
        st->ui_panel = sage_ui_add_panel(st->ui, {14, 14, 760, 122}, bg, border);
        st->ui_title =
            sage_ui_add_label(st->ui, 26, 24, 1.3f, "SAGE · VIBRANT GROUND EXPLOSION", ember);
        st->ui_stats = sage_ui_add_label(st->ui, 26, 52, 1.0f, "", white);
        st->ui_hint =
            sage_ui_add_label(st->ui, 26, 76, 1.0f, "", gold);
        sage_ui_set_text(st->ui, st->ui_hint,
                         "CC0 VDB · EmberGen/JangaFX  |  WASD/Drag:Orbit  Q/E/Wheel:Zoom  "
                         "C:Camera  Space:Pause  R:Restart  F1:HUD");
    }
    return SAGE_OK;
}

void demo_frame(SageApp* app, float dt, void* ud) {
    ExplosionDemo* st = (ExplosionDemo*)ud;
    const SageInput* in = sage_app_input(app);
    const float fdt = (dt > 0 && dt <= .25f) ? dt : .016f;
    st->fps_accum += fdt;
    st->fps_frames++;
    if (in && sage_input_key_down(in, SAGE_KEY_ESCAPE)) {
        sage_app_request_quit(app);
        return;
    }
    update_input(st, in, fdt);
    if (st->ui && in) {
        /* Rebuild the retained panel batch every frame (before the harness port it
         * was never built, so the panel did not draw), then the shared strip. */
        sage_ui_update(st->ui, in, st->width, st->height, fdt);
        SageDemoHud hud = {};
        hud.fps = st->fps;
        hud.frame_ms = (float)st->last_frame_ms;
        hud.camera_mode = sage_demo_camera_mode_name(st->camera.mode);
        hud.camera_key = "C";
        hud.mode_age_s = st->camera.mode_age_s;
        hud.hint = "WASD/DRAG ORBIT  Q/E/WHEEL ZOOM";
        sage_demo_hud_draw(st->ui, st->width, st->height, &hud);
    }
    (void)render_frame(st, fdt);
    update_hud(st);
}

SageResult demo_gpu_render(SageApp*, SageGpuDevice*, int32_t w, int32_t h, float dt, void* ud) {
    ExplosionDemo* st = (ExplosionDemo*)ud;
    if (!st || !st->r3d)
        return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    st->width = w;
    st->height = h;
    return render_frame(st, dt);
}

SageResult demo_overlay(SageGpuDevice* gpu, SageGpuRenderPass pass, int32_t width, int32_t height,
                        void* ud) {
    ExplosionDemo* st = (ExplosionDemo*)ud;
    if (!st || !st->ui || !st->show_hud)
        return SAGE_OK;
    if (!st->ui_gpu_inited &&
        sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK)
        st->ui_gpu_inited = 1;
    if (st->ui_gpu_inited)
        return sage_ui_render_gpu(st->ui, gpu, width, height);
    return SAGE_OK;
}

void demo_shutdown(SageApp*, void* ud) {
    ExplosionDemo* st = (ExplosionDemo*)ud;
    if (!st)
        return;
    if (st->fr)
        sage_fluid_render_clear(st->fr, 7);
    if (st->ui)
        sage_ui_destroy(st->ui);
    if (st->seq)
        sage_seq_destroy(st->seq);
    if (st->volume)
        sage_volume_close(st->volume);
    if (st->fr)
        sage_fluid_render_destroy(st->fr);
    if (st->r3d)
        sage_r3d_destroy(st->r3d);
    if (st->assets)
        sage_asset_manager_destroy(st->assets);
    if (st->vfs)
        sage_vfs_destroy(st->vfs);
    if (st->vol_vfs)
        sage_vfs_destroy(st->vol_vfs);
}

/* ---------------------------------------------------------------- bench --- */

bool write_ppm(const char* path, const uint8_t* rgba, int w, int h) {
    FILE* f = std::fopen(path, "wb");
    if (!f)
        return false;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; ++i)
        std::fwrite(rgba + (size_t)i * 4, 1, 3, f);
    std::fclose(f);
    return true;
}

int run_bench(ExplosionDemo* st) {
    SageGpuDeviceConfig gc = sage_gpu_device_config_default();
    SageGpuDevice* gpu;
    std::vector<uint8_t> pixels((size_t)st->width * st->height * 4);
    double sum_ms = 0;
    gc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    gc.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gc.surface_width = st->width;
    gc.surface_height = st->height;
    gpu = sage_gpu_device_create(&gc);
    if (!gpu) {
        std::puts("SKIP: Vulkan ICD unavailable");
        return 77;
    }
    if (!init_scene(st, gpu, 0)) {
        std::fprintf(stderr, "explosion demo: cannot open '%s' (cook it first; see "
                             "scripts/cook_ground_explosion.sh)\n",
                     st->volume_path.c_str());
        demo_shutdown(nullptr, st);
        sage_gpu_device_destroy(gpu);
        return 77;
    }
    {
        SageVolumeInfo vi;
        sage_volume_info(st->volume, &vi);
        std::printf("SAGE x Vibrant ground explosion: %u frames @ %.1f fps | %u^3 index domain | "
                    "%.2f m voxels | %.1f m extent\n",
                    vi.frame_count, vi.frames_per_second, vi.dimensions[0], vi.voxel_size_m,
                    st->vol_extent);
    }
    st->camera.config.auto_orbit_speed = .0035f * 30.0f;
    /* Warm-up (pipeline/atlas creation, first-frame uploads) is excluded. */
    for (int i = 0; i < 10; ++i) {
        sage_demo_camera_update(&st->camera, nullptr, 1.0f / 30.0f, 0); /* .0035 rad/frame spin */
        if (render_frame(st, 1.0f / 30.0f) != SAGE_OK) {
            std::fprintf(stderr, "warm-up frame %d failed\n", i);
            demo_shutdown(nullptr, st);
            sage_gpu_device_destroy(gpu);
            return 1;
        }
    }
    for (int i = 0; i < st->bench_frames; ++i) {
        sage_demo_camera_update(&st->camera, nullptr, 1.0f / 30.0f, 0); /* .0035 rad/frame spin */
        if (render_frame(st, 1.0f / 30.0f) != SAGE_OK) {
            std::fprintf(stderr, "frame %d failed\n", i);
            demo_shutdown(nullptr, st);
            sage_gpu_device_destroy(gpu);
            return 1;
        }
        sum_ms += st->last_frame_ms;
    }
    sage_gpu_device_wait_idle(gpu);
    {
        SageFluidRenderVolumeStats vs;
        sage_fluid_render_get_volume_stats(st->fr, &vs);
        uint32_t crc = 2166136261u;
        uint32_t nonbg = 0;
        if (sage_r3d_readback_rgba8(st->r3d, pixels.data(), st->width * 4) != SAGE_OK) {
            std::fprintf(stderr, "readback failed\n");
            demo_shutdown(nullptr, st);
            sage_gpu_device_destroy(gpu);
            return 1;
        }
        for (uint8_t b : pixels)
            crc = (crc ^ b) * 16777619u;
        for (int i = 0; i < st->width * st->height; ++i)
            if (pixels[(size_t)i * 4] != pixels[0] || pixels[(size_t)i * 4 + 1] != pixels[1] ||
                pixels[(size_t)i * 4 + 2] != pixels[2])
                ++nonbg;
        std::printf("%d frames: %.2f ms/frame (%.1f fps) | tier 3 vibrant: frame %u, %u bricks, "
                    "%.1f MB streamed, %.1f MB resident\n",
                    st->bench_frames, sum_ms / st->bench_frames,
                    1000.0 * st->bench_frames / std::max(sum_ms, 1e-6), vs.frame_index,
                    vs.leaf_count, (double)vs.payload_bytes / 1048576.0,
                    (double)vs.gpu_bytes / 1048576.0);
        std::printf("final frame CRC32 %08x, %u non-background pixels\n", crc, nonbg);
        if (!st->ppm_path.empty() &&
            write_ppm(st->ppm_path.c_str(), pixels.data(), st->width, st->height))
            std::printf("wrote %s\n", st->ppm_path.c_str());
        if (nonbg < 1000) {
            std::fprintf(stderr, "volume not visible (%u non-background pixels)\n", nonbg);
            demo_shutdown(nullptr, st);
            sage_gpu_device_destroy(gpu);
            return 1;
        }
    }
    demo_shutdown(nullptr, st);
    sage_gpu_device_destroy(gpu);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    ExplosionDemo st;
    int bench = 0;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto value = [&](const char* prefix) -> const char* {
            const size_t n = std::strlen(prefix);
            if (std::strncmp(a, prefix, n) != 0)
                return nullptr;
            if (a[n] == '=')
                return a + n + 1;
            return (i + 1 < argc) ? argv[++i] : nullptr;
        };
        if (std::strcmp(a, "--bench") == 0) {
            bench = 1;
        } else if (const char* v = value("--volume")) {
            st.volume_path = v;
        } else if (const char* v = value("--pack-dir")) {
            st.pack_dir = v;
        } else if (const char* v = value("--frames")) {
            st.bench_frames = std::max(1, std::atoi(v));
        } else if (const char* v = value("--width")) {
            st.width = std::max(64, std::atoi(v));
        } else if (const char* v = value("--height")) {
            st.height = std::max(64, std::atoi(v));
        } else if (const char* v = value("--sigma")) {
            st.sigma = (float)std::atof(v);
        } else if (const char* v = value("--albedo")) {
            st.albedo = (float)std::atof(v);
        } else if (const char* v = value("--rate")) {
            st.rate = clampf((float)std::atof(v), .05f, 8.0f);
        } else if (const char* v = value("--ppm")) {
            st.ppm_path = v;
        } else {
            std::fprintf(stderr,
                         "usage: sage_explosion_demo --volume=FILE.vbr [--bench] [--frames N]\n"
                         "       [--width W] [--height H] [--sigma F] [--albedo F] [--rate F]\n"
                         "       [--ppm OUT.ppm] [--pack-dir DIR]\n");
            return 2;
        }
    }
    if (st.volume_path.empty()) {
        std::fprintf(stderr, "sage_explosion_demo: --volume=FILE.vbr is required\n");
        return 2;
    }
    if (bench)
        return run_bench(&st);

    SageAppConfig app_cfg = sage_app_config_default();
    SageSdl3Config sdl_cfg;
    SagePlatform* plat;
    SageApp* app;
    SageResult r;
    app_cfg.width = st.width;
    app_cfg.height = st.height;
    app_cfg.vsync = SAGE_VSYNC_ON;
    app_cfg.gpu_memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
    app_cfg.enable_gpu = 1;
    app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
    app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
    app_cfg.title = "SAGE · Vibrant Ground Explosion";
    sdl_cfg = sage_platform_sdl3_config_default();
    sdl_cfg.title = app_cfg.title;
    sdl_cfg.width = st.width;
    sdl_cfg.height = st.height;
    sdl_cfg.vsync = app_cfg.vsync;
    sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
    plat = sage_platform_sdl3_create(&sdl_cfg, nullptr);
    if (!plat) {
        std::fprintf(stderr, "Vulkan window unavailable; the explosion demo needs Vulkan.\n");
        return 1;
    }
    app = sage_app_create(plat, &app_cfg, nullptr);
    if (!app) {
        sage_platform_destroy(plat);
        return 1;
    }
    r = sage_app_run(app, demo_init, demo_frame, demo_shutdown, &st);
    sage_app_destroy(app);
    sage_platform_destroy(plat);
    return r == SAGE_OK ? 0 : 1;
}
