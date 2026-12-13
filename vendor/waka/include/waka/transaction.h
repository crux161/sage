/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_TRANSACTION_H
#define WAKA_TRANSACTION_H
#include "waka.h"
#include "bind_rt.h"
#include "component.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* W6 effects & transactions (SEED §7).
 *
 * Writes apply immediately to engine-owned storage and are recorded in a
 * per-world undo log. Each `try` opens a savepoint; failure replays the log
 * backwards to that savepoint, success merges it into the parent savepoint,
 * and the outermost commit discards the log and releases deferred effects.
 *
 * The undo log and deferred queue are scoped to `try`. A transactional write
 * or deferred native invoked with no open savepoint (depth 0) auto-commits:
 * the write is permanent and the deferred effect runs immediately. `@decides`
 * always runs under an enclosing `try` (enforced by the checker), so failure
 * rollback always has a savepoint.
 *
 * All memory is routed through WakaHostOps. The module is pure C11, exception
 * and RTTI free, and never calls into script (no re-entry, SEED §6.3).
 */

typedef struct WakaTx WakaTx;

/* Application-specific undo/commit actions supplied by the VM. The transaction
 * module stores records and drives replay; the VM owns pool/binding/Lua state. */
typedef struct WakaTxOps {
    void* user; /* WakaVm* */
    /* Restore a component field's captured raw bytes + presence. */
    void (*undo_field)(void* user, WakaSchemaId schema, WakaOwnerId owner, uint32_t field, const unsigned char* old_bytes, int present);
    /* Call a bound write native's undo recipe with its runtime-assigned token. */
    void (*undo_native)(void* user, size_t binding_index, uint64_t undo_token);
    /* Destroy a spawn that was made visible inside the rolled-back scope. */
    void (*destroy_spawn)(void* user, WakaSchemaId schema, WakaOwnerId owner);
    /* Apply a despawn deferred to the outermost commit. */
    void (*apply_despawn)(void* user, WakaSchemaId schema, WakaOwnerId owner);
    /* Execute a deferred native call queued at `args_ref` (Lua registry ref). */
    void (*run_deferred)(void* user, size_t binding_index, int64_t args_ref);
    /* Release a Lua registry ref captured for a discarded deferred call. */
    void (*drop_ref)(void* user, int64_t ref);
    /* Restore a logged container from a captured pre-mutation snapshot blob. */
    void (*undo_container)(void* user, uint64_t container_id, const unsigned char* blob, size_t len);
} WakaTxOps;

WakaTx* waka_tx_create(const WakaHostOps* host, const WakaTxOps* ops);
void waka_tx_destroy(WakaTx* tx);
size_t waka_tx_memory(const WakaTx* tx);

/* Savepoint stack. begin pushes a mark (and host savepoint); commit pops it,
 * releasing deferred effects + pending despawns only at the outermost level;
 * rollback replays undo records backwards to the top mark and pops it. */
int waka_tx_begin(WakaTx* tx);
void waka_tx_commit(WakaTx* tx);
void waka_tx_rollback(WakaTx* tx);
/* Force-rollback every open savepoint (tick-boundary safety net / restore). */
void waka_tx_reset(WakaTx* tx);

size_t waka_tx_depth(const WakaTx* tx);
size_t waka_tx_undo_count(const WakaTx* tx);
size_t waka_tx_deferred_count(const WakaTx* tx);
size_t waka_tx_despawn_count(const WakaTx* tx);

/* Record actions. Each is a no-op when depth == 0 except queue_deferred, which
 * auto-commits (runs immediately) at depth 0. Returns 0 on success. */
int waka_tx_record_field(WakaTx* tx, WakaSchemaId schema, WakaOwnerId owner, uint32_t field, const unsigned char* old_bytes, int present);
int waka_tx_record_spawn(WakaTx* tx, WakaSchemaId schema, WakaOwnerId owner);
int waka_tx_record_native(WakaTx* tx, size_t binding_index, uint64_t* out_token);
int waka_tx_queue_deferred(WakaTx* tx, size_t binding_index, int64_t args_ref);
int waka_tx_defer_despawn(WakaTx* tx, WakaSchemaId schema, WakaOwnerId owner);
/* Capture a pre-mutation snapshot of a logged container. The transaction core
 * copies the blob and owns it until replay/discard. No-op at depth 0. */
int waka_tx_record_container(WakaTx* tx, uint64_t container_id, const unsigned char* blob, size_t len);

#ifdef __cplusplus
}
#endif
#endif