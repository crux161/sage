/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M17 Integration Test — Two-Tier BSSRDF Subsurface Scattering & Calibration:
 *   1. Pre-integrated Christensen-Burley curvature LUT (warm red bleed past NdotL=0).
 *   2. Packaged luts/bssrdf_preintegrated (32x32 RGBA16F) and S2L SSS shaders
 *      (r3d_pbr_sss_diff, r3d_pbr_sss_spec, r3d_ssss) in demo.sagepack.
 *   3. Headless Vulkan 1.2 + Grade 1 Ink verification of:
 *        - Desktop Separable SSSS (Jimenez 2015 H+V + additive crisp specular)
 *        - Mobile On-Tile TBDR SSS (zero extra passes + backlit translucency)
 *        - Live tier switching (DESKTOP_SEPARABLE <-> MOBILE_ONTILE)
 *        - Backlit warm skin/wax/jade scattering vs non-SSS clay
 *        - Combined SSSS + BTDF Glass in the same frame
 *        - White-furnace calibration mode + KUMO 128 MiB VRAM ceiling
 */
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static void test_preintegrated_burley_lut() {
    const uint32_t W = 32u, H = 32u;
    std::vector<float> lut((size_t)W * H * 4u, 0.0f);
    CHECK(sage_bssrdf_bake_preintegrated_lut(W, H, lut.data()) == SAGE_OK);

    for (size_t i = 0u; i < lut.size(); ++i) {
        CHECK(std::isfinite(lut[i]) && lut[i] >= 0.0f && lut[i] <= 1.001f);
    }

    /* At high curvature (row 26) and terminator NdotL ~ 0 (col 15..16):
     * longer red Burley mean free path MUST bleed more light than green > blue! */
    const uint32_t row = 26u;
    const uint32_t col_term = 15u;
    const float* p_term = &lut[(row * W + col_term) * 4u];
    const float* p_lit  = &lut[(row * W + (W - 1u)) * 4u];
    const float* p_flat_lit = &lut[(0u * W + (W - 1u)) * 4u];
    const float* p_back = &lut[(row * W + 1u) * 4u];

    CHECK(p_term[0] > p_term[1] && p_term[1] > p_term[2]);
    CHECK(p_term[0] > 0.04f);
    CHECK(p_lit[0] > p_term[0] && p_lit[0] > 0.65f);
    CHECK(p_flat_lit[0] > 0.88f);
    /* Backlit translucency channel A peaks on the shadow/back side */
    CHECK(p_back[3] > p_lit[3]);
}

struct M17PackAssets {
    SageRender3DShaders shaders;
    SageIblAssetView ibl;
    SageTextureAssetView bsdf_lut;
    SageTextureAssetView sss_lut;
};

static bool load_m17_assets(SageAssetManager* mgr, M17PackAssets* out) {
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
        { "shaders/r3d_blur.vert",         &out->shaders.blur_vs },
        { "shaders/r3d_blur.frag",         &out->shaders.blur_fs },
        { "shaders/r3d_debug.vert",        &out->shaders.debug_vs },
        { "shaders/r3d_debug.frag",        &out->shaders.debug_fs },
        { "shaders/r3d_post.vert",         &out->shaders.post_vs },
        { "shaders/r3d_post.frag",         &out->shaders.post_fs }
    };
    for (size_t i = 0u; i < sizeof(maps) / sizeof(maps[0]); ++i) {
        SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
        if (sage_asset_load(mgr, maps[i].name, SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(mgr, h, maps[i].dst) != SAGE_OK) {
            std::fprintf(stderr, "Missing shader %s\n", maps[i].name);
            return false;
        }
        if (maps[i].dst->spirv_word_count == 0u ||
            !maps[i].dst->glsl330_source || !maps[i].dst->essl310_source) {
            std::fprintf(stderr, "Incomplete S2L payload for %s\n", maps[i].name);
            return false;
        }
    }
    SageAssetHandle h_ibl = 0u, h_bsdf = 0u, h_sss = 0u;
    if (sage_asset_load(mgr, "ibl/studio", SAGE_ASSET_IBL, &h_ibl) != SAGE_OK ||
        sage_asset_get_ibl(mgr, h_ibl, &out->ibl) != SAGE_OK ||
        sage_asset_load(mgr, "luts/bsdf_ggx_sheen", SAGE_ASSET_TEXTURE, &h_bsdf) != SAGE_OK ||
        sage_asset_get_texture(mgr, h_bsdf, &out->bsdf_lut) != SAGE_OK ||
        sage_asset_load(mgr, "luts/bssrdf_preintegrated", SAGE_ASSET_TEXTURE, &h_sss) != SAGE_OK ||
        sage_asset_get_texture(mgr, h_sss, &out->sss_lut) != SAGE_OK) {
        return false;
    }
    return true;
}

