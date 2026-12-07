/*
 * SAGE M8.5 Unified Spatio-Temporal Reconstruction & SVGF Denoiser (pure C99).
 *
 * Implements:
 *   - SVGF CPU (temporal reprojection via motion vectors + 3-pass à-trous wavelet)
 *   - SVGF Vulkan Compute (8x8 Valhall workgroups, Mali-G610 tuned)
 *   - Compact 8-byte/pixel INT8 feature tensor pack/unpack for RK3588 6 TOPS NPU
 *   - Pluggable SageDenoiserOps registry for M13 RK3588 NPU DMA VMO backend
 */
#include "sage/sage_denoise.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t dn_now_ns(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
#endif
    return 0u;
}

static float dn_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float dn_luma(float r, float g, float b) {
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

const char* sage_denoise_backend_name(SageDenoiserBackendKind kind) {
    switch (kind) {
    case SAGE_DENOISER_AUTO:         return "auto";
    case SAGE_DENOISER_SVGF_CPU:     return "svgf_cpu";
    case SAGE_DENOISER_SVGF_VK_COMP: return "svgf_vk_compute";
    case SAGE_DENOISER_NPU_RK3588:   return "npu_rk3588";
    default:                         return "unknown";
    }
}

/* =========================================================================
 * Built-in SVGF CPU Backend (Temporal Reprojection + À-Trous Wavelet)
 * =========================================================================*/
typedef struct CpuSvgfBackend {
    SageAllocator allocator;
    SageDenoiserConfig cfg;
    float* history_rgba;
    float* prev_normal_depth; /* xyz = prev normal, w = prev depth */
    float* moments;           /* x = E[L], y = E[L^2] */
    float* ping_rgba;
    float* pong_rgba;
    float* aux_accum_rgba;    /* M18: accumulator for separated diffuse/spec/trans recombination */
    int has_history;
    uint32_t accepted_count;
} CpuSvgfBackend;

static void* cpu_svgf_create(const SageDenoiserConfig* cfg, const SageAllocator* alloc) {
    CpuSvgfBackend* bk = (CpuSvgfBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
    if (!bk) return NULL;
    bk->allocator = *alloc;
    bk->cfg = *cfg;
    size_t n = (size_t)cfg->width * (size_t)cfg->height;
    bk->history_rgba      = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    bk->prev_normal_depth = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    bk->moments           = (float*)sage_calloc(alloc, n * 2u, sizeof(float));
    bk->ping_rgba         = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    bk->pong_rgba         = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    bk->aux_accum_rgba    = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    if (!bk->history_rgba || !bk->prev_normal_depth || !bk->moments ||
        !bk->ping_rgba || !bk->pong_rgba || !bk->aux_accum_rgba) {
        sage_free(alloc, bk->history_rgba);
        sage_free(alloc, bk->prev_normal_depth);
        sage_free(alloc, bk->moments);
        sage_free(alloc, bk->ping_rgba);
        sage_free(alloc, bk->pong_rgba);
        sage_free(alloc, bk->aux_accum_rgba);
        sage_free(alloc, bk);
        return NULL;
    }
    return bk;
}

static void cpu_svgf_destroy(void* impl) {
    CpuSvgfBackend* bk = (CpuSvgfBackend*)impl;
    if (!bk) return;
    SageAllocator alloc = bk->allocator;
    sage_free(&alloc, bk->history_rgba);
    sage_free(&alloc, bk->prev_normal_depth);
    sage_free(&alloc, bk->moments);
    sage_free(&alloc, bk->ping_rgba);
    sage_free(&alloc, bk->pong_rgba);
    sage_free(&alloc, bk->aux_accum_rgba);
    sage_free(&alloc, bk);
}

static void cpu_svgf_reset(void* impl) {
    CpuSvgfBackend* bk = (CpuSvgfBackend*)impl;
    if (bk) bk->has_history = 0;
}

typedef struct AtrousCtx {
    const CpuSvgfBackend* bk;
    const SageRtFrameBuffers* in;
    const float* src;
    float* dst;
    int step;
    int lobe_channel; /* 0 = combined/diffuse, 1 = specular, 2 = transmission */
} AtrousCtx;

static void cpu_atrous_rows(uint32_t y0, uint32_t y1, uint32_t tid, void* raw) {
    static const float kKernel[3] = { 1.0f, 2.0f / 3.0f, 1.0f / 6.0f };
    const AtrousCtx* c = (const AtrousCtx*)raw;
    const CpuSvgfBackend* bk = c->bk;
    uint32_t w = bk->cfg.width, h = bk->cfg.height;
    int step = c->step;
    const uint8_t* lobes = c->in->lobe_id_mask;
    (void)tid;

    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint32_t idx = y * w + x;
            float depth0 = c->in->gbuf_albedo_depth[idx * 4u + 3u];
            if (depth0 <= 0.0f) {
                memcpy(&c->dst[idx * 4u], &c->src[idx * 4u], sizeof(float) * 4u);
                continue;
            }
            const float* n0 = &c->in->gbuf_normal_rough[idx * 4u];
            float rough0 = n0[3];
            uint8_t lobe0 = lobes ? lobes[idx] : 0u;

            /* Mirror specular & sharp refractive transmission bypass heavy spatial blur */
            if ((c->lobe_channel == 1 && rough0 < 0.08f && step > 1) ||
                (c->lobe_channel == 2 && step > 1)) {
                memcpy(&c->dst[idx * 4u], &c->src[idx * 4u], sizeof(float) * 4u);
                continue;
            }

            const float* col0 = &c->src[idx * 4u];
            float lum0 = dn_luma(col0[0], col0[1], col0[2]);
            float m1 = bk->moments[idx * 2u + 0u];
            float m2 = bk->moments[idx * 2u + 1u];
            float var = fmaxf(0.002f, m2 - m1 * m1);
            float luma_scale = 1.0f;
            float norm_exp = bk->cfg.phi_normal;
            if (c->lobe_channel == 1) {
                luma_scale = 0.45f + 0.55f * rough0;
                norm_exp = bk->cfg.phi_normal * (2.0f - rough0);
            } else if (c->lobe_channel == 2 || lobe0 == (uint8_t)SAGE_RT_LOBE_TRANSMISSION ||
                       lobe0 == (uint8_t)SAGE_RT_LOBE_CLEARCOAT) {
                luma_scale = 0.35f;
                norm_exp = bk->cfg.phi_normal * 2.0f;
            }
            float sigma_l = bk->cfg.phi_luma * luma_scale * sqrtf(var) + (c->lobe_channel == 0 ? 0.08f : 0.03f);

            float acc[3] = { 0.0f, 0.0f, 0.0f };
            float wsum = 0.0f;

            for (int dy = -2; dy <= 2; ++dy) {
                int ny = (int)y + dy * step;
                if (ny < 0 || ny >= (int)h) continue;
                float ky = kKernel[abs(dy)];
                for (int dx = -2; dx <= 2; ++dx) {
                    int nx = (int)x + dx * step;
                    if (nx < 0 || nx >= (int)w) continue;
                    uint32_t nidx = (uint32_t)ny * w + (uint32_t)nx;
                    float depth1 = c->in->gbuf_albedo_depth[nidx * 4u + 3u];
                    if (depth1 <= 0.0f) continue;

                    /* M18: strict lobe-boundary edge stop prevents glass/clearcoat/specular smear */
                    if (lobes && lobes[nidx] != lobe0) continue;

                    const float* n1 = &c->in->gbuf_normal_rough[nidx * 4u];
                    const float* col1 = &c->src[nidx * 4u];
                    float ndot = fmaxf(0.0f, n0[0]*n1[0] + n0[1]*n1[1] + n0[2]*n1[2]);
                    float wn = powf(ndot, norm_exp);
                    float dz = fabsf(depth0 - depth1) / (fmaxf(depth0, 0.25f) * 0.12f);
                    float wd = expf(-dz * bk->cfg.phi_depth);
                    float lum1 = dn_luma(col1[0], col1[1], col1[2]);
                    float wl = expf(-fabsf(lum0 - lum1) / sigma_l);
                    float wt = kKernel[abs(dx)] * ky * wn * wd * wl;

                    acc[0] += col1[0] * wt;
                    acc[1] += col1[1] * wt;
                    acc[2] += col1[2] * wt;
                    wsum += wt;
                }
            }
            if (wsum > 1e-6f) {
                float inv = 1.0f / wsum;
                c->dst[idx * 4u + 0u] = acc[0] * inv;
                c->dst[idx * 4u + 1u] = acc[1] * inv;
                c->dst[idx * 4u + 2u] = acc[2] * inv;
                c->dst[idx * 4u + 3u] = 1.0f;
            } else {
                memcpy(&c->dst[idx * 4u], col0, sizeof(float) * 4u);
            }
        }
    }
}

