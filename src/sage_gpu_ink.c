/*
 * Grade 1 · Ink CPU software backend for sage_gpu.
 *
 * Uses sage_jobs for 32x32 dynamic tile shading and serves as SAGE's zero-GPU
 * bring-up target (KUMO View VMO lane) and 1-LSB pixel-diff golden oracle.
 */
#include "sage_gpu_internal.h"
#include "sage_gpu_ext_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define INK_MAX_BUFFERS 1024u
#define INK_MAX_TEXTURES 768u
#define INK_MAX_SAMPLERS 32u
#define INK_MAX_SHADERS 64u
#define INK_MAX_PASSES 32u
#define INK_MAX_PIPELINES 64u
#define INK_TILE_SIZE 32

typedef struct InkBufSlot {
    int occupied;
    uint32_t gen;
    uint8_t* data;
    uint64_t size; uint32_t usage;
} InkBufSlot;

typedef struct InkTexSlot {
    int occupied;
    uint32_t gen;
    uint32_t width;
    uint32_t height;
    SageGpuFormat format;
    uint8_t* pixels;
    uint64_t bytes; uint32_t usage;
} InkTexSlot;

typedef struct InkSamplerSlot {
    int occupied;
    uint32_t gen;
    SageGpuSamplerDesc desc;
} InkSamplerSlot;

typedef struct InkShaderSlot {
    int occupied;
    uint32_t gen;
    SageGpuShaderStage stage;
    SageGpuInkFragmentFn frag_fn;
    SageGpuInkComputeFn comp_fn;
    const void* user_data;
} InkShaderSlot;

typedef struct InkPassSlot {
    int occupied;
    uint32_t gen;
    SageGpuRenderPassDesc desc;
} InkPassSlot;

typedef struct InkPipeSlot {
    int occupied;
    uint32_t gen;
    int is_compute;
    SageGpuInkFragmentFn frag_fn;
    SageGpuInkComputeFn comp_fn;
    const void* user_data;
    uint32_t push_size;
    uint32_t storage_count;
} InkPipeSlot;

typedef struct InkSwapchainSlot {
    int occupied;
    uint32_t gen;
    int32_t width;
    int32_t height;
    int32_t vsync;
} InkSwapchainSlot;

#define INK_MAX_SWAPCHAINS 8u

typedef struct InkBackend {
    SageJobPool* job_pool;
    SageGpuBudgetProfile budget_profile;
    uint64_t memory_budget_bytes;
    uint64_t warning_budget_bytes;
    uint64_t memory_used_bytes;
    int32_t width;
    int32_t height;
    double last_gpu_time_ms;
    InkSwapchainSlot swapchains[INK_MAX_SWAPCHAINS];

    int in_frame;
    int in_render_pass;
    InkTexSlot* cur_color;
    int32_t vp_x, vp_y, vp_w, vp_h;
    InkPipeSlot* bound_pipe;
    uint8_t push_data[SAGE_GPU_MAX_PUSH_CONSTANT_BYTES];
    uint32_t push_size;
    InkBufSlot* bound_ssbos[SAGE_GPU_MAX_BINDINGS];

    InkBufSlot buffers[INK_MAX_BUFFERS];
    InkTexSlot textures[INK_MAX_TEXTURES];
    InkSamplerSlot samplers[INK_MAX_SAMPLERS];
    InkShaderSlot shaders[INK_MAX_SHADERS];
    InkPassSlot passes[INK_MAX_PASSES];
    InkPipeSlot pipelines[INK_MAX_PIPELINES];
} InkBackend;

static uint64_t ink_now_ns(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
    return 0u;
}

static uint64_t ink_make_handle(uint32_t idx, uint32_t gen) {
    return ((uint64_t)gen << 32) | (uint64_t)(idx + 1u);
}
static uint32_t ink_idx(uint64_t h) {
    uint32_t raw = (uint32_t)(h & 0xFFFFFFFFu);
    return raw ? raw - 1u : UINT32_MAX;
}
static uint32_t ink_gen(uint64_t h) { return (uint32_t)(h >> 32); }

static uint8_t float_to_u8(float v) {
    if (!(v > 0.0f)) return 0u;
    if (v >= 1.0f) return 255u;
    return (uint8_t)(v * 255.0f + 0.5f);
}

static void ink_get_info(const void* impl, SageGpuInfo* out_info) {
    const InkBackend* ink = (const InkBackend*)impl;
    memset(out_info, 0, sizeof(*out_info));
    out_info->backend = SAGE_GPU_BACKEND_INK;
    out_info->present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    snprintf(out_info->device_name, sizeof(out_info->device_name), "SAGE Ink CPU Software");
    snprintf(out_info->api_version, sizeof(out_info->api_version), "Ink 1.0 (32x32 tiles)");
    out_info->memory_budget_bytes = ink->memory_budget_bytes;
    out_info->memory_used_bytes = ink->memory_used_bytes;
    out_info->swapchain_width = ink->width;
    out_info->swapchain_height = ink->height;
    out_info->has_compute = 1;
    out_info->last_gpu_time_ms = ink->last_gpu_time_ms;
    out_info->budget_profile = ink->budget_profile;
    out_info->warning_budget_bytes = ink->warning_budget_bytes;
    out_info->warning_budget_exceeded =
        (ink->warning_budget_bytes > 0u && ink->memory_used_bytes > ink->warning_budget_bytes) ? 1 : 0;
}

