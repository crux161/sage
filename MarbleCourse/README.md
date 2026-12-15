# MarbleCourse — SAGE 3D marble roller

A standalone, beginner-readable 3D marble roller built on SAGE's first-party
Waka scripting surface, Jolt physics, SageRender3D, retained UI and the audio
mixer. It is the complete developer-facing example for the MarbleCourse handoff
(steps 1–5): a five-section course, the Waka `CourseElement` component
hierarchy, a `race`/`defer` run lifecycle, a React-Lua HUD and adaptive music
with procedural placeholder clips.

App ID: `dev.sage.marble_course` · Pack: `Build/marble_course.sagepack` (SAGEPAK2)
No external 3D art or audio assets are used: every visual is a procedural
primitive and palette material, and every sound is a host-synthesized PCM loop
or one-shot.

## The course (`scenes/course_01.scene.json`, 33 entities)

| # | Section | Geometry / elements |
| --- | --- | --- |
| 1 | Start pad & straightaway | Start pad at the origin, grey straightaway with 2 coins on the centre line (`coin_01`, `coin_02`). Checkpoint 1 at z = -9. |
| 2 | Bumper gauntlet | Green floor from z = -10 to -26 with 4 red capsule bumpers alternating sides at (±1.8, -13.5/-16.5/-19.5/-22.5) and 2 side coins (`coin_03`, `coin_04`). |
| 3 | Moving bridge | Gap from z = -26 to -31 spanned by 3 kinematic planks (1.6 × 0.5 × 1.6 m) oscillating ±1.2 m in X (`phase = -z × 0.7`), plus 2 coins. Checkpoint 2 at z = -34.8 sits on the ramp pad just before the boost pad. |
| 4 | Boost ramp & jump | Ramp pad with the boost pad on the centre line (`boost_pad_1`, facing −Z), a rotated-box ramp, a gap with the ramp coin (`coin_07` at y = 1.35) and a landing pad (checkpoint 3 at z = -47.2, `coin_08`). A held-forward run launches off the ramp. |
| 5 | Balance beam & goal | Narrow beam (1.6 m wide) with `coin_09`, goal pad with `coin_10` on the goal line and the goal gate (`goal_gate`) framed by 3 gold posts at z = -70.5. |

Every entity with a physics collider uses matching visual and collision
geometry. Render primitives: `shader_id` 0 = unit box, 1 = unit sphere
(radius 0.5), 2 = unit plane, 3 = unit cylinder; `material_id` selects the
8-entry palette; transform scale is the visual size in metres.

## Layout

```text
MarbleCourse/
  project.toml                    authoring manifest (cook inputs, app id, hooks, aliases)
  scenes/course_01.scene.json     cooked scene source (33 entities, stable GUID seed)
  scripts/
    course_manager.waka           run lifecycle (race/defer), countdown, timer, coins,
                                  checkpoints, fall-out and goal policy, restart events
    course_elements.waka          CourseElement base + Bumper, BoostPad, MovingPlatform,
                                  Coin, Checkpoint, GoalGate components
    marble_player.waka            camera-relative rolling, grounded hop, respawn,
                                  telemetry (speed/airborne/grounded)
    chase_camera.waka             spring-damped chase camera, yaw orbit, FOV kick
    audio_director.waka           adaptive music stem policy (tempo 120, 3 stems)
    hud_driver.waka               committed-state -> HUD snapshot driver (20 Hz)
    marble_hud.luau               React-Lua HUD component tree (@waka/react-ui)
    hud_api.luau                  compile-time declaration stub for `@hud`
  build_marble.py                 scene cooker + fude gate + React-Lua compile + packer
  play.sh                         launches the pack in sage_player3d
  Build/                          generated output (ignored; created by build)
  README.md
```

## Build

Prerequisites: a SAGE build tree with SDL3 enabled and these targets built:
`fude`, `sage_pack`, `sage_scene_cook`, `sage_player3d`, plus the normal
runtime libraries.

