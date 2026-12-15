/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE's C-compatible world, component pools, and deterministic frame phases.
 * A world is single-thread owned; borrowed component pointers and views are
 * valid only until a structural change to the corresponding component pool.
 * M32: systems that declare their component access may run concurrently on a
 * bound scheduler (sage_jobs_bind_world); structural changes made during
 * sage_ecs_advance() go through per-system command buffers.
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
    SAGE_ERR_UNSUPPORTED = -10, /* optional seam/hook not implemented (e.g. console) */
    SAGE_ERR_CANCELLED = -11    /* M32: work was cancelled before or while running */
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
/* M35 durable identity cursor. Restoring this at a quiescent boundary prevents
 * disk reload/reimport from reusing GUIDs of deleted runtime entities. This is
 * identity-generator state, not a simulation/replay snapshot. */
uint64_t sage_ecs_guid_rng_state(const SageWorld* world);
SageResult sage_ecs_guid_rng_restore(SageWorld* world, uint64_t state);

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

/* SageRenderBinding.flags bits (host presentation controls). */
#define SAGE_RENDER_BINDING_HIDDEN (1u << 0) /* entity hidden from 3D presentation */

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
/* Finds the first live entity whose label equals `label` (labels are cold
 * outliner metadata; duplicate labels resolve to the earliest created entry).
 * Returns SAGE_NULL_ENTITY when no live entity carries the label. */
SageEntity sage_ecs_find_by_label(const SageWorld* world, const char* label);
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

typedef struct SageEcsCommands SageEcsCommands;

