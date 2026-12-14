/* Public C99 RHI dispatcher for sage_gpu (Vulkan 1.2 / GL 3.3 & GLES 3.1 / Ink). */
#include "sage_gpu_internal.h"
#include "sage_gpu_ext_internal.h"
#include "sage/sage_trace.h"

#include <stdlib.h>
#include <string.h>

struct SageGpuDevice {
    const SageGpuBackendOps* ops;
    void* impl;
    SageTrace *trace;
    SageTraceScope trace_frame;
    SageResult injected_submit;
    uint64_t trace_gpu_serial;
    uint64_t submitted,completed;
    int in_frame,forbid_pipeline_compile;
};

static SageGpuBackend ext_backend(SageGpuDevice *);

const char* sage_gpu_backend_name(SageGpuBackend backend) {
    switch (backend) {
        case SAGE_GPU_BACKEND_VULKAN: return "vulkan";
        case SAGE_GPU_BACKEND_GL:     return "gl";
        case SAGE_GPU_BACKEND_INK:    return "ink";
        default:                      return "auto";
    }
}

uint64_t sage_gpu_estimate_texture_bytes(SageGpuFormat format,
                                         uint32_t w,
                                         uint32_t h,
                                         uint32_t mips) {
    uint64_t base = 0u;
    if (w == 0u || h == 0u) return 0u;
    switch (format) {
        case SAGE_GPU_FORMAT_RGBA8_UNORM:
        case SAGE_GPU_FORMAT_BGRA8_UNORM:
        case SAGE_GPU_FORMAT_D24_UNORM_S8_UINT:
        case SAGE_GPU_FORMAT_D32_FLOAT:
            base = (uint64_t)w * (uint64_t)h * 4u;
            break;
        case SAGE_GPU_FORMAT_RGBA16_FLOAT:
            base = (uint64_t)w * (uint64_t)h * 8u;
            break;
        case SAGE_GPU_FORMAT_RGBA32_FLOAT:
            base = (uint64_t)w * (uint64_t)h * 16u;
            break;
        case SAGE_GPU_FORMAT_ASTC_4x4_UNORM:
            base = (uint64_t)((w + 3u) / 4u) * (uint64_t)((h + 3u) / 4u) * 16u;
            break;
        case SAGE_GPU_FORMAT_ASTC_6x6_UNORM:
            base = (uint64_t)((w + 5u) / 6u) * (uint64_t)((h + 5u) / 6u) * 16u;
            break;
        case SAGE_GPU_FORMAT_ASTC_8x8_UNORM:
            base = (uint64_t)((w + 7u) / 8u) * (uint64_t)((h + 7u) / 8u) * 16u;
            break;
        default:
            return 0u;
    }
    if (mips > 1u) base = (base * 4u) / 3u;
    return base;
}

SageGpuDeviceConfig sage_gpu_device_config_default(void) {
    SageGpuDeviceConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.preferred_backend = SAGE_GPU_BACKEND_AUTO;
    cfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    cfg.surface_width = 960;
    cfg.surface_height = 540;
    cfg.vsync = 1;
    cfg.memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
    return cfg;
}

SageGpuDevice* sage_gpu_device_create(const SageGpuDeviceConfig* input_config) {
    SageGpuDeviceConfig cfg = input_config ? *input_config : sage_gpu_device_config_default();
    const SageGpuBackendOps* ops = NULL;
    void* impl = NULL;
    SageGpuDevice* dev;

    if (cfg.memory_budget_bytes == 0u) {
        if (cfg.budget_profile == SAGE_BUDGET_UNLIMITED) {
            cfg.memory_budget_bytes = SAGE_GPU_MEMORY_BUDGET_UNLIMITED;
        } else if (cfg.budget_profile == SAGE_BUDGET_AUTHORING) {
            cfg.memory_budget_bytes = SAGE_GPU_AUTHORING_DEFAULT_MEMORY_BUDGET_BYTES;
        } else {
            cfg.memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
        }
    }

    switch (cfg.preferred_backend) {
        case SAGE_GPU_BACKEND_VULKAN:
            impl = sage_gpu_vk_create(&cfg, &ops);
            break;
        case SAGE_GPU_BACKEND_GL:
            impl = sage_gpu_gl_create(&cfg, &ops);
            break;
        case SAGE_GPU_BACKEND_INK:
            impl = sage_gpu_ink_create(&cfg, &ops);
            break;
        case SAGE_GPU_BACKEND_AUTO:
        default:
            impl = sage_gpu_vk_create(&cfg, &ops);
            if (!impl) impl = sage_gpu_gl_create(&cfg, &ops);
            if (!impl) impl = sage_gpu_ink_create(&cfg, &ops);
            break;
    }

    if (!impl || !ops) return NULL;
    dev = (SageGpuDevice*)calloc(1u, sizeof(*dev));
    if (!dev) {
        ops->destroy(impl);
        return NULL;
    }
    dev->ops = ops;
    dev->impl = impl;
    return dev;
}

