/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S5 Play-in-Editor deterministic timeline scrubbing.
 *
 * SageReplayLog is a pure-C99 ring buffer pairing periodic keyframe snapshots
 * (every N ticks) with per-tick SageInput records. Scrubbing to tick T restores
 * the nearest retained keyframe <= T and deterministically re-steps the
 * recorded inputs up to T.
 *
 * SageSimState bundles the five snapshottable subsystems (ECS world, physics,
 * script VM, sequencer, sky) into ready-made replay ops. Hosts wire physics /
 * script / sequencer updates as ECS systems; one replay step advances the
 * world by exactly one fixed tick.
 */
#ifndef SAGE_REPLAY_H
#define SAGE_REPLAY_H

#include "sage_platform.h"
#include "sage_ecs.h"
#include "sage_phys.h"
#include "sage_script.h"
#include "sage_seq.h"
#include "sage_sky.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Generic replay log
 * =========================================================================*/
typedef struct SageReplayOps {
    /* Capture the full simulation state at the current tick. */
    SageResult (*snapshot)(void* user, const SageAllocator* allocator,
                           uint8_t** out_bytes, size_t* out_size);
    /* Restore a previously captured state. */
    SageResult (*restore)(void* user, const uint8_t* bytes, size_t size);
    /* Advance exactly one fixed tick applying `input`. */
    SageResult (*step)(void* user, const SageInput* input);
    void* user;
} SageReplayOps;

typedef struct SageReplayLog SageReplayLog;

/*
 * Semantics: S_T denotes the state after T fixed steps. Call record(T, input)
 * immediately BEFORE stepping T -> T+1; the log stores the input and captures
 * S_T as a keyframe when T % keyframe_interval == 0. capacity_ticks bounds the
 * retained input window (oldest inputs/keyframes are evicted).
 */
SageReplayLog* sage_replay_log_create(const SageReplayOps* ops,
                                      uint32_t keyframe_interval,
                                      uint32_t capacity_ticks,
                                      const SageAllocator* allocator);
void sage_replay_log_destroy(SageReplayLog* log);

/*
 * Records the input for `tick`. Ticks must be contiguous; recording a tick
 * <= the last recorded tick truncates the tail (resume-after-scrub) and
 * re-captures the keyframe at that tick when due.
 */
SageResult sage_replay_log_record(SageReplayLog* log, uint64_t tick, const SageInput* input);

/*
 * Restores the nearest retained keyframe <= target_tick, then re-steps the
 * recorded inputs up to target_tick. Returns SAGE_ERR_NOT_FOUND when no
 * retained keyframe covers the target.
 */
SageResult sage_replay_log_scrub(SageReplayLog* log, uint64_t target_tick);

uint64_t sage_replay_log_first_tick(const SageReplayLog* log);
uint64_t sage_replay_log_last_tick(const SageReplayLog* log);
uint32_t sage_replay_log_keyframe_count(const SageReplayLog* log);

/* =========================================================================
 * Concrete five-subsystem simulation bundle
 * =========================================================================*/
typedef struct SageSimState {
    SageWorld* world;          /* required */
    SagePhysicsWorld* physics; /* optional */
    SageScriptVm* script;      /* optional */
    SageSequencer* seq;        /* optional */
    SageSky* sky;              /* optional */
    SageInput current_input;   /* input applied during the most recent step */
} SageSimState;

/*
 * Composite snapshot/restore over every non-NULL subsystem. The blob is a
 * runtime-only opaque container (same build); restore requires the same
 * subsystem presence and matching capacities/body sets.
 */
SageResult sage_sim_snapshot(const SageSimState* sim,
                             const SageAllocator* allocator,
                             uint8_t** out_bytes, size_t* out_size);
SageResult sage_sim_restore(SageSimState* sim, const uint8_t* bytes, size_t size);

/* Ready-made ops over a bundle; step advances the ECS by one fixed tick. */
SageReplayOps sage_replay_ops_sim(SageSimState* sim);
const SageInput* sage_sim_input(const SageSimState* sim);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_REPLAY_H */
