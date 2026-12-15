# MarbleCourse side-project handoff

**Baseline:** SAGE M36, `bd358ad62641414391d5a3eee495404e812d6f6d`, merged and
pushed to `main` on 2026-12-14. The main-checkout build, SDK bundle and 75 CTest
cases passed locally. Hosted/platform qualification is separate. MarbleCourse
itself has not been implemented or playtested.

**Direction:** build the game in Waka first, add reusable SAGE host operations to
the shared binding definitions, and regenerate the Odin declarations from that
same surface. Start with one playable marble. Complete the first playable slice
below before building the full course, HUD and adaptive audio.

## Target game

Deliver a standalone, beginner-readable, procedural 3D marble roller with app ID
`dev.sage.marble_course`, packaged as `Build/marble_course.sagepack` (SAGEPAK2).
Use boxes, spheres, generated meshes and procedural materials; require no external
3D art. Use SAGE's Jolt backend for actual rolling/collision simulation.

The full game should contain:

- A radius-0.5 m dynamic sphere, camera-relative WASD/arrow movement, grounded
  Space hop, and R restart.
- A spring-damped chase camera with roughly 25–30 degree pitch, Q/E or mouse
  yaw, and a modest speed-based FOV increase.
- A start pad/straightaway, bumper gauntlet, moving bridge, boost ramp/jump,
  narrow balance beam and goal gate, plus coins and checkpoints.
- A Waka `CourseElement` base component with `Bumper`, `BoostPad`,
  `MovingPlatform`, `Coin`, `Checkpoint` and `GoalGate` subclasses.
- `race`/`defer` countdown/run/restart lifetimes, consistent checkpoint/reset
  state, a React-Lua timer/coins/speed/status HUD, adaptive music and simple SFX.

Recommended default policy: R starts a fresh run, resetting the timer, coins,
checkpoint and obstacle state. Falling below `y = -10` briefly shows a fall-out
message, then restores the marble to the latest checkpoint with zero linear and
angular velocity while preserving that run's elapsed time and collected coins.
Goal completion freezes the timer and displays a summary until R. Document any
deliberate changes to this policy.

## Read these sources first

| Source | Purpose |
| --- | --- |
| [SAGE scripting contract](SAGE_SCRIPTING_CONTRACT.md) | Ownership, values, effects, transactions, scheduler and persistence limits. |
| [Binding reference](reference/SAGE_BINDINGS.md) / [catalog](reference/SAGE_BINDINGS.json) | Exact supported signatures and C metadata; currently 63 functions, two records and 11 modules. |
| [M36 implementation guide](M36_SCRIPTING_AND_GRAPHS.md) | Generation, packaging, tests, Odin scope and remaining qualification gates. |
| [`bindings/`](../bindings/) and [`src/sage_waka.c`](../src/sage_waka.c) | Shared IDL and first-party host implementation. |
| [`sage_waka.h`](../include/sage/sage_waka.h) | VM lifecycle, service injection, stepping, signals and debugging. |
| [`sage_phys.h`](../include/sage/sage_phys.h) / [`sage_phys_jolt.cpp`](../src/sage_phys_jolt.cpp) | Native rigid bodies, queries, velocity/force/torque and synchronization. |
| [`sage_render3d.h`](../include/sage/sage_render3d.h) | Native camera, material, procedural mesh and draw APIs. |
| [`sage_platform.h`](../include/sage/sage_platform.h) / [`sdl3_demo.cpp`](../examples/sdl3_demo.cpp) | Input/action mapping and desktop host integration. |
| [Content builds](M34_CONTENT_BUILDS.md) / [scenes and saves](M35_SCENES_AND_SAVES.md) | Cooked assets, stable identities, world lifetime and scene formats. |
| [`sage_waka_test.c`](../tests/sage_waka_test.c), [`sage_react_ui_test.cpp`](../tests/sage_react_ui_test.cpp), [`sage_vault_l4_ui_test.cpp`](../tests/sage_vault_l4_ui_test.cpp) | Existing language, native-record, UI and audio integration examples. |

