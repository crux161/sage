/*
 * SAGE M8.5 Decoupled Hybrid Ray Tracing Core (sage_rt, pure C99).
 *
 * Implements:
 *   - SAH 32-byte Linear BVH builder & SAGESDF1 coarse distance-field baker
 *   - Tier 0 CPU Reference hybrid tracer (G-Buffer + Motion + SSR/SSGI + BVH/SDF)
 *   - Tier 1 Vulkan Compute SW-RT backend (Mali-G610 tuned 8x8 workgroups, 8 SSBOs)
 *   - Pluggable SageRayTracerOps registry for M13 HW RT (Immortalis-G720, Metal 3, CUDA)
 */
#include "sage/sage_rt.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static uint64_t rt_now_ns(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
#endif
    return 0u;
}

static float rt_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float rt_minf(float a, float b) { return a < b ? a : b; }
static float rt_maxf(float a, float b) { return a > b ? a : b; }

static float rt_dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void rt_cross3(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

static void rt_norm3(float v[3]) {
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-7f) {
        float inv = 1.0f / l;
        v[0] *= inv; v[1] *= inv; v[2] *= inv;
    } else {
        v[0] = 0.0f; v[1] = 1.0f; v[2] = 0.0f;
    }
}

static void rt_quat_rot(const float q[4], const float v[3], float out[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

static void rt_unpack_meta(float packed, SageRtPrimType* out_type, float* out_metallic) {
    int t = (int)floorf(packed + 1e-4f);
    float frac = (packed - (float)t) * 2.0f;
    if (t < 0) t = 0;
    if (t > 2) t = 2;
    *out_type = (SageRtPrimType)t;
    *out_metallic = rt_clampf(frac, 0.0f, 1.0f);
}

const char* sage_rt_backend_name(SageRtBackendKind kind) {
    switch (kind) {
    case SAGE_RT_BACKEND_AUTO:       return "auto";
    case SAGE_RT_BACKEND_CPU_REF:    return "cpu_ref";
    case SAGE_RT_BACKEND_VK_COMPUTE: return "vk_compute";
    case SAGE_RT_BACKEND_VK_HW_RQ:   return "vk_ray_query";
    case SAGE_RT_BACKEND_METAL:      return "metal_rt";
    case SAGE_RT_BACKEND_CUDA:       return "cuda_optix";
    default:                         return "unknown";
    }
}

/* =========================================================================
 * Acceleration Scene: Primitives + SAH Linear BVH + SAGESDF1
 * =========================================================================*/
struct SageRtScene {
    SageAllocator allocator;
    SageRtPrimitive* prims;
    uint32_t prim_count;
    uint32_t prim_cap;

    SageRtBvhNode* nodes;
    uint32_t node_count;
    uint32_t node_cap;

    int has_sdf;
    SageRtSdfBrick sdf;
};

static void prim_bounds(const SageRtPrimitive* p, float mn[3], float mx[3]) {
    SageRtPrimType type;
    float met;
    rt_unpack_meta(p->emissive_meta[3], &type, &met);
    if (type == SAGE_RT_PRIM_SPHERE) {
        float r = p->v0[3];
        for (int k = 0; k < 3; ++k) {
            mn[k] = p->v0[k] - r;
            mx[k] = p->v0[k] + r;
        }
    } else if (type == SAGE_RT_PRIM_BOX) {
        for (int k = 0; k < 3; ++k) {
            mn[k] = rt_minf(p->v0[k], p->v1[k]);
            mx[k] = rt_maxf(p->v0[k], p->v1[k]);
        }
    } else {
        for (int k = 0; k < 3; ++k) {
            mn[k] = rt_minf(p->v0[k], rt_minf(p->v1[k], p->v2[k])) - 1e-4f;
            mx[k] = rt_maxf(p->v0[k], rt_maxf(p->v1[k], p->v2[k])) + 1e-4f;
        }
    }
}

static float prim_signed_distance(const SageRtPrimitive* p, const float q[3]) {
    SageRtPrimType type;
    float met;
    rt_unpack_meta(p->emissive_meta[3], &type, &met);
    if (type == SAGE_RT_PRIM_SPHERE) {
        float dx = q[0] - p->v0[0], dy = q[1] - p->v0[1], dz = q[2] - p->v0[2];
        return sqrtf(dx * dx + dy * dy + dz * dz) - p->v0[3];
    } else if (type == SAGE_RT_PRIM_BOX) {
        float c[3], e[3], d[3];
        for (int k = 0; k < 3; ++k) {
            c[k] = 0.5f * (p->v0[k] + p->v1[k]);
            e[k] = 0.5f * fabsf(p->v1[k] - p->v0[k]);
            d[k] = fabsf(q[k] - c[k]) - e[k];
        }
        float out_d = sqrtf(rt_maxf(d[0], 0.0f) * rt_maxf(d[0], 0.0f) +
                            rt_maxf(d[1], 0.0f) * rt_maxf(d[1], 0.0f) +
                            rt_maxf(d[2], 0.0f) * rt_maxf(d[2], 0.0f));
        float in_d = rt_minf(rt_maxf(d[0], rt_maxf(d[1], d[2])), 0.0f);
        return out_d + in_d;
    } else {
        /* Approximate triangle distance via centroid/radius proxy for coarse SDF. */
        float c[3];
        for (int k = 0; k < 3; ++k) c[k] = (p->v0[k] + p->v1[k] + p->v2[k]) * (1.0f / 3.0f);
        float dx = q[0] - c[0], dy = q[1] - c[1], dz = q[2] - c[2];
        return sqrtf(dx * dx + dy * dy + dz * dz) - 0.15f;
    }
}

SageRtScene* sage_rt_scene_create(uint32_t initial_capacity, const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageRtScene* s = (SageRtScene*)sage_calloc(&alloc, 1u, sizeof(*s));
    if (!s) return NULL;
    s->allocator = alloc;
    if (initial_capacity < 32u) initial_capacity = 32u;
    s->prims = (SageRtPrimitive*)sage_calloc(&alloc, initial_capacity, sizeof(SageRtPrimitive));
    if (!s->prims) {
        sage_free(&alloc, s);
        return NULL;
    }
    s->prim_cap = initial_capacity;
    return s;
}

void sage_rt_sdf_destroy(SageRtSdfBrick* sdf) {
    if (!sdf) return;
    sage_free(&sdf->allocator, sdf->distances);
    memset(sdf, 0, sizeof(*sdf));
}

void sage_rt_scene_destroy(SageRtScene* scene) {
    if (!scene) return;
    SageAllocator alloc = scene->allocator;
    if (scene->has_sdf) sage_rt_sdf_destroy(&scene->sdf);
    sage_free(&alloc, scene->prims);
    sage_free(&alloc, scene->nodes);
    sage_free(&alloc, scene);
}

void sage_rt_scene_clear(SageRtScene* scene) {
    if (!scene) return;
    scene->prim_count = 0u;
    scene->node_count = 0u;
    if (scene->has_sdf) {
        sage_rt_sdf_destroy(&scene->sdf);
        scene->has_sdf = 0;
    }
}

static SageResult scene_push_prim(SageRtScene* s, const SageRtPrimitive* p) {
    if (!s || !p) return SAGE_ERR_ARGUMENT;
    if (s->prim_count >= s->prim_cap) {
        uint32_t next_cap = s->prim_cap * 2u;
        SageRtPrimitive* np = (SageRtPrimitive*)sage_realloc(
            &s->allocator, s->prims, (size_t)next_cap * sizeof(SageRtPrimitive));
        if (!np) return SAGE_ERR_NOMEM;
        s->prims = np;
        s->prim_cap = next_cap;
    }
    s->prims[s->prim_count++] = *p;
    return SAGE_OK;
}

SageResult sage_rt_scene_add_sphere(SageRtScene* scene,
                                    const float center[3],
                                    float radius,
                                    const float albedo[3],
                                    float roughness,
                                    float metallic,
                                    const float emissive[3]) {
    SageRtPrimitive p;
    if (!scene || !center || !albedo || radius <= 0.0f) return SAGE_ERR_ARGUMENT;
    memset(&p, 0, sizeof(p));
    p.v0[0] = center[0]; p.v0[1] = center[1]; p.v0[2] = center[2]; p.v0[3] = radius;
    p.albedo_roughness[0] = albedo[0]; p.albedo_roughness[1] = albedo[1];
    p.albedo_roughness[2] = albedo[2]; p.albedo_roughness[3] = rt_clampf(roughness, 0.04f, 1.0f);
    if (emissive) {
        p.emissive_meta[0] = emissive[0]; p.emissive_meta[1] = emissive[1]; p.emissive_meta[2] = emissive[2];
    }
    p.emissive_meta[3] = sage_rt_pack_meta(SAGE_RT_PRIM_SPHERE, metallic);
    return scene_push_prim(scene, &p);
}

SageResult sage_rt_scene_add_box(SageRtScene* scene,
                                 const float aabb_min[3],
                                 const float aabb_max[3],
                                 const float albedo[3],
                                 float roughness,
                                 float metallic,
                                 const float emissive[3]) {
    SageRtPrimitive p;
    if (!scene || !aabb_min || !aabb_max || !albedo) return SAGE_ERR_ARGUMENT;
    memset(&p, 0, sizeof(p));
    p.v0[0] = aabb_min[0]; p.v0[1] = aabb_min[1]; p.v0[2] = aabb_min[2];
    p.v1[0] = aabb_max[0]; p.v1[1] = aabb_max[1]; p.v1[2] = aabb_max[2];
    p.albedo_roughness[0] = albedo[0]; p.albedo_roughness[1] = albedo[1];
    p.albedo_roughness[2] = albedo[2]; p.albedo_roughness[3] = rt_clampf(roughness, 0.04f, 1.0f);
    if (emissive) {
        p.emissive_meta[0] = emissive[0]; p.emissive_meta[1] = emissive[1]; p.emissive_meta[2] = emissive[2];
    }
    p.emissive_meta[3] = sage_rt_pack_meta(SAGE_RT_PRIM_BOX, metallic);
    return scene_push_prim(scene, &p);
}

SageResult sage_rt_scene_add_triangle(SageRtScene* scene,
                                      const float p0[3],
                                      const float p1[3],
                                      const float p2[3],
                                      const float albedo[3],
                                      float roughness,
                                      float metallic) {
    SageRtPrimitive p;
    if (!scene || !p0 || !p1 || !p2 || !albedo) return SAGE_ERR_ARGUMENT;
    memset(&p, 0, sizeof(p));
    memcpy(p.v0, p0, sizeof(float) * 3u);
    memcpy(p.v1, p1, sizeof(float) * 3u);
    memcpy(p.v2, p2, sizeof(float) * 3u);
    p.albedo_roughness[0] = albedo[0]; p.albedo_roughness[1] = albedo[1];
    p.albedo_roughness[2] = albedo[2]; p.albedo_roughness[3] = rt_clampf(roughness, 0.04f, 1.0f);
    p.emissive_meta[3] = sage_rt_pack_meta(SAGE_RT_PRIM_TRIANGLE, metallic);
    return scene_push_prim(scene, &p);
}

SageResult sage_rt_scene_add_mesh(SageRtScene* scene,
                                  const SageMeshVertex* vertices,
                                  uint32_t vertex_count,
                                  const uint32_t* indices,
                                  uint32_t index_count,
                                  const SageTransform* xf,
                                  const float albedo[3],
                                  float roughness,
                                  float metallic) {
    SageTransform id;
    uint32_t i;
    if (!scene || !vertices || !indices || index_count < 3u || !albedo) return SAGE_ERR_ARGUMENT;
    if (!xf) { sage_transform_identity(&id); xf = &id; }
    for (i = 0u; i + 2u < index_count; i += 3u) {
        uint32_t ia = indices[i], ib = indices[i + 1u], ic = indices[i + 2u];
        if (ia >= vertex_count || ib >= vertex_count || ic >= vertex_count) continue;
        float tp[3][3];
        const float* raw[3] = { vertices[ia].position, vertices[ib].position, vertices[ic].position };
        for (int v = 0; v < 3; ++v) {
            float sc[3] = { raw[v][0] * xf->scale[0], raw[v][1] * xf->scale[1], raw[v][2] * xf->scale[2] };
            float rot[3];
            rt_quat_rot(xf->rotation_xyzw, sc, rot);
            tp[v][0] = rot[0] + xf->position_m[0];
            tp[v][1] = rot[1] + xf->position_m[1];
            tp[v][2] = rot[2] + xf->position_m[2];
        }
        SageResult r = sage_rt_scene_add_triangle(scene, tp[0], tp[1], tp[2], albedo, roughness, metallic);
        if (r != SAGE_OK) return r;
    }
    return SAGE_OK;
}

static void bvh_update_bounds(SageRtScene* s, uint32_t node_idx) {
    SageRtBvhNode* n = &s->nodes[node_idx];
    float mn[3] = { 1e30f, 1e30f, 1e30f };
    float mx[3] = { -1e30f, -1e30f, -1e30f };
    for (uint32_t i = 0u; i < n->count; ++i) {
        float pmn[3], pmx[3];
        prim_bounds(&s->prims[n->left_or_first + i], pmn, pmx);
        for (int k = 0; k < 3; ++k) {
            if (pmn[k] < mn[k]) mn[k] = pmn[k];
            if (pmx[k] > mx[k]) mx[k] = pmx[k];
        }
    }
    memcpy(n->aabb_min, mn, sizeof(mn));
    memcpy(n->aabb_max, mx, sizeof(mx));
}

static float aabb_surface_area(const float mn[3], const float mx[3]) {
    float ex = rt_maxf(0.0f, mx[0] - mn[0]);
    float ey = rt_maxf(0.0f, mx[1] - mn[1]);
    float ez = rt_maxf(0.0f, mx[2] - mn[2]);
    return 2.0f * (ex * ey + ey * ez + ez * ex);
}

static void bvh_subdivide(SageRtScene* s, uint32_t node_idx) {
    SageRtBvhNode* n = &s->nodes[node_idx];
    if (n->count <= 2u || s->node_count + 2u > s->node_cap) return;

    float best_cost = 1e30f;
    int best_axis = -1;
    float best_split = 0.0f;

    /* 8-bin SAH split evaluation across X, Y, Z. */
    for (int axis = 0; axis < 3; ++axis) {
        float lo = n->aabb_min[axis];
        float hi = n->aabb_max[axis];
        if (hi - lo < 1e-4f) continue;
        for (int b = 1; b < 8; ++b) {
            float split = lo + (hi - lo) * ((float)b / 8.0f);
            float lmn[3] = { 1e30f, 1e30f, 1e30f }, lmx[3] = { -1e30f, -1e30f, -1e30f };
            float rmn[3] = { 1e30f, 1e30f, 1e30f }, rmx[3] = { -1e30f, -1e30f, -1e30f };
            uint32_t lc = 0u, rc = 0u;
            for (uint32_t i = 0u; i < n->count; ++i) {
                float pmn[3], pmx[3];
                prim_bounds(&s->prims[n->left_or_first + i], pmn, pmx);
                float cen = 0.5f * (pmn[axis] + pmx[axis]);
                if (cen < split) {
                    lc++;
                    for (int k = 0; k < 3; ++k) {
                        if (pmn[k] < lmn[k]) lmn[k] = pmn[k];
                        if (pmx[k] > lmx[k]) lmx[k] = pmx[k];
                    }
                } else {
                    rc++;
                    for (int k = 0; k < 3; ++k) {
                        if (pmn[k] < rmn[k]) rmn[k] = pmn[k];
                        if (pmx[k] > rmx[k]) rmx[k] = pmx[k];
                    }
                }
            }
            if (lc == 0u || rc == 0u) continue;
            float cost = (float)lc * aabb_surface_area(lmn, lmx) +
                         (float)rc * aabb_surface_area(rmn, rmx);
            if (cost < best_cost) {
                best_cost = cost;
                best_axis = axis;
                best_split = split;
            }
        }
    }

    float parent_cost = (float)n->count * aabb_surface_area(n->aabb_min, n->aabb_max);
    if (best_axis < 0 || best_cost >= parent_cost * 0.99f) return;

    uint32_t i = n->left_or_first;
    uint32_t j = i + n->count - 1u;
    while (i <= j) {
        float pmn[3], pmx[3];
        prim_bounds(&s->prims[i], pmn, pmx);
        float cen = 0.5f * (pmn[best_axis] + pmx[best_axis]);
        if (cen < best_split) {
            i++;
        } else {
            SageRtPrimitive tmp = s->prims[i];
            s->prims[i] = s->prims[j];
            s->prims[j] = tmp;
            if (j == 0u) break;
            j--;
        }
    }

    uint32_t left_count = i - n->left_or_first;
    if (left_count == 0u || left_count == n->count) return;

    uint32_t left_idx = s->node_count++;
    uint32_t right_idx = s->node_count++;
    s->nodes[left_idx].left_or_first = n->left_or_first;
    s->nodes[left_idx].count = left_count;
    s->nodes[right_idx].left_or_first = i;
    s->nodes[right_idx].count = n->count - left_count;

    n->left_or_first = left_idx;
    n->count = 0u; /* internal */

    bvh_update_bounds(s, left_idx);
    bvh_update_bounds(s, right_idx);
    bvh_subdivide(s, left_idx);
    bvh_subdivide(s, right_idx);
}

SageResult sage_rt_scene_build(SageRtScene* scene) {
    if (!scene) return SAGE_ERR_ARGUMENT;
    if (scene->prim_count == 0u) {
        scene->node_count = 0u;
        return SAGE_OK;
    }
    uint32_t need = scene->prim_count * 2u + 1u;
    if (scene->node_cap < need) {
        SageRtBvhNode* nn = (SageRtBvhNode*)sage_realloc(
            &scene->allocator, scene->nodes, (size_t)need * sizeof(SageRtBvhNode));
        if (!nn) return SAGE_ERR_NOMEM;
        scene->nodes = nn;
        scene->node_cap = need;
    }
    memset(scene->nodes, 0, (size_t)need * sizeof(SageRtBvhNode));
    scene->node_count = 1u;
    scene->nodes[0].left_or_first = 0u;
    scene->nodes[0].count = scene->prim_count;
    bvh_update_bounds(scene, 0u);
    bvh_subdivide(scene, 0u);
    return SAGE_OK;
}

SageResult sage_rt_scene_bake_sdf(SageRtScene* scene,
                                  const float aabb_min[3],
                                  const float aabb_max[3],
                                  uint32_t dim_x,
                                  uint32_t dim_y,
                                  uint32_t dim_z) {
    uint32_t total;
    if (!scene || !aabb_min || !aabb_max || dim_x < 2u || dim_y < 2u || dim_z < 2u ||
        dim_x > 128u || dim_y > 128u || dim_z > 128u) {
        return SAGE_ERR_ARGUMENT;
    }
    if (scene->has_sdf) {
        sage_rt_sdf_destroy(&scene->sdf);
        scene->has_sdf = 0;
    }
    total = dim_x * dim_y * dim_z;
    scene->sdf.allocator = scene->allocator;
    scene->sdf.distances = (float*)sage_alloc(&scene->allocator, (size_t)total * sizeof(float));
    if (!scene->sdf.distances) return SAGE_ERR_NOMEM;

    memset(&scene->sdf.header, 0, sizeof(scene->sdf.header));
    memcpy(scene->sdf.header.magic, SAGE_RT_SDF_MAGIC, 8u);
    scene->sdf.header.dim_x = dim_x;
    scene->sdf.header.dim_y = dim_y;
    scene->sdf.header.dim_z = dim_z;
    memcpy(scene->sdf.header.aabb_min, aabb_min, sizeof(float) * 3u);
    memcpy(scene->sdf.header.aabb_max, aabb_max, sizeof(float) * 3u);
    scene->sdf.header.voxel_size_m = (aabb_max[0] - aabb_min[0]) / (float)dim_x;
    scene->sdf.header.physical_bytes = total * (uint32_t)sizeof(float);

    for (uint32_t z = 0u; z < dim_z; ++z) {
        float fz = aabb_min[2] + (aabb_max[2] - aabb_min[2]) * (((float)z + 0.5f) / (float)dim_z);
        for (uint32_t y = 0u; y < dim_y; ++y) {
            float fy = aabb_min[1] + (aabb_max[1] - aabb_min[1]) * (((float)y + 0.5f) / (float)dim_y);
            for (uint32_t x = 0u; x < dim_x; ++x) {
                float fx = aabb_min[0] + (aabb_max[0] - aabb_min[0]) * (((float)x + 0.5f) / (float)dim_x);
                float q[3] = { fx, fy, fz };
                float best = 1e6f;
                for (uint32_t p = 0u; p < scene->prim_count; ++p) {
                    float d = prim_signed_distance(&scene->prims[p], q);
                    if (d < best) best = d;
                }
                scene->sdf.distances[(z * dim_y + y) * dim_x + x] = best;
            }
        }
    }
    scene->has_sdf = 1;
    return SAGE_OK;
}

float sage_rt_sdf_sample(const SageRtSdfBrick* sdf, const float pos[3]) {
    if (!sdf || !sdf->distances || !pos) return 100.0f;
    const SageRtSdfHeader* h = &sdf->header;
    float u = (pos[0] - h->aabb_min[0]) / (h->aabb_max[0] - h->aabb_min[0]);
    float v = (pos[1] - h->aabb_min[1]) / (h->aabb_max[1] - h->aabb_min[1]);
    float w = (pos[2] - h->aabb_min[2]) / (h->aabb_max[2] - h->aabb_min[2]);
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f || w < 0.0f || w > 1.0f) {
        float cx = rt_clampf(pos[0], h->aabb_min[0], h->aabb_max[0]);
        float cy = rt_clampf(pos[1], h->aabb_min[1], h->aabb_max[1]);
        float cz = rt_clampf(pos[2], h->aabb_min[2], h->aabb_max[2]);
        float dx = pos[0] - cx, dy = pos[1] - cy, dz = pos[2] - cz;
        return sqrtf(dx * dx + dy * dy + dz * dz) + 0.25f;
    }
    float gx = rt_clampf(u * (float)(h->dim_x - 1u), 0.0f, (float)(h->dim_x - 1u));
    float gy = rt_clampf(v * (float)(h->dim_y - 1u), 0.0f, (float)(h->dim_y - 1u));
    float gz = rt_clampf(w * (float)(h->dim_z - 1u), 0.0f, (float)(h->dim_z - 1u));
    uint32_t x0 = (uint32_t)gx, y0 = (uint32_t)gy, z0 = (uint32_t)gz;
    uint32_t x1 = (x0 + 1u < h->dim_x) ? x0 + 1u : x0;
    uint32_t y1 = (y0 + 1u < h->dim_y) ? y0 + 1u : y0;
    uint32_t z1 = (z0 + 1u < h->dim_z) ? z0 + 1u : z0;
    float fx = gx - (float)x0, fy = gy - (float)y0, fz = gz - (float)z0;
    uint32_t sx = h->dim_x, sy = h->dim_y;
    float c000 = sdf->distances[(z0 * sy + y0) * sx + x0];
    float c100 = sdf->distances[(z0 * sy + y0) * sx + x1];
    float c010 = sdf->distances[(z0 * sy + y1) * sx + x0];
    float c110 = sdf->distances[(z0 * sy + y1) * sx + x1];
    float c001 = sdf->distances[(z1 * sy + y0) * sx + x0];
    float c101 = sdf->distances[(z1 * sy + y0) * sx + x1];
    float c011 = sdf->distances[(z1 * sy + y1) * sx + x0];
    float c111 = sdf->distances[(z1 * sy + y1) * sx + x1];
    float c00 = c000 + (c100 - c000) * fx;
    float c10 = c010 + (c110 - c010) * fx;
    float c01 = c001 + (c101 - c001) * fx;
    float c11 = c011 + (c111 - c011) * fx;
    float c0 = c00 + (c10 - c00) * fy;
    float c1 = c01 + (c11 - c01) * fy;
    return c0 + (c1 - c0) * fz;
}

SageResult sage_rt_sdf_serialize(const SageRtSdfBrick* sdf,
                                 const SageAllocator* allocator,
                                 uint8_t** out_virtual,
                                 size_t* out_virtual_size,
                                 uint8_t** out_physical,
                                 size_t* out_physical_size) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    if (!sdf || !sdf->distances || !out_virtual || !out_virtual_size ||
        !out_physical || !out_physical_size) {
        return SAGE_ERR_ARGUMENT;
    }
    size_t vs = sizeof(SageRtSdfHeader);
    size_t ps = (size_t)sdf->header.physical_bytes;
    uint8_t* vb = (uint8_t*)sage_alloc(&alloc, vs);
    uint8_t* pb = (uint8_t*)sage_alloc(&alloc, ps);
    if (!vb || !pb) {
        sage_free(&alloc, vb); sage_free(&alloc, pb);
        return SAGE_ERR_NOMEM;
    }
    memcpy(vb, &sdf->header, vs);
    memcpy(pb, sdf->distances, ps);
    *out_virtual = vb; *out_virtual_size = vs;
    *out_physical = pb; *out_physical_size = ps;
    return SAGE_OK;
}

