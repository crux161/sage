/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M20 Tier 2 portable sparse Eulerian gas backend (SAGE_FLUID_CPU_GAS).
 *
 * 8^3 block-masked 3D grid: work is skipped for inactive blocks, while a
 * one-cell halo keeps advected fronts alive. Implements semi-Lagrangian
 * transport, temperature buoyancy, curl-based vorticity confinement, a Jacobi
 * pressure projection, weather wind/rain and M19 mesh-SDF collider injection.
 * Storage is allocated at create; each step reads previous state and writes
 * disjoint cells, so job-pool scheduling preserves output order.
 */
#include "sage/sage_fluid.h"
#include <math.h>
#include <string.h>

#define GAS_BLOCK 8u
#define GAS_MAX_DIM 96u
#define GAS_MIN_DIM 8u
#define GAS_AMBIENT_DEFAULT 293.15f

typedef struct Gas {
    SageAllocator alloc;
    SageFluidConfig cfg;
    SageFluidStats stats;
    uint32_t dims[3], cells, blocks[3], block_count;
    float origin[3], voxel[3];
    float *vel, *vel2;       /* Interleaved xyz per cell. */
    float *den, *den2;
    float *temp, *temp2;
    float *pressure, *pressure2;
    float *divergence;
    float *curl;             /* Interleaved curl xyz per cell. */
    uint8_t *solid;
    uint8_t *solid_group;    /* 1 + collider index, 0 = fluid. */
    uint8_t *active;
    uint8_t *block_mask;
    uint32_t *active_blocks;
    SageFluidParticle *emitters;
    uint32_t emitter_count, emitter_capacity;
    double accumulator;
    float ambient_k, emitter_radius, emission_density;
} Gas;

static float clampf(float x, float a, float b) { return fmaxf(a, fminf(b, x)); }

static uint32_t gas_cell(const Gas *g, uint32_t x, uint32_t y, uint32_t z) {
    return x + g->dims[0] * (y + g->dims[1] * z);
}

static uint32_t gas_block_of(const Gas *g, uint32_t i) {
    uint32_t x = i % g->dims[0], y = (i / g->dims[0]) % g->dims[1], z = i / (g->dims[0] * g->dims[1]);
    return (z / GAS_BLOCK) * g->blocks[0] * g->blocks[1] + (y / GAS_BLOCK) * g->blocks[0] +
           x / GAS_BLOCK;
}

static void cell_center(const Gas *g, uint32_t i, float p[3]) {
    uint32_t x = i % g->dims[0], y = (i / g->dims[0]) % g->dims[1], z = i / (g->dims[0] * g->dims[1]);
    p[0] = g->origin[0] + ((float)x + .5f) * g->voxel[0];
    p[1] = g->origin[1] + ((float)y + .5f) * g->voxel[1];
    p[2] = g->origin[2] + ((float)z + .5f) * g->voxel[2];
}

static void sample1_impl(const Gas *g, const float *field, const float pos[3], int comps,
                         float out[3]) {
    float f[3], t[3];
    uint32_t base[3], next[3];
    for (int k = 0; k < 3; ++k) {
        f[k] = clampf((pos[k] - g->origin[k]) / g->voxel[k] - .5f, 0, (float)g->dims[k] - 1);
        base[k] = (uint32_t)floorf(f[k]);
        t[k] = f[k] - (float)base[k];
        next[k] = base[k] + 1 < g->dims[k] ? base[k] + 1 : base[k];
    }
    for (int c = 0; c < comps; ++c) {
        float v000 = field[comps * gas_cell(g, base[0], base[1], base[2]) + c];
        float v100 = field[comps * gas_cell(g, next[0], base[1], base[2]) + c];
        float v010 = field[comps * gas_cell(g, base[0], next[1], base[2]) + c];
        float v110 = field[comps * gas_cell(g, next[0], next[1], base[2]) + c];
        float v001 = field[comps * gas_cell(g, base[0], base[1], next[2]) + c];
        float v101 = field[comps * gas_cell(g, next[0], base[1], next[2]) + c];
        float v011 = field[comps * gas_cell(g, base[0], next[1], next[2]) + c];
        float v111 = field[comps * gas_cell(g, next[0], next[1], next[2]) + c];
        float x00 = v000 + (v100 - v000) * t[0];
        float x10 = v010 + (v110 - v010) * t[0];
        float x01 = v001 + (v101 - v001) * t[0];
        float x11 = v011 + (v111 - v011) * t[0];
        float y0 = x00 + (x10 - x00) * t[1];
        float y1 = x01 + (x11 - x01) * t[1];
        out[c] = y0 + (y1 - y0) * t[2];
    }
}

static float sample1(const Gas *g, const float *field, const float pos[3]) {
    float out[1];
    sample1_impl(g, field, pos, 1, out);
    return out[0];
}

static void sample3(const Gas *g, const float *field, const float pos[3], float out[3]) {
    sample1_impl(g, field, pos, 3, out);
}

