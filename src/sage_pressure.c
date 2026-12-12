/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M27 pressure solver portfolio. See include/sage/sage_pressure.h for the
 * operator, gauge, residual and backend contracts.
 *
 * Internally every backend solves the scaled positive semi-definite system
 *     L' p = b',   L' = -dx^2 A,   b' = -dx^2 rhs
 * over FLUID cells. L' is stored per grid level as a diagonal plus the
 * coupling to the +x/+y/+z neighbor (0 when the face is closed, the neighbor
 * is not an unknown, or the axis has a single cell). Off-diagonal entries are
 * -coupling. Vectors are double precision; non-unknown entries are kept 0.
 */
#include "sage/sage_pressure.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PS_RES_CHECK 8u            /* stationary methods: residual every N sweeps */
#define PS_NONE 0xFFFFFFFFu
#define PS_DIVERGE_GROWTH 1e6
#define PS_MIC_TAU 0.97
#define PS_MIC_SIGMA 0.25
#define PS_MG_MAX_LEVELS 16u
#define PS_MG_COARSEST_CELLS 512u
/* AUTO prefers VK_PCG_MG from here (when a device is given): measured on the
 * M4 Pro the GPU path is 1.6x slower at 32^3 and 2.5x faster at 64^3. */
#define PS_VK_AUTO_MIN_CELLS (1u << 17)
#define PS_PI 3.14159265358979323846

/* ------------------------------------------------------------------ */
/* Tracked allocation                                                  */
/* ------------------------------------------------------------------ */
typedef struct PsHeader {
    size_t size;
    size_t pad; /* keeps the payload 16-byte aligned */
} PsHeader;

typedef struct PLevel {
    uint32_t n[3];
    int32_t per[3];
    size_t cells;
    uint8_t *unk;   /* 1 = unknown */
    float *diag;    /* L' diagonal */
    float *cp[3];   /* coupling to the +axis neighbor */
    double *x, *b, *r; /* coarse-level vectors (unused on level 0) */
} PLevel;

typedef struct FftAxis {
    uint32_t n, m;
    int32_t bluestein;
    double *tw;    /* m/2 complex forward twiddles */
    uint32_t *rev; /* m bit-reversal permutation */
    double *chirp; /* n complex, Bluestein only */
    double *bf;    /* m complex FFT of the conjugate chirp, Bluestein only */
    double *buf;   /* m complex Bluestein work buffer */
    double *line;  /* n complex gathered line */
    double *eig;   /* n eigenvalues 2 - 2 cos(2 pi k / n) */
} FftAxis;

struct SagePressureSolver {
    SageAllocator alloc;
    SagePressureConfig cfg;
    size_t bytes, peak;

    /* Topology */
    int32_t have_topo;
    uint64_t hash;
    float dx;
    PLevel lv[PS_MG_MAX_LEVELS];
    uint32_t mg_levels; /* 0 until the hierarchy is built */
    uint32_t *island;   /* per cell, PS_NONE for non-unknowns */
    uint32_t islands, singular_islands;
    uint8_t *island_singular;
    uint32_t *island_count;
    double *island_sum;
    int32_t colors_independent;
    int32_t const_coeff;   /* every open face has the same coefficient */
    float coeff_value;
    int32_t has_solid, has_air;

    /* Lazily built, topology-dependent */
    int32_t omega_valid;
    float omega, jacobi_radius;
    double *mic;
    int32_t fft_valid;
    FftAxis fft[3];
    double *cbuf;
    double *mg_r0;

    /* Fine vectors */
    double *x, *b, *r, *z, *p, *q, *best;
    double bnorm;

    /* Vulkan backend (sage_pressure_vk.inl) */
    SageGpuDevice *vk_dev;
    SageGpuShader vk_shader;
    SageGpuPipeline vk_pipe;
    SageGpuBuffer vk_buf[3]; /* coefficients, vectors, reductions */
    int32_t vk_valid;        /* buffers match the current topology */
    uint64_t vk_bytes;
    float *vk_host;          /* fp32 staging, one level-0 vector */
    uint32_t vk_coef[PS_MG_MAX_LEVELS];
    uint32_t vk_lu[PS_MG_MAX_LEVELS], vk_lf[PS_MG_MAX_LEVELS], vk_lres[PS_MG_MAX_LEVELS];
    uint32_t vk_x, vk_r, vk_z, vk_p, vk_q;
};

static void ps_vk_release_buffers(SagePressureSolver *s);
static void ps_vk_release_all(SagePressureSolver *s);

static void *ps_alloc(SagePressureSolver *s, size_t bytes) {
    PsHeader *h;
    if (bytes == 0u) bytes = 1u;
    h = (PsHeader *)sage_alloc(&s->alloc, bytes + sizeof(PsHeader));
    if (!h) return NULL;
    h->size = bytes;
    s->bytes += bytes;
    if (s->bytes > s->peak) s->peak = s->bytes;
    return (void *)(h + 1);
}

static void *ps_calloc(SagePressureSolver *s, size_t bytes) {
    void *p = ps_alloc(s, bytes);
    if (p) memset(p, 0, bytes);
    return p;
}

static void ps_free(SagePressureSolver *s, void *ptr) {
    PsHeader *h;
    if (!ptr) return;
    h = ((PsHeader *)ptr) - 1;
    s->bytes -= h->size;
    sage_free(&s->alloc, h);
}

#define PS_FREE(s, ptr)        \
    do {                       \
        ps_free((s), (ptr));   \
        (ptr) = NULL;          \
    } while (0)

/* ------------------------------------------------------------------ */
/* Names / config                                                      */
/* ------------------------------------------------------------------ */
const char *sage_pressure_solver_name(SagePressureSolverKind kind) {
    switch (kind) {
    case SAGE_PRESSURE_SOLVER_AUTO: return "auto";
    case SAGE_PRESSURE_SOLVER_JACOBI: return "jacobi";
    case SAGE_PRESSURE_SOLVER_RBGS: return "rbgs";
    case SAGE_PRESSURE_SOLVER_SOR: return "sor";
    case SAGE_PRESSURE_SOLVER_FFT: return "fft";
    case SAGE_PRESSURE_SOLVER_CG: return "cg";
    case SAGE_PRESSURE_SOLVER_PCG_MIC0: return "pcg-mic0";
    case SAGE_PRESSURE_SOLVER_PCG_MG: return "pcg-mg";
    case SAGE_PRESSURE_SOLVER_VK_PCG_MG: return "vk-pcg-mg";
    default: return "unknown";
    }
}

const char *sage_pressure_status_name(SagePressureStatus status) {
    switch (status) {
    case SAGE_PRESSURE_CONVERGED: return "converged";
    case SAGE_PRESSURE_MAX_ITERATIONS: return "max-iterations";
    case SAGE_PRESSURE_STAGNATED: return "stagnated";
    case SAGE_PRESSURE_DIVERGED: return "diverged";
    case SAGE_PRESSURE_BREAKDOWN: return "breakdown";
    case SAGE_PRESSURE_REJECTED: return "rejected";
    default: return "unknown";
    }
}

SagePressureConfig sage_pressure_config_default(void) {
    SagePressureConfig c;
    memset(&c, 0, sizeof(c));
    c.solver = SAGE_PRESSURE_SOLVER_AUTO;
    c.max_iterations = 0u;
    c.tolerance = 1e-6f;
    c.sor_omega = 0.0f;
    c.stagnation_window = 0u;
    c.stagnation_min_reduction = 1e-3f;
    c.warm_start = 1;
    c.failure_policy = SAGE_PRESSURE_FAILURE_KEEP_BEST;
    c.mg_smooth_sweeps = 2u;
    c.mg_coarse_sweeps = 24u;
    return c;
}

SageResult sage_pressure_config_validate(const SagePressureConfig *config, SagePressureConfig *out) {
    SagePressureConfig c;
    if (!config) return SAGE_ERR_ARGUMENT;
    c = *config;
    if ((uint32_t)c.solver >= (uint32_t)SAGE_PRESSURE_SOLVER_COUNT) return SAGE_ERR_ARGUMENT;
    if (!isfinite(c.tolerance)) return SAGE_ERR_ARGUMENT;
    if (!isfinite(c.sor_omega) || c.sor_omega < 0.0f) return SAGE_ERR_ARGUMENT;
    if (c.sor_omega != 0.0f && !(c.sor_omega > 0.0f && c.sor_omega < 2.0f)) return SAGE_ERR_ARGUMENT;
    if (!isfinite(c.stagnation_min_reduction) || c.stagnation_min_reduction < 0.0f ||
        c.stagnation_min_reduction >= 1.0f)
        return SAGE_ERR_ARGUMENT;
    if ((uint32_t)c.failure_policy > (uint32_t)SAGE_PRESSURE_FAILURE_ZERO) return SAGE_ERR_ARGUMENT;
    if (c.stagnation_min_reduction == 0.0f) c.stagnation_min_reduction = 1e-3f;
    if (c.mg_smooth_sweeps == 0u) c.mg_smooth_sweeps = 2u;
    if (c.mg_coarse_sweeps == 0u) c.mg_coarse_sweeps = 24u;
    if (c.mg_smooth_sweeps > 64u || c.mg_coarse_sweeps > 4096u) return SAGE_ERR_ARGUMENT;
    if (c.solver == SAGE_PRESSURE_SOLVER_VK_PCG_MG && !c.gpu) return SAGE_ERR_ARGUMENT;
    if (out) *out = c;
    return SAGE_OK;
}

static uint32_t ps_default_max_iterations(SagePressureSolverKind k) {
    switch (k) {
    case SAGE_PRESSURE_SOLVER_JACOBI:
    case SAGE_PRESSURE_SOLVER_RBGS:
    case SAGE_PRESSURE_SOLVER_SOR: return 20000u;
    case SAGE_PRESSURE_SOLVER_FFT: return 1u;
    default: return 2000u;
    }
}

static uint32_t ps_default_window(SagePressureSolverKind k) {
    switch (k) {
    case SAGE_PRESSURE_SOLVER_JACOBI:
    case SAGE_PRESSURE_SOLVER_RBGS:
    case SAGE_PRESSURE_SOLVER_SOR: return 1024u;
    default: return 64u;
    }
}

