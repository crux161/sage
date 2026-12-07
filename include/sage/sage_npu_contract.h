/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M13 RK3588 6 TOPS NPU Denoiser Contract (sage_npu_contract.h).
 *
 * Pure C99 capability-scoped interface mirroring PLAN/031 (<nimbus/gpu.h>) for
 * RK3588 NPU offload (Teflon / Rocket open-source driver on KUMO/NIMBUS, or
 * optional RKNN runtime shim on Linux dev boards):
 *   - 2-slot double-buffered contiguous DMA VMO tensor ring (~1-2 MiB total at
 *     quarter-res 480x225 / 400x225) enabling 1-frame asynchronous pipelining
 *     with zero CPU copies and zero LPDDR4X stalls.
 *   - Input tensor  : [H, W, 8] INT8  (sage_denoise_pack_npu_tensor_i8)
 *   - Output tensor : [H, W, 3] INT8  (sage_denoise_unpack_npu_rgb_i8)
 */
#ifndef SAGE_NPU_CONTRACT_H
#define SAGE_NPU_CONTRACT_H

#include <stddef.h>
#include <stdint.h>

#include "sage_ecs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_NPU_RING_SLOTS 2u /* Double-buffered 1-frame async DMA VMO pipeline */
#define SAGE_NPU_IN_CHANNELS 8u
#define SAGE_NPU_OUT_CHANNELS 3u

typedef enum SageNpuDriverKind {
    SAGE_NPU_DRIVER_INT8_EMU    = 0, /* Bit-accurate INT8 fixed-point oracle (QEMU/desktop) */
    SAGE_NPU_DRIVER_NIMBUS_NPU  = 1, /* KUMO/NIMBUS <nimbus/npu.h> Teflon/Rocket capability */
    SAGE_NPU_DRIVER_LINUX_RKNN  = 2  /* Linux RK3588 librknnrt.so shim */
} SageNpuDriverKind;

typedef struct SageNpuDmaVmo {
    uint64_t vmo_handle; /* KUMO VMO capability handle or DMA-BUF fd (0 in emu) */
    int8_t* mapped_in;   /* W * H * 8 bytes, 64-byte DMA-aligned */
    int8_t* mapped_out;  /* W * H * 3 bytes, 64-byte DMA-aligned */
    size_t in_bytes;
    size_t out_bytes;
    uint64_t fence_seq;
} SageNpuDmaVmo;

typedef struct SageNpuSessionInfo {
    SageNpuDriverKind driver_kind;
    char driver_name[64];
    uint32_t tops_x10;           /* e.g. 60 = 6.0 TOPS RK3588 NPU */
    uint32_t width;
    uint32_t height;
    uint64_t total_dma_vmo_bytes;/* Sum across SAGE_NPU_RING_SLOTS */
    uint32_t pipeline_latency_frames; /* 1 frame async overlap */
    uint64_t jobs_submitted;
    uint64_t jobs_completed;
} SageNpuSessionInfo;

/* Queries the active RK3588 NPU driver path on this host/target. */
SageNpuDriverKind sage_npu_probe_driver(char* out_name, size_t name_cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_NPU_CONTRACT_H */
