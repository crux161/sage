/*
 * SAGE M8.5 Compute RHI, Decoupled Hybrid RT & SVGF Denoiser Test Suite (pure C99).
 *
 * Verifies:
 *   1. Grade 1 Ink parallel compute dispatch (SageGpuInkComputeFn + SSBOs)
 *   2. SAH 32-byte linear BVH + SAGESDF1 coarse distance-field baking &
 *      virtual/physical serialization round-trip
 *   3. Tier 0 CPU Reference hybrid RT (G-Buffer + motion vectors + SSR/SSGI +
 *      miss mask + BVH/SDF bounce) + SVGF spatiotemporal variance reduction
 *   4. RK3588 6 TOPS NPU 8-byte/pixel INT8 feature tensor pack/unpack &
 *      pluggable M13 backend registration (SageRayTracerOps / SageDenoiserOps)
 *   5. Tier 1 Vulkan Compute SW-RT (8x8 Valhall workgroups) + Vulkan Compute
 *      SVGF parity against CPU Reference Oracle (when Vulkan ICD available)
 */
#include "sage/sage_asset.h"
#include "sage/sage_denoise.h"
#include "sage/sage_gpu.h"
#include "sage/sage_jobs.h"
#include "sage/sage_rt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "sage_rt_test FAILED (%s:%d): %s\n",              \
                    __FILE__, __LINE__, msg);                                 \
            return 1;                                                         \
        }                                                                     \
    } while (0)

static void ink_add_compute(uint32_t gx, uint32_t gy, uint32_t gz,
                            void* const* bufs, const uint64_t* sizes, uint32_t count,
                            const void* pc, uint32_t pc_size, const void* ud) {
    (void)gy; (void)gz; (void)sizes; (void)ud;
    if (count < 2u || !bufs[0] || !bufs[1]) return;
    const float* in_a = (const float*)bufs[0];
    float* out_b = (float*)bufs[1];
    float scale = (pc && pc_size >= sizeof(float)) ? *(const float*)pc : 1.0f;
    out_b[gx] = in_a[gx] * scale + 3.0f;
}

