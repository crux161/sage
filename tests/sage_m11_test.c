/*
 * SAGE M11 Gameplay Scripting, UI & Cinematics unit/integration test (sage_m11_test).
 * Pure C99, KUMO/relibc + desktop safe.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "sage/sage_build_info.h"
#include "sage/sage_script.h"
#include "sage/sage_seq.h"
#include "sage/sage_sky.h"
#include "sage/sage_ui.h"

#define TEST_ASSERT(cond, msg)                                                 \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
            return 1;                                                          \
        }                                                                      \
    } while (0)

typedef struct NativeLog {
    int calls;
    double last_val;
    char last_obj[64];
} NativeLog;

static SageScriptValue native_set_obj(SageScriptVm* vm, uint32_t argc,
                                      const SageScriptValue* argv, void* ud) {
    (void)vm;
    NativeLog* log = (NativeLog*)ud;
    log->calls++;
    if (argc >= 1u && argv[0].type == SAGE_SCRIPT_VAL_STRING) {
        strncpy(log->last_obj, argv[0].str, sizeof(log->last_obj) - 1u);
        log->last_obj[sizeof(log->last_obj) - 1u] = '\0';
    }
    if (argc >= 2u && argv[1].type == SAGE_SCRIPT_VAL_NUMBER) {
        log->last_val = argv[1].number;
    }
    return sage_script_num((double)log->calls);
}

static int test_script_vm_fibers_hash_and_hot_reload(void) {
    SageScriptConfig cfg = sage_script_config_default();
    SageScriptVm* vm = sage_script_vm_create(&cfg, NULL);
    TEST_ASSERT(vm != NULL, "script VM created");

    NativeLog nlog;
    memset(&nlog, 0, sizeof(nlog));
    TEST_ASSERT(sage_script_register_native(vm, "set_objective", native_set_obj, &nlog) == SAGE_OK,
                "native registered");

    /* Direct 64-bit XXH64 hash dispatch check (zero hardcoded addresses) */
    uint64_t h = sage_script_hash_name("set_objective");
    SageScriptValue arg = sage_script_nil();
    arg.type = SAGE_SCRIPT_VAL_STRING;
    strcpy(arg.str, "HASH_OK");
    SageScriptValue res = sage_script_nil();
    TEST_ASSERT(sage_script_call_native_hash(vm, h, 1u, &arg, &res) == SAGE_OK,
                "native invoked by 64-bit hash");
    TEST_ASSERT(strcmp(nlog.last_obj, "HASH_OK") == 0 && res.number == 1.0,
                "hash-dispatched native updated state & returned value");

    /* Load script with top-level globals, helper fn, wait(seconds), wait_event() */
    const char* src_v1 =
        "let stage = 0;\n"
        "let bonus = 10;\n"
        "fn add_score(a, b) { return a + b; }\n"
        "fn mission_main() {\n"
        "    stage = 1;\n"
        "    set_objective(\"WAIT_INTRO\", bonus);\n"
        "    wait_event(\"intro_done\");\n"
        "    stage = 2;\n"
        "    set_objective(\"REACH_BEACON\", add_score(bonus, 40));\n"
        "    wait(0.25);\n"
        "    stage = 3;\n"
        "    set_objective(\"DONE\", 100);\n"
        "}\n";

    TEST_ASSERT(sage_script_load_source(vm, "mission", src_v1) == SAGE_OK, "script v1 compiled & loaded");
    SageFiberId fid = sage_script_spawn_fiber(vm, "mission_main");
    TEST_ASSERT(fid != 0u, "mission_main fiber spawned");

    /* Tick 1: fiber reaches wait_event("intro_done") */
    sage_script_tick(vm, 0.016f);
    TEST_ASSERT(sage_script_fiber_state(vm, fid) == SAGE_FIBER_WAIT_EVENT, "fiber blocked on wait_event");
    TEST_ASSERT(strcmp(nlog.last_obj, "WAIT_INTRO") == 0, "stage 1 objective set");

    /* Post event -> fiber advances to wait(0.25) */
    sage_script_post_event(vm, "intro_done");
    sage_script_tick(vm, 0.016f);
    TEST_ASSERT(sage_script_fiber_state(vm, fid) == SAGE_FIBER_WAIT_TIME, "fiber blocked on wait(0.25)");
    TEST_ASSERT(strcmp(nlog.last_obj, "REACH_BEACON") == 0 && fabs(nlog.last_val - 50.0) < 1e-5,
                "stage 2 objective & helper fn return verified");

    /* Advance 0.30s -> fiber finishes stage 3 */
    sage_script_tick(vm, 0.30f);
    TEST_ASSERT(sage_script_fiber_state(vm, fid) == SAGE_FIBER_FINISHED, "fiber finished cleanly");
    double stg = 0.0;
    TEST_ASSERT(sage_script_get_global_num(vm, "stage", &stg) == SAGE_OK && fabs(stg - 3.0) < 1e-5,
                "global stage == 3");

    /* Dev-host hot reload preserves existing global `stage == 3` while updating function behavior */
    const char* src_v2 =
        "let stage = 0;\n"
        "let hot_flag = 77;\n"
        "fn mission_hot() {\n"
        "    set_objective(\"HOT_RELOADED\", stage + hot_flag);\n"
        "}\n";
    TEST_ASSERT(sage_script_hot_reload(vm, "mission", src_v2, "mission_hot") == SAGE_OK,
                "hot reload succeeded");
    sage_script_tick(vm, 0.016f);
    TEST_ASSERT(strcmp(nlog.last_obj, "HOT_RELOADED") == 0 && fabs(nlog.last_val - 80.0) < 1e-5,
                "hot reload preserved prior global stage=3 and merged new global hot_flag=77");

    /* VFS load check via memory VFS (zero fopen) */
    SageVfs* vfs = sage_vfs_memory_create(NULL);
    TEST_ASSERT(vfs != NULL, "memory VFS created");
    TEST_ASSERT(sage_vfs_memory_mount(vfs, "scripts/test.sage", src_v2, strlen(src_v2)) == SAGE_OK,
                "script mounted in VFS");
    TEST_ASSERT(sage_script_load_vfs(vm, "mission", vfs, "scripts/test.sage", 1, "mission_hot") == SAGE_OK,
                "VFS hot reload succeeded");
    sage_vfs_destroy(vfs);

    SageScriptStats ss;
    sage_script_get_stats(vm, &ss);
    TEST_ASSERT(ss.hot_reload_count == 2u && ss.native_calls >= 5u && ss.total_yields >= 2u,
                "script stats tracked reloads, native calls, and yields");

    sage_script_vm_destroy(vm);
    printf("  [PASS] sage_script VM (XXH64 native dispatch, fibers, wait/wait_event, VFS hot reload)\n");
    return 0;
}

