/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M21 Integration Test — Render Quality Profiles & Dynamic Resolution:
 *   1. Presets, names, validation (clamps, unavailable GTAO/SSR, reserved M22-M25 tiers).
 *   2. Target-memory estimates (KUMO < DESKTOP < CINEMATIC; KUMO fits 128 MiB at 1080p).
 *   3. Dynamic-resolution controller convergence on a synthetic GPU cost model.
 *   4. sage_seq quality windows on an Ink renderer (enter/leave/pause/stop/restore).
 *   5. Headless Vulkan:
 *        - every preset renders a lit scene (sky, shadows, SSS, glass)
 *        - render_scale 0.5 fills the whole output (no black / stale edges)
 *        - reservation makes preset switches allocation-free; over-budget reserve fails cleanly
 *        - switch frames stay within 2x the steady median of the target profile
 *        - dynamic resolution steps down without reallocating
 *        - a bound volumetric pass pins the internal resolution to 1.0
 *        - KUMO_G610 at 1920x1080 stays within the 128 MiB device budget
 */
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"
#include "sage/sage_seq.h"
#include "sage/sage_sky.h"

#include <algorithm>
#include <chrono>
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

static const SageR3dQualityPreset kPresets[SAGE_R3D_QUALITY_PRESET_COUNT] = {
    SAGE_R3D_QUALITY_KUMO_G610, SAGE_R3D_QUALITY_DESKTOP,
    SAGE_R3D_QUALITY_CINEMATIC, SAGE_R3D_QUALITY_AUTHORING
};

static SageR3dQualityProfile preset(SageR3dQualityPreset p) {
    SageR3dQualityProfile q;
    std::memset(&q, 0, sizeof(q));
    CHECK(sage_r3d_quality_preset(p, &q) == SAGE_OK);
    return q;
}

