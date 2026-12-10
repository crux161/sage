/* SPDX-License-Identifier: Apache-2.0 */
#include "generated/sage_fluid_render_spv.h"
#include "sage/sage_fluid_render.h"
#include "sage_volume_vibrant.h"
#include <math.h>
#include <string.h>

#define PI 3.14159265358979323846f
#define FLUID_COMPOSE_BINDINGS 8u /* UBO + 3 textures + 4 SSBOs */

typedef struct FluidViewUbo {
    float view_proj[16];
    float camera_pos[4];
    float camera_forward[4];
    float camera_right[4];
    float camera_up[4];
    float sun_dir[4];
    float sun_color[4];
    float liquid_base[4];
    float liquid_atten[4];
    float liquid_params[4];
    float liquid_size[4];
    float gas_origin[4];
    float gas_voxel[4];
    float gas_dims[4];
    float cin_origin[4];
    float cin_voxel[4];
    float cin_dims[4];
    float vol_params[4];
    float sky_zenith[4];
    float sky_horizon[4];
    float flags[4];
} FluidViewUbo;

typedef struct FluidSplatPush {
    float view_proj[16];
    float params[4];
    float params2[4];
} FluidSplatPush;

typedef char FluidViewUboMustBe384[(sizeof(FluidViewUbo) == 384u) ? 1 : -1];
typedef char FluidSplatPushMustBe96[(sizeof(FluidSplatPush) == 96u) ? 1 : -1];
typedef char FluidParticleMustBe32[(sizeof(SageFluidParticle) == 32u) ? 1 : -1];

struct SageFluidRender {
    SageAllocator alloc;
    SageGpuDevice *gpu;
    SageFluidRenderConfig cfg;
    SageFluidRenderStats stats;
    SageGpuShader sh_splat, sh_vs, sh_fs;
    SageGpuPipeline pipe_splat, pipe_compose;
    SageGpuRenderPass rp_compose;
    SageGpuSampler samp_nearest;
    SageGpuBuffer ubo, liquid_depth, liquid_thick, gas_buf, cin_buf, dummy;
    uint64_t ubo_bytes, liquid_depth_bytes, liquid_thick_bytes, gas_buf_bytes, cin_buf_bytes,
        dummy_bytes;
    uint32_t liquid_w, liquid_h;
    uint32_t *cpu_depth, *cpu_thick;
    size_t cpu_liquid_pixels;
    float *cpu_gas;
    float *cpu_cin;
    size_t cpu_gas_cells, cpu_cin_cells;
    SageVolumeSample *cpu_volume_samples;
    const SageFluidWorld *liquid;
    SageMaterialDesc liquid_mat;
    int32_t has_liquid_mat;
    const SageFluidWorld *gas_world;
    const SageVolumePlayer *volume;
    uint32_t volume_mip;
    uint32_t volume_frame_a, volume_frame_b;
    float volume_blend;
    int32_t volume_valid;
    uint64_t gas_steps;
    uint32_t gas_dims[3];
    /* M20.5 Tier 3 Vibrant GPU path */
    SageVolumeVibrantGpu *vib_gpu;
    SageGpuTexture vib_tex;
    uint32_t vib_w, vib_h;
    int32_t vib_failed;
    SageVolumeVibrantGpuStats vib_stats;
    SageFluidVolumeTuning vib_tuning;
    int32_t vib_tuning_set;
};

static void v3_norm(float v[3]) {
    float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 1e-6f) {
        v[0] /= len;
        v[1] /= len;
        v[2] /= len;
    }
}

static void project_point(const float vp[16], const float p[3], float out[4]) {
    out[0] = vp[0] * p[0] + vp[4] * p[1] + vp[8] * p[2] + vp[12];
    out[1] = vp[1] * p[0] + vp[5] * p[1] + vp[9] * p[2] + vp[13];
    out[2] = vp[2] * p[0] + vp[6] * p[1] + vp[10] * p[2] + vp[14];
    out[3] = vp[3] * p[0] + vp[7] * p[1] + vp[11] * p[2] + vp[15];
}

SageFluidRenderConfig sage_fluid_render_config_default(void) {
    SageFluidRenderConfig c;
    memset(&c, 0, sizeof(c));
    c.max_particles = SAGE_FLUID_RENDER_DEFAULT_MAX_PARTICLES;
    c.max_gas_cells = SAGE_FLUID_RENDER_DEFAULT_MAX_GAS_CELLS;
    c.max_volume_cells = SAGE_FLUID_RENDER_DEFAULT_MAX_VOLUME_CELLS;
    c.liquid_layer_scale = .5f;
    c.volume_extinction = .35f;
    c.volume_emission = 2.0f;
    c.volume_step_scale = .75f;
    c.color_format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    return c;
}

SageFluidRenderView sage_fluid_render_view_default(void) {
    SageFluidRenderView v;
    memset(&v, 0, sizeof(v));
    v.view_proj[0] = v.view_proj[5] = v.view_proj[10] = v.view_proj[15] = 1.0f;
    v.camera_forward[2] = -1.0f;
    v.camera_right[0] = 1.0f;
    v.camera_up[1] = 1.0f;
    v.near_plane = .15f;
    v.far_plane = 250.0f;
    v.fov_y_radians = 50.0f * (PI / 180.0f);
    v.aspect = 16.0f / 9.0f;
    v.sun_direction[1] = -1.0f;
    v.sun_color[0] = v.sun_color[1] = v.sun_color[2] = 1.0f;
    v.sun_intensity = 2.0f;
    v.sky_zenith[0] = .44f;
    v.sky_zenith[1] = .62f;
    v.sky_zenith[2] = .80f;
    v.sky_horizon[0] = .84f;
    v.sky_horizon[1] = .88f;
    v.sky_horizon[2] = .86f;
    v.exposure = 1.0f;
    v.width = 960;
    v.height = 540;
    return v;
}

