/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M27 Pressure Solver Portfolio & Scalable Projection.
 *
 * One versioned interface for every pressure-Poisson backend, sharing M26's
 * operator and boundary description (sage_flow builds its problem from the
 * same solid mask and boundary mode, so `sage_flow_poisson_apply` and
 * `sage_pressure_apply` are the same discrete operator).
 *
 * The problem. Cell-centered pressure on a uniform grid of cubic cells:
 *
 *     sum over open faces f of c:  beta_f * (p_nbr - p_c) / dx^2
 *   + sum over faces of c that touch an AIR cell:  beta_f * (0 - p_c) / dx^2
 *   = rhs_c
 *
 * for every FLUID cell c. This is the Laplacian form used by M26 (symmetric,
 * negative semi-definite). `beta_f` is the face coefficient (1 by default; for
 * variable-density projection beta = 1/rho at the face). A face is open when
 * both cells are FLUID, it lies inside the domain (or wraps on a periodic
 * axis) and its coefficient is > 0. Faces against SOLID cells and closed
 * domain walls are zero-normal-gradient (Neumann). AIR cells are Dirichlet
 * p = 0 (a free surface; the ghost-fluid fraction can be folded into beta).
 * SOLID and AIR cells are not unknowns; their output pressure is 0.
 *
 * Islands and gauges. Fluid cells connected through open faces form islands.
 * An island that touches no AIR cell is singular (pure Neumann/periodic): its
 * right-hand side is made compatible by removing that island's mean, and its
 * solution is fixed by a zero-mean gauge on that island. Each island has its
 * own gauge (M26 used one global mean; that leaves an irreducible residual
 * when disconnected regions carry different net sources).
 *
 * Residual. Every backend reports the same quantity: ||b - A p|| / ||b|| over
 * fluid cells, after compatibility and with each singular island's constant
 * residual component removed (it is not reducible by any pressure). 0 when
 * ||b|| == 0. It is computed from the final iterate in double precision, not
 * taken from a recurrence.
 *
 * Backends (CPU, single-threaded, deterministic, double precision inside,
 * float at the API):
 *   JACOBI     damped (omega = 2/3) Jacobi: the M26 reference baseline.
 *   RBGS       red-black Gauss-Seidel: cells with even (i+j+k) are updated,
 *              then cells with odd (i+j+k). Within a color every update reads
 *              only the other color, so a color is one parallel pass and the
 *              only synchronization (barrier / halo exchange) is between the
 *              two colors. On a periodic axis with an odd cell count the seam
 *              neighbors share a color; the sweep is still deterministic but a
 *              color is no longer order-independent (`colors_independent` = 0).
 *   SOR        red-black SOR. omega defaults to the optimum for the problem's
 *              operator class, 2 / (1 + sqrt(1 - rho_J^2)), where rho_J is the
 *              Jacobi spectral radius, rho_J = 1 - lambda_min(D^-1 A) on the
 *              range, estimated for the actual operator (obstacles, AIR,
 *              coefficients) by a Lanczos tridiagonal built from Jacobi-
 *              preconditioned CG coefficients, cached per topology. An
 *              explicit omega must lie in (0, 2).
 *   FFT        direct spectral solve for uniform, constant-coefficient domains
 *              periodic on every axis with no SOLID or AIR cells. The Fourier
 *              eigenvalues are those of this 7-point operator
 *              (sum over axes of (2 cos(2 pi k / n) - 2) / dx^2, not -|k|^2),
 *              the mean (zero mode) is removed from the RHS and fixed to 0.
 *              Any other problem is rejected with a reason; there is no
 *              implied support for walls, obstacles or variable coefficients.
 *              In-house radix-2 + Bluestein transform, no third-party code.
 *              Direct: one iteration; CONVERGED when the residual meets
 *              `tolerance` (1e-6 when tolerance <= 0), else STAGNATED.
 *   CG         conjugate gradient with diagonal (Jacobi) preconditioning.
 *   PCG_MIC0   CG preconditioned with modified incomplete Cholesky (MIC(0),
 *              tau 0.97, safety 0.25) in lexicographic order; periodic wrap
 *              couplings are left out of the factor (still SPD, weaker).
 *   PCG_MG     CG preconditioned with one symmetric geometric multigrid
 *              V-cycle: Galerkin coarse operators (P^T A P with piecewise-
 *              constant P), symmetric red-black Gauss-Seidel smoothing, fixed
 *              coarse sweeps; a fixed linear SPD operator, so CG stays valid.
 *
 * GPU backend (Vulkan compute, needs `config.gpu`):
 *   VK_PCG_MG  the PCG_MG algorithm on the GPU in fp32 (same Galerkin
 *              hierarchy, red-black smoothing with one barrier per color,
 *              workgroup tree reductions, CG scalars kept on the GPU), wrapped
 *              in double-precision iterative refinement on the host: the host
 *              forms the projected residual b - A x in double, the GPU solves
 *              the correction to a relative 1e-4, the host adds it in double.
 *              fp32 alone cannot certify 1e-6 at large grids (the residual of
 *              a smooth field cancels to ~1e-4 relative at 128^3), so the
 *              reported residual is the same double-precision quantity as the
 *              CPU backends. `iterations` counts GPU CG iterations over all
 *              refinements (`refinements`). The solver records and submits its
 *              own command buffers and waits for them: call it outside
 *              sage_gpu_frame_begin/frame_end. A device without Vulkan compute
 *              is rejected (REJECT_NO_DEVICE, SAGE_ERR_UNSUPPORTED); buffers
 *              that would exceed the device's memory budget return
 *              SAGE_ERR_LIMIT with the output untouched (~44 B/cell: 88 MiB
 *              at 128^3 fits the 128 MiB KUMO budget, 256^3 needs ~740 MiB).
 *              A solve inside an open frame returns SAGE_ERR_BUSY. GPU
 *              buffers are reported in `gpu_bytes`; host workspace (double
 *              vectors, hierarchy) stays in `workspace_bytes`.
 *
 *   AUTO       FFT when eligible; otherwise VK_PCG_MG when `config.gpu` is a
 *              Vulkan compute device and the grid has at least 2^17 cells;
 *              otherwise PCG_MG. Each is the measured fastest to a common
 *              residual and divergence target in its range (docs/ROADMAP.md
 *              M27 evidence, Apple M4 Pro; the GPU threshold is unmeasured on
 *              KUMO). AUTO never picks the GPU unless the caller passes one.
 *              JACOBI stays available as the reference.
 *
 * Monitoring. Every iterative backend is bounded by `max_iterations`, checks
 * the residual against `tolerance`, stops as STAGNATED when the best residual
 * has not improved by `stagnation_min_reduction` over `stagnation_window`
 * iterations, and as DIVERGED on a non-finite residual or growth above 1e6 x
 * the initial residual. Anything but CONVERGED reports converged = 0 and the
 * output follows `failure_policy`; it is never reported as success.
 * `residual` describes what is left in `pressure_inout`: the kept iterate
 * (KEEP_BEST), the starting iterate (RESTORE_GUESS) or 1 (ZERO).
 *
 * Warm start. With `warm_start` set, `pressure_inout` is the initial guess,
 * but only while the problem topology (dims, boundaries, cell types, face
 * coefficients, cell size) hashes the same as at this solver's previous solve.
 * Otherwise the guess is discarded (`warm_start_invalidated` = 1) and cached
 * setup (MIC(0) factor, multigrid hierarchy, FFT plan) is rebuilt.
 */
