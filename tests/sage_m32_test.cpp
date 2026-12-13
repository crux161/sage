// SPDX-License-Identifier: Apache-2.0
// M32: task scheduling, ECS scale and resource lifetimes.
//
// Scheduler: dependencies, FIFO within priority, priority order, cooperative
// and queued cancellation with propagation, held tasks, bounded task and
// dependency tables (backpressure), main-thread pumping with a time budget,
// helping waits (more waiters than workers), concurrent submitters and
// concurrent parallel_for batches, legacy dispatch without single-batch
// ownership, zero-worker determinism, and shutdown with outstanding work.
//
// ECS: extension components and structural versions, deferred command buffers
// (preflight, stale skips, pending entities, buffer limits), per-system
// command buffers during advance, declared access enforcement, parallel phases
// that match serial snapshots bit for bit, serial fallback on a full
// scheduler, and the generation wrap/retire policies.
//
// Streaming: dynamic resident cells beyond the old 49-cell ceiling, async
// preparation with commit budgets and cancellation, prop overflow, and a
// combined animation/physics/streaming/volume workload under the scheduler.
#include "sage/sage_anim.h"
#include "sage/sage_ecs.h"
#include "sage/sage_jobs.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_stream.h"
#include "sage/sage_volume.h"
#if defined(SAGE_M32_WITH_VOLUME_PACK)
#include "sage/sage_volume_pack.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

static int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

static SageJobPool* make_pool(uint32_t workers, uint32_t max_tasks = 0, uint32_t max_deps = 0) {
    SageJobPoolConfigEx c = sage_jobs_config_default();
    c.worker_count = workers;
    c.max_tasks = max_tasks;
    c.max_dependencies = max_deps;
    return sage_jobs_create_ex(&c);
}

static SageTaskDesc desc(SageTaskFn fn, void* user, uint32_t priority = SAGE_TASK_PRIORITY_NORMAL,
                         const SageTaskHandle* deps = nullptr, uint32_t dep_count = 0,
                         uint32_t flags = 0) {
    SageTaskDesc d;
    std::memset(&d, 0, sizeof(d));
    d.struct_size = sizeof(d);
    d.priority = priority;
    d.flags = flags;
    d.dependency_count = dep_count;
    d.dependencies = deps;
    d.function = fn;
    d.user_data = user;
    return d;
}

// ---------------------------------------------------------------- scheduler

struct Recorder {
    std::mutex mutex;
    std::vector<int> order;
    void push(int v) {
        std::lock_guard<std::mutex> lock(mutex);
        order.push_back(v);
    }
};

struct RecordArg {
    Recorder* rec;
    int value;
    SageResult result;
};

static SageResult record_task(const SageTaskContext*, void* user) {
    RecordArg* a = static_cast<RecordArg*>(user);
    a->rec->push(a->value);
    return a->result;
}

static void test_dependencies(uint32_t workers) {
    SageJobPool* pool = make_pool(workers);
    CHECK(pool);
    Recorder rec;
    // Diamond A -> {B, C} -> D, repeated to shake out interleavings.
    for (int round = 0; round < 200; ++round) {
        rec.order.clear();
        RecordArg a{&rec, 0, SAGE_OK}, b{&rec, 1, SAGE_OK}, c{&rec, 2, SAGE_OK}, d{&rec, 3, SAGE_OK};
        SageTaskHandle ha, hb, hc, hd;
        SageTaskDesc da = desc(record_task, &a);
        CHECK(sage_jobs_submit(pool, &da, &ha) == SAGE_OK);
        SageTaskDesc db = desc(record_task, &b, SAGE_TASK_PRIORITY_NORMAL, &ha, 1);
        SageTaskDesc dc = desc(record_task, &c, SAGE_TASK_PRIORITY_HIGH, &ha, 1);
        CHECK(sage_jobs_submit(pool, &db, &hb) == SAGE_OK);
        CHECK(sage_jobs_submit(pool, &dc, &hc) == SAGE_OK);
        SageTaskHandle bc[2] = {hb, hc};
        SageTaskDesc dd = desc(record_task, &d, SAGE_TASK_PRIORITY_LOW, bc, 2);
        CHECK(sage_jobs_submit(pool, &dd, &hd) == SAGE_OK);
        SageResult r = SAGE_ERR_ARGUMENT;
        CHECK(sage_jobs_task_wait(pool, hd, &r) == SAGE_OK && r == SAGE_OK);
        CHECK(sage_jobs_task_wait(pool, ha, nullptr) == SAGE_OK);
        CHECK(sage_jobs_task_wait(pool, hb, nullptr) == SAGE_OK);
        CHECK(sage_jobs_task_wait(pool, hc, nullptr) == SAGE_OK);
        CHECK(rec.order.size() == 4 && rec.order.front() == 0 && rec.order.back() == 3);
        // A released handle is gone.
        CHECK(sage_jobs_task_poll(pool, hd, nullptr) == SAGE_ERR_NOT_FOUND);
    }
    // A chain longer than the task table: each link is waited and released.
    {
        rec.order.clear();
        std::vector<RecordArg> args(3000);
        SageTaskHandle prev = SAGE_TASK_NULL;
        for (int i = 0; i < 3000; ++i) {
            args[i] = RecordArg{&rec, i, SAGE_OK};
            SageTaskDesc d = desc(record_task, &args[i], SAGE_TASK_PRIORITY_NORMAL,
                                  prev ? &prev : nullptr, prev ? 1u : 0u);
            SageTaskHandle h;
            CHECK(sage_jobs_submit(pool, &d, &h) == SAGE_OK);
            if (prev) CHECK(sage_jobs_task_wait(pool, prev, nullptr) == SAGE_OK);
            prev = h;
        }
        CHECK(sage_jobs_task_wait(pool, prev, nullptr) == SAGE_OK);
        bool ordered = rec.order.size() == 3000;
        for (int i = 0; ordered && i < 3000; ++i) ordered = rec.order[i] == i;
        CHECK(ordered);
    }
    // A failed dependency cancels dependents unless ALWAYS_RUN.
    {
        rec.order.clear();
        RecordArg f{&rec, 10, SAGE_ERR_PHYSICS}, x{&rec, 11, SAGE_OK}, y{&rec, 12, SAGE_OK},
            z{&rec, 13, SAGE_OK};
        SageTaskHandle hf, hx, hy, hz;
        SageTaskDesc df = desc(record_task, &f);
        CHECK(sage_jobs_submit(pool, &df, &hf) == SAGE_OK);
        SageTaskDesc dx = desc(record_task, &x, SAGE_TASK_PRIORITY_NORMAL, &hf, 1);
        CHECK(sage_jobs_submit(pool, &dx, &hx) == SAGE_OK);
        SageTaskDesc dy = desc(record_task, &y, SAGE_TASK_PRIORITY_NORMAL, &hx, 1);
        CHECK(sage_jobs_submit(pool, &dy, &hy) == SAGE_OK);
        SageTaskDesc dz = desc(record_task, &z, SAGE_TASK_PRIORITY_NORMAL, &hx, 1,
                               SAGE_TASK_ALWAYS_RUN);
        CHECK(sage_jobs_submit(pool, &dz, &hz) == SAGE_OK);
        SageResult rf, rx, ry, rz;
        CHECK(sage_jobs_task_wait(pool, hf, &rf) == SAGE_OK && rf == SAGE_ERR_PHYSICS);
        CHECK(sage_jobs_task_wait(pool, hx, &rx) == SAGE_OK && rx == SAGE_ERR_CANCELLED);
        CHECK(sage_jobs_task_wait(pool, hy, &ry) == SAGE_OK && ry == SAGE_ERR_CANCELLED);
        CHECK(sage_jobs_task_wait(pool, hz, &rz) == SAGE_OK && rz == SAGE_OK);
        CHECK(rec.order.size() == 2);
    }
    SageJobStats st;
    st.struct_size = sizeof(st);
    CHECK(sage_jobs_get_stats(pool, &st) == SAGE_OK);
    CHECK(st.live_tasks == 0 && st.running_tasks == 0 && st.failed == 1 && st.cancelled == 2);
    sage_jobs_destroy(pool);
}

