/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M36 / Waka Gameplay Scripting Runtime Adapter (sage_waka).
 *
 * Pure C99 public API with zero vendored headers exposed. Owns one Waka/Luau
 * VM per SageWorld, allocates exclusively through SageAllocator with an
 * enforced memory cap, steps deterministically in SAGE_PHASE_FIXED_UPDATE,
 * binds first-party SAGE C99 adapters (W2), exposes S4-aligned component pools
 * and SAGEBIN1/PIE snapshots (W4), and drives LIFO transactional undo/deferred
 * effects (W6).
 */
#ifndef SAGE_WAKA_H
#define SAGE_WAKA_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_audio.h"
#include "sage_ecs.h"
#include "sage_guid.h"
#include "sage_phys.h"
#include "sage_platform.h"
#include "sage_profile.h"
#include "sage_ui.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_WAKA_ABI_VERSION 1u
#define SAGE_WAK1_MAGIC "SAGEWAK1"

typedef struct SageWakaWorld SageWakaWorld;

/* Mirrors WakaFiberState (vendor/waka/include/waka/waka.h) without exposing vendor headers. */
typedef enum SageWakaFiberState {
    SAGE_WAKA_FIBER_READY = 0,
    SAGE_WAKA_FIBER_WAITING_TICK = 1,
    SAGE_WAKA_FIBER_WAITING_HANDLE = 2,
    SAGE_WAKA_FIBER_WAITING_EVENT = 3,
    SAGE_WAKA_FIBER_WAITING_GROUP = 4,
    SAGE_WAKA_FIBER_DONE = 5,
    SAGE_WAKA_FIBER_CANCELLED = 6,
    SAGE_WAKA_FIBER_ERROR = 7
} SageWakaFiberState;

typedef struct SageWakaFiberInfo {
    uint64_t id;
    SageEntity owner;
    uint64_t parent_id;
    SageWakaFiberState state;
    uint64_t wake_tick;
    uint64_t created_seq;
    uint32_t instructions_used;
    char wait_detail[64];
    char error[128];
} SageWakaFiberInfo;

typedef void (*SageWakaLogFn)(int32_t is_warn, const char* message, void* user_data);
typedef void (*SageWakaEventFn)(const char* event_name, SageEntity entity, void* user_data);
typedef void (*SageWakaToastFn)(SageEntity who, const char* message, void* user_data);
typedef void (*SageWakaAudioFn)(SageGuid sound, SageEntity entity, const char* event_name, void* user_data);

typedef struct SageWakaCallbacks {
    SageWakaLogFn on_log;
    SageWakaEventFn on_event;
    SageWakaToastFn on_toast;
    SageWakaAudioFn on_audio;
    void* user_data;
} SageWakaCallbacks;

typedef struct SageWakaConfig {
    double fixed_step_seconds;          /* Default: 1.0 / 60.0 */
    size_t memory_cap_bytes;            /* Default: 16 MiB */
    uint32_t max_instructions_per_step; /* Default: 200000 */
    uint32_t max_fibers;                /* Default: 256 */
    uint64_t rng_seed;                  /* Deterministic world RNG seed */
    int32_t register_fixed_system;      /* Nonzero registers step in SAGE_PHASE_FIXED_UPDATE (default: 1) */
    SagePhysicsWorld* physics;          /* Optional physics world for raycast / apply_impulse */
    SageAudioMixer* audio;              /* Optional audio mixer */
    SageUiContext* ui;                  /* Optional UI context */
    SageProfiler* profiler;             /* Optional CPU profiler */
    SageAllocator allocator;            /* Optional allocator (all-NULL -> default allocator) */
} SageWakaConfig;

/* =========================================================================
 * Lifecycle & scheduler (W3 / Ω2, Ω3, Ω15)
 * =========================================================================*/
SageWakaConfig sage_waka_config_default(void);
SageWakaWorld* sage_waka_create(SageWorld* world, const SageWakaConfig* config);
void sage_waka_destroy(SageWakaWorld* waka);

void sage_waka_set_callbacks(SageWakaWorld* waka, const SageWakaCallbacks* callbacks);
void sage_waka_set_physics(SageWakaWorld* waka, SagePhysicsWorld* physics);
void sage_waka_set_audio(SageWakaWorld* waka, SageAudioMixer* audio);
void sage_waka_set_ui(SageWakaWorld* waka, SageUiContext* ui);

