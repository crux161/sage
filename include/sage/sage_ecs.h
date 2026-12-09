/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE's C-compatible world, component pools, and deterministic frame phases.
 * A world is single-thread owned; borrowed component pointers and views are
 * valid only until a structural change to the corresponding component pool.
 *
 * Units: positions and dimensions are meters; time is seconds; angles are
 * radians; mass is kilograms. The world is right-handed with +Y up. Quaternions
 * use x, y, z, w order and scales are dimensionless.
 */
#ifndef SAGE_ECS_H
#define SAGE_ECS_H

#include <stddef.h>
#include <stdint.h>

#include "sage_guid.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Defined in sage_platform.h; forward-declared so the core ECS header stays
 * free of platform HAL dependencies. */
struct SageAllocator;

typedef uint32_t SageEntity;

#define SAGE_NULL_ENTITY ((SageEntity)0)
#define SAGE_ENTITY_INDEX_BITS 20u
#define SAGE_ENTITY_INDEX_MASK 0x000FFFFFu
#define SAGE_ENTITY_GENERATION_MASK 0x00000FFFu
#define SAGE_MAX_ENTITIES SAGE_ENTITY_INDEX_MASK
#define SAGE_ENTITY_INDEX(entity) \
    ((uint32_t)((entity) & SAGE_ENTITY_INDEX_MASK))
#define SAGE_ENTITY_GENERATION(entity) \
    ((uint32_t)(((entity) >> SAGE_ENTITY_INDEX_BITS) & SAGE_ENTITY_GENERATION_MASK))

typedef enum SageResult {
    SAGE_OK = 0,
    SAGE_ERR_ARGUMENT = -1,
    SAGE_ERR_LIMIT = -2,
    SAGE_ERR_NOMEM = -3,
    SAGE_ERR_INVALID_ENTITY = -4,
    SAGE_ERR_NOT_FOUND = -5,
    SAGE_ERR_BUSY = -6,
    SAGE_ERR_RENDER = -7,
    SAGE_ERR_PHYSICS = -8,
    SAGE_ERR_AUDIO = -9,
    SAGE_ERR_UNSUPPORTED = -10 /* optional seam/hook not implemented (e.g. console) */
} SageResult;

typedef struct SageWorld SageWorld;

typedef struct SageWorldConfig {
    uint32_t max_entities; /* 0 selects 4096; maximum is SAGE_MAX_ENTITIES. */
    float fixed_step_seconds; /* 0 selects 1/60 second. */
    uint32_t max_fixed_steps_per_frame; /* 0 selects 8; maximum is 64. */
    /*
     * Upper bound on the delta any single sage_ecs_advance() call accepts, so
     * stalls (window drags, breakpoints, app suspend) do not produce huge
     * frame-phase deltas. 0 selects 0.1 seconds.
     */
    float max_frame_delta_seconds;
} SageWorldConfig;

SageWorldConfig sage_ecs_config_default(void);
SageWorld* sage_ecs_world_create(const SageWorldConfig* config);
/*
 * Creates a world whose every allocation (pools, identity tables, hierarchy,
 * labels, systems) goes through `allocator` (NULL selects the default heap),
 * so play-in-editor worlds can be arena-isolated and leak-checked.
 */
SageWorld* sage_ecs_world_create_ex(const SageWorldConfig* config,
                                    const struct SageAllocator* allocator);
void sage_ecs_world_destroy(SageWorld* world);

/*
 * Returns SAGE_NULL_ENTITY if the world is full or is currently advancing.
 * Every entity receives a persistent SageGuid at creation (drawn from a
 * per-world deterministic stream seeded by world creation order).
 */
SageEntity sage_ecs_entity_create(SageWorld* world);
/*
 * Creates an entity with an explicit persistent GUID (prefab instantiation,
 * undo/redo, scene load). Fails with SAGE_NULL_ENTITY if the GUID is null or
 * already assigned to a live entity. Recreating a destroyed entity's GUID
 * succeeds and resolves to the new runtime handle.
 */