SageResult sage_rt_sdf_deserialize(const uint8_t* virtual_bytes,
                                   size_t virtual_size,
                                   const uint8_t* physical_bytes,
                                   size_t physical_size,
                                   const SageAllocator* allocator,
                                   SageRtSdfBrick* out_sdf) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    if (!virtual_bytes || virtual_size < sizeof(SageRtSdfHeader) ||
        !physical_bytes || !out_sdf) {
        return SAGE_ERR_ARGUMENT;
    }
    SageRtSdfHeader hdr;
    memcpy(&hdr, virtual_bytes, sizeof(hdr));
    if (memcmp(hdr.magic, SAGE_RT_SDF_MAGIC, 8u) != 0) return SAGE_ERR_ARGUMENT;
    size_t need = (size_t)hdr.dim_x * hdr.dim_y * hdr.dim_z * sizeof(float);
    if (need == 0u || physical_size < need) return SAGE_ERR_ARGUMENT;
    float* dist = (float*)sage_alloc(&alloc, need);
    if (!dist) return SAGE_ERR_NOMEM;
    memcpy(dist, physical_bytes, need);
    memset(out_sdf, 0, sizeof(*out_sdf));
    out_sdf->allocator = alloc;
    out_sdf->header = hdr;
    out_sdf->distances = dist;
    return SAGE_OK;
}

