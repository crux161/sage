/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/waka.h"
#include "waka/bind_rt.h"
#include "waka/component.h"
#include "waka/transaction.h"
#include "waka/pack.h"
#include "lua.h"
#include "lualib.h"
#include <math.h>
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Unique sentinel addresses for cooperative cancellation and fail(). */
static int waka_cancel_tag = 0;
static int waka_fail_tag = 0;

typedef struct WakaDeferItem {
    int fn_ref;
    int args_ref; /* table { n = argc, [1..argc] } or LUA_NOREF */
} WakaDeferItem;

typedef struct WakaScopeFrame {
    uint64_t id;
    WakaDeferItem* items;
    size_t count, cap;
} WakaScopeFrame;

typedef struct WakaScopeStack {
    WakaScopeFrame* frames;
    size_t count, cap;
    size_t* marks;
    size_t mark_count, mark_cap;
    uint64_t next_scope_id;
} WakaScopeStack;

typedef enum WakaGroupKind {
    WAKA_GROUP_SYNC = 1,
    WAKA_GROUP_RACE = 2,
    WAKA_GROUP_RUSH = 3
} WakaGroupKind;

typedef struct WakaGroup {
    uint64_t id;
    WakaGroupKind kind;
    WakaFiberId parent_id;
    uint32_t arm_count;
    uint32_t remaining;
    uint32_t winner_index;
    int won;
    int failed;
    int parent_notified;
    int* arm_result_refs; /* length arm_count */
    char error[128];
} WakaGroup;

typedef struct WakaFiber {
    WakaFiberId id;
    WakaOwnerId owner;
    WakaFiberId parent_id;
    uint64_t group_id;
    uint32_t arm_index;
    int detached;
    int started;
    int initial_nargs;
    WakaFiberState state;
    uint64_t wake_tick;
    WakaWait wait_handle;
    uint64_t wait_group_id;
    char wait_event[64];
    int has_event_result;
    uint64_t event_result;
    char error[128];
    uint32_t instructions_used;
    uint32_t budget_remaining;
    lua_State* L;
    int thread_ref;
    WakaScopeStack scopes;
    char module_name[64]; /* W7: spawn source module (for hot-reload change detection) */
    char fn_name[64];     /* W7: spawn source function leaf name */
} WakaFiber;

/* W7: per-module hot-reload metadata (function body fingerprints from FNHS). */
typedef struct WakaFnHash {
    char name[96];
    unsigned char hash[32];
} WakaFnHash;

typedef struct WakaModuleInfo {
    char name[64];
    char schema_name[64];
    char source_path[128]; /* W8.2: original source path from DBUG chunk */
    WakaFnHash* fns;
    size_t fn_count, fn_cap;
} WakaModuleInfo;

typedef struct WakaBreakpoint {
    uint32_t id;
    char source_path[128];
    int line;
    char condition[128];
} WakaBreakpoint;

static WakaModuleInfo* module_info_get(WakaVm* vm, const char* name);
static void module_info_free(WakaVm* vm, WakaModuleInfo* mi);
static int parse_fnhs(WakaVm* vm, WakaModuleInfo* mi, const char* json, size_t len);
static void first_schema_name(const char* schm, size_t len, char* out, size_t cap);
static const unsigned char* find_chunk_payload(const void* data, size_t size, const char tag[4], size_t* out_len);

typedef struct WakaFixedHook {
    WakaOwnerId owner;
    uint64_t seq;
    char module_name[64];
    char schema_name[64];
    char fn_name[64];
} WakaFixedHook;

typedef struct WakaEventItem {
    char name[64];
    uint64_t target;
} WakaEventItem;

typedef struct WakaBoundEntry {
    WakaBindFnDesc desc;
    WakaBindContext ctx;
} WakaBoundEntry;

typedef struct WakaLazyModule {
    char name[192];
    unsigned char* bytecode;
    size_t bytecode_size;
    int loading;
} WakaLazyModule;

typedef struct WakaModuleAlias {
    char alias[128];
    char target[192];
} WakaModuleAlias;

typedef struct WakaPkgTask {
    uint64_t id;
    uint64_t wake_tick;
    int fn_ref;
    int args_ref;
    int cancelled;
} WakaPkgTask;

struct WakaVm {
    WakaHostOps host;
    WakaVmConfig config;
    lua_State* state;
    size_t used, cap;
    int modules_ref;
    int components_ref;

    WakaScopeStack main_scopes;
    WakaFiber* active_fiber;
    int active_budget_enforced;
    uint32_t main_budget_remaining;

    WakaFiber** fibers;
    size_t fiber_count, fiber_cap;
    uint64_t next_fiber_id;

    WakaGroup** groups;
    size_t group_count, group_cap;
    uint64_t next_group_id;

    WakaFixedHook* fixed_hooks;
    size_t fixed_count, fixed_cap;
    uint64_t next_fixed_seq;

    WakaEventItem* events;
    size_t event_count, event_cap;

    WakaBoundEntry* bindings;
    const WakaBindRecordDesc* binding_records;
    size_t binding_record_count;
    const WakaBindRecordArg* binding_record_args;
    size_t binding_record_arg_count;
    size_t binding_count, binding_cap;

    WakaComponentPool* pool;
    WakaTx* tx;

    struct WakaLoggedContainer** containers;
    size_t container_count, container_cap;
    uint64_t next_container_id;

    WakaModuleInfo* modules;
    size_t module_count, module_cap;

    const char* reload_module; /* W7: active reload context for the migrate callback */
    const char* reload_schema;

    /* W8.4: profiling & instruction budget counters. */
    uint64_t stat_total_steps;
    uint64_t stat_total_instructions;
    uint32_t stat_last_step_instructions;
    uint32_t stat_cur_step_instructions;
    uint64_t stat_native_calls;
    uint64_t stat_rollbacks;
    uint64_t stat_reloads;
    size_t stat_peak_fibers;

    /* W8.3: runtime debugger state (zero overhead when dbg_handler == NULL). */
    WakaDebugHandlerFn dbg_handler;
    void* dbg_user;
    WakaBreakpoint* dbg_bps;
    size_t dbg_bp_count, dbg_bp_cap;
    uint32_t dbg_next_bp_id;
    WakaDebugAction dbg_action;
    int dbg_pause_requested;
    int dbg_step_target_depth;
    lua_State* dbg_step_L;
    lua_State* dbg_last_L;
    int dbg_last_line;
    int dbg_last_depth;
    int dbg_in_handler;

    /* U0: Lazy package modules, @aliases, and deterministic task queue. */
    WakaLazyModule* lazy_modules;
    size_t lazy_count, lazy_cap;
    WakaModuleAlias* aliases;
    size_t alias_count, alias_cap;
    WakaPkgTask* pkg_tasks;
    size_t pkg_task_count, pkg_task_cap;
    uint64_t next_pkg_task_id;
    uint64_t stat_pkg_warns;
    int pkg_shims_installed;
};

/* ---------- W6 transaction ops (application-specific undo/commit actions) ---------- */

static void tx_op_undo_field(void* user, WakaSchemaId schema, WakaOwnerId owner, uint32_t field, const unsigned char* old_bytes, int present) {
    WakaVm* vm = (WakaVm*)user;
    if (vm->pool) (void)waka_pool_restore_field(vm->pool, schema, owner, field, old_bytes, present);
}

static void tx_op_undo_native(void* user, size_t binding_index, uint64_t undo_token) {
    WakaVm* vm = (WakaVm*)user;
    if (binding_index >= vm->binding_count) return;
    WakaBoundEntry* entry = &vm->bindings[binding_index];
    if (entry->desc.undo) (void)entry->desc.undo(entry->ctx.host, undo_token);
}

static void tx_op_destroy_spawn(void* user, WakaSchemaId schema, WakaOwnerId owner) {
    WakaVm* vm = (WakaVm*)user;
    if (vm->pool) (void)waka_pool_detach(vm->pool, schema, owner);
}

static void tx_op_apply_despawn(void* user, WakaSchemaId schema, WakaOwnerId owner) {
    WakaVm* vm = (WakaVm*)user;
    if (vm->pool) (void)waka_pool_detach(vm->pool, schema, owner);
}

static void tx_op_drop_ref(void* user, int64_t ref) {
    WakaVm* vm = (WakaVm*)user;
    if (vm->state && ref != LUA_NOREF) lua_unref(vm->state, (int)ref);
}

/* Marshals argc Luau values at stack positions base..base+argc-1 into WakaBindValue. */
static int marshal_bound_args(lua_State* L, int base, int argc, WakaBindValue* args);
static void tx_op_run_deferred(void* user, size_t binding_index, int64_t args_ref);

/* ---------- Host-backed allocator accounting ---------- */

static void* waka_rt_alloc(WakaVm* vm, size_t size) {
    if (!size) return NULL;
    if (size > vm->cap - vm->used) return NULL;
    void* p = vm->host.alloc(size, vm->host.user);
    if (p) vm->used += size;
    return p;
}

static void* waka_rt_realloc(WakaVm* vm, void* p, size_t old_size, size_t new_size) {
    if (!p) old_size = 0;
    if (!new_size) {
        if (p) { vm->host.free(p, vm->host.user); vm->used -= old_size; }
        return NULL;
    }
    if (new_size > vm->cap - (vm->used - old_size)) return NULL;
    void* next = p ? vm->host.realloc(p, new_size, vm->host.user)
                   : vm->host.alloc(new_size, vm->host.user);
    if (next) vm->used = vm->used - old_size + new_size;
    return next;
}

static void waka_rt_free(WakaVm* vm, void* p, size_t old_size) {
    if (p) { vm->host.free(p, vm->host.user); vm->used -= old_size; }
}

static void* vm_lua_alloc(void* ud, void* p, size_t old, size_t size) {
    return waka_rt_realloc((WakaVm*)ud, p, p ? old : 0, size);
}

static uint64_t vm_now_tick(const WakaVm* vm) {
    return (vm && vm->host.ticks) ? vm->host.ticks(vm->host.user) : 0u;
}

static void vm_profile(const WakaVm* vm, const char* zone, int begin) {
    if (vm && vm->host.trace && vm->host.trace->profile)
        vm->host.trace->profile(vm->host.user, zone, begin);
}

static WakaVm* vm_from_L(lua_State* L) {
    return (WakaVm*)lua_callbacks(L)->userdata;
}

static WakaScopeStack* active_scopes(WakaVm* vm) {
    return vm->active_fiber ? &vm->active_fiber->scopes : &vm->main_scopes;
}

/* ---------- Interrupt-based instruction budget ---------- */

static void waka_vm_interrupt(lua_State* L, int gc) {
    if (gc >= 0) return;
    WakaVm* vm = vm_from_L(L);
    if (!vm || !vm->active_budget_enforced) return;
    if (vm->active_fiber) {
        vm->active_fiber->instructions_used++;
        if (vm->active_fiber->budget_remaining == 0u)
            luaL_error(L, "Waka fiber instruction budget exceeded");
        vm->active_fiber->budget_remaining--;
    } else {
        if (vm->main_budget_remaining == 0u)
            luaL_error(L, "Waka script instruction budget exceeded");
        vm->main_budget_remaining--;
    }
}

/* ---------- Per-fiber / main-thread defer scope stack ---------- */

static void scope_frame_clear(WakaVm* vm, lua_State* L, WakaScopeFrame* f) {
    if (L) {
        for (size_t i = 0; i < f->count; ++i) {
            if (f->items[i].fn_ref != LUA_NOREF) lua_unref(L, f->items[i].fn_ref);
            if (f->items[i].args_ref != LUA_NOREF) lua_unref(L, f->items[i].args_ref);
        }
    }
    waka_rt_free(vm, f->items, f->cap * sizeof(WakaDeferItem));
    f->items = NULL; f->count = 0; f->cap = 0;
}

static void scope_stack_destroy(WakaVm* vm, lua_State* L, WakaScopeStack* st) {
    for (size_t i = 0; i < st->count; ++i) scope_frame_clear(vm, L, &st->frames[i]);
    waka_rt_free(vm, st->frames, st->cap * sizeof(WakaScopeFrame));
    waka_rt_free(vm, st->marks, st->mark_cap * sizeof(size_t));
    memset(st, 0, sizeof(*st));
}

static void scope_run_frame(WakaVm* vm, lua_State* L, WakaScopeFrame* frame) {
    /* Copy items out so re-entrant defer inside defer is safe. */
    WakaDeferItem* items = frame->items;
    size_t count = frame->count;
    size_t cap = frame->cap;
    frame->items = NULL; frame->count = 0; frame->cap = 0;
    for (size_t i = count; i-- > 0;) {
        int fn_ref = items[i].fn_ref;
        int args_ref = items[i].args_ref;
        lua_getref(L, fn_ref);
        int nargs = 0;
        if (args_ref != LUA_NOREF) {
            lua_getref(L, args_ref);
            lua_getfield(L, -1, "n");
            nargs = (int)lua_tointeger(L, -1);
            lua_pop(L, 1);
            int tbl = lua_gettop(L);
            for (int k = 1; k <= nargs; ++k) lua_rawgeti(L, tbl, k);
            lua_remove(L, tbl);
        }
        lua_unref(L, fn_ref);
        if (args_ref != LUA_NOREF) lua_unref(L, args_ref);
        /* Run deferred cleanup; ignore secondary errors only if unwinding? Propagate on normal exit. */
        int status = lua_pcall(L, nargs, 0, 0);
        if (status != 0) lua_pop(L, 1);
    }
    waka_rt_free(vm, items, cap * sizeof(WakaDeferItem));
}

static void scope_unwind_to(WakaVm* vm, lua_State* L, WakaScopeStack* st, size_t target) {
    while (st->count > target) {
        WakaScopeFrame frame = st->frames[--st->count];
        scope_run_frame(vm, L, &frame);
    }
}

static int waka_lua_scope_enter(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaScopeStack* st = active_scopes(vm);
    if (st->count == st->cap) {
        size_t ncap = st->cap ? st->cap * 2u : 4u;
        WakaScopeFrame* nf = (WakaScopeFrame*)waka_rt_realloc(vm, st->frames, st->cap * sizeof(WakaScopeFrame), ncap * sizeof(WakaScopeFrame));
        if (!nf) luaL_error(L, "Out of memory entering defer scope");
        st->frames = nf; st->cap = ncap;
    }
    uint64_t id = ++st->next_scope_id;
    WakaScopeFrame* f = &st->frames[st->count++];
    memset(f, 0, sizeof(*f));
    f->id = id;
    lua_pushnumber(L, (double)id);
    return 1;
}

static int waka_lua_defer(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaScopeStack* st = active_scopes(vm);
    int top = lua_gettop(L);
    if (top < 2 || !lua_isfunction(L, 2)) luaL_error(L, "__waka_defer expects (scope, fn, ...)");
    uint64_t id = (uint64_t)lua_tonumber(L, 1);
    WakaScopeFrame* target = NULL;
    for (size_t i = st->count; i-- > 0;) {
        if (st->frames[i].id == id) { target = &st->frames[i]; break; }
    }
    if (!target) luaL_error(L, "Invalid defer scope token");
    if (target->count == target->cap) {
        size_t ncap = target->cap ? target->cap * 2u : 4u;
        WakaDeferItem* ni = (WakaDeferItem*)waka_rt_realloc(vm, target->items, target->cap * sizeof(WakaDeferItem), ncap * sizeof(WakaDeferItem));
        if (!ni) luaL_error(L, "Out of memory registering defer");
        target->items = ni; target->cap = ncap;
    }
    int fn_ref = lua_ref(L, 2);
    int args_ref = LUA_NOREF;
    if (top > 2) {
        int nargs = top - 2;
        lua_createtable(L, nargs, 1);
        int tbl = lua_gettop(L);
        lua_pushinteger(L, nargs);
        lua_setfield(L, tbl, "n");
        for (int k = 1; k <= nargs; ++k) {
            lua_pushvalue(L, 2 + k);
            lua_rawseti(L, tbl, k);
        }
        args_ref = lua_ref(L, tbl);
        lua_pop(L, 1);
    }
    target->items[target->count].fn_ref = fn_ref;
    target->items[target->count].args_ref = args_ref;
    target->count++;
    return 0;
}

static int waka_lua_scope_exit(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaScopeStack* st = active_scopes(vm);
    int top = lua_gettop(L);
    if (top < 1) luaL_error(L, "__waka_scope_exit expects scope token");
    uint64_t id = (uint64_t)lua_tonumber(L, 1);
    if (st->count == 0 || st->frames[st->count - 1].id != id)
        luaL_error(L, "Mismatched defer scope exit");
    WakaScopeFrame frame = st->frames[--st->count];
    scope_run_frame(vm, L, &frame);
    return top - 1;
}

static int waka_lua_scope_run_cont(lua_State* L, int status) {
    WakaVm* vm = vm_from_L(L);
    WakaScopeStack* st = active_scopes(vm);
    size_t mark = st->mark_count ? st->marks[--st->mark_count] : 0u;
    if (status == 0) {
        int nres = lua_gettop(L);
        scope_unwind_to(vm, L, st, mark);
        return nres;
    }
    int err_ref = lua_ref(L, -1);
    lua_pop(L, 1);
    scope_unwind_to(vm, L, st, mark);
    lua_getref(L, err_ref);
    lua_unref(L, err_ref);
    lua_error(L);
    return 0;
}

static int waka_lua_scope_run(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaScopeStack* st = active_scopes(vm);
    if (st->mark_count == st->mark_cap) {
        size_t ncap = st->mark_cap ? st->mark_cap * 2u : 4u;
        size_t* nm = (size_t*)waka_rt_realloc(vm, st->marks, st->mark_cap * sizeof(size_t), ncap * sizeof(size_t));
        if (!nm) luaL_error(L, "Out of memory in scope run");
        st->marks = nm; st->mark_cap = ncap;
    }
    st->marks[st->mark_count++] = st->count;
    return lua_pcallyieldable(L, lua_gettop(L) - 1, LUA_MULTRET, 0);
}

/* ---------- Basic try/fail and component/field intrinsics ---------- */

static int waka_lua_fail(lua_State* L) {
    lua_pushlightuserdata(L, &waka_fail_tag);
    lua_error(L);
    return 0;
}

