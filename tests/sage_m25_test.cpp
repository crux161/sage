/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M25 Integration Test — Projected PBR Decals (clustered, inside the forward pass).
 *
 *   1. API / profile: version 5, every M21 preset is CLUSTERED, out-of-range tiers
 *      clamp, RGBA32F data textures are counted at 16 B/px, decal defaults.
 *   2. SAGEMTL1: SAGE_MAT_FLAG_DECAL survives serialize/deserialize and a
 *      `.mat.ini` `decal = true` round trip through sage_pack; apply_material maps
 *      the surface terms and rejects materials without the flag.
 *   3. Ink: decals are accepted and skipped (no GPU path), the frame still renders.
 *   4. Vulkan and (with SDL3) GL, rendered and read back:
 *        - plane decal colour, untouched outside the box, tier OFF == no decal;
 *        - curvature: decal on a sphere vs an analytic ray-sphere x box mask (IoU),
 *          for a hand-made decal and a sage_vfx impact decal;
 *        - layer mask (CHARACTER excluded by default), angle fade, priority order,
 *          textured alpha + UV orientation, normal page effect, cluster overflow
 *          keeps the highest priority, uploads only when the data changes;
 *        - 512 decals add no render pass.
 *   5. Vulkan GPU cost of 512 decals under each M21 profile (interleaved rounds,
 *      10th percentile of the GPU timestamp).
 */
#include "sage/sage_asset.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"
#include "sage/sage_vfx.h"
#ifdef SAGE_TEST_WITH_SDL3_GL
#include "sage/sage_platform_sdl3.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

/* Internal VRAM estimator (src/sage_gpu_internal.h) behind every backend's budget accounting. */
extern "C" uint64_t sage_gpu_estimate_texture_bytes(SageGpuFormat format, uint32_t w, uint32_t h, uint32_t mips);

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static const float kPi = 3.14159265358979f;

/* ===================================================================== 1 */
static void test_api_profile() {
    CHECK(SAGE_R3D_QUALITY_PROFILE_VERSION == 5u);
    for (uint32_t p = 0u; p < (uint32_t)SAGE_R3D_QUALITY_PRESET_COUNT; ++p) {
        SageR3dQualityProfile q;
        CHECK(sage_r3d_quality_preset((SageR3dQualityPreset)p, &q) == SAGE_OK);
        CHECK(q.decals == (uint32_t)SAGE_R3D_DECALS_CLUSTERED);
    }
    SageR3dQualityProfile q, out;
    sage_r3d_quality_preset(SAGE_R3D_QUALITY_DESKTOP, &q);
    q.decals = 7u;
    uint32_t adj = 0u;
    CHECK(sage_r3d_quality_validate(&q, &out, &adj) == SAGE_OK);
    CHECK(out.decals == (uint32_t)SAGE_R3D_DECALS_CLUSTERED);
    CHECK((adj & SAGE_R3D_QUALITY_ADJ_RANGE) != 0u);

    CHECK(sage_gpu_estimate_texture_bytes(SAGE_GPU_FORMAT_RGBA32_FLOAT, 1024u, 8u, 1u) == 1024u * 8u * 16u);

    SageR3dDecal d = sage_r3d_decal_default();
    CHECK(d.size[0] == 1.0f && d.size[1] == 1.0f && d.size[2] == 1.0f);
    CHECK(d.rotation_xyzw[3] == 1.0f && d.opacity == 1.0f && d.image == 0u);
    CHECK(d.channels == (uint32_t)SAGE_R3D_DECAL_ALL_CHANNELS);
    CHECK(d.layer_mask == (uint32_t)(SAGE_R3D_LAYER_WORLD | SAGE_R3D_LAYER_DYNAMIC));
    CHECK((d.layer_mask & SAGE_R3D_LAYER_CHARACTER) == 0u);
    CHECK(d.angle_fade_start_deg < d.angle_fade_end_deg);
}

/* ===================================================================== 2 */
static void test_material(const char* build_dir) {
    SageMaterialDesc m = sage_material_desc_default();
    m.shading_flags |= SAGE_MAT_FLAG_DECAL;
    m.base_color[0] = 0.8f; m.base_color[1] = 0.4f; m.base_color[2] = 0.2f;
    m.base_weight = 0.5f;
    m.opacity = 0.7f;
    m.roughness = 0.3f;
    m.metallic = 0.6f;
    m.normal_scale = 0.8f;
    uint8_t* blob = nullptr;
    size_t size = 0u;
    CHECK(sage_material_serialize(&m, 1u, nullptr, &blob, &size) == SAGE_OK);
    SageMaterialDesc* back = nullptr;
    uint32_t count = 0u;
    CHECK(blob && sage_material_deserialize(blob, size, nullptr, &back, &count) == SAGE_OK);
    CHECK(count == 1u && back);
    if (back && count == 1u) {
        CHECK((back->shading_flags & SAGE_MAT_FLAG_DECAL) != 0u);
        SageR3dDecal d = sage_r3d_decal_default();
        d.priority = 7;
        CHECK(sage_r3d_decal_apply_material(back, &d) == SAGE_OK);
        CHECK(std::fabs(d.tint[0] - 0.4f) < 1e-5f && std::fabs(d.tint[1] - 0.2f) < 1e-5f &&
              std::fabs(d.tint[2] - 0.1f) < 1e-5f);
        CHECK(std::fabs(d.opacity - 0.7f) < 1e-5f);
        CHECK(std::fabs(d.roughness - 0.3f) < 1e-5f && std::fabs(d.metallic - 0.6f) < 1e-5f);
        CHECK(std::fabs(d.normal_strength - 0.8f) < 1e-5f);
        CHECK(d.priority == 7 && d.size[0] == 1.0f);
    }
    SageMaterialDesc plain = sage_material_desc_default();
    SageR3dDecal d2 = sage_r3d_decal_default();
    CHECK(sage_r3d_decal_apply_material(&plain, &d2) == SAGE_ERR_ARGUMENT);
    sage_free(nullptr, blob);
    sage_free(nullptr, back);

    /* .mat.ini `decal = true` -> sage_pack -> SAGEMTL1 asset -> material library. */
    fs::path work = fs::path(build_dir) / "sage_m25_test_work";
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);
    fs::path ini = work / "decals.mat.ini";
    {
        std::ofstream f(ini);
        f << "[PaintedArrow]\nbase_color = 0.9, 0.85, 0.2\nroughness = 0.45\ndecal = true\n"
             "[Asphalt]\nbase_color = 0.2, 0.2, 0.2\nroughness = 0.9\n";
    }
    SagePackConfig pcfg = sage_pack_config_default();
    std::string cache = (work / "cache").string();
    pcfg.cache_dir = cache.c_str();
    SagePackContext* ctx = sage_pack_context_create(&pcfg);
    CHECK(ctx != nullptr);
    if (!ctx) return;
    CHECK(sage_pack_add_material(ctx, "materials/decals", ini.string().c_str()) == SAGE_OK);
    std::string pack = (work / "decals.sagepack").string();
    SagePackBuildStats bst = {};
    CHECK(sage_pack_build(ctx, pack.c_str(), nullptr, &bst) == SAGE_OK);
    sage_pack_context_destroy(ctx);

    SageVfs* vfs = sage_vfs_stdio_create(work.string().c_str(), nullptr);
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&acfg, nullptr);
    SageMaterialLibConfig lcfg = sage_material_lib_config_default();
    lcfg.preload_presets = 0;
    SageMaterialLib* lib = sage_material_lib_create(&lcfg, nullptr);
    CHECK(vfs && mgr && lib);
    if (vfs && mgr && lib && sage_asset_mount_pack(mgr, vfs, "decals.sagepack") == SAGE_OK) {
        SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
        CHECK(sage_asset_load(mgr, "materials/decals", SAGE_ASSET_MATERIAL, &h) == SAGE_OK);
        CHECK(sage_asset_load_materials_into_lib(mgr, h, lib, nullptr) == SAGE_OK);
        SageMaterialHandle ha = sage_material_lib_find(lib, "PaintedArrow");
        SageMaterialHandle hb = sage_material_lib_find(lib, "Asphalt");
        CHECK(ha != SAGE_MATERIAL_INVALID_HANDLE && hb != SAGE_MATERIAL_INVALID_HANDLE);
        const SageMaterialDesc* ma = sage_material_lib_get(lib, ha);
        const SageMaterialDesc* mb = sage_material_lib_get(lib, hb);
        CHECK(ma && (ma->shading_flags & SAGE_MAT_FLAG_DECAL) != 0u);
        CHECK(mb && (mb->shading_flags & SAGE_MAT_FLAG_DECAL) == 0u);
        SageR3dDecal d = sage_r3d_decal_default();
        if (ma) CHECK(sage_r3d_decal_apply_material(ma, &d) == SAGE_OK && std::fabs(d.roughness - 0.45f) < 1e-4f);
    } else {
        CHECK(!"failed to mount decals.sagepack");
    }
    if (lib) sage_material_lib_destroy(lib);
    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);
}

