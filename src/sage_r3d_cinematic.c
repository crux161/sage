/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M23 cinematic camera & post: physical-lens camera model, depth-of-field
 * and per-object motion-blur references.
 *
 * The references are the specification of shaders/sage_r3d_dof.frag.s2l and
 * shaders/sage_r3d_mblur.frag.s2l: the two implement the same steps in the
 * same order, so golden images produced here describe what the GPU passes do.
 * Conventions (shared with the M22 temporal resolve):
 *
 *  - "view uv" u in [0,1]^2 spans the rendered view at any resolution; row 0
 *    of every image is u.y = 0.
 *  - Motion is prev_uv - cur_uv in view-uv units.
 *  - Depth is the raw depth the projection produced: [0,1] on Vulkan
 *    (zero-to-one) and [-1,1] on GL; linear view depth is recovered with the
 *    same formula as the TAA resolve.
 *
 * Everything here is pure, deterministic C99 with no GPU or OS dependency.
 */
#include "sage/sage_render3d.h"

#include <math.h>
#include <string.h>

#define CINE_PI 3.14159265358979f
#define CINE_GOLDEN_ANGLE 2.39996323f /* radians, i * golden angle scatters a disc */
#define CINE_DOF_TAPS 16
#define CINE_MBLUR_TAPS 10
#define CINE_DOF_MIN_RADIUS 0.5f   /* below half a pixel there is nothing to gather */
#define CINE_MBLUR_MIN_LEN 0.75f   /* shorter streaks are sub-pixel: pass through */
#define CINE_MBLUR_NEIGHBOR_PX 2   /* neighbour-max tile radius, in render texels */

static float cine_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static int cine_clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* ---------------------------------------------------------------------------
 * Physical-lens camera model
 * -------------------------------------------------------------------------*/

float sage_camera_fov_y_deg(const SageCamera3D* camera) {
    float f_mm, sh;
    if (!camera) return 50.0f;
    f_mm = camera->focal_length_mm;
    if (f_mm > 1e-3f) {
        sh = camera->sensor_height_mm > 1e-3f ? camera->sensor_height_mm : 24.0f;
        {
            float fov = 2.0f * atanf(sh * 0.5f / f_mm) * (180.0f / CINE_PI);
            return cine_clampf(fov, 1.0f, 179.0f);
        }
    }
    return camera->fov_y_degrees > 1.0f ? camera->fov_y_degrees : 50.0f;
}

float sage_camera_focus_distance_m(const SageCamera3D* camera) {
    float dx, dy, dz, d;
    if (!camera) return 1.0f;
    if (camera->focus_distance_m > 1e-3f) return camera->focus_distance_m;
    dx = camera->target[0] - camera->position[0];
    dy = camera->target[1] - camera->position[1];
    dz = camera->target[2] - camera->position[2];
    d = sqrtf(dx * dx + dy * dy + dz * dz);
    return d > 1e-3f ? d : 1.0f;
}

float sage_camera_exposure_multiplier(const SageCamera3D* camera) {
    if (!camera) return 1.0f;
    return camera->exposure_multiplier > 0.0f ? camera->exposure_multiplier : 1.0f;
}

float sage_camera_shutter_scale(const SageCamera3D* camera) {
    float angle = camera && camera->shutter_angle_deg > 0.0f ? camera->shutter_angle_deg : 180.0f;
    return cine_clampf(angle / 360.0f, 0.0f, 1.0f);
}