static void gas_destroy(void *raw) {
    Gas *g = (Gas *)raw;
    if (!g)
        return;
    SageAllocator a = g->alloc;
    sage_free(&a, g->vel);
    sage_free(&a, g->vel2);
    sage_free(&a, g->den);
    sage_free(&a, g->den2);
    sage_free(&a, g->temp);
    sage_free(&a, g->temp2);
    sage_free(&a, g->pressure);
    sage_free(&a, g->pressure2);
    sage_free(&a, g->divergence);
    sage_free(&a, g->curl);
    sage_free(&a, g->solid);
    sage_free(&a, g->solid_group);
    sage_free(&a, g->active);
    sage_free(&a, g->block_mask);
    sage_free(&a, g->active_blocks);
    sage_free(&a, g->emitters);
    sage_free(&a, g);
}

static uint64_t gas_bytes(const Gas *g) {
    /* 16 float fields (velocity, density and temperature ping-pong, pressure
     * ping-pong, divergence, interleaved curl), 3 byte fields per cell,
     * block mask/list and emitters. */
    return sizeof(Gas) + ((uint64_t)g->cells * 16u) * 4u + (uint64_t)g->cells * 3u +
           (uint64_t)g->block_count * 5u +
           (uint64_t)g->emitter_capacity * sizeof(SageFluidParticle);
}

static int gas_fit_budget(Gas *g, uint64_t budget) {
    while (gas_bytes(g) > budget) {
        uint32_t largest = 0;
        for (int k = 1; k < 3; ++k)
            if (g->dims[k] > g->dims[largest]) largest = (uint32_t)k;
        if (g->dims[largest] <= GAS_MIN_DIM)
            return 0;
        g->dims[largest]--;
        g->cells = g->dims[0] * g->dims[1] * g->dims[2];
        for (int k = 0; k < 3; ++k) {
            g->blocks[k] = (g->dims[k] + GAS_BLOCK - 1u) / GAS_BLOCK;
            g->voxel[k] = (g->cfg.bounds_max[k] - g->cfg.bounds_min[k]) / (float)g->dims[k];
        }
        g->block_count = g->blocks[0] * g->blocks[1] * g->blocks[2];
    }
    return 1;
}

static void *gas_create(const SageFluidConfig *c, const SageAllocator *a) {
    Gas *g;
    if (!c || c->dimensions != 3 || !isfinite(c->spacing_m) || c->spacing_m <= 0)
        return NULL;
    g = (Gas *)sage_calloc(a, 1, sizeof(*g));
    if (!g)
        return NULL;
    g->alloc = *a;
    g->cfg = *c;
    g->ambient_k = (isfinite(c->gas_ambient_temperature_k) && c->gas_ambient_temperature_k > 0)
                       ? c->gas_ambient_temperature_k
                       : GAS_AMBIENT_DEFAULT;
    g->emitter_radius = (isfinite(c->gas_emitter_radius_m) && c->gas_emitter_radius_m > 0)
                            ? c->gas_emitter_radius_m
                            : c->spacing_m * 3;
    g->emission_density =
        (isfinite(c->gas_emission_density) && c->gas_emission_density > 0)
            ? c->gas_emission_density
            : 8.0f;
    for (int k = 0; k < 3; ++k) {
        float extent = c->bounds_max[k] - c->bounds_min[k];
        uint32_t dim = c->gas_dimensions[k];
        if (!dim) {
            float raw = extent / c->spacing_m;
            if (!isfinite(raw) || raw < (float)GAS_MIN_DIM)
                dim = GAS_MIN_DIM;
            else if (raw > (float)GAS_MAX_DIM)
                dim = GAS_MAX_DIM;
            else
                dim = (uint32_t)lrintf(raw);
        }
        if (dim < 4 || dim > GAS_MAX_DIM) {
            gas_destroy(g);
            return NULL;
        }
        g->dims[k] = dim;
        g->origin[k] = c->bounds_min[k];
        g->voxel[k] = extent / (float)dim;
        g->blocks[k] = (dim + GAS_BLOCK - 1u) / GAS_BLOCK;
    }
    g->cells = g->dims[0] * g->dims[1] * g->dims[2];
    g->block_count = g->blocks[0] * g->blocks[1] * g->blocks[2];
    g->emitter_capacity = c->capacity;
    if (!gas_fit_budget(g, c->memory_budget_bytes)) {
        gas_destroy(g);
        return NULL;
    }
    g->vel = (float *)sage_calloc(a, g->cells * 3u, 4);
    g->vel2 = (float *)sage_calloc(a, g->cells * 3u, 4);
    g->den = (float *)sage_calloc(a, g->cells, 4);
    g->den2 = (float *)sage_calloc(a, g->cells, 4);
    g->temp = (float *)sage_calloc(a, g->cells, 4);
    g->temp2 = (float *)sage_calloc(a, g->cells, 4);
    g->pressure = (float *)sage_calloc(a, g->cells, 4);
    g->pressure2 = (float *)sage_calloc(a, g->cells, 4);
    g->divergence = (float *)sage_calloc(a, g->cells, 4);
    g->curl = (float *)sage_calloc(a, g->cells * 3u, 4);
    g->solid = (uint8_t *)sage_calloc(a, g->cells, 1);
    g->solid_group = (uint8_t *)sage_calloc(a, g->cells, 1);
    g->active = (uint8_t *)sage_calloc(a, g->cells, 1);
    g->block_mask = (uint8_t *)sage_calloc(a, g->block_count, 1);
    g->active_blocks = (uint32_t *)sage_calloc(a, g->block_count, 4);
    g->emitters = (SageFluidParticle *)sage_calloc(a, g->emitter_capacity, sizeof(SageFluidParticle));
    if (!g->vel || !g->vel2 || !g->den || !g->den2 || !g->temp || !g->temp2 || !g->pressure ||
        !g->pressure2 || !g->divergence || !g->curl || !g->solid || !g->solid_group || !g->active ||
        !g->block_mask || !g->active_blocks || !g->emitters) {
        gas_destroy(g);
        return NULL;
    }
    for (uint32_t i = 0; i < g->cells; ++i)
        g->temp[i] = g->temp2[i] = g->ambient_k;
    g->stats.backend = SAGE_FLUID_CPU_GAS;
    g->stats.allocated_bytes = gas_bytes(g);
    g->stats.diagnostics = SAGE_FLUID_DIAGNOSTIC_DENSITY | SAGE_FLUID_DIAGNOSTIC_CFL;
    return g;
}

