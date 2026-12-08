/* Internal backend dispatch contract for sage_gpu (Ink / GL / Vulkan). */
#ifndef SAGE_GPU_INTERNAL_H
#define SAGE_GPU_INTERNAL_H

#include "sage/sage_gpu.h"

typedef struct SageGpuBackendOps {
    void (*destroy)(void* impl);
    void (*get_info)(const void* impl, SageGpuInfo* out_info);
    SageResult (*wait_idle)(void* impl);
    SageResult (*swapchain_resize)(void* impl, int32_t width, int32_t height, int32_t vsync);

    SageResult (*buffer_create)(void* impl, const SageGpuBufferDesc* desc, SageGpuBuffer* out_buf);
    void (*buffer_destroy)(void* impl, SageGpuBuffer buf);
    SageResult (*buffer_upload)(void* impl, SageGpuBuffer buf, uint64_t offset, const void* data, uint64_t size);
    SageResult (*buffer_readback)(void* impl, SageGpuBuffer buf, uint64_t offset, void* out_data, uint64_t size);

    SageResult (*texture_create)(void* impl, const SageGpuTextureDesc* desc, SageGpuTexture* out_tex);
    void (*texture_destroy)(void* impl, SageGpuTexture tex);
    SageResult (*texture_upload)(void* impl, SageGpuTexture tex, const void* data, size_t size);
    SageResult (*texture_upload_mip)(void* impl, SageGpuTexture tex, uint32_t mip_level, const void* data, size_t size);
    SageResult (*texture_readback_rgba8)(void* impl, SageGpuTexture tex, uint8_t* out_rgba, int32_t stride_bytes);

    SageResult (*sampler_create)(void* impl, const SageGpuSamplerDesc* desc, SageGpuSampler* out_sampler);
    void (*sampler_destroy)(void* impl, SageGpuSampler sampler);

    SageResult (*shader_create)(void* impl, const SageGpuShaderDesc* desc, SageGpuShader* out_shader);
    void (*shader_destroy)(void* impl, SageGpuShader shader);

    SageResult (*render_pass_create)(void* impl, const SageGpuRenderPassDesc* desc, SageGpuRenderPass* out_pass);
    void (*render_pass_destroy)(void* impl, SageGpuRenderPass pass);

    SageResult (*graphics_pipeline_create)(void* impl, const SageGpuGraphicsPipelineDesc* desc, SageGpuPipeline* out_pipe);
    SageResult (*compute_pipeline_create)(void* impl, const SageGpuComputePipelineDesc* desc, SageGpuPipeline* out_pipe);
    void (*pipeline_destroy)(void* impl, SageGpuPipeline pipe);

    SageResult (*frame_begin)(void* impl);
    SageResult (*cmd_begin_render_pass)(void* impl, const SageGpuRenderPassBegin* begin_info);
    SageResult (*cmd_next_subpass)(void* impl);
    SageResult (*cmd_end_render_pass)(void* impl);
    SageResult (*cmd_set_viewport)(void* impl, float x, float y, float w, float h);
    SageResult (*cmd_set_scissor)(void* impl, int32_t x, int32_t y, int32_t w, int32_t h);
    SageResult (*cmd_bind_pipeline)(void* impl, SageGpuPipeline pipe);
    SageResult (*cmd_push_constants)(void* impl, const void* data, uint32_t size);
    SageResult (*cmd_bind_vertex_buffer)(void* impl, SageGpuBuffer buf, uint64_t offset);
    SageResult (*cmd_bind_index_buffer)(void* impl, SageGpuBuffer buf, uint64_t offset, SageGpuIndexType type);
    SageResult (*cmd_bind_storage_buffer)(void* impl, uint32_t binding, SageGpuBuffer buf);
    SageResult (*cmd_bind_uniform_buffer)(void* impl, uint32_t binding, SageGpuBuffer buf);
    SageResult (*cmd_bind_texture)(void* impl, uint32_t binding, SageGpuTexture tex, SageGpuSampler sampler);
    SageResult (*cmd_draw)(void* impl, uint32_t vcount, uint32_t icount, uint32_t first_v, uint32_t first_i);
    SageResult (*cmd_draw_indexed)(void* impl, uint32_t idx_count, uint32_t inst_count, uint32_t first_idx, int32_t v_off, uint32_t first_inst);
    SageResult (*cmd_dispatch)(void* impl, uint32_t gx, uint32_t gy, uint32_t gz);
    SageResult (*cmd_memory_barrier)(void* impl);
    SageResult (*frame_end)(void* impl);
    SageResult (*pipeline_cache_load)(void* impl, const void* data, size_t size);
    SageResult (*pipeline_cache_save)(void* impl, void* out_data, size_t cap, size_t* out_size);

    /* S1: Multi-swapchain & native Vulkan interop hooks (optional / NULL-safe). */
    SageResult (*swapchain_create)(void* impl, const SageGpuSwapchainDesc* desc, SageGpuSwapchain* out_sc);
    SageResult (*swapchain_resize_handle)(void* impl, SageGpuSwapchain sc, int32_t w, int32_t h, int32_t vsync);
    void (*swapchain_destroy)(void* impl, SageGpuSwapchain sc);
    SageResult (*swapchain_get_size)(const void* impl, SageGpuSwapchain sc, int32_t* out_w, int32_t* out_h);
    SageResult (*vk_get_interop_info)(const void* impl, SageGpuVkInteropInfo* out_info);
    SageResult (*vk_get_texture_interop)(const void* impl, SageGpuTexture tex, SageGpuVkTextureInteropInfo* out_info);
    SageResult (*vk_get_sampler_interop)(const void* impl, SageGpuSampler samp, SageGpuVkSamplerInteropInfo* out_info);
    SageResult (*texture_transition_for_sampling)(void* impl, SageGpuTexture tex);
    SageResult (*cmd_invoke_native_pass_hook)(void* impl, SageGpuDevice* dev, SageGpuNativePassHookFn hook, void* user_data);

    /* M18: Optional hardware acceleration-structure hooks (VK_KHR_acceleration_structure). */
    SageResult (*tlas_build_triangles)(void* impl, SageGpuBuffer vbuf, uint32_t vcount, uint32_t vstride,
                                       SageGpuBuffer ibuf, uint32_t tri_count,
                                       SageGpuAccelStruct* out_tlas, uint64_t* out_gpu_bytes);
    void (*tlas_destroy)(void* impl, SageGpuAccelStruct tlas);
    SageResult (*cmd_bind_accel_struct)(void* impl, uint32_t binding, SageGpuAccelStruct tlas);
} SageGpuBackendOps;

/* Backend constructors (return NULL if unavailable on this host). */
void* sage_gpu_vk_create(const SageGpuDeviceConfig* config, const SageGpuBackendOps** out_ops);
void* sage_gpu_gl_create(const SageGpuDeviceConfig* config, const SageGpuBackendOps** out_ops);
void* sage_gpu_ink_create(const SageGpuDeviceConfig* config, const SageGpuBackendOps** out_ops);

/* Shared helper: bytes per pixel / block estimation for budget accounting. */
uint64_t sage_gpu_estimate_texture_bytes(SageGpuFormat format, uint32_t w, uint32_t h, uint32_t mips);

#endif /* SAGE_GPU_INTERNAL_H */
