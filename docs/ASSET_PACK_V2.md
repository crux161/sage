# SAGE Asset Packing & Streaming Architecture v2 (`SAGEPAK2`)

> **Status:** **Implemented & Verified** (Milestone **M3.5** — verified on macOS
> Apple Silicon across Vulkan 1.2 / OpenGL 3.3 / CPU Ink and live on KUMO
> `aarch64-unknown-kumo` via `nimbus-run`).
>
> **Design provenance:** SAGE's formats are **original, clean-room, and unencumbered**
> (no proprietary archive mimicry, no DRM/obfuscation ciphers). Their layout
> principles are informed by open-source format research archived in
> [resources/REF/](../resources/REF/README.md) — specifically container geometry,
> virtual/physical page splitting, separated mip-streaming texture stores,
> multi-stream audio banks, self-describing binary schemas, and strict VRAM
> budgeting — adapted to SAGE's pure-C99 `relibc`/KUMO and Arm Mali-G610
> (**128 MiB GPU session ceiling**) constraints.

---

## M20 volume payload: `SAGEVDB1` (implemented)

Volume assets use type 13 and one uncompressed physical extent in `SAGEPAK2`.
Individual frames inside that extent are independently LZ4-compressed, allowing
range reads without loading the whole asset. The optional host-only
`sage_vdb_import` compiles an ordered sequence of OpenVDB files; `sage_pack
--volume` then inserts the compiled cache into an archive.

Build with `-DSAGE_BUILD_VDB_IMPORT=ON` and an OpenVDB CMake config package
(version 12 or newer; tested with 14.0.0). OpenVDB and its C++ exception/RTTI
dependencies link only into the importer executable, never the portable runtime
or pack archives. The default build does not require them. Example:

```sh
sage_vdb_import --output smoke.sagevdb --dims 128 128 128 \
  --origin -2 0 -2 --voxel-size 0.03125 --fps 24 \
  --density-max 4 --temperature-max 6500 --encoding fp16 \
  smoke0001.vdb smoke0002.vdb
sage_pack --output smoke.sagepack --volume volumes/smoke smoke.sagevdb
```

Output bounds are
explicit and crop/resample source grids in world space using each grid's own
transform. Grid names default to `density` and `temperature`; override with
`--density-grid`/`--temperature-grid`, or select `--temperature-grid -` for zero
temperature. Channels must be float grids; temperature values must already be
kelvin. Invalid/negative samples fail compilation. Output files must not already
exist. This importer uses OpenVDB's host I/O; capability-scoped playback still
uses `SageVfs` and performs no OpenVDB calls.

All integers and floating-point bit patterns are little-endian. Version 1 has
an 80-byte header followed by one 32-byte directory entry per frame:

| Header offset | Field |
| --- | --- |
| 0 | Eight bytes `SAGEVDB1` |
| 8, 12 | uint32 version (1), encoding flag (1 = unsigned 8-bit; 2 = binary16) |
| 16, 28 | Three uint32 dimensions, uint32 frame count |
| 32, 36, 40 | float32 FPS, density scale, temperature scale |
| 44, 56, 60 | float32 origin[3], voxel size in meters, uint32 mip count |
| 64, 68, 72 | Directory XXH32, header XXH32, eight reserved zero bytes |

Header hashing uses seed zero with its own hash field zeroed. A directory entry
contains uint64 frame offset, uint32 compressed bytes, raw bytes, brick count,
raw-frame XXH32, and eight reserved zero bytes. Frame extents are contiguous and
end exactly at the asset boundary. These checksums detect corruption, not forgery.

Each brick begins with a uint32 key `(mip << 24) | linear_brick_index` and four
reserved zero bytes. Keys are strictly increasing. The payload is 512 voxels in
x-fastest order, each containing interleaved density and temperature channels.
Unsigned 8-bit bricks occupy 1,032 bytes; binary16 bricks occupy 2,056 bytes.
Absent bricks are zero. Binary16 stores nonnegative physical values, requires
both header scales to equal 1, and rejects negative, infinity and NaN encodings.
Unsigned 8-bit samples multiply their respective header scales on decode.

The compiler defaults to unsigned 8-bit. Its FP16 option rounds to nearest with
ties to even, including subnormals, after saturation to the configured channel
maxima (at most 65,504 for FP16). Density mip values average eight children,
including zero outside the domain; temperature uses density-weighted averaging
where density is nonzero. Sample centers are `origin + (index + 0.5) * voxel_size`.