SageEntity sage_ecs_entity_create_with_guid(SageWorld* world, SageGuid guid);
SageResult sage_ecs_entity_destroy(SageWorld* world, SageEntity entity);
int sage_ecs_entity_alive(const SageWorld* world, SageEntity entity);
uint32_t sage_ecs_entity_count(const SageWorld* world);
int sage_ecs_world_is_advancing(const SageWorld* world);

/* Persistent identity lookup (dense GUID <-> entity map). */
SageGuid sage_ecs_entity_guid(const SageWorld* world, SageEntity entity);
SageEntity sage_ecs_entity_find_by_guid(const SageWorld* world, SageGuid guid);

/*
 * Copies up to `capacity` live entities into out_entities in ascending index
 * order; returns the total live entity count (snapshot may be partial when
 * capacity is smaller). Cold-path helper for serialization and outliners.
 */
uint32_t sage_ecs_entity_snapshot(const SageWorld* world,
                                  SageEntity* out_entities,
                                  uint32_t capacity);

typedef struct SageTransform {
    float position_m[3];
    float rotation_xyzw[4];
    float scale[3];
} SageTransform;

void sage_transform_identity(SageTransform* transform);

/*
 * Blends two transforms: positions and scales lerp, rotations take the
 * shortest-arc normalized lerp. t is clamped to [0, 1]. out may alias a or b.
 */
void sage_transform_lerp(const SageTransform* a,
                         const SageTransform* b,
                         float t,
                         SageTransform* out);

typedef struct SageRenderBinding {
    uint32_t shader_id;
    uint32_t material_id;
    uint32_t flags;
} SageRenderBinding;

typedef enum SagePhysicsShape {
    SAGE_PHYSICS_SHAPE_BOX = 1,
    SAGE_PHYSICS_SHAPE_SPHERE = 2,
    SAGE_PHYSICS_SHAPE_CAPSULE = 3,
    SAGE_PHYSICS_SHAPE_CONVEX_HULL = 4,
    SAGE_PHYSICS_SHAPE_MESH = 5,
    SAGE_PHYSICS_SHAPE_HEIGHTFIELD = 6,
    SAGE_PHYSICS_SHAPE_COMPOUND = 7
} SagePhysicsShape;

typedef enum SagePhysicsBodyFlags {
    SAGE_PHYSICS_BODY_STATIC = 1u << 0,
    SAGE_PHYSICS_BODY_KINEMATIC = 1u << 1,
    SAGE_PHYSICS_BODY_TRIGGER = 1u << 2
} SagePhysicsBodyFlags;

typedef struct SagePhysicsBody {
    SagePhysicsShape shape;
    uint32_t flags;
    uint32_t material_tag;
    /* 32-bit collision layer & mask (0 defaults to layer=1, mask=0xFFFFFFFF). */
    uint32_t collision_layer;
    uint32_t collision_mask;
    float mass_kg;
    float friction; /* Non-negative friction coefficient. */
    float restitution; /* Bounciness in [0, 1]. */
    /* Box half-extents; sphere radius in x; capsule radius in x and half-height in y. */
    /* Physics dimensions are explicit and do not inherit transform scale. */
    float dimensions_m[3];
    /* Opaque adapter handle. SAGE headers do not expose Bullet/Jolt types. */
    uint64_t backend_handle;
} SagePhysicsBody;

typedef struct SageAudioTrigger {
    uint32_t event_id;
    uint32_t flags;
    float gain;
    float pitch;
} SageAudioTrigger;

/* Views are borrowed dense arrays. Structural changes invalidate their pointers. */
typedef struct SageTransformView {
    const SageEntity* entities;
    SageTransform* components;
    uint32_t count;
} SageTransformView;

typedef struct SageRenderBindingView {
    const SageEntity* entities;
    SageRenderBinding* components;
    uint32_t count;
} SageRenderBindingView;

