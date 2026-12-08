/* SPDX-License-Identifier: Apache-2.0 */
/* CUDA integration and host-reference fallback, pure C99.
 * When compiled with -DSAGE_HAVE_CUDA and linked against shaders/sage_rt_cuda.cu,
 * dispatches native CUDA device path tracing and reports SAGE_RT_BACKEND_CUDA +
 * real device VRAM allocation. Without CUDA hardware/toolchain, falls back
 * honestly to the host CPU reference integrator reporting CPU_REF and 0 GPU bytes.
 * Also hosts HW backend registration and capability queries.
 */
#include "sage/sage_npu_contract.h"
#include "sage/sage_rt_hw.h"

#include <math.h>
#include <string.h>

#ifdef SAGE_HAVE_CUDA
typedef struct SageCudaRtParams {
    float cam_pos[4];
    float cam_fwd[4];
    float cam_right[4];
    float cam_up[4];
    float sun_dir_fov[4];
    float sun_color_aspect[4];
    float sky_zenith[4];
    float sky_horizon[4];
    uint32_t width;
    uint32_t height;
    uint32_t spp;
    uint32_t frame_index;
    uint32_t mat_count;
    uint32_t max_bounces;
    uint32_t enable_dispersion;
    uint32_t enable_random_walk_sss;
    uint32_t sample_offset;
    uint32_t chunk_spp;
    uint32_t is_final_chunk;
    uint32_t pad0;
} SageCudaRtParams;

extern int sage_rt_cuda_launch_pathtrace(
    const void* h_nodes, uint32_t node_count,
    const void* h_prims, uint32_t prim_count,
    const void* h_mats, uint32_t mat_count,
    const SageCudaRtParams* params,
    float* h_rad, float* h_norm, float* h_alb,
    float* h_diff, float* h_spec, float* h_trans,
    float* h_diff_alb, float* h_spec_alb,
    uint8_t* h_miss, uint8_t* h_lobe,
    uint64_t* out_gpu_bytes);
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Optional Metal 3 probe callback registered by sage_rt_metal.mm on Apple hosts */
typedef void (*SageRtMetalProbeFn)(int32_t* out_avail,
                                   int32_t* out_hw_rt,
                                   char* out_name,
                                   size_t name_cap);
static SageRtMetalProbeFn g_metal_probe_fn = NULL;

void sage_rt_hw_set_metal_probe(SageRtMetalProbeFn fn) {
    g_metal_probe_fn = fn;
}

static uint32_t g_cuda_spp = 8u;

void sage_rt_cuda_set_spp(uint32_t samples_per_pixel) {
    if (samples_per_pixel < 1u) samples_per_pixel = 1u;
    if (samples_per_pixel > 4096u) samples_per_pixel = 4096u;
    g_cuda_spp = samples_per_pixel;
}

uint32_t sage_rt_cuda_get_spp(void) {
    return g_cuda_spp;
}