Current compiler limits are 256 voxels per axis, 65,536 frames, at most nine mip
levels and 1 GiB compiled output. It uses dense staging for one frame and its mip
construction. Playback reserves four decoded-frame slots and compressed scratch
at open under a caller budget (32 MiB default); seek allocates no storage and
publishes a new frame pair only after both frames validate. Sampling is trilinear
in space and linear in time. `sage_volume_copy_dense()` exports the currently
published pair at any mip as voxel-centre density/temperature pairs; the
`sage_fluid_render` composite uploads that grid and ray marches it against
renderer depth for Tier 3 playback. These limits are explicit capabilities of
this implementation, not a claim of unrestricted cinematic-volume support.

## 1. Why redesign `SAGEPAK1` → `SAGEPAK2` before M4

M3 shipped a clean, working `SAGEPAK1` archive (`sage_asset` + `sage_pack`) that
proved zero-`fopen` `SageVfs` loading on macOS and KUMO. However, scaling to M4–M12
(3D PBR worlds, volumetric sky/weather timecycles, skeletal animation, radio
audio, and open-world cell streaming within RK3588's 4 GB RAM and KUMO's 128 MiB
GPU budget) exposes six structural limits in v1:

| Limit in `SAGEPAK1` | Real-world consequence at open-world scale | `SAGEPAK2` solution |
| --- | --- | --- |
| Flat TOC with fixed 48-byte inline strings | Wastes RAM on debug paths; truncates deep paths; linear scan | **Hot hash-sorted TOC** (`XXH64`, O(log N) binary search) + optional **cold debug string trailer** |
| Single monolithic LZ4 blob per asset | Loading a texture or mesh forces inflating the entire asset at once | **64 KiB independent chunks** with per-chunk codec (`NONE` / `LZ4` / `ZSTD` / `MESHOPT`) |
| No CPU/GPU memory separation | CPU metadata and bulk GPU buffers share one allocation; hard to evict under 128 MiB | **Virtual vs. Physical page split** (4 KiB-aligned GPU/bulk pages streamed & evicted independently) |
| All texture mips + both RGBA8 & ASTC bundled in one blob | Loading a 2K/4K texture blows the 128 MiB KUMO GPU budget; void-extent ASTC placeholder | **Separated Texture Store (`SAGETEX1`)** with resident mip-tail (`<= 64×64`), streamed high mips, real **ASTC** + **RDO BC1–BC7**, and `sage_pack --budget` |
| Raw 48 kHz float32 PCM audio entries | 10× too large for music, ambience, and radio stations; no seek table or cue markers | **Multi-stream Audio Banks (`SAGEAUD1`)** using **QOA** (3.2 bpp, O(1) slice seeking), loop/headroom metadata, peak envelopes, and beat markers |
| Raw text JSON/config blobs | Runtime parsing overhead and schema drift across milestones | **Typed Binary Schema containers (`SAGEBIN1`)** compiled offline with IFF sections (`DATA`/`SCHM`/`ENUM`/`STRS`/`CHKS`) |

---

## 2. Container Layout (`SAGEPAK2`, `.sagepack`)

All integers are little-endian. All runtime I/O goes strictly through `SageVfs`
(zero `fopen`, zero ambient paths, zero `getenv`).

```text
Offset 0x00   ┌────────────────────────────────────────────────────────────┐
              │ SagePack2Header (64 bytes, 16-byte aligned)                │
              │   magic[8] = "SAGEPAK2", version = 2, flags, archive_id    │
              │   toc_offset, toc_bytes, trailer_offset, trailer_bytes     │
              │   entry_count, chunk_table_count, page_alignment (4096)    │
              ├────────────────────────────────────────────────────────────┤
              │ Hot TOC (single upfront SageVfs read)                      │
              │   1. Sorted XXH64 path hash table (binary-search O(log N)) │
              │   2. Compact entry table (type, flags, virtual/phys spans) │
              │   3. Chunk descriptor table (offset, comp_size, raw_size,  │
              │      codec: NONE|LZ4|ZSTD|MESHOPT, xxh32 checksum)         │
              │   4. Optional linked-pack table (nested sub-packs / stores)│
              ├────────────────────────────────────────────────────────────┤
align(4096)   │ Data Region (Virtual Pages + 4 KiB-aligned Physical Pages) │
              │   - Small CPU/header chunks (LZ4 or Zstd)                  │
              │   - 4 KiB-aligned physical GPU/audio/instance chunks       │
              │   - Nested .sagepack sub-archives (zero-copy VFS sub-slice)│
              ├────────────────────────────────────────────────────────────┤
              │ Cold Debug Trailer (optional; never mapped in release)     │
              │   - UTF-8 path string pool (indexed by entry ordinal)      │
              │   - Source content hashes (for hot-reload & patch verify)  │
              │   - Build tool provenance & budget summary                 │
              └────────────────────────────────────────────────────────────┘
```

