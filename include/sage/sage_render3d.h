/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M4 Tile-Friendly 3D PBR Renderer (sage_render3d).
 *
 * Pure C99 public API tuned for Arm Mali-G610 (Valhall / panvk, 128 MiB budget)
 * and desktop Vulkan 1.2 / OpenGL 3.3 Core / GLES 3.1 / CPU Ink:
 *   - Camera, frustum culling (6-plane AABB), SAGEMSH2 LOD selection
 *   - Compact GPU-instanced Forward+ metallic-roughness PBR (GGX + Smith + Fresnel)
 *   - Directional sun shadow map (D32_FLOAT + 3x3 PCF soft shadows)
 *   - Single-pass combined HDR post-processing (bloom, exposure, ACES/AgX, LUT)
 *   - Immediate-mode 3D debug draw (lines, AABBs, rays, grid, physics wireframes)
 *   - Persistent pipeline cache hooks & 128 MiB VRAM residency/mip-bias budgeter
 */
#ifndef SAGE_RENDER3D_H
#define SAGE_RENDER3D_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_ecs.h"
#include "sage_gpu.h"
#include "sage_material.h"
#include "sage_phys.h"
#include "sage_sky.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_R3D_INVALID_MESH ((uint32_t)0u)
#define SAGE_R3D_INVALID_TEXTURE ((uint32_t)0u)
#define SAGE_R3D_MAX_MESHES 1024u
#define SAGE_R3D_MAX_TEXTURES 2048u
#define SAGE_R3D_MAX_POINT_LIGHTS 16u
#define SAGE_R3D_MAX_INSTANCES_PER_BATCH 128u
#define SAGE_R3D_MAX_DEBUG_LINES 16384u
/* M25 projected decals */
#define SAGE_R3D_MAX_DECALS 1024u             /* Decals submitted per frame */
#define SAGE_R3D_MAX_DECAL_IMAGES 256u        /* Images resident in the decal atlas */
#define SAGE_R3D_DECAL_ATLAS_PAGE 1024u       /* Square page size; the atlas holds albedo, normal and ORM pages */
#define SAGE_R3D_DECAL_CLUSTERS_X 16u         /* View-space cluster grid (screen tiles x depth slices) */
#define SAGE_R3D_DECAL_CLUSTERS_Y 9u
#define SAGE_R3D_DECAL_CLUSTERS_Z 24u
#define SAGE_R3D_DECALS_PER_CLUSTER 32u       /* Highest-priority decals kept when a cluster overflows */

typedef uint32_t SageMesh3D;
typedef uint32_t SageTexture3D;

/* M24: probe volume data lives in sage_probe.h. Only pointers are used here so
 * the renderer stays independent of the offline baker. */
#ifndef SAGE_PROBE_TYPES_DEFINED
#define SAGE_PROBE_TYPES_DEFINED
typedef struct SageProbeVolume SageProbeVolume;
typedef struct SageReflectionProbe SageReflectionProbe;
#endif

typedef enum SageTonemapMode {
    SAGE_TONEMAP_ACES = 0,
    SAGE_TONEMAP_AGX = 1
} SageTonemapMode;

/* =========================================================================
 * Pure-C99 3D Math, Matrices & Frustum Culling (column-major, right-handed)
 * =========================================================================*/
typedef struct SageMat4 {
    float m[16]; /* Column-major: col c, row r -> m[c * 4 + r] */
} SageMat4;

typedef struct SageFrustum3D {
    float planes[6][4]; /* Normalized (nx, ny, nz, d), pointing inward */
} SageFrustum3D;

void sage_mat4_identity(SageMat4* out);
void sage_mat4_mul(const SageMat4* a, const SageMat4* b, SageMat4* out);
void sage_mat4_look_at(const float eye[3],
                       const float target[3],
                       const float up[3],
                       SageMat4* out);
/* Right-handed perspective projecting Z to [0, 1] (Vulkan) or [-1, 1] (GL). */
void sage_mat4_perspective(float fov_y_radians,
                           float aspect,
                           float z_near,
                           float z_far,
                           int flip_y_vulkan,
                           int zero_to_one_z,
                           SageMat4* out);
void sage_mat4_ortho(float left,
                     float right,
                     float bottom,
                     float top,
                     float z_near,
                     float z_far,
                     int flip_y_vulkan,
                     int zero_to_one_z,
                     SageMat4* out);
void sage_frustum_extract(const SageMat4* view_proj, int zero_to_one_z, SageFrustum3D* out);
int sage_frustum_intersects_aabb(const SageFrustum3D* frustum,
                                 const float aabb_min[3],
                                 const float aabb_max[3]);

/* =========================================================================
 * Scene Descriptors: Camera, Material, Lights, Post-Processing, Stats
 * =========================================================================*/
typedef struct SageCamera3D {
    float position[3];
    float target[3];
    float up[3];
    float fov_y_degrees;
    float near_plane;
    float far_plane;
    /* M23 physical lens. All-zero keeps the legacy pinhole camera above. */
    float focal_length_mm;     /* > 0 (with sensor_height_mm) overrides fov_y_degrees */
    float sensor_height_mm;    /* 0 = 24.0 (full-frame vertical) when focal_length_mm > 0 */
    float f_stop;              /* 0 = pinhole (depth of field disengaged); 1.2..22 typical */
    float focus_distance_m;    /* 0 = auto: distance from position to target */
    float shutter_angle_deg;   /* 0 = 180; motion blur integrates shutter_angle/360 of the frame */
    float exposure_multiplier; /* 0 = 1; per-shot exposure applied on top of SagePostConfig3D.exposure */
} SageCamera3D;

/* M23 physical-lens helpers. Pure, deterministic; zero fields resolve to the legacy defaults. */
float sage_camera_fov_y_deg(const SageCamera3D* camera);
float sage_camera_focus_distance_m(const SageCamera3D* camera);
float sage_camera_exposure_multiplier(const SageCamera3D* camera);
/* shutter_angle / 360, clamped to [0,1]; 0.5 for the default 180 deg shutter. */
float sage_camera_shutter_scale(const SageCamera3D* camera);
/* Signed thin-lens circle-of-confusion diameter in image pixels (negative = near
 * field). 0 when the camera has no aperture (f_stop = 0) or no focal length. */
float sage_camera_coc_px(const SageCamera3D* camera, float subject_distance_m, int32_t image_height_px);

typedef struct SageMaterial3D {
    float base_color[4]; /* Linear RGBA */
    float metallic;      /* [0, 1] */
    float roughness;     /* [0.04, 1] */
    float emissive;      /* Scalar HDR emissive multiplier on base_color */
    float ao;            /* [0, 1], default 1.0 */
    SageTexture3D albedo_tex; /* Optional sRGB BaseColor + Alpha texture (0 = white) */
    SageTexture3D orm_tex;    /* Optional linear ORM (R=AO, G=Rough, B=Metal) texture (0 = white) */
    SageTexture3D normal_tex; /* Optional tangent-space DirectX normal map (0 = flat +Z) */
    float alpha_cutoff;       /* > 0 enables alpha-cutout discard when base_color_tex.a < cutoff */
} SageMaterial3D;