static float measure_spatial_variance(const float* rgba, uint32_t w, uint32_t h) {
    if (w < 3u || h < 3u) return 0.0f;
    double acc = 0.0;
    uint32_t count = 0u;
    for (uint32_t y = 1u; y + 1u < h; ++y) {
        for (uint32_t x = 1u; x + 1u < w; ++x) {
            uint32_t idx = y * w + x;
            float l0 = dn_luma(rgba[idx*4u], rgba[idx*4u+1u], rgba[idx*4u+2u]);
            float lx = dn_luma(rgba[(idx+1u)*4u], rgba[(idx+1u)*4u+1u], rgba[(idx+1u)*4u+2u]);
            float ly = dn_luma(rgba[(idx+w)*4u], rgba[(idx+w)*4u+1u], rgba[(idx+w)*4u+2u]);
            float d = (l0 - lx) * (l0 - lx) + (l0 - ly) * (l0 - ly);
            acc += (double)d;
            count++;
        }
    }
    return count ? (float)(acc / (double)count) : 0.0f;
}

static SageResult cpu_svgf_denoise(void* impl,
                                   const SageRtFrameBuffers* input,
                                   float* out_denoised_rgba,
                                   SageDenoiserStats* out_stats) {
    CpuSvgfBackend* bk = (CpuSvgfBackend*)impl;
    uint64_t t0 = dn_now_ns();
    if (!bk || !input || !out_denoised_rgba) return SAGE_ERR_ARGUMENT;
    uint32_t w = bk->cfg.width, h = bk->cfg.height;
    if (input->width != w || input->height != h) return SAGE_ERR_ARGUMENT;

    size_t n = (size_t)w * (size_t)h;
    uint32_t accepted = 0u;
    float alpha_cfg = dn_clampf(bk->cfg.temporal_alpha, 0.02f, 1.0f);

    /* 1. Temporal reprojection & disocclusion rejection */
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint32_t idx = y * w + x;
            const float* cur = &input->noisy_radiance_rgba[idx * 4u];
            float depth = input->gbuf_albedo_depth[idx * 4u + 3u];
            const float* nrm = &input->gbuf_normal_rough[idx * 4u];
            float lum = dn_luma(cur[0], cur[1], cur[2]);

            int ok_hist = 0;
            uint32_t hidx = idx;
            if (bk->has_history && depth > 0.0f) {
                float u = ((float)x + 0.5f) / (float)w + input->motion_vectors_xy[idx * 2u + 0u];
                float v = ((float)y + 0.5f) / (float)h + input->motion_vectors_xy[idx * 2u + 1u];
                int hx = (int)floorf(u * (float)w);
                int hy = (int)floorf(v * (float)h);
                if (hx >= 0 && hx < (int)w && hy >= 0 && hy < (int)h) {
                    hidx = (uint32_t)hy * w + (uint32_t)hx;
                    float pd = bk->prev_normal_depth[hidx * 4u + 3u];
                    const float* pn = &bk->prev_normal_depth[hidx * 4u];
                    float nd = nrm[0]*pn[0] + nrm[1]*pn[1] + nrm[2]*pn[2];
                    if (pd > 0.0f && fabsf(pd - depth) < depth * 0.12f + 0.15f && nd > 0.85f) {
                        ok_hist = 1;
                    }
                }
            }

            if (ok_hist) {
                accepted++;
                for (int k = 0; k < 3; ++k) {
                    bk->ping_rgba[idx * 4u + (uint32_t)k] =
                        bk->history_rgba[hidx * 4u + (uint32_t)k] * (1.0f - alpha_cfg) +
                        cur[k] * alpha_cfg;
                }
                bk->ping_rgba[idx * 4u + 3u] = 1.0f;
                bk->moments[idx * 2u + 0u] = bk->moments[hidx * 2u + 0u] * (1.0f - alpha_cfg) + lum * alpha_cfg;
                bk->moments[idx * 2u + 1u] = bk->moments[hidx * 2u + 1u] * (1.0f - alpha_cfg) + lum * lum * alpha_cfg;
            } else {
                memcpy(&bk->ping_rgba[idx * 4u], cur, sizeof(float) * 4u);
                bk->moments[idx * 2u + 0u] = lum;
                bk->moments[idx * 2u + 1u] = lum * lum;
            }
        }
    }

    /* Save temporal history before spatial blur */
    memcpy(bk->history_rgba, bk->ping_rgba, n * 4u * sizeof(float));
    for (size_t i = 0u; i < n; ++i) {
        bk->prev_normal_depth[i * 4u + 0u] = input->gbuf_normal_rough[i * 4u + 0u];
        bk->prev_normal_depth[i * 4u + 1u] = input->gbuf_normal_rough[i * 4u + 1u];
        bk->prev_normal_depth[i * 4u + 2u] = input->gbuf_normal_rough[i * 4u + 2u];
        bk->prev_normal_depth[i * 4u + 3u] = input->gbuf_albedo_depth[i * 4u + 3u];
    }
    bk->has_history = 1;

    /* 2. Multi-pass à-trous edge-avoiding wavelet filter
     * M18: If separated diffuse/specular/transmission demodulation guides are populated
     * and enabled, filter each lobe with tailored edge-stopping and recombine! */
    uint32_t iters = bk->cfg.atrous_iterations ? bk->cfg.atrous_iterations : 3u;
    int use_sep = 0;
    if (bk->cfg.enable_separated_lobes &&
        input->diffuse_radiance_rgba &&
        input->specular_radiance_rgba &&
        input->transmission_radiance_rgba) {
        /* Verify guides carry signal matching noisy_radiance (not an unpopulated legacy copy) */
        double guide_energy = 0.0;
        size_t stride = n > 64u ? n / 64u : 1u;
        for (size_t i = 0u; i < n; i += stride) {
            guide_energy += (double)input->diffuse_radiance_rgba[i * 4u + 0u] +
                            (double)input->specular_radiance_rgba[i * 4u + 0u] +
                            (double)input->transmission_radiance_rgba[i * 4u + 0u];
        }
        if (guide_energy > 1e-3) use_sep = 1;
    }

    if (use_sep) {
        /* Pass A: Filter diffuse lobe (full iterations) */
        memcpy(bk->ping_rgba, input->diffuse_radiance_rgba, n * 4u * sizeof(float));
        float* cur_src = bk->ping_rgba;
        float* cur_dst = bk->pong_rgba;
        for (uint32_t it = 0u; it < iters; ++it) {
            AtrousCtx ctx = { bk, input, cur_src, cur_dst, 1 << it, 0 };
            if (bk->cfg.job_pool) sage_jobs_parallel_for(bk->cfg.job_pool, h, 4u, cpu_atrous_rows, &ctx);
            else cpu_atrous_rows(0u, h, 0u, &ctx);
            float* tmp = cur_src; cur_src = cur_dst; cur_dst = tmp;
        }
        memcpy(bk->aux_accum_rgba, cur_src, n * 4u * sizeof(float));

        /* Pass B: Filter specular/clearcoat/sheen lobe (roughness-clamped 2 passes) */
        memcpy(bk->ping_rgba, input->specular_radiance_rgba, n * 4u * sizeof(float));
        cur_src = bk->ping_rgba; cur_dst = bk->pong_rgba;
        uint32_t spec_iters = iters > 2u ? 2u : iters;
        for (uint32_t it = 0u; it < spec_iters; ++it) {
            AtrousCtx ctx = { bk, input, cur_src, cur_dst, 1 << it, 1 };
            if (bk->cfg.job_pool) sage_jobs_parallel_for(bk->cfg.job_pool, h, 4u, cpu_atrous_rows, &ctx);
            else cpu_atrous_rows(0u, h, 0u, &ctx);
            float* tmp = cur_src; cur_src = cur_dst; cur_dst = tmp;
        }
        for (size_t i = 0u; i < n; ++i) {
            bk->aux_accum_rgba[i * 4u + 0u] += cur_src[i * 4u + 0u];
            bk->aux_accum_rgba[i * 4u + 1u] += cur_src[i * 4u + 1u];
            bk->aux_accum_rgba[i * 4u + 2u] += cur_src[i * 4u + 2u];
        }

        /* Pass C: Filter transmission/refraction lobe (1 crisp edge-preserving pass) */
        memcpy(bk->ping_rgba, input->transmission_radiance_rgba, n * 4u * sizeof(float));
        {
            AtrousCtx ctx = { bk, input, bk->ping_rgba, bk->pong_rgba, 1, 2 };
            if (bk->cfg.job_pool) sage_jobs_parallel_for(bk->cfg.job_pool, h, 4u, cpu_atrous_rows, &ctx);
            else cpu_atrous_rows(0u, h, 0u, &ctx);
        }
        for (size_t i = 0u; i < n; ++i) {
            out_denoised_rgba[i * 4u + 0u] = bk->aux_accum_rgba[i * 4u + 0u] + bk->pong_rgba[i * 4u + 0u];
            out_denoised_rgba[i * 4u + 1u] = bk->aux_accum_rgba[i * 4u + 1u] + bk->pong_rgba[i * 4u + 1u];
            out_denoised_rgba[i * 4u + 2u] = bk->aux_accum_rgba[i * 4u + 2u] + bk->pong_rgba[i * 4u + 2u];
            out_denoised_rgba[i * 4u + 3u] = 1.0f;
        }
    } else {
        float* cur_src = bk->ping_rgba;
        float* cur_dst = bk->pong_rgba;
        for (uint32_t it = 0u; it < iters; ++it) {
            AtrousCtx ctx;
            ctx.bk = bk;
            ctx.in = input;
            ctx.src = cur_src;
            ctx.dst = cur_dst;
            ctx.step = 1 << it;
            ctx.lobe_channel = 0;
            if (bk->cfg.job_pool) {
                sage_jobs_parallel_for(bk->cfg.job_pool, h, 4u, cpu_atrous_rows, &ctx);
            } else {
                cpu_atrous_rows(0u, h, 0u, &ctx);
            }
            float* tmp = cur_src;
            cur_src = cur_dst;
            cur_dst = tmp;
        }
        memcpy(out_denoised_rgba, cur_src, n * 4u * sizeof(float));
    }
    uint64_t t1 = dn_now_ns();

    if (out_stats) {
        out_stats->active_backend = SAGE_DENOISER_SVGF_CPU;
        out_stats->width = w;
        out_stats->height = h;
        out_stats->temporal_accept_ratio = n ? ((float)accepted / (float)n) : 0.0f;
        out_stats->input_variance = measure_spatial_variance(input->noisy_radiance_rgba, w, h);
        out_stats->output_variance = measure_spatial_variance(out_denoised_rgba, w, h);
        out_stats->gpu_bytes_used = 0u;
        out_stats->denoise_time_ms = (double)(t1 - t0) / 1e6;
    }
    return SAGE_OK;
}