uint32_t sage_rt_scene_primitive_count(const SageRtScene* s) { return s ? s->prim_count : 0u; }
uint32_t sage_rt_scene_bvh_node_count(const SageRtScene* s) { return s ? s->node_count : 0u; }
const SageRtPrimitive* sage_rt_scene_primitives(const SageRtScene* s) { return s ? s->prims : NULL; }
const SageRtBvhNode* sage_rt_scene_bvh_nodes(const SageRtScene* s) { return s ? s->nodes : NULL; }
const SageRtSdfBrick* sage_rt_scene_sdf(const SageRtScene* s) { return (s && s->has_sdf) ? &s->sdf : NULL; }

/* =========================================================================
 * Exact Ray-AABB & Ray-Primitive Intersections (Matching Compute Shader)
 * =========================================================================*/
static int intersect_aabb(const float ro[3], const float inv_d[3],
                          const float mn[3], const float mx[3],
                          float t_min, float t_max, float* out_tnear) {
    float t0 = t_min, t1 = t_max;
    for (int k = 0; k < 3; ++k) {
        float a = (mn[k] - ro[k]) * inv_d[k];
        float b = (mx[k] - ro[k]) * inv_d[k];
        float lo = a < b ? a : b;
        float hi = a > b ? a : b;
        if (lo > t0) t0 = lo;
        if (hi < t1) t1 = hi;
        if (t1 < t0) return 0;
    }
    *out_tnear = t0;
    return 1;
}

