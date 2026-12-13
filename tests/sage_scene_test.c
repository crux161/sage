/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S3 exit test: persistent SageGuid identity, hierarchy, SAGEBIN1 scene
 * round-trips, allocator leak checking, legacy SAGESCN1 reads, entity picking,
 * and persistent SAGEPAK2 asset GUIDs. Headless, zero GPU / SDL dependencies.
 */
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_guid.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#ifdef SAGE_SCENE_WITH_WAKA
#include "sage/sage_waka.h"
#include "waka/waka_query.h"
#endif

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

static int nearf(float a, float b) { return fabsf(a - b) < 1e-4f; }

/* =========================================================================
 * Tracking allocator (leak gate)
 * =========================================================================*/
#define TRACK_MAGIC 0x5A6E545241434Bull

typedef struct TrackHeader {
    size_t size;
    uint64_t magic;
} TrackHeader;

typedef struct TrackState {
    size_t live_bytes;
    size_t peak_bytes;
    uint64_t allocs;
    uint64_t frees;
} TrackState;

static void* track_alloc(size_t size, void* user_data) {
    TrackState* s = (TrackState*)user_data;
    TrackHeader* h = (TrackHeader*)malloc(sizeof(TrackHeader) + (size ? size : 1u));
    if (!h) return NULL;
    h->size = size;
    h->magic = TRACK_MAGIC;
    s->live_bytes += size;
    if (s->live_bytes > s->peak_bytes) s->peak_bytes = s->live_bytes;
    s->allocs++;
    return h + 1;
}

static void track_free(void* ptr, void* user_data) {
    TrackState* s = (TrackState*)user_data;
    TrackHeader* h;
    if (!ptr) return;
    h = ((TrackHeader*)ptr) - 1;
    if (h->magic != TRACK_MAGIC) {
        fprintf(stderr, "FAIL tracking allocator: bad free magic\n");
        failures++;
        return;
    }
    s->live_bytes -= h->size;
    s->frees++;
    h->magic = 0u;
    free(h);
}

static void* track_realloc(void* ptr, size_t size, void* user_data) {
    TrackHeader* h;
    size_t old_size;
    void* fresh;
    if (!ptr) return track_alloc(size, user_data);
    if (size == 0u) {
        track_free(ptr, user_data);
        return NULL;
    }
    h = ((TrackHeader*)ptr) - 1;
    old_size = h->size;
    fresh = track_alloc(size, user_data);
    if (!fresh) return NULL;
    memcpy(fresh, ptr, old_size < size ? old_size : size);
    track_free(ptr, user_data);
    return fresh;
}

static SageAllocator track_allocator(TrackState* state) {
    SageAllocator allocator;
    allocator.alloc = track_alloc;
    allocator.realloc = track_realloc;
    allocator.free = track_free;
    allocator.user_data = state;
    return allocator;
}

/* =========================================================================
 * GUID primitives
 * =========================================================================*/
static void test_guid_primitives(void) {
    SageGuid a = { 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull };
    SageGuid b = { 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull };
    SageGuid c = { 0x0123456789ABCDEEull, 0xFEDCBA9876543210ull };
    char text[SAGE_GUID_STRING_CAPACITY];
    SageGuid parsed;
    SageGuidRng rng1, rng2;
    SageGuid seq1[8], seq2[8];
    int i, j;

    CHECK(sage_guid_is_null(SAGE_GUID_NULL));
    CHECK(!sage_guid_is_null(a));
    CHECK(sage_guid_equal(a, b));
    CHECK(!sage_guid_equal(a, c));
    CHECK(sage_guid_compare(a, b) == 0);
    CHECK(sage_guid_compare(a, c) > 0);
    CHECK(sage_guid_compare(c, a) < 0);
    CHECK(sage_guid_hash(a) == sage_guid_hash(b));
    CHECK(sage_guid_hash(a) != 0u);
    CHECK(sage_guid_hash(SAGE_GUID_NULL) == 0u);

    /* Canonical UUID text: hi word first, big-endian bytes. */
    sage_guid_format(a, text);
    CHECK(strcmp(text, "fedcba98-7654-3210-0123-456789abcdef") == 0);
    CHECK(sage_guid_parse(text, &parsed) == 1);
    CHECK(sage_guid_equal(parsed, a));
    CHECK(sage_guid_parse("FEDCBA98-7654-3210-0123-456789ABCDEF", &parsed) == 1);
    CHECK(sage_guid_equal(parsed, a));
    CHECK(sage_guid_parse("fedcba98765432100123456789abcdef", &parsed) == 0);
    CHECK(sage_guid_parse("fedcba98-7654-3210-0123-456789abcdeg", &parsed) == 0);
    CHECK(sage_guid_parse("fedcba98-7654-3210-0123-456789abcde", &parsed) == 0);
    CHECK(sage_guid_parse(NULL, &parsed) == 0);

    /* Deterministic name+seed construction. */
    CHECK(sage_guid_equal(sage_guid_from_name("meshes/hero", 7u),
                          sage_guid_from_name("meshes/hero", 7u)));
    CHECK(!sage_guid_equal(sage_guid_from_name("meshes/hero", 7u),
                           sage_guid_from_name("meshes/hero", 8u)));
    CHECK(!sage_guid_equal(sage_guid_from_name("meshes/hero", 7u),
                           sage_guid_from_name("meshes/villain", 7u)));
    CHECK(!sage_guid_is_null(sage_guid_from_name("", 0u)));

    /* Seeded random streams replay identically and stay unique. */
    sage_guid_rng_seed(&rng1, 1234u);
    sage_guid_rng_seed(&rng2, 1234u);
    for (i = 0; i < 8; ++i) {
        seq1[i] = sage_guid_random(&rng1);
        seq2[i] = sage_guid_random(&rng2);
        CHECK(sage_guid_equal(seq1[i], seq2[i]));
        CHECK(!sage_guid_is_null(seq1[i]));
        for (j = 0; j < i; ++j) CHECK(!sage_guid_equal(seq1[i], seq1[j]));
    }
}

/* =========================================================================
 * Entity GUID lifecycle: create / find / destroy / recreate
 * =========================================================================*/