typedef struct SageSunLight3D {
    float direction[3];  /* Direction light travels (normalized internally) */
    float color[3];      /* Linear RGB */
    float intensity;
    float shadow_extent; /* Half-width of orthographic shadow frustum (meters) */
    float shadow_bias;
    int32_t cast_shadows;
} SageSunLight3D;

typedef struct SagePointLight3D {
    float position[3];
    float radius;
    float color[3];
    float intensity;
} SagePointLight3D;

typedef struct SagePostConfig3D {
    SageTonemapMode tonemap;
    float exposure;        /* Default 1.0 */
    float bloom_threshold; /* Default 1.1 */
    float bloom_strength;  /* Default 0.28 */
    float saturation;      /* Color grading saturation, default 1.06 */
    float vignette;        /* Default 0.18 */
    /* M23 lens & framing, folded into the combined post pass (no extra pass). */
    float chromatic_aberration; /* 0 = off; radial RGB split growing to ~3 px at the corner at 1080p */
    float film_grain;           /* 0 = off; 0..1 luma-weighted temporal grain */
    float letterbox_aspect;     /* 0 = off; e.g. 2.39 letterboxes the frame to that width/height */
    float stylized_grade;  /* 0..1 warm-sun / cool-shadow lift grade (default 0) */
} SagePostConfig3D;

/* M17 Two-Tier Subsurface Scattering mode (runtime switchable). */
typedef enum SageSssTier {
    SAGE_SSS_TIER_AUTO              = 0, /* Auto: Mobile On-Tile on Mali/PowerVR/Adreno, Separable SSSS on desktop/Apple */
    SAGE_SSS_TIER_MOBILE_ONTILE     = 1, /* Zero extra full-res writeback: Pre-integrated Burley LUT + backlit translucency */
    SAGE_SSS_TIER_DESKTOP_SEPARABLE = 2  /* Jimenez (2015) 2-pass separable Burley SSSS + additive crisp specular pass */
} SageSssTier;

/* =========================================================================
 * M20 Volumetric / transparent-fluid composite hook.
 *
 * A registered callback runs once per frame after opaque, translucent,
 * transmissive and SSS passes have resolved into the HDR target, and before
 * tonemapping. It receives a sampled scene color + stored depth pair and a
 * destination RGBA16F texture. Depth-aware liquid and volume raymarch passes
 * live behind this seam so sage_render3d keeps zero fluid dependencies.
 * =========================================================================*/
typedef struct SageR3DVolumetricView {
    SageMat4 view_proj;       /* Same convention/style as the PBR pass */
    float camera_position[3];
    float camera_forward[3];  /* Unit view direction */
    float camera_right[3];    /* Unit right */
    float camera_up[3];       /* Unit up */
    float near_plane, far_plane, fov_y_radians, aspect;
    float sun_direction[3];   /* Direction light travels (normalized) */
    float sun_color[3];
    float sun_intensity;
    float sky_zenith[3];
    float sky_horizon[3];
    float exposure;
    float time_seconds;
    int32_t width, height;    /* Resolved HDR target dimensions */
} SageR3DVolumetricView;

typedef SageResult (*SageR3DVolumetricFn)(SageGpuDevice* gpu,
                                          SageGpuTexture scene_color,
                                          SageGpuTexture scene_depth,
                                          SageGpuTexture out_color,
                                          const SageR3DVolumetricView* view,
                                          void* user_data);

typedef struct SageRender3DConfig {
    int32_t width;
    int32_t height;
    int32_t shadow_map_size; /* 0 selects 1024; Mali-friendly 512..2048 */
    int32_t use_swapchain;   /* 1 = present to swapchain; 0 = offscreen RGBA8 (sampled + readback) */
    int32_t enable_shadows;
    int32_t enable_hdr_post;
    int32_t enable_ssao;          /* 1 = store HDR depth + run screen-space GTAO in post pass */
    int32_t enable_depth_prepass; /* -1 = auto (0 on TBDR HSR/FPK GPUs, 1 on IMR), 0 = off, 1 = on */
    int32_t disable_mip_bias_downgrade; /* 1 = keep mip_bias=0 during desktop material authoring */
} SageRender3DConfig;

typedef struct SageRender3DStats {
    uint32_t draw_calls;
    uint32_t instances_submitted;
    uint32_t instances_drawn;
    uint32_t instances_culled;
    uint32_t triangles_drawn;
    uint32_t debug_lines;
    uint32_t active_point_lights;
    uint32_t active_mip_bias;
    uint64_t vram_used_bytes;
    uint64_t vram_budget_bytes;
    uint64_t asset_physical_bytes;
    double gpu_time_ms;
    int32_t vram_warning_exceeded; /* 1 when non-fatal GPU warning_budget_bytes is exceeded */
    /* M21 quality profile & internal resolution state (last rendered frame). */
    int32_t render_width;            /* Internal scene resolution (<= configured width) */
    int32_t render_height;
    float render_scale;              /* render_width / configured width */
    uint32_t quality_preset;         /* SageR3dQualityPreset of the active profile */
    uint32_t quality_switches;       /* Profile changes applied at frame boundaries */
    uint32_t quality_reallocations;  /* Switches that had to (re)allocate GPU targets */
    int32_t dynres_suspended;        /* 1 while a volumetric pass pins the scale to 1.0 */
    uint64_t quality_target_bytes;   /* Renderer-owned profile targets currently allocated */
    /* M22 temporal reconstruction */
    int32_t taa_active;              /* 1 when this frame was jittered and temporally resolved */
    int32_t taa_upscaling;           /* 1 when the resolve also reconstructed a lower internal resolution */
    int32_t taa_history_valid;       /* 0 on frames that started a new history */
    uint32_t taa_history_resets;     /* Cumulative history restarts */
    uint32_t motion_objects;         /* Items drawn into the per-object motion target this frame */
    float jitter_px[2];              /* Sub-pixel jitter applied this frame, in internal-resolution pixels */
    /* M23 cinematic post */
    int32_t dof_active;              /* 1 when this frame ran the depth-of-field gather */
    int32_t motion_blur_active;      /* 1 when this frame ran the motion-blur reconstruction */
    float dof_coc_scale_px;          /* Circle-of-confusion scale used by the DoF pass, at the pass resolution */
    /* M24 indirect lighting */
    int32_t probe_gi_active;         /* 1 when this frame sampled the attached probe volume */
    uint32_t probe_count;            /* Probes in the attached SAGEPRB1 volume */
    int32_t reflection_probe_active; /* 1 when a local reflection probe replaced the global IBL lookup */
    /* M25 projected decals and pass accounting */
    uint32_t render_passes;          /* Render passes begun by sage_r3d_render() this frame */
    uint32_t decals_submitted;       /* Decals submitted this frame */
    uint32_t decals_visible;         /* Decals that intersected the view and were binned */
    uint32_t decal_cluster_entries;  /* Total (cluster, decal) pairs in the cluster lists */
    uint32_t decal_clusters_overflowed; /* Clusters that dropped lower-priority decals at the cap */
    uint32_t decal_max_per_cluster;  /* Longest cluster list after the cap */
    uint64_t decal_upload_bytes;     /* Bytes of decal data uploaded this frame (0 when unchanged) */
} SageRender3DStats;