#ifndef SAGE_PRESSURE_H
#define SAGE_PRESSURE_H

#include <stddef.h>
#include <stdint.h>

#include "sage_platform.h"
#include "sage_gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_PRESSURE_ABI_VERSION 1u
#define SAGE_PRESSURE_MAX_DIM 1024u
#define SAGE_PRESSURE_MAX_CELLS (1u << 24) /* 16.7M cells (256^3) */

typedef enum SagePressureSolverKind {
    SAGE_PRESSURE_SOLVER_AUTO = 0,
    SAGE_PRESSURE_SOLVER_JACOBI = 1,
    SAGE_PRESSURE_SOLVER_RBGS = 2,
    SAGE_PRESSURE_SOLVER_SOR = 3,
    SAGE_PRESSURE_SOLVER_FFT = 4,
    SAGE_PRESSURE_SOLVER_CG = 5,
    SAGE_PRESSURE_SOLVER_PCG_MIC0 = 6,
    SAGE_PRESSURE_SOLVER_PCG_MG = 7,
    SAGE_PRESSURE_SOLVER_VK_PCG_MG = 8, /* Vulkan compute, needs config.gpu */
    SAGE_PRESSURE_SOLVER_COUNT = 9
} SagePressureSolverKind;

typedef enum SagePressureBoundary {
    SAGE_PRESSURE_BOUNDARY_WALL = 0,    /* Closed domain face: Neumann */
    SAGE_PRESSURE_BOUNDARY_PERIODIC = 1 /* Axis wraps */
} SagePressureBoundary;

