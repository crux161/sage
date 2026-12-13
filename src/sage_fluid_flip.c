/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M28 hybrid PIC/FLIP liquid backend (SAGE_FLUID_CPU_FLIP).
 *
 * The algorithm, its order and its contracts are documented with the M28
 * block of SageFluidConfig in sage_fluid.h. Implementation notes:
 *   - Staggered MAC layout as in sage_flow.h: x faces (nx+1)*ny*nz with face i
 *     between cells i-1 and i, likewise y and z. 2D worlds use nz = 1 with the
 *     grid centered on z = 0 (z faces are walls).
 *   - One tent stencil (trilinear weights, clamped at the domain so weights
 *     always sum to one) serves particle-to-grid, grid-to-particle, advection
 *     sampling and the volume estimate.
 *   - Classification, particle-to-grid, projection, collider push-out and
 *     reseeding are single-threaded. Grid-to-particle and RK2 advection run on
 *     sage_jobs when configured; each particle writes only itself, so the
 *     result does not depend on scheduling.
 *   - The pressure solver's workspace is allocated through a wrapper that
 *     enforces what is left of memory_budget_bytes after the particle and grid
 *     storage; an over-budget solve fails the advance with SAGE_ERR_NOMEM
 *     before any particle is changed by that substep.
 *   - Weather (wind/rain drag) is not applied to this backend.
 */
#include "sage/sage_fluid.h"
#include <math.h>
#include <stdint.h>
#include <string.h>

#define FLIP_EXTRAP_LAYERS 4
#define FLIP_MAX_COLLIDERS 64
#define FLIP_HDR 16u

static int finite3(const float *x) { return isfinite(x[0]) && isfinite(x[1]) && isfinite(x[2]); }

/* Budget-enforcing allocator for the pressure workspace. Each block carries
 * its size in a 16-byte header so frees can be accounted. */
typedef struct FlipBudget {
    SageAllocator parent;
    uint64_t used, limit, peak;
} FlipBudget;

static void *fb_alloc(size_t n, void *user) {
    FlipBudget *b = (FlipBudget *)user;
    unsigned char *m;
    if (n > SIZE_MAX - FLIP_HDR || b->used + n + FLIP_HDR > b->limit) return NULL;
    m = (unsigned char *)sage_alloc(&b->parent, n + FLIP_HDR);
    if (!m) return NULL;
    memcpy(m, &n, sizeof(n));
    b->used += n + FLIP_HDR;
    if (b->used > b->peak) b->peak = b->used;
    return m + FLIP_HDR;
}
static void fb_free(void *ptr, void *user) {
    FlipBudget *b = (FlipBudget *)user;
    unsigned char *m;
    size_t n;
    if (!ptr) return;
    m = (unsigned char *)ptr - FLIP_HDR;
    memcpy(&n, m, sizeof(n));
    b->used -= n + FLIP_HDR;
    sage_free(&b->parent, m);
}
static void *fb_realloc(void *ptr, size_t n, void *user) {
    void *q;
    size_t old;
    if (!ptr) return fb_alloc(n, user);
    if (!n) {
        fb_free(ptr, user);
        return NULL;
    }
    memcpy(&old, (unsigned char *)ptr - FLIP_HDR, sizeof(old));
    q = fb_alloc(n, user);
    if (!q) return NULL;
    memcpy(q, ptr, old < n ? old : n);
    fb_free(ptr, user);
    return q;
}

typedef struct Flip {
    SageAllocator alloc;
    FlipBudget budget;
    SageAllocator ps_alloc;
    SageFluidConfig cfg;
    SageFluidStats stats;
    uint32_t count, dims;
    double accumulator;
    SageFluidParticle *p;
    float pmass, pvol, cell_vol;
    int32_t n[3], fd[3][3];
    float off[3][3];
    size_t cells, faces[3], max_faces;
    float dx, origin[3], lo[3], hi[3];
    float *u[3], *uold[3], *wsum[3];
    uint8_t *valid[3];
    uint8_t *type, *cut;
    float *pressure, *rhs, *fill;
    /* Cut-cell solid boundary. Colliders are sampled at cell corners (nodes):
     * the nearest surface's distance, collider (+1, 0 = none) and velocity.
     * fw[a] is each face's open (fluid-side) area fraction; cut marks cells
     * with a corner inside a collider. */
    int32_t nn[3];
    size_t nodes;
    float *nphi, *nvel, *fw[3];
    uint8_t *nown;
    int has_cut;
    uint32_t *ccount, *cwork;
    SagePressureSolver *ps;
    uint64_t own_bytes;
    float step_dt;
    double react[FLIP_MAX_COLLIDERS][3], react_pos[FLIP_MAX_COLLIDERS][3],
        react_w[FLIP_MAX_COLLIDERS];
} Flip;

static size_t fidx(const Flip *s, int a, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)s->fd[a][0] * ((size_t)j + (size_t)s->fd[a][1] * (size_t)k);
}
static size_t cidx(const Flip *s, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)s->n[0] * ((size_t)j + (size_t)s->n[1] * (size_t)k);
}

/* Tent stencil: base node and fraction per axis, clamped so the weights of the
 * (up to) eight nodes always sum to one. Axes with a single node get fraction
 * 0 and no second node. */
typedef struct Stencil {
    int32_t b[3];
    float f[3];
} Stencil;

static void stencil(const Flip *s, const int32_t dims[3], const float off[3], const float p[3],
                    Stencil *st) {
    int b;
    for (b = 0; b < 3; ++b) {
        float g = (p[b] - s->origin[b]) / s->dx - off[b], fl;
        if (dims[b] <= 1 || !(g > 0.0f)) {
            st->b[b] = 0;
            st->f[b] = 0.0f;
            continue;
        }
        fl = floorf(g);
        if (fl >= (float)(dims[b] - 1)) {
            st->b[b] = dims[b] - 2;
            st->f[b] = 1.0f;
        } else {
            st->b[b] = (int32_t)fl;
            st->f[b] = g - fl;
        }
    }
}

/* Calls back for each stencil node with nonzero support. */
#define FLIP_FOR_NODES(dims_, st_, body)                                                     \
    do {                                                                                     \
        int c_;                                                                              \
        for (c_ = 0; c_ < 8; ++c_) {                                                         \
            int ox_ = c_ & 1, oy_ = (c_ >> 1) & 1, oz_ = c_ >> 2;                            \
            float w_;                                                                        \
            if ((ox_ && (dims_)[0] <= 1) || (oy_ && (dims_)[1] <= 1) ||                      \
                (oz_ && (dims_)[2] <= 1))                                                    \
                continue;                                                                    \
            w_ = (ox_ ? (st_).f[0] : 1.0f - (st_).f[0]) *                                    \
                 (oy_ ? (st_).f[1] : 1.0f - (st_).f[1]) *                                    \
                 (oz_ ? (st_).f[2] : 1.0f - (st_).f[2]);                                     \
            if (w_ == 0.0f) continue;                                                        \
            {                                                                                \
                int32_t ni_ = (st_).b[0] + ox_, nj_ = (st_).b[1] + oy_, nk_ = (st_).b[2] + oz_; \
                body                                                                         \
            }                                                                                \
        }                                                                                    \
    } while (0)

static float sample_face(const Flip *s, int a, const float *field, const float p[3]) {
    Stencil st;
    float acc = 0.0f;
    stencil(s, s->fd[a], s->off[a], p, &st);
    FLIP_FOR_NODES(s->fd[a], st, { acc += w_ * field[fidx(s, a, ni_, nj_, nk_)]; });
    return acc;
}

static void sample_velocity(const Flip *s, float *const field[3], const float p[3], float out[3]) {
    int a;
    for (a = 0; a < 3; ++a) out[a] = a < (int)s->dims ? sample_face(s, a, field[a], p) : 0.0f;
}