/* Optional shader bundle loaded from SAGEPAK2 via SageAssetManager. */
typedef struct SageRender3DShaders {
    SageShaderAssetView shadow_vs;
    SageShaderAssetView shadow_fs;
    SageShaderAssetView pbr_vs;
    SageShaderAssetView pbr_fs;
    SageShaderAssetView debug_vs;
    SageShaderAssetView debug_fs;
    SageShaderAssetView post_vs;
    SageShaderAssetView post_fs;
    /* Optional M5 volumetric sky & bilateral upsample shaders (zero = disabled). */
    SageShaderAssetView sky_vol_vs;
    SageShaderAssetView sky_vol_fs;
    SageShaderAssetView sky_comp_vs;
    SageShaderAssetView sky_comp_fs;
    /* Optional Early-Z depth-only pre-pass VS and alpha-cutout PBR FS (zero = automatic fallback). */
    SageShaderAssetView depth_vs;
    SageShaderAssetView pbr_cutout_fs;
    /* Optional M16 BTDF transmission FS & half-res Kawase blur shaders (zero = fallback to translucent). */
    SageShaderAssetView pbr_trans_fs;
    SageShaderAssetView blur_vs;
    SageShaderAssetView blur_fs;
    /* Optional M17 Desktop Separable SSSS shaders (zero = automatic fallback to Mobile On-Tile SSS). */
    SageShaderAssetView pbr_sss_diff_fs;
    SageShaderAssetView pbr_sss_spec_fs;
    SageShaderAssetView ssss_fs;
    /* Optional M22 temporal shaders (zero = TAA/TAAU unavailable; profiles fall back to
     * single-frame rendering with bilinear upscaling). velocity_* are only needed for
     * per-object motion vectors. */
    SageShaderAssetView taa_fs;      /* "shaders/r3d_taa.frag" (fullscreen, uses blur_vs) */
    SageShaderAssetView velocity_vs; /* "shaders/r3d_velocity.vert" */
    SageShaderAssetView velocity_fs; /* "shaders/r3d_velocity.frag" */
    /* Optional M23 cinematic post shaders (zero = DoF / motion blur unavailable;
     * the profile tiers validate off). Both are fullscreen passes using blur_vs. */
    SageShaderAssetView dof_fs;      /* "shaders/r3d_dof.frag" */
    SageShaderAssetView mblur_fs;    /* "shaders/r3d_mblur.frag" */
} SageRender3DShaders;

/* =========================================================================
 * M21 Render Quality Profiles & Dynamic Resolution
 *
 * One versioned struct selects every per-feature tier. Presets cover KUMO
 * gameplay, desktop gameplay, cut-scenes and SAGE-Lab previews. Profiles are
 * applied at a frame boundary (the start of the next sage_r3d_render*), never
 * mid-frame. Render targets are allocated once at the largest size any
 * reserved profile needs; smaller tiers and lower internal resolutions render
 * into a sub-rectangle of those targets, so switching among reserved profiles
 * and dynamic-resolution steps allocate nothing and build no pipelines (every
 * pipeline is created up front in sage_r3d_create()).
 * =========================================================================*/
#define SAGE_R3D_QUALITY_PROFILE_VERSION 5u /* 4 = M24 probe GI tier, 5 = M25 decal tier */
#define SAGE_R3D_QUALITY_NAME_CAPACITY 32u
#define SAGE_R3D_RENDER_SCALE_MIN 0.25f
#define SAGE_R3D_DYNRES_SCALE_STEP 0.05f

typedef enum SageR3dQualityPreset {
    SAGE_R3D_QUALITY_KUMO_G610 = 0, /* Mali-G610 gameplay, 128 MiB budget, 30 Hz constrained target */
    SAGE_R3D_QUALITY_DESKTOP = 1,   /* Desktop gameplay, 60 Hz target, dynamic resolution */
    SAGE_R3D_QUALITY_CINEMATIC = 2, /* sage_seq cut-scenes: every tier at its highest setting */
    SAGE_R3D_QUALITY_AUTHORING = 3, /* SAGE-Lab previews under SAGE_BUDGET_AUTHORING; deterministic */
    SAGE_R3D_QUALITY_PRESET_COUNT = 4,
    SAGE_R3D_QUALITY_CUSTOM = 255   /* Derived from SageRender3DConfig or edited by the host */
} SageR3dQualityPreset;

/* Resolution of a screen-space pass relative to the internal render resolution (per axis). */
typedef enum SageR3dResTier {
    SAGE_R3D_RES_OFF = 0,
    SAGE_R3D_RES_QUARTER = 1,
    SAGE_R3D_RES_HALF = 2,
    SAGE_R3D_RES_FULL = 3
} SageR3dResTier;

/* M24 indirect-lighting tier. STATIC consumes a baked SAGEPRB1 volume; DYNAMIC
 * additionally permits the host to refresh a bounded number of probes per frame
 * through sage_probe_dynamic_update() (sage_rt_hw backends). The renderer's
 * sampling path is identical for both; KUMO_G610 selects STATIC. */
typedef enum SageR3dProbeGiTier {
    SAGE_R3D_PROBE_GI_OFF = 0,
    SAGE_R3D_PROBE_GI_STATIC = 1,
    SAGE_R3D_PROBE_GI_DYNAMIC = 2
} SageR3dProbeGiTier;

/* M25 decal tier. CLUSTERED evaluates box-projected decals inside the forward
 * PBR pass from view-space cluster lists: no G-buffer and no extra pass. */
typedef enum SageR3dDecalTier {
    SAGE_R3D_DECALS_OFF = 0,
    SAGE_R3D_DECALS_CLUSTERED = 1
} SageR3dDecalTier;

/* sage_rt tier a host should drive alongside raster (sage_render3d itself only rasterizes). */
typedef enum SageR3dRtTier {
    SAGE_R3D_RT_OFF = 0,
    SAGE_R3D_RT_HYBRID = 1,
    SAGE_R3D_RT_FULL = 2
} SageR3dRtTier;

/* Bits reported by sage_r3d_quality_validate() for fields it had to change. */
typedef enum SageR3dQualityAdjust {
    SAGE_R3D_QUALITY_ADJ_RANGE = 1u << 0,         /* A value was clamped into its valid range */
    SAGE_R3D_QUALITY_ADJ_AO_UNAVAILABLE = 1u << 1, /* GTAO is not implemented yet: forced OFF */
    SAGE_R3D_QUALITY_ADJ_SSR_UNAVAILABLE = 1u << 2, /* SSR is not implemented yet: forced OFF */
    SAGE_R3D_QUALITY_ADJ_FUTURE_TIER = 1u << 3,    /* An unlanded tier (FSR 2) was requested */
    SAGE_R3D_QUALITY_ADJ_TEMPORAL = 1u << 4        /* Upscaler/motion settings made consistent with temporal_aa */
} SageR3dQualityAdjust;

/* M22 temporal anti-aliasing. */
typedef enum SageR3dTemporalAA {
    SAGE_R3D_TAA_OFF = 0, /* Single-frame rendering, no jitter */
    SAGE_R3D_TAA_ON = 1   /* Halton jitter + YCoCg variance-clipped history resolve */
} SageR3dTemporalAA;

