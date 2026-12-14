/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_scenes.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>
namespace fs = std::filesystem;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
static SageGuid g(uint64_t n) {
    SageGuid r{n, 0x351234567890abcdULL};
    return r;
}
static void w32(uint8_t *p, uint32_t n) {
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(n >> (i * 8));
}
static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void wg(uint8_t *p, SageGuid n) {
    for (unsigned i = 0; i < 8; i++) {
        p[i] = (uint8_t)(n.lo >> (i * 8));
        p[i + 8] = (uint8_t)(n.hi >> (i * 8));
    }
}
static SageSceneRecord marker(SageGuid e, SageGuid c = {0, 0}) {
    SageSceneRecord r{};
    r.entity = e;
    r.component = c;
    if (!sage_guid_is_null(c)) {
        r.size = 4;
        w32(r.value, 1);
    }
    return r;
}
static SageSceneRecord word(SageGuid e, SageGuid c, SageGuid f, uint32_t v) {
    auto r = marker(e, c);
    r.field = f;
    r.type = SAGE_SCHEMA_FIELD_U32;
    r.size = 4;
    w32(r.value, v);
    return r;
}
static SageSceneRecord pos(SageGuid e, float x) {
    auto r = marker(e, sage_scene_builtin(SAGE_SCENE_TRANSFORM));
    r.field = sage_scene_builtin(SAGE_SCENE_POSITION);
    r.type = SAGE_SCHEMA_FIELD_VEC3;
    r.size = 12;
    for (int i = 0; i < 3; i++) {
        float value = i ? 0 : x;
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        w32(r.value + 4 * i, bits);
    }
    return r;
}
static SageSceneRecord ref(SageGuid e, SageGuid world, SageGuid target) {
    auto r = marker(e, g(100));
    r.field = g(103);
    r.type = SAGE_SCENE_REFERENCE;
    r.size = 32;
    wg(r.value, world);
    wg(r.value + 16, target);
    return r;
}
static std::vector<uint8_t> document(float x = 0, uint32_t hp = 100, bool child = true) {
    std::vector<SageSceneRecord> records = {marker(g(10)),
                                            marker(g(10), sage_scene_builtin(SAGE_SCENE_META)),
                                            marker(g(10), sage_scene_builtin(SAGE_SCENE_TRANSFORM)),
                                            pos(g(10), x),
                                            marker(g(10), g(100)),
                                            word(g(10), g(100), g(101), hp),
                                            ref(g(10), g(2), g(20))};
    auto alive = word(g(10), g(100), g(102), 1);
    alive.type = SAGE_SCHEMA_FIELD_BOOL;
    records.push_back(alive);
    if (child) {
        records.push_back(marker(g(20)));
        records.push_back(marker(g(20), sage_scene_builtin(SAGE_SCENE_META)));
        auto parent = marker(g(20), sage_scene_builtin(SAGE_SCENE_META));
        parent.field = sage_scene_builtin(SAGE_SCENE_PARENT);
        parent.type = SAGE_SCHEMA_FIELD_GUID;
        parent.size = 16;
        wg(parent.value, g(10));
        records.push_back(parent);
        records.push_back(marker(g(20), sage_scene_builtin(SAGE_SCENE_TRANSFORM)));
    }
    uint8_t *bytes = nullptr;
    size_t size = 0;
    if (sage_scene_document_write(g(500), records.data(), (uint32_t)records.size(), nullptr, &bytes,
                                  &size) != SAGE_OK)
        std::abort();
    std::vector<uint8_t> result(bytes, bytes + size);
    sage_free(nullptr, bytes);
    return result;
}
struct Game {
    uint32_t hp, alive;
    SageSceneRef target;
    void *runtime_only;
};
static SageResult reg(SageScenes *m, bool soft = true) {
    SageSceneField fields[] = {{g(101), SAGE_SCHEMA_FIELD_U32, (uint32_t)offsetof(Game, hp), 0},
                               {g(102), SAGE_SCHEMA_FIELD_BOOL, (uint32_t)offsetof(Game, alive), 0},
                               {g(103), SAGE_SCENE_REFERENCE, (uint32_t)offsetof(Game, target),
                                soft ? SAGE_SCENE_FIELD_SOFT : 0u}};
    SageSceneComponent d{};
    d.id = g(100);
    d.owner = g(900);
    d.version = 1;
    d.native_size = sizeof(Game);
    d.field_count = 3;
    d.fields = fields;
    d.name = "Game";
    return sage_scenes_register(m, &d);
}
static SageScenesConfig cfg() {
    auto c = sage_scenes_config_default();
    c.max_worlds = 4;
    c.max_components = 4;
    c.max_records = 256;
    c.world.max_entities = 32;
    c.undo_depth = 8;
    return c;
}
static bool state(SageScenes *m, SageGuid world, float x, uint32_t hp) {
    SageSceneLease lease{};
    if (sage_scenes_acquire(m, world, &lease) != SAGE_OK)
        return false;
    auto *w = sage_scenes_world(m, lease);
    auto e = sage_ecs_entity_find_by_guid(w, g(10));
    auto *t = sage_ecs_transform_get(w, e);
    auto *game =
        (const Game *)sage_ecs_component_get(w, e, sage_scenes_component_id(m, lease, g(100)));
    bool okay = t && game && std::fabs(t->position_m[0] - x) < 1e-5 && game->hp == hp &&
                game->runtime_only == nullptr;
    sage_scenes_release(m, lease);
    return okay;
}
struct Settings {
    uint32_t gold = 5, migrations = 0;
    bool fail = false;
    SageSave *save = nullptr;
    SageScenes *scenes = nullptr;
    SageAllocator allocator{};
};
struct Prepared {
    SageAllocator a;
    uint32_t gold;
};
static SageResult capture(void *user, const SageAllocator *a, uint8_t **b, size_t *n) {
    auto *s = (Settings *)user;
    *b = (uint8_t *)sage_alloc(a, 4);
    if (!*b)
        return SAGE_ERR_NOMEM;
    *n = 4;
    w32(*b, s->gold);
    return SAGE_OK;
}
static SageResult migrate(void *user, uint32_t from, const uint8_t *b, size_t n,
                          const SageAllocator *a, uint8_t **out, size_t *size) {
    auto *s = (Settings *)user;
    if (n != 4 || from < 1 || from > 2)
        return SAGE_ERR_UNSUPPORTED;
    s->migrations = s->migrations * 10 + from;
    uint32_t v = from == 1 ? u32(b) + 10 : u32(b) * 2;
    *out = (uint8_t *)sage_alloc(a, 4);
    if (!*out)
        return SAGE_ERR_NOMEM;
    *size = 4;
    w32(*out, v);
    return SAGE_OK;
}
static SageResult prepare(void *user, const uint8_t *b, size_t n, const SageAllocator *a,
                          void **out) {
    auto *s = (Settings *)user;
    if (s->fail)
        return SAGE_ERR_ARGUMENT;
    if (n != 4 && n != 0)
        return SAGE_ERR_ARGUMENT;
    if (s->save && sage_save_unregister(s->save, g(800)) != SAGE_ERR_BUSY)
        return SAGE_ERR_ARGUMENT;
    if (s->scenes) {
        SageSceneLease l{};
        if (sage_scenes_acquire(s->scenes, g(1), &l) != SAGE_ERR_BUSY)
            return SAGE_ERR_ARGUMENT;
    }
    auto *p = (Prepared *)sage_alloc(a, sizeof(Prepared));
    if (!p)
        return SAGE_ERR_NOMEM;
    p->a = *a;
    p->gold = n ? u32(b) : 42;
    *out = p;
    return SAGE_OK;
}
static void commit(void *user, void *p) {
    auto *s = (Settings *)user;
    auto *stage = (Prepared *)p;
    s->gold = stage->gold;
    auto a = stage->a;
    sage_free(&a, stage);
}
static void discard(void *, void *p) {
    auto *stage = (Prepared *)p;
    auto a = stage->a;
    sage_free(&a, stage);
}
static SageSaveParticipant participant(Settings *s, uint32_t version = 3, SageGuid id = g(800)) {
    SageSaveParticipant p{};
    p.id = id;
    p.version = version;
    p.max_bytes = 1024;
    p.user = s;
    p.capture = capture;
    p.migrate = migrate;
    p.prepare = prepare;
    p.commit = commit;
    p.discard = discard;
    return p;
}
static int lifecycle() {
    auto c = cfg();
    auto *m = sage_scenes_create(&c, nullptr);
    CHECK(m && reg(m) == SAGE_OK);
    auto doc = document();
    auto newer = document(40, 110);
    CHECK(sage_scenes_open(m, g(1), doc.data(), doc.size(), 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_open(m, g(2), doc.data(), doc.size(), 1, nullptr) == SAGE_OK);
    SageSceneLease a{}, b{};
    CHECK(sage_scenes_acquire(m, g(1), &a) == SAGE_OK);
    CHECK(sage_scenes_acquire(m, g(1), &b) == SAGE_OK);
    auto *w = sage_scenes_world(m, a);
    CHECK(w);
    auto e = sage_ecs_entity_find_by_guid(w, g(10));
    auto cid = sage_scenes_component_id(m, a, g(100));
    auto game = *(const Game *)sage_ecs_component_get(w, e, cid);
    game.hp = 77;
    game.runtime_only = (void *)(uintptr_t)0xdeadbeef;
    CHECK(sage_ecs_component_set(w, e, cid, &game) == SAGE_OK);
    CHECK(sage_scenes_unload(m, g(1)) == SAGE_ERR_BUSY);
    CHECK(sage_scenes_destroy(m) == SAGE_ERR_BUSY);
    CHECK(sage_scenes_open(m, g(1), newer.data(), newer.size(), 1, nullptr) == SAGE_ERR_BUSY);
    CHECK(sage_scenes_release(m, a) == SAGE_OK);
    CHECK(sage_scenes_release(m, a) == SAGE_ERR_INVALID_ENTITY);
    CHECK(sage_scenes_world(m, a) == nullptr);
    CHECK(sage_scenes_unload(m, g(1)) == SAGE_ERR_BUSY);
    CHECK(sage_scenes_release(m, b) == SAGE_OK);
    auto patch = pos(g(10), 9);
    CHECK(sage_scenes_edit(m, g(1), &patch, 1, nullptr) == SAGE_OK);
    CHECK(state(m, g(1), 9, 77));
    CHECK(sage_scenes_open(m, g(1), newer.data(), newer.size(), 1, nullptr) == SAGE_OK);
    CHECK(state(m, g(1), 9, 77));
    CHECK(sage_scenes_undo(m, g(1)) == SAGE_OK);
    CHECK(state(m, g(1), 40, 77));
    patch = pos(g(10), 40);
    CHECK(sage_scenes_edit(m, g(1), &patch, 1, nullptr) == SAGE_OK);
    auto third = document(50, 120);
    CHECK(sage_scenes_open(m, g(1), third.data(), third.size(), 1, nullptr) == SAGE_OK);
    CHECK(state(m, g(1), 40, 77));
    CHECK(sage_scenes_undo(m, g(1)) == SAGE_OK);
    CHECK(state(m, g(1), 50, 77));
    CHECK(sage_scenes_unload(m, g(1)) == SAGE_OK);
    patch = pos(g(10), 7);
    CHECK(sage_scenes_edit(m, g(1), &patch, 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_acquire(m, g(1), &a) == SAGE_ERR_NOT_FOUND);
    uint8_t *bytes = nullptr;
    size_t size = 0;
    CHECK(sage_scenes_capture(m, nullptr, &bytes, &size) == SAGE_OK);
    auto *restored = sage_scenes_create(&c, nullptr);
    CHECK(restored && reg(restored) == SAGE_OK);
    CHECK(sage_scenes_restore(restored, bytes, size) == SAGE_OK);
    sage_free(nullptr, bytes);
    CHECK(sage_scenes_acquire(restored, g(1), &a) == SAGE_ERR_NOT_FOUND);
    auto fourth = document(100, 200);
    CHECK(sage_scenes_open(restored, g(1), fourth.data(), fourth.size(), 1, nullptr) == SAGE_OK);
    CHECK(state(restored, g(1), 7, 77));
    SageSceneReferences refs{};
    CHECK(sage_scenes_check_references(restored, g(1), &refs) == SAGE_OK && refs.soft_missing == 1);
    CHECK(sage_scenes_open(restored, g(2), fourth.data(), fourth.size(), 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_check_references(restored, g(1), &refs) == SAGE_OK && refs.resolved == 1);
    SageSceneRef target{g(2), g(20)};
    SageEntity resolved{};
    CHECK(sage_scenes_resolve(restored, target, &a, &resolved) == SAGE_OK);
    CHECK(sage_ecs_entity_alive(sage_scenes_world(restored, a), resolved));
    CHECK(sage_scenes_release(restored, a) == SAGE_OK);
    auto self = ref(g(10), g(1), g(10));
    CHECK(sage_scenes_edit(restored, g(1), &self, 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_begin_play(restored, g(1), g(3)) == SAGE_OK);
    CHECK(sage_scenes_acquire(restored, g(3), &a) == SAGE_OK);
    w = sage_scenes_world(restored, a);
    e = sage_ecs_entity_find_by_guid(w, g(10));
    cid = sage_scenes_component_id(restored, a, g(100));
    game = *(const Game *)sage_ecs_component_get(w, e, cid);
    CHECK(sage_guid_equal(game.target.world, g(3)));
    game.hp = 1;
    CHECK(sage_ecs_component_set(w, e, cid, &game) == SAGE_OK);
    CHECK(sage_scenes_release(restored, a) == SAGE_OK);
    CHECK(state(restored, g(1), 7, 77));
    CHECK(sage_scenes_capture(restored, nullptr, &bytes, &size) == SAGE_OK);
    auto *only_persistent = sage_scenes_create(&c, nullptr);
    CHECK(reg(only_persistent) == SAGE_OK);
    CHECK(sage_scenes_restore(only_persistent, bytes, size) == SAGE_OK);
    sage_free(nullptr, bytes);
    CHECK(sage_scenes_open(only_persistent, g(3), doc.data(), doc.size(), 0, nullptr) == SAGE_OK);
    CHECK(state(only_persistent, g(3), 0, 100));
    CHECK(sage_scenes_destroy(only_persistent) == SAGE_OK);
    CHECK(sage_scenes_forget(restored, g(3)) == SAGE_OK);
    CHECK(sage_scenes_unregister_owner(restored, g(900)) == SAGE_ERR_BUSY);
    // A deleted upstream target reports a conflict without replacing the live world.
    patch = pos(g(20), 13);
    CHECK(sage_scenes_edit(restored, g(1), &patch, 1, nullptr) == SAGE_OK);
    auto deleted = document(100, 200, false);
    SageSceneConflict conflict{};
    CHECK(sage_scenes_open(restored, g(1), deleted.data(), deleted.size(), 1, &conflict) ==
              SAGE_ERR_NOT_FOUND &&
          conflict.missing_targets == 1);
    CHECK(state(restored, g(1), 7, 77));
    CHECK(sage_scenes_undo(restored, g(1)) == SAGE_OK);
    CHECK(sage_scenes_open(restored, g(1), deleted.data(), deleted.size(), 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_forget(restored, g(1)) == SAGE_OK);
    CHECK(sage_scenes_unload(restored, g(2)) == SAGE_OK);
    CHECK(sage_scenes_unregister_owner(restored, g(900)) == SAGE_ERR_BUSY);
    CHECK(sage_scenes_forget(restored, g(2)) == SAGE_OK);
    CHECK(sage_scenes_unregister_owner(restored, g(900)) == SAGE_OK);
    auto *hard = sage_scenes_create(&c, nullptr);
    CHECK(hard && reg(hard, false) == SAGE_OK);
    CHECK(sage_scenes_open(hard, g(1), doc.data(), doc.size(), 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_check_references(hard, g(1), &refs) == SAGE_ERR_NOT_FOUND &&
          refs.required_missing == 1);
    CHECK(sage_scenes_acquire(hard, g(1), &a) == SAGE_OK);
    CHECK(sage_scenes_world(m, a) == nullptr); // foreign manager, even with matching slot indices
    CHECK(sage_scenes_release(hard, a) == SAGE_OK);
    CHECK(sage_scenes_forget(hard, g(1)) == SAGE_OK);
    CHECK(sage_scenes_open(hard, g(4), doc.data(), doc.size(), 0, nullptr) == SAGE_OK);
    CHECK(sage_scenes_world(hard, a) == nullptr); // retired slot does not revive an old token
    CHECK(sage_scenes_destroy(hard) == SAGE_OK);
    CHECK(sage_scenes_destroy(restored) == SAGE_OK);
    CHECK(sage_scenes_destroy(m) == SAGE_OK);
    return 0;
}
struct Memory {
    std::vector<uint8_t> data[2];
    size_t cut = SIZE_MAX;
    bool error = false;
};
static SageResult read_mem(void *user, uint32_t slot, uint8_t *data, size_t cap, size_t *n) {
    auto &v = ((Memory *)user)->data[slot];
    if (v.empty())
        return SAGE_ERR_NOT_FOUND;
    *n = v.size();
    if (data) {
        if (cap < v.size())
            return SAGE_ERR_LIMIT;
        std::memcpy(data, v.data(), v.size());
    }
    return SAGE_OK;
}
static SageResult write_mem(void *user, uint32_t slot, const uint8_t *data, size_t n) {
    auto *mem = (Memory *)user;
    mem->data[slot].assign(data, data + std::min(n, mem->cut));
    return mem->error ? SAGE_ERR_RENDER : SAGE_OK;
}
static int saves(const fs::path &root) {
    Settings old{}, current{};
    auto *v1 = sage_save_create(nullptr, nullptr);
    auto *v3 = sage_save_create(nullptr, nullptr);
    auto p1 = participant(&old, 1), p3 = participant(&current, 3);
    CHECK(v1 && v3 && sage_save_register(v1, &p1) == SAGE_OK &&
          sage_save_register(v3, &p3) == SAGE_OK);
    uint8_t *bytes = nullptr;
    size_t n = 0;
    CHECK(sage_save_encode(v1, 1, &bytes, &n) == SAGE_OK);
    CHECK(sage_save_restore(v3, bytes, n) == SAGE_OK && current.gold == 30 &&
          current.migrations == 12);
    sage_free(nullptr, bytes);
    Settings optional{};
    auto opt = participant(&optional, 3, g(801));
    opt.flags = SAGE_SAVE_OPTIONAL;
    CHECK(sage_save_register(v3, &opt) == SAGE_OK);
    CHECK(sage_save_encode(v1, 1, &bytes, &n) == SAGE_OK);
    CHECK(sage_save_restore(v3, bytes, n) == SAGE_OK && optional.gold == 42);
    sage_free(nullptr, bytes);
    CHECK(sage_save_unregister(v3, g(801)) == SAGE_OK);
    Memory memory;
    SageSaveStore io{&memory, read_mem, write_mem};
    SageSaveRecovery recovery{};
    current.gold = 4;
    CHECK(sage_save_commit(v3, &io, &recovery) == SAGE_OK && recovery.sequence == 1);
    current.gold = 5;
    CHECK(sage_save_commit(v3, &io, &recovery) == SAGE_OK && recovery.sequence == 2);
    auto initial = memory;
    size_t file_size = memory.data[recovery.slot].size();
    for (size_t cut = 0; cut < file_size; cut++) {
        memory = initial;
        memory.cut = cut;
        memory.error = true;
        current.gold = 99;
        CHECK(sage_save_commit(v3, &io, nullptr) == SAGE_ERR_RENDER);
        memory.error = false;
        current.gold = 0;
        CHECK(sage_save_recover(v3, &io, &recovery) == SAGE_OK && current.gold == 5 &&
              recovery.sequence == 2);
    }
    for (size_t i = 0; i < file_size; i++) {
        memory = initial;
        memory.data[1][i] ^= 0x80;
        current.gold = 0;
        CHECK(sage_save_recover(v3, &io, &recovery) == SAGE_OK && current.gold == 4 &&
              recovery.sequence == 1);
    }
    memory = initial;
    current.fail = true;
    current.gold = 88;
    CHECK(sage_save_recover(v3, &io, nullptr) == SAGE_ERR_ARGUMENT && current.gold == 88);
    current.fail = false;
    Settings future{};
    auto *v4 = sage_save_create(nullptr, nullptr);
    auto p4 = participant(&future, 4);
    CHECK(sage_save_register(v4, &p4) == SAGE_OK);
    CHECK(sage_save_commit(v4, &io, nullptr) == SAGE_OK);
    CHECK(sage_save_recover(v3, &io, nullptr) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_save_commit(v3, &io, nullptr) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_save_destroy(v4) == SAGE_OK);
    // Every subsystem prepares before any live commit, including the world service.
    auto c = cfg();
    auto *worlds = sage_scenes_create(&c, nullptr);
    CHECK(reg(worlds) == SAGE_OK);
    auto doc = document();
    CHECK(sage_scenes_open(worlds, g(1), doc.data(), doc.size(), 1, nullptr) == SAGE_OK);
    auto *save = sage_save_create(nullptr, nullptr);
    auto wp = sage_scenes_save_participant(worlds, g(700));
    CHECK(sage_save_register(save, &wp) == SAGE_OK);
    Settings settings{};
    auto sp = participant(&settings);
    CHECK(sage_save_register(save, &sp) == SAGE_OK);
    CHECK(sage_save_encode(save, 1, &bytes, &n) == SAGE_OK);
    auto edit = pos(g(10), 9);
    CHECK(sage_scenes_edit(worlds, g(1), &edit, 1, nullptr) == SAGE_OK);
    settings.fail = true;
    settings.gold = 77;
    CHECK(sage_save_restore(save, bytes, n) == SAGE_ERR_ARGUMENT);
    CHECK(state(worlds, g(1), 9, 100) && settings.gold == 77);
    settings.fail = false;
    settings.save = save;
    settings.scenes = worlds;
    CHECK(sage_save_restore(save, bytes, n) == SAGE_OK && settings.gold == 5);
    sage_free(nullptr, bytes);
    CHECK(sage_scenes_open(worlds, g(1), doc.data(), doc.size(), 1, nullptr) == SAGE_OK &&
          state(worlds, g(1), 0, 100));
    CHECK(sage_save_destroy(save) == SAGE_OK);
    CHECK(sage_scenes_destroy(worlds) == SAGE_OK);
    fs::remove_all(root);
    fs::create_directories(root);
    auto *disk = sage_save_file_open(root.string().c_str(), nullptr);
    CHECK(disk);
    CHECK(sage_save_file_open(root.string().c_str(), nullptr) == nullptr);
    auto store = sage_save_file_store(disk);
    current.gold = 12;
    CHECK(sage_save_commit(v3, &store, nullptr) == SAGE_OK);
    current.gold = 13;
    CHECK(sage_save_commit(v3, &store, &recovery) == SAGE_OK);
    sage_save_file_close(disk);
    {
        std::ofstream(root / (recovery.slot ? "sage.b" : "sage.a"),
                      std::ios::binary | std::ios::trunc)
            << "torn";
        std::ofstream(root / "sage.pending") << "interrupted";
    }
    disk = sage_save_file_open(root.string().c_str(), nullptr);
    CHECK(disk);
    store = sage_save_file_store(disk);
    current.gold = 0;
    CHECK(sage_save_recover(v3, &store, &recovery) == SAGE_OK && current.gold == 12 &&
          recovery.damaged_slots == 1);
    sage_save_file_close(disk);
    auto quota = sage_save_config_default();
    quota.max_bytes = 90; // 48-byte header + 40-byte section + 4-byte value needs 92
    auto *limited = sage_save_create(&quota, nullptr);
    auto small = participant(&old, 1);
    small.max_bytes = 4;
    CHECK(limited && sage_save_register(limited, &small) == SAGE_OK);
    CHECK(sage_save_encode(limited, 1, &bytes, &n) == SAGE_ERR_LIMIT && bytes == nullptr && n == 0);
    CHECK(sage_save_destroy(limited) == SAGE_OK);
    auto wrong_kind = document();
    auto gold_before = current.gold;
    CHECK(sage_save_restore(v3, wrong_kind.data(), wrong_kind.size()) == SAGE_ERR_ARGUMENT);
    CHECK(current.gold == gold_before);
    CHECK(sage_save_destroy(v1) == SAGE_OK);
    CHECK(sage_save_destroy(v3) == SAGE_OK);
    return 0;
}
struct Heap {
    long remaining = -1;
    size_t live = 0;
};
static void *alloc(size_t n, void *u) {
    auto *h = (Heap *)u;
    if (h->remaining == 0)
        return nullptr;
    if (h->remaining > 0)
        h->remaining--;
    auto *p = std::malloc(n ? n : 1);
    if (p)
        h->live++;
    return p;
}
static void *resize(void *p, size_t n, void *u) {
    if (!p)
        return alloc(n, u);
    auto *h = (Heap *)u;
    if (!n) {
        std::free(p);
        h->live--;
        return nullptr;
    }
    if (h->remaining == 0)
        return nullptr;
    if (h->remaining > 0)
        h->remaining--;
    return std::realloc(p, n);
}
static void free_mem(void *p, void *u) {
    if (p) {
        ((Heap *)u)->live--;
        std::free(p);
    }
}
static int empty_worlds() {
    auto c = cfg();
    auto *m = sage_scenes_create(&c, nullptr);
    CHECK(m);
    uint8_t *b = nullptr;
    size_t n = 0;
    CHECK(sage_scene_document_write(g(500), nullptr, 0, nullptr, &b, &n) == SAGE_OK);
    std::vector<uint8_t> empty(b, b + n);
    sage_free(nullptr, b);
    CHECK(sage_scenes_open(m, g(1), empty.data(), empty.size(), 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_edit(m, g(1), nullptr, 0, nullptr) == SAGE_OK);
    CHECK(sage_scenes_unload(m, g(1)) == SAGE_OK);
    CHECK(sage_scenes_capture(m, nullptr, &b, &n) == SAGE_OK);
    CHECK(sage_scenes_restore(m, b, n) == SAGE_OK);
    sage_free(nullptr, b);
    CHECK(sage_scenes_open(m, g(1), empty.data(), empty.size(), 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_undo(m, g(1)) == SAGE_ERR_NOT_FOUND); // disk saves exclude editor history
    CHECK(sage_scenes_destroy(m) == SAGE_OK);
    return 0;
}
static int identity_cursor() {
    auto c = cfg();
    auto doc = document();
    auto *m = sage_scenes_create(&c, nullptr);
    CHECK(m && reg(m) == SAGE_OK);
    CHECK(sage_scenes_open(m, g(1), doc.data(), doc.size(), 1, nullptr) == SAGE_OK);
    SageGuid previous{};
    for (int cycle = 0; cycle < 4; ++cycle) {
        SageSceneLease l{};
        CHECK(sage_scenes_acquire(m, g(1), &l) == SAGE_OK);
        auto *w = sage_scenes_world(m, l);
        auto e = sage_ecs_entity_create(w);
        CHECK(e != SAGE_NULL_ENTITY);
        auto fresh = sage_ecs_entity_guid(w, e);
        CHECK(!sage_guid_equal(previous, fresh));
        previous = fresh;
        CHECK(sage_ecs_entity_destroy(w, e) == SAGE_OK);
        CHECK(sage_scenes_release(m, l) == SAGE_OK);
        auto patch = pos(g(10), 9);
        CHECK(sage_scenes_edit(m, g(1), &patch, 1, nullptr) == SAGE_OK);
        CHECK(sage_scenes_undo(m, g(1)) == SAGE_OK);
        CHECK(sage_scenes_unload(m, g(1)) == SAGE_OK);
        uint8_t *b = nullptr;
        size_t n = 0;
        CHECK(sage_scenes_capture(m, nullptr, &b, &n) == SAGE_OK);
        CHECK(sage_scenes_restore(m, b, n) == SAGE_OK);
        sage_free(nullptr, b);
        CHECK(sage_scenes_open(m, g(1), doc.data(), doc.size(), 1, nullptr) == SAGE_OK);
    }
    CHECK(sage_scenes_destroy(m) == SAGE_OK);
    return 0;
}
static int allocation_failures() {
    auto doc = document();
    for (int fail = 0; fail < 100; fail++) {
        Heap heap;
        SageAllocator a{alloc, resize, free_mem, &heap};
        auto c = cfg();
        auto *m = sage_scenes_create(&c, &a);
        CHECK(m && reg(m) == SAGE_OK &&
              sage_scenes_open(m, g(1), doc.data(), doc.size(), 1, nullptr) == SAGE_OK);
        heap.remaining = fail;
        auto edit = pos(g(10), 9);
        auto result = sage_scenes_edit(m, g(1), &edit, 1, nullptr);
        heap.remaining = -1;
        CHECK(state(m, g(1), result == SAGE_OK ? 9 : 0, 100));
        CHECK(sage_scenes_destroy(m) == SAGE_OK);
        CHECK(heap.live == 0);
    }
    return 0;
}
static int fixture(const fs::path &path, SageGuid entity, float expected) {
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> data{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    if (data.size() >= 8 && !std::memcmp(data.data(), "SAGEPAK2", 8)) {
        auto *vfs = sage_vfs_stdio_create(path.parent_path().string().c_str(), nullptr);
        auto ac = sage_asset_manager_config_default();
        auto *assets = sage_asset_manager_create(&ac, nullptr);
        SageAssetHandle h{};
        const uint8_t *blob = nullptr;
        size_t n = 0;
        CHECK(sage_asset_mount_pack(assets, vfs, path.filename().string().c_str()) == SAGE_OK);
        CHECK(sage_asset_load(assets, "scenes/test", SAGE_ASSET_SCENE, &h) == SAGE_OK);
        CHECK(sage_asset_get_blob(assets, h, &blob, &n) == SAGE_OK);
        data.assign(blob, blob + n);
        sage_asset_release(assets, h);
        sage_asset_manager_destroy(assets);
        sage_vfs_destroy(vfs);
    }
    auto c = cfg();
    auto *m = sage_scenes_create(&c, nullptr);
    CHECK(m);
    CHECK(sage_scenes_open(m, g(1), data.data(), data.size(), 1, nullptr) == SAGE_OK);
    SageSceneLease l{};
    CHECK(sage_scenes_acquire(m, g(1), &l) == SAGE_OK);
    auto *w = sage_scenes_world(m, l);
    auto e = sage_ecs_entity_find_by_guid(w, entity);
    auto *t = sage_ecs_transform_get(w, e);
    CHECK(t && std::fabs(t->position_m[0] - expected) < 1e-5);
    CHECK(sage_scenes_release(m, l) == SAGE_OK);
    CHECK(sage_scenes_destroy(m) == SAGE_OK);
    return 0;
}
static int reimport_fixture(const fs::path &old_path, const fs::path &new_path, SageGuid entity,
                            float expected) {
    auto read = [](const fs::path &p) {
        std::ifstream f(p, std::ios::binary);
        return std::vector<uint8_t>{std::istreambuf_iterator<char>(f),
                                    std::istreambuf_iterator<char>()};
    };
    auto old = read(old_path), updated = read(new_path);
    auto c = cfg();
    auto *m = sage_scenes_create(&c, nullptr);
    CHECK(m);
    CHECK(sage_scenes_open(m, g(1), old.data(), old.size(), 1, nullptr) == SAGE_OK);
    auto patch = pos(entity, 99);
    CHECK(sage_scenes_edit(m, g(1), &patch, 1, nullptr) == SAGE_OK);
    CHECK(sage_scenes_open(m, g(1), updated.data(), updated.size(), 1, nullptr) == SAGE_OK);
    for (int pass = 0; pass < 2; pass++) {
        SageSceneLease l{};
        CHECK(sage_scenes_acquire(m, g(1), &l) == SAGE_OK);
        auto *w = sage_scenes_world(m, l);
        auto e = sage_ecs_entity_find_by_guid(w, entity);
        auto *t = sage_ecs_transform_get(w, e);
        CHECK(t && std::fabs(t->position_m[0] - (pass ? expected : 99)) < 1e-5);
        CHECK(sage_scenes_release(m, l) == SAGE_OK);
        if (!pass)
            CHECK(sage_scenes_undo(m, g(1)) == SAGE_OK);
    }
    CHECK(sage_scenes_destroy(m) == SAGE_OK);
    return 0;
}
int main(int argc, char **argv) {
    if (argc == 6) {
        SageGuid entity{};
        CHECK(sage_guid_parse(argv[4], &entity));
        return reimport_fixture(argv[2], argv[3], entity, std::strtof(argv[5], nullptr));
    }
    if (argc == 5) {
        SageGuid entity{};
        CHECK(sage_guid_parse(argv[3], &entity));
        return fixture(argv[2], entity, std::strtof(argv[4], nullptr));
    }
    CHECK(argc == 2);
    CHECK(lifecycle() == 0);
    CHECK(saves(fs::path(argv[1]) / "m35-save-store") == 0);
    CHECK(empty_worlds() == 0);
    CHECK(identity_cursor() == 0);
    CHECK(allocation_failures() == 0);
    std::puts("M35 scenes, reimport/undo, lifecycle, migration, transactional restore and "
              "power-loss recovery passed");
    return 0;
}
