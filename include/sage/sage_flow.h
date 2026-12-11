/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M26 flow reference and M27 pressure solver portfolio.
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
 *   - Grid pressure-Poisson operator application plus an iterative Jacobi
 *     reference (omega = 2/3 damped: undamped Jacobi has the checkerboard mode
 *     as an eigenvalue -1 fixed point on any bipartite grid) with a normalized
 *     residual, iteration count and an explicit nonconvergence flag.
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
 *   - Disconnected fluid regions are supported. The M27 portfolio removes the
 *     compatible RHS mean and fixes the pressure gauge per fluid island.
 *     The M26 Jacobi reference retains its global mean-gauge behavior.
 *
 * Determinism: the reference is single-threaded and has no global state; equal
 * configs and inputs produce bit-identical steps on the same platform.
 */
#ifndef SAGE_FLOW_H
#define SAGE_FLOW_H

#include <stddef.h>
#include <stdint.h>

#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_FLOW_ABI_VERSION 1u
#define SAGE_FLOW_PRESSURE_SOLVER_ABI_VERSION 1u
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
    uint32_t pressure_iterations; /* Jacobi cap per step, default 400 (0 = default) */
    float pressure_tolerance;     /* Normalized residual target, 0 = run to the cap */
    float density_kg_m3;          /* Constant density, default 1.2 */
    float kinematic_viscosity_m2_s; /* Explicit viscosity, default 0 */
    float gravity_m_s2[3];        /* Default {0, -9.81, 0} */
    float buoyancy_per_k;         /* Boussinesq 1/K coefficient, default 1/300 */
    float ambient_temperature_k;  /* Default 293.15 K */
    float cooling_per_second;     /* Newtonian cooling toward ambient, default 0 */
    float vorticity_strength;     /* Curl-based confinement, default 0 (physical baseline) */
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

/* Marks a cell solid (blocking all its faces) or fluid. Invalidates the next
 * pressure warm start; boundary enforcement clears closed-face velocities. */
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
 * constant gauge), matching the Jacobi reference used by the projection. */
SageResult sage_flow_poisson_apply(const SageFlowGrid *grid, const float *pressure_in,
                                   float *out_ap);

typedef struct SageFlowPressureReport {
    uint32_t iterations; /* Jacobi sweeps performed */
    float residual;      /* final ||b - A p|| / ||b|| (0 when ||b|| == 0) */
    int32_t converged;   /* 1 when the residual reached the configured tolerance */
} SageFlowPressureReport;

/* M27 pressure portfolio. All methods solve the same M26 MAC-grid Laplacian.
 * FFT is restricted to power-of-two periodic boxes without solid cells or
 * coefficient arrays. The iterative methods accept wall, periodic, weighted
 * and disconnected fluid regions.
 * A tolerance is required for the portfolio; cap/stagnation are failures.
 * Sweep order is row-major (x fastest), red then black for RBGS/SOR. */
typedef enum SageFlowPressureMethod {
    SAGE_FLOW_PRESSURE_JACOBI = 0,
    SAGE_FLOW_PRESSURE_RBGS = 1,
    SAGE_FLOW_PRESSURE_SOR = 2,
    SAGE_FLOW_PRESSURE_PCG = 3,
    SAGE_FLOW_PRESSURE_FFT = 4
} SageFlowPressureMethod;

typedef struct SageFlowPressureSolverConfig {
    uint32_t abi_version; /* SAGE_FLOW_PRESSURE_SOLVER_ABI_VERSION */
    SageFlowPressureMethod method;
    uint32_t max_iterations; /* 0 selects 400; FFT uses one transform pair */
    float tolerance; /* relative L2 residual, in (0, 1] */
    float sor_omega; /* SOR only: (1, 2); 0 uses a grid-size heuristic */
    uint32_t stagnation_window; /* 0 disables; otherwise successive residual checks */
    /* Optional face weights for variable-coefficient projection. All three
     * must be supplied together, in SageFlowView u/v/w order and lengths.
     * Nonnegative finite values; 0 closes a face. Periodic alias layers must
     * equal their first layers. Arrays are borrowed until the next set call
     * or the grid is destroyed. Call set again after changing their contents
     * to invalidate the warm start. FFT rejects any coefficient arrays. */
    const float *face_coeff_u;
    const float *face_coeff_v;
    const float *face_coeff_w;
} SageFlowPressureSolverConfig;

typedef struct SageFlowPressureSolveReport {
    uint32_t abi_version;
    SageFlowPressureMethod method;
    uint32_t iterations;
    float residual; /* ||compatible_rhs - A p|| / ||compatible_rhs|| */
    int32_t converged;
    int32_t stagnated;
    uint64_t topology_epoch;
    size_t scratch_bytes; /* peak solver scratch allocation */
    float rhs_removed_l2; /* RMS incompatible island-mean RHS, in RHS units */
} SageFlowPressureSolveReport;

SageFlowPressureSolverConfig sage_flow_pressure_solver_default(void);
SageResult sage_flow_pressure_solver_set(SageFlowGrid *grid,
                                         const SageFlowPressureSolverConfig *config);
/* Returns SAGE_ERR_NOT_FOUND until set() opts the grid into the portfolio. */
SageResult sage_flow_pressure_solver_get(const SageFlowGrid *grid,
                                         SageFlowPressureSolverConfig *out_config);
SageResult sage_flow_pressure_solve_ex(SageFlowGrid *grid, const float *rhs,
                                       const float *guess, float *out_pressure,
                                       const SageFlowPressureSolverConfig *config,
                                       SageFlowPressureSolveReport *out_report);
SageResult sage_flow_pressure_apply_ex(SageFlowGrid *grid, const float *pressure_in,
                                       float *out_ap,
                                       const SageFlowPressureSolverConfig *config);
/* Last portfolio solve, including a failed solve inside sage_flow_step(). */
SageResult sage_flow_pressure_last_report(const SageFlowGrid *grid,
                                          SageFlowPressureSolveReport *out_report);

/* Iterative damped-Jacobi (omega = 2/3) reference solve of A p = rhs, warm-started from
 * `guess` (may be NULL for zero), writing the solution to out_pressure and a
 * report. The closed-domain gauge removes the mean of rhs before solving.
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
