/* SPDX-License-Identifier: Apache-2.0 */
/*
 * libsage_author: authoring mesh, adjacency, dynamic BVH (dirty-leaf refit),
 * normal recalculation, undo deltas, source serialization and runtime export.
 * Host-only; pure C99. Shares the 32-byte sage_rt BVH node layout.
 */
#include "sage_author_internal.h"

void sage_author_get_info(SageAuthorInfo* out_info) {
    if (!out_info) return;
    out_info->abi_version = SAGE_AUTHOR_ABI_VERSION;
    out_info->struct_size = (uint32_t)sizeof(SageAuthorInfo);
    out_info->kernel_flags = 0u;
}

/* =========================================================================
 * Authoring mesh
 * =========================================================================*/
static void mesh_build_adjacency(SageAuthorMesh* m) {
    uint32_t v, i;
    uint32_t* degree = (uint32_t*)sage_calloc(&m->alloc, m->vertex_count, sizeof(uint32_t));
    m->adj_offsets = (uint32_t*)sage_calloc(&m->alloc, m->vertex_count + 1u, sizeof(uint32_t));
    if (!degree || !m->adj_offsets) { sage_free(&m->alloc, degree); return; }
    for (i = 0u; i + 2u < m->index_count; i += 3u) {
        uint32_t a = m->indices[i], b = m->indices[i + 1u], c = m->indices[i + 2u];
        degree[a] += 2u; degree[b] += 2u; degree[c] += 2u;
    }
    for (v = 0u; v < m->vertex_count; ++v)
        m->adj_offsets[v + 1u] = m->adj_offsets[v] + degree[v];
    m->adj_neighbors = (uint32_t*)sage_alloc(&m->alloc,
                                             (size_t)m->adj_offsets[m->vertex_count] * sizeof(uint32_t));
    if (!m->adj_neighbors) { sage_free(&m->alloc, degree); return; }
    memset(degree, 0, m->vertex_count * sizeof(uint32_t));
    for (i = 0u; i + 2u < m->index_count; i += 3u) {
        uint32_t tri[3] = { m->indices[i], m->indices[i + 1u], m->indices[i + 2u] };
        uint32_t k;
        for (k = 0u; k < 3u; ++k) {
            uint32_t a = tri[k], b = tri[(k + 1u) % 3u], c = tri[(k + 2u) % 3u];
            m->adj_neighbors[m->adj_offsets[a] + degree[a]++] = b;
            m->adj_neighbors[m->adj_offsets[a] + degree[a]++] = c;
        }
    }
    /* Vertex-to-triangle adjacency (each triangle lists its 3 verts once). */
    m->vt_offsets = (uint32_t*)sage_calloc(&m->alloc, m->vertex_count + 1u, sizeof(uint32_t));
    m->vt_tris = (uint32_t*)sage_alloc(&m->alloc, (size_t)m->index_count * sizeof(uint32_t));
    if (m->vt_offsets && m->vt_tris) {
        uint32_t* vdeg = (uint32_t*)sage_calloc(&m->alloc, m->vertex_count, sizeof(uint32_t));
        uint32_t t;
        for (t = 0u; t < m->tri_count; ++t) {
            vdeg[m->indices[t * 3u]]++;
            vdeg[m->indices[t * 3u + 1u]]++;
            vdeg[m->indices[t * 3u + 2u]]++;
        }
        for (v = 0u; v < m->vertex_count; ++v)
            m->vt_offsets[v + 1u] = m->vt_offsets[v] + vdeg[v];
        memset(vdeg, 0, m->vertex_count * sizeof(uint32_t));
        for (t = 0u; t < m->tri_count; ++t) {
            uint32_t k;
            for (k = 0u; k < 3u; ++k) {
                uint32_t vv = m->indices[t * 3u + k];
                m->vt_tris[m->vt_offsets[vv] + vdeg[vv]++] = t;
            }
        }
        sage_free(&m->alloc, vdeg);
    }
    sage_free(&m->alloc, degree);
}

