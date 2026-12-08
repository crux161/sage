/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M10 AI, Navigation, Crowd Steering, Perception & Ambient Population (sage_ai).
 *
 * Pure C99. Zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Navmesh baking from walkable bounds + static obstacle AABBs + area cost
 *     zones (sidewalk, crosswalk, road, blocked), A* graph search, and line-of-
 *     sight string-pulling path smoothing
 *   - Crowd local avoidance (reciprocal velocity obstacle / separation steering)
 *   - Sensory perception: sight cone + sage_phys raycast LOS + audio stimulus
 *     events (horns, collisions, sirens, thunder)
 *   - C data-oriented Utility / Behavior Tree evaluator
 *   - Lane-graph traffic system (intersections, traffic signals, car following,
 *     pedestrian crosswalk yield, wet-weather speed adaptation)
 *   - Ambient pedestrian & traffic spawner/despawner tied to SageStreamWorld
 *     cells & reacting to collisions, horns, and SageWeatherState
 */
#ifndef SAGE_AI_H
#define SAGE_AI_H

#include <stddef.h>
#include <stdint.h>

#include "sage_ecs.h"
#include "sage_phys.h"
#include "sage_platform.h"
#include "sage_render3d.h"
#include "sage_sky.h"
#include "sage_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_AI_MAX_PATH_POINTS 64u
#define SAGE_AI_MAX_STIMULI 32u
#define SAGE_AI_MAX_LANES 64u
#define SAGE_AI_MAX_INTERSECTIONS 16u
#define SAGE_AI_MAX_PEDS 64u
#define SAGE_AI_MAX_TRAFFIC 32u
#define SAGE_AI_MAX_UTILITY_ACTIONS 8u

/* =========================================================================
 * Navigation Mesh Baking, A* Path Queries & String-Pulling Smoother
 * =========================================================================*/
typedef enum SageNavArea {
    SAGE_NAV_AREA_BLOCKED   = 0,
    SAGE_NAV_AREA_SIDEWALK  = 1, /* Preferred pedestrian area (cost 1.0) */
    SAGE_NAV_AREA_CROSSWALK = 2, /* Safe street crossing (cost 1.4) */
    SAGE_NAV_AREA_ROAD      = 3, /* Vehicle roadway (high ped cost 4.0) */
    SAGE_NAV_AREA_SHELTER   = 4  /* Covered overhang / shelter (preferred in rain) */
} SageNavArea;

typedef struct SageNavObstacle {
    float aabb_min[3];
    float aabb_max[3];
} SageNavObstacle;

typedef struct SageNavAreaVolume {
    float aabb_min[3];
    float aabb_max[3];
    SageNavArea area;
} SageNavAreaVolume;

typedef struct SageNavMeshConfig {
    float origin_xz[2];
    float cell_size_m; /* Default 1.0 m */
    uint32_t width_cells;
    uint32_t depth_cells;
    float agent_radius_m; /* Inflates blocked obstacles by agent radius */
} SageNavMeshConfig;

typedef struct SageNavPath {
    uint32_t count;
    float points[SAGE_AI_MAX_PATH_POINTS][3];
} SageNavPath;

typedef struct SageNavMesh SageNavMesh;

SageNavMeshConfig sage_nav_config_default(void);
SageNavMesh* sage_nav_bake(const SageNavMeshConfig* config,
                           const SageNavObstacle* obstacles,
                           uint32_t obstacle_count,
                           const SageNavAreaVolume* areas,
                           uint32_t area_count,
                           const SageAllocator* allocator);
void sage_nav_destroy(SageNavMesh* nav);

SageNavArea sage_nav_sample_area(const SageNavMesh* nav, float wx, float wz);
uint32_t sage_nav_walkable_count(const SageNavMesh* nav);

/* Finds a smoothed A* path from start_m to goal_m (respecting area costs). */
SageResult sage_nav_find_path(const SageNavMesh* nav,
                              const float start_m[3],
                              const float goal_m[3],
                              int32_t avoid_roads,
                              SageNavPath* out_path);

