/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M8.5 Unified Spatio-Temporal Reconstruction & Denoiser (sage_denoise, pure C99).
 *
 * Implements Phase 3 of RT-Proposal.md behind a pluggable SageDenoiserOps
 * vtable:
 *   - SVGF CPU (sage_jobs parallelized spatiotemporal + 3-pass à-trous wavelet)
 *   - SVGF Vulkan Compute (8x8 Valhall workgroups, Mali-G610 tuned)
 *   - M13 Plug-in hook for RK3588 6 TOPS NPU async DMA VMO offload
 *     (including compact 8-byte/pixel INT8 feature tensor pack/unpack).
 */
#ifndef SAGE_DENOISE_H
#define SAGE_DENOISE_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_gpu.h"
#include "sage_jobs.h"
#include "sage_platform.h"
#include "sage_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum SageDenoiserBackendKind {
    SAGE_DENOISER_AUTO = 0,
    SAGE_DENOISER_SVGF_CPU = 1,     /* Deterministic CPU SVGF over sage_jobs */
    SAGE_DENOISER_SVGF_VK_COMP = 2, /* Vulkan Compute SVGF (8x8 WG, Mali-G610) */
    SAGE_DENOISER_NPU_RK3588 = 3    /* M13: RK3588 6 TOPS NPU async DMA offload */
} SageDenoiserBackendKind;

const char* sage_denoise_backend_name(SageDenoiserBackendKind kind);

typedef struct SageDenoiserConfig {
    SageDenoiserBackendKind preferred_backend;
    uint32_t width;
    uint32_t height;
    float temporal_alpha;       /* Default 0.14 (higher = faster response, less smoothing) */
    float phi_normal;           /* Normal edge-stopping exponent, default 32.0 */
    float phi_depth;            /* Depth edge-stopping sensitivity, default 1.5 */
    float phi_luma;             /* Luminance/variance edge-stopping, default 2.5 */
    uint32_t atrous_iterations; /* Default 3 (step sizes 1, 2, 4) */
    SageGpuDevice* gpu;         /* Optional for SVGF_VK_COMP */
    SageJobPool* job_pool;      /* Parallelizes SVGF_CPU */
    const SageShaderAssetView* compute_shader; /* Optional SPIR-V (shaders/rt_svgf) */
    int32_t enable_separated_lobes;     /* M18: 1 = denoise diffuse/specular/transmission separately when guides present */
    int32_t enable_albedo_demodulation; /* M18: 1 = demodulate diffuse/specular by BSDF albedo guides before filtering */
} SageDenoiserConfig;

typedef struct SageDenoiserStats {
    SageDenoiserBackendKind active_backend;
    uint32_t width;
    uint32_t height;
    float temporal_accept_ratio; /* Fraction of pixels accepted from history */
    float input_variance;
    float output_variance;
    uint64_t gpu_bytes_used;
    double denoise_time_ms;
} SageDenoiserStats;

/* Plug-in vtable enabling M13 RK3588 NPU (<nimbus/npu.h> / RKNN) drop-in. */
typedef struct SageDenoiserOps {
    SageDenoiserBackendKind kind;
    const char* name;
    void* (*create)(const SageDenoiserConfig* cfg, const SageAllocator* alloc);
    void (*destroy)(void* impl);
    void (*reset_history)(void* impl);
    SageResult (*denoise)(void* impl,
                          const SageRtFrameBuffers* input,
                          float* out_denoised_rgba,
                          SageDenoiserStats* out_stats);
} SageDenoiserOps;

SageResult sage_denoise_register_backend(const SageDenoiserOps* ops);

typedef struct SageDenoiser SageDenoiser;

SageDenoiserConfig sage_denoise_config_default(void);
SageDenoiser* sage_denoise_create(const SageDenoiserConfig* config, const SageAllocator* allocator);
void sage_denoise_destroy(SageDenoiser* denoiser);
void sage_denoise_reset_history(SageDenoiser* denoiser);

/*
 * Reconstructs a stable HDR RGBA image (`width * height * 4` floats) from sparse
 * noisy hybrid RT output + G-Buffer normals/depth + 2D motion vectors.
 */
SageResult sage_denoise_run(SageDenoiser* denoiser,
                            const SageRtFrameBuffers* input,
                            float* out_denoised_rgba);
void sage_denoise_get_stats(const SageDenoiser* denoiser, SageDenoiserStats* out_stats);

/*
 * Compact 8-byte/pixel INT8 feature tensor packing for RK3588 6 TOPS NPU DMA
 * offload (M13): [R, G, B, OctNx, OctNy, LogDepth, MotionX, MotionY] (~0.85 MB
 * at quarter-res 480x225).
 */
void sage_denoise_pack_npu_tensor_i8(const SageRtFrameBuffers* input, int8_t* out_tensor_8ch);
void sage_denoise_unpack_npu_rgb_i8(const int8_t* npu_rgb_3ch,
                                    uint32_t width,
                                    uint32_t height,
                                    float* out_hdr_rgba);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_DENOISE_H */