static void clamp_domain(const Flip *s, float p[3]) {
    int b;
    float eps = s->dx * 1e-3f;
    for (b = 0; b < (int)s->dims; ++b) {
        if (!(p[b] >= s->lo[b] + eps)) p[b] = s->lo[b] + eps;
        if (p[b] > s->hi[b] - eps) p[b] = s->hi[b] - eps;
    }
    if (s->dims == 2) p[2] = 0.0f;
}

static size_t particle_cell(const Flip *s, const float p[3]) {
    int32_t c[3];
    int b;
    for (b = 0; b < 3; ++b) {
        float g = (p[b] - s->origin[b]) / s->dx;
        int32_t v = g > 0.0f ? (int32_t)g : 0;
        c[b] = v >= s->n[b] ? s->n[b] - 1 : v;
    }
    return cidx(s, c[0], c[1], c[2]);
}

/* ------------------------------------------------------------------ */
/* Lifetime                                                            */
/* ------------------------------------------------------------------ */
static void flip_destroy(void *raw) {
    Flip *s = (Flip *)raw;
    SageAllocator a;
    int k;
    if (!s) return;
    a = s->alloc;
    sage_pressure_destroy(s->ps);
    sage_free(&a, s->p);
    for (k = 0; k < 3; ++k) {
        sage_free(&a, s->u[k]);
        sage_free(&a, s->uold[k]);
        sage_free(&a, s->wsum[k]);
        sage_free(&a, s->valid[k]);
    }
    sage_free(&a, s->type);
    sage_free(&a, s->cut);
    sage_free(&a, s->nphi);
    sage_free(&a, s->nvel);
    sage_free(&a, s->nown);
    for (k = 0; k < 3; ++k) sage_free(&a, s->fw[k]);
    sage_free(&a, s->pressure);
    sage_free(&a, s->rhs);
    sage_free(&a, s->fill);
    sage_free(&a, s->ccount);
    sage_free(&a, s->cwork);
    sage_free(&a, s);
}

static void flip_finalize(Flip *s);

static void *flip_create(const SageFluidConfig *c, const SageAllocator *a) {
    Flip *s;
    SagePressureConfig pc;
    float dx = 2.0f * c->spacing_m;
    int32_t n[3];
    uint64_t cells, faces = 0, nodes, bytes;
    int b, k;
    if (!isfinite(c->flip_blend) || c->flip_blend < 0.0f || c->flip_blend > 1.0f ||
        !isfinite(c->flip_cfl) || c->flip_cfl <= 0.0f || c->flip_cfl > 8.0f ||
        (uint32_t)c->flip_pressure_solver >= (uint32_t)SAGE_PRESSURE_SOLVER_COUNT ||
        c->flip_pressure_solver == SAGE_PRESSURE_SOLVER_FFT ||
        (c->flip_pressure_solver == SAGE_PRESSURE_SOLVER_VK_PCG_MG && !c->gpu) ||
        !c->flip_pressure_iterations || c->flip_pressure_iterations > 100000u ||
        !isfinite(c->flip_pressure_tolerance) || c->flip_pressure_tolerance <= 0.0f ||
        c->flip_pressure_tolerance >= 1.0f || !isfinite(c->flip_volume_correction) ||
        c->flip_volume_correction < 0.0f || c->flip_volume_correction > 1.0f)
        return NULL;
    for (b = 0; b < 3; ++b) {
        double extent = (double)c->bounds_max[b] - (double)c->bounds_min[b];
        double cnt = floor(extent / dx + 1e-4);
        if (b == 2 && c->dimensions == 2) cnt = 1;
        if (cnt < 1 || cnt > SAGE_PRESSURE_MAX_DIM) return NULL;
        n[b] = (int32_t)cnt;
    }
    cells = (uint64_t)n[0] * (uint64_t)n[1] * (uint64_t)n[2];
    if (cells > SAGE_PRESSURE_MAX_CELLS) return NULL;
    for (b = 0; b < 3; ++b)
        faces += (uint64_t)(n[0] + (b == 0)) * (uint64_t)(n[1] + (b == 1)) *
                 (uint64_t)(n[2] + (b == 2));
    nodes = (uint64_t)(n[0] + 1) * (uint64_t)(n[1] + 1) *
            (uint64_t)(c->dimensions == 2 ? 1 : n[2] + 1);
    /* Particles; per face u, uold, wsum + valid; per cell type, cut flag,
     * pressure, rhs, fill, 2 counters. The cut-cell arrays (per node distance,
     * velocity, collider; per face open fraction) are added by the first
     * advance that passes colliders (flip_cut_alloc). */
    bytes = sizeof(Flip) + (uint64_t)c->capacity * sizeof(SageFluidParticle) + faces * 13u +
            cells * (2u + 3u * 4u + 8u);
    if (bytes >= c->memory_budget_bytes) return NULL;
    s = (Flip *)sage_calloc(a, 1, sizeof(*s));
    if (!s) return NULL;
    s->alloc = *a;
    s->cfg = *c;
    s->dims = c->dimensions;
    s->dx = dx;
    s->cells = (size_t)cells;
    s->nodes = (size_t)nodes;
    s->own_bytes = bytes;
    for (b = 0; b < 3; ++b) {
        s->n[b] = n[b];
        s->origin[b] = c->bounds_min[b];
        s->lo[b] = c->bounds_min[b];
        s->hi[b] = c->bounds_min[b] + (float)n[b] * dx;
    }
    if (s->dims == 2) {
        s->origin[2] = -0.5f * dx;
        s->lo[2] = s->hi[2] = 0.0f;
    }
    for (k = 0; k < 3; ++k) {
        for (b = 0; b < 3; ++b) {
            s->fd[k][b] = n[b] + (k == b);
            s->off[k][b] = k == b ? 0.0f : 0.5f;
        }
        s->faces[k] = (size_t)s->fd[k][0] * (size_t)s->fd[k][1] * (size_t)s->fd[k][2];
        if (s->faces[k] > s->max_faces) s->max_faces = s->faces[k];
    }
    s->pvol = powf(c->spacing_m, (float)c->dimensions);
    s->pmass = c->material.density_kg_m3 * s->pvol;
    s->cell_vol = powf(dx, (float)c->dimensions);
    s->p = (SageFluidParticle *)sage_calloc(a, c->capacity, sizeof(*s->p));
    for (k = 0; k < 3; ++k) {
        s->u[k] = (float *)sage_calloc(a, s->faces[k], sizeof(float));
        s->uold[k] = (float *)sage_calloc(a, s->faces[k], sizeof(float));
        s->wsum[k] = (float *)sage_calloc(a, s->faces[k], sizeof(float));
        s->valid[k] = (uint8_t *)sage_calloc(a, s->faces[k], 1);
    }
    s->nn[0] = n[0] + 1;
    s->nn[1] = n[1] + 1;
    s->nn[2] = c->dimensions == 2 ? 1 : n[2] + 1;
    s->type = (uint8_t *)sage_calloc(a, s->cells, 1);
    s->cut = (uint8_t *)sage_calloc(a, s->cells, 1);
    s->pressure = (float *)sage_calloc(a, s->cells, sizeof(float));
    s->rhs = (float *)sage_calloc(a, s->cells, sizeof(float));
    s->fill = (float *)sage_calloc(a, s->cells, sizeof(float));
    s->ccount = (uint32_t *)sage_calloc(a, s->cells, sizeof(uint32_t));
    s->cwork = (uint32_t *)sage_calloc(a, s->cells, sizeof(uint32_t));
    s->budget.parent = *a;
    s->budget.limit = c->memory_budget_bytes - bytes;
    s->ps_alloc.alloc = fb_alloc;
    s->ps_alloc.realloc = fb_realloc;
    s->ps_alloc.free = fb_free;
    s->ps_alloc.user_data = &s->budget;
    pc = sage_pressure_config_default();
    pc.solver = c->flip_pressure_solver;
    pc.max_iterations = c->flip_pressure_iterations;
    pc.tolerance = c->flip_pressure_tolerance;
    pc.warm_start = 1;
    pc.failure_policy = SAGE_PRESSURE_FAILURE_KEEP_BEST;
    pc.gpu = c->gpu;
    s->ps = sage_pressure_create(&pc, &s->ps_alloc);
    if (!s->p || !s->type || !s->cut || !s->pressure || !s->rhs || !s->fill || !s->ccount ||
        !s->cwork || !s->ps) {
        flip_destroy(s);
        return NULL;
    }
    for (k = 0; k < 3; ++k)
        if (!s->u[k] || !s->uold[k] || !s->wsum[k] || !s->valid[k]) {
            flip_destroy(s);
            return NULL;
        }
    s->stats.backend = SAGE_FLUID_CPU_FLIP;
    s->stats.diagnostics = SAGE_FLUID_DIAGNOSTIC_DENSITY | SAGE_FLUID_DIAGNOSTIC_CFL;
    for (b = 0; b < 3; ++b) s->stats.grid_dims[b] = (uint32_t)n[b];
    s->stats.grid_cell_size_m = dx;
    s->stats.allocated_bytes = s->own_bytes;
    return s;
}

