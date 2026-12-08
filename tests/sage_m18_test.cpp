/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_rt_hw.h"
#include "sage/sage_denoise.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static void box(SageRtScene* sc, float x, float y, float z, float sx, float sy, float sz,
                SageMaterialHandle mat) {
    float v[8][3];
    for (int i = 0; i < 8; ++i) {
        v[i][0] = x + ((i & 1) ? sx : -sx);
        v[i][1] = y + ((i & 2) ? sy : -sy);
        v[i][2] = z + ((i & 4) ? sz : -sz);
    }
    const unsigned f[12][3] = {{0, 4, 6}, {0, 6, 2}, {1, 3, 7}, {1, 7, 5}, {0, 1, 5}, {0, 5, 4},
                               {2, 6, 7}, {2, 7, 3}, {0, 2, 3}, {0, 3, 1}, {4, 5, 7}, {4, 7, 6}};
    for (auto& t : f)
        CHECK(sage_rt_scene_add_triangle_mat(sc, v[t[0]], v[t[1]], v[t[2]], mat) == SAGE_OK);
}
static SageMaterialHandle add(SageMaterialLib* lib, SageMaterialDesc m) {
    static int serial;
    std::snprintf(m.name, sizeof(m.name), "m18_%d", serial++);
    SageMaterialHandle h = 0;
    CHECK(sage_material_lib_add(lib, &m, &h) == SAGE_OK);
    return h;
}
static SageRtFrameParams params() {
    SageRtFrameParams p = {};
    p.cam_pos[1] = 2;
    p.cam_pos[2] = 6;
    p.cam_forward[2] = -1;
    p.cam_right[0] = 1;
    p.cam_up[1] = 1;
    p.fov_y_rad = .8f;
    p.sun_dir[0] = .3f;
    p.sun_dir[1] = .8f;
    p.sun_dir[2] = .51961524f;
    for (int k = 0; k < 3; ++k) {
        p.sun_color[k] = 1;
        p.sky_horizon[k] = .3f;
        p.sky_zenith[k] = .15f;
    }
    p.max_bounces = 8;
    return p;
}
static void guides(const SageRtFrameBuffers& b) {
    double energy[3] = {};
    unsigned hits = 0;
    for (unsigned i = 0; i < b.width * b.height; ++i) {
        if (b.gbuf_albedo_depth[4 * i + 3] > 0)
            ++hits;
        CHECK(b.diffuse_radiance_rgba[4 * i + 3] == 1);
        CHECK(b.specular_radiance_rgba[4 * i + 3] == 1);
        CHECK(b.transmission_radiance_rgba[4 * i + 3] == 1);
        for (unsigned k = 0; k < 3; ++k) {
            unsigned j = 4 * i + k;
            float d = b.diffuse_radiance_rgba[j], s = b.specular_radiance_rgba[j],
                  t = b.transmission_radiance_rgba[j];
            CHECK(std::isfinite(b.noisy_radiance_rgba[j]));
            CHECK(std::fabs(d + s + t - b.noisy_radiance_rgba[j]) < 1e-4f);
            energy[0] += d;
            energy[1] += s;
            energy[2] += t;
        }
    }
    CHECK(hits > b.width * b.height / 2);
    CHECK(energy[0] > 1 && energy[1] > 1 && energy[2] > 1);
}
static void parity(const SageRtFrameBuffers& a, const SageRtFrameBuffers& b, const char* name) {
    float rmse, psnr;
    sage_rt_hw_compare_psnr(a.noisy_radiance_rgba, b.noisy_radiance_rgba, a.width, a.height, &rmse,
                            &psnr);
    std::printf("M18 %s: %.2f dB (RMSE %.6f)\n", name, psnr, rmse);
    CHECK(psnr >= 30);
    guides(b);
    for (uint8_t lobe = 1; lobe <= 6; ++lobe) {
        std::vector<float> aa, bb;
        for (unsigned i = 0; i < a.width * a.height; ++i)
            if (a.lobe_id_mask[i] == lobe) {
                aa.insert(aa.end(), a.noisy_radiance_rgba + 4 * i,
                          a.noisy_radiance_rgba + 4 * i + 4);
                bb.insert(bb.end(), b.noisy_radiance_rgba + 4 * i,
                          b.noisy_radiance_rgba + 4 * i + 4);
            }
        CHECK(aa.size() >= 40);
        if (aa.empty())
            continue;
        sage_rt_hw_compare_psnr(aa.data(), bb.data(), (uint32_t)aa.size() / 4, 1, &rmse, &psnr);
        std::printf("  lobe %u: %.2f dB (%zu pixels)\n", lobe, psnr, aa.size() / 4);
        CHECK(psnr >= 30);
    }
}
static void test_nested_media(SageRtConfig cfg) {
    auto lib = sage_material_lib_create(nullptr, nullptr);
    auto scene = sage_rt_scene_create(64, nullptr);
    CHECK(sage_rt_scene_set_material_lib(scene, lib) == SAGE_OK);
    auto m = sage_material_desc_default();
    m.transmission = 1;
    m.roughness = 0;
    m.ior = 1.5f;
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 1;
    m.attenuation_color[0] = .5f;
    m.attenuation_color[1] = .8f;
    m.attenuation_color[2] = 1;
    m.attenuation_distance_m = 1;
    auto glass = add(lib, m);
    m.ior = 1.333f;
    for (int k = 0; k < 3; ++k)
        m.attenuation_color[k] = .9f;
    auto water = add(lib, m);
    m = sage_material_desc_default();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0;
    m.emissive_color[0] = m.emissive_color[1] = m.emissive_color[2] = 1;
    m.emissive_strength = 1;
    auto light = add(lib, m);
    box(scene, 0, 0, 0, 1, 1, 1, glass);
    box(scene, 0, 0, 0, .8f, .8f, .5f, water);
    box(scene, 0, 0, -2, 2, 2, .05f, light);
    CHECK(sage_rt_scene_build(scene) == SAGE_OK);
    cfg.width = cfg.height = 1;
    auto rt = sage_rt_create(&cfg, nullptr);
    CHECK(rt);
    SageRtFrameBuffers b = {};
    CHECK(sage_rt_buffers_alloc(1, 1, nullptr, &b) == SAGE_OK);
    SageRtFrameParams p = {};
    p.cam_pos[2] = 3;
    p.cam_forward[2] = -1;
    p.cam_right[0] = p.cam_up[1] = 1;
    p.fov_y_rad = .8f;
    p.max_bounces = 8;
    CHECK(sage_rt_trace_frame(rt, scene, &p, &b) == SAGE_OK);
    const float glass_color[] = {.5f, .8f, 1};
    for (int k = 0; k < 3; ++k) {
        float expected = .96f * std::pow(glass_color[k], .976f) * std::pow(.9f, .988f);
        std::printf("  nested %d channel %d: %.6f expected %.6f\n", int(cfg.preferred_backend), k,
                    b.transmission_radiance_rgba[k], expected);
        CHECK(std::fabs(b.transmission_radiance_rgba[k] - expected) < .002f);
    }
    auto glass_desc = *sage_material_lib_get(lib, glass);
    auto water_desc = *sage_material_lib_get(lib, water);
    glass_desc.shading_flags |= SAGE_MAT_FLAG_THIN_WALLED;
    water_desc.shading_flags |= SAGE_MAT_FLAG_THIN_WALLED;
    CHECK(sage_material_lib_update(lib, glass, &glass_desc) == SAGE_OK);
    CHECK(sage_material_lib_update(lib, water, &water_desc) == SAGE_OK);
    CHECK(sage_rt_scene_build(scene) == SAGE_OK);
    CHECK(sage_rt_trace_frame(rt, scene, &p, &b) == SAGE_OK);
    for (int k = 0; k < 3; ++k)
        CHECK(std::fabs(b.transmission_radiance_rgba[k] - .96f) < .002f);
    sage_rt_destroy(rt);
    sage_rt_buffers_free(&b, nullptr);
    sage_rt_scene_destroy(scene);
    sage_material_lib_destroy(lib);
}
static void test_reference_lighting() {
    auto lib = sage_material_lib_create(nullptr, nullptr);
    auto scene = sage_rt_scene_create(4, nullptr);
    CHECK(sage_rt_scene_set_material_lib(scene, lib) == SAGE_OK);
    auto m = sage_material_desc_default();
    m.ior = 1;
    m.roughness = 1;
    m.diffuse_roughness = 0;
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 1;
    auto mat = add(lib, m);
    float center[3] = {0, 0, 0};
    CHECK(sage_rt_scene_add_sphere_mat(scene, center, 1, mat) == SAGE_OK);
    CHECK(sage_rt_scene_build(scene) == SAGE_OK);
    auto cfg = sage_rt_config_default();
    cfg.width = cfg.height = 1;
    cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    auto rt = sage_rt_create(&cfg, nullptr);
    SageRtFrameBuffers b = {};
    CHECK(sage_rt_buffers_alloc(1, 1, nullptr, &b) == SAGE_OK);
    SageRtFrameParams p = {};
    p.cam_pos[2] = 3;
    p.cam_forward[2] = -1;
    p.cam_right[0] = p.cam_up[1] = 1;
    p.fov_y_rad = .8f;
    p.sun_dir[2] = 1;
    p.sun_color[0] = p.sun_color[1] = p.sun_color[2] = 1;
    p.samples_per_pixel = 4096;
    CHECK(sage_rt_trace_frame(rt, scene, &p, &b) == SAGE_OK);
    // Delta sun contributes 1/pi; the analytic sky also contains a cos^64
    // sun halo, whose Lambertian hemispherical integral is 5/66.
    float sun_expected = 1.0f / 3.14159265359f + 5.0f / 66.0f;
    for (int k = 0; k < 3; ++k)
        CHECK(std::fabs(b.noisy_radiance_rgba[k] - sun_expected) < .02f);
    std::printf("M18 directional sun + analytic halo: %.6f (expected %.6f)\n",
                b.noisy_radiance_rgba[0], sun_expected);
    p.sun_color[0] = p.sun_color[1] = p.sun_color[2] = 0;
    p.samples_per_pixel = 4096;
    for (int k = 0; k < 3; ++k)
        p.sky_zenith[k] = p.sky_horizon[k] = 1;
    CHECK(sage_rt_trace_frame(rt, scene, &p, &b) == SAGE_OK);
    for (int k = 0; k < 3; ++k)
        CHECK(std::fabs(b.noisy_radiance_rgba[k] - 1) < .03f);
    std::printf("M18 reference white furnace: %.6f (expected 1)\n", b.noisy_radiance_rgba[0]);
    sage_rt_buffers_free(&b, nullptr);
    sage_rt_destroy(rt);
    sage_rt_scene_destroy(scene);
    sage_material_lib_destroy(lib);
}
static void test_nested_bsdf() {
    auto m = sage_material_desc_default();
    m.ior = 1.333f;
    m.transmission = 1;
    m.roughness = 0;
    const float wo[3] = {.6f, 0, .8f};
    SageBsdfSample bs;
    sage_bsdf_sample_medium(&m, 1.5f, wo, .99f, .3f, .7f, SAGE_BSDF_TRANSPORT_RADIANCE, &bs);
    CHECK(bs.valid && (bs.flags & SAGE_BSDF_SAMPLE_TRANSMISSION));
    CHECK(std::fabs(bs.eta - 1.5f / 1.333f) < 1e-5f);
    CHECK(std::fabs(bs.wi[0] + .6f * 1.5f / 1.333f) < 1e-5f);
    m.ior = 1;
    const float grazing[3] = {.9f, 0, .4358899f};
    sage_bsdf_sample_medium(&m, 1.5f, grazing, .8f, .3f, .7f, SAGE_BSDF_TRANSPORT_RADIANCE, &bs);
    CHECK(bs.valid && (bs.flags & SAGE_BSDF_SAMPLE_REFLECTION));
    CHECK(!(bs.flags & SAGE_BSDF_SAMPLE_TRANSMISSION));
    m.roughness = .25f;
    m.ior = 1.333f;
    unsigned valid = 0;
    for (unsigned i = 0; i < 128; ++i) {
        sage_bsdf_sample_medium(&m, 1.5f, wo, (i + .5f) / 128, .37f, .69f,
                                SAGE_BSDF_TRANSPORT_RADIANCE, &bs);
        if (!bs.valid)
            continue;
        ++valid;
        float f[3];
        sage_bsdf_eval_medium(&m, 1.5f, wo, bs.wi, SAGE_BSDF_TRANSPORT_RADIANCE, f);
        CHECK(std::fabs(bs.pdf - sage_bsdf_pdf_medium(&m, 1.5f, wo, bs.wi)) < 1e-5f);
        for (int k = 0; k < 3; ++k)
            CHECK(std::fabs(bs.f[k] - f[k]) < 1e-5f);
    }
    CHECK(valid > 100);
}
static void test_denoiser(SageDenoiserBackendKind kind, SageGpuDevice* gpu = nullptr,
                          const SageShaderAssetView* sh = nullptr) {
    SageRtFrameBuffers b = {};
    CHECK(sage_rt_buffers_alloc(8, 4, nullptr, &b) == SAGE_OK);
    auto cfg = sage_denoise_config_default();
    cfg.width = 8;
    cfg.height = 4;
    cfg.preferred_backend = kind;
    cfg.temporal_alpha = .5f;
    cfg.gpu = gpu;
    cfg.compute_shader = sh;
    auto dn = sage_denoise_create(&cfg, nullptr);
    CHECK(dn);
    std::vector<float> output(8 * 4 * 4);
    auto set_frame = [&](bool signal, uint8_t lobe) {
        for (unsigned i = 0; i < 32; ++i) {
            float* streams[] = {b.diffuse_radiance_rgba, b.specular_radiance_rgba,
                                b.transmission_radiance_rgba};
            for (auto stream : streams) {
                for (int k = 0; k < 3; ++k)
                    stream[4 * i + k] = 0;
                stream[4 * i + 3] = 1;
            }
            if (signal) {
                b.diffuse_radiance_rgba[4 * i + 1] = .8f;
                b.specular_radiance_rgba[4 * i + 2] = .4f;
                b.transmission_radiance_rgba[4 * i + 1] = .2f;
            }
            for (int k = 0; k < 3; ++k)
                b.noisy_radiance_rgba[4 * i + k] =
                    streams[0][4 * i + k] + streams[1][4 * i + k] + streams[2][4 * i + k];
            b.noisy_radiance_rgba[4 * i + 3] = 1;
            b.gbuf_normal_rough[4 * i + 2] = 1;
            b.gbuf_normal_rough[4 * i + 3] = .25f;
            b.gbuf_albedo_depth[4 * i + 3] = 2;
            b.lobe_id_mask[i] = lobe;
        }
    };
    float tolerance = kind == SAGE_DENOISER_NPU_RK3588 ? .1f : .0001f;
    set_frame(true, SAGE_RT_LOBE_TRANSMISSION);
    CHECK(sage_denoise_run(dn, &b, output.data()) == SAGE_OK);
    CHECK(std::fabs(output[1] - 1) < tolerance && std::fabs(output[2] - .4f) < tolerance);
    set_frame(false, SAGE_RT_LOBE_TRANSMISSION);
    CHECK(sage_denoise_run(dn, &b, output.data()) == SAGE_OK);
    CHECK(std::fabs(output[1] - .5f) < tolerance && std::fabs(output[2] - .2f) < tolerance);
    set_frame(false, SAGE_RT_LOBE_CLEARCOAT);
    CHECK(sage_denoise_run(dn, &b, output.data()) == SAGE_OK);
    for (unsigned i = 0; i < 32; ++i)
        CHECK(output[4 * i + 1] == 0 && output[4 * i + 2] == 0);
    sage_denoise_reset_history(dn);
    for (unsigned i = 0; i < 32; ++i) {
        bool left = i % 8 < 4;
        b.lobe_id_mask[i] = left ? SAGE_RT_LOBE_CLEARCOAT : SAGE_RT_LOBE_TRANSMISSION;
        b.specular_radiance_rgba[4 * i + 1] = left ? .8f : 0;
        b.transmission_radiance_rgba[4 * i + 2] = left ? 0 : .8f;
        b.noisy_radiance_rgba[4 * i + 1] = left ? .8f : 0;
        b.noisy_radiance_rgba[4 * i + 2] = left ? 0 : .8f;
    }
    CHECK(sage_denoise_run(dn, &b, output.data()) == SAGE_OK);
    for (unsigned i = 0; i < 32; ++i)
        CHECK(output[4 * i + (i % 8 < 4 ? 2 : 1)] == 0);
    // Legacy combined frames must remain usable when output aliases input.
    set_frame(true, SAGE_RT_LOBE_DIFFUSE);
    for (unsigned i = 0; i < 32; ++i)
        b.diffuse_radiance_rgba[4 * i + 3] = 0;
    CHECK(sage_denoise_run(dn, &b, b.noisy_radiance_rgba) == SAGE_OK);
    CHECK(std::fabs(b.noisy_radiance_rgba[1] - 1) < tolerance);
    CHECK(std::fabs(b.noisy_radiance_rgba[2] - .4f) < tolerance);
    sage_denoise_destroy(dn);
    sage_rt_buffers_free(&b, nullptr);
}
static void suzanne_displace(float nx, float ny, float nz, float out_p[3]) {
    float px = nx * 0.74f, py = ny * 0.86f, pz = nz * 0.70f;
    if (ny < -0.35f) {
        float t = (-0.35f - ny) / 0.65f;
        px *= (1.0f - 0.30f * t);
        pz *= (1.0f - 0.25f * t);
    }
    /* Prominent thin ears (+/-X) for random-walk BSSRDF translucency */
    float ear_side = std::fabs(nx) - 0.72f;
    if (ear_side > 0.0f) {
        float ey = (ny - 0.05f) / 0.42f, ez = (nz + 0.06f) / 0.34f;
        float d2 = ey * ey + ez * ez;
        if (d2 < 1.0f) {
            float lobe = (1.0f - d2) * (1.0f - d2) * (ear_side / 0.28f);
            px += (nx >= 0.0f ? 1.0f : -1.0f) * lobe * 0.34f;
            pz -= lobe * 0.05f;
        }
    }
    /* Nose bridge (+Z) */
    if (nz > 0.55f) {
        float nxd = nx / 0.16f, nyd = (ny + 0.04f) / 0.24f;
        float d2 = nxd * nxd + nyd * nyd;
        if (d2 < 1.0f) {
            float nose = (1.0f - d2) * (1.0f - d2) * ((nz - 0.55f) / 0.45f);
            pz += nose * 0.22f;
            py -= nose * 0.04f;
        }
    }
    /* Brow ridge & eye sockets */
    if (nz > 0.40f) {
        float bx = nx / 0.48f, by = (ny - 0.24f) / 0.14f;
        if (bx * bx + by * by < 1.0f) pz += (1.0f - (bx * bx + by * by)) * 0.08f;
        float ex = (std::fabs(nx) - 0.22f) / 0.14f, ey = (ny - 0.08f) / 0.12f;
        if (ex * ex + ey * ey < 1.0f) pz -= (1.0f - (ex * ex + ey * ey)) * 0.06f;
    }
    out_p[0] = px; out_p[1] = py; out_p[2] = pz;
}