struct Gate {
    std::atomic<int> started{0};
    std::atomic<int> open{0};
};

static SageResult gate_task(const SageTaskContext*, void* user) {
    Gate* g = static_cast<Gate*>(user);
    g->started.store(1);
    while (!g->open.load()) std::this_thread::yield();
    return SAGE_OK;
}

static void test_priorities(void) {
    // One worker blocked by a gate; queued work then runs strictly by
    // priority, FIFO within a priority. Only poll (never wait) so the main
    // thread does not help.
    SageJobPool* pool = make_pool(1);
    Gate gate;
    SageTaskHandle hg;
    SageTaskDesc dg = desc(gate_task, &gate, SAGE_TASK_PRIORITY_HIGH);
    CHECK(sage_jobs_submit(pool, &dg, &hg) == SAGE_OK);
    while (!gate.started.load()) std::this_thread::yield();
    Recorder rec;
    const uint32_t pri[8] = {SAGE_TASK_PRIORITY_LOW, SAGE_TASK_PRIORITY_BACKGROUND,
                             SAGE_TASK_PRIORITY_HIGH, SAGE_TASK_PRIORITY_NORMAL,
                             SAGE_TASK_PRIORITY_LOW, SAGE_TASK_PRIORITY_HIGH,
                             SAGE_TASK_PRIORITY_BACKGROUND, SAGE_TASK_PRIORITY_NORMAL};
    RecordArg args[8];
    SageTaskHandle h[8];
    for (int i = 0; i < 8; ++i) {
        args[i] = RecordArg{&rec, i, SAGE_OK};
        SageTaskDesc d = desc(record_task, &args[i], pri[i]);
        CHECK(sage_jobs_submit(pool, &d, &h[i]) == SAGE_OK);
    }
    gate.open.store(1);
    for (int i = 0; i < 8; ++i) {
        while (sage_jobs_task_poll(pool, h[i], nullptr) == SAGE_ERR_BUSY) std::this_thread::yield();
    }
    CHECK(sage_jobs_task_wait(pool, hg, nullptr) == SAGE_OK);
    const int expect[8] = {2, 5, 3, 7, 0, 4, 1, 6};
    CHECK(rec.order.size() == 8 && std::memcmp(rec.order.data(), expect, sizeof(expect)) == 0);
    sage_jobs_destroy(pool);
}

static SageResult cooperative_task(const SageTaskContext* ctx, void* user) {
    std::atomic<int>* started = static_cast<std::atomic<int>*>(user);
    started->store(1);
    while (!sage_jobs_task_cancelled(ctx)) std::this_thread::yield();
    return SAGE_ERR_CANCELLED;
}

static SageResult count_task(const SageTaskContext*, void* user) {
    static_cast<std::atomic<int>*>(user)->fetch_add(1);
    return SAGE_OK;
}

static void test_cancellation_and_limits(void) {
    for (uint32_t workers : {0u, 2u}) {
        SageJobPool* pool = make_pool(workers, 8, 4);
        std::atomic<int> ran{0};
        // Held tasks fill the table; the ninth submission is refused.
        SageTaskHandle held[8];
        for (int i = 0; i < 8; ++i) {
            SageTaskDesc d = desc(count_task, &ran, SAGE_TASK_PRIORITY_NORMAL, nullptr, 0,
                                  SAGE_TASK_HELD);
            CHECK(sage_jobs_submit(pool, &d, &held[i]) == SAGE_OK);
        }
        SageTaskHandle extra = 77;
        SageTaskDesc dx = desc(count_task, &ran);
        CHECK(sage_jobs_submit(pool, &dx, &extra) == SAGE_ERR_LIMIT && extra == 77);
        uint64_t token = 99;
        CHECK(sage_jobs_dispatch(pool, [](uint32_t, uint32_t, uint32_t, void*) {}, nullptr,
                                 &token) == SAGE_ERR_BUSY && token == 99);
        // Cancel a held task: it finishes without running.
        CHECK(sage_jobs_task_cancel(pool, held[0]) == SAGE_OK);
        SageResult r;
        CHECK(sage_jobs_task_wait(pool, held[0], &r) == SAGE_OK && r == SAGE_ERR_CANCELLED);
        // Releasing a hold runs the task.
        CHECK(sage_jobs_task_release_hold(pool, held[1]) == SAGE_OK);
        CHECK(sage_jobs_task_wait(pool, held[1], &r) == SAGE_OK && r == SAGE_OK && ran == 1);
        // Waiting on a held task in a zero-worker pool cannot block.
        if (!workers) CHECK(sage_jobs_task_wait(pool, held[2], nullptr) == SAGE_ERR_BUSY);
        // Dependency edges are bounded too: 4 edges are free.
        SageTaskHandle five[5] = {held[2], held[3], held[4], held[5], held[6]};
        SageTaskDesc dd = desc(count_task, &ran, SAGE_TASK_PRIORITY_NORMAL, five, 5);
        SageTaskHandle hdep;
        CHECK(sage_jobs_submit(pool, &dd, &hdep) == SAGE_ERR_LIMIT);
        dd.dependency_count = 4;
        CHECK(sage_jobs_submit(pool, &dd, &hdep) == SAGE_OK);
        // Quiesce with cancel releases everything, including the dependent.
        CHECK(sage_jobs_quiesce(pool, SAGE_JOBS_QUIESCE_CANCEL) == SAGE_OK);
        CHECK(sage_jobs_task_wait(pool, hdep, &r) == SAGE_OK && r == SAGE_ERR_CANCELLED);
        CHECK(ran == 1);
        for (int i = 2; i < 8; ++i) CHECK(sage_jobs_task_release(pool, held[i]) == SAGE_OK);
        SageJobStats st;
        st.struct_size = sizeof(st);
        CHECK(sage_jobs_get_stats(pool, &st) == SAGE_OK);
        CHECK(st.live_tasks == 0 && st.rejected == 3 && st.peak_live_tasks == 8);

        if (workers) {
            // Cooperative cancellation of a running task.
            std::atomic<int> started{0};
            SageTaskHandle hc;
            SageTaskDesc dc = desc(cooperative_task, &started);
            CHECK(sage_jobs_submit(pool, &dc, &hc) == SAGE_OK);
            while (!started.load()) std::this_thread::yield();
            CHECK(sage_jobs_task_poll(pool, hc, nullptr) == SAGE_ERR_BUSY);
            CHECK(sage_jobs_task_cancel(pool, hc) == SAGE_OK);
            CHECK(sage_jobs_task_wait(pool, hc, &r) == SAGE_OK && r == SAGE_ERR_CANCELLED);
        }
        sage_jobs_destroy(pool);
    }
}

struct MainArg {
    std::thread::id main;
    std::atomic<int> wrong{0};
    std::atomic<int> ran{0};
};

static SageResult main_task(const SageTaskContext* ctx, void* user) {
    MainArg* a = static_cast<MainArg*>(user);
    if (std::this_thread::get_id() != a->main || ctx->thread_index != 0) a->wrong++;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    a->ran++;
    return SAGE_OK;
}

