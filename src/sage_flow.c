/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M26 Incompressible Flow Reference & Numerical Contracts (see sage_flow.h).
 *
 * Single-threaded, heap-only, C99. The step is the documented Chorin split:
 *
 *   1. boundary enforcement (closed faces zeroed, periodic aliases synced)
 *   2. semi-Lagrangian / RK2 / limited-MacCormack transport of face velocity
 *      and cell scalars (density, temperature)
 *   3. external forces: gravity, Boussinesq buoyancy, vorticity confinement
 *   4. explicit viscosity diffusion
 *   5. pressure Poisson (Jacobi) on div(u)/dt, zero-mean gauge, then the
 *      face-velocity correction with the same discrete gradient
 *   6. cooling and diagnostics (divergence before/after, residual, curl, KE)
 */
#include "sage/sage_flow.h"

#include <math.h>
#include <string.h>

#define FLOW_EPS 1e-12f
#define FLOW_RESIDUAL_CHECK 8u /* residual evaluated every N Jacobi sweeps and at the cap */

struct SageFlowGrid {
    SageAllocator alloc;
    SageFlowConfig cfg;
    uint32_t nx, ny, nz;
    float dx;
    float *u, *v, *w;        /* Face velocities (current) */
    float *u2, *v2, *w2;     /* Advection/diffusion scratch */
    float *pressure;         /* p/rho, carried between steps as the Jacobi guess */
    float *pressure2;
    float *density, *density2;
    float *temperature, *temperature2;
    float *divergence;       /* per-cell scratch */
    float *rhs;              /* Poisson right-hand side (div/dt with the mean removed) */
    double *p64;             /* pressure solve in double (float storage stays at the API) */
    double *p64b;
    float *curl;             /* 3 floats per cell */
    float *confine;          /* 3 floats per cell (confinement force) */
    uint8_t *solid;
    uint32_t *ghost;         /* solid cell -> nearest fluid cell for scalar taps */
    uint8_t *u_open, *v_open, *w_open;
    uint8_t *open_count;     /* per-cell number of open faces */
    int masks_dirty;
    uint64_t topology_epoch;
    SageFlowPressureSolverConfig pressure_solver;
    SageFlowPressureSolveReport last_pressure_report;
    int has_pressure_report;
    int pressure_portfolio_enabled;
    int pressure_warm_invalid;
    uint64_t steps;
    SageFlowStats last;
};

static float flow_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static int32_t flow_wrap(int32_t i, int32_t n) {
    int32_t m = i % n;
    return m < 0 ? m + n : m;
}

/* ------------------------------------------------------------------ */
/* Layout                                                              */
/* ------------------------------------------------------------------ */
static size_t u_index(const SageFlowGrid *g, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)(g->nx + 1u) * ((size_t)j + (size_t)g->ny * (size_t)k);
}
static size_t v_index(const SageFlowGrid *g, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)g->nx * ((size_t)j + (size_t)(g->ny + 1u) * (size_t)k);
}
static size_t w_index(const SageFlowGrid *g, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)g->nx * ((size_t)j + (size_t)g->ny * (size_t)k);
}
static size_t c_index(const SageFlowGrid *g, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)g->nx * ((size_t)j + (size_t)g->ny * (size_t)k);
}

static int32_t flow_periodic(const SageFlowGrid *g) {
    return g->cfg.boundary == SAGE_FLOW_BOUNDARY_PERIODIC;
}

/* Face openness and per-cell open-face counts from the solid mask + boundary. */
static void flow_rebuild_masks(SageFlowGrid *g) {
    int32_t i, j, k;
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    memset(g->u_open, 0, (size_t)(g->nx + 1u) * g->ny * g->nz);
    memset(g->v_open, 0, (size_t)g->nx * (g->ny + 1u) * g->nz);
    memset(g->w_open, 0, (size_t)g->nx * g->ny * (g->nz + 1u));
    memset(g->open_count, 0, (size_t)g->nx * g->ny * g->nz);
    for (k = 0; k < nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i <= nx; ++i) {
                int open;
                if (per) {
                    open = !g->solid[c_index(g, (i + nx - 1) % nx, j, k)] &&
                           !g->solid[c_index(g, i % nx, j, k)];
                } else if (i == 0 || i == nx) {
                    open = 0;
                } else {
                    open = !g->solid[c_index(g, i - 1, j, k)] && !g->solid[c_index(g, i, j, k)];
                }
                g->u_open[u_index(g, i, j, k)] = (uint8_t)open;
            }
        }
    }
    for (k = 0; k < nz; ++k) {
        for (j = 0; j <= ny; ++j) {
            for (i = 0; i < nx; ++i) {
                int open;
                if (per) {
                    open = !g->solid[c_index(g, i, (j + ny - 1) % ny, k)] &&
                           !g->solid[c_index(g, i, j % ny, k)];
                } else if (j == 0 || j == ny) {
                    open = 0;
                } else {
                    open = !g->solid[c_index(g, i, j - 1, k)] && !g->solid[c_index(g, i, j, k)];
                }
                g->v_open[v_index(g, i, j, k)] = (uint8_t)open;
            }
        }
    }
    for (k = 0; k <= nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i < nx; ++i) {
                int open;
                if (per) {
                    open = !g->solid[c_index(g, i, j, (k + nz - 1) % nz)] &&
                           !g->solid[c_index(g, i, j, k % nz)];
                } else if (k == 0 || k == nz) {
                    open = 0;
                } else {
                    open = !g->solid[c_index(g, i, j, k - 1)] && !g->solid[c_index(g, i, j, k)];
                }
                g->w_open[w_index(g, i, j, k)] = (uint8_t)open;
            }
        }
    }
    for (k = 0; k < nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i < nx; ++i) {
                uint32_t n = 0u;
                if (g->u_open[u_index(g, i, j, k)]) n++;
                if (g->u_open[u_index(g, i + 1, j, k)]) n++;
                if (g->v_open[v_index(g, i, j, k)]) n++;
                if (g->v_open[v_index(g, i, j + 1, k)]) n++;
                if (g->w_open[w_index(g, i, j, k)]) n++;
                if (g->w_open[w_index(g, i, j, k + 1)]) n++;
                g->open_count[c_index(g, i, j, k)] = (uint8_t)n;
            }
        }
    }
    /* Solid-cell scalar ghost sources: nearest fluid cell in the 26-neighborhood. */
    for (k = 0; k < nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i < nx; ++i) {
                size_t c = c_index(g, i, j, k);
                uint32_t best = (uint32_t)c;
                int32_t dx, dy, dz;
                float best_d = 1e30f;
                if (!g->solid[c]) {
                    g->ghost[c] = best;
                    continue;
                }
                for (dz = -1; dz <= 1; ++dz) {
                    for (dy = -1; dy <= 1; ++dy) {
                        for (dx = -1; dx <= 1; ++dx) {
                            int32_t x = i + dx, y = j + dy, z = k + dz;
                            float d2;
                            if (x < 0 || x >= nx || y < 0 || y >= ny || z < 0 || z >= nz) continue;
                            if (g->solid[c_index(g, x, y, z)]) continue;
                            d2 = (float)(dx * dx + dy * dy + dz * dz);
                            if (d2 < best_d) {
                                best_d = d2;
                                best = (uint32_t)c_index(g, x, y, z);
                            }
                        }
                    }
                }
                g->ghost[c] = best;
            }
        }
    }
    g->masks_dirty = 0;
}

/* Closed faces are zero velocity; periodic alias layers mirror the first face. */
static void flow_enforce_boundaries(SageFlowGrid *g) {
    int32_t i, j, k;
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    for (k = 0; k < nz; ++k)
        for (j = 0; j < ny; ++j)
            for (i = 0; i <= nx; ++i) {
                size_t id = u_index(g, i, j, k);
                if (!g->u_open[id] || (g->pressure_portfolio_enabled &&
                    g->pressure_solver.face_coeff_u &&
                    g->pressure_solver.face_coeff_u[id] == 0.0f)) g->u[id] = 0.0f;
            }
    for (k = 0; k < nz; ++k)
        for (j = 0; j <= ny; ++j)
            for (i = 0; i < nx; ++i) {
                size_t id = v_index(g, i, j, k);
                if (!g->v_open[id] || (g->pressure_portfolio_enabled &&
                    g->pressure_solver.face_coeff_v &&
                    g->pressure_solver.face_coeff_v[id] == 0.0f)) g->v[id] = 0.0f;
            }
    for (k = 0; k <= nz; ++k)
        for (j = 0; j < ny; ++j)
            for (i = 0; i < nx; ++i) {
                size_t id = w_index(g, i, j, k);
                if (!g->w_open[id] || (g->pressure_portfolio_enabled &&
                    g->pressure_solver.face_coeff_w &&
                    g->pressure_solver.face_coeff_w[id] == 0.0f)) g->w[id] = 0.0f;
            }
    if (per) {
        for (k = 0; k < nz; ++k) {
            for (j = 0; j < ny; ++j) g->u[u_index(g, nx, j, k)] = g->u[u_index(g, 0, j, k)];
            for (i = 0; i < nx; ++i) g->v[v_index(g, i, ny, k)] = g->v[v_index(g, i, 0, k)];
        }
        for (j = 0; j < ny; ++j)
            for (i = 0; i < nx; ++i) g->w[w_index(g, i, j, nz)] = g->w[w_index(g, i, j, 0)];
    }
}

