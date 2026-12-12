/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M27 Pressure Solver Portfolio & Scalable Projection gate.
 *
 *  1. Operator contract: sage_pressure_apply is sage_flow's operator (walls and
 *     periodic, with solids), symmetric and negative semi-definite with AIR
 *     cells and variable coefficients.
 *  2. Manufactured-pressure suite: every applicable backend solves the same
 *     problems (periodic, obstacle, variable coefficient, disconnected
 *     islands, free surface) to the same residual and agrees with the
 *     manufactured or reference solution.
 *  3. FFT: 1e-5 relative L2 agreement on nonzero periodic modes (radix-2 and
 *     Bluestein lengths) and explicit rejection of walls, obstacles, AIR and
 *     variable coefficients.
 *  4. SOR: omega derived from the operator (Lanczos rho_J vs analytic), the
 *     measured iteration minimum, and rejection of inadmissible omega.
 *  5. Monitoring: budgets, stagnation, failure policies, run-to-cap,
 *     invalid input, warm start and its invalidation, determinism.
 *  6. sage_flow integration: every backend projects a cavity; FFT is refused
 *     for walls/solids; failed solves and warm-start invalidations are counted.
 *  7. Memory: workspace accounting matches the allocator; no leaks.
 *  8. GPU (when a Vulkan device exists): VK_PCG_MG joins the suite and the
 *     flow cavity above, agrees with the CPU PCG-MG, refines past fp32 in
 *     double, honours budgets, warm start and topology invalidation, and is
 *     rejected without a device.
 */
#include "sage/sage_flow.h"
#include "sage/sage_pressure.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_failures = 0;
static SageGpuDevice* g_gpu = nullptr; /* Vulkan device for VK_PCG_MG, or null */

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

static const double kPi = 3.14159265358979323846;

struct Lcg {
    uint32_t s = 12345u;
    float next() {
        s = s * 1664525u + 1013904223u;
        return (float)((s >> 8) & 0xFFFFFFu) / 16777216.0f;
    }
};

/* A problem plus the storage it borrows. */
struct Prob {
    SagePressureProblem pb{};
    std::vector<uint8_t> types;
    std::vector<float> fc[3];
    size_t cells() const { return (size_t)pb.dims[0] * pb.dims[1] * pb.dims[2]; }
    size_t idx(uint32_t i, uint32_t j, uint32_t k) const {
        return (size_t)i + (size_t)pb.dims[0] * ((size_t)j + (size_t)pb.dims[1] * k);
    }
    void init(uint32_t nx, uint32_t ny, uint32_t nz, SagePressureBoundary b, float dx = 0.1f) {
        pb = SagePressureProblem{};
        pb.dims[0] = nx;
        pb.dims[1] = ny;
        pb.dims[2] = nz;
        pb.cell_size_m = dx;
        pb.boundary[0] = pb.boundary[1] = pb.boundary[2] = b;
        types.assign((size_t)nx * ny * nz, (uint8_t)SAGE_PRESSURE_CELL_FLUID);
        pb.cell_type = types.data();
        for (int a = 0; a < 3; ++a) {
            fc[a].clear();
            pb.face_coeff[a] = nullptr;
        }
    }
    void use_coeffs() {
        for (int a = 0; a < 3; ++a) {
            size_t n = (size_t)(pb.dims[0] + (a == 0)) * (pb.dims[1] + (a == 1)) * (pb.dims[2] + (a == 2));
            fc[a].assign(n, 1.0f);
            pb.face_coeff[a] = fc[a].data();
        }
    }
    size_t face(int a, uint32_t i, uint32_t j, uint32_t k) const {
        const size_t nx = pb.dims[0], ny = pb.dims[1];
        if (a == 0) return (size_t)i + (nx + 1u) * ((size_t)j + ny * k);
        if (a == 1) return (size_t)i + nx * ((size_t)j + (ny + 1u) * k);
        return (size_t)i + nx * ((size_t)j + ny * k);
    }
};

static double dotd(const std::vector<float>& a, const std::vector<float>& b) {
    double s = 0.0;
    for (size_t i = 0; i < a.size(); ++i) s += (double)a[i] * (double)b[i];
    return s;
}

/* Relative L2 difference over FLUID cells after removing each listed island's
 * mean from both fields (gauge). island[c] = -1 for non-fluid cells; a
 * negative `gauge` disables the mean removal (Dirichlet problems). */
static double rel_l2(const Prob& P, const std::vector<float>& a, const std::vector<float>& b,
                     const std::vector<int>& island, int islands, bool gauge) {
    std::vector<double> ma(islands > 0 ? islands : 1, 0.0), mb(ma.size(), 0.0), cnt(ma.size(), 0.0);
    if (gauge) {
        for (size_t c = 0; c < P.cells(); ++c) {
            if (island[c] < 0) continue;
            ma[island[c]] += a[c];
            mb[island[c]] += b[c];
            cnt[island[c]] += 1.0;
        }
        for (size_t l = 0; l < ma.size(); ++l)
            if (cnt[l] > 0.0) {
                ma[l] /= cnt[l];
                mb[l] /= cnt[l];
            }
    }
    double num = 0.0, den = 0.0;
    for (size_t c = 0; c < P.cells(); ++c) {
        if (island[c] < 0) continue;
        double da = (double)a[c] - (gauge ? ma[island[c]] : 0.0);
        double db = (double)b[c] - (gauge ? mb[island[c]] : 0.0);
        num += (da - db) * (da - db);
        den += db * db;
    }
    return den > 0.0 ? std::sqrt(num / den) : std::sqrt(num);
}

static std::vector<int> one_island(const Prob& P) {
    std::vector<int> isl(P.cells(), -1);
    for (size_t c = 0; c < P.cells(); ++c)
        if (P.types[c] == SAGE_PRESSURE_CELL_FLUID) isl[c] = 0;
    return isl;
}

static SagePressureReport solve(SagePressureSolverKind kind, const Prob& P,
                                const std::vector<float>& rhs, std::vector<float>& out,
                                float tol = 1e-6f, uint32_t cap = 0u, SageResult* rc_out = nullptr) {
    SagePressureConfig c = sage_pressure_config_default();
    c.solver = kind;
    c.tolerance = tol;
    c.max_iterations = cap;
    c.gpu = g_gpu;
    SagePressureSolver* s = sage_pressure_create(&c, nullptr);
    SagePressureReport rep{};
    CHECK(s != nullptr);
    out.assign(P.cells(), 0.0f);
    SageResult rc = s ? sage_pressure_solve(s, &P.pb, rhs.data(), out.data(), &rep) : SAGE_ERR_NOMEM;
    if (rc_out) *rc_out = rc;
    sage_pressure_destroy(s);
    return rep;
}

static const SagePressureSolverKind kIterative[] = {
    SAGE_PRESSURE_SOLVER_JACOBI, SAGE_PRESSURE_SOLVER_RBGS,      SAGE_PRESSURE_SOLVER_SOR,
    SAGE_PRESSURE_SOLVER_CG,     SAGE_PRESSURE_SOLVER_PCG_MIC0, SAGE_PRESSURE_SOLVER_PCG_MG};

