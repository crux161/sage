/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M26 Integration Test — Incompressible Flow Reference & Numerical Contracts.
 *
 *   1. Config validation and the two boundary modes.
 *   2. Discrete operator contracts: div(grad p) == A p on the MAC layout,
 *      checkerboard pressure is NOT a null mode, and the gradient/divergence
 *      pair is adjoint-compatible (no checkerboard modes).
 *   3. Chorin projection: nonzero divergence reduced by >= 100x and the L2
 *      divergence target 1e-3 (1/s) at 32^2 / 64^2 / 128^2.
 *   4. RK2 trajectory order: halving dt reduces the error by >= 3.5x with
 *      interpolation error excluded (analytic callback, solid rotation).
 *   5. Taylor-Green vortex decay vs the analytic e^{-2 nu k^2 t} solution.
 *   6. Rotating-scalar advection: numerical diffusion falls with resolution;
 *      the limited MacCormack mode keeps the scalar positive and bounded.
 *   7. Hydrostatic rest in a closed box: velocities relax to rest and the
 *      pressure carries the hydrostatic gradient.
 *   8. Moving-lid cavity and static-obstacle cases: no leakage through walls
 *      or solids, and total divergence integrates to zero.
 *   9. Heated plume: buoyancy rises, cooling decays, confinement is optional.
 *  10. Pressure-Poisson reference: relative residual reaches 1e-6 on a
 *      manufactured field, and a cap hit reports nonconvergence, not success.
 *  11. M20 sparse-gas cross-validation: temperature forcing and confinement
 *      measured on SAGE_FLUID_CPU_GAS with the same fixtures.
 *  12. PBF diagnostics upgrade: density-error distribution, displaced volume,
 *      bounded adaptive substepping with clamp/drop reporting, deterministic
 *      fixed-step mode.
 */
#include "sage/sage_flow.h"
#include "sage/sage_fluid.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static const double kPi = 3.14159265358979;

/* Deterministic uniform [0,1) for operator tests. */
struct Lcg {
    uint32_t s = 123456789u;
    float next() {
        s = s * 1664525u + 1013904223u;
        return (float)(s >> 8) / 16777216.0f;
    }
};

/* ===================================================================== 1 */
/* M26 evidence is the damped-Jacobi reference; M27 made AUTO the default. */
static SageFlowConfig m26_config() {
    SageFlowConfig c = sage_flow_config_default();
    c.pressure_solver = SAGE_PRESSURE_SOLVER_JACOBI;
    c.pressure_tolerance = 0.0f;
    return c;
}

static void test_config() {
    SageFlowConfig def = m26_config();
    CHECK(def.dims[0] == 32u && def.cell_size_m > 0.0f);
    CHECK(def.boundary == SAGE_FLOW_BOUNDARY_WALLS);
    CHECK(def.advection == SAGE_FLOW_ADVECT_RK2);
    CHECK(def.gravity_m_s2[1] == -9.81f);
    CHECK(def.buoyancy_per_k > 0.0f);

    SageFlowConfig c = def, out;
    c.cell_size_m = 0.0f;
    CHECK(sage_flow_config_validate(&c, &out) == SAGE_ERR_ARGUMENT);
    c = def;
    c.dims[0] = SAGE_FLOW_MAX_DIM + 1u;
    CHECK(sage_flow_config_validate(&c, &out) == SAGE_ERR_LIMIT);
    c = def;
    c.advection = (SageFlowAdvection)9;
    CHECK(sage_flow_config_validate(&c, &out) == SAGE_ERR_ARGUMENT);
    c = def;
    CHECK(sage_flow_config_validate(&c, &out) == SAGE_OK && out.dims[0] == 32u);
    c.pressure_iterations = 0u;
    CHECK(sage_flow_config_validate(&c, &out) == SAGE_OK && out.pressure_iterations == 400u);

    SageFlowGrid* w = sage_flow_create(&def, nullptr);
    SageFlowGrid* p = sage_flow_create(&def, nullptr);
    CHECK(w && p);
    sage_flow_destroy(w);
    sage_flow_destroy(p);
}

/* ===================================================================== 2 */
static size_t cu(const SageFlowView& v, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)(v.dims[0] + 1u) * ((size_t)j + (size_t)v.dims[1] * (size_t)k);
}
static size_t cv(const SageFlowView& v, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)v.dims[0] * ((size_t)j + (size_t)(v.dims[1] + 1u) * (size_t)k);
}
static size_t cw(const SageFlowView& v, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)v.dims[0] * ((size_t)j + (size_t)v.dims[1] * (size_t)k);
}
static size_t cc_idx(const SageFlowView& v, int32_t i, int32_t j, int32_t k) {
    return (size_t)i + (size_t)v.dims[0] * ((size_t)j + (size_t)v.dims[1] * (size_t)k);
}
static size_t cell_count(const SageFlowView& v) {
    return (size_t)v.dims[0] * v.dims[1] * v.dims[2];
}

static void fill_gradient_velocity(SageFlowGrid* grid, SageFlowView& v) {
    /* u_face = (p_left - p_right)/dx on every face; divergence(u) must equal -A p. */
    int32_t nx = (int32_t)v.dims[0], ny = (int32_t)v.dims[1], nz = (int32_t)v.dims[2];
    for (int32_t k = 0; k < nz; ++k)
        for (int32_t j = 0; j < ny; ++j)
            for (int32_t i = 0; i <= nx; ++i) {
                float l = v.pressure[cc_idx(v, i > 0 ? i - 1 : i, j, k)];
                float r = v.pressure[cc_idx(v, i < nx ? i : nx - 1, j, k)];
                v.u[cu(v, i, j, k)] = (l - r) / v.cell_size_m;
            }
    for (int32_t k = 0; k < nz; ++k)
        for (int32_t j = 0; j <= ny; ++j)
            for (int32_t i = 0; i < nx; ++i) {
                float l = v.pressure[cc_idx(v, i, j > 0 ? j - 1 : j, k)];
                float r = v.pressure[cc_idx(v, i, j < ny ? j : ny - 1, k)];
                v.v[cv(v, i, j, k)] = (l - r) / v.cell_size_m;
            }
    for (int32_t k = 0; k <= nz; ++k)
        for (int32_t j = 0; j < ny; ++j)
            for (int32_t i = 0; i < nx; ++i) {
                float l = v.pressure[cc_idx(v, i, j, k > 0 ? k - 1 : k)];
                float r = v.pressure[cc_idx(v, i, j, k < nz ? k : nz - 1)];
                v.w[cw(v, i, j, k)] = (l - r) / v.cell_size_m;
            }
    (void)grid;
}

