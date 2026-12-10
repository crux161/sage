/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M23 Integration Test — Physical camera, depth of field, motion blur,
 * cinematic post and offline shot reference.
 *
 *   1. Physical-lens camera model: focal/fov/sensor round trips, focus
 *      resolution, shutter scale, exposure, thin-lens CoC.
 *   2. Depth-of-field reference (the Ink path / golden images): an analytic
 *      three-band scene; in-focus and near bands stay sharp, the far band
 *      blurs by the predicted CoC, near/far separation rejects background
 *      bleeding, and reruns are bit-identical.
 *   3. Motion-blur reference: per-object velocity streaks, camera-reprojection
 *      streaks, zero-motion passthrough and deterministic dithering.
 *   4. sage_seq physical camera keys: rack focus / dolly-zoom interpolation,
 *      time-addressable evaluation for offline export, bit-identical reruns.
 *   5. Profile v3 semantics: DoF/motion-blur tiers per preset, validation
 *      adjustments, budget accounting.
 *   6. Headless Vulkan: reserved profile switches allocate nothing; CINEMATIC
 *      engages DoF and motion blur; GPU DoF defocuses the background and the
 *      motion-blur trail appears; lens post (letterbox/CA/grain) applies; and
 *      a scripted shot rendered in real time (TAA + DoF + motion blur) reaches
 *      >= 28 dB against a 64-subframe accumulated reference.
 */
#include "sage/sage_asset.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"
#include "sage/sage_seq.h"
#include "sage/sage_sky.h"

#include <algorithm>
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

static const float kPi = 3.14159265358979f;

static SageR3dQualityProfile preset(SageR3dQualityPreset p) {
    SageR3dQualityProfile q;
    std::memset(&q, 0, sizeof(q));
    CHECK(sage_r3d_quality_preset(p, &q) == SAGE_OK);
    return q;
}

/* ===================================================================== 1 */
static void test_camera_model() {
    SageCamera3D cam = sage_r3d_camera_default();
    /* Legacy camera: fov passes through, no physical lens. */
    CHECK(std::fabs(sage_camera_fov_y_deg(&cam) - 50.0f) < 1e-4f);
    CHECK(sage_camera_coc_px(&cam, 5.0f, 1080) == 0.0f);
    CHECK(std::fabs(sage_camera_shutter_scale(&cam) - 0.5f) < 1e-6f);
    CHECK(std::fabs(sage_camera_exposure_multiplier(&cam) - 1.0f) < 1e-6f);

    /* 50 mm on a 24 mm sensor: 2 atan(12 / 50). */
    cam.focal_length_mm = 50.0f;
    cam.sensor_height_mm = 24.0f;
    {
        float expect = 2.0f * std::atan(12.0f / 50.0f) * (180.0f / kPi);
        CHECK(std::fabs(sage_camera_fov_y_deg(&cam) - expect) < 1e-3f);
    }
    /* Focal length wins over fov_y_degrees. */
    cam.fov_y_degrees = 120.0f;
    {
        float expect = 2.0f * std::atan(12.0f / 50.0f) * (180.0f / kPi);
        CHECK(std::fabs(sage_camera_fov_y_deg(&cam) - expect) < 1e-3f);
    }

    /* Focus distance: explicit, else the look-at distance. */
    CHECK(std::fabs(sage_camera_focus_distance_m(&cam) - std::sqrt(56.25f + 196.0f)) < 1e-3f);
    cam.focus_distance_m = 2.5f;
    CHECK(std::fabs(sage_camera_focus_distance_m(&cam) - 2.5f) < 1e-6f);

    /* Shutter & exposure resolution. */
    cam.shutter_angle_deg = 90.0f;
    CHECK(std::fabs(sage_camera_shutter_scale(&cam) - 0.25f) < 1e-6f);
    cam.shutter_angle_deg = 400.0f;
    CHECK(std::fabs(sage_camera_shutter_scale(&cam) - 1.0f) < 1e-6f);
    cam.exposure_multiplier = 1.7f;
    CHECK(std::fabs(sage_camera_exposure_multiplier(&cam) - 1.7f) < 1e-6f);

    /* Thin-lens CoC: zero at focus, signed by near/far field, monotonic. */
    cam.f_stop = 2.0f;
    cam.shutter_angle_deg = 0.0f;
    CHECK(sage_camera_coc_px(&cam, 2.5f, 1080) == 0.0f);
    {
        float near_coc = sage_camera_coc_px(&cam, 1.0f, 1080);
        float far_coc = sage_camera_coc_px(&cam, 10.0f, 1080);
        float far_coc2 = sage_camera_coc_px(&cam, 20.0f, 1080);
        CHECK(near_coc < 0.0f);
        CHECK(far_coc > 0.0f);
        CHECK(std::fabs(far_coc2) > std::fabs(far_coc));
        /* Symmetric magnitude about focus for a subject at ±d: c ∝ |S-Sf| / (S(Sf-f)),
         * so it differs; just assert a hand-computed value at S = 2 * Sf. */
        {
            float f_mm = 50.0f, n = 2.0f, sh = 24.0f;
            float sf = 2500.0f, s = 10000.0f;
            float coc_mm = (f_mm / n) * f_mm * std::fabs(s - sf) / (s * (sf - f_mm));
            float expect = coc_mm / sh * 1080.0f;
            CHECK(std::fabs(far_coc - expect) < 1e-2f * expect);
        }
    }
    /* No aperture -> pinhole, no CoC even in the far field. */
    cam.f_stop = 0.0f;
    CHECK(sage_camera_coc_px(&cam, 10.0f, 1080) == 0.0f);

    /* A camera specified by fov + f-stop (no explicit focal) derives the
     * equivalent focal length, so DoF still works. */
    {
        SageCamera3D fovcam = sage_r3d_camera_default();
        fovcam.f_stop = 2.0f;
        SageCamera3D focalcam = sage_r3d_camera_default();
        focalcam.f_stop = 2.0f;
        focalcam.focal_length_mm = 24.0f * 0.5f / std::tan(fovcam.fov_y_degrees * 0.5f * kPi / 180.0f);
        CHECK(focalcam.focal_length_mm > 1.0f);
        CHECK(std::fabs(sage_camera_coc_px(&fovcam, 8.0f, 540) -
                        sage_camera_coc_px(&focalcam, 8.0f, 540)) < 1e-3f);
    }

    /* Motion-blur length helper. */
    CHECK(sage_r3d_motion_blur_length_px(0.0f, 0.0f, 1920, 1080, 0.5f, 64.0f) == 0.0f);
    {
        float l = sage_r3d_motion_blur_length_px(0.01f, 0.0f, 1000, 500, 0.5f, 64.0f);
        CHECK(std::fabs(l - 5.0f) < 1e-4f);
        float clamped = sage_r3d_motion_blur_length_px(0.5f, 0.0f, 1000, 500, 1.0f, 64.0f);
        CHECK(std::fabs(clamped - 64.0f) < 1e-4f);
    }
}