/* ------------------------------------------------------------------ */
/* Problem helpers                                                     */
/* ------------------------------------------------------------------ */
static size_t ps_face_index(const SagePressureProblem *pb, int axis, uint32_t i, uint32_t j,
                            uint32_t k) {
    const size_t nx = pb->dims[0], ny = pb->dims[1];
    if (axis == 0) return (size_t)i + (nx + 1u) * ((size_t)j + ny * (size_t)k);
    if (axis == 1) return (size_t)i + nx * ((size_t)j + (ny + 1u) * (size_t)k);
    return (size_t)i + nx * ((size_t)j + ny * (size_t)k);
}

/* Coefficient of the face on the -axis side of cell (i,j,k); on a periodic
 * axis the face at index 0 is the seam. */
static float ps_face_beta(const SagePressureProblem *pb, int axis, uint32_t i, uint32_t j,
                          uint32_t k) {
    if (!pb->face_coeff[axis]) return 1.0f;
    return pb->face_coeff[axis][ps_face_index(pb, axis, i, j, k)];
}

static uint8_t ps_type(const SagePressureProblem *pb, size_t c) {
    return pb->cell_type ? pb->cell_type[c] : (uint8_t)SAGE_PRESSURE_CELL_FLUID;
}

SageResult sage_pressure_problem_validate(const SagePressureProblem *pb) {
    size_t cells, c, faces;
    int a;
    if (!pb) return SAGE_ERR_ARGUMENT;
    for (a = 0; a < 3; ++a) {
        if (pb->dims[a] == 0u || pb->dims[a] > SAGE_PRESSURE_MAX_DIM) return SAGE_ERR_ARGUMENT;
        if ((uint32_t)pb->boundary[a] > (uint32_t)SAGE_PRESSURE_BOUNDARY_PERIODIC)
            return SAGE_ERR_ARGUMENT;
    }
    cells = (size_t)pb->dims[0] * pb->dims[1] * pb->dims[2];
    if (cells > (size_t)SAGE_PRESSURE_MAX_CELLS) return SAGE_ERR_LIMIT;
    if (!(pb->cell_size_m > 0.0f) || !isfinite(pb->cell_size_m)) return SAGE_ERR_ARGUMENT;
    if (pb->cell_type) {
        for (c = 0; c < cells; ++c)
            if (pb->cell_type[c] > (uint8_t)SAGE_PRESSURE_CELL_AIR) return SAGE_ERR_ARGUMENT;
    }
    for (a = 0; a < 3; ++a) {
        if (!pb->face_coeff[a]) continue;
        faces = (size_t)(pb->dims[0] + (a == 0)) * (pb->dims[1] + (a == 1)) * (pb->dims[2] + (a == 2));
        for (c = 0; c < faces; ++c) {
            float v = pb->face_coeff[a][c];
            if (!isfinite(v) || v < 0.0f) return SAGE_ERR_ARGUMENT;
        }
    }
    return SAGE_OK;
}

SageResult sage_pressure_apply(const SagePressureProblem *pb, const float *p, float *out) {
    uint32_t i, j, k;
    const uint32_t n[3] = {pb ? pb->dims[0] : 0u, pb ? pb->dims[1] : 0u, pb ? pb->dims[2] : 0u};
    double inv_dx2;
    SageResult rc;
    if (!pb || !p || !out) return SAGE_ERR_ARGUMENT;
    rc = sage_pressure_problem_validate(pb);
    if (rc != SAGE_OK) return rc;
    inv_dx2 = 1.0 / ((double)pb->cell_size_m * (double)pb->cell_size_m);
    for (k = 0; k < n[2]; ++k) {
        for (j = 0; j < n[1]; ++j) {
            for (i = 0; i < n[0]; ++i) {
                const uint32_t idx[3] = {i, j, k};
                size_t c = (size_t)i + (size_t)n[0] * ((size_t)j + (size_t)n[1] * k);
                double pc, sum = 0.0;
                int a, side;
                if (ps_type(pb, c) != SAGE_PRESSURE_CELL_FLUID) {
                    out[c] = 0.0f;
                    continue;
                }
                pc = (double)p[c];
                for (a = 0; a < 3; ++a) {
                    if (n[a] < 2u) continue;
                    for (side = 0; side < 2; ++side) {
                        uint32_t nb[3] = {i, j, k};
                        uint32_t fi[3] = {i, j, k};
                        int32_t ok = 1;
                        size_t cn;
                        uint8_t t;
                        float beta;
                        if (side == 0) { /* -axis */
                            if (idx[a] > 0u) nb[a] = idx[a] - 1u;
                            else if (pb->boundary[a] == SAGE_PRESSURE_BOUNDARY_PERIODIC) nb[a] = n[a] - 1u;
                            else ok = 0;
                            fi[a] = idx[a];
                        } else { /* +axis */
                            if (idx[a] + 1u < n[a]) {
                                nb[a] = idx[a] + 1u;
                                fi[a] = idx[a] + 1u;
                            } else if (pb->boundary[a] == SAGE_PRESSURE_BOUNDARY_PERIODIC) {
                                nb[a] = 0u;
                                fi[a] = 0u;
                            } else {
                                ok = 0;
                            }
                        }
                        if (!ok) continue;
                        beta = ps_face_beta(pb, a, fi[0], fi[1], fi[2]);
                        if (!(beta > 0.0f)) continue;
                        cn = (size_t)nb[0] + (size_t)n[0] * ((size_t)nb[1] + (size_t)n[1] * nb[2]);
                        t = ps_type(pb, cn);
                        if (t == SAGE_PRESSURE_CELL_FLUID) sum += (double)beta * ((double)p[cn] - pc);
                        else if (t == SAGE_PRESSURE_CELL_AIR) sum += (double)beta * (0.0 - pc);
                    }
                }
                out[c] = (float)(sum * inv_dx2);
            }
        }
    }
    return SAGE_OK;
}

static int32_t ps_fft_eligible(const SagePressureProblem *pb, SagePressureReject *reason,
                               float *out_beta) {
    size_t cells = (size_t)pb->dims[0] * pb->dims[1] * pb->dims[2], c;
    int a;
    float beta0 = -1.0f;
    for (a = 0; a < 3; ++a) {
        if (pb->dims[a] > 1u && pb->boundary[a] != SAGE_PRESSURE_BOUNDARY_PERIODIC) {
            *reason = SAGE_PRESSURE_REJECT_NOT_PERIODIC;
            return 0;
        }
    }
    if (pb->cell_type) {
        int32_t solid = 0, air = 0;
        for (c = 0; c < cells; ++c) {
            if (pb->cell_type[c] == SAGE_PRESSURE_CELL_SOLID) solid = 1;
            else if (pb->cell_type[c] == SAGE_PRESSURE_CELL_AIR) air = 1;
        }
        if (solid) {
            *reason = SAGE_PRESSURE_REJECT_OBSTACLES;
            return 0;
        }
        if (air) {
            *reason = SAGE_PRESSURE_REJECT_DIRICHLET;
            return 0;
        }
    }
    for (a = 0; a < 3; ++a) {
        uint32_t i, j, k;
        if (pb->dims[a] < 2u) continue;
        if (!pb->face_coeff[a]) {
            if (beta0 < 0.0f) beta0 = 1.0f;
            else if (beta0 != 1.0f) goto variable;
            continue;
        }
        /* Periodic axis: face indices 0..n-1 are the distinct faces. */
        for (k = 0; k < pb->dims[2]; ++k)
            for (j = 0; j < pb->dims[1]; ++j)
                for (i = 0; i < pb->dims[0]; ++i) {
                    float v = ps_face_beta(pb, a, i, j, k);
                    if (beta0 < 0.0f) beta0 = v;
                    else if (v != beta0) goto variable;
                }
    }
    if (out_beta) *out_beta = beta0 < 0.0f ? 1.0f : beta0;
    *reason = SAGE_PRESSURE_REJECT_NONE;
    return 1;
variable:
    *reason = SAGE_PRESSURE_REJECT_VARIABLE_COEFFICIENT;
    return 0;
}

int32_t sage_pressure_supports(SagePressureSolverKind kind, const SagePressureProblem *problem,
                               SagePressureReject *out_reason) {
    SagePressureReject reason = SAGE_PRESSURE_REJECT_NONE;
    int32_t ok = 1;
    if (!problem || sage_pressure_problem_validate(problem) != SAGE_OK) {
        if (out_reason) *out_reason = SAGE_PRESSURE_REJECT_NONE;
        return 0;
    }
    if (kind == SAGE_PRESSURE_SOLVER_FFT) ok = ps_fft_eligible(problem, &reason, NULL);
    else if ((uint32_t)kind >= (uint32_t)SAGE_PRESSURE_SOLVER_COUNT) ok = 0;
    if (out_reason) *out_reason = reason;
    return ok;
}

/* ------------------------------------------------------------------ */
/* Level operator                                                      */
/* ------------------------------------------------------------------ */
static double lv_nbr(const PLevel *L, const double *x, size_t c, uint32_t i, uint32_t j,
                     uint32_t k) {
    const uint32_t n0 = L->n[0], n1 = L->n[1], n2 = L->n[2];
    const size_t s1 = n0, s2 = (size_t)n0 * n1;
    double s = 0.0;
    if (n0 > 1u) {
        if (i + 1u < n0) s += (double)L->cp[0][c] * x[c + 1u];
        else if (L->per[0]) s += (double)L->cp[0][c] * x[c + 1u - n0];
        if (i > 0u) s += (double)L->cp[0][c - 1u] * x[c - 1u];
        else if (L->per[0]) s += (double)L->cp[0][c + n0 - 1u] * x[c + n0 - 1u];
    }
    if (n1 > 1u) {
        if (j + 1u < n1) s += (double)L->cp[1][c] * x[c + s1];
        else if (L->per[1]) s += (double)L->cp[1][c] * x[c + s1 - s2];
        if (j > 0u) s += (double)L->cp[1][c - s1] * x[c - s1];
        else if (L->per[1]) s += (double)L->cp[1][c + s2 - s1] * x[c + s2 - s1];
    }
    if (n2 > 1u) {
        const size_t s3 = s2 * n2;
        if (k + 1u < n2) s += (double)L->cp[2][c] * x[c + s2];
        else if (L->per[2]) s += (double)L->cp[2][c] * x[c + s2 - s3];
        if (k > 0u) s += (double)L->cp[2][c - s2] * x[c - s2];
        else if (L->per[2]) s += (double)L->cp[2][c + s3 - s2] * x[c + s3 - s2];
    }
    return s;
}