static void test_main_thread_budget(void) {
    SageJobPool* pool = make_pool(2);
    MainArg arg;
    arg.main = std::this_thread::get_id();
    // A background preparation step feeding a main-thread "upload" each.
    std::atomic<int> prepared{0};
    SageTaskHandle prep[6], upload[6];
    for (int i = 0; i < 6; ++i) {
        SageTaskDesc dp = desc(count_task, &prepared, SAGE_TASK_PRIORITY_BACKGROUND);
        CHECK(sage_jobs_submit(pool, &dp, &prep[i]) == SAGE_OK);
        SageTaskDesc du = desc(main_task, &arg, SAGE_TASK_PRIORITY_NORMAL, &prep[i], 1,
                               SAGE_TASK_MAIN_THREAD);
        CHECK(sage_jobs_submit(pool, &du, &upload[i]) == SAGE_OK);
    }
    while (prepared.load() < 6) std::this_thread::yield();
    // Waiting never runs main-thread work.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(arg.ran == 0);
    uint32_t ran = 0, total = 0, pumps = 0;
    while (total < 6) {
        CHECK(sage_jobs_pump_main(pool, 3000000ull, 0, &ran) == SAGE_OK);
        CHECK(ran >= 1 && ran <= 2); // 3 ms budget, 2 ms tasks
        total += ran;
        pumps++;
    }
    CHECK(pumps >= 3 && arg.ran == 6 && arg.wrong == 0);
    CHECK(sage_jobs_pump_main(pool, 0, 1, &ran) == SAGE_OK && ran == 0);
    for (int i = 0; i < 6; ++i) {
        CHECK(sage_jobs_task_wait(pool, prep[i], nullptr) == SAGE_OK);
        CHECK(sage_jobs_task_wait(pool, upload[i], nullptr) == SAGE_OK);
    }
    sage_jobs_destroy(pool);
}

struct NestArg {
    SageJobPool* pool;
    std::atomic<int>* leaves;
    std::atomic<uint64_t>* sum;
};

static void sum_range(uint32_t b, uint32_t e, uint32_t, void* user) {
    uint64_t s = 0;
    for (uint32_t i = b; i < e; ++i) s += i;
    static_cast<std::atomic<uint64_t>*>(user)->fetch_add(s);
}

static SageResult nest_task(const SageTaskContext*, void* user) {
    NestArg* a = static_cast<NestArg*>(user);
    // Submit a child and wait for it from inside a task: with more such
    // tasks than workers this only completes because waits help.
    SageTaskHandle child;
    SageTaskDesc d = desc(count_task, a->leaves, SAGE_TASK_PRIORITY_LOW);
    if (sage_jobs_submit(a->pool, &d, &child) != SAGE_OK) return SAGE_ERR_LIMIT;
    sage_jobs_parallel_for(a->pool, 10000, 97, sum_range, a->sum);
    return sage_jobs_task_wait(a->pool, child, nullptr);
}

static void test_concurrency(uint32_t workers) {
    SageJobPool* pool = make_pool(workers, 4096);
    std::atomic<int> leaves{0};
    std::atomic<uint64_t> sum{0};
    NestArg arg{pool, &leaves, &sum};
    // Four host threads submit nested tasks and run their own batches at once.
    std::vector<std::thread> threads;
    std::atomic<int> errors{0};
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            std::vector<SageTaskHandle> hs;
            for (int i = 0; i < 64; ++i) {
                SageTaskDesc d = desc(nest_task, &arg);
                SageTaskHandle h;
                if (sage_jobs_submit(pool, &d, &h) != SAGE_OK) errors++;
                else hs.push_back(h);
            }
            std::atomic<uint64_t> local{0};
            for (int k = 0; k < 20; ++k) sage_jobs_parallel_for(pool, 50000, 512, sum_range, &local);
            if (local.load() != 20ull * (50000ull * 49999ull / 2ull)) errors++;
            for (SageTaskHandle h : hs) {
                SageResult r;
                if (sage_jobs_task_wait(pool, h, &r) != SAGE_OK || r != SAGE_OK) errors++;
            }
        });
    }
    for (auto& t : threads) t.join();
    CHECK(errors == 0);
    CHECK(leaves == 256);
    CHECK(sum == 256ull * (10000ull * 9999ull / 2ull));
    // Legacy dispatch: several outstanding at once (no single-batch owner).
    std::atomic<int> legacy{0};
    uint64_t tokens[8];
    for (int i = 0; i < 8; ++i) {
        CHECK(sage_jobs_dispatch(
                  pool, [](uint32_t, uint32_t, uint32_t, void* u) {
                      static_cast<std::atomic<int>*>(u)->fetch_add(1);
                  },
                  &legacy, &tokens[i]) == SAGE_OK);
    }
    for (int i = 0; i < 8; ++i) CHECK(sage_jobs_wait(pool, tokens[i]) == SAGE_OK);
    CHECK(legacy == 8);
    CHECK(sage_jobs_poll(pool, tokens[0]) == SAGE_ERR_NOT_FOUND);
    sage_jobs_destroy(pool);
}

static void test_inline_determinism(void) {
    // Zero workers: ready tasks run at submission, dependents as soon as their
    // last dependency completes, in submission order.
    SageJobPool* pool = make_pool(0);
    Recorder rec;
    RecordArg a[6];
    for (int i = 0; i < 6; ++i) a[i] = RecordArg{&rec, i, SAGE_OK};
    SageTaskHandle gate, h[5];
    SageTaskDesc dg = desc(record_task, &a[0], SAGE_TASK_PRIORITY_NORMAL, nullptr, 0,
                           SAGE_TASK_HELD);
    CHECK(sage_jobs_submit(pool, &dg, &gate) == SAGE_OK);
    for (int i = 1; i <= 4; ++i) {
        SageTaskDesc d = desc(record_task, &a[i], SAGE_TASK_PRIORITY_NORMAL, &gate, 1);
        CHECK(sage_jobs_submit(pool, &d, &h[i]) == SAGE_OK);
    }
    CHECK(rec.order.empty());
    SageTaskDesc d5 = desc(record_task, &a[5]);
    CHECK(sage_jobs_submit(pool, &d5, &h[0]) == SAGE_OK);
    CHECK(rec.order.size() == 1 && rec.order[0] == 5);
    CHECK(sage_jobs_task_release_hold(pool, gate) == SAGE_OK);
    const int expect[6] = {5, 0, 1, 2, 3, 4};
    CHECK(rec.order.size() == 6 && std::memcmp(rec.order.data(), expect, sizeof(expect)) == 0);
    CHECK(sage_jobs_quiesce(pool, 0) == SAGE_OK);
    sage_jobs_destroy(pool);
}

static void test_shutdown_outstanding(void) {
    // Destroying a pool with queued, held, dependent and running work returns
    // promptly: queued work is cancelled, running work finishes.
    SageJobPool* pool = make_pool(2, 256);
    std::atomic<int> started{0}, ran{0};
    SageTaskHandle hc, held, dep;
    SageTaskDesc dc = desc(cooperative_task, &started);
    CHECK(sage_jobs_submit(pool, &dc, &hc) == SAGE_OK);
    SageTaskDesc dh = desc(count_task, &ran, SAGE_TASK_PRIORITY_NORMAL, nullptr, 0, SAGE_TASK_HELD);
    CHECK(sage_jobs_submit(pool, &dh, &held) == SAGE_OK);
    SageTaskDesc dd = desc(count_task, &ran, SAGE_TASK_PRIORITY_NORMAL, &held, 1);
    CHECK(sage_jobs_submit(pool, &dd, &dep) == SAGE_OK);
    for (int i = 0; i < 100; ++i) {
        SageTaskDesc db = desc(count_task, &ran, SAGE_TASK_PRIORITY_BACKGROUND, nullptr, 0,
                               SAGE_TASK_DETACHED);
        CHECK(sage_jobs_submit(pool, &db, nullptr) == SAGE_OK);
    }
    while (!started.load()) std::this_thread::yield();
    auto t0 = std::chrono::steady_clock::now();
    sage_jobs_destroy(pool);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 1000.0);
    CHECK(ran <= 100); // the held task and its dependent never ran
}

// --------------------------------------------------------------------- ECS

struct Vel {
    float v[3];
    float pad;
};
struct Health {
    float hp;
    uint32_t hits;
};

