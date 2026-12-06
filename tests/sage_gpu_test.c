/*
 * M2 unit & cross-tier parity tests for sage_gpu (Ink, Vulkan 1.2, GL 3.3/GLES 3.1).
 *
 * Verifies:
 *   1. C99 RHI lifecycle, 128 MiB session memory budget enforcement, buffers,
 *      textures (RGBA8, RGBA16F, depth, transient), samplers, multi-subpass passes.
 *   2. Vulkan 1.2 compute shader dispatch (SPIR-V storage buffers + push constants).
 *   3. 1-LSB pixel-diff golden parity across CPU Ink, Vulkan 1.2 (offscreen),
 *      and OpenGL 3.3 Core (hidden SDL3 GL context when built with SDL3).
 */
#include "sage/sage_gpu.h"
#include "sage/sage_platform.h"
#include "sage/sage_pong_shaders.h"

#ifdef SAGE_TEST_WITH_SDL3_GL
#include "sage/sage_platform_sdl3.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static void build_reference_pong_scene(SagePongPush* out_pc, int32_t w, int32_t h) {
    SageWorld* world = sage_ecs_world_create(NULL);
    SageEntity paddle = sage_ecs_entity_create(world);
    SageEntity ball = sage_ecs_entity_create(world);
    SageEntity walls[4];
    SageTransform t;
    SageRenderBinding b;
    const float wall_x[4] = { -7.8f, 7.8f, 0.0f, 0.0f };
    const float wall_y[4] = { 0.0f, 0.0f, -4.3f, 4.3f };
    const float wall_hx[4] = { 0.2f, 0.2f, 7.6f, 7.6f };
    const float wall_hy[4] = { 4.5f, 4.5f, 0.2f, 0.2f };
    int i;

    sage_transform_identity(&t);
    t.position_m[0] = -6.5f;
    t.position_m[1] = 0.8f;
    t.scale[0] = 0.38f;
    t.scale[1] = 1.8f;
    b.shader_id = 1u; b.material_id = 1u; b.flags = 0u;
    sage_ecs_transform_set(world, paddle, &t);
    sage_ecs_render_binding_set(world, paddle, &b);

    sage_transform_identity(&t);
    t.position_m[0] = 1.4f;
    t.position_m[1] = -0.7f;
    t.scale[0] = 0.72f;
    t.scale[1] = 0.72f;
    b.shader_id = 2u; b.material_id = 2u; b.flags = 0u;
    sage_ecs_transform_set(world, ball, &t);
    sage_ecs_render_binding_set(world, ball, &b);

    for (i = 0; i < 4; ++i) {
        walls[i] = sage_ecs_entity_create(world);
        sage_transform_identity(&t);
        t.position_m[0] = wall_x[i];
        t.position_m[1] = wall_y[i];
        t.scale[0] = wall_hx[i] * 2.0f;
        t.scale[1] = wall_hy[i] * 2.0f;
        b.shader_id = 1u; b.material_id = 3u; b.flags = 0u;
        sage_ecs_transform_set(world, walls[i], &t);
        sage_ecs_render_binding_set(world, walls[i], &b);
    }

    sage_pong_pack_scene(world, (float)w, (float)h, 1.25f, 0, out_pc);
    sage_ecs_world_destroy(world);
}

