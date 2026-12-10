/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M24 Integration Test — Baked Probe GI & Local Reflection Probes.
 *
 *   1. L1 SH math: constant-radiance irradiance, directional lobes, shortest-arc
 *      rotation, octahedral encode/decode round trips.
 *   2. SAGEPRB1 volume sampling: trilinear weights, per-probe validity,
 *      octahedral radial-depth visibility, sky/sun/static separation and
 *      time-of-day relighting (scale + sun-frame rotation).
 *   3. Deterministic virtual/physical serialization incl. reflection-probe
 *      sections and malformed-input rejection.
 *   4. CPU bake of an analytic room (skylight, colored surfaces) compared at
 *      day and night against a sage_rt path-traced reference: >= 30 dB on
 *      tonemapped indirect light; relight of the day bake at night reported.
 *   5. Closed-closet wall-leak test: emissive light stays inside; probes across
 *      the wall are rejected by the octahedral depth test.
 *   6. Headless Vulkan: Vulkan Compute bake parity with the CPU reference,
 *      probe GI adds shadowed indirect light with stats, the profile tier gates
 *      it, and a local reflection probe blends over IBL (no ray tracing at
 *      runtime paths).
 *   7. sage_stream: probe bricks attach to resident cells, travel with them and
 *      are evicted; MLO interiors bind probe volumes.
 *   8. Offline `sage_pack_add_probe()`: OBJ scene + spec -> SAGEPAK2 asset ->
 *      SageVfs mount -> SAGE_ASSET_PROBE -> deserialize -> sample.
 */
#include "sage/sage_asset.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"
#include "sage/sage_probe.h"
#include "sage/sage_render3d.h"
#include "sage/sage_rt.h"
#include "sage/sage_sky.h"
#include "sage/sage_stream.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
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

static const float PI_F = 3.14159265358979323846f;

static double psnr_tonemap(const std::vector<float>& a, const std::vector<float>& b) {
    double mse = 0.0;
    size_t n = 0;
    for (size_t i = 0; i + 2 < a.size() && i + 2 < b.size(); i += 4) {
        for (int k = 0; k < 3; ++k) {
            double x = a[i + (size_t)k];
            double y = b[i + (size_t)k];
            x = x / (1.0 + x);
            y = y / (1.0 + y);
            double d = x - y;
            mse += d * d;
            n++;
        }
    }
    mse /= (double)(n ? n : 1u);
    if (mse <= 1e-12) return 99.0;
    return 10.0 * std::log10(1.0 / mse);
}

static double mean_luma(const std::vector<float>& img) {
    double s = 0.0;
    size_t n = 0;
    for (size_t i = 0; i + 3 < img.size(); i += 4) {
        s += 0.2126 * img[i] + 0.7152 * img[i + 1] + 0.0722 * img[i + 2];
        n++;
    }
    return n ? s / (double)n : 0.0;
}

/* ===================================================================== 1 */
static void test_sh_math() {
    float coeffs[4][3] = {};
    float n[3];
    float out[3];
    /* Constant radiance L: l0 = L * Y00 * 4pi, and E(n) = pi * L. */
    const float L = 0.5f;
    for (int k = 0; k < 3; ++k) coeffs[0][k] = L * SAGE_PROBE_SH_Y00 * 4.0f * PI_F;
    for (int d = 0; d < 5; ++d) {
        n[0] = (d == 0) ? 1.0f : -0.3f + 0.15f * (float)d;
        n[1] = (d == 1) ? 1.0f : 0.7f;
        n[2] = (d == 2) ? 1.0f : -0.4f;
        float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        for (int k = 0; k < 3; ++k) n[k] /= len;
        sage_probe_sh_eval_l1(coeffs, n, out);
        CHECK(std::fabs(out[0] - L) < 1e-5f);
        sage_probe_sh_irradiance_l1(coeffs, n, out);
        CHECK(std::fabs(out[0] - PI_F * L) < 1e-4f);
    }

    /* Directional radiance: E(n) follows E1 * l1y * n.y (clamped at zero). */
    std::memset(coeffs, 0, sizeof(coeffs));
    coeffs[1][0] = 1.0f;
    n[0] = 0; n[1] = 1; n[2] = 0;
    sage_probe_sh_irradiance_l1(coeffs, n, out);
    CHECK(std::fabs(out[0] - SAGE_PROBE_SH_E1) < 1e-5f);
    n[1] = -1.0f;
    sage_probe_sh_irradiance_l1(coeffs, n, out);
    CHECK(out[0] == 0.0f);

    /* Rotate an x-lobe (coefficient [3]) into z ([2]); evaluate on the new axis. */
    float rot[4][3];
    const float from[3] = { 1.0f, 0.0f, 0.0f };
    const float to[3] = { 0.0f, 0.0f, 1.0f };
    float before[3], after[3];
    std::memset(coeffs, 0, sizeof(coeffs));
    coeffs[3][0] = 2.0f;
    sage_probe_sh_rotate_l1(coeffs, from, to, rot);
    CHECK(std::fabs(rot[2][0] - 2.0f) < 1e-4f);
    CHECK(std::fabs(rot[3][0]) < 1e-4f);
    sage_probe_sh_eval_l1(coeffs, from, before);
    sage_probe_sh_eval_l1(rot, to, after);
    CHECK(std::fabs(after[0] - before[0]) < 1e-4f);

    /* Antipodal rotation is well defined. */
    const float anti[3] = { -1.0f, 0.0f, 0.0f };
    sage_probe_sh_rotate_l1(coeffs, from, anti, rot);
    sage_probe_sh_eval_l1(rot, anti, after);
    CHECK(std::fabs(after[0] - before[0]) < 1e-3f);

    /* Octahedral encode/decode round trips over both hemispheres. */
    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            for (int z = -1; z <= 1; ++z) {
                float d[3] = { (float)x, (float)y * 0.7f, (float)z };
                float uv[2], back[3];
                float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                if (len < 1e-3f) continue;
                for (int k = 0; k < 3; ++k) d[k] /= len;
                sage_probe_oct_encode(d, uv);
                CHECK(uv[0] >= 0.0f && uv[0] <= 1.0f && uv[1] >= 0.0f && uv[1] <= 1.0f);
                sage_probe_oct_decode(uv[0], uv[1], back);
                float dot = d[0] * back[0] + d[1] * back[1] + d[2] * back[2];
                CHECK(dot > 0.999f);
            }
        }
    }
}

/* ===================================================================== 2 */
static void fill_probe_constant(SageProbeVolume* vol, uint32_t x, uint32_t y, uint32_t z,
                                const float sky_rad[3], const float sun_coeff_y[3],
                                const float static_rad[3], int valid,
                                float depth_mean, float depth_var) {
    float sky[4][3] = {};
    float sun[4][3] = {};
    float st[4][3] = {};
    for (int k = 0; k < 3; ++k) {
        sky[0][k] = sky_rad[k] * SAGE_PROBE_SH_Y00 * 4.0f * PI_F;
        sun[1][k] = sun_coeff_y[k];
        st[0][k] = static_rad[k] * SAGE_PROBE_SH_Y00 * 4.0f * PI_F;
    }
    uint32_t oct = sage_probe_volume_header(vol)->oct_depth;
    std::vector<float> depth((size_t)oct * oct * 2u);
    for (uint32_t t = 0; t < oct * oct; ++t) {
        depth[t * 2u] = depth_mean;
        depth[t * 2u + 1u] = depth_mean * depth_mean + depth_var;
    }
    CHECK(sage_probe_volume_set_probe(vol, x, y, z, sky, sun, st, depth.data(), valid, 1.0f) == SAGE_OK);
}