static void add_suzanne(SageRtScene* sc, float cx, float cy, float cz, float scale,
                        SageMaterialHandle mat, uint32_t stacks = 12u, uint32_t slices = 16u) {
    const float kPi = 3.14159265359f;
    std::vector<float> pts((stacks + 1u) * (slices + 1u) * 3u);
    for (uint32_t r = 0u; r <= stacks; ++r) {
        float phi = kPi * (float)r / (float)stacks;
        float sp = std::sin(phi), cp = std::cos(phi);
        for (uint32_t s = 0u; s <= slices; ++s) {
            float th = 2.0f * kPi * (float)(s % slices) / (float)slices;
            float p[3];
            suzanne_displace(sp * std::cos(th), cp, sp * std::sin(th), p);
            size_t idx = ((size_t)r * (slices + 1u) + s) * 3u;
            pts[idx + 0u] = cx + p[0] * scale;
            pts[idx + 1u] = cy + p[1] * scale;
            pts[idx + 2u] = cz + p[2] * scale;
        }
    }
    auto emit_outward = [&](uint32_t i0, uint32_t i1, uint32_t i2) {
        const float* p0 = &pts[(size_t)i0 * 3u];
        const float* p1 = &pts[(size_t)i1 * 3u];
        const float* p2 = &pts[(size_t)i2 * 3u];
        float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
        float e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
        float fn[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                       e1[0] * e2[1] - e1[1] * e2[0]};
        float cc[3] = {(p0[0] + p1[0] + p2[0]) / 3.0f - cx,
                       (p0[1] + p1[1] + p2[1]) / 3.0f - cy,
                       (p0[2] + p1[2] + p2[2]) / 3.0f - cz};
        if (fn[0] * cc[0] + fn[1] * cc[1] + fn[2] * cc[2] < 0.0f) {
            CHECK(sage_rt_scene_add_triangle_mat(sc, p0, p2, p1, mat) == SAGE_OK);
        } else {
            CHECK(sage_rt_scene_add_triangle_mat(sc, p0, p1, p2, mat) == SAGE_OK);
        }
    };
    for (uint32_t r = 0u; r < stacks; ++r) {
        for (uint32_t s = 0u; s < slices; ++s) {
            uint32_t a = r * (slices + 1u) + s;
            uint32_t b = a + slices + 1u;
            if (r > 0u) emit_outward(a, a + 1u, b);
            if (r + 1u < stacks) emit_outward(a + 1u, b + 1u, b);
        }
    }
}