static int waka_lua_try(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    int orig = lua_gettop(L);
    if (orig < 1 || !lua_isfunction(L, 1)) luaL_error(L, "__waka_try expects function");
    if (waka_tx_begin(vm->tx) != 0) luaL_error(L, "Out of memory opening transaction savepoint");
    lua_pushvalue(L, 1);
    for (int i = 2; i <= orig; ++i) lua_pushvalue(L, i);
    int status = lua_pcall(L, orig - 1, LUA_MULTRET, 0);
    if (status == 0) {
        waka_tx_commit(vm->tx);
        int nres = lua_gettop(L) - orig;
        lua_pushboolean(L, 1);
        lua_insert(L, orig + 1);
        return nres + 1;
    }
    vm->stat_rollbacks++;
    vm_profile(vm, "waka_rollback", 1);
    waka_tx_rollback(vm->tx);
    vm_profile(vm, "waka_rollback", 0);
    if (lua_islightuserdata(L, -1) && lua_touserdata(L, -1) == &waka_fail_tag) {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_error(L);
    return 0;
}

static int waka_lua_component(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    const char* name = lua_isstring(L, 2) ? lua_tostring(L, 2) : NULL;
    if (lua_istable(L, 1)) {
        int has_base = lua_istable(L, 3);
        if (has_base || (name && name[0])) {
            lua_createtable(L, 0, 2);
            if (has_base) {
                lua_pushvalue(L, 3);
                lua_setfield(L, -2, "__index");
            }
            if (name && name[0]) {
                lua_pushstring(L, name);
                lua_setfield(L, -2, "__waka_name");
            }
            lua_setmetatable(L, 1);
        }
        if (vm && vm->components_ref != LUA_NOREF && name && name[0]) {
            lua_getref(L, vm->components_ref);
            lua_pushvalue(L, 1);
            lua_setfield(L, -2, name);
            lua_pop(L, 1);
        }
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int push_component_table(lua_State* L, WakaVm* vm, const char* module_name, const char* schema_name) {
    if (!vm || vm->modules_ref == LUA_NOREF) return 0;
    lua_getref(L, vm->modules_ref);
    if (module_name && module_name[0]) {
        lua_getfield(L, -1, module_name);
        if (lua_istable(L, -1)) {
            if (schema_name && schema_name[0]) {
                /* Multi-component module returning { Enemy = Enemy, Guard = Guard, ... }. */
                lua_getfield(L, -1, schema_name);
                if (lua_istable(L, -1)) {
                    lua_remove(L, -2);
                    lua_remove(L, -2);
                    return 1;
                }
                lua_pop(L, 1);
            }
            /* Single-component module (`return Guard`) or helper module (`Probe`). */
            lua_remove(L, -2);
            return 1;
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    if (schema_name && schema_name[0] && vm->components_ref != LUA_NOREF) {
        lua_getref(L, vm->components_ref);
        lua_getfield(L, -1, schema_name);
        if (lua_istable(L, -1)) {
            lua_remove(L, -2);
            return 1;
        }
        lua_pop(L, 2);
    }
    return 0;
}

static int waka_lua_field(lua_State* L) {
    lua_pushvalue(L, 1);
    return 1;
}

/* ---------- Engine-backed component userdata proxy (W4.3 / DR-W-0006) ---------- */

#define WAKA_COMP_UD_TAG 1

typedef struct WakaCompProxy {
    WakaVm* vm;
    WakaSchemaId schema_id;
    WakaOwnerId owner;
    char module_name[64];
} WakaCompProxy;

static void push_comp_proxy(lua_State* L, WakaVm* vm, WakaSchemaId schema_id, WakaOwnerId owner, const char* module_name) {
    WakaCompProxy* p = (WakaCompProxy*)lua_newuserdatataggedwithmetatable(L, sizeof(WakaCompProxy), WAKA_COMP_UD_TAG);
    p->vm = vm;
    p->schema_id = schema_id;
    p->owner = owner;
    snprintf(p->module_name, sizeof(p->module_name), "%s", module_name ? module_name : "");
}

static uint32_t vec_field_count(WakaSchemaFieldType t) {
    switch (t) {
    case WAKA_FIELD_VEC2: return 2u;
    case WAKA_FIELD_VEC3: case WAKA_FIELD_COLOR_RGB: return 3u;
    case WAKA_FIELD_VEC4: case WAKA_FIELD_QUAT: case WAKA_FIELD_COLOR_RGBA: return 4u;
    default: return 0u;
    }
}

static int read_table_float(lua_State* L, int idx, const char* k1, const char* k2, int arr_idx, float* out) {
    lua_getfield(L, idx, k1);
    if (lua_isnumber(L, -1)) { *out = (float)lua_tonumber(L, -1); lua_pop(L, 1); return 1; }
    lua_pop(L, 1);
    if (k2) {
        lua_getfield(L, idx, k2);
        if (lua_isnumber(L, -1)) { *out = (float)lua_tonumber(L, -1); lua_pop(L, 1); return 1; }
        lua_pop(L, 1);
    }
    lua_rawgeti(L, idx, arr_idx);
    if (lua_isnumber(L, -1)) { *out = (float)lua_tonumber(L, -1); lua_pop(L, 1); return 1; }
    lua_pop(L, 1);
    return 0;
}

static int waka_comp_index(lua_State* L) {
    WakaCompProxy* p = (WakaCompProxy*)lua_touserdatatagged(L, 1, WAKA_COMP_UD_TAG);
    const char* key = lua_tostring(L, 2);
    if (!p || !p->vm || !p->vm->pool || !key) return 0;
    if (strcmp(key, "entity") == 0) {
        lua_pushnumber(L, (double)p->owner);
        return 1;
    }
    WakaComponentPool* pool = p->vm->pool;
    const WakaComponentSchema* sc = waka_pool_get_schema(pool, p->schema_id);
    if (!sc) return 0;

    int fi = waka_pool_find_field(sc, key);
    if (fi < 0) {
        /* Method or constant lookup falls through to the component table (and its __index base chain). */
        if (push_component_table(L, p->vm, p->module_name, sc->name)) {
            lua_getfield(L, -1, key);
            lua_remove(L, -2);
            return 1;
        }
        return 0;
    }

    const WakaComponentFieldDesc* f = &sc->fields[fi];
    int present = 0;
    int rc = 1;
    switch (f->type) {
    case WAKA_FIELD_F64: {
        double v = 0.0;
        rc = waka_pool_get_f64(pool, p->schema_id, p->owner, (uint32_t)fi, &v, &present);
        if (rc == 0) {
            if (!present) lua_pushnil(L); else lua_pushnumber(L, v);
            return 1;
        }
        break;
    }
    case WAKA_FIELD_BOOL: {
        int b = 0;
        rc = waka_pool_get_bool(pool, p->schema_id, p->owner, (uint32_t)fi, &b, &present);
        if (rc == 0) {
            if (!present) lua_pushnil(L); else lua_pushboolean(L, b);
            return 1;
        }
        break;
    }
    case WAKA_FIELD_U32:
    case WAKA_FIELD_FLAGS_U32: {
        uint32_t u = 0u;
        rc = waka_pool_get_u32(pool, p->schema_id, p->owner, (uint32_t)fi, &u, &present);
        if (rc == 0) {
            if (!present) lua_pushnil(L); else lua_pushnumber(L, (double)u);
            return 1;
        }
        break;
    }
    case WAKA_FIELD_ENUM_U32: {
        uint32_t u = 0u;
        rc = waka_pool_get_u32(pool, p->schema_id, p->owner, (uint32_t)fi, &u, &present);
        if (rc == 0) {
            if (!present) lua_pushnil(L);
            else if (u < f->enum_count) lua_pushstring(L, f->enum_choices[u]);
            else lua_pushnumber(L, (double)u);
            return 1;
        }
        break;
    }
    case WAKA_FIELD_STR: {
        const char* s = NULL;
        rc = waka_pool_get_str(pool, p->schema_id, p->owner, (uint32_t)fi, &s, &present);
        if (rc == 0) {
            if (!present || !s) lua_pushnil(L); else lua_pushstring(L, s);
            return 1;
        }
        break;
    }
    case WAKA_FIELD_GUID: {
        WakaGuid g = {0u, 0u};
        rc = waka_pool_get_guid(pool, p->schema_id, p->owner, (uint32_t)fi, &g, &present);
        if (rc == 0) {
            if (!present) { lua_pushnil(L); return 1; }
            uint64_t ent = waka_pool_resolve_entity_field(pool, p->schema_id, p->owner, (uint32_t)fi);
            char ghex[40];
            snprintf(ghex, sizeof(ghex), "%016llx-%016llx", (unsigned long long)g.hi, (unsigned long long)g.lo);
            lua_createtable(L, 0, 4);
            lua_pushnumber(L, (double)ent); lua_setfield(L, -2, "id");
            lua_pushstring(L, ghex); lua_setfield(L, -2, "guid");
            lua_pushnumber(L, (double)g.lo); lua_setfield(L, -2, "guid_lo");
            lua_pushnumber(L, (double)g.hi); lua_setfield(L, -2, "guid_hi");
            return 1;
        }
        break;
    }
    case WAKA_FIELD_ASSET_REF: {
        WakaGuid g = {0u, 0u};
        rc = waka_pool_get_guid(pool, p->schema_id, p->owner, (uint32_t)fi, &g, &present);
        if (rc == 0) {
            if (!present) { lua_pushnil(L); return 1; }
            char ghex[40];
            snprintf(ghex, sizeof(ghex), "%016llx-%016llx", (unsigned long long)g.hi, (unsigned long long)g.lo);
            lua_createtable(L, 0, 3);
            lua_pushstring(L, ghex); lua_setfield(L, -2, "guid");
            lua_pushnumber(L, (double)g.lo); lua_setfield(L, -2, "guid_lo");
            lua_pushnumber(L, (double)g.hi); lua_setfield(L, -2, "guid_hi");
            return 1;
        }
        break;
    }
    case WAKA_FIELD_VEC2:
    case WAKA_FIELD_VEC3:
    case WAKA_FIELD_VEC4:
    case WAKA_FIELD_QUAT:
    case WAKA_FIELD_COLOR_RGB:
    case WAKA_FIELD_COLOR_RGBA: {
        uint32_t n = vec_field_count(f->type);
        float vals[4] = {0, 0, 0, 0};
        rc = waka_pool_get_f32n(pool, p->schema_id, p->owner, (uint32_t)fi, vals, n, &present);
        if (rc == 0) {
            if (!present) { lua_pushnil(L); return 1; }
            int is_color = (f->type == WAKA_FIELD_COLOR_RGB || f->type == WAKA_FIELD_COLOR_RGBA);
            static const char* const xyzw[4] = {"x", "y", "z", "w"};
            static const char* const rgba[4] = {"r", "g", "b", "a"};
            lua_createtable(L, (int)n, (int)n);
            for (uint32_t i = 0; i < n; ++i) {
                lua_pushnumber(L, (double)vals[i]);
                lua_setfield(L, -2, is_color ? rgba[i] : xyzw[i]);
            }
            return 1;
        }
        break;
    }
    default:
        lua_pushnil(L);
        return 1;
    }
    if (!waka_pool_has_instance(pool, p->schema_id, p->owner))
        luaL_error(L, "Component '%s' instance has been detached", sc->name);
    lua_pushnil(L);
    return 1;
}

static int waka_comp_newindex(lua_State* L) {
    WakaCompProxy* p = (WakaCompProxy*)lua_touserdatatagged(L, 1, WAKA_COMP_UD_TAG);
    const char* key = lua_tostring(L, 2);
    if (!p || !p->vm || !p->vm->pool || !key) luaL_error(L, "Invalid component proxy write");
    if (strcmp(key, "entity") == 0) luaL_error(L, "Cannot write read-only property 'entity'");
    WakaComponentPool* pool = p->vm->pool;
    const WakaComponentSchema* sc = waka_pool_get_schema(pool, p->schema_id);
    if (!sc) luaL_error(L, "Unknown component schema");
    int fi = waka_pool_find_field(sc, key);
    if (fi < 0) luaL_error(L, "Unknown field '%s' on component '%s'", key, sc->name);

    const WakaComponentFieldDesc* f = &sc->fields[fi];
    int is_nil = lua_isnil(L, 3);
    /* W6: capture the old field value before applying the write so a failing
     * transaction can replay it. Only logged while a savepoint is open. */
    unsigned char old_bytes[16];
    int old_present = 0, have_old = 0;
    if (p->vm->tx && waka_tx_depth(p->vm->tx) > 0)
        have_old = (waka_pool_capture_field(pool, p->schema_id, p->owner, (uint32_t)fi, old_bytes, 16u, &old_present) == 0);
    int rc = 1;
    switch (f->type) {
    case WAKA_FIELD_F64:
        if (!is_nil && !lua_isnumber(L, 3)) luaL_error(L, "Field '%s.%s' expects number", sc->name, key);
        rc = waka_pool_set_f64(pool, p->schema_id, p->owner, (uint32_t)fi, is_nil ? 0.0 : lua_tonumber(L, 3), !is_nil, 1);
        break;
    case WAKA_FIELD_BOOL:
        if (!is_nil && !lua_isboolean(L, 3)) luaL_error(L, "Field '%s.%s' expects boolean", sc->name, key);
        rc = waka_pool_set_bool(pool, p->schema_id, p->owner, (uint32_t)fi, is_nil ? 0 : lua_toboolean(L, 3), !is_nil, 1);
        break;
    case WAKA_FIELD_U32:
    case WAKA_FIELD_FLAGS_U32:
        if (!is_nil && !lua_isnumber(L, 3)) luaL_error(L, "Field '%s.%s' expects integer", sc->name, key);
        rc = waka_pool_set_u32(pool, p->schema_id, p->owner, (uint32_t)fi, is_nil ? 0u : (uint32_t)lua_tonumber(L, 3), !is_nil, 1);
        break;
    case WAKA_FIELD_ENUM_U32: {
        uint32_t ord = 0u;
        if (!is_nil) {
            if (lua_isstring(L, 3)) {
                const char* s = lua_tostring(L, 3);
                int found = 0;
                for (uint32_t k = 0; k < f->enum_count; ++k) {
                    if (strcmp(f->enum_choices[k], s) == 0) { ord = k; found = 1; break; }
                }
                if (!found) luaL_error(L, "Invalid enum value '%s' for '%s.%s'", s, sc->name, key);
            } else if (lua_isnumber(L, 3)) {
                ord = (uint32_t)lua_tonumber(L, 3);
            } else {
                luaL_error(L, "Field '%s.%s' expects enum string or ordinal", sc->name, key);
            }
        }
        rc = waka_pool_set_u32(pool, p->schema_id, p->owner, (uint32_t)fi, ord, !is_nil, 1);
        break;
    }
    case WAKA_FIELD_STR:
        if (!is_nil && !lua_isstring(L, 3)) luaL_error(L, "Field '%s.%s' expects string", sc->name, key);
        rc = waka_pool_set_str(pool, p->schema_id, p->owner, (uint32_t)fi, is_nil ? NULL : lua_tostring(L, 3), !is_nil, 1);
        break;
    case WAKA_FIELD_GUID:
    case WAKA_FIELD_ASSET_REF: {
        WakaGuid g = {0u, 0u};
        if (!is_nil) {
            if (!lua_istable(L, 3)) luaL_error(L, "Field '%s.%s' expects GUID table", sc->name, key);
            int parsed = 0;
            lua_getfield(L, 3, "guid");
            if (lua_isstring(L, -1)) {
                const char* gs = lua_tostring(L, -1);
                const char* dash = strchr(gs, '-');
                if (dash && dash != gs && dash[1] != '\0') {
                    char* e1 = NULL; char* e2 = NULL;
                    unsigned long long hi = strtoull(gs, &e1, 16);
                    unsigned long long lo = strtoull(dash + 1, &e2, 16);
                    if (e1 == dash && e2 && *e2 == '\0') { g.hi = (uint64_t)hi; g.lo = (uint64_t)lo; parsed = 1; }
                }
            }
            lua_pop(L, 1);
            if (!parsed) {
                lua_getfield(L, 3, "guid_lo"); g.lo = (uint64_t)lua_tonumber(L, -1); lua_pop(L, 1);
                lua_getfield(L, 3, "guid_hi"); g.hi = (uint64_t)lua_tonumber(L, -1); lua_pop(L, 1);
            }
        }
        rc = waka_pool_set_guid(pool, p->schema_id, p->owner, (uint32_t)fi, g, !is_nil, 1);
        break;
    }
    case WAKA_FIELD_VEC2:
    case WAKA_FIELD_VEC3:
    case WAKA_FIELD_VEC4:
    case WAKA_FIELD_QUAT:
    case WAKA_FIELD_COLOR_RGB:
    case WAKA_FIELD_COLOR_RGBA: {
        uint32_t n = vec_field_count(f->type);
        float vals[4] = {0, 0, 0, 0};
        if (!is_nil) {
            if (!lua_istable(L, 3)) luaL_error(L, "Field '%s.%s' expects vector/color table", sc->name, key);
            static const char* const k1[4] = {"x", "y", "z", "w"};
            static const char* const k2[4] = {"r", "g", "b", "a"};
            for (uint32_t i = 0; i < n; ++i) {
                if (!read_table_float(L, 3, k1[i], k2[i], (int)(i + 1u), &vals[i]))
                    luaL_error(L, "Field '%s.%s' missing component %u", sc->name, key, i);
            }
        }
        rc = waka_pool_set_f32n(pool, p->schema_id, p->owner, (uint32_t)fi, vals, n, !is_nil, 1);
        break;
    }
    default:
        luaL_error(L, "Unsupported field type on '%s.%s'", sc->name, key);
    }
    if (rc != 0) {
        if (!waka_pool_has_instance(pool, p->schema_id, p->owner))
            luaL_error(L, "Component '%s' instance has been detached", sc->name);
        if (f->readonly) luaL_error(L, "Cannot write @readonly field '%s.%s'", sc->name, key);
        if (is_nil && !f->nullable) luaL_error(L, "Cannot assign nil to non-nullable field '%s.%s'", sc->name, key);
        if (f->has_range) luaL_error(L, "Value out of META range [%g, %g] for '%s.%s'", f->min_value, f->max_value, sc->name, key);
        luaL_error(L, "Rejected write to field '%s.%s'", sc->name, key);
    }
    if (have_old && waka_tx_record_field(p->vm->tx, p->schema_id, p->owner, (uint32_t)fi, old_bytes, old_present) != 0)
        luaL_error(L, "Out of memory recording field undo");
    return 0;
}

/* ---------- W6.4 logged containers: waka.Map / waka.Array ----------
 * Sanctioned mutable script-local state inside transactions. Values are
 * primitives (nil/boolean/number/string); Map keys are number/string and
 * insertion-ordered (SEED §9). Every mutation under an open savepoint captures
 * a pre-mutation snapshot so rollback restores it exactly. Containers are
 * engine-owned and live for the VM lifetime, keeping undo references valid. */

#define WAKA_LOGGED_UD_TAG 2
#define WAKA_LOGGED_MAX 4096u

typedef struct WakaCVal {
    uint32_t tag; /* 0 nil, 1 bool, 2 number, 3 string */
    double num;
    int b;
    uint32_t str;
} WakaCVal;

typedef struct WakaMapEntry {
    uint32_t key_tag; /* 2 number, 3 string */
    double key_num;
    uint32_t key_str;
    WakaCVal val;
} WakaMapEntry;

typedef struct WakaLoggedContainer {
    uint64_t id;
    int is_map;
    WakaMapEntry* entries; size_t count, cap;
    WakaCVal* items; size_t item_count, item_cap;
    char* strs; size_t str_size, str_cap;
} WakaLoggedContainer;

static WakaLoggedContainer* logged_from_lua(lua_State* L, int idx) {
    WakaLoggedContainer** slot = (WakaLoggedContainer**)lua_touserdatatagged(L, idx, WAKA_LOGGED_UD_TAG);
    if (!slot || !*slot) luaL_error(L, "Expected a waka.Map or waka.Array");
    return *slot;
}

static uint32_t logged_intern(lua_State* L, WakaVm* vm, WakaLoggedContainer* c, const char* s, size_t len) {
    if (c->str_size + len + 1u > c->str_cap) {
        size_t ncap = c->str_cap ? c->str_cap * 2u : 64u;
        while (ncap < c->str_size + len + 1u) ncap *= 2u;
        char* ns = (char*)waka_rt_realloc(vm, c->strs, c->str_cap, ncap);
        if (!ns) luaL_error(L, "Out of memory in logged container");
        c->strs = ns; c->str_cap = ncap;
    }
    uint32_t off = (uint32_t)c->str_size;
    memcpy(c->strs + off, s, len); c->strs[off + len] = '\0';
    c->str_size += len + 1u;
    return off;
}

static void cval_push(lua_State* L, WakaLoggedContainer* c, const WakaCVal* v) {
    switch (v->tag) {
    case 1: lua_pushboolean(L, v->b); break;
    case 2: lua_pushnumber(L, v->num); break;
    case 3: lua_pushlstring(L, c->strs + v->str, strlen(c->strs + v->str)); break;
    default: lua_pushnil(L); break;
    }
}

static WakaCVal cval_read(lua_State* L, int idx, WakaVm* vm, WakaLoggedContainer* c) {
    WakaCVal v; memset(&v, 0, sizeof(v)); v.str = WAKA_SCHEMA_NO_STRING;
    int t = lua_type(L, idx);
    if (t == LUA_TNIL) v.tag = 0;
    else if (t == LUA_TBOOLEAN) { v.tag = 1; v.b = lua_toboolean(L, idx); }
    else if (t == LUA_TNUMBER) { v.tag = 2; v.num = lua_tonumber(L, idx); }
    else if (t == LUA_TSTRING) {
        size_t len = 0; const char* s = lua_tolstring(L, idx, &len);
        v.tag = 3; v.str = logged_intern(L, vm, c, s, len);
    } else luaL_error(L, "Logged containers hold only nil/boolean/number/string values");
    return v;
}

/* Snapshot blob: u8 is_map, u32 count, u32 str_size, arena, then entries/items. */
typedef struct LoggedBuf { unsigned char* d; size_t len, cap; WakaVm* vm; int oom; } LoggedBuf;
static void lb_grow(LoggedBuf* b, size_t n) {
    if (b->oom || b->len + n <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2u : 128u;
    while (ncap < b->len + n) ncap *= 2u;
    unsigned char* nd = (unsigned char*)waka_rt_realloc(b->vm, b->d, b->cap, ncap);
    if (!nd) { b->oom = 1; return; }
    b->d = nd; b->cap = ncap;
}
static void lb_u8(LoggedBuf* b, uint32_t v) { lb_grow(b, 1); if (!b->oom) b->d[b->len++] = (unsigned char)v; }
static void lb_u32(LoggedBuf* b, uint32_t v) { lb_grow(b, 4); if (!b->oom) { for (int i = 0; i < 4; ++i) b->d[b->len++] = (unsigned char)(v >> (8 * i)); } }
static void lb_f64(LoggedBuf* b, double v) { uint64_t u; memcpy(&u, &v, 8); lb_grow(b, 8); if (!b->oom) { for (int i = 0; i < 8; ++i) b->d[b->len++] = (unsigned char)(u >> (8 * i)); } }
static void lb_bytes(LoggedBuf* b, const void* s, size_t n) { lb_grow(b, n); if (!b->oom) { memcpy(b->d + b->len, s, n); b->len += n; } }
static void lb_val(LoggedBuf* b, const WakaCVal* v) { lb_u8(b, v->tag); lb_f64(b, v->num); lb_u32(b, (uint32_t)v->b); lb_u32(b, v->str); }

static unsigned char* logged_snapshot(WakaVm* vm, WakaLoggedContainer* c, size_t* out_len) {
    LoggedBuf b; memset(&b, 0, sizeof(b)); b.vm = vm;
    lb_u8(&b, (uint32_t)c->is_map);
    lb_u32(&b, (uint32_t)(c->is_map ? c->count : c->item_count));
    lb_u32(&b, (uint32_t)c->str_size);
    lb_bytes(&b, c->strs, c->str_size);
    if (c->is_map) {
        for (size_t i = 0; i < c->count; ++i) {
            WakaMapEntry* e = &c->entries[i];
            lb_u8(&b, e->key_tag); lb_f64(&b, e->key_num); lb_u32(&b, e->key_str); lb_val(&b, &e->val);
        }
    } else {
        for (size_t i = 0; i < c->item_count; ++i) lb_val(&b, &c->items[i]);
    }
    if (b.oom) { waka_rt_free(vm, b.d, b.cap); return NULL; }
    *out_len = b.len;
    return b.d;
}

static uint32_t rd_u32(const unsigned char* p) { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t)p[i] << (8 * i); return v; }
static double rd_f64(const unsigned char* p) { uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8 * i); double d; memcpy(&d, &v, 8); return d; }

static void logged_clear_storage(WakaVm* vm, WakaLoggedContainer* c) {
    waka_rt_free(vm, c->entries, c->cap * sizeof(WakaMapEntry));
    waka_rt_free(vm, c->items, c->item_cap * sizeof(WakaCVal));
    waka_rt_free(vm, c->strs, c->str_cap);
    c->entries = NULL; c->count = c->cap = 0;
    c->items = NULL; c->item_count = c->item_cap = 0;
    c->strs = NULL; c->str_size = c->str_cap = 0;
}

static int logged_restore(WakaVm* vm, WakaLoggedContainer* c, const unsigned char* blob, size_t len) {
    if (len < 13u) return 1;
    size_t p = 0;
    int is_map = blob[p++];
    uint32_t count = rd_u32(blob + p); p += 4;
    uint32_t str_size = rd_u32(blob + p); p += 4;
    if (p + str_size > len) return 1;
    logged_clear_storage(vm, c);
    c->is_map = is_map;
    if (str_size) {
        c->strs = (char*)waka_rt_alloc(vm, str_size);
        if (!c->strs) return 1;
        memcpy(c->strs, blob + p, str_size);
        c->str_size = c->str_cap = str_size;
    }
    p += str_size;
    if (is_map) {
        if (count) {
            c->entries = (WakaMapEntry*)waka_rt_alloc(vm, count * sizeof(WakaMapEntry));
            if (!c->entries) return 1;
            c->cap = count;
        }
        for (uint32_t i = 0; i < count; ++i) {
            if (p + 1 + 8 + 4 + 1 + 8 + 4 + 4 > len) return 1;
            WakaMapEntry* e = &c->entries[c->count++];
            e->key_tag = blob[p++]; e->key_num = rd_f64(blob + p); p += 8; e->key_str = rd_u32(blob + p); p += 4;
            e->val.tag = blob[p++]; e->val.num = rd_f64(blob + p); p += 8; e->val.b = (int)rd_u32(blob + p); p += 4; e->val.str = rd_u32(blob + p); p += 4;
        }
    } else {
        if (count) {
            c->items = (WakaCVal*)waka_rt_alloc(vm, count * sizeof(WakaCVal));
            if (!c->items) return 1;
            c->item_cap = count;
        }
        for (uint32_t i = 0; i < count; ++i) {
            if (p + 1 + 8 + 4 + 4 > len) return 1;
            WakaCVal* v = &c->items[c->item_count++];
            v->tag = blob[p++]; v->num = rd_f64(blob + p); p += 8; v->b = (int)rd_u32(blob + p); p += 4; v->str = rd_u32(blob + p); p += 4;
        }
    }
    return 0;
}

static void logged_log(lua_State* L, WakaVm* vm, WakaLoggedContainer* c) {
    if (!vm->tx || waka_tx_depth(vm->tx) == 0u) return;
    size_t len = 0;
    unsigned char* blob = logged_snapshot(vm, c, &len);
    if (!blob) luaL_error(L, "Out of memory snapshotting logged container");
    int rc = waka_tx_record_container(vm->tx, c->id, blob, len);
    waka_rt_free(vm, blob, len);
    if (rc != 0) luaL_error(L, "Out of memory recording container undo");
}

static WakaLoggedContainer* logged_new(WakaVm* vm, lua_State* L, int is_map) {
    if (vm->container_count == vm->container_cap) {
        size_t ncap = vm->container_cap ? vm->container_cap * 2u : 8u;
        WakaLoggedContainer** nc = (WakaLoggedContainer**)waka_rt_realloc(vm, vm->containers, vm->container_cap * sizeof(void*), ncap * sizeof(void*));
        if (!nc) luaL_error(L, "Out of memory creating logged container");
        vm->containers = nc; vm->container_cap = ncap;
    }
    WakaLoggedContainer* c = (WakaLoggedContainer*)waka_rt_alloc(vm, sizeof(WakaLoggedContainer));
    if (!c) luaL_error(L, "Out of memory creating logged container");
    memset(c, 0, sizeof(*c));
    c->id = ++vm->next_container_id;
    c->is_map = is_map;
    vm->containers[vm->container_count++] = c;
    WakaLoggedContainer** ud = (WakaLoggedContainer**)lua_newuserdatataggedwithmetatable(L, sizeof(WakaLoggedContainer*), WAKA_LOGGED_UD_TAG);
    *ud = c;
    return c;
}

static int waka_map_new(lua_State* L) { logged_new(vm_from_L(L), L, 1); return 1; }
static int waka_array_new(lua_State* L) { logged_new(vm_from_L(L), L, 0); return 1; }

static int map_find(WakaLoggedContainer* c, lua_State* L, int keyidx) {
    int kt = lua_type(L, keyidx);
    if (kt != LUA_TNUMBER && kt != LUA_TSTRING) luaL_error(L, "waka.Map keys must be number or string");
    for (size_t i = 0; i < c->count; ++i) {
        WakaMapEntry* e = &c->entries[i];
        if (kt == LUA_TNUMBER && e->key_tag == 2 && e->key_num == lua_tonumber(L, keyidx)) return (int)i;
        if (kt == LUA_TSTRING && e->key_tag == 3) {
            size_t len = 0; const char* s = lua_tolstring(L, keyidx, &len);
            if (strcmp(c->strs + e->key_str, s) == 0 && strlen(c->strs + e->key_str) == len) return (int)i;
        }
    }
    return -1;
}

static int waka_map_set(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (!c->is_map) luaL_error(L, "Not a waka.Map");
    logged_log(L, vm, c);
    int idx = map_find(c, L, 2);
    WakaCVal v = cval_read(L, 3, vm, c);
    if (idx >= 0) { c->entries[idx].val = v; return 0; }
    if (c->count >= WAKA_LOGGED_MAX) luaL_error(L, "waka.Map size limit exceeded");
    if (c->count == c->cap) {
        size_t ncap = c->cap ? c->cap * 2u : 8u;
        WakaMapEntry* ne = (WakaMapEntry*)waka_rt_realloc(vm, c->entries, c->cap * sizeof(WakaMapEntry), ncap * sizeof(WakaMapEntry));
        if (!ne) luaL_error(L, "Out of memory growing waka.Map");
        c->entries = ne; c->cap = ncap;
    }
    WakaMapEntry* e = &c->entries[c->count++];
    memset(e, 0, sizeof(*e));
    int kt = lua_type(L, 2);
    e->key_tag = (kt == LUA_TNUMBER) ? 2u : 3u;
    if (kt == LUA_TNUMBER) e->key_num = lua_tonumber(L, 2);
    else { size_t len = 0; const char* s = lua_tolstring(L, 2, &len); e->key_str = logged_intern(L, vm, c, s, len); }
    e->val = v;
    return 0;
}

static int waka_map_get(lua_State* L) {
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (!c->is_map) luaL_error(L, "Not a waka.Map");
    int idx = map_find(c, L, 2);
    if (idx < 0) { lua_pushnil(L); return 1; }
    cval_push(L, c, &c->entries[idx].val);
    return 1;
}

static int waka_map_has(lua_State* L) {
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (!c->is_map) luaL_error(L, "Not a waka.Map");
    lua_pushboolean(L, map_find(c, L, 2) >= 0);
    return 1;
}

static int waka_map_delete(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (!c->is_map) luaL_error(L, "Not a waka.Map");
    int idx = map_find(c, L, 2);
    if (idx < 0) { lua_pushboolean(L, 0); return 1; }
    logged_log(L, vm, c);
    c->entries[idx] = c->entries[c->count - 1u];
    c->count--;
    lua_pushboolean(L, 1);
    return 1;
}

static int waka_map_len(lua_State* L) {
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    lua_pushnumber(L, (double)(c->is_map ? c->count : c->item_count));
    return 1;
}

static int waka_map_keys(lua_State* L) {
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (!c->is_map) luaL_error(L, "Not a waka.Map");
    lua_createtable(L, (int)c->count, 0);
    for (size_t i = 0; i < c->count; ++i) {
        WakaMapEntry* e = &c->entries[i];
        if (e->key_tag == 2) lua_pushnumber(L, e->key_num);
        else lua_pushstring(L, c->strs + e->key_str);
        lua_rawseti(L, -2, (int)(i + 1u));
    }
    return 1;
}

static int waka_map_clear(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    logged_log(L, vm, c);
    if (c->is_map) c->count = 0; else c->item_count = 0;
    return 0;
}

static int waka_array_push(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (c->is_map) luaL_error(L, "Not a waka.Array");
    logged_log(L, vm, c);
    if (c->item_count >= WAKA_LOGGED_MAX) luaL_error(L, "waka.Array size limit exceeded");
    WakaCVal v = cval_read(L, 2, vm, c);
    if (c->item_count == c->item_cap) {
        size_t ncap = c->item_cap ? c->item_cap * 2u : 8u;
        WakaCVal* ni = (WakaCVal*)waka_rt_realloc(vm, c->items, c->item_cap * sizeof(WakaCVal), ncap * sizeof(WakaCVal));
        if (!ni) luaL_error(L, "Out of memory growing waka.Array");
        c->items = ni; c->item_cap = ncap;
    }
    c->items[c->item_count++] = v;
    return 0;
}

static int waka_array_pop(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (c->is_map) luaL_error(L, "Not a waka.Array");
    if (c->item_count == 0u) { lua_pushnil(L); return 1; }
    logged_log(L, vm, c);
    cval_push(L, c, &c->items[c->item_count - 1u]);
    c->item_count--;
    return 1;
}

static int waka_array_get(lua_State* L) {
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (c->is_map) luaL_error(L, "Not a waka.Array");
    double i = luaL_checknumber(L, 2);
    if (i < 1.0 || i > (double)c->item_count || i != (double)(uint64_t)i) { lua_pushnil(L); return 1; }
    cval_push(L, c, &c->items[(uint64_t)i - 1u]);
    return 1;
}

static int waka_array_set(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (c->is_map) luaL_error(L, "Not a waka.Array");
    double i = luaL_checknumber(L, 2);
    if (i < 1.0 || i > (double)c->item_count || i != (double)(uint64_t)i) luaL_error(L, "waka.Array index out of range");
    logged_log(L, vm, c);
    c->items[(uint64_t)i - 1u] = cval_read(L, 3, vm, c);
    return 0;
}

static int waka_array_insert(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (c->is_map) luaL_error(L, "Not a waka.Array");
    double i = luaL_checknumber(L, 2);
    if (i < 1.0 || i > (double)c->item_count + 1.0 || i != (double)(uint64_t)i) luaL_error(L, "waka.Array insert index out of range");
    if (c->item_count >= WAKA_LOGGED_MAX) luaL_error(L, "waka.Array size limit exceeded");
    logged_log(L, vm, c);
    WakaCVal v = cval_read(L, 3, vm, c);
    if (c->item_count == c->item_cap) {
        size_t ncap = c->item_cap ? c->item_cap * 2u : 8u;
        WakaCVal* ni = (WakaCVal*)waka_rt_realloc(vm, c->items, c->item_cap * sizeof(WakaCVal), ncap * sizeof(WakaCVal));
        if (!ni) luaL_error(L, "Out of memory growing waka.Array");
        c->items = ni; c->item_cap = ncap;
    }
    size_t at = (size_t)i - 1u;
    for (size_t k = c->item_count; k > at; --k) c->items[k] = c->items[k - 1u];
    c->items[at] = v;
    c->item_count++;
    return 0;
}

static int waka_array_remove(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    if (c->is_map) luaL_error(L, "Not a waka.Array");
    double i = luaL_checknumber(L, 2);
    if (i < 1.0 || i > (double)c->item_count || i != (double)(uint64_t)i) luaL_error(L, "waka.Array remove index out of range");
    logged_log(L, vm, c);
    size_t at = (size_t)i - 1u;
    cval_push(L, c, &c->items[at]);
    for (size_t k = at; k + 1u < c->item_count; ++k) c->items[k] = c->items[k + 1u];
    c->item_count--;
    return 1;
}

/* Containers are reclaimed when their userdata is collected. A container mutated
 * inside an open transaction stays reachable from script, so it cannot be collected
 * while undo records still reference it; after the transaction closes the records are
 * gone. The registry search guards against double-free with the destroy-time sweep. */
static void logged_dtor(lua_State* L, void* ud) {
    WakaLoggedContainer* c = *(WakaLoggedContainer**)ud;
    WakaVm* vm = vm_from_L(L);
    if (!vm || !c) return;
    for (size_t i = 0; i < vm->container_count; ++i) {
        if (vm->containers[i] == c) {
            logged_clear_storage(vm, c);
            waka_rt_free(vm, c, sizeof(WakaLoggedContainer));
            vm->containers[i] = vm->containers[--vm->container_count];
            return;
        }
    }
}

static int waka_logged_get(lua_State* L) {
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    return c->is_map ? waka_map_get(L) : waka_array_get(L);
}

static int waka_logged_set(lua_State* L) {
    WakaLoggedContainer* c = logged_from_lua(L, 1);
    return c->is_map ? waka_map_set(L) : waka_array_set(L);
}

static int waka_lua_is_a(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    if (lua_gettop(L) < 2) { lua_pushboolean(L, 0); return 1; }
    char base_name[64] = {0};
    if (lua_isstring(L, 2)) {
        snprintf(base_name, sizeof(base_name), "%s", lua_tostring(L, 2));
    } else if (lua_istable(L, 2)) {
        if (lua_getmetatable(L, 2)) {
            lua_getfield(L, -1, "__waka_name");
            if (lua_isstring(L, -1)) snprintf(base_name, sizeof(base_name), "%s", lua_tostring(L, -1));
            lua_pop(L, 2);
        }
    } else {
        WakaCompProxy* bp = (WakaCompProxy*)lua_touserdatatagged(L, 2, WAKA_COMP_UD_TAG);
        if (bp && bp->vm && bp->vm->pool) {
            const WakaComponentSchema* bsc = waka_pool_get_schema(bp->vm->pool, bp->schema_id);
            if (bsc) snprintf(base_name, sizeof(base_name), "%s", bsc->name);
        }
    }

    WakaCompProxy* p = (WakaCompProxy*)lua_touserdatatagged(L, 1, WAKA_COMP_UD_TAG);
    if (p && p->vm && p->vm->pool) {
        int res = base_name[0] ? waka_pool_is_derived_from(p->vm->pool, p->schema_id, base_name) : 0;
        lua_pushboolean(L, res);
        return 1;
    }
    if (lua_istable(L, 1)) {
        lua_pushvalue(L, 1);
        int found = 0;
        for (int hop = 0; hop < 32 && lua_istable(L, -1); ++hop) {
            if (lua_istable(L, 2) && lua_rawequal(L, -1, 2)) { found = 1; break; }
            if (!lua_getmetatable(L, -1)) break;
            if (base_name[0]) {
                lua_getfield(L, -1, "__waka_name");
                const char* wn = lua_tostring(L, -1);
                if (wn && strcmp(wn, base_name) == 0) { found = 1; lua_pop(L, 2); break; }
                lua_pop(L, 1);
            }
            lua_getfield(L, -1, "__index");
            lua_remove(L, -2); /* pop metatable */
            lua_remove(L, -2); /* pop previous table */
        }
        lua_pop(L, 1);
        (void)vm;
        lua_pushboolean(L, found);
        return 1;
    }
    lua_pushboolean(L, 0);
    return 1;
}

static void logged_install(WakaVm* vm, lua_State* L) {
    lua_newtable(L); /* waka module */
    lua_newtable(L); /* Map */
    lua_pushcfunction(L, waka_map_new, "new"); lua_setfield(L, -2, "new");
    lua_setfield(L, -2, "Map");
    lua_newtable(L); /* Array */
    lua_pushcfunction(L, waka_array_new, "new"); lua_setfield(L, -2, "new");
    lua_setfield(L, -2, "Array");
    lua_pushcfunction(L, waka_lua_is_a, "is_a"); lua_setfield(L, -2, "is_a");
    lua_getref(L, vm->modules_ref);
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, "@waka");
    lua_pop(L, 1);
    lua_setglobal(L, "waka");

    /* Shared metatable: __index dispatches methods by name. */
    lua_newtable(L); /* methods */
    lua_pushcfunction(L, waka_logged_set, "set"); lua_setfield(L, -2, "set");
    lua_pushcfunction(L, waka_logged_get, "get"); lua_setfield(L, -2, "get");
    lua_pushcfunction(L, waka_map_has, "has"); lua_setfield(L, -2, "has");
    lua_pushcfunction(L, waka_map_delete, "delete"); lua_setfield(L, -2, "delete");
    lua_pushcfunction(L, waka_map_len, "len"); lua_setfield(L, -2, "len");
    lua_pushcfunction(L, waka_map_keys, "keys"); lua_setfield(L, -2, "keys");
    lua_pushcfunction(L, waka_map_clear, "clear"); lua_setfield(L, -2, "clear");
    lua_pushcfunction(L, waka_array_push, "push"); lua_setfield(L, -2, "push");
    lua_pushcfunction(L, waka_array_pop, "pop"); lua_setfield(L, -2, "pop");
    lua_pushcfunction(L, waka_array_insert, "insert"); lua_setfield(L, -2, "insert");
    lua_pushcfunction(L, waka_array_remove, "remove"); lua_setfield(L, -2, "remove");
    lua_setreadonly(L, -1, 1);
    lua_newtable(L); /* metatable { __index = methods } */
    lua_pushvalue(L, -2); lua_setfield(L, -2, "__index");
    lua_pushstring(L, "WakaLogged"); lua_setfield(L, -2, "__metatable");
    lua_setreadonly(L, -1, 1);
    lua_setuserdatametatable(L, WAKA_LOGGED_UD_TAG);
    lua_setuserdatadtor(L, WAKA_LOGGED_UD_TAG, logged_dtor);
    lua_pop(L, 1); /* methods */
}

static void tx_op_undo_container(void* user, uint64_t container_id, const unsigned char* blob, size_t len) {
    WakaVm* vm = (WakaVm*)user;
    for (size_t i = 0; i < vm->container_count; ++i) {
        if (vm->containers[i]->id == container_id) {
            (void)logged_restore(vm, vm->containers[i], blob, len);
            return;
        }
    }
}

/* ---------- Fiber and concurrency group management ---------- */

static WakaFiber* find_fiber(WakaVm* vm, WakaFiberId id) {
    for (size_t i = 0; i < vm->fiber_count; ++i)
        if (vm->fibers[i]->id == id) return vm->fibers[i];
    return NULL;
}

static WakaGroup* find_group(WakaVm* vm, uint64_t id) {
    for (size_t i = 0; i < vm->group_count; ++i)
        if (vm->groups[i]->id == id) return vm->groups[i];
    return NULL;
}

static int fiber_is_live(WakaFiberState s) {
    return s == WAKA_FIBER_READY || s == WAKA_FIBER_WAITING_TICK ||
           s == WAKA_FIBER_WAITING_HANDLE || s == WAKA_FIBER_WAITING_EVENT ||
           s == WAKA_FIBER_WAITING_GROUP;
}

static void fiber_free_resources(WakaVm* vm, WakaFiber* f) {
    if (f->wait_handle && vm->host.waits && vm->host.waits->cancel) {
        vm->host.waits->cancel(vm->host.user, f->wait_handle);
        f->wait_handle = 0u;
    }
    scope_stack_destroy(vm, vm->state, &f->scopes);
    if (f->thread_ref != LUA_NOREF) {
        lua_unref(vm->state, f->thread_ref);
        f->thread_ref = LUA_NOREF;
    }
    f->L = NULL;
}

static WakaFiber* fiber_create(WakaVm* vm, WakaOwnerId owner, WakaFiberId parent_id,
                               uint64_t group_id, uint32_t arm_index, int detached) {
    size_t live = 0;
    for (size_t i = 0; i < vm->fiber_count; ++i)
        if (fiber_is_live(vm->fibers[i]->state)) live++;
    if (live >= vm->config.max_fibers) return NULL;
    if (vm->fiber_count == vm->fiber_cap) {
        size_t ncap = vm->fiber_cap ? vm->fiber_cap * 2u : 16u;
        WakaFiber** nf = (WakaFiber**)waka_rt_realloc(vm, vm->fibers, vm->fiber_cap * sizeof(WakaFiber*), ncap * sizeof(WakaFiber*));
        if (!nf) return NULL;
        vm->fibers = nf; vm->fiber_cap = ncap;
    }
    WakaFiber* f = (WakaFiber*)waka_rt_alloc(vm, sizeof(WakaFiber));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->id = ++vm->next_fiber_id;
    f->owner = owner;
    f->parent_id = parent_id;
    f->group_id = group_id;
    f->arm_index = arm_index;
    f->detached = detached;
    f->state = WAKA_FIBER_READY;
    f->wake_tick = vm_now_tick(vm);
    f->thread_ref = LUA_NOREF;
    f->L = lua_newthread(vm->state);
    if (!f->L) { waka_rt_free(vm, f, sizeof(WakaFiber)); return NULL; }
    luaL_sandboxthread(f->L);
    f->thread_ref = lua_ref(vm->state, -1);
    lua_pop(vm->state, 1);
    vm->fibers[vm->fiber_count++] = f;
    return f;
}

static WakaGroup* group_create(WakaVm* vm, WakaGroupKind kind, WakaFiberId parent_id, uint32_t arm_count) {
    if (vm->group_count == vm->group_cap) {
        size_t ncap = vm->group_cap ? vm->group_cap * 2u : 8u;
        WakaGroup** ng = (WakaGroup**)waka_rt_realloc(vm, vm->groups, vm->group_cap * sizeof(WakaGroup*), ncap * sizeof(WakaGroup*));
        if (!ng) return NULL;
        vm->groups = ng; vm->group_cap = ncap;
    }
    WakaGroup* g = (WakaGroup*)waka_rt_alloc(vm, sizeof(WakaGroup));
    if (!g) return NULL;
    memset(g, 0, sizeof(*g));
    g->id = ++vm->next_group_id;
    g->kind = kind;
    g->parent_id = parent_id;
    g->arm_count = arm_count;
    g->remaining = arm_count;
    g->arm_result_refs = (int*)waka_rt_alloc(vm, arm_count * sizeof(int));
    if (!g->arm_result_refs) { waka_rt_free(vm, g, sizeof(WakaGroup)); return NULL; }
    for (uint32_t i = 0; i < arm_count; ++i) g->arm_result_refs[i] = LUA_NOREF;
    vm->groups[vm->group_count++] = g;
    return g;
}

static void group_free(WakaVm* vm, WakaGroup* g) {
    if (g->arm_result_refs) {
        for (uint32_t i = 0; i < g->arm_count; ++i)
            if (g->arm_result_refs[i] != LUA_NOREF) lua_unref(vm->state, g->arm_result_refs[i]);
        waka_rt_free(vm, g->arm_result_refs, g->arm_count * sizeof(int));
    }
    waka_rt_free(vm, g, sizeof(WakaGroup));
}

static void cancel_fiber_internal(WakaVm* vm, WakaFiber* f);

static void cancel_children_of(WakaVm* vm, WakaFiberId parent_id) {
    /* Snapshot child IDs in reverse creation order (innermost first). */
    for (size_t i = vm->fiber_count; i-- > 0;) {
        WakaFiber* c = vm->fibers[i];
        if (c->parent_id == parent_id && !c->detached && fiber_is_live(c->state))
            cancel_fiber_internal(vm, c);
    }
}

static void cancel_fiber_internal(WakaVm* vm, WakaFiber* f) {
    if (!f || !fiber_is_live(f->state)) return;
    /* Cancel any fibers owned by f first. */
    cancel_children_of(vm, f->id);
    if (f->wait_handle && vm->host.waits && vm->host.waits->cancel) {
        vm->host.waits->cancel(vm->host.user, f->wait_handle);
        f->wait_handle = 0u;
    }
    f->wait_event[0] = '\0';
    f->wait_group_id = 0u;
    if (f->started && f->L && lua_status(f->L) == LUA_YIELD) {
        WakaFiber* prev_active = vm->active_fiber;
        int prev_enforced = vm->active_budget_enforced;
        vm->active_fiber = f;
        vm->active_budget_enforced = 1;
        f->budget_remaining = vm->config.max_instructions_per_step;
        lua_pushlightuserdata(f->L, &waka_cancel_tag);
        (void)lua_resumeerror(f->L, NULL);
        /* Unwind any remaining C scopes if coroutine aborted before top scope_run. */
        scope_unwind_to(vm, f->L, &f->scopes, 0u);
        vm->active_fiber = prev_active;
        vm->active_budget_enforced = prev_enforced;
    }
    f->state = WAKA_FIBER_CANCELLED;
    if (f->group_id) {
        WakaGroup* g = find_group(vm, f->group_id);
        if (g && g->remaining > 0u) g->remaining--;
        f->group_id = 0u;
    }
    fiber_free_resources(vm, f);
}

static void notify_group_arm_finished(WakaVm* vm, WakaFiber* arm, int succeeded, int nresults) {
    if (!arm->group_id) return;
    WakaGroup* g = find_group(vm, arm->group_id);
    if (!g) return;
    if (succeeded && arm->arm_index >= 1u && arm->arm_index <= g->arm_count && arm->L) {
        /* Pack arm's return values into a table in main state */
        lua_createtable(vm->state, nresults, 1);
        int tbl = lua_gettop(vm->state);
        lua_pushinteger(vm->state, nresults);
        lua_setfield(vm->state, tbl, "n");
        for (int k = 1; k <= nresults; ++k) {
            lua_pushvalue(arm->L, k);
            lua_xmove(arm->L, vm->state, 1);
            lua_rawseti(vm->state, tbl, k);
        }
        g->arm_result_refs[arm->arm_index - 1u] = lua_ref(vm->state, tbl);
        lua_pop(vm->state, 1);
    }
    if (g->remaining > 0u) g->remaining--;

    if (!succeeded) {
        /* SEED §6.4: error propagates and cancels siblings, except a race already won. */
        if (g->kind == WAKA_GROUP_RACE && g->won) return;
        if (!g->failed && !g->parent_notified) {
            g->failed = 1;
            snprintf(g->error, sizeof(g->error), "%s", arm->error[0] ? arm->error : "Concurrency arm error");
            for (size_t i = 0; i < vm->fiber_count; ++i) {
                WakaFiber* sib = vm->fibers[i];
                if (sib->group_id == g->id && sib->id != arm->id && fiber_is_live(sib->state))
                    cancel_fiber_internal(vm, sib);
            }
            WakaFiber* parent = find_fiber(vm, g->parent_id);
            if (parent && parent->state == WAKA_FIBER_WAITING_GROUP && parent->wait_group_id == g->id) {
                g->parent_notified = 1;
                parent->state = WAKA_FIBER_READY;
                parent->wake_tick = vm_now_tick(vm);
            }
        }
        return;
    }

    if (g->kind == WAKA_GROUP_SYNC) {
        if (g->remaining == 0u && !g->failed && !g->parent_notified) {
            WakaFiber* parent = find_fiber(vm, g->parent_id);
            if (parent && parent->state == WAKA_FIBER_WAITING_GROUP && parent->wait_group_id == g->id) {
                g->parent_notified = 1;
                parent->state = WAKA_FIBER_READY;
                parent->wake_tick = vm_now_tick(vm);
            }
        }
    } else if (g->kind == WAKA_GROUP_RACE) {
        if (!g->won && !g->failed) {
            g->won = 1;
            g->winner_index = arm->arm_index;
            /* Cancel all losing arms immediately (running their defers + cancelling native waits). */
            for (size_t i = 0; i < vm->fiber_count; ++i) {
                WakaFiber* sib = vm->fibers[i];
                if (sib->group_id == g->id && sib->id != arm->id && fiber_is_live(sib->state))
                    cancel_fiber_internal(vm, sib);
            }
            WakaFiber* parent = find_fiber(vm, g->parent_id);
            if (parent && parent->state == WAKA_FIBER_WAITING_GROUP && parent->wait_group_id == g->id) {
                g->parent_notified = 1;
                parent->state = WAKA_FIBER_READY;
                parent->wake_tick = vm_now_tick(vm);
            }
        }
    } else if (g->kind == WAKA_GROUP_RUSH) {
        if (!g->won && !g->failed) {
            g->won = 1;
            g->winner_index = arm->arm_index;
            /* Other arms KEEP running, owned by enclosing owner (re-parented out of group wait). */
            WakaFiber* parent = find_fiber(vm, g->parent_id);
            if (parent && parent->state == WAKA_FIBER_WAITING_GROUP && parent->wait_group_id == g->id) {
                g->parent_notified = 1;
                parent->state = WAKA_FIBER_READY;
                parent->wake_tick = vm_now_tick(vm);
            }
        }
    }
}

/* ---------- Concurrency & wait Lua intrinsics ---------- */

static int waka_lua_concurrency_group(lua_State* L, WakaGroupKind kind) {
    WakaVm* vm = vm_from_L(L);
    WakaFiber* parent = vm->active_fiber;
    if (!parent) luaL_error(L, "Structured concurrency requires an active fiber");
    int top = lua_gettop(L);
    if (top < 1 || !lua_istable(L, 1)) luaL_error(L, "Concurrency block expects arm table");
    int n_arms = lua_objlen(L, 1);
    if (n_arms <= 0) return 0;
    WakaGroup* g = group_create(vm, kind, parent->id, (uint32_t)n_arms);
    if (!g) luaL_error(L, "Out of memory creating concurrency group");
    int fwd_args = top - 1;
    for (int i = 1; i <= n_arms; ++i) {
        lua_rawgeti(L, 1, i);
        if (!lua_isfunction(L, -1)) luaL_error(L, "Concurrency arm must be a function");
        WakaFiber* child = fiber_create(vm, parent->owner, parent->id, g->id, (uint32_t)i, 0);
        if (!child) luaL_error(L, "Fiber limit or memory cap exceeded");
        lua_xmove(L, child->L, 1);
        for (int a = 0; a < fwd_args; ++a) {
            lua_pushvalue(L, 2 + a);
            lua_xmove(L, child->L, 1);
        }
        child->initial_nargs = fwd_args;
    }
    parent->state = WAKA_FIBER_WAITING_GROUP;
    parent->wait_group_id = g->id;
    return lua_yield(L, 0);
}

static int waka_lua_sync(lua_State* L) { return waka_lua_concurrency_group(L, WAKA_GROUP_SYNC); }
static int waka_lua_race(lua_State* L) { return waka_lua_concurrency_group(L, WAKA_GROUP_RACE); }
static int waka_lua_rush(lua_State* L) { return waka_lua_concurrency_group(L, WAKA_GROUP_RUSH); }

static int waka_lua_branch(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaFiber* parent = vm->active_fiber;
    if (!parent) luaL_error(L, "branch requires an active fiber");
    int top = lua_gettop(L);
    if (top < 1 || !lua_isfunction(L, 1)) luaL_error(L, "branch expects function");
    WakaFiber* child = fiber_create(vm, parent->owner, parent->id, 0u, 0u, 0);
    if (!child) luaL_error(L, "Fiber limit or memory cap exceeded");
    lua_pushvalue(L, 1);
    lua_xmove(L, child->L, 1);
    int fwd = top - 1;
    for (int a = 0; a < fwd; ++a) {
        lua_pushvalue(L, 2 + a);
        lua_xmove(L, child->L, 1);
    }
    child->initial_nargs = fwd;
    return 0;
}

static int waka_lua_spawn_detached(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    int top = lua_gettop(L);
    if (top < 1 || !lua_isfunction(L, 1)) luaL_error(L, "spawn_detached expects function");
    WakaFiber* child = fiber_create(vm, WAKA_OWNER_WORLD, 0u, 0u, 0u, 1);
    if (!child) luaL_error(L, "Fiber limit or memory cap exceeded");
    lua_pushvalue(L, 1);
    lua_xmove(L, child->L, 1);
    int fwd = top - 1;
    for (int a = 0; a < fwd; ++a) {
        lua_pushvalue(L, 2 + a);
        lua_xmove(L, child->L, 1);
    }
    child->initial_nargs = fwd;
    lua_pushnumber(L, (double)child->id);
    return 1;
}

static int waka_lua_wait_seconds(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaFiber* f = vm->active_fiber;
    if (!f) luaL_error(L, "wait requires a suspending fiber");
    double sec = luaL_checknumber(L, 1);
    if (!isfinite(sec) || sec < 0.0) luaL_error(L, "wait duration must be finite and non-negative");
    double step = vm->config.fixed_step_seconds > 0.0 ? vm->config.fixed_step_seconds : (1.0 / 60.0);
    uint64_t dticks = (sec <= 0.0) ? 1u : (uint64_t)ceil(sec / step);
    if (dticks == 0u) dticks = 1u;
    f->state = WAKA_FIBER_WAITING_TICK;
    f->wake_tick = vm_now_tick(vm) + dticks;
    return lua_yield(L, 0);
}

static int waka_lua_wait_ticks(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaFiber* f = vm->active_fiber;
    if (!f) luaL_error(L, "wait_ticks requires a suspending fiber");
    double n = luaL_checknumber(L, 1);
    if (!isfinite(n) || n < 0.0) luaL_error(L, "wait_ticks expects non-negative finite number");
    uint64_t dticks = (n < 1.0) ? 1u : (uint64_t)ceil(n);
    f->state = WAKA_FIBER_WAITING_TICK;
    f->wake_tick = vm_now_tick(vm) + dticks;
    return lua_yield(L, 0);
}

static int waka_lua_wait_event(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaFiber* f = vm->active_fiber;
    if (!f) luaL_error(L, "wait_event requires a suspending fiber");
    const char* name = luaL_checkstring(L, 1);
    if (!name || !name[0]) luaL_error(L, "wait_event expects non-empty event name");
    f->state = WAKA_FIBER_WAITING_EVENT;
    snprintf(f->wait_event, sizeof(f->wait_event), "%s", name);
    return lua_yield(L, 0);
}

static int waka_lua_wait_handle(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    WakaFiber* f = vm->active_fiber;
    if (!f) luaL_error(L, "wait_handle requires a suspending fiber");
    WakaWait h = (WakaWait)luaL_checknumber(L, 1);
    if (!h) luaL_error(L, "wait_handle expects non-zero handle");
    f->state = WAKA_FIBER_WAITING_HANDLE;
    f->wait_handle = h;
    return lua_yield(L, 0);
}

static int normalize_mod_path(const char* raw, char* out, size_t out_cap) {
    const char* segs[64];
    size_t seglens[64];
    size_t depth = 0u;
    const char* p = raw;
    if (!raw || !out || out_cap < 2u) return 1;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1u && start[0] == '.') continue;
        if (len == 2u && start[0] == '.' && start[1] == '.') {
            if (depth == 0u) return 1;
            depth--;
            continue;
        }
        if (depth >= 64u) return 1;
        segs[depth] = start;
        seglens[depth] = len;
        depth++;
    }
    size_t pos = 0u;
    for (size_t i = 0; i < depth; ++i) {
        if (i > 0u) {
            if (pos + 1u >= out_cap) return 1;
            out[pos++] = '/';
        }
        if (pos + seglens[i] >= out_cap) return 1;
        memcpy(out + pos, segs[i], seglens[i]);
        pos += seglens[i];
    }
    out[pos] = '\0';
    return pos == 0u ? 1 : 0;
}

static WakaLazyModule* find_lazy_module(WakaVm* vm, const char* name) {
    for (size_t i = 0; i < vm->lazy_count; ++i) {
        if (strcmp(vm->lazy_modules[i].name, name) == 0) return &vm->lazy_modules[i];
    }
    return NULL;
}

static int try_load_module_key(lua_State* L, WakaVm* vm, int mods_idx, const char* key) {
    lua_getfield(L, mods_idx, key);
    if (!lua_isnil(L, -1)) return 1;
    lua_pop(L, 1);

    WakaLazyModule* lm = find_lazy_module(vm, key);
    if (!lm) return 0;
    if (lm->loading) luaL_error(L, "Circular top-level require detected for '%s'", key);
    lm->loading = 1;
    char chunkname[200];
    snprintf(chunkname, sizeof(chunkname), "@%s", lm->name);
    if (luau_load(L, chunkname, (const char*)lm->bytecode, lm->bytecode_size, 0) != 0) {
        lm->loading = 0;
        lua_error(L);
    }
    /* Isolate each lazy package module in its own env inheriting read-only globals
     * (matches Luau's luaL_sandboxthread model without mutating LUA_GLOBALSINDEX). */
    lua_newtable(L);
    lua_newtable(L);
    lua_pushvalue(L, LUA_GLOBALSINDEX);
    lua_setfield(L, -2, "__index");
    lua_setreadonly(L, -1, 1);
    lua_setmetatable(L, -2);
    lua_setfenv(L, -2);
    int call_rc = lua_pcall(L, 0, 1, 0);
    lm->loading = 0;
    if (call_rc != 0) lua_error(L);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, mods_idx, lm->name);
    return 1;
}