/* How a lower internal resolution reaches the output. */
typedef enum SageR3dUpscaler {
    SAGE_R3D_UPSCALE_BILINEAR = 0, /* Post samples the reduced image bilinearly */
    SAGE_R3D_UPSCALE_TAAU = 1,     /* In-house temporal upscaling inside the TAA resolve (needs TAA) */
    SAGE_R3D_UPSCALE_FSR2 = 2      /* Reserved: evaluated, not integrated; validated to TAAU */
} SageR3dUpscaler;

/* Source of the motion the TAA resolve reprojects history with. */
typedef enum SageR3dMotionVectors {
    SAGE_R3D_MOTION_CAMERA = 0,    /* Camera motion reconstructed from depth; no extra target (Mali tier) */
    SAGE_R3D_MOTION_PER_OBJECT = 1 /* Plus an RGBA16F target for items given sage_r3d_submit_motion() */
} SageR3dMotionVectors;

typedef struct SageR3dQualityProfile {
    uint32_t version;   /* SAGE_R3D_QUALITY_PROFILE_VERSION */
    uint32_t preset;    /* SageR3dQualityPreset this profile was derived from */
    char name[SAGE_R3D_QUALITY_NAME_CAPACITY];

    /* Directional sun shadows */
    uint32_t shadow_cascades;   /* 0 = off, 1 = far cascade only, 2 = far + crisp near cascade */
    uint32_t shadow_far_size;   /* Square D32F map, 64..4096 texels */
    uint32_t shadow_near_size;  /* Square D32F map, 64..4096 texels */
    uint32_t shadow_pcf_radius; /* 0 = 1 tap, 1 = 3x3, 2 = 5x5 */

    /* Screen-space and material passes */
    uint32_t ambient_occlusion; /* SageR3dResTier. Reserved: GTAO is not implemented yet */
    uint32_t reflections;       /* SageR3dResTier. Reserved: SSR is not implemented yet */
    uint32_t sss_tier;          /* SageSssTier (M17) */
    uint32_t transmission;      /* SageR3dResTier of the M16 BTDF background; OFF = translucent fallback */
    uint32_t clouds;            /* SageR3dResTier of the M5 cloud raymarch; OFF skips it */
    uint32_t bloom;             /* 0 = off, 1 = on */
    int32_t depth_prepass;      /* -1 = auto (off on Apple HSR / Mali FPK GPUs), 0 = off, 1 = on */
    uint32_t rt_tier;           /* SageR3dRtTier (advisory for hosts driving sage_rt) */

    /* Internal resolution */
    float render_scale;          /* Fixed scale, or the starting scale with dynamic resolution */
    uint32_t dynamic_resolution; /* 1 = sage_r3d adjusts the scale from GPU frame time */
    float dynres_min_scale;
    float dynres_max_scale;
    float dynres_target_gpu_ms;

    /* M22 temporal reconstruction */
    uint32_t temporal_aa; /* SageR3dTemporalAA */
    uint32_t upscaler;    /* SageR3dUpscaler; TAAU needs temporal_aa */

    /* M23 cinematic post (landed; see the M23 section below). */
    uint32_t depth_of_field; /* SageR3dResTier of the gather pass; requires a physical camera f_stop > 0 */
    uint32_t motion_blur;    /* 0 = off, 1 = on; needs temporal_aa (runs on the resolved output) */
    /* M24: SageR3dProbeGiTier. The host attaches a SAGEPRB1 volume with
     * sage_r3d_set_probe_volume(); OFF disables its contribution without
     * reallocating. */
    uint32_t probe_gi;
    uint32_t decals; /* M25: SageR3dDecalTier */

    uint32_t motion_vectors; /* SageR3dMotionVectors (used only with temporal_aa) */
    float taa_sharpen;       /* 0..1 sharpening folded into the post pass after the resolve */
    uint32_t reserved0;      /* Must be 0; keeps the struct free of padding */

    /* VRAM budget the profile is designed for (0 = use the device budget). */
    uint64_t vram_budget_bytes;
} SageR3dQualityProfile;

SageResult sage_r3d_quality_preset(SageR3dQualityPreset preset, SageR3dQualityProfile* out_profile);
const char* sage_r3d_quality_preset_name(SageR3dQualityPreset preset);
/* Accepts "kumo", "kumo_g610", "desktop", "cinematic", "authoring" (case-insensitive). */
SageResult sage_r3d_quality_preset_from_name(const char* name, SageR3dQualityPreset* out_preset);
/* Copies `in` to `out` with every field clamped to its valid range and unavailable
 * tiers forced off. Returns SAGE_ERR_ARGUMENT for a wrong version or NULL pointer.
 * `out_adjusted` (optional) receives SageR3dQualityAdjust bits. `in` may equal `out`. */
SageResult sage_r3d_quality_validate(const SageR3dQualityProfile* in,
                                     SageR3dQualityProfile* out,
                                     uint32_t* out_adjusted);
/* Bytes of renderer-owned targets the profile needs at a width x height output:
 * HDR color/depth, offscreen output, sky, shadow maps and the lazily allocated
 * transmission/SSS targets. Excludes meshes, textures, IBL, LUTs and UBOs. */
uint64_t sage_r3d_quality_target_bytes(const SageR3dQualityProfile* profile,
                                       int32_t width,
                                       int32_t height,
                                       int32_t use_swapchain);

/* Dynamic resolution controller. Pure and deterministic; the renderer runs one
 * internally when the active profile enables it. Exposed for hosts and tests. */
typedef struct SageR3dDynRes {
    float scale;
    float filtered_gpu_ms;
    uint32_t cooldown_frames;
    uint32_t samples;
    uint32_t changes;
} SageR3dDynRes;

void sage_r3d_dynres_reset(SageR3dDynRes* dr, const SageR3dQualityProfile* profile);
/* Feeds one frame's GPU time and returns the scale for the next frame. Steps are
 * multiples of SAGE_R3D_DYNRES_SCALE_STEP inside [dynres_min_scale, dynres_max_scale]. */
float sage_r3d_dynres_update(SageR3dDynRes* dr, const SageR3dQualityProfile* profile, double gpu_ms);

/* =========================================================================
 * Renderer Lifecycle & Resources
 * =========================================================================*/
typedef struct SageRender3D SageRender3D;

/*
 * M21 profile control. sage_r3d_create() starts from a CUSTOM profile derived
 * from SageRender3DConfig, so existing hosts render exactly as before.
 *   - set_* queues a validated profile; it takes effect at the next frame boundary.
 *   - reserve_* pre-allocates targets for every listed profile so later switches
 *     among them allocate nothing. Returns SAGE_ERR_LIMIT, allocating nothing,
 *     when the combined targets would not fit the device VRAM budget.
 *   - Switching to a profile larger than the reservation still works, but
 *     reallocates (and counts in stats.quality_reallocations).
 * A bound volumetric pass (M20) pins the internal resolution to 1.0.
 */
SageResult sage_r3d_set_quality_profile(SageRender3D* r3d, const SageR3dQualityProfile* profile);
SageResult sage_r3d_set_quality_preset(SageRender3D* r3d, SageR3dQualityPreset preset);
/* Latest requested profile (pending or already active). */
void sage_r3d_get_quality_profile(const SageRender3D* r3d, SageR3dQualityProfile* out_profile);
/* Profile used by the last rendered frame. */
void sage_r3d_get_active_quality_profile(const SageRender3D* r3d, SageR3dQualityProfile* out_profile);
SageResult sage_r3d_reserve_quality_profiles(SageRender3D* r3d,
                                             const SageR3dQualityProfile* profiles,
                                             uint32_t count);

