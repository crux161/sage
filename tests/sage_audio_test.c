/*
 * SAGE M8 Audio Parity Test Suite (pure C99).
 *
 * Verifies:
 *   1. 3D spatialization: inverse/linear/log attenuation, constant-power L/R
 *      panning, and Doppler pitch shift (approaching > 1.0 > receding)
 *   2. Priority-based voice stealing (higher priority steals lowest priority;
 *      equal/lower priority respects budget)
 *   3. Physics-driven raycast occlusion (wall between listener & 3D voice ->
 *      occlusion rises & high-frequency content muffled) + tunnel reverb zone
 *      (FDN wet reverb tail persists after impulse + exterior ambiance bus occluded)
 *   4. Bar/beat-quantized stem transitions & sample-accurate stingers
 *   5. Streaming decode from SAGEAUD1 QOA banks (peak envelopes + markers),
 *      miniaudio encoded memory stream, and data-driven SAGEBIN1 SageRadio
 *      station scheduler (TRACK -> IDENT -> time-of-day/weather DJ lines)
 */
#include "sage/sage_asset.h"
#include "sage/sage_audio.h"
#include "sage/sage_ecs.h"
#include "sage/sage_phys.h"
#include "sage/sage_radio.h"
#include "sage/sage_sky.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "sage_audio_test FAILED (%s:%d): %s\n",           \
                    __FILE__, __LINE__, msg);                                 \
            return 1;                                                         \
        }                                                                     \
    } while (0)

static void fill_sine(float* buf, uint32_t frames, float freq_hz, uint32_t sr) {
    for (uint32_t i = 0u; i < frames; ++i) {
        buf[i] = 0.6f * sinf((float)(2.0 * M_PI) * freq_hz * (float)i / (float)sr);
    }
}

static void measure_lr_rms(const float* stereo, uint32_t frames, float* out_l, float* out_r) {
    double sl = 0.0, sr = 0.0;
    for (uint32_t i = 0u; i < frames; ++i) {
        sl += (double)stereo[i * 2u] * stereo[i * 2u];
        sr += (double)stereo[i * 2u + 1u] * stereo[i * 2u + 1u];
    }
    *out_l = (float)sqrt(sl / (frames ? frames : 1u));
    *out_r = (float)sqrt(sr / (frames ? frames : 1u));
}

static uint32_t count_zero_crossings(const float* stereo, uint32_t frames) {
    uint32_t zc = 0u;
    for (uint32_t i = 1u; i < frames; ++i) {
        float a = stereo[(i - 1u) * 2u] + stereo[(i - 1u) * 2u + 1u];
        float b = stereo[i * 2u] + stereo[i * 2u + 1u];
        if ((a <= 0.0f && b > 0.0f) || (a >= 0.0f && b < 0.0f)) zc++;
    }
    return zc;
}