static void test_volume_sampling() {
    SageProbeVolume* vol = nullptr;
    float origin[3] = { 0.0f, 0.0f, 0.0f };
    float spacing[3] = { 1.0f, 1.0f, 1.0f };
    CHECK(sage_probe_volume_create(3, 3, 3, 8, origin, spacing, nullptr, &vol) == SAGE_OK);
    CHECK(vol != nullptr);
    if (!vol) return;
    const float sky_rad[3] = { 0.3f, 0.4f, 0.5f };
    const float sun_y[3] = { 0.2f, 0.1f, 0.05f };
    const float st_rad[3] = { 0.1f, 0.05f, 0.0f };
    for (uint32_t z = 0; z < 3u; ++z) {
        for (uint32_t y = 0; y < 3u; ++y) {
            for (uint32_t x = 0; x < 3u; ++x) {
                fill_probe_constant(vol, x, y, z, sky_rad, sun_y, st_rad, 1, 10.0f, 0.0f);
            }
        }
    }
    float ref_sky[3] = { 0.5f, 0.5f, 0.5f };
    float ref_sun[3] = { 1.0f, 1.0f, 1.0f };
    float sun_dir[3] = { 0.0f, 1.0f, 0.0f };
    CHECK(sage_probe_volume_set_lighting_reference(vol, ref_sky, ref_sky, sun_dir, ref_sun, 1.0f) == SAGE_OK);

    float pos[3] = { 1.0f, 1.0f, 1.0f };
    float n[3] = { 0.0f, 1.0f, 0.0f };
    SageProbeIrradiance irr;
    CHECK(sage_probe_volume_sample(vol, pos, n, &irr) == SAGE_OK);
    CHECK(std::fabs(irr.sky[0] - PI_F * sky_rad[0]) < 1e-3f);
    CHECK(std::fabs(irr.sun[0] - SAGE_PROBE_SH_E1 * sun_y[0] * n[1]) < 1e-4f);
    CHECK(std::fabs(irr.static_term[0] - PI_F * st_rad[0]) < 1e-3f);
    CHECK(std::fabs(irr.total[0] - (irr.sky[0] + irr.sun[0] + irr.static_term[0])) < 1e-5f);

    /* Trilinear midpoint equals the uniform constant. */
    float mid[3] = { 0.5f, 1.5f, 0.5f };
    CHECK(sage_probe_volume_sample(vol, mid, n, &irr) == SAGE_OK);
    CHECK(std::fabs(irr.sky[1] - PI_F * sky_rad[1]) < 1e-3f);

    /* Relight: stronger sky doubles the sky term; per-channel sun scaling. */
    float sky2[3] = { 1.0f, 1.0f, 1.0f };
    float sun2[3] = { 0.0f, 2.0f, 0.0f };
    CHECK(sage_probe_volume_sample_relit(vol, pos, n, sun_dir, sun2, 1.0f, sky2, sky2, &irr) == SAGE_OK);
    CHECK(std::fabs(irr.sky[0] - 2.0f * PI_F * sky_rad[0]) < 2e-3f);
    CHECK(std::fabs(irr.sun[1] - 2.0f * SAGE_PROBE_SH_E1 * sun_y[1]) < 2e-4f);
    CHECK(irr.sun[0] < 1e-6f && irr.sun[2] < 1e-6f);

    /* Rotated sun: a +Y lobe evaluated on +X after relighting equals the
     * original +Y evaluation. */
    float sun_x[3] = { 1.0f, 0.0f, 0.0f };
    float nx[3] = { 1.0f, 0.0f, 0.0f };
    SageProbeIrradiance rot_irr;
    float white[3] = { 1.0f, 1.0f, 1.0f };
    CHECK(sage_probe_volume_sample_relit(vol, pos, nx, sun_x, white, 1.0f, ref_sky, ref_sky, &rot_irr) == SAGE_OK);
    CHECK(std::fabs(rot_irr.sun[0] - SAGE_PROBE_SH_E1 * sun_y[0]) < 2e-4f);

    /* Validity: invalidate the whole grid -> NOT_FOUND; outside -> NOT_FOUND. */
    for (uint32_t p = 0; p < 27u; ++p) {
        uint32_t x = p % 3u, y = (p / 3u) % 3u, z = p / 9u;
        fill_probe_constant(vol, x, y, z, sky_rad, sun_y, st_rad, 0, 10.0f, 0.0f);
    }
    CHECK(sage_probe_volume_sample(vol, pos, n, &irr) == SAGE_ERR_NOT_FOUND);
    float far_pos[3] = { 50.0f, 1.0f, 1.0f };
    CHECK(sage_probe_volume_sample(vol, far_pos, n, &irr) == SAGE_ERR_NOT_FOUND);

    /* Visibility: a wall at 1 m in +X rejects a point 5 m away. */
    for (uint32_t p = 0; p < 27u; ++p) {
        uint32_t x = p % 3u, y = (p / 3u) % 3u, z = p / 9u;
        fill_probe_constant(vol, x, y, z, sky_rad, sun_y, st_rad, 1, 10.0f, 0.0f);
    }
    {
        uint32_t oct = sage_probe_volume_header(vol)->oct_depth;
        std::vector<float> depth((size_t)oct * oct * 2u, 0.0f);
        for (uint32_t t = 0; t < oct * oct; ++t) {
            depth[t * 2u] = 10.0f;
            depth[t * 2u + 1u] = 100.0f;
        }
        /* Locate the octahedral texel for +X and set a 1 m wall. */
        float uv[2];
        float dir[3] = { 1.0f, 0.0f, 0.0f };
        sage_probe_oct_encode(dir, uv);
        uint32_t tx = (uint32_t)std::min((float)(oct - 1u), std::floor(uv[0] * (float)oct));
        uint32_t ty = (uint32_t)std::min((float)(oct - 1u), std::floor(uv[1] * (float)oct));
        depth[((size_t)ty * oct + tx) * 2u] = 1.0f;
        depth[((size_t)ty * oct + tx) * 2u + 1u] = 1.0f;
        float sky[4][3] = {}, sun[4][3] = {}, st[4][3] = {};
        sky[0][0] = 1.0f;
        CHECK(sage_probe_volume_set_probe(vol, 1, 1, 1, sky, sun, st, depth.data(), 1, 1.0f) == SAGE_OK);
        uint32_t idx = 1u + 3u * (1u + 3u * 1u);
        float beyond[3] = { 6.0f, 1.0f, 1.0f };
        float clear[3] = { 1.4f, 1.0f, 1.0f };
        float vis_far = sage_probe_volume_visibility(vol, idx, beyond, dir);
        float vis_near = sage_probe_volume_visibility(vol, idx, clear, dir);
        CHECK(vis_far < 0.01f);
        CHECK(vis_near > 0.99f);
    }

    sage_probe_volume_destroy(vol);
}

/* ===================================================================== 3 */
static SageReflectionProbe make_synthetic_reflection() {
    SageReflectionProbe rp;
    std::memset(&rp, 0, sizeof(rp));
    rp.allocator = sage_allocator_default();
    rp.box_min[0] = -5.0f; rp.box_min[1] = -1.0f; rp.box_min[2] = -5.0f;
    rp.box_max[0] = 5.0f;  rp.box_max[1] = 5.0f;  rp.box_max[2] = 5.0f;
    rp.capture_position[0] = 0.0f; rp.capture_position[1] = 1.0f; rp.capture_position[2] = 0.0f;
    rp.intensity = 2.0f;
    rp.irr_width = 2; rp.irr_height = 1;
    rp.irr_bytes = (size_t)2u * 1u * 4u * sizeof(uint16_t);
    rp.irr_rgba16f = (uint16_t*)sage_alloc(&rp.allocator, rp.irr_bytes);
    for (size_t i = 0; i < rp.irr_bytes / sizeof(uint16_t); ++i) rp.irr_rgba16f[i] = sage_f32_to_f16(0.25f);
    rp.rad_width = 2; rp.rad_height = 1; rp.rad_mip_count = 1;
    rp.rad_mips[0].width = 2;
    rp.rad_mips[0].height = 1;
    rp.rad_mips[0].data_offset = 0;
    rp.rad_mips[0].data_size = 2u * 1u * 4u * 2u;
    rp.rad_mips[0].roughness = 0.0f;
    rp.rad_bytes = rp.rad_mips[0].data_size;
    rp.rad_data = (uint8_t*)sage_alloc(&rp.allocator, rp.rad_bytes);
    for (size_t i = 0; i < rp.rad_bytes / sizeof(uint16_t); ++i) {
        ((uint16_t*)rp.rad_data)[i] = sage_f32_to_f16(0.5f);
    }
    return rp;
}

