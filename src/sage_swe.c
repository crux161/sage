/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_swe.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include <string.h>

typedef struct SweTile {
    int32_t x, z, active;
    double *storage, *bed, *h, *qx, *qz, *dh, *dx, *dz;
} SweTile;
typedef struct SweTicket {
    SageSweTransfer transfer;
} SweTicket;
struct SageSweWorld {
    SageAllocator alloc;
    SageSweConfig cfg;
    SweTile *tiles;
    uint32_t count;
    uint64_t next_ticket;
    SweTicket tickets[SAGE_SWE_MAX_TRANSFERS];
    SageSweStats stats;
};
typedef struct SweCell {
    double b, h, q[2];
} SweCell;
static double sw_max(double a, double b) { return a > b ? a : b; }
static double sw_min(double a, double b) { return a < b ? a : b; }
static size_t sw_count(const SageSweWorld *w) { return (size_t)w->cfg.dims[0] * w->cfg.dims[1]; }
static double sw_area(const SageSweWorld *w) { return w->cfg.cell_size_m * w->cfg.cell_size_m; }
static SweTile *sw_find(const SageSweWorld *w, int32_t x, int32_t z) {
    uint32_t i;
    for (i = 0; i < w->count; ++i)
        if (w->tiles[i].x == x && w->tiles[i].z == z)
            return &w->tiles[i];
    return NULL;
}
SageSweConfig sage_swe_config_default(void) {
    SageSweConfig c;
    memset(&c, 0, sizeof(c));
    c.abi_version = SAGE_SWE_ABI_VERSION;
    c.dims[0] = c.dims[1] = 32;
    c.max_tiles = 16;
    c.max_substeps = 4096;
    c.cell_size_m = 1;
    c.gravity_m_s2 = 9.81;
    c.density_kg_m3 = 1000;
    c.cfl = 0.4;
    c.dry_depth_m = 1e-9;
    return c;
}
SageResult sage_swe_config_validate(const SageSweConfig *c) {
    int a;
    if (!c || c->abi_version != SAGE_SWE_ABI_VERSION)
        return SAGE_ERR_ARGUMENT;
    if (!c->dims[0] || !c->dims[1] || c->dims[0] > SAGE_SWE_MAX_DIM ||
        c->dims[1] > SAGE_SWE_MAX_DIM || !c->max_tiles || c->max_tiles > SAGE_SWE_MAX_TILES ||
        !c->max_substeps)
        return SAGE_ERR_LIMIT;
    if (!isfinite(c->cell_size_m) || c->cell_size_m < 1e-9 || c->cell_size_m > 1e9 ||
        !isfinite(c->origin_xz[0]) || !isfinite(c->origin_xz[1]) || !isfinite(c->gravity_m_s2) ||
        c->gravity_m_s2 <= 0 || !isfinite(c->density_kg_m3) || c->density_kg_m3 <= 0 ||
        !isfinite(c->cfl) || c->cfl <= 0 || c->cfl > 0.45 || !isfinite(c->dry_depth_m) ||
        c->dry_depth_m <= 0 || !isfinite(c->rainfall_mps) || c->rainfall_mps < 0 ||
        !isfinite(c->drainage_mps) || c->drainage_mps < 0 || !isfinite(c->friction_per_s) ||
        c->friction_per_s < 0)
        return SAGE_ERR_ARGUMENT;
    for (a = 0; a < 4; ++a)
        if (c->boundary[a].mode < SAGE_SWE_WALL || c->boundary[a].mode > SAGE_SWE_STAGE ||
            !isfinite(c->boundary[a].surface_m) || !isfinite(c->boundary[a].velocity_mps[0]) ||
            !isfinite(c->boundary[a].velocity_mps[1]))
            return SAGE_ERR_ARGUMENT;
    return SAGE_OK;
}
SageSweWorld *sage_swe_create(const SageSweConfig *c, const SageAllocator *a) {
    SageSweWorld *w;
    SageSweConfig cfg = c ? *c : sage_swe_config_default();
    if (sage_swe_config_validate(&cfg) != SAGE_OK)
        return NULL;
    w = (SageSweWorld *)sage_calloc(a, 1, sizeof(*w));
    if (!w)
        return NULL;
    w->alloc = a ? *a : sage_allocator_default();
    w->cfg = cfg;
    w->next_ticket = 1;
    w->tiles = (SweTile *)sage_calloc(&w->alloc, cfg.max_tiles, sizeof(SweTile));
    if (!w->tiles) {
        sage_free(&w->alloc, w);
        return NULL;
    }
    w->stats.allocated_bytes = sizeof(*w) + cfg.max_tiles * sizeof(SweTile);
    return w;
}
void sage_swe_destroy(SageSweWorld *w) {
    uint32_t i;
    if (!w)
        return;
    for (i = 0; i < w->count; ++i)
        sage_free(&w->alloc, w->tiles[i].storage);
    sage_free(&w->alloc, w->tiles);
    sage_free(&w->alloc, w);
}
SageResult sage_swe_get_config(const SageSweWorld *w, SageSweConfig *out) {
    if (!w || !out)
        return SAGE_ERR_ARGUMENT;
    *out = w->cfg;
    return SAGE_OK;
}
SageResult sage_swe_tile_add(SageSweWorld *w, int32_t x, int32_t z, const double *bed,
                             const double *depth, const double *vel) {
    SweTile t;
    size_t i, n;
    double volume = 0;
    if (!w || x == INT32_MIN || x == INT32_MAX || z == INT32_MIN || z == INT32_MAX)
        return SAGE_ERR_ARGUMENT;
    if (sw_find(w, x, z))
        return SAGE_ERR_BUSY;
    if (w->count == w->cfg.max_tiles)
        return SAGE_ERR_LIMIT;
    n = sw_count(w);
    for (i = 0; i < n; ++i) {
        double h = depth ? depth[i] : 0;
        if ((bed && !isfinite(bed[i])) || !isfinite(h) || h < 0 ||
            (vel && (!isfinite(vel[2 * i]) || !isfinite(vel[2 * i + 1]) ||
                     !isfinite(h * vel[2 * i]) || !isfinite(h * vel[2 * i + 1]))))
            return SAGE_ERR_ARGUMENT;
        volume += h * sw_area(w);
    }
    if (!isfinite(volume))
        return SAGE_ERR_ARGUMENT;
    memset(&t, 0, sizeof(t));
    t.x = x;
    t.z = z;
    t.active = 1;
    t.storage = (double *)sage_calloc(&w->alloc, n, 7 * sizeof(double));
    if (!t.storage)
        return SAGE_ERR_NOMEM;
    t.bed = t.storage;
    t.h = t.bed + n;
    t.qx = t.h + n;
    t.qz = t.qx + n;
    t.dh = t.qz + n;
    t.dx = t.dh + n;
    t.dz = t.dx + n;
    for (i = 0; i < n; ++i) {
        t.bed[i] = bed ? bed[i] : 0;
        t.h[i] = depth ? depth[i] : 0;
        if (vel) {
            t.qx[i] = t.h[i] * vel[2 * i];
            t.qz[i] = t.h[i] * vel[2 * i + 1];
        }
    }
    w->tiles[w->count++] = t;
    w->stats.initial_volume_m3 += volume;
    w->stats.allocated_bytes += n * 7 * sizeof(double);
    return SAGE_OK;
}
SageResult sage_swe_tile_set_active(SageSweWorld *w, int32_t x, int32_t z, int32_t active) {
    SweTile *t;
    if (!w)
        return SAGE_ERR_ARGUMENT;
    t = sw_find(w, x, z);
    if (!t)
        return SAGE_ERR_NOT_FOUND;
    t->active = active != 0;
    return SAGE_OK;
}
static void sw_view(const SageSweWorld *w, const SweTile *t, SageSweTileView *v) {
    memset(v, 0, sizeof(*v));
    v->tile_x = t->x;
    v->tile_z = t->z;
    v->active = t->active;
    v->dims[0] = w->cfg.dims[0];
    v->dims[1] = w->cfg.dims[1];
    v->cell_size_m = w->cfg.cell_size_m;
    v->origin_xz[0] = w->cfg.origin_xz[0] + (double)t->x * v->dims[0] * v->cell_size_m;
    v->origin_xz[1] = w->cfg.origin_xz[1] + (double)t->z * v->dims[1] * v->cell_size_m;
    v->bed_m = t->bed;
    v->depth_m = t->h;
    v->discharge_x = t->qx;
    v->discharge_z = t->qz;
}
SageResult sage_swe_tile_at(const SageSweWorld *w, uint32_t i, SageSweTileView *out) {
    if (!w || !out)
        return SAGE_ERR_ARGUMENT;
    if (i >= w->count)
        return SAGE_ERR_NOT_FOUND;
    sw_view(w, &w->tiles[i], out);
    return SAGE_OK;
}
SageResult sage_swe_tile_view(const SageSweWorld *w, int32_t x, int32_t z, SageSweTileView *out) {
    SweTile *t;
    if (!w || !out)
        return SAGE_ERR_ARGUMENT;
    t = sw_find(w, x, z);
    if (!t)
        return SAGE_ERR_NOT_FOUND;
    sw_view(w, t, out);
    return SAGE_OK;
}
SageResult sage_swe_set_sources(SageSweWorld *w, double rain, double drain, double friction) {
    if (!w || !isfinite(rain) || !isfinite(drain) || !isfinite(friction) || rain < 0 || drain < 0 ||
        friction < 0)
        return SAGE_ERR_ARGUMENT;
    w->cfg.rainfall_mps = rain;
    w->cfg.drainage_mps = drain;
    w->cfg.friction_per_s = friction;
    return SAGE_OK;
}
static SweCell sw_cell(const SweTile *t, size_t i) {
    SweCell c;
    c.b = t->bed[i];
    c.h = t->h[i];
    c.q[0] = t->qx[i];
    c.q[1] = t->qz[i];
    return c;
}
static SweCell sw_ghost(const SageSweWorld *w, SweCell c, int edge, int force_wall) {
    const SageSweBoundary *b = &w->cfg.boundary[edge];
    int axis = edge / 2, outward = (edge % 2) ? 1 : -1;
    if (force_wall || b->mode == SAGE_SWE_WALL ||
        (b->mode == SAGE_SWE_OUTFLOW && c.q[axis] * outward < 0))
        c.q[axis] = -c.q[axis];
    else if (b->mode == SAGE_SWE_STAGE) {
        c.h = sw_max(0, b->surface_m - c.b);
        c.q[0] = c.h * b->velocity_mps[0];
        c.q[1] = c.h * b->velocity_mps[1];
    }
    return c;
}
/* Limited free-surface/velocity reconstruction. Bed stays piecewise constant
 * within each finite volume, so a constant wet free surface has zero slope. */