static int test_ui_retained_widgets_hit_test_and_raster(void) {
    SageUiContext* ui = sage_ui_create(NULL);
    TEST_ASSERT(ui != NULL, "ui created");

    const float bg[4]   = { 0.1f, 0.14f, 0.20f, 0.85f };
    const float bdr[4]  = { 0.3f, 0.80f, 0.95f, 1.00f };
    const float fill[4] = { 0.2f, 0.90f, 0.45f, 1.00f };
    const float txt[4]  = { 1.0f, 1.00f, 1.00f, 1.00f };
    const float hov[4]  = { 0.3f, 0.45f, 0.65f, 0.95f };

    SageUiRect pr = { 12.0f, 12.0f, 240.0f, 70.0f };
    SageUiId panel = sage_ui_add_panel(ui, pr, bg, bdr);
    SageUiId label = sage_ui_add_label(ui, 22.0f, 22.0f, 1.0f, "OBJ: REACH BEACON", txt);
    SageUiRect br = { 22.0f, 50.0f, 200.0f, 16.0f };
    SageUiId bar = sage_ui_add_progress_bar(ui, br, 0.65f, bg, fill);
    SageUiRect btnr = { 20.0f, 100.0f, 140.0f, 32.0f };
    SageUiId btn = sage_ui_add_button(ui, btnr, "RELOAD [F9]", bg, hov);
    SageUiRect rr = { 20.0f, 150.0f, 110.0f, 110.0f };
    SageUiId radar = sage_ui_add_radar(ui, rr, 40.0f);
    TEST_ASSERT(panel && label && bar && btn && radar, "all UI widgets created");

    sage_ui_radar_set_player(ui, radar, 0.0f, 0.0f, 0.5f);
    SageUiRadarBlip blip = { 0.0f, -14.0f, { 1.0f, 0.85f, 0.15f, 1.0f }, 6.0f, 1 };
    sage_ui_radar_add_blip(ui, radar, &blip);

    SageUiDebugMetrics dm;
    memset(&dm, 0, sizeof(dm));
    dm.fps = 60.0f; dm.frame_ms = 16.6f; dm.active_fibers = 1u;
    strcpy(dm.status_line, "TEST OK");
    sage_ui_set_debug_inspector(ui, 1, &dm);

    /* Simulate pointer click inside button rect */
    SageInput in;
    sage_input_reset(&in);
    sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, 60.0f, 115.0f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);

    sage_ui_update(ui, &in, 320, 280, 0.016f);
    TEST_ASSERT(sage_ui_button_hovered(ui, btn) == 1 && sage_ui_button_clicked(ui, btn) == 1,
                "button hover & click hit-test succeeded");

    SageUiStats ust;
    sage_ui_get_stats(ui, &ust);
    TEST_ASSERT(ust.active_widgets == 5u && ust.batched_quads > 40u && ust.batched_vertices == ust.batched_quads * 6u,
                "HUD widgets & SDF glyphs batched into single vertex buffer");

    /* Software composite onto blank RGBA8 image & verify non-zero drawn pixels */
    uint8_t* img = (uint8_t*)sage_calloc(NULL, 320u * 280u, 4u);
    TEST_ASSERT(img != NULL, "test framebuffer allocated");
    sage_ui_rasterize_rgba8(ui, img, 320, 280, 320 * 4);
    uint32_t lit_px = 0u;
    for (size_t i = 0u; i < 320u * 280u; ++i) {
        if (img[i * 4u + 0u] > 10u || img[i * 4u + 1u] > 10u || img[i * 4u + 2u] > 10u) lit_px++;
    }
    TEST_ASSERT(lit_px > 5000u, "UI rasterizer produced visible HUD panels, radar & SDF glyphs");

    sage_free(NULL, img);
    sage_ui_destroy(ui);
    printf("  [PASS] sage_ui retained HUD (widgets=%u quads=%u lit_px=%u, SDF glyphs & hit-test)\n",
           ust.active_widgets, ust.batched_quads, lit_px);
    return 0;
}

