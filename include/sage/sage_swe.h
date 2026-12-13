/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_SWE_H
#define SAGE_SWE_H
/* M29: depth-integrated shallow water, SI units, +Y up, horizontal X/Z.
 * Finite volumes with minmod free-surface/velocity reconstruction, HLL flux,
 * forward-Euler time integration, hydrostatic reconstruction and balanced
 * bed forces. Each shared face is evaluated once from the old state. Double
 * precision conserved depth h [m] and discharge h*u [m^2/s] retain thin water;
 * dry_depth_m only disables velocity division, never deletes water.
 *
 * All tiles share dimensions and spacing. Existing suspended tiles reflect
 * flux and retain all water/momentum on the CPU, including while their world
 * render/physics cell is unloaded. Missing tiles use the configured boundary.
 * Resume opens the shared face on the next substep: no queued or replayed flux.
 * The single owner steps all active tiles together (one-cell neighbor halo).
 * World coordinates = origin + (tile_coordinate*dims + cell_index)*dx.
 * No overturning waves or two-way rigid-body displacement is modeled.
 */
#include "sage_platform.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_SWE_ABI_VERSION 1u
#define SAGE_SWE_MAX_DIM 2048u
#define SAGE_SWE_MAX_TILES 256u
#define SAGE_SWE_MAX_TRANSFERS 64u

typedef struct SageSweWorld SageSweWorld;
typedef enum SageSweEdge {
    SAGE_SWE_WEST = 0,
    SAGE_SWE_EAST = 1,
    SAGE_SWE_SOUTH = 2,
    SAGE_SWE_NORTH = 3
} SageSweEdge;
typedef enum SageSweBoundaryMode {
    SAGE_SWE_WALL = 0,
    SAGE_SWE_OUTFLOW = 1,
    SAGE_SWE_STAGE = 2
} SageSweBoundaryMode;
typedef struct SageSweBoundary {
    SageSweBoundaryMode mode;
    double surface_m;       /* STAGE reservoir elevation */
    double velocity_mps[2]; /* STAGE X/Z velocity */
} SageSweBoundary;
typedef struct SageSweConfig {
    uint32_t abi_version, dims[2], max_tiles, max_substeps;
    double cell_size_m, origin_xz[2], gravity_m_s2, density_kg_m3;
    double cfl;         /* (0, 0.45], default 0.4 */
    double dry_depth_m; /* default 1e-9; water is retained below this */
    double rainfall_mps, drainage_mps, friction_per_s;
    SageSweBoundary boundary[4];
} SageSweConfig;
typedef struct SageSweTileView {
    int32_t tile_x, tile_z, active;
    uint32_t dims[2];
    double cell_size_m, origin_xz[2];
    /* Read-only; row-major x + nx*z. Owned by world until destroy. */
    const double *bed_m, *depth_m, *discharge_x, *discharge_z;
} SageSweTileView;
typedef struct SageSweSample {
    double depth_m, surface_m, density_kg_m3;
    double velocity_mps[3], normal[3];
} SageSweSample;
typedef struct SageSweStats {
    uint64_t substeps;
    uint32_t last_substeps, active_tiles, retained_tiles;
    double time_s, last_advanced_s, last_cfl_dt_s;
    double volume_m3, momentum_kg_mps[2]; /* includes suspended tiles */
    double initial_volume_m3, rain_m3, drained_m3, boundary_net_m3;
    double exported_m3, returned_m3, roundoff_m3, balance_error_m3;
    double tile_exchange_m3; /* cumulative absolute internal tile flux */
    size_t allocated_bytes;  /* world, tile slots and all persistent scratch */
} SageSweStats;
/* An export ticket debits the grid immediately; only one return is accepted.
 * The caller owns external particles after export and removes them BEFORE
 * returning the ticket. Outstanding tickets (including mass/momentum) survive
 * checkpoints, are excluded from grid volume, and occupy bounded ledger slots.
 * Return with changed momentum models external particle/solid impulses. */
typedef struct SageSweTransfer {
    uint64_t id;
    double volume_m3, mass_kg, momentum_kg_mps[2];
} SageSweTransfer;

SageSweConfig sage_swe_config_default(void);
SageResult sage_swe_config_validate(const SageSweConfig *config);
SageSweWorld *sage_swe_create(const SageSweConfig *config, const SageAllocator *allocator);
void sage_swe_destroy(SageSweWorld *world);
SageResult sage_swe_get_config(const SageSweWorld *world, SageSweConfig *out);
/* NULL bed/depth/velocity arrays select zero. velocity_xz is interleaved.
 * Addition is atomic; nonfinite or negative depths are rejected. */
SageResult sage_swe_tile_add(SageSweWorld *world, int32_t x, int32_t z, const double *bed,
                             const double *depth, const double *velocity_xz);
SageResult sage_swe_tile_set_active(SageSweWorld *world, int32_t x, int32_t z, int32_t active);
SageResult sage_swe_tile_view(const SageSweWorld *world, int32_t x, int32_t z,
                              SageSweTileView *out);
SageResult sage_swe_tile_at(const SageSweWorld *world, uint32_t index, SageSweTileView *out);
SageResult sage_swe_set_sources(SageSweWorld *world, double rain_mps, double drain_mps,
                                double friction_per_s);
/* CFL substeps recompute wave speeds each time. SAGE_ERR_LIMIT advances only
 * the completed prefix, exposed in last_advanced_s. No time is silently dropped.
 * Each substep commits atomically. dt=0 clears last-step counters only. */
SageResult sage_swe_step(SageSweWorld *world, double dt_s);
SageResult sage_swe_get_stats(const SageSweWorld *world, SageSweStats *out);
/* Piecewise-constant cell query; normals use wet neighboring free surfaces.
 * Dry, absent and suspended cells return NOT_FOUND. */
SageResult sage_swe_sample(const SageSweWorld *world, double x, double z, SageSweSample *out);
SageResult sage_swe_export(SageSweWorld *world, int32_t tx, int32_t tz, uint32_t x, uint32_t z,
                           double volume_m3, SageSweTransfer *out);
SageResult sage_swe_return(SageSweWorld *world, uint64_t ticket, int32_t tx, int32_t tz, uint32_t x,
                           uint32_t z, const double momentum_kg_mps[2]);
/* SAGESWE1: explicit little-endian binary64/u32/u64, versioned configuration,
 * time, source/flux ledgers, outstanding transfers, bed/depth/momentum and tile
 * residency. Pointer-free; no I/O. Trailing, truncated and invalid data fail.
 * Loading constructs a new world and never mutates an existing world. */
size_t sage_swe_checkpoint_size(const SageSweWorld *world);
SageResult sage_swe_checkpoint_write(const SageSweWorld *world, void *bytes, size_t size);
SageSweWorld *sage_swe_checkpoint_read(const void *bytes, size_t size,
                                       const SageAllocator *allocator);
#ifdef __cplusplus
}
#endif
#endif