static void test_serialization() {
    SageProbeVolume* vol = nullptr;
    float origin[3] = { -1.0f, 0.0f, -1.0f };
    float spacing[3] = { 0.5f, 0.7f, 0.9f };
    CHECK(sage_probe_volume_create(4, 2, 3, 8, origin, spacing, nullptr, &vol) == SAGE_OK);
    if (!vol) return;
    for (uint32_t p = 0; p < 24u; ++p) {
        uint32_t x = p % 4u, y = (p / 4u) % 2u, z = p / 8u;
        float sky[4][3], sun[4][3], st[4][3];
        for (uint32_t c = 0; c < 4u; ++c) {
            for (int k = 0; k < 3; ++k) {
                sky[c][k] = 0.01f * (float)(p + c + (uint32_t)k);
                sun[c][k] = 0.02f * (float)(c + 1u) - 0.005f * (float)k;
                st[c][k] = 0.003f * (float)(p + 2u * c);
            }
        }
        uint32_t oct = 8;
        std::vector<float> depth((size_t)oct * oct * 2u);
        for (uint32_t t = 0; t < oct * oct * 2u; ++t) depth[t] = 0.1f + 0.001f * (float)(p + t);
        CHECK(sage_probe_volume_set_probe(vol, x, y, z, sky, sun, st, depth.data(),
                                          (p % 5u) != 0u ? 1 : 0, 0.75f) == SAGE_OK);
    }
    float zref[3] = { 0.4f, 0.5f, 0.6f }, href[3] = { 0.7f, 0.8f, 0.9f };
    float sref[3] = { 0.9f, 0.85f, 0.7f }, sdir[3] = { 0.3f, 0.9f, 0.2f };
    CHECK(sage_probe_volume_set_lighting_reference(vol, zref, href, sdir, sref, 1.5f) == SAGE_OK);
    SageReflectionProbe rp = make_synthetic_reflection();
    CHECK(sage_probe_volume_add_reflection(vol, &rp) == SAGE_OK);
    float ref_dir[3] = { 1.0f, 0.0f, 0.0f };
    float ref_rgb[3] = { 0, 0, 0 };
    float cam[3] = { 0.0f, 1.0f, 0.0f };
    CHECK(sage_reflection_probe_sample(&rp, cam, ref_dir, 0.0f, ref_rgb) == SAGE_OK);
    CHECK(std::fabs(ref_rgb[0] - 1.0f) < 1e-3f);

    uint8_t* virt = nullptr;
    uint8_t* phys = nullptr;
    size_t vsize = 0, psize = 0;
    CHECK(sage_probe_volume_serialize(vol, nullptr, &virt, &vsize, &phys, &psize) == SAGE_OK);
    CHECK(virt && phys && vsize > sizeof(SageProbeVolumeHeader) && psize > 0u);

    SageProbeVolume* back = nullptr;
    CHECK(sage_probe_volume_deserialize(virt, vsize, phys, psize, nullptr, &back) == SAGE_OK);
    CHECK(back != nullptr);
    if (back) {
        CHECK(back->header.dim_x == 4u && back->header.dim_y == 2u && back->header.dim_z == 3u);
        CHECK(back->header.oct_depth == 8u);
        CHECK(back->reflection_count == 1u);
        CHECK(back->header.valid_count == vol->header.valid_count);
        CHECK(std::fabs(back->header.origin[0] - origin[0]) < 1e-6f);
        CHECK(std::fabs(back->header.spacing[2] - spacing[2]) < 1e-6f);
        CHECK(std::fabs(back->header.bake_sun_intensity - 1.5f) < 1e-6f);
        for (size_t i = 0; i < (size_t)24u * 36u; ++i) {
            float a = vol->sh[i], b = back->sh[i];
            CHECK(std::fabs(a - b) <= 1e-2f * std::max(1.0f, std::fabs(a)) + 1e-4f);
        }
        for (size_t i = 0; i < (size_t)24u * 64u * 2u; ++i) {
            float a = vol->depth[i], b = back->depth[i];
            CHECK(std::fabs(a - b) <= 2e-2f * std::max(1.0f, std::fabs(a)) + 1e-4f);
        }
        float back_rgb[3];
        CHECK(sage_reflection_probe_sample(&back->reflections[0], cam, ref_dir, 0.0f, back_rgb) == SAGE_OK);
        CHECK(std::fabs(back_rgb[0] - ref_rgb[0]) < 1e-3f);
        sage_probe_volume_destroy(back);
    }
    sage_reflection_probe_free(&rp);

    /* Corrupt magic / truncated payloads are rejected. */
    SageProbeVolume* bad = nullptr;
    virt[0] = 'X';
    CHECK(sage_probe_volume_deserialize(virt, vsize, phys, psize, nullptr, &bad) == SAGE_ERR_ARGUMENT);
    CHECK(bad == nullptr);
    virt[0] = 'S';
    CHECK(sage_probe_volume_deserialize(virt, vsize, phys, psize / 2u, nullptr, &bad) == SAGE_ERR_ARGUMENT);
    CHECK(sage_probe_volume_deserialize(virt, sizeof(SageProbeVolumeHeader) / 2u, phys, psize, nullptr, &bad) == SAGE_ERR_ARGUMENT);
    sage_free(nullptr, virt);
    sage_free(nullptr, phys);
    sage_probe_volume_destroy(vol);
}

/* ===================================================================== 4-5 */
struct RoomScene {
    SageMaterialLib* lib = nullptr;
    SageRtScene* scene = nullptr;
};

static SageMaterialHandle add_diffuse(SageMaterialLib* lib, const char* name,
                                      float r, float g, float b, float emission) {
    SageMaterialDesc m = sage_material_desc_default();
    std::snprintf(m.name, sizeof(m.name), "%s", name);
    m.base_color[0] = r;
    m.base_color[1] = g;
    m.base_color[2] = b;
    m.base_weight = 1.0f;
    m.metallic = 0.0f;
    m.roughness = 0.9f;
    m.ior = 1.0f;
    m.specular_ior_level = 0.0f;
    if (emission > 0.0f) {
        m.emissive_color[0] = r;
        m.emissive_color[1] = g;
        m.emissive_color[2] = b;
        m.emissive_strength = emission;
    }
    SageMaterialHandle h = 0;
    CHECK(sage_material_lib_add(lib, &m, &h) == SAGE_OK);
    return h;
}

static void add_box(SageRtScene* scene, float x0, float y0, float z0,
                    float x1, float y1, float z1, SageMaterialHandle mat) {
    float mn[3] = { x0, y0, z0 };
    float mx[3] = { x1, y1, z1 };
    CHECK(sage_rt_scene_add_box_mat(scene, mn, mx, mat) == SAGE_OK);
}

static RoomScene build_room_scene() {
    RoomScene rs;
    rs.lib = sage_material_lib_create(nullptr, nullptr);
    rs.scene = sage_rt_scene_create(256, nullptr);
    CHECK(rs.lib && rs.scene);
    if (!rs.lib || !rs.scene) return rs;
    CHECK(sage_rt_scene_set_material_lib(rs.scene, rs.lib) == SAGE_OK);
    SageMaterialHandle floor = add_diffuse(rs.lib, "room_floor", 0.55f, 0.50f, 0.45f, 0.0f);
    SageMaterialHandle wall = add_diffuse(rs.lib, "room_wall", 0.80f, 0.79f, 0.76f, 0.0f);
    SageMaterialHandle ceil = add_diffuse(rs.lib, "room_ceil", 0.75f, 0.75f, 0.78f, 0.0f);
    SageMaterialHandle red = add_diffuse(rs.lib, "room_red", 0.75f, 0.18f, 0.12f, 0.0f);
    SageMaterialHandle green = add_diffuse(rs.lib, "room_green", 0.15f, 0.55f, 0.20f, 0.0f);
    SageMaterialHandle gold = add_diffuse(rs.lib, "room_gold", 0.80f, 0.62f, 0.22f, 0.0f);

    add_box(rs.scene, -2.1f, -0.10f, -2.1f, 2.1f, 0.0f, 2.1f, floor);
    add_box(rs.scene, -2.1f, 0.0f, -2.1f, -2.0f, 2.6f, 2.1f, red);
    add_box(rs.scene, 2.0f, 0.0f, -2.1f, 2.1f, 2.6f, 2.1f, green);
    add_box(rs.scene, -2.0f, 0.0f, -2.1f, 2.0f, 2.6f, -2.0f, wall);
    add_box(rs.scene, -2.0f, 0.0f, 2.0f, 2.0f, 2.6f, 2.1f, wall);
    /* Ceiling with a 1.2 x 1.2 m skylight over the centre. */
    add_box(rs.scene, -2.0f, 2.6f, -2.0f, 2.0f, 2.7f, -0.6f, ceil);
    add_box(rs.scene, -2.0f, 2.6f, 0.6f, 2.0f, 2.7f, 2.0f, ceil);
    add_box(rs.scene, -2.0f, 2.6f, -0.6f, -0.6f, 2.7f, 0.6f, ceil);
    add_box(rs.scene, 0.6f, 2.6f, -0.6f, 2.0f, 2.7f, 0.6f, ceil);
    /* Pedestal + gold object create indirect variation. */
    add_box(rs.scene, -0.45f, 0.0f, -0.45f, 0.45f, 0.55f, 0.45f, wall);
    add_box(rs.scene, -0.22f, 0.55f, -0.22f, 0.22f, 1.05f, 0.22f, gold);
    CHECK(sage_rt_scene_build(rs.scene) == SAGE_OK);
    return rs;
}

static void destroy_room_scene(RoomScene* rs) {
    if (!rs) return;
    if (rs->scene) sage_rt_scene_destroy(rs->scene);
    if (rs->lib) sage_material_lib_destroy(rs->lib);
    rs->scene = nullptr;
    rs->lib = nullptr;
}

struct Lighting {
    float sun_dir_to[3];
    float sun_rgb[3];
    float sky_zenith[3];
    float sky_horizon[3];
};

static Lighting day_lighting() {
    Lighting L;
    L.sun_dir_to[0] = 0.25f; L.sun_dir_to[1] = 0.88f; L.sun_dir_to[2] = 0.35f;
    float len = std::sqrt(L.sun_dir_to[0] * L.sun_dir_to[0] + L.sun_dir_to[1] * L.sun_dir_to[1] +
                          L.sun_dir_to[2] * L.sun_dir_to[2]);
    for (int k = 0; k < 3; ++k) L.sun_dir_to[k] /= len;
    L.sun_rgb[0] = 2.2f; L.sun_rgb[1] = 2.05f; L.sun_rgb[2] = 1.75f;
    L.sky_zenith[0] = 0.28f; L.sky_zenith[1] = 0.48f; L.sky_zenith[2] = 0.90f;
    L.sky_horizon[0] = 0.70f; L.sky_horizon[1] = 0.78f; L.sky_horizon[2] = 0.90f;
    return L;
}

