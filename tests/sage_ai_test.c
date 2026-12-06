/*
 * SAGE M10 AI, Navigation & Ambient Population unit/integration test (sage_ai_test).
 * Pure C99, KUMO/relibc + desktop safe.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "sage/sage_ai.h"
#include "sage/sage_build_info.h"
#include "sage/sage_ecs.h"
#include "sage/sage_phys.h"
#include "sage/sage_sky.h"

#define TEST_ASSERT(cond, msg)                                                 \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static int test_navmesh_and_pathfinding(void) {
    SageAiWorld* ai = NULL;
    SageNavMesh* nav = sage_ai_build_city_block_slice(&ai, NULL, NULL);
    TEST_ASSERT(nav != NULL && ai != NULL, "city block slice baked");

    /* Corner buildings are blocked; sidewalks, roads, crosswalks, and shelter are classified */
    TEST_ASSERT(sage_nav_walkable_count(nav) > 2000u, "navmesh has walkable cells");
    TEST_ASSERT(sage_nav_sample_area(nav, -22.0f, -22.0f) == SAGE_NAV_AREA_BLOCKED,
                "NW building interior is blocked");
    TEST_ASSERT(sage_nav_sample_area(nav, 0.0f, 0.0f) == SAGE_NAV_AREA_ROAD,
                "center intersection is roadway");
    TEST_ASSERT(sage_nav_sample_area(nav, 0.0f, -8.5f) == SAGE_NAV_AREA_CROSSWALK,
                "north crosswalk area tagged");
    TEST_ASSERT(sage_nav_sample_area(nav, 11.5f, -10.0f) == SAGE_NAV_AREA_SHELTER,
                "NE shelter awning area tagged");
    TEST_ASSERT(sage_nav_sample_area(nav, -9.5f, -18.0f) == SAGE_NAV_AREA_SIDEWALK,
                "west sidewalk area tagged");

    /* A* + string-pulling path from SW sidewalk to NE sidewalk avoids corner buildings */
    float start_p[3] = { -10.0f, 0.0f,  15.0f };
    float goal_p[3]  = {  10.0f, 0.0f, -15.0f };
    SageNavPath path;
    memset(&path, 0, sizeof(path));
    SageResult r = sage_nav_find_path(nav, start_p, goal_p, 1, &path);
    TEST_ASSERT(r == SAGE_OK, "A* path found across city block");
    TEST_ASSERT(path.count >= 2u && path.count < 24u, "string-pulled path is compact");
    for (uint32_t i = 0u; i < path.count; ++i) {
        SageNavArea a = sage_nav_sample_area(nav, path.points[i][0], path.points[i][2]);
        TEST_ASSERT(a != SAGE_NAV_AREA_BLOCKED, "no path waypoint inside blocked obstacle");
    }

    /* Nearest shelter query finds the NE rain shelter awning */
    float shelter_pos[3] = { 0.0f, 0.0f, 0.0f };
    r = sage_nav_find_nearest_area(nav, start_p, SAGE_NAV_AREA_SHELTER, shelter_pos);
    TEST_ASSERT(r == SAGE_OK, "nearest shelter query succeeded");
    TEST_ASSERT(sage_nav_sample_area(nav, shelter_pos[0], shelter_pos[2]) == SAGE_NAV_AREA_SHELTER,
                "returned shelter pos lies inside shelter area");

    sage_ai_world_destroy(ai);
    sage_nav_destroy(nav);
    printf("  [PASS] navmesh baking, area costs, A* + string-pulling & shelter query\n");
    return 0;
}