### Key container capabilities
- **Zero-copy nested sub-packs:** A world archive can embed per-cell or per-mission
  `.sagepack` entries (`SAGE_ASSET_SUBPACK`) aligned to 4 KiB and mounted via a
  lightweight `SageVfs` sub-range slice without copying payload bytes.
- **Hash-guarded overlay & patch mounts:** Later mounts override earlier mounts by
  `XXH64` path hash. Offline `sage_pack patch` / runtime patch manifests can guard
  every override with `base_xxh64` so mismatched versions fail closed (informed by
  `resources/REF/forge9-docs/docs/mod_format.md` and `resources/REF/vicerpf-docs/`).
- **Per-chunk compression selection:**
  - `SAGE_COMP_NONE`: already-compressed QOA/Opus or direct-DMA pages.
  - `SAGE_COMP_LZ4`: frame-critical streaming chunks (meshes, active cell pages,
    fast-load shaders), packed offline with **LZ4-HC** (`vendor/lz4/`).
  - `SAGE_COMP_ZSTD`: cold assets, binary schemas, shader archives, and RDO BCn /
    ASTC texture chunks (~3× ratio, `vendor/zstd/` using lightweight `zstddeclib.c`
    at runtime).

---

## 3. Virtual vs. Physical Resource Pages

Inspired by `0DRPz` / RAGE resource block maps (`resources/REF/0x52504639/docs/placement-resources.md`),
every complex runtime asset splits cleanly into two address spaces:

1. **Virtual region (CPU-resident):** small headers, bounding boxes, material
   tables, LOD ranges, entity/archetype descriptors, skeleton hierarchy, and
   chunk indices. Kept in process RAM (`SageAllocator`).
2. **Physical region (GPU / streaming bulk, 4 KiB aligned):**
   - Mesh vertex, index, and meshlet buffers (`SAGEMSH2`, compressed with
     `meshoptimizer` + LZ4/Zstd).
   - Dense instanced placement arrays (e.g. `PropInstance` 64 B, `GrassInstance`
     16 B) uploaded straight to GPU storage/instance buffers.
   - High-resolution texture mip chunks (`SAGETEX1`).
   - Compressed audio stream slices (`SAGEAUD1`).

On KUMO (`aarch64-unknown-kumo`), 4 KiB-aligned physical pages allow future
zero-copy VMO mapping and immediate eviction when GPU session usage approaches
`KUMO_GPU_SESSION_BUDGET_BYTES` (128 MiB).

---

## 4. Separated Streaming Texture Store (`SAGETEX1`, `.sagetex`)

Informed by `RDS5`/`ETPF` texture databases (`resources/REF/ttpf-spec/`,
`resources/REF/0x52504639/docs/ttpf-rds5-etpf.md`) and `forge9`'s
`texture_budget.md`:

```text
SAGETEX1 Header (32 B)
  ├─ Descriptor Table (24 B × texture_count, plaintext & resident)
  │    xxh64 name_hash, width, height, depth_or_layers, mip_count,
  │    format (ASTC_4x4 | ASTC_6x6 | BC1 | BC3 | BC4 | BC5 | BC7 | RGBA8 | RGBA16F),
  │    flags (sRGB | cubemap | array | normal_xy),
  │    tail_offset, tail_size, high_mip_first_chunk, high_mip_chunk_count
  ├─ Resident Mip-Tail Block (all mips <= 64×64 packed contiguously)
  │    Loaded once at store mount -> every texture draws immediately, zero stall
  └─ Streamed High-Mip Chunks (4 KiB-aligned, per-mip or per-tile Zstd/LZ4)
       Streamed asynchronously via SageJobPool according to screen coverage
       and active global mip_bias (0..3)
```

### Offline encoding & VRAM budgeting (`sage_pack`)
- **Primary KUMO / Mali-G610 & Apple Silicon target:** real **ASTC 4×4 / 6×6 LDR**
  (and HDR where needed) encoded offline via **`vendor/astc-encoder/`** (Apache-2.0).
- **Desktop Vulkan / GL target:** real **RDO BC1 / BC3 / BC4 / BC5 / BC7** encoded
  offline via **`vendor/bc7enc_rdo/`** (Public Domain / MIT) and compressed with
  **Zstd** (giving RDO supercompression ratios comparable to BCPack without
  proprietary entropy tables).
- **Universal fallback:** mip-tail RGBA8 / ASTC software decode path for Ink CPU
  oracle tests.
- **`sage_pack --budget <pack|store>`:** prints a JSON/table VRAM budget report
  showing resident bytes for `mip_bias = 0, 1, 2, 3` broken down by format,
  flagging if a scene exceeds KUMO's 128 MiB ceiling.

---

## 5. Multi-Stream Seekable Audio Banks (`SAGEAUD1`)

Informed by `ADAT`/`AWC` audio banks (`resources/REF/rpf9-audio-docs/docs/FORMAT.md`):

