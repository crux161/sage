/*
 * SAGE M13 Tier 3 · Native Apple Silicon Metal 3 Hardware Ray Tracing Backend.
 *
 * Compiled on macOS/iOS hosts (-fno-exceptions -fno-rtti) as an optional host
 * plugin behind the pure-C99 SageRayTracerOps vtable (zero Objective-C/Metal
 * leakage into portable SAGE core archives):
 *   - Uses native Metal 3 `MTLPrimitiveAccelerationStructureDescriptor` (BLAS)
 *     + `MTLInstanceAccelerationStructureDescriptor` (TLAS) + inline
 *     `metal::raytracing::intersector<triangle_data, instancing>` on Apple M3/M4+
 *     hardware ray-tracing accelerators (`device.supportsRaytracing == YES`).
 *   - Falls back cleanly to Metal Compute BVH/SDF on M1/M2 GPUs.
 */
#include "sage/sage_rt_hw.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <string.h>
#include <time.h>

typedef struct MetalRtParams {
    float cam_pos[4];
    float cam_fwd[4];
    float cam_right[4];
    float cam_up[4];
    float sun_dir_fov[4];
    float sun_color_aspect[4];
    float sky_zenith[4];
    float sky_horizon[4];
    float prev_vp[16];
    uint32_t dims[4];
    float sdf_min_dimx[4];
    float sdf_max_dimy[4];
    uint32_t counts[4];
} MetalRtParams;