static SageResult ink_wait_idle(void* impl) { (void)impl; return SAGE_OK; }

static SageResult ink_swapchain_resize(void* impl, int32_t w, int32_t h, int32_t vsync) {
    InkBackend* ink = (InkBackend*)impl;
    (void)vsync;
    ink->width = w > 1 ? w : 1;
    ink->height = h > 1 ? h : 1;
    return SAGE_OK;
}

static SageResult ink_buffer_create(void* impl, const SageGpuBufferDesc* desc, SageGpuBuffer* out_buf) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i;
    uint8_t* mem;
    if (!desc || desc->size_bytes == 0u || !out_buf) return SAGE_ERR_ARGUMENT;
    if (ink->memory_budget_bytes != SAGE_GPU_MEMORY_BUDGET_UNLIMITED &&
        (desc->size_bytes > ink->memory_budget_bytes ||
         ink->memory_used_bytes > ink->memory_budget_bytes - desc->size_bytes)) return SAGE_ERR_LIMIT;
    for (i = 0u; i < INK_MAX_BUFFERS; ++i) {
        if (!ink->buffers[i].occupied) {
            mem = (uint8_t*)calloc(1u, (size_t)desc->size_bytes);
            if (!mem) return SAGE_ERR_NOMEM;
            if (desc->initial_data) memcpy(mem, desc->initial_data, (size_t)desc->size_bytes);
            ink->buffers[i].occupied = 1;
            ink->buffers[i].gen++;
            if (ink->buffers[i].gen == 0u) ink->buffers[i].gen = 1u;
            ink->buffers[i].data = mem;
            ink->buffers[i].size = desc->size_bytes; ink->buffers[i].usage=desc->usage;
            ink->memory_used_bytes += desc->size_bytes;
            *out_buf = ink_make_handle(i, ink->buffers[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void ink_buffer_destroy(void* impl, SageGpuBuffer h) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i >= INK_MAX_BUFFERS || !ink->buffers[i].occupied || ink->buffers[i].gen != ink_gen(h)) return;
    free(ink->buffers[i].data);
    if (ink->memory_used_bytes >= ink->buffers[i].size) ink->memory_used_bytes -= ink->buffers[i].size;
    ink->buffers[i].occupied = 0;
    ink->buffers[i].data = NULL;
}

static SageResult ink_buffer_upload(void* impl, SageGpuBuffer h, uint64_t off, const void* data, uint64_t sz) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i >= INK_MAX_BUFFERS || !ink->buffers[i].occupied || ink->buffers[i].gen != ink_gen(h)) return SAGE_ERR_ARGUMENT;
    if (!data || off > ink->buffers[i].size || sz > ink->buffers[i].size - off) return SAGE_ERR_ARGUMENT;
    memcpy(ink->buffers[i].data + off, data, (size_t)sz);
    return SAGE_OK;
}

static SageResult ink_buffer_readback(void* impl, SageGpuBuffer h, uint64_t off, void* out, uint64_t sz) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i >= INK_MAX_BUFFERS || !ink->buffers[i].occupied || ink->buffers[i].gen != ink_gen(h)) return SAGE_ERR_ARGUMENT;
    if (!out || off > ink->buffers[i].size || sz > ink->buffers[i].size - off) return SAGE_ERR_ARGUMENT;
    memcpy(out, ink->buffers[i].data + off, (size_t)sz);
    return SAGE_OK;
}