static void free_cpu(SageFluidRender *r) {
    SageAllocator a = r->alloc;
    sage_free(&a, r->cpu_depth);
    sage_free(&a, r->cpu_thick);
    sage_free(&a, r->cpu_gas);
    sage_free(&a, r->cpu_cin);
    sage_free(&a, r->cpu_volume_samples);
    r->cpu_depth = r->cpu_thick = NULL;
    r->cpu_gas = r->cpu_cin = NULL;
    r->cpu_volume_samples = NULL;
    r->cpu_liquid_pixels = 0;
    r->cpu_gas_cells = 0;
    r->cpu_cin_cells = 0;
}

static void clear_vibrant(SageFluidRender *r) {
    if (r->vib_gpu) {
        sage_volume_vibrant_gpu_destroy(r->vib_gpu);
        r->vib_gpu = NULL;
    }
    if (r->gpu && r->vib_tex) {
        sage_gpu_texture_destroy(r->gpu, r->vib_tex);
        r->vib_tex = SAGE_GPU_INVALID_HANDLE;
    }
    r->vib_w = r->vib_h = 0;
    r->vib_failed = 0;
}

static void destroy(void *raw) {
    SageFluidRender *r = (SageFluidRender *)raw;
    if (!r)
        return;
    SageAllocator a = r->alloc;
    clear_vibrant(r);
    if (r->gpu) {
        sage_gpu_pipeline_destroy(r->gpu, r->pipe_splat);
        sage_gpu_pipeline_destroy(r->gpu, r->pipe_compose);
        sage_gpu_render_pass_destroy(r->gpu, r->rp_compose);
        sage_gpu_shader_destroy(r->gpu, r->sh_splat);
        sage_gpu_shader_destroy(r->gpu, r->sh_vs);
        sage_gpu_shader_destroy(r->gpu, r->sh_fs);
        sage_gpu_sampler_destroy(r->gpu, r->samp_nearest);
        sage_gpu_buffer_destroy(r->gpu, r->ubo);
        sage_gpu_buffer_destroy(r->gpu, r->liquid_depth);
        sage_gpu_buffer_destroy(r->gpu, r->liquid_thick);
        sage_gpu_buffer_destroy(r->gpu, r->gas_buf);
        sage_gpu_buffer_destroy(r->gpu, r->cin_buf);
        sage_gpu_buffer_destroy(r->gpu, r->dummy);
    }
    free_cpu(r);
    sage_free(&a, r);
}

SageFluidRender *sage_fluid_render_create(SageGpuDevice *gpu,
                                          const SageFluidRenderConfig *config,
                                          const SageAllocator *allocator) {
    SageAllocator a = allocator ? *allocator : sage_allocator_default();
    SageGpuInfo info;
    SageFluidRender *r;
    SageGpuShaderDesc sd;
    if (!gpu)
        return NULL;
    sage_gpu_device_info(gpu, &info);
    if (info.backend != SAGE_GPU_BACKEND_VULKAN)
        return NULL;
    r = (SageFluidRender *)sage_calloc(&a, 1, sizeof(*r));
    if (!r)
        return NULL;
    r->alloc = a;
    r->gpu = gpu;
    r->cfg = config ? *config : sage_fluid_render_config_default();
    if (!r->cfg.max_particles) r->cfg.max_particles = SAGE_FLUID_RENDER_DEFAULT_MAX_PARTICLES;
    if (!r->cfg.max_gas_cells) r->cfg.max_gas_cells = SAGE_FLUID_RENDER_DEFAULT_MAX_GAS_CELLS;
    if (!r->cfg.max_volume_cells)
        r->cfg.max_volume_cells = SAGE_FLUID_RENDER_DEFAULT_MAX_VOLUME_CELLS;
    if (!(r->cfg.liquid_layer_scale > 0))
        r->cfg.liquid_layer_scale = .5f;
    if (r->cfg.liquid_layer_scale < .1f) r->cfg.liquid_layer_scale = .1f;
    if (r->cfg.liquid_layer_scale > 1.0f) r->cfg.liquid_layer_scale = 1.0f;
    if (!(r->cfg.volume_extinction >= 0))
        r->cfg.volume_extinction = .35f;
    if (!(r->cfg.volume_emission >= 0))
        r->cfg.volume_emission = 2.0f;
    if (!(r->cfg.volume_step_scale > 0))
        r->cfg.volume_step_scale = .75f;
    if (r->cfg.color_format != SAGE_GPU_FORMAT_RGBA8_UNORM &&
        r->cfg.color_format != SAGE_GPU_FORMAT_RGBA16_FLOAT)
        r->cfg.color_format = SAGE_GPU_FORMAT_RGBA16_FLOAT;

    memset(&sd, 0, sizeof(sd));
    sd.stage = SAGE_GPU_STAGE_COMPUTE;
    sd.spirv_words = sage_fluid_liquid_layers_spv;
    sd.spirv_word_count = sizeof(sage_fluid_liquid_layers_spv) / 4u;
    if (sage_gpu_shader_create(gpu, &sd, &r->sh_splat) != SAGE_OK)
        goto fail;
    memset(&sd, 0, sizeof(sd));
    sd.stage = SAGE_GPU_STAGE_VERTEX;
    sd.spirv_words = sage_fluid_compose_vert_spv;
    sd.spirv_word_count = sizeof(sage_fluid_compose_vert_spv) / 4u;
    if (sage_gpu_shader_create(gpu, &sd, &r->sh_vs) != SAGE_OK)
        goto fail;
    memset(&sd, 0, sizeof(sd));
    sd.stage = SAGE_GPU_STAGE_FRAGMENT;
    sd.spirv_words = sage_fluid_compose_frag_spv;
    sd.spirv_word_count = sizeof(sage_fluid_compose_frag_spv) / 4u;
    if (sage_gpu_shader_create(gpu, &sd, &r->sh_fs) != SAGE_OK)
        goto fail;

    {
        SageGpuComputePipelineDesc cd;
        memset(&cd, 0, sizeof(cd));
        cd.compute_shader = r->sh_splat;
        cd.push_constant_size = sizeof(FluidSplatPush);
        cd.storage_buffer_count = 3;
        if (sage_gpu_compute_pipeline_create(gpu, &cd, &r->pipe_splat) != SAGE_OK)
            goto fail;
    }
    {
        SageGpuRenderPassDesc rp;
        memset(&rp, 0, sizeof(rp));
        rp.color_attachment_count = 1u;
        rp.color_attachments[0].format = r->cfg.color_format;
        rp.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_LOAD;
        rp.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
        if (sage_gpu_render_pass_create(gpu, &rp, &r->rp_compose) != SAGE_OK)
            goto fail;
    }
    {
        SageGpuGraphicsPipelineDesc pd;
        memset(&pd, 0, sizeof(pd));
        pd.vertex_shader = r->sh_vs;
        pd.fragment_shader = r->sh_fs;
        pd.render_pass = r->rp_compose;
        pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
        pd.cull_mode = SAGE_GPU_CULL_NONE;
        pd.depth_test = 0;
        pd.depth_write = 0;
        pd.blend_enable = 0;
        pd.uniform_buffer_count = 1;
        pd.sampled_texture_count = 3;
        pd.storage_buffer_count = 4;
        if (sage_gpu_graphics_pipeline_create(gpu, &pd, &r->pipe_compose) != SAGE_OK)
            goto fail;
    }
    {
        SageGpuSamplerDesc s;
        memset(&s, 0, sizeof(s));
        s.min_filter = s.mag_filter = s.mip_filter = SAGE_GPU_FILTER_NEAREST;
        s.address_u = s.address_v = s.address_w = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
        if (sage_gpu_sampler_create(gpu, &s, &r->samp_nearest) != SAGE_OK)
            goto fail;
    }
    {
        SageGpuBufferDesc bd;
        memset(&bd, 0, sizeof(bd));
        bd.size_bytes = sizeof(FluidViewUbo);
        bd.usage = SAGE_GPU_BUFFER_UNIFORM;
        bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
        if (sage_gpu_buffer_create(gpu, &bd, &r->ubo) != SAGE_OK)
            goto fail;
        r->ubo_bytes = bd.size_bytes;
        bd.size_bytes = 16;
        bd.usage = SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_TRANSFER_DST;
        if (sage_gpu_buffer_create(gpu, &bd, &r->dummy) != SAGE_OK)
            goto fail;
        r->dummy_bytes = 16;
    }
    return r;
fail:
    destroy(r);
    return NULL;
}