static SweCell sw_neighbor(const SageSweWorld *w, const SweTile *t, int x, int z, int axis,
                           int sign) {
    int nx = (int)w->cfg.dims[0], nz = (int)w->cfg.dims[1];
    int xx = x + (axis == 0 ? sign : 0), zz = z + (axis == 1 ? sign : 0);
    const SweTile *other = t;
    SweCell c = sw_cell(t, (size_t)x + (size_t)nx * z);
    if (xx < 0 || xx >= nx || zz < 0 || zz >= nz) {
        other = sw_find(w, t->x + (axis == 0 ? sign : 0), t->z + (axis == 1 ? sign : 0));
        if (!other || !other->active)
            return sw_ghost(w, c, 2 * axis + (sign > 0), other != NULL);
        if (xx < 0)
            xx += nx;
        if (xx >= nx)
            xx -= nx;
        if (zz < 0)
            zz += nz;
        if (zz >= nz)
            zz -= nz;
    }
    return sw_cell(other, (size_t)xx + (size_t)nx * zz);
}
static double sw_minmod(double a, double b) {
    return a * b > 0 ? copysign(sw_min(fabs(a), fabs(b)), a) : 0;
}
static SweCell sw_reconstruct(const SageSweWorld *w, const SweTile *t, int x, int z, int axis,
                              int sign) {
    SweCell c = sw_cell(t, (size_t)x + (size_t)w->cfg.dims[0] * z);
    SweCell m = sw_neighbor(w, t, x, z, axis, -1), p = sw_neighbor(w, t, x, z, axis, 1);
    double slope = sw_minmod(c.b + c.h - m.b - m.h, p.b + p.h - c.b - c.h);
    double h = c.h + 0.5 * sign * sw_max(-2 * c.h, sw_min(2 * c.h, slope));
    int a;
    for (a = 0; a < 2; ++a) {
        double vc = c.h > w->cfg.dry_depth_m ? c.q[a] / c.h : 0;
        double vm = m.h > w->cfg.dry_depth_m ? m.q[a] / m.h : 0;
        double vp = p.h > w->cfg.dry_depth_m ? p.q[a] / p.h : 0;
        c.q[a] = h * (vc + 0.5 * sign * sw_minmod(vc - vm, vp - vc));
    }
    c.h = h;
    return c;
}