/* Finds the nearest walkable cell of `desired_area` (e.g. SHELTER in rain). */
SageResult sage_nav_find_nearest_area(const SageNavMesh* nav,
                                      const float origin_m[3],
                                      SageNavArea desired_area,
                                      float out_pos_m[3]);

/* =========================================================================
 * Sensory Perception (Sight Cone + Physics Raycast + Audio Stimuli)
 * =========================================================================*/
typedef enum SageStimulusKind {
    SAGE_STIM_HORN = 1,
    SAGE_STIM_COLLISION = 2,
    SAGE_STIM_THUNDER = 3,
    SAGE_STIM_SIREN = 4
} SageStimulusKind;

typedef struct SageAiStimulus {
    SageStimulusKind kind;
    float position_m[3];
    float radius_m;
    float intensity; /* [0, 1] */
    float ttl_seconds;
} SageAiStimulus;

typedef struct SagePerceptionResult {
    int32_t sees_target;
    float target_dist_m;
    int32_t heard_stimulus;
    SageStimulusKind strongest_stim;
    float stim_pos_m[3];
    float stim_intensity;
} SagePerceptionResult;

/* Sight cone + optional sage_phys raycast LOS check. */
int32_t sage_ai_can_see(const float eye_pos[3],
                        const float eye_fwd[3],
                        const float target_pos[3],
                        float fov_half_rad,
                        float max_range_m,
                        const SagePhysicsWorld* physics,
                        uint32_t occluder_mask,
                        SageEntity ignore_entity);

/* =========================================================================
 * Data-Oriented Utility / Behavior Tree Evaluator
 * =========================================================================*/
typedef enum SagePedBehavior {
    SAGE_PED_BEHAVIOR_STROLL = 0,
    SAGE_PED_BEHAVIOR_FLEE_DANGER = 1,
    SAGE_PED_BEHAVIOR_SEEK_SHELTER = 2,
    SAGE_PED_BEHAVIOR_YIELD_CURB = 3,
    SAGE_PED_BEHAVIOR_INVESTIGATE = 4
} SagePedBehavior;

typedef struct SageUtilityContext {
    float danger_intensity;   /* Nearby horn / collision / oncoming car [0, 1] */
    float rain_intensity;     /* From SageWeatherState [0, 1] */
    float in_shelter;         /* 1 if currently under shelter */
    float near_traffic;       /* 1 if car close to crosswalk */
    float curiosity_intensity;/* Non-threatening stimulus [0, 1] */
} SageUtilityContext;

typedef struct SageUtilityAction {
    SagePedBehavior behavior;
    float base_weight;
    float danger_weight;
    float rain_weight;
    float shelter_bonus;
    float traffic_weight;
    float curiosity_weight;
} SageUtilityAction;

typedef struct SageUtilityTree {
    uint32_t action_count;
    SageUtilityAction actions[SAGE_AI_MAX_UTILITY_ACTIONS];
} SageUtilityTree;

void sage_utility_tree_default_ped(SageUtilityTree* out_tree);
SagePedBehavior sage_utility_evaluate(const SageUtilityTree* tree,
                                      const SageUtilityContext* ctx,
                                      float* out_best_score);

/* =========================================================================
 * Lane-Graph Traffic Network & City Block Population System
 * =========================================================================*/
typedef struct SageTrafficLane {
    float start_m[3];
    float end_m[3];
    float speed_limit_mps;
    int32_t next_lane;       /* Index of connected lane at end_m (-1 if loop/dead-end) */
    int32_t alt_next_lane;   /* Optional turning branch at intersection (-1 if none) */
    int32_t intersection_id; /* Controlled intersection index (-1 if uncontrolled) */
    int32_t signal_axis;     /* 0 = NS green phase, 1 = EW green phase */
} SageTrafficLane;

typedef struct SageTrafficIntersection {
    float center_m[3];
    float radius_m;
    float cycle_seconds; /* Full NS+EW cycle duration, default 12s */
    float timer_s;
    int32_t green_axis;  /* 0 = NS green, 1 = EW green */
} SageTrafficIntersection;

