/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S5 SageReplayLog: deterministic keyframe + input ring buffer, and the
 * SageSimState bundle over the five snapshottable subsystems.
 * Pure ISO C99, zero OS dependencies (relibc / KUMO safe).
 */
#include "sage/sage_replay.h"

#include <stdlib.h>
#include <string.h>

typedef struct ReplayKeyframe {
    uint64_t tick;
    uint8_t* bytes;
    size_t size;
} ReplayKeyframe;

struct SageReplayLog {
    SageAllocator allocator;
    SageReplayOps ops;
    uint32_t interval;
    uint32_t capacity;
    SageInput* inputs; /* indexed by tick % capacity */
    ReplayKeyframe* keys;
    uint32_t key_count;
    uint32_t key_capacity;
    uint64_t recorded_first;
    uint64_t last_tick;
    int has_any;
};

static uint64_t replay_window_start(const SageReplayLog* log) {
    uint64_t start = 0u;
    if (log->last_tick + 1u > (uint64_t)log->capacity)
        start = log->last_tick + 1u - (uint64_t)log->capacity;
    if (start < log->recorded_first) start = log->recorded_first;
    return start;
}

static void key_free(SageReplayLog* log, ReplayKeyframe* key) {
    sage_free(&log->allocator, key->bytes);
    key->bytes = NULL;
    key->size = 0u;
}

static void keys_drop_above(SageReplayLog* log, uint64_t tick) {
    uint32_t i = 0u;
    while (i < log->key_count) {
        if (log->keys[i].tick > tick) {
            key_free(log, &log->keys[i]);
            if (i + 1u < log->key_count)
                memmove(&log->keys[i], &log->keys[i + 1u],
                        (size_t)(log->key_count - i - 1u) * sizeof(ReplayKeyframe));
            log->key_count--;
        } else {
            i++;
        }
    }
}

static void keys_evict_below(SageReplayLog* log, uint64_t window_start) {
    uint32_t drop = 0u;
    while (drop < log->key_count && log->keys[drop].tick < window_start) {
        key_free(log, &log->keys[drop]);
        drop++;
    }
    if (drop > 0u) {
        memmove(log->keys, log->keys + drop,
                (size_t)(log->key_count - drop) * sizeof(ReplayKeyframe));
        log->key_count -= drop;
    }
}

/* Takes ownership of bytes. Replaces an existing keyframe at the same tick. */
static SageResult key_put(SageReplayLog* log, uint64_t tick, uint8_t* bytes, size_t size) {
    uint32_t i;
    for (i = 0u; i < log->key_count; ++i) {
        if (log->keys[i].tick == tick) {
            sage_free(&log->allocator, log->keys[i].bytes);
            log->keys[i].bytes = bytes;
            log->keys[i].size = size;
            return SAGE_OK;
        }
    }
    if (log->key_count == log->key_capacity) {
        uint32_t cap = log->key_capacity ? log->key_capacity * 2u : 8u;
        ReplayKeyframe* grown = (ReplayKeyframe*)sage_realloc(&log->allocator, log->keys,
                                                              (size_t)cap * sizeof(*grown));
        if (!grown) return SAGE_ERR_NOMEM;
        log->keys = grown;
        log->key_capacity = cap;
    }
    log->keys[log->key_count].tick = tick;
    log->keys[log->key_count].bytes = bytes;
    log->keys[log->key_count].size = size;
    log->key_count++;
    return SAGE_OK;
}

SageReplayLog* sage_replay_log_create(const SageReplayOps* ops,
                                      uint32_t keyframe_interval,
                                      uint32_t capacity_ticks,
                                      const SageAllocator* allocator) {
    SageReplayLog* log;
    if (!ops || !ops->snapshot || !ops->restore || !ops->step ||
        keyframe_interval == 0u || capacity_ticks == 0u)
        return NULL;
    log = (SageReplayLog*)sage_calloc(allocator, 1u, sizeof(*log));
    if (!log) return NULL;
    log->allocator = (allocator && allocator->alloc && allocator->realloc && allocator->free)
                         ? *allocator : sage_allocator_default();
    log->ops = *ops;
    log->interval = keyframe_interval;
    log->capacity = capacity_ticks;
    log->inputs = (SageInput*)sage_calloc(&log->allocator, capacity_ticks, sizeof(SageInput));
    if (!log->inputs) {
        sage_free(&log->allocator, log);
        return NULL;
    }
    return log;
}

void sage_replay_log_destroy(SageReplayLog* log) {
    SageAllocator allocator;
    uint32_t i;
    if (!log) return;
    allocator = log->allocator;
    for (i = 0u; i < log->key_count; ++i) key_free(log, &log->keys[i]);
    sage_free(&allocator, log->keys);
    sage_free(&allocator, log->inputs);
    sage_free(&allocator, log);
}

