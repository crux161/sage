/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_FIELD_H
#define SAGE_FIELD_H
/* M30 portable field contract. Pure C99, SI world coordinates, x-fastest
 * interleaved components. A sparse fetch reads integer sample coordinates;
 * missing cells return zero. origin is the POSITION OF SAMPLE (0,0,0), so a
 * cell-centered field supplies domain_origin + 0.5*spacing. No hidden allocation.
 * Same-backend seeded runs repeat; cross-device floats have declared tolerances.
 */
#include "sage_platform.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_FIELD_ABI_VERSION 1u
#define SAGE_FIELD_SETTINGS_BYTES 56u

typedef enum SageFieldInterpolation {
    SAGE_FIELD_TRILINEAR = 0,
    SAGE_FIELD_TRICUBIC_LIMITED = 1 /* tensor Catmull-Rom, clamped to central 8 taps */
} SageFieldInterpolation;
typedef enum SageFieldBoundary {
    SAGE_FIELD_ZERO = 0,
    SAGE_FIELD_CLAMP = 1,
    SAGE_FIELD_PERIODIC = 2
} SageFieldBoundary;
typedef enum SageFieldRecipe {
    SAGE_FIELD_VALUE_WORLEY_V1 = 1, /* legacy sky bake, unchanged */
    SAGE_FIELD_GRADIENT_PERLIN_V2 = 2
} SageFieldRecipe;
typedef struct SageFieldQuality {
    uint32_t abi_version;
    SageFieldInterpolation interpolation;
    SageFieldRecipe recipe;
    uint32_t seed;
    float collision_error_voxels;
    uint64_t memory_budget_bytes;
    float noise_amplitude;    /* velocity coefficient, m/s; 0 disables injection */
    float noise_scale_m;      /* potential spatial wavelength scale */
    float noise_time_scale_s; /* phase evolution time scale */
    uint32_t noise_period;    /* periodic lattice length, 0 = unbounded hash */
} SageFieldQuality;
typedef float (*SageFieldFetchFn)(void *context, int32_t x, int32_t y, int32_t z,
                                  uint32_t component);
typedef struct SageFieldView {
    uint32_t dims[3], components; /* dims 1..4096; components 1..4 */
    float origin[3], spacing[3];
    const float *data; /* either dense data or fetch is required */
    SageFieldFetchFn fetch;
    void *context;
    SageFieldBoundary boundary;
} SageFieldView;
SageFieldQuality sage_field_quality_default(void);
SageResult sage_field_quality_validate(const SageFieldQuality *quality);
/* Wire SAGEFLD1, explicit LE integers/binary32; no native padding or pointers.
 * Records interpolation, recipe/seed, scales/amplitude and budgets for replay. */
SageResult sage_field_settings_write(const SageFieldQuality *, void *bytes, size_t size);
SageResult sage_field_settings_read(const void *bytes, size_t size, SageFieldQuality *out);
uint32_t sage_field_halo_radius(SageFieldInterpolation interpolation);
SageResult sage_field_view_validate(const SageFieldView *view);
/* out has components floats; gradient (optional) has components*3 world-space
 * derivatives. Limiter activation sets that sample's derivative to zero.
 * nonnegative also clamps the result to >=0 for transported density/Kelvin. */
SageResult sage_field_sample(const SageFieldView *, const float world_position[3],
                             SageFieldInterpolation, int32_t nonnegative, float *out,
                             float *gradient);
/* Copies a brick INCLUDING its radius-1/2 halo from the global field; holes
 * and domain boundaries use the same fetch as sampling. Caller owns storage.
 * start is the global sample index of the first interior sample. */
size_t sage_field_halo_floats(const uint32_t dims[3], uint32_t radius, uint32_t components);
SageResult sage_field_build_halo(const SageFieldView *, const int32_t start[3],
                                 const uint32_t dims[3], uint32_t radius, float *storage,
                                 size_t floats, SageFieldView *out);
/* Seeded 12-gradient Perlin with quintic fade and analytic smooth derivatives.
 * p is in lattice units. Period wraps gradient hashes, never the local offsets. */
SageResult sage_field_perlin(uint32_t seed, uint32_t period, const float p[3], float *value,
                             float derivative[3]);
SageResult sage_field_vector_potential(const SageFieldQuality *, const float position[3],
                                       float seconds, float out[3]);
SageResult sage_field_curl_noise(const SageFieldQuality *, const float position[3], float seconds,
                                 float velocity[3]);
/* Compatible discrete curl of edge-centered potential -> M26 MAC faces.
 * u/v/w lengths/layout are exactly SageFlowView. A periodic domain must span
 * an integer number of lattice periods for seam compatibility. No obstacles
 * are imposed here; shaping requires the projection helper below. */
SageResult sage_field_curl_mac(const uint32_t dims[3], float dx, const SageFieldQuality *,
                               float seconds, float *u, float *v, float *w);
struct SageFlowGrid;
/* M26 keeps its specialized legacy MAC trilinear taps by default. Cubic uses
 * the shared sampler with identical solid/periodic ghost semantics. */
SageResult sage_flow_set_field_quality(struct SageFlowGrid *, const SageFieldQuality *);
SageResult sage_flow_get_field_quality(const struct SageFlowGrid *, SageFieldQuality *);
typedef struct SageFieldProjectionReport {
    float divergence_before, divergence_after;
    int32_t converged;
} SageFieldProjectionReport;
/* Adds gain*curl to a flow, enforces walls/solids and optionally projects with
 * M27. Failed solves restore the prior velocities and return an error. This
 * artistic injection is separate from vorticity confinement / physical forces. */
SageResult sage_flow_inject_curl_noise(struct SageFlowGrid *, const SageFieldQuality *,
                                       float seconds, float gain, int32_t project,
                                       SageFieldProjectionReport *out);
struct SageFluidWorld;
struct SageFluidParticle;
/* Copies a bounded particle batch and adds analytic curl velocity before the
 * normal M20 emitter append. The liquid's next projection handles obstacles. */
SageResult sage_fluid_emit_curl(struct SageFluidWorld *, const struct SageFluidParticle *,
                                uint32_t count, const SageFieldQuality *, float seconds);
SageResult sage_fluid_gas_set_field_quality(struct SageFluidWorld *, const SageFieldQuality *);
SageResult sage_fluid_gas_get_field_quality(const struct SageFluidWorld *, SageFieldQuality *);
struct SageVolumePlayer;
SageResult sage_volume_set_field_quality(struct SageVolumePlayer *, const SageFieldQuality *);
SageResult sage_volume_get_field_quality(const struct SageVolumePlayer *, SageFieldQuality *);
struct SageR3dQualityProfile;
/* M21 KUMO/desktop retain trilinear; cinematic/authoring opt into limited
 * cubic. Legacy noise remains the default for all presets until authored. */
SageResult sage_r3d_field_quality(const struct SageR3dQualityProfile *, SageFieldQuality *);
#ifdef __cplusplus
}
#endif
#endif
