# SAGE Materials, BSDF, Render-Mesh Collision & Fluid Sim Roadmap (M14–M20)

> **Continues:** [docs/ROADMAP.md](ROADMAP.md) (M0–M13 complete).  
> **Scope:** Physically based material system (**BSDF**, **BRDF**, **BTDF**,
> **BSSRDF**), offline packing (`SAGEMTL1`), multi-tier raster + ray-traced
> shading parity, **single-source render triangle-mesh collision** for dynamic
> concave objects (e.g., piles of Suzanne monkeys, hollow bowls, interlocking
> rings), and a **3-tier fluid & volumetric simulation** architecture
> (SPlisHSPlasH / spatial-hash PBF, NVIDIA PhysX Flow, and ZibraVDB / open
> sparse-VDB cutscene playback).

---

## 1. Guiding Principles & Platform Constraints

All M14–M19 work inherits SAGE's core engineering rules:

1. **C99 public boundaries & `relibc`/KUMO safety.** Every public API exposes
   plain ISO C99 POD structs and opaque pointers (`include/sage/sage_material.h`).
   Zero Vulkan, OpenGL, Metal, SDL, Jolt, Bullet, or `<stdio.h>` `fopen`
   dependencies leak into runtime core archives; C++ adapters stay
   `-fno-exceptions -fno-rtti` and pass `sage_boundary_check` (`nm` symbol gate).
2. **One material, many cooperating signals.** A single `SageMaterialDesc` owns
   optical response (BSDF/BRDF/BTDF/BSSRDF), physical simulation properties
   (density, static/dynamic friction, restitution, rain-wetness porosity), and
   acoustic metadata (contact profile tag + absorption/occlusion damping) so
   `sage_render3d`, `sage_rt`, `sage_phys`, `sage_sky`, and `sage_audio` stay
   synchronized automatically.
3. **Reference oracle first, then multi-tier GPU parity.** Every distribution
   function, Fresnel term, multiscattering compensation curve, and importance
   sampler is implemented and mathematically verified in pure C99 first
   (Helmholtz reciprocity, white-furnace energy conservation, PDF normalization,
   Snell/TIR, Burley radial integral), serving as the Grade 1 · Ink reference
   and ground-truth test oracle for Vulkan 1.2, OpenGL 3.3, ESSL 310, Metal 3,
   and CUDA/OptiX.
4. **Stay on-tile & within KUMO's 128 MiB GPU session ceiling.** Compact
   256-byte `std140`/`std430` `SageMaterialGpu` records (16 × `vec4`, GLSL
   330-native with zero half-float unpacking, 256-byte UBO-offset aligned) with
   an explicit active lobe bitmask allow Mali-G610 (`panvk`) shaders to skip
   unused lobes and keep FP16/bandwidth costs low. Opaque materials retain
   Early-Z / TBDR HSR without `discard` (preserving the Bistro overdraw
   architecture).
5. **Zero-copy / zero-parse runtime assets.** Materials compile offline via
   `sage_pack` into `SAGEMTL1` binary chunks inside `SAGEPAK2` archives and load
   exclusively through `SageVfs`.

---

## 2. Current Gaps & Starting Baseline

| Area | Current State (Post-M13) | Gap Addressed by M14–M19 |
| --- | --- | --- |
| Material data model | `SageMaterial3D` is a flat 12-field metallic-roughness struct passed by value per draw call | No central material registry, handles, hot-reload, or binary asset format; optical, physics, and audio properties are maintained separately |
| BRDF | Single-scattering isotropic GGX + Smith + Schlick + Lambertian (`shaders/sage_r3d_pbr.frag`) | Darkens at high roughness (no multiscattering), no anisotropy, no Oren-Nayar diffuse roughness, no clearcoat, no sheen, no thin-film iridescence |
| BTDF (Transmission) | Simple alpha blending (`base_color[3] < 0.99`) sorted back-to-front | No Snell refraction, Fresnel reflection/transmission split, frosted roughness blur, Beer-Lambert absorption, thin-walled mode, or spectral dispersion |
| BSSRDF (Subsurface) | None | No Burley normalized diffusion, screen-space SSS, thin backlit translucency, or volumetric random-walk scattering |
| RT materials (`sage_rt`, `sage_rt_hw`) | `SageRtPrimitive` packs only `albedo`, `roughness`, `metallic`, `emissive` inline | No shared material table, no dielectric refraction/TIR, no subsurface scattering, no MIS-balanced multi-lobe sampling |
| GPU descriptor headroom | `SAGE_GPU_MAX_BINDINGS = 8u` (all slots `0..7` occupied in `sage_r3d_pbr.frag`) | Needs expanded binding slots or indexed `SageMaterialGpu` UBO/SSBO buffer for extra maps & transmission/LUT textures |
| Render-mesh collision | Static exact triangle meshes work (`sage_phys_body_add_triangle_mesh` + offline `SAGEPHY1` Jolt BVH bake); dynamic bodies support box/sphere/capsule/compound/convex-hull | `JPH::MeshShape::MustBeStatic()` returns `true` in Jolt 5.7.0 — no dynamic concave render-mesh collision yet, no exact closed-mesh inertia calculator, no per-triangle `material_id` lookup |

---

## 3. Milestone Overview