On the development machine, existing sibling projects are `/Volumes/V93/waka`
and `/Volumes/V93/Vault`. Inspect Waka's `tools/waka_player.c` and `CMakeLists.txt`,
and Vault's `Scripts/build_vault.py`, `Scripts/lessons/01_player_move.waka`,
`Scripts/cove/` and `play.sh`. These paths are discovery hints; make the new
project's build scripts accept configurable SDK/tool locations.

Inventory worktrees, branches and stashes before starting. Preserve unrelated
work, reuse the landed M36 implementation, and do not reapply old preservation
stashes without checking what is already committed.

## Main gaps to close

| Gap | Current state | Required work |
| --- | --- | --- |
| Interactive 3D host | Standalone Waka's `waka_player_sdl` is a software-rendered **2D micro-player** with `Entity2D`, tile collision and private host bindings. Its target links `waka_rt` and SDL3, not SAGE's Jolt/3D engine. | Provide a SAGE-backed 3D player/host owning the ECS, Jolt, renderer, input, UI, audio and Waka services. Preserve Vault's existing behavior. |
| Input and camera bindings | Native input/actions and `SageCamera3D` exist. The M36 catalog has no input, camera or rendering module. | Expose named movement/jump/restart/orbit actions, mouse deltas, camera pose/target/FOV and required render controls through reviewed bindings. |
| Scene, geometry and presentation | Native box/sphere/plane generators and mesh submission exist. There is no established 3D `.waka` scene-declaration DSL in this setup. | Select a cooked scene format and loading contract; expose or cook primitive meshes/materials, visibility and entity construction as needed. Generate ramps/cylinders explicitly where no primitive helper exists. |
| Rolling body control | First-party physics bindings expose raycast, overlap wait and deferred impulse. Native C APIs additionally support body registration, linear/angular velocity, torque and force-at-point. | Bind the missing body controls and contact/trigger observations. Expose useful damping controls; current Jolt body construction sets linear/angular damping to zero. |
| Grounding and moving platforms | Native filtered queries and kinematic-body synchronization exist, but the game-facing surface is incomplete. | Ground queries must exclude the marble's own collider. Expose kinematic targets and validate that the bridge carries/pushes the marble through Jolt. |
| Physical respawn/reset | Existing transactional transform writes update ECS. Dynamic Jolt poses are not teleported merely by writing that transform. | Add a native body-state/reset operation covering actual Jolt pose and both velocities, ECS synchronization and activation/interpolation policy. Integrate failure/undo semantics explicitly. |
| Audio resource setup | Adaptive fades exist, but loading/registering stems and sounds remains host work. Missing/invalid stem handles are not a universally guaranteed no-op. | Register real/procedural/silent placeholder resources or gate calls on availability. Emit SFX and presentation only after successful state changes. |
| Odin coverage | Generated `sage.odin` declares the same 63 scripting host adapters, requiring a real SAGE/Waka host context. | Extend metadata or add a small reviewed native bootstrap layer for broader engine use. Regenerate shared declarations as bindings grow. |

Vault's private `sage.input`, `sage.ecs.get_pos`, `move_and_slide`, sprite/tile
helpers and overlap-enter/exit functions are not the M36 first-party interface.
Do not copy those calls into the 3D project and assume the generated digest or
native ABI matches. M36's first-party `await_overlap` returns no entrant value;
define an explicit contact/trigger observation or event protocol for this game.

## Implementation order

### 1. Establish the host, scene and binding contract

Choose where the new desktop host lives and how it launches from MarbleCourse.
The intended interface is `--pack`, `--scene`, `--app-id` and `--verbose`; implement
and test that interface in the selected 3D host. Do not point `play.sh` at the
current 2D executable and claim 3D support. If retaining the `waka_player_sdl`
name, preserve/test its existing Vault mode explicitly.

Create/bind the ECS and Jolt world, rendering device/3D renderer, input/action map,
audio mixer, UI context and `SageWakaWorld`. Define ownership and orderly shutdown.
Keep the compiler/analyzer in desktop build tools; ship compiled SAGEWAK1 scripts.

