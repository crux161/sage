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
#include "sage_volume.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_SEQ_MAX_CAM_KEYS     32u
#define SAGE_SEQ_MAX_CUES         64u
#define SAGE_SEQ_NAME_LEN         64u
#define SAGE_CHECKPOINT_MAX_VARS  32u
#define SAGE_SEQ_MAX_VOLUME_TRACKS 8u
#define SAGE_SEQ_MAX_QUALITY_WINDOWS 8u

/* Players are borrowed and must outlive the sequencer binding. Give each track
 * its own player so overlapping clips can seek independently. Track definitions
 * are authored content; checkpoints store the timeline time, not cache residency. */
typedef struct SageSeqVolumeTrack {
    SageVolumePlayer* player;
    float start_s, end_s, source_offset_s, playback_rate;
    float fade_in_s, fade_out_s, gain;
    int32_t loop;
} SageSeqVolumeTrack;
typedef struct SageSeqVolumeState {
    SageVolumePlayer* player;
    uint32_t track_index;
    float weight;
    double source_time_s;
} SageSeqVolumeState;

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
    /* M23 physical lens, interpolated with the same smooth Hermite ease as the
     * pose. Zero keeps the legacy pinhole value at that key. */
    float focal_length_mm;
    float sensor_height_mm;
    float f_stop;
    float focus_distance_m;  /* keyed focus pulls = rack focus */
    float shutter_angle_deg;
    float exposure_multiplier;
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
SageResult sage_seq_add_volume_track(SageSequencer* seq, const SageSeqVolumeTrack* track);
/* Evaluate active clips and seek their players at current timeline time.
 * Explicit evaluation keeps blocking source reads out of update/seek callbacks.
 * Crossfades use linear ramps; overlapping weights are not normalized.
 * On error, out_count is zero and the caller must retain its previous composite.
 * Individual players preserve their previous frame pair on failed reads. */
SageResult sage_seq_eval_volumes(SageSequencer* seq, SageSeqVolumeState* out_states,
                                uint32_t capacity, uint32_t* out_count);
/* Snapshot the current timeline and queue nonblocking volume evaluation. Players
 * and pool remain borrowed until poll completes or clear/destroy drains the job.
 * Loads are serialized on the supplied pool. The caller must retain its last
 * composite IMAGE while poll returns BUSY/error: individual players can publish
 * before the whole set is ready. Do not externally seek/poll bound players while
 * a request is outstanding. Timeline changes do not alter the captured request.
 * A zero-worker pool may perform I/O inline. No per-request allocation occurs. */
SageResult sage_seq_prepare_volumes_async(SageSequencer* seq, SageJobPool* pool);
SageResult sage_seq_poll_volumes(SageSequencer* seq, SageSeqVolumeState* out_states,
                                uint32_t capacity, uint32_t* out_count);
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

/* =========================================================================
 * S5 deterministic tick snapshots: playhead + cue-fired flags. Timeline
 * content (cam keys, cues, volume tracks) is host-owned and must match.
 * Runtime-only opaque blobs (same build); NOT a disk format.
 * =========================================================================*/
struct SageAllocator;
SageResult sage_seq_snapshot(const SageSequencer* seq,
                             const struct SageAllocator* allocator,
                             uint8_t** out_bytes, size_t* out_size);
SageResult sage_seq_restore(SageSequencer* seq, const uint8_t* bytes, size_t size);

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

/* M23: evaluates the camera track at an arbitrary timeline time without moving
 * the playhead. Deterministic (same time -> bit-identical camera), used by
 * offline shot export. Returns 1 if the track has keys. */
int32_t sage_seq_eval_camera_at(const SageSequencer* seq, float time_s, SageCamera3D* out_camera);

/* =========================================================================
 * M21 render quality cue track.
 *
 * A window [start_s, end_s) asks the bound renderer for a quality profile
 * while the playhead is inside it (typically CINEMATIC for a cut-scene shot).
 * Entering the first window captures the renderer's requested profile; leaving
 * every window, stop(), clear(), destroy(), reaching the end of a non-looping
 * timeline, or binding another renderer restores it. Pausing keeps the window.
 * Requests go through sage_r3d_set_quality_profile(), so they take effect at
 * the renderer's next frame boundary. Call sage_seq_reserve_quality() once
 * after authoring so switches allocate nothing. Window state is derived from
 * the playhead, so snapshots/restore need no extra data.
 * =========================================================================*/
typedef struct SageSeqQualityWindow {
    float start_s;
    float end_s;
    SageR3dQualityProfile profile;
} SageSeqQualityWindow;

/* Borrowed; pass NULL to unbind (restoring any captured profile first). */
void sage_seq_bind_renderer(SageSequencer* seq, SageRender3D* r3d);
/* Windows must not overlap. Returns SAGE_ERR_ARGUMENT for an empty or overlapping
 * window or an invalid profile, SAGE_ERR_LIMIT past SAGE_SEQ_MAX_QUALITY_WINDOWS. */
SageResult sage_seq_add_quality_window(SageSequencer* seq,
                                       float start_s,
                                       float end_s,
                                       const SageR3dQualityProfile* profile);
uint32_t sage_seq_quality_window_count(const SageSequencer* seq);
/* Index of the window currently applied to the renderer, or -1. */
int32_t sage_seq_active_quality_window(const SageSequencer* seq);
/* Reserves renderer targets for every window profile (see sage_r3d_reserve_quality_profiles). */
SageResult sage_seq_reserve_quality(SageSequencer* seq);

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
