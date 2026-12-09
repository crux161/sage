/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S5 exit test: play-in-editor lifecycle & deterministic timeline scrubbing.
 * Runs 300 ticks of physics + script + sequencer, rewinds to tick 120 via
 * SageReplayLog, inspects bit-identical state, resumes to tick 300 and matches
 * the original tick-300 snapshot. Also covers subsystem snapshot hooks,
 * app play/pause/single-step, audio mute and authoring hot-reload hooks.
 * Headless; runs against both Jolt and Bullet3 builds.
 */
#include "sage/sage_replay.h"
#include "sage/sage_asset.h"
#include "sage/sage_radio.h"
#include "sage/sage_render3d.h"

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
 * 300-tick replay harness (physics + script + sequencer)
 * =========================================================================*/
typedef struct Harness {
    SageSimState sim;
    SageEntity ball;
    SageEntity ground;
} Harness;

static const char* kScriptSource =
    "let ticks = 0;\n"
    "let cues = 0;\n"
    "fn ticker() {\n"
    "  while (1) {\n"
    "    ticks = ticks + 1;\n"
    "    wait(0.02);\n"
    "  }\n"
    "}\n"
    "fn cue_listener() {\n"
    "  while (1) {\n"
    "    wait_event(\"seq_cue\");\n"
    "    cues = cues + 1;\n"
    "  }\n"
    "}\n";

static void sys_script(SageWorld* world, const SageSystemContext* ctx, void* ud) {
    Harness* h = (Harness*)ud;
    (void)world;
    sage_script_tick(h->sim.script, ctx->delta_seconds);
}

static void sys_seq(SageWorld* world, const SageSystemContext* ctx, void* ud) {
    Harness* h = (Harness*)ud;
    (void)world;
    sage_seq_update(h->sim.seq, ctx->delta_seconds, NULL, h->sim.script);
}

static void sys_input(SageWorld* world, const SageSystemContext* ctx, void* ud) {
    Harness* h = (Harness*)ud;
    const SageInput* in = sage_sim_input(&h->sim);
    float impulse[3];
    (void)world; (void)ctx;
    impulse[0] = in->gamepad_axes[SAGE_GAMEPAD_AXIS_LEFT_X] * 0.25f;
    impulse[1] = 0.0f;
    impulse[2] = in->gamepad_axes[SAGE_GAMEPAD_AXIS_LEFT_Y] * 0.25f;
    sage_phys_body_apply_impulse(h->sim.physics, h->ball, impulse);
    if (in->gamepad_pressed[SAGE_GAMEPAD_SOUTH]) {
        float up[3] = { 0.0f, 1.5f, 0.0f };
        sage_phys_body_apply_impulse(h->sim.physics, h->ball, up);
    }
}