/* ===================================================================== 2 */
static void fill_band(float* img, int w, int h, int x0, int x1, const float rgb[3]) {
    for (int y = 0; y < h; ++y) {
        for (int x = x0; x < x1; ++x) {
            float* p = img + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            p[0] = rgb[0]; p[1] = rgb[1]; p[2] = rgb[2]; p[3] = 1.0f;
        }
    }
}

static double region_mae(const float* a, const float* b, int w, int x0, int x1, int y0, int y1) {
    double sum = 0.0;
    int n = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const float* pa = a + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            const float* pb = b + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            for (int k = 0; k < 3; ++k) {
                sum += std::fabs((double)pa[k] - (double)pb[k]);
                n++;
            }
        }
    }
    return n ? sum / n : 0.0;
}

static void test_dof_reference() {
    const int W = 128, H = 192;
    /* Three depth bands: near (1 m), focus (3 m), far (30 m). The far band has
     * a vertical blue/cyan edge so blur width is measurable. */
    std::vector<float> color((size_t)W * H * 4u, 0.0f);
    std::vector<float> depth((size_t)W * H, 0.0f);
    const float red[3] = {1.0f, 0.0f, 0.0f}, green[3] = {0.0f, 1.0f, 0.0f};
    const float blue[3] = {0.0f, 0.0f, 1.0f}, cyan[3] = {0.0f, 1.0f, 1.0f};
    const int near_end = 42, far_start = 86, far_split = 107;
    fill_band(color.data(), W, H, 0, near_end, red);
    fill_band(color.data(), W, H, near_end, far_start, green);
    fill_band(color.data(), W, H, far_start, far_split, blue);
    fill_band(color.data(), W, H, far_split, W, cyan);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            depth[(size_t)y * (size_t)W + (size_t)x] = (x < near_end) ? 0.9f : ((x < far_start) ? 3.0f : 30.0f);
        }
    }

    SageCamera3D cam = sage_r3d_camera_default();
    cam.focal_length_mm = 50.0f;
    cam.sensor_height_mm = 24.0f;
    cam.f_stop = 1.4f;
    cam.focus_distance_m = 3.0f;
    float far_coc = sage_camera_coc_px(&cam, 30.0f, H);
    CHECK(far_coc > 4.0f); /* several pixels of diameter, so the blur is visible */

    SageR3dDofReferenceInput in;
    std::memset(&in, 0, sizeof(in));
    in.color = color.data();
    in.depth = depth.data();
    in.src_w = W; in.src_h = H;
    in.dst_w = W; in.dst_h = H;
    in.focus_m = 3.0f;
    in.aperture_mm = 50.0f / 1.4f;
    in.focal_mm = 50.0f;
    in.sensor_height_mm = 24.0f;
    in.near_plane = 0.1f;
    in.far_plane = 200.0f;
    in.gl_depth = 0;
    in.max_radius_px = 16.0f;

    /* The CPU reference takes raw depth; invert the projection's
     * linear-depth formula for the chosen view distances. */
    for (int i = 0; i < W * H; ++i) {
        float z = depth[(size_t)i];
        depth[(size_t)i] = (in.far_plane * (z - in.near_plane)) /
                           (z * (in.far_plane - in.near_plane));
    }

    std::vector<float> out((size_t)W * H * 4u);
    CHECK(sage_r3d_dof_resolve_reference(&in, out.data()) == SAGE_OK);
    std::vector<float> out2((size_t)W * H * 4u);
    CHECK(sage_r3d_dof_resolve_reference(&in, out2.data()) == SAGE_OK);
    CHECK(std::memcmp(out.data(), out2.data(), out.size() * sizeof(float)) == 0);

    /* In-focus band interior stays sharp. */
    double mae_focus = region_mae(color.data(), out.data(), W, near_end + 10, far_start - 10, H / 4, 3 * H / 4);
    CHECK(mae_focus < 0.02);
    /* Near band keeps its own color: background taps do not bleed over it. */
    double mae_near = region_mae(color.data(), out.data(), W, 6, near_end - 6, H / 4, 3 * H / 4);
    CHECK(mae_near < 0.06);
    /* Far band (solid areas away from the internal edge) keeps its mean color. */
    double mae_far = region_mae(color.data(), out.data(), W, far_start + 6, far_split - 8, H / 4, 3 * H / 4);
    CHECK(mae_far < 0.05);

    /* The far edge must blur over roughly the CoC width, and clearly less sharp
     * than the input. */
    {
        int y = H / 2;
        float max_step_in = 0.0f, max_step_out = 0.0f;
        int span = 0;
        for (int x = far_start; x + 1 < W; ++x) {
            const float* p0 = color.data() + ((size_t)y * W + (size_t)x) * 4u;
            const float* p1 = color.data() + ((size_t)y * W + (size_t)(x + 1)) * 4u;
            const float* q0 = out.data() + ((size_t)y * W + (size_t)x) * 4u;
            const float* q1 = out.data() + ((size_t)y * W + (size_t)(x + 1)) * 4u;
            float d_in = 0.0f, d_out = 0.0f;
            for (int k = 0; k < 3; ++k) {
                d_in += std::fabs(p1[k] - p0[k]);
                d_out += std::fabs(q1[k] - q0[k]);
            }
            max_step_in = std::max(max_step_in, d_in);
            max_step_out = std::max(max_step_out, d_out);
            if (q0[1] > 0.15f && q0[1] < 0.85f) span++; /* transition columns on green */
        }
        CHECK(max_step_in > 0.9f); /* blue -> cyan is a one-channel step */
        CHECK(max_step_out < max_step_in * 0.5f);
        float radius = std::fabs(far_coc) * 0.5f;
        CHECK(span >= (int)(radius * 0.8f));
        CHECK(span <= (int)(radius * 3.5f + 2.0f));
    }

    /* Half-resolution pass runs and stays finite. */
    {
        std::vector<float> half((size_t)(W / 2) * (H / 2) * 4u);
        in.dst_w = W / 2;
        in.dst_h = H / 2;
        CHECK(sage_r3d_dof_resolve_reference(&in, half.data()) == SAGE_OK);
        for (size_t i = 0; i < half.size(); ++i) CHECK(std::isfinite(half[i]));
    }
}