static int waka_lua_require(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    const char* name = luaL_checkstring(L, 1);
    lua_getref(L, vm->modules_ref);
    int mods_idx = lua_gettop(L);

    /* 1. Exact alias resolution (e.g. "@pkg/@jsdotlua/shared" -> "shared/src/init.luau") */
    const char* resolved = name;
    for (size_t i = 0; i < vm->alias_count; ++i) {
        if (strcmp(vm->aliases[i].alias, name) == 0) {
            resolved = vm->aliases[i].target;
            break;
        }
    }

    /* 2. Exact match in loaded cache or lazy registry */
    if (try_load_module_key(L, vm, mods_idx, resolved)) {
        lua_remove(L, mods_idx);
        return 1;
    }

    /* 3. Caller-relative "./" or "../" resolution using active chunk source */
    if ((resolved[0] == '.' && resolved[1] == '/') ||
        (resolved[0] == '.' && resolved[1] == '.' && resolved[2] == '/')) {
        lua_Debug ar;
        const char* caller = "";
        if (lua_getinfo(L, 1, "s", &ar) && ar.source) {
            caller = (ar.source[0] == '@' || ar.source[0] == '=') ? (ar.source + 1) : ar.source;
        }
        const char* slash = strrchr(caller, '/');
        char combined[256];
        if (slash) {
            size_t dlen = (size_t)(slash - caller) + 1u;
            if (dlen + strlen(resolved) < sizeof(combined)) {
                memcpy(combined, caller, dlen);
                snprintf(combined + dlen, sizeof(combined) - dlen, "%s", resolved);
            } else {
                combined[0] = '\0';
            }
        } else {
            snprintf(combined, sizeof(combined), "%s", resolved);
        }
        char norm[256];
        if (combined[0] && normalize_mod_path(combined, norm, sizeof(norm)) == 0) {
            static const char* const exts[] = { "", ".luau", "/init.luau", ".lua", "/init.lua", ".waka" };
            for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); ++e) {
                char cand[256];
                snprintf(cand, sizeof(cand), "%s%s", norm, exts[e]);
                if (try_load_module_key(L, vm, mods_idx, cand)) {
                    lua_remove(L, mods_idx);
                    return 1;
                }
            }
        }
    }

    /* 4. Legacy flat relative fallback: "./enemy" -> "enemy" or "enemy.waka" */
    const char* bare = resolved;
    if (bare[0] == '.' && bare[1] == '/') bare += 2;
    if (bare != resolved && try_load_module_key(L, vm, mods_idx, bare)) {
        lua_remove(L, mods_idx);
        return 1;
    }
    char with_ext[256];
    size_t blen = strlen(bare);
    if (blen + 12u < sizeof(with_ext)) {
        static const char* const exts[] = { ".waka", ".luau", "/init.luau" };
        for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); ++e) {
            snprintf(with_ext, sizeof(with_ext), "%s%s", bare, exts[e]);
            if (try_load_module_key(L, vm, mods_idx, with_ext)) {
                lua_remove(L, mods_idx);
                return 1;
            }
        }
    }
    luaL_error(L, "Module '%s' is not loaded", name);
    return 0;
}