static void lv_apply(const PLevel *L, const double *x, double *y) {
    uint32_t i, j, k;
    size_t c = 0;
    for (k = 0; k < L->n[2]; ++k)
        for (j = 0; j < L->n[1]; ++j)
            for (i = 0; i < L->n[0]; ++i, ++c)
                y[c] = L->unk[c] ? (double)L->diag[c] * x[c] - lv_nbr(L, x, c, i, j, k) : 0.0;
}

/* r = b - A x */
static void lv_residual(const PLevel *L, const double *b, const double *x, double *r) {
    uint32_t i, j, k;
    size_t c = 0;
    for (k = 0; k < L->n[2]; ++k)
        for (j = 0; j < L->n[1]; ++j)
            for (i = 0; i < L->n[0]; ++i, ++c)
                r[c] = L->unk[c] ? b[c] - ((double)L->diag[c] * x[c] - lv_nbr(L, x, c, i, j, k))
                                 : 0.0;
}

/* One color of red-black relaxation (omega = 1 is Gauss-Seidel), visiting
 * cells in forward or reverse index order so a reverse sweep is the exact
 * adjoint of a forward sweep even when colors are not independent. */
static void lv_color_sweep(const PLevel *L, const double *b, double *x, uint32_t color,
                           int32_t reverse, double omega) {
    const uint32_t n0 = L->n[0], n1 = L->n[1], n2 = L->n[2];
    int64_t kk, jj, ii;
    if (!reverse) {
        for (kk = 0; kk < (int64_t)n2; ++kk)
            for (jj = 0; jj < (int64_t)n1; ++jj) {
                uint32_t i0 = (color ^ (uint32_t)((jj + kk) & 1)) & 1u;
                size_t row = (size_t)n0 * ((size_t)jj + (size_t)n1 * (size_t)kk);
                for (ii = i0; ii < (int64_t)n0; ii += 2) {
                    size_t c = row + (size_t)ii;
                    double d, gs;
                    if (!L->unk[c]) continue;
                    d = (double)L->diag[c];
                    if (d <= 0.0) continue;
                    gs = (b[c] + lv_nbr(L, x, c, (uint32_t)ii, (uint32_t)jj, (uint32_t)kk)) / d;
                    x[c] = omega == 1.0 ? gs : x[c] + omega * (gs - x[c]);
                }
            }
    } else {
        for (kk = (int64_t)n2 - 1; kk >= 0; --kk)
            for (jj = (int64_t)n1 - 1; jj >= 0; --jj) {
                uint32_t i0 = (color ^ (uint32_t)((jj + kk) & 1)) & 1u;
                size_t row = (size_t)n0 * ((size_t)jj + (size_t)n1 * (size_t)kk);
                int64_t last = (int64_t)n0 - 1;
                if (((last - (int64_t)i0) & 1) != 0) last -= 1;
                for (ii = last; ii >= (int64_t)i0; ii -= 2) {
                    size_t c = row + (size_t)ii;
                    double d, gs;
                    if (!L->unk[c]) continue;
                    d = (double)L->diag[c];
                    if (d <= 0.0) continue;
                    gs = (b[c] + lv_nbr(L, x, c, (uint32_t)ii, (uint32_t)jj, (uint32_t)kk)) / d;
                    x[c] = omega == 1.0 ? gs : x[c] + omega * (gs - x[c]);
                }
            }
    }
}

static void lv_sweep_forward(const PLevel *L, const double *b, double *x, double omega) {
    lv_color_sweep(L, b, x, 0u, 0, omega);
    lv_color_sweep(L, b, x, 1u, 0, omega);
}

static void lv_sweep_backward(const PLevel *L, const double *b, double *x, double omega) {
    lv_color_sweep(L, b, x, 1u, 1, omega);
    lv_color_sweep(L, b, x, 0u, 1, omega);
}

static void lv_free(SagePressureSolver *s, PLevel *L) {
    int a;
    PS_FREE(s, L->unk);
    PS_FREE(s, L->diag);
    for (a = 0; a < 3; ++a) PS_FREE(s, L->cp[a]);
    PS_FREE(s, L->x);
    PS_FREE(s, L->b);
    PS_FREE(s, L->r);
    memset(L, 0, sizeof(*L));
}

static int32_t lv_alloc(SagePressureSolver *s, PLevel *L) {
    int a;
    L->unk = (uint8_t *)ps_calloc(s, L->cells);
    L->diag = (float *)ps_calloc(s, L->cells * sizeof(float));
    if (!L->unk || !L->diag) return 0;
    for (a = 0; a < 3; ++a) {
        L->cp[a] = (float *)ps_calloc(s, L->cells * sizeof(float));
        if (!L->cp[a]) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Topology                                                            */
/* ------------------------------------------------------------------ */
static uint64_t ps_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h *= 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 33);
}

static uint64_t ps_hash_bytes(uint64_t h, const void *data, size_t bytes) {
    const uint8_t *p = (const uint8_t *)data;
    while (bytes >= 8u) {
        uint64_t v;
        memcpy(&v, p, 8u);
        h = ps_mix(h, v);
        p += 8;
        bytes -= 8u;
    }
    if (bytes) {
        uint64_t v = 0;
        memcpy(&v, p, bytes);
        h = ps_mix(h, v ^ ((uint64_t)bytes << 56));
    }
    return h;
}

static uint64_t ps_problem_hash(const SagePressureProblem *pb) {
    uint64_t h = 0x5A6E5052455353ull; /* "ZnPRESS" */
    size_t cells = (size_t)pb->dims[0] * pb->dims[1] * pb->dims[2];
    int a;
    uint32_t dx_bits;
    for (a = 0; a < 3; ++a) {
        h = ps_mix(h, pb->dims[a]);
        h = ps_mix(h, (uint64_t)pb->boundary[a]);
    }
    memcpy(&dx_bits, &pb->cell_size_m, 4u);
    h = ps_mix(h, dx_bits);
    if (pb->cell_type) h = ps_hash_bytes(ps_mix(h, 1u), pb->cell_type, cells);
    else h = ps_mix(h, 2u);
    for (a = 0; a < 3; ++a) {
        if (pb->face_coeff[a]) {
            size_t faces =
                (size_t)(pb->dims[0] + (a == 0)) * (pb->dims[1] + (a == 1)) * (pb->dims[2] + (a == 2));
            h = ps_hash_bytes(ps_mix(h, 3u + (uint64_t)a), pb->face_coeff[a], faces * sizeof(float));
        } else {
            h = ps_mix(h, 7u + (uint64_t)a);
        }
    }
    return h;
}

static void ps_fft_free(SagePressureSolver *s) {
    int a;
    for (a = 0; a < 3; ++a) {
        FftAxis *f = &s->fft[a];
        PS_FREE(s, f->tw);
        PS_FREE(s, f->rev);
        PS_FREE(s, f->chirp);
        PS_FREE(s, f->bf);
        PS_FREE(s, f->buf);
        PS_FREE(s, f->line);
        PS_FREE(s, f->eig);
        memset(f, 0, sizeof(*f));
    }
    PS_FREE(s, s->cbuf);
    s->fft_valid = 0;
}

static void ps_mg_free(SagePressureSolver *s) {
    uint32_t l;
    for (l = 1u; l < PS_MG_MAX_LEVELS; ++l) lv_free(s, &s->lv[l]);
    PS_FREE(s, s->mg_r0);
    s->mg_levels = 0u;
}

static void ps_topology_free(SagePressureSolver *s) {
    ps_vk_release_buffers(s);
    ps_mg_free(s);
    ps_fft_free(s);
    lv_free(s, &s->lv[0]);
    PS_FREE(s, s->island);
    PS_FREE(s, s->island_singular);
    PS_FREE(s, s->island_count);
    PS_FREE(s, s->island_sum);
    PS_FREE(s, s->mic);
    PS_FREE(s, s->x);
    PS_FREE(s, s->b);
    PS_FREE(s, s->r);
    PS_FREE(s, s->z);
    PS_FREE(s, s->p);
    PS_FREE(s, s->q);
    PS_FREE(s, s->best);
    s->omega_valid = 0;
    s->have_topo = 0;
    s->islands = s->singular_islands = 0u;
}

