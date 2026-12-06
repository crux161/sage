/*
 * SAGE M11 Playable Mini-Mission Demo: Scripting, HUD UI & Cinematics (sage_mission_demo).
 *
 * Ties together:
 *   - sage_seq    : 2.0s intro camera fly-in sequence with audio & script cues,
 *                   plus deterministic SAGEBIN1 checkpoint save [F5] / reload [F9]
 *   - sage_script : Embedded bytecode VM with 64-bit XXH64 hash-dispatched natives,
 *                   cooperative mission fiber (wait_event / wait), and live hot reload [R]
 *   - sage_ui     : Retained GPU HUD (objective panel, SDF text, progress bar, live
 *                   radar minimap with objective & AI blips, and [F1] dev inspector)
 *   - sage_ai + sage_sky + sage_render3d: Living city block under M5 volumetric sky
 *
 * Controls:
 *   W/A/S/D or Arrows : Move player agent toward the glowing beacon
 *   F5 / F9           : Save / Reload deterministic SAGEBIN1 checkpoint
 *   R                 : Dev-host hot reload mission script (preserving state)
 *   F1 / T / Esc      : Toggle Dev Inspector / ACES-AgX / Quit
 */
#include "sage/sage_ai.h"
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_script.h"
#include "sage/sage_seq.h"
#include "sage/sage_sky.h"
#include "sage/sage_ui.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

static const char* kMissionScriptV1 =
    "let stage = 0;\n"
    "let score = 0;\n"
    "fn mission_flow() {\n"
    "    stage = 0;\n"
    "    hud_objective(\"INTRO SEQUENCE...\");\n"
    "    hud_progress(0.10);\n"
    "    wait_event(\"intro_done\");\n"
    "    stage = 1;\n"
    "    hud_objective(\"OBJ 1: REACH NORTH BEACON\");\n"
    "    set_beacon(0, -14);\n"
    "    hud_progress(0.35);\n"
    "    wait_event(\"beacon_reached\");\n"
    "    score = score + 100;\n"
    "    stage = 2;\n"
    "    set_weather_rain();\n"
    "    hud_objective(\"OBJ 2: REACH NE SHELTER\");\n"
    "    set_beacon(12, -10);\n"
    "    hud_progress(0.70);\n"
    "    save_checkpoint();\n"
    "    wait_event(\"shelter_reached\");\n"
    "    score = score + 250;\n"
    "    stage = 3;\n"
    "    hud_objective(\"MISSION COMPLETE! SCORE +350\");\n"
    "    hud_progress(1.00);\n"
    "}\n";

static const char* kMissionScriptHotV2 =
    "let stage = 0;\n"
    "let score = 0;\n"
    "fn mission_hot_resume() {\n"
    "    if (stage < 2) {\n"
    "        hud_objective(\"HOT RELOAD: REACH NORTH BEACON\");\n"
    "        set_beacon(0, -14);\n"
    "        wait_event(\"beacon_reached\");\n"
    "        score = score + 100;\n"
    "        stage = 2;\n"
    "    }\n"
    "    if (stage < 3) {\n"
    "        set_weather_rain();\n"
    "        hud_objective(\"HOT RELOAD: REACH NE SHELTER\");\n"
    "        set_beacon(12, -10);\n"
    "        hud_progress(0.75);\n"
    "        wait_event(\"shelter_reached\");\n"
    "        score = score + 250;\n"
    "        stage = 3;\n"
    "    }\n"
    "    hud_objective(\"MISSION COMPLETE (HOT)!\");\n"
    "    hud_progress(1.00);\n"
    "}\n";

struct MissionState {
    const char* pack_dir;
    int bench_autopilot;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageNavMesh* nav;
    SageAiWorld* ai;
    SageScriptVm* vm;
    SageUiContext* ui;
    SageSequencer* seq;
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;
    SagePlatform* platform;
    SageShaderAssetView sh_ui_vs;
    SageShaderAssetView sh_ui_fs;
    int ui_gpu_inited;

    SageMesh3D m_unit_box;

    /* HUD widget IDs */
    SageUiId ui_panel;
    SageUiId ui_title;
    SageUiId ui_obj_label;
    SageUiId ui_prog;
    SageUiId ui_radar;