/* Host presentation camera bound to the sage.camera bindings. Owned by the
 * host; the adapter reads and writes it in place. valid != 0 marks an
 * initialized camera; when no camera is bound the camera bindings fail with
 * WAKA_BIND_ERR_UNSUPPORTED. */
typedef struct SageWakaCamera {
    float position[3];
    float target[3];
    float fov_y_degrees;
    int32_t valid;
} SageWakaCamera;
SageResult sage_waka_set_camera(SageWakaWorld* waka, SageWakaCamera* camera);

/* Host input sample bound to the sage.input bindings (borrowed). Call once
 * per rendered frame after the host updated its action map. Held state stays
 * valid until the next call; pressed/released edges are visible only to the
 * first sage_waka_step after the sample, so one press triggers one tick. */
SageResult sage_waka_set_input(SageWakaWorld* waka,
                               const SageActionMap* actions,
                               const SageInput* input);

/* Binds the presentation viewport size read by the sage.ui.viewport_* bindings
 * (the host updates it on resize; 0,0 means unbound). */
SageResult sage_waka_set_viewport(SageWakaWorld* waka, int32_t width, int32_t height);

/* Queues one physics contact observation on the VM owner thread (typically
 * right after draining sage_phys_contacts_poll). Queued contacts become
 * readable through sage.phys.contact_count/contact during the next
 * sage_waka_step and are discarded afterwards: a physics step's contacts are
 * observed by scripts on the following fixed tick. */
SageResult sage_waka_queue_contact(SageWakaWorld* waka, const SageContactEvent* event);

SageWorld* sage_waka_world(const SageWakaWorld* waka);
size_t sage_waka_memory_bytes(const SageWakaWorld* waka);
uint64_t sage_waka_ticks(const SageWakaWorld* waka);
double sage_waka_fixed_step(const SageWakaWorld* waka);
SageResult sage_waka_last_error(const SageWakaWorld* waka, char* out_buf, size_t cap);

/* Loads a validated SAGEWAK1 container (also registers any SCHM+META component schemas). */
SageResult sage_waka_load_container(SageWakaWorld* waka,
                                    const char* module_name,
                                    const void* container_bytes,
                                    size_t byte_size,
                                    char* err_buf,
                                    size_t err_cap);

/* Package-mode runtime helpers for pure-Luau packages (U0/U1: react-lua, waka/react-ui). */
SageResult sage_waka_enable_package_shims(SageWakaWorld* waka);
SageResult sage_waka_add_module_alias(SageWakaWorld* waka, const char* alias, const char* target_path);
SageResult sage_waka_register_module_container(SageWakaWorld* waka,
                                               const char* module_name,
                                               const void* container_bytes,
                                               size_t byte_size,
                                               char* err_buf,
                                               size_t err_cap);

/* Loads a SAGE_ASSET_SCRIPT asset directly from a mounted SageAssetManager. */
SageResult sage_waka_load_asset(SageWakaWorld* waka,
                                const SageAssetManager* assets,
                                SageAssetHandle handle,
                                const char* module_name,
                                char* err_buf,
                                size_t err_cap);

/* Spawns a fiber running module_name (or module_name.fn_name). Returns 0 on failure. */
uint64_t sage_waka_spawn(SageWakaWorld* waka,
                         SageEntity owner,
                         const char* module_name,
                         const char* fn_name,
                         char* err_buf,
                         size_t err_cap);

SageResult sage_waka_despawn(SageWakaWorld* waka,
                             SageEntity owner,
                             const char* module_name,
                             const char* on_despawn_fn,
                             char* err_buf,
                             size_t err_cap);

SageResult sage_waka_cancel_fiber(SageWakaWorld* waka, uint64_t fiber_id);
SageResult sage_waka_register_fixed(SageWakaWorld* waka,
                                    SageEntity owner,
                                    const char* module_name,
                                    const char* on_fixed_fn);

/* Executes one deterministic fixed-step tick (called automatically if register_fixed_system != 0). */
SageResult sage_waka_step(SageWakaWorld* waka, char* err_buf, size_t err_cap);

/* Event & wait signaling hooks. */
SageResult sage_waka_post_event(SageWakaWorld* waka, const char* event_name, SageEntity target);
SageResult sage_waka_signal_overlap(SageWakaWorld* waka, SageGuid trigger_guid, SageEntity entrant);
SageResult sage_waka_signal_anim_clip(SageWakaWorld* waka, SageEntity entity, const char* clip_name);

/* =========================================================================
 * Transactional inventory & deterministic RNG helpers (W6)
 * =========================================================================*/