static void mesh_compute_all_normals(SageAuthorMesh* m) {
    uint32_t i, v;
    memset(m->normals, 0, (size_t)m->vertex_count * 3u * sizeof(float));
    for (i = 0u; i + 2u < m->index_count; i += 3u) {
        const float* p0 = &m->positions[m->indices[i] * 3u];
        const float* p1 = &m->positions[m->indices[i + 1u] * 3u];
        const float* p2 = &m->positions[m->indices[i + 2u] * 3u];
        float e1[3], e2[3], n[3];
        sa_sub3(e1, p1, p0);
        sa_sub3(e2, p2, p0);
        sa_cross3(n, e1, e2);
        uint32_t k;
        for (k = 0u; k < 3u; ++k) {
            float* dst = &m->normals[m->indices[i + k] * 3u];
            dst[0] += n[0]; dst[1] += n[1]; dst[2] += n[2];
        }
    }
    for (v = 0u; v < m->vertex_count; ++v) sa_norm3(&m->normals[v * 3u]);
}

SageAuthorMesh* sage_author_mesh_create(const SageAuthorMeshDesc* desc,
                                        const SageAllocator* allocator) {
    SageAuthorMesh* m;
    if (!desc || desc->vertex_count == 0u || desc->index_count < 3u ||
        !desc->positions || !desc->indices)
        return NULL;
    m = (SageAuthorMesh*)sage_calloc(allocator, 1u, sizeof(*m));
    if (!m) return NULL;
    m->alloc = (allocator && allocator->alloc) ? *allocator : sage_allocator_default();
    m->vertex_count = desc->vertex_count;
    m->index_count = desc->index_count;
    m->tri_count = desc->index_count / 3u;
    m->positions = (float*)sage_alloc(&m->alloc, (size_t)m->vertex_count * 3u * sizeof(float));
    m->normals = (float*)sage_alloc(&m->alloc, (size_t)m->vertex_count * 3u * sizeof(float));
    m->uvs = (float*)sage_calloc(&m->alloc, (size_t)m->vertex_count * 2u, sizeof(float));
    m->mask = (float*)sage_alloc(&m->alloc, (size_t)m->vertex_count * sizeof(float));
    m->indices = (uint32_t*)sage_alloc(&m->alloc, (size_t)m->index_count * sizeof(uint32_t));
    m->brush_stamp = (uint32_t*)sage_calloc(&m->alloc, m->vertex_count, sizeof(uint32_t));
    m->tri_stamp = (uint32_t*)sage_calloc(&m->alloc, m->tri_count, sizeof(uint32_t));
    if (!m->positions || !m->normals || !m->uvs || !m->mask || !m->indices ||
        !m->brush_stamp || !m->tri_stamp) {
        sage_author_mesh_destroy(m);
        return NULL;
    }
    memcpy(m->positions, desc->positions, (size_t)m->vertex_count * 3u * sizeof(float));
    memcpy(m->indices, desc->indices, (size_t)m->index_count * sizeof(uint32_t));
    if (desc->uvs) memcpy(m->uvs, desc->uvs, (size_t)m->vertex_count * 2u * sizeof(float));
    {
        uint32_t v;
        for (v = 0u; v < m->vertex_count; ++v) m->mask[v] = 1.0f;
    }
    if (desc->normals)
        memcpy(m->normals, desc->normals, (size_t)m->vertex_count * 3u * sizeof(float));
    else
        mesh_compute_all_normals(m);
    mesh_build_adjacency(m);
    return m;
}

void sage_author_mesh_destroy(SageAuthorMesh* mesh) {
    SageAllocator alloc;
    if (!mesh) return;
    alloc = mesh->alloc;
    sage_free(&alloc, mesh->positions);
    sage_free(&alloc, mesh->normals);
    sage_free(&alloc, mesh->uvs);
    sage_free(&alloc, mesh->mask);
    sage_free(&alloc, mesh->indices);
    sage_free(&alloc, mesh->adj_offsets);
    sage_free(&alloc, mesh->adj_neighbors);
    sage_free(&alloc, mesh->vt_offsets);
    sage_free(&alloc, mesh->vt_tris);
    sage_free(&alloc, mesh->brush_stamp);
    sage_free(&alloc, mesh->tri_stamp);
    sage_free(&alloc, mesh);
}