static int test_3d_spatial_panning_and_doppler(void) {
    SageAudioConfig cfg = sage_audio_config_default();
    cfg.sample_rate_hz = 48000u;
    SageAudioMixer* mix = sage_audio_mixer_create(&cfg);
    CHECK(mix != NULL, "create mixer");

    static float tone[4800];
    fill_sine(tone, 4800u, 800.0f, 48000u);

    SageAudioClip clip = 0u;
    SageAudioEvent ev = 0u;
    CHECK(sage_audio_clip_register(mix, tone, 4800u, 1u, &clip) == SAGE_OK, "register clip");
    CHECK(sage_audio_event_create(mix, "beacon", clip, 0u, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 4u, &ev) == SAGE_OK,
          "create event");

    SageAudioListener lis = sage_audio_listener_default();
    CHECK(sage_audio_listener_set(mix, &lis) == SAGE_OK, "set listener");

    /* 1. Source on the right (+X = 10m): Right channel must dominate Left channel. */
    SageAudioSpatialDesc sp = sage_audio_spatial_default();
    sp.position_m[0] = 10.0f;
    sp.min_distance_m = 2.0f;
    sp.max_distance_m = 50.0f;
    sp.looping = 1;
    sp.reverb_send = 0.0f;

    SageAudioVoiceHandle vh = 0u;
    CHECK(sage_audio_event_emit_3d(mix, ev, 1.0f, &sp, &vh) == SAGE_OK && vh != 0u, "emit 3D right");

    static float out[2048 * 2];
    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix right");
    float rl = 0.0f, rr = 0.0f;
    measure_lr_rms(out, 2048u, &rl, &rr);
    CHECK(rr > rl * 5.0f && rr > 0.05f, "3D source on +X pans cleanly to right channel");

    /* Move source far away (40m): must attenuate vs 10m. */
    sp.position_m[0] = 40.0f;
    CHECK(sage_audio_voice_update_3d(mix, vh, &sp) == SAGE_OK, "update far");
    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix far");
    float fl = 0.0f, fr = 0.0f;
    measure_lr_rms(out, 2048u, &fl, &fr);
    CHECK(fr < rr * 0.45f, "distance curve attenuates far 3D source");

    /* 2. Doppler: approaching vs receding along -Z must shift frequency (zero-crossing count). */
    sp.position_m[0] = 0.0f; sp.position_m[2] = -10.0f;
    sp.velocity_mps[0] = 0.0f; sp.velocity_mps[2] = 60.0f; /* moving toward listener at origin */
    CHECK(sage_audio_voice_update_3d(mix, vh, &sp) == SAGE_OK, "update approaching");
    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix approaching");
    uint32_t zc_approach = count_zero_crossings(out, 2048u);

    sp.velocity_mps[2] = -60.0f; /* moving away from listener */
    CHECK(sage_audio_voice_update_3d(mix, vh, &sp) == SAGE_OK, "update receding");
    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix receding");
    uint32_t zc_recede = count_zero_crossings(out, 2048u);
    CHECK(zc_approach > zc_recede + 18u, "Doppler raises pitch approaching & lowers pitch receding");

    CHECK(sage_audio_voice_stop(mix, vh) == SAGE_OK, "stop 3D voice");
    CHECK(sage_audio_voice_is_active(mix, vh) == 0, "stopped voice inactive");
    sage_audio_mixer_destroy(mix);
    return 0;
}

static int test_priority_voice_stealing(void) {
    SageAudioConfig cfg = sage_audio_config_default();
    cfg.max_voices = 2u;
    SageAudioMixer* mix = sage_audio_mixer_create(&cfg);
    CHECK(mix != NULL, "create 2-voice mixer");

    static float pcm[1024];
    fill_sine(pcm, 1024u, 440.0f, 48000u);
    SageAudioClip clip = 0u;
    SageAudioEvent ev = 0u;
    CHECK(sage_audio_clip_register(mix, pcm, 1024u, 1u, &clip) == SAGE_OK, "clip");
    CHECK(sage_audio_event_create(mix, "sfx", clip, 0u, 0.0f, 1.0f, 0.8f, 1.0f, 1.0f, 0u, &ev) == SAGE_OK, "ev");

    SageAudioSpatialDesc low = sage_audio_spatial_default();
    low.priority = 30u; low.looping = 1;
    SageAudioSpatialDesc high = sage_audio_spatial_default();
    high.priority = 220u; high.looping = 1;

    SageAudioVoiceHandle v1 = 0u, v2 = 0u, v3 = 0u;
    CHECK(sage_audio_event_emit_3d(mix, ev, 1.0f, &low, &v1) == SAGE_OK, "emit low 1");
    low.priority = 50u;
    CHECK(sage_audio_event_emit_3d(mix, ev, 1.0f, &low, &v2) == SAGE_OK, "emit low 2");

    /* Another low-priority voice (priority 20) cannot steal prio 30/50 -> SAGE_ERR_LIMIT. */
    low.priority = 20u;
    CHECK(sage_audio_event_emit_3d(mix, ev, 1.0f, &low, &v3) == SAGE_ERR_LIMIT,
          "lower priority cannot steal higher priority voices");

    /* High priority (220) steals lowest-priority voice (v1, prio 30)! */
    CHECK(sage_audio_event_emit_3d(mix, ev, 1.0f, &high, &v3) == SAGE_OK, "high prio steals low prio");
    CHECK(sage_audio_voice_is_active(mix, v1) == 0, "lowest priority voice v1 stolen");
    CHECK(sage_audio_voice_is_active(mix, v2) == 1 && sage_audio_voice_is_active(mix, v3) == 1,
          "v2 and new v3 active");

    SageAudioStats st;
    sage_audio_get_stats(mix, &st);
    CHECK(st.stolen_voices == 1u && st.active_voices == 2u, "stolen voice counter tracked");
    sage_audio_mixer_destroy(mix);
    return 0;
}

