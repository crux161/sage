/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M27 Vulkan pressure backend (VK_PCG_MG), included by sage_pressure.c so
 * it can reuse the CPU topology, island gauges and Galerkin hierarchy.
 *
 * GPU side (shaders/sage_pressure_mg.comp, fp32): multigrid-preconditioned CG
 * for L' e = r with CG scalars kept on the device, so a submission records
 * several iterations with no host round trip. Host side (double): iterative
 * refinement, x += |r| e, with the residual formed and projected exactly as
 * the CPU backends do, so reported residuals are comparable.
 *
 * Synchronization: every sage_gpu_cmd_dispatch ends in a compute->compute
 * memory barrier, so each red-black color is one dispatch followed by one
 * barrier, and restriction / prolongation / reductions are ordered the same
 * way. One pipeline and one descriptor set per submission.
 */
#include "generated/sage_pressure_mg_spv.h"

#define PSVK_MAXG 1024u
#define PSVK_SC (2u * PSVK_MAXG)
#define PSVK_RED_FLOATS (PSVK_SC + 16u)
#define PSVK_INNER_FLOOR 1e-4 /* fp32 relative accuracy asked of one correction */

enum {
    PSVK_ZERO = 0, PSVK_SMOOTH = 1, PSVK_RESIDUAL = 2, PSVK_RESTRICT = 3, PSVK_PROLONG = 4,
    PSVK_APPLY = 5, PSVK_DOT = 6, PSVK_FINAL = 7, PSVK_INIT = 8, PSVK_ALPHA = 9,
    PSVK_UPDATE_XR = 10, PSVK_BETA = 11, PSVK_UPDATE_P = 12, PSVK_COPY = 13
};
enum { PSVK_S_RHO = 0, PSVK_S_ALPHA = 1, PSVK_S_BETA = 2, PSVK_S_DONE = 3, PSVK_S_ITERS = 4,
       PSVK_S_RR = 5, PSVK_S_T0 = 6, PSVK_S_T1 = 7, PSVK_S_RR0 = 8 };

typedef struct PsVkPush {
    uint32_t mode, color, cells, per;
    uint32_t n[4];
    uint32_t nc[4];
    uint32_t o[4];
    uint32_t aux[4];
    float f[4];
} PsVkPush;
typedef char PsVkPushMustBe96Bytes[(sizeof(PsVkPush) == 96u) ? 1 : -1];

static void ps_vk_release_buffers(SagePressureSolver *s) {
    int i;
    for (i = 0; i < 3; ++i) {
        if (s->vk_buf[i]) sage_gpu_buffer_destroy(s->vk_dev, s->vk_buf[i]);
        s->vk_buf[i] = 0;
    }
    PS_FREE(s, s->vk_host);
    s->vk_valid = 0;
    s->vk_bytes = 0u;
}

static void ps_vk_release_all(SagePressureSolver *s) {
    ps_vk_release_buffers(s);
    if (s->vk_pipe) sage_gpu_pipeline_destroy(s->vk_dev, s->vk_pipe);
    if (s->vk_shader) sage_gpu_shader_destroy(s->vk_dev, s->vk_shader);
    s->vk_pipe = 0;
    s->vk_shader = 0;
    s->vk_dev = NULL;
}

static int32_t ps_vk_device_ok(SageGpuDevice *dev) {
    SageGpuInfo info;
    if (!dev) return 0;
    memset(&info, 0, sizeof(info));
    sage_gpu_device_info(dev, &info);
    return info.backend == SAGE_GPU_BACKEND_VULKAN && info.has_compute;
}

