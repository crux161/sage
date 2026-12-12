/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M27 pressure-solver benchmark: time to a common residual (1e-6), peak
 * solver workspace and p50/p95 sage_flow timestep cost at increasing
 * resolutions, printed as Markdown tables for docs/ROADMAP.md.
 *
 *   sage_m27_bench           full run (32^3 / 64^3 / 128^3; several minutes)
 *   sage_m27_bench --quick   32^3 only (CTest smoke)
 *
 * Stationary methods are capped per resolution so the run stays bounded; a
 * capped solve is reported with the residual it reached, never as converged.
 * CPU backends are single-threaded; vk-pcg-mg runs on the first Vulkan
 * compute device (skipped when there is none) and reports its device memory.
 */
#include "sage/sage_flow.h"
#include "sage/sage_pressure.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

using Clock = std::chrono::steady_clock;
static SageGpuDevice* g_gpu = nullptr;
static double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

static std::string cpu_name() {
#if defined(__APPLE__)
    char buf[256] = {0};
    size_t n = sizeof(buf);
    if (sysctlbyname("machdep.cpu.brand_string", buf, &n, nullptr, 0) == 0) return buf;
#endif
    return "unknown CPU";
}

struct Problem {
    SagePressureProblem pb{};
    std::vector<uint8_t> types;
    std::vector<float> rhs;
    size_t cells() const { return types.size(); }
};

/* Closed box with a sphere obstacle (radius n/4) and a smooth manufactured rhs. */
static Problem make_obstacle(uint32_t n) {
    Problem P;
    P.pb.dims[0] = P.pb.dims[1] = P.pb.dims[2] = n;
    P.pb.cell_size_m = 1.0f / (float)n;
    P.pb.boundary[0] = P.pb.boundary[1] = P.pb.boundary[2] = SAGE_PRESSURE_BOUNDARY_WALL;
    P.types.assign((size_t)n * n * n, 0u);
    std::vector<float> ref(P.types.size());
    double r = n / 4.0, c0 = n * 0.5;
    for (uint32_t k = 0; k < n; ++k)
        for (uint32_t j = 0; j < n; ++j)
            for (uint32_t i = 0; i < n; ++i) {
                size_t id = i + (size_t)n * (j + (size_t)n * k);
                double dx = i + 0.5 - c0, dy = j + 0.5 - c0 * 0.8, dz = k + 0.5 - c0;
                if (dx * dx + dy * dy + dz * dz < r * r) P.types[id] = SAGE_PRESSURE_CELL_SOLID;
                double x = (i + 0.5) / n, y = (j + 0.5) / n, z = (k + 0.5) / n;
                ref[id] = P.types[id] ? 0.0f
                                      : (float)(std::sin(6.283185 * x) * std::cos(6.283185 * y) +
                                                0.5 * std::cos(6.283185 * z) + 0.3 * x * y);
            }
    P.pb.cell_type = P.types.data();
    P.rhs.resize(P.types.size());
    sage_pressure_apply(&P.pb, ref.data(), P.rhs.data());
    return P;
}

static Problem make_periodic(uint32_t n) {
    Problem P;
    P.pb.dims[0] = P.pb.dims[1] = P.pb.dims[2] = n;
    P.pb.cell_size_m = 1.0f / (float)n;
    P.pb.boundary[0] = P.pb.boundary[1] = P.pb.boundary[2] = SAGE_PRESSURE_BOUNDARY_PERIODIC;
    P.types.assign((size_t)n * n * n, 0u);
    P.pb.cell_type = P.types.data();
    std::vector<float> ref(P.types.size());
    for (uint32_t k = 0; k < n; ++k)
        for (uint32_t j = 0; j < n; ++j)
            for (uint32_t i = 0; i < n; ++i)
                ref[i + (size_t)n * (j + (size_t)n * k)] =
                    (float)(std::sin(6.283185 * (i + 2.0 * j) / n) + 0.4 * std::cos(6.283185 * 3.0 * k / n));
    P.rhs.resize(P.types.size());
    sage_pressure_apply(&P.pb, ref.data(), P.rhs.data());
    return P;
}

static uint32_t stationary_cap(uint32_t n) { return n <= 32u ? 20000u : (n <= 64u ? 6000u : 1500u); }

static bool is_stationary(SagePressureSolverKind k) {
    return k == SAGE_PRESSURE_SOLVER_JACOBI || k == SAGE_PRESSURE_SOLVER_RBGS || k == SAGE_PRESSURE_SOLVER_SOR;
}