/* =========================================================================
 * Built-in SVGF Vulkan Compute Backend (Mali-G610 8x8 Workgroups)
 * =========================================================================*/
typedef struct VkSvgfParams {
    uint32_t dims[4];   /* width, height, step_size, pass_mode (0=temporal, 1=atrous) */
    float weights[4];   /* temporal_alpha, phi_normal, phi_depth, phi_luma */
} VkSvgfParams;

typedef struct VkSvgfBackend {
    SageAllocator allocator;
    SageDenoiserConfig cfg;
    SageGpuDevice* gpu;
    SageGpuShader shader;
    SageGpuPipeline pipeline;
    SageGpuBuffer buf_params;
    SageGpuBuffer buf_src;
    SageGpuBuffer buf_dst;
    SageGpuBuffer buf_hist;
    SageGpuBuffer buf_gbuf_nr;
    SageGpuBuffer buf_gbuf_ad;
    SageGpuBuffer buf_prev_nd;
    SageGpuBuffer buf_motion;
    SageGpuBuffer buf_lobe;
    uint32_t* tmp_lobe_u32;
    int has_history;
    uint64_t gpu_bytes;
} VkSvgfBackend;

static void vk_svgf_destroy(void* impl) {
    VkSvgfBackend* bk = (VkSvgfBackend*)impl;
    if (!bk) return;
    if (bk->gpu) {
        sage_gpu_pipeline_destroy(bk->gpu, bk->pipeline);
        sage_gpu_shader_destroy(bk->gpu, bk->shader);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_params);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_src);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_dst);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_hist);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_gbuf_nr);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_gbuf_ad);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_prev_nd);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_motion);
        sage_gpu_buffer_destroy(bk->gpu, bk->buf_lobe);
    }
    SageAllocator alloc = bk->allocator;
    sage_free(&alloc, bk->tmp_lobe_u32);
    sage_free(&alloc, bk);
}