static SageResult ps_vk_build(SagePressureSolver *s) {
    SageGpuDevice *dev = s->cfg.gpu;
    SageGpuInfo before, after;
    uint64_t coef_cells = 0u, vec_floats = 0u, sizes[3];
    float *packed;
    uint32_t l, i;
    SageResult rc;

    if (s->vk_dev && s->vk_dev != dev) ps_vk_release_all(s);
    s->vk_dev = dev;
    if (!s->vk_pipe) {
        SageGpuShaderDesc sh;
        SageGpuComputePipelineDesc pd;
        memset(&sh, 0, sizeof(sh));
        sh.stage = SAGE_GPU_STAGE_COMPUTE;
        sh.spirv_words = sage_pressure_mg_spv;
        sh.spirv_word_count = sizeof(sage_pressure_mg_spv) / 4u;
        rc = sage_gpu_shader_create(dev, &sh, &s->vk_shader);
        if (rc != SAGE_OK) return rc;
        memset(&pd, 0, sizeof(pd));
        pd.compute_shader = s->vk_shader;
        pd.push_constant_size = (uint32_t)sizeof(PsVkPush);
        pd.storage_buffer_count = 3u;
        rc = sage_gpu_compute_pipeline_create(dev, &pd, &s->vk_pipe);
        if (rc != SAGE_OK) return rc;
    }
    if (s->vk_valid) return SAGE_OK;

    /* Layout: coef per level; vectors x r z p q mgr on level 0, u f res per coarse level. */
    for (l = 0u; l < s->mg_levels; ++l) {
        s->vk_coef[l] = (uint32_t)coef_cells;
        coef_cells += s->lv[l].cells;
    }
    s->vk_x = 0u;
    s->vk_r = (uint32_t)s->lv[0].cells;
    s->vk_z = 2u * (uint32_t)s->lv[0].cells;
    s->vk_p = 3u * (uint32_t)s->lv[0].cells;
    s->vk_q = 4u * (uint32_t)s->lv[0].cells;
    s->vk_lres[0] = 5u * (uint32_t)s->lv[0].cells;
    vec_floats = 6u * (uint64_t)s->lv[0].cells;
    for (l = 1u; l < s->mg_levels; ++l) {
        s->vk_lu[l] = (uint32_t)vec_floats;
        s->vk_lf[l] = (uint32_t)(vec_floats + s->lv[l].cells);
        s->vk_lres[l] = (uint32_t)(vec_floats + 2u * s->lv[l].cells);
        vec_floats += 3u * (uint64_t)s->lv[l].cells;
    }
    sizes[0] = coef_cells * 16u;
    sizes[1] = vec_floats * 4u;
    sizes[2] = (uint64_t)PSVK_RED_FLOATS * 4u;

    memset(&before, 0, sizeof(before));
    sage_gpu_device_info(dev, &before);
    for (i = 0u; i < 3u; ++i) {
        SageGpuBufferDesc d;
        memset(&d, 0, sizeof(d));
        d.size_bytes = sizes[i];
        d.usage = SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_TRANSFER_SRC | SAGE_GPU_BUFFER_TRANSFER_DST;
        d.memory = SAGE_GPU_MEMORY_DEVICE_LOCAL;
        rc = sage_gpu_buffer_create(dev, &d, &s->vk_buf[i]);
        if (rc != SAGE_OK) {
            ps_vk_release_buffers(s);
            return rc;
        }
    }
    memset(&after, 0, sizeof(after));
    sage_gpu_device_info(dev, &after);
    s->vk_bytes = after.memory_used_bytes > before.memory_used_bytes
                      ? after.memory_used_bytes - before.memory_used_bytes
                      : sizes[0] + sizes[1] + sizes[2];

    /* Upload the hierarchy's coefficients (diag, +x, +y, +z); non-unknowns get diag 0. */
    packed = (float *)ps_alloc(s, (size_t)s->lv[0].cells * 16u);
    if (!packed) {
        ps_vk_release_buffers(s);
        return SAGE_ERR_NOMEM;
    }
    for (l = 0u; l < s->mg_levels; ++l) {
        const PLevel *L = &s->lv[l];
        size_t c;
        for (c = 0; c < L->cells; ++c) {
            packed[4u * c + 0u] = L->unk[c] ? L->diag[c] : 0.0f;
            packed[4u * c + 1u] = L->cp[0][c];
            packed[4u * c + 2u] = L->cp[1][c];
            packed[4u * c + 3u] = L->cp[2][c];
        }
        rc = sage_gpu_buffer_upload(dev, s->vk_buf[0], (uint64_t)s->vk_coef[l] * 16u, packed,
                                    (uint64_t)L->cells * 16u);
        if (rc != SAGE_OK) {
            ps_free(s, packed);
            ps_vk_release_buffers(s);
            return rc;
        }
    }
    ps_free(s, packed);
    s->vk_host = (float *)ps_alloc(s, (size_t)s->lv[0].cells * sizeof(float));
    if (!s->vk_host) {
        ps_vk_release_buffers(s);
        return SAGE_ERR_NOMEM;
    }
    s->vk_valid = 1;
    return SAGE_OK;
}

static void ps_vk_level(const SagePressureSolver *s, uint32_t l, PsVkPush *p) {
    const PLevel *L = &s->lv[l];
    memset(p, 0, sizeof(*p));
    p->cells = (uint32_t)L->cells;
    p->per = (L->per[0] ? 1u : 0u) | (L->per[1] ? 2u : 0u) | (L->per[2] ? 4u : 0u);
    p->n[0] = L->n[0];
    p->n[1] = L->n[1];
    p->n[2] = L->n[2];
    p->n[3] = s->vk_coef[l];
}

