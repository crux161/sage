# Qualification evidence (M31)

`capabilities.json` inventories the installed public SDK and feature/backend/platform
combinations. Its implementation states describe source integration. Run reports add
revision-specific validation, native execution, limits, artifact hashes and gaps.
Production qualification is never inferred from a host test or a fallback backend.
Historical milestone evidence stays in `docs/ROADMAP.md`; the ledger audits its scope.

From a clean checkout with the Jolt submodule initialized:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSAGE_BUILD_SDL3_DEMO=OFF -DSAGE_BUILD_SDL3_AUDIO=OFF -DSAGE_ENABLE_VIBRANT=OFF
cmake --build build -j 4
python3 tools/sage_qualify.py validate
python3 tools/sage_qualify.py run --build build --out build/qualification
```

Use `--require-backend vulkan` for an API-native Vulkan gate. If the requested
backend cannot execute, it is unverified; a fallback cannot satisfy that gate.
Vulkan software devices establish API behavior, not physical GPU performance.
Reports record native vendor/device/driver property integers. Driver version
encoding is vendor specific; the OS or device name cannot identify a driver.
Configure again after a commit: a probe stamped with another revision is rejected.
An output directory must be empty. `--allow-dirty` retains development measurements
but leaves every feature/platform revision qualification unverified.

The runner writes `report.json`, `repro.json`, `artifacts.json`, CTest JUnit, child
stdout/stderr, raw RGBA images, per-frame timings and Chrome Trace JSON. Artifact
hashes cover logs and captures; reproduction records include the exact executable
hash, source revision/status/diff hash, input recipes, seed, commands and compiler.
Share the entire output directory. Nothing is uploaded by the local runner.

The native fixture is deliberately small: a 32x32 offscreen clear/readback, 128
deterministic CPU job outputs, memory-VFS asset loads and a cooked Pong pack played
headlessly. Same-backend replay and cross-backend image tolerance are separate
checks. First-frame timing starts with empty engine asset residency; OS caches are
not flushed. Warm-frame p50/p95/p99, hitches, first-frame latency, owned allocation
peak, RHI resource peak, process peak RSS and recorder internal timing are reported.
These measurements qualify this fixture and profile only. They are not a game,
render-quality, general loading-time, or engine-wide performance comparison.

Seeded allocation failure, tracked leak, VFS read failure, corrupt pack,
post-submit error, image mutation, behavior mutation and hitch must be detected.
The submission seed executes a real safe submission and then returns an error;
native device loss and recovery remain unverified. Missing/unrun/skipped tests
cannot promote features. Detector-policy tests also exercise false-green inputs.

Use separate sanitizer builds; instrumentation changes timing and memory behavior:

```sh
CC=clang CXX=clang++ cmake -S . -B build-asan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSAGE_SANITIZER=address,undefined \
  -DSAGE_BUILD_SDL3_DEMO=OFF -DSAGE_BUILD_SDL3_AUDIO=OFF -DSAGE_ENABLE_VIBRANT=OFF
cmake --build build-asan --target sage_qualify_probe sage_m31_test sage_player -j 4
python3 tools/sage_qualify.py run --build build-asan --out build-asan/qualification \
  --ctest-regex 'sage_m31_test|sage_qualification_policy_test' --require-sanitizer \
  --symbolizer /path/to/llvm-symbolizer
```

Repeat with `SAGE_SANITIZER=thread` for the concurrent trace/job/VFS test and isolated
race seed. ASan/UBSan crash and heap seeds execute only in child processes; a crash
diagnosis must include a source line. Core dumps are disabled in the probe.
The runner records supported sanitizer diagnoses separately from unavailable ones.
Leak qualification here covers allocations using the ownership wrapper. LeakSanitizer
is disabled in diagnostic children for portability; vendor/OS leaks need additional
platform tooling. A missing sanitizer diagnosis fails its required gate.

For parser fuzzing, use native Clang, `SAGE_SANITIZER=address,undefined` and
`SAGE_BUILD_FUZZERS=ON`. All compiled parsers receive coverage instrumentation:

```sh
cmake -S . -B build-asan -DSAGE_BUILD_FUZZERS=ON
cmake --build build-asan --target sage_formats_fuzz sage_qualify_probe -j 4
build-asan/sage_qualify_probe --make-fuzz-corpus=build-asan/corpus
build-asan/sage_formats_fuzz build-asan/corpus -seed=1337 -runs=20000 -max_len=65536 \
  -timeout=5 -rss_limit_mb=1024 -artifact_prefix=build-asan/