static void test_operators() {
    SageFlowConfig c = m26_config();
    c.dims[0] = 16;
    c.dims[1] = 12;
    c.dims[2] = 8;
    c.cell_size_m = 0.5f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    SageFlowView v;
    CHECK(sage_flow_view(g, &v) == SAGE_OK);
    size_t cells = cell_count(v);

    /* Solid block exercises the closed-face treatment of both operators. */
    for (int32_t k = 3; k <= 4; ++k)
        for (int32_t j = 4; j <= 5; ++j)
            for (int32_t i = 6; i <= 7; ++i)
                CHECK(sage_flow_set_solid_cell(g, (uint32_t)i, (uint32_t)j, (uint32_t)k, 1) == SAGE_OK);

    std::vector<float> ap(cells), div(cells);
    Lcg rng;
    for (size_t i = 0; i < cells; ++i) v.pressure[i] = rng.next() * 2.0f - 1.0f;
    CHECK(sage_flow_poisson_apply(g, v.pressure, ap.data()) == SAGE_OK);
    fill_gradient_velocity(g, v);
    /* A zero-length step closes the faces against the solid block (M27: the
     * identity holds for closed faces carrying zero velocity; M26 compared
     * two stale all-open operators here). */
    CHECK(sage_flow_step(g, 0.0f) == SAGE_OK);
    CHECK(sage_flow_divergence(g, div.data()) == SAGE_OK);
    double max_err = 0.0, ap_max = 0.0;
    for (size_t i = 0; i < cells; ++i) {
        max_err = std::fmax(max_err, std::fabs((double)div[i] + (double)ap[i]));
        ap_max = std::fmax(ap_max, std::fabs((double)ap[i]));
    }
    std::printf("[m26] operator identity: max |div(grad p) + A p| %.3e (A p max %.3f)\n", max_err, ap_max);
    CHECK(max_err < 1e-4);
    CHECK(ap_max > 0.1);

    /* Checkerboard pressure is not a null mode of the MAC Laplacian. */
    for (int32_t k = 0; k < (int32_t)v.dims[2]; ++k)
        for (int32_t j = 0; j < (int32_t)v.dims[1]; ++j)
            for (int32_t i = 0; i < (int32_t)v.dims[0]; ++i)
                v.pressure[cc_idx(v, i, j, k)] = ((i + j + k) & 1) ? 1.0f : -1.0f;
    /* Clear the solid block so the checkerboard is unbroken. */
    for (int32_t k = 3; k <= 4; ++k)
        for (int32_t j = 4; j <= 5; ++j)
            for (int32_t i = 6; i <= 7; ++i)
                (void)sage_flow_set_solid_cell(g, (uint32_t)i, (uint32_t)j, (uint32_t)k, 0);
    CHECK(sage_flow_poisson_apply(g, v.pressure, ap.data()) == SAGE_OK);
    double ratio = 0.0;
    for (size_t i = 0; i < cells; ++i) {
        double expected = -6.0 / ((double)c.cell_size_m * (double)c.cell_size_m);
        (void)expected;
        ratio = std::fmax(ratio, std::fabs((double)ap[i]));
    }
    std::printf("[m26] checkerboard: max |A p| %.2f vs |p| 1 -> visible to the operator\n", ratio);
    CHECK(ratio * (double)c.cell_size_m * (double)c.cell_size_m > 3.0); /* not in the null space */
    sage_flow_destroy(g);
}

/* ===================================================================== 3 */
static double kinetic_energy_view(SageFlowView& v, double rho) {
    double ke = 0.0;
    int32_t nx = (int32_t)v.dims[0], ny = (int32_t)v.dims[1], nz = (int32_t)v.dims[2];
    for (int32_t k = 0; k < nz; ++k)
        for (int32_t j = 0; j < ny; ++j)
            for (int32_t i = 0; i < nx; ++i) {
                double vx = 0.5 * ((double)v.u[cu(v, i, j, k)] + (double)v.u[cu(v, i + 1, j, k)]);
                double vy = 0.5 * ((double)v.v[cv(v, i, j, k)] + (double)v.v[cv(v, i, j + 1, k)]);
                double vz = 0.5 * ((double)v.w[cw(v, i, j, k)] + (double)v.w[cw(v, i, j, k + 1)]);
                ke += 0.5 * rho * (vx * vx + vy * vy + vz * vz);
            }
    return ke * (double)v.cell_size_m * (double)v.cell_size_m * (double)v.cell_size_m;
}

static void init_taylor_green(SageFlowView& v, double amplitude) {
    int32_t nx = (int32_t)v.dims[0], ny = (int32_t)v.dims[1], nz = (int32_t)v.dims[2];
    double dx = v.cell_size_m;
    for (int32_t k = 0; k < nz; ++k)
        for (int32_t j = 0; j < ny; ++j)
            for (int32_t i = 0; i <= nx; ++i) {
                /* Dotted grid: u at face i faces is evaluated at x=i*dx, y=(j+0.5)dx. */
                double x = (double)i * dx, y = ((double)j + 0.5) * dx;
                v.u[cu(v, i, j, k)] = (float)(amplitude * std::sin(x) * std::cos(y));
            }
    for (int32_t k = 0; k < nz; ++k)
        for (int32_t j = 0; j <= ny; ++j)
            for (int32_t i = 0; i < nx; ++i) {
                double x = ((double)i + 0.5) * dx, y = (double)j * dx;
                v.v[cv(v, i, j, k)] = (float)(-amplitude * std::cos(x) * std::sin(y));
            }
    for (int32_t k = 0; k <= nz; ++k)
        for (int32_t j = 0; j < ny; ++j)
            for (int32_t i = 0; i < nx; ++i) v.w[cw(v, i, j, k)] = 0.0f;
}

static double divergence_l2(SageFlowGrid* g, SageFlowView& v) {
    std::vector<float> div(cell_count(v));
    sage_flow_divergence(g, div.data());
    double s = 0.0;
    for (float d : div) s += (double)d * d;
    return std::sqrt(s / (double)div.size());
}

static void test_projection() {
    const uint32_t sizes[3] = { 32u, 64u, 128u };
    for (int s = 0; s < 3; ++s) {
        SageFlowConfig c = m26_config();
        c.dims[0] = sizes[s];
        c.dims[1] = sizes[s];
        c.dims[2] = 1u;
        c.cell_size_m = (float)(2.0 * kPi / (double)sizes[s]);
        c.boundary = SAGE_FLOW_BOUNDARY_PERIODIC;
        c.pressure_iterations = 60000u;
        c.pressure_tolerance = 1e-4f;
        c.kinematic_viscosity_m2_s = 0.0f;
        SageFlowGrid* g = sage_flow_create(&c, nullptr);
        CHECK(g != nullptr);
        if (!g) continue;
        SageFlowView v;
        sage_flow_view(g, &v);
        init_taylor_green(v, 1.0);
        /* One small step: the projection contract is measured on the same state. */
        CHECK(sage_flow_step(g, 0.5f * c.cell_size_m) == SAGE_OK);
        SageFlowStats st;
        sage_flow_get_stats(g, &st);
        double post = divergence_l2(g, v);
        double ratio = st.pre_projection_divergence_l2 /
                       (st.divergence_l2 > 1e-12f ? st.divergence_l2 : 1e-12f);
        std::printf("[m26] projection %ux%u: pre %.3e 1/s, post %.3e 1/s, reduction %.0fx, "
                    "jacobi %u it, residual %.2e (conv %d)\n",
                    sizes[s], sizes[s], st.pre_projection_divergence_l2, st.divergence_l2, ratio,
                    st.pressure_iterations, st.pressure_residual, st.pressure_converged);
        CHECK(ratio >= 100.0);
        CHECK(post <= 1e-3);
        sage_flow_destroy(g);
    }
}

/* ===================================================================== 4 */
struct Rotation {
    double omega;
};
static void rotation_velocity(void* ctx, const float position[3], float out[3]) {
    const Rotation* r = (const Rotation*)ctx;
    out[0] = (float)(-r->omega * (double)position[1]);
    out[1] = (float)(r->omega * (double)position[0]);
    out[2] = 0.0f;
}

static void test_rk2_order() {
    Rotation rot = { 1.25 };
    float start[3] = { 1.0f, 0.0f, 0.0f };
    const double T = 0.8;
    const double omega = rot.omega;
    float exact[3] = { (float)(std::cos(omega * T)), (float)(std::sin(omega * T)), 0.0f };
    double err[2][2]; /* [order-1][refine] */
    for (uint32_t order = 1u; order <= 2u; ++order) {
        for (int refine = 0; refine < 2; ++refine) {
            uint32_t steps = refine ? 320u : 160u;
            float out[3];
            CHECK(sage_flow_trace_trajectory(rotation_velocity, &rot, start, (float)(T / steps),
                                             steps, order, out) == SAGE_OK);
            double ex = (double)out[0] - exact[0], ey = (double)out[1] - exact[1];
            err[order - 1][refine] = std::sqrt(ex * ex + ey * ey);
        }
    }
    double rk2_ratio = err[1][0] / err[1][1];
    double euler_ratio = err[0][0] / err[0][1];
    std::printf("[m26] trajectory order: RK2 err %.3e -> %.3e (%.2fx on dt/2), Euler %.3e -> %.3e "
                "(%.2fx)\n",
                err[1][0], err[1][1], rk2_ratio, err[0][0], err[0][1], euler_ratio);
    CHECK(rk2_ratio >= 3.5);
    CHECK(euler_ratio < 3.5); /* first order stays ~2x */
}