/* ------------------------------------------------------------------ */
/* Trilinear taps                                                      */
/* ------------------------------------------------------------------ */
typedef enum {
    FLOW_TAP_U = 0,
    FLOW_TAP_V = 1,
    FLOW_TAP_W = 2,
    FLOW_TAP_CELL = 3
} FlowTapKind;

typedef struct FlowTaps {
    size_t idx[8];
    float w[8];
    float lo, hi; /* source min/max over the taps (for the limited corrector) */
} FlowTaps;

static void flow_tap_gather(const SageFlowGrid *g, FlowTapKind kind, const float *field,
                            const float pos[3], FlowTaps *taps) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    float fx = pos[0] / g->dx, fy = pos[1] / g->dx, fz = pos[2] / g->dx;
    int32_t i0, j0, k0;
    float tx, ty, tz;
    int32_t ix[2], jy[2], kz[2];
    int t;

    if (kind == FLOW_TAP_U) {
        i0 = (int32_t)floorf(fx);
        tx = fx - (float)i0;
        if (per) {
            ix[0] = flow_wrap(i0, nx);
            ix[1] = flow_wrap(i0 + 1, nx);
        } else {
            ix[0] = i0 < 0 ? 0 : (i0 > nx ? nx : i0);
            ix[1] = i0 + 1 < 0 ? 0 : (i0 + 1 > nx ? nx : i0 + 1);
        }
        fy -= 0.5f;
        fz -= 0.5f;
        j0 = (int32_t)floorf(fy); ty = fy - (float)j0;
        k0 = (int32_t)floorf(fz); tz = fz - (float)k0;
        if (per) {
            jy[0] = flow_wrap(j0, ny);
            jy[1] = flow_wrap(j0 + 1, ny);
            kz[0] = flow_wrap(k0, nz);
            kz[1] = flow_wrap(k0 + 1, nz);
        } else {
            jy[0] = j0 < 0 ? 0 : (j0 > ny - 1 ? ny - 1 : j0);
            jy[1] = j0 + 1 < 0 ? 0 : (j0 + 1 > ny - 1 ? ny - 1 : j0 + 1);
            kz[0] = k0 < 0 ? 0 : (k0 > nz - 1 ? nz - 1 : k0);
            kz[1] = k0 + 1 < 0 ? 0 : (k0 + 1 > nz - 1 ? nz - 1 : k0 + 1);
        }
    } else if (kind == FLOW_TAP_V) {
        fx -= 0.5f;
        fz -= 0.5f;
        i0 = (int32_t)floorf(fx); tx = fx - (float)i0;
        k0 = (int32_t)floorf(fz); tz = fz - (float)k0;
        if (per) {
            ix[0] = flow_wrap(i0, nx);
            ix[1] = flow_wrap(i0 + 1, nx);
            kz[0] = flow_wrap(k0, nz);
            kz[1] = flow_wrap(k0 + 1, nz);
        } else {
            ix[0] = i0 < 0 ? 0 : (i0 > nx - 1 ? nx - 1 : i0);
            ix[1] = i0 + 1 < 0 ? 0 : (i0 + 1 > nx - 1 ? nx - 1 : i0 + 1);
            kz[0] = k0 < 0 ? 0 : (k0 > nz - 1 ? nz - 1 : k0);
            kz[1] = k0 + 1 < 0 ? 0 : (k0 + 1 > nz - 1 ? nz - 1 : k0 + 1);
        }
        j0 = (int32_t)floorf(fy); ty = fy - (float)j0;
        if (per) {
            jy[0] = flow_wrap(j0, ny);
            jy[1] = flow_wrap(j0 + 1, ny);
        } else {
            jy[0] = j0 < 0 ? 0 : (j0 > ny ? ny : j0);
            jy[1] = j0 + 1 < 0 ? 0 : (j0 + 1 > ny ? ny : j0 + 1);
        }
    } else if (kind == FLOW_TAP_W) {
        fx -= 0.5f;
        fy -= 0.5f;
        i0 = (int32_t)floorf(fx); tx = fx - (float)i0;
        j0 = (int32_t)floorf(fy); ty = fy - (float)j0;
        if (per) {
            ix[0] = flow_wrap(i0, nx);
            ix[1] = flow_wrap(i0 + 1, nx);
            jy[0] = flow_wrap(j0, ny);
            jy[1] = flow_wrap(j0 + 1, ny);
        } else {
            ix[0] = i0 < 0 ? 0 : (i0 > nx - 1 ? nx - 1 : i0);
            ix[1] = i0 + 1 < 0 ? 0 : (i0 + 1 > nx - 1 ? nx - 1 : i0 + 1);
            jy[0] = j0 < 0 ? 0 : (j0 > ny - 1 ? ny - 1 : j0);
            jy[1] = j0 + 1 < 0 ? 0 : (j0 + 1 > ny - 1 ? ny - 1 : j0 + 1);
        }
        k0 = (int32_t)floorf(fz); tz = fz - (float)k0;
        if (per) {
            kz[0] = flow_wrap(k0, nz);
            kz[1] = flow_wrap(k0 + 1, nz);
        } else {
            kz[0] = k0 < 0 ? 0 : (k0 > nz ? nz : k0);
            kz[1] = k0 + 1 < 0 ? 0 : (k0 + 1 > nz ? nz : k0 + 1);
        }
    } else {
        fx -= 0.5f;
        fy -= 0.5f;
        fz -= 0.5f;
        i0 = (int32_t)floorf(fx); tx = fx - (float)i0;
        j0 = (int32_t)floorf(fy); ty = fy - (float)j0;
        k0 = (int32_t)floorf(fz); tz = fz - (float)k0;
        if (per) {
            ix[0] = flow_wrap(i0, nx);
            ix[1] = flow_wrap(i0 + 1, nx);
            jy[0] = flow_wrap(j0, ny);
            jy[1] = flow_wrap(j0 + 1, ny);
            kz[0] = flow_wrap(k0, nz);
            kz[1] = flow_wrap(k0 + 1, nz);
        } else {
            ix[0] = i0 < 0 ? 0 : (i0 > nx - 1 ? nx - 1 : i0);
            ix[1] = i0 + 1 < 0 ? 0 : (i0 + 1 > nx - 1 ? nx - 1 : i0 + 1);
            jy[0] = j0 < 0 ? 0 : (j0 > ny - 1 ? ny - 1 : j0);
            jy[1] = j0 + 1 < 0 ? 0 : (j0 + 1 > ny - 1 ? ny - 1 : j0 + 1);
            kz[0] = k0 < 0 ? 0 : (k0 > nz - 1 ? nz - 1 : k0);
            kz[1] = k0 + 1 < 0 ? 0 : (k0 + 1 > nz - 1 ? nz - 1 : k0 + 1);
        }
    }

    /* tx/ty/tz are already in [0,1) up to clamping duplicates. */
    tx = flow_clampf(tx, 0.0f, 1.0f);
    ty = flow_clampf(ty, 0.0f, 1.0f);
    tz = flow_clampf(tz, 0.0f, 1.0f);
    taps->lo = 1e30f;
    taps->hi = -1e30f;
    for (t = 0; t < 8; ++t) {
        int32_t x = ix[(t >> 0) & 1], y = jy[(t >> 1) & 1], z = kz[(t >> 2) & 1];
        float wx = ((t >> 0) & 1) ? tx : 1.0f - tx;
        float wy = ((t >> 1) & 1) ? ty : 1.0f - ty;
        float wz = ((t >> 2) & 1) ? tz : 1.0f - tz;
        size_t id;
        if (kind == FLOW_TAP_U) id = u_index(g, x, y, z);
        else if (kind == FLOW_TAP_V) id = v_index(g, x, y, z);
        else if (kind == FLOW_TAP_W) id = w_index(g, x, y, z);
        else {
            size_t c = c_index(g, x, y, z);
            id = g->solid[c] ? (size_t)g->ghost[c] : c;
        }
        taps->idx[t] = id;
        taps->w[t] = wx * wy * wz;
        if (field[id] < taps->lo) taps->lo = field[id];
        if (field[id] > taps->hi) taps->hi = field[id];
    }
}

static float flow_tap_value(const FlowTaps *taps, const float *field) {
    int t;
    float s = 0.0f;
    for (t = 0; t < 8; ++t) s += taps->w[t] * field[taps->idx[t]];
    return s;
}

static float flow_sample_u(const SageFlowGrid *g, const float pos[3]) {
    FlowTaps t;
    flow_tap_gather(g, FLOW_TAP_U, g->u, pos, &t);
    return flow_tap_value(&t, g->u);
}
static float flow_sample_v(const SageFlowGrid *g, const float pos[3]) {
    FlowTaps t;
    flow_tap_gather(g, FLOW_TAP_V, g->v, pos, &t);
    return flow_tap_value(&t, g->v);
}
static float flow_sample_w(const SageFlowGrid *g, const float pos[3]) {
    FlowTaps t;
    flow_tap_gather(g, FLOW_TAP_W, g->w, pos, &t);
    return flow_tap_value(&t, g->w);
}

static void flow_sample_velocity_field(const SageFlowGrid *g, const float pos[3], float out[3]) {
    out[0] = flow_sample_u(g, pos);
    out[1] = flow_sample_v(g, pos);
    out[2] = flow_sample_w(g, pos);
}