static SageResult ps_topology_build(SagePressureSolver *s, const SagePressureProblem *pb,
                                    uint64_t hash) {
    PLevel *L = &s->lv[0];
    const uint32_t n0 = pb->dims[0], n1 = pb->dims[1], n2 = pb->dims[2];
    uint32_t i, j, k, isl;
    size_t c, cells = (size_t)n0 * n1 * n2;
    uint8_t *air = NULL;
    uint32_t *queue = NULL;
    int a;
    float beta0 = -1.0f;

    ps_topology_free(s);
    L->n[0] = n0;
    L->n[1] = n1;
    L->n[2] = n2;
    for (a = 0; a < 3; ++a) L->per[a] = pb->boundary[a] == SAGE_PRESSURE_BOUNDARY_PERIODIC;
    L->cells = cells;
    if (!lv_alloc(s, L)) goto nomem;
    air = (uint8_t *)ps_calloc(s, cells);
    s->island = (uint32_t *)ps_alloc(s, cells * sizeof(uint32_t));
    queue = (uint32_t *)ps_alloc(s, cells * sizeof(uint32_t));
    if (!air || !s->island || !queue) goto nomem;
    s->has_solid = s->has_air = 0;
    s->const_coeff = 1;

    for (c = 0; c < cells; ++c) {
        uint8_t t = ps_type(pb, c);
        L->unk[c] = (uint8_t)(t == SAGE_PRESSURE_CELL_FLUID);
        if (t == SAGE_PRESSURE_CELL_SOLID) s->has_solid = 1;
        if (t == SAGE_PRESSURE_CELL_AIR) s->has_air = 1;
    }
    /* Every +axis face pair (c, nb). */
    c = 0;
    for (k = 0; k < n2; ++k)
        for (j = 0; j < n1; ++j)
            for (i = 0; i < n0; ++i, ++c) {
                const uint32_t idx[3] = {i, j, k};
                for (a = 0; a < 3; ++a) {
                    uint32_t fi[3] = {i, j, k};
                    size_t nb;
                    uint8_t tc, tn;
                    float beta;
                    if (L->n[a] < 2u) continue;
                    if (idx[a] + 1u < L->n[a]) {
                        fi[a] = idx[a] + 1u;
                        nb = c + (a == 0 ? 1u : (a == 1 ? (size_t)n0 : (size_t)n0 * n1));
                    } else if (L->per[a]) {
                        fi[a] = 0u;
                        nb = c - (size_t)(L->n[a] - 1u) *
                                     (a == 0 ? 1u : (a == 1 ? (size_t)n0 : (size_t)n0 * n1));
                    } else {
                        continue;
                    }
                    beta = ps_face_beta(pb, a, fi[0], fi[1], fi[2]);
                    tc = ps_type(pb, c);
                    tn = ps_type(pb, nb);
                    if (tc == SAGE_PRESSURE_CELL_FLUID && tn == SAGE_PRESSURE_CELL_FLUID) {
                        if (beta0 < 0.0f) beta0 = beta;
                        else if (beta != beta0) s->const_coeff = 0;
                        if (beta > 0.0f) {
                            L->cp[a][c] = beta;
                            L->diag[c] += beta;
                            L->diag[nb] += beta;
                        }
                    } else if (tc == SAGE_PRESSURE_CELL_FLUID && tn == SAGE_PRESSURE_CELL_AIR) {
                        if (beta > 0.0f) {
                            L->diag[c] += beta;
                            air[c] = 1u;
                        }
                    } else if (tn == SAGE_PRESSURE_CELL_FLUID && tc == SAGE_PRESSURE_CELL_AIR) {
                        if (beta > 0.0f) {
                            L->diag[nb] += beta;
                            air[nb] = 1u;
                        }
                    }
                }
            }
    s->coeff_value = beta0 < 0.0f ? 1.0f : beta0;

    /* Islands: BFS over unknowns through open couplings. */
    for (c = 0; c < cells; ++c) s->island[c] = PS_NONE;
    isl = 0u;
    for (c = 0; c < cells; ++c) {
        size_t head = 0u, tail = 0u;
        if (!L->unk[c] || s->island[c] != PS_NONE) continue;
        s->island[c] = isl;
        queue[tail++] = (uint32_t)c;
        while (head < tail) {
            size_t cc = queue[head++];
            uint32_t ci = (uint32_t)(cc % n0), cj = (uint32_t)((cc / n0) % n1),
                     ck = (uint32_t)(cc / ((size_t)n0 * n1));
            const uint32_t idx[3] = {ci, cj, ck};
            const size_t stride[3] = {1u, n0, (size_t)n0 * n1};
            for (a = 0; a < 3; ++a) {
                size_t nb;
                float cpl;
                if (L->n[a] < 2u) continue;
                /* + side */
                if (idx[a] + 1u < L->n[a]) nb = cc + stride[a];
                else if (L->per[a]) nb = cc - (size_t)(L->n[a] - 1u) * stride[a];
                else nb = (size_t)-1;
                if (nb != (size_t)-1) {
                    cpl = L->cp[a][cc];
                    if (cpl > 0.0f && s->island[nb] == PS_NONE) {
                        s->island[nb] = isl;
                        queue[tail++] = (uint32_t)nb;
                    }
                }
                /* - side */
                if (idx[a] > 0u) nb = cc - stride[a];
                else if (L->per[a]) nb = cc + (size_t)(L->n[a] - 1u) * stride[a];
                else nb = (size_t)-1;
                if (nb != (size_t)-1) {
                    cpl = L->cp[a][nb];
                    if (cpl > 0.0f && s->island[nb] == PS_NONE) {
                        s->island[nb] = isl;
                        queue[tail++] = (uint32_t)nb;
                    }
                }
            }
        }
        isl++;
    }
    s->islands = isl;
    s->island_singular = (uint8_t *)ps_calloc(s, (size_t)isl + 1u);
    s->island_count = (uint32_t *)ps_calloc(s, ((size_t)isl + 1u) * sizeof(uint32_t));
    s->island_sum = (double *)ps_calloc(s, ((size_t)isl + 1u) * sizeof(double));
    if (!s->island_singular || !s->island_count || !s->island_sum) goto nomem;
    for (i = 0; i < isl; ++i) s->island_singular[i] = 1u;
    for (c = 0; c < cells; ++c) {
        uint32_t l = s->island[c];
        if (l == PS_NONE) continue;
        s->island_count[l]++;
        if (air[c]) s->island_singular[l] = 0u;
    }
    s->singular_islands = 0u;
    for (i = 0; i < isl; ++i) s->singular_islands += s->island_singular[i];

    s->colors_independent = 1;
    for (a = 0; a < 3; ++a)
        if (L->per[a] && L->n[a] > 1u && (L->n[a] & 1u)) s->colors_independent = 0;

    s->x = (double *)ps_calloc(s, cells * sizeof(double));
    s->b = (double *)ps_calloc(s, cells * sizeof(double));
    s->r = (double *)ps_calloc(s, cells * sizeof(double));
    if (!s->x || !s->b || !s->r) goto nomem;

    PS_FREE(s, air);
    PS_FREE(s, queue);
    s->hash = hash;
    s->have_topo = 1;
    s->dx = pb->cell_size_m;
    return SAGE_OK;
nomem:
    PS_FREE(s, air);
    PS_FREE(s, queue);
    ps_topology_free(s);
    return SAGE_ERR_NOMEM;
}

static int32_t ps_ensure(SagePressureSolver *s, double **v) {
    if (*v) return 1;
    *v = (double *)ps_calloc(s, s->lv[0].cells * sizeof(double));
    return *v != NULL;
}

/* Removes each singular island's mean (gauge / range projection). */
static void ps_project(SagePressureSolver *s, double *v) {
    size_t c, cells = s->lv[0].cells;
    uint32_t l;
    if (s->singular_islands == 0u) return;
    memset(s->island_sum, 0, (size_t)s->islands * sizeof(double));
    for (c = 0; c < cells; ++c) {
        l = s->island[c];
        if (l != PS_NONE && s->island_singular[l]) s->island_sum[l] += v[c];
    }
    for (l = 0; l < s->islands; ++l)
        if (s->island_count[l]) s->island_sum[l] /= (double)s->island_count[l];
    for (c = 0; c < cells; ++c) {
        l = s->island[c];
        if (l != PS_NONE && s->island_singular[l]) v[c] -= s->island_sum[l];
    }
}

static double ps_dot(const double *a, const double *b, size_t n) {
    double s = 0.0;
    size_t i;
    for (i = 0; i < n; ++i) s += a[i] * b[i];
    return s;
}

/* Normalized residual of x into r (projected). */
static double ps_residual(SagePressureSolver *s, const double *x, double *r) {
    lv_residual(&s->lv[0], s->b, x, r);
    ps_project(s, r);
    return s->bnorm > 0.0 ? sqrt(ps_dot(r, r, s->lv[0].cells)) / s->bnorm : 0.0;
}

/* ------------------------------------------------------------------ */
/* Preconditioners                                                     */
/* ------------------------------------------------------------------ */
static SageResult ps_mic_build(SagePressureSolver *s) {
    const PLevel *L = &s->lv[0];
    const uint32_t n0 = L->n[0], n1 = L->n[1], n2 = L->n[2];
    const size_t s1 = n0, s2 = (size_t)n0 * n1;
    uint32_t i, j, k;
    size_t c = 0;
    if (s->mic) return SAGE_OK;
    s->mic = (double *)ps_calloc(s, L->cells * sizeof(double));
    if (!s->mic) return SAGE_ERR_NOMEM;
    /* Interior-only forward couplings: wrap couplings are not in the factor. */
#define FX(cc, ii) ((ii) + 1u < n0 ? (double)L->cp[0][cc] : 0.0)
#define FY(cc, jj) ((jj) + 1u < n1 ? (double)L->cp[1][cc] : 0.0)
#define FZ(cc, kk) ((kk) + 1u < n2 ? (double)L->cp[2][cc] : 0.0)
    for (k = 0; k < n2; ++k)
        for (j = 0; j < n1; ++j)
            for (i = 0; i < n0; ++i, ++c) {
                double d, e, pm, ax;
                if (!L->unk[c]) continue;
                d = (double)L->diag[c];
                if (d <= 0.0) continue;
                e = d;
                if (i > 0u && L->unk[c - 1u]) {
                    size_t m = c - 1u;
                    ax = FX(m, i - 1u);
                    pm = s->mic[m];
                    e -= (ax * pm) * (ax * pm);
                    e -= PS_MIC_TAU * ax * (FY(m, j) + FZ(m, k)) * pm * pm;
                }
                if (j > 0u && L->unk[c - s1]) {
                    size_t m = c - s1;
                    ax = FY(m, j - 1u);
                    pm = s->mic[m];
                    e -= (ax * pm) * (ax * pm);
                    e -= PS_MIC_TAU * ax * (FX(m, i) + FZ(m, k)) * pm * pm;
                }
                if (k > 0u && L->unk[c - s2]) {
                    size_t m = c - s2;
                    ax = FZ(m, k - 1u);
                    pm = s->mic[m];
                    e -= (ax * pm) * (ax * pm);
                    e -= PS_MIC_TAU * ax * (FX(m, i) + FY(m, j)) * pm * pm;
                }
                if (e < PS_MIC_SIGMA * d) e = d;
                s->mic[c] = 1.0 / sqrt(e);
            }
    return SAGE_OK;
}

static void ps_mic_apply(SagePressureSolver *s, const double *r, double *z) {
    const PLevel *L = &s->lv[0];
    const uint32_t n0 = L->n[0], n1 = L->n[1], n2 = L->n[2];
    const size_t s1 = n0, s2 = (size_t)n0 * n1;
    const double *pc = s->mic;
    int64_t ii, jj, kk;
    size_t c = 0;
    for (kk = 0; kk < (int64_t)n2; ++kk)
        for (jj = 0; jj < (int64_t)n1; ++jj)
            for (ii = 0; ii < (int64_t)n0; ++ii, ++c) {
                double t;
                uint32_t i = (uint32_t)ii, j = (uint32_t)jj, k = (uint32_t)kk;
                if (pc[c] == 0.0) {
                    z[c] = 0.0;
                    continue;
                }
                t = r[c];
                if (i > 0u) t += FX(c - 1u, i - 1u) * pc[c - 1u] * z[c - 1u];
                if (j > 0u) t += FY(c - s1, j - 1u) * pc[c - s1] * z[c - s1];
                if (k > 0u) t += FZ(c - s2, k - 1u) * pc[c - s2] * z[c - s2];
                z[c] = t * pc[c];
            }
    for (kk = (int64_t)n2 - 1; kk >= 0; --kk)
        for (jj = (int64_t)n1 - 1; jj >= 0; --jj)
            for (ii = (int64_t)n0 - 1; ii >= 0; --ii) {
                uint32_t i = (uint32_t)ii, j = (uint32_t)jj, k = (uint32_t)kk;
                double t;
                c = (size_t)ii + s1 * ((size_t)jj + (size_t)n1 * (size_t)kk);
                if (pc[c] == 0.0) continue;
                t = z[c];
                if (i + 1u < n0) t += FX(c, i) * pc[c] * z[c + 1u];
                if (j + 1u < n1) t += FY(c, j) * pc[c] * z[c + s1];
                if (k + 1u < n2) t += FZ(c, k) * pc[c] * z[c + s2];
                z[c] = t * pc[c];
            }
#undef FX
#undef FY
#undef FZ
}

