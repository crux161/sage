/*
 * SAGE M13/M18 Tier 3 · Native Apple Silicon Metal 3 Hardware Ray Tracing Backend.
 *
 * Compiled on macOS/iOS hosts (-fno-exceptions -fno-rtti) as an optional host
 * plugin behind the pure-C99 SageRayTracerOps vtable (zero Objective-C/Metal
 * leakage into portable SAGE core archives):
 *   - Uses native Metal 3 `MTLPrimitiveAccelerationStructureDescriptor` (BLAS)
 *     + `MTLInstanceAccelerationStructureDescriptor` (TLAS) + inline
 *     `metal::raytracing::intersector<triangle_data, instancing>` on Apple M3/M4+
 *     hardware ray-tracing accelerators (`device.supportsRaytracing == YES`).
 *   - Reads the exact shared 256-byte `SageMaterialGpu[]` buffer at `buffer(8)`
 *     for full-spectrum BSDF / BTDF / BSSRDF ray tracing on Apple Silicon RTUs.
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
    uint32_t mat_meta[4]; /* x=mat_count, y=max_bounces, z=enable_dispersion, w=scene_has_dispersion */
    uint32_t pt_meta[4];  /* x=total_spp, y=sample_offset, z=chunk_spp, w=flags(1=stoch,2=rw_sss,4=final) */
} MetalRtParams;

