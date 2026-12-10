// SPDX-License-Identifier: Apache-2.0
/*
 * M20.5 Vibrant (.vbr / VBR1) tier-3 cinematic volume acceptance:
 *   - .vdb -> .vbr host cook into SAGEPAK2 and SageVfs-only ranged streaming
 *   - CPU player sampling / seek / loop / async prepare-commit determinism
 *   - sage_seq volume track scrub + SAGEBIN1 checkpoint + deterministic export state
 *   - Vulkan HDDA renderer through sage_fluid_render: depth-buffer occlusion
 *     against opaque scene geometry (skips with 77 when no Vulkan ICD exists)
 */
#include "sage/sage_asset.h"
#include "sage/sage_fluid_render.h"
#include "sage/sage_gpu.h"
#include "sage/sage_jobs.h"
#include "sage/sage_pack.h"
#include "sage/sage_render3d.h"
#include "sage/sage_seq.h"
#include "sage/sage_volume.h"
#include "sage/sage_volume_pack.h"

#ifdef SAGE_VIBRANT_HOST_COOK
#include "sage_vbr_import.h"

#include <openvdb/openvdb.h>
#include <openvdb/io/File.h>
#endif

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                      \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

namespace {

constexpr uint32_t kWidth = 96;
constexpr uint32_t kHeight = 96;

struct Fixture {
    std::vector<uint8_t> bytes;
    uint64_t reads = 0;
};

bool load_file(const char* path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path, "rb");
    if (!f)
        return false;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0) {
        std::fclose(f);
        return false;
    }
    out.resize((size_t)n);
    bool ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

SageResult memory_read(void* ctx, uint64_t offset, void* dst, size_t n) {
    Fixture* f = static_cast<Fixture*>(ctx);
    ++f->reads;
    if (offset > f->bytes.size() || n > f->bytes.size() - offset)
        return SAGE_ERR_ARGUMENT;
    std::memcpy(dst, f->bytes.data() + offset, n);
    return SAGE_OK;
}

SageVolumePlayer* open_fixture(Fixture* f, const char* path) {
    if (!load_file(path, f->bytes))
        return nullptr;
    SageVolumeConfig cfg = sage_volume_config_default();
    cfg.backend = SAGE_VOLUME_OPEN; /* auto-detect by magic */
    cfg.memory_budget_bytes = 256ull * 1024ull * 1024ull;
    SageVolumeSource source = {f, f->bytes.size(), memory_read};
    return sage_volume_open(&cfg, &source, nullptr);
}

float max_density_scan(const SageVolumePlayer* p) {
    SageVolumeInfo info;
    sage_volume_info(p, &info);
    float best = 0.0f;
    const uint32_t n = 12;
    for (uint32_t z = 0; z < n; ++z)
        for (uint32_t y = 0; y < n; ++y)
            for (uint32_t x = 0; x < n; ++x) {
                float pos[3];
                for (int k = 0; k < 3; ++k) {
                    const uint32_t i = k == 0 ? x : (k == 1 ? y : z);
                    pos[k] = info.origin[k] +
                             ((float)i + .5f) * ((float)info.dimensions[k] / n) *
                                 info.voxel_size_m;
                }
                SageVolumeSample s;
                if (sage_volume_sample(p, pos, 0, &s) == SAGE_OK && s.density > best)
                    best = s.density;
            }
    return best;
}