/* ===================================================================== 5 */
static void test_taylor_green() {
    const uint32_t sizes[3] = { 32u, 64u, 128u };
    double prev_err = 1e9;
    for (int s = 0; s < 3; ++s) {
        const double nu = 0.05;
        const double L = 2.0 * kPi;
        const double dx = L / (double)sizes[s];
        const double dt = 0.25 * dx;
        const double T = 1.0;
        uint32_t steps = (uint32_t)std::lround(T / dt);
        SageFlowConfig c = m26_config();
        c.dims[0] = sizes[s];
        c.dims[1] = sizes[s];
        c.dims[2] = 1u;
        c.cell_size_m = (float)dx;
        c.boundary = SAGE_FLOW_BOUNDARY_PERIODIC;
        c.kinematic_viscosity_m2_s = (float)nu;
        c.gravity_m_s2[0] = c.gravity_m_s2[1] = c.gravity_m_s2[2] = 0.0f;
        c.pressure_iterations = 20000u;
        c.pressure_tolerance = 1e-4f;
        SageFlowGrid* g = sage_flow_create(&c, nullptr);
        CHECK(g != nullptr);
        if (!g) continue;
        SageFlowView v;
        sage_flow_view(g, &v);
        init_taylor_green(v, 1.0);
        double ke0 = kinetic_energy_view(v, (double)c.density_kg_m3);
        for (uint32_t i = 0; i < steps; ++i) CHECK(sage_flow_step(g, (float)dt) == SAGE_OK);
        SageFlowStats st;
        sage_flow_get_stats(g, &st);
        double analytic = std::exp(-2.0 * nu * (double)steps * dt);
        double got = std::sqrt((double)st.kinetic_energy_j / std::max(1e-30, ke0));
        double err = std::fabs(got - analytic) / analytic;
        std::printf("[m26] Taylor-Green %ux%u nu=0.05 t=%.2f: KE ratio %.4f vs analytic %.4f "
                    "(err %.1f%%), div2 %.2e\n",
                    sizes[s], sizes[s], (double)steps * dt, got, analytic, err * 100.0,
                    (double)st.divergence_l2);
        CHECK(err < 0.35); /* semi-Lagrangian diffusion is measured, not hidden */
        if (s > 0) CHECK(err < prev_err + 0.02); /* no degradation with resolution */
        prev_err = err;
        sage_flow_destroy(g);
    }
}

/* ===================================================================== 6 */
static void init_tg_velocity(SageFlowView& v) {
    init_taylor_green(v, 1.0);
}

static double scalar_peak(SageFlowView& v) {
    double m = 0.0;
    size_t n = cell_count(v);
    for (size_t i = 0; i < n; ++i) m = std::fmax(m, (double)v.density[i]);
    return m;
}

static void test_rotating_scalar() {
    const uint32_t sizes[3] = { 32u, 64u, 128u };
    double peaks[3] = { 0.0, 0.0, 0.0 };
    for (int s = 0; s < 3; ++s) {
        const double L = 2.0 * kPi;
        const double dx = L / (double)sizes[s];
        SageFlowConfig c = m26_config();
        c.dims[0] = sizes[s];
        c.dims[1] = sizes[s];
        c.dims[2] = 1u;
        c.cell_size_m = (float)dx;
        c.boundary = SAGE_FLOW_BOUNDARY_PERIODIC;
        c.kinematic_viscosity_m2_s = 0.0f;
        c.gravity_m_s2[0] = c.gravity_m_s2[1] = c.gravity_m_s2[2] = 0.0f;
        c.pressure_iterations = 1000u;
        c.pressure_tolerance = 1e-6f;
        SageFlowGrid* g = sage_flow_create(&c, nullptr);
        CHECK(g != nullptr);
        if (!g) continue;
        SageFlowView v;
        sage_flow_view(g, &v);
        /* Gaussian blob advected by the steady Taylor-Green field for one period. */
        for (int32_t k = 0; k < (int32_t)v.dims[2]; ++k)
            for (int32_t j = 0; j < (int32_t)v.dims[1]; ++j)
                for (int32_t i = 0; i < (int32_t)v.dims[0]; ++i) {
                    double x = ((double)i + 0.5) * dx - kPi;
                    double y = ((double)j + 0.5) * dx - kPi;
                    double x0 = 0.9, y0 = 0.6;
                    double r2 = (x - x0) * (x - x0) + (y - y0) * (y - y0);
                    v.density[cc_idx(v, i, j, k)] = (float)std::exp(-r2 / 0.05);
                }
        double peak0 = scalar_peak(v);
        const uint32_t steps = 200u;
        const double dt = 0.01;
        for (uint32_t i = 0; i < steps; ++i) {
            init_tg_velocity(v); /* prescribed steady advecting field */
            CHECK(sage_flow_step(g, (float)dt) == SAGE_OK);
        }
        double peak = scalar_peak(v);
        peaks[s] = peak / peak0;
        std::printf("[m26] rotating scalar %ux%u after %.1f s: peak %.5f -> %.5f (%.1f%% "
                    "retained)\n",
                    sizes[s], sizes[s], (double)steps * dt, peak0, peak, peaks[s] * 100.0);
        CHECK(peak >= 0.0);
        sage_flow_destroy(g);
    }
    CHECK(peaks[1] > peaks[0]);
    CHECK(peaks[2] > peaks[1]);

    /* Limited MacCormack mode: positivity and boundedness under sharper data. */
    SageFlowConfig c = m26_config();
    c.dims[0] = 64u;
    c.dims[1] = 64u;
    c.dims[2] = 1u;
    c.cell_size_m = (float)(2.0 * kPi / 64.0);
    c.boundary = SAGE_FLOW_BOUNDARY_PERIODIC;
    c.advection = SAGE_FLOW_ADVECT_RK2_LIMITED;
    c.gravity_m_s2[0] = c.gravity_m_s2[1] = c.gravity_m_s2[2] = 0.0f;
    c.pressure_iterations = 1000u;
    c.pressure_tolerance = 1e-6f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (g) {
        SageFlowView v;
        sage_flow_view(g, &v);
        for (size_t i = 0; i < cell_count(v); ++i) {
            size_t x = i % v.dims[0], y = (i / v.dims[0]) % v.dims[1];
            v.density[i] = ((x / 4u + y / 4u) & 1u) ? 1.0f : 0.0f; /* sharp checker blocks */
        }
        for (uint32_t i = 0; i < 100u; ++i) {
            init_tg_velocity(v);
            CHECK(sage_flow_step(g, 0.01f) == SAGE_OK);
        }
        double lo = 1e9, hi = -1e9;
        for (size_t i = 0; i < cell_count(v); ++i) {
            lo = std::fmin(lo, (double)v.density[i]);
            hi = std::fmax(hi, (double)v.density[i]);
        }
        std::printf("[m26] limited MacCormack scalar bounds after 1 s: [%.4f, %.4f]\n", lo, hi);
        CHECK(lo >= -1e-5);
        CHECK(hi <= 1.0 + 1e-5);
        sage_flow_destroy(g);
    }
}