static const char* kEmbeddedMetalRtSource =
    "#include <metal_stdlib>\n"
    "#include <metal_raytracing>\n"
    "using namespace metal;\n"
    "using namespace metal::raytracing;\n"
    "struct TriMeta { float4 normal_prim; float4 albedo_rough; float4 emissive_meta; };\n"
    "struct MetalRtParams {\n"
    "    float4 cam_pos, cam_fwd, cam_right, cam_up;\n"
    "    float4 sun_dir_fov, sun_color_aspect, sky_zenith, sky_horizon;\n"
    "    float4x4 prev_vp;\n"
    "    uint4 dims;\n"
    "    float4 sdf_min_dimx, sdf_max_dimy;\n"
    "    uint4 counts;\n"
    "};\n"
    "static inline float3 eval_sky(constant MetalRtParams& P, float3 d) {\n"
    "    float t = clamp(d.y * 0.5f + 0.5f, 0.0f, 1.0f);\n"
    "    float3 col = mix(P.sky_horizon.rgb, P.sky_zenith.rgb, t);\n"
    "    float sd = max(0.0f, dot(d, P.sun_dir_fov.xyz));\n"
    "    return col + P.sun_color_aspect.rgb * (pow(sd, 64.0f) * 2.5f);\n"
    "}\n"
    "static inline float sample_sdf(constant MetalRtParams& P, device const float* g, float3 pos) {\n"
    "    if (P.counts.z == 0u) return 4.0f;\n"
    "    float3 mn = P.sdf_min_dimx.xyz, mx = P.sdf_max_dimy.xyz;\n"
    "    float3 uvw = clamp((pos - mn) / max(mx - mn, float3(1e-4f)), float3(0.0f), float3(0.999f));\n"
    "    uint dx = uint(P.sdf_min_dimx.w), dy = uint(P.sdf_max_dimy.w), dz = P.counts.y;\n"
    "    uint ix = min(uint(uvw.x * float(dx)), dx - 1u);\n"
    "    uint iy = min(uint(uvw.y * float(dy)), dy - 1u);\n"
    "    uint iz = min(uint(uvw.z * float(dz)), dz - 1u);\n"
    "    return g[(iz * dy + iy) * dx + ix];\n"
    "}\n"
    "kernel void sage_rt_metal_hw_trace(\n"
    "    uint2 gid [[thread_position_in_grid]],\n"
    "    instance_acceleration_structure tlas [[buffer(0)]],\n"
    "    device const TriMeta* meta [[buffer(1)]],\n"
    "    device const float* sdf_grid [[buffer(2)]],\n"
    "    constant MetalRtParams& P [[buffer(3)]],\n"
    "    device float4* out_radiance [[buffer(4)]],\n"
    "    device float4* out_normal_rough [[buffer(5)]],\n"
    "    device float4* out_albedo_depth [[buffer(6)]],\n"
    "    device float4* out_motion_miss [[buffer(7)]]) {\n"
    "    if (gid.x >= P.dims.x || gid.y >= P.dims.y) return;\n"
    "    uint idx = gid.y * P.dims.x + gid.x;\n"
    "    float u = ((float(gid.x) + 0.5f) / float(P.dims.x)) * 2.0f - 1.0f;\n"
    "    float v = 1.0f - ((float(gid.y) + 0.5f) / float(P.dims.y)) * 2.0f;\n"
    "    float half_h = tan(P.sun_dir_fov.w * 0.5f);\n"
    "    float half_w = half_h * P.sun_color_aspect.w;\n"
    "    float3 rd = normalize(P.cam_fwd.xyz + P.cam_right.xyz * (u * half_w) + P.cam_up.xyz * (v * half_h));\n"
    "    intersector<triangle_data, instancing> inter;\n"
    "    inter.assume_geometry_type(geometry_type::triangle);\n"
    "    inter.force_opacity(forced_opacity::opaque);\n"
    "    ray r; r.origin = P.cam_pos.xyz; r.direction = rd; r.min_distance = 0.002f; r.max_distance = 500.0f;\n"
    "    auto hit = inter.intersect(r, tlas, 0xFFu);\n"
    "    if (hit.type == intersection_type::none) {\n"
    "        out_radiance[idx] = float4(eval_sky(P, rd), 1.0f);\n"
    "        out_normal_rough[idx] = float4(0.0f, 1.0f, 0.0f, 1.0f);\n"
    "        out_albedo_depth[idx] = float4(0.0f);\n"
    "        out_motion_miss[idx] = float4(0.0f);\n"
    "        return;\n"
    "    }\n"
    "    uint tri = min(hit.primitive_id, P.counts.x - 1u);\n"
    "    TriMeta m = meta[tri];\n"
    "    float t = hit.distance;\n"
    "    float3 pos = r.origin + rd * t;\n"
    "    float3 nrm = normalize(m.normal_prim.xyz);\n"
    "    if (dot(nrm, rd) > 0.0f) nrm = -nrm;\n"
    "    float ndl = max(0.0f, dot(nrm, P.sun_dir_fov.xyz));\n"
    "    float vis = 1.0f;\n"
    "    if (ndl > 0.001f) {\n"
    "        intersector<triangle_data, instancing> si;\n"
    "        si.assume_geometry_type(geometry_type::triangle);\n"
    "        si.force_opacity(forced_opacity::opaque);\n"
    "        si.accept_any_intersection(true);\n"
    "        ray sr; sr.origin = pos + nrm * 0.015f; sr.direction = P.sun_dir_fov.xyz;\n"
    "        sr.min_distance = 0.005f; sr.max_distance = 250.0f;\n"
    "        if (si.intersect(sr, tlas, 0xFFu).type != intersection_type::none) vis = 0.0f;\n"
    "    }\n"
    "    float ao = 1.0f;\n"
    "    if ((P.dims.w & 2u) != 0u && P.counts.z != 0u) {\n"
    "        float d1 = sample_sdf(P, sdf_grid, pos + nrm * 0.45f);\n"
    "        float d2 = sample_sdf(P, sdf_grid, pos + nrm * 1.15f);\n"
    "        ao = clamp(0.35f + 0.65f * clamp((d1 * 1.4f + d2 * 0.6f) * 0.65f, 0.0f, 1.0f), 0.25f, 1.0f);\n"
    "    }\n"
    "    float3 direct = m.emissive_meta.rgb + m.albedo_rough.rgb * (P.sun_color_aspect.rgb * (ndl * vis) + P.sky_horizon.rgb * (0.18f * ao));\n"
    "    float3 refl_d = reflect(rd, nrm);\n"
    "    ray rr; rr.origin = pos + nrm * 0.015f; rr.direction = refl_d; rr.min_distance = 0.005f; rr.max_distance = 180.0f;\n"
    "    auto rhit = inter.intersect(rr, tlas, 0xFFu);\n"
    "    float3 refl_rad = eval_sky(P, refl_d);\n"
    "    if (rhit.type != intersection_type::none) {\n"
    "        TriMeta rm = meta[min(rhit.primitive_id, P.counts.x - 1u)];\n"
    "        float3 rn = normalize(rm.normal_prim.xyz);\n"
    "        if (dot(rn, refl_d) > 0.0f) rn = -rn;\n"
    "        float rndl = max(0.0f, dot(rn, P.sun_dir_fov.xyz));\n"
    "        refl_rad = rm.emissive_meta.rgb + rm.albedo_rough.rgb * (P.sun_color_aspect.rgb * rndl + P.sky_horizon.rgb * 0.20f);\n"
    "    }\n"
    "    float fres = clamp(mix(0.04f, 0.92f, m.emissive_meta.w) + (1.0f - max(0.0f, dot(nrm, -rd))) * 0.35f * (1.0f - m.albedo_rough.w), 0.0f, 0.95f);\n"
    "    float3 rad = mix(direct, direct * (1.0f - fres) + refl_rad * fres, clamp(1.0f - m.albedo_rough.w * 0.75f, 0.05f, 1.0f));\n"
    "    float4 prev_clip = P.prev_vp * float4(pos, 1.0f);\n"
    "    float2 mv = (fabs(prev_clip.w) > 1e-5f) ? (float2(u, v) - prev_clip.xy / prev_clip.w) : float2(0.0f);\n"
    "    out_radiance[idx] = float4(rad, 1.0f);\n"
    "    out_normal_rough[idx] = float4(nrm, m.albedo_rough.w);\n"
    "    out_albedo_depth[idx] = float4(m.albedo_rough.rgb, t);\n"
    "    out_motion_miss[idx] = float4(mv, 1.0f, 0.0f);\n"
    "}\n";