/* Element kernels linearize a 2D group grid, so dispatches stay within the
 * 65535-groups-per-axis minimum Vulkan guarantees (256^3 needs 65536). */
#define PSVK_MAX_GROUPS_X 32768u

static SageResult ps_vk_go(SagePressureSolver *s, PsVkPush *p, uint32_t mode, uint32_t items) {
    SageResult rc;
    uint32_t groups = (items + 255u) / 256u, gx = groups, gy = 1u;
    p->mode = mode;
    rc = sage_gpu_cmd_push_constants(s->vk_dev, p, (uint32_t)sizeof(*p));
    if (rc != SAGE_OK) return rc;
    if (groups > PSVK_MAX_GROUPS_X) {
        gx = PSVK_MAX_GROUPS_X;
        gy = (groups + gx - 1u) / gx;
    }
    return sage_gpu_cmd_dispatch(s->vk_dev, gx, gy, 1u);
}

#define PSVK_TRY(expr)                    \
    do {                                  \
        SageResult rc_ = (expr);          \
        if (rc_ != SAGE_OK) return rc_;   \
    } while (0)

static SageResult ps_vk_smooth(SagePressureSolver *s, uint32_t l, uint32_t u, uint32_t f,
                               uint32_t color) {
    PsVkPush p;
    ps_vk_level(s, l, &p);
    p.color = color;
    p.o[0] = u;
    p.o[1] = f;
    return ps_vk_go(s, &p, PSVK_SMOOTH, p.cells);
}

/* Same V-cycle as ps_mg_vcycle: forward (red, black) pre-smoothing, reverse
 * (black, red) post-smoothing, fixed coarse sweeps; symmetric, so PCG holds. */
static SageResult ps_vk_vcycle(SagePressureSolver *s, uint32_t l, uint32_t u, uint32_t f) {
    uint32_t it, nu = s->cfg.mg_smooth_sweeps;
    PsVkPush p;
    if (l + 1u >= s->mg_levels) {
        for (it = 0; it < s->cfg.mg_coarse_sweeps; ++it) {
            PSVK_TRY(ps_vk_smooth(s, l, u, f, 0u));
            PSVK_TRY(ps_vk_smooth(s, l, u, f, 1u));
        }
        for (it = 0; it < s->cfg.mg_coarse_sweeps; ++it) {
            PSVK_TRY(ps_vk_smooth(s, l, u, f, 1u));
            PSVK_TRY(ps_vk_smooth(s, l, u, f, 0u));
        }
        return SAGE_OK;
    }
    for (it = 0; it < nu; ++it) {
        PSVK_TRY(ps_vk_smooth(s, l, u, f, 0u));
        PSVK_TRY(ps_vk_smooth(s, l, u, f, 1u));
    }
    ps_vk_level(s, l, &p);
    p.o[0] = u;
    p.o[1] = f;
    p.o[2] = s->vk_lres[l];
    PSVK_TRY(ps_vk_go(s, &p, PSVK_RESIDUAL, p.cells));
    {
        const PLevel *C = &s->lv[l + 1u];
        ps_vk_level(s, l, &p);
        p.nc[0] = C->n[0];
        p.nc[1] = C->n[1];
        p.nc[2] = C->n[2];
        p.nc[3] = (uint32_t)C->cells;
        p.o[0] = s->vk_lres[l];
        p.o[1] = s->vk_lf[l + 1u];
        p.o[2] = s->vk_lu[l + 1u];
        PSVK_TRY(ps_vk_go(s, &p, PSVK_RESTRICT, (uint32_t)C->cells));
        PSVK_TRY(ps_vk_vcycle(s, l + 1u, s->vk_lu[l + 1u], s->vk_lf[l + 1u]));
        ps_vk_level(s, l, &p);
        p.nc[0] = C->n[0];
        p.nc[1] = C->n[1];
        p.nc[2] = C->n[2];
        p.nc[3] = (uint32_t)C->cells;
        p.o[0] = u;
        p.o[1] = s->vk_lu[l + 1u];
        PSVK_TRY(ps_vk_go(s, &p, PSVK_PROLONG, p.cells));
    }
    for (it = 0; it < nu; ++it) {
        PSVK_TRY(ps_vk_smooth(s, l, u, f, 1u));
        PSVK_TRY(ps_vk_smooth(s, l, u, f, 0u));
    }
    return SAGE_OK;
}

static uint32_t ps_vk_groups(const SagePressureSolver *s) {
    uint32_t g = (uint32_t)((s->lv[0].cells + 255u) / 256u);
    return g < PSVK_MAXG ? g : PSVK_MAXG;
}