static void test_guid_lifecycle(void) {
    SageWorldConfig cfg = sage_ecs_config_default();
    SageWorld* world;
    SageGuid guid = sage_guid_from_name("prefab/barrel", 99u);
    SageGuid other = sage_guid_from_name("prefab/crate", 99u);
    SageEntity e1, e2, e3;

    cfg.max_entities = 16u;
    world = sage_ecs_world_create(&cfg);
    CHECK(world != NULL);

    e1 = sage_ecs_entity_create_with_guid(world, guid);
    CHECK(e1 != SAGE_NULL_ENTITY);
    CHECK(sage_guid_equal(sage_ecs_entity_guid(world, e1), guid));
    CHECK(sage_ecs_entity_find_by_guid(world, guid) == e1);

    /* Duplicate live GUIDs are rejected. */
    CHECK(sage_ecs_entity_create_with_guid(world, guid) == SAGE_NULL_ENTITY);
    CHECK(sage_ecs_entity_create_with_guid(world, SAGE_GUID_NULL) == SAGE_NULL_ENTITY);

    /* Plain create auto-assigns a persistent GUID. */
    e2 = sage_ecs_entity_create(world);
    CHECK(e2 != SAGE_NULL_ENTITY);
    CHECK(!sage_guid_is_null(sage_ecs_entity_guid(world, e2)));
    CHECK(sage_ecs_entity_find_by_guid(world, sage_ecs_entity_guid(world, e2)) == e2);

    /* Destroy, then recreate the same GUID: a new runtime handle resolves. */
    CHECK(sage_ecs_entity_destroy(world, e1) == SAGE_OK);
    CHECK(sage_ecs_entity_find_by_guid(world, guid) == SAGE_NULL_ENTITY);
    CHECK(sage_guid_is_null(sage_ecs_entity_guid(world, e1)));
    e3 = sage_ecs_entity_create_with_guid(world, guid);
    CHECK(e3 != SAGE_NULL_ENTITY);
    CHECK(e3 != e1); /* generation bumped */
    CHECK(sage_ecs_entity_find_by_guid(world, guid) == e3);
    CHECK(sage_ecs_entity_alive(world, e3));
    CHECK(!sage_ecs_entity_alive(world, e1));

    /* Stale handles never resolve. */
    CHECK(sage_ecs_entity_find_by_guid(world, other) == SAGE_NULL_ENTITY);
    CHECK(sage_ecs_entity_guid(world, e1).lo == 0u);

    /* GUID map survives many destroy/create cycles (tombstone rehash). */
    {
        int i;
        for (i = 0; i < 200; ++i) {
            SageGuid g = sage_guid_from_name("churn", (uint64_t)i);
            SageEntity e = sage_ecs_entity_create_with_guid(world, g);
            CHECK(e != SAGE_NULL_ENTITY);
            CHECK(sage_ecs_entity_find_by_guid(world, g) == e);
            CHECK(sage_ecs_entity_destroy(world, e) == SAGE_OK);
            CHECK(sage_ecs_entity_find_by_guid(world, g) == SAGE_NULL_ENTITY);
        }
    }
    sage_ecs_world_destroy(world);
}

/* =========================================================================
 * Hierarchy & world transforms
 * =========================================================================*/
static void test_hierarchy(void) {
    SageWorldConfig cfg = sage_ecs_config_default();
    SageWorld* world;
    SageEntity root, mid, leaf, other;
    SageTransform t, w;
    const SageHierarchy* h;
    float q90[4];

    cfg.max_entities = 16u;
    world = sage_ecs_world_create(&cfg);
    CHECK(world != NULL);
    root = sage_ecs_entity_create(world);
    mid = sage_ecs_entity_create(world);
    leaf = sage_ecs_entity_create(world);
    other = sage_ecs_entity_create(world);

    CHECK(sage_ecs_set_parent(world, mid, root) == SAGE_OK);
    CHECK(sage_ecs_set_parent(world, leaf, mid) == SAGE_OK);
    h = sage_ecs_hierarchy_get(world, leaf);
    CHECK(h && h->parent == mid);
    h = sage_ecs_hierarchy_get(world, root);
    CHECK(h && h->first_child == mid);
    h = sage_ecs_hierarchy_get(world, mid);
    CHECK(h && h->first_child == leaf);

    /* Cycle & self checks. */
    CHECK(sage_ecs_set_parent(world, root, leaf) == SAGE_ERR_ARGUMENT);
    CHECK(sage_ecs_set_parent(world, root, root) == SAGE_ERR_ARGUMENT);
    CHECK(sage_ecs_set_parent(world, mid, leaf) == SAGE_ERR_ARGUMENT);

    /* Local -> world propagation with scale. */
    sage_transform_identity(&t);
    t.position_m[0] = 10.0f;
    t.scale[0] = t.scale[1] = t.scale[2] = 2.0f;
    CHECK(sage_ecs_transform_set(world, root, &t) == SAGE_OK);
    sage_transform_identity(&t);
    t.position_m[0] = 1.0f;
    CHECK(sage_ecs_transform_set(world, mid, &t) == SAGE_OK);
    sage_transform_identity(&t);
    t.position_m[0] = 1.0f;
    CHECK(sage_ecs_transform_set(world, leaf, &t) == SAGE_OK);
    CHECK(sage_ecs_transform_world_get(world, leaf, &w) == SAGE_OK);
    CHECK(nearf(w.position_m[0], 14.0f)); /* 10 + 2*(1 + 1) */
    CHECK(nearf(w.scale[0], 2.0f));

    /* Rotation propagation: +90 deg about Y maps +X to -Z. */
    q90[0] = 0.0f; q90[1] = sinf(0.7853981634f); q90[2] = 0.0f; q90[3] = cosf(0.7853981634f);
    sage_transform_identity(&t);
    t.rotation_xyzw[0] = q90[0]; t.rotation_xyzw[1] = q90[1];
    t.rotation_xyzw[2] = q90[2]; t.rotation_xyzw[3] = q90[3];
    t.scale[0] = t.scale[1] = t.scale[2] = 1.0f;
    CHECK(sage_ecs_transform_set(world, root, &t) == SAGE_OK);
    CHECK(sage_ecs_transform_world_get(world, mid, &w) == SAGE_OK);
    CHECK(nearf(w.position_m[0], 0.0f));
    CHECK(nearf(w.position_m[2], -1.0f));

    /* Reparent leaf under other; sibling links stay consistent. */
    CHECK(sage_ecs_set_parent(world, leaf, other) == SAGE_OK);
    h = sage_ecs_hierarchy_get(world, mid);
    CHECK(h && h->first_child == SAGE_NULL_ENTITY);
    h = sage_ecs_hierarchy_get(world, other);
    CHECK(h && h->first_child == leaf);

    /* Destroying mid reparents nothing (leaf moved), destroy root with a
     * fresh child chain: children survive under the grandparent. */
    CHECK(sage_ecs_set_parent(world, mid, root) == SAGE_OK);
    CHECK(sage_ecs_set_parent(world, leaf, mid) == SAGE_OK);
    CHECK(sage_ecs_entity_destroy(world, mid) == SAGE_OK);
    h = sage_ecs_hierarchy_get(world, leaf);
    CHECK(h && h->parent == root);
    h = sage_ecs_hierarchy_get(world, root);
    CHECK(h && h->first_child == leaf);

    /* Root destruction orphans children. */
    CHECK(sage_ecs_entity_destroy(world, root) == SAGE_OK);
    h = sage_ecs_hierarchy_get(world, leaf);
    CHECK(h && h->parent == SAGE_NULL_ENTITY);

    sage_ecs_world_destroy(world);
}

/* =========================================================================
 * Labels, tags, asset references
 * =========================================================================*/
