# M36 scripting, typed gameplay graphs and native bindings

M36 selects Waka for gameplay scripting and publishes the separate
[SAGE scripting contract](SAGE_SCRIPTING_CONTRACT.md) for other languages.
The machine-readable [catalog](reference/SAGE_BINDINGS.json) and readable
[reference](reference/SAGE_BINDINGS.md) are generated from the same IDL as the
compiled C thunks. The M36 surface was **63 functions, two records, 11 modules**;
after the M37 MarbleCourse additions (input, camera, render visibility, UI
viewport, body control and contact observation; see `MarbleCourse/README.md`)
the checked-in catalog holds **91 functions, five records, 14 modules**.
The native [Odin package](../bindings/odin/sage.odin) is generated from the C
metadata in `sage.symbols.json`, without parsing C headers.

This is the headless M36 implementation. Lab editor/transport work, Ω12/Ω13
integration and hosted/additional-platform qualification remain open.
Archive inspection confirms exception/RTTI/SDL separation but finds existing
Luau `lbaselib`/`lgcdebug` stdio imports. The stricter DR-W-0016 zero-stdio archive
gate remains open; this pass does not claim it passed. Address/undefined sanitizer
checks also found and fixed an existing out-of-range conversion of negative
floating-point component defaults to an unused unsigned default slot.

Local revisions, test counts, Odin/compiler hashes, SDK hashes and open gates are
recorded in [M36 qualification evidence](../qualification/m36-local-evidence-2026-12-14.json).
The full 75-case suite passed; the final graph/SDK/integration checks passed 9/9,
and address/undefined sanitizer checks passed 3/3. LeakSanitizer is unavailable on
this macOS runtime; the existing tracking allocator lifecycle gate remains active.

## Build and regenerate

```sh
cmake -S . -B build -DSAGE_BUILD_SDL3_DEMO=OFF -DSAGE_ENABLE_VIBRANT=OFF
cmake --build build --target sage_scripting_docs sage_waka_test sage_m36_runner
python3 tools/sage_bindings.py build/generated/waka/sage.symbols.json \
  --json docs/reference/SAGE_BINDINGS.json \
  --markdown docs/reference/SAGE_BINDINGS.md --odin bindings/odin/sage.odin
ctest --test-dir build -R 'sage_waka_test|sage_m36_' --output-on-failure
```

The export/graph tools use Python 3.9+ standard library. Host tools and the SDK
include them; shipping VMs acquire no Python/compiler dependency. SDK paths are
`share/sage/scripting/`, with catalogs under `reference/`, Odin under `odin/`
and the runnable source examples under `examples/`. Native adapters are declared
in installed `include/sage/sage_waka_bindings.h`.

## Gameplay graph format 1

`tools/sage_graph.py` compiles versioned JSON to deterministic typed Waka and a
JSON node map. It supports functions/subgraphs, typed parameters/returns,
literals, native calls, record construction/field reads, comparisons, nullable
presence/assertion, branches and returns. Functions, nodes and value pins have
nonzero lowercase 32-hex IDs unique throughout a document. Function/parameter
names are presentation/source names; renaming them does not change IDs. Builtin
execution ports have stable roles (`next`, `then`, `else`). Ordered parameter and
record-field lists are ABI-relevant; function/node array order is not.

The complete branching example is
[`branching_gameplay.graph.json`](../resources/examples/branching_gameplay.graph.json).
Its text equivalent is [`branching_gameplay.waka`](../resources/examples/branching_gameplay.waka).
Both wait on simulation time, branch on the tick counter, invoke a reusable
announcement function and post the same host event. No engine-code edit is needed.

The document has exactly `version: 1`, `domain: "gameplay"`, `id`, `entry` (a
function ID) and `functions`. Each function has `id`, `name`, optional
`parameters: [{id,name,type}]`, optional `returns` (`"void"` by default), `entry`
(a node ID) and `nodes`. The graph's spawn entry has no parameters; other exported
functions accept typed arguments from text scripts or graph invocations. Runtime
module-method spawning may supply an extra module-self argument, which this
zero-parameter entry deliberately ignores.

Every node has `id`, `op` and optional ordered `inputs` (value-pin IDs). A value
producer must have one `out` pin ID; void operations must not. Nonterminal nodes
have `next`; branches instead have `then`/`else`, and returns have no successors.

| `op` | Additional fields and semantics |
| --- | --- |
| `literal` | `type`, `value`; finite number/integer, boolean, UTF-8 string or nullable nil. |
| `call` | `binding` qualified host name; signature/effect come from the catalog. |
| `invoke` | `function` stable function ID; argument order matches parameters. |
| `record` | `type`; ordered inputs match the catalog fields (or builtin vector/quaternion fields). |
| `field` | `field`; one non-null record input, produces that field's type. |
| `compare` | `operator`: `==`, `~=`, `<`, `<=`, `>`, `>=`; matching input types. Ordered comparisons require numeric/string scalars. |
| `is_set` | One nullable input; produces boolean. |
| `assert_set` | One nullable input; produces a non-null value or a runtime error identifying the node. |
| `branch` | One boolean input; follows one execution successor. |
| `return` | Zero inputs for void, one assignable input for a typed return. |