SageResult sage_replay_log_record(SageReplayLog* log, uint64_t tick, const SageInput* input) {
    SageResult r;
    if (!log || !input) return SAGE_ERR_ARGUMENT;

    if (!log->has_any) {
        log->recorded_first = tick;
    } else if (tick == log->last_tick + 1u) {
        /* contiguous append */
    } else if (tick <= log->last_tick && tick >= log->recorded_first) {
        /* resume-after-scrub: truncate the tail */
        keys_drop_above(log, tick);
    } else {
        return SAGE_ERR_ARGUMENT;
    }

    log->inputs[tick % (uint64_t)log->capacity] = *input;
    log->last_tick = tick;
    log->has_any = 1;

    if (tick % (uint64_t)log->interval == 0u) {
        uint8_t* bytes = NULL;
        size_t size = 0u;
        r = log->ops.snapshot(log->ops.user, &log->allocator, &bytes, &size);
        if (r != SAGE_OK) return r;
        r = key_put(log, tick, bytes, size);
        if (r != SAGE_OK) {
            sage_free(&log->allocator, bytes);
            return r;
        }
    }
    keys_evict_below(log, replay_window_start(log));
    return SAGE_OK;
}

SageResult sage_replay_log_scrub(SageReplayLog* log, uint64_t target_tick) {
    const ReplayKeyframe* best = NULL;
    uint32_t i;
    uint64_t t;
    SageResult r;

    if (!log) return SAGE_ERR_ARGUMENT;
    if (!log->has_any || target_tick > log->last_tick) return SAGE_ERR_ARGUMENT;
    if (target_tick < replay_window_start(log)) return SAGE_ERR_NOT_FOUND;
    for (i = 0u; i < log->key_count; ++i) {
        if (log->keys[i].tick <= target_tick &&
            (!best || log->keys[i].tick > best->tick))
            best = &log->keys[i];
    }
    if (!best) return SAGE_ERR_NOT_FOUND;

    r = log->ops.restore(log->ops.user, best->bytes, best->size);
    if (r != SAGE_OK) return r;
    for (t = best->tick; t < target_tick; ++t) {
        r = log->ops.step(log->ops.user, &log->inputs[t % (uint64_t)log->capacity]);
        if (r != SAGE_OK) return r;
    }
    return SAGE_OK;
}

uint64_t sage_replay_log_first_tick(const SageReplayLog* log) {
    return log ? replay_window_start(log) : 0u;
}

uint64_t sage_replay_log_last_tick(const SageReplayLog* log) {
    return log ? log->last_tick : 0u;
}

uint32_t sage_replay_log_keyframe_count(const SageReplayLog* log) {
    return log ? log->key_count : 0u;
}

/* =========================================================================
 * SageSimState bundle
 * =========================================================================*/
#define SAGE_SIM_SNAP_MAGIC "SAGERPL1"
#define SAGE_SIM_SNAP_VERSION 1u

#define SIM_HAS_PHYSICS (1u << 0)
#define SIM_HAS_SCRIPT  (1u << 1)
#define SIM_HAS_SEQ     (1u << 2)
#define SIM_HAS_SKY     (1u << 3)

static uint32_t sim_flags(const SageSimState* sim) {
    uint32_t flags = 0u;
    if (sim->physics) flags |= SIM_HAS_PHYSICS;
    if (sim->script) flags |= SIM_HAS_SCRIPT;
    if (sim->seq) flags |= SIM_HAS_SEQ;
    if (sim->sky) flags |= SIM_HAS_SKY;
    return flags;
}

typedef struct SimSubBlob {
    uint8_t* bytes;
    size_t size;
} SimSubBlob;