/* ===================================================================== 1 */
static void test_operator() {
    /* Shared with sage_flow, walls and periodic, with a solid block. */
    for (int mode = 0; mode < 2; ++mode) {
        SageFlowConfig fc = sage_flow_config_default();
        fc.dims[0] = 12u;
        fc.dims[1] = 10u;
        fc.dims[2] = 8u;
        fc.boundary = mode ? SAGE_FLOW_BOUNDARY_PERIODIC : SAGE_FLOW_BOUNDARY_WALLS;
        SageFlowGrid* g = sage_flow_create(&fc, nullptr);
        CHECK(g != nullptr);
        if (!g) continue;
        for (uint32_t k = 2; k < 5; ++k)
            for (uint32_t j = 3; j < 6; ++j)
                for (uint32_t i = 0; i < 3; ++i) /* touches the x seam in periodic mode */
                    CHECK(sage_flow_set_solid_cell(g, i, j, k, 1) == SAGE_OK);
        SageFlowView v;
        CHECK(sage_flow_view(g, &v) == SAGE_OK);
        Prob P;
        P.init(12, 10, 8, mode ? SAGE_PRESSURE_BOUNDARY_PERIODIC : SAGE_PRESSURE_BOUNDARY_WALL);
        for (size_t c = 0; c < P.cells(); ++c) P.types[c] = v.solid[c];
        std::vector<float> p(P.cells()), a(P.cells()), b(P.cells());
        Lcg rng;
        for (auto& x : p) x = rng.next() * 2.0f - 1.0f;
        CHECK(sage_flow_poisson_apply(g, p.data(), a.data()) == SAGE_OK);
        CHECK(sage_pressure_apply(&P.pb, p.data(), b.data()) == SAGE_OK);
        double md = 0.0;
        for (size_t c = 0; c < P.cells(); ++c) md = std::fmax(md, std::fabs((double)a[c] - b[c]));
        std::printf("[m27] operator shared with sage_flow (%s, solids): max |diff| %.1e\n",
                    mode ? "periodic" : "walls", md);
        CHECK(md == 0.0);
        sage_flow_destroy(g);
    }
    /* Symmetric, negative semi-definite: variable coefficients, AIR, solids, mixed axes. */
    Prob P;
    P.init(9, 7, 6, SAGE_PRESSURE_BOUNDARY_WALL);
    P.pb.boundary[0] = SAGE_PRESSURE_BOUNDARY_PERIODIC;
    P.use_coeffs();
    Lcg rng;
    for (int a = 0; a < 3; ++a)
        for (auto& f : P.fc[a]) f = 0.05f + rng.next() * 3.0f;
    for (uint32_t i = 0; i < 9; ++i)
        for (uint32_t j = 5; j < 7; ++j) P.types[P.idx(i, j, 2)] = SAGE_PRESSURE_CELL_AIR;
    P.types[P.idx(4, 2, 3)] = SAGE_PRESSURE_CELL_SOLID;
    P.types[P.idx(5, 2, 3)] = SAGE_PRESSURE_CELL_SOLID;
    std::vector<float> x(P.cells()), y(P.cells()), ax(P.cells()), ay(P.cells());
    for (size_t c = 0; c < P.cells(); ++c) {
        x[c] = P.types[c] ? 0.0f : rng.next() - 0.5f;
        y[c] = P.types[c] ? 0.0f : rng.next() - 0.5f;
    }
    CHECK(sage_pressure_apply(&P.pb, x.data(), ax.data()) == SAGE_OK);
    CHECK(sage_pressure_apply(&P.pb, y.data(), ay.data()) == SAGE_OK);
    double xay = dotd(x, ay), yax = dotd(y, ax), xax = dotd(x, ax);
    std::printf("[m27] operator symmetry |x.Ay - y.Ax| %.2e (scale %.2e), x.Ax %.3e (<= 0)\n",
                std::fabs(xay - yax), std::fabs(xay), xax);
    CHECK(std::fabs(xay - yax) <= 1e-5 * std::fabs(xay) + 1e-6);
    CHECK(xax < 0.0);
    /* Validation. */
    P.fc[1][3] = -1.0f;
    CHECK(sage_pressure_problem_validate(&P.pb) == SAGE_ERR_ARGUMENT);
    P.fc[1][3] = NAN;
    CHECK(sage_pressure_problem_validate(&P.pb) == SAGE_ERR_ARGUMENT);
    P.fc[1][3] = 1.0f;
    P.types[0] = 7u;
    CHECK(sage_pressure_problem_validate(&P.pb) == SAGE_ERR_ARGUMENT);
    P.types[0] = 0u;
    P.pb.cell_size_m = 0.0f;
    CHECK(sage_pressure_problem_validate(&P.pb) == SAGE_ERR_ARGUMENT);
}

/* ===================================================================== 2 */
struct Case {
    const char* name;
    Prob P;
    std::vector<float> rhs, ref;     /* ref = manufactured solution (or empty) */
    std::vector<int> island;
    int islands = 1;
    bool gauge = true;               /* singular problem (compare modulo island means) */
    bool fft = false;
};

static float smooth_field(uint32_t i, uint32_t j, uint32_t k, const Prob& P) {
    double x = (i + 0.5) / P.pb.dims[0], y = (j + 0.5) / P.pb.dims[1], z = (k + 0.5) / P.pb.dims[2];
    return (float)(std::sin(2.0 * kPi * x) * std::cos(2.0 * kPi * y) + 0.5 * std::cos(2.0 * kPi * z) +
                   0.3 * x * y);
}

static void manufacture(Case& cs) {
    Prob& P = cs.P;
    cs.ref.assign(P.cells(), 0.0f);
    for (uint32_t k = 0; k < P.pb.dims[2]; ++k)
        for (uint32_t j = 0; j < P.pb.dims[1]; ++j)
            for (uint32_t i = 0; i < P.pb.dims[0]; ++i) {
                size_t c = P.idx(i, j, k);
                cs.ref[c] = P.types[c] == SAGE_PRESSURE_CELL_FLUID ? smooth_field(i, j, k, P) : 0.0f;
            }
    cs.rhs.assign(P.cells(), 0.0f);
    CHECK(sage_pressure_apply(&P.pb, cs.ref.data(), cs.rhs.data()) == SAGE_OK);
}

