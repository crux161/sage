/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_render_graph.h"
#include "shaders/m33/fixture_spv.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
#define TRY(c)                                                                                     \
    do {                                                                                           \
        auto r = (c);                                                                              \
        if (r != SAGE_OK)                                                                          \
            return r;                                                                              \
    } while (0)
static uint64_t now(void *) {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
static SageRenderGraph *make_graph(SageGpuDevice *d, unsigned physical = 64,
                                   SageTrace *trace = nullptr) {
    auto c = sage_graph_config_default();
    c.clock_ns = now;
    c.max_physical = physical;
    c.trace = trace;
    return sage_graph_create(d, &c, nullptr);
}
static SageGpuBufferDesc buffer_desc(size_t n, uint32_t usage, bool host = false) {
    SageGpuBufferDesc d{};
    d.size_bytes = n;
    d.usage = usage;
    d.memory = host ? SAGE_GPU_MEMORY_HOST_VISIBLE : SAGE_GPU_MEMORY_DEVICE_LOCAL;
    return d;
}
static SageGpuTextureDescEx texture_desc(unsigned size, SageGpuFormat format, uint32_t usage) {
    SageGpuTextureDescEx d{};
    d.base.width = d.base.height = size;
    d.base.mip_levels = 1;
    d.base.format = format;
    d.base.usage = usage;
    return d;
}
struct Write {
    SageGraphResource resource;
    unsigned value;
};
static SageResult fill(SageRenderGraph *g, SageGpuDevice *d, void *raw) {
    auto *w = (Write *)raw;
    unsigned data[16];
    for (auto &x : data)
        x = w->value;
    return sage_gpu_buffer_upload(d, sage_graph_get_buffer(g, w->resource), 0, data, sizeof(data));
}
static SageResult undeclared(SageRenderGraph *g, SageGpuDevice *, void *raw) {
    (void)sage_graph_get_buffer(g, *(SageGraphResource *)raw);
    return SAGE_OK;
}
static void policy_tests(SageGpuDevice *d) {
    auto *g = make_graph(d);
    CHECK(g);
    auto desc = buffer_desc(64, SAGE_GPU_BUFFER_STORAGE, true);
    auto a = sage_graph_buffer(g, "a", &desc, 0);
    auto p = sage_graph_pass(g, "undefined", SAGE_GRAPH_COMPUTE, SAGE_GRAPH_COMPUTE_QUEUE, nullptr,
                             nullptr);
    CHECK(sage_graph_use(g, p, a, SAGE_GPU_ACCESS_STORAGE_READ, 0) == SAGE_OK);
    CHECK(sage_graph_compile(g) == SAGE_ERR_ARGUMENT);
    CHECK(std::strstr(sage_graph_error(g), "undefined"));
    CHECK(sage_graph_reset(g) == SAGE_OK);
    CHECK(sage_graph_use(g, p, a, SAGE_GPU_ACCESS_STORAGE_WRITE, 0) == SAGE_ERR_ARGUMENT);
    a = sage_graph_buffer(g, "a", &desc, 0);
    auto b = sage_graph_buffer(g, "b", &desc, SAGE_GRAPH_EXPORT);
    Write wa{a, 19}, wb{b, 27};
    auto p0 =
        sage_graph_pass(g, "write A", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_TRANSFER_QUEUE, fill, &wa);
    auto p1 =
        sage_graph_pass(g, "read A", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, nullptr, nullptr);
    auto p2 =
        sage_graph_pass(g, "write B", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_TRANSFER_QUEUE, fill, &wb);
    auto p3 =
        sage_graph_pass(g, "read B", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, nullptr, nullptr);
    CHECK(sage_graph_use(g, p0, a, SAGE_GPU_ACCESS_HOST_WRITE, 0) == SAGE_OK);
    CHECK(sage_graph_use(g, p1, a, SAGE_GPU_ACCESS_HOST_READ, 0) == SAGE_OK);
    CHECK(sage_graph_use(g, p2, b, SAGE_GPU_ACCESS_HOST_WRITE, 0) == SAGE_OK);
    CHECK(sage_graph_use(g, p3, b, SAGE_GPU_ACCESS_HOST_READ, 0) == SAGE_OK);
    CHECK(sage_graph_after(g, p2, p1) == SAGE_OK);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    SageGraphStats stats{};
    sage_graph_stats(g, &stats);
    CHECK(stats.physical == 1 && stats.reuses == 1 && stats.logical_bytes == 128 &&
          stats.physical_bytes == 64);
    CHECK(sage_graph_execute(g) == SAGE_OK);
    unsigned values[16]{};
    CHECK(sage_gpu_buffer_readback(d, sage_graph_get_buffer(g, b), 0, values, 64) == SAGE_OK);
    for (auto v : values)
        CHECK(v == 27);
    CHECK(sage_graph_get_buffer(g, a) == 0);
    CHECK(sage_graph_reset(g) == SAGE_OK);
    CHECK(sage_graph_trim(g) == SAGE_OK);
    // WAR and WAW must prevent reordering a writer in front of prior readers/writers.
    unsigned init[16]{};
    desc.initial_data = init;
    SageGpuBuffer imported = 0;
    CHECK(sage_gpu_buffer_create(d, &desc, &imported) == SAGE_OK);
    desc.initial_data = nullptr;
    for (int mode = 0; mode < 3; ++mode) {
        a = sage_graph_import_buffer(g, "import", imported, SAGE_GPU_ACCESS_HOST_WRITE, 1);
        CHECK(a);
        CHECK(!sage_graph_import_buffer(g, "duplicate", imported, SAGE_GPU_ACCESS_HOST_WRITE, 1));
        p0 = sage_graph_pass(g, "prior", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, nullptr, nullptr);
        p1 = sage_graph_pass(g, "writer", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, nullptr, nullptr);
        CHECK(sage_graph_use(g, p0, a,
                             mode ? SAGE_GPU_ACCESS_HOST_WRITE : SAGE_GPU_ACCESS_HOST_READ,
                             0) == SAGE_OK);
        CHECK(sage_graph_use(g, p1, a, mode==2?SAGE_GPU_ACCESS_HOST_READ:SAGE_GPU_ACCESS_HOST_WRITE, 0) == SAGE_OK);
        CHECK(sage_graph_after(g, p0, p1) == SAGE_OK);
        CHECK(sage_graph_compile(g) == SAGE_ERR_ARGUMENT);
        CHECK(std::strstr(sage_graph_error(g), "cycle"));
        CHECK(sage_graph_reset(g) == SAGE_OK);
    }
    a = sage_graph_import_buffer(g, "retired", imported, SAGE_GPU_ACCESS_HOST_WRITE, 1);
    p = sage_graph_pass(g, "read", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, nullptr, nullptr);
    sage_graph_use(g, p, a, SAGE_GPU_ACCESS_HOST_READ, 0);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    sage_gpu_buffer_destroy(d, imported);
    CHECK(sage_graph_execute(g) == SAGE_ERR_ARGUMENT);
    sage_graph_reset(g);
    a = sage_graph_buffer(g, "declared", &desc, 0);
    b = sage_graph_buffer(g, "undeclared", &desc, 0);
    p = sage_graph_pass(g, "bad callback", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, undeclared, &b);
    sage_graph_use(g, p, a, SAGE_GPU_ACCESS_HOST_WRITE, 0);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    CHECK(sage_graph_execute(g) == SAGE_ERR_ARGUMENT);
    CHECK(std::strstr(sage_graph_error(g), "undeclared"));
    sage_graph_reset(g);
    auto td = texture_desc(8, SAGE_GPU_FORMAT_RGBA8_UNORM,
                           SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED);
    a = sage_graph_texture(g, "discarded", &td, 0);
    p0 = sage_graph_pass(g, "discard", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS, nullptr, nullptr);
    SageGraphAttachment at{};
    at.resource = a;
    at.load = SAGE_GPU_LOAD_OP_CLEAR;
    at.store = SAGE_GPU_STORE_OP_DONT_CARE;
    CHECK(sage_graph_raster(g, p0, &at, 1, nullptr) == SAGE_OK);
    p1 = sage_graph_pass(g, "read discarded", SAGE_GRAPH_COMPUTE, SAGE_GRAPH_COMPUTE_QUEUE, nullptr,
                         nullptr);
    sage_graph_use(g, p1, a, SAGE_GPU_ACCESS_SAMPLED, 0);
    CHECK(sage_graph_compile(g) == SAGE_ERR_ARGUMENT);
    CHECK(sage_graph_destroy(g) == SAGE_OK);
    // Capacity backpressure, wrap/reclaim and premature destruction.
    auto rd = buffer_desc(128, SAGE_GPU_BUFFER_TRANSFER_DST | SAGE_GPU_BUFFER_TRANSFER_SRC, true);
    SageGpuBuffer dst = 0;
    sage_gpu_buffer_create(d, &rd, &dst);
    auto *ring = sage_gpu_upload_ring_create(d, 128, 2, nullptr);
    CHECK(ring);
    unsigned bytes[16]{};
    CHECK(sage_gpu_frame_begin(d) == SAGE_OK);
    CHECK(sage_gpu_upload_ring_copy(ring, dst, 0, bytes, 64) == SAGE_OK);
    CHECK(sage_gpu_upload_ring_copy(ring, dst, 64, bytes, 64) == SAGE_OK);
    CHECK(sage_gpu_upload_ring_copy(ring, dst, 0, bytes, 64) == SAGE_ERR_BUSY);
    CHECK(sage_gpu_upload_ring_destroy(ring) == SAGE_ERR_BUSY);
    CHECK(sage_gpu_frame_end(d) == SAGE_OK);
    CHECK(sage_gpu_device_wait_idle(d) == SAGE_OK);
    CHECK(sage_gpu_upload_ring_collect(ring) == SAGE_OK);
    SageGpuUploadStats us{};
    sage_gpu_upload_ring_stats(ring, &us);
    CHECK(us.high_water == 128 && us.used == 0 && us.backpressure == 1);
    CHECK(sage_gpu_frame_begin(d) == SAGE_OK);
    CHECK(sage_gpu_upload_ring_copy(ring, dst, 0, bytes, 64) == SAGE_OK);
    CHECK(sage_gpu_frame_end(d) == SAGE_OK);
    sage_gpu_device_wait_idle(d);
    CHECK(sage_gpu_upload_ring_destroy(ring) == SAGE_OK);
    sage_gpu_buffer_destroy(d, dst);
    int32_t complete = 0;
    CHECK(sage_gpu_submission_poll(d, sage_gpu_submission_next(d), &complete) == SAGE_ERR_ARGUMENT);
}
static SageGpuShader shader(SageGpuDevice *d, SageGpuShaderStage stage, const uint32_t *words,
                            size_t n) {
    SageGpuShaderDesc s{};
    s.stage = stage;
    s.spirv_words = words;
    s.spirv_word_count = n;
    SageGpuShader h = 0;
    CHECK(sage_gpu_shader_create(d, &s, &h) == SAGE_OK);
    return h;
}
#define SHADER(d, stage, name) shader(d, stage, name, sizeof(name) / 4)
struct Mixed {
    SageGraphResource args, depth, hiz, host, indices, final_hiz, final_host;
    SageGpuPipeline gen = 0, hiz_pipe = 0, early = 0, late = 0;
    SageGpuSampler sampler = 0;
    int stage = 0;
};
struct MixedStage {
    Mixed *m;
    int stage;
};
static SageResult mixed_record(SageRenderGraph *g, SageGpuDevice *d, void *raw) {
    auto *s = (MixedStage *)raw;
    auto *m = s->m;
    if (s->stage == 0) {
        TRY(sage_gpu_cmd_bind_pipeline(d, m->gen));
        TRY(sage_gpu_cmd_bind_storage_buffer(d, 0, sage_graph_get_buffer(g, m->args)));
        return sage_gpu_cmd_dispatch(d, 1, 1, 1);
    }
    if (s->stage == 1 || s->stage == 3 || s->stage == 5) {
        bool late = s->stage == 3;
        TRY(sage_gpu_cmd_bind_pipeline(d, late ? m->late : m->early));
        TRY(sage_gpu_cmd_set_viewport(d, 0, 0, 32, 32));
        TRY(sage_gpu_cmd_set_scissor(d, late ? 16 : 0, 0, s->stage == 5 ? 32 : 16, 32));
        if (s->stage == 5)
            return sage_gpu_cmd_draw(d, 3, 1, 0, 0);
        if (late)
            TRY(sage_gpu_cmd_bind_index_buffer(d, sage_graph_get_buffer(g, m->indices), 0,
                                               SAGE_GPU_INDEX_UINT16));
        return sage_gpu_cmd_draw_indirect(d, sage_graph_get_buffer(g, m->args), late ? 16 : 0,
                                          late);
    }
    if (s->stage == 2 || s->stage == 6) {
        TRY(sage_gpu_cmd_bind_pipeline(d, m->hiz_pipe));
        TRY(sage_gpu_cmd_bind_texture(d, 0, sage_graph_get_texture(g, m->depth), m->sampler));
        TRY(sage_gpu_cmd_bind_storage_buffer(
            d, 1, sage_graph_get_buffer(g, s->stage == 6 ? m->final_hiz : m->hiz)));
        return sage_gpu_cmd_dispatch_indirect(d, sage_graph_get_buffer(g, m->args), 36);
    }
    return sage_gpu_cmd_copy_buffer(
        d, sage_graph_get_buffer(g, s->stage == 7 ? m->final_hiz : m->hiz), 0,
        sage_graph_get_buffer(g, s->stage == 7 ? m->final_host : m->host), 0, 1024);
}
static SageGpuPipeline graphics(SageGpuDevice *d, SageGpuRenderPass rp, SageGpuShader vs,
                                SageGpuShader fs) {
    SageGpuGraphicsPipelineDesc p{};
    p.render_pass = rp;
    p.vertex_shader = vs;
    p.fragment_shader = fs;
    p.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
    p.depth_test = p.depth_write = 1;
    p.depth_compare = SAGE_GPU_COMPARE_LESS;
    SageGpuPipeline out = 0;
    CHECK(sage_gpu_graphics_pipeline_create(d, &p, &out) == SAGE_OK);
    return out;
}
static void native_mixed(SageGpuDevice *d, const std::filesystem::path &out) {
    auto tc = sage_trace_config_default();
    tc.clock_ns = now;
    tc.capacity = 16384;
    auto *trace = sage_trace_create(&tc, nullptr);
    CHECK(trace);
    CHECK(sage_gpu_set_trace(d, trace) == SAGE_OK);
    auto *g = make_graph(d, 64, trace);
    Mixed m;
    MixedStage stages[8];
    for (int i = 0; i < 8; ++i)
        stages[i] = {&m, i};
    auto args = buffer_desc(48, SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_INDIRECT);
    m.args = sage_graph_buffer(g, "compute written draw/dispatch args", &args, 0);
    auto hiz = buffer_desc(1024, SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_TRANSFER_SRC);
    m.hiz = sage_graph_buffer(g, "Hi-Z downsample", &hiz, 0);
    m.final_hiz = sage_graph_buffer(g, "final retained depth", &hiz, 0);
    auto host = buffer_desc(1024, SAGE_GPU_BUFFER_TRANSFER_DST, true);
    m.host = sage_graph_buffer(g, "readback", &host, 0);
    m.final_host = sage_graph_buffer(g, "final depth readback", &host, 0);
    sage_graph_export(g, m.final_host, SAGE_GPU_ACCESS_HOST_READ);
    CHECK(sage_graph_export(g, m.host, SAGE_GPU_ACCESS_HOST_READ) == SAGE_OK);
    auto color_desc =
        texture_desc(32, SAGE_GPU_FORMAT_RGBA8_UNORM,
                     SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_TRANSFER_SRC);
    auto depth_desc = texture_desc(32, SAGE_GPU_FORMAT_D32_FLOAT,
                                   SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED);
    auto color = sage_graph_texture(g, "continued color", &color_desc, 0);
    m.depth = sage_graph_texture(g, "retained depth", &depth_desc, SAGE_GRAPH_PERSISTENT);
    sage_graph_export(g, color, SAGE_GPU_ACCESS_TRANSFER_READ);
    uint16_t indices[] = {0, 1, 2};
    auto id = buffer_desc(sizeof(indices), SAGE_GPU_BUFFER_INDEX, true);
    id.initial_data = indices;
    SageGpuBuffer ib = 0;
    CHECK(sage_gpu_buffer_create(d, &id, &ib) == SAGE_OK);
    m.indices = sage_graph_import_buffer(g, "indices", ib, SAGE_GPU_ACCESS_HOST_WRITE, 1);
    SageGraphPass p[5];
    p[0] = sage_graph_pass(g, "generate arguments", SAGE_GRAPH_COMPUTE, SAGE_GRAPH_COMPUTE_QUEUE,
                           mixed_record, &stages[0]);
    sage_graph_use(g, p[0], m.args, SAGE_GPU_ACCESS_STORAGE_WRITE, 0);
    p[1] = sage_graph_pass(g, "early raster", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS, mixed_record,
                           &stages[1]);
    sage_graph_use(g, p[1], m.args, SAGE_GPU_ACCESS_INDIRECT, 0);
    SageGraphAttachment ca{}, da{};
    ca.resource = color;
    ca.load = SAGE_GPU_LOAD_OP_CLEAR;
    ca.store = SAGE_GPU_STORE_OP_STORE;
    ca.clear.color[3] = 1;
    da.resource = m.depth;
    da.load = SAGE_GPU_LOAD_OP_CLEAR;
    da.store = SAGE_GPU_STORE_OP_STORE;
    da.clear.depth = 1;
    CHECK(sage_graph_raster(g, p[1], &ca, 1, &da) == SAGE_OK);
    p[2] = sage_graph_pass(g, "compute depth downsample", SAGE_GRAPH_COMPUTE,
                           SAGE_GRAPH_COMPUTE_QUEUE, mixed_record, &stages[2]);
    sage_graph_use(g, p[2], m.args, SAGE_GPU_ACCESS_INDIRECT, 0);
    sage_graph_use(g, p[2], m.depth, SAGE_GPU_ACCESS_SAMPLED, 0);
    sage_graph_use(g, p[2], m.hiz, SAGE_GPU_ACCESS_STORAGE_WRITE, 0);
    p[3] = sage_graph_pass(g, "late LOAD raster", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS,
                           mixed_record, &stages[3]);
    sage_graph_use(g, p[3], m.args, SAGE_GPU_ACCESS_INDIRECT, 0);
    sage_graph_use(g, p[3], m.indices, SAGE_GPU_ACCESS_INDEX, 0);
    ca.load = da.load = SAGE_GPU_LOAD_OP_LOAD;
    CHECK(sage_graph_raster(g, p[3], &ca, 1, &da) == SAGE_OK);
    p[4] = sage_graph_pass(g, "async readback copy", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_TRANSFER_QUEUE,
                           mixed_record, &stages[4]);
    sage_graph_use(g, p[4], m.hiz, SAGE_GPU_ACCESS_TRANSFER_READ, 0);
    sage_graph_use(g, p[4], m.host, SAGE_GPU_ACCESS_TRANSFER_WRITE, 0);
    auto final_pass = sage_graph_pass(g, "verify retained late depth", SAGE_GRAPH_COMPUTE,
                                      SAGE_GRAPH_COMPUTE_QUEUE, mixed_record, &stages[6]);
    sage_graph_use(g, final_pass, m.depth, SAGE_GPU_ACCESS_SAMPLED, 0);
    sage_graph_use(g, final_pass, m.args, SAGE_GPU_ACCESS_INDIRECT, 0);
    sage_graph_use(g, final_pass, m.final_hiz, SAGE_GPU_ACCESS_STORAGE_WRITE, 0);
    auto final_copy = sage_graph_pass(g, "copy retained depth", SAGE_GRAPH_UPLOAD,
                                      SAGE_GRAPH_TRANSFER_QUEUE, mixed_record, &stages[7]);
    sage_graph_use(g, final_copy, m.final_hiz, SAGE_GPU_ACCESS_TRANSFER_READ, 0);
    sage_graph_use(g, final_copy, m.final_host, SAGE_GPU_ACCESS_TRANSFER_WRITE, 0);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    if (!sage_graph_get_render_pass(g, p[1])) {
        std::fprintf(stderr, "%s\n", sage_graph_error(g));
        sage_graph_destroy(g);
        sage_gpu_buffer_destroy(d, ib);
        return;
    }
    auto vs = SHADER(d, SAGE_GPU_STAGE_VERTEX, m33_triangle_vert),
         fs = SHADER(d, SAGE_GPU_STAGE_FRAGMENT, m33_solid_frag),
         cs = SHADER(d, SAGE_GPU_STAGE_COMPUTE, m33_args_comp),
         hs = SHADER(d, SAGE_GPU_STAGE_COMPUTE, m33_hiz_comp);
    SageGpuComputePipelineDesc gen{};
    gen.compute_shader = cs;
    gen.storage_buffer_count = 1;
    CHECK(sage_gpu_compute_pipeline_create(d, &gen, &m.gen) == SAGE_OK);
    SageGpuComputePipelineDescEx hc{};
    hc.base.compute_shader = hs;
    hc.base.storage_buffer_count = 1;
    hc.sampled_texture_count = 1;
    CHECK(sage_gpu_compute_pipeline_create_ex(d, &hc, &m.hiz_pipe) == SAGE_OK);
    SageGpuSamplerDesc sd{};
    sd.min_filter = sd.mag_filter = SAGE_GPU_FILTER_NEAREST;
    CHECK(sage_gpu_sampler_create(d, &sd, &m.sampler) == SAGE_OK);
    m.early = graphics(d, sage_graph_get_render_pass(g, p[1]), vs, fs);
    m.late = graphics(d, sage_graph_get_render_pass(g, p[3]), vs, fs);
    std::vector<unsigned char> image(4096), reference(4096);
    std::vector<double> cpu;
    SageGraphStats stats{};
    for (int frame = 0; frame < 40; ++frame) {
        CHECK(sage_graph_execute(g) == SAGE_OK);
        if (!sage_graph_get_texture(g, color))
            break;
        if (frame >= 4) {
            sage_graph_stats(g, &stats);
            cpu.push_back(stats.submit_ns / 1e6);
        }
    }
    CHECK(sage_gpu_texture_readback_rgba8(d, sage_graph_get_texture(g, color), image.data(), 128) ==
          SAGE_OK);
    float depths[256]{};
    CHECK(sage_gpu_buffer_readback(d, sage_graph_get_buffer(g, m.host), 0, depths,
                                   sizeof(depths)) == SAGE_OK);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x)
            CHECK(std::fabs(depths[y * 16 + x] - (x < 8 ? .3f : 1.f)) < 0.00001f);
    float final_depth[256]{};
    CHECK(sage_gpu_buffer_readback(d, sage_graph_get_buffer(g, m.final_host), 0, final_depth,
                                   sizeof(final_depth)) == SAGE_OK);
    for (float v : final_depth)
        CHECK(std::fabs(v - .3f) < .00001f);
    const unsigned char expected[] = {51, 102, 153, 255};
    for (size_t i = 0; i < image.size(); ++i)
        CHECK(std::abs(int(image[i]) - int(expected[i % 4])) <= 1);
    std::filesystem::create_directories(out);
    std::vector<char> json(sage_graph_write_json(g, nullptr, 0) + 1);
    sage_graph_write_json(g, json.data(), json.size());
    std::ofstream(out / "graph.json") << json.data();
    std::ofstream(out / "image.rgba", std::ios::binary).write((char *)image.data(), image.size());
    sage_graph_stats(g, &stats);
    CHECK(stats.load_continuations == 2 && stats.barriers > 0 && stats.reuses >= 1);
    // A one-pass reference using the same raster shaders and depth settings.
    auto *ref = make_graph(d);
    auto rc = sage_graph_texture(ref, "reference color", &color_desc, 0),
         rd = sage_graph_texture(ref, "reference depth", &depth_desc, 0);
    sage_graph_export(ref, rc, SAGE_GPU_ACCESS_TRANSFER_READ);
    auto rp = sage_graph_pass(ref, "single pass", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS,
                              mixed_record, &stages[5]);
    ca.resource = rc;
    da.resource = rd;
    ca.load = da.load = SAGE_GPU_LOAD_OP_CLEAR;
    sage_graph_raster(ref, rp, &ca, 1, &da);
    CHECK(sage_graph_compile(ref) == SAGE_OK);
    auto old_early = m.early;
    m.early = graphics(d, sage_graph_get_render_pass(ref, rp), vs, fs);
    CHECK(sage_graph_execute(ref) == SAGE_OK);
    CHECK(sage_gpu_texture_readback_rgba8(d, sage_graph_get_texture(ref, rc), reference.data(),
                                          128) == SAGE_OK);
    CHECK(image == reference);
    std::ofstream(out / "reference.rgba", std::ios::binary)
        .write((char *)reference.data(), reference.size());
    sage_gpu_pipeline_destroy(d, m.early);
    m.early = old_early;
    sage_graph_destroy(ref);
    size_t cache_size = 0;
    CHECK(sage_gpu_cache_export(d, nullptr, 0, &cache_size) == SAGE_OK);
    std::vector<unsigned char> cache(cache_size);
    CHECK(sage_gpu_cache_export(d, cache.data(), cache.size(), &cache_size) == SAGE_OK);
    CHECK(sage_gpu_cache_import(d, cache.data(), cache.size()) == SAGE_OK);
    cache[24] ^= 1;
    CHECK(sage_gpu_cache_import(d, cache.data(), cache.size()) == SAGE_ERR_ARGUMENT);
    cache[24] ^= 1;
    cache.back() ^= 1;
    CHECK(sage_gpu_cache_import(d, cache.data(), cache.size()) == SAGE_ERR_ARGUMENT);
    CHECK(sage_gpu_cache_import(d, cache.data(), 63) == SAGE_ERR_ARGUMENT);
    double average = 0;
    for (double x : cpu)
        average += x;
    average /= cpu.size();
    std::sort(cpu.begin(), cpu.end());
    SageGpuInfo info{};
    sage_gpu_device_info(d, &info);
    SageTraceGpuInfo native{};
    sage_gpu_trace_info(d, &native, sizeof(native));
    std::ofstream metrics(out / "metrics.json");
    metrics << "{\"schema_version\":1,\"backend\":\"vulkan\",\"vendor_id\":" << native.vendor_id
            << ",\"device_id\":" << native.device_id
            << ",\"driver_version_raw\":" << native.driver_version_raw
            << ",\"frames\":40,\"warm_samples\":" << cpu.size()
            << ",\"cpu_submit_mean_ms\":" << average
            << ",\"cpu_submit_p95_ms\":" << cpu[(cpu.size() * 95 + 99) / 100 - 1]
            << ",\"offscreen_includes_fence_wait\":true,\"physical_object_bytes\":"
            << stats.physical_bytes
            << ",\"driver_peak_commitment_bytes\":" << stats.driver_peak_bytes
            << ",\"vk_allocation_calls_cumulative\":" << stats.driver_allocations
            << ",\"pixel_reference_identical\":" << (image == reference ? "true" : "false")
            << "}\n";

    std::printf("M33 mixed: %.3f ms CPU submit (offscreen includes fence wait), %llu object bytes, "
                "%llu driver peak, %llu driver allocations\n",
                average, (unsigned long long)stats.physical_bytes,
                (unsigned long long)stats.driver_peak_bytes,
                (unsigned long long)stats.driver_allocations);
    sage_gpu_pipeline_destroy(d, m.early);
    sage_gpu_pipeline_destroy(d, m.late);
    sage_gpu_pipeline_destroy(d, m.gen);
    sage_gpu_pipeline_destroy(d, m.hiz_pipe);
    sage_gpu_sampler_destroy(d, m.sampler);
    for (auto s : {vs, fs, cs, hs})
        sage_gpu_shader_destroy(d, s);
    sage_graph_destroy(g);
    sage_gpu_buffer_destroy(d, ib);
    std::vector<char> trace_json(sage_trace_write_json(trace, nullptr, 0) + 1);
    sage_trace_write_json(trace, trace_json.data(), trace_json.size());
    std::ofstream(out / "trace.json") << trace_json.data();
    SageTraceStats ts{};
    sage_trace_stats(trace, &ts);
    CHECK(ts.overwritten == 0 && ts.active_scopes == 0);
    CHECK(sage_gpu_set_trace(d, nullptr) == SAGE_OK);
    CHECK(sage_trace_destroy(trace) == SAGE_OK);
}
static void native_mixed_stores(SageGpuDevice *d) {
    for (unsigned selected = 0; selected < 2; ++selected) {
        auto cfg = sage_graph_config_default();
        cfg.tiled_profile = 1;
        auto *g = sage_graph_create(d, &cfg, nullptr);
        auto td = texture_desc(8, SAGE_GPU_FORMAT_RGBA8_UNORM,
                               SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_TRANSFER_SRC);
        SageGraphResource images[2];
        SageGraphAttachment a[2]{};
        for (unsigned i = 0; i < 2; ++i) {
            images[i] = sage_graph_texture(g, "MRT", &td, 0);
            a[i].resource = images[i];
            a[i].load = SAGE_GPU_LOAD_OP_CLEAR;
            a[i].store = SAGE_GPU_STORE_OP_STORE;
            a[i].clear.color[i] = 1;
            a[i].clear.color[3] = 1;
        }
        auto first = sage_graph_pass(g, "MRT clear", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS,
                                     nullptr, nullptr);
        sage_graph_raster(g, first, a, 2, nullptr);
        for (unsigned i = 0; i < 2; ++i) {
            a[i].load = i == selected ? SAGE_GPU_LOAD_OP_LOAD : SAGE_GPU_LOAD_OP_CLEAR;
            a[i].store = i == selected ? SAGE_GPU_STORE_OP_STORE : SAGE_GPU_STORE_OP_DONT_CARE;
        }
        auto second = sage_graph_pass(g, "MRT mixed stores", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS,
                                      nullptr, nullptr);
        sage_graph_raster(g, second, a, 2, nullptr);
        sage_graph_export(g, images[selected], SAGE_GPU_ACCESS_TRANSFER_READ);
        CHECK(sage_graph_compile(g) == SAGE_OK);
        CHECK(sage_graph_execute(g) == SAGE_OK);
        unsigned char pixels[8 * 8 * 4]{};
        CHECK(sage_gpu_texture_readback_rgba8(d, sage_graph_get_texture(g, images[selected]),
                                              pixels, 32) == SAGE_OK);
        CHECK(pixels[selected] == 255);
        std::vector<char> json(sage_graph_write_json(g, nullptr, 0) + 1);
        sage_graph_write_json(g, json.data(), json.size());
        CHECK(std::strstr(json.data(), "\"tile_load_continuation\":true"));
        sage_graph_destroy(g);
    }
}
struct ShapeData {
    SageGraphResource volume, layers, result, host;
    SageGpuSampler sampler;
    SageGpuPipeline pipeline;
    bool copy;
};
static SageResult shape_record(SageRenderGraph *g, SageGpuDevice *d, void *raw) {
    auto *s = (ShapeData *)raw;
    if (s->copy)
        return sage_gpu_cmd_copy_buffer(d, sage_graph_get_buffer(g, s->result), 0,
                                        sage_graph_get_buffer(g, s->host), 0, 32);
    TRY(sage_gpu_cmd_bind_pipeline(d, s->pipeline));
    TRY(sage_gpu_cmd_bind_texture(d, 0, sage_graph_get_texture(g, s->volume), s->sampler));
    TRY(sage_gpu_cmd_bind_texture(d, 1, sage_graph_get_texture(g, s->layers), s->sampler));
    TRY(sage_gpu_cmd_bind_storage_buffer(d, 2, sage_graph_get_buffer(g, s->result)));
    return sage_gpu_cmd_dispatch(d, 1, 1, 1);
}
static void native_shapes(SageGpuDevice *d, unsigned volume_depth, unsigned layer_count) {
    auto volume_desc = texture_desc(4, SAGE_GPU_FORMAT_RGBA8_UNORM,
                                    SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST);
    volume_desc.type = SAGE_GPU_TEXTURE_3D;
    volume_desc.depth = volume_depth;
    auto layers_desc = volume_desc;
    layers_desc.type = SAGE_GPU_TEXTURE_2D_ARRAY;
    layers_desc.depth = 1;
    layers_desc.layers = layer_count;
    SageGpuTexture volume = 0, layers = 0;
    CHECK(sage_gpu_texture_create_ex(d, &volume_desc, &volume) == SAGE_OK);
    CHECK(sage_gpu_texture_create_ex(d, &layers_desc, &layers) == SAGE_OK);
    unsigned char voxels[4 * 4 * 4 * 4], pixels[4 * 4 * 2 * 4];
    for (size_t i = 0; i < sizeof(voxels); ++i)
        voxels[i] = (i % 4 == 0 ? 64 : i % 4 == 1 ? 128 : i % 4 == 2 ? 192 : 255);
    for (size_t i = 0; i < sizeof(pixels); i += 4) {
        pixels[i] = i < 64 ? 255 : 0;
        pixels[i + 1] = i < 64 ? 0 : 255;
        pixels[i + 2] = 0;
        pixels[i + 3] = 255;
    }
    CHECK(sage_gpu_texture_upload(d, volume, voxels, sizeof(voxels)) == SAGE_OK);
    CHECK(sage_gpu_texture_upload(d, layers, pixels, sizeof(pixels)) == SAGE_OK);
    auto *g = make_graph(d);
    ShapeData s{};
    s.volume = sage_graph_import_texture(g, "3D volume", volume, SAGE_GPU_ACCESS_SAMPLED, 1);
    s.layers = sage_graph_import_texture(g, "2D array", layers, SAGE_GPU_ACCESS_SAMPLED, 1);
    auto desc = buffer_desc(32, SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_TRANSFER_SRC);
    s.result = sage_graph_buffer(g, "shape result", &desc, 0);
    desc = buffer_desc(32, SAGE_GPU_BUFFER_TRANSFER_DST, true);
    s.host = sage_graph_buffer(g, "shape readback", &desc, 0);
    sage_graph_export(g, s.host, SAGE_GPU_ACCESS_HOST_READ);
    auto copy = s;
    copy.copy = true;
    auto p = sage_graph_pass(g, "sample 3D and array", SAGE_GRAPH_COMPUTE, SAGE_GRAPH_COMPUTE_QUEUE,
                             shape_record, &s);
    sage_graph_use(g, p, s.volume, SAGE_GPU_ACCESS_SAMPLED, 0);
    sage_graph_use(g, p, s.layers, SAGE_GPU_ACCESS_SAMPLED, 0);
    sage_graph_use(g, p, s.result, SAGE_GPU_ACCESS_STORAGE_WRITE, 0);
    auto cp = sage_graph_pass(g, "copy shapes", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_TRANSFER_QUEUE,
                              shape_record, &copy);
    sage_graph_use(g, cp, s.result, SAGE_GPU_ACCESS_TRANSFER_READ, 0);
    sage_graph_use(g, cp, s.host, SAGE_GPU_ACCESS_TRANSFER_WRITE, 0);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    auto cs = SHADER(d, SAGE_GPU_STAGE_COMPUTE, m33_shapes_comp);
    SageGpuComputePipelineDescEx pd{};
    pd.base.compute_shader = cs;
    pd.base.storage_buffer_count = 1;
    pd.sampled_texture_count = 2;
    CHECK(sage_gpu_compute_pipeline_create_ex(d, &pd, &s.pipeline) == SAGE_OK);
    SageGpuSamplerDesc sd{};
    CHECK(sage_gpu_sampler_create(d, &sd, &s.sampler) == SAGE_OK);
    CHECK(sage_graph_execute(g) == SAGE_OK);
    float values[8]{};
    CHECK(sage_gpu_buffer_readback(d, sage_graph_get_buffer(g, s.host), 0, values,
                                   sizeof(values)) == SAGE_OK);
    float expected[] = {64.f / 255,
                        128.f / 255,
                        192.f / 255,
                        1,
                        layer_count > 1 ? 0.f : 1.f,
                        layer_count > 1 ? 1.f : 0.f,
                        0,
                        1};
    for (int i = 0; i < 8; ++i)
        CHECK(std::fabs(values[i] - expected[i]) < 1e-5f);
    sage_gpu_pipeline_destroy(d, s.pipeline);
    sage_gpu_shader_destroy(d, cs);
    sage_gpu_sampler_destroy(d, s.sampler);
    sage_graph_destroy(g);
    sage_gpu_texture_destroy(d, volume);
    sage_gpu_texture_destroy(d, layers);
}
static void resize_and_pool(SageGpuDevice *d, bool native) {
    SageGpuCapabilities before{}, after{};
    sage_gpu_capabilities(d, &before, sizeof(before));
    if (native) {
        std::vector<SageGpuBuffer> buffers(64);
        auto desc = buffer_desc(256, SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_TRANSFER_DST);
        for (auto &b : buffers)
            CHECK(sage_gpu_buffer_create_local(d, &desc, &b) == SAGE_OK);
        sage_gpu_capabilities(d, &after, sizeof(after));
        CHECK(after.live_allocations == before.live_allocations + 1);
        auto count = after.allocation_count;
        for (size_t i = 0; i < buffers.size(); i += 2)
            sage_gpu_buffer_destroy(d, buffers[i]);
        for (size_t i = 0; i < buffers.size(); i += 2)
            CHECK(sage_gpu_buffer_create_local(d, &desc, &buffers[i]) == SAGE_OK);
        sage_gpu_capabilities(d, &after, sizeof(after));
        CHECK(after.allocation_count == count);
        for (auto b : buffers)
            sage_gpu_buffer_destroy(d, b);
        sage_gpu_capabilities(d, &after, sizeof(after));
        CHECK(after.committed_bytes == before.committed_bytes &&
              after.live_allocations == before.live_allocations);
    }
    for (int profile = 0; profile < 2; ++profile) {
        auto cfg = sage_graph_config_default();
        cfg.tiled_profile = profile;
        cfg.clock_ns = now;
        auto *g = sage_graph_create(d, &cfg, nullptr);
        uint64_t plateau = 0;
        for (int i = 0; i < 18; ++i) {
            auto td =
                texture_desc(16 + 8 * (i % 3), SAGE_GPU_FORMAT_RGBA8_UNORM,
                             SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_TRANSFER_SRC);
            auto r = sage_graph_texture(g, "resize", &td, 0);
            sage_graph_export(g, r, SAGE_GPU_ACCESS_TRANSFER_READ);
            auto clear = sage_graph_pass(g, "clear", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS,
                                         nullptr, nullptr);
            SageGraphAttachment a{};
            a.resource = r;
            a.load = SAGE_GPU_LOAD_OP_CLEAR;
            a.store = SAGE_GPU_STORE_OP_STORE;
            a.clear.color[0] = .25f;
            a.clear.color[3] = 1;
            sage_graph_raster(g, clear, &a, 1, nullptr);
            auto load = sage_graph_pass(g, "continue", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS,
                                        nullptr, nullptr);
            a.load = SAGE_GPU_LOAD_OP_LOAD;
            sage_graph_raster(g, load, &a, 1, nullptr);
            CHECK(sage_graph_compile(g) == SAGE_OK);
            CHECK(sage_graph_execute(g) == SAGE_OK);
            std::vector<unsigned char> pixels(td.base.width * td.base.height * 4);
            CHECK(sage_gpu_texture_readback_rgba8(d, sage_graph_get_texture(g, r), pixels.data(),
                                                  td.base.width * 4) == SAGE_OK);
            CHECK(std::abs(int(pixels[0]) - 64) <= 1);
            if (profile) {
                std::vector<char> json(sage_graph_write_json(g, nullptr, 0) + 1);
                sage_graph_write_json(g, json.data(), json.size());
                CHECK(std::strstr(json.data(), "\"tile_load_continuation\":true"));
            }
            SageGraphStats stats{};
            sage_graph_stats(g, &stats);
            if (i >= 2)
                CHECK(stats.physical == 3);
            if (i == 3)
                plateau = stats.physical_bytes;
            if (i > 3)
                CHECK(stats.physical_bytes == plateau);
            CHECK(sage_graph_reset(g) == SAGE_OK);
            CHECK(!sage_graph_get_texture(g, r));
        }
        CHECK(sage_graph_trim(g) == SAGE_OK);
        sage_graph_destroy(g);
    }
    sage_gpu_capabilities(d, &after, sizeof(after));
    if (native)
        CHECK(after.committed_bytes == before.committed_bytes &&
              after.live_allocations == before.live_allocations);
    {
        auto *small = make_graph(d, 1);
        for (unsigned i = 0; i < 6; ++i) {
            auto td = texture_desc(8 + i * 2, SAGE_GPU_FORMAT_RGBA8_UNORM,
                                   SAGE_GPU_TEXTURE_COLOR_ATTACHMENT);
            auto r = sage_graph_texture(small, "evicted resize shape", &td, 0);
            auto pass = sage_graph_pass(small, "clear", SAGE_GRAPH_RASTER, SAGE_GRAPH_GRAPHICS,
                                        nullptr, nullptr);
            SageGraphAttachment attachment{};
            attachment.resource = r;
            attachment.load = SAGE_GPU_LOAD_OP_CLEAR;
            attachment.store = SAGE_GPU_STORE_OP_STORE;
            CHECK(sage_graph_raster(small, pass, &attachment, 1, nullptr) == SAGE_OK);
            CHECK(sage_graph_compile(small) == SAGE_OK);
            CHECK(sage_graph_execute(small) == SAGE_OK);
            SageGraphStats stats{};
            sage_graph_stats(small, &stats);
            CHECK(stats.physical == 1);
            CHECK(sage_graph_reset(small) == SAGE_OK);
        }
        CHECK(sage_graph_destroy(small) == SAGE_OK);
    }
    // Graph identities and handle kinds must be checked across graph instances.
    auto *a = make_graph(d), *b = make_graph(d);
    auto bd = buffer_desc(64, SAGE_GPU_BUFFER_STORAGE, true);
    auto ar = sage_graph_buffer(a, "A", &bd, 0);
    auto br = sage_graph_buffer(b, "B", &bd, 0);
    auto p = sage_graph_pass(b, "B pass", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, nullptr, nullptr);
    CHECK(ar != br);
    CHECK(sage_graph_use(b, p, ar, SAGE_GPU_ACCESS_HOST_WRITE, 0) == SAGE_ERR_ARGUMENT);
    CHECK(sage_graph_use(b, (SageGraphPass)br, br, SAGE_GPU_ACCESS_HOST_WRITE, 0) ==
          SAGE_ERR_ARGUMENT);
    sage_graph_destroy(a);
    sage_graph_destroy(b);
}
static SageResult acknowledge(SageRenderGraph *g, SageGpuDevice *, void *) {
    return sage_graph_external_acknowledge(g);
}
static SageResult quiet(SageRenderGraph *, SageGpuDevice *, void *) { return SAGE_OK; }
static SageResult forbidden_compile(SageRenderGraph *, SageGpuDevice *d, void *) {
    SageGpuComputePipelineDesc p{};
    SageGpuPipeline h = 0;
    return sage_gpu_compute_pipeline_create(d, &p, &h);
}
static void failure_and_budget_tests(SageGpuDevice *d) {
    auto *g = make_graph(d);
    auto ext = sage_graph_pass(g, "external", SAGE_GRAPH_EXTERNAL, SAGE_GRAPH_GRAPHICS, acknowledge,
                               nullptr);
    CHECK(sage_graph_compile(g) == SAGE_ERR_ARGUMENT);
    CHECK(sage_graph_external_contract(g, ext, SAGE_GRAPH_TRANSFER_QUEUE) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_graph_external_contract(g, ext, SAGE_GRAPH_GRAPHICS) == SAGE_OK);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    CHECK(sage_graph_execute(g) == SAGE_OK);
    CHECK(sage_graph_external_acknowledge(g) == SAGE_ERR_ARGUMENT);
    sage_graph_reset(g);
    ext =
        sage_graph_pass(g, "missing ack", SAGE_GRAPH_EXTERNAL, SAGE_GRAPH_GRAPHICS, quiet, nullptr);
    sage_graph_external_contract(g, ext, SAGE_GRAPH_GRAPHICS);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    CHECK(sage_graph_execute(g) == SAGE_ERR_ARGUMENT);
    CHECK(std::strstr(sage_graph_error(g), "acknowledge"));
    sage_graph_reset(g);
    ext = sage_graph_pass(g, "compile in frame", SAGE_GRAPH_COMPUTE, SAGE_GRAPH_COMPUTE_QUEUE,
                          forbidden_compile, nullptr);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    CHECK(sage_graph_execute(g) == SAGE_ERR_BUSY);
    sage_graph_reset(g);
    auto p = sage_graph_pass(g, "submit error", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, nullptr,
                             nullptr);
    CHECK(p);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    CHECK(sage_gpu_inject_submit_failure(d, SAGE_ERR_RENDER) == SAGE_OK);
    CHECK(sage_graph_execute(g) == SAGE_ERR_RENDER);
    CHECK(std::strstr(sage_graph_error(g), "submission"));
    SageGpuCapabilities caps{};
    sage_gpu_capabilities(d, &caps, sizeof(caps));
    CHECK(!caps.device_lost && !caps.device_error);
    sage_graph_reset(g);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    CHECK(sage_graph_execute(g) == SAGE_OK);
    sage_graph_destroy(g);
    auto cfg = sage_graph_config_default();
    cfg.memory_budget_bytes = 16;
    g = sage_graph_create(d, &cfg, nullptr);
    auto bd = buffer_desc(64, SAGE_GPU_BUFFER_STORAGE, true);
    auto resource = sage_graph_buffer(g, "over budget", &bd, 0);
    p = sage_graph_pass(g, "write", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS, nullptr, nullptr);
    sage_graph_use(g, p, resource, SAGE_GPU_ACCESS_HOST_WRITE, 0);
    CHECK(sage_graph_compile(g) == SAGE_ERR_LIMIT);
    sage_graph_destroy(g);
    CHECK(sage_gpu_frame_begin(d) == SAGE_OK);
    CHECK(!sage_graph_create(d, nullptr, nullptr));
    CHECK(sage_gpu_frame_end(d) == SAGE_OK);
    auto tc = sage_trace_config_default();
    tc.clock_ns = now;
    auto *trace = sage_trace_create(&tc, nullptr);
    auto *monitor = sage_trace_allocator_create(trace, nullptr, "graph allocation fault", 8u << 20);
    SageAllocator alloc{};
    sage_trace_allocator_get(monitor, &alloc);
    for (unsigned i = 1; i <= 14; ++i) {
        SageTraceAllocationStats stats{};
        sage_trace_allocator_stats(monitor, &stats);
        sage_trace_allocator_fail_at(monitor, stats.allocation_calls + i);
        auto *failed = sage_graph_create(d, nullptr, &alloc);
        if (failed)
            sage_graph_destroy(failed);
        sage_trace_allocator_stats(monitor, &stats);
        CHECK(stats.live_blocks == 0);
    }
    CHECK(sage_trace_allocator_destroy(monitor) == SAGE_OK);
    CHECK(sage_trace_destroy(trace) == SAGE_OK);
}
struct History {
    SageGraphResource previous, current;
    unsigned observed = 0, next = 0;
};
static SageResult history_read(SageRenderGraph *g, SageGpuDevice *d, void *raw) {
    auto *h = (History *)raw;
    return sage_gpu_buffer_readback(d, sage_graph_get_buffer(g, h->previous), 0, &h->observed, 4);
}
static SageResult history_write(SageRenderGraph *g, SageGpuDevice *d, void *raw) {
    auto *h = (History *)raw;
    return sage_gpu_buffer_upload(d, sage_graph_get_buffer(g, h->current), 0, &h->next, 4);
}
static void history_bindings(SageGpuDevice *d) {
    unsigned values[] = {11, 22};
    SageGpuBuffer buffers[2]{};
    auto desc = buffer_desc(4, SAGE_GPU_BUFFER_STORAGE, true);
    for (int i = 0; i < 2; ++i) {
        desc.initial_data = &values[i];
        CHECK(sage_gpu_buffer_create(d, &desc, &buffers[i]) == SAGE_OK);
    }
    auto *g = make_graph(d);
    History h{};
    h.previous = sage_graph_import_buffer(g, "previous", buffers[0], SAGE_GPU_ACCESS_HOST_WRITE, 1);
    h.current = sage_graph_import_buffer(g, "current", buffers[1], SAGE_GPU_ACCESS_HOST_WRITE, 1);
    auto read = sage_graph_pass(g, "read previous", SAGE_GRAPH_UPLOAD, SAGE_GRAPH_GRAPHICS,
                                history_read, &h);
    sage_graph_use(g, read, h.previous, SAGE_GPU_ACCESS_HOST_READ, 0);
    auto write = sage_graph_pass(g, "write current and discard", SAGE_GRAPH_UPLOAD,
                                 SAGE_GRAPH_GRAPHICS, history_write, &h);
    sage_graph_use(g, write, h.current, SAGE_GPU_ACCESS_HOST_WRITE, SAGE_GRAPH_DISCARD_AFTER);
    CHECK(sage_graph_compile(g) == SAGE_OK);
    h.next = 33;
    CHECK(sage_graph_execute(g) == SAGE_OK && h.observed == 11);
    SageGraphImportBinding binding[2]{};
    binding[0] = {h.previous, buffers[1], 0, SAGE_GPU_ACCESS_HOST_WRITE, 0};
    binding[1] = {h.current, buffers[0], 0, SAGE_GPU_ACCESS_HOST_READ, 1};
    CHECK(sage_graph_bind_imports(g, binding, 2) == SAGE_OK);
    CHECK(sage_graph_execute(g) == SAGE_ERR_ARGUMENT); // previous was discarded
    binding[0].defined = 1; // host explicitly reinitializes the discarded history
    unsigned initialized = 44;
    CHECK(sage_gpu_buffer_upload(d, buffers[1], 0, &initialized, 4) == SAGE_OK);
    CHECK(sage_graph_bind_imports(g, binding, 2) == SAGE_OK);
    h.next = 55;
    CHECK(sage_graph_execute(g) == SAGE_OK && h.observed == 44);
    binding[1].buffer = binding[0].buffer;
    CHECK(sage_graph_bind_imports(g, binding, 2) == SAGE_ERR_ARGUMENT);
    h.next = 66;
    CHECK(sage_graph_execute(g) == SAGE_OK &&
          h.observed == 44); // failed batch did not mutate bindings
    sage_graph_destroy(g);
    for (auto b : buffers)
        sage_gpu_buffer_destroy(d, b);
}
static void independent_owners() {
    std::vector<SageGraphResource> ids(64);
    std::vector<std::thread> workers;
    for (unsigned t = 0; t < 4; ++t)
        workers.emplace_back([&, t]() {
            auto cfg = sage_gpu_device_config_default();
            cfg.preferred_backend = SAGE_GPU_BACKEND_INK;
            auto *device = sage_gpu_device_create(&cfg);
            if (!device)
                std::abort();
            for (unsigned i = 0; i < 16; ++i) {
                auto *graph = make_graph(device);
                if (!graph)
                    std::abort();
                auto desc = buffer_desc(4, SAGE_GPU_BUFFER_STORAGE);
                ids[t * 16 + i] = sage_graph_buffer(graph, "thread owner", &desc, 0);
                sage_graph_destroy(graph);
            }
            sage_gpu_device_destroy(device);
        });
    for (auto &worker : workers)
        worker.join();
    std::sort(ids.begin(), ids.end());
    CHECK(ids.front() != 0);
    CHECK(std::adjacent_find(ids.begin(), ids.end()) == ids.end());
}
int main(int argc, char **argv) {
    bool native = argc > 1 && !std::strcmp(argv[1], "--vulkan");
    auto cfg = sage_gpu_device_config_default();
    cfg.preferred_backend = native ? SAGE_GPU_BACKEND_VULKAN : SAGE_GPU_BACKEND_INK;
    cfg.surface_width = cfg.surface_height = 32;
    auto *d = sage_gpu_device_create(&cfg);
    if (!d)
        return native ? 77 : 1;
    SageGpuInfo info{};
    sage_gpu_device_info(d, &info);
    if (info.backend != cfg.preferred_backend) {
        sage_gpu_device_destroy(d);
        return 77;
    }
    if (!native)
        independent_owners();
    history_bindings(d);
    policy_tests(d);
    failure_and_budget_tests(d);
    if (native) {
        native_mixed_stores(d);
        native_shapes(d, 4, 2);
        native_shapes(d, 1, 1);
        native_mixed(d, argc > 2 ? argv[2] : "m33-artifacts");
    }
    resize_and_pool(d, native);
    sage_gpu_device_destroy(d);
    std::printf("M33 %s checks: %d failures\n", native ? "Vulkan" : "Ink", failures);
    return failures ? 1 : 0;
}