static void test_transport_convergence_and_volumes() {
    auto eval_furnace = [](SageMaterialDesc desc, int rw_sss, uint32_t spp, uint32_t max_b) -> float {
        auto lib = sage_material_lib_create(nullptr, nullptr);
        auto sc = sage_rt_scene_create(16, nullptr);
        CHECK(sage_rt_scene_set_material_lib(sc, lib) == SAGE_OK);
        auto mat = add(lib, desc);
        float c[3] = {0, 0, 0};
        CHECK(sage_rt_scene_add_sphere_mat(sc, c, 1.0f, mat) == SAGE_OK);
        CHECK(sage_rt_scene_build(sc) == SAGE_OK);
        auto cfg = sage_rt_config_default();
        cfg.width = cfg.height = 1;
        cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
        auto rt = sage_rt_create(&cfg, nullptr);
        SageRtFrameBuffers b = {};
        CHECK(sage_rt_buffers_alloc(1, 1, nullptr, &b) == SAGE_OK);
        SageRtFrameParams p = {};
        p.cam_pos[2] = 3.0f; p.cam_forward[2] = -1.0f; p.cam_right[0] = p.cam_up[1] = 1.0f;
        p.fov_y_rad = 0.8f; p.max_bounces = max_b; p.samples_per_pixel = spp;
        p.enable_random_walk_sss = rw_sss;
        p.sun_dir[1] = 1.0f;
        for (int k = 0; k < 3; ++k) { p.sky_zenith[k] = p.sky_horizon[k] = 1.0f; p.sun_color[k] = 0.0f; }
        CHECK(sage_rt_trace_frame(rt, sc, &p, &b) == SAGE_OK);
        float val = (b.noisy_radiance_rgba[0] + b.noisy_radiance_rgba[1] + b.noisy_radiance_rgba[2]) / 3.0f;
        sage_rt_buffers_free(&b, nullptr);
        sage_rt_destroy(rt);
        sage_rt_scene_destroy(sc);
        sage_material_lib_destroy(lib);
        return val;
    };

    /* 1. White-furnace energy conservation across metallic (Kulla-Conty), clearcoat, glass, and RW-BSSRDF */
    auto m_metal = sage_material_desc_default();
    m_metal.metallic = 1.0f; m_metal.roughness = 0.6f; m_metal.anisotropy = 0.7f;
    m_metal.base_color[0] = m_metal.base_color[1] = m_metal.base_color[2] = 1.0f;
    m_metal.f82_tint[0] = m_metal.f82_tint[1] = m_metal.f82_tint[2] = 1.0f;
    float f_metal = eval_furnace(m_metal, 0, 1024u, 8u);
    std::printf("M18 white furnace (aniso conductor KC): %.4f\n", f_metal);
    CHECK(std::fabs(f_metal - 1.0f) < 0.06f);

    auto m_coat = sage_material_desc_default();
    m_coat.base_color[0] = m_coat.base_color[1] = m_coat.base_color[2] = 1.0f;
    m_coat.roughness = 0.5f; m_coat.coat_weight = 1.0f; m_coat.coat_roughness = 0.2f;
    m_coat.ior = 1.5f; m_coat.coat_ior = 1.5f;
    float f_coat = eval_furnace(m_coat, 0, 1024u, 8u);
    std::printf("M18 white furnace (clearcoat dielectric): %.4f\n", f_coat);
    CHECK(f_coat >= 0.82f && f_coat <= 1.03f);

    auto m_glass = sage_material_desc_default();
    m_glass.base_color[0] = m_glass.base_color[1] = m_glass.base_color[2] = 1.0f;
    m_glass.transmission = 1.0f; m_glass.roughness = 0.0f; m_glass.ior = 1.5f;
    m_glass.attenuation_distance_m = 0.0f;
    float f_glass = eval_furnace(m_glass, 0, 1024u, 12u);
    std::printf("M18 white furnace (refractive glass): %.4f\n", f_glass);
    CHECK(std::fabs(f_glass - 1.0f) < 0.06f);

    auto m_sss = sage_material_desc_default();
    m_sss.base_color[0] = m_sss.base_color[1] = m_sss.base_color[2] = 1.0f;
    m_sss.subsurface_weight = 1.0f;
    m_sss.subsurface_color[0] = m_sss.subsurface_color[1] = m_sss.subsurface_color[2] = 1.0f;
    m_sss.subsurface_radius_m[0] = m_sss.subsurface_radius_m[1] = m_sss.subsurface_radius_m[2] = 1.0f;
    m_sss.subsurface_scale_m = 0.35f; m_sss.ior = 1.3f; m_sss.roughness = 0.25f;
    float f_sss = eval_furnace(m_sss, 1, 1024u, 10u);
    std::printf("M18 white furnace (RW-BSSRDF unit albedo): %.4f\n", f_sss);
    CHECK(std::fabs(f_sss - 1.0f) < 0.08f);

    /* 2. Convergence check: error against 2048-SPP reference drops from 16 -> 64 -> 256 SPP */
    {
        auto lib = sage_material_lib_create(nullptr, nullptr);
        auto sc = sage_rt_scene_create(16, nullptr);
        CHECK(sage_rt_scene_set_material_lib(sc, lib) == SAGE_OK);
        auto m = sage_material_desc_default();
        m.base_color[0] = 0.8f; m.base_color[1] = 0.35f; m.base_color[2] = 0.15f;
        m.roughness = 0.35f; m.coat_weight = 0.6f; m.coat_roughness = 0.12f;
        auto mat = add(lib, m);
        float c[3] = {0, 0, 0};
        CHECK(sage_rt_scene_add_sphere_mat(sc, c, 1.0f, mat) == SAGE_OK);
        CHECK(sage_rt_scene_build(sc) == SAGE_OK);
        auto cfg = sage_rt_config_default();
        cfg.width = 16; cfg.height = 8; cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
        auto rt = sage_rt_create(&cfg, nullptr);
        SageRtFrameBuffers bref = {}, bcur = {};
        CHECK(sage_rt_buffers_alloc(16, 8, nullptr, &bref) == SAGE_OK);
        CHECK(sage_rt_buffers_alloc(16, 8, nullptr, &bcur) == SAGE_OK);
        auto p = params();
        p.cam_pos[1] = 0.0f; p.cam_pos[2] = 2.6f; p.max_bounces = 6u;
        p.samples_per_pixel = 1024u;
        CHECK(sage_rt_trace_frame(rt, sc, &p, &bref) == SAGE_OK);
        float err16 = 0, err64 = 0, err256 = 0, ps = 0;
        p.samples_per_pixel = 16u; CHECK(sage_rt_trace_frame(rt, sc, &p, &bcur) == SAGE_OK);
        sage_rt_hw_compare_psnr(bref.noisy_radiance_rgba, bcur.noisy_radiance_rgba, 16, 8, &err16, &ps);
        p.samples_per_pixel = 64u; CHECK(sage_rt_trace_frame(rt, sc, &p, &bcur) == SAGE_OK);
        sage_rt_hw_compare_psnr(bref.noisy_radiance_rgba, bcur.noisy_radiance_rgba, 16, 8, &err64, &ps);
        p.samples_per_pixel = 256u; CHECK(sage_rt_trace_frame(rt, sc, &p, &bcur) == SAGE_OK);
        sage_rt_hw_compare_psnr(bref.noisy_radiance_rgba, bcur.noisy_radiance_rgba, 16, 8, &err256, &ps);
        std::printf("M18 MC convergence RMSE: 16spp=%.5f -> 64spp=%.5f -> 256spp=%.5f\n", err16, err64, err256);
        CHECK(err64 < err16 && err256 < err64);
        sage_rt_buffers_free(&bref, nullptr); sage_rt_buffers_free(&bcur, nullptr);
        sage_rt_destroy(rt); sage_rt_scene_destroy(sc); sage_material_lib_destroy(lib);
    }

    /* 3. In-volume direct-light NEE on an index-matched participating volume (surface N.L == 0) */
    {
        auto lib = sage_material_lib_create(nullptr, nullptr);
        auto sc = sage_rt_scene_create(16, nullptr);
        CHECK(sage_rt_scene_set_material_lib(sc, lib) == SAGE_OK);
        auto m = sage_material_desc_default();
        m.ior = 1.0f; m.roughness = 1.0f;
        m.subsurface_weight = 1.0f;
        m.subsurface_color[0] = m.subsurface_color[1] = m.subsurface_color[2] = 0.95f;
        m.subsurface_radius_m[0] = m.subsurface_radius_m[1] = m.subsurface_radius_m[2] = 1.0f;
        m.subsurface_scale_m = 0.55f; m.subsurface_anisotropy = 0.25f;
        auto vol = add(lib, m);
        float c[3] = {0, 0, 0};
        CHECK(sage_rt_scene_add_sphere_mat(sc, c, 1.0f, vol) == SAGE_OK);
        CHECK(sage_rt_scene_build(sc) == SAGE_OK);
        auto cfg = sage_rt_config_default();
        cfg.width = cfg.height = 1; cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
        auto rt = sage_rt_create(&cfg, nullptr);
        SageRtFrameBuffers b = {};
        CHECK(sage_rt_buffers_alloc(1, 1, nullptr, &b) == SAGE_OK);
        SageRtFrameParams p = {};
        p.cam_pos[2] = 3.0f; p.cam_forward[2] = -1.0f; p.cam_right[0] = p.cam_up[1] = 1.0f;
        p.fov_y_rad = 0.8f; p.max_bounces = 6u; p.samples_per_pixel = 1024u; p.enable_random_walk_sss = 1;
        p.sun_dir[1] = 1.0f; /* orthogonal to hit normal (0,0,1): strictly in-volume NEE! */
        p.sun_color[0] = p.sun_color[1] = p.sun_color[2] = 4.0f;
        CHECK(sage_rt_trace_frame(rt, sc, &p, &b) == SAGE_OK);
        float vol_lit = b.noisy_radiance_rgba[0];
        p.sun_color[0] = p.sun_color[1] = p.sun_color[2] = 0.0f;
        CHECK(sage_rt_trace_frame(rt, sc, &p, &b) == SAGE_OK);
        float vol_dark = b.noisy_radiance_rgba[0];
        std::printf("M18 in-volume NEE (index-matched HG): lit=%.5f dark=%.5f\n", vol_lit, vol_dark);
        CHECK(vol_lit > 0.08f && vol_lit < 3.0f && vol_dark < 1e-5f);
        sage_rt_buffers_free(&b, nullptr); sage_rt_destroy(rt);
        sage_rt_scene_destroy(sc); sage_material_lib_destroy(lib);
    }

    /* 4. Nested-volume boundary: Jade RW-BSSRDF enclosed inside Refractive Glass box */
    {
        auto lib = sage_material_lib_create(nullptr, nullptr);
        auto sc = sage_rt_scene_create(64, nullptr);
        CHECK(sage_rt_scene_set_material_lib(sc, lib) == SAGE_OK);
        auto mg = sage_material_desc_default();
        mg.transmission = 1.0f; mg.roughness = 0.0f; mg.ior = 1.5f;
        mg.base_color[0] = mg.base_color[1] = mg.base_color[2] = 1.0f;
        auto glass = add(lib, mg);
        auto mj = sage_material_desc_default();
        mj.subsurface_weight = 0.9f; mj.subsurface_scale_m = 0.25f; mj.ior = 1.38f; mj.roughness = 0.2f;
        mj.subsurface_radius_m[0] = 0.20f; mj.subsurface_radius_m[1] = 0.55f; mj.subsurface_radius_m[2] = 0.22f;
        mj.base_color[0] = 0.15f; mj.base_color[1] = 0.78f; mj.base_color[2] = 0.30f;
        mj.subsurface_color[0] = 0.15f; mj.subsurface_color[1] = 0.85f; mj.subsurface_color[2] = 0.32f;
        auto jade = add(lib, mj);
        box(sc, 0, 0, 0, 1.0f, 1.0f, 1.0f, glass);
        float c[3] = {0, 0, 0};
        CHECK(sage_rt_scene_add_sphere_mat(sc, c, 0.55f, jade) == SAGE_OK);
        CHECK(sage_rt_scene_build(sc) == SAGE_OK);
        auto cfg = sage_rt_config_default();
        cfg.width = cfg.height = 1; cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
        auto rt = sage_rt_create(&cfg, nullptr);
        SageRtFrameBuffers b = {};
        CHECK(sage_rt_buffers_alloc(1, 1, nullptr, &b) == SAGE_OK);
        SageRtFrameParams p = {};
        p.cam_pos[2] = 3.0f; p.cam_forward[2] = -1.0f; p.cam_right[0] = p.cam_up[1] = 1.0f;
        p.fov_y_rad = 0.8f; p.max_bounces = 10u; p.samples_per_pixel = 512u; p.enable_random_walk_sss = 1;
        p.sun_dir[1] = 0.7f; p.sun_dir[2] = 0.71414284f;
        for (int k = 0; k < 3; ++k) { p.sun_color[k] = 1.5f; p.sky_zenith[k] = p.sky_horizon[k] = 0.8f; }
        CHECK(sage_rt_trace_frame(rt, sc, &p, &b) == SAGE_OK);
        float r = b.noisy_radiance_rgba[0], g = b.noisy_radiance_rgba[1], bl = b.noisy_radiance_rgba[2];
        std::printf("M18 nested volume (jade inside glass): rgb=(%.4f, %.4f, %.4f)\n", r, g, bl);
        CHECK(std::isfinite(r) && std::isfinite(g) && std::isfinite(bl));
        CHECK(g > r * 1.4f && g > bl * 1.2f && g > 0.20f);
        sage_rt_buffers_free(&b, nullptr); sage_rt_destroy(rt);
        sage_rt_scene_destroy(sc); sage_material_lib_destroy(lib);
    }
}