/* =========================================================================
 * M22 Temporal Foundation: jitter, motion vectors, TAA and temporal upscaling
 *
 * With temporal_aa on, the camera projection is offset by a Halton(2,3)
 * sub-pixel jitter every frame and a resolve pass between the HDR scene and
 * post accumulates an output-resolution history. Static geometry reprojects
 * from depth and the previous frame's camera; items given a previous transform
 * with sage_r3d_submit_motion() are also drawn into a per-object motion target
 * when the profile asks for one. History is rejected on disocclusion (depth
 * and motion) and clipped to the current neighbourhood's YCoCg variance box.
 * When the internal resolution is below the output, the same resolve
 * reconstructs the output resolution (TAAU).
 * =========================================================================*/

/* Phase count of the jitter sequence for a given upscale ratio (8 at native). */
uint32_t sage_r3d_taa_phase_count(float render_scale);
/* Halton(2,3) jitter for frame `index` of a `phase_count` cycle, in pixels in [-0.5, 0.5). */
void sage_r3d_taa_jitter(uint32_t index, uint32_t phase_count, float out_px[2]);

/* Gives the most recently submitted item its previous-frame transform, so a
 * per-object motion profile reprojects it exactly. Call right after
 * sage_r3d_submit_mesh() / sage_r3d_submit_mesh_mat(). */
SageResult sage_r3d_submit_motion(SageRender3D* r3d, const SageTransform* prev_transform);

/* Restarts the temporal history on the next frame (camera cuts, teleports). */
void sage_r3d_reset_temporal_history(SageRender3D* r3d);

/* M23 offline-shot determinism: overrides the temporal frame seed used by the
 * TAA jitter phase, the motion-blur dither and the film grain, so a shot
 * re-rendered from the same state produces identical frames regardless of how
 * many frames the host rendered before. `seed` < 0 restores the internal
 * counters (interactive default). */
void sage_r3d_set_frame_seed(SageRender3D* r3d, int32_t seed);

/* Forces a sub-pixel offset (internal-resolution pixels) on frames without TAA;
 * used to build supersampled references. enabled = 0 clears it. */
void sage_r3d_set_subpixel_offset(SageRender3D* r3d, int32_t enabled, float x_px, float y_px);

/* Buffers and matrices of the current temporal state, for consumers that reuse
 * the history (e.g. SVGF reprojection of hybrid RT effects). Valid after a
 * render; texture handles are owned by the renderer. */
typedef struct SageR3dTemporalView {
    int32_t active;              /* 1 when the last frame ran the TAA resolve */
    int32_t history_valid;       /* 0 when the last frame restarted history */
    SageGpuTexture history;      /* RGBA16F output-res: rgb = resolved HDR, a = linear view depth */
    SageGpuTexture motion;       /* RGBA16F, render sub-rect: rg = prev_uv - cur_uv, b = view depth, a = 1 */
    SageGpuTexture depth;        /* D32F scene depth, render sub-rect */
    int32_t render_width, render_height; /* Rendered sub-rect of motion/depth */
    int32_t target_width, target_height; /* Allocated size of motion/depth/history */
    float view_proj[16];         /* Unjittered, this frame (graphics API convention) */
    float prev_view_proj[16];    /* Unjittered, previous frame */
    float rt_prev_view_proj[16]; /* Previous frame in sage_rt convention (GL clip, y up) */
    float jitter_uv[2];          /* Offset applied this frame, in view-uv units */
    uint32_t frame_index;
} SageR3dTemporalView;

void sage_r3d_get_temporal_view(const SageRender3D* r3d, SageR3dTemporalView* out_view);

/* Pure C reference of the TAA/TAAU resolve. Runs the same algorithm as
 * shaders/r3d_taa.frag on CPU float images; deterministic, used for golden
 * images and as the Ink path. Images are row-major RGBA float, row 0 = uv.y 0. */
typedef struct SageR3dTaaReferenceInput {
    const float* color;        /* render_w x render_h RGBA (alpha ignored) */
    const float* depth;        /* render_w x render_h raw depth in [0,1], NULL = all far plane */
    const float* motion;       /* render_w x render_h RGBA per-object motion, NULL = camera only */
    const float* history;      /* out_w x out_h RGBA previous output, NULL or !history_valid = restart */
    int32_t render_w, render_h;
    int32_t out_w, out_h;
    float reproject[16];       /* prev_view_proj * inverse(view_proj), column-major, unjittered */
    float jitter_uv[2];        /* This frame's offset in view-uv units */
    float near_plane, far_plane;
    int32_t gl_depth;          /* 1 = depth stored from [-1,1] NDC (GL), 0 = [0,1] (Vulkan) */
    int32_t history_valid;
    float exposure;            /* Post exposure; the resolve filters in a tonemapped domain (<= 0 = 1) */
    float reserved;
} SageR3dTaaReferenceInput;

/* Writes out_w x out_h RGBA (rgb = resolved color, a = linear depth): the next history. */
SageResult sage_r3d_taa_resolve_reference(const SageR3dTaaReferenceInput* in, float* out_history);

/* Column-major 4x4 helpers used by the temporal path (exposed for hosts/tests). */
int sage_mat4_inverse(const SageMat4* m, SageMat4* out);

/* =========================================================================
 * M23 Cinematic Post: Depth of Field & Per-Object Motion Blur
 *
 * Pipeline order per frame: scene HDR -> [M22 TAA resolve] -> [motion blur]
 * -> [depth of field] -> combined post pass (lens effects folded in).
 *
 * Depth of field engages only with a physical camera (f_stop > 0 and a focal
 * length); it is a single gather pass at the profile's depth_of_field tier
 * (OFF / QUARTER / HALF / FULL of the output). Samples use the signed thin-lens
 * circle of confusion, a golden-angle disc, and near/far separation: a tap
 * contributes only where its own CoC disc reaches the pixel, and background
 * taps are rejected over in-focus or near-field pixels.
 *
 * Motion blur reconstructs velocity per pixel from the M22 motion stage
 * (per-object vectors where the target covers the surface, camera reprojection
 * from depth elsewhere), takes the neighbourhood maximum per tile, and
 * integrates `shutter_angle / 360` of the frame along the vector with a
 * dithered Reeves-Hinshaw cone. It requires the temporal resolve, which owns
 * the resolved frame it blurs.
 *
 * Both references below are the specification of shaders/sage_r3d_dof.frag.s2l
 * and shaders/sage_r3d_mblur.frag.s2l: same steps in the same order, pure C99,
 * deterministic. Row 0 of every image is uv.y = 0.
 * =========================================================================*/
typedef struct SageR3dDofReferenceInput {
    const float* color;   /* src_w x src_h RGBA scene HDR */
    const float* depth;   /* src_w x src_h raw depth; NULL = far plane everywhere */
    int32_t src_w, src_h;
    int32_t dst_w, dst_h; /* pass resolution (the profile tier over the output) */
    float focus_m;        /* resolved focus distance (> 0) */
    float aperture_mm;    /* entrance pupil diameter: focal_mm / f_stop */
    float focal_mm;
    float sensor_height_mm;
    float near_plane, far_plane;
    int32_t gl_depth;     /* 1 = raw depth from GL [-1,1] NDC, 0 = Vulkan [0,1] */
    float max_radius_px;  /* CoC radius clamp at dst resolution */
} SageR3dDofReferenceInput;

