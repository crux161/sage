/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M28 liquid-solver comparison: SAGE_FLUID_CPU_FLIP (FLIP blend 0.95 and pure
 * PIC) against M20 SAGE_FLUID_CPU_PBF on identical scenes, printed as
 * Markdown tables for docs/ROADMAP.md.
 *
 *   sage_m28_bench           scenes at h = 0.025 m + 4k/16k/32k/131k/262k tiers
 *   sage_m28_bench --quick   short scenes and the 4k tier (CTest smoke)
 *
 * Every metric is computed here from the particles each backend returns, with
 * one estimator for all solvers:
 *   volume      region where the tent-weighted particle fill (cells of 2h) is
 *               >= 1/2; drift = end versus start, dip = largest deficit
 *               during the run (splash sheets, spray, impact compression)
 *   noise       RMS of (particle velocity - the same field smoothed through a
 *               2h grid and sampled back), relative to RMS velocity
 *   rotation    kinetic energy and angular momentum kept by a closed box in
 *               solid-body rotation without gravity (dissipation)
 *   cost        wall time per 1/60 s frame (p50/p95), peak allocation
 * The optional desktop reference solver (SAGE_FLUID_SPLISHSPLASH) is a plugin
 * slot; it is reported as unavailable when no plugin is registered.
 */
#include "sage/sage_fluid.h"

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

enum Solver { PBF, PIC, FLIP };
static const char* solver_name(Solver s) {
    return s == PBF ? "PBF (M20)" : s == PIC ? "PIC (blend 0)" : "FLIP (blend 0.95)";
}

struct Box {
    float lo[3], hi[3];
};

/* ------------------------------------------------------------------ */
/* Shared estimators on a 2h cell grid over the box.                   */
struct Grid {
    float cell, origin[3];
    int n[3];
    std::vector<float> fill;
    size_t idx(int i, int j, int k) const { return (size_t)i + (size_t)n[0] * (j + (size_t)n[1] * k); }
};

static Grid make_grid(const Box& b, float h) {
    Grid g;
    g.cell = 2 * h;
    for (int a = 0; a < 3; ++a) {
        g.origin[a] = b.lo[a];
        g.n[a] = std::max(1, (int)std::floor((b.hi[a] - b.lo[a]) / g.cell + 1e-4f));
    }
    g.fill.assign((size_t)g.n[0] * g.n[1] * g.n[2], 0.0f);
    return g;
}

/* Clamped tent stencil on cell centers. */
static void tent(const Grid& g, const float p[3], int b[3], float f[3]) {
    for (int a = 0; a < 3; ++a) {
        float x = (p[a] - g.origin[a]) / g.cell - 0.5f;
        if (g.n[a] <= 1 || !(x > 0)) {
            b[a] = 0;
            f[a] = 0;
        } else if (x >= g.n[a] - 1) {
            b[a] = g.n[a] - 2;
            f[a] = 1;
        } else {
            b[a] = (int)std::floor(x);
            f[a] = x - b[a];
        }
    }
}
template <class F>
static void nodes(const Grid& g, const int b[3], const float f[3], F&& fn) {
    for (int c = 0; c < 8; ++c) {
        int o[3] = {c & 1, (c >> 1) & 1, c >> 2};
        float w = 1;
        bool skip = false;
        for (int a = 0; a < 3; ++a) {
            if (o[a] && g.n[a] <= 1) skip = true;
            w *= o[a] ? f[a] : 1 - f[a];
        }
        if (skip || w == 0) continue;
        fn(g.idx(b[0] + o[0], b[1] + o[1], b[2] + o[2]), w);
    }
}

