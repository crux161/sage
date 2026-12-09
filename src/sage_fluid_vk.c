/* SPDX-License-Identifier: Apache-2.0 */
#include "generated/sage_fluid_pbf_spv.h"
#include "sage/sage_fluid.h"
#include <math.h>
#include <string.h>
#define MAX_COLLIDERS 8u
#define COLLIDER_WORDS 28u
#define HEADER_WORDS (MAX_COLLIDERS * COLLIDER_WORDS)
#define PI 3.14159265358979323846f
typedef struct FluidPush {
    uint32_t control[4];
    float solver[4], kernel[4], minimum[4], maximum[4], gravity[4], wind[4];
    uint32_t counts[4];
} FluidPush;
typedef char FluidPushMustBe128Bytes[(sizeof(FluidPush) == 128) ? 1 : -1];
typedef char FluidParticleMustBe32Bytes[(sizeof(SageFluidParticle) == 32) ? 1 : -1];
typedef struct GpuFluid {
    SageAllocator alloc;
    SageFluidConfig config;
    SageFluidStats stats;
    SageGpuBuffer buffers[5];
    SageGpuShader shader;
    SageGpuPipeline pipeline;
    uint32_t count, buckets, collider_count;
    double accumulator;
    uint32_t *obstacles;
    const SagePhysMeshSdf *cached_sdf[MAX_COLLIDERS];
    FluidPush push;
} GpuFluid;
static int valid3(const float *v) { return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]); }
static void put_float(uint32_t *p, float f) { memcpy(p, &f, 4); }
static void destroy(void *raw) {
    GpuFluid *f = raw;
    if (!f)
        return;
    SageAllocator a = f->alloc;
    SageGpuDevice *gpu = f->config.gpu;
    if (f->pipeline)
        sage_gpu_pipeline_destroy(gpu, f->pipeline);
    if (f->shader)
        sage_gpu_shader_destroy(gpu, f->shader);
    for (int i = 0; i < 5; ++i)
        if (f->buffers[i])
            sage_gpu_buffer_destroy(gpu, f->buffers[i]);
    sage_free(&a, f->obstacles);
    sage_free(&a, f);
}
static void *create(const SageFluidConfig *c, const SageAllocator *a) {
    if (!c->gpu || c->gpu_sdf_voxel_capacity > 1048576)
        return NULL;
    SageGpuInfo info;
    sage_gpu_device_info(c->gpu, &info);
    if (info.backend != SAGE_GPU_BACKEND_VULKAN || !info.has_compute)
        return NULL;
    uint32_t buckets = 1;
    while (buckets < c->capacity * 2u)
        buckets *= 2;
    uint64_t obstacle_bytes = ((uint64_t)HEADER_WORDS + c->gpu_sdf_voxel_capacity) * 4;
    uint64_t sizes[5] = {(uint64_t)c->capacity * 32, (uint64_t)c->capacity * 64,
                         ((uint64_t)buckets + 4) * 4, (uint64_t)c->capacity * 4, obstacle_bytes};
    uint64_t gpu_bytes = 0;
    for (int i = 0; i < 5; ++i)
        gpu_bytes += sizes[i];
    uint64_t host_bytes = sizeof(GpuFluid) + obstacle_bytes;
    if (host_bytes > c->memory_budget_bytes || gpu_bytes > SAGE_FLUID_MEMORY_LIMIT)
        return NULL;
    GpuFluid *f = sage_calloc(a, 1, sizeof(*f));
    if (!f)
        return NULL;
    f->alloc = *a;
    f->config = *c;
    f->buckets = buckets;
    f->obstacles = sage_calloc(a, (size_t)obstacle_bytes, 1);
    if (!f->obstacles) {
        destroy(f);
        return NULL;
    }
    for (int i = 0; i < 5; ++i) {
        SageGpuBufferDesc d = {0};
        d.size_bytes = sizes[i];
        d.usage =
            SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_TRANSFER_SRC | SAGE_GPU_BUFFER_TRANSFER_DST;
        d.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
        if (sage_gpu_buffer_create(c->gpu, &d, f->buffers + i) != SAGE_OK) {
            destroy(f);
            return NULL;
        }
    }
    SageGpuInfo after;
    sage_gpu_device_info(c->gpu, &after);
    gpu_bytes = after.memory_used_bytes - info.memory_used_bytes;
    if (gpu_bytes > SAGE_FLUID_MEMORY_LIMIT) {
        destroy(f);
        return NULL;
    }
    SageGpuShaderDesc sh = {0};
    sh.stage = SAGE_GPU_STAGE_COMPUTE;
    sh.spirv_words = sage_fluid_pbf_spv;
    sh.spirv_word_count = sizeof(sage_fluid_pbf_spv) / 4;
    if (sage_gpu_shader_create(c->gpu, &sh, &f->shader) != SAGE_OK) {
        destroy(f);
        return NULL;
    }
    SageGpuComputePipelineDesc pipe = {0};
    pipe.compute_shader = f->shader;
    pipe.push_constant_size = sizeof(FluidPush);
    pipe.storage_buffer_count = 5;
    if (sage_gpu_compute_pipeline_create(c->gpu, &pipe, &f->pipeline) != SAGE_OK) {
        destroy(f);
        return NULL;
    }
    f->stats.backend = SAGE_FLUID_VK_PBF;
    f->stats.allocated_bytes = host_bytes;
    f->stats.gpu_bytes = gpu_bytes;
    FluidPush *p = &f->push;
    p->control[2] = buckets;
    p->control[3] = c->dimensions;
    float h = c->spacing_m * 2;
    p->solver[0] = h;
    p->solver[1] = c->fixed_dt;
    p->solver[2] = c->material.density_kg_m3 * powf(c->spacing_m, (float)c->dimensions);
    p->solver[3] = c->material.density_kg_m3;
    p->kernel[0] = c->dimensions == 3 ? 315 / (64 * PI * powf(h, 9)) : 4 / (PI * powf(h, 8));
    p->kernel[1] = c->dimensions == 3 ? -45 / (PI * powf(h, 6)) : -30 / (PI * powf(h, 5));
    p->kernel[2] = fminf(.5f, c->properties.dynamic_viscosity_pas / c->material.density_kg_m3 *
                                  c->fixed_dt / (c->spacing_m * c->spacing_m));
    p->kernel[3] = c->properties.surface_tension_npm / c->material.density_kg_m3;
    for (int k = 0; k < 3; ++k) {
        p->minimum[k] = c->bounds_min[k];
        p->maximum[k] = c->bounds_max[k];
        p->gravity[k] = c->gravity[k];
    }
    p->minimum[3] = c->contact_friction;
    p->maximum[3] = c->spacing_m * .45f;
    p->gravity[3] = c->spacing_m;
    return f;
}
static SageResult emit(void *raw, const SageFluidParticle *p, uint32_t n) {
    GpuFluid *f = raw;
    if (n > f->config.capacity - f->count)
        return SAGE_ERR_LIMIT;
    for (uint32_t i = 0; i < n; ++i) {
        if (!valid3(p[i].position) || !valid3(p[i].velocity) || !isfinite(p[i].temperature_k) ||
            p[i].temperature_k < 0 || p[i].temperature_k > 1e6f)
            return SAGE_ERR_ARGUMENT;
        for (int k = 0; k < 3; ++k)
            if (fabsf(p[i].position[k]) > 100000 || fabsf(p[i].velocity[k]) > 10000)
                return SAGE_ERR_ARGUMENT;
    }
    SageGpuVkInteropInfo interop;
    if (sage_gpu_vk_get_interop_info(f->config.gpu, &interop) != SAGE_OK)
        return SAGE_ERR_RENDER;
    if (interop.active_command_buffer)
        return SAGE_ERR_BUSY;
    if (!n)
        return SAGE_OK;
    SageResult r = sage_gpu_device_wait_idle(f->config.gpu);
    if (r != SAGE_OK)
        return r;
    r = sage_gpu_buffer_upload(f->config.gpu, f->buffers[0], (uint64_t)f->count * 32, p,
                               (uint64_t)n * 32);
    if (r == SAGE_OK)
        f->count += n;
    return r;
}
static SageResult colliders(GpuFluid *f, const SageFluidCollider *cs, uint32_t n) {
    if (n > MAX_COLLIDERS)
        return SAGE_ERR_LIMIT;
    uint32_t headers[HEADER_WORDS] = {0};
    uint32_t cursor = HEADER_WORDS;
    int changed = n != f->collider_count;
    for (uint32_t i = 0; i < n; ++i) {
        if (cs[i].distance != sage_fluid_mesh_distance || cs[i].reaction || !cs[i].context)
            return SAGE_ERR_ARGUMENT;
        const SageFluidSdfCollider *c = cs[i].context;
        const SagePhysMeshSdf *s = c->sdf;
        if (!s || !s->distances || s->dim_x < 2 || s->dim_y < 2 || s->dim_z < 2 || s->dim_x > 256 ||
            s->dim_y > 256 || s->dim_z > 256 || !valid3(s->aabb_min) || !valid3(s->aabb_max) ||
            !isfinite(s->voxel_size_m) || s->voxel_size_m < 1e-6f || !valid3(c->translation) ||
            !valid3(c->velocity) || !valid3(c->angular_velocity) || !isfinite(c->scale) ||
            c->scale < 1e-6f || c->scale > 1e6f)
            return SAGE_ERR_ARGUMENT;
        for (int k = 0; k < 3; ++k)
            if (fabsf(c->translation[k]) > 100000 || fabsf(c->velocity[k]) > 10000 ||
                fabsf(c->angular_velocity[k]) > 10000 || fabsf(s->aabb_min[k]) > 100000 ||
                fabsf(s->aabb_max[k]) > 100000)
                return SAGE_ERR_ARGUMENT;
        uint64_t voxels = (uint64_t)s->dim_x * s->dim_y * s->dim_z;
        if (voxels > f->config.gpu_sdf_voxel_capacity - (cursor - HEADER_WORDS))
            return SAGE_ERR_LIMIT;
        float q[4], len = 0;
        for (int k = 0; k < 4; ++k) {
            if (!isfinite(c->rotation[k]))
                return SAGE_ERR_ARGUMENT;
            len += c->rotation[k] * c->rotation[k];
        }
        if (!isfinite(len))
            return SAGE_ERR_ARGUMENT;
        for (int k = 0; k < 4; ++k)
            q[k] = len > 1e-12f ? c->rotation[k] / sqrtf(len) : (k == 3 ? 1 : 0);
        uint32_t *d = headers + i * COLLIDER_WORDS;
        d[0] = s->dim_x;
        d[1] = s->dim_y;
        d[2] = s->dim_z;
        d[3] = cursor;
        for (int k = 0; k < 3; ++k) {
            if (s->aabb_max[k] <= s->aabb_min[k])
                return SAGE_ERR_ARGUMENT;
            put_float(d + 4 + k, s->aabb_min[k]);
            put_float(d + 8 + k, s->aabb_max[k]);
            put_float(d + 12 + k, c->translation[k]);
            put_float(d + 20 + k, c->velocity[k]);
            put_float(d + 24 + k, c->angular_velocity[k]);
        }
        put_float(d + 7, s->voxel_size_m);
        put_float(d + 11, c->scale);
        for (int k = 0; k < 4; ++k)
            put_float(d + 16 + k, q[k]);
        if (f->cached_sdf[i] != s)
            changed = 1;
        cursor += (uint32_t)voxels;
    }
    if (changed) {
        for (uint32_t i = 0; i < n; ++i) {
            const SagePhysMeshSdf *s = ((const SageFluidSdfCollider *)cs[i].context)->sdf;
            uint32_t voxels = s->dim_x * s->dim_y * s->dim_z;
            for (uint32_t j = 0; j < voxels; ++j)
                if (!isfinite(s->distances[j]) || fabsf(s->distances[j]) > 1e6f)
                    return SAGE_ERR_ARGUMENT;
            memcpy(f->obstacles + headers[i * COLLIDER_WORDS + 3], s->distances,
                   (size_t)voxels * 4);
        }
    }
    memcpy(f->obstacles, headers, sizeof(headers));
    SageResult r = SAGE_OK;
    if (n)
        r = sage_gpu_buffer_upload(f->config.gpu, f->buffers[4], 0, f->obstacles,
                                   changed ? (uint64_t)cursor * 4 : sizeof(headers));
    if (r != SAGE_OK)
        return r;
    for (uint32_t i = 0; i < n; ++i)
        f->cached_sdf[i] = ((const SageFluidSdfCollider *)cs[i].context)->sdf;
    f->collider_count = n;
    f->push.counts[0] = n;
    return SAGE_OK;
}
static SageResult dispatch(GpuFluid *f, uint32_t stage) {
    f->push.control[0] = stage;
    SageResult r = sage_gpu_cmd_push_constants(f->config.gpu, &f->push, sizeof(f->push));
    if (r != SAGE_OK)
        return r;
    uint32_t items = stage == 1 ? f->buckets : f->count;
    if (!items)
        return SAGE_OK;
    r = sage_gpu_cmd_dispatch(f->config.gpu, (items + 63) / 64, 1, 1);
    if (r != SAGE_OK)
        return r;
    return sage_gpu_cmd_memory_barrier(f->config.gpu);
}
static SageResult grid(GpuFluid *f) {
    SageResult r = dispatch(f, 1);
    return r == SAGE_OK ? dispatch(f, 2) : r;
}
static SageResult step(GpuFluid *f) {
    SageResult r = dispatch(f, 0);
    if (r != SAGE_OK)
        return r;
    for (uint32_t i = 0; i < f->config.iterations; ++i) {
        r = grid(f);
        if (r != SAGE_OK)
            return r;
        for (uint32_t stage = 3; stage <= 5; ++stage) {
            r = dispatch(f, stage);
            if (r != SAGE_OK)
                return r;
        }
    }
    r = grid(f);
    if (r != SAGE_OK)
        return r;
    r = dispatch(f, 3);
    if (r != SAGE_OK)
        return r;
    r = dispatch(f, 6);
    if (r != SAGE_OK)
        return r;
    return dispatch(f, 7);
}
static SageResult advance(void *raw, float dt, const SageWeatherState *weather,
                          const SageFluidCollider *cs, uint32_t n) {
    GpuFluid *f = raw;
    SageGpuVkInteropInfo interop;
    if (sage_gpu_vk_get_interop_info(f->config.gpu, &interop) != SAGE_OK ||
        !interop.active_command_buffer || interop.active_render_pass)
        return SAGE_ERR_ARGUMENT;
    SageResult r = colliders(f, cs, n);
    if (r != SAGE_OK)
        return r;
    memset(f->push.wind, 0, sizeof(f->push.wind));
    f->push.wind[3] = -1;
    if (weather) {
        f->push.wind[0] = weather->wind_dir[0] * (weather->wind_speed_mps + weather->wind_gust_mps);
        f->push.wind[2] = weather->wind_dir[1] * (weather->wind_speed_mps + weather->wind_gust_mps);
        f->push.wind[3] = weather->rain_intensity;
    }
    f->push.control[1] = f->count;
    r = sage_gpu_cmd_bind_pipeline(f->config.gpu, f->pipeline);
    if (r != SAGE_OK)
        return r;
    for (uint32_t i = 0; i < 5; ++i) {
        r = sage_gpu_cmd_bind_storage_buffer(f->config.gpu, i, f->buffers[i]);
        if (r != SAGE_OK)
            return r;
    }
    f->stats.last_substeps = 0;
    f->accumulator += dt;
    while (f->accumulator + 1e-9 >= f->config.fixed_dt &&
           f->stats.last_substeps < f->config.max_substeps) {
        r = step(f);
        if (r != SAGE_OK)
            return r;
        f->accumulator = fmax(0, f->accumulator - f->config.fixed_dt);
        ++f->stats.last_substeps;
        ++f->stats.steps;
    }
    if (f->accumulator >= f->config.fixed_dt) {
        double remainder = fmod(f->accumulator, f->config.fixed_dt);
        f->stats.dropped_seconds += f->accumulator - remainder;
        f->accumulator = remainder;
    }
    return SAGE_OK;
}
static const SageFluidParticle *particles(const void *raw, uint32_t *count) {
    *count = ((const GpuFluid *)raw)->count;
    return NULL;
}
static void stats(const void *raw, SageFluidStats *out) {
    const GpuFluid *f = raw;
    *out = f->stats;
    out->particle_count = f->count;
}
static SageGpuBuffer gpu_particles(const void *raw) { return ((const GpuFluid *)raw)->buffers[0]; }
static SageResult readback(const void *raw, SageFluidParticle *out, uint32_t capacity) {
    const GpuFluid *f = raw;
    if (capacity < f->count)
        return SAGE_ERR_LIMIT;
    SageGpuVkInteropInfo interop;
    if (sage_gpu_vk_get_interop_info(f->config.gpu, &interop) != SAGE_OK)
        return SAGE_ERR_RENDER;
    if (interop.active_command_buffer)
        return SAGE_ERR_BUSY;
    if (!f->count)
        return SAGE_OK;
    return sage_gpu_buffer_readback(f->config.gpu, f->buffers[0], 0, out, (uint64_t)f->count * 32);
}
const SageFluidOps *sage_fluid_vk_ops(void) {
    static const SageFluidOps ops = {SAGE_FLUID_ABI_VERSION,
                                     sizeof(SageFluidOps),
                                     SAGE_FLUID_VK_PBF,
                                     create,
                                     destroy,
                                     emit,
                                     advance,
                                     particles,
                                     stats,
                                     gpu_particles,
                                     readback,
                                     NULL,
                                     NULL,
                                     NULL};
    return &ops;
}
