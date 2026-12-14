# M35 managed scenes, prefab composition and saved games

M35 adds `SAGE::sage_scenes` (`sage/sage_scenes.h`, `sage/sage_save.h`) and the
host-only `SAGE::sage_save_file` adapter. The runtime is C99, uses the existing S3
GUID/ECS hierarchy and M32 component pools, honors `SageAllocator`, and makes no
filesystem, VM, renderer or OS calls. It links the existing asset/ECS libraries. Existing S3 scene I/O, S4 reflection,
S5 rollback/replay and the S6 player remain available with their existing APIs.

This implementation manages registered portable gameplay fields, transform/parent/
label metadata, stable world instances and persistent deltas. It is a bounded,
headless service, not a completed scene editor or engine-wide production badge.

## Data boundaries

| Data | Representation and purpose |
| --- | --- |
| Authoring | Versioned JSON prefab libraries, variants, nested instance IDs and explicit field overrides. Commit these with source assets. |
| Cooked scene | Checksummed `SAGEWRL1` typed records, loaded by `sage_scenes_open`. M34 packs them as `SAGE_ASSET_SCENE`. |
| Existing scene | S3's self-describing `SAGEBIN1`/legacy scene formats continue through `sage_scene_serialize`/`deserialize` and the existing S6 player. They are not silently treated as managed-world documents. |
| Persistent world state | `SAGEWSS1`: instance and source-asset GUIDs, normalized cooked defaults and sparse persistent deltas, including unloaded cells. Includes the versioned GUID-generator cursor so deleted runtime IDs are not reused after reload; no native entity generations or pointers. |
| Saved game | `SAGESAV2`: a sequence-numbered collection of explicitly registered, versioned subsystem sections. A world-state participant is supplied. |
| Replay/rollback | Existing S5 same-build ECS snapshots/replay APIs. Simulation clocks, registrations and runtime schedules do not become a disk save schema. |

Managed-world games read the scene bytes from the asset manager and call
`sage_scenes_open`; the demo S6 player still consumes its established S3 scenes.
Custom component registration and systems/asset binding are game-owned. M35 does
not infer camera, physics, audio, renderer or Waka VM persistence from arbitrary
native structs. Register portable fields or a save participant for those domains.

## Prefabs and stable overrides

`tools/sage_scene.py` (installed as `bin/sage_scene.py`) compiles a JSON library:

```json
{
  "version": 1,
  "prefabs": [
    {
      "id": "00000000000000000000000000000001",
      "entities": [{
        "id": "00000000000000000000000000000010",
        "label": "Door",
        "components": [{
          "id": "transform",
          "version": 1,
          "fields": [{"id": "position", "type": "vec3", "value": [1, 0, 0]}]
        }]
      }]
    },
    {
      "id": "00000000000000000000000000000002",
      "instances": [{
        "id": "00000000000000000000000000000100",
        "prefab": "00000000000000000000000000000001",
        "overrides": [{
          "entity": "00000000000000000000000000000010",
          "component": "transform", "field": "position", "type": "vec3",
          "value": [9, 0, 0]
        }]
      }]
    }
  ]
}
```

```sh
python3 tools/sage_scene.py content/prefabs.json \
  --root 00000000000000000000000000000002 \
  --output build/room.wld --index build/room-entities.json
```

A prefab can specify `base` to form a variant, and `overrides` to target its
inherited or nested entities. An override target consists of `path` (an array of
nested instance GUIDs), `entity`, `component`, and `field`. Layers apply in this
order: base variant, local definitions, nested-instance edits, outer variant edits.
An explicit override wins over an upstream default. Duplicate edits to the same
key in one layer, redefinitions, missing targets, incompatible field types,
prefab/parent cycles and quota violations fail. Deleted targets do not silently
lose their edits. Operations include `set`, `delete_entity`, `delete_component`.

Entity identity is independent of labels, ordering and source filenames. Root
entity GUIDs stay unchanged. Nested entity GUIDs use the first 128 bits of SHA-256
over a versioned domain plus the complete instance-ID route and source entity ID;
collisions are rejected. Keep all IDs across reimport. Do not reuse an instance
GUID for an unrelated world. `parent` uses `{ "path": [...], "entity": "..." }`;
a nested instance can also mount its roots with a `parent` selector. Null parents
are 32 zero hex digits. Reference selectors are remapped with their nested route.

