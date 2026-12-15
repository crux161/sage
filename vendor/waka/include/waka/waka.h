/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_H
#define WAKA_H
#include <stddef.h>
#include <stdint.h>
#include "container.h"
#ifdef __cplusplus
extern "C" {
#endif

#define WAKA_ABI_VERSION 1u

struct WakaBindFnDesc;
struct WakaBindContext;
struct WakaBindRecordDesc;
struct WakaBindRecordArg;
struct WakaComponentPool;
struct WakaTx;

typedef uint64_t WakaWait;
typedef uint64_t WakaFiberId;
typedef uint64_t WakaOwnerId;

#define WAKA_OWNER_WORLD ((WakaOwnerId)0u)

typedef struct WakaWaitOps {
    int (*poll)(void*, WakaWait);
    void (*signal)(void*, WakaWait);
    void (*cancel)(void*, WakaWait);
} WakaWaitOps;

typedef struct WakaTransactionOps {
    uint64_t (*savepoint)(void*);
    void (*rollback)(void*, uint64_t);
    void (*commit)(void*, uint64_t);
    int (*defer_effect)(void*, uint64_t);
} WakaTransactionOps;

typedef struct WakaSchemaOps {
    int (*register_schema)(void*, const void*, size_t);
} WakaSchemaOps;

typedef struct WakaEntityOps {
    /* Resolve persistent 128-bit GUID (guid_hi, guid_lo) to a live runtime entity handle, or 0. */
    uint64_t (*resolve_entity)(void* user, uint64_t guid_hi, uint64_t guid_lo);
} WakaEntityOps;

typedef struct WakaTraceOps {
    void (*log)(void*, const char*);
    void (*profile)(void*, const char*, int);
} WakaTraceOps;

typedef struct WakaHostOps {
    uint32_t abi_version, struct_size;
    void* user;
    /* Same allocation shape as SageAllocator; storage must be max-aligned. */
    void* (*alloc)(size_t, void*);
    void* (*realloc)(void*, size_t, void*);
    void (*free)(void*, void*);
    uint64_t (*ticks)(void*);
    /* Nullable service tables must outlive the VM. */
    const WakaWaitOps* waits;
    const WakaTransactionOps* transactions;
    const WakaSchemaOps* schemas;
    const WakaEntityOps* entities;
    const WakaTraceOps* trace;
} WakaHostOps;

typedef struct WakaVmConfig {
    uint32_t abi_version, struct_size;
    double fixed_step_seconds;
    uint32_t max_instructions_per_step;
    uint32_t max_fibers;
} WakaVmConfig;

typedef enum WakaFiberState {
    WAKA_FIBER_READY = 0,
    WAKA_FIBER_WAITING_TICK = 1,
    WAKA_FIBER_WAITING_HANDLE = 2,
    WAKA_FIBER_WAITING_EVENT = 3,
    WAKA_FIBER_WAITING_GROUP = 4,
    WAKA_FIBER_DONE = 5,
    WAKA_FIBER_CANCELLED = 6,
    WAKA_FIBER_ERROR = 7
} WakaFiberState;

typedef struct WakaFiberInfo {
    WakaFiberId id;
    WakaOwnerId owner;
    WakaFiberId parent_id;
    WakaFiberState state;
    uint64_t wake_tick;
    uint64_t created_seq;
    WakaWait wait_handle;
    uint32_t instructions_used;
    char wait_detail[64];
    char error[128];
} WakaFiberInfo;

typedef struct WakaVm WakaVm;

/* VM lifecycle and configuration (all memory routed through WakaHostOps). */
WakaVm* waka_vm_create(const WakaHostOps*, size_t memory_cap);
void waka_vm_destroy(WakaVm*);
int waka_vm_configure(WakaVm*, const WakaVmConfig*);
size_t waka_vm_memory(const WakaVm*);

/* Direct bytecode / validated container execution (W0/W1 baseline). */
int waka_vm_run(WakaVm*, const void* trusted_bytecode, size_t, char* error, size_t);
/* Preferred container entry: validate before loading trusted toolchain bytes.
 * Negative status is -container_status; positive status is a Luau error. */
int waka_vm_run_container(WakaVm*, const void*, size_t, const WakaContainerPolicy*, char* error, size_t);

/* W3 module loading, bindings, fixed-step scheduler, and lifecycle hooks. */
int waka_vm_register_bindings(WakaVm*, const struct WakaBindFnDesc* descs, size_t count, const struct WakaBindContext* ctx);
int waka_vm_set_binding_records(WakaVm*, const struct WakaBindRecordDesc*, size_t record_count,
                                const struct WakaBindRecordArg*, size_t argument_count);
int waka_vm_load_module(WakaVm*, const char* name, const void* trusted_bytecode, size_t size, char* error, size_t error_size);
int waka_vm_load_container(WakaVm*, const char* name, const void* data, size_t size, const WakaContainerPolicy* policy, char* error, size_t error_size);

/* Spawn a module entry (or module table method, e.g. on_spawn) as a fiber owned by `owner`.
 * If `fn_name` is NULL, calls the module's returned function directly. Returns 0 on failure. */
WakaFiberId waka_vm_spawn(WakaVm*, WakaOwnerId owner, const char* module_name, const char* fn_name, char* error, size_t error_size);
/* Cancel all fibers owned by `owner` (executing defers and cancelling waits), then invoke
 * optional non-suspending `on_despawn_fn` if non-NULL. */
int waka_vm_despawn(WakaVm*, WakaOwnerId owner, const char* module_name, const char* on_despawn_fn, char* error, size_t error_size);
/* Cooperatively cancel a single fiber and all fibers it owns. */
int waka_vm_cancel_fiber(WakaVm*, WakaFiberId id);
/* Register an optional non-suspending on_fixed(dt) hook owned by `owner`. */
int waka_vm_register_fixed(WakaVm*, WakaOwnerId owner, const char* module_name, const char* on_fixed_fn);

/* Post a named simulation event; wakes fibers awaiting that event on the next step. */
int waka_vm_post_event(WakaVm*, const char* event_name);
int waka_vm_post_event_target(WakaVm*, const char* event_name, uint64_t target);
/* Execute one deterministic fixed-step scheduler tick at host.ticks(host.user).
 * Returns 0 on clean step, nonzero if a fiber/hook reported an unhandled error. */
int waka_vm_step(WakaVm*, char* error, size_t error_size);

/* Fiber introspection for E4 inspector and tests (ordered by created_seq). */
size_t waka_vm_fiber_count(const WakaVm*);
size_t waka_vm_fiber_inspect(const WakaVm*, WakaFiberInfo* out_infos, size_t capacity);
int waka_vm_get_fiber_info(const WakaVm*, WakaFiberId id, WakaFiberInfo* out_info);

/* Read-only module field helpers for headless parity tests and checkpoints. */
int waka_vm_module_get_number(WakaVm*, const char* module_name, const char* field, double* out_val);
int waka_vm_module_get_string(WakaVm*, const char* module_name, const char* field, char* out_buf, size_t buf_size);

/* W4 engine-owned component pool & instance lifecycle (DR-W-0006).
 * Component fields are stored in the engine-owned WakaComponentPool and accessed from
 * Luau via tagged userdata proxies (__index / __newindex) backed by pool storage. */
struct WakaComponentPool* waka_vm_pool(WakaVm*);
/* W6 transaction introspection (see include/waka/transaction.h for the core API). */
struct WakaTx* waka_vm_tx(WakaVm*);
size_t waka_vm_tx_depth(const WakaVm*);

/* W7.3 Tier A snapshots (SEED §9). Snapshot captures committed component/var
 * state (the W4 pool image) plus the host tick; it requires a tick boundary
 * (empty undo log/deferred queue). Restore reinstates the pool image and resets
 * transient script state (fibers cancelled with defer, groups/events/transaction
 * cleared); modules, bindings and fixed hooks persist so the host can re-simulate
 * forward deterministically. Fibers are not serialized (Tier B is out of contract).
 * Buffers are host-allocated; release with waka_vm_free_buffer. */
int waka_vm_snapshot(WakaVm*, unsigned char** out_bytes, size_t* out_size);
int waka_vm_restore(WakaVm*, const void* bytes, size_t size);
void waka_vm_free_buffer(WakaVm*, void* buf, size_t size);
uint64_t waka_vm_snapshot_tick(const void* bytes, size_t size);

/* W7.1/W7.2 hot reload (SEED §10). Reloads a module from a new container at a tick
 * boundary: migrates the component schema (field add/remove/type-change via
 * @migrate), cancels running fibers of changed functions (their defer runs), loads
 * the new code, and restarts lifecycle via on_reload (or on_spawn). Rejection
 * (drift, or a type change without @migrate) keeps the old code running. */
typedef struct WakaReloadReport {
    uint32_t abi_version, struct_size;
    int rejected; /* 0 accepted, 1 rejected */
    size_t cancelled_fibers;
    size_t restarted_owners;
    size_t added_fields, removed_fields, migrated_fields, affected_instances;
    char message[256];
} WakaReloadReport;
int waka_vm_reload(WakaVm*, const char* module_name, const void* new_container, size_t new_size,
    const WakaContainerPolicy*, WakaReloadReport* report, char* error, size_t error_size);
int waka_vm_attach_component(WakaVm*, const char* schema_name, WakaOwnerId owner, uint64_t guid_lo, uint64_t guid_hi);
int waka_vm_detach_component(WakaVm*, const char* schema_name, WakaOwnerId owner);
WakaFiberId waka_vm_spawn_component(WakaVm*, WakaOwnerId owner, const char* module_name, const char* schema_name, const char* fn_name, char* error, size_t error_size);
int waka_vm_call_component(WakaVm*, WakaOwnerId owner, const char* module_name, const char* schema_name, const char* fn_name, char* error, size_t error_size);
int waka_vm_register_component_fixed(WakaVm*, WakaOwnerId owner, const char* module_name, const char* schema_name, const char* on_fixed_fn);

/* W8.4 profiling & budget counters (SEED §12, consumed by E4 fiber view and Pulse). */
typedef struct WakaVmStats {
    uint32_t abi_version, struct_size;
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
} WakaVmStats;
int waka_vm_get_stats(const WakaVm*, WakaVmStats* out_stats);

/* W8.2 / W8.3 runtime debug hooks (pure C11, zero overhead when detached).
 * Powers the M36 / Ω14 DAP-compatible debug protocol (breakpoints, conditional
 * breakpoints, step in/over/out, fiber-aware stacks, locals, watches, eval). */
typedef enum WakaDebugEventKind {
    WAKA_DBG_EVENT_BREAKPOINT = 1,
    WAKA_DBG_EVENT_STEP = 2,
    WAKA_DBG_EVENT_PAUSE = 3
} WakaDebugEventKind;

typedef enum WakaDebugAction {
    WAKA_DBG_CONTINUE = 0,
    WAKA_DBG_STEP_IN = 1,
    WAKA_DBG_STEP_OVER = 2,
    WAKA_DBG_STEP_OUT = 3
} WakaDebugAction;

typedef struct WakaDebugFrame {
    int level;
    char function_name[64];
    char source_path[128];
    int line;
    int generated_line;
} WakaDebugFrame;

typedef struct WakaDebugVar {
    char name[64];
    char type[24];
    char value[128];
} WakaDebugVar;

typedef struct WakaDebugStopInfo {
    WakaDebugEventKind kind;
    uint32_t breakpoint_id;
    WakaFiberId fiber_id;
    WakaOwnerId owner;
    char source_path[128];
    int line;
    char function_name[64];
} WakaDebugStopInfo;

typedef WakaDebugAction (*WakaDebugHandlerFn)(WakaVm* vm, const WakaDebugStopInfo* stop, void* user);

int waka_vm_debug_attach(WakaVm*, WakaDebugHandlerFn handler, void* user);
void waka_vm_debug_detach(WakaVm*);
uint32_t waka_vm_debug_add_breakpoint(WakaVm*, const char* source_path, int line, const char* condition);
int waka_vm_debug_remove_breakpoint(WakaVm*, uint32_t bp_id);
void waka_vm_debug_clear_breakpoints(WakaVm*);
int waka_vm_debug_pause(WakaVm*);
int waka_vm_debug_source_map(const WakaVm*, const char* module_name, int generated_line, char* out_path, size_t path_cap, int* out_line);
size_t waka_vm_debug_stack(WakaVm*, WakaFiberId fiber_id, WakaDebugFrame* out_frames, size_t capacity);
size_t waka_vm_debug_locals(WakaVm*, WakaFiberId fiber_id, int frame_level, WakaDebugVar* out_vars, size_t capacity);
int waka_vm_debug_eval(WakaVm*, WakaFiberId fiber_id, int frame_level, const char* expr, char* out_val, size_t val_cap);

/* ---------- U0: Deterministic package shims & lazy module loader ---------- */

/* Installs strictly sandboxed, deterministic shims for pure-Luau packages
 * (tick-clock os.clock, safe debug.info/traceback/profile*, deterministic task.*,
 * warn, and read-only _G feature flags). Never restores real OS/IO/debug/_G globals. */
int waka_vm_install_package_shims(WakaVm*);

/* Flushes all ready deterministic package tasks (task.defer / task.delay whose
 * wake tick <= current tick) at the current commit boundary. Returns 0 on success. */
int waka_vm_flush_package_tasks(WakaVm*, char* error, size_t error_size);

/* Registers an @alias -> canonical module path mapping for runtime require(). */
int waka_vm_add_module_alias(WakaVm*, const char* alias, const char* target_path);

/* Validates and registers a SAGEWAK1 package container for lazy on-demand require().
 * Does not execute module top-level code until first require(). Returns 0 on success. */
int waka_vm_register_module_container(WakaVm*, const char* module_name,
                                      const void* data, size_t size,
                                      const WakaContainerPolicy* policy,
                                      char* error, size_t error_size);

#ifdef __cplusplus
}
#endif
#endif