static float c_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float c_dot3(const float a[3], const float b[3]) {
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

static void c_norm3(float v[3]) {
    float l = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}

static float halton_radical(uint32_t idx, uint32_t base) {
    float f = 1.0f, r = 0.0f;
    while (idx > 0u) {
        f /= (float)base;
        r += f * (float)(idx % base);
        idx /= base;
    }
    return r;
}

static uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static void eval_sky_gt(const SageRtFrameParams* p, const float dir[3], float out[3]) {
    float t = c_clampf(dir[1] * 0.5f + 0.5f, 0.0f, 1.0f);
    for (int k = 0; k < 3; ++k) {
        out[k] = p->sky_horizon[k] + (p->sky_zenith[k] - p->sky_horizon[k]) * t;
    }
    float sd = c_dot3(dir, p->sun_dir);
    if (sd > 0.0f) {
        float halo = powf(sd, 64.0f) * 2.5f;
        for (int k = 0; k < 3; ++k) out[k] += p->sun_color[k] * halo;
    }
}

static void cosine_hemisphere(const float n[3], float u1, float u2, float out[3]) {
    float phi = (float)(2.0 * M_PI) * u1;
    float r = sqrtf(c_clampf(u2, 0.0f, 1.0f));
    float lx = r * cosf(phi);
    float ly = r * sinf(phi);
    float lz = sqrtf(fmaxf(0.0f, 1.0f - u2));

    float up[3] = { fabsf(n[1]) < 0.99f ? 0.0f : 1.0f, fabsf(n[1]) < 0.99f ? 1.0f : 0.0f, 0.0f };
    float tx[3] = {
        up[1]*n[2] - up[2]*n[1],
        up[2]*n[0] - up[0]*n[2],
        up[0]*n[1] - up[1]*n[0]
    };
    c_norm3(tx);
    float ty[3] = {
        n[1]*tx[2] - n[2]*tx[1],
        n[2]*tx[0] - n[0]*tx[2],
        n[0]*tx[1] - n[1]*tx[0]
    };
    out[0] = tx[0]*lx + ty[0]*ly + n[0]*lz;
    out[1] = tx[1]*lx + ty[1]*ly + n[1]*lz;
    out[2] = tx[2]*lx + ty[2]*ly + n[2]*lz;
    c_norm3(out);
}

typedef struct CudaRtBackend {
    SageAllocator allocator;
    SageJobPool* job_pool;
    uint32_t width;
    uint32_t height;
} CudaRtBackend;

typedef struct CudaRowJob {
    const SageRtScene* scene;
    const SageRtFrameParams* params;
    SageRtFrameBuffers* io;
    uint32_t width;
    uint32_t height;
    uint32_t spp;
} CudaRowJob;

static void cuda_gt_trace_rows(uint32_t start_y, uint32_t end_y, uint32_t worker_id, void* ud) {
    (void)worker_id;
    CudaRowJob* j = (CudaRowJob*)ud;
    const SageRtFrameParams* p = j->params;
    float half_h = tanf(p->fov_y_rad * 0.5f);
    float aspect = (float)j->width / (float)j->height;
    float half_w = half_h * aspect;
    uint32_t spp = j->spp;
    float inv_spp = 1.0f / (float)spp;

    for (uint32_t py = start_y; py < end_y; ++py) {
        for (uint32_t px = 0u; px < j->width; ++px) {
            uint32_t idx = py * j->width + px;
            uint32_t seed = hash_u32(px * 1973u ^ py * 9277u ^ (p->frame_index + 1u) * 26699u);

            /* Primary center ray for G-Buffer + motion vector */
            float uc = (((float)px + 0.5f) / (float)j->width) * 2.0f - 1.0f;
            float vc = 1.0f - (((float)py + 0.5f) / (float)j->height) * 2.0f;
            float crd[3] = {
                p->cam_forward[0] + p->cam_right[0] * (uc * half_w) + p->cam_up[0] * (vc * half_h),
                p->cam_forward[1] + p->cam_right[1] * (uc * half_w) + p->cam_up[1] * (vc * half_h),
                p->cam_forward[2] + p->cam_right[2] * (uc * half_w) + p->cam_up[2] * (vc * half_h)
            };
            c_norm3(crd);

            SageRtHit chit;
            if (!sage_rt_scene_trace_ray(j->scene, p->cam_pos, crd, 0.002f, 500.0f, &chit)) {
                float sky[3];
                eval_sky_gt(p, crd, sky);
                j->io->noisy_radiance_rgba[idx*4u + 0u] = sky[0];
                j->io->noisy_radiance_rgba[idx*4u + 1u] = sky[1];
                j->io->noisy_radiance_rgba[idx*4u + 2u] = sky[2];
                j->io->noisy_radiance_rgba[idx*4u + 3u] = 1.0f;
                j->io->gbuf_normal_rough[idx*4u + 0u] = 0.0f;
                j->io->gbuf_normal_rough[idx*4u + 1u] = 1.0f;
                j->io->gbuf_normal_rough[idx*4u + 2u] = 0.0f;
                j->io->gbuf_normal_rough[idx*4u + 3u] = 1.0f;
                memset(&j->io->gbuf_albedo_depth[idx*4u], 0, sizeof(float) * 4u);
                j->io->motion_vectors_xy[idx*2u + 0u] = 0.0f;
                j->io->motion_vectors_xy[idx*2u + 1u] = 0.0f;
                j->io->miss_mask[idx] = 0u;
                if (j->io->diffuse_radiance_rgba) {
                    memcpy(&j->io->diffuse_radiance_rgba[idx*4u], &j->io->noisy_radiance_rgba[idx*4u], sizeof(float)*4u);
                }
                if (j->io->specular_radiance_rgba) memset(&j->io->specular_radiance_rgba[idx*4u], 0, sizeof(float)*4u);
                if (j->io->transmission_radiance_rgba) memset(&j->io->transmission_radiance_rgba[idx*4u], 0, sizeof(float)*4u);
                if (j->io->lobe_id_mask) j->io->lobe_id_mask[idx] = (uint8_t)SAGE_RT_LOBE_SKY;
                continue;
            }

            j->io->gbuf_normal_rough[idx*4u + 0u] = chit.normal[0];
            j->io->gbuf_normal_rough[idx*4u + 1u] = chit.normal[1];
            j->io->gbuf_normal_rough[idx*4u + 2u] = chit.normal[2];
            j->io->gbuf_normal_rough[idx*4u + 3u] = chit.roughness;
            j->io->gbuf_albedo_depth[idx*4u + 0u] = chit.albedo[0];
            j->io->gbuf_albedo_depth[idx*4u + 1u] = chit.albedo[1];
            j->io->gbuf_albedo_depth[idx*4u + 2u] = chit.albedo[2];
            j->io->gbuf_albedo_depth[idx*4u + 3u] = chit.t;
            j->io->motion_vectors_xy[idx*2u + 0u] = 0.0f;
            j->io->motion_vectors_xy[idx*2u + 1u] = 0.0f;
            j->io->miss_mask[idx] = 1u;

            float acc[3] = { 0.0f, 0.0f, 0.0f };
            for (uint32_t s = 0u; s < spp; ++s) {
                float u1 = fmodf(halton_radical(s + 1u, 2u) + (float)(seed & 0xFFFFu) * (1.0f / 65536.0f), 1.0f);
                float u2 = fmodf(halton_radical(s + 1u, 3u) + (float)((seed >> 16) & 0xFFFFu) * (1.0f / 65536.0f), 1.0f);

                float pos[3] = { chit.position[0] + chit.normal[0]*0.012f,
                                 chit.position[1] + chit.normal[1]*0.012f,
                                 chit.position[2] + chit.normal[2]*0.012f };

                /* Direct sun with hard shadow ray */
                float ndl = fmaxf(0.0f, c_dot3(chit.normal, p->sun_dir));
                float vis = 1.0f;
                if (ndl > 0.001f) {
                    SageRtHit sh;
                    if (sage_rt_scene_trace_ray(j->scene, pos, p->sun_dir, 0.005f, 250.0f, &sh)) vis = 0.0f;
                }
                float direct[3];
                for (int k = 0; k < 3; ++k) {
                    direct[k] = chit.emissive[k] + chit.albedo[k] * p->sun_color[k] * (ndl * vis);
                }

                /* Bounce 1: cosine-weighted diffuse GI */
                float gi_dir[3];
                cosine_hemisphere(chit.normal, u1, u2, gi_dir);
                float gi_rad[3];
                SageRtHit ghit;
                if (sage_rt_scene_trace_ray(j->scene, pos, gi_dir, 0.005f, 120.0f, &ghit)) {
                    float gndl = fmaxf(0.0f, c_dot3(ghit.normal, p->sun_dir));
                    for (int k = 0; k < 3; ++k) {
                        gi_rad[k] = ghit.emissive[k] + ghit.albedo[k] * (p->sun_color[k] * gndl * 0.65f + p->sky_horizon[k] * 0.25f);
                    }
                } else {
                    eval_sky_gt(p, gi_dir, gi_rad);
                }

                /* Specular glossy reflection ray */
                float rdot = c_dot3(crd, chit.normal);
                float refl[3] = {
                    crd[0] - 2.0f * rdot * chit.normal[0] + (gi_dir[0] - chit.normal[0]) * (chit.roughness * 0.35f),
                    crd[1] - 2.0f * rdot * chit.normal[1] + (gi_dir[1] - chit.normal[1]) * (chit.roughness * 0.35f),
                    crd[2] - 2.0f * rdot * chit.normal[2] + (gi_dir[2] - chit.normal[2]) * (chit.roughness * 0.35f)
                };
                c_norm3(refl);
                float refl_rad[3];
                SageRtHit rhit;
                if (sage_rt_scene_trace_ray(j->scene, pos, refl, 0.005f, 180.0f, &rhit)) {
                    float rndl = fmaxf(0.0f, c_dot3(rhit.normal, p->sun_dir));
                    for (int k = 0; k < 3; ++k) {
                        refl_rad[k] = rhit.emissive[k] + rhit.albedo[k] * (p->sun_color[k] * rndl + p->sky_horizon[k] * 0.20f);
                    }
                } else {
                    eval_sky_gt(p, refl, refl_rad);
                }

                float fres = c_clampf((0.04f + 0.88f * chit.metallic) +
                                      (1.0f - fmaxf(0.0f, -rdot)) * 0.35f * (1.0f - chit.roughness),
                                      0.0f, 0.95f);
                float spec_w = c_clampf(1.0f - chit.roughness * 0.75f, 0.05f, 1.0f);
                for (int k = 0; k < 3; ++k) {
                    float diff_tot = direct[k] + chit.albedo[k] * gi_rad[k] * 0.26f;
                    acc[k] += diff_tot * (1.0f - fres * spec_w) + refl_rad[k] * (fres * spec_w);
                }
            }

            j->io->noisy_radiance_rgba[idx*4u + 0u] = acc[0] * inv_spp;
            j->io->noisy_radiance_rgba[idx*4u + 1u] = acc[1] * inv_spp;
            j->io->noisy_radiance_rgba[idx*4u + 2u] = acc[2] * inv_spp;
            j->io->noisy_radiance_rgba[idx*4u + 3u] = 1.0f;
        }
    }
}

static void* cuda_rt_create(const SageRtConfig* cfg, const SageAllocator* alloc) {
    if (!cfg || cfg->width == 0u || cfg->height == 0u) return NULL;
    CudaRtBackend* bk = (CudaRtBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
    if (!bk) return NULL;
    bk->allocator = *alloc;
    bk->job_pool = cfg->job_pool;
    bk->width = cfg->width;
    bk->height = cfg->height;
    return bk;
}

static void cuda_rt_destroy(void* impl) {
    CudaRtBackend* bk = (CudaRtBackend*)impl;
    if (!bk) return;
    SageAllocator alloc = bk->allocator;
    sage_free(&alloc, bk);
}

static SageResult cuda_rt_upload(void* impl, const SageRtScene* scene) {
    (void)impl; (void)scene;
    return SAGE_OK;
}

static SageResult cuda_rt_trace(void* impl,
                                const SageRtScene* scene,
                                const SageRtFrameParams* params,
                                SageRtFrameBuffers* io_buffers,
                                SageRtStats* out_stats) {
    CudaRtBackend* bk = (CudaRtBackend*)impl;
    if (!bk || !scene || !params || !io_buffers) return SAGE_ERR_ARGUMENT;

#ifdef SAGE_HAVE_CUDA
    {
        uint32_t node_cnt = sage_rt_scene_bvh_node_count(scene);
        uint32_t prim_cnt = sage_rt_scene_primitive_count(scene);
        const SageRtBvhNode* nodes = sage_rt_scene_bvh_nodes(scene);
        const SageRtPrimitive* prims = sage_rt_scene_primitives(scene);
        if (nodes && prims && node_cnt > 0u && prim_cnt > 0u) {
            SageCudaRtParams cp;
            memset(&cp, 0, sizeof(cp));
            memcpy(cp.cam_pos, params->cam_pos, sizeof(float) * 3u);
            memcpy(cp.cam_fwd, params->cam_forward, sizeof(float) * 3u);
            memcpy(cp.cam_right, params->cam_right, sizeof(float) * 3u);
            memcpy(cp.cam_up, params->cam_up, sizeof(float) * 3u);
            memcpy(cp.sun_dir_fov, params->sun_dir, sizeof(float) * 3u);
            cp.sun_dir_fov[3] = params->fov_y_rad;
            memcpy(cp.sun_color_aspect, params->sun_color, sizeof(float) * 3u);
            cp.sun_color_aspect[3] = (float)bk->width / (float)bk->height;
            memcpy(cp.sky_zenith, params->sky_zenith, sizeof(float) * 3u);
            memcpy(cp.sky_horizon, params->sky_horizon, sizeof(float) * 3u);
            cp.width = bk->width;
            cp.height = bk->height;
            cp.spp = (params->samples_per_pixel > 1u) ? params->samples_per_pixel : g_cuda_spp;
            cp.frame_index = params->frame_index;
            cp.mat_count = sage_rt_scene_material_count(scene);
            cp.max_bounces = params->max_bounces ? params->max_bounces : 6u;
            cp.enable_dispersion = (params->enable_dispersion >= 0) ? 1u : 0u;
            cp.enable_random_walk_sss = (params->enable_random_walk_sss != 0) ? 1u : 0u;
            uint64_t gpu_bytes = 0u;
            if (sage_rt_cuda_launch_pathtrace(
                    nodes, node_cnt, prims, prim_cnt,
                    sage_rt_scene_materials_gpu(scene), cp.mat_count, &cp,
                    io_buffers->noisy_radiance_rgba, io_buffers->gbuf_normal_rough,
                    io_buffers->gbuf_albedo_depth, io_buffers->diffuse_radiance_rgba,
                    io_buffers->specular_radiance_rgba, io_buffers->transmission_radiance_rgba,
                    io_buffers->diffuse_albedo_rgba, io_buffers->specular_albedo_rgba,
                    io_buffers->miss_mask, io_buffers->lobe_id_mask, &gpu_bytes) == 0) {
                size_t npix = (size_t)bk->width * (size_t)bk->height;
                memset(io_buffers->motion_vectors_xy, 0, npix * 2u * sizeof(float));
                if (out_stats) {
                    uint32_t traced = 0u;
                    for (size_t i = 0u; i < npix; ++i) if (io_buffers->miss_mask[i]) traced++;
                    out_stats->active_backend = SAGE_RT_BACKEND_CUDA;
                    out_stats->width = bk->width;
                    out_stats->height = bk->height;
                    out_stats->total_pixels = (uint32_t)npix;
                    out_stats->ssr_hit_pixels = 0u;
                    out_stats->rt_traced_pixels = traced;
                    out_stats->bvh_nodes = node_cnt;
                    out_stats->primitives = prim_cnt;
                    out_stats->gpu_bytes_used = gpu_bytes;
                    out_stats->trace_time_ms = 0.0;
                }
                return SAGE_OK;
            }
        }
    }
#endif

    if (sage_rt_scene_material_count(scene) > 0u) {
        SageRtConfig cfg = sage_rt_config_default();
        cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
        cfg.width = bk->width; cfg.height = bk->height; cfg.job_pool = bk->job_pool;
        SageRayTracer* reference = sage_rt_create(&cfg, &bk->allocator);
        if (!reference) return SAGE_ERR_NOMEM;
        SageRtFrameParams p = *params;
        if (p.samples_per_pixel < 2u) p.samples_per_pixel = g_cuda_spp;
        SageResult r = sage_rt_trace_frame(reference, scene, &p, io_buffers);
        if (out_stats && r == SAGE_OK) sage_rt_get_stats(reference, out_stats);
        /* This build dispatches host work: preserve CPU_REF and zero device bytes. */
        sage_rt_destroy(reference);
        return r;
    }

    CudaRowJob job;
    job.scene = scene;
    job.params = params;
    job.io = io_buffers;
    job.width = bk->width;
    job.height = bk->height;
    job.spp = g_cuda_spp;

    if (bk->job_pool) {
        (void)sage_jobs_parallel_for(bk->job_pool, bk->height, 4u, cuda_gt_trace_rows, &job);
    } else {
        cuda_gt_trace_rows(0u, bk->height, 0u, &job);
    }

    size_t guide_bytes=(size_t)bk->width*bk->height*4u*sizeof(float);
    if (io_buffers->diffuse_radiance_rgba) memset(io_buffers->diffuse_radiance_rgba,0,guide_bytes);
    if (io_buffers->specular_radiance_rgba) memset(io_buffers->specular_radiance_rgba,0,guide_bytes);
    if (io_buffers->transmission_radiance_rgba) memset(io_buffers->transmission_radiance_rgba,0,guide_bytes);
    if (io_buffers->lobe_id_mask) memset(io_buffers->lobe_id_mask,0,(size_t)bk->width*bk->height);
    if (out_stats) {
        size_t npix = (size_t)bk->width * (size_t)bk->height;
        uint32_t traced = 0u;
        for (size_t i = 0u; i < npix; ++i) if (io_buffers->miss_mask[i]) traced++;
        out_stats->active_backend = SAGE_RT_BACKEND_CPU_REF;
        out_stats->width = bk->width;
        out_stats->height = bk->height;
        out_stats->total_pixels = (uint32_t)npix;
        out_stats->ssr_hit_pixels = 0u;
        out_stats->rt_traced_pixels = traced;
        out_stats->bvh_nodes = sage_rt_scene_bvh_node_count(scene);
        out_stats->primitives = sage_rt_scene_primitive_count(scene);
        out_stats->gpu_bytes_used = 0;
        out_stats->trace_time_ms = 0.0;
    }
    return SAGE_OK;
}

static const SageRayTracerOps kCudaRtOps = {
    SAGE_RT_BACKEND_CUDA, "cuda_optix_gt",
    cuda_rt_create, cuda_rt_destroy, cuda_rt_upload, cuda_rt_trace
};

SageResult sage_rt_cuda_register(void) {
    return sage_rt_register_backend(&kCudaRtOps);
}

void sage_rt_hw_register_all(void) {
    (void)sage_rt_vk_hw_register();
    (void)sage_rt_cuda_register();
    (void)sage_denoise_npu_register();
}

void sage_rt_hw_query_caps(const SageGpuDevice* gpu, SageRtHwCaps* out_caps) {
    if (!out_caps) return;
    memset(out_caps, 0, sizeof(*out_caps));
    if (gpu) {
        SageGpuInfo info;
        sage_gpu_device_info(gpu, &info);
        out_caps->vk_ray_query_available = (info.backend == SAGE_GPU_BACKEND_VULKAN && info.has_ray_query) ? 1 : 0;
    }
    if (g_metal_probe_fn) {
        g_metal_probe_fn(&out_caps->metal_rt_available,
                         &out_caps->metal_hw_raytracing,
                         out_caps->metal_device_name,
                         sizeof(out_caps->metal_device_name));
    }
#ifdef SAGE_HAVE_CUDA
    out_caps->cuda_driver_available = 1;
    strncpy(out_caps->cuda_device_name, "NVIDIA CUDA/OptiX RTX", sizeof(out_caps->cuda_device_name) - 1u);
#else
    out_caps->cuda_driver_available = 0;
    strncpy(out_caps->cuda_device_name, "CPU Path-Traced Ground-Truth Oracle", sizeof(out_caps->cuda_device_name) - 1u);
#endif
    SageNpuDriverKind ndk = sage_npu_probe_driver(out_caps->npu_driver_name, sizeof(out_caps->npu_driver_name));
    out_caps->npu_hw_available = (ndk != SAGE_NPU_DRIVER_INT8_EMU) ? 1 : 0;
}
