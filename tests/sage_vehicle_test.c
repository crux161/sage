/*
 * M6 Physics Expansion, Character Controller, Raycast Vehicle, Determinism
 * Replay, and NIMBUS SDK Build-ID Stamp Test (sage_vehicle_test, pure C99).
 */
#include "sage/sage_asset.h"
#include "sage/sage_audio.h"
#include "sage/sage_build_info.h"
#include "sage/sage_ecs.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_sky.h"
#include "sage/sage_vehicle.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static void test_build_info(void) {
    SageBuildInfo bi;
    sage_build_info_get(&bi);
    CHECK(bi.full_stamp != NULL && bi.full_stamp[0] != '\0');
    CHECK(bi.physics_backend != NULL && bi.physics_backend[0] != '\0');
    CHECK(strcmp(bi.full_stamp, sage_build_id_string()) == 0);
    if (bi.built_with_nimbus_sdk) {
        CHECK(bi.nimbus_sdk_build_id && bi.nimbus_sdk_build_id[0] != '\0');
        CHECK(bi.nimbus_sdk_version && bi.nimbus_sdk_version[0] != '\0');
        CHECK(bi.nimbus_sdk_target && bi.nimbus_sdk_target[0] != '\0');
        CHECK(strstr(bi.full_stamp, "SAGE_NIMBUS_SDK:") != NULL);
        CHECK(strstr(bi.full_stamp, bi.nimbus_sdk_build_id) != NULL);
        printf("sage_vehicle_test: NIMBUS SDK stamp verified: %s\n", bi.full_stamp);
    } else {
        printf("sage_vehicle_test: host build stamp: %s\n", bi.full_stamp);
    }
}

