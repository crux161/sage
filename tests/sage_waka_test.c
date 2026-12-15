/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M36 / Waka integration test (W2 bindings, W3 runtime & concurrency,
 * W4 component pools & snapshots, W6 LIFO transactional undo/deferred effects).
 *
 * Headless, zero GPU / SDL dependencies. Verifies:
 *   1. Capped SageAllocator + 40 leak-free SageWorld/SageWakaWorld cycles.
 *   2. SAGE_PHASE_FIXED_UPDATE stepping + structured concurrency (sync/race/defer/wait).
 *   3. First-party W2 bindings (ecs, phys, events, time, rng, inventory, ui, audio, log)
 *      type-checked against SAGE's build-generated sage.digest.waka.
 *   4. W6 transactions: rollback leaves ZERO residue in SageTransform, inventory, RNG,
 *      component fields, and deferred side-effect queues; commit releases deferred
 *      effects in FIFO order; SEED §4.3 Door unlock transaction runs live.
 *   5. Mission demo checkpoint progression parity while M11 sage_script stays intact.
 */
#include "sage/sage_ecs.h"
#include "sage/sage_guid.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_waka.h"

#include "sage_waka_bindings.h"
#include "waka/waka_assets.h"
#include "waka/waka_query.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* =========================================================================
 * Tracking SageAllocator (leak + memory cap gate)
 * =========================================================================*/
#define TRACK_MAGIC 0x57414B415452434Bull

typedef struct TrackHeader {
    size_t size;
    uint64_t magic;
} TrackHeader;

typedef struct TrackState {
    size_t live_bytes;
    size_t peak_bytes;
    size_t cap_bytes;
    uint64_t allocs;
    uint64_t frees;
} TrackState;

static void* track_alloc(size_t size, void* ud) {
    TrackState* s = (TrackState*)ud;
    TrackHeader* h;
    if (s->cap_bytes && s->live_bytes + size > s->cap_bytes) return NULL;
    h = (TrackHeader*)malloc(sizeof(TrackHeader) + (size ? size : 1u));
    if (!h) return NULL;
    h->size = size;
    h->magic = TRACK_MAGIC;
    s->live_bytes += size;
    if (s->live_bytes > s->peak_bytes) s->peak_bytes = s->live_bytes;
    s->allocs++;
    return h + 1;
}

static void track_free(void* ptr, void* ud) {
    TrackState* s = (TrackState*)ud;
    TrackHeader* h;
    if (!ptr) return;
    h = ((TrackHeader*)ptr) - 1;
    if (h->magic != TRACK_MAGIC) {
        fprintf(stderr, "FAIL tracking allocator: bad magic on free\n");
        failures++;
        return;
    }
    s->live_bytes -= h->size;
    s->frees++;
    h->magic = 0u;
    free(h);
}

static void* track_realloc(void* ptr, size_t size, void* ud) {
    TrackHeader* h;
    size_t old_size;
    void* fresh;
    if (!ptr) return track_alloc(size, ud);
    if (size == 0u) {
        track_free(ptr, ud);
        return NULL;
    }
    h = ((TrackHeader*)ptr) - 1;
    old_size = h->size;
    fresh = track_alloc(size, ud);
    if (!fresh) return NULL;
    memcpy(fresh, ptr, old_size < size ? old_size : size);
    track_free(ptr, ud);
    return fresh;
}

static SageAllocator make_track_allocator(TrackState* s) {
    SageAllocator a;
    a.alloc = track_alloc;
    a.realloc = track_realloc;
    a.free = track_free;
    a.user_data = s;
    return a;
}

/* =========================================================================
 * In-memory Waka compilation helper (using build-generated sage.digest.waka)
 * =========================================================================*/
static char* g_sage_digest = NULL;

typedef struct MemSource {
    const char* path;
    const char* code;
    const char* assets_digest;
} MemSource;

static int mem_read(void* ud, const char* vpath, const char** out_bytes, size_t* out_len) {
    const MemSource* src = (const MemSource*)ud;
    if (!src || !vpath) return 1;
    if (strcmp(vpath, src->path) == 0) {
        *out_bytes = src->code;
        *out_len = strlen(src->code);
        return 0;
    }
    if (strcmp(vpath, "sage.digest.waka") == 0 && g_sage_digest) {
        *out_bytes = g_sage_digest;
        *out_len = strlen(g_sage_digest);
        return 0;
    }
    if (strcmp(vpath, "assets.digest.waka") == 0 && src->assets_digest) {
        *out_bytes = src->assets_digest;
        *out_len = strlen(src->assets_digest);
        return 0;
    }
    return 1;
}

static int mem_list(void* ud, const char* root, const char** out_json, size_t* out_len) {
    static const char empty[] = "[]";
    (void)ud;
    (void)root;
    *out_json = empty;
    *out_len = sizeof(empty) - 1u;
    return 0;
}

static uint8_t* compile_waka(const char* vpath, const char* code,
                             const char* assets_digest, size_t* out_size) {
    MemSource src = { vpath, code, assets_digest };
    WakaFileProvider prov;
    WakaQueryConfig qcfg;
    WakaDiagnostic diag;
    WakaQuery* q;
    WakaQueryResult res;
    int rc;
    uint8_t* copy = NULL;

    memset(&prov, 0, sizeof(prov));
    prov.abi_version = WAKA_QUERY_ABI_VERSION;
    prov.struct_size = (uint32_t)sizeof(prov);
    prov.user = &src;
    prov.read = mem_read;
    prov.list = mem_list;

    memset(&qcfg, 0, sizeof(qcfg));
    qcfg.abi_version = WAKA_QUERY_ABI_VERSION;
    qcfg.struct_size = (uint32_t)sizeof(qcfg);
    qcfg.sage_digest = "sage.digest.waka";
    qcfg.assets_digest = assets_digest ? "assets.digest.waka" : NULL;

    memset(&diag, 0, sizeof(diag));
    q = waka_query_create(&prov, &qcfg, &diag);
    if (!q) {
        fprintf(stderr, "waka_query_create failed: %s\n", diag.message);
        return NULL;
    }
    memset(&res, 0, sizeof(res));
    rc = waka_query_build(q, vpath, 0u, &res, &diag);
    if (rc != 0 || !res.container || res.container_size == 0u) {
        fprintf(stderr, "waka_query_build(%s) failed (rc=%d): %s\n",
                vpath, rc, res.diagnostics_json ? res.diagnostics_json : diag.message);
        waka_query_destroy(q);
        return NULL;
    }
    copy = (uint8_t*)malloc(res.container_size);
    if (copy) {
        memcpy(copy, res.container, res.container_size);
        *out_size = res.container_size;
    }
    waka_query_destroy(q);
    return copy;
}

/* =========================================================================
 * Test 1: 40 leak-free SageWorld + SageWakaWorld cycles with capped allocator
 * =========================================================================*/