uint32_t sage_author_mesh_vertex_count(const SageAuthorMesh* m) { return m ? m->vertex_count : 0u; }
uint32_t sage_author_mesh_triangle_count(const SageAuthorMesh* m) { return m ? m->tri_count : 0u; }
const float* sage_author_mesh_positions(const SageAuthorMesh* m) { return m ? m->positions : NULL; }
const float* sage_author_mesh_normals(const SageAuthorMesh* m) { return m ? m->normals : NULL; }
const uint32_t* sage_author_mesh_indices(const SageAuthorMesh* m) { return m ? m->indices : NULL; }
float* sage_author_mesh_mask(SageAuthorMesh* m) { return m ? m->mask : NULL; }

void sage_author_mesh_mark_tri_verts(const SageAuthorMesh* mesh, const uint32_t* tris,
                                     uint32_t tri_count, uint8_t* vert_dirty) {
    uint32_t t;
    for (t = 0u; t < tri_count; ++t) {
        uint32_t base = tris[t] * 3u;
        vert_dirty[mesh->indices[base]] = 1;
        vert_dirty[mesh->indices[base + 1u]] = 1;
        vert_dirty[mesh->indices[base + 2u]] = 1;
    }
}

void sage_author_mesh_recalc_normals_dirty(SageAuthorMesh* mesh, const uint8_t* vert_dirty) {
    uint32_t v;
    if (!mesh->vt_offsets || !mesh->vt_tris) return;
    /* Localized: for each dirty vertex, re-sum ALL its incident triangles via
     * vertex->triangle adjacency (O(dirty vertex degree), not O(mesh)). */
    for (v = 0u; v < mesh->vertex_count; ++v) {
        float acc[3] = { 0.0f, 0.0f, 0.0f };
        uint32_t j;
        if (!vert_dirty[v]) continue;
        for (j = mesh->vt_offsets[v]; j < mesh->vt_offsets[v + 1u]; ++j) {
            uint32_t t = mesh->vt_tris[j];
            const float* p0 = &mesh->positions[mesh->indices[t * 3u] * 3u];
            const float* p1 = &mesh->positions[mesh->indices[t * 3u + 1u] * 3u];
            const float* p2 = &mesh->positions[mesh->indices[t * 3u + 2u] * 3u];
            float e1[3], e2[3], n[3];
            sa_sub3(e1, p1, p0);
            sa_sub3(e2, p2, p0);
            sa_cross3(n, e1, e2);
            acc[0] += n[0]; acc[1] += n[1]; acc[2] += n[2];
        }
        sa_norm3(acc);
        mesh->normals[v * 3u] = acc[0];
        mesh->normals[v * 3u + 1u] = acc[1];
        mesh->normals[v * 3u + 2u] = acc[2];
    }
}

void sage_author_mesh_recalc_normals_list(SageAuthorMesh* mesh, const uint32_t* verts,
                                          uint32_t count) {
    uint32_t i;
    if (!mesh->vt_offsets || !mesh->vt_tris) return;
    for (i = 0u; i < count; ++i) {
        uint32_t v = verts[i];
        float acc[3] = { 0.0f, 0.0f, 0.0f };
        uint32_t j;
        for (j = mesh->vt_offsets[v]; j < mesh->vt_offsets[v + 1u]; ++j) {
            uint32_t t = mesh->vt_tris[j];
            const float* p0 = &mesh->positions[mesh->indices[t * 3u] * 3u];
            const float* p1 = &mesh->positions[mesh->indices[t * 3u + 1u] * 3u];
            const float* p2 = &mesh->positions[mesh->indices[t * 3u + 2u] * 3u];
            float e1[3], e2[3], n[3];
            sa_sub3(e1, p1, p0);
            sa_sub3(e2, p2, p0);
            sa_cross3(n, e1, e2);
            acc[0] += n[0]; acc[1] += n[1]; acc[2] += n[2];
        }
        sa_norm3(acc);
        mesh->normals[v * 3u] = acc[0];
        mesh->normals[v * 3u + 1u] = acc[1];
        mesh->normals[v * 3u + 2u] = acc[2];
    }
}

/* =========================================================================
 * Undo deltas
 * =========================================================================*/
void sage_author_mesh_delta_free(SageAuthorMeshDelta* delta, const SageAllocator* allocator) {
    if (!delta) return;
    sage_free(allocator, delta->vertex_ids);
    sage_free(allocator, delta->old_positions);
    delta->vertex_ids = NULL;
    delta->old_positions = NULL;
    delta->count = 0u;
}