static Lighting night_lighting() {
    Lighting L;
    L.sun_dir_to[0] = -0.45f; L.sun_dir_to[1] = 0.55f; L.sun_dir_to[2] = -0.30f;
    float len = std::sqrt(L.sun_dir_to[0] * L.sun_dir_to[0] + L.sun_dir_to[1] * L.sun_dir_to[1] +
                          L.sun_dir_to[2] * L.sun_dir_to[2]);
    for (int k = 0; k < 3; ++k) L.sun_dir_to[k] /= len;
    L.sun_rgb[0] = 0.45f; L.sun_rgb[1] = 0.55f; L.sun_rgb[2] = 0.95f;
    L.sky_zenith[0] = 0.060f; L.sky_zenith[1] = 0.080f; L.sky_zenith[2] = 0.160f;
    L.sky_horizon[0] = 0.120f; L.sky_horizon[1] = 0.150f; L.sky_horizon[2] = 0.260f;
    return L;
}

static SageProbeBakeConfig room_bake_config(const Lighting& L) {
    SageProbeBakeConfig c = sage_probe_bake_config_default();
    c.bounds_min[0] = -1.98f; c.bounds_min[1] = 0.01f; c.bounds_min[2] = -1.98f;
    c.bounds_max[0] = 1.98f;  c.bounds_max[1] = 2.59f; c.bounds_max[2] = 1.98f;
    c.dim_x = 6u; c.dim_y = 4u; c.dim_z = 6u;
    c.oct_depth = 8u;
    c.face_resolution = 8u;
    c.samples_per_pixel = 64u;
    c.max_bounces = 4u;
    c.depth_rays = 4u;
    c.sun_intensity = 1.0f;
    std::memcpy(c.sun_direction, L.sun_dir_to, sizeof(c.sun_direction));
    std::memcpy(c.sun_color, L.sun_rgb, sizeof(c.sun_color));
    std::memcpy(c.sky_zenith, L.sky_zenith, sizeof(c.sky_zenith));
    std::memcpy(c.sky_horizon, L.sky_horizon, sizeof(c.sky_horizon));
    c.probe_clearance = 0.12f;
    return c;
}

struct Camera {
    float pos[3];
    float fwd[3];
    float right[3];
    float up[3];
    float tan_half;
    int w, h;
};

static Camera room_camera(int w, int h) {
    Camera c;
    c.pos[0] = 1.65f; c.pos[1] = 1.55f; c.pos[2] = 1.65f;
    const float target[3] = { -0.75f, 0.85f, -0.9f };
    float f[3] = { target[0] - c.pos[0], target[1] - c.pos[1], target[2] - c.pos[2] };
    float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    for (int k = 0; k < 3; ++k) c.fwd[k] = f[k] / fl;
    const float world_up[3] = { 0.0f, 1.0f, 0.0f };
    c.right[0] = c.fwd[1] * world_up[2] - c.fwd[2] * world_up[1];
    c.right[1] = c.fwd[2] * world_up[0] - c.fwd[0] * world_up[2];
    c.right[2] = c.fwd[0] * world_up[1] - c.fwd[1] * world_up[0];
    float rl = std::sqrt(c.right[0] * c.right[0] + c.right[1] * c.right[1] + c.right[2] * c.right[2]);
    for (int k = 0; k < 3; ++k) c.right[k] /= rl;
    c.up[0] = c.right[1] * c.fwd[2] - c.right[2] * c.fwd[1];
    c.up[1] = c.right[2] * c.fwd[0] - c.right[0] * c.fwd[2];
    c.up[2] = c.right[0] * c.fwd[1] - c.right[1] * c.fwd[0];
    c.tan_half = std::tan(0.5f * 60.0f * PI_F / 180.0f);
    c.w = w;
    c.h = h;
    return c;
}

static void camera_ray(const Camera& c, int x, int y, float out[3]) {
    float ndc_x = 2.0f * (((float)x + 0.5f) / (float)c.w) - 1.0f;
    float ndc_y = 1.0f - 2.0f * (((float)y + 0.5f) / (float)c.h);
    float aspect = (float)c.w / (float)c.h;
    for (int k = 0; k < 3; ++k) {
        out[k] = c.fwd[k] + c.right[k] * (ndc_x * aspect * c.tan_half) + c.up[k] * (ndc_y * c.tan_half);
    }
    float len = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    for (int k = 0; k < 3; ++k) out[k] /= len;
}

static void eval_sky_simple(const Lighting& L, const float d[3], float out[3]) {
    float t = std::max(0.0f, std::min(1.0f, d[1] * 0.5f + 0.5f));
    for (int k = 0; k < 3; ++k) {
        out[k] = L.sky_horizon[k] + (L.sky_zenith[k] - L.sky_horizon[k]) * t;
    }
    float sd = std::max(0.0f, d[0] * L.sun_dir_to[0] + d[1] * L.sun_dir_to[1] + d[2] * L.sun_dir_to[2]);
    float halo = std::pow(sd, 64.0f) * 2.5f;
    for (int k = 0; k < 3; ++k) out[k] += L.sun_rgb[k] * halo;
}

static void trace_reference(const RoomScene& rs, const Lighting& L, const Camera& cam,
                            std::vector<float>& out) {
    SageRtConfig cfg = sage_rt_config_default();
    cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    cfg.width = (uint32_t)cam.w;
    cfg.height = (uint32_t)cam.h;
    SageRayTracer* rt = sage_rt_create(&cfg, nullptr);
    CHECK(rt != nullptr);
    if (!rt) return;
    SageRtFrameBuffers bufs;
    std::memset(&bufs, 0, sizeof(bufs));
    CHECK(sage_rt_buffers_alloc((uint32_t)cam.w, (uint32_t)cam.h, nullptr, &bufs) == SAGE_OK);
    SageRtFrameParams p;
    std::memset(&p, 0, sizeof(p));
    std::memcpy(p.cam_pos, cam.pos, sizeof(float) * 3u);
    std::memcpy(p.cam_forward, cam.fwd, sizeof(float) * 3u);
    std::memcpy(p.cam_right, cam.right, sizeof(float) * 3u);
    std::memcpy(p.cam_up, cam.up, sizeof(float) * 3u);
    p.fov_y_rad = 2.0f * std::atan(cam.tan_half);
    std::memcpy(p.sun_dir, L.sun_dir_to, sizeof(float) * 3u);
    std::memcpy(p.sun_color, L.sun_rgb, sizeof(float) * 3u);
    std::memcpy(p.sky_zenith, L.sky_zenith, sizeof(float) * 3u);
    std::memcpy(p.sky_horizon, L.sky_horizon, sizeof(float) * 3u);
    p.frame_index = 1u;
    p.enable_ssr = 0;
    p.enable_sdf_gi = 0;
    p.sparse_quarter = 0;
    p.samples_per_pixel = 192u;
    p.max_bounces = 4u;
    p.enable_random_walk_sss = -1;
    p.enable_dispersion = -1;
    CHECK(sage_rt_trace_frame(rt, rs.scene, &p, &bufs) == SAGE_OK);
    out.assign(bufs.noisy_radiance_rgba, bufs.noisy_radiance_rgba + (size_t)cam.w * cam.h * 4u);
    sage_rt_buffers_free(&bufs, nullptr);
    sage_rt_destroy(rt);
}

static bool trace_primary(const RoomScene& rs, const Camera& cam, int x, int y,
                          float out_dir[3], SageRtHit* out_hit) {
    camera_ray(cam, x, y, out_dir);
    return sage_rt_scene_trace_ray(rs.scene, cam.pos, out_dir, 1e-3f, 100.0f, out_hit) != 0;
}

