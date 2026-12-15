# M37: 3D gameplay host and the MarbleCourse project

This pass implements handoff steps 1–5 of
[`MARBLE_COURSE_HANDOFF.md`](MARBLE_COURSE_HANDOFF.md): the 3D host, cooked
scene and binding contract; one playable marble; and the complete course
(five sections, `CourseElement` hierarchy, `race`/`defer` run lifecycle,
React-Lua HUD, adaptive audio, packaging and verification). The game-side
details, tuning locations, commands and evidence live in
[`MarbleCourse/README.md`](../MarbleCourse/README.md); this note records the
engine-side contract.

## What was added

| Area | Change |
| --- | --- |
| Native physics | `SagePhysBodyState`, `sage_phys_body_get_state`, `sage_phys_body_reset`, `sage_phys_body_set_damping`/`get_damping` in `sage_phys.h` (Jolt implementation + Bullet mirror). `sage_phys_body_set_velocity` rejects only while the solver's own fixed system executes (`in_step`), so `SAGE_PHASE_FIXED_UPDATE` script intents may use it. Jolt contact recording now also reports speculative manifolds (see below). |
| ECS | `sage_ecs_find_by_label` resolves cold outliner labels to live handles; `SAGE_RENDER_BINDING_HIDDEN` flag for render visibility. |
| Renderer | `sage_r3d_mesh_create_cylinder` (Y-axis unit cylinder, sides + caps); procedural `shader_id = 3` in the player and scene cooker. |
| Waka runtime | `SageWakaCamera` + `sage_waka_set_camera`; `sage_waka_set_input`; `sage_waka_queue_contact`; single-tick pressed/released edge policy; contact snapshot published per `sage_waka_step`; `sage_waka_set_viewport` (UI viewport size); component lifecycle `sage_waka_component_attach` / `_spawn` / `_register_fixed` / `sage_waka_component_count` / `sage_waka_schema_is_derived_from`; lazy Luau package containers (`sage_waka_register_module_container`) and module aliases (`sage_waka_add_module_alias`); undo journal extended to velocity, damping, body reset, camera pose/FOV and render visibility; audio bindings return `UNSUPPORTED` when no mixer is bound (invalid handles stay `ARGUMENT`). |
| Bindings (IDL) | `bindings/phys.wakabind` +11 functions and 3 records (`Velocity`, `BodyState`, `Contact`); `bindings/ecs.wakabind` +`find_by_label`; new `bindings/input.wakabind` (7), `bindings/camera.wakabind` (5), `bindings/render.wakabind` (2: `set_visible` write+undo, `is_visible`); `bindings/ui.wakabind` +`viewport_width`/`viewport_height`. Catalog: **91 functions, 5 records, 14 modules**. Reference JSON/Markdown and `bindings/odin/sage.odin` regenerated from the same `fude bind` symbol index. |
| Host core | `include/sage/sage_host3d.h` + `src/sage_host3d.c`: pack mount, `app/manifest` (`spawn`, `fixed`, `attach`, `alias`), dependency-ordered `scripts/` module load, `pkg/` package module registration with the 12 standard `@pkg/...` aliases, S3 scene load, world/Jolt/Waka ownership, named actions, explicit fixed-tick order, contact draining, component attachment by scene tag, camera state, procedural placeholder audio resources (3 music stems + 4 SFX events on a host-owned `SageAudioMixer`, `on_audio` event callback), UI viewport. Pure C99, no window/GPU dependency. |
| Desktop shell | `tools/sage_player3d.cpp` → `sage_player3d --pack --scene --app-id --verbose` (+ `--frames`, `--backend`, `--headless`, `--screenshot`, `--autoplay`). SDL3 + SageRender3D; Vulkan→GL→Ink fallback; procedural unit box/sphere/plane/cylinder meshes, an 8-color palette and `sage_ecs_interpolation()`; retained UI overlay rendered on the GPU path (`sage_ui_init_gpu`/`sage_ui_render_gpu` via overlay callback, shaders `shaders/ui.vert`/`ui.frag`) and rasterized over the Ink frame on the headless path; GPU offscreen readback for screenshots. |
| Scene cooker | `tools/sage_scene_cook.cpp` → JSON scene document to canonical S3 `SAGEBIN1` scene through the ECS component API (labels, tags, transform, physics body, render binding). Exact `uint64_t` parsing for `guid_seed` values above 2⁵³ and `"cylinder"` render primitives. |
| Pack tooling | `sage_pack --script <vpath> <file.wak>` exposes the existing `sage_pack_add_script` library call. |
| Project | `MarbleCourse/` (project.toml, 33-entity scene, 6 Waka modules + React-Lua HUD + declaration stub, `build_marble.py` compiling 129 React-Lua modules in package mode, `play.sh`, README). |
| Tests | `tests/sage_marble_slice_test.c` (native reset/damping/queries + binding semantics, 204 checks), `tests/sage_marble_game_test.c` (native kinematic carry/push, new binding semantics and the scripted live-host full-game scenario, 5073 checks), `tests/test_marble_course.py` (reproducible build, slice/game tests, headless boot+HUD, headless autoplay, app-id, GPU screenshot); all wired into CTest. `tests/sage_phys_audio_test.c` updated for speculative contact events. |