/* ===================================================================== 3 */
static void test_ink() {
    SageGpuDeviceConfig ig = sage_gpu_device_config_default();
    ig.preferred_backend = SAGE_GPU_BACKEND_INK;
    ig.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    ig.surface_width = 64;
    ig.surface_height = 48;
    SageGpuDevice* ink = sage_gpu_device_create(&ig);
    CHECK(ink != nullptr);
    if (!ink) return;
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = 64;
    rcfg.height = 48;
    rcfg.use_swapchain = 0;
    SageRender3DShaders sh;
    std::memset(&sh, 0, sizeof(sh));
    SageRender3D* r3d = sage_r3d_create(ink, &rcfg, &sh, nullptr);
    CHECK(r3d != nullptr);
    if (r3d) {
        SageCamera3D cam = sage_r3d_camera_default();
        SageSunLight3D sun = sage_r3d_sun_default();
        SagePostConfig3D post = sage_r3d_post_default();
        sage_r3d_begin_scene(r3d, &cam, &sun, &post);
        SageR3dDecal d = sage_r3d_decal_default();
        CHECK(sage_r3d_submit_decal(r3d, &d) == SAGE_OK);
        d.size[1] = -1.0f;
        CHECK(sage_r3d_submit_decal(r3d, &d) == SAGE_ERR_ARGUMENT);
        CHECK(sage_r3d_render(r3d) == SAGE_OK);
        SageRender3DStats st;
        sage_r3d_get_stats(r3d, &st);
        CHECK(st.decals_submitted == 1u && st.decals_visible == 0u);
        sage_r3d_destroy(r3d);
    }
    sage_gpu_device_destroy(ink);
}

/* ===================================================================== 4 */
struct Assets {
    SageRender3DShaders shaders;
};

