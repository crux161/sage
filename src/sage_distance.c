/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_distance.h"
#include "generated/sage_distance_jfa_spv.h"
#include <float.h>
#include <math.h>
#include <string.h>
#define DIST_NONE UINT32_MAX
#define DIST_INTERP_BOUND 0.8660254037844386f

typedef struct DistSlot {
    uint64_t version, geometry_version;
    uint32_t refs;
    float *distance, *reference_grid, max_error, bound;
    int fallback, thin, sign_mismatches;
    SageDistanceReferenceFn reference;
    void *context;
} DistSlot;
struct SageDistanceBuilder {
    SageAllocator alloc;
    SageDistanceConfig cfg;
    size_t cells, bytes;
    uint32_t *labels[2], source, steps[18], passes, total;
    uint8_t *inside;
    float *reference, *distances;
    DistSlot slots[3];
    int published, pending;
    size_t checked;
    uint64_t request, next_version, last_geometry, gpu_bytes;
    int ready, uploaded, no_seeds;
    SageGpuBuffer buffers[2];
    SageGpuShader shader;
    SageGpuPipeline pipeline;
};
SageDistanceConfig sage_distance_config_default(void) {
    SageDistanceConfig c;
    memset(&c, 0, sizeof(c));
    c.abi_version = SAGE_DISTANCE_ABI_VERSION;
    c.dims[0] = c.dims[1] = c.dims[2] = 32;
    c.voxel_size_m = .1f;
    c.refinement_passes = 2;
    c.collision_error_voxels = 1;
    c.memory_budget_bytes = 128u * 1024u * 1024u;
    return c;
}
SageDistanceBuilder *sage_distance_create(const SageDistanceConfig *input, const SageAllocator *a) {
    SageDistanceConfig c = input ? *input : sage_distance_config_default();
    SageDistanceBuilder *b;
    int k;
    size_t n = 1, bytes;
    SageGpuInfo info;
    if (c.abi_version != 1 || c.refinement_passes > 8 || (uint32_t)c.backend > 1 ||
        !isfinite(c.voxel_size_m) || c.voxel_size_m < 1e-6f ||
        !isfinite(c.collision_error_voxels) || c.collision_error_voxels < 0)
        return NULL;
    for (k = 0; k < 3; ++k) {
        if (!c.dims[k] || c.dims[k] > 256 || !isfinite(c.origin[k]))
            return NULL;
        n *= c.dims[k];
    }
    bytes = sizeof(SageDistanceBuilder) +
            n * (2 * sizeof(uint32_t) + sizeof(uint8_t) + 6 * sizeof(float));
    if (bytes + (c.backend == SAGE_DISTANCE_VULKAN ? n * 8 : 0) > c.memory_budget_bytes)
        return NULL;
    if (c.backend == SAGE_DISTANCE_VULKAN) {
        if (!c.gpu)
            return NULL;
        sage_gpu_device_info(c.gpu, &info);
        if (info.backend != SAGE_GPU_BACKEND_VULKAN || !info.has_compute ||
            info.present_mode != SAGE_GPU_PRESENT_OFFSCREEN)
            return NULL;
    }
    b = (SageDistanceBuilder *)sage_calloc(a, 1, sizeof(*b));
    if (!b)
        return NULL;
    b->alloc = a ? *a : sage_allocator_default();
    b->cfg = c;
    b->cells = n;
    b->bytes = bytes;
    b->published = b->pending = -1;
    b->labels[0] = (uint32_t *)sage_calloc(&b->alloc, n * 2, sizeof(uint32_t));
    b->labels[1] = b->labels[0] ? b->labels[0] + n : NULL;
    b->inside = (uint8_t *)sage_calloc(&b->alloc, n, 1);
    b->distances = (float *)sage_calloc(&b->alloc, n * 6, sizeof(float));
    if (!b->labels[0] || !b->inside || !b->distances) {
        sage_distance_destroy(b);
        return NULL;
    }
    for (k = 0; k < 3; ++k) {
        b->slots[k].distance = b->distances + 2 * n * k;
        b->slots[k].reference_grid = b->slots[k].distance + n;
    }
    if (c.backend == SAGE_DISTANCE_VULKAN) {
        SageGpuShaderDesc s;
        SageGpuComputePipelineDesc p;
        SageGpuBufferDesc d;
        memset(&s, 0, sizeof(s));
        s.stage = SAGE_GPU_STAGE_COMPUTE;
        s.spirv_words = sage_distance_jfa_spv;
        s.spirv_word_count = sizeof(sage_distance_jfa_spv) / 4;
        if (sage_gpu_shader_create(c.gpu, &s, &b->shader) != SAGE_OK)
            goto fail;
        memset(&p, 0, sizeof(p));
        p.compute_shader = b->shader;
        p.storage_buffer_count = 2;
        p.push_constant_size = 24;
        if (sage_gpu_compute_pipeline_create(c.gpu, &p, &b->pipeline) != SAGE_OK)
            goto fail;
        memset(&d, 0, sizeof(d));
        d.size_bytes = n * 4;
        d.usage =
            SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_TRANSFER_SRC | SAGE_GPU_BUFFER_TRANSFER_DST;
        d.memory = SAGE_GPU_MEMORY_DEVICE_LOCAL;
        for (k = 0; k < 2; ++k)
            if (sage_gpu_buffer_create(c.gpu, &d, &b->buffers[k]) != SAGE_OK)
                goto fail;
        b->gpu_bytes = n * 8;
    }
    return b;
fail:
    sage_distance_destroy(b);
    return NULL;
}
SageResult sage_distance_destroy(SageDistanceBuilder *b) {
    int i;
    if (!b)
        return SAGE_OK;
    for (i = 0; i < 3; ++i)
        if (b->slots[i].refs)
            return SAGE_ERR_BUSY;
    if (b->cfg.gpu) {
        for (i = 0; i < 2; ++i)
            if (b->buffers[i])
                sage_gpu_buffer_destroy(b->cfg.gpu, b->buffers[i]);
        if (b->pipeline)
            sage_gpu_pipeline_destroy(b->cfg.gpu, b->pipeline);
        if (b->shader)
            sage_gpu_shader_destroy(b->cfg.gpu, b->shader);
    }
    sage_free(&b->alloc, b->labels[0]);
    sage_free(&b->alloc, b->inside);
    sage_free(&b->alloc, b->distances);
    sage_free(&b->alloc, b);
    return SAGE_OK;
}
static void dist_fence(const SageDistanceBuilder *b, SageDistanceFence *f) {
    if (!f)
        return;
    memset(f, 0, sizeof(*f));
    f->request = b->request;
    f->passes_completed = b->passes;
    f->passes_total = b->total;
    f->voxels_validated = b->checked;
    f->complete = b->ready;
}
SageResult sage_distance_begin(SageDistanceBuilder *b, const SageDistanceInput *in,
                               SageDistanceFence *f) {
    int slot, k, thin;
    size_t i;
    uint32_t largest = 0, jump, seeds = 0;
    DistSlot *s;
    if (!b || !in || !in->surface_seeds || !in->inside || !in->reference_distance ||
        !in->geometry_version || in->geometry_version <= b->last_geometry ||
        !isfinite(in->minimum_feature_m) || in->minimum_feature_m < 0)
        return SAGE_ERR_ARGUMENT;
    if (b->pending >= 0)
        return SAGE_ERR_BUSY;
    thin = in->minimum_feature_m < 2 * b->cfg.voxel_size_m;
    if ((thin || b->cfg.collision_error_voxels < DIST_INTERP_BOUND) && !in->reference)
        return SAGE_ERR_UNSUPPORTED;
    for (slot = 0; slot < 3; ++slot)
        if (slot != b->published && !b->slots[slot].refs)
            break;
    if (slot == 3)
        return SAGE_ERR_BUSY;
    for (i = 0; i < b->cells; ++i)
        if (in->inside[i] > 1 || !isfinite(in->reference_distance[i]))
            return SAGE_ERR_ARGUMENT;
    for (i = 0; i < b->cells; ++i) {
        b->labels[0][i] = in->surface_seeds[i] ? (uint32_t)i : DIST_NONE;
        seeds += in->surface_seeds[i] != 0;
    }
    b->reference = b->slots[slot].reference_grid;
    memcpy(b->inside, in->inside, b->cells);
    memcpy(b->reference, in->reference_distance, b->cells * sizeof(float));
    s = &b->slots[slot];
    s->version = 0;
    s->geometry_version = in->geometry_version;
    s->max_error = 0;
    s->bound = 0;
    s->fallback = 0;
    s->thin = thin;
    s->sign_mismatches = 0;
    s->reference = in->reference;
    s->context = in->reference_context;
    for (k = 0; k < 3; ++k)
        if (b->cfg.dims[k] > largest)
            largest = b->cfg.dims[k];
    jump = 1;
    while (jump < largest)
        jump *= 2;
    jump /= 2;
    b->total = 0;
    for (; jump; jump /= 2)
        b->steps[b->total++] = jump;
    for (k = 0; k < (int)b->cfg.refinement_passes; ++k)
        b->steps[b->total++] = 1;
    b->source = b->passes = 0;
    b->checked = 0;
    b->ready = b->uploaded = 0;
    b->pending = slot;
    b->no_seeds = seeds == 0;
    b->last_geometry = in->geometry_version;
    ++b->request;
    dist_fence(b, f);
    return SAGE_OK;
}
static uint32_t dist_d2(const SageDistanceBuilder *b, uint32_t label, uint32_t x, uint32_t y,
                        uint32_t z) {
    int dx = (int)(label % b->cfg.dims[0]) - (int)x;
    int dy = (int)((label / b->cfg.dims[0]) % b->cfg.dims[1]) - (int)y;
    int dz = (int)(label / (b->cfg.dims[0] * b->cfg.dims[1])) - (int)z;
    return (uint32_t)(dx * dx + dy * dy + dz * dz);
}
static void dist_cpu_pass(SageDistanceBuilder *b, uint32_t jump) {
    uint32_t x, y, z, nx = b->cfg.dims[0], ny = b->cfg.dims[1], nz = b->cfg.dims[2],
                      *src = b->labels[b->source], *dst = b->labels[1 - b->source];
    for (z = 0; z < nz; ++z)
        for (y = 0; y < ny; ++y)
            for (x = 0; x < nx; ++x) {
                size_t i = x + (size_t)nx * (y + (size_t)ny * z);
                uint32_t best = src[i],
                         dd = best == DIST_NONE ? DIST_NONE : dist_d2(b, best, x, y, z);
                int a, c, d;
                for (d = -1; d <= 1; ++d)
                    for (c = -1; c <= 1; ++c)
                        for (a = -1; a <= 1; ++a) {
                            int xx = (int)x + a * (int)jump, yy = (int)y + c * (int)jump,
                                zz = (int)z + d * (int)jump;
                            uint32_t candidate, cd;
                            if (xx < 0 || yy < 0 || zz < 0 || xx >= (int)nx || yy >= (int)ny ||
                                zz >= (int)nz)
                                continue;
                            candidate = src[xx + (size_t)nx * (yy + (size_t)ny * zz)];
                            if (candidate == DIST_NONE)
                                continue;
                            cd = dist_d2(b, candidate, x, y, z);
                            if (cd < dd || (cd == dd && candidate < best)) {
                                best = candidate;
                                dd = cd;
                            }
                        }
                dst[i] = best;
            }
    b->source = 1 - b->source;
    ++b->passes;
}
static SageResult dist_gpu_passes(SageDistanceBuilder *b, uint32_t budget) {
    uint32_t push[6] = {b->cfg.dims[0], b->cfg.dims[1], b->cfg.dims[2], (uint32_t)b->cells, 0, 0};
    SageResult r = sage_gpu_frame_begin(b->cfg.gpu), end;
    if (r != SAGE_OK)
        return r;
    if (!b->uploaded) {
        r = sage_gpu_buffer_upload(b->cfg.gpu, b->buffers[0], 0, b->labels[0], b->cells * 4);
        if (r == SAGE_OK)
            b->uploaded = 1;
    }
    if (r == SAGE_OK)
        r = sage_gpu_cmd_bind_pipeline(b->cfg.gpu, b->pipeline);
    if (r == SAGE_OK)
        r = sage_gpu_cmd_bind_storage_buffer(b->cfg.gpu, 0, b->buffers[0]);
    if (r == SAGE_OK)
        r = sage_gpu_cmd_bind_storage_buffer(b->cfg.gpu, 1, b->buffers[1]);
    while (r == SAGE_OK && budget-- && b->passes < b->total) {
        push[4] = b->steps[b->passes];
        push[5] = b->source;
        r = sage_gpu_cmd_push_constants(b->cfg.gpu, push, sizeof(push));
        if (r == SAGE_OK) {
            uint32_t groups = ((uint32_t)b->cells + 127) / 128,
                     gx = groups < 32768 ? groups : 32768;
            r = sage_gpu_cmd_dispatch(b->cfg.gpu, gx, (groups + gx - 1) / gx, 1);
        }
        if (r == SAGE_OK)
            r = sage_gpu_cmd_memory_barrier(b->cfg.gpu);
        if (r == SAGE_OK) {
            ++b->passes;
            b->source = 1 - b->source;
        }
    }
    end = sage_gpu_frame_end(b->cfg.gpu);
    if (r == SAGE_OK)
        r = end;
    if (r == SAGE_OK)
        r = sage_gpu_device_wait_idle(b->cfg.gpu);
    if (r != SAGE_OK) {
        b->pending = -1;
        b->ready = 0;
        return r;
    }
    if (b->passes == b->total)
        r = sage_gpu_buffer_readback(b->cfg.gpu, b->buffers[b->source], 0, b->labels[b->source],
                                     b->cells * 4);
    if (r != SAGE_OK) {
        b->pending = -1;
        b->ready = 0;
    }
    return r;
}
SageResult sage_distance_advance(SageDistanceBuilder *b, uint32_t pass_budget, size_t voxel_budget,
                                 SageDistanceFence *f) {
    SageResult r = SAGE_OK;
    DistSlot *s;
    size_t end;
    if (!b || !f || !pass_budget || !voxel_budget)
        return SAGE_ERR_ARGUMENT;
    if (b->pending < 0)
        return SAGE_ERR_NOT_FOUND;
    if (b->ready) {
        dist_fence(b, f);
        return SAGE_OK;
    }
    if (b->passes < b->total) {
        if (b->cfg.backend == SAGE_DISTANCE_VULKAN)
            r = dist_gpu_passes(b, pass_budget);
        else
            while (pass_budget-- && b->passes < b->total)
                dist_cpu_pass(b, b->steps[b->passes]);
    }
    if (r != SAGE_OK) {
        dist_fence(b, f);
        return r;
    }
    if (b->passes < b->total) {
        dist_fence(b, f);
        return SAGE_ERR_BUSY;
    }
    s = &b->slots[b->pending];
    end =
        b->checked + (voxel_budget < b->cells - b->checked ? voxel_budget : b->cells - b->checked);
    for (; b->checked < end; ++b->checked) {
        size_t i = b->checked;
        uint32_t label = b->labels[b->source][i];
        uint32_t x = (uint32_t)i % b->cfg.dims[0],
                 y = ((uint32_t)i / b->cfg.dims[0]) % b->cfg.dims[1],
                 z = (uint32_t)i / (b->cfg.dims[0] * b->cfg.dims[1]);
        float distance = label == DIST_NONE ? b->reference[i]
                                            : sqrtf((float)dist_d2(b, label, x, y, z)) *
                                                  b->cfg.voxel_size_m * (b->inside[i] ? -1 : 1);
        s->distance[i] = distance;
        s->max_error = fmaxf(s->max_error, fabsf(distance - b->reference[i]));
        if (b->reference[i] != 0 && (b->reference[i] < 0) != (b->inside[i] != 0))
            ++s->sign_mismatches;
    }
    if (b->checked == b->cells) {
        s->bound = s->max_error + DIST_INTERP_BOUND * b->cfg.voxel_size_m;
        s->fallback = s->thin || b->no_seeds || s->sign_mismatches ||
                      s->bound > b->cfg.collision_error_voxels * b->cfg.voxel_size_m;
        if (s->fallback) {
            s->bound = s->reference ? 0 : DIST_INTERP_BOUND * b->cfg.voxel_size_m;
        }
        b->ready = 1;
    }
    dist_fence(b, f);
    return b->ready ? SAGE_OK : SAGE_ERR_BUSY;
}
SageResult sage_distance_publish(SageDistanceBuilder *b, uint64_t request) {
    if (!b || request != b->request || b->pending < 0)
        return SAGE_ERR_ARGUMENT;
    if (!b->ready)
        return SAGE_ERR_BUSY;
    b->slots[b->pending].version = ++b->next_version;
    b->published = b->pending;
    b->pending = -1;
    return SAGE_OK;
}
SageResult sage_distance_cancel(SageDistanceBuilder *b, uint64_t request) {
    if (!b || request != b->request || b->pending < 0)
        return SAGE_ERR_ARGUMENT;
    b->pending = -1;
    b->ready = 0;
    return SAGE_OK;
}
SageResult sage_distance_acquire(SageDistanceBuilder *b, SageDistanceLease *out) {
    DistSlot *s;
    int k;
    if (!b || !out)
        return SAGE_ERR_ARGUMENT;
    if (b->published < 0)
        return SAGE_ERR_NOT_FOUND;
    s = &b->slots[b->published];
    ++s->refs;
    memset(out, 0, sizeof(*out));
    out->version = s->version;
    out->geometry_version = s->geometry_version;
    for (k = 0; k < 3; ++k) {
        out->field.dims[k] = b->cfg.dims[k];
        out->field.origin[k] = b->cfg.origin[k];
        out->field.spacing[k] = b->cfg.voxel_size_m;
    }
    out->field.components = 1;
    out->field.data = s->fallback ? s->reference_grid : s->distance;
    out->field.boundary = SAGE_FIELD_CLAMP;
    out->max_seed_error_m = s->max_error;
    out->certified_error_bound_m = s->bound;
    out->uses_reference = s->fallback;
    out->thin_feature_fallback = s->thin;
    out->sign_mismatches = s->sign_mismatches;
    out->internal_slot = s;
    return SAGE_OK;
}
SageResult sage_distance_release(SageDistanceBuilder *b, uint64_t version) {
    int k;
    if (!b || !version)
        return SAGE_ERR_ARGUMENT;
    for (k = 0; k < 3; ++k)
        if (b->slots[k].version == version && b->slots[k].refs) {
            --b->slots[k].refs;
            return SAGE_OK;
        }
    return SAGE_ERR_NOT_FOUND;
}
SageResult sage_distance_sample(const SageDistanceLease *lease, const float p[3], float *distance,
                                float gradient[3]) {
    const DistSlot *s;
    int k, outside = 0;
    if (!lease || !lease->internal_slot || !p || !distance)
        return SAGE_ERR_ARGUMENT;
    s = (const DistSlot *)lease->internal_slot;
    if (s->version != lease->version || !s->refs)
        return SAGE_ERR_NOT_FOUND;
    for (k = 0; k < 3; ++k) {
        if (!isfinite(p[k]))
            return SAGE_ERR_ARGUMENT;
        if (p[k] < lease->field.origin[k] ||
            p[k] > lease->field.origin[k] + (lease->field.dims[k] - 1) * lease->field.spacing[k])
            outside = 1;
    }
    if ((s->fallback || outside) && s->reference) {
        *distance = s->reference(s->context, p, gradient);
        return isfinite(*distance) ? SAGE_OK : SAGE_ERR_ARGUMENT;
    }
    if (outside)
        return SAGE_ERR_NOT_FOUND;
    return sage_field_sample(&lease->field, p, SAGE_FIELD_TRILINEAR, 0, distance, gradient);
}
SageResult sage_distance_stats(const SageDistanceBuilder *b, SageDistanceStats *out) {
    int k;
    if (!b || !out)
        return SAGE_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    out->host_bytes = b->bytes;
    out->gpu_bytes = b->gpu_bytes;
    out->published_versions = b->next_version;
    out->pending = b->pending >= 0;
    for (k = 0; k < 3; ++k)
        out->pinned_leases += b->slots[k].refs;
    return SAGE_OK;
}

float sage_distance_fluid_distance(void *context, const float position[3], float normal[3],
                                   float velocity[3]) {
    const SageDistanceFluidCollider *collider = (const SageDistanceFluidCollider *)context;
    float distance = FLT_MAX;
    if (normal) {
        normal[0] = normal[2] = 0;
        normal[1] = 1;
    }
    if (velocity)
        for (int a = 0; a < 3; ++a)
            velocity[a] = collider ? collider->velocity_mps[a] : 0;
    if (!collider || sage_distance_sample(collider->lease, position, &distance, normal) != SAGE_OK)
        return FLT_MAX;
    return distance;
}