void sage_fluid_render_destroy(SageFluidRender *renderer) { destroy(renderer); }

static SageResult ensure_ssbo(SageFluidRender *r, SageGpuBuffer *buf, uint64_t *capacity,
                              uint64_t needed) {
    SageGpuBufferDesc bd;
    if (*buf && *capacity >= needed)
        return SAGE_OK;
    if (*buf) {
        sage_gpu_buffer_destroy(r->gpu, *buf);
        *buf = SAGE_GPU_INVALID_HANDLE;
        *capacity = 0;
    }
    memset(&bd, 0, sizeof(bd));
    bd.size_bytes = needed;
    bd.usage = SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_TRANSFER_DST;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    if (sage_gpu_buffer_create(r->gpu, &bd, buf) != SAGE_OK) {
        *buf = SAGE_GPU_INVALID_HANDLE;
        return SAGE_ERR_RENDER;
    }
    *capacity = needed;
    return SAGE_OK;
}

static SageResult ensure_liquid(SageFluidRender *r, uint32_t w, uint32_t h) {
    size_t pixels = (size_t)w * h;
    if (r->liquid_w == w && r->liquid_h == h && r->liquid_depth && r->liquid_thick)
        return SAGE_OK;
    if (ensure_ssbo(r, &r->liquid_depth, &r->liquid_depth_bytes, (uint64_t)pixels * 4u) != SAGE_OK)
        return SAGE_ERR_RENDER;
    if (ensure_ssbo(r, &r->liquid_thick, &r->liquid_thick_bytes, (uint64_t)pixels * 4u) != SAGE_OK)
        return SAGE_ERR_RENDER;
    if (r->cpu_liquid_pixels != pixels) {
        SageAllocator a = r->alloc;
        sage_free(&a, r->cpu_depth);
        sage_free(&a, r->cpu_thick);
        r->cpu_depth = (uint32_t *)sage_alloc(&a, pixels * 4u);
        r->cpu_thick = (uint32_t *)sage_alloc(&a, pixels * 4u);
        if (!r->cpu_depth || !r->cpu_thick) {
            sage_free(&a, r->cpu_depth);
            sage_free(&a, r->cpu_thick);
            r->cpu_depth = r->cpu_thick = NULL;
            r->cpu_liquid_pixels = 0;
            return SAGE_ERR_NOMEM;
        }
        r->cpu_liquid_pixels = pixels;
    }
    r->liquid_w = w;
    r->liquid_h = h;
    return SAGE_OK;
}

static SageResult ensure_gas(SageFluidRender *r, size_t cells) {
    size_t bytes = cells * 2u * sizeof(float);
    if (ensure_ssbo(r, &r->gas_buf, &r->gas_buf_bytes, (uint64_t)bytes) != SAGE_OK)
        return SAGE_ERR_RENDER;
    if (r->cpu_gas_cells < cells) {
        SageAllocator a = r->alloc;
        sage_free(&a, r->cpu_gas);
        r->cpu_gas = (float *)sage_alloc(&a, bytes);
        if (!r->cpu_gas) {
            r->cpu_gas_cells = 0;
            return SAGE_ERR_NOMEM;
        }
        r->cpu_gas_cells = cells;
    }
    return SAGE_OK;
}

static SageResult ensure_cin(SageFluidRender *r, size_t cells) {
    size_t bytes = cells * 2u * sizeof(float);
    if (ensure_ssbo(r, &r->cin_buf, &r->cin_buf_bytes, (uint64_t)bytes) != SAGE_OK)
        return SAGE_ERR_RENDER;
    if (r->cpu_cin_cells < cells) {
        SageAllocator a = r->alloc;
        sage_free(&a, r->cpu_cin);
        sage_free(&a, r->cpu_volume_samples);
        r->cpu_cin = (float *)sage_alloc(&a, bytes);
        r->cpu_volume_samples = (SageVolumeSample *)sage_alloc(&a, cells * sizeof(SageVolumeSample));
        if (!r->cpu_cin || !r->cpu_volume_samples) {
            sage_free(&a, r->cpu_cin);
            sage_free(&a, r->cpu_volume_samples);
            r->cpu_cin = NULL;
            r->cpu_volume_samples = NULL;
            r->cpu_cin_cells = 0;
            return SAGE_ERR_NOMEM;
        }
        r->cpu_cin_cells = cells;
    }
    return SAGE_OK;
}

