/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M28 Hybrid PIC/FLIP liquids: functional and numerical-contract tests for
 * SAGE_FLUID_CPU_FLIP.
 *
 *   1. configuration and validation (backend, limits, rejected solvers)
 *   2. transfer contracts: constant velocity and momentum through the
 *      particle/grid transfers; gravity applied exactly once
 *   3. source-free tanks: particle mass within 1e-5 and reconstructed volume
 *      within 1% over 10 simulated seconds (resting tank and dam break, 3D and
 *      2D), divergence after projection, pressure convergence
 *   4. PIC/FLIP blend: vortex retention against pure PIC without kinetic
 *      energy growth
 *   5. colliders: resting floor reaction balances the liquid weight; a held
 *      sphere receives Archimedes' buoyancy and no sideways push; a film slides
 *      down an off-grid incline (cut-cell boundary); a moving
 *      SDF collider pushes liquid without particles entering it
 *   6. mass-neutral reseeding, emission, memory budget, determinism (serial
 *      and sage_jobs) and PBF availability
 */
#include "sage/sage_fluid.h"
#include "sage/sage_jobs.h"
#include "sage/sage_phys.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

static int g_failures = 0;
#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                             \
        }                                                                             \
    } while (0)

static SageFluidConfig flip_config(float blend = 0.95f) {
    SageFluidConfig c = sage_fluid_config_default();
    c.backend = SAGE_FLUID_CPU_FLIP;
    c.capacity = 32768u;
    c.spacing_m = 0.05f; /* grid cell 0.1 m */
    c.fixed_dt = 1.0f / 60.0f;
    c.max_substeps = 8u;
    c.memory_budget_bytes = 64ull << 20;
    for (int k = 0; k < 3; ++k) {
        c.bounds_min[k] = 0.0f;
        c.bounds_max[k] = 1.0f;
    }
    c.flip_blend = blend;
    return c;
}

/* Lattice block at the configured spacing, offset by a quarter spacing so
 * particles sit at the 2x2x2 sub-cell centers of each grid cell. */
static uint32_t emit_lattice(SageFluidWorld* w, const SageFluidConfig& c, const float lo[3],
                             const float hi[3], const float vel[3]) {
    std::vector<SageFluidParticle> parts;
    float h = c.spacing_m;
    int dims = (int)c.dimensions;
    int n[3] = {1, 1, 1};
    for (int k = 0; k < dims; ++k) n[k] = (int)std::lround((hi[k] - lo[k]) / h);
    for (int k = 0; k < n[2]; ++k)
        for (int j = 0; j < n[1]; ++j)
            for (int i = 0; i < n[0]; ++i) {
                SageFluidParticle p;
                std::memset(&p, 0, sizeof(p));
                p.position[0] = lo[0] + (i + 0.5f) * h;
                p.position[1] = lo[1] + (j + 0.5f) * h;
                p.position[2] = dims == 3 ? lo[2] + (k + 0.5f) * h : 0.0f;
                for (int a = 0; a < 3; ++a) p.velocity[a] = vel ? vel[a] : 0.0f;
                p.temperature_k = 293.15f;
                parts.push_back(p);
            }
    if (sage_fluid_emit(w, parts.data(), (uint32_t)parts.size()) != SAGE_OK) return 0u;
    return (uint32_t)parts.size();
}

static SageFluidStats stats_of(const SageFluidWorld* w) {
    SageFluidStats s;
    sage_fluid_stats(w, &s);
    return s;
}