/* Writes dst_w x dst_h RGBA HDR (alpha = 1). */
SageResult sage_r3d_dof_resolve_reference(const SageR3dDofReferenceInput* in, float* out_rgba);

typedef struct SageR3dMotionBlurReferenceInput {
    const float* color;  /* out_w x out_h RGBA resolved scene (alpha ignored) */
    const float* depth;  /* render_w x render_h raw depth; NULL = far plane everywhere */
    const float* motion; /* render_w x render_h RGBA: rg = prev_uv - cur_uv, b = view depth,
                          * a = 1; NULL or a < 0.5 selects camera reprojection */
    int32_t render_w, render_h;
    int32_t out_w, out_h;
    float reproj[16];    /* prev_view_proj * inverse(view_proj), column-major, unjittered */
    float near_plane, far_plane;
    int32_t gl_depth;
    float shutter_scale; /* shutter_angle / 360 in [0,1] */
    float max_blur_px;   /* blur length clamp at out resolution */
    uint32_t frame_index;
} SageR3dMotionBlurReferenceInput;

/* Writes out_w x out_h RGBA HDR (alpha = 1). */
SageResult sage_r3d_motion_blur_reference(const SageR3dMotionBlurReferenceInput* in, float* out_rgba);

/* The M22 motion target's layout, for hosts reusing it (see SageR3dTemporalView). */
float sage_r3d_motion_blur_length_px(float velocity_uv_x, float velocity_uv_y,
                                     int32_t width, int32_t height,
                                     float shutter_scale, float max_blur_px);

/* NULL disables the M20 volumetric pass and restores the direct HDR -> post path. */
void sage_r3d_set_volumetric_pass(SageRender3D* r3d,
                                  SageR3DVolumetricFn fn,
                                  void* user_data);

SageRender3DConfig sage_r3d_config_default(void);
SageCamera3D sage_r3d_camera_default(void);
SageMaterial3D sage_r3d_material_default(void);
/* Converts between unified M14 SageMaterialDesc and legacy M4 SageMaterial3D. */
SageMaterial3D sage_r3d_material_from_desc(const SageMaterialDesc* desc);
SageMaterialDesc sage_r3d_material_to_desc(const SageMaterial3D* mat, const char* name);
SageSunLight3D sage_r3d_sun_default(void);
SagePostConfig3D sage_r3d_post_default(void);

SageRender3D* sage_r3d_create(SageGpuDevice* gpu,
                              const SageRender3DConfig* config,
                              const SageRender3DShaders* shaders,
                              const SageAllocator* allocator);
void sage_r3d_destroy(SageRender3D* r3d);

SageResult sage_r3d_resize(SageRender3D* r3d, int32_t width, int32_t height);
void sage_r3d_set_depth_prepass(SageRender3D* r3d, int32_t enabled);

/* Mesh creation from SAGEMSH2 asset view or built-in procedural generators. */
SageResult sage_r3d_mesh_create_from_view(SageRender3D* r3d,
                                          const SageMeshAssetView* view,
                                          SageMesh3D* out_mesh);
SageResult sage_r3d_mesh_create_box(SageRender3D* r3d,
                                    float sx, float sy, float sz,
                                    SageMesh3D* out_mesh);
SageResult sage_r3d_mesh_create_sphere(SageRender3D* r3d,
                                       float radius,
                                       uint32_t stacks,
                                       uint32_t slices,
                                       SageMesh3D* out_mesh);
/* Y-axis cylinder centered on its local origin: radius, total height, radial segments. */
SageResult sage_r3d_mesh_create_cylinder(SageRender3D* r3d,
                                         float radius,
                                         float height,
                                         uint32_t segments,
                                         SageMesh3D* out_mesh);
SageResult sage_r3d_mesh_create_plane(SageRender3D* r3d,
                                      float width,
                                      float depth,
                                      SageMesh3D* out_mesh);
void sage_r3d_mesh_destroy(SageRender3D* r3d, SageMesh3D mesh);

/* RGBA8 texture resources for PBR BaseColor (sRGB+A) and ORM (linear) sampling. */
SageResult sage_r3d_texture_create_rgba8(SageRender3D* r3d,
                                         uint32_t width,
                                         uint32_t height,
                                         const uint8_t* rgba8_pixels,
                                         SageTexture3D* out_tex);
void sage_r3d_texture_destroy(SageRender3D* r3d, SageTexture3D tex);
/* S5 hot-reload: re-upload pixels in place, preserving the texture handle and
 * all material bindings referencing it. Dimension changes recreate the GPU
 * resource inside the same slot. */
SageResult sage_r3d_texture_update_rgba8(SageRender3D* r3d,
                                         SageTexture3D tex,
                                         uint32_t width,
                                         uint32_t height,
                                         const uint8_t* rgba8_pixels);

/* =========================================================================
 * S7 editor pick pass — opt-in triangle-ID + barycentric target for 3D
 * projection painting. Forward+ has no G-buffer, so this is a CPU ray/triangle
 * pick over meshes registered for picking. Available ONLY under
 * SAGE_BUDGET_AUTHORING / UNLIMITED; registration returns SAGE_ERR_UNSUPPORTED
 * in runtime profiles and the pass is never compiled into them.
 * =========================================================================*/
typedef struct SageR3dPickHit {
    uint32_t mesh_id;
    uint32_t triangle_id;
    float barycentric[3];   /* weights for the hit triangle's 3 vertices */
    float distance;
    float point[3];
} SageR3dPickHit;

/* Registers position-only mesh data (vertex_count * 3 floats) for picking. */
SageResult sage_r3d_pick_register_mesh(SageRender3D* r3d, uint32_t mesh_id,
                                       const float* vertices, uint32_t vertex_count,
                                       const uint32_t* indices, uint32_t index_count);
void sage_r3d_pick_clear(SageRender3D* r3d);
/* Nearest ray hit across registered pick meshes; returns 1 on hit. */
int sage_r3d_pick_ray(const SageRender3D* r3d, const float origin[3], const float dir[3],
                      float max_dist, SageR3dPickHit* out_hit);

/* =========================================================================
 * Frame Submission (Frustum Culling, Instancing, Lights, Debug Draw)
 * =========================================================================*/
void sage_r3d_begin_scene(SageRender3D* r3d,
                          const SageCamera3D* camera,
                          const SageSunLight3D* sun,
                          const SagePostConfig3D* post);

void sage_r3d_set_sky_colors(SageRender3D* r3d,
                             const float zenith_rgb[3],
                             const float horizon_rgb[3],
                             const float ground_rgb[3]);

/*
 * M5 Volumetric Sky & Atmosphere integration:
 *   - Attaches a live SageSky instance for quarter-res raymarched clouds,
 *     Hillaire-style sky, branching lightning, cloud ground shadows & fog.
 *   - sage_r3d_sun_from_sky() builds a matching SageSunLight3D (day sun or night moon).
 *   - sage_r3d_set_cloud_map_rgba8() optionally overrides the baked CloudMapA/B
 *     with a SAGETEX1 texture loaded from SAGEPAK2.
 */
