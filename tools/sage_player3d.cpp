/* SPDX-License-Identifier: Apache-2.0 */
/*
 * sage_player3d — SAGE 3D packaged-game player (host shell).
 *
 * Wraps the headless sage_host3d core (ECS + Jolt + Waka + input actions +
 * camera + contact queue) with SDL3, SageRender3D and the presentation loop.
 *
 * Interface:
 *   sage_player3d --pack <file.sagepack> --scene <vpath> [--app-id <id>]
 *                 [--verbose] [--width N] [--height N] [--frames N]
 *                 [--backend auto|vulkan|gl|ink] [--no-vsync]
 *                 [--headless] [--screenshot file.ppm]
 *
 * Scene presentation contract (documented in MarbleCourse/README.md):
 * entities carrying a SageRenderBinding are drawn procedurally:
 *   render_binding.shader_id   0 = unit box, 1 = unit sphere, 2 = unit plane, 3 = unit cylinder
 *   render_binding.material_id 0..7 palette index
 *   transform.scale            visual size of the unit mesh (meters)
 * Renderable entities are interpolated between the previous and current
 * fixed-step transforms with sage_ecs_interpolation().
 */
#include "sage/sage_asset.h"
#include "sage/sage_audio.h"
#include "sage/sage_host3d.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_ui.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

constexpr uint32_t kPaletteCount = 8u;
struct PaletteEntry {
    float base_color[4];
    float metallic;
    float roughness;
};
constexpr PaletteEntry kPalette[kPaletteCount] = {
    { { 0.58f, 0.60f, 0.64f, 1.0f }, 0.02f, 0.85f }, /* 0 stone */
    { { 0.28f, 0.60f, 0.34f, 1.0f }, 0.00f, 0.80f }, /* 1 turf */
    { { 0.16f, 0.45f, 0.86f, 1.0f }, 0.65f, 0.16f }, /* 2 marble blue */
    { { 0.86f, 0.25f, 0.22f, 1.0f }, 0.05f, 0.50f }, /* 3 bumper red */
    { { 0.95f, 0.75f, 0.20f, 1.0f }, 0.85f, 0.25f }, /* 4 gold */
    { { 0.92f, 0.52f, 0.16f, 1.0f }, 0.05f, 0.60f }, /* 5 orange */
    { { 0.55f, 0.32f, 0.78f, 1.0f }, 0.10f, 0.50f }, /* 6 purple */
    { { 0.90f, 0.90f, 0.92f, 1.0f }, 0.20f, 0.40f }  /* 7 white */
};

struct Player3D {
    std::string pack_dir;
    std::string pack_name;
    std::string scene;
    std::string app_id;
    std::string screenshot;
    int verbose = 0;
    int headless = 0;
    int autoplay = 0;
    int autoplay_phase = -1;
    SageInput autoplay_input;
    uint32_t frames_limit = 0;
    uint32_t frames_rendered = 0;
    int failed_reported = 0;

    SageHost3D* host = nullptr;
    SageAssetManager* assets = nullptr; /* borrowed from host */
    SageUiContext* ui = nullptr;
    SageShaderAssetView sh_ui_vs;
    SageShaderAssetView sh_ui_fs;
    int ui_gpu_inited = 0;
    float last_dt = 1.0f / 60.0f;
    SageRender3D* r3d = nullptr;
    SageGpuDevice* ink_gpu = nullptr;
    uint8_t* ink_readback = nullptr;
    int32_t ink_w = 0;
    int32_t ink_h = 0;
    uint8_t* shot_rgba = nullptr;   /* GPU offscreen screenshot buffer (RGBA8, top-down) */
    int32_t shot_w = 0;
    int32_t shot_h = 0;
    SageMesh3D mesh_box = SAGE_R3D_INVALID_MESH;
    SageMesh3D mesh_sphere = SAGE_R3D_INVALID_MESH;
    SageMesh3D mesh_plane = SAGE_R3D_INVALID_MESH;
    SageMesh3D mesh_cylinder = SAGE_R3D_INVALID_MESH;
    SageMaterial3D palette[kPaletteCount];
};