```sh
cmake -S <sage> -B <sage>/build -DSAGE_BUILD_SDL3_DEMO=ON \
  -DSAGE_PHYSICS_BACKEND=JOLT -DSDL3_DIR=/opt/homebrew/opt/sdl3/lib/cmake/SDL3
cmake --build <sage>/build --target fude sage_pack sage_scene_cook sage_player3d

python3 MarbleCourse/build_marble.py
# tool locations are configurable:
#   --sage-root DIR | SAGE_ROOT      SAGE checkout (default: parent of this dir)
#   --sage-build DIR | SAGE_BUILD    SAGE build tree (default: <sage-root>/build)
#   --fude/--sage-pack/--scene-cook  explicit tool binaries
```

`build_marble.py` performs, in order:

1. `sage_scene_cook scenes/course_01.scene.json Build/scene/course_01.sagebin`
   (canonical S3 `SAGEBIN1` scene built through the real ECS component API).
   The 64-bit GUID seed is parsed exactly (the JSON reader keeps integer
   literals above 2⁵³ as `uint64_t`).
2. For every module in `project.toml` (6 `.waka` modules and the `.luau` HUD):
   `fude check` then `fude build`. The JSON diagnostics are inspected, so the
   gate is **zero errors and zero warnings**, not just exit status 0. Waka
   modules are checked against `scripts/hud_api.luau` through the compile-time
   alias `@hud`.
3. Compiles the vendored React-Lua stack (react-shims `luau_polyfill`/`promise`,
   `@waka/react-ui` and `react`/`scheduler`/`shared`/`react-reconciler`) in
   package mode (`--package --strip-meta --strip-debug`) as 129 lazy `pkg/`
   module containers. The `react-lua/*/src/` segment is dropped from module
   names so every vpath stays inside the packer's 63-byte limit.
4. Writes the cooked host manifest `Build/app/manifest` from `project.toml`:
   `manifest_version`, `app_id`, `scene`, `spawn=`, `fixed=`, `attach=` and
   `alias=` lines.
5. Packs the SageRender3D shaders plus the two UI shaders (`shaders/ui.vert`,
   `shaders/ui.frag`), the cooked scene, compiled `SAGEWAK1` script containers at
   `scripts/<module>`, the 129 `pkg/` module containers and the manifest blob
   `app/manifest` into `Build/marble_course.sagepack` (148 assets, ~635 KB).

The pack is byte-reproducible across rebuilds (checked by the test driver).

## Play

```sh
./MarbleCourse/play.sh                                # live window (Vulkan -> GL -> Ink)
./MarbleCourse/play.sh --autoplay --frames 1205 --verbose   # scripted full-course trace
./MarbleCourse/play.sh --headless --frames 12         # boot / HUD smoke
./MarbleCourse/play.sh --headless --autoplay --frames 1150 --screenshot hud.ppm
```

`play.sh` resolves its project root from its own location and forwards extra
arguments to `sage_player3d`. Environment overrides: `SAGE_ROOT`, `SAGE_BUILD`,
`SAGE_PLAYER3D`.

`sage_player3d` interface: `--pack <file.sagepack>` (required),
`--scene <vpath>` (required), `--app-id <id>` (checked against `app/manifest`),
`--verbose`, `--width N --height N`, `--frames N`, `--backend auto|vulkan|gl|ink`,
`--no-vsync`, `--headless`, `--screenshot FILE.ppm`, `--autoplay`.
`--screenshot` renders offscreen so the real GPU pipeline can be read back.
`--autoplay` feeds a deterministic key trace through the same input path
(assuming the 60 Hz fixed tick): countdown lock (frames 0–200) → roll forward
(W, 200–520) → hop (Space, 520–532) → roll to the goal (W, 532–1120; a held-W
run finishes in ~15 s) → orbit yaw (Q, 1120–1180) → restart (R, 1180–1190) →
fresh countdown.

### Controls