static void harness_init(Harness* h) {
    SageWorldConfig wcfg = sage_ecs_config_default();
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SageScriptConfig scfg = sage_script_config_default();
    SageTransform t;
    SagePhysicsBody b;

    memset(h, 0, sizeof(*h));
    wcfg.max_entities = 32u;
    h->sim.world = sage_ecs_world_create(&wcfg);
    h->sim.physics = sage_phys_world_create(&pcfg);
    CHECK(h->sim.world && h->sim.physics);
    CHECK(sage_phys_world_bind(h->sim.physics, h->sim.world) == SAGE_OK);
    h->sim.script = sage_script_vm_create(&scfg, NULL);
    h->sim.seq = sage_seq_create(NULL);
    h->sim.sky = NULL;
    CHECK(h->sim.script && h->sim.seq);

    /* Static ground. */
    h->ground = sage_ecs_entity_create(h->sim.world);
    sage_transform_identity(&t);
    t.position_m[1] = -1.0f;
    CHECK(sage_ecs_transform_set(h->sim.world, h->ground, &t) == SAGE_OK);
    memset(&b, 0, sizeof(b));
    b.shape = SAGE_PHYSICS_SHAPE_BOX;
    b.flags = SAGE_PHYSICS_BODY_STATIC;
    b.dimensions_m[0] = 20.0f; b.dimensions_m[1] = 0.5f; b.dimensions_m[2] = 20.0f;
    b.friction = 0.6f;
    CHECK(sage_ecs_physics_body_set(h->sim.world, h->ground, &b) == SAGE_OK);
    CHECK(sage_phys_body_add(h->sim.physics, h->ground) == SAGE_OK);

    /* Dynamic ball. */
    h->ball = sage_ecs_entity_create(h->sim.world);
    sage_transform_identity(&t);
    t.position_m[1] = 6.0f;
    CHECK(sage_ecs_transform_set(h->sim.world, h->ball, &t) == SAGE_OK);
    memset(&b, 0, sizeof(b));
    b.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    b.dimensions_m[0] = 0.5f;
    b.mass_kg = 2.0f;
    b.friction = 0.4f;
    b.restitution = 0.3f;
    CHECK(sage_ecs_physics_body_set(h->sim.world, h->ball, &b) == SAGE_OK);
    CHECK(sage_phys_body_add(h->sim.physics, h->ball) == SAGE_OK);

    /* Script VM with two cooperative fibers. */
    CHECK(sage_script_load_source(h->sim.script, "replay", kScriptSource) == SAGE_OK);
    CHECK(sage_script_spawn_fiber(h->sim.script, "ticker") != 0u);
    CHECK(sage_script_spawn_fiber(h->sim.script, "cue_listener") != 0u);

    /* Sequencer: two script cues crossed during the 5 s run. */
    sage_seq_set_duration(h->sim.seq, 6.0f, 0);
    CHECK(sage_seq_add_cue(h->sim.seq, 1.0f, SAGE_SEQ_CUE_SCRIPT, "seq_cue", 0.0f) == SAGE_OK);
    CHECK(sage_seq_add_cue(h->sim.seq, 2.5f, SAGE_SEQ_CUE_SCRIPT, "seq_cue", 0.0f) == SAGE_OK);
    sage_seq_play(h->sim.seq);

    /* Deterministic system order: physics (bound) -> input -> script -> seq. */
    CHECK(sage_ecs_system_register(h->sim.world, SAGE_PHASE_FIXED_UPDATE, sys_input, h) == SAGE_OK);
    CHECK(sage_ecs_system_register(h->sim.world, SAGE_PHASE_FIXED_UPDATE, sys_script, h) == SAGE_OK);
    CHECK(sage_ecs_system_register(h->sim.world, SAGE_PHASE_FIXED_UPDATE, sys_seq, h) == SAGE_OK);
}

static void harness_destroy(Harness* h) {
    if (h->sim.seq) sage_seq_destroy(h->sim.seq);
    if (h->sim.script) sage_script_vm_destroy(h->sim.script);
    if (h->sim.physics) sage_phys_world_destroy(h->sim.physics);
    if (h->sim.world) sage_ecs_world_destroy(h->sim.world);
}

static void make_input(SageInput* in, uint64_t tick) {
    memset(in, 0, sizeof(*in));
    in->gamepad_connected = 1u;
    in->gamepad_axes[SAGE_GAMEPAD_AXIS_LEFT_X] = sinf((float)tick * 0.13f) * 0.8f;
    in->gamepad_axes[SAGE_GAMEPAD_AXIS_LEFT_Y] = cosf((float)tick * 0.07f) * 0.6f;
    if (tick % 37u == 0u) in->gamepad_pressed[SAGE_GAMEPAD_SOUTH] = 1u;
}