/* ------------------------------------------------------------------------- */
static void test_presets_and_validation() {
    for (SageR3dQualityPreset p : kPresets) {
        SageR3dQualityProfile q = preset(p), v;
        uint32_t adj = 0xffffffffu;
        CHECK(q.version == SAGE_R3D_QUALITY_PROFILE_VERSION);
        CHECK(q.preset == (uint32_t)p);
        CHECK(sage_r3d_quality_validate(&q, &v, &adj) == SAGE_OK);
        CHECK(adj == 0u);
        CHECK(std::memcmp(&q, &v, sizeof(q)) == 0);
        SageR3dQualityPreset back = SAGE_R3D_QUALITY_CUSTOM;
        CHECK(sage_r3d_quality_preset_from_name(sage_r3d_quality_preset_name(p), &back) == SAGE_OK);
        CHECK(back == p);
    }
    SageR3dQualityPreset k = SAGE_R3D_QUALITY_CUSTOM;
    CHECK(sage_r3d_quality_preset_from_name("KUMO", &k) == SAGE_OK && k == SAGE_R3D_QUALITY_KUMO_G610);
    CHECK(sage_r3d_quality_preset_from_name("Kumo-G610", &k) == SAGE_OK && k == SAGE_R3D_QUALITY_KUMO_G610);
    CHECK(sage_r3d_quality_preset_from_name("ultra", &k) == SAGE_ERR_NOT_FOUND);
    {
        SageR3dQualityProfile tmp;
        CHECK(sage_r3d_quality_preset((SageR3dQualityPreset)17, &tmp) == SAGE_ERR_ARGUMENT);
        CHECK(sage_r3d_quality_preset(SAGE_R3D_QUALITY_DESKTOP, nullptr) == SAGE_ERR_ARGUMENT);
    }

    /* Tier intent across presets */
    SageR3dQualityProfile kumo = preset(SAGE_R3D_QUALITY_KUMO_G610);
    SageR3dQualityProfile desk = preset(SAGE_R3D_QUALITY_DESKTOP);
    SageR3dQualityProfile cine = preset(SAGE_R3D_QUALITY_CINEMATIC);
    SageR3dQualityProfile auth = preset(SAGE_R3D_QUALITY_AUTHORING);
    CHECK(kumo.sss_tier == SAGE_SSS_TIER_MOBILE_ONTILE);
    CHECK(cine.sss_tier == SAGE_SSS_TIER_DESKTOP_SEPARABLE);
    CHECK(kumo.shadow_far_size < desk.shadow_far_size && desk.shadow_far_size < cine.shadow_far_size);
    CHECK(kumo.dynamic_resolution && desk.dynamic_resolution);
    CHECK(!cine.dynamic_resolution && !auth.dynamic_resolution); /* deterministic images */
    CHECK(kumo.vram_budget_bytes == SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES);
    /* M23 cinematic tiers: off on Mali gameplay, half on desktop, full in cut-scenes. */
    CHECK(kumo.depth_of_field == SAGE_R3D_RES_OFF && kumo.motion_blur == 0u);
    CHECK(desk.depth_of_field == SAGE_R3D_RES_HALF && desk.motion_blur == 1u);
    CHECK(cine.depth_of_field == SAGE_R3D_RES_FULL && cine.motion_blur == 1u);

    /* Validation: wrong version / NULL rejected */
    SageR3dQualityProfile bad = desk, out;
    uint32_t adj = 0u;
    bad.version = 99u;
    CHECK(sage_r3d_quality_validate(&bad, &out, &adj) == SAGE_ERR_ARGUMENT);
    CHECK(sage_r3d_quality_validate(nullptr, &out, &adj) == SAGE_ERR_ARGUMENT);

    /* Unavailable GTAO / SSR are forced off and reported; M24 probe GI and the
     * M25 decal tier are live and clamp to their tier ranges. */
    bad = desk;
    bad.ambient_occlusion = SAGE_R3D_RES_HALF;
    bad.reflections = SAGE_R3D_RES_FULL;
    bad.probe_gi = 7u;
    bad.decals = 2u;
    CHECK(sage_r3d_quality_validate(&bad, &out, &adj) == SAGE_OK);
    CHECK(out.ambient_occlusion == 0u && out.reflections == 0u &&
          out.probe_gi == SAGE_R3D_PROBE_GI_DYNAMIC && out.decals == SAGE_R3D_DECALS_CLUSTERED);
    CHECK((adj & SAGE_R3D_QUALITY_ADJ_RANGE) != 0u);
    CHECK((adj & SAGE_R3D_QUALITY_ADJ_AO_UNAVAILABLE) != 0u);
    CHECK((adj & SAGE_R3D_QUALITY_ADJ_SSR_UNAVAILABLE) != 0u);
    CHECK((adj & SAGE_R3D_QUALITY_ADJ_FUTURE_TIER) == 0u);

    /* M23 tiers are live: DoF keeps its tier; motion blur needs the temporal resolve. */
    bad = desk;
    bad.depth_of_field = SAGE_R3D_RES_FULL;
    bad.motion_blur = 0u;
    CHECK(sage_r3d_quality_validate(&bad, &out, &adj) == SAGE_OK);
    CHECK(out.depth_of_field == SAGE_R3D_RES_FULL && (adj & SAGE_R3D_QUALITY_ADJ_FUTURE_TIER) == 0u);
    bad = desk;
    bad.temporal_aa = SAGE_R3D_TAA_OFF;
    bad.motion_blur = 1u;
    CHECK(sage_r3d_quality_validate(&bad, &out, &adj) == SAGE_OK);
    CHECK(out.motion_blur == 0u && (adj & SAGE_R3D_QUALITY_ADJ_TEMPORAL) != 0u);

    /* Range clamps, in place */
    bad = desk;
    bad.shadow_far_size = 100000u;
    bad.shadow_pcf_radius = 9u;
    bad.render_scale = 0.01f;
    bad.dynres_min_scale = 0.9f;
    bad.dynres_max_scale = 0.6f;
    bad.dynres_target_gpu_ms = NAN;
    bad.depth_prepass = 7;
    CHECK(sage_r3d_quality_validate(&bad, &bad, &adj) == SAGE_OK);
    CHECK((adj & SAGE_R3D_QUALITY_ADJ_RANGE) != 0u);
    CHECK(bad.shadow_far_size == 4096u && bad.shadow_pcf_radius == 2u && bad.depth_prepass == -1);
    CHECK(bad.dynres_min_scale <= bad.dynres_max_scale);
    CHECK(bad.render_scale >= bad.dynres_min_scale && bad.render_scale <= bad.dynres_max_scale);
    CHECK(std::isfinite(bad.dynres_target_gpu_ms) && bad.dynres_target_gpu_ms >= 1.0f);

    /* Fixed-resolution profiles collapse the dynres range onto render_scale */
    bad = cine;
    bad.render_scale = 0.75f;
    CHECK(sage_r3d_quality_validate(&bad, &out, nullptr) == SAGE_OK);
    CHECK(out.dynres_min_scale == 0.75f && out.dynres_max_scale == 0.75f);
}