static bool load_assets(SageAssetManager* mgr, Assets* out) {
    std::memset(out, 0, sizeof(*out));
    struct Map { const char* name; SageShaderAssetView* dst; } maps[] = {
        { "shaders/r3d_shadow.vert",       &out->shaders.shadow_vs },
        { "shaders/r3d_shadow.frag",       &out->shaders.shadow_fs },
        { "shaders/r3d_depth.vert",        &out->shaders.depth_vs },
        { "shaders/r3d_pbr.vert",          &out->shaders.pbr_vs },
        { "shaders/r3d_pbr.frag",          &out->shaders.pbr_fs },
        { "shaders/r3d_pbr_cutout.frag",   &out->shaders.pbr_cutout_fs },
        { "shaders/r3d_pbr_trans.frag",    &out->shaders.pbr_trans_fs },
        { "shaders/r3d_pbr_sss_diff.frag", &out->shaders.pbr_sss_diff_fs },
        { "shaders/r3d_pbr_sss_spec.frag", &out->shaders.pbr_sss_spec_fs },
        { "shaders/r3d_ssss.frag",         &out->shaders.ssss_fs },
        { "shaders/r3d_taa.frag",          &out->shaders.taa_fs },
        { "shaders/r3d_velocity.vert",     &out->shaders.velocity_vs },
        { "shaders/r3d_velocity.frag",     &out->shaders.velocity_fs },
        { "shaders/r3d_dof.frag",          &out->shaders.dof_fs },
        { "shaders/r3d_mblur.frag",        &out->shaders.mblur_fs },
        { "shaders/r3d_blur.vert",         &out->shaders.blur_vs },
        { "shaders/r3d_blur.frag",         &out->shaders.blur_fs },
        { "shaders/r3d_debug.vert",        &out->shaders.debug_vs },
        { "shaders/r3d_debug.frag",        &out->shaders.debug_fs },
        { "shaders/r3d_post.vert",         &out->shaders.post_vs },
        { "shaders/r3d_post.frag",         &out->shaders.post_fs },
        { "shaders/sky_vol.vert",          &out->shaders.sky_vol_vs },
        { "shaders/sky_vol.frag",          &out->shaders.sky_vol_fs },
        { "shaders/sky_comp.vert",         &out->shaders.sky_comp_vs },
        { "shaders/sky_comp.frag",         &out->shaders.sky_comp_fs },
    };
    for (size_t i = 0u; i < sizeof(maps) / sizeof(maps[0]); ++i) {
        SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
        if (sage_asset_load(mgr, maps[i].name, SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(mgr, h, maps[i].dst) != SAGE_OK) {
            std::fprintf(stderr, "Missing shader %s\n", maps[i].name);
            return false;
        }
    }
    return true;
}

typedef std::vector<float> Img;

struct Ctx {
    const char* label = "";
    SageRender3D* r3d = nullptr;
    int W = 0, H = 0;
    SageMesh3D plane = 0, box = 0, sphere = 0;
    SageCamera3D cam;
    SageR3dQualityProfile prof;
};

static SageR3dQualityProfile visual_profile() {
    SageR3dQualityProfile q;
    CHECK(sage_r3d_quality_preset(SAGE_R3D_QUALITY_AUTHORING, &q) == SAGE_OK);
    q.temporal_aa = SAGE_R3D_TAA_OFF;
    q.upscaler = SAGE_R3D_UPSCALE_BILINEAR;
    q.motion_blur = 0u;
    q.depth_of_field = 0u;
    q.dynamic_resolution = 0u;
    q.render_scale = 1.0f;
    q.bloom = 0u;
    q.shadow_far_size = 1024u;
    q.shadow_near_size = 512u;
    q.decals = SAGE_R3D_DECALS_CLUSTERED;
    return q;
}

static void set_camera(Ctx& c, float px, float py, float pz, float tx, float ty, float tz, float fov) {
    c.cam = sage_r3d_camera_default();
    c.cam.position[0] = px; c.cam.position[1] = py; c.cam.position[2] = pz;
    c.cam.target[0] = tx; c.cam.target[1] = ty; c.cam.target[2] = tz;
    c.cam.fov_y_degrees = fov;
}

static void render(Ctx& c, const std::function<void()>& submit, Img* out) {
    CHECK(sage_r3d_set_quality_profile(c.r3d, &c.prof) == SAGE_OK);
    SageSunLight3D sun = sage_r3d_sun_default();
    float sd[3] = { 0.3f, -0.8f, -0.5f };
    float l = std::sqrt(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
    for (int k = 0; k < 3; ++k) sun.direction[k] = sd[k] / l;
    sun.color[0] = sun.color[1] = sun.color[2] = 1.0f;
    sun.intensity = 1.2f;
    sun.cast_shadows = 0;
    SagePostConfig3D post = sage_r3d_post_default();
    post.exposure = 1.0f;
    sage_r3d_begin_scene(c.r3d, &c.cam, &sun, &post);
    float sky[3] = { 0.45f, 0.45f, 0.45f };
    sage_r3d_set_sky_colors(c.r3d, sky, sky, sky);
    submit();
    CHECK(sage_r3d_render(c.r3d) == SAGE_OK);
    if (out) {
        std::vector<uint8_t> px((size_t)c.W * (size_t)c.H * 4u);
        CHECK(sage_r3d_readback_rgba8(c.r3d, px.data(), c.W * 4) == SAGE_OK);
        out->resize(px.size());
        for (size_t i = 0; i < px.size(); ++i) (*out)[i] = (float)px[i] / 255.0f;
    }
}

static SageR3dDecal solid_decal(float x, float y, float z, float sx, float sy, float sz,
                                float r, float g, float b) {
    SageR3dDecal d = sage_r3d_decal_default();
    d.position[0] = x; d.position[1] = y; d.position[2] = z;
    d.size[0] = sx; d.size[1] = sy; d.size[2] = sz;
    d.tint[0] = r; d.tint[1] = g; d.tint[2] = b;
    d.edge_fade = 0.0f;
    return d;
}

static void submit_mesh(Ctx& c, SageMesh3D mesh, float x, float y, float z, float r, float g, float b) {
    SageMaterial3D m = sage_r3d_material_default();
    m.base_color[0] = r; m.base_color[1] = g; m.base_color[2] = b;
    m.roughness = 0.7f;
    SageTransform tf;
    sage_transform_identity(&tf);
    tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
    CHECK(sage_r3d_submit_mesh(c.r3d, mesh, &tf, &m, 0) == SAGE_OK);
}

static void cam_basis(const Ctx& c, float f[3], float r[3], float u[3]) {
    for (int k = 0; k < 3; ++k) f[k] = c.cam.target[k] - c.cam.position[k];
    float l = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    for (int k = 0; k < 3; ++k) f[k] /= l;
    const float up[3] = { 0.0f, 1.0f, 0.0f };
    r[0] = f[1] * up[2] - f[2] * up[1];
    r[1] = f[2] * up[0] - f[0] * up[2];
    r[2] = f[0] * up[1] - f[1] * up[0];
    l = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    for (int k = 0; k < 3; ++k) r[k] /= l;
    u[0] = r[1] * f[2] - r[2] * f[1];
    u[1] = r[2] * f[0] - r[0] * f[2];
    u[2] = r[0] * f[1] - r[1] * f[0];
}

static void project(const Ctx& c, float x, float y, float z, int* px, int* py) {
    float f[3], r[3], u[3];
    cam_basis(c, f, r, u);
    float d[3] = { x - c.cam.position[0], y - c.cam.position[1], z - c.cam.position[2] };
    float cz = d[0] * f[0] + d[1] * f[1] + d[2] * f[2];
    float cx = d[0] * r[0] + d[1] * r[1] + d[2] * r[2];
    float cy = d[0] * u[0] + d[1] * u[1] + d[2] * u[2];
    float th = std::tan(c.cam.fov_y_degrees * kPi / 360.0f);
    float aspect = (float)c.W / (float)c.H;
    float nx = cx / (cz * th * aspect), ny = cy / (cz * th);
    *px = (int)std::floor((nx * 0.5f + 0.5f) * (float)c.W);
    *py = (int)std::floor((0.5f - ny * 0.5f) * (float)c.H);
}

static void pixel_ray(const Ctx& c, int x, int y, float dir[3]) {
    float f[3], r[3], u[3];
    cam_basis(c, f, r, u);
    float th = std::tan(c.cam.fov_y_degrees * kPi / 360.0f);
    float aspect = (float)c.W / (float)c.H;
    float nx = ((float)x + 0.5f) / (float)c.W * 2.0f - 1.0f;
    float ny = 1.0f - ((float)y + 0.5f) / (float)c.H * 2.0f;
    for (int k = 0; k < 3; ++k) dir[k] = f[k] + r[k] * nx * th * aspect + u[k] * ny * th;
    float l = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    for (int k = 0; k < 3; ++k) dir[k] /= l;
}

/* Hit point on the sphere (centre 0, radius R) or false. */
static bool ray_sphere(const Ctx& c, int x, int y, float R, float hit[3]) {
    float d[3];
    pixel_ray(c, x, y, d);
    const float* o = c.cam.position;
    float b = o[0] * d[0] + o[1] * d[1] + o[2] * d[2];
    float cc = o[0] * o[0] + o[1] * o[1] + o[2] * o[2] - R * R;
    float disc = b * b - cc;
    if (disc < 0.0f) return false;
    float t = -b - std::sqrt(disc);
    if (t <= 0.0f) return false;
    for (int k = 0; k < 3; ++k) hit[k] = o[k] + d[k] * t;
    return true;
}

/* World point -> decal unit-box local coordinates (inverse rotation, / size). */
static void decal_local(const SageR3dDecal& d, const float p[3], float lp[3]) {
    float v[3] = { p[0] - d.position[0], p[1] - d.position[1], p[2] - d.position[2] };
    float qx = -d.rotation_xyzw[0], qy = -d.rotation_xyzw[1], qz = -d.rotation_xyzw[2], qw = d.rotation_xyzw[3];
    float t[3] = { 2.0f * (qy * v[2] - qz * v[1]), 2.0f * (qz * v[0] - qx * v[2]), 2.0f * (qx * v[1] - qy * v[0]) };
    float o[3] = { v[0] + qw * t[0] + (qy * t[2] - qz * t[1]),
                   v[1] + qw * t[1] + (qz * t[0] - qx * t[2]),
                   v[2] + qw * t[2] + (qx * t[1] - qy * t[0]) };
    for (int k = 0; k < 3; ++k) lp[k] = o[k] / d.size[k];
}

/* The shader's coverage weight for an untextured decal on a sphere point (normal = p / |p|). */
static float decal_weight(const SageR3dDecal& d, const float p[3]) {
    float lp[3];
    decal_local(d, p, lp);
    if (std::fabs(lp[0]) > 0.5f || std::fabs(lp[1]) > 0.5f || std::fabs(lp[2]) > 0.5f) return 0.0f;
    float n[3] = { p[0], p[1], p[2] };
    float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    /* Decal +Y axis */
    float qx = d.rotation_xyzw[0], qy = d.rotation_xyzw[1], qz = d.rotation_xyzw[2], qw = d.rotation_xyzw[3];
    float ay[3] = { 2.0f * (qx * qy - qw * qz), 1.0f - 2.0f * (qx * qx + qz * qz), 2.0f * (qy * qz + qw * qx) };
    float cosang = (n[0] * ay[0] + n[1] * ay[1] + n[2] * ay[2]) / l;
    float cs = std::cos(d.angle_fade_start_deg * kPi / 180.0f), ce = std::cos(d.angle_fade_end_deg * kPi / 180.0f);
    float fade = std::min(1.0f, std::max(0.0f, (cosang - ce) / std::max(cs - ce, 1e-4f)));
    if (d.edge_fade > 1e-4f) fade *= std::min(1.0f, std::max(0.0f, (0.5f - std::fabs(lp[1])) / (0.5f * d.edge_fade)));
    return fade * d.opacity;
}

static double region_mae(const Ctx& c, const Img& a, const Img& b, int x0, int y0, int x1, int y1) {
    double s = 0.0;
    int n = 0;
    for (int y = std::max(0, y0); y < std::min(c.H, y1); ++y) {
        for (int x = std::max(0, x0); x < std::min(c.W, x1); ++x) {
            for (int k = 0; k < 3; ++k) {
                size_t i = ((size_t)y * (size_t)c.W + (size_t)x) * 4u + (size_t)k;
                s += std::fabs((double)a[i] - (double)b[i]);
                n++;
            }
        }
    }
    return n ? s / n : 0.0;
}

/* Mean RGB of a 5x5 block around the projection of a world point. */
static void sample_at(const Ctx& c, const Img& img, float x, float y, float z, float out[3]) {
    int px, py;
    project(c, x, y, z, &px, &py);
    out[0] = out[1] = out[2] = 0.0f;
    int n = 0;
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            int sx = std::min(c.W - 1, std::max(0, px + dx)), sy = std::min(c.H - 1, std::max(0, py + dy));
            size_t i = ((size_t)sy * (size_t)c.W + (size_t)sx) * 4u;
            for (int k = 0; k < 3; ++k) out[k] += img[i + (size_t)k];
            n++;
        }
    }
    for (int k = 0; k < 3; ++k) out[k] /= (float)n;
}