void print_usage() {
    std::fprintf(stderr,
        "sage_player3d — SAGE 3D packaged-game player\n"
        "Usage: sage_player3d --pack <file.sagepack> --scene <vpath> [options]\n"
        "  --app-id <id>          expected application id (checked against app/manifest)\n"
        "  --verbose              log host boot/tick detail and final statistics\n"
        "  --width N --height N   initial window size (default 960x540)\n"
        "  --frames N             quit after N rendered frames (scripted runs)\n"
        "  --backend auto|vulkan|gl|ink   graphics backend preference\n"
        "  --no-vsync             disable vertical sync\n"
        "  --headless             offscreen Ink render (no window), for tests\n"
        "  --screenshot FILE.ppm  write the last offscreen frame (headless/ink)\n"
        "  --autoplay             deterministic scripted input trace (live demo)\n");
}

bool match_flag(int argc, char** argv, int* i, const char* name, std::string* out) {
    const size_t n = std::strlen(name);
    if (std::strcmp(argv[*i], name) == 0) {
        if (*i + 1 >= argc) return false;
        *out = argv[++(*i)];
        return true;
    }
    if (std::strncmp(argv[*i], name, n) == 0 && argv[*i][n] == '=') {
        *out = argv[*i] + n + 1;
        return true;
    }
    return false;
}

bool split_pack_path(const std::string& path, std::string* dir, std::string* name) {
    const size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) {
        *dir = ".";
        *name = path;
    } else {
        *dir = path.substr(0, slash);
        *name = path.substr(slash + 1u);
        if (dir->empty()) *dir = "/";
    }
    return !name->empty();
}

void build_materials(Player3D* st) {
    for (uint32_t i = 0u; i < kPaletteCount; ++i) {
        SageMaterial3D m = sage_r3d_material_default();
        std::memcpy(m.base_color, kPalette[i].base_color, sizeof(m.base_color));
        m.metallic = kPalette[i].metallic;
        m.roughness = kPalette[i].roughness;
        st->palette[i] = m;
    }
}

bool load_shaders(Player3D* st, SageRender3DShaders* out_shaders) {
    static const char* kNames[8] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert", "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert", "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert", "shaders/r3d_post.frag"
    };
    SageShaderAssetView* dst[8] = {
        &out_shaders->shadow_vs, &out_shaders->shadow_fs,
        &out_shaders->pbr_vs, &out_shaders->pbr_fs,
        &out_shaders->debug_vs, &out_shaders->debug_fs,
        &out_shaders->post_vs, &out_shaders->post_fs
    };
    for (int i = 0; i < 8; ++i) {
        SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
        if (sage_asset_load(st->assets, kNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) {
            std::fprintf(stderr, "sage_player3d: missing 3D shader asset: %s\n", kNames[i]);
            return false;
        }
    }
    /* Retained UI shaders (HUD overlay); required for the GPU overlay path. */
    {
        SageAssetHandle hv = SAGE_ASSET_INVALID_HANDLE;
        SageAssetHandle hf = SAGE_ASSET_INVALID_HANDLE;
        if (sage_asset_load(st->assets, "shaders/ui.vert", SAGE_ASSET_SHADER, &hv) != SAGE_OK ||
            sage_asset_get_shader(st->assets, hv, &st->sh_ui_vs) != SAGE_OK ||
            sage_asset_load(st->assets, "shaders/ui.frag", SAGE_ASSET_SHADER, &hf) != SAGE_OK ||
            sage_asset_get_shader(st->assets, hf, &st->sh_ui_fs) != SAGE_OK) {
            std::printf("sage_player3d: no shaders/ui.* assets; HUD overlay disabled\n");
        }
    }
    return true;
}