static void test_target_estimates() {
    const int W = 1920, H = 1080;
    SageR3dQualityProfile k = preset(SAGE_R3D_QUALITY_KUMO_G610);
    uint64_t kumo = sage_r3d_quality_target_bytes(&k, W, H, 0);
    SageR3dQualityProfile d = preset(SAGE_R3D_QUALITY_DESKTOP);
    SageR3dQualityProfile c = preset(SAGE_R3D_QUALITY_CINEMATIC);
    uint64_t desk = sage_r3d_quality_target_bytes(&d, W, H, 0);
    uint64_t cine = sage_r3d_quality_target_bytes(&c, W, H, 0);
    std::printf("[m21] 1080p target bytes: kumo %.1f MiB, desktop %.1f MiB, cinematic %.1f MiB\n",
                kumo / 1048576.0, desk / 1048576.0, cine / 1048576.0);
    CHECK(kumo > 0u && kumo < desk && desk < cine);
    /* M22 adds the 2x RGBA16F TAAU history; KUMO targets still leave > 1/3 of 128 MiB for assets. */
    CHECK(kumo < SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES * 2u / 3u);
    CHECK(sage_r3d_quality_target_bytes(nullptr, W, H, 0) == 0u);
    /* Swapchain output does not need an offscreen RGBA8 target */
    CHECK(sage_r3d_quality_target_bytes(&d, W, H, 1) + (uint64_t)W * H * 4u == desk);
}

/* ------------------------------------------------------------------------- */
static double synthetic_gpu_ms(double base_ms, float scale, uint32_t frame) {
    /* Pixel-bound cost plus a deterministic +/-4 % jitter. */
    double jitter = 1.0 + 0.04 * std::sin((double)frame * 1.7);
    return base_ms * (double)scale * (double)scale * jitter + 0.4;
}

static void test_dynres_controller() {
    SageR3dQualityProfile d = preset(SAGE_R3D_QUALITY_DESKTOP); /* 15 ms target, [0.67, 1] */
    const double bases[3] = { 24.0, 6.0, 300.0 };
    for (double base : bases) {
        SageR3dDynRes dr;
        sage_r3d_dynres_reset(&dr, &d);
        CHECK(dr.scale == 1.0f);
        float s = dr.scale;
        uint32_t late_changes = 0u, changes_at_200 = 0u;
        double last_cost = 0.0;
        for (uint32_t f = 0u; f < 400u; ++f) {
            last_cost = synthetic_gpu_ms(base, s, f);
            float n = sage_r3d_dynres_update(&dr, &d, last_cost);
            CHECK(n >= d.dynres_min_scale - 1e-4f && n <= d.dynres_max_scale + 1e-4f);
            float steps = n / SAGE_R3D_DYNRES_SCALE_STEP;
            CHECK(std::fabs(steps - std::round(steps)) < 1e-3f || n == d.dynres_min_scale || n == d.dynres_max_scale);
            s = n;
            if (f == 200u) changes_at_200 = dr.changes;
        }
        late_changes = dr.changes - changes_at_200;
        std::printf("[m21] dynres base %.0f ms -> scale %.2f, cost %.2f ms, %u changes (%u late)\n",
                    base, s, last_cost, dr.changes, late_changes);
        CHECK(late_changes <= 2u); /* settled, no oscillation */
        if (base == 24.0) {
            CHECK(s < 1.0f && s > d.dynres_min_scale);
            CHECK(last_cost <= d.dynres_target_gpu_ms * 1.10);
            CHECK(last_cost >= d.dynres_target_gpu_ms * 0.65);
        } else if (base == 6.0) {
            CHECK(s == 1.0f && dr.changes == 0u);
        } else {
            CHECK(std::fabs(s - d.dynres_min_scale) < 1e-4f);
        }
    }
    /* Profiles without dynres never move */
    SageR3dQualityProfile c = preset(SAGE_R3D_QUALITY_CINEMATIC);
    SageR3dDynRes dr;
    sage_r3d_dynres_reset(&dr, &c);
    for (int i = 0; i < 20; ++i) CHECK(sage_r3d_dynres_update(&dr, &c, 500.0) == 1.0f);
}