/* Hydrostatic HLL flux, plus left/right bed-force corrections. */
static void sw_flux(const SageSweWorld *w, SweCell l, SweCell r, int a, double f[3], double *cl,
                    double *cr) {
    double b = sw_max(l.b, r.b), hl = sw_max(0, l.h + l.b - b), hr = sw_max(0, r.h + r.b - b);
    double vl[2] = {0, 0}, vr[2] = {0, 0}, ul[3], ur[3], fl[3], fr[3];
    double g = w->cfg.gravity_m_s2, sl, sr, clw = sqrt(g * hl), crw = sqrt(g * hr);
    int k;
    for (k = 0; k < 2; ++k) {
        if (l.h > w->cfg.dry_depth_m)
            vl[k] = l.q[k] / l.h;
        if (r.h > w->cfg.dry_depth_m)
            vr[k] = r.q[k] / r.h;
    }
    ul[0] = hl;
    ur[0] = hr;
    fl[0] = hl * vl[a];
    fr[0] = hr * vr[a];
    for (k = 0; k < 2; ++k) {
        ul[k + 1] = hl * vl[k];
        ur[k + 1] = hr * vr[k];
        fl[k + 1] = ul[k + 1] * vl[a] + (k == a ? 0.5 * g * hl * hl : 0);
        fr[k + 1] = ur[k + 1] * vr[a] + (k == a ? 0.5 * g * hr * hr : 0);
    }
    sl = sw_min(vl[a] - clw, vr[a] - crw);
    sr = sw_max(vl[a] + clw, vr[a] + crw);
    if (hl == 0)
        sl = sw_min(sl, vr[a] - 2 * crw);
    if (hr == 0)
        sr = sw_max(sr, vl[a] + 2 * clw);
    for (k = 0; k < 3; ++k) {
        if (sl >= 0)
            f[k] = fl[k];
        else if (sr <= 0)
            f[k] = fr[k];
        else
            f[k] = (sr * fl[k] - sl * fr[k] + sl * sr * (ur[k] - ul[k])) / (sr - sl);
    }
    *cl = 0.5 * g * (l.h * l.h - hl * hl);
    *cr = 0.5 * g * (r.h * r.h - hr * hr);
}
static void sw_face(const SageSweWorld *w, SweTile *l, size_t li, SweCell lc, SweTile *r, size_t ri,
                    SweCell rc, int a, double dt, double *boundary, double *exchange) {
    double f[3], cl, cr, s = dt / w->cfg.cell_size_m;
    sw_flux(w, lc, rc, a, f, &cl, &cr);
    if (l) {
        l->dh[li] -= s * f[0];
        l->dx[li] -= s * (f[1] + (a == 0 ? cl : 0));
        l->dz[li] -= s * (f[2] + (a == 1 ? cl : 0));
    }
    if (r) {
        r->dh[ri] += s * f[0];
        r->dx[ri] += s * (f[1] + (a == 0 ? cr : 0));
        r->dz[ri] += s * (f[2] + (a == 1 ? cr : 0));
    }
    if (!l || !r)
        *boundary += (l ? -1 : 1) * dt * w->cfg.cell_size_m * f[0];
    else if (l != r)
        *exchange += dt * w->cfg.cell_size_m * fabs(f[0]);
}
static double sw_cfl(const SageSweWorld *w) {
    double speed = 0;
    uint32_t j;
    size_t i, n = sw_count(w);
    for (j = 0; j < w->count; ++j)
        if (w->tiles[j].active) {
            const SweTile *t = &w->tiles[j];
            for (i = 0; i < n; ++i) {
                double h = t->h[i], c = sqrt(w->cfg.gravity_m_s2 * h);
                double v = h > w->cfg.dry_depth_m ? (fabs(t->qx[i]) + fabs(t->qz[i])) / h : 0;
                /* Factor 2 bounds dry-front HLL wave speeds on both axes. */
                speed = sw_max(speed, v + 4 * c);
            }
        }
    for (j = 0; j < 4; ++j)
        if (w->cfg.boundary[j].mode == SAGE_SWE_STAGE) {
            const SageSweBoundary *b = &w->cfg.boundary[j];
            uint32_t t;
            for (t = 0; t < w->count; ++t)
                if (w->tiles[t].active)
                    for (i = 0; i < n; ++i) {
                        double h = sw_max(0, b->surface_m - w->tiles[t].bed[i]);
                        speed = sw_max(speed, fabs(b->velocity_mps[0]) + fabs(b->velocity_mps[1]) +
                                                  4 * sqrt(w->cfg.gravity_m_s2 * h));
                    }
        }
    return speed > 0 ? w->cfg.cfl * w->cfg.cell_size_m / speed : DBL_MAX;
}
static SageResult sw_substep(SageSweWorld *w, double dt) {
    uint32_t j, x, z, nx = w->cfg.dims[0], nz = w->cfg.dims[1];
    size_t i, n = sw_count(w);
    double boundary = 0, exchange = 0, rain = 0, drain = 0, roundoff = 0;
    for (j = 0; j < w->count; ++j)
        memset(w->tiles[j].dh, 0, n * 3 * sizeof(double));
    for (j = 0; j < w->count; ++j)
        if (w->tiles[j].active) {
            SweTile *t = &w->tiles[j], *east = sw_find(w, t->x + 1, t->z),
                    *north = sw_find(w, t->x, t->z + 1);
            SweTile *west = sw_find(w, t->x - 1, t->z), *south = sw_find(w, t->x, t->z - 1);
            for (z = 0; z < nz; ++z)
                for (x = 0; x < nx; ++x) {
                    SweCell c;
                    i = x + (size_t)nx * z;
                    c = sw_reconstruct(w, t, (int)x, (int)z, 0, 1);
                    if (x + 1 < nx)
                        sw_face(w, t, i, c, t, i + 1,
                                sw_reconstruct(w, t, (int)x + 1, (int)z, 0, -1), 0, dt, &boundary,
                                &exchange);
                    else if (east && east->active)
                        sw_face(w, t, i, c, east, (size_t)nx * z,
                                sw_reconstruct(w, east, 0, (int)z, 0, -1), 0, dt, &boundary,
                                &exchange);
                    else
                        sw_face(w, t, i, c, NULL, 0, sw_ghost(w, c, SAGE_SWE_EAST, east != NULL), 0,
                                dt, &boundary, &exchange);
                    c = sw_reconstruct(w, t, (int)x, (int)z, 1, 1);
                    if (z + 1 < nz)
                        sw_face(w, t, i, c, t, i + nx,
                                sw_reconstruct(w, t, (int)x, (int)z + 1, 1, -1), 1, dt, &boundary,
                                &exchange);
                    else if (north && north->active)
                        sw_face(w, t, i, c, north, x, sw_reconstruct(w, north, (int)x, 0, 1, -1), 1,
                                dt, &boundary, &exchange);
                    else
                        sw_face(w, t, i, c, NULL, 0, sw_ghost(w, c, SAGE_SWE_NORTH, north != NULL),
                                1, dt, &boundary, &exchange);
                    c = sw_reconstruct(w, t, (int)x, (int)z, 0, -1);
                    if (x == 0 && (!west || !west->active))
                        sw_face(w, NULL, 0, sw_ghost(w, c, SAGE_SWE_WEST, west != NULL), t, i, c, 0,
                                dt, &boundary, &exchange);
                    c = sw_reconstruct(w, t, (int)x, (int)z, 1, -1);
                    if (z == 0 && (!south || !south->active))
                        sw_face(w, NULL, 0, sw_ghost(w, c, SAGE_SWE_SOUTH, south != NULL), t, i, c,
                                1, dt, &boundary, &exchange);
                }
        }
    /* Validate all proposed cells before changing conserved state or ledgers. */
    for (j = 0; j < w->count; ++j)
        if (w->tiles[j].active) {
            SweTile *t = &w->tiles[j];
            for (i = 0; i < n; ++i) {
                double h = t->h[i] + t->dh[i], qx = t->qx[i] + t->dx[i], qz = t->qz[i] + t->dz[i];
                if (!isfinite(h) || !isfinite(qx) || !isfinite(qz) ||
                    h < -64 * DBL_EPSILON * sw_max(1, t->h[i]) ||
                    !isfinite(h + w->cfg.rainfall_mps * dt))
                    return SAGE_ERR_LIMIT;
            }
        }
    for (j = 0; j < w->count; ++j)
        if (w->tiles[j].active) {
            SweTile *t = &w->tiles[j];
            for (i = 0; i < n; ++i) {
                double h = t->h[i] + t->dh[i], qx = t->qx[i] + t->dx[i], qz = t->qz[i] + t->dz[i],
                       removed, scale;
                if (h < 0) {
                    roundoff -= h * sw_area(w);
                    h = 0;
                }
                h += w->cfg.rainfall_mps * dt;
                rain += w->cfg.rainfall_mps * dt * sw_area(w);
                removed = sw_min(h, w->cfg.drainage_mps * dt);
                scale = (h > 0 ? (h - removed) / h : 0) * exp(-w->cfg.friction_per_s * dt);
                t->h[i] = h - removed;
                t->qx[i] = qx * scale;
                t->qz[i] = qz * scale;
                drain += removed * sw_area(w);
            }
        }
    w->stats.rain_m3 += rain;
    w->stats.drained_m3 += drain;
    w->stats.boundary_net_m3 += boundary;
    w->stats.tile_exchange_m3 += exchange;
    w->stats.roundoff_m3 += roundoff;
    w->stats.time_s += dt;
    ++w->stats.substeps;
    return SAGE_OK;
}
SageResult sage_swe_step(SageSweWorld *w, double dt) {
    double left = dt;
    if (!w || !isfinite(dt) || dt < 0)
        return SAGE_ERR_ARGUMENT;
    w->stats.last_substeps = 0;
    w->stats.last_advanced_s = 0;
    while (left > 0) {
        double limit = sw_cfl(w), sub = sw_min(left, limit);
        SageResult r;
        w->stats.last_cfl_dt_s = limit;
        if (w->stats.last_substeps == w->cfg.max_substeps || !isfinite(sub) || sub <= 0 ||
            left - sub == left)
            return SAGE_ERR_LIMIT;
        r = sw_substep(w, sub);
        if (r != SAGE_OK)
            return r;
        ++w->stats.last_substeps;
        w->stats.last_advanced_s += sub;
        left -= sub;
    }
    return SAGE_OK;
}
SageResult sage_swe_get_stats(const SageSweWorld *w, SageSweStats *out) {
    uint32_t j;
    size_t i, n;
    double expected;
    if (!w || !out)
        return SAGE_ERR_ARGUMENT;
    *out = w->stats;
    out->volume_m3 = 0;
    out->momentum_kg_mps[0] = out->momentum_kg_mps[1] = 0;
    out->retained_tiles = w->count;
    out->active_tiles = 0;
    n = sw_count(w);
    for (j = 0; j < w->count; ++j) {
        const SweTile *t = &w->tiles[j];
        out->active_tiles += t->active != 0;
        for (i = 0; i < n; ++i) {
            out->volume_m3 += t->h[i] * sw_area(w);
            out->momentum_kg_mps[0] += t->qx[i] * sw_area(w) * w->cfg.density_kg_m3;
            out->momentum_kg_mps[1] += t->qz[i] * sw_area(w) * w->cfg.density_kg_m3;
        }
    }
    expected = out->initial_volume_m3 + out->rain_m3 - out->drained_m3 + out->boundary_net_m3 -
               out->exported_m3 + out->returned_m3 + out->roundoff_m3;
    out->balance_error_m3 = out->volume_m3 - expected;
    return SAGE_OK;
}
static int sw_locate(const SageSweWorld *w, double x, double z, SweTile **out, size_t *index) {
    double gx = (x - w->cfg.origin_xz[0]) / w->cfg.cell_size_m,
           gz = (z - w->cfg.origin_xz[1]) / w->cfg.cell_size_m;
    double tx = floor(gx / w->cfg.dims[0]), tz = floor(gz / w->cfg.dims[1]);
    SweTile *t;
    if (!isfinite(tx) || !isfinite(tz) || tx <= INT32_MIN || tx >= INT32_MAX || tz <= INT32_MIN ||
        tz >= INT32_MAX)
        return 0;
    t = sw_find(w, (int32_t)tx, (int32_t)tz);
    if (!t || !t->active)
        return 0;
    *index = (size_t)floor(gx - tx * w->cfg.dims[0]) +
             (size_t)w->cfg.dims[0] * (size_t)floor(gz - tz * w->cfg.dims[1]);
    if (*index >= sw_count(w))
        return 0;
    *out = t;
    return 1;
}
SageResult sage_swe_sample(const SageSweWorld *w, double x, double z, SageSweSample *out) {
    SweTile *t, *nt;
    size_t i, ni;
    int a;
    if (!w || !out || !isfinite(x) || !isfinite(z))
        return SAGE_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    out->normal[1] = 1;
    if (!sw_locate(w, x, z, &t, &i) || t->h[i] <= w->cfg.dry_depth_m)
        return SAGE_ERR_NOT_FOUND;
    out->depth_m = t->h[i];
    out->surface_m = t->bed[i] + t->h[i];
    out->density_kg_m3 = w->cfg.density_kg_m3;
    out->velocity_mps[0] = t->qx[i] / t->h[i];
    out->velocity_mps[2] = t->qz[i] / t->h[i];
    for (a = 0; a < 2; ++a) {
        double p = out->surface_m, m = p, dx = w->cfg.cell_size_m;
        if (sw_locate(w, x + (a == 0 ? dx : 0), z + (a == 1 ? dx : 0), &nt, &ni) &&
            nt->h[ni] > w->cfg.dry_depth_m)
            p = nt->bed[ni] + nt->h[ni];
        if (sw_locate(w, x - (a == 0 ? dx : 0), z - (a == 1 ? dx : 0), &nt, &ni) &&
            nt->h[ni] > w->cfg.dry_depth_m)
            m = nt->bed[ni] + nt->h[ni];
        out->normal[a == 0 ? 0 : 2] = -(p - m) / (2 * dx);
    }
    {
        double len = sqrt(out->normal[0] * out->normal[0] + 1 + out->normal[2] * out->normal[2]);
        for (a = 0; a < 3; ++a)
            out->normal[a] /= len;
    }
    return SAGE_OK;
}
SageResult sage_swe_export(SageSweWorld *w, int32_t tx, int32_t tz, uint32_t x, uint32_t z,
                           double volume, SageSweTransfer *out) {
    SweTile *t;
    size_t i;
    uint32_t k;
    double fraction;
    SageSweTransfer transfer;
    if (!w || !out || !isfinite(volume) || volume <= 0 || x >= w->cfg.dims[0] ||
        z >= w->cfg.dims[1])
        return SAGE_ERR_ARGUMENT;
    t = sw_find(w, tx, tz);
    if (!t)
        return SAGE_ERR_NOT_FOUND;
    i = x + (size_t)w->cfg.dims[0] * z;
    if (volume > t->h[i] * sw_area(w) || w->next_ticket == UINT64_MAX)
        return SAGE_ERR_LIMIT;
    for (k = 0; k < SAGE_SWE_MAX_TRANSFERS && w->tickets[k].transfer.id; ++k) {
    }
    if (k == SAGE_SWE_MAX_TRANSFERS)
        return SAGE_ERR_LIMIT;
    fraction = volume / (t->h[i] * sw_area(w));
    transfer.id = w->next_ticket;
    transfer.volume_m3 = volume;
    transfer.mass_kg = volume * w->cfg.density_kg_m3;
    transfer.momentum_kg_mps[0] = fraction * t->qx[i] * sw_area(w) * w->cfg.density_kg_m3;
    transfer.momentum_kg_mps[1] = fraction * t->qz[i] * sw_area(w) * w->cfg.density_kg_m3;
    if (!isfinite(transfer.mass_kg) || !isfinite(transfer.momentum_kg_mps[0]) ||
        !isfinite(transfer.momentum_kg_mps[1]))
        return SAGE_ERR_LIMIT;
    ++w->next_ticket;
    *out = transfer;
    w->tickets[k].transfer = transfer;
    t->h[i] *= 1 - fraction;
    t->qx[i] *= 1 - fraction;
    t->qz[i] *= 1 - fraction;
    w->stats.exported_m3 += volume;
    return SAGE_OK;
}
SageResult sage_swe_return(SageSweWorld *w, uint64_t ticket, int32_t tx, int32_t tz, uint32_t x,
                           uint32_t z, const double momentum[2]) {
    SweTile *t;
    uint32_t k;
    size_t i;
    SageSweTransfer *r;
    double px, pz, h, qx, qz;
    if (!w || !ticket || x >= w->cfg.dims[0] || z >= w->cfg.dims[1] ||
        (momentum && (!isfinite(momentum[0]) || !isfinite(momentum[1]))))
        return SAGE_ERR_ARGUMENT;
    t = sw_find(w, tx, tz);
    if (!t)
        return SAGE_ERR_NOT_FOUND;
    for (k = 0; k < SAGE_SWE_MAX_TRANSFERS && w->tickets[k].transfer.id != ticket; ++k) {
    }
    if (k == SAGE_SWE_MAX_TRANSFERS)
        return SAGE_ERR_NOT_FOUND;
    r = &w->tickets[k].transfer;
    i = x + (size_t)w->cfg.dims[0] * z;
    px = momentum ? momentum[0] : r->momentum_kg_mps[0];
    pz = momentum ? momentum[1] : r->momentum_kg_mps[1];
    h = t->h[i] + r->volume_m3 / sw_area(w);
    qx = t->qx[i] + px / (sw_area(w) * w->cfg.density_kg_m3);
    qz = t->qz[i] + pz / (sw_area(w) * w->cfg.density_kg_m3);
    if (!isfinite(h) || !isfinite(qx) || !isfinite(qz))
        return SAGE_ERR_ARGUMENT;
    t->h[i] = h;
    t->qx[i] = qx;
    t->qz[i] = qz;
    w->stats.returned_m3 += r->volume_m3;
    memset(r, 0, sizeof(*r));
    return SAGE_OK;
}