static SageResult ink_texture_create(void* impl, const SageGpuTextureDesc* desc, SageGpuTexture* out_tex) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i;
    uint64_t bytes;
    uint8_t* pixels = NULL;
    if (!desc || desc->width == 0u || desc->height == 0u || !out_tex) return SAGE_ERR_ARGUMENT;
    bytes = sage_gpu_estimate_texture_bytes(desc->format, desc->width, desc->height,
                                            desc->mip_levels ? desc->mip_levels : 1u);
    if (bytes == 0u) return SAGE_ERR_ARGUMENT;
    if (ink->memory_budget_bytes != SAGE_GPU_MEMORY_BUDGET_UNLIMITED &&
        (bytes > ink->memory_budget_bytes ||
         ink->memory_used_bytes > ink->memory_budget_bytes - bytes)) return SAGE_ERR_LIMIT;

    for (i = 0u; i < INK_MAX_TEXTURES; ++i) {
        if (!ink->textures[i].occupied) {
            if (!(desc->usage & SAGE_GPU_TEXTURE_TRANSIENT)) {
                pixels = (uint8_t*)calloc(1u, (size_t)bytes);
                if (!pixels) return SAGE_ERR_NOMEM;
            }
            ink->textures[i].occupied = 1;
            ink->textures[i].gen++;
            if (ink->textures[i].gen == 0u) ink->textures[i].gen = 1u;
            ink->textures[i].width = desc->width;
            ink->textures[i].height = desc->height;
            ink->textures[i].format = desc->format;
            ink->textures[i].pixels = pixels;
            ink->textures[i].bytes = bytes; ink->textures[i].usage=desc->usage;
            ink->memory_used_bytes += bytes;
            *out_tex = ink_make_handle(i, ink->textures[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void ink_texture_destroy(void* impl, SageGpuTexture h) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i >= INK_MAX_TEXTURES || !ink->textures[i].occupied || ink->textures[i].gen != ink_gen(h)) return;
    free(ink->textures[i].pixels);
    if (ink->memory_used_bytes >= ink->textures[i].bytes) ink->memory_used_bytes -= ink->textures[i].bytes;
    ink->textures[i].occupied = 0;
    ink->textures[i].pixels = NULL;
}

static SageResult ink_texture_upload(void* impl, SageGpuTexture h, const void* data, size_t size) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i >= INK_MAX_TEXTURES || !ink->textures[i].occupied || ink->textures[i].gen != ink_gen(h)) return SAGE_ERR_ARGUMENT;
    if (!data || !ink->textures[i].pixels || size > (size_t)ink->textures[i].bytes) return SAGE_ERR_ARGUMENT;
    memcpy(ink->textures[i].pixels, data, size);
    return SAGE_OK;
}

static SageResult ink_texture_upload_mip(void* impl, SageGpuTexture h, uint32_t mip_level, const void* data, size_t size) {
    if (mip_level == 0u) return ink_texture_upload(impl, h, data, size);
    return (impl && data && size > 0u) ? SAGE_OK : SAGE_ERR_ARGUMENT;
}

static SageResult ink_texture_readback_rgba8(void* impl, SageGpuTexture h, uint8_t* out_rgba, int32_t stride_bytes) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    InkTexSlot* t;
    uint32_t y;
    if (i >= INK_MAX_TEXTURES || !ink->textures[i].occupied || ink->textures[i].gen != ink_gen(h)) return SAGE_ERR_ARGUMENT;
    t = &ink->textures[i];
    if (!out_rgba || !t->pixels || t->format != SAGE_GPU_FORMAT_RGBA8_UNORM ||
        stride_bytes < (int32_t)(t->width * 4u)) return SAGE_ERR_ARGUMENT;
    for (y = 0u; y < t->height; ++y) {
        memcpy(out_rgba + (size_t)y * (size_t)stride_bytes,
               t->pixels + (size_t)y * t->width * 4u,
               (size_t)t->width * 4u);
    }
    return SAGE_OK;
}