- Groups related audio assets (SFX bank, vehicle bank, ambient/weather bank,
  radio station bank) into a single pack entry (`SAGE_ASSET_AUDIO_BANK`).
- Header holds a sorted `XXH64` stream ID table and typed sub-chunks per stream:
  - `FMT `: sample rate, channels, frame count, codec (`QOA` | `PCM16` | `F32` | `STREAM_RAW`),
    `loop_begin`, `loop_end`, `headroom_db`.
  - `DATA`: encoded audio payload (default **QOA** via `vendor/qoa/qoa.h` — 3.2 bits/sample,
    ~10× smaller than float32 PCM, fixed 256-frame slices = O(1) exact seeking, pure
    C99, zero heap allocation).
  - `SEEK`: coarse seek index for variable-rate streams (FLAC/MP3/Vorbis via `miniaudio`).
  - `PEAK`: compact RMS/peak envelope (for audio-reactive VFX, ducking, lipsync).
  - `MARK`: bar/beat/cue markers (for M8 quantized music stem transitions & DJ intros).

---

## 6. Typed Binary Schemas (`SAGEBIN1`)

Informed by `PSIN` / `PSO` (`resources/REF/forge9-docs/docs/psin_format.md`):

- Offline `sage_pack` compiles human-authored JSON/TOML configs (weather/timecycle
  curves, vehicle handling, weapon tables, archetype defs, radio schedules, UI
  themes) into an IFF-chunked binary container:
  - `SCHM` — struct layout table (`name_hash`, `layout_signature`, `stride`, member offsets/types)
  - `ENUM` — enum hash → value tables
  - `DATA` — dense little-endian instance blocks (validated against `layout_signature` on load)
  - `STRS` — optional deduplicated string pool
  - `CHKS` — `XXH64` / `CRC32` integrity footer
- Runtime `sage_asset` reads typed structs directly by hash/offset with zero JSON
  or XML parsing in any shipping binary.

---

## 7. Optimized Meshes, LODs & Meshlets (`SAGEMSH2`)

Powered by **`vendor/meshoptimizer/`** (MIT):

- Offline `sage_pack` processes `cgltf` meshes through:
  1. Vertex deduplication (`meshopt_generateVertexRemap`)
  2. Post-transform vertex cache, overdraw, and vertex fetch optimization
  3. Automatic LOD chain generation (`LOD0..LOD3` with target error bounds)
  4. Optional meshlet clustering (`meshopt_buildMeshlets`) for M4/M9 culling
  5. Compact quantized vertex attributes (16-bit SNORM normals/tangents, FP16 UVs)
     + `meshopt_encodeVertexBuffer` / `meshopt_encodeIndexBuffer` in physical pages
- Runtime `sage_asset` decodes physical mesh pages directly into GPU staging
  memory via `meshopt_decodeVertexBuffer` / `meshopt_decodeIndexBuffer` (pure C
  API, `-fno-exceptions -fno-rtti`, `relibc`-safe).

---

## 8. Vendored Dependencies Supporting `SAGEPAK2`

All libraries below are strictly permissive, zero-OS-dependency C/C++, and
recorded in [vendor/README.md](../vendor/README.md):

| Library | License | Scope | Role in `SAGEPAK2` |
| --- | --- | --- | --- |
| `vendor/xxhash/` (`xxhash.h`) | BSD-2-Clause | Runtime + Host | Fast 64-bit path/schema hashing (`XXH64`) & chunk checksums |
| `vendor/lz4/` (`lz4.c`, `lz4hc.c`) | BSD-2-Clause | Runtime (`lz4.c`) + Host (`lz4hc.c`) | Ultra-fast streaming chunk decompression + offline HC packing |
| `vendor/zstd/` (`zstddeclib.c`, `zstd.c`) | BSD-3-Clause | Runtime (`zstddeclib.c`) + Host (`zstd.c`) | High-ratio (~3×) cold chunk, schema, shader, & RDO texture compression |
| `vendor/qoa/` (`qoa.h`) | MIT | Runtime + Host | Tiny C99 O(1)-seekable audio bank codec (~10× smaller than float32 PCM) |
| `vendor/meshoptimizer/` | MIT | Runtime (decoders) + Host (optimizer/LOD/meshlets) | Offline vertex/LOD/meshlet pipeline + fast runtime buffer decode |
| `vendor/bc7enc_rdo/` | Public Domain / MIT | Host (`sage_pack`) only | Offline RDO BC1/BC3/BC4/BC5/BC7 GPU texture compression for desktop |
| `vendor/astc-encoder/` | Apache-2.0 | Host (`sage_pack`) only | Offline real ASTC 4×4/6×6 LDR/HDR encoder for Mali-G610 & Apple Silicon |