static int intersect_prim(const SageRtPrimitive* p,
                          const float ro[3], const float rd[3],
                          float t_min, float t_max,
                          float* out_t, float out_n[3]) {
    SageRtPrimType type;
    float met;
    rt_unpack_meta(p->emissive_meta[3], &type, &met);
    if (type == SAGE_RT_PRIM_SPHERE) {
        float oc[3] = { ro[0] - p->v0[0], ro[1] - p->v0[1], ro[2] - p->v0[2] };
        float r = p->v0[3];
        float b = rt_dot3(oc, rd);
        float c = rt_dot3(oc, oc) - r * r;
        float disc = b * b - c;
        if (disc < 0.0f) return 0;
        float sq = sqrtf(disc);
        float t = -b - sq;
        if (t < t_min || t > t_max) t = -b + sq;
        if (t < t_min || t > t_max) return 0;
        *out_t = t;
        out_n[0] = (ro[0] + rd[0] * t - p->v0[0]) / r;
        out_n[1] = (ro[1] + rd[1] * t - p->v0[1]) / r;
        out_n[2] = (ro[2] + rd[2] * t - p->v0[2]) / r;
        return 1;
    } else if (type == SAGE_RT_PRIM_BOX) {
        float inv_d[3] = {
            fabsf(rd[0]) > 1e-7f ? 1.0f / rd[0] : 1e7f,
            fabsf(rd[1]) > 1e-7f ? 1.0f / rd[1] : 1e7f,
            fabsf(rd[2]) > 1e-7f ? 1.0f / rd[2] : 1e7f
        };
        float t0 = t_min, t1 = t_max;
        int hit_axis = 0;
        float hit_sign = -1.0f;
        for (int k = 0; k < 3; ++k) {
            float a = (p->v0[k] - ro[k]) * inv_d[k];
            float b = (p->v1[k] - ro[k]) * inv_d[k];
            float lo = a < b ? a : b;
            float hi = a > b ? a : b;
            if (lo > t0) {
                t0 = lo;
                hit_axis = k;
                hit_sign = (a < b) ? -1.0f : 1.0f;
            }
            if (hi < t1) t1 = hi;
            if (t1 < t0) return 0;
        }
        *out_t = t0;
        out_n[0] = out_n[1] = out_n[2] = 0.0f;
        out_n[hit_axis] = hit_sign;
        return 1;
    } else {
        /* Moller-Trumbore triangle intersection. */
        float e1[3] = { p->v1[0] - p->v0[0], p->v1[1] - p->v0[1], p->v1[2] - p->v0[2] };
        float e2[3] = { p->v2[0] - p->v0[0], p->v2[1] - p->v0[1], p->v2[2] - p->v0[2] };
        float h[3];
        rt_cross3(rd, e2, h);
        float a = rt_dot3(e1, h);
        if (fabsf(a) < 1e-7f) return 0;
        float f = 1.0f / a;
        float s[3] = { ro[0] - p->v0[0], ro[1] - p->v0[1], ro[2] - p->v0[2] };
        float u = f * rt_dot3(s, h);
        if (u < 0.0f || u > 1.0f) return 0;
        float q[3];
        rt_cross3(s, e1, q);
        float v = f * rt_dot3(rd, q);
        if (v < 0.0f || u + v > 1.0f) return 0;
        float t = f * rt_dot3(e2, q);
        if (t < t_min || t > t_max) return 0;
        *out_t = t;
        rt_cross3(e1, e2, out_n);
        rt_norm3(out_n);
        if (rt_dot3(out_n, rd) > 0.0f) {
            out_n[0] = -out_n[0]; out_n[1] = -out_n[1]; out_n[2] = -out_n[2];
        }
        return 1;
    }
}

int32_t sage_rt_scene_trace_ray(const SageRtScene* scene,
                                const float origin[3],
                                const float dir[3],
                                float t_min,
                                float t_max,
                                SageRtHit* out_hit) {
    if (!scene || !origin || !dir || !out_hit) return 0;
    memset(out_hit, 0, sizeof(*out_hit));
    if (scene->node_count == 0u) return 0;

    float inv_d[3] = {
        fabsf(dir[0]) > 1e-7f ? 1.0f / dir[0] : 1e7f,
        fabsf(dir[1]) > 1e-7f ? 1.0f / dir[1] : 1e7f,
        fabsf(dir[2]) > 1e-7f ? 1.0f / dir[2] : 1e7f
    };

    uint32_t stack[32];
    int sp = 0;
    float root_t = 0.0f;
    if (!intersect_aabb(origin, inv_d, scene->nodes[0].aabb_min, scene->nodes[0].aabb_max,
                        t_min, t_max, &root_t)) {
        return 0;
    }
    stack[sp++] = 0u;
    float best_t = t_max;
    float best_n[3] = { 0.0f, 1.0f, 0.0f };
    uint32_t best_prim = UINT32_MAX;

    while (sp > 0) {
        const SageRtBvhNode* n = &scene->nodes[stack[--sp]];
        if (n->count > 0u) {
            for (uint32_t i = 0u; i < n->count; ++i) {
                uint32_t pidx = n->left_or_first + i;
                float t = 0.0f, nrm[3];
                if (intersect_prim(&scene->prims[pidx], origin, dir, t_min, best_t, &t, nrm)) {
                    best_t = t;
                    memcpy(best_n, nrm, sizeof(best_n));
                    best_prim = pidx;
                }
            }
        } else {
            uint32_t l = n->left_or_first;
            uint32_t r = l + 1u;
            float tl = 0.0f, tr = 0.0f;
            int hl = intersect_aabb(origin, inv_d, scene->nodes[l].aabb_min, scene->nodes[l].aabb_max, t_min, best_t, &tl);
            int hr = intersect_aabb(origin, inv_d, scene->nodes[r].aabb_min, scene->nodes[r].aabb_max, t_min, best_t, &tr);
            if (hl && hr) {
                if (tl < tr) {
                    if (sp < 31) stack[sp++] = r;
                    if (sp < 31) stack[sp++] = l;
                } else {
                    if (sp < 31) stack[sp++] = l;
                    if (sp < 31) stack[sp++] = r;
                }
            } else if (hl) {
                if (sp < 31) stack[sp++] = l;
            } else if (hr) {
                if (sp < 31) stack[sp++] = r;
            }
        }
    }

    if (best_prim == UINT32_MAX) return 0;
    const SageRtPrimitive* pr = &scene->prims[best_prim];
    SageRtPrimType ptype;
    float met;
    rt_unpack_meta(pr->emissive_meta[3], &ptype, &met);
    out_hit->hit = 1;
    out_hit->t = best_t;
    out_hit->position[0] = origin[0] + dir[0] * best_t;
    out_hit->position[1] = origin[1] + dir[1] * best_t;
    out_hit->position[2] = origin[2] + dir[2] * best_t;
    memcpy(out_hit->normal, best_n, sizeof(best_n));
    memcpy(out_hit->albedo, pr->albedo_roughness, sizeof(float) * 3u);
    out_hit->roughness = pr->albedo_roughness[3];
    out_hit->metallic = met;
    memcpy(out_hit->emissive, pr->emissive_meta, sizeof(float) * 3u);
    out_hit->primitive_index = best_prim;
    return 1;
}

/* =========================================================================
 * Tier 0 · CPU Reference Hybrid Ray Tracer (sage_jobs parallel oracle)
 * =========================================================================*/
typedef struct CpuRtBackend {
    SageAllocator allocator;
    SageJobPool* job_pool;
    uint32_t width;
    uint32_t height;
    float* prim_pos_xyz; /* Temporary primary world positions for SSR/SSGI */
    float* prim_direct_rgb;
} CpuRtBackend;

static void eval_sky(const SageRtFrameParams* p, const float dir[3], float out[3]) {
    float t = rt_clampf(dir[1] * 0.5f + 0.5f, 0.0f, 1.0f);
    for (int k = 0; k < 3; ++k) {
        out[k] = p->sky_horizon[k] + (p->sky_zenith[k] - p->sky_horizon[k]) * t;
    }
    float sun_d = rt_maxf(0.0f, rt_dot3(dir, p->sun_dir));
    float halo = powf(sun_d, 64.0f) * 2.5f;
    for (int k = 0; k < 3; ++k) out[k] += p->sun_color[k] * halo;
}

static float blue_noise_hash(uint32_t x, uint32_t y, uint32_t frame, uint32_t salt) {
    uint32_t h = x * 374761393u + y * 668265263u + frame * 1442695041u + salt * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= (h >> 16);
    return (float)(h & 0xFFFFu) * (1.0f / 65536.0f);
}

typedef struct CpuRtPassCtx {
    const CpuRtBackend* bk;
    const SageRtScene* scene;
    const SageRtFrameParams* params;
    SageRtFrameBuffers* bufs;
    float tan_half_fov;
    float aspect;
} CpuRtPassCtx;

