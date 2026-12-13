/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_asset.h"
#include "sage/sage_platform.h"
#include "sage/sage_trace.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
static int failures = 0;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static uint64_t now(void *) {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
static void lock(void *p) { ((std::mutex *)p)->lock(); }
static void unlock(void *p) { ((std::mutex *)p)->unlock(); }
static uint64_t tid(void *) { return std::hash<std::thread::id>{}(std::this_thread::get_id()); }
static SageTrace *make_trace(std::mutex &mutex, unsigned capacity = 4096) {
    auto c = sage_trace_config_default();
    c.capacity = capacity;
    c.concurrent = 1;
    c.clock_ns = now;
    c.lock = lock;
    c.unlock = unlock;
    c.lock_context = &mutex;
    c.thread_id = tid;
    return sage_trace_create(&c, nullptr);
}
static void test_ring_and_scopes() {
    std::mutex mutex;
    auto *trace = make_trace(mutex, 3);
    CHECK(trace);
    auto root = sage_trace_begin(trace, SAGE_TRACE_CPU, "parent\\\"\n", 0);
    auto child = sage_trace_begin(trace, SAGE_TRACE_IO, "io", 0);
    CHECK(child.event.parent_id == root.event.correlation_id);
    CHECK(sage_trace_destroy(trace) == SAGE_ERR_BUSY);
    CHECK(sage_trace_end(&root, SAGE_OK) ==
          SAGE_ERR_ARGUMENT); // do not corrupt the live scope stack
    child.event.value = 64;
    CHECK(sage_trace_end(&child, SAGE_ERR_NOT_FOUND) == SAGE_OK);
    CHECK(sage_trace_end(&root, SAGE_OK) == SAGE_OK);
    for (int i = 0; i < 5; ++i)
        CHECK(sage_trace_counter(trace, SAGE_TRACE_NETWORK, "sent_bytes", i) == SAGE_OK);
    SageTraceStats stats{};
    CHECK(sage_trace_stats(trace, &stats) == SAGE_OK);
    CHECK(stats.recorded == 7 && stats.overwritten == 4 && stats.retained == 3 &&
          stats.active_scopes == 0);
    CHECK(stats.recorder_overhead_ns > 0 && stats.thread_safe);
    auto n = sage_trace_write_json(trace, nullptr, 0);
    std::vector<char> json(n + 1);
    CHECK(sage_trace_write_json(trace, json.data(), json.size()) == n);
    CHECK(std::strstr(json.data(), "\"overwritten\":4") && std::strstr(json.data(), "network"));
    char tiny[2] = {'x', 'x'};
    CHECK(sage_trace_write_json(trace, tiny, sizeof(tiny)) == n && tiny[1] == 0);
    CHECK(sage_trace_destroy(trace) == SAGE_OK);
    trace = make_trace(mutex);
    root = sage_trace_begin(trace, SAGE_TRACE_CPU, "parent\\\"\n", 0);
    sage_trace_end(&root, SAGE_OK);
    json.resize(sage_trace_write_json(trace, nullptr, 0) + 1);
    sage_trace_write_json(trace, json.data(), json.size());
    CHECK(std::strstr(json.data(), "parent\\\\\\\"\\u000a"));
    char invalid[] = {char(0xf0), char(0x80), 0};
    root = sage_trace_begin(trace, SAGE_TRACE_CPU, invalid, 0);
    sage_trace_end(&root, SAGE_OK);
    json.resize(sage_trace_write_json(trace, nullptr, 0) + 1);
    sage_trace_write_json(trace, json.data(), json.size());
    CHECK(std::strstr(json.data(), "\\ufffd"));
    sage_trace_destroy(trace);
}
struct JobData {
    SageTrace *trace;
    SageVfs *vfs;
    std::vector<unsigned> *values;
};
static void jobs(uint32_t begin, uint32_t end, uint32_t, void *context) {
    auto *d = (JobData *)context;
    unsigned char b[4];
    size_t read = 0;
    for (unsigned i = begin; i < end; ++i) {
        (*d->values)[i] = i * i;
        if (sage_vfs_read_range(d->vfs, "data", 0, b, 4, &read) != SAGE_OK)
            std::abort();
    }
}
static void test_concurrent_providers() {
    std::mutex mutex;
    auto *trace = make_trace(mutex, 8192);
    CHECK(trace);
    auto *vfs = sage_vfs_memory_create(nullptr);
    unsigned char data[] = {1, 2, 3, 4};
    CHECK(sage_vfs_memory_mount(vfs, "data", data, 4) == SAGE_OK);
    sage_vfs_set_trace(vfs, trace);
    SageJobPoolConfig config{3};
    auto *pool = sage_jobs_create(&config);
    CHECK(pool);
    CHECK(sage_jobs_set_trace(pool, trace) == SAGE_OK);
    std::vector<unsigned> values(512);
    JobData context{trace, vfs, &values};
    auto root = sage_trace_begin(trace, SAGE_TRACE_CPU, "submit", 0);
    uint64_t root_id = root.event.correlation_id;
    CHECK(sage_jobs_parallel_for(pool, 512, 8, jobs, &context) == SAGE_OK);
    sage_trace_end(&root, SAGE_OK);
    for (unsigned i = 0; i < 512; ++i)
        CHECK(values[i] == i * i);
    std::vector<SageTraceEvent> events(8192);
    auto count = sage_trace_read(trace, events.data(), events.size());
    bool linked_job = false, linked_io = false;
    unsigned io_count = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto &e = events[i];
        if (e.category == SAGE_TRACE_JOB && e.parent_id == root_id)
            linked_job = true;
        if (e.category == SAGE_TRACE_IO && e.parent_id) {
            linked_io = true;
            ++io_count;
            CHECK(e.value == 4);
        }
    }
    CHECK(linked_job && linked_io && io_count == 512);
    uint64_t token = 0;
    root = sage_trace_begin(trace, SAGE_TRACE_CPU, "async.submit", 0);
    CHECK(sage_jobs_dispatch(pool, jobs, &context, &token) == SAGE_OK);
    CHECK(sage_jobs_wait(pool, token) == SAGE_OK);
    sage_trace_end(&root, SAGE_OK);
    sage_jobs_set_trace(pool, nullptr);
    sage_jobs_destroy(pool);
    sage_vfs_destroy(vfs);
    SageTraceStats stats{};
    sage_trace_stats(trace, &stats);
    CHECK(stats.lanes >= 1 && stats.active_scopes == 0 && stats.overwritten == 0);
    sage_trace_destroy(trace);
}
static void test_owned_allocations() {
    std::mutex mutex;
    auto *trace = make_trace(mutex);
    auto *monitor = sage_trace_allocator_create(trace, nullptr, "ecs", 1u << 20);
    CHECK(monitor);
    SageAllocator alloc{};
    CHECK(sage_trace_allocator_get(monitor, &alloc) == SAGE_OK);
    SageWorldConfig config = sage_ecs_config_default();
    config.max_entities = 32;
    auto *world = sage_ecs_world_create_ex(&config, &alloc);
    CHECK(world);
    SageTraceAllocationStats stats{};
    sage_trace_allocator_stats(monitor, &stats);
    CHECK(stats.live_bytes > 0 && stats.live_blocks > 0 && stats.peak_bytes >= stats.live_bytes);
    CHECK(sage_trace_allocator_destroy(monitor) == SAGE_ERR_BUSY &&
          sage_trace_destroy(trace) == SAGE_ERR_BUSY);
    sage_ecs_world_destroy(world);
    sage_trace_allocator_stats(monitor, &stats);
    CHECK(stats.live_bytes == 0 && stats.live_blocks == 0);
    auto call = stats.allocation_calls + 1;
    sage_trace_allocator_fail_at(monitor, call);
    CHECK(!sage_ecs_world_create_ex(&config, &alloc));
    sage_trace_allocator_stats(monitor, &stats);
    CHECK(stats.failures == 1 && stats.live_bytes == 0);
    void *p = sage_alloc(&alloc, 64);
    CHECK(p);
    auto *q = sage_realloc(&alloc, p, 128);
    CHECK(q);
    sage_free(&alloc, q);
    CHECK(sage_trace_allocator_destroy(monitor) == SAGE_OK);
    CHECK(sage_trace_destroy(trace) == SAGE_OK);
}
static void test_asset_and_rhi() {
    std::mutex mutex;
    auto *trace = make_trace(mutex);
    auto *vfs = sage_vfs_memory_create(nullptr);
    unsigned char bytes[] = {1, 2, 3, 4};
    sage_vfs_memory_mount(vfs, "file", bytes, 4);
    sage_vfs_set_trace(vfs, trace);
    auto c = sage_asset_manager_config_default();
    auto *assets = sage_asset_manager_create(&c, nullptr);
    sage_asset_set_hot_reload_vfs(assets, vfs);
    sage_asset_manager_set_trace(assets, trace);
    SageAssetHandle handle = 0;
    CHECK(sage_asset_load(assets, "file", SAGE_ASSET_BLOB, &handle) == SAGE_OK);
    auto gc = sage_gpu_device_config_default();
    gc.preferred_backend = SAGE_GPU_BACKEND_INK;
    auto *gpu = sage_gpu_device_create(&gc);
    CHECK(gpu);
    CHECK(sage_gpu_set_trace(gpu, trace) == SAGE_OK);
    CHECK(sage_gpu_frame_begin(gpu) == SAGE_OK);
    CHECK(sage_gpu_set_trace(gpu, nullptr) == SAGE_ERR_BUSY);
    CHECK(sage_gpu_inject_submit_failure(gpu, SAGE_ERR_RENDER) == SAGE_OK);
    CHECK(sage_gpu_frame_end(gpu) == SAGE_ERR_RENDER);
    CHECK(sage_gpu_frame_begin(gpu) == SAGE_OK && sage_gpu_frame_end(gpu) == SAGE_OK);
    SageTraceEvent events[64];
    auto n = sage_trace_read(trace, events, 64);
    bool asset = false, io = false, fault = false;
    for (unsigned i = 0; i < n; ++i) {
        asset |= events[i].category == SAGE_TRACE_ASSET;
        io |= events[i].category == SAGE_TRACE_IO && events[i].parent_id != 0;
        fault |= events[i].category == SAGE_TRACE_FAULT && !events[i].native_execution &&
                 events[i].status == SAGE_ERR_RENDER;
    }
    CHECK(asset && io && fault);
    sage_gpu_set_trace(gpu, nullptr);
    sage_gpu_device_destroy(gpu);
    sage_asset_manager_destroy(assets);
    sage_vfs_destroy(vfs);
    CHECK(sage_trace_destroy(trace) == SAGE_OK);
    auto *p = sage_profiler_create(1);
    sage_profiler_record(p, "a", 1, 2, 0);
    sage_profiler_record(p, "b", 2, 3, 0);
    CHECK(sage_profiler_overwritten(p) == 1);
    sage_profiler_clear(p);
    CHECK(sage_profiler_overwritten(p) == 0);
    sage_profiler_destroy(p);
}
int main() {
    test_ring_and_scopes();
    test_concurrent_providers();
    test_owned_allocations();
    test_asset_and_rhi();
    std::printf("M31 runtime checks: %d failures\n", failures);
    return failures ? 1 : 0;
}
