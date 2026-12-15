# SAGE

SAGE (Sumi Advanced Game Engine) is an early-stage C/C++ game engine built from
Eshi's shader and rendering engine, with a small data-oriented core, Jolt
physics (with optional Bullet3 fallback), and adaptive audio. The architecture
and direction come from
[SEED.pdf](resources/internal/SEED.pdf). The long-range milestone plan lives in
[docs/ROADMAP.md](docs/ROADMAP.md).

Gameplay scripting uses Waka with a separately versioned
[SAGE host contract](docs/SAGE_SCRIPTING_CONTRACT.md) and
[generated binding reference](docs/reference/SAGE_BINDINGS.md). M36 also supplies
[typed gameplay graph tooling](docs/M36_SCRIPTING_AND_GRAPHS.md) and generated
[Odin foreign declarations](bindings/odin/sage.odin) for the scripting host adapters.

The [MarbleCourse developer handoff](docs/MARBLE_COURSE_HANDOFF.md) describes the
3D host/binding gaps and the implementation sequence for the Waka marble-roller
side project.

## Current setup

- `vendor/eshi/` contains the Eshi source snapshot used as the rendering base.
- `vendor/libsumi/` contains the math library required by Eshi.
- `vendor/Jolt/` is the Jolt Physics submodule used as the default `sage_phys`
  backend (`-DSAGE_PHYSICS_BACKEND=JOLT`).
- `vendor/bullet3/` contains only Bullet3's `LinearMath`, `BulletCollision`,
  and `BulletDynamics` modules and remains available via
  `-DSAGE_PHYSICS_BACKEND=BULLET`.
- `vendor/miniaudio/` contains the vendored `miniaudio` C audio library
  (built in custom-sink / `MA_NO_DEVICE_IO` mode on KUMO / NIMBUS).
- `vendor/cgltf/` contains the vendored `cgltf` glTF 2.0 parser used by the
  offline `sage_pack` tool.
- `vendor/README.md` records upstream revisions, license names, and vendoring
  notes.

The first SAGE core slice is in [sage_ecs.h](include/sage/sage_ecs.h) and
[sage_ecs.c](src/sage_ecs.c), built as the C99 `sage_ecs` target. It defines
meters, seconds, radians, a right-handed +Y-up world, generational entity
handles, and dense pools for transforms, render bindings, physics bodies, and
audio triggers. The scheduler runs input, zero or more fixed updates, events,
and rendering in that order; systems within a phase run in registration order.

`sage_platform` ([sage_platform.h](include/sage/sage_platform.h)) defines SAGE's
OS-independent C99 HAL (`SagePlatformOps`, `SageAllocator`, memory/VMO and
scoped-stdio `SageVfs`, `SageInput` + rebindable `SageActionMap`, and the
deterministic `sage_app` loop), paired with `sage_jobs` (`pthread` dynamic-chunk
worker pool driving 32×32 tile shading in `sage_renderer` without requiring
OpenMP) and `sage_profile` (structured logger + Chrome Trace JSON profiler).
`sage_platform_sdl3` implements the desktop SDL3 host; `examples/sdl3_demo.cpp`
contains only game setup and systems. Eshi's existing upstream host remains SDL2.

`sage_audio` is a C mixer for caller-owned float PCM clips. It supports a shared
music transport for looping stems, parameter-linked stem gains, bus fades,
one-shot named events, ECS audio-trigger helpers, and material-tag contact
profiles with cooldowns. `sage_audio_sdl3` feeds the mixer to an SDL3 playback
stream; lock the device around game-thread changes to mixer state while its
callback is running.

The SDL3 reference scene uses `sage_phys` (Jolt by default, or Bullet when
configured with `-DSAGE_PHYSICS_BACKEND=BULLET`) for the ball, paddle, and arena
walls, then routes contact impulses through those profiles to short impact
sounds. Controls and CLI flags:

- `W` / `S`, `Up` / `Down`, or gamepad left stick / D-pad: move the paddle
  (mapped via `SageActionMap`, stepped in `SAGE_PHASE_FIXED_UPDATE`, and
  interpolated for display)