void sage_gpu_device_destroy(SageGpuDevice* device) {
    if (!device) return;
    (void)sage_trace_end(&device->trace_frame,SAGE_ERR_RENDER);
    if (device->ops && device->ops->destroy) device->ops->destroy(device->impl);
    free(device);
}

void sage_gpu_device_info(const SageGpuDevice* device, SageGpuInfo* out_info) {
    if (!out_info) return;
    if (!device || !device->ops) {
        memset(out_info, 0, sizeof(*out_info));
        return;
    }
    device->ops->get_info(device->impl, out_info);
}

SageResult sage_gpu_device_wait_idle(SageGpuDevice* device) {
    if(!device || device->in_frame)return SAGE_ERR_ARGUMENT;
    SageResult r=device->ops->wait_idle(device->impl); if(r==SAGE_OK)device->completed=device->submitted; return r;
}

SageResult sage_gpu_swapchain_resize(SageGpuDevice* device, int32_t w, int32_t h, int32_t vsync) {
    if (!device || w <= 0 || h <= 0) return SAGE_ERR_ARGUMENT;
    return device->ops->swapchain_resize(device->impl, w, h, vsync);
}

SageResult sage_gpu_swapchain_create(SageGpuDevice* device,
                                     const SageGpuSwapchainDesc* desc,
                                     SageGpuSwapchain* out_swapchain) {
    if (!device || !desc || !out_swapchain) return SAGE_ERR_ARGUMENT;
    *out_swapchain = SAGE_GPU_INVALID_HANDLE;
    if (!device->ops->swapchain_create) return SAGE_ERR_NOT_FOUND;
    return device->ops->swapchain_create(device->impl, desc, out_swapchain);
}

SageResult sage_gpu_swapchain_resize_handle(SageGpuDevice* device,
                                            SageGpuSwapchain swapchain,
                                            int32_t width,
                                            int32_t height,
                                            int32_t vsync) {
    if (!device || swapchain == SAGE_GPU_INVALID_HANDLE || width <= 0 || height <= 0)
        return SAGE_ERR_ARGUMENT;
    if (!device->ops->swapchain_resize_handle) return SAGE_ERR_NOT_FOUND;
    return device->ops->swapchain_resize_handle(device->impl, swapchain, width, height, vsync);
}

void sage_gpu_swapchain_destroy(SageGpuDevice* device, SageGpuSwapchain swapchain) {
    if (device && swapchain != SAGE_GPU_INVALID_HANDLE && device->ops->swapchain_destroy) {
        device->ops->swapchain_destroy(device->impl, swapchain);
    }
}

SageResult sage_gpu_swapchain_get_size(const SageGpuDevice* device,
                                       SageGpuSwapchain swapchain,
                                       int32_t* out_width,
                                       int32_t* out_height) {
    if (!device || swapchain == SAGE_GPU_INVALID_HANDLE) return SAGE_ERR_ARGUMENT;
    if (!device->ops->swapchain_get_size) return SAGE_ERR_NOT_FOUND;
    return device->ops->swapchain_get_size(device->impl, swapchain, out_width, out_height);
}

SageResult sage_gpu_vk_get_interop_info(const SageGpuDevice* device,
                                        SageGpuVkInteropInfo* out_info) {
    if (!device || !out_info) return SAGE_ERR_ARGUMENT;
    memset(out_info, 0, sizeof(*out_info));
    if (!device->ops->vk_get_interop_info) return SAGE_ERR_NOT_FOUND;
    return device->ops->vk_get_interop_info(device->impl, out_info);
}

SageResult sage_gpu_vk_get_texture_interop(const SageGpuDevice* device,
                                           SageGpuTexture texture,
                                           SageGpuVkTextureInteropInfo* out_info) {
    if (!device || texture == SAGE_GPU_INVALID_HANDLE || !out_info) return SAGE_ERR_ARGUMENT;
    memset(out_info, 0, sizeof(*out_info));
    if (!device->ops->vk_get_texture_interop) return SAGE_ERR_NOT_FOUND;
    return device->ops->vk_get_texture_interop(device->impl, texture, out_info);
}