typedef enum SagePressureCellType {
    SAGE_PRESSURE_CELL_FLUID = 0,
    SAGE_PRESSURE_CELL_SOLID = 1, /* Neumann obstacle; sage_flow's 0/1 solid mask is valid input */
    SAGE_PRESSURE_CELL_AIR = 2    /* Dirichlet p = 0 (free surface) */
} SagePressureCellType;

typedef enum SagePressureStatus {
    SAGE_PRESSURE_CONVERGED = 0,
    SAGE_PRESSURE_MAX_ITERATIONS = 1, /* budget exhausted (or tolerance <= 0: ran to the cap) */
    SAGE_PRESSURE_STAGNATED = 2,
    SAGE_PRESSURE_DIVERGED = 3,
    SAGE_PRESSURE_BREAKDOWN = 4, /* Krylov breakdown (non-positive curvature) */
    SAGE_PRESSURE_REJECTED = 5   /* backend does not support this problem; nothing solved */
} SagePressureStatus;

typedef enum SagePressureReject {
    SAGE_PRESSURE_REJECT_NONE = 0,
    SAGE_PRESSURE_REJECT_NOT_PERIODIC = 1,         /* FFT: an axis is a wall */
    SAGE_PRESSURE_REJECT_OBSTACLES = 2,            /* FFT: SOLID cells present */
    SAGE_PRESSURE_REJECT_DIRICHLET = 3,            /* FFT: AIR cells present */
    SAGE_PRESSURE_REJECT_VARIABLE_COEFFICIENT = 4, /* FFT: face coefficients differ */
    SAGE_PRESSURE_REJECT_NO_DEVICE = 5             /* VK: no Vulkan compute device */
} SagePressureReject;

typedef enum SagePressureFailurePolicy {
    SAGE_PRESSURE_FAILURE_KEEP_BEST = 0,     /* write the lowest-residual iterate (flagged) */
    SAGE_PRESSURE_FAILURE_RESTORE_GUESS = 1, /* leave pressure_inout unchanged */
    SAGE_PRESSURE_FAILURE_ZERO = 2           /* write zeros */
} SagePressureFailurePolicy;

/* Problem description. Layouts follow sage_flow (see sage_flow.h):
 *   cells:  index i + nx * (j + ny * k)
 *   face_coeff[0] (x faces): (nx+1)*ny*nz, index i + (nx+1)*(j + ny*k); face i lies
 *     between cells i-1 and i. On a periodic axis face 0 is the seam (between
 *     n-1 and 0) and the last layer is ignored (an alias of face 0).
 *   face_coeff[1], [2]: likewise for y and z faces.
 * All pointers are borrowed for the duration of a call. */
typedef struct SagePressureProblem {
    uint32_t dims[3];
    float cell_size_m;
    SagePressureBoundary boundary[3];
    const uint8_t *cell_type;    /* SagePressureCellType per cell; NULL = all FLUID */
    const float *face_coeff[3];  /* finite, >= 0; NULL = 1 on every face */
} SagePressureProblem;

typedef struct SagePressureConfig {
    SagePressureSolverKind solver;    /* default AUTO */
    uint32_t max_iterations;          /* 0 = per-backend default (see config_default) */
    float tolerance;                  /* relative residual target; <= 0 = run to the cap */
    float sor_omega;                  /* SOR only; 0 = operator-derived optimum, else (0, 2) */
    uint32_t stagnation_window;       /* iterations; 0 = per-backend default */
    float stagnation_min_reduction;   /* 0 = 1e-3 (best residual must drop 0.1% per window) */
    int32_t warm_start;               /* default 1 */
    SagePressureFailurePolicy failure_policy; /* default KEEP_BEST */
    uint32_t mg_smooth_sweeps;        /* PCG_MG pre/post red-black sweeps, 0 = 2 */
    uint32_t mg_coarse_sweeps;        /* PCG_MG coarsest-level sweeps each way, 0 = 24 */
    SageGpuDevice *gpu;               /* VK_PCG_MG device (not owned); required for VK kinds */
} SagePressureConfig;