SageResult sage_fluid_render_set_liquid(SageFluidRender *r, const SageFluidWorld *world,
                                        const SageMaterialDesc *material) {
    if (!r)
        return SAGE_ERR_ARGUMENT;
    r->liquid = world;
    if (!world) {
        r->has_liquid_mat = 0;
        return SAGE_OK;
    }
    r->liquid_mat = material ? *material : sage_material_preset(SAGE_MAT_PRESET_WATER);
    sage_material_sanitize(&r->liquid_mat);
    r->has_liquid_mat = 1;
    return SAGE_OK;
}

SageResult sage_fluid_render_set_gas(SageFluidRender *r, const SageFluidWorld *world) {
    if (!r)
        return SAGE_ERR_ARGUMENT;
    if (world) {
        SageFluidStats st;
        sage_fluid_stats(world, &st);
        if (!sage_fluid_backend_has_gas(st.backend))
            return SAGE_ERR_UNSUPPORTED;
    }
    r->gas_world = world;
    r->gas_steps = UINT64_MAX;
    return SAGE_OK;
}

SageResult sage_fluid_render_set_volume_tuning(SageFluidRender *r,
                                               const SageFluidVolumeTuning *tuning) {
    SageFluidVolumeTuning t;
    if (!r || !tuning)
        return SAGE_ERR_ARGUMENT;
    t = *tuning;
    if (!(t.sigma_scale > 0))
        t.sigma_scale = .12f;
    if (!(t.albedo >= 0))
        t.albedo = .9f;
    if (!(t.ambient >= 0))
        t.ambient = .12f;
    if (!(t.history_blend >= 0 && t.history_blend <= 1))
        t.history_blend = .9f;
    if (!t.shadow_dim || t.shadow_dim > 256)
        t.shadow_dim = 64;
    if (r->vib_tuning_set &&
        (r->vib_tuning.sigma_scale != t.sigma_scale || r->vib_tuning.albedo != t.albedo ||
         r->vib_tuning.ambient != t.ambient ||
         r->vib_tuning.history_blend != t.history_blend ||
         r->vib_tuning.shadow_dim != t.shadow_dim ||
         r->vib_tuning.memory_budget_bytes != t.memory_budget_bytes))
        clear_vibrant(r);
    r->vib_tuning = t;
    r->vib_tuning_set = 1;
    return SAGE_OK;
}

SageResult sage_fluid_render_set_volume(SageFluidRender *r, const SageVolumePlayer *player,
                                        uint32_t mip) {
    if (!r || (player && mip >= 16))
        return SAGE_ERR_ARGUMENT;
    if (r->volume != player)
        clear_vibrant(r);
    r->volume = player;
    r->volume_mip = mip;
    r->volume_valid = 0;
    return SAGE_OK;
}

SageResult sage_fluid_render_clear(SageFluidRender *r, uint32_t tiers) {
    if (!r)
        return SAGE_ERR_ARGUMENT;
    if (tiers & 1u) r->liquid = NULL;
    if (tiers & 2u) r->gas_world = NULL;
    if (tiers & 4u) {
        r->volume = NULL;
        clear_vibrant(r);
    }
    return SAGE_OK;
}

static void cpu_splat_liquid(SageFluidRender *r, const SageFluidParticle *particles,
                             uint32_t count, float spacing, const float vp[16],
                             const SageFluidRenderView *v) {
    uint32_t w = r->liquid_w, h = r->liquid_h;
    size_t pixels = (size_t)w * h;
    memset(r->cpu_depth, 0xff, pixels * 4u);
    memset(r->cpu_thick, 0, pixels * 4u);
    if (!count)
        return;
    float tan_half = tanf(v->fov_y_radians * .5f);
    if (!(tan_half > 1e-4f)) tan_half = .4663f;
    float radius_scale = (float)h * .5f / tan_half;
    float volume = spacing * spacing * spacing;
    for (uint32_t i = 0; i < count; ++i) {
        float clip[4], uv[2];
        project_point(vp, particles[i].position, clip);
        if (clip[3] <= 1e-4f)
            continue;
        uv[0] = (clip[0] / clip[3]) * .5f + .5f;
        uv[1] = (clip[1] / clip[3]) * .5f + .5f;
        if (uv[0] < 0 || uv[0] >= 1 || uv[1] < 0 || uv[1] >= 1)
            continue;
        float px = uv[0] * (float)(w - 1), py = uv[1] * (float)(h - 1);
        float radius = radius_scale * spacing * .75f / clip[3];
        radius = radius < 1.2f ? 1.2f : (radius > 6.0f ? 6.0f : radius);
        float sigma = radius * .55f > .75f ? radius * .55f : .75f;
        float inv2s2 = .5f / (sigma * sigma);
        float mpp = clip[3] / radius_scale;
        float area = PI * radius * radius * mpp * mpp;
        if (area < 1e-6f) area = 1e-6f;
        float thickness_m = volume / area;
        int rr = (int)(radius * 1.75f + .999f);
        int cx = (int)(px + .5f), cy = (int)(py + .5f);
        uint32_t depth_bits;
        memcpy(&depth_bits, &clip[3], 4);
        for (int oy = -rr; oy <= rr; ++oy) {
            int y = cy + oy;
            if (y < 0 || y >= (int)h)
                continue;
            for (int ox = -rr; ox <= rr; ++ox) {
                int x = cx + ox;
                float fx, fy, weight, units;
                size_t idx;
                if (x < 0 || x >= (int)w)
                    continue;
                fx = (float)x - px;
                fy = (float)y - py;
                weight = expf(-(fx * fx + fy * fy) * inv2s2);
                if (weight < .02f)
                    continue;
                idx = (size_t)y * w + (size_t)x;
                if (depth_bits < r->cpu_depth[idx])
                    r->cpu_depth[idx] = depth_bits;
                units = weight * thickness_m * 4096.0f;
                if (units > 65535.0f) units = 65535.0f;
                r->cpu_thick[idx] += (uint32_t)units;
            }
        }
    }
}

