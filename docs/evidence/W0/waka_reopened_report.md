# W0 reopened evaluation — 2026-12-10

Status: **In progress; desktop build gates pass, adoption pending.**
[DR-W-0016](../../../decisions/DR-W-0016.md) records the explicitly approved
host/runtime exception split and the subsequent direction that KUMO
development integration is nonblocking. The prior failure remains in
the parent directory as historical evidence.

## Build and ABI results

macOS arm64, AppleClang 21.0.0, CMake 4.5.1, Release `-O3 -DNDEBUG`, Luau
0.749 (`5d0e79e61d11ac01888802afabf2476d4e18a0f4`), upstream snapshot unchanged.

- Native desktop profile: **8/8 tests pass** ([tests.log](tests.log)).
- Bytecode-only desktop profile: **5/5 tests pass**
  ([runtime-only-tests.log](runtime-only-tests.log)).
- `waka_rt`, Luau.VM and Common archive symbols are free of EH, RTTI,
  iostream initialization, compiler/analyzer and SAGE/editor references.
  Compile-command checks verify runtime no-exceptions and per-target host
  exceptions, preserving `-fno-rtti`, `-ffp-contract=off` and `LUA_USE_LONGJMP=1`.
- Host shared library exports only three C functions
  ([exports](host-exports.log)). Actual C99 callers test successful compilation,
  invalid source, valid/invalid types, invalid arguments, and exception
  translation through both compiler and analyzer. The shared guard also tests
  standard and nonstandard C++ exceptions. No exception crosses the C API.
- `lua_error` inside nested `lua_pcall` is recovered 1,000 times, checking the
  error string, result and clean stack. The test is compiled as C, linked only
  to the exception-free VM/Common libraries.
- Null-host test: actual precompiled bytecode, 40 leak-free create/run/destroy
  cycles, creation failure under a tiny cap, manual clock, wait signals,
  nested mock savepoint rollback and deferred-effect commit. Optional host
  services use nullable tables. Scheduling/transaction execution in scripts
  remains W3/W6 work; this is the W0 hosting harness.
- The comparison executable additionally creates a Waka VM using the actual
  `sage_allocator_default()` callbacks; SAGE never links into `waka_rt`.

AppleClang 21's assert-only unused variables in upstream Analysis require a
target-local `-Wno-unused-but-set-variable`, analogous to upstream's GCC
unused-variable accommodation. Other warnings remain errors; the pin is
unmodified. Upstream's C-linkage macro is adapted for C consumers using a
CMake language expression. Runtime exception gates are unchanged.

## Baseline measurements

Native medians of nine process runs; raw samples and all archive sizes are in
[native-samples.csv](native-samples.csv) and [measurements.json](measurements.json).
Both VMs use matching Release optimization settings. M11 is compiled from the
unchanged SAGE source at repository HEAD
`f0e326f934f42326e2abebdefd003a8d5e6cf0b8`, rather than its existing differently
optimized build. SAGE is an optional benchmark-only source input.

| Measurement | Luau | M11 `sage_script` |
| --- | ---: | ---: |
| Branch/string/native workload, ns per native dispatch | 15.6 | 125.2 |
| Fiber wake, ns per fiber (32-fiber batch) | 31.25 | 31.25 |
| Bytes per fiber | 511 incremental | 14,064 in preallocated slots |
| Compile + load/init, ns | 8,120 | 2,130 |
| Precompiled load/init only, ns | 730 | Not exposed separately |

The workload branches 10,000 times, dispatches alternating string arguments,
and verifies 10,000 calls and checksum 1,050,000. A second workload yields and
wakes 32 fibers, verifying 32 native calls. Luau uses raw coroutine resumes;
M11 uses its full scheduler. These are baseline costs, not Waka W3 scheduler
or mission-demo parity claims. Luau incremental fiber memory is measured after
GC with GC paused; M11 preallocates all 32 slots (474,424-byte VM). Those
allocation models differ. Wake times are coarse and noisy at this batch size.