SageResult sage_author_mesh_apply_delta(SageAuthorMesh* mesh, const SageAuthorMeshDelta* delta) {
    uint32_t i;
    if (!mesh || !delta) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < delta->count; ++i) {
        uint32_t v = delta->vertex_ids[i];
        if (v >= mesh->vertex_count) return SAGE_ERR_ARGUMENT;
        memcpy(&mesh->positions[v * 3u], &delta->old_positions[i * 3u], 3u * sizeof(float));
    }
    return SAGE_OK;
}

/* =========================================================================
 * Dynamic BVH (32-byte sage_rt nodes; leaves 64..256 tris; dirty-leaf refit)
 * =========================================================================*/
#define SA_LEAF_MAX 128u

static float sa_tri_centroid_axis(const SageAuthorMesh* m, uint32_t tri, int axis) {
    const float* p0 = &m->positions[m->indices[tri * 3u] * 3u];
    const float* p1 = &m->positions[m->indices[tri * 3u + 1u] * 3u];
    const float* p2 = &m->positions[m->indices[tri * 3u + 2u] * 3u];
    return (p0[axis] + p1[axis] + p2[axis]) / 3.0f;
}

static void sa_tri_bounds(const SageAuthorMesh* m, uint32_t tri, float* mn, float* mx) {
    uint32_t k;
    for (k = 0u; k < 3u; ++k) { mn[k] = 1e30f; mx[k] = -1e30f; }
    for (k = 0u; k < 3u; ++k) {
        const float* p = &m->positions[m->indices[tri * 3u + k] * 3u];
        int a;
        for (a = 0; a < 3; ++a) {
            if (p[a] < mn[a]) mn[a] = p[a];
            if (p[a] > mx[a]) mx[a] = p[a];
        }
    }
}

/* Quickselect partition of tri_order[begin,end) so the median centroid along
 * `axis` lands at `mid`; returns nothing (in-place). */
static void sa_nth_element(SageAuthorMesh* m, uint32_t* order, uint32_t begin, uint32_t end,
                           uint32_t mid, int axis) {
    /* 3-way (Dutch-flag) quickselect with a median-of-three pivot. Handles the
     * many duplicate centroids of grid meshes in O(n) per level; signed cursors
     * avoid unsigned underflow. */
    while (end - begin > 1u) {
        uint32_t pivot_idx = (begin + end) / 2u;
        float pivot;
        int lt = (int)begin, gt = (int)end - 1, i = (int)begin;
        {
            uint32_t last = end - 1u;
            float ca = sa_tri_centroid_axis(m, order[begin], axis);
            float cb = sa_tri_centroid_axis(m, order[pivot_idx], axis);
            float cc = sa_tri_centroid_axis(m, order[last], axis);
            if ((ca <= cb && cb <= cc) || (cc <= cb && cb <= ca)) pivot_idx = (begin + end) / 2u;
            else if ((cb <= ca && ca <= cc) || (cc <= ca && ca <= cb)) pivot_idx = begin;
            else pivot_idx = last;
        }
        pivot = sa_tri_centroid_axis(m, order[pivot_idx], axis);
        while (i <= gt) {
            float c = sa_tri_centroid_axis(m, order[(uint32_t)i], axis);
            if (c < pivot) {
                uint32_t tmp = order[(uint32_t)i]; order[(uint32_t)i] = order[(uint32_t)lt]; order[(uint32_t)lt] = tmp;
                lt++; i++;
            } else if (c > pivot) {
                uint32_t tmp = order[(uint32_t)i]; order[(uint32_t)i] = order[(uint32_t)gt]; order[(uint32_t)gt] = tmp;
                gt--;
            } else {
                i++;
            }
        }
        if ((int)mid < lt) end = (uint32_t)lt;
        else if ((int)mid > gt) begin = (uint32_t)gt + 1u;
        else return;
    }
}

static uint32_t sa_bvh_grow(SageAuthorBvh* bvh) {
    if (bvh->node_count < bvh->node_capacity) return 1;
    uint32_t cap = bvh->node_capacity ? bvh->node_capacity * 2u : 1024u;
    SageRtBvhNode* nn = (SageRtBvhNode*)sage_realloc(&bvh->alloc, bvh->nodes,
                                                     (size_t)cap * sizeof(SageRtBvhNode));
    uint32_t* np = (uint32_t*)sage_realloc(&bvh->alloc, bvh->parent, (size_t)cap * sizeof(uint32_t));
    uint8_t* nd = (uint8_t*)sage_realloc(&bvh->alloc, bvh->dirty, (size_t)cap);
    if (!nn || !np || !nd) return 0;
    bvh->nodes = nn; bvh->parent = np; bvh->dirty = nd;
    bvh->node_capacity = cap;
    return 1;
}

