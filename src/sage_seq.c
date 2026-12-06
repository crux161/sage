/*
 * SAGE M11 Timeline Sequencer & Deterministic SAGEBIN1 Checkpoints (sage_seq.c).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Multi-track timeline sequencer (Catmull-Rom / smoothstep camera keyframes,
 *     animation clip cues, audio event cues, and script event cues)
 *   - Deterministic checkpoint save/load encoded as a valid self-describing
 *     SAGEBIN1 IFF binary schema (SCHM/DATA/STRS/CHKS with XXH64 integrity hash)
 */
#include "sage/sage_seq.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <math.h>
#include <string.h>

struct SageSequencer {
    SageAllocator allocator;
    SageSeqCamKey cam_keys[SAGE_SEQ_MAX_CAM_KEYS];
    uint32_t cam_key_count;
    SageSeqCue cues[SAGE_SEQ_MAX_CUES];
    uint32_t cue_count;

    float duration_s;
    float time_s;
    int32_t loop;
    int32_t playing;
    int32_t finished;

    SageSeqCueCallback cue_cb;
    void* cue_cb_ud;
};

static void seq_copy_str(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static uint64_t bin1_xxh64(const void* data, size_t len) {
    return (uint64_t)XXH64(data, len, 0u);
}

static uint64_t bin1_hash_str(const char* s) {
    return s ? bin1_xxh64(s, strlen(s)) : 0u;
}

/* =========================================================================
 * Timeline Sequencer
 * =========================================================================*/
SageSequencer* sage_seq_create(const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageSequencer* seq = (SageSequencer*)sage_calloc(&alloc, 1u, sizeof(*seq));
    if (!seq) return NULL;
    seq->allocator = alloc;
    return seq;
}

void sage_seq_destroy(SageSequencer* seq) {
    if (!seq) return;
    SageAllocator alloc = seq->allocator;
    sage_free(&alloc, seq);
}

void sage_seq_clear(SageSequencer* seq) {
    if (!seq) return;
    seq->cam_key_count = 0u;
    seq->cue_count = 0u;
    seq->duration_s = 0.0f;
    seq->time_s = 0.0f;
    seq->loop = 0;
    seq->playing = 0;
    seq->finished = 0;
}

void sage_seq_set_duration(SageSequencer* seq, float duration_s, int32_t loop) {
    if (!seq) return;
    seq->duration_s = duration_s > 0.0f ? duration_s : 0.0f;
    seq->loop = loop ? 1 : 0;
}

SageResult sage_seq_add_cam_key(SageSequencer* seq, const SageSeqCamKey* key) {
    if (!seq || !key) return SAGE_ERR_ARGUMENT;
    if (seq->cam_key_count >= SAGE_SEQ_MAX_CAM_KEYS) return SAGE_ERR_NOMEM;
    /* Keep camera keys sorted by time_s */
    uint32_t pos = seq->cam_key_count;
    while (pos > 0u && seq->cam_keys[pos - 1u].time_s > key->time_s) {
        seq->cam_keys[pos] = seq->cam_keys[pos - 1u];
        pos--;
    }
    seq->cam_keys[pos] = *key;
    seq->cam_key_count++;
    if (key->time_s > seq->duration_s) seq->duration_s = key->time_s;
    return SAGE_OK;
}

SageResult sage_seq_add_cue(SageSequencer* seq, float time_s, SageSeqCueKind kind,
                            const char* name, float param) {
    if (!seq || !name) return SAGE_ERR_ARGUMENT;
    if (seq->cue_count >= SAGE_SEQ_MAX_CUES) return SAGE_ERR_NOMEM;
    SageSeqCue* c = &seq->cues[seq->cue_count++];
    memset(c, 0, sizeof(*c));
    c->time_s = time_s >= 0.0f ? time_s : 0.0f;
    c->kind = kind;
    seq_copy_str(c->target_name, sizeof(c->target_name), name);
    c->gain_or_param = param;
    c->fired = 0;
    if (c->time_s > seq->duration_s) seq->duration_s = c->time_s;
    return SAGE_OK;
}

void sage_seq_set_cue_callback(SageSequencer* seq, SageSeqCueCallback cb, void* user_data) {
    if (!seq) return;
    seq->cue_cb = cb;
    seq->cue_cb_ud = user_data;
}

void sage_seq_play(SageSequencer* seq) {
    if (!seq) return;
    if (seq->finished) {
        sage_seq_seek(seq, 0.0f);
    }
    seq->playing = 1;
    seq->finished = 0;
}

void sage_seq_pause(SageSequencer* seq) {
    if (seq) seq->playing = 0;
}

void sage_seq_stop(SageSequencer* seq) {
    if (!seq) return;
    seq->playing = 0;
    seq->finished = 0;
    sage_seq_seek(seq, 0.0f);
}

void sage_seq_seek(SageSequencer* seq, float time_s) {
    if (!seq) return;
    if (time_s < 0.0f) time_s = 0.0f;
    if (seq->duration_s > 0.0f && time_s > seq->duration_s) time_s = seq->duration_s;
    seq->time_s = time_s;
    seq->finished = (seq->duration_s > 0.0f && !seq->loop && time_s >= seq->duration_s) ? 1 : 0;
    for (uint32_t i = 0u; i < seq->cue_count; ++i) {
        seq->cues[i].fired = (seq->cues[i].time_s < time_s) ? 1 : 0;
    }
}

int32_t sage_seq_is_playing(const SageSequencer* seq) { return seq ? seq->playing : 0; }
int32_t sage_seq_is_finished(const SageSequencer* seq) { return seq ? seq->finished : 0; }
float sage_seq_time(const SageSequencer* seq) { return seq ? seq->time_s : 0.0f; }
float sage_seq_duration(const SageSequencer* seq) { return seq ? seq->duration_s : 0.0f; }

static void dispatch_cue(SageSequencer* seq, SageSeqCue* c, SageAudioMixer* audio, SageScriptVm* vm) {
    c->fired = 1;
    if (c->kind == SAGE_SEQ_CUE_AUDIO && audio && c->gain_or_param >= 1.0f) {
        (void)sage_audio_event_emit(audio, (SageAudioEvent)(uint32_t)c->gain_or_param, 1.0f);
    } else if (c->kind == SAGE_SEQ_CUE_SCRIPT && vm) {
        sage_script_post_event(vm, c->target_name);
    }
    if (seq->cue_cb) {
        seq->cue_cb(c->kind, c->target_name, c->gain_or_param, seq->cue_cb_ud);
    }
}

void sage_seq_update(SageSequencer* seq, float dt_seconds,
                     SageAudioMixer* audio, SageScriptVm* vm) {
    if (!seq || !seq->playing || dt_seconds <= 0.0f) return;
    float prev_t = seq->time_s;
    float next_t = prev_t + dt_seconds;

    /* Fire any cues with time_s <= next_t that haven't fired yet */
    for (uint32_t i = 0u; i < seq->cue_count; ++i) {
        SageSeqCue* c = &seq->cues[i];
        if (!c->fired && c->time_s <= next_t) {
            dispatch_cue(seq, c, audio, vm);
        }
    }

    if (seq->duration_s > 0.0f && next_t >= seq->duration_s) {
        if (seq->loop) {
            seq->time_s = fmodf(next_t, seq->duration_s);
            for (uint32_t i = 0u; i < seq->cue_count; ++i) seq->cues[i].fired = 0;
        } else {
            seq->time_s = seq->duration_s;
            seq->playing = 0;
            seq->finished = 1;
        }
    } else {
        seq->time_s = next_t;
    }
}

int32_t sage_seq_eval_camera(const SageSequencer* seq, SageCamera3D* out_camera) {
    if (!seq || !out_camera || seq->cam_key_count == 0u) return 0;
    *out_camera = sage_r3d_camera_default();

    if (seq->cam_key_count == 1u || seq->time_s <= seq->cam_keys[0].time_s) {
        const SageSeqCamKey* k = &seq->cam_keys[0];
        memcpy(out_camera->position, k->position, sizeof(float) * 3u);
        memcpy(out_camera->target, k->target, sizeof(float) * 3u);
        out_camera->fov_y_degrees = k->fov_y_degrees > 10.0f ? k->fov_y_degrees : 55.0f;
        return 1;
    }
    if (seq->time_s >= seq->cam_keys[seq->cam_key_count - 1u].time_s) {
        const SageSeqCamKey* k = &seq->cam_keys[seq->cam_key_count - 1u];
        memcpy(out_camera->position, k->position, sizeof(float) * 3u);
        memcpy(out_camera->target, k->target, sizeof(float) * 3u);
        out_camera->fov_y_degrees = k->fov_y_degrees > 10.0f ? k->fov_y_degrees : 55.0f;
        return 1;
    }

    uint32_t idx = 0u;
    while (idx + 1u < seq->cam_key_count && seq->cam_keys[idx + 1u].time_s < seq->time_s) {
        idx++;
    }
    const SageSeqCamKey* a = &seq->cam_keys[idx];
    const SageSeqCamKey* b = &seq->cam_keys[idx + 1u];
    float span = b->time_s - a->time_s;
    float u = (span > 1e-5f) ? ((seq->time_s - a->time_s) / span) : 0.0f;
    if (u < 0.0f) u = 0.0f; else if (u > 1.0f) u = 1.0f;
    /* Smooth cubic Hermite ease-in/out for cinematic camera glide */
    float s = u * u * (3.0f - 2.0f * u);
    for (int k = 0; k < 3; ++k) {
        out_camera->position[k] = a->position[k] + (b->position[k] - a->position[k]) * s;
        out_camera->target[k] = a->target[k] + (b->target[k] - a->target[k]) * s;
    }
    float fa = a->fov_y_degrees > 10.0f ? a->fov_y_degrees : 55.0f;
    float fb = b->fov_y_degrees > 10.0f ? b->fov_y_degrees : 55.0f;
    out_camera->fov_y_degrees = fa + (fb - fa) * s;
    return 1;
}

/* =========================================================================
 * Deterministic Checkpoint Save / Load (SAGEBIN1 Self-Describing IFF Schema)
 * =========================================================================*/
typedef struct Bin1CheckpointRow {
    uint32_t version;
    uint32_t mission_stage;
    uint32_t score;
    float elapsed_s;
    float player_x;
    float player_y;
    float player_z;
    float player_yaw_rad;
    float seq_time_s;
    uint32_t seq_playing;
    float sky_hour;
    uint32_t weather_preset;
    uint32_t objective_str_off;
} Bin1CheckpointRow;

typedef struct Bin1VarRow {
    uint32_t name_str_off;
    uint32_t val_type;
    float number_val_f32;
    uint32_t str_val_off;
} Bin1VarRow;

void sage_checkpoint_capture(SageCheckpointState* out_state,
                             const SageScriptVm* vm,
                             const SageSequencer* seq,
                             const SageSky* sky) {
    if (!out_state) return;
    out_state->version = 1u;
    if (seq) {
        out_state->seq_time_s = sage_seq_time(seq);
        out_state->seq_playing = sage_seq_is_playing(seq);
    }
    if (sky) {
        out_state->sky_hour = sage_sky_time_of_day(sky);
        const SageWeatherState* ws = sage_sky_state(sky);
        out_state->weather_preset = ws ? (uint32_t)ws->current_preset : 0u;
    }
    if (vm) {
        uint32_t n = sage_script_global_count(vm);
        if (n > SAGE_CHECKPOINT_MAX_VARS) n = SAGE_CHECKPOINT_MAX_VARS;
        out_state->var_count = n;
        for (uint32_t i = 0u; i < n; ++i) {
            const char* gname = NULL;
            SageScriptValue gval;
            if (sage_script_global_at(vm, i, &gname, &gval) == SAGE_OK && gname) {
                SageCheckpointVar* v = &out_state->vars[i];
                memset(v, 0, sizeof(*v));
                seq_copy_str(v->name, sizeof(v->name), gname);
                v->type = gval.type;
                v->number_val = gval.number;
                seq_copy_str(v->str_val, sizeof(v->str_val), gval.str);
            }
        }
    }
}

void sage_checkpoint_apply(const SageCheckpointState* state,
                           SageScriptVm* vm,
                           SageSequencer* seq,
                           SageSky* sky) {
    if (!state) return;
    if (seq) {
        sage_seq_seek(seq, state->seq_time_s);
        if (state->seq_playing) sage_seq_play(seq);
        else sage_seq_pause(seq);
    }
    if (sky) {
        sage_sky_set_time_of_day(sky, state->sky_hour);
        sage_sky_set_weather(sky, (SageWeatherPreset)state->weather_preset);
    }
    if (vm) {
        uint32_t n = state->var_count;
        if (n > SAGE_CHECKPOINT_MAX_VARS) n = SAGE_CHECKPOINT_MAX_VARS;
        for (uint32_t i = 0u; i < n; ++i) {
            const SageCheckpointVar* v = &state->vars[i];
            if (!v->name[0]) continue;
            if (v->type == SAGE_SCRIPT_VAL_STRING) {
                (void)sage_script_set_global_str(vm, v->name, v->str_val);
            } else if (v->type == SAGE_SCRIPT_VAL_NUMBER) {
                (void)sage_script_set_global_num(vm, v->name, v->number_val);
            }
        }
    }
}

static uint32_t append_str_table(char* table, uint32_t* io_len, uint32_t cap, const char* s) {
    uint32_t off = *io_len;
    size_t n = s ? strlen(s) : 0u;
    if (off + (uint32_t)n + 1u > cap) return 0u;
    if (n > 0u) memcpy(table + off, s, n);
    table[off + n] = '\0';
    *io_len = off + (uint32_t)n + 1u;
    return off;
}

SageResult sage_checkpoint_save_bin1(const SageCheckpointState* state,
                                     const SageAllocator* allocator,
                                     uint8_t** out_bytes,
                                     size_t* out_size) {
    if (!state || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();

    uint32_t var_count = state->var_count;
    if (var_count > SAGE_CHECKPOINT_MAX_VARS) var_count = SAGE_CHECKPOINT_MAX_VARS;

    /* Build STRS string table */
    char strs[4096];
    uint32_t strs_len = 0u;
    (void)append_str_table(strs, &strs_len, sizeof(strs), ""); /* offset 0 = empty string */

    Bin1CheckpointRow row;
    memset(&row, 0, sizeof(row));
    row.version = state->version ? state->version : 1u;
    row.mission_stage = state->mission_stage;
    row.score = state->score;
    row.elapsed_s = state->elapsed_s;
    row.player_x = state->player_pos[0];
    row.player_y = state->player_pos[1];
    row.player_z = state->player_pos[2];
    row.player_yaw_rad = state->player_yaw_rad;
    row.seq_time_s = state->seq_time_s;
    row.seq_playing = state->seq_playing ? 1u : 0u;
    row.sky_hour = state->sky_hour;
    row.weather_preset = state->weather_preset;
    row.objective_str_off = append_str_table(strs, &strs_len, sizeof(strs), state->objective_text);

    Bin1VarRow vrows[SAGE_CHECKPOINT_MAX_VARS];
    for (uint32_t i = 0u; i < var_count; ++i) {
        memset(&vrows[i], 0, sizeof(vrows[i]));
        vrows[i].name_str_off = append_str_table(strs, &strs_len, sizeof(strs), state->vars[i].name);
        vrows[i].val_type = (uint32_t)state->vars[i].type;
        vrows[i].number_val_f32 = (float)state->vars[i].number_val;
        vrows[i].str_val_off = append_str_table(strs, &strs_len, sizeof(strs), state->vars[i].str_val);
    }

    /* Self-describing SCHM descriptors (13 checkpoint fields + 4 script_var fields = 17 fields) */
    SageSchemaFieldDesc fields[17];
    memset(fields, 0, sizeof(fields));
    const struct { const char* name; uint32_t off; uint16_t ty; } cdef[13] = {
        { "version",        (uint32_t)offsetof(Bin1CheckpointRow, version),           SAGE_SCHEMA_FIELD_U32 },
        { "mission_stage",  (uint32_t)offsetof(Bin1CheckpointRow, mission_stage),     SAGE_SCHEMA_FIELD_U32 },
        { "score",          (uint32_t)offsetof(Bin1CheckpointRow, score),             SAGE_SCHEMA_FIELD_U32 },
        { "elapsed_s",      (uint32_t)offsetof(Bin1CheckpointRow, elapsed_s),         SAGE_SCHEMA_FIELD_F32 },
        { "player_x",       (uint32_t)offsetof(Bin1CheckpointRow, player_x),          SAGE_SCHEMA_FIELD_F32 },
        { "player_y",       (uint32_t)offsetof(Bin1CheckpointRow, player_y),          SAGE_SCHEMA_FIELD_F32 },
        { "player_z",       (uint32_t)offsetof(Bin1CheckpointRow, player_z),          SAGE_SCHEMA_FIELD_F32 },
        { "player_yaw_rad", (uint32_t)offsetof(Bin1CheckpointRow, player_yaw_rad),    SAGE_SCHEMA_FIELD_F32 },
        { "seq_time_s",     (uint32_t)offsetof(Bin1CheckpointRow, seq_time_s),        SAGE_SCHEMA_FIELD_F32 },
        { "seq_playing",    (uint32_t)offsetof(Bin1CheckpointRow, seq_playing),       SAGE_SCHEMA_FIELD_U32 },
        { "sky_hour",       (uint32_t)offsetof(Bin1CheckpointRow, sky_hour),          SAGE_SCHEMA_FIELD_F32 },
        { "weather_preset", (uint32_t)offsetof(Bin1CheckpointRow, weather_preset),    SAGE_SCHEMA_FIELD_U32 },
        { "objective",      (uint32_t)offsetof(Bin1CheckpointRow, objective_str_off), SAGE_SCHEMA_FIELD_STR }
    };
    for (int i = 0; i < 13; ++i) {
        fields[i].name_hash = bin1_hash_str(cdef[i].name);
        fields[i].offset = cdef[i].off;
        fields[i].field_type = cdef[i].ty;
    }
    const struct { const char* name; uint32_t off; uint16_t ty; } vdef[4] = {
        { "name",      (uint32_t)offsetof(Bin1VarRow, name_str_off),   SAGE_SCHEMA_FIELD_STR },
        { "val_type",  (uint32_t)offsetof(Bin1VarRow, val_type),       SAGE_SCHEMA_FIELD_U32 },
        { "number",    (uint32_t)offsetof(Bin1VarRow, number_val_f32), SAGE_SCHEMA_FIELD_F32 },
        { "str_val",   (uint32_t)offsetof(Bin1VarRow, str_val_off),    SAGE_SCHEMA_FIELD_STR }
    };
    for (int i = 0; i < 4; ++i) {
        fields[13 + i].name_hash = bin1_hash_str(vdef[i].name);
        fields[13 + i].offset = vdef[i].off;
        fields[13 + i].field_type = vdef[i].ty;
    }

    SageSchemaStructDesc structs[2];
    memset(structs, 0, sizeof(structs));
    structs[0].name_hash = bin1_hash_str("checkpoint");
    structs[0].layout_sig = bin1_xxh64(fields, sizeof(SageSchemaFieldDesc) * 13u);
    structs[0].stride = (uint32_t)sizeof(Bin1CheckpointRow);
    structs[0].instance_count = 1u;
    structs[0].data_offset = 0u;
    structs[0].first_field = 0u;
    structs[0].field_count = 13u;

    structs[1].name_hash = bin1_hash_str("script_var");
    structs[1].layout_sig = bin1_xxh64(fields + 13, sizeof(SageSchemaFieldDesc) * 4u);
    structs[1].stride = (uint32_t)sizeof(Bin1VarRow);
    structs[1].instance_count = var_count;
    structs[1].data_offset = (uint32_t)sizeof(Bin1CheckpointRow);
    structs[1].first_field = 13u;
    structs[1].field_count = 4u;

    uint32_t schm_body = 8u + (uint32_t)sizeof(structs) + (uint32_t)sizeof(fields);
    uint32_t data_body = (uint32_t)sizeof(Bin1CheckpointRow) + var_count * (uint32_t)sizeof(Bin1VarRow);
    uint32_t strs_body = strs_len;
    uint32_t chks_body = (uint32_t)sizeof(uint64_t);

    size_t total = 8u
        + (sizeof(SageSchemaIffChunk) + schm_body)
        + (sizeof(SageSchemaIffChunk) + data_body)
        + (sizeof(SageSchemaIffChunk) + strs_body)
        + (sizeof(SageSchemaIffChunk) + chks_body);

    uint8_t* buf = (uint8_t*)sage_alloc(&alloc, total);
    if (!buf) return SAGE_ERR_NOMEM;

    size_t off = 0u;
    memcpy(buf + off, SAGE_BIN1_MAGIC, 8u); off += 8u;

    /* SCHM */
    SageSchemaIffChunk ch;
    memcpy(ch.tag, "SCHM", 4u); ch.byte_size = schm_body;
    memcpy(buf + off, &ch, sizeof(ch)); off += sizeof(ch);
    uint32_t sc = 2u, fc = 17u;
    memcpy(buf + off, &sc, 4u); off += 4u;
    memcpy(buf + off, &fc, 4u); off += 4u;
    memcpy(buf + off, structs, sizeof(structs)); off += sizeof(structs);
    memcpy(buf + off, fields, sizeof(fields)); off += sizeof(fields);

    /* DATA */
    memcpy(ch.tag, "DATA", 4u); ch.byte_size = data_body;
    memcpy(buf + off, &ch, sizeof(ch)); off += sizeof(ch);
    memcpy(buf + off, &row, sizeof(row)); off += sizeof(row);
    if (var_count > 0u) {
        memcpy(buf + off, vrows, (size_t)var_count * sizeof(Bin1VarRow));
        off += (size_t)var_count * sizeof(Bin1VarRow);
    }

    /* STRS */
    memcpy(ch.tag, "STRS", 4u); ch.byte_size = strs_body;
    memcpy(buf + off, &ch, sizeof(ch)); off += sizeof(ch);
    memcpy(buf + off, strs, strs_body); off += strs_body;

    /* CHKS (XXH64 over all preceding bytes, matching sage_asset.c) */
    uint64_t hash = bin1_xxh64(buf, off);
    memcpy(ch.tag, "CHKS", 4u); ch.byte_size = chks_body;
    memcpy(buf + off, &ch, sizeof(ch)); off += sizeof(ch);
    memcpy(buf + off, &hash, sizeof(hash)); off += sizeof(hash);

    *out_bytes = buf;
    *out_size = off;
    return SAGE_OK;
}

SageResult sage_checkpoint_load_bin1(const uint8_t* bytes,
                                     size_t size,
                                     SageCheckpointState* out_state) {
    if (!bytes || size < 24u || !out_state) return SAGE_ERR_ARGUMENT;
    if (memcmp(bytes, SAGE_BIN1_MAGIC, 8u) != 0) return SAGE_ERR_ARGUMENT;

    SageSchemaView view;
    memset(&view, 0, sizeof(view));
    size_t off = 8u;
    int saw_schm = 0, saw_data = 0, saw_chks = 0;

    while (off + sizeof(SageSchemaIffChunk) <= size) {
        SageSchemaIffChunk ch;
        memcpy(&ch, bytes + off, sizeof(ch));
        size_t chunk_start = off;
        off += sizeof(ch);
        if (off + (size_t)ch.byte_size > size) return SAGE_ERR_ARGUMENT;
        const uint8_t* body = bytes + off;

        if (memcmp(ch.tag, "SCHM", 4u) == 0) {
            if (ch.byte_size < 8u) return SAGE_ERR_ARGUMENT;
            uint32_t sc = 0u, fc = 0u;
            memcpy(&sc, body, 4u);
            memcpy(&fc, body + 4u, 4u);
            size_t need = 8u + (size_t)sc * sizeof(SageSchemaStructDesc)
                             + (size_t)fc * sizeof(SageSchemaFieldDesc);
            if (need > ch.byte_size) return SAGE_ERR_ARGUMENT;
            view.struct_count = sc;
            view.structs = (const SageSchemaStructDesc*)(body + 8u);
            view.field_count = fc;
            view.fields = (const SageSchemaFieldDesc*)(body + 8u + (size_t)sc * sizeof(SageSchemaStructDesc));
            saw_schm = 1;
        } else if (memcmp(ch.tag, "DATA", 4u) == 0) {
            view.data_bytes = body;
            view.data_size = ch.byte_size;
            saw_data = 1;
        } else if (memcmp(ch.tag, "STRS", 4u) == 0) {
            view.string_table = (const char*)body;
            view.string_table_size = ch.byte_size;
        } else if (memcmp(ch.tag, "CHKS", 4u) == 0) {
            if (ch.byte_size != sizeof(uint64_t)) return SAGE_ERR_ARGUMENT;
            uint64_t expected = 0u;
            memcpy(&expected, body, sizeof(uint64_t));
            if (bin1_xxh64(bytes, chunk_start) != expected) return SAGE_ERR_ARGUMENT;
            saw_chks = 1;
        }
        off += ch.byte_size;
    }

    if (!saw_schm || !saw_data || !saw_chks) return SAGE_ERR_ARGUMENT;

    uint32_t ck_idx = 0u;
    if (sage_schema_find_struct(&view, "checkpoint", &ck_idx) != SAGE_OK) return SAGE_ERR_ARGUMENT;

    memset(out_state, 0, sizeof(*out_state));
    uint32_t uval = 0u;
    float fval = 0.0f;
    const char* sval = NULL;

    if (sage_schema_read_u32(&view, ck_idx, 0u, "version", &uval) == SAGE_OK) out_state->version = uval;
    if (sage_schema_read_u32(&view, ck_idx, 0u, "mission_stage", &uval) == SAGE_OK) out_state->mission_stage = uval;
    if (sage_schema_read_u32(&view, ck_idx, 0u, "score", &uval) == SAGE_OK) out_state->score = uval;
    if (sage_schema_read_f32(&view, ck_idx, 0u, "elapsed_s", &fval) == SAGE_OK) out_state->elapsed_s = fval;
    if (sage_schema_read_f32(&view, ck_idx, 0u, "player_x", &fval) == SAGE_OK) out_state->player_pos[0] = fval;
    if (sage_schema_read_f32(&view, ck_idx, 0u, "player_y", &fval) == SAGE_OK) out_state->player_pos[1] = fval;
    if (sage_schema_read_f32(&view, ck_idx, 0u, "player_z", &fval) == SAGE_OK) out_state->player_pos[2] = fval;
    if (sage_schema_read_f32(&view, ck_idx, 0u, "player_yaw_rad", &fval) == SAGE_OK) out_state->player_yaw_rad = fval;
    if (sage_schema_read_f32(&view, ck_idx, 0u, "seq_time_s", &fval) == SAGE_OK) out_state->seq_time_s = fval;
    if (sage_schema_read_u32(&view, ck_idx, 0u, "seq_playing", &uval) == SAGE_OK) out_state->seq_playing = (int32_t)uval;
    if (sage_schema_read_f32(&view, ck_idx, 0u, "sky_hour", &fval) == SAGE_OK) out_state->sky_hour = fval;
    if (sage_schema_read_u32(&view, ck_idx, 0u, "weather_preset", &uval) == SAGE_OK) out_state->weather_preset = uval;
    if (sage_schema_read_str(&view, ck_idx, 0u, "objective", &sval) == SAGE_OK && sval) {
        seq_copy_str(out_state->objective_text, sizeof(out_state->objective_text), sval);
    }

    uint32_t sv_idx = 0u;
    if (sage_schema_find_struct(&view, "script_var", &sv_idx) == SAGE_OK) {
        uint32_t n = view.structs[sv_idx].instance_count;
        if (n > SAGE_CHECKPOINT_MAX_VARS) n = SAGE_CHECKPOINT_MAX_VARS;
        out_state->var_count = n;
        for (uint32_t i = 0u; i < n; ++i) {
            SageCheckpointVar* v = &out_state->vars[i];
            if (sage_schema_read_str(&view, sv_idx, i, "name", &sval) == SAGE_OK && sval) {
                seq_copy_str(v->name, sizeof(v->name), sval);
            }
            if (sage_schema_read_u32(&view, sv_idx, i, "val_type", &uval) == SAGE_OK) {
                v->type = (SageScriptValType)uval;
            }
            if (sage_schema_read_f32(&view, sv_idx, i, "number", &fval) == SAGE_OK) {
                v->number_val = (double)fval;
            }
            if (sage_schema_read_str(&view, sv_idx, i, "str_val", &sval) == SAGE_OK && sval) {
                seq_copy_str(v->str_val, sizeof(v->str_val), sval);
            }
        }
    }
    return SAGE_OK;
}