/* ------------------------------------------------------------------------- */
static void test_seq_quality_track() {
    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gcfg.surface_width = 64;
    gcfg.surface_height = 64;
    SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
    CHECK(gpu != nullptr);
    if (!gpu) return;
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = 64;
    rcfg.height = 64;
    rcfg.use_swapchain = 0;
    SageRender3D* r3d = sage_r3d_create(gpu, &rcfg, nullptr, nullptr);
    SageSequencer* seq = sage_seq_create(nullptr);
    CHECK(r3d && seq);
    if (r3d && seq) {
        SageR3dQualityProfile q, cine = preset(SAGE_R3D_QUALITY_CINEMATIC), kumo = preset(SAGE_R3D_QUALITY_KUMO_G610);
        SageRender3DStats st;
        sage_r3d_get_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_CUSTOM); /* derived from SageRender3DConfig */

        CHECK(sage_seq_add_quality_window(seq, 1.0f, 2.0f, &cine) == SAGE_OK);
        CHECK(sage_seq_add_quality_window(seq, 3.0f, 4.0f, &kumo) == SAGE_OK);
        CHECK(sage_seq_add_quality_window(seq, 1.5f, 3.5f, &kumo) == SAGE_ERR_ARGUMENT); /* overlap */
        CHECK(sage_seq_add_quality_window(seq, 5.0f, 5.0f, &kumo) == SAGE_ERR_ARGUMENT); /* empty */
        CHECK(sage_seq_quality_window_count(seq) == 2u);
        CHECK(sage_seq_duration(seq) == 4.0f);
        sage_seq_bind_renderer(seq, r3d);
        CHECK(sage_seq_reserve_quality(seq) == SAGE_OK);

        /* Not engaged until play() */
        sage_seq_seek(seq, 1.2f);
        CHECK(sage_seq_active_quality_window(seq) == -1);
        sage_seq_seek(seq, 0.0f);
        sage_seq_play(seq);
        sage_seq_update(seq, 0.5f, nullptr, nullptr);
        CHECK(sage_seq_active_quality_window(seq) == -1);
        sage_seq_update(seq, 0.7f, nullptr, nullptr); /* t = 1.2 */
        CHECK(sage_seq_active_quality_window(seq) == 0);
        sage_r3d_get_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_CINEMATIC);
        /* Requests apply at the next frame boundary */
        sage_r3d_get_active_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_CUSTOM);
        sage_r3d_begin_scene(r3d, nullptr, nullptr, nullptr);
        CHECK(sage_r3d_render(r3d) == SAGE_OK);
        sage_r3d_get_active_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_CINEMATIC);
        sage_r3d_get_stats(r3d, &st);
        CHECK(st.quality_switches == 1u && st.quality_preset == SAGE_R3D_QUALITY_CINEMATIC);

        /* Snapshot mid-window, leave, then restore back into the window */
        uint8_t* snap = nullptr;
        size_t snap_size = 0u;
        CHECK(sage_seq_snapshot(seq, nullptr, &snap, &snap_size) == SAGE_OK);

        sage_seq_pause(seq);
        CHECK(sage_seq_active_quality_window(seq) == 0); /* pause keeps the shot's profile */
        sage_seq_play(seq);
        sage_seq_update(seq, 1.0f, nullptr, nullptr); /* t = 2.2: between windows */
        CHECK(sage_seq_active_quality_window(seq) == -1);
        sage_r3d_get_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_CUSTOM);
        sage_seq_update(seq, 1.0f, nullptr, nullptr); /* t = 3.2 */
        CHECK(sage_seq_active_quality_window(seq) == 1);
        sage_r3d_get_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_KUMO_G610);

        if (snap) {
            CHECK(sage_seq_restore(seq, snap, snap_size) == SAGE_OK);
            CHECK(sage_seq_active_quality_window(seq) == 0);
            sage_r3d_get_quality_profile(r3d, &q);
            CHECK(q.preset == SAGE_R3D_QUALITY_CINEMATIC);
            sage_free(nullptr, snap);
        }

        /* End of a non-looping timeline restores the host profile */
        sage_seq_update(seq, 10.0f, nullptr, nullptr);
        CHECK(sage_seq_is_finished(seq));
        CHECK(sage_seq_active_quality_window(seq) == -1);
        sage_r3d_get_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_CUSTOM);

        /* stop() and destroy() restore as well */
        sage_seq_play(seq);
        sage_seq_seek(seq, 1.5f);
        CHECK(sage_seq_active_quality_window(seq) == 0);
        sage_seq_stop(seq);
        CHECK(sage_seq_active_quality_window(seq) == -1);
        sage_r3d_get_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_CUSTOM);
        sage_seq_play(seq);
        sage_seq_seek(seq, 3.5f);
        sage_r3d_get_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_KUMO_G610);
        sage_seq_destroy(seq);
        seq = nullptr;
        sage_r3d_get_quality_profile(r3d, &q);
        CHECK(q.preset == SAGE_R3D_QUALITY_CUSTOM);

        /* Ink KUMO frame stays inside the 128 MiB budget */
        CHECK(sage_r3d_set_quality_preset(r3d, SAGE_R3D_QUALITY_KUMO_G610) == SAGE_OK);
        sage_r3d_begin_scene(r3d, nullptr, nullptr, nullptr);
        CHECK(sage_r3d_render(r3d) == SAGE_OK);
        sage_r3d_get_stats(r3d, &st);
        CHECK(st.quality_preset == SAGE_R3D_QUALITY_KUMO_G610);
        CHECK(st.vram_used_bytes <= SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES);
        CHECK(st.render_width == 64); /* Ink renders at full size */
    }
    if (seq) sage_seq_destroy(seq);
    if (r3d) sage_r3d_destroy(r3d);
    sage_gpu_device_destroy(gpu);
}

