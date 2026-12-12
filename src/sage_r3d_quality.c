/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M21 render quality profiles: presets, validation, target sizing and the
 * dynamic-resolution controller (M22 adds the temporal fields). Pure C99 with no GPU or OS dependencies; the
 * renderer integration lives in sage_render3d.c.
 */
#include "sage/sage_render3d.h"
#include "sage/sage_field.h"

#include <math.h>
#include <string.h>

static void q_set_name(SageR3dQualityProfile* p, const char* name) {
    size_t i = 0u;
    memset(p->name, 0, sizeof(p->name));
    while (name && name[i] != '\0' && i + 1u < sizeof(p->name)) {
        p->name[i] = name[i];
        ++i;
    }
}

static SageR3dQualityProfile q_base(SageR3dQualityPreset preset, const char* name) {
    SageR3dQualityProfile p;
    memset(&p, 0, sizeof(p));
    p.version = SAGE_R3D_QUALITY_PROFILE_VERSION;
    p.preset = (uint32_t)preset;
    q_set_name(&p, name);
    p.shadow_cascades = 2u;
    p.shadow_far_size = 2048u;
    p.shadow_near_size = 1024u;
    p.shadow_pcf_radius = 1u;
    p.ambient_occlusion = SAGE_R3D_RES_OFF;
    p.reflections = SAGE_R3D_RES_OFF;
    p.sss_tier = SAGE_SSS_TIER_AUTO;
    p.transmission = SAGE_R3D_RES_HALF;
    p.clouds = SAGE_R3D_RES_HALF;
    p.bloom = 1u;
    p.depth_prepass = -1;
    p.rt_tier = SAGE_R3D_RT_OFF;
    p.render_scale = 1.0f;
    p.dynamic_resolution = 0u;
    p.dynres_min_scale = 1.0f;
    p.dynres_max_scale = 1.0f;
    p.dynres_target_gpu_ms = 0.0f;
    p.temporal_aa = SAGE_R3D_TAA_OFF;
    p.upscaler = SAGE_R3D_UPSCALE_BILINEAR;
    p.motion_vectors = SAGE_R3D_MOTION_CAMERA;
    p.taa_sharpen = 0.0f;
    return p;
}