static double iso_volume(Grid& g, const SageFluidParticle* p, uint32_t n, float h) {
    std::fill(g.fill.begin(), g.fill.end(), 0.0f);
    float scale = h * h * h / (g.cell * g.cell * g.cell);
    for (uint32_t i = 0; i < n; ++i) {
        int b[3];
        float f[3];
        tent(g, p[i].position, b, f);
        nodes(g, b, f, [&](size_t id, float w) { g.fill[id] += w * scale; });
    }
    const int S = 4;
    double vol = 0;
    for (int k = 0; k < g.n[2]; ++k)
        for (int j = 0; j < g.n[1]; ++j)
            for (int i = 0; i < g.n[0]; ++i) {
                float lo = 1e30f, hi = -1e30f;
                for (int c = k - 1; c <= k + 1; ++c)
                    for (int bb = j - 1; bb <= j + 1; ++bb)
                        for (int a = i - 1; a <= i + 1; ++a) {
                            if (a < 0 || bb < 0 || c < 0 || a >= g.n[0] || bb >= g.n[1] ||
                                c >= g.n[2])
                                continue;
                            float v = g.fill[g.idx(a, bb, c)];
                            lo = std::min(lo, v);
                            hi = std::max(hi, v);
                        }
                if (lo >= 0.5f) {
                    vol += 1;
                } else if (hi >= 0.5f) {
                    int in = 0;
                    for (int sc = 0; sc < S; ++sc)
                        for (int sb = 0; sb < S; ++sb)
                            for (int sa = 0; sa < S; ++sa) {
                                float x[3] = {g.origin[0] + (i + (sa + 0.5f) / S) * g.cell,
                                              g.origin[1] + (j + (sb + 0.5f) / S) * g.cell,
                                              g.origin[2] + (k + (sc + 0.5f) / S) * g.cell};
                                int b[3];
                                float f[3], acc = 0;
                                tent(g, x, b, f);
                                nodes(g, b, f, [&](size_t id, float w) { acc += w * g.fill[id]; });
                                in += acc >= 0.5f;
                            }
                    vol += (double)in / (S * S * S);
                }
            }
    return vol * g.cell * g.cell * g.cell;
}

static double noise(const Grid& g0, const SageFluidParticle* p, uint32_t n) {
    Grid g = g0;
    size_t cells = g.fill.size();
    std::vector<double> mom(cells * 3, 0.0), wt(cells, 0.0);
    for (uint32_t i = 0; i < n; ++i) {
        int b[3];
        float f[3];
        tent(g, p[i].position, b, f);
        nodes(g, b, f, [&](size_t id, float w) {
            wt[id] += w;
            for (int a = 0; a < 3; ++a) mom[3 * id + a] += w * p[i].velocity[a];
        });
    }
    for (size_t c = 0; c < cells; ++c)
        if (wt[c] > 0)
            for (int a = 0; a < 3; ++a) mom[3 * c + a] /= wt[c];
    double dev = 0, mag = 0;
    for (uint32_t i = 0; i < n; ++i) {
        int b[3];
        float f[3];
        double sm[3] = {0, 0, 0}, ws = 0;
        tent(g, p[i].position, b, f);
        nodes(g, b, f, [&](size_t id, float w) {
            if (wt[id] <= 0) return;
            ws += w;
            for (int a = 0; a < 3; ++a) sm[a] += w * mom[3 * id + a];
        });
        for (int a = 0; a < 3; ++a) {
            double s = ws > 0 ? sm[a] / ws : 0;
            dev += (p[i].velocity[a] - s) * (p[i].velocity[a] - s);
            mag += (double)p[i].velocity[a] * p[i].velocity[a];
        }
    }
    return mag > 0 ? std::sqrt(dev / mag) : 0;
}

/* ------------------------------------------------------------------ */
static SageFluidWorld* make_world(Solver s, float h, uint32_t capacity, const Box& box,
                                  bool gravity = true) {
    SageFluidConfig c = sage_fluid_config_default();
    c.backend = s == PBF ? SAGE_FLUID_CPU_PBF : SAGE_FLUID_CPU_FLIP;
    c.capacity = capacity;
    c.spacing_m = h;
    c.fixed_dt = 1.0f / 60.0f;
    c.max_substeps = 8u;
    c.iterations = 4u;
    c.memory_budget_bytes = 1ull << 30;
    if (!gravity) c.gravity[1] = 0;
    for (int a = 0; a < 3; ++a) {
        c.bounds_min[a] = box.lo[a];
        c.bounds_max[a] = box.hi[a];
    }
    c.flip_blend = s == PIC ? 0.0f : 0.95f;
    return sage_fluid_create(&c, nullptr);
}