/* ------------------------------------------------------------------ */
static void test_config() {
    CHECK(sage_fluid_backend_available(SAGE_FLUID_CPU_FLIP));
    CHECK(!sage_fluid_backend_has_gas(SAGE_FLUID_CPU_FLIP));
    CHECK(sage_fluid_backend_available(SAGE_FLUID_CPU_PBF)); /* PBF stays available */
    SageFluidConfig d = sage_fluid_config_default();
    CHECK(d.flip_blend == 0.95f && d.flip_reseed == 1 && d.flip_pressure_iterations == 200u &&
          d.flip_volume_correction == 0.5f && d.flip_cfl == 1.0f);

    SageFluidConfig c = flip_config();
    SageFluidWorld* w = sage_fluid_create(&c, nullptr);
    CHECK(w != nullptr);
    if (w) {
        SageFluidStats s = stats_of(w);
        CHECK(s.backend == SAGE_FLUID_CPU_FLIP);
        CHECK(s.grid_dims[0] == 10u && s.grid_dims[1] == 10u && s.grid_dims[2] == 10u);
        CHECK(std::fabs(s.grid_cell_size_m - 0.1f) < 1e-6f);
        SageFluidGasInfo gi;
        CHECK(sage_fluid_gas_info(w, &gi) == SAGE_ERR_NOT_FOUND);
        sage_fluid_destroy(w);
    }
    struct Bad {
        const char* what;
        void (*edit)(SageFluidConfig*);
    } bad[] = {
        {"blend < 0", [](SageFluidConfig* x) { x->flip_blend = -0.1f; }},
        {"blend > 1", [](SageFluidConfig* x) { x->flip_blend = 1.5f; }},
        {"blend nan", [](SageFluidConfig* x) { x->flip_blend = NAN; }},
        {"cfl 0", [](SageFluidConfig* x) { x->flip_cfl = 0.0f; }},
        {"fft", [](SageFluidConfig* x) { x->flip_pressure_solver = SAGE_PRESSURE_SOLVER_FFT; }},
        {"vk without gpu",
         [](SageFluidConfig* x) { x->flip_pressure_solver = SAGE_PRESSURE_SOLVER_VK_PCG_MG; }},
        {"solver out of range",
         [](SageFluidConfig* x) { x->flip_pressure_solver = SAGE_PRESSURE_SOLVER_COUNT; }},
        {"tolerance 0", [](SageFluidConfig* x) { x->flip_pressure_tolerance = 0.0f; }},
        {"iterations 0", [](SageFluidConfig* x) { x->flip_pressure_iterations = 0u; }},
        {"volume correction > 1", [](SageFluidConfig* x) { x->flip_volume_correction = 2.0f; }},
        {"capacity above FLIP max",
         [](SageFluidConfig* x) { x->capacity = SAGE_FLUID_FLIP_MAX_CAPACITY + 1u; }},
        {"budget below storage", [](SageFluidConfig* x) { x->memory_budget_bytes = 4096u; }},
    };
    for (const Bad& b : bad) {
        SageFluidConfig x = flip_config();
        b.edit(&x);
        SageFluidWorld* bw = sage_fluid_create(&x, nullptr);
        if (bw) std::fprintf(stderr, "accepted invalid config: %s\n", b.what);
        CHECK(bw == nullptr);
        sage_fluid_destroy(bw);
    }
    /* Desktop-tier capacity is FLIP-only. */
    SageFluidConfig big = flip_config();
    big.capacity = 262144u;
    SageFluidWorld* bw = sage_fluid_create(&big, nullptr);
    CHECK(bw != nullptr);
    sage_fluid_destroy(bw);
    SageFluidConfig pbf = sage_fluid_config_default();
    pbf.capacity = 262144u;
    pbf.memory_budget_bytes = 256ull << 20;
    CHECK(sage_fluid_create(&pbf, nullptr) == nullptr);
    std::printf("[m28] config: FLIP available, 10^3 grid at 0.1 m, %zu invalid configs refused\n",
                sizeof(bad) / sizeof(bad[0]));
}

/* ------------------------------------------------------------------ */
static void test_transfers() {
    const float lo[3] = {0.3f, 0.3f, 0.3f}, hi[3] = {0.7f, 0.7f, 0.7f};
    const float v0[3] = {0.4f, -0.25f, 0.15f};
    for (float blend : {0.0f, 1.0f, 0.95f}) {
        SageFluidConfig c = flip_config(blend);
        c.gravity[1] = 0.0f;
        c.flip_volume_correction = 0.0f;
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (!w) continue;
        uint32_t n = emit_lattice(w, c, lo, hi, v0);
        CHECK(n == 512u);
        CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u) == SAGE_OK);
        uint32_t cnt = 0;
        const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
        double maxdev = 0, mean_dx = 0;
        for (uint32_t i = 0; i < cnt; ++i)
            for (int a = 0; a < 3; ++a)
                maxdev = std::max(maxdev, (double)std::fabs(p[i].velocity[a] - v0[a]));
        for (uint32_t i = 0; i < cnt; ++i) mean_dx += p[i].position[0];
        mean_dx = mean_dx / cnt - 0.5;
        SageFluidStats s = stats_of(w);
        std::printf("[m28] transfer blend %.2f: constant velocity max |dv| %.2e m/s, momentum "
                    "error %.2e, drift x %.5f m (expect %.5f), div %.2e 1/s\n",
                    (double)blend, maxdev, (double)s.transfer_momentum_error, mean_dx,
                    (double)(v0[0] * c.fixed_dt), (double)s.divergence_l2);
        CHECK(maxdev < 1e-5);
        CHECK(s.transfer_momentum_error < 1e-6f);
        CHECK(std::fabs(mean_dx - v0[0] * c.fixed_dt) < 1e-5);
        sage_fluid_destroy(w);
    }
    /* Momentum of an arbitrary velocity field survives particle-to-grid. */
    {
        SageFluidConfig c = flip_config();
        c.gravity[1] = 0.0f;
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (w) {
            std::vector<SageFluidParticle> parts(3000);
            uint32_t h = 12345u;
            auto rnd = [&h]() {
                h = h * 1664525u + 1013904223u;
                return (float)(h >> 8) / 16777216.0f;
            };
            for (auto& p : parts) {
                std::memset(&p, 0, sizeof(p));
                for (int a = 0; a < 3; ++a) {
                    p.position[a] = 0.05f + 0.9f * rnd();
                    p.velocity[a] = 2.0f * rnd() - 1.0f;
                }
            }
            CHECK(sage_fluid_emit(w, parts.data(), (uint32_t)parts.size()) == SAGE_OK);
            CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u) == SAGE_OK);
            SageFluidStats s = stats_of(w);
            std::printf("[m28] transfer random field: particle-to-grid momentum error %.2e\n",
                        (double)s.transfer_momentum_error);
            CHECK(s.transfer_momentum_error < 1e-5f);
            sage_fluid_destroy(w);
        }
    }
    /* Gravity is applied once: a free-falling blob gains g*t, PIC and FLIP. */
    for (float blend : {0.0f, 0.95f}) {
        SageFluidConfig c = flip_config(blend);
        for (int k = 0; k < 3; ++k) {
            c.bounds_min[k] = -2.0f;
            c.bounds_max[k] = 2.0f;
        }
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (!w) continue;
        const float blo[3] = {-0.2f, 1.2f, -0.2f}, bhi[3] = {0.2f, 1.6f, 0.2f};
        emit_lattice(w, c, blo, bhi, nullptr);
        const int steps = 30;
        for (int i = 0; i < steps; ++i)
            CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u) == SAGE_OK);
        uint32_t cnt = 0;
        const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
        double vy = 0;
        for (uint32_t i = 0; i < cnt; ++i) vy += p[i].velocity[1];
        vy /= cnt;
        double expect = -9.81 * steps * (double)c.fixed_dt;
        std::printf("[m28] free fall blend %.2f: mean vy %.5f m/s after %.3f s (g t = %.5f)\n",
                    (double)blend, vy, steps * (double)c.fixed_dt, expect);
        CHECK(std::fabs(vy - expect) < 1e-3 * std::fabs(expect));
        sage_fluid_destroy(w);
    }
}