static SageResult draw_liquid(SageFluidRender *r, const SageFluidRenderView *v,
                              const float vp[16], uint32_t *out_particles, int32_t *out_gpu) {
    uint32_t count = 0;
    const SageFluidParticle *particles;
    SageGpuBuffer gpu_particles;
    SageFluidConfig world_cfg;
    SageResult res;
    if (!r->liquid || !r->has_liquid_mat)
        return SAGE_ERR_NOT_FOUND;
    if (sage_fluid_world_config(r->liquid, &world_cfg) != SAGE_OK)
        return SAGE_ERR_ARGUMENT;
    particles = sage_fluid_particles(r->liquid, &count);
    gpu_particles = sage_fluid_gpu_particles(r->liquid);
    if (!count)
        return SAGE_ERR_NOT_FOUND;
    if (count > r->cfg.max_particles)
        return SAGE_ERR_LIMIT;
    {
        uint32_t w = (uint32_t)((float)v->width * r->cfg.liquid_layer_scale + .5f);
        uint32_t h = (uint32_t)((float)v->height * r->cfg.liquid_layer_scale + .5f);
        if (!w) w = 1;
        if (!h) h = 1;
        if (w > 4096) w = 4096;
        if (h > 4096) h = 4096;
        res = ensure_liquid(r, w, h);
        if (res != SAGE_OK)
            return res;
    }
    if (gpu_particles) {
        FluidSplatPush push;
        float tan_half = tanf(v->fov_y_radians * .5f);
        if (!(tan_half > 1e-4f)) tan_half = .4663f;
        memset(&push, 0, sizeof(push));
        memcpy(push.view_proj, vp, sizeof(push.view_proj));
        push.params[0] = (float)r->liquid_w;
        push.params[1] = (float)r->liquid_h;
        push.params[2] = (float)count;
        push.params[3] = (float)r->liquid_h * .5f / tan_half;
        push.params2[0] = world_cfg.spacing_m;
        push.params2[1] = world_cfg.spacing_m * world_cfg.spacing_m * world_cfg.spacing_m;
        push.params2[2] = 4096.0f;
        push.params2[3] = 0.0f;
        if (sage_gpu_cmd_bind_pipeline(r->gpu, r->pipe_splat) != SAGE_OK)
            return SAGE_ERR_RENDER;
        if (sage_gpu_cmd_bind_storage_buffer(r->gpu, 0, gpu_particles) != SAGE_OK ||
            sage_gpu_cmd_bind_storage_buffer(r->gpu, 1, r->liquid_depth) != SAGE_OK ||
            sage_gpu_cmd_bind_storage_buffer(r->gpu, 2, r->liquid_thick) != SAGE_OK)
            return SAGE_ERR_RENDER;
        if (sage_gpu_cmd_push_constants(r->gpu, &push, sizeof(push)) != SAGE_OK ||
            sage_gpu_cmd_dispatch(r->gpu, (r->liquid_w * r->liquid_h + 63u) / 64u, 1u, 1u) != SAGE_OK ||
            sage_gpu_cmd_memory_barrier(r->gpu) != SAGE_OK)
            return SAGE_ERR_RENDER;
        push.params2[3] = 1.0f;
        if (sage_gpu_cmd_push_constants(r->gpu, &push, sizeof(push)) != SAGE_OK ||
            sage_gpu_cmd_dispatch(r->gpu, (count + 63u) / 64u, 1u, 1u) != SAGE_OK ||
            sage_gpu_cmd_memory_barrier(r->gpu) != SAGE_OK)
            return SAGE_ERR_RENDER;
        r->stats.compute_dispatches += 2;
        *out_gpu = 1;
    } else if (particles) {
        cpu_splat_liquid(r, particles, count, world_cfg.spacing_m, vp, v);
        if (sage_gpu_buffer_upload(r->gpu, r->liquid_depth, 0, r->cpu_depth,
                                   (uint64_t)r->liquid_w * r->liquid_h * 4u) != SAGE_OK ||
            sage_gpu_buffer_upload(r->gpu, r->liquid_thick, 0, r->cpu_thick,
                                   (uint64_t)r->liquid_w * r->liquid_h * 4u) != SAGE_OK)
            return SAGE_ERR_RENDER;
        *out_gpu = 0;
    } else {
        return SAGE_ERR_NOT_FOUND;
    }
    *out_particles = count;
    return SAGE_OK;
}

static SageResult draw_gas(SageFluidRender *r, float origin[3], float voxel[3], uint32_t dims[3],
                           float *ambient) {
    SageFluidGasInfo info;
    size_t cells;
    if (!r->gas_world)
        return SAGE_ERR_NOT_FOUND;
    if (sage_fluid_gas_info(r->gas_world, &info) != SAGE_OK)
        return SAGE_ERR_NOT_FOUND;
    cells = (size_t)info.dimensions[0] * info.dimensions[1] * info.dimensions[2];
    if (!cells || cells > r->cfg.max_gas_cells)
        return SAGE_ERR_LIMIT;
    if (ensure_gas(r, cells) != SAGE_OK)
        return SAGE_ERR_NOMEM;
    if (info.steps != r->gas_steps || memcmp(info.dimensions, r->gas_dims, sizeof(r->gas_dims))) {
        if (sage_fluid_gas_copy(r->gas_world, r->cpu_gas, cells) != SAGE_OK)
            return SAGE_ERR_RENDER;
        if (sage_gpu_buffer_upload(r->gpu, r->gas_buf, 0, r->cpu_gas,
                                   (uint64_t)cells * 2u * 4u) != SAGE_OK)
            return SAGE_ERR_RENDER;
        memcpy(r->gas_dims, info.dimensions, sizeof(r->gas_dims));
        r->gas_steps = info.steps;
    }
    memcpy(origin, info.origin, 3 * sizeof(float));
    memcpy(voxel, info.voxel_size_m, 3 * sizeof(float));
    memcpy(dims, info.dimensions, 3 * sizeof(uint32_t));
    *ambient = info.ambient_temperature_k;
    r->stats.gas_cells = (uint32_t)cells;
    return SAGE_OK;
}