static std::vector<SageFluidParticle> lattice(const float lo[3], const float hi[3], float h,
                                              const float v[3]) {
    std::vector<SageFluidParticle> out;
    int n[3];
    for (int a = 0; a < 3; ++a) n[a] = std::max(1, (int)std::lround((hi[a] - lo[a]) / h));
    for (int k = 0; k < n[2]; ++k)
        for (int j = 0; j < n[1]; ++j)
            for (int i = 0; i < n[0]; ++i) {
                SageFluidParticle p;
                std::memset(&p, 0, sizeof(p));
                p.position[0] = lo[0] + (i + 0.5f) * h;
                p.position[1] = lo[1] + (j + 0.5f) * h;
                p.position[2] = lo[2] + (k + 0.5f) * h;
                for (int a = 0; a < 3; ++a) p.velocity[a] = v ? v[a] : 0.0f;
                p.temperature_k = 293.15f;
                out.push_back(p);
            }
    return out;
}

struct Run {
    bool ok = false;
    uint32_t particles = 0;
    double mass_err = 0, vol_drift = 0, vol_dip = 0, noise = 0, ke_kept = 0, l_kept = 0;
    double p50 = 0, p95 = 0, peak_mib = 0;
    uint64_t failed = 0;
};

static void percentiles(std::vector<double> t, Run& r) {
    if (t.empty()) return;
    std::sort(t.begin(), t.end());
    r.p50 = t[t.size() / 2];
    r.p95 = t[std::min(t.size() - 1, (size_t)(t.size() * 0.95))];
}

enum Scene { REST, DAM, POUR, ROTATE };
static const char* scene_name(Scene s) {
    return s == REST ? "resting tank" : s == DAM ? "dam break" : s == POUR ? "pouring" : "rotating box";
}

static Run run_scene(Solver solver, Scene scene, float h, float seconds, float noise_at,
                     float pour_seconds) {
    Run r;
    Box box = {{0, 0, 0}, {1, 1, 1}};
    if (scene == ROTATE) box.hi[2] = 0.15f;
    SageFluidWorld* w = make_world(solver, h, 32768u, box, scene != ROTATE);
    if (!w) return r;
    std::vector<SageFluidParticle> init;
    if (scene == REST) {
        const float lo[3] = {0, 0, 0}, hi[3] = {1, 0.25f, 1};
        init = lattice(lo, hi, h, nullptr);
    } else if (scene == DAM) {
        const float lo[3] = {0, 0, 0}, hi[3] = {0.4f, 0.6f, 1};
        init = lattice(lo, hi, h, nullptr);
    } else if (scene == ROTATE) {
        const float lo[3] = {0, 0, 0}, hi[3] = {1, 1, 0.15f};
        init = lattice(lo, hi, h, nullptr);
        for (auto& p : init) {
            p.velocity[0] = -2.0f * (p.position[1] - 0.5f);
            p.velocity[1] = 2.0f * (p.position[0] - 0.5f);
        }
    }
    if (!init.empty() && sage_fluid_emit(w, init.data(), (uint32_t)init.size()) != SAGE_OK) {
        sage_fluid_destroy(w);
        return r;
    }
    Grid g = make_grid(box, h);
    const float dt = 1.0f / 60.0f;
    const int frames = (int)std::lround(seconds / dt);
    const int pour_frames = (int)std::lround(pour_seconds / dt);
    const int noise_frame = std::min(frames - 1, (int)std::lround(noise_at / dt) - 1);
    std::vector<double> times;
    double v0 = 0, e0 = 0, l0 = 0;
    uint64_t emitted = init.size();
    auto measure = [&](double* vol, double* ke, double* l) {
        uint32_t n = 0;
        const SageFluidParticle* p = sage_fluid_particles(w, &n);
        *vol = iso_volume(g, p, n, h);
        double e = 0, a = 0;
        for (uint32_t i = 0; i < n; ++i) {
            for (int k = 0; k < 3; ++k) e += (double)p[i].velocity[k] * p[i].velocity[k];
            a += (p[i].position[0] - 0.5) * p[i].velocity[1] -
                 (p[i].position[1] - 0.5) * p[i].velocity[0];
        }
        *ke = e;
        *l = a;
    };
    double vol = 0, ke = 0, l = 0;
    if (scene != POUR) measure(&v0, &e0, &l0);
    bool started = scene != POUR;
    for (int f = 0; f < frames; ++f) {
        if (scene == POUR && f < pour_frames) {
            const float lo[3] = {0.4f, 0.8f, 0.4f}, hi[3] = {0.6f, 0.8f + 2 * h, 0.6f};
            const float v[3] = {0, -1.0f, 0};
            std::vector<SageFluidParticle> e = lattice(lo, hi, h, v);
            if (sage_fluid_emit(w, e.data(), (uint32_t)e.size()) == SAGE_OK) emitted += e.size();
        }
        Clock::time_point t0 = Clock::now();
        if (sage_fluid_advance(w, dt, nullptr, nullptr, 0u) != SAGE_OK) {
            sage_fluid_destroy(w);
            return r;
        }
        times.push_back(ms_since(t0));
        if (scene == ROTATE && f == 0) measure(&v0, &e0, &l0); /* after the first projection */
        if (scene == POUR && f == pour_frames) {
            measure(&v0, &e0, &l0);
            started = true;
        }
        if (started && (f % 3 == 0 || f == frames - 1)) {
            measure(&vol, &ke, &l);
            r.vol_dip = std::max(r.vol_dip, 1 - vol / v0);
        }
        if (f == noise_frame) {
            uint32_t n = 0;
            const SageFluidParticle* p = sage_fluid_particles(w, &n);
            r.noise = noise(g, p, n);
        }
    }
    SageFluidStats s;
    sage_fluid_stats(w, &s);
    measure(&vol, &ke, &l);
    r.ok = true;
    r.particles = s.particle_count;
    r.mass_err = std::fabs((double)s.particle_count / (double)emitted - 1);
    r.vol_drift = vol / v0 - 1;
    r.ke_kept = e0 > 0 ? ke / e0 : 0;
    r.l_kept = l0 != 0 ? l / l0 : 0;
    r.peak_mib = s.allocated_bytes / (1024.0 * 1024.0);
    r.failed = s.pressure_failed_solves;
    percentiles(times, r);
    sage_fluid_destroy(w);
    return r;
}