static void test_extension_components(void) {
    SageWorld* w = sage_ecs_world_create(nullptr);
    SageComponentDesc cd;
    std::memset(&cd, 0, sizeof(cd));
    cd.struct_size = sizeof(cd);
    cd.size = sizeof(Vel);
    cd.alignment = 4;
    cd.name = "vel";
    uint32_t vel = 0, health = 0;
    CHECK(sage_ecs_component_register(w, &cd, &vel) == SAGE_OK);
    CHECK(vel == SAGE_ECS_COMPONENT_FIRST_EXTENSION);
    CHECK(sage_ecs_component_register(w, &cd, &health) == SAGE_ERR_ARGUMENT); // duplicate name
    cd.name = "health";
    cd.size = sizeof(Health);
    CHECK(sage_ecs_component_register(w, &cd, &health) == SAGE_OK);
    cd.name = "odd";
    cd.size = 6;
    cd.alignment = 4;
    uint32_t odd;
    CHECK(sage_ecs_component_register(w, &cd, &odd) == SAGE_ERR_ARGUMENT); // size % alignment
    CHECK(sage_ecs_component_find(w, "health") == health);
    CHECK(sage_ecs_component_find(w, "transform") == SAGE_ECS_COMPONENT_TRANSFORM);
    CHECK(sage_ecs_component_size(w, vel) == sizeof(Vel));

    SageEntity e[4];
    for (int i = 0; i < 4; ++i) e[i] = sage_ecs_entity_create(w);
    uint64_t v0 = sage_ecs_component_version(w, vel);
    for (int i = 0; i < 4; ++i) {
        Vel v = {{float(i), 0, 0}, 0};
        CHECK(sage_ecs_component_set(w, e[i], vel, &v) == SAGE_OK);
    }
    uint64_t v1 = sage_ecs_component_version(w, vel);
    CHECK(v1 == v0 + 4);
    Vel nv = {{9, 9, 9}, 0};
    CHECK(sage_ecs_component_set(w, e[2], vel, &nv) == SAGE_OK);
    CHECK(sage_ecs_component_version(w, vel) == v1); // value update is not structural
    SageComponentView view;
    CHECK(sage_ecs_component_view(w, vel, &view) == SAGE_OK);
    CHECK(view.count == 4 && view.stride == sizeof(Vel) && view.version == v1);
    CHECK(static_cast<const Vel*>(sage_ecs_component_get(w, e[2], vel))->v[0] == 9.0f);
    // Snapshot iteration while removing.
    SageEntity snap[8];
    CHECK(sage_ecs_component_snapshot(w, vel, snap, 8) == 4);
    for (int i = 0; i < 4; ++i)
        if (i % 2 == 0) CHECK(sage_ecs_component_remove(w, snap[i], vel) == SAGE_OK);
    CHECK(sage_ecs_component_version(w, vel) != view.version); // view is now stale
    CHECK(sage_ecs_component_get(w, e[0], vel) == nullptr);
    // Destroy removes extension components.
    Health h = {100, 0};
    CHECK(sage_ecs_component_set(w, e[1], health, &h) == SAGE_OK);
    CHECK(sage_ecs_entity_destroy(w, e[1]) == SAGE_OK);
    CHECK(sage_ecs_component_view(w, health, &view) == SAGE_OK && view.count == 0);
    // Snapshot/restore round trip includes extension pools.
    CHECK(sage_ecs_component_set(w, e[3], health, &h) == SAGE_OK);
    uint8_t* bytes = nullptr;
    size_t size = 0;
    CHECK(sage_ecs_world_snapshot(w, nullptr, &bytes, &size) == SAGE_OK);
    SageWorld* w2 = sage_ecs_world_create(nullptr);
    CHECK(sage_ecs_world_restore(w2, bytes, size) == SAGE_ERR_ARGUMENT); // not registered
    sage_ecs_world_destroy(w2);
    w2 = sage_ecs_world_create(nullptr);
    uint32_t id;
    cd.alignment = 4;
    cd.name = "vel";
    cd.size = sizeof(Vel);
    CHECK(sage_ecs_component_register(w2, &cd, &id) == SAGE_OK);
    cd.name = "health";
    cd.size = sizeof(Health);
    CHECK(sage_ecs_component_register(w2, &cd, &id) == SAGE_OK);
    CHECK(sage_ecs_world_restore(w2, bytes, size) == SAGE_OK);
    CHECK(sage_ecs_component_get(w2, e[3], health) &&
          static_cast<const Health*>(sage_ecs_component_get(w2, e[3], health))->hp == 100.0f);
    CHECK(sage_ecs_component_get(w2, e[2], vel) == nullptr);
    CHECK(sage_ecs_component_get(w2, e[3], vel) &&
          static_cast<const Vel*>(sage_ecs_component_get(w2, e[3], vel))->v[0] == 3.0f);
    sage_free(nullptr, bytes);
    sage_ecs_world_destroy(w2);
    sage_ecs_world_destroy(w);
}

static void test_command_buffers(void) {
    SageWorldConfig cfg = sage_ecs_config_default();
    cfg.max_entities = 8;
    SageWorld* w = sage_ecs_world_create(&cfg);
    SageEntity existing = sage_ecs_entity_create(w);
    SageEntity doomed = sage_ecs_entity_create(w);
    SageEcsCommands* c = sage_ecs_commands_create(nullptr, 0);
    SageEntity a = sage_ecs_cmd_create(c);
    SageEntity b = sage_ecs_cmd_create(c);
    CHECK(SAGE_ECS_ENTITY_IS_PENDING(a) && SAGE_ECS_ENTITY_IS_PENDING(b) && a != b);
    CHECK(!SAGE_ECS_ENTITY_IS_PENDING(existing));
    SageTransform t;
    sage_transform_identity(&t);
    t.position_m[1] = 3.0f;
    CHECK(sage_ecs_cmd_set(c, a, SAGE_ECS_COMPONENT_TRANSFORM, &t, sizeof(t)) == SAGE_OK);
    CHECK(sage_ecs_cmd_set_parent(c, b, a) == SAGE_OK);
    CHECK(sage_ecs_cmd_destroy(c, doomed) == SAGE_OK);
    CHECK(sage_ecs_cmd_destroy(c, doomed) == SAGE_OK); // second one is stale
    CHECK(sage_ecs_cmd_remove(c, existing, SAGE_ECS_COMPONENT_TRANSFORM) == SAGE_OK); // absent
    CHECK(sage_ecs_cmd_set(c, (SageEntity)50, SAGE_ECS_COMPONENT_TRANSFORM, &t, sizeof(t)) ==
          SAGE_ERR_ARGUMENT); // unknown pending entity
    CHECK(sage_ecs_commands_count(c) == 7);
    SageEcsApplyReport rep;
    rep.struct_size = sizeof(rep);
    CHECK(sage_ecs_commands_apply(w, c, &rep) == SAGE_OK);
    CHECK(rep.created == 2 && rep.destroyed == 1 && rep.skipped_stale == 2 && rep.failed == 0);
    SageEntity ra = sage_ecs_commands_resolve(c, a), rb = sage_ecs_commands_resolve(c, b);
    CHECK(sage_ecs_entity_alive(w, ra) && sage_ecs_entity_alive(w, rb));
    CHECK(sage_ecs_transform_get(w, ra) && sage_ecs_transform_get(w, ra)->position_m[1] == 3.0f);
    CHECK(sage_ecs_hierarchy_get(w, rb) && sage_ecs_hierarchy_get(w, rb)->parent == ra);
    CHECK(!sage_ecs_entity_alive(w, doomed));
    CHECK(sage_ecs_commands_apply(w, c, nullptr) == SAGE_ERR_ARGUMENT); // applies once
    sage_ecs_commands_reset(c);

    // Preflight: too many creates or a size mismatch leave the world unchanged.
    uint32_t before = sage_ecs_entity_count(w);
    for (int i = 0; i < 6; ++i) CHECK(sage_ecs_cmd_create(c) != SAGE_NULL_ENTITY);
    CHECK(sage_ecs_cmd_destroy(c, existing) == SAGE_OK);
    CHECK(sage_ecs_commands_apply(w, c, nullptr) == SAGE_ERR_LIMIT);
    CHECK(sage_ecs_entity_count(w) == before && sage_ecs_entity_alive(w, existing));
    sage_ecs_commands_reset(c);
    CHECK(sage_ecs_cmd_set(c, existing, SAGE_ECS_COMPONENT_TRANSFORM, &t, 4) == SAGE_OK);
    CHECK(sage_ecs_cmd_destroy(c, existing) == SAGE_OK);
    CHECK(sage_ecs_commands_apply(w, c, nullptr) == SAGE_ERR_ARGUMENT);
    CHECK(sage_ecs_entity_alive(w, existing));
    sage_ecs_commands_destroy(c);

    // A bounded buffer refuses commands past its byte limit.
    SageEcsCommands* small = sage_ecs_commands_create(nullptr, 100);
    CHECK(sage_ecs_cmd_set(small, existing, SAGE_ECS_COMPONENT_TRANSFORM, &t, sizeof(t)) == SAGE_OK);
    CHECK(sage_ecs_cmd_set(small, existing, SAGE_ECS_COMPONENT_TRANSFORM, &t, sizeof(t)) ==
          SAGE_ERR_LIMIT);
    CHECK(sage_ecs_commands_count(small) == 1 && sage_ecs_commands_bytes(small) <= 100);
    sage_ecs_commands_destroy(small);
    sage_ecs_world_destroy(w);
}