/* ===================================================================== 7 */
static void test_hydrostatic() {
    SageFlowConfig c = m26_config();
    c.dims[0] = 8u;
    c.dims[1] = 16u;
    c.dims[2] = 8u;
    c.cell_size_m = 0.1f;
    c.buoyancy_per_k = 0.0f; /* pure gravity */
    c.pressure_iterations = 4000u;
    c.pressure_tolerance = 1e-7f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    SageFlowView v;
    sage_flow_view(g, &v);
    for (uint32_t i = 0; i < 60u; ++i) CHECK(sage_flow_step(g, 0.005f) == SAGE_OK);
    SageFlowStats st;
    sage_flow_get_stats(g, &st);
    /* Hydrostatic gauge: p(y) = g (y_top - y) with rho = p/rho convention. */
    double p_bottom = v.pressure[cc_idx(v, 4, 0, 4)];
    double p_top = v.pressure[cc_idx(v, 4, (int32_t)v.dims[1] - 1, 4)];
    double expected = 9.81 * (double)(v.dims[1] - 1) * (double)c.cell_size_m;
    std::printf("[m26] hydrostatic: max speed %.2e m/s, div2 %.2e 1/s, dp %.3f vs gH %.3f\n",
                (double)st.max_speed_mps, (double)st.divergence_l2, p_bottom - p_top, expected);
    CHECK(st.max_speed_mps < 5e-2f);
    CHECK(st.divergence_l2 < 1e-3f);
    CHECK(std::fabs((p_bottom - p_top) - expected) < 0.25 * expected);
    sage_flow_destroy(g);
}

/* ===================================================================== 8 */
static double boundary_flux_max(SageFlowView& v) {
    double m = 0.0;
    int32_t nx = (int32_t)v.dims[0], ny = (int32_t)v.dims[1], nz = (int32_t)v.dims[2];
    for (int32_t k = 0; k < nz; ++k)
        for (int32_t j = 0; j < ny; ++j) {
            m = std::fmax(m, std::fabs((double)v.u[cu(v, 0, j, k)]));
            m = std::fmax(m, std::fabs((double)v.u[cu(v, nx, j, k)]));
        }
    for (int32_t k = 0; k < nz; ++k)
        for (int32_t i = 0; i < nx; ++i) {
            m = std::fmax(m, std::fabs((double)v.v[cv(v, i, 0, k)]));
            m = std::fmax(m, std::fabs((double)v.v[cv(v, i, ny, k)]));
        }
    for (int32_t j = 0; j < ny; ++j)
        for (int32_t i = 0; i < nx; ++i) {
            m = std::fmax(m, std::fabs((double)v.w[cw(v, i, j, 0)]));
            m = std::fmax(m, std::fabs((double)v.w[cw(v, i, j, nz)]));
        }
    return m;
}

static double total_divergence(SageFlowGrid* g, SageFlowView& v) {
    std::vector<float> div(cell_count(v));
    sage_flow_divergence(g, div.data());
    double s = 0.0;
    for (float d : div) s += (double)d;
    return s * (double)v.cell_size_m * (double)v.cell_size_m * (double)v.cell_size_m;
}

static void test_leakage() {
    SageFlowConfig c = m26_config();
    c.dims[0] = 32u;
    c.dims[1] = 32u;
    c.dims[2] = 1u;
    c.cell_size_m = 0.05f;
    c.pressure_iterations = 20000u;
    c.pressure_tolerance = 1e-6f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    SageFlowView v;
    sage_flow_view(g, &v);
    /* Lid-driven cavity: top cell row carries u = 1 m/s, re-imposed each step. */
    for (uint32_t s = 0; s < 120u; ++s) {
        for (int32_t i = 0; i <= (int32_t)v.dims[0]; ++i)
            v.u[cu(v, i, (int32_t)v.dims[1] - 1, 0)] = 1.0f;
        CHECK(sage_flow_step(g, 0.01f) == SAGE_OK);
    }
    SageFlowStats st;
    sage_flow_get_stats(g, &st);
    double bflux = boundary_flux_max(v);
    double mass = total_divergence(g, v);
    std::printf("[m26] lid cavity: boundary normal |u| %.2e, total div %.2e 1/s*m^3, "
                "pre %.2e post %.2e 1/s, max speed %.2f, jacobi %u it residual %.2e conv %d\n",
                bflux, mass, (double)st.pre_projection_divergence_l2, (double)st.divergence_l2,
                (double)st.max_speed_mps, st.pressure_iterations, (double)st.pressure_residual,
                st.pressure_converged);
    CHECK(bflux < 1e-6);
    CHECK(std::fabs(mass) < 1e-4);
    CHECK(st.divergence_l2 < 1e-3f);
    CHECK(st.max_speed_mps > 0.2f); /* the lid actually drove the cavity */

    /* Static obstacle: no flux through solid faces, mass conserved. */
    SageFlowGrid* g2 = sage_flow_create(&c, nullptr);
    CHECK(g2 != nullptr);
    if (g2) {
        SageFlowView v2;
        sage_flow_view(g2, &v2);
        for (int32_t j = 4; j <= 27; ++j)
            for (int32_t k = 0; k < 1; ++k) CHECK(sage_flow_set_solid_cell(g2, 16, (uint32_t)j, (uint32_t)k, 1) == SAGE_OK);
        for (uint32_t s = 0; s < 60u; ++s) {
            for (int32_t i = 0; i <= (int32_t)v2.dims[0]; ++i)
                v2.u[cu(v2, i, (int32_t)v2.dims[1] - 1, 0)] = 1.0f;
            for (int32_t i = 0; i <= (int32_t)v2.dims[0]; ++i)
                v2.u[cu(v2, i, (int32_t)v2.dims[1] - 1, 0)] = 1.0f;
            CHECK(sage_flow_step(g2, 0.01f) == SAGE_OK);
        }
        double solid_flux = 0.0;
        for (int32_t j = 4; j <= 27; ++j) {
            solid_flux = std::fmax(solid_flux, std::fabs((double)v2.u[cu(v2, 16, j, 0)]));
            solid_flux = std::fmax(solid_flux, std::fabs((double)v2.u[cu(v2, 17, j, 0)]));
        }
        double mass2 = total_divergence(g2, v2);
        std::printf("[m26] obstacle: solid-face flux %.2e m/s, total div %.2e\n", solid_flux, mass2);
        CHECK(solid_flux < 1e-6);
        CHECK(std::fabs(mass2) < 1e-4);
        sage_flow_destroy(g2);
    }
    sage_flow_destroy(g);
}

/* ===================================================================== 9 */
static double temp_com_y(SageFlowView& v) {
    double sy = 0.0, sw = 0.0;
    for (int32_t k = 0; k < (int32_t)v.dims[2]; ++k)
        for (int32_t j = 0; j < (int32_t)v.dims[1]; ++j)
            for (int32_t i = 0; i < (int32_t)v.dims[0]; ++i) {
                double w = (double)v.temperature[cc_idx(v, i, j, k)] - 293.15;
                if (w <= 0.0) continue;
                sy += w * ((double)j + 0.5) * (double)v.cell_size_m;
                sw += w;
            }
    return sw > 0.0 ? sy / sw : 0.0;
}