static float diff_at(const Ctx& c, const Img& a, const Img& b, float x, float y, float z) {
    float pa[3], pb[3];
    sample_at(c, a, x, y, z, pa);
    sample_at(c, b, x, y, z, pb);
    return std::fabs(pa[0] - pb[0]) + std::fabs(pa[1] - pb[1]) + std::fabs(pa[2] - pb[2]);
}

static double iou(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, double* precision) {
    size_t inter = 0, uni = 0, na = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        inter += (a[i] && b[i]) ? 1u : 0u;
        uni += (a[i] || b[i]) ? 1u : 0u;
        na += a[i] ? 1u : 0u;
    }
    if (precision) *precision = na ? (double)inter / (double)na : 0.0;
    return uni ? (double)inter / (double)uni : 0.0;
}

static void test_plane(Ctx& c) {
    set_camera(c, 0.0f, 4.0f, 4.0f, 0.0f, 0.0f, 0.0f, 50.0f);
    Img none, with, off;
    auto floor = [&]() { submit_mesh(c, c.plane, 0, 0, 0, 0.6f, 0.6f, 0.6f); };
    SageR3dDecal d = solid_decal(0, 0, 0, 2.0f, 1.0f, 2.0f, 0.9f, 0.08f, 0.08f);
    render(c, floor, &none);
    render(c, [&]() { floor(); CHECK(sage_r3d_submit_decal(c.r3d, &d) == SAGE_OK); }, &with);
    SageRender3DStats st;
    sage_r3d_get_stats(c.r3d, &st);
    CHECK(st.decals_submitted == 1u && st.decals_visible == 1u && st.decal_cluster_entries > 0u);
    float centre[3], outside[3];
    sample_at(c, with, 0, 0, 0, centre);
    sample_at(c, with, 2.0f, 0, 0, outside);
    std::printf("[m25:%s] plane centre rgb %.3f %.3f %.3f, outside diff %.4f\n", c.label, centre[0], centre[1],
                centre[2], diff_at(c, with, none, 2.0f, 0, 0));
    CHECK(centre[0] > centre[1] + 0.2f && centre[0] > centre[2] + 0.2f);
    CHECK(diff_at(c, with, none, 2.0f, 0, 0) < 0.01f);
    CHECK(diff_at(c, with, none, 0, 0, -1.6f) < 0.01f);

    SageR3dQualityProfile keep = c.prof;
    c.prof.decals = SAGE_R3D_DECALS_OFF;
    render(c, [&]() { floor(); (void)sage_r3d_submit_decal(c.r3d, &d); }, &off);
    sage_r3d_get_stats(c.r3d, &st);
    CHECK(st.decals_visible == 0u);
    c.prof = keep;
    double mae_off = region_mae(c, off, none, 0, 0, c.W, c.H);
    std::printf("[m25:%s] tier OFF vs no decal MAE %.5f\n", c.label, mae_off);
    CHECK(mae_off < 0.001);

    /* Upload only when the decal data changes. */
    render(c, [&]() { floor(); (void)sage_r3d_submit_decal(c.r3d, &d); }, nullptr);
    render(c, [&]() { floor(); (void)sage_r3d_submit_decal(c.r3d, &d); }, nullptr);
    sage_r3d_get_stats(c.r3d, &st);
    CHECK(st.decal_upload_bytes == 0u);
    SageR3dDecal moved = d;
    moved.position[0] = 0.25f;
    render(c, [&]() { floor(); (void)sage_r3d_submit_decal(c.r3d, &moved); }, nullptr);
    sage_r3d_get_stats(c.r3d, &st);
    CHECK(st.decal_upload_bytes > 0u);
}

