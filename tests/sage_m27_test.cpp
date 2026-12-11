/* SPDX-License-Identifier: Apache-2.0 */
/* M27: common MAC operator, solver portfolio, topology and failure contracts. */
#include "sage/sage_flow.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <vector>

static int failures = 0;
#define CHECK(x) do { if (!(x)) { \
    std::fprintf(stderr, "M27 check failed %s:%d: %s\n", __FILE__, __LINE__, #x); \
    ++failures; } } while (0)

static size_t cell_count(const SageFlowConfig& c) {
    return (size_t)c.dims[0] * c.dims[1] * c.dims[2];
}

static size_t cell_index(const SageFlowConfig& c, uint32_t x, uint32_t y, uint32_t z) {
    return (size_t)x + (size_t)c.dims[0] * ((size_t)y + (size_t)c.dims[1] * z);
}

static std::vector<float> pressure_field(const SageFlowConfig& c) {
    const double pi = 3.14159265358979323846;
    std::vector<float> p(cell_count(c));
    for (uint32_t z = 0; z < c.dims[2]; ++z)
        for (uint32_t y = 0; y < c.dims[1]; ++y)
            for (uint32_t x = 0; x < c.dims[0]; ++x) {
                const double fx = ((double)x + 0.5) / c.dims[0];
                const double fy = ((double)y + 0.5) / c.dims[1];
                const double fz = ((double)z + 0.5) / c.dims[2];
                const double wx = c.boundary == SAGE_FLOW_BOUNDARY_PERIODIC ?
                                  std::sin(2.0 * pi * fx) : std::cos(pi * fx);
                const double wy = c.boundary == SAGE_FLOW_BOUNDARY_PERIODIC ?
                                  std::cos(4.0 * pi * fy) : std::cos(pi * fy);
                const double wz = c.dims[2] == 1 ? 1.0 :
                                  (c.boundary == SAGE_FLOW_BOUNDARY_PERIODIC ?
                                   std::sin(2.0 * pi * fz) : std::cos(pi * fz));
                p[cell_index(c, x, y, z)] = (float)(wx * wy * wz);
            }
    return p;
}

static double relative_error(const std::vector<float>& exact,
                             const std::vector<float>& solved,
                             const SageFlowConfig& c,
                             int split_at_x) {
    double exact_mean[2] = {}, solved_mean[2] = {}, count[2] = {};
    double e2 = 0.0, norm2 = 0.0;
    for (uint32_t z = 0; z < c.dims[2]; ++z)
        for (uint32_t y = 0; y < c.dims[1]; ++y)
            for (uint32_t x = 0; x < c.dims[0]; ++x) {
                if (split_at_x >= 0 && (int)x == split_at_x) continue;
                const int region = split_at_x >= 0 && (int)x > split_at_x ? 1 : 0;
                const size_t id = cell_index(c, x, y, z);
                exact_mean[region] += exact[id];
                solved_mean[region] += solved[id];
                count[region]++;
            }
    for (int i = 0; i < 2; ++i) if (count[i]) {
        exact_mean[i] /= count[i];
        solved_mean[i] /= count[i];
    }
    for (uint32_t z = 0; z < c.dims[2]; ++z)
        for (uint32_t y = 0; y < c.dims[1]; ++y)
            for (uint32_t x = 0; x < c.dims[0]; ++x) {
                if (split_at_x >= 0 && (int)x == split_at_x) continue;
                const int region = split_at_x >= 0 && (int)x > split_at_x ? 1 : 0;
                const size_t id = cell_index(c, x, y, z);
                const double target = exact[id] - exact_mean[region];
                const double found = solved[id] - solved_mean[region];
                e2 += (target - found) * (target - found);
                norm2 += target * target;
            }
    return std::sqrt(e2 / norm2);
}