SageResult sage_waka_inventory_grant(SageWakaWorld* waka,
                                     SageEntity who,
                                     const char* item,
                                     uint32_t count);
uint32_t sage_waka_inventory_count(const SageWakaWorld* waka,
                                   SageEntity who,
                                   const char* item);

size_t sage_waka_tx_depth(const SageWakaWorld* waka);
size_t sage_waka_tx_undo_count(const SageWakaWorld* waka);
size_t sage_waka_tx_deferred_count(const SageWakaWorld* waka);
size_t sage_waka_tx_despawn_count(const SageWakaWorld* waka);

/* =========================================================================
 * Fiber & module introspection (E4 / parity checkpoints)
 * =========================================================================*/
size_t sage_waka_fiber_count(const SageWakaWorld* waka);
size_t sage_waka_fiber_inspect(const SageWakaWorld* waka,
                               SageWakaFiberInfo* out_infos,
                               size_t capacity);
SageResult sage_waka_module_get_number(SageWakaWorld* waka,
                                       const char* module_name,
                                       const char* field,
                                       double* out_val);
SageResult sage_waka_module_get_string(SageWakaWorld* waka,
                                       const char* module_name,
                                       const char* field,
                                       char* out_buf,
                                       size_t buf_size);

/* =========================================================================
 * W4 engine-owned component pools, S4 reflective editing, SAGEBIN1 & PIE snapshots (Ω4)
 * =========================================================================*/
typedef struct SageWakaFieldMeta {
    char name[64];
    SageSchemaFieldType type;
    uint32_t hint_flags;
    uint8_t is_var;
    uint8_t nullable;
    uint8_t editable;
    uint8_t readonly;
    uint8_t has_range;
    uint8_t has_step;
    double min_value;
    double max_value;
    double step;
    char units[32];
    char tooltip[128];
    char category[64];
    char asset_filter[32];
    uint32_t enum_count;
} SageWakaFieldMeta;

size_t sage_waka_schema_count(const SageWakaWorld* waka);
SageResult sage_waka_schema_name(const SageWakaWorld* waka,
                                 uint32_t schema_index,
                                 char* out_name,
                                 size_t cap);
size_t sage_waka_schema_field_count(const SageWakaWorld* waka, const char* schema_name);
SageResult sage_waka_schema_field_meta(const SageWakaWorld* waka,
                                       const char* schema_name,
                                       uint32_t field_index,
                                       SageWakaFieldMeta* out_meta);

SageResult sage_waka_component_attach(SageWakaWorld* waka,
                                      const char* schema_name,
                                      SageEntity owner);
SageResult sage_waka_component_detach(SageWakaWorld* waka,
                                      const char* schema_name,
                                      SageEntity owner);
int32_t sage_waka_component_has(const SageWakaWorld* waka,
                                const char* schema_name,
                                SageEntity owner);
size_t sage_waka_component_count(const SageWakaWorld* waka, const char* schema_name);

uint64_t sage_waka_component_spawn(SageWakaWorld* waka,
                                   SageEntity owner,
                                   const char* module_name,
                                   const char* schema_name,
                                   const char* fn_name,
                                   char* err_buf,
                                   size_t err_cap);
SageResult sage_waka_component_call(SageWakaWorld* waka,
                                    SageEntity owner,
                                    const char* module_name,
                                    const char* schema_name,
                                    const char* fn_name,
                                    char* err_buf,
                                    size_t err_cap);
SageResult sage_waka_component_register_fixed(SageWakaWorld* waka,
                                              SageEntity owner,
                                              const char* module_name,
                                              const char* schema_name,
                                              const char* on_fixed_fn);

SageResult sage_waka_field_get_f64(const SageWakaWorld* waka, const char* schema_name,
                                   SageEntity owner, const char* field_name,
                                   double* out_val, int32_t* out_present);
SageResult sage_waka_field_set_f64(SageWakaWorld* waka, const char* schema_name,
                                   SageEntity owner, const char* field_name,
                                   double val, int32_t present, int32_t validate_meta);
SageResult sage_waka_field_get_bool(const SageWakaWorld* waka, const char* schema_name,
                                    SageEntity owner, const char* field_name,
                                    int32_t* out_val, int32_t* out_present);
SageResult sage_waka_field_set_bool(SageWakaWorld* waka, const char* schema_name,
                                    SageEntity owner, const char* field_name,
                                    int32_t val, int32_t present, int32_t validate_meta);