static uint64_t metal_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

typedef struct MetalRtBackend {
    SageAllocator allocator;
    uint32_t width;
    uint32_t height;
    int32_t hw_raytracing;

    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> pipe_hw;

    id<MTLAccelerationStructure> blas;
    id<MTLAccelerationStructure> tlas;
    id<MTLBuffer> buf_meta;
    id<MTLBuffer> buf_sdf;
    id<MTLBuffer> buf_rad;
    id<MTLBuffer> buf_nrm;
    id<MTLBuffer> buf_alb;
    id<MTLBuffer> buf_mot;

    uint32_t tri_count;
    uint32_t prim_count;
    uint32_t bvh_nodes;
    uint32_t sdf_dims[3];
    float sdf_min[3];
    float sdf_max[3];
    int32_t has_sdf;
    uint64_t gpu_bytes;
} MetalRtBackend;

static void* metal_rt_create(const SageRtConfig* cfg, const SageAllocator* alloc) {
    if (!cfg || cfg->width == 0u || cfg->height == 0u) return NULL;
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev || !dev.supportsRaytracing) return NULL;

        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) return NULL;

        MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
        opts.languageVersion = MTLLanguageVersion3_0;
        NSError* err = nil;
        NSString* src = [NSString stringWithUTF8String:kEmbeddedMetalRtSource];
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
        if (!lib) return NULL;
        id<MTLFunction> fn = [lib newFunctionWithName:@"sage_rt_metal_hw_trace"];
        if (!fn) return NULL;
        id<MTLComputePipelineState> pipe = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pipe) return NULL;

        MetalRtBackend* bk = (MetalRtBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
        if (!bk) return NULL;
        bk->allocator = *alloc;
        bk->width = cfg->width;
        bk->height = cfg->height;
        bk->hw_raytracing = 1;
        bk->device = dev;
        bk->queue = queue;
        bk->pipe_hw = pipe;

        size_t npix = (size_t)cfg->width * (size_t)cfg->height;
        size_t vec4_bytes = npix * 4u * sizeof(float);
        bk->buf_rad = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        bk->buf_nrm = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        bk->buf_alb = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        bk->buf_mot = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        float dummy_sdf = 4.0f;
        bk->buf_sdf = [dev newBufferWithBytes:&dummy_sdf length:sizeof(float) options:MTLResourceStorageModeShared];
        if (!bk->buf_rad || !bk->buf_nrm || !bk->buf_alb || !bk->buf_mot || !bk->buf_sdf) {
            sage_free(alloc, bk);
            return NULL;
        }
        bk->gpu_bytes = (uint64_t)vec4_bytes * 4u;
        return bk;
    }
}