void sage_r3d_set_sky(SageRender3D* r3d, const SageSky* sky);

/* Chromatic exponential fog extinction per channel (1/m). NULL restores the
 * scalar sky fog. Used by baked-world demos for Shadertoy-parity haze. */
void sage_r3d_set_fog_extinction(SageRender3D* r3d, const float extinction_per_m[3]);
/* Foliage distance crossfade band: instances dither-discard between start and
 * end metres so a far-field SDF/HLOD pass can take over without popping. */
void sage_r3d_set_foliage_fade(SageRender3D* r3d, float start_m, float end_m);
void sage_r3d_sun_from_sky(const SageSky* sky, SageSunLight3D* out_sun);
SageResult sage_r3d_set_cloud_map_rgba8(SageRender3D* r3d,
                                        const uint8_t* rgba,
                                        uint32_t width,
                                        uint32_t height);
/* Uploads an equirectangular RGBA16F HDR environment map (mipped for diffuse/specular IBL + sky dome). */
SageResult sage_r3d_set_env_map_rgba16f(SageRender3D* r3d,
                                        const uint16_t* rgba16f_pixels,
                                        uint32_t width,
                                        uint32_t height,
                                        float intensity);

/* M16: Uploads a pre-convolved SAGEIBL1 asset (diffuse irradiance + GGX prefiltered specular mips). */
SageResult sage_r3d_set_ibl(SageRender3D* r3d,
                            const SageIblAssetView* ibl_view,
                            float intensity);

/* M24: Attaches a SAGEPRB1 irradiance probe volume (borrowed; the renderer
 * uploads GPU atlases immediately, so the CPU volume may be released after the
 * call). The volume's bake reference lighting is relit against the sky/sun
 * passed to sage_r3d_begin_scene() every frame, and its L1 sun term is rotated
 * from the baked sun direction to the current one. The active quality profile's
 * probe_gi tier gates the contribution. Passing NULL clears the volume. */
SageResult sage_r3d_set_probe_volume(SageRender3D* r3d, const SageProbeVolume* volume);
void sage_r3d_clear_probe_volume(SageRender3D* r3d);

/* M24: Attaches a local reflection probe (parallax-corrected box). Uploads the
 * SAGEIBL1-style prefiltered radiance chain; the probe blends over the global
 * IBL specular lookup by its box weight. Borrowed; pass NULL to clear. */
SageResult sage_r3d_set_reflection_probe(SageRender3D* r3d,
                                         const SageReflectionProbe* probe,
                                         float intensity);
void sage_r3d_clear_reflection_probe(SageRender3D* r3d);

/* M16: Uploads the precomputed 32x32 RGBA16F GGX DFG + Kulla-Conty + Charlie sheen LUT (luts/bsdf_ggx_sheen). */
SageResult sage_r3d_set_bsdf_lut(SageRender3D* r3d,
                                 const SageTextureAssetView* lut_view);

/* M17: Uploads the 32x32 RGBA16F Pre-Integrated Burley Curvature SSS LUT (luts/bssrdf_preintegrated). */
SageResult sage_r3d_set_sss_lut(SageRender3D* r3d,
                                const SageTextureAssetView* lut_view);

/* M17: Selects or queries the active Subsurface Scattering tier (AUTO / MOBILE_ONTILE / DESKTOP_SEPARABLE). */
void sage_r3d_set_sss_tier(SageRender3D* r3d, SageSssTier tier);
SageSssTier sage_r3d_get_sss_tier(const SageRender3D* r3d);

/* M16: Binds a SageMaterialLib for sage_r3d_submit_mesh_mat() GPU table syncing. */
void sage_r3d_set_material_lib(SageRender3D* r3d, const SageMaterialLib* lib);

SageResult sage_r3d_add_point_light(SageRender3D* r3d, const SagePointLight3D* light);

/* Submits a single mesh instance (frustum-culled and batched by mesh). */
SageResult sage_r3d_submit_mesh(SageRender3D* r3d,
                                SageMesh3D mesh,
                                const SageTransform* transform,
                                const SageMaterial3D* material,
                                int32_t cast_shadow);

/*
 * M9 instanced draw group: submits `count` instances of `mesh` as ONE item
 * (union-AABB frustum culling, per-mesh batching of up to 128 instances per
 * draw). `mats` is an optional per-instance material array (NULL = one
 * material for the whole group). Keeps dense instanced foliage within the
 * per-cell prop budget. Instance records live until the next begin_scene.
 */
SageResult sage_r3d_submit_mesh_instanced(SageRender3D* r3d,
                                          SageMesh3D mesh,
                                          const SageTransform* transforms,
                                          const SageMaterial3D* mats,
                                          uint32_t count,
                                          int32_t cast_shadow);

/* M16: Submits a mesh instance using a unified M14/M15 SageMaterialHandle from the bound SageMaterialLib. */
SageResult sage_r3d_submit_mesh_mat(SageRender3D* r3d,
                                    SageMesh3D mesh,
                                    const SageTransform* transform,
                                    SageMaterialHandle mat_handle,
                                    int32_t cast_shadow);

/* =========================================================================
 * M25 Projected PBR Decals
 *
 * A decal is an oriented box that projects along its local -Y axis onto every
 * opaque, cutout or SSS surface inside it. Decals are evaluated inside the
 * forward PBR pass: each frame the renderer bins the submitted decals into a
 * view-space cluster grid (SAGE_R3D_DECAL_CLUSTERS_*), and each fragment walks
 * only its cluster's list, in ascending priority, blending albedo, tangent-space
 * normal and roughness / metallic / AO before lighting. There is no G-buffer and
 * no extra render pass. Decal art lives in one RGBA8 atlas of three pages
 * (albedo + alpha, normal, ORM) with mips and gutters.
 * =========================================================================*/

/* Receiving layers. Items take the layers set with sage_r3d_set_submit_layers();
 * a decal touches an item only when their masks intersect. */
typedef enum SageR3dLayer {
    SAGE_R3D_LAYER_WORLD = 1u << 0,     /* Static world geometry (default) */
    SAGE_R3D_LAYER_DYNAMIC = 1u << 1,   /* Props and vehicles */
    SAGE_R3D_LAYER_CHARACTER = 1u << 2, /* Characters: excluded by the default decal mask */
    SAGE_R3D_LAYER_ALL = 0xFFu
} SageR3dLayer;

/* Surface attributes a decal writes. */
typedef enum SageR3dDecalChannel {
    SAGE_R3D_DECAL_ALBEDO = 1u << 0,
    SAGE_R3D_DECAL_NORMAL = 1u << 1,    /* Needs an image with a normal page */
    SAGE_R3D_DECAL_ROUGHNESS = 1u << 2, /* ORM green, else `roughness` */
    SAGE_R3D_DECAL_METALLIC = 1u << 3,  /* ORM blue, else `metallic` */
    SAGE_R3D_DECAL_AO = 1u << 4,        /* ORM red; needs an image with an ORM page */
    SAGE_R3D_DECAL_ALL_CHANNELS = 0x1Fu
} SageR3dDecalChannel;