Custom component/field IDs are nonzero 32-digit lowercase hex GUIDs. Component
versions are explicit. Types reuse S4's scalar, vector, quaternion, GUID and asset
reference vocabulary; `ref` contains world/entity GUIDs. Builtin labels use inline UTF-8 `text`
(up to 63 bytes plus NUL); registered POD fields use fixed-width S4 types or `ref`.
Custom string state needs an explicit subsystem codec. NaNs, infinities, conversion overflow, zero quaternions,
invalid booleans, duplicate JSON keys and unknown authoring fields are rejected.
The compiler limits depth to 64, expanded entities to 8,192, and cooked records to
16,384 by default. A library is one source dependency; editing it invalidates its
M34 consumers, including roots that share that source file.

M34's importer uses `"importer": "scene"`, `"source": "prefabs.json"`, and
`"settings": {"root": "<prefab GUID>"}`. The M34 asset ID becomes the cooked scene's
asset identity. The driver pins both its own bytes and `sage_scene.py`; repin the
installed tool bundle after updating either. Existing pin files require that
explicit update. Source libraries and cooked scenes are included in normal M34
snapshot, validation, cache and shard workflows.

## Runtime schemas, worlds and borrowed handles

Create a `SageScenes` service, register `SageSceneComponent` descriptions, and open
cooked content under an explicit instance GUID. Registration copies names, field
IDs/types/offsets, versions and plugin-owner IDs. Fields are disjoint, bounded,
plain data: at most 32 fields per component and 4,096 native bytes. Only declared
field bytes cross the wire; padding and runtime pointer/cache holes are zeroed
when a replacement world is built. Business constraints beyond wire-type checks
belong in domain validators. Field types do not grant permission to serialize a
native pointer or runtime handle disguised as an integer.

Builtins reserve GUID high word `0x5341474553434e31`. Transform fields are position,
rotation and scale; metadata fields are parent GUID and label. Application IDs
cannot register in this component namespace. Registry changes require unloaded
worlds. Changing a registered component's version/type is not an automatic memcpy
upgrade: provide a versioned content/save migration before loading old data.
Renaming labels while retaining field IDs needs no migration.

The default service bounds are 8 world instances, 32 component descriptions,
16,384 records and 16 undo states per world. Entity capacity comes from the existing
`SageWorldConfig`. Capacities fail explicitly. All control operations have one
owner thread; finish jobs/fences before calling them. Global manager IDs use atomic
allocation, but individual services do not promise concurrent mutation safety.

Acquire a `SageSceneLease` before borrowing a `SageWorld*`. Keep it until every job,
plugin or subsystem using that pointer has stopped. Release it exactly once.
Reimport, edits, undo, unload, restore and destruction return `BUSY` while relevant
leases remain. Manager identity, world epoch and unique lease tokens reject
foreign, released and double-released handles. There are at most 256 simultaneous
leases; tokens/epochs fail on exhaustion rather than wrap into live identities.
A bare ECS entity number is never a durable or cross-world reference.

`SageSceneRef` stores `(world instance GUID, entity GUID)`. A null world means the
owning instance when resolved through `sage_scenes_resolve_from`. Resolving a
reference acquires a lease on the target world. Missing/unloaded references return
`NOT_FOUND`; callers decide when to stream. `sage_scenes_check_references` reports
resolved, soft-missing and required-missing references; required misses fail.
Soft references never force a load. Asset GUID fields remain M34 asset identities
and are bound by the application's asset service.

## Reimport, editing, play/stop and unloaded worlds

Reimport stages a replacement world and merges the current stable deltas over the
new defaults. It does not modify the live world on a type, allocation, hierarchy or
missing-target failure. Conflicts identify the first entity/component/field.
Explicit overrides survive even when equal to the old default. Direct ECS field
changes made under a lease are captured against the normalized base on the next
managed edit, unload or save. Runtime-only holes do not persist. World replacement, undo and disk restore retain the identity-generator cursor; undo does not rewind it.