static void bench_solve(const char* scene, uint32_t n, const Problem& P, SagePressureSolverKind k) {
    SagePressureConfig c = sage_pressure_config_default();
    c.solver = k;
    c.tolerance = 1e-6f;
    c.max_iterations = is_stationary(k) ? stationary_cap(n) : 4000u;
    c.warm_start = 0; /* every solve starts from zero: time to tolerance, not reuse */
    c.gpu = g_gpu;
    SagePressureSolver* s = sage_pressure_create(&c, nullptr);
    std::vector<float> out(P.cells(), 0.0f);
    SagePressureReport r1{}, r2{};
    if (!s) {
        std::printf("| %s | %u^3 | %s | create failed | | | | | | |\n", scene, n, sage_pressure_solver_name(k));
        return;
    }
    auto t0 = Clock::now();
    SageResult rc1 = sage_pressure_solve(s, &P.pb, P.rhs.data(), out.data(), &r1);
    double cold = ms_since(t0);
    t0 = Clock::now();
    SageResult rc2 = sage_pressure_solve(s, &P.pb, P.rhs.data(), out.data(), &r2);
    double hot = ms_since(t0);
    if (rc1 != SAGE_OK || rc2 != SAGE_OK) {
        std::printf("| %s | %u^3 | %s | error %d / %d | | | | | | |\n", scene, n, sage_pressure_solver_name(k),
                    (int)rc1, (int)rc2);
        sage_pressure_destroy(s);
        return;
    }
    char res[64];
    if (r2.converged) std::snprintf(res, sizeof(res), "%.2f", hot);
    else std::snprintf(res, sizeof(res), "> %.0f (res %.1e)", hot, (double)r2.residual);
    char gpu[32] = "-";
    if (r2.gpu_bytes) std::snprintf(gpu, sizeof(gpu), "%.1f", r2.gpu_bytes / 1048576.0);
    std::printf("| %s | %u^3 | %s | %s | %u | %.1e | %.1f | %s | %.1f | %s |\n", scene, n,
                sage_pressure_solver_name(k), sage_pressure_status_name(r2.status), r2.iterations,
                (double)r2.residual, std::max(0.0, cold - hot) /* cold - hot; noise floors at 0 */, res,
                r2.peak_workspace_bytes / 1048576.0, gpu);
    std::fflush(stdout);
    sage_pressure_destroy(s);
}

static double pct(std::vector<double> v, double q) {
    std::sort(v.begin(), v.end());
    size_t i = (size_t)std::min<double>((double)v.size() - 1.0, std::floor(q * (double)(v.size() - 1) + 0.5));
    return v[i];
}

/* Heated plume around a sphere in a closed box: full sage_flow steps. */
static void bench_flow(uint32_t n, SagePressureSolverKind k, int steps) {
    SageFlowConfig c = sage_flow_config_default();
    c.dims[0] = c.dims[1] = c.dims[2] = n;
    c.cell_size_m = 1.0f / (float)n;
    c.pressure_solver = k;
    c.pressure_tolerance = 1e-6f;
    c.pressure_iterations = is_stationary(k) ? 20000u : 4000u;
    c.buoyancy_per_k = 1.0f / 300.0f;
    c.gpu = g_gpu;
    SageFlowGrid* g = sage_flow_create(&c, nullptr);
    if (!g) return;
    double r = n / 6.0, c0 = n * 0.5;
    for (uint32_t kk = 0; kk < n; ++kk)
        for (uint32_t j = 0; j < n; ++j)
            for (uint32_t i = 0; i < n; ++i) {
                double dx = i + 0.5 - c0, dy = j + 0.5 - n * 0.55, dz = kk + 0.5 - c0;
                if (dx * dx + dy * dy + dz * dz < r * r) sage_flow_set_solid_cell(g, i, j, kk, 1);
            }
    SageFlowView v;
    sage_flow_view(g, &v);
    std::vector<double> t;
    uint64_t iters = 0;
    float post = 0.0f;
    SageFlowStats st{};
    const float dt = 0.5f / (float)n; /* CFL-scaled */
    for (int s = 0; s < steps; ++s) {
        for (uint32_t kk = n / 2 - n / 8; kk < n / 2 + n / 8; ++kk)
            for (uint32_t i = n / 2 - n / 8; i < n / 2 + n / 8; ++i)
                for (uint32_t j = 1; j < 1 + n / 16 + 1; ++j) {
                    size_t id = i + (size_t)n * (j + (size_t)n * kk);
                    if (!v.solid[id]) v.temperature[id] = 380.0f;
                }
        auto t0 = Clock::now();
        sage_flow_step(g, dt);
        t.push_back(ms_since(t0));
        sage_flow_get_stats(g, &st);
        iters += st.pressure_iterations;
        if (st.divergence_l2 > post) post = st.divergence_l2;
    }
    std::printf("| %u^3 | %s | %d | %.1f | %.1f | %.1f | %.1e | %.1e | %u |\n", n, sage_pressure_solver_name(k), steps,
                pct(t, 0.5), pct(t, 0.95), (double)iters / steps, (double)st.pressure_residual, (double)post,
                st.pressure_failed_solves);
    std::fflush(stdout);
    sage_flow_destroy(g);
}