static int test_ink_compute_rhi(void) {
    SageJobPoolConfig jcfg = { 2u };
    SageJobPool* jobs = sage_jobs_create(&jcfg);
    SageGpuDeviceConfig cfg = sage_gpu_device_config_default();
    cfg.preferred_backend = SAGE_GPU_BACKEND_INK;
    cfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    cfg.job_pool = jobs;
    SageGpuDevice* gpu = sage_gpu_device_create(&cfg);
    CHECK(gpu != NULL, "create ink gpu");

    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    CHECK(info.has_compute == 1, "ink reports compute support");

    float src[64], dst[64];
    for (int i = 0; i < 64; ++i) { src[i] = (float)i; dst[i] = 0.0f; }

    SageGpuBufferDesc bdesc;
    memset(&bdesc, 0, sizeof(bdesc));
    bdesc.size_bytes = sizeof(src);
    bdesc.usage = SAGE_GPU_BUFFER_STORAGE;
    bdesc.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    bdesc.initial_data = src;
    SageGpuBuffer b_in = 0u, b_out = 0u;
    CHECK(sage_gpu_buffer_create(gpu, &bdesc, &b_in) == SAGE_OK, "create input ssbo");
    bdesc.initial_data = NULL;
    CHECK(sage_gpu_buffer_create(gpu, &bdesc, &b_out) == SAGE_OK, "create output ssbo");

    SageGpuShaderDesc sdesc;
    memset(&sdesc, 0, sizeof(sdesc));
    sdesc.stage = SAGE_GPU_STAGE_COMPUTE;
    sdesc.ink_compute_fn = ink_add_compute;
    SageGpuShader cs = 0u;
    CHECK(sage_gpu_shader_create(gpu, &sdesc, &cs) == SAGE_OK, "create ink compute shader");

    SageGpuComputePipelineDesc pdesc;
    memset(&pdesc, 0, sizeof(pdesc));
    pdesc.compute_shader = cs;
    pdesc.push_constant_size = sizeof(float);
    pdesc.storage_buffer_count = 2u;
    SageGpuPipeline pipe = 0u;
    CHECK(sage_gpu_compute_pipeline_create(gpu, &pdesc, &pipe) == SAGE_OK, "create ink compute pipe");

    float scale = 2.5f;
    CHECK(sage_gpu_frame_begin(gpu) == SAGE_OK, "frame begin");
    CHECK(sage_gpu_cmd_bind_pipeline(gpu, pipe) == SAGE_OK, "bind pipe");
    CHECK(sage_gpu_cmd_bind_storage_buffer(gpu, 0u, b_in) == SAGE_OK, "bind ssbo 0");
    CHECK(sage_gpu_cmd_bind_storage_buffer(gpu, 1u, b_out) == SAGE_OK, "bind ssbo 1");
    CHECK(sage_gpu_cmd_push_constants(gpu, &scale, sizeof(scale)) == SAGE_OK, "push scale");
    CHECK(sage_gpu_cmd_dispatch(gpu, 64u, 1u, 1u) == SAGE_OK, "dispatch ink compute");
    CHECK(sage_gpu_cmd_memory_barrier(gpu) == SAGE_OK, "memory barrier");
    CHECK(sage_gpu_frame_end(gpu) == SAGE_OK, "frame end");

    CHECK(sage_gpu_buffer_readback(gpu, b_out, 0u, dst, sizeof(dst)) == SAGE_OK, "readback");
    for (int i = 0; i < 64; ++i) {
        CHECK(fabsf(dst[i] - ((float)i * 2.5f + 3.0f)) < 1e-4f, "ink compute output exact");
    }

    sage_gpu_pipeline_destroy(gpu, pipe);
    sage_gpu_shader_destroy(gpu, cs);
    sage_gpu_buffer_destroy(gpu, b_in);
    sage_gpu_buffer_destroy(gpu, b_out);
    sage_gpu_device_destroy(gpu);
    sage_jobs_destroy(jobs);
    return 0;
}

static SageRtScene* build_test_scene(void) {
    SageRtScene* sc = sage_rt_scene_create(32u, NULL);
    if (!sc) return NULL;
    float fmin[3] = { -12.0f, -0.5f, -12.0f }, fmax[3] = { 12.0f, 0.0f, 12.0f };
    float falb[3] = { 0.42f, 0.44f, 0.48f };
    sage_rt_scene_add_box(sc, fmin, fmax, falb, 0.18f, 0.25f, NULL);

    /* Glossy chrome sphere at center */
    float sc1[3] = { 0.0f, 1.15f, -3.5f }, salb1[3] = { 0.85f, 0.88f, 0.92f };
    sage_rt_scene_add_sphere(sc, sc1, 1.15f, salb1, 0.08f, 0.92f, NULL);

    /* Matte warm terracotta box on the left */
    float bmin[3] = { -3.0f, 0.0f, -4.5f }, bmax[3] = { -1.5f, 2.2f, -3.0f };
    float balb[3] = { 0.82f, 0.34f, 0.20f };
    sage_rt_scene_add_box(sc, bmin, bmax, balb, 0.85f, 0.0f, NULL);

    /* Emissive warm beacon sphere on the right */
    float sc2[3] = { 2.2f, 1.0f, -3.2f }, salb2[3] = { 0.98f, 0.72f, 0.22f }, em2[3] = { 2.4f, 1.2f, 0.3f };
    sage_rt_scene_add_sphere(sc, sc2, 0.65f, salb2, 0.25f, 0.1f, em2);

    /* Triangle back wall */
    float t0[3] = { -4.0f, 0.0f, -6.5f }, t1[3] = { 4.0f, 0.0f, -6.5f }, t2[3] = { 0.0f, 4.5f, -6.5f };
    float talb[3] = { 0.22f, 0.56f, 0.78f };
    sage_rt_scene_add_triangle(sc, t0, t1, t2, talb, 0.55f, 0.0f);

    if (sage_rt_scene_build(sc) != SAGE_OK) { sage_rt_scene_destroy(sc); return NULL; }
    float smin[3] = { -6.0f, -1.0f, -8.0f }, smax[3] = { 6.0f, 5.0f, 4.0f };
    if (sage_rt_scene_bake_sdf(sc, smin, smax, 24u, 12u, 24u) != SAGE_OK) {
        sage_rt_scene_destroy(sc); return NULL;
    }
    return sc;
}