| Input | Action (host action name) |
| --- | --- |
| W / Up, S / Down | move away/toward camera (`move_y` axis, gamepad left Y) |
| A / Left, D / Right | strafe left/right (`move_x` axis, gamepad left X) |
| Space (pad South) | grounded hop (`jump`) |
| Q / E | orbit camera yaw left/right (`orbit_left` / `orbit_right`) |
| Mouse X | orbit camera yaw (pointer delta `mouse_dx`) |
| R (pad Start) | start a fresh run: new run id, countdown, timer/coins/checkpoint/element reset (`restart`) |
| Escape | quit (engine default hotkey) |

## Game rules and run policy

- **Countdown.** Every run starts with a 3-2-1-GO countdown (180 fixed ticks,
  60 ticks per digit). Movement input (rolling torque, hop) is locked until GO;
  the timer starts at GO and the "GO!" banner shows for 40 further ticks.
- **Timer.** Elapsed time accumulates only while the phase is `running`;
  displayed as `MM:SS.d` (tenths).
- **Coins.** Touching a coin while running awards 1 coin, hides the coin
  (`sage.render.set_visible(entity, false)`) and posts the `coin` sound. A coin
  is collected at most once per run; repeated contact notifications cannot
  re-award it.
- **Checkpoints.** Touching a checkpoint plate while running updates the run's
  spawn point to the plate (y = 0.5) and briefly shows `CHECKPOINT`.
  `register_coin` / `set_checkpoint` / `add_coin` are phase-guarded in
  `course_manager.waka`.
- **Fall-out.** Falling below `y = -10` shows `FELL OUT - RESPAWNING` for about
  one second and restores the marble to the latest checkpoint with zero linear
  and angular velocity. That run's elapsed time and collected coins are
  preserved; the run id does not change.
- **Goal.** Entering the goal gate completes the run exactly once: the timer
  freezes, the HUD shows the completion summary (`COURSE COMPLETE!`, time,
  coins, best, `PRESS R TO RESTART`) and movement input stays locked until R.
  The best time persists across restarts for the session.
- **Restart (R).** Starts a completely fresh run at any time: new run id,
  countdown lock, timer 0, coins 0, start-pad spawn and start-pad checkpoint,
  no active boost, all elements reset through the run-id broadcast, coins
  visible again and the goal re-armed. R during the countdown, an active boost,
  fall-out or the frozen goal summary cancels the old run's fibers before the
  new run starts.

This matches the handoff's recommended default policy with no deviations.

## Course elements (`scripts/course_elements.waka`)

`CourseElement` is the base Waka component (`name`, `run_id`, `active`,
`trigger_count`). Its `on_fixed` step detects a run-id change and calls the
subclass `on_run_reset()` once, then `on_tick(dt)`. Subclasses are attached from
scene tags through manifest `attach=` entries
(`schema:module:tag`), which attach the component, spawn its `on_spawn` fiber
and register its `on_fixed` hook.

| Component | Tag | Behavior | Per-run reset |
| --- | --- | --- | --- |
| `Bumper` | `bumper` | On a rising-edge contact with the marble, applies a radial impulse away from the pillar axis (`strength` 30 N·s ≈ +6 m/s at mass 5 kg, +25 % upward), starts a 20-tick cooldown, posts the `bumper` sound. `radius` 0.8. | cooldown and contact latch cleared |
| `BoostPad` | `boost` | On a rising-edge contact, computes the pad's facing by rotating local −Z with its orientation and adds an impulse along it so the marble's speed along the facing becomes `strength` (9 m/s, `marble_mass` 5 kg, only if it increases speed). Sets the boost window (90 ticks), posts `boost`. Cooldown 12 ticks. | cooldown and latch cleared |
| `MovingPlatform` | `moving` | Kinematic bridge plank. Position is a pure function of ticks since run start: `x = base_x + amplitude × sin(2π·t/period + phase)`, `amplitude` 1.2 m, `period_seconds` 4.5 s, `phase = -z × 0.7`. Written to the ECS transform; the Jolt kinematic body follows through `MoveKinematic`. | ticks reset to 0, pose restored |
| `Coin` | `coin` | Contact while running → `add_coin()` (guards duplicates) → `collected = true`, render binding hidden, `coin` sound. `on_spawn` registers the coin total. | `collected` cleared, render binding visible again |
| `Checkpoint` | `checkpoint` | Contact while running → `set_checkpoint(x, 0.5, z)` (spawn + `CHECKPOINT` message); claims the run once per plate. | claim cleared |
| `GoalGate` | `goal` | Contact while running → `complete_run()` once (freezes timer, posts `run.goal_reached`), `completed = true`, `goal` sound. | `completed` cleared (re-armed) |