static void cpu_primary_rows(uint32_t y0, uint32_t y1, uint32_t tid, void* raw) {
    const CpuRtPassCtx* c = (const CpuRtPassCtx*)raw;
    const SageRtFrameParams* p = c->params;
    uint32_t w = c->bufs->width, h = c->bufs->height;
    (void)tid;

    for (uint32_t y = y0; y < y1; ++y) {
        float ndc_y = 1.0f - 2.0f * (((float)y + 0.5f) / (float)h);
        for (uint32_t x = 0u; x < w; ++x) {
            float ndc_x = 2.0f * (((float)x + 0.5f) / (float)w) - 1.0f;
            float rd[3];
            for (int k = 0; k < 3; ++k) {
                rd[k] = p->cam_forward[k] +
                        p->cam_right[k] * (ndc_x * c->aspect * c->tan_half_fov) +
                        p->cam_up[k] * (ndc_y * c->tan_half_fov);
            }
            rt_norm3(rd);

            uint32_t idx = y * w + x;
            SageRtHit hit;
            if (sage_rt_scene_trace_ray(c->scene, p->cam_pos, rd, 0.01f, 200.0f, &hit)) {
                c->bufs->gbuf_normal_rough[idx * 4u + 0u] = hit.normal[0];
                c->bufs->gbuf_normal_rough[idx * 4u + 1u] = hit.normal[1];
                c->bufs->gbuf_normal_rough[idx * 4u + 2u] = hit.normal[2];
                c->bufs->gbuf_normal_rough[idx * 4u + 3u] = hit.roughness;

                c->bufs->gbuf_albedo_depth[idx * 4u + 0u] = hit.albedo[0];
                c->bufs->gbuf_albedo_depth[idx * 4u + 1u] = hit.albedo[1];
                c->bufs->gbuf_albedo_depth[idx * 4u + 2u] = hit.albedo[2];
                c->bufs->gbuf_albedo_depth[idx * 4u + 3u] = hit.t;

                c->bk->prim_pos_xyz[idx * 3u + 0u] = hit.position[0];
                c->bk->prim_pos_xyz[idx * 3u + 1u] = hit.position[1];
                c->bk->prim_pos_xyz[idx * 3u + 2u] = hit.position[2];

                /* Reproject hit position into previous frame clip space for 2D motion vectors. */
                const float* m = p->prev_view_proj;
                float px = hit.position[0], py = hit.position[1], pz = hit.position[2];
                float cx = m[0]*px + m[4]*py + m[8]*pz  + m[12];
                float cy = m[1]*px + m[5]*py + m[9]*pz  + m[13];
                float cw = m[3]*px + m[7]*py + m[11]*pz + m[15];
                if (fabsf(cw) > 1e-5f) {
                    float prev_u = (cx / cw) * 0.5f + 0.5f;
                    float prev_v = 0.5f - (cy / cw) * 0.5f;
                    float cur_u = ((float)x + 0.5f) / (float)w;
                    float cur_v = ((float)y + 0.5f) / (float)h;
                    c->bufs->motion_vectors_xy[idx * 2u + 0u] = prev_u - cur_u;
                    c->bufs->motion_vectors_xy[idx * 2u + 1u] = prev_v - cur_v;
                } else {
                    c->bufs->motion_vectors_xy[idx * 2u + 0u] = 0.0f;
                    c->bufs->motion_vectors_xy[idx * 2u + 1u] = 0.0f;
                }

                /* Direct sunlight + hard/soft shadow ray + ambient */
                float ndl = rt_maxf(0.0f, rt_dot3(hit.normal, p->sun_dir));
                float vis = 1.0f;
                if (ndl > 0.001f) {
                    float so[3] = {
                        hit.position[0] + hit.normal[0] * 0.015f,
                        hit.position[1] + hit.normal[1] * 0.015f,
                        hit.position[2] + hit.normal[2] * 0.015f
                    };
                    SageRtHit sh;
                    if (sage_rt_scene_trace_ray(c->scene, so, p->sun_dir, 0.01f, 80.0f, &sh)) {
                        vis = 0.0f;
                    }
                }
                for (int k = 0; k < 3; ++k) {
                    float direct = hit.albedo[k] * (p->sun_color[k] * ndl * vis + 0.14f * p->sky_zenith[k]) +
                                   hit.emissive[k];
                    c->bk->prim_direct_rgb[idx * 3u + 0u + (uint32_t)k] = direct;
                }
            } else {
                float sky[3];
                eval_sky(p, rd, sky);
                c->bufs->gbuf_normal_rough[idx * 4u + 0u] = 0.0f;
                c->bufs->gbuf_normal_rough[idx * 4u + 1u] = 0.0f;
                c->bufs->gbuf_normal_rough[idx * 4u + 2u] = 0.0f;
                c->bufs->gbuf_normal_rough[idx * 4u + 3u] = 1.0f;
                c->bufs->gbuf_albedo_depth[idx * 4u + 0u] = sky[0];
                c->bufs->gbuf_albedo_depth[idx * 4u + 1u] = sky[1];
                c->bufs->gbuf_albedo_depth[idx * 4u + 2u] = sky[2];
                c->bufs->gbuf_albedo_depth[idx * 4u + 3u] = 0.0f;
                c->bufs->motion_vectors_xy[idx * 2u + 0u] = 0.0f;
                c->bufs->motion_vectors_xy[idx * 2u + 1u] = 0.0f;
                c->bk->prim_direct_rgb[idx * 3u + 0u] = sky[0];
                c->bk->prim_direct_rgb[idx * 3u + 1u] = sky[1];
                c->bk->prim_direct_rgb[idx * 3u + 2u] = sky[2];
            }
        }
    }
}

static void cpu_hybrid_rows(uint32_t y0, uint32_t y1, uint32_t tid, void* raw) {
    const CpuRtPassCtx* c = (const CpuRtPassCtx*)raw;
    const SageRtFrameParams* p = c->params;
    uint32_t w = c->bufs->width, h = c->bufs->height;
    (void)tid;

    for (uint32_t y = y0; y < y1; ++y) {
        float ndc_y = 1.0f - 2.0f * (((float)y + 0.5f) / (float)h);
        for (uint32_t x = 0u; x < w; ++x) {
            uint32_t idx = y * w + x;
            float depth = c->bufs->gbuf_albedo_depth[idx * 4u + 3u];
            if (depth <= 0.0f) {
                c->bufs->miss_mask[idx] = 0u;
                c->bufs->noisy_radiance_rgba[idx * 4u + 0u] = c->bk->prim_direct_rgb[idx * 3u + 0u];
                c->bufs->noisy_radiance_rgba[idx * 4u + 1u] = c->bk->prim_direct_rgb[idx * 3u + 1u];
                c->bufs->noisy_radiance_rgba[idx * 4u + 2u] = c->bk->prim_direct_rgb[idx * 3u + 2u];
                c->bufs->noisy_radiance_rgba[idx * 4u + 3u] = 1.0f;
                continue;
            }

            float ndc_x = 2.0f * (((float)x + 0.5f) / (float)w) - 1.0f;
            float view_dir[3];
            for (int k = 0; k < 3; ++k) {
                view_dir[k] = p->cam_forward[k] +
                              p->cam_right[k] * (ndc_x * c->aspect * c->tan_half_fov) +
                              p->cam_up[k] * (ndc_y * c->tan_half_fov);
            }
            rt_norm3(view_dir);

            float n[3] = {
                c->bufs->gbuf_normal_rough[idx * 4u + 0u],
                c->bufs->gbuf_normal_rough[idx * 4u + 1u],
                c->bufs->gbuf_normal_rough[idx * 4u + 2u]
            };
            float rough = c->bufs->gbuf_normal_rough[idx * 4u + 3u];
            const float* pos = &c->bk->prim_pos_xyz[idx * 3u];
            const float* alb = &c->bufs->gbuf_albedo_depth[idx * 4u];

            /* Reflection direction with blue-noise roughness jitter */
            float vn = rt_dot3(view_dir, n);
            float rdir[3] = {
                view_dir[0] - 2.0f * vn * n[0],
                view_dir[1] - 2.0f * vn * n[1],
                view_dir[2] - 2.0f * vn * n[2]
            };
            float jx = (blue_noise_hash(x, y, p->frame_index, 1u) - 0.5f) * rough * 0.45f;
            float jy = (blue_noise_hash(x, y, p->frame_index, 2u) - 0.5f) * rough * 0.45f;
            float jz = (blue_noise_hash(x, y, p->frame_index, 3u) - 0.5f) * rough * 0.45f;
            rdir[0] += jx; rdir[1] += jy; rdir[2] += jz;
            rt_norm3(rdir);
            if (rt_dot3(rdir, n) < 0.02f) {
                rdir[0] = n[0]; rdir[1] = n[1]; rdir[2] = n[2];
            }

            /* Phase 1: Screen-Space March (SSR/SSGI) first! */
            int ssr_hit = 0;
            float refl_rgb[3] = { 0.0f, 0.0f, 0.0f };
            if (p->enable_ssr) {
                for (int step = 1; step <= 14; ++step) {
                    float dist = 0.25f * (float)step;
                    float sp[3] = { pos[0] + rdir[0] * dist, pos[1] + rdir[1] * dist, pos[2] + rdir[2] * dist };
                    float rel[3] = { sp[0] - p->cam_pos[0], sp[1] - p->cam_pos[1], sp[2] - p->cam_pos[2] };
                    float z = rt_dot3(rel, p->cam_forward);
                    if (z <= 0.1f) break;
                    float sx = rt_dot3(rel, p->cam_right) / (z * c->aspect * c->tan_half_fov);
                    float sy = rt_dot3(rel, p->cam_up) / (z * c->tan_half_fov);
                    int px = (int)((sx * 0.5f + 0.5f) * (float)w);
                    int py = (int)((0.5f - sy * 0.5f) * (float)h);
                    if (px < 0 || px >= (int)w || py < 0 || py >= (int)h) break;
                    uint32_t sidx = (uint32_t)py * w + (uint32_t)px;
                    float sd = c->bufs->gbuf_albedo_depth[sidx * 4u + 3u];
                    float ray_len = sqrtf(rt_dot3(rel, rel));
                    if (sd > 0.0f && ray_len > sd + 0.04f && ray_len < sd + 0.55f) {
                        refl_rgb[0] = c->bk->prim_direct_rgb[sidx * 3u + 0u];
                        refl_rgb[1] = c->bk->prim_direct_rgb[sidx * 3u + 1u];
                        refl_rgb[2] = c->bk->prim_direct_rgb[sidx * 3u + 2u];
                        ssr_hit = 1;
                        break;
                    }
                }
            }

            /* Phase 2: On SSR miss, emit miss mask & trace BVH + SAGESDF1 bounce! */
            float sdf_ao = 1.0f;
            if (!ssr_hit) {
                c->bufs->miss_mask[idx] = 1u;
                int trace_this = 1;
                if (p->sparse_quarter) {
                    uint32_t qslot = ((x & 1u) + ((y & 1u) << 1));
                    trace_this = (qslot == (p->frame_index & 3u));
                }
                if (trace_this) {
                    float ro[3] = { pos[0] + n[0] * 0.02f, pos[1] + n[1] * 0.02f, pos[2] + n[2] * 0.02f };
                    SageRtHit bhit;
                    if (sage_rt_scene_trace_ray(c->scene, ro, rdir, 0.01f, 80.0f, &bhit)) {
                        float bndl = rt_maxf(0.0f, rt_dot3(bhit.normal, p->sun_dir));
                        for (int k = 0; k < 3; ++k) {
                            refl_rgb[k] = bhit.albedo[k] * (p->sun_color[k] * bndl + 0.16f * p->sky_zenith[k]) +
                                          bhit.emissive[k];
                        }
                    } else {
                        eval_sky(p, rdir, refl_rgb);
                    }
                } else {
                    eval_sky(p, rdir, refl_rgb);
                }
            } else {
                c->bufs->miss_mask[idx] = 0u;
            }

            /* Coarse SAGESDF1 ambient occlusion / off-screen proximity darkening */
            if (p->enable_sdf_gi && c->scene->has_sdf) {
                float ao_acc = 0.0f;
                for (int s = 1; s <= 3; ++s) {
                    float step_d = 0.25f * (float)s;
                    float qp[3] = { pos[0] + n[0] * step_d, pos[1] + n[1] * step_d, pos[2] + n[2] * step_d };
                    float sd = sage_rt_sdf_sample(&c->scene->sdf, qp);
                    ao_acc += rt_clampf(sd / step_d, 0.0f, 1.0f);
                }
                sdf_ao = 0.35f + 0.65f * (ao_acc / 3.0f);
            }

            /* Schlick Fresnel reflection + diffuse GI combine */
            float ndv = rt_maxf(0.0f, -vn);
            float f0 = 0.04f + 0.55f * (1.0f - rough);
            float fresnel = f0 + (1.0f - f0) * powf(1.0f - ndv, 5.0f);
            float refl_w = rt_clampf(fresnel * (1.0f - rough * 0.72f), 0.03f, 0.85f);

            for (int k = 0; k < 3; ++k) {
                float base = c->bk->prim_direct_rgb[idx * 3u + (uint32_t)k] * sdf_ao;
                float gi_spec = refl_rgb[k] * (refl_w + 0.18f * alb[k] * rough);
                c->bufs->noisy_radiance_rgba[idx * 4u + (uint32_t)k] = base * (1.0f - refl_w * 0.5f) + gi_spec;
            }
            c->bufs->noisy_radiance_rgba[idx * 4u + 3u] = 1.0f;
        }
    }
}