static void* vk_svgf_create(const SageDenoiserConfig* cfg, const SageAllocator* alloc) {
    SageGpuInfo info;
    if (!cfg || !cfg->gpu || !cfg->compute_shader || !cfg->compute_shader->spirv_words) {
        return NULL;
    }
    sage_gpu_device_info(cfg->gpu, &info);
    if (info.backend != SAGE_GPU_BACKEND_VULKAN || !info.has_compute) return NULL;

    VkSvgfBackend* bk = (VkSvgfBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
    if (!bk) return NULL;
    bk->allocator = *alloc;
    bk->cfg = *cfg;
    bk->gpu = cfg->gpu;

    SageGpuShaderDesc sdesc;
    memset(&sdesc, 0, sizeof(sdesc));
    sdesc.stage = SAGE_GPU_STAGE_COMPUTE;
    sdesc.entry_point = "main";
    sdesc.spirv_words = cfg->compute_shader->spirv_words;
    sdesc.spirv_word_count = cfg->compute_shader->spirv_word_count;
    if (sage_gpu_shader_create(bk->gpu, &sdesc, &bk->shader) != SAGE_OK) {
        vk_svgf_destroy(bk);
        return NULL;
    }

    SageGpuComputePipelineDesc pdesc;
    memset(&pdesc, 0, sizeof(pdesc));
    pdesc.compute_shader = bk->shader;
    pdesc.push_constant_size = sizeof(VkSvgfParams);
    pdesc.storage_buffer_count = 8u; /* 0..6 + 7 lobe_id_mask */
    if (sage_gpu_compute_pipeline_create(bk->gpu, &pdesc, &bk->pipeline) != SAGE_OK) {
        vk_svgf_destroy(bk);
        return NULL;
    }

    uint64_t npix = (uint64_t)cfg->width * (uint64_t)cfg->height;
    SageGpuBufferDesc bdesc;
    memset(&bdesc, 0, sizeof(bdesc));
    bdesc.usage = SAGE_GPU_BUFFER_STORAGE;
    bdesc.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    bdesc.size_bytes = npix * 4u * sizeof(float);

    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_src) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_dst) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_hist) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_gbuf_nr) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_gbuf_ad) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_prev_nd) != SAGE_OK) {
        vk_svgf_destroy(bk);
        return NULL;
    }
    bk->gpu_bytes += bdesc.size_bytes * 6u;

    bdesc.size_bytes = npix * 2u * sizeof(float);
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_motion) != SAGE_OK) {
        vk_svgf_destroy(bk);
        return NULL;
    }
    bk->gpu_bytes += bdesc.size_bytes;

    bdesc.size_bytes = npix * sizeof(uint32_t);
    if (sage_gpu_buffer_create(bk->gpu, &bdesc, &bk->buf_lobe) != SAGE_OK) {
        vk_svgf_destroy(bk);
        return NULL;
    }
    bk->gpu_bytes += bdesc.size_bytes;
    bk->tmp_lobe_u32 = (uint32_t*)sage_calloc(alloc, (size_t)npix, sizeof(uint32_t));
    if (!bk->tmp_lobe_u32) {
        vk_svgf_destroy(bk);
        return NULL;
    }
    return bk;
}

