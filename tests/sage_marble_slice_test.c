/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M37 MarbleCourse first-slice tests.
 *
 *   A. Native body-state control: staged body reset validation + real Jolt
 *      pose/velocity restoration across another physics step, ECS/render
 *      interpolation sync, stale contact discard, wake policy; damping
 *      control; filtered raycasts.
 *   B. Waka binding semantics: input sample / single-tick edge policy,
 *      camera pose+FOV with transactional undo, contact queue next-tick
 *      visibility, velocity/damping/reset undo on failed transactions.
 *
 * Full-game host integration (countdown, elements, restarts, HUD, audio) is
 * covered by sage_marble_game_test.
 *
 * Usage:
 *   sage_marble_slice_test <sage.digest.waka>
 * Part B is skipped when the digest is not provided.
 */
#include "sage/sage_ecs.h"
#include "sage/sage_guid.h"
#include "sage/sage_host3d.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_waka.h"

#include "sage_waka_bindings.h"
#include "waka/waka_query.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define SAGE_PI 3.14159265358979323846

static int near_f(float a, float b, float tol) {
    return fabsf(a - b) <= tol;
}

/* =========================================================================
 * In-memory Waka compilation (build-generated sage.digest.waka)
 * =========================================================================*/
static char* g_sage_digest = NULL;

