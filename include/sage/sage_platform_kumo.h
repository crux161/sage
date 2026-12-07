/* SPDX-License-Identifier: Apache-2.0 */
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
 * Creates a standalone KUMO/relibc-compatible Ink bring-up platform backed by
 * `clock_gettime(CLOCK_MONOTONIC)` and an internal RGBA8 capture buffer (zero
 * SDL / windowing dependencies). Used for M12 Phase 1 bring-up on KUMO QEMU /
 * RK3588 and golden-frame parity verification before enabling PanVK Vulkan 1.2.
 */
SagePlatform* sage_platform_kumo_ink_create(int32_t width,
                                            int32_t height,
                                            const SageAllocator* allocator);

/*
 * Returns the CRC32 golden-frame hash of the most recent RGBA8 frame presented
 * through `sage_platform_kumo_ink_create()`, plus presented frame count.
 */
uint32_t sage_platform_kumo_golden_crc32(const SagePlatform* platform,
                                         uint64_t* out_frames_presented);

/*
 * Returns the device memory budget reported by `nimbus_gpu_budget_bytes()` for
 * a KUMO platform (contract R21), or 0 if not a KUMO GPU platform.
 */
uint64_t sage_platform_kumo_budget_bytes(const SagePlatform* platform);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PLATFORM_KUMO_H */