int main(int argc, char** argv) {
    bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;
    std::printf("# M28 liquid-solver comparison (%s, %s)\n\n", cpu_name().c_str(),
                quick ? "quick" : "full");
    std::printf("Optional desktop reference solver (SAGE_FLUID_SPLISHSPLASH): %s.\n\n",
                sage_fluid_backend_available(SAGE_FLUID_SPLISHSPLASH)
                    ? "registered"
                    : "not registered in this build, not run");
    const float h = quick ? 0.05f : 0.025f;
    const float rest_s = quick ? 0.5f : 10.0f, dam_s = quick ? 0.5f : 10.0f,
                pour_s = quick ? 1.0f : 4.0f, rot_s = quick ? 0.5f : 3.0f,
                pour_len = quick ? 0.5f : 1.5f;
    std::printf("## Scenes (h = %.3f m, 1 m tank, 1/60 s frames)\n\n", (double)h);
    std::printf("| Scene | Solver | Particles | Mass err | Volume drift | Largest volume dip | "
                "Noise | KE kept | L kept | Frame p50 / p95 ms | Peak MiB |\n");
    std::printf("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |\n");
    int failures = 0;
    for (Scene sc : {REST, DAM, POUR, ROTATE}) {
        float secs = sc == REST ? rest_s : sc == DAM ? dam_s : sc == POUR ? pour_s : rot_s;
        for (Solver so : {PBF, PIC, FLIP}) {
            Run r = run_scene(so, sc, h, secs, sc == DAM ? std::min(1.0f, secs) : secs, pour_len);
            if (!r.ok) {
                std::printf("| %s | %s | failed |||||||||\n", scene_name(sc), solver_name(so));
                ++failures;
                continue;
            }
            char ke[32] = "-", lk[32] = "-", nz[32] = "-";
            if (sc != REST) std::snprintf(nz, sizeof nz, "%.3f", r.noise);
            if (sc == ROTATE) {
                std::snprintf(ke, sizeof ke, "%.1f%%", 100 * r.ke_kept);
                std::snprintf(lk, sizeof lk, "%.1f%%", 100 * r.l_kept);
            }
            std::printf("| %s (%.1f s) | %s | %u | %.0e | %+.2f%% | %.2f%% | %s | %s | %s | "
                        "%.2f / %.2f | %.1f |\n",
                        scene_name(sc), (double)secs, solver_name(so), r.particles, r.mass_err,
                        100 * r.vol_drift, 100 * r.vol_dip, nz, ke, lk, r.p50, r.p95,
                        r.peak_mib);
            if (so != PBF && r.failed) ++failures;
        }
    }
    std::printf("\n## Resource tiers (dam break, %s)\n\n", quick ? "0.5 s" : "2 s");
    std::printf("| Tier | Solver | Particles | Grid | Frame p50 / p95 ms | Peak MiB | "
                "Volume drift | Largest dip |\n");
    std::printf("| --- | --- | ---: | --- | ---: | ---: | ---: | ---: |\n");
    std::vector<uint32_t> tiers = {4096u};
    if (!quick) {
        tiers.push_back(16384u);
        tiers.push_back(32768u);
        tiers.push_back(131072u);
        tiers.push_back(262144u);
    }
    for (uint32_t tier : tiers) {
        const float th0 = std::cbrt(0.24f / (float)tier);
        for (Solver so : {PBF, FLIP}) {
            float th = th0;
            if (so == PBF && tier > SAGE_FLUID_MAX_CAPACITY) continue;
            Box box = {{0, 0, 0}, {1, 1, 1}};
            const float lo[3] = {0, 0, 0}, hi[3] = {0.4f, 0.6f, 1};
            std::vector<SageFluidParticle> init = lattice(lo, hi, th, nullptr);
            uint32_t cap = so == PBF ? SAGE_FLUID_MAX_CAPACITY : SAGE_FLUID_FLIP_MAX_CAPACITY;
            while (init.size() > cap) { /* lattice rounding can overshoot the tier */
                th *= 1.005f;
                init = lattice(lo, hi, th, nullptr);
            }
            SageFluidWorld* w = make_world(so, th, (uint32_t)init.size(), box);
            if (!w || sage_fluid_emit(w, init.data(), (uint32_t)init.size()) != SAGE_OK) {
                std::printf("| %u | %s | create failed |||||\n", tier, solver_name(so));
                sage_fluid_destroy(w);
                ++failures;
                continue;
            }
            Grid g = make_grid(box, th);
            double v0 = iso_volume(g, init.data(), (uint32_t)init.size(), th), dip = 0, vol = v0;
            std::vector<double> times;
            Run r;
            const int frames = quick ? 30 : 120;
            bool ok = true;
            for (int f = 0; f < frames && ok; ++f) {
                Clock::time_point t0 = Clock::now();
                ok = sage_fluid_advance(w, 1.0f / 60.0f, nullptr, nullptr, 0u) == SAGE_OK;
                times.push_back(ms_since(t0));
                if (f % 6 == 5 || f == frames - 1) {
                    uint32_t n = 0;
                    const SageFluidParticle* p = sage_fluid_particles(w, &n);
                    vol = iso_volume(g, p, n, th);
                    dip = std::max(dip, 1 - vol / v0);
                }
            }
            SageFluidStats s;
            sage_fluid_stats(w, &s);
            percentiles(times, r);
            char grid[48] = "-";
            if (so != PBF)
                std::snprintf(grid, sizeof grid, "%ux%ux%u", s.grid_dims[0], s.grid_dims[1],
                              s.grid_dims[2]);
            std::printf("| %u | %s | %u | %s | %.2f / %.2f | %.1f | %+.2f%% | %.2f%% |\n", tier,
                        solver_name(so), s.particle_count, grid, r.p50, r.p95,
                        s.allocated_bytes / (1024.0 * 1024.0), 100 * (vol / v0 - 1), 100 * dip);
            if (!ok) ++failures;
            sage_fluid_destroy(w);
        }
    }
    std::printf("\nNoise is measured on the dam break at %s and at the end of the pouring and "
                "rotating runs; KE/L kept on the rotating box after %.1f s from the first "
                "projected frame. Volume drift for pouring is measured from the end of pouring. "
                "PBF runs %s; both CPU solvers are single-threaded here.\n",
                quick ? "0.5 s" : "1 s", (double)rot_s,
                "4 constraint iterations with adaptive substeps (<= 8 per frame)");
    return failures ? 1 : 0;
}