static SageFlowPressureSolveReport solve_one(SageFlowGrid* grid,
                                              const std::vector<float>& rhs,
                                              const std::vector<float>& exact,
                                              const SageFlowConfig& c,
                                              SageFlowPressureMethod method,
                                              int split_at_x,
                                              double* out_ms) {
    SageFlowPressureSolverConfig sc = sage_flow_pressure_solver_default();
    SageFlowPressureSolveReport report = {};
    std::vector<float> solved(rhs.size(), 0.0f);
    sc.method = method;
    sc.max_iterations = method == SAGE_FLOW_PRESSURE_JACOBI ? 50000u : 20000u;
    sc.tolerance = 1e-6f;
    sc.stagnation_window = 0u;
    const auto begin = std::chrono::steady_clock::now();
    const SageResult result = sage_flow_pressure_solve_ex(
        grid, rhs.data(), nullptr, solved.data(), &sc, &report);
    const auto end = std::chrono::steady_clock::now();
    if (out_ms)
        *out_ms = std::chrono::duration<double, std::milli>(end - begin).count();
    const double error = relative_error(exact, solved, c, split_at_x);
    std::printf("[m27] %ux%ux%u %s method=%d sweeps=%u residual=%.2e error=%.2e ms=%.2f scratch=%zu\n",
                c.dims[0], c.dims[1], c.dims[2],
                c.boundary == SAGE_FLOW_BOUNDARY_PERIODIC ? "periodic" : "walls",
                (int)method, report.iterations, (double)report.residual, error,
                out_ms ? *out_ms : 0.0, report.scratch_bytes);
    CHECK(result == SAGE_OK);
    CHECK(report.abi_version == SAGE_FLOW_PRESSURE_SOLVER_ABI_VERSION);
    CHECK(report.converged == 1);
    CHECK(report.residual <= sc.tolerance);
    CHECK(error < (method == SAGE_FLOW_PRESSURE_FFT ? 1e-5 : 2e-5));
    CHECK(report.scratch_bytes > 0);
    return report;
}

static void portfolio_fixture(uint32_t nx, uint32_t ny, uint32_t nz,
                              SageFlowBoundary boundary, int split_at_x) {
    SageFlowConfig c = sage_flow_config_default();
    c.dims[0] = nx; c.dims[1] = ny; c.dims[2] = nz;
    c.cell_size_m = 1.0f / nx;
    c.boundary = boundary;
    SageFlowGrid* grid = sage_flow_create(&c, nullptr);
    CHECK(grid != nullptr);
    if (!grid) return;
    if (split_at_x >= 0) {
        for (uint32_t z = 0; z < nz; ++z)
            for (uint32_t y = 0; y < ny; ++y)
                CHECK(sage_flow_set_solid_cell(grid, (uint32_t)split_at_x, y, z, 1) == SAGE_OK);
        CHECK(sage_flow_step(grid, 0.0f) == SAGE_OK); /* rebuild open-face masks */
    }
    const std::vector<float> exact = pressure_field(c);
    std::vector<float> rhs(cell_count(c));
    CHECK(sage_flow_poisson_apply(grid, exact.data(), rhs.data()) == SAGE_OK);
    for (int method = SAGE_FLOW_PRESSURE_JACOBI; method <= SAGE_FLOW_PRESSURE_FFT; ++method) {
        if (method == SAGE_FLOW_PRESSURE_FFT && (boundary != SAGE_FLOW_BOUNDARY_PERIODIC ||
            split_at_x >= 0 || (nx & (nx - 1u)) || (ny & (ny - 1u)) || (nz & (nz - 1u))))
            continue;
        solve_one(grid, rhs, exact, c, (SageFlowPressureMethod)method, split_at_x, nullptr);
    }
    sage_flow_destroy(grid);
}

