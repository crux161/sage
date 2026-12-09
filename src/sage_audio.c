/*
 * SAGE M8 Adaptive Audio Mixer (pure C99).
 *
 * Features:
 *   - Static PCM + demand-paged streaming clips (512-frame pages, zero mix-loop allocs)
 *   - 3D spatialization (inverse/linear/log attenuation, constant-power pan, Doppler)
 *   - Priority-based voice stealing & live stats
 *   - Physics raycast occlusion + per-voice / exterior-bus low-pass muffling
 *   - 4-delay-line Hadamard FDN reverb bus + spatial AABB reverb zones
 *   - Sample-accurate tempo transport, bar/beat-quantized stem fades & stingers
 */
#include "sage/sage_audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SAGE_AUDIO_DEFAULT_RATE 48000u
#define SAGE_AUDIO_DEFAULT_CLIPS 128u
#define SAGE_AUDIO_DEFAULT_VOICES 64u
#define SAGE_AUDIO_DEFAULT_STEMS 16u
#define SAGE_AUDIO_DEFAULT_EVENTS 64u
#define SAGE_AUDIO_DEFAULT_PARAMETERS 32u
#define SAGE_AUDIO_DEFAULT_BUSES 8u
#define SAGE_AUDIO_DEFAULT_CONTACTS 64u
#define SAGE_AUDIO_MAX_CLIPS 65535u
#define SAGE_AUDIO_MAX_VOICES 4096u
#define SAGE_AUDIO_MAX_STEMS 1024u
#define SAGE_AUDIO_MAX_EVENTS 4096u
#define SAGE_AUDIO_MAX_PARAMETERS 1024u
#define SAGE_AUDIO_MAX_BUSES 256u
#define SAGE_AUDIO_MAX_CONTACTS 4096u
#define SAGE_AUDIO_STREAM_PAGE_FRAMES 512u
#define SAGE_AUDIO_MAX_STINGERS 16u
#define SAGE_AUDIO_FDN_LINES 4u

typedef struct SageAudioClipSlot {
    const float* samples;
    SageAudioStreamReadFn stream_read;
    void* stream_user;
    float* stream_page;
    uint32_t stream_page_start;
    uint32_t stream_page_len;
    uint32_t frame_count;
    uint32_t channels;
    uint32_t loop_begin;
    uint32_t loop_end;
    float headroom_gain;
    int occupied;
} SageAudioClipSlot;

typedef struct SageAudioRamp {
    float value;
    float target;
    float step;
    uint64_t frames_left;
} SageAudioRamp;

typedef struct SageAudioBusSlot {
    char name[SAGE_AUDIO_NAME_CAPACITY];
    SageAudioRamp gain;
    int32_t is_exterior;
    float reverb_send;
    float lpf_state_l;
    float lpf_state_r;
    int occupied;
} SageAudioBusSlot;

typedef struct SageAudioParameterSlot {
    char name[SAGE_AUDIO_NAME_CAPACITY];
    SageAudioRamp value;
    int occupied;
} SageAudioParameterSlot;

typedef struct SageAudioStemSlot {
    char name[SAGE_AUDIO_NAME_CAPACITY];
    SageAudioClip clip;
    SageAudioBus bus;
    SageAudioParameter parameter;
    float parameter_minimum;
    float parameter_maximum;
    SageAudioRamp gain;
    int pending_fade;
    float pending_target;
    float pending_duration;
    SageAudioQuantize pending_quantize;
    int occupied;
} SageAudioStemSlot;

typedef struct SageAudioEventSlot {
    char name[SAGE_AUDIO_NAME_CAPACITY];
    SageAudioClip clip;
    SageAudioBus bus;
    float minimum_intensity;
    float full_gain_intensity;
    float gain;
    float pitch_at_minimum;
    float pitch_at_full_gain;
    uint32_t max_instances;
    int occupied;
} SageAudioEventSlot;

typedef struct SageAudioContactSlot {
    SageAudioContactProfile profile;
    uint64_t last_emitted_frame;
    int has_emitted;
    int occupied;
} SageAudioContactSlot;

typedef struct SageAudioVoice {
    SageAudioClip clip;
    SageAudioEvent event;
    SageAudioBus bus;
    double position;
    float gain;
    float pitch;
    float pan_l;
    float pan_r;
    float doppler_pitch;
    float spatial_gain;
    float occlusion;
    float occlusion_target;
    float lpf_l;
    float lpf_r;
    float reverb_send;
    int32_t is_spatial;
    int32_t occludable;
    int32_t looping;
    uint8_t priority;
    uint32_t generation;
    uint64_t start_frame;
    SageAudioSpatialDesc spatial;
    int active;
} SageAudioVoice;

typedef struct SageAudioStingerSlot {
    SageAudioEvent event;
    float intensity;
    SageAudioQuantize quantize;
    int pending;
} SageAudioStingerSlot;

typedef struct SageAudioReverbZoneSlot {
    SageAudioReverbZoneDesc desc;
    int occupied;
} SageAudioReverbZoneSlot;

typedef struct SageAudioFdn {
    float* lines[SAGE_AUDIO_FDN_LINES];
    uint32_t lengths[SAGE_AUDIO_FDN_LINES];
    uint32_t write_pos[SAGE_AUDIO_FDN_LINES];
    float lp_state[SAGE_AUDIO_FDN_LINES];
    float tail_energy;
} SageAudioFdn;

struct SageAudioMixer {
    uint32_t sample_rate;
    uint32_t max_clips;
    uint32_t clip_count;
    uint32_t max_voices;
    uint32_t max_stems;
    uint32_t stem_count;
    uint32_t max_events;
    uint32_t event_count;
    uint32_t max_parameters;
    uint32_t parameter_count;
    uint32_t max_buses;
    uint32_t bus_count;
    uint32_t max_contact_profiles;
    uint32_t contact_count;
    SageAudioClipSlot* clips;
    SageAudioVoice* voices;
    SageAudioStemSlot* stems;
    SageAudioEventSlot* events;
    SageAudioParameterSlot* parameters;
    SageAudioBusSlot* buses;
    SageAudioContactSlot* contacts;
    uint64_t transport_frame;
    uint64_t rendered_frames;
    int transport_playing;

    /* M8 tempo & quantized stingers */
    float bpm;
    uint32_t beats_per_bar;
    SageAudioStingerSlot stingers[SAGE_AUDIO_MAX_STINGERS];

    /* M8 3D listener, reverb zones, occlusion & FDN */
    SageAudioListener listener;
    SageAudioReverbZoneSlot reverb_zones[SAGE_AUDIO_MAX_REVERB_ZONES];
    SageAudioReverbPreset active_reverb_preset;
    float reverb_wet;
    float reverb_decay;
    float reverb_hf_damp;
    float exterior_occlusion;
    SageAudioFdn fdn;
    uint64_t stolen_voices;

    /* S5 editor mute: silence output while transport/state keep advancing. */
    int muted;
};

static int valid_name(const char* name) {
    size_t length;
    if (!name || !name[0]) return 0;
    length = strlen(name);
    return length < SAGE_AUDIO_NAME_CAPACITY;
}

static int valid_gain(float gain) {
    return isfinite(gain) && gain >= 0.0f && gain <= 4.0f;
}

static int valid_duration(float seconds) {
    return isfinite(seconds) && seconds >= 0.0f && seconds <= 3600.0f;
}

static float clamp_unit(float value) {
    if (!isfinite(value) || value <= 0.0f) return 0.0f;
    if (value >= 1.0f) return 1.0f;
    return value;
}