/* Explicit wire codec; no padding, pointers, host byte order or file handles. */
typedef struct SwCodec {
    unsigned char *dst;
    const unsigned char *src;
    size_t size, pos;
    int ok;
} SwCodec;
static void sw_put(SwCodec *c, uint64_t v, size_t n) {
    size_t i;
    if (c->pos > c->size || n > c->size - c->pos) {
        c->ok = 0;
        return;
    }
    if (c->dst)
        for (i = 0; i < n; ++i)
            c->dst[c->pos + i] = (unsigned char)(v >> (8 * i));
    c->pos += n;
}
static uint64_t sw_get(SwCodec *c, size_t n) {
    uint64_t v = 0;
    size_t i;
    if (c->pos > c->size || n > c->size - c->pos) {
        c->ok = 0;
        return 0;
    }
    for (i = 0; i < n; ++i)
        v |= (uint64_t)c->src[c->pos + i] << (8 * i);
    c->pos += n;
    return v;
}
static void sw_pd(SwCodec *c, double v) {
    uint64_t bits;
    memcpy(&bits, &v, 8);
    sw_put(c, bits, 8);
}
static double sw_gd(SwCodec *c) {
    uint64_t bits = sw_get(c, 8);
    double v;
    memcpy(&v, &bits, 8);
    return v;
}
static uint64_t sw_hash(const unsigned char *p, size_t n) {
    uint64_t h = UINT64_C(14695981039346656037);
    size_t i;
    for (i = 0; i < n; ++i) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}