static void vk_svgf_reset(void* impl) {
    VkSvgfBackend* bk = (VkSvgfBackend*)impl;
    if (bk) bk->has_history = 0;
}

static SageResult vk_svgf_denoise(void* impl,
                                  const SageRtFrameBuffers* input,
                                  float* out_denoised_rgba,
                                  SageDenoiserStats* out_stats) {
    VkSvgfBackend* bk = (VkSvgfBackend*)impl;
    uint64_t t0 = dn_now_ns();
    if (!bk || !input || !out_denoised_rgba) return SAGE_ERR_ARGUMENT;
    uint32_t w = bk->cfg.width, h = bk->cfg.height;
    uint64_t npix = (uint64_t)w * (uint64_t)h;
    uint64_t v4 = npix * 4u * sizeof(float);
    uint64_t v2 = npix * 2u * sizeof(float);

    if (input->lobe_id_mask) {
        for (uint64_t i = 0u; i < npix; ++i) bk->tmp_lobe_u32[i] = (uint32_t)input->lobe_id_mask[i];
    } else {
        memset(bk->tmp_lobe_u32, 0, (size_t)npix * sizeof(uint32_t));
    }
    if (sage_gpu_buffer_upload(bk->gpu, bk->buf_src, 0u, input->noisy_radiance_rgba, v4) != SAGE_OK ||
        sage_gpu_buffer_upload(bk->gpu, bk->buf_gbuf_nr, 0u, input->gbuf_normal_rough, v4) != SAGE_OK ||
        sage_gpu_buffer_upload(bk->gpu, bk->buf_gbuf_ad, 0u, input->gbuf_albedo_depth, v4) != SAGE_OK ||
        sage_gpu_buffer_upload(bk->gpu, bk->buf_motion, 0u, input->motion_vectors_xy, v2) != SAGE_OK ||
        sage_gpu_buffer_upload(bk->gpu, bk->buf_lobe, 0u, bk->tmp_lobe_u32, npix * sizeof(uint32_t)) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    uint32_t gx = (w + 7u) / 8u;
    uint32_t gy = (h + 7u) / 8u;
    uint32_t iters = bk->cfg.atrous_iterations ? bk->cfg.atrous_iterations : 3u;

    if (sage_gpu_frame_begin(bk->gpu) != SAGE_OK) return SAGE_ERR_RENDER;
    sage_gpu_cmd_bind_pipeline(bk->gpu, bk->pipeline);

    /* Pass 0: Temporal reprojection (src + hist -> dst, updates hist & prev_nd) */
    VkSvgfParams pc;
    pc.dims[0] = w; pc.dims[1] = h; pc.dims[2] = 1u;
    pc.dims[3] = bk->has_history ? 0u : 2u; /* 0 = temporal blend, 2 = init history */
    pc.weights[0] = bk->cfg.temporal_alpha;
    pc.weights[1] = bk->cfg.phi_normal;
    pc.weights[2] = bk->cfg.phi_depth;
    pc.weights[3] = bk->cfg.phi_luma;

    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 0u, bk->buf_src);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 1u, bk->buf_dst);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 2u, bk->buf_hist);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 3u, bk->buf_gbuf_nr);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 4u, bk->buf_gbuf_ad);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 5u, bk->buf_prev_nd);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 6u, bk->buf_motion);
    sage_gpu_cmd_bind_storage_buffer(bk->gpu, 7u, bk->buf_lobe);
    sage_gpu_cmd_push_constants(bk->gpu, &pc, sizeof(pc));
    sage_gpu_cmd_dispatch(bk->gpu, gx, gy, 1u);
    sage_gpu_cmd_memory_barrier(bk->gpu);

    /* Passes 1..iters: À-Trous edge-avoiding wavelet ping-pong (dst <-> src) */
    SageGpuBuffer cur_in = bk->buf_dst;
    SageGpuBuffer cur_out = bk->buf_src;
    for (uint32_t it = 0u; it < iters; ++it) {
        pc.dims[2] = 1u << it;
        pc.dims[3] = 1u; /* atrous pass */
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 0u, cur_in);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 1u, cur_out);
        sage_gpu_cmd_push_constants(bk->gpu, &pc, sizeof(pc));
        sage_gpu_cmd_dispatch(bk->gpu, gx, gy, 1u);
        sage_gpu_cmd_memory_barrier(bk->gpu);
        SageGpuBuffer tmp = cur_in; cur_in = cur_out; cur_out = tmp;
    }

    if (sage_gpu_frame_end(bk->gpu) != SAGE_OK) return SAGE_ERR_RENDER;
    bk->has_history = 1;

    if (sage_gpu_buffer_readback(bk->gpu, cur_in, 0u, out_denoised_rgba, v4) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    uint64_t t1 = dn_now_ns();
    if (out_stats) {
        out_stats->active_backend = SAGE_DENOISER_SVGF_VK_COMP;
        out_stats->width = w;
        out_stats->height = h;
        out_stats->temporal_accept_ratio = 1.0f;
        out_stats->input_variance = measure_spatial_variance(input->noisy_radiance_rgba, w, h);
        out_stats->output_variance = measure_spatial_variance(out_denoised_rgba, w, h);
        out_stats->gpu_bytes_used = bk->gpu_bytes;
        out_stats->denoise_time_ms = (double)(t1 - t0) / 1e6;
    }
    return SAGE_OK;
}