int test_cpu_player(const char* fixture_path) {
    Fixture fx;
    SageVolumePlayer* p = open_fixture(&fx, fixture_path);
    CHECK(p);
    CHECK(sage_volume_player_backend(p) == SAGE_VOLUME_VIBRANT);
    CHECK(sage_volume_backend_available(SAGE_VOLUME_VIBRANT));
    SageVolumeInfo info;
    sage_volume_info(p, &info);
    CHECK(info.frame_count == 48 && fabsf(info.frames_per_second - 24.0f) < 1e-4f);
    CHECK(info.mip_levels == 1);
    CHECK(info.dimensions[0] >= 8 && info.dimensions[0] <= 256);
    CHECK(!info.ready);
    /* Open is metadata-only: packet headers and the frame table, never payloads. */
    CHECK(info.source_bytes_read < fx.bytes.size() / 4);
    SageVolumeSample s;
    float pos[3] = {0.1f, 0.1f, 0.1f};
    CHECK(sage_volume_sample(p, pos, 0, &s) == SAGE_ERR_BUSY);
    CHECK(sage_volume_seek(p, 0.5, 0) == SAGE_OK);
    sage_volume_info(p, &info);
    CHECK(info.ready && info.frame_a == 12 && info.frame_b == 12);
    CHECK(max_density_scan(p) > 0.05f);
    /* Mid-frame seek produces a temporal blend pair. */
    CHECK(sage_volume_seek(p, 0.5 / 24.0, 0) == SAGE_OK);
    sage_volume_info(p, &info);
    CHECK(info.frame_a == 0 && info.frame_b == 1 && fabsf(info.frame_blend - 0.5f) < 1e-3f);
    /* Non-loop clamps; loop wraps. */
    CHECK(sage_volume_seek(p, 10.0, 0) == SAGE_OK);
    sage_volume_info(p, &info);
    CHECK(info.frame_a == 47 && info.frame_b == 47);
    CHECK(sage_volume_seek(p, 2.0, 1) == SAGE_OK); /* 48 frames wrap to 0 */
    sage_volume_info(p, &info);
    CHECK(info.frame_a == 0 && info.frame_b == 0);
    /* Outside the domain is vacuum. */
    float outside[3] = {1e3f, 1e3f, 1e3f};
    CHECK(sage_volume_sample(p, outside, 0, &s) == SAGE_OK && s.density == 0.0f);
    /* Async prepare/commit (the M20.5 ops extension). */
    {
        SageJobPool* pool = sage_jobs_create(nullptr);
        CHECK(pool);
        CHECK(sage_volume_seek_async(p, 0.75, 0, pool) == SAGE_OK);
        SageResult r;
        do {
            r = sage_volume_poll(p);
        } while (r == SAGE_ERR_BUSY);
        CHECK(r == SAGE_OK);
        sage_volume_info(p, &info);
        CHECK(info.frame_a == 18);
        sage_jobs_destroy(pool);
    }
    sage_volume_close(p);
    std::printf("vibrant cpu player: %u frames, %u^3 domain, metadata %llu/%zu bytes\n",
                info.frame_count, info.dimensions[0],
                (unsigned long long)info.source_bytes_read, fx.bytes.size());
    return 0;
}

int test_pack_streaming(const char* fixture_path, const char* workdir) {
    Fixture fx;
    CHECK(load_file(fixture_path, fx.bytes));
    std::string cache = std::string(workdir) + "/vibrant_test_volume.vbr";
    std::string pack = std::string(workdir) + "/vibrant_test.sagepack";
    std::remove(cache.c_str());
    std::remove(pack.c_str());
    FILE* f = std::fopen(cache.c_str(), "wb");
    CHECK(f);
    CHECK(std::fwrite(fx.bytes.data(), 1, fx.bytes.size(), f) == fx.bytes.size());
    CHECK(std::fclose(f) == 0);
    SagePackContext* ctx = sage_pack_context_create(nullptr);
    CHECK(ctx);
    CHECK(sage_pack_add_volume(ctx, "volumes/vibrant", cache.c_str()) == SAGE_OK);
    SagePackBuildStats stats;
    CHECK(sage_pack_build(ctx, pack.c_str(), nullptr, &stats) == SAGE_OK);
    sage_pack_context_destroy(ctx);
    SageVfs* vfs = sage_vfs_stdio_create(workdir, nullptr);
    CHECK(vfs);
    SageAssetManager* mgr = sage_asset_manager_create(nullptr, nullptr);
    CHECK(mgr);
    CHECK(sage_asset_mount_pack(mgr, vfs, "vibrant_test.sagepack") == SAGE_OK);
    SageAssetVolumeLocation loc;
    CHECK(sage_asset_volume_location(mgr, "volumes/vibrant", &loc) == SAGE_OK &&
          loc.offset > 0 && loc.size == fx.bytes.size());
    SageVolumePlayer* p = sage_volume_open_asset(nullptr, mgr, "volumes/vibrant", nullptr);
    CHECK(p);
    CHECK(sage_volume_player_backend(p) == SAGE_VOLUME_VIBRANT);
    SageVolumeInfo info;
    sage_volume_info(p, &info);
    /* SageVfs ranged streaming only: no complete-file read. */
    CHECK(info.source_bytes_read < fx.bytes.size() / 4);
    CHECK(sage_volume_seek(p, 0.5, 0) == SAGE_OK);
    const float direct = max_density_scan(p);
    SageVolumeInfo packed_info = info;
    sage_volume_info(p, &packed_info);
    CHECK(direct > 0.05f);
    CHECK(sage_asset_physical_bytes_resident(mgr) == 0);
    sage_volume_close(p);
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);
    std::remove(cache.c_str());
    std::remove(pack.c_str());
    std::printf("vibrant pack: %.1f MB VBR1 packed, streamed %.1f KB via SageVfs\n",
                (double)fx.bytes.size() / 1e6, (double)packed_info.source_bytes_read / 1e3);
    return 0;
}