SageResult sage_r3d_quality_preset(SageR3dQualityPreset preset, SageR3dQualityProfile* out) {
    SageR3dQualityProfile p;
    if (!out) return SAGE_ERR_ARGUMENT;
    switch (preset) {
    case SAGE_R3D_QUALITY_KUMO_G610:
        /* Mali-G610 gameplay: on-tile SSS, quarter-res clouds/transmission,
         * 30 Hz constrained target with headroom, strict 128 MiB budget. */
        p = q_base(preset, "kumo_g610");
        p.shadow_far_size = 1024u;
        p.shadow_near_size = 512u;
        p.sss_tier = SAGE_SSS_TIER_MOBILE_ONTILE;
        p.transmission = SAGE_R3D_RES_QUARTER;
        p.clouds = SAGE_R3D_RES_QUARTER;
        /* M22: render at 50-77 % and reconstruct the output with TAAU; camera
         * motion from depth only, so no motion target is written. */
        p.temporal_aa = SAGE_R3D_TAA_ON;
        p.upscaler = SAGE_R3D_UPSCALE_TAAU;
        p.motion_vectors = SAGE_R3D_MOTION_CAMERA;
        p.taa_sharpen = 0.25f;
        p.probe_gi = (uint32_t)SAGE_R3D_PROBE_GI_STATIC;
        p.decals = (uint32_t)SAGE_R3D_DECALS_CLUSTERED; /* In-pass: no extra pass on Mali */
        p.render_scale = 0.67f;
        p.dynamic_resolution = 1u;
        p.dynres_min_scale = 0.5f;
        p.dynres_max_scale = 0.77f;
        p.dynres_target_gpu_ms = 30.0f;
        p.vram_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
        break;
    case SAGE_R3D_QUALITY_DESKTOP:
        /* Desktop gameplay: 60 Hz target (16.67 ms) with ~10 % headroom;
         * half-res depth of field and per-object motion blur. */
        p = q_base(preset, "desktop");
        p.temporal_aa = SAGE_R3D_TAA_ON;
        p.upscaler = SAGE_R3D_UPSCALE_TAAU;
        p.motion_vectors = SAGE_R3D_MOTION_PER_OBJECT;
        p.taa_sharpen = 0.2f;
        p.depth_of_field = SAGE_R3D_RES_HALF;
        p.motion_blur = 1u;
        p.probe_gi = (uint32_t)SAGE_R3D_PROBE_GI_DYNAMIC;
        p.decals = (uint32_t)SAGE_R3D_DECALS_CLUSTERED;
        p.dynamic_resolution = 1u;
        p.dynres_min_scale = 0.67f;
        p.dynres_max_scale = 1.0f;
        p.dynres_target_gpu_ms = 15.0f;
        break;
    case SAGE_R3D_QUALITY_CINEMATIC:
        /* Cut-scenes: highest tiers, fixed full resolution, hybrid RT advised. */
        p = q_base(preset, "cinematic");
        p.shadow_far_size = 4096u;
        p.shadow_near_size = 2048u;
        p.shadow_pcf_radius = 2u;
        p.sss_tier = SAGE_SSS_TIER_DESKTOP_SEPARABLE;
        p.transmission = SAGE_R3D_RES_FULL;
        p.clouds = SAGE_R3D_RES_FULL;
        p.rt_tier = SAGE_R3D_RT_HYBRID;
        p.temporal_aa = SAGE_R3D_TAA_ON;
        p.upscaler = SAGE_R3D_UPSCALE_TAAU;
        p.motion_vectors = SAGE_R3D_MOTION_PER_OBJECT;
        p.taa_sharpen = 0.15f;
        p.depth_of_field = SAGE_R3D_RES_FULL;
        p.motion_blur = 1u;
        p.probe_gi = (uint32_t)SAGE_R3D_PROBE_GI_DYNAMIC;
        p.decals = (uint32_t)SAGE_R3D_DECALS_CLUSTERED;
        break;
    case SAGE_R3D_QUALITY_AUTHORING:
        /* SAGE-Lab previews: desktop tiers, fixed resolution and no temporal
         * history, so every frame is a repeatable single-frame image. */
        p = q_base(preset, "authoring");
        p.vram_budget_bytes = 2048ull * 1024ull * 1024ull;
        p.probe_gi = (uint32_t)SAGE_R3D_PROBE_GI_STATIC;
        p.decals = (uint32_t)SAGE_R3D_DECALS_CLUSTERED;
        break;
    default:
        return SAGE_ERR_ARGUMENT;
    }
    *out = p;
    return SAGE_OK;
}

const char* sage_r3d_quality_preset_name(SageR3dQualityPreset preset) {
    switch (preset) {
    case SAGE_R3D_QUALITY_KUMO_G610: return "kumo_g610";
    case SAGE_R3D_QUALITY_DESKTOP: return "desktop";
    case SAGE_R3D_QUALITY_CINEMATIC: return "cinematic";
    case SAGE_R3D_QUALITY_AUTHORING: return "authoring";
    case SAGE_R3D_QUALITY_CUSTOM: return "custom";
    default: return "unknown";
    }
}

static int q_ieq(const char* a, const char* b) {
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca == '-') ca = '_';
        if (cb == '-') cb = '_';
        if (ca != cb) return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

SageResult sage_r3d_quality_preset_from_name(const char* name, SageR3dQualityPreset* out) {
    if (!name || !out) return SAGE_ERR_ARGUMENT;
    if (q_ieq(name, "kumo") || q_ieq(name, "kumo_g610")) *out = SAGE_R3D_QUALITY_KUMO_G610;
    else if (q_ieq(name, "desktop")) *out = SAGE_R3D_QUALITY_DESKTOP;
    else if (q_ieq(name, "cinematic")) *out = SAGE_R3D_QUALITY_CINEMATIC;
    else if (q_ieq(name, "authoring")) *out = SAGE_R3D_QUALITY_AUTHORING;
    else return SAGE_ERR_NOT_FOUND;
    return SAGE_OK;
}