/* Cut-cell storage on first use, charged to the memory budget (shrinking what
 * the pressure workspace may use); SAGE_ERR_NOMEM leaves the world unchanged. */
static SageResult flip_cut_alloc(Flip *s) {
    uint64_t extra = (uint64_t)s->nodes * 17u +
                     (uint64_t)(s->faces[0] + s->faces[1] + s->faces[2]) * sizeof(float);
    SageAllocator *a = &s->alloc;
    int k;
    if (s->nphi) return SAGE_OK;
    if (s->budget.limit < s->budget.used + extra) return SAGE_ERR_NOMEM;
    s->nphi = (float *)sage_calloc(a, s->nodes, sizeof(float));
    s->nvel = (float *)sage_calloc(a, s->nodes * 3u, sizeof(float));
    s->nown = (uint8_t *)sage_calloc(a, s->nodes, 1);
    for (k = 0; k < 3; ++k) s->fw[k] = (float *)sage_calloc(a, s->faces[k], sizeof(float));
    if (!s->nphi || !s->nvel || !s->nown || !s->fw[0] || !s->fw[1] || !s->fw[2]) {
        sage_free(a, s->nphi);
        sage_free(a, s->nvel);
        sage_free(a, s->nown);
        s->nphi = s->nvel = NULL;
        s->nown = NULL;
        for (k = 0; k < 3; ++k) {
            sage_free(a, s->fw[k]);
            s->fw[k] = NULL;
        }
        return SAGE_ERR_NOMEM;
    }
    for (k = 0; k < 3; ++k)
        for (size_t f = 0; f < s->faces[k]; ++f) s->fw[k][f] = 1.0f;
    s->budget.limit -= extra;
    s->own_bytes += extra;
    s->stats.allocated_bytes = s->own_bytes;
    return SAGE_OK;
}

static SageResult flip_emit(void *raw, const SageFluidParticle *p, uint32_t n) {
    Flip *s = (Flip *)raw;
    uint32_t i;
    int k;
    if (n > s->cfg.capacity - s->count) return SAGE_ERR_LIMIT;
    for (i = 0; i < n; ++i) {
        if (!finite3(p[i].position) || !finite3(p[i].velocity) || !isfinite(p[i].temperature_k) ||
            p[i].temperature_k < 0 || p[i].temperature_k > 1e6f)
            return SAGE_ERR_ARGUMENT;
        for (k = 0; k < 3; ++k)
            if (fabsf(p[i].position[k]) > 100000 || fabsf(p[i].velocity[k]) > 10000)
                return SAGE_ERR_ARGUMENT;
    }
    if (n) memcpy(s->p + s->count, p, (size_t)n * sizeof(*p));
    for (i = 0; i < n; ++i) {
        SageFluidParticle *q = s->p + s->count + i;
        q->density = s->cfg.material.density_kg_m3;
        if (s->dims == 2) q->velocity[2] = 0.0f;
        clamp_domain(s, q->position);
    }
    s->count += n;
    flip_finalize(s);
    return SAGE_OK;
}

/* ------------------------------------------------------------------ */
/* Substep stages                                                      */
/* ------------------------------------------------------------------ */
static size_t nidx(const Flip *s, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)s->nn[0] * ((size_t)j + (size_t)s->nn[1] * (size_t)k);
}

/* Fraction of a segment / triangle / quad inside a collider (phi <= 0: a
 * surface exactly on a node counts as solid) for a linear phi between its
 * corners (Batty, Bertails & Bridson 2007). The quad (corners in cyclic order)
 * is four triangles around its mean. */
static float frac_seg(float a, float b) {
    if (a <= 0.0f && b <= 0.0f) return 1.0f;
    if (a > 0.0f && b > 0.0f) return 0.0f;
    return a <= 0.0f ? a / (a - b) : b / (b - a);
}
static float frac_tri(float a, float b, float c) {
    int na = a <= 0.0f, nb = b <= 0.0f, nc = c <= 0.0f, cnt = na + nb + nc;
    float t;
    if (cnt == 0) return 0.0f;
    if (cnt == 3) return 1.0f;
    /* Rotate so `a` is the odd one out (the lone inside or outside corner). */
    if ((cnt == 1 && nb) || (cnt == 2 && !nb)) {
        t = a;
        a = b;
        b = c;
        c = t;
    } else if ((cnt == 1 && nc) || (cnt == 2 && !nc)) {
        t = a;
        a = c;
        c = b;
        b = t;
    }
    t = (a / (a - b)) * (a / (a - c));
    return cnt == 1 ? t : 1.0f - t;
}
static float frac_quad(float p0, float p1, float p2, float p3) {
    float m = 0.25f * (p0 + p1 + p2 + p3);
    return 0.25f * (frac_tri(p0, p1, m) + frac_tri(p1, p2, m) + frac_tri(p2, p3, m) +
                    frac_tri(p3, p0, m));
}

/* Corner nodes of face (a; i,j,k) in cyclic order; returns their count. */
static int face_nodes(const Flip *s, int a, int32_t i, int32_t j, int32_t k, size_t out[4]) {
    if (s->dims == 2) {
        out[0] = nidx(s, i, j, 0);
        out[1] = a == 0 ? nidx(s, i, j + 1, 0) : nidx(s, i + 1, j, 0);
        return 2;
    }
    if (a == 0) {
        out[0] = nidx(s, i, j, k);
        out[1] = nidx(s, i, j + 1, k);
        out[2] = nidx(s, i, j + 1, k + 1);
        out[3] = nidx(s, i, j, k + 1);
    } else if (a == 1) {
        out[0] = nidx(s, i, j, k);
        out[1] = nidx(s, i + 1, j, k);
        out[2] = nidx(s, i + 1, j, k + 1);
        out[3] = nidx(s, i, j, k + 1);
    } else {
        out[0] = nidx(s, i, j, k);
        out[1] = nidx(s, i + 1, j, k);
        out[2] = nidx(s, i + 1, j + 1, k);
        out[3] = nidx(s, i, j + 1, k);
    }
    return 4;
}

/* Collider velocity (component a) over a face, the mean of its corners, and
 * the collider owning its deepest corner (+1, 0 = none). */
static float face_solid(const Flip *s, int a, int32_t i, int32_t j, int32_t k, uint8_t *owner) {
    size_t nd[4];
    int m = face_nodes(s, a, i, j, k, nd), q, best = 0;
    float v = 0.0f;
    for (q = 0; q < m; ++q) {
        v += s->nvel[3 * nd[q] + a];
        if (s->nphi[nd[q]] < s->nphi[nd[best]]) best = q;
    }
    if (owner) *owner = s->nown[nd[best]];
    return v / (float)m;
}