`sage_scenes_edit` applies typed record batches transactionally. Entity/component
tombstones persist removals. `RESET` clears an override at field, component or
entity scope. Bounded undo stores the prior delta; reimport preserves that history
and undo rebases it against the new defaults. If an old undo target disappeared,
undo fails and retains the current state/history. Resolve orphaned overrides
explicitly rather than accepting silent data loss.

Unloading captures deltas, destroys the native world and retains its source/default
and persistent records. Unloaded cells can still be edited and saved. Opening
current content reapplies those changes; a persistent tombstone prevents a deleted
object from reappearing. `forget` explicitly deletes retained instance state.

`begin_play` clones current authoring fields into a separate session instance and
remaps explicit self-world references. Session worlds are excluded from saved
world state. Stopping/forgetting that session leaves authoring and persistent
instances intact. Level transitions can open/validate the destination before
unloading the source; a failed open leaves the source available.

Every replacement creates a fresh ECS world. Systems, schedulers, physics/renderer
handles, interpolation state, tags/asset-binding tables not represented by declared
fields, and opaque VM state are not automatically persisted or rebound. The host
must stop/release their borrows before replacement and bind runtime services to the
new world before resuming it. Existing S3/W4 serializers can participate through
explicit adapters; M35 does not claim an automatic Waka/physics migration adapter.
Unregistering a plugin owner is blocked by loaded worlds or retained documents
using its schemas. Forget those states (or migrate them) before unloading code.

## Versioned subsystem saves

`SageSaveParticipant` opts a subsystem into a save with a stable GUID, current
version, byte quota, capture, migrate, prepare, commit and discard callbacks.
Capture/migration buffers use the supplied allocator. Migration performs exactly
`from_version -> from_version + 1`, with at most 64 steps per restore. Current
versions are 1–65,535. Every prepare must succeed before any commit executes.
Prepare builds/validates replacement state without editing live state; commit is
infallible and consumes that stage, while discard releases aborted stages.
Callbacks/user data remain borrowed until unregister; registration, unregister
and destruction return `BUSY` during an operation.

The registry sorts participant GUIDs, independently of registration order. Unknown
saved participants, future subsystem versions and missing required participants
fail without silently rolling back to an older semantically incompatible save.
An explicitly `SAGE_SAVE_OPTIONAL` participant prepares `NULL, 0` defaults if absent
from an older release. Keep a deliberate retired-section handler when removing a
subsystem. Defaults and migrations remain owned by the game, not guessed by the
container. A newer participant version also blocks overwriting that save with an
older build.

