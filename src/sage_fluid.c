/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_fluid.h"
#include "sage/sage_field.h"
#include <limits.h>
#include <math.h>
#include <string.h>
const SageFluidOps *sage_fluid_vk_ops(void);
const SageFluidOps *sage_fluid_gas_ops(void);
const SageFluidOps *sage_fluid_flip_ops(void);
#define PI 3.14159265358979323846f
#define NONE UINT32_MAX
static float clampf(float x, float a, float b) { return fmaxf(a, fminf(b, x)); }
static int finite3(const float *x) { return isfinite(x[0]) && isfinite(x[1]) && isfinite(x[2]); }
typedef struct Pbf {
    SageAllocator alloc;
    SageFluidConfig cfg;
    SageFluidStats stats;
    uint32_t count, buckets;
    double accumulator;
    SageFluidParticle *p;
    float *pred, *delta, *lambda, *vel;
    uint32_t *heads, *next;
    int32_t *cells;
    float h, mass, poly, spiky;
    float step_dt; /* Substeps may be shorter than fixed_dt (M26 adaptive mode). */
} Pbf;
static uint32_t hash_cell(int32_t x, int32_t y, int32_t z, uint32_t mask) {
    return (((uint32_t)x * 73856093u) ^ ((uint32_t)y * 19349663u) ^ ((uint32_t)z * 83492791u)) &
           mask;
}
/* A deterministic antisymmetric gradient resolves coincident emitter samples.
 * It changes only the singular gradient, never the density kernel or ordering. */
static float separate_pair(uint32_t i, uint32_t j, float d[3], float h, uint32_t dimensions) {
    uint32_t lo = i < j ? i : j, hi = i < j ? j : i;
    uint32_t bits = (lo + 1) * 73856093u ^ (hi + 1) * 19349663u;
    float length2 = 0;
    for (uint32_t k = 0; k < 3; ++k) {
        bits = bits * 1664525u + 1013904223u;
        d[k] = k < dimensions ? ((float)((bits >> 8) & 65535u) / 32767.5f - 1) : 0;
        length2 += d[k] * d[k];
    }
    float scale = (i < j ? 1.0f : -1.0f) * h * .001f / sqrtf(fmaxf(length2, 1e-12f));
    for (int k = 0; k < 3; ++k)
        d[k] *= scale;
    return h * h * 1e-6f;
}
static void build_hash(Pbf *s) {
    for (uint32_t i = 0; i < s->buckets; ++i)
        s->heads[i] = NONE;
    for (uint32_t i = 0; i < s->count; ++i) {
        int32_t *c = s->cells + 3 * i;
        for (int k = 0; k < 3; ++k)
            c[k] = (int32_t)floorf(s->pred[3 * i + k] / s->h);
        uint32_t b = hash_cell(c[0], c[1], c[2], s->buckets - 1);
        s->next[i] = s->heads[b];
        s->heads[b] = i;
    }
}
/* Only exact cells count: hash collisions never duplicate neighbors. Traversal
 * is stable for a fixed emission order, independent of worker scheduling. */