static float clampf_range(float v, float lo, float hi) {
    if (!isfinite(v) || v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void ramp_init(SageAudioRamp* ramp, float value) {
    ramp->value = value;
    ramp->target = value;
    ramp->step = 0.0f;
    ramp->frames_left = 0;
}

static void ramp_set(SageAudioMixer* mixer,
                     SageAudioRamp* ramp,
                     float target,
                     float seconds) {
    uint64_t frames = (uint64_t)ceil((double)seconds * mixer->sample_rate);
    ramp->target = target;
    if (frames == 0) {
        ramp_init(ramp, target);
        return;
    }
    ramp->frames_left = frames;
    ramp->step = (target - ramp->value) / (float)frames;
}

static float ramp_advance(SageAudioRamp* ramp) {
    if (ramp->frames_left) {
        ramp->value += ramp->step;
        ramp->frames_left--;
        if (!ramp->frames_left) {
            ramp->value = ramp->target;
            ramp->step = 0.0f;
        }
    }
    return ramp->value;
}

static int valid_clip_id(const SageAudioMixer* mixer, SageAudioClip clip) {
    return mixer && clip > 0 && clip <= mixer->clip_count &&
           mixer->clips[clip].occupied;
}

static int valid_bus_id(const SageAudioMixer* mixer, SageAudioBus bus) {
    return mixer && bus <= mixer->max_buses && mixer->buses[bus].occupied;
}

static int valid_parameter_id(const SageAudioMixer* mixer,
                              SageAudioParameter parameter) {
    return mixer && parameter > 0 && parameter <= mixer->parameter_count &&
           mixer->parameters[parameter].occupied;
}

static int valid_stem_id(const SageAudioMixer* mixer, SageAudioStem stem) {
    return mixer && stem > 0 && stem <= mixer->stem_count &&
           mixer->stems[stem].occupied;
}

static int valid_event_id(const SageAudioMixer* mixer, SageAudioEvent event) {
    return mixer && event > 0 && event <= mixer->event_count &&
           mixer->events[event].occupied;
}

static float bus_gain(const SageAudioMixer* mixer, SageAudioBus bus) {
    if (bus == 0) return mixer->buses[0].gain.value;
    return mixer->buses[bus].gain.value * mixer->buses[0].gain.value;
}

static SageAudioVoiceHandle make_voice_handle(uint32_t index, uint32_t gen) {
    return ((gen & 0xFFFFu) << 16) | ((index + 1u) & 0xFFFFu);
}

static int resolve_voice_handle(const SageAudioMixer* mixer,
                                SageAudioVoiceHandle handle,
                                uint32_t* out_index) {
    uint32_t idx;
    uint32_t gen;
    if (!mixer || handle == 0u) return 0;
    idx = (handle & 0xFFFFu);
    gen = (handle >> 16) & 0xFFFFu;
    if (idx == 0u || idx > mixer->max_voices) return 0;
    idx -= 1u;
    if (!mixer->voices[idx].active || (mixer->voices[idx].generation & 0xFFFFu) != gen) {
        return 0;
    }
    if (out_index) *out_index = idx;
    return 1;
}

static int fdn_init(SageAudioFdn* fdn, uint32_t sample_rate) {
    static const uint32_t kBasePrimes[SAGE_AUDIO_FDN_LINES] = {1129u, 1487u, 1901u, 2411u};
    uint32_t k;
    memset(fdn, 0, sizeof(*fdn));
    for (k = 0u; k < SAGE_AUDIO_FDN_LINES; ++k) {
        uint32_t len = (uint32_t)(((uint64_t)kBasePrimes[k] * sample_rate) / 48000u);
        if (len < 64u) len = 64u;
        fdn->lengths[k] = len;
        fdn->lines[k] = (float*)calloc(len, sizeof(float));
        if (!fdn->lines[k]) return 0;
    }
    return 1;
}

static void fdn_destroy(SageAudioFdn* fdn) {
    uint32_t k;
    for (k = 0u; k < SAGE_AUDIO_FDN_LINES; ++k) {
        free(fdn->lines[k]);
        fdn->lines[k] = NULL;
    }
}

static void free_mixer(SageAudioMixer* mixer) {
    uint32_t i;
    if (!mixer) return;
    if (mixer->clips) {
        for (i = 1u; i <= mixer->clip_count; ++i) {
            free(mixer->clips[i].stream_page);
        }
    }
    fdn_destroy(&mixer->fdn);
    free(mixer->clips);
    free(mixer->voices);
    free(mixer->stems);
    free(mixer->events);
    free(mixer->parameters);
    free(mixer->buses);
    free(mixer->contacts);
    free(mixer);
}

SageAudioConfig sage_audio_config_default(void) {
    SageAudioConfig config;
    config.sample_rate_hz = SAGE_AUDIO_DEFAULT_RATE;
    config.max_clips = SAGE_AUDIO_DEFAULT_CLIPS;
    config.max_voices = SAGE_AUDIO_DEFAULT_VOICES;
    config.max_stems = SAGE_AUDIO_DEFAULT_STEMS;
    config.max_events = SAGE_AUDIO_DEFAULT_EVENTS;
    config.max_parameters = SAGE_AUDIO_DEFAULT_PARAMETERS;
    config.max_buses = SAGE_AUDIO_DEFAULT_BUSES;
    config.max_contact_profiles = SAGE_AUDIO_DEFAULT_CONTACTS;
    return config;
}

SageAudioListener sage_audio_listener_default(void) {
    SageAudioListener l;
    memset(&l, 0, sizeof(l));
    l.forward[2] = -1.0f;
    l.up[1] = 1.0f;
    l.speed_of_sound_mps = 343.0f;
    return l;
}

SageAudioSpatialDesc sage_audio_spatial_default(void) {
    SageAudioSpatialDesc s;
    memset(&s, 0, sizeof(s));
    s.min_distance_m = 2.0f;
    s.max_distance_m = 60.0f;
    s.rolloff = 1.0f;
    s.doppler_scale = 1.0f;
    s.attenuation = SAGE_AUDIO_ATTEN_INVERSE;
    s.priority = 128u;
    s.occludable = 1;
    s.looping = 0;
    s.reverb_send = 0.5f;
    return s;
}

SageAudioReverbZoneDesc sage_audio_reverb_zone_default(SageAudioReverbPreset preset) {
    SageAudioReverbZoneDesc z;
    memset(&z, 0, sizeof(z));
    z.preset = preset;
    z.priority = 1;
    switch (preset) {
    case SAGE_AUDIO_REVERB_ROOM:
        z.wet_gain = 0.28f;
        z.decay_seconds = 0.85f;
        z.hf_damping = 0.45f;
        z.exterior_occlusion = 0.60f;
        break;
    case SAGE_AUDIO_REVERB_TUNNEL:
        z.wet_gain = 0.62f;
        z.decay_seconds = 2.10f;
        z.hf_damping = 0.28f;
        z.exterior_occlusion = 0.85f;
        break;
    case SAGE_AUDIO_REVERB_CANYON:
        z.wet_gain = 0.48f;
        z.decay_seconds = 2.80f;
        z.hf_damping = 0.35f;
        z.exterior_occlusion = 0.10f;
        break;
    case SAGE_AUDIO_REVERB_OUTDOOR:
    default:
        z.wet_gain = 0.0f;
        z.decay_seconds = 0.45f;
        z.hf_damping = 0.55f;
        z.exterior_occlusion = 0.0f;
        break;
    }
    return z;
}

SageAudioMixer* sage_audio_mixer_create(const SageAudioConfig* input_config) {
    SageAudioConfig config = input_config ? *input_config : sage_audio_config_default();
    SageAudioMixer* mixer;
    if (!config.sample_rate_hz) config.sample_rate_hz = SAGE_AUDIO_DEFAULT_RATE;
    if (!config.max_clips) config.max_clips = SAGE_AUDIO_DEFAULT_CLIPS;
    if (!config.max_voices) config.max_voices = SAGE_AUDIO_DEFAULT_VOICES;
    if (!config.max_stems) config.max_stems = SAGE_AUDIO_DEFAULT_STEMS;
    if (!config.max_events) config.max_events = SAGE_AUDIO_DEFAULT_EVENTS;
    if (!config.max_parameters) config.max_parameters = SAGE_AUDIO_DEFAULT_PARAMETERS;
    if (!config.max_buses) config.max_buses = SAGE_AUDIO_DEFAULT_BUSES;
    if (!config.max_contact_profiles)
        config.max_contact_profiles = SAGE_AUDIO_DEFAULT_CONTACTS;
    if (config.sample_rate_hz < 8000u || config.sample_rate_hz > 192000u ||
        config.max_clips > SAGE_AUDIO_MAX_CLIPS ||
        config.max_voices > SAGE_AUDIO_MAX_VOICES ||
        config.max_stems > SAGE_AUDIO_MAX_STEMS ||
        config.max_events > SAGE_AUDIO_MAX_EVENTS ||
        config.max_parameters > SAGE_AUDIO_MAX_PARAMETERS ||
        config.max_buses > SAGE_AUDIO_MAX_BUSES ||
        config.max_contact_profiles > SAGE_AUDIO_MAX_CONTACTS) return NULL;

    mixer = (SageAudioMixer*)calloc(1, sizeof(*mixer));
    if (!mixer) return NULL;
    mixer->sample_rate = config.sample_rate_hz;
    mixer->max_clips = config.max_clips;
    mixer->max_voices = config.max_voices;
    mixer->max_stems = config.max_stems;
    mixer->max_events = config.max_events;
    mixer->max_parameters = config.max_parameters;
    mixer->max_buses = config.max_buses;
    mixer->max_contact_profiles = config.max_contact_profiles;
    mixer->clips = (SageAudioClipSlot*)calloc((size_t)config.max_clips + 1u,
                                               sizeof(*mixer->clips));
    mixer->voices = (SageAudioVoice*)calloc(config.max_voices, sizeof(*mixer->voices));
    mixer->stems = (SageAudioStemSlot*)calloc((size_t)config.max_stems + 1u,
                                               sizeof(*mixer->stems));
    mixer->events = (SageAudioEventSlot*)calloc((size_t)config.max_events + 1u,
                                                 sizeof(*mixer->events));
    mixer->parameters = (SageAudioParameterSlot*)calloc(
        (size_t)config.max_parameters + 1u, sizeof(*mixer->parameters));
    mixer->buses = (SageAudioBusSlot*)calloc((size_t)config.max_buses + 1u,
                                              sizeof(*mixer->buses));
    mixer->contacts = (SageAudioContactSlot*)calloc(
        config.max_contact_profiles, sizeof(*mixer->contacts));
    if (!mixer->clips || !mixer->voices || !mixer->stems || !mixer->events ||
        !mixer->parameters || !mixer->buses || !mixer->contacts ||
        !fdn_init(&mixer->fdn, mixer->sample_rate)) {
        free_mixer(mixer);
        return NULL;
    }
    mixer->buses[0].occupied = 1;
    ramp_init(&mixer->buses[0].gain, 1.0f);
    mixer->bus_count = 1;
    mixer->bpm = 120.0f;
    mixer->beats_per_bar = 4u;
    mixer->listener = sage_audio_listener_default();
    mixer->active_reverb_preset = SAGE_AUDIO_REVERB_OUTDOOR;
    mixer->reverb_wet = 0.0f;
    mixer->reverb_decay = 0.5f;
    mixer->reverb_hf_damp = 0.45f;
    mixer->exterior_occlusion = 0.0f;
    return mixer;
}

void sage_audio_mixer_destroy(SageAudioMixer* mixer) {
    free_mixer(mixer);
}

uint32_t sage_audio_sample_rate(const SageAudioMixer* mixer) {
    return mixer ? mixer->sample_rate : 0;
}

void sage_audio_get_stats(const SageAudioMixer* mixer, SageAudioStats* out_stats) {
    uint32_t i;
    uint32_t active = 0u;
    uint32_t streams = 0u;
    if (!mixer || !out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    for (i = 0u; i < mixer->max_voices; ++i) {
        if (mixer->voices[i].active) {
            active++;
            if (mixer->clips[mixer->voices[i].clip].stream_read) streams++;
        }
    }
    for (i = 1u; i <= mixer->stem_count; ++i) {
        if (mixer->stems[i].occupied && mixer->transport_playing &&
            mixer->stems[i].gain.value > 1e-4f &&
            mixer->clips[mixer->stems[i].clip].stream_read) {
            streams++;
        }
    }
    out_stats->active_voices = active;
    out_stats->active_streams = streams;
    out_stats->stolen_voices = mixer->stolen_voices;
    sage_audio_music_position(mixer, &out_stats->current_bar, &out_stats->current_beat, NULL);
    out_stats->reverb_wet = mixer->reverb_wet;
    out_stats->exterior_occlusion = mixer->exterior_occlusion;
    out_stats->active_reverb_preset = mixer->active_reverb_preset;
}

SageResult sage_audio_clip_register(SageAudioMixer* mixer,
                                    const float* samples,
                                    uint32_t frame_count,
                                    uint32_t channels,
                                    SageAudioClip* out_clip) {
    size_t sample_count;
    size_t i;
    uint32_t id;
    if (!mixer || !samples || !frame_count || !out_clip ||
        (channels != 1u && channels != 2u)) return SAGE_ERR_ARGUMENT;
    if ((size_t)frame_count > ((size_t)-1) / channels) return SAGE_ERR_LIMIT;
    sample_count = (size_t)frame_count * channels;
    for (i = 0; i < sample_count; ++i) {
        if (!isfinite(samples[i]) || samples[i] < -1.0f || samples[i] > 1.0f)
            return SAGE_ERR_ARGUMENT;
    }
    if (mixer->clip_count >= mixer->max_clips) return SAGE_ERR_LIMIT;
    id = mixer->clip_count + 1u;
    memset(&mixer->clips[id], 0, sizeof(mixer->clips[id]));
    mixer->clips[id].samples = samples;
    mixer->clips[id].frame_count = frame_count;
    mixer->clips[id].channels = channels;
    mixer->clips[id].loop_begin = 0u;
    mixer->clips[id].loop_end = frame_count;
    mixer->clips[id].headroom_gain = 1.0f;
    mixer->clips[id].occupied = 1;
    mixer->clip_count = id;
    *out_clip = id;
    return SAGE_OK;
}

SageResult sage_audio_clip_register_stream(SageAudioMixer* mixer,
                                           SageAudioStreamReadFn read_fn,
                                           void* user_data,
                                           uint32_t frame_count,
                                           uint32_t channels,
                                           uint32_t loop_begin,
                                           uint32_t loop_end,
                                           float headroom_db,
                                           SageAudioClip* out_clip) {
    uint32_t id;
    float* page;
    if (!mixer || !read_fn || !frame_count || !out_clip ||
        (channels != 1u && channels != 2u) || !isfinite(headroom_db)) {
        return SAGE_ERR_ARGUMENT;
    }
    if (mixer->clip_count >= mixer->max_clips) return SAGE_ERR_LIMIT;
    page = (float*)calloc((size_t)SAGE_AUDIO_STREAM_PAGE_FRAMES * channels, sizeof(float));
    if (!page) return SAGE_ERR_NOMEM;

    id = mixer->clip_count + 1u;
    memset(&mixer->clips[id], 0, sizeof(mixer->clips[id]));
    mixer->clips[id].stream_read = read_fn;
    mixer->clips[id].stream_user = user_data;
    mixer->clips[id].stream_page = page;
    mixer->clips[id].frame_count = frame_count;
    mixer->clips[id].channels = channels;
    mixer->clips[id].loop_begin = (loop_begin < frame_count) ? loop_begin : 0u;
    mixer->clips[id].loop_end = (loop_end > mixer->clips[id].loop_begin && loop_end <= frame_count)
                                    ? loop_end
                                    : frame_count;
    mixer->clips[id].headroom_gain = powf(10.0f, clampf_range(headroom_db, -24.0f, 12.0f) * 0.05f);
    mixer->clips[id].occupied = 1;
    mixer->clip_count = id;
    *out_clip = id;
    return SAGE_OK;
}

SageResult sage_audio_bus_create(SageAudioMixer* mixer,
                                 const char* name,
                                 SageAudioBus* out_bus) {
    uint32_t id;
    uint32_t i;
    if (!mixer || !valid_name(name) || !out_bus) return SAGE_ERR_ARGUMENT;
    for (i = 1; i <= mixer->max_buses; ++i) {
        if (mixer->buses[i].occupied && strcmp(mixer->buses[i].name, name) == 0)
            return SAGE_ERR_ARGUMENT;
    }
    if (mixer->bus_count > mixer->max_buses) return SAGE_ERR_LIMIT;
    id = mixer->bus_count;
    mixer->bus_count++;
    memset(&mixer->buses[id], 0, sizeof(mixer->buses[id]));
    (void)strcpy(mixer->buses[id].name, name);
    mixer->buses[id].occupied = 1;
    ramp_init(&mixer->buses[id].gain, 1.0f);
    *out_bus = id;
    return SAGE_OK;
}

SageResult sage_audio_bus_fade(SageAudioMixer* mixer,
                               SageAudioBus bus,
                               float gain,
                               float duration_seconds) {
    if (!valid_bus_id(mixer, bus) || !valid_gain(gain) ||
        !valid_duration(duration_seconds)) return SAGE_ERR_ARGUMENT;
    ramp_set(mixer, &mixer->buses[bus].gain, gain, duration_seconds);
    return SAGE_OK;
}

SageResult sage_audio_bus_set_exterior(SageAudioMixer* mixer,
                                       SageAudioBus bus,
                                       int32_t is_exterior) {
    if (!valid_bus_id(mixer, bus) || bus == 0u) return SAGE_ERR_ARGUMENT;
    mixer->buses[bus].is_exterior = is_exterior ? 1 : 0;
    return SAGE_OK;
}

SageResult sage_audio_bus_set_reverb_send(SageAudioMixer* mixer,
                                          SageAudioBus bus,
                                          float send_gain) {
    if (!valid_bus_id(mixer, bus) || !isfinite(send_gain)) return SAGE_ERR_ARGUMENT;
    mixer->buses[bus].reverb_send = clamp_unit(send_gain);
    return SAGE_OK;
}

float sage_audio_bus_get_occlusion(const SageAudioMixer* mixer, SageAudioBus bus) {
    if (!valid_bus_id(mixer, bus)) return 0.0f;
    return mixer->buses[bus].is_exterior ? mixer->exterior_occlusion : 0.0f;
}

SageResult sage_audio_parameter_create(SageAudioMixer* mixer,
                                       const char* name,
                                       float initial_value,
                                       SageAudioParameter* out_parameter) {
    uint32_t id;
    uint32_t i;
    if (!mixer || !valid_name(name) || !isfinite(initial_value) || !out_parameter)
        return SAGE_ERR_ARGUMENT;
    for (i = 1; i <= mixer->parameter_count; ++i) {
        if (strcmp(mixer->parameters[i].name, name) == 0) return SAGE_ERR_ARGUMENT;
    }
    if (mixer->parameter_count >= mixer->max_parameters) return SAGE_ERR_LIMIT;
    id = mixer->parameter_count + 1u;
    (void)strcpy(mixer->parameters[id].name, name);
    mixer->parameters[id].occupied = 1;
    ramp_init(&mixer->parameters[id].value, initial_value);
    mixer->parameter_count = id;
    *out_parameter = id;
    return SAGE_OK;
}

SageResult sage_audio_parameter_fade(SageAudioMixer* mixer,
                                     SageAudioParameter parameter,
                                     float value,
                                     float duration_seconds) {
    if (!valid_parameter_id(mixer, parameter) || !isfinite(value) ||
        !valid_duration(duration_seconds)) return SAGE_ERR_ARGUMENT;
    ramp_set(mixer, &mixer->parameters[parameter].value, value, duration_seconds);
    return SAGE_OK;
}

SageResult sage_audio_stem_create(SageAudioMixer* mixer,
                                  const char* name,
                                  SageAudioClip clip,
                                  SageAudioBus bus,
                                  SageAudioStem* out_stem) {
    uint32_t id;
    uint32_t i;
    if (!mixer || !valid_name(name) || !valid_clip_id(mixer, clip) ||
        !valid_bus_id(mixer, bus) || !out_stem) return SAGE_ERR_ARGUMENT;
    for (i = 1; i <= mixer->stem_count; ++i) {
        if (strcmp(mixer->stems[i].name, name) == 0) return SAGE_ERR_ARGUMENT;
    }
    if (mixer->stem_count >= mixer->max_stems) return SAGE_ERR_LIMIT;
    id = mixer->stem_count + 1u;
    memset(&mixer->stems[id], 0, sizeof(mixer->stems[id]));
    (void)strcpy(mixer->stems[id].name, name);
    mixer->stems[id].clip = clip;
    mixer->stems[id].bus = bus;
    mixer->stems[id].occupied = 1;
    ramp_init(&mixer->stems[id].gain, 0.0f);
    mixer->stem_count = id;
    *out_stem = id;
    return SAGE_OK;
}

SageResult sage_audio_stem_bind_parameter(SageAudioMixer* mixer,
                                          SageAudioStem stem,
                                          SageAudioParameter parameter,
                                          float minimum,
                                          float maximum) {
    if (!valid_stem_id(mixer, stem) || parameter > mixer->parameter_count ||
        (parameter && !valid_parameter_id(mixer, parameter))) return SAGE_ERR_ARGUMENT;
    if (parameter && (!isfinite(minimum) || !isfinite(maximum) || minimum >= maximum))
        return SAGE_ERR_ARGUMENT;
    mixer->stems[stem].parameter = parameter;
    mixer->stems[stem].parameter_minimum = minimum;
    mixer->stems[stem].parameter_maximum = maximum;
    return SAGE_OK;
}

SageResult sage_audio_stem_fade(SageAudioMixer* mixer,
                                SageAudioStem stem,
                                float gain,
                                float duration_seconds) {
    if (!valid_stem_id(mixer, stem) || !valid_gain(gain) ||
        !valid_duration(duration_seconds)) return SAGE_ERR_ARGUMENT;
    mixer->stems[stem].pending_fade = 0;
    ramp_set(mixer, &mixer->stems[stem].gain, gain, duration_seconds);
    return SAGE_OK;
}

SageResult sage_audio_stem_fade_quantized(SageAudioMixer* mixer,
                                          SageAudioStem stem,
                                          float gain,
                                          float duration_seconds,
                                          SageAudioQuantize quantize) {
    if (!valid_stem_id(mixer, stem) || !valid_gain(gain) ||
        !valid_duration(duration_seconds)) return SAGE_ERR_ARGUMENT;
    if (quantize == SAGE_AUDIO_QUANTIZE_IMMEDIATE || !mixer->transport_playing) {
        return sage_audio_stem_fade(mixer, stem, gain, duration_seconds);
    }
    mixer->stems[stem].pending_fade = 1;
    mixer->stems[stem].pending_target = gain;
    mixer->stems[stem].pending_duration = duration_seconds;
    mixer->stems[stem].pending_quantize = quantize;
    return SAGE_OK;
}

SageResult sage_audio_music_set_tempo(SageAudioMixer* mixer,
                                      float bpm,
                                      uint32_t beats_per_bar) {
    if (!mixer || !isfinite(bpm) || bpm < 30.0f || bpm > 300.0f ||
        beats_per_bar == 0u || beats_per_bar > 16u) {
        return SAGE_ERR_ARGUMENT;
    }
    mixer->bpm = bpm;
    mixer->beats_per_bar = beats_per_bar;
    return SAGE_OK;
}

static uint64_t frames_per_beat(const SageAudioMixer* mixer) {
    double fpb = ((double)mixer->sample_rate * 60.0) / (double)(mixer->bpm > 1.0f ? mixer->bpm : 120.0f);
    if (fpb < 1.0) fpb = 1.0;
    return (uint64_t)llround(fpb);
}

void sage_audio_music_position(const SageAudioMixer* mixer,
                               uint32_t* out_bar,
                               uint32_t* out_beat,
                               float* out_beat_fraction) {
    uint64_t fpb, total_beats, bpb;
    if (!mixer) return;
    fpb = frames_per_beat(mixer);
    bpb = mixer->beats_per_bar ? mixer->beats_per_bar : 4u;
    total_beats = mixer->transport_frame / fpb;
    if (out_bar) *out_bar = (uint32_t)(total_beats / bpb);
    if (out_beat) *out_beat = (uint32_t)(total_beats % bpb);
    if (out_beat_fraction) *out_beat_fraction = (float)(mixer->transport_frame % fpb) / (float)fpb;
}

SageResult sage_audio_music_start(SageAudioMixer* mixer, int restart_transport) {
    if (!mixer || (restart_transport != 0 && restart_transport != 1))
        return SAGE_ERR_ARGUMENT;
    if (restart_transport) mixer->transport_frame = 0;
    mixer->transport_playing = 1;
    return SAGE_OK;
}

SageResult sage_audio_music_pause(SageAudioMixer* mixer) {
    if (!mixer) return SAGE_ERR_ARGUMENT;
    mixer->transport_playing = 0;
    return SAGE_OK;
}

SageResult sage_audio_event_create(SageAudioMixer* mixer,
                                   const char* name,
                                   SageAudioClip clip,
                                   SageAudioBus bus,
                                   float minimum_intensity,
                                   float full_gain_intensity,
                                   float gain,
                                   float pitch_at_minimum,
                                   float pitch_at_full_gain,
                                   uint32_t max_instances,
                                   SageAudioEvent* out_event) {
    uint32_t id;
    uint32_t i;
    if (!mixer || !valid_name(name) || !valid_clip_id(mixer, clip) ||
        !valid_bus_id(mixer, bus) || !out_event ||
        !isfinite(minimum_intensity) || !isfinite(full_gain_intensity) ||
        minimum_intensity < 0.0f || full_gain_intensity <= minimum_intensity ||
        !valid_gain(gain) || !isfinite(pitch_at_minimum) ||
        !isfinite(pitch_at_full_gain) || pitch_at_minimum <= 0.0f ||
        pitch_at_full_gain <= 0.0f || pitch_at_minimum > 8.0f ||
        pitch_at_full_gain > 8.0f) return SAGE_ERR_ARGUMENT;
    for (i = 1; i <= mixer->event_count; ++i) {
        if (strcmp(mixer->events[i].name, name) == 0) return SAGE_ERR_ARGUMENT;
    }
    if (mixer->event_count >= mixer->max_events) return SAGE_ERR_LIMIT;
    id = mixer->event_count + 1u;
    (void)strcpy(mixer->events[id].name, name);
    mixer->events[id].clip = clip;
    mixer->events[id].bus = bus;
    mixer->events[id].minimum_intensity = minimum_intensity;
    mixer->events[id].full_gain_intensity = full_gain_intensity;
    mixer->events[id].gain = gain;
    mixer->events[id].pitch_at_minimum = pitch_at_minimum;
    mixer->events[id].pitch_at_full_gain = pitch_at_full_gain;
    mixer->events[id].max_instances = max_instances;
    mixer->events[id].occupied = 1;
    mixer->event_count = id;
    *out_event = id;
    return SAGE_OK;
}

static void compute_spatial_params(const SageAudioListener* listener,
                                   SageAudioVoice* voice) {
    const SageAudioSpatialDesc* sp = &voice->spatial;
    float dx = sp->position_m[0] - listener->position_m[0];
    float dy = sp->position_m[1] - listener->position_m[1];
    float dz = sp->position_m[2] - listener->position_m[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    float min_d = (sp->min_distance_m > 0.05f) ? sp->min_distance_m : 0.05f;
    float max_d = (sp->max_distance_m > min_d) ? sp->max_distance_m : (min_d + 1.0f);
    float rolloff = (sp->rolloff >= 0.0f) ? sp->rolloff : 1.0f;
    float atten = 1.0f;

    if (dist >= max_d) {
        atten = 0.0f;
    } else if (dist > min_d) {
        float t = (dist - min_d) / (max_d - min_d);
        if (sp->attenuation == SAGE_AUDIO_ATTEN_LINEAR) {
            atten = 1.0f - t;
        } else if (sp->attenuation == SAGE_AUDIO_ATTEN_LOGARITHMIC) {
            atten = 1.0f / (1.0f + rolloff * logf(1.0f + (dist - min_d) / min_d));
            atten *= (1.0f - t * t); /* smooth fade to zero at max_distance */
        } else {
            atten = min_d / (min_d + rolloff * (dist - min_d));
            atten *= (1.0f - t * t * t);
        }
    }
    voice->spatial_gain = clamp_unit(atten);

    /* Listener right vector = normalize(cross(forward, up)) */
    float f[3] = {listener->forward[0], listener->forward[1], listener->forward[2]};
    float u[3] = {listener->up[0], listener->up[1], listener->up[2]};
    float r[3] = {
        f[1] * u[2] - f[2] * u[1],
        f[2] * u[0] - f[0] * u[2],
        f[0] * u[1] - f[1] * u[0]
    };
    float rlen = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    if (rlen > 1e-5f) {
        r[0] /= rlen; r[1] /= rlen; r[2] /= rlen;
    } else {
        r[0] = 1.0f; r[1] = 0.0f; r[2] = 0.0f;
    }

    float pan = 0.0f;
    float doppler = 1.0f;
    if (dist > 1e-4f) {
        float dir[3] = {dx / dist, dy / dist, dz / dist};
        pan = clampf_range(dir[0] * r[0] + dir[1] * r[1] + dir[2] * r[2], -1.0f, 1.0f);
        if (sp->doppler_scale > 0.0f) {
            float c = (listener->speed_of_sound_mps > 50.0f) ? listener->speed_of_sound_mps : 343.0f;
            float vl = listener->velocity_mps[0] * dir[0] +
                       listener->velocity_mps[1] * dir[1] +
                       listener->velocity_mps[2] * dir[2];
            float vs = sp->velocity_mps[0] * dir[0] +
                       sp->velocity_mps[1] * dir[1] +
                       sp->velocity_mps[2] * dir[2];
            float num = c + vl * sp->doppler_scale;
            float den = c + vs * sp->doppler_scale;
            if (den < 20.0f) den = 20.0f;
            if (num < 20.0f) num = 20.0f;
            doppler = clampf_range(num / den, 0.5f, 2.0f);
        }
    }
    {
        float ang = (pan + 1.0f) * (float)(M_PI * 0.25);
        voice->pan_l = cosf(ang);
        voice->pan_r = sinf(ang);
    }
    voice->doppler_pitch = doppler;
}

static SageResult event_emit_internal(SageAudioMixer* mixer,
                                      SageAudioEvent event,
                                      float intensity,
                                      float gain_scale,
                                      float pitch_scale,
                                      const SageAudioSpatialDesc* spatial,
                                      SageAudioVoiceHandle* out_voice) {
    SageAudioEventSlot* descriptor;
    SageAudioVoice* voice = NULL;
    uint32_t chosen_idx = UINT32_MAX;
    uint32_t i;
    uint32_t matching_voices = 0;
    float normalized;
    uint8_t incoming_prio = spatial ? spatial->priority : 128u;
    if (out_voice) *out_voice = 0u;
    if (!valid_event_id(mixer, event) || !isfinite(intensity) || intensity < 0.0f ||
        !valid_gain(gain_scale) || !isfinite(pitch_scale) ||
        pitch_scale <= 0.0f || pitch_scale > 8.0f)
        return SAGE_ERR_ARGUMENT;
    descriptor = &mixer->events[event];
    if (intensity <= descriptor->minimum_intensity) return SAGE_OK;
    normalized = clamp_unit((intensity - descriptor->minimum_intensity) /
                            (descriptor->full_gain_intensity -
                             descriptor->minimum_intensity));

    for (i = 0; i < mixer->max_voices; ++i) {
        if (!mixer->voices[i].active) {
            if (!voice) {
                voice = &mixer->voices[i];
                chosen_idx = i;
            }
        } else if (mixer->voices[i].event == event) {
            matching_voices++;
        }
    }
    if (descriptor->max_instances && matching_voices >= descriptor->max_instances)
        return SAGE_OK;

    /* Priority voice stealing: only steal a strictly lower-priority active voice. */
    if (!voice) {
        uint32_t victim_idx = UINT32_MAX;
        uint8_t lowest_prio = incoming_prio;
        float lowest_aud = 1e9f;
        uint64_t oldest_start = UINT64_MAX;
        for (i = 0; i < mixer->max_voices; ++i) {
            const SageAudioVoice* v = &mixer->voices[i];
            if (!v->active) continue;
            if (v->priority < incoming_prio) {
                float aud = v->gain * (v->is_spatial ? v->spatial_gain : 1.0f);
                if (v->priority < lowest_prio ||
                    (v->priority == lowest_prio && aud < lowest_aud) ||
                    (v->priority == lowest_prio && aud == lowest_aud && v->start_frame < oldest_start)) {
                    lowest_prio = v->priority;
                    lowest_aud = aud;
                    oldest_start = v->start_frame;
                    victim_idx = i;
                }
            }
        }
        if (victim_idx == UINT32_MAX) return SAGE_ERR_LIMIT;
        voice = &mixer->voices[victim_idx];
        chosen_idx = victim_idx;
        mixer->stolen_voices++;
    }

    {
        uint32_t next_gen = (voice->generation + 1u) & 0xFFFFu;
        if (next_gen == 0u) next_gen = 1u;
        memset(voice, 0, sizeof(*voice));
        voice->generation = next_gen;
    }
    voice->clip = descriptor->clip;
    voice->event = event;
    voice->bus = descriptor->bus;
    voice->position = 0.0;
    voice->gain = descriptor->gain * normalized * gain_scale;
    voice->pitch = (descriptor->pitch_at_minimum +
                    (descriptor->pitch_at_full_gain - descriptor->pitch_at_minimum) *
                        normalized) * pitch_scale;
    voice->priority = incoming_prio;
    voice->start_frame = mixer->rendered_frames;
    voice->pan_l = 1.0f;
    voice->pan_r = 1.0f;
    voice->doppler_pitch = 1.0f;
    voice->spatial_gain = 1.0f;
    voice->reverb_send = mixer->buses[descriptor->bus].reverb_send;
    if (spatial) {
        voice->is_spatial = 1;
        voice->spatial = *spatial;
        voice->occludable = spatial->occludable ? 1 : 0;
        voice->looping = spatial->looping ? 1 : 0;
        voice->reverb_send = clamp_unit(spatial->reverb_send);
        compute_spatial_params(&mixer->listener, voice);
    }
    voice->active = 1;
    if (out_voice) *out_voice = make_voice_handle(chosen_idx, voice->generation);
    return SAGE_OK;
}

SageResult sage_audio_event_emit(SageAudioMixer* mixer,
                                 SageAudioEvent event,
                                 float intensity) {
    return event_emit_internal(mixer, event, intensity, 1.0f, 1.0f, NULL, NULL);
}

SageResult sage_audio_stinger_queue(SageAudioMixer* mixer,
                                    SageAudioEvent event,
                                    float intensity,
                                    SageAudioQuantize quantize) {
    uint32_t i;
    if (!valid_event_id(mixer, event) || !isfinite(intensity) || intensity < 0.0f) {
        return SAGE_ERR_ARGUMENT;
    }
    if (quantize == SAGE_AUDIO_QUANTIZE_IMMEDIATE || !mixer->transport_playing) {
        return sage_audio_event_emit(mixer, event, intensity);
    }
    for (i = 0u; i < SAGE_AUDIO_MAX_STINGERS; ++i) {
        if (!mixer->stingers[i].pending) {
            mixer->stingers[i].event = event;
            mixer->stingers[i].intensity = intensity;
            mixer->stingers[i].quantize = quantize;
            mixer->stingers[i].pending = 1;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

SageResult sage_audio_trigger_emit(SageAudioMixer* mixer,
                                   const SageAudioTrigger* trigger,
                                   float intensity) {
    if (!mixer || !trigger || !valid_gain(trigger->gain) ||
        !isfinite(trigger->pitch) || trigger->pitch <= 0.0f || trigger->pitch > 8.0f)
        return SAGE_ERR_ARGUMENT;
    return event_emit_internal(mixer, (SageAudioEvent)trigger->event_id,
                               intensity, trigger->gain, trigger->pitch, NULL, NULL);
}

SageResult sage_audio_entity_trigger_emit(SageAudioMixer* mixer,
                                          const SageWorld* world,
                                          SageEntity entity,
                                          float intensity) {
    const SageAudioTrigger* trigger;
    if (!mixer || !world) return SAGE_ERR_ARGUMENT;
    if (!sage_ecs_entity_alive(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    trigger = sage_ecs_audio_trigger_get(world, entity);
    if (!trigger) return SAGE_ERR_NOT_FOUND;
    return sage_audio_trigger_emit(mixer, trigger, intensity);
}

SageResult sage_audio_listener_set(SageAudioMixer* mixer,
                                   const SageAudioListener* listener) {
    uint32_t i;
    if (!mixer || !listener) return SAGE_ERR_ARGUMENT;
    mixer->listener = *listener;
    if (mixer->listener.speed_of_sound_mps <= 0.0f) {
        mixer->listener.speed_of_sound_mps = 343.0f;
    }
    for (i = 0u; i < mixer->max_voices; ++i) {
        if (mixer->voices[i].active && mixer->voices[i].is_spatial) {
            compute_spatial_params(&mixer->listener, &mixer->voices[i]);
        }
    }
    return SAGE_OK;
}

SageResult sage_audio_event_emit_3d(SageAudioMixer* mixer,
                                    SageAudioEvent event,
                                    float intensity,
                                    const SageAudioSpatialDesc* spatial,
                                    SageAudioVoiceHandle* out_voice) {
    SageAudioSpatialDesc def;
    if (!spatial) {
        def = sage_audio_spatial_default();
        spatial = &def;
    }
    return event_emit_internal(mixer, event, intensity, 1.0f, 1.0f, spatial, out_voice);
}

SageResult sage_audio_voice_update_3d(SageAudioMixer* mixer,
                                      SageAudioVoiceHandle voice_handle,
                                      const SageAudioSpatialDesc* spatial) {
    uint32_t idx = 0u;
    if (!mixer || !spatial) return SAGE_ERR_ARGUMENT;
    if (!resolve_voice_handle(mixer, voice_handle, &idx)) return SAGE_ERR_NOT_FOUND;
    mixer->voices[idx].spatial = *spatial;
    mixer->voices[idx].is_spatial = 1;
    mixer->voices[idx].occludable = spatial->occludable ? 1 : 0;
    mixer->voices[idx].looping = spatial->looping ? 1 : 0;
    mixer->voices[idx].reverb_send = clamp_unit(spatial->reverb_send);
    compute_spatial_params(&mixer->listener, &mixer->voices[idx]);
    return SAGE_OK;
}

SageResult sage_audio_voice_stop(SageAudioMixer* mixer, SageAudioVoiceHandle voice_handle) {
    uint32_t idx = 0u;
    if (!mixer) return SAGE_ERR_ARGUMENT;
    if (!resolve_voice_handle(mixer, voice_handle, &idx)) return SAGE_ERR_NOT_FOUND;
    mixer->voices[idx].active = 0;
    return SAGE_OK;
}

int32_t sage_audio_voice_is_active(const SageAudioMixer* mixer,
                                   SageAudioVoiceHandle voice_handle) {
    return resolve_voice_handle(mixer, voice_handle, NULL) ? 1 : 0;
}

float sage_audio_voice_get_occlusion(const SageAudioMixer* mixer,
                                     SageAudioVoiceHandle voice_handle) {
    uint32_t idx = 0u;
    if (!resolve_voice_handle(mixer, voice_handle, &idx)) return 0.0f;
    return mixer->voices[idx].occlusion;
}

SageResult sage_audio_reverb_zone_add(SageAudioMixer* mixer,
                                      const SageAudioReverbZoneDesc* desc,
                                      SageAudioReverbZone* out_zone) {
    uint32_t i;
    if (!mixer || !desc || !out_zone) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < SAGE_AUDIO_MAX_REVERB_ZONES; ++i) {
        if (!mixer->reverb_zones[i].occupied) {
            mixer->reverb_zones[i].desc = *desc;
            mixer->reverb_zones[i].occupied = 1;
            *out_zone = i + 1u;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

SageResult sage_audio_reverb_zone_remove(SageAudioMixer* mixer, SageAudioReverbZone zone) {
    if (!mixer || zone == 0u || zone > SAGE_AUDIO_MAX_REVERB_ZONES ||
        !mixer->reverb_zones[zone - 1u].occupied) {
        return SAGE_ERR_NOT_FOUND;
    }
    mixer->reverb_zones[zone - 1u].occupied = 0;
    return SAGE_OK;
}

static int point_in_aabb(const float p[3], const float mn[3], const float mx[3]) {
    return p[0] >= mn[0] && p[0] <= mx[0] &&
           p[1] >= mn[1] && p[1] <= mx[1] &&
           p[2] >= mn[2] && p[2] <= mx[2];
}

void sage_audio_occlusion_update(SageAudioMixer* mixer,
                                 const SagePhysicsWorld* physics,
                                 uint32_t layer_mask,
                                 SageEntity ignore_entity,
                                 float dt_seconds) {
    uint32_t i;
    float alpha;
    SageAudioReverbZoneDesc active_zone = sage_audio_reverb_zone_default(SAGE_AUDIO_REVERB_OUTDOOR);
    int found_zone = 0;
    int32_t best_prio = -2147483647;
    if (!mixer) return;
    if (dt_seconds <= 0.0f) dt_seconds = 1.0f / 60.0f;
    alpha = 1.0f - expf(-dt_seconds * 7.5f);

    /* 1. Spatial reverb zone selection at listener position. */
    for (i = 0u; i < SAGE_AUDIO_MAX_REVERB_ZONES; ++i) {
        const SageAudioReverbZoneSlot* z = &mixer->reverb_zones[i];
        if (!z->occupied) continue;
        if (point_in_aabb(mixer->listener.position_m, z->desc.aabb_min_m, z->desc.aabb_max_m)) {
            if (!found_zone || z->desc.priority > best_prio) {
                active_zone = z->desc;
                best_prio = z->desc.priority;
                found_zone = 1;
            }
        }
    }

    float target_ext_occ = clamp_unit(active_zone.exterior_occlusion);
    float target_wet = clamp_unit(active_zone.wet_gain);
    float target_decay = clampf_range(active_zone.decay_seconds, 0.15f, 5.0f);
    float target_damp = clampf_range(active_zone.hf_damping, 0.05f, 0.92f);

    /* 2. Overhead physics raycast detects roofs/tunnels for exterior ambiance occlusion. */
    if (physics) {
        float sky_from[3] = {
            mixer->listener.position_m[0],
            mixer->listener.position_m[1] + 0.35f,
            mixer->listener.position_m[2]
        };
        float sky_to[3] = {
            mixer->listener.position_m[0],
            mixer->listener.position_m[1] + 12.0f,
            mixer->listener.position_m[2]
        };
        SageRayHit hit;
        if (sage_phys_raycast_filtered(physics, sky_from, sky_to,
                                       layer_mask ? layer_mask : SAGE_PHYS_MASK_ALL,
                                       ignore_entity, &hit) == SAGE_OK) {
            if (target_ext_occ < 0.70f) target_ext_occ = 0.70f;
            if (!found_zone && target_wet < 0.35f) {
                target_wet = 0.35f;
                target_decay = 1.45f;
            }
        }
    }

    mixer->active_reverb_preset = active_zone.preset;
    mixer->reverb_wet += (target_wet - mixer->reverb_wet) * alpha;
    mixer->reverb_decay += (target_decay - mixer->reverb_decay) * alpha;
    mixer->reverb_hf_damp += (target_damp - mixer->reverb_hf_damp) * alpha;
    mixer->exterior_occlusion += (target_ext_occ - mixer->exterior_occlusion) * alpha;

    /* 3. Per-voice physics raycast occlusion for all active 3D voices. */
    for (i = 0u; i < mixer->max_voices; ++i) {
        SageAudioVoice* v = &mixer->voices[i];
        if (!v->active || !v->is_spatial) continue;
        compute_spatial_params(&mixer->listener, v);
        if (v->occludable && physics) {
            SageRayHit hit;
            if (sage_phys_raycast_filtered(physics,
                                           mixer->listener.position_m,
                                           v->spatial.position_m,
                                           layer_mask ? layer_mask : SAGE_PHYS_MASK_ALL,
                                           ignore_entity, &hit) == SAGE_OK &&
                hit.fraction < 0.96f) {
                v->occlusion_target = 0.85f;
            } else {
                v->occlusion_target = 0.0f;
            }
        } else {
            v->occlusion_target = 0.0f;
        }
        v->occlusion += (v->occlusion_target - v->occlusion) * alpha;
    }
}

SageResult sage_audio_contact_profile_set(
    SageAudioMixer* mixer,
    const SageAudioContactProfile* profile) {
    uint32_t i;
    uint32_t free_slot = UINT32_MAX;
    if (!mixer || !profile || !valid_event_id(mixer, profile->event) ||
        (profile->signal != SAGE_AUDIO_CONTACT_RELATIVE_SPEED &&
         profile->signal != SAGE_AUDIO_CONTACT_IMPULSE) ||
        !isfinite(profile->minimum_signal) || !isfinite(profile->full_gain_signal) ||
        profile->minimum_signal < 0.0f ||
        profile->full_gain_signal <= profile->minimum_signal ||
        !valid_duration(profile->cooldown_seconds)) return SAGE_ERR_ARGUMENT;
    for (i = 0; i < mixer->contact_count; ++i) {
        const SageAudioContactProfile* current = &mixer->contacts[i].profile;
        if ((current->material_tag_a == profile->material_tag_a &&
             current->material_tag_b == profile->material_tag_b) ||
            (current->material_tag_a == profile->material_tag_b &&
             current->material_tag_b == profile->material_tag_a)) {
            mixer->contacts[i].profile = *profile;
            mixer->contacts[i].has_emitted = 0;
            return SAGE_OK;
        }
    }
    if (mixer->contact_count >= mixer->max_contact_profiles) return SAGE_ERR_LIMIT;
    free_slot = mixer->contact_count++;
    mixer->contacts[free_slot].profile = *profile;
    mixer->contacts[free_slot].occupied = 1;
    return SAGE_OK;
}

SageResult sage_audio_contact_consume(SageAudioMixer* mixer,
                                      const SageContactEvent* contact) {
    uint32_t i;
    if (!mixer || !contact) return SAGE_ERR_ARGUMENT;
    for (i = 0; i < mixer->contact_count; ++i) {
        SageAudioContactSlot* slot = &mixer->contacts[i];
        const SageAudioContactProfile* profile = &slot->profile;
        float intensity;
        uint64_t cooldown_frames;
        if (!slot->occupied) continue;
        if (!((profile->material_tag_a == contact->material_tag_a &&
               profile->material_tag_b == contact->material_tag_b) ||
              (profile->material_tag_a == contact->material_tag_b &&
               profile->material_tag_b == contact->material_tag_a))) continue;
        intensity = profile->signal == SAGE_AUDIO_CONTACT_IMPULSE
                        ? contact->applied_impulse_ns
                        : contact->relative_speed_mps;
        if (!isfinite(intensity) || intensity < 0.0f) return SAGE_ERR_ARGUMENT;
        if (intensity <= profile->minimum_signal) return SAGE_OK;
        if (intensity > profile->full_gain_signal)
            intensity = profile->full_gain_signal;
        cooldown_frames = (uint64_t)ceil((double)profile->cooldown_seconds *
                                         mixer->sample_rate);
        if (slot->has_emitted &&
            mixer->rendered_frames - slot->last_emitted_frame < cooldown_frames)
            return SAGE_OK;
        {
            const SageResult result = sage_audio_event_emit(mixer, profile->event,
                                                             intensity);
            if (result == SAGE_OK) {
                slot->last_emitted_frame = mixer->rendered_frames;
                slot->has_emitted = 1;
            }
            return result;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

static void advance_ramps(SageAudioMixer* mixer) {
    uint32_t i;
    for (i = 0; i <= mixer->max_buses; ++i)
        if (mixer->buses[i].occupied) (void)ramp_advance(&mixer->buses[i].gain);
    for (i = 1; i <= mixer->parameter_count; ++i)
        (void)ramp_advance(&mixer->parameters[i].value);
    for (i = 1; i <= mixer->stem_count; ++i)
        (void)ramp_advance(&mixer->stems[i].gain);
}

static void trigger_quantized_events(SageAudioMixer* mixer, int on_beat, int on_bar) {
    uint32_t i;
    if (!on_beat && !on_bar) return;
    for (i = 1u; i <= mixer->stem_count; ++i) {
        SageAudioStemSlot* stem = &mixer->stems[i];
        if (!stem->occupied || !stem->pending_fade) continue;
        if ((stem->pending_quantize == SAGE_AUDIO_QUANTIZE_NEXT_BEAT && on_beat) ||
            (stem->pending_quantize == SAGE_AUDIO_QUANTIZE_NEXT_BAR && on_bar)) {
            stem->pending_fade = 0;
            ramp_set(mixer, &stem->gain, stem->pending_target, stem->pending_duration);
        }
    }
    for (i = 0u; i < SAGE_AUDIO_MAX_STINGERS; ++i) {
        SageAudioStingerSlot* st = &mixer->stingers[i];
        if (!st->pending) continue;
        if ((st->quantize == SAGE_AUDIO_QUANTIZE_NEXT_BEAT && on_beat) ||
            (st->quantize == SAGE_AUDIO_QUANTIZE_NEXT_BAR && on_bar)) {
            st->pending = 0;
            (void)sage_audio_event_emit(mixer, st->event, st->intensity);
        }
    }
}

static float parameter_multiplier(const SageAudioMixer* mixer,
                                  const SageAudioStemSlot* stem) {
    const float value = mixer->parameters[stem->parameter].value.value;
    return clamp_unit((value - stem->parameter_minimum) /
                      (stem->parameter_maximum - stem->parameter_minimum));
}

static void fetch_clip_sample(SageAudioClipSlot* clip,
                              uint32_t frame_index,
                              float* out_l,
                              float* out_r) {
    const float* src;
    uint32_t local_idx;
    if (frame_index >= clip->frame_count) frame_index = clip->frame_count - 1u;
    if (clip->stream_read) {
        if (clip->stream_page_len == 0u ||
            frame_index < clip->stream_page_start ||
            frame_index >= clip->stream_page_start + clip->stream_page_len) {
            uint32_t page_origin = (frame_index / SAGE_AUDIO_STREAM_PAGE_FRAMES) *
                                   SAGE_AUDIO_STREAM_PAGE_FRAMES;
            uint32_t want = SAGE_AUDIO_STREAM_PAGE_FRAMES;
            if (page_origin + want > clip->frame_count) {
                want = clip->frame_count - page_origin;
            }
            uint32_t got = clip->stream_read(clip->stream_user, page_origin, want, clip->stream_page);
            if (got < want) {
                memset(&clip->stream_page[(size_t)got * clip->channels], 0,
                       (size_t)(want - got) * clip->channels * sizeof(float));
            }
            clip->stream_page_start = page_origin;
            clip->stream_page_len = want;
        }
        src = clip->stream_page;
        local_idx = frame_index - clip->stream_page_start;
    } else {
        src = clip->samples;
        local_idx = frame_index;
    }

    if (clip->channels == 1u) {
        float s = src[local_idx] * clip->headroom_gain;
        *out_l = s;
        *out_r = s;
    } else {
        *out_l = src[(size_t)local_idx * 2u] * clip->headroom_gain;
        *out_r = src[(size_t)local_idx * 2u + 1u] * clip->headroom_gain;
    }
}

static void read_clip_frame(SageAudioClipSlot* clip,
                            double position,
                            int loop,
                            float* left,
                            float* right) {
    uint32_t index_a = (uint32_t)position;
    uint32_t index_b = index_a + 1u;
    float fraction = (float)(position - (double)index_a);
    float left_a, right_a, left_b, right_b;
    if (loop) index_b %= clip->frame_count;
    else if (index_b >= clip->frame_count) index_b = clip->frame_count - 1u;
    fetch_clip_sample(clip, index_a, &left_a, &right_a);
    if (fraction > 1e-6f && index_b != index_a) {
        fetch_clip_sample(clip, index_b, &left_b, &right_b);
        *left = left_a + (left_b - left_a) * fraction;
        *right = right_a + (right_b - right_a) * fraction;
    } else {
        *left = left_a;
        *right = right_a;
    }
}

static float occlusion_lpf_alpha(float occlusion, uint32_t sample_rate) {
    float cutoff = 16000.0f * powf(0.045f, clamp_unit(occlusion)); /* 16 kHz -> ~720 Hz */
    float a = 1.0f - expf((float)(-2.0 * M_PI) * cutoff / (float)sample_rate);
    return clamp_unit(a);
}

static void fdn_process(SageAudioMixer* mixer,
                        float in_l,
                        float in_r,
                        float* out_l,
                        float* out_r) {
    SageAudioFdn* fdn = &mixer->fdn;
    float d[SAGE_AUDIO_FDN_LINES];
    float h[SAGE_AUDIO_FDN_LINES];
    float damp = clampf_range(mixer->reverb_hf_damp, 0.05f, 0.92f);
    float decay_s = clampf_range(mixer->reverb_decay, 0.15f, 5.0f);
    float energy = 0.0f;
    uint32_t k;

    for (k = 0u; k < SAGE_AUDIO_FDN_LINES; ++k) {
        float raw = fdn->lines[k][fdn->write_pos[k]];
        float g = powf(10.0f, -3.0f * (float)fdn->lengths[k] / (decay_s * (float)mixer->sample_rate));
        if (g > 0.96f) g = 0.96f;
        fdn->lp_state[k] += (1.0f - damp) * (raw - fdn->lp_state[k]);
        d[k] = fdn->lp_state[k] * g;
        energy += fabsf(d[k]);
    }

    /* 4x4 orthogonal Hadamard feedback mixing matrix (factor 0.5). */
    h[0] = 0.5f * (d[0] + d[1] + d[2] + d[3]) + in_l * 0.5f;
    h[1] = 0.5f * (d[0] - d[1] + d[2] - d[3]) + in_r * 0.5f;
    h[2] = 0.5f * (d[0] + d[1] - d[2] - d[3]) + in_l * 0.5f;
    h[3] = 0.5f * (d[0] - d[1] - d[2] + d[3]) + in_r * 0.5f;

    for (k = 0u; k < SAGE_AUDIO_FDN_LINES; ++k) {
        fdn->lines[k][fdn->write_pos[k]] = clampf_range(h[k], -4.0f, 4.0f);
        fdn->write_pos[k]++;
        if (fdn->write_pos[k] >= fdn->lengths[k]) fdn->write_pos[k] = 0u;
    }

    fdn->tail_energy = energy + fabsf(in_l) + fabsf(in_r);
    *out_l = 0.5f * (d[0] + d[2]);
    *out_r = 0.5f * (d[1] + d[3]);
}

SageResult sage_audio_mix(SageAudioMixer* mixer,
                          float* output_interleaved_stereo,
                          uint32_t frame_count) {
    uint32_t frame;
    uint32_t i;
    uint64_t fpb;
    uint64_t fpbar;
    float ext_lpf_a;
    if (!mixer || (!output_interleaved_stereo && frame_count)) return SAGE_ERR_ARGUMENT;
    fpb = frames_per_beat(mixer);
    fpbar = fpb * (mixer->beats_per_bar ? mixer->beats_per_bar : 4u);
    ext_lpf_a = (mixer->exterior_occlusion > 1e-4f)
                    ? occlusion_lpf_alpha(mixer->exterior_occlusion, mixer->sample_rate)
                    : 1.0f;

    for (frame = 0; frame < frame_count; ++frame) {
        float left = 0.0f;
        float right = 0.0f;
        float rev_in_l = 0.0f;
        float rev_in_r = 0.0f;
        advance_ramps(mixer);

        if (mixer->transport_playing) {
            int on_beat = (mixer->transport_frame % fpb) == 0u;
            int on_bar = (mixer->transport_frame % fpbar) == 0u;
            trigger_quantized_events(mixer, on_beat, on_bar);

            for (i = 1; i <= mixer->stem_count; ++i) {
                const SageAudioStemSlot* stem = &mixer->stems[i];
                SageAudioClipSlot* clip;
                SageAudioBusSlot* bus;
                float sample_left;
                float sample_right;
                float gain;
                if (!stem->occupied || stem->gain.value <= 0.0f) continue;
                clip = &mixer->clips[stem->clip];
                bus = &mixer->buses[stem->bus];
                read_clip_frame(clip,
                                (double)(mixer->transport_frame % clip->frame_count),
                                1,
                                &sample_left,
                                &sample_right);
                gain = stem->gain.value * bus_gain(mixer, stem->bus);
                if (stem->parameter)
                    gain *= parameter_multiplier(mixer, stem);
                if (bus->is_exterior && mixer->exterior_occlusion > 1e-4f) {
                    bus->lpf_state_l += ext_lpf_a * (sample_left - bus->lpf_state_l);
                    bus->lpf_state_r += ext_lpf_a * (sample_right - bus->lpf_state_r);
                    sample_left = bus->lpf_state_l;
                    sample_right = bus->lpf_state_r;
                    gain *= (1.0f - 0.65f * mixer->exterior_occlusion);
                }
                left += sample_left * gain;
                right += sample_right * gain;
                if (bus->reverb_send > 1e-4f) {
                    rev_in_l += sample_left * gain * bus->reverb_send;
                    rev_in_r += sample_right * gain * bus->reverb_send;
                }
            }
            mixer->transport_frame++;
        }

        for (i = 0; i < mixer->max_voices; ++i) {
            SageAudioVoice* voice = &mixer->voices[i];
            SageAudioClipSlot* clip;
            SageAudioBusSlot* bus;
            float sample_left;
            float sample_right;
            float gain;
            float step_pitch;
            if (!voice->active) continue;
            clip = &mixer->clips[voice->clip];
            bus = &mixer->buses[voice->bus];
            if (!voice->looping && voice->position >= clip->frame_count) {
                voice->active = 0;
                continue;
            }
            read_clip_frame(clip, voice->position, voice->looping, &sample_left, &sample_right);
            gain = voice->gain * bus_gain(mixer, voice->bus);

            if (voice->is_spatial) {
                float mono = 0.5f * (sample_left + sample_right);
                gain *= voice->spatial_gain;
                if (voice->occlusion > 1e-4f) {
                    float a = occlusion_lpf_alpha(voice->occlusion, mixer->sample_rate);
                    voice->lpf_l += a * (mono - voice->lpf_l);
                    mono = voice->lpf_l;
                    gain *= (1.0f - 0.55f * voice->occlusion);
                }
                sample_left = mono * voice->pan_l;
                sample_right = mono * voice->pan_r;
            } else if (bus->is_exterior && mixer->exterior_occlusion > 1e-4f) {
                voice->lpf_l += ext_lpf_a * (sample_left - voice->lpf_l);
                voice->lpf_r += ext_lpf_a * (sample_right - voice->lpf_r);
                sample_left = voice->lpf_l;
                sample_right = voice->lpf_r;
                gain *= (1.0f - 0.65f * mixer->exterior_occlusion);
            }

            left += sample_left * gain;
            right += sample_right * gain;
            if (voice->reverb_send > 1e-4f) {
                rev_in_l += sample_left * gain * voice->reverb_send;
                rev_in_r += sample_right * gain * voice->reverb_send;
            }

            step_pitch = voice->pitch * (voice->is_spatial ? voice->doppler_pitch : 1.0f);
            voice->position += (double)step_pitch;
            if (voice->looping) {
                uint32_t lbegin = clip->loop_begin;
                uint32_t lend = (clip->loop_end > lbegin) ? clip->loop_end : clip->frame_count;
                if (voice->position >= (double)lend) {
                    double span = (double)(lend - lbegin);
                    if (span > 1.0) {
                        voice->position = (double)lbegin + fmod(voice->position - (double)lbegin, span);
                    } else {
                        voice->position = 0.0;
                    }
                }
            } else if (voice->position >= clip->frame_count) {
                voice->active = 0;
            }
        }

        /* Lightweight 4-line Hadamard FDN reverb bus (bypassed when wet=0 & silent). */
        if (mixer->reverb_wet > 1e-4f || mixer->fdn.tail_energy > 1e-5f) {
            float wet_l, wet_r;
            fdn_process(mixer, rev_in_l, rev_in_r, &wet_l, &wet_r);
            left += wet_l * mixer->reverb_wet;
            right += wet_r * mixer->reverb_wet;
        }

        if (left > 1.0f) left = 1.0f;
        if (left < -1.0f) left = -1.0f;
        if (right > 1.0f) right = 1.0f;
        if (right < -1.0f) right = -1.0f;
        if (mixer->muted) { left = 0.0f; right = 0.0f; }
        output_interleaved_stereo[(size_t)frame * 2u] = left;
        output_interleaved_stereo[(size_t)frame * 2u + 1u] = right;
        mixer->rendered_frames++;
    }
    return SAGE_OK;
}

void sage_audio_set_muted(SageAudioMixer* mixer, int32_t muted) {
    if (mixer) mixer->muted = muted ? 1 : 0;
}

int32_t sage_audio_is_muted(const SageAudioMixer* mixer) {
    return mixer ? mixer->muted : 0;
}