void build_scene_and_submit(Player3D* st, SageWorld* world) {
    const SageWakaCamera* cam_state = sage_host3d_camera(st->host);
    SageCamera3D cam = sage_r3d_camera_default();
    SageSunLight3D sun = sage_r3d_sun_default();
    SagePostConfig3D post = sage_r3d_post_default();
    SageTransformView cur;
    SageTransformView prev;
    SageRenderBindingView binds;
    float alpha;

    if (cam_state && cam_state->valid) {
        cam.position[0] = cam_state->position[0];
        cam.position[1] = cam_state->position[1];
        cam.position[2] = cam_state->position[2];
        cam.target[0] = cam_state->target[0];
        cam.target[1] = cam_state->target[1];
        cam.target[2] = cam_state->target[2];
        cam.fov_y_degrees = cam_state->fov_y_degrees;
    }
    sun.direction[0] = -0.48f;
    sun.direction[1] = -0.80f;
    sun.direction[2] = -0.36f;
    sun.intensity = 3.1f;
    sun.shadow_extent = 24.0f;
    sun.cast_shadows = 1;
    post.exposure = 1.05f;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);
    {
        const float zenith[3] = { 0.24f, 0.45f, 0.84f };
        const float horizon[3] = { 0.72f, 0.82f, 0.95f };
        const float ground[3] = { 0.35f, 0.38f, 0.40f };
        sage_r3d_set_sky_colors(st->r3d, zenith, horizon, ground);
    }

    if (!world) return;
    if (sage_ecs_transform_view(world, &cur) != SAGE_OK) return;
    if (sage_ecs_transform_previous_view(world, &prev) != SAGE_OK) prev.count = 0u;
    if (sage_ecs_render_binding_view(world, &binds) != SAGE_OK) return;
    alpha = sage_ecs_interpolation(world);
    if (!(alpha >= 0.0f && alpha <= 1.0f)) alpha = 1.0f;

    for (uint32_t i = 0u; i < cur.count; ++i) {
        const SageEntity e = cur.entities[i];
        const SageRenderBinding* binding = nullptr;
        SageTransform tf;
        const uint32_t kind = 0u;
        (void)kind;
        uint32_t j;
        for (j = 0u; j < binds.count; ++j) {
            if (binds.entities[j] == e) {
                binding = &binds.components[j];
                break;
            }
        }
        if (!binding) continue;
        tf = cur.components[i];
        if (prev.count == cur.count && prev.entities[i] == e) {
            SageTransform blended;
            sage_transform_lerp(&prev.components[i], &cur.components[i], alpha, &blended);
            tf = blended;
        }
        {
            SageMesh3D mesh = st->mesh_box;
            int32_t cast_shadow = 1;
            if (binding->shader_id == 1u) mesh = st->mesh_sphere;
            else if (binding->shader_id == 2u) {
                mesh = st->mesh_plane;
                cast_shadow = 0;
            } else if (binding->shader_id == 3u) {
                mesh = st->mesh_cylinder;
            }
            if (mesh == SAGE_R3D_INVALID_MESH) continue;
            (void)sage_r3d_submit_mesh(st->r3d, mesh, &tf,
                                       &st->palette[binding->material_id % kPaletteCount],
                                       cast_shadow);
        }
    }
}

extern "C" SageResult player3d_ui_overlay(SageGpuDevice* gpu, SageGpuRenderPass pass,
                                         int32_t w, int32_t h, void* ud) {
    Player3D* st = static_cast<Player3D*>(ud);
    if (!st || !st->ui) return SAGE_OK;
    if (!st->ui_gpu_inited) {
        if (sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK) {
            st->ui_gpu_inited = 1;
        }
    }
    if (st->ui_gpu_inited) {
        return sage_ui_render_gpu(st->ui, gpu, w, h);
    }
    return SAGE_OK;
}

