/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M8 Streaming Audio Bank Adapters (SAGEAUD1 QOA + miniaudio decoders)
 * and Data-Driven In-Vehicle Radio Station Scheduler (SAGEBIN1 + SageSky).
 *
 * Pure C99. Zero OS dependencies, zero full-file PCM decompression for
 * streamed tracks/radio, KUMO/relibc safe.
 */
#ifndef SAGE_RADIO_H
#define SAGE_RADIO_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_audio.h"
#include "sage_platform.h"
#include "sage_sky.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_RADIO_MAX_STATIONS 8u
#define SAGE_RADIO_MAX_TRACKS_PER_STATION 8u

/* =========================================================================
 * Streaming Decoders (SAGEAUD1 QOA Bank & miniaudio Encoded Memory Stream)
 * =========================================================================*/
typedef struct SageAudioBankStream SageAudioBankStream;
typedef struct SageAudioEncodedStream SageAudioEncodedStream;

/*
 * Creates a demand-paged QOA stream over a SAGEAUD1 bank entry (O(1) slice
 * seeking) and registers it with `mixer` via sage_audio_clip_register_stream().
 * The caller keeps `bank` resident while the stream is active.
 */
SageResult sage_audio_bank_stream_create(SageAudioMixer* mixer,
                                         const SageAudioBankView* bank,
                                         const char* stream_name,
                                         int32_t looping,
                                         const SageAllocator* allocator,
                                         SageAudioBankStream** out_stream,
                                         SageAudioClip* out_clip);
void sage_audio_bank_stream_destroy(SageAudioBankStream* stream);

uint32_t sage_audio_bank_stream_frame_count(const SageAudioBankStream* stream);
uint32_t sage_audio_bank_stream_cursor(const SageAudioBankStream* stream);
/* Returns normalized peak envelope [0, 1] at `frame_index` from SAGEAUD1 peak table. */
float sage_audio_bank_stream_peak_at(const SageAudioBankStream* stream, uint32_t frame_index);
/* Finds the first SAGEAUD1 beat/cue marker at or after `after_frame`. */
SageResult sage_audio_bank_stream_next_marker(const SageAudioBankStream* stream,
                                              uint32_t after_frame,
                                              SageAudioMarker* out_marker);

/*
 * Creates a streaming decoder over an in-memory WAV/MP3/FLAC blob (loaded via
 * SageVfs) using vendored miniaudio (ma_decoder_init_memory) and registers it
 * as a demand-paged SageAudioClip without unpacking the entire file to RAM.
 */
SageResult sage_audio_encoded_stream_create(SageAudioMixer* mixer,
                                            const void* encoded_bytes,
                                            size_t encoded_size,
                                            int32_t looping,
                                            const SageAllocator* allocator,
                                            SageAudioEncodedStream** out_stream,
                                            SageAudioClip* out_clip);
void sage_audio_encoded_stream_destroy(SageAudioEncodedStream* stream);

/* =========================================================================
 * Data-Driven In-Vehicle Radio Station Scheduler (SAGEBIN1 + SageSky)
 * =========================================================================*/
typedef enum SageRadioSegmentKind {
    SAGE_RADIO_SEG_OFF = 0,
    SAGE_RADIO_SEG_TRACK = 1,
    SAGE_RADIO_SEG_IDENT = 2,
    SAGE_RADIO_SEG_DJ_LINE = 3
} SageRadioSegmentKind;

typedef struct SageRadioStationInfo {
    char name[48];
    float frequency_mhz;
    uint32_t track_count;
} SageRadioStationInfo;

typedef struct SageRadioState {
    int32_t active_station; /* -1 = Radio Off */
    uint32_t station_count;
    SageRadioSegmentKind segment_kind;
    char station_name[48];
    float frequency_mhz;
    char current_clip_name[48];
    float segment_elapsed_s;
    float segment_duration_s;
    float signal_strength; /* [0, 1], dips slightly inside deep tunnels */
} SageRadioState;

typedef struct SageRadio SageRadio;

/*
 * Creates a synchronized multi-station radio scheduler from a SAGEBIN1 schema
 * (`config/radio`) and a SAGEAUD1 audio bank (`bank`), routing active station
 * audio onto `radio_bus`.
 */
SageRadio* sage_radio_create(SageAudioMixer* mixer,
                             const SageAudioBankView* bank,
                             const SageSchemaView* schema,
                             SageAudioBus radio_bus,
                             const SageAllocator* allocator);
void sage_radio_destroy(SageRadio* radio);

/* S5 authoring hot-reload: rebuild stations from an updated config in place,
 * preserving the tuned station index (clamped). Playback restarts at track 0. */
SageResult sage_radio_reload_schema(SageRadio* radio,
                                    const SageAudioBankView* bank,
                                    const SageSchemaView* schema);

/* Sets active station (-1 turns radio off). */
SageResult sage_radio_set_station(SageRadio* radio, int32_t station_index);
int32_t sage_radio_next_station(SageRadio* radio);
int32_t sage_radio_prev_station(SageRadio* radio);

/*
 * Advances all stations' synchronized "on-air" clocks (TRACK -> IDENT ->
 * time-of-day/weather-aware DJ_LINE -> TRACK) and updates active playback.
 * Optional `sky` selects morning/night/rain/storm DJ lines; may be NULL.
 */
void sage_radio_update(SageRadio* radio, const SageSky* sky, float dt_seconds);

const SageRadioState* sage_radio_state(const SageRadio* radio);
SageResult sage_radio_station_info(const SageRadio* radio,
                                   uint32_t station_index,
                                   SageRadioStationInfo* out_info);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_RADIO_H */