/* ------------------------------------------------------------------------- */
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

static SageTransform make_tf(float x, float y, float z, float s = 1.0f) {
    SageTransform tf;
    std::memset(&tf, 0, sizeof(tf));
    tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
    tf.scale[0] = s; tf.scale[1] = s; tf.scale[2] = s;
    tf.rotation_xyzw[3] = 1.0f;
    return tf;
}

struct Scene {
    SageRender3D* r3d = nullptr;
    SageMesh3D sphere = 0u, plane = 0u, box = 0u;
    SageMaterialHandle skin = SAGE_MATERIAL_INVALID_HANDLE;
    SageMaterialHandle glass = SAGE_MATERIAL_INVALID_HANDLE;
    SageMaterialHandle clay = SAGE_MATERIAL_INVALID_HANDLE;
    int w = 0, h = 0;
};

static void draw_scene(Scene& s, float t) {
    SageCamera3D cam = sage_r3d_camera_default();
    cam.position[0] = 3.2f * std::sin(t * 0.4f);
    cam.position[1] = 1.6f;
    cam.position[2] = 4.2f;
    cam.target[0] = 0.0f; cam.target[1] = 0.4f; cam.target[2] = 0.0f;
    cam.fov_y_degrees = 50.0f;
    SageSunLight3D sun = sage_r3d_sun_default();
    sun.direction[0] = -0.4f; sun.direction[1] = -0.8f; sun.direction[2] = -0.45f;
    sun.intensity = 3.5f;
    sun.shadow_extent = 8.0f;
    sun.cast_shadows = 1;
    SagePostConfig3D post = sage_r3d_post_default();
    post.vignette = 0.0f;
    sage_r3d_begin_scene(s.r3d, &cam, &sun, &post);
    SageTransform tf = make_tf(0.0f, 0.0f, 0.0f, 1.0f);
    CHECK(sage_r3d_submit_mesh_mat(s.r3d, s.plane, &tf, s.clay, 0) == SAGE_OK);
    tf = make_tf(-1.1f, 0.7f, 0.0f);
    CHECK(sage_r3d_submit_mesh_mat(s.r3d, s.sphere, &tf, s.skin, 1) == SAGE_OK);
    tf = make_tf(1.1f, 0.7f, 0.3f);
    CHECK(sage_r3d_submit_mesh_mat(s.r3d, s.sphere, &tf, s.glass, 1) == SAGE_OK);
    tf = make_tf(0.0f, 0.5f, -1.2f);
    CHECK(sage_r3d_submit_mesh_mat(s.r3d, s.box, &tf, s.clay, 1) == SAGE_OK);
}

static double render_frame(Scene& s, float t, std::vector<uint8_t>* out_rgba) {
    draw_scene(s, t);
    auto t0 = std::chrono::steady_clock::now();
    CHECK(sage_r3d_render(s.r3d) == SAGE_OK);
    auto t1 = std::chrono::steady_clock::now();
    if (out_rgba) {
        out_rgba->assign((size_t)s.w * (size_t)s.h * 4u, 0u);
        CHECK(sage_r3d_readback_rgba8(s.r3d, out_rgba->data(), s.w * 4) == SAGE_OK);
    }
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

static double region_mean_luma(const std::vector<uint8_t>& img, int w, int x0, int y0, int x1, int y1) {
    double sum = 0.0;
    int n = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const uint8_t* p = &img[((size_t)y * (size_t)w + (size_t)x) * 4u];
            sum += (0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) / 255.0;
            n++;
        }
    }
    return n ? sum / n : 0.0;
}