static void solve_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)worker;
    Pbf *s = (Pbf *)raw;
    float h = s->h, h2 = h * h, rho = s->cfg.material.density_kg_m3;
    for (uint32_t i = begin; i < end; ++i) {
        float density = 0, grad[3] = {0}, sum = 0;
        int32_t *c = s->cells + 3 * i;
        for (int z = s->cfg.dimensions == 2 ? 0 : -1; z <= (s->cfg.dimensions == 2 ? 0 : 1); ++z)
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x) {
                    int32_t cx = c[0] + x, cy = c[1] + y, cz = c[2] + z;
                    for (uint32_t j = s->heads[hash_cell(cx, cy, cz, s->buckets - 1)]; j != NONE;
                         j = s->next[j]) {
                        if (s->cells[3 * j] != cx || s->cells[3 * j + 1] != cy ||
                            s->cells[3 * j + 2] != cz)
                            continue;
                        float d[3], r2 = 0;
                        for (int k = 0; k < 3; ++k) {
                            d[k] = s->pred[3 * i + k] - s->pred[3 * j + k];
                            r2 += d[k] * d[k];
                        }
                        if (r2 >= h2)
                            continue;
                        float q = h2 - r2;
                        density += s->mass * s->poly * q * q * q;
                        if (j == i)
                            continue;
                        if (r2 < 1e-12f)
                            r2 = separate_pair(i, j, d, h, s->cfg.dimensions);
                        float r = sqrtf(r2), g = s->mass / rho * s->spiky * (h - r) * (h - r) / r;
                        for (int k = 0; k < 3; ++k) {
                            float v = g * d[k];
                            grad[k] += v;
                            sum += v * v;
                        }
                    }
                }
        for (int k = 0; k < 3; ++k)
            sum += grad[k] * grad[k];
        s->p[i].density = density;
        s->lambda[i] = -fmaxf(0, density / rho - 1) / (sum + 0.01f / (h * h));
    }
}
static void delta_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)worker;
    Pbf *s = (Pbf *)raw;
    float h = s->h, rho = s->cfg.material.density_kg_m3;
    for (uint32_t i = begin; i < end; ++i) {
        float dp[3] = {0};
        int32_t *c = s->cells + 3 * i;
        for (int z = s->cfg.dimensions == 2 ? 0 : -1; z <= (s->cfg.dimensions == 2 ? 0 : 1); ++z)
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x) {
                    int32_t cx = c[0] + x, cy = c[1] + y, cz = c[2] + z;
                    for (uint32_t j = s->heads[hash_cell(cx, cy, cz, s->buckets - 1)]; j != NONE;
                         j = s->next[j]) {
                        if (j == i || s->cells[3 * j] != cx || s->cells[3 * j + 1] != cy ||
                            s->cells[3 * j + 2] != cz)
                            continue;
                        float d[3], r2 = 0;
                        for (int k = 0; k < 3; ++k) {
                            d[k] = s->pred[3 * i + k] - s->pred[3 * j + k];
                            r2 += d[k] * d[k];
                        }
                        if (r2 >= h * h)
                            continue;
                        if (r2 < 1e-12f)
                            r2 = separate_pair(i, j, d, h, s->cfg.dimensions);
                        float r = sqrtf(r2), q = (h * h - r2) / (h * h * .91f);
                        q = q * q * q;
                        float corr = -.001f * h * h * q * q * q * q;
                        float g = (s->lambda[i] + s->lambda[j] + corr) * s->mass / rho * s->spiky *
                                  (h - r) * (h - r) / r;
                        for (int k = 0; k < 3; ++k)
                            dp[k] += g * d[k];
                    }
                }
        for (int k = 0; k < 3; ++k)
            s->delta[3 * i + k] = dp[k];
    }
}
static void velocity_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)worker;
    Pbf *s = (Pbf *)raw;
    float h = s->h, dt = s->step_dt, rho = s->cfg.material.density_kg_m3;
    float nu = clampf(s->cfg.properties.dynamic_viscosity_pas / rho * dt /
                          (s->cfg.spacing_m * s->cfg.spacing_m),
                      0, .5f);
    float tension = s->cfg.properties.surface_tension_npm / rho;
    for (uint32_t i = begin; i < end; ++i) {
        float dv[3] = {0};
        int32_t *c = s->cells + 3 * i;
        for (int z = s->cfg.dimensions == 2 ? 0 : -1; z <= (s->cfg.dimensions == 2 ? 0 : 1); ++z)
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x) {
                    int32_t cx = c[0] + x, cy = c[1] + y, cz = c[2] + z;
                    for (uint32_t j = s->heads[hash_cell(cx, cy, cz, s->buckets - 1)]; j != NONE;
                         j = s->next[j]) {
                        if (j == i || s->cells[3 * j] != cx || s->cells[3 * j + 1] != cy ||
                            s->cells[3 * j + 2] != cz)
                            continue;
                        float d[3], r2 = 0;
                        for (int k = 0; k < 3; ++k) {
                            d[k] = s->pred[3 * j + k] - s->pred[3 * i + k];
                            r2 += d[k] * d[k];
                        }
                        if (r2 >= h * h || r2 < 1e-12f)
                            continue;
                        float r = sqrtf(r2), q = h * h - r2;
                        float w = 2 * s->mass * s->poly * q * q * q /
                                  fmaxf(s->p[i].density + s->p[j].density, rho);
                        for (int k = 0; k < 3; ++k)
                            dv[k] += w * (nu * (s->vel[3 * j + k] - s->vel[3 * i + k]) +
                                          dt * tension * d[k] / (r * h * h));
                    }
                }
        for (int k = 0; k < 3; ++k)
            s->p[i].velocity[k] = s->vel[3 * i + k] + dv[k];
    }
}
static void parallel(Pbf *s, SageParallelForFn fn) {
    if (!s->cfg.jobs || sage_jobs_parallel_for(s->cfg.jobs, s->count, 128, fn, s) != SAGE_OK)
        fn(0, s->count, 0, s);
}
static void collide(Pbf *s, uint32_t i, const SageFluidCollider *cs, uint32_t n, int reaction,
                    float dt) {
    float *p = s->pred + 3 * i;
    float radius = s->cfg.spacing_m * .45f;
    for (uint32_t c = 0; c < n; ++c) {
        float normal[3] = {0}, vel[3] = {0};
        float d = cs[c].distance(cs[c].context, p, normal, vel);
        float l = sqrtf(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
        if (!isfinite(d) || !finite3(normal) || !finite3(vel) || !isfinite(l) || l < 1e-6f ||
            d >= radius)
            continue;
        float impulse[3];
        for (int k = 0; k < 3; ++k) {
            float correction = fminf(radius - d, 200000.0f) * normal[k] / l;
            p[k] += correction;
            impulse[k] = -s->mass * correction / dt;
            s->stats.momentum_exchange_ns[k] += impulse[k];
        }
        if (reaction && cs[c].reaction)
            cs[c].reaction(cs[c].context, p, impulse);
    }
    for (int k = 0; k < (int)s->cfg.dimensions; ++k)
        p[k] = clampf(p[k], s->cfg.bounds_min[k] + radius, s->cfg.bounds_max[k] - radius);
    if (s->cfg.dimensions == 2)
        p[2] = 0;
}
static void step(Pbf *s, float dt, const SageWeatherState *weather, const SageFluidCollider *cs,
                 uint32_t n) {
    float wind[3] = {0}, rain = 0;
    int clamped = 0;
    s->step_dt = dt;
    if (weather) {
        wind[0] = weather->wind_dir[0] * (weather->wind_speed_mps + weather->wind_gust_mps);
        wind[2] = weather->wind_dir[1] * (weather->wind_speed_mps + weather->wind_gust_mps);
        rain = weather->rain_intensity;
    }
    /* Sphere drag (Cd=.47, air density=1.225); heavy rain is 50 mm/hour.
     * Atmospheric forcing exchanges momentum with weather, not liquid mass. */
    float area = PI * s->cfg.spacing_m * s->cfg.spacing_m * .25f;
    float air_drag = .5f * 1.225f * .47f * area / s->mass;
    float rain_drag = .013889f * rain * area / s->mass;
    for (uint32_t i = 0; i < s->count; ++i) {
        float rel[3], speed2 = 0;
        for (int k = 0; k < 3; ++k) {
            rel[k] = wind[k] - s->p[i].velocity[k];
            speed2 += rel[k] * rel[k];
        }
        float drag = weather ? fminf(air_drag * sqrtf(speed2) * dt, 1) : 0;
        float v[3], v2 = 0;
        for (int k = 0; k < 3; ++k) {
            v[k] = s->p[i].velocity[k] + s->cfg.gravity[k] * dt + drag * rel[k];
            if (k == 1)
                v[k] += fminf(rain_drag * dt, 1) * (-9 - v[k]);
            if (s->cfg.dimensions == 2 && k == 2)
                v[k] = 0;
            v2 += v[k] * v[k];
        }
        float max_speed = s->h / dt * .4f,
              scale = v2 > max_speed * max_speed ? max_speed / sqrtf(v2) : 1;
        if (scale < 1) {
            ++s->stats.cfl_limited_particles;
            clamped = 1;
        }
        for (int k = 0; k < 3; ++k)
            s->pred[3 * i + k] = s->p[i].position[k] + v[k] * scale * dt;
        collide(s, i, cs, n, 1, dt);
    }
    for (uint32_t it = 0; it < s->cfg.iterations; ++it) {
        build_hash(s);
        parallel(s, solve_rows);
        parallel(s, delta_rows);
        /* One common Jacobi relaxation factor preserves pairwise momentum.
         * Per-particle clamps break the antisymmetry of pressure corrections. */
        float max_delta2 = 0;
        for (uint32_t i = 0; i < s->count; ++i) {
            float d2 = 0;
            for (int k = 0; k < 3; ++k)
                d2 += s->delta[3 * i + k] * s->delta[3 * i + k];
            max_delta2 = fmaxf(max_delta2, d2);
        }
        float relax = max_delta2 > s->h * s->h * .04f ? s->h * .2f / sqrtf(max_delta2) : 1;
        for (uint32_t i = 0; i < s->count; ++i) {
            for (int k = 0; k < 3; ++k)
                s->pred[3 * i + k] += relax * s->delta[3 * i + k];
            collide(s, i, cs, n, 1, dt);
        }
    }
    build_hash(s);
    parallel(s, solve_rows);
    s->stats.max_density_error = 0;
    for (uint32_t i = 0; i < s->count; ++i) {
        for (int k = 0; k < 3; ++k)
            s->vel[3 * i + k] = (s->pred[3 * i + k] - s->p[i].position[k]) / dt;
        s->stats.max_density_error =
            fmaxf(s->stats.max_density_error, s->p[i].density / s->cfg.material.density_kg_m3 - 1);
    }
    if (clamped) s->stats.clamped_interval_seconds += (double)dt;
    {   /* M26: |density/rest - 1| distribution over the solved step. */
        enum { BINS = 256 };
        uint32_t hist[BINS];
        uint32_t i, p50 = 0, p95 = 0, want50, want95;
        float rho = s->cfg.material.density_kg_m3;
        float emax = 0.0f;
        memset(hist, 0, sizeof(hist));
        for (i = 0; i < s->count; ++i) {
            float err = fabsf(s->p[i].density / rho - 1.0f);
            uint32_t b = err >= 1.0f ? BINS - 1u : (uint32_t)(err * (float)(BINS - 1));
            hist[b]++;
            if (err > emax) emax = err;
        }
        s->stats.density_error_max = emax;
        want50 = (uint32_t)(((uint64_t)s->count * 50u) / 100u);
        want95 = (uint32_t)(((uint64_t)s->count * 95u) / 100u);
        if (s->count == 0u) {
            want50 = want95 = 0u;
        }
        {
            uint32_t acc = 0;
            for (i = 0; i < BINS; ++i) {
                acc += hist[i];
                if (!p50 && acc > want50) p50 = i;
                if (!p95 && acc > want95) p95 = i;
            }
        }
        s->stats.density_error_p50 = s->count ? (float)p50 / (float)(BINS - 1) : 0.0f;
        s->stats.density_error_p95 = s->count ? (float)p95 / (float)(BINS - 1) : 0.0f;
    }
    parallel(s, velocity_rows);
    for (uint32_t i = 0; i < s->count; ++i) {
        float *p = s->pred + 3 * i;
        float *v = s->p[i].velocity;
        float radius = s->cfg.spacing_m * .45f;
        for (uint32_t c = 0; c < n; ++c) {
            float normal[3] = {0}, cv[3] = {0};
            float d = cs[c].distance(cs[c].context, p, normal, cv);
            float len =
                sqrtf(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
            if (!isfinite(d) || !finite3(normal) || !finite3(cv) || !isfinite(len) || len < 1e-6f ||
                d > radius + 1e-4f)
                continue;
            float vn = 0;
            for (int k = 0; k < 3; ++k) {
                normal[k] /= len;
                vn += (v[k] - cv[k]) * normal[k];
            }
            float impulse[3];
            for (int k = 0; k < 3; ++k) {
                float dv = -fminf(vn, 0) * normal[k] -
                           s->cfg.contact_friction * (v[k] - cv[k] - vn * normal[k]);
                v[k] += dv;
                impulse[k] = -s->mass * dv;
                s->stats.momentum_exchange_ns[k] += impulse[k];
            }
            if (cs[c].reaction)
                cs[c].reaction(cs[c].context, p, impulse);
        }
        for (int k = 0; k < (int)s->cfg.dimensions; ++k) {
            if (p[k] <= s->cfg.bounds_min[k] + radius + 1e-5f)
                v[k] = fmaxf(v[k], 0);
            if (p[k] >= s->cfg.bounds_max[k] - radius - 1e-5f)
                v[k] = fminf(v[k], 0);
        }
        if (s->cfg.dimensions == 2)
            v[2] = 0;
        memcpy(s->p[i].position, p, 12);
    }
    ++s->stats.steps;
}
static void pbf_destroy(void *raw) {
    Pbf *s = (Pbf *)raw;
    if (!s)
        return;
    SageAllocator a = s->alloc;
    sage_free(&a, s->p);
    sage_free(&a, s->pred);
    sage_free(&a, s->delta);
    sage_free(&a, s->lambda);
    sage_free(&a, s->vel);
    sage_free(&a, s->heads);
    sage_free(&a, s->next);
    sage_free(&a, s->cells);
    sage_free(&a, s);
}
static void *pbf_create(const SageFluidConfig *c, const SageAllocator *a) {
    uint32_t buckets = 1;
    while (buckets < c->capacity * 2u)
        buckets *= 2;
    uint64_t bytes = sizeof(Pbf) +
                     (uint64_t)c->capacity * (sizeof(SageFluidParticle) + 10 * 4 + 4 + 3 * 4) +
                     (uint64_t)buckets * 4;
    if (bytes > c->memory_budget_bytes)
        return NULL;
    Pbf *s = (Pbf *)sage_calloc(a, 1, sizeof(*s));
    if (!s)
        return NULL;
    s->alloc = *a;
    s->cfg = *c;
    s->buckets = buckets;
    s->h = c->spacing_m * 2;
    s->mass = c->material.density_kg_m3 * powf(c->spacing_m, (float)c->dimensions);
    s->poly = c->dimensions == 3 ? 315 / (64 * PI * powf(s->h, 9)) : 4 / (PI * powf(s->h, 8));
    s->spiky = c->dimensions == 3 ? -45 / (PI * powf(s->h, 6)) : -30 / (PI * powf(s->h, 5));
    s->p = (SageFluidParticle *)sage_calloc(a, c->capacity, sizeof(*s->p));
    s->pred = (float *)sage_calloc(a, c->capacity * 3u, 4);
    s->delta = (float *)sage_calloc(a, c->capacity * 3u, 4);
    s->vel = (float *)sage_calloc(a, c->capacity * 3u, 4);
    s->lambda = (float *)sage_calloc(a, c->capacity, 4);
    s->next = (uint32_t *)sage_calloc(a, c->capacity, 4);
    s->cells = (int32_t *)sage_calloc(a, c->capacity * 3u, 4);
    s->heads = (uint32_t *)sage_calloc(a, buckets, 4);
    if (!s->p || !s->pred || !s->delta || !s->vel || !s->lambda || !s->next || !s->cells ||
        !s->heads) {
        pbf_destroy(s);
        return NULL;
    }
    s->stats.allocated_bytes = bytes;
    s->stats.backend = SAGE_FLUID_CPU_PBF;
    s->stats.diagnostics = SAGE_FLUID_DIAGNOSTIC_DENSITY | SAGE_FLUID_DIAGNOSTIC_CFL;
    return s;
}
static SageResult pbf_emit(void *raw, const SageFluidParticle *p, uint32_t n) {
    Pbf *s = (Pbf *)raw;
    if (n > s->cfg.capacity - s->count)
        return SAGE_ERR_LIMIT;
    for (uint32_t i = 0; i < n; ++i) {
        if (!finite3(p[i].position) || !finite3(p[i].velocity) ||
            (!isfinite(p[i].temperature_k) || p[i].temperature_k < 0 || p[i].temperature_k > 1e6f))
            return SAGE_ERR_ARGUMENT;
        for (int k = 0; k < 3; ++k)
            if (fabsf(p[i].position[k]) > 100000 || fabsf(p[i].velocity[k]) > 10000)
                return SAGE_ERR_ARGUMENT;
    }
    if (n)
        memcpy(s->p + s->count, p, n * sizeof(*p));
    for (uint32_t i = 0; i < n; ++i)
        s->p[s->count + i].density = s->cfg.material.density_kg_m3;
    s->count += n;
    return SAGE_OK;
}
static SageResult pbf_advance(void *raw, float dt, const SageWeatherState *weather,
                              const SageFluidCollider *cs, uint32_t n) {
    Pbf *s = (Pbf *)raw;
    s->stats.last_substeps = 0;
    s->accumulator += dt;
    while (s->accumulator + 1e-9 >= s->cfg.fixed_dt &&
           s->stats.last_substeps < s->cfg.max_substeps) {
        uint32_t sub = 1u;
        if (s->cfg.adaptive_substeps && s->count) {
            /* M26: bound per-substep travel to 0.8 * spacing so fast motion is
             * resolved instead of silently clamped; bounded by max_substeps. */
            float vmax2 = 0.0f;
            for (uint32_t i = 0; i < s->count; ++i) {
                const float *v = s->p[i].velocity;
                float v2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
                if (v2 > vmax2) vmax2 = v2;
            }
            if (vmax2 > 0.0f) {
                float dt_max = 0.8f * s->cfg.spacing_m / sqrtf(vmax2);
                if (dt_max < s->cfg.fixed_dt) {
                    sub = (uint32_t)ceilf(s->cfg.fixed_dt / dt_max);
                }
            }
            if (sub > s->cfg.max_substeps) {
                sub = s->cfg.max_substeps;
                ++s->stats.substep_limit_hits;
            }
        }
        for (uint32_t m = 0; m < sub; ++m) step(s, s->cfg.fixed_dt / (float)sub, weather, cs, n);
        s->stats.substeps_total += sub;
        s->accumulator = fmax(0, s->accumulator - s->cfg.fixed_dt);
        ++s->stats.last_substeps;
    }
    if (s->accumulator >= s->cfg.fixed_dt) {
        double remainder = fmod(s->accumulator, s->cfg.fixed_dt);
        s->stats.dropped_seconds += s->accumulator - remainder;
        s->accumulator = remainder;
    }
    return SAGE_OK;
}
static const SageFluidParticle *pbf_particles(const void *raw, uint32_t *n) {
    const Pbf *s = (const Pbf *)raw;
    *n = s->count;
    return s->p;
}
static void pbf_stats(const void *raw, SageFluidStats *out) {
    const Pbf *s = (const Pbf *)raw;
    *out = s->stats;
    out->particle_count = s->count;
    out->displaced_volume_m3 =
        (float)s->count * (s->cfg.dimensions == 3 ? s->cfg.spacing_m * s->cfg.spacing_m *
                                                       s->cfg.spacing_m
                                                 : s->cfg.spacing_m * s->cfg.spacing_m);
}
static const SageFluidOps builtin = {
    SAGE_FLUID_ABI_VERSION, sizeof(SageFluidOps), SAGE_FLUID_CPU_PBF, pbf_create, pbf_destroy, pbf_emit,
    pbf_advance, pbf_particles,        pbf_stats,          NULL,       NULL,       NULL,
    NULL,        NULL};
static SageFluidOps plugins[8];
static uint32_t plugin_count;
struct SageFluidWorld {
    SageAllocator alloc;
    SageFluidOps ops;
    SageFluidConfig config;
    void *impl;
};
SageFluidConfig sage_fluid_config_default(void) {
    SageFluidConfig c;
    memset(&c, 0, sizeof(c));
    c.backend = SAGE_FLUID_CPU_PBF;
    c.gpu_sdf_voxel_capacity = 512000;
    c.capacity = 4096;
    c.dimensions = 3;
    c.iterations = 4;
    c.max_substeps = 8;
    c.memory_budget_bytes = SAGE_FLUID_MEMORY_LIMIT;
    c.spacing_m = .08f;
    c.fixed_dt = 1.0f / 120;
    c.gravity[1] = -9.81f;
    for (int k = 0; k < 3; ++k) {
        c.bounds_min[k] = -2;
        c.bounds_max[k] = 2;
    }
    c.contact_friction = .02f;
    c.material = sage_material_desc_default();
    c.material.density_kg_m3 = 1000;
    c.material.transmission = 1;
    c.material.ior = 1.333f;
    c.properties.dynamic_viscosity_pas = .001f;
    c.properties.surface_tension_npm = .072f;
    c.gas_ambient_temperature_k = 293.15f;
    c.gas_buoyancy = 1.0f;
    c.gas_vorticity = .6f;
    c.gas_dissipation_per_second = .35f;
    c.gas_emission_density = 8.0f;
    c.gas_emitter_radius_m = .25f;
    c.adaptive_substeps = 1;
    c.flip_blend = .95f;
    c.flip_cfl = 1.0f;
    c.flip_pressure_solver = SAGE_PRESSURE_SOLVER_AUTO;
    c.flip_pressure_iterations = 200;
    c.flip_pressure_tolerance = 1e-5f;
    c.flip_volume_correction = .5f;
    c.flip_reseed = 1;
    return c;
}
static const SageFluidOps *find_ops(SageFluidBackend b) {
    if (b == SAGE_FLUID_CPU_PBF)
        return &builtin;
    if (b == SAGE_FLUID_VK_PBF)
        return sage_fluid_vk_ops();
    if (b == SAGE_FLUID_CPU_GAS)
        return sage_fluid_gas_ops();
    if (b == SAGE_FLUID_CPU_FLIP)
        return sage_fluid_flip_ops();
    for (uint32_t i = 0; i < plugin_count; ++i)
        if (plugins[i].backend == b)
            return plugins + i;
    return NULL;
}
SageResult sage_fluid_register_backend(const SageFluidOps *o) {
    if (!o || o->abi_version != SAGE_FLUID_ABI_VERSION || o->struct_size != sizeof(*o) ||
        o->backend <= SAGE_FLUID_CPU_PBF || !o->create || !o->destroy || !o->emit || !o->advance ||
        !o->particles || !o->stats)
        return SAGE_ERR_ARGUMENT;
    if ((o->gas_info || o->gas_sample || o->gas_copy) &&
        (!o->gas_info || !o->gas_sample || !o->gas_copy))
        return SAGE_ERR_ARGUMENT;
    if (find_ops(o->backend))
        return SAGE_ERR_BUSY;
    if (plugin_count == 8)
        return SAGE_ERR_LIMIT;
    plugins[plugin_count++] = *o;
    return SAGE_OK;
}
int32_t sage_fluid_backend_available(SageFluidBackend b) { return find_ops(b) != NULL; }
int32_t sage_fluid_backend_has_gas(SageFluidBackend b) {
    const SageFluidOps *o = find_ops(b);
    return o && o->gas_info && o->gas_sample && o->gas_copy;
}
SageFluidWorld *sage_fluid_create(const SageFluidConfig *config, const SageAllocator *allocator) {
    SageFluidConfig c = config ? *config : sage_fluid_config_default();
    const SageFluidOps *o = find_ops(c.backend);
    uint32_t max_capacity =
        c.backend == SAGE_FLUID_CPU_FLIP ? SAGE_FLUID_FLIP_MAX_CAPACITY : SAGE_FLUID_MAX_CAPACITY;
    if (!o || !c.capacity || c.capacity > max_capacity || (c.dimensions != 2 && c.dimensions != 3) ||
        !c.iterations || c.iterations > 16 || !c.max_substeps || c.max_substeps > 64 ||
        !isfinite(c.spacing_m) || c.spacing_m < .001f || c.spacing_m > 10 ||
        !isfinite(c.fixed_dt) || c.fixed_dt < .0001f || c.fixed_dt > .05f || !finite3(c.gravity) ||
        !finite3(c.bounds_min) || !finite3(c.bounds_max) || !isfinite(c.material.density_kg_m3) ||
        c.material.density_kg_m3 < 1 || c.material.density_kg_m3 > 1e6f ||
        !isfinite(c.contact_friction) || c.contact_friction < 0 || c.contact_friction > 1 ||
        !isfinite(c.properties.dynamic_viscosity_pas) || c.properties.dynamic_viscosity_pas < 0 ||
        c.properties.dynamic_viscosity_pas > 1e6f || !isfinite(c.properties.surface_tension_npm) ||
        c.properties.surface_tension_npm < 0 || c.properties.surface_tension_npm > 1e6f)
        return NULL;
    for (int k = 0; k < 3; ++k)
        if (fabsf(c.gravity[k]) > 10000 || fabsf(c.bounds_min[k]) > 100000 ||
            fabsf(c.bounds_max[k]) > 100000 || c.bounds_max[k] - c.bounds_min[k] < 2 * c.spacing_m)
            return NULL;
    c.adaptive_substeps = c.adaptive_substeps ? 1 : 0;
    if (c.memory_budget_bytes <= sizeof(SageFluidWorld))
        return NULL;
    c.memory_budget_bytes -= sizeof(SageFluidWorld);
    SageAllocator a = allocator ? *allocator : sage_allocator_default();
    SageFluidWorld *w = (SageFluidWorld *)sage_calloc(&a, 1, sizeof(*w));
    if (!w)
        return NULL;
    w->alloc = a;
    w->ops = *o;
    w->config = c;
    w->impl = o->create(&c, &a);
    if (!w->impl) {
        sage_free(&a, w);
        return NULL;
    }
    return w;
}
void sage_fluid_destroy(SageFluidWorld *w) {
    if (w) {
        w->ops.destroy(w->impl);
        sage_free(&w->alloc, w);
    }
}
SageResult sage_fluid_emit(SageFluidWorld *w, const SageFluidParticle *p, uint32_t n) {
    if (!w || (!p && n))
        return SAGE_ERR_ARGUMENT;
    return w->ops.emit(w->impl, p, n);
}
SageResult sage_fluid_advance(SageFluidWorld *w, float dt, const SageWeatherState *weather,
                              const SageFluidCollider *c, uint32_t n) {
    if (!w || !isfinite(dt) || dt < 0 || dt > 10 || n > 64 || (!c && n))
        return SAGE_ERR_ARGUMENT;
    if (weather && (!isfinite(weather->wind_dir[0]) || !isfinite(weather->wind_dir[1]) ||
                    !isfinite(weather->wind_speed_mps) || !isfinite(weather->wind_gust_mps) ||
                    !isfinite(weather->rain_intensity) || fabsf(weather->wind_dir[0]) > 1 ||
                    fabsf(weather->wind_dir[1]) > 1 || fabsf(weather->wind_speed_mps) > 200 ||
                    fabsf(weather->wind_gust_mps) > 200 || weather->rain_intensity < 0 ||
                    weather->rain_intensity > 1))
        return SAGE_ERR_ARGUMENT;
    for (uint32_t i = 0; i < n; ++i)
        if (!c[i].distance)
            return SAGE_ERR_ARGUMENT;
    return w->ops.advance(w->impl, dt, weather, c, n);
}
const SageFluidParticle *sage_fluid_particles(const SageFluidWorld *w, uint32_t *n) {
    if (!w || !n)
        return NULL;
    return w->ops.particles(w->impl, n);
}
SageResult sage_fluid_world_config(const SageFluidWorld *w, SageFluidConfig *out) {
    if (!w || !out)
        return SAGE_ERR_ARGUMENT;
    *out = w->config;
    return SAGE_OK;
}
void sage_fluid_stats(const SageFluidWorld *w, SageFluidStats *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
        if (w) {
            w->ops.stats(w->impl, out);
            out->allocated_bytes += sizeof(*w);
        }
    }
}
SageGpuBuffer sage_fluid_gpu_particles(const SageFluidWorld *w) {
    return w && w->ops.gpu_particles ? w->ops.gpu_particles(w->impl) : 0;
}
SageResult sage_fluid_readback(const SageFluidWorld *w, SageFluidParticle *out, uint32_t capacity) {
    if (!w || (!out && capacity))
        return SAGE_ERR_ARGUMENT;
    uint32_t count = 0;
    const SageFluidParticle *source = w->ops.particles(w->impl, &count);
    if (capacity < count)
        return SAGE_ERR_LIMIT;
    if (!count)
        return SAGE_OK;
    if (w->ops.readback)
        return w->ops.readback(w->impl, out, capacity);
    if (!source)
        return SAGE_ERR_NOT_FOUND;
    memcpy(out, source, (size_t)count * sizeof(*out));
    return SAGE_OK;
}
SageResult sage_fluid_gas_info(const SageFluidWorld *w, SageFluidGasInfo *info) {
    if (!info)
        return SAGE_ERR_ARGUMENT;
    memset(info, 0, sizeof(*info));
    if (!w || !w->ops.gas_info)
        return SAGE_ERR_NOT_FOUND;
    return w->ops.gas_info(w->impl, info);
}
SageResult sage_fluid_gas_sample(const SageFluidWorld *w, const float pos[3],
                                 SageFluidGasSample *out) {
    if (!pos || !out || !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]))
        return SAGE_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (!w || !w->ops.gas_sample)
        return SAGE_ERR_NOT_FOUND;
    return w->ops.gas_sample(w->impl, pos, out);
}
SageResult sage_fluid_gas_copy(const SageFluidWorld *w, float *density_temperature,
                               size_t cell_count) {
    if (!w || !density_temperature)
        return SAGE_ERR_ARGUMENT;
    if (!w->ops.gas_copy)
        return SAGE_ERR_NOT_FOUND;
    return w->ops.gas_copy(w->impl, density_temperature, cell_count);
}
/* Quaternion rotation without normalizing caller data in the hot path. */
static void rotate(const float q[4], const float p[3], float out[3], float sign) {
    float t[3] = {2 * sign * (q[1] * p[2] - q[2] * p[1]), 2 * sign * (q[2] * p[0] - q[0] * p[2]),
                  2 * sign * (q[0] * p[1] - q[1] * p[0])};
    out[0] = p[0] + q[3] * t[0] + sign * (q[1] * t[2] - q[2] * t[1]);
    out[1] = p[1] + q[3] * t[1] + sign * (q[2] * t[0] - q[0] * t[2]);
    out[2] = p[2] + q[3] * t[2] + sign * (q[0] * t[1] - q[1] * t[0]);
}
float sage_fluid_mesh_distance(void *raw, const float p[3], float n[3], float v[3]) {
    SageFluidSdfCollider *c = (SageFluidSdfCollider *)raw;
    if (!c || !c->sdf || !p || !n || !v || !isfinite(c->scale) || c->scale <= 0 ||
        !finite3(c->translation) || !finite3(c->velocity) || !finite3(c->angular_velocity))
        return INFINITY;
    float q[4], len = 0;
    for (int k = 0; k < 4; ++k) {
        if (!isfinite(c->rotation[k]))
            return INFINITY;
        len += c->rotation[k] * c->rotation[k];
    }
    if (!isfinite(len))
        return INFINITY;
    for (int k = 0; k < 4; ++k)
        q[k] = len > 1e-12f ? c->rotation[k] / sqrtf(len) : (k == 3 ? 1 : 0);
    float offset[3], scaled[3], local[3], grad[3];
    for (int k = 0; k < 3; ++k) {
        offset[k] = p[k] - c->translation[k];
        scaled[k] = offset[k] / c->scale;
    }
    rotate(q, scaled, local, -1);
    float d = sage_phys_mesh_sdf_sample(c->sdf, local, grad) * c->scale;
    rotate(q, grad, n, 1);
    for (int k = 0; k < 3; ++k)
        v[k] = c->velocity[k] + c->angular_velocity[(k + 1) % 3] * offset[(k + 2) % 3] -
               c->angular_velocity[(k + 2) % 3] * offset[(k + 1) % 3];
    return d;
}

