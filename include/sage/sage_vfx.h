/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M12 VFX, Projected Decals, Buoyant Water & Pre-Fractured Destruction (sage_vfx).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Compute/instanced particle simulation (rain, tire smoke, sparks, water
 *     splashes, fracture debris) driven by SageWeatherState & physics contacts
 *   - Projected surface decals (tire skid marks, impact craters, rain puddles)
 *   - Animated multi-wave buoyant water surface with real Archimedes buoyancy
 *     and quadratic water drag applied to dynamic SagePhysicsBody entities
 *   - Pre-fractured rigid-body destruction swapping intact props into dynamic
 *     physics shard clouds with radial impulses, sparks, debris, and decals
 */
#ifndef SAGE_VFX_H
#define SAGE_VFX_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_ecs.h"
#include "sage_gpu.h"
#include "sage_phys.h"
#include "sage_platform.h"
#include "sage_render3d.h"
#include "sage_sky.h"
#include "sage_swe.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_VFX_MAX_PARTICLES       1024u
#define SAGE_VFX_MAX_DECALS          256u
#define SAGE_VFX_MAX_FRACTURE_PROPS  32u
#define SAGE_VFX_MAX_SHARDS_PER_PROP 12u

/* =========================================================================
 * Particles (Rain, Tire Smoke, Sparks, Water Splash, Fracture Debris)
 * =========================================================================*/
typedef enum SageParticleKind {
    SAGE_PARTICLE_NONE       = 0,
    SAGE_PARTICLE_RAIN       = 1,
    SAGE_PARTICLE_TIRE_SMOKE = 2,
    SAGE_PARTICLE_SPARK      = 3,
    SAGE_PARTICLE_SPLASH     = 4,
    SAGE_PARTICLE_DEBRIS     = 5
} SageParticleKind;

/* 64-byte std430-aligned particle record shared between CPU & Vulkan Compute */
typedef struct SageVfxParticle {
    float pos_age[4];      /* xyz = world pos (m), w = age (s) */
    float vel_life[4];     /* xyz = vel (m/s),     w = max lifetime (s) */
    float color_rgba[4];   /* rgb + alpha */
    float size_kind_g[4];  /* x = size (m), y = kind, z = gravity_scale, w = drag */
} SageVfxParticle;

/* =========================================================================
 * Projected Surface Decals (Skid Marks, Impact Scorch/Crater, Wet Puddles)
 * =========================================================================*/
typedef enum SageDecalKind {
    SAGE_DECAL_SKID   = 1,
    SAGE_DECAL_IMPACT = 2,
    SAGE_DECAL_PUDDLE = 3
} SageDecalKind;

typedef struct SageVfxDecal {
    int32_t active;
    SageDecalKind kind;
    float pos[3];          /* Surface point; the projection box is centred here */
    float yaw_rad;
    float size_xz[2];
    float color_rgba[4];
    float age_s;
    float ttl_s;
} SageVfxDecal;

/* =========================================================================
 * Buoyant Animated Water Basin
 * =========================================================================*/
typedef struct SageWaterConfig {
    int32_t enabled;
    float bounds_min_xz[2];
    float bounds_max_xz[2];
    float base_level_y;
    float wave_amplitude_m;
    float density_kg_m3; /* Default 1000.0 kg/m^3 */
    float linear_drag;
    float angular_drag;
} SageWaterConfig;

/* =========================================================================
 * Pre-Fractured Rigid-Body Destruction
 * =========================================================================*/
typedef struct SageFracturePropDesc {
    float center_m[3];
    float half_extents_m[3];
    float total_mass_kg;
    float break_impulse_ns; /* Impulse threshold triggering fracture */
    uint32_t shard_grid[3]; /* e.g. {2, 2, 2} = 8 shards (product <= 12) */
    float color_rgb[3];
    uint32_t material_tag;
} SageFracturePropDesc;

typedef struct SageFractureProp {
    int32_t active;
    int32_t fractured;
    uint32_t id;
    SageEntity intact_entity;
    SageFracturePropDesc desc;
    uint32_t shard_count;
    SageEntity shard_entities[SAGE_VFX_MAX_SHARDS_PER_PROP];
    float shard_half_extents[3];
    float shard_age_s;
} SageFractureProp;

typedef struct SageVfxStats {
    uint32_t active_particles;
    uint32_t active_decals;
    uint32_t intact_props;
    uint32_t fractured_props;
    uint32_t active_shards;
    uint32_t buoyant_bodies;
    uint32_t gpu_compute_steps;
    uint64_t total_particles_spawned;
    uint64_t total_decals_spawned;
    uint64_t total_fractures;
} SageVfxStats;

typedef struct SageVfxWorld SageVfxWorld;

SageWaterConfig sage_water_config_default(void);
SageVfxWorld* sage_vfx_create(const SageWaterConfig* water_cfg,
                              const SageAllocator* allocator);
void sage_vfx_destroy(SageVfxWorld* vfx);