- `V`: toggle V-Sync at runtime (on by default; pass `--no-vsync` to start off)
- `I`: toggle render-transform interpolation
- `F3`: toggle the on-screen frame-time / simulation-step overlay
- `Escape`: exit
- `--backend=<auto|vulkan|gl|ink>`: select the `sage_gpu` rendering tier
  (default `auto`: tries zero-copy Vulkan 1.2, then OpenGL 3.3 / GLES 3.1, then CPU Ink)
- `--pack-dir=<dir>`: directory containing `demo.sagepack` (loaded through `SageVfs`)
- `--render-scale=<0.1..2.0>`: scale the internal Ink framebuffer relative to
  the letterboxed 16:9 viewport
- `--workers=<0..64>`: override background worker thread count (`0` runs inline)
- `--bench-seconds=<N>`: run for `N` seconds, print timing stats, and exit

`sage_render3d` ([sage_render3d.h](include/sage/sage_render3d.h)) provides
SAGE's M4 tile-friendly 3D PBR renderer over `sage_gpu` and `sage_asset`
(`SAGEPAK2`): 6-plane frustum culling, compact GPU instancing, `SAGEMSH2` mesh
upload + procedural primitives, metallic-roughness Forward+ PBR with `D32_FLOAT`
3×3 PCF sun shadows and dynamic point lights, single-pass HDR post-processing
(bloom, ACES/AgX tonemapping, grading, vignette), immediate-mode 3D debug draw
(lines, AABBs, rays, grid, Jolt physics wireframes), persistent `VkPipelineCache`
hooks, and automatic `SAGETEX1` `mip_bias` VRAM budget management.

`sage_sky` ([sage_sky.h](include/sage/sage_sky.h)) adds SAGE's M5 volumetric
sky, 24-hour timecycle, and dynamic weather engine (`SAGEBIN1` `config/timecycle`,
`GLOBAL`/`URBAN`/`COASTAL` regional modifiers, quarter-res raymarched volumetric
clouds over a baked 32³ value/Worley atlas (legacy v1) + `SAGETEX1` `CloudMapA`/`CloudMapB`,
bilateral upsample, PBR cloud ground shadows, branching lightning, wet-surface
physics friction, and multi-stem `SAGEAUD1` QOA wind/rain/thunder audio).

`sage_vehicle` ([sage_vehicle.h](include/sage/sage_vehicle.h)) and the M6
`sage_phys` expansion add hinge/slider/cone-twist/6-DOF spring constraints,
compound/convex-hull/triangle-mesh/heightfield shapes, collision layer/mask
filtering, sphere/capsule sweeps, sphere/AABB overlaps, a kinematic character
controller, a Pacejka raycast vehicle with wet/dry `SageWeatherState` grip and
QOA engine/skid telemetry, and NIMBUS SDK build-id stamping
([sage_build_info.h](include/sage/sage_build_info.h)) on NIMBUS cross-builds.

`sage_anim` ([sage_anim.h](include/sage/sage_anim.h)) delivers SAGE's M7
skeletal animation, IK, and Active Ragdoll subsystem: glTF-compatible skeleton
descriptors and 4-weight linear-blend skinning, `SAGEANM1` smallest-3 16-bit
quaternion + 16-bit range-quantized translation clips (virtual/physical split),
1D/2D blend spaces, layered state machines with joint-masked overlays,
root-motion extraction, analytical two-bone IK (uneven-terrain raycast foot
placement & hand reach), clamped look-at, and an articulated Active Ragdoll
controller (`ACTIVE`, `STUMBLE`, `LIMP`, `GET_UP`), alongside KUMO GPU contract
readiness ([sage_platform_kumo.h](include/sage/sage_platform_kumo.h)).

