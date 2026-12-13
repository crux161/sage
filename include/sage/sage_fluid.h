/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_FLUID_H
#define SAGE_FLUID_H
#include "sage_jobs.h"
#include "sage_material.h"
#include "sage_phys.h"
#include "sage_pressure.h"
#include "sage_sky.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_FLUID_ABI_VERSION 4u /* 3 = M26 diagnostics; 4 = M28 PIC/FLIP config + stats */
#define SAGE_FLUID_DIAGNOSTIC_DENSITY 1u
#define SAGE_FLUID_DIAGNOSTIC_CFL 2u
#define SAGE_FLUID_MEMORY_LIMIT (8u * 1024u * 1024u)
#define SAGE_FLUID_MAX_CAPACITY 32768u          /* PBF, VK PBF and plugin backends */
#define SAGE_FLUID_FLIP_MAX_CAPACITY (1u << 21) /* SAGE_FLUID_CPU_FLIP desktop tiers */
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
    SAGE_FLUID_VK_GAS = 6,  /* Reserved Vulkan sparse Eulerian backend. */
    SAGE_FLUID_CPU_FLIP = 7 /* M28 hybrid PIC/FLIP liquid on a staggered grid (see below). */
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
    /* M28 hybrid PIC/FLIP liquid (SAGE_FLUID_CPU_FLIP), ABI 4.
     *
     * Particles carry the liquid; a staggered MAC grid with cell size
     * 2 * spacing_m (2 particles per axis per cell when seeded at spacing_m)
     * projects their velocity each substep:
     *   1. cut-cell solid boundary: colliders are sampled at cell corners and
     *      each face gets its open (liquid-side) area fraction from those
     *      distances. A cell is SOLID when every corner is inside a collider,
     *      or when it is cut, holds no particle and its center is inside; a
     *      particle marks any other cell FLUID, so liquid in the open part of
     *      a cut cell is solved through partial faces and slides along curved
     *      or sloped colliders instead of resting on voxel steps; else AIR;
     *   2. particle-to-grid: trilinear (tent) weights scatter momentum to faces,
     *      face velocity = momentum / weight (partition of unity, so grid
     *      momentum equals particle momentum before normalization);
     *   3. extrapolate into faces without weight; save the grid velocity;
     *   4. add gravity to grid faces (the only place gravity is applied), set
     *      domain-wall faces to zero and closed faces to the collider velocity
     *      (the only place collision impulses are applied);
     *   5. pressure projection with sage_pressure: FLUID unknowns, open face
     *      fractions as face coefficients (closed faces and SOLID cells are
     *      Neumann), AIR Dirichlet p = 0 at the cell center (first-order free
     *      surface), the divergence of the open part's liquid flux plus the
     *      closed part's collider flux, optional volume-drift target;
     *   6. grid-to-particle: v = flip_blend * (v_p + (u_new - u_saved)) +
     *      (1 - flip_blend) * u_new, sampled at the particle;
     *   7. RK2 midpoint advection through the projected grid velocity, collider
     *      push-out along the distance gradient and domain clamping (position
     *      only: the grid already applied the impulse);
     *   8. mass-neutral reseeding (optional): particles in cells above twice
     *      the nominal count move to interior cells below a quarter of it.
     * Particles are never created or destroyed by the solver: total mass is
     * count * density * spacing^dimensions and changes only through emit.
     * The liquid domain is bounds_min + n * cell with n = floor(extent / cell)
     * per axis (the remainder up to bounds_max is outside the grid). Closed,
     * free-slip domain walls. Colliders are called on the calling thread, once
     * per cell corner (classification) and once per particle per substep
     * (push-out); reaction callbacks receive, once per collider per substep,
     * the pressure impulse the liquid applied to the closed part of the faces
     * that collider owns (the opposite of the impulse the projection applied
     * to the liquid there).
     * With `gpu` set, AUTO may select the VK pressure backend for large grids;
     * then call advance outside a GPU frame (sage_pressure.h). capacity may be
     * up to SAGE_FLUID_FLIP_MAX_CAPACITY. */
    float flip_blend;                          /* 0 = PIC, 1 = FLIP; default 0.95 */
    float flip_cfl;                            /* Adaptive substep travel bound in grid
                                                  cells, default 1.0 */
    SagePressureSolverKind flip_pressure_solver; /* Default AUTO; FFT is rejected (walls) */
    uint32_t flip_pressure_iterations;         /* Default 200 */
    float flip_pressure_tolerance;             /* Relative residual, default 1e-5 */
    float flip_volume_correction;              /* Volume-drift correction, [0, 1], default
                                                  0.5: each substep targets divergence
                                                  beta * (fill - 1) / dt, expanding over-full
                                                  cells and contracting under-full interior
                                                  cells (not free-surface cells). 0 = off. */
    int32_t flip_reseed;                       /* Mass-neutral reseeding, default 1 */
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
    /* M28 PIC/FLIP diagnostics (zero for other backends), ABI 4. Volume
     * estimates start from the cell fill: each particle's volume
     * (spacing^dims) scattered to cell centers with the transfer's tent
     * weights, divided by the cell volume (the fills sum to exactly
     * count * spacing^dims). The reconstructed liquid is the region where the
     * trilinear interpolation of the fill is >= 1/2 (a seeded lattice block
     * reconstructs to its geometric volume); particles spread thinner than
     * half a cell (spray, under-resolved sheets) and clumped particles both
     * shrink it. compressed_volume_m3 = sum of max(0, fill - 1) * cell volume
     * isolates the clumping part. */
    uint32_t grid_dims[3], fluid_cells;
    float grid_cell_size_m;
    double particle_mass_kg;          /* count * particle mass */
    float reconstructed_volume_m3;    /* volume inside the fill = 1/2 surface */
    float compressed_volume_m3;       /* over-full (clumped) volume, see above */
    float kinetic_energy_j;           /* 0.5 * m * sum |v|^2 over particles */
    float transfer_momentum_error;    /* |grid - particle| / sum m|v| of the last transfer */
    float divergence_l2;              /* RMS FLUID-cell divergence after projection minus the
                                         volume-correction target, 1/s */
    float pressure_residual;          /* Last solve, sage_pressure normalized residual */
    uint32_t pressure_iterations, pressure_solver, pressure_status; /* Last solve */
    uint64_t pressure_failed_solves;  /* Cumulative solves that missed the tolerance */
    uint64_t reseeded_particles;      /* Cumulative mass-neutral relocations */
    uint64_t pressure_bytes;          /* Pressure workspace held (inside allocated_bytes) */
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
