/*
 * SAGE M8 Streaming Audio Bank Adapters (SAGEAUD1 QOA + miniaudio decoders)
 * and Data-Driven In-Vehicle Radio Station Scheduler (SAGEBIN1 + SageSky).
 *
 * Pure C99, zero OS/stdio dependencies, KUMO/relibc safe.
 */
#include "sage/sage_radio.h"
#include "miniaudio.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* =========================================================================
 * SAGEAUD1 QOA Bank Streaming Adapter
 * =========================================================================*/
struct SageAudioBankStream {
    SageAllocator allocator;
    SageAudioBankView bank;
    uint32_t stream_index;
    SageAudioStreamEntry entry;
    uint32_t cursor_frame;
    int32_t looping;
};

static uint32_t bank_stream_read_cb(void* user_data,
                                    uint32_t start_frame,
                                    uint32_t frame_count,
                                    float* out_pcm) {
    SageAudioBankStream* s = (SageAudioBankStream*)user_data;
    uint32_t decoded = 0u;
    if (!s || !out_pcm || frame_count == 0u) return 0u;
    if (start_frame >= s->entry.frame_count) {
        if (!s->looping || s->entry.frame_count == 0u) return 0u;
        start_frame %= s->entry.frame_count;
    }
    if (sage_audio_bank_decode_f32(&s->bank, s->stream_index, start_frame,
                                   frame_count, out_pcm, &decoded) != SAGE_OK) {
        return 0u;
    }
    s->cursor_frame = start_frame + decoded;
    return decoded;
}

SageResult sage_audio_bank_stream_create(SageAudioMixer* mixer,
                                         const SageAudioBankView* bank,
                                         const char* stream_name,
                                         int32_t looping,
                                         const SageAllocator* allocator,
                                         SageAudioBankStream** out_stream,
                                         SageAudioClip* out_clip) {
    uint32_t idx = 0u;
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageAudioBankStream* s;
    SageResult r;

    if (!mixer || !bank || !stream_name || !out_stream || !out_clip) {
        return SAGE_ERR_ARGUMENT;
    }
    r = sage_audio_bank_find_stream(bank, stream_name, &idx);
    if (r != SAGE_OK) return r;

    s = (SageAudioBankStream*)sage_calloc(&alloc, 1u, sizeof(*s));
    if (!s) return SAGE_ERR_NOMEM;
    s->allocator = alloc;
    s->bank = *bank;
    s->stream_index = idx;
    s->entry = bank->streams[idx];
    s->looping = looping ? 1 : 0;

    r = sage_audio_clip_register_stream(mixer,
                                        bank_stream_read_cb,
                                        s,
                                        s->entry.frame_count,
                                        s->entry.channels,
                                        s->entry.loop_begin,
                                        s->entry.loop_end,
                                        s->entry.headroom_db,
                                        out_clip);
    if (r != SAGE_OK) {
        sage_free(&alloc, s);
        return r;
    }
    *out_stream = s;
    return SAGE_OK;
}

void sage_audio_bank_stream_destroy(SageAudioBankStream* stream) {
    if (!stream) return;
    SageAllocator alloc = stream->allocator;
    sage_free(&alloc, stream);
}

uint32_t sage_audio_bank_stream_frame_count(const SageAudioBankStream* stream) {
    return stream ? stream->entry.frame_count : 0u;
}

uint32_t sage_audio_bank_stream_cursor(const SageAudioBankStream* stream) {
    return stream ? stream->cursor_frame : 0u;
}

float sage_audio_bank_stream_peak_at(const SageAudioBankStream* stream, uint32_t frame_index) {
    uint32_t bucket;
    if (!stream || stream->entry.peak_count == 0u || !stream->bank.peaks ||
        stream->entry.frame_count == 0u) {
        return 0.0f;
    }
    if (frame_index >= stream->entry.frame_count) {
        frame_index = stream->entry.frame_count - 1u;
    }
    bucket = (uint32_t)(((uint64_t)frame_index * (uint64_t)stream->entry.peak_count) /
                        (uint64_t)stream->entry.frame_count);
    if (bucket >= stream->entry.peak_count) bucket = stream->entry.peak_count - 1u;
    if (stream->entry.first_peak + bucket >= stream->bank.peak_total) return 0.0f;
    return (float)stream->bank.peaks[stream->entry.first_peak + bucket] * (1.0f / 65535.0f);
}