static void test_curvature(Ctx& c) {
    set_camera(c, 0.0f, 2.6f, 2.8f, 0.0f, 0.0f, 0.0f, 45.0f);
    auto sphere = [&]() { submit_mesh(c, c.sphere, 0, 0, 0, 0.15f, 0.75f, 0.2f); };
    Img base, hard;
    render(c, sphere, &base);

    /* Hand-made decal through the whole sphere with hard fades: the covered region is the
     * upper hemisphere inside |x|,|z| < 0.6. */
    SageR3dDecal d = solid_decal(0, 0, 0, 1.2f, 2.4f, 1.2f, 0.95f, 0.05f, 0.05f);
    d.angle_fade_start_deg = 89.0f;
    d.angle_fade_end_deg = 89.9f;
    render(c, [&]() { sphere(); CHECK(sage_r3d_submit_decal(c.r3d, &d) == SAGE_OK); }, &hard);
    std::vector<uint8_t> got((size_t)c.W * c.H), want((size_t)c.W * c.H);
    for (int y = 0; y < c.H; ++y) {
        for (int x = 0; x < c.W; ++x) {
            size_t i = ((size_t)y * c.W + x) * 4u;
            got[(size_t)y * c.W + x] = (hard[i] - base[i]) > 0.15f ? 1u : 0u;
            float p[3];
            want[(size_t)y * c.W + x] = (ray_sphere(c, x, y, 1.0f, p) && decal_weight(d, p) > 0.5f) ? 1u : 0u;
        }
    }
    double prec = 0.0;
    double j = iou(got, want, &prec);
    std::printf("[m25:%s] sphere decal IoU %.3f vs analytic box x sphere (precision %.3f)\n", c.label, j, prec);
    CHECK(j > 0.9);

    /* sage_vfx impact decal on the sphere's crown, submitted by sage_vfx_submit_render3d. */
    SageWaterConfig wcfg = sage_water_config_default();
    wcfg.enabled = 0;
    SageVfxWorld* vfx = sage_vfx_create(&wcfg, nullptr);
    CHECK(vfx != nullptr);
    if (!vfx) return;
    const float pos[3] = { 0.0f, 1.0f, 0.0f };
    const float col[4] = { 0.95f, 0.05f, 0.05f, 1.0f };
    sage_vfx_add_decal(vfx, SAGE_DECAL_IMPACT, pos, 0.5f, 1.3f, 1.3f, col, 100.0f);
    SageR3dDecal vd;
    bool found = false;
    for (uint32_t i = 0u; i < 4096u && !found; ++i) {
        found = sage_vfx_decal_to_r3d(vfx, c.r3d, i, &vd) != 0;
    }
    CHECK(found);
    if (found) {
        Img soft, full;
        render(c, [&]() { sphere(); sage_vfx_submit_render3d(vfx, nullptr, c.r3d, c.box); }, &soft);
        SageRender3DStats st;
        sage_r3d_get_stats(c.r3d, &st);
        CHECK(st.decals_submitted == 1u && st.decals_visible == 1u);
        SageR3dDecal hd = vd;
        hd.angle_fade_start_deg = 89.0f;
        hd.angle_fade_end_deg = 89.9f;
        hd.edge_fade = 0.0f;
        hd.opacity = 1.0f;
        render(c, [&]() { sphere(); (void)sage_r3d_submit_decal(c.r3d, &hd); }, &full);
        std::vector<uint8_t> got_h(got.size()), want_h(got.size()), got_s(got.size()), want_s(got.size());
        for (int y = 0; y < c.H; ++y) {
            for (int x = 0; x < c.W; ++x) {
                size_t k = (size_t)y * c.W + x, i = k * 4u;
                float dfull = full[i] - base[i];
                got_h[k] = dfull > 0.15f ? 1u : 0u;
                got_s[k] = (dfull > 0.15f && (soft[i] - base[i]) / dfull > 0.5f) ? 1u : 0u;
                float p[3];
                bool hit = ray_sphere(c, x, y, 1.0f, p);
                want_h[k] = (hit && decal_weight(hd, p) > 0.5f) ? 1u : 0u;
                want_s[k] = (hit && decal_weight(vd, p) > 0.5f) ? 1u : 0u;
            }
        }
        double ph = 0.0, ps = 0.0;
        double jh = iou(got_h, want_h, &ph);
        double js = iou(got_s, want_s, &ps);
        std::printf("[m25:%s] sage_vfx impact decal on sphere: IoU %.3f (hard fades), %.3f (its own fades, w>0.5)\n",
                    c.label, jh, js);
        CHECK(jh > 0.9);
        CHECK(js > 0.8);
    }
    sage_vfx_destroy(vfx);
}