Types are `number`, `f32`, `i32`, `u32`, `u64`, `boolean`, `string`, builtin
vectors/quaternion, the catalog records and the named entity/GUID/asset reference
types exposed by that catalog. `?` denotes nullable. Integer types retain range information even though
Waka lowers them to numbers. `u32` may widen to `number`; other implicit numeric
coercions and nullable-to-required conversions are rejected. Reference values
come from typed parameters/host calls, not numeric pointer literals. Unknown
versions require explicit migration; no lossy automatic version upgrade occurs.

Validation rejects duplicate IDs/JSON keys, unknown properties/operations/bindings,
wrong types/arity, missing pins/targets, unreachable nodes, execution cycles and
recursive function calls. Dataflow dominance requires each input to be defined
on **every** path to its consumer, including branch joins. No implicit phi/merge
value is invented. Version 1 intentionally has no unbounded loops/recursion;
time-based behavior uses bounded scheduling/wait services. Materials, animation,
audio and VFX domain documents are rejected by this compiler.

Limits: 4 MiB input document, 64 functions, 1,024 total nodes, 8,192 pins, 16
parameters/inputs per operation, 64 KiB UTF-8 literal strings. Float literals must
be finite; integer literals must fit their type and exact Waka representation.
Generated execution dispatch remains subject to the VM instruction budget.

Effects propagate callee-first through the acyclic call graph. Generated functions
use `@suspends` or `@transacts` where appropriate; `fude` performs the final language
and effect check. A graph is not an alternate native API or a separate VM. Version
1 does not add speculative `try` nodes; reusable transactional text functions can
continue to own more complex rollback logic.

## Compile, debug and package

```sh
python3 tools/sage_graph.py resources/examples/branching_gameplay.graph.json \
  --contract docs/reference/SAGE_BINDINGS.json \
  --output build/gameplay/branching.waka --map build/gameplay/branching.map.json \
  --fude build/fude --sage-digest build/generated/waka/sage.digest.waka \
  --container build/gameplay/branching.wak
```

Omit the last three options for source/map generation only. The map stores graph,
contract and source hashes, function effects, and exact 1-based Waka line to
function/node/pin mappings. `map_line` translates compiler/debugger locations.
Graph diagnostics are JSON with a stable `G3600`/`G3601`/`G3602` code and available
identities; compiler rejection retains the underlying Waka diagnostic and maps
its first source location. Retain source/maps with their matching container;
never attach a map to a different source hash.

Feed the compiled `.wak` to M34's existing `script` importer or
`sage_pack --script`; it becomes a type-15 script asset loadable through
`sage_waka_load_asset`. Graph compilation is an explicit stage before the M34
script recipe. Recompile changed graph/contract inputs first; M34 currently pins
the compiled container, not an automatic graph-to-container recipe. This keeps
cache claims confined to the inputs that are actually tracked.

The public C99 debug seam now includes stack/locals/source mapping and individual
breakpoint removal alongside existing breakpoints/stepping/watches and runtime
stats. Tests stop at a conditional breakpoint, inspect locals/stacks, evaluate a
watch and step. It is synchronous; a Lab/DAP transport remains companion work.

## Odin native profile

```sh
python3 tools/sage_bindings.py build/generated/waka/sage.symbols.json \
  --odin path/to/sage/sage.odin
```

The generated package imports `system:sage_sdk` by default. Supply the SDK library
search path to your Odin/linker invocation or generate `--library` with an
appropriate relative library path. The SDK's `libsage_sdk` shared library exports
the host adapter symbols. Declarations have explicit `proc "c"`, `link_name`,
native record types, `c.int` booleans/status, `cstring` borrows and nullable/out
pointers. The generator fails on an unknown C type instead of guessing a layout.

This is a useful native progression from Waka, but the catalog covers the
scripting adapter surface. Engine/world bootstrap and the rest of SAGE's C API
will need their own structured metadata or a reviewed C-header binding generator.
Odin does not inherit the Waka scheduler, effect checker or undo protocol merely
by importing these declarations.

Configure `-DSAGE_ODIN_EXECUTABLE=/path/to/odin` for the native CTest smoke. It
compiles/runs generated declarations against a C fixture linked to real SAGE,
checks record sizes/field offsets against C, then calls clock, entity, transform,
C-int presence and full-width by-value GUID bindings. Without Odin, reproducibility
and unsupported-type tests still run, with the native compiler case explicitly
skipped. macOS arm64 evidence is recorded; other target ABIs remain qualification
work. Odin's official [C binding guide](https://odin-lang.org/news/binding-to-c/)
describes the foreign declaration/library model.

## TypeScript feasibility follow-up

SAGE/Waka has no bundled TypeScript frontend. Upstream
[TypeScriptToLua configuration](https://typescripttolua.github.io/docs/configuration/)
now lists a **Luau** target. That makes `TypeScript -> Luau -> fude` a candidate,
not a supported pipeline yet. [roblox-ts](https://github.com/roblox-ts/roblox-ts)
targets Roblox and would require an explicit platform adaptation.

The roadmap follow-up is to pin/evaluate TypeScriptToLua, generate `.d.ts` from
this catalog, qualify imports/lualib/calling conventions and exact identities,
preserve Waka effect/transaction rules through an explicit shim or annotations,
compose TypeScript/Luau/Waka/graph diagnostics where applicable, then run the
same packaged branching/native-call fixtures. Do not imply JavaScript runtime,
Roblox services, arbitrary npm compatibility or TypeScript source-map support
until those gates pass.