static void sw_encode(const SageSweWorld *w, SwCodec *c) {
    const SageSweConfig *q = &w->cfg;
    const SageSweStats *s = &w->stats;
    size_t i, n = sw_count(w);
    uint32_t t;
    for (i = 0; i < 8; ++i)
        sw_put(c, (unsigned char)"SAGESWE1"[i], 1);
    sw_put(c, 1, 4);
    sw_put(c, q->abi_version, 4);
    sw_put(c, q->dims[0], 4);
    sw_put(c, q->dims[1], 4);
    sw_put(c, q->max_tiles, 4);
    sw_put(c, q->max_substeps, 4);
    sw_pd(c, q->cell_size_m);
    sw_pd(c, q->origin_xz[0]);
    sw_pd(c, q->origin_xz[1]);
    sw_pd(c, q->gravity_m_s2);
    sw_pd(c, q->density_kg_m3);
    sw_pd(c, q->cfl);
    sw_pd(c, q->dry_depth_m);
    sw_pd(c, q->rainfall_mps);
    sw_pd(c, q->drainage_mps);
    sw_pd(c, q->friction_per_s);
    for (t = 0; t < 4; ++t) {
        sw_put(c, q->boundary[t].mode, 4);
        sw_pd(c, q->boundary[t].surface_m);
        sw_pd(c, q->boundary[t].velocity_mps[0]);
        sw_pd(c, q->boundary[t].velocity_mps[1]);
    }
    sw_put(c, w->next_ticket, 8);
    sw_put(c, w->count, 4);
    sw_put(c, s->substeps, 8);
    sw_put(c, s->last_substeps, 4);
    sw_pd(c, s->time_s);
    sw_pd(c, s->last_advanced_s);
    sw_pd(c, s->last_cfl_dt_s);
    sw_pd(c, s->initial_volume_m3);
    sw_pd(c, s->rain_m3);
    sw_pd(c, s->drained_m3);
    sw_pd(c, s->boundary_net_m3);
    sw_pd(c, s->exported_m3);
    sw_pd(c, s->returned_m3);
    sw_pd(c, s->roundoff_m3);
    sw_pd(c, s->tile_exchange_m3);
    for (t = 0; t < SAGE_SWE_MAX_TRANSFERS; ++t) {
        const SageSweTransfer *r = &w->tickets[t].transfer;
        sw_put(c, r->id, 8);
        sw_pd(c, r->volume_m3);
        sw_pd(c, r->mass_kg);
        sw_pd(c, r->momentum_kg_mps[0]);
        sw_pd(c, r->momentum_kg_mps[1]);
    }
    for (t = 0; t < w->count; ++t) {
        const SweTile *tile = &w->tiles[t];
        sw_put(c, (uint32_t)tile->x, 4);
        sw_put(c, (uint32_t)tile->z, 4);
        sw_put(c, tile->active, 4);
        if (!c->dst)
            c->pos += n * 4 * 8;
        else
            for (i = 0; i < n * 4; ++i)
                sw_pd(c, tile->storage[i]);
    }
}
size_t sage_swe_checkpoint_size(const SageSweWorld *w) {
    SwCodec c = {NULL, NULL, SIZE_MAX, 0, 1};
    if (!w || sizeof(double) != 8 || DBL_MANT_DIG != 53)
        return 0;
    sw_encode(w, &c);
    return c.ok ? c.pos + 8 : 0;
}
SageResult sage_swe_checkpoint_write(const SageSweWorld *w, void *bytes, size_t size) {
    SwCodec c;
    if (!w || !bytes || !sage_swe_checkpoint_size(w) || size != sage_swe_checkpoint_size(w))
        return SAGE_ERR_ARGUMENT;
    c.dst = (unsigned char *)bytes;
    c.src = NULL;
    c.size = size;
    c.pos = 0;
    c.ok = 1;
    sw_encode(w, &c);
    {
        uint64_t hash = sw_hash(c.dst, c.pos);
        sw_put(&c, hash, 8);
    }
    return c.ok ? SAGE_OK : SAGE_ERR_LIMIT;
}
static int32_t sw_signed32(uint64_t v) {
    return v <= INT32_MAX ? (int32_t)v : (int32_t)(-(int64_t)(UINT64_C(0x100000000) - v));
}
SageSweWorld *sage_swe_checkpoint_read(const void *bytes, size_t size, const SageAllocator *a) {
    SwCodec c;
    SageSweConfig cfg = sage_swe_config_default();
    SageSweWorld *w = NULL;
    SageSweStats s;
    uint32_t count, t;
    uint64_t next;
    size_t i, n;
    int valid = 1;
    if (!bytes || size < 8 || sizeof(double) != 8 || DBL_MANT_DIG != 53)
        return NULL;
    c.dst = NULL;
    c.src = (const unsigned char *)bytes;
    c.size = size;
    c.pos = size - 8;
    c.ok = 1;
    if (sw_hash(c.src, size - 8) != sw_get(&c, 8))
        return NULL;
    c.pos = 0;
    c.size = size - 8;
    for (i = 0; i < 8; ++i)
        if (sw_get(&c, 1) != (unsigned char)"SAGESWE1"[i])
            return NULL;
    if (sw_get(&c, 4) != 1)
        return NULL;
    cfg.abi_version = (uint32_t)sw_get(&c, 4);
    cfg.dims[0] = (uint32_t)sw_get(&c, 4);
    cfg.dims[1] = (uint32_t)sw_get(&c, 4);
    cfg.max_tiles = (uint32_t)sw_get(&c, 4);
    cfg.max_substeps = (uint32_t)sw_get(&c, 4);
    cfg.cell_size_m = sw_gd(&c);
    cfg.origin_xz[0] = sw_gd(&c);
    cfg.origin_xz[1] = sw_gd(&c);
    cfg.gravity_m_s2 = sw_gd(&c);
    cfg.density_kg_m3 = sw_gd(&c);
    cfg.cfl = sw_gd(&c);
    cfg.dry_depth_m = sw_gd(&c);
    cfg.rainfall_mps = sw_gd(&c);
    cfg.drainage_mps = sw_gd(&c);
    cfg.friction_per_s = sw_gd(&c);
    for (t = 0; t < 4; ++t) {
        cfg.boundary[t].mode = (SageSweBoundaryMode)sw_get(&c, 4);
        cfg.boundary[t].surface_m = sw_gd(&c);
        cfg.boundary[t].velocity_mps[0] = sw_gd(&c);
        cfg.boundary[t].velocity_mps[1] = sw_gd(&c);
    }
    if (!c.ok || sage_swe_config_validate(&cfg) != SAGE_OK)
        return NULL;
    next = sw_get(&c, 8);
    count = (uint32_t)sw_get(&c, 4);
    memset(&s, 0, sizeof(s));
    s.substeps = sw_get(&c, 8);
    s.last_substeps = (uint32_t)sw_get(&c, 4);
    s.time_s = sw_gd(&c);
    s.last_advanced_s = sw_gd(&c);
    s.last_cfl_dt_s = sw_gd(&c);
    s.initial_volume_m3 = sw_gd(&c);
    s.rain_m3 = sw_gd(&c);
    s.drained_m3 = sw_gd(&c);
    s.boundary_net_m3 = sw_gd(&c);
    s.exported_m3 = sw_gd(&c);
    s.returned_m3 = sw_gd(&c);
    s.roundoff_m3 = sw_gd(&c);
    s.tile_exchange_m3 = sw_gd(&c);
    if (!c.ok || !next || count > cfg.max_tiles || s.last_substeps > cfg.max_substeps ||
        !isfinite(s.time_s) || s.time_s < 0 || !isfinite(s.last_advanced_s) ||
        s.last_advanced_s < 0 || !isfinite(s.last_cfl_dt_s) || s.last_cfl_dt_s < 0 ||
        !isfinite(s.initial_volume_m3) || s.initial_volume_m3 < 0 || !isfinite(s.rain_m3) ||
        s.rain_m3 < 0 || !isfinite(s.drained_m3) || s.drained_m3 < 0 ||
        !isfinite(s.boundary_net_m3) || !isfinite(s.exported_m3) || s.exported_m3 < 0 ||
        !isfinite(s.returned_m3) || s.returned_m3 < 0 || !isfinite(s.roundoff_m3) ||
        s.roundoff_m3 < 0 || !isfinite(s.tile_exchange_m3) || s.tile_exchange_m3 < 0)
        return NULL;
    n = (size_t)cfg.dims[0] * cfg.dims[1];
    if (c.size - c.pos != SAGE_SWE_MAX_TRANSFERS * 40u + (size_t)count * (12u + 32u * n))
        return NULL;
    w = sage_swe_create(&cfg, a);
    if (!w)
        return NULL;
    for (t = 0; t < SAGE_SWE_MAX_TRANSFERS; ++t) {
        SageSweTransfer *r = &w->tickets[t].transfer;
        uint32_t j;
        r->id = sw_get(&c, 8);
        r->volume_m3 = sw_gd(&c);
        r->mass_kg = sw_gd(&c);
        r->momentum_kg_mps[0] = sw_gd(&c);
        r->momentum_kg_mps[1] = sw_gd(&c);
        if (!isfinite(r->volume_m3) || r->volume_m3 < 0 || !isfinite(r->mass_kg) ||
            r->mass_kg < 0 || !isfinite(r->momentum_kg_mps[0]) ||
            !isfinite(r->momentum_kg_mps[1]) || r->id >= next ||
            (r->id && (r->volume_m3 <= 0 || r->mass_kg != r->volume_m3 * cfg.density_kg_m3)) ||
            (!r->id && (r->volume_m3 != 0 || r->mass_kg != 0 || r->momentum_kg_mps[0] != 0 ||
                        r->momentum_kg_mps[1] != 0)))
            valid = 0;
        for (j = 0; j < t; ++j)
            if (r->id && r->id == w->tickets[j].transfer.id)
                valid = 0;
    }
    for (t = 0; t < count && valid; ++t) {
        int32_t x = sw_signed32(sw_get(&c, 4)), z = sw_signed32(sw_get(&c, 4));
        uint32_t active = (uint32_t)sw_get(&c, 4);
        SweTile *tile;
        if (active > 1 || sage_swe_tile_add(w, x, z, NULL, NULL, NULL) != SAGE_OK) {
            valid = 0;
            break;
        }
        tile = &w->tiles[t];
        tile->active = (int32_t)active;
        for (i = 0; i < n * 4; ++i) {
            double v = sw_gd(&c);
            tile->storage[i] = v;
            if (!isfinite(v) || (i >= n && i < 2 * n && v < 0))
                valid = 0;
        }
        for (i = 0; i < n; ++i)
            if (tile->h[i] == 0 && (tile->qx[i] != 0 || tile->qz[i] != 0))
                valid = 0;
    }
    if (!c.ok || c.pos != c.size || !valid) {
        sage_swe_destroy(w);
        return NULL;
    }
    s.allocated_bytes = w->stats.allocated_bytes;
    w->stats = s;
    w->next_ticket = next;
    return w;
}