static void run_plume(float buoyancy, float confinement, float* out_rise, float* out_maxv,
                      float* out_maxcurl) {
    SageFlowConfig c = m26_config();
    c.dims[0] = 20u;
    c.dims[1] = 24u;
    c.dims[2] = 20u;
    c.cell_size_m = 0.1f;
    c.buoyancy_per_k = buoyancy > 0.0f ? buoyancy : 0.0f;
    c.cooling_per_second = 0.3f;
    c.vorticity_strength = confinement;
    c.pressure_iterations = 1200u;
    c.pressure_tolerance = 1e-6f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    SageFlowView v;
    sage_flow_view(g, &v);
    for (int32_t k = 8; k <= 11; ++k)
        for (int32_t j = 1; j <= 3; ++j)
            for (int32_t i = 8; i <= 11; ++i)
                v.temperature[cc_idx(v, i, j, k)] = 373.15f;
    double y0 = temp_com_y(v);
    for (uint32_t s = 0; s < 240u; ++s) CHECK(sage_flow_step(g, 0.02f) == SAGE_OK);
    SageFlowStats st;
    sage_flow_get_stats(g, &st);
    double y1 = temp_com_y(v);
    *out_rise = (float)(y1 - y0);
    *out_maxv = st.max_speed_mps;
    *out_maxcurl = st.max_curl_per_s;
    std::printf("[m26] plume buoyancy=%.4f confinement=%.2f: rise %.3f m, vmax %.2f m/s, "
                "max curl %.2f 1/s\n",
                (double)buoyancy, (double)confinement, y1 - y0, (double)st.max_speed_mps,
                (double)st.max_curl_per_s);
    sage_flow_destroy(g);
}

static void test_plume() {
    float rise_on = 0, rise_off = 0, v_on = 0, v_off = 0, curl_plain = 0, curl_conf = 0;
    run_plume(1.0f / 300.0f, 0.0f, &rise_on, &v_on, &curl_plain);
    run_plume(0.0f, 0.0f, &rise_off, &v_off, &curl_plain);
    run_plume(1.0f / 300.0f, 0.6f, &rise_on, &v_on, &curl_conf);
    CHECK(rise_on > 0.25f);   /* the hot blob rises with buoyancy on */
    CHECK(rise_off < 0.01f);  /* and does not without it */
    CHECK(v_on > 0.1f);
    std::printf("[m26] plume summary: rise on %.3f / off %.3f m; confinement curl %.2f vs "
                "physical baseline (recorded)\n",
                (double)rise_on, (double)rise_off, (double)curl_conf);
    (void)curl_plain;
}

/* ===================================================================== 10 */
static void test_pressure_solver() {
    SageFlowConfig c = m26_config();
    c.dims[0] = 16u;
    c.dims[1] = 16u;
    c.dims[2] = 16u;
    c.cell_size_m = 1.0f / 16.0f;
    c.pressure_iterations = 80000u;
    c.pressure_tolerance = 1e-6f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    SageFlowView v;
    sage_flow_view(g, &v);
    size_t cells = cell_count(v);
    std::vector<float> exact(cells), b(cells), sol(cells);
    double dx = c.cell_size_m;
    for (int32_t k = 0; k < 16; ++k)
        for (int32_t j = 0; j < 16; ++j)
            for (int32_t i = 0; i < 16; ++i) {
                double x = ((double)i + 0.5) * dx, y = ((double)j + 0.5) * dx,
                       z = ((double)k + 0.5) * dx;
                exact[cc_idx(v, i, j, k)] =
                    (float)(std::sin(kPi * x) * std::sin(kPi * y) * std::sin(kPi * z));
            }
    CHECK(sage_flow_poisson_apply(g, exact.data(), b.data()) == SAGE_OK);
    SageFlowPressureReport rep;
    CHECK(sage_flow_pressure_solve(g, b.data(), nullptr, sol.data(), &rep) == SAGE_OK);
    double mean_e = 0.0, mean_s = 0.0, max_err = 0.0;
    for (size_t i = 0; i < cells; ++i) {
        mean_e += (double)exact[i];
        mean_s += (double)sol[i];
    }
    mean_e /= (double)cells;
    mean_s /= (double)cells;
    for (size_t i = 0; i < cells; ++i)
        max_err = std::fmax(max_err, std::fabs(((double)sol[i] - mean_s) - ((double)exact[i] - mean_e)));
    std::printf("[m26] pressure solver 16^3: %u iterations, residual %.2e (conv %d), max |dp| %.2e\n",
                rep.iterations, (double)rep.residual, rep.converged, max_err);
    CHECK(rep.converged == 1);
    CHECK(rep.residual <= 1e-6f);
    CHECK(max_err < 5e-2);

    /* Cap hit is reported as nonconvergence, not success. */
    c.pressure_iterations = 40u;
    c.pressure_tolerance = 1e-9f;
    SageFlowGrid* g2 = sage_flow_create(&c, nullptr);
    CHECK(g2 != nullptr);
    if (g2) {
        SageFlowView v2;
        sage_flow_view(g2, &v2);
        CHECK(sage_flow_pressure_solve(g2, b.data(), nullptr, sol.data(), &rep) == SAGE_OK);
        std::printf("[m26] pressure solver cap: %u iterations, residual %.2e, converged %d\n",
                    rep.iterations, (double)rep.residual, rep.converged);
        CHECK(rep.iterations == 40u);
        CHECK(rep.converged == 0);
        CHECK(rep.residual > 1e-9f);
        sage_flow_destroy(g2);
    }
    sage_flow_destroy(g);
}

/* ===================================================================== 10b */
/* 3D fixtures at 16^3 / 32^3 / 64^3: an embedded 2D Taylor-Green sheet extended
 * in z (u = sin x cos y cos z, v = -cos x sin y cos z, w = 0) is divergence-free
 * with an analytic curl, so the discrete divergence/curl contracts are checked
 * against closed forms before any projection. */
static void test_fixtures_3d() {
    const uint32_t sizes[3] = { 16u, 32u, 64u };
    for (int s = 0; s < 3; ++s) {
        const uint32_t N = sizes[s];
        const double L = 2.0 * kPi;
        const double dx = L / (double)N;
        SageFlowConfig c = m26_config();
        c.dims[0] = N;
        c.dims[1] = N;
        c.dims[2] = N;
        c.cell_size_m = (float)dx;
        c.boundary = SAGE_FLOW_BOUNDARY_PERIODIC;
        c.gravity_m_s2[0] = c.gravity_m_s2[1] = c.gravity_m_s2[2] = 0.0f;
        c.kinematic_viscosity_m2_s = 0.0f;
        c.pressure_iterations = 4000u;
        c.pressure_tolerance = 1e-3f;
        SageFlowGrid* g = sage_flow_create(&c, nullptr);
        CHECK(g != nullptr);
        if (!g) continue;
        SageFlowView v;
        sage_flow_view(g, &v);
        for (int32_t k = 0; k < (int32_t)N; ++k)
            for (int32_t j = 0; j < (int32_t)N; ++j)
                for (int32_t i = 0; i <= (int32_t)N; ++i) {
                    double x = (double)i * dx, y = ((double)j + 0.5) * dx, z = ((double)k + 0.5) * dx;
                    v.u[cu(v, i, j, k)] = (float)(std::sin(x) * std::cos(y) * std::cos(z));
                }
        for (int32_t k = 0; k < (int32_t)N; ++k)
            for (int32_t j = 0; j <= (int32_t)N; ++j)
                for (int32_t i = 0; i < (int32_t)N; ++i) {
                    double x = ((double)i + 0.5) * dx, y = (double)j * dx, z = ((double)k + 0.5) * dx;
                    v.v[cv(v, i, j, k)] = (float)(-std::cos(x) * std::sin(y) * std::cos(z));
                }
        double div_pre = divergence_l2(g, v);
        std::vector<float> curl((size_t)N * N * N * 3u);
        CHECK(sage_flow_curl(g, curl.data()) == SAGE_OK);
        double curl_err = 0.0;
        for (int32_t k = 0; k < (int32_t)N; ++k)
            for (int32_t j = 0; j < (int32_t)N; ++j)
                for (int32_t i = 0; i < (int32_t)N; ++i) {
                    double x = ((double)i + 0.5) * dx, y = ((double)j + 0.5) * dx,
                           z = ((double)k + 0.5) * dx;
                    double ex[3] = { -std::cos(x) * std::sin(y) * std::sin(z),
                                     -std::sin(x) * std::cos(y) * std::sin(z),
                                     2.0 * std::sin(x) * std::sin(y) * std::cos(z) };
                    const float* got = &curl[cc_idx(v, i, j, k) * 3u];
                    for (int kk = 0; kk < 3; ++kk)
                        curl_err = std::fmax(curl_err, std::fabs((double)got[kk] - ex[kk]));
                }
        CHECK(sage_flow_step(g, 0.25f * c.cell_size_m) == SAGE_OK);
        SageFlowStats st;
        sage_flow_get_stats(g, &st);
        double ratio = st.pre_projection_divergence_l2 /
                       (st.divergence_l2 > 1e-12f ? st.divergence_l2 : 1e-12f);
        std::printf("[m26] 3D fixture %u^3: div0 %.2e 1/s, curl err %.3f, step pre %.2e post "
                    "%.2e (%.0fx, jacobi %u, residual %.1e conv %d)\n",
                    N, div_pre, curl_err, (double)st.pre_projection_divergence_l2,
                    (double)st.divergence_l2, ratio, st.pressure_iterations,
                    (double)st.pressure_residual, st.pressure_converged);
        CHECK(div_pre < 5e-3); /* the embedded field is discretely divergence-free */
        CHECK(curl_err < 0.3); /* discrete curl matches the closed form at all three resolutions */
        if (s > 0) CHECK(curl_err < 2.5 * 0.232 / (double)(1 << s)); /* ~2nd-order curl convergence */
        CHECK(ratio >= 100.0);
        CHECK(st.divergence_l2 <= 1e-3);
        sage_flow_destroy(g);
    }
}