static int test_perception_and_los(void) {
    SageWorld* ecs = sage_ecs_world_create(NULL);
    TEST_ASSERT(ecs != NULL, "ecs world created");
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    TEST_ASSERT(phys != NULL, "physics world created");
    TEST_ASSERT(sage_phys_world_bind(phys, ecs) == SAGE_OK, "physics bound to ecs");

    /* Static wall at X = 0, Z = 0 blocking sightline from X = -6 to X = +6 */
    SageEntity wall = sage_ecs_entity_create(ecs);
    SageTransform wtf;
    sage_transform_identity(&wtf);
    wtf.position_m[0] = 0.0f;
    wtf.position_m[1] = 1.5f;
    wtf.position_m[2] = 0.0f;
    SagePhysicsBody wpb;
    memset(&wpb, 0, sizeof(wpb));
    wpb.shape = SAGE_PHYSICS_SHAPE_BOX;
    wpb.mass_kg = 0.0f; /* static */
    wpb.dimensions_m[0] = 0.5f;
    wpb.dimensions_m[1] = 3.0f;
    wpb.dimensions_m[2] = 6.0f;
    wpb.collision_layer = SAGE_PHYS_LAYER_STATIC;
    wpb.collision_mask = SAGE_PHYS_MASK_ALL;
    TEST_ASSERT(sage_ecs_transform_set(ecs, wall, &wtf) == SAGE_OK, "wall transform set");
    TEST_ASSERT(sage_ecs_physics_body_set(ecs, wall, &wpb) == SAGE_OK, "wall body component set");
    TEST_ASSERT(sage_phys_body_add(phys, wall) == SAGE_OK, "wall body added");
    sage_ecs_advance(ecs, 1.0f / 60.0f);

    float eye[3]    = { -6.0f, 1.5f, 0.0f };
    float fwd_px[3] = {  1.0f, 0.0f, 0.0f };
    float target_clear[3]   = { -2.0f, 1.5f, 0.5f };
    float target_blocked[3] = {  6.0f, 1.5f, 0.0f };
    float target_behind[3]  = { -9.0f, 1.5f, 0.0f };

    TEST_ASSERT(sage_ai_can_see(eye, fwd_px, target_clear, 1.0f, 20.0f,
                                phys, SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY) == 1,
                "clear target in front cone is visible");
    TEST_ASSERT(sage_ai_can_see(eye, fwd_px, target_blocked, 1.0f, 20.0f,
                                phys, SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY) == 0,
                "target behind solid physics wall is occluded");
    TEST_ASSERT(sage_ai_can_see(eye, fwd_px, target_behind, 1.0f, 20.0f,
                                phys, SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY) == 0,
                "target behind FOV cone is not visible");

    (void)sage_phys_world_unbind(phys);
    (void)sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(ecs);
    printf("  [PASS] perception sight cone + sage_phys raycast LOS occlusion\n");
    return 0;
}

static int test_utility_tree(void) {
    SageUtilityTree tree;
    sage_utility_tree_default_ped(&tree);

    SageUtilityContext calm = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    float score = 0.0f;
    TEST_ASSERT(sage_utility_evaluate(&tree, &calm, &score) == SAGE_PED_BEHAVIOR_STROLL,
                "calm context chooses STROLL");

    SageUtilityContext rainy = { 0.0f, 0.85f, 0.0f, 0.0f, 0.0f };
    TEST_ASSERT(sage_utility_evaluate(&tree, &rainy, &score) == SAGE_PED_BEHAVIOR_SEEK_SHELTER,
                "heavy rain context chooses SEEK_SHELTER");

    SageUtilityContext danger = { 0.90f, 0.85f, 0.0f, 0.0f, 0.0f };
    TEST_ASSERT(sage_utility_evaluate(&tree, &danger, &score) == SAGE_PED_BEHAVIOR_FLEE_DANGER,
                "imminent danger overrides rain and chooses FLEE_DANGER");

    SageUtilityContext curb = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
    TEST_ASSERT(sage_utility_evaluate(&tree, &curb, &score) == SAGE_PED_BEHAVIOR_YIELD_CURB,
                "oncoming traffic at curb chooses YIELD_CURB");

    printf("  [PASS] data-oriented utility tree action selection\n");
    return 0;
}