static void test_labels_tags_refs(void) {
    SageWorldConfig cfg = sage_ecs_config_default();
    SageWorld* world;
    SageEntity e;
    SageAssetRef ref, got;
    SageGuid mesh_guid = sage_guid_from_name("meshes/hero", 1u);
    SageGuid mat_guid = sage_guid_from_name("materials/hero", 1u);

    cfg.max_entities = 8u;
    world = sage_ecs_world_create(&cfg);
    e = sage_ecs_entity_create(world);

    CHECK(sage_ecs_entity_label(world, e) == NULL);
    CHECK(sage_ecs_entity_set_label(world, e, "Hero Prop") == SAGE_OK);
    CHECK(strcmp(sage_ecs_entity_label(world, e), "Hero Prop") == 0);
    CHECK(sage_ecs_entity_set_label(world, e, NULL) == SAGE_OK);
    CHECK(sage_ecs_entity_label(world, e) == NULL);
    CHECK(sage_ecs_entity_set_label(world, e, "Hero Prop") == SAGE_OK);

    CHECK(sage_ecs_entity_add_tag(world, e, "prop") == SAGE_OK);
    CHECK(sage_ecs_entity_add_tag(world, e, "hero") == SAGE_OK);
    CHECK(sage_ecs_entity_add_tag(world, e, "prop") == SAGE_OK); /* idempotent */
    CHECK(sage_ecs_entity_tag_count(world, e) == 2u);
    CHECK(sage_ecs_entity_has_tag(world, e, "hero"));
    CHECK(!sage_ecs_entity_has_tag(world, e, "villain"));
    CHECK(sage_ecs_entity_remove_tag(world, e, "prop") == SAGE_OK);
    CHECK(sage_ecs_entity_remove_tag(world, e, "prop") == SAGE_ERR_NOT_FOUND);
    CHECK(sage_ecs_entity_tag_count(world, e) == 1u);

    ref.guid = mesh_guid; ref.kind = SAGE_SCENE_ASSET_MESH; ref.slot = 0u;
    CHECK(sage_ecs_asset_ref_set(world, e, &ref) == SAGE_OK);
    ref.guid = mat_guid; ref.kind = SAGE_SCENE_ASSET_MATERIAL; ref.slot = 2u;
    CHECK(sage_ecs_asset_ref_set(world, e, &ref) == SAGE_OK);
    CHECK(sage_ecs_asset_ref_count(world, e) == 2u);
    /* Upsert by (kind, slot). */
    ref.guid = sage_guid_from_name("materials/hero_v2", 1u);
    CHECK(sage_ecs_asset_ref_set(world, e, &ref) == SAGE_OK);
    CHECK(sage_ecs_asset_ref_count(world, e) == 2u);
    CHECK(sage_ecs_asset_ref_get(world, e, 1u, &got) == SAGE_OK);
    CHECK(sage_guid_equal(got.guid, ref.guid));
    /* Null GUID removes. */
    ref.guid = SAGE_GUID_NULL;
    CHECK(sage_ecs_asset_ref_set(world, e, &ref) == SAGE_OK);
    CHECK(sage_ecs_asset_ref_count(world, e) == 1u);
    CHECK(sage_ecs_asset_ref_remove(world, e, SAGE_SCENE_ASSET_MESH, 0u) == SAGE_OK);
    CHECK(sage_ecs_asset_ref_count(world, e) == 0u);

    /* Metadata dies with the entity. */
    CHECK(sage_ecs_entity_destroy(world, e) == SAGE_OK);
    e = sage_ecs_entity_create(world);
    CHECK(sage_ecs_entity_label(world, e) == NULL);
    CHECK(sage_ecs_entity_tag_count(world, e) == 0u);
    CHECK(sage_ecs_asset_ref_count(world, e) == 0u);
    sage_ecs_world_destroy(world);
}

/* =========================================================================
 * SAGEBIN1 round-trip (byte-identical save -> load -> save)
 * =========================================================================*/
static void populate_scene(SageWorld* world,
                           SageEntity* out_root,
                           SageEntity* out_child,
                           SageEntity* out_mesh,
                           SageEntity* out_label_only) {
    SageTransform t;
    SageRenderBinding r;
    SagePhysicsBody b;
    SageAudioTrigger a;
    SageAssetRef ref;
    SageEntity root, child, mesh, label_only;

    root = sage_ecs_entity_create(world);
    child = sage_ecs_entity_create(world);
    mesh = sage_ecs_entity_create_with_guid(world, sage_guid_from_name("meshes/hero", 42u));
    label_only = sage_ecs_entity_create(world);

    sage_transform_identity(&t);
    t.position_m[0] = 1.0f; t.position_m[1] = 2.0f; t.position_m[2] = 3.0f;
    t.scale[0] = t.scale[1] = t.scale[2] = 2.0f;
    CHECK(sage_ecs_transform_set(world, root, &t) == SAGE_OK);
    r.shader_id = 1u; r.material_id = 2u; r.flags = 3u;
    CHECK(sage_ecs_render_binding_set(world, root, &r) == SAGE_OK);
    a.event_id = 7u; a.flags = 0u; a.gain = 0.5f; a.pitch = 1.2f;
    CHECK(sage_ecs_audio_trigger_set(world, root, &a) == SAGE_OK);
    CHECK(sage_ecs_entity_set_label(world, root, "root") == SAGE_OK);
    CHECK(sage_ecs_entity_add_tag(world, root, "static") == SAGE_OK);
    CHECK(sage_ecs_entity_add_tag(world, root, "env") == SAGE_OK);

    CHECK(sage_ecs_set_parent(world, child, root) == SAGE_OK);
    sage_transform_identity(&t);
    t.position_m[0] = 1.0f;
    CHECK(sage_ecs_transform_set(world, child, &t) == SAGE_OK);
    memset(&b, 0, sizeof(b));
    b.shape = SAGE_PHYSICS_SHAPE_BOX;
    b.flags = SAGE_PHYSICS_BODY_STATIC;
    b.material_tag = 5u;
    b.collision_layer = 2u;
    b.collision_mask = 0xFFu;
    b.friction = 0.4f;
    b.restitution = 0.1f;
    b.dimensions_m[0] = 0.5f; b.dimensions_m[1] = 1.0f; b.dimensions_m[2] = 0.25f;
    b.backend_handle = 0xDEADBEEFull; /* runtime-only: must be stripped */
    CHECK(sage_ecs_physics_body_set(world, child, &b) == SAGE_OK);
    CHECK(sage_ecs_entity_set_label(world, child, "child collider") == SAGE_OK);

    sage_transform_identity(&t);
    t.position_m[1] = 0.5f;
    CHECK(sage_ecs_transform_set(world, mesh, &t) == SAGE_OK);
    r.shader_id = 4u; r.material_id = 2u; r.flags = 0u;
    CHECK(sage_ecs_render_binding_set(world, mesh, &r) == SAGE_OK);
    ref.guid = sage_guid_from_name("meshes/hero", 42u);
    ref.kind = SAGE_SCENE_ASSET_MESH; ref.slot = 0u;
    CHECK(sage_ecs_asset_ref_set(world, mesh, &ref) == SAGE_OK);
    ref.guid = sage_guid_from_name("materials/hero", 42u);
    ref.kind = SAGE_SCENE_ASSET_MATERIAL; ref.slot = 2u;
    CHECK(sage_ecs_asset_ref_set(world, mesh, &ref) == SAGE_OK);
    CHECK(sage_ecs_entity_add_tag(world, mesh, "hero") == SAGE_OK);

    CHECK(sage_ecs_entity_set_label(world, label_only, "annotation") == SAGE_OK);

    *out_root = root;
    *out_child = child;
    *out_mesh = mesh;
    *out_label_only = label_only;
}