```

The corpus contains original valid SAGEBIN1, SAGEFLD1, SAGESWE1, SAGEVDB1 and
SAGEPAK2 data. Owning parser allocations share an 8 MiB budget. This bounded smoke
run is not exhaustive security qualification. Keep new crashing inputs as regressions.

`.github/workflows/qualification.yml` runs GCC/Clang host builds, Linux software
Vulkan, separate sanitizer jobs, packaged-player checks and fuzzing. Artifacts are
retained even on failures. A checked-in workflow is a recipe; only actual run
artifacts establish execution. `device_lab.json` lists physical targets and gaps.
Windows, physical KUMO/REF_HIGH, consoles and native loss recovery remain unverified
until their own runs exist. Cross-compilation alone cannot promote those rows.

## Runtime tracing

Include `sage_trace.h` and link `SAGE::sage_trace`. Supply a monotonic nanosecond
clock and bounded capacity, then bind the borrowed collector while subsystems are
idle. `sage_app_set_trace` binds its jobs/profiler/VFS/GPU; bind separately owned
asset managers explicitly. Unbind everything before destroying the collector.
The clock and host lock/thread-ID callbacks must not allocate, recurse into the
collector or acquire locks that invert engine lock order. On pthread targets the
collector can supply its own mutex/thread registry; other concurrent hosts supply
both lock callbacks and unique live-thread IDs.

CPU, job, VFS, synchronous/asynchronous asset, shader-create and RHI providers
propagate causal IDs and result codes. Network is a host-supplied event category,
not an implemented engine transport. Vulkan GPU duration counters use actual
completed timestamp queries; CPU timing fallbacks are excluded. Their observation
anchor has unknown GPU/CPU clock uncertainty (`UINT64_MAX`), and can observe a prior
presented frame. It does not establish calibrated GPU start/end timestamps.

The ring reports overwritten events, exhausted lanes, truncated labels, clock
anomalies and internal recorder time. Storage is preallocated; scopes obey LIFO on
their originating thread. Export after workers finish. Ownership wrappers report
tracked live/peak bytes and allocation ordinals, and reject destruction with live
blocks. Counters exclude unwrapped vendor allocations, allocator header overhead,
OS-wide GPU residency and driver allocations. Keep the wrapped allocator's owner
alive through all frees. Wrappers preserve underlying allocator thread-safety rules.

## Matched comparison protocol

`scenes/courtyard.json` is an original CC0 procedural source recipe, with a fixed
camera, output size and disclosures. External-engine adapters and captures are
unverified. It is separate from the 32x32 runtime diagnostic fixture.

`comparison.json` requires pinned engine/tools/source, source/camera hashes,
hardware/driver/output identity, quality settings and feature differences, frame
samples, cold/warm loading, memory, visual/temporal errors and creator task timings.
Record optimization minutes for each engine, unsuccessful tasks and failures.
Camera hashes use UTF-8 JSON with sorted keys and separators `(',', ':')`; scene
hashes use exact recipe file bytes. `artifacts` maps paths relative to the report to
SHA256 hashes. The validator checks those files rather than trusting artifact labels:

```sh
python3 tools/sage_qualify.py compare sage-run.json external-run.json
```

Absent reports remain unverified. Matched inputs do not establish visual parity or
production suitability, and imported report data is never executed. Publish raw
evidence and uncertainty alongside any comparison conclusions.