/* Corner distances of cell (i,j,k); returns their count (4 in 2D, 8 in 3D). */
static int cell_corner_phi(const Flip *s, int32_t i, int32_t j, int32_t k, float out[8]) {
    int m = 0, di, dj, dk;
    for (dk = 0; dk <= (s->dims == 3); ++dk)
        for (dj = 0; dj <= 1; ++dj)
            for (di = 0; di <= 1; ++di) out[m++] = s->nphi[nidx(s, i + di, j + dj, k + dk)];
    return m;
}

static int face_cells(const Flip *s, int a, int32_t i, int32_t j, int32_t k, size_t *lo,
                      size_t *hi);

/* Classification with a cut-cell solid boundary. Colliders are sampled at
 * cell corners; each face gets its open area fraction (faces under 1% open
 * close). A cell is SOLID when every corner is inside a collider; a particle
 * marks any other cell FLUID, so liquid in the open part of a cut cell takes
 * part in the solve through partial faces. A cut cell without particles is
 * SOLID when its center is inside a collider (as AIR it would be a free
 * surface inside the wall, as FLUID a liquid pocket with no particles that
 * adds a cell of hydrostatic pressure), else AIR. A FLUID cell with no open
 * face to a non-SOLID neighbor becomes SOLID (it would make the solve
 * singular; its particles are pushed out). */
static void flip_classify(Flip *s, const SageFluidCollider *cs, uint32_t nc) {
    int32_t i, j, k;
    uint32_t q, c;
    int a;
    memset(s->type, SAGE_PRESSURE_CELL_AIR, s->cells);
    memset(s->cut, 0, s->cells);
    if (!nc) {
        if (s->has_cut)
            for (a = 0; a < 3; ++a)
                for (size_t f = 0; f < s->faces[a]; ++f) s->fw[a][f] = 1.0f;
        s->has_cut = 0;
    } else {
        s->has_cut = 1;
        for (k = 0; k < s->nn[2]; ++k)
            for (j = 0; j < s->nn[1]; ++j)
                for (i = 0; i < s->nn[0]; ++i) {
                    size_t id = nidx(s, i, j, k);
                    float pn[3], best = 1e30f, bv[3] = {0, 0, 0};
                    uint8_t own = 0;
                    pn[0] = s->origin[0] + (float)i * s->dx;
                    pn[1] = s->origin[1] + (float)j * s->dx;
                    pn[2] = s->dims == 2 ? 0.0f : s->origin[2] + (float)k * s->dx;
                    for (c = 0; c < nc; ++c) {
                        float nrm[3] = {0, 0, 0}, vel[3] = {0, 0, 0};
                        float d = cs[c].distance(cs[c].context, pn, nrm, vel);
                        if (isfinite(d) && finite3(vel) && d < best) {
                            best = d;
                            own = (uint8_t)(c + 1u);
                            bv[0] = vel[0];
                            bv[1] = vel[1];
                            bv[2] = s->dims == 2 ? 0.0f : vel[2];
                        }
                    }
                    s->nphi[id] = best;
                    s->nown[id] = own;
                    memcpy(s->nvel + 3 * id, bv, sizeof(bv));
                }
        for (a = 0; a < (int)s->dims; ++a)
            for (k = 0; k < s->fd[a][2]; ++k)
                for (j = 0; j < s->fd[a][1]; ++j)
                    for (i = 0; i < s->fd[a][0]; ++i) {
                        size_t nd[4];
                        float w;
                        if (face_nodes(s, a, i, j, k, nd) == 2)
                            w = 1.0f - frac_seg(s->nphi[nd[0]], s->nphi[nd[1]]);
                        else
                            w = 1.0f - frac_quad(s->nphi[nd[0]], s->nphi[nd[1]], s->nphi[nd[2]],
                                                 s->nphi[nd[3]]);
                        s->fw[a][fidx(s, a, i, j, k)] = w < 0.01f ? 0.0f : (w > 1.0f ? 1.0f : w);
                    }
        for (k = 0; k < s->n[2]; ++k)
            for (j = 0; j < s->n[1]; ++j)
                for (i = 0; i < s->n[0]; ++i) {
                    float ph[8];
                    int m = cell_corner_phi(s, i, j, k, ph), inside = 0, b;
                    for (b = 0; b < m; ++b) inside += ph[b] <= 0.0f;
                    if (inside == m) s->type[cidx(s, i, j, k)] = SAGE_PRESSURE_CELL_SOLID;
                    else if (inside) s->cut[cidx(s, i, j, k)] = 1;
                }
    }
    for (q = 0; q < s->count; ++q) {
        size_t id = particle_cell(s, s->p[q].position);
        if (s->type[id] == SAGE_PRESSURE_CELL_AIR) s->type[id] = SAGE_PRESSURE_CELL_FLUID;
    }
    if (nc) {
        /* Empty cut cells centered inside a collider, then the singular guard. */
        for (k = 0; k < s->n[2]; ++k)
            for (j = 0; j < s->n[1]; ++j)
                for (i = 0; i < s->n[0]; ++i) {
                    size_t id = cidx(s, i, j, k);
                    float ph[8], mean = 0.0f;
                    int m, b;
                    if (!s->cut[id] || s->type[id] != SAGE_PRESSURE_CELL_AIR) continue;
                    m = cell_corner_phi(s, i, j, k, ph);
                    for (b = 0; b < m; ++b) mean += ph[b];
                    if (mean <= 0.0f) s->type[id] = SAGE_PRESSURE_CELL_SOLID;
                }
        for (k = 0; k < s->n[2]; ++k)
            for (j = 0; j < s->n[1]; ++j)
                for (i = 0; i < s->n[0]; ++i) {
                    size_t id = cidx(s, i, j, k);
                    float open = 0.0f;
                    int side;
                    if (s->type[id] != SAGE_PRESSURE_CELL_FLUID || !s->cut[id]) continue;
                    for (a = 0; a < (int)s->dims; ++a)
                        for (side = 0; side <= 1; ++side) {
                            int32_t c3[3] = {i, j, k}, f3[3] = {i, j, k};
                            c3[a] += side ? 1 : -1;
                            f3[a] += side;
                            if (c3[a] < 0 || c3[a] >= s->n[a]) continue;
                            if (s->type[cidx(s, c3[0], c3[1], c3[2])] == SAGE_PRESSURE_CELL_SOLID)
                                continue;
                            open += s->fw[a][fidx(s, a, f3[0], f3[1], f3[2])];
                        }
                    if (!(open > 0.0f)) s->type[id] = SAGE_PRESSURE_CELL_SOLID;
                }
    }
    if (nc)
        /* A SOLID cell closes all its faces: the solve treats them as walls, so
         * the divergence and the reactions must too. */
        for (a = 0; a < (int)s->dims; ++a)
            for (k = 0; k < s->fd[a][2]; ++k)
                for (j = 0; j < s->fd[a][1]; ++j)
                    for (i = 0; i < s->fd[a][0]; ++i) {
                        size_t l, h;
                        if (face_cells(s, a, i, j, k, &l, &h) &&
                            (s->type[l] == SAGE_PRESSURE_CELL_SOLID ||
                             s->type[h] == SAGE_PRESSURE_CELL_SOLID))
                            s->fw[a][fidx(s, a, i, j, k)] = 0.0f;
                    }
    s->stats.fluid_cells = 0;
    for (size_t id = 0; id < s->cells; ++id)
        s->stats.fluid_cells += s->type[id] == SAGE_PRESSURE_CELL_FLUID;
}