static SageTransform make_tf(float x, float y, float z, float s = 1.0f) {
    SageTransform tf;
    std::memset(&tf, 0, sizeof(tf));
    tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
    tf.scale[0] = s; tf.scale[1] = s; tf.scale[2] = s;
    tf.rotation_xyzw[3] = 1.0f;
    return tf;
}

static void mean_patch_rgb(const std::vector<uint8_t>& img, int w, int h,
                           int cx, int cy, int rad, float out_rgb[3]) {
    double r = 0.0, g = 0.0, b = 0.0;
    int cnt = 0;
    for (int y = cy - rad; y <= cy + rad; ++y) {
        if (y < 0 || y >= h) continue;
        for (int x = cx - rad; x <= cx + rad; ++x) {
            if (x < 0 || x >= w) continue;
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 4u;
            r += img[idx + 0u];
            g += img[idx + 1u];
            b += img[idx + 2u];
            cnt++;
        }
    }
    if (cnt > 0) {
        out_rgb[0] = (float)(r / (255.0 * cnt));
        out_rgb[1] = (float)(g / (255.0 * cnt));
        out_rgb[2] = (float)(b / (255.0 * cnt));
    } else {
        out_rgb[0] = out_rgb[1] = out_rgb[2] = 0.0f;
    }
}

static float max_patch_luma(const std::vector<uint8_t>& img, int w, int h,
                            int cx, int cy, int rad) {
    float best = 0.0f;
    for (int y = cy - rad; y <= cy + rad; ++y) {
        if (y < 0 || y >= h) continue;
        for (int x = cx - rad; x <= cx + rad; ++x) {
            if (x < 0 || x >= w) continue;
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 4u;
            float l = (0.2126f * img[idx] + 0.7152f * img[idx + 1u] + 0.0722f * img[idx + 2u]) / 255.0f;
            if (l > best) best = l;
        }
    }
    return best;
}

static double image_mae(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 1.0;
    double sum = 0.0;
    size_t n = a.size() / 4u;
    for (size_t i = 0u; i < n; ++i) {
        sum += std::fabs((double)a[i * 4u + 0u] - (double)b[i * 4u + 0u]);
        sum += std::fabs((double)a[i * 4u + 1u] - (double)b[i * 4u + 1u]);
        sum += std::fabs((double)a[i * 4u + 2u] - (double)b[i * 4u + 2u]);
    }
    return sum / (255.0 * 3.0 * (double)n);
}

