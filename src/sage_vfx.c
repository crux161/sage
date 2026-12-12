/*
 * SAGE M12 VFX, Projected Decals, Buoyant Water & Pre-Fractured Destruction (sage_vfx.c).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe.
 */
#include "sage/sage_vfx.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct VfxParticlePush {
    float dt;
    float wind_x;
    float wind_z;
    uint32_t count;
} VfxParticlePush;

struct SageVfxWorld {
    SageAllocator allocator;
    SageWaterConfig water;
    SageSweWorld *shallow_water;
    SageMaterial3D shallow_material;
    float sim_time_s;
    float wave_scale;
    uint32_t rng;

    SageVfxParticle particles[SAGE_VFX_MAX_PARTICLES];
    uint32_t particle_cursor;

    SageVfxDecal decals[SAGE_VFX_MAX_DECALS];
    uint32_t decal_cursor;
    /* M25 procedural decal art in a renderer's atlas (index = SageDecalKind). */
    const SageRender3D* decal_image_owner;
    SageR3dDecalImage decal_images[4];

    SageFractureProp props[SAGE_VFX_MAX_FRACTURE_PROPS];
    uint32_t next_prop_id;

    /* Optional GPU compute particle integrator */
    SageGpuDevice* gpu;
    SageGpuShader comp_sh;
    SageGpuPipeline comp_pipe;
    SageGpuBuffer comp_buf;
    int32_t gpu_compute_ready;

    SageVfxStats stats;
};

static uint32_t vfx_rand(uint32_t* s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x ? x : 0xA511E9B3u;
    return *s;
}