| Milestone | Title | Primary Targets | Status |
| --- | --- | --- | --- |
| **M14** | Unified Material Registry & CPU BSDF Math Core | `sage_material` (`include/sage/sage_material.h`, `src/sage_material.c`), `sage_material_test` | **Complete** |
| **M15** | Offline `SAGEMTL1` Packing, glTF 2.0 `KHR_materials_*` & Precomputed LUTs | `sage_asset`, `sage_pack`, `sage_bistro_bake`, `SAGETEX1` BRDF/sheen LUTs | **Complete** |
| **M16** | Real-Time Raster BRDF & BTDF Pass in `sage_render3d` | `sage_gpu`, `sage_render3d`, Vulkan/GL/ESSL shaders + Ink fallback | **Complete** |
| **M17** | BSSRDF Subsurface Scattering (SSSS + Backlit Thin) & Material Showcase | `sage_render3d`, `examples/material_demo.cpp` | **Complete** |
| **M18** | Multi-Lobe BSDF / BTDF / Random-Walk BSSRDF in `sage_rt` & `sage_rt_hw` | `sage_rt`, `sage_rt_vk_hw`, `sage_rt_metal`, `sage_rt_cuda`, `sage_denoise` | **Complete** |
| **M19** | Unified Render-Mesh Collision Exploration (Static, Dynamic Decomposition & Direct Mesh/SDF Research) | `sage_phys` (Jolt + Bullet3), `sage_pack` (`SAGEPHY1` v2), `examples/mesh_phys_demo.cpp` | Planned (Stretch R&D) |
| **M20** | Three-Tier Fluid & Volumetric Simulation (`sage_fluid`: SPlisHSPlasH / PBF, NvFlow & ZibraVDB / VDB) | `sage_fluid`, `sage_vfx`, `sage_seq`, `sage_render3d` | Planned |

---

## 4. Detailed Milestone Plan

### M14 — Unified Material Registry & CPU BSDF Math Core (`sage_material`) *(Complete)*

Build the pure-C99 mathematical and data-oriented foundation shared by raster,
RT, offline packing, physics, weather, and audio before modifying GPU pipelines.

- **Unified Material Descriptor (`SageMaterialDesc`):**
  - *Base BRDF:* `base_color[3]`, `base_weight`, `metallic`, `roughness`,
    `diffuse_roughness` (Oren-Nayar / Fujii), `anisotropy`, `anisotropy_rotation`,
    `ior`, `specular_ior_level`, `specular_tint[3]`, `f82_tint[3]` (conductor edge tint).
  - *Clearcoat layer:* `coat_weight`, `coat_roughness`, `coat_ior`, `coat_tint[3]`.
  - *Sheen layer:* `sheen_weight`, `sheen_roughness`, `sheen_color[3]`.
  - *Thin-film iridescence:* `iridescence`, `iridescence_ior`, `iridescence_thickness_nm`.
  - *BTDF (Transmission):* `transmission`, `transmission_roughness`,
    `attenuation_color[3]`, `attenuation_distance_m` (Beer-Lambert),
    `dispersion` (Abbe-number Cauchy spread), `thin_walled` flag.
  - *BSSRDF (Subsurface):* `subsurface_weight`, `subsurface_color[3]`,
    `subsurface_radius_m[3]` (RGB mean free paths), `subsurface_scale_m`,
    `subsurface_anisotropy` (Henyey-Greenstein $g$).
  - *Emission, opacity & textures:* `emissive_color[3]`, `emissive_strength`,
    `opacity`, `alpha_cutoff`, `double_sided`, logical texture handles
    (`albedo`, `orm`, `normal`, `emissive`, `transmission`, `thickness`, `coat`,
    `sheen`, `anisotropy`), `normal_scale`, `uv_scale[2]`, `uv_offset[2]`.
  - *Physical & acoustic coupling:* `density_kg_m3`, `friction_static`,
    `friction_dynamic`, `restitution`, `wetness_porosity`, `audio_material_tag`,
    `acoustic_absorption`.
- **Generational Material Library (`SageMaterialLib`):**
  - 32-bit generational handles (`SageMaterialHandle`, 20-bit index / 12-bit gen).
  - `XXH64` hashed name lookup (collision-safe via stored name check), reference
    counting, live parameter mutation with monotonic `revision` tracking for
    dirty GPU SSBO synchronization.
  - **16 physically grounded presets** (`SageMaterialPreset`): Matte Clay,
    Plaster, Brushed Aluminum, Polished Gold, Copper, Chrome, Asphalt,
    Cobblestone, Oak Wood, Clear Crown Glass, Frosted Glass, Diamond, Water,
    Metallic Car Paint, Velvet Cloth, Human Skin, Wax, Jade, Soap Bubble,
    Emissive Neon (20 total presets including classic calibration materials).
  - Compact **256-byte `std140`/`std430` `SageMaterialGpu`** packing (16 × `vec4`,
    256-byte aligned, GLSL 330-native) with active lobe bitmask
    (`SageMaterialLobeFlags`).
  - Seamless interop helpers: `sage_r3d_material_from_desc()`,
    `sage_r3d_material_to_desc()` (in `sage_render3d` to keep `sage_material`
    strictly acyclic for `sage_asset` and `sage_rt`),
    `sage_material_apply_wetness()`, `sage_material_apply_to_body()`.
  - Self-contained **`SAGEMTL1` binary serialization** (little-endian header,
    version, CRC32 integrity check, single-material and library-table blobs).
- **Pure-C99 Physically Based Shading Math (`sage_bsdf_*` / `sage_bssrdf_*`):**
  - Orthonormal tangent frames (`SageBsdfFrame`, Duff et al. 2017 branchless ONB
    + anisotropic tangent rotation).
  - *Fresnel:* exact unpolarized dielectric Fresnel (`sage_fresnel_dielectric`,
    entering/exiting + TIR), Schlick, F82-tint conductor (`sage_fresnel_conductor_f82`),
    and Airy thin-film iridescence (`sage_fresnel_thin_film`, Belcour & Barla 2017).
  - *BRDF lobes:*
    - Energy-preserving **Fujii qualitative Oren-Nayar** diffuse.
    - **Anisotropic GGX (Trowbridge-Reitz)** NDF, height-correlated Smith $G_2$,
      and **Heitz / Dupuy-Benyoub VNDF importance sampling**.
    - **Kulla-Conty / Turquin multiscattering energy compensation** (baked
      directional albedo LUT $E(\mu, \alpha)$ + average albedo $E_{\text{avg}}(\alpha)$).
    - Vertical **clearcoat** layering with transmitted base attenuation.
    - **Charlie sheen** NDF + Estévez-Kulla shadowing with base albedo scaling.
  - *BTDF lobe (Walter et al. 2007):*
    - Rough & smooth microfacet dielectric refraction with proper non-symmetric
      half-vector Jacobian, exact TIR reflection branch, **thin-walled**
      transmission mode, **Beer-Lambert** attenuation, and **Cauchy spectral
      dispersion** IOR helper.
  - *BSSRDF & Volume Scattering:*
    - **Christensen-Burley (2015) normalized diffusion** radial profile $R_d(r)$,
      analytical scaling $s(A)$, exact/Newton CDF radial importance sampler, and
      2D area PDF.
    - **Jimenez (2015) separable 1D SSSS kernel baker** (`sage_bssrdf_bake_separable_kernel`)
      ready for M17 screen-space subsurface passes.
    - **Henyey-Greenstein phase function** eval & sampling + exponential
      free-flight distance sampling for M18 random-walk subsurface scattering.
    - Fast **thin backlit translucency** lobe for foliage, ears, cloth, and wax.
  - *Unified Layered BSDF:* `sage_bsdf_eval`, `sage_bsdf_pdf`, `sage_bsdf_sample`
    (stochastic lobe selection + MIS balance/power heuristics).