    /* Gameplay / Mission state */
    float player_pos[3];
    float player_yaw;
    float beacon_pos[3];
    int beacon_active;
    uint32_t mission_stage;
    uint32_t score;
    char objective_text[96];
    float progress_01;
    float elapsed_s;
    int show_inspector;
    SageTonemapMode tonemap;
    int prev_keys[8];
    uint64_t frames_rendered;

    /* Saved SAGEBIN1 checkpoint buffer */
    uint8_t* ck_bytes;
    size_t ck_size;
    uint32_t ck_saves;
    uint32_t ck_loads;
    int bench_reloaded_once;
    int bench_hot_reloaded;
};

static void do_save_checkpoint(MissionState* st) {
    if (!st) return;
    SageCheckpointState ck = {};
    ck.mission_stage = st->mission_stage;
    ck.score = st->score;
    ck.elapsed_s = st->elapsed_s;
    memcpy(ck.player_pos, st->player_pos, sizeof(float) * 3u);
    ck.player_yaw_rad = st->player_yaw;
    std::snprintf(ck.objective_text, sizeof(ck.objective_text), "%s", st->objective_text);
    sage_checkpoint_capture(&ck, st->vm, st->seq, st->sky);

    uint8_t* bytes = NULL;
    size_t sz = 0u;
    if (sage_checkpoint_save_bin1(&ck, NULL, &bytes, &sz) == SAGE_OK) {
        sage_free(NULL, st->ck_bytes);
        st->ck_bytes = bytes;
        st->ck_size = sz;
        st->ck_saves++;
    }
}

static void do_load_checkpoint(MissionState* st) {
    if (!st || !st->ck_bytes || st->ck_size == 0u) return;
    SageCheckpointState ck = {};
    if (sage_checkpoint_load_bin1(st->ck_bytes, st->ck_size, &ck) == SAGE_OK) {
        sage_checkpoint_apply(&ck, st->vm, st->seq, st->sky);
        st->mission_stage = ck.mission_stage;
        st->score = ck.score;
        st->elapsed_s = ck.elapsed_s;
        memcpy(st->player_pos, ck.player_pos, sizeof(float) * 3u);
        st->player_yaw = ck.player_yaw_rad;
        std::snprintf(st->objective_text, sizeof(st->objective_text), "%s", ck.objective_text);
        sage_ui_set_text(st->ui, st->ui_obj_label, st->objective_text);
        st->ck_loads++;
    }
}

/* Native C callbacks registered in sage_script via 64-bit XXH64 name hashes */
static SageScriptValue nat_hud_objective(SageScriptVm*, uint32_t argc, const SageScriptValue* argv, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    if (argc >= 1u && argv[0].type == SAGE_SCRIPT_VAL_STRING) {
        std::snprintf(st->objective_text, sizeof(st->objective_text), "%s", argv[0].str);
        sage_ui_set_text(st->ui, st->ui_obj_label, st->objective_text);
    }
    return sage_script_nil();
}

static SageScriptValue nat_hud_progress(SageScriptVm*, uint32_t argc, const SageScriptValue* argv, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    if (argc >= 1u && argv[0].type == SAGE_SCRIPT_VAL_NUMBER) {
        st->progress_01 = (float)argv[0].number;
        sage_ui_set_progress(st->ui, st->ui_prog, st->progress_01);
    }
    return sage_script_nil();
}

static SageScriptValue nat_set_beacon(SageScriptVm*, uint32_t argc, const SageScriptValue* argv, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    if (argc >= 2u) {
        st->beacon_pos[0] = (float)argv[0].number;
        st->beacon_pos[1] = 0.0f;
        st->beacon_pos[2] = (float)argv[1].number;
        st->beacon_active = 1;
    }
    return sage_script_nil();
}

static SageScriptValue nat_save_checkpoint(SageScriptVm*, uint32_t, const SageScriptValue*, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    double s = 0.0, sc = 0.0;
    if (sage_script_get_global_num(st->vm, "stage", &s) == SAGE_OK) st->mission_stage = (uint32_t)s;
    if (sage_script_get_global_num(st->vm, "score", &sc) == SAGE_OK) st->score = (uint32_t)sc;
    do_save_checkpoint(st);
    return sage_script_num((double)st->ck_saves);
}

static SageScriptValue nat_set_weather_rain(SageScriptVm*, uint32_t, const SageScriptValue*, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    if (st->sky) sage_sky_set_weather(st->sky, SAGE_WEATHER_RAIN);
    return sage_script_nil();
}

