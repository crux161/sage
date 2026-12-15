# SAGE Milestone Plan — Toward Production-Grade Game Development

> Source of truth for direction: [SEED.pdf](../resources/internal/SEED.pdf)
> (v0.1, "Totally Not RAGE"). This document extends SEED's four phases into a
> milestone track targeting rough feature parity with Rockstar's RAGE — an
> open-world, physics-driven, simulation-heavy engine — while keeping SEED's
> principles intact and preparing for an eventual port to **KUMO** (a
> capability-based `#![no_std]` Rust microkernel OS using `relibc` + NIMBUS SDK
> on **Rockchip RK3588 / Orange Pi 5 Plus** with **Arm Mali-G610**).

> **Direction expanded 2026-12-08:** retain the open-world simulation goals above
> and pursue Unreal-class game-development capability through original designs.
> M31–M60 below cover the production, tooling and shipping gaps beyond rendering
> and fluids. Milestone completion means its stated scope passed, not general
> parity with another engine. Numbers are identifiers, not a serial schedule.
> The reference game (*Meiro*), hardware profiles (`REF_HIGH` = Linux x86-64 /
> NVIDIA design center) and the `V`/`G`/`I`/`D`/`C` enabling tracks are in
> [Path to a AAA-Class Reference](#path-to-a-aaa-class-reference-meiro-hardware-profiles--enabling-tracks).

> **Direction update 2026-12-09 (user):**
> - **Vibrant replaces ZibraVDB.** The in-house, Apache-2.0 Vibrant project (`../vibrant`:
>   OpenVDB/NanoVDB ingest, Haar-wavelet brick codec, Vulkan brick decode) is the
>   promoted volumetric-compression path. ZibraVDB is dropped. `SAGE_VOLUME_VIBRANT`
>   takes the reserved backend slot; `SAGE_VOLUME_ZIBRA` remains only as a deprecated alias.
> - **Meiro is on hold.** Its current plan is not executed. The game's essential
>   assets must exist and the plan in SEED must be revised before it can realistically
>   start. Until then the Meiro V-phase gating in §7 below is suspended, and feature
>   milestones proceed in numeric order, starting with M21.
> - **Main-line hygiene.** Milestone work lands on short-lived branches off the current
>   tip and merges back promptly, to avoid long-lived divergent branches.

## Guiding constraints

1. **C-first boundaries.** Every subsystem exposes a plain C99 header. Jolt/Bullet,
   Eshi, Vulkan/GL, SDL, and OS types never leak into public headers.
2. **Permissive & free forever.** Only MIT / zlib / BSD / Apache-2 / public
   domain dependencies. No royalty or copyleft runtime deps.
3. **Presets over boilerplate.** Each milestone ships working defaults and a
   reference scene, not just an API.
4. **Cooperating signals.** Physics, audio, sky/weather, and AI read and write
   shared world state rather than living as isolated demos.
5. **OS & GPU portability from day one.** Core engine libraries must compile
   cleanly against minimal ISO C99 / `relibc` without desktop OS, C++ runtime,
   or single-vendor GPU assumptions.

---

## Target hardware & OS strategy: KUMO on RK3588 (Mali-G610) + `relibc`

SAGE develops day-to-day on desktop hosts (macOS Apple Silicon, Linux, Windows),
and targets **KUMO** (`aarch64-unknown-kumo`, `-D__kumo__`, static ELFs via the
NIMBUS cross-SDK) on **Orange Pi 5 Plus / RK3588** (`4× Cortex-A76 + 4× Cortex-A55`,
4 GB LPDDR4X, **Arm Mali-G610 MC4**). Inspecting KUMO's live Mesa, `relibc`, and
SDK contracts (`toolchain/mesa/`, `toolchain/relibc/`, `PLAN/027`, `PLAN/030`)
pins down concrete requirements that shape M1–M4:

### 1. KUMO's exact Vulkan (`panvk`) & presentation contract
- **Static ICD, no loader, no `VK_KHR_swapchain` / WSI:** KUMO links Mesa
  `panvk` statically (`vk_icdGetInstanceProcAddr`), offers the capability-scoped
  session device via `pan_kmod_kumo_dev_create` → `panvk_kumo_offer_device`, and
  refuses all Linux DRM ioctls (`drmIoctl`, `drmGetDevices2`, `drmSyncobjCreate`).
  There is **no `VkSurfaceKHR` or `VkSwapchainKHR`** on KUMO.
- **Presentation via KUMO View / `NativeExchange`:** KUMO presents top-down
  `XRGB8888` frames either into a granted View surface VMO (`V`/`S`/`N` channels)
  or zero-copy through a contiguous DMA VMO (`VmoCreateContiguous` + `RetireWait`
  vblank retirement). On desktop, M2 can present via `VkSwapchainKHR` *or*
  staging; on KUMO, `sage_gpu_vk` renders into a `VK_IMAGE_TILING_LINEAR`
  Normal-NC coherent attachment (or copies from an AFBC optimal target) and
  hands top-down rows to `sage_platform_kumo`!
- **Hard 128 MiB GPU session budget (`KUMO_GPU_SESSION_BUDGET_BYTES`):** every
  buffer, texture (including AFBC headers), and tiler heap in a session shares a
  strict **128 MiB** ceiling, and `panvk` currently has no BO cache (per-frame
  `VkImage` create/destroy churns native buffers). M2/M3 therefore **pool and
  reuse** persistent `VkImage`/`VkBuffer` allocations and pack **ASTC** textures.
  *(Scope note: 128 MiB is the **KUMO deployment/runtime** ceiling, not a
  desktop authoring cap — external tools such as SAGE-Lab configure an elevated
  `memory_budget_bytes` while optionally tracking 128 MiB as a target telemetry
  warning; see S1 below.)*
- **Queue & memory model:** 1 queue family of 1 `VkQueue` backed by 3 CSF
  subqueues (vertex/tiler, fragment, compute), emulated
  `VK_KHR_timeline_semaphore`, and host-visible memory that is always coherent
  and uncached (Normal-NC) alongside device-only memory.

### 2. KUMO `relibc` & NIMBUS SDK constraints (enforced in M1)
- **Static linking & single-heap rule:** KUMO builds static ELFs where `relibc`
  `malloc` is the single process heap (`SageAllocator` defaults to `malloc`/`realloc`/`free`).
- **Empty `envp` & capability-scoped I/O:** KUMO grants no ambient environment
  variables (`getenv()` is empty by design) and no ambient filesystem authority
  (assets arrive via scoped `kumo-vfs` descriptors or read-only VMO grants).
  SAGE never reads `getenv()` for engine configuration, and `SageVfs` supports
  both borrowed VMO memory slices (`sage_vfs_memory_create`) and scoped stdio.
- **`-fno-exceptions -fno-rtti` & bounded stacks:** All SAGE C++ adapters and
  vendored libraries (`eshi_core`, `Jolt`, `bullet3`, `meshoptimizer`, `sage_phys`,
  `sage_renderer`) compile with `-fno-exceptions -fno-rtti` and `SUMI_NO_IOSTREAM=1`
  (matching KUMO's no-EH Mesa C++ runtime `libkumo-cxx.a` as well as full `libc++`),
  avoid large stack allocations (`PT_GNU_STACK` = 1 MiB), and pass an automated
  `nm` symbol gate (`sage_boundary_check`) in CTest.
- **No `libomp` requirement:** `sage_jobs` provides a C99 `pthread` dynamic-chunk
  worker pool (with 0-worker inline fallback) driving 32×32 tile rendering in
  `sage_renderer` so RK3588's big.LITTLE cores scale without OpenMP.

### 3. Mali-G610 → Immortalis-G720 & Multi-Backend Scaling Rules
- **Tiered bring-up & ray-tracing ladder (preserving Eshi's Kantei grades):**
  1. **Grade 1 · Ink (CPU + `sage_jobs` 32×32 tiles + CPU BVH/SDF RT oracle):**
     zero-GPU bring-up target over KUMO's View VMO lane and permanent pixel-diff
     reference oracle.
  2. **Grade 2 · Paper (GLES 3.x / Gallium `panfrost`):** headerless proc-loader
     fallback over KUMO's static Gallium GLES path.
  3. **Grade 3 · Brush (Vulkan 1.2+ / `panvk` + Compute SW-RT on Mali-G610):**
     primary 3D & compute backend (macOS via MoltenVK or native Metal 3, Linux/CI
     via Lavapipe/Vulkan, KUMO via static-ICD `panvk`). On **RK3588 Mali-G610**
     (no hardware RTU), `sage_rt` runs hybrid SSR/SSGI + Vulkan Compute
     BVH/SDF fallback with optional async **6 TOPS RKNPU** denoising.
  4. **Grade 4 · Prism (Hardware Inline RT on Immortalis-G720, Metal 3, RTX/CUDA):**
     scales cleanly through the exact same `SageRayTracerOps` / `SageDenoiserOps`
     C99 vtables onto **Arm Immortalis-G720** (`VK_KHR_ray_query` inline RT),
     **Apple Silicon** (native Metal 3 RT), and **NVIDIA RTX** (Vulkan RT /
     CUDA+OptiX ground-truth prototyping).
- **Stay on-tile & within 128 MiB:** use **Clustered Forward+** or single-pass
  **Vulkan Subpasses** (`TRANSIENT_ATTACHMENT` + `LAZY_ALLOCATED`), explicit
  `LOAD_OP_CLEAR`/`DONT_CARE` and `STORE_OP_DONT_CARE` on depth/transient
  targets, `FP16` (`shaderFloat16` / `mediump`) math, pooled GPU allocations,
  **ASTC** textures, 1/4-res raymarched clouds (`sage_sky`), and sparse
  miss-masked 1/4-res hybrid RT (`sage_rt`).

---

## Where we are today

| Area | Status |
| --- | --- |
| Presentation & frame pacing (M0) | **Done** — V-Sync, delta clamp, transform lerp, high-DPI/resize, stats HUD |
| Platform HAL, `relibc` gate & job pool (M1) | **Done** — `sage_platform` (+ KUMO GPU contract v0 adapter), `SageVfs`, `SageActionMap`, `sage_jobs`, `sage_profile`, `-fno-exceptions -fno-rtti` + `nm` gate across 18 core archives |
| ECS + fixed-step scheduler (`sage_ecs`) | **Done** — dense pools, generational handles, shadow transform pool, unit tests |
| Rendering (`sage_renderer`, `sage_gpu`) | **M2 Done** — `sage_gpu` C99 RHI (headerless Vulkan 1.2 + GL 3.3 / GLES 3.1 + CPU Ink), 1-LSB golden parity, zero-copy swapchain |
| Assets & Offline Pipeline (`sage_asset`, `sage_pack`) | **M3 & M3.5 Done** — `SAGEPAK2` (hot XXH64 TOC, 64 KiB LZ4/Zstd chunks, virtual/physical pages, nested sub-packs, hash-guarded patches), `SAGETEX1` (ASTC 4×4 + BC7 + mip-tail), `SAGEAUD1` QOA banks, `SAGEMSH2` (`meshoptimizer`), `SAGEBIN1` schemas |
| 3D Tile-Friendly Renderer (`sage_render3d`) | **M4 Done** — Forward+ PBR, 3×3 PCF sun shadows, GPU instancing, ACES/AgX HDR post, 3D debug draw, `VkPipelineCache`, 128 MiB VRAM budgeter |
| Volumetric Sky & Weather (`sage_sky`) | **M5 Done** — 24h timecycle, 5 presets + regional overrides, 1/4-res raymarched clouds + bilateral upsample + ground shadows, lightning, wet physics, QOA weather stems |
| Physics Expansion & Vehicles (`sage_phys`, `sage_vehicle`) | **M6 Done** — Jolt 5.7.0 + Bullet3 fallback, constraints, compound/hull/mesh/heightfield shapes, layer masks, sweeps/overlaps, character controller, Pacejka vehicle, NIMBUS SDK ELF build-id stamping |
| Skeletal Animation & Active Ragdoll (`sage_anim`) | **M7 Done** — glTF 4-weight skinning, `SAGEANM1` compressed clips, 1D/2D blend spaces, layered state machine, root motion, 2-bone/foot IK, look-at, Active Ragdoll (`ACTIVE`/`STUMBLE`/`LIMP`/`GET_UP`) |
| Audio Parity (`sage_audio`, `sage_radio`) | **M8 Done** — `SAGEAUD1` QOA + `miniaudio` demand-paged streaming, 3D spatialization/Doppler, priority voice stealing, physics occlusion + LPF, 4-line Hadamard FDN reverb zones, bar/beat-quantized stems & stingers, `SAGEBIN1` `SageRadio` scheduler |
| Compute RHI & Hybrid RT Core (`sage_rt`, `sage_denoise`) | **M8.5 Done** — `sage_gpu` Ink/Vulkan compute + barriers, Mali-G610 8×8 Valhall SW-BVH + `SAGESDF1` compute RT, CPU BVH/SDF oracle, SVGF temporal + à-trous denoiser, RK3588 NPU INT8 tensor packing, M13 HW RT/NPU plug-in vtables |
| Open-World Streaming & LOD (`sage_stream`) | **M9 Done** — async cell streaming (`SageJobPool` + nested `.sagepack` sub-packs), multi-tier LOD0..LOD2 + HLOD/imposter horizon, per-cell `SAGESDF1` RT proxies, MLO interior portal culling, 6-plane frustum + 64×36 Hi-Z occlusion culling, heightfield terrain + ASTC splat + Jolt/Bullet tiles |
| AI, Navigation & Population (`sage_ai`) | **M10 scoped implementation complete** — navigation, utility behavior and ambient population; production-scale upgrades in M49 |
| Gameplay/UI, VFX, RT, materials & collision | **M11–M19 scoped milestones complete** — see their evidence below; broader production qualification remains outstanding |
| Fluids & volumes | **M20 open-core path + M20.5 Vibrant `.vbr` complete** — portable PBF liquid + sparse gas + depth-aware `SAGEVDB1` and Vibrant HDDA cinematic rendering with the three-tier demo; NVIDIA NvFlow vendor adapter deferred (NVIDIA CUDA hosts only) |
| Cinematic rendering & numerical upgrades | **M21 Done** (Bistro-in-128 MiB and whole-run pacing qualified) — versioned quality profiles, four presets, frame-boundary switching, `sage_seq` quality windows, dynamic resolution. **M22 Done** (Bistro PSNR path, skinned motion and FSR 2 benchmark qualified) — depth-reconstructed and per-object motion vectors, Halton-jittered YCoCg-clipped TAA, in-house TAAU at 50–77 %, SVGF-shareable history, C reference resolve. **M23 Done** — physical camera, gather DoF with near/far separation, per-object motion blur from the M22 vectors, lens post folded into the combined pass, deterministic offline shot export with subframe accumulation. **M24 Done** — `SAGEPRB1` baked probe GI (sky/sun/static L1 SH + octahedral depth) relit by `sage_sky`, streaming cell/MLO bricks, parallax-corrected reflection probes and an opt-in DDGI update tier. **M25 Done** — clustered projected PBR decals evaluated inside the forward pass (no extra render pass), per-cluster CPU binning, three-page decal atlas, angle/edge fade, priority and layer masks, `sage_vfx` decal migration and the `SAGEMTL1` decal flag. **M26 Done** — `sage_flow` staggered-MAC incompressible reference with Chorin splitting, limited RK2/MacCormack transport, a damped-Jacobi pressure reference and PBF diagnostics. **M27 Done** (KUMO device timing open) — versioned `sage_pressure` interface shared with M26: Jacobi, red–black Gauss–Seidel, SOR with an operator-derived ω, an in-house periodic FFT solver, CG with diagonal, MIC(0) or multigrid preconditioning, and a Vulkan-compute multigrid CG (fp32 on the GPU inside double-precision refinement, 7× faster than the CPU at 128³–256³); per-island gauges, monitored budgets and explicit failure policies. AUTO uses FFT where eligible, else the GPU path for large grids when given a device, else CPU multigrid CG, by measured time to tolerance. **M28 Done** — `SAGE_FLUID_CPU_FLIP` hybrid PIC/FLIP liquid behind the existing `sage_fluid` API: tent-weight transfers on a staggered grid, `sage_pressure` projection with a free surface, documented blend (pure PIC as baseline), gravity and collision impulses applied once on the grid, RK2 advection, extrapolation, a volume-drift divergence target, mass-neutral reseeding, moving M19 SDF colliders as a cut-cell boundary with reaction impulses, shown in the M20 demo (L switches PBF/FLIP/PIC); exact mass, ≤ 0.4% volume drift over 10 s, 54% vs 0.9% vortex energy kept against PIC, 0.9 to 209 ms per frame from 4k to 262k particles. **M29 Done** — conservative tiled shallow water, M9/M12 integration and SAGESWE1 checkpoints. **M30 Done** — shared limited field sampling, versioned Perlin/curl noise and bounded Vulkan distance updates. |
| Production capability & shipping qualification | **M31 diagnostic foundation implemented; qualification gaps open. M32 scoped implementation complete (scheduler, ECS access/commands, async streaming); M33 scoped graph/RHI implementation delivered; M34 scoped host content builds delivered (qualification gaps open); M35 scoped managed scenes/saves delivered (qualification gaps open); M36 scoped scripting contract/graphs/native bindings delivered (qualification gaps open); M37–M60 planned** — no engine-wide parity claim |

## RAGE feature map

> **Research context:** Architectural lessons from publicly documented RAGE 9
> format & runtime research (archived in [resources/REF/](../resources/REF/README.md))
> and our hybrid ray-tracing architecture ([RT-Proposal.md](../RT-Proposal.md))
> inform SAGE's own clean-room designs below without copying proprietary formats
> or copyleft code.

| RAGE capability | SAGE equivalent | Milestone |
| --- | --- | --- |
| Stable frame pacing, V-Sync, fixed-step interpolation | Scheduler clamp + transform shadow lerp + host V-Sync | M0 (Done) |
| OS-independent platform/runtime & job threads | `sage_platform` C HAL + `SageAllocator` + `SageVfs` + `sage_jobs` | M1 (Done) |
| Portable low-overhead RHI (desktop + Mali-G610) | `sage_gpu` (Vulkan 1.2 primary + GLES 3.1 Paper + CPU Ink) | M2 (Done) |
| Resource archives (RPF), offline shaders & ASTC textures | `sage_asset` v1 `.sagepack` + offline SPIR-V/ASTC pipeline | M3 (Done) |
| Chunked virtual/physical archives, mip-tail texture stores, audio banks, binary schemas | `SAGEPAK2` + `SAGETEX1` + `SAGEAUD1` + `SAGEBIN1` + `SAGEMSH2` ([ASSET_PACK_V2.md](ASSET_PACK_V2.md)) | M3.5 (Done) |
| Tile-friendly HDR 3D renderer, shadows, pipeline cache, VRAM budget | `sage_render3d` (Forward+ / Vulkan Subpass PBR, residency mip-cap) | M4 (Done) |
| Time-of-day timecycle, weather modifiers, volumetric clouds, ocean | `sage_sky` (SEED §3.4 + `SAGEBIN1` timecycle & `weather-study` lessons) | M5 (Done) |
| Rigid bodies, constraints, queries, vehicles | `sage_phys` growth + `sage_vehicle` | M6 (Done) |
| Skeletal animation, compressed tracks, blend trees, IK, active ragdoll | `sage_anim` + PD-motor active ragdoll (Euphoria analogue) | M7 (Done) |
| Multi-stream audio banks, 3D positional audio, occlusion, radio scheduler | `sage_audio` + `sage_radio` (`SAGEAUD1` QOA/`miniaudio` streaming, FDN reverb, `SageRadio`) | M8 (Done) |
| Compute RHI, SSR/SSGI hybrid foundation, decoupled RT + SW BVH/SDF + SVGF | `sage_gpu` compute + `sage_rt` (`SageRayTracerOps`) + `sage_denoise` | M8.5 (Done) |
| Open-world cell sub-packs, MLO interiors, LOD/HLOD, heightfield terrain | `sage_stream` (nested `.sagepack` cells + virtual/physical + `SAGESDF1`) | M9 (Done) |
| Navmesh, pedestrians/traffic AI, perception | `sage_ai` | M10 (Next) |
| Hash-dispatched native API, fiber scripting, HUD/UI, cutscenes | `sage_script`, `sage_ui`, `sage_seq` | M11 |
| Particles, decals, water, destruction & RK3588 sandbox | VFX track + custom OS / RK3588 bring-up | M12 |
| Scalable HW RT (Immortalis-G720, Metal 3, CUDA/OptiX) & RK3588 NPU denoising | `sage_rt_vk_hw` (`ray_query`) + `sage_gpu_metal` / `sage_rt_metal` + `sage_rt_cuda` + `sage_denoise_npu` | M13 |

---

## Milestones

Each milestone ends with an **exit criterion** demonstrable in a reference scene
or automated test.

### M0 — Presentation & Frame Pacing  *(Complete)*

Make the existing half-pong demo look and feel solid at any refresh rate.

- [x] **Enable V-Sync** in the SDL3 host (`SDL_SetRenderVSync`), falling back
      to adaptive V-Sync, with `--no-vsync` and a runtime **V** toggle.
- [x] **Clamp large frame deltas** (`max_frame_delta_seconds`, default 0.1 s) in
      `sage_ecs_advance` so window drags or breakpoints never spike frame phases.
- [x] **Render-state interpolation:** shadow previous-step transforms in
      `sage_ecs`, expose `sage_ecs_transform_previous_view` +
      `sage_transform_lerp`, and blend in `sage_renderer` (toggle with **I**).
- [x] **High-DPI & resize:** `SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY`,
      16:9 letterboxing, `sage_renderer_resize`, and `--render-scale`.
- [x] **On-screen frame-time readout** (**F3** overlay + `--bench-seconds`),
      default `RelWithDebInfo` + optional OpenMP build, and `sage_ecs_test`
      suite in CTest.

### M1 — Platform HAL, `relibc` Readiness & Worker Pool  *(Complete)*

Lock down the OS/libc boundary *before* adding subsystems so every future module
is portable to KUMO (`relibc`) by construction.

- [x] `sage_platform.h` & `src/sage_platform.c`: C99 vtable HAL for window/view,
      input events, monotonic time, audio stream output, Vulkan/GL proc-loader
      hooks, `SageAllocator`, memory/VMO + scoped-stdio `SageVfs`, and a built-in
      headless test backend.
- [x] `sage_platform_sdl3` & `sage_app`: desktop SDL3 backend + deterministic
      engine loop (`examples/sdl3_demo.cpp` shrunk to pure game logic with zero
      SDL headers).
- [x] `SageActionMap`: rebindable digital actions and composite keyboard/gamepad
      axes with deadzones.
- [x] `sage_jobs` & `sage_profile`: `pthread` dynamic-chunk worker pool (driving
      bit-identical 32×32 tile shading in `sage_renderer` with `SAGE_USE_OPENMP=OFF`)
      plus structured logging and a Chrome Trace JSON ring-buffer profiler.
- [x] **`relibc`/KUMO portability sweep & CTest gate:** `-fno-exceptions -fno-rtti`
      and `SUMI_NO_IOSTREAM=1` across all C++ targets; O(1) exception-free
      `sage_phys`; AArch64 NEON enabled in Bullet3 without `<sys/sysctl.h>`;
      4 CTest suites including `sage_boundary_check` (`nm` symbol verification).

### M2 — Portable GPU Backend (`sage_gpu`: Vulkan 1.2 + GLES 3.1 + Ink)  *(Complete)*

Bring up the real Mali-G610-capable graphics backend early, while the surface
area is small, and prove cross-tier parity against Ink.

- [x] `sage_gpu.h`: compact C99 RHI covering buffers, textures (RGBA8, RGBA16F,
  depth, ASTC), samplers, precompiled shader modules, pipelines, render passes
  with subpasses/transient attachments, and compute dispatches.
- [x] **Vulkan 1.2 backend (`sage_gpu_vk`):**
  - Headerless/dynamic loader via host-supplied `get_vk_proc_addr`
    (`SDL_Vulkan_GetVkGetInstanceProcAddr` on desktop; static
    `vk_icdGetInstanceProcAddr` on KUMO with zero loader or DRM ioctls).
  - Supports both desktop `VkSwapchainKHR` presentation and **WSI-less linear /
    staged presentation** (required by KUMO's `panvk` + View VMO /
    `NativeExchange` display path and headless CI pixel-diff tests), with pooled
    allocations respecting KUMO's 128 MiB session budget.
  - Validated on macOS (MoltenVK) and cross-compiled + tested on KUMO/NIMBUS.
- [x] **GLES 3.1 / GL 3.3 Paper fallback (`sage_gpu_gl`):** headerless proc-loader
  backend supporting desktop GL 3.3 Core (`#version 330 core`) and ESSL 310
  (`#version 310 es`) for early Panfrost bring-up on KUMO.
- [x] **Zero-copy presentation:** renders directly to Vulkan swapchain images
  and OpenGL default framebuffer (`--backend=vulkan|gl|ink|auto`) without CPU
  readback, keeping readback only for WSI-less staging and headless 1-LSB
  golden-image tests (`sage_gpu_test`).

**Exit:** the reference demo runs on **Vulkan 1.2**, **GL/GLES**, and **CPU Ink**
from the same game code, matching Ink within 1 LSB in headless golden tests and
running at solid 60/120 Hz V-Sync with sub-millisecond GPU frame time.

### M3 — Assets, Offline Shader/ASTC Pipeline & Pack Archives  *(Complete)*

Build the data pipeline around `SageVfs` and Mali-G610 / desktop formats so no
runtime target ever parses text shaders or raw formats lazily.

- [x] `sage_asset`: generational handles, reference counting, async load hooks
  via `SageJobPool`, and dev-host hot reload via `SageVfs`.
- [x] **Offline build tool (`sage_pack`):**
  - Compiles shaders offline via `glslc` to **SPIR-V** (with `SAGE_FP16` /
    relaxed precision) + pairs **GLSL 330** and **ESSL 310** (`#version 310 es`),
    keeping runtime builds free of `<regex>` / `<fstream>`.
  - Generates box-filtered mipmap chains and **ASTC 4×4 LDR** + RGBA8 texture
    payloads offline.
  - Packs glTF 2.0 meshes/materials (`cgltf`), WAV/FLAC/MP3 audio (`miniaudio`),
    JSON blobs, and binary scenes into a single **LZ4**-compressed `.sagepack`
    archive with CRC32 verification read exclusively through `SageVfs`.
- [x] Scene serialization: deterministic binary save/load of `SageWorld` state
  (`sage_scene_serialize` / `sage_scene_deserialize`).

**Exit:** demo loads shaders, sprites (`resources/`), meshes, and audio from a
single `.sagepack` archive via `SageVfs` with zero `fopen`/`<fstream>` calls.

### M3.5 — Asset Packing v2 (`SAGEPAK2`, Texture Stores, Audio Banks & Schemas)  *(Complete)*

Redesign the archive and asset payloads before M4–M12 lock in large 3D/world
data formats, applying the open-world streaming and VRAM-budget lessons captured
in [ASSET_PACK_V2.md](ASSET_PACK_V2.md) and [resources/REF/](../resources/REF/README.md):

- [x] **`SAGEPAK2` container (`sage_asset` + `sage_pack`):**
  - Single upfront **hot TOC** sorted by 64-bit `XXH64` path hash (O(log N) lookup)
    plus an optional **cold debug trailer** (UTF-8 paths & provenance never mapped
    in shipping/low-RAM builds).
  - **64 KiB independent chunks** with per-chunk codec agility (`NONE`, `LZ4` via
    `vendor/lz4/`, `ZSTD` via `vendor/zstd/` `zstddeclib.c` at runtime / `zstd.c`
    offline, and `MESHOPT`).
  - **Virtual vs. Physical page split:** small CPU headers/tables separated from
    4 KiB-aligned GPU/streaming physical pages for independent eviction under
    KUMO's 128 MiB GPU session ceiling.
  - **Zero-copy nested sub-packs & hash-guarded patch overlays** (`SageVfs`
    sub-range mounts and `base_xxh64` version-checked patch layers).
- [x] **Separated Streaming Texture Store (`SAGETEX1`):**
  - Resident descriptor table + contiguous **resident mip-tail (`<= 64×64`)** so
    textures draw immediately with zero stall, paired with 4 KiB-aligned streamed
    high-mip chunks controlled by a global `mip_bias` budget knob.
  - Real offline block compression in `sage_pack`: **ASTC 4×4** via
    `vendor/astc-encoder/` (Mali-G610 & Apple Silicon) and **BC7**
    via `vendor/bc7enc_rdo/` (desktop Vulkan/GL), plus `sage_pack --budget` VRAM
    reporting across `mip_bias = 0..3`.
- [x] **Multi-stream Seekable Audio Banks (`SAGEAUD1`):**
  - Groups related audio cues with format/loop/headroom metadata, peak envelopes,
    seek tables, and bar/beat cue markers; compresses clips with **QOA**
    (`vendor/qoa/qoa.h`, ~10× smaller than float32 PCM, O(1) slice seeking, pure C99).
- [x] **Typed Binary Schemas (`SAGEBIN1`) & Optimized Meshes (`SAGEMSH2`):**
  - Offline typed INI → self-describing IFF binary schema (`SCHM`/`DATA`/`STRS`/`CHKS`)
    with `XXH64` integrity & layout-signature validation.
  - Offline `meshoptimizer` (`vendor/meshoptimizer/`) vertex-cache/overdraw/fetch
    optimization, automatic LOD simplification, meshlet counts, and fast runtime
    physical-page decode.
- [x] **Animated Sprite Demo:** updated `examples/sdl3_demo.cpp` across Vulkan 1.2,
  OpenGL 3.3 / GLES 3.1, and CPU Ink with random Snake-style Cheese spawns
  (`cheese-001.png`), an animated Mouse chasing cheese (`neko-001.png` frames 33–35),
  and an 8-way animated Neko Cat chasing the mouse (`neko-001.png` frames 0–23),
  driven by `SAGEBIN1` config, nested `sprites.sagepack`, and `SAGEAUD1` QOA cues.

**Exit:** `sage_pack` builds `demo.sagepack` in `SAGEPAK2` format with real ASTC
& BC7 mip-split textures (`SAGETEX1`), QOA audio bank (`SAGEAUD1`), optimized
mesh (`SAGEMSH2`), `SAGEBIN1` config, nested sub-pack mount, and `--budget`
report; macOS + KUMO (`nimbus-run`) tests and `sage_boundary_check` all pass
with zero `fopen` calls.

### M4 — 3D Tile-Friendly Renderer (`sage_render3d`)  *(Complete)*

Deliver the 3D scene pipeline tuned for Mali-G610's tile architecture as well as
desktop GPUs:

- [x] Pure-C99 3D math, camera, 6-plane frustum AABB culling, `SAGEMSH2` upload +
  procedural geometry (`plane`, `box`, `sphere`), and compact GPU-instanced
  draw batching (`SageRender3D`, `include/sage/sage_render3d.h`, `src/sage_render3d.c`).
- [x] **Tile-Friendly Forward+ PBR** (metallic-roughness GGX + Smith + Schlick
  Fresnel, `FP16`/`mediump`-friendly shaders, `TRANSIENT` `DONT_CARE` depth
  attachment on Mali-G610, `RGBA16F` HDR target).
- [x] **Persistent pipeline binary cache & VRAM residency budgeter:**
  `sage_gpu_pipeline_cache_load` / `save` (`VkPipelineCache` on Vulkan 1.2) and
  `sage_r3d_update_residency()` tracking live VRAM against KUMO's 128 MiB
  session ceiling and auto-stepping `SAGETEX1` `mip_bias` (`0..3`).
- [x] **Sun shadow map + point lights:** `D32_FLOAT` orthographic sun shadow pass
  with 3×3 PCF soft shadows + up to 16 dynamic point lights.
- [x] **Single-pass combined HDR post-processing:** 5-tap bloom, exposure, live
  ACES/AgX tonemapping toggle, color-grading saturation + vignette, and sRGB
  encoding in one fullscreen pass.
- [x] **Immediate-mode 3D debug draw:** depth-tested lines, AABBs, rays,
  reference grid, and `sage_r3d_debug_physics_world()` live wireframes, plus
  3D PBR Arena demo (`examples/arena3d_demo.cpp`) and `sage_render3d_test`.

**Exit:** 3D lit PBR arena (`sage_arena3d_demo`) with shadows, GPU-instanced
props, Jolt 3D physics + debug wireframes, and ACES/AgX HDR post-processing
runs at 60–120 fps (~10.7 MiB / 128 MiB VRAM) on Vulkan 1.2, OpenGL 3.3, and
CPU Ink; `sage_render3d_test` + `sage_boundary_check` pass on macOS and KUMO
(`nimbus-run`).

### M5 — Volumetric Sky, Timecycle & Atmosphere (`sage_sky`, SEED Phase 4)  *(Complete)*

- [x] **Data-driven 24-hour Timecycle & Weather Modifier Stack** (informed by
  `resources/REF/weather-study/`): 5 authored presets (`CLEAR`, `PARTLY_CLOUDY`,
  `OVERCAST`, `RAIN`, `THUNDERSTORM`), 8 eased circular 24-hour keyframes,
  layered runtime modifier stack (`sage_sky_modifier_push`/`clear`), and
  regional overrides (`GLOBAL` / `URBAN` / `COASTAL`), compiled offline from
  `resources/config/timecycle.ini` into `SAGEBIN1` (`config/timecycle`).
- [x] **Physically based sky & aerial perspective:** Hillaire-style Rayleigh/Mie
  halo, sun/moon discs, twilight sky shifts, twinkling procedural starfield, and
  exponential distance fog.
- [x] **Bandwidth-conscious volumetric cloud & storm pass:**
  - Startup-baked tileable 32³ value–Worley 3D noise atlas (`256×256` RGBA8,
    256 KiB) + `CloudMapA`/`CloudMapB` coverage texture (`textures/cloud_map`,
    real `SAGETEX1` ASTC 4×4 + BC7 + RGBA8).
  - Quarter-resolution (`W/2 × H/2` `RGBA16F`) raymarched volumetric clouds with
    Beer-Lambert powder scattering, dual-lobe Henyey-Greenstein silver lining,
    wind advection, temporal dither, branching procedural storm lightning bolts
    illuminating clouds and PBR surfaces, 5-tap edge-preserving bilateral
    upsample, and real-time PBR cloud ground shadows.
- [x] **Shared `SageWeatherState`:** drives sky shaders, PBR lighting/wetness,
  multi-stem `SAGEAUD1` QOA adaptive weather audio (`wind`, `rain`, delayed
  `thunder`), and wet-surface physics friction (`sage_sky_friction_for_surface`).

**Exit:** 24-hour time-lapse demo (`sage_sky_demo`) with dynamic weather
transitions, `GLOBAL`/`URBAN`/`COASTAL` regional modifiers, cloud ground
shadows, branching lightning, and multi-stem QOA storm audio runs at 60 fps
(~11.8–12.4 MiB / 128 MiB VRAM) across Vulkan 1.2, OpenGL 3.3, and CPU Ink;
`sage_sky_test` + `sage_boundary_check` pass on macOS and NIMBUS/KUMO
(`/Volumes/V93/nimbus-sdk/current`).

### M6 — Physics Expansion & Vehicles  *(Complete)*

- [x] **Constraints (`sage_phys`):** hinge, slider, cone-twist, and 6-DOF
  spring constraints (`sage_phys_constraint_create` / `set_motor` / `destroy`)
  implemented across both Jolt 5.7.0 (default) and Bullet3 (fallback).
- [x] **Advanced Shapes & Filtering:** compound shapes, convex hulls, static
  triangle-mesh colliders (directly from glTF/`SAGEMSH2`), static heightfields,
  and 32-bit `collision_layer` / `collision_mask` contact & query filtering.
- [x] **Queries:** filtered raycasts, sphere & capsule shape sweeps, and
  sphere & AABB overlap queries (`sage_phys_sweep_*`, `sage_phys_overlap_*`).
- [x] **Kinematic Character Controller (`sage_character.c`):** walkable slopes,
  automatic stair stepping, jumping, and moving-platform velocity carry.
- [x] **Raycast Vehicle (`sage_vehicle`):** multi-wheel spring-damper
  suspension with anti-roll bars, Pacejka slip-angle / slip-ratio drifting &
  handbrake, 6-speed + reverse automatic drivetrain, wet/dry surface material
  friction driven by `SageWeatherState`, collision camera shake, 3D debug
  suspension draw, and QOA engine/skid audio export (`sage_vehicle_apply_audio`).
- [x] **Input-Stream Determinism Replay & NIMBUS SDK Build-ID Stamping:**
  `sage_vehicle_test` verifies 180-tick deterministic replay across macOS &
  KUMO, and NIMBUS-SDK builds embed `.comment.sage.nimbus_sdk` (`sage_build_info.h`)
  with the exact SDK version, build-id, target, and manifest SHA-256.

**Exit:** interactive 3D driving demo (`sage_vehicle_demo`) across asphalt,
dirt, ice, jump ramps, hinged barriers, and dynamic weather runs at 60–120 fps
(~11.7–12.4 MiB / 128 MiB VRAM) across Vulkan 1.2, OpenGL 3.3, and Ink;
9/9 CTests + `sage_boundary_check` (17 core archives) pass on macOS (Jolt &
Bullet3) and KUMO (`/Volumes/V93/nimbus-sdk/current`).

### M7 — Skeletal Animation & Active Ragdoll  *(Complete)*

- [x] **`sage_anim` (`include/sage/sage_anim.h`, `src/sage_anim.c`):** glTF-compatible
  16-joint humanoid skeleton builder, inverse-bind precomputation, 4-weight linear-blend
  skinning (`sage_anim_skin_vertices`), and `SAGEANM1` channel-compressed clips
  (smallest-3 16-bit quantized quaternions + 16-bit range-quantized translations,
  split into virtual metadata + physical keyframe chunks).
- [x] **Blend Spaces, State Machine & Root Motion:** 1D & 2D blend spaces
  (`SageBlendSpace1D` / `SageBlendSpace2D`), cross-fading layered state machine
  with 64-bit joint-masked overlays (`SageAnimStateMachine`), and loop-wrap-safe
  root-motion delta extraction (`sage_anim_clip_root_motion`).
- [x] **Analytical IK & Look-At:** two-bone IK (`sage_anim_solve_two_bone_ik`),
  uneven-terrain raycast foot placement + pelvis drop (`sage_anim_solve_foot_ik`),
  and clamped joint look-at (`sage_anim_solve_look_at`).
- [x] **Articulated Ragdoll & Active Ragdoll (`src/sage_ragdoll.c`):** automatic
  rigid-body + anatomical cone-twist/hinge generation from skeleton descriptors,
  mass-scaled PD joint motors + pelvis balance spring (`ACTIVE`), glancing-impact
  stumble recovery (`STUMBLE`), heavy-impact passive collapse (`LIMP`), smooth
  settled pose blend back to locomotion (`GET_UP`), and 3D bone/CoM debug draw.
- [x] **NIMBUS GPU Contract v0 Readiness (`include/sage/sage_platform_kumo.h`,
  `src/sage_platform_kumo.c`):** `SagePlatformOps` adapter over `<nimbus/gpu.h>`
  (auto-enabled by CMake once PLAN/031 Phase S2 publishes `<nimbus/gpu.h>`).

**Exit:** interactive 3D humanoid demo (`sage_ragdoll_demo`) walks uneven terrain
with foot IK and look-at, absorbs glancing hits with active-ragdoll stumble,
collapses limp on heavy impacts, and smoothly blends get-up back to standing at
60–120 fps (~12.4 MiB / 128 MiB VRAM) across Vulkan 1.2, OpenGL 3.3, and Ink;
10/10 CTests + `sage_boundary_check` (18 core archives) pass on macOS (Jolt &
Bullet3) and live KUMO QEMU (`/Volumes/V93/nimbus-sdk/current`).

### M8 — Audio Parity (`sage_audio`, `sage_radio`, SEED Phase 3 completion)  *(Complete)*

- [x] **Streaming Decode (`sage_audio` + `sage_radio`):** demand-paged 512-frame
  streaming clips (`sage_audio_clip_register_stream`, zero mix-loop allocations)
  fed by `SAGEAUD1` QOA banks (`sage_audio_bank_stream_create` with O(1) slice
  seeking, peak envelope lookup, and cue/beat markers) and vendored `miniaudio`
  encoded memory streams (`sage_audio_encoded_stream_create`).
- [x] **3D Spatialization & Priority Voice Stealing:** `SageAudioListener` +
  `SageAudioSpatialDesc` (inverse/linear/logarithmic distance curves,
  constant-power stereo panning, radial-velocity Doppler pitch shift, and
  priority/audibility voice stealing with live `SageAudioStats`).
- [x] **Physics-Driven Occlusion & 4-Line Hadamard FDN Reverb Zones:**
  `sage_audio_occlusion_update()` runs `sage_phys_raycast_filtered` for per-voice
  occlusion + overhead roof detection and spatial AABB reverb zones (`OUTDOOR`,
  `ROOM`, `TUNNEL`, `CANYON`), smoothly driving 1-pole low-pass muffling on
  voices & exterior ambiance buses and an unconditionally stable 4-delay-line
  Hadamard FDN reverb bus.
- [x] **Bar/Beat-Quantized Stem Transitions, Stingers & Radio Scheduler:**
  sample-accurate tempo transport (`sage_audio_music_set_tempo`,
  `sage_audio_stem_fade_quantized`, `sage_audio_stinger_queue`) and `SageRadio`
  (`config/radio` `SAGEBIN1` schema -> synchronized multi-station
  `TRACK -> IDENT -> time-of-day/weather DJ_LINE` playback tied to `SageSky`).

**Exit:** interactive tunnel acoustic sandbox (`sage_audio_demo`) drives into a
concrete tunnel under rain, occluding exterior ambiance (`peak_ext_occ=0.67`),
engaging Hadamard FDN tunnel reverb (`peak_tunnel_wet=0.49`), crossfading
beat-quantized music stems with vehicle speed, and streaming live `KUMO FM 98.7`
radio at 60–120 fps (~12.4 MiB / 128 MiB VRAM) across Vulkan 1.2, OpenGL 3.3,
and Ink; 11/11 CTests + `sage_boundary_check` (19 core archives) pass on macOS
(Jolt & Bullet3) and live KUMO QEMU (`/Volumes/V93/nimbus-sdk/current`).

### M8.5 — Compute RHI, Hybrid RT Core & Software Fallback (`sage_rt`, `sage_denoise`)  *(Complete)*

Implement the hardware-agnostic foundation of [RT-Proposal.md](../RT-Proposal.md)
(informed by the Mali-G610 Odin oTRM & Arm Mali Best Practices at
`/Volumes/V93/kumo/resources/mali-g610`) before M9 world streaming locks in cell
proxy formats, keeping every lighting, tracing, and reconstruction stage behind
pure-C99 vtables:

- [x] **`sage_gpu` Compute Expansion:** parallel CPU Ink compute dispatch
  (`SageGpuInkComputeFn` over `sage_jobs`), explicit `sage_gpu_cmd_memory_barrier`
  across Vulkan 1.2 / GL / Ink, compute-to-compute SSBO ping-pong barriers, and
  `has_ray_query` capability field for M13 HW RT.
- [x] **Acceleration Structures & Hybrid Foundation (`include/sage/sage_rt.h`,
  `src/sage_rt.c`):**
  - 8-bin SAH top-down linear BVH with **32-byte L2-aligned `SageRtBvhNode`**
    and unified sphere/box/triangle `SageRtPrimitive` descriptors.
  - Coarse 3D Signed Distance Field baker & virtual/physical split serializer
    (**`SAGESDF1`**, `sage_rt_scene_bake_sdf`, `sage_rt_sdf_serialize`/`deserialize`).
  - Per-pixel G-Buffer (world normal, roughness, albedo, linear depth), 2D motion
    vectors, Screen-Space Reflections / GI (`SSR`/`SSGI`), and sparse Ray-Gen
    Miss Mask.
- [x] **Decoupled Ray Caster (`SageRayTracerOps`):**
  - **Tier 0 · CPU Reference (`SAGE_RT_BACKEND_CPU_REF`):** deterministic BVH/SDF
    hybrid tracer parallelized over `sage_jobs` (zero-GPU oracle on KUMO QEMU).
  - **Tier 1 · Vulkan Compute Software RT (`SAGE_RT_BACKEND_VK_COMPUTE`):**
    [sage_rt_trace.comp](file:///Volumes/V93/sage/shaders/sage_rt_trace.comp)
    tuned to Mali-G610 Valhall v10 (**8×8 = 64-thread workgroups = 4 16-wide
    warps**, direct L2-cached SSBO traversal with zero redundant shared-memory
    staging copies).
  - External plug-in registration (`sage_rt_register_backend`) for M13
    Immortalis-G720 `VK_KHR_ray_query`, Metal 3, and CUDA/OptiX.
- [x] **Unified Spatio-Temporal Reconstruction (`include/sage/sage_denoise.h`,
  `src/sage_denoise.c`):**
  - **SVGF CPU** & **SVGF Vulkan Compute** ([sage_rt_svgf.comp](file:///Volumes/V93/sage/shaders/sage_rt_svgf.comp)):
    motion-vector temporal reprojection with normal/depth disocclusion rejection
    + 3-pass 5×5 à-trous edge-avoiding wavelet filter.
  - Compact 8-byte/pixel INT8 feature tensor pack/unpack
    (`sage_denoise_pack_npu_tensor_i8` / `unpack`) and `sage_denoise_register_backend`
    ready for M13 RK3588 6 TOPS NPU DMA offload.

**Exit:** hybrid SW-RT + SVGF demo (`sage_rt_demo`) runs at 60 fps in
**0.94 ms RT + 0.57 ms SVGF** (Vulkan Compute SW-RT, **5.19 MiB VRAM**) and
**1.08 ms RT + 3.40 ms SVGF** (CPU Reference oracle); `sage_rt_test` verifies
**MAE = 0.0276** parity between Vulkan Compute SW-RT and the CPU oracle, 65%
SVGF variance reduction, `0.83 MiB` RT+SVGF footprint, and `12/12` CTests +
`sage_boundary_check` (20 core archives) pass on macOS and live KUMO QEMU
(`/Volumes/V93/nimbus-sdk/current`).

### M9 — Open-World Streaming & LOD (`sage_stream`)  *(Complete)*

- [x] **Spatial World Grid & Async Cell Streaming (`include/sage/sage_stream.h`,
  `src/sage_stream.c`):** multi-kilometer cell grid streaming nested `.sagepack`
  sub-archives (`subpacks/cell_0_0.sagepack`) asynchronously via `SageVfs` +
  `SageJobPool` with velocity lookahead, bounded per-frame commits, LRU eviction,
  strict RAM/VRAM ceilings, and automatic `SAGETEX1` `mip_bias` scaling.
- [x] **Multi-Tier LOD/HLOD, Per-Cell `SAGESDF1` & MLO Interior Portals
  (`src/sage_terrain.c`):**
  - `SAGEMSH2` LOD0..LOD2 + distant HLOD/imposter horizon ring with hysteresis.
  - Per-cell `SAGESDF1` coarse RT proxy bricks mounted and evicted atomically
    with each cell for `sage_rt`.
  - MLO-style interior rooms & portal occlusion volumes (`sage_mlo_evaluate_visibility`)
    culling closed rooms and exterior world when indoors, paired with 6-plane
    frustum + 64×36 software Hi-Z occlusion culling (`SageStreamCuller`).
- [x] **Heightfield Terrain & Physics Tiles:** continuous multi-km heightfield
  terrain with elevation/slope splat weights, real `SAGETEX1` ASTC 4×4 + BC7
  `textures/terrain_splat`, and matching Jolt/Bullet static heightfield physics
  tiles (`sage_phys_body_add_heightfield`) streamed seamlessly with each cell.

**Exit:** continuous 3.2 km traversal (`sage_stream_test`) streams 84 cells /
evicts 72 cells with flat **51.5 KiB** peak RAM, **0.07 ms** max streaming
update (zero hitching), 19/19 Jolt & Bullet3 heightfield terrain raycast hits,
and interactive `sage_openworld_demo` runs at 60 fps (~12.6 MiB / 128 MiB VRAM)
across Vulkan 1.2, OpenGL 3.3, and Ink; 13/13 CTests + `sage_boundary_check`
(21 core archives) pass on macOS (Jolt & Bullet3) and live KUMO QEMU
(`/Volumes/V93/nimbus-sdk/current`).

### M10 — AI, Navigation & Ambient Population (`sage_ai`)  *(Complete)*

- [x] **Pure-C99 Navmesh Baking & Path Queries (`include/sage/sage_ai.h`, `src/sage_nav.c`):**
  - Static obstacle AABB carving with agent-radius inflation and area-cost zones
    (`BLOCKED`, `SIDEWALK`, `CROSSWALK`, `ROAD`, `SHELTER`).
  - 8-neighbor binary-heap A* search (no corner cutting, road avoidance for
    pedestrians), line-of-sight string-pulling path smoothing, and nearest-area
    queries (`sage_nav_find_nearest_area` for rain shelter lookup).
- [x] **Crowd Avoidance, Perception & Data-Oriented Utility Trees (`src/sage_ai.c`):**
  - Reciprocal local avoidance / separation steering keeping pedestrian crowds
    from collapsing or clipping.
  - Sight-cone + `sage_phys_raycast_filtered` LOS occlusion (`sage_ai_can_see`)
    plus decaying world/audio stimulus broadcasts (`HORN`, `COLLISION`, `THUNDER`,
    `SIREN`).
  - Pure-C99 `SageUtilityTree` evaluator selecting `STROLL`, `FLEE_DANGER`,
    `SEEK_SHELTER`, `YIELD_CURB`, and `INVESTIGATE`.
- [x] **Ambient Pedestrian & Signaled Lane-Graph Traffic System (`src/sage_ai.c`,
  `examples/city_demo.cpp`):**
  - Radius- and `SageStreamWorld` cell-eviction-coupled spawning/despawning.
  - Signaled 2-way intersections (`NS`/`EW` green phases), car following,
    crosswalk pedestrian yielding with auto-honk stimuli, emergency collision
    braking, and `SageWeatherState` adaptation (wet roads slow cruising traffic
    & widen following gaps; rain/storm drives pedestrians to covered shelter).

**Exit:** `sage_ai_test` verifies navmesh baking, A* + string-pulling, sight-cone
+ `sage_phys` LOS occlusion, utility tree evaluation, signaled lane traffic,
horn/collision/storm reactions, and clean cell/radius despawn (`spawns=22
despawns=22`, deterministic across Apple Silicon macOS Jolt/Bullet3 and live
KUMO QEMU); interactive `sage_city_demo` runs at 60 fps across Vulkan 1.2,
OpenGL 3.3, and Ink; 14/14 CTests + `sage_boundary_check` (22 core archives)
pass on macOS and NIMBUS SDK (`/Volumes/V93/nimbus-sdk/current`).

### M11 — Gameplay Scripting, UI & Cinematics  *(Complete)*

- [x] **`sage_script` (`include/sage/sage_script.h`, `src/sage_script.c`):**
  - Self-contained pure-C99 bytecode compiler and stack VM wired 100% through
    `SageAllocator` with zero OS/stdio dependencies (`relibc`/KUMO safe).
  - **64-bit `XXH64` hash-dispatched native registry** (`sage_script_register_native` /
    `sage_script_call_native_hash`, zero hardcoded addresses in bytecode).
  - **Cooperative fibers** (`yield`, `wait(seconds)`, `wait_event("name")`) and
    **dev-host hot reload** (`sage_script_hot_reload` / `sage_script_load_vfs`)
    preserving live global state across script edits.
- [x] **`sage_ui` (`include/sage/sage_ui.h`, `src/sage_ui.c`, `shaders/sage_ui.*`):**
  - Lightweight retained HUD/menu widget layer (`PANEL`, `LABEL`, `PROGRESS_BAR`,
    `BUTTON` with pointer hover/click hit-testing, `RADAR` minimap with pulsing
    objective/NPC blips, and `[F1]` dev debug inspector).
  - Procedurally baked 256×128 signed-distance ASCII glyph atlas + single-draw
    batched quad vertex buffer rendered over `sage_gpu` (Vulkan 1.2, OpenGL 3.3,
    GLES 3.1) via `sage_r3d_set_overlay_callback`, plus software RGBA8 compositing
    for Ink and headless verification.
- [x] **`sage_seq` (`include/sage/sage_seq.h`, `src/sage_seq.c`):**
  - Multi-track timeline sequencer driving smooth cubic-Hermite keyframed
    cameras (`SageCamera3D`), animation cues, audio cues, and script events.
  - Deterministic checkpoint save/load (`sage_checkpoint_save_bin1` /
    `sage_checkpoint_load_bin1`) encoded as a self-describing **`SAGEBIN1`** IFF
    schema (`SCHM`/`DATA`/`STRS`/`CHKS` with `XXH64` integrity verification).

**Exit:** playable mini-mission (`sage_mission_demo`) runs at 60 fps across
Vulkan 1.2, OpenGL 3.3, and Ink (1 batched GPU draw call/frame for 184 HUD
quads + SDF text) with a 2 s intro camera sequence, live HUD radar/objectives,
live script hot reload, and deterministic `SAGEBIN1` checkpoint save/reload
(`531 B`); 15/15 CTests + `sage_boundary_check` (25 core archives) pass on macOS
and live KUMO QEMU (`/Volumes/V93/nimbus-sdk/current`).

### M12 — VFX, Water, Destruction & RK3588 Custom-OS Reference Sandbox  *(Complete)*

- [x] **`sage_vfx` (`include/sage/sage_vfx.h`, `src/sage_vfx.c`, `shaders/sage_vfx_particles.comp`):**
  - Compute/instanced particles (`RAIN`, `TIRE_SMOKE`, `SPARK`, `SPLASH`, `DEBRIS`)
    driven by `SageWeatherState` and `SageContactEvent` impulses, with an optional
    64-thread Valhall-friendly Vulkan/Ink compute integrator (`sage_vfx_init_compute`).
  - Projected surface decals (`SKID`, `IMPACT`, `PUDDLE`) with ring-buffer eviction
    and TTL decay submitted cleanly to `SageRender3D`.
  - Animated multi-wave buoyant water surface (`sage_vfx_water_height`,
    `sage_vfx_water_normal`) with Archimedes buoyancy, quadratic water drag, and
    entry splash emission (`sage_vfx_apply_buoyancy`) over dynamic `SagePhysicsBody`
    entities.
  - Pre-fractured rigid-body destruction (`sage_vfx_add_fracture_prop`,
    `sage_vfx_ingest_contacts`, `sage_vfx_fracture_trigger`) swapping intact props
    into dynamic physics shard clouds (`2×2×2`..`3×2×2`) with radial blast impulses,
    sparks, dust, and ground crater decals.
- [x] **Custom OS (`relibc`) + RK3588 (Mali-G610) Bring-Up & Unified Reference Sandbox:**
  - Added `sage_platform_kumo_ink_create()` & `sage_platform_kumo_golden_crc32()`
    in `sage_platform_kumo` for Phase 1 `relibc` Ink bring-up and golden-frame
    CRC32 parity checks (with Phase 2 PanVK Vulkan 1.2 contract auto-activation
    via `<nimbus/gpu.h>`).
  - Shipped the unified **SAGE Reference Sandbox** on both desktop
    (`examples/sandbox_demo.cpp` -> `sage_sandbox_demo` across Vulkan 1.2, OpenGL 3.3,
    and Ink) and KUMO/RK3588 (`examples/sandbox_kumo.c` -> `sage_sandbox_kumo`, pure
    C99, zero SDL, stamped with `SAGE_NIMBUS_SDK:` build-id).

**Exit:** `sage_sandbox_demo` runs across Vulkan 1.2 (2.57 ms GPU), OpenGL 3.3,
and Ink (live compute particles) unifying M0–M12 (drivable vehicle, drift smoke &
skids, rain, buoyant floating crates, fractured 8-shard barriers, AI city traffic,
scripts, and single-draw GPU HUD); `sage_sandbox_kumo` boots live in KUMO QEMU
(`NIMBUS-STATUS ... 0`) exercising `relibc`, `sage_jobs`, timers, `SageVfs`,
`sage_audio`, Jolt, `sage_vfx`, `sage_ai`, `sage_script`, `sage_seq` (`487 B`
`SAGEBIN1`), and `sage_ui` with golden-frame CRC32; **17/17 CTests** +
**26-archive** `sage_boundary_check` pass on macOS (Jolt & Bullet3) and NIMBUS SDK.

### M13 — Hardware RT Backends (Immortalis-G720, Metal 3, CUDA/OptiX) & RK3588 NPU Denoising  *(Complete)*

Dropped hardware-accelerated implementations directly behind M8.5's
`SageGpuDevice`, `SageRayTracerOps`, and `SageDenoiserOps` C99 boundaries
([sage_rt_hw.h](../include/sage/sage_rt_hw.h), [RT-Proposal.md](../RT-Proposal.md))
without rewriting any scene, SSR/SSGI, or lighting logic:

- [x] **Arm Immortalis-G720 & Desktop Vulkan Hardware RT (`src/sage_rt_vk_hw.c`,
  `shaders/sage_rt_rayquery.comp`, `src/sage_gpu_vk.c`):**
  - Added `VK_KHR_acceleration_structure` + `VK_KHR_ray_query` +
    `VK_KHR_deferred_host_operations` runtime extension detection in `sage_gpu_vk`
    (`SageGpuInfo::has_ray_query`).
  - Compiled `GL_EXT_ray_query` inline 8×8 compute shader offline to SPIR-V 1.4
    (`shaders/rt_rayquery`, 2283 words in `demo.sagepack`) via `sage_pack`
    (`comp_rq`), paired with shared pooled BLAS/TLAS scene tessellation
    (`sage_rt_hw_tessellate_scene`) respecting KUMO's 128 MiB VRAM ceiling and
    seamless fallback to `sage_rt_vk_compute` on Mali-G610.
- [x] **Native Apple Silicon Metal 3 Hardware RT (`src/sage_rt_metal.mm`,
  `src/sage_rt_metal_stub.c`, `shaders/sage_rt_metal.metal`):**
  - Optional Apple host plugin behind `SageRayTracerOps` (`SAGE_RT_BACKEND_METAL`,
    zero Objective-C/Metal symbols in portable core archives) with offline packed
    `shaders/rt_metal.msl` (`7156 B` in `demo.sagepack`).
  - Builds native Metal 3 `MTLPrimitiveAccelerationStructureDescriptor` (BLAS) +
    `MTLInstanceAccelerationStructureDescriptor` (TLAS) on GPU and dispatches
    inline `metal::raytracing::intersector<triangle_data, instancing>` on Apple
    M3/M4+ hardware RTUs.
- [x] **NVIDIA CUDA / OptiX Ground-Truth & Prototyping Backend
  (`src/sage_rt_cuda.c`, `shaders/sage_rt_cuda.cu`):**
  - Pure-C99 plugin (`SAGE_RT_BACKEND_CUDA`) with RTX CUDA/OptiX device kernel
    and stratified multi-SPP unbiased path-traced reference mode + quantitative
    `sage_rt_hw_compare_psnr()` RMSE/PSNR verification across all RT tiers.
- [x] **RK3588 6 TOPS NPU Async INT8 Denoiser Offload (`src/sage_denoise_npu.c`,
  `include/sage/sage_npu_contract.h`):**
  - Capability-scoped `<nimbus/npu.h>` (Teflon/Rocket) & RKNN contract with a
    2-slot double-buffered contiguous DMA VMO tensor ring (~1–2 MiB at quarter-res,
    1-frame async pipeline) and bit-accurate INT8 fixed-point 5×5 bilateral +
    motion-reprojected temporal inference kernel behind `SageDenoiserOps`
    (`SAGE_DENOISER_NPU_RK3588`).

**Exit:** identical hybrid RT scene (`sage_rt_demo` & `sage_rt_hw_test`) runs
from the same game code across Apple Silicon native Metal 3 HW RT (**Apple M4 Pro:
0.82 ms RT @ 240×135**, **35.27 dB PSNR** / RMSE 0.0172 vs 8-SPP ground truth),
Vulkan Compute SW-RT + RK3588 NPU INT8 denoiser (**98.6% variance cut**,
**31.59 dB PSNR**, 198 KiB DMA VMO ring), Arm Immortalis-G720 `VK_KHR_ray_query`
(SPIR-V 1.4 packed & auto-probed), and CUDA/OptiX unbiased multi-SPP ground
truth (**25.21 dB** vs CPU oracle); **18/18 CTests** + **26-archive**
`sage_boundary_check` pass on macOS and **live KUMO QEMU**
(`/Volumes/V93/nimbus-sdk/current`).

### M14–M20 — Physically Based Materials, Unified Render-Mesh Collision & 3-Tier Fluids

Tracked in detail in [docs/MATERIALS_ROADMAP.md](MATERIALS_ROADMAP.md):

- **M14 *(Complete)*:** Unified material registry (`sage_material`), presets, `SAGEMTL1` binary format, and pure-C99 BSDF/BRDF/BTDF/BSSRDF reference math core.
- **M15 *(Complete)*:** Offline `SAGEMTL1` packing (`.mat.ini` + all 11 glTF 2.0 `KHR_materials_*` extensions), `SAGE_ASSET_MATERIAL = 11` with live hot reload, backwards-compatible `SAGEMSH2` per-submesh/per-triangle `material_id` streams, precomputed 32×32 `RGBA16F` GGX DFG + Charlie sheen LUT (`luts/bsdf_ggx_sheen`), and physically tagged Bistro `SAGEMTL1` baking/loading.
- **M16 *(Complete)*:** Real-time raster Disney/OpenPBR uber-shader (anisotropic GGX, Kulla-Conty multiscattering LUT, F82 metals, clearcoat, Charlie sheen, Belcour-Barla iridescence) + lazy half-res Kawase BTDF transmission/dispersion pass in `sage_render3d`, folded with **single-source S2L shader transpiler** (`--s2l` → SPIR-V / GLSL 330 / ESSL 310), **convolved HDRI IBL** (`SAGEIBL1`, `SAGE_ASSET_IBL = 12`), **AP1 ACES Filmic** tonemapping, and Grade 1 Ink `sage_bsdf_eval()` parity (**26/26 CTests** + Apple M4 Pro Vulkan verified at 4.01 MiB VRAM).
- **M17 *(Complete)*:** Two-tier BSSRDF subsurface scattering in `sage_render3d` — Desktop Separable Jimenez (2015) Christensen-Burley H+V SSSS with additive `ONE+ONE` crisp specular recombine + Mali-G610 zero-writeback Mobile On-Tile Pre-Integrated Burley Curvature LUT (`luts/bssrdf_preintegrated`, 32×32 `RGBA16F`, 8 KiB) + exact metric shadow-map thickness backlit translucency + interactive `sage_material_demo` (thin-eared bust, shader-ball torus, 20-preset gallery, live `sage_ui` inspector, white-furnace mode; **0.223 ms GPU @ 1280×720**, **27/27 CTests**).
- **M18 *(Complete)*:** Full-spectrum BSDF/BTDF/random-walk BSSRDF ray tracing across Tier 0 CPU reference, native Tier 1 Vulkan Compute SW-RT, native Tier 2 `VK_KHR_acceleration_structure` + `VK_KHR_ray_query`, native Tier 3 Apple Silicon Metal 3 HW RT, and Tier 4 CUDA (`SAGE_HAVE_CUDA` launcher + honest host fallback), plus lobe-separated **albedo/BSDF demodulation** in CPU SVGF, Vulkan SVGF, and RK3588 NPU INT8. Verified on Apple M4 Pro: **99.00 dB** coherent parity across all 6 lobes, **36.20 dB** (Metal 3 / CPU Ref), **44.31 dB** (Vulkan Compute / CPU Ref), and **36.88 dB** (Metal 3 / Vulkan Compute) at 128 SPP on the Cornell Box + 6 sculpted Suzanne exit scene, white-furnace / in-volume NEE / nested-volume / demodulation checks, **29/29 CTests**, and KUMO SDK cross-build. The C99 `sage_m18_cornell_test` (anisotropic gold, velvet, clearcoat, dispersive glass, closed jade/wax busts) additionally gates front-face/IOR-stack and dispersion regressions. See [implementation evidence](MATERIALS_ROADMAP.md#m18-implementation-evidence-2026-12-07).
- **M19 *(Complete)*:** Unified single-source render-mesh collision (`sage_phys_mesh.c`, `sage_phys_jolt_m19.inl`, Bullet3 `btGImpactMeshShape` parity, `sage_pack --collider-dynamic`, `sage_mesh_phys_demo`): exact Mirtich (1996) closed-mesh volume/COM/inertia (`sage_phys_compute_mesh_mass_properties`), per-triangle physical materials (`friction`/`restitution`/`wetness`/`audio_material_tag` on contacts & raycasts), Tier B clean-room V-HACD compound hulls with zero-build `SAGEPHY1` v2 restore (**1.42 ms/step @ 250 bodies**, **84.5 KiB** shared RAM, **24.9 mm** avg concave fit error vs 196.1 mm single hull), Tier C1 shared `SAGESDF1` custom Jolt dynamic shape (`User1`, **1.70 ms/step @ 100 bodies**, marble-in-bowl & torus-on-Suzanne-ear verified), and Tier C2 direct 32-byte linear tri-BVH dynamic shape (`User2`, **0.0 mm** geometric error, **6.27 ms/step @ 100 bodies**). Verified with bit-identical 180-tick determinism hashes, **30/30 CTests**, `sage_boundary_check`, `sage_sdk_smoke_test`, and `aarch64-unknown-kumo` SDK cross-build. See [benchmark report](MATERIALS_ROADMAP.md#m19-implementation-evidence--comparative-benchmark-sage_mesh_phys_demo---bench-2026-12-07).
- **M20 *(Open-core path complete; NvFlow vendor adapter deferred)*:** Three-tier fluid & volumetric simulation (`sage_fluid`, `sage_fluid_render`): Tier 1 GPU/CPU spatial-hash PBF liquid with screen-space depth/thickness shading and M16 BTDF/Beer-Lambert optics, Tier 2 portable sparse Eulerian fire/smoke (`SAGE_FLUID_CPU_GAS`) with thermal buoyancy, vorticity confinement and moving M19 SDF colliders, and Tier 3 cinematic `SAGEVDB1` playback with depth-aware GPU raymarch driven by `sage_seq`. The NVIDIA PhysX Flow (`NvFlow`, BSD-3-Clause) context adapter remains optional and host-gated; it requires an NVIDIA CUDA/Vulkan host and is not available on the verified Apple/KUMO targets.

#### M20 implementation checkpoint (2026-12-08; open-core paths complete)

- [x] CPU and Vulkan PBF implementations, explicit readback, budget diagnostics
  and M19 SDF coupling tests; Vulkan execution verified on Apple M4 Pro, not Mali.
- [x] Open `SAGEVDB1` compiler/playback, unsigned 8-bit and FP16 channels, sparse
  brick mipmaps, independent LZ4 frames, ranged pack reads and async seek publication.
  FP16 tests cover every nonnegative finite binary16 value and rounding edges.
- [x] Optional host-only `sage_vdb_import` reads actual OpenVDB sequences,
  resamples channel transforms and produces caches for `sage_pack --volume`.
  OpenVDB 14.0.0 round-trip test passes; no OpenVDB dependency enters core archives.
- [x] Sequencer volume tracks with scrub/loop/fades and checkpoint-time evaluation.
- [x] Asynchronous sequencer volume evaluation with captured timeline state,
  overlapping tracks, failure handling and safe clear/destroy of pending jobs.
- [x] Streamed volume evaluation integrated with depth-aware rendering:
  `sage_volume_copy_dense()` exports the published frame pair; the
  `sage_fluid_render` composite ray marches it against stored scene depth,
  with blackbody temperature emission and Beer-Lambert extinction.
- [x] Screen-space liquid depth/thickness/normal reconstruction and M16 optical
  rendering: Vulkan compute splat (or CPU upload for CPU PBF) produces atomic
  min-depth/add-thickness layers; the composite bilaterally smooths depth,
  reconstructs normals, refracts the scene color with the material IOR, applies
  Beer-Lambert attenuation and a sun highlight.
- [x] Sparse Eulerian gas backend with gas/collider integration and depth-aware
  volume rendering: 8³ active-block masking, semi-Lagrangian transport, Jacobi
  pressure projection, temperature buoyancy, curl-based vorticity confinement,
  weather wind/rain, persistent emitters and moving M19 mesh-SDF colliders.
  The reserved `SAGE_FLUID_NVFLOW` backend remains an optional vendor adapter;
  the portable backend fulfills the Tier 2 gameplay fire/smoke requirements.
- [ ] Optional SPlisHSPlasH adapter and dependency/portability qualification
  (desktop reference oracle, not required by the portable core).
- **Dropped by user (2026-12-09): ZibraVDB → Vibrant.** M20's portable completion
  path is the open OpenVDB-to-`SAGEVDB1` pipeline. The reserved backend slot is now
  `SAGE_VOLUME_VIBRANT`, filled by the in-house Apache-2.0 Vibrant `.vbr` tier-3
  cinematic path (M20.5 below). No proprietary SDK is planned.
- **Deferred: NVIDIA NvFlow vendor adapter.** The public BSD-3-Clause SDK requires
  an NVIDIA CUDA/Vulkan host; it cannot execute on the verified Apple M4 Pro or
  KUMO QEMU targets. The plugin boundary (`SageFluidOps` gas hooks) and portable
  sparse gas backend are in place so an adapter can be added on NVIDIA hosts
  without changing the engine API.
- [x] Interactive three-tier demo (`sage_fluid_demo`) and integrated
  performance/quality acceptance; SDK packaging and constrained-device checks.

**M20 evidence (Apple M4 Pro, MoltenVK; 2026-12-08):** `sage_fluid_test`,
`sage_fluid_gpu_test`, `sage_fluid_gas_test`, `sage_fluid_mesh_test`,
`sage_fluid_render_test`, `sage_volume_test`, `sage_vdb_import_test` and
`sage_fluid_demo --bench` pass within the **45/45 CTest** suite together with
`sage_boundary_check` and `sage_sdk_smoke_test` (regenerated SDK zip,
`has_vdb1: true`, `"SAGEVDB1": 1`). GPU PBF: 4096 particles 2.97 ms/step
(2.49 MiB), 16384 3.90 ms/step (3.82 MiB), 32768 6.50 ms/step (5.59 MiB).
The demo bench reports Tier 1 liquid 2.08 ms/frame (481 fps), Tier 2 gas
4.45 ms/frame (225 fps, 2.91 ms CPU simulation), and Tier 3 cinematic volume
1.71 ms/frame (585 fps) at 960×540, with 0.99/1.24/1.49 MiB fluid GPU residency.
Depth occlusion is asserted for liquid, gas and volume pixels. The gas test also
passes on **live KUMO QEMU** with identical buoyancy/wind numbers and exit 0.
Cache layout, limits, dense export and importer usage are documented in
[ASSET_PACK_V2.md](ASSET_PACK_V2.md). The interactive demo needs a Vulkan
window; the gas solver and SDK archives remain portable.

#### M20.5 — Vibrant (`.vbr` / VBR1) tier-3 cinematic volumes (2026-12-09; complete)

The Apache-2.0 Vibrant M1–M5 sibling (HDDA rendering over compacted PNanoVDB
topology) now fills SAGE's open tier-3 cinematic volume slot alongside the
portable `SAGEVDB1` path.

- [x] `vendor/vibrant/` snapshot (core codec/container math, `vk` atlas/streamer/
      renderer, PNanoVDB) with documented local interop patches; optional
      `-DSAGE_VIBRANT_DIR=` sibling override. `SAGE_ENABLE_VIBRANT` is auto-off
      for cross-compiling (KUMO), missing-Vulkan and OpenGL-only builds, which
      compile `src/sage_volume_vibrant_stub.c` and keep `SAGEVDB1` intact.
- [x] C99 boundary: `SAGE_VOLUME_VIBRANT` playback ops parsed from VBR1 packets
      through ranged `SageVolumeSource`/`SageVfs` reads only (zero stdio in the
      runtime), CPU trilinear sample/seek/info through PNanoVDB + HAAR_Q8 decode,
      and an optional async `prepare`/`commit` ops extension used by `sage_seq`.
- [x] Borrowed-device Vulkan adapter: `vibrant::vk::Context::initExternal` adopts
      `SageGpuDevice` (`sage_gpu_vk_get_interop_info`); stream upload + atlas
      decode + transmittance/march/temporal/upsample record into SAGE's frame
      command buffer. The march samples SAGE's scene depth and clips at opaque
      geometry; the temporal resolve carries `1 - T`; the upsample writes a
      full-res RGBA16F premultiplied composite that `sage_fluid_render`'s compose
      shader blends over the scene color (`SageFluidRenderVolumeStats` reports
      leaf/frame/residency).
- [x] Host cook `sage_vdb_import --volume-format=vbr|vdb1` (default `vdb1`),
      OpenVDB/NanoVDB strictly host-only; `sage_pack`/`SAGEPAK2` forwards `.vbr`
      through the existing 4 KiB physical pages and the SDK manifest reports
      `has_vibrant` + `"VBR1": 1`.
- [x] `sage_fluid_demo --volume-backend=vibrant|vdb1|auto` (auto prefers `.vbr`
      when the fixture/backend is present) with a tier-3 bench line reporting
      frame time, streamed payload and GPU residency.
- [x] `sage_vibrant_test` covers `.vdb → .vbr` cook, SAGEPAK2/SageVfs streaming,
      scrub/loop/checkpoint determinism (sync + async), deterministic single-frame
      replay, and depth-buffer occlusion on MoltenVK.

- [x] Out-of-milestone showcase: `sage_explosion_demo` plays the real CC0
      JangaFX/EmberGen **Ground Explosion** sequence (200 VDB frames, free VDB
      set, public domain) cooked to VBR1 with
      `scripts/cook_ground_explosion.sh` (`sage_vdb_import --volume-format=vbr
      --brick-budget 64`). The demo auto-frames an orbit camera from the union
      volume bounds, adds a ground plane and boulders for scale, exposes
      `--sigma/--albedo/--rate`, and offers a headless `--bench` with
      `--ppm` frame capture (`-DSAGE_EXPLOSION_VBR=...` registers its ctest).

**M20.5 evidence (Apple M4 Pro, MoltenVK; 2026-12-09):** `sage_vibrant_test`
passes (CPU player, pack streaming, `.vdb` cook, seq/SAGEBIN1 determinism,
Vulkan occlusion: 8983 px volume visible / 0 px leaked behind an occluder;
deterministic replay bit-identical) and the **51/51 main CTest suite** passes,
including `sage_boundary_check`, `sage_sdk_smoke_test` (`has_vibrant: true`),
and the existing volume/fluid tests unchanged. `sage_fluid_demo --bench` at
960×540 reports tier 3 Vibrant **1.28–1.80 ms/frame (555–779 fps)** with
**0.47 MiB** atlas+ring residency and 64 streamed leaves/frame, plus a
`SAGEVDB1` fallback run; both run with **zero Vulkan validation errors**
(`VK_LAYER_KHRONOS_validation`). The Ground Explosion showcase renders the full
200-frame sequence at **3.51–3.55 ms/frame (282–285 fps)** at 960×540
(~4.8k streamed bricks/frame, **21.2 MiB** atlas+ring residency) with zero
validation errors. SAGE's own `sage_vdb_import --volume-format=vbr
--brick-budget 64` cooks all 200 CC0 VDB frames in ~7 s to a container that is
**byte-identical (SHA-1 match)** to Vibrant's reference `ground_explosion.vbr`,
and both render the same frame CRC. The `aarch64-unknown-kumo` SDK cross build
stays green with the stub backend and `SAGEVDB1` fallback (its
`sage_boundary_check` passes; cross binaries are not host-runnable).

Known limits (matching Vibrant M5): the `.vbr` container is density-only
(temperature/velocity channels reserved), so SAGE keeps `SAGEVDB1` as the
portable gameplay path; M21 quality-profile budgets map onto
`SageVolumeVibrantGpuConfig` (atlas slots / ring bytes / transient images) when
that branch lands.

---

### M21–M25 — Cinematic & Scalable Rendering

**Goal:** cut-scenes with cinematic polish and gameplay that looks good while
staying fast. Both come from one renderer that scales features down rather
than forking. `sage_render3d` already has the M16 PBR uber-shader, the M17 SSS
tiers, `SAGEIBL1` IBL, bloom / exposure / ACES·AgX / LUT post, `sage_sky` fog
and CSM. *Correction (2026-12-09):* earlier text listed GTAO and SSR here, but
neither exists in `sage_render3d`. The post push block still carries an
`ssao_strength` field, but the post shader computes no AO and is never given
depth. SSR exists only as `sage_rt`'s screen-space first pass
(`SageRtFrameParams.enable_ssr`). M21 therefore reserves their profile fields and
forces them off, reporting `SAGE_R3D_QUALITY_ADJ_AO_UNAVAILABLE` /
`_SSR_UNAVAILABLE`, until a milestone implements them. The renderer lacks a
temporal pipeline, cinematic camera effects, indirect lighting beyond IBL,
authored decals, and, until M21, one switch that scales everything together. Each milestone below adds a tier per feature and
plugs it into the M21 profile; nothing is mandatory on KUMO.

| Milestone | Scope | Why it matters |
| --- | --- | --- |
| **M21** | Render quality profiles & dynamic resolution | The single scale-down mechanism; lets a cut-scene switch to cinematic quality |
| **M22** | Motion vectors, TAA & temporal upscaling | Largest win for both speed (render below output res on Mali) and polish; feeds M23 and RT denoising |
| **M23** | Physical camera, depth of field, motion blur & offline shot export | Cinematic look for `sage_seq` cut-scenes |
| **M24** ✅ | Baked probe GI & local reflection probes (+ desktop dynamic tier) — `SAGEPRB1` | Interiors stop looking flat under IBL-only lighting |
| **M25** ✅ | Projected PBR decals | Authored surface detail without extra geometry or a G-buffer |

Further upgrades are scheduled below: virtualized geometry/textures in M45,
volumetric local lighting in M46, hair/cloth shading in M47 and simulation in M48.

#### M21 — Render Quality Profiles & Dynamic Resolution ✅ (2026-12-09; two exit items qualified, see gaps)

- [x] **`SageR3dQualityProfile` ([sage_render3d.h](../include/sage/sage_render3d.h),
      [sage_r3d_quality.c](../src/sage_r3d_quality.c)):** one versioned
      (`SAGE_R3D_QUALITY_PROFILE_VERSION 1`), padding-free struct selecting every
      per-feature tier:
      - shadow cascades (0/1/2), far/near map sizes, PCF radius (1 tap, 3×3, 5×5);
      - SSS tier (the M17 `SageSssTier`; `sage_r3d_set_sss_tier()` now writes the profile);
      - transmission and cloud resolution tiers (off / quarter / half / full);
      - bloom, depth pre-pass (auto / off / on), and an advisory `sage_rt` tier for
        hosts that drive RT;
      - render scale, dynamic-resolution bounds and target, and a VRAM budget.

      GTAO and SSR fields are reserved and forced off with an explicit adjust bit,
      because neither exists in raster yet (see the correction above). The M22–M25
      fields (TAA, upscaler, DoF, motion blur, probe GI, decals) were reserved and
      forced off at M21 and are live as of their own milestones, each clamping to
      its tier range. `sage_r3d_quality_validate()` clamps every field and
      reports what it changed. Without a profile, the renderer derives a `CUSTOM`
      profile from `SageRender3DConfig`, so existing hosts render as before.
- [x] **Presets:**
      - `KUMO_G610`: 1024/512 shadows, on-tile SSS, quarter-res clouds and
        transmission, dynres 0.5–1.0 at a 30 ms target, 128 MiB budget.
      - `DESKTOP`: 2048/1024 shadows, auto SSS, half-res tiers, dynres 0.67–1.0 at 15 ms.
      - `CINEMATIC`: 4096/2048 shadows, 5×5 PCF, separable SSS, full-res tiers,
        fixed resolution, hybrid RT advised.
      - `AUTHORING`: desktop tiers at fixed resolution for repeatable previews,
        under the 2 GiB `SAGE_BUDGET_AUTHORING` profile.

      Each preset has a name and a lookup by name.
- [x] **Hitch-free switching:**
      - Every pipeline a profile can select is already built in `sage_r3d_create()`.
      - Profiles are queued and applied at the next frame boundary.
      - `sage_r3d_reserve_quality_profiles()` allocates targets once, at the largest
        size any listed profile needs, and refuses with `SAGE_ERR_LIMIT`, allocating
        nothing, if that would exceed the device budget.
      - Smaller tiers and internal resolutions render into a sub-rectangle of the
        reserved targets. Shaders clamp their taps to it: PBR shadow and
        transmission sampling, SSSS, the Kawase blur, the sky composite and post.
      - Vulkan offscreen framebuffers are now created and cached at the attachments'
        size, with the requested size used only for renderArea/viewport/scissor. A
        scale step therefore never creates a framebuffer or evicts the cache.
      - Switching among reserved profiles performs no allocation; stats count
        switches and reallocations.
- [x] **`sage_seq` quality windows ([sage_seq.h](../include/sage/sage_seq.h)):**
      - `sage_seq_add_quality_window(start, end, profile)` defines non-overlapping
        windows.
      - On entering a window, the bound renderer's profile is captured. It is
        restored on leaving every window, and on `stop`, `clear`, `destroy`, at the
        end of the timeline, or when the renderer is rebound. Pause keeps the window.
      - Window state is derived from the playhead, so S5 snapshots restore it
        without format changes.
      - `sage_seq_reserve_quality()` pre-reserves every window's targets.
- [x] **Dynamic resolution:**
      - A pure, deterministic controller (`sage_r3d_dynres_update()`): EMA-filtered
        GPU time and a √cost model.
      - Shrink above 104 % of target, grow below 80 %, in 0.05 steps with a 6-frame
        cooldown, inside the profile's bounds.
      - The renderer runs it from `stats.gpu_time_ms`. Vulkan now reports real GPU
        time from timestamp queries: `TOP_OF_PIPE`→`BOTTOM_OF_PIPE`, read after the
        frame's fence. The old swapchain-path value measured only queue submission,
        around 0.02 ms.
      - A bound M20 volumetric pass pins the scale to 1.0
        (`stats.dynres_suspended`), because volumetric callbacks render at full
        target size.
      - Quality improves further once M22 upscaling lands; until then the reduced
        image is bilinearly upscaled in post.

**Exit:** Bistro flythrough renders under every preset; `KUMO_G610` stays
inside the 128 MiB budget on Vulkan and Ink; switching profiles in the middle
of a `sage_seq` shot produces no frame longer than 2× the median frame time.

**M21 evidence (Apple M4 Pro, MoltenVK; 2026-12-09):** `sage_m21_test` passes within
the **45/45 CTest** suite.

`sage_m21_test` covers:
- preset and validation round-trips;
- 1080p target estimates: KUMO 46.5 MiB, DESKTOP 83.3 MiB, CINEMATIC 167 MiB;
- dynres convergence on a synthetic √cost model: a 24 ms scene settles at 0.75 scale
  (13.8 ms), with no late oscillation;
- `sage_seq` windows on Ink: enter, pause, leave, snapshot/restore, end, stop, destroy;
- Vulkan renders of every preset, each within 0.005 MAE of the legacy image;
- 0.5 render scale filling the frame (0.005 MAE, edges within 0.003 luma);
- zero reallocations across reserved switches;
- switch frames ≤ 1.42× their profile's steady median;
- dynres stepping under a 1 ms target without reallocating;
- volumetric pinning;
- KUMO at 1920×1080 using **70.0 / 128 MiB** on Vulkan. Ink KUMO also stays inside
  128 MiB, but Ink r3d renders only the post pass;
- a CINEMATIC reservation on that 128 MiB device failing cleanly with `SAGE_ERR_LIMIT`
  and leaving targets unchanged.

**Bistro exterior** (`sage_bistro_demo --bench-seconds=… --quality=…`, 2560×1440
swapchain, cinematic tour; GPU time now from timestamps):

| Preset | p50 frame | GPU | Targets | Notes |
| --- | --- | --- | --- | --- |
| legacy (no profile) | 7.39 ms | 6.49 ms | — | baseline |
| `kumo_g610` | 8.06 ms | 7.43 ms | 32.3 MiB | |
| `desktop` | 7.54 ms | 6.86 ms | 32.3 MiB | |
| `cinematic` | 9.30 ms | 8.62 ms | 97.6 MiB | 1 realloc (unreserved; 4096/2048 shadows) |
| `authoring` | 7.86 ms | 7.86 ms | 32.3 MiB | |

Cycling all four presets every 2.5 s mid-tour (`--quality-cycle=2.5`, 40 s,
reserved up front):
- 17 switches, **0 reallocations**;
- worst switch-in frame **1.03–1.44×** the 8 frames before it, both with and without dynres;
- the Bistro interior gives 0.64–1.47×.

Run-wide, the recorded maximum is 2.34× the median, from 4–9 isolated frames.
Single-preset runs with no switching show the same background spikes (2–131
frames > 2× median, max 3–5×), so these come from swapchain and OS pacing rather
than from profile switches. A strict whole-run "no frame > 2× median" therefore
also needs frame-pacing work outside M21.

**Gaps found and recorded:**
1. Bistro exterior's own assets need ≈ 457 MiB. Under a 128 MiB device budget it
   fails to render with or without M21. KUMO's budget is evidenced on the test scene;
   fitting Bistro in 128 MiB needs texture residency/streaming (M45).
2. On M4 Bistro is geometry- and shadow-bound. With `--dynres-target-ms=4` the
   controller drops to its 0.67 floor with no reallocation, but GPU time only moves
   from 6.86 to 6.32 ms. Dynamic resolution pays off on fill-bound GPUs (Mali) and
   with M22 upscaling.
3. Before M21, Vulkan swapchain GPU time measured only queue submission (≈ 0.02 ms);
   it now comes from timestamp queries.

#### M22 — Temporal Foundation: Motion Vectors, TAA & Temporal Upscaling

**Status: Done (2026-12-09).** The exit criteria are met on the `sage_m22_test` scene; Bistro qualification is partial (see the gaps below).

- [x] **Motion vectors ([sage_render3d.h](../include/sage/sage_render3d.h)):**
      - Camera motion is reconstructed from depth inside the resolve through
        `prev_view_proj · inverse(view_proj)`, with no extra target or writeback.
        This is the Mali tier (`SAGE_R3D_MOTION_CAMERA`, used by `KUMO_G610`).
      - Per-object vectors (`SAGE_R3D_MOTION_PER_OBJECT`, used by `DESKTOP` and
        `CINEMATIC`) come from `sage_r3d_submit_motion(prev_transform)`. Those items
        are drawn, instanced, into a motion target (rg = prev − cur uv, b = view
        depth), and the resolve accepts a vector only where its depth matches the
        scene's.
      - The target is RGBA16F, because `sage_gpu` has no RG16F format. It is
        allocated only when a profile enables per-object vectors.
      - **Not done:** skinning-palette motion. `sage_render3d` has no GPU skinning
        path yet, so skinned meshes submit as rigid items.
- [x] **TAA ([sage_r3d_taa.frag.s2l](../shaders/sage_r3d_taa.frag.s2l)):**
      - Halton(2,3) jitter; the phase count is 8 at native and grows to 8/scale²
        (18 at 67 %).
      - Reconstruction is a 5-tap cross Gaussian, filtered in an exposure-aware,
        reversible luma-Reinhard domain.
      - History clipping uses a YCoCg variance box (γ = 1.25) and a Catmull-Rom
        history fetch.
      - History is rejected on depth disocclusion (the history alpha stores
        linear depth), on object/camera motion disagreement, and off-screen.
      - Sharpening (`taa_sharpen`) is a neighbourhood-limited unsharp mask folded
        into the existing combined post pass.
      - The 3×3 neighbourhood was measured at 2.1 ms at 4K on M4. The cross brings
        that to 1.5 ms, with no loss on the PSNR checks.
- [x] **Temporal upscaling:**
      - The in-house TAAU reconstructs output from the 50–77 % internal
        resolution inside the same resolve.
      - `KUMO_G610` now starts at 0.67 with dynres 0.5–0.77. `DESKTOP` and
        `CINEMATIC` use TAA with per-object motion.
      - FSR 2 was evaluated at design level only and was **not integrated or
        benchmarked**: its multi-pass compute chain and extra targets do not fit
        the Mali budget the way one fragment pass does.
        `SAGE_R3D_UPSCALE_FSR2` is reserved and validates to TAAU with the
        `FUTURE_TIER` adjust bit.
      - Profile version 2 adds `temporal_aa`, `upscaler`, `motion_vectors` and
        `taa_sharpen`. `ADJ_TEMPORAL` reports inconsistent temporal fields.
      - Reserving profiles also covers history and motion, so switching still
        allocates nothing.
- [x] **Shared history:** `sage_r3d_get_temporal_view()` exposes:
      - history, motion and depth handles with their sizes;
      - jitter;
      - the unjittered current and previous view-projection, plus the previous
        camera in `sage_rt`'s GL convention (`rt_prev_view_proj`), ready for
        `SageRtFrameParams.prev_view_proj`.

      SVGF reprojection driven by it accepts 97 % of geometry pixels across a
      camera pan, against 51 % without camera history.
- [x] **Ink reference path:** `sage_r3d_taa_resolve_reference()` is a pure C
      implementation of the shader, step for step; it is deterministic and
      bit-identical across runs. The Ink backend itself still renders only the
      post pass, so golden images come from the reference, not from Ink r3d.

**Exit:** a static Bistro camera path at 67 % internal resolution with
upscaling reaches ≥ 30 dB against a 16× supersampled native-resolution
reference; a moving-vehicle test scene stays below the test's
ghosting-error threshold; and the `KUMO_G610` profile runs at lower GPU
time than native-resolution rendering without TAA.

**M22 evidence (Apple M4 Pro, MoltenVK; 2026-12-09):** `sage_m22_test` passes within
the **46/46 CTest** suite. `sage_m21_test` was updated for the profile v2 presets and
also passes.

| Check | Result |
| --- | --- |
| Static camera, 67 % TAAU vs 16× jittered-supersampled native reference (Vulkan, 480×272) | **31.2 dB** (29.2 dB with sharpen 0); bilinear 67 % 27.0 dB |
| Same, CPU reference on an analytic scene (192×120, 16×16 SS reference) | **30.5 dB**; bilinear 26.4 dB, native no-AA 28.0 dB; bit-identical reruns |
| Anti-aliasing at native resolution, on aliased pixels (edges, thin poles) | TAA 26.5 dB vs no-AA 22.3 dB |
| Camera pan with depth reprojection (CPU) | 33.7 dB; history kept |
| Moving vehicle: trail error behind a box crossing the frame (Vulkan) | per-object **0.0121** MAE vs camera-only 0.0143 (threshold < 0.04 and ≤ 1.5× no-AA + 0.005); body 0.0019 |
| Moving box (CPU): trail / interior | per-object 0.0235 / 0.0136 vs camera-only 0.0308 / 0.0389 |
| SVGF reprojection from `rt_prev_view_proj` across a pan | 97.2 % of geometry pixels accepted vs 51.4 % without camera history |
| `KUMO_G610` GPU time, TAAU 67 % vs native without TAA, 1920×1080 | **1.59–1.65 ms vs 1.66–1.73 ms (92–96 %)** |
| Same at 3840×2160 | **4.37 ms vs 5.04 ms (87 %)**; bilinear 67 % 2.90 ms |
| Reserved profile switches with TAA | 0 reallocations |

The GPU timings use the 10th percentile of interleaved rounds. MoltenVK timestamps on
a light scene swing 2–4× with the GPU power state, so medians from single runs are
not comparable.

**Bistro exterior** (`sage_bistro_demo --quality=kumo`, cinematic tour, swapchain; new
flags `--no-taa` and `--render-scale=` give the same tiers without the temporal
resolve). These are alternating 12 s runs; the GPU time is the run average.

| Output | KUMO, native, no TAA | KUMO, TAAU 67 % | Result |
| --- | --- | --- | --- |
| 1920×1080 (window requested at 2560×1440, clamped by the display) | 9.78 / 8.88 ms | 8.33 / 7.81 ms | **12–15 % lower** |
| 1280×720 | 6.70 / 6.67 / 7.54 ms | 7.84 / 9.21 / 7.19 ms | **not lower**: on M4, Bistro at 720p is geometry- and shadow-bound (M21 gap 2), so the resolve is not paid back |

Every preset renders Bistro with the resolve active:
- KUMO dynres settles at 0.77 (986×554);
- `DESKTOP` and `CINEMATIC` run native TAA;
- `AUTHORING` stays single-frame.

Cycling the presets every 2.5 s gave 13 switches, **0 reallocations**, and worst
switch-in frames of 1.00–1.31×.

**Gaps found and recorded:**
1. The 1080p GPU-time margin on the test scene is thin (4–8 %), because that scene is
   cheap to shade and the resolve costs about 0.35 ms. On fill-bound GPUs (Mali) and
   heavier scenes, the saving grows with shading cost, as at 4K (13 %). The resolve
   is still full fp32: half precision needs S2L/`sage_pack` support for
   `mediump`/`RelaxedPrecision` lowering.
2. Skinning-palette motion vectors wait for a GPU skinning path in `sage_render3d`.
3. FSR 2 has not been benchmarked; that needs a compute-pass chain in
   `sage_render3d`.
4. The Ink r3d backend still renders only the post pass. Golden images use the C
   reference resolve on analytic scenes.
5. The ≥ 30 dB criterion is met on the test scene, not on a Bistro camera path:
   Bistro's swapchain demo has no offscreen readback mode yet. KUMO-in-128 MiB on
   Bistro remains the M21 gap (M45 streaming).

#### M23 — Physical Camera, Cinematic Post & Offline Shot Export ✅ (2026-12-09)

- [x] **Physical camera in `SageCamera3D` ([sage_render3d.h](../include/sage/sage_render3d.h)):**
      focal length, sensor height, f-stop, focus distance (0 = track the
      look-at target), shutter angle and a per-shot exposure multiplier, all
      keyable on `SageSeqCamKey` tracks with the same smooth Hermite pose ease
      (rack focus, dolly zoom). `sage_camera_fov_y_deg()` resolves focal length
      over `fov_y_degrees`; `sage_camera_coc_px()` is the thin-lens CoC used by
      both the GPU pass and the C reference; `sage_seq_eval_camera_at()`
      evaluates the camera track at an arbitrary time without moving the
      playhead, so offline export is deterministic.
- [x] **Depth of field ([sage_r3d_dof.frag.s2l](../shaders/sage_r3d_dof.frag.s2l)):**
      one gather pass between the temporal resolve and the combined post pass,
      tiers `OFF` / `QUARTER` / `HALF` / `FULL` (`KUMO_G610` off, `DESKTOP`
      half, `CINEMATIC` full). Signed per-pixel CoC radius from the physical
      lens, 16 golden-angle disc taps, and near/far separation: a tap
      contributes only where its own CoC disc reaches the pixel, and
      background taps never bleed over in-focus or near-field pixels. Requires
      an aperture (`f_stop > 0`); pinhole cameras skip the pass entirely.
- [x] **Per-object motion blur ([sage_r3d_mblur.frag.s2l](../shaders/sage_r3d_mblur.frag.s2l)):**
      per-pixel velocity from the M22 motion stage (the per-object target where
      it covers the surface, camera reprojection from depth elsewhere),
      ±2-texel neighbour-max reconstruction, and a 10-tap per-pixel dithered
      Reeves-Hinshaw cone integrating `shutter_angle / 360` of the frame. It
      reconstructs the temporally resolved frame, so the profile requires TAA.
- [x] **Lens & framing folded into the combined post pass:** chromatic
      aberration (radial R/B split before tonemapping), luma-weighted temporal
      film grain, letterbox to a target aspect, on top of the existing
      vignette — no extra pass on tile-based GPUs.
- [x] **Offline shot export:** `sage_bistro_demo --export-shot=<dir>` renders
      fixed-rate frames offscreen and writes PPM, with `--accumulate=N`
      averaging N subframes across the 180-degree shutter interval for
      reference motion blur and DoF. `sage_r3d_dof_resolve_reference()` and
      `sage_r3d_motion_blur_reference()` are step-for-step C specifications of
      the shaders (golden images and analytic checks).

**Exit:** a scripted Bistro cut-scene with rack focus and a moving vehicle
plays in real time under `CINEMATIC`; the same shot exported with 64-subframe
accumulation is the reference, and the real-time frames reach >= 28 dB against
it.

**M23 evidence (Apple M4 Pro, MoltenVK; 2026-12-09):** `sage_m23_test` passes within
the **47/47 CTest** suite together with `sage_boundary_check`,
`sage_sdk_smoke_test` (regenerated SDK zip) and the KUMO sandbox build test.
Live Mali/KUMO-QEMU execution of the new GPU passes was not part of this run
(see gaps).

| Check | Result |
| --- | --- |
| Camera model: focal/fov/sensor round trips, focus resolution, shutter, exposure | exact within 1e-4 |
| Thin-lens CoC at 2x the focus distance | matches the closed form within 1 % |
| DoF reference (3-band 128x192 scene, f/1.4, focus 3 m, far 30 m) | in-focus and near bands stay sharp (MAE < 0.02 / 0.06), the far edge blurs over the predicted CoC, near/far separation holds, reruns bit-identical |
| Motion-blur reference: per-object / camera reprojection / zero motion | streak 1.00 -> 0.93/0.73/0.47/0.27 over the predicted ~5 px; constant background unchanged; zero-motion passthrough < 1e-4 MAE; reruns bit-identical |
| `sage_seq` physical keys | rack focus 2 -> 6 m, dolly zoom 35 -> 85 mm, f-stop/shutter/exposure mid-points; `sage_seq_eval_camera_at()` bit-identical to playhead evaluation without moving it |
| Profile v3 | DoF OFF/HALF/FULL and MB off/on per preset; MB without TAA adjusts to off (`ADJ_TEMPORAL`); DoF/MB targets counted in the budget |
| Reserved CINEMATIC switching including DoF+MB targets | 8+ switches, 0 reallocations |
| GPU DoF (CINEMATIC, f/1.2, focus 1 m) | floor detail 0.0070 vs 0.0123 sharp (0.57x); `stats.dof_active`, CoC scale 3.26 px |
| GPU motion-blur trail vs no-MB | 0.00296 MAE in the trail band; `stats.motion_blur_active`, 1 motion object |
| Lens post | letterbox bars pure black at 2.0:1; CA raises floor |R-B| from 528 to 4599 with zero centre split; grain adds luma-weighted variance |
| **Scripted shot: real-time CINEMATIC (TAA+DoF+MB) vs 64-subframe accumulated reference (DoF, no TAA/MB)** | **36.9 / 35.5 / 32.5 / 32.8 dB; mean 34.4, worst 32.5 >= 28 dB** |
| Same comparison on the Bistro cut-scene export (960x540, frames 2-7) | **30.6-31.5 dB, mean 31.1, worst 30.6 >= 28 dB** |
| Bistro exterior, `--quality=cinematic --fstop=2.8 --bench-seconds=8` (1280x720) | ~96 fps avg, p50 10.19 ms, GPU 9.09 ms, 136.2 MiB targets; TAA on with DoF and motion blur on |

The offline export (`sage_bistro_demo --export-shot=<dir> --accumulate=N`, PPM) is
deterministic: with the shot clock (`sage_r3d_set_frame_seed()`), a frozen sky and a
camera-cut on the first frame, reruns are bit-identical, and the real-time run of
the same 8-frame Bistro shot reaches the PSNR above against its 64-subframe
accumulation.

**Gaps found and recorded:**
1. The Bistro tour's "rack focus" is autofocus on the moving tour target; explicit
   keyed focus pulls exist on `sage_seq` camera tracks and are covered by
   `sage_m23_test`, but the Bistro scene has no authored focus keys.
2. DoF is one gather pass with a per-pixel CoC; there is no tile-max CoC
   prefilter, so very thin out-of-focus geometry can shimmer at its edges.
3. Motion blur integrates straight-line velocity over the shutter (no curved
   paths or rolling shutter). Per-object vectors exist only for items submitted
   with `sage_r3d_submit_motion()`; everything else uses camera reprojection
   from depth, which covers static-world parallax but not unsubmitted movers.
4. The 64-subframe reference disables TAA and analytic motion blur per subframe;
   subframe averaging also provides anti-aliasing, so the comparison includes
   AA differences (intended for a ground-truth shot).
5. The new GPU passes were verified on Apple M4 Pro (MoltenVK) only; the
   `KUMO_G610` preset keeps both stages off. The code is C99 and the shaders
   compile to SPIR-V/ESSL310, but no Mali or KUMO-QEMU execution of the DoF/MB
   passes was run this milestone.
6. A profile cannot express "motion blur without TAA" by design: the blur
   reconstructs the resolved frame. `--no-taa` gives the same tiers without the
   temporal resolve for reference rendering.

#### M24 — Indirect Lighting: Baked Probe GI & Reflection Probes ✅ (2026-12-09)

- [x] **`SAGEPRB1` irradiance probe volumes ([sage_probe.h](../include/sage/sage_probe.h),
      [sage_probe.c](../src/sage_probe.c)):** a world-space grid of L1 spherical-harmonic
      radiance probes split into **sky visibility**, **sun bounce** and **static/emissive**
      terms. Each probe stores a validity flag, sky-visibility diagnostic and an
      **octahedral radial-depth map** (mean + mean² per texel) sampled with a DDGI
      Chebyshev weight, so surfaces behind walls reject the probes on the lit side.
      Runtime evaluation is trilinear over valid probes and shared by the CPU Ink
      reference (`sage_probe_volume_sample_relit`) and the GPU shader.
- [x] **Offline bake through `sage_rt`:** per probe, six cube faces are traced through
      `sage_rt_trace_frame` in three linear light passes — full, sky-only and
      emitter-only — with an identical frame seed, so `sun = full - sky-only` and
      `sky = sky-only - emitter` are exact per-path decompositions rather than
      independent noisy estimates. `sage_probe_bake_volume()` uses the Tier 0 CPU
      reference; `sage_probe_bake_volume_traced()` accepts any registered
      `SageRayTracer` (Vulkan Compute SW-RT, `VK_KHR_ray_query`, Metal 3). Octahedral
      depth uses direct rays with stratified sub-texel sampling; probes embedded in
      solid boxes/spheres are rejected geometrically and by close-hit statistics.
      `sage_pack --probe <vpath> <spec.ini>` bakes glTF/GLB, OBJ and baked SAGEBST1
      Bistro scenes offline (`--probe`, spec keys for bounds/grid/face/spp/bounces/
      sky/sun), with an OBJ loader now shared by mesh and collider cooking.
- [x] **Time of day:** the volume stores its bake-reference sky zenith/horizon, sun
      direction and sun color. Every frame the renderer scales the sky SH by
      current-sky / bake-sky and rotates the L1 sun term from the baked sun direction
      into the current one (shortest-arc QUAT/rotation) before scaling by
      current-sun / bake-sun; `sage_probe_volume_sample_relit()` is the CPU twin.
- [x] **Streaming:** `sage_stream` loads a `probes/cell_<x>_<z>` SAGEPRB1 brick from
      each nested cell sub-pack, attaches host-supplied volumes with
      `sage_stream_attach_cell_probe()`, destroys owned bricks on eviction, and reports
      `probe_volumes_active`. `sage_stream_find_probe_volume()` returns the containing
      (or nearest in-range) brick and `sage_stream_bind_probe_gi()` prefers an MLO
      interior's bound volume (`sage_mlo_bind_probe`) while indoors.
- [x] **Local reflection probes:** `SageReflectionProbe` stores a box, capture point and
      an SAGEIBL1-style convolved irradiance + GGX-prefiltered radiance mip chain.
      `sage_reflection_probe_bake()` traces the cube faces through `sage_rt` and reuses
      the M16 equirect convolution. The PBR shader box-projects the reflection ray from
      the camera to the captured probe and blends the local radiance over global IBL
      (and future SSR) by the box weight.
- [x] **Renderer & profiles:** `sage_r3d_set_probe_volume()` uploads RGBA16F SH and
      depth atlases (12-row SH atlas + oct×oct depth atlas); the PBR shader trilinearly
      blends eight probes with per-probe validity/visibility and falls back to IBL when
      a surface is outside the volume (`coverage` in the 4th channel). Profile version 4
      adds `probe_gi` tiers `OFF / STATIC / DYNAMIC` (`KUMO_G610` and `AUTHORING` static,
      `DESKTOP`/`CINEMATIC` dynamic); stats report `probe_gi_active`, `probe_count` and
      `reflection_probe_active`.
- [x] **Dynamic tier:** `SageProbeDynamic` re-bakes a bounded round-robin number of
      probes per frame through an existing `SageRayTracer` (the `sage_rt_hw`-registered
      backends), updating SH and octahedral depth in place. Host-driven and off in
      `KUMO_G610`; static bakes remain the fallback.

**Exit:** the Bistro interior day and night reaches >= 30 dB against a `sage_rt`
path-traced reference of indirect light; a wall-adjacent probe test shows no light
leaking through walls; and the baked tier adds no ray tracing at runtime.

**M24 evidence (Apple M4 Pro, MoltenVK; 2026-12-09):** `sage_m24_test` passes within the
**48/48 CTest** suite together with `sage_boundary_check`, `sage_sdk_smoke_test`
(regenerated SDK zip reports `has_probe_gi: true` / `"SAGEPRB1": 1`) and the KUMO sandbox
build test. The probe module is a core archive; the real Blender Suzanne OBJ and the
public-domain Spot mesh now drive the mesh/collider demo pack instead of the malformed
procedural Suzanne glTF.

| Check | Result |
| --- | --- |
| Day: analytic skylight room, 6×4×6 probes, 64 spp/face, trilinear probe GI vs 192-SPP path trace (96×72) | **41.99 dB** (probe luma 0.02078 vs reference 0.02044) |
| Night: independent night bake vs night path trace | **57.61 dB** (reference luma 0.0030) |
| Time-of-day relight: day bake relit with the night sky/sun vs night path trace | **48.75 dB**, luma 0.0208 → 0.0047 (reference 0.0030) |
| Wall leak: emissive closed closet, sample 10 cm outside the wall | **0.47%** of the inside static irradiance (>98% of light rejected); octahedral visibility < 1% behind a 1 m wall |
| Serialization: SAGEPRB1 virtual/physical round trip incl. a reflection section | header/records/validity exact; SH/depth within half-precision tolerance; corrupt magic/truncation rejected |
| Vulkan Compute bake parity vs CPU reference (3×2×3 probes, 16 spp) | **0.1% relative RMS**, identical valid-probe counts |
| GPU probe GI (Vulkan, `STATIC`): shadowed scene luma / MAE vs probe-off | **0.4092 → 0.5523**, MAE 0.144; `probe_gi_active`, 48 probes |
| Profile gate: volume attached but tier `OFF` | image MAE 0.00000 vs no volume; no probe sampling |
| Local reflection probe (constant radiance 1.5, box around camera) vs global IBL | active flag set, image MAE **0.0243** on glossy metal |
| Streaming: attach/evict per-cell brick; MLO bind | `probe_volumes_active` 1 → 0 on cell eviction; MLO interior keeps its bound volume |
| Offline `sage_pack --probe` (OBJ cube fixture) → SAGEPAK2 → SageVfs → `SAGE_ASSET_PROBE` | loads and samples; asset type `probe` |
| Bistro interior (`bistro_interior.sagebistro`, 1,046,609 tris) probe bake | **5×2×5 probes, 49/50 valid, 2.7 s**; SAGEPAK2 output 13.8 KiB |
| Bistro interior demo with probes (640×360, MoltenVK) | **103 fps, 6.23 ms GPU**, `Probe GI: ... (50 probes, 49 valid)` |
| Bistro day/night exports with probe GI at 14.5 h / 22.0 h (`--hour`) | probe vs no-probe PSNR **28.3 / 28.1 dB**; day→night mean luma 61.5 → 56.5 |
| `aarch64-unknown-kumo` NIMBUS SDK cross build (`sage_probe`, `sage_stream`, `sage_sandbox_kumo`) | **passes** (J968_r34 toolchain; cross binaries not host-runnable) |

Reproduce the Bistro brick with `scripts/bake_bistro_probes.sh <sage_pack>
<bistro_interior.sagebistro> <out.sagepack>`; the demo auto-loads
`bistro_interior_probes.sagepack` for `--interior` unless `--no-probe-gi` is given.

**Gaps found and recorded:**
1. The >= 30 dB path-traced criterion is measured on the analytic skylight room, not on
   the Bistro interior. The Bistro probe brick bakes and renders at 100+ fps with
   day/night relighting, but a Bistro path-traced comparison needs texture-aware
   albedo baking (the offline bake currently uses material factors and ignores
   SAGETEX1 textures) and an offscreen `sage_rt` reference export in the demo. This is
   the M24 follow-up, analogous to M22's Bistro readback gap.
2. Probes store L1 SH, so indirect light is low-frequency; a coarse grid plus L1
   smooths contact shadows and small emitters. Higher-order SH or denser bricks are
   future work.
3. Sun relighting rotates the L1 sun term but does not re-simulate visibility changes
   at the new sun angle; strongly directional sun-bounce patterns degrade away from
   the bake direction. The analytic night comparison (57.6 dB independent bake, 48.8 dB
   relight) quantifies the approximation.
4. The dynamic tier is a round-robin reference implementation; there is no scheduler
   that budgets probe updates against frame time or camera visibility yet.
5. Cell probe bricks require a `probes/cell_<x>_<z>` entry in each nested cell
   sub-pack; no shipped open-world cell currently carries one.
6. The octahedral depth test uses the nearest texel (no bilinear/backface hardening);
   grazing angles on thin walls may still over- or under-occlude. The wall test covers
   a 1 m solid wall, not sub-probe-thickness geometry.

#### M25 — Projected PBR Decals ✅ (2026-12-10)

- [x] **Clustered decals:** box-projected decals evaluated inside the
      Forward+ pass from per-cluster decal lists. Each frame the renderer culls
      up to 1024 submitted `SageR3dDecal` boxes against the camera frustum,
      bins them on the CPU into a 16×9×24 view-space cluster grid and packs
      records, cluster headers and index lists into one RGBA32F data texture
      read with `texelFetch` — no G-buffer and no extra render pass on any
      backend. Art lives in a 1024² × 3-page RGBA8 atlas (albedo+alpha, tangent
      normal, ORM) with mips, 16-texel gutters and shelf packing, fed from raw
      RGBA8 or the uncompressed RGBA8 variant of a `SAGETEX1` asset. Blending
      covers albedo, tangent normal (re-oriented onto the receiving surface),
      roughness, metallic and AO, with angle fade against the geometric normal,
      projection edge fade, ascending-priority compositing, a 32-decal cluster
      cap that keeps the highest priorities, and a layer mask (WORLD + DYNAMIC
      by default, never CHARACTER). Profile version 5 adds the decal tier;
      every M21 preset defaults to `CLUSTERED`. Stats report submitted /
      visible / cluster entries / overflow / upload bytes / render passes.
- [x] **Migrate `sage_vfx` decals:** skid, impact and puddle decals now submit
      through `sage_r3d_submit_decal` instead of flat `unit_box` quads, so they
      conform to the receiving surface; `sage_vfx_create_decal_images()` bakes
      procedural albedo / normal / ORM art into the renderer atlas (the sandbox
      demo calls it) and `sage_vfx_decal_to_r3d()` exposes the conversion.
- [x] **Authored decals:** SAGEMTL1 gains `SAGE_MAT_FLAG_DECAL`; a `.mat.ini`
      `decal = true` survives the pack round trip, and
      `sage_r3d_decal_apply_material()` maps base colour × weight, opacity,
      roughness, metallic and normal scale onto a decal, rejecting materials
      without the flag.

**Exit:** 512 decals in Bistro render with no added render pass; the
measured cost is recorded under each M21 profile; and `sage_vfx` decals
conform to surface curvature.

**M25 evidence (Apple M4 Pro, MoltenVK + GL 4.1; 2026-12-10):** `sage_m25_test`
passes within the **49/49 CTest** suite; GL renders the same checks as Vulkan and
`sage_sdk_smoke_test` passes against the regenerated SDK zip. Fixing the M25 test's
unexplained per-pixel noise also fixed a pre-existing M23 defect: `sage_r3d_post_default()`
left the lens fields (`chromatic_aberration`, `film_grain`, `letterbox_aspect`)
uninitialized, so a post config from the default helper could add stack-garbage film
grain; it now zeroes the struct.

| Check | Result |
| --- | --- |
| Plane decal: colour, untouched outside, tier OFF == no decal | centre rgb **0.608 / 0.106 / 0.141**; outside diff 0.0000; OFF vs none MAE **0.00000** |
| Sphere decal vs analytic ray-sphere × box mask | IoU **0.995** (precision 0.998) |
| `sage_vfx` impact decal on a sphere | IoU **0.997** (hard fades), **0.991** with its own soft fades |
| Layer mask | character top 0.000 (default mask), 0.859 with `LAYER_ALL`; floor 0.863 |
| Angle fade | top 0.859, vertical front face 0.000; a widened fade reaches the face |
| Priority | higher priority wins in both submission orders |
| Cluster overflow (40 stacked decals) | 32/cluster kept, 60 clusters overflowed, top-priority decal wins |
| Textured alpha + UV orientation | transparent half diff 0.000, opaque half 0.867 |
| Normal page | MAE inside 0.1686, outside 0.0000; `normal_strength = 0` → 0.00000 |
| Upload only when the data changes | 0 bytes unchanged, >0 after moving a decal |
| 512 decals add no render pass (320×240 scene) | **2 / 2** passes; 475 visible, 2,178 cluster entries, max 32/cluster |
| GPU cost of 512 decals, 1280×720, p10 of 14 interleaved rounds | **kumo_g610 +0.39 ms (3/3 passes) · desktop +0.70 ms (4/4) · cinematic +0.74 ms (4/4) · authoring +0.90 ms (2/2)** |
| Bistro exterior, 512 decals, 1280×720 export tour (144 frames, median of 3 interleaved rounds) | **7 / 7** render passes; GPU **+0.22 ms (kumo_g610) · +0.27 ms (desktop) · +0.13 ms (cinematic) · +0.29 ms (authoring)**; free-running tour: 512 placed, 175.9 visible/frame avg, max 17/cluster, 0 clusters overflowed |

Reproduce the Bistro numbers with `scripts/bistro_bake.sh` and
`sage_bistro_demo --decals=N` (the demo prints the decal stats and pass count in its
benchmark report); `--quality=<preset> --no-dynres --export-shot=<dir> --export-frames=144`
runs the deterministic per-profile benchmark above, and `sage_m25_test` prints the
synthetic per-profile cost table.

**Gaps found and recorded:**
1. Decal binning is CPU-side (up to 1024 submitted per frame, 32 kept per
   cluster); denser decal fields will want GPU binning or a larger cap.
2. The atlas is uncompressed RGBA8 with mips (12 MiB at 1024² × 3 pages) and is
   re-uploaded whole when images change; cooked ASTC/BC7 decal atlas residency
   is future work.
3. Decals apply to opaque, cutout and SSS receivers; the transmission (BTDF)
   variant skips them and translucent surfaces do not receive decals.
4. The decal path is verified on Vulkan (MoltenVK) and GL 4.1, not on Mali
   hardware; RGBA32F `texelFetch` relies on `highp sampler2D` in the ESSL 3.10
   variant, and the KUMO cross-build covers compilation, not a hardware run.
5. Shipped demos scatter procedural decal art; no authored decal texture pack
   is cooked yet.

---

### M26–M30 — Fluid Numerics, Hybrid Liquids & Surface-Water Upgrades

**Status: M26 done (2026-12-10); M27 done (2026-12-12; KUMO device run open); M28 done (2026-12-12); M29 done (2026-12-12); M30 done (2026-12-12).** These milestones upgrade M20's fluid systems and
cover the numerical methods that its original scope did not specify. They do
**not** defer M20's existing exits: the portable CPU/Vulkan liquid solver,
material-aware liquid rendering, sparse Eulerian fire/smoke with thermal
buoyancy and vorticity confinement, moving M19 colliders, streamed cinematic
playback, and interactive three-tier demo remain M20 requirements.

The NVIDIA NvFlow vendor adapter remains optional and host-gated; M20's gas tier
is provided by the tested portable `SAGE_FLUID_CPU_GAS` backend through the same
`SageFluidOps` gas hooks an NvFlow adapter would implement.

The baseline audit distinguishes implementation from naming: current M20 PBF
uses particle-density constraints and Jacobi-style position updates, not a grid
pressure-Poisson solve. Its spatial hash is not an Eulerian velocity grid. M19
has trilinear mesh SDF sampling; M20 volume playback has trilinear spatial and
linear temporal interpolation. M12 has analytic waves and submerged-body
buoyancy, not shallow-water transport or thermal buoyancy. M5's cloud baker
combines value noise and Worley noise despite its earlier Perlin–Worley label.
A backend enum, shader that merely compiles, or third-party feature list does
not count as an implemented, integrated engine feature.

#### Coverage and ownership

| Requested method | Existing baseline | Upgrade owner and deliverable |
| --- | --- | --- |
| Incompressible Navier–Stokes equations | M20 PBF approximates liquid incompressibility; M20 sparse gas adds block-masked semi-Lagrangian transport with Jacobi projection | **M26:** independently testable Eulerian reference, explicit assumptions and convergence evidence |
| Operator splitting / Chorin projection | Not established by the current SAGE implementation | **M26:** documented transport/forces/projection order and matching discrete operators |
| Eulerian staggered / collocated grids | M20 specifies sparse Eulerian gases without fixing variable placement | **M26:** staggered MAC reference, explicit collocated-backend semantics and checkerboard tests |
| Semi-Lagrangian advection | Required transport work in M20 gas integration | **M26:** bounded baseline with measured diffusion and boundary handling |
| Trilinear interpolation | M19 SDF and M20 playback implemented | **M26/M30:** shared tested sampling contracts, sparse halos and CPU/GPU parity |
| Tricubic interpolation | Not implemented | **M30:** selectable limited tricubic sampling and quantified quality/cost |
| Thermal buoyancy | M12 Archimedes buoyancy is a different feature; M20 sparse gas implements temperature forcing | **M20 → M26:** integrated; validate temperature/density forcing quantitatively |
| Vorticity confinement | M20 sparse gas implements curl-based confinement; calibration remains open | **M20 → M26/M30:** calibrated curl diagnostics and bounded detail controls |
| Curl noise | Not explicitly covered previously | **M30:** seeded vector-potential curl fields, obstacle treatment and divergence tests |
| Perlin noise | Current cloud implementation uses value/Worley noise | **M30:** actual gradient Perlin noise, versioned cloud recipes and derivative tests |
| Pressure Poisson equation | Current PBF constraints do not solve it | **M26:** explicit pressure system and boundary conditions; **M27:** scalable solver family |
| Iterative Jacobi solver | Current PBF Jacobi updates are not grid-pressure Jacobi | **M26:** pressure reference implementation; **M27:** measured baseline |
| Red–Black Gauss–Seidel | Not implemented | **M27:** ordered two-color pressure sweeps with sparse-halo synchronization |
| Successive Over-Relaxation (SOR) | Not implemented | **M27:** configurable relaxation, admissible parameters and convergence diagnostics |
| FFT pressure solver | Not implemented | **M27:** restricted periodic, constant-coefficient rectangular-domain backend |
| Hybrid PIC (Particle-In-Cell) | M20 PBF/SPH is a separate liquid formulation | **M28:** particle/grid transfer, grid projection and PIC reference mode |
| FLIP (Fluid-Implicit-Particle) | Not implemented | **M28:** velocity-increment transfer, explicit PIC/FLIP blending and reseeding |
| RK2 integration | Current PBF force/prediction step is first-order | **M26/M28:** midpoint trajectory tracing and particle advection, isolated order tests |
| Signed distance fields (SDF) | M19 implemented; M20 CPU mesh coupling tested | **M26/M30:** pressure boundary integration, moving/deforming fields and error-controlled updates |
| Jump-Flood Algorithm (JFA) | M19 uses mesh/BVH distance queries and separate sign classification | **M30:** approximate GPU distance construction with sign, refinement and fallback policies |
| 2D shallow-water equations (SWE) | M12 analytic water is not a depth-integrated solver | **M29:** conservative depth and horizontal-momentum evolution over terrain |
| Heightfield flux integration | M9 terrain heights do not transport water | **M29:** shared face fluxes, bed-source balance, wet/dry fronts and streamed tile exchange |

Numbers identify deliverables, not a requirement to serialize every track.
M26 builds on M19/M20; M27 builds on M26; M28 requires M26/M27; M29 can proceed
from M9/M12/M20 plus the M26 validation infrastructure; M30 builds on M5/M19/M20
and consumes M26's field contracts. M21 quality profiles select available
runtime options. S4 reflection and S5 lifecycle/checkpoints expose the controls
through the SDK, without introducing an engine dependency on SAGE-Lab.

#### M26 — Incompressible Flow Reference & Numerical Contracts ✅ (2026-12-10)

- [x] **`sage_flow` CPU reference:** a pure-C99, single-threaded, heap-only
      incompressible Navier–Stokes reference ([sage_flow.h](../include/sage/sage_flow.h),
      [sage_flow.c](../src/sage_flow.c)): constant density, explicit viscosity,
      SI units, gravity, closed-wall/periodic boundaries, and documented
      low-Mach/Boussinesq assumptions for temperature-driven flow. Combustion
      expansion is explicitly out of scope: a backend that enables it must expose
      its nonzero divergence target instead of claiming strict zero divergence.
- [x] **Staggered MAC grid:** face-centered u/v/w and cell-centered pressure
      (p/ρ), density and temperature with the literal index layout documented in
      the header. Wall mode closes the domain faces (zero normal velocity,
      free-slip tangential, Neumann pressure); periodic axes wrap and use the
      mean-removed divergence compatibility; solid cells close all six faces;
      scalar ghost values clamp to the nearest fluid cell and closed faces carry
      zero velocity for vector taps. The M20 gas backend is documented as
      **collocated** (cell-centered interleaved velocities on an 8³ block-masked
      grid) and is measured through the same forcing fixtures; the MAC reference
      is the staggered contract, and no backend is relabeled.
- [x] **Chorin operator splitting:** transport → external forces and viscosity →
      pressure solve → velocity correction → boundary enforcement, with the
      pressure gauge (zero-mean on closed all-Neumann domains), solid normal
      velocity, and closed-domain solvability specified. Disconnected fluid
      regions are supported through the global mean gauge; per-island gauges are
      the M27 portfolio's concern.
- [x] **Advection:** semi-Lagrangian trilinear transport, an RK2 midpoint
      backtrace, and an RK2-limited MacCormack correction clamped to the source
      neighborhood min/max (positivity/overshoot), with ghost/extrapolation
      rules documented. Whole-step splitting order is reported separately from
      the isolated RK2 trajectory order.
- [x] **Pressure Poisson:** public operator application (open-face 7-point
      stencil) and a reference iterative Jacobi solve, implemented as damped
      Jacobi (ω = 2/3: undamped Jacobi leaves the checkerboard mode at
      eigenvalue −1 on any bipartite grid) in double precision so the relative
      residual is not floored by float storage. Reports the gauge-corrected
      normalized residual, iteration count and explicit nonconvergence.
- [x] **Thermal forcing vs artistic confinement:** Boussinesq buoyancy, cooling
      and vorticity confinement are separate controls; confinement 0 is the
      useful physical baseline, measured against M20's integrated gas backend
      below.
- [x] **PBF diagnostics upgrade:** |density/rest − 1| percentile and max
      histogram, displaced volume, cumulative collider momentum exchange,
      viscosity/surface-tension calibration fixtures and dt/2 timestep
      sensitivity, plus bounded adaptive substepping (per-substep travel
      ≤ 0.8 × spacing within `max_substeps`) with substep, limit-hit, clamp-time
      and dropped-interval reporting. The legacy fixed-step path remains and is
      bit-identically deterministic; `SageFluidStats`/config grew additively
      (ABI version 3).

**Exit:** checked-in analytic/manufactured fields and obstacle fixtures exercise
32²/64²/128² and 16³/32³/64³ resolutions. Projection reduces nonzero divergence
by at least 100× and reaches a dimensionless L2 divergence target of 1e-3 in the
baseline fixtures; CPU reference pressure relative residual reaches 1e-6.
RK2 trajectory error decreases by at least 3.5× when its timestep halves in an
isolated smooth-field test with interpolation error controlled. Record full
solver convergence, Taylor–Green vortex decay, rotating-scalar diffusion,
hydrostatic rest, moving-wall leakage and heated-plume behavior. No fabricated
precision parity: CPU/GPU comparison tolerances and units are part of each test.

**M26 evidence (`sage_m26_test`, Apple M4 Pro; 2026-12-10):** all sections pass in
~52 s within the full CTest suite.

| Check | Result |
| --- | --- |
| Operator contract (16×12×8 grid with a solid block) | max &#124;div(grad p) + A p&#124; = **3.8e-6**; checkerboard pressure is **not** a null mode (&#124;A p&#124;·dx² = 12·&#124;p&#124;) |
| Projection 32²/64²/128² | pre → post 9.6e-2 → **9.0e-6** (10,728×), 4.9e-2 → **4.7e-6** (10,292×), 2.5e-2 → **2.5e-6** (9,626×); Jacobi 544 / 2,160 / 8,608 iterations at residual ≈ 1e-4 |
| 3D fixtures 16³/32³/64³ | divergence-free field div0 ≤ 2e-7 1/s; discrete-curl error **0.232 / 0.108 / 0.052** (≈2nd order); projection ≥ 1,004× with post-divergence 4.1e-5 / 2.6e-5 / **1.5e-5** 1/s |
| RK2 trajectory order (solid rotation, analytic field) | error 6.67e-6 → **1.52e-6 on dt/2 (4.39×)**; forward Euler 3.13e-3 → 1.56e-3 (2.00×) |
| Taylor–Green vortex decay (ν = 0.05, t ≈ 1) | KE-ratio error **7.4% / 3.9% / 2.0%** at 32²/64²/128² |
| Rotating-scalar diffusion | peak retained **16.5% / 25.6% / 40.2%** at 32²/64²/128² (monotone) |
| Limited MacCormack bounds (0/1 data) | **[0.0876, 0.9124]** — positive, no overshoot |
| Hydrostatic rest | max speed **2.9e-8 m/s**, Δp 14.715 = gH exactly |
| Moving-lid cavity (leakage) | boundary normal flux **0.0**, total divergence 1e-10 m³/s, post-divergence **1.9e-6 1/s** (3,592 iterations, converged) |
| Static obstacle | solid-face flux **0.0**, total divergence −5.7e-11 |
| Pressure reference, 16³ manufactured field | residual **8.9e-7** in 712 iterations (converged); a 40-iteration cap reports 2.5e-1 **nonconverged** |
| Heated plume (reference) | rise **1.161 m** with buoyancy vs **0.000 m** without; confinement curl 5.63 vs 2.52 physical baseline |
| M20 gas cross-validation (`SAGE_FLUID_CPU_GAS`) | hot centroid **0.510 m** with buoyancy vs 0.269 m without; confinement vmax 0.56 vs 1.20 baseline (recorded, not tuned) |
| PBF diagnostics | density-error p50 0.58 / p95 0.80 / max 0.80 (compacted column); displaced volume **0.2621 m³** = count·h³; collider momentum **−35,078 N·s** in stats matches the reaction sum exactly |
| PBF adaptive substepping | 40 m/s particle travels **0.064 m** (legacy clamp) vs **0.512 m** (8 substeps, 1 limit hit); drop reporting 0.95 s at `max_substeps` 2; fixed-step reruns bit-identical |
| PBF calibration | shear spread 0.484 → 0.417 m/s at η = 20 Pa·s; droplet RMS radius 0.2557 → 0.2532 m at σ = 1 N/m; dt vs dt/2 settled mean y identical (−0.4796 m) |

**Gaps found and recorded:**
1. The damped-Jacobi reference is O(N²) iterations; it meets the fixtures but is
   not a production pressure solver. Scalability (red-black Gauss–Seidel, SOR,
   FFT backends) is M27's portfolio. **Resolved by M27** (`sage_pressure`).
2. The collocated M20 gas backend keeps its own Jacobi projection; checkerboard
   pressure is a property of collocated central differences, documented here and
   bounded by the same buoyancy/confinement measurements — future backends must
   meet the collocated physical tests rather than being relabeled staggered.
3. Reference boundary conditions cover closed free-slip walls and periodicity;
   inflow/outflow and free surfaces are specified in the contract but not yet
   implemented as reference conditions.
4. Disconnected fluid regions share the global mean pressure gauge (per-island
   gauges belong to the M27 solver portfolio). **Resolved by M27:** each island
   gets its own compatibility and gauge.
5. Combustion/expansion is a documented divergence target only; the reference is
   single-phase incompressible.
6. Adaptive substepping is bounded by `max_substeps`; beyond that bound the
   per-particle speed clamp still applies and every clamp is counted and timed.

#### M27 — Pressure Solver Portfolio & Scalable Projection ✅ (2026-12-12; KUMO device run open)

- [x] **Versioned pressure-solver interface sharing M26's operator** (`sage_pressure`,
      [sage_pressure.h](../include/sage/sage_pressure.h),
      [sage_pressure.c](../src/sage_pressure.c); `SAGE_PRESSURE_ABI_VERSION 1`, pure C99, its own core archive):
      - **Shared description.** One `SagePressureProblem` covers dims, per-axis wall/periodic boundaries,
        FLUID/SOLID/AIR cells and optional per-face coefficients (β = 1/ρ for variable density). `sage_flow`
        builds its problem from its solid mask and boundary mode, so `sage_flow_poisson_apply` *is*
        `sage_pressure_apply` (bitwise-equal in the test).
      - **Per-island gauges.** Islands touching no AIR cell are singular; each gets its own compatibility (RHS
        mean removal) and zero-mean gauge. This replaces M26's single global mean.
      - **Selectable backends.** **Jacobi** (the damped M26 reference), **red–black Gauss–Seidel** and
        **SOR** are selectable and tested.
      - **Sweep ordering and synchronization.** Even (i+j+k) cells are updated, then odd ones. A color reads
        only the other color, so each color is one parallel pass with one barrier or halo exchange between
        colors. Reverse sweeps are exact adjoints, which multigrid smoothing needs. On an odd periodic axis
        the colors are no longer independent; that is reported (`colors_independent` = 0), not hidden.
      - **ω validated against the operator.** SOR's ω comes from the problem's own Jacobi spectral radius,
        2 / (1 + √(1 − ρ_J²)). ρ_J is estimated by a Lanczos tridiagonal built from Jacobi-preconditioned CG
        coefficients and cached per topology. An explicit ω outside (0, 2) is rejected.
- [x] **FFT pressure solver:**
      - **Scope.** Uniform, constant-coefficient domains that are periodic on every axis.
      - **Eigenvalues match this operator.** It uses Σ(2 − 2 cos 2πk/n)/dx², the 7-point operator's own
        Fourier eigenvalues, not −|k|²; the zero mode is removed and fixed to 0.
      - **Rejects everything else explicitly.** The reason is one of NOT_PERIODIC (including mixed axes),
        OBSTACLES, DIRICHLET or VARIABLE_COEFFICIENT. The status is REJECTED, the call returns
        `SAGE_ERR_UNSUPPORTED` and the output is untouched. `sage_flow` refuses FFT with walls at config time
        and solid cells on an FFT grid at `set_solid_cell`.
      - **Dependency audit.** The transform is in-house (iterative radix-2 plus Bluestein chirp-z for other
        lengths). It is Apache-2.0 with no third-party code, so there are no transitive dependencies to audit
        for the permissive core archives.
      - **Not extended.** No separable-boundary (DCT/DST) extension is implied.
- [x] **Production Krylov path benchmarked against the baselines:**
      - **Backends.** CG with diagonal, **MIC(0)** (τ 0.97, safety 0.25; wrap couplings left out of the
        factor) and **multigrid** preconditioning. The multigrid preconditioner is one symmetric V-cycle with
        Galerkin coarse operators (Pᵀ A P, piecewise-constant P), red–black smoothing and fixed coarse
        sweeps, so it is a fixed SPD operator.
      - **Default chosen by measured time to tolerance.** By time to a common residual of 1e-6 and the
        resulting divergence (tables below), AUTO = **FFT when eligible; otherwise the Vulkan multigrid CG
        when the caller passes a device and the grid has ≥ 2¹⁷ cells; otherwise CPU multigrid CG**. AUTO
        never takes the GPU unasked. JACOBI stays available as the reference.
      - **`sage_flow` defaults.** `SageFlowConfig` gained `pressure_solver` (default AUTO, ABI 2), and the
        default `pressure_tolerance` is now 1e-6. Tolerance 0 still means "run to the cap".
- [x] **Monitoring and failure behaviour:**
      - **Bounds.** Iteration budgets per backend; stagnation (best residual must drop by
        `stagnation_min_reduction` per `stagnation_window`); divergence (non-finite, or 1e6× growth); Krylov
        breakdown. CG convergence is confirmed on the *true* residual and restarts if the recurrence drifted.
      - **Warm start.** The guess is used only while the topology hash (dims, boundaries, cell types, face
        coefficients, cell size) matches the solver's previous solve. Otherwise it is discarded and cached
        setup (MIC(0) factor, multigrid hierarchy, FFT plan, ω) is rebuilt; both are reported.
      - **Explicit failure policy.** On failure the output is the best iterate (KEEP_BEST), restored
        (RESTORE_GUESS) or zero (ZERO), always with `converged` = 0.
      - **`sage_flow` counts failures.** It counts failed solves and warm-start invalidations in
        `SageFlowStats`. A requested run-to-cap is not counted as a failure.
- [x] **GPU (Vulkan compute) pressure backend** (`SAGE_PRESSURE_SOLVER_VK_PCG_MG`,
      [sage_pressure_vk.inl](../src/sage_pressure_vk.inl),
      [sage_pressure_mg.comp](../shaders/sage_pressure_mg.comp), SPIR-V embedded by
      `tools/embed_pressure_shader.py`):
      - **Same algorithm as the CPU default.** The CPU's Galerkin hierarchy is uploaded once per topology;
        the V-cycle (forward red–black pre-smoothing, reverse post-smoothing, fixed coarse sweeps) and CG
        run in fp32 on the GPU.
      - **Synchronization as documented.** Each red–black color is one dispatch followed by one
        compute→compute barrier; restriction, prolongation and the two-stage workgroup tree reductions are
        ordered the same way. CG's α/β stay on the GPU, so one submission records several iterations with
        no host round trip; the batch size comes from the observed convergence rate. One pipeline and one
        descriptor set per submission; grids past 65,535 workgroups dispatch as a 2D grid.
      - **Accuracy beyond fp32.** fp32 alone cannot certify 1e-6 at large grids (a smooth field's residual
        cancels to ~1e-4 relative at 128³). The host therefore forms the projected residual in double,
        the GPU solves the correction to a relative 1e-4, and the host adds it in double: two refinements
        reach 1e-6, three reach 1e-9. The reported residual is the same double-precision quantity as every
        CPU backend's.
      - **Contracts.** Same monitoring, budgets, failure policies, warm start and topology invalidation.
        No device → rejected (`REJECT_NO_DEVICE`); buffers over the device budget → `SAGE_ERR_LIMIT` with
        the output untouched; a solve inside an open frame → `SAGE_ERR_BUSY`. `sage_flow` takes the device
        through `SageFlowConfig.gpu`.
      - **VRAM.** ~44 B/cell (coefficients for every level, six level-0 vectors, three per coarse level):
        11 MiB at 64³, **88 MiB at 128³** (inside KUMO's 128 MiB GPU budget), 704 MiB at 256³.
- [ ] **KUMO (RK3588) device execution of `sage_m27_bench`.** It needs the device; cross-compilation
      alone cannot satisfy the gate.
- [ ] **Threaded / sparse-block execution:**
      - red–black and multigrid smoothing over `sage_jobs` on M20's 8³ block-masked sparse grids, with the
        documented per-color halo exchange;
      - migrating the M20 collocated gas backend's own Jacobi projection onto `sage_pressure`.

**Exit:** every applicable solver passes the same manufactured-pressure suite;
FFT agrees with the reference to 1e-5 relative L2 error on nonzero periodic test
modes. Solid-wall, variable-coefficient and disconnected-domain tests exercise
eligible iterative solvers and verify FFT rejection. Publish time-to-tolerance,
peak RAM/VRAM and p50/p95 timestep costs at increasing resolutions on named
hardware. KUMO results require actual device execution; cross-compilation alone
cannot satisfy its performance gate. Audit the chosen FFT implementation and
all transitive dependencies before including them in permissive core archives.

**M27 evidence (`sage_m27_test`, Apple M4 Pro CPU and GPU via Vulkan/MoltenVK; 2026-12-12):** all sections pass in ~6 s;
`sage_m26_test` still passes on its pinned Jacobi reference; `sage_boundary_check`
now gates `sage_flow` and `sage_pressure`; the full suite passes.

| Check | Result |
| --- | --- |
| Shared operator | `sage_flow_poisson_apply` vs `sage_pressure_apply` with solids, walls and periodic: max &#124;diff&#124; **0** (bitwise); symmetric (&#124;x·Ay − y·Ax&#124; 1.7e-5 at scale 3.4e2, 5e-8 relative), x·Ax < 0 |
| Manufactured suite (residual 1e-6) | **all 6 iterative backends converge on all 5 problems**: periodic 24×20×12, walls 24³ + sphere, 16³ variable coefficient 1:100, 20³ three islands, 48×48 free surface (AIR + submerged block). Error vs manufactured/reference ≤ **5.6e-5** (Jacobi/RBGS) and ≤ 1.4e-5 (SOR and Krylov) relative L2 |
| Iterations, walls 24³ + sphere | Jacobi 5,360 · RBGS 1,856 · SOR 112 · CG 146 · MIC(0)-PCG 31 · **MG-PCG 12** |
| Disconnected domain | 3 islands, all singular; largest island RHS mean removed 39.8; every backend converges to the per-island-gauged reference |
| FFT accuracy | relative L2 vs analytic modes **1.8e-8** (32³ radix-2), **2.1e-8** (24×20×18 Bluestein), **9.6e-9** (64³), **1.9e-9** (40×32 slice); vs MG-PCG reference ≤ 1.0e-8; residual ≤ 1.6e-14 |
| FFT rejection | walls / mixed axes → NOT_PERIODIC, obstacle → OBSTACLES, AIR → DIRICHLET, one face 0.5 → VARIABLE_COEFFICIENT; all `SAGE_ERR_UNSUPPORTED`, status REJECTED, output untouched; every iterative backend accepts the same problems |
| SOR ω from the operator | periodic 32³: ρ_J **0.993595** = analytic 0.993595, ω 1.7969 = analytic; 64² box: derived ω 1.932 → **240** it vs best trial (1.95) 312 and GS (ω 1) 7,760; 64² with a baffle: derived ω 1.964 → **424** it vs best trial 712 and GS 22,024 |
| Budgets and policies | 5-iteration CG budget → MAX_ITERATIONS, converged 0 under KEEP_BEST (residual 0.82 of initial), RESTORE_GUESS (bitwise-unchanged output) and ZERO (residual 1); unreachable tolerance → **STAGNATED** after 48 it at 1.6e-14; tolerance 0 → MAX_ITERATIONS, never "converged"; non-finite RHS → `SAGE_ERR_ARGUMENT` |
| Warm start | cold 13 it (setup built) → warm 1 it (no setup) → one cell made solid: guess **invalidated**, setup rebuilt, hash changed, 13 it |
| Determinism | two fresh solvers produce bit-identical output for every backend |
| `sage_flow` integration | moving-lid cavity with a baffle, every backend: converged, max post-divergence ≤ 1.84e-6 1/s, 0 failures; periodic FFT step: 5.4 → **4.4e-7** 1/s; periodic grid with a solid block: solid-face flux **0**; starved Jacobi (2 it) counted 3/3 failed; mid-run solid cell → 1 invalidation |
| Memory accounting | solver workspace matches a counting allocator, **0 bytes leaked**; peak 61 B/cell (Jacobi) to 91 B/cell (MG-PCG) at 32³ |
| GPU suite (vk-pcg-mg) | **converges on all 5 suite problems** in 10–16 iterations (CPU MG-PCG 9–14), 2 refinements each, residual ≤ 4.3e-7, error ≤ 3.3e-6; moving-lid cavity converged, post-divergence 1.46e-6 1/s, 0 failures |
| GPU vs CPU at 1e-9 | walls 24³ + sphere: relative L2 to CPU MG-PCG **4.7e-9**; residual 2.4e-10 after 20 GPU iterations and 3 double-precision refinements (CPU 18 iterations) |
| GPU contracts | 3-iteration budget → MAX_ITERATIONS, converged 0; unreachable tolerance → STAGNATED after 68 it at 4.6e-15 (best iterate kept); warm start 13 → 1 iterations, a topology change invalidates and rebuilds; bit-identical output across solvers; 64 KiB device budget → `SAGE_ERR_LIMIT`, output untouched; solve inside an open frame → `SAGE_ERR_BUSY`; no device → config refused |
| AUTO with a device | 64³ walls → vk-pcg-mg; the same grid without a device → pcg-mg; 24³ (below 2¹⁷ cells) → pcg-mg |

**Benchmark (`sage_m27_bench`, Apple M4 Pro, RelWithDebInfo; 2026-12-12).** CPU backends are
single-threaded; vk-pcg-mg runs on the same chip's GPU through Vulkan (MoltenVK) with a 4 GiB device budget.
Zero-start solves to residual 1e-6. Setup = first solve minus a repeated solve
(topology, ω estimate, MIC(0) factor, hierarchy, FFT plan, or GPU pipeline and
buffer upload). Stationary methods are capped (20,000 / 6,000 / 1,500 sweeps),
and a capped solve shows the residual it reached. Host workspace is the solver's
tracked RAM; GPU MiB is the device memory its buffers hold. 256³ runs only the
two multigrid paths.

| Scene | Grid | Solver | Status | Iterations | Residual | Setup ms | Solve ms | Peak host workspace MiB | GPU MiB |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| walls + sphere | 32³ | jacobi | converged | 9472 | 1.0e-06 | 0.0 | 951.51 | 1.9 | - |
| walls + sphere | 32³ | rbgs | converged | 3280 | 9.9e-07 | 2.0 | 326.21 | 1.7 | - |
| walls + sphere | 32³ | sor | converged | 152 | 8.0e-07 | 39.6 | 15.74 | 2.4 | - |
| walls + sphere | 32³ | cg | converged | 185 | 9.5e-07 | 2.7 | 38.09 | 2.4 | - |
| walls + sphere | 32³ | pcg-mic0 | converged | 38 | 9.0e-07 | 0.5 | 13.67 | 2.7 | - |
| walls + sphere | 32³ | pcg-mg | converged | 13 | 7.8e-07 | 0.6 | 9.80 | 2.8 | - |
| walls + sphere | 32³ | vk-pcg-mg | converged | 15 | 2.0e-07 | 22.8 | 15.37 | 2.3 | 1.4 |
| walls + sphere | 64³ | jacobi | max-iterations | 6000 | 1.7e-03 | 54.9 | > 9255 (res 1.7e-03) | 15.3 | - |
| walls + sphere | 64³ | rbgs | max-iterations | 6000 | 1.4e-04 | 0.0 | > 5945 (res 1.4e-04) | 13.3 | - |
| walls + sphere | 64³ | sor | converged | 320 | 5.8e-07 | 412.5 | 333.13 | 19.3 | - |
| walls + sphere | 64³ | cg | converged | 375 | 9.7e-07 | 22.3 | 824.13 | 19.3 | - |
| walls + sphere | 64³ | pcg-mic0 | converged | 70 | 9.8e-07 | 6.4 | 331.73 | 21.3 | - |
| walls + sphere | 64³ | pcg-mg | converged | 19 | 9.7e-07 | 4.2 | 135.34 | 22.7 | - |
| walls + sphere | 64³ | vk-pcg-mg | converged | 21 | 3.9e-07 | 23.5 | 53.18 | 18.7 | 11.0 |
| walls + sphere | 128³ | jacobi | max-iterations | 1500 | 2.0e-01 | 0.0 | > 9650 (res 2.0e-01) | 122.0 | - |
| walls + sphere | 128³ | rbgs | max-iterations | 1500 | 9.8e-02 | 2.0 | > 10350 (res 9.8e-02) | 106.0 | - |
| walls + sphere | 128³ | sor | converged | 648 | 8.4e-07 | 5438.4 | 4576.77 | 154.0 | - |
| walls + sphere | 128³ | cg | converged | 755 | 9.9e-07 | 10.1 | 10373.57 | 154.0 | - |
| walls + sphere | 128³ | pcg-mic0 | converged | 138 | 9.3e-07 | 116.3 | 3765.78 | 170.0 | - |
| walls + sphere | 128³ | pcg-mg | converged | 29 | 5.7e-07 | 54.3 | 1398.01 | 181.7 | - |
| walls + sphere | 128³ | vk-pcg-mg | converged | 31 | 3.6e-07 | 79.4 | 200.27 | 149.7 | 88.0 |
| walls + sphere | 256³ | pcg-mg | converged | 41 | 7.7e-07 | 406.4 | 15106.71 | 1453.7 | - |
| walls + sphere | 256³ | vk-pcg-mg | converged | 44 | 4.4e-07 | 629.7 | 2036.66 | 1197.7 | 704.0 |
| periodic | 32³ | fft | converged | 1 | 5.2e-15 | 0.4 | 1.64 | 2.2 | - |
| periodic | 32³ | cg | converged | 9 | 9.6e-07 | 0.0 | 3.43 | 2.4 | - |
| periodic | 32³ | pcg-mic0 | converged | 40 | 8.0e-07 | 0.4 | 17.81 | 2.7 | - |
| periodic | 32³ | pcg-mg | converged | 6 | 4.7e-08 | 0.3 | 5.54 | 2.8 | - |
| periodic | 32³ | vk-pcg-mg | converged | 6 | 4.1e-07 | 4.1 | 10.01 | 2.3 | 1.4 |
| periodic | 64³ | fft | converged | 1 | 1.9e-14 | 4.3 | 16.40 | 17.3 | - |
| periodic | 64³ | cg | converged | 21 | 8.2e-07 | 3.3 | 50.54 | 19.3 | - |
| periodic | 64³ | pcg-mic0 | converged | 59 | 9.5e-07 | 8.1 | 260.19 | 21.3 | - |
| periodic | 64³ | pcg-mg | converged | 8 | 3.1e-07 | 4.1 | 63.82 | 22.7 | - |
| periodic | 64³ | vk-pcg-mg | converged | 9 | 1.8e-07 | 17.8 | 29.86 | 18.7 | 11.0 |
| periodic | 128³ | fft | converged | 1 | 7.9e-14 | 40.7 | 135.96 | 138.0 | - |
| periodic | 128³ | cg | converged | 45 | 8.7e-07 | 33.8 | 690.98 | 154.0 | - |
| periodic | 128³ | pcg-mic0 | converged | 93 | 9.6e-07 | 30.7 | 2790.27 | 170.0 | - |
| periodic | 128³ | pcg-mg | converged | 11 | 7.6e-07 | 52.1 | 605.07 | 181.7 | - |
| periodic | 128³ | vk-pcg-mg | converged | 14 | 2.7e-07 | 77.3 | 141.86 | 149.7 | 88.0 |

`sage_flow` timestep cost: a heated plume rises around a sphere in a closed box
at CFL-scaled dt. Each step does full advection, forces, projection and
diagnostics (all on the CPU except the vk-pcg-mg pressure solve).

| Grid | Solver | Steps | p50 ms | p95 ms | Mean iterations | Last residual | Max post-div 1/s | Failed |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 32³ | jacobi | 40 | 339.1 | 433.2 | 2890.0 | 9.9e-07 | 7.7e-06 | 0 |
| 32³ | rbgs | 40 | 145.1 | 176.4 | 1064.0 | 9.9e-07 | 7.7e-06 | 0 |
| 32³ | sor | 40 | 43.9 | 46.5 | 90.0 | 5.8e-07 | 7.6e-06 | 0 |
| 32³ | cg | 40 | 54.3 | 57.2 | 86.9 | 9.2e-07 | 7.7e-06 | 0 |
| 32³ | pcg-mic0 | 40 | 41.2 | 43.6 | 18.5 | 7.8e-07 | 7.6e-06 | 0 |
| 32³ | pcg-mg | 40 | 39.4 | 40.9 | 7.6 | 7.4e-07 | 7.6e-06 | 0 |
| 32³ | vk-pcg-mg | 40 | 43.2 | 52.2 | 8.1 | 7.4e-07 | 7.6e-06 | 0 |
| 64³ | sor | 16 | 391.7 | 399.3 | 161.5 | 6.7e-07 | 1.5e-05 | 0 |
| 64³ | cg | 16 | 496.9 | 510.7 | 138.4 | 9.6e-07 | 1.5e-05 | 0 |
| 64³ | pcg-mic0 | 16 | 387.9 | 393.6 | 24.9 | 9.9e-07 | 1.5e-05 | 0 |
| 64³ | pcg-mg | 16 | 315.4 | 328.5 | 8.6 | 7.9e-07 | 1.5e-05 | 0 |
| 64³ | vk-pcg-mg | 16 | 280.4 | 291.9 | 9.8 | 3.7e-07 | 1.5e-05 | 0 |
| 128³ | pcg-mic0 | 6 | 2761.7 | 5079.5 | 37.0 | 9.4e-07 | 3.1e-05 | 0 |
| 128³ | pcg-mg | 6 | 2429.8 | 2712.2 | 10.5 | 6.5e-07 | 3.1e-05 | 0 |
| 128³ | vk-pcg-mg | 6 | 2084.6 | 2112.5 | 12.0 | 3.4e-07 | 3.1e-05 | 0 |

**Default selection:**
- **Obstacles.** On every obstacle grid MG-PCG has the lowest CPU time to tolerance: 2.7× faster than
  MIC(0)-PCG and 7.4× faster than CG at 128³, while SOR's ω estimate alone costs 5.4 s. Its iteration count grows slowly
  (13 → 19 → 29) while CG's doubles (185 → 375 → 755).
- **Periodic.** FFT is 4.4× faster than MG-PCG at 128³ and has a direct residual of ~1e-13.
- **Why CG looks fast on the periodic scene.** Its manufactured field is only three Fourier modes, so CG's
  low iteration counts there come from the RHS, not the solver.
- **GPU.** vk-pcg-mg is 1.6× slower than CPU MG-PCG at 32³ (fixed submission and host-refinement cost),
  then **2.5× faster at 64³, 7.0× at 128³ (200 ms against 1.40 s) and 7.4× at 256³ (2.04 s against 15.1 s)**.
  It takes 2–3 more iterations than the CPU (fp32 smoothing). On periodic grids FFT stays fastest at every
  size (136 ms against 142 ms at 128³). Hence AUTO's 2¹⁷-cell GPU threshold, taken only when a device is passed.
- **Flow steps.** At 32³ the solver is no longer the bottleneck: MG-PCG, MIC(0), SOR and the GPU path all
  cost 39–44 ms p50. At 128³ CPU MG-PCG's p95 is 2.7 s against 5.1 s for MIC(0). At 128³ the GPU solve brings the step to 2.08 s p50 / 2.11 s p95 against 2.43 / 2.71 s for CPU
  MG-PCG; the rest of the step (advection, forces, diagnostics) is single-threaded CPU and now dominates.

**Gaps found and recorded:**
1. **GPU path limits:**
   - **Host-side work.** The double-precision refinement (residual, projection, fp32 conversion) and the
     upload/readback run on the CPU each refinement, and `sage_flow`'s other stages stay on the CPU, so the
     GPU path is not yet a resident GPU fluid step. A fully resident step (advection and forces on the GPU,
     refinement via compensated fp32 or a GPU-side residual) is the M28-era follow-up.
   - **Host memory.** The host keeps the CPU hierarchy and double vectors (1.2 GiB at 256³) to build and
     refine; uploading coefficients and freeing the coarse host levels would cut that.
   - **Default device budget.** Out of the box the GPU budget is 128 MiB, which caps the GPU path at about
     128³; authoring hosts raise `memory_budget_bytes` (the bench uses 4 GiB).
   - **One device measured.** Only the Apple M4 Pro GPU through MoltenVK has been measured; the AUTO
     threshold is that device's crossover.
2. **KUMO not executed.** `sage_pressure`, including the Vulkan path (Vulkan 1.2 compute, which the Mali-G610
   supports), is C99 inside the boundary-gated core and should build unchanged for KUMO's `relibc` target,
   but no RK3588 run exists. The KUMO performance gate stays open; `sage_m27_bench` is the run to do.
3. **Memory.** CPU workspace runs ~91 B/cell for MG-PCG (182 MiB at 128³): double-precision vectors plus float
   coefficients. Single-precision preconditioner storage and a matrix-free level 0 are the obvious reductions.
4. **Multigrid prolongation.** It uses piecewise-constant prolongation. Iterations still grow with resolution
   (13 → 29); trilinear prolongation (McAdams-style) is the known next step if that growth matters at 256³.
5. **No inflow/outflow boundaries.** Free surfaces are now expressible (AIR = Dirichlet 0, ghost-fluid
   fractions via face coefficients), but inflow/outflow are still unimplemented reference conditions.
6. **M26 test issues found and fixed:**
   - **Stale face masks.** `sage_flow` queries (`divergence`, `curl`, `sample_velocity`) read stale face
     masks between `set_solid_cell` and the next step; they now refresh them.
   - **Periodic grids ignored solids.** Periodic grids left faces open next to solid cells; they now close
     them.
   - **Solid block never exercised.** M26's operator-identity check therefore compared two all-open
     operators, so its "solid block" was never actually exercised. The fixture now closes the solid faces,
     and the identity holds at 3.8e-6 with the block in place.

#### M28 — Hybrid PIC/FLIP Liquids ✅ (2026-12-12)

- [x] Add a **hybrid particle-in-cell (PIC)** backend with weighted particle-to-grid
      velocity/mass transfer, staggered-grid pressure projection and grid-to-particle
      sampling. Retain a pure PIC mode as the dissipative comparison baseline.
      `SAGE_FLUID_CPU_FLIP` (`src/sage_fluid_flip.c`, C99) is a built-in
      `SageFluidOps` backend. Particles carry the liquid. A staggered MAC grid
      with cell size 2 × `spacing_m` (2 particles per axis per cell) projects it
      each substep. One clamped tent stencil (weights always sum to one) serves
      particle-to-grid, grid-to-particle, advection and the volume estimate.
      Projection goes through `sage_pressure` with FLUID unknowns, a cut-cell
      collider boundary (open face fractions as face coefficients, closed
      faces and fully covered cells Neumann) and AIR (Dirichlet p = 0 at the
      cell center, a first-order free surface). `flip_blend = 0` is pure PIC.
- [x] Implement **FLIP** using the change in projected grid velocity, with a
      documented PIC/FLIP blend. Apply gravity and collision impulses exactly once
      across transfer stages. Add RK2 particle advection and velocity extrapolation
      near free surfaces and solids.
      The grid-to-particle update is v = blend · (v_p + u_new − u_saved) +
      (1 − blend) · u_new, with a default blend of 0.95. Gravity is added only to
      grid faces, and collider and wall velocities are set only on grid faces;
      both reach particles once, through the transfer. Particles advect by RK2
      midpoint through the projected field. Velocity is extrapolated in layers
      (4) into faces without weight, both before projection and after it.
- [x] Handle particle reseeding, empty cells, moving M19 SDFs, free surfaces,
      fluid/solid momentum exchange and mass accounting. Keep material units,
      emitters, render interfaces, sequencer state and diagnostics compatible with
      M20; solver choice must not require a separate gameplay API.
      - **Reseeding** relocates particles from cells holding more than twice the
        nominal count into interior cells holding less than a quarter of it.
        Relocated particles take the projected grid velocity. It never creates or
        deletes particles, so mass changes only through `sage_fluid_emit`.
      - **Volume-drift correction** (`flip_volume_correction`, default 0.5) adds
        a divergence target of β · (fill − 1) / dt. It expands over-full cells
        and contracts under-full interior cells, but leaves free-surface cells
        alone.
      - **Colliders** use the existing `SageFluidCollider` callbacks, including
        `sage_fluid_mesh_distance` for posed, moving and spinning M19 SDFs.
        They form a **cut-cell boundary**:
        - Colliders are sampled at cell corners. Each face's open area fraction
          is integrated analytically from those distances (Batty, Bertails &
          Bridson 2007; four triangles per face, continuous as a collider
          moves). Faces under 1% open close.
        - A cell is SOLID when every corner is inside a collider, or when it is
          cut, holds no particle and its center is inside. Liquid in the open
          part of any other cut cell is solved through partial faces.
        - The pressure solve takes the open fractions as face coefficients.
          The divergence counts the open part's liquid flux plus the closed
          part's collider flux, and closed faces carry the collider velocity
          (from the corners).
        - Particles are pushed out along the distance gradient, by position
          only, repeated up to 4 times for sampled fields.
        - Once per substep, each collider's `reaction` receives the pressure
          impulse on the closed part of its faces, exactly the opposite of what
          the projection applied to the liquid there.
        - The corner and face arrays are allocated, within the budget, by the
          first advance that passes colliders.
      - **Diagnostics:** SageFluidStats ABI 4 adds grid dimensions, particle
        mass, reconstructed and compressed volume, kinetic energy, transfer
        momentum error, post-projection divergence, pressure residual,
        iterations, status and failures, reseeding counts and pressure-workspace
        bytes.
      - **Budget and capacity:** `memory_budget_bytes` covers particles, grid
        and the pressure workspace (allocated through an enforcing wrapper). An
        over-budget solve fails the advance with `SAGE_ERR_NOMEM` before any
        particle moves. FLIP accepts capacity up to 2²¹.
      - **Compatibility:** the material, emitter, particle, readback and render
        interfaces are unchanged, so `sage_fluid_render` draws FLIP liquid as it
        draws PBF liquid. `sage_seq` holds no fluid state. Choosing FLIP is one
        `backend` value in the same config.
- [x] Compare against M20 PBF and the optional desktop reference solver using
      identical tank, dam-break, pouring and rotating-fluid scenes. Quantify
      dissipation, particle noise, volume drift, thin-sheet loss and total cost.
      `sage_m28_bench` runs all three solvers on the same scenes with one
      external estimator for every metric (below). The optional reference
      plugin slot (`SAGE_FLUID_SPLISHSPLASH`) is not registered in this build;
      the bench reports it as not run.

**Exit:** source-free tank tests retain particle mass within 1e-5 relative error
and reconstructed liquid volume within 1% over 10 simulated seconds. Transfer
unit tests preserve constant velocity and momentum to declared floating-point
tolerances. The selected PIC/FLIP blend must improve vortex retention over pure
PIC without uncontrolled kinetic-energy growth. Publish errors and resource
budgets at 4k/16k/32k particles and at a larger desktop tier. PBF remains available
for low-memory gameplay; this milestone adds a distinct, verified solver family.

**How volume is measured.** The *reconstructed* liquid is the region where the
trilinear interpolation of the cell fill is ≥ ½. The fill is each particle's
volume scattered to cell centers with the transfer weights. A seeded lattice
block reconstructs to exactly its geometric volume. Volume *drift* is the end of
the 10 s run against its start, which is how the 1% exit is read here. The
*largest dip* during a run is reported next to it as the thin-sheet and impact
loss: splash sheets and spray thinner than half a cell, plus transient clumping
(`compressed_volume_m3` isolates the clumping part). Without the correction the
3D dam break expands by 27%: sparse particles still mark whole cells as liquid.
The correction is what holds the volume.

**M28 evidence (`sage_m28_test`, Apple M4 Pro; 2026-12-12):** all checks pass in ~10 s;
the full suite (60 tests) passes and PBF tests are unchanged.

| Check | Result |
| --- | --- |
| Configuration | backend registered and reports no gas interface; 12 invalid configurations are refused (blend outside [0, 1] or NaN, CFL 0, FFT, VK without a device, out-of-range solver, tolerance 0, iterations 0, correction > 1, capacity above 2²¹, budget below storage); 262k capacity accepted for FLIP and refused for PBF |
| Constant velocity through the transfers | max &#124;Δv&#124; **1.2e-7 m/s** on 0.4 m/s (float rounding) for blend 0, 0.95 and 1; drift equals v·dt to 1e-5 m; divergence 1.6e-7 1/s |
| Momentum through particle-to-grid | relative error **2.9e-8** (constant field), **6.3e-10** (3,000 particles, random velocities) |
| Gravity applied once | free-falling blob, PIC and FLIP: mean vy −4.90500 m/s after 0.5 s = g·t |
| Resting tank, 3D, 10 s | mass error **0**; volume drift **0.00%**, largest dip 0.00%; KE 4e-11 J; divergence RMS ≤ 8e-6 1/s; 0 failed solves |
| Dam break, 3D (15,360 particles, 20³), 10 s | mass error **0**; volume drift **0.37%**; largest dip 5.48% (impact and splash); 0 failed solves |
| Dam break, 2D (6,144 particles, 80²), 10 s | mass error **0**; volume drift **0.04%**; largest dip 2.61% |
| Dam break with correction off | volume drift **27.4%** (measured, not hidden) |
| Vortex retention (closed box in solid-body rotation, no gravity, 3 s) | KE kept: PIC **0.9%**, FLIP 0.95 **53.8%**, FLIP 1.0 67.0%; angular momentum kept 7.8% / 71.3% / 78.4%; **maximum KE 100.00% of the start for every blend** (no growth) |
| Floor collider | liquid resting on a collider plane: reaction impulse over 1 s **−2943.00 N s against −2943.00 N s weight** (0.00%); matches the stats sum; no particle below the floor |
| Buoyancy (sphere r = 0.12 m held in a resting tank, 1 s) | upward impulse **+5.3%** of ρ·g·V·t with the sphere grid-aligned and **+11.8%** off-grid (whole-cell solids: +24.3% / +34.7%); sideways impulse 0 |
| Film on a 30° incline off grid lines (~1 cell thick, 0.4 s) | mean down-slope velocity **28%** of frictionless sliding (whole-cell solids: 15%, resting on voxel steps); nothing below the surface |
| Moving sphere (0.5 m/s) | collider receives −8.9 N s, liquid gains +0.55 N s of x momentum by 0.25 s; **0** penetration against the solved pose; mass error 0 |
| Moving, spinning M19 mesh SDF (cube, 0.5 m/s, 2 rad/s) via `sage_fluid_mesh_distance` | collider impulse −12.2 N s; **0** penetration after iterated push-out (2.3 cm with a single push); mass error 0; 0 failed solves |
| Reseeding | emptied interior cell refilled with 4 particles from an overfull cell; particle count unchanged |
| Pouring (1.5 s pour, 4 s) | mass equals the emitted count × particle mass to 1e-6; reconstructed volume 0.1794 vs particle volume 0.1800 m³ after settling |
| Budget | storage fits but the pressure workspace does not: advance returns `SAGE_ERR_NOMEM`, particles bit-identical, failure counted |
| Determinism | two runs bit-identical; 4-worker `sage_jobs` bit-identical to serial |

**Benchmark (`sage_m28_bench`, Apple M4 Pro, RelWithDebInfo; 2026-12-12).** Every
metric comes from the particles each backend returns, measured by the bench's own
estimators (volume as above; noise = RMS of velocity minus the same field smoothed
through a 2h grid, relative to RMS velocity). Both CPU solvers are single-threaded.
PBF runs 4 constraint iterations with adaptive substeps (≤ 8 per frame). The
times are wall time per 1/60 s frame.

| Scene | Solver | Particles | Mass err | Volume drift | Largest volume dip | Noise | KE kept | L kept | Frame p50 / p95 ms | Peak MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| resting tank (10.0 s) | PBF (M20) | 16000 | 0e+00 | -13.75% | 14.47% | - | - | - | 112.29 / 116.41 | 3.0 |
| resting tank (10.0 s) | PIC (blend 0) | 16000 | 0e+00 | +0.00% | 0.00% | - | - | - | 2.36 / 2.45 | 2.2 |
| resting tank (10.0 s) | FLIP (blend 0.95) | 16000 | 0e+00 | +0.00% | 0.00% | - | - | - | 2.35 / 2.46 | 2.2 |
| dam break (10.0 s) | PBF (M20) | 15360 | 0e+00 | -8.36% | 11.06% | 0.543 | - | - | 231.91 / 329.57 | 3.0 |
| dam break (10.0 s) | PIC (blend 0) | 15360 | 0e+00 | -0.72% | 2.15% | 0.041 | - | - | 2.76 / 3.11 | 2.2 |
| dam break (10.0 s) | FLIP (blend 0.95) | 15360 | 0e+00 | +0.37% | 5.48% | 0.165 | - | - | 3.07 / 5.55 | 2.2 |
| pouring (4.0 s) | PBF (M20) | 11520 | 0e+00 | +37.98% | 0.00% | 0.787 | - | - | 236.52 / 364.98 | 3.0 |
| pouring (4.0 s) | PIC (blend 0) | 11520 | 0e+00 | +2.12% | 0.63% | 0.382 | - | - | 2.57 / 4.91 | 2.2 |
| pouring (4.0 s) | FLIP (blend 0.95) | 11520 | 0e+00 | +1.21% | 0.00% | 0.369 | - | - | 2.71 / 5.28 | 2.2 |
| rotating box (3.0 s) | PBF (M20) | 9600 | 0e+00 | -12.86% | 14.21% | 0.284 | 26.8% | 43.0% | 63.29 / 116.05 | 3.0 |
| rotating box (3.0 s) | PIC (blend 0) | 9600 | 0e+00 | +0.00% | 0.00% | 0.130 | 0.9% | 8.0% | 1.29 / 1.36 | 1.2 |
| rotating box (3.0 s) | FLIP (blend 0.95) | 9600 | 0e+00 | +0.00% | 0.00% | 0.077 | 54.0% | 71.5% | 1.32 / 1.37 | 1.2 |

Pouring drift is measured from the end of the pour, so it includes the falling
jet settling. Noise is sampled on the dam break at 1 s and at the end of the
pouring and rotating runs.

| Tier (dam break, 2 s) | Solver | Particles | Grid | Frame p50 / p95 ms | Peak MiB | Volume drift | Largest dip |
| --- | --- | ---: | --- | ---: | ---: | ---: | ---: |
| 4096 | PBF (M20) | 3900 | - | 44.82 / 46.85 | 0.4 | -11.05% | 18.46% |
| 4096 | FLIP (blend 0.95) | 3900 | 12x12x12 | 0.88 / 0.93 | 0.4 | +7.80% | 0.00% |
| 16384 | PBF (M20) | 16400 | - | 350.85 / 452.53 | 1.6 | -6.62% | 14.16% |
| 16384 | FLIP (blend 0.95) | 16400 | 20x20x20 | 5.98 / 6.58 | 1.7 | +2.74% | 1.17% |
| 32768 | PBF (M20) | 31620 | - | 1028.17 / 1330.66 | 2.9 | -6.53% | 14.99% |
| 32768 | FLIP (blend 0.95) | 33201 | 25x25x25 | 12.81 / 17.23 | 3.3 | +1.63% | 2.17% |
| 131072 (desktop) | FLIP (blend 0.95) | 132594 | 40x40x40 | 76.97 / 115.71 | 13.4 | +2.17% | 1.43% |
| 262144 (desktop) | FLIP (blend 0.95) | 261826 | 51x51x51 | 209.30 / 264.02 | 27.4 | +0.88% | 2.75% |

The tier runs stop at 2 s while the liquid is still sloshing, so their drift is
mid-motion, not settled. The 4k tier's 12³ grid is coarse enough for the
sloshing column to read +7.8%. PBF cannot run past its 32,768 capacity.

**What the comparison shows.**
- **Cost:** FLIP is 48–87× cheaper per frame than PBF at the same particle
  count. PBF pays for 4 neighbor-search iterations per substep; FLIP pays for
  one transfer and one multigrid pressure solve.
- **Volume:** under the shared estimator PBF settles 7–14% denser than its seeded
  lattice. Its constraint iterations do not reach rest density under gravity, so
  PBF's volume deficit is compression, not drift.
- **Rotation:** FLIP 0.95 keeps 54% of the rotating box's energy against 0.9% for
  PIC and 27% for PBF.
- **Noise:** FLIP is noisier than PIC (0.17 vs 0.04 on the dam break) but well
  below PBF (0.54).
- **Correction trade-off:** the volume correction costs rotation retention.
  β = 0.1 keeps 62% of the vortex energy and β = 1 keeps 34%, against 3D
  dam-break drift of 0.68% and 0.19%. 0.5 was chosen to keep the 10 s drift
  well inside 1%.

**Demo (`sage_fluid_demo`, M20 tier 1).** M28 is added to the existing M20
sandbox rather than a new demo: the solver is one config value, so tier 1's
pour over the glass bowl and jade Suzanne (M19 mesh-SDF colliders), its
emitter, collider callbacks and liquid renderer stay the same. **L** cycles
M20 Vulkan PBF → M28 FLIP 0.95 → M28 PIC, `--liquid=pbf|flip|pic` picks the
starting solver, and the HUD shows grid size, wet cells and the pressure solve
for FLIP/PIC. FLIP/PIC run on the CPU with `sage_jobs` in a box fitted to the
scene (28×29×28 cells of 0.084 m, 16,384-particle capacity). Their pressure
solve stays on the CPU: the advance runs inside the demo's GPU frame, where the
Vulkan pressure path would return `SAGE_ERR_BUSY`. `--bench` now runs tier 1
once per solver from a fresh pour, prints where the liquid ended up and fails
on any failed pressure solve. `--shot-dir=DIR` writes each tier's last frame as
a PPM.

| Tier 1 after 8 s (3,968 particles) | Sim per frame | Floor | On bowl/Suzanne | In flight | Inside a collider |
|---|---:|---:|---:|---:|---:|
| M20 Vulkan PBF | 0.03 ms (GPU, recorded) | 3,313 | 356 | 299 | 0 |
| M28 FLIP 0.95 | 9.0 ms | 2,812 | 785 | 371 | 0 |
| M28 PIC | 8.9 ms | 2,436 | 1,126 | 406 | 0 |

Two fixes came out of this. First, the M20 PBF box reached 0.75 m below the
drawn floor, so the poured liquid collected out of sight at y = −2.2; its
floor is now the drawn floor. Second, Suzanne's ears overhang the bowl rim, so
under every solver the stream runs off her rather than into the bowl. The
census measures that instead of a bowl fill.

The demo also exposed whole-cell solids. On a 0.084 m grid, a film under one
cell thick on Suzanne rested on voxel steps, leaving 1,879 FLIP and 2,370 PIC
particles on her after 8 s. The cut-cell boundary above replaced them, cutting
that to 785 and 1,126 (PBF, which collides with the smooth SDF, leaves 356).
What remains is mostly liquid held in her concave hollows at grid scale, plus
gap 6.

**Remaining gaps (recorded, not hidden):**
1. **Threading.** Classification, particle-to-grid, projection, collider
   push-out and reseeding are single-threaded. Only grid-to-particle and
   advection use `sage_jobs`. There is no GPU FLIP backend; `gpu` reaches only
   the M27 pressure solve through AUTO.
2. **Free-surface accuracy.** The free surface is first-order (Dirichlet at AIR
   cell centers, no ghost-fluid fraction), and reseeding fills only interior
   holes.
3. **Collider coupling.** Collider coupling is free-slip, and the reaction is
   pressure only (no viscous shear or two-way rigid-body solve). Weather drag is
   not applied to FLIP liquid.
4. **Splash transients.** The largest volume dip during a splash (5.5% in the
   3D dam break) is resolution-bound thin-sheet loss. A sub-cell surface
   reconstruction or sheet-preserving reseeding is the next step.
5. **Reference solver.** The optional desktop reference solver was not run; no
   plugin is registered.
6. **Cut-cell boundary is first-order.** A film about one cell thick slides
   down a 30° incline at 28% of frictionless speed (15% with whole-cell
   solids). An empty cut cell centered inside a collider stays closed until a
   particle enters it, so the film still moves partly in slide-then-drop steps.
   - Buoyancy reads 5–12% high: pressure is held at cell centers, and the
     liquid's grid measure includes the first-order free surface.
   - Walls thinner than a cell, with no corner inside them, are not seen by the
     grid; the particle push-out alone holds them.
   - Next step: full variational weights, meaning face control-volume
     fractions with the liquid level set extended into the solid and a
     ghost-fluid free surface.
   - Rejected along the way:
     - Area weights with that extension: liquid pockets with no particles
       added a cell of hydrostatic pressure, making the floor reaction 33%
       high.
     - Leaving SOLID cells' faces partially open: the solve and the divergence
       disagreed, and buoyancy was 54% low.

#### M29 — Conservative Shallow Water & Terrain Fluxes ✅ (2026-12-12)

- [x] **Conservative C99 SWE** (`sage_swe.h`, `sage_swe.c`, `libsage_swe.a`):
      cell-centered double-precision depth and X/Z discharge in SI units;
      minmod free-surface/velocity reconstruction, hydrostatic HLL shared-face
      fluxes, matching left/right bed-force corrections and forward-Euler time
      integration. One face evaluation debits and credits its two neighbors.
      No external numerical dependency, graphics dependency or ambient I/O.
- [x] **CFL, wet/dry and explicit budgets:** wave-speed substeps, reflective
      walls, fixed-stage reservoirs and one-way outflow; rainfall at rest,
      drainage bounded by available water, exponential momentum friction.
      Thin depth is retained below the velocity-division threshold. Only
      roundoff-scale negative depths can be repaired, and that volume is
      recorded separately; significant negativity/nonfinite state rejects the
      substep before mutation. A substep cap returns `SAGE_ERR_LIMIT` with the
      completed time prefix, without silently dropping time. Export receipts
      debit grid mass and proportional momentum, persist in a bounded ledger,
      and can return once after the external particles relinquish ownership.
      The integration test emits real M20 particles and checks the combined
      water budget, momentum restoration and rejection of a duplicate return.
- [x] **Terrain, streaming and M12 integration:** bilinear M9 bathymetry at
      finite-volume cell centers (`sage_terrain_seed_water`), one-cell neighbor
      reads before each common tiled update, and explicit main-thread residency
      synchronization (`sage_stream_sync_water`). Evicted tiles retain CPU
      depth/momentum and become reflective barriers; resume opens the face on
      the next substep, with no queued flux to count twice. Capacity exhaustion
      is explicit; retained solver memory is separate from M9 render/physics
      residency. Versioned little-endian `SAGESWE1` checkpoints store config,
      sources, time, all ledgers, pending transfers and suspended tile state,
      with an integrity checksum and validation on load. Same-backend replay is
      byte-identical after reload. Gameplay height/velocity/normal queries and
      `sage_vfx_bind_shallow_water` supply wet bounds, density-aware buoyancy,
      drag relative to the current and caller-selected PBR water material.
      Dry and suspended cells are omitted from rendering.

**Exit evidence (Apple M4 Pro, 24 GiB, macOS 27.0, Apple clang 21.0.0,
`RelWithDebInfo`, CPU double, 2026-12-12):** `sage_m29_test` covers rough wet/dry
terrain, closed water budgets, 1,000-step/10-second non-flat lake equilibrium
including a dry island, CFL cap reporting, source saturation, sloping-channel
reservoir/outflow budgets, real M9 unload/reload, outstanding transfer reload,
M12 buoyancy/relative drag and Ink rendering, malformed checkpoints and custom
allocator cleanup. The lake's maximum depth change is `4.44e-16 m`; maximum
discharge is `9.7e-15 m²/s`. Monolithic/tiled depth/discharge difference is
`1.44e-15`; closed and sourced budget errors are below `1e-10` of the volume
scale (the exit limit is `1e-4`).

The 1D Ritter dry dam uses a 10 m domain, 2,000 × 1 cells (`dx=0.005 m`),
upstream depth 1 m, gravity 9.81 m/s², zero initial velocity, and `t=0.5 s`.
The wet front is defined by `h > 1e-4 m` in both solutions: analytic position
`5 + (2 sqrt(g h0) - 3 sqrt(g h_cut)) t = 8.08511 m`; measured `7.96750 m`.
Error in propagation distance is **3.812%**, below 5%; integrated depth L1 error
is `0.0019902 m²`. This threshold is part of the fixture, not a claim about
sub-grid spray or a zero-depth front.

The asset-free `sage_swe_demo` seeds four 16 × 16 m M9 terrain tiles (4,096
water cells at 0.5 m), then runs a narrow inflowing river into a lower, broader
floodplain. At 60 simulated seconds it wets 954 cells, including 544 floodplain
cells outside the river. Volume is `10.5992223 m³`, equal to net boundary input
within `3.55e-14 m³`; cumulative shared tile transfer is `37.2589218 m³`.
`--output=river.ppm` exports a north-up X/Z depth map with tile seams.

Reproduce with `cmake --build build --target sage_m29_test sage_swe_demo`,
`./build/sage_m29_test`, `./build/demos/sage_swe_demo --seconds=60
--output=build/river.ppm`, and `./build/demos/sage_swe_demo --bench`.
Timing uses five warmup steps and 21 measured `1/60 s` host ticks on two tiles;
p50/p95 are sorted samples 11/20. Timestep substeps are recomputed from CFL.
Memory includes the world, tile slots, fields, ledger and persistent scratch;
it excludes the caller's fixture arrays, allocator overhead and renderer.
GPU/VRAM usage is zero for this CPU solver.

| Total cells | Step p50/p95 ms | Last substeps | Requested solver bytes | Checkpoint bytes |
| ---: | ---: | ---: | ---: | ---: |
| 2,048 | 0.223 / 0.230 | 1 | 118,968 | 68,464 |
| 8,192 | 0.790 / 0.947 | 1 | 463,032 | 265,072 |
| 32,768 | 4.747 / 5.291 | 2 | 1,839,288 | 1,051,504 |
| 131,072 | 52.873 / 53.963 | 4 | 7,344,312 | 4,197,232 |

The SDK exports `SAGE::sage_swe`, its header and `shallow_water` capabilities;
`SAGESWE1` is registered in the manifest. Strict C99 checks and the NIMBUS/KUMO
`sage_swe` cross-build pass; this is build evidence, not KUMO device timing.
The full host suite plus the SDK archive rerun pass (61 passed, one Vibrant
fixture skipped); the new exit, streaming, VFX, boundary and SDK checks were
rerun after final changes. An external C99 consumer links the installed
`SAGE::sage_swe` target and successfully steps a lake. This CPU reference does not represent overturning waves, automatic particle
surface detection, or two-way rigid-body water displacement. Particle ownership
and transfer receipt lifecycle are explicit host responsibilities.

#### M30 — Higher-Quality Fields, Turbulence & GPU Distance Updates ✅ (2026-12-12)

- [x] **Shared C99 fields** (`sage_field.h`, `sage_field.c`): dense or sparse
      integer-fetch views with explicit sample origin, spacing, component count
      and zero/clamp/periodic boundaries. Trilinear remains the default; limited
      tensor Catmull–Rom tricubic is selectable. Values are limited to the eight
      central taps (and >=0 for nonnegative transport), with analytic derivatives
      and radius-1/radius-2 brick halos built through the same boundary contract.
      M19 mesh-SDF trilinear gradients, M20 gas transport and open `SAGEVDB1`
      playback share the kernels. M26 retains its specialized legacy MAC taps by
      default and exposes a shared cubic path with the same solid ghost rules.
      Sparse volume sampling reads a logical halo across bricks without a new
      dense per-frame allocation; gas activity grows its stencil for cubic.
- [x] **Versioned real gradient Perlin** with seeded normalized lattice gradients,
      quintic fade, analytic smooth derivatives and optional periodic hashes.
      The existing sky function still selects **value/Worley v1**, byte-for-byte;
      `sage_sky_bake_noise_atlas_recipe` explicitly opts into gradient
      Perlin/Worley v2. The legacy cloud-map baker remains unchanged. `SAGEFLD1`
      settings record interpolation, recipe, seed, amplitude, spatial/time scales,
      periodicity and budgets in a checked versioned little-endian layout.
- [x] **Curl from a vector potential:** analytic curl for M20 emitter velocities
      and compatible edge-potential-to-MAC-face discrete curl for M26. Amplitude
      is a velocity coefficient, spatial scale is metres and time scale seconds.
      Obstacle shaping closes solid/wall faces; `sage_flow_inject_curl_noise`
      optionally uses M27 projection and rolls velocities back on solve failure.
      Vorticity confinement remains the separate, existing solver control.
      Procedural injection is an artistic field, not evidence of a physical solve.
- [x] **Actual Vulkan JFA + CPU reference** (`sage_distance.h`,
      `sage_distance.c`, `sage_distance_jfa.comp`): integer nearest-seed labels,
      deterministic distance/tie ordering, decreasing jump lengths and bounded
      local jump-1 refinement. The checked-in SPIR-V is generated and validated
      by `tools/embed_distance_shader.py`; no host shader compiler is required
      at runtime. Sign is supplied independently of unsigned propagation and
      checked against a separate signed reference grid. Requested collision error
      includes measured node error plus a conservative `sqrt(3)/2`-voxel
      trilinear interpolation bound. Excess error, missing seeds, inconsistent
      signs and declared thin/unknown features select the reference fallback.
      An immutable exact-query callback protects sub-voxel thin walls; absent
      that callback, such inputs or too-small budgets are explicitly rejected.
- [x] **Bounded updates and immutable publication:** input capture is fixed-size
      O(N), with no allocations in later update steps. Each advance is limited
      by full-grid pass count and validation-cell count. An offscreen Vulkan
      device owns a compute
      frame, inserts barriers and waits for the RHI completion fence before
      reporting completed passes. A completed request is still unpublished until
      an explicit publish call. Three preallocated version slots support pinned
      old readers; exhaustion and destruction with outstanding leases return
      BUSY. Cancellation/failure preserves the published version. Each geometry
      revision supplies its own immutable reference context, retained by the host
      for its leases. The M20/M28 collider bridge reads a pinned lease and a
      separately supplied solid velocity. M21 profile mapping keeps gameplay on
      trilinear and opts cinematic/authoring into cubic; gas, flow and streamed
      volume quality have explicit getters/setters and persistable metadata.

**Exit evidence (Apple M4 Pro, 24 GiB, macOS 27.0, Apple clang 21.0.0,
RelWithDebInfo, Vulkan 1.4.363/MoltenVK, 2026-12-12):** `sage_m30_test` exercises constant
and linear reproduction, derivatives, periodic and brick seams, smooth accuracy,
nonnegative density/temperature bounds, Perlin derivatives/periodicity,
recipe compatibility, settings round-trip, shared gas/flow/volume paths,
M19 BVH reference comparisons, CPU/GPU agreement, bounded fence progress,
publication, pinned readers, cancellation, invalid inputs, missing-seed fallback,
independent sign failure and allocator fault cleanup.

- Smooth sampler RMS error: **0.00612823 trilinear -> 0.000143631 limited cubic**.
  Step density remains in [0,1] and Kelvin samples within their central-tap bounds.
  Radius-2 sparse brick samples and derivatives agree with the dense field.
- Periodic compatible-discrete curl, after enforcing MAC alias faces: normalized
  divergence **1.49015e-7**, below 1e-5. Shaping at a wall-bounded solid block then
  projecting reduces RMS divergence **1.80756 -> 3.59424e-7 s^-1** with zero
  normal velocity on closed faces. Confinement is disabled in these fixtures.
- The seed-42 legacy cloud atlas retains FNV64 **`5a01878dec609ff1`**. V2 repeats
  exactly; its Worley G/B/A channels remain identical to v1. Perlin analytic
  derivatives match centered finite differences within `3e-4` (float, epsilon
  `1e-3` lattice units); periodic samples agree within `2e-6`.
- M19 closed-box mesh and translated/deformed-box fixtures use exact BVH closest
  point plus independent 3-axis parity sign classification. Refined JFA maximum
  node error for resolved boxes is **0.750001 voxel** on the declared
  16³/24³/32³/64³ fixtures.
  Vulkan and CPU signed grids agree exactly (declared acceptance `1e-6 voxel`).
  A 1 cm thin wall at 10.4 cm grid spacing selects the exact callback and retains
  a negative distance at an interior point missed by the coarse voxel sign grid.
  Failing independent signs and absent seeds also force reference use.

Reproduce with `cmake --build build --target sage_m30_test`,
`./build/sage_m30_test`, and `./build/sage_m30_test --bench`.
The following update timings include captured input, all JFA/refinement passes,
completion wait, readback, validation and publication. They **exclude host mesh
voxelization/sign/reference-grid preparation** and the renderer. Two warmups and
five measured updates use two jump-1 refinement passes; p50 is the median and
p95 the highest of five samples. CPU field storage includes three immutable
candidate/reference slots, labels, sign mask and builder metadata; GPU storage
is the two requested persistent label buffers. Allocator/RHI overhead and shared
pipeline/staging storage and borrowed input grids are excluded. CPU storage matches a recording allocator
and remains flat across updates.

| Grid | CPU p50/p95 ms | Vulkan p50/p95 ms | Host bytes | Requested GPU bytes |
| --- | ---: | ---: | ---: | ---: |
| 16³ | 0.823 / 0.879 | 0.516 / 0.816 | 135,744 | 32,768 |
| 32³ | 7.792 / 7.937 | 1.761 / 1.912 | 1,081,920 | 262,144 |
| 64³ | 65.639 / 66.117 | 3.672 / 7.078 | 8,651,328 | 2,097,152 |

100,000 positive scalar samples from a 32³ dense field take **4.653 ms linear /
17.029 ms cubic**. An 8³ scalar brick needs **4,000 / 6,912 bytes** including its
radius-1 / radius-2 halo. Default combined owned CPU/requested GPU budget is
128 MiB; oversized creation fails before allocation. Shader/pipeline resources
also remain subject to the RHI device's own budget.

The SDK exports `SAGE::sage_field` and `SAGE::sage_distance`, their plain C99
headers, interpolation/noise/distance capabilities and the `SAGEFLD1` settings
version. Strict C99 checks and NIMBUS/KUMO cross-builds of both new libraries
pass. Host regressions pass with the existing Vibrant fixture skipped. KUMO
runtime timings remain unmeasured; compiling the Vulkan path is not device
qualification. GPU noise generation, automatic mesh voxelization and Vibrant's
own sampler are not advertised by these CPU-field/Vulkan-distance capabilities.

#### Evidence and integration rules for M26–M30

All new runtime contracts remain C99; optional C++/vendor adapters stay behind
versioned plugin boundaries and audited licenses. No solver is advertised as
available before it passes its functional tests. SDK manifests report supported
solver, grid, interpolation and boundary modes; checkpoints record solver choice,
parameters, simulation time, seeds and state format version. Tests distinguish
same-backend replay determinism from cross-device numerical tolerance.

Each milestone publishes reproducible scenes, commands, compiler/backend versions,
units, error norms, grid/particle counts, timestep, p50/p95 time and peak memory.
Tests run without noise, confinement or artistic forcing first, then test those
features independently. Pressure residual alone does not prove conservation,
and a visually convincing demo alone does not prove any numerical method.

The reference design is informed by [Bridson's fluid-simulation course](https://www.cs.ubc.ca/~rbridson/fluidsimulation/)
and the projection/advection discussion in [GPU Gems, Chapter 38](https://developer.nvidia.com/gpugems/gpugems/part-vi-beyond-triangles/chapter-38-fast-fluid-dynamics-simulation-gpu).
Procedural velocity fields follow the mathematical approach of
[Bridson, Hourihan and Nordenstam's curl-noise work](https://www.cs.ubc.ca/~rbridson/docs/bridson-siggraph2007-curlnoise.pdf).
Distance-transform validation must respect JFA's approximate nature, discussed
in the [GPU distance-transform literature](https://www.comp.nus.edu.sg/~tants/pba_files/pba-old.pdf).
These references inform original implementation; they do not authorize importing
code without a separate license audit.

---

## M31–M60 — Production Capability & Unreal-Class Ambition

**Assessment and plan: 2026-12-08. All milestones in this section are planned.**
This is an engineering gap assessment from the present SAGE source, public
headers, tests and roadmap, compared with public Epic documentation. It is not
a head-to-head benchmark, a full implementation audit, or a claim that every
Unreal feature is production-ready on every platform. Epic's documentation is
live; comparisons must record the exact release, enabled plugins and hardware
when measured. We target equivalent useful outcomes, not proprietary designs,
asset compatibility, product branding or a clone of the Unreal Editor.

### What the gap actually means

SAGE currently has a substantial collection of engine foundations and focused
demos. It has not yet demonstrated the integrated workflows, scale, reliability,
platform qualification or external production use needed to call it an
Unreal-class general-purpose engine. Completing M20–M30 would improve fluids and
rendering significantly, but would not close those other gaps. A believable
character game, for example, depends on asset iteration, animation authoring,
input, UI, persistence, debugging and packaging as much as it depends on shading.

Use three separate objectives:

1. **Selected-game competitiveness:** ship a well-defined game with competitive
   visuals, responsiveness, performance and iteration speed. This is achievable
   before broad engine parity and is the first product goal.
2. **Production capability:** another team can build, debug, localize, ship,
   patch and maintain games using supported SDKs and tools without routine engine
   surgery. Prove this through M57–M59, not through feature counts.
3. **Breadth and ecosystem:** support substantially different game genres,
   platforms, content pipelines and independent teams. Training, support,
   plugins and years of maintenance are continuing work, not an algorithm milestone.

There is no defensible percentage-complete or delivery date from the current
evidence. Full general-purpose competitiveness is a multi-year, multidisciplinary
program as an engineering planning judgment, not a schedule estimate. Estimate
individual releases after selecting their games, staffing, hardware and scope.
Strong automation can accelerate implementation and checks; it does not replace
artist/designer trials, platform access, physical-device testing or shipped games.

### Evidence-backed baseline and capability ownership

**Existing** below means a scoped implementation is present, not production
equivalence. **Gap** means absent from the reviewed public contracts or not
demonstrated by the reviewed evidence; M31 will maintain the exhaustive inventory.
The SAGE-Lab SEED was read for interface ownership; its implementation was not
audited here. Editor requirements below are companion work for that repository,
not claims that Lab already implements them.

| Area | SAGE baseline / material gap | Existing and new owners |
| --- | --- | --- |
| Rendering | PBR/SSS/RT and individual reference tests exist. Temporal reconstruction, comprehensive GI, large-scene lighting and performance qualification remain | M21–M25; M33, M45–M47 |
| Fluids | M20 portable PBF liquid, sparse gas, depth-aware liquid/volume rendering and the three-tier demo are complete; an NVIDIA NvFlow adapter remains optional. **M26 Done** — incompressible-flow CPU reference and numerical contracts (`sage_flow` staggered MAC, Chorin projection, RK2 transport, damped-Jacobi pressure) plus PBF diagnostics/adaptive substepping | M20; M26–M30; M42 |
| Runtime scheduling | **M32:** dependency-aware tasks with priorities, cancellation, bounded tables and main-thread budgets; concurrent `parallel_for` batches; ECS systems with declared access run in parallel phases. Remaining: one scheduling mutex (no work stealing), no physical KUMO or >12-thread measurements | M32 |
| Scene identity and authoring | S3 landed persistent GUIDs, hierarchy, labels/asset refs and self-describing SAGEBIN1 scenes; S4 landed reflective META schemas, validation and a mutable editor; S5 landed deterministic tick snapshots, replay scrubbing, PIE play/pause/step and hot-reload hooks. Full lifecycle polish continues in M35/M53 | M35, M53 |
| Content pipeline | Typed packs, import and incremental packing exist; shared build caches, robust reimport and distributed cooking need production workflows | S2; M34 |
| Scripting and nodes | M11 compact custom VM is not a Lua integration or a complete designer programming environment; header exposes nil/number/string values, 64 globals and 32 fibers | S4–S5; M36 |
| Game framework | ECS, triggers and examples exist; reusable game/session/player, abilities and persistent-game conventions need explicit contracts | M35–M37 |
| Multiplayer | No production replication/prediction stack established; previously explicitly out of scope | M38–M39, M58 |
| Animation | Blends, root motion, IK and ragdolls exist; current skeleton cap is 64 joints and state-machine cap is 8 states. Retargeting, motion matching and full authoring are distinct upgrades | M40–M41 |
| VFX | Preset particles, decals and destruction exist; an extensible artist-authored CPU/GPU effect system is a larger capability | M42, M48 |
| Large worlds | Cell streaming, terrain, HLOD and portals exist. M32 raised the resident ceiling to a per-world limit (up to 4,096 cells, radius 31), added prop overflow (16 inline + up to 65,536 per cell) and async preparation. Transforms are still float | M32, M35, M43–M45 |
| Procedural environments | Runtime procedural examples are not a complete terrain/foliage/road/biome authoring pipeline | S7; M44 |
| AI | Navmesh/A*, local avoidance, utility behavior and traffic exist; current population caps include 64 pedestrians and 32 vehicles | M49 |
| Audio | Streaming, spatial panning, occlusion, reverb and musical timing exist; authorable DSP, spatial output options and dialogue workflow need upgrades | M50 |
| Runtime UI | M11 HUD (`sage_ui`) upgraded in **Ω17** (pre-U1 gate) with retained tree, built-in pure-C99 flexbox layout, clipping/scrolling, configurable widget cap, focus navigation, and queued events; Unicode shaping, IME, localization and accessibility drop in under the same seam in M51 | Ω17 → M51 |
| Cinematics | Timeline/checkpoints exist; camera/post work is planned, but editing, capture, interchange and robust export need production workflows | M23; M52 |
| Team authoring | Lab E0–E6 and S0–S6 establish the editor/SDK path; version-control workflows, resilient transactions and domain-specific debuggers are additional work | M53 |
| Diagnostics and QA | CTests, CPU traces, reference images, SDK smoke and boundary checks exist; broad device labs, integrated traces, stress and fault testing are not established | M31 |
| Platforms | HAL and multiple backends exist; a build or reference stub is not qualification of a shipped platform | S6; M54, M59 |
| Shipping and services | Packs/checkpoints are foundations, not a complete install/update/save/account/support product | M35, M39, M55–M59 |
| XR, browser and virtual production | No qualified product support established; distinct optional expansion tracks | M60 |

These limits are evidence of current scope, not an argument to remove every
bound. Keep small fixed-budget profiles where useful; introduce validated,
configurable capacities and scalable storage for production profiles. Never
advertise a capacity solely because a handle format can represent that many items.

Epic's documented comparison points include [Nanite's cluster-based geometry
streaming](https://dev.epicgames.com/documentation/en-us/unreal-engine/nanite-virtualized-geometry-in-unreal-engine),
[Lumen's dynamic lighting and reflections](https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-global-illumination-and-reflections-in-unreal-engine),
and [World Partition's coordinated streaming and authoring systems](https://dev.epicgames.com/documentation/en-us/unreal-engine/world-partition-in-unreal-engine).
None is equivalent simply to having LOD, ray tracing or a cell loader.
Likewise, [Blueprints](https://dev.epicgames.com/documentation/en-us/unreal-engine/blueprints-visual-scripting-in-unreal-engine),
[motion matching](https://dev.epicgames.com/documentation/en-us/unreal-engine/motion-matching-in-unreal-engine)
and [Niagara](https://dev.epicgames.com/documentation/en-us/unreal-engine/overview-of-niagara-effects-for-unreal-engine)
include authoring and debugging workflows beyond their runtime algorithms.

### Ordering, ownership and release rules

Milestone IDs do not imply waiting for M30 before starting M31. Preserve M20's
commitments; prioritize the following dependency paths alongside scoped feature work:

- **Foundation:** M31 starts immediately; S3 → S4 → S5/S6 establish identity,
  schemas and lifecycle. M32–M34 establish resource/scheduling/build contracts.
- **Make games:** S3–S5 → M35/M36 → M37, M40/M41, M51 and M53. Start the M57
  reference game early and use it to expose missing capabilities. That game is
  *Meiro*; its V-phases decide which feature milestones start (see the sequencing
  rule under "Path to a AAA-Class Reference").
- **Connected games:** define ownership/serialization contracts in M38 while
  M35/M37 are designed, then implement M38 → M39 → M58. Do not retrofit authority
  only after large single-player gameplay systems have shipped.
- **Visual and simulation scale:** M21–M25 with M33/M43 precede the relevant
  M45–M48 integrations. M26–M30 remain valuable specialized upgrades, not a
  prerequisite for every game or editor workflow.
- **Ship:** S6/M31/M34/M35 → M54/M55 → M57–M59, with M56 support throughout.
  Console work requires an authorized platform partner and device access.
- **Expand:** M60 is optional and separately funded/scoped. It does not block a
  desktop or console game release.

SAGE owns runtimes, schemas, compilers, headless tests and versioned SDK services.
SAGE-Lab owns NodoUI interaction, editors and user workflows through those SDK
services. The companion Lab scope needs its own backlog and acceptance tests;
this plan does not silently assign new E-numbers or change that repository.
Each track needs an accountable maintainer, representative content and someone
who uses the feature as a game developer. Multiple roles can share one person,
but adding milestone names does not add delivery capacity.

Every milestone below inherits these gates:

- A versioned contract, failure behavior, migration path, reference content and
  usable authoring/debugging path, or an explicit documented headless-only scope.
- A checked-in test/benchmark recipe identifying build, content revision,
  hardware, driver, resolution, quality profile, cold/warm cache state, and run
  duration. Report p50/p95/p99 timings, hitches, peak memory and relevant error
  metrics. An unavailable device is **unverified**, never a passing fallback.
- Stated capacity and resource targets set **before** acceptance runs. Use a
  fixed 60 Hz desktop gameplay profile (16.67 ms frame budget) as an initial
  reference target and a separate 30 Hz constrained profile (33.33 ms), subject
  to named content/hardware qualification. These are targets, not current results
  or blanket promises. Do not apply a desktop cinematic target to 128 MiB KUMO.
- Runtime integration, editor/CLI integration, packaged-build execution and
  supported-platform qualification are separately recorded. A demo or API stub
  does not pass the latter stages. Same-backend replay and cross-device numerical
  agreement are separate contracts; GPU simulation is not assumed bit-identical.
- Permissive core dependencies with exact-version/transitive license review;
  proprietary SDKs only in optional out-of-tree adapters. Public documentation
  informs requirements, not permission to import proprietary implementation.

### M31 — Capability Ledger, Observability & Continuous Qualification

**Status (2026-12-12):** diagnostic foundation implemented. Qualification remains
per feature/backend/platform; physical-device, external-comparison and remote-CI
exit evidence is still open. See [`qualification/README.md`](../qualification/README.md).

**Dependencies:** existing test/profile infrastructure.

- [x] **M31a:** maintain a machine-readable feature/backend/platform ledger with
  planned, implemented, integrated, validated and production-qualified states;
  record native execution versus fallback, limits, test artifact and revision.
  Audit historical completion claims without deleting their scoped evidence.
- [ ] **M31b:** correlate CPU/GPU/job/I/O/asset/network traces, allocation ownership,
  memory peaks and shader stalls; capture symbolized crash reports and reproducible
  sessions. Surface dropped trace events and profiler overhead.
- [ ] **M31c:** CI across supported compilers/backends; sanitizers where supported,
  parser fuzzing, allocation/I/O/device-loss fault injection, image/behavior
  regression tests, packaged-game tests and a physical-device performance lab.
- [ ] **M31d:** repeatable comparison projects with legally reusable source art,
  pinned engine/tool versions, matched cameras/output quality and disclosed
  feature differences. Measure visual/temporal quality, frame pacing, memory,
  cold/warm loading and creator task completion, including normal optimization
  effort in both engines. Publish failures and uncertainty alongside successes.

**Exit:** clean-checkout CI reproduces a published capability ledger and artifacts;
seeded crash, race, leak, corrupt asset and performance regressions are detected
by appropriate checks. Publish coverage gaps, rather than one global green badge.
Epic's [Insights](https://dev.epicgames.com/documentation/en-us/unreal-engine/unreal-insights-in-unreal-engine)
and [automation framework](https://dev.epicgames.com/documentation/en-us/unreal-engine/automation-test-framework-in-unreal-engine)
illustrate the breadth of this diagnostic and test workflow.

**Delivered foundation:**

- `qualification/capabilities.json` inventories 64 feature/backend records and the
  public SDK header surface. The runner emits per-platform implementation and
  validation states, source revision, artifact hashes, native/fallback identity,
  limits and gaps. A dirty checkout retains measurements but cannot promote a
  revision. Historical claims remain scoped; no production state is automatic.
- `sage_trace` is a bounded C99 collector with causal scopes, concurrent worker
  lanes, result codes and preallocated event storage. Optional app, profiler,
  jobs, VFS, sync/async asset, shader/pipeline-create and RHI providers share the capture.
  Network ingress is a host-supplied category; an engine transport remains M38.
  Allocation wrappers expose owners, live/peak bytes and allocation-failure
  ordinals. Capture JSON reports event overwrites, lane exhaustion, label
  truncation, clock anomalies and internal recorder overhead.
- Vulkan duration counters require completed native timestamp queries. They use
  CPU observation anchors with **unknown** cross-clock uncertainty, can observe a
  prior presented frame and exclude CPU timing fallbacks. Raw native driver,
  vendor and device properties are recorded. The older M30 evidence's MoltenVK
  label was inferred from the host; its exact historical driver identity is
  **unverified**, and its numerical/timing evidence is preserved as scoped.
- `sage_qualify_probe` and the standard-library Python runner capture deterministic
  jobs/behavior, 32x32 offscreen image agreement, replay, first/warm frame timing,
  p50/p95/p99/hitches, tracked allocation/RHI/process peaks, corrupt pack rejection
  and a separately cooked, headless packaged game with a pinned CRC. This fixture
  does not establish game-scale performance or cold filesystem loading.
- Isolated seeds exercise tracked leaks, allocation/VFS read failures, corrupt
  assets, synthetic post-submit errors, image/behavior mutations and a hitch.
  Separate ASan/UBSan/TSan builds require actual diagnoses of their crash, heap or
  race seeds. macOS probe builds retain dSYM source-line symbols. Native device
  loss/recovery and unwrapped vendor/OS leaks remain unverified.
- CI recipes cover Linux GCC/Clang, software Vulkan, macOS Clang, separate
  sanitizer builds and coverage-instrumented, allocation-bounded format fuzzing.
  Local build/test success does not assert that a remote matrix ran. Artifact
  uploads retain failures; the physical lab catalog explicitly lists missing
  device runs.
- An original CC0 courtyard recipe, fixed camera and comparison protocol require
  pinned engine/tools/source, quality/feature disclosures, raw artifact hashes,
  frame/load/memory/visual/temporal measurements, creator task results and both
  engines' optimization effort. The validator rejects incomplete or unmatched
  reports. External adapters/captures and creator trials are still unverified;
  no comparison or parity result is fabricated.

**Local implementation evidence:** 64 host CTests passed, with the unavailable
Vibrant fixture skipped separately. The runtime and detector-policy tests passed;
Ink and native Vulkan fixtures replayed deterministically and agreed within one
RGBA8 LSB. Eight non-sanitizer fault seeds were detected. Separate ASan/UBSan runs
passed the concurrent provider test and diagnosed source-line crash/heap seeds;
ThreadSanitizer also passed the concurrent provider test and detected its
source-line race seed. The KUMO/NIMBUS cross-build passed for the collector and
all modified provider libraries (compile evidence only).
10,000 parser mutations completed without a finding (five original valid format
seeds, 1,395 covered edges). These development runs used a checkout containing
pre-existing M28 edits, so the ledger correctly leaves their revision qualification
unverified. (M28 has since been committed and registered as integrated; its
revision qualification awaits the next clean-checkout capture.) A separate clean checkout of `c6f64e8733e5` then built all targets and the SDK zip,
passed **58/58 CTests** (SDL3/Vibrant optional targets disabled), validated the
external installed-SDK consumer and pinned packaged-game CRC, and passed Ink and
native Vulkan replay/regression gates. Its ledger has **39 validated / 207
unverified** feature/platform rows, with no production-qualified rows. Final
ASan/UBSan and TSan development captures also passed their separate gates. The
fixed-seed parser smoke completed 10,000 mutations. Artifact hashes, exact revision,
compiler/device identity and local artifact locations are recorded in
[`qualification/local-evidence-2026-12-12.json`](../qualification/local-evidence-2026-12-12.json).
These artifacts are local; remote CI/publication has not been performed.

**Remaining exit gates:** remote compiler/backend CI artifacts, physical KUMO and
REF_HIGH performance runs, Windows native validation, native GPU device-loss
recovery, calibrated GPU clocks, complete allocation coverage, external-engine
adapters/captures and creator trials. M31b–d stay open for this evidence. Publish
these gaps with each report; neither a checked-in workflow nor a cross-build is a
physical-device or production qualification.

### M32 — Task Scheduling, ECS Scale & Resource Lifetimes

**Status (2026-12-12):** scoped implementation complete. It was measured on an
Apple M4 Pro host and on KUMO under QEMU emulation. Physical KUMO hardware and
machines with more than 12 hardware threads remain unmeasured.

**Dependencies:** M31; coordinate ownership rules with S3–S5.

- [x] Dependency-aware task submission, priorities, cancellation and bounded
  queues; asynchronous I/O/decompression/uploads without single-batch pool
  ownership serializing unrelated work. Keep inline and deterministic modes.
- [x] Explicit ECS read/write access, deferred structural commands, safe snapshot
  iteration and extension components; retain generational lifetime checks and
  test generation wrap policy. Measure locality and scheduler overhead.
- [x] Per-world/subsystem resource ownership, memory arenas where justified,
  backpressure, streaming priorities and main-thread work budgets. Remove fixed
  demo ceilings through versioned APIs, not unsafe array-size substitutions.

**Exit:** combined animation/physics/streaming/volume workloads run concurrently
without races, deadlocks or unbounded queues; cancellation/shutdown and exhausted
budgets preserve a valid world. Publish scaling versus the current baseline on
small and large core counts, including the constrained target.

**Delivered (all additions are versioned; existing calls keep their behavior):**

- **`sage_jobs` ABI 2.** `sage_jobs_create_ex` sizes a preallocated task table and
  dependency-edge table (defaults 1,024 tasks and 4× edges).
  - `sage_jobs_submit` takes a priority (high, normal, low or background) and up
    to the edge limit of dependencies. Flags:
    - `HELD`: the task waits for `task_release_hold`.
    - `MAIN_THREAD`: the task runs only in `sage_jobs_pump_main(budget_ns, max_tasks)`.
    - `ALWAYS_RUN`: the task runs even when a dependency failed.
    - `DETACHED`: no handle is kept.
  - Ready tasks run by priority, and FIFO within a priority. Simultaneous
    dependents are released in submission order. Background work is limited to
    `background_lanes` workers.
  - Cancellation is cooperative: `sage_jobs_task_cancelled`.
    - A failed or cancelled dependency cancels its dependents, transitively.
    - `sage_jobs_quiesce(CANCEL)` drains the pool, and `destroy` cancels queued
      work and joins.
  - A full table returns `SAGE_ERR_LIMIT`. Rejections are counted, so queues stay
    bounded and callers see backpressure. `sage_jobs_dispatch` keeps its old
    `SAGE_ERR_BUSY` meaning for a full table, but no longer serializes behind one
    owning batch.
  - Concurrency:
    - Any number of threads may run `parallel_for` batches and submit tasks at
      once.
    - Waits run the awaited task inline if it is still queued, and otherwise help
      with other ready work (bounded depth), so nested waits beyond the worker
      count cannot deadlock.
    - Zero-worker pools run tasks at submission in a deterministic order.
  - Wakeups are limited to the number of ready tasks.
  - `sage_jobs_get_stats` reports live, peak, rejected, cancelled and failed
    counts.
- **`sage_ecs` ABI 2.**
  - Extension components: up to 256 types, with names, size and alignment checks.
    - Each pool keeps a structural version, so a view can detect that it is stale.
    - `component_snapshot` gives safe iteration while removing.
    - World snapshots (format version 2) carry extension pools, and restore
      rejects unregistered ones.
  - Deferred command buffers:
    - Commands may create pending entities; pending handles are resolved after
      apply.
    - A preflight check makes apply all-or-nothing on errors.
    - Stale handles are skipped, and byte limits are enforced.
  - `sage_ecs_system_register_ex` declares component and resource reads and
    writes.
    - Access is enforced at run time: a violation is refused and counted.
    - Each system gets its own command buffer, applied in registration order.
  - With a scheduler bound (`sage_jobs_bind_world`), non-conflicting systems in a
    phase run concurrently.
    - Legacy and exclusive systems remain barriers.
    - A full scheduler falls back to serial execution.
  - Generation policy is WRAP (default, as before) or RETIRE, which retires a
    slot after its last generation.
  - `sage_ecs_world_get_stats` reports world statistics.
- **`sage_stream` ABI 2.** Resident slots, the missing-cell list and sync jobs are
  allocated per world, up to 4,096 cells and radius 31; the 49-cell ceiling is
  gone.
  - `sage_stream_enable_async` prepares cells on the job pool:
    - near and far priorities;
    - an in-flight limit for backpressure;
    - cancellation when the focus moves away;
    - commits limited per update by `max_commits_per_frame`.
  - Providers may append props beyond the 16 inline ones
    (`sage_stream_cell_append_prop` / `sage_stream_cell_props`).

**Exit evidence (`sage_m32_test`, `sage_m32_bench`).**

- **Combined workload.** One pool runs the following concurrently:
  - declared ECS systems: steering, damage, integration and spawning through
    commands;
  - an animation system that samples the humanoid walk clip, with nested
    `parallel_for`;
  - Jolt physics as an exclusive system over 48 spheres;
  - asynchronous streaming;
  - SAGEVDB1 volume seeks (60 of 60 completed).
- **Determinism.** The world digest is identical with 0 and 7 workers. After
  shutdown with work in flight, the world still advances serially.
- **Other workloads.** The test also covers:
  - priority order, cancellation propagation, held tasks and table/edge limits;
  - main-thread budgets, and 256 nested waits over a single worker;
  - four concurrent submitters, eight outstanding legacy dispatches and
    teardown with outstanding work;
  - 81-cell residency, async commits within budget, cancellation after a
    teleport, and 40 props per cell;
  - WRAP aliasing versus RETIRE.
- **Parallel phases.** World digests match bit for bit across legacy serial,
  declared serial, 1, 3 and 7 workers, and a two-entry scheduler forced to fall
  back.
- **Checks run.**
  - 62 of 63 host CTests passed; the Vibrant fixture was skipped as usual.
  - ThreadSanitizer passed the M32 test in 8 of 8 repeated runs, plus the volume
    and M31 tests. ASan/UBSan passed.
  - The M32 test passes on KUMO (`aarch64-unknown-kumo`, NIMBUS SDK) under QEMU
    with one emulated Cortex-A72. That run excludes the volume step, because the
    packer is host-only.

**Host scaling** (Apple M4 Pro, 12 hardware threads: 8 performance + 4 efficiency).
Baseline is M31 `main` (`4a8cb0b`) built from the same benchmark source; medians.

| Workers | `parallel_for` 400k ms (M31 → M32) | 4 threads × `parallel_for` ms | 1,000 × 20 µs tasks ms (M31 dispatch+wait each → M32 submit all, wait) | 8 systems × 20k entities, ms/frame |
| ---: | ---: | ---: | ---: | ---: |
| 0 | 135.8 → 131.6 | 35.7 → 35.9 | 82.5 → 82.6 | 13.9 → 13.9 |
| 1 | 70.1 → 67.2 | 35.2 → 32.9 | 86.5 → 39.8 | 13.9 → 7.7 |
| 3 | 37.7 → 37.4 | 34.4 → 24.0 | 85.2 → 20.7 | 13.8 → 4.0 |
| 7 | 19.5 → 18.9 | 39.6 → 16.3 | 99.0 → 10.4 | 13.7 → 2.1 |
| 13 | 19.0 → 16.0 | 38.4 → 14.9 | 116.5 → 8.9 | 13.8 → 2.1 |

- **Concurrent `parallel_for`.** In M31, concurrent batches fell back to inline
  execution (`BUSY`). In M32 they share the workers.
- **Task submission.** M31 serialized dispatches behind one batch, so the
  1,000-task column compares M31's only usable pattern, dispatch-and-wait, with
  M32's submit-all-then-wait. Dispatch-and-wait in M32 stays at 79–87 ms.
- **ECS.** M31 ran systems serially. M32 runs eight disjoint systems in one phase
  (8 in flight). There are only 8 systems, so 13 workers add nothing over 7.
- **Scheduler overhead.** Empty task overhead:

  | Workers | ns per empty task | ns per link of an empty chain |
  | ---: | ---: | ---: |
  | 0 | 23 | 24 |
  | 1 | 42 | 51 |
  | 3 | 88 | 74 |
  | 7 | 232–372 | 60–68 |
  | 13 | 2,800–2,900 | about 78 |

  At 13 workers the 13 workers plus the submitting thread oversubscribe 12
  hardware threads, so independent zero-work tasks convoy on the single
  scheduling mutex. Keep tasks coarse (≥ several µs), or use `parallel_for`
  for fine-grained data parallelism.
- **ECS access cost.**

  | Access | ns per entity |
  | --- | ---: |
  | Dense view | 0.56 (M31 0.56) |
  | Random-order get | 2.98–3.13 (M31 2.90) |
  | Command record, create + set | 9.2 |
  | Command apply, create + set | 58.6 |

  The random-order get carries the access check, which a per-world counter of
  running declared systems keeps to one load when none is running.
- **Streaming main thread**, 7 workers, 600 updates at 25 m per frame:
  - sync, radius 2: 0.046 ms mean, 0.156 ms p99 (M31 0.037 / 0.130);
  - async, radius 2: 0.009 / 0.031;
  - sync, radius 4 (81 cells): 0.141 / 0.246;
  - async, radius 4: 0.033 / 0.095.
- **Combined workload.** The small fixture runs at 0.82 ms per frame inline and
  0.80 ms with 7 workers. It is a correctness fixture dominated by the exclusive
  physics barrier, not a scaling claim.

**Constrained target (KUMO, emulated).** The NIMBUS SDK `nimbus-run` runner
boots QEMU `virt` with **one** Cortex-A72 vCPU and 2 GiB, so worker threads are
time-sliced onto a single core. These numbers show behavior with oversubscribed
workers and the cost of the API, not hardware speed. TCG emulation is roughly
10–20× slower than the host. M31 → M32, same source:

| Measurement | 0 workers | 1 worker | 3 workers |
| --- | ---: | ---: | ---: |
| `parallel_for` 400k ms | 1785 → 1658 | 1791 → 1679 | 1792 → 1682 |
| 8 systems × 20k entities, ms/frame | 235.6 → 234.1 | 238.8 → 234.6 | 235.4 → 234.2 |
| Empty task / chain link, ns (M32) | 3485 / 3491 | 3514 / 3587 | 3562 / 3600 |

- **Parallel phases.** These add no overhead on one core.
- **Scheduler cost.** Per-task cost is flat across worker counts. Emulation
  dominates it: inline execution costs the same.
- **Streaming.** With 7 workers, async preparation reduces the per-update
  streaming time on the main thread:
  - radius 2: from 1.07 ms mean / 2.36 ms p99 to 0.029 / 0.091 ms;
  - radius 4: from 2.15 ms to 0.058 ms.
  
  The work still consumes the single core, so frame time improves only through
  pacing.
- **Access cost.** Random-order get went from 34.9 to 36.3 ns. Command apply is
  emulation-bound at about 9.9 µs per entity.
- **Correctness.** `sage_m32_test` passed on KUMO (`NIMBUS-STATUS ... 0`).
- **Runner workaround.** The SDK's runner could not stage from the read-only
  published SDK directory, because it copies the read-only boot image and then
  writes into it. A writable copy of the relocatable SDK was used instead.
- **Not measured.** RK3588 hardware and its 4+4 core layout.

**Remaining gaps:**
- Physical KUMO/RK3588 and >12-thread host runs.
- Work stealing or per-worker queues, which would replace the single scheduling
  mutex.
- Intra-system chunking or archetype storage.
- Access checks for the typed legacy render, physics and audio getters.
- Asynchronous file I/O and decompression for streamed cells, and off-thread GPU
  uploads.
- Clean-checkout ledger capture of this revision.

These are recorded in `qualification/capabilities.json`.

### M33 — Render Graph & Production GPU Resource Management

**Status (2026-12-13):** scoped render-graph implementation delivered for Ink and
native Vulkan. Existing renderer migration and additional backend/device gates
remain explicit; this is not an engine-wide production qualification.

**Dependencies:** M31/M32; supports M20 and M21–M25 integration incrementally.
M32's committed scheduler/ECS work is reused. The attachment/indirect contracts
below incorporate the existing `claude/m45-gpu-hiz-streaming-4389e3` planning work.

- [x] Declare pass reads/writes, resource lifetimes and queue ownership; derive
  barriers and transient reuse with a readable graph/debug trace. Preserve
  explicit escape hatches for external SDKs with validated synchronization.
- [ ] Capability-gated 3D/array textures, indirect work, timestamp queries,
  asynchronous transfer, descriptor strategies and multi-queue execution where
  available. Do not require bindless/mesh shaders on portable profiles.
- [ ] Device-local allocation/suballocation, staging rings, deferred destruction,
  pipeline compilation/cache compatibility and device-loss handling. Preserve
  tile-local/subpass opportunities and account for real driver allocations.
- [x] Attachment continuation for M45a-1's two-pass culling: a later raster pass
  continues color/depth from an earlier one with `LOAD_OP_LOAD` and no clear, and
  a compute pass (the Hi-Z depth downsample) runs between the two. The graph
  derives the depth attachment → sampled → attachment barriers, keeps
  cross-frame resources (previous Hi-Z pyramid, visibility state) alive, and
  flags each `LOAD_OP_LOAD` continuation on tiled profiles in its debug trace.
- [x] Indirect argument buffers are graph resources that compute writes and
  draws or dispatches consume. M45a-1's `HW_RASTER`/`SW_RASTER` buffers and
  M45a-2's compute raster, 64-bit visibility buffer and material-bin passes
  then fit the graph without a redesign.

**Exit:** mixed render/compute/upload fixtures pass validation and resource-hazard
tests; resizing and profile changes do not leak or access retired resources. A
two-raster-pass fixture with an intermediate depth-downsample pass matches its
single-pass reference image. Publish high-water memory and CPU submission cost;
asynchronous compute is enabled only when measured to improve the relevant
workload.

**Delivered scope:**

- `sage_render_graph.h` / `sage_render_graph`: bounded C99 pass/resource tables,
  graph-owned typed/generation-checked IDs, RAW/WAR/WAW edges, explicit
  dependencies, stable topological scheduling and rejection of cycles, undefined
  reads, discarded reads, stale imports, invalid usages and callback accesses to
  undeclared graph resources. Compatible transient objects reuse physical slots
  only across non-overlapping lifetimes. Persistent/exported lifetimes are retained.
- Vulkan lowers resource barriers to actual buffer dependencies and image-layout
  transitions. LOAD attachment transitions work through both the graph and legacy
  RHI callers; depth sampling between raster passes is covered. The JSON plan
  includes lifetimes, edges, uses, physical slots, last-frame barriers, queue
  mapping and tiled-profile LOAD warnings. M31 traces correlate graph/pass/RHI,
  native timestamp durations and pipeline-create CPU spans without open scopes.
- Opt-in device-local Vulkan buffer pages suballocate aligned native memory and
  reuse holes. Legacy mapped buffers retain their API. Logical object estimates
  and application-owned `vkAllocateMemory` commitment/counts/peaks are separate;
  neither is OS-wide residency or opaque driver-internal allocation accounting.
- Bounded staging rings record aligned host-to-device copies without allocating
  or waiting in the copy call, report capacity pressure and reclaim from native
  submission fences. Graph-owned passes/resources defer reclamation until their
  last submission completes. Resize/reset invalidates graph IDs, retains a
  bounded compatible pool and supports explicit trimming; imports remain borrowed.
  Atomic history rebinding validates ping-pong mappings and per-frame definition
  state without recompilation or allocation.
- Extended structs preserve the older public RHI struct layouts. Native Vulkan
  supports sampled 3D/array creation and one-mip upload, compute samplers, indirect
  draws/indexed draws/dispatch and whole-resource copies/barriers. Capabilities
  gate unavailable paths; no 2D emulation is presented as 3D/array support.
- Opt-in recording policy rejects shader/pipeline creation during graph recording.
  Driver cache envelopes verify version, vendor/device/driver, native cache UUID,
  size and checksum before handing data to Vulkan. Native device-loss observations
  are sticky and stop graph execution; teardown/recreation is the recovery boundary.
  Synthetic post-submit errors test propagation and are not labeled native loss.
- The native fixture uses compute-written indirect arguments, early indexed/non-
  indexed raster work, compute depth downsampling and a late LOAD continuation.
  It compares against a one-pass reference image and checks the intermediate
  depth values. Additional fixtures sample actual 3D/array textures, exercise
  page-hole reuse, repeated size/profile changes, allocation failures, stale/foreign
  IDs, read-after-discard, external acknowledgements, cache corruption, upload
  backpressure and forbidden frame-time compilation.

**Deliberate gates:** all queue preferences currently serialize on one graphics
queue. Multi-queue/async-compute scheduling stays disabled until there is measured
benefit. GL graph metadata/barriers, storage-image descriptors, image-memory
suballocation, bindless/BDA and arbitrary subresource aliasing remain unsupported
here. Existing `sage_render3d` retains its established path; migrating its full
M21–M25 frame sequence is incremental G-track work. Legacy native destruction can
still wait for device idle, so this is not a claim of stall-free multi-frame or
transfer-queue streaming. Native loss/recovery fault injection, physical KUMO/
REF_HIGH, other compiler/OS/device runs and complete driver residency accounting
remain separate qualification gates. See [M33 usage and limits](M33_RENDER_GRAPH.md).

**Local qualification (2026-12-13, `3c73b5108456`):** clean-capture M33 Ink and
native Vulkan fixtures pass; synchronization validation reports no VUID/hazard
errors. ASan/UBSan pass Ink/Vulkan, TSan passes independent-device graph creation,
and the installed SDK/zero-embed consumers and KUMO cross-build pass. The 32×32
fixture uses 11,312 physical-object bytes and reports approximately 1.07 MiB of
application-owned driver commitment at peak; CPU submission includes fence waits.

The clean serial suite is **64/65**, with the unchanged M22 relative-speed assertion
failing on this Mac (an earlier parallel development run was 65/65). A separate
untouched-main checkout reproduces that failure after warmup: both trees measure
about 2.2 ms for 67% TAAU, with native no-TAA ranging about 1.9–2.2 ms. The assertion
has not been relaxed, and there is no global green qualification badge. Artifact
hashes, exact revisions and both baseline rounds are recorded in
[`qualification/m33-local-evidence-2026-12-13.json`](../qualification/m33-local-evidence-2026-12-13.json).

### M34 — Reproducible Content Builds, Reimport & Shared Caches

**Dependencies:** S2/S4; M31/M32 for instrumentation and scheduling.

- [x] Import manifests, dependency graph and content-addressed derived data keyed
  by source, importer/compiler version, settings and target. Local/shared caches,
  concurrent builders, cache corruption recovery and offline operation.
- [x] Stable asset identity across reimport; explicit skeleton/material/unit/color
  conversion; missing-reference diagnostics and cancellation. Keep glTF baseline;
  evaluate USD/Alembic/other DCC bridges as host-only, license-reviewed adapters.
- [x] Headless and distributed cook/shader builds with reproducible manifests,
  dependency explanations, bounded concurrency and content validators. Specify
  reproducibility limits for third-party codecs/toolchains rather than promising
  universal byte identity across unrelated versions.

**Implementation scope (2026-12-14):** delivered the host manifest/cache service
and additive cooked-pack/GUID/shader APIs on `codex/m34-content-builds`, based on
M33. Reused S2/S4 importers and the existing Waka digest instead of duplicating
them. Conversion policies cover static glTF mesh-local RH/Y-up geometry, explicit
unit scaling, material indices/linear factors and encoded texture colors; unsupported
skeleton/animation/morph conversion fails explicitly. Distributed operation uses
bounded filesystem worker shards. USD/Alembic/Assimp are evaluated host adapter
options; no new DCC dependency is bundled. See
[`M34_CONTENT_BUILDS.md`](M34_CONTENT_BUILDS.md) for contracts and limits.

**Exit qualification remains open:** two clean machines using the pinned toolchain produce matching required
artifacts; changing one source invalidates its dependency closure only. Interrupted
builds and corrupt caches recover. Benchmark a declared large project, including
cold import, warm import and single-asset iteration. Compare workflow scope with
Epic's [derived-data cache](https://dev.epicgames.com/documentation/unreal-engine/using-derived-data-cache-in-unreal-engine?lang=en-US).

Local integration tests cover two independent clean roots/caches with matching
required artifacts, dependency-closure edits, concurrent/shared/offline caches,
interruption/corruption recovery and native runtime identity/unit/material checks.
The declared synthetic 4,096-asset project contains 2,040 blobs, 2,008 schemas,
32 meshes, 8 textures and 8 shaders (~127.6 MiB unique source data). The final
8-worker run took 29.25 s cold, 1.77 s warm and
1.74 s for a one-source iteration that rebuilt exactly 3 assets; another clean
root took 29.42 s and matched every required pack/receipt. This is one Apple
Silicon host, not two physical machines or production-project qualification.

The clean full host suite passed 67/67 tests at `76b6c0475cc6`. The subsequent
shared-cache group-permission change passed all 5 affected CTest gates (including
17 Python integration cases) at `456c376534e8`. Address/undefined sanitizers,
relocated SDK cooking, external SDK consumers and additive-symbol loading passed.
The first full run exposed an installed cooker library-search-path defect; it was
fixed and the failed capture retained. Evidence, exact revisions and artifact
hashes are recorded in
[`qualification/m34-local-evidence-2026-12-14.json`](../qualification/m34-local-evidence-2026-12-14.json).
Platform/remote-storage and cross-machine gates remain open; no global production
qualification badge is claimed.

### M35 — Production Scenes, Prefabs & Persistent Game State

**Dependencies:** S3/S4/S5/S6, M34; coordinate with M38 before schema freeze.

- [x] Prefabs, nested instances, variants and stable override/merge rules;
  cross-scene references, soft references, world instances and component
  registration. Separate authoring data, cooked assets, replay and saved games.
- [x] Versioned save schemas with explicit subsystem participation; atomic
  commit, backups, quotas, migration and recovery from partial/corrupt writes.
  Save unloaded-world changes and stable references without serializing pointers.
- [x] Multi-world lifecycle and persistent/session state ownership; test play/stop,
  level transition, hot reload, undo and plugin unload against borrowed handles.

**Implementation scope (2026-12-14):** delivered bounded C99 managed worlds,
registered pointer-free fields, stable nested prefab/variant compilation, M34 scene
cooking, staged versioned subsystem saves and a host-only durable two-slot store.
Reuses S3 identities/hierarchy, S4 field types, M32 component storage and M34 caches;
legacy scene I/O and same-build replay remain separate. Runtime binding of VM,
physics/render/audio services and editor UI remain host/domain work. See
[`M35_SCENES_AND_SAVES.md`](M35_SCENES_AND_SAVES.md) for field/borrow/migration
contracts, M38 coordination and qualification limits.

**Exit fixtures:** nested prefab edits survive reimport and undo; an old release's save
upgrades through a documented migration chain. Simulated power loss leaves a
recoverable previous or new save, and unloaded-cell changes survive return.

The headless exit fixtures exercise reimport/undo, unloaded-cell edits across
save/load, play/stop isolation, reference resolution, lease/plugin guards,
V1->V2->V3 migration, transactional prepare failure, torn/corrupt two-slot recovery
and allocation failures. Production-project, real power-loss/device, remote storage
and additional-platform execution remain qualification gates; these scoped checks
do not establish engine-wide production parity.

Clean host qualification passed **69/69** tests at `d134d96664b9`, including
external SDK consumers and packed-prefab execution. Address/undefined sanitizers
and the NIMBUS KUMO static build passed; KUMO execution and real storage power-cut
qualification remain open. Exact revisions, checks and artifact hashes are in
[`qualification/m35-local-evidence-2026-12-14.json`](../qualification/m35-local-evidence-2026-12-14.json).

### M36 — Production Scripting & Typed Graph Infrastructure

**Dependencies:** S4/S5, M34/M35.

**Language direction selected: Waka.** The engine integration is specified
independently in [SAGE_SCRIPTING_CONTRACT.md](SAGE_SCRIPTING_CONTRACT.md), with a
[generated binding reference](reference/SAGE_BINDINGS.md) and
[machine-readable catalog](reference/SAGE_BINDINGS.json). Other language bindings
must follow this contract rather than duplicate undocumented Waka-specific rules.
M11 `sage_script` remains supported; production adoption/retirement requires the
remaining review and platform evidence in
[DR-W-0001](decisions/DR-W-0001-waka-adoption.md).

**Scoped implementation:** [M36_SCRIPTING_AND_GRAPHS.md](M36_SCRIPTING_AND_GRAPHS.md).
The existing Waka v1 runtime provides typed modules, component reflection,
structured concurrency, transactions, reload, profiling and debugger hooks.
M36 publishes all **63 host functions, two records and 11 modules** from the same
IDL as compiled C thunks, with explicit C parameter/field metadata. Generated
record codecs cover transform/raycast values; immediate-only writes are rejected
before mutation inside a transaction. The exception-free/RTTI-free shipping
runtime and desktop-only guarded compiler split in DR-W-0016 remains in force.

- [x] Select Waka as the gameplay language direction and publish the versioned,
  language-neutral host contract, generated JSON/Markdown reference and SDK copies.
- [x] Retain modules, typed bindings, diagnostics, VM memory/instruction limits,
  explicit reload/state policies and text authoring; add native-record round trips,
  conditional breakpoints, stacks/locals/watches, source-location and stepping checks.
- [x] Headless version-1 gameplay graph assets with stable function/node/pin IDs,
  reusable typed functions, deterministic compilation to Waka, dataflow/dominance
  validation, cycle/recursion rejection, version rejection and node source maps.
  Graph and equivalent text containers execute the same branching/wait/event feature
  through the same host contract. Other graph domains retain separate execution rules.
- [x] **Odin second-language candidate:** generate clean `sage.odin` C foreign
  declarations directly from `sage.symbols.json`, including explicit native types,
  records, nullable/out parameters and symbols. Native smoke checks C sizes/offsets
  and live clock/entity/transform/full-width GUID calls. This covers scripting host
  adapters, not the whole SAGE C API or automatic Waka transaction/scheduler semantics.
- [ ] Qualify additional target ABIs and hosted CI; complete outside adoption review,
  Ω12 `SageSimState`/replay and M35 save/world replacement adapters, and Ω13 asset
  reload watcher chaining. Tier A/pool snapshots are not complete game saves.
  Luau print/GC debug objects still import stdio; the strict zero-stdio archive
  gate in DR-W-0016 remains open independently of the passing exception/RTTI checks.
- [ ] Lab companion: searchable nodes, navigation, undo, previews, readable stop/error
  locations and a DAP/transport adapter over the synchronous engine debug API.
- [ ] Extend Odin coverage beyond scripting adapters: structured metadata for
  world/bootstrap, allocators, callbacks and the broader public SAGE C API,
  then qualify application lifecycle and each claimed target ABI. The initial
  `sage.odin` needs an existing SAGE/Waka host context and does not generate it.
- [ ] **TypeScript -> Luau/Waka feasibility:** SAGE/Waka has no bundled TypeScript
  frontend. [TypeScriptToLua](https://typescripttolua.github.io/docs/configuration/)
  lists a Luau target; pin/evaluate it, generate `.d.ts` from the host catalog,
  qualify imports/lualib/native calling conventions, exact identities, effects/
  transactions and composed source maps, then run the same packaged fixtures.
  [roblox-ts](https://github.com/roblox-ts/roblox-ts) is Roblox-oriented and needs
  platform adaptation. This is a follow-up gate, not supported TypeScript today.

**Exit:** designers implement, debug, package and migrate a branching gameplay
feature without editing engine code; equivalent text/graph cases obey the same
host contract. Invalid/cyclic graphs and runaway scripts fail with actionable
diagnostics. The headless scoped exit is covered locally; Lab/product workflow,
platform and persistence qualification remain open. Untrusted mods require M55
isolation, not merely a language VM.

### M37 — Gameplay Framework, Input & Reusable Game Systems

**Dependencies:** M35/M36; authority contracts designed with M38.

- [ ] Game/session/player/controller ownership, spawn/travel/pause, possession,
  cameras and local multiplayer; data-driven events/tags and explicit lifetimes.
- [ ] Rebindable action/context input, device switching, chords, remapping UI,
  haptics and saved per-user settings; handle disconnects and multiple users.
- [ ] Production character movement and cameras: stairs/slopes, moving platforms,
  crouch/jump/traversal modes, collision recovery and camera obstruction, integrated
  with root motion and network correction rather than separate demo controllers.
- [ ] Optional attributes/abilities/effects/cooldowns and interaction components,
  with cancellation and animation/audio/VFX hooks. Inventory, quests and combat
  examples remain replaceable game modules, not mandatory engine policy.

**Exit:** the M57 game uses reusable systems for its complete gameplay loop;
interruption, death, travel and reload do not leave effects or input ownership
stuck. The same authoritative actions work in M58. Epic's [ability framework](https://dev.epicgames.com/documentation/en-us/unreal-engine/understanding-the-unreal-engine-gameplay-ability-system)
is a comparison of workflow scope, not an implementation specification.

### M38 — Authoritative Multiplayer, Prediction & Replay

**Dependencies:** M31/M32, S3–S5; co-design with M35/M37, not after them.

- [ ] **M38a:** transport abstraction, stable network IDs, protocol/schema
  negotiation, serialization, bounded packets, disconnect/reconnect and headless
  dedicated servers. Never implement unaudited cryptography as an engine feature.
- [ ] **M38b:** server authority, ownership, interest management, dormancy,
  prioritized delta snapshots and validated RPCs; client interpolation, clock
  synchronization, prediction/reconciliation and lag compensation for a declared
  gameplay model. Separate authoritative physics from cosmetic fluids/VFX.
- [ ] **M38c:** replay recording/spectating and network simulation tools; optional
  rollback for explicitly deterministic subsystems, without assuming Jolt,
  Bullet and GPU results are interchangeable. Cross-version policy is explicit.

**Exit:** a headless server and multiple real client processes complete a shared
scenario under latency/jitter/loss/reordering, including late join and reconnect.
Start qualification with 4 players, then 16 and 64 only as separate load gates;
record tick cost, bandwidth, correction errors and memory. Do not infer MMO support.
Epic's [networking overview](https://dev.epicgames.com/documentation/en-us/unreal-engine/networking-overview-for-unreal-engine)
also emphasizes designing network ownership early.

### M39 — Online Services & Operable Multiplayer

**Dependencies:** M38, S6, M35; service-provider choice remains open.

- [ ] Optional provider interfaces for identity, sessions/lobbies, invites,
  matchmaking, relay/NAT traversal, presence, achievements and cloud saves;
  timeout, retry, offline and entitlement behavior. No mandatory hosted service.
- [ ] Server allocation, health/metrics, reconnect/draining, compatible rolling
  updates and load testing; cost/resource reports rather than just player counts.
- [ ] Voice/text communication adapters, mute/block/report hooks, privacy controls
  and retention policy. Anti-cheat integration and abuse response are explicit
  operational responsibilities, not claims of cheat-proof networking.

**Exit:** staging deployment handles login outage, lost connection, expired tokens,
server replacement and service recovery without lost persistent progress or
exposing credentials. Test-provider and offline modes remain usable in CI.

### M40 — Scalable Animation, Retargeting & Locomotion

**Dependencies:** M32/M34/M35/M36; preserves M7 functionality.

- [ ] Configurable skeleton/clip capacities with format migration; additive and
  layered blending, sync markers, animation events, inertial transitions,
  compression error budgets, animation LOD and parallel evaluation.
- [ ] Retargeting between proportions/skeletons; root/stride/orientation warping,
  full-body IK where needed, motion matching with authored search databases,
  trajectory queries and selection-cost debugging. Keep state-machine workflows.
- [ ] Capture/import and preview tools, per-bone diagnostics, reproducible runtime
  pose traces and animation/physics/network interaction tests.

**Exit:** the same locomotion set drives multiple proportions across slopes,
steps, turns and interruptions within declared foot-slip/pose error budgets.
Publish character-count scaling and compare motion matching with a tuned state
machine on responsiveness, memory and authoring effort.

### M41 — Rigging, Facial Animation & Character Production

**Dependencies:** M40/M36, S7 host kernels where relevant.

- [ ] Runtime/host rig evaluation contracts, constraint graphs, attachments,
  procedural controls, pose libraries, rig debugging and baking back to clips.
- [ ] Morph targets, facial curves, corrective deformation and lip-sync/capture
  import; skeletal LOD and deformation quality metrics. Asset/performer consent
  and distribution rights belong in the content provenance workflow.
- [ ] Lab companion rig/pose editors and DCC interchange; retain external DCC
  authoring. A proprietary character-creation service is not a dependency.

**Exit:** an independently authored character imports with body/face animation,
can be retargeted and debugged, and survives LOD transitions and packaged playback.
This does not claim a MetaHuman-equivalent asset library or capture service.

### M42 — Artist-Authored VFX Systems

**Dependencies:** M33/M34/M36, M20; M30 supplies optional field upgrades.

- [ ] Modular emitter/system graphs with typed parameters, events and reusable
  functions; deterministic seeds where supported, CPU/GPU compilation and explicit
  simulation-space semantics. Build original authoring/runtime designs.
- [ ] Sprite/mesh/ribbon renderers, collision/data interfaces, lights, SDF and
  volume integration; bounds, sorting, LOD, significance culling and budget limits.
- [ ] Live preview, per-stage profiling, particle inspection and bake/playback
  workflow in Lab; shader errors map to nodes and authored parameters.

**Exit:** an artist authors weather, a ribbon effect and a multi-stage explosion
without engine changes; gameplay events trigger them in a packaged scene. CPU/GPU
comparisons use stated tolerances, and overload degrades under a declared policy.

### M43 — Large-World Precision, Streaming & Persistent Simulation

**Dependencies:** M32/M34/M35; build on M9 rather than replacing it wholesale.

- [ ] Choose a world-coordinate strategy (e.g. integer cells plus local floats
  or double world positions) with camera-relative GPU coordinates. Apply origin
  shifts consistently to physics, animation, audio, particles, navigation,
  temporal histories and networking; not just render matrices.
- [ ] Multi-source streaming for players/cameras/teleports, dependencies, data
  layers, instancing and HLOD builders; I/O prioritization, memory reclamation and
  persistence of unloaded actors/simulation. Profile storage latency explicitly.
- [ ] Scalable spatial queries, world debugging, visibility and traversal tools;
  intentional capacity/memory budgets per profile, with graceful missing content.

**Exit:** a declared large-world route crosses cell/origin boundaries, teleports,
returns to modified cells and supports multiple streaming sources without broken
references, unacceptable precision drift or hidden unbounded residency.

### M44 — Terrain, Foliage, Roads & Procedural World Authoring

**Dependencies:** M34/M36/M43, S7; integrates M29 water when available.

- [ ] Layered terrain sculpt/paint with collision/nav rebuild regions, erosion
  as a host tool, spline roads/rivers and biome/foliage placement with stable IDs.
- [ ] Seeded procedural graphs with dependency-local regeneration, authored
  overrides, bake/runtime modes and streaming-aware evaluation. Support vegetation
  wind, LOD/impostors, interaction and shadow/overdraw budgets.
- [ ] Lab editing, preview, undo and region-build diagnostics; procedural output
  retains source provenance and must not overwrite intentional artist edits.

**Exit:** designers author a terrain/settlement/river biome scene; one edit rebuilds
only dependent regions, preserves overrides, and updates render/collision/nav
consistently. Epic's [PCG framework](https://dev.epicgames.com/documentation/unreal-engine/procedural-content-generation-framework-in-unreal-engine)
is a useful comparison for iteration and extensibility.

### M45 — Virtualized Geometry & Texture Residency

**Dependencies:** M33/M34/M43; independently gated geometry and texture work.

- [ ] **M45a:** GPU-driven visibility/indirect drawing and clustered mesh LOD,
  fine-grained streaming, error metrics and crack-free transitions. Start with
  static opaque meshes; deformation, masking, displacement and RT proxies each
  require separate compatibility tests before support claims.
- [ ] **M45b:** virtual texture page tables, feedback, cache management, offline
  tiling, residency fallback and border/mip filtering. Runtime terrain compositing
  is a separately measured extension, not implied by mip streaming.
- [ ] Conventional mesh/texture paths remain first-class for constrained devices;
  evaluate complexity against measured content wins before making either default.

**Exit:** geometry/detail exceeds resident budgets while bounded caches maintain
declared image/transition errors. Test rapid motion, cold cache and storage stalls;
report pop-in, missing detail, bandwidth and costs against ordinary LOD/mip paths.

### M46 — Scalable Lighting, Shadows & Volumetrics

**Dependencies:** M21–M25, M33/M43; M45 integration when available.

- [ ] Production local-light shadows, area-light approximations/light functions,
  cached or virtual shadow allocation and temporal stability; preserve a low-cost
  cascaded/mobile tier. Many-light scheduling is justified by measured scenes.
- [ ] Extend M24 GI/reflections for moving geometry, emissives, glossy surfaces,
  interiors, world streaming and disocclusion; track leaks, bias and convergence.
  Integrate volumetric local lights/fog and transparent/water lighting deliberately.
- [ ] Light-baking/import workflow, lighting debug views and renderer feature
  interaction tests. Path tracing remains an offline/reference option, not a
  promise of real-time parity on every device.

**Exit:** day/night interiors/exteriors, moving lights and objects pass reference
image and temporal tests under each advertised profile; publish frame cost,
memory, noise/leakage limits and fallback quality on actual target hardware.

### M47 — Material Authoring, Hair/Fabric Shading & Color Management

**Dependencies:** M14–M18, M33/M34/M36, M46.

- [ ] Typed material graphs/functions/instances with shader permutation limits,
  parameter collections, compile/cache diagnostics, live preview and safe reload;
  schema and CPU/GPU evaluation support are explicit per node.
- [ ] Hair/strand and card shading, fabric and two-sided foliage, layered surfaces,
  displacement and transparency choices; retain lower-cost tiers. Test energy,
  tangent conventions, alpha coverage, RT compatibility and mixed-lobe behavior.
- [ ] End-to-end texture color-space metadata, scene/display transforms, HDR
  output and reference capture. Manage interchange and optional color tools through
  audited dependencies; distinguish display matching from physical light units.

**Exit:** authored character/environment materials survive reimport, renderer
switches and packaged builds; documented reference and HDR tests show supported
behavior, with unsupported combinations rejected or visibly downgraded.

### M48 — Cloth, Hair, Deformables & Destruction Production

**Dependencies:** M19/M32/M40/M41/M42; M20–M30 coupling only where required.

- [ ] Cloth constraints, attachments, self/character collision and LOD; hair guide
  simulation with card/strand bindings; optional soft-body/deformer backends with
  explicit numerical, memory and licensing constraints.
- [ ] Fracture authoring, hierarchical breakage, damage propagation, debris
  lifetime/caching and physical-material integration beyond pre-fractured demos.
- [ ] Editor previews, bake/cache options and authoritative-versus-cosmetic
  policies for networking. High-cost simulation is optional, never universally on.

**Exit:** garments, hair and destructible props survive fast motion, teleports,
streaming and LOD changes without unstable energy or invalid geometry; quantify
penetration, drift and cost. A server can run without cosmetic simulations.

### M49 — Production AI, Navigation & Crowd Simulation

**Dependencies:** M32/M35/M36/M43; extend M10.

- [ ] Tiled/incremental nav construction, multiple agent sizes, off-mesh links,
  dynamic obstacles and asynchronous path queries; optional volumetric navigation
  for flying/swimming agents as a separate mode.
- [ ] Authorable behavior/state/utility workflows, query scoring, perception and
  interaction reservations; live decision/path debugger and reproducible traces.
- [ ] Crowd/traffic LOD and background simulation, animation/navigation/physics
  coordination, budget scheduling and persistent behaviors across streamed cells.

**Exit:** scalable population scenarios handle blocked routes, doors, vehicles
and cell unload/reload without stale paths or deadlocks; publish agents simulated
at each fidelity, decision latency and p99 frame cost, not merely spawn count.

### M50 — Production Audio, DSP & Dialogue

**Dependencies:** M32/M34/M36, S6; extends M8.

- [ ] Authorable audio/DSP graphs, buses, modulation, effects, snapshots and
  sample-clock scheduling without allocations/blocking in the real-time callback.
- [ ] Optional HRTF/binaural, surround/ambisonic output and acoustic propagation
  tiers; voice concurrency/virtualization, streaming budgets and platform output
  changes. Audio graphs have their own real-time execution rules.
- [ ] Dialogue/localized banks, subtitle/cinematic hooks, loudness metering,
  waveform preview and live mixing/profiling; content rights recorded at import.

**Exit:** dialogue/music/effects remain synchronized during streaming and device
changes; underruns, voice steals, callback time and latency are reported under
stress. No callback stall is concealed by a successful offline render.

### M51 — Game UI, Internationalization & Accessibility

**Dependencies:** M34–M37; Lab may share services but owns its own UI.

**Pre-U1 Ω17 alignment (2026-12-13, `DR-W-0019`):** `sage_ui` gains a retained parent/child tree, configurable widget cap, built-in pure-C99 two-pass flexbox layout solver, container clipping/scrolling, `Toggle`/`Slider` primitives, keyboard/pointer focus navigation, FIFO queued events (zero re-entry), and `.wakabind` host bindings in **Ω17** so `waka/react-ui` (U1) and `waka/ui-kit` ship on real layout and focus semantics. M51 upgrades Unicode/BiDi shaping, localization, IME, and platform accessibility directly underneath this same `sage_ui` widget seam.

- [ ] Unicode text shaping, bidirectional layout, font fallback, grapheme-aware
  editing, line breaking and IME; localization keys, plurals, locale formatting,
  extraction/import and localized content cooking. Audit fonts and libraries.
- [ ] Scalable layout/styling, list virtualization, animation, input focus,
  gamepad/touch navigation, split-screen and safe areas with responsive scaling.
- [ ] Accessibility hooks for assistive technology where supported, text scaling,
  contrast, remapping, subtitle/speaker options and non-color-only signaling;
  usability testing with relevant users and devices, not checklist completion alone.

**Exit:** Latin, Japanese and Arabic fixtures render/edit correctly; localized
menus remain usable at enlarged text sizes and with keyboard/controller only.
Persist user settings and test IME/focus loss in packaged games. Epic's
[localization documentation](https://dev.epicgames.com/documentation/en-us/unreal-engine/localization-overview-for-unreal-engine)
demonstrates why glyph rendering alone is insufficient.

### M52 — Cinematics, Capture & Media Production

**Dependencies:** M23/M35/M40/M41/M47/M50, S5.

- [ ] Nested sequences, shot/take management, animation/audio/event tracks,
  constraints, curve editing, blending and deterministic evaluation policy for
  seek, preroll, cached simulation and variable rendering rates.
- [ ] Batch/headless shot export, resumable render jobs, image sequences/AOVs,
  color metadata, audio sync and reviewed media interchange/codec adapters.
- [ ] Live capture/timecode interfaces and Lab timeline tools; multicamera
  preview and isolated viewport state. Virtual-production stages remain M60.

**Exit:** a multi-shot sequence exports with repeatable supported state, correct
audio/timecode and frame numbering; failed jobs resume without dropped/duplicated
frames. An exported frame is traceable to content and engine revisions.

### M53 — Authoring Transactions, Collaboration & Domain Debuggers

**Dependencies:** S3–S6, M34–M36; companion Lab E2–E6 and later domain editors.

- [ ] Engine command/transaction services, stable selection, schema-aware diffs,
  dependency inspection and reversible changes; separate runtime worlds from
  authoring worlds. Crash recovery journals and autosave preserve user work.
- [ ] Source-control adapters, asset locks where needed, mergeable scene/prefab
  data and conflict reporting. Concurrent multi-user editing is a distinct later
  subgate after source-controlled collaboration works; define conflict semantics.
- [ ] Lab companion scope: robust NodoUI node navigation, keyboard workflows,
  animation/rig/VFX/audio/terrain editors and integrated scene/script/asset debug
  views. Shared polish does not eliminate each domain's specific UX requirements.

**Exit:** two users edit a real project, resolve conflicting changes, recover a
crash and reproduce a bug from a saved session. Independent creators complete
representative tasks; record completion time, errors and lost-work incidents.
No engine milestone is marked editor-integrated before those workflows work.

### M54 — Qualified Desktop, Mobile & Console Platform Adapters

**Dependencies:** S6, M31/M33/M35/M37/M51; per-platform subgates.

- [ ] Native Windows/Linux/macOS qualification, packaging, input/audio/HDR,
  lifecycle and crash-symbol delivery; backend choice follows measured support,
  not an assumption that Vulkan alone covers all shipping targets.
- [ ] Android/iOS and KUMO device profiles with thermal/memory/lifecycle tests,
  touch/controllers, storage constraints and explicit feature fallback. Web is M60.
- [ ] Out-of-tree licensed console adapters for platform APIs/RHI, users, save
  storage, suspend/resume, entitlements, services and submission tooling; private
  tests and partner ownership. A public stub cannot satisfy this gate.

**Exit:** each claimed platform runs the packaged reference game on actual target
hardware and passes its published SAGE qualification matrix. Console certification
is separately gated in M59; exact confidential requirements stay with authorized
partners. Epic likewise [gates console resources on approved developer status](https://dev.epicgames.com/community/learning/knowledge-base/B9xk/getting-started-with-console-development-for-unreal-engine-and-epic-online-services).

### M55 — Secure Packaging, Patching & Release Maintenance

**Dependencies:** M31/M34/M35/M54; coordinates with M39.

- [ ] Signed release manifests and validated content, resumable/atomic installs,
  dependency-aware patching/DLC, rollback, disk-space failures and compatible save
  migration. Existing XXH/CRC checks detect corruption; they are not authentication.
- [ ] Threat-model asset/network/script ingestion, sandbox risky host importers,
  fuzz parsers and bound decompression/allocations. Optional mod support has
  explicit capabilities and isolation; in-process native plugins are trusted code.
- [ ] Reproducible release inputs, SBOM/notices, dependency vulnerability response,
  crash triage, privacy-conscious telemetry and supported-release/deprecation policy.

**Exit:** interrupted installation/update, tampering, malformed assets and rollback
tests preserve a bootable supported version and recoverable saves. Release artifacts
include symbols, provenance and a tested patch/migration path from the prior release.

### M56 — SDK Stability, Documentation & Ecosystem

**Dependencies:** S0–S6, M31/M34; starts alongside product development.

- [ ] Versioned module/plugin contracts, capability discovery, compatibility
  negotiation, extension templates and migration tools; avoid both accidental ABI
  breakage and indefinite support for unmaintainable internal layouts.
- [ ] Tested tutorials, task-oriented docs, sample projects with redistributable
  assets, API documentation, debugging guides and contributor onboarding.
- [ ] Maintainer/review/support ownership, issue triage, security contact and
  release cadence. Optional plugin discovery/distribution follows provenance and
  compatibility policy; a marketplace storefront alone does not create an ecosystem.

**Exit:** an independent developer builds an extension and completes a small game
from a released SDK using documented workflows, then migrates it to the next
supported release without editing engine internals. Track unresolved support debt.

### M57 — Integrated Single-Player Production Qualification

**Dependencies:** applicable preceding tracks, not every optional feature.
**Start the game early; this milestone gates its release, not its first prototype.**

- [ ] Build a representative complete game containing authored characters,
  interior/exterior traversal, interaction, saves, UI, localized dialogue, effects,
  a cinematic and packaged distribution. Content quality and game design receive
  explicit ownership; algorithms do not supply production assets automatically.
- [ ] Instrument cold start, load/travel/save, memory, frame pacing, input latency,
  build iteration and crash recovery. Run repeated long-session and content-churn
  tests, including release builds with editor/developer dependencies absent.
- [ ] Publish a scoped product support matrix and known limitations, then ship
  a patch. Start a second, materially different game with an independent user/team
  before claiming broad production suitability.

**Exit:** creators complete the game through public SDK/editor workflows; the
qualified release meets its predeclared budgets and has no unresolved release-
blocking crashes, data loss or progression failures in its acceptance suite.
Publish test duration and sample sizes; finite testing is not proof of no bugs.

### M58 — Multiplayer Production Qualification

**Dependencies:** M38/M39/M55/M56 and a representative networked game.

- [ ] Deliver a complete cooperative/competitive loop, dedicated-server build,
  join/reconnect, persistence and operations dashboard through the supported API.
- [ ] Test adversarial inputs, latency/loss profiles, long sessions, capacity,
  service failures and staged client/server updates using real processes/devices.
- [ ] Rehearse incident response and rollback; record bandwidth, server cost,
  simulation accuracy and capacity at the selected tick rate and content load.

**Exit:** a release candidate and subsequent compatible update pass the declared
multiplayer acceptance matrix. Do not promote the tested player count to a
different genre, tick rate or world complexity without new evidence.

### M59 — Console Shipping Qualification

**Dependencies:** S6, M54/M55/M57 (and M58 for online titles), licensed partner.

- [ ] Port the representative game using private adapters, target-device profiling
  and current platform-holder requirements. Test accounts, controllers, storage,
  lifecycle, networking, accessibility and system UI under the actual SDK.
- [ ] Establish responsibility for certification defects, patch submissions,
  SDK updates and support; preserve the permissive public SDK boundary.

**Exit:** the relevant platform holder accepts the title/submission under its
applicable process. Distinguish an engine adapter being ready from a title being
certified. Until then advertise only the specific measured porting readiness.

### M60 — Optional Product Profiles: XR, Web, 2D & Virtual Production

**Dependencies:** selected M33/M39/M47/M52/M54 services; separate decision gates.

- [ ] **M60a XR:** audited OpenXR integration, stereo/multiview, frame timing,
  late pose updates, interaction, comfort/accessibility and device qualification.
- [ ] **M60b browser delivery:** evaluate native WebAssembly/WebGPU portability
  separately from remote video streaming; each has different memory, latency,
  input, codec, hosting and compatibility requirements.
- [ ] **M60c virtual production:** synchronized multi-display rendering, camera
  tracking/lens calibration, compositing, genlock/timecode and stage operations.
- [ ] **M60d 2D games:** sprite/atlas and flipbook import, tilemap/layer authoring,
  pixel-art sampling/cameras and a deliberately selected 2D physics path. Reuse
  gameplay/UI/save systems while separately validating 2D rendering and editing.

**Exit:** each selected product has its own reference application, hardware matrix
and measured latency/reliability targets before being advertised. These tracks
are recorded to expose breadth gaps; they are not necessary to ship ordinary
desktop/console games and are not implicit commitments to replace all DCC tools.

### Keeping this roadmap accurate

Before starting each milestone, split its subgates into owned implementation
issues, freeze the initial acceptance fixture and publish an estimate based on
the current team. Record dependencies and uncertainty explicitly. Reassess after
each product release against real user blockers and contemporary alternatives.
Maintain a new-gap register; this assessment is broad, not an exhaustive inventory
of every Unreal subsystem or future capability. Retire unsupported claims when
evidence fails. A narrow, qualified capability is more useful than broad implied
support with no way to reproduce it.

---

## Path to a AAA-Class Reference: *Meiro*, Hardware Profiles & Enabling Tracks

**Added 2026-12-08.** The M31–M60 assessment above lists capabilities but leaves
six decisions open:

- which game to prove the engine on;
- which hardware counts as the AAA reference;
- how `sage_gpu` grows into a modern explicit RHI;
- how I/O is architected;
- how content gets in from DCC tools and capture;
- who owns what.

This section makes those decisions. It adds lettered tracks (`V`, `G`, `I`,
`D`, `C`) that sit beside the M/S/E milestones. It does not renumber anything,
and the gates in "Ordering, ownership and release rules" apply to every new
item. Numbers below are **targets to verify**, never results.

### 1. Reference game: *Meiro* (迷路, working title)

**Pitch.** A cinematic mystery-driver maze runner. A night driver follows
broadcasts on the car radio to unravel a disappearance in a city district whose
streets rearrange themselves every night. Each night is a drive through a
partly authored, partly seeded maze. Pursuers hunt the player, and clues are
found by driving, not by walking. The story advances through in-car dialogue
and short cinematic scenes.

**Why this game.** It exercises most of SAGE while keeping content risk within
reach of a small team:

- **Few characters.** The game is vehicle-centric, so on-foot animation is
  limited to cinematics. That keeps motion capture minimal.
- **Bounded art.** One district at final quality, not a RAGE-scale city.
- **Showcase conditions.** Night and rain show off the sky, weather and
  wet-surface reflections, and are forgiving of lighting that isn't finished
  yet.
- **A reason for procedural tools.** A maze that rearranges justifies streaming
  and procedural authoring with authored overrides.
- **A customer for the sculptor.** SAGE-Lab's sculptor (S7, E7–E9) gets a real
  job: hero landmarks, statues and set dressing that identify each maze layout.

| Meiro element | Existing SAGE base | Milestones it pulls |
| --- | --- | --- |
| Driving, handling, crashes | `sage_vehicle`, `sage_phys` (Jolt), wet-grip `SageWeatherState` (M6) | M37 input/cameras |
| Shifting maze district | `sage_stream` cells/HLOD (M9), `sage_ai` lane graph + navmesh (M10) | M43 multi-source streaming, M44 seeded graphs with overrides |
| Pursuers and traffic | `sage_ai` perception, RVO, signalled traffic (M10) | M49 subgates as needed |
| Night, rain, wet streets | `sage_sky` timecycle/weather (M5), `sage_vfx` rain/splashes (M12), `sage_rt` + denoise (M8.5/M13) | M22 TAA/upscaling, M24 probes/reflections, M25 decals, M46 local-light shadows |
| Radio-driven mystery | `sage_radio`, `sage_audio` stems/stingers (M8) | M50 dialogue/VO, M51 subtitles |
| Cinematics | `sage_seq` timeline/checkpoints (M11) | M23 physical camera, M52 trailer capture |
| Pedestrians diving aside | Active ragdoll `STUMBLE`/`GET_UP` (M7) | M40 subgates only if needed |
| Puddles and flooding (optional) | M20 PBF complete | M29 **only** if the design keeps flooding |
| Clues, chases, story logic | `sage_script` (M11) for graybox | Waka W3–W6 / M36 |
| Map, clue board, menus | `sage_ui` (M11) | M51 |
| Nightly checkpoints | `SAGEBIN1` checkpoints (M11) | M35 save schemas |
| Authoring | Lab E0 | S3–S5 + Lab E1–E4; E7–E9 for sculpted hero props |
| Portability proof | KUMO sandbox (M12) | `KUMO_128M` scaled build (§2) |

**Explicit non-goals for Meiro:** open-world scale, multiplayer, on-foot
gameplay outside cinematics, and character customization. Sources of content:

- CC0 libraries (for example Poly Haven textures, HDRIs and models);
- procedural buildings and roads via M44;
- sculpted hero assets made in Lab.

Every source license is recorded in pack metadata (M34/M55).

#### V-track: Meiro slice phases

- [ ] **V0 — Graybox (start now; uses only shipped subsystems).** One
      blocked-out district, driving, one pursuer, rain, one radio clue and one
      scripted `sage_seq` cutscene. Logic is in C plus M11 `sage_script`. It is
      a packaged build launched outside any IDE. It records the frame, memory,
      GPU and I/O traces that feed G0 and I0.
      **Exit:** a 10-minute loop is playable from the packaged build on
      `REF_HIGH`, and its traces are checked in with recipe metadata.
- [ ] **V1 — First playable.** Requires S3–S5, Lab E1–E4 and Waka W3. The
      district is authored and saved in Lab. Two maze layouts swap between
      nights. Story logic is in Waka, with nightly saves.
      **Exit:** a developer who did not write the gameplay code changes a clue,
      a layout and a cutscene in Lab, then plays the result without rebuilding
      the engine.
- [ ] **V2 — Vertical slice.** One complete night (about 20 minutes) at final
      art quality in one district, on `REF_HIGH` within the declared §2
      budgets. A `KUMO_128M` scaled build plays the same night with documented
      fallbacks.
      **Exit:** budgets met on recorded runs, with p50/p95/p99 published. It
      passes playtests with people outside the team. A trailer is captured
      through M23/M52.
- [ ] **V3 — Production decision.** Review V2 against cost per night of
      content. Either commit to the full game (3–5 nights), which becomes the
      M57 reference game, or re-scope it. The review is written down, including
      what V2 revealed the engine still lacks.

### 2. Platform & hardware profiles

The **design center is a capable Linux x86-64 / NVIDIA PC**. Portability is
kept by requiring every feature to declare its behavior on each profile
(native, reduced, or unsupported), not by designing for the smallest device.

| Profile | Reference hardware (record exact SKUs/drivers per run) | Role | Initial targets (unverified) |
| --- | --- | --- | --- |
| **`REF_HIGH`** (AAA reference) | Linux x86-64 (current LTS-class distro), 8-core/16-thread Zen 4 / Raptor Lake-class CPU, 32 GB RAM, NVIDIA RTX 4070-class 12 GB with hardware RT, PCIe 4.0 NVMe ≥ 5 GB/s, NVIDIA proprietary Vulkan 1.3 driver | Design center; Meiro V2 acceptance | 1440p output at 60 Hz with temporal upscaling (M22). p99 frame ≤ 20 ms during traversal, no frame > 33 ms. Cold boot to drivable ≤ 15 s. Night/maze transition ≤ 5 s. |
| **`REF_MID`** ("decently capable PC") | 6-core CPU, 16 GB RAM, RTX 2060/3060-class 6–12 GB, SATA SSD | Minimum spec | 1080p output at 60 Hz with upscaling. RT reduced or off. |
| **`WIN_DESKTOP`** | `REF_HIGH`/`REF_MID` hardware on Windows 10/11, Vulkan | Second desktop OS | Packaged-build parity from V2 |
| **`DEV_MAC`** | Apple Silicon, MoltenVK + native Metal 3 RT (`sage_rt_metal`) | Development host | Correctness and golden-image parity; performance not qualified |
| **`KUMO_128M`** | RK3588 / Mali-G610, `relibc`, 128 MiB GPU session | Portability proof | 30 Hz constrained profile, reduced draw distance, no RT, ASTC only |
| Consoles | Out-of-tree, licensed partners (M54/M59) | Later | Their RHI shape is checked on paper in G0 and in code in G6 |

- AMD and Intel GPUs (Mesa RADV/ANV, Windows drivers) are tested for
  correctness from V1. Testing only on NVIDIA hides vendor-specific bugs.
- Vendor-proprietary features (DLSS, Reflex, Aftermath) arrive only through
  optional out-of-tree adapters, under the existing dependency rule. FSR-class
  permissive upscalers stay in-tree under M22.
- The existing reference profiles in "Ordering, ownership and release rules"
  (60 Hz desktop, 30 Hz constrained) become `REF_HIGH`/`REF_MID` and
  `KUMO_128M` respectively.

### 3. G-track: `sage_gpu` v2, a modern explicit RHI

**Why.** Today's `sage_gpu` (M2/S1) has these properties:

- commands are recorded on the device itself (`sage_gpu_cmd_*(SageGpuDevice*)`);
- there is one implicit frame (`sage_gpu_frame_begin`);
- resources bind to slots;
- the only barrier is the coarse `sage_gpu_cmd_memory_barrier`;
- uploads (`sage_gpu_buffer_upload`, `sage_gpu_texture_upload`) and pipeline
  creation are synchronous;
- render passes and subpasses are objects in the Vulkan 1.0 style.

That design is right for portable demos and KUMO. On the AAA path it causes
four problems:

- no parallel command recording;
- no async compute or transfer queues;
- frame hitches from pipeline compiles and uploads;
- over-synchronization, plus a shape that maps poorly onto D3D12 and console
  APIs.

**Principle:** one API with two tiers. The v1 ABI stays as the **portable
tier** (GLES 3.1, Ink, and Vulkan 1.2 on Mali). v2 adds an **explicit tier**
for `REF_HIGH`/`REF_MID`, and v1 calls become wrappers over v2 wherever v2
exists.

- [ ] **G0 — Measure and specify (alongside V0).** Use V0 traces to quantify
      pipeline-creation hitches, upload stalls and barrier cost on `REF_HIGH`.
      Write the v2 design document. It must map every v2 concept onto Vulkan
      1.3, D3D12 and Metal 3, and name the console-API risks without NDA
      content. Have it reviewed by outside graphics experts before any v2 code.
      **Exit:** a reviewed design with a three-API mapping table and measured
      v1 baselines.
- [ ] **G1 — Command lists and queues.** `SageGpuCmdList` objects can be
      recorded on any `sage_jobs` worker and submitted to graphics, compute or
      transfer queues. Synchronization uses timeline semaphores or fences, and
      frames in flight are explicit.
      **Exit:** `sage_render3d` records its main passes in parallel, v1 golden
      images are bit-identical, and the S1 multi-viewport tests still pass.
- [ ] **G2 — Resource and binding model.** Descriptor-indexed (bindless)
      heaps, mapping to Vulkan descriptor indexing, D3D12 descriptor heaps and
      Metal argument buffers. Buffer device addresses where available.
      Sub-allocation (evaluate Vulkan Memory Allocator, MIT). Deferred
      destruction, and explicit resource states with synchronization2-style
      barriers emitted by the M33 render graph. Slots remain in the portable
      tier.
      **Exit:** validation-clean `REF_HIGH` runs of V1 content. Memory
      high-water and allocation counts are published against v1.
- [ ] **G3 — Pipeline lifecycle (no frame-thread compiles).** `sage_pack`
      writes cooked pipeline manifests that cover every material × pass ×
      vertex-layout permutation known at cook time (this coordinates with
      M47's permutation limits). Pipelines compile asynchronously on workers,
      persistent driver caches are keyed by device and driver version, and
      precompilation runs behind loading screens. Hitch telemetry flags any
      compile on the frame thread.
      **Exit:** a cold-cache traversal of the Meiro district shows zero
      frame-thread pipeline compiles, and first-launch precompile time is
      recorded on `REF_HIGH` and `REF_MID`.
- [ ] **G4 — Streaming uploads.** Staging ring buffers, transfer-queue
      uploads with completion fences, and a per-frame upload budget shared with
      the I-track. Decompression writes straight into staging memory.
      **Exit:** driving the district at top speed shows no frame-thread upload
      stall above 1 ms on `REF_HIGH`.
- [ ] **G5 — GPU diagnostics.** GPU timestamps and pipeline statistics
      flowing into `sage_profile` (and Tubular Pulse where adopted). Validation
      layers in CI on `REF_HIGH`. Device-lost recovery with breadcrumbs
      (`VK_EXT_device_fault`; vendor crash tools only through out-of-tree
      adapters). Debug names on every resource and shader.
- [ ] **G6 — Second explicit backend proof.** **G6a:** native Metal 3 for
      the main `sage_render3d` passes (the dev host, which builds on
      `sage_rt_metal`). **G6b:** a D3D12 backend before any Xbox-class adapter
      discussion under M54.
      **Exit:** the same golden images on Vulkan and on each second backend,
      proving v2 is not Vulkan-shaped.

M33 (render graph) builds on G1–G2. Its barrier derivation targets v2's
explicit states, and the portable tier keeps M33's tile-local and subpass
paths.

### 4. I-track: I/O architecture

**Today.** `SageVfs` is synchronous and opens by path on every call
(`read_range(path, offset, …)`). Asynchrony exists only because `sage_stream`
blocks worker jobs. `SAGEPAK2` stores 64 KiB LZ4/Zstd chunks.

**Approach: measure first, then build a small request-based layer inside SAGE.
This is not a new project.** CPU LZ4 decompresses at several GB/s per core,
which is likely enough at Meiro's scale. Exotic paths are added only if
measurements demand them.

- [ ] **I0 — Trace and budget (alongside V0).** Record every read (file,
      offset, size, requester, deadline, latency, decompress time) during V0
      runs on `REF_HIGH` NVMe, a `REF_MID` SATA SSD and KUMO. From that,
      derive the bandwidth needed at top vehicle speed and during maze
      reconfiguration.
      **Exit:** a published trace and per-profile I/O budget, plus a written
      decision on whether CPU decompression suffices.
- [ ] **I1 — `sage_io` request API.** Open file handles once rather than by
      path per read. Batched asynchronous requests with priority, deadline
      and cancellation, completion signalled on `SageJobPool`, and a bound on
      in-flight bytes. Backends:
      - Linux `io_uring` through raw syscalls (no new dependency), with a
        `pread` thread fallback;
      - Windows `IoRing` or overlapped I/O;
      - macOS `pread` threads;
      - KUMO VMO grants;
      - an in-memory backend for tests.

      `SageVfs` becomes a synchronous shim over `sage_io`, so no caller breaks.
      **Exit:** identical results on I0 trace replays, with p99 latency
      reported against the baseline.
- [ ] **I2 — Pack layout for streaming.** `sage_pack` orders chunks by
      streaming locality (cell, LOD and first use, taken from I0 traces),
      aligns them for direct I/O, stores each cell's data contiguously, and
      decompresses into G4 staging memory without extra copies.
      **Exit:** cold traversal reads are predominantly sequential, and the
      ratio of bytes read to bytes used is published.
- [ ] **I3 — One scheduler for all streaming.** A single deadline-based
      priority scheduler across stream cells, textures (M45 later), audio
      streams and scripts, with backpressure. It integrates with M32 and M43.
      **Exit:** Meiro's night transition and maze reconfiguration finish
      within the §2 budgets while the player keeps driving.
- [ ] **I4 — Optional, evidence-gated: GPU decompression and better
      compression.** Considered only if I0/I3 show `REF_HIGH` is bound by CPU
      decompression. Candidates are permissively licensed GDeflate-style GPU
      formats, and Tubular Crunch (OpenZL) for cook-time ratio. The CPU path
      remains the reference.

### 5. D-track: DCC interchange & bridges

**Policy:** one runtime path (source asset → `sage_pack` → `SAGEPAK2`), any
number of importers, and **no DCC SDK in-tree**. Heavy or proprietary
dependencies live in separate host processes or separate repositories.

- [ ] **D0 — Source-asset conventions (start now; cheap).** glTF 2.0 stays the
      baseline, using the existing `cgltf`. Units are meters, +Y up and
      right-handed, matching `sage_ecs`. Naming conventions cover LODs and
      colliders (extending the existing `colliders/` convention) and material
      mapping to `SAGEMTL1`. A validation report is shown in Lab E1. Export
      presets are tested for Blender and Maya glTF exporters.
      **Exit:** Meiro V0/V1 assets import with zero manual fix-ups, and
      violations produce actionable diagnostics.
- [ ] **D1 — OpenUSD layout import (host-only, on demand).** Scene layouts,
      cameras, lights and instancing come from USD into `SAGEBIN1` scenes. It
      runs as a separate host tool (`sage_usd_import`) so OpenUSD and its
      dependencies never link into `libsage_pack` or the SDK's core libraries.
      OpenUSD uses a modified Apache-2.0 license, which needs review before
      vendoring.
      **Trigger:** Meiro layout work moves into a DCC, or an outside team
      needs it.
- [ ] **D2 — Alembic caches (BSD-style license, on demand).** Baked
      simulation and hero cloth for cinematics, played through `sage_seq`.
- [ ] **D3 — `sage-bridge` live-link protocol.** A versioned, documented
      local-socket protocol carrying transform, camera, material and mesh
      deltas, with SAGE-Lab as the receiver. DCC plugins live in **separate
      repositories** under whatever license their host requires: Blender
      add-ons are GPL, and Maya/Houdini plugins use proprietary SDKs. That
      keeps the SAGE and Lab boundaries intact. The first plugin is Blender,
      written only after D0 proves the static path.
- [ ] **D4 — Sculptor round-trip.** S7 authoring meshes import and export
      high-poly interchange (OBJ/PLY first) so Lab-sculpted assets and
      external DCC sculpts move both ways. S7 bake kernels produce game-ready
      assets. Assimp (BSD-3, already a host dependency of
      `sage_bistro_bake`) covers legacy FBX/OBJ import. The Autodesk FBX SDK
      is out-of-tree only.

### 6. C-track: capture pipelines

"Capture" means three different things here. Meiro is chosen partly to keep
all three small.

- [ ] **C0 — Motion library path (V1).** Permissively licensed motion data
      (for example the CMU Graphics Lab Motion Capture Database; verify each
      source's terms) imported as BVH, retargeted under M40, and cooked to
      `SAGEANM1`, with each clip's license stored in pack metadata.
      **Exit:** the Meiro driver's car entry and exit and cutscene idles play
      on the game rig.
- [ ] **C1 — Performance capture (decision at V2).** Body capture from an
      inertial or optical suit exported as BVH, FBX or USD. Facial capture as
      ARKit-style 52-blendshape curves feeding M41. Adopted only if Meiro's
      cinematics need performed scenes beyond keyframing.
- [ ] **C2 — Reality capture (outside the engine).** Photogrammetry with
      external host tools (for example COLMAP, BSD-3) → high-poly → S7
      retopology and bake → D0 glTF. SAGE owns only the import path and its
      budgets.
- [ ] **C3 — Media capture.** M23 offline shot export plus M52. The
      acceptance test is the Meiro V2 trailer.

### 7. Sequencing rule: foundations first, features pulled by Meiro

> **Suspended 2026-12-09 (user):** Meiro is on hold until its essential assets exist
> and the plan in SEED is revised. Until a revised plan replaces this section,
> feature milestones proceed in numeric order (M21 → M22 → …), interleaved with
> foundation work. Rules 2–4 below describe the original gating and do not
> currently apply.

1. M20's open-core path is complete and evidenced; keep the NvFlow vendor adapter
   as an optional, host-gated follow-on and do not abandon the integrated demo.
2. **Until V1 exits, start only:** M31, S3–S5, M32, G0–G3, I0–I1, D0,
   Waka W0–W6 (M36), Lab E1–E4, and V0/V1 work.
3. Feature milestones (M21–M30, M40–M52) start only when a V-phase names the
   specific subgate it needs. V2 is expected to pull M22, M23, M24 and M25
   and parts of M46, M50 and M51. M29 is pulled only if flooding survives
   design review.
4. M33–M35, I2–I3, G4–G6 and Lab E5–E9 proceed as V2 requires them.

### 8. Ownership, repositories and outside expertise

A handful of developers means **six tracks with one accountable owner each**.
One person may hold two tracks, but the **Meiro owner should not also own a
foundation track**: the game is the engine's first customer and must be free to
report what is missing.

| Track | Scope | Owner |
| --- | --- | --- |
| Runtime foundations | S3–S5, M32, M35, Waka host integration | TBD |
| GPU and rendering | G-track, M33, rendering pulled by Meiro (M21–M25, M46) | TBD |
| Content pipeline and I/O | I-track, D-track, M34 | TBD |
| Gameplay and scripting | Waka W0–W8 / M36, M37, pursuer AI (M49 subgates) | TBD |
| Editor | Lab E1–E9 including the sculptor | TBD |
| Meiro | Design, narrative, art direction, content sourcing, C-track, playtesting | TBD |

- **Repositories.** The only new repository is `meiro/`: a game project that
  consumes the published `sage-sdk-*.zip` and a `.sagelab` manifest, exactly
  as an outside studio would. The I/O, USD and capture tooling live in SAGE
  as host-only tools. Bridge plugins and Tubular modules get repositories only
  when a track's exit report asks for one.
- **Outside expertise.** Use advisors where review is cheap and mistakes are
  expensive:
  - the G0 RHI design and its three-API mapping;
  - the I0 budgets;
  - D1/D3 interchange decisions;
  - Waka's W0 decision record;
  - the V2 playtests.

  Record their reviews as decision records next to the milestones.

### 9. What "on the AAA path" will mean

SAGE may describe itself as "on a AAA-class path" only when all of the
following hold:

- Meiro V2 runs on `REF_HIGH` within its declared budgets, with published
  traces;
- it was built through SAGE-Lab and a released SDK by people who did not
  write the subsystems involved;
- the same night plays on `KUMO_128M` with documented fallbacks.

Until then, describe the work as a scoped engine with a published plan. That
is honest, and it is still an ambitious claim.

---

## SAGE-Lab / Mochibu (餅部) Engine Prerequisites (`S0`–`S7`)

> **Parallel track — land ahead of / alongside M15–M20** (retrofitting GUIDs,
> reflective schemas, and incremental packing after M20 is expensive).
>
> **SAGE-Lab** (*Mochibu*, 餅部 — tracked in its own MPL-2.0 repository) **never
> embeds SAGE at compile time**. Instead, SAGE publishes **versioned,
> hash-stamped SDK `.zip` packs (`sage-sdk-<ver>-<triple>.zip`)** containing
> `sage-sdk.json`, dynamically loadable shared libraries (`libsage_sdk.dylib`,
> `libsage_pack_shared.dylib`), static archives + `SAGEConfig.cmake`, and
> `bin/sage_pack`. SAGE-Lab ingests and inspects SDK `.zip` bundles (and
> cross-toolchains such as **NIMBUS / KUMO**) at runtime via its
> Settings/Preferences UI, allowing multiple engine versions and target
> toolchains side by side. The dependency arrow is strictly one-way
> (`SAGE-Lab → ingested SAGE SDK zip`, never `SAGE → SAGE-Lab`). No editor or
> copyleft code ever enters this repository or exported game binaries.

| Milestone | Scope | Unblocks Lab | Recommended Timing | Status / Priority |
| --- | --- | --- | --- | --- |
| **S0** | Permissive `LICENSE`, license/boundary gate, versioned `sage-sdk/` install & `.zip` pack + `dlopen` dylibs | **E0** (SDK zip ingest + skeleton) | Before E0 | **Complete** |
| **S1** | `sage_gpu` Vulkan interop, multi-target/swapchain viewports & authoring VRAM budget | **E0**, **E5** (previews) | Before E0 | **Complete** |
| **S2** | `libsage_pack` incremental build library, symbol dedup & `SAGEPAK2` enumeration | **E1** (project + asset browser) | Alongside **M15** | **Complete** |
| **S3** | Persistent `SageGuid`, entity hierarchy, `SageAllocator` ECS & `SAGEBIN1` scenes | **E2** (viewport, gizmos, undo) | Before large scenes / **M16** | **Complete** |
| **S4** | Editor-reflective `SAGEBIN1` schemas (`SCHM` + strippable `META` chunk + writer) | **E3** (reflective inspector) | Before **M17** | **Complete** |
| **S5** | PIE sim/render split, unified tick snapshots/replay scrubbing & live asset reload | **E4** (PIE + timeline) | Alongside **M17–M18** | **Complete** |
| **S6** | `SageConsoleOps` platform vtable & permissive standalone `sage_player` template | **E6** (export + console plugins) | Before E6 (M20 adds `SAGEVDB1`) | **Complete** (SAGEVDB1 registered) |
| **S7** | Host-only authoring kernel library (`libsage_author`): sculpt, paint, vector & bake kernels, authoring source formats, editor pick pass | **E7–E9** (sculpt, paint, vector) | After **S3**; before E7 | **Complete** |

### S0 — Permissive Licensing, Boundary Gate & Versioned `sage-sdk` Install Pack  *(Complete — Unblocks E0)*

Establish the legal and packaging contract so external consumers ingest a
published, hash-stamped SDK artifact (directory or `.zip` bundle) at runtime or
build time rather than embedding SAGE's working tree.

- [x] **Commit a top-level permissive `LICENSE` file:** Added Apache-2.0
      [LICENSE](../LICENSE) at repo root and standardized
      `/* SPDX-License-Identifier: Apache-2.0 */` headers across
      `include/sage/*.h`.
- [x] **Extend `sage_boundary_check` ([tests/check_boundaries.cmake](../tests/check_boundaries.cmake))
      into a license manifest & reverse-dependency gate:**
      - Verifies every directory under `vendor/` is listed in
        [vendor/README.md](../vendor/README.md) with an allow-listed permissive
        license (`MIT`, `MIT-0`, `Apache-2.0`, `BSD-2-Clause`, `BSD-3-Clause`,
        `zlib`, public domain), has a non-copyleft license file, and fails CI on
        copyleft markers (`GPL`, `LGPL`, `AGPL`, `MPL`) inside `vendor/`,
        `include/`, or `src/`.
      - Fails CI if any core archive or public header references editor symbols
        (`sagelab_`, `mochibu_`, `ImGui::`) or private `vendor/` includes.
      - Preserves existing checks (`-fno-exceptions -fno-rtti`, no `SDL_`, no
        `<iostream>`, no `fopen` in `libsage_asset.a`) across all 27 core archives.
- [x] **Harden the public C99 header surface (`include/sage/`):**
      - Excludes demo/internal headers (`kumo_pong_spv.h`, `sage_pong_shaders.h`,
        `sage_bistro_format.h`) from the installed SDK header set (`SAGE_PUBLIC_HEADERS`).
      - Added `sage_headers_c99_test` and `sage_headers_cxx17_test` verifying
        every installed header parses cleanly as strict ISO C99 and C++17.
      - Added engine semver & ABI macros (`SAGE_VERSION_MAJOR/MINOR/PATCH`,
        `SAGE_SDK_ABI_VERSION`) plus runtime getters (`sage_version_string`,
        `sage_sdk_abi_version`, `sage_git_sha_string`, `sage_target_triple_string`)
        to [sage_build_info.h](../include/sage/sage_build_info.h).
- [x] **Add CMake `install()` rules, loadable runtime dylibs, `sage-sdk.json` manifest & `.zip` bundler ([CMakeLists.txt](../CMakeLists.txt)):**
      - Exports `SAGEConfig.cmake` / `SAGETargets.cmake` (`SAGE::*`) plus
        dynamically loadable `libsage_sdk.dylib` and `libsage_pack_shared.dylib`
        for zero-embed runtime `dlopen()` ingestion by SAGE-Lab.
      - Emits the versioned SDK layout + **`sage-sdk.json`** (semver, ABI, git
        SHA, target triple, physics backend, runtime dylib/CLI paths, toolchain
        metadata, capability flags, format magic/version table, and per-file
        SHA-256 content manifest) and packages `sage-sdk-<ver>-<triple>.zip` via
        the `sage_sdk_zip` target.
      - Added `sage_sdk_smoke_test` verifying zip extraction, strict JSON +
        SHA-256 integrity, zero-embed `dlopen()` consumer (`sdk_consumer_dlopen`),
        and out-of-tree CMake C++17 consumer (`tests/sdk_consumer_cmake/`).

**Exit:** Met — `sage_sdk_zip` produces a self-contained, hash-stamped
`sage-sdk-0.14.0-<triple>.zip` bundle with `sage-sdk.json` and `LICENSE`;
`sage_boundary_check`, `sage_headers_c99_test`, `sage_headers_cxx17_test`, and
`sage_sdk_smoke_test` (both zero-embed `dlopen()` and out-of-tree CMake) pass.

### S1 — `sage_gpu` Interop, Multi-Viewport Support & Authoring Budget  *(Complete — Unblocks E0 & E5)*

Enable an external desktop UI host (Dear ImGui docking + SDL3) to composite
2–4 live `SageRender3D` viewports, asset thumbnails, and material previews on
a single GPU device with zero CPU readback while leaving KUMO's 128 MiB path
untouched.

- [x] **Native Vulkan device & texture interop ([sage_gpu.h](../include/sage/sage_gpu.h),
      `src/sage_gpu_vk.c`):**
      - Exposes opaque C99 interop queries (`sage_gpu_vk_get_interop_info`,
        `sage_gpu_vk_get_texture_interop`, `sage_gpu_vk_get_sampler_interop`),
        explicit `sage_gpu_texture_transition_for_sampling()`, and
        `sage_gpu_cmd_invoke_native_pass_hook()` with zero `<vulkan/vulkan.h>`
        headers exposed.
- [x] **Expose `SageRender3D` offscreen output textures ([sage_render3d.h](../include/sage/sage_render3d.h),
      [src/sage_render3d.c](../src/sage_render3d.c)):**
      - `tex_out_rgba8` now carries `SAGE_GPU_TEXTURE_SAMPLED`, exposed via
        `sage_r3d_output_texture()`, `sage_r3d_hdr_texture()`, and
        `sage_r3d_output_sampler()`.
      - Added `sage_r3d_render_in_frame()`, `sage_r3d_set_output_target()`, and
        `sage_r3d_set_swapchain()` so multiple independent `SageRender3D`
        viewports + thumbnail previews render concurrently on one shared
        `SageGpuDevice` inside a single GPU frame.
- [x] **Multi-swapchain handle API (`sage_gpu_vk.c`, `sage_gpu_gl.c`, `sage_gpu_ink.c`):**
      - Added explicit `SageGpuSwapchain` handles (`sage_gpu_swapchain_create`,
        `sage_gpu_swapchain_resize_handle`, `sage_gpu_swapchain_destroy`,
        `sage_gpu_swapchain_get_size`) and `SageGpuRenderPassBegin::swapchain`.
- [x] **Separate deployment vs. authoring VRAM budgets & lift fixed pool caps:**
      - Added `SageGpuBudgetProfile` (`SAGE_BUDGET_KUMO_128M`,
        `SAGE_BUDGET_AUTHORING`, `SAGE_BUDGET_UNLIMITED`), non-fatal
        `warning_budget_bytes` / `warning_budget_exceeded` telemetry,
        configurable pool caps in `SageGpuDeviceConfig`, expanded
        `SageRender3D` limits (`1024` meshes / `2048` textures / `16384` debug
        lines), and `disable_mip_bias_downgrade` opt-out for authoring.
- [x] **External SDL3 window embedding ([sage_platform_sdl3.h](../include/sage/sage_platform_sdl3.h)):**
      - Added `external_window`, `external_gl_context`, `external_event_loop`
        in `SageSdl3Config`, plus `sage_platform_sdl3_attach_window()` and
        `sage_platform_sdl3_fill_gpu_hooks()`.

**Exit:** Met — `sage_gpu_interop_test` verifies 3 concurrent viewports on one
`SageGpuDevice` in a single frame, authoring VRAM profile + warning threshold
vs. strict KUMO cap, multi-swapchain handles, and Vulkan interop hooks.

### S2 — Incremental Build Library (`libsage_pack`) & Archive Enumeration  *(Complete — Unblocks E1)*

Turn the batch `sage_pack` CLI into an embeddable, dependency-tracked host
library that safely links alongside runtime `libsage_asset.a` (and loads via
`libsage_pack_shared.dylib`) inside the same process.

- [x] **Eliminate host vs. runtime duplicate-symbol collisions
      ([CMakeLists.txt](../CMakeLists.txt), [tools/sage_zstd_host.c](../tools/sage_zstd_host.c)):**
      - Split `sage_meshopt_enc` (disjoint from runtime `sage_meshopt_dec`),
        localized host Zstd symbols into `sage_zstd_host` (exporting only
        `sage_zstd_host_*`), and linked `libsage_pack` directly against
        `sage_asset` (removing duplicate `sage_crc32`, `qoa_host.c`, and
        `sage_scene_io.c`).
- [x] **Extract `libsage_pack` ([include/sage/sage_pack.h](../include/sage/sage_pack.h),
      [src/sage_pack_lib.cpp](../src/sage_pack_lib.cpp)):**
      - Reduced [tools/sage_pack.cpp](../tools/sage_pack.cpp) to a thin CLI
        wrapper over `libsage_pack` (strictly host-only; never in KUMO core
        archives).
      - Added persistent binary dependency & XXH64/mtime cache (`cache_dir`),
        shader `#include` & glTF external buffer/image URI tracking,
        parallel cooking (`worker_threads`), structured diagnostics &
        progress/cancellation callbacks, explicit `glslc_path`, broadened
        `stb_image` decoding (PNG/JPEG/TGA/BMP/HDR), and lightweight
        hash-guarded delta patch overlays (`sage_pack_build_delta_patch()`).
- [x] **`SAGEPAK2` entry & cold-trailer enumeration ([sage_asset.h](../include/sage/sage_asset.h)):**
      - Added `sage_asset_pack_count()`, `sage_asset_pack_info()`,
        `sage_asset_enumerate_entries()`, `sage_asset_entry_info()` (reading
        unhashed paths from cold debug string trailers via `SageVfs` with zero
        `fopen()` calls), `sage_asset_unmount_pack()`, and `sage_asset_reload()`.

**Exit:** Met — `sage_pack_lib_test` links both `libsage_asset` and
`libsage_pack` with zero duplicate symbols, enumerates all 38 `demo.sagepack`
entries with cold-trailer paths, verifies 3/4 incremental cache hits on a
single `.ini` edit, and live-reloads a delta `.sagepack` patch overlay.

### S3 — Persistent `SageGuid`, Scene Hierarchy & `SAGEBIN1` Scenes  *(Complete — Unblocks E2)*

Replace ephemeral handle-only identity with persistent GUIDs and deterministic,
self-describing scene serialization before M16–M20 accumulate large authored
scenes.

- [x] **Introduce 128-bit `SageGuid` ([sage_guid.h](../include/sage/sage_guid.h),
      pure C99 POD in the core `sage_ecs` archive):**
      - Added `SageGuid` (`uint64_t lo, hi;`, `SAGE_GUID_NULL`, explicitly
        seeded splitmix64 random stream, deterministic XXH64 name+seed
        constructor, canonical UUID parse/format, compare/hash). Seeded RNGs
        keep GUID generation deterministic and capability-safe (no ambient
        entropy on KUMO).
      - Added dense `SageGuid ↔ SageEntity` lookup in `sage_ecs`
        (`sage_ecs_entity_create_with_guid`, `sage_ecs_entity_guid`,
        `sage_ecs_entity_find_by_guid`); every entity auto-assigns a persistent
        GUID at creation, and destroy/recreate cycles resolve the same GUID to
        the new runtime handle (undo/redo, prefab overrides, reload).
      - Persistent asset GUIDs now live in a versioned `SAGEPAK2` cold trailer
        (`TRG2` magic + per-entry GUID table) written by `libsage_pack`;
        readers prefer stored GUIDs over the deterministic vpath fallback
        (legacy offset-only trailers still read), and
        `sage_asset_find_path_by_guid()` resolves scene/material links after
        asset moves or renames.
- [x] **Parent-child hierarchy & entity labels ([sage_ecs.h](../include/sage/sage_ecs.h)):**
      - Added a compact `SageHierarchy` component pool (`parent`, `first_child`,
        `next_sibling`) with cycle-checked `sage_ecs_set_parent()`, child-list
        repair on destroy (children reparent to the grandparent, sibling order
        preserved), and `sage_transform_mul()` /
        `sage_ecs_transform_world_get()` local → world propagation.
      - Added cold entity label/tag tables for outliners plus per-entity
        persistent asset GUID references (`SageAssetRef`, `SageSceneAssetKind`
        covering meshes, materials, textures, shaders, audio cues, colliders,
        scenes, scripts, sequences, lights, cameras).
- [x] **Wire `SageAllocator` into `sage_ecs` ([src/sage_ecs.c](../src/sage_ecs.c)):**
      - Added `sage_ecs_world_create_ex(const SageWorldConfig*, const SageAllocator*)`
        (keeping `sage_ecs_world_create` as a default-allocator wrapper); every
        world allocation — pools, GUID map, hierarchy, labels, systems — honors
        the allocator so play-in-editor worlds are arena-isolated and
        leak-checked. Allocator helpers moved to
        [src/sage_alloc.c](../src/sage_alloc.c) inside the core archive so
        `sage_ecs` stays link-self-contained below the platform HAL.
- [x] **Upgrade scene serialization from `SAGESCN1` to `SAGEBIN1`
      ([src/sage_scene_io.c](../src/sage_scene_io.c)):**
      - Scenes are now self-describing little-endian **`SAGEBIN1`** IFF
        containers (`SCNH` header, `SCHM` component layout descriptors, `DATA`
        fixed-stride rows, `STRS` label/tag pool, `CHKS` XXH64) sorted
        canonically by **`SageGuid`**, stripping runtime-only fields
        (`backend_handle`, child/sibling caches), covering hierarchy, labels,
        tags and asset GUID references, with byte-identical save → load → save
        round-trips (clock state included) and legacy `SAGESCN1` read
        compatibility. `SAGE_SCHEMA_FIELD_U64` describes GUID lo/hi pairs;
        S4's `META` chunk attaches to the same `SCHM` descriptors.
- [x] **Entity picking helper (ray option, implemented in `sage_ecs`):**
      - Added `sage_ecs_pick_ray()`: analytic ray-vs-entity picking against
        `SagePhysicsBody` colliders (box / sphere / capsule, dimensions-AABB
        fallback for other shapes), hierarchy-aware world pose, trigger
        filtering, returning `SageGuid`/`SageEntity` + hit distance, point and
        normal. The optional offscreen `R32_UINT` ID pass (the milestone's
        alternative) remains future authoring-budget work.

**Exit:** Met — headless `sage_scene_test` creates, reparents, deletes, and
recreates entities by `SageGuid`, verifies byte-identical `SAGEBIN1`
round-trips (hierarchy, labels, tags, asset refs, clock state), reads legacy
`SAGESCN1` snapshots, picks entities by ray, resolves stored `SAGEPAK2` asset
GUIDs, and confirms 0 leaked bytes via a tracking `SageAllocator` across 40
world create/destroy cycles. Full suite: 35/35 CTests pass, including
`sage_boundary_check` and `sage_sdk_smoke_test`.

### S4 — Editor-Reflective `SAGEBIN1` Schemas (`SCHM` + `META`)  *(Complete — Unblocks E3)*

Give `SAGEBIN1` one source of truth driving property panels, validation, and
documentation without bloating shipping KUMO runtime archives.

- [x] **Extend `SageSchemaFieldType` & add mutable write/serialize API
      ([sage_asset.h](../include/sage/sage_asset.h)):**
      - Expanded beyond `{U32, I32, F32, STR, U64}` to cover `BOOL`, `I64`,
        `F64`, `VEC2`, `VEC3`, `VEC4`, `QUAT`, `COLOR_RGB`, `COLOR_RGBA`,
        `ENUM_U32`, `FLAGS_U32`, `GUID`, and `ASSET_REF`, with
        `sage_schema_field_size()` wire sizes and typed reads
        (`sage_schema_read_bool/u64/i64/f64/f32n/guid`, size-aware
        `sage_schema_field_ptr`).
      - Added the mutable editor ([src/sage_schema_editor.c](../src/sage_schema_editor.c)):
        `sage_schema_editor_open/write_*/finish` patches DATA in place, appends
        STRS on string writes, rejects writes violating META constraints, and
        re-emits blobs preserving original chunk order (unknown chunks
        included) — an unedited finish reproduces the input bytes exactly.
        `sage_schema_builtin_serialize()` is the schema serializer helper.
- [x] **Add optional, strippable `META` IFF chunk to `SAGEBIN1`:**
      - `SCHM`/`DATA` stay compact and backwards-compatible; the optional
        **`META`** chunk (indexing `STRS`, parallel 1:1 with `SCHM`) stores
        per-struct/per-field unhashed `name`/`display_name` offsets, `min`,
        `max`, `step`, `default_value`, `enum_choices` (label/value table for
        enums & bitflag masks), `units`, `tooltip`, `category`, and hint flags
        (`READONLY`, `HIDDEN`, `SLIDER`, `COLOR_SRGB`/`LINEAR`/`HDR`,
        `ANGLE_RAD_AS_DEG`, `ASSET_TYPE_FILTER`).
      - Strippable via `sage_schema_strip_meta()` and `sage_pack --strip-meta`
        (`SagePackConfig::strip_meta`); stripping runs after the cooked-blob
        cache so one cache serves both authoring and shipping builds.
- [x] **Schema validation & built-in engine reflection descriptors:**
      - Added `sage_schema_validate()` (layout signatures, field bounds, string
        offsets, numeric ranges, enum membership, flag-mask subsets, BOOL
        domains) plus `sage_schema_validate_value()` for candidate values;
        lifted `SAGE_ASSET_MAX_SCHEMA_STRUCTS` 32 → 256 (parser is dynamic).
      - Registered built-in descriptors with full META for `SageTransform`,
        `SagePhysicsBody`, `SageAudioTrigger`, `SageCamera3D`, `SageSunLight3D`,
        `SagePointLight3D`, `SagePostConfig3D`, `SageMaterialDesc`,
        `SageSkyConfig` (timecycle) and `SageRadioStation`
        ([src/sage_schema_reflect.c](../src/sage_schema_reflect.c));
        `sage_schema_builtin_count/name/serialize` expose them as complete
        SAGEBIN1 blobs. (`SageMaterialDesc::name` is an inline `char[64]`, not
        a schema value type, and is intentionally unreflected.)
      - Taught `libsage_pack`'s INI compiler reflection annotations: `@range`,
        `@step`, `@enum`, `@flags`, `@units`, `@tooltip`, `@category`,
        `@display`, `@color`, `@readonly`, `@hidden`, `@slider`, `@angle-deg`,
        `@asset-type`; every compiled schema now emits unhashed names + META.

**Exit:** Met — headless `sage_schema_test` verifies all 10 built-in schemas
expose unhashed names + META UI hints, `sage_schema_validate()` rejects
out-of-range floats, invalid enums, stray flag bits, out-of-bounds vector
components and tampered layout signatures, edited blobs round-trip through
write → serialize → load byte-identically (stable fixed point, STRS creation,
unknown-chunk preservation), and META strips cleanly (idempotent, smaller,
still parses/validates). `sage_pack_lib_test` verifies annotated INI → META
hints end-to-end through pack cook → mount → load and `--strip-meta` shrinking
the shipped payload with shared-cache reuse. Full suite: 36/36 CTests pass
including `sage_boundary_check` and `sage_sdk_smoke_test`; KUMO cross-build
clean.

### S5 — Play-in-Editor Lifecycle & Deterministic Timeline Scrubbing  *(Complete — Unblocks E4)*

Close the gap between SAGE's existing input-stream determinism tests and full
in-process play/pause/step/rewind inside an editor host.

- [x] **Unified deterministic tick snapshot & rollback API:**
      - Added save/restore snapshot hooks across `SageWorld`
        (`sage_ecs_world_snapshot/restore`: slots, generations, free list,
        GUIDs + auto-GUID stream, all component pools incl. interpolation
        shadows, hierarchy, labels/tags/refs, full clock),
        `SagePhysicsWorld` (`sage_phys_snapshot/restore`), `SageScriptVm`
        (`sage_script_snapshot/restore`: globals + fiber stacks / wait timers),
        `SageSeq` playheads (`sage_seq_snapshot/restore`), and `SageSky`
        simulation clock (`sage_sky_snapshot/restore`).
      - Jolt snapshots use `PhysicsSystem::SaveState/RestoreState` (full body,
        constraint and contact-cache state). Bullet3 snapshots capture the
        basis-matrix transforms (not the lossy re-derived quaternion),
        velocities, activation/deactivation state, the solver row-ordering LCG
        seed, and the warm-started contact manifolds + broadphase pair order;
        restore rebuilds algorithm-owned manifolds and re-asserts body state
        for bit-exact continuation.
      - Added the pure-C99 `SageReplayLog` ring buffer
        ([sage_replay.h](../include/sage/sage_replay.h),
        [src/sage_replay.c](../src/sage_replay.c), new `sage_replay` core
        library) pairing periodic keyframe snapshots (every *N* ticks) with
        per-tick `SageInput` records; scrubbing to tick *T* restores the
        nearest retained keyframe ≤ *T* and deterministically re-steps to *T*.
        A `SageSimState` bundle wires all five subsystems into ready-made ops.
      - Fixed a VM determinism bug surfaced by snapshots: `SageScriptValue`
        constructors now zero padding + unused string bytes so identical
        logical values have identical byte representations.
- [x] **Decouple simulation ticking from rendering (`sage_app` / `sage_platform.h`):**
      - Added `sage_app_set_paused/is_paused/single_step`: while paused,
        `sage_app_step()` keeps polling input and rendering/presenting (live
        camera orbits, gizmos, inspector edits) but does not advance
        `simulation_tick`; single-step drives exactly one fixed tick.
      - Added audio mute helpers `sage_audio_set_muted/is_muted` (silence output
        while transport/state keep advancing).
- [x] **Complete live hot-reload hooks for authoring:**
      - Added `sage_asset_set_reload_callback()` firing when
        `sage_asset_reload_generation()` increments (via
        `sage_asset_check_hot_reload` or `sage_asset_reload`), pairing with
        `sage_script_hot_reload()`.
      - `SAGEMTL1` material upserts preserve IDs (`sage_material_lib_upsert`
        updates in place); `sage_r3d_texture_update_rgba8()` re-uploads
        `SAGETEX1` pixels in place preserving the texture handle (dimension
        changes recreate the GPU resource in the same slot); the bound material
        lib GPU table re-syncs per frame. Added `sage_radio_reload_schema()`
        rebuilding stations in place (preserving the tuned station index);
        `SAGEBIN1` timecycle re-applies via existing `sage_sky_load_schema()`.

**Exit:** Met — headless `sage_replay_test` runs 300 ticks of physics + script +
sequencer, rewinds to tick 120 via `SageReplayLog`, inspects bit-identical
entity state (and a single re-step matches tick 121 exactly), resumes to tick
300, and matches the original tick-300 snapshot byte-for-byte on **both Jolt
and Bullet3**. Also covers per-subsystem snapshot hooks, app play/pause/
single-step, audio mute, and the hot-reload chain (ID-preserving material
upsert, texture update, reload callback). Jolt suite 37/37; Bullet suite 36/36
(the sole Bullet `sage_m19_test` failure is pre-existing and reproduces on the
pristine pre-S5 adapter — M19 was qualified on Jolt). KUMO cross-build clean.

### S6 — `SageConsoleOps` Platform Vtable & Standalone Player Target  *(Complete — Unblocks E6)*

Publish the open socket so licensed studios or porting houses can attach
NDA-gated console backends out-of-tree without forking SAGE or SAGE-Lab.

- [x] **Formalize `SageConsoleOps` / `SagePlatformLayer`
      ([sage_platform_console.h](../include/sage/sage_platform_console.h)):**
      - Extended the `SagePlatformOps` / KUMO-adapter pattern with a versioned,
        zero-NDA C99 vtable (`abi_version`, `struct_size`, nullable sub-tables)
        compiled into `sage_platform`:
        - **Lifecycle & certification:** suspend/resume, constrained/focus mode,
          thermal state, memory-pressure callback, diagnostic sink.
        - **Save data & accounts:** slot/user-scoped mount/read/write/commit +
          quota query (opaque container-relative names, no ambient POSIX paths).
        - **Input extras:** player-slot assignment, disconnect notifications,
          haptics/rumble, motion/gyro capability hooks.
        - **Achievements / stats & presence:** opaque ID unlock/progress hooks.
        - **Audio/video capabilities:** HDR output metadata, docked/handheld
          resolution-change events.
        - **Networking transport seam:** null-defaulted placeholder table
          reserved for future multiplayer without breaking ABI.
      - Added null-safe dispatch helpers (absent seams return the new
        `SAGE_ERR_UNSUPPORTED`), a built-in no-op desktop stub
        (`sage_console_ops_stub()`), and `sage_console_ops_validate()` (accepts a
        larger forward-compatible struct, rejects ABI/size mismatch).
        `sage_console_ops_test` verifies versioned registration, lifecycle and
        save-data dispatch against the stub plus a recording mock — **zero**
        proprietary SDK code in-tree.
- [x] **Ship a permissive standalone player (`sage_player`) in `sage-sdk/`:**
      - Added the platform-agnostic, KUMO-safe boot seam
        ([sage_player.h](../include/sage/sage_player.h),
        [src/sage_player_main.c](../src/sage_player_main.c) →
        `libsage_player_main.a`) plus the desktop `sage_player` CLI
        ([tools/sage_player.cpp](../tools/sage_player.cpp), SDL3 or `--headless`
        golden mode). It mounts a `.sagepack`, loads an entry `SAGEBIN1` scene
        into ECS + physics, launches startup user scripts read through the
        SageVfs-backed asset manager, and renders via the built-in Ink renderer
        — zero editor code. Packaged as `sage-sdk/bin/sage_player` +
        `libsage_player_main.a`; `sage_boundary_check` now also scans the player
        source for SDL/fopen/editor leaks.
- [x] **Register `SAGEVDB1` when M20 lands** *(complete)*:
      - `sage-sdk.json` now exposes `has_vdb1: true` and adds `"SAGEVDB1": 1` to
        `formats`, so Lab E5 volume previews are capability-gated and never
        block E0–E4.

**Exit:** Met — `sage_console_ops_test` validates versioned registration,
lifecycle, and save-data dispatch against the reference stub and a recording
mock; `sage_player_test` boots a packed `SAGEBIN1` scene, launches a startup
script, and renders a deterministic golden frame (identical CRC32 across runs);
`sage_boundary_check` passes including the player source/archive. Jolt suite
39/39, Bullet suite 38/38 (pre-existing Bullet `sage_m19_test` gap excluded),
KUMO cross-build clean, and the SDK zip ships `bin/sage_player` +
`libsage_player_main.a`.

### S7 — Host-Only Authoring Kernel Library (`libsage_author`)  *(Complete — Unblocks E7–E9)*

The compute half of in-editor sculpting, painting and vector authoring. SAGE-Lab
(MPL-2.0) owns all interaction — modes, brush UI, pen and tablet input, stroke
smoothing, layer panels and the undo journal. The kernels that turn a
stroke into data, and data into SAGE runtime formats, live here under Apache-2.0.
That way they ship versioned in the SDK zip, offline CLI tools can use them, and
console partners' internal tooling can use them under NDA without touching MPL
code.

- [x] **Library boundary:**
      - Added the host-scope `sage_author` target (desktop hosts only, never
        KUMO runtime — confirmed absent from the cross-build), shipped as
        `libsage_author_shared.dylib` + `libsage_author.a` in `sage-sdk/` with
        `has_author: true`, `author_abi_version: 1` and `author_dylib` in
        `sage-sdk.json`.
      - Versioned C99 ABI ([sage_author.h](../include/sage/sage_author.h):
        `SageAuthorInfo` `abi_version`/`struct_size`, opaque handles); no SDL,
        Vulkan or C++ types in the header.
      - `sage_boundary_check` now fails if any runtime archive **or the
        `sage_player` binary** references `sage_author_` symbols.
- [x] **Authoring source formats (edited assets are sources, not runtime outputs):**
      - Added `SageAuthorMesh` (dense positions/normals/UVs + vertex-vertex and
        vertex-triangle adjacency + per-vertex mask) and `SageAuthorCanvas`
        (sparse 256² tiles allocated on touch, layers with blend mode +
        opacity, float channels). `SAGEAMS1` source serialize/deserialize.
      - Added raw-data seams `sage_pack_add_mesh_raw` / `sage_pack_add_texture_raw`
        / `sage_pack_add_scene`; the shared meshopt + mip/ASTC/BC7 cook paths
        were refactored so LOD generation and compression stay in `sage_pack`.
- [x] **Sculpt kernels:** dynamic BVH sharing the 32-byte `sage_rt` node layout
      (128-tri leaves, 3-way quickselect build, dirty-leaf refit propagating to
      ancestors). Draw/grab/inflate/crease/smooth/pinch brushes with mask-aware
      falloff, X-plane symmetry, `sage_jobs` parallelism and localized normal
      recalculation via vertex-triangle adjacency.
- [x] **Paint kernels:** tile allocation on touch, soft radial brush stamping,
      layer compositing (normal/multiply/screen/overlay/add + opacity) on
      `sage_jobs`, flattening to RGBA and per-channel export (albedo,
      roughness, metallic, height, normal).
- [x] **Vector kernels:** quadratic/cubic Bézier paths in flat arrays, adaptive
      flattening, even-odd boolean (union/subtract/intersect) via coverage +
      contour tracing, ear-clipping fill and stroke tessellation.
- [x] **Bake kernels:** high-to-low object-space normal projection and
      per-vertex AO hemisphere sampling through the dynamic BVH on `sage_jobs`.
- [x] **Editor pick pass in `sage_render3d`:** opt-in CPU triangle-ID +
      barycentric pick (`sage_r3d_pick_register_mesh` / `sage_r3d_pick_ray`)
      for 3D projection painting. Registration returns `SAGE_ERR_UNSUPPORTED`
      unless the GPU budget is `SAGE_BUDGET_AUTHORING` / `UNLIMITED`, so it is
      inert in runtime profiles.
- [x] **Undo contract:** sculpt returns a compact `SageAuthorMeshDelta` (sparse
      `(vertex_id, old_position)` runs) replayable via
      `sage_author_mesh_apply_delta`; the library keeps no history of its own.

**Exit:** Met — `sage_author_test` takes a grab stroke on a ~1M-triangle mesh
with only dirty leaves refit; the median stroke update is **0.026 ms** (60 Hz
budget 16.67 ms). A paint stroke on an 8K canvas allocates only the touched
tiles (≤4). `sage_author_roundtrip_test` sculpt+paints a prop, exports raw
source, cooks it through `libsage_pack` into `SAGEPAK2`, reloads the packed
`SAGEMSH2`/`SAGETEX1` with matching data, and renders it in `sage_player`
(golden CRC32). `sage_boundary_check` proves no runtime archive or the player
references `sage_author`. Jolt suite 41/41, Bullet suite 40/40 (pre-existing
Bullet `sage_m19_test` gap excluded), KUMO cross-build clean with
`libsage_author` correctly absent.

> **Relation to the 2026-12 "Unified Graphics & Authoring Architecture"
> proposal** (`resources/SAGE Graphics & SAGE·Lab Authoring Proposal.pdf`):
> S7 adopts its sculpt, paint and vector kernels and its rule against runtime
> regressions, with these corrections.
>
> - Real-time rendering is `sage_gpu` + `sage_render3d` + `sage_sky` +
>   `sage_rt`, not Eshi or libsumi. Eshi backs `sage_renderer` and the Ink
>   fallback; libsumi is math.
> - The proposed "Graphics Core" already exists as `sage_gpu` (S1 interop,
>   budgets and multi-swapchain), `sage_jobs` and `sage_platform`.
> - Pen and tablet input belongs to SAGE-Lab, not the engine.
> - Editing works on source formats, not `SAGEMSH2` / `SAGETEX1`.
> - 3D painting uses the pick pass above, not a G-buffer.
> - SAGE-Lab loads `libsage_author` from the SDK zip at runtime; it never
>   links it at compile time.

---

## Shared demo harness & raylib-derived helpers (examples only)

**Status: in progress, 2026-12-10.** This section implements the SAGE-example
part of *SAGE & Waka Architecture Proposal: Scripting, Authoring, and Engine
Integration* (§3 and Phase 2). The rest of that proposal covers scripting and
authoring in Waka and other projects and is not tracked here. Everything below
lives in `examples/` and `vendor/raylib/`. None of it is part of the SDK,
installed, or linked into core archives.

**Decisions (from the proposal):**

- Raylib's single-header helpers are vendored **unmodified**. Their
  standalone and inline switches are set by the SAGE-owned wrappers:
  - `rcamera.h` and `raymath.h` v2.1 from raylib `6.5-dev` `src/`;
  - `reasings.h`, raylib's renamed `easings.h`;
  - raygui `5.1-dev` `raygui.h`.
  - License: zlib, plus BSD-3-Clause for the Robert Penner equations in
    `reasings.h`, recorded in `vendor/README.md`.
- `rlgl.h` / `rcore.c` are **excluded**. Rendering stays on `sage_render3d`
  and `sage_ui`. The unused prebuilt `vendor/raylib/libraylib.a` (it bundles
  rcore/rlgl) was removed.
- raygui is only for lightweight milestone demos and KUMO/Ink diagnostics. It
  is not the product UI: react-lua remains the authored UI path.

**Done:**

- [x] **Layout:** everything that uses the harness lives in `examples/raylib/`.
  The harness is in `examples/raylib/common/`, the migrated demos sit beside it,
  and `examples/raylib/README.md` indexes them. The raylib headers stay in
  `vendor/raylib/`. A demo moves into this folder when it adopts the harness.
- [x] **`examples/raylib/common/sage_demo.h` harness**, built as the
  `sage_demo_harness` static library, with five parts:
  - `sage_demo_camera`: a SAGE-owned facade over rcamera. One-line ORBITAL,
    FREE and FIRST_PERSON modes:
    - goal poses come from `CameraYaw`/`CameraPitch`/`CameraMove*`;
    - the rendered pose chases the goal with half-life exponential damping.
      Orbital damping swings on the sphere, so it never cuts through the
      subject;
    - there is an elevation clamp and a multiplicative wheel zoom;
    - mode cycling (C), a reset key, and eased mode/reset transitions;
    - GUI pointer capture.
  - `sage_demo_easing`: normalised reasings curves plus a frame-rate
    independent damping factor.
  - `sage_demo_gui`: a raygui standalone backend that draws through new
    `sage_ui` immediate quads, so raygui renders on Vulkan, GL and the CPU Ink
    rasterizer in the HUD's single draw call.
  - `sage_demo_hud`: the standard status strip (title, FPS/ms, camera mode,
    hint) plus a back-out/cubic-in eased camera-mode toast.
  - `sage_demo_kit`: mounts `demo_kit.sagepack` and loads fitted meshes
    (recentred and scaled to a common half-extent).
- [x] **Engine seams the harness needed**, all additive:
  - `SageInput.mouse_wheel`, `sage_input_feed_mouse_wheel` and SDL3
    `SDL_EVENT_MOUSE_WHEEL`;
  - `sage_ui` immediate drawing: `sage_ui_draw_rect`, `_rect_gradient`
    (per-corner colours, also in the Ink rasterizer), `_draw_text`,
    `sage_ui_text_width`/`_height` and `sage_ui_set_scissor`;
  - `sage_ui_get_stats` now reports the live batch.
- [x] **`demo_kit.sagepack`** (`sage_demo_kit_pack` target) with
  `meshes/suzanne` (Blender Suzanne, CC0), `meshes/spot` and `textures/spot`
  (Keenan Crane's Spot, public domain).
- [x] **`sage_material_demo` migrated** as the reference user:
  - the procedural "sculpted bust" stand-in is replaced by the real Suzanne
    from the kit;
  - the bespoke yaw/pitch camera is replaced by the damped rig (orbital and
    free, drag and wheel);
  - it gains raygui live-material sliders and the shared HUD strip;
  - `--screenshot=<file.ppm>` writes a frame for visual checks.
- [x] **Orbit demos migrated** (`sage_fluid_demo`, `sage_explosion_demo`,
  `sage_mesh_phys_demo`, `sage_sky_demo`):
  - each one's bespoke yaw/pitch/distance math is replaced by the shared rig,
    starting from the same framing and limits;
  - WASD/arrows orbit and Q/E zoom (the existing key scheme, now part of the
    rig's orbital mode), plus drag, wheel and C mode cycling;
  - each gains the shared HUD strip. `sky_demo` previously had no HUD.
  - **Fix:** fluid, explosion and mesh_phys never called `sage_ui_update`, so
    their `sage_ui` panels were created but never drawn. They now rebuild the
    batch every frame.
  - The explosion headless bench keeps its 0.0035 rad/frame spin through the
    rig's auto-orbit.
- [x] **`sage_demo_harness_test`** (headless): easing endpoints and
  monotonicity, the damping half-life, the orbital distance invariant and
  no-cut chase, the zoom and elevation clamps, pointer capture, FREE and
  FIRST_PERSON movement, mode masks, the reset blend, gradient/scissor/text
  raster, and a raygui button click plus slider drag on the Ink raster.

**Open:**

- [ ] Migrate the remaining 13 demos (`arena3d`, `audio`, `bistro`, `city`,
  `cube_lines`, `mission`, `openworld`, `ragdoll`, `rainforest`, `rt`,
  `sandbox`, `sdl3`, `vehicle`):
  - none of them is a plain orbit viewer;
  - chase, fly-through and gameplay cameras keep their own rigs and adopt only
    the HUD strip and easing;
  - the rest have no 3D camera to migrate.

  Exit: no demo carries its own orbit math (met for the orbit-style demos).
- [ ] Add a CC0 **shader ball** to the demo kit. None is available locally;
  candidates need a verified CC0 source before downloading. Exit: material
  demo hero toggle uses it instead of the procedural torus.
- [ ] Expose the easing vocabulary to `sage_seq` keyframe interpolation, so
  cinematic curves and HUD/camera curves share one definition.
- [ ] Text input for raygui text-entry widgets: `SageInput` has no text and
  character events, so `GetCharPressed` returns 0.
- [ ] Ink 3D path: `sage_material_demo --backend=ink` shows the hero as a
  large shaded sphere (seen before and after this work). Check whether this
  is the Ink tier's intended stand-in or a fallback bug.
- [x] Restored the `resources/examples/raylib` submodule URL during M35 CI
  integration. The pinned `914034f1880b` commit is verified in the official
  `raysan5/raylib` repository; fresh submodule checkout succeeds. The vendored
  headers remain independent of this examples-only submodule.
- [ ] Phase 2 exit: unified damped camera modes and HUD across the existing
  demos, the bust replaced by CC0 Suzanne (done), and `sage_boundary_check`
  passing (passes).

---

## Cross-cutting tracks (every milestone)

- **Portability gate:** `-fno-exceptions -fno-rtti`, no unguarded OS/libc++ headers,
  and `SageAllocator` / `SageVfs` compliance checked in CI.
- **Testing:** CTest unit suites per subsystem, deterministic Ink golden-image
  diffs against Vulkan/GLES, and physics replay hashes.
- **Licensing hygiene & one-way SDK boundary:** every vendored library recorded
  in [vendor/README.md](../vendor/README.md) with upstream commit and permissive
  license; `sage_boundary_check` blocks copyleft files and reverse dependencies
  from external editors (`SAGE-Lab → SAGE SDK` only).

## Scope boundaries

- Online multiplayer is now planned in **M38–M39/M58**, not implemented by the
  null-defaulted networking seam in `SageConsoleOps`.
- Proprietary console SDKs or closed-source middleware **in-tree** (SAGE exposes
  only the open `SageConsoleOps` interface; NDA-gated platform layers live
  out-of-tree).