/* ---------- Bound C99 thunk dispatch bridge ---------- */

static int marshal_bound_args(lua_State* L, int base, int argc, WakaBindValue* args) {
    memset(args, 0, sizeof(WakaBindValue) * (size_t)argc);
    for (int i = 0; i < argc; ++i) {
        int sidx = base + i;
        int t = lua_type(L, sidx);
        if (t == LUA_TNIL) {
            args[i].kind = WAKA_VAL_NIL;
        } else if (t == LUA_TBOOLEAN) {
            args[i].kind = WAKA_VAL_BOOL;
            args[i].as.boolean = lua_toboolean(L, sidx);
        } else if (t == LUA_TNUMBER) {
            args[i].kind = WAKA_VAL_NUMBER;
            args[i].as.number = lua_tonumber(L, sidx);
        } else if (t == LUA_TSTRING) {
            size_t len = 0;
            const char* s = lua_tolstring(L, sidx, &len);
            args[i].kind = WAKA_VAL_STRING;
            args[i].as.string.data = s;
            args[i].as.string.length = len;
        } else if (t == LUA_TTABLE) {
            lua_getfield(L, sidx, "__entity");
            if (lua_isnumber(L, -1)) {
                double entity = lua_tonumber(L, -1);
                if (!isfinite(entity) || entity < 0.0 || entity > 4294967295.0 || floor(entity) != entity) {
                    lua_pop(L, 1); return 1;
                }
                args[i].kind = WAKA_VAL_ENTITY;
                args[i].as.entity = (WakaEntity)lua_tonumber(L, -1);
                lua_pop(L, 1);
                continue;
            }
            lua_pop(L, 1);
            lua_getfield(L, sidx, "guid");
            if (lua_isstring(L, -1)) {
                const char* gs = lua_tostring(L, -1);
                const char* dash = strchr(gs, '-');
                if (dash && dash != gs && dash[1] != '\0' && (size_t)(dash - gs) <= 16u && strlen(dash + 1) <= 16u) {
                    char* e1 = NULL; char* e2 = NULL;
                    unsigned long long hi = strtoull(gs, &e1, 16);
                    unsigned long long lo = strtoull(dash + 1, &e2, 16);
                    if (e1 == dash && e2 && *e2 == '\0') {
                        args[i].kind = WAKA_VAL_GUID;
                        args[i].as.guid.hi = (uint64_t)hi;
                        args[i].as.guid.lo = (uint64_t)lo;
                        lua_pop(L, 1);
                        continue;
                    }
                }
            }
            lua_pop(L, 1);
            lua_getfield(L, sidx, "guid_lo");
            if (lua_isnumber(L, -1)) {
                double lo = lua_tonumber(L, -1);
                if (!isfinite(lo) || lo < 0.0 || lo > 9007199254740991.0 || floor(lo) != lo) {
                    lua_pop(L, 1); return 1;
                }
                args[i].kind = WAKA_VAL_GUID;
                args[i].as.guid.lo = (uint64_t)lo;
                lua_pop(L, 1);
                lua_getfield(L, sidx, "guid_hi");
                double hi = lua_tonumber(L, -1);
                if (!lua_isnumber(L, -1) || !isfinite(hi) || hi < 0.0 || hi > 9007199254740991.0 || floor(hi) != hi) {
                    lua_pop(L, 1); return 1;
                }
                args[i].as.guid.hi = (uint64_t)hi;
                lua_pop(L, 1);
                continue;
            }
            lua_pop(L, 1);
            lua_getfield(L, sidx, "x");
            if (lua_isnumber(L, -1)) {
                float x = (float)lua_tonumber(L, -1); lua_pop(L, 1);
                lua_getfield(L, sidx, "y"); float y = (float)lua_tonumber(L, -1); lua_pop(L, 1);
                lua_getfield(L, sidx, "z");
                if (lua_isnumber(L, -1)) {
                    float z = (float)lua_tonumber(L, -1); lua_pop(L, 1);
                    args[i].kind = WAKA_VAL_VEC3;
                    args[i].as.vec3.x = x; args[i].as.vec3.y = y; args[i].as.vec3.z = z;
                } else {
                    lua_pop(L, 1);
                    args[i].kind = WAKA_VAL_VEC2;
                    args[i].as.vec2.x = x; args[i].as.vec2.y = y;
                }
                continue;
            }
            lua_pop(L, 1);
            args[i].kind = WAKA_VAL_NIL;
        }
    }
    return 0;
}

typedef union WakaRecordStorage { double align; unsigned char bytes[WAKA_BIND_RECORD_MAX_BYTES]; } WakaRecordStorage;

static const WakaBindRecordDesc* bind_record(WakaVm* vm, uint32_t id, const char* name) {
    for (size_t i = 0; i < vm->binding_record_count; ++i) {
        const WakaBindRecordDesc* d = &vm->binding_records[i];
        if (name ? strcmp(d->name, name) == 0 : d->type_id == id) return d;
    }
    return NULL;
}

static int bind_read_field(WakaVm* vm, lua_State* L, int idx, const char* type,
                           void* dst, size_t size, unsigned depth);
static int bind_read_record(WakaVm* vm, lua_State* L, int idx, const WakaBindRecordDesc* desc,
                            void* dst, unsigned depth) {
    if (!desc || depth > 8u || !lua_istable(L, idx) || desc->size > WAKA_BIND_RECORD_MAX_BYTES) return 1;
    idx = lua_absindex(L, idx);
    memset(dst, 0, desc->size);
    for (size_t i = 0; i < desc->field_count; ++i) {
        const WakaBindRecordField* f = &desc->fields[i];
        lua_pushstring(L, f->name); lua_rawget(L, idx);
        int rc = bind_read_field(vm, L, -1, f->type, (unsigned char*)dst + f->offset, f->size, depth + 1u);
        lua_pop(L, 1);
        if (rc) return rc;
    }
    return 0;
}

static int bind_read_field(WakaVm* vm, lua_State* L, int idx, const char* type,
                           void* dst, size_t size, unsigned depth) {
    idx = lua_absindex(L, idx);
    double n = lua_tonumber(L, idx);
    if (!strcmp(type, "boolean")) {
        if (!lua_isboolean(L, idx) || size != sizeof(int)) return 1;
        int v = lua_toboolean(L, idx); memcpy(dst, &v, size); return 0;
    }
#define BIND_READ_NUMBER(label, ctype, minimum, maximum, integral) \
    if (!strcmp(type, label)) { \
        if (lua_type(L, idx) != LUA_TNUMBER || !isfinite(n) || n < (minimum) || n > (maximum) || \
            ((integral) && floor(n) != n) || size != sizeof(ctype)) return 1; \
        ctype v = (ctype)n; memcpy(dst, &v, size); return 0; \
    }
    BIND_READ_NUMBER("number", double, -DBL_MAX, DBL_MAX, 0)
    BIND_READ_NUMBER("f32", float, -FLT_MAX, FLT_MAX, 0)
    BIND_READ_NUMBER("i32", int32_t, -2147483648.0, 2147483647.0, 1)
    BIND_READ_NUMBER("u32", uint32_t, 0.0, 4294967295.0, 1)
    BIND_READ_NUMBER("u64", uint64_t, 0.0, 9007199254740991.0, 1)
#undef BIND_READ_NUMBER
    if (!strcmp(type, "string")) {
        if (lua_type(L, idx) != LUA_TSTRING || size != sizeof(const char*)) return 1;
        size_t length = 0;
        const char* v = lua_tolstring(L, idx, &length);
        if (memchr(v, 0, length)) return 1;
        memcpy(dst, &v, size); return 0;
    }
    if (!strcmp(type, "vec2") || !strcmp(type, "vec3") || !strcmp(type, "vec4") || !strcmp(type, "quat")) {
        unsigned count = !strcmp(type, "vec2") ? 2u : (!strcmp(type, "vec3") ? 3u : 4u);
        float values[4];
        if (!lua_istable(L, idx) || size != count * sizeof(float)) return 1;
        idx = lua_absindex(L, idx);
        const char* names[] = {"x", "y", "z", "w"};
        for (unsigned i = 0; i < count; ++i) {
            lua_pushstring(L, names[i]); lua_rawget(L, idx);
            int rc = bind_read_field(vm, L, -1, "f32", &values[i], sizeof(float), depth);
            lua_pop(L, 1);
            if (rc) return rc;
        }
        memcpy(dst, values, size); return 0;
    }
    if (!strcmp(type, "Entity")) {
        if (!lua_istable(L, idx)) return 1;
        lua_pushstring(L, "__entity"); lua_rawget(L, idx);
        int rc = bind_read_field(vm, L, -1, "u32", dst, size, depth);
        lua_pop(L, 1); return rc;
    }
    const WakaBindRecordDesc* nested = bind_record(vm, 0u, type);
    return nested && nested->size == size ? bind_read_record(vm, L, idx, nested, dst, depth) : 1;
}

static int bind_marshal_records(WakaVm* vm, WakaBoundEntry* entry, lua_State* L, int base,
                                int argc, WakaBindValue* args, WakaRecordStorage* storage) {
    if (marshal_bound_args(L, base, argc, args)) return 1;
    for (size_t i = 0; i < vm->binding_record_arg_count; ++i) {
        const WakaBindRecordArg* a = &vm->binding_record_args[i];
        if (strcmp(a->qualified_name, entry->desc.qualified_name) || a->argument_index >= (unsigned)argc) continue;
        unsigned k = a->argument_index;
        if (lua_isnil(L, base + (int)k)) continue; /* thunk validates optionality */
        const WakaBindRecordDesc* d = bind_record(vm, a->type_id, NULL);
        if (bind_read_record(vm, L, base + (int)k, d, storage[k].bytes, 0u)) return 1;
        args[k].kind = WAKA_VAL_STRUCT;
        args[k].as.structure.type_id = d->type_id;
        args[k].as.structure.data = storage[k].bytes;
        args[k].as.structure.size = d->size;
    }
    return 0;
}

static int bind_push_field(WakaVm* vm, lua_State* L, const char* type, const void* src, size_t size, unsigned depth);
static int bind_push_record(WakaVm* vm, lua_State* L, const WakaBindRecordDesc* d, const void* src, unsigned depth) {
    if (!d || !src || depth > 8u) return 1;
    lua_createtable(L, 0, (int)d->field_count);
    for (size_t i = 0; i < d->field_count; ++i) {
        const WakaBindRecordField* f = &d->fields[i];
        if (bind_push_field(vm, L, f->type, (const unsigned char*)src + f->offset, f->size, depth + 1u)) {
            lua_pop(L, 1); return 1;
        }
        lua_setfield(L, -2, f->name);
    }
    return 0;
}
static int bind_push_field(WakaVm* vm, lua_State* L, const char* type, const void* src, size_t size, unsigned depth) {
#define BIND_PUSH_NUMBER(label, ctype) \
    if (!strcmp(type, label) && size == sizeof(ctype)) { ctype v; memcpy(&v, src, size); lua_pushnumber(L, (double)v); return 0; }
    BIND_PUSH_NUMBER("number", double)
    BIND_PUSH_NUMBER("f32", float)
    BIND_PUSH_NUMBER("i32", int32_t)
    BIND_PUSH_NUMBER("u32", uint32_t)
    BIND_PUSH_NUMBER("u64", uint64_t)
#undef BIND_PUSH_NUMBER
    if (!strcmp(type, "boolean") && size == sizeof(int)) { int v; memcpy(&v, src, size); lua_pushboolean(L, v); return 0; }
    if (!strcmp(type, "string") && size == sizeof(const char*)) { const char* v; memcpy(&v, src, size); lua_pushstring(L, v ? v : ""); return 0; }
    if (!strcmp(type, "vec2") || !strcmp(type, "vec3") || !strcmp(type, "vec4") || !strcmp(type, "quat")) {
        unsigned count = !strcmp(type, "vec2") ? 2u : (!strcmp(type, "vec3") ? 3u : 4u);
        float v[4];
        if (size != count * sizeof(float)) return 1;
        memcpy(v, src, size);
        const char* names[] = {"x", "y", "z", "w"};
        lua_createtable(L, 0, (int)count);
        for (unsigned i = 0; i < count; ++i) { lua_pushnumber(L, v[i]); lua_setfield(L, -2, names[i]); }
        return 0;
    }
    if (!strcmp(type, "Entity") && size == sizeof(WakaEntity)) {
        WakaEntity v; memcpy(&v, src, size);
        lua_createtable(L, 0, 1); lua_pushnumber(L, v); lua_setfield(L, -2, "__entity"); return 0;
    }
    const WakaBindRecordDesc* nested = bind_record(vm, 0u, type);
    return nested && nested->size == size ? bind_push_record(vm, L, nested, src, depth) : 1;
}

int waka_vm_set_binding_records(WakaVm* vm, const WakaBindRecordDesc* records, size_t count,
                                const WakaBindRecordArg* arguments, size_t argument_count) {
    if (!vm || (count && !records) || (argument_count && !arguments)) return 1;
    for (size_t i = 0; i < count; ++i) {
        const WakaBindRecordDesc* d = &records[i];
        if (!d->name || !d->type_id || !d->size || d->size > WAKA_BIND_RECORD_MAX_BYTES || d->field_count > 32u ||
            (d->field_count && !d->fields)) return 1;
        for (size_t j = 0; j < d->field_count; ++j) {
            const WakaBindRecordField* f = &d->fields[j];
            if (!f->name || !f->type || f->offset > d->size || f->size > d->size - f->offset) return 1;
        }
    }
    vm->binding_records = records; vm->binding_record_count = count;
    vm->binding_record_args = arguments; vm->binding_record_arg_count = argument_count;
    return 0;
}

static void tx_op_run_deferred(void* user, size_t binding_index, int64_t args_ref) {
    WakaVm* vm = (WakaVm*)user;
    lua_State* L = vm->state;
    if (!L || binding_index >= vm->binding_count || args_ref == LUA_NOREF) return;
    WakaBoundEntry* entry = &vm->bindings[binding_index];
    lua_getref(L, (int)args_ref);
    lua_getfield(L, -1, "n");
    int argc = (int)lua_tointeger(L, -1);
    lua_pop(L, 1);
    if (argc < 0) argc = 0;
    if (argc > 16) argc = 16;
    int tbl = lua_gettop(L);
    int base = tbl;
    for (int k = 1; k <= argc; ++k) lua_rawgeti(L, tbl, k);
    WakaBindValue args[16];
    WakaRecordStorage storage[16];
    if (bind_marshal_records(vm, entry, L, base + 1, argc, args, storage)) return;
    lua_settop(L, tbl - 1); /* pop marshalled args + the captured table */
    WakaBindValue out;
    memset(&out, 0, sizeof(out));
    (void)entry->desc.thunk(&entry->ctx, args, (size_t)argc, &out);
}

static int waka_lua_bound_dispatch(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    size_t idx = (size_t)lua_tointeger(L, lua_upvalueindex(1));
    if (idx >= vm->binding_count) luaL_error(L, "Invalid binding descriptor");
    WakaBoundEntry* entry = &vm->bindings[idx];
    /* A write without an undo adapter is immediate-only. Reject before the
     * thunk runs, so a failed transaction cannot leave unjournaled host state. */
    if (entry->desc.effect == WAKA_EFFECT_WRITE && !entry->desc.undo &&
        waka_tx_depth(vm->tx) != 0u)
        luaL_error(L, "Bound native '%s' has no transactional undo adapter", entry->desc.qualified_name);
    int argc = lua_gettop(L);
    if (argc > 16) luaL_error(L, "Too many arguments to bound native");
    WakaBindValue args[16];
    WakaRecordStorage storage[16];
    if (bind_marshal_records(vm, entry, L, 1, argc, args, storage) != 0)
        luaL_error(L, "Bound native '%s': invalid argument value or native record", entry->desc.qualified_name);
    if (entry->desc.effect == WAKA_EFFECT_DEFERRED) {
        /* Queue the call; the thunk runs only at the outermost commit (SEED §7.2). */
        lua_createtable(L, argc, 1);
        int tbl = lua_gettop(L);
        lua_pushinteger(L, argc); lua_setfield(L, tbl, "n");
        for (int k = 1; k <= argc; ++k) { lua_pushvalue(L, k); lua_rawseti(L, tbl, k); }
        int ref = lua_ref(L, tbl);
        lua_pop(L, 1);
        if (waka_tx_queue_deferred(vm->tx, idx, (int64_t)ref) != 0) {
            lua_unref(L, ref);
            luaL_error(L, "Out of memory queueing deferred effect");
        }
        return 0;
    }
    WakaBindValue out;
    memset(&out, 0, sizeof(out));
    vm->stat_native_calls++;
    vm_profile(vm, "waka_native_call", 1);
    WakaBindStatus st = entry->desc.thunk(&entry->ctx, args, (size_t)argc, &out);
    vm_profile(vm, "waka_native_call", 0);
    if (st != WAKA_BIND_OK)
        luaL_error(L, "Bound native '%s' failed (%d)", entry->desc.qualified_name, (int)st);
    if (entry->desc.effect == WAKA_EFFECT_WRITE) {
        uint64_t token = 0u;
        if (waka_tx_record_native(vm->tx, idx, &token) != 0)
            luaL_error(L, "Out of memory recording native undo");
    }
    if (entry->desc.effect == WAKA_EFFECT_SUSPENDS && out.kind == WAKA_VAL_WAIT) {
        WakaFiber* f = vm->active_fiber;
        if (!f) luaL_error(L, "Suspending native '%s' requires a fiber", entry->desc.qualified_name);
        f->state = WAKA_FIBER_WAITING_HANDLE;
        f->wait_handle = out.as.wait;
        return lua_yield(L, 0);
    }
    if (out.kind == WAKA_VAL_NIL) return 0;
    if (out.kind == WAKA_VAL_BOOL) { lua_pushboolean(L, out.as.boolean); return 1; }
    if (out.kind == WAKA_VAL_NUMBER) { lua_pushnumber(L, out.as.number); return 1; }
    if (out.kind == WAKA_VAL_STRING) { lua_pushlstring(L, out.as.string.data, out.as.string.length); return 1; }
    if (out.kind == WAKA_VAL_ENTITY) {
        lua_createtable(L, 0, 1);
        lua_pushnumber(L, (double)out.as.entity);
        lua_setfield(L, -2, "__entity");
        return 1;
    }
    if (out.kind == WAKA_VAL_GUID) {
        char ghex[40];
        snprintf(ghex, sizeof(ghex), "%016llx-%016llx", (unsigned long long)out.as.guid.hi, (unsigned long long)out.as.guid.lo);
        lua_createtable(L, 0, 3);
        lua_pushstring(L, ghex); lua_setfield(L, -2, "guid");
        lua_pushnumber(L, (double)out.as.guid.lo); lua_setfield(L, -2, "guid_lo");
        lua_pushnumber(L, (double)out.as.guid.hi); lua_setfield(L, -2, "guid_hi");
        return 1;
    }
    if (out.kind == WAKA_VAL_VEC2) {
        lua_createtable(L, 0, 2);
        lua_pushnumber(L, (double)out.as.vec2.x); lua_setfield(L, -2, "x");
        lua_pushnumber(L, (double)out.as.vec2.y); lua_setfield(L, -2, "y");
        return 1;
    }
    if (out.kind == WAKA_VAL_VEC3) {
        lua_createtable(L, 0, 3);
        lua_pushnumber(L, (double)out.as.vec3.x); lua_setfield(L, -2, "x");
        lua_pushnumber(L, (double)out.as.vec3.y); lua_setfield(L, -2, "y");
        lua_pushnumber(L, (double)out.as.vec3.z); lua_setfield(L, -2, "z");
        return 1;
    }
    if (out.kind == WAKA_VAL_STRUCT) {
        const WakaBindRecordDesc* d = bind_record(vm, out.as.structure.type_id, NULL);
        if (!d || d->size != out.as.structure.size || bind_push_record(vm, L, d, out.as.structure.data, 0u))
            luaL_error(L, "Missing or invalid native record descriptor");
        return 1;
    }
    return 0;
}

/* ---------- VM creation, sandbox setup, and destruction ---------- */