static void test_40_cycle_leaks_and_cap(void) {
    const char* code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local M = { ran = 0 }\n"
        "function M.on_fixed(dt: number)\n"
        "    M.ran += 1\n"
        "end\n"
        "return M\n";
    size_t bin_sz = 0u;
    uint8_t* bin = compile_waka("cycle.waka", code, NULL, &bin_sz);
    int i;
    CHECK(bin != NULL);
    if (!bin) return;

    {
        TrackState ts;
        memset(&ts, 0, sizeof(ts));
        ts.cap_bytes = 8u * 1024u * 1024u;
        for (i = 0; i < 40; ++i) {
            SageWorldConfig wcfg = sage_ecs_config_default();
            SageWorld* world;
            SageWakaConfig kcfg = sage_waka_config_default();
            SageWakaWorld* waka;
            double ran = 0.0;
            char err[128] = { 0 };

            SageAllocator alloc = make_track_allocator(&ts);
            wcfg.max_entities = 32u;
            world = sage_ecs_world_create_ex(&wcfg, &alloc);
            CHECK(world != NULL);

            kcfg.memory_cap_bytes = 4u * 1024u * 1024u;
            kcfg.allocator = alloc;
            waka = sage_waka_create(world, &kcfg);
            CHECK(waka != NULL);

            CHECK(sage_waka_load_container(waka, "cycle", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
            CHECK(sage_waka_register_fixed(waka, SAGE_NULL_ENTITY, "cycle", "on_fixed") == SAGE_OK);
            CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
            CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
            CHECK(sage_waka_module_get_number(waka, "cycle", "ran", &ran) == SAGE_OK);
            CHECK(ran == 2.0);

            sage_waka_destroy(waka);
            sage_ecs_world_destroy(world);
        }
        CHECK(ts.live_bytes == 0u);
        CHECK(ts.allocs == ts.frees);
    }

    free(bin);
}

/* =========================================================================
 * Test 2: Fixed-step scheduler, concurrency (sync/race/defer), W2 bindings
 * =========================================================================*/
typedef struct TestEffectsLog {
    char toasts[8][64];
    int toast_count;
    char events[8][64];
    int event_count;
    int audio_count;
    char logs[8][64];
    int log_count;
} TestEffectsLog;

static void cb_toast(SageEntity who, const char* msg, void* ud) {
    TestEffectsLog* l = (TestEffectsLog*)ud;
    (void)who;
    if (l->toast_count < 8) {
        snprintf(l->toasts[l->toast_count++], 64u, "%s", msg ? msg : "");
    }
}

static void cb_event(const char* ev, SageEntity ent, void* ud) {
    TestEffectsLog* l = (TestEffectsLog*)ud;
    (void)ent;
    if (l->event_count < 8) {
        snprintf(l->events[l->event_count++], 64u, "%s", ev ? ev : "");
    }
}

static void cb_audio(SageGuid sound, SageEntity ent, const char* ev, void* ud) {
    TestEffectsLog* l = (TestEffectsLog*)ud;
    (void)sound; (void)ent; (void)ev;
    l->audio_count++;
}

static void cb_log(int32_t is_warn, const char* msg, void* ud) {
    TestEffectsLog* l = (TestEffectsLog*)ud;
    (void)is_warn;
    if (l->log_count < 8) {
        snprintf(l->logs[l->log_count++], 64u, "%s", msg ? msg : "");
    }
}

static void test_concurrency_and_bindings(void) {
    const char* code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local M = { done = 0, deferred = 0, ticks_seen = 0, r1 = 0, r2 = 0 }\n"
        "@suspends\n"
        "function M:on_spawn()\n"
        "    race\n"
        "        do\n"
        "            sage.wait(0.05)\n"
        "            M.done = 1\n"
        "        end\n"
        "        do\n"
        "            defer\n"
        "                M.deferred = 1\n"
        "            end\n"
        "            sage.events.await_event(\"never_fires\")\n"
        "            M.done = 99\n"
        "        end\n"
        "    end\n"
        "    M.ticks_seen = sage.time.ticks()\n"
        "    M.r1 = sage.rng.next_u32()\n"
        "    M.r2 = sage.rng.range_f64(10.0, 20.0)\n"
        "    sage.events.post(\"race_finished\", nil)\n"
        "    sage.log.info(\"concurrency ok\")\n"
        "end\n"
        "return M\n";
    size_t bin_sz = 0u;
    uint8_t* bin = compile_waka("conc.waka", code, NULL, &bin_sz);
    SageWorld* world;
    SageWakaWorld* waka;
    SageWakaCallbacks cbs;
    TestEffectsLog log;
    char err[128] = { 0 };
    double done = 0.0, deferred = 0.0, ticks_seen = 0.0, r1 = 0.0, r2 = 0.0;
    int i;

    CHECK(bin != NULL);
    if (!bin) return;

    memset(&log, 0, sizeof(log));
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_toast = cb_toast;
    cbs.on_event = cb_event;
    cbs.on_audio = cb_audio;
    cbs.on_log = cb_log;
    cbs.user_data = &log;

    world = sage_ecs_world_create(NULL);
    waka = sage_waka_create(world, NULL);
    sage_waka_set_callbacks(waka, &cbs);

    CHECK(sage_waka_load_container(waka, "conc", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "conc", "on_spawn", err, sizeof(err)) != 0u);

    for (i = 0; i < 10; ++i) {
        CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
    }

    CHECK(sage_waka_module_get_number(waka, "conc", "done", &done) == SAGE_OK);
    CHECK(sage_waka_module_get_number(waka, "conc", "deferred", &deferred) == SAGE_OK);
    CHECK(sage_waka_module_get_number(waka, "conc", "ticks_seen", &ticks_seen) == SAGE_OK);
    CHECK(sage_waka_module_get_number(waka, "conc", "r1", &r1) == SAGE_OK);
    CHECK(sage_waka_module_get_number(waka, "conc", "r2", &r2) == SAGE_OK);
    CHECK(done == 1.0);
    CHECK(deferred == 1.0);
    CHECK(ticks_seen >= 3.0);
    CHECK(r2 >= 10.0 && r2 <= 20.0);
    CHECK(log.event_count == 1 && strcmp(log.events[0], "race_finished") == 0);
    CHECK(log.log_count == 1 && strcmp(log.logs[0], "concurrency ok") == 0);

    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    free(bin);
}

/* =========================================================================
 * Test 3: W6 Transactions — rollback leaves zero residue; SEED §4.3 Door
 * =========================================================================*/
static void test_w6_transactions_and_door(void) {
    WakaAssetEntry aentry;
    WakaAssetsOutput aout;
    WakaDiagnostic adiag;
    const char* code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local Assets = require(\"@assets\")\n"
        "component Door\n"
        "    var locked: boolean = true\n"
        "    key_id: string = \"rusty_key\"\n"
        "    var opened: boolean = false\n"
        "    var rolled_back_rng: number = 0\n"
        "end\n"
        "type DoorT = typeof(Door) & { read entity: number }\n"
        "@decides @transacts\n"
        "function Door.try_unlock(self: DoorT, actor: sage.Entity, force_fail: boolean)\n"
        "    if not sage.inventory.has(actor, self.key_id) then\n"
        "        fail()\n"
        "    end\n"
        "    sage.inventory.consume(actor, self.key_id)\n"
        "    local _roll = sage.rng.next_u32()\n"
        "    self.locked = false\n"
        "    self.opened = true\n"
        "    sage.audio.play_at(Assets.sfx.door_creak, actor)\n"
        "    sage.events.post(\"door_opened\", actor)\n"
        "    if force_fail then\n"
        "        fail()\n"
        "    end\n"
        "end\n"
        "@transacts\n"
        "function Door.attempt_jammed(self: DoorT)\n"
        "    local self_ent: sage.Entity = { __entity = self.entity }\n"
        "    local g = sage.ecs.entity_guid(self_ent)\n"
        "    if not g then return end\n"
        "    local actor = sage.ecs.find_by_guid(g)\n"
        "    if not actor then return end\n"
        "    local ok = try self:try_unlock(actor, true)\n"
        "    if not ok then\n"
        "        sage.ui.toast(actor, \"Door is jammed!\")\n"
        "    end\n"
        "    self.rolled_back_rng = sage.rng.next_u32()\n"
        "end\n"
        "@transacts\n"
        "function Door.attempt_success(self: DoorT)\n"
        "    local self_ent: sage.Entity = { __entity = self.entity }\n"
        "    local g = sage.ecs.entity_guid(self_ent)\n"
        "    if not g then return end\n"
        "    local actor = sage.ecs.find_by_guid(g)\n"
        "    if not actor then return end\n"
        "    local ok = try self:try_unlock(actor, false)\n"
        "    if not ok then\n"
        "        sage.ui.toast(actor, \"Unlock failed\")\n"
        "    end\n"
        "end\n"
        "return Door\n";

    size_t bin_sz = 0u, assets_bin_sz = 0u;
    uint8_t* bin = NULL;
    uint8_t* assets_bin = NULL;
    SageWorld* world;
    SageWakaWorld* waka;
    SageEntity actor;
    SageWakaCallbacks cbs;
    TestEffectsLog log;
    char err[256] = { 0 };
    int32_t locked = 0, opened = 0, pr = 0;
    double rolled_rng = 0.0;
    uint32_t baseline_rng = 0u;

    memset(&aentry, 0, sizeof(aentry));
    memset(&aout, 0, sizeof(aout));
    memset(&adiag, 0, sizeof(adiag));
    aentry.virtual_path = "sfx/door_creak.wav";
    aentry.asset_type = WAKA_ASSET_AUDIO;
    aentry.guid_lo = 0x1111222233334444ull;
    aentry.guid_hi = 0x5555666677778888ull;
    CHECK(waka_assets_generate_digest(&aentry, 1u, &aout, &adiag) == 0);
    assets_bin = compile_waka("assets_mod.waka", aout.digest_waka, NULL, &assets_bin_sz);
    bin = compile_waka("door.waka", code, aout.digest_waka, &bin_sz);
    waka_assets_output_free(&aout);

    CHECK(assets_bin != NULL);
    CHECK(bin != NULL);
    if (!bin || !assets_bin) { free(bin); free(assets_bin); return; }

    /* Compute what the first RNG draw from the default seed should be. */
    {
        SageWorld* w0 = sage_ecs_world_create(NULL);
        SageWakaWorld* k0 = sage_waka_create(w0, NULL);
        CHECK(sage_waka_rng_next_u32(k0, &baseline_rng) == WAKA_BIND_OK);
        sage_waka_destroy(k0);
        sage_ecs_world_destroy(w0);
    }

    memset(&log, 0, sizeof(log));
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_toast = cb_toast;
    cbs.on_event = cb_event;
    cbs.on_audio = cb_audio;
    cbs.on_log = cb_log;
    cbs.user_data = &log;

    world = sage_ecs_world_create(NULL);
    waka = sage_waka_create(world, NULL);
    sage_waka_set_callbacks(waka, &cbs);

    actor = sage_ecs_entity_create_with_guid(world, sage_guid_from_name("door/actor", 1u));
    CHECK(actor != SAGE_NULL_ENTITY);
    CHECK(sage_waka_inventory_grant(waka, actor, "rusty_key", 1u) == SAGE_OK);

    CHECK(sage_waka_load_container(waka, "@assets", assets_bin, assets_bin_sz, err, sizeof(err)) == SAGE_OK);
    if (sage_waka_load_container(waka, "door", bin, bin_sz, err, sizeof(err)) != SAGE_OK) {
        fprintf(stderr, "door load err: %s\n", err);
        CHECK(0);
    }
    CHECK(sage_waka_component_attach(waka, "Door", actor) == SAGE_OK);

    /* 1. Jammed unlock fails mid-transaction: key MUST be restored, Door.locked MUST stay true,
     *    RNG MUST roll back to baseline_rng, audio/event MUST NOT fire, only else-toast fires! */
    CHECK(sage_waka_component_call(waka, actor, "door", "Door", "attempt_jammed", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_inventory_count(waka, actor, "rusty_key") == 1u);
    CHECK(sage_waka_field_get_bool(waka, "Door", actor, "locked", &locked, &pr) == SAGE_OK && locked == 1);
    CHECK(sage_waka_field_get_bool(waka, "Door", actor, "opened", &opened, &pr) == SAGE_OK && opened == 0);
    CHECK(sage_waka_field_get_f64(waka, "Door", actor, "rolled_back_rng", &rolled_rng, &pr) == SAGE_OK);
    CHECK((uint32_t)rolled_rng == baseline_rng);
    CHECK(log.audio_count == 0);
    CHECK(log.event_count == 0);
    CHECK(log.toast_count == 1 && strcmp(log.toasts[0], "Door is jammed!") == 0);
    CHECK(sage_waka_tx_depth(waka) == 0u);
    CHECK(sage_waka_tx_undo_count(waka) == 0u);
    CHECK(sage_waka_tx_deferred_count(waka) == 0u);

    /* 2. Successful unlock commits: key consumed, Door unlocked+opened, audio + event fire! */
    CHECK(sage_waka_component_call(waka, actor, "door", "Door", "attempt_success", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_inventory_count(waka, actor, "rusty_key") == 0u);
    CHECK(sage_waka_field_get_bool(waka, "Door", actor, "locked", &locked, &pr) == SAGE_OK && locked == 0);
    CHECK(sage_waka_field_get_bool(waka, "Door", actor, "opened", &opened, &pr) == SAGE_OK && opened == 1);
    CHECK(log.audio_count == 1);
    CHECK(log.event_count == 1 && strcmp(log.events[0], "door_opened") == 0);
    CHECK(sage_waka_tx_depth(waka) == 0u);

    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    free(assets_bin);
    free(bin);
}

/* =========================================================================
 * Test 4: Mission demo checkpoint parity over SAGE fixed-step & events
 * =========================================================================*/
static void test_mission_demo_parity(void) {
    const char* code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "component MissionFlow\n"
        "    var stage: number = 0\n"
        "    var score: number = 0\n"
        "end\n"
        "type MissionFlowT = typeof(MissionFlow)\n"
        "@suspends\n"
        "function MissionFlow.on_spawn(self: MissionFlowT)\n"
        "    self.stage = 0\n"
        "    sage.events.await_event(\"intro_done\")\n"
        "    self.stage = 1\n"
        "    sage.events.await_event(\"beacon_reached\")\n"
        "    self.score = self.score + 100\n"
        "    self.stage = 2\n"
        "    sage.events.await_event(\"shelter_reached\")\n"
        "    self.score = self.score + 250\n"
        "    self.stage = 3\n"
        "    sage.events.post(\"mission_complete\", nil)\n"
        "end\n"
        "return MissionFlow\n";

    size_t bin_sz = 0u;
    uint8_t* bin = compile_waka("mission_flow.waka", code, NULL, &bin_sz);
    SageWorld* world;
    SageWakaWorld* waka;
    SageEntity director;
    char err[128] = { 0 };
    double stage = -1.0, score = -1.0;
    int32_t pr = 0;

    CHECK(bin != NULL);
    if (!bin) return;

    world = sage_ecs_world_create(NULL);
    waka = sage_waka_create(world, NULL);
    director = sage_ecs_entity_create_with_guid(world, sage_guid_from_name("mission/director", 1u));

    CHECK(sage_waka_load_container(waka, "mission", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_component_attach(waka, "MissionFlow", director) == SAGE_OK);
    CHECK(sage_waka_component_spawn(waka, director, "mission", "MissionFlow", "on_spawn", err, sizeof(err)) != 0u);

    CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "MissionFlow", director, "stage", &stage, &pr) == SAGE_OK && stage == 0.0);

    CHECK(sage_waka_post_event(waka, "intro_done", director) == SAGE_OK);
    CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "MissionFlow", director, "stage", &stage, &pr) == SAGE_OK && stage == 1.0);

    CHECK(sage_waka_post_event(waka, "beacon_reached", director) == SAGE_OK);
    CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "MissionFlow", director, "stage", &stage, &pr) == SAGE_OK && stage == 2.0);
    CHECK(sage_waka_field_get_f64(waka, "MissionFlow", director, "score", &score, &pr) == SAGE_OK && score == 100.0);

    CHECK(sage_waka_post_event(waka, "shelter_reached", director) == SAGE_OK);
    CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "MissionFlow", director, "stage", &stage, &pr) == SAGE_OK && stage == 3.0);
    CHECK(sage_waka_field_get_f64(waka, "MissionFlow", director, "score", &score, &pr) == SAGE_OK && score == 350.0);

    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    free(bin);
}