static void test_layers_fade_priority(Ctx& c) {
    set_camera(c, 0.0f, 4.0f, 4.0f, 0.0f, 0.0f, 0.0f, 50.0f);
    auto scene = [&](uint32_t box_layers) {
        submit_mesh(c, c.plane, 0, 0, 0, 0.6f, 0.6f, 0.6f);
        sage_r3d_set_submit_layers(c.r3d, box_layers);
        submit_mesh(c, c.box, 0, 0.5f, 0, 0.6f, 0.6f, 0.6f);
        sage_r3d_set_submit_layers(c.r3d, SAGE_R3D_LAYER_WORLD);
    };
    Img base, def, all;
    SageR3dDecal d = solid_decal(0, 0.5f, 0, 3.0f, 3.0f, 3.0f, 0.9f, 0.08f, 0.08f);
    render(c, [&]() { scene(SAGE_R3D_LAYER_CHARACTER); }, &base);
    render(c, [&]() { scene(SAGE_R3D_LAYER_CHARACTER); (void)sage_r3d_submit_decal(c.r3d, &d); }, &def);
    SageR3dDecal da = d;
    da.layer_mask = SAGE_R3D_LAYER_ALL;
    render(c, [&]() { scene(SAGE_R3D_LAYER_CHARACTER); (void)sage_r3d_submit_decal(c.r3d, &da); }, &all);
    float top_def = diff_at(c, def, base, 0, 1.0f, 0), top_all = diff_at(c, all, base, 0, 1.0f, 0);
    float floor_def = diff_at(c, def, base, 1.2f, 0, 0.9f);
    std::printf("[m25:%s] layers: character top diff %.3f (default mask), %.3f (ALL); floor %.3f\n", c.label,
                top_def, top_all, floor_def);
    CHECK(top_def < 0.01f);
    CHECK(top_all > 0.3f);
    CHECK(floor_def > 0.3f);

    /* Angle fade: with the box on WORLD the top receives, the vertical front face does not. */
    Img wbase, wdec;
    render(c, [&]() { scene(SAGE_R3D_LAYER_WORLD); }, &wbase);
    render(c, [&]() { scene(SAGE_R3D_LAYER_WORLD); (void)sage_r3d_submit_decal(c.r3d, &d); }, &wdec);
    float top = diff_at(c, wdec, wbase, 0, 1.0f, 0), front = diff_at(c, wdec, wbase, 0, 0.5f, 0.5f);
    std::printf("[m25:%s] angle fade: top diff %.3f, vertical face diff %.3f\n", c.label, top, front);
    CHECK(top > 0.3f);
    CHECK(front < 0.01f);
    SageR3dDecal wide = d;
    wide.angle_fade_start_deg = 95.0f;
    wide.angle_fade_end_deg = 100.0f;
    Img wdec2;
    render(c, [&]() { scene(SAGE_R3D_LAYER_WORLD); (void)sage_r3d_submit_decal(c.r3d, &wide); }, &wdec2);
    CHECK(diff_at(c, wdec2, wbase, 0, 0.5f, 0.5f) > 0.3f);

    /* Priority: the higher priority lands on top regardless of submission order. */
    Img pr;
    for (int order = 0; order < 2; ++order) {
        SageR3dDecal red = solid_decal(0, 0, 0, 2.0f, 1.0f, 2.0f, 0.9f, 0.05f, 0.05f);
        SageR3dDecal blue = solid_decal(0, 0, 0, 2.0f, 1.0f, 2.0f, 0.05f, 0.05f, 0.9f);
        red.priority = order == 0 ? 1 : 0;
        blue.priority = order == 0 ? 0 : 1;
        render(c, [&]() {
            submit_mesh(c, c.plane, 0, 0, 0, 0.6f, 0.6f, 0.6f);
            (void)sage_r3d_submit_decal(c.r3d, &red);
            (void)sage_r3d_submit_decal(c.r3d, &blue);
        }, &pr);
        float px[3];
        sample_at(c, pr, 0, 0, 0, px);
        if (order == 0) CHECK(px[0] > px[2] + 0.2f);
        else CHECK(px[2] > px[0] + 0.2f);
    }

    /* Overflow: 40 stacked decals keep the 32 highest priorities; the top one (green,
     * submitted first) wins. */
    Img ov;
    render(c, [&]() {
        submit_mesh(c, c.plane, 0, 0, 0, 0.6f, 0.6f, 0.6f);
        for (int i = 0; i < 40; ++i) {
            SageR3dDecal s = i == 0 ? solid_decal(0, 0, 0, 2.0f, 1.0f, 2.0f, 0.05f, 0.9f, 0.05f)
                                    : solid_decal(0, 0, 0, 2.0f, 1.0f, 2.0f, 0.9f, 0.05f, 0.05f);
            s.priority = i == 0 ? 100 : i;
            (void)sage_r3d_submit_decal(c.r3d, &s);
        }
    }, &ov);
    SageRender3DStats st;
    sage_r3d_get_stats(c.r3d, &st);
    float g[3];
    sample_at(c, ov, 0, 0, 0, g);
    std::printf("[m25:%s] overflow: max/cluster %u, clusters overflowed %u\n", c.label, st.decal_max_per_cluster,
                st.decal_clusters_overflowed);
    CHECK(st.decal_max_per_cluster == SAGE_R3D_DECALS_PER_CLUSTER);
    CHECK(st.decal_clusters_overflowed > 0u);
    CHECK(g[1] > g[0] + 0.2f);
}