/* Builds into a pre-reserved `slot`; children are reserved as two adjacent
 * slots at the current tail, so right == left + 1 (sage_rt layout). Descendants
 * append after the reserved child slots, never clobbering the sibling. */
static void sa_bvh_build(SageAuthorBvh* bvh, uint32_t begin, uint32_t end,
                         uint32_t slot, uint32_t parent) {
    SageAuthorMesh* m = bvh->mesh;
    float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
    uint32_t t;
    int axis;
    float ext[3];

    bvh->parent[slot] = parent;
    bvh->dirty[slot] = 0;
    for (t = begin; t < end; ++t) {
        float tmn[3], tmx[3];
        int a;
        sa_tri_bounds(m, bvh->tri_order[t], tmn, tmx);
        for (a = 0; a < 3; ++a) {
            if (tmn[a] < mn[a]) mn[a] = tmn[a];
            if (tmx[a] > mx[a]) mx[a] = tmx[a];
        }
    }
    memcpy(bvh->nodes[slot].aabb_min, mn, 3u * sizeof(float));
    memcpy(bvh->nodes[slot].aabb_max, mx, 3u * sizeof(float));

    if (end - begin <= SA_LEAF_MAX) {
        bvh->nodes[slot].count = end - begin;
        bvh->nodes[slot].left_or_first = begin;
        for (t = begin; t < end; ++t) bvh->tri_leaf[bvh->tri_order[t]] = slot;
        return;
    }

    ext[0] = mx[0] - mn[0]; ext[1] = mx[1] - mn[1]; ext[2] = mx[2] - mn[2];
    axis = (ext[1] > ext[0]) ? 1 : 0;
    if (ext[2] > ext[axis]) axis = 2;
    {
        uint32_t mid = (begin + end) / 2u;
        uint32_t left_slot;
        sa_nth_element(m, bvh->tri_order, begin, end, mid, axis);
        while (bvh->node_count + 2u > bvh->node_capacity) {
            if (!sa_bvh_grow(bvh)) return;
        }
        left_slot = bvh->node_count;
        bvh->node_count += 2u;
        bvh->nodes[slot].count = 0u;
        bvh->nodes[slot].left_or_first = left_slot;
        sa_bvh_build(bvh, begin, mid, left_slot, slot);
        sa_bvh_build(bvh, mid, end, left_slot + 1u, slot);
    }
}

SageAuthorBvh* sage_author_bvh_create(SageAuthorMesh* mesh, const SageAllocator* allocator) {
    SageAuthorBvh* bvh;
    uint32_t t;
    if (!mesh || mesh->tri_count == 0u) return NULL;
    bvh = (SageAuthorBvh*)sage_calloc(allocator, 1u, sizeof(*bvh));
    if (!bvh) return NULL;
    bvh->alloc = (allocator && allocator->alloc) ? *allocator : sage_allocator_default();
    bvh->mesh = mesh;
    bvh->tri_order = (uint32_t*)sage_alloc(&bvh->alloc, (size_t)mesh->tri_count * sizeof(uint32_t));
    bvh->tri_leaf = (uint32_t*)sage_alloc(&bvh->alloc, (size_t)mesh->tri_count * sizeof(uint32_t));
    bvh->dirty_list = (uint32_t*)sage_alloc(&bvh->alloc, (size_t)mesh->tri_count * sizeof(uint32_t));
    if (!bvh->tri_order || !bvh->tri_leaf || !bvh->dirty_list) {
        sage_author_bvh_destroy(bvh);
        return NULL;
    }
    for (t = 0u; t < mesh->tri_count; ++t) bvh->tri_order[t] = t;
    bvh->node_capacity = mesh->tri_count / 32u + 64u;
    bvh->nodes = (SageRtBvhNode*)sage_alloc(&bvh->alloc, (size_t)bvh->node_capacity * sizeof(SageRtBvhNode));
    bvh->parent = (uint32_t*)sage_alloc(&bvh->alloc, (size_t)bvh->node_capacity * sizeof(uint32_t));
    bvh->dirty = (uint8_t*)sage_calloc(&bvh->alloc, bvh->node_capacity, 1u);
    if (!bvh->nodes || !bvh->parent || !bvh->dirty) {
        sage_author_bvh_destroy(bvh);
        return NULL;
    }
    bvh->node_count = 1u; /* reserve root slot 0 */
    sa_bvh_build(bvh, 0u, mesh->tri_count, 0u, UINT32_MAX);
    return bvh;
}