/* ------------------------------------------------------------------ */
struct TankResult {
    double mass_err, vol_err_max, vol_err_end, ke_end, div_max, comp_max;
    uint64_t failed, reseeded;
    float res_max;
};

static TankResult run_tank(uint32_t dims, bool dam_break, float seconds, float blend = 0.95f,
                           float correction = -1.0f, float spacing = 0.05f) {
    SageFluidConfig c = flip_config(blend);
    c.spacing_m = spacing;
    c.dimensions = dims;
    if (correction >= 0.0f) c.flip_volume_correction = correction;
    if (dims == 2) {
        c.bounds_min[2] = -0.1f;
        c.bounds_max[2] = 0.1f;
    }
    TankResult r{};
    SageFluidWorld* w = sage_fluid_create(&c, nullptr);
    CHECK(w != nullptr);
    if (!w) return r;
    float lo[3] = {0.0f, 0.0f, 0.0f}, hi[3] = {1.0f, 0.4f, 1.0f};
    if (dam_break) {
        hi[0] = 0.4f;
        hi[1] = 0.6f;
    }
    if (dims == 2) lo[2] = hi[2] = 0.0f;
    emit_lattice(w, c, lo, hi, nullptr);
    SageFluidStats s0 = stats_of(w);
    const int steps = (int)std::lround(seconds / c.fixed_dt);
    for (int i = 0; i < steps; ++i) {
        CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u) == SAGE_OK);
        SageFluidStats s = stats_of(w);
        double ve = std::fabs((double)s.reconstructed_volume_m3 / s0.reconstructed_volume_m3 - 1);
        r.vol_err_max = std::max(r.vol_err_max, ve);
        r.div_max = std::max(r.div_max, (double)s.divergence_l2);
        r.comp_max = std::max(r.comp_max, (double)s.compressed_volume_m3 / s0.reconstructed_volume_m3);
        r.res_max = std::max(r.res_max, s.pressure_residual);
    }
    SageFluidStats s = stats_of(w);
    r.mass_err = std::fabs(s.particle_mass_kg / s0.particle_mass_kg - 1.0);
    r.vol_err_end = std::fabs((double)s.reconstructed_volume_m3 / s0.reconstructed_volume_m3 - 1);
    r.ke_end = s.kinetic_energy_j;
    r.failed = s.pressure_failed_solves;
    r.reseeded = s.reseeded_particles;
    std::printf("[m28] %s %uD h %.4f blend %.2f corr %.2f: %u particles, %.0f s: mass err %.1e, volume "
                "err max %.2f%% end %.2f%%, clumped max %.2f%%, KE end %.3e J, div RMS max %.2e 1/s, residual max "
                "%.1e, failed solves %llu, reseeded %llu, substeps %llu\n",
                dam_break ? "dam break" : "resting tank", dims, (double)c.spacing_m, (double)blend,
                (double)c.flip_volume_correction, s.particle_count, (double)seconds, r.mass_err,
                100 * r.vol_err_max, 100 * r.vol_err_end, 100 * r.comp_max, r.ke_end, r.div_max, (double)r.res_max,
                (unsigned long long)r.failed, (unsigned long long)r.reseeded,
                (unsigned long long)s.substeps_total);
    sage_fluid_destroy(w);
    return r;
}

static void test_tanks() {
    /* Exit: particle mass within 1e-5 and reconstructed volume drift within 1%
     * over 10 s. Drift is end versus start; the largest transient deficit
     * (splash sheets and impact compression) is reported beside it. */
    TankResult rest = run_tank(3, false, 10.0f);
    CHECK(rest.mass_err < 1e-5);
    CHECK(rest.vol_err_max < 0.01);
    CHECK(rest.failed == 0u);
    TankResult dam = run_tank(3, true, 10.0f, 0.95f, -1.0f, 0.025f);
    CHECK(dam.mass_err < 1e-5);
    CHECK(dam.vol_err_end < 0.01);
    CHECK(dam.vol_err_max < 0.10);
    CHECK(dam.failed == 0u);
    TankResult dam2 = run_tank(2, true, 10.0f, 0.95f, -1.0f, 0.00625f);
    CHECK(dam2.mass_err < 1e-5);
    CHECK(dam2.vol_err_end < 0.01);
    CHECK(dam2.vol_err_max < 0.10);
    CHECK(dam2.failed == 0u);
    /* Without the volume correction the drift is measured, not hidden. */
    TankResult raw = run_tank(3, true, 10.0f, 0.95f, 0.0f, 0.025f);
    CHECK(raw.vol_err_end > dam.vol_err_end);
}