/* Cell-centered volume fill (particle volume / cell volume) with tent weights. */
static void flip_fill(Flip *s) {
    static const float coff[3] = {0.5f, 0.5f, 0.5f};
    float scale = s->pvol / s->cell_vol;
    uint32_t q;
    memset(s->fill, 0, s->cells * sizeof(float));
    for (q = 0; q < s->count; ++q) {
        Stencil st;
        stencil(s, s->n, coff, s->p[q].position, &st);
        FLIP_FOR_NODES(s->n, st, { s->fill[cidx(s, ni_, nj_, nk_)] += w_ * scale; });
    }
}

static void flip_p2g(Flip *s) {
    double pm[3] = {0, 0, 0}, gm[3] = {0, 0, 0}, pabs = 0, err;
    uint32_t q;
    int a;
    size_t f;
    for (a = 0; a < 3; ++a) {
        memset(s->u[a], 0, s->faces[a] * sizeof(float));
        memset(s->wsum[a], 0, s->faces[a] * sizeof(float));
    }
    for (q = 0; q < s->count; ++q) {
        const float *x = s->p[q].position, *v = s->p[q].velocity;
        for (a = 0; a < (int)s->dims; ++a) {
            Stencil st;
            float *u = s->u[a], *w = s->wsum[a];
            float va = v[a];
            stencil(s, s->fd[a], s->off[a], x, &st);
            FLIP_FOR_NODES(s->fd[a], st, {
                size_t id = fidx(s, a, ni_, nj_, nk_);
                u[id] += w_ * va;
                w[id] += w_;
            });
            pm[a] += (double)va;
            pabs += fabs((double)va);
        }
    }
    for (a = 0; a < 3; ++a) {
        float *u = s->u[a], *w = s->wsum[a];
        uint8_t *ok = s->valid[a];
        for (f = 0; f < s->faces[a]; ++f) {
            if (w[f] > 0.0f) {
                u[f] /= w[f];
                ok[f] = 1;
                gm[a] += (double)w[f] * (double)u[f];
            } else {
                u[f] = 0.0f;
                ok[f] = 0;
            }
        }
    }
    err = sqrt((gm[0] - pm[0]) * (gm[0] - pm[0]) + (gm[1] - pm[1]) * (gm[1] - pm[1]) +
               (gm[2] - pm[2]) * (gm[2] - pm[2]));
    s->stats.transfer_momentum_error = pabs > 0 ? (float)(err / pabs) : 0.0f;
}

/* Layered extrapolation: an invalid face takes the mean of face neighbors that
 * were valid before this layer. valid[] holds 0 or the layer it was set in. */
static void flip_extrapolate(Flip *s, int a) {
    float *u = s->u[a];
    uint8_t *ok = s->valid[a];
    const int32_t *d = s->fd[a];
    int layer;
    for (layer = 1; layer <= FLIP_EXTRAP_LAYERS; ++layer) {
        int32_t i, j, k;
        int any = 0;
        for (k = 0; k < d[2]; ++k)
            for (j = 0; j < d[1]; ++j)
                for (i = 0; i < d[0]; ++i) {
                    size_t id = fidx(s, a, i, j, k);
                    float sum = 0.0f;
                    int cnt = 0;
                    if (ok[id]) continue;
#define FLIP_NB(ci, cj, ck)                                                  \
    do {                                                                     \
        size_t nb_ = fidx(s, a, (ci), (cj), (ck));                           \
        if (ok[nb_] && ok[nb_] <= layer) {                                   \
            sum += u[nb_];                                                   \
            ++cnt;                                                           \
        }                                                                    \
    } while (0)
                    if (i > 0) FLIP_NB(i - 1, j, k);
                    if (i + 1 < d[0]) FLIP_NB(i + 1, j, k);
                    if (j > 0) FLIP_NB(i, j - 1, k);
                    if (j + 1 < d[1]) FLIP_NB(i, j + 1, k);
                    if (k > 0) FLIP_NB(i, j, k - 1);
                    if (k + 1 < d[2]) FLIP_NB(i, j, k + 1);
#undef FLIP_NB
                    if (cnt) {
                        u[id] = sum / (float)cnt;
                        ok[id] = (uint8_t)(layer + 1);
                        any = 1;
                    }
                }
        if (!any) break;
    }
}

/* Face (a; i,j,k) -> adjacent cells. Returns 0 for a domain-wall face. */
static int face_cells(const Flip *s, int a, int32_t i, int32_t j, int32_t k, size_t *lo,
                      size_t *hi) {
    int32_t c[3];
    c[0] = i;
    c[1] = j;
    c[2] = k;
    if (c[a] == 0 || c[a] == s->n[a]) return 0;
    *hi = cidx(s, c[0], c[1], c[2]);
    c[a] -= 1;
    *lo = cidx(s, c[0], c[1], c[2]);
    return 1;
}

/* Wall faces carry zero; faces closed by a collider carry its velocity. */
static void flip_enforce(Flip *s) {
    int a;
    for (a = 0; a < 3; ++a) {
        float *u = s->u[a];
        int32_t i, j, k;
        for (k = 0; k < s->fd[a][2]; ++k)
            for (j = 0; j < s->fd[a][1]; ++j)
                for (i = 0; i < s->fd[a][0]; ++i) {
                    size_t id = fidx(s, a, i, j, k), l, h;
                    if (!face_cells(s, a, i, j, k, &l, &h)) {
                        u[id] = 0.0f;
                        continue;
                    }
                    if (s->has_cut && a < (int)s->dims && s->fw[a][id] == 0.0f)
                        u[id] = face_solid(s, a, i, j, k, NULL);
                }
    }
}

/* Volume flux through a face per unit area: the open part carries the fluid
 * velocity, the closed part the collider's. */
static float face_flux(const Flip *s, int a, int32_t i, int32_t j, int32_t k) {
    size_t id = fidx(s, a, i, j, k);
    float w, u = s->u[a][id];
    if (!s->has_cut) return u;
    w = s->fw[a][id];
    if (w >= 1.0f || w <= 0.0f) return u;
    return w * u + (1.0f - w) * face_solid(s, a, i, j, k, NULL);
}

static float cell_divergence(const Flip *s, int32_t i, int32_t j, int32_t k) {
    float div = 0.0f;
    div += face_flux(s, 0, i + 1, j, k) - face_flux(s, 0, i, j, k);
    div += face_flux(s, 1, i, j + 1, k) - face_flux(s, 1, i, j, k);
    if (s->dims == 3) div += face_flux(s, 2, i, j, k + 1) - face_flux(s, 2, i, j, k);
    return div / s->dx;
}

/* Volume-correction divergence target: a fraction beta of the fill error per
 * substep. Over-full cells expand. Under-full cells contract only when they
 * are interior (every neighbor FLUID, SOLID or a wall) and not cut by a
 * collider: surface cells are legitimately partial and must not pull the free
 * surface in, and a cut cell's fill counts the solid part as empty. */
static float flip_target(const Flip *s, int32_t i, int32_t j, int32_t k, float dt) {
    float beta = s->cfg.flip_volume_correction, err;
    size_t id = cidx(s, i, j, k);
    int a, side;
    if (!(beta > 0.0f)) return 0.0f;
    err = s->fill[id] - 1.0f;
    if (err >= 0.0f) return beta * err / dt;
    if (s->cut[id]) return 0.0f;
    for (a = 0; a < (int)s->dims; ++a)
        for (side = -1; side <= 1; side += 2) {
            int32_t c3[3];
            c3[0] = i;
            c3[1] = j;
            c3[2] = k;
            c3[a] += side;
            if (c3[a] < 0 || c3[a] >= s->n[a]) continue;
            if (s->type[cidx(s, c3[0], c3[1], c3[2])] == SAGE_PRESSURE_CELL_AIR) return 0.0f;
        }
    return beta * err / dt;
}

