# M33 render graph and GPU resource ownership

M33 adds an opt-in C99 graph around `sage_gpu`, with Ink and native Vulkan
fixtures. It reuses the committed M32 runtime and the attachment/indirect contracts
already drafted in Claude's M45 worktree. Other worktrees were left untouched.

Link `SAGE::sage_render_graph` and include `sage/sage_render_graph.h`. Existing
`sage_gpu.h` struct layouts retain their ABI; opt-in additions live in
`sage_gpu_ext.h`. The established `sage_render3d` frame sequence is still available.
Migrating all M21–M25 passes and adding other explicit backends are separate work.

## Graph lifetime

Create a graph with bounded pass/resource/use/physical tables and an optional
monotonic clock/M31 trace collector. Timing counters are zero (unmeasured)
when neither clock source is supplied. Construction preallocates CPU workspaces;
compilation creates native objects. Record callbacks run with no graph allocation.
Declare passes in logical order, their resource reads/writes, and any extra ordering
constraints. Compile before recording. The graph derives RAW, WAR and WAW edges,
rejects dependency cycles, and produces a stable topological order.

Undefined/read-after-discard accesses, duplicate uses, incompatible usage masks,
stale/foreign graph IDs, overlapping aliases, changed import shapes and undeclared
callback lookups fail explicitly. Resource and pass IDs have distinct tags and a
process-unique graph generation. They are runtime handles, not a serialization format.
Native RHI handles remain borrowed and must belong to the supplied device.

Use `sage_graph_raster` to declare color/depth load/store behavior; it adds the
attachment uses and owns the native pass begin/end. Prepare pipelines against
`sage_graph_get_render_pass` after compile, before execute. Callbacks record draw,
dispatch or transfer work; exported resource handles can be read back afterward.
Shader/pipeline creation during recording is rejected by the default graph policy.
Prepare it during loading with a single RHI owner; worker-thread concurrency on one
mutable device is not provided here. The G3 pipeline-manifest/worker portfolio is
still a separate gate.

The physical pool reuses **compatible objects**, not arbitrary overlapping image
memory. A logical resource's first/last use must not overlap another alias. Persistent
resources retain their full-frame lifetime; exports extend through the frame end.
`reset` invalidates graph IDs and queues native passes for retirement; cached objects
remain bounded. `trim`, after reset, releases completed allocations or reports BUSY
while a submission still owns them. Destroy drains the device. Import ownership
always stays with the caller; keep borrowed objects alive through their last fence.

For history/visibility ping-pong, `sage_graph_bind_imports` atomically swaps a batch
of compatible borrowed handles and their known entry states without recompilation
or allocation. It checks the final mapping, so two imports cannot secretly alias.
An invalid batch changes no bindings. Imported resources are not automatically
exported. Definition state is rechecked on every execute, including a preceding
frame's discard; reinitializing a history resource requires an accurate `defined`
flag and entry access state. Rebinding does not retire old borrowed handles for you.

External/native SDK passes require a same-graphics-queue contract and an explicit
acknowledgement from the callback. The host must restore declared image states and
accurately describe native side effects; acknowledgement is an assertion, not GPU
command introspection. Foreign queues/semaphores/ownership handoffs are unsupported.
Native validation layers remain part of qualification for such integrations.

## Transfers, memory and capabilities

On Vulkan, graph DEVICE_LOCAL buffers use aligned suballocations in native buffer
pages (normally 1 MiB; large requests get appropriately sized pages). Freed holes
are reused and an empty page is released. Legacy mapped-buffer APIs keep their
existing behavior. Strict local buffers are uploaded via copies; their legacy
mapped upload/readback entry points return UNSUPPORTED. Copy to a HOST_VISIBLE
buffer for inspection.

The bounded upload ring writes coherent host staging storage, records copy commands
in an active frame and protects its slices with the upcoming submission serial.
Copy calls do not wait or allocate. BUSY signals capacity/backpressure. Collection
polls native completion fences; destruction reports BUSY while slices are pending.
A device loss permits host-side teardown rather than waiting for a fence forever.
The caller must submit an opened frame even after callback failure; graph execute
handles that automatically and invalidates a failed plan before reuse.

Submission serials are device-local monotonic fence values, not Vulkan timeline
semaphores. All compute/transfer preferences currently map to the one graphics
queue. Native Vulkan copy recording is asynchronous, but offscreen `frame_end`
waits for completion; windowed mode inherits the existing one-frame fence wait.
Legacy native destruction/readback can still wait for device idle. This is not
stall-free transfer-queue streaming or evidence of an async-compute speedup.