typedef struct CueTrace {
    int anim_hits;
    int audio_hits;
    int script_hits;
} CueTrace;

static void on_seq_cue(SageSeqCueKind kind, const char* name, float param, void* ud) {
    (void)name; (void)param;
    CueTrace* tr = (CueTrace*)ud;
    if (kind == SAGE_SEQ_CUE_ANIM) tr->anim_hits++;
    else if (kind == SAGE_SEQ_CUE_AUDIO) tr->audio_hits++;
    else if (kind == SAGE_SEQ_CUE_SCRIPT) tr->script_hits++;
}

static int test_sequencer_and_bin1_checkpoint(void) {
    SageScriptVm* vm = sage_script_vm_create(NULL, NULL);
    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 15.25f;
    scfg.initial_preset = SAGE_WEATHER_RAIN;
    SageSky* sky = sage_sky_create(&scfg, NULL);
    SageSequencer* seq = sage_seq_create(NULL);
    TEST_ASSERT(vm && sky && seq, "vm, sky, seq created");

    const char* script =
        "let score = 250;\n"
        "let tag = \"ALPHA\";\n"
        "fn intro_waiter() {\n"
        "    wait_event(\"seq_done\");\n"
        "    score = score + 100;\n"
        "}\n";
    TEST_ASSERT(sage_script_load_source(vm, "seq_test", script) == SAGE_OK, "script loaded");
    SageFiberId fid = sage_script_spawn_fiber(vm, "intro_waiter");
    sage_script_tick(vm, 0.016f);
    TEST_ASSERT(sage_script_fiber_state(vm, fid) == SAGE_FIBER_WAIT_EVENT, "fiber awaiting seq_done");

    SageSeqCamKey k0 = { 0.0f, { 0.0f, 30.0f, 40.0f }, { 0.0f, 0.0f, 0.0f }, 60.0f };
    SageSeqCamKey k1 = { 1.0f, { 0.0f, 10.0f, 20.0f }, { 0.0f, 2.0f, -6.0f }, 50.0f };
    sage_seq_set_duration(seq, 1.0f, 0);
    TEST_ASSERT(sage_seq_add_cam_key(seq, &k0) == SAGE_OK && sage_seq_add_cam_key(seq, &k1) == SAGE_OK,
                "camera keyframes added");
    TEST_ASSERT(sage_seq_add_cue(seq, 0.25f, SAGE_SEQ_CUE_ANIM, "intro_wave", 1.0f) == SAGE_OK &&
                sage_seq_add_cue(seq, 0.50f, SAGE_SEQ_CUE_AUDIO, "stinger_hit", 0.8f) == SAGE_OK &&
                sage_seq_add_cue(seq, 0.90f, SAGE_SEQ_CUE_SCRIPT, "seq_done", 0.0f) == SAGE_OK,
                "anim/audio/script cues added");

    CueTrace tr = { 0, 0, 0 };
    sage_seq_set_cue_callback(seq, on_seq_cue, &tr);
    sage_seq_play(seq);

    /* Step to midpoint t=0.5s: camera halfway, anim+audio fired, script not yet */
    sage_seq_update(seq, 0.5f, NULL, vm);
    SageCamera3D cam;
    TEST_ASSERT(sage_seq_eval_camera(seq, &cam) == 1, "camera evaluated");
    TEST_ASSERT(fabsf(cam.position[1] - 20.0f) < 0.05f && fabsf(cam.fov_y_degrees - 55.0f) < 0.05f,
                "smooth midpoint camera interpolation verified");
    TEST_ASSERT(tr.anim_hits == 1 && tr.audio_hits == 1 && tr.script_hits == 0,
                "mid-sequence cues fired accurately");

    /* Save deterministic SAGEBIN1 checkpoint at t=0.5s */
    SageCheckpointState ck_save;
    memset(&ck_save, 0, sizeof(ck_save));
    ck_save.mission_stage = 2u;
    ck_save.score = 250u;
    ck_save.elapsed_s = 12.5f;
    ck_save.player_pos[0] = 3.5f; ck_save.player_pos[1] = 0.0f; ck_save.player_pos[2] = -14.0f;
    ck_save.player_yaw_rad = 1.25f;
    strcpy(ck_save.objective_text, "REACH NE SHELTER");
    sage_checkpoint_capture(&ck_save, vm, seq, sky);

    uint8_t* bin1_bytes = NULL;
    size_t bin1_size = 0u;
    TEST_ASSERT(sage_checkpoint_save_bin1(&ck_save, NULL, &bin1_bytes, &bin1_size) == SAGE_OK,
                "SAGEBIN1 checkpoint serialized");
    TEST_ASSERT(bin1_size > 128u && memcmp(bin1_bytes, SAGE_BIN1_MAGIC, 8u) == 0,
                "checkpoint starts with SAGEBIN1 magic");

    /* Verify corruption rejection via XXH64 CHKS */
    bin1_bytes[bin1_size - 16u] ^= 0x55u;
    SageCheckpointState ck_bad;
    TEST_ASSERT(sage_checkpoint_load_bin1(bin1_bytes, bin1_size, &ck_bad) != SAGE_OK,
                "corrupted SAGEBIN1 checkpoint rejected by XXH64 checksum");
    bin1_bytes[bin1_size - 16u] ^= 0x55u; /* restore */

    /* Finish sequence -> fires seq_done -> fiber updates score to 350 */
    sage_seq_update(seq, 0.6f, NULL, vm);
    sage_script_tick(vm, 0.016f);
    TEST_ASSERT(sage_seq_is_finished(seq) == 1 && tr.script_hits == 1, "sequence finished and posted script event");
    double sc_after = 0.0;
    TEST_ASSERT(sage_script_get_global_num(vm, "score", &sc_after) == SAGE_OK && fabs(sc_after - 350.0) < 1e-5,
                "script fiber woken by sequencer updated score to 350");

    /* Reload SAGEBIN1 checkpoint and verify deterministic state rollback */
    SageCheckpointState ck_load;
    TEST_ASSERT(sage_checkpoint_load_bin1(bin1_bytes, bin1_size, &ck_load) == SAGE_OK,
                "SAGEBIN1 checkpoint loaded cleanly");
    sage_checkpoint_apply(&ck_load, vm, seq, sky);

    double sc_restored = 0.0;
    const char* tag_restored = NULL;
    TEST_ASSERT(ck_load.mission_stage == 2u && strcmp(ck_load.objective_text, "REACH NE SHELTER") == 0,
                "checkpoint stage and objective restored");
    TEST_ASSERT(fabsf(ck_load.player_pos[2] - (-14.0f)) < 1e-4f, "player position restored");
    TEST_ASSERT(fabsf(sage_seq_time(seq) - 0.5f) < 1e-4f, "sequencer time rolled back to 0.5s");
    TEST_ASSERT(sage_script_get_global_num(vm, "score", &sc_restored) == SAGE_OK && fabs(sc_restored - 250.0) < 1e-4,
                "script global score rolled back to 250");
    TEST_ASSERT(sage_script_get_global_str(vm, "tag", &tag_restored) == SAGE_OK && strcmp(tag_restored, "ALPHA") == 0,
                "script string global tag restored");

    sage_free(NULL, bin1_bytes);
    sage_seq_destroy(seq);
    sage_sky_destroy(sky);
    sage_script_vm_destroy(vm);
    printf("  [PASS] sage_seq timeline & SAGEBIN1 checkpoint (%zu bytes, XXH64 verified)\n", bin1_size);
    return 0;
}

int main(void) {
    (void)sage_build_id_string();
    printf("Running sage_m11_test (M11 Scripting, UI & Cinematics)...\n");
    if (test_script_vm_fibers_hash_and_hot_reload() != 0) return 1;
    if (test_ui_retained_widgets_hit_test_and_raster() != 0) return 1;
    if (test_sequencer_and_bin1_checkpoint() != 0) return 1;
    printf("ALL sage_m11_test CHECKS PASSED!\n");
    return 0;
}