extern "C" SageResult player3d_gpu_render(SageApp* app,
                                          SageGpuDevice* /*gpu*/,
                                          int32_t width,
                                          int32_t height,
                                          float /*time*/,
                                          void* ud) {
    Player3D* st = static_cast<Player3D*>(ud);
    SageResult r;
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    if (st->ui) {
        (void)sage_host3d_set_viewport(st->host, width, height);
        sage_ui_update(st->ui, sage_app_input(app), width, height, st->last_dt);
    }
    build_scene_and_submit(st, sage_app_world(app));
    (void)sage_r3d_resize(st->r3d, width, height);
    r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
        if (!st->screenshot.empty() && width > 0 && height > 0) {
            size_t need = (size_t)width * (size_t)height * 4u;
            if (!st->shot_rgba) st->shot_rgba = static_cast<uint8_t*>(sage_alloc(nullptr, need));
            if (st->shot_rgba &&
                sage_r3d_readback_rgba8(st->r3d, st->shot_rgba, width * 4) == SAGE_OK) {
                st->shot_w = width;
                st->shot_h = height;
            }
        }
    }
    return r;
}

/* Ink fallback: presents the readback frame through the software renderer. */
extern "C" void player3d_ink_blit_shader(float out_rgba[4],
                                         float frag_x, float frag_y,
                                         float resolution_x, float resolution_y,
                                         float /*time*/,
                                         const SageRenderScene* /*scene*/,
                                         const void* ud) {
    const Player3D* st = static_cast<const Player3D*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.80f; out_rgba[1] = 0.84f; out_rgba[2] = 0.88f; out_rgba[3] = 1.0f;
        return;
    }
    {
        int sx = (int)((frag_x / (resolution_x > 0.0f ? resolution_x : 1.0f)) * (float)st->ink_w);
        int sy = (int)((1.0f - (frag_y / (resolution_y > 0.0f ? resolution_y : 1.0f))) * (float)st->ink_h);
        const uint8_t* px;
        if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
        if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
        px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
        out_rgba[0] = (float)px[0] * (1.0f / 255.0f);
        out_rgba[1] = (float)px[1] * (1.0f / 255.0f);
        out_rgba[2] = (float)px[2] * (1.0f / 255.0f);
        out_rgba[3] = 1.0f;
    }
}

/* Deterministic scripted input trace for live-window demonstrations:
 * settle -> roll forward (W) -> grounded hop (Space) -> continue rolling off
 * the start pad (fall-out respawn) -> yaw orbit (Q) -> restart (R). Input is
 * synthesized through the same SageInput -> sage_host3d_sample_input path the
 * real devices use. Frame-based schedule assumes a ~60 Hz presentation. */
static void player3d_autoplay_input(Player3D* st, uint32_t frame) {
    SageInput* in = &st->autoplay_input;
    int phase;
    static const char* kPhaseNames[7] = {
        "countdown (input locked at 3-2-1)", "roll forward (W)", "hop (Space)",
        "roll to the goal (W)", "orbit yaw (Q)", "restart (R)", "fresh countdown"
    };
    sage_input_begin_frame(in);
    /* Frames assume the 60 Hz fixed tick: the 3 s countdown ends at frame ~181.
     * A held-W run reaches the goal about 850 ticks after GO. */
    if (frame < 200u) phase = 0;
    else if (frame < 520u) phase = 1;
    else if (frame < 532u) phase = 2;
    else if (frame < 1120u) phase = 3;
    else if (frame < 1180u) phase = 4;
    else if (frame < 1190u) phase = 5;
    else phase = 6;
    sage_input_feed_key(in, SAGE_KEY_W, (phase == 1 || phase == 2 || phase == 3) ? 1 : 0);
    sage_input_feed_key(in, SAGE_KEY_SPACE, phase == 2 ? 1 : 0);
    sage_input_feed_key(in, SAGE_KEY_Q, phase == 4 ? 1 : 0);
    sage_input_feed_key(in, SAGE_KEY_R, (phase == 5 && frame < 1195u) ? 1 : 0);
    if (phase != st->autoplay_phase) {
        st->autoplay_phase = phase;
        if (st->verbose) {
            std::printf("sage_player3d: autoplay phase %d: %s (frame %u)\n",
                        phase, kPhaseNames[phase], (unsigned)frame);
        }
    }
}