SageResult sage_waka_field_get_u32(const SageWakaWorld* waka, const char* schema_name,
                                   SageEntity owner, const char* field_name,
                                   uint32_t* out_val, int32_t* out_present);
SageResult sage_waka_field_set_u32(SageWakaWorld* waka, const char* schema_name,
                                   SageEntity owner, const char* field_name,
                                   uint32_t val, int32_t present, int32_t validate_meta);
SageResult sage_waka_field_get_str(const SageWakaWorld* waka, const char* schema_name,
                                   SageEntity owner, const char* field_name,
                                   const char** out_val, int32_t* out_present);
SageResult sage_waka_field_set_str(SageWakaWorld* waka, const char* schema_name,
                                   SageEntity owner, const char* field_name,
                                   const char* val, int32_t present, int32_t validate_meta);
SageResult sage_waka_field_get_guid(const SageWakaWorld* waka, const char* schema_name,
                                    SageEntity owner, const char* field_name,
                                    SageGuid* out_val, int32_t* out_present);
SageResult sage_waka_field_set_guid(SageWakaWorld* waka, const char* schema_name,
                                    SageEntity owner, const char* field_name,
                                    SageGuid val, int32_t present, int32_t validate_meta);
SageResult sage_waka_field_get_f32n(const SageWakaWorld* waka, const char* schema_name,
                                    SageEntity owner, const char* field_name,
                                    float* out_vals, uint32_t count, int32_t* out_present);
SageResult sage_waka_field_set_f32n(SageWakaWorld* waka, const char* schema_name,
                                    SageEntity owner, const char* field_name,
                                    const float* vals, uint32_t count,
                                    int32_t present, int32_t validate_meta);
SageEntity sage_waka_field_resolve_entity(const SageWakaWorld* waka, const char* schema_name,
                                          SageEntity owner, const char* field_name);

/* S4 reflective bridge: exports a Waka component schema (and optional live instance
 * when owner != SAGE_NULL_ENTITY) as a standard S4 SAGEBIN1 blob consumable by
 * sage_schema_parse() / sage_schema_editor_open() with zero Waka-specific editor UI.
 * Free out_bytes via sage_free(allocator, out_bytes). */
SageResult sage_waka_component_to_s4(const SageWakaWorld* waka,
                                     const char* schema_name,
                                     SageEntity owner,
                                     const SageAllocator* allocator,
                                     uint8_t** out_bytes,
                                     size_t* out_size);

/* Applies edited field values from a validated S4 SAGEBIN1 blob back into a live
 * Waka component instance (enforcing META range/enum/readonly rules). */
SageResult sage_waka_component_apply_s4(SageWakaWorld* waka,
                                        const char* schema_name,
                                        SageEntity owner,
                                        const uint8_t* bin1_bytes,
                                        size_t byte_size);

/* Canonical SAGEBIN1 component pool serialization (instances sorted by 128-bit SageGuid,
 * runtime entity handles stripped; deserialize resolves each SageGuid in SageWorld). */
SageResult sage_waka_serialize_components(const SageWakaWorld* waka,
                                          int32_t strip_meta,
                                          uint8_t** out_bytes,
                                          size_t* out_size);
SageResult sage_waka_deserialize_components(SageWakaWorld* waka,
                                            const void* bytes,
                                            size_t size);

/* S5 PIE snapshot/restore (enforces W6.6 empty undo-log tick-boundary invariant). */
SageResult sage_waka_snapshot(const SageWakaWorld* waka,
                              uint8_t** out_bytes,
                              size_t* out_size);
SageResult sage_waka_restore(SageWakaWorld* waka,
                             const void* bytes,
                             size_t size);
void sage_waka_free_buffer(const SageWakaWorld* waka, void* buf, size_t size);

/* =========================================================================
 * W7 hot reload & Tier A VM snapshots (Ω12 / Ω13)
 * =========================================================================*/
typedef struct SageWakaReloadReport {
    int32_t rejected;
    size_t added_fields;
    size_t removed_fields;
    size_t migrated_fields;
    size_t affected_instances;
    size_t cancelled_fibers;
    size_t restarted_owners;
    char message[128];
} SageWakaReloadReport;

SageResult sage_waka_reload(SageWakaWorld* waka,
                            const char* module_name,
                            const void* container_bytes,
                            size_t byte_size,
                            SageWakaReloadReport* out_report,
                            char* err_buf,
                            size_t err_cap);

/* Tier A full VM snapshot/restore (captures committed pool + tick; restore resets
 * transient fibers/groups/events for deterministic re-simulation). */