SageResult sage_sim_snapshot(const SageSimState* sim,
                             const SageAllocator* allocator,
                             uint8_t** out_bytes, size_t* out_size) {
    SimSubBlob sub[5];
    uint32_t flags;
    size_t total = 8u + 4u + 4u + 5u * 4u;
    uint8_t* buf;
    size_t off;
    uint32_t i;
    SageResult r = SAGE_OK;

    if (!sim || !sim->world || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL;
    *out_size = 0u;
    memset(sub, 0, sizeof(sub));
    flags = sim_flags(sim);

    r = sage_ecs_world_snapshot(sim->world, allocator, &sub[0].bytes, &sub[0].size);
    if (r == SAGE_OK && sim->physics)
        r = sage_phys_snapshot(sim->physics, allocator, &sub[1].bytes, &sub[1].size);
    if (r == SAGE_OK && sim->script)
        r = sage_script_snapshot(sim->script, allocator, &sub[2].bytes, &sub[2].size);
    if (r == SAGE_OK && sim->seq)
        r = sage_seq_snapshot(sim->seq, allocator, &sub[3].bytes, &sub[3].size);
    if (r == SAGE_OK && sim->sky)
        r = sage_sky_snapshot(sim->sky, allocator, &sub[4].bytes, &sub[4].size);
    if (r != SAGE_OK) goto done;

    for (i = 0u; i < 5u; ++i) total += sub[i].size;
    buf = (uint8_t*)sage_alloc(allocator, total);
    if (!buf) { r = SAGE_ERR_NOMEM; goto done; }
    off = 0u;
    memcpy(buf + off, SAGE_SIM_SNAP_MAGIC, 8u); off += 8u;
    {
        uint32_t version = SAGE_SIM_SNAP_VERSION;
        memcpy(buf + off, &version, 4u); off += 4u;
        memcpy(buf + off, &flags, 4u); off += 4u;
    }
    for (i = 0u; i < 5u; ++i) {
        uint32_t sz = (uint32_t)sub[i].size;
        memcpy(buf + off, &sz, 4u); off += 4u;
    }
    for (i = 0u; i < 5u; ++i) {
        if (sub[i].size > 0u) {
            memcpy(buf + off, sub[i].bytes, sub[i].size);
            off += sub[i].size;
        }
    }
    *out_bytes = buf;
    *out_size = off;

done:
    for (i = 0u; i < 5u; ++i) sage_free(allocator, sub[i].bytes);
    return r;
}

SageResult sage_sim_restore(SageSimState* sim, const uint8_t* bytes, size_t size) {
    uint32_t version = 0u, flags = 0u, sizes[5];
    size_t off = 8u;
    const uint8_t* sub[5];
    uint32_t i;
    SageResult r;

    if (!sim || !sim->world || !bytes) return SAGE_ERR_ARGUMENT;
    if (size < 40u || memcmp(bytes, SAGE_SIM_SNAP_MAGIC, 8u) != 0)
        return SAGE_ERR_ARGUMENT;
    memcpy(&version, bytes + off, 4u); off += 4u;
    memcpy(&flags, bytes + off, 4u); off += 4u;
    if (version != SAGE_SIM_SNAP_VERSION || flags != sim_flags(sim))
        return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < 5u; ++i) {
        memcpy(&sizes[i], bytes + off, 4u); off += 4u;
    }
    for (i = 0u; i < 5u; ++i) {
        if (off + sizes[i] > size) return SAGE_ERR_ARGUMENT;
        sub[i] = bytes + off;
        off += sizes[i];
    }
    if (off != size) return SAGE_ERR_ARGUMENT;
    if ((flags & SIM_HAS_PHYSICS) && sizes[1] == 0u) return SAGE_ERR_ARGUMENT;
    if ((flags & SIM_HAS_SCRIPT) && sizes[2] == 0u) return SAGE_ERR_ARGUMENT;
    if ((flags & SIM_HAS_SEQ) && sizes[3] == 0u) return SAGE_ERR_ARGUMENT;
    if ((flags & SIM_HAS_SKY) && sizes[4] == 0u) return SAGE_ERR_ARGUMENT;

    r = sage_ecs_world_restore(sim->world, sub[0], sizes[0]);
    if (r == SAGE_OK && (flags & SIM_HAS_PHYSICS))
        r = sage_phys_restore(sim->physics, sub[1], sizes[1]);
    if (r == SAGE_OK && (flags & SIM_HAS_SCRIPT))
        r = sage_script_restore(sim->script, sub[2], sizes[2]);
    if (r == SAGE_OK && (flags & SIM_HAS_SEQ))
        r = sage_seq_restore(sim->seq, sub[3], sizes[3]);
    if (r == SAGE_OK && (flags & SIM_HAS_SKY))
        r = sage_sky_restore(sim->sky, sub[4], sizes[4]);
    return r;
}

static SageResult sim_ops_snapshot(void* user, const SageAllocator* allocator,
                                   uint8_t** out_bytes, size_t* out_size) {
    return sage_sim_snapshot((const SageSimState*)user, allocator, out_bytes, out_size);
}

static SageResult sim_ops_restore(void* user, const uint8_t* bytes, size_t size) {
    return sage_sim_restore((SageSimState*)user, bytes, size);
}

static SageResult sim_ops_step(void* user, const SageInput* input) {
    SageSimState* sim = (SageSimState*)user;
    if (!sim || !sim->world || !input) return SAGE_ERR_ARGUMENT;
    sim->current_input = *input;
    /* delta == fixed_step drives exactly one deterministic fixed tick. */
    return sage_ecs_advance(sim->world, sage_ecs_fixed_step(sim->world));
}

SageReplayOps sage_replay_ops_sim(SageSimState* sim) {
    SageReplayOps ops;
    ops.snapshot = sim_ops_snapshot;
    ops.restore = sim_ops_restore;
    ops.step = sim_ops_step;
    ops.user = sim;
    return ops;
}

const SageInput* sage_sim_input(const SageSimState* sim) {
    return sim ? &sim->current_input : NULL;
}
