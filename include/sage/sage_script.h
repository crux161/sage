/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M11 Gameplay Scripting VM (sage_script).
 *
 * Pure C99 embedded bytecode VM, zero OS/stdio/C++ dependencies, 100% wired
 * through SageAllocator (KUMO/relibc safe):
 *   - Compact bytecode compiler + stack VM for mission & trigger scripts
 *   - 64-bit XXH64 hash-dispatched native registry (zero hardcoded addresses)
 *   - Cooperative fibers: yield, wait(seconds), wait_event("name")
 *   - Dev-host hot reload preserving global variables across script edits
 *   - Global variable inspection/restore for SAGEBIN1 checkpoint serialization
 */
#ifndef SAGE_SCRIPT_H
#define SAGE_SCRIPT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "sage_ecs.h"
#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_SCRIPT_MAX_NATIVES 128u
#define SAGE_SCRIPT_MAX_FIBERS  32u
#define SAGE_SCRIPT_MAX_GLOBALS 64u
#define SAGE_SCRIPT_MAX_ARGS    8u
#define SAGE_SCRIPT_MAX_STR_LEN 128u

typedef enum SageScriptValType {
    SAGE_SCRIPT_VAL_NIL    = 0,
    SAGE_SCRIPT_VAL_NUMBER = 1,
    SAGE_SCRIPT_VAL_STRING = 2
} SageScriptValType;

typedef struct SageScriptValue {
    SageScriptValType type;
    double number;
    char str[SAGE_SCRIPT_MAX_STR_LEN];
} SageScriptValue;

/* Values are canonical: unused str bytes are always zero so identical logical
 * values have identical byte representations (S5 deterministic snapshots). */
static inline SageScriptValue sage_script_nil(void) {
    SageScriptValue v;
    memset(&v, 0, sizeof(v)); /* canonical bytes incl. padding (S5 snapshots) */
    v.type = SAGE_SCRIPT_VAL_NIL;
    return v;
}

static inline SageScriptValue sage_script_num(double n) {
    SageScriptValue v;
    memset(&v, 0, sizeof(v)); /* canonical bytes incl. padding (S5 snapshots) */
    v.type = SAGE_SCRIPT_VAL_NUMBER;
    v.number = n;
    return v;
}

typedef struct SageScriptVm SageScriptVm;
typedef uint32_t SageFiberId;

/* Native callback signature dispatched exclusively by 64-bit XXH64 name hash. */
typedef SageScriptValue (*SageScriptNativeFn)(SageScriptVm* vm,
                                              uint32_t argc,
                                              const SageScriptValue* argv,
                                              void* user_data);

typedef enum SageFiberState {
    SAGE_FIBER_DEAD       = 0,
    SAGE_FIBER_READY      = 1,
    SAGE_FIBER_WAIT_TIME  = 2,
    SAGE_FIBER_WAIT_EVENT = 3,
    SAGE_FIBER_FINISHED   = 4
} SageFiberState;

typedef struct SageScriptConfig {
    uint32_t max_instructions_per_tick; /* Watchdog budget per fiber step (default 4096) */
    uint32_t max_fibers;                /* Default 16, capped at SAGE_SCRIPT_MAX_FIBERS */
} SageScriptConfig;

typedef struct SageScriptStats {
    uint32_t registered_natives;
    uint32_t active_fibers;
    uint32_t finished_fibers;
    uint32_t total_globals;
    uint32_t hot_reload_count;
    uint64_t total_instructions;
    uint64_t total_yields;
    uint64_t native_calls;
} SageScriptStats;

/* Computes the deterministic 64-bit XXH64 hash used by native & event dispatch. */
uint64_t sage_script_hash_name(const char* name);

SageScriptConfig sage_script_config_default(void);
SageScriptVm* sage_script_vm_create(const SageScriptConfig* config,
                                    const SageAllocator* allocator);
void sage_script_vm_destroy(SageScriptVm* vm);

/* Registers a native C callback by name (hashed via XXH64; re-registering updates). */
SageResult sage_script_register_native(SageScriptVm* vm,
                                       const char* name,
                                       SageScriptNativeFn fn,
                                       void* user_data);

/* Looks up and invokes a registered native strictly by its 64-bit XXH64 hash. */
SageResult sage_script_call_native_hash(SageScriptVm* vm,
                                        uint64_t name_hash,
                                        uint32_t argc,
                                        const SageScriptValue* argv,
                                        SageScriptValue* out_result);

/*
 * Compiles & loads script source into the VM (replacing any prior module code).
 * Top-level statements execute immediately to initialize globals.
 * On syntax error, populates `sage_script_last_error(vm)` and returns SAGE_ERR_ARGUMENT.
 */
SageResult sage_script_load_source(SageScriptVm* vm,
                                   const char* module_name,
                                   const char* source_text);

/*
 * Dev-host hot reload: compiles new source, preserves existing global variable
 * values (unless newly introduced), and rebinds running fibers to matching functions
 * if `restart_entry_fn` is non-NULL.
 */
SageResult sage_script_hot_reload(SageScriptVm* vm,
                                  const char* module_name,
                                  const char* new_source_text,
                                  const char* restart_entry_fn);

/* Convenience VFS loader/hot-reloader (zero direct fopen). */
SageResult sage_script_load_vfs(SageScriptVm* vm,
                                const char* module_name,
                                const SageVfs* vfs,
                                const char* vfs_path,
                                int32_t is_hot_reload,
                                const char* restart_entry_fn);

/* Spawns a cooperative fiber starting at function `fn_name` (returns 0 on error). */
SageFiberId sage_script_spawn_fiber(SageScriptVm* vm, const char* fn_name);
void sage_script_kill_fiber(SageScriptVm* vm, SageFiberId fiber_id);
SageFiberState sage_script_fiber_state(const SageScriptVm* vm, SageFiberId fiber_id);

/* Posts a named event (hashed via XXH64) waking any fibers blocked on wait_event(). */
void sage_script_post_event(SageScriptVm* vm, const char* event_name);
void sage_script_post_event_hash(SageScriptVm* vm, uint64_t event_hash);

/* Steps all cooperative fibers by `dt_seconds`. */
void sage_script_tick(SageScriptVm* vm, float dt_seconds);

/* Global variable access & iteration (used by game code and SAGEBIN1 checkpoints). */
SageResult sage_script_set_global_num(SageScriptVm* vm, const char* name, double value);
SageResult sage_script_get_global_num(const SageScriptVm* vm, const char* name, double* out_value);
SageResult sage_script_set_global_str(SageScriptVm* vm, const char* name, const char* value);
SageResult sage_script_get_global_str(const SageScriptVm* vm, const char* name, const char** out_value);

uint32_t sage_script_global_count(const SageScriptVm* vm);
SageResult sage_script_global_at(const SageScriptVm* vm,
                                 uint32_t index,
                                 const char** out_name,
                                 SageScriptValue* out_value);

const char* sage_script_last_error(const SageScriptVm* vm);
void sage_script_get_stats(const SageScriptVm* vm, SageScriptStats* out_stats);

/* =========================================================================
 * S5 deterministic tick snapshots: globals + fiber stacks / wait timers.
 * Runtime-only opaque blobs (same build & loaded program); NOT a disk format.
 * The program and native registry are host-owned and must match on restore.
 * =========================================================================*/
struct SageAllocator;
SageResult sage_script_snapshot(const SageScriptVm* vm,
                                const struct SageAllocator* allocator,
                                uint8_t** out_bytes, size_t* out_size);
SageResult sage_script_restore(SageScriptVm* vm, const uint8_t* bytes, size_t size);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_SCRIPT_H */
