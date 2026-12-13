/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/transaction.h"
#include <string.h>

/* Undo record kinds. FIELD/SPAWN/NATIVE live in the undo log and replay
 * backwards on rollback. Deferred calls and pending despawns live in their own
 * queues: deferred effects release only at the outermost commit, despawns apply
 * only at the outermost commit, and both are discarded on rollback. */
typedef enum WakaUndoKind {
    WAKA_UNDO_FIELD = 1,
    WAKA_UNDO_SPAWN = 2,
    WAKA_UNDO_NATIVE = 3,
    WAKA_UNDO_CONTAINER = 4
} WakaUndoKind;

typedef struct WakaUndoRec {
    uint32_t kind;
    WakaSchemaId schema;
    WakaOwnerId owner;
    uint32_t field;
    int present;
    unsigned char old[16];
    size_t binding;
    uint64_t token;
    uint64_t container;
    unsigned char* blob; /* WAKA_UNDO_CONTAINER: host-owned snapshot */
    size_t blob_len;
} WakaUndoRec;

typedef struct WakaDeferred {
    size_t binding;
    int64_t args_ref;
} WakaDeferred;

typedef struct WakaDespawn {
    WakaSchemaId schema;
    WakaOwnerId owner;
} WakaDespawn;

typedef struct WakaMark {
    size_t undo_count, deferred_count, despawn_count;
    uint64_t host_sp;
} WakaMark;

struct WakaTx {
    WakaHostOps host;
    WakaTxOps ops;
    WakaUndoRec* undo; size_t undo_count, undo_cap;
    WakaDeferred* deferred; size_t deferred_count, deferred_cap;
    WakaDespawn* despawns; size_t despawn_count, despawn_cap;
    WakaMark* marks; size_t mark_count, mark_cap;
    uint64_t next_token;
    size_t used;
};

static void* tx_realloc(WakaTx* tx, void* p, size_t old_n, size_t new_n) {
    if (!p) old_n = 0;
    if (!new_n) {
        if (p) { tx->host.free(p, tx->host.user); tx->used -= old_n; }
        return NULL;
    }
    void* next = p ? tx->host.realloc(p, new_n, tx->host.user) : tx->host.alloc(new_n, tx->host.user);
    if (next) tx->used = tx->used - old_n + new_n;
    return next;
}

static void tx_free(WakaTx* tx, void* p, size_t n) {
    if (p) { tx->host.free(p, tx->host.user); tx->used -= n; }
}

WakaTx* waka_tx_create(const WakaHostOps* host, const WakaTxOps* ops) {
    if (!host || !ops || host->abi_version != WAKA_ABI_VERSION || host->struct_size < sizeof(*host)
        || !host->alloc || !host->realloc || !host->free) return NULL;
    WakaTx* tx = (WakaTx*)host->alloc(sizeof(WakaTx), host->user);
    if (!tx) return NULL;
    memset(tx, 0, sizeof(*tx));
    tx->host = *host;
    tx->ops = *ops;
    tx->used = sizeof(WakaTx);
    tx->next_token = 0u;
    return tx;
}

void waka_tx_destroy(WakaTx* tx) {
    if (!tx) return;
    WakaHostOps h = tx->host;
    for (size_t i = 0; i < tx->deferred_count; ++i)
        if (tx->ops.drop_ref) tx->ops.drop_ref(tx->ops.user, tx->deferred[i].args_ref);
    for (size_t i = 0; i < tx->undo_count; ++i)
        if (tx->undo[i].kind == WAKA_UNDO_CONTAINER) tx_free(tx, tx->undo[i].blob, tx->undo[i].blob_len);
    tx_free(tx, tx->undo, tx->undo_cap * sizeof(WakaUndoRec));
    tx_free(tx, tx->deferred, tx->deferred_cap * sizeof(WakaDeferred));
    tx_free(tx, tx->despawns, tx->despawn_cap * sizeof(WakaDespawn));
    tx_free(tx, tx->marks, tx->mark_cap * sizeof(WakaMark));
    h.free(tx, h.user);
}

size_t waka_tx_memory(const WakaTx* tx) { return tx ? tx->used : 0u; }
size_t waka_tx_depth(const WakaTx* tx) { return tx ? tx->mark_count : 0u; }
size_t waka_tx_undo_count(const WakaTx* tx) { return tx ? tx->undo_count : 0u; }
size_t waka_tx_deferred_count(const WakaTx* tx) { return tx ? tx->deferred_count : 0u; }
size_t waka_tx_despawn_count(const WakaTx* tx) { return tx ? tx->despawn_count : 0u; }

static int grow_undo(WakaTx* tx) {
    if (tx->undo_count < tx->undo_cap) return 0;
    size_t ncap = tx->undo_cap ? tx->undo_cap * 2u : 16u;
    WakaUndoRec* n = (WakaUndoRec*)tx_realloc(tx, tx->undo, tx->undo_cap * sizeof(WakaUndoRec), ncap * sizeof(WakaUndoRec));
    if (!n) return 1;
    tx->undo = n; tx->undo_cap = ncap;
    return 0;
}