static void render_probe_image(const RoomScene& rs, const SageProbeVolume* vol,
                               const Lighting& L, const Camera& cam,
                               int use_relit, std::vector<float>& out) {
    out.assign((size_t)cam.w * cam.h * 4u, 0.0f);
    for (int y = 0; y < cam.h; ++y) {
        for (int x = 0; x < cam.w; ++x) {
            float dir[3];
            SageRtHit hit;
            float* px = out.data() + ((size_t)y * cam.w + x) * 4u;
            px[3] = 1.0f;
            if (!trace_primary(rs, cam, x, y, dir, &hit)) {
                eval_sky_simple(L, dir, px);
                continue;
            }
            float n[3] = { hit.normal[0], hit.normal[1], hit.normal[2] };
            if (n[0] * dir[0] + n[1] * dir[1] + n[2] * dir[2] > 0.0f) {
                n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2];
            }
            float ndl = n[0] * L.sun_dir_to[0] + n[1] * L.sun_dir_to[1] + n[2] * L.sun_dir_to[2];
            float vis = 0.0f;
            if (ndl > 0.001f) {
                float so[3] = {
                    hit.position[0] + n[0] * 0.01f,
                    hit.position[1] + n[1] * 0.01f,
                    hit.position[2] + n[2] * 0.01f
                };
                SageRtHit sh;
                vis = sage_rt_scene_trace_ray(rs.scene, so, L.sun_dir_to, 0.008f, 80.0f, &sh) ? 0.0f : 1.0f;
            }
            float probe_pos[3] = {
                hit.position[0] + n[0] * 0.06f,
                hit.position[1] + n[1] * 0.06f,
                hit.position[2] + n[2] * 0.06f
            };
            SageProbeIrradiance irr;
            std::memset(&irr, 0, sizeof(irr));
            SageResult sr;
            if (use_relit) {
                sr = sage_probe_volume_sample_relit(vol, probe_pos, n, L.sun_dir_to, L.sun_rgb, 1.0f,
                                                    L.sky_zenith, L.sky_horizon, &irr);
            } else {
                sr = sage_probe_volume_sample(vol, probe_pos, n, &irr);
            }
            for (int k = 0; k < 3; ++k) {
                float direct = hit.albedo[k] * (1.0f / PI_F) * L.sun_rgb[k] * ndl * vis;
                float indirect = 0.0f;
                if (sr == SAGE_OK) indirect = hit.albedo[k] * (1.0f / PI_F) * irr.total[k];
                px[k] = direct + indirect + hit.emissive[k];
            }
        }
    }
}

static void test_bake_and_reference() {
    RoomScene rs = build_room_scene();
    if (!rs.scene) return;
    const int W = 96, H = 72;
    Camera cam = room_camera(W, H);

    /* ---- Day ---- */
    Lighting day = day_lighting();
    SageProbeBakeConfig dcfg = room_bake_config(day);
    SageProbeBakeStats stats = {};
    SageProbeVolume* day_vol = nullptr;
    SageResult br = sage_probe_bake_volume(rs.scene, &dcfg, nullptr, &day_vol, &stats);
    CHECK(br == SAGE_OK);
    CHECK(day_vol != nullptr);
    CHECK(stats.probes_valid > (uint32_t)(day_vol ? day_vol->header.probe_count * 3u / 4u : 0u));
    std::printf("[m24] day bake: %u/%u valid probes, %.2f M face rays\n",
                stats.probes_valid, stats.probes_total, (double)stats.face_rays * 1e-6);

    std::vector<float> day_ref;
    trace_reference(rs, day, cam, day_ref);
    std::vector<float> day_probe;
    if (day_vol) render_probe_image(rs, day_vol, day, cam, 0, day_probe);
    if (day_vol) {
        float sp[3] = { 0.0f, 1.1f, 0.0f };
        float sn[3] = { 0.0f, 1.0f, 0.0f };
        SageProbeIrradiance sdiag;
        if (sage_probe_volume_sample(day_vol, sp, sn, &sdiag) == SAGE_OK) {
            std::printf("[m24] day probe sample @centre: sky %.3f sun %.3f static %.3f total %.3f\n",
                        sdiag.sky[0], sdiag.sun[0], sdiag.static_term[0], sdiag.total[0]);
        }
    }
    double day_psnr = psnr_tonemap(day_probe, day_ref);
    std::printf("[m24] day: probe GI vs path-traced reference %.2f dB (probe luma %.5f, reference luma %.5f)\n",
                day_psnr, mean_luma(day_probe), mean_luma(day_ref));
    CHECK(day_psnr >= 30.0);

    /* ---- Night, independently baked ---- */
    Lighting night = night_lighting();
    SageProbeBakeConfig ncfg = room_bake_config(night);
    SageProbeVolume* night_vol = nullptr;
    SageProbeBakeStats nstats = {};
    CHECK(sage_probe_bake_volume(rs.scene, &ncfg, nullptr, &night_vol, &nstats) == SAGE_OK);
    std::vector<float> night_ref;
    trace_reference(rs, night, cam, night_ref);
    std::vector<float> night_probe;
    if (night_vol) render_probe_image(rs, night_vol, night, cam, 0, night_probe);
    double night_psnr = psnr_tonemap(night_probe, night_ref);
    std::printf("[m24] night: probe GI vs path-traced reference %.2f dB\n", night_psnr);
    CHECK(night_psnr >= 30.0);

    /* ---- Time-of-day relight: the day bake under night lighting ---- */
    std::vector<float> relit_img;
    if (day_vol) render_probe_image(rs, day_vol, night, cam, 1, relit_img);
    double relit_psnr = psnr_tonemap(relit_img, night_ref);
    double day_luma = mean_luma(day_probe);
    double relit_luma = mean_luma(relit_img);
    double night_luma = mean_luma(night_ref);
    std::printf("[m24] night relight of the day bake: %.2f dB (day luma %.4f -> relit %.4f, reference %.4f)\n",
                relit_psnr, day_luma, relit_luma, night_luma);
    CHECK(relit_psnr >= 20.0);
    CHECK(relit_luma < day_luma * 0.5);
    CHECK(relit_luma > night_luma * 0.2 && relit_luma < night_luma * 5.0);

    /* ---- The baked tier has no ray-tracing dependency at runtime ---- */
    destroy_room_scene(&rs);
    if (day_vol) {
        float p[3] = { 0.0f, 1.0f, 0.0f };
        float n[3] = { 0.0f, 1.0f, 0.0f };
        SageProbeIrradiance irr;
        CHECK(sage_probe_volume_sample_relit(day_vol, p, n, night.sun_dir_to, night.sun_rgb, 1.0f,
                                             night.sky_zenith, night.sky_horizon, &irr) == SAGE_OK);
        CHECK(irr.total[0] >= 0.0f);
    }
    sage_probe_volume_destroy(day_vol);
    sage_probe_volume_destroy(night_vol);
}

static void test_wall_leak() {
    RoomScene rs;
    rs.lib = sage_material_lib_create(nullptr, nullptr);
    rs.scene = sage_rt_scene_create(128, nullptr);
    CHECK(rs.lib && rs.scene);
    if (!rs.lib || !rs.scene) return;
    CHECK(sage_rt_scene_set_material_lib(rs.scene, rs.lib) == SAGE_OK);
    SageMaterialHandle wall = add_diffuse(rs.lib, "closet_wall", 0.8f, 0.8f, 0.8f, 0.0f);
    SageMaterialHandle lamp = add_diffuse(rs.lib, "closet_lamp", 1.0f, 0.9f, 0.7f, 12.0f);
    /* Closed 1.6 m closet at x in [2.4, 4.0], y in [0, 1.8], z in [-0.8, 0.8]. */
    add_box(rs.scene, 2.4f, 0.0f, -0.8f, 4.0f, 0.1f, 0.8f, wall);      /* floor */
    add_box(rs.scene, 2.4f, 1.7f, -0.8f, 4.0f, 1.8f, 0.8f, wall);      /* ceiling */
    add_box(rs.scene, 2.3f, 0.0f, -0.8f, 2.4f, 1.8f, 0.8f, wall);      /* near wall */
    add_box(rs.scene, 4.0f, 0.0f, -0.8f, 4.1f, 1.8f, 0.8f, wall);      /* far wall */
    add_box(rs.scene, 2.4f, 0.0f, -0.9f, 4.0f, 1.8f, -0.8f, wall);     /* side */
    add_box(rs.scene, 2.4f, 0.0f, 0.8f, 4.0f, 1.8f, 0.9f, wall);       /* side */
    add_box(rs.scene, 3.0f, 0.4f, -0.2f, 3.4f, 0.8f, 0.2f, lamp);
    CHECK(sage_rt_scene_build(rs.scene) == SAGE_OK);

    SageProbeBakeConfig cfg = sage_probe_bake_config_default();
    cfg.bounds_min[0] = 1.4f; cfg.bounds_min[1] = 0.2f; cfg.bounds_min[2] = -0.7f;
    cfg.bounds_max[0] = 4.5f; cfg.bounds_max[1] = 1.6f; cfg.bounds_max[2] = 0.7f;
    cfg.dim_x = 6u; cfg.dim_y = 3u; cfg.dim_z = 4u;
    cfg.face_resolution = 8u;
    cfg.samples_per_pixel = 32u;
    cfg.max_bounces = 3u;
    cfg.depth_rays = 4u;
    cfg.sun_intensity = 1.0f;
    std::memset(cfg.sun_color, 0, sizeof(cfg.sun_color));
    std::memset(cfg.sky_zenith, 0, sizeof(cfg.sky_zenith));
    std::memset(cfg.sky_horizon, 0, sizeof(cfg.sky_horizon));
    cfg.sun_direction[0] = 0.0f; cfg.sun_direction[1] = 1.0f; cfg.sun_direction[2] = 0.0f;
    cfg.probe_clearance = 0.08f;

    SageProbeVolume* vol = nullptr;
    SageProbeBakeStats stats = {};
    CHECK(sage_probe_bake_volume(rs.scene, &cfg, nullptr, &vol, &stats) == SAGE_OK);
    destroy_room_scene(&rs);
    CHECK(vol != nullptr);
    if (!vol) return;

    float n_up[3] = { 0.0f, 1.0f, 0.0f };
    float inside_p[3] = { 3.2f, 0.9f, 0.0f };
    float outside_p[3] = { 2.1f, 1.2f, 0.0f };
    float n_out[3] = { -1.0f, 0.0f, 0.0f };
    SageProbeIrradiance in_irr, out_irr;
    SageResult in_ok = sage_probe_volume_sample(vol, inside_p, n_up, &in_irr);
    SageResult out_ok = sage_probe_volume_sample(vol, outside_p, n_out, &out_irr);
    std::printf("[m24] closet wall: inside=%d static %.4f, outside=%d total %.6f (%.3f%%)\n",
                (int)in_ok, in_ok == SAGE_OK ? in_irr.static_term[0] : -1.0f,
                (int)out_ok, out_ok == SAGE_OK ? out_irr.total[0] : -1.0f,
                (in_ok == SAGE_OK && in_irr.static_term[0] > 1e-6f)
                    ? 100.0 * (double)(out_ok == SAGE_OK ? out_irr.total[0] : 0.0f) / (double)in_irr.static_term[0]
                    : 0.0);
    CHECK(in_ok == SAGE_OK && in_irr.static_term[0] > 0.01f);
    if (out_ok == SAGE_OK) {
        CHECK(out_irr.total[0] < in_irr.static_term[0] * 0.02f);
    }
    sage_probe_volume_destroy(vol);
}