static void* cpu_rt_create(const SageRtConfig* cfg, const SageAllocator* alloc) {
    CpuRtBackend* bk = (CpuRtBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
    if (!bk) return NULL;
    bk->allocator = *alloc;
    bk->job_pool = cfg->job_pool;
    bk->width = cfg->width;
    bk->height = cfg->height;
    size_t n = (size_t)cfg->width * (size_t)cfg->height;
    bk->prim_pos_xyz = (float*)sage_calloc(alloc, n * 3u, sizeof(float));
    bk->prim_direct_rgb = (float*)sage_calloc(alloc, n * 3u, sizeof(float));
    if (!bk->prim_pos_xyz || !bk->prim_direct_rgb) {
        sage_free(alloc, bk->prim_pos_xyz);
        sage_free(alloc, bk->prim_direct_rgb);
        sage_free(alloc, bk);
        return NULL;
    }
    return bk;
}

static void cpu_rt_destroy(void* impl) {
    CpuRtBackend* bk = (CpuRtBackend*)impl;
    if (!bk) return;
    SageAllocator alloc = bk->allocator;
    sage_free(&alloc, bk->prim_pos_xyz);
    sage_free(&alloc, bk->prim_direct_rgb);
    sage_free(&alloc, bk);
}

static SageResult cpu_rt_upload(void* impl, const SageRtScene* scene) {
    (void)impl; (void)scene;
    return SAGE_OK;
}

static SageResult cpu_rt_trace(void* impl,
                               const SageRtScene* scene,
                               const SageRtFrameParams* params,
                               SageRtFrameBuffers* io_buffers,
                               SageRtStats* out_stats) {
    CpuRtBackend* bk = (CpuRtBackend*)impl;
    uint64_t t0 = rt_now_ns();
    CpuRtPassCtx ctx;
    if (!bk || !scene || !params || !io_buffers) return SAGE_ERR_ARGUMENT;
    if (io_buffers->width != bk->width || io_buffers->height != bk->height) return SAGE_ERR_ARGUMENT;

    ctx.bk = bk;
    ctx.scene = scene;
    ctx.params = params;
    ctx.bufs = io_buffers;
    ctx.tan_half_fov = tanf(params->fov_y_rad * 0.5f);
    ctx.aspect = (float)bk->width / (float)(bk->height ? bk->height : 1u);

    if (bk->job_pool) {
        sage_jobs_parallel_for(bk->job_pool, bk->height, 4u, cpu_primary_rows, &ctx);
        sage_jobs_parallel_for(bk->job_pool, bk->height, 4u, cpu_hybrid_rows, &ctx);
    } else {
        cpu_primary_rows(0u, bk->height, 0u, &ctx);
        cpu_hybrid_rows(0u, bk->height, 0u, &ctx);
    }

    uint64_t t1 = rt_now_ns();
    if (out_stats) {
        uint32_t total = bk->width * bk->height;
        uint32_t misses = 0u, ssr_hits = 0u;
        for (uint32_t i = 0u; i < total; ++i) {
            if (io_buffers->gbuf_albedo_depth[i * 4u + 3u] > 0.0f) {
                if (io_buffers->miss_mask[i]) misses++;
                else ssr_hits++;
            }
        }
        out_stats->active_backend = SAGE_RT_BACKEND_CPU_REF;
        out_stats->width = bk->width;
        out_stats->height = bk->height;
        out_stats->total_pixels = total;
        out_stats->ssr_hit_pixels = ssr_hits;
        out_stats->rt_traced_pixels = misses;
        out_stats->bvh_nodes = scene->node_count;
        out_stats->primitives = scene->prim_count;
        out_stats->gpu_bytes_used = 0u;
        out_stats->trace_time_ms = (double)(t1 - t0) / 1e6;
    }
    return SAGE_OK;
}

/* =========================================================================
 * Tier 1 · Vulkan Compute Software RT Backend (Mali-G610 8x8 Workgroups)
 * =========================================================================*/
typedef struct VkRtGpuParams {
    float cam_pos[4];
    float cam_fwd[4];
    float cam_right[4];
    float cam_up[4];
    float sun_dir_fov[4];      /* xyz = sun_dir, w = tan(fov_y/2) */
    float sun_color_aspect[4]; /* rgb = sun_color, w = aspect */
    float sky_zenith[4];
    float sky_horizon[4];
    float prev_vp[16];
    uint32_t dims[4];          /* x=width, y=height, z=frame_idx, w=flags */
    float sdf_min_dim[4];      /* xyz = sdf_min, w = sdf_dim_x */
    float sdf_max_dim[4];      /* xyz = sdf_max, w = sdf_dim_y */
    uint32_t counts[4];        /* x=node_count, y=prim_count, z=sdf_dim_z, w=has_sdf */
} VkRtGpuParams;

typedef struct VkComputeRtBackend {
    SageAllocator allocator;
    SageGpuDevice* gpu;
    uint32_t width;
    uint32_t height;
    SageGpuShader shader;
    SageGpuPipeline pipeline;
    SageGpuBuffer buf_nodes;
    SageGpuBuffer buf_prims;
    SageGpuBuffer buf_sdf;
    SageGpuBuffer buf_params;
    SageGpuBuffer buf_radiance;
    SageGpuBuffer buf_normal_rough;
    SageGpuBuffer buf_albedo_depth;
    SageGpuBuffer buf_motion_miss;
    uint64_t gpu_bytes;
    uint32_t uploaded_nodes;
    uint32_t uploaded_prims;
    float* tmp_motion_miss;
} VkComputeRtBackend;

static void vk_comp_rt_destroy(void* impl) {
    VkComputeRtBackend* bk = (VkComputeRtBackend*)impl;
    if (!bk) return;
    if (bk->gpu) {
        sage_gpu_pipeline_destroy(bk->gpu, bk->pipeline);
        sage_gpu_shader_destroy(bk->gpu, bk->shader);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_nodes);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_prims);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_sdf);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_params);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_radiance);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_normal_rough);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_albedo_depth);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_motion_miss);
    }
    SageAllocator alloc = bk->allocator;
    sage_free(&alloc, bk->tmp_motion_miss);
    sage_free(&alloc, bk);
}