static SageResult gas_emit(void *raw, const SageFluidParticle *p, uint32_t n) {
    Gas *g = (Gas *)raw;
    if (n > g->emitter_capacity - g->emitter_count)
        return SAGE_ERR_LIMIT;
    if (n)
        memcpy(g->emitters + g->emitter_count, p, (size_t)n * sizeof(*p));
    g->emitter_count += n;
    return SAGE_OK;
}

/* Mark cells with smoke/heat/motion and collect active blocks. A one-cell
 * halo makes neighbouring blocks active so transport cannot fall off a face. */
static void gas_rebuild_activity(Gas *g) {
    float speed2_max = 0, temp_max = g->ambient_k;
    uint32_t active_cells = 0;
    for (uint32_t i = 0; i < g->cells; ++i) {
        float *v = g->vel + 3 * i;
        float speed2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        int on = g->den[i] > 1e-4f || g->temp[i] > g->ambient_k + 1e-3f || speed2 > 1e-6f;
        g->active[i] = (uint8_t)on;
        active_cells += (uint32_t)on;
        if (speed2 > speed2_max) speed2_max = speed2;
        if (g->temp[i] > temp_max) temp_max = g->temp[i];
    }
    memset(g->block_mask, 0, g->block_count);
    for (uint32_t bz = 0; bz < g->blocks[2]; ++bz)
        for (uint32_t by = 0; by < g->blocks[1]; ++by)
            for (uint32_t bx = 0; bx < g->blocks[0]; ++bx) {
                uint32_t x0 = bx * GAS_BLOCK, y0 = by * GAS_BLOCK, z0 = bz * GAS_BLOCK;
                uint32_t xa = x0 ? x0 - 1 : 0, ya = y0 ? y0 - 1 : 0, za = z0 ? z0 - 1 : 0;
                uint32_t xb = x0 + GAS_BLOCK < g->dims[0] ? x0 + GAS_BLOCK : g->dims[0] - 1;
                uint32_t yb = y0 + GAS_BLOCK < g->dims[1] ? y0 + GAS_BLOCK : g->dims[1] - 1;
                uint32_t zb = z0 + GAS_BLOCK < g->dims[2] ? z0 + GAS_BLOCK : g->dims[2] - 1;
                int on = 0;
                for (uint32_t z = za; z <= zb && !on; ++z)
                    for (uint32_t y = ya; y <= yb && !on; ++y)
                        for (uint32_t x = xa; x <= xb; ++x)
                            if (g->active[gas_cell(g, x, y, z)]) {
                                on = 1;
                                break;
                            }
                g->block_mask[bz * g->blocks[0] * g->blocks[1] + by * g->blocks[0] + bx] =
                    (uint8_t)on;
            }
    g->stats.active_blocks = 0;
    for (uint32_t b = 0; b < g->block_count; ++b)
        if (g->block_mask[b])
            g->active_blocks[g->stats.active_blocks++] = b;
    g->stats.active_cells = active_cells;
    g->stats.max_temperature_k = temp_max;
    g->stats.max_speed_mps = sqrtf(speed2_max);
}

/* World-space AABB of an M19 SDF collider, including rigid pose and scale. */
static void sdf_world_aabb(const SageFluidSdfCollider *sc, float out_min[3], float out_max[3]) {
    const SagePhysMeshSdf *sdf = sc->sdf;
    float q[4], len = 0, center[3] = {0}, half[3];
    for (int k = 0; k < 4; ++k) len += sc->rotation[k] * sc->rotation[k];
    for (int k = 0; k < 4; ++k)
        q[k] = len > 1e-12f ? sc->rotation[k] / sqrtf(len) : (k == 3 ? 1 : 0);
    for (int k = 0; k < 3; ++k) {
        center[k] = .5f * (sdf->aabb_min[k] + sdf->aabb_max[k]);
        half[k] = .5f * (sdf->aabb_max[k] - sdf->aabb_min[k]);
    }
    for (int k = 0; k < 3; ++k) {
        out_min[k] = INFINITY;
        out_max[k] = -INFINITY;
    }
    for (int corner = 0; corner < 8; ++corner) {
        float local[3], t[3], world[3];
        for (int k = 0; k < 3; ++k) {
            float sign = (corner & (1 << k)) ? 1.0f : -1.0f;
            local[k] = (center[k] + sign * half[k]) * sc->scale;
        }
        /* q rotates local -> world (SageFluidSdfCollider convention). */
        t[0] = 2 * (q[1] * local[2] - q[2] * local[1]);
        t[1] = 2 * (q[2] * local[0] - q[0] * local[2]);
        t[2] = 2 * (q[0] * local[1] - q[1] * local[0]);
        world[0] = local[0] + q[3] * t[0] + (q[1] * t[2] - q[2] * t[1]);
        world[1] = local[1] + q[3] * t[1] + (q[2] * t[0] - q[0] * t[2]);
        world[2] = local[2] + q[3] * t[2] + (q[0] * t[1] - q[1] * t[0]);
        for (int k = 0; k < 3; ++k) {
            world[k] += sc->translation[k];
            if (world[k] < out_min[k]) out_min[k] = world[k];
            if (world[k] > out_max[k]) out_max[k] = world[k];
        }
    }
}