`sage_audio` ([sage_audio.h](include/sage/sage_audio.h)) and `sage_radio`
([sage_radio.h](include/sage/sage_radio.h)) complete M8 Audio Parity:
demand-paged `SAGEAUD1` QOA and `miniaudio` streaming decoders, 3D
spatialization (distance curves, stereo panning, Doppler), priority voice
stealing, physics raycast occlusion + low-pass filtering, 4-line Hadamard FDN
reverb zones, sample-accurate bar/beat-quantized stem transitions & stingers,
and a `SAGEBIN1` + `SageSky` synchronized in-vehicle radio scheduler.

`sage_rt` ([sage_rt.h](include/sage/sage_rt.h)) and `sage_denoise`
([sage_denoise.h](include/sage/sage_denoise.h)) deliver M8.5 Compute RHI,
Decoupled Hybrid Ray Tracing, and SVGF Reconstruction: Mali-G610 Valhall-tuned
8×8 Vulkan Compute SW-BVH/SDF tracing (`SAGESDF1`), a deterministic `sage_jobs`
CPU BVH/SDF oracle, motion-vector temporal + à-trous SVGF denoising (CPU &
Vulkan Compute), RK3588 NPU 8-byte/pixel INT8 feature tensor packing, and
pluggable `SageRayTracerOps` / `SageDenoiserOps` vtables ready for M13 hardware
RT (Immortalis-G720, Metal 3, CUDA/OptiX) and NPU offload.

`sage_stream` ([sage_stream.h](include/sage/sage_stream.h)) delivers M9
Open-World Streaming & LOD: async multi-kilometer spatial cell streaming over
`SageJobPool` and nested `.sagepack` sub-packs within flat RAM/VRAM budgets,
multi-tier LOD0..LOD2 + horizon HLOD clusters, per-cell `SAGESDF1` RT proxies,
MLO-style interior room & portal occlusion volumes, 6-plane frustum + 64×36
software Hi-Z occlusion culling, and continuous heightfield terrain with ASTC
splat maps and matching Jolt/Bullet heightfield physics tiles.

`sage_ai` ([sage_ai.h](include/sage/sage_ai.h)) delivers M10 AI, Navigation &
Ambient Population: pure-C99 navmesh baking with area-cost zones, binary-heap A*
+ string-pulling smoothing, RVO crowd local avoidance, sight-cone + `sage_phys`
LOS & audio stimulus perception, data-oriented `SageUtilityTree` evaluation, and
cell/radius-coupled ambient pedestrians & signaled lane-graph traffic reacting
to horns, collisions, and `SageWeatherState` (`sage_city_demo`).

`sage_script` ([sage_script.h](include/sage/sage_script.h)), `sage_ui`
([sage_ui.h](include/sage/sage_ui.h)), and `sage_seq`
([sage_seq.h](include/sage/sage_seq.h)) deliver M11 Gameplay Scripting, UI &
Cinematics: a pure-C99 bytecode VM with 64-bit `XXH64` hash-dispatched natives,
cooperative fibers (`yield` / `wait` / `wait_event`), and VFS hot reload; a
retained HUD/menu/radar/inspector layer batching SDF glyph text and quads into a
single `sage_gpu` draw call; and a multi-track timeline sequencer with
`XXH64`-verified `SAGEBIN1` deterministic checkpoints (`sage_mission_demo`).

`sage_vfx` ([sage_vfx.h](include/sage/sage_vfx.h)) and the unified Reference
Sandboxes (`sage_sandbox_demo` on desktop, `sage_sandbox_kumo` on KUMO/RK3588)
deliver M12 VFX, Water, Destruction & Custom-OS Bring-Up: compute/instanced
particles (rain, tire smoke, sparks, splashes, debris), projected decals,
buoyant multi-wave water with Archimedes buoyancy/drag, pre-fractured
rigid-body destruction, and `sage_platform_kumo_ink_create()` golden-frame
CRC32 bring-up on `relibc`/KUMO.