static void diag_compare(const SageSimState* sim, const uint8_t* orig, size_t orig_sz) {
    uint32_t sizes[5];
    size_t off = 16u;
    const uint8_t* sub[5];
    uint8_t* fresh = NULL;
    size_t fresh_sz = 0u;
    int k;
    if (orig_sz < 36u) return;
    memcpy(sizes, orig + off, 20u); off += 20u;
    for (k = 0; k < 5; ++k) { sub[k] = orig + off; off += sizes[k]; }
    sage_ecs_world_snapshot(sim->world, NULL, &fresh, &fresh_sz);
    fprintf(stderr, "DIAG ecs: orig=%u new=%zu match=%d\n", sizes[0], fresh_sz,
            fresh_sz == sizes[0] && memcmp(fresh, sub[0], fresh_sz) == 0);
    if (fresh_sz == sizes[0] && memcmp(fresh, sub[0], fresh_sz) != 0) {
        size_t d = 0u;
        while (d < fresh_sz && fresh[d] == sub[0][d]) d++;
        fprintf(stderr, "DIAG ecs first diff at byte %zu (orig %02x new %02x)\n",
                d, sub[0][d], fresh[d]);
    }
    sage_free(NULL, fresh);
    sage_phys_snapshot(sim->physics, NULL, &fresh, &fresh_sz);
    fprintf(stderr, "DIAG phys: orig=%u new=%zu match=%d\n", sizes[1], fresh_sz,
            fresh_sz == sizes[1] && memcmp(fresh, sub[1], fresh_sz) == 0);
    if (fresh_sz == sizes[1] && memcmp(fresh, sub[1], fresh_sz) != 0) {
        size_t d = 0u;
        int ndiff = 0;
        while (d < fresh_sz) {
            if (fresh[d] != sub[1][d]) {
                size_t base = d & ~(size_t)3u;
                if (ndiff < 6) {
                    float fo, fn;
                    memcpy(&fo, sub[1] + base, 4u);
                    memcpy(&fn, fresh + base, 4u);
                    fprintf(stderr, "DIAG phys diff at %zu: orig=%.9g new=%.9g\n", base, fo, fn);
                }
                ndiff++;
                d = base + 4u;
            } else {
                d++;
            }
        }
        fprintf(stderr, "DIAG phys total differing words: %d\n", ndiff);
    }
    sage_free(NULL, fresh);
    sage_script_snapshot(sim->script, NULL, &fresh, &fresh_sz);
    fprintf(stderr, "DIAG script: orig=%u new=%zu match=%d\n", sizes[2], fresh_sz,
            fresh_sz == sizes[2] && memcmp(fresh, sub[2], fresh_sz) == 0);
    if (fresh_sz == sizes[2] && memcmp(fresh, sub[2], fresh_sz) != 0) {
        size_t d = 0u;
        while (d < fresh_sz && fresh[d] == sub[2][d]) d++;
        fprintf(stderr, "DIAG script first diff at byte %zu (orig %02x new %02x)\n",
                d, sub[2][d], fresh[d]);
    }
    sage_free(NULL, fresh);
}