All interaction scanning reads the queued contact observation
(`sage.phys.contact_count()` / `sage.phys.contact(i)`). Duplicate manifold points
or repeated per-tick notifications are collapsed by the rising-edge latch
(Bumper, BoostPad) or the one-shot flags (`collected`, `completed`, claimed run)
plus the manager's running-phase guards.

## Run lifetime (`scripts/course_manager.waka`)

Committed run state lives in a transactional `waka.Map` (`phase`, `run_id`,
`elapsed`, `coins`, `coins_total`, spawn point, message, boost window, finish
time/coins, best time, run counters). `M:run_cycle()` is a long-lived
`@suspends` fiber:

```text
while true do
    race
        do  -- run arm
            defer M.cleanup_run_arm() end
            sage.wait(3.0)                    -- countdown
            M.begin_running()
            sage.events.await_event("run.goal_reached")
            sage.events.await_event("run.never")   -- frozen summary until R
        end
        do  -- restart arm
            sage.events.await_event("run.restart_requested")
        end
    end
    M.start_run()
end
```

R presses are turned into `run.restart_requested` events by `on_fixed`; the
losing arm is cancelled by `race`, its `defer` cleanup drops transient
message/boost state, and the loop starts a fresh run. `M:on_spawn()` does
`ensure()` → `start_run()` → `run_cycle()`.

## HUD (`scripts/hud_driver.waka`, `scripts/marble_hud.luau`)

The HUD is a React-Lua function component tree rendered with `@waka/react-ui`
(`createRoot` + builder DSL `ui.Panel/Column/Row/Label/ProgressBar`, palette
tagged colors). `hud_driver.waka` is a `@suspends` fiber that every 0.05 s
(20 Hz) builds a read-only snapshot from the committed course-manager and
marble-player state (phase, label, timer text, coins x/total, quantized speed
ratio, status line, message, summary lines, viewport size from
`sage.ui.viewport_width/height`) and calls `hud.update(snapshot)`. Identical
snapshots are skipped. Presentational updates run in the suspended fiber, never
inside a transaction.

Widgets shown: speed panel (`SPEED x.x M/S`, bar, status `GROUNDED`/
`AIRBORNE`/`BOOST`), status panel (timer `MM:SS.d`, `COINS n/10`), centre
countdown digit / `GO!`, transient `CHECKPOINT` / `FELL OUT - RESPAWNING`
message, and the completion summary panel (`COURSE COMPLETE!`, `TIME`, `COINS`,
`BEST`, `(NEW BEST)`, `PRESS R TO RESTART`). The root is updated in place by
the reconciler, so restarts reuse the same widget tree with no orphaned widgets.

At compile time `hud_driver.waka` types `@hud` against the declaration stub
`scripts/hud_api.luau`; at runtime the manifest alias `@hud:scripts/marble_hud`
resolves to the compiled React-Lua module.

## Adaptive audio (`scripts/audio_director.waka`, host audio resources)

The host registers procedural placeholder clips, buses and stems on its
`SageAudioMixer` at boot (see `M37_HOST_AND_MARBLE_SLICE.md`):