SageResult sage_audio_bank_stream_next_marker(const SageAudioBankStream* stream,
                                              uint32_t after_frame,
                                              SageAudioMarker* out_marker) {
    uint32_t i;
    if (!stream || !out_marker) return SAGE_ERR_ARGUMENT;
    if (!stream->bank.markers || stream->entry.marker_count == 0u) return SAGE_ERR_NOT_FOUND;
    for (i = 0u; i < stream->entry.marker_count; ++i) {
        uint32_t idx = stream->entry.first_marker + i;
        if (idx >= stream->bank.marker_total) break;
        if (stream->bank.markers[idx].frame_index >= after_frame) {
            *out_marker = stream->bank.markers[idx];
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

/* =========================================================================
 * miniaudio Encoded Memory Stream Adapter (WAV / MP3 / FLAC)
 * =========================================================================*/
struct SageAudioEncodedStream {
    SageAllocator allocator;
    ma_decoder decoder;
    uint32_t frame_count;
    uint32_t channels;
    uint32_t cursor_frame;
    int32_t looping;
    int decoder_ready;
};

static uint32_t encoded_stream_read_cb(void* user_data,
                                       uint32_t start_frame,
                                       uint32_t frame_count,
                                       float* out_pcm) {
    SageAudioEncodedStream* s = (SageAudioEncodedStream*)user_data;
    ma_uint64 read_frames = 0u;
    if (!s || !s->decoder_ready || !out_pcm || frame_count == 0u) return 0u;
    if (start_frame >= s->frame_count) {
        if (!s->looping || s->frame_count == 0u) return 0u;
        start_frame %= s->frame_count;
    }
    if (start_frame != s->cursor_frame) {
        if (ma_decoder_seek_to_pcm_frame(&s->decoder, (ma_uint64)start_frame) != MA_SUCCESS) {
            return 0u;
        }
        s->cursor_frame = start_frame;
    }
    if (ma_decoder_read_pcm_frames(&s->decoder, out_pcm, (ma_uint64)frame_count, &read_frames) != MA_SUCCESS &&
        read_frames == 0u) {
        return 0u;
    }
    s->cursor_frame += (uint32_t)read_frames;
    return (uint32_t)read_frames;
}

SageResult sage_audio_encoded_stream_create(SageAudioMixer* mixer,
                                            const void* encoded_bytes,
                                            size_t encoded_size,
                                            int32_t looping,
                                            const SageAllocator* allocator,
                                            SageAudioEncodedStream** out_stream,
                                            SageAudioClip* out_clip) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageAudioEncodedStream* s;
    ma_decoder_config dcfg;
    ma_uint64 total_frames = 0u;
    SageResult r;

    if (!mixer || !encoded_bytes || encoded_size == 0u || !out_stream || !out_clip) {
        return SAGE_ERR_ARGUMENT;
    }
    s = (SageAudioEncodedStream*)sage_calloc(&alloc, 1u, sizeof(*s));
    if (!s) return SAGE_ERR_NOMEM;
    s->allocator = alloc;
    s->looping = looping ? 1 : 0;

    dcfg = ma_decoder_config_init(ma_format_f32, 2u, sage_audio_sample_rate(mixer));
    if (ma_decoder_init_memory(encoded_bytes, encoded_size, &dcfg, &s->decoder) != MA_SUCCESS) {
        sage_free(&alloc, s);
        return SAGE_ERR_AUDIO;
    }
    s->decoder_ready = 1;
    if (ma_decoder_get_length_in_pcm_frames(&s->decoder, &total_frames) != MA_SUCCESS ||
        total_frames == 0u) {
        ma_decoder_uninit(&s->decoder);
        sage_free(&alloc, s);
        return SAGE_ERR_AUDIO;
    }
    s->frame_count = (uint32_t)total_frames;
    s->channels = s->decoder.outputChannels;

    r = sage_audio_clip_register_stream(mixer,
                                        encoded_stream_read_cb,
                                        s,
                                        s->frame_count,
                                        s->channels,
                                        0u,
                                        s->frame_count,
                                        0.0f,
                                        out_clip);
    if (r != SAGE_OK) {
        ma_decoder_uninit(&s->decoder);
        sage_free(&alloc, s);
        return r;
    }
    *out_stream = s;
    return SAGE_OK;
}

void sage_audio_encoded_stream_destroy(SageAudioEncodedStream* stream) {
    if (!stream) return;
    if (stream->decoder_ready) {
        ma_decoder_uninit(&stream->decoder);
        stream->decoder_ready = 0;
    }
    SageAllocator alloc = stream->allocator;
    sage_free(&alloc, stream);
}

/* =========================================================================
 * Data-Driven In-Vehicle Radio Station Scheduler (SAGEBIN1 + SageSky)
 * =========================================================================*/
typedef struct RadioStreamSlot {
    char name[48];
    SageAudioBankStream* stream;
    SageAudioClip clip;
    SageAudioEvent event;
    float duration_s;
    int valid;
} RadioStreamSlot;

typedef struct RadioStation {
    char name[48];
    float frequency_mhz;
    uint32_t track_count;
    RadioStreamSlot tracks[SAGE_RADIO_MAX_TRACKS_PER_STATION];
    RadioStreamSlot ident;
    RadioStreamSlot dj_day;
    RadioStreamSlot dj_night;
    RadioStreamSlot dj_storm;

    /* Live synchronized "on-air" program state */
    SageRadioSegmentKind seg_kind;
    uint32_t track_cursor;
    float seg_elapsed_s;
    float seg_duration_s;
    const RadioStreamSlot* active_slot;
} RadioStation;

struct SageRadio {
    SageAllocator allocator;
    SageAudioMixer* mixer;
    SageAudioBus radio_bus;
    uint32_t station_count;
    RadioStation stations[SAGE_RADIO_MAX_STATIONS];
    int32_t active_station; /* -1 = OFF */
    SageAudioVoiceHandle active_voice;
    uint32_t event_uid;
    SageRadioState state;
};

static void radio_copy_str(char dst[48], const char* src) {
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, 47u);
    dst[47] = '\0';
}

static int radio_load_slot(SageRadio* r,
                           const SageAudioBankView* bank,
                           const char* stream_name,
                           RadioStreamSlot* out_slot) {
    char ev_name[SAGE_AUDIO_NAME_CAPACITY];
    if (!stream_name || !stream_name[0]) return 0;
    memset(out_slot, 0, sizeof(*out_slot));
    if (sage_audio_bank_stream_create(r->mixer, bank, stream_name, 0, &r->allocator,
                                      &out_slot->stream, &out_slot->clip) != SAGE_OK) {
        return 0;
    }
    snprintf(ev_name, sizeof(ev_name), "radio_seg_%u", ++r->event_uid);
    if (sage_audio_event_create(r->mixer, ev_name, out_slot->clip, r->radio_bus,
                                0.0f, 1.0f, 0.85f, 1.0f, 1.0f, 2u, &out_slot->event) != SAGE_OK) {
        sage_audio_bank_stream_destroy(out_slot->stream);
        memset(out_slot, 0, sizeof(*out_slot));
        return 0;
    }
    radio_copy_str(out_slot->name, stream_name);
    {
        uint32_t sr = sage_audio_sample_rate(r->mixer);
        uint32_t frames = sage_audio_bank_stream_frame_count(out_slot->stream);
        out_slot->duration_s = (sr > 0u) ? ((float)frames / (float)sr) : 2.0f;
        if (out_slot->duration_s < 0.25f) out_slot->duration_s = 0.25f;
    }
    out_slot->valid = 1;
    return 1;
}

static void radio_destroy_slot(RadioStreamSlot* slot) {
    if (slot && slot->stream) {
        sage_audio_bank_stream_destroy(slot->stream);
        slot->stream = NULL;
        slot->valid = 0;
    }
}

static const RadioStreamSlot* radio_pick_dj_slot(const RadioStation* st, const SageSky* sky) {
    if (sky) {
        const SageWeatherState* w = sage_sky_state(sky);
        float tod = sage_sky_time_of_day(sky);
        if (w) {
            if ((w->rain_intensity > 0.35f || w->storm_intensity > 0.35f) && st->dj_storm.valid) {
                return &st->dj_storm;
            }
            if ((tod < 6.0f || tod >= 20.0f) && st->dj_night.valid) {
                return &st->dj_night;
            }
        }
    }
    if (st->dj_day.valid) return &st->dj_day;
    if (st->dj_night.valid) return &st->dj_night;
    if (st->dj_storm.valid) return &st->dj_storm;
    return NULL;
}

static void radio_start_active_voice(SageRadio* r) {
    if (r->active_voice != 0u) {
        (void)sage_audio_voice_stop(r->mixer, r->active_voice);
        r->active_voice = 0u;
    }
    if (r->active_station < 0 || (uint32_t)r->active_station >= r->station_count) {
        return;
    }
    const RadioStation* st = &r->stations[r->active_station];
    if (st->active_slot && st->active_slot->valid) {
        SageAudioSpatialDesc sp = sage_audio_spatial_default();
        /* Non-spatial cabin radio playback via standard 2D event? Use voice handle via 3D at listener
         * with occludable=0 & min_distance=1000m so it is stoppable cleanly on station switch! */
        sp.min_distance_m = 1000.0f;
        sp.max_distance_m = 2000.0f;
        sp.doppler_scale = 0.0f;
        sp.occludable = 0;
        sp.reverb_send = 0.12f;
        sp.priority = 220u;
        (void)sage_audio_event_emit_3d(r->mixer, st->active_slot->event, 1.0f, &sp, &r->active_voice);
    }
}

static void radio_sync_state(SageRadio* r) {
    r->state.active_station = r->active_station;
    r->state.station_count = r->station_count;
    if (r->active_station < 0 || (uint32_t)r->active_station >= r->station_count) {
        r->state.segment_kind = SAGE_RADIO_SEG_OFF;
        radio_copy_str(r->state.station_name, "OFF");
        r->state.frequency_mhz = 0.0f;
        r->state.current_clip_name[0] = '\0';
        r->state.segment_elapsed_s = 0.0f;
        r->state.segment_duration_s = 0.0f;
        r->state.signal_strength = 0.0f;
        return;
    }
    const RadioStation* st = &r->stations[r->active_station];
    r->state.segment_kind = st->seg_kind;
    radio_copy_str(r->state.station_name, st->name);
    r->state.frequency_mhz = st->frequency_mhz;
    radio_copy_str(r->state.current_clip_name,
                   st->active_slot ? st->active_slot->name : "");
    r->state.segment_elapsed_s = st->seg_elapsed_s;
    r->state.segment_duration_s = st->seg_duration_s;
    {
        SageAudioStats as;
        sage_audio_get_stats(r->mixer, &as);
        r->state.signal_strength = 1.0f - 0.35f * as.exterior_occlusion;
    }
}

/* Parses [Station0], [Station1], ... sections from a SAGEBIN1 schema into
 * r->stations (appending from r->station_count). Shared by create & reload. */
static void radio_parse_stations(SageRadio* r,
                                 const SageAudioBankView* bank,
                                 const SageSchemaView* schema) {
    uint32_t s;
    for (s = 0u; s < SAGE_RADIO_MAX_STATIONS; ++s) {
        char sec_name[32];
        uint32_t sidx = 0u;
        const char* st_name = NULL;
        float freq = 88.5f + (float)s * 4.2f;
        RadioStation* st;
        uint32_t t;

        snprintf(sec_name, sizeof(sec_name), "Station%u", s);
        if (sage_schema_find_struct(schema, sec_name, &sidx) != SAGE_OK) {
            continue;
        }
        st = &r->stations[r->station_count];
        memset(st, 0, sizeof(*st));
        if (sage_schema_read_str(schema, sidx, 0u, "name", &st_name) == SAGE_OK && st_name) {
            radio_copy_str(st->name, st_name);
        } else {
            radio_copy_str(st->name, sec_name);
        }
        (void)sage_schema_read_f32(schema, sidx, 0u, "frequency_mhz", &freq);
        st->frequency_mhz = freq;

        for (t = 0u; t < SAGE_RADIO_MAX_TRACKS_PER_STATION; ++t) {
            char key[24];
            const char* tr_name = NULL;
            snprintf(key, sizeof(key), "track%u", t);
            if (sage_schema_read_str(schema, sidx, 0u, key, &tr_name) == SAGE_OK && tr_name) {
                if (radio_load_slot(r, bank, tr_name, &st->tracks[st->track_count])) {
                    st->track_count++;
                }
            }
        }
        {
            const char* v = NULL;
            if (sage_schema_read_str(schema, sidx, 0u, "ident", &v) == SAGE_OK) {
                (void)radio_load_slot(r, bank, v, &st->ident);
            }
            v = NULL;
            if (sage_schema_read_str(schema, sidx, 0u, "dj_day", &v) == SAGE_OK) {
                (void)radio_load_slot(r, bank, v, &st->dj_day);
            }
            v = NULL;
            if (sage_schema_read_str(schema, sidx, 0u, "dj_night", &v) == SAGE_OK) {
                (void)radio_load_slot(r, bank, v, &st->dj_night);
            }
            v = NULL;
            if (sage_schema_read_str(schema, sidx, 0u, "dj_storm", &v) == SAGE_OK) {
                (void)radio_load_slot(r, bank, v, &st->dj_storm);
            }
        }

        if (st->track_count > 0u) {
            st->seg_kind = SAGE_RADIO_SEG_TRACK;
            st->track_cursor = 0u;
            st->active_slot = &st->tracks[0];
            st->seg_duration_s = st->active_slot->duration_s;
            st->seg_elapsed_s = 0.0f;
            r->station_count++;
        } else {
            radio_destroy_slot(&st->ident);
            radio_destroy_slot(&st->dj_day);
            radio_destroy_slot(&st->dj_night);
            radio_destroy_slot(&st->dj_storm);
        }
    }
}

SageRadio* sage_radio_create(SageAudioMixer* mixer,
                             const SageAudioBankView* bank,
                             const SageSchemaView* schema,
                             SageAudioBus radio_bus,
                             const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageRadio* r;
    if (!mixer || !bank || !schema) return NULL;

    r = (SageRadio*)sage_calloc(&alloc, 1u, sizeof(*r));
    if (!r) return NULL;
    r->allocator = alloc;
    r->mixer = mixer;
    r->radio_bus = radio_bus;
    r->active_station = -1;

    radio_parse_stations(r, bank, schema);
    radio_sync_state(r);
    return r;
}

/*
 * S5 authoring hot-reload: rebuilds stations from an updated SAGEBIN1 config
 * in place, preserving the tuned station index (clamped to the new count).
 * Playback restarts at the station's first track; audio objects are recreated.
 */
SageResult sage_radio_reload_schema(SageRadio* r,
                                    const SageAudioBankView* bank,
                                    const SageSchemaView* schema) {
    int32_t prev_active;
    uint32_t s, t;
    if (!r || !bank || !schema) return SAGE_ERR_ARGUMENT;
    prev_active = r->active_station;

    if (r->active_voice != 0u && r->mixer) {
        (void)sage_audio_voice_stop(r->mixer, r->active_voice);
        r->active_voice = 0u;
    }
    for (s = 0u; s < r->station_count; ++s) {
        RadioStation* st = &r->stations[s];
        for (t = 0u; t < st->track_count; ++t) radio_destroy_slot(&st->tracks[t]);
        radio_destroy_slot(&st->ident);
        radio_destroy_slot(&st->dj_day);
        radio_destroy_slot(&st->dj_night);
        radio_destroy_slot(&st->dj_storm);
        memset(st, 0, sizeof(*st));
    }
    r->station_count = 0u;
    radio_parse_stations(r, bank, schema);

    if (prev_active >= (int32_t)r->station_count)
        prev_active = r->station_count ? (int32_t)r->station_count - 1 : -1;
    r->active_station = -1;
    if (prev_active >= 0) {
        (void)sage_radio_set_station(r, prev_active);
    } else {
        radio_sync_state(r);
    }
    return SAGE_OK;
}

void sage_radio_destroy(SageRadio* r) {
    uint32_t s, t;
    if (!r) return;
    if (r->active_voice != 0u && r->mixer) {
        (void)sage_audio_voice_stop(r->mixer, r->active_voice);
        r->active_voice = 0u;
    }
    for (s = 0u; s < r->station_count; ++s) {
        RadioStation* st = &r->stations[s];
        for (t = 0u; t < st->track_count; ++t) {
            radio_destroy_slot(&st->tracks[t]);
        }
        radio_destroy_slot(&st->ident);
        radio_destroy_slot(&st->dj_day);
        radio_destroy_slot(&st->dj_night);
        radio_destroy_slot(&st->dj_storm);
    }
    SageAllocator alloc = r->allocator;
    sage_free(&alloc, r);
}

SageResult sage_radio_set_station(SageRadio* r, int32_t station_index) {
    if (!r) return SAGE_ERR_ARGUMENT;
    if (station_index < -1 || station_index >= (int32_t)r->station_count) {
        return SAGE_ERR_ARGUMENT;
    }
    if (r->active_station == station_index) return SAGE_OK;
    r->active_station = station_index;
    radio_start_active_voice(r);
    radio_sync_state(r);
    return SAGE_OK;
}

int32_t sage_radio_next_station(SageRadio* r) {
    int32_t next;
    if (!r || r->station_count == 0u) return -1;
    next = r->active_station + 1;
    if (next >= (int32_t)r->station_count) next = -1;
    (void)sage_radio_set_station(r, next);
    return r->active_station;
}

int32_t sage_radio_prev_station(SageRadio* r) {
    int32_t prev;
    if (!r || r->station_count == 0u) return -1;
    prev = r->active_station - 1;
    if (prev < -1) prev = (int32_t)r->station_count - 1;
    (void)sage_radio_set_station(r, prev);
    return r->active_station;
}

void sage_radio_update(SageRadio* r, const SageSky* sky, float dt_seconds) {
    uint32_t s;
    if (!r || dt_seconds <= 0.0f) return;

    /* Advance EVERY station's live clock so tuning away & back stays live on-air. */
    for (s = 0u; s < r->station_count; ++s) {
        RadioStation* st = &r->stations[s];
        int changed = 0;
        st->seg_elapsed_s += dt_seconds;
        while (st->seg_duration_s > 0.0f && st->seg_elapsed_s >= st->seg_duration_s) {
            st->seg_elapsed_s -= st->seg_duration_s;
            changed = 1;
            if (st->seg_kind == SAGE_RADIO_SEG_TRACK) {
                if (st->ident.valid) {
                    st->seg_kind = SAGE_RADIO_SEG_IDENT;
                    st->active_slot = &st->ident;
                } else {
                    const RadioStreamSlot* dj = radio_pick_dj_slot(st, sky);
                    if (dj) {
                        st->seg_kind = SAGE_RADIO_SEG_DJ_LINE;
                        st->active_slot = dj;
                    } else {
                        st->track_cursor = (st->track_cursor + 1u) % st->track_count;
                        st->active_slot = &st->tracks[st->track_cursor];
                    }
                }
            } else if (st->seg_kind == SAGE_RADIO_SEG_IDENT) {
                const RadioStreamSlot* dj = radio_pick_dj_slot(st, sky);
                if (dj) {
                    st->seg_kind = SAGE_RADIO_SEG_DJ_LINE;
                    st->active_slot = dj;
                } else {
                    st->seg_kind = SAGE_RADIO_SEG_TRACK;
                    st->track_cursor = (st->track_cursor + 1u) % st->track_count;
                    st->active_slot = &st->tracks[st->track_cursor];
                }
            } else {
                st->seg_kind = SAGE_RADIO_SEG_TRACK;
                st->track_cursor = (st->track_cursor + 1u) % st->track_count;
                st->active_slot = &st->tracks[st->track_cursor];
            }
            st->seg_duration_s = st->active_slot ? st->active_slot->duration_s : 1.0f;
        }
        if (changed && (int32_t)s == r->active_station) {
            radio_start_active_voice(r);
        }
    }

    radio_sync_state(r);
}

const SageRadioState* sage_radio_state(const SageRadio* r) {
    return r ? &r->state : NULL;
}

SageResult sage_radio_station_info(const SageRadio* r,
                                   uint32_t station_index,
                                   SageRadioStationInfo* out_info) {
    if (!r || !out_info || station_index >= r->station_count) return SAGE_ERR_ARGUMENT;
    memset(out_info, 0, sizeof(*out_info));
    radio_copy_str(out_info->name, r->stations[station_index].name);
    out_info->frequency_mhz = r->stations[station_index].frequency_mhz;
    out_info->track_count = r->stations[station_index].track_count;
    return SAGE_OK;
}