static std::vector<Case> build_cases() {
    std::vector<Case> v;
    { /* periodic, non-power-of-two (Bluestein) */
        Case c;
        c.name = "periodic 24x20x12";
        c.P.init(24, 20, 12, SAGE_PRESSURE_BOUNDARY_PERIODIC);
        manufacture(c);
        c.island = one_island(c.P);
        c.fft = true;
        v.push_back(std::move(c));
    }
    { /* walls + sphere obstacle */
        Case c;
        c.name = "walls 24^3 + sphere";
        c.P.init(24, 24, 24, SAGE_PRESSURE_BOUNDARY_WALL);
        for (uint32_t k = 0; k < 24; ++k)
            for (uint32_t j = 0; j < 24; ++j)
                for (uint32_t i = 0; i < 24; ++i) {
                    double dx = i - 11.5, dy = j - 9.5, dz = k - 12.5;
                    if (dx * dx + dy * dy + dz * dz < 36.0) c.P.types[c.P.idx(i, j, k)] = SAGE_PRESSURE_CELL_SOLID;
                }
        manufacture(c);
        c.island = one_island(c.P);
        v.push_back(std::move(c));
    }
    { /* variable coefficient: two-phase layer, beta = 1/rho with rho ratio 1:100 */
        Case c;
        c.name = "walls 16^3 variable 1:100";
        c.P.init(16, 16, 16, SAGE_PRESSURE_BOUNDARY_WALL);
        c.P.use_coeffs();
        for (int a = 0; a < 3; ++a)
            for (uint32_t k = 0; k < 16u + (a == 2); ++k)
                for (uint32_t j = 0; j < 16u + (a == 1); ++j)
                    for (uint32_t i = 0; i < 16u + (a == 0); ++i) {
                        double yf = a == 1 ? (double)j : j + 0.5; /* face height in cells */
                        float beta = yf < 8.0 ? 1.0f / 100.0f : 1.0f; /* heavy below, light above */
                        beta *= 1.0f + 0.25f * (float)std::sin(0.7 * i + 0.3 * k);
                        c.P.fc[a][c.P.face(a, i, j, k)] = beta;
                    }
        manufacture(c);
        c.island = one_island(c.P);
        v.push_back(std::move(c));
    }
    { /* disconnected: two chambers + a sealed pocket; random rhs with nonzero island means */
        Case c;
        c.name = "walls 20^3 three islands";
        c.P.init(20, 20, 20, SAGE_PRESSURE_BOUNDARY_WALL);
        Prob& P = c.P;
        for (uint32_t k = 0; k < 20; ++k)
            for (uint32_t j = 0; j < 20; ++j) P.types[P.idx(9, j, k)] = SAGE_PRESSURE_CELL_SOLID;
        for (uint32_t k = 12; k < 18; ++k) /* shell around a 4^3 pocket in the right chamber */
            for (uint32_t j = 12; j < 18; ++j)
                for (uint32_t i = 12; i < 18; ++i) {
                    bool inner = i > 12 && i < 17 && j > 12 && j < 17 && k > 12 && k < 17;
                    if (!inner) P.types[P.idx(i, j, k)] = SAGE_PRESSURE_CELL_SOLID;
                }
        c.island.assign(P.cells(), -1);
        for (uint32_t k = 0; k < 20; ++k)
            for (uint32_t j = 0; j < 20; ++j)
                for (uint32_t i = 0; i < 20; ++i) {
                    size_t id = P.idx(i, j, k);
                    if (P.types[id]) continue;
                    bool inner = i > 12 && i < 17 && j > 12 && j < 17 && k > 12 && k < 17;
                    c.island[id] = i < 9 ? 0 : (inner ? 2 : 1);
                }
        c.islands = 3;
        Lcg rng;
        c.rhs.assign(P.cells(), 0.0f);
        for (size_t id = 0; id < P.cells(); ++id)
            if (!P.types[id]) c.rhs[id] = (rng.next() - 0.3f) * 50.0f + (c.island[id] == 2 ? 30.0f : 0.0f);
        v.push_back(std::move(c));
    }
    { /* free surface: AIR (Dirichlet 0) over a pool with a submerged block, 2D slice */
        Case c;
        c.name = "walls 48x48 free surface";
        c.P.init(48, 48, 1, SAGE_PRESSURE_BOUNDARY_WALL);
        Prob& P = c.P;
        for (uint32_t j = 36; j < 48; ++j)
            for (uint32_t i = 0; i < 48; ++i) P.types[P.idx(i, j, 0)] = SAGE_PRESSURE_CELL_AIR;
        for (uint32_t j = 10; j < 16; ++j)
            for (uint32_t i = 20; i < 30; ++i) P.types[P.idx(i, j, 0)] = SAGE_PRESSURE_CELL_SOLID;
        manufacture(c);
        c.island = one_island(P);
        c.gauge = false;
        v.push_back(std::move(c));
    }
    return v;
}

static void test_suite() {
    std::vector<Case> cases = build_cases();
    for (Case& cs : cases) {
        std::vector<float> reference;
        bool have_ref = !cs.ref.empty();
        if (!have_ref) { /* disconnected case: PCG-MG at a tight tolerance is the reference */
            SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_PCG_MG, cs.P, cs.rhs, reference, 1e-10f);
            CHECK(r.converged == 1);
            CHECK(r.islands == 3u && r.singular_islands == 3u);
            CHECK(r.rhs_mean_removed > 1.0f);
            std::printf("[m27] %s: islands %u (singular %u), largest island rhs mean removed %.2f\n",
                        cs.name, r.islands, r.singular_islands, r.rhs_mean_removed);
        }
        for (SagePressureSolverKind k : kIterative) {
            std::vector<float> out;
            SagePressureReport r = solve(k, cs.P, cs.rhs, out, 1e-6f, 400000u);
            double err = rel_l2(cs.P, out, have_ref ? cs.ref : reference, cs.island, cs.islands, cs.gauge);
            std::printf("[m27] %-26s %-8s %-10s it %6u residual %.2e err %.2e\n", cs.name,
                        sage_pressure_solver_name(k), sage_pressure_status_name(r.status), r.iterations,
                        (double)r.residual, err);
            CHECK(r.status == SAGE_PRESSURE_CONVERGED && r.converged == 1);
            CHECK(r.residual <= 1e-6f);
            CHECK(err < 2e-3);
            CHECK(r.solver == k);
        }
        if (g_gpu) {
            std::vector<float> out;
            SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_VK_PCG_MG, cs.P, cs.rhs, out, 1e-6f);
            double err = rel_l2(cs.P, out, have_ref ? cs.ref : reference, cs.island, cs.islands, cs.gauge);
            std::printf("[m27] %-26s %-8s %-10s it %6u residual %.2e err %.2e (refinements %u, gpu %.2f MiB)\n",
                        cs.name, "vk-mg", sage_pressure_status_name(r.status), r.iterations, (double)r.residual,
                        err, r.refinements, r.gpu_bytes / 1048576.0);
            CHECK(r.status == SAGE_PRESSURE_CONVERGED && r.converged == 1);
            CHECK(r.residual <= 1e-6f && err < 2e-3);
            CHECK(r.refinements >= 1u && r.gpu_bytes > 0u);
        }
        if (cs.fft) {
            std::vector<float> out;
            SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_FFT, cs.P, cs.rhs, out);
            double err = rel_l2(cs.P, out, cs.ref, cs.island, 1, true);
            std::printf("[m27] %-26s %-8s %-10s it %6u residual %.2e err %.2e\n", cs.name, "fft",
                        sage_pressure_status_name(r.status), r.iterations, (double)r.residual, err);
            CHECK(r.converged == 1 && err < 2e-3);
        } else {
            std::vector<float> out;
            SageResult rc;
            SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_FFT, cs.P, cs.rhs, out, 1e-6f, 0u, &rc);
            CHECK(rc == SAGE_ERR_UNSUPPORTED && r.status == SAGE_PRESSURE_REJECTED && r.converged == 0);
        }
        /* AUTO picks FFT where eligible, else PCG-MG. */
        std::vector<float> out;
        SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_AUTO, cs.P, cs.rhs, out);
        CHECK(r.solver == (cs.fft ? SAGE_PRESSURE_SOLVER_FFT : SAGE_PRESSURE_SOLVER_PCG_MG));
        CHECK(r.converged == 1);
    }
}