typedef struct SagePedAgent {
    int32_t active;
    uint32_t id;
    int32_t home_cell_x;
    int32_t home_cell_z;
    float pos[3];
    float vel[3];
    float facing_rad;
    float radius_m;
    float max_speed_mps;
    SagePedBehavior behavior;
    float panic_timer_s;
    float danger_origin[3];
    SageNavPath path;
    uint32_t path_index;
    float color_rgb[3];
} SagePedAgent;

typedef struct SageTrafficCar {
    int32_t active;
    uint32_t id;
    int32_t home_cell_x;
    int32_t home_cell_z;
    int32_t lane_index;
    float lane_dist_m;
    float pos[3];
    float vel[3];
    float yaw_rad;
    float speed_mps;
    float target_speed_mps;
    int32_t stopped_for_signal;
    int32_t stopped_for_ped;
    int32_t honking;
    float honk_cooldown_s;
    float reaction_timer_s;
    float color_rgb[3];
} SageTrafficCar;

typedef struct SageAiWorldConfig {
    uint32_t max_peds;
    uint32_t max_traffic;
    float spawn_radius_m;
    float despawn_radius_m;
    uint32_t rng_seed;
} SageAiWorldConfig;

typedef struct SageAiStats {
    uint32_t active_peds;
    uint32_t active_traffic;
    uint32_t fleeing_peds;
    uint32_t sheltered_peds;
    uint32_t cars_yielding;
    uint32_t active_stimuli;
    uint32_t total_spawns;
    uint32_t total_despawns;
    uint32_t horn_reactions;
    uint32_t collision_reactions;
    uint32_t weather_reactions;
} SageAiStats;

typedef struct SageAiWorld SageAiWorld;

SageAiWorldConfig sage_ai_config_default(void);
SageAiWorld* sage_ai_world_create(const SageAiWorldConfig* config,
                                  SageNavMesh* nav,
                                  const SageAllocator* allocator);
void sage_ai_world_destroy(SageAiWorld* ai);

/* Builds a ready-to-run 4-way city block slice (buildings, sidewalks, crosswalks,
 * 2-way lanes, signaled intersection, shelter awning) + matching navmesh! */
SageNavMesh* sage_ai_build_city_block_slice(SageAiWorld** out_ai,
                                            const SageAiWorldConfig* config,
                                            const SageAllocator* allocator);

int32_t sage_ai_add_intersection(SageAiWorld* ai,
                                 const float center_m[3],
                                 float radius_m,
                                 float cycle_seconds);
int32_t sage_ai_add_lane(SageAiWorld* ai, const SageTrafficLane* lane);

/* Broadcasts an audio/world stimulus (horn, collision, thunder, siren) to nearby AI. */
void sage_ai_emit_stimulus(SageAiWorld* ai,
                           SageStimulusKind kind,
                           const float position_m[3],
                           float radius_m,
                           float intensity,
                           float ttl_seconds);

/*
 * Updates ambient spawning/despawning (tied to focus_pos & optional SageStreamWorld),
 * traffic lights, lane following, crosswalk yielding, RVO crowd avoidance,
 * perception (LOS + stimuli), utility trees, and weather reactions.
 */
void sage_ai_update(SageAiWorld* ai,
                    const float focus_pos[3],
                    const SagePhysicsWorld* physics,
                    const SageSky* sky,
                    const SageStreamWorld* stream,
                    float dt_seconds);

uint32_t sage_ai_ped_count(const SageAiWorld* ai);
const SagePedAgent* sage_ai_ped_at(const SageAiWorld* ai, uint32_t index);
uint32_t sage_ai_traffic_count(const SageAiWorld* ai);
const SageTrafficCar* sage_ai_traffic_at(const SageAiWorld* ai, uint32_t index);
const SageTrafficIntersection* sage_ai_intersection_at(const SageAiWorld* ai, uint32_t index);
uint32_t sage_ai_intersection_count(const SageAiWorld* ai);
void sage_ai_get_stats(const SageAiWorld* ai, SageAiStats* out_stats);

/* Renders navmesh lanes, pedestrian paths, and perception indicators into sage_render3d. */
void sage_ai_debug_draw(const SageAiWorld* ai, SageRender3D* r3d);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_AI_H */