static uint32_t q_clamp_u(uint32_t v, uint32_t lo, uint32_t hi, uint32_t* adj) {
    if (v < lo) { *adj |= SAGE_R3D_QUALITY_ADJ_RANGE; return lo; }
    if (v > hi) { *adj |= SAGE_R3D_QUALITY_ADJ_RANGE; return hi; }
    return v;
}

static float q_clamp_f(float v, float lo, float hi, uint32_t* adj) {
    if (!(v == v)) { *adj |= SAGE_R3D_QUALITY_ADJ_RANGE; return hi; } /* NaN */
    if (v < lo) { *adj |= SAGE_R3D_QUALITY_ADJ_RANGE; return lo; }
    if (v > hi) { *adj |= SAGE_R3D_QUALITY_ADJ_RANGE; return hi; }
    return v;
}

static void q_force_off(uint32_t* field, uint32_t bit, uint32_t* adj) {
    if (*field != 0u) {
        *field = 0u;
        *adj |= bit;
    }
}

SageResult sage_r3d_quality_validate(const SageR3dQualityProfile* in,
                                     SageR3dQualityProfile* out,
                                     uint32_t* out_adjusted) {
    SageR3dQualityProfile p;
    uint32_t adj = 0u;
    if (out_adjusted) *out_adjusted = 0u;
    if (!in || !out || in->version != SAGE_R3D_QUALITY_PROFILE_VERSION) return SAGE_ERR_ARGUMENT;
    p = *in;
    p.name[SAGE_R3D_QUALITY_NAME_CAPACITY - 1u] = '\0';
    if (p.preset >= (uint32_t)SAGE_R3D_QUALITY_PRESET_COUNT && p.preset != (uint32_t)SAGE_R3D_QUALITY_CUSTOM) {
        p.preset = (uint32_t)SAGE_R3D_QUALITY_CUSTOM;
        adj |= SAGE_R3D_QUALITY_ADJ_RANGE;
    }
    p.shadow_cascades = q_clamp_u(p.shadow_cascades, 0u, 2u, &adj);
    p.shadow_far_size = q_clamp_u(p.shadow_far_size, 64u, 4096u, &adj);
    p.shadow_near_size = q_clamp_u(p.shadow_near_size, 64u, 4096u, &adj);
    p.shadow_pcf_radius = q_clamp_u(p.shadow_pcf_radius, 0u, 2u, &adj);
    q_force_off(&p.ambient_occlusion, SAGE_R3D_QUALITY_ADJ_AO_UNAVAILABLE, &adj);
    q_force_off(&p.reflections, SAGE_R3D_QUALITY_ADJ_SSR_UNAVAILABLE, &adj);
    p.sss_tier = q_clamp_u(p.sss_tier, 0u, (uint32_t)SAGE_SSS_TIER_DESKTOP_SEPARABLE, &adj);
    p.transmission = q_clamp_u(p.transmission, 0u, (uint32_t)SAGE_R3D_RES_FULL, &adj);
    p.clouds = q_clamp_u(p.clouds, 0u, (uint32_t)SAGE_R3D_RES_FULL, &adj);
    p.bloom = q_clamp_u(p.bloom, 0u, 1u, &adj);
    if (p.depth_prepass < -1 || p.depth_prepass > 1) {
        p.depth_prepass = -1;
        adj |= SAGE_R3D_QUALITY_ADJ_RANGE;
    }
    p.rt_tier = q_clamp_u(p.rt_tier, 0u, (uint32_t)SAGE_R3D_RT_FULL, &adj);
    p.dynamic_resolution = q_clamp_u(p.dynamic_resolution, 0u, 1u, &adj);
    p.render_scale = q_clamp_f(p.render_scale, SAGE_R3D_RENDER_SCALE_MIN, 1.0f, &adj);
    if (p.dynamic_resolution) {
        p.dynres_min_scale = q_clamp_f(p.dynres_min_scale, SAGE_R3D_RENDER_SCALE_MIN, 1.0f, &adj);
        p.dynres_max_scale = q_clamp_f(p.dynres_max_scale, SAGE_R3D_RENDER_SCALE_MIN, 1.0f, &adj);
        if (p.dynres_min_scale > p.dynres_max_scale) {
            p.dynres_min_scale = p.dynres_max_scale;
            adj |= SAGE_R3D_QUALITY_ADJ_RANGE;
        }
        p.render_scale = q_clamp_f(p.render_scale, p.dynres_min_scale, p.dynres_max_scale, &adj);
        p.dynres_target_gpu_ms = q_clamp_f(p.dynres_target_gpu_ms, 1.0f, 1000.0f, &adj);
    } else {
        p.dynres_min_scale = p.render_scale;
        p.dynres_max_scale = p.render_scale;
    }
    p.temporal_aa = q_clamp_u(p.temporal_aa, 0u, (uint32_t)SAGE_R3D_TAA_ON, &adj);
    p.upscaler = q_clamp_u(p.upscaler, 0u, (uint32_t)SAGE_R3D_UPSCALE_FSR2, &adj);
    if (p.upscaler == (uint32_t)SAGE_R3D_UPSCALE_FSR2) {
        /* FSR 2 was evaluated but not integrated (see ROADMAP M22). */
        p.upscaler = (uint32_t)SAGE_R3D_UPSCALE_TAAU;
        adj |= SAGE_R3D_QUALITY_ADJ_FUTURE_TIER;
    }
    p.motion_vectors = q_clamp_u(p.motion_vectors, 0u, (uint32_t)SAGE_R3D_MOTION_PER_OBJECT, &adj);
    p.taa_sharpen = q_clamp_f(p.taa_sharpen, 0.0f, 1.0f, &adj);
    if (!p.temporal_aa &&
        (p.upscaler != (uint32_t)SAGE_R3D_UPSCALE_BILINEAR || p.motion_vectors != 0u || p.taa_sharpen != 0.0f)) {
        p.upscaler = (uint32_t)SAGE_R3D_UPSCALE_BILINEAR;
        p.motion_vectors = (uint32_t)SAGE_R3D_MOTION_CAMERA;
        p.taa_sharpen = 0.0f;
        adj |= SAGE_R3D_QUALITY_ADJ_TEMPORAL;
    }
    p.depth_of_field = q_clamp_u(p.depth_of_field, 0u, (uint32_t)SAGE_R3D_RES_FULL, &adj);
    p.motion_blur = q_clamp_u(p.motion_blur, 0u, 1u, &adj);
    if (!p.temporal_aa && p.motion_blur) {
        /* Motion blur reconstructs the temporally resolved frame. */
        p.motion_blur = 0u;
        adj |= SAGE_R3D_QUALITY_ADJ_TEMPORAL;
    }
    p.probe_gi = q_clamp_u(p.probe_gi, 0u, (uint32_t)SAGE_R3D_PROBE_GI_DYNAMIC, &adj);
    p.decals = q_clamp_u(p.decals, 0u, (uint32_t)SAGE_R3D_DECALS_CLUSTERED, &adj);
    if (p.reserved0 != 0u) {
        p.reserved0 = 0u;
        adj |= SAGE_R3D_QUALITY_ADJ_RANGE;
    }
    *out = p;
    if (out_adjusted) *out_adjusted = adj;
    return SAGE_OK;
}