`sage_rt_hw` ([sage_rt_hw.h](include/sage/sage_rt_hw.h),
[sage_npu_contract.h](include/sage/sage_npu_contract.h)) completes M13
Hardware RT Backends & RK3588 NPU Denoising behind M8.5's `SageRayTracerOps` /
`SageDenoiserOps` vtables: Arm Immortalis-G720 / Desktop Vulkan
`VK_KHR_ray_query` (SPIR-V 1.4 packed offline in `demo.sagepack`), native Apple
Silicon Metal 3 HW RT (`MTLAccelerationStructure` + inline `intersector`,
`sage_rt_metal`), NVIDIA CUDA/OptiX multi-SPP unbiased ground truth + PSNR
verification, and RK3588 6 TOPS NPU 1-frame async DMA VMO INT8 denoiser offload.

Build the subsystems and SDL3 demos (`sage_sdl3_demo`, `sage_arena3d_demo`,
`sage_sky_demo`, `sage_vehicle_demo`, `sage_ragdoll_demo`, `sage_audio_demo`,
`sage_rt_demo`, `sage_openworld_demo`, `sage_city_demo`, `sage_mission_demo`,
`sage_sandbox_demo`, `sage_bistro_demo`, and `sage_sandbox_kumo`) with:

```sh
cmake -S . -B build \
  -DCMAKE_PREFIX_PATH="$(brew --prefix sdl3)" \
  -DSAGE_BUILD_SDL3_DEMO=ON \
  -DSAGE_BUILD_SDL3_AUDIO=ON
cmake --build build --target sage_sdl3_demo sage_arena3d_demo sage_sky_demo sage_vehicle_demo sage_ragdoll_demo sage_audio_demo sage_rt_demo sage_openworld_demo sage_city_demo sage_mission_demo sage_sandbox_demo sage_bistro_demo sage_sandbox_kumo
./build/sage_sandbox_demo --backend=vulkan
```

To bake and run the **Amazon Lumberyard Bistro v5.2** benchmark (2.83M-triangle
textured Exterior / 1.05M-triangle Interior, requires Assimp on host for offline
baking; runtime loads strictly via `SageVfs` + LZ4):

```sh
cmake --build build --target sage_bistro_bake sage_pack sage_bistro_demo
./build/sage_bistro_bake resources/benchmark/Bistro_v5_2/BistroExterior.fbx build/bistro_exterior.sagebistro --max-tex=512
./build/sage_bistro_bake resources/benchmark/Bistro_v5_2/BistroInterior.fbx build/bistro_interior.sagebistro --max-tex=512
./build/sage_pack --output build/bistro_exterior_phys.sagepack --collider-mesh colliders/bistro_exterior build/bistro_exterior.sagebistro
./build/sage_pack --output build/bistro_interior_phys.sagepack --collider-mesh colliders/bistro_interior build/bistro_interior.sagebistro
./build/sage_bistro_demo --backend=vulkan            # Walk/Fly (F toggle, 1-4 cams, C tour, N time, R rain, H shadows)
./build/sage_bistro_demo --backend=gl --bench-seconds=5
./build/sage_bistro_demo --backend=vulkan --interior # Candlelit Bistro Interior (1.05M tris)
```

For a build without SDL3, leave both SDL3 options off and build/test the core targets:

```sh
cmake -S . -B build
cmake --build build --target sage_platform
ctest --test-dir build --output-on-failure
```

To build with the optional Bullet3 physics backend instead of Jolt:

```sh
cmake -S . -B build-bullet -DSAGE_PHYSICS_BACKEND=BULLET
cmake --build build-bullet
ctest --test-dir build-bullet --output-on-failure
```

To cross-compile the core libraries for KUMO using the NIMBUS SDK toolchain:

```sh
cmake -S . -B build-kumo-sdk -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NIMBUS_SDK/share/cmake/nimbus.toolchain.cmake"
cmake --build build-kumo-sdk --target sage_platform miniaudio
```

## Conservative terrain water (M29)