/* ------------------------------------------------------------------ */
/* Closed box filled with liquid in solid-body rotation, no gravity. */
static void run_vortex(float blend, float seconds, double* ke_ratio, double* ke_max_ratio,
                       double* l_ratio) {
    SageFluidConfig c = flip_config(blend);
    c.gravity[1] = 0.0f;
    c.spacing_m = 0.025f;
    c.bounds_max[2] = 0.2f;
    SageFluidWorld* w = sage_fluid_create(&c, nullptr);
    CHECK(w != nullptr);
    if (!w) return;
    const float lo[3] = {0, 0, 0}, hi[3] = {1, 1, 0.2f};
    emit_lattice(w, c, lo, hi, nullptr);
    uint32_t cnt = 0;
    SageFluidParticle* p = const_cast<SageFluidParticle*>(sage_fluid_particles(w, &cnt));
    std::vector<SageFluidParticle> init(p, p + cnt);
    const float omega = 2.0f;
    for (auto& q : init) {
        q.velocity[0] = -omega * (q.position[1] - 0.5f);
        q.velocity[1] = omega * (q.position[0] - 0.5f);
    }
    sage_fluid_destroy(w);
    w = sage_fluid_create(&c, nullptr);
    CHECK(sage_fluid_emit(w, init.data(), cnt) == SAGE_OK);
    auto ang = [&](const SageFluidWorld* ww) {
        uint32_t n = 0;
        const SageFluidParticle* pp = sage_fluid_particles(ww, &n);
        double l = 0;
        for (uint32_t i = 0; i < n; ++i)
            l += (pp[i].position[0] - 0.5) * pp[i].velocity[1] -
                 (pp[i].position[1] - 0.5) * pp[i].velocity[0];
        return l;
    };
    /* The first projection removes the wall-normal part of solid-body rotation
     * in the corners; energy is measured from the projected field. */
    CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u) == SAGE_OK);
    double e0 = stats_of(w).kinetic_energy_j, l0 = ang(w), emax = e0;
    const int steps = (int)std::lround(seconds / c.fixed_dt);
    for (int i = 0; i < steps; ++i) {
        CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u) == SAGE_OK);
        emax = std::max(emax, (double)stats_of(w).kinetic_energy_j);
    }
    *ke_ratio = stats_of(w).kinetic_energy_j / e0;
    *ke_max_ratio = emax / e0;
    *l_ratio = ang(w) / l0;
    sage_fluid_destroy(w);
}

static void test_vortex() {
    double ke[3], kmax[3], lr[3];
    const float blends[3] = {0.0f, 0.95f, 1.0f};
    for (int i = 0; i < 3; ++i) {
        run_vortex(blends[i], 3.0f, &ke[i], &kmax[i], &lr[i]);
        std::printf("[m28] vortex blend %.2f: KE retained %.1f%% after 3 s (max %.2f%% of start), "
                    "angular momentum %.1f%%\n",
                    (double)blends[i], 100 * ke[i], 100 * kmax[i], 100 * lr[i]);
    }
    CHECK(ke[1] > ke[0] + 0.05); /* the selected blend retains clearly more than PIC */
    CHECK(kmax[1] <= 1.01);      /* and never gains energy */
    CHECK(kmax[0] <= 1.01);
    CHECK(lr[1] > lr[0]);
}

/* ------------------------------------------------------------------ */
struct PlaneCollider {
    float height, velocity[3];
    float sum[3];
    uint32_t calls;
};
static float plane_distance(void* ctx, const float p[3], float n[3], float v[3]) {
    PlaneCollider* c = (PlaneCollider*)ctx;
    n[0] = 0;
    n[1] = 1;
    n[2] = 0;
    for (int k = 0; k < 3; ++k) v[k] = c->velocity[k];
    return p[1] - c->height;
}
static void plane_reaction(void* ctx, const float[3], const float impulse[3]) {
    PlaneCollider* c = (PlaneCollider*)ctx;
    for (int k = 0; k < 3; ++k) c->sum[k] += impulse[k];
    c->calls++;
}
struct Sphere {
    float center[3], radius, velocity[3];
    float sum[3];
};
static float sphere_distance(void* ctx, const float p[3], float n[3], float v[3]) {
    Sphere* s = (Sphere*)ctx;
    float d[3], l = 0;
    for (int k = 0; k < 3; ++k) {
        d[k] = p[k] - s->center[k];
        l += d[k] * d[k];
    }
    l = std::sqrt(l);
    for (int k = 0; k < 3; ++k) {
        n[k] = l > 1e-6f ? d[k] / l : (k == 1 ? 1.0f : 0.0f);
        v[k] = s->velocity[k];
    }
    return l - s->radius;
}
static void sphere_reaction(void* ctx, const float[3], const float impulse[3]) {
    Sphere* s = (Sphere*)ctx;
    for (int k = 0; k < 3; ++k) s->sum[k] += impulse[k];
}