static void rejection_and_topology() {
    SageFlowConfig c = sage_flow_config_default();
    c.dims[0] = 16; c.dims[1] = 8; c.dims[2] = 1;
    c.cell_size_m = 1.0f / 16.0f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    std::vector<float> exact = pressure_field(c), rhs(cell_count(c)), out(cell_count(c));
    CHECK(sage_flow_poisson_apply(g, exact.data(), rhs.data()) == SAGE_OK);
    SageFlowPressureSolverConfig cfg = sage_flow_pressure_solver_default();
    SageFlowPressureSolveReport report = {};
    cfg.method = SAGE_FLOW_PRESSURE_FFT;
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), nullptr, out.data(), &cfg, &report) ==
          SAGE_ERR_UNSUPPORTED);
    cfg.method = SAGE_FLOW_PRESSURE_JACOBI;
    cfg.max_iterations = 1;
    cfg.tolerance = 1e-9f;
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), nullptr, out.data(), &cfg, &report) ==
          SAGE_ERR_LIMIT);
    CHECK(report.iterations == 1 && !report.converged);
    const uint64_t before = report.topology_epoch;
    CHECK(sage_flow_set_solid_cell(g, 8, 0, 0, 1) == SAGE_OK);
    CHECK(sage_flow_step(g, 0.0f) == SAGE_OK);
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), nullptr, out.data(), &cfg, &report) ==
          SAGE_ERR_LIMIT);
    CHECK(report.topology_epoch == before + 1);
    SageFlowView view;
    CHECK(sage_flow_view(g, &view) == SAGE_OK);
    std::fill(view.pressure, view.pressure + cell_count(c), 1000.0f);
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), view.pressure, view.pressure,
                                      &cfg, &report) == SAGE_ERR_LIMIT);
    for (size_t i = 0; i < out.size(); ++i)
        CHECK(std::fabs(view.pressure[i] - out[i]) < 1e-7f);
    CHECK(sage_flow_set_solid_cell(g, 8, 0, 0, 1) == SAGE_OK);
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), nullptr, out.data(), &cfg, &report) ==
          SAGE_ERR_LIMIT);
    CHECK(report.topology_epoch == before + 1);
    sage_flow_destroy(g);

    c.boundary = SAGE_FLOW_BOUNDARY_PERIODIC;
    c.dims[0] = 15;
    g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    exact = pressure_field(c); rhs.resize(cell_count(c)); out.resize(cell_count(c));
    CHECK(sage_flow_poisson_apply(g, exact.data(), rhs.data()) == SAGE_OK);
    cfg.method = SAGE_FLOW_PRESSURE_RBGS;
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), nullptr, out.data(), &cfg, &report) ==
          SAGE_ERR_UNSUPPORTED);
    cfg.method = SAGE_FLOW_PRESSURE_FFT;
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), nullptr, out.data(), &cfg, &report) ==
          SAGE_ERR_UNSUPPORTED);
    sage_flow_destroy(g);

    c.dims[0] = 16;
    g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    CHECK(sage_flow_set_solid_cell(g, 3, 3, 0, 1) == SAGE_OK);
    exact = pressure_field(c); rhs.resize(cell_count(c)); out.resize(cell_count(c));
    CHECK(sage_flow_poisson_apply(g, exact.data(), rhs.data()) == SAGE_OK);
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), nullptr, out.data(), &cfg, &report) ==
          SAGE_ERR_UNSUPPORTED);
    sage_flow_destroy(g);
}