static SageRtFrameParams make_test_params(uint32_t frame_idx) {
    SageRtFrameParams p;
    memset(&p, 0, sizeof(p));
    p.cam_pos[0] = 0.0f; p.cam_pos[1] = 1.6f; p.cam_pos[2] = 2.6f;
    p.cam_forward[2] = -1.0f;
    p.cam_right[0] = 1.0f;
    p.cam_up[1] = 1.0f;
    p.fov_y_rad = 0.95f;
    p.prev_view_proj[0] = 1.0f; p.prev_view_proj[5] = 1.0f;
    p.prev_view_proj[10] = 1.0f; p.prev_view_proj[15] = 1.0f;
    p.sun_dir[0] = 0.45f; p.sun_dir[1] = 0.78f; p.sun_dir[2] = 0.42f;
    float sl = sqrtf(p.sun_dir[0]*p.sun_dir[0] + p.sun_dir[1]*p.sun_dir[1] + p.sun_dir[2]*p.sun_dir[2]);
    for (int k = 0; k < 3; ++k) p.sun_dir[k] /= sl;
    p.sun_color[0] = 1.35f; p.sun_color[1] = 1.25f; p.sun_color[2] = 1.08f;
    p.sky_zenith[0] = 0.22f; p.sky_zenith[1] = 0.46f; p.sky_zenith[2] = 0.88f;
    p.sky_horizon[0] = 0.72f; p.sky_horizon[1] = 0.82f; p.sky_horizon[2] = 0.92f;
    p.frame_index = frame_idx;
    p.enable_ssr = 1;
    p.enable_sdf_gi = 1;
    p.sparse_quarter = 1;
    return p;
}