`sage_scenes_save_participant` supplies a version-1 world-state participant (64 MiB
section ceiling; adjust it to the application's save quota). Its prepare reserves
the scene service and stages a replacement; its commit leaves restored persistent
worlds unloaded. Unregister/destroy the save registry before destroying the scene
service whose pointer that participant borrows. Session instances disappear. A failed later participant releases
the reserve and leaves the original worlds untouched. For breaking component
schemas, version that participant and supply explicit converters for the documented
world-state payload; no universal component migration is implied.

The native migration fixture models a v1 balance of 5: v1->v2 adds 10 and v2->v3
multiplies by 2, producing 30. It also tests an added optional subsystem and a
late-participant failure after worlds have staged. These are executable migration
examples, not a shipping game's schema or save compatibility promise.

## Durable storage and recovery

The generic core accepts `SageSaveStore` callbacks, with no filename or executable
path deserialized from data. There are two slots and one writer. The next commit
writes the inactive slot with a higher 64-bit sequence; the previous valid save
remains the backup. A store must acknowledge only complete, atomically published,
durable bytes. Recovery validates header/body/section checksums, lengths, canonical
IDs and ordering, then selects the latest structurally valid save. A torn/corrupt
new slot falls back to its valid predecessor. Equal sequence numbers with differing
bytes are rejected. Missing slots do not mutate live state. Sequence exhaustion
fails, and I/O, quota and semantic/migration errors are not disguised as corruption.

The default container quota is 64 MiB and 32 participants (maximum 256). Size queries
are checked before allocation; section and migrated-output quotas apply too. CRC32
is integrity/error detection, not authentication of hostile mods or saves. M55
isolation/authentication remains separate work.

The host adapter locks an existing trusted root against another writer. It writes
`sage.pending`, flushes it, atomically replaces inactive `sage.a`/`sage.b`, then
flushes the directory on POSIX. A leftover pending file is ignored on recovery and
overwritten on the next commit. There is one pending file plus two slot files, so
payload storage is bounded by three container quotas, excluding filesystem/lock
metadata. A failure after rename but before durable acknowledgement may recover
the old or new complete save. Windows uses exclusive handles, flush and write-through
replacement; native Windows validation remains open. Real power-cut, device-cache,
remote-filesystem and platform durability require deployment qualification.

## Validation and M38 coordination

`ctest --test-dir build -R 'sage_m35' --output-on-failure` exercises the real C99
runtime and actual M34 packer. It covers nested variants, identity/order/label
changes, compiler-to-runtime reimport and undo, cached packed scenes, unloaded-cell
edits, persistent/session separation, required/soft references, foreign/stale leases,
plugin-owner guards, V1->V2->V3 migration, optional sections, future-version protection,
staged rollback, every byte-prefix interrupted write and byte corruption in a
small save, local filesystem locking/backup recovery, and 100 allocation failure
points with live-allocation accounting. Sanitizers complement those ownership checks.

Before M38 freezes animation/rig schemas, domain owners must select persistent
skeleton/bone/clip identities, field units and migration policy. This module fixes
only its container versions and reserved builtin GUID namespace. It does not freeze
bone-array ABI, retargeting data, physics/audio state, networking or arbitrary VM
layouts. Rich editor undo/redo, editor UI, world-partition automation and production
project/storage/platform qualification are not claimed by these headless fixtures.

## Wire layout for versioned converters

All integers and IEEE float bit patterns are little-endian. GUIDs are two U64s,
`lo` then `hi`; canonical ordering compares `hi` then `lo`. CRC32 uses the existing
Sage IEEE CRC helper. Reserved bytes and unused inline value bytes are zero.

| Container | Header fields (byte offsets) |
| --- | --- |
| `SAGEWRL1` (64 bytes) | magic 0; U32 version 8; U32 record count 12; U64 total bytes 16; U32 body CRC 24; U32 kind 28 (1 cooked, 2 delta); asset GUID 32; U32 CRC of bytes 0..47 at 48; reserved 52..63. |
| `SAGEWSS1` (32 bytes) | magic 0; U32 version 8; U32 world count 12; U64 total bytes 16; U32 body CRC 24; U32 CRC of bytes 0..27 at 28. |
| `SAGESAV2` (48 bytes) | magic 0; U32 version 8 (2); U32 section count 12; U64 sequence 16; U64 total bytes 24; U32 body CRC 32; U32 CRC of bytes 0..35 at 36; reserved 40..47. |

Cooked/delta records are 128 bytes: entity GUID 0, component GUID 16, field GUID 32,
U32 type 48, U32 value length 52, inline value 56..119 and reserved 120..127.
Records sort by entity/component/field. Type-0 entity markers have null component/
field and no value; component markers have null field and a four-byte version.
Delta tombstones use 1003 (entity) or 1004 (component). RESET (1002) is an API edit
command, not a stored record. Text uses bounded NUL-terminated bytes; the host
compiler emits UTF-8, while the C runtime checks bounds/NUL shape.

World entries are 64 bytes: instance GUID 0, asset GUID 16, U64 base length 32,
U64 delta length 40, U32 persistent flag 48 (1), U32 identity algorithm 52 (1,
S3 splitmix64 stream), and U64 identity cursor 56. Each entry is followed by its
cooked base and delta documents, with no extra padding. Entries sort by instance.

Save section headers are 40 bytes: participant GUID 0, U32 version 16, reserved
flags 20, U64 payload length 24, U32 payload CRC 32, reserved 36. Each is followed
immediately by its payload. Sections sort by participant GUID. Optional-section
policy is in the current registry and is not a serialized callback/flag grant.