static int test_occlusion_and_tunnel_fdn_reverb(void) {
    SageWorldConfig wcfg = sage_ecs_config_default();
    SageWorld* world = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    CHECK(world && phys && sage_phys_world_bind(phys, world) == SAGE_OK, "physics setup");

    /* Solid concrete wall at Z = -5.0 separating listener (0,1,0) and source (0,1,-10). */
    SageEntity wall = sage_ecs_entity_create(world);
    SageTransform wtf; sage_transform_identity(&wtf);
    wtf.position_m[1] = 2.0f; wtf.position_m[2] = -5.0f;
    SagePhysicsBody wpb; memset(&wpb, 0, sizeof(wpb));
    wpb.shape = SAGE_PHYSICS_SHAPE_BOX;
    wpb.flags = SAGE_PHYSICS_BODY_STATIC;
    wpb.collision_layer = SAGE_PHYS_LAYER_STATIC;
    wpb.collision_mask = SAGE_PHYS_MASK_ALL;
    wpb.dimensions_m[0] = 8.0f; wpb.dimensions_m[1] = 4.0f; wpb.dimensions_m[2] = 0.5f;
    sage_ecs_transform_set(world, wall, &wtf);
    sage_ecs_physics_body_set(world, wall, &wpb);
    CHECK(sage_phys_body_add(phys, wall) == SAGE_OK, "add wall");

    SageAudioConfig cfg = sage_audio_config_default();
    SageAudioMixer* mix = sage_audio_mixer_create(&cfg);
    CHECK(mix != NULL, "create mixer");

    SageAudioBus ext_bus = 0u;
    CHECK(sage_audio_bus_create(mix, "exterior", &ext_bus) == SAGE_OK, "ext bus");
    CHECK(sage_audio_bus_set_exterior(mix, ext_bus, 1) == SAGE_OK, "mark exterior");

    /* Register Tunnel reverb zone covering X in [-6,6], Y in [0,6], Z in [-30,-12] */
    SageAudioReverbZoneDesc tz = sage_audio_reverb_zone_default(SAGE_AUDIO_REVERB_TUNNEL);
    tz.aabb_min_m[0] = -6.0f; tz.aabb_min_m[1] = 0.0f; tz.aabb_min_m[2] = -30.0f;
    tz.aabb_max_m[0] =  6.0f; tz.aabb_max_m[1] = 6.0f; tz.aabb_max_m[2] = -12.0f;
    SageAudioReverbZone z_id = 0u;
    CHECK(sage_audio_reverb_zone_add(mix, &tz, &z_id) == SAGE_OK, "add tunnel zone");

    static float hi_tone[4800];
    fill_sine(hi_tone, 4800u, 3200.0f, 48000u);
    SageAudioClip clip = 0u;
    SageAudioEvent ev = 0u;
    CHECK(sage_audio_clip_register(mix, hi_tone, 4800u, 1u, &clip) == SAGE_OK, "clip");
    CHECK(sage_audio_event_create(mix, "hi", clip, 0u, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 4u, &ev) == SAGE_OK, "ev");

    SageAudioListener lis = sage_audio_listener_default();
    lis.position_m[1] = 1.5f;
    sage_audio_listener_set(mix, &lis);

    /* Unoccluded source at Z = -2 (in front of wall) vs occluded at Z = -10 (behind wall). */
    SageAudioSpatialDesc sp = sage_audio_spatial_default();
    sp.position_m[1] = 1.5f; sp.position_m[2] = -10.0f;
    sp.looping = 1; sp.occludable = 1; sp.reverb_send = 0.0f;
    SageAudioVoiceHandle vh = 0u;
    CHECK(sage_audio_event_emit_3d(mix, ev, 1.0f, &sp, &vh) == SAGE_OK, "emit behind wall");
    for (int i = 0; i < 30; ++i) {
        sage_audio_occlusion_update(mix, phys, SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY, 1.0f / 30.0f);
    }
    CHECK(sage_audio_voice_get_occlusion(mix, vh) > 0.70f, "physics raycast detects wall occlusion");

    static float out[2048 * 2];
    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix occluded");
    float occ_l = 0.0f, occ_r = 0.0f;
    measure_lr_rms(out, 2048u, &occ_l, &occ_r);

    /* Move source in front of wall -> occlusion drops & high-freq RMS rises significantly. */
    sp.position_m[2] = -3.0f;
    sage_audio_voice_update_3d(mix, vh, &sp);
    for (int i = 0; i < 30; ++i) {
        sage_audio_occlusion_update(mix, phys, SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY, 1.0f / 30.0f);
    }
    CHECK(sage_audio_voice_get_occlusion(mix, vh) < 0.15f, "clear line-of-sight clears occlusion");
    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix clear");
    float clr_l = 0.0f, clr_r = 0.0f;
    measure_lr_rms(out, 2048u, &clr_l, &clr_r);
    CHECK(clr_l > occ_l * 2.5f, "wall occlusion attenuates & low-passes 3D source");
    sage_audio_voice_stop(mix, vh);

    /* Move listener into the TUNNEL reverb zone: exterior bus occluded & FDN produces wet tail! */
    lis.position_m[2] = -20.0f;
    sage_audio_listener_set(mix, &lis);
    for (int i = 0; i < 40; ++i) {
        sage_audio_occlusion_update(mix, phys, SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY, 1.0f / 30.0f);
    }
    SageAudioStats stats;
    sage_audio_get_stats(mix, &stats);
    CHECK(stats.active_reverb_preset == SAGE_AUDIO_REVERB_TUNNEL, "tunnel zone active");
    CHECK(stats.reverb_wet > 0.50f, "tunnel FDN wet gain engaged");
    CHECK(sage_audio_bus_get_occlusion(mix, ext_bus) > 0.70f, "exterior ambiance bus occluded in tunnel");

    /* Emit short 100ms pulse into tunnel with reverb_send=1.0, then verify FDN tail after pulse ends. */
    sp.position_m[2] = -21.0f; sp.looping = 0; sp.reverb_send = 1.0f; sp.occludable = 0;
    CHECK(sage_audio_event_emit_3d(mix, ev, 1.0f, &sp, &vh) == SAGE_OK, "emit tunnel pulse");
    /* Mix 4800 frames (pulse finishes), then mix 4800 more frames of pure FDN tail. */
    static float tail[4800 * 2];
    CHECK(sage_audio_mix(mix, tail, 4800u) == SAGE_OK, "mix pulse");
    CHECK(sage_audio_mix(mix, tail, 4800u) == SAGE_OK, "mix reverb tail");
    float tl = 0.0f, tr = 0.0f;
    measure_lr_rms(tail, 4800u, &tl, &tr);
    CHECK(tl > 0.01f && tr > 0.01f, "Hadamard FDN produces stereo reverb tail in tunnel");

    sage_audio_mixer_destroy(mix);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
    return 0;
}