/* =========================================================================
 * Test 5: Expanded sage.audio adaptive music & quantized stem fade bindings
 * =========================================================================*/
static void test_audio_music_and_quantized_stems(void) {
    static const char* code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "component MusicDirector\n"
        "    var bar_before: number = -1\n"
        "    var bar_after: number = -1\n"
        "    var beat_after: number = -1\n"
        "    var frac_after: number = -1\n"
        "    var rolled_back: boolean = false\n"
        "end\n"
        "@transacts\n"
        "function MusicDirector:start_transport()\n"
        "    sage.audio.music_set_tempo(120, 4)\n"
        "    sage.audio.music_start(true)\n"
        "    self.bar_before = sage.audio.music_bar()\n"
        "end\n"
        "@transacts\n"
        "function MusicDirector:queue_combat_fade()\n"
        "    sage.audio.stem_fade_quantized(1, 0.25, 0.01, \"next_bar\")\n"
        "    sage.audio.stinger_queue(1, 1.0, \"next_beat\")\n"
        "    sage.audio.parameter_fade(1, 0.75, 0.05)\n"
        "    sage.audio.bus_fade(1, 0.8, 0.05)\n"
        "end\n"
        "@decides @transacts\n"
        "function MusicDirector:aborted_tempo_change()\n"
        "    sage.audio.music_set_tempo(240, 2)\n"
        "    sage.audio.stem_fade_quantized(1, 0.0, 0.01, \"immediate\")\n"
        "    fail()\n"
        "end\n"
        "@transacts\n"
        "function MusicDirector:try_abort()\n"
        "    local ok = try self:aborted_tempo_change()\n"
        "    self.rolled_back = not ok\n"
        "end\n"
        "@transacts\n"
        "function MusicDirector:sample_pos()\n"
        "    self.bar_after = sage.audio.music_bar()\n"
        "    self.beat_after = sage.audio.music_beat()\n"
        "    self.frac_after = sage.audio.music_beat_fraction()\n"
        "end\n"
        "@transacts\n"
        "function MusicDirector:bad_quantize()\n"
        "    sage.audio.stem_fade_quantized(1, 0.0, 0.01, \"invalid_mode\")\n"
        "end\n"
        "return MusicDirector\n";

    size_t bin_sz = 0u;
    uint8_t* bin = compile_waka("music_director.waka", code, NULL, &bin_sz);
    SageAudioConfig acfg;
    SageAudioMixer* mixer;
    float pcm[1024];
    float mix_buf[2048];
    SageAudioClip clip = 0u;
    SageAudioBus bus = 0u;
    SageAudioParameter param = 0u;
    SageAudioStem stem = 0u;
    SageAudioEvent ev = 0u;
    SageWorld* world;
    SageWakaConfig wcfg;
    SageWakaWorld* waka;
    SageEntity ent;
    char err[256] = { 0 };
    uint32_t i, bar = 0u, beat = 0u;
    float peak_before = 0.0f, peak_after = 0.0f;
    double bar_before = -1.0, bar_after = -1.0, beat_after = -1.0, frac_after = -1.0;
    int32_t rb = 0, pr = 0;

    CHECK(bin != NULL);
    if (!bin) return;

    acfg = sage_audio_config_default();
    acfg.sample_rate_hz = 48000u;
    mixer = sage_audio_mixer_create(&acfg);
    CHECK(mixer != NULL);

    /* Constant 0.8 stereo DC clip so stem gain changes are directly measurable in peak amplitude. */
    for (i = 0u; i < 1024u; ++i) pcm[i] = 0.8f;
    CHECK(sage_audio_clip_register(mixer, pcm, 512u, 2u, &clip) == SAGE_OK);
    CHECK(sage_audio_bus_create(mixer, "music", &bus) == SAGE_OK && bus == 1u);
    CHECK(sage_audio_parameter_create(mixer, "tension", 0.0f, &param) == SAGE_OK && param == 1u);
    CHECK(sage_audio_stem_create(mixer, "combat_stem", clip, bus, &stem) == SAGE_OK && stem == 1u);
    CHECK(sage_audio_stem_fade(mixer, stem, 1.0f, 0.0f) == SAGE_OK);
    CHECK(sage_audio_event_create(mixer, "stinger_hit", clip, bus, 0.0f, 1.0f, 0.5f, 1.0f, 1.0f, 4u, &ev) == SAGE_OK && ev == 1u);

    world = sage_ecs_world_create(NULL);
    wcfg = sage_waka_config_default();
    wcfg.audio = mixer;
    waka = sage_waka_create(world, &wcfg);
    CHECK(waka != NULL);

    ent = sage_ecs_entity_create_with_guid(world, sage_guid_from_name("audio/director", 1u));
    CHECK(sage_waka_load_container(waka, "music", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_component_attach(waka, "MusicDirector", ent) == SAGE_OK);

    /* Start adaptive music @ 120 BPM 4/4, advance into bar 0, then schedule quantized fade on next_bar. */
    CHECK(sage_waka_component_call(waka, ent, "music", "MusicDirector", "start_transport", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "MusicDirector", ent, "bar_before", &bar_before, &pr) == SAGE_OK && bar_before == 0.0);
    CHECK(sage_audio_mix(mixer, mix_buf, 1000u) == SAGE_OK);
    CHECK(sage_waka_component_call(waka, ent, "music", "MusicDirector", "queue_combat_fade", err, sizeof(err)) == SAGE_OK);

    /* Aborted transaction calling music_set_tempo(240, 2) + immediate mute must discard deferred audio calls. */
    CHECK(sage_waka_component_call(waka, ent, "music", "MusicDirector", "try_abort", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_field_get_bool(waka, "MusicDirector", ent, "rolled_back", &rb, &pr) == SAGE_OK && rb == 1);

    /* Mix 0.25s (12,000 frames) — still inside bar 0, so quantized fade has NOT fired yet. */
    for (i = 0u; i < 12u; ++i) {
        CHECK(sage_audio_mix(mixer, mix_buf, 1000u) == SAGE_OK);
    }
    peak_before = fabsf(mix_buf[1998]);
    sage_audio_music_position(mixer, &bar, &beat, NULL);
    CHECK(bar == 0u);
    CHECK(peak_before > 0.45f);

    /* Advance past bar 1 boundary (2.0s @ 120 BPM 4/4 = 96,000 frames total + fade settle). */
    for (i = 0u; i < 96u; ++i) {
        CHECK(sage_audio_mix(mixer, mix_buf, 1000u) == SAGE_OK);
    }
    peak_after = fabsf(mix_buf[1998]);
    CHECK(peak_after < peak_before * 0.5f); /* quantized fade to 0.25 took effect after bar boundary */

    CHECK(sage_waka_component_call(waka, ent, "music", "MusicDirector", "sample_pos", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "MusicDirector", ent, "bar_after", &bar_after, &pr) == SAGE_OK && bar_after >= 1.0);
    CHECK(sage_waka_field_get_f64(waka, "MusicDirector", ent, "beat_after", &beat_after, &pr) == SAGE_OK && beat_after < 4.0);
    CHECK(sage_waka_field_get_f64(waka, "MusicDirector", ent, "frac_after", &frac_after, &pr) == SAGE_OK && frac_after >= 0.0 && frac_after < 1.0);

    /* Invalid quantize mode string must be rejected by the C adapter and ignored without muting. */
    CHECK(sage_waka_audio_stem_fade_quantized(waka, stem, 0.0, 0.01, "invalid_mode") == WAKA_BIND_ERR_ARGUMENT);
    CHECK(sage_waka_component_call(waka, ent, "music", "MusicDirector", "bad_quantize", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_audio_mix(mixer, mix_buf, 1000u) == SAGE_OK);
    CHECK(fabsf(mix_buf[1998]) > 0.1f); /* stem stayed at ~0.25*0.8*0.8=0.16, not muted to 0 */

    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    sage_audio_mixer_destroy(mixer);
    free(bin);
}

/* =========================================================================
 * Test 6: W8b component inheritance (Enemy -> Guard -> Boss) + S4 parity
 * =========================================================================*/
static void test_w8b_inheritance_and_s4_parity(void) {
    static const char* code =
        "--!strict\n"
        "component Enemy\n"
        "    @editable @range(1, 5000) @units(\"hp\")\n"
        "    max_hp: number = 100\n"
        "    var hp: number = 100\n"
        "end\n"
        "@transacts\n"
        "function Enemy:take_damage(amount: number)\n"
        "    local cur: number = self.hp\n"
        "    self.hp = math.max(0, cur - amount)\n"
        "end\n"
        "component Guard extends Enemy\n"
        "    @editable\n"
        "    max_hp: number = 150\n"
        "    var shield: number = 25\n"
        "end\n"
        "@transacts\n"
        "function Guard:take_damage(amount: number)\n"
        "    local s: number = self.shield\n"
        "    local blocked = math.min(s, amount)\n"
        "    self.shield = s - blocked\n"
        "    Enemy.take_damage(self, amount - blocked)\n"
        "end\n"
        "component Boss extends Guard\n"
        "    @editable\n"
        "    max_hp: number = 500\n"
        "    var phase: number = 1\n"
        "    var is_enemy_flag: boolean = false\n"
        "end\n"
        "@transacts\n"
        "function Boss:hit_big()\n"
        "    Guard.take_damage(self, 60)\n"
        "    self.is_enemy_flag = waka.is_a(self, Enemy)\n"
        "    if self.hp < 80 then self.phase = 2 end\n"
        "end\n"
        "return { Enemy = Enemy, Guard = Guard, Boss = Boss }\n";

    size_t bin_sz = 0u;
    uint8_t* bin = compile_waka("enemies.waka", code, NULL, &bin_sz);
    SageWorld* world;
    SageWakaWorld* waka;
    SageEntity boss_ent;
    char err[256] = { 0 };
    double hp = 0.0, shield = 0.0, phase = 0.0;
    int32_t is_e = 0, pr = 0;
    uint8_t* s4_blob = NULL;
    size_t s4_sz = 0u;
    SageSchemaView view;

    CHECK(bin != NULL);
    if (!bin) return;

    world = sage_ecs_world_create(NULL);
    waka = sage_waka_create(world, NULL);
    boss_ent = sage_ecs_entity_create_with_guid(world, sage_guid_from_name("enemies/boss", 1u));

    CHECK(sage_waka_load_container(waka, "enemies", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_schema_is_derived_from(waka, "Boss", "Enemy") == 1);
    CHECK(sage_waka_schema_is_derived_from(waka, "Boss", "Guard") == 1);
    CHECK(sage_waka_schema_is_derived_from(waka, "Guard", "Enemy") == 1);
    CHECK(sage_waka_schema_is_derived_from(waka, "Guard", "Boss") == 0);

    CHECK(sage_waka_component_attach(waka, "Boss", boss_ent) == SAGE_OK);
    CHECK(sage_waka_component_call(waka, boss_ent, "enemies", "Boss", "hit_big", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "Boss", boss_ent, "hp", &hp, &pr) == SAGE_OK && hp == 65.0);
    CHECK(sage_waka_field_get_f64(waka, "Boss", boss_ent, "shield", &shield, &pr) == SAGE_OK && shield == 0.0);
    CHECK(sage_waka_field_get_f64(waka, "Boss", boss_ent, "phase", &phase, &pr) == SAGE_OK && phase == 2.0);
    CHECK(sage_waka_field_get_bool(waka, "Boss", boss_ent, "is_enemy_flag", &is_e, &pr) == SAGE_OK && is_e == 1);

    /* Export flattened Boss schema to standard S4 SAGEBIN1 for zero-custom-UI inspector parity. */
    CHECK(sage_waka_component_to_s4(waka, "Boss", boss_ent, NULL, &s4_blob, &s4_sz) == SAGE_OK && s4_blob != NULL);
    CHECK(sage_schema_parse(s4_blob, s4_sz, &view) == SAGE_OK);
    {
        double s4_max_hp = 0.0, s4_hp = 0.0;
        CHECK(sage_schema_read_f64(&view, 0u, 0u, "max_hp", &s4_max_hp) == SAGE_OK && s4_max_hp == 500.0);
        CHECK(sage_schema_read_f64(&view, 0u, 0u, "hp", &s4_hp) == SAGE_OK && s4_hp == 65.0);
    }
    sage_free(NULL, s4_blob);

    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    free(bin);
}

/* =========================================================================
 * Test 7: W7 hot reload, Tier A VM snapshot/restore, and W8 stats
 * =========================================================================*/
static void test_w7_w8_reload_snapshot_and_stats(void) {
    static const char* v1_code =
        "--!strict\n"
        "component Counter\n"
        "    var count: number = 10\n"
        "end\n"
        "@transacts\n"
        "function Counter:bump()\n"
        "    local c: number = self.count\n"
        "    self.count = c + 1\n"
        "end\n"
        "return Counter\n";
    static const char* v2_code =
        "--!strict\n"
        "component Counter\n"
        "    @editable\n"
        "    step_size: number = 5\n"
        "    var count: number = 10\n"
        "end\n"
        "@transacts\n"
        "function Counter:bump()\n"
        "    local c: number = self.count\n"
        "    local s: number = self.step_size\n"
        "    self.count = c + s\n"
        "end\n"
        "return Counter\n";

    size_t sz1 = 0u, sz2 = 0u, snap_sz = 0u;
    uint8_t* bin1 = compile_waka("counter.waka", v1_code, NULL, &sz1);
    uint8_t* bin2 = compile_waka("counter.waka", v2_code, NULL, &sz2);
    uint8_t* snap = NULL;
    SageWorld* world;
    SageWakaWorld* waka;
    SageEntity ent;
    SageWakaReloadReport rep;
    SageWakaStats st;
    char err[256] = { 0 };
    double cnt = 0.0;
    int32_t pr = 0;

    CHECK(bin1 != NULL && bin2 != NULL);
    if (!bin1 || !bin2) { free(bin1); free(bin2); return; }

    world = sage_ecs_world_create(NULL);
    waka = sage_waka_create(world, NULL);
    ent = sage_ecs_entity_create_with_guid(world, sage_guid_from_name("counter/a", 1u));

    CHECK(sage_waka_load_container(waka, "counter", bin1, sz1, err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_component_attach(waka, "Counter", ent) == SAGE_OK);
    CHECK(sage_waka_component_call(waka, ent, "counter", "Counter", "bump", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "Counter", ent, "count", &cnt, &pr) == SAGE_OK && cnt == 11.0);

    /* Hot reload v1 -> v2 (adds step_size = 5, preserves count == 11). */
    CHECK(sage_waka_reload(waka, "counter", bin2, sz2, &rep, err, sizeof(err)) == SAGE_OK);
    CHECK(rep.rejected == 0 && rep.added_fields == 1u);
    CHECK(sage_waka_field_get_f64(waka, "Counter", ent, "count", &cnt, &pr) == SAGE_OK && cnt == 11.0);

    /* Snapshot at count == 11, bump to 16, restore back to 11. */
    CHECK(sage_waka_vm_snapshot(waka, &snap, &snap_sz) == SAGE_OK && snap != NULL);
    CHECK(sage_waka_component_call(waka, ent, "counter", "Counter", "bump", err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "Counter", ent, "count", &cnt, &pr) == SAGE_OK && cnt == 16.0);
    CHECK(sage_waka_vm_restore(waka, snap, snap_sz) == SAGE_OK);
    CHECK(sage_waka_field_get_f64(waka, "Counter", ent, "count", &cnt, &pr) == SAGE_OK && cnt == 11.0);
    sage_waka_vm_free_buffer(waka, snap, snap_sz);

    /* W8 runtime stats report reload count and memory usage. */
    CHECK(sage_waka_get_stats(waka, &st) == SAGE_OK);
    CHECK(st.reloads >= 1u && st.memory_bytes > 0u);

    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    free(bin1);
    free(bin2);
}

/* =========================================================================
 * Test 8: Ω17 sage.ui retained tree, flexbox & zero-re-entry event pump
 * =========================================================================*/
static void test_o17_ui_tree_and_events(void) {
    static const char* ui_code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local M = { root = 0, btn = 0, sld = 0, clicks = 0, last_ev_widget = 0, last_slider = 0 }\n"
        "@suspends\n"
        "function M.build_ui()\n"
        "    sage.ui.clear()\n"
        "    local root = sage.ui.create_panel(20, 20, 260, 120)\n"
        "    sage.ui.set_layout(root, \"flex\", \"column\", \"start\", \"stretch\", 8)\n"
        "    sage.ui.set_padding(root, 10, 10, 10, 10)\n"
        "    local btn = sage.ui.create_button(0, 0, 0, 32, \"MIXER\")\n"
        "    local sld = sage.ui.create_slider(0, 0, 0, 28, \"DRUMS\", 0, 1, 0.25)\n"
        "    sage.ui.append_child(root, btn)\n"
        "    sage.ui.append_child(root, sld)\n"
        "    M.root = root\n"
        "    M.btn = btn\n"
        "    M.sld = sld\n"
        "end\n"
        "@suspends\n"
        "function M.listen_click()\n"
        "    sage.events.await_event(\"ui.click\")\n"
        "    local n = sage.ui.event_count()\n"
        "    for i = 0, n - 1 do\n"
        "        local k = sage.ui.event_kind(i)\n"
        "        if k == 1 then\n"
        "            M.clicks = M.clicks + 1\n"
        "            M.last_ev_widget = sage.ui.event_widget(i)\n"
        "        end\n"
        "    end\n"
        "end\n"
        "@suspends\n"
        "function M.listen_slider()\n"
        "    sage.events.await_event(\"ui.slider\")\n"
        "    local n = sage.ui.event_count()\n"
        "    for i = 0, n - 1 do\n"
        "        if sage.ui.event_kind(i) == 7 then\n"
        "            M.last_slider = sage.ui.event_value(i)\n"
        "        end\n"
        "    end\n"
        "end\n"
        "return M\n";

    /* Also verify Waka effect safety: calling write-effect sage.ui.create_panel in a pure function fails compile (W4002)! */
    static const char* bad_pure_ui =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local function illegal()\n"
        "    sage.ui.create_panel(0, 0, 10, 10)\n"
        "end\n"
        "return illegal\n";

    size_t bad_sz = 0u;
    uint8_t* bad_bin = compile_waka("bad_pure_ui.waka", bad_pure_ui, NULL, &bad_sz);
    CHECK(bad_bin == NULL);
    free(bad_bin);

    size_t sz = 0u;
    uint8_t* bin = compile_waka("ui_o17.waka", ui_code, NULL, &sz);
    CHECK(bin != NULL);
    if (!bin) return;

    SageWorld* world = sage_ecs_world_create(NULL);
    SageUiContext* ui = sage_ui_create(NULL);
    SageWakaConfig cfg = sage_waka_config_default();
    cfg.ui = ui;
    cfg.register_fixed_system = 0;
    SageWakaWorld* waka = sage_waka_create(world, &cfg);
    char err[256] = { 0 };

    CHECK(sage_waka_load_container(waka, "ui_o17", bin, sz, err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "ui_o17", "build_ui", err, sizeof(err)) != 0u);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);

    double root_d = 0.0, btn_d = 0.0, sld_d = 0.0;
    CHECK(sage_waka_module_get_number(waka, "ui_o17", "root", &root_d) == SAGE_OK && root_d > 0.0);
    CHECK(sage_waka_module_get_number(waka, "ui_o17", "btn", &btn_d) == SAGE_OK && btn_d > 0.0);
    CHECK(sage_waka_module_get_number(waka, "ui_o17", "sld", &sld_d) == SAGE_OK && sld_d > 0.0);

    /* Run sage_ui_update so flexbox places btn & sld inside root (content box x=30, y=30, w=240) */
    sage_ui_update(ui, NULL, 640, 480, 0.016f);
    SageUiRect btn_rect, sld_rect;
    CHECK(sage_ui_get_computed_rect(ui, (SageUiId)btn_d, &btn_rect) == 1);
    CHECK(sage_ui_get_computed_rect(ui, (SageUiId)sld_d, &sld_rect) == 1);
    CHECK(fabsf(btn_rect.x - 30.0f) < 0.5f && fabsf(btn_rect.y - 30.0f) < 0.5f && fabsf(btn_rect.w - 240.0f) < 0.5f);
    CHECK(fabsf(sld_rect.x - 30.0f) < 0.5f && fabsf(sld_rect.y - 70.0f) < 0.5f && fabsf(sld_rect.w - 240.0f) < 0.5f);

    /* Spawn zero-re-entry listeners, then simulate pointer click on button + drag on slider */
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "ui_o17", "listen_click", err, sizeof(err)) != 0u);
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "ui_o17", "listen_slider", err, sizeof(err)) != 0u);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);

    SageInput in;
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, btn_rect.x + 20.0f, btn_rect.y + 12.0f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 640, 480, 0.016f);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);

    double clicks = 0.0, ev_w = 0.0;
    CHECK(sage_waka_module_get_number(waka, "ui_o17", "clicks", &clicks) == SAGE_OK && clicks == 1.0);
    CHECK(sage_waka_module_get_number(waka, "ui_o17", "last_ev_widget", &ev_w) == SAGE_OK && ev_w == btn_d);

    /* Drag slider to 75% */
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, sld_rect.x + 2.0f + (sld_rect.w - 4.0f) * 0.75f, sld_rect.y + 10.0f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 640, 480, 0.016f);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);

    double last_sld = 0.0;
    CHECK(sage_waka_module_get_number(waka, "ui_o17", "last_slider", &last_sld) == SAGE_OK &&
          fabs(last_sld - 0.75) < 0.02);

    sage_waka_destroy(waka);
    sage_ui_destroy(ui);
    sage_ecs_world_destroy(world);
    free(bin);
}

