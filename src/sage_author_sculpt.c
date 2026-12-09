/* SPDX-License-Identifier: Apache-2.0 */
/*
 * libsage_author sculpt kernels: draw / grab / inflate / crease / smooth /
 * pinch with mask-aware falloff, X-plane symmetry, dirty-leaf BVH marking,
 * localized normal recalculation and compact undo deltas. Host-only, C99.
 */
#include "sage_author_internal.h"

typedef struct SculptCtx {
    SageAuthorMesh* mesh;
    SageAuthorBvh* bvh;
    const SageAuthorBrushStroke* stroke;
    SageAuthorBrush brush;
    uint32_t* verts;       /* affected vertex ids (deduped) */
    uint32_t vert_count;
    uint32_t vert_capacity;
    float* snapshot;       /* affected old positions (vert_count * 3) */
} SculptCtx;

static float sa_falloff(float dist, float radius, float exp) {
    float t = 1.0f - sa_clampf(dist / radius, 0.0f, 1.0f);
    if (exp <= 0.0f) return t * t * (3.0f - 2.0f * t); /* smoothstep */
    return powf(t, exp);
}

static void sa_collect_sphere(SculptCtx* ctx, const float center[3], float radius) {
    SageAuthorMesh* m = ctx->mesh;
    SageAuthorBvh* bvh = ctx->bvh;
    uint32_t stack[128];
    uint32_t sp = 0u;
    float r2 = radius * radius;
    if (!bvh || bvh->node_count == 0u) return;
    stack[sp++] = 0u;
    while (sp > 0u) {
        uint32_t ni = stack[--sp];
        const SageRtBvhNode* n = &bvh->nodes[ni];
        /* AABB-sphere overlap */
        float d2 = 0.0f;
        int a;
        for (a = 0; a < 3; ++a) {
            float v = center[a];
            if (v < n->aabb_min[a]) { float d = n->aabb_min[a] - v; d2 += d * d; }
            else if (v > n->aabb_max[a]) { float d = v - n->aabb_max[a]; d2 += d * d; }
        }
        if (d2 > r2) continue;
        if (n->count > 0u) {
            uint32_t t;
            for (t = 0u; t < n->count; ++t) {
                uint32_t tri = bvh->tri_order[n->left_or_first + t];
                uint32_t k;
                for (k = 0u; k < 3u; ++k) {
                    uint32_t v = m->indices[tri * 3u + k];
                    const float* p = &m->positions[v * 3u];
                    float dx = p[0] - center[0], dy = p[1] - center[1], dz = p[2] - center[2];
                    if (dx * dx + dy * dy + dz * dz > r2) continue;
                    sage_author_bvh_mark_dirty(bvh, tri);
                    if (m->brush_stamp[v] == m->brush_epoch) continue;
                    m->brush_stamp[v] = m->brush_epoch;
                    if (ctx->vert_count == ctx->vert_capacity) {
                        uint32_t cap = ctx->vert_capacity ? ctx->vert_capacity * 2u : 256u;
                        uint32_t* nv = (uint32_t*)sage_realloc(&m->alloc, ctx->verts,
                                                               (size_t)cap * sizeof(uint32_t));
                        if (!nv) return;
                        ctx->verts = nv;
                        ctx->vert_capacity = cap;
                    }
                    ctx->verts[ctx->vert_count++] = v;
                }
            }
        } else {
            if (sp + 2u <= 128u) {
                stack[sp++] = n->left_or_first + 1u;
                stack[sp++] = n->left_or_first;
            }
        }
    }
}

