/* SPDX-License-Identifier: Apache-2.0 */
/* Private shared internals for libsage_author (not installed). */
#ifndef SAGE_AUTHOR_INTERNAL_H
#define SAGE_AUTHOR_INTERNAL_H

#include "sage/sage_author.h"
#include "sage/sage_rt.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct SageAuthorMesh {
    SageAllocator alloc;
    uint32_t vertex_count;
    uint32_t index_count;
    uint32_t tri_count;
    float* positions;   /* vertex_count * 3 */
    float* normals;     /* vertex_count * 3 */
    float* uvs;         /* vertex_count * 2 */
    float* mask;        /* vertex_count, [0,1] */
    uint32_t* indices;  /* index_count */
    /* Vertex-to-vertex adjacency (CSR) for smooth/crease kernels. */
    uint32_t* adj_offsets;    /* vertex_count + 1 */
    uint32_t* adj_neighbors;  /* adj_offsets[vertex_count] */
    /* Vertex-to-triangle adjacency (CSR) for localized normal recalculation. */
    uint32_t* vt_offsets;     /* vertex_count + 1 */
    uint32_t* vt_tris;        /* index_count entries */
    /* Brush dedup stamps. */
    uint32_t* brush_stamp;    /* vertex_count */
    uint32_t brush_epoch;
    uint32_t* tri_stamp;      /* tri_count */
    uint32_t tri_epoch;
} SageAuthorMesh;

typedef struct SageAuthorBvh {
    SageAllocator alloc;
    SageAuthorMesh* mesh;
    SageRtBvhNode* nodes;   /* 32-byte nodes, sage_rt layout */
    uint32_t node_count;
    uint32_t node_capacity;
    uint32_t* tri_order;    /* tri_count: primitive order within leaves */
    uint32_t* tri_leaf;     /* tri_count: owning leaf node index */
    uint32_t* parent;       /* node_count: parent node index (root = UINT32_MAX) */
    uint8_t* dirty;         /* node_count: leaf dirty flag */
    uint32_t* dirty_list;   /* node_count capacity: dirty leaf indices */
    uint32_t dirty_count;
} SageAuthorBvh;

/* Recomputes normals for the vertices touched by dirty triangles. */
void sage_author_mesh_recalc_normals_dirty(SageAuthorMesh* mesh, const uint8_t* vert_dirty);
/* Recomputes normals for an explicit vertex list (localized, no full scan). */
void sage_author_mesh_recalc_normals_list(SageAuthorMesh* mesh, const uint32_t* verts,
                                          uint32_t count);
/* Marks vertices of a triangle set dirty into vert_dirty (vertex_count bytes). */
void sage_author_mesh_mark_tri_verts(const SageAuthorMesh* mesh, const uint32_t* tris,
                                     uint32_t tri_count, uint8_t* vert_dirty);

static inline float sa_dot3(const float* a, const float* b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
static inline void sa_sub3(float* out, const float* a, const float* b) {
    out[0] = a[0] - b[0]; out[1] = a[1] - b[1]; out[2] = a[2] - b[2];
}
static inline void sa_cross3(float* out, const float* a, const float* b) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}
static inline float sa_len3(const float* a) { return sqrtf(sa_dot3(a, a)); }
static inline void sa_norm3(float* a) {
    float l = sa_len3(a);
    if (l > 1e-12f) { a[0] /= l; a[1] /= l; a[2] /= l; }
}
static inline float sa_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

#endif /* SAGE_AUTHOR_INTERNAL_H */