SageResult sage_waka_vm_snapshot(SageWakaWorld* waka,
                                 uint8_t** out_bytes,
                                 size_t* out_size);
SageResult sage_waka_vm_restore(SageWakaWorld* waka,
                                const void* bytes,
                                size_t size);
void sage_waka_vm_free_buffer(SageWakaWorld* waka, void* buf, size_t size);

/* =========================================================================
 * W8 runtime stats & debugger hooks (Ω14) + W8b inheritance queries (DR-W-0018)
 * =========================================================================*/
typedef struct SageWakaStats {
    uint64_t total_steps;
    uint64_t total_instructions;
    uint32_t last_step_instructions;
    uint32_t max_instructions_per_step;
    uint64_t native_calls;
    uint64_t rollbacks;
    uint64_t reloads;
    size_t active_fibers;
    size_t peak_fibers;
    size_t memory_bytes;
    size_t memory_cap;
} SageWakaStats;

SageResult sage_waka_get_stats(const SageWakaWorld* waka, SageWakaStats* out_stats);

/* Returns 1 if `schema_name` equals `base_name` or descends from it (O(depth), zero alloc). */
int32_t sage_waka_schema_is_derived_from(const SageWakaWorld* waka,
                                         const char* schema_name,
                                         const char* base_name);

typedef enum SageWakaDebugAction {
    SAGE_WAKA_DBG_CONTINUE = 0,
    SAGE_WAKA_DBG_STEP_IN = 1,
    SAGE_WAKA_DBG_STEP_OVER = 2,
    SAGE_WAKA_DBG_STEP_OUT = 3
} SageWakaDebugAction;

typedef enum SageWakaDebugEventKind {
    SAGE_WAKA_DBG_BREAKPOINT = 1,
    SAGE_WAKA_DBG_STEP = 2,
    SAGE_WAKA_DBG_PAUSE = 3
} SageWakaDebugEventKind;

#define SAGE_WAKA_DEBUG_MAX_FRAMES 32u
#define SAGE_WAKA_DEBUG_MAX_LOCALS 128u

typedef struct SageWakaDebugFrame {
    int32_t level;
    char function_name[64];
    char source_path[128];
    int32_t line;
    int32_t generated_line;
} SageWakaDebugFrame;

typedef struct SageWakaDebugVar {
    char name[64];
    char type[24];
    char value[128];
} SageWakaDebugVar;

typedef struct SageWakaDebugStop {
    int32_t kind;
    uint32_t breakpoint_id;
    uint64_t fiber_id;
    SageEntity owner;
    char source_path[128];
    int32_t line;
    char function_name[64];
} SageWakaDebugStop;

typedef SageWakaDebugAction (*SageWakaDebugHandlerFn)(void* user_data,
                                                      const SageWakaDebugStop* stop);

SageResult sage_waka_debug_attach(SageWakaWorld* waka,
                                  SageWakaDebugHandlerFn handler,
                                  void* user_data);
void sage_waka_debug_detach(SageWakaWorld* waka);
uint32_t sage_waka_debug_add_breakpoint(SageWakaWorld* waka,
                                        const char* source,
                                        int32_t line,
                                        const char* condition);
void sage_waka_debug_clear_breakpoints(SageWakaWorld* waka);
SageResult sage_waka_debug_remove_breakpoint(SageWakaWorld* waka, uint32_t breakpoint_id);
/* Debug inspection is synchronous on the VM owner thread. Inspect suspended
 * fibers, or call from the stop callback; do not mutate/step/reload the VM in
 * that callback. Fixed-size strings are copied and may be truncated.
 * Counts are written entries, bounded by capacity and the MAX constants above. */
size_t sage_waka_debug_stack(SageWakaWorld* waka, uint64_t fiber_id,
                             SageWakaDebugFrame* out_frames, size_t capacity);
size_t sage_waka_debug_locals(SageWakaWorld* waka, uint64_t fiber_id, int32_t frame_index,
                              SageWakaDebugVar* out_vars, size_t capacity);
SageResult sage_waka_debug_source_map(const SageWakaWorld* waka, const char* module_name,
                                      int32_t generated_line, char* out_path,
                                      size_t path_cap, int32_t* out_line);
SageResult sage_waka_debug_eval(SageWakaWorld* waka,
                                uint64_t fiber_id,
                                int32_t frame_index,
                                const char* expr,
                                char* out_value,
                                size_t out_cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_WAKA_H */