extern "C" void player3d_frame(SageApp* app, float dt, void* ud) {
    Player3D* st = static_cast<Player3D*>(ud);
    const SageInput* in = sage_app_input(app);
    if (dt > 0.0f) st->last_dt = dt;
    if (st->autoplay) {
        player3d_autoplay_input(st, st->frames_rendered);
        (void)sage_host3d_sample_input(st->host, &st->autoplay_input);
    } else if (in) {
        (void)sage_host3d_sample_input(st->host, in);
    }

    if (!st->failed_reported && sage_host3d_script_failed(st->host)) {
        char err[256];
        err[0] = '\0';
        (void)sage_host3d_last_error(st->host, err, sizeof(err));
        std::fprintf(stderr, "sage_player3d: script failure: %s\n", err);
        st->failed_reported = 1;
        sage_app_request_quit(app);
        return;
    }

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        const SageInput* ui_in = st->autoplay ? &st->autoplay_input : in;
        build_scene_and_submit(st, sage_app_world(app));
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
        if (st->ui) {
            /* Ink/headless path: composite retained HUD quads over the frame. */
            (void)sage_host3d_set_viewport(st->host, st->ink_w, st->ink_h);
            sage_ui_update(st->ui, ui_in, st->ink_w, st->ink_h, dt);
            sage_ui_rasterize_rgba8(st->ui, st->ink_readback, st->ink_w, st->ink_h, st->ink_w * 4);
        }
    }

    if (st->frames_limit && st->frames_rendered >= st->frames_limit) {
        sage_app_request_quit(app);
    }
}

extern "C" SageResult player3d_init(SageApp* app, void* ud) {
    Player3D* st = static_cast<Player3D*>(ud);
    SageRender3DShaders shaders;
    SageRender3DConfig rcfg = sage_r3d_config_default();
    SageGpuDevice* gpu = sage_app_gpu(app);

    std::memset(&shaders, 0, sizeof(shaders));
    st->assets = sage_host3d_assets(st->host);
    if (!load_shaders(st, &shaders)) return SAGE_ERR_NOT_FOUND;

    rcfg.shadow_map_size = 1024;
    rcfg.enable_shadows = 1;
    rcfg.enable_hdr_post = 1;

    if (gpu) {
        int32_t out_w = 960, out_h = 540;
        float scale = 1.0f;
        sage_platform_output_size(sage_app_platform(app), &out_w, &out_h, &scale);
        rcfg.width = out_w > 0 ? out_w : 960;
        rcfg.height = out_h > 0 ? out_h : 540;
        /* --screenshot renders offscreen so the real GPU pipeline can be read
         * back (swapchain images are not readable through this API). */
        rcfg.use_swapchain = st->screenshot.empty() ? 1 : 0;
        st->r3d = sage_r3d_create(gpu, &rcfg, &shaders, nullptr);
        if (!st->r3d) return SAGE_ERR_RENDER;
        sage_r3d_set_overlay_callback(st->r3d, player3d_ui_overlay, st);
        sage_app_set_gpu_render(app, player3d_gpu_render, st);
    } else {
        SageGpuDeviceConfig icfg = sage_gpu_device_config_default();
        icfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        icfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        icfg.surface_width = 640;
        icfg.surface_height = 360;
        st->ink_gpu = sage_gpu_device_create(&icfg);
        if (!st->ink_gpu) return SAGE_ERR_RENDER;
        rcfg.width = 640;
        rcfg.height = 360;
        rcfg.use_swapchain = 0;
        st->r3d = sage_r3d_create(st->ink_gpu, &rcfg, &shaders, nullptr);
        if (!st->r3d) return SAGE_ERR_RENDER;
        st->ink_w = 640;
        st->ink_h = 360;
        st->ink_readback = static_cast<uint8_t*>(
            sage_alloc(nullptr, (size_t)st->ink_w * (size_t)st->ink_h * 4u));
        if (!st->ink_readback) return SAGE_ERR_NOMEM;
        std::memset(st->ink_readback, 0, (size_t)st->ink_w * (size_t)st->ink_h * 4u);
        (void)sage_renderer_set_shader(sage_app_renderer(app), player3d_ink_blit_shader, st);
    }

    if (sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->mesh_box) != SAGE_OK ||
        sage_r3d_mesh_create_sphere(st->r3d, 0.5f, 16u, 24u, &st->mesh_sphere) != SAGE_OK ||
        sage_r3d_mesh_create_plane(st->r3d, 1.0f, 1.0f, &st->mesh_plane) != SAGE_OK ||
        sage_r3d_mesh_create_cylinder(st->r3d, 0.5f, 1.0f, 24u, &st->mesh_cylinder) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    build_materials(st);
    return SAGE_OK;
}