static void test_shapes_queries_and_layers(SageAssetManager* mgr) {
    SageWorldConfig wcfg = { 64u, 1.0f / 60.0f, 8u };
    SageWorld* w = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* p = sage_phys_world_create(&pcfg);
    SageEntity e_hf, e_mesh, e_comp, e_hull, e_ghost_a, e_ghost_b;
    SageTransform tf;
    SagePhysicsBody pb;
    SageRayHit rhit;
    SageSweepHit shit;
    SageEntity ov[8];
    int32_t ov_count;
    int i;

    CHECK(w && p && sage_phys_world_bind(p, w) == SAGE_OK);

    /* 1. Static Heightfield (9x9 gentle bowl) */
    {
        float heights[81];
        for (int z = 0; z < 9; ++z) {
            for (int x = 0; x < 9; ++x) {
                float dx = (float)(x - 4) * 0.5f;
                float dz = (float)(z - 4) * 0.5f;
                heights[z * 9 + x] = 0.25f * sinf(dx) * cosf(dz);
            }
        }
        e_hf = sage_ecs_entity_create(w);
        sage_transform_identity(&tf);
        memset(&pb, 0, sizeof(pb));
        pb.shape = SAGE_PHYSICS_SHAPE_HEIGHTFIELD;
        pb.flags = SAGE_PHYSICS_BODY_STATIC;
        pb.material_tag = SAGE_SURFACE_DIRT;
        pb.collision_layer = SAGE_PHYS_LAYER_STATIC;
        pb.collision_mask = SAGE_PHYS_MASK_ALL;
        pb.friction = 0.8f;
        CHECK(sage_ecs_transform_set(w, e_hf, &tf) == SAGE_OK);
        CHECK(sage_ecs_physics_body_set(w, e_hf, &pb) == SAGE_OK);
        CHECK(sage_phys_body_add_heightfield(p, e_hf, heights, 9u, 2.0f, 1.0f) == SAGE_OK);
    }

    /* 2. Static Triangle Mesh loaded from glTF/SAGEMSH2 ("meshes/arena_cube") */
    {
        SageAssetHandle h_mesh = 0u;
        SageMeshAssetView mv;
        memset(&mv, 0, sizeof(mv));
        if (mgr &&
            sage_asset_load(mgr, "meshes/arena_cube", SAGE_ASSET_MESH, &h_mesh) == SAGE_OK &&
            sage_asset_get_mesh(mgr, h_mesh, &mv) == SAGE_OK &&
            mv.vertex_count >= 3u && mv.index_count >= 3u) {
            float* pts = (float*)malloc((size_t)mv.vertex_count * 3u * sizeof(float));
            CHECK(pts != NULL);
            if (pts) {
                for (uint32_t k = 0u; k < mv.vertex_count; ++k) {
                    pts[k * 3u + 0u] = mv.vertices[k].position[0];
                    pts[k * 3u + 1u] = mv.vertices[k].position[1];
                    pts[k * 3u + 2u] = mv.vertices[k].position[2];
                }
                e_mesh = sage_ecs_entity_create(w);
                sage_transform_identity(&tf);
                tf.position_m[0] = 6.0f; tf.position_m[1] = 1.0f; tf.position_m[2] = 0.0f;
                memset(&pb, 0, sizeof(pb));
                pb.shape = SAGE_PHYSICS_SHAPE_MESH;
                pb.flags = SAGE_PHYSICS_BODY_STATIC;
                pb.material_tag = SAGE_SURFACE_RAMP;
                pb.collision_layer = SAGE_PHYS_LAYER_STATIC;
                pb.collision_mask = SAGE_PHYS_MASK_ALL;
                CHECK(sage_ecs_transform_set(w, e_mesh, &tf) == SAGE_OK);
                CHECK(sage_ecs_physics_body_set(w, e_mesh, &pb) == SAGE_OK);
                CHECK(sage_phys_body_add_triangle_mesh(p, e_mesh, pts, mv.vertex_count,
                                                       mv.indices, mv.index_count) == SAGE_OK);
                free(pts);
            }
        }
    }

    /* 3. Dynamic Compound Shape + Dynamic Convex Hull */
    {
        SageCompoundSubShape subs[2];
        memset(subs, 0, sizeof(subs));
        subs[0].shape = SAGE_PHYSICS_SHAPE_BOX;
        subs[0].dimensions_m[0] = 0.5f; subs[0].dimensions_m[1] = 0.25f; subs[0].dimensions_m[2] = 0.5f;
        subs[1].shape = SAGE_PHYSICS_SHAPE_SPHERE;
        subs[1].local_pos_m[1] = 0.45f;
        subs[1].dimensions_m[0] = 0.30f;

        e_comp = sage_ecs_entity_create(w);
        sage_transform_identity(&tf);
        tf.position_m[0] = 0.0f; tf.position_m[1] = 2.0f; tf.position_m[2] = 0.0f;
        memset(&pb, 0, sizeof(pb));
        pb.shape = SAGE_PHYSICS_SHAPE_COMPOUND;
        pb.mass_kg = 5.0f; pb.friction = 0.6f; pb.restitution = 0.1f;
        pb.collision_layer = SAGE_PHYS_LAYER_VEHICLE;
        pb.collision_mask = SAGE_PHYS_MASK_ALL;
        CHECK(sage_ecs_transform_set(w, e_comp, &tf) == SAGE_OK);
        CHECK(sage_ecs_physics_body_set(w, e_comp, &pb) == SAGE_OK);
        CHECK(sage_phys_body_add_compound(p, e_comp, subs, 2u) == SAGE_OK);
    }
    {
        static const float kPyramid[15] = {
            -0.5f, 0.0f, -0.5f,  0.5f, 0.0f, -0.5f,
             0.5f, 0.0f,  0.5f, -0.5f, 0.0f,  0.5f,
             0.0f, 0.9f,  0.0f
        };
        e_hull = sage_ecs_entity_create(w);
        sage_transform_identity(&tf);
        tf.position_m[0] = -3.0f; tf.position_m[1] = 2.0f; tf.position_m[2] = 0.0f;
        memset(&pb, 0, sizeof(pb));
        pb.shape = SAGE_PHYSICS_SHAPE_CONVEX_HULL;
        pb.mass_kg = 3.0f; pb.friction = 0.5f;
        pb.collision_layer = SAGE_PHYS_LAYER_DEBRIS;
        pb.collision_mask = SAGE_PHYS_MASK_ALL;
        CHECK(sage_ecs_transform_set(w, e_hull, &tf) == SAGE_OK);
        CHECK(sage_ecs_physics_body_set(w, e_hull, &pb) == SAGE_OK);
        CHECK(sage_phys_body_add_convex_hull(p, e_hull, kPyramid, 5u) == SAGE_OK);
    }

    /* 4. Collision Layer/Mask Filtering (two stacked spheres on disjoint masks pass through) */
    e_ghost_a = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[0] = 0.0f; tf.position_m[1] = 5.0f; tf.position_m[2] = 5.0f;
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_SPHERE; pb.flags = SAGE_PHYSICS_BODY_STATIC;
    pb.dimensions_m[0] = 0.6f;
    pb.collision_layer = (1u << 8);
    pb.collision_mask = (1u << 8);
    CHECK(sage_ecs_transform_set(w, e_ghost_a, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_ghost_a, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_ghost_a) == SAGE_OK);

    e_ghost_b = sage_ecs_entity_create(w);
    tf.position_m[1] = 6.2f;
    pb.flags = 0u; pb.mass_kg = 1.0f;
    pb.collision_layer = (1u << 9);
    pb.collision_mask = (1u << 9); /* Cannot collide with e_ghost_a (bit 8)! */
    CHECK(sage_ecs_transform_set(w, e_ghost_b, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_ghost_b, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_ghost_b) == SAGE_OK);

    for (i = 0; i < 60; ++i) CHECK(sage_ecs_advance(w, 1.0f / 60.0f) == SAGE_OK);

    /* Compound & hull settle on heightfield; ghost_b falls straight through ghost_a */
    CHECK(sage_ecs_transform_get(w, e_comp)->position_m[1] > -0.5f &&
          sage_ecs_transform_get(w, e_comp)->position_m[1] < 1.8f);
    CHECK(sage_ecs_transform_get(w, e_hull)->position_m[1] > -0.5f &&
          sage_ecs_transform_get(w, e_hull)->position_m[1] < 1.8f);
    CHECK(sage_ecs_transform_get(w, e_ghost_b)->position_m[1] < 3.0f);

    /* 5. Filtered Raycast, Sphere Sweep, Capsule Sweep, Sphere Overlap & AABB Overlap */
    {
        const float from[3] = { 0.0f, 8.0f, 5.0f };
        const float to[3]   = { 0.0f, 3.0f, 5.0f };
        CHECK(sage_phys_raycast_filtered(p, from, to, (1u << 8), SAGE_NULL_ENTITY, &rhit) == SAGE_OK);
        CHECK(rhit.entity == e_ghost_a);
        CHECK(sage_phys_raycast_filtered(p, from, to, (1u << 9), SAGE_NULL_ENTITY, &rhit) == SAGE_ERR_NOT_FOUND);
        CHECK(sage_phys_raycast_filtered(p, from, to, SAGE_PHYS_MASK_ALL, e_ghost_a, &rhit) == SAGE_ERR_NOT_FOUND);

        CHECK(sage_phys_sweep_sphere(p, 0.25f, from, to, (1u << 8), SAGE_NULL_ENTITY, &shit) == SAGE_OK);
        CHECK(shit.entity == e_ghost_a);
        CHECK(sage_phys_sweep_capsule(p, 0.25f, 0.3f, from, to, (1u << 8), SAGE_NULL_ENTITY, &shit) == SAGE_OK);
        CHECK(shit.entity == e_ghost_a);

        const float center[3] = { 0.0f, 5.0f, 5.0f };
        ov_count = sage_phys_overlap_sphere(p, center, 1.0f, (1u << 8), SAGE_NULL_ENTITY, ov, 8);
        CHECK(ov_count == 1 && ov[0] == e_ghost_a);

        const float mn[3] = { -1.0f, 4.0f, 4.0f };
        const float mx[3] = {  1.0f, 6.0f, 6.0f };
        ov_count = sage_phys_overlap_aabb(p, mn, mx, (1u << 8), SAGE_NULL_ENTITY, ov, 8);
        CHECK(ov_count == 1 && ov[0] == e_ghost_a);
    }

    sage_phys_world_destroy(p);
    sage_ecs_world_destroy(w);
}

