/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M24 Indirect Lighting: Baked Probe GI & Local Reflection Probes.
 *
 * Pure C99, KUMO/relibc safe:
 *   - `SAGEPRB1` irradiance probe volumes: L1 spherical-harmonic radiance split
 *     into sky-visibility, sun-bounce and static (emissive) terms, so sage_sky's
 *     current time of day relights the bake at runtime instead of baking a fixed
 *     time; per-probe validity plus an octahedral radial-depth map (mean and
 *     mean^2 per texel) reject light leaking through walls.
 *   - Offline bake through the sage_rt CPU reference and any registered
 *     `SageRayTracer` (Vulkan Compute SW-RT, `VK_KHR_ray_query`, Metal 3) by
 *     rendering six cube faces per probe with a multi-SPP path tracer and
 *     projecting radiance / sky-only / emitter-only passes onto L1 SH.
 *   - Local reflection probes: box-projected, SAGEIBL1-style convolved
 *     irradiance + GGX prefiltered radiance mips with parallax correction.
 *   - Deterministic serialization into SAGEPAK2 virtual/physical pages and
 *     runtime evaluation shared by the CPU Ink path and tests.
 *
 * The GPU sampling path lives in `sage_render3d` (`sage_r3d_set_probe_volume`
 * / `sage_r3d_set_reflection_probe`) and is byte-compatible with this module.
 */
#ifndef SAGE_PROBE_H
#define SAGE_PROBE_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_platform.h"
#include "sage_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_PRBE1_MAGIC "SAGEPRB1"
#define SAGE_PRBE1_VERSION 1u
#define SAGE_PROBE_SH_SPECIES 3u /* sky visibility, sun bounce, static/emissive */
#define SAGE_PROBE_SH_COEFFS 4u  /* L1: DC + x/y/z */
#define SAGE_PROBE_OCT_DEFAULT 8u
#define SAGE_PROBE_OCT_MAX 16u
#define SAGE_PROBE_MAX_REFLECTIONS 4u

typedef enum SageProbeSpecies {
    SAGE_PROBE_SPECIES_SKY = 0,    /* radiance arriving from the sky only */
    SAGE_PROBE_SPECIES_SUN = 1,    /* direct sun + sun-bounced paths */
    SAGE_PROBE_SPECIES_STATIC = 2  /* emissive geometry (independent of sky/sun) */
} SageProbeSpecies;

/* L1 spherical-harmonic helpers: orthonormal real basis
 *   Y00 = 0.28209479, Y1m = 0.48860251 * (y, z, x). Radiance coefficients are
 * stored raw (integral of L * Y); `*_irradiance_l1` applies the clamped-cosine
 * convolution A0 = pi, A1 = 2pi/3 used by the GPU shader. */
#define SAGE_PROBE_SH_Y00 0.28209479177387814f
#define SAGE_PROBE_SH_Y1 0.48860251190291992f
#define SAGE_PROBE_SH_E0 0.88622692545275801f /* pi * Y00 */
#define SAGE_PROBE_SH_E1 1.02332670787276700f /* (2pi/3) * Y1 */

void sage_probe_sh_eval_l1(const float coeffs[4][3], const float dir[3], float out_rgb[3]);
void sage_probe_sh_irradiance_l1(const float coeffs[4][3], const float normal[3], float out_rgb[3]);
/* Rotates L1 radiance coefficients from `baked_dir` to `current_dir` (shortest
 * arc). Only the directional (l=1) terms rotate; the DC term is unchanged. */
void sage_probe_sh_rotate_l1(const float coeffs[4][3],
                             const float baked_dir[3],
                             const float current_dir[3],
                             float out_coeffs[4][3]);
/* GLSL OctEncode (d.z >= 0 branch): unit direction -> [0,1]^2. */
void sage_probe_oct_encode(const float dir[3], float out_uv[2]);
/* Inverse of sage_probe_oct_encode; returns a unit direction. */
void sage_probe_oct_decode(float u, float v, float out_dir[3]);

/* =========================================================================
 * SAGEPRB1 Probe Volume Data Model
 * =========================================================================*/
typedef struct SageProbeReflectionRecord {
    float box_min[3];
    float box_max[3];
    float capture_position[3];
    float intensity;
    uint32_t irr_width;
    uint32_t irr_height;
    uint32_t irr_offset; /* Physical byte offset of RGBA16F irradiance */
    uint32_t irr_size;
    uint32_t rad_width;
    uint32_t rad_height;
    uint32_t rad_mip_count;
    uint32_t rad_offset; /* Physical byte offset of the mip chain */
    uint32_t rad_size;
    uint32_t reserved[4];
    SageIblMipDesc rad_mips[SAGE_IBL1_MAX_MIPS]; /* data_offset relative to rad_offset */
} SageProbeReflectionRecord;