/* ===================================================================== 3 */
static void test_motion_blur_reference() {
    const int W = 128, H = 72;
    std::vector<float> color((size_t)W * H * 4u, 0.0f);
    std::vector<float> motion((size_t)W * H * 4u, 0.0f);
    std::vector<float> depth((size_t)W * H, 0.9805f); /* raw depth for a linear 5 m */
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float* p = color.data() + ((size_t)y * W + (size_t)x) * 4u;
            bool box = (x >= 48 && x < 72 && y >= 24 && y < 48);
            p[0] = p[1] = p[2] = box ? 1.0f : 0.2f;
            p[3] = 1.0f;
            if (box) {
                float* m = motion.data() + ((size_t)y * W + (size_t)x) * 4u;
                m[0] = 0.08f; /* prev_uv - cur_uv: the box moved right */
                m[1] = 0.0f;
                m[2] = 5.0f;
                m[3] = 1.0f;
            }
        }
    }

    SageR3dMotionBlurReferenceInput in;
    std::memset(&in, 0, sizeof(in));
    in.color = color.data();
    in.depth = depth.data();
    in.motion = motion.data();
    in.render_w = W; in.render_h = H;
    in.out_w = W; in.out_h = H;
    sage_mat4_identity((SageMat4*)in.reproj);
    in.near_plane = 0.1f;
    in.far_plane = 200.0f;
    in.gl_depth = 0;
    in.shutter_scale = 0.5f;
    in.max_blur_px = 32.0f;
    in.frame_index = 3u;

    std::vector<float> out((size_t)W * H * 4u);
    CHECK(sage_r3d_motion_blur_reference(&in, out.data()) == SAGE_OK);
    std::vector<float> out2((size_t)W * H * 4u);
    CHECK(sage_r3d_motion_blur_reference(&in, out2.data()) == SAGE_OK);
    CHECK(std::memcmp(out.data(), out2.data(), out.size() * sizeof(float)) == 0);

    /* The streak length is |v| * width * shutter = 0.08 * 128 * 0.5 = 5.12 px. */
    {
        int y = H / 2;
        float trail = 0.0f, far_bg = 0.0f;
        int x_edge = 72; /* right edge of the box */
        /* prev - cur > 0 means the object moved left across the frame? Either way
         * the exposed trail lies on both sides; probe just outside the edge. */
        trail = out[((size_t)y * W + (size_t)x_edge) * 4u];
        far_bg = out[((size_t)y * W + (size_t)(x_edge + 40)) * 4u];
        CHECK(trail > 0.25f);          /* brightened by the moving box */
        CHECK(std::fabs(far_bg - 0.2f) < 0.01f); /* far background untouched */
        /* Interior stays bright. */
        CHECK(out[((size_t)y * W + (size_t)60) * 4u] > 0.85f);
    }

    /* Zero motion passes the image through (bit-identical for same dither). */
    {
        std::vector<float> still((size_t)W * H * 4u, 0.0f);
        for (int i = 0; i < W * H; ++i) {
            float* p = still.data() + (size_t)i * 4u;
            p[0] = 0.3f; p[1] = 0.4f; p[2] = 0.5f; p[3] = 1.0f;
        }
        in.color = still.data();
        in.motion = nullptr;
        std::vector<float> passthrough((size_t)W * H * 4u);
        CHECK(sage_r3d_motion_blur_reference(&in, passthrough.data()) == SAGE_OK);
        double mae = region_mae(still.data(), passthrough.data(), W, 0, W, 0, H);
        CHECK(mae < 1e-4);
        in.color = color.data();
        in.motion = motion.data();
    }

    /* Camera reprojection only (no motion target): a uniform 0.02 uv shift keeps
     * constant regions unchanged and smears the box edges. */
    {
        SageMat4 t;
        sage_mat4_identity(&t);
        t.m[12] = 0.20f; /* ndc x shift -> 0.10 uv (12.8 px at 128 wide) */
        std::memcpy(in.reproj, t.m, sizeof(in.reproj));
        in.motion = nullptr;
        std::vector<float> camout((size_t)W * H * 4u);
        CHECK(sage_r3d_motion_blur_reference(&in, camout.data()) == SAGE_OK);
        int y = H / 2;
        float bg = camout[((size_t)y * W + (size_t)4) * 4u];
        CHECK(std::fabs(bg - 0.2f) < 0.02f); /* constant background stays constant */
        float edge_left = camout[((size_t)y * W + (size_t)46) * 4u];
        CHECK(edge_left > 0.25f && edge_left < 0.95f); /* smeared edge */
        in.motion = motion.data();
        sage_mat4_identity((SageMat4*)in.reproj);
    }
}

