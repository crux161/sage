/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_FLUID_H
#define SAGE_FLUID_H
#include "sage_jobs.h"
#include "sage_material.h"
#include "sage_phys.h"
#include "sage_sky.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_FLUID_ABI_VERSION 3u /* 3 = M26 diagnostics: adaptive substepping + PBF stats */
#define SAGE_FLUID_DIAGNOSTIC_DENSITY 1u
#define SAGE_FLUID_DIAGNOSTIC_CFL 2u
#define SAGE_FLUID_MEMORY_LIMIT (8u * 1024u * 1024u)
typedef enum SageFluidTier {
    SAGE_FLUID_TIER_LOW = 1,
    SAGE_FLUID_TIER_GAMEPLAY = 2,
    SAGE_FLUID_TIER_CINEMATIC = 3
} SageFluidTier;
typedef enum SageFluidBackend {
    SAGE_FLUID_CPU_PBF = 1,
    SAGE_FLUID_VK_PBF = 2,
    SAGE_FLUID_SPLISHSPLASH = 3,
    SAGE_FLUID_NVFLOW = 4,  /* Reserved external NvFlow adapter (plugin registration). */
    SAGE_FLUID_CPU_GAS = 5, /* Portable sparse Eulerian smoke/fire, CPU + sage_jobs. */
    SAGE_FLUID_VK_GAS = 6   /* Reserved Vulkan sparse Eulerian backend. */
} SageFluidBackend;
/* Independent extension: SAGEMTL1 v1 and SageMaterialDesc remain unchanged. */
typedef struct SageFluidMaterialExt {
    float dynamic_viscosity_pas, surface_tension_npm, emission_temp_k;
} SageFluidMaterialExt;
typedef struct SageFluidParticle {
    float position[3], density;
    float velocity[3], temperature_k;
} SageFluidParticle;
/* Callbacks execute on the calling thread. distance is signed metres, negative
 * inside solid, gradient is outward. The callback/context remain borrowed.
 * reaction receives the opposite impulse from particle contact, in N s. */
typedef float (*SageFluidDistanceFn)(void *context, const float position[3], float normal[3],
                                     float velocity[3]);
typedef void (*SageFluidReactionFn)(void *context, const float position[3], const float impulse[3]);
typedef struct SageFluidCollider {
    void *context;
    SageFluidDistanceFn distance;
    SageFluidReactionFn reaction;
} SageFluidCollider;
/* Borrowed M19 mesh SDF with rigid pose, uniform scale and surface velocity. */
typedef struct SageFluidSdfCollider {
    const SagePhysMeshSdf *sdf;
    float translation[3], scale, velocity[3];
    /* Unit quaternion xyzw. All zero means identity for zero initialization. */
    float rotation[4], angular_velocity[3];
} SageFluidSdfCollider;
float sage_fluid_mesh_distance(void *context, const float position[3], float normal[3],
                               float velocity[3]);
typedef struct SageFluidConfig {
    SageFluidBackend backend;
    uint32_t capacity, dimensions, iterations, max_substeps;
    uint64_t memory_budget_bytes; /* Host storage; excludes borrowed jobs/colliders. GPU buffers
                                     have a separate 8 MiB ceiling. */
    float spacing_m, fixed_dt, gravity[3], bounds_min[3], bounds_max[3];
    float contact_friction; /* Tangential velocity damping, [0, 1]. */
    SageMaterialDesc material;
    SageFluidMaterialExt properties;
    SageJobPool *jobs;
    SageGpuDevice *gpu;              /* Borrowed Vulkan device for SAGE_FLUID_VK_PBF. */
    uint32_t gpu_sdf_voxel_capacity; /* Shared collider upload capacity, default 512000. */
    /* Sparse Eulerian gas tuning (SAGE_FLUID_CPU_GAS). Zero gas_dimensions derives
     * the grid from bounds and spacing_m (each edge clamped to 8..64 cells).
     * Field placement (M26 contract): the gas backend is COLLOCATED - velocity,
     * density and temperature live at cell centers on an 8^3 block-masked grid,
     * with a Jacobi pressure projection. It is documented as collocated and is
     * not relabeled staggered; `sage_flow` is the staggered MAC reference the
     * M26 physical fixtures measure. */
    uint32_t gas_dimensions[3];
    float gas_ambient_temperature_k;   /* Default 293.15 K. */
    float gas_buoyancy;                /* Temperature forcing scale, default 1.0. */
    float gas_vorticity;               /* Vorticity confinement strength, default 0.6. */
    float gas_dissipation_per_second;  /* Density half-life forcing, default 0.35. */
    float gas_emission_density;        /* Emitter source rate, default 8.0 /s. */
    float gas_emitter_radius_m;        /* Gaussian emitter radius, default 0.25 m. */
    /* M26: bounded adaptive substepping for particle backends. 1 (default) splits
     * each fixed step internally so fast particles travel <= 0.8 * spacing per
     * substep, within max_substeps; 0 keeps the legacy fixed-dt deterministic
     * path where only the per-particle speed clamp bounds travel. */
    int32_t adaptive_substeps;
} SageFluidConfig;
typedef struct SageFluidStats {
    SageFluidBackend backend;
    uint32_t particle_count, last_substeps;
    uint64_t allocated_bytes, gpu_bytes, steps;
    uint64_t cfl_limited_particles; /* Cumulative speed safety clamps; lower fixed_dt if nonzero. */
    double dropped_seconds;
    float max_density_error;
    uint32_t
        diagnostics; /* Bitmask: zero means diagnostic counters are unavailable, not error-free. */
    /* Gas diagnostics (zero for particle backends). */
    uint32_t active_blocks, active_cells;
    float max_temperature_k, max_speed_mps;
    /* M26 PBF diagnostics (zero for gas backends). Density errors are
     * |density/rest - 1| percentiles over the last solved step; the momentum
     * exchange is the cumulative impulse the solver applied to colliders (N s). */
    float density_error_p50, density_error_p95, density_error_max; /* |err| percentiles/max */
    float displaced_volume_m3;        /* count * spacing^dimensions */
    float momentum_exchange_ns[3];
    uint64_t substeps_total;          /* Cumulative physics substeps (adaptive or fixed) */
    uint64_t substep_limit_hits;      /* Advances where the bound clamped the substep count */
    double clamped_interval_seconds;  /* Time simulated under the per-particle speed clamp */
} SageFluidStats;
typedef struct SageFluidGasInfo {
    uint32_t dimensions[3], active_blocks;
    uint64_t steps;
    float origin[3], voxel_size_m[3], ambient_temperature_k;
} SageFluidGasInfo;
typedef struct SageFluidGasSample {
    float velocity[3], density, temperature_k;
} SageFluidGasSample;
typedef struct SageFluidWorld SageFluidWorld;
/* Register plugins at startup, before creating worlds. Vtables are copied;
 * plugin code must remain loaded until all worlds are destroyed. No fallback
 * is performed for an explicitly requested unavailable backend. */