void sage_author_bvh_destroy(SageAuthorBvh* bvh) {
    SageAllocator alloc;
    if (!bvh) return;
    alloc = bvh->alloc;
    sage_free(&alloc, bvh->nodes);
    sage_free(&alloc, bvh->tri_order);
    sage_free(&alloc, bvh->tri_leaf);
    sage_free(&alloc, bvh->parent);
    sage_free(&alloc, bvh->dirty);
    sage_free(&alloc, bvh->dirty_list);
    sage_free(&alloc, bvh);
}

void sage_author_bvh_mark_dirty(SageAuthorBvh* bvh, uint32_t tri) {
    uint32_t leaf;
    if (!bvh || tri >= bvh->mesh->tri_count) return;
    leaf = bvh->tri_leaf[tri];
    if (!bvh->dirty[leaf]) {
        bvh->dirty[leaf] = 1;
        bvh->dirty_list[bvh->dirty_count++] = leaf;
    }
}

uint32_t sage_author_bvh_dirty_leaf_count(const SageAuthorBvh* bvh) {
    return bvh ? bvh->dirty_count : 0u;
}

static void sa_node_bounds_from_tris(SageAuthorBvh* bvh, uint32_t node) {
    SageRtBvhNode* n = &bvh->nodes[node];
    float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
    uint32_t t;
    for (t = 0u; t < n->count; ++t) {
        float tmn[3], tmx[3];
        int a;
        sa_tri_bounds(bvh->mesh, bvh->tri_order[n->left_or_first + t], tmn, tmx);
        for (a = 0; a < 3; ++a) {
            if (tmn[a] < mn[a]) mn[a] = tmn[a];
            if (tmx[a] > mx[a]) mx[a] = tmx[a];
        }
    }
    memcpy(n->aabb_min, mn, 3u * sizeof(float));
    memcpy(n->aabb_max, mx, 3u * sizeof(float));
}

void sage_author_bvh_refit(SageAuthorBvh* bvh) {
    uint32_t i;
    if (!bvh || bvh->dirty_count == 0u) return;
    /* Refit dirty leaves, then propagate to ancestors (dedup via a stamp). */
    for (i = 0u; i < bvh->dirty_count; ++i) {
        uint32_t leaf = bvh->dirty_list[i];
        uint32_t node;
        sa_node_bounds_from_tris(bvh, leaf);
        bvh->dirty[leaf] = 0;
        node = bvh->parent[leaf];
        while (node != UINT32_MAX) {
            SageRtBvhNode* n = &bvh->nodes[node];
            const SageRtBvhNode* l = &bvh->nodes[n->left_or_first];
            const SageRtBvhNode* r = &bvh->nodes[n->left_or_first + 1u];
            int a;
            float mn[3], mx[3];
            int changed = 0;
            for (a = 0; a < 3; ++a) {
                mn[a] = l->aabb_min[a] < r->aabb_min[a] ? l->aabb_min[a] : r->aabb_min[a];
                mx[a] = l->aabb_max[a] > r->aabb_max[a] ? l->aabb_max[a] : r->aabb_max[a];
                if (mn[a] != n->aabb_min[a] || mx[a] != n->aabb_max[a]) changed = 1;
                n->aabb_min[a] = mn[a];
                n->aabb_max[a] = mx[a];
            }
            if (!changed) break; /* ancestors above are unchanged */
            node = bvh->parent[node];
        }
    }
    bvh->dirty_count = 0u;
}