static int test_city_population_traffic_and_reactions(void) {
    SageAiWorldConfig cfg = sage_ai_config_default();
    cfg.max_peds = 16u;
    cfg.max_traffic = 6u;
    cfg.spawn_radius_m = 36.0f;
    cfg.despawn_radius_m = 48.0f;

    SageAiWorld* ai = NULL;
    SageNavMesh* nav = sage_ai_build_city_block_slice(&ai, &cfg, NULL);
    TEST_ASSERT(nav != NULL && ai != NULL, "city slice created");

    SageSkyConfig sky_cfg = sage_sky_config_default();
    SageSky* sky = sage_sky_create(&sky_cfg, NULL);
    TEST_ASSERT(sky != NULL, "sky created");
    sage_sky_set_weather(sky, SAGE_WEATHER_CLEAR);
    sage_sky_update(sky, 0.1f);

    float focus[3] = { 0.0f, 0.0f, 0.0f };
    const float dt = 1.0f / 30.0f;

    /* Phase 1: Calm sunny city traffic & pedestrians spawn and circulate */
    int saw_signal_flip = 0;
    int32_t initial_axis = -1;
    uint32_t max_yielding = 0u;
    float dry_speed_sum = 0.0f;
    uint32_t dry_speed_samples = 0u;

    for (int f = 0; f < 240; ++f) {
        sage_sky_update(sky, dt);
        sage_ai_update(ai, focus, NULL, sky, NULL, dt);
        const SageTrafficIntersection* inter = sage_ai_intersection_at(ai, 0u);
        if (inter) {
            if (initial_axis < 0) initial_axis = inter->green_axis;
            else if (inter->green_axis != initial_axis) saw_signal_flip = 1;
        }
        SageAiStats st;
        sage_ai_get_stats(ai, &st);
        if (st.cars_yielding > max_yielding) max_yielding = st.cars_yielding;
        for (uint32_t c = 0u; c < sage_ai_traffic_count(ai); ++c) {
            const SageTrafficCar* car = sage_ai_traffic_at(ai, c);
            if (car && car->active && !car->stopped_for_signal && !car->stopped_for_ped && car->speed_mps > 1.0f) {
                dry_speed_sum += car->speed_mps;
                dry_speed_samples++;
            }
        }
    }

    SageAiStats st;
    sage_ai_get_stats(ai, &st);
    TEST_ASSERT(st.active_peds >= 8u, "ambient pedestrians spawned");
    TEST_ASSERT(st.active_traffic >= 3u, "ambient lane traffic spawned");
    TEST_ASSERT(saw_signal_flip == 1, "intersection traffic signal cycled NS <-> EW");
    TEST_ASSERT(dry_speed_samples > 20u, "traffic cars cruised along lanes");
    float dry_avg_speed = dry_speed_sum / (float)dry_speed_samples;

    /* Verify crowd avoidance kept active peds from overlapping inside each other */
    for (uint32_t i = 0u; i < sage_ai_ped_count(ai); ++i) {
        const SagePedAgent* a = sage_ai_ped_at(ai, i);
        if (!a || !a->active) continue;
        for (uint32_t j = i + 1u; j < sage_ai_ped_count(ai); ++j) {
            const SagePedAgent* b = sage_ai_ped_at(ai, j);
            if (!b || !b->active) continue;
            float dx = a->pos[0] - b->pos[0];
            float dz = a->pos[2] - b->pos[2];
            TEST_ASSERT(sqrtf(dx*dx + dz*dz) > 0.20f, "crowd avoidance prevents ped collapse");
        }
    }

    /* Phase 2: Horn stimulus causes nearby pedestrians to react and flee */
    float horn_pos[3] = { 0.0f, 0.0f, 0.0f };
    for (uint32_t i = 0u; i < sage_ai_ped_count(ai); ++i) {
        const SagePedAgent* p = sage_ai_ped_at(ai, i);
        if (p && p->active) {
            memcpy(horn_pos, p->pos, sizeof(horn_pos));
            break;
        }
    }
    sage_ai_emit_stimulus(ai, SAGE_STIM_HORN, horn_pos, 25.0f, 0.95f, 1.5f);
    uint32_t peak_fleeing = 0u;
    for (int f = 0; f < 30; ++f) {
        sage_ai_update(ai, focus, NULL, sky, NULL, dt);
        sage_ai_get_stats(ai, &st);
        if (st.fleeing_peds > peak_fleeing) peak_fleeing = st.fleeing_peds;
    }
    sage_ai_get_stats(ai, &st);
    TEST_ASSERT(st.horn_reactions > 0u && peak_fleeing > 0u,
                "horn stimulus triggered pedestrian flee reactions");

    /* Phase 3: Collision stimulus triggers emergency car braking & collision reactions */
    float crash_pos[3] = { 0.0f, 0.0f, 0.0f };
    for (uint32_t c = 0u; c < sage_ai_traffic_count(ai); ++c) {
        const SageTrafficCar* car = sage_ai_traffic_at(ai, c);
        if (car && car->active) {
            memcpy(crash_pos, car->pos, sizeof(crash_pos));
            break;
        }
    }
    sage_ai_emit_stimulus(ai, SAGE_STIM_COLLISION, crash_pos, 30.0f, 1.0f, 1.5f);
    for (int f = 0; f < 25; ++f) {
        sage_ai_update(ai, focus, NULL, sky, NULL, dt);
    }
    sage_ai_get_stats(ai, &st);
    TEST_ASSERT(st.collision_reactions > 0u, "collision stimulus triggered AI reactions");

    /* Phase 4: Thunderstorm weather triggers shelter seeking & slower wet-road speeds */
    sage_sky_set_weather(sky, SAGE_WEATHER_THUNDERSTORM);
    for (int f = 0; f < 180; ++f) {
        sage_sky_update(sky, dt);
        sage_ai_update(ai, focus, NULL, sky, NULL, dt);
    }
    float wet_speed_sum = 0.0f;
    uint32_t wet_speed_samples = 0u;
    uint32_t peak_sheltering = 0u;
    for (int f = 0; f < 120; ++f) {
        sage_sky_update(sky, dt);
        sage_ai_update(ai, focus, NULL, sky, NULL, dt);
        sage_ai_get_stats(ai, &st);
        if (st.sheltered_peds > peak_sheltering) peak_sheltering = st.sheltered_peds;
        for (uint32_t c = 0u; c < sage_ai_traffic_count(ai); ++c) {
            const SageTrafficCar* car = sage_ai_traffic_at(ai, c);
            if (car && car->active && !car->stopped_for_signal && !car->stopped_for_ped && car->speed_mps > 1.0f) {
                wet_speed_sum += car->speed_mps;
                wet_speed_samples++;
            }
        }
    }
    sage_ai_get_stats(ai, &st);
    TEST_ASSERT(st.weather_reactions > 0u && peak_sheltering > 0u,
                "rain/storm weather triggered pedestrian shelter-seeking");
    if (wet_speed_samples > 10u) {
        float wet_avg_speed = wet_speed_sum / (float)wet_speed_samples;
        TEST_ASSERT(wet_avg_speed < dry_avg_speed,
                    "wet road weather reduces average cruising traffic speed");
    }

    /* Phase 5: Focus shifts outside despawn radius -> ambient population despawns cleanly */
    float far_focus[3] = { 200.0f, 0.0f, 200.0f };
    sage_ai_update(ai, far_focus, NULL, sky, NULL, dt);
    sage_ai_get_stats(ai, &st);
    TEST_ASSERT(st.total_despawns > 0u && st.active_peds == 0u && st.active_traffic == 0u,
                "ambient peds and traffic despawn cleanly when player leaves cell/radius");

    printf("  [PASS] city population & traffic (spawns=%u despawns=%u horn=%u crash=%u weather=%u yield_peak=%u)\n",
           st.total_spawns, st.total_despawns, st.horn_reactions,
           st.collision_reactions, st.weather_reactions, max_yielding);

    sage_sky_destroy(sky);
    sage_ai_world_destroy(ai);
    sage_nav_destroy(nav);
    return 0;
}

int main(void) {
    (void)sage_build_id_string();
    printf("Running sage_ai_test (M10 AI, Navigation & Ambient Population)...\n");
    if (test_navmesh_and_pathfinding() != 0) return 1;
    if (test_perception_and_los() != 0) return 1;
    if (test_utility_tree() != 0) return 1;
    if (test_city_population_traffic_and_reactions() != 0) return 1;
    printf("ALL sage_ai_test CHECKS PASSED!\n");
    return 0;
}
