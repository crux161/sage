/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M11 Timeline Sequencer & Deterministic SAGEBIN1 Checkpoints (sage_seq).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Multi-track timeline sequencer driving:
 *       * Smooth keyframed camera sequences (SageCamera3D override)
 *       * Animation clip cue tracks
 *       * Audio cue tracks (optional direct sage_audio_event_play dispatch)
 *       * Script event tracks (optional direct sage_script_post_event dispatch)
 *   - Deterministic checkpoint save/load encoded as a valid self-describing
 *     SAGEBIN1 IFF binary schema (SCHM/DATA/STRS/CHKS with XXH64 checksum)
 */
#ifndef SAGE_SEQ_H
#define SAGE_SEQ_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_audio.h"
#include "sage_ecs.h"
#include "sage_platform.h"
#include "sage_render3d.h"
#include "sage_script.h"
#include "sage_sky.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_SEQ_MAX_CAM_KEYS     32u
#define SAGE_SEQ_MAX_CUES         64u
#define SAGE_SEQ_NAME_LEN         64u
#define SAGE_CHECKPOINT_MAX_VARS  32u

typedef enum SageSeqCueKind {
    SAGE_SEQ_CUE_ANIM   = 1,
    SAGE_SEQ_CUE_AUDIO  = 2,
    SAGE_SEQ_CUE_SCRIPT = 3
} SageSeqCueKind;

typedef struct SageSeqCamKey {
    float time_s;
    float position[3];
    float target[3];
    float fov_y_degrees;
} SageSeqCamKey;

typedef struct SageSeqCue {
    float time_s;
    SageSeqCueKind kind;
    char target_name[SAGE_SEQ_NAME_LEN]; /* Clip name, audio event, or script event */
    float gain_or_param;
    int32_t fired;
} SageSeqCue;

typedef void (*SageSeqCueCallback)(SageSeqCueKind kind,
                                   const char* name,
                                   float param,
                                   void* user_data);

typedef struct SageSequencer SageSequencer;

SageSequencer* sage_seq_create(const SageAllocator* allocator);
void sage_seq_destroy(SageSequencer* seq);

void sage_seq_clear(SageSequencer* seq);
void sage_seq_set_duration(SageSequencer* seq, float duration_s, int32_t loop);
SageResult sage_seq_add_cam_key(SageSequencer* seq, const SageSeqCamKey* key);
SageResult sage_seq_add_cue(SageSequencer* seq,
                            float time_s,
                            SageSeqCueKind kind,
                            const char* name,
                            float param);

void sage_seq_set_cue_callback(SageSequencer* seq,
                               SageSeqCueCallback cb,
                               void* user_data);

void sage_seq_play(SageSequencer* seq);
void sage_seq_pause(SageSequencer* seq);
void sage_seq_stop(SageSequencer* seq);
void sage_seq_seek(SageSequencer* seq, float time_s);

int32_t sage_seq_is_playing(const SageSequencer* seq);
int32_t sage_seq_is_finished(const SageSequencer* seq);
float sage_seq_time(const SageSequencer* seq);
float sage_seq_duration(const SageSequencer* seq);

/*
 * Advances playback by `dt_seconds`, firing any crossed anim/audio/script cues.
 * If `audio` is non-NULL, SAGE_SEQ_CUE_AUDIO automatically triggers
 * sage_audio_event_play(). If `vm` is non-NULL, SAGE_SEQ_CUE_SCRIPT
 * automatically triggers sage_script_post_event().
 */
void sage_seq_update(SageSequencer* seq,
                     float dt_seconds,
                     SageAudioMixer* audio,
                     SageScriptVm* vm);

/* Evaluates the interpolated camera at current time; returns 1 if camera track has keys. */
int32_t sage_seq_eval_camera(const SageSequencer* seq, SageCamera3D* out_camera);

/* =========================================================================
 * Deterministic Checkpoint Save / Load (SAGEBIN1 Self-Describing IFF Schema)
 * =========================================================================*/
typedef struct SageCheckpointVar {
    char name[48];
    SageScriptValType type;
    double number_val;
    char str_val[64];
} SageCheckpointVar;

typedef struct SageCheckpointState {
    uint32_t version;
    uint32_t mission_stage;
    uint32_t score;
    float elapsed_s;
    float player_pos[3];
    float player_yaw_rad;
    float seq_time_s;
    int32_t seq_playing;
    float sky_hour;
    uint32_t weather_preset;
    char objective_text[96];
    uint32_t var_count;
    SageCheckpointVar vars[SAGE_CHECKPOINT_MAX_VARS];
} SageCheckpointState;

/* Captures current script globals, sequencer time, and sky state into `out_state`. */
void sage_checkpoint_capture(SageCheckpointState* out_state,
                             const SageScriptVm* vm,
                             const SageSequencer* seq,
                             const SageSky* sky);

/* Restores captured script globals, sequencer time, and sky state from `state`. */
void sage_checkpoint_apply(const SageCheckpointState* state,
                           SageScriptVm* vm,
                           SageSequencer* seq,
                           SageSky* sky);

/*
 * Serializes `state` into a valid SAGEBIN1 self-describing IFF binary schema
 * (SCHM/DATA/STRS/CHKS with XXH64 checksum). Caller frees *out_bytes with sage_free().
 */
SageResult sage_checkpoint_save_bin1(const SageCheckpointState* state,
                                     const SageAllocator* allocator,
                                     uint8_t** out_bytes,
                                     size_t* out_size);

/*
 * Validates XXH64 integrity and decodes a SAGEBIN1 checkpoint buffer back into
 * `out_state`. Rejects corrupted or truncated buffers with SAGE_ERR_ARGUMENT.
 */
SageResult sage_checkpoint_load_bin1(const uint8_t* bytes,
                                     size_t size,
                                     SageCheckpointState* out_state);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_SEQ_H */
