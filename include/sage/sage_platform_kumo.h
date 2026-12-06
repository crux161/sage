/*
 * NIMBUS / KUMO Platform HAL adapter (contract v0: 031-SAGE-CONTRACT.md).
 *
 * Pure C99 header with no OS or Vulkan headers exposed. When compiled with a
 * NIMBUS SDK that ships <nimbus/gpu.h> (PLAN/031 Phase S2+), this adapter
 * bridges NimbusGpu / NimbusView into SagePlatformOps:
 *   - output_size()      -> nimbus_view_get()
 *   - present_rgba8()    -> scale/crop to view + nimbus_view_present_rgba8()
 *   - time_ns()          -> clock_gettime(CLOCK_MONOTONIC)
 *   - get_vk_proc_addr() -> nimbus_gpu_vk_proc_addr()
 *   - WSI / swapchain    -> NULL (headless offscreen per R1)
 *   - audio_attach()     -> SAGE_ERR_AUDIO
 */
#ifndef SAGE_PLATFORM_KUMO_H
#define SAGE_PLATFORM_KUMO_H

#include <stdint.h>

#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Wraps an active `NimbusGpu*` handle (obtained inside `nimbus_gpu_run`) in a
 * `SagePlatform` implementing the NIMBUS GPU contract. Returns NULL on hosts
 * built without <nimbus/gpu.h> or if `nimbus_gpu` is NULL.
 */
SagePlatform* sage_platform_kumo_create(void* nimbus_gpu, const SageAllocator* allocator);

/*
 * Returns the device memory budget reported by `nimbus_gpu_budget_bytes()` for
 * a KUMO platform (contract R21), or 0 if not a KUMO GPU platform.
 */
uint64_t sage_platform_kumo_budget_bytes(const SagePlatform* platform);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PLATFORM_KUMO_H */