/* ===================================================================== 3 */
static void fft_modes(uint32_t nx, uint32_t ny, uint32_t nz) {
    Prob P;
    P.init(nx, ny, nz, SAGE_PRESSURE_BOUNDARY_PERIODIC, 0.05f);
    const double dx = P.pb.cell_size_m;
    /* Discrete eigenfunctions: A p = -lambda p / dx^2 exactly. */
    struct Mode { int kx, ky, kz; double amp, phase; } modes[] = {
        {1, 0, 0, 1.0, 0.0}, {2, 3, 1, 0.5, 0.7}, {0, 1, 2, -0.8, 1.3}, {3, 2, 3, 0.25, 2.1}};
    std::vector<float> ref(P.cells()), rhs(P.cells());
    for (uint32_t k = 0; k < nz; ++k)
        for (uint32_t j = 0; j < ny; ++j)
            for (uint32_t i = 0; i < nx; ++i) {
                double p = 0.0, b = 0.0;
                for (const Mode& m : modes) {
                    double th = 2.0 * kPi * (m.kx * (double)i / nx + m.ky * (double)j / ny + m.kz * (double)k / nz) + m.phase;
                    double lam = (2.0 - 2.0 * std::cos(2.0 * kPi * m.kx / nx)) +
                                 (nz > 0 ? (2.0 - 2.0 * std::cos(2.0 * kPi * m.ky / ny)) : 0.0) +
                                 (2.0 - 2.0 * std::cos(2.0 * kPi * m.kz / nz));
                    p += m.amp * std::cos(th);
                    b += -m.amp * lam / (dx * dx) * std::cos(th);
                }
                ref[P.idx(i, j, k)] = (float)p;
                rhs[P.idx(i, j, k)] = (float)b;
            }
    std::vector<float> out, mg;
    SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_FFT, P, rhs, out);
    SagePressureReport rm = solve(SAGE_PRESSURE_SOLVER_PCG_MG, P, rhs, mg, 1e-9f);
    std::vector<int> isl = one_island(P);
    double e_ana = rel_l2(P, out, ref, isl, 1, true), e_ref = rel_l2(P, out, mg, isl, 1, true);
    std::printf("[m27] fft %ux%ux%u (%s): residual %.2e, rel L2 vs analytic %.2e, vs PCG-MG reference %.2e\n",
                nx, ny, nz, ((nx & (nx - 1)) || (ny & (ny - 1)) || (nz & (nz - 1))) ? "bluestein" : "radix-2",
                (double)r.residual, e_ana, e_ref);
    CHECK(r.converged == 1 && r.iterations == 1u && r.solver == SAGE_PRESSURE_SOLVER_FFT);
    CHECK(rm.converged == 1);
    CHECK(e_ana < 1e-5);
    CHECK(e_ref < 1e-5);
}

static void test_fft() {
    fft_modes(32, 32, 32);
    fft_modes(24, 20, 18);
    fft_modes(64, 64, 64);
    /* 2D slice (one-cell axis). */
    {
        Prob P;
        P.init(40, 32, 1, SAGE_PRESSURE_BOUNDARY_PERIODIC);
        std::vector<float> ref(P.cells()), rhs(P.cells()), out;
        for (uint32_t j = 0; j < 32; ++j)
            for (uint32_t i = 0; i < 40; ++i) ref[P.idx(i, j, 0)] = (float)std::sin(2 * kPi * i / 40.0 + 2 * kPi * 3 * j / 32.0);
        CHECK(sage_pressure_apply(&P.pb, ref.data(), rhs.data()) == SAGE_OK);
        SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_FFT, P, rhs, out);
        double e = rel_l2(P, out, ref, one_island(P), 1, true);
        std::printf("[m27] fft 40x32 slice: rel L2 %.2e\n", e);
        CHECK(r.converged == 1 && e < 1e-5);
    }
    /* Rejections, with the reason and an untouched output. */
    struct Rej { const char* name; SagePressureReject want; } rej[] = {
        {"walls", SAGE_PRESSURE_REJECT_NOT_PERIODIC},  {"mixed axes", SAGE_PRESSURE_REJECT_NOT_PERIODIC},
        {"obstacle", SAGE_PRESSURE_REJECT_OBSTACLES},  {"air", SAGE_PRESSURE_REJECT_DIRICHLET},
        {"variable", SAGE_PRESSURE_REJECT_VARIABLE_COEFFICIENT}};
    for (int t = 0; t < 5; ++t) {
        Prob P;
        P.init(16, 16, 16, SAGE_PRESSURE_BOUNDARY_PERIODIC);
        if (t == 0) P.pb.boundary[0] = P.pb.boundary[1] = P.pb.boundary[2] = SAGE_PRESSURE_BOUNDARY_WALL;
        if (t == 1) P.pb.boundary[1] = SAGE_PRESSURE_BOUNDARY_WALL;
        if (t == 2) P.types[P.idx(3, 3, 3)] = SAGE_PRESSURE_CELL_SOLID;
        if (t == 3) P.types[P.idx(3, 3, 3)] = SAGE_PRESSURE_CELL_AIR;
        if (t == 4) {
            P.use_coeffs();
            P.fc[2][P.face(2, 4, 4, 4)] = 0.5f;
        }
        SagePressureReject why = SAGE_PRESSURE_REJECT_NONE;
        CHECK(sage_pressure_supports(SAGE_PRESSURE_SOLVER_FFT, &P.pb, &why) == 0 && why == rej[t].want);
        std::vector<float> rhs(P.cells(), 0.0f), out(P.cells(), 42.0f);
        rhs[5] = 1.0f;
        rhs[9] = -1.0f;
        SagePressureConfig c = sage_pressure_config_default();
        c.solver = SAGE_PRESSURE_SOLVER_FFT;
        SagePressureSolver* s = sage_pressure_create(&c, nullptr);
        SagePressureReport r{};
        SageResult rc = sage_pressure_solve(s, &P.pb, rhs.data(), out.data(), &r);
        bool untouched = true;
        for (float x : out) untouched = untouched && x == 42.0f;
        std::printf("[m27] fft rejects %-10s -> reason %d, status %s, output untouched %d\n", rej[t].name,
                    (int)r.reject_reason, sage_pressure_status_name(r.status), (int)untouched);
        CHECK(rc == SAGE_ERR_UNSUPPORTED && r.status == SAGE_PRESSURE_REJECTED && r.reject_reason == rej[t].want);
        CHECK(untouched && r.converged == 0);
        /* Every iterative backend accepts the same problem. */
        SagePressureReject w2;
        for (SagePressureSolverKind k : kIterative) CHECK(sage_pressure_supports(k, &P.pb, &w2) == 1);
        sage_pressure_destroy(s);
    }
}

/* ===================================================================== 4 */
static uint32_t sor_iterations(const Prob& P, const std::vector<float>& rhs, float omega) {
    SagePressureConfig c = sage_pressure_config_default();
    c.solver = SAGE_PRESSURE_SOLVER_SOR;
    c.sor_omega = omega;
    c.tolerance = 1e-6f;
    c.max_iterations = 200000u;
    SagePressureSolver* s = sage_pressure_create(&c, nullptr);
    std::vector<float> out(P.cells(), 0.0f);
    SagePressureReport r{};
    CHECK(sage_pressure_solve(s, &P.pb, rhs.data(), out.data(), &r) == SAGE_OK);
    CHECK(r.converged == 1);
    sage_pressure_destroy(s);
    return r.iterations;
}

