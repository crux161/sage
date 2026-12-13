/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M26 Incompressible Flow Reference & Numerical Contracts.
 *
 * A pure-C99 CPU reference for single-phase, constant-density, incompressible
 * Navier-Stokes flow, and the numerical contract every production fluid
 * backend is measured against:
 *
 *   - Staggered MAC grid: face-centered velocity components, cell-centered
 *     pressure, density and temperature. Discrete divergence and gradient are
 *     exact negatives of each other under the same stencil, so the projection
 *     step suppresses checkerboard pressure modes by construction.
 *   - Chorin operator splitting, in this order: semi-Lagrangian transport of
 *     velocity and scalars -> external forces (gravity, Boussinesq buoyancy,
 *     vorticity confinement) -> explicit viscosity -> pressure Poisson solve
 *     -> velocity correction -> boundary/solid enforcement.
 *   - Semi-Lagrangian advection with trilinear interpolation and, optionally,
 *     an RK2 midpoint backtrace or a MacCormack correction limited to the
 *     local source-neighborhood min/max (positivity/overshoot-limited).
 *   - Grid pressure-Poisson operator application and solve through the M27
 *     pressure portfolio (sage_pressure.h): the grid hands its solid mask and
 *     boundary mode to the shared problem description, so the operator here
 *     and in sage_pressure_apply are the same. `pressure_solver` selects the
 *     backend (default AUTO: FFT on unobstructed periodic grids, else
 *     multigrid-preconditioned CG); SAGE_PRESSURE_SOLVER_JACOBI is the M26
 *     damped-Jacobi (omega = 2/3) reference; SAGE_PRESSURE_SOLVER_VK_PCG_MG
 *     runs the multigrid CG on `gpu` (the step submits and waits for its own
 *     GPU work, so call sage_flow_step outside a GPU frame). Every solve reports a normalized
 *     residual, iteration count, status and an explicit nonconvergence flag.
 *
 * Units are SI: metres, seconds, kelvin, kg/m^3. `cell_size_m` is cubic.
 * Velocity is in m/s on faces, pressure is p/rho in m^2/s^2 (the solver divides
 * by the constant density before the solve), temperature in K.
 *
 * Assumptions (documented, not implied):
 *   - Constant density. Mass conservation is therefore zero divergence.
 *   - Boussinesq buoyancy: density variations are ignored everywhere except in
 *     the external force -g * buoyancy_per_k * (T - T_ambient). The low-Mach
 *     assumption holds while buoyancy_per_k * dT << 1 (air: ~1/300 per K).
 *   - Combustion/expansion is not modeled here; a backend that enables it must
 *     expose its nonzero divergence target instead of claiming zero divergence.
 *   - Explicit viscosity is stable only while dt <= cell_size^2 / (6 nu) in 3D
 *     (dt <= cell_size^2 / (4 nu) per open axis in thinner grids). The reference
 *     does not silently clamp dt; callers own their timestep contract.
 *
 * Field placement (the literal layout; see SageFlowView):
 *   u faces: (nx+1) * ny * nz, index i + (nx+1) * (j + ny * k), i in [0, nx]
 *   v faces: nx * (ny+1) * nz, index i + nx * (j + (ny+1) * k), j in [0, ny]
 *   w faces: nx * ny * (nz+1), index i + nx * (j + ny * k), k in [0, nz]
 *   cells:   nx * ny * nz,     index i + nx * (j + ny * k)
 * In periodic mode the last face layer (index nx / ny / nz) is an alias of the
 * first and is kept in sync by the solver. In wall mode those layers are the
 * closed domain-boundary faces and are held at zero normal velocity.
 *
 * Boundary conditions:
 *   - PERIODIC: every axis wraps; pressure is solved with periodic neighbors
 *     and the mean of the divergence right-hand side is removed (compatibility).
 *   - WALLS: closed, no-through, free-slip walls. Normal velocity on boundary
 *     and solid-adjacent faces is zero; tangential velocity is advected and may
 *     be prescribed by the host each step (e.g. a moving lid). Pressure uses
 *     zero-normal-gradient (Neumann) conditions, and closed all-Neumann domains
 *     are made solvable by the zero-mean pressure gauge.
 *   - Solid cells (set with sage_flow_set_solid_cell before stepping) close all
 *     six of their faces. Backtraces and interpolants that reach a closed face
 *     or a solid cell read the zero velocity stored there; scalar ghost values
 *     clamp to the nearest fluid cell (zero-gradient extrapolation).
 *   - Disconnected fluid regions are supported: each island gets its own
 *     compatibility (mean removal) and zero-mean gauge (M27; M26 used one
 *     global mean). Periodic grids honor solid cells too: faces next to a
 *     solid are closed on every boundary mode (M27 fix; M26 left periodic
 *     faces open regardless of solids).
 *
 * Determinism: the reference is single-threaded and has no global state; equal
 * configs and inputs produce bit-identical steps on the same platform.
 */