/* Backtrace with the configured integrator; returns the departure position. */
static void flow_backtrace(const SageFlowGrid *g, const float pos[3], float dt, float out[3]) {
    float vel[3], mid[3], vel_mid[3];
    if (g->cfg.advection == SAGE_FLOW_ADVECT_SEMI_LAGRANGIAN) {
        flow_sample_velocity_field(g, pos, vel);
        out[0] = pos[0] - dt * vel[0];
        out[1] = pos[1] - dt * vel[1];
        out[2] = pos[2] - dt * vel[2];
        return;
    }
    flow_sample_velocity_field(g, pos, vel);
    mid[0] = pos[0] - 0.5f * dt * vel[0];
    mid[1] = pos[1] - 0.5f * dt * vel[1];
    mid[2] = pos[2] - 0.5f * dt * vel[2];
    flow_sample_velocity_field(g, mid, vel_mid);
    out[0] = pos[0] - dt * vel_mid[0];
    out[1] = pos[1] - dt * vel_mid[1];
    out[2] = pos[2] - dt * vel_mid[2];
}

static void flow_forward(const SageFlowGrid *g, const float pos[3], float dt, float out[3]) {
    float vel[3], mid[3], vel_mid[3];
    flow_sample_velocity_field(g, pos, vel);
    mid[0] = pos[0] + 0.5f * dt * vel[0];
    mid[1] = pos[1] + 0.5f * dt * vel[1];
    mid[2] = pos[2] + 0.5f * dt * vel[2];
    flow_sample_velocity_field(g, mid, vel_mid);
    out[0] = pos[0] + dt * vel_mid[0];
    out[1] = pos[1] + dt * vel_mid[1];
    out[2] = pos[2] + dt * vel_mid[2];
}

/* ------------------------------------------------------------------ */
/* Advection                                                           */
/* ------------------------------------------------------------------ */
typedef enum { FLOW_FIELD_U = 0, FLOW_FIELD_V = 1, FLOW_FIELD_W = 2, FLOW_FIELD_CELL = 3 } FlowField;

static void flow_advect_field(SageFlowGrid *g, FlowField which, float *src, float *dst, float dt,
                              const float *solid_keep) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    int32_t i, j, k;
    float pos[3], back[3];
    FlowTapKind kind = which == FLOW_FIELD_U ? FLOW_TAP_U
                       : which == FLOW_FIELD_V ? FLOW_TAP_V
                       : which == FLOW_FIELD_W ? FLOW_TAP_W
                                               : FLOW_TAP_CELL;
    int32_t ni = which == FLOW_FIELD_U ? nx + 1 : nx;
    int32_t nj = which == FLOW_FIELD_V ? ny + 1 : ny;
    int32_t nk = which == FLOW_FIELD_W ? nz + 1 : nz;
    (void)solid_keep;

    for (k = 0; k < nk; ++k) {
        for (j = 0; j < nj; ++j) {
            for (i = 0; i < ni; ++i) {
                size_t id = which == FLOW_FIELD_U   ? u_index(g, i, j, k)
                            : which == FLOW_FIELD_V ? v_index(g, i, j, k)
                            : which == FLOW_FIELD_W ? w_index(g, i, j, k)
                                                    : c_index(g, i, j, k);
                if (which == FLOW_FIELD_U) {
                    pos[0] = (float)i * g->dx;
                    pos[1] = ((float)j + 0.5f) * g->dx;
                    pos[2] = ((float)k + 0.5f) * g->dx;
                } else if (which == FLOW_FIELD_V) {
                    pos[0] = ((float)i + 0.5f) * g->dx;
                    pos[1] = (float)j * g->dx;
                    pos[2] = ((float)k + 0.5f) * g->dx;
                } else if (which == FLOW_FIELD_W) {
                    pos[0] = ((float)i + 0.5f) * g->dx;
                    pos[1] = ((float)j + 0.5f) * g->dx;
                    pos[2] = (float)k * g->dx;
                } else {
                    pos[0] = ((float)i + 0.5f) * g->dx;
                    pos[1] = ((float)j + 0.5f) * g->dx;
                    pos[2] = ((float)k + 0.5f) * g->dx;
                }
                flow_backtrace(g, pos, dt, back);
                {
                    FlowTaps taps;
                    flow_tap_gather(g, kind, src, back, &taps);
                    dst[id] = flow_tap_value(&taps, src);
                }
            }
        }
    }
}

/* MacCormack corrector: dst currently holds the forward-advected field; src is
 * phi^n. For each target we re-trace and correct with the back-advection,
 * clamped to the source neighborhood bounds (taps of src at the departure). */