static int render_pong_offscreen(SageGpuDevice* dev,
                                 const SagePongPush* pc,
                                 int32_t w,
                                 int32_t h,
                                 uint8_t* out_rgba) {
    SageGpuTextureDesc tdesc;
    SageGpuTexture color_tex = SAGE_GPU_INVALID_HANDLE;
    SageGpuShaderDesc vs_desc, fs_desc;
    SageGpuShader vs = SAGE_GPU_INVALID_HANDLE;
    SageGpuShader fs = SAGE_GPU_INVALID_HANDLE;
    SageGpuRenderPassDesc rp_desc;
    SageGpuRenderPass rp = SAGE_GPU_INVALID_HANDLE;
    SageGpuGraphicsPipelineDesc p_desc;
    SageGpuPipeline pipe = SAGE_GPU_INVALID_HANDLE;
    SageGpuRenderPassBegin rpb;
    int ok = 1;

    memset(&tdesc, 0, sizeof(tdesc));
    tdesc.width = (uint32_t)w;
    tdesc.height = (uint32_t)h;
    tdesc.mip_levels = 1u;
    tdesc.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    tdesc.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_TRANSFER_SRC;
    if (sage_gpu_texture_create(dev, &tdesc, &color_tex) != SAGE_OK) return 0;

    memset(&vs_desc, 0, sizeof(vs_desc));
    vs_desc.stage = SAGE_GPU_STAGE_VERTEX;
    vs_desc.spirv_words = kSageKumoPongVertSpv;
    vs_desc.spirv_word_count = sizeof(kSageKumoPongVertSpv) / sizeof(uint32_t);
    vs_desc.glsl330_source = kSagePongVertGlsl330;
    vs_desc.essl310_source = kSagePongVertEssl310;

    memset(&fs_desc, 0, sizeof(fs_desc));
    fs_desc.stage = SAGE_GPU_STAGE_FRAGMENT;
    fs_desc.spirv_words = kSageKumoPongFragSpv;
    fs_desc.spirv_word_count = sizeof(kSageKumoPongFragSpv) / sizeof(uint32_t);
    fs_desc.glsl330_source = kSagePongFragGlsl330;
    fs_desc.essl310_source = kSagePongFragEssl310;
    fs_desc.ink_fragment_fn = sage_pong_ink_fragment;

    memset(&rp_desc, 0, sizeof(rp_desc));
    rp_desc.color_attachment_count = 1u;
    rp_desc.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    rp_desc.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
    rp_desc.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;

    if (sage_gpu_shader_create(dev, &vs_desc, &vs) != SAGE_OK ||
        sage_gpu_shader_create(dev, &fs_desc, &fs) != SAGE_OK ||
        sage_gpu_render_pass_create(dev, &rp_desc, &rp) != SAGE_OK) {
        ok = 0;
        goto cleanup;
    }

    memset(&p_desc, 0, sizeof(p_desc));
    p_desc.vertex_shader = vs;
    p_desc.fragment_shader = fs;
    p_desc.render_pass = rp;
    p_desc.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
    p_desc.cull_mode = SAGE_GPU_CULL_NONE;
    p_desc.push_constant_size = sizeof(SagePongPush);
    if (sage_gpu_graphics_pipeline_create(dev, &p_desc, &pipe) != SAGE_OK) {
        ok = 0;
        goto cleanup;
    }

    memset(&rpb, 0, sizeof(rpb));
    rpb.render_pass = rp;
    rpb.use_swapchain = 0;
    rpb.color_texture_count = 1u;
    rpb.color_textures[0] = color_tex;
    rpb.color_clears[0].color[3] = 1.0f;
    rpb.width = w;
    rpb.height = h;

    if (sage_gpu_frame_begin(dev) != SAGE_OK ||
        sage_gpu_cmd_begin_render_pass(dev, &rpb) != SAGE_OK ||
        sage_gpu_cmd_bind_pipeline(dev, pipe) != SAGE_OK ||
        sage_gpu_cmd_push_constants(dev, pc, sizeof(*pc)) != SAGE_OK ||
        sage_gpu_cmd_draw(dev, 3u, 1u, 0u, 0u) != SAGE_OK ||
        sage_gpu_cmd_end_render_pass(dev) != SAGE_OK ||
        sage_gpu_frame_end(dev) != SAGE_OK ||
        sage_gpu_texture_readback_rgba8(dev, color_tex, out_rgba, w * 4) != SAGE_OK) {
        ok = 0;
    }

cleanup:
    sage_gpu_pipeline_destroy(dev, pipe);
    sage_gpu_render_pass_destroy(dev, rp);
    sage_gpu_shader_destroy(dev, fs);
    sage_gpu_shader_destroy(dev, vs);
    sage_gpu_texture_destroy(dev, color_tex);
    return ok;
}

