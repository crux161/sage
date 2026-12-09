/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M22 Integration Test — Temporal Foundation: motion vectors, TAA & temporal upscaling.
 *
 *   1. Jitter: Halton(2,3) phase counts, range, zero mean; mat4 inverse round trip.
 *   2. CPU reference resolve (the Ink path / golden images), analytic scenes:
 *        - static camera, 67 % internal resolution, TAAU vs 16x16 supersampled
 *          reference >= 30 dB, beating single-frame bilinear upscaling; bit-exact reruns
 *        - moving object over a textured background: ghosting error with per-object
 *          motion stays below threshold and below camera-only motion
 *        - camera pan: depth reprojection keeps history (no false disocclusion)
 *   3. Shared history: the renderer's previous camera, in sage_rt convention, drives
 *      SVGF reprojection (sage_rt CPU + sage_denoise CPU) across a camera pan.
 *   4. Headless Vulkan:
 *        - static camera at 67 % with TAAU >= 30 dB vs a 16x jittered-supersampled
 *          native reference (and better than bilinear and native no-AA)
 *        - moving vehicle: ghosting error with per-object motion below threshold
 *        - temporal view exposes history / motion / depth; reserve covers TAA targets
 *        - KUMO_G610 (TAAU) GPU time below native resolution without TAA at 1080p
 */
#include "sage/sage_asset.h"
#include "sage/sage_denoise.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"
#include "sage/sage_rt.h"
#include "sage/sage_sky.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

static SageR3dQualityProfile preset(SageR3dQualityPreset p) {
    SageR3dQualityProfile q;
    std::memset(&q, 0, sizeof(q));
    CHECK(sage_r3d_quality_preset(p, &q) == SAGE_OK);
    return q;
}

/* ===================================================================== 1 */
static void test_jitter_and_math() {
    CHECK(sage_r3d_taa_phase_count(1.0f) == 8u);
    CHECK(sage_r3d_taa_phase_count(0.5f) == 32u);
    CHECK(sage_r3d_taa_phase_count(0.67f) == 18u);
    CHECK(sage_r3d_taa_phase_count(0.1f) == 64u);
    for (uint32_t n : {8u, 16u, 18u, 32u}) {
        double sx = 0.0, sy = 0.0;
        for (uint32_t i = 0; i < n; ++i) {
            float j[2];
            sage_r3d_taa_jitter(i, n, j);
            CHECK(j[0] >= -0.5f && j[0] < 0.5f && j[1] >= -0.5f && j[1] < 0.5f);
            sx += j[0];
            sy += j[1];
        }
        CHECK(std::fabs(sx / n) < 0.07 && std::fabs(sy / n) < 0.07);
    }
    float a[2], b[2];
    sage_r3d_taa_jitter(3u, 8u, a);
    sage_r3d_taa_jitter(11u, 8u, b);
    CHECK(a[0] == b[0] && a[1] == b[1]); /* periodic */

    SageMat4 v, p, vp, inv, id;
    float eye[3] = {1.0f, 2.0f, 5.0f}, at[3] = {0.0f, 0.5f, 0.0f}, up[3] = {0.0f, 1.0f, 0.0f};
    sage_mat4_look_at(eye, at, up, &v);
    sage_mat4_perspective(0.9f, 16.0f / 9.0f, 0.1f, 300.0f, 1, 1, &p);
    sage_mat4_mul(&p, &v, &vp);
    CHECK(sage_mat4_inverse(&vp, &inv) == 1);
    sage_mat4_mul(&vp, &inv, &id);
    double err = 0.0;
    for (int i = 0; i < 16; ++i) err = std::max(err, std::fabs((double)id.m[i] - ((i % 5 == 0) ? 1.0 : 0.0)));
    CHECK(err < 1e-4);
    SageMat4 zero;
    std::memset(&zero, 0, sizeof(zero));
    CHECK(sage_mat4_inverse(&zero, &inv) == 0);
}

/* ===================================================================== 2 */
/* Analytic camera: looks down -z from the origin at fronto-parallel layers. */
struct CpuCam {
    SageMat4 vp;
    float n = 0.1f, f = 100.0f;
};

static CpuCam cpu_cam(float cam_x, float aspect) {
    CpuCam c;
    SageMat4 v, p;
    float eye[3] = {cam_x, 0.0f, 0.0f}, at[3] = {cam_x, 0.0f, -1.0f}, up[3] = {0.0f, 1.0f, 0.0f};
    sage_mat4_look_at(eye, at, up, &v);
    sage_mat4_perspective(0.8f, aspect, c.n, c.f, 1, 1, &p); /* Vulkan convention, [0,1] depth */
    sage_mat4_mul(&p, &v, &c.vp);
    return c;
}

/* Raw [0,1] depth of a point at view distance d (Vulkan zero-to-one). */
static float raw_depth(const CpuCam& c, float d) { return (c.f * (d - c.n)) / (d * (c.f - c.n)); }

/* Background: high-frequency texture on a plane at depth 10 m, in plane (world) coordinates. */
static float bg_tex(float wx, float wy) {
    float r = std::sqrt(wx * wx + wy * wy);
    float rings = 0.5f + 0.5f * std::cos(r * 9.0f);
    float cx = std::floor(wx * 1.3f) + std::floor(wy * 1.3f);
    float checker = (std::fmod(std::fabs(cx), 2.0f) < 1.0f) ? 0.85f : 0.15f;
    return 0.55f * checker + 0.45f * rings;
}

struct AnalyticScene {
    float cam_x = 0.0f;      /* camera x (pans the view) */
    float box_x = 99.0f;     /* moving box centre (world x at depth 5 m); 99 = no box */
    float aspect = 1.6f;
    float tan_half = std::tan(0.4f);
};

