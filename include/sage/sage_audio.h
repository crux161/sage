/* SPDX-License-Identifier: Apache-2.0 */
/*
 * C-compatible adaptive audio mixer, streaming source boundary, 3D
 * spatialization (distance curves, stereo panning, Doppler), physics-driven
 * occlusion, spatial FDN reverb zones, voice priority/stealing, and
 * bar/beat-quantized stem transitions + stingers (SEED Phase 3 / M8).
 */
#ifndef SAGE_AUDIO_H
#define SAGE_AUDIO_H

#include "sage_phys.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_AUDIO_NAME_CAPACITY 64u
#define SAGE_AUDIO_MAX_REVERB_ZONES 16u

typedef uint32_t SageAudioClip;
typedef uint32_t SageAudioBus;
typedef uint32_t SageAudioParameter;
typedef uint32_t SageAudioStem;
typedef uint32_t SageAudioEvent;
typedef uint32_t SageAudioVoiceHandle;
typedef uint32_t SageAudioReverbZone;

typedef enum SageAudioContactSignal {
    SAGE_AUDIO_CONTACT_RELATIVE_SPEED = 0,
    SAGE_AUDIO_CONTACT_IMPULSE = 1
} SageAudioContactSignal;

typedef enum SageAudioAttenuation {
    SAGE_AUDIO_ATTEN_INVERSE = 0,
    SAGE_AUDIO_ATTEN_LINEAR = 1,
    SAGE_AUDIO_ATTEN_LOGARITHMIC = 2
} SageAudioAttenuation;

typedef enum SageAudioReverbPreset {
    SAGE_AUDIO_REVERB_OUTDOOR = 0,
    SAGE_AUDIO_REVERB_ROOM = 1,
    SAGE_AUDIO_REVERB_TUNNEL = 2,
    SAGE_AUDIO_REVERB_CANYON = 3
} SageAudioReverbPreset;

typedef enum SageAudioQuantize {
    SAGE_AUDIO_QUANTIZE_IMMEDIATE = 0,
    SAGE_AUDIO_QUANTIZE_NEXT_BEAT = 1,
    SAGE_AUDIO_QUANTIZE_NEXT_BAR = 2
} SageAudioQuantize;

typedef struct SageAudioConfig {
    uint32_t sample_rate_hz;
    uint32_t max_clips;
    uint32_t max_voices;
    uint32_t max_stems;
    uint32_t max_events;
    uint32_t max_parameters;
    uint32_t max_buses; /* Additional buses; bus 0 is the master bus. */
    uint32_t max_contact_profiles;
} SageAudioConfig;

typedef struct SageAudioMixer SageAudioMixer;

typedef struct SageAudioContactProfile {
    uint32_t material_tag_a;
    uint32_t material_tag_b;
    SageAudioEvent event;
    SageAudioContactSignal signal;
    float minimum_signal;
    float full_gain_signal;
    float cooldown_seconds;
} SageAudioContactProfile;

/*
 * Streaming decoder callback invoked by sage_audio_mix() in bounded chunks
 * (<= 512 frames). Must write up to `frame_count` interleaved float32 frames
 * starting at `start_frame` into `out_pcm` and return the number of frames
 * produced.
 */
typedef uint32_t (*SageAudioStreamReadFn)(void* user_data,
                                          uint32_t start_frame,
                                          uint32_t frame_count,
                                          float* out_pcm);

typedef struct SageAudioListener {
    float position_m[3];
    float velocity_mps[3];
    float forward[3];
    float up[3];
    float speed_of_sound_mps; /* 0 defaults to 343.0 m/s */
} SageAudioListener;

typedef struct SageAudioSpatialDesc {
    float position_m[3];
    float velocity_mps[3];
    float min_distance_m;
    float max_distance_m;
    float rolloff;
    float doppler_scale;
    SageAudioAttenuation attenuation;
    uint8_t priority; /* 0 = lowest (first stolen), 255 = highest */
    int32_t occludable;
    int32_t looping;
    float reverb_send; /* [0, 1] send multiplier to active FDN reverb bus */
} SageAudioSpatialDesc;