SageResult sage_gpu_vk_get_sampler_interop(const SageGpuDevice* device,
                                           SageGpuSampler sampler,
                                           SageGpuVkSamplerInteropInfo* out_info) {
    if (!device || sampler == SAGE_GPU_INVALID_HANDLE || !out_info) return SAGE_ERR_ARGUMENT;
    memset(out_info, 0, sizeof(*out_info));
    if (!device->ops->vk_get_sampler_interop) return SAGE_ERR_NOT_FOUND;
    return device->ops->vk_get_sampler_interop(device->impl, sampler, out_info);
}

SageResult sage_gpu_texture_transition_for_sampling(SageGpuDevice* device,
                                                    SageGpuTexture texture) {
    if (!device || texture == SAGE_GPU_INVALID_HANDLE) return SAGE_ERR_ARGUMENT;
    if (!device->ops->texture_transition_for_sampling) return SAGE_OK;
    return device->ops->texture_transition_for_sampling(device->impl, texture);
}

SageResult sage_gpu_cmd_invoke_native_pass_hook(SageGpuDevice* device,
                                                SageGpuNativePassHookFn hook,
                                                void* user_data) {
    if (!device || !hook) return SAGE_ERR_ARGUMENT;
    if (!device->ops->cmd_invoke_native_pass_hook) return SAGE_ERR_NOT_FOUND;
    return device->ops->cmd_invoke_native_pass_hook(device->impl, device, hook, user_data);
}