static void test_colliders() {
    /* A liquid layer resting on a collider floor: the pressure impulse the
     * floor receives balances the liquid weight. */
    {
        SageFluidConfig c = flip_config();
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (w) {
            PlaneCollider floor{};
            floor.height = 0.2f;
            SageFluidCollider col{&floor, plane_distance, plane_reaction};
            const float lo[3] = {0, 0.2f, 0}, hi[3] = {1, 0.5f, 1};
            emit_lattice(w, c, lo, hi, nullptr);
            for (int i = 0; i < 60; ++i)
                CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, &col, 1u) == SAGE_OK);
            std::memset(floor.sum, 0, sizeof(floor.sum));
            SageFluidStats s0 = stats_of(w);
            const int steps = 60;
            for (int i = 0; i < steps; ++i)
                CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, &col, 1u) == SAGE_OK);
            SageFluidStats s = stats_of(w);
            double weight_impulse = -s.particle_mass_kg * 9.81 * steps * (double)c.fixed_dt;
            uint32_t cnt = 0;
            const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
            float ymin = 1;
            for (uint32_t i = 0; i < cnt; ++i) ymin = std::min(ymin, p[i].position[1]);
            std::printf("[m28] floor collider: reaction y %.2f N s over 1 s, weight impulse %.2f "
                        "N s (%.2f%%), stats %.2f N s, lowest particle %.4f m (floor 0.2)\n",
                        (double)floor.sum[1], weight_impulse,
                        100 * ((double)floor.sum[1] / weight_impulse - 1),
                        (double)(s.momentum_exchange_ns[1] - s0.momentum_exchange_ns[1]),
                        (double)ymin);
            CHECK(std::fabs((double)floor.sum[1] / weight_impulse - 1) < 0.05);
            CHECK(std::fabs((double)(s.momentum_exchange_ns[1] - s0.momentum_exchange_ns[1]) -
                            (double)floor.sum[1]) < 1e-2 * std::fabs((double)floor.sum[1]));
            CHECK(ymin > 0.2f - 1e-4f);
            CHECK(floor.calls >= 60u);
            sage_fluid_destroy(w);
        }
    }
    /* A sphere moving through a tank: liquid is pushed, no particle stays
     * inside it, the collider receives the opposing impulse and mass holds. */
    {
        SageFluidConfig c = flip_config();
        c.spacing_m = 0.025f;
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (w) {
            const float lo[3] = {0, 0, 0}, hi[3] = {1, 0.5f, 1};
            emit_lattice(w, c, lo, hi, nullptr);
            Sphere sp{{0.25f, 0.25f, 0.5f}, 0.12f, {0.5f, 0, 0}, {0, 0, 0}};
            SageFluidCollider col{&sp, sphere_distance, sphere_reaction};
            SageFluidStats s0 = stats_of(w);
            double inside_max = 0, px_early = 0;
            for (int i = 0; i < 60; ++i) {
                if (i == 15) {
                    uint32_t n15 = 0;
                    const SageFluidParticle* q = sage_fluid_particles(w, &n15);
                    for (uint32_t k = 0; k < n15; ++k) px_early += q[k].velocity[0];
                    px_early *= s0.particle_mass_kg / n15;
                }
                CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, &col, 1u) == SAGE_OK);
                uint32_t cnt = 0;
                const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
                float n3[3], v3[3];
                for (uint32_t k = 0; k < cnt; ++k)
                    inside_max = std::max(
                        inside_max, (double)-sphere_distance(&sp, p[k].position, n3, v3));
                sp.center[0] += sp.velocity[0] * c.fixed_dt;
            }
            uint32_t cnt = 0;
            const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
            double px = 0;
            for (uint32_t k = 0; k < cnt; ++k) px += p[k].velocity[0];
            SageFluidStats s = stats_of(w);
            px *= s.particle_mass_kg / cnt;
            std::printf("[m28] moving sphere: collider impulse x %.3f N s, liquid momentum x %.3f "
                        "N s at 0.25 s (%.3f at 1 s, after the far wall), deepest particle inside the solved pose %.4f m (cell %.3f), "
                        "mass err %.1e\n",
                        (double)sp.sum[0], px_early, px, inside_max, (double)s.grid_cell_size_m,
                        std::fabs(s.particle_mass_kg / s0.particle_mass_kg - 1));
            CHECK(sp.sum[0] < 0.0f);
            CHECK(px_early > 0.0);
            CHECK(inside_max < 1e-3);
            CHECK(s.particle_mass_kg == s0.particle_mass_kg);
            CHECK(s.pressure_failed_solves == 0u);
            sage_fluid_destroy(w);
        }
    }
}

/* Archimedes: a submerged sphere held still in a resting tank receives the
 * buoyancy of the liquid it displaces (rho g V up) and no sideways impulse,
 * wherever it sits relative to the grid. Liquid is seeded outside the sphere
 * only, so the level and volume are those of the tank minus the sphere. */