static int sa_ray_tri(const float* orig, const float* dir, const float* p0,
                      const float* p1, const float* p2, float* out_t) {
    float e1[3], e2[3], h[3], s[3], q[3];
    float a, f, u, v, t;
    sa_sub3(e1, p1, p0);
    sa_sub3(e2, p2, p0);
    sa_cross3(h, dir, e2);
    a = sa_dot3(e1, h);
    if (a > -1e-9f && a < 1e-9f) return 0;
    f = 1.0f / a;
    sa_sub3(s, orig, p0);
    u = f * sa_dot3(s, h);
    if (u < 0.0f || u > 1.0f) return 0;
    sa_cross3(q, s, e1);
    v = f * sa_dot3(dir, q);
    if (v < 0.0f || u + v > 1.0f) return 0;
    t = f * sa_dot3(e2, q);
    if (t < 1e-6f) return 0;
    *out_t = t;
    return 1;
}

static int sa_aabb_ray(const float* mn, const float* mx, const float* orig,
                       const float* inv_dir, float max_dist) {
    float tmin = 0.0f, tmax = max_dist;
    int a;
    for (a = 0; a < 3; ++a) {
        float t1 = (mn[a] - orig[a]) * inv_dir[a];
        float t2 = (mx[a] - orig[a]) * inv_dir[a];
        if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; }
        if (t1 > tmin) tmin = t1;
        if (t2 < tmax) tmax = t2;
        if (tmin > tmax) return 0;
    }
    return 1;
}

int sage_author_bvh_ray_hit(const SageAuthorBvh* bvh, const float origin[3],
                            const float dir[3], float max_dist, float* out_dist,
                            uint32_t* out_tri) {
    float inv_dir[3];
    float best = max_dist;
    uint32_t best_tri = UINT32_MAX;
    uint32_t stack[128];
    uint32_t sp = 0u;
    int a;
    if (!bvh || bvh->node_count == 0u) return 0;
    for (a = 0; a < 3; ++a) inv_dir[a] = (fabsf(dir[a]) > 1e-12f) ? 1.0f / dir[a] : 1e12f;
    stack[sp++] = 0u;
    while (sp > 0u) {
        uint32_t ni = stack[--sp];
        const SageRtBvhNode* n = &bvh->nodes[ni];
        if (!sa_aabb_ray(n->aabb_min, n->aabb_max, origin, inv_dir, best)) continue;
        if (n->count > 0u) {
            uint32_t t;
            for (t = 0u; t < n->count; ++t) {
                uint32_t tri = bvh->tri_order[n->left_or_first + t];
                const float* p0 = &bvh->mesh->positions[bvh->mesh->indices[tri * 3u] * 3u];
                const float* p1 = &bvh->mesh->positions[bvh->mesh->indices[tri * 3u + 1u] * 3u];
                const float* p2 = &bvh->mesh->positions[bvh->mesh->indices[tri * 3u + 2u] * 3u];
                float hit_t;
                if (sa_ray_tri(origin, dir, p0, p1, p2, &hit_t) && hit_t < best) {
                    best = hit_t;
                    best_tri = tri;
                }
            }
        } else {
            if (sp + 2u <= 128u) {
                stack[sp++] = n->left_or_first + 1u;
                stack[sp++] = n->left_or_first;
            }
        }
    }
    if (best_tri == UINT32_MAX) return 0;
    if (out_dist) *out_dist = best;
    if (out_tri) *out_tri = best_tri;
    return 1;
}

/* =========================================================================
 * Source serialization + runtime export
 * =========================================================================*/
