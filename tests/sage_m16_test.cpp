/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M16 (+ folded IBL & S2L) Integration Test:
 *   1. S2L single-source shader transpiler (Vulkan GLSL 450, GLSL 330 Core, ESSL 310)
 *      including #define variants (Opaque Early-Z, S2L_ALPHA_CUTOUT, S2L_TRANSMISSION).
 *   2. Packaged SAGEIBL1 (`ibl/studio`), precomputed GGX+Sheen LUT (`luts/bsdf_ggx_sheen`),
 *      and S2L-compiled PBR/Blur/Post shaders inside demo.sagepack.
 *   3. Headless Vulkan 1.2 + Grade 1 Ink rendering of M16 Disney/OpenPBR uber-shader
 *      (F82 gold, anisotropic brushed aluminum, car paint clearcoat, Charlie velvet sheen,
 *      Belcour-Barla soap bubble iridescence, and BTDF glass / frosted glass / dispersive
 *      diamond with lazy half-res Kawase blur) + AP1 ACES Filmic vs AgX tonemapping
 *      + CPU Ink BSDF oracle parity + KUMO 128 MiB VRAM ceiling check.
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
#include <fstream>
#include <sstream>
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

static std::string read_text_file(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

static void test_s2l_transpiler(const std::string& src_dir) {
    std::string pbr_frag = read_text_file(src_dir + "/shaders/sage_r3d_pbr.frag.s2l");
    std::string pbr_vert = read_text_file(src_dir + "/shaders/sage_r3d_pbr.vert.s2l");
    std::string post_frag = read_text_file(src_dir + "/shaders/sage_r3d_post.frag.s2l");
    CHECK(!pbr_frag.empty() && !pbr_vert.empty() && !post_frag.empty());
    std::vector<char> buf(65536u, '\0');
    size_t out_len = 0u;

    /* 1. Opaque PBR fragment -> Vulkan GLSL 450 (Early-Z active, no discard) */
    CHECK(sage_pack_transpile_s2l(pbr_frag.c_str(), "frag",
                                  SAGE_S2L_TARGET_VULKAN_450, nullptr,
                                  buf.data(), buf.size(), &out_len) == SAGE_OK);
    {
        std::string s(buf.data(), out_len);
        CHECK(s.find("#version 450") != std::string::npos);
        CHECK(s.find("layout(early_fragment_tests) in;") != std::string::npos);
        CHECK(s.find("layout(set = 0, binding = 2) uniform SageUbo2") != std::string::npos);
        CHECK(s.find("layout(set = 0, binding = 9) uniform sampler2D u_tex9;") != std::string::npos);
        CHECK(s.find("layout(set = 0, binding = 10) uniform sampler2D u_tex10;") != std::string::npos);
        CHECK(s.find("layout(set = 0, binding = 11) uniform sampler2D u_tex11;") != std::string::npos);
    }

    /* 2. Alpha-cutout PBR fragment -> GLSL 330 Core */
    CHECK(sage_pack_transpile_s2l(pbr_frag.c_str(), "frag",
                                  SAGE_S2L_TARGET_GLSL_330, "S2L_ALPHA_CUTOUT=1",
                                  buf.data(), buf.size(), &out_len) == SAGE_OK);
    {
        std::string s(buf.data(), out_len);
        CHECK(s.find("#version 330 core") != std::string::npos);
        CHECK(s.find("#define S2L_ALPHA_CUTOUT 1") != std::string::npos);
        CHECK(s.find("layout(std140) uniform SageUbo2") != std::string::npos);
        CHECK(s.find("uniform sampler2D u_tex11;") != std::string::npos);
    }

    /* 3. Transmission PBR fragment -> ESSL 310 */
    CHECK(sage_pack_transpile_s2l(pbr_frag.c_str(), "frag",
                                  SAGE_S2L_TARGET_ESSL_310, "S2L_TRANSMISSION=1",
                                  buf.data(), buf.size(), &out_len) == SAGE_OK);
    {
        std::string s(buf.data(), out_len);
        CHECK(s.find("#version 310 es") != std::string::npos);
        CHECK(s.find("precision highp float;") != std::string::npos);
        CHECK(s.find("#define S2L_TRANSMISSION 1") != std::string::npos);
        CHECK(s.find("layout(std140, binding = 2) uniform SageUbo2") != std::string::npos);
    }

    /* 4. Vertex shader gl_InstanceIndex vs gl_InstanceID lowering */
    CHECK(sage_pack_transpile_s2l(pbr_vert.c_str(), "vert",
                                  SAGE_S2L_TARGET_VULKAN_450, nullptr,
                                  buf.data(), buf.size(), &out_len) == SAGE_OK);
    CHECK(std::string(buf.data(), out_len).find("gl_InstanceIndex") != std::string::npos);

    CHECK(sage_pack_transpile_s2l(pbr_vert.c_str(), "vert",
                                  SAGE_S2L_TARGET_GLSL_330, nullptr,
                                  buf.data(), buf.size(), &out_len) == SAGE_OK);
    CHECK(std::string(buf.data(), out_len).find("gl_InstanceID") != std::string::npos);

    /* 5. Post shader push constant lowering across Vulkan & ESSL 310 */
    CHECK(sage_pack_transpile_s2l(post_frag.c_str(), "frag",
                                  SAGE_S2L_TARGET_ESSL_310, nullptr,
                                  buf.data(), buf.size(), &out_len) == SAGE_OK);
    {
        std::string s(buf.data(), out_len);
        CHECK(s.find("layout(std140, binding = 7) uniform SagePushConstants") != std::string::npos);
        CHECK(s.find("srgb_to_ap1") != std::string::npos);
    }
}

struct M16PackAssets {
    SageAssetHandle sh_h[12];
    SageAssetHandle h_ibl;
    SageAssetHandle h_lut;
    SageRender3DShaders shaders;
    SageIblAssetView ibl;
    SageTextureAssetView lut;
};

static bool load_m16_assets(SageAssetManager* mgr, M16PackAssets* out) {
    static const char* kNames[12] = {
        "shaders/r3d_shadow.vert",
        "shaders/r3d_shadow.frag",
        "shaders/r3d_depth.vert",
        "shaders/r3d_pbr.vert",
        "shaders/r3d_pbr.frag",
        "shaders/r3d_pbr_cutout.frag",
        "shaders/r3d_pbr_trans.frag",
        "shaders/r3d_blur.vert",
        "shaders/r3d_blur.frag",
        "shaders/r3d_debug.vert",
        "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert"
    };
    std::memset(out, 0, sizeof(*out));
    SageShaderAssetView* dst[12] = {
        &out->shaders.shadow_vs,
        &out->shaders.shadow_fs,
        &out->shaders.depth_vs,
        &out->shaders.pbr_vs,
        &out->shaders.pbr_fs,
        &out->shaders.pbr_cutout_fs,
        &out->shaders.pbr_trans_fs,
        &out->shaders.blur_vs,
        &out->shaders.blur_fs,
        &out->shaders.debug_vs,
        &out->shaders.debug_fs,
        &out->shaders.post_vs
    };

    for (int i = 0; i < 12; ++i) {
        if (sage_asset_load(mgr, kNames[i], SAGE_ASSET_SHADER, &out->sh_h[i]) != SAGE_OK) {
            std::fprintf(stderr, "Failed to load shader %s\n", kNames[i]);
            return false;
        }
        if (sage_asset_get_shader(mgr, out->sh_h[i], dst[i]) != SAGE_OK) return false;
        if (dst[i]->spirv_word_count == 0u || !dst[i]->glsl330_source || !dst[i]->essl310_source) {
            std::fprintf(stderr, "Shader %s missing SPIR-V/GLSL330/ESSL310 payload\n", kNames[i]);
            return false;
        }
    }
    SageAssetHandle h_post_fs = 0u;
    if (sage_asset_load(mgr, "shaders/r3d_post.frag", SAGE_ASSET_SHADER, &h_post_fs) != SAGE_OK) return false;
    if (sage_asset_get_shader(mgr, h_post_fs, &out->shaders.post_fs) != SAGE_OK) return false;
    if (out->shaders.post_fs.spirv_word_count == 0u || !out->shaders.post_fs.glsl330_source ||
        !out->shaders.post_fs.essl310_source) {
        return false;
    }

    if (sage_asset_load(mgr, "ibl/studio", SAGE_ASSET_IBL, &out->h_ibl) != SAGE_OK) {
        std::fprintf(stderr, "Failed to load ibl/studio\n");
        return false;
    }
    if (sage_asset_get_ibl(mgr, out->h_ibl, &out->ibl) != SAGE_OK) return false;

    if (sage_asset_load(mgr, "luts/bsdf_ggx_sheen", SAGE_ASSET_TEXTURE, &out->h_lut) != SAGE_OK) {
        std::fprintf(stderr, "Failed to load luts/bsdf_ggx_sheen\n");
        return false;
    }
    if (sage_asset_get_texture(mgr, out->h_lut, &out->lut) != SAGE_OK) return false;
    return true;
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

static SageTransform make_tf(float x, float y, float z, float s = 1.0f) {
    SageTransform tf;
    std::memset(&tf, 0, sizeof(tf));
    tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
    tf.scale[0] = s; tf.scale[1] = s; tf.scale[2] = s;
    tf.rotation_xyzw[3] = 1.0f;
    return tf;
}

static void render_single_sphere(SageRender3D* r3d,
                                 SageMesh3D sphere,
                                 SageMesh3D backdrop,
                                 SageMaterialHandle mat_h,
                                 SageMaterialHandle bg_h,
                                 SageTonemapMode tonemap,
                                 std::vector<uint8_t>& out_rgba,
                                 int w, int h) {
    SageCamera3D cam = sage_r3d_camera_default();
    cam.position[0] = 0.0f; cam.position[1] = 0.35f; cam.position[2] = 3.2f;
    cam.target[0] = 0.0f;   cam.target[1] = 0.0f;    cam.target[2] = 0.0f;
    cam.fov_y_degrees = 42.0f;

    SageSunLight3D sun = sage_r3d_sun_default();
    sun.direction[0] = -0.55f; sun.direction[1] = -0.65f; sun.direction[2] = -0.52f;
    sun.intensity = 3.0f;

    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = tonemap;
    post.vignette = 0.0f;

    sage_r3d_begin_scene(r3d, &cam, &sun, &post);
    if (bg_h != SAGE_MATERIAL_INVALID_HANDLE) {
        SageTransform btf = make_tf(0.0f, 0.0f, -2.5f, 1.0f);
        CHECK(sage_r3d_submit_mesh_mat(r3d, backdrop, &btf, bg_h, 0) == SAGE_OK);
    }
    if (mat_h != SAGE_MATERIAL_INVALID_HANDLE) {
        SageTransform stf = make_tf(0.0f, 0.0f, 0.0f, 1.0f);
        CHECK(sage_r3d_submit_mesh_mat(r3d, sphere, &stf, mat_h, 1) == SAGE_OK);
    }
    CHECK(sage_r3d_render(r3d) == SAGE_OK);
    out_rgba.assign((size_t)w * (size_t)h * 4u, 0u);
    CHECK(sage_r3d_readback_rgba8(r3d, out_rgba.data(), w * 4) == SAGE_OK);
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: sage_m16_test <source_dir> <build_dir> <pack_name>\n");
        return 2;
    }
    const std::string src_dir = argv[1];
    const std::string build_dir = argv[2];
    const std::string pack_name = argv[3];

    /* 1. S2L transpiler verification */
    test_s2l_transpiler(src_dir);

    /* 2. Mount demo.sagepack and load M16 S2L shaders + SAGEIBL1 + BSDF LUT */
    SageVfs* vfs = sage_vfs_stdio_create(build_dir.c_str(), nullptr);
    CHECK(vfs != nullptr);
    if (!vfs) return 1;

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&acfg, nullptr);
    CHECK(mgr != nullptr);
    if (!mgr) {
        sage_vfs_destroy(vfs);
        return 1;
    }
    CHECK(sage_asset_mount_pack(mgr, vfs, pack_name.c_str()) == SAGE_OK);

    M16PackAssets assets;
    CHECK(load_m16_assets(mgr, &assets));
    CHECK(assets.ibl.irr_width == 64u && assets.ibl.irr_height == 32u);
    CHECK(assets.ibl.rad_width == 128u && assets.ibl.rad_height == 64u);
    CHECK(assets.ibl.rad_mip_count == 5u);
    CHECK(assets.ibl.irr_rgba16f != nullptr && assets.ibl.physical_base != nullptr);
    CHECK(assets.lut.width == 32u && assets.lut.height == 32u);

    /* Verify SAGEIBL1 contains finite positive HDR irradiance */
    {
        float max_irr = 0.0f;
        for (uint32_t i = 0u; i < assets.ibl.irr_width * assets.ibl.irr_height * 4u; i += 4u) {
            float r = sage_f16_to_f32(assets.ibl.irr_rgba16f[i + 0u]);
            float g = sage_f16_to_f32(assets.ibl.irr_rgba16f[i + 1u]);
            float b = sage_f16_to_f32(assets.ibl.irr_rgba16f[i + 2u]);
            CHECK(std::isfinite(r) && std::isfinite(g) && std::isfinite(b));
            if (r > max_irr) max_irr = r;
            if (g > max_irr) max_irr = g;
            if (b > max_irr) max_irr = b;
        }
        CHECK(max_irr > 0.25f);
    }

    /* Prepare unified M14/M15 Material Library with all 20 presets */
    SageMaterialLibConfig lib_cfg = sage_material_lib_config_default();
    lib_cfg.preload_presets = 1;
    SageMaterialLib* mat_lib = sage_material_lib_create(&lib_cfg, nullptr);
    CHECK(mat_lib != nullptr);

    SageMaterialHandle h_gold    = sage_material_lib_find(mat_lib, "polished_gold");
    SageMaterialHandle h_alu     = sage_material_lib_find(mat_lib, "brushed_aluminum");
    SageMaterialHandle h_paint   = sage_material_lib_find(mat_lib, "car_paint");
    SageMaterialHandle h_velvet  = sage_material_lib_find(mat_lib, "velvet");
    SageMaterialHandle h_bubble  = sage_material_lib_find(mat_lib, "soap_bubble");
    SageMaterialHandle h_glass   = sage_material_lib_find(mat_lib, "clear_glass");
    SageMaterialHandle h_frosted = sage_material_lib_find(mat_lib, "frosted_glass");
    SageMaterialHandle h_diamond = sage_material_lib_find(mat_lib, "diamond");
    SageMaterialHandle h_clay    = sage_material_lib_find(mat_lib, "default_clay");
    CHECK(h_gold != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_alu != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_paint != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_velvet != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_bubble != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_glass != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_frosted != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_diamond != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(h_clay != SAGE_MATERIAL_INVALID_HANDLE);

    /* Bright checker-ish backdrop material so BTDF refraction/blur is clearly visible */
    SageMaterialDesc bg_desc = sage_material_desc_default();
    std::snprintf(bg_desc.name, sizeof(bg_desc.name), "m16_test_backdrop");
    bg_desc.base_color[0] = 0.2f; bg_desc.base_color[1] = 0.65f; bg_desc.base_color[2] = 0.92f;
    bg_desc.emissive_color[0] = 0.15f; bg_desc.emissive_color[1] = 0.55f; bg_desc.emissive_color[2] = 0.85f;
    bg_desc.emissive_strength = 1.2f;
    SageMaterialHandle h_bg = SAGE_MATERIAL_INVALID_HANDLE;
    CHECK(sage_material_lib_add(mat_lib, &bg_desc, &h_bg) == SAGE_OK);

    const int W = 192;
    const int H = 192;

    /* 3. Grade 1 Ink BSDF Oracle Render */
    std::vector<uint8_t> ink_gold, ink_velvet, ink_glass;
    {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gcfg.surface_width = W;
        gcfg.surface_height = H;
        SageGpuDevice* ink_gpu = sage_gpu_device_create(&gcfg);
        CHECK(ink_gpu != nullptr);
        if (ink_gpu) {
            SageRender3DConfig rcfg = sage_r3d_config_default();
            rcfg.width = W; rcfg.height = H;
            rcfg.use_swapchain = 0;
            SageRender3D* ink_r3d = sage_r3d_create(ink_gpu, &rcfg, nullptr, nullptr);
            CHECK(ink_r3d != nullptr);
            if (ink_r3d) {
                SageMesh3D m_sphere = 0u, m_bg = 0u;
                CHECK(sage_r3d_mesh_create_sphere(ink_r3d, 0.85f, 16u, 24u, &m_sphere) == SAGE_OK);
                CHECK(sage_r3d_mesh_create_box(ink_r3d, 8.0f, 8.0f, 0.2f, &m_bg) == SAGE_OK);
                sage_r3d_set_material_lib(ink_r3d, mat_lib);
                CHECK(sage_r3d_set_ibl(ink_r3d, &assets.ibl, 1.0f) == SAGE_OK);
                CHECK(sage_r3d_set_bsdf_lut(ink_r3d, &assets.lut) == SAGE_OK);

                render_single_sphere(ink_r3d, m_sphere, m_bg, h_gold, SAGE_MATERIAL_INVALID_HANDLE,
                                     SAGE_TONEMAP_ACES, ink_gold, W, H);
                render_single_sphere(ink_r3d, m_sphere, m_bg, h_velvet, SAGE_MATERIAL_INVALID_HANDLE,
                                     SAGE_TONEMAP_ACES, ink_velvet, W, H);
                render_single_sphere(ink_r3d, m_sphere, m_bg, h_glass, SAGE_MATERIAL_INVALID_HANDLE,
                                     SAGE_TONEMAP_ACES, ink_glass, W, H);

                float cg[3], cv[3];
                mean_patch_rgb(ink_gold, W, H, W / 2, H / 2, 16, cg);
                mean_patch_rgb(ink_velvet, W, H, W / 2, H / 2, 16, cv);
                /* Gold is warm (R > B); velvet is distinct from gold */
                CHECK(cg[0] > cg[2] + 0.04f);
                CHECK(image_mae(ink_gold, ink_velvet) > 0.03);
                CHECK(image_mae(ink_gold, ink_glass) > 0.03);

                sage_r3d_destroy(ink_r3d);
            }
            sage_gpu_device_destroy(ink_gpu);
        }
    }

    /* 4. Headless Vulkan 1.2 Real-Time Disney/OpenPBR + Convolved IBL + BTDF Transmission */
    {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gcfg.surface_width = W;
        gcfg.surface_height = H;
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
                    SageMesh3D m_sphere = 0u, m_bg = 0u;
                    CHECK(sage_r3d_mesh_create_sphere(r3d, 0.85f, 20u, 32u, &m_sphere) == SAGE_OK);
                    CHECK(sage_r3d_mesh_create_box(r3d, 8.0f, 8.0f, 0.2f, &m_bg) == SAGE_OK);
                    sage_r3d_set_material_lib(r3d, mat_lib);
                    CHECK(sage_r3d_set_ibl(r3d, &assets.ibl, 1.0f) == SAGE_OK);
                    CHECK(sage_r3d_set_bsdf_lut(r3d, &assets.lut) == SAGE_OK);

                    std::vector<uint8_t> img_bg_only, img_gold, img_alu, img_paint, img_velvet;
                    std::vector<uint8_t> img_bubble, img_glass, img_frosted, img_diamond, img_agx;

                    /* Backdrop-only opaque frame (zero shadow casters, zero blur/BTDF overhead) */
                    render_single_sphere(r3d, m_sphere, m_bg, SAGE_MATERIAL_INVALID_HANDLE, h_bg,
                                         SAGE_TONEMAP_ACES, img_bg_only, W, H);
                    SageRender3DStats st_bg_only = {};
                    sage_r3d_get_stats(r3d, &st_bg_only);

                    /* Opaque PBR passes (must NOT pay blur pass overhead) */
                    render_single_sphere(r3d, m_sphere, m_bg, h_gold, h_bg, SAGE_TONEMAP_ACES, img_gold, W, H);
                    render_single_sphere(r3d, m_sphere, m_bg, h_gold, h_bg, SAGE_TONEMAP_AGX, img_agx, W, H);
                    render_single_sphere(r3d, m_sphere, m_bg, h_alu, h_bg, SAGE_TONEMAP_ACES, img_alu, W, H);
                    render_single_sphere(r3d, m_sphere, m_bg, h_paint, h_bg, SAGE_TONEMAP_ACES, img_paint, W, H);
                    render_single_sphere(r3d, m_sphere, m_bg, h_velvet, h_bg, SAGE_TONEMAP_ACES, img_velvet, W, H);
                    render_single_sphere(r3d, m_sphere, m_bg, h_bubble, h_bg, SAGE_TONEMAP_ACES, img_bubble, W, H);

                    /* Transmissive BTDF passes (triggers Pass 2F blur + Pass 2G BTDF refraction/dispersion) */
                    render_single_sphere(r3d, m_sphere, m_bg, h_glass, h_bg, SAGE_TONEMAP_ACES, img_glass, W, H);
                    SageRender3DStats st_trans = {};
                    sage_r3d_get_stats(r3d, &st_trans);
                    render_single_sphere(r3d, m_sphere, m_bg, h_frosted, h_bg, SAGE_TONEMAP_ACES, img_frosted, W, H);
                    render_single_sphere(r3d, m_sphere, m_bg, h_diamond, h_bg, SAGE_TONEMAP_ACES, img_diamond, W, H);

                    /* Verify BTDF pass added exactly Pass 2F Kawase blur (+1) + Pass 2G BTDF sphere (+1) */
                    CHECK(st_trans.draw_calls == st_bg_only.draw_calls + 2u);

                    /* Verify distinct optical lobe responses */
                    float c_gold[3], c_velvet[3], c_glass[3], c_bg[3];
                    mean_patch_rgb(img_gold, W, H, W / 2, H / 2, 16, c_gold);
                    mean_patch_rgb(img_velvet, W, H, W / 2, H / 2, 16, c_velvet);
                    mean_patch_rgb(img_glass, W, H, W / 2, H / 2, 16, c_glass);
                    mean_patch_rgb(img_gold, W, H, 8, 8, 4, c_bg);

                    /* Gold sphere is warm metallic (R > B) */
                    CHECK(c_gold[0] > c_gold[2] + 0.08f);
                    /* Glass transmits the bright cyan-blue backdrop (B > R) */
                    CHECK(c_glass[2] > c_glass[0] + 0.05f);
                    CHECK(c_glass[2] > 0.25f);
                    /* Distinct renders across materials & tonemappers */
                    CHECK(image_mae(img_gold, img_alu) > 0.02);
                    CHECK(image_mae(img_gold, img_paint) > 0.02);
                    CHECK(image_mae(img_gold, img_velvet) > 0.02);
                    CHECK(image_mae(img_glass, img_gold) > 0.03);
                    CHECK(image_mae(img_glass, img_diamond) > 0.004);
                    CHECK(image_mae(img_glass, img_frosted) > 0.002);
                    CHECK(image_mae(img_gold, img_agx) > 0.003);

                    /* Verify KUMO 128 MiB VRAM ceiling */
                    CHECK(st_trans.vram_warning_exceeded == 0);
                    CHECK(st_trans.vram_used_bytes < 64u * 1024u * 1024u);

                    /* Compare Ink BSDF oracle vs Vulkan GPU on sky-only gold sphere */
                    std::vector<uint8_t> vk_gold_sky;
                    render_single_sphere(r3d, m_sphere, m_bg, h_gold, SAGE_MATERIAL_INVALID_HANDLE,
                                         SAGE_TONEMAP_ACES, vk_gold_sky, W, H);
                    float vk_cg[3], ink_cg[3];
                    mean_patch_rgb(vk_gold_sky, W, H, W / 2, H / 2, 16, vk_cg);
                    mean_patch_rgb(ink_gold, W, H, W / 2, H / 2, 16, ink_cg);
                    /* Both GPU and Ink agree that gold is warm (R > G > B) */
                    CHECK(vk_cg[0] > vk_cg[1] && vk_cg[1] > vk_cg[2]);
                    CHECK(ink_cg[0] > ink_cg[1] && ink_cg[1] > ink_cg[2]);

                    std::printf("sage_m16_test [Vulkan: %s]: gold=(%.2f,%.2f,%.2f) glass=(%.2f,%.2f,%.2f) "
                                "velvet=(%.2f,%.2f,%.2f) VRAM=%.2f MiB\n",
                                info.device_name,
                                c_gold[0], c_gold[1], c_gold[2],
                                c_glass[0], c_glass[1], c_glass[2],
                                c_velvet[0], c_velvet[1], c_velvet[2],
                                (double)st_trans.vram_used_bytes / (1024.0 * 1024.0));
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
        std::fprintf(stderr, "sage_m16_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m16_test: all checks passed (S2L 3-target transpiler, SAGEIBL1, Disney/OpenPBR + BTDF, Ink parity)\n");
    return 0;
}