float sage_camera_coc_px(const SageCamera3D* camera, float subject_distance_m, int32_t image_height_px) {
    float f_mm, sh, sf_m, s_m, aperture_mm, denom, coc_mm, sign;
    if (!camera || image_height_px <= 0 || !(subject_distance_m > 1e-4f)) return 0.0f;
    if (!(camera->f_stop > 1e-3f)) return 0.0f;
    sh = camera->sensor_height_mm > 1e-3f ? camera->sensor_height_mm : 24.0f;
    f_mm = camera->focal_length_mm;
    if (!(f_mm > 1e-3f)) {
        /* No explicit focal length: derive the equivalent from the resolved fov. */
        float fov = sage_camera_fov_y_deg(camera) * (CINE_PI / 180.0f);
        f_mm = sh * 0.5f / tanf(fov * 0.5f);
        if (!(f_mm > 1e-3f)) return 0.0f;
    }
    sf_m = sage_camera_focus_distance_m(camera) * 1000.0f;
    s_m = subject_distance_m * 1000.0f;
    if (!(sf_m > f_mm) || s_m <= 1e-3f) return 0.0f;
    aperture_mm = f_mm / camera->f_stop;
    /* Thin lens: c = A f |S - Sf| / (S (Sf - f)), in mm on the sensor. */
    denom = s_m * (sf_m - f_mm);
    if (denom <= 1e-6f) return 0.0f;
    coc_mm = aperture_mm * f_mm * fabsf(s_m - sf_m) / denom;
    sign = s_m < sf_m ? -1.0f : 1.0f;
    return sign * (coc_mm / sh) * (float)image_height_px;
}

float sage_r3d_motion_blur_length_px(float velocity_uv_x, float velocity_uv_y,
                                     int32_t width, int32_t height,
                                     float shutter_scale, float max_blur_px) {
    float px = velocity_uv_x * (float)(width > 0 ? width : 1);
    float py = velocity_uv_y * (float)(height > 0 ? height : 1);
    float len = sqrtf(px * px + py * py) * shutter_scale;
    float mx = max_blur_px > 0.0f ? max_blur_px : 0.0f;
    return cine_clampf(len, 0.0f, mx);
}

/* ---------------------------------------------------------------------------
 * Shared sampling helpers
 * -------------------------------------------------------------------------*/

static float cine_linear_depth(float raw, float n, float f, int gl_depth) {
    float ndc;
    if (raw >= 0.99999f) return f;
    if (gl_depth) {
        ndc = cine_clampf(raw, -1.0f, 1.0f) * 2.0f - 1.0f;
        return (2.0f * n * f) / fmaxf(f + n - ndc * (f - n), 1e-4f);
    }
    return (n * f) / fmaxf(f - raw * (f - n), 1e-4f);
}

/* Bilinear RGBA sample with clamp-to-edge; uv in [0,1], texel centres at (i+0.5)/w. */
static void cine_bilinear4(const float* img, int w, int h, float u, float v, float out[4]) {
    float fx, fy, tx, ty;
    float x0f, y0f;
    int x0, y0, k, xa, xb, ya, yb;
    const float *p00, *p10, *p01, *p11;
    if (!img) {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
        return;
    }
    fx = cine_clampf(u, 0.0f, 1.0f) * (float)w - 0.5f;
    fy = cine_clampf(v, 0.0f, 1.0f) * (float)h - 0.5f;
    x0f = floorf(fx);
    y0f = floorf(fy);
    tx = fx - x0f;
    ty = fy - y0f;
    x0 = (int)x0f;
    y0 = (int)y0f;
    xa = cine_clampi(x0, 0, w - 1); xb = cine_clampi(x0 + 1, 0, w - 1);
    ya = cine_clampi(y0, 0, h - 1); yb = cine_clampi(y0 + 1, 0, h - 1);
    p00 = img + ((size_t)ya * (size_t)w + (size_t)xa) * 4u;
    p10 = img + ((size_t)ya * (size_t)w + (size_t)xb) * 4u;
    p01 = img + ((size_t)yb * (size_t)w + (size_t)xa) * 4u;
    p11 = img + ((size_t)yb * (size_t)w + (size_t)xb) * 4u;
    for (k = 0; k < 4; ++k) {
        float a = p00[k] + (p10[k] - p00[k]) * tx;
        float b = p01[k] + (p11[k] - p01[k]) * tx;
        out[k] = a + (b - a) * ty;
    }
}