static SageResult flip_project(Flip *s, float dt) {
    SagePressureProblem pb;
    SagePressureReport rep;
    SageResult rc;
    int32_t i, j, k;
    int a;
    for (k = 0; k < s->n[2]; ++k)
        for (j = 0; j < s->n[1]; ++j)
            for (i = 0; i < s->n[0]; ++i) {
                size_t id = cidx(s, i, j, k);
                if (s->type[id] != SAGE_PRESSURE_CELL_FLUID) {
                    s->rhs[id] = 0.0f;
                    continue;
                }
                s->rhs[id] = (cell_divergence(s, i, j, k) - flip_target(s, i, j, k, dt)) / dt;
            }
    memset(&pb, 0, sizeof(pb));
    for (a = 0; a < 3; ++a) {
        pb.dims[a] = (uint32_t)s->n[a];
        pb.boundary[a] = SAGE_PRESSURE_BOUNDARY_WALL;
    }
    pb.cell_size_m = s->dx;
    pb.cell_type = s->type;
    if (s->has_cut)
        for (a = 0; a < (int)s->dims; ++a) pb.face_coeff[a] = s->fw[a];
    memset(&rep, 0, sizeof(rep));
    rc = sage_pressure_solve(s->ps, &pb, s->rhs, s->pressure, &rep);
    s->stats.pressure_bytes = s->budget.used;
    if (rc != SAGE_OK) {
        s->stats.pressure_failed_solves++;
        return rc;
    }
    s->stats.pressure_residual = rep.residual;
    s->stats.pressure_iterations = rep.iterations;
    s->stats.pressure_solver = (uint32_t)rep.solver;
    s->stats.pressure_status = (uint32_t)rep.status;
    if (!rep.converged) s->stats.pressure_failed_solves++;
    /* Gradient on open faces with a FLUID side (AIR p = 0). Faces of SOLID
     * cells and faces a collider closes keep the collider velocity. */
    for (a = 0; a < (int)s->dims; ++a) {
        float *u = s->u[a];
        uint8_t *ok = s->valid[a];
        float scale = dt / s->dx;
        for (k = 0; k < s->fd[a][2]; ++k)
            for (j = 0; j < s->fd[a][1]; ++j)
                for (i = 0; i < s->fd[a][0]; ++i) {
                    size_t id = fidx(s, a, i, j, k), l, h;
                    int fl, fh;
                    if (!face_cells(s, a, i, j, k, &l, &h)) {
                        ok[id] = 0; /* flip_mark_walls decides wall-face validity */
                        continue;
                    }
                    fl = s->type[l] == SAGE_PRESSURE_CELL_FLUID;
                    fh = s->type[h] == SAGE_PRESSURE_CELL_FLUID;
                    ok[id] = (uint8_t)(fl || fh);
                    if (!(fl || fh) || s->type[l] == SAGE_PRESSURE_CELL_SOLID ||
                        s->type[h] == SAGE_PRESSURE_CELL_SOLID ||
                        (s->has_cut && s->fw[a][id] == 0.0f))
                        continue;
                    u[id] -= scale * ((fh ? s->pressure[h] : 0.0f) - (fl ? s->pressure[l] : 0.0f));
                }
    }
    return SAGE_OK;
}

/* Wall faces next to a FLUID cell keep their enforced zero as a valid value. */
static void flip_mark_walls(Flip *s) {
    int a;
    for (a = 0; a < (int)s->dims; ++a) {
        uint8_t *ok = s->valid[a];
        int32_t i, j, k;
        for (k = 0; k < s->fd[a][2]; ++k)
            for (j = 0; j < s->fd[a][1]; ++j)
                for (i = 0; i < s->fd[a][0]; ++i) {
                    int32_t c[3];
                    c[0] = i;
                    c[1] = j;
                    c[2] = k;
                    if (c[a] != 0 && c[a] != s->n[a]) continue;
                    if (c[a] == s->n[a]) c[a] -= 1;
                    ok[fidx(s, a, i, j, k)] =
                        (uint8_t)(s->type[cidx(s, c[0], c[1], c[2])] == SAGE_PRESSURE_CELL_FLUID);
                }
    }
}

static void flip_divergence_stats(Flip *s) {
    double sum = 0;
    uint32_t cnt = 0;
    int32_t i, j, k;
    for (k = 0; k < s->n[2]; ++k)
        for (j = 0; j < s->n[1]; ++j)
            for (i = 0; i < s->n[0]; ++i)
                if (s->type[cidx(s, i, j, k)] == SAGE_PRESSURE_CELL_FLUID) {
                    double d = (double)cell_divergence(s, i, j, k) -
                               (double)flip_target(s, i, j, k, s->step_dt);
                    sum += d * d;
                    ++cnt;
                }
    s->stats.divergence_l2 = cnt ? (float)sqrt(sum / cnt) : 0.0f;
}

/* Pressure impulse on each collider over the closed part of every face next
 * to the liquid: along +a it receives density * (p_low - p_high) * (1 - open
 * fraction) * face area * dt (kinematic pressure 0 outside FLUID cells), the
 * opposite of what the projection applies to the liquid there. The face goes
 * to the collider owning its deepest corner. */
static void flip_reactions(Flip *s, const SageFluidCollider *cs, uint32_t nc, float dt) {
    float area = s->dims == 3 ? s->dx * s->dx : s->dx;
    float rho = s->cfg.material.density_kg_m3;
    uint32_t c;
    int a;
    if (!nc) return;
    memset(s->react, 0, sizeof(s->react));
    memset(s->react_pos, 0, sizeof(s->react_pos));
    memset(s->react_w, 0, sizeof(s->react_w));
    for (a = 0; a < (int)s->dims; ++a) {
        int32_t i, j, k;
        for (k = 0; k < s->fd[a][2]; ++k)
            for (j = 0; j < s->fd[a][1]; ++j)
                for (i = 0; i < s->fd[a][0]; ++i) {
                    size_t id = fidx(s, a, i, j, k), l, h;
                    double pl, ph, imp, fpos[3], wgt;
                    uint8_t own;
                    int b;
                    if (s->fw[a][id] >= 1.0f || !face_cells(s, a, i, j, k, &l, &h)) continue;
                    pl = s->type[l] == SAGE_PRESSURE_CELL_FLUID ? (double)s->pressure[l] : 0.0;
                    ph = s->type[h] == SAGE_PRESSURE_CELL_FLUID ? (double)s->pressure[h] : 0.0;
                    if (pl == 0.0 && ph == 0.0) continue;
                    (void)face_solid(s, a, i, j, k, &own);
                    if (!own) continue;
                    imp = (double)rho * (pl - ph) * (1.0 - (double)s->fw[a][id]) * (double)area *
                          (double)dt;
                    s->react[own - 1u][a] += imp;
                    fpos[0] = s->origin[0] + (i + (a == 0 ? 0.0 : 0.5)) * s->dx;
                    fpos[1] = s->origin[1] + (j + (a == 1 ? 0.0 : 0.5)) * s->dx;
                    fpos[2] = s->dims == 2 ? 0.0
                                           : s->origin[2] + (k + (a == 2 ? 0.0 : 0.5)) * s->dx;
                    wgt = fabs(imp) + 1e-30;
                    for (b = 0; b < 3; ++b) s->react_pos[own - 1u][b] += wgt * fpos[b];
                    s->react_w[own - 1u] += wgt;
                }
    }
    for (c = 0; c < nc; ++c) {
        float imp[3], pos[3];
        int b;
        if (s->react_w[c] <= 0.0) continue;
        for (b = 0; b < 3; ++b) {
            imp[b] = (float)s->react[c][b];
            pos[b] = (float)(s->react_pos[c][b] / s->react_w[c]);
            s->stats.momentum_exchange_ns[b] += imp[b];
        }
        if (cs[c].reaction) cs[c].reaction(cs[c].context, pos, imp);
    }
}

typedef struct FlipJob {
    Flip *s;
    float dt;
} FlipJob;