typedef struct SageProbeRecord {
    uint32_t flags; /* 1 = valid */
    float sky_visibility; /* fraction of sky directions unoccluded (diagnostic) */
    float reserved[2];
} SageProbeRecord;

typedef struct SageProbeVolumeHeader {
    char magic[8]; /* "SAGEPRB1" */
    uint32_t version;
    uint32_t flags;
    uint32_t dim_x;
    uint32_t dim_y;
    uint32_t dim_z;
    float origin[3];  /* world-space position of probe (0,0,0) */
    float spacing[3]; /* per-axis probe spacing in meters */
    uint32_t oct_depth; /* square octahedral depth resolution (8 or 16) */
    uint32_t probe_count;
    uint32_t valid_count;
    uint32_t reflection_count;
    uint32_t record_offset;   /* Virtual offset of SageProbeRecord[probe_count] */
    uint32_t sh_stride;       /* Bytes per probe in the physical SH array */
    uint32_t depth_stride;    /* Bytes per probe in the physical depth array */
    uint32_t sh_data_offset;  /* Physical offset of the SH array */
    uint32_t depth_data_offset; /* Physical offset of the octahedral depth array */
    uint32_t reflection_offset; /* Physical offset of reflection records (0 = none) */
    /* Bake reference lighting. The runtime scales the sky/sun terms by the
     * ratio of current lighting to these values and rotates the L1 sun vector
     * from bake_sun_direction to the current sun direction. */
    float bake_sky_zenith[3];
    float bake_sky_horizon[3];
    float bake_sun_direction[3]; /* Unit direction TOWARD the sun */
    float bake_sun_color[3];     /* Includes the bake sun intensity */
    float bake_sun_intensity;
    uint32_t reserved[4];
} SageProbeVolumeHeader;

#ifndef SAGE_PROBE_TYPES_DEFINED
#define SAGE_PROBE_TYPES_DEFINED
typedef struct SageProbeVolume SageProbeVolume;
typedef struct SageReflectionProbe SageReflectionProbe;
#endif

struct SageReflectionProbe {
    SageAllocator allocator; /* Owns irr_rgba16f / rad_data */
    float box_min[3];
    float box_max[3];
    float capture_position[3];
    float intensity; /* Runtime multiplier on the captured radiance */
    uint32_t irr_width;
    uint32_t irr_height;
    uint16_t* irr_rgba16f; /* Flat RGBA16F irradiance (owned) */
    size_t irr_bytes;
    uint32_t rad_width;
    uint32_t rad_height;
    uint32_t rad_mip_count;
    SageIblMipDesc rad_mips[SAGE_IBL1_MAX_MIPS];
    uint8_t* rad_data; /* Flat RGBA16F mip chain (owned, offsets from rad_mips) */
    size_t rad_bytes;
};

struct SageProbeVolume {
    SageAllocator allocator;
    SageProbeVolumeHeader header;
    SageProbeRecord* records;   /* probe_count entries (owned) */
    float* sh;                  /* probe_count * 3 * 4 * 3 radiance SH (owned) */
    float* depth;               /* probe_count * oct*oct * 2 (mean, mean^2) (owned) */
    uint32_t reflection_count;
    SageReflectionProbe* reflections; /* reflection_count entries (owned) */
};

/* Creates an empty, zeroed volume with a grid of `dim_x * dim_y * dim_z`. */
SageResult sage_probe_volume_create(uint32_t dim_x,
                                    uint32_t dim_y,
                                    uint32_t dim_z,
                                    uint32_t oct_depth,
                                    const float origin[3],
                                    const float spacing[3],
                                    const SageAllocator* allocator,
                                    SageProbeVolume** out_volume);
void sage_probe_volume_destroy(SageProbeVolume* volume);

/* Writes one probe's L1 coefficients (radiance SH per species), octahedral
 * radial-depth samples (mean, mean^2 interleaved) and validity flag. */
SageResult sage_probe_volume_set_probe(SageProbeVolume* volume,
                                       uint32_t x,
                                       uint32_t y,
                                       uint32_t z,
                                       const float sky_sh[4][3],
                                       const float sun_sh[4][3],
                                       const float static_sh[4][3],
                                       const float* oct_depth_mean_var,
                                       int32_t valid,
                                       float sky_visibility);
SageResult sage_probe_volume_set_lighting_reference(SageProbeVolume* volume,
                                                    const float sky_zenith[3],
                                                    const float sky_horizon[3],
                                                    const float sun_direction[3],
                                                    const float sun_color[3],
                                                    float sun_intensity);