Capabilities report actual implemented paths. Vulkan provides 3D and 2D-array
sampled textures (advertised conservative core limits: 256), one-mip upload for
extended shapes (including depth-one volumes and single-layer arrays), compute samplers, draw/indexed-draw/dispatch indirect commands,
resource barriers and submission fences. Compute samplers occupy the first bindings,
then SSBOs. Indirect structures match the Vulkan argument layouts and require
`first_instance == 0` in this tier. Ink rejects unsupported shape/indirect operations;
it does not silently emulate them as a native GPU path. GL graph metadata/barriers,
storage-image descriptors, layered raster views, multi-queue, bindless/BDA and mesh
shaders remain unavailable in this extension.

Graph `memory_budget_bytes` bounds estimated physical **object** bytes retained by
its pool. The device's separate budget bounds native commitment. Debug stats report
both logical/object estimates and actual application-owned `vkAllocateMemory`
commitment, allocation calls and peaks, including arena slack. Driver-internal
objects, swapchain memory and OS-wide residency are not measured. Image memory
suballocation remains open. Do not interpret those counters as total GPU residency.

Cache envelopes check extension ABI, vendor/device/driver, native pipeline-cache
UUID, payload length and checksum before passing opaque bytes to Vulkan. Corrupt or
incompatible caches are rejected; rebuild them from shaders. Native device-loss
observations and unrecoverable native submission errors are sticky and stop graph recording. Recreate the device and its
resources; automatic recovery and physical loss injection are unverified. A
synthetic post-submit error exercises error propagation and is labeled separately.

## Diagnostics and qualification

Set the same borrowed M31 collector on the device and graph config to correlate
passes with RHI/pipeline/timestamp events. Scope nesting closes on success and error.
Unbind the device and destroy the graph before destroying the collector. Graph
names are bounded ASCII diagnostic labels. JSON uses stable structural ordering;
runtime times/counters vary. It includes pass kinds/queue preferences, actual queue,
resource lifetimes, aliases, RAW/WAR/WAW edges, use masks and actual logical barriers.
Pass index `UINT32_MAX` in a barrier means the final export transition. Access bits
are defined in `SageGpuAccess`. Tiled-profile LOAD continuations are flagged because
retained attachment traffic can defeat tile-local savings; no LOAD pass is injected
into existing constrained-device render paths.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSAGE_BUILD_SDL3_DEMO=OFF -DSAGE_BUILD_SDL3_AUDIO=OFF -DSAGE_ENABLE_VIBRANT=OFF
cmake --build build --target sage_m33_test -j 6
ctest --test-dir build -R sage_m33 --output-on-failure
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1 \
  ctest --test-dir build -R sage_m33_vulkan --output-on-failure
```

The native test returns 77 when the explicitly requested backend is absent. That
is unverified, not a native pass. Validation/VUID/synchronization errors fail CTest.
The Linux Vulkan CI recipe installs validation layers and enables synchronization
validation. A recipe is not evidence that remote CI ran.

The mixed fixture draws early/late through compute-generated indirect arguments,
samples depth in between, and compares the final image byte-for-byte with a one-pass
reference. A second depth sample verifies LOAD preserved early depth. Its Hi-Z
buffers reuse one physical allocation across non-overlapping lifetimes. Further
fixtures cover actual 3D/array samples, page-hole reuse, 36 resize/profile iterations plus cache-pressure eviction,
undefined/discard hazards, cycles, stale/foreign IDs, history rebinding, external
contracts, callback errors, allocation faults, cache tampering and staging pressure.
Independent Ink devices exercise concurrent graph-ID creation.

`build/m33-artifacts` contains `graph.json`, `trace.json`, `metrics.json`, `image.rgba`
and `reference.rgba`. Metrics cover 40 frames with four warmup frames at **32×32**;
CPU submission includes the offscreen fence wait. This tiny diagnostic fixture is
not game-scale or cross-engine performance qualification. GLSL sources and checked-in
Vulkan 1.2 SPIR-V live in `tests/shaders/m33`; its generator uses glslangValidator.

Use separate address/undefined and thread sanitizer builds. Darwin LeakSanitizer
is unavailable on this host; allocation-failure tests and ownership counters cover
tracked graph allocations. Physical KUMO/REF_HIGH, Windows/Linux execution, other
native backends, complete renderer migration, native loss recovery and full driver
residency accounting need their own evidence. KUMO cross-compilation is compile
qualification only.