static void test_albedo_demodulation(SageDenoiserBackendKind kind, SageGpuDevice* gpu = nullptr,
                                     const SageShaderAssetView* sh = nullptr) {
    const uint32_t W = 16u, H = 8u;
    SageRtFrameBuffers b = {};
    CHECK(sage_rt_buffers_alloc(W, H, nullptr, &b) == SAGE_OK);
    auto fill_frame = [&](uint32_t frame) {
        for (uint32_t y = 0u; y < H; ++y) {
            for (uint32_t x = 0u; x < W; ++x) {
                uint32_t i = y * W + x;
                bool left = (x < W / 2u);
                float alb[3] = {left ? 0.90f : 0.12f, left ? 0.12f : 0.90f, 0.12f};
                float noisy_light = (((x + y + frame) & 1u) != 0u) ? 1.30f : 0.70f; /* mean 1.0 */
                for (int k = 0; k < 3; ++k) {
                    b.diffuse_albedo_rgba[4 * i + k] = alb[k];
                    b.specular_albedo_rgba[4 * i + k] = 1.0f;
                    b.diffuse_radiance_rgba[4 * i + k] = alb[k] * noisy_light;
                    b.specular_radiance_rgba[4 * i + k] = 0.0f;
                    b.transmission_radiance_rgba[4 * i + k] = 0.0f;
                    b.noisy_radiance_rgba[4 * i + k] = alb[k] * noisy_light;
                    b.gbuf_albedo_depth[4 * i + k] = alb[k];
                }
                b.diffuse_albedo_rgba[4 * i + 3] = 1.0f;
                b.specular_albedo_rgba[4 * i + 3] = 1.0f;
                b.diffuse_radiance_rgba[4 * i + 3] = 1.0f;
                b.specular_radiance_rgba[4 * i + 3] = 1.0f;
                b.transmission_radiance_rgba[4 * i + 3] = 1.0f;
                b.noisy_radiance_rgba[4 * i + 3] = 1.0f;
                b.gbuf_normal_rough[4 * i + 2] = 1.0f;
                b.gbuf_normal_rough[4 * i + 3] = 0.8f;
                b.gbuf_albedo_depth[4 * i + 3] = 2.0f;
                b.lobe_id_mask[i] = SAGE_RT_LOBE_DIFFUSE;
            }
        }
    };
    auto cfg = sage_denoise_config_default();
    cfg.width = W; cfg.height = H; cfg.preferred_backend = kind;
    cfg.gpu = gpu; cfg.compute_shader = sh; cfg.temporal_alpha = 0.5f;
    cfg.enable_albedo_demodulation = 1;
    auto dn_on = sage_denoise_create(&cfg, nullptr);
    CHECK(dn_on);
    std::vector<float> out_on(W * H * 4u);
    fill_frame(0u);
    CHECK(sage_denoise_run(dn_on, &b, out_on.data()) == SAGE_OK);
    fill_frame(1u);
    CHECK(sage_denoise_run(dn_on, &b, out_on.data()) == SAGE_OK);

    cfg.enable_albedo_demodulation = 0;
    auto dn_off = sage_denoise_create(&cfg, nullptr);
    CHECK(dn_off);
    std::vector<float> out_off(W * H * 4u);
    fill_frame(0u);
    CHECK(sage_denoise_run(dn_off, &b, out_off.data()) == SAGE_OK);
    fill_frame(1u);
    CHECK(sage_denoise_run(dn_off, &b, out_off.data()) == SAGE_OK);

    /* Across the sharp red/green albedo boundary (x=7 vs x=8), demodulation must preserve contrast */
    uint32_t row = H / 2u;
    uint32_t iL = row * W + (W / 2u - 1u);
    uint32_t iR = row * W + (W / 2u);
    float contrast_on = (out_on[4 * iL + 0] - out_on[4 * iL + 1]) + (out_on[4 * iR + 1] - out_on[4 * iR + 0]);
    float contrast_off = (out_off[4 * iL + 0] - out_off[4 * iL + 1]) + (out_off[4 * iR + 1] - out_off[4 * iR + 0]);
    float min_contrast = (kind == SAGE_DENOISER_NPU_RK3588) ? 1.20f : 1.45f;
    std::printf("M18 albedo demodulation (backend %d): edge contrast on=%.4f vs off=%.4f (L=[%.3f,%.3f] R=[%.3f,%.3f])\n",
                int(kind), contrast_on, contrast_off, out_on[4 * iL + 0], out_on[4 * iL + 1],
                out_on[4 * iR + 0], out_on[4 * iR + 1]);
    CHECK(contrast_on >= min_contrast && contrast_on > contrast_off + 0.10f);

    /* Verify lighting variance is reduced in the flat left half */
    float var_in = 0.0f, var_out = 0.0f;
    for (uint32_t y = 1u; y < H - 1u; ++y) {
        for (uint32_t x = 1u; x < W / 2u - 1u; ++x) {
            uint32_t i = y * W + x;
            float di = b.noisy_radiance_rgba[4 * i + 0] - 0.90f;
            float do_ = out_on[4 * i + 0] - 0.90f;
            var_in += di * di; var_out += do_ * do_;
        }
    }
    CHECK(var_out < var_in * 0.25f);

    sage_denoise_destroy(dn_off);
    sage_denoise_destroy(dn_on);
    sage_rt_buffers_free(&b, nullptr);
}