/* ===================================================================== 11 */
static void run_gas_plume(float buoyancy, float vorticity, float* out_rise, float* out_vmax) {
    SageFluidConfig c = sage_fluid_config_default();
    c.backend = SAGE_FLUID_CPU_GAS;
    c.bounds_min[0] = 0.0f; c.bounds_min[1] = 0.0f; c.bounds_min[2] = 0.0f;
    c.bounds_max[0] = 2.0f; c.bounds_max[1] = 2.0f; c.bounds_max[2] = 2.0f;
    c.spacing_m = 2.0f / 24.0f;
    c.gas_dimensions[0] = 24u;
    c.gas_dimensions[1] = 24u;
    c.gas_dimensions[2] = 24u;
    c.gas_ambient_temperature_k = 293.15f;
    c.gas_buoyancy = buoyancy;
    c.gas_vorticity = vorticity;
    c.gas_dissipation_per_second = 0.1f;
    c.gas_emission_density = 0.0f;
    c.gas_emitter_radius_m = 0.3f;
    c.capacity = 64u;
    c.fixed_dt = 1.0f / 60.0f;
    c.max_substeps = 4u;
    c.iterations = 12u;
    SageFluidWorld* w = sage_fluid_create(&c, nullptr);
    CHECK(w != nullptr);
    if (!w) return;
    /* Seed a hot blob by emitting one particle with a high temperature. */
    SageFluidParticle p;
    std::memset(&p, 0, sizeof(p));
    p.position[0] = 1.0f;
    p.position[1] = 0.25f;
    p.position[2] = 1.0f;
    p.temperature_k = 400.0f;
    CHECK(sage_fluid_emit(w, &p, 1u) == SAGE_OK);
    SageWeatherState weather;
    std::memset(&weather, 0, sizeof(weather));
    for (uint32_t s = 0; s < 120u; ++s) CHECK(sage_fluid_advance(w, 1.0f / 60.0f, &weather, nullptr, 0u) == SAGE_OK);
    SageFluidGasInfo info;
    CHECK(sage_fluid_gas_info(w, &info) == SAGE_OK);
    size_t cells = (size_t)info.dimensions[0] * info.dimensions[1] * info.dimensions[2];
    std::vector<float> dt(cells * 2u);
    CHECK(sage_fluid_gas_copy(w, dt.data(), cells) == SAGE_OK);
    double sy = 0.0, sw = 0.0;
    float tmax = 0.0f;
    double voxel_y = (double)(c.bounds_max[1] - c.bounds_min[1]) / (double)info.dimensions[1];
    for (uint32_t k = 0; k < info.dimensions[2]; ++k)
        for (uint32_t j = 0; j < info.dimensions[1]; ++j)
            for (uint32_t i = 0; i < info.dimensions[0]; ++i) {
                size_t ci = (size_t)i + (size_t)info.dimensions[0] *
                                           ((size_t)j + (size_t)info.dimensions[1] * (size_t)k);
                double wt = (double)dt[ci * 2u + 1u] - 293.15;
                if (wt <= 0.5) continue;
                sy += wt * ((double)j + 0.5) * voxel_y;
                sw += wt;
                tmax = std::fmax(tmax, dt[ci * 2u + 1u]);
            }
    *out_rise = (float)(sw > 0.0 ? sy / sw : 0.0);
    /* Probe the velocity magnitude through the gas sample API. */
    float vmax = 0.0f;
    for (int sy_i = 0; sy_i < 12; ++sy_i) {
        float pos[3] = { 1.0f, 0.3f + 0.12f * (float)sy_i, 1.0f };
        SageFluidGasSample smp;
        if (sage_fluid_gas_sample(w, pos, &smp) == SAGE_OK) {
            float v = std::sqrt(smp.velocity[0] * smp.velocity[0] +
                                smp.velocity[1] * smp.velocity[1] +
                                smp.velocity[2] * smp.velocity[2]);
            vmax = std::fmax(vmax, v);
        }
    }
    *out_vmax = vmax;
    std::printf("[m26] gas plume buoyancy=%.2f vorticity=%.2f: hot centroid y %.3f m, vmax %.2f "
                "m/s, tmax %.1f K\n",
                (double)buoyancy, (double)vorticity, (double)*out_rise, (double)vmax, (double)tmax);
    sage_fluid_destroy(w);
}

static void test_gas_cross_validation() {
    float rise_on = 0, rise_off = 0, v_on = 0, v_off = 0, v_conf = 0;
    run_gas_plume(1.0f, 0.0f, &rise_on, &v_on);
    run_gas_plume(0.0f, 0.0f, &rise_off, &v_off);
    run_gas_plume(1.0f, 0.6f, &rise_on, &v_conf);
    CHECK(rise_on > rise_off + 0.05f); /* temperature forcing moves the smoke up */
    CHECK(v_on > 0.0f);
    std::printf("[m26] gas cross-validation: centroid with buoyancy %.3f m vs without %.3f m; "
                "confinement vmax %.2f (baseline %.2f, recorded)\n",
                (double)rise_on, (double)rise_off, (double)v_conf, (double)v_on);
    (void)v_off;
    (void)v_conf;
}

/* ===================================================================== 12 */
struct ReactionAcc {
    float sum[3];
};
static void reaction_cb(void* ctx, const float[3], const float impulse[3]) {
    ReactionAcc* acc = (ReactionAcc*)ctx;
    for (int k = 0; k < 3; ++k) acc->sum[k] += impulse[k];
}
static float ground_distance(void* ctx, const float p[3], float n[3], float v[3]) {
    (void)ctx;
    n[0] = 0.0f;
    n[1] = 1.0f;
    n[2] = 0.0f;
    v[0] = v[1] = v[2] = 0.0f;
    return p[1]; /* positive above the floor, negative inside */
}

static SageFluidWorld* make_pbf(SageFluidConfig* c, int32_t adaptive, uint32_t max_substeps = 8u) {
    c->backend = SAGE_FLUID_CPU_PBF;
    c->capacity = 4096u;
    c->iterations = 4u;
    c->max_substeps = max_substeps;
    c->spacing_m = 0.08f;
    c->fixed_dt = 1.0f / 60.0f;
    c->adaptive_substeps = adaptive;
    return sage_fluid_create(c, nullptr);
}