static void submit_box(SageRender3D* r3d, SageMesh3D mesh,
                       float cx, float cy, float cz,
                       float sx, float sy, float sz,
                       float yaw_rad,
                       float r, float g, float b,
                       float metallic, float roughness,
                       int casts_shadow) {
    SageTransform tf;
    sage_transform_identity(&tf);
    tf.position_m[0] = cx; tf.position_m[1] = cy; tf.position_m[2] = cz;
    tf.scale[0] = sx; tf.scale[1] = sy; tf.scale[2] = sz;
    if (std::fabs(yaw_rad) > 1e-4f) {
        float half = 0.5f * yaw_rad;
        tf.rotation_xyzw[1] = std::sin(half);
        tf.rotation_xyzw[3] = std::cos(half);
    }
    SageMaterial3D mat = sage_r3d_material_default();
    mat.base_color[0] = r; mat.base_color[1] = g; mat.base_color[2] = b;
    mat.metallic = metallic; mat.roughness = roughness;
    (void)sage_r3d_submit_mesh(r3d, mesh, &tf, &mat, casts_shadow);
}

static void submit_mission_scene(MissionState* st) {
    SageCamera3D cam = sage_r3d_camera_default();
    if (sage_seq_is_playing(st->seq) && sage_seq_eval_camera(st->seq, &cam)) {
        cam.far_plane = 350.0f;
    } else {
        cam.position[0] = st->player_pos[0] - std::sin(st->player_yaw) * 14.0f;
        cam.position[1] = 10.5f;
        cam.position[2] = st->player_pos[2] + 15.0f;
        cam.target[0] = st->player_pos[0];
        cam.target[1] = 1.4f;
        cam.target[2] = st->player_pos[2];
        cam.fov_y_degrees = 56.0f;
        cam.far_plane = 350.0f;
    }

    SageSunLight3D sun;
    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 46.0f;
    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = st->tonemap;
    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    const SageWeatherState* ws = sage_sky_state(st->sky);
    const float wet = ws ? ws->wetness : 0.0f;

    /* City block ground, cross-streets, corner buildings, NE shelter */
    submit_box(st->r3d, st->m_unit_box, 0.0f, -0.20f, 0.0f, 76.0f, 0.40f, 76.0f,
               0.0f, 0.50f, 0.52f, 0.55f, 0.0f, 0.88f - 0.35f * wet, 0);
    submit_box(st->r3d, st->m_unit_box, 0.0f, -0.04f, 0.0f, 14.0f, 0.12f, 74.0f,
               0.0f, 0.16f, 0.17f, 0.19f, 0.05f, 0.85f - 0.55f * wet, 0);
    submit_box(st->r3d, st->m_unit_box, 0.0f, -0.03f, 0.0f, 74.0f, 0.12f, 14.0f,
               0.0f, 0.16f, 0.17f, 0.19f, 0.05f, 0.85f - 0.55f * wet, 0);
    submit_box(st->r3d, st->m_unit_box, -22.0f, 6.0f, -22.0f, 20.0f, 12.0f, 20.0f,
               0.0f, 0.62f, 0.54f, 0.46f, 0.08f, 0.78f, 1);
    submit_box(st->r3d, st->m_unit_box,  22.0f, 7.0f, -22.0f, 20.0f, 14.0f, 20.0f,
               0.0f, 0.46f, 0.52f, 0.60f, 0.20f, 0.55f, 1);
    submit_box(st->r3d, st->m_unit_box, -22.0f, 5.0f,  22.0f, 20.0f, 10.0f, 20.0f,
               0.0f, 0.56f, 0.42f, 0.38f, 0.05f, 0.82f, 1);
    submit_box(st->r3d, st->m_unit_box,  22.0f, 8.0f,  22.0f, 20.0f, 16.0f, 20.0f,
               0.0f, 0.40f, 0.46f, 0.52f, 0.25f, 0.48f, 1);
    submit_box(st->r3d, st->m_unit_box, 12.0f, 3.1f, -10.0f, 6.4f, 0.22f, 4.4f,
               0.0f, 0.18f, 0.54f, 0.78f, 0.30f, 0.35f, 1);

    /* Pulsing golden mission objective beacon */
    if (st->beacon_active && st->mission_stage < 3u) {
        float pulse = 0.75f + 0.25f * std::sin(st->elapsed_s * 6.0f);
        submit_box(st->r3d, st->m_unit_box, st->beacon_pos[0], 2.5f, st->beacon_pos[2],
                   1.2f * pulse, 5.0f, 1.2f * pulse, st->elapsed_s,
                   0.98f, 0.82f, 0.15f, 0.3f, 0.2f, 0);
    }

    /* Player character avatar */
    submit_box(st->r3d, st->m_unit_box, st->player_pos[0], 0.85f, st->player_pos[2],
               0.75f, 1.50f, 0.55f, st->player_yaw, 0.18f, 0.92f, 0.38f, 0.15f, 0.45f, 1);
    submit_box(st->r3d, st->m_unit_box, st->player_pos[0], 1.85f, st->player_pos[2],
               0.42f, 0.42f, 0.42f, st->player_yaw, 0.94f, 0.82f, 0.68f, 0.0f, 0.60f, 1);

    /* Ambient traffic & pedestrians */
    for (uint32_t c = 0u; c < sage_ai_traffic_count(st->ai); ++c) {
        const SageTrafficCar* car = sage_ai_traffic_at(st->ai, c);
        if (!car || !car->active) continue;
        submit_box(st->r3d, st->m_unit_box, car->pos[0], 0.55f, car->pos[2],
                   1.9f, 0.72f, 4.2f, car->yaw_rad,
                   car->color_rgb[0], car->color_rgb[1], car->color_rgb[2], 0.6f, 0.28f, 1);
    }
    for (uint32_t p = 0u; p < sage_ai_ped_count(st->ai); ++p) {
        const SagePedAgent* ped = sage_ai_ped_at(st->ai, p);
        if (!ped || !ped->active) continue;
        submit_box(st->r3d, st->m_unit_box, ped->pos[0], 0.72f, ped->pos[2],
                   0.5f, 1.24f, 0.38f, ped->facing_rad,
                   ped->color_rgb[0], ped->color_rgb[1], ped->color_rgb[2], 0.05f, 0.75f, 1);
    }
}