static int max_channel_diff(const uint8_t* a, const uint8_t* b, size_t byte_count, int* out_diff_pixels) {
    size_t i;
    int max_d = 0;
    int diff_px = 0;
    for (i = 0u; i < byte_count; i += 4u) {
        int px_d = 0;
        size_t c;
        for (c = 0u; c < 4u; ++c) {
            int d = (int)a[i + c] - (int)b[i + c];
            if (d < 0) d = -d;
            if (d > px_d) px_d = d;
        }
        if (px_d > max_d) max_d = px_d;
        if (px_d > 1) diff_px++;
    }
    if (out_diff_pixels) *out_diff_pixels = diff_px;
    return max_d;
}

static void test_ink_rhi_and_budget(const SagePongPush* pc,
                                    int32_t w,
                                    int32_t h,
                                    uint8_t* out_ink_golden) {
    SageGpuDeviceConfig cfg = sage_gpu_device_config_default();
    SageGpuDevice* dev;
    SageGpuInfo info;
    SageGpuBufferDesc bdesc;
    SageGpuBuffer buf = SAGE_GPU_INVALID_HANDLE;
    SageGpuBuffer over = SAGE_GPU_INVALID_HANDLE;
    uint32_t data_in[4] = { 10u, 20u, 30u, 40u };
    uint32_t data_out[4] = { 0u };
    SageJobPoolConfig jcfg = { 2u };
    SageJobPool* pool = sage_jobs_create(&jcfg);

    cfg.preferred_backend = SAGE_GPU_BACKEND_INK;
    cfg.memory_budget_bytes = 512u * 1024u;
    cfg.job_pool = pool;
    dev = sage_gpu_device_create(&cfg);
    CHECK(dev != NULL);
    if (!dev) { sage_jobs_destroy(pool); return; }

    sage_gpu_device_info(dev, &info);
    CHECK(info.backend == SAGE_GPU_BACKEND_INK);
    CHECK(info.memory_budget_bytes == 512u * 1024u);

    memset(&bdesc, 0, sizeof(bdesc));
    bdesc.size_bytes = sizeof(data_in);
    bdesc.usage = SAGE_GPU_BUFFER_STORAGE;
    bdesc.initial_data = data_in;
    CHECK(sage_gpu_buffer_create(dev, &bdesc, &buf) == SAGE_OK);
    CHECK(sage_gpu_buffer_readback(dev, buf, 0u, data_out, sizeof(data_out)) == SAGE_OK);
    CHECK(memcmp(data_in, data_out, sizeof(data_in)) == 0);
    sage_gpu_buffer_destroy(dev, buf);

    /* Enforce memory budget ceiling. */
    bdesc.size_bytes = 1024u * 1024u;
    bdesc.initial_data = NULL;
    CHECK(sage_gpu_buffer_create(dev, &bdesc, &over) == SAGE_ERR_LIMIT);

    CHECK(render_pong_offscreen(dev, pc, w, h, out_ink_golden) == 1);

    /* Sanity: ball orange pixel should exist somewhere in the golden image. */
    {
        int found_orange = 0;
        int found_cyan = 0;
        size_t i;
        for (i = 0u; i < (size_t)w * (size_t)h * 4u; i += 4u) {
            if (out_ink_golden[i] >= 230u && out_ink_golden[i + 1u] >= 80u && out_ink_golden[i + 2u] <= 42u)
                found_orange = 1;
            if (out_ink_golden[i] <= 40u && out_ink_golden[i + 1u] >= 130u && out_ink_golden[i + 2u] >= 160u)
                found_cyan = 1;
        }
        CHECK(found_orange == 1);
        CHECK(found_cyan == 1);
    }

    sage_gpu_device_destroy(dev);
    sage_jobs_destroy(pool);
}