static int test_quantized_stems_and_stingers(void) {
    SageAudioConfig cfg = sage_audio_config_default();
    cfg.sample_rate_hz = 48000u;
    SageAudioMixer* mix = sage_audio_mixer_create(&cfg);
    CHECK(mix != NULL, "create mixer");
    CHECK(sage_audio_music_set_tempo(mix, 120.0f, 4u) == SAGE_OK, "set 120 BPM 4/4");
    /* At 120 BPM @ 48 kHz: 1 beat = 24000 frames, 1 bar = 96000 frames. */

    static float dc[1024];
    for (uint32_t i = 0u; i < 1024u; ++i) dc[i] = 0.5f;
    SageAudioClip clip = 0u;
    SageAudioStem stem = 0u;
    SageAudioEvent stinger = 0u;
    CHECK(sage_audio_clip_register(mix, dc, 1024u, 1u, &clip) == SAGE_OK, "clip");
    CHECK(sage_audio_stem_create(mix, "pursuit", clip, 0u, &stem) == SAGE_OK, "stem");
    CHECK(sage_audio_event_create(mix, "sting", clip, 0u, 0.0f, 1.0f, 0.4f, 1.0f, 1.0f, 2u, &stinger) == SAGE_OK, "sting");

    CHECK(sage_audio_music_start(mix, 1) == SAGE_OK, "start transport");
    /* Advance 1000 frames into beat 0, then queue stem fade & stinger for NEXT_BEAT (frame 24000). */
    static float out[4096 * 2];
    CHECK(sage_audio_mix(mix, out, 1000u) == SAGE_OK, "advance into beat 0");
    CHECK(sage_audio_stem_fade_quantized(mix, stem, 1.0f, 0.0f, SAGE_AUDIO_QUANTIZE_NEXT_BEAT) == SAGE_OK,
          "queue quantized stem");
    CHECK(sage_audio_stinger_queue(mix, stinger, 1.0f, SAGE_AUDIO_QUANTIZE_NEXT_BEAT) == SAGE_OK,
          "queue quantized stinger");

    /* Before beat 1 (frame 20000): stem must still be silent! */
    for (int i = 0; i < 4; ++i) CHECK(sage_audio_mix(mix, out, 4096u) == SAGE_OK, "mix pre-beat");
    CHECK(fabsf(out[4095 * 2]) < 1e-5f, "quantized stem & stinger stay silent before beat boundary");

    /* Cross frame 24000 (beat 1): 1000 + 4*4096 + 4096 = 21480; beat 1 lands at local offset 2520! */
    CHECK(sage_audio_mix(mix, out, 4096u) == SAGE_OK, "mix up to frame 21480");
    CHECK(sage_audio_mix(mix, out, 4096u) == SAGE_OK, "mix across beat 1 (21480..25576)");
    uint32_t bar = 0u, beat = 0u;
    sage_audio_music_position(mix, &bar, &beat, NULL);
    CHECK(bar == 0u && beat == 1u, "music transport reports bar 0 beat 1");
    CHECK(fabsf(out[2519 * 2]) < 1e-5f, "sample 23999 (1 sample before beat 1) still silent");
    CHECK(out[2520 * 2] > 0.65f, "sample 24000 (exact beat 1) fires stem (0.5) + stinger (0.2)!");

    sage_audio_mixer_destroy(mix);
    return 0;
}