/* =========================================================================
 * RK3588 6 TOPS NPU Compact 8-Byte/Pixel INT8 Feature Tensor Pack / Unpack
 * =========================================================================*/
static int8_t quant_i8(float v) {
    float c = dn_clampf(v, -1.0f, 1.0f);
    int q = (int)lrintf(c * 127.0f);
    if (q < -127) q = -127;
    if (q > 127) q = 127;
    return (int8_t)q;
}

void sage_denoise_pack_npu_tensor_i8(const SageRtFrameBuffers* input, int8_t* out_tensor_8ch) {
    if (!input || !out_tensor_8ch) return;
    size_t n = (size_t)input->width * (size_t)input->height;
    for (size_t i = 0u; i < n; ++i) {
        const float* rgb = &input->noisy_radiance_rgba[i * 4u];
        const float* nr  = &input->gbuf_normal_rough[i * 4u];
        float depth      = input->gbuf_albedo_depth[i * 4u + 3u];
        const float* mv  = &input->motion_vectors_xy[i * 2u];
        /* Log-compressed HDR RGB into [0, 1] -> [0, 127] */
        out_tensor_8ch[i * 8u + 0u] = quant_i8(log2f(1.0f + fmaxf(0.0f, rgb[0])) * 0.25f);
        out_tensor_8ch[i * 8u + 1u] = quant_i8(log2f(1.0f + fmaxf(0.0f, rgb[1])) * 0.25f);
        out_tensor_8ch[i * 8u + 2u] = quant_i8(log2f(1.0f + fmaxf(0.0f, rgb[2])) * 0.25f);
        /* Octahedral normal xy */
        float l1 = fabsf(nr[0]) + fabsf(nr[1]) + fabsf(nr[2]) + 1e-6f;
        out_tensor_8ch[i * 8u + 3u] = quant_i8(nr[0] / l1);
        out_tensor_8ch[i * 8u + 4u] = quant_i8(nr[1] / l1);
        /* Log depth + 2D motion */
        out_tensor_8ch[i * 8u + 5u] = quant_i8(log2f(1.0f + fmaxf(0.0f, depth)) * 0.125f);
        out_tensor_8ch[i * 8u + 6u] = quant_i8(mv[0] * 4.0f);
        out_tensor_8ch[i * 8u + 7u] = quant_i8(mv[1] * 4.0f);
    }
}