/* Integer per-axis size of a SageR3dResTier pass over a `full`-sized target
 * (QUARTER = full/4, HALF = full/2 as in the M5/M16 passes, FULL = full). */
static uint64_t q_tier_dim(int32_t full, uint32_t tier) {
    int32_t v;
    if (full < 1) full = 1;
    switch (tier) {
    case SAGE_R3D_RES_QUARTER: v = full / 4; break;
    case SAGE_R3D_RES_HALF: v = full / 2; break;
    case SAGE_R3D_RES_FULL: v = full; break;
    default: return 0u;
    }
    return (uint64_t)(v > 1 ? v : 1);
}

uint64_t sage_r3d_quality_target_bytes(const SageR3dQualityProfile* profile,
                                       int32_t width,
                                       int32_t height,
                                       int32_t use_swapchain) {
    uint64_t w, h, bytes = 0u;
    int need_stored_depth = 0;
    if (!profile) return 0u;
    w = (uint64_t)(width > 0 ? width : 1);
    h = (uint64_t)(height > 0 ? height : 1);
    bytes += w * h * 8u; /* HDR RGBA16F */
    bytes += w * h * 4u; /* D32F scene depth (transient where the GPU supports it) */
    if (!use_swapchain) bytes += w * h * 4u; /* Offscreen RGBA8 output */
    if (profile->clouds != SAGE_R3D_RES_OFF) {
        bytes += q_tier_dim((int32_t)w, profile->clouds) * q_tier_dim((int32_t)h, profile->clouds) * 8u;
    }
    if (profile->shadow_cascades >= 1u) {
        bytes += (uint64_t)profile->shadow_far_size * profile->shadow_far_size * 4u;
    }
    if (profile->shadow_cascades >= 2u) {
        bytes += (uint64_t)profile->shadow_near_size * profile->shadow_near_size * 4u;
    }
    if (profile->transmission != SAGE_R3D_RES_OFF) {
        need_stored_depth = 1;
        bytes += q_tier_dim((int32_t)w, profile->transmission) *
                 q_tier_dim((int32_t)h, profile->transmission) * 8u;
    }
    /* AUTO may resolve to the separable tier on desktop GPUs: count it. */
    if (profile->sss_tier != SAGE_SSS_TIER_MOBILE_ONTILE) {
        need_stored_depth = 1;
        bytes += w * h * 8u; /* SSSS ping RGBA16F */
    }
    if (profile->temporal_aa) {
        need_stored_depth = 1;
        bytes += 2u * w * h * 8u; /* Ping-pong RGBA16F output-resolution history */
        if (profile->motion_vectors == (uint32_t)SAGE_R3D_MOTION_PER_OBJECT) {
            bytes += w * h * 8u; /* RGBA16F per-object motion (its depth reuses the transient HDR depth) */
        }
    }
    if (profile->depth_of_field != SAGE_R3D_RES_OFF) {
        need_stored_depth = 1;
        bytes += w * h * 8u; /* DoF gather target, rendered at the tier sub-rect */
    }
    if (profile->motion_blur) {
        need_stored_depth = 1;
        bytes += w * h * 8u; /* Motion-blur reconstruction target */
    }
    if (need_stored_depth) bytes += w * h * 4u;
    return bytes;
}