static void flow_advect_correct(SageFlowGrid *g, FlowField which, const float *src, float *dst,
                                float dt) {
    const int32_t per = flow_periodic(g);
    int32_t i, j, k;
    FlowTapKind kind = which == FLOW_FIELD_U ? FLOW_TAP_U
                       : which == FLOW_FIELD_V ? FLOW_TAP_V
                       : which == FLOW_FIELD_W ? FLOW_TAP_W
                                               : FLOW_TAP_CELL;
    int32_t ni = which == FLOW_FIELD_U ? (int32_t)g->nx + 1 : (int32_t)g->nx;
    int32_t nj = which == FLOW_FIELD_V ? (int32_t)g->ny + 1 : (int32_t)g->ny;
    int32_t nk = which == FLOW_FIELD_W ? (int32_t)g->nz + 1 : (int32_t)g->nz;
    (void)per;
    for (k = 0; k < nk; ++k) {
        for (j = 0; j < nj; ++j) {
            for (i = 0; i < ni; ++i) {
                size_t id = which == FLOW_FIELD_U   ? u_index(g, i, j, k)
                            : which == FLOW_FIELD_V ? v_index(g, i, j, k)
                            : which == FLOW_FIELD_W ? w_index(g, i, j, k)
                                                    : c_index(g, i, j, k);
                float pos[3], back[3], fwd[3];
                FlowTaps taps, back_taps;
                float v_hat, v_back, corrected;
                if (which == FLOW_FIELD_U) {
                    pos[0] = (float)i * g->dx;
                    pos[1] = ((float)j + 0.5f) * g->dx;
                    pos[2] = ((float)k + 0.5f) * g->dx;
                } else if (which == FLOW_FIELD_V) {
                    pos[0] = ((float)i + 0.5f) * g->dx;
                    pos[1] = (float)j * g->dx;
                    pos[2] = ((float)k + 0.5f) * g->dx;
                } else if (which == FLOW_FIELD_W) {
                    pos[0] = ((float)i + 0.5f) * g->dx;
                    pos[1] = ((float)j + 0.5f) * g->dx;
                    pos[2] = (float)k * g->dx;
                } else {
                    pos[0] = ((float)i + 0.5f) * g->dx;
                    pos[1] = ((float)j + 0.5f) * g->dx;
                    pos[2] = ((float)k + 0.5f) * g->dx;
                }
                flow_backtrace(g, pos, dt, back);
                flow_tap_gather(g, kind, src, back, &taps);
                v_hat = flow_tap_value(&taps, src);
                flow_forward(g, back, dt, fwd);
                flow_tap_gather(g, kind, dst, fwd, &back_taps);
                v_back = flow_tap_value(&back_taps, dst);
                corrected = dst[id] + 0.5f * (v_hat - v_back);
                if (corrected < taps.lo) corrected = taps.lo;
                if (corrected > taps.hi) corrected = taps.hi;
                dst[id] = corrected;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */
static float flow_open_velocity(uint8_t open, const float *coeff, size_t face,
                                float velocity) {
    return open && (!coeff || coeff[face] > 0.0f) ? velocity : 0.0f;
}

static float flow_div_cell(const SageFlowGrid *g, int32_t i, int32_t j, int32_t k) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    int32_t ip = i + 1, jp = j + 1, kp = k + 1;
    size_t ul, ur, vl, vr, wl, wr;
    const float *cu = g->pressure_portfolio_enabled ? g->pressure_solver.face_coeff_u : NULL;
    const float *cv = g->pressure_portfolio_enabled ? g->pressure_solver.face_coeff_v : NULL;
    const float *cw = g->pressure_portfolio_enabled ? g->pressure_solver.face_coeff_w : NULL;
    if (per) {
        ip = flow_wrap(ip, nx);
        jp = flow_wrap(jp, ny);
        kp = flow_wrap(kp, nz);
    }
    ul = u_index(g, i, j, k); ur = u_index(g, ip, j, k);
    vl = v_index(g, i, j, k); vr = v_index(g, i, jp, k);
    wl = w_index(g, i, j, k); wr = w_index(g, i, j, kp);
    return (flow_open_velocity(g->u_open[ur], cu, ur, g->u[ur]) -
            flow_open_velocity(g->u_open[ul], cu, ul, g->u[ul]) +
            flow_open_velocity(g->v_open[vr], cv, vr, g->v[vr]) -
            flow_open_velocity(g->v_open[vl], cv, vl, g->v[vl]) +
            flow_open_velocity(g->w_open[wr], cw, wr, g->w[wr]) -
            flow_open_velocity(g->w_open[wl], cw, wl, g->w[wl])) /
           g->dx;
}

static void flow_divergence_all(const SageFlowGrid *g, float *out) {
    int32_t i, j, k;
    for (k = 0; k < (int32_t)g->nz; ++k)
        for (j = 0; j < (int32_t)g->ny; ++j)
            for (i = 0; i < (int32_t)g->nx; ++i)
                out[c_index(g, i, j, k)] = flow_div_cell(g, i, j, k);
}

/* Neighbor index along one axis: wraps in periodic mode, clamps otherwise. */
static int32_t flow_nbr(int32_t v, int32_t lo, int32_t hi, int32_t per, int32_t dir) {
    int32_t n = v + dir;
    if (per) {
        int32_t len = hi - lo + 1;
        if (n < lo) n += len;
        else if (n > hi) n -= len;
        return n;
    }
    return n < lo ? lo : (n > hi ? hi : n);
}

static void flow_curl_all(const SageFlowGrid *g, float *out3) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    const float inv = 1.0f / (2.0f * g->dx);
    int32_t i, j, k;
    for (k = 0; k < nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i < nx; ++i) {
                /* Cell-centered curl with central differences; each face array
                 * clamps/wraps into its own extent (u: ny x nz cells, v: nx x nz,
                 * w: nx x ny). */
                int32_t jm = flow_nbr(j, 0, ny - 1, per, -1);
                int32_t jp = flow_nbr(j, 0, ny - 1, per, +1);
                int32_t im = flow_nbr(i, 0, nx - 1, per, -1);
                int32_t ip = flow_nbr(i, 0, nx - 1, per, +1);
                int32_t km = flow_nbr(k, 0, nz - 1, per, -1);
                int32_t kp = flow_nbr(k, 0, nz - 1, per, +1);
                float dw_dy = g->w[w_index(g, i, jp, k)] - g->w[w_index(g, i, jm, k)];
                float dv_dz = g->v[v_index(g, i, j, kp)] - g->v[v_index(g, i, j, km)];
                float du_dz = g->u[u_index(g, i, j, kp)] - g->u[u_index(g, i, j, km)];
                float dw_dx = g->w[w_index(g, ip, j, k)] - g->w[w_index(g, im, j, k)];
                float dv_dx = g->v[v_index(g, ip, j, k)] - g->v[v_index(g, im, j, k)];
                float du_dy = g->u[u_index(g, i, jp, k)] - g->u[u_index(g, i, jm, k)];
                size_t c = c_index(g, i, j, k) * 3u;
                out3[c + 0] = (dw_dy - dv_dz) * inv;
                out3[c + 1] = (du_dz - dw_dx) * inv;
                out3[c + 2] = (dv_dx - du_dy) * inv;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Pressure                                                            */
/* ------------------------------------------------------------------ */
static void flow_poisson_apply_internal(const SageFlowGrid *g, const float *p, float *out) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    const float inv_dx2 = 1.0f / (g->dx * g->dx);
    int32_t i, j, k;
    for (k = 0; k < nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i < nx; ++i) {
                size_t c = c_index(g, i, j, k);
                float sum = 0.0f;
                int32_t im = per ? flow_wrap(i - 1, nx) : i - 1;
                int32_t ip = per ? flow_wrap(i + 1, nx) : i + 1;
                int32_t jm = per ? flow_wrap(j - 1, ny) : j - 1;
                int32_t jp = per ? flow_wrap(j + 1, ny) : j + 1;
                int32_t km = per ? flow_wrap(k - 1, nz) : k - 1;
                int32_t kp = per ? flow_wrap(k + 1, nz) : k + 1;
                if (g->u_open[u_index(g, i, j, k)])
                    sum += (p[c_index(g, im, j, k)] - p[c]) * inv_dx2;
                if (g->u_open[u_index(g, i + 1, j, k)])
                    sum += (p[c_index(g, ip, j, k)] - p[c]) * inv_dx2;
                if (g->v_open[v_index(g, i, j, k)])
                    sum += (p[c_index(g, i, jm, k)] - p[c]) * inv_dx2;
                if (g->v_open[v_index(g, i, j + 1, k)])
                    sum += (p[c_index(g, i, jp, k)] - p[c]) * inv_dx2;
                if (g->w_open[w_index(g, i, j, k)])
                    sum += (p[c_index(g, i, j, km)] - p[c]) * inv_dx2;
                if (g->w_open[w_index(g, i, j, k + 1)])
                    sum += (p[c_index(g, i, j, kp)] - p[c]) * inv_dx2;
                out[c] = sum;
            }
        }
    }
}

static double flow_poisson_residual64(const SageFlowGrid *g, const double *p, const float *b) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    const double inv_dx2 = 1.0 / ((double)g->dx * (double)g->dx);
    size_t cells = (size_t)nx * ny * nz;
    double r2 = 0.0, b2 = 0.0, rsum = 0.0;
    int32_t i, j, k;
    for (k = 0; k < nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i < nx; ++i) {
                size_t cc = c_index(g, i, j, k);
                double sum = 0.0;
                double pc = p[cc];
                int32_t im = per ? flow_wrap(i - 1, nx) : i - 1;
                int32_t ip = per ? flow_wrap(i + 1, nx) : i + 1;
                int32_t jm = per ? flow_wrap(j - 1, ny) : j - 1;
                int32_t jp = per ? flow_wrap(j + 1, ny) : j + 1;
                int32_t km = per ? flow_wrap(k - 1, nz) : k - 1;
                int32_t kp = per ? flow_wrap(k + 1, nz) : k + 1;
                if (g->u_open[u_index(g, i, j, k)]) sum += p[c_index(g, im, j, k)] - pc;
                if (g->u_open[u_index(g, i + 1, j, k)]) sum += p[c_index(g, ip, j, k)] - pc;
                if (g->v_open[v_index(g, i, j, k)]) sum += p[c_index(g, i, jm, k)] - pc;
                if (g->v_open[v_index(g, i, j + 1, k)]) sum += p[c_index(g, i, jp, k)] - pc;
                if (g->w_open[w_index(g, i, j, k)]) sum += p[c_index(g, i, j, km)] - pc;
                if (g->w_open[w_index(g, i, j, k + 1)]) sum += p[c_index(g, i, j, kp)] - pc;
                {
                    double r = (double)b[cc] - sum * inv_dx2;
                    r2 += r * r;
                    rsum += r;
                }
                b2 += (double)b[cc] * (double)b[cc];
            }
        }
    }
    /* Closed Neumann systems are singular along the constant gauge: the
     * constant residual component is not reducible by any pressure. Report the
     * residual of the solvable subspace. */
    r2 -= rsum * rsum / (double)cells;
    if (r2 < 0.0) r2 = 0.0;
    return b2 > 1e-30 ? sqrt(r2 / b2) : 0.0;
}

/* Damped Jacobi (omega = 2/3) in double precision: float storage would floor
 * the relative residual near 1e-6 at the float fixed point of p. Undamped
 * Jacobi additionally leaves the checkerboard mode (eigenvalue -1 on any
 * bipartite grid) undamped. Warm-started from p's current float contents. */
static void flow_jacobi_solve(SageFlowGrid *g, const float *rhs_in, float scale, float *p,
                              uint32_t *out_iterations, float *out_residual,
                              int32_t *out_converged) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    const double dx2 = (double)g->dx * (double)g->dx;
    size_t cells = (size_t)nx * ny * nz, c;
    float *b = g->rhs;
    double *pa = g->p64, *pb = g->p64b;
    uint32_t it, cap = g->cfg.pressure_iterations;
    double mean = 0.0, bnorm = 0.0;
    int32_t i, j, k;
    double residual = 0.0;

    for (c = 0; c < cells; ++c) mean += (double)rhs_in[c];
    mean /= (double)cells;
    for (c = 0; c < cells; ++c) {
        b[c] = (float)(((double)rhs_in[c] - mean) * (double)scale);
        bnorm += (double)b[c] * (double)b[c];
    }
    if (bnorm <= 1e-30) {
        for (c = 0; c < cells; ++c) p[c] = 0.0f;
        *out_iterations = 0u;
        *out_residual = 0.0f;
        *out_converged = 1;
        return;
    }
    for (c = 0; c < cells; ++c) pa[c] = (double)p[c];
    *out_converged = 0;
    for (it = 1u; it <= cap; ++it) {
        for (k = 0; k < nz; ++k) {
            for (j = 0; j < ny; ++j) {
                for (i = 0; i < nx; ++i) {
                    size_t cc = c_index(g, i, j, k);
                    double sum = 0.0;
                    uint32_t n = g->open_count[cc];
                    int32_t im = per ? flow_wrap(i - 1, nx) : i - 1;
                    int32_t ip = per ? flow_wrap(i + 1, nx) : i + 1;
                    int32_t jm = per ? flow_wrap(j - 1, ny) : j - 1;
                    int32_t jp = per ? flow_wrap(j + 1, ny) : j + 1;
                    int32_t km = per ? flow_wrap(k - 1, nz) : k - 1;
                    int32_t kp = per ? flow_wrap(k + 1, nz) : k + 1;
                    if (n == 0u) {
                        pb[cc] = pa[cc];
                        continue;
                    }
                    if (g->u_open[u_index(g, i, j, k)]) sum += pa[c_index(g, im, j, k)];
                    if (g->u_open[u_index(g, i + 1, j, k)]) sum += pa[c_index(g, ip, j, k)];
                    if (g->v_open[v_index(g, i, j, k)]) sum += pa[c_index(g, i, jm, k)];
                    if (g->v_open[v_index(g, i, j + 1, k)]) sum += pa[c_index(g, i, jp, k)];
                    if (g->w_open[w_index(g, i, j, k)]) sum += pa[c_index(g, i, j, km)];
                    if (g->w_open[w_index(g, i, j, k + 1)]) sum += pa[c_index(g, i, j, kp)];
                    {
                        double pj = (sum - (double)b[cc] * dx2) / (double)n;
                        pb[cc] = pa[cc] + (2.0 / 3.0) * (pj - pa[cc]);
                    }
                }
            }
        }
        {
            double *t = pa;
            pa = pb;
            pb = t;
        }
        if (g->cfg.pressure_tolerance > 0.0f && (it % FLOW_RESIDUAL_CHECK) == 0u) {
            residual = flow_poisson_residual64(g, pa, b);
            if (residual <= (double)g->cfg.pressure_tolerance) {
                *out_iterations = it;
                *out_residual = (float)residual;
                *out_converged = 1;
                break;
            }
        }
    }
    if (!*out_converged) {
        residual = flow_poisson_residual64(g, pa, b);
        *out_iterations = cap;
        *out_residual = (float)residual;
        *out_converged =
            (g->cfg.pressure_tolerance > 0.0f && residual <= (double)g->cfg.pressure_tolerance) ? 1
                                                                                                 : 0;
    }
    /* Zero-mean gauge so the warm start cannot accumulate a constant. */
    mean = 0.0;
    for (c = 0; c < cells; ++c) mean += pa[c];
    mean /= (double)cells;
    for (c = 0; c < cells; ++c) p[c] = (float)(pa[c] - mean);
}

