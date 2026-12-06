/*
 * SAGE M10 Crowd Steering, Perception, Utility Trees, Lane-Graph Traffic &
 * Ambient City-Block Population (sage_ai.c, pure C99).
 */
#include "sage/sage_ai.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static float ai_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint32_t ai_rand(uint32_t* state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static float ai_rand01(uint32_t* state) {
    return (float)(ai_rand(state) & 0xFFFFu) * (1.0f / 65536.0f);
}

/* =========================================================================
 * Sensory Perception (Sight Cone + Physics Raycast LOS)
 * =========================================================================*/
int32_t sage_ai_can_see(const float eye_pos[3],
                        const float eye_fwd[3],
                        const float target_pos[3],
                        float fov_half_rad,
                        float max_range_m,
                        const SagePhysicsWorld* physics,
                        uint32_t occluder_mask,
                        SageEntity ignore_entity) {
    if (!eye_pos || !eye_fwd || !target_pos) return 0;
    float d[3] = {
        target_pos[0] - eye_pos[0],
        target_pos[1] - eye_pos[1],
        target_pos[2] - eye_pos[2]
    };
    float dist = sqrtf(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
    if (dist > max_range_m || dist < 1e-4f) return 0;
    float inv = 1.0f / dist;
    float flen = sqrtf(eye_fwd[0]*eye_fwd[0] + eye_fwd[1]*eye_fwd[1] + eye_fwd[2]*eye_fwd[2]);
    if (flen < 1e-5f) return 0;
    float dot = (d[0]*eye_fwd[0] + d[1]*eye_fwd[1] + d[2]*eye_fwd[2]) * (inv / flen);
    if (dot < cosf(fov_half_rad)) return 0;

    if (physics) {
        SageRayHit hit;
        if (sage_phys_raycast_filtered(physics, eye_pos, target_pos,
                                       occluder_mask ? occluder_mask : SAGE_PHYS_LAYER_STATIC,
                                       ignore_entity, &hit) == SAGE_OK &&
            hit.fraction < 0.96f) {
            return 0;
        }
    }
    return 1;
}

/* =========================================================================
 * Data-Oriented Utility / Behavior Tree Evaluator
 * =========================================================================*/
void sage_utility_tree_default_ped(SageUtilityTree* out_tree) {
    if (!out_tree) return;
    memset(out_tree, 0, sizeof(*out_tree));

    /* Action 0: Calm sidewalk stroll */
    out_tree->actions[0].behavior = SAGE_PED_BEHAVIOR_STROLL;
    out_tree->actions[0].base_weight = 0.40f;

    /* Action 1: Flee immediate danger (horn, collision, reckless vehicle) */
    out_tree->actions[1].behavior = SAGE_PED_BEHAVIOR_FLEE_DANGER;
    out_tree->actions[1].base_weight = 0.05f;
    out_tree->actions[1].danger_weight = 1.65f;

    /* Action 2: Seek covered shelter during rain/thunderstorm */
    out_tree->actions[2].behavior = SAGE_PED_BEHAVIOR_SEEK_SHELTER;
    out_tree->actions[2].base_weight = 0.02f;
    out_tree->actions[2].rain_weight = 1.15f;
    out_tree->actions[2].shelter_bonus = 0.25f;

    /* Action 3: Pause & yield at curb when traffic is crossing */
    out_tree->actions[3].behavior = SAGE_PED_BEHAVIOR_YIELD_CURB;
    out_tree->actions[3].base_weight = 0.0f;
    out_tree->actions[3].traffic_weight = 0.92f;

    /* Action 4: Investigate non-threatening world cue */
    out_tree->actions[4].behavior = SAGE_PED_BEHAVIOR_INVESTIGATE;
    out_tree->actions[4].base_weight = 0.0f;
    out_tree->actions[4].curiosity_weight = 0.72f;

    out_tree->action_count = 5u;
}

SagePedBehavior sage_utility_evaluate(const SageUtilityTree* tree,
                                      const SageUtilityContext* ctx,
                                      float* out_best_score) {
    if (!tree || !ctx || tree->action_count == 0u) {
        if (out_best_score) *out_best_score = 0.0f;
        return SAGE_PED_BEHAVIOR_STROLL;
    }
    SagePedBehavior best = tree->actions[0].behavior;
    float best_score = -1e9f;
    for (uint32_t i = 0u; i < tree->action_count; ++i) {
        const SageUtilityAction* a = &tree->actions[i];
        float s = a->base_weight +
                  a->danger_weight * ctx->danger_intensity +
                  a->rain_weight * ctx->rain_intensity +
                  a->shelter_bonus * ctx->in_shelter * ctx->rain_intensity +
                  a->traffic_weight * ctx->near_traffic +
                  a->curiosity_weight * ctx->curiosity_intensity;
        if (s > best_score) {
            best_score = s;
            best = a->behavior;
        }
    }
    if (out_best_score) *out_best_score = best_score;
    return best;
}

/* =========================================================================
 * AI World: Ambient Population, Crowd Avoidance & Lane-Graph Traffic
 * =========================================================================*/
struct SageAiWorld {
    SageAllocator allocator;
    SageAiWorldConfig cfg;
    SageNavMesh* nav;
    SageUtilityTree ped_utility;

    SageTrafficIntersection intersections[SAGE_AI_MAX_INTERSECTIONS];
    uint32_t intersection_count;
    SageTrafficLane lanes[SAGE_AI_MAX_LANES];
    uint32_t lane_count;

    SagePedAgent peds[SAGE_AI_MAX_PEDS];
    SageTrafficCar cars[SAGE_AI_MAX_TRAFFIC];
    SageAiStimulus stimuli[SAGE_AI_MAX_STIMULI];
    uint32_t stimulus_count;

    uint32_t rng;
    uint32_t next_uid;
    SageAiStats stats;
};

SageAiWorldConfig sage_ai_config_default(void) {
    SageAiWorldConfig c;
    memset(&c, 0, sizeof(c));
    c.max_peds = 16u;
    c.max_traffic = 8u;
    c.spawn_radius_m = 36.0f;
    c.despawn_radius_m = 56.0f;
    c.rng_seed = 4242u;
    return c;
}

SageAiWorld* sage_ai_world_create(const SageAiWorldConfig* config,
                                  SageNavMesh* nav,
                                  const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageAiWorld* ai = (SageAiWorld*)sage_calloc(&alloc, 1u, sizeof(*ai));
    if (!ai) return NULL;
    ai->allocator = alloc;
    ai->cfg = config ? *config : sage_ai_config_default();
    if (ai->cfg.max_peds > SAGE_AI_MAX_PEDS) ai->cfg.max_peds = SAGE_AI_MAX_PEDS;
    if (ai->cfg.max_traffic > SAGE_AI_MAX_TRAFFIC) ai->cfg.max_traffic = SAGE_AI_MAX_TRAFFIC;
    ai->nav = nav;
    ai->rng = ai->cfg.rng_seed ? ai->cfg.rng_seed : 1337u;
    sage_utility_tree_default_ped(&ai->ped_utility);
    return ai;
}

void sage_ai_world_destroy(SageAiWorld* ai) {
    if (!ai) return;
    SageAllocator alloc = ai->allocator;
    sage_free(&alloc, ai);
}

int32_t sage_ai_add_intersection(SageAiWorld* ai,
                                 const float center_m[3],
                                 float radius_m,
                                 float cycle_seconds) {
    if (!ai || !center_m || ai->intersection_count >= SAGE_AI_MAX_INTERSECTIONS) return -1;
    int32_t id = (int32_t)ai->intersection_count++;
    SageTrafficIntersection* it = &ai->intersections[id];
    memset(it, 0, sizeof(*it));
    memcpy(it->center_m, center_m, sizeof(float) * 3u);
    it->radius_m = radius_m > 2.0f ? radius_m : 6.0f;
    it->cycle_seconds = cycle_seconds > 2.0f ? cycle_seconds : 10.0f;
    it->green_axis = 0;
    return id;
}

int32_t sage_ai_add_lane(SageAiWorld* ai, const SageTrafficLane* lane) {
    if (!ai || !lane || ai->lane_count >= SAGE_AI_MAX_LANES) return -1;
    int32_t id = (int32_t)ai->lane_count++;
    ai->lanes[id] = *lane;
    if (ai->lanes[id].speed_limit_mps <= 0.5f) ai->lanes[id].speed_limit_mps = 10.0f;
    return id;
}

void sage_ai_emit_stimulus(SageAiWorld* ai,
                           SageStimulusKind kind,
                           const float position_m[3],
                           float radius_m,
                           float intensity,
                           float ttl_seconds) {
    if (!ai || !position_m) return;
    uint32_t slot = ai->stimulus_count;
    if (slot >= SAGE_AI_MAX_STIMULI) slot = SAGE_AI_MAX_STIMULI - 1u;
    else ai->stimulus_count++;
    SageAiStimulus* s = &ai->stimuli[slot];
    s->kind = kind;
    memcpy(s->position_m, position_m, sizeof(float) * 3u);
    s->radius_m = radius_m > 1.0f ? radius_m : 15.0f;
    s->intensity = ai_clampf(intensity, 0.0f, 1.0f);
    s->ttl_seconds = ttl_seconds > 0.05f ? ttl_seconds : 1.5f;
}

/* Builds a ready-to-run 4-way city block slice with 4 corner buildings,
 * sidewalks, crosswalks, a rain shelter awning, and 2-way signaled lanes! */
SageNavMesh* sage_ai_build_city_block_slice(SageAiWorld** out_ai,
                                            const SageAiWorldConfig* config,
                                            const SageAllocator* allocator) {
    if (!out_ai) return NULL;
    SageNavMeshConfig ncfg = sage_nav_config_default();
    ncfg.origin_xz[0] = -36.0f;
    ncfg.origin_xz[1] = -36.0f;
    ncfg.cell_size_m = 1.0f;
    ncfg.width_cells = 72u;
    ncfg.depth_cells = 72u;
    ncfg.agent_radius_m = 0.45f;

    /* 4 corner city buildings (leaving a 14m wide cross-street + 4m sidewalks) */
    SageNavObstacle obs[4] = {
        { { -32.0f, 0.0f, -32.0f }, { -12.0f, 12.0f, -12.0f } },
        { {  12.0f, 0.0f, -32.0f }, {  32.0f, 14.0f, -12.0f } },
        { { -32.0f, 0.0f,  12.0f }, { -12.0f, 10.0f,  32.0f } },
        { {  12.0f, 0.0f,  12.0f }, {  32.0f, 16.0f,  32.0f } }
    };

    /* Roadways, 4 crosswalks, and a covered shelter awning on NE corner */
    SageNavAreaVolume areas[7] = {
        { { -7.0f, 0.0f, -36.0f }, {  7.0f, 1.0f,  36.0f }, SAGE_NAV_AREA_ROAD },
        { { -36.0f, 0.0f, -7.0f }, { 36.0f, 1.0f,   7.0f }, SAGE_NAV_AREA_ROAD },
        { { -7.0f, 0.0f, -10.0f }, {  7.0f, 1.0f,  -7.0f }, SAGE_NAV_AREA_CROSSWALK },
        { { -7.0f, 0.0f,   7.0f }, {  7.0f, 1.0f,  10.0f }, SAGE_NAV_AREA_CROSSWALK },
        { { -10.0f, 0.0f, -7.0f }, { -7.0f, 1.0f,   7.0f }, SAGE_NAV_AREA_CROSSWALK },
        { {   7.0f, 0.0f, -7.0f }, { 10.0f, 1.0f,   7.0f }, SAGE_NAV_AREA_CROSSWALK },
        { {   9.0f, 0.0f, -12.0f }, { 15.0f, 3.0f,  -8.0f }, SAGE_NAV_AREA_SHELTER }
    };

    SageNavMesh* nav = sage_nav_bake(&ncfg, obs, 4u, areas, 7u, allocator);
    if (!nav) return NULL;
    SageAiWorld* ai = sage_ai_world_create(config, nav, allocator);
    if (!ai) { sage_nav_destroy(nav); return NULL; }

    float icen[3] = { 0.0f, 0.0f, 0.0f };
    int32_t inter = sage_ai_add_intersection(ai, icen, 7.5f, 10.0f);

    /* 4 looping two-way lanes passing through the central signaled intersection:
     *   Lane 0: Northbound (+X = +3.2, Z: +32 -> -32), loops back via Lane 1
     *   Lane 1: Southbound (+X = -3.2, Z: -32 -> +32)
     *   Lane 2: Eastbound  (Z = +3.2, X: -32 -> +32)
     *   Lane 3: Westbound  (Z = -3.2, X: +32 -> -32) */
    SageTrafficLane lanes[4] = {
        { {  3.2f, 0.0f,  32.0f }, {  3.2f, 0.0f, -32.0f }, 11.0f, 1, 3, inter, 0 },
        { { -3.2f, 0.0f, -32.0f }, { -3.2f, 0.0f,  32.0f }, 11.0f, 0, 2, inter, 0 },
        { { -32.0f, 0.0f,  3.2f }, { 32.0f, 0.0f,   3.2f }, 10.5f, 3, 0, inter, 1 },
        { {  32.0f, 0.0f, -3.2f }, {-32.0f, 0.0f,  -3.2f }, 10.5f, 2, 1, inter, 1 }
    };
    for (int i = 0; i < 4; ++i) (void)sage_ai_add_lane(ai, &lanes[i]);

    *out_ai = ai;
    return nav;
}

static int pick_random_sidewalk_point(SageAiWorld* ai, const float focus[3], float out[3]) {
    /* Try 16 random samples on sidewalks around focus */
    for (int tries = 0; tries < 16; ++tries) {
        float ang = ai_rand01(&ai->rng) * (float)(2.0 * M_PI);
        float rad = 8.0f + ai_rand01(&ai->rng) * (ai->cfg.spawn_radius_m - 8.0f);
        float wx = focus[0] + cosf(ang) * rad;
        float wz = focus[2] + sinf(ang) * rad;
        if (!ai->nav || sage_nav_sample_area(ai->nav, wx, wz) == SAGE_NAV_AREA_SIDEWALK) {
            out[0] = wx; out[1] = 0.0f; out[2] = wz;
            return 1;
        }
    }
    /* Deterministic sidewalk fallback corner if within spawn radius */
    float fdx = 9.5f - focus[0], fdz = 9.5f - focus[2];
    if (fdx * fdx + fdz * fdz <= ai->cfg.spawn_radius_m * ai->cfg.spawn_radius_m &&
        (!ai->nav || sage_nav_sample_area(ai->nav, 9.5f, 9.5f) == SAGE_NAV_AREA_SIDEWALK)) {
        out[0] = 9.5f; out[1] = 0.0f; out[2] = 9.5f;
        return 1;
    }
    return 0;
}

static void assign_ped_goal(SageAiWorld* ai, SagePedAgent* ped, const float goal[3]) {
    if (ai->nav && sage_nav_find_path(ai->nav, ped->pos, goal, 1, &ped->path) == SAGE_OK) {
        ped->path_index = (ped->path.count > 1u) ? 1u : 0u;
    } else {
        ped->path.count = 1u;
        memcpy(ped->path.points[0], goal, sizeof(float) * 3u);
        ped->path_index = 0u;
    }
}

static void spawn_ambient_population(SageAiWorld* ai,
                                     const float focus[3],
                                     const SageStreamWorld* stream) {
    int32_t fcx = 0, fcz = 0;
    if (stream) {
        SageStreamStats ss;
        sage_stream_get_stats(stream, &ss);
        fcx = ss.focus_cell_x; fcz = ss.focus_cell_z;
    }
    const float despawn_r2 = ai->cfg.despawn_radius_m * ai->cfg.despawn_radius_m;
    const float spawn_r2 = ai->cfg.spawn_radius_m * ai->cfg.spawn_radius_m;

    /* Despawn far pedestrians or peds whose home cell was evicted */
    uint32_t active_p = 0u;
    for (uint32_t i = 0u; i < ai->cfg.max_peds; ++i) {
        if (!ai->peds[i].active) continue;
        float dx = ai->peds[i].pos[0] - focus[0];
        float dz = ai->peds[i].pos[2] - focus[2];
        int evicted = (stream && !sage_stream_find_cell(stream, ai->peds[i].home_cell_x, ai->peds[i].home_cell_z));
        if (dx*dx + dz*dz > despawn_r2 || evicted) {
            ai->peds[i].active = 0;
            ai->stats.total_despawns++;
        } else {
            active_p++;
        }
    }

    /* Spawn up to 2 peds per tick until max_peds reached */
    uint32_t spawned = 0u;
    for (uint32_t i = 0u; i < ai->cfg.max_peds && active_p < ai->cfg.max_peds && spawned < 2u; ++i) {
        if (ai->peds[i].active) continue;
        float spawn_pt[3];
        if (!pick_random_sidewalk_point(ai, focus, spawn_pt)) break;
        SagePedAgent* ped = &ai->peds[i];
        memset(ped, 0, sizeof(*ped));
        ped->active = 1;
        ped->id = ++ai->next_uid;
        ped->home_cell_x = fcx;
        ped->home_cell_z = fcz;
        memcpy(ped->pos, spawn_pt, sizeof(float) * 3u);
        ped->radius_m = 0.42f;
        ped->max_speed_mps = 1.45f + ai_rand01(&ai->rng) * 0.45f;
        ped->behavior = SAGE_PED_BEHAVIOR_STROLL;
        ped->color_rgb[0] = 0.30f + ai_rand01(&ai->rng) * 0.65f;
        ped->color_rgb[1] = 0.30f + ai_rand01(&ai->rng) * 0.65f;
        ped->color_rgb[2] = 0.30f + ai_rand01(&ai->rng) * 0.65f;
        float goal[3];
        if (!pick_random_sidewalk_point(ai, focus, goal)) {
            memcpy(goal, spawn_pt, sizeof(float) * 3u);
        }
        assign_ped_goal(ai, ped, goal);
        active_p++;
        spawned++;
        ai->stats.total_spawns++;
    }

    /* Despawn far traffic cars or cars whose home cell was evicted */
    uint32_t active_c = 0u;
    for (uint32_t i = 0u; i < ai->cfg.max_traffic; ++i) {
        if (!ai->cars[i].active) continue;
        float dx = ai->cars[i].pos[0] - focus[0];
        float dz = ai->cars[i].pos[2] - focus[2];
        int evicted = (stream && !sage_stream_find_cell(stream, ai->cars[i].home_cell_x, ai->cars[i].home_cell_z));
        if (dx*dx + dz*dz > despawn_r2 || evicted) {
            ai->cars[i].active = 0;
            ai->stats.total_despawns++;
        } else {
            active_c++;
        }
    }

    /* Spawn ambient traffic cars along registered lanes within spawn_radius_m */
    if (ai->lane_count > 0u && active_c < ai->cfg.max_traffic) {
        for (uint32_t i = 0u; i < ai->cfg.max_traffic && active_c < ai->cfg.max_traffic; ++i) {
            if (ai->cars[i].active) continue;
            int32_t lidx = (int32_t)(i % ai->lane_count);
            const SageTrafficLane* lane = &ai->lanes[lidx];
            float dx = lane->end_m[0] - lane->start_m[0];
            float dz = lane->end_m[2] - lane->start_m[2];
            float llen = sqrtf(dx*dx + dz*dz);
            float start_d = (llen > 16.0f) ? (6.0f + (float)(i / ai->lane_count) * 18.0f) : 2.0f;
            if (start_d > llen - 6.0f) start_d = 2.0f;
            float frac = llen > 1e-4f ? (start_d / llen) : 0.0f;
            float cx = lane->start_m[0] + dx * frac;
            float cz = lane->start_m[2] + dz * frac;
            float fdx = cx - focus[0], fdz = cz - focus[2];
            if (fdx * fdx + fdz * fdz > spawn_r2) continue;

            SageTrafficCar* car = &ai->cars[i];
            memset(car, 0, sizeof(*car));
            car->active = 1;
            car->id = ++ai->next_uid;
            car->home_cell_x = fcx;
            car->home_cell_z = fcz;
            car->lane_index = lidx;
            car->lane_dist_m = start_d;
            car->pos[0] = cx;
            car->pos[1] = 0.45f;
            car->pos[2] = cz;
            car->yaw_rad = atan2f(dx, dz);
            car->speed_mps = lane->speed_limit_mps * 0.65f;
            car->target_speed_mps = lane->speed_limit_mps;
            car->color_rgb[0] = 0.25f + ai_rand01(&ai->rng) * 0.70f;
            car->color_rgb[1] = 0.25f + ai_rand01(&ai->rng) * 0.70f;
            car->color_rgb[2] = 0.25f + ai_rand01(&ai->rng) * 0.70f;
            active_c++;
            ai->stats.total_spawns++;
        }
    }
}

void sage_ai_update(SageAiWorld* ai,
                    const float focus_pos[3],
                    const SagePhysicsWorld* physics,
                    const SageSky* sky,
                    const SageStreamWorld* stream,
                    float dt) {
    if (!ai || !focus_pos || dt <= 0.0f) return;

    float rain = 0.0f, storm = 0.0f, wetness = 0.0f;
    if (sky) {
        const SageWeatherState* w = sage_sky_state(sky);
        if (w) {
            rain = w->rain_intensity;
            storm = w->storm_intensity;
            wetness = w->wetness;
            if (w->thunder_triggered) {
                sage_ai_emit_stimulus(ai, SAGE_STIM_THUNDER, focus_pos, 120.0f,
                                      w->thunder_intensity, 2.0f);
            }
        }
    }

    /* 1. Decay active audio/world stimuli */
    uint32_t live_stim = 0u;
    for (uint32_t i = 0u; i < ai->stimulus_count; ++i) {
        ai->stimuli[i].ttl_seconds -= dt;
        if (ai->stimuli[i].ttl_seconds > 0.0f) {
            ai->stimuli[live_stim++] = ai->stimuli[i];
        }
    }
    ai->stimulus_count = live_stim;

    /* 2. Spawn / despawn ambient pedestrians & traffic */
    spawn_ambient_population(ai, focus_pos, stream);

    /* 3. Advance signaled intersections */
    for (uint32_t i = 0u; i < ai->intersection_count; ++i) {
        SageTrafficIntersection* it = &ai->intersections[i];
        it->timer_s += dt;
        if (it->timer_s >= it->cycle_seconds) it->timer_s -= it->cycle_seconds;
        it->green_axis = (it->timer_s < it->cycle_seconds * 0.5f) ? 0 : 1;
    }

    /* 4. Update lane-graph traffic (signals, car-following, crosswalk ped yield, wet roads) */
    uint32_t active_cars = 0u, yielding_cars = 0u;
    float wet_speed_scale = 1.0f - 0.35f * ai_clampf(wetness + rain * 0.5f, 0.0f, 1.0f);
    float follow_gap_m = 6.5f + 4.5f * wetness;

    for (uint32_t i = 0u; i < ai->cfg.max_traffic; ++i) {
        SageTrafficCar* car = &ai->cars[i];
        if (!car->active || car->lane_index < 0 || (uint32_t)car->lane_index >= ai->lane_count) continue;
        active_cars++;

        const SageTrafficLane* lane = &ai->lanes[car->lane_index];
        float dx = lane->end_m[0] - lane->start_m[0];
        float dz = lane->end_m[2] - lane->start_m[2];
        float llen = sqrtf(dx*dx + dz*dz);
        if (llen < 1e-3f) continue;
        float dirx = dx / llen, dirz = dz / llen;

        float desired_v = lane->speed_limit_mps * wet_speed_scale;
        car->stopped_for_signal = 0;
        car->stopped_for_ped = 0;
        car->honking = 0;
        if (car->honk_cooldown_s > 0.0f) car->honk_cooldown_s -= dt;

        /* React to nearby collision stimuli (emergency brake!) */
        for (uint32_t s = 0u; s < ai->stimulus_count; ++s) {
            if (ai->stimuli[s].kind == SAGE_STIM_COLLISION) {
                float sx = ai->stimuli[s].position_m[0] - car->pos[0];
                float sz = ai->stimuli[s].position_m[2] - car->pos[2];
                if (sx*sx + sz*sz < ai->stimuli[s].radius_m * ai->stimuli[s].radius_m) {
                    desired_v = 0.0f;
                    car->reaction_timer_s = 1.5f;
                    ai->stats.collision_reactions++;
                }
            }
        }
        if (car->reaction_timer_s > 0.0f) {
            car->reaction_timer_s -= dt;
            desired_v = 0.0f;
        }

        /* Traffic light stop line check */
        if (lane->intersection_id >= 0 && (uint32_t)lane->intersection_id < ai->intersection_count) {
            const SageTrafficIntersection* it = &ai->intersections[lane->intersection_id];
            if (it->green_axis != lane->signal_axis) {
                float to_ix = it->center_m[0] - car->pos[0];
                float to_iz = it->center_m[2] - car->pos[2];
                float along = to_ix * dirx + to_iz * dirz;
                if (along > it->radius_m && along < it->radius_m + 9.0f) {
                    desired_v = 0.0f;
                    car->stopped_for_signal = 1;
                }
            }
        }

        /* Car-following avoidance on same lane */
        for (uint32_t j = 0u; j < ai->cfg.max_traffic; ++j) {
            if (i == j || !ai->cars[j].active) continue;
            float rx = ai->cars[j].pos[0] - car->pos[0];
            float rz = ai->cars[j].pos[2] - car->pos[2];
            float along = rx * dirx + rz * dirz;
            float lat = fabsf(rx * (-dirz) + rz * dirx);
            if (along > 0.0f && along < follow_gap_m && lat < 2.2f) {
                desired_v = 0.0f;
            }
        }

        /* Yield for pedestrians stepping into the lane / crosswalk ahead (+ honk!) */
        for (uint32_t p = 0u; p < ai->cfg.max_peds; ++p) {
            if (!ai->peds[p].active) continue;
            float rx = ai->peds[p].pos[0] - car->pos[0];
            float rz = ai->peds[p].pos[2] - car->pos[2];
            float along = rx * dirx + rz * dirz;
            float lat = fabsf(rx * (-dirz) + rz * dirx);
            if (along > 1.5f && along < 9.5f && lat < 2.3f) {
                desired_v = 0.0f;
                car->stopped_for_ped = 1;
                if (car->honk_cooldown_s <= 0.0f) {
                    car->honking = 1;
                    car->honk_cooldown_s = 3.0f;
                    sage_ai_emit_stimulus(ai, SAGE_STIM_HORN, car->pos, 14.0f, 0.75f, 0.8f);
                }
            }
        }

        if (car->stopped_for_signal || car->stopped_for_ped) yielding_cars++;

        /* Smooth acceleration / braking */
        float accel = (desired_v > car->speed_mps) ? 5.5f : 11.0f;
        float dv = desired_v - car->speed_mps;
        float step_dv = accel * dt;
        if (fabsf(dv) <= step_dv) car->speed_mps = desired_v;
        else car->speed_mps += (dv > 0.0f ? step_dv : -step_dv);

        car->lane_dist_m += car->speed_mps * dt;
        if (car->lane_dist_m >= llen) {
            car->lane_dist_m -= llen;
            int32_t nxt = lane->next_lane;
            if (lane->alt_next_lane >= 0 && (ai_rand(&ai->rng) & 3u) == 0u) {
                nxt = lane->alt_next_lane;
            }
            if (nxt >= 0 && (uint32_t)nxt < ai->lane_count) {
                car->lane_index = nxt;
                lane = &ai->lanes[car->lane_index];
                dx = lane->end_m[0] - lane->start_m[0];
                dz = lane->end_m[2] - lane->start_m[2];
                llen = sqrtf(dx*dx + dz*dz);
                dirx = dx / (llen > 1e-4f ? llen : 1.0f);
                dirz = dz / (llen > 1e-4f ? llen : 1.0f);
            } else {
                car->lane_dist_m = 0.0f;
            }
        }
        float frac = llen > 1e-4f ? (car->lane_dist_m / llen) : 0.0f;
        car->pos[0] = lane->start_m[0] + dx * frac;
        car->pos[2] = lane->start_m[2] + dz * frac;
        car->vel[0] = dirx * car->speed_mps;
        car->vel[2] = dirz * car->speed_mps;
        car->yaw_rad = atan2f(dirx, dirz);
        car->target_speed_mps = desired_v;
    }

    /* 5. Update Pedestrians: Perception -> Utility Tree -> Pathing + RVO Crowd Avoidance */
    uint32_t active_peds = 0u, fleeing_peds = 0u, sheltered_peds = 0u;
    for (uint32_t i = 0u; i < ai->cfg.max_peds; ++i) {
        SagePedAgent* ped = &ai->peds[i];
        if (!ped->active) continue;
        active_peds++;

        float danger = 0.0f;
        float curiosity = 0.0f;
        float threat_pos[3] = { ped->pos[0], ped->pos[1], ped->pos[2] };

        /* Hearing perception over active stimuli */
        for (uint32_t s = 0u; s < ai->stimulus_count; ++s) {
            const SageAiStimulus* st = &ai->stimuli[s];
            float sx = st->position_m[0] - ped->pos[0];
            float sz = st->position_m[2] - ped->pos[2];
            float d = sqrtf(sx*sx + sz*sz);
            if (d <= st->radius_m) {
                float att = (1.0f - d / st->radius_m) * st->intensity;
                if (st->kind == SAGE_STIM_HORN || st->kind == SAGE_STIM_COLLISION ||
                    st->kind == SAGE_STIM_THUNDER) {
                    if (att > danger) {
                        danger = att;
                        memcpy(threat_pos, st->position_m, sizeof(float) * 3u);
                        if (st->kind == SAGE_STIM_HORN) ai->stats.horn_reactions++;
                        else if (st->kind == SAGE_STIM_COLLISION) ai->stats.collision_reactions++;
                    }
                } else if (att > curiosity) {
                    curiosity = att;
                }
            }
        }

        /* Sight cone perception for fast oncoming traffic */
        float eye_p[3] = { ped->pos[0], ped->pos[1] + 1.55f, ped->pos[2] };
        float eye_f[3] = { sinf(ped->facing_rad), 0.0f, cosf(ped->facing_rad) };
        float near_traffic = 0.0f;
        for (uint32_t c = 0u; c < ai->cfg.max_traffic; ++c) {
            if (!ai->cars[c].active) continue;
            float cx = ai->cars[c].pos[0] - ped->pos[0];
            float cz = ai->cars[c].pos[2] - ped->pos[2];
            float d = sqrtf(cx*cx + cz*cz);
            if (d < 7.5f && ai->cars[c].speed_mps > 3.0f) {
                near_traffic = 1.0f;
                if (d < 4.5f && sage_ai_can_see(eye_p, eye_f, ai->cars[c].pos, 1.2f, 8.0f,
                                                physics, SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY)) {
                    danger = fmaxf(danger, 0.85f);
                    memcpy(threat_pos, ai->cars[c].pos, sizeof(float) * 3u);
                }
            }
        }

        if (danger > 0.35f) {
            ped->panic_timer_s = 2.0f;
            memcpy(ped->danger_origin, threat_pos, sizeof(float) * 3u);
        } else if (ped->panic_timer_s > 0.0f) {
            ped->panic_timer_s -= dt;
            danger = fmaxf(danger, 0.65f);
        }

        SageNavArea cur_area = ai->nav ? sage_nav_sample_area(ai->nav, ped->pos[0], ped->pos[2])
                                       : SAGE_NAV_AREA_SIDEWALK;
        SageUtilityContext uctx;
        memset(&uctx, 0, sizeof(uctx));
        uctx.danger_intensity = danger;
        uctx.rain_intensity = ai_clampf(rain + storm * 0.6f, 0.0f, 1.0f);
        uctx.in_shelter = (cur_area == SAGE_NAV_AREA_SHELTER) ? 1.0f : 0.0f;
        uctx.near_traffic = near_traffic;
        uctx.curiosity_intensity = curiosity;

        SagePedBehavior prev_b = ped->behavior;
        ped->behavior = sage_utility_evaluate(&ai->ped_utility, &uctx, NULL);

        if (ped->behavior == SAGE_PED_BEHAVIOR_FLEE_DANGER) {
            fleeing_peds++;
        } else if (ped->behavior == SAGE_PED_BEHAVIOR_SEEK_SHELTER) {
            sheltered_peds++;
            if (prev_b != SAGE_PED_BEHAVIOR_SEEK_SHELTER) {
                ai->stats.weather_reactions++;
                float sh_pos[3];
                if (ai->nav && sage_nav_find_nearest_area(ai->nav, ped->pos, SAGE_NAV_AREA_SHELTER, sh_pos) == SAGE_OK) {
                    assign_ped_goal(ai, ped, sh_pos);
                }
            }
        }

        /* Compute preferred velocity from behavior & path */
        float pref_vx = 0.0f, pref_vz = 0.0f;
        if (ped->behavior == SAGE_PED_BEHAVIOR_FLEE_DANGER) {
            float fx = ped->pos[0] - ped->danger_origin[0];
            float fz = ped->pos[2] - ped->danger_origin[2];
            float fl = sqrtf(fx*fx + fz*fz);
            if (fl < 1e-4f) { fx = 1.0f; fz = 0.0f; fl = 1.0f; }
            float run_s = ped->max_speed_mps * 2.1f;
            pref_vx = (fx / fl) * run_s;
            pref_vz = (fz / fl) * run_s;
        } else if (ped->behavior == SAGE_PED_BEHAVIOR_YIELD_CURB && cur_area != SAGE_NAV_AREA_ROAD) {
            pref_vx = 0.0f; pref_vz = 0.0f;
        } else if (ped->behavior == SAGE_PED_BEHAVIOR_SEEK_SHELTER && cur_area == SAGE_NAV_AREA_SHELTER) {
            pref_vx = 0.0f; pref_vz = 0.0f;
        } else {
            if (ped->path.count == 0u || ped->path_index >= ped->path.count) {
                float ng[3];
                if (pick_random_sidewalk_point(ai, focus_pos, ng)) {
                    assign_ped_goal(ai, ped, ng);
                }
            }
            if (ped->path_index < ped->path.count) {
                const float* wp = ped->path.points[ped->path_index];
                float gx = wp[0] - ped->pos[0], gz = wp[2] - ped->pos[2];
                float gd = sqrtf(gx*gx + gz*gz);
                if (gd < 0.75f) {
                    ped->path_index++;
                } else {
                    float spd = ped->max_speed_mps * (ped->behavior == SAGE_PED_BEHAVIOR_SEEK_SHELTER ? 1.55f : 1.0f);
                    pref_vx = (gx / gd) * spd;
                    pref_vz = (gz / gd) * spd;
                }
            }
        }

        /* RVO / reciprocal local crowd avoidance against neighboring pedestrians */
        float avoid_x = 0.0f, avoid_z = 0.0f;
        for (uint32_t j = 0u; j < ai->cfg.max_peds; ++j) {
            if (i == j || !ai->peds[j].active) continue;
            float rx = ped->pos[0] - ai->peds[j].pos[0];
            float rz = ped->pos[2] - ai->peds[j].pos[2];
            float d = sqrtf(rx*rx + rz*rz);
            float min_sep = ped->radius_m + ai->peds[j].radius_m + 0.65f;
            if (d < min_sep && d > 1e-4f) {
                float push = (min_sep - d) / min_sep;
                avoid_x += (rx / d) * push * 3.5f;
                avoid_z += (rz / d) * push * 3.5f;
            }
        }

        float tgt_vx = pref_vx + avoid_x;
        float tgt_vz = pref_vz + avoid_z;
        float max_v = ped->max_speed_mps * (ped->behavior == SAGE_PED_BEHAVIOR_FLEE_DANGER ? 2.2f : 1.6f);
        float vlen = sqrtf(tgt_vx*tgt_vx + tgt_vz*tgt_vz);
        if (vlen > max_v && vlen > 1e-5f) {
            tgt_vx *= (max_v / vlen);
            tgt_vz *= (max_v / vlen);
        }

        float blend = ai_clampf(dt * 8.0f, 0.0f, 1.0f);
        ped->vel[0] += (tgt_vx - ped->vel[0]) * blend;
        ped->vel[2] += (tgt_vz - ped->vel[2]) * blend;

        float next_x = ped->pos[0] + ped->vel[0] * dt;
        float next_z = ped->pos[2] + ped->vel[2] * dt;
        if (!ai->nav || sage_nav_sample_area(ai->nav, next_x, next_z) != SAGE_NAV_AREA_BLOCKED) {
            ped->pos[0] = next_x;
            ped->pos[2] = next_z;
        }
        if (ped->vel[0]*ped->vel[0] + ped->vel[2]*ped->vel[2] > 0.04f) {
            ped->facing_rad = atan2f(ped->vel[0], ped->vel[2]);
        }
    }

    ai->stats.active_peds = active_peds;
    ai->stats.active_traffic = active_cars;
    ai->stats.fleeing_peds = fleeing_peds;
    ai->stats.sheltered_peds = sheltered_peds;
    ai->stats.cars_yielding = yielding_cars;
    ai->stats.active_stimuli = ai->stimulus_count;
}

uint32_t sage_ai_ped_count(const SageAiWorld* ai) { return ai ? ai->cfg.max_peds : 0u; }
const SagePedAgent* sage_ai_ped_at(const SageAiWorld* ai, uint32_t index) {
    return (ai && index < ai->cfg.max_peds) ? &ai->peds[index] : NULL;
}
uint32_t sage_ai_traffic_count(const SageAiWorld* ai) { return ai ? ai->cfg.max_traffic : 0u; }
const SageTrafficCar* sage_ai_traffic_at(const SageAiWorld* ai, uint32_t index) {
    return (ai && index < ai->cfg.max_traffic) ? &ai->cars[index] : NULL;
}
uint32_t sage_ai_intersection_count(const SageAiWorld* ai) { return ai ? ai->intersection_count : 0u; }
const SageTrafficIntersection* sage_ai_intersection_at(const SageAiWorld* ai, uint32_t index) {
    return (ai && index < ai->intersection_count) ? &ai->intersections[index] : NULL;
}
void sage_ai_get_stats(const SageAiWorld* ai, SageAiStats* out_stats) {
    if (ai && out_stats) *out_stats = ai->stats;
}

void sage_ai_debug_draw(const SageAiWorld* ai, SageRender3D* r3d) {
    if (!ai || !r3d) return;
    /* Draw traffic lanes colored by live intersection signal (green / red) */
    for (uint32_t i = 0u; i < ai->lane_count; ++i) {
        const SageTrafficLane* l = &ai->lanes[i];
        float rgb[3] = { 0.25f, 0.85f, 0.35f };
        if (l->intersection_id >= 0 && (uint32_t)l->intersection_id < ai->intersection_count) {
            if (ai->intersections[l->intersection_id].green_axis != l->signal_axis) {
                rgb[0] = 0.95f; rgb[1] = 0.22f; rgb[2] = 0.18f;
            }
        }
        float a[3] = { l->start_m[0], 0.12f, l->start_m[2] };
        float b[3] = { l->end_m[0],   0.12f, l->end_m[2] };
        sage_r3d_debug_line(r3d, a, b, rgb);
    }

    /* Draw pedestrian navigation paths & behavior colors */
    for (uint32_t i = 0u; i < ai->cfg.max_peds; ++i) {
        const SagePedAgent* p = &ai->peds[i];
        if (!p->active) continue;
        float col[3] = { 0.22f, 0.78f, 0.96f };
        if (p->behavior == SAGE_PED_BEHAVIOR_FLEE_DANGER) {
            col[0] = 0.98f; col[1] = 0.18f; col[2] = 0.18f;
        } else if (p->behavior == SAGE_PED_BEHAVIOR_SEEK_SHELTER) {
            col[0] = 0.96f; col[1] = 0.78f; col[2] = 0.18f;
        }
        if (p->path_index < p->path.count) {
            float cur[3] = { p->pos[0], 0.2f, p->pos[2] };
            float tgt[3] = { p->path.points[p->path_index][0], 0.2f, p->path.points[p->path_index][2] };
            sage_r3d_debug_line(r3d, cur, tgt, col);
        }
    }

    /* Draw active audio stimulus rings as vertical pulses */
    for (uint32_t s = 0u; s < ai->stimulus_count; ++s) {
        const SageAiStimulus* st = &ai->stimuli[s];
        float mn[3] = { st->position_m[0] - 1.0f, 0.2f, st->position_m[2] - 1.0f };
        float mx[3] = { st->position_m[0] + 1.0f, 3.2f, st->position_m[2] + 1.0f };
        float c[3] = { 0.98f, 0.42f, 0.92f };
        sage_r3d_debug_aabb(r3d, mn, mx, c);
    }
}