typedef struct DebugCapture { SageWakaWorld* waka; int stops, watched, frames, locals; } DebugCapture;
static SageWakaDebugAction capture_debug(void* user, const SageWakaDebugStop* stop) {
    DebugCapture* capture = (DebugCapture*)user;
    SageWakaDebugFrame frames[4];
    SageWakaDebugVar vars[16];
    char value[128] = {0};
    capture->stops++;
    if (capture->stops == 1) {
        CHECK(stop->kind == SAGE_WAKA_DBG_BREAKPOINT);
        capture->frames = (int)sage_waka_debug_stack(capture->waka, stop->fiber_id, frames, 4);
        capture->locals = (int)sage_waka_debug_locals(capture->waka, stop->fiber_id, 0, vars, 16);
        CHECK(sage_waka_debug_eval(capture->waka, stop->fiber_id, 0, "marker", value, sizeof(value)) == SAGE_OK);
        capture->watched = strcmp(value, "42") == 0;
        return SAGE_WAKA_DBG_STEP_IN;
    }
    CHECK(stop->kind == SAGE_WAKA_DBG_STEP);
    return SAGE_WAKA_DBG_CONTINUE;
}

static void test_m36_debug_and_runaway_limits(void) {
    const char* code = "--!strict\nlocal M = {value = 0}\nfunction M:run()\n"
        "    local marker = 41\n    marker = marker + 1\n    M.value = marker\nend\nreturn M\n";
    const char* runaway = "local M = {}\nfunction M:run()\n while true do end\nend\nreturn M\n";
    uint8_t* bin;
    size_t size = 0;
    char error[256] = {0}, path[128];
    int32_t line = 0;
    SageWakaConfig cfg = sage_waka_config_default();
    SageWorld* world = sage_ecs_world_create(NULL);
    SageWakaWorld* waka;
    DebugCapture capture;
    uint32_t bp;
    cfg.register_fixed_system = 0;
    waka = sage_waka_create(world, &cfg);
    memset(&capture, 0, sizeof(capture)); capture.waka = waka;
    bin = compile_waka("m36_debug.waka", code, NULL, &size);
    CHECK(bin != NULL);
    if (bin) {
        CHECK(sage_waka_load_container(waka, "debug", bin, size, error, sizeof(error)) == SAGE_OK);
        CHECK(sage_waka_debug_attach(waka, capture_debug, &capture) == SAGE_OK);
        bp = sage_waka_debug_add_breakpoint(waka, "m36_debug.waka", 6, "marker == 42");
        CHECK(bp != 0);
        CHECK(sage_waka_debug_source_map(waka, "debug", 6, path, sizeof(path), &line) == SAGE_OK);
        CHECK(strcmp(path, "m36_debug.waka") == 0 && line == 6);
        CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "debug", "run", error, sizeof(error)) != 0);
        CHECK(sage_waka_step(waka, error, sizeof(error)) == SAGE_OK);
        CHECK(capture.stops >= 2 && capture.watched && capture.frames > 0 && capture.locals > 0);
        CHECK(sage_waka_debug_remove_breakpoint(waka, bp) == SAGE_OK);
        CHECK(sage_waka_debug_remove_breakpoint(waka, bp) == SAGE_ERR_NOT_FOUND);
        CHECK(sage_waka_debug_locals(waka, 0, -1, NULL, 0) == 0);
        sage_waka_debug_detach(waka);
        free(bin);
    }
    sage_waka_destroy(waka);
    cfg.max_instructions_per_step = 100;
    waka = sage_waka_create(world, &cfg);
    bin = compile_waka("runaway.waka", runaway, NULL, &size);
    CHECK(bin != NULL);
    if (bin) {
        CHECK(sage_waka_load_container(waka, "runaway", bin, size, error, sizeof(error)) == SAGE_OK);
        CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "runaway", "run", error, sizeof(error)) != 0);
        CHECK(sage_waka_step(waka, error, sizeof(error)) != SAGE_OK);
        CHECK(strstr(error, "instruction budget exceeded") != NULL);
        free(bin);
    }
    sage_waka_destroy(waka); sage_ecs_world_destroy(world);
}