typedef uint32_t SageR3dDecalImage; /* Atlas region; 0 = none (solid tint) */

typedef struct SageR3dDecal {
    float position[3];       /* Box centre, world space */
    float rotation_xyzw[4];  /* Box orientation; projects along local -Y */
    float size[3];           /* Box extents: x = width, y = projection depth, z = length */
    SageR3dDecalImage image; /* 0 = untextured */
    float tint[3];           /* Linear multiplier on the albedo page (or the colour when untextured) */
    float opacity;           /* 0..1, times the albedo page's alpha */
    float roughness;         /* Used without an ORM page */
    float metallic;          /* Used without an ORM page */
    float normal_strength;   /* 0..1 weight of the normal page */
    uint32_t channels;       /* SageR3dDecalChannel bits */
    float angle_fade_start_deg; /* Surfaces tilted further than this from the decal's +Y start fading */
    float angle_fade_end_deg;   /* ... and receive nothing beyond this */
    float edge_fade;         /* 0..1 fraction of the projection depth faded at both ends */
    int32_t priority;        /* Higher draws on top; kept first when a cluster overflows */
    uint32_t layer_mask;     /* SageR3dLayer bits it may touch */
} SageR3dDecal;

/* Defaults: unit box, white tint, opacity 1, roughness 0.8, all channels, fade 60..80 deg,
 * edge fade 0.25, priority 0, layers WORLD | DYNAMIC (never characters). */
SageR3dDecal sage_r3d_decal_default(void);

/* Adds an image to the decal atlas. `albedo_rgba8` (sRGB colour + alpha) is required;
 * `normal_rgba8` (DirectX tangent normal, as material normal maps) and `orm_rgba8`
 * (AO, roughness, metallic) are optional. Returns SAGE_ERR_LIMIT when the atlas has
 * no room. Pixels are copied into the CPU atlas now and the atlas texture is re-uploaded
 * by the next render; images live until sage_r3d_decal_images_clear(). */
SageResult sage_r3d_decal_image_create_rgba8(SageRender3D* r3d,
                                             uint32_t width,
                                             uint32_t height,
                                             const uint8_t* albedo_rgba8,
                                             const uint8_t* normal_rgba8,
                                             const uint8_t* orm_rgba8,
                                             SageR3dDecalImage* out_image);
/* Same from SAGETEX1 assets; each view needs its uncompressed RGBA8 variant (mip 0 is used). */
SageResult sage_r3d_decal_image_create_from_assets(SageRender3D* r3d,
                                                   const SageTextureAssetView* albedo,
                                                   const SageTextureAssetView* normal,
                                                   const SageTextureAssetView* orm,
                                                   SageR3dDecalImage* out_image);
void sage_r3d_decal_images_clear(SageRender3D* r3d);

/* Fills a decal's surface terms from an authored material that carries
 * SAGE_MAT_FLAG_DECAL (SAGEMTL1): base_color * base_weight -> tint, opacity,
 * roughness, metallic, normal_scale -> normal_strength. Returns SAGE_ERR_ARGUMENT
 * when the flag is missing. Geometry, image, fades, priority and layers are kept. */
SageResult sage_r3d_decal_apply_material(const SageMaterialDesc* material, SageR3dDecal* io_decal);

/* Submits a decal for this frame (after sage_r3d_begin_scene). Up to SAGE_R3D_MAX_DECALS. */
SageResult sage_r3d_submit_decal(SageRender3D* r3d, const SageR3dDecal* decal);

/* Layers given to items submitted after this call (reset to WORLD by sage_r3d_begin_scene). */
void sage_r3d_set_submit_layers(SageRender3D* r3d, uint32_t layers);

/* Immediate-mode 3D debug draw (rendered with depth test inside the PBR pass). */
void sage_r3d_debug_line(SageRender3D* r3d,
                         const float a[3],
                         const float b[3],
                         const float color_rgb[3]);
void sage_r3d_debug_aabb(SageRender3D* r3d,
                         const float aabb_min[3],
                         const float aabb_max[3],
                         const float color_rgb[3]);
void sage_r3d_debug_ray(SageRender3D* r3d,
                        const float origin[3],
                        const float dir[3],
                        float length,
                        const float color_rgb[3]);
void sage_r3d_debug_grid(SageRender3D* r3d,
                         float half_extent,
                         float spacing,
                         float y_height,
                         const float color_rgb[3]);
/* Draws wireframes for all SagePhysicsBody entities in `world`. */
void sage_r3d_debug_physics_world(SageRender3D* r3d,
                                  SageWorld* world,
                                  const float dynamic_rgb[3],
                                  const float static_rgb[3]);

/*
 * Executes Shadow Pass -> Tile-Friendly HDR PBR + Debug Pass -> Single-Pass
 * Combined Post-Processing Pass. If `use_swapchain == 0`, renders to an
 * internal RGBA8 target retrievable via sage_r3d_output_texture() (zero-copy
 * GPU sampling) or sage_r3d_readback_rgba8().
 */
SageResult sage_r3d_render(SageRender3D* r3d);

/*
 * Records all Shadow/Sky/PBR/Post passes into an already-open
 * sage_gpu_frame_begin() .. sage_gpu_frame_end() block. Enables rendering
 * multiple independent SageRender3D viewports + thumbnails + host UI in a
 * single GPU submit on one shared SageGpuDevice.
 */
SageResult sage_r3d_render_in_frame(SageRender3D* r3d);

/* Zero-copy offscreen output texture & linear sampler handles (valid when use_swapchain == 0). */
SageGpuTexture sage_r3d_output_texture(const SageRender3D* r3d);
SageGpuTexture sage_r3d_hdr_texture(const SageRender3D* r3d);
SageGpuSampler sage_r3d_output_sampler(const SageRender3D* r3d);

/* Optional caller-supplied offscreen RGBA8 output target override (0 reverts to internal target). */
void sage_r3d_set_output_target(SageRender3D* r3d,
                                SageGpuTexture color_tex,
                                int32_t width,
                                int32_t height);

/* Optional explicit swapchain target override when use_swapchain == 1 (0 = primary swapchain). */
void sage_r3d_set_swapchain(SageRender3D* r3d, SageGpuSwapchain swapchain);

/*
 * Optional overlay hook invoked inside the final swapchain/output pass after
 * post-processing (e.g. for 2D sprites / HUD overlays).
 */
typedef SageResult (*SageRender3DOverlayFn)(SageGpuDevice* gpu,
                                            SageGpuRenderPass pass,
                                            int32_t width,
                                            int32_t height,
                                            void* user_data);
void sage_r3d_set_overlay_callback(SageRender3D* r3d,
                                   SageRender3DOverlayFn fn,
                                   void* user_data);

/* Reads back the final post-processed RGBA8 image when use_swapchain == 0. */
SageResult sage_r3d_readback_rgba8(SageRender3D* r3d,
                                   uint8_t* out_rgba,
                                   int32_t stride_bytes);

/* Updates VRAM residency budget & auto-adjusts asset_mgr texture mip_bias. */
void sage_r3d_update_residency(SageRender3D* r3d, SageAssetManager* asset_mgr);
void sage_r3d_get_stats(const SageRender3D* r3d, SageRender3DStats* out_stats);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_RENDER3D_H */