static SageResult ink_sampler_create(void* impl, const SageGpuSamplerDesc* desc, SageGpuSampler* out_s) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i;
    if (!desc || !out_s) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < INK_MAX_SAMPLERS; ++i) {
        if (!ink->samplers[i].occupied) {
            ink->samplers[i].occupied = 1;
            ink->samplers[i].gen++;
            if (ink->samplers[i].gen == 0u) ink->samplers[i].gen = 1u;
            ink->samplers[i].desc = *desc;
            *out_s = ink_make_handle(i, ink->samplers[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void ink_sampler_destroy(void* impl, SageGpuSampler h) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i < INK_MAX_SAMPLERS && ink->samplers[i].occupied && ink->samplers[i].gen == ink_gen(h))
        ink->samplers[i].occupied = 0;
}

static SageResult ink_shader_create(void* impl, const SageGpuShaderDesc* desc, SageGpuShader* out_s) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i;
    if (!desc || !out_s) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < INK_MAX_SHADERS; ++i) {
        if (!ink->shaders[i].occupied) {
            ink->shaders[i].occupied = 1;
            ink->shaders[i].gen++;
            if (ink->shaders[i].gen == 0u) ink->shaders[i].gen = 1u;
            ink->shaders[i].stage = desc->stage;
            ink->shaders[i].frag_fn = desc->ink_fragment_fn;
            ink->shaders[i].comp_fn = desc->ink_compute_fn;
            ink->shaders[i].user_data = desc->ink_user_data;
            *out_s = ink_make_handle(i, ink->shaders[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void ink_shader_destroy(void* impl, SageGpuShader h) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i < INK_MAX_SHADERS && ink->shaders[i].occupied && ink->shaders[i].gen == ink_gen(h))
        ink->shaders[i].occupied = 0;
}

static SageResult ink_render_pass_create(void* impl, const SageGpuRenderPassDesc* desc, SageGpuRenderPass* out_p) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i;
    if (!desc || !out_p) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < INK_MAX_PASSES; ++i) {
        if (!ink->passes[i].occupied) {
            ink->passes[i].occupied = 1;
            ink->passes[i].gen++;
            if (ink->passes[i].gen == 0u) ink->passes[i].gen = 1u;
            ink->passes[i].desc = *desc;
            *out_p = ink_make_handle(i, ink->passes[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void ink_render_pass_destroy(void* impl, SageGpuRenderPass h) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i < INK_MAX_PASSES && ink->passes[i].occupied && ink->passes[i].gen == ink_gen(h))
        ink->passes[i].occupied = 0;
}

static SageResult ink_graphics_pipeline_create(void* impl, const SageGpuGraphicsPipelineDesc* desc, SageGpuPipeline* out_p) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t fs_i;
    uint32_t i;
    if (!desc || !out_p) return SAGE_ERR_ARGUMENT;
    fs_i = ink_idx(desc->fragment_shader);
    if (fs_i >= INK_MAX_SHADERS || !ink->shaders[fs_i].occupied ||
        ink->shaders[fs_i].gen != ink_gen(desc->fragment_shader)) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < INK_MAX_PIPELINES; ++i) {
        if (!ink->pipelines[i].occupied) {
            ink->pipelines[i].occupied = 1;
            ink->pipelines[i].gen++;
            if (ink->pipelines[i].gen == 0u) ink->pipelines[i].gen = 1u;
            ink->pipelines[i].is_compute = 0;
            ink->pipelines[i].frag_fn = ink->shaders[fs_i].frag_fn;
            ink->pipelines[i].comp_fn = NULL;
            ink->pipelines[i].user_data = ink->shaders[fs_i].user_data;
            ink->pipelines[i].push_size = desc->push_constant_size;
            *out_p = ink_make_handle(i, ink->pipelines[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static SageResult ink_compute_pipeline_create(void* impl, const SageGpuComputePipelineDesc* desc, SageGpuPipeline* out_p) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t cs_i;
    uint32_t i;
    if (!desc || !out_p || desc->storage_buffer_count > SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    cs_i = ink_idx(desc->compute_shader);
    if (cs_i >= INK_MAX_SHADERS || !ink->shaders[cs_i].occupied ||
        ink->shaders[cs_i].gen != ink_gen(desc->compute_shader)) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < INK_MAX_PIPELINES; ++i) {
        if (!ink->pipelines[i].occupied) {
            ink->pipelines[i].occupied = 1;
            ink->pipelines[i].gen++;
            if (ink->pipelines[i].gen == 0u) ink->pipelines[i].gen = 1u;
            ink->pipelines[i].is_compute = 1;
            ink->pipelines[i].frag_fn = NULL;
            ink->pipelines[i].comp_fn = ink->shaders[cs_i].comp_fn;
            ink->pipelines[i].user_data = ink->shaders[cs_i].user_data;
            ink->pipelines[i].push_size = desc->push_constant_size;
            ink->pipelines[i].storage_count = desc->storage_buffer_count;
            *out_p = ink_make_handle(i, ink->pipelines[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void ink_pipeline_destroy(void* impl, SageGpuPipeline h) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (i < INK_MAX_PIPELINES && ink->pipelines[i].occupied && ink->pipelines[i].gen == ink_gen(h))
        ink->pipelines[i].occupied = 0;
}

static SageResult ink_frame_begin(void* impl) {
    InkBackend* ink = (InkBackend*)impl;
    if (ink->in_frame) return SAGE_ERR_BUSY;
    ink->in_frame = 1;
    ink->in_render_pass = 0;
    ink->cur_color = NULL;
    ink->bound_pipe = NULL;
    ink->push_size = 0u;
    return SAGE_OK;
}

static SageResult ink_cmd_begin_render_pass(void* impl, const SageGpuRenderPassBegin* info) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t rp_i;
    uint32_t tx_i;
    if (!ink->in_frame || ink->in_render_pass || !info || info->color_texture_count == 0u)
        return SAGE_ERR_ARGUMENT;
    rp_i = ink_idx(info->render_pass);
    tx_i = ink_idx(info->color_textures[0]);
    if (rp_i >= INK_MAX_PASSES || !ink->passes[rp_i].occupied || ink->passes[rp_i].gen != ink_gen(info->render_pass))
        return SAGE_ERR_ARGUMENT;
    if (tx_i >= INK_MAX_TEXTURES || !ink->textures[tx_i].occupied || ink->textures[tx_i].gen != ink_gen(info->color_textures[0]))
        return SAGE_ERR_ARGUMENT;

    ink->cur_color = &ink->textures[tx_i];
    ink->vp_x = 0;
    ink->vp_y = 0;
    ink->vp_w = (int32_t)ink->cur_color->width;
    ink->vp_h = (int32_t)ink->cur_color->height;

    if (ink->passes[rp_i].desc.color_attachment_count > 0u &&
        ink->passes[rp_i].desc.color_attachments[0].load_op == SAGE_GPU_LOAD_OP_CLEAR &&
        ink->cur_color->pixels && ink->cur_color->format == SAGE_GPU_FORMAT_RGBA8_UNORM) {
        uint8_t c[4];
        size_t total = (size_t)ink->cur_color->width * ink->cur_color->height;
        size_t p;
        c[0] = float_to_u8(info->color_clears[0].color[0]);
        c[1] = float_to_u8(info->color_clears[0].color[1]);
        c[2] = float_to_u8(info->color_clears[0].color[2]);
        c[3] = float_to_u8(info->color_clears[0].color[3]);
        for (p = 0u; p < total; ++p) {
            memcpy(ink->cur_color->pixels + p * 4u, c, 4u);
        }
    }
    ink->in_render_pass = 1;
    return SAGE_OK;
}

static SageResult ink_cmd_next_subpass(void* impl) {
    return ((InkBackend*)impl)->in_render_pass ? SAGE_OK : SAGE_ERR_ARGUMENT;
}

static SageResult ink_cmd_end_render_pass(void* impl) {
    InkBackend* ink = (InkBackend*)impl;
    if (!ink->in_render_pass) return SAGE_ERR_ARGUMENT;
    ink->in_render_pass = 0;
    ink->cur_color = NULL;
    return SAGE_OK;
}

static SageResult ink_cmd_set_viewport(void* impl, float x, float y, float w, float h) {
    InkBackend* ink = (InkBackend*)impl;
    ink->vp_x = (int32_t)x; ink->vp_y = (int32_t)y;
    ink->vp_w = (int32_t)w; ink->vp_h = (int32_t)h;
    return SAGE_OK;
}

static SageResult ink_cmd_set_scissor(void* impl, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)impl; (void)x; (void)y; (void)w; (void)h;
    return SAGE_OK;
}

static SageResult ink_cmd_bind_pipeline(void* impl, SageGpuPipeline h) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i = ink_idx(h);
    if (!ink->in_frame || i >= INK_MAX_PIPELINES || !ink->pipelines[i].occupied ||
        ink->pipelines[i].gen != ink_gen(h)) return SAGE_ERR_ARGUMENT;
    ink->bound_pipe = &ink->pipelines[i];
    return SAGE_OK;
}

static SageResult ink_cmd_push_constants(void* impl, const void* data, uint32_t size) {
    InkBackend* ink = (InkBackend*)impl;
    if (!ink->in_frame || !data || size > SAGE_GPU_MAX_PUSH_CONSTANT_BYTES) return SAGE_ERR_ARGUMENT;
    memcpy(ink->push_data, data, size);
    ink->push_size = size;
    return SAGE_OK;
}

static SageResult ink_cmd_bind_vb(void* impl, SageGpuBuffer b, uint64_t o) { (void)impl; (void)b; (void)o; return SAGE_OK; }
static SageResult ink_cmd_bind_ib(void* impl, SageGpuBuffer b, uint64_t o, SageGpuIndexType t) { (void)impl; (void)b; (void)o; (void)t; return SAGE_OK; }
static SageResult ink_cmd_bind_sb(void* impl, uint32_t idx, SageGpuBuffer b) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t bi;
    if (!ink->in_frame || idx >= SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    if (b == SAGE_GPU_INVALID_HANDLE) {
        ink->bound_ssbos[idx] = NULL;
        return SAGE_OK;
    }
    bi = ink_idx(b);
    if (bi >= INK_MAX_BUFFERS || !ink->buffers[bi].occupied || ink->buffers[bi].gen != ink_gen(b))
        return SAGE_ERR_ARGUMENT;
    ink->bound_ssbos[idx] = &ink->buffers[bi];
    return SAGE_OK;
}
static SageResult ink_cmd_bind_ub(void* impl, uint32_t idx, SageGpuBuffer b) { (void)impl; (void)idx; (void)b; return SAGE_OK; }
static SageResult ink_cmd_bind_tex(void* impl, uint32_t idx, SageGpuTexture t, SageGpuSampler s) { (void)impl; (void)idx; (void)t; (void)s; return SAGE_OK; }

typedef struct InkTileCtx {
    uint8_t* pixels;
    int32_t width;
    int32_t height;
    int32_t tiles_x;
    SageGpuInkFragmentFn frag_fn;
    const void* push_data;
    uint32_t push_size;
    const void* user_data;
} InkTileCtx;

static void ink_shade_tiles(uint32_t begin_tile, uint32_t end_tile, uint32_t thread_idx, void* raw) {
    const InkTileCtx* ctx = (const InkTileCtx*)raw;
    const float res_x = (float)ctx->width;
    const float res_y = (float)ctx->height;
    uint32_t tile;
    (void)thread_idx;

    for (tile = begin_tile; tile < end_tile; ++tile) {
        int32_t tx = (int32_t)(tile % (uint32_t)ctx->tiles_x);
        int32_t ty = (int32_t)(tile / (uint32_t)ctx->tiles_x);
        int32_t x0 = tx * INK_TILE_SIZE;
        int32_t y0 = ty * INK_TILE_SIZE;
        int32_t x1 = (x0 + INK_TILE_SIZE < ctx->width) ? (x0 + INK_TILE_SIZE) : ctx->width;
        int32_t y1 = (y0 + INK_TILE_SIZE < ctx->height) ? (y0 + INK_TILE_SIZE) : ctx->height;
        int32_t y;

        for (y = y0; y < y1; ++y) {
            uint8_t* row = ctx->pixels + (size_t)y * (size_t)ctx->width * 4u;
            float frag_y = (float)(ctx->height - 1 - y) + 0.5f;
            int32_t x;
            for (x = x0; x < x1; ++x) {
                float rgba[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                ctx->frag_fn(rgba, (float)x + 0.5f, frag_y, res_x, res_y,
                             ctx->push_data, ctx->push_size, ctx->user_data);
                row[x * 4 + 0] = float_to_u8(rgba[0]);
                row[x * 4 + 1] = float_to_u8(rgba[1]);
                row[x * 4 + 2] = float_to_u8(rgba[2]);
                row[x * 4 + 3] = float_to_u8(rgba[3]);
            }
        }
    }
}

static SageResult ink_cmd_draw(void* impl, uint32_t vcount, uint32_t icount, uint32_t first_v, uint32_t first_i) {
    InkBackend* ink = (InkBackend*)impl;
    InkTileCtx ctx;
    uint32_t tiles_x;
    uint32_t tiles_y;
    uint64_t t0;
    uint64_t t1;
    (void)vcount; (void)icount; (void)first_v; (void)first_i;

    if (!ink->in_render_pass || !ink->cur_color || !ink->bound_pipe || !ink->bound_pipe->frag_fn)
        return SAGE_ERR_ARGUMENT;
    if (!ink->cur_color->pixels || ink->cur_color->format != SAGE_GPU_FORMAT_RGBA8_UNORM)
        return SAGE_ERR_RENDER;

    tiles_x = (ink->cur_color->width + INK_TILE_SIZE - 1u) / INK_TILE_SIZE;
    tiles_y = (ink->cur_color->height + INK_TILE_SIZE - 1u) / INK_TILE_SIZE;
    ctx.pixels = ink->cur_color->pixels;
    ctx.width = (int32_t)ink->cur_color->width;
    ctx.height = (int32_t)ink->cur_color->height;
    ctx.tiles_x = (int32_t)tiles_x;
    ctx.frag_fn = ink->bound_pipe->frag_fn;
    ctx.push_data = ink->push_data;
    ctx.push_size = ink->push_size;
    ctx.user_data = ink->bound_pipe->user_data;

    t0 = ink_now_ns();
    if (ink->job_pool) {
        sage_jobs_parallel_for(ink->job_pool, tiles_x * tiles_y, 1u, ink_shade_tiles, &ctx);
    } else {
        ink_shade_tiles(0u, tiles_x * tiles_y, 0u, &ctx);
    }
    t1 = ink_now_ns();
    if (t1 >= t0) ink->last_gpu_time_ms = (double)(t1 - t0) / 1000000.0;
    return SAGE_OK;
}

static SageResult ink_cmd_draw_indexed(void* impl, uint32_t c, uint32_t i, uint32_t f, int32_t vo, uint32_t fi) {
    (void)vo;
    return ink_cmd_draw(impl, c, i, f, fi);
}

typedef struct InkComputeCtx {
    uint32_t gx, gy, gz;
    void* bufs[SAGE_GPU_MAX_BINDINGS];
    uint64_t sizes[SAGE_GPU_MAX_BINDINGS];
    uint32_t storage_count;
    SageGpuInkComputeFn comp_fn;
    const void* push_data;
    uint32_t push_size;
    const void* user_data;
} InkComputeCtx;

static void ink_run_compute_groups(uint32_t begin_g, uint32_t end_g, uint32_t thread_idx, void* raw) {
    const InkComputeCtx* ctx = (const InkComputeCtx*)raw;
    uint32_t g;
    uint32_t xy = ctx->gx * ctx->gy;
    (void)thread_idx;
    for (g = begin_g; g < end_g; ++g) {
        uint32_t gz = g / xy;
        uint32_t rem = g % xy;
        uint32_t gy = rem / ctx->gx;
        uint32_t gx = rem % ctx->gx;
        ctx->comp_fn(gx, gy, gz, ctx->bufs, ctx->sizes, ctx->storage_count,
                     ctx->push_data, ctx->push_size, ctx->user_data);
    }
}

static SageResult ink_cmd_dispatch(void* impl, uint32_t x, uint32_t y, uint32_t z) {
    InkBackend* ink = (InkBackend*)impl;
    InkComputeCtx ctx;
    uint32_t total;
    uint32_t i;
    uint64_t t0, t1;
    if (!ink->in_frame || ink->in_render_pass || !ink->bound_pipe ||
        !ink->bound_pipe->is_compute || !ink->bound_pipe->comp_fn || x == 0u || y == 0u || z == 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.gx = x; ctx.gy = y; ctx.gz = z;
    ctx.storage_count = ink->bound_pipe->storage_count;
    for (i = 0u; i < ctx.storage_count && i < SAGE_GPU_MAX_BINDINGS; ++i) {
        if (ink->bound_ssbos[i]) {
            ctx.bufs[i] = ink->bound_ssbos[i]->data;
            ctx.sizes[i] = ink->bound_ssbos[i]->size;
        }
    }
    ctx.comp_fn = ink->bound_pipe->comp_fn;
    ctx.push_data = ink->push_data;
    ctx.push_size = ink->push_size;
    ctx.user_data = ink->bound_pipe->user_data;

    total = x * y * z;
    t0 = ink_now_ns();
    if (ink->job_pool && total > 1u) {
        sage_jobs_parallel_for(ink->job_pool, total, 1u, ink_run_compute_groups, &ctx);
    } else {
        ink_run_compute_groups(0u, total, 0u, &ctx);
    }
    t1 = ink_now_ns();
    if (t1 >= t0) ink->last_gpu_time_ms = (double)(t1 - t0) / 1000000.0;
    return SAGE_OK;
}

static SageResult ink_cmd_memory_barrier(void* impl) {
    return ((InkBackend*)impl)->in_frame ? SAGE_OK : SAGE_ERR_ARGUMENT;
}

static SageResult ink_frame_end(void* impl) {
    InkBackend* ink = (InkBackend*)impl;
    if (!ink->in_frame) return SAGE_ERR_ARGUMENT;
    ink->in_render_pass = 0;
    ink->cur_color = NULL;
    ink->in_frame = 0;
    return SAGE_OK;
}

static void ink_destroy(void* impl) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i;
    if (!ink) return;
    for (i = 0u; i < INK_MAX_BUFFERS; ++i)
        if (ink->buffers[i].occupied) free(ink->buffers[i].data);
    for (i = 0u; i < INK_MAX_TEXTURES; ++i)
        if (ink->textures[i].occupied) free(ink->textures[i].pixels);
    free(ink);
}

static SageResult ink_swapchain_create(void* impl, const SageGpuSwapchainDesc* desc, SageGpuSwapchain* out_sc) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t i;
    if (!desc || !out_sc || desc->width <= 0 || desc->height <= 0) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < INK_MAX_SWAPCHAINS; ++i) {
        if (!ink->swapchains[i].occupied) {
            ink->swapchains[i].occupied = 1;
            ink->swapchains[i].gen++;
            if (ink->swapchains[i].gen == 0u) ink->swapchains[i].gen = 1u;
            ink->swapchains[i].width = desc->width;
            ink->swapchains[i].height = desc->height;
            ink->swapchains[i].vsync = desc->vsync ? 1 : 0;
            *out_sc = ink_make_handle(i, ink->swapchains[i].gen);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

static SageResult ink_swapchain_resize_handle(void* impl, SageGpuSwapchain sc, int32_t w, int32_t h, int32_t vsync) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t idx = ink_idx(sc);
    if (idx >= INK_MAX_SWAPCHAINS || !ink->swapchains[idx].occupied ||
        ink->swapchains[idx].gen != ink_gen(sc) || w <= 0 || h <= 0) return SAGE_ERR_ARGUMENT;
    ink->swapchains[idx].width = w;
    ink->swapchains[idx].height = h;
    ink->swapchains[idx].vsync = vsync ? 1 : 0;
    return SAGE_OK;
}

static void ink_swapchain_destroy_handle(void* impl, SageGpuSwapchain sc) {
    InkBackend* ink = (InkBackend*)impl;
    uint32_t idx = ink_idx(sc);
    if (idx < INK_MAX_SWAPCHAINS && ink->swapchains[idx].occupied &&
        ink->swapchains[idx].gen == ink_gen(sc)) {
        ink->swapchains[idx].occupied = 0;
    }
}

static SageResult ink_swapchain_get_size(const void* impl, SageGpuSwapchain sc, int32_t* out_w, int32_t* out_h) {
    const InkBackend* ink = (const InkBackend*)impl;
    uint32_t idx = ink_idx(sc);
    if (idx >= INK_MAX_SWAPCHAINS || !ink->swapchains[idx].occupied ||
        ink->swapchains[idx].gen != ink_gen(sc)) return SAGE_ERR_ARGUMENT;
    if (out_w) *out_w = ink->swapchains[idx].width;
    if (out_h) *out_h = ink->swapchains[idx].height;
    return SAGE_OK;
}

static const SageGpuBackendOps kInkOps = {
    ink_destroy,
    ink_get_info,
    ink_wait_idle,
    ink_swapchain_resize,
    ink_buffer_create,
    ink_buffer_destroy,
    ink_buffer_upload,
    ink_buffer_readback,
    ink_texture_create,
    ink_texture_destroy,
    ink_texture_upload,
    ink_texture_upload_mip,
    ink_texture_readback_rgba8,
    ink_sampler_create,
    ink_sampler_destroy,
    ink_shader_create,
    ink_shader_destroy,
    ink_render_pass_create,
    ink_render_pass_destroy,
    ink_graphics_pipeline_create,
    ink_compute_pipeline_create,
    ink_pipeline_destroy,
    ink_frame_begin,
    ink_cmd_begin_render_pass,
    ink_cmd_next_subpass,
    ink_cmd_end_render_pass,
    ink_cmd_set_viewport,
    ink_cmd_set_scissor,
    ink_cmd_bind_pipeline,
    ink_cmd_push_constants,
    ink_cmd_bind_vb,
    ink_cmd_bind_ib,
    ink_cmd_bind_sb,
    ink_cmd_bind_ub,
    ink_cmd_bind_tex,
    ink_cmd_draw,
    ink_cmd_draw_indexed,
    ink_cmd_dispatch,
    ink_cmd_memory_barrier,
    ink_frame_end,
    NULL,
    NULL,
    ink_swapchain_create,
    ink_swapchain_resize_handle,
    ink_swapchain_destroy_handle,
    ink_swapchain_get_size,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL
};

void* sage_gpu_ink_create(const SageGpuDeviceConfig* config, const SageGpuBackendOps** out_ops) {
    InkBackend* ink = (InkBackend*)calloc(1u, sizeof(*ink));
    if (!ink) return NULL;
    ink->job_pool = config ? config->job_pool : NULL;
    ink->width = (config && config->surface_width > 0) ? config->surface_width : 960;
    ink->height = (config && config->surface_height > 0) ? config->surface_height : 540;
    ink->budget_profile = config ? config->budget_profile : SAGE_BUDGET_KUMO_128M;
    ink->warning_budget_bytes = config ? config->warning_budget_bytes : 0u;
    ink->memory_budget_bytes = (config && config->memory_budget_bytes)
                                   ? config->memory_budget_bytes
                                   : SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
    *out_ops = &kInkOps;
    return ink;
}

SageResult sage_gpu_ink_ext_info(void *raw, SageGpuBuffer bh, SageGpuTexture th,
                                 SageGpuResourceInfo *out) {
    InkBackend *ink = (InkBackend *)raw;
    uint32_t i = ink_idx(bh ? bh : th);
    if (bh) {
        if (i >= INK_MAX_BUFFERS || !ink->buffers[i].occupied || ink->buffers[i].gen != ink_gen(bh))
            return SAGE_ERR_ARGUMENT;
        out->size_bytes = ink->buffers[i].size;
        out->usage = ink->buffers[i].usage;
        out->memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    } else {
        if (i >= INK_MAX_TEXTURES || !ink->textures[i].occupied ||
            ink->textures[i].gen != ink_gen(th))
            return SAGE_ERR_ARGUMENT;
        out->size_bytes = ink->textures[i].bytes;
        out->usage = ink->textures[i].usage;
        out->width = ink->textures[i].width;
        out->height = ink->textures[i].height;
        out->depth = out->layers = 1;
        out->format = ink->textures[i].format;
        out->texture = 1;
    }
    return SAGE_OK;
}
SageResult sage_gpu_ink_ext_copy(void *raw, SageGpuBuffer sh, uint64_t so, SageGpuBuffer dh,
                                 uint64_t off, uint64_t n) {
    InkBackend *ink = (InkBackend *)raw;
    SageGpuResourceInfo s, d;
    uint32_t si = ink_idx(sh), di = ink_idx(dh);
    if (sage_gpu_ink_ext_info(raw, sh, 0, &s) != SAGE_OK ||
        sage_gpu_ink_ext_info(raw, dh, 0, &d) != SAGE_OK || so > s.size_bytes ||
        n > s.size_bytes - so || off > d.size_bytes || n > d.size_bytes - off ||
        !(s.usage & SAGE_GPU_BUFFER_TRANSFER_SRC) || !(d.usage & SAGE_GPU_BUFFER_TRANSFER_DST) ||
        (sh == dh && so < off + n && off < so + n))
        return SAGE_ERR_ARGUMENT;
    memcpy(ink->buffers[di].data + off, ink->buffers[si].data + so, (size_t)n);
    return SAGE_OK;
}