static void test_bin1_roundtrip(void) {
    SageWorldConfig cfg = sage_ecs_config_default();
    SageWorld* w1;
    SageWorld* w2;
    SageEntity root, child, mesh, label_only;
    SageEntity root2, child2, mesh2;
    uint8_t* bytes1 = NULL;
    uint8_t* bytes2 = NULL;
    size_t sz1 = 0u, sz2 = 0u;
    uint32_t restored = 0u;
    SageGuid mesh_guid = sage_guid_from_name("meshes/hero", 42u);
    const SagePhysicsBody* b;
    const SageHierarchy* h;
    SageTransform w;
    SageAssetRef ref;

    cfg.max_entities = 32u;
    w1 = sage_ecs_world_create(&cfg);
    w2 = sage_ecs_world_create(&cfg);
    CHECK(w1 && w2);
    populate_scene(w1, &root, &child, &mesh, &label_only);
    CHECK(sage_ecs_advance(w1, 0.1f) == SAGE_OK);
    CHECK(sage_ecs_advance(w1, 0.1f) == SAGE_OK);
    CHECK(sage_ecs_frame_index(w1) == 2u);
    CHECK(sage_ecs_simulation_tick(w1) > 0u);

    CHECK(sage_scene_serialize(w1, NULL, &bytes1, &sz1) == SAGE_OK);
    CHECK(sz1 > 8u && memcmp(bytes1, SAGE_BIN1_MAGIC, 8u) == 0);
    CHECK(sage_scene_deserialize(bytes1, sz1, w2, NULL, &restored) == SAGE_OK);
    CHECK(restored == 4u);
    CHECK(sage_scene_serialize(w2, NULL, &bytes2, &sz2) == SAGE_OK);
    CHECK(sz1 == sz2);
    CHECK(sz1 == sz2 && memcmp(bytes1, bytes2, sz1) == 0);

    /* Identity survives: GUID lookup resolves in the loaded world (handle
     * values may coincide across worlds; the GUID is the durable identity). */
    mesh2 = sage_ecs_entity_find_by_guid(w2, mesh_guid);
    CHECK(mesh2 != SAGE_NULL_ENTITY);
    CHECK(sage_guid_equal(sage_ecs_entity_guid(w2, mesh2), mesh_guid));
    root2 = sage_ecs_entity_find_by_guid(w2, sage_ecs_entity_guid(w1, root));
    child2 = sage_ecs_entity_find_by_guid(w2, sage_ecs_entity_guid(w1, child));
    CHECK(root2 != SAGE_NULL_ENTITY && child2 != SAGE_NULL_ENTITY);

    /* Runtime-only backend handle stripped. */
    b = sage_ecs_physics_body_get(w2, child2);
    CHECK(b != NULL && b->backend_handle == 0u);
    CHECK(b && b->collision_layer == 2u && b->collision_mask == 0xFFu);
    CHECK(b && nearf(b->dimensions_m[1], 1.0f));

    /* Hierarchy restored by GUID, world transform propagates. */
    h = sage_ecs_hierarchy_get(w2, child2);
    CHECK(h && h->parent == root2);
    CHECK(sage_ecs_transform_world_get(w2, child2, &w) == SAGE_OK);
    CHECK(nearf(w.position_m[0], 3.0f)); /* 1 + 2*1 */
    CHECK(nearf(w.position_m[1], 2.0f));

    /* Labels, tags, refs restored. */
    CHECK(strcmp(sage_ecs_entity_label(w2, root2), "root") == 0);
    CHECK(sage_ecs_entity_has_tag(w2, root2, "env"));
    CHECK(sage_ecs_entity_has_tag(w2, root2, "static"));
    CHECK(sage_ecs_entity_tag_count(w2, root2) == 2u);
    CHECK(sage_ecs_asset_ref_count(w2, mesh2) == 2u);
    CHECK(sage_ecs_asset_ref_get(w2, mesh2, 0u, &ref) == SAGE_OK);
    CHECK(ref.kind == SAGE_SCENE_ASSET_MESH && ref.slot == 0u);
    CHECK(sage_guid_equal(ref.guid, mesh_guid));
    CHECK(strcmp(sage_ecs_entity_label(w2,
          sage_ecs_entity_find_by_guid(w2, sage_ecs_entity_guid(w1, label_only))),
          "annotation") == 0);

    /* Clock state restored. */
    CHECK(sage_ecs_frame_index(w2) == sage_ecs_frame_index(w1));
    CHECK(sage_ecs_simulation_tick(w2) == sage_ecs_simulation_tick(w1));
    CHECK(nearf(sage_ecs_fixed_step(w2), sage_ecs_fixed_step(w1)));

    /* Corrupt payload rejected (CHKS). */
    bytes1[sz1 / 2u] ^= 0xFFu;
    {
        SageWorld* w3 = sage_ecs_world_create(&cfg);
        CHECK(sage_scene_deserialize(bytes1, sz1, w3, NULL, &restored) != SAGE_OK);
        sage_ecs_world_destroy(w3);
    }

    sage_free(NULL, bytes1);
    sage_free(NULL, bytes2);
    sage_ecs_world_destroy(w1);
    sage_ecs_world_destroy(w2);
}

/* =========================================================================
 * Legacy SAGESCN1 read compatibility
 * =========================================================================*/
typedef struct LegacyHeader {
    char magic[8];
    uint32_t version;
    uint32_t entity_count;
    float fixed_step_seconds;
    uint32_t payload_crc32;
    uint64_t frame_index;
    uint64_t simulation_tick;
} LegacyHeader;

static void test_legacy_scn1_read(void) {
    uint8_t buf[256];
    LegacyHeader hdr;
    SageTransform t;
    SagePhysicsBody b;
    uint32_t mask = 1u | 4u; /* transform | physics */
    size_t payload = sizeof(mask) + sizeof(t) + sizeof(b);
    size_t off = sizeof(hdr);
    SageWorldConfig cfg = sage_ecs_config_default();
    SageWorld* world;
    uint32_t restored = 0u;
    SageTransformView tv;

    memset(buf, 0, sizeof(buf));
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SAGE_SCENE_MAGIC, 8u);
    hdr.version = SAGE_SCENE_VERSION;
    hdr.entity_count = 1u;
    hdr.fixed_step_seconds = 1.0f / 60.0f;
    sage_transform_identity(&t);
    t.position_m[0] = -4.0f;
    memset(&b, 0, sizeof(b));
    b.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    b.dimensions_m[0] = 0.35f;
    b.backend_handle = 123u;
    memcpy(buf + off, &mask, sizeof(mask)); off += sizeof(mask);
    memcpy(buf + off, &t, sizeof(t)); off += sizeof(t);
    memcpy(buf + off, &b, sizeof(b)); off += sizeof(b);
    hdr.payload_crc32 = sage_crc32(buf + sizeof(hdr), payload);
    memcpy(buf, &hdr, sizeof(hdr));

    cfg.max_entities = 8u;
    world = sage_ecs_world_create(&cfg);
    CHECK(sage_scene_deserialize(buf, sizeof(hdr) + payload, world, NULL, &restored) == SAGE_OK);
    CHECK(restored == 1u);
    CHECK(sage_ecs_entity_count(world) == 1u);
    CHECK(sage_ecs_transform_view(world, &tv) == SAGE_OK && tv.count == 1u);
    CHECK(nearf(tv.components[0].position_m[0], -4.0f));
    CHECK(sage_ecs_physics_body_get(world, tv.entities[0])->backend_handle == 0u);
    /* Legacy entities receive fresh auto-GUIDs and re-serialize as SAGEBIN1. */
    CHECK(!sage_guid_is_null(sage_ecs_entity_guid(world, tv.entities[0])));
    {
        uint8_t* bytes = NULL;
        size_t sz = 0u;
        CHECK(sage_scene_serialize(world, NULL, &bytes, &sz) == SAGE_OK);
        CHECK(memcmp(bytes, SAGE_BIN1_MAGIC, 8u) == 0);
        sage_free(NULL, bytes);
    }
    sage_ecs_world_destroy(world);
}

/* =========================================================================
 * Leak gate: repeated world create/destroy cycles through a tracking
 * allocator, including serialization and hierarchy/metadata churn.
 * =========================================================================*/
static void leak_system(SageWorld* world, const SageSystemContext* context, void* user_data) {
    (void)world; (void)context; (void)user_data;
}

