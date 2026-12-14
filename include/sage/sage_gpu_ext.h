/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_GPU_EXT_H
#define SAGE_GPU_EXT_H
/* M33 opt-in extensions. Existing SDK structs retain their ABI. Single owner,
 * one submission queue; no concurrent RHI mutation. Completion serials are
 * device-local monotonically increasing fence values, not timeline semaphores. */
#include "sage_gpu.h"
#include "sage_platform.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_GPU_EXT_ABI_VERSION 1u
#define SAGE_GPU_BUFFER_INDIRECT (1u << 7)
typedef enum SageGpuAccess {
    SAGE_GPU_ACCESS_NONE = 0,
    SAGE_GPU_ACCESS_SAMPLED = 1u << 0,
    SAGE_GPU_ACCESS_STORAGE_READ = 1u << 1,
    SAGE_GPU_ACCESS_STORAGE_WRITE = 1u << 2,
    SAGE_GPU_ACCESS_COLOR_READ = 1u << 3,
    SAGE_GPU_ACCESS_COLOR_WRITE = 1u << 4,
    SAGE_GPU_ACCESS_DEPTH_READ = 1u << 5,
    SAGE_GPU_ACCESS_DEPTH_WRITE = 1u << 6,
    SAGE_GPU_ACCESS_TRANSFER_READ = 1u << 7,
    SAGE_GPU_ACCESS_TRANSFER_WRITE = 1u << 8,
    SAGE_GPU_ACCESS_INDIRECT = 1u << 9,
    SAGE_GPU_ACCESS_VERTEX = 1u << 10,
    SAGE_GPU_ACCESS_INDEX = 1u << 11,
    SAGE_GPU_ACCESS_UNIFORM = 1u << 12,
    SAGE_GPU_ACCESS_HOST_READ = 1u << 13,
    SAGE_GPU_ACCESS_HOST_WRITE = 1u << 14
} SageGpuAccess;
#define SAGE_GPU_ACCESS_WRITES                                                                     \
    (SAGE_GPU_ACCESS_STORAGE_WRITE | SAGE_GPU_ACCESS_COLOR_WRITE | SAGE_GPU_ACCESS_DEPTH_WRITE |   \
     SAGE_GPU_ACCESS_TRANSFER_WRITE | SAGE_GPU_ACCESS_HOST_WRITE)
#define SAGE_GPU_ACCESS_ALL ((1u << 15) - 1)
typedef struct SageGpuCapabilities {
    uint32_t abi_version;
    int32_t texture_3d, texture_arrays, indirect_draw, indirect_dispatch;
    int32_t compute_sampled_textures, native_fences, native_timestamps;
    int32_t asynchronous_copy, multi_queue, bindless, storage_images;
    uint32_t max_3d_dimension, max_array_layers;
    uint64_t committed_bytes, peak_committed_bytes, allocation_count, live_allocations;
    uint64_t submitted, completed;
    int32_t device_lost, device_error, frame_active;
} SageGpuCapabilities;
typedef enum SageGpuTextureType {
    SAGE_GPU_TEXTURE_2D = 0,
    SAGE_GPU_TEXTURE_3D = 1,
    SAGE_GPU_TEXTURE_2D_ARRAY = 2
} SageGpuTextureType;
typedef struct SageGpuTextureDescEx {
    SageGpuTextureDesc base;
    SageGpuTextureType type;
    uint32_t depth, layers; /* 0 selects 1; 3D and layers>1 are mutually exclusive */
} SageGpuTextureDescEx;
typedef struct SageGpuComputePipelineDescEx {
    SageGpuComputePipelineDesc base;
    uint32_t sampled_texture_count; /* samplers first, then storage buffers */
} SageGpuComputePipelineDescEx;
/* Vulkan-compatible tightly packed indirect arguments. first_instance must be
 * zero on this portable capability tier; multi-draw is not implied. */