static void test_replay_300_ticks(void) {
    Harness h;
    SageReplayOps ops;
    SageReplayLog* log;
    SageInput inputs[300];
    uint8_t* snap120 = NULL;
    uint8_t* snap121 = NULL;
    uint8_t* snap300 = NULL;
    uint8_t* snap_check = NULL;
    size_t sz120 = 0u, sz121 = 0u, sz300 = 0u, sz_check = 0u;
    uint64_t pose120 = 0u, pose300 = 0u;
    double ticks120 = 0.0, cues120 = 0.0, val = 0.0;
    uint64_t tick;

    harness_init(&h);
    ops = sage_replay_ops_sim(&h.sim);
    log = sage_replay_log_create(&ops, 30u, 400u, NULL);
    CHECK(log != NULL);

    for (tick = 0u; tick < 300u; ++tick) {
        make_input(&inputs[tick], tick);
        CHECK(sage_replay_log_record(log, tick, &inputs[tick]) == SAGE_OK);
        if (tick == 120u) {
            CHECK(sage_sim_snapshot(&h.sim, NULL, &snap120, &sz120) == SAGE_OK);
            pose120 = sage_phys_world_pose_hash64(h.sim.physics);
            CHECK(sage_script_get_global_num(h.sim.script, "ticks", &ticks120) == SAGE_OK);
            CHECK(sage_script_get_global_num(h.sim.script, "cues", &cues120) == SAGE_OK);
        }
        CHECK(ops.step(ops.user, &inputs[tick]) == SAGE_OK);
        if (tick == 120u)
            CHECK(sage_sim_snapshot(&h.sim, NULL, &snap121, &sz121) == SAGE_OK);
    }
    CHECK(sage_sim_snapshot(&h.sim, NULL, &snap300, &sz300) == SAGE_OK);
    pose300 = sage_phys_world_pose_hash64(h.sim.physics);
    CHECK(sage_ecs_simulation_tick(h.sim.world) == 300u);
    CHECK(sage_script_get_global_num(h.sim.script, "ticks", &val) == SAGE_OK && val > 100.0);
    CHECK(sage_script_get_global_num(h.sim.script, "cues", &val) == SAGE_OK && val == 2.0);
    CHECK(sage_seq_time(h.sim.seq) > 4.9f);
    CHECK(cues120 == 1.0);
    CHECK(sage_replay_log_keyframe_count(log) == 10u);

    /* Rewind to tick 120: bit-identical state. */
    CHECK(sage_replay_log_scrub(log, 120u) == SAGE_OK);
    CHECK(sage_ecs_simulation_tick(h.sim.world) == 120u);
    CHECK(sage_sim_snapshot(&h.sim, NULL, &snap_check, &sz_check) == SAGE_OK);
    CHECK(sz_check == sz120);
    if (!(sz_check == sz120 && memcmp(snap_check, snap120, sz120) == 0)) {
        fprintf(stderr, "DIAG rewind-120 mismatch:\n");
        diag_compare(&h.sim, snap120, sz120);
    }
    CHECK(sz_check == sz120 && memcmp(snap_check, snap120, sz120) == 0);
    CHECK(sage_phys_world_pose_hash64(h.sim.physics) == pose120);
    CHECK(sage_script_get_global_num(h.sim.script, "ticks", &val) == SAGE_OK && val == ticks120);
    CHECK(sage_script_get_global_num(h.sim.script, "cues", &val) == SAGE_OK && val == cues120);
    CHECK(fabsf(sage_seq_time(h.sim.seq) - 2.0f) < 1e-4f);
    sage_free(NULL, snap_check);
    snap_check = NULL;

    /* Single re-step must match the original tick-121 state exactly. */
    CHECK(sage_replay_log_record(log, 120u, &inputs[120]) == SAGE_OK);
    CHECK(ops.step(ops.user, &inputs[120]) == SAGE_OK);
    CHECK(sage_sim_snapshot(&h.sim, NULL, &snap_check, &sz_check) == SAGE_OK);
    if (!(sz_check == sz121 && memcmp(snap_check, snap121, sz121) == 0)) {
        fprintf(stderr, "DIAG single-step-121 mismatch:\n");
        diag_compare(&h.sim, snap121, sz121);
    }
    CHECK(sz_check == sz121 && memcmp(snap_check, snap121, sz121) == 0);
    sage_free(NULL, snap_check);
    snap_check = NULL;

    /* Resume to tick 300: matches the original tick-300 snapshot exactly. */
    for (tick = 121u; tick < 300u; ++tick) {
        CHECK(sage_replay_log_record(log, tick, &inputs[tick]) == SAGE_OK);
        CHECK(ops.step(ops.user, &inputs[tick]) == SAGE_OK);
    }
    CHECK(sage_sim_snapshot(&h.sim, NULL, &snap_check, &sz_check) == SAGE_OK);
    CHECK(sz_check == sz300);
    if (!(sz_check == sz300 && memcmp(snap_check, snap300, sz300) == 0)) {
        fprintf(stderr, "DIAG resume-300 mismatch:\n");
        diag_compare(&h.sim, snap300, sz300);
    }
    CHECK(sz_check == sz300 && memcmp(snap_check, snap300, sz300) == 0);
    CHECK(sage_phys_world_pose_hash64(h.sim.physics) == pose300);
    CHECK(sage_ecs_simulation_tick(h.sim.world) == 300u);

    /* Scrub targets without a retained keyframe are rejected cleanly. */
    CHECK(sage_replay_log_scrub(log, 301u) == SAGE_ERR_ARGUMENT);

    sage_free(NULL, snap120);
    sage_free(NULL, snap121);
    sage_free(NULL, snap300);
    sage_free(NULL, snap_check);
    sage_replay_log_destroy(log);
    harness_destroy(&h);
    printf("sage_replay_test: 300-tick replay rewind/resume bit-identical (%s)\n",
           sage_phys_backend_name());
}

/* =========================================================================
 * Subsystem snapshot hooks
 * =========================================================================*/