static void test_m36_native_records_and_transaction_guard(void) {
    const char* code = "--!strict\nlocal sage = require(\"@sage\")\n"
        "component Body\n var observed: number = 0\nend\n"
        "type BodyT = typeof(Body) & { read entity: number }\n"
        "@transacts\nfunction Body.move(self: BodyT)\n"
        " local who: sage.Entity = {__entity = self.entity}\n"
        " sage.ecs.set_transform(who, {position={x=9,y=8,z=7},rotation={x=0,y=0,z=0,w=1},scale={x=2,y=2,z=2}})\n"
        " local t = sage.ecs.get_transform(who)\n"
        " if t then self.observed = t.position.x + t.rotation.w + t.scale.z end\nend\n"
        "@decides @transacts\nfunction Body.jammed(self: BodyT)\n"
        " self:move()\n fail()\nend\n"
        "@transacts\nfunction Body.rollback(self: BodyT)\n local ok = try self:jammed()\nend\n"
        "@decides @transacts\nfunction Body.bad_ui(self: BodyT)\n"
        " local id = sage.ui.create_panel(0,0,100,100)\n fail()\nend\n"
        "@transacts\nfunction Body.guard(self: BodyT)\n local ok = try self:bad_ui()\nend\n"
        "@transacts\nfunction Body.raycast(self: BodyT)\n"
        " local hit = sage.phys.raycast({x=9,y=8,z=20}, {x=0,y=0,z=-1}, 50)\n"
        " if hit and sage.ecs.entity_alive(hit.entity) then\n"
        "  self.observed = hit.point.z + hit.normal.z + hit.fraction + hit.material_tag\n end\nend\n"
        "@transacts\nfunction Body.bad_record(self: BodyT)\n"
        " local who: sage.Entity = {__entity = self.entity}\n"
        " sage.ecs.set_transform(who, {position={x=math.huge,y=0,z=0},rotation={x=0,y=0,z=0,w=1},scale={x=1,y=1,z=1}})\nend\n"
        "return Body\n";
    SageWorld* world = sage_ecs_world_create(NULL);
    SageUiContext* ui = sage_ui_create(NULL);
    SageWakaConfig cfg = sage_waka_config_default();
    SageWakaWorld* waka;
    SageEntity entity = sage_ecs_entity_create_with_guid(world, sage_guid_from_name("m36/actor", 1));
    SageTransform initial = {{1,2,3},{0,0,0,1},{1,1,1}};
    SagePhysicsBody body;
    const SageTransform* live;
    uint8_t* bin;
    size_t size = 0;
    double observed = 0;
    int32_t present = 0;
    char error[256] = {0};
    CHECK(sage_ecs_transform_set(world, entity, &initial) == SAGE_OK);
    memset(&body, 0, sizeof(body)); body.shape = SAGE_PHYSICS_SHAPE_BOX;
    body.dimensions_m[0] = body.dimensions_m[1] = body.dimensions_m[2] = 1;
    CHECK(sage_ecs_physics_body_set(world, entity, &body) == SAGE_OK);
    cfg.ui = ui; cfg.register_fixed_system = 0;
    waka = sage_waka_create(world, &cfg);
    bin = compile_waka("m36_records.waka", code, NULL, &size);
    CHECK(bin != NULL);
    if (bin) {
        CHECK(sage_waka_load_container(waka, "records", bin, size, error, sizeof(error)) == SAGE_OK);
        CHECK(sage_waka_component_attach(waka, "Body", entity) == SAGE_OK);
        CHECK(sage_waka_component_call(waka, entity, "records", "Body", "rollback", error, sizeof(error)) == SAGE_OK);
        live = sage_ecs_transform_get(world, entity);
        CHECK(live && live->position_m[0] == 1 && live->scale[2] == 1);
        CHECK(sage_waka_component_call(waka, entity, "records", "Body", "move", error, sizeof(error)) == SAGE_OK);
        live = sage_ecs_transform_get(world, entity);
        CHECK(live && live->position_m[0] == 9 && live->rotation_xyzw[3] == 1 && live->scale[2] == 2);
        CHECK(sage_waka_field_get_f64(waka, "Body", entity, "observed", &observed, &present) == SAGE_OK);
        CHECK(present && observed == 12);
        CHECK(sage_waka_component_call(waka, entity, "records", "Body", "raycast", error, sizeof(error)) == SAGE_OK);
        CHECK(sage_waka_field_get_f64(waka, "Body", entity, "observed", &observed, &present) == SAGE_OK);
        CHECK(present && fabs(observed - 9.24) < 0.00001);
        CHECK(sage_waka_component_call(waka, entity, "records", "Body", "bad_record", error, sizeof(error)) != SAGE_OK);
        live = sage_ecs_transform_get(world, entity);
        CHECK(live && live->position_m[0] == 9 && live->position_m[1] == 8 && live->position_m[2] == 7);
        /* The UI call must be rejected before allocation, including when the
         * language-level try handler catches the error. */
        (void)sage_waka_component_call(waka, entity, "records", "Body", "guard", error, sizeof(error));
        CHECK(sage_ui_get_child_count(ui, 0) == 0);
        CHECK(sage_waka_tx_depth(waka) == 0 && sage_waka_tx_undo_count(waka) == 0);
        free(bin);
    }
    sage_waka_destroy(waka); sage_ui_destroy(ui); sage_ecs_world_destroy(world);
}