static void test_sor() {
    /* Lanczos rho_J against the analytic periodic value. */
    {
        Prob P;
        P.init(32, 32, 32, SAGE_PRESSURE_BOUNDARY_PERIODIC);
        float omega = 0.0f, rho = 0.0f;
        CHECK(sage_pressure_sor_omega(&P.pb, nullptr, &omega, &rho) == SAGE_OK);
        double lam = (2.0 - 2.0 * std::cos(2.0 * kPi / 32.0)) / 6.0, rho_exact = 1.0 - lam;
        double omega_exact = 2.0 / (1.0 + std::sqrt(1.0 - rho_exact * rho_exact));
        std::printf("[m27] sor periodic 32^3: rho_J %.6f (analytic %.6f), omega %.4f (analytic %.4f)\n",
                    (double)rho, rho_exact, (double)omega, omega_exact);
        CHECK(std::fabs((double)rho - rho_exact) < 0.02 * lam);
        CHECK(std::fabs((double)omega - omega_exact) < 0.01);
    }
    /* The derived omega minimizes measured iterations on the operator it came from. */
    for (int obstacle = 0; obstacle < 2; ++obstacle) {
        Case cs;
        cs.P.init(64, 64, 1, SAGE_PRESSURE_BOUNDARY_WALL);
        if (obstacle)
            for (uint32_t j = 0; j < 40; ++j)
                for (uint32_t i = 30; i < 34; ++i) cs.P.types[cs.P.idx(i, j, 0)] = SAGE_PRESSURE_CELL_SOLID;
        manufacture(cs);
        float omega = 0.0f, rho = 0.0f;
        CHECK(sage_pressure_sor_omega(&cs.P.pb, nullptr, &omega, &rho) == SAGE_OK);
        const float trial[] = {1.0f, 1.5f, 1.8f, 1.9f, 1.95f, 1.98f};
        uint32_t best = 0xFFFFFFFFu, at_opt = sor_iterations(cs.P, cs.rhs, omega);
        std::printf("[m27] sor 64x64 %s: derived omega %.4f (rho_J %.5f) -> %u it; sweep",
                    obstacle ? "baffle" : "box", (double)omega, (double)rho, at_opt);
        for (float w : trial) {
            uint32_t it = sor_iterations(cs.P, cs.rhs, w);
            if (it < best) best = it;
            std::printf(" %.2f:%u", (double)w, it);
        }
        std::printf("\n");
        CHECK(at_opt <= best + best / 5u); /* within 20% of the best trial (and usually below it) */
        CHECK(at_opt * 4u < sor_iterations(cs.P, cs.rhs, 1.0f)); /* far better than plain GS */
    }
    /* Admissibility. */
    SagePressureConfig c = sage_pressure_config_default();
    c.sor_omega = 2.0f;
    CHECK(sage_pressure_config_validate(&c, nullptr) == SAGE_ERR_ARGUMENT);
    CHECK(sage_pressure_create(&c, nullptr) == nullptr);
    c.sor_omega = -0.5f;
    CHECK(sage_pressure_config_validate(&c, nullptr) == SAGE_ERR_ARGUMENT);
    c.sor_omega = 1.999f;
    CHECK(sage_pressure_config_validate(&c, nullptr) == SAGE_OK);
    c = sage_pressure_config_default();
    c.solver = (SagePressureSolverKind)99;
    CHECK(sage_pressure_config_validate(&c, nullptr) == SAGE_ERR_ARGUMENT);
}

/* ===================================================================== 5 */
static void test_monitoring() {
    Case cs;
    cs.P.init(32, 32, 16, SAGE_PRESSURE_BOUNDARY_WALL);
    for (uint32_t k = 4; k < 12; ++k)
        for (uint32_t j = 8; j < 24; ++j) cs.P.types[cs.P.idx(16, j, k)] = SAGE_PRESSURE_CELL_SOLID;
    manufacture(cs);
    const Prob& P = cs.P;

    /* Budget exhausted under each failure policy. */
    for (int pol = 0; pol < 3; ++pol) {
        SagePressureConfig c = sage_pressure_config_default();
        c.solver = SAGE_PRESSURE_SOLVER_CG;
        c.tolerance = 1e-8f;
        c.max_iterations = 5u;
        c.failure_policy = (SagePressureFailurePolicy)pol;
        SagePressureSolver* s = sage_pressure_create(&c, nullptr);
        std::vector<float> out(P.cells(), 0.25f), before = out;
        SagePressureReport r{};
        CHECK(sage_pressure_solve(s, &P.pb, cs.rhs.data(), out.data(), &r) == SAGE_OK);
        CHECK(r.status == SAGE_PRESSURE_MAX_ITERATIONS && r.converged == 0 && r.iterations == 5u);
        if (pol == SAGE_PRESSURE_FAILURE_KEEP_BEST) {
            CHECK(r.residual < r.initial_residual);
            std::vector<float> ap(P.cells());
            sage_pressure_apply(&P.pb, out.data(), ap.data());
            CHECK(std::memcmp(out.data(), before.data(), out.size() * 4) != 0);
        } else if (pol == SAGE_PRESSURE_FAILURE_RESTORE_GUESS) {
            CHECK(std::memcmp(out.data(), before.data(), out.size() * 4) == 0);
            CHECK(r.residual == r.initial_residual);
        } else {
            bool zero = true;
            for (float x : out) zero = zero && x == 0.0f;
            CHECK(zero && r.residual == 1.0f);
        }
        std::printf("[m27] budget 5 it, policy %d: status %s, residual %.3e (initial %.3e)\n", pol,
                    sage_pressure_status_name(r.status), (double)r.residual, (double)r.initial_residual);
        sage_pressure_destroy(s);
    }
    /* Stagnation at the floating-point floor. */
    {
        SagePressureConfig c = sage_pressure_config_default();
        c.solver = SAGE_PRESSURE_SOLVER_PCG_MG;
        c.tolerance = 1e-30f;
        c.max_iterations = 100000u;
        c.stagnation_window = 16u;
        SagePressureSolver* s = sage_pressure_create(&c, nullptr);
        std::vector<float> out(P.cells(), 0.0f);
        SagePressureReport r{};
        CHECK(sage_pressure_solve(s, &P.pb, cs.rhs.data(), out.data(), &r) == SAGE_OK);
        std::printf("[m27] unreachable tolerance: status %s after %u it, residual %.2e\n",
                    sage_pressure_status_name(r.status), r.iterations, (double)r.residual);
        CHECK(r.status == SAGE_PRESSURE_STAGNATED && r.converged == 0 && r.iterations < 1000u);
        CHECK(r.residual < 1e-9f); /* kept the best iterate */
        sage_pressure_destroy(s);
    }
    /* Run to the cap on request (tolerance 0) is not reported as converged. */
    {
        std::vector<float> out;
        SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_RBGS, P, cs.rhs, out, 0.0f, 24u);
        CHECK(r.status == SAGE_PRESSURE_MAX_ITERATIONS && r.converged == 0 && r.iterations == 24u);
    }
    /* Invalid input. */
    {
        SagePressureSolver* s = sage_pressure_create(nullptr, nullptr);
        std::vector<float> rhs = cs.rhs, out(P.cells(), 0.0f);
        rhs[100] = INFINITY;
        CHECK(sage_pressure_solve(s, &P.pb, rhs.data(), out.data(), nullptr) == SAGE_ERR_ARGUMENT);
        CHECK(sage_pressure_solve(s, &P.pb, nullptr, out.data(), nullptr) == SAGE_ERR_ARGUMENT);
        sage_pressure_destroy(s);
    }
    /* Warm start, then invalidation on a topology change. */
    {
        SagePressureConfig c = sage_pressure_config_default();
        c.solver = SAGE_PRESSURE_SOLVER_PCG_MG;
        SagePressureSolver* s = sage_pressure_create(&c, nullptr);
        std::vector<float> out(P.cells(), 0.0f);
        SagePressureReport r1{}, r2{}, r3{};
        CHECK(sage_pressure_solve(s, &P.pb, cs.rhs.data(), out.data(), &r1) == SAGE_OK);
        CHECK(sage_pressure_solve(s, &P.pb, cs.rhs.data(), out.data(), &r2) == SAGE_OK);
        Prob Q = P;
        Q.pb.cell_type = Q.types.data();
        Q.types[Q.idx(5, 5, 5)] = SAGE_PRESSURE_CELL_SOLID;
        std::vector<float> rq(P.cells());
        sage_pressure_apply(&Q.pb, cs.ref.data(), rq.data());
        CHECK(sage_pressure_solve(s, &Q.pb, rq.data(), out.data(), &r3) == SAGE_OK);
        std::printf("[m27] warm start: cold %u it (setup %d); warm %u it (warm %d, setup %d); "
                    "after topology change %u it (invalidated %d, setup %d, hash changed %d)\n",
                    r1.iterations, r1.setup_rebuilt, r2.iterations, r2.warm_started, r2.setup_rebuilt,
                    r3.iterations, r3.warm_start_invalidated, r3.setup_rebuilt,
                    (int)(r3.topology_hash != r2.topology_hash));
        CHECK(r1.setup_rebuilt == 1 && r1.warm_start_invalidated == 0);
        /* The float-rounded converged field sits at the tolerance: at most a couple of iterations. */
        CHECK(r2.warm_started == 1 && r2.setup_rebuilt == 0 && r2.iterations <= 2u &&
              r2.iterations < r1.iterations && r2.converged == 1);
        CHECK(r3.warm_start_invalidated == 1 && r3.warm_started == 0 && r3.setup_rebuilt == 1);
        CHECK(r3.topology_hash != r2.topology_hash && r3.converged == 1);
        sage_pressure_destroy(s);
    }
    /* Determinism: two fresh solvers produce identical bits. */
    for (SagePressureSolverKind k : kIterative) {
        std::vector<float> a, b;
        solve(k, P, cs.rhs, a);
        solve(k, P, cs.rhs, b);
        CHECK(std::memcmp(a.data(), b.data(), a.size() * 4) == 0);
    }
}