typedef struct SagePressureReport {
    SagePressureSolverKind solver; /* concrete backend used (AUTO resolved) */
    SagePressureStatus status;
    SagePressureReject reject_reason;
    int32_t converged;             /* 1 only for status CONVERGED */
    uint32_t iterations;           /* sweeps / Krylov iterations / 1 for FFT */
    float residual;                /* final normalized residual (see header) */
    float initial_residual;        /* residual of the starting guess */
    float sor_omega;               /* omega used by SOR (0 otherwise) */
    float jacobi_radius;           /* rho_J behind the SOR omega (0 otherwise) */
    uint32_t mg_levels;            /* multigrid levels (PCG_MG) */
    uint32_t islands;              /* fluid islands */
    uint32_t singular_islands;     /* islands without an AIR contact */
    float rhs_mean_removed;        /* largest |island mean| removed for compatibility */
    int32_t warm_started;          /* guess was used */
    int32_t warm_start_invalidated;/* guess discarded because the topology changed */
    int32_t setup_rebuilt;         /* topology-dependent setup was (re)built */
    int32_t colors_independent;    /* red-black colors are order-independent */
    uint64_t topology_hash;
    size_t workspace_bytes;        /* bytes held by the solver after the call */
    size_t peak_workspace_bytes;   /* high-water mark over the solver's life */
    uint64_t gpu_bytes;            /* VK: device memory held by the solver (0 for CPU) */
    uint32_t refinements;          /* VK: double-precision refinement steps */
} SagePressureReport;

typedef struct SagePressureSolver SagePressureSolver;

SagePressureConfig sage_pressure_config_default(void);
/* Rejects unknown solvers, non-finite tolerance and omega outside (0, 2). */
SageResult sage_pressure_config_validate(const SagePressureConfig *config, SagePressureConfig *out);
/* Rejects dims of 0 or above the limits, non-positive cell size, unknown
 * boundary/cell types and negative or non-finite face coefficients. */
SageResult sage_pressure_problem_validate(const SagePressureProblem *problem);

SagePressureSolver *sage_pressure_create(const SagePressureConfig *config,
                                         const SageAllocator *allocator);
void sage_pressure_destroy(SagePressureSolver *solver);
/* Replaces the configuration; cached topology setup is kept when still valid. */
SageResult sage_pressure_set_config(SagePressureSolver *solver, const SagePressureConfig *config);
SageResult sage_pressure_get_config(const SagePressureSolver *solver, SagePressureConfig *out);

/* Operator application, Laplacian form (see header): out = A p for FLUID
 * cells, 0 for SOLID/AIR cells. Allocates nothing. */
SageResult sage_pressure_apply(const SagePressureProblem *problem, const float *pressure,
                               float *out);

/* Whether `kind` can solve `problem`; AUTO always can. */
int32_t sage_pressure_supports(SagePressureSolverKind kind, const SagePressureProblem *problem,
                               SagePressureReject *out_reason);

/* Optimal SOR omega for the problem's operator and the Jacobi spectral radius
 * it came from (Lanczos estimate, see header). Allocates through `allocator`
 * (NULL = default). */
SageResult sage_pressure_sor_omega(const SagePressureProblem *problem,
                                   const SageAllocator *allocator, float *out_omega,
                                   float *out_jacobi_radius);

/* Solves A p = rhs. `pressure_inout` is the warm-start guess on input (see
 * header) and the solution on output. Returns SAGE_OK when the solve ran (read
 * report.status), SAGE_ERR_UNSUPPORTED when the backend rejected the problem
 * (status REJECTED, output untouched), SAGE_ERR_ARGUMENT for invalid input
 * (including non-finite rhs) and SAGE_ERR_NOMEM. */
SageResult sage_pressure_solve(SagePressureSolver *solver, const SagePressureProblem *problem,
                               const float *rhs, float *pressure_inout,
                               SagePressureReport *out_report);

const char *sage_pressure_solver_name(SagePressureSolverKind kind);
const char *sage_pressure_status_name(SagePressureStatus status);

#ifdef __cplusplus
}
#endif
#endif