#ifndef SAGE_FLOW_H
#define SAGE_FLOW_H

#include <stddef.h>
#include <stdint.h>

#include "sage_platform.h"
#include "sage_pressure.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_FLOW_ABI_VERSION 2u /* 2: M27 pressure_solver + solver stats */
#define SAGE_FLOW_MAX_DIM 256u

typedef enum SageFlowBoundary {
    SAGE_FLOW_BOUNDARY_PERIODIC = 0, /* Wrap on every axis; a 1-cell axis is a 2D slice */
    SAGE_FLOW_BOUNDARY_WALLS = 1     /* Closed free-slip walls (any dims >= 1, 1 = 2D slice) */
} SageFlowBoundary;

typedef enum SageFlowAdvection {
    SAGE_FLOW_ADVECT_SEMI_LAGRANGIAN = 0, /* x - dt V(x), trilinear sampling */
    SAGE_FLOW_ADVECT_RK2 = 1,             /* x - dt V(x - dt/2 V(x)), trilinear sampling */
    SAGE_FLOW_ADVECT_RK2_LIMITED = 2      /* RK2 + MacCormack correction limited to the
                                             source neighborhood min/max; keeps positive
                                             scalars positive and bounds overshoot */
} SageFlowAdvection;

typedef struct SageFlowConfig {
    uint32_t dims[3];        /* Cells per axis; uniform cubic cells */
    float cell_size_m;       /* Cell edge length, default 0.1 */
    SageFlowBoundary boundary; /* Default SAGE_FLOW_BOUNDARY_WALLS */
    SageFlowAdvection advection; /* Default SAGE_FLOW_ADVECT_RK2 */
    uint32_t pressure_iterations; /* Pressure iteration cap per step, default 400 (0 = default) */
    float pressure_tolerance;     /* Normalized residual target, default 1e-6; 0 = run to the cap */
    float density_kg_m3;          /* Constant density, default 1.2 */
    float kinematic_viscosity_m2_s; /* Explicit viscosity, default 0 */
    float gravity_m_s2[3];        /* Default {0, -9.81, 0} */
    float buoyancy_per_k;         /* Boussinesq 1/K coefficient, default 1/300 */
    float ambient_temperature_k;  /* Default 293.15 K */
    float cooling_per_second;     /* Newtonian cooling toward ambient, default 0 */
    float vorticity_strength;     /* Curl-based confinement, default 0 (physical baseline) */
    /* ABI 2 (M27) */
    SagePressureSolverKind pressure_solver; /* Default AUTO; FFT requires PERIODIC (and
                                               then refuses solid cells); VK_PCG_MG
                                               requires `gpu` */
    SageGpuDevice *gpu;           /* Vulkan device for VK pressure solvers (not owned), or NULL */
} SageFlowConfig;

typedef struct SageFlowStats {
    uint64_t steps;
    uint32_t pressure_iterations;     /* Solver iterations used by the last step */
    int32_t pressure_converged;       /* 1 when the normalized residual hit the tolerance */
    float pressure_residual;          /* ||b - Ap|| / ||b||, 0 when ||b|| == 0 */
    float pre_projection_divergence_l2; /* RMS of div u* before the solve, 1/s */
    float divergence_l2;              /* RMS of div u after projection, 1/s */
    float divergence_max;             /* max |div u| after projection, 1/s */
    float kinetic_energy_j;           /* 0.5 * rho * sum |u|^2 * dV */
    float max_speed_mps;
    float max_curl_per_s;
    float max_temperature_k;
    float min_temperature_k;
    /* ABI 2 (M27) */
    uint32_t pressure_solver;         /* SagePressureSolverKind used by the last step */
    uint32_t pressure_status;         /* SagePressureStatus of the last step */
    uint32_t pressure_failed_solves;  /* Cumulative steps whose solve missed a set tolerance
                                         (or stagnated/diverged/broke down); a requested
                                         run-to-the-cap (tolerance 0) is not a failure */
    uint32_t pressure_warm_start_invalidations; /* Cumulative topology changes that
                                                   discarded the previous pressure */
} SageFlowStats;