/* ===================================================================== 6 */
static void run_cavity(SagePressureSolverKind kind) {
    SageFlowConfig c = sage_flow_config_default();
    c.dims[0] = 32u;
    c.dims[1] = 32u;
    c.dims[2] = 1u;
    c.cell_size_m = 1.0f / 32.0f;
    c.pressure_solver = kind;
    c.pressure_tolerance = 1e-6f;
    c.pressure_iterations = 40000u;
    c.gravity_m_s2[1] = 0.0f;
    c.gpu = g_gpu;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    for (uint32_t j = 8; j < 20; ++j) CHECK(sage_flow_set_solid_cell(g, 14, j, 0, 1) == SAGE_OK);
    SageFlowView v;
    sage_flow_view(g, &v);
    SageFlowStats st{};
    float post = 0.0f;
    for (int s = 0; s < 20; ++s) {
        for (uint32_t i = 0; i < 32; ++i) v.u[i + 33u * 31u] = 1.0f; /* moving lid row */
        CHECK(sage_flow_step(g, 0.01f) == SAGE_OK);
        sage_flow_get_stats(g, &st);
        if (st.divergence_l2 > post) post = st.divergence_l2;
    }
    std::printf("[m27] flow cavity %-8s: solver %s status %s, %u it, residual %.1e, max post-div %.2e 1/s, failed %u\n",
                sage_pressure_solver_name(kind), sage_pressure_solver_name((SagePressureSolverKind)st.pressure_solver),
                sage_pressure_status_name((SagePressureStatus)st.pressure_status), st.pressure_iterations,
                (double)st.pressure_residual, (double)post, st.pressure_failed_solves);
    CHECK(st.pressure_converged == 1 && st.pressure_failed_solves == 0u);
    CHECK(st.pressure_solver == (uint32_t)(kind == SAGE_PRESSURE_SOLVER_AUTO ? SAGE_PRESSURE_SOLVER_PCG_MG : kind));
    CHECK(post < 1e-4f);
    sage_flow_destroy(g);
}

static void test_flow() {
    for (SagePressureSolverKind k : kIterative) run_cavity(k);
    run_cavity(SAGE_PRESSURE_SOLVER_AUTO);
    if (g_gpu) run_cavity(SAGE_PRESSURE_SOLVER_VK_PCG_MG);

    /* FFT on a periodic Taylor-Green field. */
    {
        SageFlowConfig c = sage_flow_config_default();
        c.dims[0] = 64u;
        c.dims[1] = 64u;
        c.dims[2] = 1u;
        c.boundary = SAGE_FLOW_BOUNDARY_PERIODIC;
        c.pressure_solver = SAGE_PRESSURE_SOLVER_FFT;
        c.gravity_m_s2[1] = 0.0f;
        SageFlowGrid* g = sage_flow_create(&c, nullptr);
        CHECK(g != nullptr);
        SageFlowView v;
        sage_flow_view(g, &v);
        Lcg rng;
        for (size_t i = 0; i < (size_t)65 * 64; ++i) v.u[i] = rng.next() - 0.5f;
        for (size_t i = 0; i < (size_t)64 * 65; ++i) v.v[i] = rng.next() - 0.5f;
        CHECK(sage_flow_step(g, 0.01f) == SAGE_OK);
        SageFlowStats st{};
        sage_flow_get_stats(g, &st);
        std::printf("[m27] flow periodic fft: pre %.3e post %.3e 1/s, residual %.1e, status %s\n",
                    (double)st.pre_projection_divergence_l2, (double)st.divergence_l2, (double)st.pressure_residual,
                    sage_pressure_status_name((SagePressureStatus)st.pressure_status));
        CHECK(st.pressure_converged == 1 && st.pressure_solver == SAGE_PRESSURE_SOLVER_FFT);
        CHECK(st.divergence_l2 < 1e-5f * std::fmax(1.0f, st.pre_projection_divergence_l2));
        CHECK(sage_flow_set_solid_cell(g, 3, 3, 0, 1) == SAGE_ERR_UNSUPPORTED);
        CHECK(sage_flow_set_solid_cell(g, 3, 3, 0, 0) == SAGE_OK);
        sage_flow_destroy(g);
        c.boundary = SAGE_FLOW_BOUNDARY_WALLS;
        CHECK(sage_flow_config_validate(&c, nullptr) == SAGE_ERR_UNSUPPORTED);
        CHECK(sage_flow_create(&c, nullptr) == nullptr);
    }
    /* Periodic grids honor solids (M27 fix): zero flux through the block. */
    {
        SageFlowConfig c = sage_flow_config_default();
        c.dims[0] = 24u;
        c.dims[1] = 16u;
        c.dims[2] = 1u;
        c.boundary = SAGE_FLOW_BOUNDARY_PERIODIC;
        c.gravity_m_s2[1] = 0.0f;
        SageFlowGrid* g = sage_flow_create(&c, nullptr);
        SageFlowView v;
        sage_flow_view(g, &v);
        for (uint32_t j = 4; j < 12; ++j)
            for (uint32_t i = 10; i < 13; ++i) sage_flow_set_solid_cell(g, i, j, 0, 1);
        for (size_t i = 0; i < (size_t)25 * 16; ++i) v.u[i] = 1.0f;
        for (int s = 0; s < 5; ++s) CHECK(sage_flow_step(g, 0.02f) == SAGE_OK);
        double flux = 0.0;
        for (uint32_t j = 4; j < 12; ++j) {
            flux = std::fmax(flux, std::fabs(v.u[10 + 25 * j]));
            flux = std::fmax(flux, std::fabs(v.u[13 + 25 * j]));
        }
        SageFlowStats st{};
        sage_flow_get_stats(g, &st);
        std::printf("[m27] periodic + solid block: max solid-face |u| %.1e, post-div %.2e, converged %d\n",
                    flux, (double)st.divergence_l2, st.pressure_converged);
        CHECK(flux == 0.0 && st.pressure_converged == 1 && st.divergence_l2 < 1e-4f);
        sage_flow_destroy(g);
    }
    /* Starved budget is counted, topology changes invalidate the warm start. */
    {
        SageFlowConfig c = sage_flow_config_default();
        c.dims[0] = 24u;
        c.dims[1] = 24u;
        c.dims[2] = 1u;
        c.pressure_solver = SAGE_PRESSURE_SOLVER_JACOBI;
        c.pressure_iterations = 2u;
        c.pressure_tolerance = 1e-6f;
        SageFlowGrid* g = sage_flow_create(&c, nullptr);
        SageFlowView v;
        sage_flow_view(g, &v);
        for (size_t i = 0; i < (size_t)25 * 24; ++i) v.u[i] = (float)(i % 7) * 0.1f;
        for (int s = 0; s < 3; ++s) sage_flow_step(g, 0.01f);
        SageFlowStats st{};
        sage_flow_get_stats(g, &st);
        CHECK(st.pressure_failed_solves == 3u && st.pressure_converged == 0);
        CHECK(st.pressure_status == SAGE_PRESSURE_MAX_ITERATIONS);
        sage_flow_destroy(g);

        c.pressure_iterations = 4000u;
        c.pressure_solver = SAGE_PRESSURE_SOLVER_AUTO;
        g = sage_flow_create(&c, nullptr);
        sage_flow_view(g, &v);
        for (size_t i = 0; i < (size_t)25 * 24; ++i) v.u[i] = (float)(i % 7) * 0.1f;
        sage_flow_step(g, 0.01f);
        sage_flow_step(g, 0.01f);
        sage_flow_set_solid_cell(g, 12, 12, 0, 1);
        sage_flow_step(g, 0.01f);
        sage_flow_step(g, 0.01f);
        sage_flow_get_stats(g, &st);
        std::printf("[m27] flow monitoring: starved Jacobi counted 3/3 failed; topology change -> %u invalidation(s), failed %u\n",
                    st.pressure_warm_start_invalidations, st.pressure_failed_solves);
        CHECK(st.pressure_warm_start_invalidations == 1u && st.pressure_failed_solves == 0u);
        sage_flow_destroy(g);
    }
}