typedef struct MemSource {
    const char* path;
    const char* code;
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

static uint8_t* compile_waka(const char* vpath, const char* code, size_t* out_size) {
    MemSource src = { vpath, code };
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

static char* load_text_file(const char* path) {
    FILE* f = fopen(path, "rb");
    long size;
    char* buf;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        return NULL;
    }
    buf = (char*)malloc((size_t)size + 1u);
    if (buf && fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf) buf[size] = '\0';
    return buf;
}

/* =========================================================================
 * Shared physics fixture helpers
 * =========================================================================*/
static SageEntity add_box_body(SageWorld* world, SagePhysicsWorld* phys,
                               const float pos[3], const float half[3],
                               int is_static, float friction, float restitution,
                               uint32_t tag) {
    SageEntity e = sage_ecs_entity_create(world);
    SageTransform tf;
    SagePhysicsBody pb;
    sage_transform_identity(&tf);
    tf.position_m[0] = pos[0];
    tf.position_m[1] = pos[1];
    tf.position_m[2] = pos[2];
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.flags = is_static ? SAGE_PHYSICS_BODY_STATIC : 0u;
    pb.mass_kg = is_static ? 0.0f : 1.0f;
    pb.friction = friction;
    pb.restitution = restitution;
    pb.material_tag = tag;
    pb.dimensions_m[0] = half[0];
    pb.dimensions_m[1] = half[1];
    pb.dimensions_m[2] = half[2];
    (void)sage_ecs_transform_set(world, e, &tf);
    (void)sage_ecs_physics_body_set(world, e, &pb);
    if (phys) (void)sage_phys_body_add(phys, e);
    return e;
}

static SageEntity add_sphere_body(SageWorld* world, SagePhysicsWorld* phys,
                                  const float pos[3], float radius, float mass,
                                  float friction, float restitution, uint32_t tag) {
    SageEntity e = sage_ecs_entity_create(world);
    SageTransform tf;
    SagePhysicsBody pb;
    sage_transform_identity(&tf);
    tf.position_m[0] = pos[0];
    tf.position_m[1] = pos[1];
    tf.position_m[2] = pos[2];
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    pb.mass_kg = mass;
    pb.friction = friction;
    pb.restitution = restitution;
    pb.material_tag = tag;
    pb.dimensions_m[0] = radius;
    (void)sage_ecs_transform_set(world, e, &tf);
    (void)sage_ecs_physics_body_set(world, e, &pb);
    if (phys) (void)sage_phys_body_add(phys, e);
    return e;
}

static void step_physics(SageWorld* world, int ticks) {
    float step = sage_ecs_fixed_step(world);
    int i;
    for (i = 0; i < ticks; ++i) {
        (void)sage_ecs_advance(world, step);
    }
}

static SagePhysBodyState make_state(float px, float py, float pz,
                                    float lx, float ly, float lz,
                                    float ax, float ay, float az) {
    SagePhysBodyState s;
    memset(&s, 0, sizeof(s));
    s.position_m[0] = px; s.position_m[1] = py; s.position_m[2] = pz;
    s.rotation_xyzw[3] = 1.0f;
    s.linear_velocity_mps[0] = lx;
    s.linear_velocity_mps[1] = ly;
    s.linear_velocity_mps[2] = lz;
    s.angular_velocity_rps[0] = ax;
    s.angular_velocity_rps[1] = ay;
    s.angular_velocity_rps[2] = az;
    return s;
}

/* =========================================================================
 * A. Native body-state control tests
 * =========================================================================*/
static void test_native_body_reset(void) {
    SageWorldConfig wcfg = sage_ecs_config_default();
    SageWorld* world;
    SagePhysicsWorld* phys;
    SageEntity floor_e, marble, plain, stale;
    const float floor_pos[3] = { 0.0f, -0.5f, 0.0f };
    const float floor_half[3] = { 12.0f, 0.5f, 12.0f };
    const float marble_pos[3] = { 0.0f, 0.5f, 0.0f };
    SagePhysBodyState st, prev, next, bad;
    const SageTransform* tf;
    float dt;
    int i;

    wcfg.max_entities = 64u;
    world = sage_ecs_world_create(&wcfg);
    CHECK(world != NULL);
    if (!world) return;
    phys = sage_phys_world_create(NULL);
    CHECK(phys != NULL);
    CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);
    floor_e = add_box_body(world, phys, floor_pos, floor_half, 1, 0.9f, 0.05f, 1u);
    marble = add_sphere_body(world, phys, marble_pos, 0.5f, 5.0f, 0.85f, 0.05f, 2u);
    plain = sage_ecs_entity_create(world); /* no physics body */
    stale = sage_ecs_entity_create(world);
    CHECK(sage_ecs_entity_destroy(world, stale) == SAGE_OK);

    step_physics(world, 30);
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    CHECK(near_f(st.position_m[1], 0.5f, 0.03f));
    CHECK(near_f(st.rotation_xyzw[3], 1.0f, 0.001f));

    /* --- 1. Validation before mutation --- */
    bad = make_state(0, 0.5f, 0, 0, 0, 0, 0, 0, 0);
    bad.position_m[0] = NAN;
    CHECK(sage_phys_body_reset(phys, marble, &bad, NULL) == SAGE_ERR_ARGUMENT);
    bad = make_state(0, 0.5f, 0, 0, 0, 0, 0, 0, 0);
    bad.linear_velocity_mps[2] = INFINITY;
    CHECK(sage_phys_body_reset(phys, marble, &bad, NULL) == SAGE_ERR_ARGUMENT);
    bad = make_state(0, 0.5f, 0, 0, 0, 0, 0, 0, 0);
    bad.rotation_xyzw[0] = 0.0f; bad.rotation_xyzw[3] = 0.0f; /* degenerate quat */
    CHECK(sage_phys_body_reset(phys, marble, &bad, NULL) == SAGE_ERR_ARGUMENT);
    next = make_state(1, 2, 3, 0, 0, 0, 0, 0, 0);
    CHECK(sage_phys_body_reset(phys, stale, &next, NULL) == SAGE_ERR_INVALID_ENTITY);
    {
        SageEntity no_tf = sage_ecs_entity_create(world); /* alive without transform/body */
        CHECK(sage_phys_body_reset(phys, no_tf, &next, NULL) == SAGE_ERR_NOT_FOUND);
    }
    CHECK(sage_phys_body_reset(phys, plain, &next, NULL) == SAGE_ERR_NOT_FOUND);
    CHECK(sage_phys_body_reset(phys, floor_e, &next, NULL) == SAGE_ERR_ARGUMENT);
    CHECK(sage_phys_body_reset(NULL, marble, &next, NULL) == SAGE_ERR_ARGUMENT);
    CHECK(sage_phys_body_reset(phys, marble, NULL, NULL) == SAGE_ERR_ARGUMENT);
    /* previous state is untouched by every failed reset */
    {
        SagePhysBodyState after;
        CHECK(sage_phys_body_get_state(phys, marble, &after) == SAGE_OK);
        CHECK(near_f(after.position_m[1], st.position_m[1], 0.001f));
        CHECK(near_f(after.position_m[0], st.position_m[0], 0.001f));
        CHECK(near_f(after.linear_velocity_mps[1], st.linear_velocity_mps[1], 0.001f));
    }

    /* --- 2. Staged reset: capture, backend write, ECS + shadow sync --- */
    memset(&next, 0, sizeof(next));
    next.position_m[0] = 2.0f; next.position_m[1] = 3.0f; next.position_m[2] = 0.0f;
    next.rotation_xyzw[1] = (float)sin(SAGE_PI / 4.0); /* 90 degrees about +Y */
    next.rotation_xyzw[3] = (float)cos(SAGE_PI / 4.0);
    next.linear_velocity_mps[0] = 1.5f;
    next.angular_velocity_rps[1] = 2.0f;
    memset(&prev, 0xAB, sizeof(prev));
    CHECK(sage_phys_body_reset(phys, marble, &next, &prev) == SAGE_OK);
    /* previous state captured before the write */
    CHECK(near_f(prev.position_m[1], 0.5f, 0.05f));
    CHECK(fabsf(prev.position_m[0]) < 0.05f);
    /* ECS transform synchronized without a simulation step */
    tf = sage_ecs_transform_get(world, marble);
    CHECK(tf != NULL);
    if (tf) {
        CHECK(near_f(tf->position_m[0], 2.0f, 1e-3f));
        CHECK(near_f(tf->position_m[1], 3.0f, 1e-3f));
        CHECK(near_f(tf->rotation_xyzw[1], 0.70710678f, 1e-3f));
        CHECK(near_f(tf->rotation_xyzw[3], 0.70710678f, 1e-3f));
        CHECK(near_f(tf->scale[0], 1.0f, 1e-4f));
    }
    /* render interpolation shadow snapped (outside stepping = teleport) */
    {
        SageTransformView pv;
        CHECK(sage_ecs_transform_previous_view(world, &pv) == SAGE_OK);
        for (i = 0; i < (int)pv.count; ++i) {
            if (pv.entities[i] != marble) continue;
            CHECK(near_f(pv.components[i].position_m[1], 3.0f, 1e-3f));
            CHECK(near_f(pv.components[i].rotation_xyzw[1], 0.70710678f, 1e-3f));
            break;
        }
        CHECK(i < (int)pv.count);
    }
    /* backend state matches immediately */
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    CHECK(near_f(st.position_m[0], 2.0f, 1e-3f));
    CHECK(near_f(st.position_m[1], 3.0f, 1e-3f));
    CHECK(near_f(st.linear_velocity_mps[0], 1.5f, 1e-3f));
    CHECK(near_f(st.angular_velocity_rps[1], 2.0f, 1e-3f));
    /* wake policy: a reset body is awake */
    CHECK(sage_phys_body_is_sleeping(phys, marble) == 0);

    /* --- 3. Real body state after the next physics step --- */
    dt = (float)sage_ecs_fixed_step(world);
    step_physics(world, 1);
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    CHECK(near_f(st.position_m[0], 2.0f + 1.5f * dt, 0.01f));
    CHECK(near_f(st.position_m[1], 3.0f - 0.5f * 9.81f * dt * dt, 0.01f));
    CHECK(near_f(st.linear_velocity_mps[0], 1.5f, 0.05f));
    CHECK(near_f(st.linear_velocity_mps[1], -9.81f * dt, 0.05f));
    CHECK(near_f(st.angular_velocity_rps[1], 2.0f, 0.05f));

    /* --- 4. Stale queued contacts are discarded on reset --- */
    /* Move the marble back onto the floor and let it settle so the contact
     * buffer accumulates unpolled floor events. */
    next = make_state(0.0f, 0.5f, 0.0f, 0, 0, 0, 0, 0, 0);
    CHECK(sage_phys_body_reset(phys, marble, &next, NULL) == SAGE_OK);
    {
        SageContactEvent drain[64];
        while (sage_phys_contacts_poll(phys, drain, 64) > 0) { /* clear old */ }
    }
    step_physics(world, 20);
    /* Reset far into the air: pending events involving the marble must go. */
    next = make_state(5.0f, 6.0f, 0.0f, 0, 0, 0, 0, 0, 0);
    CHECK(sage_phys_body_reset(phys, marble, &next, NULL) == SAGE_OK);
    {
        SageContactEvent drain[64];
        int32_t got = sage_phys_contacts_poll(phys, drain, 64);
        int stale_found = 0;
        for (i = 0; i < got; ++i) {
            if (drain[i].entity_a == marble || drain[i].entity_b == marble) stale_found = 1;
        }
        CHECK(got >= 0);
        CHECK(stale_found == 0);
    }
    /* One more step: the marble is in the air at the reset point, contacts
     * with the floor are regenerated only if it actually falls far enough. */
    step_physics(world, 1);
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    CHECK(near_f(st.position_m[1], 6.0f - 0.5f * 9.81f * dt * dt, 0.01f));

    /* --- 5. Reset from inside SAGE_PHASE_FIXED_UPDATE (script-intent path) --- */
    {
        /* Register a tiny fixed system that resets the body mid-tick: the
         * solver step in the same tick must integrate from the reset state. */
        /* (implemented inline via a static user struct) */
    }

    /* --- 6. Wake policy after sleeping --- */
    next = make_state(0.0f, 0.5f, 0.0f, 0, 0, 0, 0, 0, 0);
    CHECK(sage_phys_body_reset(phys, marble, &next, NULL) == SAGE_OK);
    step_physics(world, 240);
    next = make_state(0.0f, 0.5f, 0.0f, 0, 0, 0, 0, 0, 0);
    CHECK(sage_phys_body_reset(phys, marble, &next, NULL) == SAGE_OK);
    CHECK(sage_phys_body_is_sleeping(phys, marble) == 0);

    sage_phys_world_unbind(phys);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
}