/* =========================================================================
 * Dynamic resolution controller
 * =========================================================================*/
#define SAGE_R3D_DYNRES_EMA 0.25f
#define SAGE_R3D_DYNRES_COOLDOWN 6u
#define SAGE_R3D_DYNRES_HIGH 1.04f /* Shrink above target * HIGH */
#define SAGE_R3D_DYNRES_LOW 0.80f  /* Grow below target * LOW */
#define SAGE_R3D_DYNRES_MAX_GROW 1.10f

static float dr_bounds_min(const SageR3dQualityProfile* p) {
    return p->dynres_min_scale > SAGE_R3D_RENDER_SCALE_MIN ? p->dynres_min_scale : SAGE_R3D_RENDER_SCALE_MIN;
}

static float dr_bounds_max(const SageR3dQualityProfile* p) {
    float mx = p->dynres_max_scale < 1.0f ? p->dynres_max_scale : 1.0f;
    float mn = dr_bounds_min(p);
    return mx > mn ? mx : mn;
}

static float dr_floor_step(float s) {
    return floorf(s / SAGE_R3D_DYNRES_SCALE_STEP + 1e-4f) * SAGE_R3D_DYNRES_SCALE_STEP;
}

void sage_r3d_dynres_reset(SageR3dDynRes* dr, const SageR3dQualityProfile* p) {
    float s;
    if (!dr) return;
    memset(dr, 0, sizeof(*dr));
    if (!p) {
        dr->scale = 1.0f;
        return;
    }
    s = p->render_scale;
    if (s < dr_bounds_min(p)) s = dr_bounds_min(p);
    if (s > dr_bounds_max(p)) s = dr_bounds_max(p);
    dr->scale = s;
}