/* ===================================================================== 7 */
struct CountingAlloc {
    size_t live = 0, peak = 0, calls = 0;
};
static void* ca_alloc(size_t n, void* u) {
    CountingAlloc* c = (CountingAlloc*)u;
    size_t* p = (size_t*)std::malloc(n + 16);
    if (!p) return nullptr;
    p[0] = n;
    c->live += n;
    c->calls++;
    if (c->live > c->peak) c->peak = c->live;
    return (char*)p + 16;
}
static void ca_free(void* ptr, void* u) {
    if (!ptr) return;
    CountingAlloc* c = (CountingAlloc*)u;
    size_t* p = (size_t*)((char*)ptr - 16);
    c->live -= p[0];
    std::free(p);
}
static void* ca_realloc(void*, size_t, void*) { return nullptr; }

static void test_memory() {
    Case cs;
    cs.P.init(32, 32, 32, SAGE_PRESSURE_BOUNDARY_WALL);
    for (uint32_t k = 10; k < 20; ++k)
        for (uint32_t j = 10; j < 20; ++j) cs.P.types[cs.P.idx(16, j, k)] = SAGE_PRESSURE_CELL_SOLID;
    manufacture(cs);
    for (SagePressureSolverKind k : {SAGE_PRESSURE_SOLVER_JACOBI, SAGE_PRESSURE_SOLVER_SOR,
                                     SAGE_PRESSURE_SOLVER_PCG_MIC0, SAGE_PRESSURE_SOLVER_PCG_MG}) {
        CountingAlloc ca;
        SageAllocator a{ca_alloc, ca_realloc, ca_free, &ca};
        SagePressureConfig c = sage_pressure_config_default();
        c.solver = k;
        SagePressureSolver* s = sage_pressure_create(&c, &a);
        std::vector<float> out(cs.P.cells(), 0.0f);
        SagePressureReport r{};
        CHECK(sage_pressure_solve(s, &cs.P.pb, cs.rhs.data(), out.data(), &r) == SAGE_OK);
        size_t live_with_solver = ca.live;
        sage_pressure_destroy(s);
        std::printf("[m27] memory %-8s 32^3: workspace %.2f MiB, peak %.2f MiB (%.1f B/cell), allocator peak %.2f MiB, leaked %zu B\n",
                    sage_pressure_solver_name(k), r.workspace_bytes / 1048576.0, r.peak_workspace_bytes / 1048576.0,
                    (double)r.peak_workspace_bytes / (double)cs.P.cells(), ca.peak / 1048576.0, ca.live);
        CHECK(r.workspace_bytes > 0u && r.peak_workspace_bytes >= r.workspace_bytes);
        CHECK(live_with_solver >= r.workspace_bytes);
        CHECK(ca.peak >= r.peak_workspace_bytes);
        CHECK(ca.live == 0u);
    }
}