static void variable_coefficient_fixture() {
    SageFlowConfig c = sage_flow_config_default();
    c.dims[0] = 16; c.dims[1] = 8; c.dims[2] = 1;
    c.cell_size_m = 1.0f / 16.0f;
    c.gravity_m_s2[0] = c.gravity_m_s2[1] = c.gravity_m_s2[2] = 0.0f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    std::vector<float> u((size_t)(c.dims[0] + 1u) * c.dims[1], 1.0f);
    std::vector<float> v((size_t)c.dims[0] * (c.dims[1] + 1u), 1.0f);
    std::vector<float> w((size_t)c.dims[0] * c.dims[1] * 2u, 1.0f);
    for (uint32_t y = 0; y < c.dims[1]; ++y)
        for (uint32_t x = 0; x <= c.dims[0]; ++x)
            u[(size_t)x + (c.dims[0] + 1u) * y] =
                x == 8u ? 0.0f : 0.5f + 1.5f * x / c.dims[0];
    for (uint32_t y = 0; y <= c.dims[1]; ++y)
        for (uint32_t x = 0; x < c.dims[0]; ++x)
            v[(size_t)x + (size_t)c.dims[0] * y] = 0.7f + 0.8f * y / c.dims[1];
    SageFlowPressureSolverConfig cfg = sage_flow_pressure_solver_default();
    cfg.face_coeff_u = u.data(); cfg.face_coeff_v = v.data(); cfg.face_coeff_w = w.data();
    cfg.max_iterations = 20000u;
    const std::vector<float> exact = pressure_field(c);
    std::vector<float> rhs(cell_count(c)), solved(cell_count(c));
    CHECK(sage_flow_pressure_apply_ex(g, exact.data(), rhs.data(), &cfg) == SAGE_OK);
    for (int m = SAGE_FLOW_PRESSURE_JACOBI; m <= SAGE_FLOW_PRESSURE_PCG; ++m) {
        cfg.method = (SageFlowPressureMethod)m;
        SageFlowPressureSolveReport report = {};
        const SageResult result = sage_flow_pressure_solve_ex(g, rhs.data(), nullptr,
                                                              solved.data(), &cfg, &report);
        double ex_mean[2] = {}, got_mean[2] = {}, err2 = 0.0, norm2 = 0.0;
        for (uint32_t y = 0; y < c.dims[1]; ++y)
            for (uint32_t x = 0; x < c.dims[0]; ++x) {
                const size_t id = cell_index(c, x, y, 0);
                ex_mean[x >= 8] += exact[id]; got_mean[x >= 8] += solved[id];
            }
        for (int i = 0; i < 2; ++i) {
            ex_mean[i] /= 8.0 * c.dims[1]; got_mean[i] /= 8.0 * c.dims[1];
        }
        for (uint32_t y = 0; y < c.dims[1]; ++y)
            for (uint32_t x = 0; x < c.dims[0]; ++x) {
                const size_t id = cell_index(c, x, y, 0);
                const double target = exact[id] - ex_mean[x >= 8];
                const double found = solved[id] - got_mean[x >= 8];
                err2 += (target - found) * (target - found);
                norm2 += target * target;
            }
        std::printf("[m27] weighted method=%d sweeps=%u residual=%.2e error=%.2e removed=%.2e\n",
                    m, report.iterations, (double)report.residual,
                    std::sqrt(err2 / norm2), (double)report.rhs_removed_l2);
        CHECK(result == SAGE_OK && report.converged);
        CHECK(std::sqrt(err2 / norm2) < 2e-5);
    }
    cfg.method = SAGE_FLOW_PRESSURE_FFT;
    SageFlowPressureSolveReport report = {};
    CHECK(sage_flow_pressure_solve_ex(g, rhs.data(), nullptr, solved.data(), &cfg,
                                      &report) == SAGE_ERR_UNSUPPORTED);
    cfg.method = SAGE_FLOW_PRESSURE_PCG;
    CHECK(sage_flow_pressure_solver_set(g, &cfg) == SAGE_OK);
    SageFlowView view;
    CHECK(sage_flow_view(g, &view) == SAGE_OK);
    view.u[8u] = 4.0f; /* A zero-weight face contributes no flux. */
    std::vector<float> divergence(cell_count(c));
    CHECK(sage_flow_divergence(g, divergence.data()) == SAGE_OK);
    for (float d : divergence) CHECK(std::fabs(d) < 1e-7f);
    view.u[8u] = 0.0f;
    for (uint32_t y = 0; y < c.dims[1]; ++y)
        for (uint32_t x = 1; x < c.dims[0]; ++x)
            view.u[(size_t)x + (c.dims[0] + 1u) * y] =
                (float)(0.2 * std::sin(2.0 * 3.14159265358979323846 * x / c.dims[0]));
    CHECK(sage_flow_step(g, 0.002f) == SAGE_OK);
    SageFlowStats stats;
    CHECK(sage_flow_get_stats(g, &stats) == SAGE_OK);
    CHECK(stats.pressure_converged);
    CHECK(stats.divergence_l2 < stats.pre_projection_divergence_l2 * 0.01f);
    CHECK(sage_flow_view(g, &view) == SAGE_OK);
    CHECK(std::fabs(view.u[8u]) < 1e-7f);
    u[0] = -1.0f;
    CHECK(sage_flow_pressure_solver_set(g, &cfg) == SAGE_ERR_ARGUMENT);
    sage_flow_destroy(g);
}