/* Borrowed accessors (NULL-safe). */
const SageProbeVolumeHeader* sage_probe_volume_header(const SageProbeVolume* volume);
uint32_t sage_probe_volume_probe_count(const SageProbeVolume* volume);
uint32_t sage_probe_volume_valid_count(const SageProbeVolume* volume);
const float* sage_probe_volume_sh(const SageProbeVolume* volume);
const float* sage_probe_volume_depth(const SageProbeVolume* volume);

/* =========================================================================
 * Runtime Evaluation (CPU reference / Ink / tests; matches the GPU shader)
 * =========================================================================*/
typedef struct SageProbeIrradiance {
    float sky[3];    /* Sky-visibility term, scaled to the requested sky */
    float sun[3];    /* Sun-bounce term, scaled + rotated to the requested sun */
    float static_term[3]; /* Emissive term (unscaled) */
    float total[3];  /* sky + sun + static */
} SageProbeIrradiance;

/* Evaluates the volume at a world position/normal with trilinear probe
 * weights, per-probe validity and octahedral radial-depth visibility. The bake
 * reference lighting is applied as-is (no runtime relight). Returns
 * SAGE_ERR_NOT_FOUND when no probe covers the position. */
SageResult sage_probe_volume_sample(const SageProbeVolume* volume,
                                    const float pos[3],
                                    const float normal[3],
                                    SageProbeIrradiance* out_irr);

/* Same, but scales the sky/sun terms by the requested lighting relative to the
 * bake reference and rotates the L1 sun term from the baked to the current sun
 * direction. `sun_color` excludes intensity; `sun_intensity` multiplies it. */
SageResult sage_probe_volume_sample_relit(const SageProbeVolume* volume,
                                          const float pos[3],
                                          const float normal[3],
                                          const float sun_direction[3],
                                          const float sun_color[3],
                                          float sun_intensity,
                                          const float sky_zenith[3],
                                          const float sky_horizon[3],
                                          SageProbeIrradiance* out_irr);

/* Per-probe octahedral radial-depth visibility for direction `dir` from probe
 * position to `pos` (DDGI Chebyshev weight in [0,1]). */
float sage_probe_volume_visibility(const SageProbeVolume* volume,
                                   uint32_t probe_index,
                                   const float pos[3],
                                   const float dir[3]);

/* =========================================================================
 * Reflection Probes (parallax-corrected SAGEIBL1-style box probes)
 * =========================================================================*/
/* Samples the prefiltered radiance chain. `camera_pos` and `reflect_dir` are
 * used to box-project the lookup: the ray from the camera along the reflection
 * direction is intersected with the probe box and re-projected from the
 * capture position, giving correct parallax inside the box. */
SageResult sage_reflection_probe_sample(const SageReflectionProbe* probe,
                                        const float camera_pos[3],
                                        const float reflect_dir[3],
                                        float roughness,
                                        float out_rgb[3]);
int32_t sage_reflection_probe_contains(const SageReflectionProbe* probe, const float pos[3]);
float sage_reflection_probe_box_weight(const SageReflectionProbe* probe,
                                       const float pos[3],
                                       float fade_meters);
/* Embeds a copy of `probe` in `volume` (replacing the slot if full). */
SageResult sage_probe_volume_add_reflection(SageProbeVolume* volume,
                                            const SageReflectionProbe* probe);
void sage_reflection_probe_free(SageReflectionProbe* probe);

/* =========================================================================
 * SAGEPRB1 Serialization (virtual header/records + physical payload)
 * =========================================================================*/
SageResult sage_probe_volume_serialize(const SageProbeVolume* volume,
                                       const SageAllocator* allocator,
                                       uint8_t** out_virtual,
                                       size_t* out_virtual_size,
                                       uint8_t** out_physical,
                                       size_t* out_physical_size);
SageResult sage_probe_volume_deserialize(const uint8_t* virtual_bytes,
                                         size_t virtual_size,
                                         const uint8_t* physical_bytes,
                                         size_t physical_size,
                                         const SageAllocator* allocator,
                                         SageProbeVolume** out_volume);
SageResult sage_probe_volume_from_asset(const SageProbeAssetView* view,
                                        const SageAllocator* allocator,
                                        SageProbeVolume** out_volume);

/* =========================================================================
 * Offline Bake (six cube faces per probe through the sage_rt tracer)
 *
 * Radiance is decomposed by running three linear light passes per face:
 *   full      = sky + sun + emissive
 *   sky-only  = sky + emissive            (sun_color = 0)
 *   emitter   = emissive only             (sky and sun black)
 * so sun = full - sky-only, sky visibility = sky-only - emitter, static =
 * emitter. Because the path tracer is linear in light transport, subtraction
 * is exact up to floating point and keeps the three terms independently
 * re-lightable at runtime.
 * =========================================================================*/