typedef struct SolidJob {
    Gas *g;
    const SageFluidCollider *cs;
    uint32_t index;
    float aabb_min[3], aabb_max[3];
} SolidJob;

static void solid_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)worker;
    SolidJob *job = (SolidJob *)raw;
    Gas *g = job->g;
    float threshold = .5f * fminf(g->voxel[0], fminf(g->voxel[1], g->voxel[2]));
    for (uint32_t i = begin; i < end; ++i) {
        float p[3], normal[3] = {0}, cv[3] = {0};
        cell_center(g, i, p);
        if (p[0] < job->aabb_min[0] || p[0] > job->aabb_max[0] || p[1] < job->aabb_min[1] ||
            p[1] > job->aabb_max[1] || p[2] < job->aabb_min[2] || p[2] > job->aabb_max[2])
            continue;
        if (job->cs[job->index].distance(job->cs[job->index].context, p, normal, cv) < threshold) {
            g->solid[i] = 1;
            g->solid_group[i] = (uint8_t)(job->index + 1u);
            for (int k = 0; k < 3; ++k) g->vel[3 * i + k] = cv[k];
            g->den[i] = 0;
            g->temp[i] = g->ambient_k;
            g->active[i] = 1;
        }
    }
}

static void gas_raster_solid(Gas *g, const SageFluidCollider *cs, uint32_t n) {
    memset(g->solid, 0, g->cells);
    memset(g->solid_group, 0, g->cells);
    for (uint32_t c = 0; c < n; ++c) {
        float normal[3] = {0}, cv[3] = {0};
        if (cs[c].distance == sage_fluid_mesh_distance && cs[c].context) {
            const SageFluidSdfCollider *sc = (const SageFluidSdfCollider *)cs[c].context;
            SolidJob job;
            if (!sc->sdf || sc->sdf->dim_x < 2 || sc->sdf->dim_y < 2 || sc->sdf->dim_z < 2 ||
                !sc->sdf->distances || !isfinite(sc->scale) || sc->scale <= 0)
                continue;
            sdf_world_aabb(sc, job.aabb_min, job.aabb_max);
            for (int k = 0; k < 3; ++k) {
                job.aabb_min[k] -= g->voxel[k];
                job.aabb_max[k] += g->voxel[k];
            }
            job.g = g;
            job.cs = cs;
            job.index = c;
            if (g->cfg.jobs)
                (void)sage_jobs_parallel_for(g->cfg.jobs, g->cells, 256, solid_rows, &job);
            else
                solid_rows(0, g->cells, 0, &job);
        } else {
            float threshold = .5f * fminf(g->voxel[0], fminf(g->voxel[1], g->voxel[2]));
            for (uint32_t i = 0; i < g->cells; ++i) {
                float p[3];
                cell_center(g, i, p);
                if (cs[c].distance(cs[c].context, p, normal, cv) < threshold) {
                    g->solid[i] = 1;
                    g->solid_group[i] = (uint8_t)(c + 1u);
                    for (int k = 0; k < 3; ++k) g->vel[3 * i + k] = cv[k];
                    g->den[i] = 0;
                    g->temp[i] = g->ambient_k;
                    g->active[i] = 1;
                }
            }
        }
    }
}

/* Re-impose collider velocity on solid cells after projection. */
static void gas_enforce_solid(Gas *g, const SageFluidCollider *cs, uint32_t n) {
    float threshold = .5f * fminf(g->voxel[0], fminf(g->voxel[1], g->voxel[2]));
    for (uint32_t i = 0; i < g->cells; ++i) {
        uint32_t group;
        float p[3], normal[3] = {0}, cv[3] = {0};
        if (!g->solid[i])
            continue;
        group = g->solid_group[i];
        if (!group || group > n || !cs)
            continue;
        cell_center(g, i, p);
        if (cs[group - 1].distance(cs[group - 1].context, p, normal, cv) < threshold)
            for (int k = 0; k < 3; ++k) g->vel[3 * i + k] = cv[k];
    }
}