// A small simulation: declared systems over extension components.
struct Sim {
    uint32_t vel, health, spawn_marker;
    std::atomic<int> violations_seen{0};
};

static void sys_steer(SageWorld* w, const SageSystemContext* ctx, void* user) {
    Sim* s = static_cast<Sim*>(user);
    SageComponentView v;
    if (sage_ecs_component_view(w, s->vel, &v) != SAGE_OK) return;
    for (uint32_t i = 0; i < v.count; ++i) {
        Vel* vel = static_cast<Vel*>(v.components) + i;
        float phase = float(ctx->simulation_tick % 97) * 0.07f + float(v.entities[i] & 0xff) * 0.01f;
        vel->v[0] = std::sin(phase);
        vel->v[2] = std::cos(phase * 1.3f);
        for (int k = 0; k < 200; ++k) vel->v[1] = std::sin(vel->v[1] + 0.01f * k); // work
    }
}

static void sys_integrate(SageWorld* w, const SageSystemContext* ctx, void* user) {
    Sim* s = static_cast<Sim*>(user);
    SageComponentView v;
    if (sage_ecs_component_view(w, s->vel, &v) != SAGE_OK) return;
    for (uint32_t i = 0; i < v.count; ++i) {
        SageEntity e = v.entities[i];
        const Vel* vel = static_cast<const Vel*>(v.components) + i;
        SageTransform* t = static_cast<SageTransform*>(
            sage_ecs_component_get_mut(w, e, SAGE_ECS_COMPONENT_TRANSFORM));
        if (!t) continue;
        for (int k = 0; k < 3; ++k) t->position_m[k] += vel->v[k] * ctx->delta_seconds;
    }
}

static void sys_damage(SageWorld* w, const SageSystemContext* ctx, void* user) {
    Sim* s = static_cast<Sim*>(user);
    SageComponentView v;
    if (sage_ecs_component_view(w, s->health, &v) != SAGE_OK) return;
    for (uint32_t i = 0; i < v.count; ++i) {
        Health* h = static_cast<Health*>(v.components) + i;
        float acc = 0;
        for (int k = 0; k < 150; ++k) acc += std::sqrt(float(k + 1) * h->hp + 1.0f);
        h->hp -= 0.25f + 1e-6f * acc;
        h->hits++;
        // Deferred structural change from inside a (possibly parallel) system.
        if (h->hp < 0.0f && ctx->commands) sage_ecs_cmd_destroy(ctx->commands, v.entities[i]);
    }
}

static void sys_spawner(SageWorld*, const SageSystemContext* ctx, void* user) {
    Sim* s = static_cast<Sim*>(user);
    if (ctx->simulation_tick % 10 != 0 || !ctx->commands) return;
    SageEntity e = sage_ecs_cmd_create(ctx->commands);
    SageTransform t;
    sage_transform_identity(&t);
    t.position_m[0] = float(ctx->simulation_tick);
    Health h = {40.0f, 0};
    Vel vel = {{0, 0, 0}, 0};
    sage_ecs_cmd_set(ctx->commands, e, SAGE_ECS_COMPONENT_TRANSFORM, &t, sizeof(t));
    sage_ecs_cmd_set(ctx->commands, e, s->health, &h, sizeof(h));
    sage_ecs_cmd_set(ctx->commands, e, s->vel, &vel, sizeof(vel));
}

static void sys_bad_reader(SageWorld* w, const SageSystemContext*, void* user) {
    Sim* s = static_cast<Sim*>(user);
    SageComponentView v;
    // Declared only health read: vel reads and health writes are refused.
    if (sage_ecs_component_view(w, s->vel, &v) == SAGE_ERR_BUSY) s->violations_seen++;
    SageComponentView hv;
    if (sage_ecs_component_view(w, s->health, &hv) == SAGE_OK && hv.count) {
        Health h = {1, 1};
        if (sage_ecs_component_set(w, hv.entities[0], s->health, &h) == SAGE_ERR_BUSY)
            s->violations_seen++;
        if (sage_ecs_component_get_mut(w, hv.entities[0], s->health) == nullptr)
            s->violations_seen++;
    }
    if (sage_ecs_transform_get(w, hv.count ? hv.entities[0] : 0) == nullptr) s->violations_seen++;
}

static SageWorld* build_sim(Sim* s, uint32_t count, bool declared, bool bad_reader) {
    SageWorldConfig cfg = sage_ecs_config_default();
    cfg.max_entities = count * 2 + 64;
    SageWorld* w = sage_ecs_world_create(&cfg);
    SageComponentDesc cd;
    std::memset(&cd, 0, sizeof(cd));
    cd.struct_size = sizeof(cd);
    cd.alignment = 4;
    cd.name = "vel";
    cd.size = sizeof(Vel);
    sage_ecs_component_register(w, &cd, &s->vel);
    cd.name = "health";
    cd.size = sizeof(Health);
    sage_ecs_component_register(w, &cd, &s->health);
    for (uint32_t i = 0; i < count; ++i) {
        SageEntity e = sage_ecs_entity_create(w);
        SageTransform t;
        sage_transform_identity(&t);
        t.position_m[0] = float(i);
        sage_ecs_transform_set(w, e, &t);
        Vel v = {{0, 0, 0}, 0};
        sage_ecs_component_set(w, e, s->vel, &v);
        Health h = {5.0f + float(i % 50), 0};
        sage_ecs_component_set(w, e, s->health, &h);
    }
    struct Sys {
        SageSystemFn fn;
        std::vector<uint32_t> reads, writes;
    };
    std::vector<Sys> systems = {
        {sys_steer, {}, {s->vel}},
        {sys_damage, {}, {s->health}},
        {sys_integrate, {s->vel}, {SAGE_ECS_COMPONENT_TRANSFORM}},
        {sys_spawner, {}, {}},
    };
    if (bad_reader) systems.push_back({sys_bad_reader, {s->health}, {}});
    for (auto& sys : systems) {
        if (declared) {
            SageSystemDesc d;
            std::memset(&d, 0, sizeof(d));
            d.struct_size = sizeof(d);
            d.phase = SAGE_PHASE_FIXED_UPDATE;
            d.function = sys.fn;
            d.user_data = s;
            d.reads = sys.reads.data();
            d.read_count = uint32_t(sys.reads.size());
            d.writes = sys.writes.data();
            d.write_count = uint32_t(sys.writes.size());
            CHECK(sage_ecs_system_register_ex(w, &d) == SAGE_OK);
        } else {
            CHECK(sage_ecs_system_register(w, SAGE_PHASE_FIXED_UPDATE, sys.fn, s) == SAGE_OK);
        }
    }
    return w;
}