static void test_vulkan_rhi_compute_and_parity(const SagePongPush* pc,
                                               int32_t w,
                                               int32_t h,
                                               const uint8_t* ink_golden) {
    SageGpuDeviceConfig cfg = sage_gpu_device_config_default();
    SageGpuDevice* dev;
    SageGpuInfo info;
    uint8_t* vk_rgba = NULL;
    SageGpuBuffer over = SAGE_GPU_INVALID_HANDLE;
    SageGpuBufferDesc bdesc;

    cfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    cfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    cfg.memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
    dev = sage_gpu_device_create(&cfg);
    if (!dev) {
        printf("sage_gpu_test: Vulkan ICD unavailable on this host; skipping Vulkan tests\n");
        return;
    }

    sage_gpu_device_info(dev, &info);
    printf("sage_gpu_test: Vulkan device = %s (%s, compute=%d, astc=%d)\n",
           info.device_name, info.api_version, info.has_compute, info.has_astc);
    CHECK(info.backend == SAGE_GPU_BACKEND_VULKAN);
    CHECK(info.memory_budget_bytes == SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES);

    /* Enforce 128 MiB session memory budget. */
    memset(&bdesc, 0, sizeof(bdesc));
    bdesc.size_bytes = 200u * 1024u * 1024u;
    bdesc.usage = SAGE_GPU_BUFFER_STORAGE;
    CHECK(sage_gpu_buffer_create(dev, &bdesc, &over) == SAGE_ERR_LIMIT);

    /* Verify RGBA16F + depth + transient textures & multi-subpass render pass. */
    {
        SageGpuTextureDesc td;
        SageGpuTexture hdr = SAGE_GPU_INVALID_HANDLE;
        SageGpuTexture depth = SAGE_GPU_INVALID_HANDLE;
        SageGpuTexture trans = SAGE_GPU_INVALID_HANDLE;
        SageGpuSamplerDesc sd;
        SageGpuSampler samp = SAGE_GPU_INVALID_HANDLE;
        SageGpuRenderPassDesc rpd;
        SageGpuRenderPass multi_rp = SAGE_GPU_INVALID_HANDLE;

        memset(&td, 0, sizeof(td));
        td.width = 64u; td.height = 64u; td.mip_levels = 1u;
        td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
        CHECK(sage_gpu_texture_create(dev, &td, &hdr) == SAGE_OK);

        td.format = SAGE_GPU_FORMAT_D32_FLOAT;
        td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_TRANSIENT;
        CHECK(sage_gpu_texture_create(dev, &td, &depth) == SAGE_OK);

        td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_TRANSIENT;
        CHECK(sage_gpu_texture_create(dev, &td, &trans) == SAGE_OK);

        memset(&sd, 0, sizeof(sd));
        sd.min_filter = SAGE_GPU_FILTER_LINEAR;
        sd.mag_filter = SAGE_GPU_FILTER_LINEAR;
        CHECK(sage_gpu_sampler_create(dev, &sd, &samp) == SAGE_OK);

        memset(&rpd, 0, sizeof(rpd));
        rpd.color_attachment_count = 2u;
        rpd.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA8_UNORM;
        rpd.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
        rpd.color_attachments[0].store_op = SAGE_GPU_STORE_OP_DONT_CARE;
        rpd.color_attachments[0].is_transient = 1;
        rpd.color_attachments[1].format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        rpd.color_attachments[1].load_op = SAGE_GPU_LOAD_OP_CLEAR;
        rpd.color_attachments[1].store_op = SAGE_GPU_STORE_OP_STORE;
        rpd.has_depth_attachment = 1;
        rpd.depth_attachment.format = SAGE_GPU_FORMAT_D32_FLOAT;
        rpd.depth_attachment.load_op = SAGE_GPU_LOAD_OP_CLEAR;
        rpd.depth_attachment.store_op = SAGE_GPU_STORE_OP_DONT_CARE;
        rpd.subpass_count = 2u;
        rpd.subpasses[0].color_attachment_count = 1u;
        rpd.subpasses[0].color_attachments[0] = 0u;
        rpd.subpasses[0].has_depth_attachment = 1;
        rpd.subpasses[1].input_attachment_count = 1u;
        rpd.subpasses[1].input_attachments[0] = 0u;
        rpd.subpasses[1].color_attachment_count = 1u;
        rpd.subpasses[1].color_attachments[0] = 1u;
        CHECK(sage_gpu_render_pass_create(dev, &rpd, &multi_rp) == SAGE_OK);

        sage_gpu_render_pass_destroy(dev, multi_rp);
        sage_gpu_sampler_destroy(dev, samp);
        sage_gpu_texture_destroy(dev, trans);
        sage_gpu_texture_destroy(dev, depth);
        sage_gpu_texture_destroy(dev, hdr);
    }

    /* Verify GPU compute dispatch. */
    if (info.has_compute) {
        enum { N = 64 };
        uint32_t src_vals[N];
        uint32_t dst_vals[N];
        uint32_t push[2] = { N, 7u };
        SageGpuBuffer in_buf = SAGE_GPU_INVALID_HANDLE;
        SageGpuBuffer out_buf = SAGE_GPU_INVALID_HANDLE;
        SageGpuShaderDesc csd;
        SageGpuShader cs = SAGE_GPU_INVALID_HANDLE;
        SageGpuComputePipelineDesc cpd;
        SageGpuPipeline cp = SAGE_GPU_INVALID_HANDLE;
        uint32_t i;

        for (i = 0u; i < N; ++i) {
            src_vals[i] = i * 3u + 1u;
            dst_vals[i] = 0u;
        }
        memset(&bdesc, 0, sizeof(bdesc));
        bdesc.size_bytes = sizeof(src_vals);
        bdesc.usage = SAGE_GPU_BUFFER_STORAGE;
        bdesc.initial_data = src_vals;
        CHECK(sage_gpu_buffer_create(dev, &bdesc, &in_buf) == SAGE_OK);
        bdesc.initial_data = dst_vals;
        CHECK(sage_gpu_buffer_create(dev, &bdesc, &out_buf) == SAGE_OK);

        memset(&csd, 0, sizeof(csd));
        csd.stage = SAGE_GPU_STAGE_COMPUTE;
        csd.spirv_words = kSageTestComputeSpv;
        csd.spirv_word_count = sizeof(kSageTestComputeSpv) / sizeof(uint32_t);
        CHECK(sage_gpu_shader_create(dev, &csd, &cs) == SAGE_OK);

        memset(&cpd, 0, sizeof(cpd));
        cpd.compute_shader = cs;
        cpd.push_constant_size = sizeof(push);
        cpd.storage_buffer_count = 2u;
        CHECK(sage_gpu_compute_pipeline_create(dev, &cpd, &cp) == SAGE_OK);

        CHECK(sage_gpu_frame_begin(dev) == SAGE_OK);
        CHECK(sage_gpu_cmd_bind_pipeline(dev, cp) == SAGE_OK);
        CHECK(sage_gpu_cmd_bind_storage_buffer(dev, 0u, in_buf) == SAGE_OK);
        CHECK(sage_gpu_cmd_bind_storage_buffer(dev, 1u, out_buf) == SAGE_OK);
        CHECK(sage_gpu_cmd_push_constants(dev, push, sizeof(push)) == SAGE_OK);
        CHECK(sage_gpu_cmd_dispatch(dev, N / 16u, 1u, 1u) == SAGE_OK);
        CHECK(sage_gpu_frame_end(dev) == SAGE_OK);

        CHECK(sage_gpu_buffer_readback(dev, out_buf, 0u, dst_vals, sizeof(dst_vals)) == SAGE_OK);
        for (i = 0u; i < N; ++i) {
            CHECK(dst_vals[i] == src_vals[i] * 2u + 7u);
        }

        sage_gpu_pipeline_destroy(dev, cp);
        sage_gpu_shader_destroy(dev, cs);
        sage_gpu_buffer_destroy(dev, out_buf);
        sage_gpu_buffer_destroy(dev, in_buf);
    }

    /* 1-LSB golden parity: Vulkan 1.2 vs CPU Ink. */
    vk_rgba = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
    CHECK(vk_rgba != NULL);
    if (vk_rgba) {
        int diff_px = 0;
        int max_d;
        CHECK(render_pong_offscreen(dev, pc, w, h, vk_rgba) == 1);
        max_d = max_channel_diff(ink_golden, vk_rgba, (size_t)w * (size_t)h * 4u, &diff_px);
        sage_gpu_device_info(dev, &info);
        printf("sage_gpu_test: Vulkan vs Ink parity: max_diff=%d LSB, >1LSB pixels=%d, gpu_time=%.3f ms\n",
               max_d, diff_px, info.last_gpu_time_ms);
        CHECK(max_d <= 1);
        CHECK(diff_px == 0);
        free(vk_rgba);
    }

    sage_gpu_device_destroy(dev);
}