int test_seq_checkpoint_determinism(const char* fixture_path) {
    Fixture fx;
    SageVolumePlayer* p = open_fixture(&fx, fixture_path);
    CHECK(p);
    SageSequencer* seq = sage_seq_create(nullptr);
    CHECK(seq);
    SageSeqVolumeTrack track{};
    track.player = p;
    track.start_s = 0;
    track.end_s = 2;
    track.playback_rate = 1;
    track.fade_in_s = .1f;
    track.fade_out_s = .1f;
    track.gain = 1;
    track.loop = 1;
    CHECK(sage_seq_add_volume_track(seq, &track) == SAGE_OK);
    sage_seq_set_duration(seq, 2.0f, 1);
    sage_seq_seek(seq, 1.0f);
    SageSeqVolumeState states[SAGE_SEQ_MAX_VOLUME_TRACKS];
    uint32_t count = 0;
    CHECK(sage_seq_eval_volumes(seq, states, SAGE_SEQ_MAX_VOLUME_TRACKS, &count) == SAGE_OK &&
          count == 1);
    CHECK(fabs((double)states[0].source_time_s - 1.0) < 1e-4);
    SageVolumeInfo info;
    sage_volume_info(p, &info);
    CHECK(info.frame_a == 24);
    const float density_before = max_density_scan(p);
    /* SAGEBIN1 checkpoint save/restore keeps timeline + scrub state. */
    SageCheckpointState cp;
    sage_checkpoint_capture(&cp, nullptr, seq, nullptr);
    uint8_t* bytes = nullptr;
    size_t size = 0;
    CHECK(sage_checkpoint_save_bin1(&cp, nullptr, &bytes, &size) == SAGE_OK && bytes && size);
    /* (t=0 sits inside fade-in where the track weight is 0, so scrub to 0.25 s.) */
    sage_seq_seek(seq, 0.25f);
    CHECK(sage_seq_eval_volumes(seq, states, SAGE_SEQ_MAX_VOLUME_TRACKS, &count) == SAGE_OK);
    sage_volume_info(p, &info);
    CHECK(info.frame_a == 6);
    CHECK(sage_checkpoint_load_bin1(bytes, size, &cp) == SAGE_OK);
    sage_checkpoint_apply(&cp, nullptr, seq, nullptr);
    CHECK(sage_seq_eval_volumes(seq, states, SAGE_SEQ_MAX_VOLUME_TRACKS, &count) == SAGE_OK &&
          count == 1);
    sage_volume_info(p, &info);
    CHECK(info.frame_a == 24);
    const float density_after = max_density_scan(p);
    CHECK(density_before == density_after);
    sage_free(nullptr, bytes);
    /* Deterministic single-frame export state: repeating the same seek yields
     * identical frame ids and samples (no async frame lag). */
    for (int pass = 0; pass < 2; ++pass) {
        sage_seq_seek(seq, 1.0f);
        CHECK(sage_seq_eval_volumes(seq, states, SAGE_SEQ_MAX_VOLUME_TRACKS, &count) == SAGE_OK);
        sage_volume_info(p, &info);
        CHECK(info.frame_a == 24 && info.frame_b == 24);
        CHECK(max_density_scan(p) == density_before);
    }
    /* Async seq evaluation through the vibrant prepare/commit split. */
    {
        SageJobPool* pool = sage_jobs_create(nullptr);
        CHECK(pool);
        sage_seq_seek(seq, 1.5f);
        CHECK(sage_seq_prepare_volumes_async(seq, pool) == SAGE_OK);
        SageResult r;
        do {
            r = sage_seq_poll_volumes(seq, states, SAGE_SEQ_MAX_VOLUME_TRACKS, &count);
        } while (r == SAGE_ERR_BUSY);
        CHECK(r == SAGE_OK && count == 1);
        sage_volume_info(p, &info);
        CHECK(info.frame_a == 36);
        sage_jobs_destroy(pool);
    }
    sage_seq_destroy(seq);
    sage_volume_close(p);
    std::printf("vibrant seq: scrub, loop, SAGEBIN1 checkpoint and deterministic framing OK\n");
    return 0;
}