// World state without persistent GUIDs (each world seeds its own GUID
// stream): live entity handles, clock and every component pool in dense order.
static std::vector<uint8_t> digest(SageWorld* w) {
    std::vector<uint8_t> out;
    auto put = [&](const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        out.insert(out.end(), b, b + n);
    };
    uint32_t n = sage_ecs_entity_count(w);
    std::vector<SageEntity> ents(n);
    sage_ecs_entity_snapshot(w, ents.data(), n);
    put(ents.data(), ents.size() * sizeof(SageEntity));
    uint64_t tick = sage_ecs_simulation_tick(w);
    put(&tick, sizeof(tick));
    for (uint32_t id = 0; id < SAGE_ECS_MAX_COMPONENT_TYPES; ++id) {
        SageComponentView v;
        if (!sage_ecs_component_size(w, id) || sage_ecs_component_view(w, id, &v) != SAGE_OK) continue;
        put(&v.count, sizeof(v.count));
        if (v.count) {
            put(v.entities, v.count * sizeof(SageEntity));
            put(v.components, size_t(v.count) * v.stride);
        }
    }
    return out;
}

static std::vector<uint8_t> run_sim(uint32_t workers, bool declared, uint32_t pool_tasks,
                                    SageWorldStats* out_stats, uint32_t frames = 60) {
    Sim s;
    SageWorld* w = build_sim(&s, 2000, declared, false);
    SageJobPool* pool = nullptr;
    if (workers || pool_tasks) {
        pool = make_pool(workers, pool_tasks);
        CHECK(sage_jobs_bind_world(pool, w) == SAGE_OK);
    }
    for (uint32_t f = 0; f < frames; ++f) CHECK(sage_ecs_advance(w, 1.0f / 60.0f) == SAGE_OK);
    std::vector<uint8_t> out = digest(w);
    if (out_stats) {
        out_stats->struct_size = sizeof(*out_stats);
        sage_ecs_world_get_stats(w, out_stats);
    }
    if (pool) {
        sage_jobs_bind_world(nullptr, w);
        sage_jobs_destroy(pool);
    }
    sage_ecs_world_destroy(w);
    return out;
}

static void test_parallel_phases(void) {
    SageWorldStats serial_stats, par_stats, small_stats;
    std::vector<uint8_t> legacy = run_sim(0, false, 0, nullptr);
    std::vector<uint8_t> serial = run_sim(0, true, 0, &serial_stats);
    std::vector<uint8_t> par = run_sim(7, true, 0, &par_stats);
    std::vector<uint8_t> par1 = run_sim(1, true, 0, nullptr);
    std::vector<uint8_t> small = run_sim(3, true, 2, &small_stats); // scheduler table of 2
    CHECK(serial == legacy);
    CHECK(par == serial);
    CHECK(par1 == serial);
    CHECK(small == serial);
    CHECK(serial_stats.parallel_phases == 0 && serial_stats.declared_systems == 4);
    CHECK(par_stats.parallel_phases > 0 && par_stats.concurrent_peak >= 2);
    CHECK(par_stats.serial_fallbacks == 0 && par_stats.access_violations == 0);
    CHECK(small_stats.serial_fallbacks > 0);
    CHECK(par_stats.commands_applied > 0); // spawns and deaths went through buffers
    CHECK(par_stats.live_entities == serial_stats.live_entities);

    // Access enforcement inside a declared system.
    Sim s;
    SageWorld* w = build_sim(&s, 16, true, true);
    CHECK(sage_ecs_advance(w, 1.0f / 60.0f) == SAGE_OK);
    SageWorldStats st;
    st.struct_size = sizeof(st);
    CHECK(sage_ecs_world_get_stats(w, &st) == SAGE_OK);
    CHECK(s.violations_seen == 4 && st.access_violations == 4);
    // Undeclared ids are rejected at registration.
    SageSystemDesc d;
    std::memset(&d, 0, sizeof(d));
    d.struct_size = sizeof(d);
    d.phase = SAGE_PHASE_FIXED_UPDATE;
    d.function = sys_steer;
    uint32_t bogus = 200;
    d.reads = &bogus;
    d.read_count = 1;
    CHECK(sage_ecs_system_register_ex(w, &d) == SAGE_ERR_ARGUMENT);
    sage_ecs_world_destroy(w);
}

static void test_generation_policy(void) {
    for (uint32_t policy : {uint32_t(SAGE_ECS_GENERATION_WRAP), uint32_t(SAGE_ECS_GENERATION_RETIRE)}) {
        SageWorldConfig cfg = sage_ecs_config_default();
        cfg.max_entities = 2;
        SageWorld* w = sage_ecs_world_create(&cfg);
        CHECK(sage_ecs_world_set_generation_policy(w, policy) == SAGE_OK);
        SageEntity first = sage_ecs_entity_create(w);
        CHECK(sage_ecs_entity_destroy(w, first) == SAGE_OK);
        SageEntity last = SAGE_NULL_ENTITY;
        uint32_t cycles = 0;
        // Reuse the same slot until its 12-bit generation is exhausted.
        for (;;) {
            SageEntity e = sage_ecs_entity_create(w);
            if (SAGE_ENTITY_INDEX(e) != SAGE_ENTITY_INDEX(first)) {
                if (e) sage_ecs_entity_destroy(w, e);
                break;
            }
            last = e;
            cycles++;
            if (policy == SAGE_ECS_GENERATION_WRAP && SAGE_ENTITY_GENERATION(e) == 1) break;
            sage_ecs_entity_destroy(w, e);
        }
        SageWorldStats st;
        st.struct_size = sizeof(st);
        sage_ecs_world_get_stats(w, &st);
        if (policy == SAGE_ECS_GENERATION_WRAP) {
            // The wrap returns generation 1: the very first handle aliases.
            CHECK(cycles == SAGE_ENTITY_GENERATION_MASK);
            CHECK(last == first && sage_ecs_entity_alive(w, first));
            CHECK(st.retired_slots == 0);
        } else {
            // Retired after its last generation: the stale handle never aliases.
            CHECK(cycles == SAGE_ENTITY_GENERATION_MASK - 1);
            CHECK(!sage_ecs_entity_alive(w, first) && st.retired_slots == 1);
            CHECK(st.free_slots == 1);
        }
        sage_ecs_world_destroy(w);
    }
}

// ---------------------------------------------------------------- streaming

static SageStreamConfig stream_cfg(SageJobPool* pool, int32_t radius, uint32_t resident) {
    SageStreamConfig c = sage_stream_config_default();
    c.enable_physics_tiles = 0;
    c.enable_cell_sdf = 1;
    c.load_radius_cells = radius;
    c.max_resident_cells = resident;
    c.max_commits_per_frame = 4;
    c.ram_budget_bytes = 1ull << 30;
    c.vram_budget_bytes = 1ull << 30;
    c.job_pool = pool;
    return c;
}