extern "C" SageResult mission_ui_overlay(SageGpuDevice* gpu, SageGpuRenderPass pass,
                                         int32_t w, int32_t h, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    if (!st || !st->ui) return SAGE_OK;
    if (!st->ui_gpu_inited) {
        if (sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK) {
            st->ui_gpu_inited = 1;
        }
    }
    if (st->ui_gpu_inited) {
        return sage_ui_render_gpu(st->ui, gpu, w, h);
    }
    return SAGE_OK;
}

extern "C" SageResult mission_gpu_render(SageApp*, SageGpuDevice*,
                                         int32_t w, int32_t h, float, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_mission_scene(st);
    SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
    }
    return r;
}

extern "C" void mission_ink_blit(float out_rgba[4], float fx, float fy,
                                 float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const MissionState* st = static_cast<const MissionState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.45f; out_rgba[1] = 0.60f; out_rgba[2] = 0.78f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((fx / (rx > 0.0f ? rx : 1.0f)) * (float)st->ink_w);
    int sy = (int)((1.0f - (fy / (ry > 0.0f ? ry : 1.0f))) * (float)st->ink_h);
    if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
    if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
    const uint8_t* px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
    out_rgba[0] = px[0] * (1.0f / 255.0f);
    out_rgba[1] = px[1] * (1.0f / 255.0f);
    out_rgba[2] = px[2] * (1.0f / 255.0f);
    out_rgba[3] = 1.0f;
}