static SageResult draw_volume(SageFluidRender *r, float origin[3], float voxel[3],
                              uint32_t dims[3], float *ambient) {
    SageVolumeInfo info;
    uint32_t d[3];
    size_t cells;
    if (!r->volume)
        return SAGE_ERR_NOT_FOUND;
    sage_volume_info(r->volume, &info);
    if (!info.ready || r->volume_mip >= info.mip_levels)
        return SAGE_ERR_NOT_FOUND;
    for (int k = 0; k < 3; ++k) {
        d[k] = (info.dimensions[k] + ((1u << r->volume_mip) - 1u)) >> r->volume_mip;
    }
    cells = (size_t)d[0] * d[1] * d[2];
    if (!cells || cells > r->cfg.max_volume_cells)
        return SAGE_ERR_LIMIT;
    if (ensure_cin(r, cells) != SAGE_OK)
        return SAGE_ERR_NOMEM;
    if (!r->volume_valid || info.frame_a != r->volume_frame_a ||
        info.frame_b != r->volume_frame_b || info.frame_blend != r->volume_blend) {
        if (sage_volume_copy_dense(r->volume, r->volume_mip, r->cpu_volume_samples, cells) !=
            SAGE_OK)
            return SAGE_ERR_RENDER;
        for (size_t i = 0; i < cells; ++i) {
            r->cpu_cin[2 * i] = r->cpu_volume_samples[i].density;
            r->cpu_cin[2 * i + 1] = r->cpu_volume_samples[i].temperature_k;
        }
        if (sage_gpu_buffer_upload(r->gpu, r->cin_buf, 0, r->cpu_cin,
                                   (uint64_t)cells * 2u * 4u) != SAGE_OK)
            return SAGE_ERR_RENDER;
        r->volume_frame_a = info.frame_a;
        r->volume_frame_b = info.frame_b;
        r->volume_blend = info.frame_blend;
        r->volume_valid = 1;
    }
    for (int k = 0; k < 3; ++k) {
        origin[k] = info.origin[k];
        voxel[k] = info.voxel_size_m * (float)(1u << r->volume_mip);
        dims[k] = d[k];
    }
    *ambient = 293.15f;
    r->stats.volume_cells = (uint32_t)cells;
    return SAGE_OK;
}

/* M20.5: Vibrant .vbr tier-3 path. The vendored vibrant::vk renderer streams the
 * current frame pair through SAGE's borrowed device and records its HDDA march
 * into the open frame command buffer, writing a premultiplied RGBA16F image that
 * the compose pass blends over the scene color. */
static SageResult draw_volume_vibrant(SageFluidRender *r, SageGpuTexture scene_depth,
                                      const SageFluidRenderView *v) {
    SageVolumeInfo info;
    if (!r->volume || sage_volume_player_backend(r->volume) != SAGE_VOLUME_VIBRANT)
        return SAGE_ERR_NOT_FOUND;
    sage_volume_info(r->volume, &info);
    if (!info.ready)
        return SAGE_ERR_NOT_FOUND;
    if (!r->vib_gpu) {
        SageVolumeVibrantGpuConfig cfg;
        if (r->vib_failed)
            return SAGE_ERR_NOT_FOUND;
        if (sage_volume_vibrant_gpu_config_default(&cfg, r->volume) != SAGE_OK) {
            r->vib_failed = 1;
            return SAGE_ERR_NOT_FOUND;
        }
        if (r->vib_tuning_set) {
            cfg.sigma_scale = r->vib_tuning.sigma_scale;
            cfg.albedo = r->vib_tuning.albedo;
            cfg.ambient = r->vib_tuning.ambient;
            cfg.history_blend = r->vib_tuning.history_blend;
            cfg.shadow_dim = r->vib_tuning.shadow_dim;
            if (r->vib_tuning.memory_budget_bytes)
                cfg.memory_budget_bytes = r->vib_tuning.memory_budget_bytes;
        }
        r->vib_gpu = sage_volume_vibrant_gpu_create(r->gpu, r->volume, &cfg);
        if (!r->vib_gpu) {
            r->vib_failed = 1;
            return SAGE_ERR_NOT_FOUND;
        }
    }
    if (!r->vib_tex || r->vib_w != (uint32_t)v->width || r->vib_h != (uint32_t)v->height) {
        SageGpuTextureDesc td;
        if (r->vib_tex) {
            sage_gpu_texture_destroy(r->gpu, r->vib_tex);
            r->vib_tex = SAGE_GPU_INVALID_HANDLE;
        }
        memset(&td, 0, sizeof(td));
        td.width = (uint32_t)v->width;
        td.height = (uint32_t)v->height;
        td.mip_levels = 1;
        td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_STORAGE |
                   SAGE_GPU_TEXTURE_TRANSFER_DST;
        if (sage_gpu_texture_create(r->gpu, &td, &r->vib_tex) != SAGE_OK) {
            r->vib_tex = SAGE_GPU_INVALID_HANDLE;
            r->vib_failed = 1;
            return SAGE_ERR_NOT_FOUND;
        }
        r->vib_w = td.width;
        r->vib_h = td.height;
    }
    r->stats.volume_cells = 0; /* sparse bricks, not a dense grid */
    {
        SageResult res =
            sage_volume_vibrant_gpu_draw(r->vib_gpu, r->volume, scene_depth, r->vib_tex, v);
        if (res == SAGE_OK)
            sage_volume_vibrant_gpu_get_stats(r->vib_gpu, &r->vib_stats);
        return res;
    }
}