static float vfx_rand01(uint32_t* s) {
    return (float)(vfx_rand(s) & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

static float vfx_rand_signed(uint32_t* s) {
    return vfx_rand01(s) * 2.0f - 1.0f;
}

static float vfx_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

SageWaterConfig sage_water_config_default(void) {
    SageWaterConfig w;
    memset(&w, 0, sizeof(w));
    w.enabled = 1;
    w.bounds_min_xz[0] = -28.0f;
    w.bounds_min_xz[1] = -46.0f;
    w.bounds_max_xz[0] =  28.0f;
    w.bounds_max_xz[1] = -18.0f;
    w.base_level_y = 0.25f;
    w.wave_amplitude_m = 0.22f;
    w.density_kg_m3 = 1000.0f;
    w.linear_drag = 2.4f;
    w.angular_drag = 1.8f;
    return w;
}

SageVfxWorld* sage_vfx_create(const SageWaterConfig* water_cfg,
                              const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageVfxWorld* vfx = (SageVfxWorld*)sage_calloc(&alloc, 1u, sizeof(*vfx));
    if (!vfx) return NULL;
    vfx->allocator = alloc;
    vfx->water = water_cfg ? *water_cfg : sage_water_config_default();
    vfx->wave_scale = 1.0f;
    vfx->rng = 0x5A6E0012u;
    vfx->next_prop_id = 1u;
    return vfx;
}

void sage_vfx_destroy(SageVfxWorld* vfx) {
    if (!vfx) return;
    if (vfx->gpu) {
        if (vfx->comp_pipe) sage_gpu_pipeline_destroy(vfx->gpu, vfx->comp_pipe);
        if (vfx->comp_buf) sage_gpu_buffer_destroy(vfx->gpu, vfx->comp_buf);
        if (vfx->comp_sh) sage_gpu_shader_destroy(vfx->gpu, vfx->comp_sh);
    }
    SageAllocator alloc = vfx->allocator;
    sage_free(&alloc, vfx);
}

/* CPU Ink compute callback matching shaders/sage_vfx_particles.comp */
static void vfx_ink_particle_compute(uint32_t gx, uint32_t gy, uint32_t gz,
                                     void* const* storage_buffers,
                                     const uint64_t* storage_sizes,
                                     uint32_t storage_count,
                                     const void* push_constants,
                                     uint32_t push_constant_size,
                                     const void* user_data) {
    (void)gy; (void)gz; (void)user_data;
    if (storage_count < 1u || !storage_buffers[0] || !push_constants ||
        push_constant_size < sizeof(VfxParticlePush)) return;
    const VfxParticlePush* pc = (const VfxParticlePush*)push_constants;
    SageVfxParticle* items = (SageVfxParticle*)storage_buffers[0];
    uint32_t max_n = (uint32_t)(storage_sizes[0] / sizeof(SageVfxParticle));
    uint32_t base = gx * 64u;
    for (uint32_t k = 0u; k < 64u; ++k) {
        uint32_t idx = base + k;
        if (idx >= pc->count || idx >= max_n) break;
        SageVfxParticle* p = &items[idx];
        float kind = p->size_kind_g[1];
        if (kind < 0.5f) continue;
        p->pos_age[3] += pc->dt;
        if (p->pos_age[3] >= p->vel_life[3]) {
            p->size_kind_g[1] = 0.0f;
            continue;
        }
        float g = -9.81f * p->size_kind_g[2];
        float drag = 1.0f - p->size_kind_g[3] * pc->dt;
        if (drag < 0.0f) drag = 0.0f;
        p->vel_life[1] += g * pc->dt;
        p->vel_life[0] = (p->vel_life[0] + pc->wind_x * 0.15f * pc->dt) * drag;
        p->vel_life[2] = (p->vel_life[2] + pc->wind_z * 0.15f * pc->dt) * drag;
        p->pos_age[0] += p->vel_life[0] * pc->dt;
        p->pos_age[1] += p->vel_life[1] * pc->dt;
        p->pos_age[2] += p->vel_life[2] * pc->dt;
        if (p->pos_age[1] < 0.05f) {
            if (kind > 2.5f && kind < 3.5f) {
                p->pos_age[1] = 0.05f;
                p->vel_life[1] = fabsf(p->vel_life[1]) * 0.45f;
                p->vel_life[0] *= 0.72f;
                p->vel_life[2] *= 0.72f;
            } else if (kind < 1.5f) {
                p->size_kind_g[1] = 0.0f;
            } else {
                p->pos_age[1] = 0.05f;
                p->vel_life[1] = 0.0f;
            }
        }
    }
}

SageResult sage_vfx_init_compute(SageVfxWorld* vfx,
                                 SageGpuDevice* gpu,
                                 const SageShaderAssetView* particle_comp) {
    if (!vfx || !gpu) return SAGE_ERR_ARGUMENT;
    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    if (!info.has_compute || info.present_mode == SAGE_GPU_PRESENT_SWAPCHAIN) {
        return SAGE_ERR_ARGUMENT;
    }

    vfx->gpu = gpu;
    SageGpuShaderDesc sd;
    memset(&sd, 0, sizeof(sd));
    if (particle_comp && particle_comp->spirv_word_count > 0u) {
        if (sage_asset_fill_gpu_shader_desc(particle_comp, NULL, NULL, &sd) != SAGE_OK) {
            return SAGE_ERR_ARGUMENT;
        }
    } else {
        sd.stage = SAGE_GPU_STAGE_COMPUTE;
        sd.entry_point = "main";
    }
    sd.ink_compute_fn = vfx_ink_particle_compute;
    if (sage_gpu_shader_create(gpu, &sd, &vfx->comp_sh) != SAGE_OK) return SAGE_ERR_RENDER;

    SageGpuBufferDesc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size_bytes = sizeof(vfx->particles);
    bd.usage = SAGE_GPU_BUFFER_STORAGE;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    if (sage_gpu_buffer_create(gpu, &bd, &vfx->comp_buf) != SAGE_OK) return SAGE_ERR_RENDER;

    SageGpuComputePipelineDesc cpd;
    memset(&cpd, 0, sizeof(cpd));
    cpd.compute_shader = vfx->comp_sh;
    cpd.push_constant_size = sizeof(VfxParticlePush);
    cpd.storage_buffer_count = 1u;
    if (sage_gpu_compute_pipeline_create(gpu, &cpd, &vfx->comp_pipe) != SAGE_OK) return SAGE_ERR_RENDER;

    vfx->gpu_compute_ready = 1;
    return SAGE_OK;
}

/* =========================================================================
 * Particles & Decals
 * =========================================================================*/
void sage_vfx_spawn_particle(SageVfxWorld* vfx,
                             SageParticleKind kind,
                             const float pos[3],
                             const float vel[3],
                             const float color_rgba[4],
                             float size_m,
                             float lifetime_s) {
    if (!vfx || kind == SAGE_PARTICLE_NONE || !pos || !vel) return;
    SageVfxParticle* p = &vfx->particles[vfx->particle_cursor];
    vfx->particle_cursor = (vfx->particle_cursor + 1u) % SAGE_VFX_MAX_PARTICLES;

    p->pos_age[0] = pos[0]; p->pos_age[1] = pos[1]; p->pos_age[2] = pos[2]; p->pos_age[3] = 0.0f;
    p->vel_life[0] = vel[0]; p->vel_life[1] = vel[1]; p->vel_life[2] = vel[2];
    p->vel_life[3] = lifetime_s > 0.05f ? lifetime_s : 0.8f;
    if (color_rgba) memcpy(p->color_rgba, color_rgba, sizeof(float) * 4u);
    else { p->color_rgba[0] = 1.0f; p->color_rgba[1] = 1.0f; p->color_rgba[2] = 1.0f; p->color_rgba[3] = 1.0f; }

    p->size_kind_g[0] = size_m > 0.02f ? size_m : 0.12f;
    p->size_kind_g[1] = (float)kind;
    if (kind == SAGE_PARTICLE_TIRE_SMOKE) {
        p->size_kind_g[2] = -0.18f; /* buoyant rising smoke */
        p->size_kind_g[3] = 1.8f;
    } else if (kind == SAGE_PARTICLE_RAIN) {
        p->size_kind_g[2] = 0.25f;
        p->size_kind_g[3] = 0.05f;
    } else if (kind == SAGE_PARTICLE_SPARK) {
        p->size_kind_g[2] = 1.15f;
        p->size_kind_g[3] = 0.35f;
    } else {
        p->size_kind_g[2] = 1.0f;
        p->size_kind_g[3] = 0.45f;
    }
    vfx->stats.total_particles_spawned++;
}

void sage_vfx_emit_sparks(SageVfxWorld* vfx,
                          const float pos[3],
                          const float normal[3],
                          uint32_t count,
                          float speed_mps) {
    if (!vfx || !pos) return;
    float nx = normal ? normal[0] : 0.0f;
    float ny = normal ? normal[1] : 1.0f;
    float nz = normal ? normal[2] : 0.0f;
    float spd = speed_mps > 0.5f ? speed_mps : 6.0f;
    const float col[4] = { 1.0f, 0.78f, 0.22f, 1.0f };
    for (uint32_t i = 0u; i < count; ++i) {
        float vel[3] = {
            (nx + vfx_rand_signed(&vfx->rng) * 0.9f) * spd * (0.5f + vfx_rand01(&vfx->rng) * 0.7f),
            (ny + 0.4f + vfx_rand01(&vfx->rng) * 0.8f) * spd * 0.7f,
            (nz + vfx_rand_signed(&vfx->rng) * 0.9f) * spd * (0.5f + vfx_rand01(&vfx->rng) * 0.7f)
        };
        sage_vfx_spawn_particle(vfx, SAGE_PARTICLE_SPARK, pos, vel, col,
                                0.09f + vfx_rand01(&vfx->rng) * 0.06f,
                                0.35f + vfx_rand01(&vfx->rng) * 0.40f);
    }
}

void sage_vfx_emit_tire_smoke(SageVfxWorld* vfx,
                              const float wheel_pos[3],
                              const float vel[3],
                              float slip_intensity) {
    if (!vfx || !wheel_pos || slip_intensity <= 0.05f) return;
    uint32_t n = slip_intensity > 0.6f ? 3u : 1u;
    const float col[4] = { 0.78f, 0.80f, 0.84f, vfx_clampf(0.45f + slip_intensity * 0.4f, 0.0f, 0.9f) };
    for (uint32_t i = 0u; i < n; ++i) {
        float p[3] = {
            wheel_pos[0] + vfx_rand_signed(&vfx->rng) * 0.22f,
            wheel_pos[1] + 0.14f,
            wheel_pos[2] + vfx_rand_signed(&vfx->rng) * 0.22f
        };
        float v[3] = {
            (vel ? vel[0] * 0.15f : 0.0f) + vfx_rand_signed(&vfx->rng) * 0.9f,
            0.9f + vfx_rand01(&vfx->rng) * 1.1f,
            (vel ? vel[2] * 0.15f : 0.0f) + vfx_rand_signed(&vfx->rng) * 0.9f
        };
        sage_vfx_spawn_particle(vfx, SAGE_PARTICLE_TIRE_SMOKE, p, v, col,
                                0.32f + slip_intensity * 0.25f,
                                0.75f + vfx_rand01(&vfx->rng) * 0.55f);
    }
}

void sage_vfx_emit_splash(SageVfxWorld* vfx, const float pos[3], float intensity) {
    if (!vfx || !pos) return;
    uint32_t n = (uint32_t)(4.0f + vfx_clampf(intensity, 0.2f, 2.0f) * 6.0f);
    const float col[4] = { 0.72f, 0.88f, 0.98f, 0.85f };
    for (uint32_t i = 0u; i < n; ++i) {
        float ang = vfx_rand01(&vfx->rng) * (float)(2.0 * M_PI);
        float rad = (1.2f + vfx_rand01(&vfx->rng) * 2.5f) * vfx_clampf(intensity, 0.3f, 2.0f);
        float v[3] = {
            cosf(ang) * rad,
            (2.2f + vfx_rand01(&vfx->rng) * 3.0f) * vfx_clampf(intensity, 0.3f, 2.0f),
            sinf(ang) * rad
        };
        sage_vfx_spawn_particle(vfx, SAGE_PARTICLE_SPLASH, pos, v, col,
                                0.16f + vfx_rand01(&vfx->rng) * 0.14f,
                                0.55f + vfx_rand01(&vfx->rng) * 0.45f);
    }
}

void sage_vfx_add_decal(SageVfxWorld* vfx,
                        SageDecalKind kind,
                        const float pos[3],
                        float yaw_rad,
                        float width_m,
                        float length_m,
                        const float color_rgba[4],
                        float ttl_seconds) {
    if (!vfx || !pos) return;
    SageVfxDecal* d = &vfx->decals[vfx->decal_cursor];
    vfx->decal_cursor = (vfx->decal_cursor + 1u) % SAGE_VFX_MAX_DECALS;
    d->active = 1;
    d->kind = kind;
    d->pos[0] = pos[0];
    d->pos[1] = pos[1];
    d->pos[2] = pos[2];
    d->yaw_rad = yaw_rad;
    d->size_xz[0] = width_m > 0.05f ? width_m : 0.35f;
    d->size_xz[1] = length_m > 0.05f ? length_m : 0.85f;
    if (color_rgba) {
        memcpy(d->color_rgba, color_rgba, sizeof(float) * 4u);
    } else if (kind == SAGE_DECAL_SKID) {
        d->color_rgba[0] = 0.08f; d->color_rgba[1] = 0.08f; d->color_rgba[2] = 0.09f; d->color_rgba[3] = 0.85f;
    } else if (kind == SAGE_DECAL_IMPACT) {
        d->color_rgba[0] = 0.16f; d->color_rgba[1] = 0.14f; d->color_rgba[2] = 0.12f; d->color_rgba[3] = 0.90f;
    } else {
        d->color_rgba[0] = 0.14f; d->color_rgba[1] = 0.24f; d->color_rgba[2] = 0.34f; d->color_rgba[3] = 0.55f;
    }
    d->age_s = 0.0f;
    d->ttl_s = ttl_seconds > 0.2f ? ttl_seconds : 18.0f;
    vfx->stats.total_decals_spawned++;
}

/* =========================================================================
 * Multi-Wave Buoyant Water Surface
 * =========================================================================*/
void sage_vfx_bind_shallow_water(SageVfxWorld *vfx, SageSweWorld *water, const SageMaterial3D *material) {
    if (!vfx) return;
    vfx->shallow_water=water;
    vfx->shallow_material=material?*material:sage_r3d_material_default();
    if (!material) {
        vfx->shallow_material.base_color[0]=0.06f;
        vfx->shallow_material.base_color[1]=0.28f;
        vfx->shallow_material.base_color[2]=0.44f;
        vfx->shallow_material.metallic=0.15f;
        vfx->shallow_material.roughness=0.12f;
    }
}

int32_t sage_vfx_in_water_bounds(const SageVfxWorld* vfx, float wx, float wz) {
    if (vfx && vfx->shallow_water) {
        SageSweSample sample;
        return sage_swe_sample(vfx->shallow_water,wx,wz,&sample)==SAGE_OK;
    }
    if (!vfx || !vfx->water.enabled) return 0;
    return (wx >= vfx->water.bounds_min_xz[0] && wx <= vfx->water.bounds_max_xz[0] &&
            wz >= vfx->water.bounds_min_xz[1] && wz <= vfx->water.bounds_max_xz[1]) ? 1 : 0;
}

float sage_vfx_water_height(const SageVfxWorld* vfx, float wx, float wz) {
    if (vfx && vfx->shallow_water) {
        SageSweSample sample;
        return sage_swe_sample(vfx->shallow_water,wx,wz,&sample)==SAGE_OK?(float)sample.surface_m:-1e6f;
    }
    if (!vfx || !vfx->water.enabled) return -1e6f;
    float amp = vfx->water.wave_amplitude_m * vfx->wave_scale;
    float t = vfx->sim_time_s;
    float w1 = sinf(wx * 0.32f + wz * 0.18f + t * 2.1f) * 0.55f;
    float w2 = cosf(wx * -0.19f + wz * 0.41f + t * 2.8f) * 0.30f;
    float w3 = sinf((wx + wz) * 0.65f - t * 3.6f) * 0.15f;
    return vfx->water.base_level_y + amp * (w1 + w2 + w3);
}

void sage_vfx_water_normal(const SageVfxWorld* vfx, float wx, float wz, float out_n[3]) {
    if (!out_n) return;
    if (vfx && vfx->shallow_water) {
        SageSweSample sample = {0};
        sample.normal[1] = 1.0;
        (void)sage_swe_sample(vfx->shallow_water,wx,wz,&sample);
        for (int k=0;k<3;++k) out_n[k]=(float)sample.normal[k];
        return;
    }
    const float eps = 0.25f;
    float hx = sage_vfx_water_height(vfx, wx + eps, wz) - sage_vfx_water_height(vfx, wx - eps, wz);
    float hz = sage_vfx_water_height(vfx, wx, wz + eps) - sage_vfx_water_height(vfx, wx, wz - eps);
    float nx = -hx / (2.0f * eps);
    float ny = 1.0f;
    float nz = -hz / (2.0f * eps);
    float inv = 1.0f / sqrtf(nx * nx + ny * ny + nz * nz);
    out_n[0] = nx * inv; out_n[1] = ny * inv; out_n[2] = nz * inv;
}

int32_t sage_vfx_apply_buoyancy(SageVfxWorld* vfx,
                                SageWorld* ecs,
                                SagePhysicsWorld* physics,
                                SageEntity entity,
                                float body_volume_m3,
                                float dt_seconds) {
    if (!vfx || (!vfx->water.enabled && !vfx->shallow_water) || !ecs || !physics || dt_seconds <= 0.0f) return 0;
    const SageTransform* tf = sage_ecs_transform_get(ecs, entity);
    const SagePhysicsBody* pb = sage_ecs_physics_body_get(ecs, entity);
    if (!tf || !pb || pb->mass_kg <= 0.0f) return 0;
    if (!sage_vfx_in_water_bounds(vfx, tf->position_m[0], tf->position_m[2])) return 0;

    float half_h = pb->dimensions_m[1] > 0.05f ? pb->dimensions_m[1] : 0.5f;
    float surface_y = sage_vfx_water_height(vfx, tf->position_m[0], tf->position_m[2]);
    float bottom_y = tf->position_m[1] - half_h;
    if (bottom_y >= surface_y) return 0;

    float submerged = vfx_clampf((surface_y - bottom_y) / (2.0f * half_h), 0.0f, 1.0f);
    float vol = body_volume_m3 > 0.01f ? body_volume_m3 : (8.0f * pb->dimensions_m[0] * pb->dimensions_m[1] * pb->dimensions_m[2]);
    float water_velocity[3]={0,0,0};
    float water_density=vfx->water.density_kg_m3;
    if (vfx->shallow_water) {
        SageSweSample sample;
        if (sage_swe_sample(vfx->shallow_water,tf->position_m[0],tf->position_m[2],&sample)==SAGE_OK) {
            water_density=(float)sample.density_kg_m3;
            for (int k=0;k<3;++k) water_velocity[k]=(float)sample.velocity_mps[k];
        }
    }
    float buoy_force_y = water_density * 9.81f * vol * submerged;

    float lv[3] = { 0.0f, 0.0f, 0.0f };
    float av[3] = { 0.0f, 0.0f, 0.0f };
    (void)sage_phys_body_get_velocity(physics, entity, lv, av);

    /* Water entry splash when plunging downward into the surface */
    if (lv[1] < -1.8f && submerged < 0.55f) {
        float sp[3] = { tf->position_m[0], surface_y + 0.05f, tf->position_m[2] };
        sage_vfx_emit_splash(vfx, sp, fabsf(lv[1]) * 0.25f);
    }

    float n[3];
    sage_vfx_water_normal(vfx, tf->position_m[0], tf->position_m[2], n);

    float drag_k = vfx->water.linear_drag * submerged;
    float imp[3] = {
        (n[0] * buoy_force_y * 0.25f - (lv[0]-water_velocity[0]) * pb->mass_kg * drag_k) * dt_seconds,
        (buoy_force_y - lv[1] * pb->mass_kg * drag_k) * dt_seconds,
        (n[2] * buoy_force_y * 0.25f - (lv[2]-water_velocity[2]) * pb->mass_kg * drag_k) * dt_seconds
    };
    (void)sage_phys_body_apply_impulse(physics, entity, imp);

    /* Gentle angular damping so buoyant crates bob naturally */
    float ang_damp = vfx_clampf(1.0f - vfx->water.angular_drag * submerged * dt_seconds, 0.5f, 1.0f);
    av[0] *= ang_damp; av[1] *= ang_damp; av[2] *= ang_damp;
    (void)sage_phys_body_get_velocity(physics, entity, lv, NULL);
    (void)sage_phys_body_set_velocity(physics, entity, lv, av);

    vfx->stats.buoyant_bodies++;
    return 1;
}

/* =========================================================================
 * Pre-Fractured Rigid-Body Destruction
 * =========================================================================*/
uint32_t sage_vfx_add_fracture_prop(SageVfxWorld* vfx,
                                    SageWorld* ecs,
                                    SagePhysicsWorld* physics,
                                    const SageFracturePropDesc* desc) {
    if (!vfx || !ecs || !physics || !desc) return 0u;
    for (uint32_t i = 0u; i < SAGE_VFX_MAX_FRACTURE_PROPS; ++i) {
        if (vfx->props[i].active) continue;
        SageFractureProp* pr = &vfx->props[i];
        memset(pr, 0, sizeof(*pr));
        pr->active = 1;
        pr->id = vfx->next_prop_id++;
        pr->desc = *desc;
        if (pr->desc.shard_grid[0] == 0u) pr->desc.shard_grid[0] = 2u;
        if (pr->desc.shard_grid[1] == 0u) pr->desc.shard_grid[1] = 2u;
        if (pr->desc.shard_grid[2] == 0u) pr->desc.shard_grid[2] = 2u;
        if (pr->desc.break_impulse_ns <= 1.0f) pr->desc.break_impulse_ns = 180.0f;

        pr->intact_entity = sage_ecs_entity_create(ecs);
        SageTransform tf;
        sage_transform_identity(&tf);
        memcpy(tf.position_m, desc->center_m, sizeof(float) * 3u);
        SagePhysicsBody pb;
        memset(&pb, 0, sizeof(pb));
        pb.shape = SAGE_PHYSICS_SHAPE_BOX;
        pb.mass_kg = desc->total_mass_kg;
        pb.friction = 0.65f;
        pb.restitution = 0.12f;
        pb.material_tag = desc->material_tag ? desc->material_tag : 20u;
        pb.collision_layer = SAGE_PHYS_LAYER_DEFAULT;
        pb.collision_mask = SAGE_PHYS_MASK_ALL;
        memcpy(pb.dimensions_m, desc->half_extents_m, sizeof(float) * 3u);
        (void)sage_ecs_transform_set(ecs, pr->intact_entity, &tf);
        (void)sage_ecs_physics_body_set(ecs, pr->intact_entity, &pb);
        (void)sage_phys_body_add(physics, pr->intact_entity);
        return pr->id;
    }
    return 0u;
}

static SageResult fracture_prop_internal(SageVfxWorld* vfx,
                                         SageWorld* ecs,
                                         SagePhysicsWorld* physics,
                                         SageFractureProp* pr,
                                         const float impact_pos[3],
                                         float impulse_ns) {
    if (!pr || !pr->active || pr->fractured) return SAGE_ERR_ARGUMENT;

    float base_pos[3] = { pr->desc.center_m[0], pr->desc.center_m[1], pr->desc.center_m[2] };
    float base_vel[3] = { 0.0f, 0.0f, 0.0f };
    const SageTransform* itf = sage_ecs_transform_get(ecs, pr->intact_entity);
    if (itf) memcpy(base_pos, itf->position_m, sizeof(float) * 3u);
    (void)sage_phys_body_get_velocity(physics, pr->intact_entity, base_vel, NULL);

    /* Remove intact body */
    (void)sage_phys_body_remove(physics, pr->intact_entity);
    (void)sage_ecs_entity_destroy(ecs, pr->intact_entity);
    pr->intact_entity = SAGE_NULL_ENTITY;
    pr->fractured = 1;
    pr->shard_age_s = 0.0f;

    uint32_t gx = pr->desc.shard_grid[0], gy = pr->desc.shard_grid[1], gz = pr->desc.shard_grid[2];
    uint32_t total = gx * gy * gz;
    if (total > SAGE_VFX_MAX_SHARDS_PER_PROP) total = SAGE_VFX_MAX_SHARDS_PER_PROP;
    float sh_hx = pr->desc.half_extents_m[0] / (float)gx;
    float sh_hy = pr->desc.half_extents_m[1] / (float)gy;
    float sh_hz = pr->desc.half_extents_m[2] / (float)gz;
    pr->shard_half_extents[0] = sh_hx * 0.92f;
    pr->shard_half_extents[1] = sh_hy * 0.92f;
    pr->shard_half_extents[2] = sh_hz * 0.92f;

    float sh_mass = (pr->desc.total_mass_kg > 1.0f ? pr->desc.total_mass_kg : 40.0f) / (float)total;
    if (sh_mass < 1.5f) sh_mass = 1.5f;
    float blast_spd = vfx_clampf(impulse_ns / (sh_mass * (float)total * 1.2f), 2.5f, 11.0f);
    const float* orig = impact_pos ? impact_pos : base_pos;

    pr->shard_count = 0u;
    for (uint32_t ix = 0u; ix < gx && pr->shard_count < total; ++ix) {
        for (uint32_t iy = 0u; iy < gy && pr->shard_count < total; ++iy) {
            for (uint32_t iz = 0u; iz < gz && pr->shard_count < total; ++iz) {
                float ox = -pr->desc.half_extents_m[0] + sh_hx * (2.0f * (float)ix + 1.0f);
                float oy = -pr->desc.half_extents_m[1] + sh_hy * (2.0f * (float)iy + 1.0f);
                float oz = -pr->desc.half_extents_m[2] + sh_hz * (2.0f * (float)iz + 1.0f);

                SageEntity se = sage_ecs_entity_create(ecs);
                SageTransform stf;
                sage_transform_identity(&stf);
                stf.position_m[0] = base_pos[0] + ox;
                stf.position_m[1] = base_pos[1] + oy;
                stf.position_m[2] = base_pos[2] + oz;

                SagePhysicsBody spb;
                memset(&spb, 0, sizeof(spb));
                spb.shape = SAGE_PHYSICS_SHAPE_BOX;
                spb.mass_kg = sh_mass;
                spb.friction = 0.6f;
                spb.restitution = 0.22f;
                spb.material_tag = pr->desc.material_tag ? pr->desc.material_tag : 21u;
                spb.collision_layer = SAGE_PHYS_LAYER_DEBRIS;
                spb.collision_mask = SAGE_PHYS_MASK_ALL;
                memcpy(spb.dimensions_m, pr->shard_half_extents, sizeof(float) * 3u);

                (void)sage_ecs_transform_set(ecs, se, &stf);
                (void)sage_ecs_physics_body_set(ecs, se, &spb);
                (void)sage_phys_body_add(physics, se);

                /* Outward radial velocity + slight upward kick & spin */
                float dx = stf.position_m[0] - orig[0] + vfx_rand_signed(&vfx->rng) * 0.25f;
                float dy = stf.position_m[1] - orig[1] + 0.65f;
                float dz = stf.position_m[2] - orig[2] + vfx_rand_signed(&vfx->rng) * 0.25f;
                float dl = sqrtf(dx*dx + dy*dy + dz*dz);
                if (dl < 1e-3f) { dx = 0.0f; dy = 1.0f; dz = 0.0f; dl = 1.0f; }
                float lv[3] = {
                    base_vel[0] + (dx / dl) * blast_spd,
                    base_vel[1] + (dy / dl) * blast_spd * 0.85f + 1.5f,
                    base_vel[2] + (dz / dl) * blast_spd
                };
                float av[3] = {
                    vfx_rand_signed(&vfx->rng) * 6.0f,
                    vfx_rand_signed(&vfx->rng) * 6.0f,
                    vfx_rand_signed(&vfx->rng) * 6.0f
                };
                (void)sage_phys_body_set_velocity(physics, se, lv, av);
                pr->shard_entities[pr->shard_count++] = se;
            }
        }
    }

    /* Emit fracture sparks, dust cloud, and ground impact crater decal */
    float up[3] = { 0.0f, 1.0f, 0.0f };
    sage_vfx_emit_sparks(vfx, orig, up, 16u, 7.5f);
    const float dust[4] = { 0.62f, 0.58f, 0.52f, 0.85f };
    for (int k = 0; k < 10; ++k) {
        float v[3] = {
            vfx_rand_signed(&vfx->rng) * 3.2f,
            1.4f + vfx_rand01(&vfx->rng) * 2.4f,
            vfx_rand_signed(&vfx->rng) * 3.2f
        };
        sage_vfx_spawn_particle(vfx, SAGE_PARTICLE_DEBRIS, base_pos, v, dust,
                                0.24f + vfx_rand01(&vfx->rng) * 0.20f,
                                0.9f + vfx_rand01(&vfx->rng) * 0.6f);
    }
    float gpos[3] = { base_pos[0], 0.0f, base_pos[2] };
    sage_vfx_add_decal(vfx, SAGE_DECAL_IMPACT, gpos, vfx_rand01(&vfx->rng) * 6.28f,
                       pr->desc.half_extents_m[0] * 2.6f, pr->desc.half_extents_m[2] * 2.6f,
                       NULL, 25.0f);

    vfx->stats.total_fractures++;
    return SAGE_OK;
}

SageResult sage_vfx_fracture_trigger(SageVfxWorld* vfx,
                                     SageWorld* ecs,
                                     SagePhysicsWorld* physics,
                                     uint32_t prop_id,
                                     const float impact_pos[3],
                                     float impulse_ns) {
    if (!vfx || !ecs || !physics || prop_id == 0u) return SAGE_ERR_ARGUMENT;
    for (uint32_t i = 0u; i < SAGE_VFX_MAX_FRACTURE_PROPS; ++i) {
        if (vfx->props[i].active && vfx->props[i].id == prop_id) {
            return fracture_prop_internal(vfx, ecs, physics, &vfx->props[i], impact_pos, impulse_ns);
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

uint32_t sage_vfx_ingest_contacts(SageVfxWorld* vfx,
                                  SageWorld* ecs,
                                  SagePhysicsWorld* physics,
                                  const SageContactEvent* contacts,
                                  uint32_t contact_count) {
    if (!vfx || !contacts || contact_count == 0u) return 0u;
    uint32_t fractures = 0u;
    for (uint32_t i = 0u; i < contact_count; ++i) {
        const SageContactEvent* c = &contacts[i];
        if (c->applied_impulse_ns > 80.0f || c->relative_speed_mps > 3.5f) {
            sage_vfx_emit_sparks(vfx, c->point_a_m, c->normal_world_on_b, 6u,
                                 vfx_clampf(c->relative_speed_mps, 3.0f, 10.0f));
            if (c->applied_impulse_ns > 220.0f) {
                float gp[3] = { c->point_a_m[0], 0.0f, c->point_a_m[2] };
                sage_vfx_add_decal(vfx, SAGE_DECAL_IMPACT, gp, 0.0f, 0.7f, 0.7f, NULL, 15.0f);
            }
        }
        /* Check fracture props */
        if (ecs && physics) {
            for (uint32_t p = 0u; p < SAGE_VFX_MAX_FRACTURE_PROPS; ++p) {
                SageFractureProp* pr = &vfx->props[p];
                if (!pr->active || pr->fractured) continue;
                if (pr->intact_entity == c->entity_a || pr->intact_entity == c->entity_b) {
                    float eff_imp = c->applied_impulse_ns + c->relative_speed_mps * 45.0f;
                    if (eff_imp >= pr->desc.break_impulse_ns) {
                        if (fracture_prop_internal(vfx, ecs, physics, pr, c->point_a_m, eff_imp) == SAGE_OK) {
                            fractures++;
                        }
                    }
                }
            }
        }
    }
    return fractures;
}

/* =========================================================================
 * Simulation Step & Render3D Submission
 * =========================================================================*/
void sage_vfx_update(SageVfxWorld* vfx,
                     const float focus_pos[3],
                     const SageSky* sky,
                     float dt_seconds) {
    if (!vfx || dt_seconds <= 0.0f) return;
    vfx->sim_time_s += dt_seconds;

    float rain = 0.0f, storm = 0.0f, wind_x = 1.0f, wind_z = 0.5f;
    if (sky) {
        const SageWeatherState* ws = sage_sky_state(sky);
        if (ws) {
            rain = ws->rain_intensity;
            storm = ws->storm_intensity;
            wind_x = ws->wind_dir[0] * ws->wind_speed_mps;
            wind_z = ws->wind_dir[1] * ws->wind_speed_mps;
        }
    }
    vfx->wave_scale = 1.0f + storm * 1.15f + rain * 0.45f;

    /* Spawn weather-driven rain particles around focus_pos */
    if (rain > 0.05f && focus_pos) {
        uint32_t drops = (uint32_t)(rain * 18.0f + 1.0f);
        const float rcol[4] = { 0.72f, 0.84f, 0.96f, 0.72f };
        for (uint32_t i = 0u; i < drops; ++i) {
            float rp[3] = {
                focus_pos[0] + vfx_rand_signed(&vfx->rng) * 26.0f,
                14.0f + vfx_rand01(&vfx->rng) * 6.0f,
                focus_pos[2] + vfx_rand_signed(&vfx->rng) * 26.0f
            };
            float rv[3] = { wind_x * 0.35f, -18.0f - rain * 6.0f, wind_z * 0.35f };
            sage_vfx_spawn_particle(vfx, SAGE_PARTICLE_RAIN, rp, rv, rcol, 0.07f, 1.1f);
        }
    }

    /* Step particles: GPU Compute if initialized on offscreen/compute device, deterministic CPU otherwise */
    VfxParticlePush pc = { dt_seconds, wind_x, wind_z, SAGE_VFX_MAX_PARTICLES };
    uint32_t groups = (SAGE_VFX_MAX_PARTICLES + 63u) / 64u;
    int did_gpu = 0;
    if (vfx->gpu_compute_ready && vfx->gpu) {
        if (sage_gpu_buffer_upload(vfx->gpu, vfx->comp_buf, 0u, vfx->particles, sizeof(vfx->particles)) == SAGE_OK &&
            sage_gpu_frame_begin(vfx->gpu) == SAGE_OK) {
            SageResult r = SAGE_OK;
            if (sage_gpu_cmd_bind_pipeline(vfx->gpu, vfx->comp_pipe) != SAGE_OK ||
                sage_gpu_cmd_bind_storage_buffer(vfx->gpu, 0u, vfx->comp_buf) != SAGE_OK ||
                sage_gpu_cmd_push_constants(vfx->gpu, &pc, sizeof(pc)) != SAGE_OK ||
                sage_gpu_cmd_dispatch(vfx->gpu, groups, 1u, 1u) != SAGE_OK ||
                sage_gpu_cmd_memory_barrier(vfx->gpu) != SAGE_OK) {
                r = SAGE_ERR_RENDER;
            }
            if (sage_gpu_frame_end(vfx->gpu) == SAGE_OK && r == SAGE_OK &&
                sage_gpu_buffer_readback(vfx->gpu, vfx->comp_buf, 0u, vfx->particles, sizeof(vfx->particles)) == SAGE_OK) {
                vfx->stats.gpu_compute_steps++;
                did_gpu = 1;
            }
        }
    }
    if (!did_gpu) {
        void* ptrs[1] = { vfx->particles };
        uint64_t szs[1] = { sizeof(vfx->particles) };
        for (uint32_t g = 0u; g < groups; ++g) {
            vfx_ink_particle_compute(g, 0u, 0u, ptrs, szs, 1u, &pc, sizeof(pc), NULL);
        }
    }

    /* Decay decals & count active stats */
    uint32_t act_p = 0u, act_d = 0u, intact = 0u, frac = 0u, shards = 0u;
    for (uint32_t i = 0u; i < SAGE_VFX_MAX_PARTICLES; ++i) {
        if (vfx->particles[i].size_kind_g[1] > 0.5f) act_p++;
    }
    for (uint32_t i = 0u; i < SAGE_VFX_MAX_DECALS; ++i) {
        if (!vfx->decals[i].active) continue;
        vfx->decals[i].age_s += dt_seconds;
        if (vfx->decals[i].age_s >= vfx->decals[i].ttl_s) {
            vfx->decals[i].active = 0;
        } else {
            act_d++;
        }
    }
    for (uint32_t i = 0u; i < SAGE_VFX_MAX_FRACTURE_PROPS; ++i) {
        if (!vfx->props[i].active) continue;
        if (vfx->props[i].fractured) {
            vfx->props[i].shard_age_s += dt_seconds;
            frac++;
            shards += vfx->props[i].shard_count;
        } else {
            intact++;
        }
    }

    vfx->stats.active_particles = act_p;
    vfx->stats.active_decals = act_d;
    vfx->stats.intact_props = intact;
    vfx->stats.fractured_props = frac;
    vfx->stats.active_shards = shards;
    vfx->stats.buoyant_bodies = 0u;
}

void sage_vfx_submit_render3d(const SageVfxWorld* vfx,
                              const SageWorld* ecs,
                              SageRender3D* r3d,
                              SageMesh3D unit_box_mesh) {
    if (!vfx || !r3d || !unit_box_mesh) return;

    /* M29: submit only active wet cells with the caller's PBR water material. */
    if (vfx->shallow_water) {
        SageSweTileView tile;
        SageSweConfig config;
        sage_swe_get_config(vfx->shallow_water,&config);
        for (uint32_t t=0;sage_swe_tile_at(vfx->shallow_water,t,&tile)==SAGE_OK;++t) {
            if (!tile.active) continue;
            for (uint32_t z=0;z<tile.dims[1];++z) for (uint32_t x=0;x<tile.dims[0];++x) {
                size_t i=x+(size_t)tile.dims[0]*z;
                SageTransform tf;
                double thickness;
                if (tile.depth_m[i]<=config.dry_depth_m) continue;
                thickness=fmin(tile.depth_m[i],0.3);
                sage_transform_identity(&tf);
                tf.position_m[0]=(float)(tile.origin_xz[0]+(x+0.5)*tile.cell_size_m);
                tf.position_m[2]=(float)(tile.origin_xz[1]+(z+0.5)*tile.cell_size_m);
                tf.position_m[1]=(float)(tile.bed_m[i]+tile.depth_m[i]-0.5*thickness);
                tf.scale[0]=tf.scale[2]=(float)tile.cell_size_m;
                tf.scale[1]=(float)thickness;
                (void)sage_r3d_submit_mesh(r3d,unit_box_mesh,&tf,&vfx->shallow_material,0);
            }
        }
    }

    /* 1. Animated Buoyant Water Basin Tiles */
    if (vfx->water.enabled && !vfx->shallow_water) {
        const int nx = 8, nz = 5;
        float span_x = vfx->water.bounds_max_xz[0] - vfx->water.bounds_min_xz[0];
        float span_z = vfx->water.bounds_max_xz[1] - vfx->water.bounds_min_xz[1];
        float tw = span_x / (float)nx;
        float td = span_z / (float)nz;
        for (int ix = 0; ix < nx; ++ix) {
            for (int iz = 0; iz < nz; ++iz) {
                float cx = vfx->water.bounds_min_xz[0] + tw * ((float)ix + 0.5f);
                float cz = vfx->water.bounds_min_xz[1] + td * ((float)iz + 0.5f);
                float hy = sage_vfx_water_height(vfx, cx, cz);
                float crest = vfx_clampf((hy - vfx->water.base_level_y) * 2.2f + 0.5f, 0.0f, 1.0f);
                SageTransform tf;
                sage_transform_identity(&tf);
                tf.position_m[0] = cx; tf.position_m[1] = hy - 0.15f; tf.position_m[2] = cz;
                tf.scale[0] = tw * 0.98f; tf.scale[1] = 0.30f; tf.scale[2] = td * 0.98f;
                SageMaterial3D mat = sage_r3d_material_default();
                mat.base_color[0] = 0.06f + 0.12f * crest;
                mat.base_color[1] = 0.28f + 0.20f * crest;
                mat.base_color[2] = 0.44f + 0.22f * crest;
                mat.metallic = 0.15f;
                mat.roughness = 0.12f;
                (void)sage_r3d_submit_mesh(r3d, unit_box_mesh, &tf, &mat, 0);
            }
        }
    }

    /* 2. Projected Surface Decals (skid marks, impact craters, puddles): M25
     * clustered box-projected decals that follow the receiving surface. */
    for (uint32_t i = 0u; i < SAGE_VFX_MAX_DECALS; ++i) {
        SageR3dDecal rd;
        if (sage_vfx_decal_to_r3d(vfx, r3d, i, &rd)) {
            (void)sage_r3d_submit_decal(r3d, &rd);
        }
    }

    /* 3. Intact & Pre-Fractured Rigid-Body Destruction Shards */
    if (ecs) {
        for (uint32_t i = 0u; i < SAGE_VFX_MAX_FRACTURE_PROPS; ++i) {
            const SageFractureProp* pr = &vfx->props[i];
            if (!pr->active) continue;
            SageMaterial3D mat = sage_r3d_material_default();
            memcpy(mat.base_color, pr->desc.color_rgb, sizeof(float) * 3u);
            mat.metallic = 0.12f; mat.roughness = 0.72f;
            if (!pr->fractured) {
                const SageTransform* tf = sage_ecs_transform_get(ecs, pr->intact_entity);
                if (tf) {
                    SageTransform stf = *tf;
                    stf.scale[0] = pr->desc.half_extents_m[0] * 2.0f;
                    stf.scale[1] = pr->desc.half_extents_m[1] * 2.0f;
                    stf.scale[2] = pr->desc.half_extents_m[2] * 2.0f;
                    (void)sage_r3d_submit_mesh(r3d, unit_box_mesh, &stf, &mat, 1);
                }
            } else {
                for (uint32_t s = 0u; s < pr->shard_count; ++s) {
                    const SageTransform* tf = sage_ecs_transform_get(ecs, pr->shard_entities[s]);
                    if (!tf) continue;
                    SageTransform stf = *tf;
                    stf.scale[0] = pr->shard_half_extents[0] * 2.0f;
                    stf.scale[1] = pr->shard_half_extents[1] * 2.0f;
                    stf.scale[2] = pr->shard_half_extents[2] * 2.0f;
                    (void)sage_r3d_submit_mesh(r3d, unit_box_mesh, &stf, &mat, 1);
                }
            }
        }
    }

    /* 4. Active Particles (instanced box/streak submission) */
    uint32_t drawn = 0u;
    for (uint32_t i = 0u; i < SAGE_VFX_MAX_PARTICLES && drawn < 256u; ++i) {
        const SageVfxParticle* p = &vfx->particles[i];
        int kind = (int)(p->size_kind_g[1] + 0.5f);
        if (kind == SAGE_PARTICLE_NONE) continue;
        float life_t = vfx_clampf(p->pos_age[3] / (p->vel_life[3] > 1e-3f ? p->vel_life[3] : 1.0f), 0.0f, 1.0f);
        float sz = p->size_kind_g[0];
        SageTransform tf;
        sage_transform_identity(&tf);
        tf.position_m[0] = p->pos_age[0]; tf.position_m[1] = p->pos_age[1]; tf.position_m[2] = p->pos_age[2];
        if (kind == SAGE_PARTICLE_RAIN) {
            tf.scale[0] = sz * 0.5f; tf.scale[1] = sz * 9.0f; tf.scale[2] = sz * 0.5f;
        } else if (kind == SAGE_PARTICLE_TIRE_SMOKE) {
            float grow = sz * (1.0f + life_t * 2.2f);
            tf.scale[0] = grow; tf.scale[1] = grow; tf.scale[2] = grow;
        } else {
            float shrink = sz * (1.0f - life_t * 0.6f);
            tf.scale[0] = shrink; tf.scale[1] = shrink; tf.scale[2] = shrink;
        }
        SageMaterial3D mat = sage_r3d_material_default();
        memcpy(mat.base_color, p->color_rgba, sizeof(float) * 3u);
        mat.metallic = (kind == SAGE_PARTICLE_SPARK) ? 0.8f : 0.0f;
        mat.roughness = (kind == SAGE_PARTICLE_SPARK) ? 0.15f : 0.85f;
        (void)sage_r3d_submit_mesh(r3d, unit_box_mesh, &tf, &mat, 0);
        drawn++;
    }
}

/* =========================================================================
 * M25 Projected Decal Art & Submission
 * =========================================================================*/
#define VFX_DECAL_ART 128u

static float vfx_hash2(int32_t x, int32_t y, uint32_t seed) {
    uint32_t h = (uint32_t)x * 0x8DA6B343u ^ (uint32_t)y * 0xD8163841u ^ seed * 0xCB1AB31Fu;
    h ^= h >> 13;
    h *= 0x5BD1E995u;
    h ^= h >> 15;
    return (float)(h & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

/* Tileable-free value noise in [0,1] at frequency `f` over the unit square. */
static float vfx_vnoise(float u, float v, float f, uint32_t seed) {
    float x = u * f, y = v * f;
    int32_t ix = (int32_t)floorf(x), iy = (int32_t)floorf(y);
    float fx = x - (float)ix, fy = y - (float)iy;
    float sx = fx * fx * (3.0f - 2.0f * fx), sy = fy * fy * (3.0f - 2.0f * fy);
    float a = vfx_hash2(ix, iy, seed), b = vfx_hash2(ix + 1, iy, seed);
    float c = vfx_hash2(ix, iy + 1, seed), d = vfx_hash2(ix + 1, iy + 1, seed);
    return (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sy;
}

static float vfx_smooth(float e0, float e1, float x) {
    float t = vfx_clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static uint8_t vfx_u8(float v) {
    return (uint8_t)(vfx_clampf(v, 0.0f, 1.0f) * 255.0f + 0.5f);
}

/* Height field of each kind in decal UV space (u across, v along). */
static float vfx_decal_height(SageDecalKind kind, float u, float v) {
    if (kind == SAGE_DECAL_SKID) {
        /* Tread grooves along the skid. */
        return 0.5f + 0.5f * cosf(u * 2.0f * (float)M_PI * 6.0f);
    }
    if (kind == SAGE_DECAL_IMPACT) {
        float du = u - 0.5f, dv = v - 0.5f;
        float r = sqrtf(du * du + dv * dv) * 2.0f;
        float bowl = r < 0.7f ? -(1.0f - (r / 0.7f) * (r / 0.7f)) : 0.0f;
        float rim = expf(-((r - 0.72f) * (r - 0.72f)) / 0.006f) * 0.35f;
        return bowl + rim + 0.08f * vfx_vnoise(u, v, 16.0f, 7u);
    }
    return 0.03f * vfx_vnoise(u, v, 24.0f, 11u);
}

static void vfx_decal_texel(SageDecalKind kind, float u, float v,
                            uint8_t alb[4], uint8_t nrm[4], uint8_t orm[4]) {
    const float e = 1.0f / (float)VFX_DECAL_ART;
    float n1 = vfx_vnoise(u, v, 8.0f, 3u), n2 = vfx_vnoise(u, v, 23.0f, 5u);
    float a, shade, ao = 1.0f, rough, depth;
    float hu = (vfx_decal_height(kind, u + e, v) - vfx_decal_height(kind, u - e, v)) / (2.0f * e);
    float hv = (vfx_decal_height(kind, u, v + e) - vfx_decal_height(kind, u, v - e)) / (2.0f * e);
    float nx, ny, nz, nl;
    if (kind == SAGE_DECAL_SKID) {
        float across = vfx_smooth(0.0f, 0.18f, u) * vfx_smooth(1.0f, 0.82f, u);
        float ends = vfx_smooth(0.0f, 0.12f, v) * vfx_smooth(1.0f, 0.88f, v);
        a = across * ends * (0.55f + 0.45f * n1) * (0.75f + 0.25f * vfx_decal_height(kind, u, v));
        shade = 0.80f + 0.20f * n2;
        rough = 0.86f;
        depth = 0.010f;
    } else if (kind == SAGE_DECAL_IMPACT) {
        float du = u - 0.5f, dv = v - 0.5f;
        float r = sqrtf(du * du + dv * dv) * 2.0f + (n1 - 0.5f) * 0.25f;
        a = vfx_smooth(1.0f, 0.62f, r);
        shade = 0.55f + 0.45f * vfx_smooth(0.0f, 0.9f, r) * (0.8f + 0.2f * n2);
        ao = 0.55f + 0.45f * vfx_smooth(0.0f, 0.75f, r);
        rough = 0.95f;
        depth = 0.060f;
    } else {
        float du = u - 0.5f, dv = v - 0.5f;
        float r = sqrtf(du * du + dv * dv) * 2.0f + (n1 - 0.5f) * 0.45f + (n2 - 0.5f) * 0.12f;
        a = vfx_smooth(0.92f, 0.62f, r);
        shade = 0.85f + 0.15f * n2;
        rough = 0.06f + 0.06f * n2;
        depth = 0.004f;
    }
    /* Tangent normal (T = +u, B = +v) from the height field, DirectX green as materials. */
    nx = -hu * depth * (float)VFX_DECAL_ART * 0.25f;
    ny = -hv * depth * (float)VFX_DECAL_ART * 0.25f;
    nz = 1.0f;
    nl = sqrtf(nx * nx + ny * ny + nz * nz);
    nx /= nl; ny /= nl; nz /= nl;
    alb[0] = alb[1] = alb[2] = vfx_u8(shade);
    alb[3] = vfx_u8(a);
    nrm[0] = vfx_u8(nx * 0.5f + 0.5f);
    nrm[1] = vfx_u8(-ny * 0.5f + 0.5f);
    nrm[2] = vfx_u8(nz * 0.5f + 0.5f);
    nrm[3] = 255u;
    orm[0] = vfx_u8(ao);
    orm[1] = vfx_u8(rough);
    orm[2] = 0u;
    orm[3] = 255u;
}

SageResult sage_vfx_create_decal_images(SageVfxWorld* vfx, SageRender3D* r3d) {
    const uint32_t N = VFX_DECAL_ART;
    uint8_t* buf;
    SageResult res = SAGE_OK;
    if (!vfx || !r3d) return SAGE_ERR_ARGUMENT;
    buf = (uint8_t*)sage_alloc(&vfx->allocator, (size_t)N * N * 4u * 3u);
    if (!buf) return SAGE_ERR_NOMEM;
    vfx->decal_image_owner = NULL;
    memset(vfx->decal_images, 0, sizeof(vfx->decal_images));
    for (uint32_t k = (uint32_t)SAGE_DECAL_SKID; k <= (uint32_t)SAGE_DECAL_PUDDLE && res == SAGE_OK; ++k) {
        uint8_t* alb = buf;
        uint8_t* nrm = buf + (size_t)N * N * 4u;
        uint8_t* orm = buf + (size_t)N * N * 8u;
        for (uint32_t y = 0u; y < N; ++y) {
            for (uint32_t x = 0u; x < N; ++x) {
                size_t o = ((size_t)y * N + x) * 4u;
                vfx_decal_texel((SageDecalKind)k, ((float)x + 0.5f) / (float)N, ((float)y + 0.5f) / (float)N,
                                alb + o, nrm + o, orm + o);
            }
        }
        res = sage_r3d_decal_image_create_rgba8(r3d, N, N, alb, nrm, orm, &vfx->decal_images[k]);
    }
    sage_free(&vfx->allocator, buf);
    if (res == SAGE_OK) vfx->decal_image_owner = r3d;
    return res;
}

int32_t sage_vfx_decal_to_r3d(const SageVfxWorld* vfx,
                              const SageRender3D* r3d,
                              uint32_t index,
                              SageR3dDecal* out_decal) {
    const SageVfxDecal* d;
    SageR3dDecal rd;
    float half, life, longest;
    if (!vfx || !out_decal || index >= SAGE_VFX_MAX_DECALS) return 0;
    d = &vfx->decals[index];
    if (!d->active) return 0;
    rd = sage_r3d_decal_default();
    rd.position[0] = d->pos[0];
    rd.position[1] = d->pos[1];
    rd.position[2] = d->pos[2];
    half = 0.5f * d->yaw_rad;
    rd.rotation_xyzw[0] = 0.0f;
    rd.rotation_xyzw[1] = sinf(half);
    rd.rotation_xyzw[2] = 0.0f;
    rd.rotation_xyzw[3] = cosf(half);
    longest = d->size_xz[0] > d->size_xz[1] ? d->size_xz[0] : d->size_xz[1];
    rd.size[0] = d->size_xz[0];
    rd.size[1] = longest * 0.6f > 1.0f ? longest * 0.6f : 1.0f; /* Projection depth */
    rd.size[2] = d->size_xz[1];
    rd.tint[0] = d->color_rgba[0];
    rd.tint[1] = d->color_rgba[1];
    rd.tint[2] = d->color_rgba[2];
    /* Fade out over the last quarter of the lifetime. */
    life = d->ttl_s > 1e-3f ? (d->ttl_s - d->age_s) / (0.25f * d->ttl_s) : 1.0f;
    rd.opacity = d->color_rgba[3] * vfx_clampf(life, 0.0f, 1.0f);
    rd.metallic = 0.0f;
    rd.roughness = (d->kind == SAGE_DECAL_PUDDLE) ? 0.08f : 0.88f;
    rd.priority = (int32_t)d->kind; /* Impacts over skids over puddles */
    rd.channels = SAGE_R3D_DECAL_ALBEDO | SAGE_R3D_DECAL_ROUGHNESS;
    if (r3d && vfx->decal_image_owner == r3d && (uint32_t)d->kind < 4u &&
        vfx->decal_images[d->kind] != 0u) {
        rd.image = vfx->decal_images[d->kind];
        if (d->kind != SAGE_DECAL_PUDDLE) rd.channels |= SAGE_R3D_DECAL_NORMAL | SAGE_R3D_DECAL_AO;
        rd.normal_strength = 1.0f;
    }
    *out_decal = rd;
    return 1;
}

const SageFractureProp* sage_vfx_prop_at(const SageVfxWorld* vfx, uint32_t index) {
    if (!vfx || index >= SAGE_VFX_MAX_FRACTURE_PROPS) return NULL;
    return &vfx->props[index];
}

uint32_t sage_vfx_prop_count(const SageVfxWorld* vfx) {
    return vfx ? SAGE_VFX_MAX_FRACTURE_PROPS : 0u;
}

void sage_vfx_get_stats(const SageVfxWorld* vfx, SageVfxStats* out_stats) {
    if (!vfx || !out_stats) return;
    *out_stats = vfx->stats;
}