static void g2p_rows(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    FlipJob *job = (FlipJob *)raw;
    Flip *s = job->s;
    float dt = job->dt, blend = s->cfg.flip_blend;
    uint32_t q;
    int a;
    (void)worker;
    for (q = begin; q < end; ++q) {
        SageFluidParticle *pt = s->p + q;
        float pic[3], old[3], mid[3], k2[3];
        sample_velocity(s, s->u, pt->position, pic);
        sample_velocity(s, s->uold, pt->position, old);
        for (a = 0; a < 3; ++a) {
            float flip = pt->velocity[a] + (pic[a] - old[a]);
            pt->velocity[a] = blend * flip + (1.0f - blend) * pic[a];
            mid[a] = pt->position[a] + 0.5f * dt * pic[a];
        }
        if (s->dims == 2) pt->velocity[2] = 0.0f;
        clamp_domain(s, mid);
        sample_velocity(s, s->u, mid, k2);
        for (a = 0; a < 3; ++a) pt->position[a] += dt * k2[a];
        clamp_domain(s, pt->position);
    }
}

static void flip_collide(Flip *s, const SageFluidCollider *cs, uint32_t nc) {
    float radius = 0.25f * s->cfg.spacing_m;
    uint32_t q, c;
    if (!nc) return;
    for (q = 0; q < s->count; ++q) {
        float *x = s->p[q].position;
        int pass, pushed = 1;
        /* Sampled distance fields have unreliable gradients near edges and
         * corners, so one step along the gradient may not clear the surface:
         * repeat (bounded) until no collider reports the particle inside. */
        for (pass = 0; pass < 4 && pushed; ++pass) {
            pushed = 0;
            for (c = 0; c < nc; ++c) {
                float nrm[3] = {0, 0, 0}, vel[3] = {0, 0, 0};
                float d = cs[c].distance(cs[c].context, x, nrm, vel);
                float l = sqrtf(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]);
                int b;
                if (!isfinite(d) || !finite3(nrm) || !isfinite(l) || l < 1e-6f || d >= radius)
                    continue;
                for (b = 0; b < 3; ++b) x[b] += fminf(radius - d, 4.0f * s->dx) * nrm[b] / l;
                clamp_domain(s, x);
                if (d < 0.0f) pushed = 1;
            }
        }
        clamp_domain(s, x);
    }
}

static uint32_t hash32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

/* Mass-neutral reseeding: relocates particles from cells holding more than
 * twice the nominal count into interior cells holding less than a quarter of
 * it (not cut by a collider; every neighbor is a wall, SOLID, or holds at
 * least half the nominal count), at deterministic jittered positions with the projected grid velocity. */
static void flip_reseed(Flip *s) {
    uint32_t nominal = s->dims == 3 ? 8u : 4u, hi_th = 2u * nominal, lo_th = nominal / 4u;
    uint32_t q, moves = 0, excess = 0, need = 0;
    size_t c, recv = 0;
    int32_t i, j, k;
    if (!s->cfg.flip_reseed || !s->count) return;
    memset(s->ccount, 0, s->cells * sizeof(uint32_t));
    for (q = 0; q < s->count; ++q) s->ccount[particle_cell(s, s->p[q].position)]++;
    for (k = 0; k < s->n[2]; ++k)
        for (j = 0; j < s->n[1]; ++j)
            for (i = 0; i < s->n[0]; ++i) {
                size_t id = cidx(s, i, j, k);
                uint32_t cnt = s->ccount[id];
                s->cwork[id] = 0;
                if (cnt > hi_th) {
                    s->cwork[id] = cnt - hi_th;
                    excess += cnt - hi_th;
                } else if (cnt < lo_th && s->type[id] != SAGE_PRESSURE_CELL_SOLID &&
                           !s->cut[id]) {
                    int a, side, interior = 1;
                    for (a = 0; a < (int)s->dims && interior; ++a)
                        for (side = -1; side <= 1; side += 2) {
                            int32_t c3[3];
                            size_t nb;
                            c3[0] = i;
                            c3[1] = j;
                            c3[2] = k;
                            c3[a] += side;
                            if (c3[a] < 0 || c3[a] >= s->n[a]) continue;
                            nb = cidx(s, c3[0], c3[1], c3[2]);
                            if (s->type[nb] != SAGE_PRESSURE_CELL_SOLID &&
                                s->ccount[nb] < nominal / 2u) {
                                interior = 0;
                                break;
                            }
                        }
                    if (interior) {
                        s->cwork[id] = nominal / 2u - cnt;
                        need += nominal / 2u - cnt;
                    }
                }
            }
    moves = excess < need ? excess : need;
    if (!moves) return;
    for (q = 0; q < s->count && moves; ++q) {
        size_t from = particle_cell(s, s->p[q].position);
        if (s->ccount[from] <= hi_th || !s->cwork[from]) continue;
        /* Receivers keep a positive need and never exceed hi_th; a donor with
         * work left still holds more than hi_th. */
        while (recv < s->cells && !(s->cwork[recv] && s->ccount[recv] <= hi_th)) ++recv;
        if (recv >= s->cells) break;
        {
            SageFluidParticle *pt = s->p + q;
            int32_t rc3[3];
            uint32_t h = hash32((uint32_t)s->stats.steps * 2654435761u ^ (q + 1u) * 40503u);
            int b;
            rc3[0] = (int32_t)(recv % (size_t)s->n[0]);
            rc3[1] = (int32_t)((recv / (size_t)s->n[0]) % (size_t)s->n[1]);
            rc3[2] = (int32_t)(recv / ((size_t)s->n[0] * (size_t)s->n[1]));
            for (b = 0; b < 3; ++b) {
                float jit;
                h = hash32(h + (uint32_t)b);
                jit = 0.15f + 0.7f * (float)(h >> 8) / 16777216.0f;
                pt->position[b] = s->origin[b] + ((float)rc3[b] + jit) * s->dx;
            }
            clamp_domain(s, pt->position);
            sample_velocity(s, s->u, pt->position, pt->velocity);
            s->cwork[from]--;
            s->ccount[from]--;
            s->cwork[recv]--;
            s->ccount[recv]++;
            --moves;
            s->stats.reseeded_particles++;
        }
    }
}

static SageResult flip_step(Flip *s, float dt, const SageFluidCollider *cs, uint32_t nc) {
    SageResult rc;
    FlipJob job;
    int a;
    size_t f;
    s->step_dt = dt;
    flip_classify(s, cs, nc);
    flip_fill(s);
    flip_p2g(s);
    for (a = 0; a < (int)s->dims; ++a) {
        flip_extrapolate(s, a);
        memcpy(s->uold[a], s->u[a], s->faces[a] * sizeof(float));
    }
    for (a = 0; a < (int)s->dims; ++a) {
        float g = s->cfg.gravity[a] * dt;
        float *u = s->u[a];
        if (g != 0.0f)
            for (f = 0; f < s->faces[a]; ++f) u[f] += g;
    }
    flip_enforce(s);
    rc = flip_project(s, dt);
    if (rc != SAGE_OK) return rc;
    flip_mark_walls(s);
    flip_divergence_stats(s);
    for (a = 0; a < (int)s->dims; ++a) flip_extrapolate(s, a);
    flip_reactions(s, cs, nc, dt);
    job.s = s;
    job.dt = dt;
    if (!s->cfg.jobs || !s->count ||
        sage_jobs_parallel_for(s->cfg.jobs, s->count, 256, g2p_rows, &job) != SAGE_OK)
        g2p_rows(0, s->count, 0, &job);
    flip_collide(s, cs, nc);
    flip_reseed(s);
    ++s->stats.steps;
    return SAGE_OK;
}

/* Volume of the reconstructed liquid: the region where the trilinear
 * interpolation of the cell-centered fill is at least 1/2, integrated with
 * 4 samples per axis in cells whose 3^d neighborhood straddles 1/2. */