static void test_allocator_leaks(void) {
    TrackState state;
    SageAllocator allocator;
    int cycle;

    memset(&state, 0, sizeof(state));
    allocator = track_allocator(&state);

    for (cycle = 0; cycle < 40; ++cycle) {
        SageWorldConfig cfg = sage_ecs_config_default();
        SageWorld* w1;
        SageWorld* w2;
        SageEntity root, child, mesh, label_only;
        uint8_t* bytes1 = NULL;
        uint8_t* bytes2 = NULL;
        size_t sz1 = 0u, sz2 = 0u;
        uint32_t restored = 0u;

        cfg.max_entities = 64u;
        w1 = sage_ecs_world_create_ex(&cfg, &allocator);
        w2 = sage_ecs_world_create_ex(&cfg, &allocator);
        CHECK(w1 && w2);
        populate_scene(w1, &root, &child, &mesh, &label_only);
        CHECK(sage_ecs_system_register(w1, SAGE_PHASE_FIXED_UPDATE, leak_system, NULL) == SAGE_OK);
        CHECK(sage_ecs_advance(w1, 0.05f) == SAGE_OK);
        CHECK(sage_ecs_entity_destroy(w1, label_only) == SAGE_OK);
        label_only = sage_ecs_entity_create(w1);
        CHECK(sage_ecs_entity_set_label(w1, label_only, "recreated") == SAGE_OK);

        CHECK(sage_scene_serialize(w1, &allocator, &bytes1, &sz1) == SAGE_OK);
        CHECK(sage_scene_deserialize(bytes1, sz1, w2, NULL, &restored) == SAGE_OK);
        CHECK(restored == 4u);
        CHECK(sage_scene_serialize(w2, &allocator, &bytes2, &sz2) == SAGE_OK);
        CHECK(sz1 == sz2 && memcmp(bytes1, bytes2, sz1) == 0);

        sage_free(&allocator, bytes1);
        sage_free(&allocator, bytes2);
        sage_ecs_world_destroy(w1);
        sage_ecs_world_destroy(w2);
    }
    CHECK(state.live_bytes == 0u);
    CHECK(state.allocs == state.frees);
    CHECK(state.allocs > 0u);
}

/* =========================================================================
 * Entity picking
 * =========================================================================*/
static void test_picking(void) {
    SageWorldConfig cfg = sage_ecs_config_default();
    SageWorld* world;
    SageEntity box_near, box_far, trigger, sphere, parent, child;
    SageTransform t;
    SagePhysicsBody b;
    SagePickHit hit;
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    const float dir_x[3] = { 1.0f, 0.0f, 0.0f };
    const float dir_y[3] = { 0.0f, 1.0f, 0.0f };
    const float dir_z[3] = { 0.0f, 0.0f, -1.0f };

    cfg.max_entities = 16u;
    world = sage_ecs_world_create(&cfg);
    CHECK(world != NULL);

    memset(&b, 0, sizeof(b));
    b.shape = SAGE_PHYSICS_SHAPE_BOX;
    b.flags = SAGE_PHYSICS_BODY_STATIC;
    b.dimensions_m[0] = b.dimensions_m[1] = b.dimensions_m[2] = 1.0f;

    box_near = sage_ecs_entity_create(world);
    sage_transform_identity(&t);
    t.position_m[0] = 5.0f;
    CHECK(sage_ecs_transform_set(world, box_near, &t) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(world, box_near, &b) == SAGE_OK);

    box_far = sage_ecs_entity_create(world);
    t.position_m[0] = 10.0f;
    CHECK(sage_ecs_transform_set(world, box_far, &t) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(world, box_far, &b) == SAGE_OK);

    CHECK(sage_ecs_pick_ray(world, origin, dir_x, 100.0f, 0u, &hit) == SAGE_OK);
    CHECK(hit.entity == box_near);
    CHECK(sage_guid_equal(hit.guid, sage_ecs_entity_guid(world, box_near)));
    CHECK(nearf(hit.distance_m, 4.0f));
    CHECK(nearf(hit.point_m[0], 4.0f));
    CHECK(nearf(hit.normal[0], -1.0f));

    /* Miss. */
    CHECK(sage_ecs_pick_ray(world, origin, dir_y, 100.0f, 0u, &hit) == SAGE_ERR_NOT_FOUND);
    /* Range clamp. */
    CHECK(sage_ecs_pick_ray(world, origin, dir_x, 2.0f, 0u, &hit) == SAGE_ERR_NOT_FOUND);
    /* Bad input. */
    CHECK(sage_ecs_pick_ray(world, origin, dir_x, 0.0f, 0u, &hit) == SAGE_ERR_ARGUMENT);

    /* Triggers skipped unless requested. */
    trigger = sage_ecs_entity_create(world);
    t.position_m[0] = 2.0f;
    CHECK(sage_ecs_transform_set(world, trigger, &t) == SAGE_OK);
    b.flags = SAGE_PHYSICS_BODY_STATIC | SAGE_PHYSICS_BODY_TRIGGER;
    CHECK(sage_ecs_physics_body_set(world, trigger, &b) == SAGE_OK);
    b.flags = SAGE_PHYSICS_BODY_STATIC;
    CHECK(sage_ecs_pick_ray(world, origin, dir_x, 100.0f, 0u, &hit) == SAGE_OK);
    CHECK(hit.entity == box_near);
    CHECK(sage_ecs_pick_ray(world, origin, dir_x, 100.0f, SAGE_PICK_INCLUDE_TRIGGERS, &hit) == SAGE_OK);
    CHECK(hit.entity == trigger && nearf(hit.distance_m, 1.0f));

    /* Sphere along -Z. */
    sphere = sage_ecs_entity_create(world);
    sage_transform_identity(&t);
    t.position_m[2] = -8.0f;
    CHECK(sage_ecs_transform_set(world, sphere, &t) == SAGE_OK);
    b.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    b.dimensions_m[0] = 2.0f;
    CHECK(sage_ecs_physics_body_set(world, sphere, &b) == SAGE_OK);
    CHECK(sage_ecs_pick_ray(world, origin, dir_z, 100.0f, 0u, &hit) == SAGE_OK);
    CHECK(hit.entity == sphere && nearf(hit.distance_m, 6.0f));
    CHECK(nearf(hit.normal[2], 1.0f));

    /* Hierarchy-aware collider pose: child of a translated parent. */
    parent = sage_ecs_entity_create(world);
    child = sage_ecs_entity_create(world);
    sage_transform_identity(&t);
    t.position_m[1] = 3.0f;
    CHECK(sage_ecs_transform_set(world, parent, &t) == SAGE_OK);
    sage_transform_identity(&t);
    t.position_m[0] = 20.0f; t.position_m[1] = -3.0f;
    CHECK(sage_ecs_transform_set(world, child, &t) == SAGE_OK);
    b.shape = SAGE_PHYSICS_SHAPE_BOX;
    b.dimensions_m[0] = b.dimensions_m[1] = b.dimensions_m[2] = 1.0f;
    CHECK(sage_ecs_physics_body_set(world, child, &b) == SAGE_OK);
    CHECK(sage_ecs_set_parent(world, child, parent) == SAGE_OK);
    CHECK(sage_ecs_pick_ray(world, origin, dir_x, 100.0f, 0u, &hit) == SAGE_OK);
    CHECK(hit.entity == box_near); /* child at x=20 is farther */
    CHECK(sage_ecs_entity_destroy(world, box_near) == SAGE_OK);
    CHECK(sage_ecs_entity_destroy(world, box_far) == SAGE_OK);
    CHECK(sage_ecs_entity_destroy(world, trigger) == SAGE_OK);
    CHECK(sage_ecs_pick_ray(world, origin, dir_x, 100.0f, 0u, &hit) == SAGE_OK);
    CHECK(hit.entity == child && nearf(hit.distance_m, 19.0f));

    /* Capsule along +X in an isolated world. */
    {
        SageWorld* w2 = sage_ecs_world_create(&cfg);
        SageEntity cap = sage_ecs_entity_create(w2);
        sage_transform_identity(&t);
        t.position_m[0] = 12.0f;
        CHECK(sage_ecs_transform_set(w2, cap, &t) == SAGE_OK);
        b.shape = SAGE_PHYSICS_SHAPE_CAPSULE;
        b.dimensions_m[0] = 0.5f; /* radius */
        b.dimensions_m[1] = 1.0f; /* half-height */
        CHECK(sage_ecs_physics_body_set(w2, cap, &b) == SAGE_OK);
        CHECK(sage_ecs_pick_ray(w2, origin, dir_x, 100.0f, 0u, &hit) == SAGE_OK);
        CHECK(hit.entity == cap && nearf(hit.distance_m, 11.5f));
        sage_ecs_world_destroy(w2);
    }
    sage_ecs_world_destroy(world);
}