static int test_streaming_and_radio_scheduler(const char* pack_dir, const char* pack_file) {
    if (!pack_dir || !pack_file) return 0;

    SageVfs* vfs = sage_vfs_stdio_create(pack_dir, NULL);
    CHECK(vfs != NULL, "create stdio vfs");
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&acfg, NULL);
    CHECK(mgr != NULL, "create asset mgr");
    CHECK(sage_asset_mount_pack(mgr, vfs, pack_file) == SAGE_OK, "mount demo.sagepack");

    SageAssetHandle h_bank = 0u, h_radio = 0u, h_wav = 0u;
    SageAudioBankView bv;
    SageSchemaView rv;
    CHECK(sage_asset_load(mgr, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &h_bank) == SAGE_OK &&
          sage_asset_get_audio_bank(mgr, h_bank, &bv) == SAGE_OK, "load audio/demo_bank");
    CHECK(sage_asset_load(mgr, "config/radio", SAGE_ASSET_SCHEMA, &h_radio) == SAGE_OK &&
          sage_asset_get_schema(mgr, h_radio, &rv) == SAGE_OK, "load config/radio");

    SageAudioConfig cfg = sage_audio_config_default();
    SageAudioMixer* mix = sage_audio_mixer_create(&cfg);
    CHECK(mix != NULL, "create mixer");

    /* 1. SAGEAUD1 QOA Streaming + Peak Envelope + Markers */
    SageAudioBankStream* bstream = NULL;
    SageAudioClip qoa_clip = 0u;
    CHECK(sage_audio_bank_stream_create(mix, &bv, "music_cruise", 1, NULL, &bstream, &qoa_clip) == SAGE_OK,
          "create QOA bank stream");
    CHECK(sage_audio_bank_stream_frame_count(bstream) >= 48000u, "QOA stream frame count valid");
    CHECK(sage_audio_bank_stream_peak_at(bstream, 4000u) > 0.05f, "SAGEAUD1 peak envelope readable");

    SageAudioStem qoa_stem = 0u;
    CHECK(sage_audio_stem_create(mix, "qoa_cruise", qoa_clip, 0u, &qoa_stem) == SAGE_OK, "qoa stem");
    CHECK(sage_audio_stem_fade(mix, qoa_stem, 0.8f, 0.0f) == SAGE_OK, "fade qoa stem");
    CHECK(sage_audio_music_start(mix, 1) == SAGE_OK, "start qoa stem");

    static float out[2048 * 2];
    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix streamed QOA pages");
    float ql = 0.0f, qr = 0.0f;
    measure_lr_rms(out, 2048u, &ql, &qr);
    CHECK(ql > 0.02f && sage_audio_bank_stream_cursor(bstream) >= 2048u,
          "QOA demand-paged stream decodes live audio inside sage_audio_mix");
    sage_audio_music_pause(mix);

    /* 2. miniaudio Encoded Memory Stream (WAV blob -> demand-paged stream) */
    const uint8_t* wav_bytes = NULL;
    size_t wav_size = 0u;
    CHECK(sage_asset_load(mgr, "audio/stinger_raw", SAGE_ASSET_BLOB, &h_wav) == SAGE_OK &&
          sage_asset_get_blob(mgr, h_wav, &wav_bytes, &wav_size) == SAGE_OK, "load raw wav blob");
    SageAudioEncodedStream* estream = NULL;
    SageAudioClip enc_clip = 0u;
    CHECK(sage_audio_encoded_stream_create(mix, wav_bytes, wav_size, 0, NULL, &estream, &enc_clip) == SAGE_OK,
          "create miniaudio encoded memory stream");
    SageAudioEvent enc_ev = 0u;
    CHECK(sage_audio_event_create(mix, "enc_stinger", enc_clip, 0u, 0.0f, 1.0f, 0.9f, 1.0f, 1.0f, 1u, &enc_ev) == SAGE_OK,
          "encoded stream event");
    CHECK(sage_audio_event_emit(mix, enc_ev, 1.0f) == SAGE_OK, "emit encoded stream");
    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix miniaudio encoded stream");
    measure_lr_rms(out, 2048u, &ql, &qr);
    CHECK(ql > 0.02f, "miniaudio encoded stream outputs live PCM");

    /* 3. Data-driven In-Vehicle Radio Station Scheduler (SAGEBIN1 + SageSky) */
    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 22.5f; /* night -> should select dj_night on clear sky */
    scfg.initial_preset = SAGE_WEATHER_CLEAR;
    SageSky* sky = sage_sky_create(&scfg, NULL);
    CHECK(sky != NULL, "create sky for radio");

    SageAudioBus radio_bus = 0u;
    CHECK(sage_audio_bus_create(mix, "radio", &radio_bus) == SAGE_OK, "radio bus");
    SageRadio* radio = sage_radio_create(mix, &bv, &rv, radio_bus, NULL);
    CHECK(radio != NULL && sage_radio_state(radio)->station_count == 2u, "radio loaded 2 stations");

    CHECK(sage_radio_set_station(radio, 0) == SAGE_OK, "tune station 0");
    CHECK(strcmp(sage_radio_state(radio)->station_name, "KUMO FM 98.7") == 0, "station 0 name");
    CHECK(sage_radio_state(radio)->segment_kind == SAGE_RADIO_SEG_TRACK, "starts on TRACK");

    /* Advance past track0 (~1.2s) -> IDENT -> DJ_LINE (night)! */
    int saw_ident = 0, saw_night_dj = 0, saw_storm_dj = 0;
    for (int step = 0; step < 30; ++step) {
        sage_radio_update(radio, sky, 0.10f);
        const SageRadioState* rs = sage_radio_state(radio);
        if (rs->segment_kind == SAGE_RADIO_SEG_IDENT) saw_ident = 1;
        if (rs->segment_kind == SAGE_RADIO_SEG_DJ_LINE &&
            strcmp(rs->current_clip_name, "radio_dj_night") == 0) {
            saw_night_dj = 1;
        }
    }
    CHECK(saw_ident && saw_night_dj, "radio schedules TRACK -> IDENT -> time-of-day DJ line");

    /* Switch weather to thunderstorm & tune station 1 -> schedules storm DJ line! */
    sage_sky_transition_to(sky, SAGE_WEATHER_THUNDERSTORM, 0.05f);
    sage_sky_update(sky, 0.2f);
    CHECK(sage_radio_next_station(radio) == 1, "tune next station -> 1");
    CHECK(strcmp(sage_radio_state(radio)->station_name, "NEKO LO-FI 104.3") == 0, "station 1 name");
    for (int step = 0; step < 40; ++step) {
        sage_radio_update(radio, sky, 0.10f);
        const SageRadioState* rs = sage_radio_state(radio);
        if (rs->segment_kind == SAGE_RADIO_SEG_DJ_LINE &&
            strcmp(rs->current_clip_name, "radio_dj_storm") == 0) {
            saw_storm_dj = 1;
        }
    }
    CHECK(saw_storm_dj, "radio selects weather-aware storm DJ line during thunderstorm");

    CHECK(sage_audio_mix(mix, out, 2048u) == SAGE_OK, "mix live radio output");
    measure_lr_rms(out, 2048u, &ql, &qr);
    CHECK(ql > 0.01f, "radio outputs live streamed QOA audio");

    sage_radio_destroy(radio);
    sage_sky_destroy(sky);
    sage_audio_encoded_stream_destroy(estream);
    sage_audio_bank_stream_destroy(bstream);
    sage_audio_mixer_destroy(mix);
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);
    return 0;
}

int main(int argc, char** argv) {
    const char* pack_dir = (argc >= 3) ? argv[1] : NULL;
    const char* pack_file = (argc >= 3) ? argv[2] : NULL;
    if (test_3d_spatial_panning_and_doppler() != 0) return 1;
    if (test_priority_voice_stealing() != 0) return 1;
    if (test_occlusion_and_tunnel_fdn_reverb() != 0) return 1;
    if (test_quantized_stems_and_stingers() != 0) return 1;
    if (test_streaming_and_radio_scheduler(pack_dir, pack_file) != 0) return 1;
    printf("sage_audio_test (%s): all checks passed\n", sage_phys_backend_name());
    return 0;
}