**Exit criterion:** `libsage_material.a` builds as strict C99 (`C_EXTENSIONS OFF`),
passes `sage_boundary_check` (27 core archives) + NIMBUS/KUMO cross-compile, and
`sage_material_test` verifies non-negativity, Helmholtz reciprocity (BRDF &
non-symmetric BTDF), white-furnace energy conservation ($\le 1 + \varepsilon$,
and $\approx 1.0$ for compensated metals & dielectrics), PDF normalization,
Snell's law / Brewster / TIR critical angle, Burley radial integral
normalization, thin-film iridescence shifts, registry handle safety, and
`SAGEMTL1` CRC-verified serialization.

---

### M15 — Offline `SAGEMTL1` Packing, glTF 2.0 `KHR_materials_*` & Precomputed LUTs *(Complete)*

- [x] Added `SAGE_ASSET_MATERIAL = 11` to `SageAssetType` (`include/sage/sage_asset.h`,
  `src/sage_asset.c`) with refcounted handles, `SageMaterialAssetView`,
  `sage_asset_get_material()`, `sage_asset_load_materials_into_lib()`, `SageVfs`
  loading, and dev-host hot reload (`sage_asset_check_hot_reload` + delta patch
  `sage_asset_reload`).
- [x] Extended `libsage_pack` (`include/sage/sage_pack.h`, `src/sage_pack_lib.cpp`)
  and `tools/sage_pack.cpp`:
  - `--material <asset_path> <file.mat.ini|file.gltf>` (`sage_pack_add_material`)
    compiling human-authored `.mat.ini` material libraries (with preset inheritance
    via `sage_material_preset_from_name()`) and glTF 2.0 scenes into `SAGEMTL1`
    chunks inside `SAGEPAK2`.
  - Extracts all 11 glTF 2.0 extensions via vendored `cgltf` + extension JSON:
    `KHR_materials_ior`, `KHR_materials_specular`, `KHR_materials_transmission`,
    `KHR_materials_volume`, `KHR_materials_clearcoat`, `KHR_materials_sheen`,
    `KHR_materials_iridescence`, `KHR_materials_anisotropy`,
    `KHR_materials_dispersion`, `KHR_materials_emissive_strength`,
    `KHR_materials_unlit`.
  - Pre-bakes compact **32×32 `RGBA16F` GGX DFG + Kulla-Conty + Charlie sheen LUT**
    (`sage_bsdf_bake_dfg_sheen_lut()` -> `--bsdf-lut luts/bsdf_ggx_sheen`,
    8 KiB virtual-resident `SAGETEX1` asset with zero physical pages).
  - Updated `sage_pack_audit_budget()` and `sage_pack --budget` to audit
    `SAGEMTL1` material packs/records and precomputed `RGBA16F` BSDF LUTs.
- [x] Added backwards-compatible per-submesh & per-triangle `material_id` stream
  in `SAGEMSH2` (`SAGE_MSH2_FLAG_HAS_SUBMESHES | SAGE_MSH2_FLAG_HAS_TRI_MAT_IDS`,
  `SageMesh2MaterialExt`, `SageMesh2Submesh`, `uint16_t tri_material_ids[]` in
  physical page) with per-submesh `meshoptimizer` cache/overdraw optimization.
- [x] Upgraded `include/sage/sage_bistro_format.h` (`SAGEBST1` v3 with v2 read
  compat), `tools/sage_bistro_bake.cpp`, and `examples/bistro_demo.cpp` to emit
  and load physically tagged `SAGEMTL1` records (glass storefronts, wine glasses,
  brass/copper/chrome fixtures, fabric awnings with Charlie sheen, foliage with
  thin-walled translucency, wax candles with BSSRDF, and porous cobblestones).

**Exit criterion:** Met — `demo.sagepack` packs `materials/demo_materials`
(8 `.mat.ini` presets), `materials/pbr_showcase` (all 11 glTF `KHR_materials_*`
extensions), `meshes/pbr_showcase` (3 submeshes + 12 per-triangle `material_id`s),
and `luts/bsdf_ggx_sheen` (32×32 `RGBA16F`, 8,192 B virtual); `sage_m15_test`,
`sage_material_test`, `sage_pack_lib_test`, `sage_boundary_check` (zero `fopen`
in `libsage_asset.a`), and `sage_sdk_smoke_test` all pass (**25/25 CTests**).

---

### M16 — Real-Time Raster BRDF & BTDF Pass in `sage_render3d` *(Complete — with Folded IBL & S2L)*

- [x] **GPU Material Table, 16-Binding Expansion & Per-Mip Upload (`sage_gpu`):**
  - Raised `SAGE_GPU_MAX_BINDINGS` from `8u` to `16u` across `sage_gpu_vk`,
    `sage_gpu_gl`, and `sage_gpu_ink`, plus `sage_gpu_texture_upload_mip()`
    for prefiltered IBL mip chains.
  - Added 64-slot pooled `SageMaterialGpu` UBO (`16 KiB` `std140`, ESSL 310-safe)
    bound at binding 2, `sage_r3d_set_material_lib()`, `sage_r3d_submit_mesh_mat()`
    (with live weather `wetness_porosity` coupling), `sage_r3d_set_ibl()`, and
    `sage_r3d_set_bsdf_lut()`, while keeping legacy `sage_r3d_submit_mesh()`
    100% source- and ABI-compatible.