static void test_constraints(void) {
    SageWorldConfig wcfg = { 32u, 1.0f / 60.0f, 8u };
    SageWorld* w = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* p = sage_phys_world_create(&pcfg);
    SageEntity e_hinge, e_slider, e_cone, e_spring;
    SageTransform tf;
    SagePhysicsBody pb;
    SagePhysicsConstraint c_hinge = 0u, c_slider = 0u, c_cone = 0u, c_spring = 0u;
    SagePhysicsConstraintDesc cd;
    int i;

    CHECK(w && p && sage_phys_world_bind(p, w) == SAGE_OK);

    /* 1. Motorized Hinge */
    e_hinge = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[0] = 0.0f; tf.position_m[1] = 2.0f; tf.position_m[2] = 0.0f;
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_BOX; pb.mass_kg = 2.0f;
    pb.dimensions_m[0] = 0.8f; pb.dimensions_m[1] = 0.2f; pb.dimensions_m[2] = 0.2f;
    CHECK(sage_ecs_transform_set(w, e_hinge, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_hinge, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_hinge) == SAGE_OK);

    memset(&cd, 0, sizeof(cd));
    cd.type = SAGE_CONSTRAINT_HINGE;
    cd.entity_a = e_hinge; cd.entity_b = SAGE_NULL_ENTITY;
    cd.anchor_world_m[0] = -0.8f; cd.anchor_world_m[1] = 2.0f; cd.anchor_world_m[2] = 0.0f;
    cd.axis_world[1] = 1.0f;
    cd.limit_min = 1.0f; cd.limit_max = -1.0f; /* Free rotation */
    CHECK(sage_phys_constraint_create(p, &cd, &c_hinge) == SAGE_OK);
    CHECK(sage_phys_constraint_set_motor(p, c_hinge, 3.0f, 40.0f) == SAGE_OK);

    /* 2. Slider along X */
    e_slider = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[0] = 5.0f; tf.position_m[1] = 2.0f; tf.position_m[2] = 0.0f;
    CHECK(sage_ecs_transform_set(w, e_slider, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_slider, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_slider) == SAGE_OK);
    memset(&cd, 0, sizeof(cd));
    cd.type = SAGE_CONSTRAINT_SLIDER;
    cd.entity_a = e_slider; cd.entity_b = SAGE_NULL_ENTITY;
    cd.anchor_world_m[0] = 5.0f; cd.anchor_world_m[1] = 2.0f;
    cd.axis_world[0] = 1.0f;
    cd.limit_min = -1.5f; cd.limit_max = 1.5f;
    CHECK(sage_phys_constraint_create(p, &cd, &c_slider) == SAGE_OK);
    CHECK(sage_phys_constraint_set_motor(p, c_slider, 2.0f, 30.0f) == SAGE_OK);

    /* 3. Cone-Twist Pendulum */
    e_cone = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[0] = 10.0f; tf.position_m[1] = 2.0f; tf.position_m[2] = 0.0f;
    CHECK(sage_ecs_transform_set(w, e_cone, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_cone, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_cone) == SAGE_OK);
    memset(&cd, 0, sizeof(cd));
    cd.type = SAGE_CONSTRAINT_CONE_TWIST;
    cd.entity_a = e_cone; cd.entity_b = SAGE_NULL_ENTITY;
    cd.anchor_world_m[0] = 10.0f; cd.anchor_world_m[1] = 3.0f;
    cd.axis_world[1] = -1.0f;
    cd.cone_half_angle_rad = 0.6f; cd.twist_half_angle_rad = 0.4f;
    CHECK(sage_phys_constraint_create(p, &cd, &c_cone) == SAGE_OK);

    /* 4. 6-DOF Spring suspended vertically */
    e_spring = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[0] = 15.0f; tf.position_m[1] = 2.0f; tf.position_m[2] = 0.0f;
    CHECK(sage_ecs_transform_set(w, e_spring, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_spring, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_spring) == SAGE_OK);
    memset(&cd, 0, sizeof(cd));
    cd.type = SAGE_CONSTRAINT_SIX_DOF_SPRING;
    cd.entity_a = e_spring; cd.entity_b = SAGE_NULL_ENTITY;
    cd.anchor_world_m[0] = 15.0f; cd.anchor_world_m[1] = 2.0f;
    cd.axis_world[0] = 1.0f; cd.normal_world[1] = 1.0f;
    cd.linear_limit_min[1] = -1.0f; cd.linear_limit_max[1] = 1.0f;
    cd.spring_frequency_hz = 2.5f; cd.spring_damping = 0.4f;
    CHECK(sage_phys_constraint_create(p, &cd, &c_spring) == SAGE_OK);

    for (i = 0; i < 45; ++i) CHECK(sage_ecs_advance(w, 1.0f / 60.0f) == SAGE_OK);

    /* Hinge stayed at y ~ 2.0 while rotating; slider moved along +X; spring held above y=0.8 */
    CHECK(fabsf(sage_ecs_transform_get(w, e_hinge)->position_m[1] - 2.0f) < 0.25f);
    CHECK(sage_ecs_transform_get(w, e_slider)->position_m[0] > 5.3f);
    CHECK(sage_ecs_transform_get(w, e_spring)->position_m[1] > 0.8f);

    CHECK(sage_phys_constraint_destroy(p, c_hinge) == SAGE_OK);
    CHECK(sage_phys_constraint_destroy(p, c_slider) == SAGE_OK);
    CHECK(sage_phys_constraint_destroy(p, c_cone) == SAGE_OK);
    CHECK(sage_phys_constraint_destroy(p, c_spring) == SAGE_OK);

    sage_phys_world_destroy(p);
    sage_ecs_world_destroy(w);
}