`sage_swe` ([sage_swe.h](include/sage/sage_swe.h)) evolves shallow-water depth
and horizontal momentum over tiled terrain. It provides balanced hydrostatic
HLL fluxes, limited reconstruction, CFL substeps, wet/dry fronts, rain/drainage,
friction, reservoir/outflow boundaries, and explicit water budgets. Suspended
tiles retain their state; `SAGESWE1` checkpoints include outstanding particle
transfer tickets. `sage_stream_sync_water` connects M9 residency and bathymetry;
`sage_vfx_bind_shallow_water` connects M12 queries, buoyancy, flowing-water drag,
and PBR water materials. The CPU solver is single-owner C99 with no GPU or OS
requirement. It models one water surface per horizontal position.

Run the deterministic four-tile river-to-floodplain reference, numerical exits,
and timing tiers without assets or a window:

```sh
cmake --build build --target sage_m29_test sage_swe_demo
./build/sage_m29_test
./build/demos/sage_swe_demo --seconds=60 --output=build/river.ppm
./build/demos/sage_swe_demo --bench
```

For particle handoff, export a volume quantized to the particle solver's
`spacing_m^dimensions` volume unit, emit particles with the receipt's mass-weighted
velocity, and keep the receipt while particles own that water. Remove those
particles before returning the receipt. Duplicate returns fail. Source/sink,
boundary and transfer totals are available in `SageSweStats`; retained CPU water
uses a separate explicit tile budget from M9 render/physics residency.

## Fields and distance updates (M30)

[`sage_field.h`](include/sage/sage_field.h) provides shared trilinear and limited
tricubic sampling, derivatives, sparse brick halos, seeded gradient Perlin and
curl from a vector potential. M19 SDFs, M20 gas, M26 flow and open streamed
volumes share these kernels. Trilinear and the legacy value/Worley cloud atlas
remain the defaults; gradient Perlin/Worley v2 is an explicit recook choice.
M21 cinematic/authoring profiles map to cubic through `sage_r3d_field_quality`.
Use the gas/flow/volume field-quality setters to apply that choice, and store
its versioned `SAGEFLD1` bytes with the host's simulation clock for replay.

[`sage_distance.h`](include/sage/sage_distance.h) builds CPU/Vulkan jump-flood
fields from captured surface seeds, independent signs and a reference grid.
Advance with pass/cell budgets, wait for completion, then publish explicitly.
Leases keep older geometry versions immutable. Collision error and thin-wall
checks retain the reference fallback; the host keeps each exact reference
context alive while its leases are pinned. `sage_distance_fluid_distance`
connects a lease and solid velocity to the existing M20/M28 collider API.

```sh
cmake --build build --target sage_m30_test
./build/sage_m30_test
./build/sage_m30_test --bench
python3 tools/embed_distance_shader.py  # only when editing the compute shader
```

## Roadmap

The foundation, scoped physics, audio, sky, and subsequent engine milestones
through **M30** are complete:
- **M27:** a versioned pressure-solver portfolio (`sage_pressure`) with a Vulkan
  multigrid CG backend.
- **M28:** a hybrid PIC/FLIP liquid with a cut-cell collider boundary.
- **M29:** conservative tiled shallow water over terrain.
- **M30:** shared field sampling, noise and distance updates.

**M31, Capability Ledger, Observability & Continuous Qualification,** has its
diagnostic foundation in place: correlated tracing, a capability ledger and
regression tooling. Its physical-device, external-comparison and remote-CI gates
remain open.

**M32, Task Scheduling, ECS Scale & Resource Lifetimes,** is implemented in
scope:
- `sage_jobs` has dependency-aware tasks with priorities, cooperative
  cancellation, bounded tables and a main-thread pump with a time budget. It also
  supports concurrent `parallel_for` batches.
- `sage_ecs` adds extension components, deferred command buffers and declared
  read/write access. Its parallel phases match serial results bit for bit.
- `sage_stream` has per-world resident limits and opt-in asynchronous cell
  preparation with backpressure.

Physical KUMO hardware and large core counts remain unmeasured. M33 onward is
planned. See [the detailed roadmap](docs/ROADMAP.md) for milestones, exit
criteria, measurements, and backend plans.

```sh
cmake --build build --target sage_m32_test sage_m32_bench
./build/sage_m32_test
./build/sage_m32_bench            # --workers=0,1,3,7 or --smoke
```