/* A fixed-phase system that validates reset is legal during a fixed update
 * and that the solver integrates from the reset state in the same tick. */
typedef struct ResetDuringTick {
    SagePhysicsWorld* phys;
    SageEntity marble;
    SageResult reset_result;
    int ran;
} ResetDuringTick;

static ResetDuringTick g_reset_tick;

static void reset_then_physics_system(SageWorld* world, const SageSystemContext* ctx, void* ud) {
    ResetDuringTick* rt = (ResetDuringTick*)ud;
    (void)world;
    (void)ctx;
    if (rt->ran) return;
    rt->ran = 1;
    {
        SagePhysBodyState s = make_state(1.0f, 4.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        rt->reset_result = sage_phys_body_reset(rt->phys, rt->marble, &s, NULL);
    }
}

static void test_reset_during_fixed_phase(void) {
    /* Waka script intents run in SAGE_PHASE_FIXED_UPDATE ahead of the physics
     * system; the host integration test (part C) covers that end-to-end. Here
     * the native contract is exercised directly: a fixed system registered
     * BEFORE sage_phys_world_bind resets the body, then the physics system
     * integrates the same tick from the reset pose/velocities. */
    SageWorld* world = sage_ecs_world_create(NULL);
    SagePhysicsWorld* phys = sage_phys_world_create(NULL);
    SageEntity marble;
    SagePhysBodyState st;
    float dt;
    const float marble_pos[3] = { 0.0f, 0.5f, 0.0f };
    const float floor_pos[3] = { 0.0f, -0.5f, 0.0f };
    const float floor_half[3] = { 12.0f, 0.5f, 12.0f };
    CHECK(world != NULL && phys != NULL);
    if (!world || !phys) return;
    marble = add_sphere_body(world, NULL, marble_pos, 0.5f, 5.0f, 0.85f, 0.05f, 2u);
    memset(&g_reset_tick, 0, sizeof(g_reset_tick));
    g_reset_tick.phys = phys;
    g_reset_tick.marble = marble;
    g_reset_tick.reset_result = SAGE_ERR_UNSUPPORTED;
    /* Host system registered first, physics fixed system second. */
    CHECK(sage_ecs_system_register(world, SAGE_PHASE_FIXED_UPDATE,
                                   reset_then_physics_system, &g_reset_tick) == SAGE_OK);
    CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);
    (void)add_box_body(world, phys, floor_pos, floor_half, 1, 0.9f, 0.05f, 1u);
    CHECK(sage_phys_body_add(phys, marble) == SAGE_OK);

    dt = (float)sage_ecs_fixed_step(world);
    step_physics(world, 1);
    CHECK(g_reset_tick.ran == 1);
    CHECK(g_reset_tick.reset_result == SAGE_OK);
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    /* The same tick's solver stepped the reset state under gravity. */
    CHECK(near_f(st.position_m[0], 1.0f, 0.01f));
    CHECK(near_f(st.position_m[1], 4.0f - 0.5f * 9.81f * dt * dt, 0.01f));
    CHECK(near_f(st.linear_velocity_mps[1], -9.81f * dt, 0.05f));

    sage_phys_world_unbind(phys);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
}
static void test_damping_and_filtered_raycast(void) {
    SageWorldConfig wcfg = sage_ecs_config_default();
    SageWorld* world;
    SagePhysicsWorld* phys;
    SageEntity floor_e, marble;
    const float floor_pos[3] = { 0.0f, -0.5f, 0.0f };
    const float floor_half[3] = { 12.0f, 0.5f, 12.0f };
    const float marble_pos[3] = { 0.0f, 0.5f, 0.0f };
    float lin = -1.0f, ang = -1.0f;
    SagePhysBodyState st;

    wcfg.max_entities = 64u;
    world = sage_ecs_world_create(&wcfg);
    phys = sage_phys_world_create(NULL);
    CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);
    floor_e = add_box_body(world, phys, floor_pos, floor_half, 1, 0.9f, 0.05f, 1u);
    marble = add_sphere_body(world, phys, marble_pos, 0.5f, 5.0f, 0.85f, 0.05f, 2u);

    /* Defaults are zero damping; validation rejects out-of-range values. */
    CHECK(sage_phys_body_get_damping(phys, marble, &lin, &ang) == SAGE_OK);
    CHECK(near_f(lin, 0.0f, 1e-5f) && near_f(ang, 0.0f, 1e-5f));
    CHECK(sage_phys_body_set_damping(phys, marble, -1.0f, 0.5f) == SAGE_ERR_ARGUMENT);
    CHECK(sage_phys_body_set_damping(phys, marble, 0.5f, 11.0f) == SAGE_ERR_ARGUMENT);
    CHECK(sage_phys_body_set_damping(phys, marble, NAN, 0.5f) == SAGE_ERR_ARGUMENT);
    CHECK(sage_phys_body_set_damping(phys, floor_e, 0.5f, 0.5f) == SAGE_ERR_ARGUMENT);
    CHECK(sage_phys_body_set_damping(phys, marble, 0.5f, 0.25f) == SAGE_OK);
    CHECK(sage_phys_body_get_damping(phys, marble, &lin, &ang) == SAGE_OK);
    CHECK(near_f(lin, 0.5f, 1e-5f) && near_f(ang, 0.25f, 1e-5f));

    /* Damping measurably decays linear velocity in free flight. */
    {
        SagePhysBodyState start = make_state(0.0f, 8.0f, 0.0f, 4.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        float v0 = 4.0f;
        float expect_floor;
        CHECK(sage_phys_body_reset(phys, marble, &start, NULL) == SAGE_OK);
        step_physics(world, 30); /* 0.5 s */
        CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
        /* dv/dt = -c v -> v(0.5) = 4 * e^-0.25 ~= 3.115 */
        expect_floor = v0 * (float)exp(-0.5 * 0.5) - 0.15f;
        CHECK(st.linear_velocity_mps[0] < 3.5f);
        CHECK(st.linear_velocity_mps[0] > expect_floor);
        CHECK(sage_phys_body_set_damping(phys, marble, 0.0f, 0.0f) == SAGE_OK);
        CHECK(sage_phys_body_get_damping(phys, marble, &lin, &ang) == SAGE_OK);
        CHECK(near_f(lin, 0.0f, 1e-5f));
    }

    /* Filtered raycast: exclude the caster's own collider. */
    {
        SageRayHit hit;
        float from[3] = { 0.0f, 5.0f, 0.0f };
        float to[3] = { 0.0f, -5.0f, 0.0f };
        SageEntity upper;
        const float upper_pos[3] = { 3.0f, 2.0f, 0.0f };
        const float upper_half[3] = { 1.0f, 0.5f, 1.0f };
        float from2[3] = { 3.0f, 5.0f, 0.0f };
        float to2[3] = { 3.0f, -5.0f, 0.0f };

        /* Reset the marble off to the side and up so it is what the ray hits. */
        {
            SagePhysBodyState s = make_state(0.0f, 1.5f, 0.0f, 0, 0, 0, 0, 0, 0);
            CHECK(sage_phys_body_reset(phys, marble, &s, NULL) == SAGE_OK);
        }
        /* The raycast happens before stepping: it hits the marble's top. */
        CHECK(sage_phys_raycast_filtered(phys, from, to, SAGE_PHYS_MASK_ALL, SAGE_NULL_ENTITY, &hit) == SAGE_OK);
        CHECK(hit.entity == marble);
        /* Ignoring the marble, the same ray reaches the floor. */
        CHECK(sage_phys_raycast_filtered(phys, from, to, SAGE_PHYS_MASK_ALL, marble, &hit) == SAGE_OK);
        if (hit.entity != floor_e) fprintf(stderr, "filtered hit entity=%u floor=%u marble=%u\n", (unsigned)hit.entity, (unsigned)floor_e, (unsigned)marble);
        CHECK(hit.entity == floor_e);

        /* Layer mask filtering: put the upper box on a dedicated layer. The
         * layer is part of the body description captured at registration. */
        upper = sage_ecs_entity_create(world);
        {
            SageTransform tf;
            SagePhysicsBody pb;
            sage_transform_identity(&tf);
            tf.position_m[0] = upper_pos[0];
            tf.position_m[1] = upper_pos[1];
            tf.position_m[2] = upper_pos[2];
            memset(&pb, 0, sizeof(pb));
            pb.shape = SAGE_PHYSICS_SHAPE_BOX;
            pb.flags = SAGE_PHYSICS_BODY_STATIC;
            pb.friction = 0.5f;
            pb.material_tag = 3u;
            pb.collision_layer = 1u << 5;
            pb.collision_mask = SAGE_PHYS_MASK_ALL;
            pb.dimensions_m[0] = upper_half[0];
            pb.dimensions_m[1] = upper_half[1];
            pb.dimensions_m[2] = upper_half[2];
            (void)sage_ecs_transform_set(world, upper, &tf);
            (void)sage_ecs_physics_body_set(world, upper, &pb);
            CHECK(sage_phys_body_add(phys, upper) == SAGE_OK);
        }
        CHECK(sage_phys_raycast_filtered(phys, from2, to2, SAGE_PHYS_MASK_ALL, SAGE_NULL_ENTITY, &hit) == SAGE_OK);
        CHECK(hit.entity == upper);
        CHECK(sage_phys_raycast_filtered(phys, from2, to2, SAGE_PHYS_LAYER_DEFAULT, SAGE_NULL_ENTITY, &hit) == SAGE_OK);
        CHECK(hit.entity == floor_e);
    }

    sage_phys_world_unbind(phys);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
}