/* ===================================================================== 6 */
struct Assets {
    SageRender3DShaders shaders;
    SageIblAssetView ibl;
    SageTextureAssetView bsdf_lut;
    SageTextureAssetView sss_lut;
    SageShaderAssetView rt_trace;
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
    SageAssetHandle h_ibl = 0u, h_bsdf = 0u, h_sss = 0u, h_rt = 0u;
    return sage_asset_load(mgr, "ibl/studio", SAGE_ASSET_IBL, &h_ibl) == SAGE_OK &&
           sage_asset_get_ibl(mgr, h_ibl, &out->ibl) == SAGE_OK &&
           sage_asset_load(mgr, "luts/bsdf_ggx_sheen", SAGE_ASSET_TEXTURE, &h_bsdf) == SAGE_OK &&
           sage_asset_get_texture(mgr, h_bsdf, &out->bsdf_lut) == SAGE_OK &&
           sage_asset_load(mgr, "luts/bssrdf_preintegrated", SAGE_ASSET_TEXTURE, &h_sss) == SAGE_OK &&
           sage_asset_get_texture(mgr, h_sss, &out->sss_lut) == SAGE_OK &&
           sage_asset_load(mgr, "shaders/rt_trace", SAGE_ASSET_SHADER, &h_rt) == SAGE_OK &&
           sage_asset_get_shader(mgr, h_rt, &out->rt_trace) == SAGE_OK;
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

static double image_mae(const std::vector<float>& a, const std::vector<float>& b) {
    double sum = 0.0;
    size_t n = 0;
    for (size_t i = 0; i + 2 < a.size() && i + 2 < b.size(); i += 4) {
        for (int k = 0; k < 3; ++k) {
            sum += std::fabs((double)a[i + (size_t)k] - (double)b[i + (size_t)k]);
            n++;
        }
    }
    return n ? sum / (double)n : 0.0;
}

static void readback_rgba8(SageRender3D* r3d, int w, int h, std::vector<float>& out) {
    std::vector<uint8_t> px((size_t)w * (size_t)h * 4u);
    CHECK(sage_r3d_readback_rgba8(r3d, px.data(), w * 4) == SAGE_OK);
    out.resize(px.size());
    for (size_t i = 0; i < px.size(); ++i) out[i] = (float)px[i] / 255.0f;
}

static SageR3dQualityProfile probe_profile(uint32_t tier) {
    SageR3dQualityProfile q;
    CHECK(sage_r3d_quality_preset(SAGE_R3D_QUALITY_AUTHORING, &q) == SAGE_OK);
    q.probe_gi = tier;
    q.shadow_far_size = 1024u;
    q.shadow_near_size = 512u;
    q.shadow_pcf_radius = 1u;
    return q;
}

struct GpuScene {
    SageRender3D* r3d = nullptr;
    SageMesh3D plane = 0, box = 0, sphere = 0;
    SageTexture3D checker = 0;
    int w = 0, h = 0;
};

static void gpu_draw(GpuScene& s, SageR3dQualityProfile* profile) {
    CHECK(sage_r3d_set_quality_profile(s.r3d, profile) == SAGE_OK);
    SageCamera3D cam = sage_r3d_camera_default();
    cam.position[0] = 0.0f; cam.position[1] = 1.45f; cam.position[2] = 4.2f;
    cam.target[0] = 0.0f; cam.target[1] = 0.55f; cam.target[2] = 0.0f;
    cam.fov_y_degrees = 55.0f;
    SageSunLight3D sun = sage_r3d_sun_default();
    sun.direction[0] = 0.35f; sun.direction[1] = -0.82f; sun.direction[2] = -0.44f;
    {
        float len = std::sqrt(sun.direction[0] * sun.direction[0] + sun.direction[1] * sun.direction[1] +
                              sun.direction[2] * sun.direction[2]);
        for (int k = 0; k < 3; ++k) sun.direction[k] /= len;
    }
    sun.color[0] = 1.0f; sun.color[1] = 0.96f; sun.color[2] = 0.88f;
    sun.intensity = 1.3f;
    sun.shadow_extent = 18.0f;
    sun.cast_shadows = 1;
    SagePostConfig3D post = sage_r3d_post_default();
    post.exposure = 1.0f;
    sage_r3d_begin_scene(s.r3d, &cam, &sun, &post);
    float zenith[3] = { 0.5f, 0.5f, 0.5f };
    float horizon[3] = { 0.5f, 0.5f, 0.5f };
    float ground[3] = { 0.5f, 0.5f, 0.5f };
    sage_r3d_set_sky_colors(s.r3d, zenith, horizon, ground);

    SageMaterial3D floor_mat = sage_r3d_material_default();
    floor_mat.base_color[0] = 0.62f; floor_mat.base_color[1] = 0.62f; floor_mat.base_color[2] = 0.62f;
    floor_mat.roughness = 0.85f;
    floor_mat.albedo_tex = s.checker;
    SageTransform tf;
    sage_transform_identity(&tf);
    CHECK(sage_r3d_submit_mesh(s.r3d, s.plane, &tf, &floor_mat, 0) == SAGE_OK);

    SageMaterial3D box_mat = sage_r3d_material_default();
    box_mat.base_color[0] = 0.75f; box_mat.base_color[1] = 0.18f; box_mat.base_color[2] = 0.12f;
    box_mat.roughness = 0.7f;
    sage_transform_identity(&tf);
    tf.position_m[0] = -0.9f; tf.position_m[1] = 0.5f; tf.position_m[2] = 0.2f;
    CHECK(sage_r3d_submit_mesh(s.r3d, s.box, &tf, &box_mat, 1) == SAGE_OK);

    SageMaterial3D metal = sage_r3d_material_default();
    metal.base_color[0] = 0.9f; metal.base_color[1] = 0.85f; metal.base_color[2] = 0.75f;
    metal.metallic = 1.0f;
    metal.roughness = 0.12f;
    sage_transform_identity(&tf);
    tf.position_m[0] = 0.9f; tf.position_m[1] = 0.55f; tf.position_m[2] = 0.1f;
    CHECK(sage_r3d_submit_mesh(s.r3d, s.sphere, &tf, &metal, 1) == SAGE_OK);

    CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
}

static SageProbeVolume* make_analytic_probe_volume() {
    SageProbeVolume* vol = nullptr;
    float origin[3] = { -8.0f, 0.0f, -8.0f };
    float spacing[3] = { 16.0f / 3.0f, 1.5f, 16.0f / 3.0f };
    CHECK(sage_probe_volume_create(4, 3, 4, 8, origin, spacing, nullptr, &vol) == SAGE_OK);
    if (!vol) return nullptr;
    float rad[3] = { 0.6f, 0.62f, 0.66f };
    float sun[3] = { 0.0f, 0.0f, 0.0f };
    float st[3] = { 0.0f, 0.0f, 0.0f };
    for (uint32_t z = 0; z < 4u; ++z) {
        for (uint32_t y = 0; y < 3u; ++y) {
            for (uint32_t x = 0; x < 4u; ++x) {
                fill_probe_constant(vol, x, y, z, rad, sun, st, 1, 1000.0f, 0.0f);
            }
        }
    }
    float ref[3] = { 0.5f, 0.5f, 0.5f };
    float zero[3] = { 0.0f, 0.0f, 0.0f };
    float sdir[3] = { 0.0f, 1.0f, 0.0f };
    CHECK(sage_probe_volume_set_lighting_reference(vol, ref, ref, sdir, zero, 1.0f) == SAGE_OK);
    return vol;
}

static void test_vulkan(const Assets& assets) {
    const int W = 320, H = 240;
    SageGpuDevice* gpu = create_vulkan(W, H);
    if (!gpu) {
        std::printf("[m24] Vulkan unavailable; skipping GPU checks\n");
        return;
    }
    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    std::printf("[m24] Vulkan device: %s\n", info.device_name);

    /* ---- Vulkan Compute bake parity against the CPU reference ---- */
    {
        RoomScene rs = build_room_scene();
        if (rs.scene) {
            Lighting day = day_lighting();
            SageProbeBakeConfig cfg = room_bake_config(day);
            cfg.dim_x = 3u; cfg.dim_y = 2u; cfg.dim_z = 3u;
            cfg.face_resolution = 8u;
            cfg.samples_per_pixel = 16u;
            cfg.max_bounces = 3u;
            SageProbeVolume* cpu_vol = nullptr;
            SageProbeVolume* gpu_vol = nullptr;
            SageProbeBakeStats cstats = {}, gstats = {};
            CHECK(sage_probe_bake_volume(rs.scene, &cfg, nullptr, &cpu_vol, &cstats) == SAGE_OK);

            SageRtConfig rcfg = sage_rt_config_default();
            rcfg.preferred_backend = SAGE_RT_BACKEND_VK_COMPUTE;
            rcfg.width = cfg.face_resolution;
            rcfg.height = cfg.face_resolution;
            rcfg.gpu = gpu;
            rcfg.compute_shader = &assets.rt_trace;
            SageRayTracer* rt = sage_rt_create(&rcfg, nullptr);
            CHECK(rt != nullptr);
            if (rt) {
                CHECK(sage_probe_bake_volume_traced(rs.scene, rt, &cfg, nullptr, &gpu_vol, &gstats) == SAGE_OK);
                if (cpu_vol && gpu_vol) {
                    double num = 0.0, den = 0.0;
                    float dirs[6][3] = {
                        { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 },
                        { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
                    };
                    for (uint32_t z = 0; z < cfg.dim_z; ++z) {
                        for (uint32_t y = 0; y < cfg.dim_y; ++y) {
                            for (uint32_t x = 0; x < cfg.dim_x; ++x) {
                                float pos[3] = {
                                    cfg.bounds_min[0] + (float)x * ((cfg.bounds_max[0] - cfg.bounds_min[0]) /
                                                                    (float)(cfg.dim_x > 1u ? cfg.dim_x - 1u : 1u)),
                                    cfg.bounds_min[1] + (float)y * ((cfg.bounds_max[1] - cfg.bounds_min[1]) /
                                                                    (float)(cfg.dim_y > 1u ? cfg.dim_y - 1u : 1u)),
                                    cfg.bounds_min[2] + (float)z * ((cfg.bounds_max[2] - cfg.bounds_min[2]) /
                                                                    (float)(cfg.dim_z > 1u ? cfg.dim_z - 1u : 1u))
                                };
                                for (int d = 0; d < 6; ++d) {
                                    SageProbeIrradiance a, b;
                                    SageResult ra = sage_probe_volume_sample(cpu_vol, pos, dirs[d], &a);
                                    SageResult rb = sage_probe_volume_sample(gpu_vol, pos, dirs[d], &b);
                                    if (ra == SAGE_OK && rb == SAGE_OK) {
                                        for (int k = 0; k < 3; ++k) {
                                            double diff = (double)a.total[k] - (double)b.total[k];
                                            num += diff * diff;
                                            den += (double)a.total[k] * (double)a.total[k];
                                        }
                                    }
                                }
                            }
                        }
                    }
                    double rel = den > 1e-12 ? std::sqrt(num / den) : 0.0;
                    std::printf("[m24] Vulkan Compute bake parity: relative RMS %.1f%% (cpu valid %u, gpu valid %u)\n",
                                100.0 * rel, cstats.probes_valid, gstats.probes_valid);
                    CHECK(rel < 0.35);
                    CHECK(gstats.probes_valid == cstats.probes_valid);
                }
                sage_probe_volume_destroy(gpu_vol);
                sage_rt_destroy(rt);
            }
            sage_probe_volume_destroy(cpu_vol);
            destroy_room_scene(&rs);
        }
    }

    /* ---- Probe GI + reflection probe rendering ---- */
    {
        SageRender3DConfig rcfg = sage_r3d_config_default();
        rcfg.width = W;
        rcfg.height = H;
        rcfg.use_swapchain = 0;
        rcfg.shadow_map_size = 1024;
        GpuScene s;
        s.w = W;
        s.h = H;
        s.r3d = sage_r3d_create(gpu, &rcfg, &assets.shaders, nullptr);
        CHECK(s.r3d != nullptr);
        if (s.r3d) {
            CHECK(sage_r3d_mesh_create_plane(s.r3d, 12.0f, 12.0f, &s.plane) == SAGE_OK);
            CHECK(sage_r3d_mesh_create_box(s.r3d, 1.0f, 1.0f, 1.0f, &s.box) == SAGE_OK);
            CHECK(sage_r3d_mesh_create_sphere(s.r3d, 0.55f, 24u, 32u, &s.sphere) == SAGE_OK);
            std::vector<uint8_t> tex(128u * 128u * 4u);
            for (int y = 0; y < 128; ++y) {
                for (int x = 0; x < 128; ++x) {
                    uint8_t v = (((x >> 3) ^ (y >> 3)) & 1) ? 210 : 70;
                    uint8_t* p = &tex[((size_t)y * 128u + (size_t)x) * 4u];
                    p[0] = v; p[1] = v; p[2] = v; p[3] = 255;
                }
            }
            CHECK(sage_r3d_texture_create_rgba8(s.r3d, 128u, 128u, tex.data(), &s.checker) == SAGE_OK);

            SageProbeVolume* vol = make_analytic_probe_volume();
            std::vector<float> img_off, img_gate, img_on, img_refl, img_refoff;
            SageR3dQualityProfile off = probe_profile(SAGE_R3D_PROBE_GI_OFF);
            SageR3dQualityProfile on = probe_profile(SAGE_R3D_PROBE_GI_STATIC);

            gpu_draw(s, &off);
            readback_rgba8(s.r3d, W, H, img_off);

            if (vol) CHECK(sage_r3d_set_probe_volume(s.r3d, vol) == SAGE_OK);
            gpu_draw(s, &off);
            readback_rgba8(s.r3d, W, H, img_gate);
            SageRender3DStats st;
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.probe_gi_active == 0);
            double gate_mae = image_mae(img_gate, img_off);
            std::printf("[m24] probe tier OFF with a volume attached: MAE %.5f (gate holds)\n", gate_mae);
            CHECK(gate_mae < 5e-3);

            gpu_draw(s, &on);
            readback_rgba8(s.r3d, W, H, img_on);
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.probe_gi_active == 1);
            CHECK(st.probe_count == 48u);
            double off_luma = mean_luma(img_off);
            double on_luma = mean_luma(img_on);
            std::printf("[m24] probe GI STATIC: luma %.4f -> %.4f, MAE %.4f\n",
                        off_luma, on_luma, image_mae(img_on, img_off));
            CHECK(on_luma > off_luma * 1.05);
            CHECK(image_mae(img_on, img_off) > 0.01);

            /* Local reflection probe: constant radiance 1.5 inside the box. */
            SageReflectionProbe rp = make_synthetic_reflection();
            rp.intensity = 1.5f;
            rp.box_min[0] = -10.0f; rp.box_min[1] = -2.0f; rp.box_min[2] = -10.0f;
            rp.box_max[0] = 10.0f;  rp.box_max[1] = 10.0f; rp.box_max[2] = 10.0f;
            CHECK(sage_r3d_set_reflection_probe(s.r3d, &rp, 1.5f) == SAGE_OK);
            gpu_draw(s, &on);
            readback_rgba8(s.r3d, W, H, img_refl);
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.reflection_probe_active == 1);
            double refl_mae = image_mae(img_refl, img_on);
            std::printf("[m24] local reflection probe: MAE %.4f vs global IBL\n", refl_mae);
            CHECK(refl_mae > 0.002);
            sage_r3d_clear_reflection_probe(s.r3d);
            sage_reflection_probe_free(&rp);

            if (vol) {
                gpu_draw(s, &off);
                readback_rgba8(s.r3d, W, H, img_refoff);
                CHECK(image_mae(img_refoff, img_off) < 5e-3);
                sage_r3d_clear_probe_volume(s.r3d);
                sage_probe_volume_destroy(vol);
            }
            sage_r3d_texture_destroy(s.r3d, s.checker);
            sage_r3d_mesh_destroy(s.r3d, s.sphere);
            sage_r3d_mesh_destroy(s.r3d, s.box);
            sage_r3d_mesh_destroy(s.r3d, s.plane);
            sage_r3d_destroy(s.r3d);
        }
    }
    sage_gpu_device_destroy(gpu);
}