static void gas_emit_sources(Gas *g, float dt) {
    float sigma = fmaxf(g->emitter_radius * .5f, 1e-3f);
    float blend = fminf(1.0f, dt * 4.0f);
    for (uint32_t e = 0; e < g->emitter_count; ++e) {
        const SageFluidParticle *p = g->emitters + e;
        int64_t lo[3], hi[3];
        int empty = 0;
        for (int k = 0; k < 3; ++k) {
            lo[k] = (int64_t)floorf((p->position[k] - 3 * sigma - g->origin[k]) / g->voxel[k] - .5f);
            hi[k] = (int64_t)ceilf((p->position[k] + 3 * sigma - g->origin[k]) / g->voxel[k] - .5f);
            if (lo[k] < 0) lo[k] = 0;
            if (hi[k] >= (int64_t)g->dims[k]) hi[k] = (int64_t)g->dims[k] - 1;
            if (lo[k] > hi[k]) empty = 1;
        }
        if (empty)
            continue;
        for (int64_t z = lo[2]; z <= hi[2]; ++z)
            for (int64_t y = lo[1]; y <= hi[1]; ++y)
                for (int64_t x = lo[0]; x <= hi[0]; ++x) {
                    float d2 = 0, center[3];
                    uint32_t i = gas_cell(g, (uint32_t)x, (uint32_t)y, (uint32_t)z);
                    cell_center(g, i, center);
                    for (int k = 0; k < 3; ++k) {
                        float d = center[k] - p->position[k];
                        d2 += d * d;
                    }
                    float w = expf(-d2 / (2 * sigma * sigma));
                    if (w < .01f)
                        continue;
                    g->den[i] += w * g->emission_density * dt;
                    if (g->den[i] > 32) g->den[i] = 32;
                    g->temp[i] += (fmaxf(p->temperature_k, g->ambient_k) - g->temp[i]) * w * blend;
                    for (int k = 0; k < 3; ++k)
                        g->vel[3 * i + k] += (p->velocity[k] - g->vel[3 * i + k]) * w * blend;
                    g->active[i] = 1;
                }
    }
}

static void gas_forces(Gas *g, const SageWeatherState *weather) {
    float dt = g->cfg.fixed_dt;
    float wind[3] = {0}, rain = 0;
    if (weather) {
        wind[0] = weather->wind_dir[0] * (weather->wind_speed_mps + weather->wind_gust_mps);
        wind[2] = weather->wind_dir[1] * (weather->wind_speed_mps + weather->wind_gust_mps);
        rain = weather->rain_intensity;
    }
    for (uint32_t i = 0; i < g->cells; ++i) {
        float *v = g->vel + 3 * i;
        float heat;
        if (!g->block_mask[gas_block_of(g, i)] || g->solid[i])
            continue;
        heat = g->temp[i] / g->ambient_k - 1;
        if (heat > 0)
            v[1] += dt * g->cfg.gas_buoyancy * 9.81f * fminf(heat, 6.0f);
        if (weather) {
            float relax = fminf(1.0f, dt * (.35f + 2.5f * rain));
            v[0] += (wind[0] - v[0]) * relax;
            v[1] += (0 - v[1]) * relax * .15f;
            v[2] += (wind[2] - v[2]) * relax;
        }
    }
}