static void test_buoyancy() {
    const float centers[2][3] = {{0.5f, 0.25f, 0.5f}, {0.513f, 0.231f, 0.487f}};
    for (int t = 0; t < 2; ++t) {
        SageFluidConfig c = flip_config();
        c.spacing_m = 0.025f;
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (!w) continue;
        Sphere sp{{centers[t][0], centers[t][1], centers[t][2]}, 0.12f, {0, 0, 0}, {0, 0, 0}};
        std::vector<SageFluidParticle> parts;
        const float h = c.spacing_m;
        for (float z = 0.25f * h; z < 1.0f; z += h)
            for (float y = 0.25f * h; y < 0.5f; y += h)
                for (float x = 0.25f * h; x < 1.0f; x += h) {
                    float pt[3] = {x, y, z}, n3[3], v3[3];
                    if (sphere_distance(&sp, pt, n3, v3) < 0.25f * h) continue;
                    SageFluidParticle q{};
                    q.position[0] = x;
                    q.position[1] = y;
                    q.position[2] = z;
                    q.temperature_k = 293.0f;
                    parts.push_back(q);
                }
        CHECK(sage_fluid_emit(w, parts.data(), (uint32_t)parts.size()) == SAGE_OK);
        SageFluidCollider col{&sp, sphere_distance, sphere_reaction};
        for (int i = 0; i < 90; ++i)
            CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, &col, 1u) == SAGE_OK);
        std::memset(sp.sum, 0, sizeof(sp.sum));
        const int steps = 60;
        for (int i = 0; i < steps; ++i)
            CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, &col, 1u) == SAGE_OK);
        const double vol = 4.0 / 3.0 * 3.14159265358979 * 0.12 * 0.12 * 0.12;
        const double expect = c.material.density_kg_m3 * 9.81 * vol * steps * c.fixed_dt;
        std::printf("[m28] buoyancy, sphere at (%.3f, %.3f, %.3f): impulse (%.2f, %.2f, %.2f) N s "
                    "over 1 s, rho g V t = %.2f N s (%+.1f%%)\n",
                    (double)sp.center[0], (double)sp.center[1], (double)sp.center[2],
                    (double)sp.sum[0], (double)sp.sum[1], (double)sp.sum[2], expect,
                    100.0 * ((double)sp.sum[1] / expect - 1.0));
        /* Cut-cell faces put the error at +5% (aligned) / +12% (off-grid);
         * whole-cell solids gave +24% / +35%. */
        CHECK(std::fabs((double)sp.sum[1] / expect - 1.0) < 0.15);
        CHECK(std::fabs((double)sp.sum[0]) < 0.02 * expect);
        CHECK(std::fabs((double)sp.sum[2]) < 0.02 * expect);
        sage_fluid_destroy(w);
    }
}

/* A film about one cell thick on a 30-degree incline that does not lie on
 * grid lines must slide: with whole-cell solids it rests on the stair steps
 * of the voxelized slope. Measures the mean down-slope velocity after 0.4 s
 * against frictionless sliding, g sin(30) t = 1.96 m/s. */
struct Incline {
    float point[3], normal[3];
};
static float incline_distance(void* ctx, const float p[3], float n[3], float v[3]) {
    Incline* s = (Incline*)ctx;
    float d = 0;
    for (int k = 0; k < 3; ++k) {
        d += (p[k] - s->point[k]) * s->normal[k];
        n[k] = s->normal[k];
        v[k] = 0;
    }
    return d;
}
static void test_incline() {
    const float ang = 30.0f * 3.14159265f / 180.0f;
    Incline inc{{0.5f, 0.42f, 0.5f}, {std::sin(ang), std::cos(ang), 0}};
    const float down[3] = {std::cos(ang), -std::sin(ang), 0};
    SageFluidConfig c = flip_config();
    c.spacing_m = 0.025f;
    c.bounds_max[0] = 1.5f;
    SageFluidWorld* w = sage_fluid_create(&c, nullptr);
    CHECK(w != nullptr);
    if (!w) return;
    std::vector<SageFluidParticle> parts;
    const float h = c.spacing_m;
    for (float z = 0.25f * h; z < 1.0f; z += h)
        for (float y = 0.25f * h; y < 1.0f; y += h)
            for (float x = 0.25f * h; x < 0.45f; x += h) {
                float pt[3] = {x, y, z}, n3[3], v3[3];
                float d = incline_distance(&inc, pt, n3, v3);
                if (d < 0.25f * h || d > 0.25f * h + 0.06f) continue;
                SageFluidParticle q{};
                q.position[0] = x;
                q.position[1] = y;
                q.position[2] = z;
                q.temperature_k = 293.0f;
                parts.push_back(q);
            }
    CHECK(sage_fluid_emit(w, parts.data(), (uint32_t)parts.size()) == SAGE_OK);
    SageFluidCollider col{&inc, incline_distance, nullptr};
    const int steps = 24;
    for (int i = 0; i < steps; ++i)
        CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, &col, 1u) == SAGE_OK);
    uint32_t cnt = 0;
    const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
    double vdown = 0, below = 0;
    for (uint32_t k = 0; k < cnt; ++k) {
        float n3[3], v3[3];
        vdown += p[k].velocity[0] * down[0] + p[k].velocity[1] * down[1];
        below = std::max(below, (double)-incline_distance(&inc, p[k].position, n3, v3));
    }
    vdown /= cnt ? cnt : 1;
    const double ideal = 9.81 * std::sin(ang) * steps * c.fixed_dt;
    std::printf("[m28] incline film (%u particles, 30 deg, off-grid): mean down-slope velocity "
                "%.3f m/s after 0.4 s, frictionless %.3f m/s (%.0f%%), deepest below the "
                "surface %.4f m\n",
                cnt, vdown, ideal, 100.0 * vdown / ideal, below);
    /* Cut-cell faces: 28% of frictionless; whole-cell solids: 15%. */
    CHECK(vdown > 0.22 * ideal);
    CHECK(below < 1e-3);
    sage_fluid_destroy(w);
}

/* A moving, spinning M19 mesh SDF (unit cube scaled to 0.2 m) sweeps through
 * a tank through sage_fluid_mesh_distance: the same collider path as PBF. */