static void step_contract() {
    SageFlowConfig c = sage_flow_config_default();
    c.dims[0] = 24; c.dims[1] = 24; c.dims[2] = 1;
    c.cell_size_m = 1.0f / 24.0f;
    c.gravity_m_s2[0] = c.gravity_m_s2[1] = c.gravity_m_s2[2] = 0.0f;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    CHECK(g != nullptr);
    if (!g) return;
    SageFlowPressureSolverConfig cfg = sage_flow_pressure_solver_default();
    cfg.method = SAGE_FLOW_PRESSURE_PCG;
    cfg.max_iterations = 256;
    cfg.tolerance = 1e-5f;
    SageFlowPressureSolverConfig selected;
    CHECK(sage_flow_pressure_solver_get(g, &selected) == SAGE_ERR_NOT_FOUND);
    CHECK(sage_flow_pressure_solver_set(g, &cfg) == SAGE_OK);
    CHECK(sage_flow_pressure_solver_get(g, &selected) == SAGE_OK);
    CHECK(selected.method == SAGE_FLOW_PRESSURE_PCG);
    SageFlowView view;
    CHECK(sage_flow_view(g, &view) == SAGE_OK);
    for (uint32_t y = 0; y < c.dims[1]; ++y)
        for (uint32_t x = 1; x < c.dims[0]; ++x)
            view.u[(size_t)x + (c.dims[0] + 1u) * y] =
                (float)(0.2 * std::sin(2.0 * 3.14159265358979323846 * x / c.dims[0]));
    CHECK(sage_flow_step(g, 0.002f) == SAGE_OK);
    SageFlowStats stats;
    CHECK(sage_flow_get_stats(g, &stats) == SAGE_OK);
    CHECK(stats.pressure_converged == 1);
    CHECK(stats.divergence_l2 < stats.pre_projection_divergence_l2 * 0.01f);
    SageFlowPressureSolveReport report;
    CHECK(sage_flow_pressure_last_report(g, &report) == SAGE_OK);
    CHECK(report.method == SAGE_FLOW_PRESSURE_PCG && report.converged);
    cfg.max_iterations = 1u;
    cfg.tolerance = 1e-9f;
    CHECK(sage_flow_pressure_solver_set(g, &cfg) == SAGE_OK);
    CHECK(sage_flow_view(g, &view) == SAGE_OK);
    for (uint32_t y = 0; y < c.dims[1]; ++y)
        for (uint32_t x = 1; x < c.dims[0]; ++x)
            view.u[(size_t)x + (c.dims[0] + 1u) * y] =
                (float)(0.3 * std::sin(2.0 * 3.14159265358979323846 * x / c.dims[0]));
    CHECK(sage_flow_step(g, 0.002f) == SAGE_ERR_LIMIT);
    CHECK(sage_flow_pressure_last_report(g, &report) == SAGE_OK);
    CHECK(report.iterations == 1u && !report.converged);
    sage_flow_destroy(g);
}