bool write_ppm(const char* path, const uint8_t* rgba, int32_t w, int32_t h) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    std::fprintf(f, "P6\n%d %d\n255\n", (int)w, (int)h);
    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            const uint8_t* px = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            uint8_t rgb[3] = { px[0], px[1], px[2] };
            std::fwrite(rgb, 1u, 3u, f);
        }
    }
    std::fclose(f);
    return true;
}

extern "C" void player3d_shutdown(SageApp* /*app*/, void* ud) {
    Player3D* st = static_cast<Player3D*>(ud);
    if (!st->screenshot.empty()) {
        const uint8_t* pixels = nullptr;
        int32_t pw = 0, ph = 0;
        if (st->shot_rgba && st->shot_w > 0 && st->shot_h > 0) {
            pixels = st->shot_rgba; pw = st->shot_w; ph = st->shot_h;
        } else if (st->ink_readback && st->ink_w > 0 && st->ink_h > 0) {
            pixels = st->ink_readback; pw = st->ink_w; ph = st->ink_h;
        }
        if (pixels && write_ppm(st->screenshot.c_str(), pixels, pw, ph)) {
            std::printf("sage_player3d: wrote screenshot %s\n", st->screenshot.c_str());
        } else if (!st->shot_rgba && !st->ink_readback) {
            std::fprintf(stderr, "sage_player3d: no offscreen frame available for screenshot\n");
        } else {
            std::fprintf(stderr, "sage_player3d: cannot write screenshot %s\n", st->screenshot.c_str());
        }
    }
    sage_free(nullptr, st->shot_rgba);
    st->shot_rgba = nullptr;
    if (st->r3d) {
        SageRender3DStats stats;
        sage_r3d_get_stats(st->r3d, &stats);
        if (st->verbose) {
            std::printf("sage_player3d: frames=%u draws=%u instances=%u tris=%u\n",
                        (unsigned)st->frames_rendered,
                        (unsigned)stats.draw_calls,
                        (unsigned)stats.instances_drawn,
                        (unsigned)stats.triangles_drawn);
        }
        sage_r3d_destroy(st->r3d);
        st->r3d = nullptr;
    }
    if (st->ink_gpu) {
        sage_gpu_device_destroy(st->ink_gpu);
        st->ink_gpu = nullptr;
    }
    sage_free(nullptr, st->ink_readback);
    st->ink_readback = nullptr;
}

} /* namespace */

