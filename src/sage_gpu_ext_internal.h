#ifndef SAGE_GPU_EXT_INTERNAL_H
#define SAGE_GPU_EXT_INTERNAL_H
#include "sage/sage_gpu_ext.h"
SageResult sage_gpu_vk_ext_caps(void *, SageGpuCapabilities *, uint8_t uuid[16]);
SageResult sage_gpu_vk_ext_info(void *, SageGpuBuffer, SageGpuTexture, SageGpuResourceInfo *);
SageResult sage_gpu_vk_ext_texture(void *, const SageGpuTextureDescEx *, SageGpuTexture *);
SageResult sage_gpu_vk_ext_local(void *, const SageGpuBufferDesc *, SageGpuBuffer *);
SageResult sage_gpu_vk_ext_compute(void *, const SageGpuComputePipelineDescEx *, SageGpuPipeline *);
SageResult sage_gpu_vk_ext_barrier(void *, const SageGpuResourceBarrier *);
SageResult sage_gpu_vk_ext_copy(void *, SageGpuBuffer, uint64_t, SageGpuBuffer, uint64_t, uint64_t);
SageResult sage_gpu_vk_ext_indirect(void *, SageGpuBuffer, uint64_t, int32_t);
SageResult sage_gpu_vk_ext_poll(void *, int32_t *);
SageResult sage_gpu_ink_ext_info(void *, SageGpuBuffer, SageGpuTexture, SageGpuResourceInfo *);
SageResult sage_gpu_ink_ext_copy(void *, SageGpuBuffer, uint64_t, SageGpuBuffer, uint64_t,
                                 uint64_t);
#endif