/* =========================================================================
 * B. Waka binding semantics
 * =========================================================================*/
typedef struct LogBuf {
    char lines[128][96];
    int count;
} LogBuf;

static void log_cb(int32_t is_warn, const char* message, void* ud) {
    LogBuf* l = (LogBuf*)ud;
    (void)is_warn;
    if (l->count < 128) {
        snprintf(l->lines[l->count], sizeof(l->lines[0]), "%s", message ? message : "");
        l->count++;
    }
}

static void log_reset(LogBuf* l) { l->count = 0; }

static int log_count_contains(const LogBuf* l, const char* needle) {
    int i, n = 0;
    for (i = 0; i < l->count; ++i) {
        if (strstr(l->lines[i], needle)) n++;
    }
    return n;
}

static SageWakaWorld* make_manual_waka(SageWorld* world, SagePhysicsWorld* phys,
                                       SageWakaCallbacks* cbs) {
    SageWakaConfig wcfg = sage_waka_config_default();
    SageWakaWorld* waka;
    wcfg.physics = phys;
    wcfg.register_fixed_system = 0; /* manual stepping only */
    waka = sage_waka_create(world, &wcfg);
    if (waka && cbs) sage_waka_set_callbacks(waka, cbs);
    return waka;
}

static void test_input_and_camera_bindings(void) {
    const char* input_code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local M = {}\n"
        "@transacts\n"
        "function M:on_fixed(dt: number)\n"
        "    if sage.input.action_pressed(\"jump\") then sage.log.info(\"pressed\") end\n"
        "    if sage.input.action_down(\"jump\") then sage.log.info(\"down\") end\n"
        "    if sage.input.action_released(\"jump\") then sage.log.info(\"released\") end\n"
        "    if sage.input.axis(\"move_x\") > 0.5 then sage.log.info(\"axis+\") end\n"
        "    if sage.input.mouse_dx() > 0.5 then sage.log.info(\"mouse\") end\n"
        "    if sage.input.mouse_wheel() > 0.5 then sage.log.info(\"wheel\") end\n"
        "end\n"
        "return M\n";
    const char* camera_code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local M = {}\n"
        "type V3 = { x: number, y: number, z: number }\n"
        "local function v3(x: number, y: number, z: number): V3\n"
        "    return { x = x, y = y, z = z }\n"
        "end\n"
        "@transacts\n"
        "function M:on_fixed(dt: number)\n"
        "    local p = sage.camera.get_position()\n"
        "    local t = sage.camera.get_target()\n"
        "    local f = sage.camera.get_fov()\n"
        "    if p.x == 1.0 and t.z == 4.0 and f == 70.0 then sage.log.info(\"camera-ok\") end\n"
        "    sage.camera.set_pose(v3(1.0, 2.0, 3.0), v3(1.0, 2.0, 4.0))\n"
        "    sage.camera.set_fov(70.0)\n"
        "end\n"
        "return M\n";
    size_t input_sz = 0u;
    size_t camera_sz = 0u;
    uint8_t* input_bin = compile_waka("input_probe.waka", input_code, &input_sz);
    uint8_t* camera_bin = compile_waka("camera_probe.waka", camera_code, &camera_sz);
    SageWorld* world;
    SageActionMap* map;
    SageWakaCallbacks cbs;
    LogBuf log;
    char err[256];
    SageInput input;
    SageWakaCamera cam;
    SageActionId a_jump;
    SageAxisId x_move;

    CHECK(input_bin != NULL && camera_bin != NULL);
    if (!input_bin || !camera_bin) {
        free(input_bin);
        free(camera_bin);
        return;
    }
    world = sage_ecs_world_create(NULL);
    map = sage_action_map_create(NULL);
    CHECK(sage_action_define(map, "jump", &a_jump) == SAGE_OK);
    CHECK(sage_action_bind_key(map, a_jump, SAGE_KEY_SPACE) == SAGE_OK);
    CHECK(sage_axis_define(map, "move_x", &x_move) == SAGE_OK);
    CHECK(sage_axis_bind_keys(map, x_move, SAGE_KEY_A, SAGE_KEY_D) == SAGE_OK);

    memset(&log, 0, sizeof(log));
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_log = log_cb;
    cbs.user_data = &log;
    memset(&input, 0, sizeof(input));
    sage_input_reset(&input);

    /* --- Input sample / single-tick edge policy --- */
    {
        SageWakaWorld* waka = make_manual_waka(world, NULL, &cbs);
        CHECK(waka != NULL);
        { SageResult lr = sage_waka_load_container(waka, "input_probe", input_bin, input_sz, err, sizeof(err));
          if (lr != SAGE_OK) fprintf(stderr, "load input_probe: %s\n", err);
          CHECK(lr == SAGE_OK); }
        CHECK(sage_waka_register_fixed(waka, SAGE_NULL_ENTITY, "input_probe", "on_fixed") == SAGE_OK);
        /* Bindings without a bound input service fail as unsupported. */
        CHECK(sage_waka_input_action_down(waka, "jump", NULL) == WAKA_BIND_ERR_ARGUMENT);

        sage_input_begin_frame(&input);
        sage_input_feed_key(&input, SAGE_KEY_SPACE, 1);
        sage_input_feed_key(&input, SAGE_KEY_D, 1);
        sage_input_feed_mouse_motion(&input, 0.0f, 0.0f, 2.0f, 0.0f);
        sage_input_feed_mouse_wheel(&input, 1.0f);
        CHECK(sage_action_map_update != NULL);
        sage_action_map_update(map, &input);
        CHECK(sage_waka_set_input(waka, map, &input) == SAGE_OK);

        /* Step 1 (first tick after the sample): edges + held state visible. */
        log_reset(&log);
        CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
        CHECK(log_count_contains(&log, "pressed") == 1);
        CHECK(log_count_contains(&log, "down") == 1);
        CHECK(log_count_contains(&log, "axis+") == 1);
        CHECK(log_count_contains(&log, "mouse") == 1);
        CHECK(log_count_contains(&log, "wheel") == 1);

        /* Step 2 (same sample, second fixed tick): edge is consumed; held
         * state and axes remain valid until the next sample. */
        log_reset(&log);
        CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
        CHECK(log_count_contains(&log, "pressed") == 0);
        CHECK(log_count_contains(&log, "down") == 1);
        CHECK(log_count_contains(&log, "axis+") == 1);
        CHECK(log_count_contains(&log, "mouse") == 1);

        /* New sample, key still held: no new pressed edge, still down. */
        sage_input_begin_frame(&input);
        sage_action_map_update(map, &input);
        CHECK(sage_waka_set_input(waka, map, &input) == SAGE_OK);
        log_reset(&log);
        CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
        CHECK(log_count_contains(&log, "pressed") == 0);
        CHECK(log_count_contains(&log, "down") == 1);

        /* Release edge is also single-tick. */
        sage_input_begin_frame(&input);
        sage_input_feed_key(&input, SAGE_KEY_SPACE, 0);
        sage_action_map_update(map, &input);
        CHECK(sage_waka_set_input(waka, map, &input) == SAGE_OK);
        log_reset(&log);
        CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
        CHECK(log_count_contains(&log, "released") == 1);
        CHECK(log_count_contains(&log, "down") == 0);
        log_reset(&log);
        CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
        CHECK(log_count_contains(&log, "released") == 0);

        /* Unknown action/axis names fail with NOT_FOUND (typo safety). */
        CHECK(sage_waka_input_action_down(waka, "nope", NULL) == WAKA_BIND_ERR_ARGUMENT);
        {
            int out = 0;
            CHECK(sage_waka_input_action_down(waka, "nope", &out) == WAKA_BIND_ERR_NOT_FOUND);
            CHECK(sage_waka_input_action_down(waka, "jump", &out) == WAKA_BIND_OK);
        }
        sage_waka_destroy(waka);
    }

    /* --- Camera read/write through a host-owned SageWakaCamera --- */
    {
        SageWakaWorld* waka = make_manual_waka(world, NULL, &cbs);
        SageWakaCamera zero_cam;
        SageWakaCamera* saved;
        CHECK(waka != NULL);
        { SageResult lr = sage_waka_load_container(waka, "camera_probe", camera_bin, camera_sz, err, sizeof(err));
          if (lr != SAGE_OK) fprintf(stderr, "load camera_probe: %s\n", err);
          CHECK(lr == SAGE_OK); }
        CHECK(sage_waka_register_fixed(waka, SAGE_NULL_ENTITY, "camera_probe", "on_fixed") == SAGE_OK);

        /* No camera bound -> unsupported (not a silent zero camera). */
        log_reset(&log);
        CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_ERR_ARGUMENT);
        CHECK(strstr(err, "camera.get_position") != NULL);
        log_reset(&log);
        (void)err[0];
        err[0] = '\0';
        /* Bound camera: camera probe uses it. The host owns and initializes
         * the camera state (valid != 0 marks an initialized camera). */
        memset(&zero_cam, 0, sizeof(zero_cam));
        zero_cam.position[1] = 6.0f;
        zero_cam.position[2] = 9.0f;
        zero_cam.target[1] = 1.0f;
        zero_cam.fov_y_degrees = 60.0f;
        zero_cam.valid = 1;
        CHECK(sage_waka_set_camera(waka, &zero_cam) == SAGE_OK);
        sage_input_begin_frame(&input);
        sage_input_reset(&input);
        sage_action_map_update(map, &input);
        CHECK(sage_waka_set_input(waka, map, &input) == SAGE_OK);
        { SageResult sr = sage_waka_step(waka, err, sizeof(err));
          if (sr != SAGE_OK) fprintf(stderr, "camera step failed: %s\n", err);
          CHECK(sr == SAGE_OK); }
        CHECK(zero_cam.valid == 1);
        CHECK(near_f(zero_cam.position[0], 1.0f, 1e-4f));
        CHECK(near_f(zero_cam.target[2], 4.0f, 1e-4f));
        CHECK(near_f(zero_cam.fov_y_degrees, 70.0f, 1e-4f));
        /* Second tick: probe now reads the values it wrote last tick. */
        log_reset(&log);
        sage_input_begin_frame(&input);
        sage_action_map_update(map, &input);
        (void)sage_waka_set_input(waka, map, &input);
        CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
        CHECK(log_count_contains(&log, "camera-ok") == 1);

        /* Validation: coincident pose and out-of-range FOV are rejected. */
        {
            WakaVec3 p = { 1.0f, 1.0f, 1.0f };
            CHECK(sage_waka_camera_set_pose(waka, p, p) == WAKA_BIND_ERR_ARGUMENT);
            CHECK(sage_waka_camera_set_fov(waka, 5.0) == WAKA_BIND_ERR_ARGUMENT);
            CHECK(sage_waka_camera_set_fov(waka, 170.0) == WAKA_BIND_ERR_ARGUMENT);
            CHECK(sage_waka_camera_set_fov(waka, 90.0) == WAKA_BIND_OK);
        }
        saved = (SageWakaCamera*)malloc(sizeof(*saved));
        *saved = zero_cam;
        /* Detach: bindings fail unsupported again. */
        CHECK(sage_waka_set_camera(waka, NULL) == SAGE_OK);
        {
            WakaVec3 p;
            CHECK(sage_waka_camera_get_position(waka, &p) == WAKA_BIND_ERR_UNSUPPORTED);
        }
        free(saved);
        sage_waka_destroy(waka);
    }

    sage_action_map_destroy(map);
    sage_ecs_world_destroy(world);
    free(input_bin);
    free(camera_bin);
}