Choose S3 SAGEBIN1 scenes or M35 managed worlds deliberately. M35 SAGEWRL1 and
Vault's 2D WRLD payload are not interchangeable formats. Document native component
registration and runtime service rebinding. `project.toml` and
`scenes/course_01.waka` are proposed authoring conventions, not proof of a working
loader. If using a Waka scene module, define its returned data schema and cooker;
otherwise use the existing supported authoring/cooked-scene path.

Add generic C99 engine operations where needed, then corresponding `.wakabind`
definitions, adapters, effects, diagnostics and conformance coverage. Treat any
names proposed by the game brief as requirements to design, not existing APIs.
Follow the contract's version/ownership rules and regenerate the digest, symbol
index, readable/JSON reference and Odin file. Preserve SAGE's local M36 Waka
extensions when considering a sibling Waka/vendor sync.

**Gate:** a packaged scene boots in the selected 3D host, displays one procedural
floor and sphere, and runs a Waka lifecycle function against the real SAGE world.

### 2. Complete one playable marble before expanding the course

Implement camera-relative roll control and a grounded hop, with tunable sphere
mass, friction, restitution and damping. Use actual Jolt forces/torque/impulses,
not scripted position increments or Vault's 2D collision helper. Read velocities
from physics for speed/FOV/audio decisions.

Implement the follow camera, yaw orbit, pitch and modest FOV kick. Sample input
once, keep held/pressed semantics explicit, and define the fixed-tick ordering
between script intents, physics and contact delivery. Step Waka and physics once
per fixed tick; do not combine automatic Waka registration with manual stepping.
Queue contact/trigger notifications for the VM owner thread rather than entering
the VM from a physics callback. Specify whether reactions affect this or the next
tick and test that behavior.

Implement R and fall-out respawn at the start pad, then add a checkpoint. Define
and test a generic native body reset that:

1. Validates the live entity/body, destination and requested state before mutation.
2. Captures whatever state its rollback policy promises to restore.
3. Updates the actual Jolt pose and linear/angular velocities, then synchronizes
   ECS and render interpolation without an intervening simulation step.
4. Applies a documented wake/sleep policy and clears or invalidates stale
   contacts/gameplay intents that could immediately undo the reset.
5. Leaves the previous state intact on failure or restores the captured state
   according to the declared transaction contract.

`@transacts` is an effect annotation, not an automatic transaction around an
entire function. Use the runtime's transaction protocol and native undo hooks,
or a validated staged operation with explicit commit semantics. A coin/timer
journal plus an ECS-only transform write is insufficient to reset a Jolt body.

**Gate:** demonstrate movement, rolling collision, hop, orbit, R and repeated
fall-out/checkpoint respawn in a live window. Pose and both velocities remain
correct after the next physics step; no extra jump is granted while airborne.
Record this evidence before proceeding to the full course.

### 3. Build the course and Waka inheritance hierarchy

Add the five course sections in order: straightaway, bumper gauntlet, moving
bridge, boost ramp/jump, then narrow beam/goal. Use color-coded procedural
materials and readable geometry. A rotated box can supply a ramp; generated
vertex data can supply cylinders. Match visual and collision geometry.

Implement the `CourseElement` subclasses with clear spawn, fixed-update,
interaction and reset responsibilities. Bumpers apply radial impulses, boost
pads apply facing-relative impulses, moving platforms use kinematic bodies,
coins hide after one collection, checkpoints update the spawn state, and the
goal completes exactly once. Keep durable entity/asset identities separate from
runtime handles.

**Gate:** each element works alone, resets correctly and works in the assembled
course. Verify duplicate trigger notifications cannot award repeated coins or
complete a run twice.

### 4. Add the run lifecycle, HUD and audio

Implement the 3-2-1-GO countdown, input lock, timer, coin total and win/restart
loop. Use `race` for competing run/restart lifetimes and `defer` for cleanup of
locks, boosts and temporary effects. Cancel the old run's fibers/temporary state
before starting a new one. Repeated R during countdown, boost, fall-out and goal
must not leave controls locked or old tasks affecting the next run.

Build a React-Lua HUD showing timer (`MM:SS.d`), coin total, speed/bar, countdown,
fall-out message and completion summary. Derive the HUD from committed game
state. Current retained UI mutations have no undo adapter and are rejected in
open transactions; update presentation outside speculative state changes.