typedef struct SagePhysicsBodyView {
    const SageEntity* entities;
    SagePhysicsBody* components;
    uint32_t count;
} SagePhysicsBodyView;

typedef struct SageAudioTriggerView {
    const SageEntity* entities;
    SageAudioTrigger* components;
    uint32_t count;
} SageAudioTriggerView;

/* Getters return borrowed read-only pointers; views allow dense iteration. */
#define SAGE_DECLARE_COMPONENT_API(name, type, view_type) \
    SageResult sage_ecs_##name##_set(SageWorld* world, SageEntity entity, \
                                     const type* component); \
    SageResult sage_ecs_##name##_remove(SageWorld* world, SageEntity entity); \
    const type* sage_ecs_##name##_get(const SageWorld* world, SageEntity entity); \
    SageResult sage_ecs_##name##_view(SageWorld* world, view_type* out_view)

SAGE_DECLARE_COMPONENT_API(transform, SageTransform, SageTransformView);
SAGE_DECLARE_COMPONENT_API(render_binding, SageRenderBinding, SageRenderBindingView);
SAGE_DECLARE_COMPONENT_API(physics_body, SagePhysicsBody, SagePhysicsBodyView);
SAGE_DECLARE_COMPONENT_API(audio_trigger, SageAudioTrigger, SageAudioTriggerView);

#undef SAGE_DECLARE_COMPONENT_API

/* =========================================================================
 * Parent-child hierarchy (S3). first_child / next_sibling are runtime-only
 * caches rebuilt on load; serialization persists the parent GUID alone.
 * =========================================================================*/
typedef struct SageHierarchy {
    SageEntity parent;       /* SAGE_NULL_ENTITY for roots */
    SageEntity first_child;  /* head of the child linked list */
    SageEntity next_sibling; /* next child of the same parent */
} SageHierarchy;

typedef struct SageHierarchyView {
    const SageEntity* entities;
    SageHierarchy* components;
    uint32_t count;
} SageHierarchyView;

/*
 * Reparents `entity` under `parent` (SAGE_NULL_ENTITY makes it a root).
 * Cycle-checked: reparenting an entity under itself or any of its descendants
 * returns SAGE_ERR_ARGUMENT. Hierarchy components are created on demand for
 * both entities. Destroying a parent reparents its children to its own parent
 * (or to root). Structural change: SAGE_ERR_BUSY while advancing.
 */
SageResult sage_ecs_set_parent(SageWorld* world, SageEntity entity, SageEntity parent);
const SageHierarchy* sage_ecs_hierarchy_get(const SageWorld* world, SageEntity entity);
SageResult sage_ecs_hierarchy_view(SageWorld* world, SageHierarchyView* out_view);

/*
 * Composes two TRS transforms: out = a ∘ b (b expressed in a's local space).
 * Scales multiply, rotations quaternion-multiply, positions rotate by a.
 * Non-uniform scale combined with rotation discards shear (standard TRS
 * limitation). out may alias a or b.
 */
void sage_transform_mul(const SageTransform* a, const SageTransform* b, SageTransform* out);

/*
 * Local -> world transform propagation: composes the entity's local transform
 * with every ancestor up to the root. Entities without a transform component
 * contribute identity. Returns SAGE_ERR_INVALID_ENTITY for stale handles and
 * SAGE_ERR_LIMIT beyond 1024 hierarchy depth.
 */
SageResult sage_ecs_transform_world_get(const SageWorld* world,
                                        SageEntity entity,
                                        SageTransform* out_world);

/* =========================================================================
 * Cold entity labels & tags (S3 outliner metadata; not hot component pools)
 * =========================================================================*/