extern "C" void mission_frame(SageApp* app, float dt, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    const SageInput* in = sage_app_input(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageAudioMixer* audio = sage_app_audio(app);

    st->elapsed_s += dt;
    sage_seq_update(st->seq, dt, audio, st->vm);
    sage_script_tick(st->vm, dt);

    double s_num = 0.0, sc_num = 0.0;
    if (sage_script_get_global_num(st->vm, "stage", &s_num) == SAGE_OK) st->mission_stage = (uint32_t)s_num;
    if (sage_script_get_global_num(st->vm, "score", &sc_num) == SAGE_OK) st->score = (uint32_t)sc_num;

    /* Movement (autopilot during --bench-seconds, manual WASD otherwise) */
    float mx = 0.0f, mz = 0.0f;
    if (st->bench_autopilot) {
        if (!sage_seq_is_playing(st->seq) && st->beacon_active && st->mission_stage < 3u) {
            float dx = st->beacon_pos[0] - st->player_pos[0];
            float dz = st->beacon_pos[2] - st->player_pos[2];
            float d = std::sqrt(dx * dx + dz * dz);
            if (d > 0.25f) {
                mx = (dx / d) * 28.0f;
                mz = (dz / d) * 28.0f;
            }
        }
        if (st->mission_stage == 2u && !st->bench_reloaded_once && st->ck_saves > 0u) {
            st->bench_reloaded_once = 1;
            do_load_checkpoint(st);
        }
        if (st->mission_stage == 2u && !st->bench_hot_reloaded && st->elapsed_s > 1.35f) {
            st->bench_hot_reloaded = 1;
            (void)sage_script_hot_reload(st->vm, "mission", kMissionScriptHotV2, "mission_hot_resume");
        }
    } else if (in && !sage_seq_is_playing(st->seq)) {
        const float spd = 11.0f;
        if (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP))    mz -= spd;
        if (sage_input_key_down(in, SAGE_KEY_S) || sage_input_key_down(in, SAGE_KEY_DOWN))  mz += spd;
        if (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT))  mx -= spd;
        if (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT)) mx += spd;
    }

    if (in) {
        int kf5 = sage_input_key_down(in, SAGE_KEY_F5);
        int kf9 = sage_input_key_down(in, SAGE_KEY_F9);
        int kr  = sage_input_key_down(in, SAGE_KEY_R);
        int kf1 = sage_input_key_down(in, SAGE_KEY_F1);
        int kt  = sage_input_key_down(in, SAGE_KEY_T);
        if (kf5 && !st->prev_keys[0]) do_save_checkpoint(st);
        if (kf9 && !st->prev_keys[1]) do_load_checkpoint(st);
        if (kr  && !st->prev_keys[2]) (void)sage_script_hot_reload(st->vm, "mission", kMissionScriptHotV2, "mission_hot_resume");
        if (kf1 && !st->prev_keys[3]) st->show_inspector = !st->show_inspector;
        if (kt  && !st->prev_keys[4]) st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        st->prev_keys[0] = kf5; st->prev_keys[1] = kf9; st->prev_keys[2] = kr;
        st->prev_keys[3] = kf1; st->prev_keys[4] = kt;
    }

    st->player_pos[0] += mx * dt;
    st->player_pos[2] += mz * dt;
    if (std::fabs(mx) + std::fabs(mz) > 0.1f) {
        st->player_yaw = std::atan2(mx, mz);
    }

    /* Trigger mission events when player enters active beacon radius */
    if (st->beacon_active) {
        float dx = st->beacon_pos[0] - st->player_pos[0];
        float dz = st->beacon_pos[2] - st->player_pos[2];
        if (dx * dx + dz * dz < 4.5f * 4.5f) {
            if (st->mission_stage == 1u) sage_script_post_event(st->vm, "beacon_reached");
            else if (st->mission_stage == 2u) sage_script_post_event(st->vm, "shelter_reached");
        }
    }

    sage_sky_update(st->sky, dt);
    sage_ai_update(st->ai, st->player_pos, phys, st->sky, NULL, dt);

    /* Update HUD radar blips & dev inspector */
    int32_t vw = 960, vh = 540; float scale = 1.0f;
    sage_platform_output_size(st->platform, &vw, &vh, &scale);
    if (!sage_app_gpu(app)) { vw = st->ink_w; vh = st->ink_h; }

    sage_ui_set_rect(st->ui, st->ui_radar, { 14.0f, (float)vh - 134.0f, 120.0f, 120.0f });
    sage_ui_radar_set_player(st->ui, st->ui_radar, st->player_pos[0], st->player_pos[2], st->player_yaw);
    sage_ui_radar_clear_blips(st->ui, st->ui_radar);
    if (st->beacon_active && st->mission_stage < 3u) {
        SageUiRadarBlip ob = { st->beacon_pos[0], st->beacon_pos[2], { 1.0f, 0.85f, 0.12f, 1.0f }, 7.0f, 1 };
        sage_ui_radar_add_blip(st->ui, st->ui_radar, &ob);
    }
    for (uint32_t c = 0u; c < sage_ai_traffic_count(st->ai); ++c) {
        const SageTrafficCar* car = sage_ai_traffic_at(st->ai, c);
        if (!car || !car->active) continue;
        SageUiRadarBlip cb = { car->pos[0], car->pos[2], { 0.25f, 0.80f, 0.98f, 0.90f }, 4.5f, 0 };
        sage_ui_radar_add_blip(st->ui, st->ui_radar, &cb);
    }

    SageScriptStats sstats;
    SageAiStats astats;
    sage_script_get_stats(st->vm, &sstats);
    sage_ai_get_stats(st->ai, &astats);
    SageUiDebugMetrics dm = {};
    dm.fps = dt > 1e-4f ? (1.0f / dt) : 60.0f;
    dm.frame_ms = dt * 1000.0f;
    dm.active_fibers = sstats.active_fibers;
    dm.active_peds = astats.active_peds;
    dm.active_traffic = astats.active_traffic;
    dm.seq_time_s = sage_seq_time(st->seq);
    dm.seq_active = sage_seq_is_playing(st->seq);
    dm.checkpoint_saves = st->ck_saves;
    dm.checkpoint_loads = st->ck_loads;
    std::snprintf(dm.status_line, sizeof(dm.status_line), "STAGE:%u SCORE:%u RELOAD:%u",
                  st->mission_stage, st->score, sstats.hot_reload_count);
    sage_ui_set_debug_inspector(st->ui, st->show_inspector, &dm);
    sage_ui_update(st->ui, in, vw, vh, dt);

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_mission_scene(st);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_ui_rasterize_rgba8(st->ui, st->ink_readback, st->ink_w, st->ink_h, st->ink_w * 4);
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult mission_init(SageApp* app, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    st->platform = sage_app_platform(app);
    st->player_pos[0] = 0.0f; st->player_pos[1] = 0.0f; st->player_pos[2] = 14.0f;
    st->show_inspector = 1;
    st->tonemap = SAGE_TONEMAP_ACES;

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    SageSkyConfig sky_cfg = sage_sky_config_default();
    sky_cfg.initial_hour = 15.0f;
    sky_cfg.initial_preset = SAGE_WEATHER_CLEAR;
    st->sky = sage_sky_create(&sky_cfg, NULL);
    if (!st->sky) return SAGE_ERR_NOMEM;

    static const char* kNames[12] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag",
        "shaders/sky_vol.vert",    "shaders/sky_vol.frag",
        "shaders/sky_comp.vert",   "shaders/sky_comp.frag"
    };
    SageRender3DShaders sh = {};
    SageShaderAssetView* dst[12] = {
        &sh.shadow_vs,  &sh.shadow_fs,  &sh.pbr_vs,      &sh.pbr_fs,
        &sh.debug_vs,   &sh.debug_fs,   &sh.post_vs,     &sh.post_fs,
        &sh.sky_vol_vs, &sh.sky_vol_fs, &sh.sky_comp_vs, &sh.sky_comp_fs
    };
    for (int i = 0; i < 12; ++i) {
        SageAssetHandle h = 0u;
        if (sage_asset_load(st->assets, kNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) return SAGE_ERR_NOT_FOUND;
    }
    SageAssetHandle hui_vs = 0u, hui_fs = 0u;
    if (sage_asset_load(st->assets, "shaders/ui.vert", SAGE_ASSET_SHADER, &hui_vs) != SAGE_OK ||
        sage_asset_get_shader(st->assets, hui_vs, &st->sh_ui_vs) != SAGE_OK ||
        sage_asset_load(st->assets, "shaders/ui.frag", SAGE_ASSET_SHADER, &hui_fs) != SAGE_OK ||
        sage_asset_get_shader(st->assets, hui_fs, &st->sh_ui_fs) != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    SageGpuDevice* gpu = sage_app_gpu(app);
    int32_t out_w = 960, out_h = 540; float scale = 1.0f;
    sage_platform_output_size(st->platform, &out_w, &out_h, &scale);
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = out_w > 0 ? out_w : 960;
    rcfg.height = out_h > 0 ? out_h : 540;
    rcfg.shadow_map_size = 1024;
    rcfg.enable_shadows = 1;
    rcfg.enable_hdr_post = 1;

    SageGpuDevice* r3d_gpu = gpu;
    if (!r3d_gpu) {
        SageGpuDeviceConfig icfg = sage_gpu_device_config_default();
        icfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        icfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        icfg.surface_width = 480; icfg.surface_height = 270;
        st->ink_gpu = sage_gpu_device_create(&icfg);
        r3d_gpu = st->ink_gpu;
        rcfg.width = 480; rcfg.height = 270; rcfg.use_swapchain = 0;
        st->ink_w = 480; st->ink_h = 270;
        st->ink_readback = static_cast<uint8_t*>(sage_alloc(NULL, (size_t)480 * 270u * 4u));
    } else {
        rcfg.use_swapchain = 1;
    }

    st->r3d = sage_r3d_create(r3d_gpu, &rcfg, &sh, NULL);
    if (!st->r3d) return SAGE_ERR_RENDER;
    sage_r3d_set_sky(st->r3d, st->sky);
    if (sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_unit_box) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    /* Ambient city slice */
    SageAiWorldConfig aicfg = sage_ai_config_default();
    aicfg.max_peds = 14u; aicfg.max_traffic = 6u;
    st->nav = sage_ai_build_city_block_slice(&st->ai, &aicfg, NULL);
    if (!st->nav || !st->ai) return SAGE_ERR_NOMEM;

    /* Retained HUD UI widgets */
    st->ui = sage_ui_create(NULL);
    if (!st->ui) return SAGE_ERR_NOMEM;
    const float pbg[4]  = { 0.05f, 0.08f, 0.13f, 0.82f };
    const float pbdr[4] = { 0.25f, 0.78f, 0.96f, 0.92f };
    const float hdr[4]  = { 0.98f, 0.84f, 0.28f, 1.00f };
    const float wht[4]  = { 0.96f, 0.98f, 1.00f, 1.00f };
    const float grn[4]  = { 0.22f, 0.90f, 0.44f, 1.00f };
    st->ui_panel = sage_ui_add_panel(st->ui, { 14.0f, 14.0f, 340.0f, 78.0f }, pbg, pbdr);
    st->ui_title = sage_ui_add_label(st->ui, 24.0f, 22.0f, 0.90f, "SAGE M11 MISSION [F5 SAVE / F9 LOAD]", hdr);
    st->ui_obj_label = sage_ui_add_label(st->ui, 24.0f, 44.0f, 0.95f, "LOADING...", wht);
    st->ui_prog = sage_ui_add_progress_bar(st->ui, { 24.0f, 68.0f, 316.0f, 14.0f }, 0.0f, pbg, grn);
    st->ui_radar = sage_ui_add_radar(st->ui, { 14.0f, 400.0f, 120.0f, 120.0f }, 36.0f);

    /* Gameplay Scripting VM + 64-bit XXH64 hash-dispatched natives */
    st->vm = sage_script_vm_create(NULL, NULL);
    if (!st->vm) return SAGE_ERR_NOMEM;
    (void)sage_script_register_native(st->vm, "hud_objective", nat_hud_objective, st);
    (void)sage_script_register_native(st->vm, "hud_progress", nat_hud_progress, st);
    (void)sage_script_register_native(st->vm, "set_beacon", nat_set_beacon, st);
    (void)sage_script_register_native(st->vm, "save_checkpoint", nat_save_checkpoint, st);
    (void)sage_script_register_native(st->vm, "set_weather_rain", nat_set_weather_rain, st);
    if (sage_script_load_source(st->vm, "mission", kMissionScriptV1) != SAGE_OK ||
        sage_script_spawn_fiber(st->vm, "mission_flow") == 0u) {
        return SAGE_ERR_ARGUMENT;
    }

    /* Intro camera sequence (0.45s in autopilot bench, 2.2s interactively) */
    st->seq = sage_seq_create(NULL);
    if (!st->seq) return SAGE_ERR_NOMEM;
    float dur = st->bench_autopilot ? 0.45f : 2.2f;
    sage_seq_set_duration(st->seq, dur, 0);
    SageSeqCamKey k0 = { 0.0f, { 26.0f, 34.0f, 32.0f }, { 0.0f, 1.0f, 0.0f }, 62.0f };
    SageSeqCamKey k1 = { dur,  {  0.0f, 10.5f, 29.0f }, { 0.0f, 1.4f, 14.0f }, 56.0f };
    (void)sage_seq_add_cam_key(st->seq, &k0);
    (void)sage_seq_add_cam_key(st->seq, &k1);
    (void)sage_seq_add_cue(st->seq, dur * 0.95f, SAGE_SEQ_CUE_SCRIPT, "intro_done", 0.0f);
    sage_seq_play(st->seq);

    if (gpu) {
        sage_r3d_set_overlay_callback(st->r3d, mission_ui_overlay, st);
        sage_app_set_gpu_render(app, mission_gpu_render, st);
    } else {
        (void)sage_renderer_set_shader(sage_app_renderer(app), mission_ink_blit, st);
    }
    return SAGE_OK;
}

extern "C" void mission_shutdown(SageApp*, void* ud) {
    MissionState* st = static_cast<MissionState*>(ud);
    if (st->r3d && st->vm && st->ui) {
        SageScriptStats ss;
        SageUiStats us;
        SageRender3DStats rs;
        sage_script_get_stats(st->vm, &ss);
        sage_ui_get_stats(st->ui, &us);
        sage_r3d_get_stats(st->r3d, &rs);
        std::printf("M11 Mission Summary: frames=%llu, stage=%u, score=%u, "
                    "script(natives=%llu yields=%llu reloads=%u), "
                    "ui(widgets=%u quads=%u gpu_draws=%u), "
                    "checkpoints(saves=%u loads=%u bytes=%zu), GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered, st->mission_stage, st->score,
                    (unsigned long long)ss.native_calls, (unsigned long long)ss.total_yields,
                    ss.hot_reload_count,
                    us.active_widgets, us.batched_quads, us.draw_calls,
                    st->ck_saves, st->ck_loads, st->ck_size, rs.gpu_time_ms);
    }
    sage_free(NULL, st->ck_bytes);
    sage_seq_destroy(st->seq);
    sage_ui_destroy(st->ui);
    sage_script_vm_destroy(st->vm);
    sage_ai_world_destroy(st->ai);
    sage_nav_destroy(st->nav);
    sage_r3d_destroy(st->r3d);
    sage_sky_destroy(st->sky);
    sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_asset_manager_destroy(st->assets);
}

} /* namespace */

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;
#ifdef SAGE_DEFAULT_PACK_DIR
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
#else
    const char* pack_dir = ".";
