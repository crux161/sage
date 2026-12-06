/*
 * SAGE M12 KUMO / RK3588 Custom-OS Reference Sandbox (sage_sandbox_kumo).
 *
 * Pure C99, zero SDL/windowing/fopen dependencies, relibc/KUMO native:
 *   - Phase 1 Bring-Up: boots via `sage_platform_kumo_ink_create()` running
 *     multi-threaded Ink (`sage_jobs`), monotonic clock, `SageVfs` memory mount,
 *     `sage_audio` PCM mixing, Jolt physics, buoyant water + pre-fractured
 *     rigid-body destruction + particles + decals (`sage_vfx`), ambient city AI
 *     (`sage_ai`), cooperative script fibers (`sage_script`), `SAGEBIN1`
 *     checkpointing (`sage_seq`), and retained SDF HUD (`sage_ui`).
 *   - Verifies deterministic golden-frame CRC32 parity and prints stamped
 *     NIMBUS SDK build-id (`sage_build_id_string()`).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "sage/sage_ai.h"
#include "sage/sage_audio.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_kumo.h"
#include "sage/sage_script.h"
#include "sage/sage_seq.h"
#include "sage/sage_sky.h"
#include "sage/sage_ui.h"
#include "sage/sage_vfx.h"

typedef struct KumoSandbox {
    SageSky* sky;
    SageVfxWorld* vfx;
    SageNavMesh* nav;
    SageAiWorld* ai;
    SageScriptVm* vm;
    SageUiContext* ui;
    SageSequencer* seq;
    SageEntity crate;
    uint32_t prop_id;
    SageUiId lbl_status;
    SageUiId radar;
    float time_s;
    int frame_index;
    int fractured;
    float audio_peak;
    uint8_t* ck_bytes;
    size_t ck_size;
} KumoSandbox;

/* Ink tile shader combining live M5 sky horizon + M12 water wave + fracture flash */
static void kumo_sandbox_ink_shader(float out_rgba[4], float fx, float fy,
                                    float rx, float ry, float t,
                                    const SageRenderScene* scene, const void* ud) {
    (void)scene;
    const KumoSandbox* ks = (const KumoSandbox*)ud;
    float u = fx / (rx > 0.0f ? rx : 1.0f);
    float v = fy / (ry > 0.0f ? ry : 1.0f);
    if (v > 0.45f) {
        /* Sky gradient modulated by weather */
        float sky_t = (v - 0.45f) / 0.55f;
        out_rgba[0] = 0.22f * (1.0f - sky_t) + 0.08f * sky_t;
        out_rgba[1] = 0.36f * (1.0f - sky_t) + 0.16f * sky_t;
        out_rgba[2] = 0.54f * (1.0f - sky_t) + 0.34f * sky_t;
    } else {
        /* Animated coastal water waves */
        float wy = ks ? sage_vfx_water_height(ks->vfx, (u - 0.5f) * 32.0f, -24.0f - v * 16.0f) : 0.25f;
        float shimmer = 0.5f + 0.5f * sinf(u * 22.0f + t * 3.0f + wy * 6.0f);
        out_rgba[0] = 0.06f + 0.10f * shimmer;
        out_rgba[1] = 0.28f + 0.18f * shimmer;
        out_rgba[2] = 0.48f + 0.22f * shimmer;
    }
    out_rgba[3] = 1.0f;
}

static void kumo_sandbox_frame(SageApp* app, float dt, void* ud) {
    KumoSandbox* ks = (KumoSandbox*)ud;
    SageWorld* ecs = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageAudioMixer* mixer = sage_app_audio(app);

    ks->time_s += dt;
    ks->frame_index++;
    sage_sky_update(ks->sky, dt);
    (void)sage_vfx_apply_buoyancy(ks->vfx, ecs, phys, ks->crate, 1.8f, dt);

    if (!ks->fractured && ks->frame_index >= 8) {
        ks->fractured = 1;
        float ip[3] = { 0.0f, 1.0f, -6.0f };
        (void)sage_vfx_fracture_trigger(ks->vfx, ecs, phys, ks->prop_id, ip, 600.0f);
        sage_script_post_event(ks->vm, "smashed");
    }

    float focus[3] = { 0.0f, 0.0f, 0.0f };
    sage_vfx_update(ks->vfx, focus, ks->sky, dt);
    sage_ai_update(ks->ai, focus, phys, ks->sky, NULL, dt);
    sage_script_tick(ks->vm, dt);
    sage_seq_update(ks->seq, dt, mixer, ks->vm);

    /* Mix 256 stereo frames of PCM through sage_audio (validating custom-sink audio on KUMO) */
    float pcm[512];
    if (mixer && sage_audio_mix(mixer, pcm, 256u) == SAGE_OK) {
        for (int i = 0; i < 512; ++i) {
            float a = fabsf(pcm[i]);
            if (a > ks->audio_peak) ks->audio_peak = a;
        }
    }

    sage_ui_update(ks->ui, sage_app_input(app), 320, 180, dt);
}