typedef struct SageFluidOps {
    uint32_t abi_version, struct_size;
    SageFluidBackend backend;
    void *(*create)(const SageFluidConfig *, const SageAllocator *);
    void (*destroy)(void *);
    SageResult (*emit)(void *, const SageFluidParticle *, uint32_t);
    SageResult (*advance)(void *, float, const SageWeatherState *, const SageFluidCollider *,
                          uint32_t);
    const SageFluidParticle *(*particles)(const void *, uint32_t *);
    void (*stats)(const void *, SageFluidStats *);
    SageGpuBuffer (*gpu_particles)(const void *); /* Optional zero-readback particle buffer. */
    SageResult (*readback)(const void *, SageFluidParticle *, uint32_t capacity);
    /* Optional sparse Eulerian gas access. Gas backends implement all three;
     * particle backends leave them NULL and the public wrappers return
     * SAGE_ERR_NOT_FOUND. gas_copy writes interleaved {density, temperature_k}
     * pairs in x-fastest cell order and requires cell_count >= dims product. */
    SageResult (*gas_info)(const void *, SageFluidGasInfo *);
    SageResult (*gas_sample)(const void *, const float position[3], SageFluidGasSample *);
    SageResult (*gas_copy)(const void *, float *density_temperature, size_t cell_count);
} SageFluidOps;
SageResult sage_fluid_register_backend(const SageFluidOps *ops);
int32_t sage_fluid_backend_available(SageFluidBackend backend);
/* 1 when the backend exposes sparse gas sampling/copy (not PBF-family backends). */
int32_t sage_fluid_backend_has_gas(SageFluidBackend backend);
SageFluidConfig sage_fluid_config_default(void);
SageFluidWorld *sage_fluid_create(const SageFluidConfig *config, const SageAllocator *allocator);
void sage_fluid_destroy(SageFluidWorld *world);
/* Atomic batch append; full or invalid batch leaves the solver unchanged. */
SageResult sage_fluid_emit(SageFluidWorld *world, const SageFluidParticle *particles,
                           uint32_t count);
/* Fixed-step accumulation, with at most max_substeps per call. Excess whole
 * steps are dropped and reported. The portable solver bounds particle travel
 * to 0.8*spacing per substep (reported by cfl_limited_particles). */
SageResult sage_fluid_advance(SageFluidWorld *world, float dt, const SageWeatherState *weather,
                              const SageFluidCollider *colliders, uint32_t count);
const SageFluidParticle *sage_fluid_particles(const SageFluidWorld *world, uint32_t *count);
/* Read-only copy of the creation config (spacing, bounds, backend, ...). */
SageResult sage_fluid_world_config(const SageFluidWorld *world, SageFluidConfig *out_config);
void sage_fluid_stats(const SageFluidWorld *world, SageFluidStats *stats);
/* Vulkan advance records into the caller's active frame, outside render passes.
 * Call advance once per frame when collider poses vary.
 * Emit/collider uploads require the preceding GPU work to have completed.
 * GPU colliders must use sage_fluid_mesh_distance and have no reaction callback.
 * Their SDFs stay immutable while bound; pose/velocities may change per frame.
 * particles() returns NULL for GPU worlds but still writes their live count. */
SageGpuBuffer sage_fluid_gpu_particles(const SageFluidWorld *world);
/* Sparse gas grid metadata and trilinear world-space sample. */
SageResult sage_fluid_gas_info(const SageFluidWorld *world, SageFluidGasInfo *info);
SageResult sage_fluid_gas_sample(const SageFluidWorld *world, const float world_position[3],
                                 SageFluidGasSample *out_sample);
/* Dense diagnostic/rendering copy of the current gas grid: interleaved
 * {density, temperature_k} per cell, x-fastest. */
SageResult sage_fluid_gas_copy(const SageFluidWorld *world, float *density_temperature,
                               size_t cell_count);
/* Explicit diagnostic copy: call after frame_end, never while recording. */
SageResult sage_fluid_readback(const SageFluidWorld *world, SageFluidParticle *out,
                               uint32_t capacity);
#ifdef __cplusplus
}
#endif
#endif