/* ===================================================================== 4 */
static void test_seq_physical_camera() {
    SageSequencer* seq = sage_seq_create(nullptr);
    CHECK(seq != nullptr);
    if (!seq) return;
    sage_seq_set_duration(seq, 4.0f, 0);

    SageSeqCamKey a, b;
    std::memset(&a, 0, sizeof(a));
    std::memset(&b, 0, sizeof(b));
    a.time_s = 0.0f;
    a.position[0] = 0.0f; a.position[1] = 1.5f; a.position[2] = 6.0f;
    a.target[1] = 1.0f;
    a.fov_y_degrees = 50.0f;
    a.focal_length_mm = 35.0f;
    a.sensor_height_mm = 24.0f;
    a.f_stop = 2.0f;
    a.focus_distance_m = 2.0f;
    a.shutter_angle_deg = 180.0f;
    a.exposure_multiplier = 1.0f;
    b = a;
    b.time_s = 4.0f;
    b.position[2] = 2.0f; /* dolly in while the focal length zooms */
    b.focal_length_mm = 85.0f;
    b.f_stop = 8.0f;
    b.focus_distance_m = 6.0f;
    b.shutter_angle_deg = 90.0f;
    b.exposure_multiplier = 2.0f;
    CHECK(sage_seq_add_cam_key(seq, &a) == SAGE_OK);
    CHECK(sage_seq_add_cam_key(seq, &b) == SAGE_OK);

    /* Midpoint: smooth Hermite ease at u = 0.5 is exactly 0.5. */
    sage_seq_seek(seq, 2.0f);
    SageCamera3D mid1, mid2;
    CHECK(sage_seq_eval_camera(seq, &mid1) == 1);
    CHECK(std::fabs(mid1.focus_distance_m - 4.0f) < 1e-4f);
    CHECK(std::fabs(mid1.focal_length_mm - 60.0f) < 1e-4f);
    CHECK(std::fabs(mid1.f_stop - 5.0f) < 1e-4f);
    CHECK(std::fabs(mid1.shutter_angle_deg - 135.0f) < 1e-4f);
    CHECK(std::fabs(mid1.exposure_multiplier - 1.5f) < 1e-4f);
    CHECK(std::fabs(mid1.sensor_height_mm - 24.0f) < 1e-6f);

    /* Time-addressable evaluation does not move the playhead and matches the
     * playhead evaluation exactly. */
    float t_before = sage_seq_time(seq);
    CHECK(sage_seq_eval_camera_at(seq, 2.0f, &mid2) == 1);
    CHECK(sage_seq_time(seq) == t_before);
    CHECK(std::memcmp(&mid1, &mid2, sizeof(mid1)) == 0);
    CHECK(sage_seq_eval_camera_at(seq, 100.0f, &mid2) == 1); /* clamps to the last key */
    CHECK(std::fabs(mid2.focus_distance_m - 6.0f) < 1e-6f);

    /* Deterministic export clock: the same time always yields the same camera. */
    SageCamera3D e1, e2;
    CHECK(sage_seq_eval_camera_at(seq, 1.234567f, &e1) == 1);
    CHECK(sage_seq_eval_camera_at(seq, 1.234567f, &e2) == 1);
    CHECK(std::memcmp(&e1, &e2, sizeof(e1)) == 0);

    sage_seq_destroy(seq);
}