#ifdef SAGE_TEST_WITH_SDL3_GL
static void test_gl_parity(const SagePongPush* pc,
                           int32_t w,
                           int32_t h,
                           const uint8_t* ink_golden) {
    SageSdl3Config scfg = sage_platform_sdl3_config_default();
    SagePlatform* plat;
    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    SageGpuDevice* dev;
    SageGpuInfo info;
    uint8_t* gl_rgba;

    scfg.width = w;
    scfg.height = h;
    scfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
    scfg.hidden = 1;
    plat = sage_platform_sdl3_create(&scfg, NULL);
    if (!plat) {
        printf("sage_gpu_test: hidden SDL3 OpenGL context unavailable; skipping GL parity\n");
        return;
    }

    gcfg.preferred_backend = SAGE_GPU_BACKEND_GL;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gcfg.surface_width = w;
    gcfg.surface_height = h;
    sage_platform_fill_gpu_hooks(plat, &gcfg.host);
    dev = sage_gpu_device_create(&gcfg);
    CHECK(dev != NULL);
    if (!dev) {
        sage_platform_destroy(plat);
        return;
    }

    sage_gpu_device_info(dev, &info);
    printf("sage_gpu_test: GL device = %s (%s, gles=%d)\n",
           info.device_name, info.api_version, info.is_gles);
    CHECK(info.backend == SAGE_GPU_BACKEND_GL);

    gl_rgba = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
    CHECK(gl_rgba != NULL);
    if (gl_rgba) {
        int diff_px = 0;
        int max_d;
        CHECK(render_pong_offscreen(dev, pc, w, h, gl_rgba) == 1);
        max_d = max_channel_diff(ink_golden, gl_rgba, (size_t)w * (size_t)h * 4u, &diff_px);
        sage_gpu_device_info(dev, &info);
        printf("sage_gpu_test: GL vs Ink parity: max_diff=%d LSB, >1LSB pixels=%d, gpu_time=%.3f ms\n",
               max_d, diff_px, info.last_gpu_time_ms);
        CHECK(max_d <= 1);
        CHECK(diff_px == 0);
        free(gl_rgba);
    }

    sage_gpu_device_destroy(dev);
    sage_platform_destroy(plat);
}
#endif

int main(void) {
    const int32_t w = 160;
    const int32_t h = 90;
    SagePongPush pc;
    uint8_t* ink_golden = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
    CHECK(ink_golden != NULL);
    if (!ink_golden) return 1;

    build_reference_pong_scene(&pc, w, h);
    test_ink_rhi_and_budget(&pc, w, h, ink_golden);
    test_vulkan_rhi_compute_and_parity(&pc, w, h, ink_golden);
#ifdef SAGE_TEST_WITH_SDL3_GL
    test_gl_parity(&pc, w, h, ink_golden);
#endif

    free(ink_golden);
    if (failures) {
        fprintf(stderr, "sage_gpu_test: %d check(s) failed\n", failures);
        return 1;
    }
    printf("sage_gpu_test: all checks passed\n");
    return 0;
}