- [x] **Single-Source S2L Offline Transpiler (`libsage_pack` & `sage_pack --s2l`):**
  - Added `sage_pack_transpile_s2l()` and `sage_pack_add_s2l_shader()` compiling
    one `.s2l` shader source (`#include` + `#define` variant permutations) into
    SPIR-V (Vulkan 1.2), GLSL 330 Core, and ESSL 310 (`#version 310 es`).
  - Authored single-source `shaders/sage_r3d_pbr.vert.s2l`, `shaders/sage_r3d_pbr.frag.s2l`
    (opaque Early-Z, `S2L_ALPHA_CUTOUT=1`, `S2L_TRANSMISSION=1`),
    `shaders/sage_r3d_blur.{vert,frag}.s2l`, and `shaders/sage_r3d_post.frag.s2l`
    (upgraded Stephen Hill AP1 ACES Filmic RRT+ODT + AgX).
- [x] **Convolved Image-Based Lighting (`SAGEIBL1`, `SAGE_ASSET_IBL = 12`):**
  - Added pure-C99 HDRI → cosine-weighted diffuse irradiance (`64×32 RGBA16F`)
    + 5-mip GGX importance-sampled prefiltered specular radiance (`128×64 RGBA16F`)
    convolution (`sage_ibl_convolve_equirect_f32`, `sage_ibl_generate_procedural_hdr`)
    plus offline `--ibl` packing (`ibl/studio`, 103.9 KiB in `demo.sagepack`)
    and runtime `sage_asset_get_ibl()`.
- [x] **Upgraded Forward+ Disney/OpenPBR Uber-Shader & Lazy BTDF Transmission Pass (`render_bucket = 3`):**
  - Pure opaque variant keeps `early_fragment_tests` and zero `discard` for TBDR
    HSR/FPK; gates optional lobes via `lobe_flags` (Fujii Oren-Nayar diffuse,
    anisotropic GGX + Kulla-Conty multiscattering via 32×32 `RGBA16F` LUT,
    F82 conductor Fresnel, clearcoat, Charlie sheen, Belcour-Barla thin-film
    iridescence, and convolved diffuse + GGX specular IBL).
  - Non-transmissive frames pay **zero** extra VRAM or depth writeback (staying
    on single-pass transient D32F); transmissive frames lazily allocate stored
    D32F + half-res `RGBA16F` Kawase blur (`Pass 2F`) and render back-to-front
    BTDF refraction (`Pass 2G`) with Snell screen-space offset, roughness blur,
    Beer-Lambert absorption, 3-tap Cauchy RGB dispersion, and `thin_walled` mode.
- [x] **Grade 1 · Ink parity:** updated `ink_fallback_sky_fragment()` to
  ray-intersect submitted `SageMaterialHandle` items and evaluate
  `sage_bsdf_eval()` + AP1 ACES directly for headless CPU vs. GPU parity tests.

**Exit criterion:** Met — verified on **Apple M4 Pro Vulkan 1.2** (`sage_m16_test`:
4.01 MiB VRAM, exact +2 draws for Kawase blur + BTDF pass, distinct lobe responses
for F82 gold, anisotropic aluminum, car paint clearcoat, velvet sheen, soap bubble
iridescence, clear/frosted glass, and dispersive diamond + Ink BSDF parity;
`sage_render3d_test`: 3.75 MiB VRAM, 4.16 ms, ACES vs AgX diff = 36,236 px),
**26/26 CTests** + `sage_boundary_check` + `sage_sdk_smoke_test` + `sage_sdk_zip`
(with `"SAGEIBL1": 1` manifest entry) all pass.

---

### M17 — BSSRDF Subsurface Scattering & Interactive Material Showcase *(Complete)*

- [x] **Two-Tier Real-Time Subsurface Scattering (`SageSssTier` in `sage_render3d`):**
  - *Desktop / High Tier (`SAGE_SSS_TIER_DESKTOP_SEPARABLE`, Jimenez 2015):*
    - Splits opaque BSSRDF items into diffuse-only (`S2L_SSS_DIFFUSE_ONLY=1` with
      `out_hdr.a` SSS mask) and additive crisp specular (`S2L_SSS_SPECULAR_ONLY=1`
      via `blend_enable = 2` `ONE+ONE` in `sage_gpu_vk` / `sage_gpu_gl`), so glossy
      highlights remain 100% razor-sharp while subsurface light bleeds softly across
      shadow terminators.
    - 2-pass separable H + V (`shaders/sage_r3d_ssss.frag.s2l`, `Pass 2H` + `Pass 2I`)
      depth-discontinuity-aware blur driven by M14's `sage_bssrdf_bake_separable_kernel()`
      (11-tap Christensen-Burley RGB weights projected by perspective `fov / z`).
    - Strictly zero overhead on non-SSS frames (lazy `tex_sss_ping` & `tex_hdr_depth_stored`);
      composes cleanly with M16 BTDF glass/diamond in the same frame!
  - *Mali-G610 / TBDR Fast Tier (`SAGE_SSS_TIER_MOBILE_ONTILE`):*
    - Pure-C99 Penner/Burley ring integrator `sage_bssrdf_bake_preintegrated_lut()`
      baked offline via `sage_pack --sss-lut luts/bssrdf_preintegrated` (`32×32 RGBA16F`,
      8 KiB virtual) + dual-lobe backlit thin translucency evaluated directly inside
      the single Forward+ pass with **zero** extra full-resolution framebuffer writeback.
    - Runtime tier switching via `sage_r3d_set_sss_tier()` / `sage_r3d_get_sss_tier()`.
- [x] **Dynamic Local Thickness Estimation:**
  - Exact metric shadow-map depth difference (`z_frag - z_shadow_entry` scaled by
    row-2 ortho depth span of `light_vp_near`) in `shaders/sage_r3d_pbr.frag.s2l`
    producing warm red ear/rim glow on skin, amber glow on wax, and emerald glow
    on jade, with smooth curvature-weighted proxy fallback when shadows are off.