static void test_ecs_snapshot(void) {
    SageWorldConfig cfg = sage_ecs_config_default();
    SageWorld* w;
    SageEntity a, b;
    SageTransform t;
    uint8_t* snap = NULL;
    uint8_t* snap2 = NULL;
    size_t sz = 0u, sz2 = 0u;

    cfg.max_entities = 16u;
    w = sage_ecs_world_create(&cfg);
    a = sage_ecs_entity_create(w);
    b = sage_ecs_entity_create_with_guid(w, sage_guid_from_name("snapshot/b", 5u));
    sage_transform_identity(&t);
    t.position_m[0] = 3.0f;
    CHECK(sage_ecs_transform_set(w, a, &t) == SAGE_OK);
    CHECK(sage_ecs_set_parent(w, b, a) == SAGE_OK);
    CHECK(sage_ecs_entity_set_label(w, b, "labelled") == SAGE_OK);
    CHECK(sage_ecs_entity_add_tag(w, b, "taggy") == SAGE_OK);
    CHECK(sage_ecs_advance(w, 0.05f) == SAGE_OK);

    CHECK(sage_ecs_world_snapshot(w, NULL, &snap, &sz) == SAGE_OK);

    /* Mutate, then restore. */
    CHECK(sage_ecs_entity_destroy(w, a) == SAGE_OK);
    CHECK(sage_ecs_advance(w, 0.1f) == SAGE_OK);
    CHECK(sage_ecs_entity_create(w) != SAGE_NULL_ENTITY);
    CHECK(sage_ecs_world_restore(w, snap, sz) == SAGE_OK);
    CHECK(sage_ecs_entity_count(w) == 2u);
    CHECK(sage_ecs_entity_find_by_guid(w, sage_guid_from_name("snapshot/b", 5u)) == b);
    CHECK(sage_ecs_transform_get(w, a) != NULL);
    CHECK(sage_ecs_transform_get(w, a)->position_m[0] == 3.0f);
    CHECK(strcmp(sage_ecs_entity_label(w, b), "labelled") == 0);
    CHECK(sage_ecs_entity_has_tag(w, b, "taggy"));
    CHECK(sage_ecs_hierarchy_get(w, b)->parent == a);
    CHECK(sage_ecs_simulation_tick(w) == 3u);

    /* Restored state re-snapshots byte-identically (fixed point). */
    CHECK(sage_ecs_world_snapshot(w, NULL, &snap2, &sz2) == SAGE_OK);
    CHECK(sz2 == sz && memcmp(snap2, snap, sz) == 0);

    /* Capacity mismatch rejected. */
    {
        SageWorldConfig big = sage_ecs_config_default();
        SageWorld* w2;
        big.max_entities = 64u;
        w2 = sage_ecs_world_create(&big);
        CHECK(sage_ecs_world_restore(w2, snap, sz) == SAGE_ERR_ARGUMENT);
        sage_ecs_world_destroy(w2);
    }
    sage_free(NULL, snap);
    sage_free(NULL, snap2);
    sage_ecs_world_destroy(w);
}