typedef struct SageGpuDrawArguments {
    uint32_t vertex_count, instance_count, first_vertex, first_instance;
} SageGpuDrawArguments;
typedef struct SageGpuDrawIndexedArguments {
    uint32_t index_count, instance_count, first_index;
    int32_t vertex_offset;
    uint32_t first_instance;
} SageGpuDrawIndexedArguments;
typedef struct SageGpuDispatchArguments {
    uint32_t x, y, z;
} SageGpuDispatchArguments;
typedef struct SageGpuResourceBarrier {
    SageGpuBuffer buffer;
    SageGpuTexture texture; /* exactly one */
    uint32_t before, after; /* SageGpuAccess, whole resource */
} SageGpuResourceBarrier;
typedef struct SageGpuResourceInfo {
    uint64_t size_bytes;
    uint32_t usage, width, height, depth, layers;
    SageGpuFormat format;
    SageGpuTextureType type;
    SageGpuMemoryUsage memory;
    int32_t texture;
} SageGpuResourceInfo;
SageResult sage_gpu_capabilities(SageGpuDevice *, SageGpuCapabilities *, size_t size);
SageResult sage_gpu_resource_info(SageGpuDevice *, SageGpuBuffer, SageGpuTexture,
                                  SageGpuResourceInfo *);
SageResult sage_gpu_texture_create_ex(SageGpuDevice *, const SageGpuTextureDescEx *,
                                      SageGpuTexture *);
/* Strict native device-local allocation on Vulkan; portable backends honor their
 * own CPU memory model. Upload through copy commands; no hidden upload/wait. */
SageResult sage_gpu_buffer_create_local(SageGpuDevice *, const SageGpuBufferDesc *,
                                        SageGpuBuffer *);
SageResult sage_gpu_compute_pipeline_create_ex(SageGpuDevice *,
                                               const SageGpuComputePipelineDescEx *,
                                               SageGpuPipeline *);
SageResult sage_gpu_cmd_resource_barrier(SageGpuDevice *, const SageGpuResourceBarrier *);
SageResult sage_gpu_cmd_copy_buffer(SageGpuDevice *, SageGpuBuffer src, uint64_t src_offset,
                                    SageGpuBuffer dst, uint64_t dst_offset, uint64_t size);
SageResult sage_gpu_cmd_draw_indirect(SageGpuDevice *, SageGpuBuffer, uint64_t offset,
                                      int32_t indexed);
SageResult sage_gpu_cmd_dispatch_indirect(SageGpuDevice *, SageGpuBuffer, uint64_t offset);
/* Poll never waits; 0 is complete. A future/foreign serial is rejected. A native
 * loss is sticky; recreate the device rather than reusing lost resources. */
SageResult sage_gpu_submission_poll(SageGpuDevice *, uint64_t serial, int32_t *complete);
uint64_t sage_gpu_submission_next(const SageGpuDevice *);
/* Opt-in graph policy; changes only outside a frame. Pipeline creation then
 * returns BUSY during recording. Precompile outside the graph/behind loading. */
SageResult sage_gpu_pipeline_recording_policy(SageGpuDevice *, int32_t forbid, int32_t *old);
/* Driver cache envelope: version/device/driver/cache-UUID/length/checksum. An
 * incompatible envelope is rejected before reaching the backend cache loader. */
SageResult sage_gpu_cache_export(SageGpuDevice *, void *, size_t, size_t *required);
SageResult sage_gpu_cache_import(SageGpuDevice *, const void *, size_t);

typedef struct SageGpuUploadRing SageGpuUploadRing;
typedef struct SageGpuUploadStats {
    uint64_t capacity, used, high_water, uploaded, backpressure;
    uint32_t pending;
} SageGpuUploadStats;
SageGpuUploadRing *sage_gpu_upload_ring_create(SageGpuDevice *, uint64_t capacity,
                                               uint32_t max_pending, const SageAllocator *);
/* Records a host->device copy in the current frame. Never waits or reallocates;
 * BUSY means backpressure. Reservations are protected until submission completes.
 * All sizes/offsets are multiples of four. Keep the ring alive through submit. */
SageResult sage_gpu_upload_ring_copy(SageGpuUploadRing *, SageGpuBuffer dst, uint64_t dst_offset,
                                     const void *, uint64_t size);
SageResult sage_gpu_upload_ring_collect(SageGpuUploadRing *);
void sage_gpu_upload_ring_stats(const SageGpuUploadRing *, SageGpuUploadStats *);
SageResult sage_gpu_upload_ring_destroy(SageGpuUploadRing *); /* BUSY while in flight */
#ifdef __cplusplus
}
#endif
#endif