float sage_r3d_dynres_update(SageR3dDynRes* dr, const SageR3dQualityProfile* p, double gpu_ms) {
    float target, filtered, ratio, desired, mn, mx, old;
    if (!dr) return 1.0f;
    if (!p || !p->dynamic_resolution || p->dynres_target_gpu_ms <= 0.0f || !(gpu_ms > 0.0)) {
        return dr->scale > 0.0f ? dr->scale : 1.0f;
    }
    target = p->dynres_target_gpu_ms;
    mn = dr_bounds_min(p);
    mx = dr_bounds_max(p);
    if (dr->scale <= 0.0f) dr->scale = mx;

    if (dr->samples == 0u) dr->filtered_gpu_ms = (float)gpu_ms;
    else dr->filtered_gpu_ms += SAGE_R3D_DYNRES_EMA * ((float)gpu_ms - dr->filtered_gpu_ms);
    dr->samples++;
    if (dr->cooldown_frames > 0u) {
        dr->cooldown_frames--;
        return dr->scale;
    }

    filtered = dr->filtered_gpu_ms > 1e-3f ? dr->filtered_gpu_ms : 1e-3f;
    ratio = target / filtered;
    old = dr->scale;
    desired = old;
    /* GPU cost scales with pixel count, i.e. scale^2. */
    if (filtered > target * SAGE_R3D_DYNRES_HIGH && old > mn) {
        desired = dr_floor_step(old * sqrtf(ratio));
        if (desired > old - SAGE_R3D_DYNRES_SCALE_STEP) desired = old - SAGE_R3D_DYNRES_SCALE_STEP;
    } else if (filtered < target * SAGE_R3D_DYNRES_LOW && old < mx) {
        float grow = sqrtf(ratio * SAGE_R3D_DYNRES_LOW);
        if (grow > SAGE_R3D_DYNRES_MAX_GROW) grow = SAGE_R3D_DYNRES_MAX_GROW;
        desired = dr_floor_step(old * grow);
        if (desired < old + SAGE_R3D_DYNRES_SCALE_STEP) desired = old + SAGE_R3D_DYNRES_SCALE_STEP;
    }
    if (desired < mn) desired = mn;
    if (desired > mx) desired = mx;
    if (fabsf(desired - old) > 1e-4f) {
        /* Predict the new cost so the filter does not re-trigger on stale samples. */
        dr->filtered_gpu_ms *= (desired * desired) / (old * old);
        dr->scale = desired;
        dr->cooldown_frames = SAGE_R3D_DYNRES_COOLDOWN;
        dr->changes++;
    }
    return dr->scale;
}

SageResult sage_r3d_field_quality(const SageR3dQualityProfile *profile, SageFieldQuality *out) {
    if (!profile || !out || profile->version != SAGE_R3D_QUALITY_PROFILE_VERSION) return SAGE_ERR_ARGUMENT;
    *out=sage_field_quality_default();
    if (profile->preset==SAGE_R3D_QUALITY_CINEMATIC || profile->preset==SAGE_R3D_QUALITY_AUTHORING)
        out->interpolation=SAGE_FIELD_TRICUBIC_LIMITED;
    if (profile->vram_budget_bytes) out->memory_budget_bytes=profile->vram_budget_bytes;
    return SAGE_OK;
}