/* Displacement for one vertex from a single brush pass (reads snapshot pos). */
static void sa_brush_displace(const SculptCtx* ctx, uint32_t v, const float* pos,
                              const float center[3], const float dir[3], float radius,
                              float strength, float* out_delta) {
    SageAuthorMesh* m = ctx->mesh;
    float dx = pos[0] - center[0], dy = pos[1] - center[1], dz = pos[2] - center[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    float fall = sa_falloff(dist, radius, ctx->stroke->falloff_exp) * m->mask[v];
    float amount = strength * fall;
    out_delta[0] = out_delta[1] = out_delta[2] = 0.0f;
    if (fall <= 0.0f) return;
    switch (ctx->brush) {
        case SAGE_AUTHOR_BRUSH_GRAB:
            out_delta[0] = dir[0] * amount;
            out_delta[1] = dir[1] * amount;
            out_delta[2] = dir[2] * amount;
            break;
        case SAGE_AUTHOR_BRUSH_DRAW:
        case SAGE_AUTHOR_BRUSH_INFLATE: {
            const float* n = &m->normals[v * 3u];
            out_delta[0] = n[0] * amount;
            out_delta[1] = n[1] * amount;
            out_delta[2] = n[2] * amount;
            break;
        }
        case SAGE_AUTHOR_BRUSH_PINCH: {
            float inv = (dist > 1e-6f) ? 1.0f / dist : 0.0f;
            out_delta[0] = -dx * inv * amount;
            out_delta[1] = -dy * inv * amount;
            out_delta[2] = -dz * inv * amount;
            break;
        }
        case SAGE_AUTHOR_BRUSH_CREASE: {
            /* Pull toward the brush axis and lift along the normal. */
            const float* n = &m->normals[v * 3u];
            float inv = (dist > 1e-6f) ? 1.0f / dist : 0.0f;
            out_delta[0] = (-dx * inv * 0.5f + n[0] * 0.5f) * amount;
            out_delta[1] = (-dy * inv * 0.5f + n[1] * 0.5f) * amount;
            out_delta[2] = (-dz * inv * 0.5f + n[2] * 0.5f) * amount;
            break;
        }
        case SAGE_AUTHOR_BRUSH_SMOOTH: {
            /* Laplacian toward neighbor average (computed by caller). */
            break;
        }
        default: break;
    }
}

typedef struct ParallelBrushCtx {
    SculptCtx* ctx;
    float center[3];
    float dir[3];
    float mirror_center[3];
    float mirror_dir[3];
    float radius;
    float strength;
    int symmetry;
} ParallelBrushCtx;

static void sa_brush_parallel(uint32_t begin, uint32_t end, uint32_t thread, void* ud) {
    ParallelBrushCtx* pb = (ParallelBrushCtx*)ud;
    SculptCtx* ctx = pb->ctx;
    SageAuthorMesh* m = ctx->mesh;
    uint32_t i;
    (void)thread;
    for (i = begin; i < end; ++i) {
        uint32_t v = ctx->verts[i];
        const float* pos = &ctx->snapshot[i * 3u];
        float d[3], md[3];
        sa_brush_displace(ctx, v, pos, pb->center, pb->dir, pb->radius, pb->strength, d);
        if (pb->symmetry) {
            sa_brush_displace(ctx, v, pos, pb->mirror_center, pb->mirror_dir,
                              pb->radius, pb->strength, md);
            d[0] += md[0]; d[1] += md[1]; d[2] += md[2];
        }
        m->positions[v * 3u] = pos[0] + d[0];
        m->positions[v * 3u + 1u] = pos[1] + d[1];
        m->positions[v * 3u + 2u] = pos[2] + d[2];
    }
}

SageResult sage_author_sculpt(SageAuthorMesh* mesh, SageAuthorBvh* bvh,
                              const SageAuthorBrushStroke* stroke, SageAuthorBrush brush,
                              SageJobPool* jobs, SageAuthorMeshDelta* out_delta) {
    SculptCtx ctx;
    ParallelBrushCtx pb;
    uint32_t i;
    float dir[3];
    int symmetry;

    if (!mesh || !stroke || stroke->radius <= 0.0f) return SAGE_ERR_ARGUMENT;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mesh = mesh;
    ctx.bvh = bvh;
    ctx.stroke = stroke;
    ctx.brush = brush;

    memcpy(dir, stroke->direction, 3u * sizeof(float));
    sa_norm3(dir);
    symmetry = stroke->symmetry ? 1 : 0;

    mesh->brush_epoch++;
    if (mesh->brush_epoch == 0u) { /* wrapped: reset stamps */
        memset(mesh->brush_stamp, 0, mesh->vertex_count * sizeof(uint32_t));
        mesh->brush_epoch = 1u;
    }
    sa_collect_sphere(&ctx, stroke->center, stroke->radius);
    if (symmetry) {
        float mc[3] = { -stroke->center[0], stroke->center[1], stroke->center[2] };
        sa_collect_sphere(&ctx, mc, stroke->radius);
    }

    /* Snapshot + undo delta. */
    ctx.snapshot = (float*)sage_alloc(&mesh->alloc, (size_t)ctx.vert_count * 3u * sizeof(float));
    if (ctx.vert_count > 0u && !ctx.snapshot) {
        sage_free(&mesh->alloc, ctx.verts);
        return SAGE_ERR_NOMEM;
    }
    for (i = 0u; i < ctx.vert_count; ++i)
        memcpy(&ctx.snapshot[i * 3u], &mesh->positions[ctx.verts[i] * 3u], 3u * sizeof(float));
    if (out_delta) {
        out_delta->count = ctx.vert_count;
        out_delta->vertex_ids = (uint32_t*)sage_alloc(&mesh->alloc,
                                                      (size_t)ctx.vert_count * sizeof(uint32_t));
        out_delta->old_positions = (float*)sage_alloc(&mesh->alloc,
                                                      (size_t)ctx.vert_count * 3u * sizeof(float));
        if (ctx.vert_count > 0u && (!out_delta->vertex_ids || !out_delta->old_positions)) {
            sage_free(&mesh->alloc, out_delta->vertex_ids);
            sage_free(&mesh->alloc, out_delta->old_positions);
            out_delta->vertex_ids = NULL; out_delta->old_positions = NULL; out_delta->count = 0u;
        } else {
            for (i = 0u; i < ctx.vert_count; ++i) {
                out_delta->vertex_ids[i] = ctx.verts[i];
                memcpy(&out_delta->old_positions[i * 3u], &ctx.snapshot[i * 3u], 3u * sizeof(float));
            }
        }
    }

    /* Apply displacement. Smooth uses neighbor averages from the snapshot. */
    if (brush == SAGE_AUTHOR_BRUSH_SMOOTH) {
        for (i = 0u; i < ctx.vert_count; ++i) {
            uint32_t v = ctx.verts[i];
            const float* pos = &ctx.snapshot[i * 3u];
            float avg[3] = { 0, 0, 0 };
            uint32_t j, n = 0u;
            float dx = pos[0] - stroke->center[0], dy = pos[1] - stroke->center[1],
                  dz = pos[2] - stroke->center[2];
            float fall = sa_falloff(sqrtf(dx * dx + dy * dy + dz * dz),
                                    stroke->radius, stroke->falloff_exp) * mesh->mask[v];
            for (j = mesh->adj_offsets[v]; j < mesh->adj_offsets[v + 1u]; ++j) {
                const float* np = &mesh->positions[mesh->adj_neighbors[j] * 3u];
                avg[0] += np[0]; avg[1] += np[1]; avg[2] += np[2];
                n++;
            }
            if (n > 0u) {
                float amount = stroke->strength * fall;
                avg[0] /= (float)n; avg[1] /= (float)n; avg[2] /= (float)n;
                mesh->positions[v * 3u] = pos[0] + (avg[0] - pos[0]) * amount;
                mesh->positions[v * 3u + 1u] = pos[1] + (avg[1] - pos[1]) * amount;
                mesh->positions[v * 3u + 2u] = pos[2] + (avg[2] - pos[2]) * amount;
            }
        }
    } else {
        pb.ctx = &ctx;
        memcpy(pb.center, stroke->center, 3u * sizeof(float));
        memcpy(pb.dir, dir, 3u * sizeof(float));
        pb.mirror_center[0] = -stroke->center[0];
        pb.mirror_center[1] = stroke->center[1];
        pb.mirror_center[2] = stroke->center[2];
        pb.mirror_dir[0] = -dir[0]; pb.mirror_dir[1] = dir[1]; pb.mirror_dir[2] = dir[2];
        pb.radius = stroke->radius;
        pb.strength = stroke->strength;
        pb.symmetry = symmetry;
        if (jobs && ctx.vert_count > 64u)
            sage_jobs_parallel_for(jobs, ctx.vert_count, 64u, sa_brush_parallel, &pb);
        else
            sa_brush_parallel(0u, ctx.vert_count, 0u, &pb);
    }

    /* Dirty BVH leaves were marked during collection; refit only those, then
     * recalculate normals on just the affected vertices (fully localized). */
    if (bvh) sage_author_bvh_refit(bvh);
    sage_author_mesh_recalc_normals_list(mesh, ctx.verts, ctx.vert_count);

    sage_free(&mesh->alloc, ctx.snapshot);
    sage_free(&mesh->alloc, ctx.verts);
    return SAGE_OK;
}