/* Writable field view. Writes are only valid between steps; the solver reads
 * the arrays at the next sage_flow_step() and maintains the periodic aliases
 * and closed-face zeros itself. All pointers stay owned by the grid. */
typedef struct SageFlowView {
    uint32_t dims[3];
    float cell_size_m;
    float *u, *v, *w;                 /* Face velocities, layout in the header comment */
    float *pressure;                  /* Cell pressure (p/rho), kept between steps */
    float *density;                   /* Passive scalar (smoke density), cell-centered */
    float *temperature;               /* Cell temperature, K */
    uint8_t *solid;                   /* 1 = solid cell */
} SageFlowView;

typedef struct SageFlowGrid SageFlowGrid;

/* Velocity field callback for trajectory tracing (analytic or grid-sampled). */
typedef void (*SageFlowVelocityFn)(void *context, const float position[3], float out_velocity[3]);

SageFlowConfig sage_flow_config_default(void);
/* Validates config (dims, cell size, tolerance, viscosity finite). */
SageResult sage_flow_config_validate(const SageFlowConfig *config, SageFlowConfig *out);
SageFlowGrid *sage_flow_create(const SageFlowConfig *config, const SageAllocator *allocator);
void sage_flow_destroy(SageFlowGrid *grid);

SageResult sage_flow_view(SageFlowGrid *grid, SageFlowView *out_view);
SageResult sage_flow_get_stats(const SageFlowGrid *grid, SageFlowStats *out_stats);

/* Marks a cell solid (blocking all its faces) or fluid. Clears the cell velocity.
 * Returns SAGE_ERR_UNSUPPORTED when the grid is configured for the FFT solver,
 * which only accepts unobstructed periodic domains. */
SageResult sage_flow_set_solid_cell(SageFlowGrid *grid, uint32_t x, uint32_t y, uint32_t z,
                                    int32_t solid);

/* One Chorin-split step of length dt_seconds (>= 0). */
SageResult sage_flow_step(SageFlowGrid *grid, float dt_seconds);

/* Trilinear, boundary-aware velocity sample at a world position, m/s. Positions
 * outside a wall-mode domain clamp to the boundary; periodic axes wrap. */
SageResult sage_flow_sample_velocity(const SageFlowGrid *grid, const float position[3],
                                     float out_velocity[3]);

/* Per-cell diagnostics (row-major like the cell arrays). `out` holds
 * nx*ny*nz floats for divergence/pressure-residual and 3x that for curl. */
SageResult sage_flow_divergence(const SageFlowGrid *grid, float *out_divergence);
SageResult sage_flow_curl(const SageFlowGrid *grid, float *out_curl_xyz);

/* Pressure-Poisson operator application on cell pressures:
 *   (A p)_c = sum over open faces of (p_neighbor - p_c) / dx^2
 * Open faces are derived from the solid mask and boundary mode; the operator
 * is symmetric negative semi-definite and singular on closed domains (the
 * constant gauge). This is sage_pressure_apply on the grid's problem. */
SageResult sage_flow_poisson_apply(const SageFlowGrid *grid, const float *pressure_in,
                                   float *out_ap);

typedef struct SageFlowPressureReport {
    uint32_t iterations; /* solver iterations performed */
    float residual;      /* final ||b - A p|| / ||b|| (0 when ||b|| == 0) */
    int32_t converged;   /* 1 when the residual reached the configured tolerance */
} SageFlowPressureReport;

/* Solve of A p = rhs with the configured pressure_solver, warm-started from
 * `guess` (may be NULL for zero; discarded if the solid mask changed since the
 * grid's previous solve), writing the solution to out_pressure and a report.
 * Each singular island's rhs mean is removed before solving (compatibility).
 * Converges to the configured pressure_tolerance (<= 0 = run to the iteration
 * cap); a cap hit is reported as converged = 0, never hidden. */
SageResult sage_flow_pressure_solve(SageFlowGrid *grid, const float *rhs, const float *guess,
                                    float *out_pressure, SageFlowPressureReport *out_report);

/* Integrates a point through an analytic velocity field for `steps` steps of
 * dt with an explicit integrator: order 1 = forward Euler, 2 = RK2 midpoint.
 * Used by the numerical-contract tests; no grid interpolation is involved. */
SageResult sage_flow_trace_trajectory(SageFlowVelocityFn velocity_fn, void *context,
                                      const float start[3], float dt_seconds, uint32_t steps,
                                      uint32_t order, float out_position[3]);

#ifdef __cplusplus
}
#endif
#endif
