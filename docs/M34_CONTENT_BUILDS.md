# M34 reproducible content builds

`tools/sage_build.py` (also installed as `bin/sage_build.py`) is a Python 3.10+
standard-library host service around the existing S2/S4 `sage_pack` cooker.
It adds manifests, dependency explanations, stable identities, local/shared
SHA-256 caches, private input snapshots and bounded process workers. There are
no new runtime dependencies or pack-format changes. The established direct
`libsage_pack` APIs, codec implementations and Waka digest generator remain in use.

## A first build

Create a project-relative manifest, for example `content/manifest.json`:

```json
{
  "version": 1,
  "target": "desktop-vulkan",
  "assets": [
    {
      "id": "b851c66448ce4fe9972f2739cfac08a0",
      "path": "config/tuning",
      "importer": "schema",
      "source": "tuning.ini",
      "validators": {"min_source_bytes": 1, "max_artifact_bytes": 1048576}
    }
  ]
}
```

IDs are persistent, nonzero 128-bit values represented by 32 lowercase hex digits.
Generate one with `python3 -c 'import uuid; print(uuid.uuid4().hex)'`, commit it with
the manifest and retain it across source/virtual-path moves. Do not derive it from
a path or regenerate it on reimport. Virtual paths are unique, lowercase ASCII,
at most 63 bytes, with normalized `/` separators. Source paths are normalized
project-relative paths; missing files, escaping symlinks, unknown fields, duplicate
JSON keys, duplicate IDs/paths and asset dependency cycles fail before cooking.
The default project root is the manifest directory; `--root` can override it.

```sh
python3 tools/sage_build.py pin --packer build/sage_pack \
  --glslc /path/to/pinned/glslc --name studio-host-tools-v1 \
  --output content/toolchain.lock.json
python3 tools/sage_build.py plan content/manifest.json \
  --lock content/toolchain.lock.json --packer build/sage_pack \
  --glslc /path/to/pinned/glslc --output build/content-plan.json
python3 tools/sage_build.py build content/manifest.json \
  --lock content/toolchain.lock.json --packer build/sage_pack \
  --glslc /path/to/pinned/glslc --cache build/content-cache \
  --shared-cache /path/to/team-cache --jobs 8 \
  --output build/game.sagepack --receipt build/game-receipt.json \
  --report build/game-build-report.json
```

`pin` is an explicit toolchain change. Distribute the exact pinned cooker binary,
driver and optional shader compiler; commit the lock. A changed tool binary, driver or adjacent M35 `sage_scene.py` compiler fails
verification until explicitly repinned. For distribution, pin the
installed/relocated SDK tools: installation changes native loader paths and may
change the executable hash relative to a development build. Shader-free projects
can omit `--glslc` at pin and build time. `--offline` avoids shared-cache access and permits
local cooking. `--cache-only` fails on a miss, useful for coordinator assembly.
`--previous <plan-or-receipt.json>` produces explanations naming changed inputs,
dependency keys, settings, identity/path, toolchain or target, plus removed assets.

## Import and dependency contract

Supported manifest importers are `blob`, `schema`, `script` (already compiled
SAGEWAK1), `texture`, `mesh`, `material`, `shader` and M35 `scene`. Other existing packer APIs
remain callable directly; arbitrary commands, dynamically loaded plugins, DCC
programs and downloaded compilers cannot be injected through a manifest.

Each asset may declare `inputs` (additional relative files) and `depends` (asset
IDs). The service discovers glTF/GLB external buffers and images and recursively
scans literal quoted local shader includes. Data URIs remain embedded inputs.
Missing references name the input or asset ID. Macro/angle includes, preprocessor
line splicing and remote glTF URIs require an adapter; all literal includes are
conservatively tracked, including inactive conditional branches. Manifest shader
compilation uses subprocess argument arrays and relative source names, never shell
commands. Shader fallback sources are stored as supplied, just as in S2; they
must be usable by the intended runtime compiler.

Asset dependency edges describe invalidation and final-pack references. They do
not run generators or feed another asset's cooked bytes into an importer. A source
change affects every asset reading that source and their reverse dependency
closure. Content, not timestamps, drives invalidation. A byte-identical touch does
not recook. An unchanged asset outside that closure keeps its key and artifact.
Missing fallback variants for `desktop-gl`/`android-gles` fail during planning.
Target names partition keys; the existing multi-representation texture/shader pack
formats remain unchanged. This is not native validation of those target devices.

Import conversion policies are explicit and included in the recipe:

| Importer | Required settings and behavior |
| --- | --- |
| `mesh` | `coordinates: "gltf-rh-y-up-mesh-local"`, `units_to_meters: 0.01` (example), `skeleton: "reject"`, `materials: "preserve-indices"`, `color: "linear-factors"`. glTF 2.0 triangle geometry in mesh-local RH/Y-up coordinates; positive uniform scale converts positions/bounds into meters. Material indices and linear factors are retained. Nodes are not scene-flattened. Skins, animations and morph targets fail instead of being silently discarded. |
| `texture` | `color: "preserve-encoded"`, `mips: "encoded-box"`. Existing RGBA8/ASTC/BC7 path retains encoded samples and filters in encoded space. No gamma conversion or automatic normal-map recognition is implied. Author/export linear or encoded data deliberately. HDR-to-RGBA8 behavior remains the existing LDR path; use specialized existing IBL APIs for HDR lighting. |
| `material` | `model: "gltf-metallic-roughness"`, `color: "linear-factors"`. Existing glTF/KHR material extraction or `.mat.ini` SAGEMTL1 conversion. This does not infer or compile arbitrary DCC shader graphs. |
| `shader` | `stage: "vert"`, `"frag"`, `"comp"` or `"comp_rq"`; optional `glsl330`/`essl310` relative files. Pinned glslc uses the existing S2 optimization/FP16 and Vulkan target flags. |
| Other supported importers | No settings. Typed schema validation and native codec checks remain in the existing cooker. |

Validators support integer `min_source_bytes`, `max_source_bytes`,
`max_artifact_bytes` and an exact `source_sha256`. Native glTF structural validation,
nonfinite/overflowing positions, shader SPIR-V headers, schema/script containers,
and codec failures are checked on the import paths. Cached SAGEPAK2 import checks
bounds, exact stream sizes, compression codecs, chunk XXH32 and entry XXH64,
path hashes, persistent GUIDs and archive metadata. This validates the pack envelope
and cooked bytes, not every possible semantic defect in arbitrary source art.

The additive C99 host APIs are `sage_pack_set_asset_guid`,
`sage_pack_set_mesh_units`, `sage_pack_add_shader_binary`, `sage_pack_add_cooked`
and `sage_pack_validate`. A cooked import requires a non-patch TRG2 archive and is
transactional on parse failure; duplicate paths or GUIDs fail at build time. A
single imported archive is limited to 1 GiB on disk and decoded payload. The Waka
asset digest now uses explicit registered GUIDs. Legacy callers retain deterministic
vpath-derived GUIDs. GUID persistence requires the trailer; stripping it loses
rename-independent lookup. Runtime source layouts and SAGEPAK2 stay compatible.
Virtual-path moves are applied by rebuilding the full final pack. Existing S2 delta
patches do not acquire rename tombstones or live reference rebinding in M34.

## Cache, cancellation and distributed workers

A recipe contains source/extra-input SHA-256 values, importer/settings/validators,
target, pinned toolchain, persistent ID, virtual path and dependency keys. Canonical
sorted JSON is hashed to select `entries/<prefix>/<key>/`. That immutable directory
contains `artifact.sagepack` and `record.json`; the latter binds the full recipe,
artifact SHA-256 and byte size. Readers verify the recipe, digest, size, type, path
and GUID; final native assembly fully decodes/checks all streams. Recipe keys are
content-addressed inputs; artifact digests address the resulting bytes. The old
S2 mtime/XXH cache is not used by this service.

Writers stage unique directories, sync complete files and atomically rename them
into place. Concurrent duplicate work is allowed; differing bytes for the same
recipe produce a reproducibility error. Corrupt/incomplete entries move to uniquely
named quarantine directories and recook (or refill from shared cache). Interrupted
staging directories never count as hits. There are no persistent worker locks to
strand. Quarantine and abandoned `.pending-*` directories can be deleted when no
builders are running; automatic quota management/garbage collection is deferred.
Use a filesystem providing atomic directory rename, coherent reads and fsync;
network filesystems with weaker semantics are not qualified.
Configure a trusted shared root with a common writable build group (or inherited
ACL on Windows). New POSIX shared directories use SGID/group write, and published
immutable entries/files are group-readable; local cache staging remains private.
Existing roots/directories retain the administrator's permissions and need group
write/traverse permissions for additional builders. Cross-user ACL behavior still
needs qualification on the deployed filesystem.

Workers copy only their input closure into a private snapshot and check its hashes.
All source hashes and tool pins are rechecked before assembly. Active source edits
fail the build rather than publish a successful mixed revision. Final packs and
JSON files replace their destinations atomically; receipts contain the final pack
hash so a consumer can reject a stale receipt after interruption between the two
replacements. The pack and receipt are not a multi-file transaction. Outputs cannot
overwrite inputs, manifests, locks or tools. A failed/cancelled worker leaves the
old final pack in place and completed cache entries available for reuse.

`--jobs` is bounded to 1–64 simultaneous worker processes; nested native cooking
uses one worker. Each tool invocation has a `--timeout` (default 300 seconds).
SIGINT/SIGTERM cancel active POSIX worker process groups and return 130. Filesystem
calls themselves are subject to the filesystem's availability semantics. Windows
child-process and network-filesystem cancellation still need platform qualification.

Distribute the same manifest, source snapshot and pinned tool bundle to workers:

