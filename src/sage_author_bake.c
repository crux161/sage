/* SPDX-License-Identifier: Apache-2.0 */
/*
 * libsage_author bake kernels: high-to-low object-space normal projection and
 * per-vertex ambient occlusion via hemisphere ray sampling through the dynamic
 * BVH. Host-only, C99.
 */
#include "sage_author_internal.h"

static uint32_t sa_rng(uint32_t* state) {
    *state = *state * 1664525u + 1013904223u;
    return *state;
}
static float sa_rng01(uint32_t* state) {
    return (float)(sa_rng(state) >> 8) / 16777216.0f;
}

typedef struct BakeNormalCtx {
    const SageAuthorMesh* high;
    SageAuthorBvh* high_bvh;
    const SageAuthorMesh* low;
    float* out;
    float max_dist;
} BakeNormalCtx;

static void sa_bake_normal_range(uint32_t begin, uint32_t end, uint32_t thread, void* ud) {
    BakeNormalCtx* ctx = (BakeNormalCtx*)ud;
    uint32_t v;
    (void)thread;
    for (v = begin; v < end; ++v) {
        const float* p = &ctx->low->positions[v * 3u];
        const float* n = &ctx->low->normals[v * 3u];
        float origin[3], dir[3], neg[3];
        float dist = ctx->max_dist, hit_dist;
        uint32_t tri = UINT32_MAX;
        float* out = &ctx->out[v * 3u];
        int hit;
        /* Offset origin slightly along the normal to avoid self-hit. */
        origin[0] = p[0] + n[0] * 1e-4f;
        origin[1] = p[1] + n[1] * 1e-4f;
        origin[2] = p[2] + n[2] * 1e-4f;
        dir[0] = n[0]; dir[1] = n[1]; dir[2] = n[2];
        neg[0] = -n[0]; neg[1] = -n[1]; neg[2] = -n[2];
        hit = sage_author_bvh_ray_hit(ctx->high_bvh, origin, dir, ctx->max_dist, &hit_dist, &tri);
        if (!hit || hit_dist > dist) {
            float d2;
            uint32_t t2 = UINT32_MAX;
            if (sage_author_bvh_ray_hit(ctx->high_bvh, origin, neg, ctx->max_dist, &d2, &t2) &&
                (!hit || d2 < hit_dist)) {
                hit = 1; hit_dist = d2; tri = t2;
            }
        }
        if (hit && tri != UINT32_MAX) {
            const float* p0 = &ctx->high->positions[ctx->high->indices[tri * 3u] * 3u];
            const float* p1 = &ctx->high->positions[ctx->high->indices[tri * 3u + 1u] * 3u];
            const float* p2 = &ctx->high->positions[ctx->high->indices[tri * 3u + 2u] * 3u];
            float e1[3], e2[3], fn[3];
            sa_sub3(e1, p1, p0);
            sa_sub3(e2, p2, p0);
            sa_cross3(fn, e1, e2);
            sa_norm3(fn);
            out[0] = fn[0]; out[1] = fn[1]; out[2] = fn[2];
        } else {
            out[0] = n[0]; out[1] = n[1]; out[2] = n[2];
        }
    }
}

SageResult sage_author_bake_normal(const SageAuthorMesh* high, SageAuthorBvh* high_bvh,
                                   const SageAuthorMesh* low, float* out_normals,
                                   float max_dist, SageJobPool* jobs) {
    BakeNormalCtx ctx;
    if (!high || !high_bvh || !low || !out_normals || max_dist <= 0.0f)
        return SAGE_ERR_ARGUMENT;
    ctx.high = high;
    ctx.high_bvh = high_bvh;
    ctx.low = low;
    ctx.out = out_normals;
    ctx.max_dist = max_dist;
    if (jobs && low->vertex_count > 256u)
        sage_jobs_parallel_for(jobs, low->vertex_count, 256u, sa_bake_normal_range, &ctx);
    else
        sa_bake_normal_range(0u, low->vertex_count, 0u, &ctx);
    return SAGE_OK;
}

typedef struct BakeAoCtx {
    const SageAuthorMesh* mesh;
    SageAuthorBvh* bvh;
    float* out;
    uint32_t samples;
    float radius;
    uint32_t seed;
} BakeAoCtx;

static void sa_bake_ao_range(uint32_t begin, uint32_t end, uint32_t thread, void* ud) {
    BakeAoCtx* ctx = (BakeAoCtx*)ud;
    uint32_t v;
    for (v = begin; v < end; ++v) {
        const float* p = &ctx->mesh->positions[v * 3u];
        const float* n = &ctx->mesh->normals[v * 3u];
        uint32_t state = ctx->seed ^ (v * 2654435761u) ^ (thread * 40503u);
        uint32_t s, occluded = 0u;
        /* Build a tangent basis around the normal. */
        float up[3] = { 0.0f, 1.0f, 0.0f };
        float t[3], b[3];
        if (fabsf(n[1]) > 0.9f) { up[0] = 1.0f; up[1] = 0.0f; up[2] = 0.0f; }
        sa_cross3(t, up, n);
        sa_norm3(t);
        sa_cross3(b, n, t);
        for (s = 0u; s < ctx->samples; ++s) {
            float u1 = sa_rng01(&state), u2 = sa_rng01(&state);
            float r = sqrtf(u1);
            float phi = 6.28318530718f * u2;
            float lx = r * cosf(phi), ly = r * sinf(phi);
            float lz = sqrtf(1.0f - u1 > 0.0f ? 1.0f - u1 : 0.0f);
            float dir[3], origin[3];
            dir[0] = t[0] * lx + b[0] * ly + n[0] * lz;
            dir[1] = t[1] * lx + b[1] * ly + n[1] * lz;
            dir[2] = t[2] * lx + b[2] * ly + n[2] * lz;
            origin[0] = p[0] + n[0] * 1e-3f;
            origin[1] = p[1] + n[1] * 1e-3f;
            origin[2] = p[2] + n[2] * 1e-3f;
            if (sage_author_bvh_ray_hit(ctx->bvh, origin, dir, ctx->radius, NULL, NULL))
                occluded++;
        }
        ctx->out[v] = 1.0f - (float)occluded / (float)ctx->samples;
    }
}

SageResult sage_author_bake_ao(const SageAuthorMesh* mesh, SageAuthorBvh* bvh,
                               float* out_ao, uint32_t samples, float radius,
                               uint32_t seed, SageJobPool* jobs) {
    BakeAoCtx ctx;
    if (!mesh || !bvh || !out_ao || samples == 0u || radius <= 0.0f)
        return SAGE_ERR_ARGUMENT;
    ctx.mesh = mesh;
    ctx.bvh = bvh;
    ctx.out = out_ao;
    ctx.samples = samples;
    ctx.radius = radius;
    ctx.seed = seed;
    if (jobs && mesh->vertex_count > 256u)
        sage_jobs_parallel_for(jobs, mesh->vertex_count, 256u, sa_bake_ao_range, &ctx);
    else
        sa_bake_ao_range(0u, mesh->vertex_count, 0u, &ctx);
    return SAGE_OK;
}