Unstripped native VM archive: 478,288 B; Waka C wrapper: 2,696 B; Common:
14,184 B. Host shared library including actual Analysis: 6,045,696 B, versus
28,042,792 B for the unstripped Analysis archive. Shared-library load median:
596,500 ns across nine fresh Python processes. That measures `ctypes.CDLL`
with warm OS file cache, not cold boot or a full analysis request. Analysis
has no runtime-archive dependency in the reverse direction.

Provisional W3 desktop reference budgets on this host: mission/native workload
≤ 2× this baseline (31.2 ns/native), wake ≤ 2× (62.5 ns/fiber); host library
≤ 10 MiB and warm-cache load ≤ 10 ms. They are reference-host budgets, not
portable CI thresholds. Revisit the wake benchmark's batch size when W3's
scheduler exists. KUMO performance budgets are deferred by user direction.

## Initial KUMO evidence (nonblocking)

SDK `nimbus-sdk-0.1.0+abi5-macos-arm64-g4fec97711849`, Clang 22.1.8, AArch64
`relibc`, QEMU cortex-a72. Initial cross-build and archive/policy checks passed
([boundary log](kumo-boundary.log)). QEMU returned an authenticated launcher
exit status 0 for [longjmp](kumo-longjmp.log),
[null-host bytecode](kumo-null-host.log), and [baseline](kumo-baseline.log).
These precede the final native-only nullable-table/mock-transaction refinements;
no claim is made that the final source revision was requalified on KUMO.

Initial QEMU workload: Luau 341.9 ns/native vs M11 1,091.4; coroutine wake
5,844 ns vs M11 562.5. Luau precompiled load/init 63,300 ns vs M11 compile +
load/init 41,510 ns. There is no compiler inside the KUMO Waka runtime;
these load measurements intentionally describe different operations. QEMU
timings are one exploratory run and are not hardware performance claims.

The SDK launcher initially could not rewrite its read-only copied initrd.
`scripts/run_kumo.py` makes only disposable initrd/config copies writable and
removes the stale compressed-initrd preference. The SDK and kernel are not
modified. No further KUMO work is required to proceed with desktop development.

## Reproduction

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 6
ctest --test-dir build --output-on-failure
cmake -S . -B build-runtime -DCMAKE_BUILD_TYPE=Release -DWAKA_BUILD_HOST=OFF
cmake --build build-runtime --parallel 6
ctest --test-dir build-runtime --output-on-failure
# Optional baseline (source tree only; no SAGE build required):
cmake -S . -B build -DWAKA_SAGE_ROOT=/absolute/path/to/sage
cmake --build build --parallel 6
python3 scripts/measure_w0.py
```

Optional KUMO initial smoke reproduction uses the SDK toolchain, host tools
OFF, and `scripts/run_kumo.py --sdk /path/to/sdk build-kumo/vm_unwind`.
It is deliberately outside required desktop CI.

## Adoption checklist

- W0.1/2: local bootstrap, license, CI matrix, labels manifest, pin/update
  policy and integrity verification present. No remote/hosted labels yet.
- W0.3/4/5: desktop build, boundary, C ABI containment, allocator/null-host
  and shared-Analysis feasibility evidence present. Initial KUMO smoke retained.
- W0.6: exploratory baseline recorded; W3 scheduler, workload parity and stable
  performance regression automation remain later qualification work.
- W0.7: amendment accepted; adoption recommendation is **proceed to external
  review**, not an assertion that review occurred. No technical build blocker
  remains on desktop. Retain M11 until W3 behavior parity as required by SEED.
  A [concrete adoption review draft](../../../decisions/DR-W-0001-adoption-review.md)
  is prepared for that review.
- W0.8 and successful milestone closure: **pending outside review, hosted CI
  execution and SAGE decision-record merge/adoption bookkeeping**. No adoption
  PR or SAGE edits have been made, and W1 has not started.

This local repository has no remote. Publishing a remote, selecting an outside
reviewer, recording that review and merging into SAGE remain owner actions;
no hosted result or review approval is fabricated here.