static int test_bvh_sdf_and_cpu_hybrid_svgf(void) {
    SageRtScene* sc = build_test_scene();
    CHECK(sc != NULL, "build test scene");
    CHECK(sizeof(SageRtBvhNode) == 32u, "SageRtBvhNode is 32 bytes (Mali-G610 L2 aligned)");
    CHECK(sage_rt_scene_primitive_count(sc) == 5u, "5 primitives");
    CHECK(sage_rt_scene_bvh_node_count(sc) >= 3u, "BVH built");

    /* Direct BVH raycast hits center chrome sphere */
    float ro[3] = { 0.0f, 1.15f, 2.0f }, rd[3] = { 0.0f, 0.0f, -1.0f };
    SageRtHit hit;
    CHECK(sage_rt_scene_trace_ray(sc, ro, rd, 0.01f, 50.0f, &hit) == 1, "ray hits center sphere");
    CHECK(fabsf(hit.t - 4.35f) < 0.05f, "sphere intersection distance exact");

    /* SAGESDF1 distance query & virtual/physical serialization round-trip */
    const SageRtSdfBrick* sdf = sage_rt_scene_sdf(sc);
    CHECK(sdf != NULL, "SDF baked");
    float inside_pt[3] = { 0.0f, 1.15f, -3.5f };
    float air_pt[3] = { 0.0f, 3.8f, 1.0f };
    CHECK(sage_rt_sdf_sample(sdf, inside_pt) < 0.0f, "SDF negative inside sphere");
    CHECK(sage_rt_sdf_sample(sdf, air_pt) > 0.5f, "SDF positive in open air");

    uint8_t *vb = NULL, *pb = NULL;
    size_t vs = 0u, ps = 0u;
    CHECK(sage_rt_sdf_serialize(sdf, NULL, &vb, &vs, &pb, &ps) == SAGE_OK, "serialize SAGESDF1");
    SageRtSdfBrick sdf2;
    CHECK(sage_rt_sdf_deserialize(vb, vs, pb, ps, NULL, &sdf2) == SAGE_OK, "deserialize SAGESDF1");
    CHECK(fabsf(sage_rt_sdf_sample(&sdf2, air_pt) - sage_rt_sdf_sample(sdf, air_pt)) < 1e-5f,
          "SAGESDF1 round-trip exact");
    sage_rt_sdf_destroy(&sdf2);
    sage_free(NULL, vb);
    sage_free(NULL, pb);

    /* Tier 0 CPU Reference Hybrid RT + SVGF Denoiser */
    SageJobPoolConfig jcfg = { 2u };
    SageJobPool* jobs = sage_jobs_create(&jcfg);
    const uint32_t W = 96u, H = 54u;
    SageRtConfig rcfg = sage_rt_config_default();
    rcfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    rcfg.width = W; rcfg.height = H; rcfg.job_pool = jobs;
    SageRayTracer* rt = sage_rt_create(&rcfg, NULL);
    CHECK(rt != NULL, "create CPU_REF ray tracer");

    SageDenoiserConfig dcfg = sage_denoise_config_default();
    dcfg.preferred_backend = SAGE_DENOISER_SVGF_CPU;
    dcfg.width = W; dcfg.height = H; dcfg.job_pool = jobs;
    SageDenoiser* dn = sage_denoise_create(&dcfg, NULL);
    CHECK(dn != NULL, "create SVGF_CPU denoiser");

    SageRtFrameBuffers bufs;
    CHECK(sage_rt_buffers_alloc(W, H, NULL, &bufs) == SAGE_OK, "alloc rt buffers");
    float* denoised = (float*)sage_calloc(NULL, (size_t)W * H * 4u, sizeof(float));
    CHECK(denoised != NULL, "alloc denoised");

    SageRtStats rstats;
    SageDenoiserStats dstats;
    for (uint32_t f = 0u; f < 4u; ++f) {
        SageRtFrameParams fp = make_test_params(f);
        CHECK(sage_rt_trace_frame(rt, sc, &fp, &bufs) == SAGE_OK, "trace CPU hybrid frame");
        CHECK(sage_denoise_run(dn, &bufs, denoised) == SAGE_OK, "denoise CPU SVGF frame");
    }
    sage_rt_get_stats(rt, &rstats);
    sage_denoise_get_stats(dn, &dstats);
    CHECK(rstats.active_backend == SAGE_RT_BACKEND_CPU_REF, "CPU_REF active");
    CHECK(rstats.ssr_hit_pixels > 0u && rstats.rt_traced_pixels > 0u,
          "hybrid pipeline records both SSR hits and RT miss-mask rays");
    CHECK(dstats.output_variance < dstats.input_variance,
          "SVGF measurably reduces spatial noise variance");

    /* RK3588 NPU 8-byte/pixel INT8 feature tensor pack/unpack sanity */
    int8_t* npu_in = (int8_t*)sage_calloc(NULL, (size_t)W * H * 8u, 1u);
    int8_t* npu_rgb = (int8_t*)sage_calloc(NULL, (size_t)W * H * 3u, 1u);
    float* npu_out = (float*)sage_calloc(NULL, (size_t)W * H * 4u, sizeof(float));
    sage_denoise_pack_npu_tensor_i8(&bufs, npu_in);
    for (size_t i = 0u; i < (size_t)W * H; ++i) {
        npu_rgb[i * 3u + 0u] = npu_in[i * 8u + 0u];
        npu_rgb[i * 3u + 1u] = npu_in[i * 8u + 1u];
        npu_rgb[i * 3u + 2u] = npu_in[i * 8u + 2u];
    }
    sage_denoise_unpack_npu_rgb_i8(npu_rgb, W, H, npu_out);
    CHECK(npu_out[0] > 0.0f && npu_out[3] == 1.0f, "NPU INT8 tensor pack/unpack valid");

    sage_free(NULL, npu_in);
    sage_free(NULL, npu_rgb);
    sage_free(NULL, npu_out);
    sage_free(NULL, denoised);
    sage_rt_buffers_free(&bufs, NULL);
    sage_denoise_destroy(dn);
    sage_rt_destroy(rt);
    sage_jobs_destroy(jobs);
    sage_rt_scene_destroy(sc);
    return 0;
}

