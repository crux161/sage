/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Internal M19 Unified Render-Mesh Geometry Core (sage_phys_mesh.h).
 *
 * Pure ISO C99, zero external dependencies:
 *   - 32-byte L2-aligned linear triangle BVH (matching M8.5 SageRtBvhNode)
 *   - Exact Mirtich (1996) divergence-theorem inertia & Jacobi eigensolver
 *   - Exact local SAGESDF1 signed-distance brick builder & trilinear sampler
 *   - Clean-room volumetric hierarchical convex decomposition (Tier B)
 *   - Möller tri-tri & closest-point helpers for Tier C2 BVH narrowphase
 */
#ifndef SAGE_PHYS_MESH_INTERNAL_H
#define SAGE_PHYS_MESH_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include "sage/sage_phys.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exact 32-byte L2-aligned linear BVH node (identical layout to M8.5 SageRtBvhNode). */
typedef struct SagePhysBvhNode {
    float aabb_min[3];
    uint32_t left_or_first;
    float aabb_max[3];
    uint32_t count; /* >0 => leaf starting at left_or_first, 0 => internal (left, left+1) */
} SagePhysBvhNode;

typedef struct SagePhysBvhTri {
    float v0[3];
    float v1[3];
    float v2[3];
    float normal[3];
    uint32_t orig_tri_index;
} SagePhysBvhTri;

typedef struct SagePhysTriBvh {
    SagePhysBvhNode* nodes;
    uint32_t node_count;
    SagePhysBvhTri* tris;
    uint32_t tri_count;
    float aabb_min[3];
    float aabb_max[3];
    size_t memory_bytes;
} SagePhysTriBvh;

SageResult sage_phys_tri_bvh_build(const float* positions_xyz,
                                   uint32_t vertex_count,
                                   const uint32_t* indices,
                                   uint32_t index_count,
                                   SagePhysTriBvh* out_bvh);
void sage_phys_tri_bvh_free(SagePhysTriBvh* bvh);

/* Exact raycast against linear triangle BVH (returns 1 on hit). */
int32_t sage_phys_tri_bvh_raycast(const SagePhysTriBvh* bvh,
                                  const float ro[3],
                                  const float rd[3],
                                  float t_min,
                                  float t_max,
                                  float* out_t,
                                  float out_normal[3],
                                  uint32_t* out_tri_idx);

/* Exact closest point on mesh surface via branch-and-bound BVH traversal. */
float sage_phys_tri_bvh_closest_point(const SagePhysTriBvh* bvh,
                                      const float p[3],
                                      float out_closest[3],
                                      float out_normal[3]);

/* Returns 1 if point is inside closed mesh (3-axis ray parity majority vote). */
int32_t sage_phys_tri_bvh_is_inside(const SagePhysTriBvh* bvh, const float p[3]);

/* Closest point on a single triangle (a, b, c) to point p. */
void sage_phys_closest_pt_triangle(const float p[3],
                                   const float a[3],
                                   const float b[3],
                                   const float c[3],
                                   float out_q[3]);

/* Exact Möller triangle-triangle intersection test; outputs intersection segment midpoint & normal. */
int32_t sage_phys_tri_tri_intersect(const float a0[3], const float a1[3], const float a2[3],
                                    const float b0[3], const float b1[3], const float b2[3],
                                    float out_point[3]);

#ifdef __cplusplus
}
#endif

#endif /* SAGE_PHYS_MESH_INTERNAL_H */