/* =========================================================================
 * Persistent asset GUIDs in SAGEPAK2 cold trailers
 * =========================================================================*/
static size_t build_pack_with_trailer(uint8_t* out, size_t cap,
                                      const char* vpath,
                                      const void* payload, size_t payload_sz,
                                      int trailer_v2,
                                      uint64_t guid_lo, uint64_t guid_hi) {
    SagePack2Header hdr;
    uint64_t phash = sage_xxh64_str(vpath);
    SagePack2Entry e;
    SagePack2Chunk ch;
    size_t toc_bytes = sizeof(uint64_t) + sizeof(SagePack2Entry) + sizeof(SagePack2Chunk);
    size_t data_off = (sizeof(hdr) + toc_bytes + 15u) & ~(size_t)15u;
    size_t pool_len = strlen(vpath) + 1u;
    size_t trailer_sz = trailer_v2 ? (16u + pool_len + 16u) : (4u + pool_len);
    size_t trailer_off = data_off + payload_sz;
    size_t total = trailer_off + trailer_sz;
    uint8_t* trailer;
    uint32_t zero = 0u;
    uint32_t magic = 0x32475254u;
    uint32_t count = 1u;
    uint32_t guid_table_offset = (uint32_t)(16u + pool_len);

    if (total > cap) return 0u;
    memset(out, 0, total);
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SAGE_PACK2_MAGIC, 8u);
    hdr.version = SAGE_PACK2_VERSION;
    hdr.flags = SAGE_PACK2_FLAG_HAS_TRAILER;
    hdr.toc_offset = (uint32_t)sizeof(hdr);
    hdr.toc_bytes = (uint32_t)toc_bytes;
    hdr.trailer_offset = (uint64_t)trailer_off;
    hdr.trailer_bytes = (uint32_t)trailer_sz;
    hdr.entry_count = 1u;
    hdr.chunk_count = 1u;
    hdr.page_alignment = SAGE_PACK2_PAGE_ALIGN;
    hdr.total_size = (uint64_t)total;

    memset(&e, 0, sizeof(e));
    e.asset_type = SAGE_ASSET_BLOB;
    e.first_virt_chunk = 0u;
    e.virt_chunk_count = 1u;
    e.virt_size = (uint32_t)payload_sz;
    e.content_xxh64 = sage_xxh64(payload, payload_sz, 0u);

    memset(&ch, 0, sizeof(ch));
    ch.file_offset = (uint64_t)data_off;
    ch.compressed_size = (uint32_t)payload_sz;
    ch.uncompressed_size = (uint32_t)payload_sz;
    ch.codec = SAGE_PACK_COMP_NONE;
    ch.xxh32 = sage_xxh32(payload, payload_sz, 0u);

    memcpy(out, &hdr, sizeof(hdr));
    memcpy(out + sizeof(hdr), &phash, sizeof(phash));
    memcpy(out + sizeof(hdr) + sizeof(phash), &e, sizeof(e));
    memcpy(out + sizeof(hdr) + sizeof(phash) + sizeof(e), &ch, sizeof(ch));
    memcpy(out + data_off, payload, payload_sz);

    trailer = out + trailer_off;
    if (trailer_v2) {
        memcpy(trailer + 0, &magic, 4u);
        memcpy(trailer + 4, &count, 4u);
        memcpy(trailer + 8, &zero, 4u); /* str_offs[0] = 0 */
        memcpy(trailer + 12, &guid_table_offset, 4u);
        memcpy(trailer + 16, vpath, pool_len);
        memcpy(trailer + 16 + pool_len, &guid_lo, 8u);
        memcpy(trailer + 24 + pool_len, &guid_hi, 8u);
    } else {
        memcpy(trailer + 0, &zero, 4u);
        memcpy(trailer + 4, vpath, pool_len);
    }
    return total;
}

typedef struct EnumCapture {
    uint64_t lo;
    uint64_t hi;
    char path[SAGE_ASSET_PATH_CAPACITY];
    int seen;
} EnumCapture;

static int capture_entry(const SageAssetPackEntryInfo* info, void* user_data) {
    EnumCapture* cap = (EnumCapture*)user_data;
    cap->lo = info->asset_guid_lo;
    cap->hi = info->asset_guid_hi;
    memcpy(cap->path, info->path, sizeof(cap->path));
    cap->seen++;
    return 0;
}

static void test_asset_guid_persistence(void) {
    uint8_t pack_v2[1024], pack_legacy[1024];
    const char* payload = "S3_ASSET_GUID_PAYLOAD";
    const char* vpath = "meshes/hero.sagemsh2";
    /* A stored GUID deliberately different from the vpath-derived fallback:
     * proves readers prefer the persistent trailer table. */
    uint64_t stored_lo = 0x1111111122222222ull;
    uint64_t stored_hi = 0x3333333344444444ull;
    size_t sz_v2, sz_legacy;
    SageVfs* vfs;
    SageAssetManagerConfig mcfg = sage_asset_manager_config_default();
    SageAssetManager* mgr;
    SageAssetPackEntryInfo info;
    SageGuid stored = { stored_lo, stored_hi };
    SageGuid derived = sage_guid_from_name(vpath, 0u);
    char path[SAGE_ASSET_PATH_CAPACITY];
    EnumCapture cap;

    sz_v2 = build_pack_with_trailer(pack_v2, sizeof(pack_v2), vpath,
                                    payload, strlen(payload), 1, stored_lo, stored_hi);
    sz_legacy = build_pack_with_trailer(pack_legacy, sizeof(pack_legacy), vpath,
                                        payload, strlen(payload), 0, 0u, 0u);
    CHECK(sz_v2 > 0u && sz_legacy > 0u);

    vfs = sage_vfs_memory_create(NULL);
    CHECK(vfs != NULL);
    CHECK(sage_vfs_memory_mount(vfs, "v2.sagepack", pack_v2, sz_v2) == SAGE_OK);
    CHECK(sage_vfs_memory_mount(vfs, "legacy.sagepack", pack_legacy, sz_legacy) == SAGE_OK);
    mgr = sage_asset_manager_create(&mcfg, NULL);
    CHECK(mgr != NULL);
    CHECK(sage_asset_mount_pack(mgr, vfs, "v2.sagepack") == SAGE_OK);

    CHECK(sage_asset_entry_info(mgr, vpath, &info) == SAGE_OK);
    CHECK(info.asset_guid_lo == stored_lo && info.asset_guid_hi == stored_hi);
    CHECK(strcmp(info.path, vpath) == 0);

    memset(&cap, 0, sizeof(cap));
    CHECK(sage_asset_enumerate_entries(mgr, 0u, capture_entry, &cap) == 1u);
    CHECK(cap.seen == 1 && cap.lo == stored_lo && cap.hi == stored_hi);
    CHECK(strcmp(cap.path, vpath) == 0);

    /* GUID -> path resolution survives independent of the lookup path. */
    CHECK(sage_asset_find_path_by_guid(mgr, stored, path) == SAGE_OK);
    CHECK(strcmp(path, vpath) == 0);
    /* The derived fallback is shadowed by the stored GUID. */
    CHECK(sage_asset_find_path_by_guid(mgr, derived, path) == SAGE_ERR_NOT_FOUND);

    /* Legacy offset-only trailer: deterministic vpath-derived GUID. */
    CHECK(sage_asset_mount_pack(mgr, vfs, "legacy.sagepack") == SAGE_OK);
    CHECK(sage_asset_entry_info(mgr, vpath, &info) == SAGE_OK);
    CHECK(info.asset_guid_lo == derived.lo && info.asset_guid_hi == derived.hi);
    CHECK(sage_asset_find_path_by_guid(mgr, derived, path) == SAGE_OK);
    CHECK(strcmp(path, vpath) == 0);

    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);
}