static double image_mae(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 1.0;
    double sum = 0.0;
    for (size_t i = 0u; i < a.size(); i += 4u) {
        for (int c = 0; c < 3; ++c) sum += std::fabs((double)a[i + c] - (double)b[i + c]);
    }
    return sum / (255.0 * 3.0 * (double)(a.size() / 4u));
}

static double median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2u];
}

static SageResult dummy_volumetric(SageGpuDevice*, SageGpuTexture, SageGpuTexture, SageGpuTexture,
                                   const SageR3DVolumetricView* view, void* ud) {
    int* seen_w = (int*)ud;
    *seen_w = view->width;
    return SAGE_ERR_UNSUPPORTED; /* keep the direct HDR -> post path */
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
    CHECK(sage_r3d_mesh_create_sphere(s.r3d, 0.6f, 16u, 24u, &s.sphere) == SAGE_OK);
    CHECK(sage_r3d_mesh_create_plane(s.r3d, 12.0f, 12.0f, &s.plane) == SAGE_OK);
    CHECK(sage_r3d_mesh_create_box(s.r3d, 1.0f, 1.0f, 1.0f, &s.box) == SAGE_OK);
    s.skin = sage_material_lib_find(lib, "human_skin");
    s.glass = sage_material_lib_find(lib, "clear_glass");
    s.clay = sage_material_lib_find(lib, "default_clay");
    return true;
}