static void test_script_seq_sky_snapshots(void) {
    SageScriptConfig scfg = sage_script_config_default();
    SageScriptVm* vm = sage_script_vm_create(&scfg, NULL);
    SageSequencer* seq = sage_seq_create(NULL);
    SageSkyConfig skycfg = sage_sky_config_default();
    SageSky* sky = sage_sky_create(&skycfg, NULL);
    uint8_t* snap = NULL;
    size_t sz = 0u;
    double val = 0.0;

    CHECK(vm && seq && sky);
    CHECK(sage_script_load_source(vm, "snap", kScriptSource) == SAGE_OK);
    CHECK(sage_script_spawn_fiber(vm, "ticker") != 0u);
    sage_script_tick(vm, 0.02f);
    sage_script_tick(vm, 0.02f);
    CHECK(sage_script_get_global_num(vm, "ticks", &val) == SAGE_OK && val == 2.0);
    CHECK(sage_script_snapshot(vm, NULL, &snap, &sz) == SAGE_OK);
    sage_script_tick(vm, 0.02f);
    sage_script_tick(vm, 0.02f);
    CHECK(sage_script_get_global_num(vm, "ticks", &val) == SAGE_OK && val == 4.0);
    CHECK(sage_script_restore(vm, snap, sz) == SAGE_OK);
    CHECK(sage_script_get_global_num(vm, "ticks", &val) == SAGE_OK && val == 2.0);
    sage_free(NULL, snap);

    sage_seq_set_duration(seq, 4.0f, 0);
    CHECK(sage_seq_add_cue(seq, 0.5f, SAGE_SEQ_CUE_SCRIPT, "x", 0.0f) == SAGE_OK);
    sage_seq_play(seq);
    sage_seq_update(seq, 1.0f, NULL, NULL);
    CHECK(sage_seq_snapshot(seq, NULL, &snap, &sz) == SAGE_OK);
    sage_seq_update(seq, 1.0f, NULL, NULL);
    CHECK(fabsf(sage_seq_time(seq) - 2.0f) < 1e-4f);
    CHECK(sage_seq_restore(seq, snap, sz) == SAGE_OK);
    CHECK(fabsf(sage_seq_time(seq) - 1.0f) < 1e-4f);
    sage_free(NULL, snap);

    sage_sky_set_time_scale(sky, 0.4f);
    sage_sky_update(sky, 1.0f);
    CHECK(sage_sky_snapshot(sky, NULL, &snap, &sz) == SAGE_OK);
    {
        float hour = sage_sky_time_of_day(sky);
        sage_sky_update(sky, 2.0f);
        CHECK(sage_sky_time_of_day(sky) != hour);
        CHECK(sage_sky_restore(sky, snap, sz) == SAGE_OK);
        CHECK(sage_sky_time_of_day(sky) == hour);
    }
    sage_free(NULL, snap);

    sage_sky_destroy(sky);
    sage_seq_destroy(seq);
    sage_script_vm_destroy(vm);
}

/* =========================================================================
 * App play / pause / single-step + audio mute
 * =========================================================================*/
static void flat_shader(float out_rgba[4], float fx, float fy, float rx, float ry,
                        float time, const SageRenderScene* scene, const void* ud) {
    (void)fx; (void)fy; (void)rx; (void)ry; (void)time; (void)scene; (void)ud;
    out_rgba[0] = 0.2f; out_rgba[1] = 0.4f; out_rgba[2] = 0.6f; out_rgba[3] = 1.0f;
}

static void test_app_pause_step(void) {
    SageHeadlessConfig hcfg;
    SageAppConfig acfg;
    SagePlatform* platform;
    SageApp* app;
    uint64_t tick_before;
    int running = 0;

    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.width_px = 64;
    hcfg.height_px = 64;
    platform = sage_platform_headless_create(&hcfg, NULL);
    CHECK(platform != NULL);
    acfg = sage_app_config_default();
    acfg.width = 64;
    acfg.height = 64;
    acfg.enable_audio = 0;
    acfg.enable_physics = 0;
    acfg.enable_gpu = 0;
    acfg.enable_default_hotkeys = 0;
    app = sage_app_create(platform, &acfg, NULL);
    CHECK(app != NULL);
    CHECK(sage_renderer_set_shader(sage_app_renderer(app), flat_shader, NULL) == SAGE_OK);

    /* Running: ticks advance (frame 1 establishes the wall-clock baseline). */
    CHECK(sage_app_step(app, NULL, NULL, &running) == SAGE_OK);
    CHECK(sage_app_step(app, NULL, NULL, &running) == SAGE_OK);
    CHECK(sage_ecs_simulation_tick(sage_app_world(app)) > 0u);

    /* Paused: frames render but simulation_tick freezes. */
    sage_app_set_paused(app, 1);
    CHECK(sage_app_is_paused(app) == 1);
    tick_before = sage_ecs_simulation_tick(sage_app_world(app));
    CHECK(sage_app_step(app, NULL, NULL, &running) == SAGE_OK);
    CHECK(sage_app_step(app, NULL, NULL, &running) == SAGE_OK);
    CHECK(sage_ecs_simulation_tick(sage_app_world(app)) == tick_before);

    /* Single-step: exactly one fixed tick per request. */
    sage_app_single_step(app);
    CHECK(sage_app_step(app, NULL, NULL, &running) == SAGE_OK);
    CHECK(sage_ecs_simulation_tick(sage_app_world(app)) == tick_before + 1u);
    CHECK(sage_app_step(app, NULL, NULL, &running) == SAGE_OK);
    CHECK(sage_ecs_simulation_tick(sage_app_world(app)) == tick_before + 1u);

    /* Unpause resumes wall-clock ticking. */
    sage_app_set_paused(app, 0);
    CHECK(sage_app_step(app, NULL, NULL, &running) == SAGE_OK);
    CHECK(sage_ecs_simulation_tick(sage_app_world(app)) > tick_before + 1u);

    sage_app_destroy(app);
}