static void test_cornell_suzanne_exit(SageGpuDevice* vk_dev, const SageShaderAssetView* vk_sh,
                                      SageRayTracer* /*unused_metal*/) {
    auto lib = sage_material_lib_create(nullptr, nullptr);
    auto sc = sage_rt_scene_create(2048, nullptr);
    CHECK(sage_rt_scene_set_material_lib(sc, lib) == SAGE_OK);

    /* Watertight Cornell Box walls + overhead emissive panel */
    auto m_white = sage_material_desc_default();
    m_white.base_color[0] = m_white.base_color[1] = m_white.base_color[2] = 0.78f;
    m_white.roughness = 0.92f;
    auto mat_white = add(lib, m_white);

    auto m_red = m_white;
    m_red.base_color[0] = 0.72f; m_red.base_color[1] = 0.08f; m_red.base_color[2] = 0.08f;
    auto mat_red = add(lib, m_red);

    auto m_green = m_white;
    m_green.base_color[0] = 0.08f; m_green.base_color[1] = 0.65f; m_green.base_color[2] = 0.12f;
    auto mat_green = add(lib, m_green);

    auto m_light = sage_material_desc_default();
    m_light.base_color[0] = m_light.base_color[1] = m_light.base_color[2] = 0.0f;
    m_light.emissive_color[0] = 1.0f; m_light.emissive_color[1] = 0.94f; m_light.emissive_color[2] = 0.82f;
    m_light.emissive_strength = 5.5f;
    auto mat_light = add(lib, m_light);

    /* 6 Exit-Criterion Hero Materials */
    auto m_gold = sage_material_desc_default();
    m_gold.base_color[0] = 0.94f; m_gold.base_color[1] = 0.72f; m_gold.base_color[2] = 0.24f;
    m_gold.metallic = 1.0f; m_gold.roughness = 0.24f; m_gold.anisotropy = 0.75f;
    auto mat_gold = add(lib, m_gold);

    auto m_velvet = sage_material_desc_default();
    m_velvet.base_color[0] = 0.26f; m_velvet.base_color[1] = 0.04f; m_velvet.base_color[2] = 0.12f;
    m_velvet.roughness = 0.85f; m_velvet.sheen_weight = 0.90f; m_velvet.sheen_roughness = 0.35f;
    m_velvet.sheen_color[0] = 0.85f; m_velvet.sheen_color[1] = 0.35f; m_velvet.sheen_color[2] = 0.55f;
    auto mat_velvet = add(lib, m_velvet);

    auto m_paint = sage_material_desc_default();
    m_paint.base_color[0] = 0.72f; m_paint.base_color[1] = 0.03f; m_paint.base_color[2] = 0.03f;
    m_paint.roughness = 0.42f; m_paint.coat_weight = 1.0f; m_paint.coat_roughness = 0.06f; m_paint.coat_ior = 1.55f;
    auto mat_paint = add(lib, m_paint);

    auto m_glass = sage_material_desc_default();
    m_glass.base_color[0] = m_glass.base_color[1] = m_glass.base_color[2] = 1.0f;
    m_glass.transmission = 1.0f; m_glass.roughness = 0.03f; m_glass.ior = 1.52f;
    m_glass.dispersion = 0.60f;
    m_glass.attenuation_color[0] = 0.85f; m_glass.attenuation_color[1] = 0.96f; m_glass.attenuation_color[2] = 1.0f;
    m_glass.attenuation_distance_m = 1.2f;
    auto mat_glass = add(lib, m_glass);

    auto m_jade = sage_material_desc_default();
    m_jade.base_color[0] = 0.18f; m_jade.base_color[1] = 0.76f; m_jade.base_color[2] = 0.34f;
    m_jade.roughness = 0.22f; m_jade.ior = 1.38f;
    m_jade.subsurface_weight = 0.90f; m_jade.subsurface_scale_m = 0.25f; m_jade.subsurface_anisotropy = 0.25f;
    m_jade.subsurface_radius_m[0] = 0.18f; m_jade.subsurface_radius_m[1] = 0.45f; m_jade.subsurface_radius_m[2] = 0.22f;
    m_jade.subsurface_color[0] = 0.20f; m_jade.subsurface_color[1] = 0.85f; m_jade.subsurface_color[2] = 0.36f;
    auto mat_jade = add(lib, m_jade);

    auto m_wax = sage_material_desc_default();
    m_wax.base_color[0] = 0.92f; m_wax.base_color[1] = 0.66f; m_wax.base_color[2] = 0.34f;
    m_wax.roughness = 0.28f; m_wax.ior = 1.35f;
    m_wax.subsurface_weight = 0.90f; m_wax.subsurface_scale_m = 0.25f; m_wax.subsurface_anisotropy = 0.30f;
    m_wax.subsurface_radius_m[0] = 0.45f; m_wax.subsurface_radius_m[1] = 0.28f; m_wax.subsurface_radius_m[2] = 0.15f;
    m_wax.subsurface_color[0] = 0.96f; m_wax.subsurface_color[1] = 0.68f; m_wax.subsurface_color[2] = 0.32f;
    auto mat_wax = add(lib, m_wax);

    /* Cornell Box enclosure */
    box(sc, 0.0f, -0.10f, 0.0f, 2.8f, 0.10f, 2.8f, mat_white);  /* floor */
    box(sc, 0.0f,  3.50f, 0.0f, 2.8f, 0.10f, 2.8f, mat_white);  /* ceiling */
    box(sc, 0.0f,  1.70f, -2.5f, 2.8f, 1.80f, 0.10f, mat_white);/* back wall */
    box(sc, -2.7f, 1.70f, 0.0f, 0.10f, 1.80f, 2.8f, mat_red);   /* left red wall */
    box(sc,  2.7f, 1.70f, 0.0f, 0.10f, 1.80f, 2.8f, mat_green); /* right green wall */
    box(sc, 0.0f,  3.36f, -0.3f, 1.10f, 0.04f, 0.90f, mat_light);/* ceiling area light */

    /* Sculpted watertight Suzanne meshes + dispersive glass mesh in 2 rows */
    add_suzanne(sc, -1.55f, 0.72f, -1.05f, 0.70f, mat_gold);
    add_suzanne(sc,  0.00f, 0.72f, -1.15f, 0.70f, mat_velvet);
    add_suzanne(sc,  1.55f, 0.72f, -1.05f, 0.70f, mat_paint);
    add_suzanne(sc, -1.55f, 0.72f,  0.55f, 0.70f, mat_jade);
    add_suzanne(sc,  0.00f, 0.72f,  0.55f, 0.68f, mat_glass);
    add_suzanne(sc,  1.55f, 0.72f,  0.55f, 0.70f, mat_wax);
    CHECK(sage_rt_scene_build(sc) == SAGE_OK);

    const uint32_t W = 96u, H = 64u;
    SageRtFrameParams p = {};
    p.cam_pos[0] = 0.0f; p.cam_pos[1] = 1.55f; p.cam_pos[2] = 4.55f;
    p.cam_forward[0] = 0.0f; p.cam_forward[1] = -0.14f; p.cam_forward[2] = -0.9901515f;
    p.cam_right[0] = 1.0f; p.cam_right[1] = 0.0f; p.cam_right[2] = 0.0f;
    p.cam_up[0] = 0.0f; p.cam_up[1] = 0.9901515f; p.cam_up[2] = -0.14f;
    p.fov_y_rad = 0.78f;
    p.sun_dir[0] = 0.25f; p.sun_dir[1] = 0.78f; p.sun_dir[2] = 0.5736724f;
    for (int k = 0; k < 3; ++k) {
        p.sun_color[k] = 0.85f;
        p.sky_horizon[k] = 0.22f;
        p.sky_zenith[k] = 0.14f;
    }
    p.max_bounces = 8u;
    p.samples_per_pixel = 128u;
    p.enable_random_walk_sss = 1;
    p.enable_dispersion = 1;

    SageRtFrameBuffers b_cpu = {}, b_metal = {}, b_vk = {};
    CHECK(sage_rt_buffers_alloc(W, H, nullptr, &b_cpu) == SAGE_OK);
    CHECK(sage_rt_buffers_alloc(W, H, nullptr, &b_metal) == SAGE_OK);
    CHECK(sage_rt_buffers_alloc(W, H, nullptr, &b_vk) == SAGE_OK);

    SageJobPoolConfig jc = {4u};
    auto jobs = sage_jobs_create(&jc);
    auto cfg = sage_rt_config_default();
    cfg.width = W; cfg.height = H; cfg.job_pool = jobs;
    cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    auto cpu_rt = sage_rt_create(&cfg, nullptr);
    CHECK(cpu_rt);
    CHECK(sage_rt_trace_frame(cpu_rt, sc, &p, &b_cpu) == SAGE_OK);
    guides(b_cpu);
    for (uint32_t i = 0u; i < W * H; ++i) {
        CHECK(b_cpu.diffuse_albedo_rgba[4 * i + 3] == 1.0f);
        CHECK(b_cpu.specular_albedo_rgba[4 * i + 3] == 1.0f);
    }

    bool have_metal = false, have_vk = false;
    SageRtStats st_m = {}, st_v = {};

    cfg.preferred_backend = SAGE_RT_BACKEND_METAL;
    cfg.job_pool = nullptr;
    auto mtl_rt = sage_rt_create(&cfg, nullptr);
    if (mtl_rt) {
        CHECK(sage_rt_trace_frame(mtl_rt, sc, &p, &b_metal) == SAGE_OK);
        sage_rt_get_stats(mtl_rt, &st_m);
        if (st_m.active_backend == SAGE_RT_BACKEND_METAL) {
            have_metal = true;
            CHECK(st_m.gpu_bytes_used > 0u);
            guides(b_metal);
            float rmse = 0, psnr = 0;
            sage_rt_hw_compare_psnr(b_cpu.noisy_radiance_rgba, b_metal.noisy_radiance_rgba, W, H, &rmse, &psnr);
            std::printf("M18 Cornell/Suzanne 128-SPP Metal 3 / CPU Ref: %.2f dB (RMSE %.6f, %.1f ms, %llu B)\n",
                        psnr, rmse, st_m.trace_time_ms, (unsigned long long)st_m.gpu_bytes_used);
            CHECK(psnr >= 30.0f);
        }
        sage_rt_destroy(mtl_rt);
    }

    if (vk_dev && vk_sh) {
        cfg.preferred_backend = SAGE_RT_BACKEND_VK_COMPUTE;
        cfg.gpu = vk_dev;
        cfg.compute_shader = vk_sh;
        auto vk_rt = sage_rt_create(&cfg, nullptr);
        if (vk_rt) {
            CHECK(sage_rt_trace_frame(vk_rt, sc, &p, &b_vk) == SAGE_OK);
            sage_rt_get_stats(vk_rt, &st_v);
            CHECK(st_v.active_backend == SAGE_RT_BACKEND_VK_COMPUTE && st_v.gpu_bytes_used > 0u);
            have_vk = true;
            guides(b_vk);
            float rmse = 0, psnr = 0;
            sage_rt_hw_compare_psnr(b_cpu.noisy_radiance_rgba, b_vk.noisy_radiance_rgba, W, H, &rmse, &psnr);
            std::printf("M18 Cornell/Suzanne 128-SPP VK Compute / CPU Ref: %.2f dB (RMSE %.6f, %llu B)\n",
                        psnr, rmse, (unsigned long long)st_v.gpu_bytes_used);
            CHECK(psnr >= 30.0f);
            sage_rt_destroy(vk_rt);
        }
    }

    if (have_metal && have_vk) {
        float rmse = 0, psnr = 0;
        sage_rt_hw_compare_psnr(b_metal.noisy_radiance_rgba, b_vk.noisy_radiance_rgba, W, H, &rmse, &psnr);
        std::printf("M18 Cornell/Suzanne 128-SPP Metal 3 / VK Compute: %.2f dB (RMSE %.6f)\n", psnr, rmse);
        CHECK(psnr >= 30.0f);
    }

    sage_rt_destroy(cpu_rt);
    sage_jobs_destroy(jobs);
    sage_rt_buffers_free(&b_cpu, nullptr);
    sage_rt_buffers_free(&b_metal, nullptr);
    sage_rt_buffers_free(&b_vk, nullptr);
    sage_rt_scene_destroy(sc);
    sage_material_lib_destroy(lib);
}