static void metal_rt_destroy(void* impl) {
    MetalRtBackend* bk = (MetalRtBackend*)impl;
    if (!bk) return;
    @autoreleasepool {
        bk->blas = nil;
        bk->tlas = nil;
        bk->buf_meta = nil;
        bk->buf_sdf = nil;
        bk->buf_rad = nil;
        bk->buf_nrm = nil;
        bk->buf_alb = nil;
        bk->buf_mot = nil;
        bk->pipe_hw = nil;
        bk->queue = nil;
        bk->device = nil;
    }
    SageAllocator alloc = bk->allocator;
    sage_free(&alloc, bk);
}

static SageResult metal_rt_upload(void* impl, const SageRtScene* scene) {
    MetalRtBackend* bk = (MetalRtBackend*)impl;
    if (!bk || !scene) return SAGE_ERR_ARGUMENT;

    SageRtHwMeshBlob blob;
    SageResult r = sage_rt_hw_tessellate_scene(scene, &bk->allocator, &blob);
    if (r != SAGE_OK) return r;

    @autoreleasepool {
        id<MTLBuffer> vbuf = [bk->device newBufferWithBytes:blob.vertices
                                                     length:(NSUInteger)blob.vertex_count * sizeof(SageRtHwTriVertex)
                                                    options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibuf = [bk->device newBufferWithBytes:blob.indices
                                                     length:(NSUInteger)blob.index_count * sizeof(uint32_t)
                                                    options:MTLResourceStorageModeShared];
        bk->buf_meta = [bk->device newBufferWithBytes:blob.tri_meta
                                               length:(NSUInteger)blob.triangle_count * sizeof(SageRtHwTriMeta)
                                              options:MTLResourceStorageModeShared];
        if (!vbuf || !ibuf || !bk->buf_meta) {
            sage_rt_hw_mesh_blob_free(&blob);
            return SAGE_ERR_NOMEM;
        }

        /* 1. Build Metal 3 BLAS (MTLPrimitiveAccelerationStructureDescriptor) */
        MTLAccelerationStructureTriangleGeometryDescriptor* geom =
            [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        geom.vertexBuffer = vbuf;
        geom.vertexStride = sizeof(SageRtHwTriVertex);
        geom.indexBuffer = ibuf;
        geom.indexType = MTLIndexTypeUInt32;
        geom.triangleCount = blob.triangle_count;
        geom.opaque = YES;

        MTLPrimitiveAccelerationStructureDescriptor* blas_desc =
            [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        blas_desc.geometryDescriptors = @[ geom ];

        MTLAccelerationStructureSizes blas_sizes =
            [bk->device accelerationStructureSizesWithDescriptor:blas_desc];
        id<MTLAccelerationStructure> blas =
            [bk->device newAccelerationStructureWithSize:blas_sizes.accelerationStructureSize];
        id<MTLBuffer> blas_scratch =
            [bk->device newBufferWithLength:blas_sizes.buildScratchBufferSize
                                    options:MTLResourceStorageModePrivate];

        /* 2. Build Metal 3 TLAS (MTLInstanceAccelerationStructureDescriptor) */
        MTLAccelerationStructureInstanceDescriptor inst;
        memset(&inst, 0, sizeof(inst));
        inst.transformationMatrix.columns[0] = MTLPackedFloat3Make(1.0f, 0.0f, 0.0f);
        inst.transformationMatrix.columns[1] = MTLPackedFloat3Make(0.0f, 1.0f, 0.0f);
        inst.transformationMatrix.columns[2] = MTLPackedFloat3Make(0.0f, 0.0f, 1.0f);
        inst.transformationMatrix.columns[3] = MTLPackedFloat3Make(0.0f, 0.0f, 0.0f);
        inst.options = MTLAccelerationStructureInstanceOptionOpaque;
        inst.mask = 0xFFu;
        inst.accelerationStructureIndex = 0u;

        id<MTLBuffer> inst_buf = [bk->device newBufferWithBytes:&inst
                                                         length:sizeof(inst)
                                                        options:MTLResourceStorageModeShared];
        MTLInstanceAccelerationStructureDescriptor* tlas_desc =
            [MTLInstanceAccelerationStructureDescriptor descriptor];
        tlas_desc.instancedAccelerationStructures = @[ blas ];
        tlas_desc.instanceCount = 1u;
        tlas_desc.instanceDescriptorBuffer = inst_buf;

        MTLAccelerationStructureSizes tlas_sizes =
            [bk->device accelerationStructureSizesWithDescriptor:tlas_desc];
        id<MTLAccelerationStructure> tlas =
            [bk->device newAccelerationStructureWithSize:tlas_sizes.accelerationStructureSize];
        id<MTLBuffer> tlas_scratch =
            [bk->device newBufferWithLength:tlas_sizes.buildScratchBufferSize
                                    options:MTLResourceStorageModePrivate];

        id<MTLCommandBuffer> cmd = [bk->queue commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> enc = [cmd accelerationStructureCommandEncoder];
        [enc buildAccelerationStructure:blas descriptor:blas_desc scratchBuffer:blas_scratch scratchBufferOffset:0];
        [enc buildAccelerationStructure:tlas descriptor:tlas_desc scratchBuffer:tlas_scratch scratchBufferOffset:0];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];

        bk->blas = blas;
        bk->tlas = tlas;
        bk->tri_count = blob.triangle_count;
        bk->prim_count = sage_rt_scene_primitive_count(scene);
        bk->bvh_nodes = sage_rt_scene_bvh_node_count(scene);
        bk->gpu_bytes = (uint64_t)bk->width * (uint64_t)bk->height * 64u +
                        (uint64_t)blas_sizes.accelerationStructureSize +
                        (uint64_t)tlas_sizes.accelerationStructureSize +
                        (uint64_t)blob.triangle_count * sizeof(SageRtHwTriMeta);

        const SageRtSdfBrick* sdf = sage_rt_scene_sdf(scene);
        if (sdf && sdf->distances && sdf->header.dim_x > 0u) {
            size_t cnt = (size_t)sdf->header.dim_x * sdf->header.dim_y * sdf->header.dim_z;
            bk->buf_sdf = [bk->device newBufferWithBytes:sdf->distances
                                                 length:cnt * sizeof(float)
                                                options:MTLResourceStorageModeShared];
            bk->sdf_dims[0] = sdf->header.dim_x;
            bk->sdf_dims[1] = sdf->header.dim_y;
            bk->sdf_dims[2] = sdf->header.dim_z;
            memcpy(bk->sdf_min, sdf->header.aabb_min, sizeof(float) * 3u);
            memcpy(bk->sdf_max, sdf->header.aabb_max, sizeof(float) * 3u);
            bk->has_sdf = 1;
        } else {
            bk->has_sdf = 0;
        }
    }

    sage_rt_hw_mesh_blob_free(&blob);
    return SAGE_OK;
}

static SageResult metal_rt_trace(void* impl,
                                 const SageRtScene* scene,
                                 const SageRtFrameParams* params,
                                 SageRtFrameBuffers* io_buffers,
                                 SageRtStats* out_stats) {
    MetalRtBackend* bk = (MetalRtBackend*)impl;
    if (!bk || !scene || !params || !io_buffers) return SAGE_ERR_ARGUMENT;
    if (!bk->tlas) {
        SageResult ur = metal_rt_upload(bk, scene);
        if (ur != SAGE_OK) return ur;
    }

    uint64_t t0 = metal_now_ns();
    @autoreleasepool {
        MetalRtParams mp;
        memset(&mp, 0, sizeof(mp));
        memcpy(mp.cam_pos, params->cam_pos, sizeof(float) * 3u);
        memcpy(mp.cam_fwd, params->cam_forward, sizeof(float) * 3u);
        memcpy(mp.cam_right, params->cam_right, sizeof(float) * 3u);
        memcpy(mp.cam_up, params->cam_up, sizeof(float) * 3u);
        memcpy(mp.sun_dir_fov, params->sun_dir, sizeof(float) * 3u);
        mp.sun_dir_fov[3] = params->fov_y_rad;
        memcpy(mp.sun_color_aspect, params->sun_color, sizeof(float) * 3u);
        mp.sun_color_aspect[3] = (float)bk->width / (float)bk->height;
        memcpy(mp.sky_zenith, params->sky_zenith, sizeof(float) * 3u);
        memcpy(mp.sky_horizon, params->sky_horizon, sizeof(float) * 3u);
        memcpy(mp.prev_vp, params->prev_view_proj, sizeof(float) * 16u);
        mp.dims[0] = bk->width;
        mp.dims[1] = bk->height;
        mp.dims[2] = params->frame_index;
        mp.dims[3] = (params->enable_ssr ? 1u : 0u) | (params->enable_sdf_gi ? 2u : 0u);
        memcpy(mp.sdf_min_dimx, bk->sdf_min, sizeof(float) * 3u);
        mp.sdf_min_dimx[3] = (float)bk->sdf_dims[0];
        memcpy(mp.sdf_max_dimy, bk->sdf_max, sizeof(float) * 3u);
        mp.sdf_max_dimy[3] = (float)bk->sdf_dims[1];
        mp.counts[0] = bk->tri_count;
        mp.counts[1] = bk->sdf_dims[2];
        mp.counts[2] = (uint32_t)bk->has_sdf;

        id<MTLCommandBuffer> cmd = [bk->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:bk->pipe_hw];
        [enc useResource:bk->blas usage:MTLResourceUsageRead];
        [enc setAccelerationStructure:bk->tlas atBufferIndex:0];
        [enc setBuffer:bk->buf_meta offset:0 atIndex:1];
        [enc setBuffer:bk->buf_sdf offset:0 atIndex:2];
        [enc setBytes:&mp length:sizeof(mp) atIndex:3];
        [enc setBuffer:bk->buf_rad offset:0 atIndex:4];
        [enc setBuffer:bk->buf_nrm offset:0 atIndex:5];
        [enc setBuffer:bk->buf_alb offset:0 atIndex:6];
        [enc setBuffer:bk->buf_mot offset:0 atIndex:7];
        [enc dispatchThreads:MTLSizeMake(bk->width, bk->height, 1)
       threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];

        size_t npix = (size_t)bk->width * (size_t)bk->height;
        memcpy(io_buffers->noisy_radiance_rgba, [bk->buf_rad contents], npix * 4u * sizeof(float));
        memcpy(io_buffers->gbuf_normal_rough,   [bk->buf_nrm contents], npix * 4u * sizeof(float));
        memcpy(io_buffers->gbuf_albedo_depth,   [bk->buf_alb contents], npix * 4u * sizeof(float));
        const float* mot = (const float*)[bk->buf_mot contents];
        uint32_t traced = 0u;
        for (size_t i = 0u; i < npix; ++i) {
            io_buffers->motion_vectors_xy[i * 2u + 0u] = mot[i * 4u + 0u];
            io_buffers->motion_vectors_xy[i * 2u + 1u] = mot[i * 4u + 1u];
            uint8_t m = mot[i * 4u + 2u] > 0.5f ? 1u : 0u;
            io_buffers->miss_mask[i] = m;
            if (m) traced++;
        }

        uint64_t t1 = metal_now_ns();
        if (out_stats) {
            out_stats->active_backend = SAGE_RT_BACKEND_METAL;
            out_stats->width = bk->width;
            out_stats->height = bk->height;
            out_stats->total_pixels = (uint32_t)npix;
            out_stats->ssr_hit_pixels = 0u;
            out_stats->rt_traced_pixels = traced;
            out_stats->bvh_nodes = bk->bvh_nodes;
            out_stats->primitives = bk->prim_count;
            out_stats->gpu_bytes_used = bk->gpu_bytes;
            out_stats->trace_time_ms = (double)(t1 - t0) / 1e6;
        }
    }
    return SAGE_OK;
}

static const SageRayTracerOps kMetalRtOps = {
    SAGE_RT_BACKEND_METAL, "metal3_hw_rt",
    metal_rt_create, metal_rt_destroy, metal_rt_upload, metal_rt_trace
};

extern "C" void sage_rt_hw_set_metal_probe(void (*fn)(int32_t*, int32_t*, char*, size_t));

static void metal_probe_device(int32_t* out_avail, int32_t* out_hw_rt,
                               char* out_name, size_t name_cap) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (out_avail) *out_avail = dev ? 1 : 0;
        if (out_hw_rt) *out_hw_rt = (dev && dev.supportsRaytracing) ? 1 : 0;
        if (out_name && name_cap > 0u) {
            if (dev && dev.name) {
                const char* s = [dev.name UTF8String];
                strncpy(out_name, s ? s : "Apple Metal", name_cap - 1u);
                out_name[name_cap - 1u] = '\0';
            } else {
                out_name[0] = '\0';
            }
        }
    }
}

extern "C" SageResult sage_rt_metal_register(void) {
    sage_rt_hw_set_metal_probe(metal_probe_device);
    return sage_rt_register_backend(&kMetalRtOps);
}