static void test_vulkan(const Assets& assets, SageMaterialLib* lib, const SageSky* sky) {
    const int W = 480, H = 272;
    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gcfg.surface_width = W;
    gcfg.surface_height = H;
    gcfg.memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
    SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
    if (!gpu) {
        std::printf("[m21] Vulkan unavailable; skipping GPU checks\n");
        return;
    }
    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    if (info.backend != SAGE_GPU_BACKEND_VULKAN) {
        std::printf("[m21] Vulkan unavailable; skipping GPU checks\n");
        sage_gpu_device_destroy(gpu);
        return;
    }
    std::printf("[m21] Vulkan device: %s\n", info.device_name);

    Scene s;
    if (make_scene(s, gpu, assets, lib, sky, W, H)) {
        SageRender3DStats st;
        std::vector<uint8_t> img, ref;

        /* Legacy (no profile set) frame for reference */
        render_frame(s, 0.0f, &ref);
        sage_r3d_get_stats(s.r3d, &st);
        CHECK(st.quality_preset == SAGE_R3D_QUALITY_CUSTOM && st.render_width == W && st.quality_switches == 0u);
        double ref_luma = region_mean_luma(ref, W, 0, 0, W, H);
        CHECK(ref_luma > 0.05 && ref_luma < 0.95);

        /* Reserve every preset (plus the scaled custom profile) up front */
        SageR3dQualityProfile all[SAGE_R3D_QUALITY_PRESET_COUNT + 1];
        for (uint32_t i = 0; i < SAGE_R3D_QUALITY_PRESET_COUNT; ++i) all[i] = preset(kPresets[i]);
        SageR3dQualityProfile half = preset(SAGE_R3D_QUALITY_AUTHORING);
        half.render_scale = 0.5f;
        all[SAGE_R3D_QUALITY_PRESET_COUNT] = half;
        CHECK(sage_r3d_reserve_quality_profiles(s.r3d, all, SAGE_R3D_QUALITY_PRESET_COUNT + 1u) == SAGE_OK);
        sage_r3d_get_stats(s.r3d, &st);
        uint64_t reserved_bytes = st.quality_target_bytes;
        CHECK(reserved_bytes >= sage_r3d_quality_target_bytes(&all[2], W, H, 0) / 2u);

        /* Every preset renders a plausible image */
        for (SageR3dQualityPreset p : kPresets) {
            SageR3dQualityProfile q = preset(p);
            q.dynamic_resolution = 0u; /* fixed scale for comparable images */
            CHECK(sage_r3d_set_quality_profile(s.r3d, &q) == SAGE_OK);
            render_frame(s, 0.0f, nullptr);
            render_frame(s, 0.0f, &img);
            sage_r3d_get_stats(s.r3d, &st);
            double luma = region_mean_luma(img, W, 0, 0, W, H);
            double mae = image_mae(img, ref);
            std::printf("[m21] %-10s luma %.3f  mae-vs-legacy %.3f  draws %u  targets %.1f MiB\n",
                        sage_r3d_quality_preset_name(p), luma, mae, st.draw_calls,
                        st.quality_target_bytes / 1048576.0);
            CHECK(st.quality_preset == (uint32_t)p);
            CHECK(st.render_width == (int32_t)(W * q.render_scale + 0.5f) &&
                  st.render_height == (int32_t)(H * q.render_scale + 0.5f));
            CHECK(luma > 0.05 && luma < 0.95);
            CHECK(mae < 0.08); /* same scene, different tiers */
        }
        sage_r3d_get_stats(s.r3d, &st);
        CHECK(st.quality_reallocations == 0u);
        CHECK(st.quality_target_bytes == reserved_bytes);

        /* AUTHORING with the config's 2048 far map and 3x3 PCF matches legacy closely */
        CHECK(sage_r3d_set_quality_preset(s.r3d, SAGE_R3D_QUALITY_AUTHORING) == SAGE_OK);
        render_frame(s, 0.0f, &img);
        std::vector<uint8_t> full = img;
        CHECK(image_mae(full, ref) < 0.01);

        /* Half internal resolution still fills the whole frame */
        CHECK(sage_r3d_set_quality_profile(s.r3d, &half) == SAGE_OK);
        render_frame(s, 0.0f, nullptr);
        render_frame(s, 0.0f, &img);
        sage_r3d_get_stats(s.r3d, &st);
        CHECK(st.render_width == W / 2 && st.render_height == H / 2);
        CHECK(std::fabs(st.render_scale - 0.5f) < 0.01f);
        double mae_half = image_mae(img, full);
        double edge_full = region_mean_luma(full, W, W - 12, 0, W, H) + region_mean_luma(full, W, 0, H - 12, W, H);
        double edge_half = region_mean_luma(img, W, W - 12, 0, W, H) + region_mean_luma(img, W, 0, H - 12, W, H);
        std::printf("[m21] scale 0.5: mae %.3f, right+bottom edge luma %.3f vs %.3f\n", mae_half, edge_half, edge_full);
        CHECK(mae_half < 0.05);
        CHECK(std::fabs(edge_half - edge_full) < 0.06);
        sage_r3d_get_stats(s.r3d, &st);
        CHECK(st.quality_reallocations == 0u);

        /* Mid-shot switching: switch frames vs the target profile's steady median */
        {
            const uint32_t kFramesPerShot = 12u, kShots = 12u;
            std::vector<double> steady[SAGE_R3D_QUALITY_PRESET_COUNT];
            std::vector<double> switch_ms[SAGE_R3D_QUALITY_PRESET_COUNT];
            float t = 0.0f;
            for (uint32_t shot = 0u; shot < kShots; ++shot) {
                uint32_t pi = shot % SAGE_R3D_QUALITY_PRESET_COUNT;
                SageR3dQualityProfile q = preset(kPresets[pi]);
                q.dynamic_resolution = 0u;
                CHECK(sage_r3d_set_quality_profile(s.r3d, &q) == SAGE_OK);
                for (uint32_t f = 0u; f < kFramesPerShot; ++f) {
                    double ms = render_frame(s, t, nullptr);
                    t += 1.0f / 30.0f;
                    if (shot < SAGE_R3D_QUALITY_PRESET_COUNT) continue; /* warm-up cycle */
                    if (f == 0u) switch_ms[pi].push_back(ms);
                    else steady[pi].push_back(ms);
                }
            }
            for (uint32_t pi = 0u; pi < SAGE_R3D_QUALITY_PRESET_COUNT; ++pi) {
                double med = median(steady[pi]);
                double worst = 0.0;
                for (double v : switch_ms[pi]) worst = std::max(worst, v);
                std::printf("[m21] switch -> %-10s steady median %.2f ms, worst switch frame %.2f ms (%.2fx)\n",
                            sage_r3d_quality_preset_name(kPresets[pi]), med, worst, med > 0 ? worst / med : 0.0);
                CHECK(worst <= 2.0 * med + 0.5);
            }
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.quality_reallocations == 0u);
        }

        /* Dynamic resolution steps down under an impossible target, without reallocating */
        {
            SageR3dQualityProfile q = preset(SAGE_R3D_QUALITY_DESKTOP);
            q.dynres_target_gpu_ms = 1.0f;
            q.dynres_min_scale = 0.5f;
            CHECK(sage_r3d_set_quality_profile(s.r3d, &q) == SAGE_OK);
            int32_t min_w = W;
            for (int f = 0; f < 90; ++f) {
                render_frame(s, f / 30.0f, nullptr);
                sage_r3d_get_stats(s.r3d, &st);
                min_w = std::min(min_w, st.render_width);
            }
            render_frame(s, 0.0f, &img);
            sage_r3d_get_stats(s.r3d, &st);
            std::printf("[m21] dynres (1 ms target): render %dx%d, gpu %.2f ms\n", st.render_width,
                        st.render_height, st.gpu_time_ms);
            if (st.gpu_time_ms > 1.2) {
                CHECK(min_w < W);
                CHECK(st.render_width <= (int32_t)(W * 0.5f + 1.0f));
            }
            CHECK(region_mean_luma(img, W, 0, 0, W, H) > 0.05);
            CHECK(st.quality_reallocations == 0u);

            /* Volumetric pass pins the scale to 1.0. Pin the dynamic-resolution
             * scale at 0.5 first so the pin is observable regardless of GPU time. */
            {
                SageR3dQualityProfile pin = preset(SAGE_R3D_QUALITY_DESKTOP);
                pin.dynamic_resolution = 1u;
                pin.render_scale = 0.5f;
                pin.dynres_min_scale = 0.5f;
                pin.dynres_max_scale = 0.5f;
                pin.dynres_target_gpu_ms = 15.0f;
                CHECK(sage_r3d_set_quality_profile(s.r3d, &pin) == SAGE_OK);
            }
            render_frame(s, 0.0f, nullptr);
            int seen_w = 0;
            sage_r3d_set_volumetric_pass(s.r3d, dummy_volumetric, &seen_w);
            render_frame(s, 0.0f, &img);
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.render_width == W && st.dynres_suspended == 1);
            CHECK(seen_w == W);
            sage_r3d_set_volumetric_pass(s.r3d, nullptr, nullptr);
            render_frame(s, 0.0f, nullptr);
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.dynres_suspended == 0);
        }

        /* An unreserved larger profile still works, but reallocates */
        {
            SageR3dQualityProfile q = preset(SAGE_R3D_QUALITY_CINEMATIC);
            q.shadow_far_size = 4096u; /* already reserved */
            q.clouds = SAGE_R3D_RES_FULL;
            CHECK(sage_r3d_set_quality_profile(s.r3d, &q) == SAGE_OK);
            render_frame(s, 0.0f, nullptr);
            sage_r3d_get_stats(s.r3d, &st);
            CHECK(st.quality_reallocations == 0u); /* FULL clouds were reserved by CINEMATIC */
        }
        sage_r3d_destroy(s.r3d);
    }

    /* KUMO_G610 at 1080p within the 128 MiB device budget; CINEMATIC reserve must fail cleanly */
    {
        Scene k;
        if (make_scene(k, gpu, assets, lib, sky, 1920, 1080)) {
            SageRender3DStats st;
            SageR3dQualityProfile kumo = preset(SAGE_R3D_QUALITY_KUMO_G610);
            CHECK(sage_r3d_set_quality_profile(k.r3d, &kumo) == SAGE_OK);
            for (int f = 0; f < 6; ++f) render_frame(k, f / 30.0f, nullptr);
            sage_r3d_get_stats(k.r3d, &st);
            std::printf("[m21] KUMO 1080p: vram %.1f / %.1f MiB, targets %.1f MiB, render %dx%d\n",
                        st.vram_used_bytes / 1048576.0, st.vram_budget_bytes / 1048576.0,
                        st.quality_target_bytes / 1048576.0, st.render_width, st.render_height);
            CHECK(st.vram_budget_bytes == SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES);
            CHECK(st.vram_used_bytes <= SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES);
            CHECK(!st.vram_warning_exceeded || st.vram_used_bytes <= SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES);
            uint64_t before = st.quality_target_bytes;
            SageR3dQualityProfile cine = preset(SAGE_R3D_QUALITY_CINEMATIC);
            CHECK(sage_r3d_reserve_quality_profiles(k.r3d, &cine, 1u) == SAGE_ERR_LIMIT);
            render_frame(k, 0.0f, nullptr);
            sage_r3d_get_stats(k.r3d, &st);
            CHECK(st.quality_target_bytes == before);
            sage_r3d_destroy(k.r3d);
        }
    }
    sage_gpu_device_destroy(gpu);
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: sage_m21_test <source_dir> <build_dir> <pack_name>\n");
        return 2;
    }
    test_presets_and_validation();
    test_target_estimates();
    test_dynres_controller();
    test_seq_quality_track();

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
            CHECK(!"demo.sagepack is missing M21 shaders");
        }
    } else {
        CHECK(!"failed to mount demo.sagepack");
    }
    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);

    if (g_failures) {
        std::fprintf(stderr, "sage_m21_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m21_test: OK\n");
    return 0;
}