static float cine_texel_depth(const float* depth, int w, int h, int x, int y) {
    if (!depth) return 1.0f;
    x = cine_clampi(x, 0, w - 1);
    y = cine_clampi(y, 0, h - 1);
    return depth[(size_t)y * (size_t)w + (size_t)x];
}

/* Nearest-texel depth fetch (the shader uses texelFetch; depth filtering is not
 * guaranteed for D32F, so both sides sample the covering texel). */
static float cine_nearest_depth(const float* depth, int w, int h, float u, float v) {
    if (!depth) return 1.0f;
    return cine_texel_depth(depth, w, h,
                            (int)floorf(cine_clampf(u, 0.0f, 1.0f) * (float)w),
                            (int)floorf(cine_clampf(v, 0.0f, 1.0f) * (float)h));
}

/* ---------------------------------------------------------------------------
 * Depth of field: gather bokeh with near/far separation
 * -------------------------------------------------------------------------*/

static float dof_coc_radius(float depth_m, float focus_m, float aperture_mm, float focal_mm,
                            float sensor_h_mm, int32_t dst_h, float max_radius_px) {
    float focal_m, denom_m, coc_mm;
    focal_m = focal_mm * 0.001f;
    if (!(focus_m > focal_m) || depth_m <= 1e-4f) return 0.0f;
    denom_m = depth_m * (focus_m - focal_m);
    if (denom_m <= 1e-6f) return 0.0f;
    /* Thin lens in mm: c = A f |S - Sf| / (S (Sf - f)); A = aperture_mm,
     * f = focal_mm, distances in m, so the metre factors cancel down to /1000. */
    coc_mm = aperture_mm * focal_mm * fabsf(depth_m - focus_m) / (1000.0f * denom_m);
    return cine_clampf(0.5f * (coc_mm / sensor_h_mm) * (float)dst_h, 0.0f, max_radius_px);
}

