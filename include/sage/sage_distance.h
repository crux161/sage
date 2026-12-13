/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_DISTANCE_H
#define SAGE_DISTANCE_H
#include "sage_field.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Control calls and lease accounting are single-owner. Pinned immutable
 * arrays/reference contexts may be read by workers under the host's lifetime
 * synchronization; no lock-free acquire/release API is implied. */
#define SAGE_DISTANCE_ABI_VERSION 1u
typedef enum SageDistanceBackend {
    SAGE_DISTANCE_CPU = 0,
    SAGE_DISTANCE_VULKAN = 1
} SageDistanceBackend;
typedef float (*SageDistanceReferenceFn)(void *context, const float position[3], float gradient[3]);
typedef struct SageDistanceConfig {
    uint32_t abi_version, dims[3], refinement_passes; /* dims 1..256, refinement 0..8 */
    float origin[3], voxel_size_m, collision_error_voxels;
    uint64_t memory_budget_bytes; /* combined owned CPU + requested GPU storage */
    SageDistanceBackend backend;
    SageGpuDevice *gpu; /* borrowed, offscreen Vulkan compute device; host owns frame schedule */
} SageDistanceConfig;
typedef struct SageDistanceInput {
    /* Captured/copied by begin: one byte per cell, seed!=0 marks a voxelized
     * surface. inside MUST come from a separate sign classifier, 0/1. */
    const uint8_t *surface_seeds, *inside;
    const float *reference_distance; /* independently evaluated at grid samples */
    uint64_t geometry_version;       /* monotonic immutable geometry revision */
    float minimum_feature_m;         /* 0=unknown; <2 voxels forces exact fallback */
    /* Borrowed until the last lease of this geometry revision is released.
     * Its context MUST remain immutable; moving/deforming geometry supplies a
     * new context. Required for unknown/thin geometry and sub-voxel budgets. */
    SageDistanceReferenceFn reference;
    void *reference_context;
} SageDistanceInput;
typedef struct SageDistanceFence {
    uint64_t request;
    uint32_t passes_completed, passes_total;
    size_t voxels_validated;
    int32_t complete; /* all GPU work waited, readback validated; still unpublished */
} SageDistanceFence;
typedef struct SageDistanceLease {
    uint64_t version, geometry_version;
    SageFieldView field; /* immutable signed distance, zero-copy borrowed storage */
    float max_seed_error_m, certified_error_bound_m;
    int32_t uses_reference, thin_feature_fallback, sign_mismatches;
    const void *internal_slot;
} SageDistanceLease;
typedef struct SageDistanceStats {
    size_t host_bytes;
    uint64_t gpu_bytes, published_versions;
    uint32_t pending, pinned_leases;
} SageDistanceStats;
typedef struct SageDistanceBuilder SageDistanceBuilder;
SageDistanceConfig sage_distance_config_default(void);
SageDistanceBuilder *sage_distance_create(const SageDistanceConfig *, const SageAllocator *);
/* BUSY leaves the builder intact while leases are pinned. */
SageResult sage_distance_destroy(SageDistanceBuilder *);
/* One in-flight update. Fixed-capacity O(N) input capture, no later allocations.
 * Three version slots: readers can pin old versions; exhaustion returns BUSY.
 * Failed/cancelled updates leave the published version untouched. */
SageResult sage_distance_begin(SageDistanceBuilder *, const SageDistanceInput *,
                               SageDistanceFence *);
/* Bounded work: at most pass_budget full-grid JFA/refinement passes and at most
 * voxel_budget validation cells. GPU passes run in an owned frame, use explicit
 * compute barriers, then wait on the RHI completion fence before returning.
 * Call outside the renderer's open frame. BUSY means more work, not publication. */
SageResult sage_distance_advance(SageDistanceBuilder *, uint32_t pass_budget, size_t voxel_budget,
                                 SageDistanceFence *);
SageResult sage_distance_publish(SageDistanceBuilder *, uint64_t completed_request);
SageResult sage_distance_cancel(SageDistanceBuilder *, uint64_t request);
SageResult sage_distance_acquire(SageDistanceBuilder *, SageDistanceLease *);
SageResult sage_distance_release(SageDistanceBuilder *, uint64_t version);
/* Reference fallback is selected if seed error + sqrt(3)/2 voxel interpolation
 * bound exceeds the requested budget, sign fails, seeds are absent or a thin
 * feature is declared. Exact callback samples protect sub-voxel thin walls.
 * Without a callback, fallback uses the independently sampled reference grid;
 * such inputs require a budget >= sqrt(3)/2 voxel and a >=2-voxel feature bound.
 * Outside-domain samples use the exact callback or return NOT_FOUND. */
SageResult sage_distance_sample(const SageDistanceLease *, const float position[3], float *distance,
                                float gradient[3]);
/* M20/M28 collider bridge. Keep the lease pinned across the complete physics
 * step. A moving/deforming shape publishes a new immutable lease between steps;
 * velocity is supplied independently for collision impulse accounting. */
typedef struct SageDistanceFluidCollider {
    const SageDistanceLease *lease;
    float velocity_mps[3];
} SageDistanceFluidCollider;
float sage_distance_fluid_distance(void *context, const float position[3], float normal[3],
                                   float velocity[3]);
SageResult sage_distance_stats(const SageDistanceBuilder *, SageDistanceStats *);
#ifdef __cplusplus
}
#endif
#endif