static void gas_vorticity(Gas *g) {
    float h[3] = {g->voxel[0], g->voxel[1], g->voxel[2]};
    for (uint32_t i = 0; i < g->cells; ++i) {
        uint32_t x = i % g->dims[0], y = (i / g->dims[0]) % g->dims[1],
                 z = i / (g->dims[0] * g->dims[1]);
        uint32_t x0, x1, y0, y1, z0, z1;
        float sx, sy, sz, *vx0, *vx1, *vy0, *vy1, *vz0, *vz1;
        if (!g->block_mask[gas_block_of(g, i)]) {
            g->curl[3 * i] = g->curl[3 * i + 1] = g->curl[3 * i + 2] = 0;
            continue;
        }
        x0 = x ? x - 1 : x; x1 = x + 1 < g->dims[0] ? x + 1 : x;
        y0 = y ? y - 1 : y; y1 = y + 1 < g->dims[1] ? y + 1 : y;
        z0 = z ? z - 1 : z; z1 = z + 1 < g->dims[2] ? z + 1 : z;
        sx = (x1 > x0) ? 1.0f / ((float)(x1 - x0) * h[0]) : 0;
        sy = (y1 > y0) ? 1.0f / ((float)(y1 - y0) * h[1]) : 0;
        sz = (z1 > z0) ? 1.0f / ((float)(z1 - z0) * h[2]) : 0;
        vx0 = g->vel + 3 * gas_cell(g, x0, y, z);
        vx1 = g->vel + 3 * gas_cell(g, x1, y, z);
        vy0 = g->vel + 3 * gas_cell(g, x, y0, z);
        vy1 = g->vel + 3 * gas_cell(g, x, y1, z);
        vz0 = g->vel + 3 * gas_cell(g, x, y, z0);
        vz1 = g->vel + 3 * gas_cell(g, x, y, z1);
        g->curl[3 * i] = (vz1[2] - vz0[2]) * sy - (vy1[1] - vy0[1]) * sz;
        g->curl[3 * i + 1] = (vx1[2] - vx0[2]) * sz - (vz1[0] - vz0[0]) * sx;
        g->curl[3 * i + 2] = (vy1[0] - vy0[0]) * sx - (vx1[1] - vx0[1]) * sy;
    }
    if (!(g->cfg.gas_vorticity > 0))
        return;
    for (uint32_t i = 0; i < g->cells; ++i) {
        uint32_t x, y, z, x0, x1, y0, y1, z0, z1;
        float sx, sy, sz, grad[3], glen, mc[7];
        const float *w;
        if (!g->block_mask[gas_block_of(g, i)] || g->solid[i])
            continue;
        x = i % g->dims[0]; y = (i / g->dims[0]) % g->dims[1]; z = i / (g->dims[0] * g->dims[1]);
        x0 = x ? x - 1 : x; x1 = x + 1 < g->dims[0] ? x + 1 : x;
        y0 = y ? y - 1 : y; y1 = y + 1 < g->dims[1] ? y + 1 : y;
        z0 = z ? z - 1 : z; z1 = z + 1 < g->dims[2] ? z + 1 : z;
        sx = (x1 > x0) ? 1.0f / ((float)(x1 - x0) * g->voxel[0]) : 0;
        sy = (y1 > y0) ? 1.0f / ((float)(y1 - y0) * g->voxel[1]) : 0;
        sz = (z1 > z0) ? 1.0f / ((float)(z1 - z0) * g->voxel[2]) : 0;
        {
            uint32_t cells[6] = {gas_cell(g, x1, y, z), gas_cell(g, x0, y, z),
                                 gas_cell(g, x, y1, z), gas_cell(g, x, y0, z),
                                 gas_cell(g, x, y, z1), gas_cell(g, x, y, z0)};
            for (int k = 0; k < 6; ++k) {
                const float *c = g->curl + 3 * cells[k];
                mc[k] = sqrtf(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
            }
        }
        grad[0] = (mc[0] - mc[1]) * .5f * sx;
        grad[1] = (mc[2] - mc[3]) * .5f * sy;
        grad[2] = (mc[4] - mc[5]) * .5f * sz;
        glen = sqrtf(grad[0] * grad[0] + grad[1] * grad[1] + grad[2] * grad[2]);
        if (glen < 1e-5f)
            continue;
        for (int k = 0; k < 3; ++k) grad[k] /= glen;
        w = g->curl + 3 * i;
        {
            float force[3] = {grad[1] * w[2] - grad[2] * w[1],
                              grad[2] * w[0] - grad[0] * w[2],
                              grad[0] * w[1] - grad[1] * w[0]};
            float scale = g->cfg.gas_vorticity * fminf(g->voxel[0], fminf(g->voxel[1], g->voxel[2]));
            for (int k = 0; k < 3; ++k)
                g->vel[3 * i + k] += force[k] * scale * g->cfg.fixed_dt * 8.0f;
        }
    }
}

static void gas_cfl(Gas *g) {
    float h = fminf(g->voxel[0], fminf(g->voxel[1], g->voxel[2]));
    float max_speed = h / g->cfg.fixed_dt * .4f;
    for (uint32_t i = 0; i < g->cells; ++i) {
        float *v = g->vel + 3 * i;
        float s2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (s2 > max_speed * max_speed) {
            float s = max_speed / sqrtf(s2);
            v[0] *= s; v[1] *= s; v[2] *= s;
            ++g->stats.cfl_limited_particles;
        }
    }
}

static void gas_advect_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)worker;
    Gas *g = (Gas *)raw;
    float dt = g->cfg.fixed_dt;
    for (uint32_t i = begin; i < end; ++i) {
        float p[3], v[3], back[3], nv[3];
        if (!g->block_mask[gas_block_of(g, i)]) {
            g->vel2[3 * i] = g->vel2[3 * i + 1] = g->vel2[3 * i + 2] = 0;
            g->den2[i] = 0;
            g->temp2[i] = g->ambient_k;
            continue;
        }
        cell_center(g, i, p);
        if (g->solid[i]) {
            for (int k = 0; k < 3; ++k) g->vel2[3 * i + k] = g->vel[3 * i + k];
            g->den2[i] = 0;
            g->temp2[i] = g->ambient_k;
            continue;
        }
        sample3(g, g->vel, p, v);
        for (int k = 0; k < 3; ++k) back[k] = p[k] - v[k] * dt;
        sample3(g, g->vel, back, nv);
        for (int k = 0; k < 3; ++k) g->vel2[3 * i + k] = nv[k];
        g->den2[i] = sample1(g, g->den, back);
        g->temp2[i] = g->ambient_k + (sample1(g, g->temp, back) - g->ambient_k) * .997f;
    }
}

static float velocity_component(const Gas *g, uint32_t i, int k) {
    return g->solid[i] ? 0.0f : g->vel[3 * i + k];
}

static void gas_project_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)worker;
    Gas *g = (Gas *)raw;
    uint32_t nx = g->dims[0], ny = g->dims[1], nz = g->dims[2];
    float hx = g->voxel[0], hy = g->voxel[1], hz = g->voxel[2];
    for (uint32_t i = begin; i < end; ++i) {
        uint32_t x, y, z, x0, x1, y0, y1, z0, z1;
        if (!g->block_mask[gas_block_of(g, i)]) {
            g->divergence[i] = 0;
            g->pressure2[i] = 0;
            continue;
        }
        x = i % nx; y = (i / nx) % ny; z = i / (nx * ny);
        x0 = x ? x - 1 : x; x1 = x + 1 < nx ? x + 1 : x;
        y0 = y ? y - 1 : y; y1 = y + 1 < ny ? y + 1 : y;
        z0 = z ? z - 1 : z; z1 = z + 1 < nz ? z + 1 : z;
        g->divergence[i] =
            g->solid[i] ? 0
                        : (x1 > x0 ? (velocity_component(g, gas_cell(g, x1, y, z), 0) -
                                      velocity_component(g, gas_cell(g, x0, y, z), 0)) /
                                         ((float)(x1 - x0) * hx)
                                    : 0) +
                              (y1 > y0 ? (velocity_component(g, gas_cell(g, x, y1, z), 1) -
                                          velocity_component(g, gas_cell(g, x, y0, z), 1)) /
                                             ((float)(y1 - y0) * hy)
                                        : 0) +
                              (z1 > z0 ? (velocity_component(g, gas_cell(g, x, y, z1), 2) -
                                          velocity_component(g, gas_cell(g, x, y, z0), 2)) /
                                             ((float)(z1 - z0) * hz)
                                        : 0);
        g->pressure2[i] = g->pressure[i];
    }
}