int main(int argc, char** argv) {
    Player3D st;
    std::string pack_path;
    std::string value;
    int width = 960, height = 540;
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;

    for (int i = 1; i < argc; ++i) {
        value.clear();
        if (std::strcmp(argv[i], "--verbose") == 0 || std::strcmp(argv[i], "-v") == 0) {
            st.verbose = 1;
        } else if (std::strcmp(argv[i], "--headless") == 0) {
            st.headless = 1;
        } else if (std::strcmp(argv[i], "--autoplay") == 0) {
            st.autoplay = 1;
            sage_input_reset(&st.autoplay_input);
        } else if (std::strcmp(argv[i], "--no-vsync") == 0) {
            /* applied below */
        } else if (match_flag(argc, argv, &i, "--pack", &value)) {
            pack_path = value;
        } else if (match_flag(argc, argv, &i, "--scene", &value)) {
            st.scene = value;
        } else if (match_flag(argc, argv, &i, "--app-id", &value)) {
            st.app_id = value;
        } else if (match_flag(argc, argv, &i, "--screenshot", &value)) {
            st.screenshot = value;
        } else if (match_flag(argc, argv, &i, "--frames", &value)) {
            st.frames_limit = (uint32_t)std::strtoul(value.c_str(), nullptr, 10);
        } else if (match_flag(argc, argv, &i, "--width", &value)) {
            width = std::atoi(value.c_str());
        } else if (match_flag(argc, argv, &i, "--height", &value)) {
            height = std::atoi(value.c_str());
        } else if (match_flag(argc, argv, &i, "--backend", &value)) {
            if (value == "vulkan" || value == "vk") requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            else if (value == "gl" || value == "gles") requested_gpu = SAGE_GPU_BACKEND_GL;
            else if (value == "ink") requested_gpu = SAGE_GPU_BACKEND_INK;
            else if (value == "auto") requested_gpu = SAGE_GPU_BACKEND_AUTO;
            else {
                std::fprintf(stderr, "sage_player3d: --backend must be auto, vulkan, gl or ink\n");
                return 1;
            }
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else {
            std::fprintf(stderr, "sage_player3d: unknown option %s\n", argv[i]);
            print_usage();
            return 1;
        }
    }
    if (pack_path.empty() || st.scene.empty()) {
        print_usage();
        return 1;
    }
    if (!split_pack_path(pack_path, &st.pack_dir, &st.pack_name)) {
        std::fprintf(stderr, "sage_player3d: invalid --pack path\n");
        return 1;
    }
    if (st.frames_limit == 0u && st.headless) st.frames_limit = 3u;

    SageVfs* vfs = sage_vfs_stdio_create(st.pack_dir.c_str(), nullptr);
    if (!vfs) {
        std::fprintf(stderr, "sage_player3d: cannot open VFS root '%s'\n", st.pack_dir.c_str());
        return 1;
    }

    SageAppConfig app_cfg = sage_app_config_default();
    app_cfg.width = width;
    app_cfg.height = height;
    app_cfg.enable_physics = 0; /* The host core owns and binds Jolt. */
    app_cfg.ecs.max_entities = 512u;
    app_cfg.ecs.fixed_step_seconds = 1.0f / 60.0f;
    app_cfg.enable_audio = st.headless ? 0 : 1;
    app_cfg.show_stats = 0;
    app_cfg.enable_default_hotkeys = 1;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) app_cfg.vsync = SAGE_VSYNC_OFF;
    }

    SageApp* app = nullptr;
    if (st.headless) {
        SageHeadlessConfig hcfg;
        hcfg.width_px = 640;
        hcfg.height_px = 360;
        hcfg.step_ns = 16666667ull;
        SagePlatform* platform = sage_platform_headless_create(&hcfg, nullptr);
        if (!platform) {
            std::fprintf(stderr, "sage_player3d: headless platform creation failed\n");
            sage_vfs_destroy(vfs);
            return 1;
        }
        app_cfg.enable_gpu = 0;
        app_cfg.title = "SAGE 3D Player (headless)";
        app = sage_app_create(platform, &app_cfg, nullptr);
        if (!app) sage_platform_destroy(platform);
    } else {
        SageGpuBackend try_order[3];
        int try_count = 0;
        const int audio_off = 0;
        (void)audio_off;
        if (requested_gpu == SAGE_GPU_BACKEND_AUTO) {
            try_order[try_count++] = SAGE_GPU_BACKEND_VULKAN;
            try_order[try_count++] = SAGE_GPU_BACKEND_GL;
            try_order[try_count++] = SAGE_GPU_BACKEND_INK;
        } else {
            try_order[try_count++] = requested_gpu;
        }
        for (int t = 0; t < try_count && !app; ++t) {
            SageGpuBackend cand = try_order[t];
            char title_buf[160];
            SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
            std::snprintf(title_buf, sizeof(title_buf), "SAGE 3D Player — %s%s%s",
                          st.app_id.empty() ? "app" : st.app_id.c_str(),
                          sage_gpu_backend_name(cand) ? " · " : "",
                          sage_gpu_backend_name(cand) ? sage_gpu_backend_name(cand) : "");
            app_cfg.title = title_buf;
            sdl_cfg.title = title_buf;
            sdl_cfg.width = width;
            sdl_cfg.height = height;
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
            {
                SagePlatform* platform = sage_platform_sdl3_create(&sdl_cfg, nullptr);
                if (!platform) continue;
                app = sage_app_create(platform, &app_cfg, nullptr);
                if (!app) sage_platform_destroy(platform);
            }
        }
    }
    if (!app) {
        std::fprintf(stderr, "sage_player3d: failed to initialize graphics (%s)\n",
                     st.headless ? "headless" : "windowed");
        sage_vfs_destroy(vfs);
        return 1;
    }
    sage_app_set_vfs(app, vfs); /* app owns vfs from here on */

    SageHost3DConfig hcfg = sage_host3d_config_default();
    hcfg.pack_name = st.pack_name.c_str();
    hcfg.scene_vpath = st.scene.c_str();
    hcfg.app_id = st.app_id.empty() ? nullptr : st.app_id.c_str();
    hcfg.verbose = st.verbose;
    hcfg.fixed_step_seconds = 1.0 / 60.0;
    hcfg.max_entities = 512u;
    hcfg.audio = sage_app_audio(app);
    hcfg.profiler = sage_app_profiler(app);
    hcfg.jobs = sage_app_jobs(app);
    st.ui = sage_ui_create(nullptr);
    hcfg.ui = st.ui;

    st.host = sage_host3d_create(&hcfg, nullptr);
    if (!st.host) {
        std::fprintf(stderr, "sage_player3d: host creation failed\n");
        sage_ui_destroy(st.ui);
        sage_app_destroy(app);
        return 1;
    }
    {
        SageResult br = sage_host3d_boot(st.host, vfs, sage_app_world(app));
        if (br != SAGE_OK) {
            char err[256];
            err[0] = '\0';
            (void)sage_host3d_last_error(st.host, err, sizeof(err));
            std::fprintf(stderr, "sage_player3d: boot failed: %s\n", err[0] ? err : "unknown error");
            sage_host3d_destroy(st.host);
            sage_ui_destroy(st.ui);
            sage_app_destroy(app);
            return 1;
        }
    }
    if (st.verbose) {
        std::printf("sage_player3d: pack=%s scene=%s app-id=%s\n",
                    st.pack_name.c_str(), st.scene.c_str(), sage_host3d_app_id(st.host));
        if (sage_app_gpu(app)) {
            SageGpuInfo gi;
            sage_gpu_device_info(sage_app_gpu(app), &gi);
            std::printf("sage_player3d: gpu=%s (%s, %s)\n",
                        sage_gpu_backend_name(gi.backend), gi.device_name, gi.api_version);
        } else {
            std::printf("sage_player3d: gpu=ink (offscreen)\n");
        }
    }

    const SageResult result = sage_app_run(app, player3d_init, player3d_frame, player3d_shutdown, &st);
    if (st.verbose) {
        SageHost3DStats stats;
        sage_host3d_get_stats(st.host, &stats);
        std::printf("sage_player3d: entities=%u scripts=%u spawns=%u fixed_hooks=%u components=%u packages=%u audio_ok=%u ticks=%llu contacts=%llu\n",
                    (unsigned)stats.entities, (unsigned)stats.scripts, (unsigned)stats.spawns,
                    (unsigned)stats.fixed_hooks, (unsigned)stats.components,
                    (unsigned)stats.packages, (unsigned)stats.audio_ok,
                    (unsigned long long)stats.fixed_ticks,
                    (unsigned long long)stats.contacts_queued);
    }
    sage_host3d_destroy(st.host);
    sage_ui_destroy(st.ui);
    sage_app_destroy(app);
    if (result != SAGE_OK) {
        std::fprintf(stderr, "sage_player3d: run failed: %s\n", sage_ecs_result_string(result));
        return 1;
    }
    return st.failed_reported ? 1 : 0;
}