static int grow_deferred(WakaTx* tx) {
    if (tx->deferred_count < tx->deferred_cap) return 0;
    size_t ncap = tx->deferred_cap ? tx->deferred_cap * 2u : 8u;
    WakaDeferred* n = (WakaDeferred*)tx_realloc(tx, tx->deferred, tx->deferred_cap * sizeof(WakaDeferred), ncap * sizeof(WakaDeferred));
    if (!n) return 1;
    tx->deferred = n; tx->deferred_cap = ncap;
    return 0;
}

static int grow_despawns(WakaTx* tx) {
    if (tx->despawn_count < tx->despawn_cap) return 0;
    size_t ncap = tx->despawn_cap ? tx->despawn_cap * 2u : 8u;
    WakaDespawn* n = (WakaDespawn*)tx_realloc(tx, tx->despawns, tx->despawn_cap * sizeof(WakaDespawn), ncap * sizeof(WakaDespawn));
    if (!n) return 1;
    tx->despawns = n; tx->despawn_cap = ncap;
    return 0;
}

static int grow_marks(WakaTx* tx) {
    if (tx->mark_count < tx->mark_cap) return 0;
    size_t ncap = tx->mark_cap ? tx->mark_cap * 2u : 8u;
    WakaMark* n = (WakaMark*)tx_realloc(tx, tx->marks, tx->mark_cap * sizeof(WakaMark), ncap * sizeof(WakaMark));
    if (!n) return 1;
    tx->marks = n; tx->mark_cap = ncap;
    return 0;
}

int waka_tx_begin(WakaTx* tx) {
    if (!tx || grow_marks(tx) != 0) return 1;
    WakaMark* m = &tx->marks[tx->mark_count++];
    m->undo_count = tx->undo_count;
    m->deferred_count = tx->deferred_count;
    m->despawn_count = tx->despawn_count;
    m->host_sp = 0u;
    if (tx->host.transactions && tx->host.transactions->savepoint)
        m->host_sp = tx->host.transactions->savepoint(tx->host.user);
    return 0;
}

static void replay_undo_to(WakaTx* tx, size_t target) {
    while (tx->undo_count > target) {
        WakaUndoRec* r = &tx->undo[--tx->undo_count];
        switch (r->kind) {
        case WAKA_UNDO_FIELD:
            if (tx->ops.undo_field) tx->ops.undo_field(tx->ops.user, r->schema, r->owner, r->field, r->old, r->present);
            break;
        case WAKA_UNDO_SPAWN:
            if (tx->ops.destroy_spawn) tx->ops.destroy_spawn(tx->ops.user, r->schema, r->owner);
            break;
        case WAKA_UNDO_NATIVE:
            if (tx->ops.undo_native) tx->ops.undo_native(tx->ops.user, r->binding, r->token);
            break;
        case WAKA_UNDO_CONTAINER:
            if (tx->ops.undo_container) tx->ops.undo_container(tx->ops.user, r->container, r->blob, r->blob_len);
            tx_free(tx, r->blob, r->blob_len);
            r->blob = NULL; r->blob_len = 0u;
            break;
        default: break;
        }
    }
}

/* Discard the undo log without replaying (outermost commit): writes are permanent.
 * Container snapshot blobs must still be released. */
static void clear_undo(WakaTx* tx) {
    for (size_t i = 0; i < tx->undo_count; ++i) {
        if (tx->undo[i].kind == WAKA_UNDO_CONTAINER) {
            tx_free(tx, tx->undo[i].blob, tx->undo[i].blob_len);
            tx->undo[i].blob = NULL; tx->undo[i].blob_len = 0u;
        }
    }
    tx->undo_count = 0u;
}

static void discard_deferred_to(WakaTx* tx, size_t target) {
    while (tx->deferred_count > target) {
        WakaDeferred* d = &tx->deferred[--tx->deferred_count];
        if (tx->ops.drop_ref) tx->ops.drop_ref(tx->ops.user, d->args_ref);
    }
}

void waka_tx_rollback(WakaTx* tx) {
    if (!tx || tx->mark_count == 0u) return;
    WakaMark m = tx->marks[--tx->mark_count];
    replay_undo_to(tx, m.undo_count);
    discard_deferred_to(tx, m.deferred_count);
    /* Pending despawns were never applied; cancelling just drops them. */
    tx->despawn_count = m.despawn_count;
    if (m.host_sp && tx->host.transactions && tx->host.transactions->rollback)
        tx->host.transactions->rollback(tx->host.user, m.host_sp);
}

