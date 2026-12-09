/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M22 temporal foundation: Halton jitter, matrix inverse and the pure C
 * reference of the TAA / TAAU resolve.
 *
 * The reference is the specification of shaders/sage_r3d_taa.frag.s2l: the
 * two implement the same steps in the same order, so golden images produced
 * here describe what the GPU pass does. Conventions (shared with the shader):
 *
 *  - "view uv" u in [0,1]^2 spans the rendered view at any resolution; row 0
 *    of every image is u.y = 0, and u = ndc * 0.5 + 0.5 for both the Vulkan
 *    and GL clip conventions sage_render3d uses.
 *  - The frame's jitter adds `jitter_uv * 2` to clip-space x/y (times w), so
 *    render texel i (centre i + 0.5) shows the unjittered scene point at
 *    u = (i + 0.5) / render_size - jitter_uv.
 *  - Motion is prev_uv - cur_uv in view-uv units (the sage_rt / sage_denoise
 *    convention).
 */
#include "sage/sage_render3d.h"

#include <math.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Jitter
 * -------------------------------------------------------------------------*/
static float taa_halton(uint32_t index, uint32_t base) {
    float f = 1.0f, r = 0.0f;
    while (index > 0u) {
        f /= (float)base;
        r += f * (float)(index % base);
        index /= base;
    }
    return r;
}

uint32_t sage_r3d_taa_phase_count(float render_scale) {
    float s = render_scale;
    float n;
    if (!(s > 0.0f)) s = 1.0f;
    if (s > 1.0f) s = 1.0f;
    /* One full Halton cycle should cover every output pixel ~8 times. */
    n = 8.0f / (s * s);
    if (n < 8.0f) n = 8.0f;
    if (n > 64.0f) n = 64.0f;
    return (uint32_t)(n + 0.5f);
}

void sage_r3d_taa_jitter(uint32_t index, uint32_t phase_count, float out_px[2]) {
    uint32_t i;
    if (!out_px) return;
    if (phase_count == 0u) phase_count = 8u;
    i = (index % phase_count) + 1u; /* Halton index 0 is (0, 0): skip it */
    out_px[0] = taa_halton(i, 2u) - 0.5f;
    out_px[1] = taa_halton(i, 3u) - 0.5f;
}

/* ---------------------------------------------------------------------------
 * 4x4 inverse (column-major), computed in double for reprojection precision
 * -------------------------------------------------------------------------*/
int sage_mat4_inverse(const SageMat4* mat, SageMat4* out) {
    double m[16], inv[16], det;
    int i;
    if (!mat || !out) return 0;
    for (i = 0; i < 16; ++i) m[i] = (double)mat->m[i];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (fabs(det) < 1e-30) return 0;
    det = 1.0 / det;
    for (i = 0; i < 16; ++i) out->m[i] = (float)(inv[i] * det);
    return 1;
}

/* ---------------------------------------------------------------------------
 * Reference resolve (mirrors shaders/sage_r3d_taa.frag.s2l step by step)
 * -------------------------------------------------------------------------*/
#define TAA_KERNEL_K 2.29f        /* Gaussian approximation of Blackman-Harris, sigma ~0.47 px */
#define TAA_CLIP_GAMMA 1.25f      /* Variance box half-size in standard deviations */
#define TAA_ALPHA_MIN 0.04f       /* Feedback for a sample far from the output pixel */
#define TAA_ALPHA_MAX 0.16f       /* Feedback for a sample on the output pixel */
#define TAA_SPEED_ALPHA 0.004f    /* Extra feedback per output pixel of motion */
#define TAA_SPEED_ALPHA_MAX 0.15f
#define TAA_DEPTH_REJECT 0.10f    /* Relative view-depth mismatch that rejects history */
#define TAA_MOTION_REJECT_PX 2.0f /* Object/camera motion disagreement that rejects history */
#define TAA_MOTION_REJECT_ALPHA 0.5f

typedef struct TaaV3 { float x, y, z; } TaaV3;

static int taa_clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static float taa_clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static float taa_maxf(float a, float b) { return a > b ? a : b; }
static float taa_minf(float a, float b) { return a < b ? a : b; }