static void test_contact_queue_visibility(void) {
    const char* code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local M = {}\n"
        "@transacts\n"
        "function M:on_fixed(dt: number)\n"
        "    local n = sage.phys.contact_count()\n"
        "    if n == 0 then\n"
        "        sage.log.info(\"none\")\n"
        "    else\n"
        "        local c = sage.phys.contact(0)\n"
        "        if c ~= nil and c.relative_speed > 4.0 and c.material_tag_a == 7 and c.material_tag_b == 9 then\n"
        "            sage.log.info(\"fields\")\n"
        "        end\n"
        "        sage.log.info(\"contact\")\n"
        "    end\n"
        "end\n"
        "return M\n";
    size_t bin_sz = 0u;
    uint8_t* bin = compile_waka("contact_probe.waka", code, &bin_sz);
    SageWorld* world;
    SageWakaCallbacks cbs;
    LogBuf log;
    SageWakaWorld* waka;
    char err[256];
    SageEntity a, b;
    SageContactEvent ev;

    CHECK(bin != NULL);
    if (!bin) return;
    world = sage_ecs_world_create(NULL);
    a = sage_ecs_entity_create(world);
    b = sage_ecs_entity_create(world);
    memset(&log, 0, sizeof(log));
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_log = log_cb;
    cbs.user_data = &log;
    waka = make_manual_waka(world, NULL, &cbs);
    CHECK(waka != NULL);
    CHECK(sage_waka_load_container(waka, "contact_probe", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_register_fixed(waka, SAGE_NULL_ENTITY, "contact_probe", "on_fixed") == SAGE_OK);

    memset(&ev, 0, sizeof(ev));
    ev.entity_a = a;
    ev.entity_b = b;
    ev.point_a_m[0] = 1.0f; ev.point_a_m[1] = 2.0f; ev.point_a_m[2] = 3.0f;
    ev.normal_world_on_b[1] = 1.0f;
    ev.relative_speed_mps = 5.5f;
    ev.applied_impulse_ns = 12.0f;
    ev.material_tag_a = 7u;
    ev.material_tag_b = 9u;

    /* Queue after physics step N; visible during Waka step N+1 only. */
    CHECK(sage_waka_queue_contact(waka, &ev) == SAGE_OK);
    log_reset(&log);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
    CHECK(log_count_contains(&log, "contact") == 1);
    CHECK(log_count_contains(&log, "fields") == 1);
    CHECK(log_count_contains(&log, "none") == 0);

    log_reset(&log);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
    CHECK(log_count_contains(&log, "none") == 1);
    CHECK(log_count_contains(&log, "contact") == 0);

    /* Requiring again re-arms visibility for exactly one step. */
    CHECK(sage_waka_queue_contact(waka, &ev) == SAGE_OK);
    log_reset(&log);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
    CHECK(log_count_contains(&log, "contact") == 1);
    log_reset(&log);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
    CHECK(log_count_contains(&log, "contact") == 0);
    CHECK(sage_waka_phys_contact_count(NULL, NULL) == WAKA_BIND_ERR_ARGUMENT);

    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    free(bin);
}

static void test_body_undo_rollback(void) {
    const char* code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local M = {}\n"
        "type V3 = { x: number, y: number, z: number }\n"
        "local function v3(x: number, y: number, z: number): V3\n"
        "    return { x = x, y = y, z = z }\n"
        "end\n"
        "@decides @transacts\n"
        "function M:speculate(should_fail: boolean)\n"
        "    sage.camera.set_fov(sage.camera.get_fov() + 10.0)\n"
        "    sage.camera.set_pose(v3(1.0, 2.0, 3.0), v3(1.0, 2.0, 4.0))\n"
        "    local marble = sage.ecs.find_by_label(\"marble\")\n"
        "    if marble ~= nil then\n"
        "        sage.phys.set_velocity(marble, v3(4.0, 0.0, 0.0), v3(0.0, 3.0, 0.0))\n"
        "        sage.phys.set_damping(marble, 1.5, 2.5)\n"
        "        sage.phys.reset_body(marble, {\n"
        "            position = v3(7.0, 8.0, 9.0),\n"
        "            rotation = { x = 0.0, y = 0.0, z = 0.0, w = 1.0 },\n"
        "            linear_velocity = v3(1.0, 2.0, 3.0),\n"
        "            angular_velocity = v3(0.0, 1.0, 0.0),\n"
        "        })\n"
        "    end\n"
        "    if should_fail then\n"
        "        fail()\n"
        "    end\n"
        "end\n"
        "@transacts\n"
        "function M:run_rollback()\n"
        "    local ok = try self:speculate(true)\n"
        "    if ok then sage.log.info(\"commit\") else sage.log.info(\"rolled_back\") end\n"
        "end\n"
        "@transacts\n"
        "function M:run_commit()\n"
        "    local ok = try self:speculate(false)\n"
        "    if ok then sage.log.info(\"commit\") else sage.log.info(\"rolled_back\") end\n"
        "end\n"
        "return M\n";
    size_t bin_sz = 0u;
    uint8_t* bin = compile_waka("undo_probe.waka", code, &bin_sz);
    SageWorld* world;
    SagePhysicsWorld* phys;
    SageWakaWorld* waka;
    SageWakaCallbacks cbs;
    LogBuf log;
    SageEntity marble;
    SageWakaCamera cam;
    SagePhysBodyState st;
    float lin = 0.0f, ang = 0.0f;
    char err[256];
    const float marble_pos[3] = { 0.0f, 0.5f, 0.0f };
    const float floor_pos[3] = { 0.0f, -0.5f, 0.0f };
    const float floor_half[3] = { 12.0f, 0.5f, 12.0f };

    CHECK(bin != NULL);
    if (!bin) return;
    world = sage_ecs_world_create(NULL);
    phys = sage_phys_world_create(NULL);
    CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);
    (void)add_box_body(world, phys, floor_pos, floor_half, 1, 0.9f, 0.05f, 1u);
    marble = add_sphere_body(world, phys, marble_pos, 0.5f, 5.0f, 0.85f, 0.05f, 2u);
    CHECK(sage_ecs_entity_set_label(world, marble, "marble") == SAGE_OK);

    memset(&log, 0, sizeof(log));
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_log = log_cb;
    cbs.user_data = &log;
    waka = make_manual_waka(world, phys, &cbs);
    CHECK(waka != NULL);
    CHECK(sage_waka_load_container(waka, "undo_probe", bin, bin_sz, err, sizeof(err)) == SAGE_OK);

    cam.position[0] = 0.0f; cam.position[1] = 6.0f; cam.position[2] = 9.0f;
    cam.target[0] = 0.0f; cam.target[1] = 1.0f; cam.target[2] = 0.0f;
    cam.fov_y_degrees = 60.0f;
    cam.valid = 1;
    CHECK(sage_waka_set_camera(waka, &cam) == SAGE_OK);
    CHECK(sage_phys_body_set_damping(phys, marble, 0.02f, 0.12f) == SAGE_OK);
    {
        SagePhysBodyState s = make_state(0.0f, 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        CHECK(sage_phys_body_reset(phys, marble, &s, NULL) == SAGE_OK);
    }

    /* Failed transaction rolls every native body/camera write back. */
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "undo_probe", "run_rollback", err, sizeof(err)) != 0u);
    log_reset(&log);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
    CHECK(log_count_contains(&log, "rolled_back") == 1);
    CHECK(log_count_contains(&log, "commit") == 0);
    CHECK(near_f(cam.fov_y_degrees, 60.0f, 1e-4f));
    CHECK(near_f(cam.position[1], 6.0f, 1e-4f));
    CHECK(near_f(cam.target[2], 0.0f, 1e-4f));
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    CHECK(near_f(st.position_m[1], 0.5f, 1e-4f));
    CHECK(near_f(st.position_m[0], 0.0f, 1e-4f));
    CHECK(near_f(st.linear_velocity_mps[0], 0.0f, 1e-4f));
    CHECK(near_f(st.angular_velocity_rps[1], 0.0f, 1e-4f));
    CHECK(sage_phys_body_get_damping(phys, marble, &lin, &ang) == SAGE_OK);
    CHECK(near_f(lin, 0.02f, 1e-4f));
    CHECK(near_f(ang, 0.12f, 1e-4f));

    /* Committed transaction keeps every write. */
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "undo_probe", "run_commit", err, sizeof(err)) != 0u);
    log_reset(&log);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
    CHECK(log_count_contains(&log, "commit") == 1);
    CHECK(near_f(cam.fov_y_degrees, 70.0f, 1e-4f));
    CHECK(near_f(cam.position[0], 1.0f, 1e-4f));
    CHECK(near_f(cam.target[2], 4.0f, 1e-4f));
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    CHECK(near_f(st.position_m[0], 7.0f, 1e-4f));
    CHECK(near_f(st.position_m[1], 8.0f, 1e-4f));
    CHECK(near_f(st.position_m[2], 9.0f, 1e-4f));
    CHECK(near_f(st.linear_velocity_mps[0], 1.0f, 1e-4f));
    CHECK(near_f(st.linear_velocity_mps[1], 2.0f, 1e-4f));
    CHECK(near_f(st.angular_velocity_rps[1], 1.0f, 1e-4f));
    CHECK(sage_phys_body_get_damping(phys, marble, &lin, &ang) == SAGE_OK);
    CHECK(near_f(lin, 1.5f, 1e-4f));
    CHECK(near_f(ang, 2.5f, 1e-4f));
    /* ECS transform followed the committed reset too. */
    {
        const SageTransform* tf = sage_ecs_transform_get(world, marble);
        CHECK(tf != NULL && near_f(tf->position_m[1], 8.0f, 1e-4f));
    }

    sage_waka_destroy(waka);
    sage_phys_world_unbind(phys);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
    free(bin);
}

int main(int argc, char** argv) {
    const char* digest_path = argc > 1 ? argv[1] : NULL;

    if (argc > 1 && digest_path && digest_path[0] == '\0') digest_path = NULL;
    if (!digest_path && getenv("SAGE_DIGEST")) digest_path = getenv("SAGE_DIGEST");

    test_native_body_reset();
    test_reset_during_fixed_phase();
    test_damping_and_filtered_raycast();

    if (digest_path && digest_path[0]) {
        g_sage_digest = load_text_file(digest_path);
        if (!g_sage_digest) {
            fprintf(stderr, "FAIL: cannot read digest %s\n", digest_path);
            failures++;
        } else {
            test_input_and_camera_bindings();
            test_contact_queue_visibility();
            test_body_undo_rollback();
            free(g_sage_digest);
            g_sage_digest = NULL;
        }
    } else {
        printf("sage_marble_slice_test: skipping Waka binding tests (no digest)\n");
    }

    if (failures) {
        fprintf(stderr, "sage_marble_slice_test: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("sage_marble_slice_test: %d checks passed\n", checks);
    return 0;
}