void waka_tx_commit(WakaTx* tx) {
    if (!tx || tx->mark_count == 0u) return;
    WakaMark m = tx->marks[--tx->mark_count];
    if (tx->mark_count == 0u) {
        /* Outermost commit: release deferred effects in deterministic FIFO order,
         * apply deferred despawns, and discard the (now permanent) undo log. */
        for (size_t i = 0; i < tx->deferred_count; ++i) {
            if (tx->ops.run_deferred) tx->ops.run_deferred(tx->ops.user, tx->deferred[i].binding, tx->deferred[i].args_ref);
            if (tx->ops.drop_ref) tx->ops.drop_ref(tx->ops.user, tx->deferred[i].args_ref);
        }
        tx->deferred_count = 0u;
        for (size_t i = 0; i < tx->despawn_count; ++i)
            if (tx->ops.apply_despawn) tx->ops.apply_despawn(tx->ops.user, tx->despawns[i].schema, tx->despawns[i].owner);
        tx->despawn_count = 0u;
        clear_undo(tx);
    }
    if (m.host_sp && tx->host.transactions && tx->host.transactions->commit)
        tx->host.transactions->commit(tx->host.user, m.host_sp);
}

void waka_tx_reset(WakaTx* tx) {
    if (!tx) return;
    while (tx->mark_count > 0u) waka_tx_rollback(tx);
    /* Depth-0 auto-committed state leaves nothing pending; clear defensively. */
    discard_deferred_to(tx, 0u);
    tx->despawn_count = 0u;
    clear_undo(tx);
}

int waka_tx_record_field(WakaTx* tx, WakaSchemaId schema, WakaOwnerId owner, uint32_t field, const unsigned char* old_bytes, int present) {
    if (!tx || tx->mark_count == 0u) return 0;
    if (grow_undo(tx) != 0) return 1;
    WakaUndoRec* r = &tx->undo[tx->undo_count++];
    memset(r, 0, sizeof(*r));
    r->kind = WAKA_UNDO_FIELD;
    r->schema = schema; r->owner = owner; r->field = field; r->present = present;
    if (old_bytes) memcpy(r->old, old_bytes, 16u);
    return 0;
}

int waka_tx_record_spawn(WakaTx* tx, WakaSchemaId schema, WakaOwnerId owner) {
    if (!tx || tx->mark_count == 0u) return 0;
    if (grow_undo(tx) != 0) return 1;
    WakaUndoRec* r = &tx->undo[tx->undo_count++];
    memset(r, 0, sizeof(*r));
    r->kind = WAKA_UNDO_SPAWN;
    r->schema = schema; r->owner = owner;
    return 0;
}

int waka_tx_record_native(WakaTx* tx, size_t binding_index, uint64_t* out_token) {
    if (!tx) return 1;
    uint64_t token = ++tx->next_token;
    if (out_token) *out_token = token;
    if (tx->mark_count == 0u) return 0;
    if (grow_undo(tx) != 0) return 1;
    WakaUndoRec* r = &tx->undo[tx->undo_count++];
    memset(r, 0, sizeof(*r));
    r->kind = WAKA_UNDO_NATIVE;
    r->binding = binding_index; r->token = token;
    return 0;
}

int waka_tx_record_container(WakaTx* tx, uint64_t container_id, const unsigned char* blob, size_t len) {
    if (!tx || tx->mark_count == 0u) return 0;
    if (grow_undo(tx) != 0) return 1;
    unsigned char* copy = NULL;
    if (len) {
        copy = (unsigned char*)tx_realloc(tx, NULL, 0, len);
        if (!copy) return 1;
        memcpy(copy, blob, len);
    }
    WakaUndoRec* r = &tx->undo[tx->undo_count++];
    memset(r, 0, sizeof(*r));
    r->kind = WAKA_UNDO_CONTAINER;
    r->container = container_id;
    r->blob = copy; r->blob_len = len;
    return 0;
}

int waka_tx_queue_deferred(WakaTx* tx, size_t binding_index, int64_t args_ref) {
    if (!tx) return 1;
    if (tx->mark_count == 0u) {
        /* No open transaction: auto-commit the deferred effect immediately. */
        if (tx->ops.run_deferred) tx->ops.run_deferred(tx->ops.user, binding_index, args_ref);
        if (tx->ops.drop_ref) tx->ops.drop_ref(tx->ops.user, args_ref);
        return 0;
    }
    if (grow_deferred(tx) != 0) return 1;
    tx->deferred[tx->deferred_count].binding = binding_index;
    tx->deferred[tx->deferred_count].args_ref = args_ref;
    tx->deferred_count++;
    return 0;
}

int waka_tx_defer_despawn(WakaTx* tx, WakaSchemaId schema, WakaOwnerId owner) {
    if (!tx) return 1;
    if (tx->mark_count == 0u) {
        if (tx->ops.apply_despawn) tx->ops.apply_despawn(tx->ops.user, schema, owner);
        return 0;
    }
    if (grow_despawns(tx) != 0) return 1;
    tx->despawns[tx->despawn_count].schema = schema;
    tx->despawns[tx->despawn_count].owner = owner;
    tx->despawn_count++;
    return 0;
}