#ifdef SAGE_SCENE_WITH_WAKA
typedef struct SceneWakaMemSrc {
    const char* path;
    const char* code;
} SceneWakaMemSrc;

static int scene_waka_read(void* ud, const char* vpath, const char** out_bytes, size_t* out_len) {
    const SceneWakaMemSrc* s = (const SceneWakaMemSrc*)ud;
    if (!s || !vpath || strcmp(vpath, s->path) != 0) return 1;
    *out_bytes = s->code;
    *out_len = strlen(s->code);
    return 0;
}

static uint8_t* scene_waka_compile(const char* vpath, const char* code, size_t* out_size) {
    SceneWakaMemSrc src = { vpath, code };
    WakaFileProvider prov;
    WakaQueryConfig qcfg;
    WakaDiagnostic diag;
    WakaQuery* q;
    WakaQueryResult res;
    uint8_t* copy = NULL;

    memset(&prov, 0, sizeof(prov));
    prov.abi_version = WAKA_QUERY_ABI_VERSION;
    prov.struct_size = (uint32_t)sizeof(prov);
    prov.user = &src;
    prov.read = scene_waka_read;

    memset(&qcfg, 0, sizeof(qcfg));
    qcfg.abi_version = WAKA_QUERY_ABI_VERSION;
    qcfg.struct_size = (uint32_t)sizeof(qcfg);

    memset(&diag, 0, sizeof(diag));
    q = waka_query_create(&prov, &qcfg, &diag);
    if (!q) return NULL;
    memset(&res, 0, sizeof(res));
    if (waka_query_build(q, vpath, 0u, &res, &diag) == 0 && res.container && res.container_size > 0u) {
        copy = (uint8_t*)malloc(res.container_size);
        if (copy) {
            memcpy(copy, res.container, res.container_size);
            *out_size = res.container_size;
        }
    } else {
        fprintf(stderr, "scene_waka_compile failed: %s\n",
                res.diagnostics_json ? res.diagnostics_json : diag.message);
    }
    waka_query_destroy(q);
    return copy;
}

/* W4.8 exit gate: Waka component pools + S4 SageSchemaEditor + EntityRef GUID
 * resolution + canonical SAGEBIN1 round-trip + S5 PIE snapshot + 40-cycle leak check. */