static void* vk_comp_rt_create(const SageRtConfig* cfg, const SageAllocator* alloc) {
    SageGpuInfo info;
    if (!cfg || !cfg->gpu || !cfg->compute_shader || !cfg->compute_shader->spirv_words) {
        return NULL;
    }
    sage_gpu_device_info(cfg->gpu, &info);
    if (info.backend != SAGE_GPU_BACKEND_VULKAN || !info.has_compute) {
        return NULL;
    }

    VkComputeRtBackend* bk = (VkComputeRtBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
    if (!bk) return NULL;
    bk->allocator = *alloc;
    bk->gpu = cfg->gpu;
    bk->width = cfg->width;
    bk->height = cfg->height;

    SageGpuShaderDesc sdesc;
    memset(&sdesc, 0, sizeof(sdesc));
    sdesc.stage = SAGE_GPU_STAGE_COMPUTE;
    sdesc.entry_point = "main";
    sdesc.spirv_words = cfg->compute_shader->spirv_words;
    sdesc.spirv_word_count = cfg->compute_shader->spirv_word_count;
    if (sage_gpu_shader_create(bk->gpu, &sdesc, &bk->shader) != SAGE_OK) {
        vk_comp_rt_destroy(bk);
        return NULL;
    }

    SageGpuComputePipelineDesc pdesc;
    memset(&pdesc, 0, sizeof(pdesc));
    pdesc.compute_shader = bk->shader;
    pdesc.push_constant_size = 0u;
    pdesc.storage_buffer_count = 8u;
    if (sage_gpu_compute_pipeline_create(bk->gpu, &pdesc, &bk->pipeline) != SAGE_OK) {
        vk_comp_rt_destroy(bk);
        return NULL;
    }

    uint64_t npix = (uint64_t)cfg->width * (uint64_t)cfg->height;
    SageGpuBufferDesc bdesc;
    memset(&bdesc, 0, sizeof(bdesc));
    bdesc.usage = SAGE_GPU_BUFFER_STORAGE;
    bdesc.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;

    bdesc.size_bytes = sizeof(VkRtGpuParams);
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_params) != SAGE_OK) goto fail;
    bk->gpu_bytes += bdesc.size_bytes;

    bdesc.size_bytes = npix * 4u * sizeof(float);
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_radiance) != SAGE_OK) goto fail;
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_normal_rough) != SAGE_OK) goto fail;
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_albedo_depth) != SAGE_OK) goto fail;
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_motion_miss) != SAGE_OK) goto fail;
    bk->gpu_bytes += bdesc.size_bytes * 4u;

    bk->tmp_motion_miss = (float*)sage_calloc(alloc, (size_t)npix * 4u, sizeof(float));
    if (!bk->tmp_motion_miss) goto fail;
    return bk;

fail:
    vk_comp_rt_destroy(bk);
    return NULL;
}

static SageResult vk_comp_rt_upload(void* impl, const SageRtScene* scene) {
    VkComputeRtBackend* bk = (VkComputeRtBackend*)impl;
    SageGpuBufferDesc bdesc;
    if (!bk || !scene || scene->node_count == 0u || scene->prim_count == 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    sage_gpu_buffer_destroy(bk->gpu, bk->buf_nodes); bk->buf_nodes = 0u;
    sage_gpu_buffer_destroy(bk->gpu, bk->buf_prims); bk->buf_prims = 0u;
    sage_gpu_buffer_destroy(bk->gpu, bk->buf_sdf);   bk->buf_sdf = 0u;

    memset(&bdesc, 0, sizeof(bdesc));
    bdesc.usage = SAGE_GPU_BUFFER_STORAGE;
    bdesc.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;

    bdesc.size_bytes = (uint64_t)scene->node_count * sizeof(SageRtBvhNode);
    bdesc.initial_data = scene->nodes;
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_nodes) != SAGE_OK) return SAGE_ERR_RENDER;

    bdesc.size_bytes = (uint64_t)scene->prim_count * sizeof(SageRtPrimitive);
    bdesc.initial_data = scene->prims;
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_prims) != SAGE_OK) return SAGE_ERR_RENDER;

    if (scene->has_sdf && scene->sdf.distances) {
        bdesc.size_bytes = (uint64_t)scene->sdf.header.physical_bytes;
        bdesc.initial_data = scene->sdf.distances;
    } else {
        static const float kDummySdf[4] = { 10.0f, 10.0f, 10.0f, 10.0f };
        bdesc.size_bytes = sizeof(kDummySdf);
        bdesc.initial_data = kDummySdf;
    }
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_sdf) != SAGE_OK) return SAGE_ERR_RENDER;

    bk->uploaded_nodes = scene->node_count;
    bk->uploaded_prims = scene->prim_count;
    return SAGE_OK;
}

static SageResult vk_comp_rt_trace(void* impl,
                                   const SageRtScene* scene,
                                   const SageRtFrameParams* params,
                                   SageRtFrameBuffers* io_buffers,
                                   SageRtStats* out_stats) {
    VkComputeRtBackend* bk = (VkComputeRtBackend*)impl;
    VkRtGpuParams gp;
    uint64_t t0 = rt_now_ns();
    if (!bk || !scene || !params || !io_buffers) return SAGE_ERR_ARGUMENT;
    if (!bk->buf_nodes) {
        SageResult ur = vk_comp_rt_upload(bk, scene);
        if (ur != SAGE_OK) return ur;
    }

    memset(&gp, 0, sizeof(gp));
    memcpy(gp.cam_pos, params->cam_pos, sizeof(float) * 3u);
    memcpy(gp.cam_fwd, params->cam_forward, sizeof(float) * 3u);
    memcpy(gp.cam_right, params->cam_right, sizeof(float) * 3u);
    memcpy(gp.cam_up, params->cam_up, sizeof(float) * 3u);
    memcpy(gp.sun_dir_fov, params->sun_dir, sizeof(float) * 3u);
    gp.sun_dir_fov[3] = tanf(params->fov_y_rad * 0.5f);
    memcpy(gp.sun_color_aspect, params->sun_color, sizeof(float) * 3u);
    gp.sun_color_aspect[3] = (float)bk->width / (float)(bk->height ? bk->height : 1u);
    memcpy(gp.sky_zenith, params->sky_zenith, sizeof(float) * 3u);
    memcpy(gp.sky_horizon, params->sky_horizon, sizeof(float) * 3u);
    memcpy(gp.prev_vp, params->prev_view_proj, sizeof(float) * 16u);
    gp.dims[0] = bk->width;
    gp.dims[1] = bk->height;
    gp.dims[2] = params->frame_index;
    gp.dims[3] = (params->enable_ssr ? 1u : 0u) |
                 (params->enable_sdf_gi ? 2u : 0u) |
                 (params->sparse_quarter ? 4u : 0u);
    if (scene->has_sdf) {
        memcpy(gp.sdf_min_dim, scene->sdf.header.aabb_min, sizeof(float) * 3u);
        gp.sdf_min_dim[3] = (float)scene->sdf.header.dim_x;
        memcpy(gp.sdf_max_dim, scene->sdf.header.aabb_max, sizeof(float) * 3u);
        gp.sdf_max_dim[3] = (float)scene->sdf.header.dim_y;
        gp.counts[2] = scene->sdf.header.dim_z;
        gp.counts[3] = 1u;
    }
    gp.counts[0] = bk->uploaded_nodes;
    gp.counts[1] = bk->uploaded_prims;

    if (sage_gpu_buffer_upload(bk->gpu, bk->buf_params, 0u, &gp, sizeof(gp)) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    if (sage_gpu_frame_begin(bk->gpu) != SAGE_OK) return SAGE_ERR_RENDER;
    sage_gpu_cmd_bind_pipeline(bk->gpu, bk->pipeline);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 0u, bk->buf_nodes);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 1u, bk->buf_prims);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 2u, bk->buf_sdf);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 3u, bk->buf_params);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 4u, bk->buf_radiance);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 5u, bk->buf_normal_rough);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 6u, bk->buf_albedo_depth);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 7u, bk->buf_motion_miss);
    /* Mali-G610 oTRM / Best Practices optimal 8x8=64 workgroups (4 Valhall warps). */
    sage_gpu_cmd_dispatch(bk->gpu, (bk->width + 7u) / 8u, (bk->height + 7u) / 8u, 1u);
    if (sage_gpu_frame_end(bk->gpu) != SAGE_OK) return SAGE_ERR_RENDER;

    uint64_t npix = (uint64_t)bk->width * (uint64_t)bk->height;
    uint64_t vec4_bytes = npix * 4u * sizeof(float);
    if (sage_gpu_buffer_readback(bk->gpu, bk->buf_radiance, 0u, io_buffers->noisy_radiance_rgba, vec4_bytes) != SAGE_OK ||
        sage_gpu_buffer_readback(bk->gpu, bk->buf_normal_rough, 0u, io_buffers->gbuf_normal_rough, vec4_bytes) != SAGE_OK ||
        sage_gpu_buffer_readback(bk->gpu, bk->buf_albedo_depth, 0u, io_buffers->gbuf_albedo_depth, vec4_bytes) != SAGE_OK ||
        sage_gpu_buffer_readback(bk->gpu, bk->buf_motion_miss, 0u, bk->tmp_motion_miss, vec4_bytes) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    uint32_t misses = 0u, ssr_hits = 0u;
    for (uint64_t i = 0u; i < npix; ++i) {
        io_buffers->motion_vectors_xy[i * 2u + 0u] = bk->tmp_motion_miss[i * 4u + 0u];
        io_buffers->motion_vectors_xy[i * 2u + 1u] = bk->tmp_motion_miss[i * 4u + 1u];
        uint8_t m = (bk->tmp_motion_miss[i * 4u + 2u] > 0.5f) ? 1u : 0u;
        io_buffers->miss_mask[i] = m;
        if (io_buffers->gbuf_albedo_depth[i * 4u + 3u] > 0.0f) {
            if (m) misses++; else ssr_hits++;
        }
    }

    uint64_t t1 = rt_now_ns();
    if (out_stats) {
        out_stats->active_backend = SAGE_RT_BACKEND_VK_COMPUTE;
        out_stats->width = bk->width;
        out_stats->height = bk->height;
        out_stats->total_pixels = (uint32_t)npix;
        out_stats->ssr_hit_pixels = ssr_hits;
        out_stats->rt_traced_pixels = misses;
        out_stats->bvh_nodes = bk->uploaded_nodes;
        out_stats->primitives = bk->uploaded_prims;
        out_stats->gpu_bytes_used = bk->gpu_bytes +
            (uint64_t)bk->uploaded_nodes * sizeof(SageRtBvhNode) +
            (uint64_t)bk->uploaded_prims * sizeof(SageRtPrimitive);
        out_stats->trace_time_ms = (double)(t1 - t0) / 1e6;
    }
    return SAGE_OK;
}

