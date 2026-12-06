/*
 * SAGE M12 VFX, Water, Destruction & KUMO Ink Bring-Up Test (sage_vfx_test).
 * Pure C99, KUMO/relibc + desktop safe.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "sage/sage_build_info.h"
#include "sage/sage_ecs.h"
#include "sage/sage_gpu.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform_kumo.h"
#include "sage/sage_sky.h"
#include "sage/sage_vfx.h"

#define TEST_ASSERT(cond, msg)                                                 \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static int test_particles_compute_and_decals(void) {
    SageWaterConfig wcfg = sage_water_config_default();
    SageVfxWorld* vfx = sage_vfx_create(&wcfg, NULL);
    TEST_ASSERT(vfx != NULL, "vfx world created");

    /* Bind Grade 1 Ink compute device for particle integration */
    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gcfg.surface_width = 64; gcfg.surface_height = 64;
    SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
    TEST_ASSERT(gpu != NULL, "ink gpu created");
    TEST_ASSERT(sage_vfx_init_compute(vfx, gpu, NULL) == SAGE_OK, "vfx compute pipeline initialized");

    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_preset = SAGE_WEATHER_THUNDERSTORM;
    SageSky* sky = sage_sky_create(&scfg, NULL);
    TEST_ASSERT(sky != NULL, "sky created");

    float focus[3] = { 0.0f, 0.0f, 0.0f };
    float n_up[3] = { 0.0f, 1.0f, 0.0f };
    float vel[3] = { 4.0f, 0.0f, 0.0f };
    sage_vfx_emit_sparks(vfx, focus, n_up, 12u, 6.0f);
    sage_vfx_emit_tire_smoke(vfx, focus, vel, 0.9f);
    sage_vfx_add_decal(vfx, SAGE_DECAL_SKID, focus, 0.25f, 0.35f, 1.2f, NULL, 0.5f);
    sage_vfx_add_decal(vfx, SAGE_DECAL_IMPACT, focus, 0.0f, 0.9f, 0.9f, NULL, 5.0f);

    for (int f = 0; f < 25; ++f) {
        sage_sky_update(sky, 1.0f / 30.0f);
        sage_vfx_update(vfx, focus, sky, 1.0f / 30.0f);
    }

    SageVfxStats st;
    sage_vfx_get_stats(vfx, &st);
    TEST_ASSERT(st.gpu_compute_steps == 25u, "compute particle shader dispatched every frame");
    TEST_ASSERT(st.total_particles_spawned > 100u && st.active_particles > 20u,
                "weather rain, smoke & sparks spawned and stepped");
    /* Short-TTL skid decal (0.5s) expired after 0.83s, long-TTL impact decal still active */
    TEST_ASSERT(st.total_decals_spawned == 2u && st.active_decals == 1u,
                "projected decals tracked and expired cleanly by TTL");

    sage_sky_destroy(sky);
    sage_vfx_destroy(vfx);
    sage_gpu_device_destroy(gpu);
    printf("  [PASS] compute particles (steps=%u spawned=%llu active=%u) & projected decals\n",
           st.gpu_compute_steps, (unsigned long long)st.total_particles_spawned, st.active_particles);
    return 0;
}