/* Embedded verbatim from shaders/sage_rt_metal.metal at configure time (see CMakeLists.txt). */
#include "sage_rt_metal_source.h"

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
    id<MTLBuffer> buf_mats;
    id<MTLBuffer> buf_rad;
    id<MTLBuffer> buf_nrm;
    id<MTLBuffer> buf_alb;
    id<MTLBuffer> buf_mot;
    id<MTLBuffer> buf_lobes[3];
    id<MTLBuffer> buf_diff_albedo;
    id<MTLBuffer> buf_spec_albedo;

    uint32_t tri_count;
    uint32_t prim_count;
    uint32_t bvh_nodes;
    uint32_t mat_count;
    int has_dispersion;
    uint32_t sdf_dims[3];
    float sdf_min[3];
    float sdf_max[3];
    int32_t has_sdf;
    uint64_t gpu_bytes;
    const SageRtScene* uploaded_scene;
    uint64_t uploaded_revision;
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
        for (int i = 0; i < 3; ++i) bk->buf_lobes[i] = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        bk->buf_diff_albedo = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        bk->buf_spec_albedo = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        float dummy_sdf = 4.0f;
        bk->buf_sdf = [dev newBufferWithBytes:&dummy_sdf length:sizeof(float) options:MTLResourceStorageModeShared];
        SageMaterialGpu dummy_mat;
        SageMaterialDesc def = sage_material_desc_default();
        sage_material_pack_gpu(&def, &dummy_mat);
        bk->buf_mats = [dev newBufferWithBytes:&dummy_mat length:sizeof(SageMaterialGpu) options:MTLResourceStorageModeShared];
        if (!bk->buf_rad || !bk->buf_nrm || !bk->buf_alb || !bk->buf_mot ||
            !bk->buf_lobes[0] || !bk->buf_lobes[1] || !bk->buf_lobes[2] ||
            !bk->buf_diff_albedo || !bk->buf_spec_albedo || !bk->buf_sdf || !bk->buf_mats) {
            sage_free(alloc, bk);
            return NULL;
        }
        bk->gpu_bytes = (uint64_t)vec4_bytes * 9u + sizeof(SageMaterialGpu);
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
        bk->buf_mats = nil;
        bk->buf_rad = nil;
        bk->buf_nrm = nil;
        bk->buf_alb = nil;
        bk->buf_mot = nil;
        for (int i = 0; i < 3; ++i) bk->buf_lobes[i] = nil;
        bk->buf_diff_albedo = nil;
        bk->buf_spec_albedo = nil;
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

        /* 3. Upload shared 256-byte SageMaterialGpu[] buffer */
        uint32_t mcnt = sage_rt_scene_material_count(scene);
        const SageMaterialGpu* mgpus = sage_rt_scene_materials_gpu(scene);
        if (mcnt > 0u && mgpus) {
            bk->buf_mats = [bk->device newBufferWithBytes:mgpus
                                                   length:(NSUInteger)mcnt * sizeof(SageMaterialGpu)
                                                  options:MTLResourceStorageModeShared];
            bk->mat_count = mcnt;
        } else {
            SageMaterialGpu dummy_mat;
            SageMaterialDesc def = sage_material_desc_default();
            sage_material_pack_gpu(&def, &dummy_mat);
            bk->buf_mats = [bk->device newBufferWithBytes:&dummy_mat
                                                   length:sizeof(SageMaterialGpu)
                                                  options:MTLResourceStorageModeShared];
            bk->mat_count = 0u;
        }

        bk->has_dispersion = 0;
        const SageMaterialGpu* packed = sage_rt_scene_materials_gpu(scene);
        for (uint32_t i=0;i<bk->mat_count;++i) if (packed[i].emissive_disp[3]>0.001f) bk->has_dispersion = 1;
        bk->blas = blas;
        bk->tlas = tlas;
        bk->uploaded_scene = scene;
        bk->uploaded_revision = sage_rt_scene_revision(scene);
        bk->tri_count = blob.triangle_count;
        bk->prim_count = sage_rt_scene_primitive_count(scene);
        bk->bvh_nodes = sage_rt_scene_bvh_node_count(scene);
        bk->gpu_bytes = (uint64_t)bk->width * (uint64_t)bk->height * 144u +
                        (uint64_t)blas_sizes.accelerationStructureSize +
                        (uint64_t)tlas_sizes.accelerationStructureSize +
                        (uint64_t)blob.triangle_count * sizeof(SageRtHwTriMeta) +
                        (uint64_t)(bk->mat_count ? bk->mat_count : 1u) * sizeof(SageMaterialGpu);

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
    if (!bk->tlas || bk->uploaded_scene != scene || bk->uploaded_revision != sage_rt_scene_revision(scene)) {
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
        mp.mat_meta[0] = bk->mat_count;
        mp.mat_meta[1] = params->max_bounces ? params->max_bounces : 4u;
        mp.mat_meta[2] = (params->enable_dispersion >= 0) ? 1u : 0u;
        mp.mat_meta[3] = (uint32_t)bk->has_dispersion;

        uint32_t spp = params->samples_per_pixel > 0u ? params->samples_per_pixel : 1u;
        int stochastic = (bk->mat_count > 0u && (spp > 1u || params->enable_random_walk_sss == 1));
        uint32_t rw_flag = (params->enable_random_walk_sss != 0) ? 2u : 0u;
        uint32_t chunk_max = stochastic ? 16u : 1u;
        uint32_t total_passes = stochastic ? spp : 1u;

        for (uint32_t soff = 0u; soff < total_passes; soff += chunk_max) {
            uint32_t scnt = (soff + chunk_max <= total_passes) ? chunk_max : (total_passes - soff);
            uint32_t is_final = (soff + scnt >= total_passes) ? 4u : 0u;
            mp.pt_meta[0] = spp;
            mp.pt_meta[1] = soff;
            mp.pt_meta[2] = scnt;
            mp.pt_meta[3] = (stochastic ? (1u | rw_flag) : 0u) | is_final;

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
            [enc setBuffer:bk->buf_mats offset:0 atIndex:8];
            for (int i = 0; i < 3; ++i) [enc setBuffer:bk->buf_lobes[i] offset:0 atIndex:9+i];
            [enc setBuffer:bk->buf_diff_albedo offset:0 atIndex:12];
            [enc setBuffer:bk->buf_spec_albedo offset:0 atIndex:13];
            [enc dispatchThreads:MTLSizeMake(bk->width, bk->height, 1)
           threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [enc endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.status == MTLCommandBufferStatusError) return SAGE_ERR_RENDER;
        }

        size_t npix = (size_t)bk->width * (size_t)bk->height;
        memcpy(io_buffers->noisy_radiance_rgba, [bk->buf_rad contents], npix * 4u * sizeof(float));
        memcpy(io_buffers->gbuf_normal_rough,   [bk->buf_nrm contents], npix * 4u * sizeof(float));
        memcpy(io_buffers->gbuf_albedo_depth,   [bk->buf_alb contents], npix * 4u * sizeof(float));
        float* guides[3] = { io_buffers->diffuse_radiance_rgba, io_buffers->specular_radiance_rgba, io_buffers->transmission_radiance_rgba };
        for (int i = 0; i < 3; ++i) if (guides[i]) memcpy(guides[i], [bk->buf_lobes[i] contents], npix * 4u * sizeof(float));
        if (io_buffers->diffuse_albedo_rgba) memcpy(io_buffers->diffuse_albedo_rgba, [bk->buf_diff_albedo contents], npix * 4u * sizeof(float));
        if (io_buffers->specular_albedo_rgba) memcpy(io_buffers->specular_albedo_rgba, [bk->buf_spec_albedo contents], npix * 4u * sizeof(float));
        const float* mot = (const float*)[bk->buf_mot contents];
        uint32_t traced = 0u;
        for (size_t i = 0u; i < npix; ++i) {
            io_buffers->motion_vectors_xy[i * 2u + 0u] = mot[i * 4u + 0u];
            io_buffers->motion_vectors_xy[i * 2u + 1u] = mot[i * 4u + 1u];
            uint8_t m = mot[i * 4u + 2u] > 0.5f ? 1u : 0u;
            io_buffers->miss_mask[i] = m;
            if (io_buffers->lobe_id_mask) {
                io_buffers->lobe_id_mask[i] = (uint8_t)(mot[i * 4u + 3u] + 0.5f);
            }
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
