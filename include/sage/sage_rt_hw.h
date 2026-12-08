/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M13 Hardware Ray Tracing & RK3588 NPU Denoiser Plugins (sage_rt_hw.h).
 *
 * Pure C99 public header — zero Vulkan, Metal, CUDA, or OS headers exposed.
 * Drops hardware-accelerated backends directly behind M8.5's SageRayTracerOps
 * and SageDenoiserOps C99 boundaries without rewriting scene/SSR/lighting code:
 *
 *   - Tier 2 · sage_rt_vk_hw    : Arm Immortalis-G720 & Desktop Vulkan
 *                                 VK_KHR_acceleration_structure + VK_KHR_ray_query
 *   - Tier 3 · sage_rt_metal    : Native Apple Silicon Metal 3 HW RT
 *                                 (MTLAccelerationStructure + inline intersector)
 *   - Tier 4 · sage_rt_cuda     : NVIDIA CUDA / OptiX interop + unbiased multi-SPP
 *                                 path-traced visual ground truth reference
 *   - Denoise · sage_denoise_npu: RK3588 6 TOPS NPU 1-frame async DMA VMO INT8
 *                                 denoiser (<nimbus/npu.h> / RKNN / INT8 oracle)
 */
#ifndef SAGE_RT_HW_H
#define SAGE_RT_HW_H

#include <stddef.h>
#include <stdint.h>

#include "sage_denoise.h"
#include "sage_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Backend Registration (Plugs into sage_rt_register_backend / sage_denoise)
 * =========================================================================*/

/* Registers Tier 2: Native Vulkan VK_KHR_acceleration_structure + VK_KHR_ray_query
 * (activates on GPUs advertising has_ray_query with a shaders/rt_rayquery SPIR-V module). */
SageResult sage_rt_vk_hw_register(void);

/* Registers Tier 3: Native Apple Silicon Metal 3 HW RT (available on Apple hosts). */
SageResult sage_rt_metal_register(void);

/* Registers Tier 4: NVIDIA CUDA device path tracer (when built with SAGE_HAVE_CUDA)
 * with honest host CPU reference fallback (reporting CPU_REF / 0 GPU bytes) otherwise. */
SageResult sage_rt_cuda_register(void);

/* Registers RK3588 6 TOPS NPU 1-frame async DMA VMO INT8 denoiser offload. */
SageResult sage_denoise_npu_register(void);

/* Convenience: registers all compiled M13 HW RT & NPU backends at startup. */
void sage_rt_hw_register_all(void);

/* =========================================================================
 * Runtime Hardware Capability Queries
 * =========================================================================*/
typedef struct SageRtHwCaps {
    int32_t vk_ray_query_available;
    int32_t metal_rt_available;
    int32_t metal_hw_raytracing; /* 1 = Apple M3/M4+ HW RTU, 0 = M1/M2 compute */
    int32_t cuda_driver_available;
    int32_t npu_hw_available;    /* 1 = <nimbus/npu.h> or RKNN hw, 0 = INT8 oracle */
    char metal_device_name[128];
    char cuda_device_name[128];
    char npu_driver_name[64];
} SageRtHwCaps;

void sage_rt_hw_query_caps(const SageGpuDevice* gpu, SageRtHwCaps* out_caps);

/* =========================================================================
 * Shared Triangle Tessellator for HW BLAS/TLAS (VK_KHR_AS & Metal 3 AS)
 * =========================================================================*/
typedef struct SageRtHwTriVertex {
    float pos[3];
    float pad;
} SageRtHwTriVertex;

typedef struct SageRtHwTriMeta {
    float normal[4];        /* xyz = geometric normal, w = 1-based material_index (0 = legacy inline) */
    float albedo_rough[4];  /* rgb = albedo, w = roughness */
    float emissive_meta[4]; /* rgb = emissive, w = metallic */
    float sphere_geo[4];    /* xyz = sphere center, w = sphere radius (>0 => analytic smooth normal) */
} SageRtHwTriMeta;

typedef struct SageRtHwMeshBlob {
    SageAllocator allocator;
    SageRtHwTriVertex* vertices;
    uint32_t vertex_count;
    uint32_t* indices;
    uint32_t index_count;
    SageRtHwTriMeta* tri_meta; /* index_count / 3 entries */
    uint32_t triangle_count;
    uint64_t estimated_blas_bytes;
} SageRtHwMeshBlob;

/*
 * Converts all primitives in a SageRtScene (triangles, AABB boxes, spheres)
 * into a flat triangle mesh + per-triangle material table for hardware BLAS/TLAS
 * construction on VK_KHR_acceleration_structure and Metal 3 MTLAccelerationStructure.
 */
SageResult sage_rt_hw_tessellate_scene(const SageRtScene* scene,
                                       const SageAllocator* allocator,
                                       SageRtHwMeshBlob* out_blob);
void sage_rt_hw_mesh_blob_free(SageRtHwMeshBlob* blob);

/* =========================================================================
 * CUDA integration host-reference sample configuration (1..4096)
 * =========================================================================*/
void sage_rt_cuda_set_spp(uint32_t samples_per_pixel);
uint32_t sage_rt_cuda_get_spp(void);

/* =========================================================================
 * Quantitative Visual Parity Verification (RMSE & PSNR in dB)
 * =========================================================================*/
void sage_rt_hw_compare_psnr(const float* hdr_rgba_a,
                             const float* hdr_rgba_b,
                             uint32_t width,
                             uint32_t height,
                             float* out_rmse,
                             float* out_psnr_db);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_RT_HW_H */