static int vm_init_protected(lua_State* L) {
    WakaVm* vm = (WakaVm*)lua_touserdata(L, 1);
    lua_callbacks(L)->userdata = vm;

    luaL_openlibs(L);

    /* Strip sandbox-forbidden globals and non-deterministic RNG (SEED §9, §13). */
    static const char* const forbidden[] = { "io", "os", "debug", "loadstring", "getfenv", "setfenv", "_G" };
    for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); ++i) {
        lua_pushnil(L);
        lua_setglobal(L, forbidden[i]);
    }
    lua_getglobal(L, "math");
    if (lua_istable(L, -1)) {
        lua_pushnil(L); lua_setfield(L, -2, "random");
        lua_pushnil(L); lua_setfield(L, -2, "randomseed");
    }
    lua_pop(L, 1);

    /* Install Waka runtime intrinsics. */
    lua_pushcclosurek(L, waka_lua_scope_run, "__waka_scope_run", 0, waka_lua_scope_run_cont);
    lua_setglobal(L, "__waka_scope_run");
    lua_pushcfunction(L, waka_lua_scope_enter, "__waka_scope_enter");
    lua_setglobal(L, "__waka_scope_enter");
    lua_pushcfunction(L, waka_lua_defer, "__waka_defer");
    lua_setglobal(L, "__waka_defer");
    lua_pushcfunction(L, waka_lua_scope_exit, "__waka_scope_exit");
    lua_setglobal(L, "__waka_scope_exit");
    lua_pushcfunction(L, waka_lua_sync, "__waka_sync");
    lua_setglobal(L, "__waka_sync");
    lua_pushcfunction(L, waka_lua_race, "__waka_race");
    lua_setglobal(L, "__waka_race");
    lua_pushcfunction(L, waka_lua_rush, "__waka_rush");
    lua_setglobal(L, "__waka_rush");
    lua_pushcfunction(L, waka_lua_branch, "__waka_branch");
    lua_setglobal(L, "__waka_branch");
    lua_pushcfunction(L, waka_lua_try, "__waka_try");
    lua_setglobal(L, "__waka_try");
    lua_pushcfunction(L, waka_lua_fail, "fail");
    lua_setglobal(L, "fail");
    lua_pushcfunction(L, waka_lua_component, "__waka_component");
    lua_setglobal(L, "__waka_component");
    lua_pushcfunction(L, waka_lua_field, "__waka_field");
    lua_setglobal(L, "__waka_field");
    lua_pushcfunction(L, waka_lua_require, "require");
    lua_setglobal(L, "require");

    /* Built-in scheduler primitives in registry module "@waka" and default "@sage". */
    lua_newtable(L);
    vm->modules_ref = lua_ref(L, -1);
    lua_pop(L, 1);
    lua_newtable(L);
    vm->components_ref = lua_ref(L, -1);
    lua_pop(L, 1);

    lua_getref(L, vm->modules_ref);
    lua_newtable(L);
    lua_pushcfunction(L, waka_lua_wait_seconds, "wait"); lua_setfield(L, -2, "wait");
    lua_pushcfunction(L, waka_lua_wait_ticks, "wait_ticks"); lua_setfield(L, -2, "wait_ticks");
    lua_pushcfunction(L, waka_lua_wait_event, "wait_event"); lua_setfield(L, -2, "wait_event");
    lua_pushcfunction(L, waka_lua_wait_handle, "wait_handle"); lua_setfield(L, -2, "wait_handle");
    lua_pushcfunction(L, waka_lua_spawn_detached, "spawn_detached"); lua_setfield(L, -2, "spawn_detached");
    lua_newtable(L);
    lua_pushcfunction(L, waka_lua_wait_event, "await"); lua_setfield(L, -2, "await");
    lua_setfield(L, -2, "events");
    lua_setfield(L, -2, "@sage");
    lua_pop(L, 1);

    /* Tagged userdata metatable for engine-backed component proxies. */
    lua_newtable(L);
    lua_pushcfunction(L, waka_comp_index, "__index"); lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, waka_comp_newindex, "__newindex"); lua_setfield(L, -2, "__newindex");
    lua_pushstring(L, "WakaComponent"); lua_setfield(L, -2, "__type");
    lua_pushstring(L, "WakaComponent"); lua_setfield(L, -2, "__metatable");
    lua_setreadonly(L, -1, 1);
    lua_setuserdatametatable(L, WAKA_COMP_UD_TAG);

    logged_install(vm, L);

    luaL_sandbox(L);
    lua_callbacks(L)->userdata = vm;
    lua_callbacks(L)->interrupt = waka_vm_interrupt;
    return 0;
}

WakaVm* waka_vm_create(const WakaHostOps* h, size_t cap) {
    if (!h || h->abi_version != WAKA_ABI_VERSION || h->struct_size < sizeof(*h)
        || !h->alloc || !h->realloc || !h->free || cap < sizeof(WakaVm)) return NULL;
    WakaVm* vm = (WakaVm*)h->alloc(sizeof(WakaVm), h->user);
    if (!vm) return NULL;
    memset(vm, 0, sizeof(*vm));
    vm->host = *h;
    vm->cap = cap;
    vm->used = sizeof(WakaVm);
    vm->modules_ref = LUA_NOREF;
    vm->components_ref = LUA_NOREF;
    vm->config.abi_version = WAKA_ABI_VERSION;
    vm->config.struct_size = sizeof(WakaVmConfig);
    vm->config.fixed_step_seconds = 1.0 / 60.0;
    vm->config.max_instructions_per_step = 100000u;
    vm->config.max_fibers = 4096u;

    vm->state = lua_newstate(vm_lua_alloc, vm);
    if (!vm->state) { h->free(vm, h->user); return NULL; }
    if (lua_cpcall(vm->state, vm_init_protected, vm) != 0) {
        waka_vm_destroy(vm);
        return NULL;
    }
    vm->pool = waka_pool_create(h, cap);
    if (!vm->pool) {
        waka_vm_destroy(vm);
        return NULL;
    }
    WakaTxOps tx_ops = { vm, tx_op_undo_field, tx_op_undo_native, tx_op_destroy_spawn,
                         tx_op_apply_despawn, tx_op_run_deferred, tx_op_drop_ref, tx_op_undo_container };
    vm->tx = waka_tx_create(h, &tx_ops);
    if (!vm->tx) {
        waka_vm_destroy(vm);
        return NULL;
    }
    return vm;
}

void waka_vm_destroy(WakaVm* vm) {
    if (!vm) return;
    WakaHostOps h = vm->host;
    for (size_t i = 0; i < vm->fiber_count; ++i) {
        fiber_free_resources(vm, vm->fibers[i]);
        waka_rt_free(vm, vm->fibers[i], sizeof(WakaFiber));
    }
    waka_rt_free(vm, vm->fibers, vm->fiber_cap * sizeof(WakaFiber*));
    for (size_t i = 0; i < vm->group_count; ++i) group_free(vm, vm->groups[i]);
    waka_rt_free(vm, vm->groups, vm->group_cap * sizeof(WakaGroup*));
    waka_rt_free(vm, vm->fixed_hooks, vm->fixed_cap * sizeof(WakaFixedHook));
    waka_rt_free(vm, vm->events, vm->event_cap * sizeof(WakaEventItem));
    waka_rt_free(vm, vm->bindings, vm->binding_cap * sizeof(WakaBoundEntry));
    for (size_t i = 0; i < vm->container_count; ++i) {
        logged_clear_storage(vm, vm->containers[i]);
        waka_rt_free(vm, vm->containers[i], sizeof(WakaLoggedContainer));
    }
    waka_rt_free(vm, vm->containers, vm->container_cap * sizeof(void*));
    vm->containers = NULL; vm->container_count = vm->container_cap = 0;
    for (size_t i = 0; i < vm->module_count; ++i) module_info_free(vm, &vm->modules[i]);
    waka_rt_free(vm, vm->modules, vm->module_cap * sizeof(WakaModuleInfo));
    vm->modules = NULL; vm->module_count = vm->module_cap = 0;
    waka_rt_free(vm, vm->dbg_bps, vm->dbg_bp_cap * sizeof(WakaBreakpoint));
    vm->dbg_bps = NULL; vm->dbg_bp_count = vm->dbg_bp_cap = 0;
    for (size_t i = 0; i < vm->lazy_count; ++i) {
        waka_rt_free(vm, vm->lazy_modules[i].bytecode, vm->lazy_modules[i].bytecode_size);
    }
    waka_rt_free(vm, vm->lazy_modules, vm->lazy_cap * sizeof(WakaLazyModule));
    vm->lazy_modules = NULL; vm->lazy_count = vm->lazy_cap = 0;
    waka_rt_free(vm, vm->aliases, vm->alias_cap * sizeof(WakaModuleAlias));
    vm->aliases = NULL; vm->alias_count = vm->alias_cap = 0;
    if (vm->state) {
        for (size_t i = 0; i < vm->pkg_task_count; ++i) {
            if (vm->pkg_tasks[i].fn_ref != LUA_NOREF) lua_unref(vm->state, vm->pkg_tasks[i].fn_ref);
            if (vm->pkg_tasks[i].args_ref != LUA_NOREF) lua_unref(vm->state, vm->pkg_tasks[i].args_ref);
        }
    }
    waka_rt_free(vm, vm->pkg_tasks, vm->pkg_task_cap * sizeof(WakaPkgTask));
    vm->pkg_tasks = NULL; vm->pkg_task_count = vm->pkg_task_cap = 0;
    scope_stack_destroy(vm, vm->state, &vm->main_scopes);
    if (vm->tx) waka_tx_destroy(vm->tx); /* drops deferred refs while state is live */
    if (vm->state) lua_close(vm->state);
    if (vm->pool) waka_pool_destroy(vm->pool);
    h.free(vm, h.user);
}

int waka_vm_configure(WakaVm* vm, const WakaVmConfig* cfg) {
    if (!vm || !cfg || cfg->abi_version != WAKA_ABI_VERSION || cfg->struct_size < sizeof(*cfg)) return 1;
    if (cfg->fixed_step_seconds > 0.0 && isfinite(cfg->fixed_step_seconds))
        vm->config.fixed_step_seconds = cfg->fixed_step_seconds;
    if (cfg->max_instructions_per_step > 0u)
        vm->config.max_instructions_per_step = cfg->max_instructions_per_step;
    if (cfg->max_fibers > 0u)
        vm->config.max_fibers = cfg->max_fibers;
    return 0;
}

size_t waka_vm_memory(const WakaVm* vm) { return vm ? (vm->used + waka_pool_memory(vm->pool) + waka_tx_memory(vm->tx)) : 0u; }

/* ---------- Direct execution (W0/W1) & module loading (W3) ---------- */

struct RunInput { WakaVm* vm; const char* name; const void* data; size_t size; int store_module; };

static int run_protected(lua_State* L) {
    const struct RunInput* input = (const struct RunInput*)lua_touserdata(L, 1);
    WakaVm* vm = input->vm;
    vm->active_fiber = NULL;
    vm->active_budget_enforced = 1;
    vm->main_budget_remaining = vm->config.max_instructions_per_step;
    char chunkname[200];
    if (input->name && input->name[0]) {
        if (input->name[0] == '@' || input->name[0] == '=') snprintf(chunkname, sizeof(chunkname), "%s", input->name);
        else snprintf(chunkname, sizeof(chunkname), "@%s", input->name);
    } else {
        snprintf(chunkname, sizeof(chunkname), "@W0");
    }
    if (luau_load(L, chunkname, (const char*)input->data, input->size, 0))
        lua_error(L);
    lua_call(L, 0, input->store_module ? 1 : 0);
    if (input->store_module) {
        lua_getref(L, vm->modules_ref);
        lua_pushvalue(L, -2);
        lua_setfield(L, -2, input->name);
        lua_pop(L, 2);
    }
    vm->active_budget_enforced = 0;
    return 0;
}

int waka_vm_run(WakaVm* vm, const void* data, size_t size, char* error, size_t error_size) {
    if (!vm || !data || !size) return 1;
    struct RunInput input = { vm, "W0", data, size, 0 };
    int result = lua_cpcall(vm->state, run_protected, &input);
    vm->active_budget_enforced = 0;
    if (error && error_size) {
        const char* message = result ? lua_tostring(vm->state, -1) : "";
        snprintf(error, error_size, "%s", message ? message : "VM error");
    }
    lua_settop(vm->state, 0);
    return result;
}

int waka_vm_run_container(WakaVm* vm, const void* data, size_t size, const WakaContainerPolicy* policy, char* error, size_t error_size) {
    WakaContainerView view;
    int result = waka_container_validate(data, size, policy, &view);
    if (result) {
        if (error && error_size)
            snprintf(error, error_size, "W500%d: %s", result,
                     result == 1 ? "Malformed SAGEWAK1 container"
                                 : result == 2 ? "Incompatible SAGEWAK1 container"
                                               : "Binding or dependency drift");
        return -result;
    }
    return waka_vm_run(vm, view.code, view.code_size, error, error_size);
}

int waka_vm_load_module(WakaVm* vm, const char* name, const void* data, size_t size, char* error, size_t error_size) {
    if (!vm || !name || !name[0] || !data || !size) return 1;
    struct RunInput input = { vm, name, data, size, 1 };
    int result = lua_cpcall(vm->state, run_protected, &input);
    vm->active_budget_enforced = 0;
    if (error && error_size) {
        const char* message = result ? lua_tostring(vm->state, -1) : "";
        snprintf(error, error_size, "%s", message ? message : "VM module load error");
    }
    lua_settop(vm->state, 0);
    return result;
}

static void parse_dbug_path(const char* json, size_t len, char* out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!json || len < 10u) return;
    const char* key = "\"path\":\"";
    size_t klen = strlen(key);
    for (size_t i = 0; i + klen < len; ++i) {
        if (memcmp(json + i, key, klen) == 0) {
            size_t p = i + klen, o = 0;
            while (p < len && json[p] != '"' && o + 1u < cap) {
                if (json[p] == '\\' && p + 1u < len) p++;
                out[o++] = json[p++];
            }
            out[o] = '\0';
            return;
        }
    }
}

int waka_vm_load_container(WakaVm* vm, const char* name, const void* data, size_t size, const WakaContainerPolicy* policy, char* error, size_t error_size) {
    WakaContainerView view;
    int result = waka_container_validate(data, size, policy, &view);
    if (result) {
        if (error && error_size)
            snprintf(error, error_size, "W500%d: %s", result,
                     result == 1 ? "Malformed SAGEWAK1 container"
                                 : result == 2 ? "Incompatible SAGEWAK1 container"
                                               : "Binding or dependency drift");
        return -result;
    }
    /* Register schemas into VM-owned component pool (SCHM + optional META). */
    if (vm && vm->pool && waka_pool_register_container(vm->pool, data, size) < 0) {
        if (error && error_size)
            snprintf(error, error_size, "Failed to register container schemas in component pool");
        return -1;
    }
    /* Notify host schema sink if container carries non-empty SCHM chunk. */
    if (vm && vm->host.schemas && vm->host.schemas->register_schema) {
        const unsigned char* b = (const unsigned char*)data;
        uint32_t count = (uint32_t)b[12] | ((uint32_t)b[13] << 8) | ((uint32_t)b[14] << 16) | ((uint32_t)b[15] << 24);
        for (uint32_t i = 0; i < count; ++i) {
            const unsigned char* row = b + 16u + 24u * i;
            if (memcmp(row, "SCHM", 4) == 0) {
                uint64_t off = 0, len = 0;
                for (unsigned k = 0; k < 8; ++k) {
                    off |= (uint64_t)row[8 + k] << (8u * k);
                    len |= (uint64_t)row[16 + k] << (8u * k);
                }
                if (len > 2u) vm->host.schemas->register_schema(vm->host.user, b + off, (size_t)len);
            }
        }
    }
    int rc = waka_vm_load_module(vm, name, view.code, view.code_size, error, error_size);
    if (rc == 0) {
        WakaModuleInfo* mi = module_info_get(vm, name);
        if (mi) {
            size_t fnhs_len = 0; const unsigned char* fnhs = find_chunk_payload(data, size, "FNHS", &fnhs_len);
            parse_fnhs(vm, mi, (const char*)fnhs, fnhs_len);
            size_t schm_len = 0; const unsigned char* schm = find_chunk_payload(data, size, "SCHM", &schm_len);
            first_schema_name((const char*)schm, schm_len, mi->schema_name, sizeof(mi->schema_name));
            size_t dbug_len = 0; const unsigned char* dbug = find_chunk_payload(data, size, "DBUG", &dbug_len);
            parse_dbug_path((const char*)dbug, dbug_len, mi->source_path, sizeof(mi->source_path));
        }
    }
    return rc;
}

/* ---------- Registering W2 C99 bindings into "@<root>" module ---------- */

struct BindRegInput {
    WakaVm* vm;
    const WakaBindFnDesc* descs;
    size_t count;
    const WakaBindContext* ctx;
};

static int register_bindings_protected(lua_State* L) {
    const struct BindRegInput* in = (const struct BindRegInput*)lua_touserdata(L, 1);
    WakaVm* vm = in->vm;
    lua_getref(L, vm->modules_ref);
    int mods = lua_gettop(L);
    for (size_t i = 0; i < in->count; ++i) {
        const WakaBindFnDesc* d = &in->descs[i];
        if (!d->qualified_name || !d->thunk) continue;
        if (vm->binding_count == vm->binding_cap) {
            size_t ncap = vm->binding_cap ? vm->binding_cap * 2u : 16u;
            WakaBoundEntry* nb = (WakaBoundEntry*)waka_rt_realloc(vm, vm->bindings, vm->binding_cap * sizeof(WakaBoundEntry), ncap * sizeof(WakaBoundEntry));
            if (!nb) luaL_error(L, "Out of memory registering bindings");
            vm->bindings = nb; vm->binding_cap = ncap;
        }
        size_t bidx = vm->binding_count++;
        vm->bindings[bidx].desc = *d;
        vm->bindings[bidx].ctx = *in->ctx;

        /* Split qualified_name "sage.phys.raycast" -> module "@sage", subtable "phys", leaf "raycast" */
        const char* p = d->qualified_name;
        const char* dot = strchr(p, '.');
        if (!dot) continue;
        char modkey[66];
        size_t root_len = (size_t)(dot - p);
        if (root_len + 2 >= sizeof(modkey)) continue;
        modkey[0] = '@';
        memcpy(modkey + 1, p, root_len);
        modkey[root_len + 1] = '\0';

        lua_getfield(L, mods, modkey);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushvalue(L, -1);
            lua_setfield(L, mods, modkey);
        }
        const char* seg = dot + 1;
        for (;;) {
            const char* next = strchr(seg, '.');
            if (!next) {
                lua_pushinteger(L, (int)bidx);
                lua_pushcclosure(L, waka_lua_bound_dispatch, d->qualified_name, 1);
                lua_setfield(L, -2, seg);
                break;
            }
            char sub[64];
            size_t slen = (size_t)(next - seg);
            if (slen >= sizeof(sub)) slen = sizeof(sub) - 1;
            memcpy(sub, seg, slen); sub[slen] = '\0';
            lua_getfield(L, -1, sub);
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                lua_newtable(L);
                lua_pushvalue(L, -1);
                lua_setfield(L, -3, sub);
            }
            lua_remove(L, -2);
            seg = next + 1;
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return 0;
}

int waka_vm_register_bindings(WakaVm* vm, const WakaBindFnDesc* descs, size_t count, const WakaBindContext* ctx) {
    if (!vm || !descs || !count || !ctx) return 1;
    struct BindRegInput in = { vm, descs, count, ctx };
    int rc = lua_cpcall(vm->state, register_bindings_protected, &in);
    lua_settop(vm->state, 0);
    return rc;
}

/* ---------- Lifecycle hooks: spawn, despawn, on_fixed, events ---------- */

WakaFiberId waka_vm_spawn(WakaVm* vm, WakaOwnerId owner, const char* module_name, const char* fn_name, char* error, size_t error_size) {
    if (!vm || !module_name) return 0u;
    lua_State* L = vm->state;
    lua_getref(L, vm->modules_ref);
    lua_getfield(L, -1, module_name);
    if (lua_isnil(L, -1)) {
        if (error && error_size) snprintf(error, error_size, "Module '%s' not loaded", module_name);
        lua_settop(L, 0); return 0u;
    }
    int is_method = 0;
    if (fn_name && fn_name[0]) {
        if (!lua_istable(L, -1)) {
            if (error && error_size) snprintf(error, error_size, "Module '%s' is not a table", module_name);
            lua_settop(L, 0); return 0u;
        }
        lua_getfield(L, -1, fn_name);
        if (!lua_isfunction(L, -1)) {
            if (error && error_size) snprintf(error, error_size, "Function '%s.%s' not found", module_name, fn_name);
            lua_settop(L, 0); return 0u;
        }
        is_method = 1;
    } else if (!lua_isfunction(L, -1)) {
        if (error && error_size) snprintf(error, error_size, "Module '%s' did not return a function", module_name);
        lua_settop(L, 0); return 0u;
    }
    WakaFiber* f = fiber_create(vm, owner, 0u, 0u, 0u, owner == WAKA_OWNER_WORLD ? 1 : 0);
    if (!f) {
        if (error && error_size) snprintf(error, error_size, "Failed to create fiber (limit or memory cap)");
        lua_settop(L, 0); return 0u;
    }
    snprintf(f->module_name, sizeof(f->module_name), "%s", module_name);
    snprintf(f->fn_name, sizeof(f->fn_name), "%s", fn_name ? fn_name : "");
    if (is_method) {
        lua_xmove(L, f->L, 1); /* fn */
        lua_pushvalue(L, -1);
        lua_xmove(L, f->L, 1); /* self = module table */
        f->initial_nargs = 1;
    } else {
        lua_xmove(L, f->L, 1);
        f->initial_nargs = 0;
    }
    lua_settop(L, 0);
    return f->id;
}

int waka_vm_cancel_fiber(WakaVm* vm, WakaFiberId id) {
    if (!vm || !id) return 1;
    WakaFiber* f = find_fiber(vm, id);
    if (!f) return 1;
    cancel_fiber_internal(vm, f);
    return 0;
}

struct HookCallInput {
    WakaVm* vm;
    WakaOwnerId owner;
    const char* module_name;
    const char* schema_name;
    const char* fn_name;
    int has_dt;
    double dt;
};

static int call_non_suspending_hook(lua_State* L) {
    const struct HookCallInput* in = (const struct HookCallInput*)lua_touserdata(L, 1);
    WakaVm* vm = in->vm;
    vm->active_fiber = NULL;
    vm->active_budget_enforced = 1;
    vm->main_budget_remaining = vm->config.max_instructions_per_step;
    if (!push_component_table(L, vm, in->module_name, in->schema_name))
        luaL_error(L, "Module '%s' not loaded", in->module_name);
    lua_getfield(L, -1, in->fn_name);
    if (!lua_isfunction(L, -1)) luaL_error(L, "Hook '%s.%s' not found", in->module_name, in->fn_name);
    if (in->schema_name && in->schema_name[0] && vm->pool) {
        const WakaComponentSchema* sc = waka_pool_find_schema(vm->pool, in->schema_name);
        if (!sc || !waka_pool_has_instance(vm->pool, sc->id, in->owner))
            luaL_error(L, "Component '%s' not attached to owner", in->schema_name);
        push_comp_proxy(L, vm, sc->id, in->owner, in->module_name);
    } else {
        lua_pushvalue(L, -2); /* self = module table */
    }
    int nargs = 1;
    if (in->has_dt) { lua_pushnumber(L, in->dt); nargs = 2; }
    lua_call(L, nargs, 0);
    vm->active_budget_enforced = 0;
    return 0;
}

static const char* find_owner_component_schema(const WakaVm* vm, WakaOwnerId owner, const char* preferred_name) {
    if (!vm || !vm->pool || owner == WAKA_OWNER_WORLD) return NULL;
    if (preferred_name && preferred_name[0]) {
        const WakaComponentSchema* sc = waka_pool_find_schema(vm->pool, preferred_name);
        if (sc && waka_pool_has_instance(vm->pool, sc->id, owner)) return sc->name;
    }
    size_t n = waka_pool_schema_count(vm->pool);
    for (size_t i = 1u; i <= n; ++i) {
        const WakaComponentSchema* sc = waka_pool_get_schema(vm->pool, (WakaSchemaId)i);
        if (sc && waka_pool_has_instance(vm->pool, sc->id, owner)) return sc->name;
    }
    return NULL;
}

int waka_vm_despawn(WakaVm* vm, WakaOwnerId owner, const char* module_name, const char* on_despawn_fn, char* error, size_t error_size) {
    if (!vm || owner == WAKA_OWNER_WORLD) return 1;
    /* 1. Cancel all fibers owned by `owner` first (SEED §6.3: fibers cancelled first). */
    for (size_t i = vm->fiber_count; i-- > 0;) {
        WakaFiber* f = vm->fibers[i];
        if (f->owner == owner && !f->detached && fiber_is_live(f->state))
            cancel_fiber_internal(vm, f);
    }
    /* 2. Remove registered on_fixed hooks for `owner`. */
    size_t dst = 0;
    for (size_t i = 0; i < vm->fixed_count; ++i)
        if (vm->fixed_hooks[i].owner != owner) vm->fixed_hooks[dst++] = vm->fixed_hooks[i];
    vm->fixed_count = dst;
    /* Reap non-live fibers of this despawned owner for O(1) churn memory. */
    size_t fdst = 0;
    for (size_t i = 0; i < vm->fiber_count; ++i) {
        WakaFiber* f = vm->fibers[i];
        if (f->owner == owner && !f->detached && !fiber_is_live(f->state)) {
            fiber_free_resources(vm, f);
            waka_rt_free(vm, f, sizeof(WakaFiber));
        } else {
            vm->fibers[fdst++] = f;
        }
    }
    vm->fiber_count = fdst;
    /* 3. Run optional non-suspending on_despawn hook (with proxy if owner has a component). */
    int rc = 0;
    if (module_name && on_despawn_fn && on_despawn_fn[0]) {
        const char* sc_name = find_owner_component_schema(vm, owner, module_name);
        struct HookCallInput in = { vm, owner, module_name, sc_name, on_despawn_fn, 0, 0.0 };
        rc = lua_cpcall(vm->state, call_non_suspending_hook, &in);
        vm->active_budget_enforced = 0;
        if (rc != 0 && error && error_size) {
            const char* msg = lua_tostring(vm->state, -1);
            snprintf(error, error_size, "%s", msg ? msg : "on_despawn error");
        }
        lua_settop(vm->state, 0);
    }
    /* 4. Detach engine-owned component instances for `owner` after on_despawn finishes. */
    if (vm->pool) (void)waka_pool_detach_owner(vm->pool, owner);
    return rc;
}

int waka_vm_register_fixed(WakaVm* vm, WakaOwnerId owner, const char* module_name, const char* on_fixed_fn) {
    return waka_vm_register_component_fixed(vm, owner, module_name, NULL, on_fixed_fn);
}

int waka_vm_register_component_fixed(WakaVm* vm, WakaOwnerId owner, const char* module_name, const char* schema_name, const char* on_fixed_fn) {
    if (!vm || !module_name || !on_fixed_fn) return 1;
    if (vm->fixed_count == vm->fixed_cap) {
        size_t ncap = vm->fixed_cap ? vm->fixed_cap * 2u : 8u;
        WakaFixedHook* nh = (WakaFixedHook*)waka_rt_realloc(vm, vm->fixed_hooks, vm->fixed_cap * sizeof(WakaFixedHook), ncap * sizeof(WakaFixedHook));
        if (!nh) return 1;
        vm->fixed_hooks = nh; vm->fixed_cap = ncap;
    }
    WakaFixedHook* h = &vm->fixed_hooks[vm->fixed_count++];
    h->owner = owner;
    h->seq = ++vm->next_fixed_seq;
    snprintf(h->module_name, sizeof(h->module_name), "%s", module_name);
    snprintf(h->schema_name, sizeof(h->schema_name), "%s", schema_name ? schema_name : "");
    snprintf(h->fn_name, sizeof(h->fn_name), "%s", on_fixed_fn);
    return 0;
}

int waka_vm_post_event(WakaVm* vm, const char* event_name) {
    return waka_vm_post_event_target(vm, event_name, 0u);
}