typedef struct SageSystemContext {
    SageSystemPhase phase;
    float delta_seconds;
    float interpolation;
    uint64_t frame_index;
    uint64_t simulation_tick;
    /* M32: this system's deferred structural commands. The world applies
     * every system's buffer after the phase, in registration order, so the
     * result does not depend on which systems ran concurrently. NULL only if
     * the buffer could not be allocated. */
    SageEcsCommands* commands;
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

/* =========================================================================
 * M32: component type ids, extension components and structural versions
 * =========================================================================*/
#define SAGE_ECS_ABI_VERSION 2u

enum {
    SAGE_ECS_COMPONENT_TRANSFORM = 0,
    SAGE_ECS_COMPONENT_RENDER_BINDING = 1,
    SAGE_ECS_COMPONENT_PHYSICS_BODY = 2,
    SAGE_ECS_COMPONENT_AUDIO_TRIGGER = 3,
    SAGE_ECS_COMPONENT_HIERARCHY = 4, /* Read-only here; use sage_ecs_set_parent */
    SAGE_ECS_COMPONENT_FIRST_EXTENSION = 16,
    SAGE_ECS_MAX_COMPONENT_TYPES = 256
};
#define SAGE_ECS_COMPONENT_INVALID UINT32_MAX

typedef struct SageComponentDesc {
    uint32_t struct_size; /* sizeof(SageComponentDesc) */
    uint32_t size;        /* Bytes, 1..65536; plain data copied with memcpy */
    uint32_t alignment;   /* Power of two <= 16; 0 selects 8 */
    uint32_t flags;       /* Reserved, 0 */
    const char* name;     /* Unique per world; copied */
} SageComponentDesc;

/*
 * Registers a plain-data component type (not while advancing). Ids are
 * assigned in registration order from SAGE_ECS_COMPONENT_FIRST_EXTENSION.
 * Extension components are removed with their entity and are captured by
 * world snapshots; restore requires the same registrations in the same order.
 */
SageResult sage_ecs_component_register(SageWorld* world, const SageComponentDesc* desc,
                                       uint32_t* out_id);
uint32_t sage_ecs_component_find(const SageWorld* world, const char* name);
/* Element size of a built-in or extension id, 0 if unknown. */
uint32_t sage_ecs_component_size(const SageWorld* world, uint32_t component);

/* Generic accessors for built-in and extension ids, with the same rules as the
 * typed functions: adding or removing a component while advancing returns
 * SAGE_ERR_BUSY, while updating an existing one is allowed. */
SageResult sage_ecs_component_set(SageWorld* world, SageEntity entity, uint32_t component,
                                  const void* data);
const void* sage_ecs_component_get(const SageWorld* world, SageEntity entity,
                                   uint32_t component);
void* sage_ecs_component_get_mut(SageWorld* world, SageEntity entity, uint32_t component);
SageResult sage_ecs_component_remove(SageWorld* world, SageEntity entity, uint32_t component);

typedef struct SageComponentView {
    const SageEntity* entities;
    void* components;  /* count elements, stride bytes apart */
    uint32_t count;
    uint32_t stride;
    uint64_t version;  /* Structural version when the view was taken */
} SageComponentView;
SageResult sage_ecs_component_view(SageWorld* world, uint32_t component,
                                   SageComponentView* out_view);
/*
 * Structural version of a component pool: it changes whenever an entity gains
 * or loses the component (and on restore), which is exactly when views of the
 * pool become invalid. Compare it with SageComponentView.version to detect a
 * stale view; 0 for unknown ids.
 */
uint64_t sage_ecs_component_version(const SageWorld* world, uint32_t component);
/* Copies the pool's entities (dense order) for iteration that may change
 * structure; returns the total count, copying at most capacity. */
uint32_t sage_ecs_component_snapshot(const SageWorld* world, uint32_t component,
                                     SageEntity* out_entities, uint32_t capacity);

/* =========================================================================
 * M32: deferred structural commands
 * =========================================================================*/
/* A pending entity names an entity a buffer will create. Real entities never
 * have generation 0, so pending handles cannot be confused with them. */
#define SAGE_ECS_ENTITY_IS_PENDING(entity) \
    ((entity) != SAGE_NULL_ENTITY && SAGE_ENTITY_GENERATION(entity) == 0u)

/* Records commands without touching a world; one buffer per thread. Storage
 * grows through `allocator` up to max_bytes (0 = unbounded); a full buffer
 * returns SAGE_ERR_LIMIT and records nothing. */
SageEcsCommands* sage_ecs_commands_create(const struct SageAllocator* allocator,
                                          size_t max_bytes);
void sage_ecs_commands_destroy(SageEcsCommands* commands);
void sage_ecs_commands_reset(SageEcsCommands* commands);
uint32_t sage_ecs_commands_count(const SageEcsCommands* commands);
size_t sage_ecs_commands_bytes(const SageEcsCommands* commands);

/* Returns a pending entity, or SAGE_NULL_ENTITY when the buffer is full. */
SageEntity sage_ecs_cmd_create(SageEcsCommands* commands);
SageResult sage_ecs_cmd_destroy(SageEcsCommands* commands, SageEntity entity);
SageResult sage_ecs_cmd_set(SageEcsCommands* commands, SageEntity entity,
                            uint32_t component, const void* data, uint32_t size);
SageResult sage_ecs_cmd_remove(SageEcsCommands* commands, SageEntity entity,
                               uint32_t component);
SageResult sage_ecs_cmd_set_parent(SageEcsCommands* commands, SageEntity entity,
                                   SageEntity parent);

typedef struct SageEcsApplyReport {
    uint32_t struct_size;
    uint32_t applied;       /* Commands that changed the world */
    uint32_t created;
    uint32_t destroyed;
    uint32_t skipped_stale; /* Target or parent no longer alive: skipped */
    uint32_t failed;        /* Rejected by the world (first_error says why) */
    SageResult first_error;
} SageEcsApplyReport;

/*
 * Applies the buffer in recording order (not while advancing; systems use
 * their context buffer instead). Before changing anything it checks that every
 * component id and size is known and that the world has a free slot for every
 * create; otherwise it returns SAGE_ERR_ARGUMENT or SAGE_ERR_LIMIT and the
 * world is unchanged. Commands whose target has died are skipped. A buffer
 * applies once; reset it to reuse it. Returns SAGE_OK or the first error.
 */
SageResult sage_ecs_commands_apply(SageWorld* world, SageEcsCommands* commands,
                                   SageEcsApplyReport* out_report);
/* After apply: the real entity a pending entity became (until reset). */
SageEntity sage_ecs_commands_resolve(const SageEcsCommands* commands, SageEntity pending);

/* =========================================================================
 * M32: declared system access and parallel phases
 * =========================================================================*/
/* A user-defined shared resource (physics world, audio mixer, ...) that is
 * not a component. Systems conflict on resources exactly as on components. */
#define SAGE_ECS_RESOURCE(key) (0x80000000u | (uint32_t)(key))

enum {
    /* Runs alone on the advancing thread, after every earlier system in the
     * phase has finished. Systems registered with sage_ecs_system_register()
     * are exclusive. */
    SAGE_SYSTEM_EXCLUSIVE = 1u << 0
};

typedef struct SageSystemDesc {
    uint32_t struct_size; /* sizeof(SageSystemDesc) */
    uint32_t phase;       /* SageSystemPhase */
    SageSystemFn function;
    void* user_data;
    const char* name;     /* Optional; copied */
    const uint32_t* reads;  /* Component ids or SAGE_ECS_RESOURCE keys */
    uint32_t read_count;
    const uint32_t* writes;
    uint32_t write_count;
    uint32_t flags;       /* SAGE_SYSTEM_* */
    uint32_t reserved;
} SageSystemDesc;

/*
 * Registers a system with declared access. With a scheduler bound, two
 * non-exclusive systems of one phase run concurrently unless one writes
 * something the other reads or writes; conflicting systems keep registration
 * order. Inside such a system, component accessors enforce the declaration:
 * get/view need read or write access, set/get_mut/remove need write access.
 * An undeclared access returns SAGE_ERR_BUSY (NULL for getters) and is counted
 * in SageWorldStats.access_violations. A view is checked as a read; writing
 * through it needs write access by contract. Without a scheduler, systems run
 * serially in registration order with the same checks.
 */
SageResult sage_ecs_system_register_ex(SageWorld* world, const SageSystemDesc* desc);

typedef struct SageEcsScheduler {
    uint32_t struct_size;
    uint32_t concurrency; /* Lanes including the advancing thread */
    void* context;
    SageResult (*submit)(void* context, SageResult (*function)(void* arg), void* arg,
                         const uint64_t* dependencies, uint32_t dependency_count,
                         uint64_t* out_handle);
    /* Waits for and releases a handle; may run other work meanwhile. */
    SageResult (*wait)(void* context, uint64_t handle, SageResult* out_result);
} SageEcsScheduler;
/* Normally set through sage_jobs_bind_world(). NULL restores serial phases.
 * A full scheduler makes the phase fall back to serial execution. */
SageResult sage_ecs_world_set_scheduler(SageWorld* world, const SageEcsScheduler* scheduler);

/* =========================================================================
 * M32: generation policy and world statistics
 * =========================================================================*/
typedef enum SageEntityGenerationPolicy {
    /* Default: a slot's 12-bit generation wraps from 4095 to 1, so a handle
     * held across 4095 reuses of its slot can alias a newer entity. */
    SAGE_ECS_GENERATION_WRAP = 0,
    /* A slot whose generation is exhausted is retired, never reused, so a
     * stale handle can never alias. Capacity shrinks by one per retirement. */
    SAGE_ECS_GENERATION_RETIRE = 1
} SageEntityGenerationPolicy;
SageResult sage_ecs_world_set_generation_policy(SageWorld* world, uint32_t policy);

typedef struct SageWorldStats {
    uint32_t struct_size;
    uint32_t max_entities;
    uint32_t live_entities;
    uint32_t free_slots;
    uint32_t retired_slots;
    uint32_t component_types;  /* Built-in plus registered */
    uint32_t systems;
    uint32_t declared_systems;
    uint64_t component_bytes;  /* Pool storage currently allocated */
    uint64_t access_violations;
    uint64_t commands_applied;
    uint64_t commands_skipped;
    uint64_t parallel_phases;  /* Phase runs that used the scheduler */
    uint64_t serial_fallbacks; /* Phase runs the scheduler could not accept */
    uint64_t concurrent_peak;  /* Most systems in flight at once */
} SageWorldStats;
SageResult sage_ecs_world_get_stats(const SageWorld* world, SageWorldStats* out_stats);

const char* sage_ecs_result_string(SageResult result);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_ECS_H */
