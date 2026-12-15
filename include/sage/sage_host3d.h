/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE 3D gameplay host core (sage_host3d).
 *
 * Owns the deterministic simulation stack for a packaged SAGE 3D game:
 *   asset pack mount -> S3 SAGEBIN1 scene -> ECS world -> Jolt physics ->
 *   Waka scripting -> bound host services (input actions, camera, contacts).
 *
 * Pure C99 with no GPU/window/platform dependency. The desktop player
 * (sage_player3d) wraps the core with SDL3 + SageRender3D; headless tests
 * drive it directly.
 *
 * Fixed-tick order is explicit. The host registers one fixed-phase system
 * BEFORE the physics world is bound, so each fixed tick runs:
 *
 *   1. host system: drain contacts produced by the previous physics step and
 *      queue them into the Waka world, then call sage_waka_step exactly once.
 *      Script intents (velocities, torques, body resets, camera pose, ...)
 *      therefore apply to the physics step of this same tick.
 *   2. physics system: Jolt integrates the step using those intents and
 *      writes dynamic poses back into the ECS transforms.
 *
 * Contact reactions observed by scripts affect the NEXT fixed tick. The Waka
 * adapter is created with register_fixed_system = 0 and is stepped only here.
 *
 * Input contract: the host samples devices once per rendered frame through
 * sage_host3d_sample_input(); pressed/released edges are visible only to the
 * first fixed tick after the sample, held state until the next sample.
 *
 * Pack manifest contract (optional SAGE_ASSET_BLOB at "app/manifest"):
 *   manifest_version=1
 *   app_id=<application id>          (checked against the configured app id)
 *   scene=<scene vpath>              (diagnostic; --scene stays authoritative)
 *   spawn=<module>:<function>        (world-owned fiber spawned at boot)
 *   fixed=<module>:<function>        (registered as on_fixed(dt) hook)
 *   attach=<schema>:<module>:<tag>   (for every scene entity with <tag>, attach
 *                                     the Waka component <schema>, spawn its
 *                                     on_spawn fiber and register on_fixed)
 *   alias=<alias>:<module>           (runtime module alias, e.g. @hud)
 * Every SAGE_ASSET_SCRIPT entry at a lowercase "scripts/..." path is loaded
 * as a module named by its vpath (no extension) in dependency order. Entries
 * under "pkg/" are registered as lazy pure-Luau package modules (".wak" is
 * mapped to ".luau") with package shims and the standard @pkg/@jsdotlua and
 * @pkg/@waka aliases.
 *
 * Audio: the host always uses an audio mixer (the configured borrowed mixer,
 * or an internal mixer when none is supplied) and registers deterministic
 * procedural placeholder resources: music stems 1=base (always running),
 * 2=percussion, 3=bass, and one-shot events named "coin", "bumper", "boost"
 * and "goal". Scripts trigger the events through sage.audio.post_event(name)
 * and the adaptive stem fades through sage.audio.stem_fade_quantized.
 */
#ifndef SAGE_HOST3D_H
#define SAGE_HOST3D_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_ecs.h"
#include "sage_phys.h"
#include "sage_platform.h"
#include "sage_waka.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_HOST3D_MAX_SCRIPTS 32u
#define SAGE_HOST3D_MAX_HOOKS 16u
#define SAGE_HOST3D_MAX_ATTACH 32u
#define SAGE_HOST3D_MAX_ALIASES 16u
#define SAGE_HOST3D_MAX_PACKAGES 256u
#define SAGE_HOST3D_PATH_CAPACITY 96u
#define SAGE_HOST3D_FN_CAPACITY 48u