int waka_vm_post_event_target(WakaVm* vm, const char* event_name, uint64_t target) {
    if (!vm || !event_name || !event_name[0]) return 1;
    if (vm->event_count == vm->event_cap) {
        size_t ncap = vm->event_cap ? vm->event_cap * 2u : 8u;
        WakaEventItem* ne = (WakaEventItem*)waka_rt_realloc(vm, vm->events, vm->event_cap * sizeof(WakaEventItem), ncap * sizeof(WakaEventItem));
        if (!ne) return 1;
        vm->events = ne; vm->event_cap = ncap;
    }
    WakaEventItem* ev = &vm->events[vm->event_count++];
    snprintf(ev->name, sizeof(ev->name), "%s", event_name);
    ev->target = target;
    return 0;
}

/* ---------- Deterministic fixed-step scheduler ---------- */

static int resume_one_fiber(WakaVm* vm, WakaFiber* f) {
    vm_profile(vm, "waka_fiber_resume", 1);
    vm->active_fiber = f;
    vm->active_budget_enforced = 1;
    f->budget_remaining = vm->config.max_instructions_per_step;
    if (vm->dbg_handler) lua_singlestep(f->L, 1);
    else lua_singlestep(f->L, 0);

    int status = 0;
    if (!f->started) {
        f->started = 1;
        status = lua_resume(f->L, NULL, f->initial_nargs);
    } else if (f->wait_group_id) {
        WakaGroup* g = find_group(vm, f->wait_group_id);
        f->wait_group_id = 0u;
        if (g && g->failed) {
            lua_pushstring(f->L, g->error);
            status = lua_resumeerror(f->L, NULL);
        } else if (g && g->kind == WAKA_GROUP_SYNC) {
            int nres = 0;
            for (uint32_t i = 0; i < g->arm_count; ++i) {
                if (g->arm_result_refs[i] != LUA_NOREF) {
                    lua_getref(vm->state, g->arm_result_refs[i]);
                    lua_getfield(vm->state, -1, "n");
                    int an = (int)lua_tointeger(vm->state, -1);
                    lua_pop(vm->state, 1);
                    int tbl = lua_gettop(vm->state);
                    for (int k = 1; k <= an; ++k) {
                        lua_rawgeti(vm->state, tbl, k);
                        lua_xmove(vm->state, f->L, 1);
                        nres++;
                    }
                    lua_pop(vm->state, 1);
                }
            }
            status = lua_resume(f->L, NULL, nres);
        } else if (g && (g->kind == WAKA_GROUP_RACE || g->kind == WAKA_GROUP_RUSH)) {
            int nres = 1;
            lua_pushinteger(f->L, (int)g->winner_index);
            int wref = (g->winner_index >= 1u && g->winner_index <= g->arm_count) ? g->arm_result_refs[g->winner_index - 1u] : LUA_NOREF;
            if (wref != LUA_NOREF) {
                lua_getref(vm->state, wref);
                lua_getfield(vm->state, -1, "n");
                int wn = (int)lua_tointeger(vm->state, -1);
                lua_pop(vm->state, 1);
                int tbl = lua_gettop(vm->state);
                for (int k = 1; k <= wn; ++k) {
                    lua_rawgeti(vm->state, tbl, k);
                    lua_xmove(vm->state, f->L, 1);
                    nres++;
                }
                lua_pop(vm->state, 1);
            }
            status = lua_resume(f->L, NULL, nres);
        } else {
            status = lua_resume(f->L, NULL, 0);
        }
    } else if (f->has_event_result) {
        f->has_event_result = 0;
        lua_pushnumber(f->L, (double)f->event_result);
        status = lua_resume(f->L, NULL, 1);
    } else {
        status = lua_resume(f->L, NULL, 0);
    }

    vm->active_fiber = NULL;
    vm->active_budget_enforced = 0;
    {
        uint32_t used_now = (f->budget_remaining <= vm->config.max_instructions_per_step)
            ? (vm->config.max_instructions_per_step - f->budget_remaining) : 0u;
        vm->stat_cur_step_instructions += used_now;
        vm->stat_total_instructions += used_now;
    }
    vm_profile(vm, "waka_fiber_resume", 0);

    if (status == LUA_YIELD) return 0;

    if (status == LUA_OK) {
        int nres = lua_gettop(f->L);
        /* Owner scope exited: cancel any child branch fibers owned by f. */
        cancel_children_of(vm, f->id);
        notify_group_arm_finished(vm, f, 1, nres);
        f->state = WAKA_FIBER_DONE;
        fiber_free_resources(vm, f);
        return 0;
    }

    /* Error or cancellation sentinel reached fiber root. */
    if (lua_islightuserdata(f->L, -1) && lua_touserdata(f->L, -1) == &waka_cancel_tag) {
        cancel_children_of(vm, f->id);
        f->state = WAKA_FIBER_CANCELLED;
        fiber_free_resources(vm, f);
        return 0;
    }
    const char* msg = lua_tostring(f->L, -1);
    snprintf(f->error, sizeof(f->error), "%s", msg ? msg : "Fiber error");
    cancel_children_of(vm, f->id);
    f->state = WAKA_FIBER_ERROR;
    int had_group = f->group_id != 0u;
    notify_group_arm_finished(vm, f, 0, 0);
    fiber_free_resources(vm, f);
    return had_group ? 0 : 1;
}

int waka_vm_step(WakaVm* vm, char* error, size_t error_size) {
    if (!vm) return 1;
    if (error && error_size) error[0] = '\0';
    vm_profile(vm, "waka_step", 1);
    vm->stat_total_steps++;
    vm->stat_cur_step_instructions = 0u;
    if (vm->fiber_count > vm->stat_peak_fibers) vm->stat_peak_fibers = vm->fiber_count;
    uint64_t now = vm_now_tick(vm);
    int step_err = 0;

    /* 1. Wake fibers waiting on ticks, host wait handles, or posted events. */
    for (size_t i = 0; i < vm->fiber_count; ++i) {
        WakaFiber* f = vm->fibers[i];
        if (f->state == WAKA_FIBER_WAITING_TICK && f->wake_tick <= now) {
            f->state = WAKA_FIBER_READY;
        } else if (f->state == WAKA_FIBER_WAITING_HANDLE && f->wait_handle) {
            if (vm->host.waits && vm->host.waits->poll && vm->host.waits->poll(vm->host.user, f->wait_handle)) {
                f->wait_handle = 0u;
                f->state = WAKA_FIBER_READY;
                f->wake_tick = now;
            }
        } else if (f->state == WAKA_FIBER_WAITING_EVENT && f->wait_event[0]) {
            for (size_t e = 0; e < vm->event_count; ++e) {
                if (strcmp(vm->events[e].name, f->wait_event) == 0) {
                    f->wait_event[0] = '\0';
                    f->has_event_result = 1;
                    f->event_result = vm->events[e].target;
                    f->state = WAKA_FIBER_READY;
                    f->wake_tick = now;
                    break;
                }
            }
        }
    }
    vm->event_count = 0u;

    /* 2. Resume ready fibers in strict ascending (wake_tick, id/created_seq) order. */
    for (size_t guard = 0; guard < 65536u; ++guard) {
        WakaFiber* best = NULL;
        for (size_t i = 0; i < vm->fiber_count; ++i) {
            WakaFiber* f = vm->fibers[i];
            if (f->state != WAKA_FIBER_READY || f->wake_tick > now) continue;
            if (!best || f->wake_tick < best->wake_tick || (f->wake_tick == best->wake_tick && f->id < best->id))
                best = f;
        }
        if (!best) break;
        if (resume_one_fiber(vm, best) != 0) {
            step_err = 1;
            if (error && error_size && !error[0])
                snprintf(error, error_size, "%s", best->error);
        }
    }

    /* 3. Run registered on_fixed(dt) hooks in deterministic creation order. */
    if (vm->fixed_count > 0u) {
        vm_profile(vm, "waka_on_fixed", 1);
        for (size_t i = 0; i < vm->fixed_count; ++i) {
            struct HookCallInput in = {
                vm, vm->fixed_hooks[i].owner,
                vm->fixed_hooks[i].module_name,
                vm->fixed_hooks[i].schema_name[0] ? vm->fixed_hooks[i].schema_name : NULL,
                vm->fixed_hooks[i].fn_name,
                1, vm->config.fixed_step_seconds
            };
            int rc = lua_cpcall(vm->state, call_non_suspending_hook, &in);
            vm->active_budget_enforced = 0;
            {
                uint32_t used_now = (vm->main_budget_remaining <= vm->config.max_instructions_per_step)
                    ? (vm->config.max_instructions_per_step - vm->main_budget_remaining) : 0u;
                vm->stat_cur_step_instructions += used_now;
                vm->stat_total_instructions += used_now;
            }
            if (rc != 0) {
                step_err = 1;
                if (error && error_size && !error[0]) {
                    const char* msg = lua_tostring(vm->state, -1);
                    snprintf(error, error_size, "%s", msg ? msg : "on_fixed error");
                }
            }
            lua_settop(vm->state, 0);
        }
        vm_profile(vm, "waka_on_fixed", 0);
    }

    /* 3b. U0: Flush ready deterministic package tasks (React commits / task.defer)
     * at one fixed point of the tick, bounded by the instruction budget. */
    if (!step_err && vm->pkg_task_count > 0u) {
        if (waka_vm_flush_package_tasks(vm, error, error_size) != 0) step_err = 1;
    }

    /* 4. Reap completed concurrency groups and finished internal child arms. */
    size_t gdst = 0;
    for (size_t i = 0; i < vm->group_count; ++i) {
        WakaGroup* g = vm->groups[i];
        WakaFiber* p = find_fiber(vm, g->parent_id);
        int parent_alive = p && fiber_is_live(p->state);
        int parent_waiting = parent_alive && p->wait_group_id == g->id;
        if (g->remaining == 0u && (!parent_alive || (g->parent_notified && !parent_waiting)))
            group_free(vm, g);
        else
            vm->groups[gdst++] = g;
    }
    vm->group_count = gdst;
    size_t fdst = 0;
    for (size_t i = 0; i < vm->fiber_count; ++i) {
        WakaFiber* f = vm->fibers[i];
        if (f->parent_id != 0u && !fiber_is_live(f->state)) {
            fiber_free_resources(vm, f);
            waka_rt_free(vm, f, sizeof(WakaFiber));
        } else {
            vm->fibers[fdst++] = f;
        }
    }
    vm->fiber_count = fdst;

    /* W6.6 invariant: the undo log is empty at every tick boundary. Checked code
     * cannot suspend inside a transaction, so no savepoint survives a yield;
     * force-rollback as a trusted-but-verify safety net for foreign bytecode. */
    if (waka_tx_depth(vm->tx) > 0u) {
        waka_tx_reset(vm->tx);
        step_err = 1;
        if (error && error_size && !error[0])
            snprintf(error, error_size, "Transaction left open at tick boundary");
    }

    if (vm->fiber_count > vm->stat_peak_fibers) vm->stat_peak_fibers = vm->fiber_count;
    vm->stat_last_step_instructions = vm->stat_cur_step_instructions;
    vm_profile(vm, "waka_step", 0);
    return step_err;
}

/* ---------- Introspection & module state inspection ---------- */

static void fill_fiber_info(const WakaFiber* f, WakaFiberInfo* out) {
    memset(out, 0, sizeof(*out));
    out->id = f->id;
    out->owner = f->owner;
    out->parent_id = f->parent_id;
    out->state = f->state;
    out->wake_tick = f->wake_tick;
    out->created_seq = f->id;
    out->wait_handle = f->wait_handle;
    out->instructions_used = f->instructions_used;
    snprintf(out->wait_detail, sizeof(out->wait_detail), "%s", f->wait_event);
    snprintf(out->error, sizeof(out->error), "%s", f->error);
}

size_t waka_vm_fiber_count(const WakaVm* vm) {
    if (!vm) return 0u;
    size_t n = 0;
    for (size_t i = 0; i < vm->fiber_count; ++i)
        if (fiber_is_live(vm->fibers[i]->state)) n++;
    return n;
}

size_t waka_vm_fiber_inspect(const WakaVm* vm, WakaFiberInfo* out_infos, size_t capacity) {
    if (!vm) return 0u;
    size_t written = 0u;
    for (size_t i = 0; i < vm->fiber_count && written < capacity; ++i) {
        if (out_infos) fill_fiber_info(vm->fibers[i], &out_infos[written]);
        written++;
    }
    return vm->fiber_count;
}

int waka_vm_get_fiber_info(const WakaVm* vm, WakaFiberId id, WakaFiberInfo* out_info) {
    if (!vm || !id || !out_info) return 1;
    for (size_t i = 0; i < vm->fiber_count; ++i) {
        if (vm->fibers[i]->id == id) { fill_fiber_info(vm->fibers[i], out_info); return 0; }
    }
    return 1;
}

int waka_vm_module_get_number(WakaVm* vm, const char* module_name, const char* field, double* out_val) {
    if (!vm || !module_name || !field || !out_val) return 1;
    lua_State* L = vm->state;
    lua_getref(L, vm->modules_ref);
    lua_getfield(L, -1, module_name);
    if (!lua_istable(L, -1)) { lua_settop(L, 0); return 1; }
    lua_getfield(L, -1, field);
    if (!lua_isnumber(L, -1)) { lua_settop(L, 0); return 1; }
    *out_val = lua_tonumber(L, -1);
    lua_settop(L, 0);
    return 0;
}

int waka_vm_module_get_string(WakaVm* vm, const char* module_name, const char* field, char* out_buf, size_t buf_size) {
    if (!vm || !module_name || !field || !out_buf || !buf_size) return 1;
    lua_State* L = vm->state;
    lua_getref(L, vm->modules_ref);
    lua_getfield(L, -1, module_name);
    if (!lua_istable(L, -1)) { lua_settop(L, 0); return 1; }
    lua_getfield(L, -1, field);
    if (!lua_isstring(L, -1)) { lua_settop(L, 0); return 1; }
    snprintf(out_buf, buf_size, "%s", lua_tostring(L, -1));
    lua_settop(L, 0);
    return 0;
}

/* ---------- W4 VM Component Pool & Instance APIs ---------- */

WakaComponentPool* waka_vm_pool(WakaVm* vm) { return vm ? vm->pool : NULL; }

WakaTx* waka_vm_tx(WakaVm* vm) { return vm ? vm->tx : NULL; }
size_t waka_vm_tx_depth(const WakaVm* vm) { return vm ? waka_tx_depth(vm->tx) : 0u; }

/* ---------- W7.3 Tier A snapshots (SEED §9) ---------- */

static void wr_u32(unsigned char* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> (8 * i)); }
static void wr_u64(unsigned char* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = (unsigned char)(v >> (8 * i)); }
static uint64_t rd_u64_vm(const unsigned char* p) { uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8 * i); return v; }

int waka_vm_snapshot(WakaVm* vm, unsigned char** out_bytes, size_t* out_size) {
    if (!vm || !out_bytes || !out_size) return 1;
    *out_bytes = NULL; *out_size = 0u;
    /* Tier A snapshots are taken at a tick boundary: no open transaction. */
    if (waka_tx_depth(vm->tx) != 0u) return 1;
    unsigned char* pool = NULL; size_t pool_len = 0u;
    if (waka_pool_snapshot(vm->pool, &pool, &pool_len) != 0) return 1;
    size_t total = 28u + pool_len;
    unsigned char* buf = (unsigned char*)waka_rt_alloc(vm, total);
    if (!buf) { waka_pool_free_buffer(vm->pool, pool, pool_len); return 1; }
    memcpy(buf, "WAKAVMS1", 8u);
    wr_u32(buf + 8, 1u);
    wr_u64(buf + 12, vm->host.ticks ? vm->host.ticks(vm->host.user) : 0u);
    wr_u64(buf + 20, (uint64_t)pool_len);
    memcpy(buf + 28, pool, pool_len);
    waka_pool_free_buffer(vm->pool, pool, pool_len);
    *out_bytes = buf; *out_size = total;
    return 0;
}

uint64_t waka_vm_snapshot_tick(const void* bytes, size_t size) {
    if (!bytes || size < 28u || memcmp(bytes, "WAKAVMS1", 8u) != 0) return 0u;
    return rd_u64_vm((const unsigned char*)bytes + 12);
}

void waka_vm_free_buffer(WakaVm* vm, void* buf, size_t size) { waka_rt_free(vm, buf, size); }

int waka_vm_restore(WakaVm* vm, const void* bytes, size_t size) {
    if (!vm || !bytes || size < 28u) return 1;
    const unsigned char* b = (const unsigned char*)bytes;
    if (memcmp(b, "WAKAVMS1", 8u) != 0 || b[8] != 1u) return 1;
    uint64_t pool_len = rd_u64_vm(b + 20);
    if (28u + pool_len != size) return 1;
    /* Cancel every live fiber (defer cleanup runs), re-scanning until none remain
     * so cleanup-spawned fibers are also cancelled. Bounded against runaway code. */
    for (int guard = 0; guard < 1000000; ++guard) {
        WakaFiber* live = NULL;
        for (size_t i = 0; i < vm->fiber_count; ++i)
            if (fiber_is_live(vm->fibers[i]->state)) { live = vm->fibers[i]; break; }
        if (!live) break;
        cancel_fiber_internal(vm, live);
    }
    for (size_t i = 0; i < vm->fiber_count; ++i)
        waka_rt_free(vm, vm->fibers[i], sizeof(WakaFiber)); /* resources already freed */
    vm->fiber_count = 0u;
    for (size_t i = 0; i < vm->group_count; ++i) group_free(vm, vm->groups[i]);
    vm->group_count = 0u;
    vm->event_count = 0u;
    waka_tx_reset(vm->tx);
    if (waka_pool_restore(vm->pool, b + 28, (size_t)pool_len) != 0) return 1;
    return 0;
}

/* ---------- W7.1/W7.2 hot reload (SEED §10) ---------- */

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static const char* mem_find(const char* p, const char* end, const char* needle) {
    size_t nl = strlen(needle);
    for (; p + nl <= end; ++p) if (memcmp(p, needle, nl) == 0) return p;
    return NULL;
}

/* Reads a JSON string starting at the opening quote; names/hashes carry no escapes. */
static const char* read_json_str(const char* p, const char* end, char* out, size_t cap) {
    if (p >= end || *p != '"') return NULL;
    ++p; size_t n = 0;
    while (p < end && *p != '"') { if (n + 1 < cap) out[n++] = *p; ++p; }
    if (p >= end) return NULL;
    out[n] = '\0';
    return p + 1;
}

static const unsigned char* find_chunk_payload(const void* data, size_t size, const char tag[4], size_t* out_len) {
    const unsigned char* b = (const unsigned char*)data;
    if (size < 16u || memcmp(b, "SAGEWAK1", 8u) != 0) return NULL;
    uint32_t count = (uint32_t)b[12] | ((uint32_t)b[13] << 8) | ((uint32_t)b[14] << 16) | ((uint32_t)b[15] << 24);
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char* row = b + 16u + 24u * i;
        if (memcmp(row, tag, 4) != 0) continue;
        uint64_t off = 0, len = 0;
        for (int k = 0; k < 8; ++k) { off |= (uint64_t)row[8 + k] << (8 * k); len |= (uint64_t)row[16 + k] << (8 * k); }
        if (off > size || len > size - off) return NULL;
        if (out_len) *out_len = (size_t)len;
        return b + off;
    }
    return NULL;
}

static void module_info_free(WakaVm* vm, WakaModuleInfo* mi) {
    waka_rt_free(vm, mi->fns, mi->fn_cap * sizeof(WakaFnHash));
    mi->fns = NULL; mi->fn_count = mi->fn_cap = 0u;
}

static WakaModuleInfo* module_info_find(WakaVm* vm, const char* name) {
    for (size_t i = 0; i < vm->module_count; ++i)
        if (strcmp(vm->modules[i].name, name) == 0) return &vm->modules[i];
    return NULL;
}

static WakaModuleInfo* module_info_get(WakaVm* vm, const char* name) {
    WakaModuleInfo* mi = module_info_find(vm, name);
    if (mi) return mi;
    if (vm->module_count == vm->module_cap) {
        size_t ncap = vm->module_cap ? vm->module_cap * 2u : 8u;
        WakaModuleInfo* nm = (WakaModuleInfo*)waka_rt_realloc(vm, vm->modules, vm->module_cap * sizeof(WakaModuleInfo), ncap * sizeof(WakaModuleInfo));
        if (!nm) return NULL;
        vm->modules = nm; vm->module_cap = ncap;
    }
    mi = &vm->modules[vm->module_count++];
    memset(mi, 0, sizeof(*mi));
    snprintf(mi->name, sizeof(mi->name), "%s", name);
    return mi;
}

static int parse_fnhs(WakaVm* vm, WakaModuleInfo* mi, const char* json, size_t len) {
    module_info_free(vm, mi);
    if (!json || len < 2u) return 0;
    const char* p = json; const char* end = json + len;
    const char* nk = "\"name\":\"";
    const char* hk = "\"body_sha256\":\"";
    while ((p = mem_find(p, end, nk)) != NULL) {
        char name[96];
        const char* after = read_json_str(p + 7, end, name, sizeof(name));
        if (!after) break;
        const char* hp = mem_find(after, end, hk);
        if (!hp) break;
        char hash[65];
        const char* afterh = read_json_str(hp + strlen(hk) - 1, end, hash, sizeof(hash));
        if (!afterh) break;
        p = afterh;
        if (strlen(hash) != 64u) continue;
        if (mi->fn_count == mi->fn_cap) {
            size_t ncap = mi->fn_cap ? mi->fn_cap * 2u : 8u;
            WakaFnHash* nf = (WakaFnHash*)waka_rt_realloc(vm, mi->fns, mi->fn_cap * sizeof(WakaFnHash), ncap * sizeof(WakaFnHash));
            if (!nf) return 1;
            mi->fns = nf; mi->fn_cap = ncap;
        }
        WakaFnHash* fh = &mi->fns[mi->fn_count++];
        snprintf(fh->name, sizeof(fh->name), "%s", name);
        for (int i = 0; i < 32; ++i) {
            int hi = hex_nibble(hash[2 * i]), lo = hex_nibble(hash[2 * i + 1]);
            fh->hash[i] = (hi < 0 || lo < 0) ? 0u : (unsigned char)((hi << 4) | lo);
        }
    }
    return 0;
}

/* Extracts the first component name from a SCHM payload (the module's schema). */
static void first_schema_name(const char* schm, size_t len, char* out, size_t cap) {
    out[0] = '\0';
    if (!schm || len < 2u) return;
    const char* p = mem_find(schm, schm + len, "\"name\":\"");
    if (!p) return;
    read_json_str(p + 7, schm + len, out, cap);
}

/* Body-hash lookup matching a fiber's leaf fn_name against FNHS display names
 * ("Box.on_spawn" or "on_spawn"). Returns 0 found, 1 absent. */
static int fn_hash_lookup(const WakaModuleInfo* mi, const char* fn_name, unsigned char out[32]) {
    if (!mi || !fn_name || !fn_name[0]) return 1;
    size_t fl = strlen(fn_name);
    for (size_t i = 0; i < mi->fn_count; ++i) {
        const char* nm = mi->fns[i].name;
        size_t nl = strlen(nm);
        int match = (strcmp(nm, fn_name) == 0);
        if (!match && nl > fl && nm[nl - fl - 1] == '.' && strcmp(nm + nl - fl, fn_name) == 0) match = 1;
        if (match) { memcpy(out, mi->fns[i].hash, 32u); return 0; }
    }
    return 1;
}

static uint32_t f32n_count_vm(WakaSchemaFieldType t) {
    if (t == WAKA_FIELD_VEC2) return 2u;
    if (t == WAKA_FIELD_VEC3 || t == WAKA_FIELD_COLOR_RGB) return 3u;
    if (t == WAKA_FIELD_VEC4 || t == WAKA_FIELD_QUAT || t == WAKA_FIELD_COLOR_RGBA) return 4u;
    return 0u;
}

static void push_field_value(lua_State* L, WakaVm* vm, WakaSchemaFieldType type, const unsigned char* b, int present) {
    if (!present) { lua_pushnil(L); return; }
    switch (type) {
    case WAKA_FIELD_F64: { double v; memcpy(&v, b, 8u); lua_pushnumber(L, v); break; }
    case WAKA_FIELD_BOOL: { uint32_t v; memcpy(&v, b, 4u); lua_pushboolean(L, v ? 1 : 0); break; }
    case WAKA_FIELD_U32: case WAKA_FIELD_ENUM_U32: case WAKA_FIELD_FLAGS_U32:
    case WAKA_FIELD_I32: { uint32_t v; memcpy(&v, b, 4u); lua_pushnumber(L, (double)v); break; }
    case WAKA_FIELD_STR: {
        uint32_t off; memcpy(&off, b, 4u);
        const char* s = waka_pool_str_at(vm->pool, off);
        if (s) lua_pushstring(L, s); else lua_pushnil(L);
        break;
    }
    case WAKA_FIELD_GUID: case WAKA_FIELD_ASSET_REF: {
        WakaGuid g; memcpy(&g, b, 16u);
        char hex[40]; snprintf(hex, sizeof(hex), "%016llx-%016llx", (unsigned long long)g.hi, (unsigned long long)g.lo);
        lua_createtable(L, 0, 3);
        lua_pushstring(L, hex); lua_setfield(L, -2, "guid");
        lua_pushnumber(L, (double)g.lo); lua_setfield(L, -2, "guid_lo");
        lua_pushnumber(L, (double)g.hi); lua_setfield(L, -2, "guid_hi");
        break;
    }
    default: {
        uint32_t n = f32n_count_vm(type);
        if (n) {
            float v[4]; memcpy(v, b, n * sizeof(float));
            lua_createtable(L, 0, (int)n);
            lua_pushnumber(L, v[0]); lua_setfield(L, -2, "x");
            lua_pushnumber(L, v[1]); lua_setfield(L, -2, "y");
            if (n >= 3) { lua_pushnumber(L, v[2]); lua_setfield(L, -2, "z"); }
            if (n >= 4) { lua_pushnumber(L, v[3]); lua_setfield(L, -2, "w"); }
        } else lua_pushnil(L);
        break;
    }
    }
}