- Music stems (stem ids 1-based): 1 `base` (2 s loop, 120 BPM, 4 beats, always
  playing), 2 `percussion` (2 s loop), 3 `bass` (2 s loop). Buses `music`,
  `sfx`; tempo 120 BPM / 4 beats; transport started at boot.
- One-shot events on the `sfx` bus: `coin` (0.16 s), `bumper` (0.22 s),
  `boost` (0.35 s), `goal` (0.95 s).

`audio_director.waka` keeps the base stem at gain 1.0 and fades percussion and
bass together to 1.0 (or back to 0.0) with
`sage.audio.stem_fade_quantized(stem, gain, 0.25, "next_beat")` whenever the
marble's speed exceeds 6 m/s or it is airborne. Element scripts call
`sage.audio.post_event(name)` after their state change commits, so each
successful coin/bumper/boost/goal produces exactly one sound.

If the host has no mixer bound, the audio bindings return
`WAKA_BIND_ERR_UNSUPPORTED` (never a silent no-op); with a mixer bound an
invalid 1-based stem handle returns `WAKA_BIND_ERR_ARGUMENT`. A mixer whose
capacity cannot hold the host's placeholder resources fails host boot with
`SAGE_ERR_AUDIO` deliberately.

## Tuning locations

| What | Where |
| --- | --- |
| Roll torque, air control, speed cap, jump speed, damping, ground probe, fall-out height | `scripts/marble_player.waka` constants at the top |
| Countdown/GO/message/boost timings, start pose, run policy, state fields | `scripts/course_manager.waka` constants and `state` fields |
| Per-element tuning (`radius`, `strength`, `cooldown_ticks`, `amplitude`, `period_seconds`, `marble_mass`) | component `@editable` fields in `scripts/course_elements.waka` |
| Camera pitch (0.47 rad ≈ 27°), distance, look height, follow rate, orbit rate, mouse sensitivity, base FOV (58°), FOV kick (+12° at 9 m/s), snap distance | `scripts/chase_camera.waka` constants at the top |
| Audio drive threshold (6 m/s), fade seconds (0.25), quantize mode (`next_beat`), stem ids | `scripts/audio_director.waka` constants at the top |
| HUD refresh rate (0.05 s), speed-bar quantization, labels | `scripts/hud_driver.waka`; styling/tree in `scripts/marble_hud.luau` |
| Placeholder clip synthesis, stem/event names and gains, tempo | `src/sage_host3d.c` (`host_synth_*`, `host_init_audio`) |
| Scene geometry, collider sizes, mass/friction/restitution, palette indices, GUID seed | `scenes/course_01.scene.json` |
| Named actions/axes and key/gamepad bindings | `src/sage_host3d.c` (`host_init_actions`) |
| Material palette (8 procedural PBR colors) and primitive meshes | `tools/sage_player3d.cpp` (`kPalette`, `player3d_init`) |
| Gravity / fixed step / entity budget | `sage_player3d.cpp` host config (1/60 s, default Jolt gravity) |

## Host, scene and binding contracts

### Fixed-tick ordering

`sage_host3d` owns the simulation stack (pack mount → manifest → packages and
scripts → S3 scene → ECS → Jolt → Waka → host services) and registers its
fixed-phase system **before** `sage_phys_world_bind` registers the physics
system. The Waka adapter is created with `register_fixed_system = 0` (manual
stepping only). Every fixed tick runs:

1. **Host system**: drain `sage_phys_contacts_poll` from the previous physics
   step on the owner thread and queue each event with
   `sage_waka_queue_contact`; then call `sage_waka_step` exactly once. Script
   intents (velocities, torques, impulses, body resets, camera pose/FOV,
   transforms, audio, events) therefore apply to the physics step of this same
   tick.
2. **Physics system**: Jolt integrates the step using those intents and writes
   dynamic poses back into the ECS transforms.