SageResult sage_ecs_entity_set_label(SageWorld* world, SageEntity entity, const char* label);
const char* sage_ecs_entity_label(const SageWorld* world, SageEntity entity);
SageResult sage_ecs_entity_add_tag(SageWorld* world, SageEntity entity, const char* tag);
SageResult sage_ecs_entity_remove_tag(SageWorld* world, SageEntity entity, const char* tag);
int sage_ecs_entity_has_tag(const SageWorld* world, SageEntity entity, const char* tag);
uint32_t sage_ecs_entity_tag_count(const SageWorld* world, SageEntity entity);
const char* sage_ecs_entity_tag(const SageWorld* world, SageEntity entity, uint32_t index);

/* =========================================================================
 * Persistent asset GUID references (S3). Runtime binding ids (material_id,
 * shader_id, event_id) stay runtime-scoped; these references carry the durable
 * asset identity so links survive asset moves/renames and scene reloads.
 * =========================================================================*/
typedef enum SageSceneAssetKind {
    SAGE_SCENE_ASSET_OTHER = 0,
    SAGE_SCENE_ASSET_MESH = 1,
    SAGE_SCENE_ASSET_MATERIAL = 2,
    SAGE_SCENE_ASSET_TEXTURE = 3,
    SAGE_SCENE_ASSET_SHADER = 4,
    SAGE_SCENE_ASSET_AUDIO = 5,
    SAGE_SCENE_ASSET_COLLIDER = 6,
    SAGE_SCENE_ASSET_SCENE = 7,
    SAGE_SCENE_ASSET_SCRIPT = 8,
    SAGE_SCENE_ASSET_SEQUENCE = 9,
    SAGE_SCENE_ASSET_LIGHT = 10,
    SAGE_SCENE_ASSET_CAMERA = 11
} SageSceneAssetKind;

typedef struct SageAssetRef {
    SageGuid guid;   /* persistent asset GUID (SAGEPAK2 trailer / cook metadata) */
    uint32_t kind;   /* SageSceneAssetKind */
    uint32_t slot;   /* runtime binding slot the GUID resolves to (e.g. material_id) */
} SageAssetRef;

/* Upserts by (kind, slot); a null GUID removes the reference. */
SageResult sage_ecs_asset_ref_set(SageWorld* world, SageEntity entity, const SageAssetRef* ref);
SageResult sage_ecs_asset_ref_remove(SageWorld* world, SageEntity entity,
                                     uint32_t kind, uint32_t slot);
uint32_t sage_ecs_asset_ref_count(const SageWorld* world, SageEntity entity);
/* index < sage_ecs_asset_ref_count(); refs iterate in insertion order. */
SageResult sage_ecs_asset_ref_get(const SageWorld* world, SageEntity entity,
                                  uint32_t index, SageAssetRef* out_ref);

/*
 * Restores serialization clock state (used by scene load and editor snapshots).
 * fixed_step_seconds must be finite and positive; the accumulator resets to 0.
 */
SageResult sage_ecs_world_set_clock(SageWorld* world,
                                    float fixed_step_seconds,
                                    uint64_t frame_index,
                                    uint64_t simulation_tick);

/* =========================================================================
 * S5 deterministic tick snapshots (play-in-editor rollback / replay).
 * Runtime-only opaque blobs (same build & world capacity); NOT a disk format.
 * Systems registrations are host-owned and are neither captured nor restored.
 * =========================================================================*/
/*
 * Captures the complete world state: entity slots & generations, free list,
 * persistent GUIDs + auto-GUID stream, every component pool (dense order and
 * interpolation shadows included), hierarchy, labels/tags/asset refs, and the
 * full simulation clock. Caller frees *out_bytes with sage_free(allocator,...).
 */
SageResult sage_ecs_world_snapshot(const SageWorld* world,
                                   const struct SageAllocator* allocator,
                                   uint8_t** out_bytes, size_t* out_size);
/*
 * Restores a snapshot into a world created with the same max_entities,
 * reproducing bit-identical state (including future auto-GUID draws and
 * entity handle values). Returns SAGE_ERR_ARGUMENT on capacity/format mismatch.
 */