static void test_mesh_sdf() {
    const float v[8][3] = {{-.5f, -.5f, -.5f}, {.5f, -.5f, -.5f}, {.5f, .5f, -.5f},
                           {-.5f, .5f, -.5f},  {-.5f, -.5f, .5f}, {.5f, -.5f, .5f},
                           {.5f, .5f, .5f},    {-.5f, .5f, .5f}};
    const uint32_t idx[36] = {0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                              3, 7, 6, 3, 6, 2, 0, 4, 7, 0, 7, 3, 1, 2, 6, 1, 6, 5};
    SagePhysMeshSdf sdf;
    std::memset(&sdf, 0, sizeof(sdf));
    CHECK(sage_phys_build_mesh_sdf(&v[0][0], 8u, idx, 36u, 24u, &sdf) == SAGE_OK);
    float nrm[3], vel[3];
    const float center[3] = {0, 0, 0}, outside[3] = {2, 0, 0};
    CHECK(sage_phys_mesh_sdf_sample(&sdf, center, nrm) < 0.0f);
    CHECK(sage_phys_mesh_sdf_sample(&sdf, outside, nrm) > 0.0f);
    SageFluidConfig c = flip_config();
    c.spacing_m = 0.025f;
    SageFluidWorld* w = sage_fluid_create(&c, nullptr);
    CHECK(w != nullptr);
    if (w) {
        const float lo[3] = {0, 0, 0}, hi[3] = {1, 0.4f, 1};
        emit_lattice(w, c, lo, hi, nullptr);
        SageFluidSdfCollider body;
        std::memset(&body, 0, sizeof(body));
        body.sdf = &sdf;
        body.scale = 0.2f;
        body.translation[0] = 0.2f;
        body.translation[1] = 0.2f;
        body.translation[2] = 0.5f;
        body.velocity[0] = 0.5f;
        body.angular_velocity[1] = 2.0f;
        body.rotation[3] = 1.0f;
        SageFluidCollider col{&body, sage_fluid_mesh_distance, nullptr};
        SageFluidStats s0 = stats_of(w);
        double deepest = 0;
        float angle = 0;
        for (int i = 0; i < 60; ++i) {
            CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, &col, 1u) == SAGE_OK);
            uint32_t cnt = 0;
            const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
            for (uint32_t k = 0; k < cnt; ++k)
                deepest = std::max(
                    deepest, (double)-sage_fluid_mesh_distance(&body, p[k].position, nrm, vel));
            body.translation[0] += body.velocity[0] * c.fixed_dt;
            angle += body.angular_velocity[1] * c.fixed_dt;
            body.rotation[1] = std::sin(0.5f * angle);
            body.rotation[3] = std::cos(0.5f * angle);
        }
        SageFluidStats s = stats_of(w);
        std::printf("[m28] moving mesh SDF (M19 cube, 0.5 m/s, 2 rad/s): collider impulse x %.3f "
                    "N s, deepest particle inside the pose it was solved against %.4f m (cell %.3f), mass err %.1e, failed "
                    "solves %llu\n",
                    (double)(s.momentum_exchange_ns[0] - s0.momentum_exchange_ns[0]), deepest,
                    (double)s.grid_cell_size_m,
                    std::fabs(s.particle_mass_kg / s0.particle_mass_kg - 1),
                    (unsigned long long)s.pressure_failed_solves);
        CHECK(s.momentum_exchange_ns[0] - s0.momentum_exchange_ns[0] < 0.0f);
        CHECK(deepest < 1e-3);
        CHECK(s.particle_mass_kg == s0.particle_mass_kg);
        CHECK(s.pressure_failed_solves == 0u);
        sage_fluid_destroy(w);
    }
    sage_phys_mesh_sdf_free(&sdf);
}