static void test_audio_mute(void) {
    SageAudioConfig cfg = sage_audio_config_default();
    SageAudioMixer* mixer = sage_audio_mixer_create(&cfg);
    float buf[64];
    uint32_t i;
    int nonzero = 0;

    CHECK(mixer != NULL);
    CHECK(sage_audio_is_muted(mixer) == 0);
    sage_audio_set_muted(mixer, 1);
    CHECK(sage_audio_is_muted(mixer) == 1);
    memset(buf, 0x7F, sizeof(buf));
    CHECK(sage_audio_mix(mixer, buf, 32u) == SAGE_OK);
    for (i = 0u; i < 64u; ++i) if (buf[i] != 0.0f) nonzero = 1;
    CHECK(nonzero == 0);
    sage_audio_set_muted(mixer, 0);
    sage_audio_mixer_destroy(mixer);
}

/* =========================================================================
 * Authoring hot-reload hooks
 * =========================================================================*/
static size_t build_blob_pack(uint8_t* out, size_t cap,
                              const char* vpath, const void* payload, size_t payload_sz);

typedef struct ReloadCapture {
    uint32_t calls;
    SageAssetHandle last_handle;
    SageAssetType last_type;
} ReloadCapture;

static void reload_cb(SageAssetManager* mgr, SageAssetHandle handle,
                      SageAssetType type, void* ud) {
    ReloadCapture* cap = (ReloadCapture*)ud;
    (void)mgr;
    cap->calls++;
    cap->last_handle = handle;
    cap->last_type = type;
}