/* Galerkin coarsening with piecewise-constant prolongation. */
static int32_t ps_mg_coarsen(SagePressureSolver *s, const PLevel *F, PLevel *C) {
    uint32_t i, j, k;
    size_t c = 0;
    int a;
    const size_t fs[3] = {1u, F->n[0], (size_t)F->n[0] * F->n[1]};
    for (a = 0; a < 3; ++a) {
        C->per[a] = F->per[a];
        if (F->n[a] == 1u) C->n[a] = 1u;
        else if (F->per[a]) {
            if (F->n[a] & 1u) return 0; /* odd periodic axis: stop coarsening */
            C->n[a] = F->n[a] / 2u;
        } else {
            C->n[a] = (F->n[a] + 1u) / 2u;
        }
    }
    C->cells = (size_t)C->n[0] * C->n[1] * C->n[2];
    if (C->cells >= F->cells) return 0;
    if (!lv_alloc(s, C)) return -1;
    C->x = (double *)ps_calloc(s, C->cells * sizeof(double));
    C->b = (double *)ps_calloc(s, C->cells * sizeof(double));
    C->r = (double *)ps_calloc(s, C->cells * sizeof(double));
    if (!C->x || !C->b || !C->r) return -1;
    for (k = 0; k < F->n[2]; ++k)
        for (j = 0; j < F->n[1]; ++j)
            for (i = 0; i < F->n[0]; ++i, ++c) {
                const uint32_t idx[3] = {i, j, k};
                uint32_t pi = F->n[0] > 1u ? i >> 1 : i, pj = F->n[1] > 1u ? j >> 1 : j,
                         pk = F->n[2] > 1u ? k >> 1 : k;
                size_t P = (size_t)pi + (size_t)C->n[0] * ((size_t)pj + (size_t)C->n[1] * pk);
                if (!F->unk[c]) continue;
                C->unk[P] = 1u;
                C->diag[P] += F->diag[c];
                for (a = 0; a < 3; ++a) {
                    size_t nb;
                    uint32_t nidx[3] = {i, j, k};
                    size_t Pn;
                    float cpl;
                    if (F->n[a] < 2u) continue;
                    cpl = F->cp[a][c];
                    if (cpl == 0.0f) continue;
                    if (idx[a] + 1u < F->n[a]) {
                        nb = c + fs[a];
                        nidx[a] = idx[a] + 1u;
                    } else {
                        nb = c - (size_t)(F->n[a] - 1u) * fs[a];
                        nidx[a] = 0u;
                    }
                    (void)nb;
                    {
                        uint32_t qi = F->n[0] > 1u ? nidx[0] >> 1 : nidx[0];
                        uint32_t qj = F->n[1] > 1u ? nidx[1] >> 1 : nidx[1];
                        uint32_t qk = F->n[2] > 1u ? nidx[2] >> 1 : nidx[2];
                        Pn = (size_t)qi + (size_t)C->n[0] * ((size_t)qj + (size_t)C->n[1] * qk);
                    }
                    if (Pn == P) C->diag[P] -= 2.0f * cpl;
                    else C->cp[a][P] += cpl; /* the + neighbor of P along a */
                }
            }
    return 1;
}

static SageResult ps_mg_build(SagePressureSolver *s) {
    uint32_t l;
    if (s->mg_levels) return SAGE_OK;
    if (!ps_ensure(s, &s->mg_r0)) return SAGE_ERR_NOMEM;
    l = 1u;
    while (l < PS_MG_MAX_LEVELS && s->lv[l - 1u].cells > PS_MG_COARSEST_CELLS) {
        int32_t rc = ps_mg_coarsen(s, &s->lv[l - 1u], &s->lv[l]);
        if (rc < 0) {
            ps_mg_free(s);
            return SAGE_ERR_NOMEM;
        }
        if (rc == 0) {
            lv_free(s, &s->lv[l]);
            break;
        }
        ++l;
    }
    s->mg_levels = l;
    return SAGE_OK;
}

static void ps_mg_vcycle(SagePressureSolver *s, uint32_t l, const double *b, double *x) {
    const PLevel *L = &s->lv[l];
    uint32_t it, nu = s->cfg.mg_smooth_sweeps;
    if (l + 1u >= s->mg_levels) {
        for (it = 0; it < s->cfg.mg_coarse_sweeps; ++it) lv_sweep_forward(L, b, x, 1.0);
        for (it = 0; it < s->cfg.mg_coarse_sweeps; ++it) lv_sweep_backward(L, b, x, 1.0);
        return;
    }
    {
        PLevel *C = &s->lv[l + 1u];
        double *r = l == 0u ? s->mg_r0 : L->r;
        uint32_t i, j, k;
        size_t c = 0;
        for (it = 0; it < nu; ++it) lv_sweep_forward(L, b, x, 1.0);
        lv_residual(L, b, x, r);
        memset(C->b, 0, C->cells * sizeof(double));
        memset(C->x, 0, C->cells * sizeof(double));
        for (k = 0; k < L->n[2]; ++k)
            for (j = 0; j < L->n[1]; ++j)
                for (i = 0; i < L->n[0]; ++i, ++c) {
                    uint32_t pi = L->n[0] > 1u ? i >> 1 : i, pj = L->n[1] > 1u ? j >> 1 : j,
                             pk = L->n[2] > 1u ? k >> 1 : k;
                    if (L->unk[c])
                        C->b[(size_t)pi + (size_t)C->n[0] * ((size_t)pj + (size_t)C->n[1] * pk)] += r[c];
                }
        ps_mg_vcycle(s, l + 1u, C->b, C->x);
        c = 0;
        for (k = 0; k < L->n[2]; ++k)
            for (j = 0; j < L->n[1]; ++j)
                for (i = 0; i < L->n[0]; ++i, ++c) {
                    uint32_t pi = L->n[0] > 1u ? i >> 1 : i, pj = L->n[1] > 1u ? j >> 1 : j,
                             pk = L->n[2] > 1u ? k >> 1 : k;
                    if (L->unk[c])
                        x[c] += C->x[(size_t)pi + (size_t)C->n[0] * ((size_t)pj + (size_t)C->n[1] * pk)];
                }
        for (it = 0; it < nu; ++it) lv_sweep_backward(L, b, x, 1.0);
    }
}

static void ps_precondition(SagePressureSolver *s, SagePressureSolverKind kind, const double *r,
                            double *z) {
    const PLevel *L = &s->lv[0];
    size_t c;
    if (kind == SAGE_PRESSURE_SOLVER_PCG_MIC0) {
        ps_mic_apply(s, r, z);
    } else if (kind == SAGE_PRESSURE_SOLVER_PCG_MG) {
        memset(z, 0, L->cells * sizeof(double));
        ps_mg_vcycle(s, 0u, r, z);
    } else {
        for (c = 0; c < L->cells; ++c)
            z[c] = (L->unk[c] && L->diag[c] > 0.0f) ? r[c] / (double)L->diag[c] : 0.0;
    }
    ps_project(s, z);
}

/* ------------------------------------------------------------------ */
/* SOR omega from the operator: Lanczos estimate of the smallest nonzero  */
/* eigenvalue of D^-1 L' via Jacobi-preconditioned CG coefficients.       */
/* ------------------------------------------------------------------ */
static uint32_t ps_sturm_below(const double *d, const double *e, uint32_t m, double x) {
    uint32_t i, count = 0u;
    double q = d[0] - x;
    if (q < 0.0) count++;
    for (i = 1u; i < m; ++i) {
        if (fabs(q) < 1e-300) q = 1e-300;
        q = d[i] - x - e[i - 1u] * e[i - 1u] / q;
        if (q < 0.0) count++;
    }
    return count;
}

static double ps_tridiag_min_eig(const double *d, const double *e, uint32_t m) {
    double lo = 0.0, hi = 2.5;
    int it;
    for (it = 0; it < 80; ++it) {
        double mid = 0.5 * (lo + hi);
        if (ps_sturm_below(d, e, m, mid) >= 1u) hi = mid;
        else lo = mid;
    }
    return 0.5 * (lo + hi);
}