int main(int argc, char** argv) {
    bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;
    bool large_only = argc > 1 && std::strcmp(argv[1], "--large") == 0; /* just the 256^3 rows */
    {
        SageGpuDeviceConfig gc = sage_gpu_device_config_default();
        gc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        gc.memory_budget_bytes = 4ull << 30; /* authoring budget; the 128 MiB default caps at 128^3 */
        g_gpu = sage_gpu_device_create(&gc);
        SageGpuInfo info{};
        if (g_gpu) sage_gpu_device_info(g_gpu, &info);
        if (g_gpu && (info.backend != SAGE_GPU_BACKEND_VULKAN || !info.has_compute)) {
            sage_gpu_device_destroy(g_gpu);
            g_gpu = nullptr;
        }
        std::printf("M27 pressure benchmark on %s (single-threaded CPU; GPU %s; %s build)\n\n",
                    cpu_name().c_str(), g_gpu ? info.device_name : "none",
#ifdef NDEBUG
                    "optimized"
#else
                    "debug"
#endif
        );
    }
    std::vector<SagePressureSolverKind> all = {SAGE_PRESSURE_SOLVER_JACOBI, SAGE_PRESSURE_SOLVER_RBGS,
                                               SAGE_PRESSURE_SOLVER_SOR,    SAGE_PRESSURE_SOLVER_CG,
                                               SAGE_PRESSURE_SOLVER_PCG_MIC0, SAGE_PRESSURE_SOLVER_PCG_MG};
    std::vector<SagePressureSolverKind> per = {SAGE_PRESSURE_SOLVER_FFT, SAGE_PRESSURE_SOLVER_CG,
                                               SAGE_PRESSURE_SOLVER_PCG_MIC0, SAGE_PRESSURE_SOLVER_PCG_MG};
    if (g_gpu) {
        all.push_back(SAGE_PRESSURE_SOLVER_VK_PCG_MG);
        per.push_back(SAGE_PRESSURE_SOLVER_VK_PCG_MG);
    }
    std::vector<uint32_t> sizes = quick ? std::vector<uint32_t>{32u} : std::vector<uint32_t>{32u, 64u, 128u};

    std::printf("### Time to residual 1e-6 (zero start)\n\n");
    std::printf("| Scene | Grid | Solver | Status | Iterations | Residual | Setup ms | Solve ms | Peak host workspace MiB | GPU MiB |\n");
    std::printf("| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |\n");
    for (uint32_t n : sizes) {
        if (large_only) break;
        Problem P = make_obstacle(n);
        for (SagePressureSolverKind k : all) bench_solve("walls + sphere", n, P, k);
    }
    if (!quick) { /* the two multigrid paths only, at the largest supported grid */
        Problem P = make_obstacle(256u);
        bench_solve("walls + sphere", 256u, P, SAGE_PRESSURE_SOLVER_PCG_MG);
        if (g_gpu) bench_solve("walls + sphere", 256u, P, SAGE_PRESSURE_SOLVER_VK_PCG_MG);
    }
    if (large_only) {
        if (g_gpu) sage_gpu_device_destroy(g_gpu);
        return 0;
    }
    for (uint32_t n : sizes) {
        Problem P = make_periodic(n);
        for (SagePressureSolverKind k : per) bench_solve("periodic", n, P, k);
    }

    std::printf("\n### sage_flow timestep (heated plume around a sphere, closed box)\n\n");
    std::printf("| Grid | Solver | Steps | p50 ms | p95 ms | Mean iterations | Last residual | Max post-div 1/s | Failed |\n");
    std::printf("| --- | --- | --- | --- | --- | --- | --- | --- | --- |\n");
    for (uint32_t n : sizes) {
        int steps = quick ? 8 : (n <= 32u ? 40 : (n <= 64u ? 16 : 6));
        for (SagePressureSolverKind k : all) {
            if (n >= 64u && (k == SAGE_PRESSURE_SOLVER_JACOBI || k == SAGE_PRESSURE_SOLVER_RBGS)) continue;
            if (n >= 128u && (k == SAGE_PRESSURE_SOLVER_SOR || k == SAGE_PRESSURE_SOLVER_CG)) continue;
            bench_flow(n, k, steps);
        }
    }
    if (g_gpu) sage_gpu_device_destroy(g_gpu);
    return 0;
}