SageResult sage_fluid_render_draw(SageFluidRender *r, SageGpuTexture scene_color,
                                  SageGpuTexture scene_depth, SageGpuTexture out_color,
                                  const SageFluidRenderView *view) {
    FluidViewUbo u;
    SageFluidRenderView v;
    float vp[16];
    uint32_t particles = 0, gas_dims[3] = {1, 1, 1}, cin_dims[3] = {1, 1, 1};
    float gas_origin[3] = {0, 0, 0}, gas_voxel[3] = {1, 1, 1}, gas_ambient = 293.15f;
    float cin_origin[3] = {0, 0, 0}, cin_voxel[3] = {1, 1, 1}, cin_ambient = 293.15f;
    int32_t liquid_gpu = 0, has_liquid = 0, has_gas = 0, has_volume = 0, has_vib = 0;
    float ior, f0;
    SageGpuRenderPassBegin rpb;

    if (!r || !view || !scene_color || !scene_depth || !out_color)
        return SAGE_ERR_ARGUMENT;
    v = *view;
    if (v.width <= 0) v.width = 960;
    if (v.height <= 0) v.height = 540;
    memcpy(vp, v.view_proj, sizeof(vp));
    r->stats.draw_calls = 0;
    r->stats.compute_dispatches = 0;
    r->stats.liquid_particles = 0;
    r->stats.gas_cells = 0;
    r->stats.volume_cells = 0;
    r->stats.liquid_width = 0;
    r->stats.liquid_height = 0;
    r->stats.liquid_gpu = 0;

    if (draw_liquid(r, &v, vp, &particles, &liquid_gpu) == SAGE_OK) {
        has_liquid = 1;
        r->stats.liquid_particles = particles;
        r->stats.liquid_width = r->liquid_w;
        r->stats.liquid_height = r->liquid_h;
        r->stats.liquid_gpu = liquid_gpu;
    }
    if (draw_gas(r, gas_origin, gas_voxel, gas_dims, &gas_ambient) == SAGE_OK)
        has_gas = 1;
    if (r->volume && sage_volume_player_backend(r->volume) == SAGE_VOLUME_VIBRANT) {
        if (draw_volume_vibrant(r, scene_depth, &v) == SAGE_OK) {
            has_volume = 1;
            has_vib = 1;
        } else if (draw_volume(r, cin_origin, cin_voxel, cin_dims, &cin_ambient) == SAGE_OK) {
            /* Emergency CPU-dense fallback for .vbr when the GPU path fails. */
            has_volume = 1;
        }
    } else if (draw_volume(r, cin_origin, cin_voxel, cin_dims, &cin_ambient) == SAGE_OK) {
        has_volume = 1;
    }
    if (!has_liquid && !has_gas && !has_volume)
        return SAGE_ERR_NOT_FOUND;

    /* Render passes with LOAD_OP_LOAD assume sampled initial layouts. Sources
     * may currently be COLOR/DEPTH attachment layouts (e.g. after a readback or
     * an earlier pass); transition them once so the pass descriptors and the
     * actual layouts agree (VUID-vkCmdDraw-None-09600). */
    (void)sage_gpu_texture_transition_for_sampling(r->gpu, scene_color);
    (void)sage_gpu_texture_transition_for_sampling(r->gpu, scene_depth);
    (void)sage_gpu_texture_transition_for_sampling(r->gpu, out_color);

    memset(&u, 0, sizeof(u));
    memcpy(u.view_proj, vp, sizeof(u.view_proj));
    u.camera_pos[0] = v.camera_position[0];
    u.camera_pos[1] = v.camera_position[1];
    u.camera_pos[2] = v.camera_position[2];
    u.camera_pos[3] = v.time_seconds;
    u.camera_forward[0] = v.camera_forward[0];
    u.camera_forward[1] = v.camera_forward[1];
    u.camera_forward[2] = v.camera_forward[2];
    u.camera_forward[3] = tanf(v.fov_y_radians * .5f);
    u.camera_right[0] = v.camera_right[0];
    u.camera_right[1] = v.camera_right[1];
    u.camera_right[2] = v.camera_right[2];
    u.camera_right[3] = v.aspect;
    u.camera_up[0] = v.camera_up[0];
    u.camera_up[1] = v.camera_up[1];
    u.camera_up[2] = v.camera_up[2];
    u.camera_up[3] = v.near_plane;
    u.sun_dir[0] = v.sun_direction[0];
    u.sun_dir[1] = v.sun_direction[1];
    u.sun_dir[2] = v.sun_direction[2];
    u.sun_dir[3] = v.far_plane;
    u.sun_color[0] = v.sun_color[0];
    u.sun_color[1] = v.sun_color[1];
    u.sun_color[2] = v.sun_color[2];
    u.sun_color[3] = v.sun_intensity;
    u.sky_zenith[0] = v.sky_zenith[0];
    u.sky_zenith[1] = v.sky_zenith[1];
    u.sky_zenith[2] = v.sky_zenith[2];
    u.sky_horizon[0] = v.sky_horizon[0];
    u.sky_horizon[1] = v.sky_horizon[1];
    u.sky_horizon[2] = v.sky_horizon[2];

    ior = (has_liquid && r->has_liquid_mat) ? r->liquid_mat.ior : 1.333f;
    if (!(ior >= 1.0f)) ior = 1.333f;
    f0 = (ior - 1.0f) / (ior + 1.0f);
    f0 *= f0;
    u.liquid_base[0] = has_liquid ? r->liquid_mat.base_color[0] * r->liquid_mat.base_weight : 1.0f;
    u.liquid_base[1] = has_liquid ? r->liquid_mat.base_color[1] * r->liquid_mat.base_weight : 1.0f;
    u.liquid_base[2] = has_liquid ? r->liquid_mat.base_color[2] * r->liquid_mat.base_weight : 1.0f;
    u.liquid_base[3] = ior;
    if (has_liquid && r->has_liquid_mat)
        memcpy(u.liquid_atten, r->liquid_mat.attenuation_color, 3 * sizeof(float));
    else {
        u.liquid_atten[0] = u.liquid_atten[1] = u.liquid_atten[2] = 1.0f;
    }
    u.liquid_atten[3] = (has_liquid && r->liquid_mat.attenuation_distance_m > 0)
                            ? r->liquid_mat.attenuation_distance_m
                            : 1e9f;
    u.liquid_params[0] = f0;
    u.liquid_params[1] = has_liquid ? r->liquid_mat.roughness : .02f;
    u.liquid_params[2] = .06f;
    u.liquid_params[3] = 4096.0f;
    u.liquid_size[0] = (float)(has_liquid ? r->liquid_w : 0);
    u.liquid_size[1] = (float)(has_liquid ? r->liquid_h : 0);
    u.liquid_size[2] = has_liquid ? 1.0f / (float)r->liquid_w : 0.0f;
    u.liquid_size[3] = has_liquid ? 1.0f / (float)r->liquid_h : 0.0f;

    u.gas_origin[0] = gas_origin[0];
    u.gas_origin[1] = gas_origin[1];
    u.gas_origin[2] = gas_origin[2];
    u.gas_origin[3] = has_gas ? 1.0f : 0.0f;
    memcpy(u.gas_voxel, gas_voxel, 3 * sizeof(float));
    u.gas_voxel[3] = gas_ambient;
    u.gas_dims[0] = (float)gas_dims[0];
    u.gas_dims[1] = (float)gas_dims[1];
    u.gas_dims[2] = (float)gas_dims[2];
    u.cin_origin[0] = cin_origin[0];
    u.cin_origin[1] = cin_origin[1];
    u.cin_origin[2] = cin_origin[2];
    u.cin_origin[3] = has_volume ? 1.0f : 0.0f;
    memcpy(u.cin_voxel, cin_voxel, 3 * sizeof(float));
    u.cin_voxel[3] = cin_ambient;
    u.cin_dims[0] = (float)cin_dims[0];
    u.cin_dims[1] = (float)cin_dims[1];
    u.cin_dims[2] = (float)cin_dims[2];
    u.vol_params[0] = r->cfg.volume_extinction;
    u.vol_params[1] = r->cfg.volume_emission;
    u.vol_params[2] = r->cfg.volume_step_scale;
    u.vol_params[3] = has_vib ? 1.0f : 0.0f;
    u.flags[0] = has_liquid ? 1.0f : 0.0f;
    u.flags[1] = has_gas ? 1.0f : 0.0f;
    u.flags[2] = has_volume ? 1.0f : 0.0f;
    u.flags[3] = v.exposure;

    if (sage_gpu_buffer_upload(r->gpu, r->ubo, 0, &u, sizeof(u)) != SAGE_OK)
        return SAGE_ERR_RENDER;

    memset(&rpb, 0, sizeof(rpb));
    rpb.render_pass = r->rp_compose;
    rpb.color_texture_count = 1u;
    rpb.color_textures[0] = out_color;
    rpb.width = v.width;
    rpb.height = v.height;
    if (sage_gpu_cmd_begin_render_pass(r->gpu, &rpb) != SAGE_OK)
        return SAGE_ERR_RENDER;
    if (sage_gpu_cmd_bind_pipeline(r->gpu, r->pipe_compose) != SAGE_OK ||
        sage_gpu_cmd_bind_uniform_buffer(r->gpu, 0, r->ubo) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(r->gpu, 1, scene_color, r->samp_nearest) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(r->gpu, 2, scene_depth, r->samp_nearest) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(r->gpu, 3, has_vib ? r->vib_tex : scene_color,
                                  r->samp_nearest) != SAGE_OK ||
        sage_gpu_cmd_bind_storage_buffer(r->gpu, 4, has_liquid ? r->liquid_depth : r->dummy) !=
            SAGE_OK ||
        sage_gpu_cmd_bind_storage_buffer(r->gpu, 5, has_liquid ? r->liquid_thick : r->dummy) !=
            SAGE_OK ||
        sage_gpu_cmd_bind_storage_buffer(r->gpu, 6, has_gas ? r->gas_buf : r->dummy) != SAGE_OK ||
        sage_gpu_cmd_bind_storage_buffer(r->gpu, 7,
                                         has_volume && !has_vib ? r->cin_buf : r->dummy) !=
            SAGE_OK ||
        sage_gpu_cmd_draw(r->gpu, 3u, 1u, 0u, 0u) != SAGE_OK ||
        sage_gpu_cmd_end_render_pass(r->gpu) != SAGE_OK) {
        (void)sage_gpu_cmd_end_render_pass(r->gpu);
        return SAGE_ERR_RENDER;
    }
    r->stats.draw_calls++;
    r->stats.gpu_bytes = r->ubo_bytes + r->liquid_depth_bytes + r->liquid_thick_bytes +
                         r->gas_buf_bytes + r->cin_buf_bytes + r->dummy_bytes;
    r->stats.host_bytes = sizeof(*r) + r->cpu_liquid_pixels * 8u +
                          (r->cpu_gas_cells + r->cpu_cin_cells) * 8u +
                          r->cpu_cin_cells * sizeof(SageVolumeSample);
    return SAGE_OK;
}

void sage_fluid_render_get_stats(const SageFluidRender *r, SageFluidRenderStats *stats) {
    if (!stats)
        return;
    memset(stats, 0, sizeof(*stats));
    if (r)
        *stats = r->stats;
}

void sage_fluid_render_get_volume_stats(const SageFluidRender *r,
                                        SageFluidRenderVolumeStats *stats) {
    if (!stats)
        return;
    memset(stats, 0, sizeof(*stats));
    if (!r || !r->volume)
        return;
    stats->backend = sage_volume_player_backend(r->volume);
    if (stats->backend == SAGE_VOLUME_VIBRANT) {
        stats->frame_index = r->vib_stats.frame_index;
        stats->leaf_count = r->vib_stats.leaf_count;
        stats->payload_bytes = r->vib_stats.payload_bytes;
        stats->gpu_bytes = r->vib_stats.gpu_bytes;
    } else {
        stats->dense_cells = r->stats.volume_cells;
    }
}