typedef struct SageAudioReverbZoneDesc {
    float aabb_min_m[3];
    float aabb_max_m[3];
    SageAudioReverbPreset preset;
    float wet_gain;           /* [0, 1] target FDN wet return gain */
    float decay_seconds;      /* RT60 decay time in seconds */
    float hf_damping;         /* [0, 0.95] high-frequency absorption */
    float exterior_occlusion; /* [0, 1] occlusion applied to exterior buses inside zone */
    int32_t priority;         /* Higher priority wins when zones overlap */
} SageAudioReverbZoneDesc;

typedef struct SageAudioStats {
    uint32_t active_voices;
    uint32_t active_streams;
    uint64_t stolen_voices;
    uint32_t current_bar;
    uint32_t current_beat;
    float reverb_wet;
    float exterior_occlusion;
    SageAudioReverbPreset active_reverb_preset;
} SageAudioStats;

SageAudioConfig sage_audio_config_default(void);
SageAudioMixer* sage_audio_mixer_create(const SageAudioConfig* config);
void sage_audio_mixer_destroy(SageAudioMixer* mixer);
uint32_t sage_audio_sample_rate(const SageAudioMixer* mixer);
void sage_audio_get_stats(const SageAudioMixer* mixer, SageAudioStats* out_stats);

/*
 * Clips use interleaved float PCM at the mixer's sample rate and remain owned
 * by the caller until the mixer is destroyed. Only mono and stereo clips are
 * accepted. Samples must contain finite values in [-1, 1].
 */
SageResult sage_audio_clip_register(SageAudioMixer* mixer,
                                    const float* samples,
                                    uint32_t frame_count,
                                    uint32_t channels,
                                    SageAudioClip* out_clip);

/*
 * Registers a demand-paged streaming clip (e.g. QOA bank slice or miniaudio
 * decoder) decoded in small 512-frame pages inside sage_audio_mix().
 */
SageResult sage_audio_clip_register_stream(SageAudioMixer* mixer,
                                           SageAudioStreamReadFn read_fn,
                                           void* user_data,
                                           uint32_t frame_count,
                                           uint32_t channels,
                                           uint32_t loop_begin,
                                           uint32_t loop_end,
                                           float headroom_db,
                                           SageAudioClip* out_clip);

/* Bus 0 is the master bus; created buses route directly to it. */
SageResult sage_audio_bus_create(SageAudioMixer* mixer,
                                 const char* name,
                                 SageAudioBus* out_bus);
SageResult sage_audio_bus_fade(SageAudioMixer* mixer,
                               SageAudioBus bus,
                               float gain,
                               float duration_seconds);
/* Marks a bus as exterior ambiance (occluded & low-passed inside tunnels/interiors). */
SageResult sage_audio_bus_set_exterior(SageAudioMixer* mixer,
                                       SageAudioBus bus,
                                       int32_t is_exterior);
SageResult sage_audio_bus_set_reverb_send(SageAudioMixer* mixer,
                                          SageAudioBus bus,
                                          float send_gain);
float sage_audio_bus_get_occlusion(const SageAudioMixer* mixer, SageAudioBus bus);

SageResult sage_audio_parameter_create(SageAudioMixer* mixer,
                                       const char* name,
                                       float initial_value,
                                       SageAudioParameter* out_parameter);
SageResult sage_audio_parameter_fade(SageAudioMixer* mixer,
                                     SageAudioParameter parameter,
                                     float value,
                                     float duration_seconds);

/*
 * Stems share one sample-accurate transport. Each stem loops its clip and can
 * fade independently; an optional parameter maps [minimum, maximum] to a
 * linear stem gain multiplier of [0, 1].
 */
SageResult sage_audio_stem_create(SageAudioMixer* mixer,
                                  const char* name,
                                  SageAudioClip clip,
                                  SageAudioBus bus,
                                  SageAudioStem* out_stem);
SageResult sage_audio_stem_bind_parameter(SageAudioMixer* mixer,
                                          SageAudioStem stem,
                                          SageAudioParameter parameter,
                                          float minimum,
                                          float maximum);
SageResult sage_audio_stem_fade(SageAudioMixer* mixer,
                                SageAudioStem stem,
                                float gain,
                                float duration_seconds);
SageResult sage_audio_stem_fade_quantized(SageAudioMixer* mixer,
                                          SageAudioStem stem,
                                          float gain,
                                          float duration_seconds,
                                          SageAudioQuantize quantize);