/* ------------------------------------------------------------------ */
static void test_reseed_emit_budget() {
    /* Reseeding: a closed box at rest with one emptied interior cell and one
     * overfull cell. Particles move into the hole; the count never changes. */
    {
        SageFluidConfig c = flip_config();
        c.gravity[1] = 0.0f;
        c.flip_volume_correction = 0.0f;
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (w) {
            std::vector<SageFluidParticle> parts;
            for (int k = 0; k < 20; ++k)
                for (int j = 0; j < 20; ++j)
                    for (int i = 0; i < 20; ++i) {
                        SageFluidParticle p{};
                        p.position[0] = (i + 0.5f) * 0.05f;
                        p.position[1] = (j + 0.5f) * 0.05f;
                        p.position[2] = (k + 0.5f) * 0.05f;
                        bool hole = i / 2 == 4 && j / 2 == 4 && k / 2 == 4;
                        if (!hole) parts.push_back(p);
                    }
            for (int e = 0; e < 24; ++e) {
                SageFluidParticle p{};
                p.position[0] = 0.62f + 0.001f * e;
                p.position[1] = 0.65f;
                p.position[2] = 0.65f;
                parts.push_back(p);
            }
            CHECK(sage_fluid_emit(w, parts.data(), (uint32_t)parts.size()) == SAGE_OK);
            CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u) == SAGE_OK);
            uint32_t cnt = 0, in_hole = 0;
            const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
            for (uint32_t i = 0; i < cnt; ++i)
                in_hole += p[i].position[0] > 0.4f && p[i].position[0] < 0.5f &&
                           p[i].position[1] > 0.4f && p[i].position[1] < 0.5f &&
                           p[i].position[2] > 0.4f && p[i].position[2] < 0.5f;
            SageFluidStats s = stats_of(w);
            std::printf("[m28] reseed: %llu particles relocated, %u now in the emptied cell, "
                        "count %u (emitted %zu)\n",
                        (unsigned long long)s.reseeded_particles, in_hole, cnt, parts.size());
            CHECK(s.reseeded_particles >= 4u);
            CHECK(in_hole >= 4u);
            CHECK(cnt == parts.size());
            sage_fluid_destroy(w);
        }
    }
    /* Pouring: emission is the only mass source and is accounted exactly. */
    {
        SageFluidConfig c = flip_config();
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (w) {
            uint32_t emitted = 0;
            for (int i = 0; i < 240; ++i) {
                const float lo[3] = {0.4f, 0.8f, 0.4f}, hi[3] = {0.6f, 0.85f, 0.6f};
                const float v[3] = {0, -1.0f, 0};
                if (i < 90) emitted += emit_lattice(w, c, lo, hi, v);
                CHECK(sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u) == SAGE_OK);
            }
            SageFluidStats s = stats_of(w);
            double expect = emitted * 1000.0 * 0.05 * 0.05 * 0.05;
            std::printf("[m28] pouring (1.5 s pour, 2.5 s settle): %u emitted, mass %.4f kg (expect %.4f), volume %.4f m^3 "
                        "(particle volume %.4f)\n",
                        emitted, s.particle_mass_kg, expect, (double)s.reconstructed_volume_m3,
                        (double)s.displaced_volume_m3);
            CHECK(s.particle_count == emitted);
            CHECK(std::fabs(s.particle_mass_kg / expect - 1) < 1e-6);
            CHECK(std::fabs((double)s.reconstructed_volume_m3 / s.displaced_volume_m3 - 1) < 0.05);
            sage_fluid_destroy(w);
        }
    }
    /* Budget: storage fits, the pressure workspace does not. The advance
     * fails before any particle moves. */
    {
        SageFluidConfig c = flip_config();
        SageFluidWorld* w = sage_fluid_create(&c, nullptr);
        SageFluidStats s = stats_of(w);
        sage_fluid_destroy(w);
        c.memory_budget_bytes = s.allocated_bytes + 1024u;
        w = sage_fluid_create(&c, nullptr);
        CHECK(w != nullptr);
        if (w) {
            const float lo[3] = {0, 0, 0}, hi[3] = {0.5f, 0.5f, 0.5f};
            uint32_t n = emit_lattice(w, c, lo, hi, nullptr);
            uint32_t cnt = 0;
            const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
            std::vector<SageFluidParticle> before(p, p + cnt);
            SageResult rc = sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u);
            p = sage_fluid_particles(w, &cnt);
            std::printf("[m28] budget: %llu B storage, advance -> %d, particles unchanged %d\n",
                        (unsigned long long)s.allocated_bytes, (int)rc,
                        (int)(std::memcmp(before.data(), p, cnt * sizeof(*p)) == 0));
            CHECK(rc == SAGE_ERR_NOMEM);
            CHECK(cnt == n && std::memcmp(before.data(), p, cnt * sizeof(*p)) == 0);
            CHECK(stats_of(w).pressure_failed_solves == 1u);
            sage_fluid_destroy(w);
        }
    }
}

/* ------------------------------------------------------------------ */
static std::vector<SageFluidParticle> dam_state(SageJobPool* jobs, uint32_t steps) {
    SageFluidConfig c = flip_config();
    c.spacing_m = 0.025f;
    c.jobs = jobs;
    SageFluidWorld* w = sage_fluid_create(&c, nullptr);
    std::vector<SageFluidParticle> out;
    if (!w) return out;
    const float lo[3] = {0, 0, 0}, hi[3] = {0.4f, 0.6f, 1.0f};
    emit_lattice(w, c, lo, hi, nullptr);
    for (uint32_t i = 0; i < steps; ++i) sage_fluid_advance(w, c.fixed_dt, nullptr, nullptr, 0u);
    uint32_t cnt = 0;
    const SageFluidParticle* p = sage_fluid_particles(w, &cnt);
    out.assign(p, p + cnt);
    sage_fluid_destroy(w);
    return out;
}

static void test_determinism() {
    std::vector<SageFluidParticle> a = dam_state(nullptr, 60), b = dam_state(nullptr, 60);
    SageJobPoolConfig jc{4u};
    SageJobPool* pool = sage_jobs_create(&jc);
    CHECK(pool != nullptr);
    std::vector<SageFluidParticle> c = dam_state(pool, 60);
    sage_jobs_destroy(pool);
    bool same = !a.empty() && a.size() == b.size() &&
                std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0;
    bool same_jobs = a.size() == c.size() &&
                     std::memcmp(a.data(), c.data(), a.size() * sizeof(a[0])) == 0;
    std::printf("[m28] determinism: repeat identical %d, 4-worker sage_jobs identical %d "
                "(%zu particles, 1 s)\n",
                (int)same, (int)same_jobs, a.size());
    CHECK(same);
    CHECK(same_jobs);
}

int main() {
    test_config();
    test_transfers();
    test_tanks();
    test_vortex();
    test_colliders();
    test_buoyancy();
    test_incline();
    test_mesh_sdf();
    test_reseed_emit_budget();
    test_determinism();
    if (g_failures) {
        std::fprintf(stderr, "sage_m28_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m28_test: all checks passed\n");
    return 0;
}
