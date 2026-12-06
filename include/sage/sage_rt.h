/*
 * SAGE M8.5 Decoupled Hybrid Ray Tracing Architecture (sage_rt, pure C99).
 *
 * Implements the scalable hybrid ray-tracing pipeline from RT-Proposal.md
 * tuned to the Mali-G610 Odin oTRM (16-wide Valhall warps, 8x8=64 workgroups,
 * 32-byte L2-aligned BVH nodes, zero redundant shared-memory copies):
 *   - Phase 1 (Hybrid Foundation): G-Buffer + 2D Motion Vectors + Screen-Space
 *     Reflections / GI (SSR/SSGI) emitting a sparse Ray-Gen Miss Mask.
 *   - Phase 2 (Decoupled Ray Caster, SageRayTracerOps):
 *       * Tier 0 · CPU Reference (sage_jobs deterministic BVH/SDF oracle)
 *       * Tier 1 · Vulkan Compute SW-RT (RK3588 Mali-G610 SSBO BVH + SAGESDF1)
 *       * Tier 2..4 (M13 plug-ins): VK_KHR_ray_query (Immortalis-G720 / RTX),
 *         Metal 3 RT (Apple Silicon), CUDA/OptiX ground truth.
 *   - Phase 3 (Unified Reconstruction): feeds sage_denoise (SVGF / RK3588 NPU).
 */
#ifndef SAGE_RT_H
#define SAGE_RT_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_ecs.h"
#include "sage_gpu.h"
#include "sage_jobs.h"
#include "sage_platform.h"
#include "sage_render3d.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_RT_SDF_MAGIC "SAGESDF1"

typedef enum SageRtBackendKind {
    SAGE_RT_BACKEND_AUTO = 0,
    SAGE_RT_BACKEND_CPU_REF = 1,    /* Tier 0: deterministic CPU BVH/SDF oracle */
    SAGE_RT_BACKEND_VK_COMPUTE = 2, /* Tier 1: Vulkan Compute SW-BVH/SDF (RK3588 Mali-G610) */
    SAGE_RT_BACKEND_VK_HW_RQ = 3,   /* Tier 2 (M13): VK_KHR_ray_query (Immortalis-G720 / RTX) */
    SAGE_RT_BACKEND_METAL = 4,      /* Tier 3 (M13): Apple Silicon Metal 3 RT */
    SAGE_RT_BACKEND_CUDA = 5        /* Tier 4 (M13): NVIDIA CUDA / OptiX ground truth */
} SageRtBackendKind;

const char* sage_rt_backend_name(SageRtBackendKind kind);

typedef enum SageRtPrimType {
    SAGE_RT_PRIM_SPHERE = 0,
    SAGE_RT_PRIM_BOX = 1,
    SAGE_RT_PRIM_TRIANGLE = 2
} SageRtPrimType;

/*
 * std430-exact 32-byte linear BVH node (aligned to Mali-G610 L2 cache line).
 * count == 0 -> internal node (left = left_or_first, right = left_or_first + 1).
 * count >  0 -> leaf node referencing `count` primitives starting at `left_or_first`.
 */
typedef struct SageRtBvhNode {
    float aabb_min[3];
    uint32_t left_or_first;
    float aabb_max[3];
    uint32_t count;
} SageRtBvhNode;

/*
 * std430-exact 80-byte unified primitive descriptor (sphere, AABB box, or triangle).
 *   SPHERE   : v0 = (cx, cy, cz, radius)
 *   BOX      : v0 = (min_x, min_y, min_z, 0), v1 = (max_x, max_y, max_z, 0)
 *   TRIANGLE : v0 = p0, v1 = p1, v2 = p2
 */
typedef struct SageRtPrimitive {
    float v0[4];
    float v1[4];
    float v2[4];
    float albedo_roughness[4]; /* rgb = base color, w = roughness [0.04, 1] */
    float emissive_meta[4];    /* rgb = emissive, w = metallic (low bits) / type encoded in type_flags */
} SageRtPrimitive;

/* Helper encoding primitive type & metallic cleanly into emissive_meta[3]. */
static inline float sage_rt_pack_meta(SageRtPrimType type, float metallic) {
    float m = metallic < 0.0f ? 0.0f : (metallic > 0.99f ? 0.99f : metallic);
    return (float)((int)type) + m * 0.5f;
}

/* =========================================================================
 * Coarse 3D Signed Distance Field Proxy (SAGESDF1: virtual + physical split)
 * =========================================================================*/