static void test_waka_components_scene_and_s4(void) {
    const char* code =
        "--!strict\n"
        "type EntityRef = { id: number, guid_lo: number, guid_hi: number }\n"
        "type GuardMode = \"patrol\" | \"chase\" | \"standby\"\n"
        "component GuardStats\n"
        "    @editable @range(0, 100) @step(0.5) @units(\"hp\") @category(\"Combat\")\n"
        "    health: number = 50\n"
        "    @editable @tooltip(\"Squad callsign\")\n"
        "    callsign: string = \"Alpha\"\n"
        "    @editable\n"
        "    mode: GuardMode = \"patrol\"\n"
        "    @editable\n"
        "    target: EntityRef? = nil\n"
        "    @readonly\n"
        "    tier: number = 2\n"
        "    var alert: boolean = false\n"
        "end\n"
        "return GuardStats\n";
    size_t bin_sz = 0u;
    uint8_t* bin = scene_waka_compile("guard.waka", code, &bin_sz);
    char err[128] = { 0 };

    CHECK(bin != NULL);
    if (!bin) return;

    /* 1. Attach, edit via standard S4 SageSchemaEditor, resolve EntityRef,
     *    round-trip SAGEBIN1 scene + components, and verify S5 PIE snapshot. */
    {
        TrackState ts;
        SageAllocator alloc;
        SageWorldConfig wcfg = sage_ecs_config_default();
        SageWakaConfig kcfg = sage_waka_config_default();
        SageWorld* w1;
        SageWakaWorld* k1;
        SageGuid g_guard = sage_guid_from_name("scene/guard_a", 7u);
        SageGuid g_other = sage_guid_from_name("scene/guard_b", 7u);
        SageGuid g_wp = sage_guid_from_name("scene/waypoint", 7u);
        SageEntity e_guard, e_other, e_wp;
        uint8_t* s4_blob = NULL;
        size_t s4_sz = 0u;
        SageSchemaEditor* ed = NULL;
        const uint8_t* edited_blob = NULL;
        size_t edited_sz = 0u;
        uint8_t* scene_bytes = NULL;
        size_t scene_sz = 0u;
        uint8_t* comp_bytes_1 = NULL;
        size_t comp_sz_1 = 0u;
        uint8_t* comp_stripped = NULL;
        size_t comp_stripped_sz = 0u;
        uint8_t* snap_ecs = NULL;
        size_t snap_ecs_sz = 0u;
        uint8_t* snap_waka = NULL;
        size_t snap_waka_sz = 0u;
        double hp = 0.0;
        const char* cs = NULL;
        int32_t alert = 0, pr = 0;

        memset(&ts, 0, sizeof(ts));
        alloc = track_allocator(&ts);
        wcfg.max_entities = 64u;
        w1 = sage_ecs_world_create_ex(&wcfg, &alloc);
        kcfg.allocator = alloc;
        k1 = sage_waka_create(w1, &kcfg);
        CHECK(w1 != NULL && k1 != NULL);
        CHECK(sage_waka_load_container(k1, "guard", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
        CHECK(sage_waka_schema_count(k1) == 1u);

        e_guard = sage_ecs_entity_create_with_guid(w1, g_guard);
        e_other = sage_ecs_entity_create_with_guid(w1, g_other);
        e_wp = sage_ecs_entity_create_with_guid(w1, g_wp);
        CHECK(sage_waka_component_attach(k1, "GuardStats", e_guard) == SAGE_OK);
        CHECK(sage_waka_component_attach(k1, "GuardStats", e_other) == SAGE_OK);

        /* Export to standard S4 SAGEBIN1 -> edit via SageSchemaEditor (zero Waka UI). */
        CHECK(sage_waka_component_to_s4(k1, "GuardStats", e_guard, &alloc, &s4_blob, &s4_sz) == SAGE_OK);
        CHECK(sage_schema_editor_open(s4_blob, s4_sz, &alloc, &ed) == SAGE_OK);
        CHECK(sage_schema_validate(sage_schema_editor_view(ed)) == SAGE_OK);
        /* Out-of-range value rejected by S4 META validation! */
        CHECK(sage_schema_editor_write_f64(ed, 0u, 0u, "health", 999.0) != SAGE_OK);
        /* Valid S4 edits succeed. */
        CHECK(sage_schema_editor_write_f64(ed, 0u, 0u, "health", 75.5) == SAGE_OK);
        CHECK(sage_schema_editor_write_str(ed, 0u, 0u, "callsign", "Vanguard") == SAGE_OK);
        CHECK(sage_schema_editor_write_guid(ed, 0u, 0u, "target", g_wp) == SAGE_OK);
        CHECK(sage_schema_editor_write_bool(ed, 0u, 0u, "alert", 1) == SAGE_OK);
        CHECK(sage_schema_editor_finish(ed, &edited_blob, &edited_sz) == SAGE_OK);
        /* Apply edited S4 blob back into WakaComponentPool and verify EntityRef resolution. */
        CHECK(sage_waka_component_apply_s4(k1, "GuardStats", e_guard, edited_blob, edited_sz) == SAGE_OK);
        sage_schema_editor_close(ed);
        sage_free(&alloc, s4_blob);
        CHECK(sage_waka_field_get_f64(k1, "GuardStats", e_guard, "health", &hp, &pr) == SAGE_OK && nearf((float)hp, 75.5f));
        CHECK(sage_waka_field_get_str(k1, "GuardStats", e_guard, "callsign", &cs, &pr) == SAGE_OK && cs && strcmp(cs, "Vanguard") == 0);
        CHECK(sage_waka_field_get_bool(k1, "GuardStats", e_guard, "alert", &alert, &pr) == SAGE_OK && alert == 1);
        CHECK(sage_waka_field_resolve_entity(k1, "GuardStats", e_guard, "target") == e_wp);

        /* S5 PIE snapshot & restore (enforcing W6.6 empty undo log). */
        CHECK(sage_ecs_world_snapshot(w1, &alloc, &snap_ecs, &snap_ecs_sz) == SAGE_OK);
        CHECK(sage_waka_snapshot(k1, &snap_waka, &snap_waka_sz) == SAGE_OK);
        CHECK(sage_waka_field_set_f64(k1, "GuardStats", e_guard, "health", 10.0, 1, 1) == SAGE_OK);
        CHECK(sage_waka_field_get_f64(k1, "GuardStats", e_guard, "health", &hp, &pr) == SAGE_OK && nearf((float)hp, 10.0f));
        CHECK(sage_ecs_world_restore(w1, snap_ecs, snap_ecs_sz) == SAGE_OK);
        CHECK(sage_waka_restore(k1, snap_waka, snap_waka_sz) == SAGE_OK);
        CHECK(sage_waka_field_get_f64(k1, "GuardStats", e_guard, "health", &hp, &pr) == SAGE_OK && nearf((float)hp, 75.5f));
        sage_free(&alloc, snap_ecs);
        sage_waka_free_buffer(k1, snap_waka, snap_waka_sz);

        /* Canonical SAGEBIN1 scene + component serialization (with & without strip_meta). */
        CHECK(sage_scene_serialize(w1, &alloc, &scene_bytes, &scene_sz) == SAGE_OK);
        CHECK(sage_waka_serialize_components(k1, 0, &comp_bytes_1, &comp_sz_1) == SAGE_OK);
        CHECK(sage_waka_serialize_components(k1, 1, &comp_stripped, &comp_stripped_sz) == SAGE_OK);
        CHECK(comp_stripped_sz < comp_sz_1);
        sage_waka_free_buffer(k1, comp_stripped, comp_stripped_sz);

        /* Copy comp_bytes_1 out before destroying k1 so k1 frees its pool cleanly. */
        {
            uint8_t* saved_comp = (uint8_t*)malloc(comp_sz_1);
            SageWorld* w2;
            SageWakaWorld* k2;
            SageEntity e_guard2, e_wp2;
            uint8_t* comp_bytes_2 = NULL;
            size_t comp_sz_2 = 0u;
            CHECK(saved_comp != NULL);
            memcpy(saved_comp, comp_bytes_1, comp_sz_1);
            sage_waka_free_buffer(k1, comp_bytes_1, comp_sz_1);

            sage_waka_destroy(k1);
            sage_ecs_world_destroy(w1);

            /* Recreate world 2, load scene + Waka components, verify GUID reattachment & byte-identical save. */
            w2 = sage_ecs_world_create_ex(&wcfg, &alloc);
            k2 = sage_waka_create(w2, &kcfg);
            CHECK(sage_scene_deserialize(scene_bytes, scene_sz, w2, NULL, NULL) == SAGE_OK);
            CHECK(sage_waka_load_container(k2, "guard", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
            CHECK(sage_waka_deserialize_components(k2, saved_comp, comp_sz_1) == SAGE_OK);

            e_guard2 = sage_ecs_entity_find_by_guid(w2, g_guard);
            e_wp2 = sage_ecs_entity_find_by_guid(w2, g_wp);
            CHECK(e_guard2 != SAGE_NULL_ENTITY && e_wp2 != SAGE_NULL_ENTITY);
            CHECK(sage_waka_component_has(k2, "GuardStats", e_guard2) == 1);
            CHECK(sage_waka_field_get_f64(k2, "GuardStats", e_guard2, "health", &hp, &pr) == SAGE_OK && nearf((float)hp, 75.5f));
            CHECK(sage_waka_field_get_str(k2, "GuardStats", e_guard2, "callsign", &cs, &pr) == SAGE_OK && cs && strcmp(cs, "Vanguard") == 0);
            CHECK(sage_waka_field_resolve_entity(k2, "GuardStats", e_guard2, "target") == e_wp2);

            CHECK(sage_waka_serialize_components(k2, 0, &comp_bytes_2, &comp_sz_2) == SAGE_OK);
            CHECK(comp_sz_2 == comp_sz_1 && memcmp(comp_bytes_2, saved_comp, comp_sz_1) == 0);
            sage_waka_free_buffer(k2, comp_bytes_2, comp_sz_2);

            /* Detach/delete check. */
            CHECK(sage_waka_component_detach(k2, "GuardStats", e_guard2) == SAGE_OK);
            CHECK(sage_waka_component_has(k2, "GuardStats", e_guard2) == 0);

            sage_waka_destroy(k2);
            sage_ecs_world_destroy(w2);
            free(saved_comp);
        }
        sage_free(&alloc, scene_bytes);
        CHECK(ts.live_bytes == 0u);
        CHECK(ts.allocs == ts.frees);
    }

    /* 2. 40 world + Waka component cycles under tracking allocator -> 0 leaks. */
    {
        TrackState ts;
        SageAllocator alloc;
        int i;
        memset(&ts, 0, sizeof(ts));
        alloc = track_allocator(&ts);
        for (i = 0; i < 40; ++i) {
            SageWorldConfig wcfg = sage_ecs_config_default();
            SageWakaConfig kcfg = sage_waka_config_default();
            SageWorld* w;
            SageWakaWorld* k;
            SageEntity e;
            wcfg.max_entities = 16u;
            w = sage_ecs_world_create_ex(&wcfg, &alloc);
            kcfg.allocator = alloc;
            k = sage_waka_create(w, &kcfg);
            e = sage_ecs_entity_create(w);
            CHECK(sage_waka_load_container(k, "guard", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
            CHECK(sage_waka_component_attach(k, "GuardStats", e) == SAGE_OK);
            CHECK(sage_waka_field_set_f64(k, "GuardStats", e, "health", 42.0, 1, 1) == SAGE_OK);
            sage_waka_destroy(k);
            sage_ecs_world_destroy(w);
        }
        CHECK(ts.live_bytes == 0u);
        CHECK(ts.allocs == ts.frees);
    }

    free(bin);
}
#endif

int main(void) {
    test_guid_primitives();
    test_guid_lifecycle();
    test_hierarchy();
    test_labels_tags_refs();
    test_bin1_roundtrip();
    test_legacy_scn1_read();
    test_allocator_leaks();
    test_picking();
    test_asset_guid_persistence();
#ifdef SAGE_SCENE_WITH_WAKA
    test_waka_components_scene_and_s4();
#endif
    if (failures == 0) {
        printf("sage_scene_test: all checks passed\n");
        return 0;
    }
    fprintf(stderr, "sage_scene_test: %d check(s) failed\n", failures);
    return 1;
}
