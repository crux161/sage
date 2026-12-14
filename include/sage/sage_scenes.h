/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_SCENES_H
#define SAGE_SCENES_H
/* M35 managed scenes. Single-owner control API; hold a lease while jobs or
 * plugins borrow a world. GUIDs/typed fields persist; native handles never do. */
#include "sage_asset.h"
#include "sage_save.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_SCENE_DOCUMENT_VERSION 1u
#define SAGE_SCENE_VALUE_CAPACITY 64u
#define SAGE_SCENE_RECORD_BYTES 128u
#define SAGE_SCENE_BUILTIN_HI UINT64_C(0x5341474553434e31)
enum {
    SAGE_SCENE_TRANSFORM = 1,
    SAGE_SCENE_META = 2,
    SAGE_SCENE_POSITION = 11,
    SAGE_SCENE_ROTATION = 12,
    SAGE_SCENE_SCALE = 13,
    SAGE_SCENE_PARENT = 21,
    SAGE_SCENE_LABEL = 22,
    SAGE_SCENE_TEXT = 1000,
    SAGE_SCENE_REFERENCE = 1001,
    SAGE_SCENE_RESET = 1002,
    SAGE_SCENE_DELETE_ENTITY = 1003,
    SAGE_SCENE_DELETE_COMPONENT = 1004,
    SAGE_SCENE_FIELD_SOFT = 1u
};
static inline SageGuid sage_scene_builtin(uint32_t id) {
    SageGuid g;
    g.lo = id;
    g.hi = SAGE_SCENE_BUILTIN_HI;
    return g;
}
typedef struct SageSceneRef {
    SageGuid world, entity;
} SageSceneRef;
typedef struct SageSceneRecord {
    SageGuid entity, component, field;
    uint32_t type, size;
    uint8_t value[SAGE_SCENE_VALUE_CAPACITY]; /* canonical LE, not native POD */
} SageSceneRecord;
typedef struct SageSceneField {
    SageGuid id;
    uint32_t type, offset, flags;
} SageSceneField;
typedef struct SageSceneComponent {
    SageGuid id, owner; /* owner identifies the plugin; metadata is copied */
    uint32_t version, native_size, field_count;
    const SageSceneField *fields; /* POD fields only, S4 scalar/vector/GUID types or REF */
    const char *name;
} SageSceneComponent;
typedef struct SageScenesConfig {
    uint32_t max_worlds, max_components, max_records, undo_depth;
    SageWorldConfig world;
} SageScenesConfig;
typedef struct SageScenes SageScenes;
typedef struct SageSceneLease {
    uint64_t manager, epoch;
    uint32_t slot, token;
} SageSceneLease;
typedef struct SageSceneConflict {
    SageGuid entity, component, field;
    uint32_t missing_targets;
} SageSceneConflict;
SageScenesConfig sage_scenes_config_default(void);
SageScenes *sage_scenes_create(const SageScenesConfig *, const SageAllocator *);
SageResult sage_scenes_destroy(SageScenes *); /* BUSY while any lease exists */
SageResult sage_scenes_register(SageScenes *, const SageSceneComponent *);
SageResult sage_scenes_unregister_owner(SageScenes *, SageGuid owner);
/* Document writer sorts records, validates canonical typed values and emits a
 * checksummed SAGEWRL1 cooked document. Caller frees through the allocator. */
SageResult sage_scene_document_write(SageGuid asset, const SageSceneRecord *, uint32_t count,
                                     const SageAllocator *, uint8_t **, size_t *);
/* Open/reimport is transactional. Persistent deltas merge over new defaults;
 * deleted override targets report conflicts and leave the old world intact. */
SageResult sage_scenes_open(SageScenes *, SageGuid instance, const uint8_t *, size_t,
                            int persistent, SageSceneConflict *);
SageResult sage_scenes_unload(SageScenes *, SageGuid instance); /* captures deltas */
SageResult sage_scenes_forget(SageScenes *, SageGuid instance); /* explicit state deletion */
SageResult sage_scenes_acquire(SageScenes *, SageGuid instance, SageSceneLease *);
SageResult sage_scenes_release(SageScenes *, SageSceneLease);
SageWorld *sage_scenes_world(SageScenes *, SageSceneLease); /* NULL for expired/foreign lease */
SageResult sage_scenes_resolve(SageScenes *, SageSceneRef, SageSceneLease *, SageEntity *);
/* Null world in a stored reference means its owning world instance. */
SageResult sage_scenes_resolve_from(SageScenes *, SageGuid context, SageSceneRef, SageSceneLease *,
                                    SageEntity *);
typedef struct SageSceneReferences {
    uint32_t resolved, soft_missing, required_missing;
} SageSceneReferences;
SageResult sage_scenes_check_references(SageScenes *, SageGuid, SageSceneReferences *);
uint32_t sage_scenes_component_id(SageScenes *, SageSceneLease, SageGuid component);
/* Typed edits support sets, entity/component tombstones and RESET of an
 * override. Edits, undo, reimport and unload require all leases released. */
SageResult sage_scenes_edit(SageScenes *, SageGuid, const SageSceneRecord *, uint32_t,
                            SageSceneConflict *);
SageResult sage_scenes_undo(SageScenes *, SageGuid);
SageResult sage_scenes_begin_play(SageScenes *, SageGuid authoring, SageGuid session);
/* Portable persistent-world state, including unloaded-cell changes. Session
 * worlds are excluded. Restore stages everything and leaves restored worlds
 * unloaded; open with current cooked content to apply their stable deltas. */
SageResult sage_scenes_capture(SageScenes *, const SageAllocator *, uint8_t **, size_t *);
SageResult sage_scenes_restore(SageScenes *, const uint8_t *, size_t);
SageSaveParticipant sage_scenes_save_participant(SageScenes *, SageGuid participant_id);
#ifdef __cplusplus
}
#endif
#endif