static void test_textured(Ctx& c) {
    set_camera(c, 0.0f, 4.0f, 4.0f, 0.0f, 0.0f, 0.0f, 50.0f);
    sage_r3d_decal_images_clear(c.r3d);
    const uint32_t N = 64u;
    std::vector<uint8_t> alb(N * N * 4u), nrm(N * N * 4u);
    for (uint32_t y = 0; y < N; ++y) {
        for (uint32_t x = 0; x < N; ++x) {
            uint8_t* a = &alb[(y * N + x) * 4u];
            a[0] = a[1] = a[2] = 255u;
            a[3] = x < N / 2u ? 0u : 255u; /* left half transparent */
            uint8_t* n = &nrm[(y * N + x) * 4u];
            n[0] = 230u; n[1] = 128u; n[2] = 200u; n[3] = 255u; /* strongly tilted toward +X */
        }
    }
    SageR3dDecalImage half = 0u, tilt = 0u, bad = 0u;
    CHECK(sage_r3d_decal_image_create_rgba8(c.r3d, N, N, alb.data(), nullptr, nullptr, &half) == SAGE_OK);
    for (auto& v : alb) v = 255u;
    CHECK(sage_r3d_decal_image_create_rgba8(c.r3d, N, N, alb.data(), nrm.data(), nullptr, &tilt) == SAGE_OK);
    CHECK(half != 0u && tilt != 0u && half != tilt);
    CHECK(sage_r3d_decal_image_create_rgba8(c.r3d, 4096u, 8u, alb.data(), nullptr, nullptr, &bad) != SAGE_OK);

    auto floor = [&]() { submit_mesh(c, c.plane, 0, 0, 0, 0.6f, 0.6f, 0.6f); };
    Img base, img;
    render(c, floor, &base);
    SageR3dDecal d = solid_decal(0, 0, 0, 2.0f, 1.0f, 2.0f, 0.9f, 0.08f, 0.08f);
    d.image = half;
    render(c, [&]() { floor(); (void)sage_r3d_submit_decal(c.r3d, &d); }, &img);
    float left = diff_at(c, img, base, -0.5f, 0, 0), right = diff_at(c, img, base, 0.5f, 0, 0);
    std::printf("[m25:%s] textured alpha: local -x diff %.3f, +x diff %.3f\n", c.label, left, right);
    CHECK(left < 0.01f);
    CHECK(right > 0.3f);

    /* Normal page only: shading changes inside the box, albedo does not. */
    SageR3dDecal n = solid_decal(0, 0, 0, 2.0f, 1.0f, 2.0f, 1.0f, 1.0f, 1.0f);
    n.image = tilt;
    n.channels = SAGE_R3D_DECAL_NORMAL;
    n.normal_strength = 1.0f;
    render(c, [&]() { floor(); (void)sage_r3d_submit_decal(c.r3d, &n); }, &img);
    int x0, y0, x1, y1;
    project(c, -0.6f, 0, 0.6f, &x0, &y1);
    project(c, 0.6f, 0, -0.6f, &x1, &y0);
    double in_mae = region_mae(c, img, base, x0, y0, x1, y1);
    float out_d = diff_at(c, img, base, 2.0f, 0, 0);
    std::printf("[m25:%s] normal page: MAE inside %.4f, outside diff %.4f\n", c.label, in_mae, out_d);
    CHECK(in_mae > 0.02);
    CHECK(out_d < 0.01f);
    n.normal_strength = 0.0f;
    Img flat;
    render(c, [&]() { floor(); (void)sage_r3d_submit_decal(c.r3d, &n); }, &flat);
    CHECK(region_mae(c, flat, base, x0, y0, x1, y1) < 0.002);
}

/* Scatters `n` textured decals over the 24 m floor. */
static void scatter_decals(std::vector<SageR3dDecal>& out, uint32_t n, SageR3dDecalImage img) {
    uint32_t s = 12345u;
    auto rnd = [&]() { s = s * 1664525u + 1013904223u; return (float)(s >> 8) / 16777216.0f; };
    out.clear();
    for (uint32_t i = 0u; i < n; ++i) {
        SageR3dDecal d = sage_r3d_decal_default();
        d.position[0] = (rnd() - 0.5f) * 20.0f;
        d.position[2] = (rnd() - 0.5f) * 20.0f;
        float yaw = rnd() * 6.2831853f;
        d.rotation_xyzw[1] = std::sin(0.5f * yaw);
        d.rotation_xyzw[3] = std::cos(0.5f * yaw);
        float sz = 0.5f + rnd();
        d.size[0] = sz; d.size[1] = 0.5f; d.size[2] = sz;
        d.image = img;
        d.tint[0] = 0.4f + 0.6f * rnd(); d.tint[1] = 0.4f + 0.6f * rnd(); d.tint[2] = 0.4f + 0.6f * rnd();
        d.priority = (int32_t)(i % 4u);
        out.push_back(d);
    }
}

static void cost_scene(Ctx& c, const std::vector<SageR3dDecal>& decals) {
    submit_mesh(c, c.plane, 0, 0, 0, 0.55f, 0.55f, 0.55f);
    for (int i = 0; i < 36; ++i) {
        submit_mesh(c, c.box, (float)(i % 6) * 3.0f - 7.5f, 0.5f, (float)(i / 6) * 3.0f - 7.5f, 0.7f, 0.5f, 0.4f);
    }
    for (const SageR3dDecal& d : decals) (void)sage_r3d_submit_decal(c.r3d, &d);
}

static void test_512(Ctx& c) {
    set_camera(c, 0.0f, 9.0f, 14.0f, 0.0f, 0.0f, -1.0f, 55.0f);
    sage_r3d_decal_images_clear(c.r3d);
    const uint32_t N = 64u;
    std::vector<uint8_t> alb(N * N * 4u);
    for (uint32_t i = 0; i < N * N; ++i) {
        uint32_t x = i % N, y = i / N;
        float r = std::sqrt(((float)x - 31.5f) * ((float)x - 31.5f) + ((float)y - 31.5f) * ((float)y - 31.5f));
        alb[i * 4u + 0] = alb[i * 4u + 1] = alb[i * 4u + 2] = 200u;
        alb[i * 4u + 3] = r < 28.0f ? 255u : 0u;
    }
    SageR3dDecalImage img = 0u;
    CHECK(sage_r3d_decal_image_create_rgba8(c.r3d, N, N, alb.data(), nullptr, nullptr, &img) == SAGE_OK);
    std::vector<SageR3dDecal> none, many;
    scatter_decals(many, 512u, img);
    SageRender3DStats s0, s1;
    render(c, [&]() { cost_scene(c, none); }, nullptr);
    sage_r3d_get_stats(c.r3d, &s0);
    render(c, [&]() { cost_scene(c, many); }, nullptr);
    sage_r3d_get_stats(c.r3d, &s1);
    std::printf("[m25:%s] 512 decals: render passes %u (0 decals: %u), visible %u, entries %u, max/cluster %u, "
                "overflowed %u\n", c.label, s1.render_passes, s0.render_passes, s1.decals_visible,
                s1.decal_cluster_entries, s1.decal_max_per_cluster, s1.decal_clusters_overflowed);
    CHECK(s0.render_passes > 0u);
    CHECK(s1.render_passes == s0.render_passes);
    CHECK(s1.decals_submitted == 512u);
    CHECK(s1.decals_visible > 256u);
}

static void run_visual(SageGpuDevice* gpu, const Assets& assets, const char* label) {
    Ctx c;
    c.label = label;
    c.W = 320;
    c.H = 240;
    c.prof = visual_profile();
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = c.W;
    rcfg.height = c.H;
    rcfg.use_swapchain = 0;
    rcfg.shadow_map_size = 1024;
    c.r3d = sage_r3d_create(gpu, &rcfg, &assets.shaders, nullptr);
    CHECK(c.r3d != nullptr);
    if (!c.r3d) return;
    CHECK(sage_r3d_mesh_create_plane(c.r3d, 24.0f, 24.0f, &c.plane) == SAGE_OK);
    CHECK(sage_r3d_mesh_create_box(c.r3d, 1.0f, 1.0f, 1.0f, &c.box) == SAGE_OK);
    CHECK(sage_r3d_mesh_create_sphere(c.r3d, 1.0f, 48u, 64u, &c.sphere) == SAGE_OK);
    sage_r3d_set_frame_seed(c.r3d, 0); /* fixed dither sequence: frames compare pixel for pixel */
    test_plane(c);
    test_curvature(c);
    test_layers_fade_priority(c);
    test_textured(c);
    test_512(c);
    sage_r3d_destroy(c.r3d);
}

