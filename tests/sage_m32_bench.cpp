// SPDX-License-Identifier: Apache-2.0
// M32 scheduling / ECS / streaming benchmark.
//
// Sections that use only the pre-M32 API (parallel_for, dispatch/wait, serial
// systems, synchronous streaming) also compile against the M31 headers, so
// the same source measures the baseline. M32-only sections are guarded by
// SAGE_JOBS_ABI_VERSION. Usage: sage_m32_bench [--smoke] [--workers=a,b,c]
#include "sage/sage_ecs.h"
#include "sage/sage_jobs.h"
#include "sage/sage_platform.h"
#include "sage/sage_stream.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(SAGE_JOBS_ABI_VERSION)
#define M32 1
#else
#define M32 0
#endif

static bool g_smoke = false;
using Clock = std::chrono::steady_clock;
static double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

template <class F>
static double median_ms(int reps, F&& f) {
    std::vector<double> v;
    for (int i = 0; i < reps; ++i) {
        auto t0 = Clock::now();
        f();
        v.push_back(ms_since(t0));
    }
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// ------------------------------------------------------------ kernels

static std::atomic<uint64_t> g_sink{0};

static void heavy_range(uint32_t b, uint32_t e, uint32_t, void*) {
    float acc = 0;
    for (uint32_t i = b; i < e; ++i) {
        float x = float(i) * 1e-4f;
        for (int k = 0; k < 48; ++k) x = x * 0.999f + std::sin(x) * 0.001f;
        acc += x;
    }
    g_sink.fetch_add(uint64_t(acc));
}

static void small_task(uint32_t, uint32_t, uint32_t, void*) {
    heavy_range(0, 400, 0, nullptr); // ~20 us
}

// Pre-M32 pools returned SAGE_ERR_BUSY when another batch owned them; callers
// then ran the batch inline. M32 pools accept concurrent batches.
static void parallel_for_or_inline(SageJobPool* pool, uint32_t n, uint32_t grain) {
    if (sage_jobs_parallel_for(pool, n, grain, heavy_range, nullptr) != SAGE_OK)
        heavy_range(0, n, 0, nullptr);
}

static void bench_jobs(const std::vector<uint32_t>& workers) {
    const uint32_t items = g_smoke ? 20000u : 400000u;
    const uint32_t tasks = g_smoke ? 50u : 1000u;
    std::printf("\n### Jobs (%s API)\n\n", M32 ? "M32" : "pre-M32");
    std::printf("| Workers | parallel_for ms | 4 threads x parallel_for ms | %u x 20 us tasks ms "
                "(dispatch+wait each) |%s\n",
                tasks, M32 ? " submit all, wait ms | empty task ns | empty chain ns/link |" : "");
    std::printf("| ---: | ---: | ---: | ---: |%s\n", M32 ? " ---: | ---: | ---: |" : "");
    for (uint32_t w : workers) {
        SageJobPoolConfig c = {w};
        SageJobPool* pool = sage_jobs_create(&c);
        double pf = median_ms(5, [&] { parallel_for_or_inline(pool, items, 256); });
        double pf4 = median_ms(3, [&] {
            std::vector<std::thread> ts;
            for (int t = 0; t < 4; ++t)
                ts.emplace_back([&] { parallel_for_or_inline(pool, items / 4, 256); });
            for (auto& t : ts) t.join();
        });
        double serial_tasks = median_ms(3, [&] {
            for (uint32_t i = 0; i < tasks; ++i) {
                uint64_t token = 0;
                if (sage_jobs_dispatch(pool, small_task, nullptr, &token) == SAGE_OK)
                    sage_jobs_wait(pool, token);
            }
        });
        std::printf("| %u | %.2f | %.2f | %.2f |", w, pf, pf4, serial_tasks);
#if M32
        std::vector<SageTaskHandle> hs(tasks);
        double all_tasks = median_ms(3, [&] {
            for (uint32_t i = 0; i < tasks; ++i) {
                uint64_t token = 0;
                sage_jobs_dispatch(pool, small_task, nullptr, &token);
                hs[i] = token;
            }
            for (uint32_t i = 0; i < tasks; ++i) sage_jobs_wait(pool, hs[i]);
        });
        SageTaskDesc d;
        std::memset(&d, 0, sizeof(d));
        d.struct_size = sizeof(d);
        d.priority = SAGE_TASK_PRIORITY_NORMAL;
        d.function = [](const SageTaskContext*, void*) -> SageResult { return SAGE_OK; };
        double empty = median_ms(5, [&] {
            for (uint32_t i = 0; i < tasks; ++i) sage_jobs_submit(pool, &d, &hs[i]);
            for (uint32_t i = 0; i < tasks; ++i) sage_jobs_task_wait(pool, hs[i], nullptr);
        });
        double chain = median_ms(5, [&] {
            for (uint32_t i = 0; i < tasks; ++i) {
                d.dependencies = i ? &hs[i - 1] : nullptr;
                d.dependency_count = i ? 1u : 0u;
                sage_jobs_submit(pool, &d, &hs[i]);
            }
            for (uint32_t i = 0; i < tasks; ++i) sage_jobs_task_wait(pool, hs[i], nullptr);
            d.dependencies = nullptr;
            d.dependency_count = 0;
        });
        std::printf(" %.2f | %.0f | %.0f |", all_tasks, empty * 1e6 / tasks, chain * 1e6 / tasks);
#endif
        std::printf("\n");
        sage_jobs_destroy(pool);
    }
}

// ---------------------------------------------------------------- ECS

struct SysArg {
    uint32_t component; // M32: extension component id; pre-M32: unused
    uint32_t salt;
    std::vector<float>* lanes; // pre-M32 storage
};

static void heavy_system(SageWorld* w, const SageSystemContext* ctx, void* user) {
    SysArg* a = static_cast<SysArg*>(user);
    float* data;
    uint32_t count;
#if M32
    SageComponentView v;
    if (sage_ecs_component_view(w, a->component, &v) != SAGE_OK) return;
    data = static_cast<float*>(v.components);
    count = v.count;
#else
    (void)w;
    data = a->lanes->data();
    count = uint32_t(a->lanes->size());
#endif
    for (uint32_t i = 0; i < count; ++i) {
        float x = data[i] + float(ctx->simulation_tick + a->salt) * 1e-3f;
        for (int k = 0; k < 24; ++k) x = x * 0.999f + std::sin(x) * 0.001f;
        data[i] = x;
    }
}

static void bench_ecs(const std::vector<uint32_t>& workers) {
    const uint32_t entities = g_smoke ? 2000u : 20000u;
    const uint32_t systems = 8;
    const int frames = g_smoke ? 3 : 30;
    std::printf("\n### ECS: %u systems x %u entities, %d frames (%s)\n\n", systems, entities, frames,
                M32 ? "declared, disjoint writes" : "serial systems");
    std::printf("| Workers | ms/frame |%s\n", M32 ? " phases parallel | peak in flight |" : "");
    std::printf("| ---: | ---: |%s\n", M32 ? " ---: | ---: |" : "");
    for (uint32_t w : workers) {
        SageWorldConfig cfg = sage_ecs_config_default();
        cfg.max_entities = entities + 16;
        SageWorld* world = sage_ecs_world_create(&cfg);
        std::vector<SysArg> args(systems);
        std::vector<std::vector<float>> lanes(systems, std::vector<float>(entities, 0.5f));
        std::vector<SageEntity> ents(entities);
        for (uint32_t i = 0; i < entities; ++i) ents[i] = sage_ecs_entity_create(world);
        SageJobPoolConfig pc = {w};
        SageJobPool* pool = sage_jobs_create(&pc);
        for (uint32_t s = 0; s < systems; ++s) {
            args[s].salt = s;
            args[s].lanes = &lanes[s];
#if M32
            SageComponentDesc cd;
            std::memset(&cd, 0, sizeof(cd));
            cd.struct_size = sizeof(cd);
            cd.size = sizeof(float);
            cd.alignment = 4;
            std::string name = "lane" + std::to_string(s);
            cd.name = name.c_str();
            sage_ecs_component_register(world, &cd, &args[s].component);
            float init = 0.5f;
            for (uint32_t i = 0; i < entities; ++i)
                sage_ecs_component_set(world, ents[i], args[s].component, &init);
            SageSystemDesc d;
            std::memset(&d, 0, sizeof(d));
            d.struct_size = sizeof(d);
            d.phase = SAGE_PHASE_FIXED_UPDATE;
            d.function = heavy_system;
            d.user_data = &args[s];
            d.writes = &args[s].component;
            d.write_count = 1;
            sage_ecs_system_register_ex(world, &d);
#else
            sage_ecs_system_register(world, SAGE_PHASE_FIXED_UPDATE, heavy_system, &args[s]);
#endif
        }
#if M32
        sage_jobs_bind_world(pool, world);
#endif
        sage_ecs_advance(world, 1.0f / 60.0f); // warm
        auto t0 = Clock::now();
        for (int f = 0; f < frames; ++f) sage_ecs_advance(world, 1.0f / 60.0f);
        double ms = ms_since(t0) / frames;
        std::printf("| %u | %.2f |", w, ms);
#if M32
        SageWorldStats st;
        st.struct_size = sizeof(st);
        sage_ecs_world_get_stats(world, &st);
        std::printf(" %llu | %llu |", (unsigned long long)st.parallel_phases,
                    (unsigned long long)st.concurrent_peak);
        sage_jobs_bind_world(nullptr, world);
#endif
        std::printf("\n");
        sage_jobs_destroy(pool);
        sage_ecs_world_destroy(world);
    }
}

static void bench_locality(void) {
    const uint32_t n = g_smoke ? 5000u : 200000u;
    SageWorldConfig cfg = sage_ecs_config_default();
    cfg.max_entities = n + 16;
    SageWorld* world = sage_ecs_world_create(&cfg);
    std::vector<SageEntity> ents(n);
    SageTransform t;
    sage_transform_identity(&t);
    for (uint32_t i = 0; i < n; ++i) {
        ents[i] = sage_ecs_entity_create(world);
        t.position_m[0] = float(i);
        sage_ecs_transform_set(world, ents[i], &t);
    }
    std::vector<SageEntity> shuffled = ents;
    uint32_t seed = 12345u;
    for (uint32_t i = n - 1; i > 0; --i) {
        seed = seed * 1664525u + 1013904223u;
        std::swap(shuffled[i], shuffled[seed % (i + 1)]);
    }
    double dense = median_ms(5, [&] {
        SageTransformView v;
        sage_ecs_transform_view(world, &v);
        float s = 0;
        for (uint32_t i = 0; i < v.count; ++i) s += v.components[i].position_m[0];
        g_sink.fetch_add(uint64_t(s));
    });
    double random = median_ms(5, [&] {
        float s = 0;
        for (uint32_t i = 0; i < n; ++i) s += sage_ecs_transform_get(world, shuffled[i])->position_m[0];
        g_sink.fetch_add(uint64_t(s));
    });
    std::printf("\n### ECS access locality (%u transforms)\n\n| Access | ns/entity |\n| --- | ---: |\n",
                n);
    std::printf("| Dense view | %.2f |\n| Random-order get | %.2f |\n", dense * 1e6 / n,
                random * 1e6 / n);
#if M32
    {
        SageEcsCommands* c = sage_ecs_commands_create(nullptr, 0);
        const uint32_t creates = g_smoke ? 1000u : 50000u;
        SageWorldConfig c2 = sage_ecs_config_default();
        c2.max_entities = creates + 16;
        SageWorld* w2 = sage_ecs_world_create(&c2);
        auto t0 = Clock::now();
        for (uint32_t i = 0; i < creates; ++i) {
            SageEntity e = sage_ecs_cmd_create(c);
            sage_ecs_cmd_set(c, e, SAGE_ECS_COMPONENT_TRANSFORM, &t, sizeof(t));
        }
        double record = ms_since(t0);
        t0 = Clock::now();
        sage_ecs_commands_apply(w2, c, nullptr);
        double apply = ms_since(t0);
        std::printf("| Command record (create + set) | %.1f |\n| Command apply (create + set) | %.1f |\n",
                    record * 1e6 / creates, apply * 1e6 / creates);
        sage_ecs_commands_destroy(c);
        sage_ecs_world_destroy(w2);
    }
#endif
    sage_ecs_world_destroy(world);
}

// ----------------------------------------------------------- streaming

static void bench_stream(uint32_t workers) {
    const int updates = g_smoke ? 30 : 600;
    std::printf("\n### Streaming main thread, %u workers, %d updates at 25 m/frame\n\n", workers,
                updates);
    std::printf("| Mode | Radius | Resident cap | mean ms | p99 ms | max ms | loads |\n");
    std::printf("| --- | ---: | ---: | ---: | ---: | ---: | ---: |\n");
    SageJobPoolConfig pc = {workers};
    SageJobPool* pool = sage_jobs_create(&pc);
    struct Mode {
        const char* name;
        int radius;
        uint32_t resident;
        bool async;
    };
    std::vector<Mode> modes = {{"sync", 2, 25, false}};
#if M32
    modes.push_back({"async", 2, 25, true});
    modes.push_back({"sync", 4, 81, false});
    modes.push_back({"async", 4, 81, true});
#endif
    for (const Mode& m : modes) {
        SageStreamConfig c = sage_stream_config_default();
        c.enable_physics_tiles = 0;
        c.enable_cell_sdf = 1;
        c.load_radius_cells = m.radius;
        c.max_resident_cells = m.resident;
        c.max_commits_per_frame = 2;
        c.ram_budget_bytes = 1ull << 30;
        c.vram_budget_bytes = 1ull << 30;
        c.job_pool = pool;
        SageStreamWorld* sw = sage_stream_create(&c, nullptr);
#if M32
        if (m.async) sage_stream_enable_async(sw, nullptr);
#endif
        std::vector<double> t;
        for (int i = 0; i < updates; ++i) {
            float pos[3] = {float(i) * 25.0f, 0, 50.0f};
            auto t0 = Clock::now();
            sage_stream_update(sw, pos, nullptr, 1.0f / 60.0f);
            t.push_back(ms_since(t0));
            std::this_thread::sleep_for(std::chrono::microseconds(500)); // rest of the frame
        }
        std::sort(t.begin(), t.end());
        double mean = 0;
        for (double x : t) mean += x;
        mean /= double(t.size());
        SageStreamStats st;
        sage_stream_get_stats(sw, &st);
        std::printf("| %s | %d | %u | %.3f | %.3f | %.3f | %u |\n", m.name, m.radius, m.resident, mean,
                    t[size_t(double(t.size() - 1) * 0.99)], t.back(), st.total_loads_completed);
        sage_stream_destroy(sw);
    }
    sage_jobs_destroy(pool);
}

int main(int argc, char** argv) {
    std::vector<uint32_t> workers = {0, 1, 3, 7, 13};
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--smoke") == 0) g_smoke = true;
        else if (std::strncmp(argv[i], "--workers=", 10) == 0) {
            workers.clear();
            for (const char* p = argv[i] + 10; *p;) {
                workers.push_back(uint32_t(std::strtoul(p, const_cast<char**>(&p), 10)));
                if (*p == ',') ++p;
            }
        }
    }
    if (g_smoke) workers = {0, 2};
    std::printf("## sage_m32_bench (%s API, %u hardware threads)\n", M32 ? "M32" : "pre-M32",
                std::thread::hardware_concurrency());
    bench_jobs(workers);
    bench_ecs(workers);
    bench_locality();
    bench_stream(g_smoke ? 2 : 7);
    return 0;
}