- [x] **Interactive Calibration & Showcase Demo (`examples/material_demo.cpp` → `sage_material_demo`):**
  - Procedural **Thin-Eared Sculpted Bust** (Suzanne-style backlit ears/nose/brow),
    **Shader-Ball Torus**, and **20-Preset Gallery Grid** showcasing all 20 built-in
    BRDF/BTDF/BSSRDF presets.
  - Live `sage_ui` inspector panel with clickable controls & sliders (preset cycle,
    roughness, metallic, SSS weight, transmission, wetness, time-of-day, backlit
    rim light, ACES AP1 vs. AgX, and live Desktop Separable ↔ Mobile On-Tile SSS
    tier toggle).
  - Built-in **White-Furnace Calibration Mode** (`W` key / UI button) switching to
    a uniform `(1,1,1)` HDR dome with unit albedo to verify Kulla-Conty energy
    conservation visually.

**Exit criterion:** Met — `sage_material_demo` verified live on **Apple M4 Pro
Vulkan 1.2** (**0.223 ms GPU @ 1280×720**, 34.47 MiB VRAM, 11 draws); `sage_m17_test`
verifies warm red backlit skin ear scattering (`skin_desk=(0.69,0.33,0.20)` &
`skin_mob=(0.69,0.34,0.20)` vs `nosss=(0.27,0.20,0.17)`), emerald jade
(`0.67,0.86,0.76`), crisp un-blurred specular (`peak_spec=0.94`), combined SSSS+BTDF
in one frame (`4.32 MiB VRAM`), white-furnace energy conservation, and smooth live
tier switching; **27/27 CTests** + `sage_boundary_check` + `sage_sdk_smoke_test`
+ `sage_sdk_zip` all pass.

---

### M18 — Full-Spectrum BSDF / BTDF / Random-Walk BSSRDF in `sage_rt` & `sage_rt_hw` *(Complete)*

- [x] **Shared `SageMaterialGpu` table across all RT tiers:**
  - `sage_rt_scene_set_material_lib()` + `sage_rt_scene_add_{sphere,box,triangle,mesh}_mat()`
    intern each referenced `SageMaterialHandle` once and store a 1-based
    `material_index` in `SageRtPrimitive::v2[3]` / `SageRtHwTriMeta::normal[3]`
    (0 keeps the legacy inline albedo/roughness/metallic path bit-for-bit).
  - The exact 256-byte records from `sage_material_pack_gpu()` are uploaded as
    one SSBO/`MTLBuffer` (binding 8) on Vulkan Compute, `VK_KHR_ray_query` and
    Metal 3; `sage_rt_scene_build()` re-syncs live `SageMaterialLib` edits.
  - `SageRtHit::material_index` and `SageRtHit::front_face`, plus
    `sage_rt_hit_outward_normal()` for medium tracking on closed triangle meshes.
- [x] **Path integration & sampling per tier:**
  - **Tier 0 · CPU Reference (`src/sage_rt.c`):** coherent 1-SPP lobe-masked
    evaluator (anisotropic GGX + Kulla-Conty, F82, thin-film, clearcoat, Charlie
    sheen, Fujii Oren-Nayar, Burley wrap + backlit thickness probe, multi-bounce
    BTDF with nested IOR + per-medium Beer-Lambert stack, 3-channel Cauchy
    dispersion) that the GPU tiers port 1:1; and a multi-SPP path tracer
    (`samples_per_pixel > 1` or `enable_random_walk_sss = 1`) using
    `sage_bsdf_sample/eval`, sun NEE, Russian roulette, hero-wavelength
    dispersion and a **spectral-MIS volumetric random-walk BSSRDF**
    (`sage_phase_hg_sample` + per-channel free flight, balance-heuristic channel
    weights — no clamping bias) with the thin-walled translucency lobe for open shells.
  - **Tier 1 · Vulkan Compute SW-RT (`shaders/sage_rt_trace.comp`):** same
    coherent evaluator in Mali-G610 8×8 workgroups, front-face tracking for
    triangle BVH hits.
  - **Tier 2 · `VK_KHR_ray_query` (`shaders/sage_rt_rayquery.comp`):** same
    evaluator over hardware BLAS/TLAS (packed SPIR-V 1.4; auto-probed, falls back
    when the device lacks ray query).
  - **Tier 3 · Metal 3 HW RT (`shaders/sage_rt_metal.metal`):** same evaluator via
    `intersector<triangle_data, instancing>`; the plugin now embeds this file
    verbatim at configure time (previously a hand-maintained duplicate string).
  - **Tier 4 · CUDA/OptiX (`src/sage_rt_cuda.c`):** multi-SPP ground-truth path
    tracer with hero-wavelength dispersion and the same random walk (host
    implementation; `shaders/sage_rt_cuda.cu` carries the device parameter block).
- [x] **Denoising (`sage_denoise` + RK3588 NPU):** `SageRtFrameBuffers` gains
  separate diffuse / specular / transmission radiance guides and a per-pixel
  `SageRtLobeId` mask; `SageDenoiserConfig::enable_separated_lobes` filters each
  lobe independently so sharp reflections and refractions are not smeared across
  glass or clearcoat borders (CPU SVGF, Vulkan SVGF lobe-aware edge stops, NPU INT8).
- [x] **Correctness fixes found while verifying:**
  - Triangle hits returned a face-forward normal, so the IOR / absorption stack
    never detected leaving a closed triangle mesh (glass and SSS Suzannes were
    shaded as perpetually entering). Fixed in Tier 0, Tier 1 and Tier 4 via
    `front_face`; Tiers 2–3 already used the winding normal.
  - Leaving a nested medium did not restore the enclosing medium's absorption;
    all tiers now push/pop Beer-Lambert parameters with the IOR stack.
  - Sun NEE used a power-heuristic weight against BSDF sampling, but the sun is a
    delta light BSDF sampling can never hit — MIS weight is now 1 (no energy loss).
  - The random walk sampled distances with the mean extinction and clamped
    channel weights to 4, darkening the long-mean-free-path channel (wax rendered
    greener than red); replaced by spectral MIS.

