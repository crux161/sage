/* SPDX-License-Identifier: Apache-2.0 */
/* Host-only qualification fixture. Destructive seeds execute ONLY as isolated
 * child processes requested by the qualification runner. Never linked to
 * runtime. */
#include "../src/generated/sage_distance_jfa_spv.h"
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_field.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"
#include "sage/sage_swe.h"
#include "sage/sage_trace.h"
#include "sage/sage_volume_pack.h"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#if !defined(_WIN32)
#include <sys/resource.h>
#endif
#ifndef SAGE_DIAGNOSTIC_SANITIZER
#define SAGE_DIAGNOSTIC_SANITIZER "none"
#endif
#if defined(_MSC_VER)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE __attribute__((noinline))
#endif
static uint64_t now(void *) {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
static void lock(void *p) { ((std::mutex *)p)->lock(); }
static void unlock(void *p) { ((std::mutex *)p)->unlock(); }
static uint64_t tid(void *) { return std::hash<std::thread::id>{}(std::this_thread::get_id()); }
static std::string quoted(const char *raw) {
    std::string out = "\"";
    for (const unsigned char *p = (const unsigned char *)raw; *p; ++p) {
        if (*p == '"' || *p == '\\') {
            out += '\\';
            out += (char)*p;
        } else if (*p < 32) {
            char b[8];
            std::snprintf(b, sizeof(b), "\\u%04x", *p);
            out += b;
        } else
            out += (char)*p;
    }
    return out + '"';
}
static void metadata() {
    SageBuildInfo b{};
    sage_build_info_get(&b);
#if defined(__clang__)
    const char *compiler = "clang " __clang_version__;
#elif defined(__GNUC__)
    const char *compiler = "gcc " __VERSION__;
#else
    const char *compiler = "msvc";
#endif
    std::printf("{\"schema_version\":1,\"git_sha\":%s,\"target\":%s,\"compiler\":%s,"
                "\"sanitizer\":%s,\"engine_version\":%s,\"physics_backend\":%s}\n",
                quoted(b.git_sha).c_str(), quoted(b.target_triple).c_str(),
                quoted(compiler).c_str(), quoted(SAGE_DIAGNOSTIC_SANITIZER).c_str(),
                quoted(b.version_string).c_str(), quoted(b.physics_backend).c_str());
}
NOINLINE static void seed_crash() {
    volatile int *p = nullptr;
    *p = 19;
}
NOINLINE static int seed_heap_error() {
    auto *p = (volatile unsigned char *)std::malloc(4);
    p[9] = 7;
    std::free((void *)p);
    return 0;
}
static int seed_race() {
    volatile unsigned shared = 0;
    auto work = [&]() {
        for (unsigned i = 0; i < 500000; ++i)
            shared = shared + 1;
    };
    std::thread a(work), b(work);
    a.join();
    b.join();
    std::printf("race_seed=%u\n", shared);
    return 0;
}
static SageResult fail_stat(void *, const char *, size_t *size) {
    *size = 4;
    return SAGE_OK;
}
static SageResult fail_read(void *, const char *, size_t, void *, size_t, size_t *read) {
    if (read)
        *read = 0;
    return SAGE_ERR_NOT_FOUND;
}
struct JobData {
    SageVfs *vfs;
    std::vector<unsigned> *values;
    unsigned seed;
};
static void work(uint32_t begin, uint32_t end, uint32_t, void *raw) {
    auto *d = (JobData *)raw;
    unsigned char bytes[4];
    size_t got = 0;
    if (sage_vfs_read_range(d->vfs, "blob", 0, bytes, 4, &got) != SAGE_OK)
        std::abort();
    for (unsigned i = begin; i < end; ++i)
        (*d->values)[i] = (i + 1) * d->seed + bytes[i % 4];
}
static int make_pack(const std::filesystem::path &file) {
    auto config = sage_pack_config_default();
    auto *pack = sage_pack_context_create(&config);
    if (!pack)
        return 2;
    SageResult r = sage_pack_add_pong_scene(pack, "scenes/entry");
    SagePackBuildStats stats{};
    if (r == SAGE_OK)
        r = sage_pack_build(pack, file.string().c_str(), nullptr, &stats);
    sage_pack_context_destroy(pack);
    return r == SAGE_OK ? 0 : 2;
}
static SageResult volume_frame(void *, uint32_t, SageVolumeSample *voxels, size_t count) {
    for (size_t i = 0; i < count; ++i)
        voxels[i] = {.5f, 300.f};
    return SAGE_OK;
}
static int make_corpus(const std::filesystem::path &dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return 2;
    auto save = [&](const char *name, const void *bytes, size_t size) {
        std::ofstream stream(dir / name, std::ios::binary);
        stream.write((const char *)bytes, size);
        return bool(stream);
    };
    auto quality = sage_field_quality_default();
    unsigned char field[SAGE_FIELD_SETTINGS_BYTES];
    if (sage_field_settings_write(&quality, field, sizeof(field)) != SAGE_OK ||
        !save("field", field, sizeof(field)))
        return 2;
    auto sc = sage_swe_config_default();
    sc.dims[0] = sc.dims[1] = 4;
    sc.max_tiles = 1;
    auto *world = sage_swe_create(&sc, nullptr);
    if (!world)
        return 2;
    if (sage_swe_tile_add(world, 0, 0, nullptr, nullptr, nullptr) != SAGE_OK) {
        sage_swe_destroy(world);
        return 2;
    }
    std::vector<unsigned char> checkpoint(sage_swe_checkpoint_size(world));
    auto result = sage_swe_checkpoint_write(world, checkpoint.data(), checkpoint.size());
    sage_swe_destroy(world);
    if (result != SAGE_OK || !save("swe", checkpoint.data(), checkpoint.size()))
        return 2;
    uint8_t *bytes = nullptr;
    size_t size = 0;
    if (sage_schema_builtin_serialize("SageTransform", nullptr, &bytes, &size) != SAGE_OK)
        return 2;
    bool saved = save("schema", bytes, size);
    sage_free(nullptr, bytes);
    if (!saved)
        return 2;
    SageVolumeBuildDesc vd{};
    vd.dimensions[0] = vd.dimensions[1] = vd.dimensions[2] = 4;
    vd.frame_count = vd.mip_levels = 1;
    vd.frames_per_second = 24;
    vd.voxel_size_m = 1;
    vd.density_max = 1;
    vd.temperature_max_k = 1000;
    vd.read_frame = volume_frame;
    if (sage_volume_compile(&vd, nullptr, &bytes, &size) != SAGE_OK)
        return 2;
    saved = save("volume", bytes, size);
    sage_free(nullptr, bytes);
    if (!saved)
        return 2;
    return make_pack(dir / "pack");
}
static int session(const std::filesystem::path &out, const std::string &backend, unsigned frames,
                   unsigned seed, const std::string &fault) {
    std::error_code ec;
    std::filesystem::create_directories(out, ec);
    if (ec)
        return 2;
    std::mutex mutex;
    auto tc = sage_trace_config_default();
    tc.capacity = 32768;
    tc.concurrent = 1;
    tc.clock_ns = now;
    tc.lock = lock;
    tc.unlock = unlock;
    tc.lock_context = &mutex;
    tc.thread_id = tid;
    auto *trace = sage_trace_create(&tc, nullptr);
    if (!trace)
        return 2;
    auto *monitor = sage_trace_allocator_create(trace, nullptr, "qualification.runtime", 16u << 20);
    if (!monitor)
        return 2;
    SageAllocator alloc{};
    sage_trace_allocator_get(monitor, &alloc);
    if (fault == "leak") {
        auto *p = sage_alloc(&alloc, 128);
        auto detected = sage_trace_allocator_destroy(monitor) == SAGE_ERR_BUSY;
        std::printf("{\"seed\":\"leak\",\"detected\":%s}\n", detected ? "true" : "false");
        sage_free(&alloc, p);
        sage_trace_allocator_destroy(monitor);
        sage_trace_destroy(trace);
        return detected ? 4 : 0;
    }
    if (fault == "allocation") {
        sage_trace_allocator_fail_at(monitor, 1);
        auto wc = sage_ecs_config_default();
        wc.max_entities = 64;
        auto *w = sage_ecs_world_create_ex(&wc, &alloc);
        auto detected = w == nullptr;
        if (w)
            sage_ecs_world_destroy(w);
        sage_trace_allocator_destroy(monitor);
        sage_trace_destroy(trace);
        std::printf("{\"seed\":\"allocation\",\"detected\":%s}\n", detected ? "true" : "false");
        return detected ? 4 : 0;
    }
    if (fault == "io") {
        SageVfsOps ops{fail_stat, fail_read, nullptr};
        auto *vfs = sage_vfs_create(&ops, nullptr, &alloc);
        sage_vfs_set_trace(vfs, trace);
        auto config = sage_asset_manager_config_default();
        auto *assets = sage_asset_manager_create(&config, &alloc);
        sage_asset_set_hot_reload_vfs(assets, vfs);
        sage_asset_manager_set_trace(assets, trace);
        SageAssetHandle handle = 0;
        bool detected =
            sage_asset_load(assets, "broken", SAGE_ASSET_BLOB, &handle) == SAGE_ERR_NOT_FOUND;
        SageTraceEvent events[64];
        auto count = sage_trace_read(trace, events, 64);
        bool recorded = false;
        for (unsigned i = 0; i < count; ++i)
            if (events[i].category == SAGE_TRACE_IO && events[i].status == SAGE_ERR_NOT_FOUND)
                recorded = true;
        sage_asset_manager_destroy(assets);
        sage_vfs_destroy(vfs);
        sage_trace_allocator_destroy(monitor);
        sage_trace_destroy(trace);
        detected = detected && recorded;
        std::printf("{\"seed\":\"io\",\"detected\":%s}\n", detected ? "true" : "false");
        return detected ? 4 : 0;
    }
    auto *vfs = sage_vfs_memory_create(&alloc);
    unsigned char blob[] = {3, 1, 4, 1};
    sage_vfs_memory_mount(vfs, "blob", blob, 4);
    sage_vfs_set_trace(vfs, trace);
    auto ac = sage_asset_manager_config_default();
    auto *assets = sage_asset_manager_create(&ac, &alloc);
    if (!assets)
        return 2;
    sage_asset_set_hot_reload_vfs(assets, vfs);
    sage_asset_manager_set_trace(assets, trace);
    SageJobPoolConfig jc{3};
    auto *jobs = sage_jobs_create(&jc);
    if (sage_jobs_set_trace(jobs, trace) != SAGE_OK)
        return 2;
    auto gc = sage_gpu_device_config_default();
    gc.surface_width = gc.surface_height = 32;
    gc.preferred_backend = backend == "vulkan" ? SAGE_GPU_BACKEND_VULKAN : SAGE_GPU_BACKEND_INK;
    auto *gpu = sage_gpu_device_create(&gc);
    SageGpuInfo gi{};
    if (gpu)
        sage_gpu_device_info(gpu, &gi);
    if (!gpu || gi.backend != gc.preferred_backend) {
        std::puts("{\"status\":\"unverified\",\"reason\":\"requested native "
                  "backend unavailable\"}");
        if (gpu)
            sage_gpu_device_destroy(gpu);
        sage_jobs_set_trace(jobs, nullptr);
        sage_jobs_destroy(jobs);
        sage_asset_manager_destroy(assets);
        sage_vfs_destroy(vfs);
        sage_trace_allocator_destroy(monitor);
        sage_trace_destroy(trace);
        return 77;
    }
    SageTraceGpuInfo native{};
    (void)sage_gpu_trace_info(gpu, &native, sizeof(native));
    sage_gpu_set_trace(gpu, trace);
    SageGpuTextureDesc td{};
    td.width = td.height = 32;
    td.mip_levels = 1;
    td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_TRANSFER_SRC;
    SageGpuTexture image = 0;
    if (sage_gpu_texture_create(gpu, &td, &image) != SAGE_OK)
        return 2;
    SageGpuRenderPassDesc pd{};
    pd.color_attachment_count = 1;
    pd.color_attachments[0].format = td.format;
    pd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
    pd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
    SageGpuRenderPass pass = 0;
    if (sage_gpu_render_pass_create(gpu, &pd, &pass) != SAGE_OK)
        return 2;
    // Real CPU shader-create timing provider; Vulkan source is the in-tree M30
    // kernel.
    SageGpuShader shader = 0;
    SageGpuShaderDesc sd{};
    sd.stage = SAGE_GPU_STAGE_COMPUTE;
    sd.spirv_words = sage_distance_jfa_spv;
    sd.spirv_word_count = sizeof(sage_distance_jfa_spv) / 4;
    if (backend == "vulkan" && sage_gpu_shader_create(gpu, &sd, &shader) != SAGE_OK)
        return 2;
    SageGpuPipeline pipeline = 0;
    if (backend == "vulkan") {
        SageGpuComputePipelineDesc desc{};
        desc.compute_shader = shader;
        desc.storage_buffer_count = 2;
        desc.push_constant_size = 24;
        if (sage_gpu_compute_pipeline_create(gpu, &desc, &pipeline) != SAGE_OK)
            return 2;
    }
    std::vector<unsigned> values(128);
    JobData job{vfs, &values, seed};
    std::vector<double> times;
    std::vector<unsigned char> pixels(32 * 32 * 4);
    unsigned max_error = 0;
    uint64_t gpu_peak = 0;
    bool submit_error = false;
    for (unsigned frame = 0; frame < frames; ++frame) {
        sage_trace_set_frame(trace, frame + 1);
        auto scope = sage_trace_begin(trace, SAGE_TRACE_CPU, "qualification.frame", 0);
        uint64_t begin = now(nullptr);
        SageAssetHandle handle = 0;
        if (sage_asset_load(assets, "blob", SAGE_ASSET_BLOB, &handle) != SAGE_OK)
            return 2;
        if (sage_jobs_parallel_for(jobs, 128, 16, work, &job) != SAGE_OK)
            return 2;
        if (fault == "performance" && frame == frames / 2)
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
        SageGpuRenderPassBegin rp{};
        rp.render_pass = pass;
        rp.color_texture_count = 1;
        rp.color_textures[0] = image;
        rp.width = rp.height = 32;
        rp.color_clears[0].color[0] = fault == "image" ? .8f : .1f;
        rp.color_clears[0].color[1] = .2f;
        rp.color_clears[0].color[2] = .3f;
        rp.color_clears[0].color[3] = 1;
        if (sage_gpu_frame_begin(gpu) != SAGE_OK ||
            sage_gpu_cmd_begin_render_pass(gpu, &rp) != SAGE_OK ||
            sage_gpu_cmd_end_render_pass(gpu) != SAGE_OK)
            return 2;
        if (fault == "device" && frame == frames / 2)
            sage_gpu_inject_submit_failure(gpu, SAGE_ERR_RENDER);
        SageResult submitted = sage_gpu_frame_end(gpu);
        if (submitted != SAGE_OK)
            submit_error = true;
        if (submitted != SAGE_OK && fault != "device")
            return 2;
        if (sage_gpu_texture_readback_rgba8(gpu, image, pixels.data(), 32 * 4) != SAGE_OK)
            return 2;
        const int expected[4] = {26, 51, 77, 255};
        for (size_t i = 0; i < pixels.size(); ++i)
            max_error = std::max(max_error, (unsigned)std::abs((int)pixels[i] - expected[i % 4]));
        sage_gpu_device_info(gpu, &gi);
        gpu_peak = std::max(gpu_peak, gi.memory_used_bytes);
        times.push_back((now(nullptr) - begin) / 1e6);
        sage_trace_end(&scope, submitted);
    }
    // Parser failure propagation uses actual corrupt pack data, never a passing
    // fallback.
    bool corrupt_rejected = false;
    unsigned char corrupt[80]{};
    std::memcpy(corrupt, "SAGEPAK2", 8);
    sage_vfs_memory_mount(vfs, "bad.sagepack", corrupt, sizeof(corrupt));
    corrupt_rejected = sage_asset_mount_pack(assets, vfs, "bad.sagepack") != SAGE_OK;
    sage_gpu_set_trace(gpu, nullptr);
    if (pipeline)
        sage_gpu_pipeline_destroy(gpu, pipeline);
    if (shader)
        sage_gpu_shader_destroy(gpu, shader);
    sage_gpu_render_pass_destroy(gpu, pass);
    sage_gpu_texture_destroy(gpu, image);
    sage_gpu_device_destroy(gpu);
    sage_jobs_set_trace(jobs, nullptr);
    sage_jobs_destroy(jobs);
    sage_asset_manager_destroy(assets);
    sage_vfs_destroy(vfs);
    SageTraceAllocationStats memory{};
    sage_trace_allocator_stats(monitor, &memory);
    bool leak = memory.live_blocks != 0;
    sage_trace_allocator_destroy(monitor);
    SageTraceStats ts{};
    sage_trace_stats(trace, &ts);
    std::vector<char> json(sage_trace_write_json(trace, nullptr, 0) + 1);
    sage_trace_write_json(trace, json.data(), json.size());
    std::ofstream(out / "trace.json", std::ios::binary).write(json.data(), json.size() - 1);
    sage_trace_destroy(trace);
    std::ofstream frames_file(out / "frames.json");
    frames_file << "[";
    for (size_t i = 0; i < times.size(); ++i)
        frames_file << (i ? "," : "") << times[i];
    frames_file << "]\n";
    std::ofstream image_file(out / "image.rgba", std::ios::binary);
    image_file.write((const char *)pixels.data(), pixels.size());
    if (fault == "behavior")
        values[0] ^= 1;
    uint64_t behavior = UINT64_C(14695981039346656037);
    for (unsigned v : values) {
        behavior ^= v;
        behavior *= UINT64_C(1099511628211);
    }
    uint64_t rss = 0;
#if !defined(_WIN32)
    struct rusage usage{};
    if (!getrusage(RUSAGE_SELF, &usage)) {
#if defined(__APPLE__)
        rss = (uint64_t)usage.ru_maxrss;
#else
        rss = (uint64_t)usage.ru_maxrss * 1024;
#endif
    }
#endif
    std::printf("{\"schema_version\":1,\"status\":\"executed\",\"requested_backend\":%s,"
                "\"actual_backend\":%s,\"native_execution\":true,\"device\":%s,\"api\":%"
                "s,\"driver_version_raw\":%u,\"vendor_id\":%u,\"device_id\":%u,\"device_"
                "type\":%u,\"frames\":%u,\"seed\":%u,\"behavior_hash\":\"%016llx\",\"max_"
                "image_error_lsb\":%u,\"owned_peak_bytes\":%llu,\"live_blocks_after_"
                "cleanup\":%llu,\"gpu_peak_bytes\":%llu,\"process_peak_rss_bytes\":%llu,"
                "\"trace_overwritten\":%llu,\"trace_lane_drops\":%llu,\"trace_overhead_"
                "ns\":%llu,\"corrupt_asset_rejected\":%s,\"submit_failure_detected\":%s}"
                "\n",
                quoted(backend.c_str()).c_str(), quoted(sage_gpu_backend_name(gi.backend)).c_str(),
                quoted(gi.device_name).c_str(), quoted(gi.api_version).c_str(),
                native.driver_version_raw, native.vendor_id, native.device_id, native.device_type,
                frames, seed, (unsigned long long)behavior, max_error,
                (unsigned long long)memory.peak_bytes, (unsigned long long)memory.live_blocks,
                (unsigned long long)gpu_peak, (unsigned long long)rss,
                (unsigned long long)ts.overwritten, (unsigned long long)ts.lane_drops,
                (unsigned long long)ts.recorder_overhead_ns, corrupt_rejected ? "true" : "false",
                submit_error ? "true" : "false");
    if (fault == "device")
        return submit_error ? 4 : 0;
    if (fault == "corrupt")
        return corrupt_rejected ? 4 : 0;
    return leak || max_error > 1 || !corrupt_rejected ? 4 : 0;
}
int main(int argc, char **argv) {
#if !defined(_WIN32)
    struct rlimit core_limit{0, 0};
    (void)setrlimit(RLIMIT_CORE, &core_limit);
#endif
    std::string out, backend = "ink", fault;
    unsigned frames = 48, seed = 1337;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--metadata")) {
            metadata();
            return 0;
        }
        if (!std::strcmp(argv[i], "--crash")) {
            seed_crash();
            return 0;
        }
        if (!std::strcmp(argv[i], "--heap-error"))
            return seed_heap_error();
        if (!std::strcmp(argv[i], "--race"))
            return seed_race();
        if (!std::strncmp(argv[i], "--make-fuzz-corpus=", 19))
            return make_corpus(argv[i] + 19);
        if (!std::strncmp(argv[i], "--make-pack=", 12))
            return make_pack(argv[i] + 12);
        if (!std::strncmp(argv[i], "--out=", 6))
            out = argv[i] + 6;
        else if (!std::strncmp(argv[i], "--backend=", 10))
            backend = argv[i] + 10;
        else if (!std::strncmp(argv[i], "--fault=", 8))
            fault = argv[i] + 8;
        else if (!std::strncmp(argv[i], "--frames=", 9))
            frames = (unsigned)std::strtoul(argv[i] + 9, nullptr, 10);
        else if (!std::strncmp(argv[i], "--seed=", 7))
            seed = (unsigned)std::strtoul(argv[i] + 7, nullptr, 10);
        else
            return 2;
    }
    if (out.empty() || (backend != "ink" && backend != "vulkan") || frames < 8 || frames > 10000)
        return 2;
    return session(out, backend, frames, seed, fault);
}