static TaaV3 taa_rgb_to_ycocg(TaaV3 c) {
    TaaV3 r;
    r.x = 0.25f * c.x + 0.5f * c.y + 0.25f * c.z;
    r.y = 0.5f * c.x - 0.5f * c.z;
    r.z = -0.25f * c.x + 0.5f * c.y - 0.25f * c.z;
    return r;
}

static TaaV3 taa_ycocg_to_rgb(TaaV3 c) {
    TaaV3 r;
    r.x = c.x + c.y - c.z;
    r.y = c.x + c.z;
    r.z = c.x - c.y - c.z;
    return r;
}

static float taa_luma(TaaV3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

static TaaV3 taa_fetch_rgb(const float* img, int w, int h, int x, int y) {
    TaaV3 c;
    const float* p;
    x = taa_clampi(x, 0, w - 1);
    y = taa_clampi(y, 0, h - 1);
    p = img + ((size_t)y * (size_t)w + (size_t)x) * 4u;
    c.x = taa_maxf(p[0], 0.0f);
    c.y = taa_maxf(p[1], 0.0f);
    c.z = taa_maxf(p[2], 0.0f);
    if (!(c.x < 65504.0f)) c.x = (c.x == c.x) ? 65504.0f : 0.0f;
    if (!(c.y < 65504.0f)) c.y = (c.y == c.y) ? 65504.0f : 0.0f;
    if (!(c.z < 65504.0f)) c.z = (c.z == c.z) ? 65504.0f : 0.0f;
    return c;
}

/* Bilinear sample with clamp-to-edge, uv in [0,1] over a w x h image (texel centres at (i+0.5)/w). */
static void taa_bilinear4(const float* img, int w, int h, float u, float v, float out[4]) {
    float fx = u * (float)w - 0.5f, fy = v * (float)h - 0.5f;
    float x0f = floorf(fx), y0f = floorf(fy);
    float tx = fx - x0f, ty = fy - y0f;
    int x0 = (int)x0f, y0 = (int)y0f, k;
    int xa = taa_clampi(x0, 0, w - 1), xb = taa_clampi(x0 + 1, 0, w - 1);
    int ya = taa_clampi(y0, 0, h - 1), yb = taa_clampi(y0 + 1, 0, h - 1);
    const float* p00 = img + ((size_t)ya * (size_t)w + (size_t)xa) * 4u;
    const float* p10 = img + ((size_t)ya * (size_t)w + (size_t)xb) * 4u;
    const float* p01 = img + ((size_t)yb * (size_t)w + (size_t)xa) * 4u;
    const float* p11 = img + ((size_t)yb * (size_t)w + (size_t)xb) * 4u;
    for (k = 0; k < 4; ++k) {
        float a = p00[k] + (p10[k] - p00[k]) * tx;
        float b = p01[k] + (p11[k] - p01[k]) * tx;
        out[k] = a + (b - a) * ty;
    }
}

/* 5-tap bilinear Catmull-Rom (Jimenez 2016), negative lobes clamped by the caller. */
static TaaV3 taa_history_catmull_rom(const float* img, int w, int h, float u, float v) {
    float px = u * (float)w, py = v * (float)h;
    float cx = floorf(px - 0.5f) + 0.5f, cy = floorf(py - 0.5f) + 0.5f;
    float fx = px - cx, fy = py - cy;
    float w0x = fx * (-0.5f + fx * (1.0f - 0.5f * fx));
    float w1x = 1.0f + fx * fx * (-2.5f + 1.5f * fx);
    float w2x = fx * (0.5f + fx * (2.0f - 1.5f * fx));
    float w3x = fx * fx * (-0.5f + 0.5f * fx);
    float w0y = fy * (-0.5f + fy * (1.0f - 0.5f * fy));
    float w1y = 1.0f + fy * fy * (-2.5f + 1.5f * fy);
    float w2y = fy * (0.5f + fy * (2.0f - 1.5f * fy));
    float w3y = fy * fy * (-0.5f + 0.5f * fy);
    float w12x = w1x + w2x, w12y = w1y + w2y;
    float o12x = w2x / w12x, o12y = w2y / w12y;
    float ix = 1.0f / (float)w, iy = 1.0f / (float)h;
    float u0 = (cx - 1.0f) * ix, u12 = (cx + o12x) * ix, u3 = (cx + 2.0f) * ix;
    float v0 = (cy - 1.0f) * iy, v12 = (cy + o12y) * iy, v3 = (cy + 2.0f) * iy;
    float s[4], acc[3] = {0.0f, 0.0f, 0.0f}, wsum = 0.0f, wt;
    TaaV3 r;
    int k;
#define TAA_CR_TAP(uu, vv, ww)                                   \
    do {                                                         \
        wt = (ww);                                               \
        taa_bilinear4(img, w, h, (uu), (vv), s);                 \
        for (k = 0; k < 3; ++k) acc[k] += s[k] * wt;             \
        wsum += wt;                                              \
    } while (0)
    TAA_CR_TAP(u12, v0, w12x * w0y);
    TAA_CR_TAP(u0, v12, w0x * w12y);
    TAA_CR_TAP(u12, v12, w12x * w12y);
    TAA_CR_TAP(u3, v12, w3x * w12y);
    TAA_CR_TAP(u12, v3, w12x * w3y);
#undef TAA_CR_TAP
    if (wsum < 1e-6f) wsum = 1e-6f;
    r.x = taa_maxf(acc[0] / wsum, 0.0f);
    r.y = taa_maxf(acc[1] / wsum, 0.0f);
    r.z = taa_maxf(acc[2] / wsum, 0.0f);
    return r;
}

static float taa_linear_depth(float raw, float n, float f, int gl_depth) {
    float ndc;
    if (raw >= 0.99999f) return f;
    if (gl_depth) {
        ndc = raw * 2.0f - 1.0f;
        return (2.0f * n * f) / taa_maxf(f + n - ndc * (f - n), 1e-4f);
    }
    return (n * f) / taa_maxf(f - raw * (f - n), 1e-4f);
}

/* Clip `h` toward the box centre so it lies inside [mn, mx] (Playdead / INSIDE). */
static TaaV3 taa_clip_aabb(TaaV3 h, TaaV3 mn, TaaV3 mx) {
    TaaV3 c, e, v, r;
    float ax, ay, az, m;
    c.x = 0.5f * (mn.x + mx.x); c.y = 0.5f * (mn.y + mx.y); c.z = 0.5f * (mn.z + mx.z);
    e.x = 0.5f * (mx.x - mn.x) + 1e-5f; e.y = 0.5f * (mx.y - mn.y) + 1e-5f; e.z = 0.5f * (mx.z - mn.z) + 1e-5f;
    v.x = h.x - c.x; v.y = h.y - c.y; v.z = h.z - c.z;
    ax = fabsf(v.x / e.x); ay = fabsf(v.y / e.y); az = fabsf(v.z / e.z);
    m = taa_maxf(ax, taa_maxf(ay, az));
    if (m <= 1.0f) return h;
    r.x = c.x + v.x / m; r.y = c.y + v.y / m; r.z = c.z + v.z / m;
    return r;
}

/* Reversible luma-Reinhard domain the resolve filters in (exposure-aware), so
 * high-contrast edges average the way the tonemapped display does. */
static TaaV3 taa_tm(TaaV3 c, float e) {
    float k = e / (1.0f + e * taa_luma(c));
    TaaV3 r;
    r.x = c.x * k; r.y = c.y * k; r.z = c.z * k;
    return r;
}

static TaaV3 taa_itm(TaaV3 c, float e) {
    float k = 1.0f / (e * taa_maxf(1.0f - taa_luma(c), 1e-4f));
    TaaV3 r;
    r.x = c.x * k; r.y = c.y * k; r.z = c.z * k;
    return r;
}

SageResult sage_r3d_taa_resolve_reference(const SageR3dTaaReferenceInput* in, float* out_history) {
    int ox, oy;
    int rw, rh, ow, oh;
    float e;
    const float* m;
    static const int kCross[5][2] = {{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    if (!in || !out_history || !in->color || in->render_w <= 0 || in->render_h <= 0 ||
        in->out_w <= 0 || in->out_h <= 0) {
        return SAGE_ERR_ARGUMENT;
    }
    rw = in->render_w; rh = in->render_h; ow = in->out_w; oh = in->out_h;
    m = in->reproject;
    e = in->exposure > 0.0f ? in->exposure : 1.0f;

    for (oy = 0; oy < oh; ++oy) {
        for (ox = 0; ox < ow; ++ox) {
            float uo_x = ((float)ox + 0.5f) / (float)ow;
            float uo_y = ((float)oy + 0.5f) / (float)oh;
            /* 1. Output pixel position in the jittered render-texel grid. */
            float qx = (uo_x + in->jitter_uv[0]) * (float)rw - 0.5f;
            float qy = (uo_y + in->jitter_uv[1]) * (float)rh - 0.5f;
            int cx = (int)floorf(qx + 0.5f), cy = (int)floorf(qy + 0.5f);
            TaaV3 sum = {0.0f, 0.0f, 0.0f}, m1 = {0.0f, 0.0f, 0.0f}, m2 = {0.0f, 0.0f, 0.0f};
            TaaV3 cur, hist, mu, sigma, bmin, bmax, res, nearest_c = {0.0f, 0.0f, 0.0f};
            float wsum = 0.0f, wpeak = 0.0f, best_raw = 2.0f, best_d2 = 1e9f;
            int best_x = cx, best_y = cy, dx, dy, k;
            float mot_x, mot_y, expected_depth, lin_closest, alpha;
            int reject = 0, mismatch = 0;
            float* o = out_history + ((size_t)oy * (size_t)ow + (size_t)ox) * 4u;

            /* 2. 5-tap cross (mobile cost): Gaussian reconstruction and YCoCg moments in the
             *    tonemapped domain, and the closest depth (dilates motion onto foreground edges). */
            for (k = 0; k < 5; ++k) {
                int tx = taa_clampi(cx + kCross[k][0], 0, rw - 1), ty = taa_clampi(cy + kCross[k][1], 0, rh - 1);
                float ddx = (float)tx - qx, ddy = (float)ty - qy;
                float d2 = ddx * ddx + ddy * ddy;
                float wgt = expf(-TAA_KERNEL_K * d2);
                float raw = in->depth ? in->depth[(size_t)ty * (size_t)rw + (size_t)tx] : 1.0f;
                TaaV3 c = taa_tm(taa_fetch_rgb(in->color, rw, rh, tx, ty), e);
                TaaV3 y = taa_rgb_to_ycocg(c);
                sum.x += c.x * wgt; sum.y += c.y * wgt; sum.z += c.z * wgt;
                wsum += wgt;
                if (wgt > wpeak) wpeak = wgt;
                if (d2 < best_d2) { best_d2 = d2; nearest_c = c; }
                m1.x += y.x; m1.y += y.y; m1.z += y.z;
                m2.x += y.x * y.x; m2.y += y.y * y.y; m2.z += y.z * y.z;
                if (raw < best_raw) { best_raw = raw; best_x = tx; best_y = ty; }
            }
            if (wsum > 1e-4f) {
                cur.x = sum.x / wsum; cur.y = sum.y / wsum; cur.z = sum.z / wsum;
            } else {
                cur = nearest_c;
            }
            if (best_raw > 1.0f) best_raw = 1.0f;
            lin_closest = taa_linear_depth(best_raw, in->near_plane, in->far_plane, in->gl_depth);

            /* 3. Camera motion from depth, replaced by per-object motion on that surface. */
            {
                float ndc_z = in->gl_depth ? best_raw * 2.0f - 1.0f : best_raw;
                float nx = uo_x * 2.0f - 1.0f, ny = uo_y * 2.0f - 1.0f;
                float px = m[0] * nx + m[4] * ny + m[8] * ndc_z + m[12];
                float py = m[1] * nx + m[5] * ny + m[9] * ndc_z + m[13];
                float pw = m[3] * nx + m[7] * ny + m[11] * ndc_z + m[15];
                if (fabsf(pw) < 1e-6f) pw = 1e-6f;
                mot_x = (px / pw) * 0.5f + 0.5f - uo_x;
                mot_y = (py / pw) * 0.5f + 0.5f - uo_y;
                /* inverse(view_proj) * (ndc, 1) is the world point scaled by 1 / w_cur,
                 * so pw = w_prev / w_cur: the previous view depth is pw * w_cur. */
                expected_depth = pw * lin_closest;
            }
            if (in->motion) {
                const float* mv = in->motion + ((size_t)best_y * (size_t)rw + (size_t)best_x) * 4u;
                if (mv[3] > 0.5f && fabsf(mv[2] - lin_closest) <= 0.02f * lin_closest + 0.05f) {
                    mot_x = mv[0];
                    mot_y = mv[1];
                    expected_depth = -1.0f; /* Object moved in depth too: skip the depth test */
                }
                /* 3b. Motion disocclusion: an object in the neighbourhood moves differently. */
                for (dy = -1; dy <= 1 && !mismatch; ++dy) {
                    for (dx = -1; dx <= 1; ++dx) {
                        int tx = taa_clampi(cx + dx, 0, rw - 1), ty = taa_clampi(cy + dy, 0, rh - 1);
                        const float* nv = in->motion + ((size_t)ty * (size_t)rw + (size_t)tx) * 4u;
                        float ex = (nv[0] - mot_x) * (float)ow, ey = (nv[1] - mot_y) * (float)oh;
                        if (nv[3] > 0.5f && ex * ex + ey * ey > TAA_MOTION_REJECT_PX * TAA_MOTION_REJECT_PX) {
                            mismatch = 1;
                            break;
                        }
                    }
                }
            }

            /* 4. History fetch and depth disocclusion. */
            {
                float hu = uo_x + mot_x, hv = uo_y + mot_y;
                if (!in->history || !in->history_valid || hu < 0.0f || hu > 1.0f || hv < 0.0f || hv > 1.0f) {
                    reject = 1;
                    hist = cur;
                } else {
                    int hx = taa_clampi((int)floorf(hu * (float)ow), 0, ow - 1);
                    int hy = taa_clampi((int)floorf(hv * (float)oh), 0, oh - 1);
                    float hist_depth = in->history[((size_t)hy * (size_t)ow + (size_t)hx) * 4u + 3u];
                    hist = taa_tm(taa_history_catmull_rom(in->history, ow, oh, hu, hv), e);
                    if (expected_depth > 0.0f && hist_depth > 0.0f &&
                        fabsf(hist_depth - expected_depth) > TAA_DEPTH_REJECT * expected_depth + 0.05f) {
                        reject = 1;
                    }
                }
            }

            /* 5. Variance clip, feedback, blend; back to linear HDR. */
            mu.x = m1.x / 5.0f; mu.y = m1.y / 5.0f; mu.z = m1.z / 5.0f;
            sigma.x = sqrtf(taa_maxf(m2.x / 5.0f - mu.x * mu.x, 0.0f));
            sigma.y = sqrtf(taa_maxf(m2.y / 5.0f - mu.y * mu.y, 0.0f));
            sigma.z = sqrtf(taa_maxf(m2.z / 5.0f - mu.z * mu.z, 0.0f));
            bmin.x = mu.x - TAA_CLIP_GAMMA * sigma.x; bmax.x = mu.x + TAA_CLIP_GAMMA * sigma.x;
            bmin.y = mu.y - TAA_CLIP_GAMMA * sigma.y; bmax.y = mu.y + TAA_CLIP_GAMMA * sigma.y;
            bmin.z = mu.z - TAA_CLIP_GAMMA * sigma.z; bmax.z = mu.z + TAA_CLIP_GAMMA * sigma.z;
            hist = taa_ycocg_to_rgb(taa_clip_aabb(taa_rgb_to_ycocg(hist), bmin, bmax));
            hist.x = taa_maxf(hist.x, 0.0f); hist.y = taa_maxf(hist.y, 0.0f); hist.z = taa_maxf(hist.z, 0.0f);

            alpha = TAA_ALPHA_MIN + (TAA_ALPHA_MAX - TAA_ALPHA_MIN) * taa_clampf(wpeak, 0.0f, 1.0f);
            {
                float spx = mot_x * (float)ow, spy = mot_y * (float)oh;
                float speed = sqrtf(spx * spx + spy * spy);
                alpha += taa_minf(speed * TAA_SPEED_ALPHA, TAA_SPEED_ALPHA_MAX);
            }
            if (mismatch) alpha = taa_maxf(alpha, TAA_MOTION_REJECT_ALPHA);
            if (reject) alpha = 1.0f;

            res.x = hist.x + (cur.x - hist.x) * alpha;
            res.y = hist.y + (cur.y - hist.y) * alpha;
            res.z = hist.z + (cur.z - hist.z) * alpha;
            res = taa_itm(res, e);
            o[0] = taa_minf(res.x, 65504.0f);
            o[1] = taa_minf(res.y, 65504.0f);
            o[2] = taa_minf(res.z, 65504.0f);
            o[3] = lin_closest;
        }
    }
    return SAGE_OK;
}