/* ===================================================================== 5 */
static double p10(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 10u];
}

static void test_cost(SageGpuDevice* gpu, const Assets& assets) {
    Ctx c;
    c.label = "vulkan";
    c.W = 1280;
    c.H = 720;
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = c.W;
    rcfg.height = c.H;
    rcfg.use_swapchain = 0;
    c.r3d = sage_r3d_create(gpu, &rcfg, &assets.shaders, nullptr);
    CHECK(c.r3d != nullptr);
    if (!c.r3d) return;
    CHECK(sage_r3d_mesh_create_plane(c.r3d, 24.0f, 24.0f, &c.plane) == SAGE_OK);
    CHECK(sage_r3d_mesh_create_box(c.r3d, 1.0f, 1.0f, 1.0f, &c.box) == SAGE_OK);
    set_camera(c, 0.0f, 9.0f, 14.0f, 0.0f, 0.0f, -1.0f, 55.0f);
    const uint32_t N = 64u;
    std::vector<uint8_t> alb(N * N * 4u, 200u);
    SageR3dDecalImage img = 0u;
    CHECK(sage_r3d_decal_image_create_rgba8(c.r3d, N, N, alb.data(), nullptr, nullptr, &img) == SAGE_OK);
    std::vector<SageR3dDecal> none, many;
    scatter_decals(many, 512u, img);

    const SageR3dQualityPreset presets[4] = { SAGE_R3D_QUALITY_KUMO_G610, SAGE_R3D_QUALITY_DESKTOP,
                                              SAGE_R3D_QUALITY_CINEMATIC, SAGE_R3D_QUALITY_AUTHORING };
    const char* names[4] = { "kumo_g610", "desktop", "cinematic", "authoring" };
    std::vector<double> t[4][2];
    uint32_t passes[4][2] = {};
    const int rounds = 15;
    for (int r = 0; r < rounds; ++r) {
        for (int p = 0; p < 4; ++p) {
            CHECK(sage_r3d_quality_preset(presets[p], &c.prof) == SAGE_OK);
            c.prof.dynamic_resolution = 0u; /* fixed internal resolution so the frames compare */
            for (int k = 0; k < 2; ++k) {
                const std::vector<SageR3dDecal>& set = k ? many : none;
                for (int f = 0; f < 4; ++f) render(c, [&]() { cost_scene(c, set); }, nullptr);
                Img sync;
                render(c, [&]() { cost_scene(c, set); }, &sync); /* readback waits for the GPU */
                SageRender3DStats st;
                sage_r3d_get_stats(c.r3d, &st);
                if (r > 0) t[p][k].push_back(st.gpu_time_ms);
                passes[p][k] = st.render_passes;
            }
        }
    }
    std::printf("[m25] GPU cost of 512 decals @ %dx%d (p10 of %d interleaved rounds):\n", c.W, c.H, rounds - 1);
    for (int p = 0; p < 4; ++p) {
        double a = p10(t[p][0]), b = p10(t[p][1]);
        std::printf("[m25]   %-10s  0 decals %.3f ms | 512 decals %.3f ms | +%.3f ms | passes %u / %u\n", names[p],
                    a, b, b - a, passes[p][0], passes[p][1]);
        CHECK(passes[p][0] == passes[p][1]);
        CHECK(b - a < 4.0);
    }
    sage_r3d_destroy(c.r3d);
}

static SageGpuDevice* create_vulkan(int w, int h) {
    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gcfg.surface_width = w;
    gcfg.surface_height = h;
    gcfg.memory_budget_bytes = 1024ull * 1024ull * 1024ull;
    SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
    if (!gpu) return nullptr;
    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    if (info.backend != SAGE_GPU_BACKEND_VULKAN) {
        sage_gpu_device_destroy(gpu);
        return nullptr;
    }
    return gpu;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: sage_m25_test <build_dir> <pack_name>\n");
        return 2;
    }
    test_api_profile();
    test_material(argv[1]);
    test_ink();

    SageVfs* vfs = sage_vfs_stdio_create(argv[1], nullptr);
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&acfg, nullptr);
    CHECK(vfs && mgr);
    if (vfs && mgr && sage_asset_mount_pack(mgr, vfs, argv[2]) == SAGE_OK) {
        Assets assets;
        if (load_assets(mgr, &assets)) {
            if (assets.shaders.pbr_fs.glsl330_source) {
                CHECK(std::strstr(assets.shaders.pbr_fs.glsl330_source, "decal_grid") != nullptr);
            }
            SageGpuDevice* vk = create_vulkan(1280, 720);
            if (vk) {
                run_visual(vk, assets, "vulkan");
                test_cost(vk, assets);
                sage_gpu_device_destroy(vk);
            } else {
                std::printf("[m25] Vulkan unavailable; skipping Vulkan rendering\n");
            }
#ifdef SAGE_TEST_WITH_SDL3_GL
            SageSdl3Config scfg = sage_platform_sdl3_config_default();
            scfg.width = 320;
            scfg.height = 240;
            scfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            scfg.hidden = 1;
            SagePlatform* plat = sage_platform_sdl3_create(&scfg, nullptr);
            if (plat) {
                SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
                gcfg.preferred_backend = SAGE_GPU_BACKEND_GL;
                gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
                gcfg.surface_width = 320;
                gcfg.surface_height = 240;
                sage_platform_fill_gpu_hooks(plat, &gcfg.host);
                SageGpuDevice* gl = sage_gpu_device_create(&gcfg);
                SageGpuInfo info;
                if (gl) sage_gpu_device_info(gl, &info);
                if (gl && info.backend == SAGE_GPU_BACKEND_GL) {
                    run_visual(gl, assets, "gl");
                } else {
                    std::printf("[m25] GL device unavailable; skipping GL rendering\n");
                }
                if (gl) sage_gpu_device_destroy(gl);
                sage_platform_destroy(plat);
            } else {
                std::printf("[m25] hidden SDL3 OpenGL context unavailable; skipping GL rendering\n");
            }
#endif
        } else {
            CHECK(!"demo.sagepack is missing M25 shaders");
        }
    } else {
        CHECK(!"failed to mount demo.sagepack");
    }
    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);

    if (g_failures) {
        std::fprintf(stderr, "sage_m25_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m25_test: OK\n");
    return 0;
}