static SageResult ps_estimate_omega(SagePressureSolver *s) {
    const PLevel *L = &s->lv[0];
    size_t c, cells = L->cells;
    uint32_t it, maxit = 4000u, m = 0u;
    double *alpha = NULL, *beta = NULL, *td = NULL, *te = NULL;
    double rz, lam = 1.0, lam_prev = 2.0;
    uint64_t seed = 0x2545F4914F6CDD1Dull;
    double *x, *r, *z, *p, *q;
    if (s->omega_valid) return SAGE_OK;
    if (!ps_ensure(s, &s->z) || !ps_ensure(s, &s->p) || !ps_ensure(s, &s->q))
        return SAGE_ERR_NOMEM;
    alpha = (double *)ps_alloc(s, maxit * sizeof(double));
    beta = (double *)ps_alloc(s, maxit * sizeof(double));
    td = (double *)ps_alloc(s, maxit * sizeof(double));
    te = (double *)ps_alloc(s, maxit * sizeof(double));
    if (!alpha || !beta || !td || !te) {
        PS_FREE(s, alpha);
        PS_FREE(s, beta);
        PS_FREE(s, td);
        PS_FREE(s, te);
        return SAGE_ERR_NOMEM;
    }
    /* Uses the fine work vectors; the caller's solve has not started yet. */
    x = s->x;
    r = s->r;
    z = s->z;
    p = s->p;
    q = s->q;
    for (c = 0; c < cells; ++c) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        r[c] = L->unk[c] ? (double)(seed >> 11) * (1.0 / 9007199254740992.0) - 0.5 : 0.0;
        x[c] = 0.0;
    }
    ps_project(s, r);
    ps_precondition(s, SAGE_PRESSURE_SOLVER_CG, r, z);
    memcpy(p, z, cells * sizeof(double));
    rz = ps_dot(r, z, cells);
    for (it = 0; it < maxit && rz > 0.0; ++it) {
        double pq, a, rz_new;
        lv_apply(L, p, q);
        pq = ps_dot(p, q, cells);
        if (!(pq > 0.0)) break;
        a = rz / pq;
        for (c = 0; c < cells; ++c) r[c] -= a * q[c];
        ps_precondition(s, SAGE_PRESSURE_SOLVER_CG, r, z);
        rz_new = ps_dot(r, z, cells);
        alpha[m] = a;
        beta[m] = rz_new / rz;
        m++;
        rz = rz_new;
        for (c = 0; c < cells; ++c) p[c] = z[c] + beta[m - 1u] * p[c];
        if ((m % 10u) == 0u || rz <= 0.0) {
            uint32_t t;
            for (t = 0; t < m; ++t) {
                td[t] = 1.0 / alpha[t] + (t > 0u ? beta[t - 1u] / alpha[t - 1u] : 0.0);
                te[t] = sqrt(beta[t]) / alpha[t];
            }
            lam = ps_tridiag_min_eig(td, te, m);
            if (fabs(lam_prev - lam) <= 1e-4 * lam) break;
            lam_prev = lam;
        }
    }
    if (m > 0u && (m % 10u) != 0u) {
        uint32_t t;
        for (t = 0; t < m; ++t) {
            td[t] = 1.0 / alpha[t] + (t > 0u ? beta[t - 1u] / alpha[t - 1u] : 0.0);
            te[t] = sqrt(beta[t]) / alpha[t];
        }
        lam = ps_tridiag_min_eig(td, te, m);
    }
    PS_FREE(s, alpha);
    PS_FREE(s, beta);
    PS_FREE(s, td);
    PS_FREE(s, te);
    memset(x, 0, cells * sizeof(double));
    {
        double rho = 1.0 - lam;
        if (rho < 0.0) rho = 0.0;
        if (rho > 0.999999999) rho = 0.999999999;
        s->jacobi_radius = (float)rho;
        s->omega = (float)(2.0 / (1.0 + sqrt(1.0 - rho * rho)));
        if (s->omega >= 2.0f) s->omega = 1.9999f;
        if (s->omega < 1.0f) s->omega = 1.0f;
    }
    s->omega_valid = 1;
    return SAGE_OK;
}

/* ------------------------------------------------------------------ */
/* FFT (in-house radix-2 + Bluestein)                                  */
/* ------------------------------------------------------------------ */
static void ps_fft_pow2(double *x, uint32_t m, const double *tw, const uint32_t *rev) {
    uint32_t i, len;
    for (i = 0; i < m; ++i) {
        uint32_t r = rev[i];
        if (r > i) {
            double tr = x[2u * i], ti = x[2u * i + 1u];
            x[2u * i] = x[2u * r];
            x[2u * i + 1u] = x[2u * r + 1u];
            x[2u * r] = tr;
            x[2u * r + 1u] = ti;
        }
    }
    for (len = 2u; len <= m; len <<= 1) {
        uint32_t half = len >> 1, step = m / len, st, kk;
        for (st = 0; st < m; st += len) {
            for (kk = 0; kk < half; ++kk) {
                double wr = tw[2u * (kk * step)], wi = tw[2u * (kk * step) + 1u];
                double *a = x + 2u * (st + kk), *b = x + 2u * (st + kk + half);
                double tr = b[0] * wr - b[1] * wi, ti = b[0] * wi + b[1] * wr;
                b[0] = a[0] - tr;
                b[1] = a[1] - ti;
                a[0] += tr;
                a[1] += ti;
            }
        }
    }
}

static int32_t ps_fft_axis_init(SagePressureSolver *s, FftAxis *f, uint32_t n) {
    uint32_t m = 1u, bits = 0u, i;
    f->n = n;
    f->bluestein = (n & (n - 1u)) != 0u;
    if (!f->bluestein) m = n;
    else
        while (m < 2u * n - 1u) m <<= 1;
    f->m = m;
    while ((1u << bits) < m) bits++;
    f->tw = (double *)ps_alloc(s, (size_t)m * sizeof(double) + 16u);
    f->rev = (uint32_t *)ps_alloc(s, (size_t)m * sizeof(uint32_t));
    f->buf = (double *)ps_alloc(s, (size_t)2u * m * sizeof(double));
    f->eig = (double *)ps_alloc(s, (size_t)n * sizeof(double));
    f->line = (double *)ps_alloc(s, (size_t)2u * n * sizeof(double));
    if (!f->tw || !f->rev || !f->buf || !f->eig || !f->line) return 0;
    for (i = 0; i < m / 2u; ++i) {
        double ang = -2.0 * PS_PI * (double)i / (double)m;
        f->tw[2u * i] = cos(ang);
        f->tw[2u * i + 1u] = sin(ang);
    }
    for (i = 0; i < m; ++i) {
        uint32_t r = 0u, v = i, b;
        for (b = 0; b < bits; ++b) {
            r = (r << 1) | (v & 1u);
            v >>= 1;
        }
        f->rev[i] = r;
    }
    for (i = 0; i < n; ++i) f->eig[i] = 2.0 - 2.0 * cos(2.0 * PS_PI * (double)i / (double)n);
    if (f->bluestein) {
        f->chirp = (double *)ps_alloc(s, (size_t)2u * n * sizeof(double));
        f->bf = (double *)ps_calloc(s, (size_t)2u * m * sizeof(double));
        if (!f->chirp || !f->bf) return 0;
        for (i = 0; i < n; ++i) {
            uint64_t sq = ((uint64_t)i * i) % (2ull * n);
            double ang = -PS_PI * (double)sq / (double)n;
            f->chirp[2u * i] = cos(ang);
            f->chirp[2u * i + 1u] = sin(ang);
        }
        /* conj(chirp) at t and m - t */
        f->bf[0] = 1.0;
        f->bf[1] = 0.0;
        for (i = 1; i < n; ++i) {
            f->bf[2u * i] = f->chirp[2u * i];
            f->bf[2u * i + 1u] = -f->chirp[2u * i + 1u];
            f->bf[2u * (m - i)] = f->chirp[2u * i];
            f->bf[2u * (m - i) + 1u] = -f->chirp[2u * i + 1u];
        }
        ps_fft_pow2(f->bf, m, f->tw, f->rev);
    }
    return 1;
}

/* Forward DFT of f->buf[0..n) in place (sign -1). */
static void ps_fft_line(FftAxis *f, double *line) {
    uint32_t i, n = f->n, m = f->m;
    if (!f->bluestein) {
        ps_fft_pow2(line, n, f->tw, f->rev);
        return;
    }
    {
        double *a = f->buf;
        memset(a, 0, (size_t)2u * m * sizeof(double));
        for (i = 0; i < n; ++i) {
            double xr = line[2u * i], xi = line[2u * i + 1u];
            double wr = f->chirp[2u * i], wi = f->chirp[2u * i + 1u];
            a[2u * i] = xr * wr - xi * wi;
            a[2u * i + 1u] = xr * wi + xi * wr;
        }
        ps_fft_pow2(a, m, f->tw, f->rev);
        for (i = 0; i < m; ++i) {
            double ar = a[2u * i], ai = a[2u * i + 1u];
            double br = f->bf[2u * i], bi = f->bf[2u * i + 1u];
            /* multiply then conjugate: inverse via the conjugation identity */
            a[2u * i] = ar * br - ai * bi;
            a[2u * i + 1u] = -(ar * bi + ai * br);
        }
        ps_fft_pow2(a, m, f->tw, f->rev);
        for (i = 0; i < n; ++i) {
            double cr = a[2u * i] / (double)m, ci = -a[2u * i + 1u] / (double)m;
            double wr = f->chirp[2u * i], wi = f->chirp[2u * i + 1u];
            line[2u * i] = cr * wr - ci * wi;
            line[2u * i + 1u] = cr * wi + ci * wr;
        }
    }
}

/* In-place 3D DFT of interleaved complex data; inverse via conjugation
 * (unnormalized: the caller divides by the cell count). */
static void ps_fft_3d(SagePressureSolver *s, double *data, int32_t inverse) {
    const uint32_t dims[3] = {s->lv[0].n[0], s->lv[0].n[1], s->lv[0].n[2]};
    const size_t stride[3] = {1u, dims[0], (size_t)dims[0] * dims[1]};
    const size_t cells = s->lv[0].cells;
    size_t c;
    int a;
    if (inverse)
        for (c = 0; c < cells; ++c) data[2u * c + 1u] = -data[2u * c + 1u];
    for (a = 0; a < 3; ++a) {
        FftAxis *f = &s->fft[a];
        const int o1 = a == 0 ? 1 : 0, o2 = a == 2 ? 1 : 2;
        uint32_t u, v, t;
        if (dims[a] < 2u) continue;
        for (v = 0; v < dims[o2]; ++v) {
            for (u = 0; u < dims[o1]; ++u) {
                size_t base = (size_t)u * stride[o1] + (size_t)v * stride[o2];
                for (t = 0; t < dims[a]; ++t) {
                    size_t id = base + (size_t)t * stride[a];
                    f->line[2u * t] = data[2u * id];
                    f->line[2u * t + 1u] = data[2u * id + 1u];
                }
                ps_fft_line(f, f->line);
                for (t = 0; t < dims[a]; ++t) {
                    size_t id = base + (size_t)t * stride[a];
                    data[2u * id] = f->line[2u * t];
                    data[2u * id + 1u] = f->line[2u * t + 1u];
                }
            }
        }
    }
    if (inverse)
        for (c = 0; c < cells; ++c) data[2u * c + 1u] = -data[2u * c + 1u];
}

static SageResult ps_fft_build(SagePressureSolver *s) {
    int a;
    if (s->fft_valid) return SAGE_OK;
    for (a = 0; a < 3; ++a) {
        if (s->lv[0].n[a] < 2u) continue;
        if (!ps_fft_axis_init(s, &s->fft[a], s->lv[0].n[a])) {
            ps_fft_free(s);
            return SAGE_ERR_NOMEM;
        }
    }
    s->cbuf = (double *)ps_alloc(s, s->lv[0].cells * 2u * sizeof(double));
    if (!s->cbuf) {
        ps_fft_free(s);
        return SAGE_ERR_NOMEM;
    }
    s->fft_valid = 1;
    return SAGE_OK;
}