SageResult sage_author_mesh_serialize(const SageAuthorMesh* mesh,
                                      const SageAllocator* allocator,
                                      uint8_t** out_bytes, size_t* out_size) {
    size_t total;
    uint8_t* buf;
    size_t off = 0u;
    uint32_t version = 1u;
    if (!mesh || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL; *out_size = 0u;
    total = 8u + 4u * 3u +
            (size_t)mesh->vertex_count * (3u + 3u + 2u + 1u) * sizeof(float) +
            (size_t)mesh->index_count * sizeof(uint32_t);
    buf = (uint8_t*)sage_alloc(allocator, total);
    if (!buf) return SAGE_ERR_NOMEM;
    memcpy(buf + off, SAGE_AUTHOR_MESH_MAGIC, 8u); off += 8u;
    memcpy(buf + off, &version, 4u); off += 4u;
    memcpy(buf + off, &mesh->vertex_count, 4u); off += 4u;
    memcpy(buf + off, &mesh->index_count, 4u); off += 4u;
    memcpy(buf + off, mesh->positions, (size_t)mesh->vertex_count * 3u * sizeof(float));
    off += (size_t)mesh->vertex_count * 3u * sizeof(float);
    memcpy(buf + off, mesh->normals, (size_t)mesh->vertex_count * 3u * sizeof(float));
    off += (size_t)mesh->vertex_count * 3u * sizeof(float);
    memcpy(buf + off, mesh->uvs, (size_t)mesh->vertex_count * 2u * sizeof(float));
    off += (size_t)mesh->vertex_count * 2u * sizeof(float);
    memcpy(buf + off, mesh->mask, (size_t)mesh->vertex_count * sizeof(float));
    off += (size_t)mesh->vertex_count * sizeof(float);
    memcpy(buf + off, mesh->indices, (size_t)mesh->index_count * sizeof(uint32_t));
    off += (size_t)mesh->index_count * sizeof(uint32_t);
    *out_bytes = buf;
    *out_size = off;
    return SAGE_OK;
}

SageAuthorMesh* sage_author_mesh_deserialize(const uint8_t* bytes, size_t size,
                                             const SageAllocator* allocator) {
    uint32_t version = 0u, vc = 0u, ic = 0u;
    size_t off = 8u, need;
    SageAuthorMeshDesc desc;
    SageAuthorMesh* mesh;
    if (!bytes || size < 20u || memcmp(bytes, SAGE_AUTHOR_MESH_MAGIC, 8u) != 0) return NULL;
    memcpy(&version, bytes + off, 4u); off += 4u;
    memcpy(&vc, bytes + off, 4u); off += 4u;
    memcpy(&ic, bytes + off, 4u); off += 4u;
    if (version != 1u || vc == 0u || ic < 3u) return NULL;
    need = off + (size_t)vc * 9u * sizeof(float) + (size_t)ic * sizeof(uint32_t);
    if (need != size) return NULL;
    memset(&desc, 0, sizeof(desc));
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.vertex_count = vc;
    desc.index_count = ic;
    desc.positions = (const float*)(bytes + off);
    desc.normals = (const float*)(bytes + off + (size_t)vc * 3u * sizeof(float));
    desc.uvs = (const float*)(bytes + off + (size_t)vc * 6u * sizeof(float));
    desc.indices = (const uint32_t*)(bytes + off + (size_t)vc * 9u * sizeof(float));
    mesh = sage_author_mesh_create(&desc, allocator);
    if (mesh) {
        memcpy(mesh->mask, bytes + off + (size_t)vc * 8u * sizeof(float),
               (size_t)vc * sizeof(float));
    }
    return mesh;
}

SageResult sage_author_mesh_export(const SageAuthorMesh* mesh, const SageAllocator* allocator,
                                   float** out_vertices, uint32_t* out_vertex_count,
                                   uint32_t** out_indices, uint32_t* out_index_count) {
    float* verts;
    uint32_t* idx;
    uint32_t v;
    if (!mesh || !out_vertices || !out_indices || !out_vertex_count || !out_index_count)
        return SAGE_ERR_ARGUMENT;
    *out_vertices = NULL; *out_indices = NULL;
    verts = (float*)sage_alloc(allocator, (size_t)mesh->vertex_count * 8u * sizeof(float));
    idx = (uint32_t*)sage_alloc(allocator, (size_t)mesh->index_count * sizeof(uint32_t));
    if (!verts || !idx) { sage_free(allocator, verts); sage_free(allocator, idx); return SAGE_ERR_NOMEM; }
    for (v = 0u; v < mesh->vertex_count; ++v) {
        float* dst = &verts[v * 8u];
        memcpy(dst, &mesh->positions[v * 3u], 3u * sizeof(float));
        memcpy(dst + 3u, &mesh->normals[v * 3u], 3u * sizeof(float));
        memcpy(dst + 6u, &mesh->uvs[v * 2u], 2u * sizeof(float));
    }
    memcpy(idx, mesh->indices, (size_t)mesh->index_count * sizeof(uint32_t));
    *out_vertices = verts;
    *out_vertex_count = mesh->vertex_count;
    *out_indices = idx;
    *out_index_count = mesh->index_count;
    return SAGE_OK;
}