typedef struct SageProbeBakeConfig {
    uint32_t struct_version; /* SAGE_PRBE1_VERSION */
    float bounds_min[3];
    float bounds_max[3];
    uint32_t dim_x;
    uint32_t dim_y;
    uint32_t dim_z;
    uint32_t oct_depth;         /* 0 = 8, max 16 */
    uint32_t face_resolution;   /* 0 = 8 texels per cube face */
    uint32_t samples_per_pixel; /* 0 = 32 path samples per face texel */
    uint32_t max_bounces;       /* 0 = 4 bounces */
    uint32_t depth_rays;        /* 0 = 4 jittered rays per octahedral texel */
    float sky_zenith[3];        /* Bake reference sky */
    float sky_horizon[3];
    float sun_direction[3];     /* Direction toward the sun (normalized) */
    float sun_color[3];
    float sun_intensity;        /* 0 = 1 */
    float probe_clearance;      /* 0 = min spacing * 0.25 (solid-interior rejection) */
    uint32_t flags;             /* SAGE_PROBE_BAKE_* */
    uint32_t reserved[6];
} SageProbeBakeConfig;

#define SAGE_PROBE_BAKE_SKIP_INVALID    (1u << 0) /* Leave invalid probes zeroed (default on) */
#define SAGE_PROBE_BAKE_EMITTERS_ONLY   (1u << 1) /* Skip sky/sun passes (emissive debugging) */

typedef struct SageProbeBakeStats {
    uint32_t probes_total;
    uint32_t probes_valid;
    uint32_t probes_rejected;
    uint64_t face_rays;   /* texels * spp traced across full + sky-only + emitter passes */
    uint64_t depth_rays;
    uint32_t max_bounces;
    double bake_ms;
} SageProbeBakeStats;

SageProbeBakeConfig sage_probe_bake_config_default(void);

/* CPU reference bake (Tier 0): creates an internal CPU_REF SageRayTracer. */
SageResult sage_probe_bake_volume(const SageRtScene* scene,
                                  const SageProbeBakeConfig* config,
                                  const SageAllocator* allocator,
                                  SageProbeVolume** out_volume,
                                  SageProbeBakeStats* out_stats);

/* Bake through an existing `SageRayTracer` (Vulkan Compute SW-RT, HW
 * ray-query, Metal 3 CUDA...). The tracer must have been created with
 * width = height = config->face_resolution (its interchange buffers are sized
 * at creation); the bake traces that square face size through trace_frame. */
SageResult sage_probe_bake_volume_traced(const SageRtScene* scene,
                                         SageRayTracer* tracer,
                                         const SageProbeBakeConfig* config,
                                         const SageAllocator* allocator,
                                         SageProbeVolume** out_volume,
                                         SageProbeBakeStats* out_stats);

/* Bakes a local reflection probe at `capture_pos` inside the box: traces the
 * cube faces, resamples to equirectangular HDR, then convolves through the M16
 * SAGEIBL1 baker. CPU reference path. */
SageResult sage_reflection_probe_bake(const SageRtScene* scene,
                                      const SageProbeBakeConfig* config,
                                      const float box_min[3],
                                      const float box_max[3],
                                      const float capture_pos[3],
                                      uint32_t equirect_width,
                                      uint32_t equirect_height,
                                      const SageAllocator* allocator,
                                      SageReflectionProbe* out_probe,
                                      SageProbeBakeStats* out_stats);

/* =========================================================================
 * Dynamic (DDGI-style) Probe Update
 *
 * Re-renders a bounded number of probes per frame through the same
 * SageRayTracer plug-in interface (`sage_rt_hw` registers the hardware
 * backends). Static bakes stay valid; dynamic updates overwrite sky/sun/static
 * SH and octahedral depth in place. Off in the KUMO_G610 preset.
 * =========================================================================*/
typedef struct SageProbeDynamic {
    SageProbeVolume* volume; /* Borrowed; owned by the caller */
    SageRayTracer* tracer;   /* Borrowed; created by the host */
    const SageRtScene* scene;
    SageProbeBakeConfig config;
    uint32_t cursor;
    uint32_t probes_updated;
    uint32_t frames;
} SageProbeDynamic;

SageResult sage_probe_dynamic_init(SageProbeDynamic* dyn,
                                   SageProbeVolume* volume,
                                   SageRayTracer* tracer,
                                   const SageRtScene* scene,
                                   const SageProbeBakeConfig* config);
/* Updates up to `probes_per_frame` probes round-robin. Returns the number of
 * probes updated. Deterministic for a given start cursor and tracer. */
uint32_t sage_probe_dynamic_update(SageProbeDynamic* dyn, uint32_t probes_per_frame);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PROBE_H */
