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
#include "sage_denoise_internal.h"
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
    float* prev_moments;
    uint8_t* prev_lobes;
    int has_history; /* 1 combined, 2 separated; changing modes invalidates history */
    uint32_t accepted_count;
} CpuSvgfBackend;

static void* cpu_svgf_create(const SageDenoiserConfig* cfg, const SageAllocator* alloc) {
    CpuSvgfBackend* bk = (CpuSvgfBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
    if (!bk) return NULL;
    bk->allocator = *alloc;
    bk->cfg = *cfg;
    size_t n = (size_t)cfg->width * (size_t)cfg->height;
    bk->history_rgba      = (float*)sage_calloc(alloc, n * 12u, sizeof(float));
    bk->prev_normal_depth = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    bk->moments           = (float*)sage_calloc(alloc, n * 6u, sizeof(float));
    bk->ping_rgba         = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    bk->pong_rgba         = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    bk->prev_moments = (float*)sage_calloc(alloc, n * 2u, sizeof(float));
    bk->prev_lobes = (uint8_t*)sage_calloc(alloc, n, sizeof(uint8_t));
    bk->aux_accum_rgba    = (float*)sage_calloc(alloc, n * 4u, sizeof(float));
    if (!bk->history_rgba || !bk->prev_normal_depth || !bk->moments ||
        !bk->ping_rgba || !bk->pong_rgba || !bk->aux_accum_rgba || !bk->prev_moments || !bk->prev_lobes) {
        sage_free(alloc, bk->prev_moments);
        sage_free(alloc, bk->prev_lobes);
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
    sage_free(&alloc, bk->prev_moments);
    sage_free(&alloc, bk->prev_lobes);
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

    const float* guides[3] = { input->diffuse_radiance_rgba, input->specular_radiance_rgba, input->transmission_radiance_rgba };
    int use_sep = bk->cfg.enable_separated_lobes && dn_valid_separated_guides(input);
    int use_demod = bk->cfg.enable_albedo_demodulation != 0;
    int channels = use_sep ? 3 : 1;
    int history_ok = bk->has_history == (use_sep ? 2 : 1);
    uint32_t iters = bk->cfg.atrous_iterations ? bk->cfg.atrous_iterations : 3u;
    if (iters > 8u) iters = 8u;
    float* all_moments = bk->moments;
    memset(bk->aux_accum_rgba, 0, n * 4u * sizeof(float));
    for (int channel = 0; channel < channels; ++channel) {
        const float* current = use_sep ? guides[channel] : input->noisy_radiance_rgba;
        float* history = bk->history_rgba + (size_t)channel * n * 4u;
        bk->moments = all_moments + (size_t)channel * n * 2u;
        /* Reprojection reads an immutable snapshot, even when motion reverses pixel order. */
        memcpy(bk->prev_moments, bk->moments, n * 2u * sizeof(float));
        for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
            uint32_t idx = y*w+x, hidx = idx;
            const float* raw_cur = current + idx*4u;
            float df[3];
            dn_get_demod_factor(input, channel, use_sep, use_demod, 0.03f, idx, df);
            float cur[3] = { raw_cur[0] / df[0], raw_cur[1] / df[1], raw_cur[2] / df[2] };
            float depth = input->gbuf_albedo_depth[idx*4u+3u];
            const float* normal = input->gbuf_normal_rough + idx*4u;
            float lum = dn_luma(cur[0],cur[1],cur[2]);
            int ok = 0;
            if (history_ok && depth > 0) {
                float hx_f = (float)x + input->motion_vectors_xy[idx*2u] * (float)w + 0.5f;
                float hy_f = (float)y + input->motion_vectors_xy[idx*2u+1u] * (float)h + 0.5f;
                if (hx_f >= 0 && hx_f < w && hy_f >= 0 && hy_f < h) {
                    hidx = (uint32_t)hy_f*w + (uint32_t)hx_f;
                    const float* pn = bk->prev_normal_depth + hidx*4u;
                    float nd = normal[0]*pn[0]+normal[1]*pn[1]+normal[2]*pn[2];
                    ok = pn[3]>0 && fabsf(pn[3]-depth)<depth*.12f+.15f && nd>.85f;
                    if (input->lobe_id_mask && input->lobe_id_mask[idx] != bk->prev_lobes[hidx]) ok = 0;
                }
            }
            if (ok && channel == 0) ++accepted;
            for (int k = 0; k < 3; ++k) bk->ping_rgba[idx*4u+k] = ok ? history[hidx*4u+k]*(1-alpha_cfg)+cur[k]*alpha_cfg : cur[k];
            bk->ping_rgba[idx*4u+3u] = 1;
            bk->moments[idx*2u] = ok ? bk->prev_moments[hidx*2u]*(1-alpha_cfg)+lum*alpha_cfg : lum;
            bk->moments[idx*2u+1u] = ok ? bk->prev_moments[hidx*2u+1u]*(1-alpha_cfg)+lum*lum*alpha_cfg : lum*lum;
        }
        memcpy(history, bk->ping_rgba, n*4u*sizeof(float));
        float* src = bk->ping_rgba; float* dst = bk->pong_rgba;
        uint32_t passes = use_sep && channel == 2 ? 1u : (use_sep && channel == 1 && iters>2u ? 2u : iters);
        for (uint32_t it = 0; it < passes; ++it) {
            AtrousCtx ctx = {bk,input,src,dst,1 << it,channel};
            if (bk->cfg.job_pool) sage_jobs_parallel_for(bk->cfg.job_pool,h,4u,cpu_atrous_rows,&ctx);
            else cpu_atrous_rows(0,h,0,&ctx);
            float* tmp = src; src = dst; dst = tmp;
        }
        for (size_t i = 0; i < n; ++i) {
            float df[3];
            dn_get_demod_factor(input, channel, use_sep, use_demod, 0.03f, i, df);
            for (int k = 0; k < 3; ++k) bk->aux_accum_rgba[i*4u+k] += src[i*4u+k] * df[k];
        }
    }
    bk->moments = all_moments;
    for (size_t i = 0; i < n; ++i) {
        bk->aux_accum_rgba[i*4u+3u] = 1;
        memcpy(bk->prev_normal_depth+i*4u,input->gbuf_normal_rough+i*4u,3u*sizeof(float));
        bk->prev_normal_depth[i*4u+3u] = input->gbuf_albedo_depth[i*4u+3u];
        bk->prev_lobes[i] = input->lobe_id_mask ? input->lobe_id_mask[i] : 0;
    }
    bk->has_history = use_sep ? 2 : 1;
    memcpy(out_denoised_rgba,bk->aux_accum_rgba,n*4u*sizeof(float));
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
    float* history_lobes;
    float* previous_nd;
    float* temporal;
    float* accum;
    float* filtered;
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
    sage_free(&alloc, bk->history_lobes);
    sage_free(&alloc, bk->previous_nd);
    sage_free(&alloc, bk->temporal);
    sage_free(&alloc, bk->accum);
    sage_free(&alloc, bk->filtered);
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
    bk->history_lobes = (float*)sage_calloc(alloc, (size_t)npix * 12u, sizeof(float));
    bk->previous_nd = (float*)sage_calloc(alloc, (size_t)npix * 4u, sizeof(float));
    bk->temporal = (float*)sage_calloc(alloc, (size_t)npix * 4u, sizeof(float));
    bk->accum = (float*)sage_calloc(alloc, (size_t)npix * 4u, sizeof(float));
    bk->filtered = (float*)sage_calloc(alloc, (size_t)npix * 4u, sizeof(float));
    if (!bk->tmp_lobe_u32 || !bk->history_lobes || !bk->previous_nd || !bk->temporal || !bk->accum || !bk->filtered) {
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

    if (input->width != w || input->height != h) return SAGE_ERR_ARGUMENT;
    int separated = bk->cfg.enable_separated_lobes && dn_valid_separated_guides(input);
    int use_demod = bk->cfg.enable_albedo_demodulation != 0;
    int history_ok = bk->has_history == (separated ? 2 : 1);
    uint32_t accepted = 0;
    for (uint64_t i = 0; i < npix; ++i) {
        uint32_t current = input->lobe_id_mask ? input->lobe_id_mask[i] : 0u;
        bk->tmp_lobe_u32[i] = current | ((bk->tmp_lobe_u32[i] & 255u) << 8u);
    }
    if (sage_gpu_buffer_upload(bk->gpu,bk->buf_gbuf_nr,0,input->gbuf_normal_rough,v4) != SAGE_OK ||
        sage_gpu_buffer_upload(bk->gpu,bk->buf_gbuf_ad,0,input->gbuf_albedo_depth,v4) != SAGE_OK ||
        sage_gpu_buffer_upload(bk->gpu,bk->buf_motion,0,input->motion_vectors_xy,v2) != SAGE_OK ||
        sage_gpu_buffer_upload(bk->gpu,bk->buf_prev_nd,0,bk->previous_nd,v4) != SAGE_OK ||
        sage_gpu_buffer_upload(bk->gpu,bk->buf_lobe,0,bk->tmp_lobe_u32,npix*sizeof(uint32_t)) != SAGE_OK) return SAGE_ERR_RENDER;
    uint32_t iters = bk->cfg.atrous_iterations ? bk->cfg.atrous_iterations : 3;
    if (iters > 8) iters = 8;
    const float* guides[3] = {input->diffuse_radiance_rgba,input->specular_radiance_rgba,input->transmission_radiance_rgba};
    memset(bk->accum,0,(size_t)v4);
    for (int channel = 0; channel < (separated ? 3 : 1); ++channel) {
        const float* current = separated ? guides[channel] : input->noisy_radiance_rgba;
        float* history = bk->history_lobes + (size_t)channel*npix*4u;
        if (use_demod) {
            for (uint64_t i = 0; i < npix; ++i) {
                float df[3];
                dn_get_demod_factor(input, channel, separated, 1, 0.03f, (size_t)i, df);
                bk->filtered[4u * i + 0u] = current[4u * i + 0u] / df[0];
                bk->filtered[4u * i + 1u] = current[4u * i + 1u] / df[1];
                bk->filtered[4u * i + 2u] = current[4u * i + 2u] / df[2];
                bk->filtered[4u * i + 3u] = current[4u * i + 3u];
            }
            current = bk->filtered;
        }
        if (sage_gpu_buffer_upload(bk->gpu,bk->buf_src,0,current,v4) != SAGE_OK ||
            sage_gpu_buffer_upload(bk->gpu,bk->buf_hist,0,history,v4) != SAGE_OK) return SAGE_ERR_RENDER;
        VkSvgfParams pc = {{w,h,1u,history_ok ? 0u : 2u}, {bk->cfg.temporal_alpha,bk->cfg.phi_normal,bk->cfg.phi_depth,bk->cfg.phi_luma}};
        if (sage_gpu_frame_begin(bk->gpu) != SAGE_OK) return SAGE_ERR_RENDER;
        sage_gpu_cmd_bind_pipeline(bk->gpu,bk->pipeline);
        SageGpuBuffer bindings[8] = {bk->buf_src,bk->buf_dst,bk->buf_hist,bk->buf_gbuf_nr,bk->buf_gbuf_ad,bk->buf_prev_nd,bk->buf_motion,bk->buf_lobe};
        for (uint32_t i=0;i<8;++i) sage_gpu_cmd_bind_storage_buffer(bk->gpu,i,bindings[i]);
        sage_gpu_cmd_push_constants(bk->gpu,&pc,sizeof(pc));
        sage_gpu_cmd_dispatch(bk->gpu,(w+7)/8,(h+7)/8,1);
        if (sage_gpu_frame_end(bk->gpu) != SAGE_OK || sage_gpu_buffer_readback(bk->gpu,bk->buf_dst,0,bk->temporal,v4) != SAGE_OK) return SAGE_ERR_RENDER;
        /* Immutable history/normal snapshots prevent cross-invocation races.
         * This host-visible backend already reads back frames; retain temporal
         * history before spatial filtering and before submitting the next lobe. */
        memcpy(history,bk->temporal,(size_t)v4);
        if (channel==0) for (uint64_t i=0;i<npix;++i) if(bk->temporal[4*i+3]>1.5f) ++accepted;
        if (sage_gpu_frame_begin(bk->gpu) != SAGE_OK) return SAGE_ERR_RENDER;
        sage_gpu_cmd_bind_pipeline(bk->gpu,bk->pipeline);
        for (uint32_t i=0;i<8;++i) sage_gpu_cmd_bind_storage_buffer(bk->gpu,i,bindings[i]);
        SageGpuBuffer src=bk->buf_dst,dst=bk->buf_src;
        uint32_t passes = separated && channel==2 ? 1u : (separated && channel==1 && iters>2 ? 2u : iters);
        for (uint32_t it=0;it<passes;++it) {
            pc.dims[2]=1u<<it; pc.dims[3]=1u | ((uint32_t)channel<<8u);
            sage_gpu_cmd_bind_storage_buffer(bk->gpu,0,src);sage_gpu_cmd_bind_storage_buffer(bk->gpu,1,dst);
            sage_gpu_cmd_push_constants(bk->gpu,&pc,sizeof(pc));
            sage_gpu_cmd_dispatch(bk->gpu,(w+7)/8,(h+7)/8,1);sage_gpu_cmd_memory_barrier(bk->gpu);
            SageGpuBuffer tmp=src;src=dst;dst=tmp;
        }
        if (sage_gpu_frame_end(bk->gpu) != SAGE_OK || sage_gpu_buffer_readback(bk->gpu,src,0,bk->filtered,v4) != SAGE_OK) return SAGE_ERR_RENDER;
        for (uint64_t i=0;i<npix;++i) {
            float df[3];
            dn_get_demod_factor(input, channel, separated, use_demod, 0.03f, (size_t)i, df);
            for(int k=0;k<3;++k) bk->accum[4*i+k]+=bk->filtered[4*i+k]*df[k];
        }
    }
    for (uint64_t i=0;i<npix;++i) {
        bk->accum[4*i+3]=1;
        memcpy(bk->previous_nd+4*i,input->gbuf_normal_rough+4*i,3*sizeof(float));
        bk->previous_nd[4*i+3]=input->gbuf_albedo_depth[4*i+3];
    }
    bk->has_history = separated ? 2 : 1;
    memcpy(out_denoised_rgba,bk->accum,(size_t)v4);

    uint64_t t1 = dn_now_ns();
    if (out_stats) {
        out_stats->active_backend = SAGE_DENOISER_SVGF_VK_COMP;
        out_stats->width = w;
        out_stats->height = h;
        out_stats->temporal_accept_ratio = npix ? (float)accepted/(float)npix : 0.0f;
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
    c.enable_albedo_demodulation = 1;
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