/* ===================================================================== 5 */
static void test_profile() {
    SageR3dQualityProfile kumo = preset(SAGE_R3D_QUALITY_KUMO_G610);
    SageR3dQualityProfile desk = preset(SAGE_R3D_QUALITY_DESKTOP);
    SageR3dQualityProfile cine = preset(SAGE_R3D_QUALITY_CINEMATIC);
    SageR3dQualityProfile auth = preset(SAGE_R3D_QUALITY_AUTHORING);
    CHECK(kumo.version == SAGE_R3D_QUALITY_PROFILE_VERSION && SAGE_R3D_QUALITY_PROFILE_VERSION >= 4u);
    CHECK(kumo.depth_of_field == SAGE_R3D_RES_OFF && kumo.motion_blur == 0u);
    CHECK(desk.depth_of_field == SAGE_R3D_RES_HALF && desk.motion_blur == 1u);
    CHECK(cine.depth_of_field == SAGE_R3D_RES_FULL && cine.motion_blur == 1u);
    CHECK(auth.depth_of_field == SAGE_R3D_RES_OFF && auth.motion_blur == 0u);

    /* Motion blur requires the temporal resolve; DoF does not. */
    SageR3dQualityProfile bad = desk, out;
    uint32_t adj = 0;
    bad.temporal_aa = SAGE_R3D_TAA_OFF;
    bad.motion_blur = 1u;
    CHECK(sage_r3d_quality_validate(&bad, &out, &adj) == SAGE_OK);
    CHECK(out.motion_blur == 0u && (adj & SAGE_R3D_QUALITY_ADJ_TEMPORAL) != 0u);
    bad = desk;
    bad.motion_blur = 9u;
    CHECK(sage_r3d_quality_validate(&bad, &out, &adj) == SAGE_OK);
    CHECK(out.motion_blur == 1u && (adj & SAGE_R3D_QUALITY_ADJ_RANGE) != 0u);

    /* DoF/MB targets are counted in the budget. */
    {
        uint64_t base = sage_r3d_quality_target_bytes(&auth, 1280, 720, 0);
        SageR3dQualityProfile with = auth;
        with.depth_of_field = SAGE_R3D_RES_FULL;
        uint64_t dof = sage_r3d_quality_target_bytes(&with, 1280, 720, 0);
        CHECK(dof > base);
        with = auth;
        with.temporal_aa = SAGE_R3D_TAA_ON;
        with.upscaler = SAGE_R3D_UPSCALE_TAAU;
        uint64_t taa = sage_r3d_quality_target_bytes(&with, 1280, 720, 0);
        with.motion_blur = 1u;
        uint64_t mb = sage_r3d_quality_target_bytes(&with, 1280, 720, 0);
        CHECK(mb > taa);
    }
}

/* ===================================================================== 6 */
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

static void scene_begin(Scene& s, const SageCamera3D* cam_in, const SagePostConfig3D* post_in) {
    SageCamera3D cam = *cam_in;
    SageSunLight3D sun = sage_r3d_sun_default();
    sun.direction[0] = -0.4f; sun.direction[1] = -0.8f; sun.direction[2] = -0.45f;
    sun.intensity = 3.5f;
    sun.shadow_extent = 8.0f;
    sun.cast_shadows = 1;
    SagePostConfig3D post = post_in ? *post_in : sage_r3d_post_default();
    post.vignette = 0.0f;
    post.bloom_strength = 0.0f;
    sage_r3d_begin_scene(s.r3d, &cam, &sun, &post);
}