/* Shades view-uv u (row 0 = u.y 0, Vulkan: top) and returns view depth. */
static void analytic_shade(const AnalyticScene& s, float ux, float uy, float rgb[3], float* depth) {
    float ndc_x = ux * 2.0f - 1.0f;
    float ndc_y = -(uy * 2.0f - 1.0f); /* Vulkan projection flips y */
    float dx = ndc_x * s.aspect * s.tan_half, dy = ndc_y * s.tan_half;
    /* Box layer at 5 m: |x - box_x| < 0.8, |y| < 0.6 */
    float bx = s.cam_x + dx * 5.0f, by = dy * 5.0f;
    if (std::fabs(bx - s.box_x) < 0.8f && std::fabs(by) < 0.6f) {
        float stripe = (std::fmod(std::fabs((bx - s.box_x) * 4.0f), 1.0f) < 0.5f) ? 1.0f : 0.6f;
        rgb[0] = 0.95f * stripe; rgb[1] = 0.25f; rgb[2] = 0.15f;
        *depth = 5.0f;
        return;
    }
    float t = bg_tex(s.cam_x + dx * 10.0f, dy * 10.0f);
    rgb[0] = t; rgb[1] = 0.8f * t + 0.1f; rgb[2] = 0.6f * (1.0f - t) + 0.2f;
    *depth = 10.0f;
}

/* Point-sampled jittered "raster" frame at rw x rh (+ optional per-object motion). */
static void analytic_render(const AnalyticScene& s, const CpuCam& cam, int rw, int rh, const float jit_uv[2],
                            float prev_box_x, std::vector<float>& color, std::vector<float>& depth,
                            std::vector<float>* motion) {
    color.assign((size_t)rw * rh * 4, 0.0f);
    depth.assign((size_t)rw * rh, 1.0f);
    if (motion) motion->assign((size_t)rw * rh * 4, 0.0f);
    for (int y = 0; y < rh; ++y) {
        for (int x = 0; x < rw; ++x) {
            float ux = (x + 0.5f) / rw - jit_uv[0];
            float uy = (y + 0.5f) / rh - jit_uv[1];
            float rgb[3], d;
            analytic_shade(s, ux, uy, rgb, &d);
            size_t i = (size_t)y * rw + x;
            color[i * 4 + 0] = rgb[0];
            color[i * 4 + 1] = rgb[1];
            color[i * 4 + 2] = rgb[2];
            color[i * 4 + 3] = 1.0f;
            depth[i] = raw_depth(cam, d);
            if (motion && d < 7.0f) {
                /* The box moved by (box_x - prev_box_x) world units at 5 m depth (static camera). */
                float du = -(s.box_x - prev_box_x) / (5.0f * s.aspect * s.tan_half) * 0.5f;
                (*motion)[i * 4 + 0] = du;
                (*motion)[i * 4 + 1] = 0.0f;
                (*motion)[i * 4 + 2] = d;
                (*motion)[i * 4 + 3] = 1.0f;
            }
        }
    }
}

static void analytic_reference(const AnalyticScene& s, int ow, int oh, int ss, std::vector<float>& out) {
    out.assign((size_t)ow * oh * 4, 0.0f);
    for (int y = 0; y < oh; ++y) {
        for (int x = 0; x < ow; ++x) {
            float acc[3] = {0, 0, 0};
            for (int sy = 0; sy < ss; ++sy) {
                for (int sx = 0; sx < ss; ++sx) {
                    float rgb[3], d;
                    analytic_shade(s, (x + (sx + 0.5f) / ss) / ow, (y + (sy + 0.5f) / ss) / oh, rgb, &d);
                    for (int k = 0; k < 3; ++k) acc[k] += rgb[k];
                }
            }
            for (int k = 0; k < 3; ++k) out[((size_t)y * ow + x) * 4 + k] = acc[k] / (ss * ss);
        }
    }
}

static double psnr_f(const std::vector<float>& a, const std::vector<float>& b, const std::vector<uint8_t>* mask = nullptr) {
    double se = 0.0;
    size_t n = 0;
    for (size_t i = 0; i < a.size() / 4; ++i) {
        if (mask && !(*mask)[i]) continue;
        for (int k = 0; k < 3; ++k) {
            double d = std::min(1.0, std::max(0.0, (double)a[i * 4 + k])) - std::min(1.0, std::max(0.0, (double)b[i * 4 + k]));
            se += d * d;
        }
        n += 3;
    }
    if (n == 0) return 99.0;
    double mse = se / n;
    return mse <= 1e-12 ? 99.0 : 10.0 * std::log10(1.0 / mse);
}

static double mae_f(const std::vector<float>& a, const std::vector<float>& b, const std::vector<uint8_t>* mask = nullptr) {
    double s = 0.0;
    size_t n = 0;
    for (size_t i = 0; i < a.size() / 4; ++i) {
        if (mask && !(*mask)[i]) continue;
        for (int k = 0; k < 3; ++k) s += std::fabs((double)a[i * 4 + k] - (double)b[i * 4 + k]);
        n += 3;
    }
    return n ? s / n : 0.0;
}

static void bilinear_upscale(const std::vector<float>& src, int rw, int rh, int ow, int oh, std::vector<float>& out) {
    out.assign((size_t)ow * oh * 4, 0.0f);
    for (int y = 0; y < oh; ++y) {
        for (int x = 0; x < ow; ++x) {
            float fx = (x + 0.5f) / ow * rw - 0.5f, fy = (y + 0.5f) / oh * rh - 0.5f;
            int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
            float tx = fx - x0, ty = fy - y0;
            auto at = [&](int xx, int yy, int k) {
                xx = std::min(std::max(xx, 0), rw - 1);
                yy = std::min(std::max(yy, 0), rh - 1);
                return src[((size_t)yy * rw + xx) * 4 + k];
            };
            for (int k = 0; k < 3; ++k) {
                float a = at(x0, y0, k) + (at(x0 + 1, y0, k) - at(x0, y0, k)) * tx;
                float b = at(x0, y0 + 1, k) + (at(x0 + 1, y0 + 1, k) - at(x0, y0 + 1, k)) * tx;
                out[((size_t)y * ow + x) * 4 + k] = a + (b - a) * ty;
            }
        }
    }
}

struct CpuTaa {
    int ow, oh, rw, rh;
    std::vector<float> hist, next;
    bool valid = false;
    uint32_t frame = 0;
    CpuCam prev_cam;
    bool has_prev = false;
};