**Exit criterion:** Met — `sage_m18_test` renders a Cornell-style scene (anisotropic
gold, velvet, clearcoat red paint, dispersive diamond glass, and closed 768-triangle
jade & wax Suzanne-style busts) and verifies on **Apple M4 Pro**:
**Metal 3 vs CPU reference 45.48 dB**, **Metal 3 vs Vulkan Compute 45.48 dB**, and
**Vulkan Compute vs CPU reference at float-rounding parity** (99 dB cap, max
|ΔHDR| = 5.1e-4), all ≥ 30 dB. It also checks the shared 256-byte material table,
triangle-mesh glass = analytic glass box (99 dB; 26.9 dB with the old face-forward
logic), dispersion confined to refractive pixels, random-walk jade/wax channel
ordering (jade G>B>R, wax R>G>B), Tier 4 ↔ Tier 0 path-tracer convergence
(+5.2 dB from 16→64 SPP), and lobe-separated SVGF variance reduction.
**28/28 CTests** + `sage_boundary_check` + `sage_sdk_smoke_test` pass on macOS;
the NIMBUS SDK (`aarch64-unknown-kumo`) cross-build of `sage_rt` and
`sage_m18_test` compiles and links. *Not verified here:* Tier 2 `VK_KHR_ray_query`
on real hardware (MoltenVK reports no ray query, so the tier is skipped), a live
CUDA device, and the KUMO QEMU run (`nimbus-run` fails staging its read-only SDK
`initrd.img` — an SDK runner issue).

---

### M19 — Unified Render-Mesh Collision Exploration *(Stretch R&D)*

**Goal:** Use the **exact same triangle mesh asset (`SAGEMSH2`)** for physics
collision as for rendering — enabling accurate, real-time dynamic interactions
for complex concave shapes like **Suzanne the monkey, hollow bowls, torus rings,
chairs, and dense piles of mixed objects** with zero hand-authored primitive
proxy boxes.

#### Architectural Reality Check (Why a Tiered Design Matters)

Inspecting the vendored physics backends highlights a critical constraint:

- In **Jolt Physics 5.7.0** (`vendor/Jolt/Jolt/Physics/Collision/Shape/MeshShape.h:94`),
  `JPH::MeshShape::MustBeStatic()` returns `true`. Jolt intentionally forbids
  dynamic `MeshShape` vs `MeshShape` collision because arbitrary triangle soups
  lack well-defined signed volume/inertia, suffer internal edge-snagging ghost
  collisions, and exhibit unstable $O(T_A \cdot T_B)$ contact manifolds when
  stacked in piles.
- In **Bullet3** (`vendor/bullet3/src/BulletCollision/Gimpact/`),
  `btGImpactMeshShape` *is* vendored in-tree and supports dynamic mesh-vs-mesh
  collision natively — useful as a reference baseline, though substantially
  slower and noisier on deep stacks than Jolt convex compounds or SDF contacts.

Therefore, M19 investigates **three progressively tighter tiers**, all driven
from the **single `SAGEMSH2` render mesh** without duplicating artist geometry:

#### M19.1 — Single-Source Asset Binding, Exact Inertia & Per-Triangle Materials
- **Closed-mesh mass properties (`sage_phys_compute_mesh_mass_properties`):**
  exact divergence-theorem (Mirtich 1996) computation of signed volume, center
  of mass, and symmetric 3×3 inertia tensor from raw `(positions, indices)`
  weighted by `SageMaterialDesc::density_kg_m3` (with safe fallback bounding-box
  inertia for non-watertight/thin shells).
- **Per-triangle material propagation:** wire `SAGEMSH2` per-triangle
  `material_id` into Jolt `MeshShapeSettings::mMaterials` / sub-shape IDs so
  multi-material meshes emit exact friction, restitution, weather wetness, and
  `audio_material_tag` per contact point (e.g., cobblestone street vs metal
  manhole cover vs wooden porch in a single mesh).
- **Test asset suite (`resources/meshes/`):** CC0/public-domain Blender
  **Suzanne** (~968 tris base + subdivided variant), torus ring, hollow bowl,
  spiral/chain link, and L-bracket — all packed once as `SAGEMSH2`.

#### M19.2 — Tier B: Exact-Source Dynamic Convex Decomposition (`SAGEPHY1` v2)
- Build a clean-room permissive (or MIT-vendored V-HACD / meshlet-guided)
  **volumetric hierarchical convex decomposition** stage inside `sage_pack`
  (`--collider-dynamic`) — plus an optional async runtime path on `SageJobPool`
  — ingesting the exact `SAGEMSH2` LOD0 (or LOD1) triangles directly:
  - Knobs: `max_hulls` (e.g., 4..64), `max_concavity`, `max_verts_per_hull`
    (e.g., 32..64), `voxel_resolution`, `shrink_wrap_to_render_mesh`.
  - Leverages already-vendored `meshoptimizer` (`meshopt_buildMeshlets` /
    `meshopt_simplify`) for fast initial face clustering and clean feature edges.
- Serialize as **`SAGE_PHYS_BLOB_JOLT_COMPOUND_HULLS`** inside `SAGEPHY1` v2
  for zero-build runtime restore into `JPH::StaticCompoundShape` of
  `JPH::ConvexHullShape`s paired with `OffsetCenterOfMassShape` and exact
  render-mesh inertia (`MassAndInertiaProvided`).
- **Expected performance:** preserves Suzanne's ears, brow ridge, eye sockets,
  hollow bowls, and torus holes while sustaining **100–250+ dynamic bodies** in
  dense resting piles at 60–120 fps on Apple Silicon / desktop and 30–60 fps on
  RK3588 Cortex-A76 with clean Jolt sleeping.

#### M19.3 — Tier C *(Stretch Research)*: Zero-Approximation Dynamic Render-Mesh Collision
Explore two true decomposition-free dynamic mesh-vs-mesh algorithms directly
reusing SAGE's existing acceleration structures:

1. **Dual `SAGESDF1` + Render-Mesh Vertex/Edge Narrowphase (Primary Candidate):**
   - Reuse M8.5's `SAGESDF1` signed-distance-field brick (higher local grid
     resolution, e.g. `32³`–`64³` narrow-band FP16/INT16, ~64–256 KiB per unique
     mesh archetype, shared across all instances in a pile!).
   - Register a custom Jolt `Shape` / `CollisionDispatch` pair function that
     queries Body A's render-mesh vertices (and edge midpoints/samples inside
     the overlapping AABB) against Body B's trilinear `SAGESDF1` grid (and
     symmetrically B against A), reducing deepest points into a stable 4–8 point
     contact manifold.
   - **Why it is exciting:** smooth, continuous collision normals (zero internal
     triangle-edge snagging!), exact concave cavities, $O(\text{overlap verts})$
     per pair, trivial SIMD/NEON vectorization, and shares the exact same
     `SAGESDF1` asset with `sage_rt`!
2. **Direct Triangle-BVH Narrowphase + Bullet3 GImpact Baseline:**
   - Reuse M8.5's 32-byte L2-aligned `SageRtBvhNode` linear BVH to run dual-tree
     BVH-vs-BVH triangle overlap (`Möller` tri-tri + penetration depth/normal
     estimation) reduced into Jolt contact manifolds (and compare against a low-
     poly `TriangleShape` compound and Bullet3's vendored `btGImpactMeshShape`).
   - Optionally explore **parallel narrowphase** over `SageJobPool` and **Vulkan
     Compute** SDF-vs-mesh contact generation for massive piles (500–1,000+
     objects).

#### M19 Exit Criterion & Comparative Benchmark (`sage_mesh_phys_demo`)
Ship an interactive pile sandbox dumping **glass, jade, gold, clay, and velvet
Suzannes**, hollow bowls (filled with marbles), torus rings, and interlocking
chain links into a pit, outputting a reproducible CSV/table comparing:

| Mode | Pile Sizes | Metrics Recorded |
| --- | --- | --- |
| Single Convex Hull (baseline) | 10 / 50 / 100 / 250 | Step time (ms), peak RAM (KiB), concave fit error (mm), resting drift, sleep time (s) |
| Tier B · Exact-Source Compound Hulls (8 / 16 / 32 hulls) | 10 / 50 / 100 / 250 | Same + offline bake time & `SAGEPHY1` size |
| Tier C1 · Shared `SAGESDF1` + Render Vertex/Edge | 10 / 50 / 100 / 250 | Same + SDF grid memory & resolution tradeoff |
| Tier C2 · Direct `SageRtBvhNode` Tri-vs-Tri / Bullet GImpact | 10 / 50 / 100 | Same — quantifies exact cost & stability ceiling |

Also verify deterministic 180-tick replay hashes and clean inter-object concave
tests (sphere resting inside hollow bowl without floating on hull lid; torus
ring catching and hanging on Suzanne's ear!).

---

### M20 — Three-Tier Fluid & Volumetric Simulation (`sage_fluid`)

Introduce real-time liquid and sparse-grid volumetric fluid simulation behind
pure-C99 pluggable vtables (`SageFluidOps` and `SageVolumePlaybackOps`, matching
M13's `SageRayTracerOps` / `SageDenoiserOps` plugin pattern), coupled directly
to **M14 materials** (IOR, Beer-Lambert absorption, dispersion, density,
Henyey-Greenstein phase `g`, blackbody emission), **M5 `SageWeatherState`**
wind/rain, **M11 `sage_seq`** timeline cutscenes, **M12 `sage_vfx`** buoyancy,
and **M19 `SAGESDF1`** render-mesh colliders (pouring liquids into hollow bowls
and swirling smoke around Suzanne!).

#### Architecture & Licensing Audit

| Candidate | Domain | License | Portability / Core Status |
| --- | --- | --- | --- |
| **SPlisHSPlasH** (`InteractiveComputerGraphics/SPlisHSPlasH`) | 3D SPH/DFSPH/PBF/IISPH **liquids** + rigid-fluid coupling | **MIT** *(audit `extern/` deps)* | Optional C++ plugin on desktop/high-RAM hosts; needs `-fno-exceptions -fno-rtti` check |
| **The Fluid Toy** (`Victor2266/The-Fluid-Toy`) | GPU spatial-hash particle fluids *(Unity 2D reference)* | **MIT** | Algorithmic inspiration — port spatial-hash PBF/SPH into pure C99 + Valhall 8×8 Vulkan Compute for KUMO/mobile |
| **NVIDIA PhysX Flow (`NvFlow`)** (`NVIDIA-Omniverse/PhysX`) | Sparse-grid Eulerian **smoke, fire, steam & gas** (Vulkan / DX12 compute, full GPU source) | **BSD-3-Clause** | Fully compatible with SAGE's permissive core; integrates via `NvFlowContext` over `sage_gpu_vk` |
| **ZibraVDB** (Zibra AI) | Neural-compressed (~97%) **OpenVDB** volumetric playback | **Proprietary / Closed-Source** *(free indie plugins < \$100K; engine SDK requires commercial license)* | **Strict optional opt-in plugin (`-DSAGE_WITH_ZIBRAVDB=ON`)** — kept completely out of open core archives to preserve SAGE Guiding Constraint #2 |
| **OpenVDB / NanoVDB (`SAGEVDB1`)** | Sparse volumetric brick playback fallback | **MPL-2.0** (or clean-room `SAGEVDB1` LZ4/Zstd bricks) | Default always-available open-source cutscene playback path inside `SAGEPAK2` |

> [!IMPORTANT]
> **Liquid vs. Gas split:** NVIDIA Flow (`NvFlow`) excels at *sparse-grid gases*
> (fire, smoke, dust, explosions), not free-surface pouring liquids. Pairing
> `NvFlow` (gas/pyro) with spatial-hash GPU SPH/PBF / `SPlisHSPlasH` (liquids)
> gives complete fluid coverage without misusing either solver.

#### Tier Breakdown

1. **Tier 1 · Low-End & Portable Core (`SAGE_FLUID_TIER_LOW` — Liquids & Lightweight Particles):**
   - Clean-room pure-C99 (`sage_jobs`) + Mali-G610 8×8 Vulkan Compute
     **3D/2D spatial-hash PBF/SPH solver** (inspired by **The Fluid Toy**'s
     compute hashing layout, zero heap churn, strict VRAM cap ≤ 8 MiB on KUMO
     for 4k–32k particles).
   - Optional desktop **SPlisHSPlasH** C++ adapter (`-DSAGE_WITH_SPLISHSPLASH=ON`)
     unlocking DFSPH / IISPH incompressible pressure solvers, viscosity, surface
     tension, and high-accuracy rigid-fluid coupling as the desktop/offline
     liquid reference oracle.
   - Screen-space fluid rendering (bilateral depth-smoothed thickness & normal
     buffers) routed directly into **M16's BTDF refraction + Beer-Lambert
     attenuation pass** using `SAGE_MAT_PRESET_WATER` (or wine, oil, honey,
     molten metal via `SageMaterialDesc`).
2. **Tier 2 · High-Performance Gameplay (`SAGE_FLUID_TIER_GAMEPLAY` — NVIDIA PhysX Flow / `NvFlow`):**
   - Implement a thin `NvFlowContext` bridge over `sage_gpu_vk` (Vulkan 1.2
     compute, shared pooled SSBO/3D sparse tile atlas, explicit pipeline
     barriers, no host readback).
   - Dynamic sparse-block advection, buoyancy, vorticity confinement, combustion
     (temperature → blackbody emission), and **M19 `SAGESDF1` obstacle/emitter
     injection** from moving rigid bodies, vehicles, fires, and destructible
     `sage_vfx` shards.
   - Quarter/half-res adaptive raymarch composite sharing `sage_sky`'s bilateral
     upsample & shadow attenuation (respecting depth buffer & Early-Z).
3. **Tier 3 · Cinematic Cutscenes (`SAGE_FLUID_TIER_CINEMATIC` — ZibraVDB Plugin + Open `SAGEVDB1`):**
   - Pluggable `SageVolumePlaybackOps` vtable integrated as a first-class track
     in **M11 `sage_seq`** (deterministic frame scrub, loop/crossfade, checkpoint
     state serialization, async physical-page streaming via `SAGEPAK2`).
   - **Open core backend (`SAGEVDB1`):** offline `sage_pack` compiler ingesting
     `.vdb` caches into quantized FP16/INT8 sparse 8³ brick pyramids compressed
     with Zstd/LZ4 (~10–20× compression, zero proprietary deps, runs on macOS,
     Linux, Windows, and KUMO).
   - **Optional `ZibraVDB` plugin (`-DSAGE_WITH_ZIBRAVDB=ON`):** drop-in
     GPU neural-decompressed VDB playback behind `SageVolumePlaybackOps` for
     desktop cutscenes when a licensed ZibraVDB SDK is provided locally; never
     referenced by `sage_boundary_check` core archives.

**Exit criterion:** Interactive `sage_fluid_demo` switches smoothly between
Tier 1 (3D PBF/SPH liquid pouring into a hollow render-mesh bowl & over a
jade/glass Suzanne, rendered via M16 BTDF + Beer-Lambert, plus optional
SPlisHSPlasH reference toggle), Tier 2 (`NvFlow` Vulkan sparse fire/smoke
curling around moving colliders in real time at ≥ 60 fps), and Tier 3
(`sage_seq` timeline scrubbing a streamed volumetric explosion cache via
`SAGEVDB1` or optional `ZibraVDB` plugin); all open core archives remain 100%
free of proprietary/exception/RTTI symbols.

---

## 5. Open Design Tradeoffs (Tracked for Later Milestones)

- **Tangent frames in `SAGEMSH2` (M15/M16):** Storing quantized 16-bit SNORM
  tangents (handedness in `w`) adds 8 bytes/vertex to physical pages. Anisotropic
  brushed metals look far cleaner with precomputed MikkTSpace tangents, while
  isotropic meshes can omit them to stay within KUMO's 128 MiB ceiling.
- **Spectral vs RGB dispersion (M16/M18):** M16 raster uses a cheap 3-tap Cauchy
  RGB offset (`656 / 587 / 486 nm`); M18 CUDA/CPU RT can use full hero-wavelength
  sampling (380–780 nm → CIE XYZ → linear sRGB) for physically accurate prisms.
- **Watertightness for M19 SDF & inertia:** Non-manifold / open-shell artist
  meshes (single-sided cloth, leaves, broken rims) require unsigned-distance +
  shell-thickness inflation (or Tier B convex hulls) rather than pure signed
  distance fields.
- **Single-source authoring ergonomics:** Every `SAGEMSH2` asset should let the
  author specify a collision policy (`AUTO_STATIC_EXACT`, `AUTO_DYNAMIC_HULLS`,
  `AUTO_DYNAMIC_SDF`, `AUTO_DYNAMIC_TRI_BVH`, `CONVEX_HULL`) inside the pack
  recipe so gameplay code calls one `sage_phys_body_add_mesh_asset()` API.
- **ZibraVDB license boundary (M20):** ZibraVDB is closed-source commercial
  middleware whose C++ SDK requires a Studio/Enterprise license. Keeping it
  strictly behind an optional CMake flag and `SageVolumePlaybackOps` plugin
  preserves SAGE's permissive open-source core while letting desktop cutscene
  builds use it seamlessly alongside the open `SAGEVDB1` fallback.
- **Fluid viscosity & surface tension parameters (M20):** `SageMaterialDesc`
  already carries `density_kg_m3`, `ior`, `attenuation_color`,
  `attenuation_distance_m`, and `subsurface_anisotropy` (HG `g`). When M20
  begins, add a dedicated `SageFluidMaterialExt` (or `SAGEMTL1` v2 optional
  fields: `dynamic_viscosity_pas`, `surface_tension_npm`, `emission_temp_k`)
  without breaking v1 material blobs.