static void benchmark() {
    const uint32_t sizes[] = {32u, 64u, 128u};
    const SageFlowPressureMethod methods[] = {
        SAGE_FLOW_PRESSURE_JACOBI, SAGE_FLOW_PRESSURE_RBGS,
        SAGE_FLOW_PRESSURE_SOR, SAGE_FLOW_PRESSURE_PCG,
        SAGE_FLOW_PRESSURE_FFT
    };
    for (SageFlowBoundary boundary : {SAGE_FLOW_BOUNDARY_WALLS,
                                       SAGE_FLOW_BOUNDARY_PERIODIC})
        for (uint32_t n : sizes) {
            SageFlowConfig c = sage_flow_config_default();
            c.dims[0] = c.dims[1] = n; c.dims[2] = 1;
            c.cell_size_m = 1.0f / n; c.boundary = boundary;
            SageFlowGrid* g = sage_flow_create(&c, nullptr);
            CHECK(g != nullptr);
            if (!g) continue;
            const std::vector<float> exact = pressure_field(c);
            std::vector<float> rhs(cell_count(c)), out(cell_count(c));
            CHECK(sage_flow_poisson_apply(g, exact.data(), rhs.data()) == SAGE_OK);
            for (SageFlowPressureMethod method : methods) {
                if (method == SAGE_FLOW_PRESSURE_FFT &&
                    boundary != SAGE_FLOW_BOUNDARY_PERIODIC) continue;
                SageFlowPressureSolverConfig sc = sage_flow_pressure_solver_default();
                SageFlowPressureSolveReport report = {};
                std::vector<double> ms;
                sc.method = method; sc.tolerance = 1e-4f;
                sc.max_iterations = 50000u;
                for (int sample = 0; sample < 5; ++sample) {
                    const auto begin = std::chrono::steady_clock::now();
                    const SageResult result = sage_flow_pressure_solve_ex(
                        g, rhs.data(), nullptr, out.data(), &sc, &report);
                    const auto end = std::chrono::steady_clock::now();
                    CHECK(result == SAGE_OK && report.converged);
                    ms.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
                }
                std::sort(ms.begin(), ms.end());
                std::printf("[m27-bench] %u^2 %s method=%d p50=%.3fms p95=%.3fms sweeps=%u residual=%.2e scratch=%zuB\n",
                            n, boundary == SAGE_FLOW_BOUNDARY_PERIODIC ? "periodic" : "walls",
                            (int)method, ms[2], ms[4], report.iterations,
                            (double)report.residual, report.scratch_bytes);
            }
            sage_flow_destroy(g);
        }

    for (int dim = 2; dim <= 3; ++dim)
        for (uint32_t n : (dim == 2 ? std::vector<uint32_t>{32u, 64u, 128u}
                                 : std::vector<uint32_t>{16u, 32u, 64u})) {
            SageFlowConfig c = sage_flow_config_default();
            c.dims[0] = c.dims[1] = n;
            c.dims[2] = dim == 2 ? 1u : n;
            c.cell_size_m = 1.0f / n;
            c.gravity_m_s2[0] = c.gravity_m_s2[1] = c.gravity_m_s2[2] = 0.0f;
            SageFlowGrid* g = sage_flow_create(&c, nullptr);
            CHECK(g != nullptr);
            if (!g) continue;
            SageFlowPressureSolverConfig sc = sage_flow_pressure_solver_default();
            sc.method = SAGE_FLOW_PRESSURE_PCG;
            sc.max_iterations = 2000u;
            sc.tolerance = 1e-4f;
            CHECK(sage_flow_pressure_solver_set(g, &sc) == SAGE_OK);
            std::vector<double> ms;
            SageFlowStats stats = {};
            SageFlowPressureSolveReport report = {};
            for (int sample = 0; sample < 5; ++sample) {
                SageFlowView view;
                CHECK(sage_flow_view(g, &view) == SAGE_OK);
                std::fill(view.u, view.u + (size_t)(n + 1u) * n * c.dims[2], 0.0f);
                std::fill(view.v, view.v + (size_t)n * (n + 1u) * c.dims[2], 0.0f);
                std::fill(view.w, view.w + (size_t)n * n * (c.dims[2] + 1u), 0.0f);
                /* Repeat the same cold projection workload in every sample. */
                std::fill(view.pressure, view.pressure + cell_count(c), 0.0f);
                for (uint32_t z = 0; z < c.dims[2]; ++z)
                    for (uint32_t y = 0; y < n; ++y)
                        for (uint32_t x = 1; x < n; ++x)
                            view.u[(size_t)x + (size_t)(n + 1u) * (y + (size_t)n * z)] =
                                (float)(0.2 * std::sin(2.0 * 3.14159265358979323846 * x / n));
                const auto begin = std::chrono::steady_clock::now();
                const SageResult result = sage_flow_step(g, 0.002f);
                const auto end = std::chrono::steady_clock::now();
                CHECK(result == SAGE_OK);
                ms.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
                CHECK(sage_flow_get_stats(g, &stats) == SAGE_OK);
                CHECK(sage_flow_pressure_last_report(g, &report) == SAGE_OK);
            }
            std::sort(ms.begin(), ms.end());
            std::printf("[m27-step] %u^%d PCG p50=%.3fms p95=%.3fms sweeps=%u residual=%.2e div=%.2e scratch=%zuB\n",
                        n, dim, ms[2], ms[4], report.iterations,
                        (double)report.residual, (double)stats.divergence_l2,
                        report.scratch_bytes);
            sage_flow_destroy(g);
        }
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
        benchmark();
        return failures ? 1 : 0;
    }
    portfolio_fixture(16, 16, 1, SAGE_FLOW_BOUNDARY_WALLS, -1);
    portfolio_fixture(16, 16, 1, SAGE_FLOW_BOUNDARY_PERIODIC, -1);
    portfolio_fixture(16, 8, 1, SAGE_FLOW_BOUNDARY_WALLS, 8);
    portfolio_fixture(8, 8, 8, SAGE_FLOW_BOUNDARY_WALLS, -1);
    portfolio_fixture(8, 8, 8, SAGE_FLOW_BOUNDARY_PERIODIC, -1);
    rejection_and_topology();
    variable_coefficient_fixture();
    step_contract();
    if (failures) { std::fprintf(stderr, "sage_m27_test: %d failures\n", failures); return 1; }
    std::printf("sage_m27_test: OK\n");
    return 0;
}
