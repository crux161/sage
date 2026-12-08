# SAGE Milestone Plan — Toward RAGE-Class Feature Parity

> Source of truth for direction: [SEED.pdf](../resources/internal/SEED.pdf)
> (v0.1, "Totally Not RAGE"). This document extends SEED's four phases into a
> milestone track targeting rough feature parity with Rockstar's RAGE — an
> open-world, physics-driven, simulation-heavy engine — while keeping SEED's
> principles intact and preparing for an eventual port to **KUMO** (a
> capability-based `#![no_std]` Rust microkernel OS using `relibc` + NIMBUS SDK
> on **Rockchip RK3588 / Orange Pi 5 Plus** with **Arm Mali-G610**).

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
| AI, Navigation & Population (`sage_ai`) | **Next (M10)** |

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
  - Startup-baked tileable 32³ Perlin-Worley 3D noise atlas (`256×256` RGBA8,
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
- **M20:** Three-tier fluid & volumetric simulation (`sage_fluid`): Tier 1 SPlisHSPlasH (MIT) / spatial-hash PBF-SPH (inspired by The Fluid Toy, MIT), Tier 2 NVIDIA PhysX Flow (`NvFlow`, BSD-3-Clause) Vulkan gameplay fire/smoke, and Tier 3 cinematic VDB playback (`SAGEVDB1` open core + optional `ZibraVDB` plugin).

---

### M21–M25 — Cinematic & Scalable Rendering

**Goal:** cut-scenes with cinematic polish and gameplay that looks good while
staying fast. Both come from one renderer that scales features down rather
than forking. `sage_render3d` already has the M16 PBR uber-shader, the M17 SSS
tiers, `SAGEIBL1` IBL, bloom / exposure / ACES·AgX / LUT post, GTAO, SSR,
`sage_sky` fog and CSM. It lacks a temporal pipeline, cinematic camera
effects, indirect lighting beyond IBL, authored decals, and one switch that
scales everything together. Each milestone below adds a tier per feature and
plugs it into the M21 profile; nothing is mandatory on KUMO.

| Milestone | Scope | Why it matters |
| --- | --- | --- |
| **M21** | Render quality profiles & dynamic resolution | The single scale-down mechanism; lets a cut-scene switch to cinematic quality |
| **M22** | Motion vectors, TAA & temporal upscaling | Largest win for both speed (render below output res on Mali) and polish; feeds M23 and RT denoising |
| **M23** | Physical camera, depth of field, motion blur & offline shot export | Cinematic look for `sage_seq` cut-scenes |
| **M24** | Baked probe GI & local reflection probes (+ desktop dynamic tier) | Interiors stop looking flat under IBL-only lighting |
| **M25** | Projected PBR decals | Authored surface detail without extra geometry or a G-buffer |

Later candidates (not scheduled): hair and cloth shading models, volumetric
local lights, and virtualized geometry beyond M9 LOD/HLOD.

#### M21 — Render Quality Profiles & Dynamic Resolution

- [ ] **`SageR3dQualityProfile` ([sage_render3d.h](../include/sage/sage_render3d.h)):**
      one versioned struct selecting every per-feature tier — shadow cascades,
      resolution and PCF taps; GTAO and SSR on/off and resolution; SSS tier
      (folds in today's `SageSssTier`); transmission resolution; bloom; cloud
      resolution; `sage_rt` tier (off / hybrid / full); and the M22–M25 tiers
      as they land.
- [ ] **Presets:** `KUMO_G610` (gameplay, 128 MiB), `DESKTOP`, `CINEMATIC`
      (cut-scenes), `AUTHORING` (SAGE-Lab previews, `SAGE_BUDGET_AUTHORING`).
- [ ] **Hitch-free switching:** every pipeline variant a profile can select is
      prebuilt into the `VkPipelineCache` at load; the switch happens at a frame
      boundary and reallocates transient targets inside the active budget.
- [ ] **`sage_seq` profile cue track:** a cut-scene requests `CINEMATIC` on entry
      and restores the gameplay profile on exit.
- [ ] **Dynamic resolution:** optional internal-resolution controller driven
      by `sage_profile` GPU frame time, bounded per profile. It reaches full
      quality once M22 upscaling lands.

**Exit:** Bistro flythrough renders under every preset; `KUMO_G610` stays
inside the 128 MiB budget on Vulkan and Ink; switching profiles in the middle
of a `sage_seq` shot produces no frame longer than 2× the median frame time.

#### M22 — Temporal Foundation: Motion Vectors, TAA & Temporal Upscaling

- [ ] **Motion vectors:** camera motion reconstructed from depth for static
      geometry (no extra writeback — the Mali tier). Per-object vectors for
      moving and skinned meshes come from the ECS shadow-transform pool's
      previous transforms and the previous frame's skinning palette, written as
      an `RG16F` target only when the profile enables it.
- [ ] **TAA:** Halton sub-pixel jitter, YCoCg variance clipping, depth and
      motion disocclusion rejection, and a sharpening pass folded into the
      existing combined HDR post pass.
- [ ] **Temporal upscaling:** render at 50–77 % internal resolution and
      reconstruct to output. Evaluate AMD FidelityFX FSR 2 (MIT) against an
      in-house TAAU, and keep whichever passes the Mali budget; both fit
      guiding constraint 2.
- [ ] **Shared history:** reuse the TAA history and motion buffers as SVGF
      (`sage_denoise`) reprojection inputs for hybrid RT effects.
- [ ] **Ink reference path** for deterministic golden-image tests.

**Exit:** a static Bistro camera path at 67 % internal resolution with
upscaling reaches ≥ 30 dB against a 16× supersampled native-resolution
reference; a moving-vehicle test scene stays below the test's
ghosting-error threshold; and the `KUMO_G610` profile runs at lower GPU
time than native-resolution rendering without TAA.

#### M23 — Physical Camera, Cinematic Post & Offline Shot Export

- [ ] **Physical camera in `SageCamera3D`:** focal length, sensor size,
      f-stop, focus distance, shutter angle and per-shot exposure, all keyable
      on `sage_seq` camera tracks (rack focus, dolly zoom).
- [ ] **Depth of field:** gather-based bokeh with near/far separation; off in
      `KUMO_G610` gameplay, half resolution in `DESKTOP`, full in `CINEMATIC`.
- [ ] **Per-object motion blur** from M22 vectors (tile-max / neighbor-max
      reconstruction).
- [ ] **Lens & framing:** vignette, chromatic aberration, film grain and
      letterbox, folded into the combined post pass to avoid extra passes on
      tile-based GPUs.
- [ ] **Offline shot export:** `sage_seq` plays a shot deterministically and
      writes frames. Optional N-subframe accumulation gives reference motion
      blur and DoF; an optional `sage_rt` path-traced output serves trailers.

**Exit:** a scripted Bistro cut-scene with rack focus and a moving vehicle
plays in real time under `CINEMATIC`; the same shot exported with 64-subframe
accumulation is the reference, and the real-time frames reach ≥ 28 dB against
it.

#### M24 — Indirect Lighting: Baked Probe GI & Reflection Probes

- [ ] **Irradiance probe volumes** baked offline in `sage_pack` with the
      `sage_rt` CPU / Vulkan Compute tiers (reusing the M18 BSDF table), stored
      as a new `SAGEPRB1` asset with per-probe validity plus octahedral depth
      to stop light leaking through walls.
- [ ] **Time of day:** store sky visibility and the sun-bounce term separately
      per probe, so `sage_sky`'s current sky and sun relight the bake at
      runtime instead of baking a fixed time.
- [ ] **Streaming:** probe bricks travel with `sage_stream` cells and MLO
      interiors.
- [ ] **Local reflection probes:** parallax-corrected box cubemaps prefiltered
      like `SAGEIBL1`, blended with SSR and IBL as fallbacks.
- [ ] **Dynamic tier (desktop / Immortalis-G720 / Metal 3):** a DDGI-style probe
      update that traces a bounded number of probes per frame through
      `sage_rt_hw`; off in `KUMO_G610`.

**Exit:** the Bistro interior at day and at night reaches ≥ 30 dB against a
`sage_rt` path-traced reference of indirect light; a wall-adjacent probe test
shows no light leaking through walls; and the baked tier adds no ray tracing at runtime.

#### M25 — Projected PBR Decals

- [ ] **Clustered decals:** box-projected decals evaluated inside the
      Forward+ pass from per-cluster decal lists (reusing the light clusters),
      sampling a `SAGETEX1` atlas of albedo / normal / ORM with angle fade,
      priority sorting and a layer mask (e.g. never on characters). No G-buffer
      and no extra pass on Mali.
- [ ] **Migrate `sage_vfx` decals:** skid, impact and puddle decals move from
      flat `unit_box` quads to this path.
- [ ] **Authored decals:** a `SAGEMTL1` decal flag so decals can be authored
      as materials (SAGE-Lab E5).

**Exit:** 512 decals in Bistro render with no added render pass; the
measured cost is recorded under each M21 profile; and `sage_vfx` decals
conform to surface curvature.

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
| **S3** | Persistent `SageGuid`, entity hierarchy, `SageAllocator` ECS & `SAGEBIN1` scenes | **E2** (viewport, gizmos, undo) | Before large scenes / **M16** | Required for E2 |
| **S4** | Editor-reflective `SAGEBIN1` schemas (`SCHM` + strippable `META` chunk + writer) | **E3** (reflective inspector) | Before **M17** | Required for E3 |
| **S5** | PIE sim/render split, unified tick snapshots/replay scrubbing & live asset reload | **E4** (PIE + timeline) | Alongside **M17–M18** | Required for E4 |
| **S6** | `SageConsoleOps` platform vtable & permissive standalone `sage_player` template | **E6** (export + console plugins) | Before E6 (M20 adds `SAGEVDB1`) | Required for E6 |
| **S7** | Host-only authoring kernel library (`libsage_author`): sculpt, paint, vector & bake kernels, authoring source formats, editor pick pass | **E7–E9** (sculpt, paint, vector) | After **S3**; before E7 | Required for E7–E9 |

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

### S3 — Persistent `SageGuid`, Scene Hierarchy & `SAGEBIN1` Scenes  *(Unblocks E2; land before large scenes)*

Replace ephemeral handle-only identity with persistent GUIDs and deterministic,
self-describing scene serialization before M16–M20 accumulate large authored
scenes.

- [ ] **Introduce 128-bit `SageGuid` (`include/sage/sage_guid.h`, pure C99 POD):**
      - `SageEntity` (`uint32_t`, 20-bit index + 12-bit generation) and
        `SageAssetHandle` (`uint64_t`) are runtime-scoped. Add `SageGuid`
        (`uint64_t lo, hi;`, `SAGE_GUID_NULL`, random & deterministic
        name+seed constructors, canonical UUID string parse/format, compare/hash).
      - Add dense `SageGuid ↔ SageEntity` lookup in `sage_ecs`
        (`sage_ecs_entity_create_with_guid`, `sage_ecs_entity_guid`,
        `sage_ecs_entity_find_by_guid`) so undo/redo, prefab overrides, and
        cross-entity links survive entity deletion/recreation and reload.
      - Store persistent asset `SageGuid` in `SAGEPAK2` metadata / cold trailer
        so moving or renaming an asset file preserves scene/material links.
- [ ] **Parent-child hierarchy & entity labels (`sage_ecs.h`):**
      - `sage_ecs` currently stores flat pools (`Transform`, `RenderBinding`,
        `PhysicsBody`, `AudioTrigger`) with no parent link or display name. Add
        a compact `SageHierarchy` component (`parent`, `first_child`,
        `next_sibling`, cycle-checked reparenting, local → world `SageTransform`
        propagation) and an optional cold entity-label/tag table for outliners.
- [ ] **Wire `SageAllocator` into `sage_ecs` ([src/sage_ecs.c](../src/sage_ecs.c)):**
      - `sage_ecs_world_create()` currently calls raw `malloc`/`calloc`/`free`.
        Add `sage_ecs_world_create_ex(const SageWorldConfig*, const SageAllocator*)`
        (keeping `sage_ecs_world_create` as a default-allocator wrapper) so
        in-process play-in-editor worlds are arena-isolated and leak-checked.
- [ ] **Upgrade scene serialization from `SAGESCN1` to `SAGEBIN1`
      ([src/sage_scene_io.c](../src/sage_scene_io.c)):**
      - Current `sage_scene_serialize()` dumps 4 raw component structs sorted by
        ephemeral `SageEntity` (including runtime `SagePhysicsBody::backend_handle`).
      - Emit self-describing, little-endian **`SAGEBIN1`** scenes sorted
        canonically by **`SageGuid`**, stripping runtime-only fields, covering
        hierarchy, labels, asset GUID references (meshes, `SAGEMTL1` materials,
        lights, cameras, audio cues, scripts, sequences, colliders), and
        guaranteeing byte-identical save → load → save round-trips (retaining
        legacy `SAGESCN1` read compatibility where needed).
- [ ] **Entity picking helper (`sage_render3d` / `sage_phys`):**
      - Provide ray-vs-entity picking (render AABB/mesh bounds + optional
        physics colliders) returning `SageGuid`/`SageEntity` + hit distance, or
        an optional offscreen `R32_UINT` ID pass for gizmo/viewport selection.

**Exit:** Headless `sage_scene_test` creates, reparents, deletes, and recreates
entities by `SageGuid`, verifies byte-identical `SAGEBIN1` round-trips, and
confirms 0 leaked bytes via a tracking `SageAllocator` across repeated world
create/destroy cycles.

### S4 — Editor-Reflective `SAGEBIN1` Schemas (`SCHM` + `META`)  *(Unblocks E3)*

Give `SAGEBIN1` one source of truth driving property panels, validation, and
documentation without bloating shipping KUMO runtime archives.

- [ ] **Extend `SageSchemaFieldType` & add mutable write/serialize API
      ([sage_asset.h](../include/sage/sage_asset.h)):**
      - Expand beyond `{U32, I32, F32, STR}` to cover `BOOL`, `I64`, `U64`,
        `F64`, `VEC2`, `VEC3`, `VEC4`, `QUAT`, `COLOR_RGB`, `COLOR_RGBA`,
        `ENUM_U32`, `FLAGS_U32`, `GUID`, and `ASSET_REF`.
      - Add `sage_schema_write_*` / schema serializer helpers so edited
        `SAGEBIN1` blobs can be validated and written back deterministically.
- [ ] **Add optional, strippable `META` IFF chunk to `SAGEBIN1`:**
      - `SageSchemaStructDesc` and `SageSchemaFieldDesc` currently store only
        `uint64_t name_hash` — zero unhashed human-readable names exist in
        `SCHM`. Keep `SCHM`/`DATA` compact and backwards-compatible, and add an
        optional **`META`** chunk (indexing `STRS`, strippable via `--strip-meta`
        for shipping/KUMO packs) storing per-struct/per-field:
        - unhashed `name` and `display_name` offsets,
        - `min`, `max`, `step`, and default value offset,
        - `enum_choices` (label/value table for enums & bitflag masks),
        - `units` (`"m"`, `"s"`, `"rad"`, `"deg"`, `"kg"`, `"K"`), `tooltip`, and
          `category`,
        - hint flags (`READONLY`, `HIDDEN`, `SLIDER`, `COLOR_SRGB`/`LINEAR`/`HDR`,
          `ANGLE_RAD_AS_DEG`, `ASSET_TYPE_FILTER`).
- [ ] **Schema validation & built-in engine reflection descriptors:**
      - Add `sage_schema_validate()` checking numeric bounds, enum values, and
        layout signatures, and lift `SAGE_ASSET_MAX_SCHEMA_STRUCTS` (`32`) if
        exceeded.
      - Register schema descriptors for core engine types (`SageTransform`,
        `SagePhysicsBody`, `SageAudioTrigger`, `SageCamera3D`, `SageSunLight3D`,
        `SagePointLight3D`, `SagePostConfig3D`, `SageMaterialDesc`, `SageSky`
        timecycle, `SageRadio` config).
      - Teach `libsage_pack`'s INI compiler reflection annotations (`@range`,
        `@step`, `@enum`, `@units`, `@tooltip`, `@category`, `@color`,
        `@readonly`).

**Exit:** All shipped `SAGEBIN1` schemas expose unhashed names + `META` UI
hints, reject out-of-range values via `sage_schema_validate()`, round-trip
through edit → serialize → load, and strip cleanly to zero runtime overhead on
KUMO packs.

### S5 — Play-in-Editor Lifecycle & Deterministic Timeline Scrubbing  *(Unblocks E4)*

Close the gap between SAGE's existing input-stream determinism tests and full
in-process play/pause/step/rewind inside an editor host.

- [ ] **Unified deterministic tick snapshot & rollback API:**
      - Add save/restore snapshot hooks across `SageWorld` (`sage_ecs`),
        `SagePhysicsWorld` (Jolt & Bullet3 dynamic body velocities, sleep
        states, constraints), `SageScriptVm` (globals + active fiber stacks /
        wait timers), `SageSeq` playheads, and `SageSky` simulation clock.
      - Provide a pure-C99 `SageReplayLog` ring buffer pairing periodic
        keyframe snapshots (every *N* ticks) with per-tick `SageInput` records
        so scrubbing to tick *T* restores the nearest keyframe ≤ *T* and
        deterministically steps forward to *T*.
- [ ] **Decouple simulation ticking from rendering (`sage_app` / `sage_platform.h`):**
      - `sage_app_step()` currently combines input poll, simulation, audio,
        render, and present. Expose clean host controls for **Play / Pause /
        Single-Step** so an editor paused at tick *T* keeps rendering live
        camera orbits, gizmos, and inspector edits at 60–120 Hz without
        advancing `simulation_tick` (plus audio mute/pause helpers).
- [ ] **Complete live hot-reload hooks for authoring:**
      - Pair existing `sage_script_hot_reload()` and
        `sage_asset_check_hot_reload()` with live in-place reload for
        `SAGEMTL1` material library upserts (preserving material IDs),
        `SAGEBIN1` configs (`timecycle`, `radio`), `SAGETEX1` textures, and
        affected `SageRender3D` graphics/compute pipelines when
        `sage_asset_reload_generation()` increments.

**Exit:** Headless test runs 300 ticks of physics + script + sequencer, rewinds
to tick 120 via `SageReplayLog`, inspects bit-identical entity state, resumes
to tick 300, and matches the original tick-300 hash on both Jolt and Bullet3.

### S6 — `SageConsoleOps` Platform Vtable & Standalone Player Target  *(Unblocks E6)*

Publish the open socket so licensed studios or porting houses can attach
NDA-gated console backends out-of-tree without forking SAGE or SAGE-Lab.

- [ ] **Formalize `SageConsoleOps` / `SagePlatformLayer`
      (`include/sage/sage_platform_console.h`):**
      - Extend the `SagePlatformOps` ([sage_platform.h](../include/sage/sage_platform.h))
        and KUMO adapter (`sage_platform_kumo.h`) pattern with a versioned,
        zero-NDA C99 vtable (`abi_version`, `struct_size`, nullable sub-tables):
        - **Lifecycle & certification:** suspend/resume, constrained/focus mode,
          power/thermal alerts, memory-pressure callback, diagnostic sink.
        - **Save data & accounts:** slot/user-scoped async mount/read/write/commit
          (quota-aware, no ambient POSIX paths).
        - **Input extras:** player-slot assignment, disconnect notifications,
          haptics/rumble, motion/gyro capability hooks.
        - **Achievements / stats & presence:** opaque ID unlock/progress hooks.
        - **Audio/video capabilities:** HDR output metadata, docked/handheld
          resolution-change events.
        - **Networking transport seam:** null-defaulted placeholder table
          reserved for future multiplayer without breaking ABI.
      - Provide a built-in no-op desktop stub (`sage_console_ops_stub()`) and
        `sage_console_ops_test` verifying dispatch and null-safety with **zero**
        proprietary SDK code in-tree.
- [ ] **Ship a permissive standalone player (`sage_player`) in `sage-sdk/`:**
      - Package a minimal configurable player binary (`sage-sdk/bin/sage_player`
        and/or `libsage_player_main.a`, plus optional cross-compiled KUMO
        template) that mounts a `.sagepack`, loads an entry `SAGEBIN1` scene,
        and launches startup user scripts purely via `SageVfs` — containing zero
        editor code.
- [ ] **Register `SAGEVDB1` when M20 lands:**
      - Expose `SAGEVDB1` magic/version and `has_vdb1: true` in `sage-sdk.json`
        upon M20 completion so Lab E5 volume previews are capability-gated and
        never block E0–E4.

**Exit:** `sage_console_ops_test` validates versioned registration, lifecycle,
and save-data dispatch against the reference stub; `sage_player` boots a packed
scene and renders a golden frame while passing `sage_boundary_check`.

### S7 — Host-Only Authoring Kernel Library (`libsage_author`)  *(Unblocks E7–E9)*

The compute half of in-editor sculpting, painting and vector authoring. SAGE-Lab
(MPL-2.0) owns all interaction — modes, brush UI, pen and tablet input, stroke
smoothing, layer panels and the undo journal. The kernels that turn a
stroke into data, and data into SAGE runtime formats, live here under Apache-2.0.
That way they ship versioned in the SDK zip, offline CLI tools can use them, and
console partners' internal tooling can use them under NDA without touching MPL
code.

- [ ] **Library boundary:**
      - New host-scope target `sage_author` (like `sage_pack`: desktop hosts
        only, never KUMO runtime), shipped as `libsage_author_shared` in
        `sage-sdk/` with `has_author: true` and an ABI version in
        `sage-sdk.json`.
      - Versioned C99 ABI (`abi_version`, `struct_size`, opaque handles); no
        SDL, Vulkan or C++ types in its headers.
      - `sage_boundary_check` fails if `sage_player`, any runtime archive, or
        an exported game references `sage_author` symbols.
- [ ] **Authoring source formats (edited assets are sources, not runtime outputs):**
      - `SAGEMSH2` is meshopt-encoded, multi-LOD and meshletized, and
        `SAGETEX1` is 8-bit RGBA plus ASTC/BC7 mips. Neither is editable.
      - Add a dense authoring mesh with adjacency and a per-vertex mask
        channel, plus a sparse tiled layered canvas (256² tiles, 16-bit or
        float channels, per-layer blend mode and mask).
      - `libsage_pack` (S2) rebuilds only the touched `SAGEMSH2` / `SAGETEX1`
        and patches `SAGEPAK2` incrementally; LOD generation and
        compression stay in `sage_pack`.
- [ ] **Sculpt kernels:** a dynamic BVH with 64–256-triangle leaves, refitting
      only dirty leaves. `sage_rt`'s flat SAH BVH is built once per scene, so
      this is new code, but it shares the node layout and traversal. Brush
      kernels (draw, grab, inflate, crease, smooth, pinch) run on `sage_jobs`,
      followed by normal recalculation on dirty triangles, mirrored-ray
      symmetry and mask-aware falloff.
- [ ] **Paint kernels:** tile allocation on touch, brush stamping, layer
      compositing (blend modes, opacity, masks) on `sage_jobs` with an
      optional `sage_gpu` compute path, and flattening to the canvas'
      export channels (albedo, roughness, metallic, height, normal).
- [ ] **Vector kernels:** quadratic and cubic Bézier paths stored in flat
      arrays, flattening, boolean operations (union / subtract / intersect),
      and fill and stroke tessellation. Output rasterizes into a canvas layer
      or extrudes into an authoring mesh.
- [ ] **Bake kernels:** high-to-low normal and AO baking through the `sage_rt`
      BVH and the M18 material table.
- [ ] **Editor pick pass in `sage_render3d`:** `sage_render3d` is Forward+
      with no G-buffer, so 3D projection painting gets an opt-in
      triangle-ID + barycentric target. It is available only under
      `SAGE_BUDGET_AUTHORING` and is never compiled into runtime profiles.
- [ ] **Undo contract:** every mutating call returns a compact delta
      (sparse `(vertex_id, old_position)` runs, or touched-tile snapshots) for
      SAGE-Lab's command journal to store and replay; the library keeps no
      history of its own.

**Exit:** a 1M-triangle authoring mesh takes a grab stroke with only dirty
leaves refit, and the median stroke update fits a 60 Hz frame on the
reference desktop host. A paint stroke on an 8K canvas allocates only the
touched tiles. A sculpted and painted prop round-trips through
`libsage_pack` into `SAGEPAK2` and renders in `sage_player`, while
`sage_boundary_check` proves that no runtime archive references `sage_author`.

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

## Cross-cutting tracks (every milestone)

- **Portability gate:** `-fno-exceptions -fno-rtti`, no unguarded OS/libc++ headers,
  and `SageAllocator` / `SageVfs` compliance checked in CI.
- **Testing:** CTest unit suites per subsystem, deterministic Ink golden-image
  diffs against Vulkan/GLES, and physics replay hashes.
- **Licensing hygiene & one-way SDK boundary:** every vendored library recorded
  in [vendor/README.md](../vendor/README.md) with upstream commit and permissive
  license; `sage_boundary_check` blocks copyleft files and reverse dependencies
  from external editors (`SAGE-Lab → SAGE SDK` only).

## Out of scope (for now)

- Online multiplayer / networking (beyond null-defaulted ABI seam in `SageConsoleOps`).
- Proprietary console SDKs or closed-source middleware **in-tree** (SAGE exposes
  only the open `SageConsoleOps` interface; NDA-gated platform layers live
  out-of-tree).