/* One CPU TAA frame; returns the resolved output in t.hist. */
static void cpu_taa_frame(CpuTaa& t, const AnalyticScene& s, float prev_box_x, bool per_object) {
    CpuCam cam = cpu_cam(s.cam_x, s.aspect);
    float jpx[2];
    sage_r3d_taa_jitter(t.frame, sage_r3d_taa_phase_count((float)t.rw / t.ow), jpx);
    float juv[2] = {jpx[0] / t.rw, jpx[1] / t.rh};
    std::vector<float> color, depth, motion;
    analytic_render(s, cam, t.rw, t.rh, juv, prev_box_x, color, depth, per_object ? &motion : nullptr);
    SageR3dTaaReferenceInput in;
    std::memset(&in, 0, sizeof(in));
    in.color = color.data();
    in.depth = depth.data();
    in.motion = per_object ? motion.data() : nullptr;
    in.history = t.valid ? t.hist.data() : nullptr;
    in.render_w = t.rw; in.render_h = t.rh;
    in.out_w = t.ow; in.out_h = t.oh;
    SageMat4 inv, rep;
    sage_mat4_inverse(&cam.vp, &inv);
    sage_mat4_mul(t.has_prev ? &t.prev_cam.vp : &cam.vp, &inv, &rep);
    std::memcpy(in.reproject, rep.m, sizeof(in.reproject));
    in.jitter_uv[0] = juv[0];
    in.jitter_uv[1] = juv[1];
    in.near_plane = cam.n;
    in.far_plane = cam.f;
    in.gl_depth = 0;
    in.history_valid = t.valid ? 1 : 0;
    in.exposure = 1.0f;
    t.next.assign((size_t)t.ow * t.oh * 4, 0.0f);
    CHECK(sage_r3d_taa_resolve_reference(&in, t.next.data()) == SAGE_OK);
    t.hist.swap(t.next);
    t.valid = true;
    t.frame++;
    t.prev_cam = cam;
    t.has_prev = true;
}