/* M30 optional CPU-gas controls and curl-shaped particle emitters. */
SageResult sage_fluid_cpu_gas_set_quality(void *,const SageFieldQuality *);
SageResult sage_fluid_cpu_gas_get_quality(const void *,SageFieldQuality *);
SageResult sage_fluid_gas_set_field_quality(SageFluidWorld *world,const SageFieldQuality *q) {
    if(!world || sage_field_quality_validate(q)!=SAGE_OK)return SAGE_ERR_ARGUMENT;
    if(world->ops.backend!=SAGE_FLUID_CPU_GAS)return SAGE_ERR_UNSUPPORTED;
    return sage_fluid_cpu_gas_set_quality(world->impl,q);
}
SageResult sage_fluid_gas_get_field_quality(const SageFluidWorld *world,SageFieldQuality *out) {
    if(!world || !out)return SAGE_ERR_ARGUMENT;
    if(world->ops.backend!=SAGE_FLUID_CPU_GAS)return SAGE_ERR_UNSUPPORTED;
    return sage_fluid_cpu_gas_get_quality(world->impl,out);
}
SageResult sage_fluid_emit_curl(SageFluidWorld *world,const SageFluidParticle *particles,uint32_t count,
                                const SageFieldQuality *q,float seconds) {
    SageFluidParticle *batch; uint32_t i; SageResult result=SAGE_OK;
    if(!world || (!particles && count) || sage_field_quality_validate(q)!=SAGE_OK || !isfinite(seconds))return SAGE_ERR_ARGUMENT;
    if(count>4096 || (uint64_t)count*sizeof(SageFluidParticle)>q->memory_budget_bytes)return SAGE_ERR_LIMIT;
    if(!count)return SAGE_OK;
    batch=(SageFluidParticle*)sage_alloc(&world->alloc,(size_t)count*sizeof(*batch));
    if(!batch)return SAGE_ERR_NOMEM;
    memcpy(batch,particles,(size_t)count*sizeof(*batch));
    for(i=0;i<count;++i) {
        float velocity[3]; result=sage_field_curl_noise(q,particles[i].position,seconds,velocity);
        if(result!=SAGE_OK)break;
        for(int k=0;k<3;++k)batch[i].velocity[k]+=velocity[k];
    }
    if(result==SAGE_OK)result=sage_fluid_emit(world,batch,count);
    sage_free(&world->alloc,batch); return result;
}