static int test_buoyant_water_and_destruction(void) {
    SageWorld* ecs = sage_ecs_world_create(NULL);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    pcfg.gravity_mps2[1] = -9.81f;
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    TEST_ASSERT(ecs && phys && sage_phys_world_bind(phys, ecs) == SAGE_OK, "ecs + phys bound");

    SageWaterConfig wcfg = sage_water_config_default();
    SageVfxWorld* vfx = sage_vfx_create(&wcfg, NULL);
    TEST_ASSERT(vfx != NULL, "vfx created");

    /* Static ground under dry zone (Z = -6) */
    SageEntity gnd = sage_ecs_entity_create(ecs);
    SageTransform gtf; sage_transform_identity(&gtf);
    gtf.position_m[1] = -0.5f;
    SagePhysicsBody gpb; memset(&gpb, 0, sizeof(gpb));
    gpb.shape = SAGE_PHYSICS_SHAPE_BOX;
    gpb.dimensions_m[0] = 20.0f; gpb.dimensions_m[1] = 0.5f; gpb.dimensions_m[2] = 16.0f;
    gpb.collision_layer = SAGE_PHYS_LAYER_STATIC; gpb.collision_mask = SAGE_PHYS_MASK_ALL;
    (void)sage_ecs_transform_set(ecs, gnd, &gtf);
    (void)sage_ecs_physics_body_set(ecs, gnd, &gpb);
    (void)sage_phys_body_add(phys, gnd);

    /* Buoyant wooden crate dropped above the coastal water basin (Z = -26, mass=500kg, vol=1.6m^3) */
    SageEntity crate = sage_ecs_entity_create(ecs);
    SageTransform ctf; sage_transform_identity(&ctf);
    ctf.position_m[0] = 0.0f; ctf.position_m[1] = 2.0f; ctf.position_m[2] = -26.0f;
    SagePhysicsBody cpb; memset(&cpb, 0, sizeof(cpb));
    cpb.shape = SAGE_PHYSICS_SHAPE_BOX; cpb.mass_kg = 500.0f;
    cpb.dimensions_m[0] = 0.7f; cpb.dimensions_m[1] = 0.5f; cpb.dimensions_m[2] = 0.7f;
    cpb.collision_layer = SAGE_PHYS_LAYER_DEFAULT; cpb.collision_mask = SAGE_PHYS_MASK_ALL;
    (void)sage_ecs_transform_set(ecs, crate, &ctf);
    (void)sage_ecs_physics_body_set(ecs, crate, &cpb);
    (void)sage_phys_body_add(phys, crate);

    /* Pre-fractured concrete barrier at Z = -6 + fast battering ram sphere smashing into it */
    SageFracturePropDesc fpd; memset(&fpd, 0, sizeof(fpd));
    fpd.center_m[0] = 0.0f; fpd.center_m[1] = 0.9f; fpd.center_m[2] = -6.0f;
    fpd.half_extents_m[0] = 1.0f; fpd.half_extents_m[1] = 0.9f; fpd.half_extents_m[2] = 0.5f;
    fpd.total_mass_kg = 60.0f; fpd.break_impulse_ns = 100.0f;
    fpd.shard_grid[0] = 2u; fpd.shard_grid[1] = 2u; fpd.shard_grid[2] = 2u;
    uint32_t pid = sage_vfx_add_fracture_prop(vfx, ecs, phys, &fpd);
    TEST_ASSERT(pid != 0u, "fracture prop registered");

    SageEntity ram = sage_ecs_entity_create(ecs);
    SageTransform rtf; sage_transform_identity(&rtf);
    rtf.position_m[0] = 0.0f; rtf.position_m[1] = 0.9f; rtf.position_m[2] = -2.0f;
    SagePhysicsBody rpb; memset(&rpb, 0, sizeof(rpb));
    rpb.shape = SAGE_PHYSICS_SHAPE_SPHERE; rpb.mass_kg = 150.0f;
    rpb.dimensions_m[0] = 0.6f; rpb.dimensions_m[1] = 0.6f; rpb.dimensions_m[2] = 0.6f;
    rpb.collision_layer = SAGE_PHYS_LAYER_VEHICLE; rpb.collision_mask = SAGE_PHYS_MASK_ALL;
    (void)sage_ecs_transform_set(ecs, ram, &rtf);
    (void)sage_ecs_physics_body_set(ecs, ram, &rpb);
    (void)sage_phys_body_add(phys, ram);
    float rvel[3] = { 0.0f, 0.0f, -18.0f };
    float ravel[3] = { 0.0f, 0.0f, 0.0f };
    (void)sage_phys_body_set_velocity(phys, ram, rvel, ravel);

    float focus[3] = { 0.0f, 0.0f, -10.0f };
    const float dt = 1.0f / 60.0f;
    int buoyant_hits = 0;
    for (int f = 0; f < 180; ++f) {
        if (sage_vfx_apply_buoyancy(vfx, ecs, phys, crate, 1.6f, dt)) buoyant_hits++;
        sage_ecs_advance(ecs, dt);
        SageContactEvent evs[32];
        int32_t n = sage_phys_contacts_poll(phys, evs, 32);
        if (n > 0) (void)sage_vfx_ingest_contacts(vfx, ecs, phys, evs, (uint32_t)n);
        sage_vfx_update(vfx, focus, NULL, dt);
    }

    /* Verify water wave normal & crate buoyancy equilibrium (did not sink to abyss!) */
    float wn[3];
    sage_vfx_water_normal(vfx, 0.0f, -26.0f, wn);
    float wn_len = sqrtf(wn[0]*wn[0] + wn[1]*wn[1] + wn[2]*wn[2]);
    TEST_ASSERT(fabsf(wn_len - 1.0f) < 1e-3f && wn[1] > 0.7f, "water normal is upward unit vector");

    const SageTransform* final_crate = sage_ecs_transform_get(ecs, crate);
    TEST_ASSERT(final_crate != NULL && buoyant_hits > 60 &&
                final_crate->position_m[1] > -1.0f && final_crate->position_m[1] < 2.0f,
                "Archimedes buoyancy kept dropped crate floating stably on water surface");

    /* Verify collision shattered the pre-fractured prop into 8 dynamic shards + impact decal */
    SageVfxStats vst;
    sage_vfx_get_stats(vfx, &vst);
    TEST_ASSERT(vst.total_fractures == 1u && vst.active_shards == 8u && vst.total_decals_spawned >= 1u,
                "high-impulse collision shattered pre-fractured prop into 8 dynamic shards + decal");

    printf("  [PASS] buoyant water (crate_y=%.2f m, hits=%d) & rigid-body fracture (shards=%u decals=%llu)\n",
           final_crate->position_m[1], buoyant_hits, vst.active_shards,
           (unsigned long long)vst.total_decals_spawned);

    sage_vfx_destroy(vfx);
    (void)sage_phys_world_unbind(phys);
    (void)sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(ecs);
    return 0;
}

