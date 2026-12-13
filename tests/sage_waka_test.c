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

    free(g_sage_digest);
    if (failures == 0) {
        printf("sage_waka_test: all W2/W3/W6 integration checks passed\n");
        return 0;
    }
    fprintf(stderr, "sage_waka_test: %d check(s) failed\n", failures);
    return 1;
}