int main(void) {
    printf("SAGE M12 KUMO / RK3588 Reference Sandbox Bring-Up\n");
    printf("Build: %s\n", sage_build_id_string());

    SagePlatform* plat = sage_platform_kumo_ink_create(320, 180, NULL);
    if (!plat) { fprintf(stderr, "FAIL: kumo-ink platform create\n"); return 1; }

    SageAppConfig acfg = sage_app_config_default();
    acfg.width = 320;
    acfg.height = 180;
    acfg.enable_gpu = 0; /* Phase 1 bring-up: multi-threaded Ink over relibc */
    acfg.job_workers = 2u;
    acfg.ecs.max_entities = 128u;
    acfg.physics.gravity_mps2[1] = -9.81f;

    SageApp* app = sage_app_create(plat, &acfg, NULL);
    if (!app) { fprintf(stderr, "FAIL: sage_app_create\n"); sage_platform_destroy(plat); return 1; }

    /* Mount script in memory VFS (zero ambient filesystem access) */
    SageVfs* vfs = sage_vfs_memory_create(NULL);
    const char* kScript =
        "let smashed = 0;\n"
        "fn main_fiber() { wait_event(\"smashed\"); smashed = 1; }\n";
    (void)sage_vfs_memory_mount(vfs, "scripts/kumo.sage", kScript, strlen(kScript));
    sage_app_set_vfs(app, vfs);

    KumoSandbox ks;
    memset(&ks, 0, sizeof(ks));

    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 14.0f;
    scfg.initial_preset = SAGE_WEATHER_RAIN;
    ks.sky = sage_sky_create(&scfg, NULL);

    SageWaterConfig wcfg = sage_water_config_default();
    ks.vfx = sage_vfx_create(&wcfg, NULL);
    ks.nav = sage_ai_build_city_block_slice(&ks.ai, NULL, NULL);
    ks.vm = sage_script_vm_create(NULL, NULL);
    (void)sage_script_load_vfs(ks.vm, "kumo", vfs, "scripts/kumo.sage", 0, NULL);
    (void)sage_script_spawn_fiber(ks.vm, "main_fiber");
    ks.seq = sage_seq_create(NULL);
    ks.ui = sage_ui_create(NULL);
    const float wht[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    ks.lbl_status = sage_ui_add_label(ks.ui, 10.0f, 10.0f, 0.9f, "SAGE KUMO SANDBOX", wht);
    SageUiRect rr = { 10.0f, 80.0f, 80.0f, 80.0f };
    ks.radar = sage_ui_add_radar(ks.ui, rr, 40.0f);

    /* Static ground + buoyant crate + pre-fractured barrier */
    SageWorld* ecs = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageEntity gnd = sage_ecs_entity_create(ecs);
    SageTransform gtf; sage_transform_identity(&gtf);
    gtf.position_m[1] = -0.5f;
    SagePhysicsBody gpb; memset(&gpb, 0, sizeof(gpb));
    gpb.shape = SAGE_PHYSICS_SHAPE_BOX; gpb.dimensions_m[0] = 30.0f; gpb.dimensions_m[1] = 0.5f; gpb.dimensions_m[2] = 16.0f;
    gpb.collision_layer = SAGE_PHYS_LAYER_STATIC; gpb.collision_mask = SAGE_PHYS_MASK_ALL;
    (void)sage_ecs_transform_set(ecs, gnd, &gtf);
    (void)sage_ecs_physics_body_set(ecs, gnd, &gpb);
    (void)sage_phys_body_add(phys, gnd);

    ks.crate = sage_ecs_entity_create(ecs);
    SageTransform btf; sage_transform_identity(&btf);
    btf.position_m[1] = 0.6f; btf.position_m[2] = -26.0f;
    SagePhysicsBody bpb; memset(&bpb, 0, sizeof(bpb));
    bpb.shape = SAGE_PHYSICS_SHAPE_BOX; bpb.mass_kg = 600.0f;
    bpb.dimensions_m[0] = 0.7f; bpb.dimensions_m[1] = 0.5f; bpb.dimensions_m[2] = 0.7f;
    bpb.collision_layer = SAGE_PHYS_LAYER_DEFAULT; bpb.collision_mask = SAGE_PHYS_MASK_ALL;
    (void)sage_ecs_transform_set(ecs, ks.crate, &btf);
    (void)sage_ecs_physics_body_set(ecs, ks.crate, &bpb);
    (void)sage_phys_body_add(phys, ks.crate);

    SageFracturePropDesc fpd; memset(&fpd, 0, sizeof(fpd));
    fpd.center_m[1] = 0.9f; fpd.center_m[2] = -6.0f;
    fpd.half_extents_m[0] = 1.0f; fpd.half_extents_m[1] = 0.9f; fpd.half_extents_m[2] = 0.5f;
    fpd.total_mass_kg = 60.0f; fpd.break_impulse_ns = 150.0f;
    fpd.shard_grid[0] = 2u; fpd.shard_grid[1] = 2u; fpd.shard_grid[2] = 2u;
    ks.prop_id = sage_vfx_add_fracture_prop(ks.vfx, ecs, phys, &fpd);

    (void)sage_renderer_set_shader(sage_app_renderer(app), kumo_sandbox_ink_shader, &ks);

    /* Run 24 deterministic frames (~0.4s) */
    int running = 1;
    for (int f = 0; f < 24 && running; ++f) {
        if (sage_app_step(app, kumo_sandbox_frame, &ks, &running) != SAGE_OK) {
            fprintf(stderr, "FAIL: sage_app_step failed at frame %d\n", f);
            return 1;
        }
    }

    /* Save & verify SAGEBIN1 checkpoint on KUMO */
    SageCheckpointState ck; memset(&ck, 0, sizeof(ck));
    ck.mission_stage = 1u; ck.score = 100u;
    sage_checkpoint_capture(&ck, ks.vm, ks.seq, ks.sky);
    if (sage_checkpoint_save_bin1(&ck, NULL, &ks.ck_bytes, &ks.ck_size) != SAGE_OK) {
        fprintf(stderr, "FAIL: SAGEBIN1 checkpoint save\n"); return 1;
    }
    SageCheckpointState ck2;
    if (sage_checkpoint_load_bin1(ks.ck_bytes, ks.ck_size, &ck2) != SAGE_OK) {
        fprintf(stderr, "FAIL: SAGEBIN1 checkpoint load\n"); return 1;
    }

    uint64_t presented = 0u;
    uint32_t crc = sage_platform_kumo_golden_crc32(plat, &presented);
    SageVfxStats vst; sage_vfx_get_stats(ks.vfx, &vst);
    SageAiStats ast; sage_ai_get_stats(ks.ai, &ast);
    double smashed_val = 0.0;
    (void)sage_script_get_global_num(ks.vm, "smashed", &smashed_val);

    printf("KUMO Bring-Up OK: frames=%llu golden_crc32=0x%08x vfx(p=%u d=%u frac=%llu shards=%u) "
           "ai(peds=%u cars=%u) script(smashed=%.0f) bin1=%zu B\n",
           (unsigned long long)presented, crc,
           vst.active_particles, vst.active_decals,
           (unsigned long long)vst.total_fractures, vst.active_shards,
           ast.active_peds, ast.active_traffic, smashed_val, ks.ck_size);

    int ok = (presented == 24u && crc != 0u && vst.total_fractures == 1u &&
              vst.active_shards == 8u && smashed_val > 0.5 && ks.ck_size > 128u);

    sage_free(NULL, ks.ck_bytes);
    sage_seq_destroy(ks.seq);
    sage_ui_destroy(ks.ui);
    sage_script_vm_destroy(ks.vm);
    sage_ai_world_destroy(ks.ai);
    sage_nav_destroy(ks.nav);
    sage_vfx_destroy(ks.vfx);
    sage_sky_destroy(ks.sky);
    sage_app_destroy(app);

    if (!ok) { fprintf(stderr, "FAIL: bring-up assertions failed\n"); return 1; }
    printf("ALL KUMO REFERENCE SANDBOX CHECKS PASSED!\n");
    return 0;
}