#ifdef SAGE_VIBRANT_HOST_COOK
int test_vdb_cook(const char* workdir) {
    /* Two .vdb frames with a drifting sphere, exported through OpenVDB's file
     * writer, then cooked to .vbr by the same host path sage_vdb_import uses. */
    openvdb::initialize();
    const uint32_t dim = 16;
    std::vector<std::string> vdb_paths;
    for (uint32_t frame = 0; frame < 2; ++frame) {
        std::vector<float> density((size_t)dim * dim * dim, 0.0f);
        const float cz = -1.5f + 0.15f * frame;
        for (uint32_t z = 0; z < dim; ++z)
            for (uint32_t y = 0; y < dim; ++y)
                for (uint32_t x = 0; x < dim; ++x) {
                    float px = ((float)x + .5f) / dim * 2.0f - 1.0f;
                    float py = ((float)y + .5f) / dim * 2.0f - 1.0f;
                    float pz = ((float)z + .5f) / dim * 2.0f - 1.0f;
                    float r2 = px * px + py * py + (pz - cz) * (pz - cz);
                    density[(size_t)x + dim * (y + (size_t)dim * z)] =
                        std::exp(-r2 / 0.15f) * 4.0f;
                }
        const float origin[3] = {-1.0f, -1.0f, -1.0f};
        openvdb::FloatGrid::Ptr grid =
            sage_vbr::grid_from_density(density.data(), dim, origin, 2.0f / dim);
        grid->setName("density");
        const std::string path =
            std::string(workdir) + "/vibrant_test_frame_" + std::to_string(frame) + ".vdb";
        openvdb::io::File file(path);
        openvdb::GridPtrVec grids;
        grids.push_back(grid);
        file.write(grids);
        file.close();
        vdb_paths.push_back(path);
    }
    const std::string vbr = std::string(workdir) + "/vibrant_test_cooked.vbr";
    std::remove(vbr.c_str());
    sage_vbr::CookOptions opt;
    opt.fps = 12.0f;
    std::string error;
    if (!sage_vbr::cook_vdb_files(vdb_paths, vbr, opt, &error)) {
        std::fprintf(stderr, "cook failed: %s\n", error.c_str());
        return 1;
    }
    Fixture fx;
    CHECK(load_file(vbr.c_str(), fx.bytes));
    SageVolumeSource source = {&fx, fx.bytes.size(), memory_read};
    SageVolumePlayer* p = sage_volume_open(nullptr, &source, nullptr);
    CHECK(p && sage_volume_player_backend(p) == SAGE_VOLUME_VIBRANT);
    SageVolumeInfo info;
    sage_volume_info(p, &info);
    CHECK(info.frame_count == 2 && fabsf(info.frames_per_second - 12.0f) < 1e-4f);
    CHECK(sage_volume_seek(p, 0.0, 0) == SAGE_OK);
    const float d0 = max_density_scan(p);
    CHECK(d0 > 0.25f);
    CHECK(sage_volume_seek(p, 1.0 / 12.0, 0) == SAGE_OK);
    const float d1 = max_density_scan(p);
    CHECK(d1 > 0.25f);
    sage_volume_close(p);
    for (const std::string& path : vdb_paths)
        std::remove(path.c_str());
    std::remove(vbr.c_str());
    std::printf("vibrant cook: .vdb -> .vbr (HAAR_Q8) 2 frames, sampled %.2f/%.2f\n", d0, d1);
    return 0;
}
#endif

/* ------------------------------------------------------------------ GPU --- */

struct Scene {
    SageGpuTexture color, depth, out;
    SageGpuRenderPass clear_pass;
};

bool make_scene(SageGpuDevice* gpu, Scene* s) {
    SageGpuTextureDesc td;
    SageGpuRenderPassDesc rp;
    std::memset(s, 0, sizeof(*s));
    std::memset(&td, 0, sizeof(td));
    td.width = kWidth;
    td.height = kHeight;
    td.mip_levels = 1;
    td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (sage_gpu_texture_create(gpu, &td, &s->color) != SAGE_OK ||
        sage_gpu_texture_create(gpu, &td, &s->out) != SAGE_OK)
        return false;
    td.format = SAGE_GPU_FORMAT_D32_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (sage_gpu_texture_create(gpu, &td, &s->depth) != SAGE_OK)
        return false;
    std::memset(&rp, 0, sizeof(rp));
    rp.color_attachment_count = 1;
    rp.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    rp.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
    rp.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
    rp.has_depth_attachment = 1;
    rp.depth_attachment.format = SAGE_GPU_FORMAT_D32_FLOAT;
    rp.depth_attachment.load_op = SAGE_GPU_LOAD_OP_CLEAR;
    rp.depth_attachment.store_op = SAGE_GPU_STORE_OP_STORE;
    return sage_gpu_render_pass_create(gpu, &rp, &s->clear_pass) == SAGE_OK;
}