static int test_kumo_ink_golden_parity(void) {
    SagePlatform* p1 = sage_platform_kumo_ink_create(64, 36, NULL);
    SagePlatform* p2 = sage_platform_kumo_ink_create(64, 36, NULL);
    TEST_ASSERT(p1 && p2, "kumo-ink platforms created");

    uint8_t px[64u * 36u * 4u];
    for (size_t i = 0u; i < 64u * 36u; ++i) {
        px[i*4u + 0u] = (uint8_t)(i & 0xFFu);
        px[i*4u + 1u] = (uint8_t)((i * 3u) & 0xFFu);
        px[i*4u + 2u] = (uint8_t)((i * 7u) & 0xFFu);
        px[i*4u + 3u] = 255u;
    }
    TEST_ASSERT(sage_platform_present_rgba8(p1, px, 64, 36, 64 * 4, NULL, NULL, 0u) == SAGE_OK, "p1 present");
    TEST_ASSERT(sage_platform_present_rgba8(p2, px, 64, 36, 64 * 4, NULL, NULL, 0u) == SAGE_OK, "p2 present");
    uint64_t f1 = 0u, f2 = 0u;
    uint32_t c1 = sage_platform_kumo_golden_crc32(p1, &f1);
    uint32_t c2 = sage_platform_kumo_golden_crc32(p2, &f2);
    TEST_ASSERT(c1 != 0u && c1 == c2 && f1 == 1u && f2 == 1u, "kumo-ink golden CRC32 deterministic");

    sage_platform_destroy(p1);
    sage_platform_destroy(p2);
    printf("  [PASS] kumo-ink bring-up HAL golden-frame CRC32 parity (0x%08x)\n", c1);
    return 0;
}

int main(void) {
    (void)sage_build_id_string();
    printf("Running sage_vfx_test (M12 VFX, Water, Destruction & KUMO Bring-Up)...\n");
    if (test_particles_compute_and_decals() != 0) return 1;
    if (test_buoyant_water_and_destruction() != 0) return 1;
    if (test_kumo_ink_golden_parity() != 0) return 1;
    printf("ALL sage_vfx_test CHECKS PASSED!\n");
    return 0;
}