int main(int argc, char** argv) {
    test_reference_lighting();
    test_transport_convergence_and_volumes();
    test_nested_bsdf();
    sage_denoise_npu_register();
    test_denoiser(SAGE_DENOISER_SVGF_CPU);
    test_denoiser(SAGE_DENOISER_NPU_RK3588);
    test_albedo_demodulation(SAGE_DENOISER_SVGF_CPU);
    test_albedo_demodulation(SAGE_DENOISER_NPU_RK3588);
    SageMaterialLib* lib = sage_material_lib_create(nullptr, nullptr);
    CHECK(lib);
    SageRtScene* sc = sage_rt_scene_create(256, nullptr);
    CHECK(sc);
    CHECK(sage_rt_scene_set_material_lib(sc, lib) == SAGE_OK);
    auto m = sage_material_desc_default();
    auto wall = add(lib, m);
    box(sc, 0, -.1f, 0, 4, .1f, 4, wall);
    box(sc, 0, 2, -3, 4, 2, .1f, wall);
    m.base_color[0] = .9f;
    m.base_color[1] = .65f;
    m.base_color[2] = .2f;
    m.metallic = 1;
    m.anisotropy = .7f;
    m.roughness = .2f;
    auto gold = add(lib, m);
    m = sage_material_desc_default();
    m.base_color[0] = .2f;
    m.base_color[1] = .05f;
    m.base_color[2] = .1f;
    m.sheen_weight = .8f;
    auto velvet = add(lib, m);
    m = sage_material_desc_default();
    m.base_color[0] = .65f;
    m.base_color[1] = .02f;
    m.base_color[2] = .02f;
    m.coat_weight = 1;
    auto paint = add(lib, m);
    m = sage_material_desc_default();
    m.transmission = 1;
    m.roughness = .02f;
    m.ior = 1.5f;
    m.dispersion = .5f;
    m.attenuation_color[0] = .8f;
    m.attenuation_color[1] = .95f;
    m.attenuation_distance_m = 1;
    auto glass = add(lib, m);
    m = sage_material_desc_default();
    m.subsurface_weight = .8f;
    m.subsurface_color[0] = .2f;
    m.subsurface_color[1] = .8f;
    m.subsurface_color[2] = .35f;
    m.subsurface_scale_m = .1f;
    auto jade = add(lib, m);
    m.subsurface_color[0] = .9f;
    m.subsurface_color[1] = .6f;
    m.subsurface_color[2] = .3f;
    auto wax = add(lib, m);
    SageMaterialHandle mats[] = {gold, velvet, paint, glass, jade, wax};
    // Keep a small air gap: coincident glass/floor triangles have undefined hit ordering in
    // hardware AS traversal.
    for (int i = 0; i < 6; ++i)
        box(sc, (i - 2.5f) * 1.1f, .925f, 0, .42f, .9f, .5f, mats[i]);
    CHECK(sage_rt_scene_build(sc) == SAGE_OK);
    CHECK(sage_rt_scene_material_count(sc) == 7);
    {
        float ro[] = {0, 2, 0}, rd[] = {0, 0, -1};
        SageRtHit h;
        CHECK(sage_rt_scene_trace_ray(sc, ro, rd, .001f, 20, &h));
        CHECK(h.normal[2] > .9f);
        ro[2] = -3;
        CHECK(sage_rt_scene_trace_ray(sc, ro, rd, .001f, 20, &h));
        CHECK(h.normal[2] < -.9f);
    }
    const unsigned W = 120, H = 80;
    SageRtFrameBuffers cpu = {}, gpu_b = {};
    CHECK(sage_rt_buffers_alloc(W, H, nullptr, &cpu) == SAGE_OK);
    CHECK(sage_rt_buffers_alloc(W, H, nullptr, &gpu_b) == SAGE_OK);
    auto cfg = sage_rt_config_default();
    cfg.width = W;
    cfg.height = H;
    cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    auto p = params();
    test_nested_media(cfg);
    auto rt = sage_rt_create(&cfg, nullptr);
    CHECK(rt);
    CHECK(sage_rt_trace_frame(rt, sc, &p, &cpu) == SAGE_OK);
    guides(cpu);
    sage_rt_metal_register();
    cfg.preferred_backend = SAGE_RT_BACKEND_METAL;
    auto metal = sage_rt_create(&cfg, nullptr);
    SageRtStats stats = {};
    if (metal) {
        CHECK(sage_rt_trace_frame(metal, sc, &p, &gpu_b) == SAGE_OK);
        sage_rt_get_stats(metal, &stats);
        if (stats.active_backend == SAGE_RT_BACKEND_METAL) {
            parity(cpu, gpu_b, "Metal / CPU");
            test_nested_media(cfg);
        } else
            std::puts("SKIP native Metal unavailable");
    }
    if (argc > 2) {
        auto dc = sage_gpu_device_config_default();
        dc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        dc.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        auto dev = sage_gpu_device_create(&dc);
        if (dev) {
            auto vfs = sage_vfs_stdio_create(argv[1], nullptr);
            auto ac = sage_asset_manager_config_default();
            auto am = sage_asset_manager_create(&ac, nullptr);
            CHECK(sage_asset_mount_pack(am, vfs, argv[2]) == SAGE_OK);
            SageAssetHandle h;
            SageShaderAssetView sh;
            CHECK(sage_asset_load(am, "shaders/rt_trace", SAGE_ASSET_SHADER, &h) == SAGE_OK);
            CHECK(sage_asset_get_shader(am, h, &sh) == SAGE_OK);
            cfg.preferred_backend = SAGE_RT_BACKEND_VK_COMPUTE;
            cfg.gpu = dev;
            cfg.compute_shader = &sh;
            auto vk = sage_rt_create(&cfg, nullptr);
            CHECK(vk);
            CHECK(sage_rt_trace_frame(vk, sc, &p, &gpu_b) == SAGE_OK);
            sage_rt_get_stats(vk, &stats);
            CHECK(stats.active_backend == SAGE_RT_BACKEND_VK_COMPUTE);
            parity(cpu, gpu_b, "Vulkan / CPU");
            test_nested_media(cfg);
            auto wall_desc = *sage_material_lib_get(lib, wall);
            wall_desc.base_color[0] = .08f;
            wall_desc.base_color[1] = .2f;
            wall_desc.base_color[2] = .8f;
            uint64_t old_revision = sage_rt_scene_revision(sc);
            CHECK(sage_material_lib_update(lib, wall, &wall_desc) == SAGE_OK);
            CHECK(sage_rt_scene_build(sc) == SAGE_OK && sage_rt_scene_revision(sc) > old_revision);
            auto before =
                std::vector<float>(cpu.noisy_radiance_rgba, cpu.noisy_radiance_rgba + W * H * 4);
            CHECK(sage_rt_trace_frame(rt, sc, &p, &cpu) == SAGE_OK);
            CHECK(std::memcmp(before.data(), cpu.noisy_radiance_rgba, W * H * 4 * sizeof(float)) !=
                  0);
            CHECK(sage_rt_trace_frame(vk, sc, &p, &gpu_b) == SAGE_OK);
            parity(cpu, gpu_b, "Vulkan reload / CPU");
            if (metal) {
                CHECK(sage_rt_trace_frame(metal, sc, &p, &gpu_b) == SAGE_OK);
                parity(cpu, gpu_b, "Metal reload / CPU");
            }
            auto reference_params = p;
            reference_params.samples_per_pixel = 4;
            CHECK(sage_rt_trace_frame(vk, sc, &reference_params, &gpu_b) == SAGE_OK);
            sage_rt_get_stats(vk, &stats);
            CHECK(stats.active_backend == SAGE_RT_BACKEND_VK_COMPUTE && stats.gpu_bytes_used > 0);
            guides(gpu_b);
            if (metal) {
                CHECK(sage_rt_trace_frame(metal, sc, &reference_params, &gpu_b) == SAGE_OK);
                sage_rt_get_stats(metal, &stats);
                if (stats.active_backend == SAGE_RT_BACKEND_METAL) {
                    CHECK(stats.gpu_bytes_used > 0);
                    guides(gpu_b);
                }
            }
            sage_rt_destroy(vk);
            SageAssetHandle dh;
            SageShaderAssetView ds;
            CHECK(sage_asset_load(am, "shaders/rt_svgf", SAGE_ASSET_SHADER, &dh) == SAGE_OK);
            CHECK(sage_asset_get_shader(am, dh, &ds) == SAGE_OK);
            test_denoiser(SAGE_DENOISER_SVGF_VK_COMP, dev, &ds);
            test_albedo_demodulation(SAGE_DENOISER_SVGF_VK_COMP, dev, &ds);
            test_cornell_suzanne_exit(dev, &sh, metal);
            sage_asset_manager_destroy(am);
            sage_vfs_destroy(vfs);
            sage_gpu_device_destroy(dev);
        } else {
            std::puts("SKIP Vulkan unavailable");
            test_cornell_suzanne_exit(nullptr, nullptr, metal);
        }
    } else {
        test_cornell_suzanne_exit(nullptr, nullptr, metal);
    }
    p.samples_per_pixel = 12;
    p.enable_random_walk_sss = 1;
    CHECK(sage_rt_trace_frame(rt, sc, &p, &cpu) == SAGE_OK);
    guides(cpu);
    SageJobPoolConfig jc = {2};
    auto jobs = sage_jobs_create(&jc);
    auto pcfg = sage_rt_config_default();
    pcfg.width = W;
    pcfg.height = H;
    pcfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    pcfg.job_pool = jobs;
    auto parallel = sage_rt_create(&pcfg, nullptr);
    CHECK(parallel);
    CHECK(sage_rt_trace_frame(parallel, sc, &p, &gpu_b) == SAGE_OK);
    CHECK(std::memcmp(cpu.noisy_radiance_rgba, gpu_b.noisy_radiance_rgba,
                      W * H * 4 * sizeof(float)) == 0);
    sage_rt_destroy(parallel);
    sage_jobs_destroy(jobs);
    sage_rt_cuda_register();
    sage_rt_cuda_set_spp(4096);
    CHECK(sage_rt_cuda_get_spp() == 4096);
    sage_rt_cuda_set_spp(8);
    pcfg.preferred_backend = SAGE_RT_BACKEND_CUDA;
    pcfg.job_pool = nullptr;
    auto cuda = sage_rt_create(&pcfg, nullptr);
    CHECK(cuda);
    CHECK(sage_rt_trace_frame(cuda, sc, &p, &gpu_b) == SAGE_OK);
    sage_rt_get_stats(cuda, &stats);
    CHECK(stats.active_backend == SAGE_RT_BACKEND_CPU_REF && stats.gpu_bytes_used == 0);
    CHECK(std::memcmp(cpu.noisy_radiance_rgba, gpu_b.noisy_radiance_rgba,
                      W * H * 4 * sizeof(float)) == 0);
    sage_rt_destroy(cuda);
    sage_rt_destroy(metal);
    sage_rt_destroy(rt);
    sage_rt_buffers_free(&cpu, nullptr);
    sage_rt_buffers_free(&gpu_b, nullptr);
    sage_rt_scene_destroy(sc);
    sage_material_lib_destroy(lib);
    std::printf("M18 failures: %d\n", failures);
    return failures ? 1 : 0;
}