/* a.b -> T0 and, when c/d are given, c.d -> T1 */
static SageResult ps_vk_dot(SagePressureSolver *s, uint32_t a, uint32_t b, int32_t two, uint32_t c,
                            uint32_t d) {
    PsVkPush p;
    uint32_t g = ps_vk_groups(s);
    ps_vk_level(s, 0u, &p);
    p.o[0] = a;
    p.o[1] = b;
    p.o[2] = c;
    p.o[3] = d;
    p.aux[0] = g;
    p.aux[3] = two ? 1u : 0u;
    PSVK_TRY(ps_vk_go(s, &p, PSVK_DOT, g * 256u));
    p.aux[1] = PSVK_S_T0;
    p.aux[2] = PSVK_S_T1;
    p.aux[3] = 0u;
    return ps_vk_go(s, &p, PSVK_FINAL, 256u);
}

static SageResult ps_vk_scalar(SagePressureSolver *s, uint32_t mode, float thresh) {
    PsVkPush p;
    ps_vk_level(s, 0u, &p);
    p.f[0] = thresh;
    return ps_vk_go(s, &p, mode, 1u);
}

static SageResult ps_vk_vec(SagePressureSolver *s, uint32_t mode, uint32_t a, uint32_t b,
                            uint32_t c, uint32_t d) {
    PsVkPush p;
    ps_vk_level(s, 0u, &p);
    p.o[0] = a;
    p.o[1] = b;
    p.o[2] = c;
    p.o[3] = d;
    return ps_vk_go(s, &p, mode, p.cells);
}

static SageResult ps_vk_record_init(SagePressureSolver *s, float thresh) {
    PSVK_TRY(ps_vk_vec(s, PSVK_ZERO, s->vk_x, 0u, 0u, 0u));
    PSVK_TRY(ps_vk_vec(s, PSVK_ZERO, s->vk_z, 0u, 0u, 0u));
    PSVK_TRY(ps_vk_vcycle(s, 0u, s->vk_z, s->vk_r));
    PSVK_TRY(ps_vk_vec(s, PSVK_COPY, s->vk_z, s->vk_p, 0u, 0u));
    PSVK_TRY(ps_vk_dot(s, s->vk_r, s->vk_z, 1, s->vk_r, s->vk_r));
    return ps_vk_scalar(s, PSVK_INIT, thresh);
}

static SageResult ps_vk_record_iteration(SagePressureSolver *s, float thresh) {
    PsVkPush p;
    ps_vk_level(s, 0u, &p);
    p.o[0] = s->vk_p;
    p.o[1] = s->vk_q;
    PSVK_TRY(ps_vk_go(s, &p, PSVK_APPLY, p.cells));
    PSVK_TRY(ps_vk_dot(s, s->vk_p, s->vk_q, 0, 0u, 0u));
    PSVK_TRY(ps_vk_scalar(s, PSVK_ALPHA, thresh));
    PSVK_TRY(ps_vk_vec(s, PSVK_UPDATE_XR, s->vk_x, s->vk_p, s->vk_r, s->vk_q));
    PSVK_TRY(ps_vk_vec(s, PSVK_ZERO, s->vk_z, 0u, 0u, 0u));
    PSVK_TRY(ps_vk_vcycle(s, 0u, s->vk_z, s->vk_r));
    PSVK_TRY(ps_vk_dot(s, s->vk_r, s->vk_r, 1, s->vk_r, s->vk_z));
    PSVK_TRY(ps_vk_scalar(s, PSVK_BETA, thresh));
    return ps_vk_vec(s, PSVK_UPDATE_P, s->vk_z, s->vk_p, 0u, 0u);
}

static SageResult ps_vk_submit(SagePressureSolver *s, int32_t init, uint32_t iterations,
                               float thresh, float *scalars) {
    SageResult rc = sage_gpu_frame_begin(s->vk_dev), end;
    uint32_t i;
    if (rc != SAGE_OK) return rc;
    rc = sage_gpu_cmd_bind_pipeline(s->vk_dev, s->vk_pipe);
    for (i = 0u; rc == SAGE_OK && i < 3u; ++i) rc = sage_gpu_cmd_bind_storage_buffer(s->vk_dev, i, s->vk_buf[i]);
    if (rc == SAGE_OK && init) rc = ps_vk_record_init(s, thresh);
    for (i = 0u; rc == SAGE_OK && i < iterations; ++i) rc = ps_vk_record_iteration(s, thresh);
    end = sage_gpu_frame_end(s->vk_dev);
    if (rc != SAGE_OK) return rc;
    if (end != SAGE_OK) return end;
    return sage_gpu_buffer_readback(s->vk_dev, s->vk_buf[2], (uint64_t)PSVK_SC * 4u, scalars, 16u * 4u);
}