/* Static scene; vehicle_x < 90 adds a moving box ("vehicle") with its previous position. */
static void scene_draw(Scene& s, float vehicle_x, float vehicle_prev_x, bool give_motion) {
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

static SageR3dQualityProfile no_temporal(SageR3dQualityProfile q) {
    q.temporal_aa = SAGE_R3D_TAA_OFF;
    q.upscaler = SAGE_R3D_UPSCALE_BILINEAR;
    q.motion_vectors = SAGE_R3D_MOTION_CAMERA;
    q.taa_sharpen = 0.0f;
    q.motion_blur = 0u;
    q.dynamic_resolution = 0u;
    q.render_scale = 1.0f;
    q.dynres_min_scale = q.dynres_max_scale = 1.0f;
    return q;
}

static double psnr_rgb(const std::vector<float>& a, const std::vector<float>& b) {
    double mse = 0.0;
    size_t n = 0;
    for (size_t i = 0; i < a.size(); i += 4) {
        for (int k = 0; k < 3; ++k) {
            double d = (double)a[i + k] - (double)b[i + k];
            mse += d * d;
            n++;
        }
    }
    mse /= (double)n;
    if (mse <= 1e-12) return 99.0;
    return 10.0 * std::log10(1.0 / mse);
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

/* Luma-ish high-frequency energy (sum of horizontal neighbour differences). */
static double hf_energy(const std::vector<float>& img, int w, int h, int y0, int y1) {
    double sum = 0.0;
    for (int y = y0; y < y1; ++y) {
        for (int x = 0; x + 1 < w; ++x) {
            const float* a = img.data() + ((size_t)y * w + (size_t)x) * 4u;
            const float* b = img.data() + ((size_t)y * w + (size_t)(x + 1)) * 4u;
            sum += std::fabs((double)a[0] - (double)b[0]) + std::fabs((double)a[1] - (double)b[1]) +
                   std::fabs((double)a[2] - (double)b[2]);
        }
    }
    return sum / (double)((y1 - y0) * (w - 1) * 3);
}

static void test_vulkan(const Assets& assets, SageMaterialLib* lib, const SageSky* sky) {
    const int W = 480, H = 272;
    SageGpuDevice* gpu = create_vulkan(W, H);
    if (!gpu) {
        std::printf("[m23] Vulkan unavailable; skipping GPU checks\n");
        return;
    }
    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    std::printf("[m23] Vulkan device: %s\n", info.device_name);

    Scene s;
    if (make_scene(s, gpu, assets, lib, sky, W, H)) {
        SageRender3DStats st;
        std::vector<float> img, img2;

        SageR3dQualityProfile all[4] = {preset(SAGE_R3D_QUALITY_KUMO_G610), preset(SAGE_R3D_QUALITY_DESKTOP),
                                        preset(SAGE_R3D_QUALITY_CINEMATIC), preset(SAGE_R3D_QUALITY_AUTHORING)};
        /* Keep the CINEMATIC reservation affordable at test time. */
        all[2].shadow_far_size = 1024u;
        all[2].shadow_near_size = 512u;
        all[2].shadow_pcf_radius = 1u;
        CHECK(sage_r3d_reserve_quality_profiles(s.r3d, all, 4u) == SAGE_OK);

        SageCamera3D cam = sage_r3d_camera_default();
        cam.position[0] = 0.6f; cam.position[1] = 1.7f; cam.position[2] = 4.4f;
        cam.target[0] = 0.0f; cam.target[1] = 0.4f; cam.target[2] = 0.0f;
        cam.fov_y_degrees = 50.0f;
        SagePostConfig3D post = sage_r3d_post_default();

        /* --- Reserved switching with the cinematic stages: zero reallocations. --- */
        sage_r3d_get_stats(s.r3d, &st);
        uint32_t reallocs_before = st.quality_reallocations;
        for (int cycle = 0; cycle < 2; ++cycle) {
            for (int p = 0; p < 4; ++p) {
                CHECK(sage_r3d_set_quality_profile(s.r3d, &all[p]) == SAGE_OK);
                scene_begin(s, &cam, &post);
                scene_draw(s, 90.0f, 90.0f, false);
                CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            }
        }
        sage_r3d_get_stats(s.r3d, &st);
        CHECK(st.quality_reallocations == reallocs_before);
        CHECK(st.quality_switches >= 8u);

        /* --- CINEMATIC with a physical camera engages DoF and motion blur. --- */
        {
            SageR3dQualityProfile cine = all[2];
            CHECK(sage_r3d_set_quality_profile(s.r3d, &cine) == SAGE_OK);
            SageCamera3D pc = cam;
            pc.focal_length_mm = 50.0f;
            pc.sensor_height_mm = 24.0f;
            pc.f_stop = 2.8f;
            pc.focus_distance_m = 1.6f;
            scene_begin(s, &pc, &post);
            scene_draw(s, 0.4f, 0.3f, true);
            CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.dof_active == 1);
            CHECK(st.motion_blur_active == 1);
            CHECK(st.motion_objects > 0u);
            CHECK(st.dof_coc_scale_px > 0.0f);
            std::printf("[m23] CINEMATIC cinematic stages: dof=%d mb=%d motion_objects=%u coc=%.2fpx\n",
                        st.dof_active, st.motion_blur_active, st.motion_objects, st.dof_coc_scale_px);
        }

        /* --- GPU DoF defocuses the far floor; a pinhole camera leaves it sharp. --- */
        {
            SageR3dQualityProfile cine = all[2];
            CHECK(sage_r3d_set_quality_profile(s.r3d, &cine) == SAGE_OK);
            SageCamera3D pc = cam;
            pc.focal_length_mm = 50.0f;
            pc.f_stop = 1.2f;
            pc.focus_distance_m = 1.0f;
            for (int i = 0; i < 6; ++i) { /* warm the temporal history */
                scene_begin(s, &pc, &post);
                scene_draw(s, 90.0f, 90.0f, false);
                CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            }
            readback(s, img);
            double hf_dof = hf_energy(img, W, H, H / 2, H);
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.dof_active == 1);

            SageCamera3D sharp = pc;
            sharp.f_stop = 0.0f;
            for (int i = 0; i < 6; ++i) {
                scene_begin(s, &sharp, &post);
                scene_draw(s, 90.0f, 90.0f, false);
                CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            }
            readback(s, img2);
            double hf_sharp = hf_energy(img2, W, H, H / 2, H);
            std::printf("[m23] GPU DoF floor detail: dof %.4f vs sharp %.4f (ratio %.2f)\n",
                        hf_dof, hf_sharp, hf_sharp > 0.0 ? hf_dof / hf_sharp : 0.0);
            CHECK(hf_sharp > 0.0);
            CHECK(hf_dof < 0.7 * hf_sharp);
        }

        /* --- GPU motion blur leaves a trail behind the moving box. --- */
        {
            SageR3dQualityProfile cine = all[2];
            CHECK(sage_r3d_set_quality_profile(s.r3d, &cine) == SAGE_OK);
            SageCamera3D pc = cam;
            pc.f_stop = 0.0f;
            float xs[4] = {0.0f, 0.4f, 0.8f, 1.2f};
            for (int i = 0; i < 6; ++i) {
                scene_begin(s, &pc, &post);
                scene_draw(s, xs[2], xs[1], true);
                CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            }
            readback(s, img);
            SageR3dQualityProfile no_mb = cine;
            no_mb.motion_blur = 0u;
            CHECK(sage_r3d_set_quality_profile(s.r3d, &no_mb) == SAGE_OK);
            for (int i = 0; i < 6; ++i) {
                scene_begin(s, &pc, &post);
                scene_draw(s, xs[2], xs[1], true);
                CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            }
            readback(s, img2);
            double diff = region_mae(img.data(), img2.data(), W, 0, W, H / 3, H);
            std::printf("[m23] GPU motion-blur trail MAE vs no-mb: %.5f\n", diff);
            CHECK(diff > 2e-4);
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.motion_blur_active == 0);
        }

        /* --- Lens post: letterbox bars are pure black, center renders. --- */
        {
            CHECK(sage_r3d_set_quality_profile(s.r3d, &all[3]) == SAGE_OK); /* AUTHORING: no temporal */
            SagePostConfig3D lb = post;
            lb.letterbox_aspect = 2.0f;
            scene_begin(s, &cam, &lb);
            scene_draw(s, 90.0f, 90.0f, false);
            CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            readback(s, img);
            /* vis = (W / 2.0) / H = 0.882; the outer ~16 rows are bars. */
            float top_max = 0.0f;
            for (int x = 0; x < W; ++x) top_max = std::max(top_max, img[((size_t)2 * W + (size_t)x) * 4u]);
            CHECK(top_max < 1e-4f);
            float mid_luma = 0.0f;
            int mid = H / 2;
            for (int x = W / 3; x < 2 * W / 3; ++x) {
                const float* p = img.data() + ((size_t)mid * W + (size_t)x) * 4u;
                mid_luma += p[0] + p[1] + p[2];
            }
            CHECK(mid_luma > 0.05f);
        }

        /* --- Chromatic aberration splits R/B at the corner but not the center. --- */
        {
            SagePostConfig3D ca = post;
            ca.chromatic_aberration = 4.0f;
            scene_begin(s, &cam, &post);
            scene_draw(s, 90.0f, 90.0f, false);
            CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            readback(s, img);
            scene_begin(s, &cam, &ca);
            scene_draw(s, 90.0f, 90.0f, false);
            CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            readback(s, img2);
            int cx = W / 2, cy = H / 2;
            const float* a0 = img.data() + ((size_t)cy * W + (size_t)cx) * 4u;
            const float* b0 = img2.data() + ((size_t)cy * W + (size_t)cx) * 4u;
            double center_split = std::fabs((double)a0[0] - a0[2]) - std::fabs((double)b0[0] - b0[2]);
            double split_base = 0.0, split_ca = 0.0;
            for (int y = H / 2; y < H; ++y) {
                for (int x = 0; x < W; ++x) {
                    const float* a = img.data() + ((size_t)y * W + (size_t)x) * 4u;
                    const float* b = img2.data() + ((size_t)y * W + (size_t)x) * 4u;
                    split_base += std::fabs((double)a[0] - a[2]);
                    split_ca += std::fabs((double)b[0] - b[2]);
                }
            }
            std::printf("[m23] CA floor |r-b| sum: base %.2f, ca %.2f (center split %.4f)\n",
                        split_base, split_ca, center_split);
            CHECK(std::fabs(center_split) < 0.02);
            CHECK(split_ca > split_base * 1.02 + 1.0);
        }

        /* --- Grain adds deterministic-per-frame variance; off equals the clean image. --- */
        {
            scene_begin(s, &cam, &post);
            scene_draw(s, 90.0f, 90.0f, false);
            CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            readback(s, img);
            SagePostConfig3D grain = post;
            grain.film_grain = 0.8f;
            scene_begin(s, &cam, &grain);
            scene_draw(s, 90.0f, 90.0f, false);
            CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
            readback(s, img2);
            CHECK(region_mae(img.data(), img2.data(), W, 0, W, 0, H) > 1e-4);
        }

        /* --- THE EXIT CHECK: real-time CINEMATIC vs 64-subframe accumulation. --- */
        {
            const int kFrames = 4;
            const int kSubframes = 64;
            SageR3dQualityProfile real = all[2]; /* CINEMATIC, test-sized shadows */
            SageR3dQualityProfile ref = no_temporal(real);
            ref.depth_of_field = real.depth_of_field; /* keep per-subframe DoF */
            SagePostConfig3D shotpost = post;
            shotpost.vignette = 0.0f;

            /* Shot: static camera rack-focusing from the near sphere to the far
             * poles while the vehicle crosses at constant speed. */
            auto shot_time = [&](int f) { return 0.25f * (float)f; };
            auto vehicle_x_at = [&](float t) { return -1.6f + 1.9f * t; };
            auto focus_at = [&](float t) { return 1.5f + 1.5f * t; };
            auto camera_at = [&](SageCamera3D* c) {
                *c = sage_r3d_camera_default();
                c->position[0] = 0.6f; c->position[1] = 1.7f; c->position[2] = 4.4f;
                c->target[0] = 0.0f; c->target[1] = 0.4f; c->target[2] = 0.0f;
                c->fov_y_degrees = 50.0f;
                c->focal_length_mm = 50.0f;
                c->sensor_height_mm = 24.0f;
                c->f_stop = 2.8f;
                c->shutter_angle_deg = 180.0f;
            };

            std::vector<std::vector<float>> real_imgs((size_t)kFrames), ref_imgs((size_t)kFrames);
            double dt = 0.25f; /* one output frame period */

            /* Real time: warm the temporal history on the first frame, then step. */
            CHECK(sage_r3d_set_quality_profile(s.r3d, &real) == SAGE_OK);
            for (int f = 0; f < kFrames; ++f) {
                for (int w = 0; w < (f == 0 ? 10 : 1); ++w) {
                    SageCamera3D c;
                    camera_at(&c);
                    c.focus_distance_m = focus_at(shot_time(f));
                    scene_begin(s, &c, &shotpost);
                    scene_draw(s, vehicle_x_at(shot_time(f)),
                               vehicle_x_at(shot_time(f) - dt), true);
                    CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
                }
                readback(s, real_imgs[(size_t)f]);
            }

            /* Reference: 64 subframes across the shutter interval, DoF on,
             * no temporal accumulation and no analytical motion blur. */
            CHECK(sage_r3d_set_quality_profile(s.r3d, &ref) == SAGE_OK);
            for (int f = 0; f < kFrames; ++f) {
                std::vector<float> acc((size_t)W * H * 4u, 0.0f);
                for (int sf = 0; sf < kSubframes; ++sf) {
                    float u = ((float)sf + 0.5f) / (float)kSubframes - 0.5f;
                    float ts = shot_time(f) + u * 0.5f * dt; /* 180 deg shutter */
                    SageCamera3D c;
                    camera_at(&c);
                    c.focus_distance_m = focus_at(ts);
                    scene_begin(s, &c, &shotpost);
                    scene_draw(s, vehicle_x_at(ts), vehicle_x_at(ts - 0.01f), false);
                    CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
                    readback(s, img);
                    for (size_t k = 0; k < acc.size(); ++k) acc[k] += img[k] / (float)kSubframes;
                }
                ref_imgs[(size_t)f] = acc;
            }

            double worst = 99.0, sum = 0.0;
            for (int f = 0; f < kFrames; ++f) {
                double p = psnr_rgb(real_imgs[(size_t)f], ref_imgs[(size_t)f]);
                std::printf("[m23] shot frame %d: real-time vs 64-subframe reference %.2f dB\n", f, p);
                worst = std::min(worst, p);
                sum += p;
            }
            std::printf("[m23] shot PSNR mean %.2f dB, worst %.2f dB\n", sum / kFrames, worst);
            CHECK(worst >= 28.0);
        }

        sage_r3d_destroy(s.r3d);
    }
    sage_gpu_device_destroy(gpu);
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: sage_m23_test <source_dir> <build_dir> <pack_name>\n");
        return 2;
    }
    test_camera_model();
    test_dof_reference();
    test_motion_blur_reference();
    test_seq_physical_camera();
    test_profile();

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
            CHECK(!"demo.sagepack is missing M23 shaders");
        }
    } else {
        CHECK(!"failed to mount demo.sagepack");
    }
    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);

    if (g_failures) {
        std::fprintf(stderr, "sage_m23_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m23_test: OK\n");
    return 0;
}