#include "sage_flow_pressure_m27.inl"

static void flow_pressure_solve(SageFlowGrid *g, float dt) {
    if (g->pressure_warm_invalid) {
        memset(g->pressure, 0, (size_t)g->nx * g->ny * g->nz * sizeof(float));
        g->pressure_warm_invalid = 0;
    }
    flow_jacobi_solve(g, g->divergence, 1.0f / dt, g->pressure, &g->last.pressure_iterations,
                      &g->last.pressure_residual, &g->last.pressure_converged);
}

static void flow_project_velocity(SageFlowGrid *g, float dt) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    const float inv_dx = 1.0f / g->dx;
    int32_t i, j, k;
    for (k = 0; k < nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i <= nx; ++i) {
                size_t id = u_index(g, i, j, k);
                if (!g->u_open[id]) continue;
                {
                    int32_t im = per ? flow_wrap(i - 1, nx) : i - 1;
                    int32_t ip = per ? flow_wrap(i, nx) : i; /* face i between cells i-1 and i */
                    float qr = g->pressure[c_index(g, ip, j, k)];
                    float ql = g->pressure[c_index(g, im, j, k)];
                    const float coeff = g->pressure_portfolio_enabled &&
                        g->pressure_solver.face_coeff_u ? g->pressure_solver.face_coeff_u[id] : 1.0f;
                    g->u[id] -= dt * coeff * (qr - ql) * inv_dx;
                }
            }
        }
    }
    for (k = 0; k < nz; ++k) {
        for (j = 0; j <= ny; ++j) {
            for (i = 0; i < nx; ++i) {
                size_t id = v_index(g, i, j, k);
                if (!g->v_open[id]) continue;
                {
                    int32_t jm = per ? flow_wrap(j - 1, ny) : j - 1;
                    int32_t jp = per ? flow_wrap(j, ny) : j;
                    float qr = g->pressure[c_index(g, i, jp, k)];
                    float ql = g->pressure[c_index(g, i, jm, k)];
                    const float coeff = g->pressure_portfolio_enabled &&
                        g->pressure_solver.face_coeff_v ? g->pressure_solver.face_coeff_v[id] : 1.0f;
                    g->v[id] -= dt * coeff * (qr - ql) * inv_dx;
                }
            }
        }
    }
    for (k = 0; k <= nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i < nx; ++i) {
                size_t id = w_index(g, i, j, k);
                if (!g->w_open[id]) continue;
                {
                    int32_t km = per ? flow_wrap(k - 1, nz) : k - 1;
                    int32_t kp = per ? flow_wrap(k, nz) : k;
                    float qr = g->pressure[c_index(g, i, j, kp)];
                    float ql = g->pressure[c_index(g, i, j, km)];
                    const float coeff = g->pressure_portfolio_enabled &&
                        g->pressure_solver.face_coeff_w ? g->pressure_solver.face_coeff_w[id] : 1.0f;
                    g->w[id] -= dt * coeff * (qr - ql) * inv_dx;
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Forces & viscosity                                                  */
/* ------------------------------------------------------------------ */
static void flow_apply_forces(SageFlowGrid *g, float dt) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const float beta = g->cfg.buoyancy_per_k;
    const float tamb = g->cfg.ambient_temperature_k;
    const float gx = g->cfg.gravity_m_s2[0], gy = g->cfg.gravity_m_s2[1],
                gz = g->cfg.gravity_m_s2[2];
    const float eps = g->cfg.vorticity_strength;
    int32_t i, j, k;

    if (gx != 0.0f || gy != 0.0f || gz != 0.0f) {
        for (k = 0; k < nz; ++k) {
            for (j = 0; j <= ny; ++j) {
                for (i = 0; i < nx; ++i) {
                    size_t id = v_index(g, i, j, k);
                    float t = 0.0f;
                    int32_t jm = j > 0 ? j - 1 : 0;
                    int32_t jp = j < (int32_t)g->ny ? j : (int32_t)g->ny - 1;
                    if (j == 0) t = g->temperature[c_index(g, i, 0, k)];
                    else if (j == (int32_t)g->ny) t = g->temperature[c_index(g, i, (int32_t)g->ny - 1, k)];
                    else t = 0.5f * (g->temperature[c_index(g, i, jm, k)] +
                                     g->temperature[c_index(g, i, jp, k)]);
                    /* Boussinesq: a = g * (1 - beta (T - T_ambient)). */
                    g->v[id] += dt * gy * (1.0f - beta * (t - tamb));
                }
            }
        }
        for (k = 0; k <= nz; ++k) {
            for (j = 0; j < ny; ++j) {
                for (i = 0; i < nx; ++i) g->w[w_index(g, i, j, k)] += dt * gz;
            }
        }
        for (k = 0; k < nz; ++k) {
            for (j = 0; j < ny; ++j) {
                for (i = 0; i <= nx; ++i) g->u[u_index(g, i, j, k)] += dt * gx;
            }
        }
    }

    if (eps > 0.0f) {
        /* Curl-based confinement (Fedkiw): f = eps * dx * (N x curl), with
         * N the normalized gradient of |curl|. Artistic term: strength 0 is
         * the physical baseline. */
        flow_curl_all(g, g->curl);
        for (k = 0; k < nz; ++k) {
            for (j = 0; j < ny; ++j) {
                for (i = 0; i < nx; ++i) {
                    int32_t im = i > 0 ? i - 1 : i, ip = i + 1 < nx ? i + 1 : i;
                    int32_t jm = j > 0 ? j - 1 : j, jp = j + 1 < ny ? j + 1 : j;
                    int32_t km = k > 0 ? k - 1 : k, kp = k + 1 < nz ? k + 1 : k;
                    float m0 = 0.0f, m1 = 0.0f;
                    float gx_, gy_, gz_, gl;
                    float w0, w1, w2;
                    size_t c0 = c_index(g, i, j, k);
                    size_t cm = c_index(g, im, j, k), cp = c_index(g, ip, j, k);
                    size_t cj0 = c_index(g, i, jm, k), cj1 = c_index(g, i, jp, k);
                    size_t ck0 = c_index(g, i, j, km), ck1 = c_index(g, i, j, kp);
                    m0 = sqrtf(g->curl[cm * 3] * g->curl[cm * 3] + g->curl[cm * 3 + 1] * g->curl[cm * 3 + 1] +
                               g->curl[cm * 3 + 2] * g->curl[cm * 3 + 2]);
                    m1 = sqrtf(g->curl[cp * 3] * g->curl[cp * 3] + g->curl[cp * 3 + 1] * g->curl[cp * 3 + 1] +
                               g->curl[cp * 3 + 2] * g->curl[cp * 3 + 2]);
                    gx_ = (m1 - m0) / (2.0f * g->dx);
                    m0 = sqrtf(g->curl[cj0 * 3] * g->curl[cj0 * 3] + g->curl[cj0 * 3 + 1] * g->curl[cj0 * 3 + 1] +
                               g->curl[cj0 * 3 + 2] * g->curl[cj0 * 3 + 2]);
                    m1 = sqrtf(g->curl[cj1 * 3] * g->curl[cj1 * 3] + g->curl[cj1 * 3 + 1] * g->curl[cj1 * 3 + 1] +
                               g->curl[cj1 * 3 + 2] * g->curl[cj1 * 3 + 2]);
                    gy_ = (m1 - m0) / (2.0f * g->dx);
                    m0 = sqrtf(g->curl[ck0 * 3] * g->curl[ck0 * 3] + g->curl[ck0 * 3 + 1] * g->curl[ck0 * 3 + 1] +
                               g->curl[ck0 * 3 + 2] * g->curl[ck0 * 3 + 2]);
                    m1 = sqrtf(g->curl[ck1 * 3] * g->curl[ck1 * 3] + g->curl[ck1 * 3 + 1] * g->curl[ck1 * 3 + 1] +
                               g->curl[ck1 * 3 + 2] * g->curl[ck1 * 3 + 2]);
                    gz_ = (m1 - m0) / (2.0f * g->dx);
                    gl = sqrtf(gx_ * gx_ + gy_ * gy_ + gz_ * gz_);
                    if (gl > 1e-12f) {
                        gx_ /= gl;
                        gy_ /= gl;
                        gz_ /= gl;
                    } else {
                        gx_ = gy_ = gz_ = 0.0f;
                    }
                    w0 = g->curl[c0 * 3];
                    w1 = g->curl[c0 * 3 + 1];
                    w2 = g->curl[c0 * 3 + 2];
                    g->confine[c0 * 3 + 0] = eps * g->dx * (gy_ * w2 - gz_ * w1);
                    g->confine[c0 * 3 + 1] = eps * g->dx * (gz_ * w0 - gx_ * w2);
                    g->confine[c0 * 3 + 2] = eps * g->dx * (gx_ * w1 - gy_ * w0);
                }
            }
        }
        for (k = 0; k < nz; ++k) {
            for (j = 0; j <= ny; ++j) {
                for (i = 0; i < nx; ++i) {
                    int32_t jm = j > 0 ? j - 1 : 0;
                    int32_t jp = j < (int32_t)ny ? j : (int32_t)ny - 1;
                    size_t id = v_index(g, i, j, k);
                    float f = 0.5f * (g->confine[c_index(g, i, jm, k) * 3 + 1] +
                                      g->confine[c_index(g, i, jp, k) * 3 + 1]);
                    g->v[id] += dt * f;
                }
            }
        }
        for (k = 0; k <= nz; ++k) {
            for (j = 0; j < ny; ++j) {
                for (i = 0; i < nx; ++i) {
                    int32_t km = k > 0 ? k - 1 : 0;
                    int32_t kp = k < (int32_t)nz ? k : (int32_t)nz - 1;
                    size_t id = w_index(g, i, j, k);
                    float f = 0.5f * (g->confine[c_index(g, i, j, km) * 3 + 2] +
                                      g->confine[c_index(g, i, j, kp) * 3 + 2]);
                    g->w[id] += dt * f;
                }
            }
        }
        for (k = 0; k < nz; ++k) {
            for (j = 0; j < ny; ++j) {
                for (i = 0; i <= nx; ++i) {
                    int32_t im = i > 0 ? i - 1 : 0;
                    int32_t ip = i < (int32_t)nx ? i : (int32_t)nx - 1;
                    size_t id = u_index(g, i, j, k);
                    float f = 0.5f * (g->confine[c_index(g, im, j, k) * 3 + 0] +
                                      g->confine[c_index(g, ip, j, k) * 3 + 0]);
                    g->u[id] += dt * f;
                }
            }
        }
    }
}

/* Explicit viscosity: du/dt = nu lap(u) on faces. Closed-face neighbors mirror
 * the center value (free-slip tangential), so only open faces diffuse. */
static void flow_viscosity(SageFlowGrid *g, float dt) {
    const int32_t nx = (int32_t)g->nx, ny = (int32_t)g->ny, nz = (int32_t)g->nz;
    const int32_t per = flow_periodic(g);
    const float nu = g->cfg.kinematic_viscosity_m2_s;
    const float c = nu * dt / (g->dx * g->dx);
    int32_t i, j, k;
    if (nu <= 0.0f) return;
    for (k = 0; k < nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i <= nx; ++i) {
                size_t id = u_index(g, i, j, k);
                float center, sum = 0.0f;
                int32_t im, ip, jm, jp, km, kp;
                if (!g->u_open[id]) continue;
                if (per && i == nx) continue; /* alias layer synced after the pass */
                center = g->u[id];
                im = per ? flow_nbr(i, 0, nx - 1, 1, -1) : i - 1;
                ip = per ? flow_nbr(i, 0, nx - 1, 1, +1) : i + 1;
                jm = flow_nbr(j, 0, ny - 1, per, -1);
                jp = flow_nbr(j, 0, ny - 1, per, +1);
                km = flow_nbr(k, 0, nz - 1, per, -1);
                kp = flow_nbr(k, 0, nz - 1, per, +1);
                sum += (i > 0 || per) && g->u_open[u_index(g, im, j, k)] ? g->u[u_index(g, im, j, k)]
                                                                          : center;
                sum += (i < nx || per) && g->u_open[u_index(g, ip, j, k)] ? g->u[u_index(g, ip, j, k)]
                                                                          : center;
                sum += g->u_open[u_index(g, i, jm, k)] ? g->u[u_index(g, i, jm, k)] : center;
                sum += g->u_open[u_index(g, i, jp, k)] ? g->u[u_index(g, i, jp, k)] : center;
                sum += g->u_open[u_index(g, i, j, km)] ? g->u[u_index(g, i, j, km)] : center;
                sum += g->u_open[u_index(g, i, j, kp)] ? g->u[u_index(g, i, j, kp)] : center;
                g->u2[id] = center + c * (sum - 6.0f * center);
            }
        }
    }
    for (k = 0; k < nz; ++k) {
        for (j = 0; j <= ny; ++j) {
            for (i = 0; i < nx; ++i) {
                size_t id = v_index(g, i, j, k);
                float center, sum = 0.0f;
                int32_t im, ip, jm, jp, km, kp;
                if (!g->v_open[id]) continue;
                if (per && j == ny) continue;
                center = g->v[id];
                im = flow_nbr(i, 0, nx - 1, per, -1);
                ip = flow_nbr(i, 0, nx - 1, per, +1);
                jm = per ? flow_nbr(j, 0, ny - 1, 1, -1) : j - 1;
                jp = per ? flow_nbr(j, 0, ny - 1, 1, +1) : j + 1;
                km = flow_nbr(k, 0, nz - 1, per, -1);
                kp = flow_nbr(k, 0, nz - 1, per, +1);
                sum += g->v_open[v_index(g, im, j, k)] ? g->v[v_index(g, im, j, k)] : center;
                sum += g->v_open[v_index(g, ip, j, k)] ? g->v[v_index(g, ip, j, k)] : center;
                sum += (j > 0 || per) && g->v_open[v_index(g, i, jm, k)] ? g->v[v_index(g, i, jm, k)]
                                                                          : center;
                sum += (j < ny || per) && g->v_open[v_index(g, i, jp, k)] ? g->v[v_index(g, i, jp, k)]
                                                                          : center;
                sum += g->v_open[v_index(g, i, j, km)] ? g->v[v_index(g, i, j, km)] : center;
                sum += g->v_open[v_index(g, i, j, kp)] ? g->v[v_index(g, i, j, kp)] : center;
                g->v2[id] = center + c * (sum - 6.0f * center);
            }
        }
    }
    for (k = 0; k <= nz; ++k) {
        for (j = 0; j < ny; ++j) {
            for (i = 0; i < nx; ++i) {
                size_t id = w_index(g, i, j, k);
                float center, sum = 0.0f;
                int32_t im, ip, jm, jp, km, kp;
                if (!g->w_open[id]) continue;
                if (per && k == nz) continue;
                center = g->w[id];
                im = flow_nbr(i, 0, nx - 1, per, -1);
                ip = flow_nbr(i, 0, nx - 1, per, +1);
                jm = flow_nbr(j, 0, ny - 1, per, -1);
                jp = flow_nbr(j, 0, ny - 1, per, +1);
                km = per ? flow_nbr(k, 0, nz - 1, 1, -1) : k - 1;
                kp = per ? flow_nbr(k, 0, nz - 1, 1, +1) : k + 1;
                sum += g->w_open[w_index(g, im, j, k)] ? g->w[w_index(g, im, j, k)] : center;
                sum += g->w_open[w_index(g, ip, j, k)] ? g->w[w_index(g, ip, j, k)] : center;
                sum += g->w_open[w_index(g, i, jm, k)] ? g->w[w_index(g, i, jm, k)] : center;
                sum += g->w_open[w_index(g, i, jp, k)] ? g->w[w_index(g, i, jp, k)] : center;
                sum += (k > 0 || per) && g->w_open[w_index(g, i, j, km)] ? g->w[w_index(g, i, j, km)]
                                                                          : center;
                sum += (k < nz || per) && g->w_open[w_index(g, i, j, kp)] ? g->w[w_index(g, i, j, kp)]
                                                                          : center;
                g->w2[id] = center + c * (sum - 6.0f * center);
            }
        }
    }
    {
        float *t;
        t = g->u; g->u = g->u2; g->u2 = t;
        t = g->v; g->v = g->v2; g->v2 = t;
        t = g->w; g->w = g->w2; g->w2 = t;
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
SageFlowConfig sage_flow_config_default(void) {
    SageFlowConfig c;
    memset(&c, 0, sizeof(c));
    c.dims[0] = 32u;
    c.dims[1] = 32u;
    c.dims[2] = 32u;
    c.cell_size_m = 0.1f;
    c.boundary = SAGE_FLOW_BOUNDARY_WALLS;
    c.advection = SAGE_FLOW_ADVECT_RK2;
    c.pressure_iterations = 400u;
    c.pressure_tolerance = 0.0f;
    c.density_kg_m3 = 1.2f;
    c.kinematic_viscosity_m2_s = 0.0f;
    c.gravity_m_s2[0] = 0.0f;
    c.gravity_m_s2[1] = -9.81f;
    c.gravity_m_s2[2] = 0.0f;
    c.buoyancy_per_k = 1.0f / 300.0f;
    c.ambient_temperature_k = 293.15f;
    c.cooling_per_second = 0.0f;
    c.vorticity_strength = 0.0f;
    return c;
}

SageResult sage_flow_config_validate(const SageFlowConfig *config, SageFlowConfig *out) {
    SageFlowConfig c;
    uint32_t ax;
    if (!config) return SAGE_ERR_ARGUMENT;
    c = *config;
    if (!(c.cell_size_m > 0.0f) || !isfinite(c.cell_size_m)) return SAGE_ERR_ARGUMENT;
    for (ax = 0; ax < 3u; ++ax) {
        if (c.dims[ax] == 0u || c.dims[ax] > SAGE_FLOW_MAX_DIM) return SAGE_ERR_LIMIT;
    }
    if (!(c.density_kg_m3 > 0.0f) || !isfinite(c.density_kg_m3)) return SAGE_ERR_ARGUMENT;
    if (!(c.kinematic_viscosity_m2_s >= 0.0f) || !isfinite(c.kinematic_viscosity_m2_s))
        return SAGE_ERR_ARGUMENT;
    if (!(c.pressure_tolerance >= 0.0f) || !isfinite(c.pressure_tolerance))
        return SAGE_ERR_ARGUMENT;
    if (c.pressure_iterations == 0u) c.pressure_iterations = 400u;
    if (c.pressure_iterations > 1000000u) return SAGE_ERR_LIMIT;
    if (!isfinite(c.ambient_temperature_k)) return SAGE_ERR_ARGUMENT;
    if (!isfinite(c.cooling_per_second) || c.cooling_per_second < 0.0f) return SAGE_ERR_ARGUMENT;
    if (!isfinite(c.vorticity_strength) || c.vorticity_strength < 0.0f) return SAGE_ERR_ARGUMENT;
    if (c.advection != SAGE_FLOW_ADVECT_SEMI_LAGRANGIAN && c.advection != SAGE_FLOW_ADVECT_RK2 &&
        c.advection != SAGE_FLOW_ADVECT_RK2_LIMITED)
        return SAGE_ERR_ARGUMENT;
    if (c.boundary != SAGE_FLOW_BOUNDARY_PERIODIC && c.boundary != SAGE_FLOW_BOUNDARY_WALLS)
        return SAGE_ERR_ARGUMENT;
    if (out) *out = c;
    return SAGE_OK;
}

SageFlowGrid *sage_flow_create(const SageFlowConfig *config, const SageAllocator *allocator) {
    SageFlowConfig c;
    SageFlowGrid *g;
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    size_t uc, vc, wc, cc, fc;
    uint32_t ax;
    if (sage_flow_config_validate(config, &c) != SAGE_OK) return NULL;
    for (ax = 0; ax < 3u; ++ax) {
        if (c.dims[ax] < 1u) return NULL;
    }
    g = (SageFlowGrid *)sage_calloc(&alloc, 1u, sizeof(*g));
    if (!g) return NULL;
    g->alloc = alloc;
    g->cfg = c;
    g->nx = c.dims[0];
    g->ny = c.dims[1];
    g->nz = c.dims[2];
    g->dx = c.cell_size_m;
    g->topology_epoch = 1u;
    g->pressure_solver = sage_flow_pressure_solver_default();
    uc = (size_t)(g->nx + 1u) * g->ny * g->nz;
    vc = (size_t)g->nx * (g->ny + 1u) * g->nz;
    wc = (size_t)g->nx * g->ny * (g->nz + 1u);
    cc = (size_t)g->nx * g->ny * g->nz;
    fc = uc + vc + wc;
    g->u = (float *)sage_calloc(&alloc, fc, sizeof(float));
    g->u2 = (float *)sage_calloc(&alloc, fc, sizeof(float));
    g->v = g->u + uc;
    g->v2 = g->u2 + uc;
    g->w = g->v + vc;
    g->w2 = g->v2 + vc;
    g->pressure = (float *)sage_calloc(&alloc, cc, sizeof(float));
    g->pressure2 = (float *)sage_calloc(&alloc, cc, sizeof(float));
    g->density = (float *)sage_calloc(&alloc, cc, sizeof(float));
    g->density2 = (float *)sage_calloc(&alloc, cc, sizeof(float));
    g->temperature = (float *)sage_calloc(&alloc, cc, sizeof(float));
    g->temperature2 = (float *)sage_calloc(&alloc, cc, sizeof(float));
    g->divergence = (float *)sage_calloc(&alloc, cc, sizeof(float));
    g->rhs = (float *)sage_calloc(&alloc, cc, sizeof(float));
    g->p64 = (double *)sage_calloc(&alloc, cc, sizeof(double));
    g->p64b = (double *)sage_calloc(&alloc, cc, sizeof(double));
    g->curl = (float *)sage_calloc(&alloc, cc * 3u, sizeof(float));
    g->confine = (float *)sage_calloc(&alloc, cc * 3u, sizeof(float));
    g->solid = (uint8_t *)sage_calloc(&alloc, cc, 1u);
    g->ghost = (uint32_t *)sage_calloc(&alloc, cc, sizeof(uint32_t));
    g->u_open = (uint8_t *)sage_calloc(&alloc, uc, 1u);
    g->v_open = (uint8_t *)sage_calloc(&alloc, vc, 1u);
    g->w_open = (uint8_t *)sage_calloc(&alloc, wc, 1u);
    g->open_count = (uint8_t *)sage_calloc(&alloc, cc, 1u);
    if (!g->u || !g->u2 || !g->pressure || !g->pressure2 || !g->density || !g->density2 ||
        !g->temperature || !g->temperature2 || !g->divergence || !g->rhs || !g->p64 ||
        !g->p64b || !g->curl || !g->confine || !g->solid || !g->ghost || !g->u_open ||
        !g->v_open || !g->w_open || !g->open_count) {
        sage_flow_destroy(g);
        return NULL;
    }
    {
        size_t i;
        for (i = 0; i < cc; ++i) g->temperature[i] = c.ambient_temperature_k;
    }
    g->masks_dirty = 1;
    flow_rebuild_masks(g);
    return g;
}

void sage_flow_destroy(SageFlowGrid *grid) {
    if (!grid) return;
    sage_free(&grid->alloc, grid->u);
    sage_free(&grid->alloc, grid->u2);
    sage_free(&grid->alloc, grid->pressure);
    sage_free(&grid->alloc, grid->pressure2);
    sage_free(&grid->alloc, grid->density);
    sage_free(&grid->alloc, grid->density2);
    sage_free(&grid->alloc, grid->temperature);
    sage_free(&grid->alloc, grid->temperature2);
    sage_free(&grid->alloc, grid->divergence);
    sage_free(&grid->alloc, grid->rhs);
    sage_free(&grid->alloc, grid->p64);
    sage_free(&grid->alloc, grid->p64b);
    sage_free(&grid->alloc, grid->curl);
    sage_free(&grid->alloc, grid->confine);
    sage_free(&grid->alloc, grid->solid);
    sage_free(&grid->alloc, grid->ghost);
    sage_free(&grid->alloc, grid->u_open);
    sage_free(&grid->alloc, grid->v_open);
    sage_free(&grid->alloc, grid->w_open);
    sage_free(&grid->alloc, grid->open_count);
    sage_free(&grid->alloc, grid);
}

SageResult sage_flow_view(SageFlowGrid *grid, SageFlowView *out_view) {
    if (!grid || !out_view) return SAGE_ERR_ARGUMENT;
    out_view->dims[0] = grid->nx;
    out_view->dims[1] = grid->ny;
    out_view->dims[2] = grid->nz;
    out_view->cell_size_m = grid->dx;
    out_view->u = grid->u;
    out_view->v = grid->v;
    out_view->w = grid->w;
    out_view->pressure = grid->pressure;
    out_view->density = grid->density;
    out_view->temperature = grid->temperature;
    out_view->solid = grid->solid;
    return SAGE_OK;
}

SageResult sage_flow_get_stats(const SageFlowGrid *grid, SageFlowStats *out_stats) {
    if (!grid || !out_stats) return SAGE_ERR_ARGUMENT;
    *out_stats = grid->last;
    return SAGE_OK;
}

SageResult sage_flow_set_solid_cell(SageFlowGrid *grid, uint32_t x, uint32_t y, uint32_t z,
                                    int32_t solid) {
    size_t c;
    if (!grid || x >= grid->nx || y >= grid->ny || z >= grid->nz) return SAGE_ERR_ARGUMENT;
    c = c_index(grid, (int32_t)x, (int32_t)y, (int32_t)z);
    if (grid->solid[c] == (solid ? 1u : 0u)) return SAGE_OK;
    grid->solid[c] = solid ? 1u : 0u;
    grid->temperature[c] = grid->cfg.ambient_temperature_k;
    grid->density[c] = 0.0f;
    grid->pressure_warm_invalid = 1;
    grid->topology_epoch++;
    grid->masks_dirty = 1;
    return SAGE_OK;
}

SageResult sage_flow_step(SageFlowGrid *grid, float dt_seconds) {
    SageFlowGrid *g = grid;
    size_t cells, c;
    int32_t i, j, k;
    float *tmp;
    double ke = 0.0, d2 = 0.0, dmax = 0.0;
    float vmax = 0.0f, cmax = 0.0f, tmax = -1e30f, tmin = 1e30f;
    if (!g) return SAGE_ERR_ARGUMENT;
    if (!isfinite(dt_seconds) || dt_seconds < 0.0f) return SAGE_ERR_ARGUMENT;
    cells = (size_t)g->nx * g->ny * g->nz;
    if (g->masks_dirty) flow_rebuild_masks(g);
    flow_enforce_boundaries(g);
    if (dt_seconds == 0.0f) return SAGE_OK;

    /* 1. transport (velocity is self-advected from the pre-step field). */
    flow_advect_field(g, FLOW_FIELD_U, g->u, g->u2, dt_seconds, NULL);
    flow_advect_field(g, FLOW_FIELD_V, g->v, g->v2, dt_seconds, NULL);
    flow_advect_field(g, FLOW_FIELD_W, g->w, g->w2, dt_seconds, NULL);
    flow_advect_field(g, FLOW_FIELD_CELL, g->density, g->density2, dt_seconds, NULL);
    flow_advect_field(g, FLOW_FIELD_CELL, g->temperature, g->temperature2, dt_seconds, NULL);
    if (g->cfg.advection == SAGE_FLOW_ADVECT_RK2_LIMITED) {
        flow_advect_correct(g, FLOW_FIELD_U, g->u, g->u2, dt_seconds);
        flow_advect_correct(g, FLOW_FIELD_V, g->v, g->v2, dt_seconds);
        flow_advect_correct(g, FLOW_FIELD_W, g->w, g->w2, dt_seconds);
        flow_advect_correct(g, FLOW_FIELD_CELL, g->density, g->density2, dt_seconds);
        flow_advect_correct(g, FLOW_FIELD_CELL, g->temperature, g->temperature2, dt_seconds);
    }
    tmp = g->u; g->u = g->u2; g->u2 = tmp;
    tmp = g->v; g->v = g->v2; g->v2 = tmp;
    tmp = g->w; g->w = g->w2; g->w2 = tmp;
    tmp = g->density; g->density = g->density2; g->density2 = tmp;
    tmp = g->temperature; g->temperature = g->temperature2; g->temperature2 = tmp;

    /* 2. forces, 3. viscosity, then re-enforce the closed faces. */
    flow_apply_forces(g, dt_seconds);
    flow_viscosity(g, dt_seconds);
    flow_enforce_boundaries(g);

    /* 4. divergence + pressure solve + correction. */
    flow_divergence_all(g, g->divergence);
    {
        double s = 0.0;
        for (c = 0; c < cells; ++c) s += (double)g->divergence[c] * (double)g->divergence[c];
        g->last.pre_projection_divergence_l2 = (float)sqrt(s / (double)cells);
    }
    if (g->pressure_portfolio_enabled) {
        SageFlowPressureSolveReport report;
        SageResult pressure_result;
        for (c = 0; c < cells; ++c) g->divergence[c] /= dt_seconds;
        pressure_result = sage_flow_pressure_solve_ex(g, g->divergence, g->pressure,
                                                      g->pressure, &g->pressure_solver,
                                                      &report);
        g->last.pressure_iterations = report.iterations;
        g->last.pressure_residual = report.residual;
        g->last.pressure_converged = report.converged;
        if (pressure_result != SAGE_OK) return pressure_result;
    } else {
        flow_pressure_solve(g, dt_seconds);
    }
    flow_project_velocity(g, dt_seconds);
    flow_enforce_boundaries(g);

    /* 5. cooling toward ambient. */
    if (g->cfg.cooling_per_second > 0.0f) {
        float decay = expf(-g->cfg.cooling_per_second * dt_seconds);
        for (c = 0; c < cells; ++c) {
            if (g->solid[c]) continue;
            g->temperature[c] =
                g->cfg.ambient_temperature_k +
                (g->temperature[c] - g->cfg.ambient_temperature_k) * decay;
        }
    }

    /* 6. diagnostics. */
    flow_divergence_all(g, g->divergence);
    for (c = 0; c < cells; ++c) {
        double d = (double)g->divergence[c];
        d2 += d * d;
        if (fabsf(g->divergence[c]) > dmax) dmax = fabsf(g->divergence[c]);
    }
    g->last.divergence_l2 = (float)sqrt(d2 / (double)cells);
    g->last.divergence_max = (float)dmax;
    for (k = 0; k < (int32_t)g->nz; ++k) {
        for (j = 0; j < (int32_t)g->ny; ++j) {
            for (i = 0; i < (int32_t)g->nx; ++i) {
                size_t cc = c_index(g, i, j, k);
                float vx, vy, vz;
                if (g->solid[cc]) continue;
                vx = 0.5f * (g->u[u_index(g, i, j, k)] + g->u[u_index(g, i + 1, j, k)]);
                vy = 0.5f * (g->v[v_index(g, i, j, k)] + g->v[v_index(g, i, j + 1, k)]);
                vz = 0.5f * (g->w[w_index(g, i, j, k)] + g->w[w_index(g, i, j, k + 1)]);
                ke += 0.5 * (double)g->cfg.density_kg_m3 *
                      ((double)vx * vx + (double)vy * vy + (double)vz * vz);
                {
                    float s = sqrtf(vx * vx + vy * vy + vz * vz);
                    if (s > vmax) vmax = s;
                }
                if (g->temperature[cc] > tmax) tmax = g->temperature[cc];
                if (g->temperature[cc] < tmin) tmin = g->temperature[cc];
            }
        }
    }
    g->last.kinetic_energy_j = (float)(ke * (double)(g->dx * g->dx * g->dx));
    g->last.max_speed_mps = vmax;
    flow_curl_all(g, g->curl);
    for (c = 0; c < cells; ++c) {
        float m = sqrtf(g->curl[c * 3] * g->curl[c * 3] + g->curl[c * 3 + 1] * g->curl[c * 3 + 1] +
                        g->curl[c * 3 + 2] * g->curl[c * 3 + 2]);
        if (m > cmax) cmax = m;
    }
    g->last.max_curl_per_s = cmax;
    g->last.max_temperature_k = tmax > -1e29f ? tmax : g->cfg.ambient_temperature_k;
    g->last.min_temperature_k = tmin < 1e29f ? tmin : g->cfg.ambient_temperature_k;
    g->steps++;
    g->last.steps = g->steps;
    return SAGE_OK;
}

SageResult sage_flow_sample_velocity(const SageFlowGrid *grid, const float position[3],
                                     float out_velocity[3]) {
    if (!grid || !position || !out_velocity) return SAGE_ERR_ARGUMENT;
    flow_sample_velocity_field(grid, position, out_velocity);
    return SAGE_OK;
}

SageResult sage_flow_divergence(const SageFlowGrid *grid, float *out_divergence) {
    if (!grid || !out_divergence) return SAGE_ERR_ARGUMENT;
    if (grid->masks_dirty) flow_rebuild_masks((SageFlowGrid *)grid);
    flow_divergence_all(grid, out_divergence);
    return SAGE_OK;
}

SageResult sage_flow_curl(const SageFlowGrid *grid, float *out_curl_xyz) {
    if (!grid || !out_curl_xyz) return SAGE_ERR_ARGUMENT;
    flow_curl_all(grid, out_curl_xyz);
    return SAGE_OK;
}

SageResult sage_flow_poisson_apply(const SageFlowGrid *grid, const float *pressure_in,
                                   float *out_ap) {
    if (!grid || !pressure_in || !out_ap) return SAGE_ERR_ARGUMENT;
    if (grid->masks_dirty) flow_rebuild_masks((SageFlowGrid *)grid);
    flow_poisson_apply_internal(grid, pressure_in, out_ap);
    return SAGE_OK;
}

SageResult sage_flow_pressure_solve(SageFlowGrid *grid, const float *rhs, const float *guess,
                                    float *out_pressure, SageFlowPressureReport *out_report) {
    SageFlowPressureReport report;
    size_t cells;
    if (!grid || !rhs || !out_pressure) return SAGE_ERR_ARGUMENT;
    cells = (size_t)grid->nx * grid->ny * grid->nz;
    if (guess && guess != out_pressure) memcpy(out_pressure, guess, cells * sizeof(float));
    else if (!guess) memset(out_pressure, 0, cells * sizeof(float));
    if (grid->masks_dirty) flow_rebuild_masks(grid);
    flow_jacobi_solve(grid, rhs, 1.0f, out_pressure, &report.iterations, &report.residual,
                      &report.converged);
    if (out_report) *out_report = report;
    return SAGE_OK;
}

SageResult sage_flow_trace_trajectory(SageFlowVelocityFn velocity_fn, void *context,
                                      const float start[3], float dt_seconds, uint32_t steps,
                                      uint32_t order, float out_position[3]) {
    float p[3], vel[3], mid[3], vel_mid[3];
    uint32_t s;
    if (!velocity_fn || !start || !out_position || !(dt_seconds > 0.0f) || !isfinite(dt_seconds))
        return SAGE_ERR_ARGUMENT;
    if (order != 1u && order != 2u) return SAGE_ERR_ARGUMENT;
    p[0] = start[0];
    p[1] = start[1];
    p[2] = start[2];
    for (s = 0; s < steps; ++s) {
        velocity_fn(context, p, vel);
        if (order == 1u) {
            p[0] += dt_seconds * vel[0];
            p[1] += dt_seconds * vel[1];
            p[2] += dt_seconds * vel[2];
        } else {
            mid[0] = p[0] + 0.5f * dt_seconds * vel[0];
            mid[1] = p[1] + 0.5f * dt_seconds * vel[1];
            mid[2] = p[2] + 0.5f * dt_seconds * vel[2];
            velocity_fn(context, mid, vel_mid);
            p[0] += dt_seconds * vel_mid[0];
            p[1] += dt_seconds * vel_mid[1];
            p[2] += dt_seconds * vel_mid[2];
        }
    }
    out_position[0] = p[0];
    out_position[1] = p[1];
    out_position[2] = p[2];
    return SAGE_OK;
}