typedef struct SageRtSdfHeader {
    char magic[8]; /* "SAGESDF1" */
    uint32_t dim_x;
    uint32_t dim_y;
    uint32_t dim_z;
    uint32_t flags;
    float aabb_min[3];
    float voxel_size_m;
    float aabb_max[3];
    uint32_t physical_bytes;
} SageRtSdfHeader;

typedef struct SageRtSdfBrick {
    SageAllocator allocator;
    SageRtSdfHeader header;
    float* distances; /* dim_x * dim_y * dim_z signed distances in meters */
} SageRtSdfBrick;

/* =========================================================================
 * Acceleration Scene (SAH Linear BVH + Optional SAGESDF1 Proxy)
 * =========================================================================*/
typedef struct SageRtScene SageRtScene;

SageRtScene* sage_rt_scene_create(uint32_t initial_capacity, const SageAllocator* allocator);
void sage_rt_scene_destroy(SageRtScene* scene);
void sage_rt_scene_clear(SageRtScene* scene);

SageResult sage_rt_scene_add_sphere(SageRtScene* scene,
                                    const float center[3],
                                    float radius,
                                    const float albedo[3],
                                    float roughness,
                                    float metallic,
                                    const float emissive[3]);
SageResult sage_rt_scene_add_box(SageRtScene* scene,
                                 const float aabb_min[3],
                                 const float aabb_max[3],
                                 const float albedo[3],
                                 float roughness,
                                 float metallic,
                                 const float emissive[3]);
SageResult sage_rt_scene_add_triangle(SageRtScene* scene,
                                      const float p0[3],
                                      const float p1[3],
                                      const float p2[3],
                                      const float albedo[3],
                                      float roughness,
                                      float metallic);
/* Adds all triangles of a SAGEMSH2 / SageMeshAssetView transformed by `xf`. */
SageResult sage_rt_scene_add_mesh(SageRtScene* scene,
                                  const SageMeshVertex* vertices,
                                  uint32_t vertex_count,
                                  const uint32_t* indices,
                                  uint32_t index_count,
                                  const SageTransform* xf,
                                  const float albedo[3],
                                  float roughness,
                                  float metallic);

/* Builds the flat 32-byte SAH linear BVH for CPU & SSBO compute traversal. */
SageResult sage_rt_scene_build(SageRtScene* scene);

/* Bakes & attaches a coarse SAGESDF1 distance field for fast off-screen GI/AO. */
SageResult sage_rt_scene_bake_sdf(SageRtScene* scene,
                                  const float aabb_min[3],
                                  const float aabb_max[3],
                                  uint32_t dim_x,
                                  uint32_t dim_y,
                                  uint32_t dim_z);

/* Serializes/deserializes SAGESDF1 virtual header + physical distance buffer. */
SageResult sage_rt_sdf_serialize(const SageRtSdfBrick* sdf,
                                 const SageAllocator* allocator,
                                 uint8_t** out_virtual,
                                 size_t* out_virtual_size,
                                 uint8_t** out_physical,
                                 size_t* out_physical_size);
SageResult sage_rt_sdf_deserialize(const uint8_t* virtual_bytes,
                                   size_t virtual_size,
                                   const uint8_t* physical_bytes,
                                   size_t physical_size,
                                   const SageAllocator* allocator,
                                   SageRtSdfBrick* out_sdf);
void sage_rt_sdf_destroy(SageRtSdfBrick* sdf);

uint32_t sage_rt_scene_primitive_count(const SageRtScene* scene);
uint32_t sage_rt_scene_bvh_node_count(const SageRtScene* scene);
const SageRtPrimitive* sage_rt_scene_primitives(const SageRtScene* scene);
const SageRtBvhNode* sage_rt_scene_bvh_nodes(const SageRtScene* scene);
const SageRtSdfBrick* sage_rt_scene_sdf(const SageRtScene* scene);

/* Direct CPU ray & SDF queries (used by oracle, tests, and AI/audio probes). */
typedef struct SageRtHit {
    int32_t hit;
    float t;
    float position[3];
    float normal[3];
    float albedo[3];
    float roughness;
    float metallic;
    float emissive[3];
    uint32_t primitive_index;
} SageRtHit;

int32_t sage_rt_scene_trace_ray(const SageRtScene* scene,
                                const float origin[3],
                                const float dir[3],
                                float t_min,
                                float t_max,
                                SageRtHit* out_hit);
float sage_rt_sdf_sample(const SageRtSdfBrick* sdf, const float pos[3]);

/* =========================================================================
 * Decoupled Hybrid Ray Tracer (SageRayTracer + Plug-in SageRayTracerOps)
 * =========================================================================*/