static void test_hot_reload_hooks(void) {
    /* Material library upsert preserves IDs across reloads. */
    SageMaterialLib* lib = sage_material_lib_create(NULL, NULL);
    SageMaterialDesc desc = sage_material_desc_default();
    SageMaterialHandle h1 = SAGE_MATERIAL_INVALID_HANDLE;
    SageMaterialHandle h2 = SAGE_MATERIAL_INVALID_HANDLE;
    const SageMaterialDesc* got;

    CHECK(lib != NULL);
    strcpy(desc.name, "hero_paint");
    desc.roughness = 0.4f;
    CHECK(sage_material_lib_upsert(lib, &desc, &h1) == SAGE_OK);
    desc.roughness = 0.9f;
    CHECK(sage_material_lib_upsert(lib, &desc, &h2) == SAGE_OK);
    CHECK(h1 == h2);
    got = sage_material_lib_get(lib, h1);
    CHECK(got && fabsf(got->roughness - 0.9f) < 1e-4f);
    sage_material_lib_destroy(lib);

    /* Render3D texture update preserves the handle (Ink backend, headless). */
    {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        SageGpuDevice* gpu;
        SageRender3DConfig rcfg = sage_r3d_config_default();
        SageRender3D* r3d;
        SageTexture3D tex = 0u;
        uint8_t pixels[4 * 4 * 4];
        uint8_t pixels2[8 * 8 * 4];

        gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        gcfg.surface_width = 64;
        gcfg.surface_height = 64;
        gpu = sage_gpu_device_create(&gcfg);
        CHECK(gpu != NULL);
        r3d = sage_r3d_create(gpu, &rcfg, NULL, NULL);
        CHECK(r3d != NULL);
        memset(pixels, 0x80, sizeof(pixels));
        CHECK(sage_r3d_texture_create_rgba8(r3d, 4u, 4u, pixels, &tex) == SAGE_OK);
        CHECK(sage_r3d_texture_update_rgba8(r3d, tex, 4u, 4u, pixels) == SAGE_OK);
        memset(pixels2, 0xFF, sizeof(pixels2));
        CHECK(sage_r3d_texture_update_rgba8(r3d, tex, 8u, 8u, pixels2) == SAGE_OK);
        CHECK(sage_r3d_texture_update_rgba8(r3d, tex + 100u, 4u, 4u, pixels) == SAGE_ERR_NOT_FOUND);
        sage_r3d_destroy(r3d);
        sage_gpu_device_destroy(gpu);
    }

    /* Asset reload callback fires on hot-VFS content change. */
    {
        uint8_t pack[4096];
        size_t pack_sz;
        SageVfs* vfs;
        SageVfs* hot;
        SageAssetManagerConfig mcfg = sage_asset_manager_config_default();
        SageAssetManager* mgr;
        SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
        ReloadCapture cap;
        const char* v1 = "SAGEBLOB_v1_content";
        const char* v2 = "SAGEBLOB_v2_content_longer";

        memset(&cap, 0, sizeof(cap));
        pack_sz = build_blob_pack(pack, sizeof(pack), "data/config", v1, strlen(v1));
        CHECK(pack_sz > 0u);
        vfs = sage_vfs_memory_create(NULL);
        hot = sage_vfs_memory_create(NULL);
        CHECK(vfs && hot);
        CHECK(sage_vfs_memory_mount(vfs, "base.sagepack", pack, pack_sz) == SAGE_OK);
        mgr = sage_asset_manager_create(&mcfg, NULL);
        CHECK(mgr != NULL);
        CHECK(sage_asset_mount_pack(mgr, vfs, "base.sagepack") == SAGE_OK);
        sage_asset_set_hot_reload_vfs(mgr, hot);
        sage_asset_set_reload_callback(mgr, reload_cb, &cap);
        CHECK(sage_asset_load(mgr, "data/config", SAGE_ASSET_BLOB, &h) == SAGE_OK);
        CHECK(cap.calls == 0u);

        CHECK(sage_vfs_memory_mount(hot, "data/config", v2, strlen(v2)) == SAGE_OK);
        CHECK(sage_asset_check_hot_reload(mgr) == 1u);
        CHECK(cap.calls == 1u);
        CHECK(cap.last_handle == h);
        CHECK(cap.last_type == SAGE_ASSET_BLOB);
        CHECK(sage_asset_reload_generation(mgr, h) == 1u);
        /* No further change -> no callback. */
        CHECK(sage_asset_check_hot_reload(mgr) == 0u);
        CHECK(cap.calls == 1u);

        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(hot);
        sage_vfs_destroy(vfs);
    }
}

/* Minimal SAGEPAK2 with one raw blob entry (mirrors sage_schema_test helper). */
static size_t build_blob_pack(uint8_t* out, size_t cap,
                              const char* vpath, const void* payload, size_t payload_sz) {
    SagePack2Header hdr;
    uint64_t phash = sage_xxh64_str(vpath);
    SagePack2Entry e;
    SagePack2Chunk ch;
    size_t toc_bytes = sizeof(uint64_t) + sizeof(SagePack2Entry) + sizeof(SagePack2Chunk);
    size_t data_off = (sizeof(hdr) + toc_bytes + 15u) & ~(size_t)15u;
    size_t total = data_off + payload_sz;
    if (total > cap) return 0u;
    memset(out, 0, total);
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SAGE_PACK2_MAGIC, 8u);
    hdr.version = SAGE_PACK2_VERSION;
    hdr.toc_offset = (uint32_t)sizeof(hdr);
    hdr.toc_bytes = (uint32_t)toc_bytes;
    hdr.entry_count = 1u;
    hdr.chunk_count = 1u;
    hdr.page_alignment = SAGE_PACK2_PAGE_ALIGN;
    hdr.total_size = (uint64_t)total;
    memset(&e, 0, sizeof(e));
    e.asset_type = SAGE_ASSET_BLOB;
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
    return total;
}

int main(void) {
    test_ecs_snapshot();
    test_script_seq_sky_snapshots();
    test_replay_300_ticks();
    test_app_pause_step();
    test_audio_mute();
    test_hot_reload_hooks();
    if (failures == 0) {
        printf("sage_replay_test: all checks passed\n");
        return 0;
    }
    fprintf(stderr, "sage_replay_test: %d check(s) failed\n", failures);
    return 1;
}