static void test_character_controller(void) {
    SageWorldConfig wcfg = { 16u, 1.0f / 60.0f, 8u };
    SageWorld* w = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* p = sage_phys_world_create(&pcfg);
    SageEntity e_floor, e_step, e_plat;
    SageTransform tf;
    SagePhysicsBody pb;
    SageCharacterConfig ccfg = sage_char_config_default();
    const float start_pos[3] = { 0.0f, 1.4f, 0.0f };
    SageCharacterController* cc = sage_char_create(&ccfg, start_pos);
    int i;

    CHECK(w && p && cc && sage_phys_world_bind(p, w) == SAGE_OK);

    /* Floor */
    e_floor = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[1] = -0.5f;
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_BOX; pb.flags = SAGE_PHYSICS_BODY_STATIC;
    pb.dimensions_m[0] = 20.0f; pb.dimensions_m[1] = 0.5f; pb.dimensions_m[2] = 20.0f;
    CHECK(sage_ecs_transform_set(w, e_floor, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_floor, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_floor) == SAGE_OK);

    /* 0.25m stair step at x = 2.0..5.0 */
    e_step = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[0] = 3.5f; tf.position_m[1] = 0.125f;
    pb.dimensions_m[0] = 1.5f; pb.dimensions_m[1] = 0.125f; pb.dimensions_m[2] = 4.0f;
    CHECK(sage_ecs_transform_set(w, e_step, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_step, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_step) == SAGE_OK);

    /* Moving kinematic platform at z = 8 */
    e_plat = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[0] = 0.0f; tf.position_m[1] = 0.5f; tf.position_m[2] = 8.0f;
    pb.flags = SAGE_PHYSICS_BODY_KINEMATIC;
    pb.dimensions_m[0] = 2.5f; pb.dimensions_m[1] = 0.2f; pb.dimensions_m[2] = 2.5f;
    CHECK(sage_ecs_transform_set(w, e_plat, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_plat, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_plat) == SAGE_OK);

    /* Drop to floor, then walk +X up the 0.25m stair step */
    for (i = 0; i < 30; ++i) {
        const float zero[2] = { 0.0f, 0.0f };
        sage_char_update(cc, p, zero, 0, 1.0f / 60.0f);
    }
    CHECK(sage_char_state(cc)->grounded == 1);
    float floor_y = sage_char_state(cc)->position_m[1];

    for (i = 0; i < 65; ++i) {
        const float walk[2] = { 3.2f, 0.0f };
        sage_char_update(cc, p, walk, 0, 1.0f / 60.0f);
    }
    /* Character should have climbed up onto the 0.25m step */
    CHECK(sage_char_state(cc)->position_m[0] > 2.2f);
    CHECK(sage_char_state(cc)->position_m[1] > floor_y + 0.18f);

    /* Jump cleanly */
    {
        const float zero[2] = { 0.0f, 0.0f };
        float before_y = sage_char_state(cc)->position_m[1];
        sage_char_update(cc, p, zero, 1, 1.0f / 60.0f);
        for (i = 0; i < 10; ++i) sage_char_update(cc, p, zero, 0, 1.0f / 60.0f);
        CHECK(sage_char_state(cc)->position_m[1] > before_y + 0.45f);
    }

    /* Moving platform carry */
    {
        const float plat_start[3] = { 0.0f, 1.75f, 8.0f };
        const float zero[2] = { 0.0f, 0.0f };
        sage_char_set_position(cc, plat_start);
        for (i = 0; i < 35; ++i) {
            SageTransform ptf = *sage_ecs_transform_get(w, e_plat);
            ptf.position_m[0] += 3.0f * (1.0f / 60.0f);
            (void)sage_ecs_transform_set(w, e_plat, &ptf);
            CHECK(sage_ecs_advance(w, 1.0f / 60.0f) == SAGE_OK);
            sage_char_update(cc, p, zero, 0, 1.0f / 60.0f);
        }
        CHECK(sage_char_state(cc)->position_m[0] > 0.8f);
    }

    sage_char_destroy(cc);
    sage_phys_world_destroy(p);
    sage_ecs_world_destroy(w);
}