void sage_denoise_unpack_npu_rgb_i8(const int8_t* npu_rgb_3ch,
                                    uint32_t width,
                                    uint32_t height,
                                    float* out_hdr_rgba) {
    if (!npu_rgb_3ch || !out_hdr_rgba) return;
    size_t n = (size_t)width * (size_t)height;
    for (size_t i = 0u; i < n; ++i) {
        for (int k = 0; k < 3; ++k) {
            float u = fmaxf(0.0f, (float)npu_rgb_3ch[i * 3u + (uint32_t)k] / 127.0f) * 4.0f;
            out_hdr_rgba[i * 4u + (uint32_t)k] = exp2f(u) - 1.0f;
        }
        out_hdr_rgba[i * 4u + 3u] = 1.0f;
    }
}

/* =========================================================================
 * Pluggable Backend Registry & SageDenoiser Lifecycle
 * =========================================================================*/
static const SageDenoiserOps kCpuSvgfOps = {
    SAGE_DENOISER_SVGF_CPU, "svgf_cpu",
    cpu_svgf_create, cpu_svgf_destroy, cpu_svgf_reset, cpu_svgf_denoise
};

static const SageDenoiserOps kVkSvgfOps = {
    SAGE_DENOISER_SVGF_VK_COMP, "svgf_vk_compute",
    vk_svgf_create, vk_svgf_destroy, vk_svgf_reset, vk_svgf_denoise
};