/* Optional Vulkan/Ink compute shader hook for GPU particle stepping */
SageResult sage_vfx_init_compute(SageVfxWorld* vfx,
                                 SageGpuDevice* gpu,
                                 const SageShaderAssetView* particle_comp);

/* Particle emitters */
void sage_vfx_spawn_particle(SageVfxWorld* vfx,
                             SageParticleKind kind,
                             const float pos[3],
                             const float vel[3],
                             const float color_rgba[4],
                             float size_m,
                             float lifetime_s);
void sage_vfx_emit_sparks(SageVfxWorld* vfx,
                          const float pos[3],
                          const float normal[3],
                          uint32_t count,
                          float speed_mps);
void sage_vfx_emit_tire_smoke(SageVfxWorld* vfx,
                              const float wheel_pos[3],
                              const float vel[3],
                              float slip_intensity);
void sage_vfx_emit_splash(SageVfxWorld* vfx,
                          const float pos[3],
                          float intensity);

/* Projected decals */
void sage_vfx_add_decal(SageVfxWorld* vfx,
                        SageDecalKind kind,
                        const float pos[3],
                        float yaw_rad,
                        float width_m,
                        float length_m,
                        const float color_rgba[4],
                        float ttl_seconds);

/* M29 borrowed solver binding; NULL restores the analytic M12 basin.
 * The caller steps the solver and synchronizes streaming residency. Material
 * is copied (NULL selects the default water material). All water queries,
 * buoyancy/relative drag and wet-cell rendering use the bound solver. */
void sage_vfx_bind_shallow_water(SageVfxWorld *vfx, SageSweWorld *water,
                                  const SageMaterial3D *material);

/* Animated water height & surface normal queries */
float sage_vfx_water_height(const SageVfxWorld* vfx, float wx, float wz);
void sage_vfx_water_normal(const SageVfxWorld* vfx, float wx, float wz, float out_n[3]);
int32_t sage_vfx_in_water_bounds(const SageVfxWorld* vfx, float wx, float wz);

/* Applies Archimedes buoyancy + drag to a dynamic entity and spawns entry splashes */
int32_t sage_vfx_apply_buoyancy(SageVfxWorld* vfx,
                                SageWorld* ecs,
                                SagePhysicsWorld* physics,
                                SageEntity entity,
                                float body_volume_m3,
                                float dt_seconds);

/* Pre-fractured destruction props */
uint32_t sage_vfx_add_fracture_prop(SageVfxWorld* vfx,
                                    SageWorld* ecs,
                                    SagePhysicsWorld* physics,
                                    const SageFracturePropDesc* desc);

/* Manually triggers fracture on prop `prop_id` with an impact point & impulse */
SageResult sage_vfx_fracture_trigger(SageVfxWorld* vfx,
                                     SageWorld* ecs,
                                     SagePhysicsWorld* physics,
                                     uint32_t prop_id,
                                     const float impact_pos[3],
                                     float impulse_ns);

/* Inspects physics contacts -> spawns sparks/decals and fractures props above threshold */
uint32_t sage_vfx_ingest_contacts(SageVfxWorld* vfx,
                                  SageWorld* ecs,
                                  SagePhysicsWorld* physics,
                                  const SageContactEvent* contacts,
                                  uint32_t contact_count);

/* Steps weather rain, GPU/CPU particles, decals, water waves, and shard lifetimes */
void sage_vfx_update(SageVfxWorld* vfx,
                     const float focus_pos[3],
                     const SageSky* sky,
                     float dt_seconds);

/* Submits animated water tiles, projected decals, intact/fractured shards & particles to Render3D.
 * M25: decals are submitted as clustered projected decals (sage_r3d_submit_decal), so they
 * conform to the receiving surface instead of drawing as flat unit_box quads; the box mesh
 * is still used for water tiles, shards and particles. */
void sage_vfx_submit_render3d(const SageVfxWorld* vfx,
                              const SageWorld* ecs,
                              SageRender3D* r3d,
                              SageMesh3D unit_box_mesh);

/* M25: bakes procedural skid / impact / puddle art (albedo + alpha, tangent normal, ORM)
 * into `r3d`'s decal atlas. Optional: without it, decals still project, untextured.
 * Call again after sage_r3d_decal_images_clear() or for another renderer. */
SageResult sage_vfx_create_decal_images(SageVfxWorld* vfx, SageRender3D* r3d);

/* M25: the projected decal that decal slot `index` (0..SAGE_VFX_MAX_DECALS-1) submits
 * to `r3d`. Returns 0 when the slot is inactive. */
int32_t sage_vfx_decal_to_r3d(const SageVfxWorld* vfx,
                              const SageRender3D* r3d,
                              uint32_t index,
                              SageR3dDecal* out_decal);

const SageFractureProp* sage_vfx_prop_at(const SageVfxWorld* vfx, uint32_t index);
uint32_t sage_vfx_prop_count(const SageVfxWorld* vfx);
void sage_vfx_get_stats(const SageVfxWorld* vfx, SageVfxStats* out_stats);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_VFX_H */