SageResult sage_gpu_buffer_create(SageGpuDevice* d, const SageGpuBufferDesc* desc, SageGpuBuffer* out) {
    return d ? d->ops->buffer_create(d->impl, desc, out) : SAGE_ERR_ARGUMENT;
}
void sage_gpu_buffer_destroy(SageGpuDevice* d, SageGpuBuffer b) {
    if (d && b) d->ops->buffer_destroy(d->impl, b);
}
SageResult sage_gpu_buffer_upload(SageGpuDevice* d, SageGpuBuffer b, uint64_t off, const void* data, uint64_t sz) {
    return d ? d->ops->buffer_upload(d->impl, b, off, data, sz) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_buffer_readback(SageGpuDevice* d, SageGpuBuffer b, uint64_t off, void* out, uint64_t sz) {
    return d ? d->ops->buffer_readback(d->impl, b, off, out, sz) : SAGE_ERR_ARGUMENT;
}

SageResult sage_gpu_texture_create(SageGpuDevice* d, const SageGpuTextureDesc* desc, SageGpuTexture* out) {
    return d ? d->ops->texture_create(d->impl, desc, out) : SAGE_ERR_ARGUMENT;
}
void sage_gpu_texture_destroy(SageGpuDevice* d, SageGpuTexture t) {
    if (d && t) d->ops->texture_destroy(d->impl, t);
}
SageResult sage_gpu_texture_upload(SageGpuDevice* d, SageGpuTexture t, const void* data, size_t sz) {
    return d ? d->ops->texture_upload(d->impl, t, data, sz) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_texture_upload_mip(SageGpuDevice* d, SageGpuTexture t, uint32_t mip_level, const void* data, size_t sz) {
    if (!d) return SAGE_ERR_ARGUMENT;
    if (d->ops->texture_upload_mip) return d->ops->texture_upload_mip(d->impl, t, mip_level, data, sz);
    return (mip_level == 0u) ? d->ops->texture_upload(d->impl, t, data, sz) : SAGE_OK;
}
SageResult sage_gpu_texture_readback_rgba8(SageGpuDevice* d, SageGpuTexture t, uint8_t* out, int32_t stride) {
    return d ? d->ops->texture_readback_rgba8(d->impl, t, out, stride) : SAGE_ERR_ARGUMENT;
}

SageResult sage_gpu_sampler_create(SageGpuDevice* d, const SageGpuSamplerDesc* desc, SageGpuSampler* out) {
    return d ? d->ops->sampler_create(d->impl, desc, out) : SAGE_ERR_ARGUMENT;
}
void sage_gpu_sampler_destroy(SageGpuDevice* d, SageGpuSampler s) {
    if (d && s) d->ops->sampler_destroy(d->impl, s);
}

SageResult sage_gpu_shader_create(SageGpuDevice* d, const SageGpuShaderDesc* desc, SageGpuShader* out) {
    if(!d)return SAGE_ERR_ARGUMENT;
    if(d->in_frame && d->forbid_pipeline_compile)return SAGE_ERR_BUSY;
    SageTraceScope scope=sage_trace_begin(d->trace,SAGE_TRACE_SHADER,"shader.create.cpu",0);
    SageResult result=d->ops->shader_create(d->impl,desc,out);
    (void)sage_trace_end(&scope,result); return result;
}
void sage_gpu_shader_destroy(SageGpuDevice* d, SageGpuShader s) {
    if (d && s) d->ops->shader_destroy(d->impl, s);
}

SageResult sage_gpu_render_pass_create(SageGpuDevice* d, const SageGpuRenderPassDesc* desc, SageGpuRenderPass* out) {
    return d ? d->ops->render_pass_create(d->impl, desc, out) : SAGE_ERR_ARGUMENT;
}
void sage_gpu_render_pass_destroy(SageGpuDevice* d, SageGpuRenderPass p) {
    if (d && p) d->ops->render_pass_destroy(d->impl, p);
}

SageResult sage_gpu_graphics_pipeline_create(SageGpuDevice* d, const SageGpuGraphicsPipelineDesc* desc, SageGpuPipeline* out) {
    if(!d)return SAGE_ERR_ARGUMENT;
    if(d->in_frame && d->forbid_pipeline_compile)return SAGE_ERR_BUSY;
    SageTraceScope scope=sage_trace_begin(d->trace,SAGE_TRACE_SHADER,"pipeline.graphics.create.cpu",0);
    SageResult result=d->ops->graphics_pipeline_create(d->impl,desc,out);
    (void)sage_trace_end(&scope,result); return result;
}
SageResult sage_gpu_compute_pipeline_create(SageGpuDevice* d, const SageGpuComputePipelineDesc* desc, SageGpuPipeline* out) {
    if(!d)return SAGE_ERR_ARGUMENT;
    if(d->in_frame && d->forbid_pipeline_compile)return SAGE_ERR_BUSY;
    SageTraceScope scope=sage_trace_begin(d->trace,SAGE_TRACE_SHADER,"pipeline.compute.create.cpu",0);
    SageResult result=d->ops->compute_pipeline_create(d->impl,desc,out);
    (void)sage_trace_end(&scope,result); return result;
}
void sage_gpu_pipeline_destroy(SageGpuDevice* d, SageGpuPipeline p) {
    if (d && p) d->ops->pipeline_destroy(d->impl, p);
}

SageResult sage_gpu_frame_begin(SageGpuDevice* d) {
    if(!d)return SAGE_ERR_ARGUMENT;
    SageResult result=d->ops->frame_begin(d->impl);
    if(result==SAGE_OK) { if(ext_backend(d)!=SAGE_GPU_BACKEND_GL)d->completed=d->submitted; d->in_frame=1; }
    if(result==SAGE_OK)d->trace_frame=sage_trace_begin(d->trace,SAGE_TRACE_CPU,"gpu.submit_present.cpu",0);
    return result;
}
SageResult sage_gpu_cmd_begin_render_pass(SageGpuDevice* d, const SageGpuRenderPassBegin* info) {
    return d ? d->ops->cmd_begin_render_pass(d->impl, info) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_next_subpass(SageGpuDevice* d) {
    return d ? d->ops->cmd_next_subpass(d->impl) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_end_render_pass(SageGpuDevice* d) {
    return d ? d->ops->cmd_end_render_pass(d->impl) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_set_viewport(SageGpuDevice* d, float x, float y, float w, float h) {
    return d ? d->ops->cmd_set_viewport(d->impl, x, y, w, h) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_set_scissor(SageGpuDevice* d, int32_t x, int32_t y, int32_t w, int32_t h) {
    return d ? d->ops->cmd_set_scissor(d->impl, x, y, w, h) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_bind_pipeline(SageGpuDevice* d, SageGpuPipeline p) {
    return d ? d->ops->cmd_bind_pipeline(d->impl, p) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_push_constants(SageGpuDevice* d, const void* data, uint32_t sz) {
    return d ? d->ops->cmd_push_constants(d->impl, data, sz) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_bind_vertex_buffer(SageGpuDevice* d, SageGpuBuffer b, uint64_t off) {
    return d ? d->ops->cmd_bind_vertex_buffer(d->impl, b, off) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_bind_index_buffer(SageGpuDevice* d, SageGpuBuffer b, uint64_t off, SageGpuIndexType t) {
    return d ? d->ops->cmd_bind_index_buffer(d->impl, b, off, t) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_bind_storage_buffer(SageGpuDevice* d, uint32_t bind, SageGpuBuffer b) {
    return d ? d->ops->cmd_bind_storage_buffer(d->impl, bind, b) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_bind_uniform_buffer(SageGpuDevice* d, uint32_t bind, SageGpuBuffer b) {
    return d ? d->ops->cmd_bind_uniform_buffer(d->impl, bind, b) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_bind_texture(SageGpuDevice* d, uint32_t bind, SageGpuTexture t, SageGpuSampler s) {
    return d ? d->ops->cmd_bind_texture(d->impl, bind, t, s) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_draw(SageGpuDevice* d, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    return d ? d->ops->cmd_draw(d->impl, vc, ic, fv, fi) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_draw_indexed(SageGpuDevice* d, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo, uint32_t finst) {
    return d ? d->ops->cmd_draw_indexed(d->impl, ic, inst, fi, vo, finst) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_dispatch(SageGpuDevice* d, uint32_t gx, uint32_t gy, uint32_t gz) {
    return d ? d->ops->cmd_dispatch(d->impl, gx, gy, gz) : SAGE_ERR_ARGUMENT;
}
SageResult sage_gpu_cmd_memory_barrier(SageGpuDevice* d) {
    if (!d) return SAGE_ERR_ARGUMENT;
    return d->ops->cmd_memory_barrier ? d->ops->cmd_memory_barrier(d->impl) : SAGE_OK;
}
SageResult sage_gpu_tlas_build_triangles(SageGpuDevice* d,
                                         SageGpuBuffer vertex_buffer,
                                         uint32_t vertex_count,
                                         uint32_t vertex_stride_bytes,
                                         SageGpuBuffer index_buffer,
                                         uint32_t triangle_count,
                                         SageGpuAccelStruct* out_tlas,
                                         uint64_t* out_gpu_bytes) {
    if (!d || !out_tlas) return SAGE_ERR_ARGUMENT;
    *out_tlas = SAGE_GPU_INVALID_HANDLE;
    if (out_gpu_bytes) *out_gpu_bytes = 0u;
    if (!d->ops->tlas_build_triangles) return SAGE_ERR_NOT_FOUND;
    return d->ops->tlas_build_triangles(d->impl, vertex_buffer, vertex_count, vertex_stride_bytes,
                                        index_buffer, triangle_count, out_tlas, out_gpu_bytes);
}
void sage_gpu_tlas_destroy(SageGpuDevice* d, SageGpuAccelStruct tlas) {
    if (d && tlas && d->ops->tlas_destroy) d->ops->tlas_destroy(d->impl, tlas);
}
SageResult sage_gpu_cmd_bind_accel_struct(SageGpuDevice* d,
                                          uint32_t binding,
                                          SageGpuAccelStruct tlas) {
    if (!d) return SAGE_ERR_ARGUMENT;
    if (!d->ops->cmd_bind_accel_struct) return SAGE_ERR_NOT_FOUND;
    return d->ops->cmd_bind_accel_struct(d->impl, binding, tlas);
}
SageResult sage_gpu_frame_end(SageGpuDevice* d) {
    if(!d)return SAGE_ERR_ARGUMENT;
    SageResult result=d->ops->frame_end(d->impl);
    if(d->in_frame) { ++d->submitted; d->in_frame=0; }
    SageTraceEvent event=d->trace_frame.event;
    if(d->injected_submit!=SAGE_OK) {
        result=d->injected_submit; d->injected_submit=SAGE_OK;
        SageTraceEvent fault; memset(&fault,0,sizeof(fault)); fault.timestamp_ns=sage_trace_now(d->trace);
        fault.category=SAGE_TRACE_FAULT; fault.kind=SAGE_TRACE_INSTANT; fault.status=result;
        fault.thread_index=SAGE_TRACE_AUTO_THREAD; strcpy(fault.name,"submit_failure_injected");
        if(d->trace)(void)sage_trace_record(d->trace,&fault);
    }
    if(d->trace_frame.trace) {
        uint64_t end=sage_trace_now(d->trace); SageGpuInfo info;
        memset(&info,0,sizeof(info)); d->ops->get_info(d->impl,&info);
        (void)sage_trace_end(&d->trace_frame,result);
        (void)sage_trace_counter(d->trace,SAGE_TRACE_ALLOCATION,"gpu.resident_bytes",info.memory_used_bytes);
        SageTraceGpuInfo native;
        memset(&native,0,sizeof(native));
        if(sage_gpu_trace_info(d,&native,sizeof(native))==SAGE_OK && native.timestamp_serial>d->trace_gpu_serial) {
            d->trace_gpu_serial=native.timestamp_serial;
            event.parent_id=event.correlation_id; event.correlation_id=0;
            event.category=SAGE_TRACE_GPU; event.thread_index=SAGE_TRACE_MAX_LANES;
            event.kind=SAGE_TRACE_COUNTER; event.timestamp_ns=end; event.duration_ns=0;
            event.clock_source=SAGE_TRACE_GPU_CPU_ANCHOR; event.uncertainty_ns=UINT64_MAX;
            event.value=native.native_gpu_duration_ns; event.status=result;
            strcpy(event.name,"gpu.completed_duration_ns");
            (void)sage_trace_record(d->trace,&event);
        }
    }
    return result;
}

SageResult sage_gpu_pipeline_cache_load(SageGpuDevice* d, const void* data, size_t size_bytes) {
    if (!d) return SAGE_ERR_ARGUMENT;
    if (!d->ops->pipeline_cache_load) return SAGE_OK;
    return d->ops->pipeline_cache_load(d->impl, data, size_bytes);
}

SageResult sage_gpu_pipeline_cache_save(SageGpuDevice* d, void* out_data, size_t cap, size_t* out_size) {
    if (!d || !out_size) return SAGE_ERR_ARGUMENT;
    *out_size = 0u;
    if (!d->ops->pipeline_cache_save) return SAGE_OK;
    return d->ops->pipeline_cache_save(d->impl, out_data, cap, out_size);
}

SageResult sage_gpu_set_trace(SageGpuDevice *d,SageTrace *trace) {
    if(!d)return SAGE_ERR_ARGUMENT;
    if(d->trace_frame.trace)return SAGE_ERR_BUSY;
    d->trace=trace; d->trace_gpu_serial=0; return SAGE_OK;
}
SageResult sage_gpu_inject_submit_failure(SageGpuDevice *d,SageResult error) {
    if(!d || (error!=SAGE_OK && error!=SAGE_ERR_RENDER))return SAGE_ERR_ARGUMENT;
    d->injected_submit=error; return SAGE_OK;
}

void sage_gpu_vk_trace_info(const void *,SageTraceGpuInfo *);
SageResult sage_gpu_trace_info(const SageGpuDevice *device,SageTraceGpuInfo *out,size_t size) {
    SageGpuInfo info;
    if(!device || !out || size<sizeof(*out))return SAGE_ERR_ARGUMENT;
    memset(out,0,sizeof(*out)); device->ops->get_info(device->impl,&info);
    if(info.backend!=SAGE_GPU_BACKEND_VULKAN)return SAGE_ERR_UNSUPPORTED;
    sage_gpu_vk_trace_info(device->impl,out); return SAGE_OK;
}

static SageGpuBackend ext_backend(SageGpuDevice *d) {
    SageGpuInfo info;
    memset(&info, 0, sizeof(info));
    if (d)
        d->ops->get_info(d->impl, &info);
    return info.backend;
}
SageResult sage_gpu_submission_poll(SageGpuDevice *d, uint64_t serial, int32_t *done) {
    int32_t ready = 0;
    SageResult r = SAGE_OK;
    if (!d || !done || serial > d->submitted)
        return SAGE_ERR_ARGUMENT;
    *done = 0;
    if (ext_backend(d) == SAGE_GPU_BACKEND_VULKAN && !d->in_frame && d->submitted > d->completed) {
        r = sage_gpu_vk_ext_poll(d->impl, &ready);
        if (r != SAGE_OK)
            return r;
        if (ready)
            d->completed = d->submitted;
    } else if (ext_backend(d) == SAGE_GPU_BACKEND_INK)
        d->completed = d->submitted;
    *done = serial <= d->completed;
    return SAGE_OK;
}
uint64_t sage_gpu_submission_next(const SageGpuDevice *d) { return d ? d->submitted + 1 : 0; }
SageResult sage_gpu_pipeline_recording_policy(SageGpuDevice *d, int32_t forbid, int32_t *old) {
    if (!d || d->in_frame)
        return SAGE_ERR_BUSY;
    if (old)
        *old = d->forbid_pipeline_compile;
    d->forbid_pipeline_compile = forbid != 0;
    return SAGE_OK;
}
SageResult sage_gpu_capabilities(SageGpuDevice *d, SageGpuCapabilities *out, size_t size) {
    uint8_t uuid[16];
    int32_t done;
    if (!d || !out || size < sizeof(*out))
        return SAGE_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    out->abi_version = SAGE_GPU_EXT_ABI_VERSION;
    if (ext_backend(d) == SAGE_GPU_BACKEND_VULKAN) {
        SageResult r = sage_gpu_vk_ext_caps(d->impl, out, uuid);
        if (r != SAGE_OK)
            return r;
    }
    if (sage_gpu_submission_poll(d, d->submitted, &done) != SAGE_OK &&
        ext_backend(d) == SAGE_GPU_BACKEND_VULKAN)
        (void)sage_gpu_vk_ext_caps(d->impl, out, uuid);
    out->submitted = d->submitted;
    out->completed = d->completed;
    out->frame_active = d->in_frame;
    return SAGE_OK;
}
SageResult sage_gpu_resource_info(SageGpuDevice *d, SageGpuBuffer b, SageGpuTexture t,
                                  SageGpuResourceInfo *out) {
    if (!d || !out || (!!b == !!t))
        return SAGE_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (ext_backend(d) == SAGE_GPU_BACKEND_VULKAN)
        return sage_gpu_vk_ext_info(d->impl, b, t, out);
    if (ext_backend(d) == SAGE_GPU_BACKEND_INK)
        return sage_gpu_ink_ext_info(d->impl, b, t, out);
    return SAGE_ERR_UNSUPPORTED;
}
SageResult sage_gpu_texture_create_ex(SageGpuDevice *d, const SageGpuTextureDescEx *desc,
                                      SageGpuTexture *out) {
    if (!d || !desc || !out || (uint32_t)desc->type > SAGE_GPU_TEXTURE_2D_ARRAY)
        return SAGE_ERR_ARGUMENT;
    *out = 0;
    if ((desc->type == SAGE_GPU_TEXTURE_3D && desc->layers > 1) ||
        (desc->type != SAGE_GPU_TEXTURE_3D && desc->depth > 1) ||
        (desc->type == SAGE_GPU_TEXTURE_2D && desc->layers > 1))
        return SAGE_ERR_ARGUMENT;
    if (ext_backend(d) == SAGE_GPU_BACKEND_VULKAN)
        return sage_gpu_vk_ext_texture(d->impl, desc, out);
    if (desc->type != SAGE_GPU_TEXTURE_2D)
        return SAGE_ERR_UNSUPPORTED;
    return sage_gpu_texture_create(d, &desc->base, out);
}
SageResult sage_gpu_buffer_create_local(SageGpuDevice *d, const SageGpuBufferDesc *desc,
                                        SageGpuBuffer *out) {
    if (!d || !desc || !out)
        return SAGE_ERR_ARGUMENT;
    *out = 0;
    if (desc->initial_data)
        return SAGE_ERR_ARGUMENT;
    if (ext_backend(d) == SAGE_GPU_BACKEND_VULKAN)
        return sage_gpu_vk_ext_local(d->impl, desc, out);
    return sage_gpu_buffer_create(d, desc, out);
}
SageResult sage_gpu_compute_pipeline_create_ex(SageGpuDevice *d,
                                               const SageGpuComputePipelineDescEx *desc,
                                               SageGpuPipeline *out) {
    if (!d || !desc || !out)
        return SAGE_ERR_ARGUMENT;
    if (d->in_frame && d->forbid_pipeline_compile)
        return SAGE_ERR_BUSY;
    if (!desc->sampled_texture_count)
        return sage_gpu_compute_pipeline_create(d, &desc->base, out);
    if (ext_backend(d) != SAGE_GPU_BACKEND_VULKAN)
        return SAGE_ERR_UNSUPPORTED;
    SageTraceScope scope =
        sage_trace_begin(d->trace, SAGE_TRACE_SHADER, "pipeline.compute.sampled.create.cpu", 0);
    SageResult r = sage_gpu_vk_ext_compute(d->impl, desc, out);
    sage_trace_end(&scope, r);
    return r;
}
SageResult sage_gpu_cmd_resource_barrier(SageGpuDevice *d, const SageGpuResourceBarrier *b) {
    SageGpuResourceInfo info;
    if (!d || !b || !d->in_frame || (b->before | b->after) & ~SAGE_GPU_ACCESS_ALL || !b->after)
        return SAGE_ERR_ARGUMENT;
    SageResult r = sage_gpu_resource_info(d, b->buffer, b->texture, &info);
    if (r != SAGE_OK)
        return r;
    if (ext_backend(d) == SAGE_GPU_BACKEND_VULKAN)
        return sage_gpu_vk_ext_barrier(d->impl, b);
    if (ext_backend(d) == SAGE_GPU_BACKEND_INK)
        return SAGE_OK;
    return SAGE_ERR_UNSUPPORTED;
}
SageResult sage_gpu_cmd_copy_buffer(SageGpuDevice *d, SageGpuBuffer src, uint64_t so,
                                    SageGpuBuffer dst, uint64_t off, uint64_t n) {
    if (!d || !d->in_frame || !n || ((so | off | n) & 3))
        return SAGE_ERR_ARGUMENT;
    if (ext_backend(d) == SAGE_GPU_BACKEND_VULKAN)
        return sage_gpu_vk_ext_copy(d->impl, src, so, dst, off, n);
    if (ext_backend(d) == SAGE_GPU_BACKEND_INK)
        return sage_gpu_ink_ext_copy(d->impl, src, so, dst, off, n);
    return SAGE_ERR_UNSUPPORTED;
}
SageResult sage_gpu_cmd_draw_indirect(SageGpuDevice *d, SageGpuBuffer b, uint64_t off,
                                      int32_t indexed) {
    if (!d || !d->in_frame || (off & 3))
        return SAGE_ERR_ARGUMENT;
    if (ext_backend(d) != SAGE_GPU_BACKEND_VULKAN)
        return SAGE_ERR_UNSUPPORTED;
    return sage_gpu_vk_ext_indirect(d->impl, b, off, indexed ? 1 : 0);
}
SageResult sage_gpu_cmd_dispatch_indirect(SageGpuDevice *d, SageGpuBuffer b, uint64_t off) {
    if (!d || !d->in_frame || (off & 3))
        return SAGE_ERR_ARGUMENT;
    if (ext_backend(d) != SAGE_GPU_BACKEND_VULKAN)
        return SAGE_ERR_UNSUPPORTED;
    return sage_gpu_vk_ext_indirect(d->impl, b, off, 2);
}
static void ext_put64(uint8_t *p, uint64_t x) {
    unsigned i;
    for (i = 0; i < 8; ++i)
        p[i] = (uint8_t)(x >> (i * 8));
}
static uint64_t ext_get64(const uint8_t *p) {
    unsigned i;
    uint64_t x = 0;
    for (i = 0; i < 8; ++i)
        x |= (uint64_t)p[i] << (i * 8);
    return x;
}
static uint64_t ext_hash(const uint8_t *p, size_t n) {
    uint64_t h = UINT64_C(14695981039346656037);
    while (n--) {
        h ^= *p++;
        h *= UINT64_C(1099511628211);
    }
    return h;
}
static SageResult ext_cache_key(SageGpuDevice *d, uint8_t key[64]) {
    SageTraceGpuInfo info;
    SageGpuCapabilities caps;
    uint8_t uuid[16];
    if (!d || d->in_frame)
        return SAGE_ERR_BUSY;
    if (ext_backend(d) != SAGE_GPU_BACKEND_VULKAN)
        return SAGE_ERR_UNSUPPORTED;
    sage_gpu_trace_info(d, &info, sizeof(info));
    sage_gpu_vk_ext_caps(d->impl, &caps, uuid);
    memset(key, 0, 64);
    memcpy(key, "SAGEPC1", 7);
    ext_put64(key + 8, SAGE_GPU_EXT_ABI_VERSION);
    ext_put64(key + 16, ((uint64_t)info.vendor_id << 32) | info.device_id);
    ext_put64(key + 24, info.driver_version_raw);
    memcpy(key + 32, uuid, 16);
    return SAGE_OK;
}
SageResult sage_gpu_cache_export(SageGpuDevice *d, void *out, size_t cap, size_t *required) {
    uint8_t key[64];
    size_t n = 0;
    SageResult r = ext_cache_key(d, key);
    if (r != SAGE_OK)
        return r;
    if (!required)
        return SAGE_ERR_ARGUMENT;
    r = sage_gpu_pipeline_cache_save(d, NULL, 0, &n);
    if (r != SAGE_OK)
        return r;
    if (n > SIZE_MAX - 64)
        return SAGE_ERR_LIMIT;
    *required = n + 64;
    if (!out)
        return SAGE_OK;
    if (cap < n + 64)
        return SAGE_ERR_LIMIT;
    r = sage_gpu_pipeline_cache_save(d, (uint8_t *)out + 64, cap - 64, &n);
    if (r != SAGE_OK)
        return r;
    ext_put64(key + 48, n);
    ext_put64(key + 56, ext_hash((uint8_t *)out + 64, n));
    memcpy(out, key, 64);
    return SAGE_OK;
}
SageResult sage_gpu_cache_import(SageGpuDevice *d, const void *data, size_t n) {
    uint8_t key[64];
    const uint8_t *p = (const uint8_t *)data;
    SageResult r = ext_cache_key(d, key);
    if (r != SAGE_OK)
        return r;
    if (!p || n < 64 || memcmp(p, key, 48) || ext_get64(p + 48) != n - 64 ||
        ext_get64(p + 56) != ext_hash(p + 64, n - 64))
        return SAGE_ERR_ARGUMENT;
    return sage_gpu_pipeline_cache_load(d, p + 64, n - 64);
}
