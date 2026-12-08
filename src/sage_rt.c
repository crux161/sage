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

    /* M18 shared SageMaterialLib table (0-based arrays; prims store 1-based slot in v2[3]) */
    const SageMaterialLib* material_lib;
    SageMaterialHandle* mat_handles;
    SageMaterialDesc* mat_descs;
    SageMaterialGpu* mat_gpus;
    uint32_t mat_count;
    uint32_t mat_cap;
    uint64_t revision;
    int has_dispersion;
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
    sage_free(&alloc, scene->mat_handles);
    sage_free(&alloc, scene->mat_descs);
    sage_free(&alloc, scene->mat_gpus);
    sage_free(&alloc, scene);
}

void sage_rt_scene_clear(SageRtScene* scene) {
    if (!scene) return;
    ++scene->revision;
    scene->prim_count = 0u;
    scene->node_count = 0u;
    scene->mat_count = 0u;
    scene->has_dispersion = 0;
    if (scene->has_sdf) {
        sage_rt_sdf_destroy(&scene->sdf);
        scene->has_sdf = 0;
    }
}

SageResult sage_rt_scene_set_material_lib(SageRtScene* scene, const SageMaterialLib* lib) {
    if (!scene) return SAGE_ERR_ARGUMENT;
    scene->material_lib = lib;
    return SAGE_OK;
}

const SageMaterialLib* sage_rt_scene_material_lib(const SageRtScene* scene) {
    return scene ? scene->material_lib : NULL;
}