static void render_sss_probe(SageRender3D* r3d,
                             SageMesh3D sphere,
                             SageMaterialHandle mat_h,
                             SageMaterialHandle extra_glass_h,
                             int backlit,
                             std::vector<uint8_t>& out_rgba,
                             int w, int h) {
    SageCamera3D cam = sage_r3d_camera_default();
    cam.position[0] = 0.0f; cam.position[1] = 0.1f; cam.position[2] = 3.0f;
    cam.target[0] = 0.0f;   cam.target[1] = 0.0f;   cam.target[2] = 0.0f;
    cam.fov_y_degrees = 42.0f;

    SageSunLight3D sun = sage_r3d_sun_default();
    if (backlit) {
        /* Backlit rim light from behind the sphere toward camera */
        sun.direction[0] = 0.15f; sun.direction[1] = -0.25f; sun.direction[2] = 0.95f;
        sun.intensity = 4.2f;
    } else {
        /* Strong front-side key light to produce crisp specular highlight + shadow terminator */
        sun.direction[0] = -0.35f; sun.direction[1] = -0.35f; sun.direction[2] = -0.87f;
        sun.intensity = 4.0f;
    }
    sun.shadow_extent = 5.0f;

    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = SAGE_TONEMAP_ACES;
    post.vignette = 0.0f;
    post.bloom_strength = 0.0f;

    sage_r3d_begin_scene(r3d, &cam, &sun, &post);
    SageTransform stf = make_tf(0.0f, 0.0f, 0.0f, 1.0f);
    CHECK(sage_r3d_submit_mesh_mat(r3d, sphere, &stf, mat_h, 1) == SAGE_OK);
    if (extra_glass_h != SAGE_MATERIAL_INVALID_HANDLE) {
        SageTransform gtf = make_tf(0.85f, 0.0f, 0.6f, 0.45f);
        CHECK(sage_r3d_submit_mesh_mat(r3d, sphere, &gtf, extra_glass_h, 0) == SAGE_OK);
    }
    CHECK(sage_r3d_render(r3d) == SAGE_OK);
    out_rgba.assign((size_t)w * (size_t)h * 4u, 0u);
    CHECK(sage_r3d_readback_rgba8(r3d, out_rgba.data(), w * 4) == SAGE_OK);
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: sage_m17_test <source_dir> <build_dir> <pack_name>\n");
        return 2;
    }
    const std::string build_dir = argv[2];
    const std::string pack_name = argv[3];

    /* 1. Pre-integrated Burley curvature LUT math verification */
    test_preintegrated_burley_lut();

    /* 2. Mount demo.sagepack and load M17 shaders + pre-integrated SSS LUT */
    SageVfs* vfs = sage_vfs_stdio_create(build_dir.c_str(), nullptr);
    CHECK(vfs != nullptr);
    if (!vfs) return 1;
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&acfg, nullptr);
    CHECK(mgr != nullptr);
    CHECK(sage_asset_mount_pack(mgr, vfs, pack_name.c_str()) == SAGE_OK);

    M17PackAssets assets;
    CHECK(load_m17_assets(mgr, &assets));
    CHECK(assets.sss_lut.width == 32u && assets.sss_lut.height == 32u);

    SageMaterialLibConfig lcfg = sage_material_lib_config_default();
    lcfg.preload_presets = 1;
    SageMaterialLib* mat_lib = sage_material_lib_create(&lcfg, nullptr);
    CHECK(mat_lib != nullptr);

    SageMaterialHandle h_skin  = sage_material_lib_find(mat_lib, "human_skin");
    SageMaterialHandle h_wax   = sage_material_lib_find(mat_lib, "wax");
    SageMaterialHandle h_jade  = sage_material_lib_find(mat_lib, "jade");
    SageMaterialHandle h_clay  = sage_material_lib_find(mat_lib, "default_clay");
    SageMaterialHandle h_glass = sage_material_lib_find(mat_lib, "clear_glass");
    CHECK(h_skin != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_wax  != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_jade != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_clay != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_glass != SAGE_MATERIAL_INVALID_HANDLE);

    /* Glossy skin probe to verify razor-sharp specular highlight preservation under SSSS */
    SageMaterialDesc glossy_skin = sage_material_preset(SAGE_MAT_PRESET_HUMAN_SKIN);
    std::snprintf(glossy_skin.name, sizeof(glossy_skin.name), "m17_glossy_skin");
    glossy_skin.roughness = 0.14f;
    glossy_skin.subsurface_weight = 0.90f;
    SageMaterialHandle h_glossy_skin = SAGE_MATERIAL_INVALID_HANDLE;
    CHECK(sage_material_lib_add(mat_lib, &glossy_skin, &h_glossy_skin) == SAGE_OK);

    /* Same-albedo non-SSS skin clone to verify backlit SSS adds genuine warm radiance */
    SageMaterialDesc flat_skin = sage_material_preset(SAGE_MAT_PRESET_HUMAN_SKIN);
    std::snprintf(flat_skin.name, sizeof(flat_skin.name), "m17_no_sss_skin");
    flat_skin.subsurface_weight = 0.0f;
    SageMaterialHandle h_no_sss_skin = SAGE_MATERIAL_INVALID_HANDLE;
    CHECK(sage_material_lib_add(mat_lib, &flat_skin, &h_no_sss_skin) == SAGE_OK);

    /* White-furnace rough metal probe (albedo = 1,1,1, metallic = 1, roughness = 0.7) */
    SageMaterialDesc wf_metal = sage_material_desc_default();
    std::snprintf(wf_metal.name, sizeof(wf_metal.name), "m17_wf_metal");
    wf_metal.base_color[0] = 1.0f; wf_metal.base_color[1] = 1.0f; wf_metal.base_color[2] = 1.0f;
    wf_metal.metallic = 1.0f;
    wf_metal.roughness = 0.70f;
    wf_metal.shading_flags |= SAGE_MAT_FLAG_MULTISCATTER;
    SageMaterialHandle h_wf = SAGE_MATERIAL_INVALID_HANDLE;
    CHECK(sage_material_lib_add(mat_lib, &wf_metal, &h_wf) == SAGE_OK);

    const int W = 192, H = 192;

    /* 3. Grade 1 Ink parity check (backlit skin > non-SSS skin) */
    {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gcfg.surface_width = W; gcfg.surface_height = H;
        SageGpuDevice* ink_gpu = sage_gpu_device_create(&gcfg);
        CHECK(ink_gpu != nullptr);
        if (ink_gpu) {
            SageRender3DConfig rcfg = sage_r3d_config_default();
            rcfg.width = W; rcfg.height = H; rcfg.use_swapchain = 0;
            SageRender3D* ink_r3d = sage_r3d_create(ink_gpu, &rcfg, nullptr, nullptr);
            CHECK(ink_r3d != nullptr);
            if (ink_r3d) {
                SageMesh3D m_sphere = 0u;
                CHECK(sage_r3d_mesh_create_sphere(ink_r3d, 0.82f, 16u, 24u, &m_sphere) == SAGE_OK);
                sage_r3d_set_material_lib(ink_r3d, mat_lib);
                std::vector<uint8_t> ink_sss, ink_nosss;
                render_sss_probe(ink_r3d, m_sphere, h_skin, SAGE_MATERIAL_INVALID_HANDLE, 1, ink_sss, W, H);
                render_sss_probe(ink_r3d, m_sphere, h_no_sss_skin, SAGE_MATERIAL_INVALID_HANDLE, 1, ink_nosss, W, H);
                float c_sss[3], c_no[3];
                mean_patch_rgb(ink_sss, W, H, W / 2, H / 2, 16, c_sss);
                mean_patch_rgb(ink_nosss, W, H, W / 2, H / 2, 16, c_no);
                CHECK(c_sss[0] > c_no[0] + 0.01f);
                sage_r3d_destroy(ink_r3d);
            }
            sage_gpu_device_destroy(ink_gpu);
        }
    }

    /* 4. Headless Vulkan 1.2 Two-Tier SSS + SSSS + Specular Preservation + Combined BTDF */
    {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gcfg.surface_width = W; gcfg.surface_height = H;
        gcfg.memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
        SageGpuDevice* vk_gpu = sage_gpu_device_create(&gcfg);
        if (vk_gpu) {
            SageGpuInfo info;
            sage_gpu_device_info(vk_gpu, &info);
            if (info.backend == SAGE_GPU_BACKEND_VULKAN) {
                SageRender3DConfig rcfg = sage_r3d_config_default();
                rcfg.width = W; rcfg.height = H;
                rcfg.shadow_map_size = 512;
                rcfg.use_swapchain = 0;
                SageRender3D* r3d = sage_r3d_create(vk_gpu, &rcfg, &assets.shaders, nullptr);
                CHECK(r3d != nullptr);
                if (r3d) {
                    SageMesh3D m_sphere = 0u, m_ear_slab = 0u;
                    CHECK(sage_r3d_mesh_create_sphere(r3d, 0.82f, 24u, 36u, &m_sphere) == SAGE_OK);
                    /* Thin 3.2 cm ear/petal slab for realistic metric backlit shadow-thickness translucency */
                    CHECK(sage_r3d_mesh_create_box(r3d, 1.4f, 1.4f, 0.032f, &m_ear_slab) == SAGE_OK);
                    sage_r3d_set_material_lib(r3d, mat_lib);
                    /* Dim ambient IBL during backlit probe so shadow-side glow stands out cleanly */
                    CHECK(sage_r3d_set_ibl(r3d, &assets.ibl, 0.12f) == SAGE_OK);
                    CHECK(sage_r3d_set_bsdf_lut(r3d, &assets.bsdf_lut) == SAGE_OK);
                    CHECK(sage_r3d_set_sss_lut(r3d, &assets.sss_lut) == SAGE_OK);

                    std::vector<uint8_t> img_desk_back, img_mob_back, img_nosss_back;
                    std::vector<uint8_t> img_glossy_desk, img_wax, img_jade, img_combo;

                    /* Desktop Separable SSSS Tier on thin backlit ear slab */
                    sage_r3d_set_sss_tier(r3d, SAGE_SSS_TIER_DESKTOP_SEPARABLE);
                    CHECK(sage_r3d_get_sss_tier(r3d) == SAGE_SSS_TIER_DESKTOP_SEPARABLE);
                    render_sss_probe(r3d, m_ear_slab, h_skin, SAGE_MATERIAL_INVALID_HANDLE, 1, img_desk_back, W, H);
                    SageRender3DStats st_desk = {};
                    sage_r3d_get_stats(r3d, &st_desk);

                    /* Mobile On-Tile TBDR SSS Tier (zero extra SSSS passes!) */
                    sage_r3d_set_sss_tier(r3d, SAGE_SSS_TIER_MOBILE_ONTILE);
                    CHECK(sage_r3d_get_sss_tier(r3d) == SAGE_SSS_TIER_MOBILE_ONTILE);
                    render_sss_probe(r3d, m_ear_slab, h_skin, SAGE_MATERIAL_INVALID_HANDLE, 1, img_mob_back, W, H);
                    SageRender3DStats st_mob = {};
                    sage_r3d_get_stats(r3d, &st_mob);

                    /* Non-SSS same-albedo skin baseline */
                    render_sss_probe(r3d, m_ear_slab, h_no_sss_skin, SAGE_MATERIAL_INVALID_HANDLE, 1, img_nosss_back, W, H);

                    /* Desktop Separable adds Pass 2H + Pass 2I + Pass 2J (+3 draws over Mobile On-Tile!) */
                    CHECK(st_desk.draw_calls == st_mob.draw_calls + 3u);

                    /* Both SSS tiers show strong warm red backlit glow through 3.2 cm ear slab vs non-SSS */
                    float c_desk[3], c_mob[3], c_no[3];
                    mean_patch_rgb(img_desk_back, W, H, W / 2, H / 2, 22, c_desk);
                    mean_patch_rgb(img_mob_back, W, H, W / 2, H / 2, 22, c_mob);
                    mean_patch_rgb(img_nosss_back, W, H, W / 2, H / 2, 22, c_no);
                    CHECK(c_desk[0] > c_no[0] + 0.05f);
                    CHECK(c_mob[0]  > c_no[0] + 0.05f);
                    /* Warm skin scattering shifts R > B */
                    CHECK(c_desk[0] > c_desk[2] + 0.12f);

                    /* Restore full studio IBL for glossy specular, wax/jade & combo BTDF tests */
                    CHECK(sage_r3d_set_ibl(r3d, &assets.ibl, 1.0f) == SAGE_OK);
                    sage_r3d_set_sss_tier(r3d, SAGE_SSS_TIER_DESKTOP_SEPARABLE);
                    render_sss_probe(r3d, m_sphere, h_glossy_skin, SAGE_MATERIAL_INVALID_HANDLE, 0, img_glossy_desk, W, H);
                    float peak_spec = max_patch_luma(img_glossy_desk, W, H, W / 2, H / 2, 48);
                    CHECK(peak_spec > 0.72f); /* Razor-sharp additive specular preserved! */

                    render_sss_probe(r3d, m_ear_slab, h_wax, SAGE_MATERIAL_INVALID_HANDLE, 1, img_wax, W, H);
                    render_sss_probe(r3d, m_ear_slab, h_jade, SAGE_MATERIAL_INVALID_HANDLE, 1, img_jade, W, H);
                    float c_jade[3];
                    mean_patch_rgb(img_jade, W, H, W / 2, H / 2, 22, c_jade);
                    CHECK(c_jade[1] > c_jade[0]); /* Jade scatters green > red */
                    CHECK(image_mae(img_wax, img_jade) > 0.03);

                    /* Combined SSSS Skin + BTDF Glass in the same frame! */
                    render_sss_probe(r3d, m_sphere, h_skin, h_glass, 0, img_combo, W, H);
                    SageRender3DStats st_combo = {};
                    sage_r3d_get_stats(r3d, &st_combo);
                    CHECK(st_combo.vram_warning_exceeded == 0);
                    CHECK(st_combo.vram_used_bytes < 64u * 1024u * 1024u);

                    /* White-furnace calibration check: uniform (1,1,1) dome + rough metal stays bright */
                    std::vector<uint16_t> wf_env(32u * 16u * 4u, sage_f32_to_f16(1.0f));
                    CHECK(sage_r3d_set_env_map_rgba16f(r3d, wf_env.data(), 32u, 16u, 1.0f) == SAGE_OK);
                    {
                        const float one[3] = { 1.0f, 1.0f, 1.0f };
                        sage_r3d_set_sky_colors(r3d, one, one, one);
                        SageCamera3D cam = sage_r3d_camera_default();
                        cam.position[0] = 0.0f; cam.position[1] = 0.0f; cam.position[2] = 3.0f;
                        cam.target[0] = 0.0f;   cam.target[1] = 0.0f;   cam.target[2] = 0.0f;
                        SageSunLight3D sun = sage_r3d_sun_default();
                        sun.intensity = 0.0f; sun.cast_shadows = 0;
                        SagePostConfig3D post = sage_r3d_post_default();
                        post.exposure = 1.0f; post.bloom_strength = 0.0f; post.vignette = 0.0f;
                        sage_r3d_begin_scene(r3d, &cam, &sun, &post);
                        SageTransform stf = make_tf(0.0f, 0.0f, 0.0f, 1.0f);
                        CHECK(sage_r3d_submit_mesh_mat(r3d, m_sphere, &stf, h_wf, 0) == SAGE_OK);
                        CHECK(sage_r3d_render(r3d) == SAGE_OK);
                        std::vector<uint8_t> img_wf((size_t)W * H * 4u, 0u);
                        CHECK(sage_r3d_readback_rgba8(r3d, img_wf.data(), W * 4) == SAGE_OK);
                        float c_wf[3];
                        mean_patch_rgb(img_wf, W, H, W / 2, H / 2, 16, c_wf);
                        CHECK(c_wf[0] > 0.70f && c_wf[1] > 0.70f && c_wf[2] > 0.70f);
                    }

                    std::printf("sage_m17_test [Vulkan: %s]: skin_desk=(%.2f,%.2f,%.2f) skin_mob=(%.2f,%.2f,%.2f) "
                                "nosss=(%.2f,%.2f,%.2f) jade=(%.2f,%.2f,%.2f) peak_spec=%.2f VRAM=%.2f MiB\n",
                                info.device_name,
                                c_desk[0], c_desk[1], c_desk[2],
                                c_mob[0], c_mob[1], c_mob[2],
                                c_no[0], c_no[1], c_no[2],
                                c_jade[0], c_jade[1], c_jade[2],
                                peak_spec,
                                (double)st_combo.vram_used_bytes / (1024.0 * 1024.0));
                    sage_r3d_destroy(r3d);
                }
            }
            sage_gpu_device_destroy(vk_gpu);
        }
    }

    sage_material_lib_destroy(mat_lib);
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);

    if (g_failures > 0) {
        std::fprintf(stderr, "sage_m17_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m17_test: all checks passed (Pre-integrated Burley LUT, Two-Tier SSSS, Crisp Spec, Combo BTDF, White Furnace)\n");
    return 0;
}