/* ===================================================================== 7 */
static void test_streaming() {
    SageStreamConfig scfg = sage_stream_config_default();
    scfg.cell_size_m = 128.0f;
    scfg.load_radius_cells = 1;
    scfg.max_resident_cells = 9u;
    scfg.max_commits_per_frame = 4u;
    scfg.enable_physics_tiles = 0;
    scfg.enable_cell_sdf = 0;
    scfg.job_pool = nullptr;
    scfg.assets = nullptr;
    SageStreamWorld* sw = sage_stream_create(&scfg, nullptr);
    CHECK(sw != nullptr);
    if (!sw) return;
    float focus[3] = { 0.0f, 0.0f, 0.0f };
    sage_stream_update(sw, focus, nullptr, 0.016f);
    SageStreamStats st;
    sage_stream_get_stats(sw, &st);
    CHECK(st.resident_cells > 0u);

    SageProbeVolume* vol = nullptr;
    float origin[3] = { -0.5f, 0.0f, -0.5f };
    float spacing[3] = { 1.0f, 1.0f, 1.0f };
    CHECK(sage_probe_volume_create(2, 2, 2, 8, origin, spacing, nullptr, &vol) == SAGE_OK);
    if (!vol) {
        sage_stream_destroy(sw);
        return;
    }
    float rad[3] = { 0.2f, 0.2f, 0.2f };
    float zero[3] = { 0, 0, 0 };
    for (uint32_t p = 0; p < 8u; ++p) {
        fill_probe_constant(vol, p % 2u, (p / 2u) % 2u, p / 4u, rad, zero, zero, 1, 100.0f, 0.0f);
    }
    CHECK(sage_stream_attach_cell_probe(sw, 0, 0, vol, 1) == SAGE_OK);
    sage_stream_get_stats(sw, &st);
    CHECK(st.probe_volumes_active == 1u);
    float pos[3] = { 0.0f, 1.0f, 0.0f };
    CHECK(sage_stream_find_probe_volume(sw, pos) == vol);

    SageMloInterior mlo;
    sage_mlo_init(&mlo, "m24_interior");
    sage_mlo_bind_probe(&mlo, vol);
    CHECK(mlo.probe_volume == vol);

    float far[3] = { 100000.0f, 0.0f, 100000.0f };
    for (int i = 0; i < 8; ++i) sage_stream_update(sw, far, nullptr, 0.016f);
    sage_stream_get_stats(sw, &st);
    CHECK(st.probe_volumes_active == 0u);
    CHECK(sage_stream_find_probe_volume(sw, pos) == nullptr);
    mlo.probe_volume = nullptr; /* the stream-owned volume was evicted */
    sage_stream_destroy(sw);
}