void destroy_scene(SageGpuDevice* gpu, Scene* s) {
    sage_gpu_texture_destroy(gpu, s->color);
    sage_gpu_texture_destroy(gpu, s->depth);
    sage_gpu_texture_destroy(gpu, s->out);
    sage_gpu_render_pass_destroy(gpu, s->clear_pass);
}

bool clear_scene(SageGpuDevice* gpu, Scene* s, float depth, const float rgb[3]) {
    SageGpuRenderPassBegin rpb;
    std::memset(&rpb, 0, sizeof(rpb));
    rpb.render_pass = s->clear_pass;
    rpb.color_texture_count = 1;
    rpb.color_textures[0] = s->color;
    rpb.depth_texture = s->depth;
    for (int k = 0; k < 3; ++k)
        rpb.color_clears[0].color[k] = rgb[k];
    rpb.color_clears[0].color[3] = 1.0f;
    rpb.depth_clear.depth = depth;
    rpb.width = kWidth;
    rpb.height = kHeight;
    if (sage_gpu_frame_begin(gpu) != SAGE_OK)
        return false;
    if (sage_gpu_cmd_begin_render_pass(gpu, &rpb) != SAGE_OK ||
        sage_gpu_cmd_end_render_pass(gpu) != SAGE_OK) {
        (void)sage_gpu_frame_end(gpu);
        return false;
    }
    return sage_gpu_frame_end(gpu) == SAGE_OK;
}

void make_view(SageFluidRenderView* v) {
    SageMat4 view, proj, vp;
    const float eye[3] = {0, 0, 4}, target[3] = {0, 0, 0}, up[3] = {0, 1, 0};
    sage_mat4_look_at(eye, target, up, &view);
    sage_mat4_perspective(50.0f * (3.14159265f / 180.0f), 1.0f, .15f, 100.0f, 1, 1, &proj);
    sage_mat4_mul(&proj, &view, &vp);
    *v = sage_fluid_render_view_default();
    std::memcpy(v->view_proj, vp.m, sizeof(v->view_proj));
    v->camera_position[2] = 4;
    v->camera_forward[2] = -1;
    v->camera_right[0] = 1;
    v->camera_up[1] = 1;
    v->fov_y_radians = 50.0f * (3.14159265f / 180.0f);
    v->aspect = 1.0f;
    v->near_plane = .15f;
    v->far_plane = 100.0f;
    v->sun_direction[1] = -.8f;
    v->sun_direction[2] = -.5f;
    v->sun_intensity = 3.0f;
    v->width = kWidth;
    v->height = kHeight;
}

uint32_t changed_pixels(const uint8_t* a, const uint8_t* b, int tol) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < kWidth * kHeight; ++i)
        if (std::abs((int)a[4 * i] - (int)b[4 * i]) > tol ||
            std::abs((int)a[4 * i + 1] - (int)b[4 * i + 1]) > tol ||
            std::abs((int)a[4 * i + 2] - (int)b[4 * i + 2]) > tol)
            ++n;
    return n;
}

bool draw_and_read(SageGpuDevice* gpu, SageFluidRender* fr, Scene* s,
                   const SageFluidRenderView* v, uint8_t* px) {
    if (sage_gpu_frame_begin(gpu) != SAGE_OK)
        return false;
    if (sage_fluid_render_draw(fr, s->color, s->depth, s->out, v) != SAGE_OK) {
        (void)sage_gpu_frame_end(gpu);
        return false;
    }
    if (sage_gpu_frame_end(gpu) != SAGE_OK)
        return false;
    return sage_gpu_texture_readback_rgba8(gpu, s->out, px, kWidth * 4) == SAGE_OK;
}