static void ps_fft_solve(SagePressureSolver *s, double *x) {
    const PLevel *L = &s->lv[0];
    const size_t cells = L->cells;
    const double beta = (double)s->coeff_value;
    double *d = s->cbuf;
    uint32_t i, j, k;
    size_t c;
    for (c = 0; c < cells; ++c) {
        d[2u * c] = s->b[c];
        d[2u * c + 1u] = 0.0;
    }
    ps_fft_3d(s, d, 0);
    c = 0;
    for (k = 0; k < L->n[2]; ++k)
        for (j = 0; j < L->n[1]; ++j)
            for (i = 0; i < L->n[0]; ++i, ++c) {
                double lam = 0.0;
                if (L->n[0] > 1u) lam += s->fft[0].eig[i];
                if (L->n[1] > 1u) lam += s->fft[1].eig[j];
                if (L->n[2] > 1u) lam += s->fft[2].eig[k];
                lam *= beta;
                if (lam > 1e-300) {
                    d[2u * c] /= lam;
                    d[2u * c + 1u] /= lam;
                } else { /* zero mode: gauge */
                    d[2u * c] = 0.0;
                    d[2u * c + 1u] = 0.0;
                }
            }
    ps_fft_3d(s, d, 1);
    for (c = 0; c < cells; ++c) x[c] = d[2u * c] / (double)cells;
}

/* ------------------------------------------------------------------ */
/* Monitoring                                                          */
/* ------------------------------------------------------------------ */
typedef struct PsMon {
    double tol, minred;
    uint32_t window, window_start;
    double init, best, window_best;
    double *bestvec; /* NULL unless KEEP_BEST */
    size_t cells;
} PsMon;

/* Returns a terminal status or -1 to continue. */
static int32_t ps_monitor(PsMon *m, uint32_t it, double res, const double *x) {
    if (!isfinite(res) || res > PS_DIVERGE_GROWTH * (m->init > 1e-300 ? m->init : 1e-300))
        return (int32_t)SAGE_PRESSURE_DIVERGED;
    if (res < m->best) {
        m->best = res;
        if (m->bestvec) memcpy(m->bestvec, x, m->cells * sizeof(double));
    }
    if (m->tol > 0.0 && res <= m->tol) return (int32_t)SAGE_PRESSURE_CONVERGED;
    if (it - m->window_start >= m->window) {
        if (m->best > m->window_best * (1.0 - m->minred)) return (int32_t)SAGE_PRESSURE_STAGNATED;
        m->window_start = it;
        m->window_best = m->best;
    }
    return -1;
}

static SagePressureStatus ps_run_stationary(SagePressureSolver *s, SagePressureSolverKind kind,
                                            uint32_t cap, double omega, PsMon *mon,
                                            uint32_t *out_it) {
    const PLevel *L = &s->lv[0];
    uint32_t it;
    for (it = 1u; it <= cap; ++it) {
        if (kind == SAGE_PRESSURE_SOLVER_JACOBI) {
            uint32_t i, j, k;
            size_t c = 0;
            double *x = s->x, *y = s->z, *t;
            for (k = 0; k < L->n[2]; ++k)
                for (j = 0; j < L->n[1]; ++j)
                    for (i = 0; i < L->n[0]; ++i, ++c) {
                        double d = (double)L->diag[c];
                        if (!L->unk[c] || d <= 0.0) {
                            y[c] = x[c];
                            continue;
                        }
                        y[c] = x[c] + (2.0 / 3.0) * ((s->b[c] + lv_nbr(L, x, c, i, j, k)) / d - x[c]);
                    }
            t = s->x;
            s->x = s->z;
            s->z = t;
        } else {
            lv_sweep_forward(L, s->b, s->x, kind == SAGE_PRESSURE_SOLVER_SOR ? omega : 1.0);
        }
        if ((it % PS_RES_CHECK) == 0u || it == cap) {
            double res;
            int32_t st;
            ps_project(s, s->x);
            res = ps_residual(s, s->x, s->r);
            st = ps_monitor(mon, it, res, s->x);
            if (st >= 0) {
                *out_it = it;
                return (SagePressureStatus)st;
            }
        }
    }
    *out_it = cap;
    return SAGE_PRESSURE_MAX_ITERATIONS;
}

static SagePressureStatus ps_run_cg(SagePressureSolver *s, SagePressureSolverKind kind,
                                    uint32_t cap, PsMon *mon, uint32_t *out_it) {
    const PLevel *L = &s->lv[0];
    const size_t cells = L->cells;
    double *x = s->x, *r = s->r, *z = s->z, *p = s->p, *q = s->q;
    double rz;
    uint32_t it;
    size_t c;
    (void)ps_residual(s, x, r);
    ps_precondition(s, kind, r, z);
    memcpy(p, z, cells * sizeof(double));
    rz = ps_dot(r, z, cells);
    for (it = 1u; it <= cap; ++it) {
        double pq, a, res, rz_new, beta;
        int32_t st;
        lv_apply(L, p, q);
        pq = ps_dot(p, q, cells);
        if (!(pq > 0.0) || !isfinite(pq)) {
            *out_it = it - 1u;
            return rz == 0.0 ? SAGE_PRESSURE_CONVERGED : SAGE_PRESSURE_BREAKDOWN;
        }
        a = rz / pq;
        for (c = 0; c < cells; ++c) {
            x[c] += a * p[c];
            r[c] -= a * q[c];
        }
        res = s->bnorm > 0.0 ? sqrt(ps_dot(r, r, cells)) / s->bnorm : 0.0;
        st = ps_monitor(mon, it, res, x);
        if (st == (int32_t)SAGE_PRESSURE_CONVERGED) {
            /* Confirm on the true residual; restart from it if the recurrence drifted. */
            double rt = ps_residual(s, x, q);
            if (rt <= mon->tol) {
                *out_it = it;
                return SAGE_PRESSURE_CONVERGED;
            }
            memcpy(r, q, cells * sizeof(double));
            ps_precondition(s, kind, r, z);
            memcpy(p, z, cells * sizeof(double));
            rz = ps_dot(r, z, cells);
            continue;
        }
        if (st >= 0) {
            *out_it = it;
            return (SagePressureStatus)st;
        }
        ps_precondition(s, kind, r, z);
        rz_new = ps_dot(r, z, cells);
        beta = rz != 0.0 ? rz_new / rz : 0.0;
        rz = rz_new;
        for (c = 0; c < cells; ++c) p[c] = z[c] + beta * p[c];
    }
    *out_it = cap;
    return SAGE_PRESSURE_MAX_ITERATIONS;
}