#define SAGE_DN_MAX_PLUGINS 8u
static SageDenoiserOps g_dn_plugins[SAGE_DN_MAX_PLUGINS];
static uint32_t g_dn_plugin_count = 0u;

SageResult sage_denoise_register_backend(const SageDenoiserOps* ops) {
    if (!ops || !ops->create || !ops->destroy || !ops->denoise ||
        ops->kind == SAGE_DENOISER_AUTO) {
        return SAGE_ERR_ARGUMENT;
    }
    for (uint32_t i = 0u; i < g_dn_plugin_count; ++i) {
        if (g_dn_plugins[i].kind == ops->kind) {
            g_dn_plugins[i] = *ops;
            return SAGE_OK;
        }
    }
    if (g_dn_plugin_count >= SAGE_DN_MAX_PLUGINS) return SAGE_ERR_LIMIT;
    g_dn_plugins[g_dn_plugin_count++] = *ops;
    return SAGE_OK;
}

static const SageDenoiserOps* find_dn_ops(SageDenoiserBackendKind kind) {
    for (uint32_t i = 0u; i < g_dn_plugin_count; ++i) {
        if (g_dn_plugins[i].kind == kind) return &g_dn_plugins[i];
    }
    if (kind == SAGE_DENOISER_SVGF_VK_COMP) return &kVkSvgfOps;
    if (kind == SAGE_DENOISER_SVGF_CPU) return &kCpuSvgfOps;
    return NULL;
}

struct SageDenoiser {
    SageAllocator allocator;
    const SageDenoiserOps* ops;
    void* impl;
    SageDenoiserStats last_stats;
};

SageDenoiserConfig sage_denoise_config_default(void) {
    SageDenoiserConfig c;
    memset(&c, 0, sizeof(c));
    c.preferred_backend = SAGE_DENOISER_AUTO;
    c.width = 240u;
    c.height = 135u;
    c.temporal_alpha = 0.14f;
    c.phi_normal = 32.0f;
    c.phi_depth = 1.5f;
    c.phi_luma = 2.5f;
    c.atrous_iterations = 3u;
    c.enable_separated_lobes = 1;
    return c;
}

SageDenoiser* sage_denoise_create(const SageDenoiserConfig* config, const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageDenoiserConfig cfg = config ? *config : sage_denoise_config_default();
    if (cfg.width == 0u || cfg.height == 0u) return NULL;

    SageDenoiserBackendKind order[4];
    uint32_t count = 0u;
    if (cfg.preferred_backend == SAGE_DENOISER_AUTO) {
        order[count++] = SAGE_DENOISER_NPU_RK3588;
        order[count++] = SAGE_DENOISER_SVGF_VK_COMP;
        order[count++] = SAGE_DENOISER_SVGF_CPU;
    } else {
        order[count++] = cfg.preferred_backend;
    }

    for (uint32_t i = 0u; i < count; ++i) {
        const SageDenoiserOps* ops = find_dn_ops(order[i]);
        if (!ops) continue;
        void* impl = ops->create(&cfg, &alloc);
        if (impl) {
            SageDenoiser* dn = (SageDenoiser*)sage_calloc(&alloc, 1u, sizeof(*dn));
            if (!dn) { ops->destroy(impl); return NULL; }
            dn->allocator = alloc;
            dn->ops = ops;
            dn->impl = impl;
            dn->last_stats.active_backend = ops->kind;
            dn->last_stats.width = cfg.width;
            dn->last_stats.height = cfg.height;
            return dn;
        }
    }
    return NULL;
}

void sage_denoise_destroy(SageDenoiser* dn) {
    if (!dn) return;
    if (dn->ops && dn->ops->destroy && dn->impl) dn->ops->destroy(dn->impl);
    SageAllocator alloc = dn->allocator;
    sage_free(&alloc, dn);
}

void sage_denoise_reset_history(SageDenoiser* dn) {
    if (dn && dn->ops && dn->ops->reset_history && dn->impl) dn->ops->reset_history(dn->impl);
}

SageResult sage_denoise_run(SageDenoiser* dn,
                            const SageRtFrameBuffers* input,
                            float* out_denoised_rgba) {
    if (!dn || !input || !out_denoised_rgba) return SAGE_ERR_ARGUMENT;
    return dn->ops->denoise(dn->impl, input, out_denoised_rgba, &dn->last_stats);
}

void sage_denoise_get_stats(const SageDenoiser* dn, SageDenoiserStats* out_stats) {
    if (!dn || !out_stats) return;
    *out_stats = dn->last_stats;
}