/* =========================================================================
 * Pluggable Backend Registry & SageRayTracer Lifecycle
 * =========================================================================*/
static const SageRayTracerOps kCpuRtOps = {
    SAGE_RT_BACKEND_CPU_REF, "cpu_ref",
    cpu_rt_create, cpu_rt_destroy, cpu_rt_upload, cpu_rt_trace
};

static const SageRayTracerOps kVkComputeRtOps = {
    SAGE_RT_BACKEND_VK_COMPUTE, "vk_compute",
    vk_comp_rt_create, vk_comp_rt_destroy, vk_comp_rt_upload, vk_comp_rt_trace
};

#define SAGE_RT_MAX_PLUGINS 8u
static SageRayTracerOps g_rt_plugins[SAGE_RT_MAX_PLUGINS];
static uint32_t g_rt_plugin_count = 0u;

SageResult sage_rt_register_backend(const SageRayTracerOps* ops) {
    if (!ops || !ops->create || !ops->destroy || !ops->trace_frame ||
        ops->kind == SAGE_RT_BACKEND_AUTO) {
        return SAGE_ERR_ARGUMENT;
    }
    for (uint32_t i = 0u; i < g_rt_plugin_count; ++i) {
        if (g_rt_plugins[i].kind == ops->kind) {
            g_rt_plugins[i] = *ops;
            return SAGE_OK;
        }
    }
    if (g_rt_plugin_count >= SAGE_RT_MAX_PLUGINS) return SAGE_ERR_LIMIT;
    g_rt_plugins[g_rt_plugin_count++] = *ops;
    return SAGE_OK;
}

static const SageRayTracerOps* find_rt_ops(SageRtBackendKind kind) {
    for (uint32_t i = 0u; i < g_rt_plugin_count; ++i) {
        if (g_rt_plugins[i].kind == kind) return &g_rt_plugins[i];
    }
    if (kind == SAGE_RT_BACKEND_VK_COMPUTE) return &kVkComputeRtOps;
    if (kind == SAGE_RT_BACKEND_CPU_REF) return &kCpuRtOps;
    return NULL;
}

struct SageRayTracer {
    SageAllocator allocator;
    const SageRayTracerOps* ops;
    void* impl;
    SageRtStats last_stats;
};

SageRtConfig sage_rt_config_default(void) {
    SageRtConfig c;
    memset(&c, 0, sizeof(c));
    c.preferred_backend = SAGE_RT_BACKEND_AUTO;
    c.width = 240u;
    c.height = 135u;
    return c;
}

SageRayTracer* sage_rt_create(const SageRtConfig* config, const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageRtConfig cfg = config ? *config : sage_rt_config_default();
    if (cfg.width == 0u || cfg.height == 0u) return NULL;

    SageRtBackendKind order[5];
    uint32_t count = 0u;
    if (cfg.preferred_backend == SAGE_RT_BACKEND_AUTO) {
        order[count++] = SAGE_RT_BACKEND_VK_HW_RQ;
        order[count++] = SAGE_RT_BACKEND_METAL;
        order[count++] = SAGE_RT_BACKEND_VK_COMPUTE;
        order[count++] = SAGE_RT_BACKEND_CPU_REF;
    } else {
        order[count++] = cfg.preferred_backend;
    }

    for (uint32_t i = 0u; i < count; ++i) {
        const SageRayTracerOps* ops = find_rt_ops(order[i]);
        if (!ops) continue;
        void* impl = ops->create(&cfg, &alloc);
        if (impl) {
            SageRayTracer* rt = (SageRayTracer*)sage_calloc(&alloc, 1u, sizeof(*rt));
            if (!rt) {
                ops->destroy(impl);
                return NULL;
            }
            rt->allocator = alloc;
            rt->ops = ops;
            rt->impl = impl;
            rt->last_stats.active_backend = ops->kind;
            rt->last_stats.width = cfg.width;
            rt->last_stats.height = cfg.height;
            return rt;
        }
    }
    return NULL;
}

void sage_rt_destroy(SageRayTracer* rt) {
    if (!rt) return;
    if (rt->ops && rt->ops->destroy && rt->impl) {
        rt->ops->destroy(rt->impl);
    }
    SageAllocator alloc = rt->allocator;
    sage_free(&alloc, rt);
}

SageResult sage_rt_upload_scene(SageRayTracer* rt, const SageRtScene* scene) {
    if (!rt || !scene) return SAGE_ERR_ARGUMENT;
    if (rt->ops->upload_scene) return rt->ops->upload_scene(rt->impl, scene);
    return SAGE_OK;
}

SageResult sage_rt_trace_frame(SageRayTracer* rt,
                               const SageRtScene* scene,
                               const SageRtFrameParams* params,
                               SageRtFrameBuffers* out_buffers) {
    if (!rt || !scene || !params || !out_buffers) return SAGE_ERR_ARGUMENT;
    return rt->ops->trace_frame(rt->impl, scene, params, out_buffers, &rt->last_stats);
}

void sage_rt_get_stats(const SageRayTracer* rt, SageRtStats* out_stats) {
    if (!rt || !out_stats) return;
    *out_stats = rt->last_stats;
}

SageResult sage_rt_buffers_alloc(uint32_t width,
                                 uint32_t height,
                                 const SageAllocator* allocator,
                                 SageRtFrameBuffers* out_buffers) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    if (!out_buffers || width == 0u || height == 0u) return SAGE_ERR_ARGUMENT;
    memset(out_buffers, 0, sizeof(*out_buffers));
    size_t n = (size_t)width * (size_t)height;
    out_buffers->width = width;
    out_buffers->height = height;
    out_buffers->noisy_radiance_rgba = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->gbuf_normal_rough   = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->gbuf_albedo_depth   = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->motion_vectors_xy   = (float*)sage_calloc(&alloc, n * 2u, sizeof(float));
    out_buffers->miss_mask           = (uint8_t*)sage_calloc(&alloc, n, sizeof(uint8_t));
    if (!out_buffers->noisy_radiance_rgba || !out_buffers->gbuf_normal_rough ||
        !out_buffers->gbuf_albedo_depth || !out_buffers->motion_vectors_xy ||
        !out_buffers->miss_mask) {
        sage_rt_buffers_free(out_buffers, &alloc);
        return SAGE_ERR_NOMEM;
    }
    return SAGE_OK;
}

void sage_rt_buffers_free(SageRtFrameBuffers* b, const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    if (!b) return;
    sage_free(&alloc, b->noisy_radiance_rgba);
    sage_free(&alloc, b->gbuf_normal_rough);
    sage_free(&alloc, b->gbuf_albedo_depth);
    sage_free(&alloc, b->motion_vectors_xy);
    sage_free(&alloc, b->miss_mask);
    memset(b, 0, sizeof(*b));
}

static uint8_t aces_to_srgb_u8(float x) {
    float v = x < 0.0f ? 0.0f : x;
    float num = v * (2.51f * v + 0.03f);
    float den = v * (2.43f * v + 0.59f) + 0.14f;
    float tm = rt_clampf(num / den, 0.0f, 1.0f);
    float srgb = powf(tm, 1.0f / 2.2f);
    return (uint8_t)(rt_clampf(srgb, 0.0f, 1.0f) * 255.0f + 0.5f);
}

void sage_rt_tonemap_to_rgba8(const float* hdr_rgba,
                              uint32_t width,
                              uint32_t height,
                              float exposure,
                              uint8_t* out_rgba8) {
    size_t n = (size_t)width * (size_t)height;
    if (!hdr_rgba || !out_rgba8) return;
    for (size_t i = 0u; i < n; ++i) {
        out_rgba8[i * 4u + 0u] = aces_to_srgb_u8(hdr_rgba[i * 4u + 0u] * exposure);
        out_rgba8[i * 4u + 1u] = aces_to_srgb_u8(hdr_rgba[i * 4u + 1u] * exposure);
        out_rgba8[i * 4u + 2u] = aces_to_srgb_u8(hdr_rgba[i * 4u + 2u] * exposure);
        out_rgba8[i * 4u + 3u] = 255u;
    }
}