SageResult sage_audio_music_set_tempo(SageAudioMixer* mixer,
                                      float bpm,
                                      uint32_t beats_per_bar);
void sage_audio_music_position(const SageAudioMixer* mixer,
                               uint32_t* out_bar,
                               uint32_t* out_beat,
                               float* out_beat_fraction);
SageResult sage_audio_music_start(SageAudioMixer* mixer, int restart_transport);
SageResult sage_audio_music_pause(SageAudioMixer* mixer);

/* S5 editor helpers: mute silences output while transport/state keep advancing
 * (pair with sage_app_set_paused for play-in-editor silence). */
void sage_audio_set_muted(SageAudioMixer* mixer, int32_t muted);
int32_t sage_audio_is_muted(const SageAudioMixer* mixer);

/* Events map names to one-shot or spatialized clips; event names are unique in a mixer. */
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
                                   SageAudioEvent* out_event);
SageResult sage_audio_event_emit(SageAudioMixer* mixer,
                                 SageAudioEvent event,
                                 float intensity);
/* Queues a musical stinger event to fire sample-accurately on the next beat or bar. */
SageResult sage_audio_stinger_queue(SageAudioMixer* mixer,
                                    SageAudioEvent event,
                                    float intensity,
                                    SageAudioQuantize quantize);
SageResult sage_audio_trigger_emit(SageAudioMixer* mixer,
                                   const SageAudioTrigger* trigger,
                                   float intensity);
SageResult sage_audio_entity_trigger_emit(SageAudioMixer* mixer,
                                          const SageWorld* world,
                                          SageEntity entity,
                                          float intensity);

/* =========================================================================
 * 3D Spatialization, Priority Voice Stealing, Occlusion & FDN Reverb Zones
 * =========================================================================*/
SageAudioListener sage_audio_listener_default(void);
SageAudioSpatialDesc sage_audio_spatial_default(void);
SageResult sage_audio_listener_set(SageAudioMixer* mixer,
                                   const SageAudioListener* listener);

SageResult sage_audio_event_emit_3d(SageAudioMixer* mixer,
                                    SageAudioEvent event,
                                    float intensity,
                                    const SageAudioSpatialDesc* spatial,
                                    SageAudioVoiceHandle* out_voice);
SageResult sage_audio_voice_update_3d(SageAudioMixer* mixer,
                                      SageAudioVoiceHandle voice,
                                      const SageAudioSpatialDesc* spatial);
SageResult sage_audio_voice_stop(SageAudioMixer* mixer, SageAudioVoiceHandle voice);
int32_t sage_audio_voice_is_active(const SageAudioMixer* mixer, SageAudioVoiceHandle voice);
float sage_audio_voice_get_occlusion(const SageAudioMixer* mixer, SageAudioVoiceHandle voice);

SageAudioReverbZoneDesc sage_audio_reverb_zone_default(SageAudioReverbPreset preset);
SageResult sage_audio_reverb_zone_add(SageAudioMixer* mixer,
                                      const SageAudioReverbZoneDesc* desc,
                                      SageAudioReverbZone* out_zone);
SageResult sage_audio_reverb_zone_remove(SageAudioMixer* mixer, SageAudioReverbZone zone);

/*
 * Updates physics-driven raycast occlusion for all active 3D voices and
 * evaluates spatial reverb zones + exterior ambiance occlusion at the
 * current listener position. Call once per frame/fixed tick on the game thread.
 */
void sage_audio_occlusion_update(SageAudioMixer* mixer,
                                 const SagePhysicsWorld* physics,
                                 uint32_t layer_mask,
                                 SageEntity ignore_entity,
                                 float dt_seconds);

/* Routes contacts from sage_phys to configured impact events by material tags. */
SageResult sage_audio_contact_profile_set(
    SageAudioMixer* mixer,
    const SageAudioContactProfile* profile);
SageResult sage_audio_contact_consume(SageAudioMixer* mixer,
                                      const SageContactEvent* contact);

/* Renders interleaved float stereo frames. Call from the audio thread or pump. */
SageResult sage_audio_mix(SageAudioMixer* mixer,
                          float* output_interleaved_stereo,
                          uint32_t frame_count);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_AUDIO_H */