Contact reactions observed by scripts (`sage.phys.contact_count()` /
`sage.phys.contact(i)`) therefore affect the **next** fixed tick. A queued
contact is visible for exactly one `sage_waka_step`. No physics callback ever
enters the VM.

Contacts include speculative narrow-phase manifolds (negative penetration
depth within the solver's 2 cm margin): a fast impact can be fully resolved by
a speculative contact that bounces the body before it ever penetrates, so it is
reported with `separation_m > 0` and `applied_impulse_ns = 0` (impulse
estimation only runs for penetrating manifolds). `separation_m <= 0` means
actual penetration.

### Input sampling

Device input is sampled once per rendered frame through
`sage_host3d_sample_input`: it updates the host `SageActionMap` and binds the
sample to the Waka world. Held state and axes stay valid until the next sample.
Pressed/released edges are visible only to the **first** fixed tick after the
sample; further ticks in the same frame see held state but no edge, so one key
press triggers one jump or one restart even when a frame runs several fixed
ticks. Unknown action/axis names fail the binding with `NOT_FOUND`.

### Component attachment, packages and aliases

`app/manifest` lines beyond the slice-1 keys:

- `attach=<schema>:<module>:<tag>` — for every scene entity carrying `<tag>`,
  attach `<schema>` from `<module>`, spawn its `on_spawn` fiber and register its
  `on_fixed` hook (the host checks `sage_waka_schema_is_derived_from` for
  inheritance diagnostics and exposes `sage_waka_component_count`).
- `alias=<@name>:<module>` — runtime module alias resolution for `require`.
- `pkg/` assets are registered as lazy Luau package modules (`vname` is the
  path after `pkg/`, `.wak` renamed to `.luau`) and the 12 standard `@pkg/...`
  alias roots (`react`, `react-reconciler`, `react-ui`, `scheduler`, `shared`,
  …) are pre-registered with `sage_waka_register_module_container`, enabling the
  vendored React-Lua stack to load without filesystem access.

### Body reset, damping and filtered queries (native APIs)

`include/sage/sage_phys.h` adds (Jolt + Bullet parity):

- `sage_phys_body_get_state` — reads the live backend pose and both velocities.
- `sage_phys_body_reset(physics, entity, state, out_previous)` — staged,
  validated reset of a live **dynamic** body:
  1. validates physics/entity/body/live transform, finite values and a
     non-degenerate quaternion (normalized on write) before any mutation;
  2. captures the prior pose/velocities into `out_previous`;
  3. writes the real Jolt pose and both velocities and activates the body
     (wake policy: a reset body is always awake);
  4. synchronizes the ECS transform in the same call; outside a fixed phase
     the render-interpolation shadow snaps (teleport semantics), inside a
     fixed phase the intent is applied before the solver runs that tick;
  5. discards not-yet-polled contact events involving the entity so stale
     contacts cannot undo or re-trigger the reset.
  Failures leave the previous state intact; `SAGE_ERR_ARGUMENT` for invalid
  state or a non-dynamic body, `SAGE_ERR_INVALID_ENTITY` for stale handles,
  `SAGE_ERR_NOT_FOUND` without a live body, `SAGE_ERR_BUSY` only while the
  solver itself is executing (`in_step`); calls from `SAGE_PHASE_FIXED_UPDATE`
  script intents are legal. `sage_phys_body_set_velocity` uses the same guard.
- `sage_phys_body_set_damping` / `sage_phys_body_get_damping` — per-body
  linear/angular damping in `[0, 10]` (creation still defaults to zero).
- `sage_ecs_find_by_label` — resolves a scene-authored cold label to a live
  entity handle (scripts find `"marble"` without numeric GUID literals).
- `sage_phys_raycast_filtered` — the marble's grounded probe casts downward
  with `ignore = marble` so the caster's own collider is excluded.

### Moving platforms (kinematic bodies)

Kinematic bodies created from the scene follow their ECS transform through
`MoveKinematic(target, delta_time)` each physics step. A kinematic body pushes
dynamic bodies in its path and drags a resting sphere through friction (a free
sphere on a sliding belt translates in the belt direction with the rolling
coupling factor). `MovingPlatform` writes its ECS transform from the pure tick
function; `sage_marble_game_test` verifies both the carry and push behavior
natively through Jolt.

### Waka bindings added (catalog: 91 functions, 5 records, 14 modules)

- `sage.phys` (+11): `get_velocity`, `set_velocity` (write + undo),
  `apply_torque`, `apply_force_at_point`, `apply_impulse_at_point` (deferred),
  `set_damping` (write + undo), `get_body_state`, `reset_body` (write + undo),
  `raycast_filtered`, `contact_count`, `contact`; new records `Velocity`,
  `BodyState`, `Contact`.
- `sage.ecs` (+1): `find_by_label`.
- `sage.input` (new, 7): `action_down`, `action_pressed`, `action_released`,
  `axis`, `mouse_dx`, `mouse_dy`, `mouse_wheel`.
- `sage.camera` (new, 5): `set_pose` (write + undo), `set_fov` (write + undo),
  `get_position`, `get_target`, `get_fov`.
- `sage.render` (new, 2): `set_visible` (write + undo over
  `SAGE_RENDER_BINDING_HIDDEN`), `is_visible`.
- `sage.ui` (+2): `viewport_width`, `viewport_height` (host viewport set by
  `sage_host3d_set_viewport`).
- Waka runtime services: `sage_waka_set_input`, `sage_waka_set_camera`
  (host-owned `SageWakaCamera`), `sage_waka_queue_contact`,
  `sage_waka_set_viewport`, `sage_waka_component_attach` /
  `sage_waka_component_spawn` / `sage_waka_component_register_fixed` /
  `sage_waka_component_count` / `sage_waka_schema_is_derived_from`.
- Every write binding journals previous state in the adapter's LIFO undo log
  when a transaction is open; a failed `try` restores camera pose/FOV, the body
  pose, both velocities and damping, and render visibility.

`docs/reference/SAGE_BINDINGS.{json,md}` and `bindings/odin/sage.odin` were
regenerated from the same `fude bind` symbol index. Audio bindings fail with
`UNSUPPORTED` when no mixer is bound; invalid handles remain `ARGUMENT`.

### Cooked scene and manifest contract

- **Scene**: an S3 `SAGEBIN1` scene (`SAGE_ASSET_SCENE`) cooked by
  `sage_scene_cook` from a small JSON document and loaded through
  `sage_scene_deserialize`. Entities with transform + physics body get real
  Jolt bodies; labels/tags come from the scene. M35 `SAGEWRL1` managed worlds
  were considered and not used (they have no physics/render component path).
  Render primitives include the new cylinder generator
  (`sage_r3d_mesh_create_cylinder`, `shader_id = 3`).
- **Manifest**: `app/manifest` (`SAGE_ASSET_BLOB`) with `manifest_version=1`,
  `app_id`, `scene`, `spawn=`, `fixed=`, `attach=`, `alias=` lines. `--app-id`
  must match the manifest.
- **Scripts**: every `SAGE_ASSET_SCRIPT` under `scripts/` is loaded as a module
  named by its vpath (no extension) in dependency order (DEPS chunk), so
  `require("./name")` resolves; manifest hooks are spawned / registered fixed.
- **Presentation**: entities carrying a `SageRenderBinding` are drawn as
  procedural primitives; the retained `SageUiContext` is rasterized into the
  frame in both the GPU path (overlay callback after the 3D pass) and the
  headless Ink path. Transforms interpolate between the previous and current
  fixed-step views with `sage_ecs_interpolation()`.

## Tests and evidence

```sh
ctest --test-dir build -R 'sage_marble_slice_test|sage_marble_course_test' --output-on-failure
```

- `sage_marble_slice_test` (204 checks, no GPU): native reset
  validation/rollback/stale contact/wake/after-next-step checks, damping effect
  and validation, filtered layer/ignore raycasts, fixed-phase reset ordering;
  Waka input edge policy, camera validation and transaction rollback, contact
  next-tick visibility.
- `sage_marble_game_test` (5073 checks): native kinematic platform carry and
  push through Jolt; new binding semantics (`sage.render` visibility with
  transactional undo and `NOT_FOUND` for missing bindings, `sage.ui` viewport,
  audio `UNSUPPORTED`/`ARGUMENT` guards); then a scripted live-host scenario
  against the built pack: 33 entities / 7 modules / 4 spawns / 4 fixed hooks /
  22 attached components / 129 packages / audio resources; schema inheritance
  for all six subclasses; countdown lock (W+Space during 3-2-1 do nothing),
  digit labels 3→2→1→GO!; timer; move + hop; audio quiet-base vs
  airborne-quantized-fade RMS; coin one-shot/hide/duplicate guard; checkpoint
  claim + fall-out preserving time/coins with brief message; bumper radial
  impulse/one trigger/SFX; boost facing impulse/one trigger per contact/SFX;
  bridge plank oscillation; R reset of coins/visibility/marble/HUD widgets;
  repeated R during countdown with control recovery and stable fiber count; R
  during boost and during fall-out; goal once/frozen timer/summary until R,
  re-arm on R; and two complete scripted held-W runs finishing in ~14.2 s with
  ≥6 coins and deterministic replay.
- `sage_marble_course_test` (Python driver): reproducible 635,588-byte pack
  build with zero fude diagnostics (7 project modules + 129 React-Lua package
  modules), the slice test, the game test, headless player boot (all modules,
  components, audio and HUD rasterized incl. countdown digit), headless
  autoplay through all 7 phases, wrong-app-id rejection, and a GPU offscreen
  screenshot (Vulkan) checked for marble, floor, sky, 3D props and the retained
  HUD overlay with non-zero triangles.
- Live window trace (Vulkan, `play.sh --autoplay --frames 1205 --verbose`):
  1205 frames, 1201 fixed ticks, 1176 contacts queued, 22 components, 129
  packages, `audio_ok=1`, all seven autoplay phases including the frozen goal
  summary and R restart, 0 script failures.
- Headless HUD evidence: autoplay screenshot at frame 620 shows `SPEED 5.3
  M/S`, `GROUNDED`, `00:07.2`, `COINS 2/10`; at frame 1150 shows the frozen
  summary `COURSE COMPLETE! / TIME 00:15.4 / COINS 8/10 / BEST 00:15.4 (NEW
  BEST) / PRESS R TO RESTART`.
- Regression: the full CTest suite passed 81/81 after building `sage_sdk_zip`
  (including the regenerated Odin native smoke and the M36 catalog check).

## Known limits

- Only the Jolt physics backend was built and exercised here; the Bullet
  backend received mirror implementations for the native APIs but was not
  built or tested in this pass.
- The Ink GPU backend only renders the renderer's sky fallback plus the HUD;
  live 3D visuals need Vulkan or GL (`sage_player3d` prints the backend it
  selected).
- Audio resources are synthesized placeholder tones (procedural PCM loops and
  one-shots), not composed music or sound design; `audio_director` drives them
  through the standard mixer bindings so real clips can replace them without
  script changes.
- Grounding is a downward filtered ray from the marble centre; very steep
  edges near a ledge are approximated rather than swept.
- The HUD refreshes at 20 Hz (0.05 s) from committed state; the retained UI has
  no transactional undo adapter, so presentation updates are kept outside
  transactions in a suspended fiber.
- The best time is kept for the session only (no save file).
- `--autoplay` phase boundaries are expressed in rendered frames assuming the
  60 Hz fixed tick; on a host rendering far from 60 fps the trace still runs
  every phase but the fixed-tick timing differs.
- Speculative contacts are reported alongside penetrating ones; scripts that
  only want penetrating contacts should check `Contact.separation_m <= 0`.