#endif

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) app_cfg.vsync = SAGE_VSYNC_OFF;
        else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* v = argv[i] + 10;
            if (std::strcmp(v, "vulkan") == 0 || std::strcmp(v, "vk") == 0) requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            else if (std::strcmp(v, "gl") == 0 || std::strcmp(v, "gles") == 0) requested_gpu = SAGE_GPU_BACKEND_GL;
            else if (std::strcmp(v, "ink") == 0) requested_gpu = SAGE_GPU_BACKEND_INK;
            else if (std::strcmp(v, "auto") == 0) requested_gpu = SAGE_GPU_BACKEND_AUTO;
            else return 1;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) pack_dir = argv[i] + 11;
        else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) app_cfg.bench_seconds = std::atof(argv[i] + 16);
    }

    SageGpuBackend try_order[3];
    int try_count = 0;
    if (requested_gpu == SAGE_GPU_BACKEND_AUTO) {
        try_order[try_count++] = SAGE_GPU_BACKEND_VULKAN;
        try_order[try_count++] = SAGE_GPU_BACKEND_GL;
        try_order[try_count++] = SAGE_GPU_BACKEND_INK;
    } else {
        try_order[try_count++] = requested_gpu;
    }

    SageApp* app = NULL;
    char title_buf[128];
    for (int t = 0; t < try_count && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf), "SAGE M11 · %s (Scripting, HUD UI & Cinematics)",
                      sage_gpu_backend_name(cand));
        app_cfg.title = title_buf;
        SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
        sdl_cfg.title = app_cfg.title;
        sdl_cfg.width = app_cfg.width;
        sdl_cfg.height = app_cfg.height;
        sdl_cfg.vsync = app_cfg.vsync;
        if (cand == SAGE_GPU_BACKEND_VULKAN) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
            app_cfg.enable_gpu = 1; app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else if (cand == SAGE_GPU_BACKEND_GL) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            app_cfg.enable_gpu = 1; app_cfg.gpu_backend = SAGE_GPU_BACKEND_GL;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
            app_cfg.enable_gpu = 0; app_cfg.gpu_backend = SAGE_GPU_BACKEND_INK;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        }
        SagePlatform* plat = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!plat) continue;
        app = sage_app_create(plat, &app_cfg, NULL);
        if (!app) { sage_platform_destroy(plat); continue; }
    }
    if (!app) return 1;

    std::printf("Build: %s\n", sage_build_id_string());
    std::printf("Controls: WASD move, F5 save SAGEBIN1 checkpoint, F9 reload, R hot-reload script, F1 inspector, Esc quit\n");

    MissionState state = {};
    state.pack_dir = pack_dir;
    state.bench_autopilot = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    const SageResult r = sage_app_run(app, mission_init, mission_frame, mission_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