SageResult sage_ecs_world_restore(SageWorld* world, const uint8_t* bytes, size_t size);

/* =========================================================================
 * Entity picking (S3): analytic ray vs entity colliders, hierarchy-aware.
 * =========================================================================*/
typedef struct SagePickHit {
    SageEntity entity;
    SageGuid guid;
    float distance_m;
    float point_m[3];
    float normal[3];
} SagePickHit;

#define SAGE_PICK_INCLUDE_TRIGGERS (1u << 0)

/*
 * Nearest ray hit against entities carrying a SagePhysicsBody (box / sphere /
 * capsule analytic; other shapes fall back to their dimensions AABB). Collider
 * pose follows the hierarchy world transform; dimensions do not inherit scale
 * (matching sage_phys). `direction` need not be normalized. Returns
 * SAGE_ERR_NOT_FOUND on miss, SAGE_ERR_ARGUMENT on bad input.
 */
SageResult sage_ecs_pick_ray(const SageWorld* world,
                             const float origin_m[3],
                             const float direction[3],
                             float max_distance_m,
                             uint32_t flags,
                             SagePickHit* out_hit);

typedef enum SageSystemPhase {
    SAGE_PHASE_INPUT = 0,
    SAGE_PHASE_FIXED_UPDATE = 1,
    SAGE_PHASE_EVENTS = 2,
    SAGE_PHASE_RENDER = 3,
    SAGE_PHASE_COUNT = 4
} SageSystemPhase;

typedef struct SageSystemContext {
    SageSystemPhase phase;
    float delta_seconds;
    float interpolation;
    uint64_t frame_index;
    uint64_t simulation_tick;
} SageSystemContext;

typedef void (*SageSystemFn)(SageWorld* world,
                             const SageSystemContext* context,
                             void* user_data);

/* Systems run in registration order within each phase. */
SageResult sage_ecs_system_register(SageWorld* world,
                                   SageSystemPhase phase,
                                   SageSystemFn function,
                                   void* user_data);
SageResult sage_ecs_system_unregister(SageWorld* world,
                                     SageSystemPhase phase,
                                     SageSystemFn function,
                                     void* user_data);

/*
 * Runs input once, fixed update zero or more times, then events and render
 * once. frame_delta_seconds is first clamped to max_frame_delta_seconds.
 * Frame-level phases receive the clamped delta; fixed update receives
 * the configured fixed step. Excess catch-up time beyond the configured step
 * limit is discarded to avoid an unbounded spiral of updates. Structural
 * changes and system registration from inside callbacks return SAGE_ERR_BUSY;
 * update existing component values directly or queue structural changes for
 * the next frame.
 */
SageResult sage_ecs_advance(SageWorld* world, float frame_delta_seconds);

/*
 * Render interpolation support. The world keeps a copy of every transform as
 * it was before the most recent fixed update, parallel to the transform view
 * (same entities, same order, same count). Blend previous -> current by
 * sage_ecs_interpolation() to render smoothly at any display refresh rate.
 *
 * Setting a transform with sage_ecs_transform_set() outside sage_ecs_advance()
 * snaps its previous copy as well (teleport). For smooth motion, move
 * entities during SAGE_PHASE_FIXED_UPDATE.
 */
SageResult sage_ecs_transform_previous_view(SageWorld* world, SageTransformView* out_view);

/* Clamped delta accepted by the most recent sage_ecs_advance() call. */
float sage_ecs_last_frame_delta(const SageWorld* world);
/* Fixed updates run by the most recent sage_ecs_advance() call. */
uint32_t sage_ecs_last_fixed_steps(const SageWorld* world);
float sage_ecs_fixed_step(const SageWorld* world);
uint64_t sage_ecs_frame_index(const SageWorld* world);
uint64_t sage_ecs_simulation_tick(const SageWorld* world);
float sage_ecs_interpolation(const SageWorld* world);

const char* sage_ecs_result_string(SageResult result);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_ECS_H */