/* ===================================================================== 8 */
static bool write_text_file(const std::string& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f.write(text.data(), (std::streamsize)text.size());
    return f.good();
}

static void test_pack_offline(const char* build_dir) {
    std::string obj_path = std::string(build_dir) + "/m24_cube.obj";
    std::string spec_path = std::string(build_dir) + "/m24_probe.ini";
    std::string pack_path = std::string(build_dir) + "/m24_probe.sagepack";
    const char* obj =
        "# M24 test cube (no normals on purpose; the loader computes them)\n"
        "v -0.5 -0.5 -0.5\n"
        "v  0.5 -0.5 -0.5\n"
        "v  0.5  0.5 -0.5\n"
        "v -0.5  0.5 -0.5\n"
        "v -0.5 -0.5  0.5\n"
        "v  0.5 -0.5  0.5\n"
        "v  0.5  0.5  0.5\n"
        "v -0.5  0.5  0.5\n"
        "f 1 2 3 4\n"
        "f 5 8 7 6\n"
        "f 1 5 6 2\n"
        "f 2 6 7 3\n"
        "f 3 7 8 4\n"
        "f 5 1 4 8\n";
    const std::string spec =
        "scene = m24_cube.obj\n"
        "bounds_min = -1,0,-1\n"
        "bounds_max = 1,1,1\n"
        "grid = 2,1,2\n"
        "face = 4\n"
        "spp = 4\n"
        "bounces = 2\n"
        "sun_dir = 0.3,0.9,0.2\n";
    CHECK(write_text_file(obj_path, obj));
    CHECK(write_text_file(spec_path, spec));

    SagePackConfig pc = sage_pack_config_default();
    pc.worker_threads = 0u;
    SagePackContext* ctx = sage_pack_context_create(&pc);
    CHECK(ctx != nullptr);
    if (!ctx) return;
    CHECK(sage_pack_add_probe(ctx, "probes/test", spec_path.c_str()) == SAGE_OK);
    SagePackBuildStats bs = {};
    SageResult br = sage_pack_build(ctx, pack_path.c_str(), nullptr, &bs);
    sage_pack_context_destroy(ctx);
    CHECK(br == SAGE_OK);
    CHECK(bs.total_entries == 1u);

    SageVfs* vfs = sage_vfs_stdio_create(build_dir, nullptr);
    SageAssetManager* mgr = sage_asset_manager_create(nullptr, nullptr);
    CHECK(vfs && mgr);
    if (vfs && mgr && sage_asset_mount_pack(mgr, vfs, "m24_probe.sagepack") == SAGE_OK) {
        SageAssetHandle h = 0;
        CHECK(sage_asset_load(mgr, "probes/test", SAGE_ASSET_PROBE, &h) == SAGE_OK);
        SageProbeAssetView view;
        CHECK(sage_asset_get_probe(mgr, h, &view) == SAGE_OK);
        SageProbeVolume* vol = nullptr;
        CHECK(sage_probe_volume_from_asset(&view, nullptr, &vol) == SAGE_OK);
        CHECK(vol != nullptr);
        if (vol) {
            CHECK(vol->header.probe_count == 4u);
            float p[3] = { 0.0f, 0.5f, 0.0f };
            float n[3] = { 0.0f, 1.0f, 0.0f };
            SageProbeIrradiance irr;
            CHECK(sage_probe_volume_sample(vol, p, n, &irr) == SAGE_OK);
            CHECK(irr.total[0] >= 0.0f);
            sage_probe_volume_destroy(vol);
        }
    } else {
        CHECK(!"failed to mount the offline probe pack");
    }
    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);
}

/* ===================================================================== 9 */
static void test_profile() {
    SageR3dQualityProfile kumo, desk, cine, auth, out;
    sage_r3d_quality_preset(SAGE_R3D_QUALITY_KUMO_G610, &kumo);
    sage_r3d_quality_preset(SAGE_R3D_QUALITY_DESKTOP, &desk);
    sage_r3d_quality_preset(SAGE_R3D_QUALITY_CINEMATIC, &cine);
    sage_r3d_quality_preset(SAGE_R3D_QUALITY_AUTHORING, &auth);
    CHECK(kumo.probe_gi == (uint32_t)SAGE_R3D_PROBE_GI_STATIC);
    CHECK(desk.probe_gi == (uint32_t)SAGE_R3D_PROBE_GI_DYNAMIC);
    CHECK(cine.probe_gi == (uint32_t)SAGE_R3D_PROBE_GI_DYNAMIC);
    CHECK(auth.probe_gi == (uint32_t)SAGE_R3D_PROBE_GI_STATIC);
    SageR3dQualityProfile bad = desk;
    uint32_t adj = 0u;
    bad.probe_gi = 9u;
    CHECK(sage_r3d_quality_validate(&bad, &out, &adj) == SAGE_OK);
    CHECK(out.probe_gi == (uint32_t)SAGE_R3D_PROBE_GI_DYNAMIC);
    CHECK((adj & SAGE_R3D_QUALITY_ADJ_RANGE) != 0u);
    CHECK(SAGE_R3D_QUALITY_PROFILE_VERSION >= 4u);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: sage_m24_test <build_dir> <pack_name>\n");
        return 2;
    }
    test_sh_math();
    test_volume_sampling();
    test_serialization();
    test_bake_and_reference();
    test_wall_leak();
    test_streaming();
    test_pack_offline(argv[1]);
    test_profile();

    SageVfs* vfs = sage_vfs_stdio_create(argv[1], nullptr);
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&acfg, nullptr);
    CHECK(vfs && mgr);
    if (vfs && mgr && sage_asset_mount_pack(mgr, vfs, argv[2]) == SAGE_OK) {
        Assets assets;
        if (load_assets(mgr, &assets)) {
            if (assets.shaders.pbr_fs.glsl330_source) {
                const char* has = std::strstr(assets.shaders.pbr_fs.glsl330_source, "probe_grid");
                std::printf("[m24] packed PBR GLSL330 %s probe uniform\n", has ? "contains" : "MISSING");
                CHECK(has != nullptr);
            }
            test_vulkan(assets);
        } else {
            CHECK(!"demo.sagepack is missing M24 shaders");
        }
    } else {
        CHECK(!"failed to mount demo.sagepack");
    }
    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);

    if (g_failures) {
        std::fprintf(stderr, "sage_m24_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m24_test: OK\n");
    return 0;
}