/* One fp32 correction: L' e = r / |r| to relative `tol_in`; e lands in s->vk_host.
 * *out_state: 1 converged, 2 hit the cap, 3 breakdown, 4 non-finite. */
static SageResult ps_vk_correction(SagePressureSolver *s, const double *r, double rnorm, uint32_t cap,
                                   double tol_in, uint32_t *out_iters, int32_t *out_state) {
    const size_t cells = s->lv[0].cells;
    double rr0 = 0.0;
    float scal[16], thresh;
    uint32_t done_iters = 0u, batch = 6u;
    size_t c;
    int32_t first = 1;
    for (c = 0; c < cells; ++c) {
        float v = (float)(r[c] / rnorm);
        s->vk_host[c] = v;
        rr0 += (double)v * (double)v;
    }
    PSVK_TRY(sage_gpu_buffer_upload(s->vk_dev, s->vk_buf[1], (uint64_t)s->vk_r * 4u, s->vk_host,
                                    (uint64_t)cells * 4u));
    thresh = (float)(tol_in * tol_in * rr0);
    *out_state = 2;
    for (;;) {
        uint32_t k = batch;
        float done;
        if (k > cap - done_iters) k = cap - done_iters;
        PSVK_TRY(ps_vk_submit(s, first, k, thresh, scal));
        first = 0;
        done = scal[PSVK_S_DONE];
        done_iters = (uint32_t)scal[PSVK_S_ITERS];
        if (done != 0.0f) {
            *out_state = done == 1.0f ? 1 : (done == 3.0f ? 3 : 4);
            break;
        }
        if (done_iters >= cap) break;
        /* Size the next batch from the observed convergence rate. */
        {
            double rr = (double)scal[PSVK_S_RR], r0 = (double)scal[PSVK_S_RR0];
            double rate = (done_iters > 0u && rr > 0.0 && r0 > 0.0 && rr < r0)
                              ? pow(rr / r0, 1.0 / (double)done_iters) : 0.0;
            double need = (rate > 0.0 && rate < 1.0) ? log((double)thresh / rr) / log(rate) : 8.0;
            batch = need < 1.0 ? 1u : (need > 16.0 ? 16u : (uint32_t)ceil(need));
        }
    }
    *out_iters = done_iters;
    return sage_gpu_buffer_readback(s->vk_dev, s->vk_buf[1], (uint64_t)s->vk_x * 4u, s->vk_host,
                                    (uint64_t)cells * 4u);
}

static SageResult ps_run_vk(SagePressureSolver *s, uint32_t cap, PsMon *mon, uint32_t *out_it,
                            uint32_t *out_ref, SagePressureStatus *out_status) {
    const size_t cells = s->lv[0].cells;
    uint32_t total = 0u, refinements = 0u;
    double res = ps_residual(s, s->x, s->r);
    *out_status = SAGE_PRESSURE_MAX_ITERATIONS;
    while (total < cap) {
        double rnorm = sqrt(ps_dot(s->r, s->r, cells)), need, tol_in;
        uint32_t inner = 0u;
        int32_t state = 0, st;
        size_t c;
        if (!(rnorm > 0.0)) {
            *out_status = SAGE_PRESSURE_CONVERGED;
            break;
        }
        need = mon->tol > 0.0 ? 0.5 * mon->tol * s->bnorm / rnorm : 0.0;
        tol_in = need > PSVK_INNER_FLOOR ? need : PSVK_INNER_FLOOR;
        if (tol_in > 0.5) tol_in = 0.5;
        PSVK_TRY(ps_vk_correction(s, s->r, rnorm, cap - total, tol_in, &inner, &state));
        total += inner;
        ++refinements;
        if (inner == 0u) {
            /* The correction made no progress (already at fp32 accuracy, or broke down). */
            *out_status = state == 3 ? SAGE_PRESSURE_BREAKDOWN : SAGE_PRESSURE_STAGNATED;
            break;
        }
        if (state == 4) {
            *out_status = SAGE_PRESSURE_DIVERGED;
            break;
        }
        for (c = 0; c < cells; ++c)
            if (s->lv[0].unk[c]) s->x[c] += rnorm * (double)s->vk_host[c];
        ps_project(s, s->x);
        res = ps_residual(s, s->x, s->r);
        st = ps_monitor(mon, total, res, s->x);
        if (st >= 0) {
            *out_status = (SagePressureStatus)st;
            break;
        }
    }
    *out_it = total;
    *out_ref = refinements;
    return SAGE_OK;
}