typedef struct SageHost3DConfig {
    const char* pack_name;     /* Required: pack file name inside the VFS. */
    const char* scene_vpath;   /* Required: SAGE_ASSET_SCENE vpath. */
    const char* app_id;        /* Optional; must match a manifest app_id. */
    float gravity_mps2[3];     /* All zero selects the default (0, -9.81, 0). */
    double fixed_step_seconds; /* 0 selects 1/60. */
    uint32_t max_entities;     /* 0 selects 512 (pre-existing worlds keep theirs). */
    int32_t verbose;           /* Nonzero logs boot/tick detail via sage_log. */

    /* Borrowed optional services handed to the Waka runtime. */
    SageAudioMixer* audio;
    SageUiContext* ui;
    SageProfiler* profiler;
    SageJobPool* jobs;
} SageHost3DConfig;

typedef struct SageHost3DStats {
    uint32_t entities;
    uint32_t scripts;
    uint32_t spawns;
    uint32_t fixed_hooks;
    uint32_t components;        /* Waka component instances attached via attach= */
    uint32_t packages;          /* lazy Luau package modules registered from pkg/ */
    uint32_t audio_ok;          /* nonzero when every procedural audio resource registered */
    uint64_t fixed_ticks;
    uint64_t contacts_queued;
    uint64_t audio_events_emitted;
} SageHost3DStats;

typedef struct SageHost3D SageHost3D;

SageHost3DConfig sage_host3d_config_default(void);
SageHost3D* sage_host3d_create(const SageHost3DConfig* config, const SageAllocator* allocator);
void sage_host3d_destroy(SageHost3D* host);

/*
 * Mounts `pack_name` through the borrowed VFS, loads the cooked S3 scene and
 * starts the manifest's Waka modules. `world` may be NULL (the host creates
 * and owns a world with the configured fixed step) or a pre-existing
 * caller-owned world (for example sage_app_world()) whose fixed step must
 * match the host's. The host always creates and owns its Jolt world.
 */
SageResult sage_host3d_boot(SageHost3D* host, SageVfs* vfs, SageWorld* world);

/* Samples host input once per rendered frame: updates the named action map
 * (move_x/move_y axes; jump/restart/orbit_left/orbit_right actions) and binds
 * the sample to the Waka world. */
SageResult sage_host3d_sample_input(SageHost3D* host, const SageInput* input);

/* Presentation viewport size in pixels, readable from scripts through
 * sage.ui.viewport_width()/viewport_height(). */
SageResult sage_host3d_set_viewport(SageHost3D* host, int32_t width, int32_t height);

/* Named actions/axes registered by the host (for hosts and tests). */
extern const char* const SAGE_HOST3D_ACTION_JUMP;        /* Space, pad south */
extern const char* const SAGE_HOST3D_ACTION_RESTART;     /* R, pad start */
extern const char* const SAGE_HOST3D_ACTION_ORBIT_LEFT;  /* Q */
extern const char* const SAGE_HOST3D_ACTION_ORBIT_RIGHT; /* E */
extern const char* const SAGE_HOST3D_AXIS_MOVE_X;        /* A/Left .. D/Right */
extern const char* const SAGE_HOST3D_AXIS_MOVE_Y;        /* S/Down .. W/Up */

/* Getters (NULL until boot succeeds). */
SageWorld* sage_host3d_world(const SageHost3D* host);
SagePhysicsWorld* sage_host3d_physics(const SageHost3D* host);
SageWakaWorld* sage_host3d_waka(const SageHost3D* host);
SageAssetManager* sage_host3d_assets(const SageHost3D* host);
SageActionMap* sage_host3d_actions(SageHost3D* host);
SageWakaCamera* sage_host3d_camera(SageHost3D* host);
SageAudioMixer* sage_host3d_audio(SageHost3D* host);
const char* sage_host3d_app_id(const SageHost3D* host);
SageResult sage_host3d_last_error(const SageHost3D* host, char* out_buf, size_t cap);
void sage_host3d_get_stats(const SageHost3D* host, SageHost3DStats* out_stats);
/* Nonzero after a Waka step failed; the host stops stepping scripts. */
int sage_host3d_script_failed(const SageHost3D* host);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_HOST3D_H */