```sh
# Worker 0; worker 1 uses --shard 1/2 and a separate local cache.
python3 tools/sage_build.py build content/manifest.json \
  --lock content/toolchain.lock.json --packer build/sage_pack \
  --glslc /path/to/pinned/glslc --cache build/worker0-cache \
  --shared-cache /path/to/team-cache --cook-only --shard 0/2 \
  --receipt build/worker0-receipt.json --jobs 8
# After all workers complete, assemble from the shared results:
python3 tools/sage_build.py build content/manifest.json \
  --lock content/toolchain.lock.json --packer build/sage_pack \
  --glslc /path/to/pinned/glslc --cache build/coordinator-cache \
  --shared-cache /path/to/team-cache --cache-only \
  --output build/game.sagepack --receipt build/game-receipt.json
```

Assignment is recipe-key modulo shard count. A worker may have no assigned jobs.
Missing results cause coordinator cache misses; repeated workers safely reuse
results. This is headless distributed filesystem cooking, including shader jobs;
there is no remote execution daemon, cloud transport, task lease server, credential
manager or cluster autoscaler. Shared caches and tool bundles are trusted build
infrastructure. Hashes detect accidental damage, not an attacker who can replace
both a cache record and its artifact.

## Reproducibility and workflow comparison

Required equality covers cooked per-asset packs, final packs and canonical receipts
for the same source snapshot, manifest, target and exact pinned tool bundle on a
compatible host ABI. Reports deliberately contain observed timings/cache-hit
counts and are not byte-reproducible artifacts. Receipts exclude absolute checkout,
cache and output locations, mtimes and execution order. Renaming a source or virtual
path changes its recipe; its explicit ID remains stable. Tool changes invalidate
all affected recipes and require repinning. There is no byte-identity promise
across unrelated compiler, codec, CPU floating-point, dynamic system-library or
operating-system versions. The pin hashes the executables/driver, not an entire
OS image or dynamic dependency closure. Package and qualify that environment for
cross-machine delivery; do not repin independently rebuilt binaries and call them
the same toolchain.

Epic's [DDC workflow](https://dev.epicgames.com/documentation/en-us/unreal-engine/using-derived-data-cache-in-unreal-engine)
searches a local/shared hierarchy and promotes found results locally. M34 supports
that basic disposable-derived-data workflow with integrity checks and reproducible
receipts. Epic also documents Zen server, PAK and authenticated cloud storage
backends; those services, asynchronous remote transport, editor integration and
cache garbage collection are outside this implementation. This comparison describes
workflow scope, not engine parity or a comparative performance result.

Host-only adapter evaluation (upstream descriptions/licenses checked 2026-12-14):

| Candidate | Potential role and decision |
| --- | --- |
| [OpenUSD](https://openusd.org/release/intro.html) | Scene composition, variants and interchange warrant a separate host exporter into the glTF/manifest baseline. Current [upstream license bundle](https://raw.githubusercontent.com/PixarAnimationStudios/OpenUSD/release/LICENSE.txt) uses TOST 1.0 and includes third-party notices. No USD dependency or redistribution is added; pin/review an exact release and its transitive licenses before an adapter ships. |
| [Alembic](https://www.alembic.io/) | Baked animated geometry suits a later geometry-cache adapter, not skeleton/rig conversion. [Upstream license](https://raw.githubusercontent.com/alembic/alembic/master/LICENSE.txt) identifies BSD 3-Clause terms. No Alembic runtime or importer is added; time sampling/topology/material binding need a defined output contract first. |
| [Assimp](https://www.assimp.org/) and DCC exporters | Broad format import is a host bridge option. Its site identifies BSD licensing, but an exact version, enabled format plugins and exporter/tool licenses still need review. Prefer an explicit offline export into glTF with recorded settings; do not load DCC plugins into the runtime or claim lossless arbitrary-material conversion. |

## Validation and remaining qualification

Run `ctest --test-dir build -R sage_m34 --output-on-failure`. The Python integration
gate uses the actual native cooker and tests independent roots/caches, unchanged
mtime edits, reverse-closure invalidation, missing references/cycles, concurrent
builders, shard assembly, offline reuse, corrupt/interrupted caches, cancellation,
renames, shader includes, native malformed-pack rejection and validators. The C++
gate mounts the assembled archive through the runtime, resolves explicit GUIDs,
checks centimeter-to-meter geometry/bounds, material preservation, Waka digest IDs,
transactional registration failure and duplicate identity rejection.

`python3 tools/sage_build_bench.py --out build/m34-benchmark --packer build/sage_pack
--glslc /path/to/pinned/glslc --assets 4096 --jobs 8` generates a declared synthetic
mixed project and records cold, warm, independent-clean-root and single-source
iteration measurements with tool hashes and workload counts. It checks exact
artifact/receipt equality and a three-asset edit closure. It does not represent an
artist-authored shipping project or a second physical machine. Cross-machine,
Linux/Windows, remote storage and production content qualification remain open.