## Contracts

### Fixed-tick order

The host registers its fixed-phase system before `sage_phys_world_bind`
registers the physics system, and creates the Waka adapter with
`register_fixed_system = 0`. Each fixed tick:

1. host system: drain `sage_phys_contacts_poll` (owner thread, never inside a
   physics callback) → `sage_waka_queue_contact` → `sage_waka_step` once.
   Script intents (including `MovingPlatform` ECS transform writes that feed
   `MoveKinematic`) apply to this tick's physics step.
2. physics system: Jolt integrates and writes dynamic poses to ECS transforms.

Contacts produced by physics step N are visible to scripts on step N+1 only;
contact reactions take effect on the tick after that. Queued contacts are
visible for exactly one step.

### Contact reporting (speculative manifolds)

Jolt calls the contact listener for speculative manifolds (negative penetration
depth inside the solver's speculative margin). A fast impact can be resolved
entirely through one such manifold — the body bounces before ever penetrating —
so the Jolt recorder publishes them too instead of dropping negative-depth
manifolds. `SageContactEvent::separation_m = -penetration` is therefore `> 0`
for a speculative gap and `<= 0` for penetration; `applied_impulse_ns` is only
estimated for penetrating (non-sensor) manifolds and is 0 for speculative ones
and sensors. The Bullet backend already reported distance-based separation.

### Body reset

`sage_phys_body_reset(physics, entity, state, out_previous)` validates the
live entity/body/transform, finite values and a non-degenerate quaternion
(normalized) before any mutation; captures prior pose/velocities when asked;
writes the real Jolt pose and both velocities; activates the body (wake policy:
a reset body is always awake); synchronizes the ECS transform in the same call
(render-interpolation shadow snaps outside a fixed phase); discards queued
unpolled contact events involving the entity. Failures leave state intact.
`@transacts` scripts that call `sage.phys.reset_body` (or `set_velocity`,
`set_damping`, camera writes, render visibility) journal previous state; a
failed `try` restores it. Returns `ARGUMENT` (invalid state / non-dynamic
body), `INVALID_ENTITY` (stale handle), `NOT_FOUND` (no live body), `BUSY`
(solver executing).

### Kinematic bodies

Kinematic bodies follow their ECS transform through `MoveKinematic(target,
delta_time)` each physics step. The solver uses the resulting kinematic
velocity for contacts: a kinematic block pushes a dynamic sphere in its path
and a sliding kinematic surface drags a resting sphere through friction.
`sage_marble_game_test` verifies carry (sliding platform) and push (block
sweeping into a resting sphere) natively, plus `MovingPlatform`'s deterministic
tick-driven transform in the host scenario.

### Components, packages and aliases

- Manifest `attach=<schema>:<module>:<tag>` attaches a Waka component to every
  scene entity carrying `<tag>`, spawns `<module>:on_spawn` for it and
  registers `<module>:on_fixed` with the component proxy as `self`. Modules
  returning a table of schemas (one base + subclasses) resolve the schema table
  by name; `sage_waka_schema_is_derived_from` reports inheritance.
- Manifest `alias=<@name>:<module>` resolves runtime aliases; compile-time
  checking may use a declaration stub (MarbleCourse's `@hud`).
- `pkg/` assets become lazy Luau package modules; `vname` is the path after
  `pkg/` with `.wak` renamed to `.luau`. Standard `@pkg/...` roots include
  `shared/init.luau`, `scheduler/init.luau`, `react/init.luau`,
  `react-reconciler/init.luau`, `react-ui/init.luau`. `SAGE_HOST3D_MAX_PACKAGES`
  is 256 (the MarbleCourse pack registers 129 package modules).

### Audio resources

The host registers procedural placeholder PCM on its mixer at boot: buses
`music`/`sfx`; stems `base`/`percussion`/`bass` (2 s loops, 120 BPM, 4 beats;
base audible, percussion/bass silent); one-shot events `coin`, `bumper`,
`boost`, `goal`; transport started. Scripts post SFX by name through
`sage.audio.post_event(name)`; the host resolves the event and counts
emissions (`audio_events_emitted`). If the host has no mixer, audio bindings
return `WAKA_BIND_ERR_UNSUPPORTED`; with a mixer, invalid stem/bus/event
handles return `WAKA_BIND_ERR_ARGUMENT`. A supplied mixer too small for the
placeholder resources fails boot deliberately with `SAGE_ERR_AUDIO`.

### Render visibility and UI viewport

`sage.render.set_visible(entity, visible)` toggles `SAGE_RENDER_BINDING_HIDDEN`
and journals the previous flag in the transaction undo log; a missing render
binding is `NOT_FOUND`. Entities with the hidden flag are skipped by the
player's render submission (`coin` pickup hides the coin; the next run's reset
shows it again). `sage.ui.viewport_width()/viewport_height()` report the size
last set through `sage_host3d_set_viewport` (the player sets it each frame from
the framebuffer/ink size before `sage_ui_update`).

### Scene, manifest and presentation

S3 `SAGEBIN1` scenes are the cooked scene format (`SAGE_ASSET_SCENE`, loaded by
`sage_scene_deserialize`); M35 `SAGEWRL1` was not selected. `app/manifest`
(`SAGE_ASSET_BLOB`) supplies `app_id` (checked against `--app-id`), `scene`
(diagnostic), `spawn=`, `fixed=`, `attach=` and `alias=` entries.
`SAGE_ASSET_SCRIPT` entries under `scripts/` are loaded as modules named by
vpath in DEPS dependency order. `SageRenderBinding.shader_id` selects the
procedural primitive kind (0 box, 1 sphere, 2 plane, 3 cylinder), `material_id`
the palette entry and transform scale the visual size.

## Verification

Commands are listed in the README. The slice tests cover stale handles,
invalid reset input, real pose/velocity restoration after another physics
step, rollback of a failed transaction, filtered grounding, kinematic carry
and push, render/viewport/audio binding guards, and the full scripted host
scenario (component hierarchy, countdown lock, timer, coins, checkpoints,
fall-out policy, bumper/boost/planks/goal, repeated R during countdown, boost,
fall-out and the frozen summary, old-fiber cancellation, HUD rasterization,
adaptive audio stems, and two complete held-W course runs).
Live-window evidence: Vulkan backend, 1205-frame autoplay trace covering
countdown, roll, hop, goal summary, orbit and restart (1201 fixed ticks, 1176
contacts queued, 0 script failures). Local run (2026-12-14, baseline
`a570a38`, branch `claude/marble-course-slice1`): full CTest suite 81/81,
`sage_marble_slice_test` 204 checks, `sage_marble_game_test` 5073 checks,
reproducible 635,588-byte pack, regenerated Odin smoke passed. Details and
hashes are in
`qualification/m37-marble-course-evidence-2026-12-14.json`.