int test_gpu_depth_occlusion(const char* fixture_path) {
    Fixture fx;
    SageVolumePlayer* p = open_fixture(&fx, fixture_path);
    CHECK(p);
    CHECK(sage_volume_seek(p, 0.5, 0) == SAGE_OK);

    SageGpuDeviceConfig gc = sage_gpu_device_config_default();
    gc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    gc.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gc.surface_width = kWidth;
    gc.surface_height = kHeight;
    SageGpuDevice* gpu = sage_gpu_device_create(&gc);
    if (!gpu) {
        sage_volume_close(p);
        std::puts("SKIP: Vulkan ICD unavailable");
        return 77;
    }
    SageFluidRenderConfig rc = sage_fluid_render_config_default();
    rc.color_format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    rc.liquid_layer_scale = 1.0f;
    SageFluidRender* fr = sage_fluid_render_create(gpu, &rc, nullptr);
    CHECK(fr);
    Scene scene;
    CHECK(make_scene(gpu, &scene));
    uint8_t* scene_px = (uint8_t*)std::malloc((size_t)kWidth * kHeight * 4);
    uint8_t* out_px = (uint8_t*)std::malloc((size_t)kWidth * kHeight * 4);
    CHECK(scene_px && out_px);
    SageFluidRenderView view;
    make_view(&view);
    CHECK(sage_fluid_render_set_volume(fr, p, 0) == SAGE_OK);
    const float rgb[3] = {33.0f / 255.0f, 70.0f / 255.0f, 110.0f / 255.0f};

    /* Far depth: the volume is visible over the scene color. */
    CHECK(clear_scene(gpu, &scene, 1.0f, rgb));
    CHECK(sage_gpu_texture_readback_rgba8(gpu, scene.color, scene_px, kWidth * 4) == SAGE_OK);
    CHECK(draw_and_read(gpu, fr, &scene, &view, out_px));
    const uint32_t visible = changed_pixels(scene_px, out_px, 2);
    CHECK(visible > 200);
    SageFluidRenderStats stats;
    sage_fluid_render_get_stats(fr, &stats);
    CHECK(stats.draw_calls == 1);

    /* Deterministic offline export: the same frame replayed after a checkpoint-
     * equivalent seek yields identical pixels (history was reset on the jump). */
    CHECK(sage_volume_seek(p, 0.5, 0) == SAGE_OK);
    CHECK(clear_scene(gpu, &scene, 1.0f, rgb));
    uint8_t* repeat_px = (uint8_t*)std::malloc((size_t)kWidth * kHeight * 4);
    CHECK(repeat_px);
    CHECK(draw_and_read(gpu, fr, &scene, &view, repeat_px));
    CHECK(changed_pixels(out_px, repeat_px, 0) == 0);

    /* Near depth: opaque geometry in front hides the volume completely. */
    CHECK(clear_scene(gpu, &scene, 0.5f, rgb));
    CHECK(sage_gpu_texture_readback_rgba8(gpu, scene.color, scene_px, kWidth * 4) == SAGE_OK);
    CHECK(draw_and_read(gpu, fr, &scene, &view, out_px));
    const uint32_t leaked = changed_pixels(scene_px, out_px, 1);
    CHECK(leaked == 0);

    std::printf("vibrant gpu: %u px volume visible, %u px behind occluder (depth clip + "
                "deterministic replay)\n",
                visible, leaked);
    std::free(repeat_px);
    std::free(scene_px);
    std::free(out_px);
    destroy_scene(gpu, &scene);
    sage_fluid_render_destroy(fr);
    sage_gpu_device_destroy(gpu);
    sage_volume_close(p);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* fixture = argc > 1 ? argv[1] : nullptr;
    const char* workdir = argc > 2 ? argv[2] : ".";
    if (!fixture) {
        std::fprintf(stderr, "usage: sage_vibrant_test FIXTURE.vbr [WORKDIR]\n");
        return 2;
    }
    Fixture probe;
    if (!load_file(fixture, probe.bytes)) {
        std::puts("SKIP: vibrant fixture not built (enable SAGE_ENABLE_VIBRANT + OpenVDB)");
        return 77;
    }
    if (test_cpu_player(fixture))
        return 1;
    if (test_pack_streaming(fixture, workdir))
        return 1;
    if (test_seq_checkpoint_determinism(fixture))
        return 1;
#ifdef SAGE_VIBRANT_HOST_COOK
    if (test_vdb_cook(workdir))
        return 1;
#endif
    const int gpu = test_gpu_depth_occlusion(fixture);
    if (gpu != 0 && gpu != 77)
        return 1;
    if (gpu == 77) {
        std::puts("sage_vibrant_test PASSED (CPU only; Vulkan unavailable)");
        return 0;
    }
    std::puts("sage_vibrant_test PASSED");
    return 0;
}