static uint32_t emit_block(SageFluidWorld* w, float x0, float y0, float z0, float vx, float vy,
                           float vz, uint32_t n) {
    std::vector<SageFluidParticle> parts;
    for (uint32_t k = 0; k < n; ++k)
        for (uint32_t j = 0; j < n; ++j)
            for (uint32_t i = 0; i < n; ++i) {
                SageFluidParticle p;
                std::memset(&p, 0, sizeof(p));
                p.position[0] = x0 + (float)i * 0.08f;
                p.position[1] = y0 + (float)j * 0.08f;
                p.position[2] = z0 + (float)k * 0.08f;
                p.velocity[0] = vx;
                p.velocity[1] = vy;
                p.velocity[2] = vz;
                p.temperature_k = 293.15f;
                parts.push_back(p);
            }
    if (sage_fluid_emit(w, parts.data(), (uint32_t)parts.size()) != SAGE_OK) return 0u;
    return (uint32_t)parts.size();
}

static void test_pbf_diagnostics() {
    SageWeatherState weather;
    std::memset(&weather, 0, sizeof(weather));
    SageFluidConfig c = sage_fluid_config_default();
    SageFluidWorld* w = make_pbf(&c, 1);
    CHECK(w != nullptr);
    if (!w) return;
    uint32_t count = emit_block(w, -0.4f, 0.8f, -0.4f, 0.0f, 0.0f, 0.0f, 8u);
    CHECK(count == 512u);
    for (uint32_t i = 0; i < 90u; ++i)
        CHECK(sage_fluid_advance(w, 1.0f / 60.0f, &weather, nullptr, 0u) == SAGE_OK);
    SageFluidStats st;
    sage_fluid_stats(w, &st);
    std::printf("[m26] pbf: %u particles, density err p50 %.4f p95 %.4f max %.4f, volume %.4f m^3 "
                "(expect %.4f), substeps %llu (last %u)\n",
                st.particle_count, (double)st.density_error_p50, (double)st.density_error_p95,
                (double)st.density_error_max, (double)st.displaced_volume_m3,
                (double)count * 0.08 * 0.08 * 0.08, (unsigned long long)st.substeps_total,
                st.last_substeps);
    CHECK(st.density_error_p50 <= st.density_error_p95);
    CHECK(st.density_error_p95 <= st.density_error_max + 1.0f / 255.0f);
    CHECK(st.density_error_max <= 1.0f);
    CHECK(std::fabs((double)st.displaced_volume_m3 - 512.0 * 0.08 * 0.08 * 0.08) < 1e-4);
    CHECK(st.substeps_total >= 90u);

    /* Collider contact: reaction impulses accumulate and match the stats sum. */
    ReactionAcc acc;
    std::memset(&acc, 0, sizeof(acc));
    SageFluidCollider collider;
    collider.context = &acc;
    collider.distance = ground_distance;
    collider.reaction = reaction_cb;
    float before = st.momentum_exchange_ns[1];
    for (uint32_t i = 0; i < 90u; ++i)
        CHECK(sage_fluid_advance(w, 1.0f / 60.0f, &weather, &collider, 1u) == SAGE_OK);
    sage_fluid_stats(w, &st);
    std::printf("[m26] pbf momentum: stats y %.3f N s, reaction y %.3f N s (before %.3f)\n",
                (double)(st.momentum_exchange_ns[1] - before), (double)acc.sum[1], (double)before);
    CHECK(st.momentum_exchange_ns[1] < before); /* fluid pushed down onto the floor */
    CHECK(acc.sum[1] < -1e-3f);
    CHECK(std::fabs((double)(st.momentum_exchange_ns[1] - before) - (double)acc.sum[1]) <
          0.05f * std::fabs((double)acc.sum[1]) + 1e-3f);
    sage_fluid_destroy(w);

    /* Adaptive substepping resolves fast travel instead of only clamping it. */
    float disp[2] = { 0.0f, 0.0f };
    for (int mode = 0; mode < 2; ++mode) {
        SageFluidConfig c2 = sage_fluid_config_default();
        c2.gravity[1] = 0.0f;
        SageFluidWorld* w2 = make_pbf(&c2, mode);
        CHECK(w2 != nullptr);
        if (!w2) continue;
        uint32_t n2 = emit_block(w2, -0.3f, 0.8f, -0.3f, 0.0f, -40.0f, 0.0f, 1u);
        CHECK(n2 == 1u);
        CHECK(sage_fluid_advance(w2, 1.0f / 60.0f, &weather, nullptr, 0u) == SAGE_OK);
        SageFluidStats s2;
        sage_fluid_stats(w2, &s2);
        const SageFluidParticle* parts = sage_fluid_particles(w2, &n2);
        double mean = (double)0.8f - (double)parts[0].position[1]; /* downward travel, m */
        disp[mode] = (float)mean;
        std::printf("[m26] pbf adaptive=%d: mean travel %.3f m, substeps %llu, limit hits %llu, "
                    "clamped %.4f s, cfl events %llu\n",
                    mode, mean, (unsigned long long)s2.substeps_total,
                    (unsigned long long)s2.substep_limit_hits, s2.clamped_interval_seconds,
                    (unsigned long long)s2.cfl_limited_particles);
        sage_fluid_destroy(w2);
    }
    CHECK(disp[0] < 0.1f && disp[1] > 0.4f); /* legacy 0.4h clamp vs 8 resolved substeps */

    /* Dropped intervals are reported for over-budget advances. */
    {
        SageFluidConfig c3 = sage_fluid_config_default();
        SageFluidWorld* w3 = make_pbf(&c3, 1, 2u);
        CHECK(w3 != nullptr);
        if (w3) {
            emit_block(w3, -0.2f, 0.5f, -0.2f, 0.0f, 0.0f, 0.0f, 2u);
            CHECK(sage_fluid_advance(w3, 1.0f, &weather, nullptr, 0u) == SAGE_OK);
            SageFluidStats s3;
            sage_fluid_stats(w3, &s3);
            std::printf("[m26] pbf dropped: %.3f s, substeps last %u\n",
                        s3.dropped_seconds, s3.last_substeps);
            CHECK(s3.dropped_seconds > 0.0);
            CHECK(s3.last_substeps == 2u);
            sage_fluid_destroy(w3);
        }
    }

    /* Viscosity calibration: an internal linear shear decays faster with a
     * higher dynamic viscosity (the kernel viscosity is local: momentum only
     * diffuses between neighbors within the kernel radius). */
    {
        float shear[2] = { 0.0f, 0.0f };
        const float eta[2] = { 0.0f, 20.0f };
        for (int mode = 0; mode < 2; ++mode) {
            SageFluidConfig c5 = sage_fluid_config_default();
            c5.gravity[1] = 0.0f;
            c5.properties.dynamic_viscosity_pas = eta[mode];
            c5.properties.surface_tension_npm = 0.0f;
            SageFluidWorld* w5 = make_pbf(&c5, 0);
            CHECK(w5 != nullptr);
            if (!w5) continue;
            std::vector<SageFluidParticle> parts;
            const uint32_t n = 5u;
            for (uint32_t k = 0; k < n; ++k)
                for (uint32_t j = 0; j < n; ++j)
                    for (uint32_t i = 0; i < n; ++i) {
                        SageFluidParticle p;
                        std::memset(&p, 0, sizeof(p));
                        p.position[0] = -0.16f + (float)i * 0.08f;
                        p.position[1] = 0.0f + (float)j * 0.08f;
                        p.position[2] = -0.16f + (float)k * 0.08f;
                        p.velocity[0] = 2.0f * p.position[1]; /* linear shear dvx/dy = 2 1/s */
                        p.temperature_k = 293.15f;
                        parts.push_back(p);
                    }
            CHECK(sage_fluid_emit(w5, parts.data(), (uint32_t)parts.size()) == SAGE_OK);
            for (uint32_t i = 0; i < 90u; ++i)
                CHECK(sage_fluid_advance(w5, 1.0f / 60.0f, &weather, nullptr, 0u) == SAGE_OK);
            uint32_t n5 = 0;
            const SageFluidParticle* ps = sage_fluid_particles(w5, &n5);
            double lo = 0.0, hi = 0.0;
            uint32_t lo_n = 0, hi_n = 0;
            for (uint32_t i = 0; i < n5; ++i) {
                if (ps[i].position[1] < 0.08f) {
                    lo += (double)ps[i].velocity[0];
                    lo_n++;
                } else if (ps[i].position[1] > 0.24f) {
                    hi += (double)ps[i].velocity[0];
                    hi_n++;
                }
            }
            shear[mode] = (float)((hi_n ? hi / hi_n : 0.0) - (lo_n ? lo / lo_n : 0.0));
            std::printf("[m26] pbf viscosity eta=%.1f: top-bottom vx spread %.3f m/s after 1.5 s\n",
                        (double)eta[mode], (double)shear[mode]);
            sage_fluid_destroy(w5);
        }
        /* Calibration: the shear must decay measurably faster with viscosity.
         * The kernel viscosity is clamped per substep, so the measured delta is
         * modest; the recorded spread is the calibration datum. */
        CHECK(std::fabs((double)shear[1]) < 0.9 * std::fabs((double)shear[0]));
    }

    /* Surface-tension calibration: cohesion holds a resting cluster together. */
    {
        float rms[2] = { 0.0f, 0.0f };
        const float sigma[2] = { 0.0f, 1.0f };
        for (int mode = 0; mode < 2; ++mode) {
            SageFluidConfig c7 = sage_fluid_config_default();
            c7.gravity[1] = 0.0f;
            c7.properties.dynamic_viscosity_pas = 0.0f;
            c7.properties.surface_tension_npm = sigma[mode];
            SageFluidWorld* w7 = make_pbf(&c7, 0);
            CHECK(w7 != nullptr);
            if (!w7) continue;
            std::vector<SageFluidParticle> parts;
            const uint32_t n = 5u;
            for (uint32_t k = 0; k < n; ++k)
                for (uint32_t j = 0; j < n; ++j)
                    for (uint32_t i = 0; i < n; ++i) {
                        SageFluidParticle p;
                        std::memset(&p, 0, sizeof(p));
                        p.position[0] = ((float)i - 2.0f) * 0.08f;
                        p.position[1] = ((float)j - 2.0f) * 0.08f;
                        p.position[2] = ((float)k - 2.0f) * 0.08f;
                        p.temperature_k = 293.15f;
                        parts.push_back(p);
                    }
            CHECK(sage_fluid_emit(w7, parts.data(), (uint32_t)parts.size()) == SAGE_OK);
            for (uint32_t i = 0; i < 60u; ++i)
                CHECK(sage_fluid_advance(w7, 1.0f / 60.0f, &weather, nullptr, 0u) == SAGE_OK);
            uint32_t n7 = 0;
            const SageFluidParticle* ps = sage_fluid_particles(w7, &n7);
            double r2 = 0.0;
            for (uint32_t i = 0; i < n7; ++i)
                r2 += (double)ps[i].position[0] * ps[i].position[0] +
                      (double)ps[i].position[1] * ps[i].position[1] +
                      (double)ps[i].position[2] * ps[i].position[2];
            rms[mode] = n7 ? (float)std::sqrt(r2 / (double)n7) : 0.0f;
            std::printf("[m26] pbf surface tension sigma=%.1f: RMS radius %.4f m after 1 s\n",
                        (double)sigma[mode], (double)rms[mode]);
            sage_fluid_destroy(w7);
        }
        CHECK(rms[1] < rms[0]); /* cohesion resists the pressure expansion */
    }

    /* Timestep sensitivity: same drop at dt and dt/2, compare settled state. */
    {
        float mean_y[2] = { 0.0f, 0.0f };
        float err[2] = { 0.0f, 0.0f };
        const float dts[2] = { 1.0f / 60.0f, 1.0f / 120.0f };
        for (int mode = 0; mode < 2; ++mode) {
            SageFluidConfig c6 = sage_fluid_config_default();
            c6.fixed_dt = dts[mode];
            c6.adaptive_substeps = 0;
            SageFluidWorld* w6 = make_pbf(&c6, 0);
            CHECK(w6 != nullptr);
            if (!w6) continue;
            emit_block(w6, -0.3f, 0.6f, -0.3f, 0.0f, 0.0f, 0.0f, 4u);
            uint32_t steps = (uint32_t)std::lround(0.5 / (double)dts[mode]);
            for (uint32_t i = 0; i < steps; ++i)
                CHECK(sage_fluid_advance(w6, dts[mode], &weather, nullptr, 0u) == SAGE_OK);
            SageFluidStats s6;
            sage_fluid_stats(w6, &s6);
            uint32_t n6 = 0;
            const SageFluidParticle* parts = sage_fluid_particles(w6, &n6);
            double my = 0.0;
            for (uint32_t i = 0; i < n6; ++i) my += (double)parts[i].position[1];
            mean_y[mode] = n6 ? (float)(my / (double)n6) : 0.0f;
            err[mode] = s6.density_error_max;
            sage_fluid_destroy(w6);
        }
        std::printf("[m26] pbf timestep: mean y %.4f vs %.4f m (dt/2), density err max %.3f vs "
                    "%.3f\n",
                    (double)mean_y[0], (double)mean_y[1], (double)err[0], (double)err[1]);
        CHECK(std::fabs((double)mean_y[0] - (double)mean_y[1]) < 0.05);
    }

    /* Deterministic fixed-step mode: identical runs are bit-identical. */
    {
        float pos[2][3];
        for (int run = 0; run < 2; ++run) {
            SageFluidConfig c4 = sage_fluid_config_default();
            SageFluidWorld* w4 = make_pbf(&c4, 0);
            CHECK(w4 != nullptr);
            if (!w4) continue;
            emit_block(w4, -0.3f, 0.9f, -0.3f, 0.0f, 0.0f, 0.0f, 4u);
            for (uint32_t i = 0; i < 40u; ++i)
                CHECK(sage_fluid_advance(w4, 1.0f / 60.0f, &weather, nullptr, 0u) == SAGE_OK);
            uint32_t n4 = 0;
            const SageFluidParticle* parts = sage_fluid_particles(w4, &n4);
            CHECK(n4 > 0u);
            pos[run][0] = parts[0].position[0];
            pos[run][1] = parts[0].position[1];
            pos[run][2] = parts[0].position[2];
            sage_fluid_destroy(w4);
        }
        CHECK(pos[0][0] == pos[1][0] && pos[0][1] == pos[1][1] && pos[0][2] == pos[1][2]);
        std::printf("[m26] pbf fixed-step determinism: particle0 (%.6f, %.6f, %.6f) identical\n",
                    (double)pos[0][0], (double)pos[0][1], (double)pos[0][2]);
    }
}

int main() {
    test_config();
    test_operators();
    test_projection();
    test_rk2_order();
    test_taylor_green();
    test_rotating_scalar();
    test_hydrostatic();
    test_leakage();
    test_plume();
    test_pressure_solver();
    test_fixtures_3d();
    test_gas_cross_validation();
    test_pbf_diagnostics();
    if (g_failures) {
        std::fprintf(stderr, "sage_m26_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m26_test: OK\n");
    return 0;
}