static void gas_pressure_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)worker;
    Gas *g = (Gas *)raw;
    uint32_t nx = g->dims[0], ny = g->dims[1], nz = g->dims[2];
    float h2 = (g->voxel[0] * g->voxel[0] + g->voxel[1] * g->voxel[1] +
                g->voxel[2] * g->voxel[2]) /
               3.0f;
    for (uint32_t i = begin; i < end; ++i) {
        uint32_t x, y, z, x0, x1, y0, y1, z0, z1;
        if (g->solid[i] || !g->block_mask[gas_block_of(g, i)]) {
            g->pressure2[i] = 0;
            continue;
        }
        x = i % nx; y = (i / nx) % ny; z = i / (nx * ny);
        x0 = x ? x - 1 : x; x1 = x + 1 < nx ? x + 1 : x;
        y0 = y ? y - 1 : y; y1 = y + 1 < ny ? y + 1 : y;
        z0 = z ? z - 1 : z; z1 = z + 1 < nz ? z + 1 : z;
        g->pressure2[i] = (g->pressure[gas_cell(g, x1, y, z)] + g->pressure[gas_cell(g, x0, y, z)] +
                           g->pressure[gas_cell(g, x, y1, z)] + g->pressure[gas_cell(g, x, y0, z)] +
                           g->pressure[gas_cell(g, x, y, z1)] + g->pressure[gas_cell(g, x, y, z0)] -
                           g->divergence[i] * h2) * (1.0f / 6.0f);
    }
}

static void gas_subtract_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)worker;
    Gas *g = (Gas *)raw;
    uint32_t nx = g->dims[0], ny = g->dims[1], nz = g->dims[2];
    for (uint32_t i = begin; i < end; ++i) {
        uint32_t x, y, z, x0, x1, y0, y1, z0, z1;
        float *v;
        if (g->solid[i] || !g->block_mask[gas_block_of(g, i)])
            continue;
        x = i % nx; y = (i / nx) % ny; z = i / (nx * ny);
        x0 = x ? x - 1 : x; x1 = x + 1 < nx ? x + 1 : x;
        y0 = y ? y - 1 : y; y1 = y + 1 < ny ? y + 1 : y;
        z0 = z ? z - 1 : z; z1 = z + 1 < nz ? z + 1 : z;
        v = g->vel + 3 * i;
        if (x1 > x0)
            v[0] -= (g->pressure[gas_cell(g, x1, y, z)] - g->pressure[gas_cell(g, x0, y, z)]) /
                    ((float)(x1 - x0) * g->voxel[0]);
        if (y1 > y0)
            v[1] -= (g->pressure[gas_cell(g, x, y1, z)] - g->pressure[gas_cell(g, x, y0, z)]) /
                    ((float)(y1 - y0) * g->voxel[1]);
        if (z1 > z0)
            v[2] -= (g->pressure[gas_cell(g, x, y, z1)] - g->pressure[gas_cell(g, x, y, z0)]) /
                    ((float)(z1 - z0) * g->voxel[2]);
    }
}

static void gas_dissipate(Gas *g) {
    float dt = g->cfg.fixed_dt;
    float decay = expf(-fmaxf(g->cfg.gas_dissipation_per_second, 0) * dt);
    float cool = expf(-1.4f * dt);
    uint32_t nx = g->dims[0], ny = g->dims[1], nz = g->dims[2];
    for (uint32_t i = 0; i < g->cells; ++i) {
        uint32_t x = i % nx, y = (i / nx) % ny, z = i / (nx * ny);
        float edge = 1.0f;
        if (x == 0 || y == 0 || z == 0 || x + 1 == nx || y + 1 == ny || z + 1 == nz)
            edge = .8f;
        else if (x == 1 || y == 1 || z == 1 || x + 2 == nx || y + 2 == ny || z + 2 == nz)
            edge = .94f;
        g->den[i] *= decay * edge;
        g->temp[i] = g->ambient_k + (g->temp[i] - g->ambient_k) * cool;
        if (g->den[i] < 1e-5f) g->den[i] = 0;
        if (g->temp[i] < g->ambient_k + 1e-3f) g->temp[i] = g->ambient_k;
    }
}

static void gas_swap(Gas *g) {
    float *t;
    t = g->vel; g->vel = g->vel2; g->vel2 = t;
    t = g->den; g->den = g->den2; g->den2 = t;
    t = g->temp; g->temp = g->temp2; g->temp2 = t;
    t = g->pressure; g->pressure = g->pressure2; g->pressure2 = t;
}