#include "sage_pressure_vk.inl"

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
SagePressureSolver *sage_pressure_create(const SagePressureConfig *config,
                                         const SageAllocator *allocator) {
    SagePressureConfig cfg = sage_pressure_config_default();
    SageAllocator a = allocator ? *allocator : sage_allocator_default();
    SagePressureSolver *s;
    if (config && sage_pressure_config_validate(config, &cfg) != SAGE_OK) return NULL;
    if (!config && sage_pressure_config_validate(&cfg, &cfg) != SAGE_OK) return NULL;
    s = (SagePressureSolver *)sage_alloc(&a, sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    s->alloc = a;
    s->cfg = cfg;
    return s;
}

void sage_pressure_destroy(SagePressureSolver *solver) {
    SageAllocator a;
    if (!solver) return;
    ps_topology_free(solver);
    ps_vk_release_all(solver);
    a = solver->alloc;
    sage_free(&a, solver);
}

SageResult sage_pressure_set_config(SagePressureSolver *solver, const SagePressureConfig *config) {
    SagePressureConfig cfg;
    if (!solver || !config) return SAGE_ERR_ARGUMENT;
    if (sage_pressure_config_validate(config, &cfg) != SAGE_OK) return SAGE_ERR_ARGUMENT;
    if (cfg.gpu != solver->cfg.gpu) ps_vk_release_all(solver);
    if (cfg.mg_smooth_sweeps != solver->cfg.mg_smooth_sweeps ||
        cfg.mg_coarse_sweeps != solver->cfg.mg_coarse_sweeps) {
        /* The hierarchy itself does not depend on sweeps; nothing to rebuild. */
    }
    solver->cfg = cfg;
    return SAGE_OK;
}

SageResult sage_pressure_get_config(const SagePressureSolver *solver, SagePressureConfig *out) {
    if (!solver || !out) return SAGE_ERR_ARGUMENT;
    *out = solver->cfg;
    return SAGE_OK;
}

static SageResult ps_prepare(SagePressureSolver *s, const SagePressureProblem *pb,
                             SagePressureReport *rep, int32_t *out_topo_changed) {
    uint64_t hash = ps_problem_hash(pb);
    int32_t had = s->have_topo;
    *out_topo_changed = 0;
    rep->topology_hash = hash;
    if (!had || hash != s->hash) {
        SageResult rc = ps_topology_build(s, pb, hash);
        if (rc != SAGE_OK) return rc;
        rep->setup_rebuilt = 1;
        *out_topo_changed = had ? 1 : 0;
    }
    return SAGE_OK;
}

SageResult sage_pressure_sor_omega(const SagePressureProblem *problem,
                                   const SageAllocator *allocator, float *out_omega,
                                   float *out_jacobi_radius) {
    SagePressureSolver *s;
    SagePressureReport rep;
    SageResult rc;
    int32_t changed;
    if (!problem) return SAGE_ERR_ARGUMENT;
    rc = sage_pressure_problem_validate(problem);
    if (rc != SAGE_OK) return rc;
    s = sage_pressure_create(NULL, allocator);
    if (!s) return SAGE_ERR_NOMEM;
    memset(&rep, 0, sizeof(rep));
    rc = ps_prepare(s, problem, &rep, &changed);
    if (rc == SAGE_OK) rc = ps_estimate_omega(s);
    if (rc == SAGE_OK) {
        if (out_omega) *out_omega = s->omega;
        if (out_jacobi_radius) *out_jacobi_radius = s->jacobi_radius;
    }
    sage_pressure_destroy(s);
    return rc;
}

static void ps_write(const SagePressureSolver *s, const double *x, float *out) {
    size_t c, cells = s->lv[0].cells;
    for (c = 0; c < cells; ++c) out[c] = s->lv[0].unk[c] ? (float)x[c] : 0.0f;
}

SageResult sage_pressure_solve(SagePressureSolver *s, const SagePressureProblem *pb,
                               const float *rhs, float *pio, SagePressureReport *out_report) {
    SagePressureReport rep;
    SagePressureSolverKind kind;
    SagePressureReject reason = SAGE_PRESSURE_REJECT_NONE;
    SagePressureStatus status;
    SageResult rc;
    PsMon mon;
    size_t c, cells;
    int32_t topo_changed, fft_ok;
    uint32_t cap, iters = 0u, l;
    double scale, res_final, omega = 1.0;
    float fft_beta = 1.0f;

    if (!s || !pb || !rhs || !pio) return SAGE_ERR_ARGUMENT;
    rc = sage_pressure_problem_validate(pb);
    if (rc != SAGE_OK) return rc;
    cells = (size_t)pb->dims[0] * pb->dims[1] * pb->dims[2];
    for (c = 0; c < cells; ++c)
        if (!isfinite(rhs[c])) return SAGE_ERR_ARGUMENT;
    memset(&rep, 0, sizeof(rep));

    kind = s->cfg.solver;
    fft_ok = ps_fft_eligible(pb, &reason, &fft_beta);
    if (kind == SAGE_PRESSURE_SOLVER_AUTO) {
        if (fft_ok) kind = SAGE_PRESSURE_SOLVER_FFT;
        else if (s->cfg.gpu && cells >= PS_VK_AUTO_MIN_CELLS && ps_vk_device_ok(s->cfg.gpu))
            kind = SAGE_PRESSURE_SOLVER_VK_PCG_MG;
        else kind = SAGE_PRESSURE_SOLVER_PCG_MG;
    }
    rep.solver = kind;
    if (kind == SAGE_PRESSURE_SOLVER_FFT && !fft_ok) {
        rep.status = SAGE_PRESSURE_REJECTED;
        rep.reject_reason = reason;
        rep.workspace_bytes = s->bytes;
        rep.peak_workspace_bytes = s->peak;
        if (out_report) *out_report = rep;
        return SAGE_ERR_UNSUPPORTED;
    }

    if (kind == SAGE_PRESSURE_SOLVER_VK_PCG_MG && !ps_vk_device_ok(s->cfg.gpu)) {
        rep.status = SAGE_PRESSURE_REJECTED;
        rep.reject_reason = SAGE_PRESSURE_REJECT_NO_DEVICE;
        rep.workspace_bytes = s->bytes;
        rep.peak_workspace_bytes = s->peak;
        if (out_report) *out_report = rep;
        return SAGE_ERR_UNSUPPORTED;
    }

    rc = ps_prepare(s, pb, &rep, &topo_changed);
    if (rc != SAGE_OK) return rc;
    rep.islands = s->islands;
    rep.singular_islands = s->singular_islands;
    rep.colors_independent = s->colors_independent;

    /* Per-backend setup (cached per topology). */
    switch (kind) {
    case SAGE_PRESSURE_SOLVER_SOR:
        if (s->cfg.sor_omega > 0.0f) {
            omega = (double)s->cfg.sor_omega;
            rep.sor_omega = s->cfg.sor_omega;
        } else {
            if (!s->omega_valid) rep.setup_rebuilt = 1;
            rc = ps_estimate_omega(s);
            if (rc != SAGE_OK) return rc;
            omega = (double)s->omega;
            rep.sor_omega = s->omega;
            rep.jacobi_radius = s->jacobi_radius;
        }
        break;
    case SAGE_PRESSURE_SOLVER_PCG_MIC0:
        if (!s->mic) rep.setup_rebuilt = 1;
        rc = ps_mic_build(s);
        if (rc != SAGE_OK) return rc;
        break;
    case SAGE_PRESSURE_SOLVER_PCG_MG:
        if (!s->mg_levels) rep.setup_rebuilt = 1;
        rc = ps_mg_build(s);
        if (rc != SAGE_OK) return rc;
        rep.mg_levels = s->mg_levels;
        break;
    case SAGE_PRESSURE_SOLVER_VK_PCG_MG:
        if (!s->mg_levels || !s->vk_valid) rep.setup_rebuilt = 1;
        rc = ps_mg_build(s);
        if (rc == SAGE_OK) rc = ps_vk_build(s);
        if (rc != SAGE_OK) return rc;
        rep.mg_levels = s->mg_levels;
        break;
    case SAGE_PRESSURE_SOLVER_FFT:
        if (!s->fft_valid) rep.setup_rebuilt = 1;
        rc = ps_fft_build(s);
        if (rc != SAGE_OK) return rc;
        break;
    default:
        break;
    }
    if (kind == SAGE_PRESSURE_SOLVER_JACOBI || kind == SAGE_PRESSURE_SOLVER_CG ||
        kind == SAGE_PRESSURE_SOLVER_PCG_MIC0 || kind == SAGE_PRESSURE_SOLVER_PCG_MG) {
        if (!ps_ensure(s, &s->z)) return SAGE_ERR_NOMEM;
    }
    if (kind == SAGE_PRESSURE_SOLVER_CG || kind == SAGE_PRESSURE_SOLVER_PCG_MIC0 ||
        kind == SAGE_PRESSURE_SOLVER_PCG_MG) {
        if (!ps_ensure(s, &s->p) || !ps_ensure(s, &s->q)) return SAGE_ERR_NOMEM;
    }
    if (s->cfg.failure_policy == SAGE_PRESSURE_FAILURE_KEEP_BEST && !ps_ensure(s, &s->best))
        return SAGE_ERR_NOMEM;

    /* Right-hand side in the scaled PSD form, then compatibility. */
    scale = -(double)pb->cell_size_m * (double)pb->cell_size_m;
    for (c = 0; c < cells; ++c) s->b[c] = s->lv[0].unk[c] ? scale * (double)rhs[c] : 0.0;
    if (s->singular_islands) {
        memset(s->island_sum, 0, (size_t)s->islands * sizeof(double));
        for (c = 0; c < cells; ++c) {
            l = s->island[c];
            if (l != PS_NONE && s->island_singular[l]) s->island_sum[l] += s->b[c];
        }
        for (l = 0; l < s->islands; ++l) {
            double mean;
            if (!s->island_singular[l] || !s->island_count[l]) continue;
            mean = s->island_sum[l] / (double)s->island_count[l];
            s->island_sum[l] = mean;
            if (fabs(mean / scale) > (double)rep.rhs_mean_removed)
                rep.rhs_mean_removed = (float)fabs(mean / scale);
        }
        for (c = 0; c < cells; ++c) {
            l = s->island[c];
            if (l != PS_NONE && s->island_singular[l]) s->b[c] -= s->island_sum[l];
        }
    }
    s->bnorm = sqrt(ps_dot(s->b, s->b, cells));

    /* Starting iterate. */
    if (s->cfg.warm_start && !topo_changed) {
        for (c = 0; c < cells; ++c)
            s->x[c] = (s->lv[0].unk[c] && isfinite(pio[c])) ? (double)pio[c] : 0.0;
        rep.warm_started = 1;
    } else {
        memset(s->x, 0, cells * sizeof(double));
        rep.warm_start_invalidated = (s->cfg.warm_start && topo_changed) ? 1 : 0;
    }
    ps_project(s, s->x);

    if (s->bnorm <= 1e-300) {
        for (c = 0; c < cells; ++c) pio[c] = 0.0f;
        rep.status = SAGE_PRESSURE_CONVERGED;
        rep.converged = 1;
        rep.workspace_bytes = s->bytes;
        rep.peak_workspace_bytes = s->peak;
        if (out_report) *out_report = rep;
        return SAGE_OK;
    }

    rep.initial_residual = (float)ps_residual(s, s->x, s->r);
    memset(&mon, 0, sizeof(mon));
    mon.tol = s->cfg.tolerance > 0.0f ? (double)s->cfg.tolerance : 0.0;
    mon.minred = (double)s->cfg.stagnation_min_reduction;
    mon.window = s->cfg.stagnation_window ? s->cfg.stagnation_window : ps_default_window(kind);
    mon.init = mon.best = mon.window_best = (double)rep.initial_residual;
    mon.cells = cells;
    mon.bestvec = s->cfg.failure_policy == SAGE_PRESSURE_FAILURE_KEEP_BEST ? s->best : NULL;
    if (mon.bestvec) memcpy(mon.bestvec, s->x, cells * sizeof(double));
    cap = s->cfg.max_iterations ? s->cfg.max_iterations : ps_default_max_iterations(kind);

    if (rep.initial_residual == 0.0f || (mon.tol > 0.0 && (double)rep.initial_residual <= mon.tol)) {
        status = SAGE_PRESSURE_CONVERGED;
    } else if (kind == SAGE_PRESSURE_SOLVER_FFT) {
        double target = mon.tol > 0.0 ? mon.tol : 1e-6;
        ps_fft_solve(s, s->x);
        iters = 1u;
        status = ps_residual(s, s->x, s->r) <= target ? SAGE_PRESSURE_CONVERGED
                                                       : SAGE_PRESSURE_STAGNATED;
    } else if (kind == SAGE_PRESSURE_SOLVER_JACOBI || kind == SAGE_PRESSURE_SOLVER_RBGS ||
               kind == SAGE_PRESSURE_SOLVER_SOR) {
        status = ps_run_stationary(s, kind, cap, omega, &mon, &iters);
    } else if (kind == SAGE_PRESSURE_SOLVER_VK_PCG_MG) {
        rc = ps_run_vk(s, cap, &mon, &iters, &rep.refinements, &status);
        if (rc != SAGE_OK) return rc;
    } else {
        status = ps_run_cg(s, kind, cap, &mon, &iters);
    }

    ps_project(s, s->x);
    res_final = ps_residual(s, s->x, s->r);
    rep.status = status;
    rep.converged = status == SAGE_PRESSURE_CONVERGED;
    rep.iterations = iters;
    if (rep.converged) {
        ps_write(s, s->x, pio);
        rep.residual = (float)res_final;
    } else {
        switch (s->cfg.failure_policy) {
        case SAGE_PRESSURE_FAILURE_RESTORE_GUESS:
            rep.residual = rep.initial_residual;
            break;
        case SAGE_PRESSURE_FAILURE_ZERO:
            for (c = 0; c < cells; ++c) pio[c] = 0.0f;
            rep.residual = 1.0f;
            break;
        default:
            if (mon.bestvec && mon.best < res_final) {
                ps_project(s, mon.bestvec);
                res_final = ps_residual(s, mon.bestvec, s->r);
                ps_write(s, mon.bestvec, pio);
            } else {
                ps_write(s, s->x, pio);
            }
            rep.residual = (float)res_final;
            break;
        }
    }
    rep.workspace_bytes = s->bytes;
    rep.peak_workspace_bytes = s->peak;
    rep.gpu_bytes = s->vk_bytes;
    if (out_report) *out_report = rep;
    return SAGE_OK;
}