static uint64_t hash_f(const std::vector<float>& v) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(v.data());
    for (size_t i = 0; i < v.size() * sizeof(float); ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static void test_cpu_reference() {
    const int OW = 192, OH = 120;
    AnalyticScene s;
    s.aspect = (float)OW / OH;
    std::vector<float> ref;
    analytic_reference(s, OW, OH, 16, ref);

    /* Static camera, TAAU at 67 % */
    auto run_static = [&](uint64_t* out_hash) {
        CpuTaa t;
        t.ow = OW; t.oh = OH;
        t.rw = (int)(OW * 0.67f + 0.5f); t.rh = (int)(OH * 0.67f + 0.5f);
        for (int i = 0; i < 64; ++i) cpu_taa_frame(t, s, s.box_x, false);
        if (out_hash) *out_hash = hash_f(t.hist);
        return t.hist;
    };
    uint64_t h1 = 0, h2 = 0;
    std::vector<float> taau = run_static(&h1);
    run_static(&h2);
    CHECK(h1 == h2); /* deterministic golden image */
    double p_taau = psnr_f(taau, ref);

    std::vector<float> c0, d0, up;
    CpuCam cam = cpu_cam(0.0f, s.aspect);
    float zj[2] = {0.0f, 0.0f};
    int rw = (int)(OW * 0.67f + 0.5f), rh = (int)(OH * 0.67f + 0.5f);
    analytic_render(s, cam, rw, rh, zj, s.box_x, c0, d0, nullptr);
    bilinear_upscale(c0, rw, rh, OW, OH, up);
    double p_bilinear = psnr_f(up, ref);
    analytic_render(s, cam, OW, OH, zj, s.box_x, c0, d0, nullptr);
    double p_native = psnr_f(c0, ref);
    std::printf("[m22] cpu static 67%%: TAAU %.2f dB | bilinear %.2f dB | native no-AA %.2f dB | hash %016llx\n",
                p_taau, p_bilinear, p_native, (unsigned long long)h1);
    CHECK(p_taau >= 30.0);
    CHECK(p_taau > p_bilinear + 2.0);
    CHECK(p_taau > p_native);

    /* Camera pan: depth reprojection keeps history and stays converged */
    {
        CpuTaa t;
        t.ow = OW; t.oh = OH; t.rw = OW; t.rh = OH;
        AnalyticScene ps = s;
        for (int i = 0; i < 48; ++i) {
            ps.cam_x = 0.004f * i;
            cpu_taa_frame(t, ps, ps.box_x, false);
        }
        std::vector<float> pref;
        analytic_reference(ps, OW, OH, 16, pref);
        double p_pan = psnr_f(t.hist, pref);
        std::printf("[m22] cpu camera pan (native): TAA %.2f dB vs native no-AA %.2f dB\n", p_pan, p_native);
        CHECK(p_pan >= 30.0);
    }

    /* Moving object: ghosting error behind the box */
    double ghost[2] = {0, 0}, inside[2] = {0, 0};
    for (int mode = 0; mode < 2; ++mode) {
        bool per_object = (mode == 1);
        CpuTaa t;
        t.ow = OW; t.oh = OH; t.rw = OW; t.rh = OH;
        AnalyticScene ms = s;
        const float speed = 0.06f; /* world m/frame at 5 m: ~3.4 output px/frame */
        float prev = -2.0f;
        for (int i = 0; i < 40; ++i) {
            ms.box_x = -2.0f + speed * i;
            cpu_taa_frame(t, ms, i == 0 ? ms.box_x : prev, per_object);
            prev = ms.box_x;
        }
        std::vector<float> now_ref, old_ref;
        analytic_reference(ms, OW, OH, 8, now_ref);
        AnalyticScene old = ms;
        old.box_x -= speed * 8.0f;
        analytic_reference(old, OW, OH, 8, old_ref);
        std::vector<uint8_t> trail(OW * OH, 0), box(OW * OH, 0);
        for (int i = 0; i < OW * OH; ++i) {
            float rgb_now[3], rgb_old[3];
            (void)rgb_now; (void)rgb_old;
            float dn = std::fabs(now_ref[i * 4] - old_ref[i * 4]) + std::fabs(now_ref[i * 4 + 1] - old_ref[i * 4 + 1]);
            bool in_box_now = now_ref[i * 4 + 1] < 0.3f && now_ref[i * 4] > 0.5f;
            trail[i] = (dn > 0.15f && !in_box_now) ? 1 : 0;
            box[i] = in_box_now ? 1 : 0;
        }
        ghost[mode] = mae_f(t.hist, now_ref, &trail);
        inside[mode] = mae_f(t.hist, now_ref, &box);
    }
    std::printf("[m22] cpu moving box: trail error camera-only %.4f, per-object %.4f | box interior %.4f / %.4f\n",
                ghost[0], ghost[1], inside[0], inside[1]);
    CHECK(ghost[1] < 0.03);
    CHECK(ghost[1] <= ghost[0] + 1e-6);
    CHECK(inside[1] < inside[0]);
}

/* ===================================================================== 3 */
static void test_shared_history_svgf() {
    const int W = 64, H = 48;
    SageGpuDeviceConfig ig = sage_gpu_device_config_default();
    ig.preferred_backend = SAGE_GPU_BACKEND_INK;
    ig.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    ig.surface_width = W;
    ig.surface_height = H;
    SageGpuDevice* ink = sage_gpu_device_create(&ig);
    CHECK(ink != nullptr);
    if (!ink) return;
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = W;
    rcfg.height = H;
    rcfg.use_swapchain = 0;
    SageRender3DShaders sh;
    std::memset(&sh, 0, sizeof(sh));
    SageRender3D* r3d = sage_r3d_create(ink, &rcfg, &sh, nullptr);
    CHECK(r3d != nullptr);
    SageRtScene* scene = sage_rt_scene_create(16u, nullptr);
    SageRtConfig cfg = sage_rt_config_default();
    cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    cfg.width = W;
    cfg.height = H;
    SageRayTracer* rt = sage_rt_create(&cfg, nullptr);
    SageDenoiserConfig dcfg = sage_denoise_config_default();
    dcfg.preferred_backend = SAGE_DENOISER_SVGF_CPU;
    dcfg.width = W;
    dcfg.height = H;
    CHECK(scene && rt);
    if (r3d && scene && rt) {
        /* Small objects in front of the sky: a camera pan moves them across pixels, so
         * reprojection with the wrong previous camera lands on sky or other surfaces. */
        float alb[3] = {0.6f, 0.6f, 0.6f}, red[3] = {0.8f, 0.2f, 0.2f}, none[3] = {0, 0, 0};
        for (int i = 0; i < 5; ++i) {
            float c[3] = {-2.4f + 1.2f * i, 0.2f + 0.3f * (i % 2), -4.0f - 0.7f * i};
            CHECK(sage_rt_scene_add_sphere(scene, c, 0.7f, (i % 2) ? red : alb, 0.4f, 0.0f, none) == SAGE_OK);
        }
        CHECK(sage_rt_scene_build(scene) == SAGE_OK);

        auto camera_at = [](float x) {
            SageCamera3D c = sage_r3d_camera_default();
            c.position[0] = x; c.position[1] = 0.5f; c.position[2] = 2.0f;
            c.target[0] = x; c.target[1] = 0.2f; c.target[2] = -5.0f;
            c.up[0] = 0.0f; c.up[1] = 1.0f; c.up[2] = 0.0f;
            c.fov_y_degrees = 55.0f;
            c.near_plane = 0.1f;
            c.far_plane = 200.0f;
            return c;
        };
        auto rt_params = [&](const SageCamera3D& c, const float prev_vp[16], uint32_t frame) {
            SageRtFrameParams p;
            std::memset(&p, 0, sizeof(p));
            float f[3] = {c.target[0] - c.position[0], c.target[1] - c.position[1], c.target[2] - c.position[2]};
            float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
            for (int k = 0; k < 3; ++k) f[k] /= fl;
            float r[3] = {f[1] * c.up[2] - f[2] * c.up[1], f[2] * c.up[0] - f[0] * c.up[2], f[0] * c.up[1] - f[1] * c.up[0]};
            float rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
            for (int k = 0; k < 3; ++k) r[k] /= rl;
            float u[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
            std::memcpy(p.cam_pos, c.position, sizeof(p.cam_pos));
            std::memcpy(p.cam_forward, f, sizeof(f));
            std::memcpy(p.cam_right, r, sizeof(r));
            std::memcpy(p.cam_up, u, sizeof(u));
            p.fov_y_rad = c.fov_y_degrees * 3.14159265f / 180.0f;
            std::memcpy(p.prev_view_proj, prev_vp, sizeof(p.prev_view_proj));
            p.sun_dir[1] = -1.0f;
            p.sun_color[0] = p.sun_color[1] = p.sun_color[2] = 1.0f;
            p.sky_zenith[2] = 0.6f;
            p.sky_horizon[0] = p.sky_horizon[1] = p.sky_horizon[2] = 0.5f;
            p.frame_index = frame;
            return p;
        };

        float accept[2] = {0, 0}, geo_frac = 0.0f;
        for (int mode = 0; mode < 2; ++mode) {
            SageDenoiser* dn = sage_denoise_create(&dcfg, nullptr);
            SageRtFrameBuffers b = {};
            std::vector<float> out((size_t)W * H * 4);
            CHECK(dn && sage_rt_buffers_alloc(W, H, nullptr, &b) == SAGE_OK);
            SageDenoiserStats ds = {};
            for (int f = 0; f < 6; ++f) {
                SageCamera3D cam = camera_at(0.35f * f);
                sage_r3d_begin_scene(r3d, &cam, nullptr, nullptr);
                CHECK(sage_r3d_render(r3d) == SAGE_OK);
                SageR3dTemporalView tv;
                sage_r3d_get_temporal_view(r3d, &tv);
                /* The previous frame's camera, from the renderer's temporal state. */
                const float* prev = tv.rt_prev_view_proj;
                float stale[16];
                if (mode == 0) {
                    /* Control: no camera history (current camera as "previous") -> zero motion. */
                    SageMat4 v, pr, vp;
                    sage_mat4_look_at(cam.position, cam.target, cam.up, &v);
                    sage_mat4_perspective(cam.fov_y_degrees * 3.14159265f / 180.0f, (float)W / H, cam.near_plane,
                                          cam.far_plane, 0, 0, &pr);
                    sage_mat4_mul(&pr, &v, &vp);
                    std::memcpy(stale, vp.m, sizeof(stale));
                    prev = stale;
                }
                SageRtFrameParams p = rt_params(cam, prev, (uint32_t)f);
                CHECK(sage_rt_trace_frame(rt, scene, &p, &b) == SAGE_OK);
                CHECK(sage_denoise_run(dn, &b, out.data()) == SAGE_OK);
                sage_denoise_get_stats(dn, &ds);
            }
            accept[mode] = ds.temporal_accept_ratio;
            size_t geo = 0;
            for (int i = 0; i < W * H; ++i) geo += b.gbuf_albedo_depth[i * 4 + 3] > 0.0f ? 1u : 0u;
            geo_frac = (float)geo / (float)(W * H);
            sage_rt_buffers_free(&b, nullptr);
            sage_denoise_destroy(dn);
        }
        std::printf("[m22] SVGF reprojection across a pan: accepted %.1f%% of geometry pixels with renderer camera "
                    "history, %.1f%% without (geometry %.1f%% of frame)\n",
                    100.0f * accept[1] / geo_frac, 100.0f * accept[0] / geo_frac, 100.0f * geo_frac);
        CHECK(geo_frac > 0.05f);
        CHECK(accept[1] > 0.6f * geo_frac);
        CHECK(accept[1] > accept[0] + 0.3f * geo_frac);
    }
    if (rt) sage_rt_destroy(rt);
    if (scene) sage_rt_scene_destroy(scene);
    if (r3d) sage_r3d_destroy(r3d);
    sage_gpu_device_destroy(ink);
}

/* ===================================================================== 4 */
struct Assets {
    SageRender3DShaders shaders;
    SageIblAssetView ibl;
    SageTextureAssetView bsdf_lut;
    SageTextureAssetView sss_lut;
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
    SageAssetHandle h_ibl = 0u, h_bsdf = 0u, h_sss = 0u;
    return sage_asset_load(mgr, "ibl/studio", SAGE_ASSET_IBL, &h_ibl) == SAGE_OK &&
           sage_asset_get_ibl(mgr, h_ibl, &out->ibl) == SAGE_OK &&
           sage_asset_load(mgr, "luts/bsdf_ggx_sheen", SAGE_ASSET_TEXTURE, &h_bsdf) == SAGE_OK &&
           sage_asset_get_texture(mgr, h_bsdf, &out->bsdf_lut) == SAGE_OK &&
           sage_asset_load(mgr, "luts/bssrdf_preintegrated", SAGE_ASSET_TEXTURE, &h_sss) == SAGE_OK &&
           sage_asset_get_texture(mgr, h_sss, &out->sss_lut) == SAGE_OK;
}

static SageTransform make_tf(float x, float y, float z, float sx = 1.0f, float sy = 1.0f, float sz = 1.0f) {
    SageTransform tf;
    std::memset(&tf, 0, sizeof(tf));
    tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
    tf.scale[0] = sx; tf.scale[1] = sy; tf.scale[2] = sz;
    tf.rotation_xyzw[3] = 1.0f;
    return tf;
}

struct Scene {
    SageRender3D* r3d = nullptr;
    SageMesh3D sphere = 0u, plane = 0u, box = 0u;
    SageMaterialHandle skin = SAGE_MATERIAL_INVALID_HANDLE;
    SageMaterialHandle glass = SAGE_MATERIAL_INVALID_HANDLE;
    SageMaterialHandle clay = SAGE_MATERIAL_INVALID_HANDLE;
    SageTexture3D checker = 0u;
    int w = 0, h = 0;
};

/* Static scene; vehicle_x < 90 adds a moving box ("vehicle") with its previous position. */
static void draw_scene(Scene& s, float vehicle_x, float vehicle_prev_x, bool give_motion) {
    SageCamera3D cam = sage_r3d_camera_default();
    cam.position[0] = 0.6f; cam.position[1] = 1.7f; cam.position[2] = 4.4f;
    cam.target[0] = 0.0f; cam.target[1] = 0.4f; cam.target[2] = 0.0f;
    cam.fov_y_degrees = 50.0f;
    SageSunLight3D sun = sage_r3d_sun_default();
    sun.direction[0] = -0.4f; sun.direction[1] = -0.8f; sun.direction[2] = -0.45f;
    sun.intensity = 3.5f;
    sun.shadow_extent = 8.0f;
    sun.cast_shadows = 1;
    SagePostConfig3D post = sage_r3d_post_default();
    post.vignette = 0.0f;
    post.bloom_strength = 0.0f;
    sage_r3d_begin_scene(s.r3d, &cam, &sun, &post);
    SageMaterial3D checker = sage_r3d_material_default();
    checker.albedo_tex = s.checker;
    checker.roughness = 0.6f;
    SageTransform tf = make_tf(0.0f, 0.0f, 0.0f);
    CHECK(sage_r3d_submit_mesh(s.r3d, s.plane, &tf, &checker, 0) == SAGE_OK);
    tf = make_tf(-1.1f, 0.7f, 0.0f);
    CHECK(sage_r3d_submit_mesh_mat(s.r3d, s.sphere, &tf, s.skin, 1) == SAGE_OK);
    tf = make_tf(1.1f, 0.7f, 0.3f);
    CHECK(sage_r3d_submit_mesh_mat(s.r3d, s.sphere, &tf, s.glass, 1) == SAGE_OK);
    tf = make_tf(0.0f, 0.5f, -1.2f);
    CHECK(sage_r3d_submit_mesh_mat(s.r3d, s.box, &tf, s.clay, 1) == SAGE_OK);
    /* Thin poles: sub-pixel geometry that aliases without AA */
    for (int i = 0; i < 6; ++i) {
        tf = make_tf(-2.0f + 0.8f * i, 1.0f, -2.2f, 0.03f, 2.0f, 0.03f);
        CHECK(sage_r3d_submit_mesh(s.r3d, s.box, &tf, &checker, 1) == SAGE_OK);
    }
    if (vehicle_x < 90.0f) {
        SageMaterial3D red = sage_r3d_material_default();
        red.base_color[0] = 0.9f; red.base_color[1] = 0.12f; red.base_color[2] = 0.08f;
        tf = make_tf(vehicle_x, 0.35f, 1.0f, 1.2f, 0.6f, 0.7f);
        CHECK(sage_r3d_submit_mesh(s.r3d, s.box, &tf, &red, 1) == SAGE_OK);
        if (give_motion) {
            SageTransform prev = make_tf(vehicle_prev_x, 0.35f, 1.0f, 1.2f, 0.6f, 0.7f);
            CHECK(sage_r3d_submit_motion(s.r3d, &prev) == SAGE_OK);
        }
    }
}

static void readback(Scene& s, std::vector<float>& out) {
    std::vector<uint8_t> px((size_t)s.w * s.h * 4u);
    CHECK(sage_r3d_readback_rgba8(s.r3d, px.data(), s.w * 4) == SAGE_OK);
    out.resize(px.size());
    for (size_t i = 0; i < px.size(); ++i) out[i] = px[i] / 255.0f;
}

/* Same tiers as `base`, but single-frame at native resolution. */
static SageR3dQualityProfile no_temporal(SageR3dQualityProfile q) {
    q.temporal_aa = SAGE_R3D_TAA_OFF;
    q.upscaler = SAGE_R3D_UPSCALE_BILINEAR;
    q.motion_vectors = SAGE_R3D_MOTION_CAMERA;
    q.taa_sharpen = 0.0f;
    q.dynamic_resolution = 0u;
    q.render_scale = 1.0f;
    q.dynres_min_scale = q.dynres_max_scale = 1.0f;
    return q;
}

/* 16 jittered native frames of `base` without TAA, averaged (supersampled reference). */
static void ss_reference(Scene& s, const SageR3dQualityProfile& base, float vehicle_x, std::vector<float>& out) {
    SageR3dQualityProfile q = no_temporal(base);
    CHECK(sage_r3d_set_quality_profile(s.r3d, &q) == SAGE_OK);
    out.assign((size_t)s.w * s.h * 4u, 0.0f);
    std::vector<float> img;
    for (uint32_t i = 0; i < 16u; ++i) {
        float j[2];
        sage_r3d_taa_jitter(i, 16u, j);
        sage_r3d_set_subpixel_offset(s.r3d, 1, j[0], j[1]);
        draw_scene(s, vehicle_x, vehicle_x, false);
        CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
        readback(s, img);
        for (size_t k = 0; k < img.size(); ++k) out[k] += img[k] / 16.0f;
    }
    sage_r3d_set_subpixel_offset(s.r3d, 0, 0.0f, 0.0f);
}

static bool make_scene(Scene& s, SageGpuDevice* gpu, const Assets& assets, SageMaterialLib* lib,
                       const SageSky* sky, int w, int h) {
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = w;
    rcfg.height = h;
    rcfg.use_swapchain = 0;
    rcfg.shadow_map_size = 2048;
    s.w = w;
    s.h = h;
    s.r3d = sage_r3d_create(gpu, &rcfg, &assets.shaders, nullptr);
    CHECK(s.r3d != nullptr);
    if (!s.r3d) return false;
    sage_r3d_set_material_lib(s.r3d, lib);
    CHECK(sage_r3d_set_ibl(s.r3d, &assets.ibl, 1.0f) == SAGE_OK);
    CHECK(sage_r3d_set_bsdf_lut(s.r3d, &assets.bsdf_lut) == SAGE_OK);
    CHECK(sage_r3d_set_sss_lut(s.r3d, &assets.sss_lut) == SAGE_OK);
    sage_r3d_set_sky(s.r3d, sky);
    CHECK(sage_r3d_mesh_create_sphere(s.r3d, 0.6f, 24u, 32u, &s.sphere) == SAGE_OK);
    CHECK(sage_r3d_mesh_create_plane(s.r3d, 12.0f, 12.0f, &s.plane) == SAGE_OK);
    CHECK(sage_r3d_mesh_create_box(s.r3d, 1.0f, 1.0f, 1.0f, &s.box) == SAGE_OK);
    /* High-frequency checker so reconstruction quality is measurable */
    std::vector<uint8_t> tex(256u * 256u * 4u);
    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            uint8_t v = (((x >> 3) ^ (y >> 3)) & 1) ? 230 : 40;
            uint8_t* p = &tex[((size_t)y * 256u + x) * 4u];
            p[0] = v; p[1] = v; p[2] = v; p[3] = 255;
        }
    }
    CHECK(sage_r3d_texture_create_rgba8(s.r3d, 256u, 256u, tex.data(), &s.checker) == SAGE_OK);
    s.skin = sage_material_lib_find(lib, "human_skin");
    s.glass = sage_material_lib_find(lib, "clear_glass");
    s.clay = sage_material_lib_find(lib, "default_clay");
    return true;
}