/* ===================================================================== 8 */
static void test_gpu() {
    /* Without a device the VK backend is refused up front. */
    {
        SagePressureConfig c = sage_pressure_config_default();
        c.solver = SAGE_PRESSURE_SOLVER_VK_PCG_MG;
        CHECK(sage_pressure_config_validate(&c, nullptr) == SAGE_ERR_ARGUMENT);
        CHECK(sage_pressure_create(&c, nullptr) == nullptr);
        SageFlowConfig f = sage_flow_config_default();
        f.pressure_solver = SAGE_PRESSURE_SOLVER_VK_PCG_MG;
        CHECK(sage_flow_config_validate(&f, nullptr) == SAGE_ERR_ARGUMENT);
        CHECK(std::strcmp(sage_pressure_solver_name(SAGE_PRESSURE_SOLVER_VK_PCG_MG), "vk-pcg-mg") == 0);
    }
    if (!g_gpu) {
        std::printf("[m27] gpu: no Vulkan device, VK_PCG_MG checks skipped\n");
        return;
    }
    std::vector<Case> cases = build_cases();
    const Case& cs = cases[1]; /* walls + sphere */
    const Prob& P = cs.P;
    /* Agreement with the CPU multigrid CG at a tolerance fp32 alone cannot reach. */
    {
        std::vector<float> cpu, gpu;
        SagePressureReport rc = solve(SAGE_PRESSURE_SOLVER_PCG_MG, P, cs.rhs, cpu, 1e-9f);
        SagePressureReport rg = solve(SAGE_PRESSURE_SOLVER_VK_PCG_MG, P, cs.rhs, gpu, 1e-9f);
        double diff = rel_l2(P, gpu, cpu, cs.island, 1, true);
        std::printf("[m27] gpu vs cpu pcg-mg at 1e-9: rel L2 %.2e, gpu residual %.2e in %u it / %u refinements (cpu %u it)\n",
                    diff, (double)rg.residual, rg.iterations, rg.refinements, rc.iterations);
        CHECK(rc.converged == 1 && rg.converged == 1 && rg.residual <= 1e-9f);
        CHECK(rg.refinements >= 2u); /* past fp32: needs double-precision refinement */
        CHECK(diff < 1e-6);
        CHECK(rg.mg_levels == rc.mg_levels && rg.solver == SAGE_PRESSURE_SOLVER_VK_PCG_MG);
    }
    /* Budgets and failure policy: a 3-iteration cap is not success. */
    {
        std::vector<float> out;
        SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_VK_PCG_MG, P, cs.rhs, out, 1e-6f, 3u);
        std::printf("[m27] gpu budget 3 it: status %s, %u it, residual %.2e\n",
                    sage_pressure_status_name(r.status), r.iterations, (double)r.residual);
        CHECK(r.status == SAGE_PRESSURE_MAX_ITERATIONS && r.converged == 0 && r.iterations <= 3u);
        CHECK(r.residual < r.initial_residual);
    }
    /* Unreachable tolerance stops as STAGNATED with the best iterate kept. */
    {
        SagePressureConfig c = sage_pressure_config_default();
        c.solver = SAGE_PRESSURE_SOLVER_VK_PCG_MG;
        c.gpu = g_gpu;
        c.tolerance = 1e-30f;
        c.max_iterations = 2000u;
        c.stagnation_window = 16u;
        SagePressureSolver* s = sage_pressure_create(&c, nullptr);
        std::vector<float> out(P.cells(), 0.0f);
        SagePressureReport r{};
        CHECK(s && sage_pressure_solve(s, &P.pb, cs.rhs.data(), out.data(), &r) == SAGE_OK);
        std::printf("[m27] gpu unreachable tolerance: status %s after %u it, %u refinements, residual %.2e\n",
                    sage_pressure_status_name(r.status), r.iterations, r.refinements, (double)r.residual);
        CHECK(r.converged == 0 &&
              (r.status == SAGE_PRESSURE_STAGNATED || r.status == SAGE_PRESSURE_BREAKDOWN));
        CHECK(r.residual < 1e-9f);
        sage_pressure_destroy(s);
    }
    /* Warm start, topology invalidation, cached setup, determinism. */
    {
        SagePressureConfig c = sage_pressure_config_default();
        c.solver = SAGE_PRESSURE_SOLVER_VK_PCG_MG;
        c.gpu = g_gpu;
        SagePressureSolver* s = sage_pressure_create(&c, nullptr);
        std::vector<float> out(P.cells(), 0.0f), again(P.cells(), 0.0f);
        SagePressureReport r1{}, r2{}, r3{}, r4{};
        CHECK(sage_pressure_solve(s, &P.pb, cs.rhs.data(), out.data(), &r1) == SAGE_OK);
        CHECK(sage_pressure_solve(s, &P.pb, cs.rhs.data(), out.data(), &r2) == SAGE_OK);
        Prob Q = P;
        Q.types[Q.idx(2, 2, 2)] = SAGE_PRESSURE_CELL_SOLID;
        Q.pb.cell_type = Q.types.data();
        CHECK(sage_pressure_solve(s, &Q.pb, cs.rhs.data(), out.data(), &r3) == SAGE_OK);
        std::printf("[m27] gpu warm start: cold %u it (setup %d); warm %u it (setup %d); after topology change %u it (invalidated %d, setup %d)\n",
                    r1.iterations, (int)r1.setup_rebuilt, r2.iterations, (int)r2.setup_rebuilt, r3.iterations,
                    (int)r3.warm_start_invalidated, (int)r3.setup_rebuilt);
        CHECK(r1.setup_rebuilt == 1 && r2.setup_rebuilt == 0 && r2.warm_started == 1);
        CHECK(r2.iterations < r1.iterations && r2.converged == 1);
        CHECK(r3.warm_start_invalidated == 1 && r3.setup_rebuilt == 1 && r3.converged == 1);
        sage_pressure_destroy(s);
        std::vector<float> a, b;
        solve(SAGE_PRESSURE_SOLVER_VK_PCG_MG, P, cs.rhs, a);
        solve(SAGE_PRESSURE_SOLVER_VK_PCG_MG, P, cs.rhs, b);
        CHECK(std::memcmp(a.data(), b.data(), a.size() * 4) == 0);
        (void)r4;
        (void)again;
    }
    /* AUTO takes the GPU only for large grids and only when given a device. */
    {
        Prob B;
        B.init(64, 64, 64, SAGE_PRESSURE_BOUNDARY_WALL);
        std::vector<float> ref(B.cells()), rhs(B.cells()), out;
        for (uint32_t k = 0; k < 64; ++k)
            for (uint32_t j = 0; j < 64; ++j)
                for (uint32_t i = 0; i < 64; ++i) ref[B.idx(i, j, k)] = smooth_field(i, j, k, B);
        CHECK(sage_pressure_apply(&B.pb, ref.data(), rhs.data()) == SAGE_OK);
        SagePressureReport r = solve(SAGE_PRESSURE_SOLVER_AUTO, B, rhs, out);
        CHECK(r.solver == SAGE_PRESSURE_SOLVER_VK_PCG_MG && r.converged == 1);
        SageGpuDevice* keep = g_gpu;
        g_gpu = nullptr;
        r = solve(SAGE_PRESSURE_SOLVER_AUTO, B, rhs, out);
        g_gpu = keep;
        CHECK(r.solver == SAGE_PRESSURE_SOLVER_PCG_MG && r.converged == 1);
        r = solve(SAGE_PRESSURE_SOLVER_AUTO, P, cs.rhs, out); /* 24^3: below the GPU threshold */
        CHECK(r.solver == SAGE_PRESSURE_SOLVER_PCG_MG);
    }
    /* A device whose memory budget cannot hold the buffers: SAGE_ERR_LIMIT, output untouched. */
    {
        SageGpuDeviceConfig gc = sage_gpu_device_config_default();
        gc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        gc.memory_budget_bytes = 64u * 1024u;
        SageGpuDevice* small = sage_gpu_device_create(&gc);
        CHECK(small != nullptr);
        if (small) {
            SagePressureConfig c = sage_pressure_config_default();
            c.solver = SAGE_PRESSURE_SOLVER_VK_PCG_MG;
            c.gpu = small;
            SagePressureSolver* s = sage_pressure_create(&c, nullptr);
            std::vector<float> out(P.cells(), 7.0f);
            SagePressureReport r{};
            CHECK(s && sage_pressure_solve(s, &P.pb, cs.rhs.data(), out.data(), &r) == SAGE_ERR_LIMIT);
            bool untouched = true;
            for (float x : out) untouched = untouched && x == 7.0f;
            CHECK(untouched);
            sage_pressure_destroy(s);
            sage_gpu_device_destroy(small);
        }
    }
    /* A solve inside an open GPU frame is refused, not silently recorded. */
    {
        std::vector<float> out;
        SageResult rc = SAGE_OK;
        CHECK(sage_gpu_frame_begin(g_gpu) == SAGE_OK);
        solve(SAGE_PRESSURE_SOLVER_VK_PCG_MG, P, cs.rhs, out, 1e-6f, 0u, &rc);
        CHECK(sage_gpu_frame_end(g_gpu) == SAGE_OK);
        CHECK(rc == SAGE_ERR_BUSY);
    }
}

int main() {
    {
        SageGpuDeviceConfig gc = sage_gpu_device_config_default();
        gc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        g_gpu = sage_gpu_device_create(&gc);
        SageGpuInfo info{};
        if (g_gpu) sage_gpu_device_info(g_gpu, &info);
        if (g_gpu && (info.backend != SAGE_GPU_BACKEND_VULKAN || !info.has_compute)) {
            sage_gpu_device_destroy(g_gpu);
            g_gpu = nullptr;
        }
        std::printf("[m27] gpu: %s\n", g_gpu ? info.device_name : "none (Vulkan unavailable)");
    }
    test_operator();
    test_suite();
    test_fft();
    test_sor();
    test_monitoring();
    test_flow();
    test_memory();
    test_gpu();
    if (g_gpu) sage_gpu_device_destroy(g_gpu);
    if (g_failures) {
        std::fprintf(stderr, "sage_m27_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m27_test: all checks passed\n");
    return 0;
}