Register/validate audio resources in the host. Keep the base layer running and
fade percussion/bass in above 6 m/s or while airborne using quantized fades.
Guard missing stems or register placeholder clips; do not silently ignore invalid
handle errors. Add coin, bumper, boost and goal sounds after successful gameplay
updates. Procedural SFX are suitable for this example.

**Gate:** interruption/restart leaves correct timer, coins, bodies, HUD and audio,
with no duplicate sounds, orphaned widgets or surviving previous-run effects.

### 5. Finish packaging, verification and the developer-facing example

Keep project gameplay code small and readable. A suggested layout is:

```text
MarbleCourse/
  project.toml                    # proposed; select/implement a supported manifest
  scenes/course_01.waka           # proposed authoring module; define the cooker
  scripts/
    marble_player.waka
    chase_camera.waka
    course_elements.waka
    course_manager.waka
    hud.waka
    audio_director.waka
  build_marble.py
  play.sh
  Build/marble_course.sagepack
```

Use configurable tool/SDK paths, stable GUIDs, deterministic procedural inputs
and matching compiler/runtime digests. Cook scripts to SAGEWAK1, then package
them and the supported cooked scene/resources in SAGEPAK2. Launch with
`--scene scenes/course_01 --app-id dev.sage.marble_course`. Make the build and
launcher resolve their own project root rather than depend on the caller's cwd.

Use the actual `fude` CLI and supported package aliases. When passing a digest,
include its directory as a source root and use its virtual relative path; do
not assume an arbitrary absolute digest path is accepted. Inspect JSON
diagnostics so the requested zero-warning gate checks warnings as well as the
process exit status.

## Completion checklist and evidence

- [ ] All project `.waka` modules pass `fude check` with zero errors/warnings
  against the matching generated bindings and package aliases.
- [ ] `build_marble.py` produces a fresh pack reproducibly, and `play.sh` boots
  that pack in the real 3D host without an external 3D asset dependency.
- [ ] A live playthrough demonstrates all five sections, every element type,
  checkpoints, grounded hop, fall-out respawn, win summary and replay via R.
- [ ] Focused native tests cover stale handles, invalid reset input, real body
  pose/velocity restoration after another physics step, the promised rollback
  behavior, filtered grounding and kinematic-platform interactions.
- [ ] Script/input traces cover repeated restart during countdown/boost/fall-out,
  duplicate pickup/goal notifications and old-fiber cancellation.
- [ ] Missing-audio resources are handled deliberately; present resources fade
  and trigger correctly. HUD/presentation stays consistent with committed state.
- [ ] Relevant SAGE regression/SDK tests pass. Add the new physics/host/binding
  cases to CTest; retain compiler, SDK and test evidence for the claimed host.
- [ ] Odin declarations regenerate cleanly. If the expanded ABI is claimed for
  Odin, compile/run its native layout and live-call smoke; declarations alone do
  not establish lifecycle, scheduler or transaction support.
- [ ] Deliver a short README with exact build/launch commands, controls, tuning
  locations, known limits, API additions and test/playthrough evidence.

Record exact revisions, backend/platform, commands and outcomes. Compiler success
and a pack file are not evidence that the 3D game is playable. Keep cross-platform
and strict zero-stdio archive qualification claims aligned with the open M36
gates; this side project does not close those gates automatically.

## Ownership of changes

**SAGE repository:** generic native body/reset/damping APIs, service bindings,
3D host integration where appropriate, shared IDL/catalog/Odin generation and
engine regression tests. Document the fixed-tick, contact and reset contract.

**MarbleCourse project:** procedural course data, Waka gameplay/components, HUD,
audio policy, cooker/launcher, input traces and playable-example documentation.

**Sibling Waka repository:** only changes actually required by its maintained
runtime/tools. Existing language features already cover the requested Waka
showcase. Coordinate any shared runtime fixes rather than replacing SAGE's
vendored integration or maintaining incompatible private `sage.*` APIs.

The first developer deliverable is the working sphere/floor/camera/reset slice
and its binding tests. Expand that verified foundation into the complete game.