static double flip_iso_volume(const Flip *s) {
    static const float coff[3] = {0.5f, 0.5f, 0.5f};
    const int S = 4;
    double vol = 0;
    int32_t i, j, k;
    int sz = s->dims == 3 ? S : 1;
    for (k = 0; k < s->n[2]; ++k)
        for (j = 0; j < s->n[1]; ++j)
            for (i = 0; i < s->n[0]; ++i) {
                float lo = INFINITY, hi = -INFINITY;
                int32_t a, b, c;
                for (c = k - 1; c <= k + 1; ++c)
                    for (b = j - 1; b <= j + 1; ++b)
                        for (a = i - 1; a <= i + 1; ++a) {
                            float f;
                            if (a < 0 || b < 0 || c < 0 || a >= s->n[0] || b >= s->n[1] ||
                                c >= s->n[2])
                                continue;
                            f = s->fill[cidx(s, a, b, c)];
                            if (f < lo) lo = f;
                            if (f > hi) hi = f;
                        }
                if (lo >= 0.5f) {
                    vol += 1.0;
                } else if (hi >= 0.5f) {
                    int inside = 0, sa, sb, sc;
                    for (sc = 0; sc < sz; ++sc)
                        for (sb = 0; sb < S; ++sb)
                            for (sa = 0; sa < S; ++sa) {
                                float x[3], acc = 0.0f;
                                Stencil st;
                                x[0] = s->origin[0] + ((float)i + (sa + 0.5f) / S) * s->dx;
                                x[1] = s->origin[1] + ((float)j + (sb + 0.5f) / S) * s->dx;
                                x[2] = s->dims == 2
                                           ? 0.0f
                                           : s->origin[2] + ((float)k + (sc + 0.5f) / S) * s->dx;
                                stencil(s, s->n, coff, x, &st);
                                FLIP_FOR_NODES(s->n, st,
                                               { acc += w_ * s->fill[cidx(s, ni_, nj_, nk_)]; });
                                inside += acc >= 0.5f;
                            }
                    vol += (double)inside / (double)(S * S * sz);
                }
            }
    return vol * s->cell_vol;
}

/* Volume, density and energy diagnostics from the current particles. */
static void flip_finalize(Flip *s) {
    enum { BINS = 256 };
    uint32_t hist[BINS], q, i, p50 = 0, p95 = 0, want50, want95, acc = 0;
    double vol = 0, rho0 = s->cfg.material.density_kg_m3;
    float emax = 0.0f, smax = 0.0f;
    size_t c;
    flip_fill(s);
    for (c = 0; c < s->cells; ++c) vol += s->fill[c] > 1.0f ? s->fill[c] - 1.0f : 0.0f;
    s->stats.compressed_volume_m3 = (float)(vol * s->cell_vol);
    s->stats.reconstructed_volume_m3 = (float)flip_iso_volume(s);
    memset(hist, 0, sizeof(hist));
    for (q = 0; q < s->count; ++q) {
        SageFluidParticle *pt = s->p + q;
        float fill = s->fill[particle_cell(s, pt->position)];
        float err = fabsf(fill - 1.0f);
        float sp = sqrtf(pt->velocity[0] * pt->velocity[0] + pt->velocity[1] * pt->velocity[1] +
                         pt->velocity[2] * pt->velocity[2]);
        uint32_t b = err >= 1.0f ? BINS - 1u : (uint32_t)(err * (float)(BINS - 1));
        pt->density = (float)(rho0 * fill);
        hist[b]++;
        if (err > emax) emax = err;
        if (sp > smax) smax = sp;
    }
    want50 = (uint32_t)(((uint64_t)s->count * 50u) / 100u);
    want95 = (uint32_t)(((uint64_t)s->count * 95u) / 100u);
    for (i = 0; i < BINS; ++i) {
        acc += hist[i];
        if (!p50 && acc > want50) p50 = i;
        if (!p95 && acc > want95) p95 = i;
    }
    s->stats.density_error_max = emax;
    s->stats.max_density_error = emax;
    s->stats.density_error_p50 = s->count ? (float)p50 / (float)(BINS - 1) : 0.0f;
    s->stats.density_error_p95 = s->count ? (float)p95 / (float)(BINS - 1) : 0.0f;
    s->stats.max_speed_mps = smax;
}

static SageResult flip_advance(void *raw, float dt, const SageWeatherState *weather,
                               const SageFluidCollider *cs, uint32_t n) {
    Flip *s = (Flip *)raw;
    SageResult rc = SAGE_OK;
    (void)weather;
    if (n > FLIP_MAX_COLLIDERS) return SAGE_ERR_LIMIT;
    if (n && cs && (rc = flip_cut_alloc(s)) != SAGE_OK) return rc;
    s->stats.last_substeps = 0;
    s->accumulator += dt;
    while (s->accumulator + 1e-9 >= s->cfg.fixed_dt &&
           s->stats.last_substeps < s->cfg.max_substeps) {
        uint32_t sub = 1u, m;
        if (s->cfg.adaptive_substeps && s->count) {
            float vmax2 = 0.0f;
            uint32_t q;
            for (q = 0; q < s->count; ++q) {
                const float *v = s->p[q].velocity;
                float v2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
                if (v2 > vmax2) vmax2 = v2;
            }
            if (vmax2 > 0.0f) {
                float dt_max = s->cfg.flip_cfl * s->dx / sqrtf(vmax2);
                if (dt_max < s->cfg.fixed_dt) sub = (uint32_t)ceilf(s->cfg.fixed_dt / dt_max);
            }
            if (sub > s->cfg.max_substeps) {
                sub = s->cfg.max_substeps;
                ++s->stats.substep_limit_hits;
            }
        }
        for (m = 0; m < sub && rc == SAGE_OK; ++m)
            rc = flip_step(s, s->cfg.fixed_dt / (float)sub, cs, n);
        if (rc != SAGE_OK) break;
        s->stats.substeps_total += sub;
        s->accumulator = fmax(0, s->accumulator - s->cfg.fixed_dt);
        ++s->stats.last_substeps;
    }
    if (rc == SAGE_OK && s->accumulator >= s->cfg.fixed_dt) {
        double remainder = fmod(s->accumulator, s->cfg.fixed_dt);
        s->stats.dropped_seconds += s->accumulator - remainder;
        s->accumulator = remainder;
    }
    flip_finalize(s);
    return rc;
}

static const SageFluidParticle *flip_particles(const void *raw, uint32_t *n) {
    const Flip *s = (const Flip *)raw;
    *n = s->count;
    return s->p;
}

static void flip_stats(const void *raw, SageFluidStats *out) {
    const Flip *s = (const Flip *)raw;
    double ke = 0;
    uint32_t q;
    *out = s->stats;
    out->particle_count = s->count;
    out->displaced_volume_m3 = (float)s->count * s->pvol;
    out->particle_mass_kg = (double)s->count * (double)s->pmass;
    for (q = 0; q < s->count; ++q) {
        const float *v = s->p[q].velocity;
        ke += (double)v[0] * v[0] + (double)v[1] * v[1] + (double)v[2] * v[2];
    }
    out->kinetic_energy_j = (float)(0.5 * (double)s->pmass * ke);
    out->pressure_bytes = s->budget.used;
    out->allocated_bytes = s->own_bytes + s->budget.used;
}

const SageFluidOps *sage_fluid_flip_ops(void) {
    static const SageFluidOps ops = {SAGE_FLUID_ABI_VERSION,
                                     sizeof(SageFluidOps),
                                     SAGE_FLUID_CPU_FLIP,
                                     flip_create,
                                     flip_destroy,
                                     flip_emit,
                                     flip_advance,
                                     flip_particles,
                                     flip_stats,
                                     NULL,
                                     NULL,
                                     NULL,
                                     NULL,
                                     NULL};
    return &ops;
}