static SageResult scene_intern_material(SageRtScene* s,
                                        SageMaterialHandle handle,
                                        uint32_t* out_slot_1based,
                                        SageMaterialDesc* out_desc) {
    if (!s || !s->material_lib || handle == SAGE_MATERIAL_INVALID_HANDLE || !out_slot_1based) {
        return SAGE_ERR_ARGUMENT;
    }
    const SageMaterialDesc* d = sage_material_lib_get(s->material_lib, handle);
    if (!d) return SAGE_ERR_ARGUMENT;

    for (uint32_t i = 0u; i < s->mat_count; ++i) {
        if (s->mat_handles[i] == handle) {
            s->mat_descs[i] = *d;
            sage_material_pack_gpu(d, &s->mat_gpus[i]);
            *out_slot_1based = i + 1u;
            if (out_desc) *out_desc = *d;
            return SAGE_OK;
        }
    }

    if (s->mat_count >= s->mat_cap) {
        uint32_t nc = s->mat_cap ? s->mat_cap * 2u : 16u;
        SageMaterialHandle* nh = (SageMaterialHandle*)sage_realloc(&s->allocator, s->mat_handles, (size_t)nc * sizeof(*nh));
        SageMaterialDesc* nd   = (SageMaterialDesc*)sage_realloc(&s->allocator, s->mat_descs, (size_t)nc * sizeof(*nd));
        SageMaterialGpu* ng    = (SageMaterialGpu*)sage_realloc(&s->allocator, s->mat_gpus, (size_t)nc * sizeof(*ng));
        if (!nh || !nd || !ng) {
            if (nh) s->mat_handles = nh;
            if (nd) s->mat_descs = nd;
            if (ng) s->mat_gpus = ng;
            return SAGE_ERR_NOMEM;
        }
        s->mat_handles = nh;
        s->mat_descs = nd;
        s->mat_gpus = ng;
        s->mat_cap = nc;
    }

    uint32_t idx = s->mat_count++;
    s->mat_handles[idx] = handle;
    s->mat_descs[idx] = *d;
    sage_material_pack_gpu(d, &s->mat_gpus[idx]);
    *out_slot_1based = idx + 1u;
    if (out_desc) *out_desc = *d;
    return SAGE_OK;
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

static void prim_apply_mat_fallback(SageRtPrimitive* p,
                                    SageRtPrimType ptype,
                                    const SageMaterialDesc* d,
                                    uint32_t slot_1based) {
    p->v2[3] = (float)slot_1based;
    p->albedo_roughness[0] = d->base_color[0] * d->base_weight;
    p->albedo_roughness[1] = d->base_color[1] * d->base_weight;
    p->albedo_roughness[2] = d->base_color[2] * d->base_weight;
    p->albedo_roughness[3] = rt_clampf(d->roughness, 0.04f, 1.0f);
    p->emissive_meta[0] = d->emissive_color[0] * d->emissive_strength;
    p->emissive_meta[1] = d->emissive_color[1] * d->emissive_strength;
    p->emissive_meta[2] = d->emissive_color[2] * d->emissive_strength;
    p->emissive_meta[3] = sage_rt_pack_meta(ptype, d->metallic);
}

SageResult sage_rt_scene_add_sphere_mat(SageRtScene* scene,
                                        const float center[3],
                                        float radius,
                                        SageMaterialHandle material) {
    SageRtPrimitive p;
    SageMaterialDesc d;
    uint32_t slot = 0u;
    if (!scene || !center || radius <= 0.0f) return SAGE_ERR_ARGUMENT;
    SageResult r = scene_intern_material(scene, material, &slot, &d);
    if (r != SAGE_OK) return r;
    memset(&p, 0, sizeof(p));
    p.v0[0] = center[0]; p.v0[1] = center[1]; p.v0[2] = center[2]; p.v0[3] = radius;
    prim_apply_mat_fallback(&p, SAGE_RT_PRIM_SPHERE, &d, slot);
    return scene_push_prim(scene, &p);
}

SageResult sage_rt_scene_add_box_mat(SageRtScene* scene,
                                     const float aabb_min[3],
                                     const float aabb_max[3],
                                     SageMaterialHandle material) {
    SageRtPrimitive p;
    SageMaterialDesc d;
    uint32_t slot = 0u;
    if (!scene || !aabb_min || !aabb_max) return SAGE_ERR_ARGUMENT;
    SageResult r = scene_intern_material(scene, material, &slot, &d);
    if (r != SAGE_OK) return r;
    memset(&p, 0, sizeof(p));
    p.v0[0] = aabb_min[0]; p.v0[1] = aabb_min[1]; p.v0[2] = aabb_min[2];
    p.v1[0] = aabb_max[0]; p.v1[1] = aabb_max[1]; p.v1[2] = aabb_max[2];
    prim_apply_mat_fallback(&p, SAGE_RT_PRIM_BOX, &d, slot);
    return scene_push_prim(scene, &p);
}

SageResult sage_rt_scene_add_triangle_mat(SageRtScene* scene,
                                          const float p0[3],
                                          const float p1[3],
                                          const float p2[3],
                                          SageMaterialHandle material) {
    SageRtPrimitive p;
    SageMaterialDesc d;
    uint32_t slot = 0u;
    if (!scene || !p0 || !p1 || !p2) return SAGE_ERR_ARGUMENT;
    SageResult r = scene_intern_material(scene, material, &slot, &d);
    if (r != SAGE_OK) return r;
    memset(&p, 0, sizeof(p));
    memcpy(p.v0, p0, sizeof(float) * 3u);
    memcpy(p.v1, p1, sizeof(float) * 3u);
    memcpy(p.v2, p2, sizeof(float) * 3u);
    prim_apply_mat_fallback(&p, SAGE_RT_PRIM_TRIANGLE, &d, slot);
    return scene_push_prim(scene, &p);
}

SageResult sage_rt_scene_add_mesh_mat(SageRtScene* scene,
                                      const SageMeshVertex* vertices,
                                      uint32_t vertex_count,
                                      const uint32_t* indices,
                                      uint32_t index_count,
                                      const SageTransform* xf,
                                      SageMaterialHandle material) {
    SageTransform id;
    uint32_t i;
    if (!scene || !vertices || !indices || index_count < 3u) return SAGE_ERR_ARGUMENT;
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
        SageResult r = sage_rt_scene_add_triangle_mat(scene, tp[0], tp[1], tp[2], material);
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
    /* Reject stale material handles before changing any scene table. */
    for (uint32_t i = 0; scene->material_lib && i < scene->mat_count; ++i) {
        if (!sage_material_lib_valid(scene->material_lib,scene->mat_handles[i])) return SAGE_ERR_ARGUMENT;
    }
    /* Re-sync packed material tables from bound SageMaterialLib so live edits propagate. */
    if (scene->material_lib && scene->mat_count > 0u) {
        for (uint32_t i = 0u; i < scene->mat_count; ++i) {
            const SageMaterialDesc* d = sage_material_lib_get(scene->material_lib, scene->mat_handles[i]);
            if (d) {
                scene->mat_descs[i] = *d;
                sage_material_pack_gpu(d, &scene->mat_gpus[i]);
            }
        }
    }
    scene->has_dispersion = 0;
    for (uint32_t i=0;i<scene->mat_count;++i) if (scene->mat_gpus[i].emissive_disp[3]>0.001f) scene->has_dispersion = 1;
    for (uint32_t i=0;i<scene->prim_count;++i) {
        SageRtPrimitive* prim = &scene->prims[i];
        uint32_t idx = (uint32_t)(prim->v2[3]+0.5f);
        if (idx && idx<=scene->mat_count) {
            const SageMaterialGpu* m = scene->mat_gpus+idx-1;
            memcpy(prim->albedo_roughness,m->base_color_metallic,3*sizeof(float));
            prim->albedo_roughness[3]=m->rough_aniso[0];
            memcpy(prim->emissive_meta,m->emissive_disp,3*sizeof(float));
        }
    }
    if (scene->prim_count == 0u) {
        scene->node_count = 0u;
        ++scene->revision;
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
    ++scene->revision;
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
    ++scene->revision;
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
uint32_t sage_rt_scene_material_count(const SageRtScene* s) { return s ? s->mat_count : 0u; }
const SageMaterialGpu* sage_rt_scene_materials_gpu(const SageRtScene* s) { return s ? s->mat_gpus : NULL; }
uint64_t sage_rt_scene_revision(const SageRtScene* scene) { return scene ? scene->revision : 0; }
const SageMaterialDesc* sage_rt_scene_materials_desc(const SageRtScene* s) { return s ? s->mat_descs : NULL; }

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
                          float* out_t, float out_n[3], int* out_front) {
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
        *out_front = rt_dot3(out_n, rd) < 0.0f;
        return 1;
    } else if (type == SAGE_RT_PRIM_BOX) {
        float inv_d[3] = {
            fabsf(rd[0]) > 1e-7f ? 1.0f / rd[0] : 1e7f,
            fabsf(rd[1]) > 1e-7f ? 1.0f / rd[1] : 1e7f,
            fabsf(rd[2]) > 1e-7f ? 1.0f / rd[2] : 1e7f
        };
        float t_enter = -1e30f, t_exit = 1e30f;
        int enter_axis = 0, exit_axis = 0;
        float enter_sign = -1.0f, exit_sign = 1.0f;
        for (int k = 0; k < 3; ++k) {
            float a = (p->v0[k] - ro[k]) * inv_d[k];
            float b = (p->v1[k] - ro[k]) * inv_d[k];
            float lo = a < b ? a : b;
            float hi = a > b ? a : b;
            if (lo > t_enter) {
                t_enter = lo;
                enter_axis = k;
                enter_sign = (a < b) ? -1.0f : 1.0f;
            }
            if (hi < t_exit) {
                t_exit = hi;
                exit_axis = k;
                exit_sign = (a < b) ? 1.0f : -1.0f;
            }
        }
        if (t_exit < t_enter || t_exit < t_min || t_enter > t_max) return 0;
        float hit_t;
        int hit_axis;
        float hit_sign;
        if (t_enter >= t_min) {
            hit_t = t_enter; hit_axis = enter_axis; hit_sign = enter_sign;
        } else if (t_exit <= t_max) {
            hit_t = t_exit; hit_axis = exit_axis; hit_sign = exit_sign;
        } else {
            return 0;
        }
        *out_t = hit_t;
        out_n[0] = out_n[1] = out_n[2] = 0.0f;
        out_n[hit_axis] = hit_sign;
        *out_front = rt_dot3(out_n, rd) < 0.0f;
        return 1;
    } else {
        /* Project along the dominant ray axis and test shared 2D edges.
         * Double edge products keep adjacent triangles closed at diagonals;
         * geometric winding remains available to the medium stack. */
        int z=0;
        if (fabsf(rd[1])>fabsf(rd[z])) z=1;
        if (fabsf(rd[2])>fabsf(rd[z])) z=2;
        if (rd[z]==0) return 0;
        int x=(z+1)%3,y=(z+2)%3;
        double sx=-(double)rd[x]/rd[z],sy=-(double)rd[y]/rd[z];
        const float* vertices[3]={p->v0,p->v1,p->v2};
        double q[3][3];
        for (int i=0;i<3;++i) {
            double dz=(double)vertices[i][z]-ro[z];
            q[i][0]=((double)vertices[i][x]-ro[x])+sx*dz;
            q[i][1]=((double)vertices[i][y]-ro[y])+sy*dz;
            q[i][2]=dz/rd[z];
        }
        double e[3]={q[1][0]*q[2][1]-q[1][1]*q[2][0],
                     q[2][0]*q[0][1]-q[2][1]*q[0][0],
                     q[0][0]*q[1][1]-q[0][1]*q[1][0]};
        if ((e[0]<0 || e[1]<0 || e[2]<0) && (e[0]>0 || e[1]>0 || e[2]>0)) return 0;
        double det=e[0]+e[1]+e[2];
        if (det==0) return 0;
        float t=(float)((e[0]*q[0][2]+e[1]*q[1][2]+e[2]*q[2][2])/det);
        if (t<t_min || t>t_max) return 0;
        *out_t=t;
        float edge1[3],edge2[3];
        for(int i=0;i<3;++i) {edge1[i]=p->v1[i]-p->v0[i];edge2[i]=p->v2[i]-p->v0[i];}
        rt_cross3(edge1,edge2,out_n);rt_norm3(out_n);
        /* Front = counter-clockwise (outward-wound) side. The normal is the geometric
         * winding normal (not face-forwarded); sage_rt_hit_outward_normal() handles both. */
        *out_front = rt_dot3(out_n, rd) < 0.0f;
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
    int best_front = 1;
    uint32_t best_prim = UINT32_MAX;

    while (sp > 0) {
        const SageRtBvhNode* n = &scene->nodes[stack[--sp]];
        if (n->count > 0u) {
            for (uint32_t i = 0u; i < n->count; ++i) {
                uint32_t pidx = n->left_or_first + i;
                float t = 0.0f, nrm[3];
                int front = 1;
                if (intersect_prim(&scene->prims[pidx], origin, dir, t_min, best_t, &t, nrm, &front)) {
                    best_front = front;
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
    out_hit->material_index = (uint32_t)(pr->v2[3] + 0.5f);
    out_hit->front_face = best_front;
    return 1;
}

void sage_rt_hit_outward_normal(const SageRtHit* hit, const float dir[3], float out_n[3]) {
    float s;
    if (!hit || !dir || !out_n) return;
    /* Face-forward first, then flip back outward when the ray struck the inside.
     * Works whether `normal` is the winding normal or face-forwarded. */
    s = (rt_dot3(hit->normal, dir) > 0.0f) ? -1.0f : 1.0f;
    if (!hit->front_face) s = -s;
    out_n[0] = hit->normal[0] * s;
    out_n[1] = hit->normal[1] * s;
    out_n[2] = hit->normal[2] * s;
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
    uint32_t* prim_mat_idx; /* M18: 0 = legacy inline, 1..N = 1-based SageMaterialGpu slot */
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

/* =========================================================================
 * M18 Shared Full-Spectrum BSDF / BTDF / BSSRDF Helpers (Tier 0 CPU)
 *   - Coherent 1-SPP evaluator matches Tier 1 VK Compute & Tier 3 Metal 3 1:1
 *   - Multi-SPP NEE + MIS + Nested IOR + Random-Walk BSSRDF reference path tracer
 * =========================================================================*/
static uint8_t rt_classify_lobe_gpu(const SageMaterialGpu* m) {
    if (!m) return (uint8_t)SAGE_RT_LOBE_DIFFUSE;
    if (m->sheen_trans[2] > 0.15f) return (uint8_t)SAGE_RT_LOBE_TRANSMISSION;
    if (m->coat_tint_weight[3] > 0.15f) return (uint8_t)SAGE_RT_LOBE_CLEARCOAT;
    if (m->sss_col_weight[3] > 0.15f) return (uint8_t)SAGE_RT_LOBE_SUBSURFACE;
    if (m->sheen_col_weight[3] > 0.15f) return (uint8_t)SAGE_RT_LOBE_SHEEN;
    if (m->base_color_metallic[3] > 0.5f || m->rough_aniso[0] < 0.25f) return (uint8_t)SAGE_RT_LOBE_SPECULAR;
    return (uint8_t)SAGE_RT_LOBE_DIFFUSE;
}

static void rt_build_onb(const float n[3], float aniso_rot, float t_out[3], float b_out[3]) {
    float s = (n[2] >= 0.0f) ? 1.0f : -1.0f;
    float a = -1.0f / (s + n[2]);
    float b = n[0] * n[1] * a;
    float t0[3] = { 1.0f + s * n[0] * n[0] * a, s * b, -s * n[0] };
    float b0[3] = { b, s + n[1] * n[1] * a, -n[1] };
    if (fabsf(aniso_rot) > 1e-4f) {
        float cr = cosf(aniso_rot), sr = sinf(aniso_rot);
        for (int k = 0; k < 3; ++k) {
            t_out[k] = t0[k] * cr + b0[k] * sr;
            b_out[k] = -t0[k] * sr + b0[k] * cr;
        }
    } else {
        memcpy(t_out, t0, sizeof(float) * 3u);
        memcpy(b_out, b0, sizeof(float) * 3u);
    }
}

static float rt_pow5(float x) {
    float m = rt_clampf(1.0f - x, 0.0f, 1.0f);
    float m2 = m * m;
    return m2 * m2 * m;
}

static float rt_ggx_smith_g2_aniso(const float v[3], const float l[3],
                                   const float t[3], const float b[3], const float n[3],
                                   float ax, float ay) {
    float nv = rt_maxf(rt_dot3(n, v), 1e-4f);
    float nl = rt_maxf(rt_dot3(n, l), 1e-4f);
    float tv = rt_dot3(t, v), bv = rt_dot3(b, v);
    float tl = rt_dot3(t, l), bl = rt_dot3(b, l);
    float lv = nl * sqrtf(ax * ax * tv * tv + ay * ay * bv * bv + nv * nv);
    float ll = nv * sqrtf(ax * ax * tl * tl + ay * ay * bl * bl + nl * nl);
    return (2.0f * nl * nv) / rt_maxf(lv + ll, 1e-5f);
}

static void rt_eval_fresnel_f82(float cos_t, const float f0[3], const float f82[3], float out[3]) {
    const float mu_bar = 1.0f / 7.0f;
    const float om_bar = 6.0f / 7.0f;
    const float p5_bar = om_bar * om_bar * om_bar * om_bar * om_bar;
    const float denom = mu_bar * p5_bar * om_bar;
    float mu = rt_clampf(cos_t, 0.0f, 1.0f);
    float om = 1.0f - mu;
    float om5 = om * om * om * om * om;
    float om6 = om5 * om;
    for (int k = 0; k < 3; ++k) {
        float r0 = rt_clampf(f0[k], 0.0f, 1.0f);
        float t82 = rt_clampf(f82[k], 0.0f, 1.0f);
        float f_bar = r0 + (1.0f - r0) * p5_bar;
        float b = f_bar * (1.0f - t82) / denom;
        out[k] = rt_clampf(r0 + (1.0f - r0) * om5 - b * mu * om6, 0.0f, 1.0f);
    }
}

static int rt_refract_vec(const float inc[3], const float n[3], float eta, float out[3]) {
    float cosi = rt_dot3(inc, n);
    float k = 1.0f - eta * eta * (1.0f - cosi * cosi);
    if (k < 0.0f) return 0;
    float sq = sqrtf(k);
    for (int c = 0; c < 3; ++c) {
        out[c] = eta * inc[c] - (eta * cosi + sq) * n[c];
    }
    rt_norm3(out);
    return 1;
}

static float rt_cauchy_ior(float ior_d, float dispersion, float lam_nm) {
    if (dispersion <= 1e-6f) return rt_maxf(ior_d, 1.0f);
    const float inv_c2 = 1.0f / (656.3f * 656.3f);
    const float inv_d2 = 1.0f / (587.6f * 587.6f);
    const float inv_f2 = 1.0f / (486.1f * 486.1f);
    float dn = (rt_maxf(ior_d, 1.0f) - 1.0f) * (dispersion / 20.0f);
    float B = dn / (inv_f2 - inv_c2);
    return rt_maxf(1.0f, rt_maxf(ior_d, 1.0f) + B * (1.0f / (lam_nm * lam_nm) - inv_d2));
}

static void rt_eval_direct_surface(const SageRtScene* scene,
                                   const SageRtFrameParams* p,
                                   const float pos[3],
                                   const float nrm[3],
                                   const float view_dir[3],
                                   uint32_t mat_idx,
                                   const float fallback_alb[3],
                                   const float fallback_em[3],
                                   float sdf_ao,
                                   int do_shadow,
                                   float out_diff[3],
                                   float out_spec[3]) {
    out_diff[0] = out_diff[1] = out_diff[2] = 0.0f;
    out_spec[0] = out_spec[1] = out_spec[2] = 0.0f;

    float L[3] = { p->sun_dir[0], p->sun_dir[1], p->sun_dir[2] };
    rt_norm3(L);
    float V[3] = { -view_dir[0], -view_dir[1], -view_dir[2] };
    float ndl = rt_maxf(0.0f, rt_dot3(nrm, L));
    float ndv = rt_maxf(1e-4f, rt_dot3(nrm, V));

    float vis = 1.0f;
    if (do_shadow && ndl > 0.001f) {
        float so[3] = { pos[0] + nrm[0] * 0.015f, pos[1] + nrm[1] * 0.015f, pos[2] + nrm[2] * 0.015f };
        SageRtHit sh;
        if (sage_rt_scene_trace_ray(scene, so, L, 0.008f, 120.0f, &sh)) {
            if (sh.material_index > 0u && sh.material_index <= scene->mat_count) {
                float tr = scene->mat_gpus[sh.material_index - 1u].sheen_trans[2];
                vis = tr * 0.75f; /* Caustic/transmissive shadow attenuation */
            } else {
                vis = 0.0f;
            }
        }
    }

    if (mat_idx == 0u || mat_idx > scene->mat_count) {
        for (int k = 0; k < 3; ++k) {
            out_diff[k] = fallback_em[k] +
                fallback_alb[k] * (p->sun_color[k] * ndl * vis + 0.16f * p->sky_horizon[k] * sdf_ao);
        }
        return;
    }

    const SageMaterialGpu* m = &scene->mat_gpus[mat_idx - 1u];
    const float* base_col = m->base_color_metallic;
    float metallic = m->base_color_metallic[3];
    float rough = rt_clampf(m->rough_aniso[0], 0.04f, 1.0f);
    float diff_rough = m->rough_aniso[1];
    float aniso = m->rough_aniso[2];
    float aniso_rot = m->rough_aniso[3];
    float ior = rt_maxf(m->spec_tint_ior[3], 1.0f);
    float spec_level = m->f82_spec_level[3];
    float coat_w = m->coat_tint_weight[3];
    float coat_rough = rt_clampf(m->coat_irid[0], 0.04f, 1.0f);
    float coat_ior = rt_maxf(m->coat_irid[1], 1.0f);
    float irid = m->coat_irid[2];
    float irid_thick = m->coat_irid[3];
    float irid_ior = rt_maxf(m->sheen_trans[1], 1.0f);
    float sheen_w = m->sheen_col_weight[3];
    float sheen_rough = rt_clampf(m->sheen_trans[0], 0.04f, 1.0f);
    float trans = m->sheen_trans[2];
    float sss_w = m->sss_col_weight[3];
    float sss_g = m->sss_rad_aniso[3];

    float T[3], B[3];
    rt_build_onb(nrm, aniso_rot, T, B);

    float aspect_a = sqrtf(rt_maxf(0.01f, 1.0f - 0.9f * fabsf(aniso)));
    float a = rough * rough;
    float ax = (aniso >= 0.0f) ? (a / aspect_a) : (a * aspect_a);
    float ay = (aniso >= 0.0f) ? (a * aspect_a) : (a / aspect_a);
    ax = rt_clampf(ax, 0.002f, 1.0f);
    ay = rt_clampf(ay, 0.002f, 1.0f);

    float H[3] = { V[0] + L[0], V[1] + L[1], V[2] + L[2] };
    rt_norm3(H);
    float ndh = rt_maxf(rt_dot3(nrm, H), 1e-4f);
    float vdh = rt_maxf(rt_dot3(V, H), 1e-4f);

    float f0_scalar = ((ior - 1.0f) / (ior + 1.0f));
    f0_scalar = f0_scalar * f0_scalar * spec_level;
    float f0_d[3], F_d[3], F_c[3], F_base[3];
    float p5_h = rt_pow5(vdh);
    for (int k = 0; k < 3; ++k) {
        f0_d[k] = rt_minf(f0_scalar * m->spec_tint_ior[k], 1.0f);
        F_d[k] = f0_d[k] + (1.0f - f0_d[k]) * p5_h;
    }
    rt_eval_fresnel_f82(vdh, base_col, m->f82_spec_level, F_c);
    for (int k = 0; k < 3; ++k) {
        F_base[k] = F_d[k] * (1.0f - metallic) + F_c[k] * metallic;
    }

    /* Optional thin-film iridescence interference */
    if (irid > 0.001f && irid_thick > 1.0f) {
        float eta_r = 1.0f / irid_ior;
        float sin2_t = eta_r * eta_r * rt_maxf(0.0f, 1.0f - vdh * vdh);
        float cos_t2 = sqrtf(rt_maxf(0.0f, 1.0f - sin2_t));
        float opd = 2.0f * irid_ior * irid_thick * cos_t2;
        const float lams[3] = { 650.0f, 510.0f, 475.0f };
        for (int k = 0; k < 3; ++k) {
            float ic = 0.5f + 0.5f * cosf((float)(2.0 * M_PI) * opd / lams[k]);
            float blended = rt_clampf(F_base[k] * 0.35f + ic * 0.75f, 0.0f, 1.0f);
            F_base[k] = F_base[k] * (1.0f - irid) + blended * irid;
        }
    }

    /* Anisotropic GGX Specular + Kulla-Conty energy compensation */
    float hx = rt_dot3(H, T) / ax;
    float hy = rt_dot3(H, B) / ay;
    float e_ggx = hx * hx + hy * hy + ndh * ndh;
    float D_ggx = 1.0f / rt_maxf((float)M_PI * ax * ay * e_ggx * e_ggx, 1e-6f);
    float G2 = rt_ggx_smith_g2_aniso(V, L, T, B, nrm, ax, ay);
    float E_dir = 1.0f - 0.35f * rough * (1.0f - ndv);
    float kc_scale = (1.0f / rt_maxf(E_dir, 0.25f) - 1.0f) * 0.35f;

    /* Fujii Oren-Nayar diffuse */
    float A_on = 1.0f / ((float)M_PI + (0.5f * (float)M_PI - 2.0f / 3.0f) * diff_rough);
    float B_on = diff_rough * A_on;
    float s_on = rt_dot3(L, V) - ndl * ndv;
    float t_on = (s_on > 0.0f) ? rt_maxf(ndl, ndv) : 1.0f;
    float on_f = A_on + B_on * (s_on / rt_maxf(t_on, 1e-4f));
    float f_d_max = rt_maxf(F_d[0], rt_maxf(F_d[1], F_d[2]));
    float diff_weight = (1.0f - metallic) * (1.0f - trans) * (1.0f - f_d_max);

    /* Clearcoat Fresnel + GGX */
    float f0_coat = (coat_ior - 1.0f) / (coat_ior + 1.0f);
    f0_coat *= f0_coat;
    float F_coat = f0_coat + (1.0f - f0_coat) * p5_h;
    float ac = coat_rough * coat_rough;
    float ec = ndh * ndh * (ac * ac - 1.0f) + 1.0f;
    float D_coat = (ac * ac) / rt_maxf((float)M_PI * ec * ec, 1e-6f);
    float G2_coat = rt_ggx_smith_g2_aniso(V, L, T, B, nrm, ac, ac);
    float coat_spec = (coat_w > 0.001f && ndl > 0.0f)
        ? (coat_w * F_coat * D_coat * G2_coat / rt_maxf(4.0f * ndv * ndl, 1e-4f)) : 0.0f;

    /* Charlie microfiber sheen */
    float sheen_f = 0.0f;
    if (sheen_w > 0.001f && ndl > 0.0f) {
        float inv_r = 1.0f / rt_maxf(sheen_rough * sheen_rough, 0.04f);
        float sin2h = rt_maxf(1.0f - ndh * ndh, 1e-5f);
        float d_ch = (2.0f + inv_r) * powf(sin2h, 0.5f * inv_r) / (float)(2.0 * M_PI);
        sheen_f = sheen_w * d_ch * 0.25f / rt_maxf(ndv + ndl - ndv * ndl, 0.15f);
    }
    float sheen_atten = 1.0f - sheen_w * 0.35f * (1.0f - ndv) * (1.0f - ndv);

    /* Optional backlit thickness probe for Christensen-Burley SSS */
    float sss_backlit[3] = { 0.0f, 0.0f, 0.0f };
    if (sss_w > 0.001f && do_shadow) {
        float po[3] = { pos[0] - nrm[0] * 0.015f, pos[1] - nrm[1] * 0.015f, pos[2] - nrm[2] * 0.015f };
        SageRtHit thit;
        float thick = 0.18f;
        if (sage_rt_scene_trace_ray(scene, po, L, 0.005f, 4.0f, &thit)) {
            thick = thit.t;
        }
        float cos_vl = rt_dot3(V, L);
        float g = rt_clampf(sss_g, -0.9f, 0.9f);
        float denom_hg = rt_maxf(1.0f + g * g + 2.0f * g * cos_vl, 0.05f);
        float hg = (1.0f - g * g) / (4.0f * (float)M_PI * denom_hg * sqrtf(denom_hg));
        for (int k = 0; k < 3; ++k) {
            float mfp = rt_maxf(m->sss_rad_aniso[k] * 4.0f, 0.004f);
            sss_backlit[k] = m->sss_col_weight[k] * expf(-thick / mfp) * (0.35f + hg * 1.4f) * p->sun_color[k] * 0.75f;
        }
    }

    float raw_ndl = rt_dot3(nrm, L);
    float sky_amb[3];
    for (int k = 0; k < 3; ++k) {
        sky_amb[k] = (0.20f * p->sky_horizon[k] + 0.10f * p->sky_zenith[k]) * sdf_ao;
    }

    for (int k = 0; k < 3; ++k) {
        float coat_att = (1.0f - coat_w) + coat_w * m->coat_tint_weight[k] * (1.0f - F_coat);

        /* Direct + ambient diffuse */
        float d_dir = base_col[k] * diff_weight * on_f * p->sun_color[k] * ndl * vis * (float)M_PI;
        float d_amb = base_col[k] * diff_weight * sky_amb[k];
        float d_tot = (d_dir + d_amb) * sheen_atten;

        /* Subsurface wrapped Burley diffusion blend */
        if (sss_w > 0.001f) {
            float wrap = rt_clampf(m->sss_rad_aniso[k] * 18.0f, 0.06f, 0.75f);
            float ndl_w = rt_clampf((raw_ndl + wrap) / ((1.0f + wrap) * (1.0f + wrap)), 0.0f, 1.0f);
            float s_dir = m->sss_col_weight[k] * (1.0f - metallic) * (1.0f - trans) *
                          (p->sun_color[k] * ndl_w * (0.28f + 0.72f * vis) + sky_amb[k] * 1.15f) +
                          sss_backlit[k];
            d_tot = d_tot * (1.0f - sss_w) + s_dir * sss_w;
        }

        /* Direct specular + clearcoat + sheen */
        float s_base = (ndl > 0.0f)
            ? (F_base[k] * (1.0f + F_base[k] * kc_scale) * D_ggx * G2 / rt_maxf(4.0f * ndv * ndl, 1e-4f)) *
              p->sun_color[k] * ndl * vis
            : 0.0f;
        float s_sheen = (ndl > 0.0f) ? (sheen_f * m->sheen_col_weight[k] * p->sun_color[k] * ndl * vis) : 0.0f;
        float s_coat = coat_spec * p->sun_color[k] * ndl * vis;

        out_diff[k] = m->emissive_disp[k] + d_tot * coat_att;
        out_spec[k] = s_base * coat_att + s_sheen * coat_att + s_coat;
    }
}

/* Multi-bounce Beer-Lambert + Nested IOR Stack + Cauchy Spectral Refraction */
static void rt_trace_refract_channel(const SageRtScene* scene,
                                     const SageRtFrameParams* p,
                                     const float entry_pos[3],
                                     const float entry_rd[3],
                                     const float entry_nrm[3],
                                     float ior_c,
                                     const float atten_col[3],
                                     float atten_dist,
                                     int thin_entry, float wavelength_nm,
                                     int max_steps,
                                     float out_rgb[3]) {
    float cur_dir[3];
    memcpy(cur_dir,entry_rd,3*sizeof(float));
    if (!thin_entry && !rt_refract_vec(entry_rd, entry_nrm, 1.0f / rt_maxf(ior_c, 1.0f), cur_dir)) {
        eval_sky(p, entry_rd, out_rgb);
        return;
    }
    float cur_pos[3] = {
        entry_pos[0] - entry_nrm[0] * 0.012f,
        entry_pos[1] - entry_nrm[1] * 0.012f,
        entry_pos[2] - entry_nrm[2] * 0.012f
    };
    float ior_stack[4] = { 1.0f, rt_maxf(ior_c, 1.0f), 1.0f, 1.0f };
    int sp = thin_entry ? 0 : 1;
    float throughput[3] = { 1.0f, 1.0f, 1.0f };
    float cur_atten_col[3] = { atten_col[0], atten_col[1], atten_col[2] };
    float cur_atten_dist = atten_dist;
    float atten_stack[4][4] = {{1,1,1,0}, {atten_col[0],atten_col[1],atten_col[2],atten_dist}, {1,1,1,0}, {1,1,1,0}};

    for (int step = 0; step < max_steps; ++step) {
        SageRtHit h;
        if (!sage_rt_scene_trace_ray(scene, cur_pos, cur_dir, 0.006f, 160.0f, &h)) {
            float sky[3];
            eval_sky(p, cur_dir, sky);
            for (int k = 0; k < 3; ++k) out_rgb[k] = sky[k] * throughput[k];
            return;
        }

        /* Apply Beer-Lambert attenuation if traveling inside a medium (sp > 0) */
        if (sp > 0 && cur_atten_dist > 1e-4f) {
            float bl[3];
            sage_bsdf_beer_lambert(cur_atten_col, cur_atten_dist, h.t, bl);
            for (int k = 0; k < 3; ++k) throughput[k] *= bl[k];
        }

        int is_trans = 0;
        float hit_ior = 1.0f;
        const SageMaterialGpu* hm = NULL;
        if (h.material_index > 0u && h.material_index <= scene->mat_count) {
            hm = &scene->mat_gpus[h.material_index - 1u];
            if (hm->sheen_trans[2] > 0.1f) {
                is_trans = 1;
                hit_ior = wavelength_nm>0 ? rt_cauchy_ior(hm->spec_tint_ior[3],hm->emissive_disp[3],wavelength_nm) : rt_maxf(hm->spec_tint_ior[3], 1.0f);
            }
        }

        if (!is_trans) {
            float dd[3], ds[3];
            float fn[3] = { h.normal[0], h.normal[1], h.normal[2] };
            if (rt_dot3(fn, cur_dir) > 0.0f) { fn[0] = -fn[0]; fn[1] = -fn[1]; fn[2] = -fn[2]; }
            rt_eval_direct_surface(scene, p, h.position, fn, cur_dir, h.material_index,
                                   h.albedo, h.emissive, 1.0f, 0, dd, ds);
            for (int k = 0; k < 3; ++k) out_rgb[k] = (dd[k] + ds[k]) * throughput[k];
            return;
        }

        if ((hm->flags_meta[1] & SAGE_MAT_FLAG_THIN_WALLED) != 0u) {
            for (int k=0;k<3;++k) cur_pos[k]=h.position[k]+cur_dir[k]*0.012f;
            continue;
        }

        /* Determine entering vs exiting medium via outward geometric normal */
        float dot_nd = rt_dot3(h.normal, cur_dir);
        int exiting = (dot_nd > 0.0f && sp > 0);
        float face_n[3] = {
            exiting ? -h.normal[0] : h.normal[0],
            exiting ? -h.normal[1] : h.normal[1],
            exiting ? -h.normal[2] : h.normal[2]
        };
        float eta_i = ior_stack[sp];
        float eta_t = exiting ? ior_stack[sp - 1] : hit_ior;
        float next_dir[3];
        if (rt_refract_vec(cur_dir, face_n, eta_i / rt_maxf(eta_t, 1.0f), next_dir)) {
            if (exiting) {
                if (sp > 0) sp--;
                memcpy(cur_atten_col, atten_stack[sp], sizeof(float) * 3u);
                cur_atten_dist = atten_stack[sp][3];
            } else {
                if (sp == 3) { out_rgb[0] = out_rgb[1] = out_rgb[2] = 0; return; }
                ior_stack[++sp] = hit_ior;
                if (hm) {
                    memcpy(cur_atten_col, hm->atten_col_dist, sizeof(float) * 3u);
                    cur_atten_dist = hm->atten_col_dist[3];
                    memcpy(atten_stack[sp], hm->atten_col_dist, sizeof(float) * 4u);
                }
            }
            memcpy(cur_dir, next_dir, sizeof(float) * 3u);
            for (int k = 0; k < 3; ++k) cur_pos[k] = h.position[k] - face_n[k] * 0.012f;
        } else {
            /* Total Internal Reflection (TIR) */
            float dn = rt_dot3(cur_dir, face_n);
            for (int k = 0; k < 3; ++k) {
                cur_dir[k] = cur_dir[k] - 2.0f * dn * face_n[k];
                cur_pos[k] = h.position[k] + face_n[k] * 0.012f;
            }
            rt_norm3(cur_dir);
        }
    }

    float sky[3];
    eval_sky(p, cur_dir, sky);
    for (int k = 0; k < 3; ++k) out_rgb[k] = sky[k] * throughput[k];
}

static void rt_shade_material_coherent(const SageRtScene* scene,
                                       const SageRtFrameParams* p,
                                       const float pos[3],
                                       const float nrm[3],
                                       const float rd[3],
                                       uint32_t mat_idx,
                                       float sdf_ao,
                                       float out_diff[3],
                                       float out_spec[3],
                                       float out_trans[3],
                                       uint8_t* out_lobe_id) {
    const SageMaterialGpu* m = &scene->mat_gpus[mat_idx - 1u];
    out_trans[0] = out_trans[1] = out_trans[2] = 0.0f;
    if (out_lobe_id) *out_lobe_id = rt_classify_lobe_gpu(m);

    /* 1. Direct BSDF + Burley SSS */
    rt_eval_direct_surface(scene, p, pos, nrm, rd, mat_idx,
                           m->base_color_metallic, m->emissive_disp, sdf_ao, 1,
                           out_diff, out_spec);

    float V[3] = { -rd[0], -rd[1], -rd[2] };
    float ndv = rt_maxf(1e-4f, rt_dot3(nrm, V));
    float metallic = m->base_color_metallic[3];
    float rough = rt_clampf(m->rough_aniso[0], 0.04f, 1.0f);
    float ior = rt_maxf(m->spec_tint_ior[3], 1.0f);
    float spec_level = m->f82_spec_level[3];
    float coat_w = m->coat_tint_weight[3];
    float coat_rough = rt_clampf(m->coat_irid[0], 0.04f, 1.0f);
    float coat_ior = rt_maxf(m->coat_irid[1], 1.0f);
    float sheen_w = m->sheen_col_weight[3];
    float trans = m->sheen_trans[2];
    float disp = m->emissive_disp[3];

    float f0_s = (ior - 1.0f) / (ior + 1.0f);
    f0_s = f0_s * f0_s * spec_level;
    float p5_v = rt_pow5(ndv);
    float F_d_v[3], F_c_v[3], F_env[3];
    for (int k = 0; k < 3; ++k) {
        float fd0 = rt_minf(f0_s * m->spec_tint_ior[k], 1.0f);
        F_d_v[k] = fd0 + (1.0f - fd0) * p5_v;
    }
    rt_eval_fresnel_f82(ndv, m->base_color_metallic, m->f82_spec_level, F_c_v);
    for (int k = 0; k < 3; ++k) {
        F_env[k] = F_d_v[k] * (1.0f - metallic) + F_c_v[k] * metallic;
    }

    float f0_c = (coat_ior - 1.0f) / (coat_ior + 1.0f);
    f0_c *= f0_c;
    float F_coat_v = f0_c + (1.0f - f0_c) * p5_v;

    /* 2. Coherent secondary specular reflection bounce (with 2nd bounce on mirror/metal) */
    float rdot = rt_dot3(rd, nrm);
    float rdir[3] = {
        rd[0] - 2.0f * rdot * nrm[0],
        rd[1] - 2.0f * rdot * nrm[1],
        rd[2] - 2.0f * rdot * nrm[2]
    };
    rt_norm3(rdir);
    float ro[3] = { pos[0] + nrm[0] * 0.015f, pos[1] + nrm[1] * 0.015f, pos[2] + nrm[2] * 0.015f };
    float refl_rad[3];
    SageRtHit rhit;
    if (sage_rt_scene_trace_ray(scene, ro, rdir, 0.008f, 160.0f, &rhit)) {
        float rn[3] = { rhit.normal[0], rhit.normal[1], rhit.normal[2] };
        if (rt_dot3(rn, rdir) > 0.0f) { rn[0] = -rn[0]; rn[1] = -rn[1]; rn[2] = -rn[2]; }
        float rdd[3], rds[3];
        rt_eval_direct_surface(scene, p, rhit.position, rn, rdir, rhit.material_index,
                               rhit.albedo, rhit.emissive, 1.0f, 0, rdd, rds);
        for (int k = 0; k < 3; ++k) refl_rad[k] = rdd[k] + rds[k];
        /* 2nd specular bounce for highly glossy/metallic hit */
        if (rhit.material_index > 0u && rhit.material_index <= scene->mat_count) {
            const SageMaterialGpu* rm = &scene->mat_gpus[rhit.material_index - 1u];
            if (rm->base_color_metallic[3] > 0.5f && rm->rough_aniso[0] < 0.35f) {
                float r2d = rt_dot3(rdir, rn);
                float r2dir[3] = { rdir[0] - 2.0f * r2d * rn[0], rdir[1] - 2.0f * r2d * rn[1], rdir[2] - 2.0f * r2d * rn[2] };
                rt_norm3(r2dir);
                float sky2[3];
                eval_sky(p, r2dir, sky2);
                for (int k = 0; k < 3; ++k) {
                    refl_rad[k] += sky2[k] * rm->base_color_metallic[k] * (1.0f - rm->rough_aniso[0]) * 0.55f;
                }
            }
        }
    } else {
        eval_sky(p, rdir, refl_rad);
    }

    float rough_att = rt_clampf(1.0f - rough * 0.72f, 0.05f, 1.0f);
    float coat_env_att = rt_clampf(1.0f - coat_rough * 0.65f, 0.1f, 1.0f);
    float sky_env[3];
    for (int k = 0; k < 3; ++k) {
        sky_env[k] = (0.20f * p->sky_horizon[k] + 0.12f * p->sky_zenith[k]) * sdf_ao;
    }

    for (int k = 0; k < 3; ++k) {
        float coat_att = (1.0f - coat_w) + coat_w * m->coat_tint_weight[k] * (1.0f - F_coat_v);
        float base_env = refl_rad[k] * F_env[k] * rough_att * coat_att;
        float coat_env = (coat_w > 0.001f) ? (refl_rad[k] * coat_w * F_coat_v * coat_env_att) : 0.0f;
        float sheen_env = (sheen_w > 0.001f)
            ? (sheen_w * m->sheen_col_weight[k] * powf(1.0f - ndv, 3.0f) * sky_env[k] * 1.15f * coat_att) : 0.0f;
        out_spec[k] += base_env + coat_env + sheen_env;
    }

    /* 3. Multi-bounce BTDF Refraction + Beer-Lambert + Optional 3-Channel Cauchy Dispersion */
    if (trans > 0.01f && metallic < 0.99f) {
        int max_steps = (p->max_bounces > 0u) ? (int)p->max_bounces : 4;
        if (max_steps < 2) max_steps = 2;
        if (max_steps > 8) max_steps = 8;
        float refr_rgb[3] = { 0.0f, 0.0f, 0.0f };
        int use_disp = (p->enable_dispersion >= 0) && scene->has_dispersion;
        if (use_disp) {
            float rr[3], rg[3], rb[3];
            rt_trace_refract_channel(scene, p, pos, rd, nrm, rt_cauchy_ior(ior, disp, 656.3f),
                                     m->atten_col_dist, m->atten_col_dist[3], (m->flags_meta[1] & SAGE_MAT_FLAG_THIN_WALLED) != 0u, 656.3f, max_steps, rr);
            rt_trace_refract_channel(scene, p, pos, rd, nrm, rt_cauchy_ior(ior, disp, 587.6f),
                                     m->atten_col_dist, m->atten_col_dist[3], (m->flags_meta[1] & SAGE_MAT_FLAG_THIN_WALLED) != 0u, 587.6f, max_steps, rg);
            rt_trace_refract_channel(scene, p, pos, rd, nrm, rt_cauchy_ior(ior, disp, 486.1f),
                                     m->atten_col_dist, m->atten_col_dist[3], (m->flags_meta[1] & SAGE_MAT_FLAG_THIN_WALLED) != 0u, 486.1f, max_steps, rb);
            refr_rgb[0] = rr[0];
            refr_rgb[1] = rg[1];
            refr_rgb[2] = rb[2];
        } else {
            rt_trace_refract_channel(scene, p, pos, rd, nrm, ior,
                                     m->atten_col_dist, m->atten_col_dist[3], (m->flags_meta[1] & SAGE_MAT_FLAG_THIN_WALLED) != 0u, 0, max_steps, refr_rgb);
        }
        for (int k = 0; k < 3; ++k) {
            float coat_att = (1.0f - coat_w) + coat_w * m->coat_tint_weight[k] * (1.0f - F_coat_v);
            out_trans[k] = refr_rgb[k] * m->base_color_metallic[k] * trans *
                           (1.0f - metallic) * (1.0f - F_d_v[k]) * coat_att;
        }
    }
}

/* M18 Tier 0 CPU Multi-SPP Reference Path Tracer + Volumetric Random-Walk BSSRDF */
static float rt_rng_next(uint32_t* state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return (float)(x & 0xFFFFFFu) * (1.0f / 16777216.0f);
}

static void rt_fill_demod_albedos(const SageMaterialGpu* m,
                                  const float fallback_alb[3],
                                  const float fallback_em[3],
                                  float out_diff_alb[4],
                                  float out_spec_alb[4]) {
    if (!m) {
        float em_l = fallback_em ? (fallback_em[0] + fallback_em[1] + fallback_em[2]) : 0.0f;
        for (int k = 0; k < 3; ++k) {
            out_diff_alb[k] = (em_l > 0.01f) ? 1.0f : rt_clampf(fallback_alb[k], 0.03f, 1.0f);
            out_spec_alb[k] = 1.0f;
        }
        out_diff_alb[3] = 1.0f;
        out_spec_alb[3] = 1.0f;
        return;
    }
    float em_l = m->emissive_disp[0] + m->emissive_disp[1] + m->emissive_disp[2];
    float met = m->base_color_metallic[3];
    float sss_w = m->sss_col_weight[3];
    float sheen_w = m->sheen_col_weight[3];
    for (int k = 0; k < 3; ++k) {
        float da = m->base_color_metallic[k] * (1.0f - sss_w) + m->sss_col_weight[k] * sss_w;
        float sa = m->spec_tint_ior[k] * (1.0f - met) + m->base_color_metallic[k] * met;
        if (sheen_w > 0.3f && met < 0.1f) {
            sa = sa * (1.0f - 0.5f * sheen_w) + m->sheen_col_weight[k] * (0.5f * sheen_w);
        }
        out_diff_alb[k] = (em_l > 0.01f) ? 1.0f : rt_clampf(da, 0.03f, 1.0f);
        out_spec_alb[k] = rt_clampf(sa, 0.03f, 1.0f);
    }
    out_diff_alb[3] = 1.0f;
    out_spec_alb[3] = 1.0f;
}

/* Homogeneous closed-volume transport with direct-light estimation and nested-volume support.
 * Returns:
 *   0 = absorbed
 *   1 = exited through volume boundary into enclosing medium (exterior_ior)
 *   2 = struck an embedded object inside the volume (caller continues onto it)
 */
static int rt_random_walk_bssrdf(const SageRtScene* scene,
                                 const SageRtFrameParams* p,
                                 const SageMaterialDesc* mat,
                                 uint32_t material_index,
                                 float exterior_ior,
                                 const float entry_pos[3],
                                 const float entry_nrm[3],
                                 const float incoming_rd[3],
                                 const float sun_dir[3],
                                 uint32_t channel,
                                 uint32_t* rng,
                                 float exit_pos[3],
                                 float exit_nrm[3],
                                 float exit_dir[3],
                                 float* out_exit_pdf,
                                 int* out_diffuse_exit,
                                 float* out_weight,
                                 float* out_in_vol_nee) {
    float mfp = rt_maxf(mat->subsurface_radius_m[channel] * mat->subsurface_scale_m, 0.0001f);
    float sigma_t = 1.0f / mfp;
    float albedo = rt_clampf(mat->subsurface_color[channel], 0.0f, 1.0f);
    /* Normalized Chiang (2016) albedo->single-scatter mapping with exact alpha(1)=1. */
    float alpha = (albedo >= 0.99999f)
        ? 1.0f
        : rt_clampf((1.0f - expf(-5.09406f * albedo + 2.61188f * albedo * albedo -
                                 4.31805f * albedo * albedo * albedo)) / 0.9988864f,
                    0.0f, 1.0f);
    int index_matched = (fabsf(mat->ior - exterior_ior) <= 1e-3f);
    float inward[3] = { -entry_nrm[0], -entry_nrm[1], -entry_nrm[2] };
    float dir[3], pos[3];
    if (index_matched) {
        memcpy(dir, incoming_rd, 3u * sizeof(float));
        rt_norm3(dir);
    } else {
        SageBsdfFrame frame;
        sage_bsdf_frame_from_normal(inward, &frame);
        float u = rt_rng_next(rng), phi = 2.0f * (float)M_PI * rt_rng_next(rng);
        float local[3] = { sqrtf(u) * cosf(phi), sqrtf(u) * sinf(phi), sqrtf(rt_maxf(0.0f, 1.0f - u)) };
        sage_bsdf_frame_to_world(&frame, local, dir);
        rt_norm3(dir);
    }
    for (int k = 0; k < 3; ++k) pos[k] = entry_pos[k] + inward[k] * 0.0002f;

    float throughput = 1.0f;
    float in_vol_nee = 0.0f;
    *out_in_vol_nee = 0.0f;
    *out_diffuse_exit = 0;
    *out_exit_pdf = 0.0f;

    for (uint32_t step = 0u; step < 256u; ++step) {
        float distance = sage_volume_sample_distance(sigma_t, rt_rng_next(rng));
        SageRtHit hit;
        if (sage_rt_scene_trace_ray(scene, pos, dir, 0.00005f, distance, &hit)) {
            if (hit.material_index != material_index) {
                /* Embedded object inside the volume: continue path from just before hit. */
                float back_t = rt_maxf(0.0f, hit.t - 0.0001f);
                for (int k = 0; k < 3; ++k) {
                    exit_pos[k] = pos[k] + dir[k] * back_t;
                    exit_nrm[k] = hit.normal[k];
                    exit_dir[k] = dir[k];
                }
                *out_weight = throughput;
                *out_in_vol_nee = in_vol_nee;
                return 2;
            }
            if (rt_dot3(hit.normal, dir) <= 0.0f) {
                /* Grazing self-intersection on inward face: nudge past and continue. */
                for (int k = 0; k < 3; ++k) pos[k] = hit.position[k] + dir[k] * 0.0002f;
                continue;
            }
            if (index_matched) {
                for (int k = 0; k < 3; ++k) {
                    exit_pos[k] = hit.position[k] + hit.normal[k] * 0.0002f;
                    exit_nrm[k] = hit.normal[k];
                    exit_dir[k] = dir[k];
                }
                *out_weight = throughput;
                *out_in_vol_nee = in_vol_nee;
                *out_diffuse_exit = 0;
                return 1;
            }
            float fresnel = sage_fresnel_dielectric(fabsf(rt_dot3(dir, hit.normal)), mat->ior, exterior_ior);
            if (rt_rng_next(rng) < fresnel) {
                float dn = rt_dot3(dir, hit.normal);
                for (int k = 0; k < 3; ++k) {
                    dir[k] -= 2.0f * dn * hit.normal[k];
                    pos[k] = hit.position[k] - hit.normal[k] * 0.0002f;
                }
                rt_norm3(dir);
            } else {
                SageBsdfFrame out_frm;
                sage_bsdf_frame_from_normal(hit.normal, &out_frm);
                float u1 = rt_rng_next(rng), u2 = rt_rng_next(rng);
                float r = sqrtf(rt_clampf(u1, 0.0f, 1.0f));
                float phi = 2.0f * (float)M_PI * u2;
                float cz = sqrtf(rt_maxf(1e-6f, 1.0f - u1));
                float loc[3] = { r * cosf(phi), r * sinf(phi), cz };
                sage_bsdf_frame_to_world(&out_frm, loc, exit_dir);
                rt_norm3(exit_dir);
                for (int k = 0; k < 3; ++k) {
                    exit_pos[k] = hit.position[k] + hit.normal[k] * 0.0002f;
                    exit_nrm[k] = hit.normal[k];
                }
                *out_exit_pdf = cz / (float)M_PI;
                *out_diffuse_exit = 1;
                *out_weight = throughput;
                *out_in_vol_nee = in_vol_nee;
                return 1;
            }
        } else {
            for (int k = 0; k < 3; ++k) pos[k] += dir[k] * distance;
            throughput *= alpha;
            if (throughput <= 1e-6f) break;

            /* Index-matched volume direct-light NEE toward delta directional sun. */
            if (index_matched && p->sun_color[channel] > 1e-6f) {
                SageRtHit bhit;
                if (sage_rt_scene_trace_ray(scene, pos, sun_dir, 0.00005f, 100.0f, &bhit) &&
                    bhit.material_index == material_index && rt_dot3(bhit.normal, sun_dir) > 0.0f) {
                    float so[3] = {
                        bhit.position[0] + bhit.normal[0] * 0.0002f,
                        bhit.position[1] + bhit.normal[1] * 0.0002f,
                        bhit.position[2] + bhit.normal[2] * 0.0002f
                    };
                    SageRtHit sh;
                    if (!sage_rt_scene_trace_ray(scene, so, sun_dir, 0.0001f, 200.0f, &sh)) {
                        float tr = expf(-sigma_t * bhit.t);
                        float ph = sage_phase_hg_eval(rt_dot3(dir, sun_dir), mat->subsurface_anisotropy);
                        in_vol_nee += throughput * tr * ph * p->sun_color[channel];
                    }
                }
            }

            float u1 = rt_rng_next(rng), u2 = rt_rng_next(rng), next[3];
            sage_phase_hg_sample(dir, mat->subsurface_anisotropy, u1, u2, next);
            memcpy(dir, next, 3u * sizeof(float));
        }
        /* Russian roulette limits long walks unbiasedly. */
        if (step >= 6u) {
            float survival = rt_clampf(throughput, 0.05f, 0.95f);
            if (rt_rng_next(rng) >= survival) break;
            throughput /= survival;
        }
    }
    *out_weight = 0.0f;
    *out_in_vol_nee = in_vol_nee;
    return 0;
}

static void rt_pathtrace_pixel_cpu(const SageRtScene* scene,
                                   const SageRtFrameParams* p,
                                   const float cam_pos[3],
                                   const float primary_rd[3],
                                   uint32_t x,
                                   uint32_t y,
                                   float out_rad[3],
                                   float out_diff[3],
                                   float out_spec[3],
                                   float out_trans[3],
                                   uint8_t* out_lobe_id) {
    uint32_t spp = p->samples_per_pixel > 1u ? p->samples_per_pixel : 4u;
    if (spp > 4096u) spp = 4096u;
    int max_b = (p->max_bounces > 0u) ? (int)p->max_bounces : 6;
    if (max_b > 64) max_b = 64;

    float L[3] = { p->sun_dir[0], p->sun_dir[1], p->sun_dir[2] };
    rt_norm3(L);
    float acc_tot[3] = { 0, 0, 0 }, acc_d[3] = { 0, 0, 0 }, acc_s[3] = { 0, 0, 0 }, acc_t[3] = { 0, 0, 0 };
    uint8_t dom_lobe = (uint8_t)SAGE_RT_LOBE_DIFFUSE;

    for (uint32_t s = 0u; s < spp; ++s) {
        uint32_t rng = (x * 747796405u + y * 2891336453u + (p->frame_index * 4096u + s + 1u) * 277803737u) | 1u;
        float ro[3] = { cam_pos[0], cam_pos[1], cam_pos[2] };
        float rd[3] = { primary_rd[0], primary_rd[1], primary_rd[2] };
        float thr[3] = { 1.0f, 1.0f, 1.0f };
        float ior_stack[16] = { 1.0f };
        float atten_stack[16][4] = {{1,1,1,0}};
        float previous_pdf = 0.0f;
        int previous_delta = 1;
        int ior_sp = 0;
        float cur_atten_col[3] = { 1.0f, 1.0f, 1.0f };
        float cur_atten_dist = 0.0f;
        int first_lobe = 0; /* 0=diff, 1=spec, 2=trans */

        /* Hero wavelength for Cauchy spectral dispersion on dispersive dielectrics */
        static const float kHeroLam[3] = { 656.3f, 587.6f, 486.1f };
        uint32_t hero_ch = (uint32_t)(rt_rng_next(&rng) * 3.0f);
        int spectral_active = 0;

        for (int bounce = 0; bounce < max_b; ++bounce) {
            SageRtHit h;
            if (!sage_rt_scene_trace_ray(scene, ro, rd, 0.00005f, 200.0f, &h)) {
                float sky[3];
                eval_sky(p, rd, sky);
                for (int k = 0; k < 3; ++k) {
                    float mis = previous_delta ? 1.0f : sage_mis_power_heuristic(previous_pdf, 1.0f / (4.0f * (float)M_PI));
                    float c = sky[k] * thr[k] * mis;
                    acc_tot[k] += c;
                    if (first_lobe == 0) acc_d[k] += c;
                    else if (first_lobe == 1) acc_s[k] += c;
                    else acc_t[k] += c;
                }
                break;
            }

            if (ior_sp > 0 && cur_atten_dist > 1e-4f) {
                float bl[3];
                sage_bsdf_beer_lambert(cur_atten_col, cur_atten_dist, h.t, bl);
                for (int k = 0; k < 3; ++k) thr[k] *= bl[k];
            }

            if (h.material_index == 0u || h.material_index > scene->mat_count) {
                float fn[3] = { h.normal[0], h.normal[1], h.normal[2] };
                if (rt_dot3(fn, rd) > 0.0f) { fn[0] = -fn[0]; fn[1] = -fn[1]; fn[2] = -fn[2]; }
                float dd[3], ds[3];
                rt_eval_direct_surface(scene, p, h.position, fn, rd, 0u, h.albedo, h.emissive, 1.0f, 1, dd, ds);
                for (int k = 0; k < 3; ++k) {
                    float c = (dd[k] + ds[k]) * thr[k];
                    acc_tot[k] += c;
                    if (first_lobe == 0) acc_d[k] += c;
                    else if (first_lobe == 1) acc_s[k] += c;
                    else acc_t[k] += c;
                }
                break;
            }

            SageMaterialDesc mat = scene->mat_descs[h.material_index - 1u];
            if (bounce == 0 && s == 0u) {
                dom_lobe = rt_classify_lobe_gpu(&scene->mat_gpus[h.material_index - 1u]);
            }

            /* Apply hero-wavelength Cauchy IOR when entering a dispersive dielectric */
            if (p->enable_dispersion >= 0 && mat.dispersion > 0.001f && mat.transmission > 0.05f) {
                mat.ior = sage_bsdf_cauchy_ior(mat.ior, mat.dispersion, kHeroLam[hero_ch]);
                if (!spectral_active) {
                    spectral_active = 1;
                    for (int k = 0; k < 3; ++k) thr[k] *= (k == (int)hero_ch) ? 3.0f : 0.0f;
                }
            }

            /* Emission */
            for (int k = 0; k < 3; ++k) {
                float em = mat.emissive_color[k] * mat.emissive_strength * thr[k];
                acc_tot[k] += em;
                if (first_lobe == 0) acc_d[k] += em;
                else if (first_lobe == 1) acc_s[k] += em;
                else acc_t[k] += em;
            }

            float dot_nd = rt_dot3(h.normal, rd);
            int exiting = (dot_nd > 0.0f);
            float n_geom[3] = { h.normal[0], h.normal[1], h.normal[2] };
            float n_face[3] = {
                exiting ? -n_geom[0] : n_geom[0],
                exiting ? -n_geom[1] : n_geom[1],
                exiting ? -n_geom[2] : n_geom[2]
            };
            SageBsdfFrame frm;
            sage_bsdf_frame_from_nt(n_geom, NULL, mat.anisotropy_rotation, &frm);

            float wo_w[3] = { -rd[0], -rd[1], -rd[2] };
            float wo_l[3], wi_sun_l[3];
            sage_bsdf_frame_to_local(&frm, wo_w, wo_l);
            sage_bsdf_frame_to_local(&frm, L, wi_sun_l);

            float exterior_ior = exiting && ior_sp > 0 ? ior_stack[ior_sp-1] : ior_stack[ior_sp];
            float sss_weight = mat.subsurface_weight;
            float entry_f = sage_fresnel_dielectric(fabsf(wo_l[2]), exterior_ior, mat.ior);
            float coat_t1 = (mat.coat_weight > 1e-4f)
                ? (1.0f - mat.coat_weight * sage_fresnel_dielectric(fabsf(wo_l[2]), exterior_ior, mat.coat_ior))
                : 1.0f;
            float sss_raw = (!exiting && p->enable_random_walk_sss >= 0)
                ? sss_weight * (1.0f - mat.metallic) * (1.0f - mat.transmission) * (1.0f - entry_f) * coat_t1
                : 0.0f;
            float has_surf_refl = (entry_f > 1e-4f || mat.coat_weight > 1e-4f || mat.sheen_weight > 1e-4f ||
                                   mat.metallic > 1e-4f || mat.transmission > 1e-4f || sss_weight < 0.999f) ? 1.0f : 0.0f;
            float p_sss = has_surf_refl ? rt_clampf(sss_raw, 0.0f, 0.90f) : rt_clampf(sss_raw, 0.0f, 1.0f);
            SageMaterialDesc surface = mat;
            if (p_sss > 0.0f) {
                surface.subsurface_weight = 0.0f;
                surface.base_weight *= (1.0f - sss_weight);
            }
            /* Directional sun is a delta light: BSDF sampling cannot compete,
             * so its MIS weight is exactly one. sun_color is irradiance. */
            float ndl = rt_dot3(n_face, L);
            if (!exiting && ndl > 0.001f) {
                float so[3] = { h.position[0] + n_face[0] * 0.0001f, h.position[1] + n_face[1] * 0.0001f, h.position[2] + n_face[2] * 0.0001f };
                SageRtHit sh;
                float vis = 1.0f;
                if (sage_rt_scene_trace_ray(scene, so, L, 0.00005f, 120.0f, &sh)) vis = 0.0f;
                if (vis > 0.0f) {
                    float f_bsdf[3];
                    sage_bsdf_eval_medium(&surface, exterior_ior, wo_l, wi_sun_l, SAGE_BSDF_TRANSPORT_RADIANCE, f_bsdf);
                    for (int k = 0; k < 3; ++k) {
                        float contrib = thr[k] * f_bsdf[k] * p->sun_color[k] * ndl * vis;
                        acc_tot[k] += contrib;
                        if (bounce == 0) {
                            if (mat.metallic > 0.5f || mat.coat_weight > 0.2f) acc_s[k] += contrib;
                            else acc_d[k] += contrib;
                        } else if (first_lobe == 0) acc_d[k] += contrib;
                        else if (first_lobe == 1) acc_s[k] += contrib;
                        else acc_t[k] += contrib;
                    }
                }
            }

            /* Sample the analytic environment with a uniform sphere proposal.
             * Pair this with the BSDF-sampled escape using the power heuristic.
             * Emissive geometry is reached by continuation (no competing NEE). */
            float env_u = rt_rng_next(&rng), env_v = rt_rng_next(&rng);
            float env_y = 1.0f-2.0f*env_u, env_r = sqrtf(rt_maxf(0,1-env_y*env_y));
            float env_phi = 2.0f*(float)M_PI*env_v;
            float env_dir[3] = {env_r*cosf(env_phi),env_y,env_r*sinf(env_phi)}, env_local[3];
            sage_bsdf_frame_to_local(&frm,env_dir,env_local);
            float env_origin[3];
            float side = rt_dot3(env_dir,n_geom)>0 ? 1.0f : -1.0f;
            for (int k=0;k<3;++k) env_origin[k] = h.position[k]+side*n_geom[k]*0.001f;
            SageRtHit env_hit;
            if (!sage_rt_scene_trace_ray(scene,env_origin,env_dir,0.0005f,200.0f,&env_hit)) {
                float f[3], sky[3];
                sage_bsdf_eval_medium(&surface,exterior_ior,wo_l,env_local,SAGE_BSDF_TRANSPORT_RADIANCE,f);
                float pdf = sage_bsdf_pdf_medium(&surface,exterior_ior,wo_l,env_local) * (1.0f-p_sss);
                float light_pdf = 1.0f/(4.0f*(float)M_PI);
                float mis = sage_mis_power_heuristic(light_pdf,pdf);
                eval_sky(p,env_dir,sky);
                for (int k=0;k<3;++k) {
                    float c = thr[k]*f[k]*fabsf(env_local[2])*sky[k]*mis/light_pdf;
                    acc_tot[k]+=c;
                    if(first_lobe==0) acc_d[k]+=c; else if(first_lobe==1) acc_s[k]+=c; else acc_t[k]+=c;
                }
            }

            /* Sample the volumetric component independently from the surface
             * BSDF. Continue the exit ray so surrounding geometry and emission
             * contribute, rather than substituting a constant ambient term. */
            if (p_sss > 0.0f && rt_rng_next(&rng) < p_sss) {
                if (bounce == 0) first_lobe = 0;
                if (mat.shading_flags & SAGE_MAT_FLAG_THIN_WALLED) {
                    float tf[3];
                    sage_bssrdf_eval_thin_translucency(&mat, wo_l, wi_sun_l, 0.01f, tf);
                    for (int k = 0; k < 3; ++k) {
                        float c = thr[k] * tf[k] * p->sun_color[k] / rt_maxf(p_sss, 1e-6f);
                        acc_tot[k] += c;
                        if (first_lobe == 0) acc_d[k] += c;
                        else if (first_lobe == 1) acc_s[k] += c;
                        else acc_t[k] += c;
                    }
                    break;
                }
                if (!spectral_active) {
                    for (int k = 0; k < 3; ++k) thr[k] *= (k == (int)hero_ch) ? 3.0f : 0.0f;
                    spectral_active = 1;
                }
                float sss_scale = sss_raw / rt_maxf(p_sss, 1e-6f);
                float coat_tint_c = 1.0f - mat.coat_weight + mat.coat_weight * mat.coat_tint[hero_ch];
                float entry_w = sss_scale * coat_tint_c;
                float exit_pos[3], exit_nrm[3], exit_dir[3], exit_pdf = 0.0f, walk_weight = 0.0f, in_vol_nee = 0.0f;
                int diffuse_exit = 0;
                int walk_status = rt_random_walk_bssrdf(scene, p, &mat, h.material_index, exterior_ior,
                                                        h.position, n_face, rd, L, hero_ch, &rng,
                                                        exit_pos, exit_nrm, exit_dir, &exit_pdf,
                                                        &diffuse_exit, &walk_weight, &in_vol_nee);
                if (in_vol_nee > 0.0f) {
                    float c = thr[hero_ch] * entry_w * in_vol_nee;
                    acc_tot[hero_ch] += c;
                    if (first_lobe == 0) acc_d[hero_ch] += c;
                    else if (first_lobe == 1) acc_s[hero_ch] += c;
                    else acc_t[hero_ch] += c;
                }
                if (walk_status == 0) break;
                for (int k = 0; k < 3; ++k) thr[k] *= walk_weight * entry_w;
                if (walk_status == 1 && diffuse_exit) {
                    /* Direct sun NEE at diffuse subsurface exit boundary. */
                    float ndl_e = rt_dot3(exit_nrm, L);
                    if (ndl_e > 0.001f && p->sun_color[hero_ch] > 1e-6f) {
                        SageRtHit sh;
                        if (!sage_rt_scene_trace_ray(scene, exit_pos, L, 0.0001f, 200.0f, &sh)) {
                            float c = thr[hero_ch] * (ndl_e / (float)M_PI) * p->sun_color[hero_ch];
                            acc_tot[hero_ch] += c;
                            if (first_lobe == 0) acc_d[hero_ch] += c;
                            else if (first_lobe == 1) acc_s[hero_ch] += c;
                            else acc_t[hero_ch] += c;
                        }
                    }
                    /* Environment NEE + MIS at diffuse subsurface exit boundary. */
                    float eu = rt_rng_next(&rng), ev = rt_rng_next(&rng);
                    float ey = 1.0f - 2.0f * eu, er = sqrtf(rt_maxf(0.0f, 1.0f - ey * ey));
                    float ephi = 2.0f * (float)M_PI * ev;
                    float edir[3] = { er * cosf(ephi), ey, er * sinf(ephi) };
                    float end = rt_dot3(exit_nrm, edir);
                    if (end > 0.0f) {
                        SageRtHit eh;
                        if (!sage_rt_scene_trace_ray(scene, exit_pos, edir, 0.0002f, 200.0f, &eh)) {
                            float light_pdf = 1.0f / (4.0f * (float)M_PI);
                            float exit_bsdf_pdf = end / (float)M_PI;
                            float mis = sage_mis_power_heuristic(light_pdf, exit_bsdf_pdf);
                            float sky[3];
                            eval_sky(p, edir, sky);
                            float c = thr[hero_ch] * (end / (float)M_PI) * sky[hero_ch] * mis / light_pdf;
                            acc_tot[hero_ch] += c;
                            if (first_lobe == 0) acc_d[hero_ch] += c;
                            else if (first_lobe == 1) acc_s[hero_ch] += c;
                            else acc_t[hero_ch] += c;
                        }
                    }
                    previous_pdf = exit_pdf;
                    previous_delta = 0;
                } else {
                    previous_pdf = 0.0f;
                    previous_delta = 1;
                }
                memcpy(ro, exit_pos, 3u * sizeof(float));
                memcpy(rd, exit_dir, 3u * sizeof(float));
                continue;
            }
            if (p_sss >= 0.999999f) break;

            /* Importance-sample BSDF/BTDF via sage_bsdf_sample() */
            SageBsdfSample bs;
            /* Sequence random draws: mutating RNG state in function arguments
             * is unsequenced behavior in C99. */
            float u_lobe = rt_rng_next(&rng), u1 = rt_rng_next(&rng), u2 = rt_rng_next(&rng);
            sage_bsdf_sample_medium(&surface, exterior_ior, wo_l, u_lobe, u1, u2,
                                    SAGE_BSDF_TRANSPORT_RADIANCE, &bs);
            if (!bs.valid || bs.pdf <= 1e-6f) break;

            if (bounce == 0) {
                if (bs.flags & SAGE_BSDF_SAMPLE_TRANSMISSION) first_lobe = 2;
                else if (bs.flags & (SAGE_BSDF_SAMPLE_GLOSSY | SAGE_BSDF_SAMPLE_CLEARCOAT | SAGE_BSDF_SAMPLE_DELTA | SAGE_BSDF_SAMPLE_SHEEN)) first_lobe = 1;
                else first_lobe = 0;
            }

            float wi_w[3];
            sage_bsdf_frame_to_world(&frm, bs.wi, wi_w);
            rt_norm3(wi_w);

            float cos_i = fabsf(bs.wi[2]);
            for (int k = 0; k < 3; ++k) {
                thr[k] *= bs.f[k] * cos_i / (bs.pdf * (1.0f-p_sss));
            }

            previous_pdf = bs.pdf * (1.0f-p_sss);
            previous_delta = (bs.flags & SAGE_BSDF_SAMPLE_DELTA) != 0;
            if (bs.flags & SAGE_BSDF_SAMPLE_TRANSMISSION) {
                int thin = (mat.shading_flags & SAGE_MAT_FLAG_THIN_WALLED) != 0;
                if (!thin && !exiting) {
                    if (ior_sp == 15) break;
                    ior_stack[++ior_sp] = mat.ior;
                    memcpy(cur_atten_col, mat.attenuation_color, sizeof(float) * 3u);
                    cur_atten_dist = mat.attenuation_distance_m;
                    memcpy(atten_stack[ior_sp],cur_atten_col,3*sizeof(float));
                    atten_stack[ior_sp][3] = cur_atten_dist;
                } else if (!thin) {
                    if (ior_sp > 0) ior_sp--;
                    memcpy(cur_atten_col,atten_stack[ior_sp],3*sizeof(float));
                    cur_atten_dist = atten_stack[ior_sp][3];
                }
                for (int k = 0; k < 3; ++k) ro[k] = h.position[k] - n_face[k] * 0.0001f;
            } else {
                for (int k = 0; k < 3; ++k) ro[k] = h.position[k] + n_face[k] * 0.0001f;
            }
            memcpy(rd, wi_w, sizeof(float) * 3u);

            /* Russian roulette after bounce 2 */
            if (bounce >= 2) {
                float p_surv = rt_clampf(rt_maxf(thr[0], rt_maxf(thr[1], thr[2])), 0.05f, 0.95f);
                if (rt_rng_next(&rng) > p_surv) break;
                for (int k = 0; k < 3; ++k) thr[k] /= p_surv;
            }
        }
    }

    float inv_s = 1.0f / (float)spp;
    for (int k = 0; k < 3; ++k) {
        out_rad[k] = acc_tot[k] * inv_s;
        out_diff[k] = acc_d[k] * inv_s;
        out_spec[k] = acc_s[k] * inv_s;
        out_trans[k] = acc_t[k] * inv_s;
    }
    if (out_lobe_id) *out_lobe_id = dom_lobe;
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
                if (rt_dot3(hit.normal, rd) > 0.0f) {
                    for (int k = 0; k < 3; ++k) hit.normal[k] = -hit.normal[k];
                }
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
                c->bk->prim_mat_idx[idx] = hit.material_index;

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
                c->bk->prim_mat_idx[idx] = 0u;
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
                if (c->bufs->diffuse_radiance_rgba) {
                    memcpy(&c->bufs->diffuse_radiance_rgba[idx * 4u], &c->bufs->noisy_radiance_rgba[idx * 4u], sizeof(float) * 4u);
                }
                if (c->bufs->specular_radiance_rgba) memset(&c->bufs->specular_radiance_rgba[idx * 4u], 0, sizeof(float) * 4u);
                if (c->bufs->transmission_radiance_rgba) memset(&c->bufs->transmission_radiance_rgba[idx * 4u], 0, sizeof(float) * 4u);
                if (c->bufs->specular_radiance_rgba) c->bufs->specular_radiance_rgba[idx * 4u + 3u] = 1.0f;
                if (c->bufs->transmission_radiance_rgba) c->bufs->transmission_radiance_rgba[idx * 4u + 3u] = 1.0f;
                if (c->bufs->diffuse_albedo_rgba) {
                    for (int k = 0; k < 4; ++k) c->bufs->diffuse_albedo_rgba[idx * 4u + (uint32_t)k] = 1.0f;
                }
                if (c->bufs->specular_albedo_rgba) {
                    for (int k = 0; k < 4; ++k) c->bufs->specular_albedo_rgba[idx * 4u + (uint32_t)k] = 1.0f;
                }
                if (c->bufs->lobe_id_mask) c->bufs->lobe_id_mask[idx] = (uint8_t)SAGE_RT_LOBE_SKY;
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
            uint32_t mat_idx = c->bk->prim_mat_idx[idx];

            /* M18 Full-Spectrum BSDF / BTDF / BSSRDF Path (when material_index > 0) */
            if (mat_idx > 0u && mat_idx <= c->scene->mat_count) {
                float sdf_ao = 1.0f;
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

                float diff_rgb[3], spec_rgb[3], trans_rgb[3], tot_rgb[3];
                uint8_t lobe_id = (uint8_t)SAGE_RT_LOBE_DIFFUSE;
                if (p->samples_per_pixel > 1u || p->enable_random_walk_sss == 1) {
                    rt_pathtrace_pixel_cpu(c->scene, p, p->cam_pos, view_dir, x, y,
                                           tot_rgb, diff_rgb, spec_rgb, trans_rgb, &lobe_id);
                } else {
                    rt_shade_material_coherent(c->scene, p, pos, n, view_dir, mat_idx, sdf_ao,
                                               diff_rgb, spec_rgb, trans_rgb, &lobe_id);
                    for (int k = 0; k < 3; ++k) tot_rgb[k] = diff_rgb[k] + spec_rgb[k] + trans_rgb[k];
                }

                c->bufs->miss_mask[idx] = 1u;
                for (int k = 0; k < 3; ++k) {
                    c->bufs->noisy_radiance_rgba[idx * 4u + (uint32_t)k] = tot_rgb[k];
                }
                c->bufs->noisy_radiance_rgba[idx * 4u + 3u] = 1.0f;
                if (c->bufs->diffuse_radiance_rgba) {
                    for (int k = 0; k < 3; ++k) c->bufs->diffuse_radiance_rgba[idx * 4u + (uint32_t)k] = diff_rgb[k];
                    c->bufs->diffuse_radiance_rgba[idx * 4u + 3u] = 1.0f;
                }
                if (c->bufs->specular_radiance_rgba) {
                    for (int k = 0; k < 3; ++k) c->bufs->specular_radiance_rgba[idx * 4u + (uint32_t)k] = spec_rgb[k];
                    c->bufs->specular_radiance_rgba[idx * 4u + 3u] = 1.0f;
                }
                if (c->bufs->transmission_radiance_rgba) {
                    for (int k = 0; k < 3; ++k) c->bufs->transmission_radiance_rgba[idx * 4u + (uint32_t)k] = trans_rgb[k];
                    c->bufs->transmission_radiance_rgba[idx * 4u + 3u] = 1.0f;
                }
                if (c->bufs->diffuse_albedo_rgba || c->bufs->specular_albedo_rgba) {
                    float da[4], sa[4];
                    rt_fill_demod_albedos(&c->scene->mat_gpus[mat_idx - 1u], alb, NULL, da, sa);
                    if (c->bufs->diffuse_albedo_rgba) memcpy(&c->bufs->diffuse_albedo_rgba[idx * 4u], da, sizeof(da));
                    if (c->bufs->specular_albedo_rgba) memcpy(&c->bufs->specular_albedo_rgba[idx * 4u], sa, sizeof(sa));
                }
                if (c->bufs->lobe_id_mask) c->bufs->lobe_id_mask[idx] = lobe_id;
                continue;
            }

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
                float d_part = base * (1.0f - refl_w * 0.5f);
                c->bufs->noisy_radiance_rgba[idx * 4u + (uint32_t)k] = d_part + gi_spec;
                if (c->bufs->diffuse_radiance_rgba) c->bufs->diffuse_radiance_rgba[idx * 4u + (uint32_t)k] = d_part;
                if (c->bufs->specular_radiance_rgba) c->bufs->specular_radiance_rgba[idx * 4u + (uint32_t)k] = gi_spec;
                if (c->bufs->transmission_radiance_rgba) c->bufs->transmission_radiance_rgba[idx * 4u + (uint32_t)k] = 0.0f;
            }
            c->bufs->noisy_radiance_rgba[idx * 4u + 3u] = 1.0f;
            if (c->bufs->diffuse_radiance_rgba) c->bufs->diffuse_radiance_rgba[idx * 4u + 3u] = 1.0f;
            if (c->bufs->specular_radiance_rgba) c->bufs->specular_radiance_rgba[idx * 4u + 3u] = 1.0f;
            if (c->bufs->transmission_radiance_rgba) c->bufs->transmission_radiance_rgba[idx * 4u + 3u] = 1.0f;
            if (c->bufs->diffuse_albedo_rgba || c->bufs->specular_albedo_rgba) {
                float da[4], sa[4];
                rt_fill_demod_albedos(NULL, alb, NULL, da, sa);
                if (c->bufs->diffuse_albedo_rgba) memcpy(&c->bufs->diffuse_albedo_rgba[idx * 4u], da, sizeof(da));
                if (c->bufs->specular_albedo_rgba) memcpy(&c->bufs->specular_albedo_rgba[idx * 4u], sa, sizeof(sa));
            }
            if (c->bufs->lobe_id_mask) {
                c->bufs->lobe_id_mask[idx] = (rough < 0.25f) ? (uint8_t)SAGE_RT_LOBE_SPECULAR : (uint8_t)SAGE_RT_LOBE_DIFFUSE;
            }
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
    bk->prim_mat_idx = (uint32_t*)sage_calloc(alloc, n, sizeof(uint32_t));
    if (!bk->prim_pos_xyz || !bk->prim_direct_rgb || !bk->prim_mat_idx) {
        sage_free(alloc, bk->prim_pos_xyz);
        sage_free(alloc, bk->prim_direct_rgb);
        sage_free(alloc, bk->prim_mat_idx);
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
    sage_free(&alloc, bk->prim_mat_idx);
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
    uint32_t mat_meta[4];      /* x=mat_count, y=max_bounces, z=enable_dispersion, w=scene_has_dispersion */
    uint32_t pt_meta[4];       /* x=total_spp, y=sample_offset, z=chunk_spp, w=flags(1=stochastic,2=rw_sss,4=final) */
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
    SageGpuBuffer buf_materials;
    SageGpuBuffer buf_lobes[3];
    SageGpuBuffer buf_diff_albedo;
    SageGpuBuffer buf_spec_albedo;
    uint64_t gpu_bytes;
    uint32_t uploaded_nodes;
    uint32_t uploaded_prims;
    uint32_t uploaded_mats;
    const SageRtScene* uploaded_scene;
    uint64_t uploaded_revision;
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
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_materials);
        for (int i = 0; i < 3; ++i) sage_gpu_buffer_destroy(bk->gpu, bk->buf_lobes[i]);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_diff_albedo);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_spec_albedo);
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
    pdesc.storage_buffer_count = 14u; /* material table + lobe guides + BSDF demod albedos */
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
    for (int i = 0; i < 3; ++i) {
        if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_lobes[i]) != SAGE_OK) goto fail;
    }
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_diff_albedo) != SAGE_OK) goto fail;
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_spec_albedo) != SAGE_OK) goto fail;
    bk->gpu_bytes += bdesc.size_bytes * 9u;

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
    sage_gpu_buffer_destroy(bk->gpu, bk->buf_nodes);     bk->buf_nodes = 0u;
    sage_gpu_buffer_destroy(bk->gpu, bk->buf_prims);     bk->buf_prims = 0u;
    sage_gpu_buffer_destroy(bk->gpu, bk->buf_sdf);       bk->buf_sdf = 0u;
    sage_gpu_buffer_destroy(bk->gpu, bk->buf_materials); bk->buf_materials = 0u;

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

    if (scene->mat_count > 0u && scene->mat_gpus) {
        bdesc.size_bytes = (uint64_t)scene->mat_count * sizeof(SageMaterialGpu);
        bdesc.initial_data = scene->mat_gpus;
        bk->uploaded_mats = scene->mat_count;
    } else {
        SageMaterialGpu dummy_mat;
        SageMaterialDesc def = sage_material_desc_default();
        sage_material_pack_gpu(&def, &dummy_mat);
        bdesc.size_bytes = sizeof(SageMaterialGpu);
        bdesc.initial_data = &dummy_mat;
        bk->uploaded_mats = 0u;
    }
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_materials) != SAGE_OK) return SAGE_ERR_RENDER;

    bk->uploaded_nodes = scene->node_count;
    bk->uploaded_prims = scene->prim_count;
    bk->uploaded_scene = scene;
    bk->uploaded_revision = scene->revision;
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
    if (!bk->buf_nodes || bk->uploaded_scene != scene || bk->uploaded_revision != scene->revision) {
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
    gp.mat_meta[0] = bk->uploaded_mats;
    int stochastic = (bk->uploaded_mats > 0u &&
                      (params->samples_per_pixel > 1u || params->enable_random_walk_sss == 1));
    uint32_t total_spp = stochastic ? (params->samples_per_pixel > 1u ? params->samples_per_pixel : 4u) : 1u;
    if (total_spp > 4096u) total_spp = 4096u;
    uint32_t max_b = params->max_bounces ? params->max_bounces : (stochastic ? 6u : 4u);
    if (max_b > 64u) max_b = 64u;
    gp.mat_meta[1] = max_b;
    gp.mat_meta[2] = (params->enable_dispersion >= 0) ? 1u : 0u;
    gp.mat_meta[3] = (uint32_t)scene->has_dispersion;

    uint32_t chunk_cap = stochastic ? 16u : 1u;
    for (uint32_t soff = 0u; soff < total_spp; soff += chunk_cap) {
        uint32_t scount = (total_spp - soff < chunk_cap) ? (total_spp - soff) : chunk_cap;
        uint32_t pt_flags = (stochastic ? 1u : 0u) |
                            ((params->enable_random_walk_sss >= 0) ? 2u : 0u) |
                            ((soff + scount >= total_spp) ? 4u : 0u);
        gp.pt_meta[0] = total_spp;
        gp.pt_meta[1] = soff;
        gp.pt_meta[2] = scount;
        gp.pt_meta[3] = pt_flags;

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
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 8u, bk->buf_materials);
        for (uint32_t i = 0; i < 3u; ++i) sage_gpu_cmd_bind_storage_buffer(bk->gpu, 9u + i, bk->buf_lobes[i]);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 12u, bk->buf_diff_albedo);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 13u, bk->buf_spec_albedo);
        /* Mali-G610 oTRM / Best Practices optimal 8x8=64 workgroups (4 Valhall warps). */
        sage_gpu_cmd_dispatch(bk->gpu, (bk->width + 7u) / 8u, (bk->height + 7u) / 8u, 1u);
        if (sage_gpu_frame_end(bk->gpu) != SAGE_OK) return SAGE_ERR_RENDER;
    }

    uint64_t npix = (uint64_t)bk->width * (uint64_t)bk->height;
    uint64_t vec4_bytes = npix * 4u * sizeof(float);
    if (sage_gpu_buffer_readback(bk->gpu, bk->buf_radiance, 0u, io_buffers->noisy_radiance_rgba, vec4_bytes) != SAGE_OK ||
        sage_gpu_buffer_readback(bk->gpu, bk->buf_normal_rough, 0u, io_buffers->gbuf_normal_rough, vec4_bytes) != SAGE_OK ||
        sage_gpu_buffer_readback(bk->gpu, bk->buf_albedo_depth, 0u, io_buffers->gbuf_albedo_depth, vec4_bytes) != SAGE_OK ||
        sage_gpu_buffer_readback(bk->gpu, bk->buf_motion_miss, 0u, bk->tmp_motion_miss, vec4_bytes) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    float* guides[3] = { io_buffers->diffuse_radiance_rgba, io_buffers->specular_radiance_rgba, io_buffers->transmission_radiance_rgba };
    for (int i = 0; i < 3; ++i) {
        if (guides[i] && sage_gpu_buffer_readback(bk->gpu, bk->buf_lobes[i], 0u, guides[i], vec4_bytes) != SAGE_OK) return SAGE_ERR_RENDER;
    }
    if (io_buffers->diffuse_albedo_rgba &&
        sage_gpu_buffer_readback(bk->gpu, bk->buf_diff_albedo, 0u, io_buffers->diffuse_albedo_rgba, vec4_bytes) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    if (io_buffers->specular_albedo_rgba &&
        sage_gpu_buffer_readback(bk->gpu, bk->buf_spec_albedo, 0u, io_buffers->specular_albedo_rgba, vec4_bytes) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    uint32_t misses = 0u, ssr_hits = 0u;
    for (uint64_t i = 0u; i < npix; ++i) {
        io_buffers->motion_vectors_xy[i * 2u + 0u] = bk->tmp_motion_miss[i * 4u + 0u];
        io_buffers->motion_vectors_xy[i * 2u + 1u] = bk->tmp_motion_miss[i * 4u + 1u];
        uint8_t m = (bk->tmp_motion_miss[i * 4u + 2u] > 0.5f) ? 1u : 0u;
        io_buffers->miss_mask[i] = m;
        if (io_buffers->lobe_id_mask) {
            io_buffers->lobe_id_mask[i] = (uint8_t)(bk->tmp_motion_miss[i * 4u + 3u] + 0.5f);
        }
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
            (uint64_t)bk->uploaded_prims * sizeof(SageRtPrimitive) +
            (uint64_t)(bk->uploaded_mats ? bk->uploaded_mats : 1u) * sizeof(SageMaterialGpu);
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
    SageJobPool* job_pool;
    SageRayTracer* reference;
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
            rt->job_pool = cfg.job_pool;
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
    sage_rt_destroy(rt->reference);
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
    if (!rt || !scene || !params || !out_buffers ||
        !out_buffers->noisy_radiance_rgba || !out_buffers->gbuf_normal_rough ||
        !out_buffers->gbuf_albedo_depth || !out_buffers->motion_vectors_xy || !out_buffers->miss_mask ||
        out_buffers->width != rt->last_stats.width || out_buffers->height != rt->last_stats.height) return SAGE_ERR_ARGUMENT;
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
    out_buffers->noisy_radiance_rgba        = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->gbuf_normal_rough          = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->gbuf_albedo_depth          = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->motion_vectors_xy          = (float*)sage_calloc(&alloc, n * 2u, sizeof(float));
    out_buffers->miss_mask                  = (uint8_t*)sage_calloc(&alloc, n, sizeof(uint8_t));
    out_buffers->diffuse_radiance_rgba      = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->specular_radiance_rgba     = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->transmission_radiance_rgba = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->lobe_id_mask               = (uint8_t*)sage_calloc(&alloc, n, sizeof(uint8_t));
    out_buffers->diffuse_albedo_rgba        = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    out_buffers->specular_albedo_rgba       = (float*)sage_calloc(&alloc, n * 4u, sizeof(float));
    if (!out_buffers->noisy_radiance_rgba || !out_buffers->gbuf_normal_rough ||
        !out_buffers->gbuf_albedo_depth || !out_buffers->motion_vectors_xy ||
        !out_buffers->miss_mask || !out_buffers->diffuse_radiance_rgba ||
        !out_buffers->specular_radiance_rgba || !out_buffers->transmission_radiance_rgba ||
        !out_buffers->lobe_id_mask || !out_buffers->diffuse_albedo_rgba ||
        !out_buffers->specular_albedo_rgba) {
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
    sage_free(&alloc, b->diffuse_radiance_rgba);
    sage_free(&alloc, b->specular_radiance_rgba);
    sage_free(&alloc, b->transmission_radiance_rgba);
    sage_free(&alloc, b->lobe_id_mask);
    sage_free(&alloc, b->diffuse_albedo_rgba);
    sage_free(&alloc, b->specular_albedo_rgba);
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