static int test_vk_compute_rt_and_svgf_parity(const char* pack_dir, const char* pack_file) {
    if (!pack_dir || !pack_file) return 0;

    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
    if (!gpu) {
        printf("sage_rt_test: Vulkan ICD unavailable on this host; skipping Vulkan Compute RT parity\n");
        return 0;
    }

    SageVfs* vfs = sage_vfs_stdio_create(pack_dir, NULL);
    CHECK(vfs != NULL, "stdio vfs");
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&acfg, NULL);
    CHECK(mgr && sage_asset_mount_pack(mgr, vfs, pack_file) == SAGE_OK, "mount demo.sagepack");

    SageAssetHandle h_rt = 0u, h_sv = 0u;
    SageShaderAssetView v_rt, v_sv;
    CHECK(sage_asset_load(mgr, "shaders/rt_trace", SAGE_ASSET_SHADER, &h_rt) == SAGE_OK &&
          sage_asset_get_shader(mgr, h_rt, &v_rt) == SAGE_OK, "load shaders/rt_trace");
    CHECK(sage_asset_load(mgr, "shaders/rt_svgf", SAGE_ASSET_SHADER, &h_sv) == SAGE_OK &&
          sage_asset_get_shader(mgr, h_sv, &v_sv) == SAGE_OK, "load shaders/rt_svgf");

    SageRtScene* sc = build_test_scene();
    CHECK(sc != NULL, "build scene");
    const uint32_t W = 96u, H = 54u;

    /* Run both Vulkan Compute SW-RT and CPU Reference Oracle with identical params (no SSR for direct parity) */
    SageRtConfig vcfg = sage_rt_config_default();
    vcfg.preferred_backend = SAGE_RT_BACKEND_VK_COMPUTE;
    vcfg.width = W; vcfg.height = H; vcfg.gpu = gpu; vcfg.compute_shader = &v_rt;
    SageRayTracer* vk_rt = sage_rt_create(&vcfg, NULL);
    CHECK(vk_rt != NULL, "create VK_COMPUTE ray tracer");
    CHECK(sage_rt_upload_scene(vk_rt, sc) == SAGE_OK, "upload BVH+SDF SSBOs");

    SageRtConfig ccfg = sage_rt_config_default();
    ccfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    ccfg.width = W; ccfg.height = H;
    SageRayTracer* cpu_rt = sage_rt_create(&ccfg, NULL);
    CHECK(cpu_rt != NULL, "create CPU_REF oracle");

    SageDenoiserConfig vdcfg = sage_denoise_config_default();
    vdcfg.preferred_backend = SAGE_DENOISER_SVGF_VK_COMP;
    vdcfg.width = W; vdcfg.height = H; vdcfg.gpu = gpu; vdcfg.compute_shader = &v_sv;
    SageDenoiser* vk_dn = sage_denoise_create(&vdcfg, NULL);
    CHECK(vk_dn != NULL, "create SVGF_VK_COMP denoiser");

    SageRtFrameBuffers b_vk, b_cpu;
    CHECK(sage_rt_buffers_alloc(W, H, NULL, &b_vk) == SAGE_OK, "alloc vk bufs");
    CHECK(sage_rt_buffers_alloc(W, H, NULL, &b_cpu) == SAGE_OK, "alloc cpu bufs");
    float* vk_den = (float*)sage_calloc(NULL, (size_t)W * H * 4u, sizeof(float));

    SageRtFrameParams fp = make_test_params(0u);
    fp.enable_ssr = 0; /* Compare pure BVH + SDF + sun/sky shading directly */
    fp.sparse_quarter = 0;

    CHECK(sage_rt_trace_frame(vk_rt, sc, &fp, &b_vk) == SAGE_OK, "trace VK_COMPUTE");
    CHECK(sage_rt_trace_frame(cpu_rt, sc, &fp, &b_cpu) == SAGE_OK, "trace CPU_REF");

    double mae = 0.0;
    size_t n = (size_t)W * H;
    for (size_t i = 0u; i < n; ++i) {
        for (int k = 0; k < 3; ++k) {
            mae += fabs((double)b_vk.noisy_radiance_rgba[i*4u+k] - (double)b_cpu.noisy_radiance_rgba[i*4u+k]);
        }
    }
    mae /= (double)(n * 3u);
    CHECK(mae < 0.04, "Vulkan Compute SW-RT matches CPU Reference BVH/SDF oracle closely");

    /* Run sparse noisy frame + 2 frames of Vulkan Compute SVGF */
    fp.sparse_quarter = 1;
    for (uint32_t f = 0u; f < 2u; ++f) {
        fp.frame_index = f;
        CHECK(sage_rt_trace_frame(vk_rt, sc, &fp, &b_vk) == SAGE_OK, "trace sparse VK_COMPUTE");
        CHECK(sage_denoise_run(vk_dn, &b_vk, vk_den) == SAGE_OK, "run VK_COMPUTE SVGF");
    }
    SageRtStats rstats;
    SageDenoiserStats dstats;
    sage_rt_get_stats(vk_rt, &rstats);
    sage_denoise_get_stats(vk_dn, &dstats);
    CHECK(dstats.active_backend == SAGE_DENOISER_SVGF_VK_COMP, "SVGF_VK_COMP active");
    CHECK(dstats.output_variance < dstats.input_variance, "Vulkan Compute SVGF reduces noise variance");
    CHECK(rstats.gpu_bytes_used + dstats.gpu_bytes_used < 8u * 1024u * 1024u,
          "RT + SVGF GPU memory stays tiny (well within 96-128 MiB KUMO budget)");

    printf("sage_rt_test (Vulkan Compute SW-RT + SVGF): MAE=%.4f vs CPU oracle, "
           "var %.4f -> %.4f, RT+SVGF VRAM=%.2f MiB\n",
           mae, dstats.input_variance, dstats.output_variance,
           (double)(rstats.gpu_bytes_used + dstats.gpu_bytes_used) / (1024.0 * 1024.0));

    sage_free(NULL, vk_den);
    sage_rt_buffers_free(&b_vk, NULL);
    sage_rt_buffers_free(&b_cpu, NULL);
    sage_denoise_destroy(vk_dn);
    sage_rt_destroy(cpu_rt);
    sage_rt_destroy(vk_rt);
    sage_rt_scene_destroy(sc);
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);
    sage_gpu_device_destroy(gpu);
    return 0;
}

int main(int argc, char** argv) {
    const char* pack_dir = (argc >= 3) ? argv[1] : NULL;
    const char* pack_file = (argc >= 3) ? argv[2] : NULL;
    if (test_ink_compute_rhi() != 0) return 1;
    if (test_bvh_sdf_and_cpu_hybrid_svgf() != 0) return 1;
    if (test_vk_compute_rt_and_svgf_parity(pack_dir, pack_file) != 0) return 1;
    printf("sage_rt_test: all checks passed\n");
    return 0;
}