static void test_streaming(void) {
    SageJobPool* pool = make_pool(4);
    // 1. 81 resident cells (radius 4), beyond the old 49-cell ceiling.
    {
        SageStreamConfig c = stream_cfg(pool, 4, 100);
        SageStreamWorld* sw = sage_stream_create(&c, nullptr);
        CHECK(sw);
        float pos[3] = {64, 0, 64};
        for (int i = 0; i < 40; ++i) sage_stream_update(sw, pos, nullptr, 1.0f / 60.0f);
        SageStreamStats st;
        sage_stream_get_stats(sw, &st);
        CHECK(st.resident_cells == 81);
        sage_stream_destroy(sw);
    }
    // 2. Async preparation: same cells as the synchronous path, at most
    //    max_commits_per_frame commits per update, cancellation on teleport.
    {
        SageStreamConfig c = stream_cfg(pool, 2, 25);
        SageStreamWorld* sync = sage_stream_create(&c, nullptr);
        SageStreamWorld* as = sage_stream_create(&c, nullptr);
        SageStreamAsyncConfig ac;
        std::memset(&ac, 0, sizeof(ac));
        ac.struct_size = sizeof(ac);
        ac.max_in_flight = 12;
        ac.near_radius_cells = 1;
        ac.near_priority = SAGE_TASK_PRIORITY_NORMAL;
        ac.far_priority = SAGE_TASK_PRIORITY_BACKGROUND;
        CHECK(sage_stream_enable_async(as, &ac) == SAGE_OK);
        CHECK(sage_stream_enable_async(as, &ac) == SAGE_ERR_BUSY);
        float pos[3] = {10, 0, 10};
        uint32_t prev_loads = 0, max_delta = 0;
        for (int i = 0; i < 400; ++i) {
            sage_stream_update(sync, pos, nullptr, 1.0f / 60.0f);
            sage_stream_update(as, pos, nullptr, 1.0f / 60.0f);
            SageStreamStats st;
            sage_stream_get_stats(as, &st);
            max_delta = std::max(max_delta, st.total_loads_completed - prev_loads);
            prev_loads = st.total_loads_completed;
            if (st.resident_cells == 25) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        SageStreamStats st;
        sage_stream_get_stats(as, &st);
        CHECK(st.resident_cells == 25 && max_delta <= c.max_commits_per_frame);
        bool same = true;
        for (int dz = -2; dz <= 2; ++dz)
            for (int dx = -2; dx <= 2; ++dx) {
                const SageWorldCell* a = sage_stream_find_cell(sync, dx, dz);
                const SageWorldCell* b = sage_stream_find_cell(as, dx, dz);
                same = same && a && b && a->prop_count == b->prop_count &&
                       std::memcmp(a->props, b->props, sizeof(SageCellProp) * a->prop_count) == 0 &&
                       std::memcmp(a->terrain.heights, b->terrain.heights,
                                   sizeof(a->terrain.heights)) == 0 &&
                       a->has_sdf == b->has_sdf;
            }
        CHECK(same);
        // Teleport twice quickly: in-flight preparation for the first target
        // is cancelled or discarded, and the second target fills in.
        float far1[3] = {5000, 0, 5000}, far2[3] = {-9000, 0, 3000};
        sage_stream_update(as, far1, nullptr, 1.0f / 60.0f);
        sage_stream_update(as, far2, nullptr, 1.0f / 60.0f);
        for (int i = 0; i < 400; ++i) {
            sage_stream_update(as, far2, nullptr, 1.0f / 60.0f);
            sage_stream_get_stats(as, &st);
            if (st.resident_cells == 25 && st.loading_cells == 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        SageStreamAsyncStats as_st;
        as_st.struct_size = sizeof(as_st);
        CHECK(sage_stream_get_async_stats(as, &as_st) == SAGE_OK);
        CHECK(st.resident_cells == 25 && st.focus_cell_x == int32_t(std::floor(-9000.0 / 128.0)));
        CHECK(as_st.cancel_requests + as_st.discarded > 0);
        CHECK(as_st.submitted == as_st.committed + as_st.cancelled + as_st.discarded +
                                     as_st.in_flight + as_st.ready);
        // Destroy with preparation in flight.
        sage_stream_update(as, far1, nullptr, 1.0f / 60.0f);
        sage_stream_destroy(as);
        sage_stream_destroy(sync);
    }
    sage_jobs_destroy(pool);
}

static int32_t many_props_provider(SageStreamWorld* sw, SageWorldCell* cell, void*) {
    cell->prop_count = 0;
    for (int i = 0; i < 40; ++i) {
        SageCellProp p;
        std::memset(&p, 0, sizeof(p));
        p.pos[0] = cell->cell_x * 128.0f + float(i);
        p.scale[0] = p.scale[1] = p.scale[2] = 1.0f;
        p.bounding_radius_m = 1.0f;
        if (sage_stream_cell_append_prop(sw, cell, &p) != SAGE_OK) return 0;
    }
    return 1;
}

static void test_prop_overflow(void) {
    SageStreamConfig c = stream_cfg(nullptr, 0, 4);
    c.enable_cell_sdf = 0;
    SageStreamWorld* sw = sage_stream_create(&c, nullptr);
    sage_stream_set_cell_provider(sw, many_props_provider, nullptr);
    float pos[3] = {1, 0, 1};
    sage_stream_update(sw, pos, nullptr, 0.016f);
    const SageWorldCell* cell = sage_stream_find_cell(sw, 0, 0);
    CHECK(cell);
    uint32_t n = 0;
    const SageCellProp* props = sage_stream_cell_props(sw, cell, &n);
    CHECK(props && n == 40 && cell->prop_count == SAGE_STREAM_MAX_CELL_PROPS);
    bool ok = props != nullptr;
    for (uint32_t i = 0; ok && i < n; ++i) ok = props[i].pos[0] == float(i);
    CHECK(ok);
    sage_stream_destroy(sw);
}

// ------------------------------------------------------- combined workload

#if defined(SAGE_M32_WITH_VOLUME_PACK)
struct VolSource {
    uint8_t* bytes;
    size_t size;
};

static SageResult vol_read(void* raw, uint64_t offset, void* dst, size_t n) {
    VolSource* s = static_cast<VolSource*>(raw);
    if (offset > s->size || n > s->size - offset) return SAGE_ERR_ARGUMENT;
    std::memcpy(dst, s->bytes + offset, n);
    return SAGE_OK;
}

static SageResult vol_frames(void*, uint32_t f, SageVolumeSample* p, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        p[i].density = 1.0f + float(f) + float(i % 13);
        p[i].temperature_k = 900.0f + 5.0f * float(f);
    }
    return SAGE_OK;
}

#endif

struct AnimWorld {
    SageSkeleton skeleton;
    SageAnimClip clip;
    uint32_t pose_id;
    SageJobPool* pool;
    SageWorld* world;
};

struct AnimPose {
    float time;
    float pad;
    SagePose pose;
};

static void anim_chunk(uint32_t b, uint32_t e, uint32_t, void* user) {
    AnimWorld* a = static_cast<AnimWorld*>(user);
    SageComponentView v;
    // The view was validated by the owning system on this frame.
    if (sage_ecs_component_view(a->world, a->pose_id, &v) != SAGE_OK) return;
    for (uint32_t i = b; i < e && i < v.count; ++i) {
        AnimPose* ap = static_cast<AnimPose*>(v.components) + i;
        ap->time += 1.0f / 60.0f;
        sage_anim_pose_from_bind(&a->skeleton, &ap->pose);
        sage_anim_clip_sample(&a->clip, ap->time, 1, &ap->pose);
    }
}

static void sys_animate(SageWorld* w, const SageSystemContext*, void* user) {
    AnimWorld* a = static_cast<AnimWorld*>(user);
    SageComponentView v;
    if (sage_ecs_component_view(w, a->pose_id, &v) != SAGE_OK) return;
    // Nested data parallelism from inside a scheduled system.
    sage_jobs_parallel_for(a->pool, v.count, 8, anim_chunk, a);
}

static std::vector<uint8_t> run_combined(uint32_t workers, double* out_ms, uint32_t* out_seeks) {
    SageJobPool* pool = make_pool(workers, 2048);
    Sim sim;
    SageWorld* w = build_sim(&sim, 600, true, false);
    AnimWorld anim;
    anim.pool = pool;
    anim.world = w;
    sage_anim_skeleton_build_humanoid(&anim.skeleton);
    CHECK(sage_anim_generate_humanoid_clip(&anim.skeleton, SAGE_CLIP_WALK, nullptr, &anim.clip) ==
          SAGE_OK);
    SageComponentDesc cd;
    std::memset(&cd, 0, sizeof(cd));
    cd.struct_size = sizeof(cd);
    cd.size = sizeof(AnimPose);
    cd.alignment = 4;
    cd.name = "anim_pose";
    CHECK(sage_ecs_component_register(w, &cd, &anim.pose_id) == SAGE_OK);
    {
        SageEntity ents[96];
        uint32_t n = sage_ecs_component_snapshot(w, SAGE_ECS_COMPONENT_TRANSFORM, ents, 96);
        for (uint32_t i = 0; i < n && i < 96; ++i) {
            AnimPose ap;
            std::memset(&ap, 0, sizeof(ap));
            ap.time = float(i) * 0.05f;
            sage_ecs_component_set(w, ents[i], anim.pose_id, &ap);
        }
    }
    SageSystemDesc d;
    std::memset(&d, 0, sizeof(d));
    d.struct_size = sizeof(d);
    d.phase = SAGE_PHASE_FIXED_UPDATE;
    d.function = sys_animate;
    d.user_data = &anim;
    d.writes = &anim.pose_id;
    d.write_count = 1;
    CHECK(sage_ecs_system_register_ex(w, &d) == SAGE_OK);

    // Physics: an exclusive fixed-update system (the M32 barrier case).
    SagePhysicsConfig pc = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pc);
    CHECK(phys && sage_phys_world_bind(phys, w) == SAGE_OK);
    {
        SageEntity ground = sage_ecs_entity_create(w);
        SageTransform t;
        sage_transform_identity(&t);
        t.position_m[1] = -1.0f;
        sage_ecs_transform_set(w, ground, &t);
        SagePhysicsBody b;
        std::memset(&b, 0, sizeof(b));
        b.shape = SAGE_PHYSICS_SHAPE_BOX;
        b.flags = SAGE_PHYSICS_BODY_STATIC;
        b.dimensions_m[0] = 50;
        b.dimensions_m[1] = 1;
        b.dimensions_m[2] = 50;
        b.friction = 0.6f;
        sage_ecs_physics_body_set(w, ground, &b);
        CHECK(sage_phys_body_add(phys, ground) == SAGE_OK);
        for (int i = 0; i < 48; ++i) {
            SageEntity e = sage_ecs_entity_create(w);
            sage_transform_identity(&t);
            t.position_m[0] = float(i % 8) * 1.1f - 4.0f;
            t.position_m[1] = 1.0f + float(i / 8) * 1.1f;
            t.position_m[2] = 300.0f; // away from the simulated movers
            sage_ecs_transform_set(w, e, &t);
            b.shape = SAGE_PHYSICS_SHAPE_SPHERE;
            b.flags = 0;
            b.mass_kg = 1;
            b.dimensions_m[0] = 0.5f;
            sage_ecs_physics_body_set(w, e, &b);
            CHECK(sage_phys_body_add(phys, e) == SAGE_OK);
        }
    }
    CHECK(sage_jobs_bind_world(pool, w) == SAGE_OK);

    // Streaming in the background and a volume seeking asynchronously.
    SageStreamConfig sc = stream_cfg(pool, 2, 25);
    SageStreamWorld* stream = sage_stream_create(&sc, nullptr);
    CHECK(sage_stream_enable_async(stream, nullptr) == SAGE_OK);
    SageVolumePlayer* vol = nullptr;
#if defined(SAGE_M32_WITH_VOLUME_PACK)
    SageVolumeBuildDesc vd;
    std::memset(&vd, 0, sizeof(vd));
    vd.dimensions[0] = 17;
    vd.dimensions[1] = 9;
    vd.dimensions[2] = 7;
    vd.frame_count = 8;
    vd.mip_levels = 5;
    vd.frames_per_second = 4;
    vd.voxel_size_m = 0.25f;
    vd.density_max = 255;
    vd.temperature_max_k = 2550;
    vd.read_frame = vol_frames;
    uint8_t* vbytes = nullptr;
    size_t vsize = 0;
    CHECK(sage_volume_compile(&vd, nullptr, &vbytes, &vsize) == SAGE_OK);
    VolSource vs{vbytes, vsize};
    SageVolumeSource src{&vs, vsize, vol_read};
    vol = sage_volume_open(nullptr, &src, nullptr);
    CHECK(vol);
#endif
    uint32_t seeks = 0;
    bool seeking = false;

    auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < 120; ++f) {
        float focus[3] = {float(f) * 25.0f, 0, 40.0f};
        sage_stream_update(stream, focus, nullptr, 1.0f / 60.0f);
        if (!vol) {
        } else if (!seeking) {
            if (sage_volume_seek_async(vol, double(f % 8) * 0.25, 1, pool) == SAGE_OK) seeking = true;
        } else {
            SageResult r = sage_volume_poll(vol);
            if (r != SAGE_ERR_BUSY) {
                CHECK(r == SAGE_OK);
                seeking = false;
                seeks++;
            }
        }
        CHECK(sage_ecs_advance(w, 1.0f / 60.0f) == SAGE_OK);
        uint32_t ran;
        sage_jobs_pump_main(pool, 1000000ull, 0, &ran);
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (out_ms) *out_ms = ms / 120.0;
    if (out_seeks) *out_seeks = seeks;

    SageStreamStats ss;
    sage_stream_get_stats(stream, &ss);
    CHECK(ss.resident_cells > 0);
    // Shutdown with work in flight: close the volume (waits its seek),
    // destroy the stream (cancels preparation), unbind and drop the pool.
    if (vol) {
        if (!seeking) CHECK(sage_volume_seek_async(vol, 1.0, 1, pool) == SAGE_OK);
        sage_volume_close(vol);
    }
    sage_stream_destroy(stream);
#if defined(SAGE_M32_WITH_VOLUME_PACK)
    sage_free(nullptr, vbytes);
#endif
    CHECK(sage_jobs_bind_world(nullptr, w) == SAGE_OK);
    sage_jobs_destroy(pool);
    anim.pool = nullptr; // systems now run their nested loops inline

    // The world is still valid and advances serially after shutdown.
    CHECK(sage_ecs_advance(w, 1.0f / 60.0f) == SAGE_OK);
    std::vector<uint8_t> out = digest(w);
    sage_phys_world_unbind(phys);
    sage_phys_world_destroy(phys);
    sage_anim_clip_destroy(&anim.clip);
    sage_ecs_world_destroy(w);
    return out;
}

static void test_combined(bool report) {
    uint32_t seeks0 = 0, seeks7 = 0;
    double ms0 = 0, ms7 = 0;
    std::vector<uint8_t> a = run_combined(0, &ms0, &seeks0);
    std::vector<uint8_t> b = run_combined(7, &ms7, &seeks7);
    CHECK(!a.empty() && a == b); // physics + animation + systems: identical world
#if defined(SAGE_M32_WITH_VOLUME_PACK)
    CHECK(seeks0 > 10 && seeks7 > 10);
#endif
    if (report)
        std::printf("combined workload: %.2f ms/frame inline, %.2f ms/frame with 7 workers; "
                    "%u/%u volume seeks\n", ms0, ms7, seeks0, seeks7);
}

int main(int argc, char** argv) {
    bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;
    test_dependencies(0);
    test_dependencies(1);
    test_dependencies(7);
    test_priorities();
    test_cancellation_and_limits();
    test_main_thread_budget();
    test_concurrency(1);
    test_concurrency(7);
    test_inline_determinism();
    test_shutdown_outstanding();
    test_extension_components();
    test_command_buffers();
    test_parallel_phases();
    test_generation_policy();
    test_streaming();
    test_prop_overflow();
    test_combined(!quick);
    if (g_failures) {
        std::fprintf(stderr, "sage_m32_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sage_m32_test: all checks passed\n");
    return 0;
}