typedef struct ReplayResult {
    float pos[3];
    float rot[4];
    float vel[3];
    float rpm;
    int32_t gear;
    float peak_speed_kmh;
    float peak_skid;
} ReplayResult;

static ReplayResult run_vehicle_replay(const SageVehicleInput* stream,
                                       uint32_t step_count,
                                       SageWeatherPreset weather) {
    SageWorldConfig wcfg = { 16u, 1.0f / 60.0f, 8u };
    SageWorld* w = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* p = sage_phys_world_create(&pcfg);
    SageSkyConfig scfg = sage_sky_config_default();
    SageSky* sky;
    SageEntity e_ground, e_car;
    SageTransform tf;
    SagePhysicsBody pb;
    SageVehicleConfig vcfg = sage_vehicle_config_default();
    SageVehicle* veh;
    ReplayResult res;
    uint32_t i;

    memset(&res, 0, sizeof(res));
    scfg.initial_preset = weather;
    sky = sage_sky_create(&scfg, NULL);
    CHECK(w && p && sky && sage_phys_world_bind(p, w) == SAGE_OK);

    e_ground = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[1] = -0.5f;
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_BOX; pb.flags = SAGE_PHYSICS_BODY_STATIC;
    pb.material_tag = SAGE_SURFACE_ASPHALT;
    pb.dimensions_m[0] = 200.0f; pb.dimensions_m[1] = 0.5f; pb.dimensions_m[2] = 200.0f;
    pb.friction = 0.9f;
    CHECK(sage_ecs_transform_set(w, e_ground, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_ground, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_ground) == SAGE_OK);

    e_car = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[1] = 0.85f;
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.mass_kg = vcfg.chassis_mass_kg;
    pb.friction = 0.25f; pb.restitution = 0.05f;
    pb.collision_layer = SAGE_PHYS_LAYER_VEHICLE;
    pb.collision_mask = SAGE_PHYS_MASK_ALL;
    pb.dimensions_m[0] = 0.92f; pb.dimensions_m[1] = 0.36f; pb.dimensions_m[2] = 2.05f;
    CHECK(sage_ecs_transform_set(w, e_car, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w, e_car, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(p, e_car) == SAGE_OK);

    veh = sage_vehicle_create(e_car, &vcfg, NULL);
    CHECK(veh != NULL);

    for (i = 0u; i < step_count; ++i) {
        const SageVehicleTelemetry* tel;
        sage_vehicle_step(veh, w, p, sky, &stream[i], 1.0f / 60.0f);
        CHECK(sage_ecs_advance(w, 1.0f / 60.0f) == SAGE_OK);
        tel = sage_vehicle_telemetry(veh);
        if (tel->speed_kmh > res.peak_speed_kmh) res.peak_speed_kmh = tel->speed_kmh;
        if (tel->skid_intensity > res.peak_skid) res.peak_skid = tel->skid_intensity;
    }

    {
        const SageTransform* end_tf = sage_ecs_transform_get(w, e_car);
        const SageVehicleTelemetry* tel = sage_vehicle_telemetry(veh);
        float ang[3];
        memcpy(res.pos, end_tf->position_m, sizeof(res.pos));
        memcpy(res.rot, end_tf->rotation_xyzw, sizeof(res.rot));
        (void)sage_phys_body_get_velocity(p, e_car, res.vel, ang);
        res.rpm = tel->rpm;
        res.gear = tel->gear;
    }

    sage_vehicle_destroy(veh);
    sage_sky_destroy(sky);
    sage_phys_world_destroy(p);
    sage_ecs_world_destroy(w);
    return res;
}

static void test_vehicle_determinism_and_audio(SageAssetManager* mgr) {
    enum { N_STEPS = 180 };
    SageVehicleInput stream[N_STEPS];
    ReplayResult r_dry_1, r_dry_2, r_wet;
    int i;

    for (i = 0; i < N_STEPS; ++i) {
        memset(&stream[i], 0, sizeof(stream[i]));
        if (i < 95) {
            stream[i].throttle = 1.0f;
        } else if (i < 145) {
            stream[i].throttle = 0.85f;
            stream[i].steer = 0.85f;
            stream[i].handbrake = (i < 120) ? 1 : 0;
        } else {
            stream[i].brake = 0.9f;
            stream[i].steer = -0.35f;
        }
    }

    r_dry_1 = run_vehicle_replay(stream, N_STEPS, SAGE_WEATHER_CLEAR);
    r_dry_2 = run_vehicle_replay(stream, N_STEPS, SAGE_WEATHER_CLEAR);
    r_wet   = run_vehicle_replay(stream, N_STEPS, SAGE_WEATHER_THUNDERSTORM);

    /* Vehicle accelerated well, shifted gears, and triggered drift skid */
    CHECK(r_dry_1.peak_speed_kmh > 35.0f);
    CHECK(r_dry_1.peak_skid > 0.25f);
    CHECK(r_dry_1.pos[2] < -10.0f);

    /* Deterministic replay parity: run 1 == run 2 */
    for (i = 0; i < 3; ++i) {
        CHECK(fabsf(r_dry_1.pos[i] - r_dry_2.pos[i]) < 1e-4f);
        CHECK(fabsf(r_dry_1.vel[i] - r_dry_2.vel[i]) < 1e-4f);
    }
    for (i = 0; i < 4; ++i) {
        CHECK(fabsf(r_dry_1.rot[i] - r_dry_2.rot[i]) < 1e-4f);
    }
    CHECK(r_dry_1.gear == r_dry_2.gear);
    CHECK(fabsf(r_dry_1.rpm - r_dry_2.rpm) < 1e-3f);

    /* Wet storm surface genuinely changes drift trajectory compared to dry asphalt */
    {
        float dx = r_dry_1.pos[0] - r_wet.pos[0];
        float dz = r_dry_1.pos[2] - r_wet.pos[2];
        CHECK(sqrtf(dx * dx + dz * dz) > 0.35f);
    }

    /* Engine & skid QOA audio telemetry export */
    if (mgr) {
        SageAssetHandle h_bank = 0u;
        SageAudioBankView bv;
        if (sage_asset_load(mgr, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &h_bank) == SAGE_OK &&
            sage_asset_get_audio_bank(mgr, h_bank, &bv) == SAGE_OK) {
            uint32_t e_idx = 0u, s_idx = 0u;
            CHECK(sage_audio_bank_find_stream(&bv, "engine", &e_idx) == SAGE_OK);
            CHECK(sage_audio_bank_find_stream(&bv, "skid", &s_idx) == SAGE_OK);
            SageAudioConfig acfg = sage_audio_config_default();
            SageAudioMixer* mixer = sage_audio_mixer_create(&acfg);
            if (mixer) {
                float epcm[2048], spcm[2048], out[512];
                uint32_t ge = 0u, gs = 0u;
                SageAudioBus bus = 0u;
                SageAudioClip ce = 0u, cs = 0u;
                SageAudioStem se = 0u, ss = 0u;
                SageAudioParameter pr = 0u, ps = 0u;
                SageVehicleConfig vcfg = sage_vehicle_config_default();
                SageVehicle* veh = sage_vehicle_create((SageEntity)1u, &vcfg, NULL);
                float energy = 0.0f;

                CHECK(sage_audio_bank_decode_f32(&bv, e_idx, 0u, 2048u, epcm, &ge) == SAGE_OK && ge > 0u);
                CHECK(sage_audio_bank_decode_f32(&bv, s_idx, 0u, 2048u, spcm, &gs) == SAGE_OK && gs > 0u);
                CHECK(sage_audio_bus_create(mixer, "vehicle", &bus) == SAGE_OK);
                CHECK(sage_audio_clip_register(mixer, epcm, ge, 1u, &ce) == SAGE_OK);
                CHECK(sage_audio_clip_register(mixer, spcm, gs, 1u, &cs) == SAGE_OK);
                CHECK(sage_audio_stem_create(mixer, "engine", ce, bus, &se) == SAGE_OK);
                CHECK(sage_audio_stem_create(mixer, "skid", cs, bus, &ss) == SAGE_OK);
                CHECK(sage_audio_parameter_create(mixer, "rpm", 0.0f, &pr) == SAGE_OK);
                CHECK(sage_audio_parameter_create(mixer, "skid", 0.0f, &ps) == SAGE_OK);
                CHECK(sage_audio_music_start(mixer, 1) == SAGE_OK);

                sage_vehicle_notify_impact(veh, 3200.0f);
                CHECK(sage_vehicle_telemetry(veh)->camera_shake > 0.5f);
                sage_vehicle_apply_audio(veh, mixer, se, ss, pr, ps);
                CHECK(sage_audio_mix(mixer, out, 256u) == SAGE_OK);
                for (i = 0; i < 512; ++i) energy += fabsf(out[i]);
                CHECK(energy > 0.01f);

                sage_vehicle_destroy(veh);
                sage_audio_mixer_destroy(mixer);
            }
        }
    }

    printf("sage_vehicle_test: %s replay deterministic (peak=%.1f km/h, skid=%.2f, dry=(%.2f,%.2f), wet=(%.2f,%.2f))\n",
           sage_phys_backend_name(), r_dry_1.peak_speed_kmh, r_dry_1.peak_skid,
           r_dry_1.pos[0], r_dry_1.pos[2], r_wet.pos[0], r_wet.pos[2]);
}

int main(int argc, char** argv) {
    const char* pack_dir = (argc >= 2) ? argv[1] : ".";
    const char* pack_name = (argc >= 3) ? argv[2] : "demo.sagepack";
    SageVfs* vfs = sage_vfs_stdio_create(pack_dir, NULL);
    SageAssetManager* mgr = NULL;

    test_build_info();

    if (vfs) {
        SageAssetManagerConfig acfg = sage_asset_manager_config_default();
        mgr = sage_asset_manager_create(&acfg, NULL);
        if (mgr && sage_asset_mount_pack(mgr, vfs, pack_name) != SAGE_OK) {
            sage_asset_manager_destroy(mgr);
            mgr = NULL;
        }
    }

    test_shapes_queries_and_layers(mgr);
    test_constraints();
    test_character_controller();
    test_vehicle_determinism_and_audio(mgr);

    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);

    if (g_failures > 0) {
        fprintf(stderr, "sage_vehicle_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("sage_vehicle_test: all checks passed\n");
    return 0;
}
