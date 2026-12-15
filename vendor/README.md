# Vendored sources

These source snapshots are copied into SAGE without upstream Git history (except
`Jolt/`, which is tracked as a Git submodule). Keep the upstream license files
with their code and update the revision below when refreshing a snapshot.

| Directory | Upstream | Revision | License | Scope |
| --- | --- | --- | --- | --- |
| `eshi/` | <https://github.com/crux161/eshi> | `aefcb49d8c3c601f959ffc9b9e5891749644d35d` | MIT | Runtime |
| `libsumi/` | <https://github.com/crux161/libsumi> | `717a8dcab5bb1786984c80a1d7934fb291908216` | MIT | Runtime |
| `Jolt/` | <https://github.com/jrouwe/JoltPhysics> | `879106b09be5a88bc68a6316ee5acabd5d28934b` (5.7.0, submodule) | MIT | Runtime |
| `bullet3/` | <https://github.com/bulletphysics/bullet3> | `d3afe76132fc76b0f9b2359cbaef47a3766e7fbb` (3.27) | zlib | Runtime (fallback) |
| `miniaudio/` | <https://github.com/mackron/miniaudio> | `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6` (0.11.26) | Public Domain / MIT-0 | Runtime + Host |
| `cgltf/` | <https://github.com/jkuhlmann/cgltf> | `9306d4479d7f975843bd57350a434344c16df28e` (1.9) | MIT | Host (`sage_pack`) |
| `xxhash/` | <https://github.com/Cyan4973/xxHash> | `2ec67caeb18ec15ae60c0853174331089acddfc0` | BSD-2-Clause | Runtime + Host |
| `lz4/` | <https://github.com/lz4/lz4> | `e04b4e2a86fa54aea5f7ac7c24d221be2a2b57ea` | BSD-2-Clause | Runtime (`lz4.c`) + Host (`lz4hc.c`) |
| `zstd/` | <https://github.com/facebook/zstd> | `539a64c423710895e49be290d5aefc384409e137` | BSD-3-Clause | Runtime (`zstddeclib.c`) + Host (`zstd.c`) |
| `qoa/` | <https://github.com/phoboslab/qoa> | `93b0680030d1312e7a2829e53272353cc1de6ece` | MIT | Runtime + Host |
| `meshoptimizer/` | <https://github.com/zeux/meshoptimizer> | `a225a5772c29aef9fc8c182791dcaba048817cf9` | MIT | Runtime (decoders) + Host (full) |
| `bc7enc_rdo/` | <https://github.com/richgel999/bc7enc_rdo> | `b9438627eef73a1157e84201b6fa6eb2ffd6d9f0` | Public Domain / MIT | Host (`sage_pack`) |
| `astc-encoder/` | <https://github.com/ARM-software/astc-encoder> | `81e5c226290870dfdb64dda428837326b7a671f8` | Apache-2.0 | Host (`sage_pack`) |
| `vibrant/` | <https://github.com/crux161/vibrant> | `60efcbbd21765b4cec6baee5c2fa836d0ac1dd7e` (M5) | Apache-2.0 | Runtime (`.vbr` tier-3, `SAGE_ENABLE_VIBRANT`) + Host (`.vbr` cook) |
| `waka/` | local sibling `waka/` (Luau upstream <https://github.com/luau-lang/luau>, react-lua <https://github.com/jsdotlua/react-lua>) | Waka v1.0.0 + U0/U1/Phase3+Shell (`react-ui`, `ui-kit`, `ui-nav`, `ui-motion`, `ui-shell`, `save`, Luau `0.749` `5d0e79e61d11ac01888802afabf2476d4e18a0f4`, react-lua `v17.2.1` `2e652e7ecf269b2611f5b58642c6740fc616f858`) | Apache-2.0 / MIT | Runtime (`Luau.VM`, `Luau.Common`, `waka_rt`) + Host (`libsage_waka_shared`, `fude`, `waka-lsp`) + Pure-Luau UI & Save (`packages/{react-ui,ui-kit,ui-nav,ui-motion,ui-shell,save}`) |
| `raylib/` | <https://github.com/raysan5/raylib> | raylib `6.5-dev` headers copied unmodified: `rcamera.h`, `raymath.h` v2.1 (`src/`), `reasings.h` and raygui `v5.1-dev` `raygui.h` (as bundled in `examples/`); `rlgl`/`rcore` deliberately excluded | zlib (raylib, raygui) / BSD-3-Clause (Robert Penner easing equations in `reasings.h`) | Examples only (`examples/raylib/common` demo harness; never core archives) |

## Notes

### External M20 volume tools (not vendored or linked into core)

`SAGE_BUILD_VDB_IMPORT=ON` builds a separate host executable against OpenVDB.
The qualified local configuration on 2026-12-08 uses OpenVDB **14.0.0**
(Apache-2.0), oneTBB **2023.2.0** (Apache-2.0), and Zstandard **1.6.0**
(the BSD license option), plus platform zlib and C/C++ runtime libraries.
The OpenVDB distribution also supplies BSD notices for its bundled Blosc and
LZ4 components. Its installed license files and the executable's dynamic
dependency list were inspected. Retain all applicable notices if distributing
that executable or bundling its dependencies; this audit does not qualify every
possible system OpenVDB build. The importer is currently built locally and is
not included in the default SDK install.

OpenVDB 14's license is available at
[the pinned upstream LICENSE](https://github.com/AcademySoftwareFoundation/openvdb/blob/v14.0.0/LICENSE).
Older OpenVDB releases must not be assumed to have the same license. The CMake
importer gate requires version 12 or newer with an OpenVDB config package.

`SAGEVDB1` playback and compilation use SAGE's original Apache-2.0 code and
the already recorded BSD LZ4/xxHash dependencies. They do not depend on OpenVDB,
ZibraVDB, or a proprietary decompressor at runtime. ZibraVDB SDK integration is
deferred by user instruction and is not an M20 completion gate.

### Vibrant `.vbr` tier 3 (M20.5)

`vendor/vibrant/` snapshots the Apache-2.0 Vibrant M5 core + Vulkan layers
(`vibrant::core`, `vibrant::vk`, vendored PNanoVDB). SAGE keeps the public
boundary C99: `src/sage_volume_vibrant.cpp` wraps the player as
`SAGE_VOLUME_VIBRANT` playback ops (ranged `SageVolumeSource`/`SageVfs` reads
only, zero stdio) and borrows `SageGpuDevice`'s Vulkan handles via
`sage_gpu_vk_get_interop_info` + `vibrant::vk::Context::initExternal` instead of
creating a second device. The local snapshot carries small documented interop
patches relative to upstream M5:

- `Context::initExternal` adopts borrowed instance/physical/device/queue handles.
- `Renderer`/`HaarDecoder`/`FrameStreamer` accept embedded SPIR-V (compiled by
  `tools/embed_vibrant_shaders.py` into `src/generated/sage_vibrant_spv.h`) so
  the runtime never reads shader files.
- The raymarch pass samples SAGE's scene depth (binding 7) and clips rays at
  opaque geometry; the temporal resolve carries `1 - T` through, and the
  upsample pass optionally writes a full-res RGBA16F premultiplied composite for
  SAGE's fluid compose shader.

`SAGE_ENABLE_VIBRANT` defaults ON only for native desktop builds where the
Vulkan loader is found; KUMO (`aarch64-unknown-kumo`), non-Vulkan and OpenGL
builds compile `src/sage_volume_vibrant_stub.c` and fall back to `SAGEVDB1`.
The host `.vbr` cooker (`sage_vdb_import --volume-format=vbr`, OpenVDB/NanoVDB)
stays out of every runtime archive.

### Vendored-library notes

- **`waka/`** snapshots Waka v1.0.0 (W0–W9 incl. W7 reload/snapshots, W8 LSP/debug/stats, W8b component inheritance, Apache-2.0)
  together with upstream Luau `0.749` (MIT) and its 3 reversible parser-only patches. Per `DR-W-0016`, runtime
  targets (`Luau.Common`, `Luau.VM`, `waka_rt`) build strictly with
  `-fno-exceptions -fno-rtti`, `LUA_USE_LONGJMP=1`, and `-ffp-contract=off`,
  allocating exclusively through `SageAllocator`. Desktop host-only targets
  (`Luau.Ast`, `Luau.Bytecode`, `Luau.Compiler`, `Luau.Config`, `Luau.Analysis`,
  `sage_waka_shared`, `fude`, `waka-lsp`) compile with `-fexceptions -fno-rtti` behind
  exception-catching C99 API boundaries and never link into shipping
  bytecode-only runtimes or cross-built targets.
  SAGE M36 carries local Waka integration extensions: structured C metadata in
  the symbol catalog, generated record/argument descriptors and the bounded
  native-record bridge, plus rejection of non-undoable writes inside a
  transaction. These changes are outside upstream Luau sources. See
  `docs/SAGE_SCRIPTING_CONTRACT.md` and the M36 integration tests before syncing
  another Waka snapshot over them.
- **`Jolt/`** is tracked as a Git submodule and is SAGE's default physics backend
  (`SAGE_PHYSICS_BACKEND=JOLT`, built with exceptions, RTTI, object stream, debug
  renderer, profiler, and GPU compute backends disabled). `bullet3/` remains
  available as a compile-time fallback (`-DSAGE_PHYSICS_BACKEND=BULLET`).
- **`miniaudio/`** contains `miniaudio.h`, `LICENSE`, and a small `miniaudio.c`
  translation unit. On desktop targets it builds with native OS audio backends;
  on KUMO / NIMBUS (`CMAKE_SYSTEM_NAME=Generic` or `-DSAGE_MINIAUDIO_NO_DEVICE_IO=ON`),
  it defines `MA_NO_DEVICE_IO`, `MA_NO_RUNTIME_LINKING`, and `MA_NO_THREADING` so
  its decoders, resamplers, and node graph compile cleanly against `relibc`.
- **`zstd/`** contains upstream's official single-file amalgamations generated
  via `build/single_file_libs/create_single_file_decoder.sh` (`zstddeclib.c`,
  linked into runtime targets including KUMO `relibc`) and
  `create_single_file_library.sh` (`zstd.c`, linked only into host `sage_pack`).
- **`lz4/`** splits runtime block decompression (`sage_lz4` -> `lz4.c`) from
  offline high-compression packing (`sage_lz4_hc` -> `lz4hc.c`, host only).
- **`xxhash/`** (`xxhash.h`) and **`qoa/`** (`qoa.h`) are header-only pure-C99
  libraries usable across desktop and KUMO `relibc` with zero OS dependencies.
- **`meshoptimizer/`** splits into `sage_meshopt_dec` (minimal `-fno-exceptions
  -fno-rtti` runtime vertex/index/meshlet decoder) and `sage_meshopt` (full
  offline vertex-cache, overdraw, LOD simplifier, and meshlet builder for
  `sage_pack`).
- **`bc7enc_rdo/`** contains the C++ RDO BC1–BC7 encoder/decoder library
  sources (including its bundled `lodepng` [zlib] and `miniz.h` [MIT] helpers
  required by `utils.cpp`, excluding `ispc.exe` and test drivers) and is built
  only on host toolchains for `sage_pack`.
- **`astc-encoder/`** contains only the core `Source/astcenc*.{h,cpp}` library
  sources (no CLI, fuzzers, or test harnesses) and is built only on host
  toolchains for `sage_pack`.
- **`bullet3/`** is intentionally limited to `src/LinearMath`,
  `src/BulletCollision`, `src/BulletDynamics`, and the `btBulletCollisionCommon.h`
  and `btBulletDynamicsCommon.h` umbrella headers.
- **`eshi/`** expects `libsumi` at `../libsumi`.