static int read_field_value(lua_State* L, int idx, WakaVm* vm, WakaSchemaFieldType type, unsigned char* out, int* present) {
    memset(out, 0, 16u);
    if (lua_isnil(L, idx)) { *present = 0; return 0; }
    *present = 1;
    switch (type) {
    case WAKA_FIELD_F64: { double v = lua_tonumber(L, idx); memcpy(out, &v, 8u); break; }
    case WAKA_FIELD_BOOL: { uint32_t v = lua_toboolean(L, idx) ? 1u : 0u; memcpy(out, &v, 4u); break; }
    case WAKA_FIELD_U32: case WAKA_FIELD_ENUM_U32: case WAKA_FIELD_FLAGS_U32:
    case WAKA_FIELD_I32: { uint32_t v = (uint32_t)lua_tonumber(L, idx); memcpy(out, &v, 4u); break; }
    case WAKA_FIELD_STR: { const char* s = lua_tostring(L, idx); uint32_t off = waka_pool_intern_string(vm->pool, s ? s : ""); memcpy(out, &off, 4u); break; }
    case WAKA_FIELD_GUID: case WAKA_FIELD_ASSET_REF: {
        WakaGuid g = {0u, 0u};
        lua_getfield(L, idx, "guid_lo"); if (lua_isnumber(L, -1)) g.lo = (uint64_t)lua_tonumber(L, -1); lua_pop(L, 1);
        lua_getfield(L, idx, "guid_hi"); if (lua_isnumber(L, -1)) g.hi = (uint64_t)lua_tonumber(L, -1); lua_pop(L, 1);
        memcpy(out, &g, 16u);
        break;
    }
    default: {
        uint32_t n = f32n_count_vm(type);
        if (!n) return 1;
        float v[4] = {0, 0, 0, 0};
        lua_getfield(L, idx, "x"); v[0] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
        lua_getfield(L, idx, "y"); v[1] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
        if (n >= 3) { lua_getfield(L, idx, "z"); v[2] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
        if (n >= 4) { lua_getfield(L, idx, "w"); v[3] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
        memcpy(out, v, n * sizeof(float));
        break;
    }
    }
    return 0;
}

static int vm_migrate_field(void* user, WakaOwnerId owner, const char* field,
    WakaSchemaFieldType old_type, const unsigned char* old_bytes, int old_present,
    WakaSchemaFieldType new_type, unsigned char* new_bytes, int* new_present) {
    WakaVm* vm = (WakaVm*)user;
    lua_State* L = vm->state;
    if (!vm->reload_module || !vm->reload_schema) return 1;
    char mfn[96]; snprintf(mfn, sizeof(mfn), "migrate_%s", field);
    int base = lua_gettop(L);
    lua_getref(L, vm->modules_ref);
    lua_getfield(L, -1, vm->reload_module);
    if (!lua_istable(L, -1)) { lua_settop(L, base); return 1; }
    lua_getfield(L, -1, mfn);
    if (!lua_isfunction(L, -1)) { lua_settop(L, base); return 1; }
    const WakaComponentSchema* sc = waka_pool_find_schema(vm->pool, vm->reload_schema);
    if (sc) push_comp_proxy(L, vm, sc->id, owner, vm->reload_module);
    else lua_pushvalue(L, -2);
    push_field_value(L, vm, old_type, old_bytes, old_present);
    /* stack: registry, module, fn, self, old_value */
    if (lua_pcall(L, 2, 1, 0) != 0) { lua_settop(L, base); return 1; }
    int rc = read_field_value(L, -1, vm, new_type, new_bytes, new_present);
    lua_settop(L, base);
    return rc;
}

int waka_vm_reload(WakaVm* vm, const char* module_name, const void* data, size_t size,
    const WakaContainerPolicy* policy, WakaReloadReport* report, char* error, size_t error_size) {
    if (report) { memset(report, 0, sizeof(*report)); report->abi_version = WAKA_ABI_VERSION; report->struct_size = sizeof(*report); }
    if (!vm || !module_name || !data || !size) return 1;
    vm_profile(vm, "waka_reload", 1);
    if (waka_tx_depth(vm->tx) != 0u) {
        if (report) { report->rejected = 1; snprintf(report->message, sizeof(report->message), "Reload requires a tick boundary"); }
        vm_profile(vm, "waka_reload", 0);
        return 1;
    }
    WakaContainerView view;
    int v = waka_container_validate(data, size, policy, &view);
    if (v) {
        if (report) { report->rejected = 1; snprintf(report->message, sizeof(report->message), "Container drift or incompatibility (%d)", v); }
        if (error && error_size) snprintf(error, error_size, "Reload rejected: container validation %d", v);
        vm_profile(vm, "waka_reload", 0);
        return -v;
    }
    /* Parse new function fingerprints and schema name. */
    WakaModuleInfo new_mi; memset(&new_mi, 0, sizeof(new_mi));
    snprintf(new_mi.name, sizeof(new_mi.name), "%s", module_name);
    size_t fnhs_len = 0; const unsigned char* fnhs = find_chunk_payload(data, size, "FNHS", &fnhs_len);
    parse_fnhs(vm, &new_mi, (const char*)fnhs, fnhs_len);
    size_t schm_len = 0; const unsigned char* schm = find_chunk_payload(data, size, "SCHM", &schm_len);
    char schema_name[64]; first_schema_name((const char*)schm, schm_len, schema_name, sizeof(schema_name));

    int prev_comp_ref = LUA_NOREF;
    if (schema_name[0] && vm->components_ref != LUA_NOREF) {
        lua_getref(vm->state, vm->components_ref);
        lua_getfield(vm->state, -1, schema_name);
        if (!lua_isnil(vm->state, -1)) prev_comp_ref = lua_ref(vm->state, -1);
        lua_pop(vm->state, 2);
    }

    /* Load new code into a staging module so its @migrate functions are available
     * during migration. On rejection the staging module is discarded and the old
     * code keeps running (SEED §10). */
    char staging[96]; snprintf(staging, sizeof(staging), "%s@reload", module_name);
    int rc = waka_vm_load_module(vm, staging, view.code, view.code_size, error, error_size);
    if (rc != 0) {
        if (prev_comp_ref != LUA_NOREF) {
            lua_getref(vm->state, vm->components_ref);
            lua_getref(vm->state, prev_comp_ref);
            lua_setfield(vm->state, -2, schema_name);
            lua_pop(vm->state, 1);
            lua_unref(vm->state, prev_comp_ref);
        }
        module_info_free(vm, &new_mi);
        if (report) { report->rejected = 1; snprintf(report->message, sizeof(report->message), "New module failed to load"); }
        vm_profile(vm, "waka_reload", 0);
        return 1;
    }
    /* Schema migration (atomic; rejection leaves the pool unchanged). */
    if (schema_name[0] && waka_pool_find_schema(vm->pool, schema_name)) {
        WakaMigrationReport mr;
        vm->reload_module = staging; vm->reload_schema = schema_name;
        int mrc = waka_pool_migrate_schema(vm->pool, data, size, schema_name, vm_migrate_field, vm, &mr);
        vm->reload_module = NULL; vm->reload_schema = NULL;
        if (mrc != 0) {
            lua_getref(vm->state, vm->modules_ref);
            lua_pushnil(vm->state); lua_setfield(vm->state, -2, staging); lua_pop(vm->state, 1);
            if (prev_comp_ref != LUA_NOREF) {
                lua_getref(vm->state, vm->components_ref);
                lua_getref(vm->state, prev_comp_ref);
                lua_setfield(vm->state, -2, schema_name);
                lua_pop(vm->state, 1);
                lua_unref(vm->state, prev_comp_ref);
            }
            module_info_free(vm, &new_mi);
            if (report) { report->rejected = 1; snprintf(report->message, sizeof(report->message), "Schema migration rejected (type change requires @migrate)"); }
            if (error && error_size) snprintf(error, error_size, "Reload rejected: schema migration failed");
            vm_profile(vm, "waka_reload", 0);
            return 1;
        }
        if (report) {
            report->added_fields = mr.added_fields; report->removed_fields = mr.removed_fields;
            report->migrated_fields = mr.migrated_fields; report->affected_instances = mr.affected_instances;
        }
    }
    if (prev_comp_ref != LUA_NOREF) lua_unref(vm->state, prev_comp_ref);

    /* Cancel running fibers of changed (or removed) functions; defer cleanup runs. */
    WakaModuleInfo* old_mi = module_info_find(vm, module_name);
    size_t cancelled = 0;
    for (int guard = 0; guard < 1000000; ++guard) {
        WakaFiber* target = NULL;
        for (size_t i = 0; i < vm->fiber_count; ++i) {
            WakaFiber* f = vm->fibers[i];
            if (!fiber_is_live(f->state) || f->detached || strcmp(f->module_name, module_name) != 0) continue;
            unsigned char oh[32], nh[32];
            int ohas = fn_hash_lookup(old_mi, f->fn_name, oh);
            int nhas = fn_hash_lookup(&new_mi, f->fn_name, nh);
            int changed = (ohas != 0) || (nhas != 0) || (memcmp(oh, nh, 32u) != 0);
            if (changed) { target = f; break; }
        }
        if (!target) break;
        cancel_fiber_internal(vm, target);
        cancelled++;
    }
    if (report) report->cancelled_fibers = cancelled;

    /* Swap the staging module into place (old code replaced atomically). */
    lua_State* Ls = vm->state;
    lua_getref(Ls, vm->modules_ref);
    lua_getfield(Ls, -1, staging);
    lua_setfield(Ls, -2, module_name);
    lua_pushnil(Ls); lua_setfield(Ls, -2, staging);
    lua_pop(Ls, 1);
    /* Commit new metadata. */
    WakaModuleInfo* mi = module_info_get(vm, module_name);
    if (mi) {
        module_info_free(vm, mi);
        *mi = new_mi; /* takes ownership of new_mi.fns */
        snprintf(mi->schema_name, sizeof(mi->schema_name), "%s", schema_name);
    } else {
        module_info_free(vm, &new_mi);
    }

    /* Restart lifecycle: on_reload if present, else on_spawn, per affected owner. */
    lua_State* L = vm->state;
    int has_reload = 0, has_spawn = 0;
    if (push_component_table(L, vm, module_name, schema_name)) {
        lua_getfield(L, -1, "on_reload"); has_reload = lua_isfunction(L, -1); lua_pop(L, 1);
        lua_getfield(L, -1, "on_spawn"); has_spawn = lua_isfunction(L, -1); lua_pop(L, 1);
        lua_pop(L, 1);
    }
    const char* restart_fn = has_reload ? "on_reload" : (has_spawn ? "on_spawn" : NULL);
    size_t restarted = 0;
    if (restart_fn && schema_name[0]) {
        const WakaComponentSchema* sc = waka_pool_find_schema(vm->pool, schema_name);
        if (sc) {
            size_t n = waka_pool_instance_count(vm->pool, sc->id);
            for (size_t i = 0; i < n; ++i) {
                WakaOwnerId owner = 0; WakaGuid g;
                if (waka_pool_instance_at(vm->pool, sc->id, i, &owner, &g) != 0) continue;
                if (waka_vm_spawn_component(vm, owner, module_name, schema_name, restart_fn, error, error_size) != 0u) restarted++;
            }
        }
    }
    if (report) { report->restarted_owners = restarted; snprintf(report->message, sizeof(report->message), "Reloaded %s", module_name); }
    {
        WakaModuleInfo* mi_after = module_info_get(vm, module_name);
        if (mi_after) {
            size_t dbug_len = 0; const unsigned char* dbug = find_chunk_payload(data, size, "DBUG", &dbug_len);
            parse_dbug_path((const char*)dbug, dbug_len, mi_after->source_path, sizeof(mi_after->source_path));
        }
    }
    vm->stat_reloads++;
    vm_profile(vm, "waka_reload", 0);
    return 0;
}

int waka_vm_attach_component(WakaVm* vm, const char* schema_name, WakaOwnerId owner, uint64_t guid_lo, uint64_t guid_hi) {
    if (!vm || !vm->pool || !schema_name) return 1;
    const WakaComponentSchema* sc = waka_pool_find_schema(vm->pool, schema_name);
    if (!sc) return 1;
    WakaGuid g = { guid_lo, guid_hi };
    int rc = waka_pool_attach(vm->pool, sc->id, owner, g);
    /* W6.2: spawns are visible immediately; record so rollback destroys them. */
    if (rc == 0 && waka_tx_record_spawn(vm->tx, sc->id, owner) != 0) {
        (void)waka_pool_detach(vm->pool, sc->id, owner);
        return 1;
    }
    return rc;
}

int waka_vm_detach_component(WakaVm* vm, const char* schema_name, WakaOwnerId owner) {
    if (!vm || !vm->pool || !schema_name) return 1;
    const WakaComponentSchema* sc = waka_pool_find_schema(vm->pool, schema_name);
    if (!sc) return 1;
    if (!waka_pool_has_instance(vm->pool, sc->id, owner)) return 1;
    /* W6.2: despawns defer to the outermost commit; rollback keeps the instance. */
    return waka_tx_defer_despawn(vm->tx, sc->id, owner);
}

WakaFiberId waka_vm_spawn_component(WakaVm* vm, WakaOwnerId owner, const char* module_name, const char* schema_name, const char* fn_name, char* error, size_t error_size) {
    if (!vm || !vm->pool || !module_name || !schema_name || !fn_name) return 0u;
    const WakaComponentSchema* sc = waka_pool_find_schema(vm->pool, schema_name);
    if (!sc || !waka_pool_has_instance(vm->pool, sc->id, owner)) {
        if (error && error_size) snprintf(error, error_size, "Component '%s' not attached to owner", schema_name);
        return 0u;
    }
    lua_State* L = vm->state;
    if (!push_component_table(L, vm, module_name, schema_name)) {
        if (error && error_size) snprintf(error, error_size, "Module '%s' not loaded or not a table", module_name);
        lua_settop(L, 0); return 0u;
    }
    lua_getfield(L, -1, fn_name);
    if (!lua_isfunction(L, -1)) {
        if (error && error_size) snprintf(error, error_size, "Method '%s.%s' not found", module_name, fn_name);
        lua_settop(L, 0); return 0u;
    }
    WakaFiber* f = fiber_create(vm, owner, 0u, 0u, 0u, owner == WAKA_OWNER_WORLD ? 1 : 0);
    if (!f) {
        if (error && error_size) snprintf(error, error_size, "Failed to create component fiber");
        lua_settop(L, 0); return 0u;
    }
    snprintf(f->module_name, sizeof(f->module_name), "%s", module_name);
    snprintf(f->fn_name, sizeof(f->fn_name), "%s", fn_name ? fn_name : "");
    lua_xmove(L, f->L, 1); /* fn */
    push_comp_proxy(f->L, vm, sc->id, owner, module_name); /* self = engine-backed proxy */
    f->initial_nargs = 1;
    lua_settop(L, 0);
    return f->id;
}

int waka_vm_call_component(WakaVm* vm, WakaOwnerId owner, const char* module_name, const char* schema_name, const char* fn_name, char* error, size_t error_size) {
    if (!vm || !vm->pool || !module_name || !schema_name || !fn_name) return 1;
    struct HookCallInput in = { vm, owner, module_name, schema_name, fn_name, 0, 0.0 };
    int rc = lua_cpcall(vm->state, call_non_suspending_hook, &in);
    vm->active_budget_enforced = 0;
    if (rc != 0 && error && error_size) {
        const char* msg = lua_tostring(vm->state, -1);
        snprintf(error, error_size, "%s", msg ? msg : "Component call error");
    }
    lua_settop(vm->state, 0);
    return rc;
}

int waka_vm_load_pack_script(
    WakaVm* vm,
    const char* module_name,
    const WakaPackView* pack,
    const char* script_vpath,
    const WakaContainerPolicy* policy,
    char* error,
    size_t error_size)
{
    if (!vm || !module_name || !pack || !script_vpath) return 1;
    WakaPackEntryView ev;
    if (waka_pack_view_find_path(pack, script_vpath, &ev) != 0) {
        if (error && error_size) snprintf(error, error_size, "Pack script '%s' not found", script_vpath);
        return -1;
    }
    if (ev.asset_type != WAKA_PACK2_ASSET_SCRIPT || !ev.payload || !ev.payload_size) {
        if (error && error_size) snprintf(error, error_size, "Pack entry '%s' is not a SAGE_ASSET_SCRIPT (15)", script_vpath);
        return -1;
    }
    return waka_vm_load_container(vm, module_name, ev.payload, ev.payload_size, policy, error, error_size);
}

/* ---------- W8.4 profiling & budget counters ---------- */

int waka_vm_get_stats(const WakaVm* vm, WakaVmStats* out_stats) {
    if (!vm || !out_stats) return 1;
    memset(out_stats, 0, sizeof(*out_stats));
    out_stats->abi_version = WAKA_ABI_VERSION;
    out_stats->struct_size = (uint32_t)sizeof(*out_stats);
    out_stats->total_steps = vm->stat_total_steps;
    out_stats->total_instructions = vm->stat_total_instructions;
    out_stats->last_step_instructions = vm->stat_last_step_instructions;
    out_stats->max_instructions_per_step = vm->config.max_instructions_per_step;
    out_stats->native_calls = vm->stat_native_calls;
    out_stats->rollbacks = vm->stat_rollbacks;
    out_stats->reloads = vm->stat_reloads;
    out_stats->active_fibers = waka_vm_fiber_count(vm);
    out_stats->peak_fibers = vm->stat_peak_fibers;
    out_stats->memory_bytes = waka_vm_memory(vm);
    out_stats->memory_cap = vm->cap;
    return 0;
}

/* ---------- W8.2 / W8.3 runtime debugger & source map ---------- */

static void dbg_format_value(lua_State* L, int idx, char* type_out, size_t type_cap, char* val_out, size_t val_cap) {
    int t = lua_type(L, idx);
    const char* tname = lua_typename(L, t);
    if (type_out && type_cap) snprintf(type_out, type_cap, "%s", tname ? tname : "unknown");
    if (!val_out || !val_cap) return;
    if (t == LUA_TNIL) snprintf(val_out, val_cap, "nil");
    else if (t == LUA_TBOOLEAN) snprintf(val_out, val_cap, "%s", lua_toboolean(L, idx) ? "true" : "false");
    else if (t == LUA_TNUMBER) snprintf(val_out, val_cap, "%.12g", lua_tonumber(L, idx));
    else if (t == LUA_TSTRING) snprintf(val_out, val_cap, "\"%s\"", lua_tostring(L, idx));
    else if (t == LUA_TUSERDATA) {
        WakaCompProxy* p = (WakaCompProxy*)lua_touserdatatagged(L, idx, WAKA_COMP_UD_TAG);
        if (p && p->vm && p->vm->pool) {
            const WakaComponentSchema* sc = waka_pool_get_schema(p->vm->pool, p->schema_id);
            snprintf(val_out, val_cap, "<component %s owner=%llu>", sc ? sc->name : "?", (unsigned long long)p->owner);
        } else {
            snprintf(val_out, val_cap, "<userdata>");
        }
    } else if (t == LUA_TTABLE) snprintf(val_out, val_cap, "<table>");
    else if (t == LUA_TFUNCTION) snprintf(val_out, val_cap, "<function>");
    else snprintf(val_out, val_cap, "<%s>", tname ? tname : "value");
}

static const char* dbg_strip_chunk_prefix(const char* src) {
    if (!src) return "";
    if (src[0] == '=' || src[0] == '@') return src + 1;
    return src;
}

int waka_vm_debug_source_map(const WakaVm* vm, const char* module_name, int generated_line,
                             char* out_path, size_t path_cap, int* out_line) {
    if (!vm || !module_name) return 1;
    const char* clean = dbg_strip_chunk_prefix(module_name);
    for (size_t i = 0; i < vm->module_count; ++i) {
        if (strcmp(vm->modules[i].name, clean) == 0 ||
            (vm->modules[i].source_path[0] && strcmp(vm->modules[i].source_path, clean) == 0)) {
            if (out_path && path_cap)
                snprintf(out_path, path_cap, "%s",
                         vm->modules[i].source_path[0] ? vm->modules[i].source_path : vm->modules[i].name);
            if (out_line) *out_line = generated_line;
            return 0;
        }
    }
    if (out_path && path_cap) snprintf(out_path, path_cap, "%s", clean);
    if (out_line) *out_line = generated_line;
    return 0;
}

static int dbg_path_matches(const char* bp_path, const char* cur_path) {
    if (!bp_path || !bp_path[0] || !cur_path || !cur_path[0]) return 0;
    if (strcmp(bp_path, cur_path) == 0) return 1;
    size_t bl = strlen(bp_path), cl = strlen(cur_path);
    if (cl > bl && cur_path[cl - bl - 1u] == '/' && strcmp(cur_path + cl - bl, bp_path) == 0) return 1;
    if (bl > cl && bp_path[bl - cl - 1u] == '/' && strcmp(bp_path + bl - cl, cur_path) == 0) return 1;
    return 0;
}

static lua_State* dbg_thread_for_fiber(WakaVm* vm, WakaFiberId fiber_id) {
    if (!vm) return NULL;
    if (fiber_id == 0u) return vm->active_fiber ? vm->active_fiber->L : vm->state;
    WakaFiber* f = find_fiber(vm, fiber_id);
    return f ? f->L : NULL;
}

static int dbg_push_expr_path(WakaVm* vm, lua_State* L, int frame_level, const char* path) {
    if (!L || !path || !path[0]) return 0;
    char root[64];
    const char* dot = strchr(path, '.');
    size_t rlen = dot ? (size_t)(dot - path) : strlen(path);
    if (rlen == 0u || rlen >= sizeof(root)) return 0;
    memcpy(root, path, rlen);
    root[rlen] = '\0';

    int found = 0;
    /* 1. Search frame locals (reverse order so innermost shadow wins). */
    int matched_idx = 0;
    for (int i = 1; i <= 128; ++i) {
        const char* lname = lua_getlocal(L, frame_level, i);
        if (!lname) break;
        lua_pop(L, 1);
        if (strcmp(lname, root) == 0) matched_idx = i;
    }
    if (matched_idx > 0 && lua_getlocal(L, frame_level, matched_idx) != NULL) {
        found = 1;
    }
    /* 2. Fallback to loaded module table or module schema table. */
    if (!found && vm && vm->modules_ref != LUA_NOREF) {
        lua_getref(L, vm->modules_ref);
        lua_getfield(L, -1, root);
        if (!lua_isnil(L, -1)) {
            lua_remove(L, -2);
            found = 1;
        } else {
            lua_pop(L, 1);
            /* Also search by module schema_name (e.g. MissionFlow.stage). */
            for (size_t m = 0; m < vm->module_count; ++m) {
                if (strcmp(vm->modules[m].schema_name, root) == 0) {
                    lua_getfield(L, -1, vm->modules[m].name);
                    if (!lua_isnil(L, -1)) {
                        lua_remove(L, -2);
                        found = 1;
                        break;
                    }
                    lua_pop(L, 1);
                }
            }
            if (!found) lua_pop(L, 1);
        }
    }
    if (!found) return 0;

    /* Traverse dotted field chain (supports tables and WakaCompProxy userdata). */
    const char* p = dot;
    while (p && *p == '.') {
        p++;
        const char* next = strchr(p, '.');
        char seg[64];
        size_t slen = next ? (size_t)(next - p) : strlen(p);
        if (slen == 0u || slen >= sizeof(seg)) { lua_pop(L, 1); return 0; }
        memcpy(seg, p, slen);
        seg[slen] = '\0';
        int t = lua_type(L, -1);
        if (t != LUA_TTABLE && t != LUA_TUSERDATA) { lua_pop(L, 1); return 0; }
        lua_getfield(L, -1, seg);
        lua_remove(L, -2);
        p = next;
    }
    return 1;
}

static void trim_ws(const char* src, char* dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    size_t len = strlen(src);
    while (len > 0u && (src[len - 1u] == ' ' || src[len - 1u] == '\t' || src[len - 1u] == '\r' || src[len - 1u] == '\n')) len--;
    if (len >= cap) len = cap - 1u;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

int waka_vm_debug_eval(WakaVm* vm, WakaFiberId fiber_id, int frame_level,
                       const char* expr, char* out_val, size_t val_cap) {
    if (!vm || !expr || !out_val || val_cap == 0u) return 1;
    out_val[0] = '\0';
    lua_State* L = dbg_thread_for_fiber(vm, fiber_id);
    if (!L) return 1;

    char clean[160];
    trim_ws(expr, clean, sizeof(clean));
    if (!clean[0]) return 1;

    /* Check for simple binary comparison: ==, ~=, !=, >=, <=, >, < */
    const char* ops[] = { "==", "~=", "!=", ">=", "<=", ">", "<" };
    for (size_t oi = 0; oi < sizeof(ops) / sizeof(ops[0]); ++oi) {
        const char* pos = strstr(clean, ops[oi]);
        if (!pos) continue;
        char lhs_buf[96];
        size_t lraw = (size_t)(pos - clean);
        if (lraw >= sizeof(lhs_buf)) return 1;
        memcpy(lhs_buf, clean, lraw); lhs_buf[lraw] = '\0';
        char lhs[96], rhs[96];
        trim_ws(lhs_buf, lhs, sizeof(lhs));
        trim_ws(pos + strlen(ops[oi]), rhs, sizeof(rhs));
        if (!dbg_push_expr_path(vm, L, frame_level, lhs)) return 1;
        int t = lua_type(L, -1);
        int result = 0;
        if (t == LUA_TNUMBER) {
            double lv = lua_tonumber(L, -1);
            char* ep = NULL;
            double rv = strtod(rhs, &ep);
            if (!ep || ep == rhs) { lua_pop(L, 1); return 1; }
            if (oi == 0) result = (lv == rv);
            else if (oi == 1 || oi == 2) result = (lv != rv);
            else if (oi == 3) result = (lv >= rv);
            else if (oi == 4) result = (lv <= rv);
            else if (oi == 5) result = (lv > rv);
            else result = (lv < rv);
        } else if (t == LUA_TBOOLEAN) {
            int lv = lua_toboolean(L, -1) ? 1 : 0;
            int rv = (strcmp(rhs, "true") == 0) ? 1 : 0;
            if (oi == 0) result = (lv == rv);
            else if (oi == 1 || oi == 2) result = (lv != rv);
        } else if (t == LUA_TSTRING) {
            const char* lv = lua_tostring(L, -1);
            char rstr[96];
            size_t rl = strlen(rhs);
            if (rl >= 2u && rhs[0] == '"' && rhs[rl - 1u] == '"') {
                size_t inner = rl - 2u;
                if (inner >= sizeof(rstr)) inner = sizeof(rstr) - 1u;
                memcpy(rstr, rhs + 1u, inner); rstr[inner] = '\0';
            } else {
                snprintf(rstr, sizeof(rstr), "%s", rhs);
            }
            if (oi == 0) result = (strcmp(lv, rstr) == 0);
            else if (oi == 1 || oi == 2) result = (strcmp(lv, rstr) != 0);
        } else if (t == LUA_TNIL) {
            int is_nil_rhs = (strcmp(rhs, "nil") == 0);
            if (oi == 0) result = is_nil_rhs;
            else if (oi == 1 || oi == 2) result = !is_nil_rhs;
        }
        lua_pop(L, 1);
        snprintf(out_val, val_cap, "%s", result ? "true" : "false");
        return 0;
    }

    if (!dbg_push_expr_path(vm, L, frame_level, clean)) return 1;
    dbg_format_value(L, -1, NULL, 0u, out_val, val_cap);
    lua_pop(L, 1);
    return 0;
}

size_t waka_vm_debug_stack(WakaVm* vm, WakaFiberId fiber_id, WakaDebugFrame* out_frames, size_t capacity) {
    if (!vm || !out_frames || capacity == 0u) return 0u;
    lua_State* L = dbg_thread_for_fiber(vm, fiber_id);
    if (!L) return 0u;
    int depth = lua_stackdepth(L);
    size_t written = 0u;
    for (int lvl = 0; lvl < depth && written < capacity; ++lvl) {
        lua_Debug ar;
        memset(&ar, 0, sizeof(ar));
        if (!lua_getinfo(L, lvl, "sln", &ar)) break;
        WakaDebugFrame* fr = &out_frames[written++];
        memset(fr, 0, sizeof(*fr));
        fr->level = lvl;
        fr->generated_line = ar.currentline;
        snprintf(fr->function_name, sizeof(fr->function_name), "%s", ar.name ? ar.name : "<chunk>");
        (void)waka_vm_debug_source_map(vm, ar.source ? ar.source : "", ar.currentline,
                                       fr->source_path, sizeof(fr->source_path), &fr->line);
    }
    return written;
}

size_t waka_vm_debug_locals(WakaVm* vm, WakaFiberId fiber_id, int frame_level,
                            WakaDebugVar* out_vars, size_t capacity) {
    if (!vm || !out_vars || capacity == 0u) return 0u;
    lua_State* L = dbg_thread_for_fiber(vm, fiber_id);
    if (!L) return 0u;
    size_t written = 0u;
    for (int i = 1; i <= 128 && written < capacity; ++i) {
        const char* name = lua_getlocal(L, frame_level, i);
        if (!name) break;
        if (name[0] != '(') {
            WakaDebugVar* v = &out_vars[written++];
            memset(v, 0, sizeof(*v));
            snprintf(v->name, sizeof(v->name), "%s", name);
            dbg_format_value(L, -1, v->type, sizeof(v->type), v->value, sizeof(v->value));
        }
        lua_pop(L, 1);
    }
    return written;
}

static void waka_vm_debugstep(lua_State* L, lua_Debug* ar) {
    (void)ar;
    WakaVm* vm = vm_from_L(L);
    if (!vm || !vm->dbg_handler || vm->dbg_in_handler) return;

    lua_Debug info;
    memset(&info, 0, sizeof(info));
    if (!lua_getinfo(L, 0, "sln", &info)) return;
    if (info.currentline <= 0) return;

    char mapped_path[128];
    int mapped_line = info.currentline;
    (void)waka_vm_debug_source_map(vm, info.source ? info.source : "", info.currentline,
                                   mapped_path, sizeof(mapped_path), &mapped_line);
    int depth = lua_stackdepth(L);
    if (vm->dbg_last_L == L && vm->dbg_last_line == mapped_line && vm->dbg_last_depth == depth) {
        return;
    }
    vm->dbg_last_L = L;
    vm->dbg_last_line = mapped_line;
    vm->dbg_last_depth = depth;

    WakaDebugEventKind ev_kind = (WakaDebugEventKind)0;
    uint32_t hit_bp_id = 0u;

    /* 1. Check breakpoints (including optional condition). */
    for (size_t i = 0; i < vm->dbg_bp_count; ++i) {
        const WakaBreakpoint* bp = &vm->dbg_bps[i];
        if (bp->line == mapped_line && dbg_path_matches(bp->source_path, mapped_path)) {
            int cond_ok = 1;
            if (bp->condition[0]) {
                char cond_val[64];
                vm->dbg_in_handler = 1;
                int erc = waka_vm_debug_eval(vm, vm->active_fiber ? vm->active_fiber->id : 0u, 0,
                                             bp->condition, cond_val, sizeof(cond_val));
                vm->dbg_in_handler = 0;
                cond_ok = (erc == 0 && strcmp(cond_val, "false") != 0 && strcmp(cond_val, "nil") != 0);
            }
            if (cond_ok) {
                ev_kind = WAKA_DBG_EVENT_BREAKPOINT;
                hit_bp_id = bp->id;
                break;
            }
        }
    }

    /* 2. Check pause or stepping actions if no breakpoint hit. */
    if (!ev_kind && vm->dbg_pause_requested) {
        vm->dbg_pause_requested = 0;
        ev_kind = WAKA_DBG_EVENT_PAUSE;
    } else if (!ev_kind) {
        if (vm->dbg_action == WAKA_DBG_STEP_IN) {
            ev_kind = WAKA_DBG_EVENT_STEP;
        } else if (vm->dbg_action == WAKA_DBG_STEP_OVER &&
                   (vm->dbg_step_L == NULL || vm->dbg_step_L == L) &&
                   depth <= vm->dbg_step_target_depth) {
            ev_kind = WAKA_DBG_EVENT_STEP;
        } else if (vm->dbg_action == WAKA_DBG_STEP_OUT &&
                   (vm->dbg_step_L == NULL || vm->dbg_step_L == L) &&
                   depth < vm->dbg_step_target_depth) {
            ev_kind = WAKA_DBG_EVENT_STEP;
        }
    }

    if (!ev_kind) return;

    WakaDebugStopInfo stop;
    memset(&stop, 0, sizeof(stop));
    stop.kind = ev_kind;
    stop.breakpoint_id = hit_bp_id;
    stop.fiber_id = vm->active_fiber ? vm->active_fiber->id : 0u;
    stop.owner = vm->active_fiber ? vm->active_fiber->owner : WAKA_OWNER_WORLD;
    snprintf(stop.source_path, sizeof(stop.source_path), "%s", mapped_path);
    stop.line = mapped_line;
    snprintf(stop.function_name, sizeof(stop.function_name), "%s", info.name ? info.name : "<chunk>");

    vm->dbg_in_handler = 1;
    WakaDebugAction next = vm->dbg_handler(vm, &stop, vm->dbg_user);
    vm->dbg_in_handler = 0;

    vm->dbg_action = next;
    vm->dbg_step_L = L;
    vm->dbg_step_target_depth = depth;
}

int waka_vm_debug_attach(WakaVm* vm, WakaDebugHandlerFn handler, void* user) {
    if (!vm || !vm->state || !handler) return 1;
    vm->dbg_handler = handler;
    vm->dbg_user = user;
    vm->dbg_action = WAKA_DBG_CONTINUE;
    vm->dbg_pause_requested = 0;
    vm->dbg_last_L = NULL;
    vm->dbg_last_line = -1;
    vm->dbg_last_depth = -1;
    lua_callbacks(vm->state)->debugstep = waka_vm_debugstep;
    lua_singlestep(vm->state, 1);
    for (size_t i = 0; i < vm->fiber_count; ++i) {
        if (vm->fibers[i] && vm->fibers[i]->L) lua_singlestep(vm->fibers[i]->L, 1);
    }
    return 0;
}

void waka_vm_debug_detach(WakaVm* vm) {
    if (!vm) return;
    vm->dbg_handler = NULL;
    vm->dbg_user = NULL;
    vm->dbg_action = WAKA_DBG_CONTINUE;
    vm->dbg_pause_requested = 0;
    if (vm->state) {
        lua_callbacks(vm->state)->debugstep = NULL;
        lua_singlestep(vm->state, 0);
    }
    for (size_t i = 0; i < vm->fiber_count; ++i) {
        if (vm->fibers[i] && vm->fibers[i]->L) lua_singlestep(vm->fibers[i]->L, 0);
    }
}

uint32_t waka_vm_debug_add_breakpoint(WakaVm* vm, const char* source_path, int line, const char* condition) {
    if (!vm || !source_path || !source_path[0] || line <= 0) return 0u;
    if (vm->dbg_bp_count == vm->dbg_bp_cap) {
        size_t ncap = vm->dbg_bp_cap ? vm->dbg_bp_cap * 2u : 8u;
        WakaBreakpoint* nb = (WakaBreakpoint*)waka_rt_realloc(
            vm, vm->dbg_bps, vm->dbg_bp_cap * sizeof(WakaBreakpoint), ncap * sizeof(WakaBreakpoint));
        if (!nb) return 0u;
        vm->dbg_bps = nb;
        vm->dbg_bp_cap = ncap;
    }
    WakaBreakpoint* bp = &vm->dbg_bps[vm->dbg_bp_count++];
    memset(bp, 0, sizeof(*bp));
    bp->id = ++vm->dbg_next_bp_id;
    snprintf(bp->source_path, sizeof(bp->source_path), "%s", source_path);
    bp->line = line;
    if (condition && condition[0]) snprintf(bp->condition, sizeof(bp->condition), "%s", condition);
    return bp->id;
}

int waka_vm_debug_remove_breakpoint(WakaVm* vm, uint32_t bp_id) {
    if (!vm || bp_id == 0u) return 1;
    for (size_t i = 0; i < vm->dbg_bp_count; ++i) {
        if (vm->dbg_bps[i].id == bp_id) {
            if (i + 1u < vm->dbg_bp_count) {
                memmove(&vm->dbg_bps[i], &vm->dbg_bps[i + 1u],
                        (vm->dbg_bp_count - i - 1u) * sizeof(WakaBreakpoint));
            }
            vm->dbg_bp_count--;
            return 0;
        }
    }
    return 1;
}

void waka_vm_debug_clear_breakpoints(WakaVm* vm) {
    if (vm) vm->dbg_bp_count = 0u;
}

int waka_vm_debug_pause(WakaVm* vm) {
    if (!vm || !vm->dbg_handler) return 1;
    vm->dbg_pause_requested = 1;
    return 0;
}

/* ---------- U0: Deterministic package shims & lazy module loader ---------- */

static int waka_shim_os_clock(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    double sec = (double)vm_now_tick(vm) * vm->config.fixed_step_seconds;
    lua_pushnumber(L, sec);
    return 1;
}

static int waka_shim_noop(lua_State* L) {
    (void)L;
    return 0;
}

static int waka_shim_warn(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    vm->stat_pkg_warns++;
    return 0;
}

static int waka_shim_debug_traceback(lua_State* L) {
    const char* msg = lua_isstring(L, 1) ? lua_tostring(L, 1) : "";
    const char* trace = lua_debugtrace(L);
    if (msg && msg[0]) {
        lua_pushfstring(L, "%s\n%s", msg, trace ? trace : "");
    } else {
        lua_pushstring(L, trace ? trace : "");
    }
    return 1;
}

static int waka_shim_debug_info(lua_State* L) {
    /* Safe subset of Luau debug.info(fn_or_level, what) — read-only metadata only. */
    const char* what = luaL_optstring(L, 2, "sln");
    lua_Debug ar;
    memset(&ar, 0, sizeof(ar));
    int ok = 0;
    if (lua_isnumber(L, 1)) {
        int level = (int)lua_tointeger(L, 1);
        ok = lua_getinfo(L, level, what, &ar);
    } else if (lua_isfunction(L, 1)) {
        lua_pushvalue(L, 1);
        ok = lua_getinfo(L, -1, what, &ar);
    }
    if (!ok) return 0;
    int nret = 0;
    for (const char* p = what; *p; ++p) {
        if (*p == 's') { lua_pushstring(L, ar.short_src ? ar.short_src : ""); nret++; }
        else if (*p == 'l') { lua_pushinteger(L, ar.currentline); nret++; }
        else if (*p == 'n') { lua_pushstring(L, ar.name ? ar.name : ""); nret++; }
        else if (*p == 'a') { lua_pushinteger(L, ar.nparams); lua_pushboolean(L, ar.isvararg); nret += 2; }
        else if (*p == 'f') { lua_pushnil(L); nret++; }
    }
    return nret;
}

static int waka_shim_task_enqueue(lua_State* L, int fn_idx, uint64_t delay_ticks) {
    WakaVm* vm = vm_from_L(L);
    if (!lua_isfunction(L, fn_idx)) luaL_error(L, "task expects a function");
    int top = lua_gettop(L);
    int argc = top - fn_idx;
    if (argc < 0) argc = 0;
    if (vm->pkg_task_count == vm->pkg_task_cap) {
        size_t ncap = vm->pkg_task_cap ? vm->pkg_task_cap * 2u : 16u;
        WakaPkgTask* nt = (WakaPkgTask*)waka_rt_realloc(
            vm, vm->pkg_tasks, vm->pkg_task_cap * sizeof(WakaPkgTask), ncap * sizeof(WakaPkgTask));
        if (!nt) luaL_error(L, "Out of memory queueing deterministic task");
        vm->pkg_tasks = nt;
        vm->pkg_task_cap = ncap;
    }
    lua_pushvalue(L, fn_idx);
    int fn_ref = lua_ref(L, -1);
    lua_pop(L, 1);
    int args_ref = LUA_NOREF;
    if (argc > 0) {
        lua_createtable(L, argc, 1);
        int tbl = lua_gettop(L);
        lua_pushinteger(L, argc);
        lua_setfield(L, tbl, "n");
        for (int i = 1; i <= argc; ++i) {
            lua_pushvalue(L, fn_idx + i);
            lua_rawseti(L, tbl, i);
        }
        args_ref = lua_ref(L, tbl);
        lua_pop(L, 1);
    }
    WakaPkgTask* t = &vm->pkg_tasks[vm->pkg_task_count++];
    t->id = ++vm->next_pkg_task_id;
    t->wake_tick = vm_now_tick(vm) + delay_ticks;
    t->fn_ref = fn_ref;
    t->args_ref = args_ref;
    t->cancelled = 0;
    lua_pushnumber(L, (double)t->id);
    return 1;
}

static int waka_shim_task_defer(lua_State* L) {
    return waka_shim_task_enqueue(L, 1, 0u);
}

static int waka_shim_task_delay(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    double sec = luaL_optnumber(L, 1, 0.0);
    uint64_t ticks = 0u;
    if (sec > 0.0 && isfinite(sec) && vm->config.fixed_step_seconds > 0.0) {
        ticks = (uint64_t)ceil(sec / vm->config.fixed_step_seconds);
    }
    return waka_shim_task_enqueue(L, 2, ticks);
}

static int waka_shim_task_cancel(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    if (!lua_isnumber(L, 1)) return 0;
    uint64_t id = (uint64_t)lua_tonumber(L, 1);
    for (size_t i = 0; i < vm->pkg_task_count; ++i) {
        if (vm->pkg_tasks[i].id == id) {
            vm->pkg_tasks[i].cancelled = 1;
            break;
        }
    }
    return 0;
}

static int waka_shim_task_spawn_fiber(lua_State* L) {
    if (lua_isstring(L, 1)) {
        WakaVm* vm = vm_from_L(L);
        const char* mod = lua_tostring(L, 1);
        const char* fn = lua_isstring(L, 2) ? lua_tostring(L, 2) : NULL;
        char err[256];
        err[0] = '\0';
        WakaFiberId id = waka_vm_spawn(vm, WAKA_OWNER_WORLD, mod, fn, err, sizeof(err));
        if (id == 0u) luaL_error(L, "%s", err[0] ? err : "spawn_fiber failed");
        lua_pushnumber(L, (double)id);
        return 1;
    }
    return waka_lua_spawn_detached(L);
}

static int waka_shim_task_cancel_fiber(lua_State* L) {
    WakaVm* vm = vm_from_L(L);
    if (!lua_isnumber(L, 1)) return 0;
    WakaFiberId id = (WakaFiberId)lua_tonumber(L, 1);
    if (id != 0u) {
        (void)waka_vm_cancel_fiber(vm, id);
    }
    return 0;
}

static int install_package_shims_protected(lua_State* L) {
    WakaVm* vm = (WakaVm*)lua_touserdata(L, 1);
    lua_setreadonly(L, LUA_GLOBALSINDEX, 0);

    /* os: ONLY deterministic tick-clock os.clock */
    lua_createtable(L, 0, 1);
    lua_pushcfunction(L, waka_shim_os_clock, "clock");
    lua_setfield(L, -2, "clock");
    lua_setreadonly(L, -1, 1);
    lua_setglobal(L, "os");

    /* debug: ONLY read-only stack inspection + profile no-ops */
    lua_createtable(L, 0, 4);
    lua_pushcfunction(L, waka_shim_debug_info, "info");
    lua_setfield(L, -2, "info");
    lua_pushcfunction(L, waka_shim_debug_traceback, "traceback");
    lua_setfield(L, -2, "traceback");
    lua_pushcfunction(L, waka_shim_noop, "profilebegin");
    lua_setfield(L, -2, "profilebegin");
    lua_pushcfunction(L, waka_shim_noop, "profileend");
    lua_setfield(L, -2, "profileend");
    lua_setreadonly(L, -1, 1);
    lua_setglobal(L, "debug");

    /* task: deterministic single-tick/tick-clock task queue + structured-concurrency fibers (U1) */
    lua_createtable(L, 0, 6);
    lua_pushcfunction(L, waka_shim_task_defer, "defer");
    lua_setfield(L, -2, "defer");
    lua_pushcfunction(L, waka_shim_task_delay, "delay");
    lua_setfield(L, -2, "delay");
    lua_pushcfunction(L, waka_shim_task_defer, "spawn");
    lua_setfield(L, -2, "spawn");
    lua_pushcfunction(L, waka_shim_task_cancel, "cancel");
    lua_setfield(L, -2, "cancel");
    lua_pushcfunction(L, waka_shim_task_spawn_fiber, "spawn_fiber");
    lua_setfield(L, -2, "spawn_fiber");
    lua_pushcfunction(L, waka_shim_task_cancel_fiber, "cancel_fiber");
    lua_setfield(L, -2, "cancel_fiber");
    lua_setreadonly(L, -1, 1);
    lua_setglobal(L, "task");

    /* warn: deterministic sink */
    lua_pushcfunction(L, waka_shim_warn, "warn");
    lua_setglobal(L, "warn");

    /* _G: read-only React feature flags ONLY (never exposes real global table) */
    lua_createtable(L, 0, 6);
    lua_pushboolean(L, 0); lua_setfield(L, -2, "__DEV__");
    lua_pushboolean(L, 0); lua_setfield(L, -2, "__PROFILE__");
    lua_pushboolean(L, 0); lua_setfield(L, -2, "__EXPERIMENTAL__");
    lua_pushboolean(L, 0); lua_setfield(L, -2, "__COMPAT_WARNINGS__");
    lua_pushboolean(L, 0); lua_setfield(L, -2, "__DISABLE_ALL_WARNINGS_EXCEPT_PROP_VALIDATION__");
    lua_pushboolean(L, 1); lua_setfield(L, -2, "__ROACT_17_MOCK_SCHEDULER__");
    lua_setreadonly(L, -1, 1);
    lua_setglobal(L, "_G");

    lua_setreadonly(L, LUA_GLOBALSINDEX, 1);
    vm->pkg_shims_installed = 1;
    return 0;
}

int waka_vm_install_package_shims(WakaVm* vm) {
    if (!vm || !vm->state) return 1;
    if (vm->pkg_shims_installed) return 0;
    return lua_cpcall(vm->state, install_package_shims_protected, vm) == 0 ? 0 : 1;
}

static int flush_pkg_task_protected(lua_State* L) {
    WakaPkgTask* t = (WakaPkgTask*)lua_touserdata(L, 1);
    lua_getref(L, t->fn_ref);
    int argc = 0;
    if (t->args_ref != LUA_NOREF) {
        lua_getref(L, t->args_ref);
        int tbl = lua_gettop(L);
        lua_getfield(L, tbl, "n");
        argc = (int)lua_tointeger(L, -1);
        lua_pop(L, 1);
        for (int i = 1; i <= argc; ++i) lua_rawgeti(L, tbl, i);
        lua_remove(L, tbl);
    }
    lua_call(L, argc, 0);
    return 0;
}

int waka_vm_flush_package_tasks(WakaVm* vm, char* error, size_t error_size) {
    if (!vm || !vm->state) return 1;
    uint64_t now = vm_now_tick(vm);
    int passes = 0;
    while (passes < 64) {
        size_t run_idx = vm->pkg_task_count;
        for (size_t i = 0; i < vm->pkg_task_count; ++i) {
            if (!vm->pkg_tasks[i].cancelled && vm->pkg_tasks[i].wake_tick <= now) {
                run_idx = i;
                break;
            }
        }
        if (run_idx == vm->pkg_task_count) break;
        WakaPkgTask task = vm->pkg_tasks[run_idx];
        vm->pkg_tasks[run_idx].cancelled = 1;
        vm->pkg_tasks[run_idx].fn_ref = LUA_NOREF;
        vm->pkg_tasks[run_idx].args_ref = LUA_NOREF;

        vm->active_fiber = NULL;
        vm->active_budget_enforced = 1;
        vm->main_budget_remaining = vm->config.max_instructions_per_step;
        int rc = lua_cpcall(vm->state, flush_pkg_task_protected, &task);
        vm->active_budget_enforced = 0;
        {
            uint32_t used_now = (vm->main_budget_remaining <= vm->config.max_instructions_per_step)
                ? (vm->config.max_instructions_per_step - vm->main_budget_remaining) : 0u;
            vm->stat_cur_step_instructions += used_now;
            vm->stat_total_instructions += used_now;
        }

        if (task.fn_ref != LUA_NOREF) lua_unref(vm->state, task.fn_ref);
        if (task.args_ref != LUA_NOREF) lua_unref(vm->state, task.args_ref);
        if (rc != 0) {
            const char* message = lua_tostring(vm->state, -1);
            if (error && error_size) snprintf(error, error_size, "%s", message ? message : "Package task error");
            lua_settop(vm->state, 0);
            return 1;
        }
        lua_settop(vm->state, 0);
        passes++;
    }
    /* Compact completed/cancelled tasks */
    size_t dst = 0u;
    for (size_t i = 0; i < vm->pkg_task_count; ++i) {
        if (vm->pkg_tasks[i].cancelled) {
            if (vm->pkg_tasks[i].fn_ref != LUA_NOREF) lua_unref(vm->state, vm->pkg_tasks[i].fn_ref);
            if (vm->pkg_tasks[i].args_ref != LUA_NOREF) lua_unref(vm->state, vm->pkg_tasks[i].args_ref);
        } else {
            vm->pkg_tasks[dst++] = vm->pkg_tasks[i];
        }
    }
    vm->pkg_task_count = dst;
    return 0;
}

int waka_vm_add_module_alias(WakaVm* vm, const char* alias, const char* target_path) {
    if (!vm || !alias || !alias[0] || !target_path || !target_path[0]) return 1;
    for (size_t i = 0; i < vm->alias_count; ++i) {
        if (strcmp(vm->aliases[i].alias, alias) == 0) {
            snprintf(vm->aliases[i].target, sizeof(vm->aliases[i].target), "%s", target_path);
            return 0;
        }
    }
    if (vm->alias_count == vm->alias_cap) {
        size_t ncap = vm->alias_cap ? vm->alias_cap * 2u : 16u;
        WakaModuleAlias* na = (WakaModuleAlias*)waka_rt_realloc(
            vm, vm->aliases, vm->alias_cap * sizeof(WakaModuleAlias), ncap * sizeof(WakaModuleAlias));
        if (!na) return 1;
        vm->aliases = na;
        vm->alias_cap = ncap;
    }
    WakaModuleAlias* e = &vm->aliases[vm->alias_count++];
    snprintf(e->alias, sizeof(e->alias), "%s", alias);
    snprintf(e->target, sizeof(e->target), "%s", target_path);
    return 0;
}

int waka_vm_register_module_container(WakaVm* vm, const char* module_name,
                                      const void* data, size_t size,
                                      const WakaContainerPolicy* policy,
                                      char* error, size_t error_size) {
    if (!vm || !module_name || !module_name[0] || !data || !size) return 1;
    WakaContainerView view;
    int result = waka_container_validate(data, size, policy, &view);
    if (result != 0) {
        if (error && error_size)
            snprintf(error, error_size, "W500%d: Invalid SAGEWAK1 package container", result);
        return -result;
    }
    unsigned char* copy = (unsigned char*)waka_rt_alloc(vm, view.code_size);
    if (!copy) {
        if (error && error_size) snprintf(error, error_size, "Out of memory storing package bytecode");
        return -1;
    }
    memcpy(copy, view.code, view.code_size);
    WakaLazyModule* existing = find_lazy_module(vm, module_name);
    if (existing) {
        waka_rt_free(vm, existing->bytecode, existing->bytecode_size);
        existing->bytecode = copy;
        existing->bytecode_size = view.code_size;
        existing->loading = 0;
        return 0;
    }
    if (vm->lazy_count == vm->lazy_cap) {
        size_t ncap = vm->lazy_cap ? vm->lazy_cap * 2u : 32u;
        WakaLazyModule* nl = (WakaLazyModule*)waka_rt_realloc(
            vm, vm->lazy_modules, vm->lazy_cap * sizeof(WakaLazyModule), ncap * sizeof(WakaLazyModule));
        if (!nl) {
            waka_rt_free(vm, copy, view.code_size);
            return -1;
        }
        vm->lazy_modules = nl;
        vm->lazy_cap = ncap;
    }
    WakaLazyModule* m = &vm->lazy_modules[vm->lazy_count++];
    memset(m, 0, sizeof(*m));
    snprintf(m->name, sizeof(m->name), "%s", module_name);
    m->bytecode = copy;
    m->bytecode_size = view.code_size;
    return 0;
}