SageResult sage_r3d_dof_resolve_reference(const SageR3dDofReferenceInput* in, float* out_rgba) {
    int ox, oy, i;
    float focus_m, focal_m, sensor_h;
    if (!in || !out_rgba || !in->color || in->src_w <= 0 || in->src_h <= 0 ||
        in->dst_w <= 0 || in->dst_h <= 0) {
        return SAGE_ERR_ARGUMENT;
    }
    focus_m = in->focus_m > 1e-3f ? in->focus_m : 1.0f;
    focal_m = in->focal_mm > 1e-3f ? in->focal_mm * 1e-3f : 0.05f;
    sensor_h = in->sensor_height_mm > 1e-3f ? in->sensor_height_mm : 24.0f;

    for (oy = 0; oy < in->dst_h; ++oy) {
        for (ox = 0; ox < in->dst_w; ++ox) {
            float u = ((float)ox + 0.5f) / (float)in->dst_w;
            float v = ((float)oy + 0.5f) / (float)in->dst_h;
            float depth_c, lin_c, center_r;
            float acc[3] = {0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;
            float* o = out_rgba + ((size_t)oy * (size_t)in->dst_w + (size_t)ox) * 4u;

            depth_c = cine_nearest_depth(in->depth, in->src_w, in->src_h, u, v);
            lin_c = cine_linear_depth(depth_c, in->near_plane, in->far_plane, in->gl_depth);
            center_r = dof_coc_radius(lin_c, focus_m, in->aperture_mm, in->focal_mm, sensor_h,
                                      in->dst_h, in->max_radius_px);

            /* Centre tap always contributes at full weight. */
            {
                float c4[4];
                cine_bilinear4(in->color, in->src_w, in->src_h, u, v, c4);
                acc[0] += c4[0];
                acc[1] += c4[1];
                acc[2] += c4[2];
                wsum += 1.0f;
            }

            for (i = 0; i < CINE_DOF_TAPS; ++i) {
                float r = sqrtf(((float)i + 0.5f) / (float)CINE_DOF_TAPS);
                float ang = (float)i * CINE_GOLDEN_ANGLE;
                float off = r * center_r; /* in dst pixels */
                float ou = u + cosf(ang) * off / (float)in->dst_w;
                float ov = v + sinf(ang) * off / (float)in->dst_h;
                float tap_c4[4], tap_depth_raw, tap_lin, tap_r, w;
                cine_bilinear4(in->color, in->src_w, in->src_h, ou, ov, tap_c4);
                tap_depth_raw = cine_nearest_depth(in->depth, in->src_w, in->src_h, ou, ov);
                tap_lin = cine_linear_depth(tap_depth_raw, in->near_plane, in->far_plane, in->gl_depth);
                tap_r = dof_coc_radius(tap_lin, focus_m, in->aperture_mm, in->focal_mm, sensor_h,
                                       in->dst_h, in->max_radius_px);

                /* Near/far separation: background taps never bleed over an
                 * in-focus or near-field pixel; every other tap must have its
                 * own blur disc reach this pixel. */
                w = 1.0f;
                if ((center_r < CINE_DOF_MIN_RADIUS || lin_c < focus_m) &&
                    tap_lin > lin_c * 1.02f) {
                    w = 0.0f;
                }
                if (w > 0.0f && tap_r < off - 1.0f) w = 0.0f;

                acc[0] += tap_c4[0] * w;
                acc[1] += tap_c4[1] * w;
                acc[2] += tap_c4[2] * w;
                wsum += w;
            }
            if (wsum < 1e-6f) wsum = 1e-6f;
            o[0] = acc[0] / wsum;
            o[1] = acc[1] / wsum;
            o[2] = acc[2] / wsum;
            o[3] = 1.0f;
        }
    }
    return SAGE_OK;
}

/* ---------------------------------------------------------------------------
 * Motion blur: neighbour-max velocity reconstruction, dithered cone integration
 * -------------------------------------------------------------------------*/

static float mblur_hash(uint32_t x, uint32_t y, uint32_t frame) {
    float fx = (float)(x & 1023u) + (float)(frame & 1023u) * 37.0f;
    float fy = (float)(y & 1023u) + (float)(frame & 1023u) * 17.0f;
    float s = sinf(fx * 12.9898f + fy * 78.233f) * 43758.5453f;
    return s - floorf(s);
}

/* Velocity at a render texel: per-object when the target covers it, else the
 * camera reprojection of that texel's depth. */
static void mblur_velocity_at(const SageR3dMotionBlurReferenceInput* in, int tx, int ty,
                              float u, float v, float out_mot[2]) {
    float raw = cine_texel_depth(in->depth, in->render_w, in->render_h, tx, ty);
    float ndc_z = in->gl_depth ? raw * 2.0f - 1.0f : raw;
    const float* m = in->reproj;
    float nx = u * 2.0f - 1.0f, ny = v * 2.0f - 1.0f;
    float px = m[0] * nx + m[4] * ny + m[8] * ndc_z + m[12];
    float py = m[1] * nx + m[5] * ny + m[9] * ndc_z + m[13];
    float pw = m[3] * nx + m[7] * ny + m[11] * ndc_z + m[15];
    float mot_x, mot_y;
    if (fabsf(pw) < 1e-6f) pw = 1e-6f;
    mot_x = (px / pw) * 0.5f + 0.5f - u;
    mot_y = (py / pw) * 0.5f + 0.5f - v;
    if (in->motion) {
        const float* mv = in->motion + ((size_t)cine_clampi(ty, 0, in->render_h - 1) * (size_t)in->render_w +
                                        (size_t)cine_clampi(tx, 0, in->render_w - 1)) * 4u;
        if (mv[3] > 0.5f) {
            float lin = cine_linear_depth(raw, in->near_plane, in->far_plane, in->gl_depth);
            if (fabsf(mv[2] - lin) <= 0.02f * lin + 0.05f) {
                mot_x = mv[0];
                mot_y = mv[1];
            }
        }
    }
    out_mot[0] = mot_x;
    out_mot[1] = mot_y;
}

SageResult sage_r3d_motion_blur_reference(const SageR3dMotionBlurReferenceInput* in, float* out_rgba) {
    int ox, oy, i;
    float shutter = cine_clampf(in ? in->shutter_scale : 0.5f, 0.0f, 1.0f);
    if (!in || !out_rgba || !in->color || in->render_w <= 0 || in->render_h <= 0 ||
        in->out_w <= 0 || in->out_h <= 0) {
        return SAGE_ERR_ARGUMENT;
    }

    for (oy = 0; oy < in->out_h; ++oy) {
        for (ox = 0; ox < in->out_w; ++ox) {
            float u = ((float)ox + 0.5f) / (float)in->out_w;
            float v = ((float)oy + 0.5f) / (float)in->out_h;
            int tx = (int)floorf(u * (float)in->render_w);
            int ty = (int)floorf(v * (float)in->render_h);
            float motif[2], best[2], best_len;
            float lens_px[2], len;
            float* o = out_rgba + ((size_t)oy * (size_t)in->out_w + (size_t)ox) * 4u;
            float c4[4];

            mblur_velocity_at(in, tx, ty, u, v, motif);
            best[0] = motif[0];
            best[1] = motif[1];
            best_len = sage_r3d_motion_blur_length_px(best[0], best[1], in->out_w, in->out_h, 1.0f, 1e9f);
            {
                static const int kOff[4][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}};
                for (i = 0; i < 4; ++i) {
                    float nm[2], nl;
                    int nx = tx + kOff[i][0], ny = ty + kOff[i][1];
                    float nu = ((float)cine_clampi(nx, 0, in->render_w - 1) + 0.5f) / (float)in->render_w;
                    float nv = ((float)cine_clampi(ny, 0, in->render_h - 1) + 0.5f) / (float)in->render_h;
                    mblur_velocity_at(in, nx, ny, nu, nv, nm);
                    nl = sage_r3d_motion_blur_length_px(nm[0], nm[1], in->out_w, in->out_h, 1.0f, 1e9f);
                    if (nl > best_len) {
                        best[0] = nm[0];
                        best[1] = nm[1];
                        best_len = nl;
                    }
                }
            }
            len = cine_clampf(best_len * shutter, 0.0f, in->max_blur_px);
            if (len < CINE_MBLUR_MIN_LEN) {
                cine_bilinear4(in->color, in->out_w, in->out_h, u, v, c4);
                o[0] = c4[0]; o[1] = c4[1]; o[2] = c4[2]; o[3] = 1.0f;
                continue;
            }
            lens_px[0] = best[0] * (float)in->out_w;
            lens_px[1] = best[1] * (float)in->out_h;
            {
                float inv = 1.0f / fmaxf(sqrtf(lens_px[0] * lens_px[0] + lens_px[1] * lens_px[1]), 1e-6f);
                float dx = lens_px[0] * inv;
                float dy = lens_px[1] * inv;
                float dither = mblur_hash((uint32_t)ox, (uint32_t)oy, in->frame_index);
                float acc[3] = {0.0f, 0.0f, 0.0f};
                float wsum = 0.0f;
                for (i = 0; i < CINE_MBLUR_TAPS; ++i) {
                    float phase = ((float)i + dither) / (float)CINE_MBLUR_TAPS - 0.5f;
                    float w = 1.0f - fabsf(phase) * 2.0f; /* Reeves-Hinshaw cone */
                    float su = u + dx * len * phase / (float)in->out_w;
                    float sv = v + dy * len * phase / (float)in->out_h;
                    cine_bilinear4(in->color, in->out_w, in->out_h, su, sv, c4);
                    acc[0] += c4[0] * w;
                    acc[1] += c4[1] * w;
                    acc[2] += c4[2] * w;
                    wsum += w;
                }
                if (wsum < 1e-6f) wsum = 1e-6f;
                o[0] = acc[0] / wsum;
                o[1] = acc[1] / wsum;
                o[2] = acc[2] / wsum;
                o[3] = 1.0f;
            }
        }
    }
    return SAGE_OK;
}