static void gas_step(Gas *g, const SageWeatherState *weather, const SageFluidCollider *cs,
                     uint32_t n) {
    uint32_t iterations = g->cfg.iterations < 8 ? 8 : g->cfg.iterations;
    if (iterations > 16) iterations = 16;
    gas_raster_solid(g, cs, n);
    gas_emit_sources(g, g->cfg.fixed_dt);
    gas_rebuild_activity(g);
    gas_forces(g, weather);
    gas_vorticity(g);
    gas_cfl(g);
    if (g->cfg.jobs)
        (void)sage_jobs_parallel_for(g->cfg.jobs, g->cells, 256, gas_advect_rows, g);
    else
        gas_advect_rows(0, g->cells, 0, g);
    gas_swap(g);
    if (g->cfg.jobs) {
        (void)sage_jobs_parallel_for(g->cfg.jobs, g->cells, 256, gas_project_rows, g);
        for (uint32_t it = 0; it < iterations; ++it) {
            (void)sage_jobs_parallel_for(g->cfg.jobs, g->cells, 256, gas_pressure_rows, g);
            {
                float *t = g->pressure;
                g->pressure = g->pressure2;
                g->pressure2 = t;
            }
        }
        (void)sage_jobs_parallel_for(g->cfg.jobs, g->cells, 256, gas_subtract_rows, g);
    } else {
        gas_project_rows(0, g->cells, 0, g);
        for (uint32_t it = 0; it < iterations; ++it) {
            gas_pressure_rows(0, g->cells, 0, g);
            {
                float *t = g->pressure;
                g->pressure = g->pressure2;
                g->pressure2 = t;
            }
        }
        gas_subtract_rows(0, g->cells, 0, g);
    }
    gas_enforce_solid(g, cs, n);
    gas_dissipate(g);
    gas_rebuild_activity(g);
    ++g->stats.steps;
}

static SageResult gas_advance(void *raw, float dt, const SageWeatherState *weather,
                              const SageFluidCollider *cs, uint32_t n) {
    Gas *g = (Gas *)raw;
    g->stats.last_substeps = 0;
    g->accumulator += dt;
    while (g->accumulator + 1e-9 >= g->cfg.fixed_dt &&
           g->stats.last_substeps < g->cfg.max_substeps) {
        gas_step(g, weather, cs, n);
        g->accumulator = fmax(0, g->accumulator - g->cfg.fixed_dt);
        ++g->stats.last_substeps;
    }
    if (g->accumulator >= g->cfg.fixed_dt) {
        double remainder = fmod(g->accumulator, g->cfg.fixed_dt);
        g->stats.dropped_seconds += g->accumulator - remainder;
        g->accumulator = remainder;
    }
    return SAGE_OK;
}

static const SageFluidParticle *gas_particles(const void *raw, uint32_t *n) {
    const Gas *g = (const Gas *)raw;
    *n = g->emitter_count;
    return g->emitters;
}

static void gas_stats(const void *raw, SageFluidStats *out) {
    const Gas *g = (const Gas *)raw;
    *out = g->stats;
    out->particle_count = g->emitter_count;
}

static SageResult gas_info_op(const void *raw, SageFluidGasInfo *info) {
    const Gas *g = (const Gas *)raw;
    for (int k = 0; k < 3; ++k) {
        info->dimensions[k] = g->dims[k];
        info->origin[k] = g->origin[k];
        info->voxel_size_m[k] = g->voxel[k];
    }
    info->active_blocks = g->stats.active_blocks;
    info->steps = g->stats.steps;
    info->ambient_temperature_k = g->ambient_k;
    return SAGE_OK;
}

static SageResult gas_sample_op(const void *raw, const float pos[3], SageFluidGasSample *out) {
    const Gas *g = (const Gas *)raw;
    int inside = 1;
    for (int k = 0; k < 3; ++k)
        if (pos[k] < g->cfg.bounds_min[k] || pos[k] > g->cfg.bounds_max[k]) inside = 0;
    if (!inside) {
        out->temperature_k = g->ambient_k;
        return SAGE_OK;
    }
    sample3(g, g->vel, pos, out->velocity);
    out->density = sample1(g, g->den, pos);
    out->temperature_k = sample1(g, g->temp, pos);
    return SAGE_OK;
}

static SageResult gas_copy_op(const void *raw, float *out, size_t cell_count) {
    const Gas *g = (const Gas *)raw;
    if (cell_count < g->cells)
        return SAGE_ERR_LIMIT;
    for (uint32_t i = 0; i < g->cells; ++i) {
        out[2 * i] = g->den[i];
        out[2 * i + 1] = g->temp[i];
    }
    return SAGE_OK;
}

const SageFluidOps *sage_fluid_gas_ops(void) {
    static const SageFluidOps ops = {SAGE_FLUID_ABI_VERSION,
                                     sizeof(SageFluidOps),
                                     SAGE_FLUID_CPU_GAS,
                                     gas_create,
                                     gas_destroy,
                                     gas_emit,
                                     gas_advance,
                                     gas_particles,
                                     gas_stats,
                                     NULL,
                                     NULL,
                                     gas_info_op,
                                     gas_sample_op,
                                     gas_copy_op};
    return &ops;
}