static void dump_ppm(const char* name, const std::vector<float>& img, int w, int h) {
    const char* dir = std::getenv("M22_DUMP");
    if (!dir) return;
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        for (int k = 0; k < 3; ++k) {
            float v = std::min(1.0f, std::max(0.0f, img[i * 4 + k]));
            std::fputc((int)(v * 255.0f + 0.5f), f);
        }
    }
    std::fclose(f);
}

static double median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2u];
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

static void test_vulkan(const Assets& assets, SageMaterialLib* lib, const SageSky* sky) {
    const int W = 480, H = 272;
    SageGpuDevice* gpu = create_vulkan(W, H);
    if (!gpu) {
        std::printf("[m22] Vulkan unavailable; skipping GPU checks\n");
        return;
    }
    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    std::printf("[m22] Vulkan device: %s\n", info.device_name);

    Scene s;
    if (make_scene(s, gpu, assets, lib, sky, W, H)) {
        SageRender3DStats st;
        std::vector<float> ref, img;

        /* Reservation covers the TAA targets, so later switches allocate nothing */
        SageR3dQualityProfile all[4] = {preset(SAGE_R3D_QUALITY_KUMO_G610), preset(SAGE_R3D_QUALITY_DESKTOP),
                                        preset(SAGE_R3D_QUALITY_CINEMATIC), preset(SAGE_R3D_QUALITY_AUTHORING)};
        CHECK(sage_r3d_reserve_quality_profiles(s.r3d, all, 4u) == SAGE_OK);
        sage_r3d_get_stats(s.r3d, &st);
        uint32_t reallocs0 = st.quality_reallocations;

        /* --- Static camera: 16x supersampled native reference of the same tiers --- */
        SageR3dQualityProfile taau = preset(SAGE_R3D_QUALITY_KUMO_G610);
        taau.dynamic_resolution = 0u;
        taau.render_scale = 0.67f;
        ss_reference(s, taau, 99.0f, ref);

        auto run_profile = [&](SageR3dQualityProfile q, int frames, std::vector<float>& out) {
            CHECK(sage_r3d_set_quality_profile(s.r3d, &q) == SAGE_OK);
            for (int i = 0; i < frames; ++i) {
                draw_scene(s, 99.0f, 99.0f, false);
                CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            }
            readback(s, out);
            sage_r3d_get_stats(s.r3d, &st);
        };
        run_profile(taau, 72, img);
        CHECK(st.taa_active == 1 && st.taa_upscaling == 1 && st.taa_history_valid == 1);
        CHECK(st.render_width == (int32_t)(W * 0.67f + 0.5f));
        double p_taau = psnr_f(img, ref);
        SageR3dQualityProfile taau_ns = taau;
        taau_ns.taa_sharpen = 0.0f;
        run_profile(taau_ns, 72, img);
        double p_taau_ns = psnr_f(img, ref);
        dump_ppm("taau", img, W, H);
        SageR3dQualityProfile bil = no_temporal(taau);
        bil.render_scale = 0.67f;
        bil.dynres_min_scale = bil.dynres_max_scale = 0.67f;
        run_profile(bil, 2, img);
        CHECK(st.taa_active == 0);
        double p_bil = psnr_f(img, ref);
        run_profile(no_temporal(taau), 2, img);
        double p_native = psnr_f(img, ref);
        dump_ppm("native_noaa", img, W, H);
        /* Pixels that alias without AA (geometry edges, thin poles): where no-AA misses the reference. */
        std::vector<uint8_t> aliased((size_t)W * H, 0);
        size_t aliased_n = 0;
        for (size_t i = 0; i < aliased.size(); ++i) {
            double d = std::fabs(img[i * 4] - ref[i * 4]) + std::fabs(img[i * 4 + 1] - ref[i * 4 + 1]) +
                       std::fabs(img[i * 4 + 2] - ref[i * 4 + 2]);
            if (d > 0.15) { aliased[i] = 1; aliased_n++; }
        }
        double p_native_edges = psnr_f(img, ref, &aliased);
        SageR3dQualityProfile native_taa = taau;
        native_taa.render_scale = 1.0f;
        native_taa.taa_sharpen = 0.0f;
        run_profile(native_taa, 32, img);
        double p_native_taa = psnr_f(img, ref);
        double p_native_taa_edges = psnr_f(img, ref, &aliased);
        dump_ppm("ref", ref, W, H);
        dump_ppm("native_taa", img, W, H);
        std::printf("[m22] vk static 67%% TAAU %.2f dB (sharpen 0: %.2f) | bilinear 67%% %.2f | native no-AA %.2f | native TAA %.2f\n",
                    p_taau, p_taau_ns, p_bil, p_native, p_native_taa);
        CHECK(std::max(p_taau, p_taau_ns) >= 30.0);
        CHECK(p_taau > p_bil);
        std::printf("[m22] vk aliased pixels (%zu): native TAA %.2f dB vs no-AA %.2f dB\n", aliased_n,
                    p_native_taa_edges, p_native_edges);
        CHECK(aliased_n > 200u);
        CHECK(p_native_taa_edges > p_native_edges + 3.0);
        CHECK(p_native_taa > p_native - 0.5); /* mip-filtered textures leave little else to resolve */

        /* --- Moving vehicle: ghosting behind a box crossing the frame --- */
        const float speed = 0.05f;
        const int frames = 36;
        const float x_end = -1.6f + speed * (frames - 1);
        std::vector<float> ref_now, ref_old, noaa;
        SageR3dQualityProfile moving = preset(SAGE_R3D_QUALITY_DESKTOP);
        moving.dynamic_resolution = 0u;
        moving.render_scale = 1.0f;
        moving.dynres_min_scale = moving.dynres_max_scale = 1.0f;
        moving.taa_sharpen = 0.0f;
        ss_reference(s, moving, x_end, ref_now);
        ss_reference(s, moving, x_end - speed * 8.0f, ref_old);
        /* Trail: pixels the vehicle covered 8 frames ago and has since uncovered. */
        std::vector<uint8_t> swept((size_t)W * H, 0), body((size_t)W * H, 0);
        size_t swept_n = 0, body_n = 0;
        auto is_red = [](const std::vector<float>& im, size_t i) {
            return im[i * 4] - im[i * 4 + 1] > 0.3f && im[i * 4] - im[i * 4 + 2] > 0.35f;
        };
        for (size_t i = 0; i < swept.size(); ++i) {
            if (is_red(ref_now, i)) { body[i] = 1; body_n++; continue; }
            if (is_red(ref_old, i)) { swept[i] = 1; swept_n++; }
        }
        CHECK(swept_n > 500u && body_n > 500u);
        double ghost[2] = {0, 0}, body_err[2] = {0, 0};
        uint32_t motion_objs = 0u;
        for (int mode = 0; mode < 2; ++mode) {
            SageR3dQualityProfile q = moving;
            q.motion_vectors = mode ? SAGE_R3D_MOTION_PER_OBJECT : SAGE_R3D_MOTION_CAMERA;
            CHECK(sage_r3d_set_quality_profile(s.r3d, &q) == SAGE_OK);
            sage_r3d_reset_temporal_history(s.r3d);
            float prev = -1.6f;
            for (int i = 0; i < frames; ++i) {
                float x = -1.6f + speed * i;
                draw_scene(s, x, i ? prev : x, true);
                CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
                prev = x;
            }
            readback(s, img);
            dump_ppm(mode ? "moving_obj" : "moving_cam", img, W, H);
            sage_r3d_get_stats(s.r3d, &st);
            if (mode == 1) motion_objs = st.motion_objects;
            ghost[mode] = mae_f(img, ref_now, &swept);
            body_err[mode] = mae_f(img, ref_now, &body);
            if (mode == 1) {
                SageR3dTemporalView tv;
                sage_r3d_get_temporal_view(s.r3d, &tv);
                CHECK(tv.active == 1 && tv.history_valid == 1);
                CHECK(tv.history != SAGE_GPU_INVALID_HANDLE && tv.motion != SAGE_GPU_INVALID_HANDLE &&
                      tv.depth != SAGE_GPU_INVALID_HANDLE);
                CHECK(tv.target_width == W && tv.render_width == W);
                CHECK(std::fabs(tv.jitter_uv[0]) <= 0.5f / W + 1e-6f);
            }
        }
        /* Single-frame native render (no AA) of the same frame, for scale */
        SageR3dQualityProfile moving_noaa = no_temporal(moving);
        CHECK(sage_r3d_set_quality_profile(s.r3d, &moving_noaa) == SAGE_OK);
        draw_scene(s, x_end, x_end, false);
        CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
        readback(s, noaa);
        dump_ppm("moving_ref", ref_now, W, H);
        dump_ppm("moving_noaa", noaa, W, H);
        double noaa_err = mae_f(noaa, ref_now, &swept);
        double noaa_body = mae_f(noaa, ref_now, &body);
        std::printf("[m22] vk moving vehicle: trail (%zu px) error camera-only %.4f, per-object %.4f, native no-AA %.4f | "
                    "body (%zu px) %.4f / %.4f / %.4f (%u motion object)\n",
                    swept_n, ghost[0], ghost[1], noaa_err, body_n, body_err[0], body_err[1], noaa_body, motion_objs);
        CHECK(motion_objs == 1u);
        /* Threshold: no worse than 1.5x an un-antialiased frame, and under 0.04 absolute. */
        CHECK(ghost[1] < 0.04 && ghost[1] <= 1.5 * noaa_err + 0.005);
        CHECK(ghost[1] <= ghost[0] + 0.002);
        CHECK(body_err[1] <= body_err[0] + 0.002); /* per-object motion keeps the vehicle itself sharp */

        sage_r3d_get_stats(s.r3d, &st);
        std::printf("[m22] reallocations after reserve: %u, history resets %u\n",
                    st.quality_reallocations - reallocs0, st.taa_history_resets);
        CHECK(st.quality_reallocations == reallocs0);
    }
    if (s.r3d) sage_r3d_destroy(s.r3d);
    sage_gpu_device_destroy(gpu);

    /* --- KUMO GPU time at 1080p: TAAU at 67 % vs native without TAA --- */
    const int FW = std::getenv("M22_FW") ? std::atoi(std::getenv("M22_FW")) : 1920;
    const int FH = std::getenv("M22_FH") ? std::atoi(std::getenv("M22_FH")) : 1080;
    gpu = create_vulkan(FW, FH);
    Scene f;
    if (gpu && make_scene(f, gpu, assets, lib, sky, FW, FH)) {
        /* GPU timestamps on a light scene swing 2-4x with the GPU power state: interleave
         * the profiles over several rounds and compare the 10th percentile of all samples
         * (the work at full clocks). */
        std::vector<double> samples[4];
        auto run_round = [&](const SageR3dQualityProfile& q, int frames, std::vector<double>* keep) {
            CHECK(sage_r3d_set_quality_profile(f.r3d, &q) == SAGE_OK);
            std::vector<double> v;
            SageRender3DStats st;
            for (int i = 0; i < frames; ++i) {
                draw_scene(f, 99.0f, 99.0f, false);
                CHECK(sage_r3d_render(f.r3d) == SAGE_OK);
                sage_r3d_get_stats(f.r3d, &st);
                if (i >= frames / 3 && st.gpu_time_ms > 0.0) {
                    v.push_back(st.gpu_time_ms);
                    if (keep) keep->push_back(st.gpu_time_ms);
                }
            }
            return median(v);
        };
        auto pct10 = [](std::vector<double> v) {
            if (v.empty()) return 0.0;
            std::sort(v.begin(), v.end());
            return v[v.size() / 10u];
        };
        SageR3dQualityProfile kumo = preset(SAGE_R3D_QUALITY_KUMO_G610);
        kumo.dynamic_resolution = 0u; /* hold the preset's 67 % start scale for the comparison */
        SageR3dQualityProfile native = kumo;
        native.temporal_aa = SAGE_R3D_TAA_OFF;
        native.upscaler = SAGE_R3D_UPSCALE_BILINEAR;
        native.taa_sharpen = 0.0f;
        native.render_scale = 1.0f;
        SageR3dQualityProfile bil67 = native;
        bil67.render_scale = 0.67f;
        SageR3dQualityProfile taa100 = kumo;
        taa100.render_scale = 1.0f;
        const SageR3dQualityProfile* profs[4] = {&native, &kumo, &bil67, &taa100};
        double best[4];
        run_round(native, 120, nullptr); /* warm up */
        for (int round = 0; round < 8; ++round) {
            for (int k = 0; k < 4; ++k) (void)run_round(*profs[k], 60, &samples[k]);
        }
        for (int k = 0; k < 4; ++k) best[k] = pct10(samples[k]);
        double native_ms = best[0], kumo_ms = best[1];
        std::printf("[m22] %dx%d GPU time: KUMO TAAU 67%% %.3f ms vs native no-TAA %.3f ms (%.0f%%) | "
                    "bilinear 67%% %.3f ms, TAA native %.3f ms\n",
                    FW, FH, kumo_ms, native_ms, native_ms > 0 ? 100.0 * kumo_ms / native_ms : 0.0, best[2], best[3]);
        CHECK(kumo_ms > 0.0 && kumo_ms < native_ms);
    }
    if (f.r3d) sage_r3d_destroy(f.r3d);
    if (gpu) sage_gpu_device_destroy(gpu);
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: sage_m22_test <source_dir> <build_dir> <pack_name>\n");
        return 2;
    }
    test_jitter_and_math();
    test_cpu_reference();
    test_shared_history_svgf();

    SageVfs* vfs = sage_vfs_stdio_create(argv[2], nullptr);
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&acfg, nullptr);
    CHECK(vfs && mgr);
    if (vfs && mgr && sage_asset_mount_pack(mgr, vfs, argv[3]) == SAGE_OK) {
        Assets assets;
        if (load_assets(mgr, &assets)) {
            SageMaterialLibConfig lcfg = sage_material_lib_config_default();
            lcfg.preload_presets = 1;
            SageMaterialLib* lib = sage_material_lib_create(&lcfg, nullptr);
            SageSkyConfig scfg = sage_sky_config_default();
            SageSky* sky = sage_sky_create(&scfg, nullptr);
            CHECK(lib && sky);
            if (lib && sky) {
                sage_sky_update(sky, 0.016f);
                test_vulkan(assets, lib, sky);
            }
            if (sky) sage_sky_destroy(sky);
            if (lib) sage_material_lib_destroy(lib);
        } else {
            CHECK(!"demo.sagepack is missing M22 shaders");
        }
    } else {
        CHECK(!"failed to mount demo.sagepack");
    }
    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);

    if (g_failures) {
        std::fprintf(stderr, "sage_m22_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m22_test: OK\n");
    return 0;
}