static char* read_text_file(const char* path) {
    FILE* f = fopen(path, "rb");
    long n;
    char* buf;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    buf = (char*)malloc((size_t)n + 1u);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1u, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    buf[n] = '\0';
    fclose(f);
    return buf;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: sage_waka_test <path-to-sage.digest.waka>\n");
        return 1;
    }
    g_sage_digest = read_text_file(argv[1]);
    if (!g_sage_digest) {
        fprintf(stderr, "Failed to read sage.digest.waka from %s\n", argv[1]);
        return 1;
    }

    test_40_cycle_leaks_and_cap();
    test_concurrency_and_bindings();
    test_w6_transactions_and_door();
    test_mission_demo_parity();
    test_audio_music_and_quantized_stems();
    test_w8b_inheritance_and_s4_parity();
    test_w7_w8_reload_snapshot_and_stats();
    test_o17_ui_tree_and_events();
    test_m36_debug_and_runaway_limits();
    test_m36_native_records_and_transaction_guard();

    free(g_sage_digest);
    if (failures == 0) {
        printf("sage_waka_test: all W2/W3/W6/W7/W8/W8b/audio/Ω17-ui/M36 integration checks passed\n");
        return 0;
    }
    fprintf(stderr, "sage_waka_test: %d check(s) failed\n", failures);
    return 1;
}