typedef struct SageRtFrameParams {
    float cam_pos[3];
    float cam_forward[3];
    float cam_right[3];
    float cam_up[3];
    float fov_y_rad;
    float prev_view_proj[16];
    float sun_dir[3];
    float sun_color[3];
    float sky_zenith[3];
    float sky_horizon[3];
    uint32_t frame_index;
    int32_t enable_ssr;      /* 1 = screen-space reflections/GI first */
    int32_t enable_sdf_gi;   /* 1 = use SAGESDF1 for off-screen secondary bounce */
    int32_t sparse_quarter;  /* 1 = 1 ray per 4 pixels (2x2 checkerboard jitter) */
} SageRtFrameParams;

/*
 * Standard per-pixel hybrid outputs (width * height elements each).
 * Shared by CPU oracle, Vulkan Compute SW-RT, and M13 HW RT backends, and
 * consumed directly by sage_denoise (SVGF / RK3588 NPU).
 */
typedef struct SageRtFrameBuffers {
    uint32_t width;
    uint32_t height;
    float* noisy_radiance_rgba;  /* Direct + specular reflection + GI bounce (4 floats/px) */
    float* gbuf_normal_rough;    /* xyz = world normal, w = roughness (4 floats/px) */
    float* gbuf_albedo_depth;    /* rgb = albedo, w = linear depth (0 = sky) (4 floats/px) */
    float* motion_vectors_xy;    /* Per-pixel 2D NDC motion vectors (2 floats/px) */
    uint8_t* miss_mask;          /* 1 = SSR/SSGI missed -> RT ray cast, 0 = screen-space hit */
} SageRtFrameBuffers;

typedef struct SageRtStats {
    SageRtBackendKind active_backend;
    uint32_t width;
    uint32_t height;
    uint32_t total_pixels;
    uint32_t ssr_hit_pixels;
    uint32_t rt_traced_pixels;
    uint32_t bvh_nodes;
    uint32_t primitives;
    uint64_t gpu_bytes_used;
    double trace_time_ms;
} SageRtStats;

typedef struct SageRtConfig {
    SageRtBackendKind preferred_backend;
    uint32_t width;
    uint32_t height;
    SageGpuDevice* gpu;                /* Required for VK_COMPUTE; optional for CPU_REF */
    SageJobPool* job_pool;             /* Parallelizes CPU_REF and BVH build */
    const SageShaderAssetView* compute_shader; /* Optional precompiled SPIR-V (shaders/rt_trace) */
} SageRtConfig;

/* Plug-in vtable allowing M13 HW RT backends (VK_KHR_ray_query, Metal, CUDA) to register. */
typedef struct SageRayTracerOps {
    SageRtBackendKind kind;
    const char* name;
    void* (*create)(const SageRtConfig* cfg, const SageAllocator* alloc);
    void (*destroy)(void* impl);
    SageResult (*upload_scene)(void* impl, const SageRtScene* scene);
    SageResult (*trace_frame)(void* impl,
                              const SageRtScene* scene,
                              const SageRtFrameParams* params,
                              SageRtFrameBuffers* io_buffers,
                              SageRtStats* out_stats);
} SageRayTracerOps;

/* Registers an external M13 backend implementation behind SageRayTracer. */
SageResult sage_rt_register_backend(const SageRayTracerOps* ops);

typedef struct SageRayTracer SageRayTracer;

SageRtConfig sage_rt_config_default(void);
SageRayTracer* sage_rt_create(const SageRtConfig* config, const SageAllocator* allocator);
void sage_rt_destroy(SageRayTracer* rt);

SageResult sage_rt_upload_scene(SageRayTracer* rt, const SageRtScene* scene);
SageResult sage_rt_trace_frame(SageRayTracer* rt,
                               const SageRtScene* scene,
                               const SageRtFrameParams* params,
                               SageRtFrameBuffers* out_buffers);
void sage_rt_get_stats(const SageRayTracer* rt, SageRtStats* out_stats);

/* Utility: allocates/frees CPU-accessible SageRtFrameBuffers for readback or Ink composite. */
SageResult sage_rt_buffers_alloc(uint32_t width,
                                 uint32_t height,
                                 const SageAllocator* allocator,
                                 SageRtFrameBuffers* out_buffers);
void sage_rt_buffers_free(SageRtFrameBuffers* buffers, const SageAllocator* allocator);

/* Utility: converts HDR float RGBA buffer into tonemapped top-down RGBA8 pixels. */
void sage_rt_tonemap_to_rgba8(const float* hdr_rgba,
                              uint32_t width,
                              uint32_t height,
                              float exposure,
                              uint8_t* out_rgba8);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_RT_H */
