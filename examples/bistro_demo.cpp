/*
 * SAGE Amazon Lumberyard Bistro v5.2 Benchmark Demo (sage_bistro_demo).
 *
 * Pure SAGE public APIs (zero SDL, zero STL streams — loads both demo.sagepack
 * and bistro_exterior.sagebistro exclusively through SageVfs; the M23 offline
 * shot exporter is the one place that writes files, PPM frames with stdio):
 *   - 2.83M-triangle, 132-material textured Parisian Bistro Exterior (or 1.05M
 *     Bistro Interior via --interior) baked offline via sage_bistro_bake
 *   - Full PBR texture set: sRGB BaseColor + Alpha-Cutout, ORM, BC5 Normal Maps,
 *     GPU mipmaps + 8x anisotropic filtering
 *   - 512x256 RGBA16F HDR IBL & sky dome from san_giuseppe_bridge_4k.hdr + M5
 *     volumetric drifting clouds
 *   - TBDR-friendly 2-cascade sun shadow maps (frustum-culled far + near) with
 *     strictly TRANSIENT / STORE_OP_DONT_CARE HDR depth (Apple Silicon & Mali-G610)
 *   - Realistic rain: procedural cobblestone puddles, animated raindrop ripples,
 *     and sage_vfx falling rain streaks + street splashes (R cycles weather)
 *   - Jolt static triangle-mesh collision + SageCharacterController walk mode
 *     (F toggles Walk with Collision vs. Free-Fly no-clip; Space jumps)
 *
 * Controls:
 *   W/A/S/D, Space : Walk with Jolt collision & jump (or Free-Fly with Q/E)
 *   Shift          : Sprint (2.5x walk / 3x fly)
 *   Arrow Keys     : Look yaw / pitch
 *   F              : Toggle Walk (Jolt Collision) <-> Free-Fly (No-Clip)
 *   1..4           : Curated Bistro camera presets
 *   C              : Toggle smooth cinematic benchmark flythrough
 *   N              : Cycle time-of-day (Afternoon / Golden Hour / Night / Morning)
 *   R              : Cycle weather (Partly Cloudy / Heavy Rain / Thunderstorm)
 *   H              : Toggle 2-cascade sun shadows
 *   T / F1 / Esc   : ACES-AgX tonemap / Toggle HUD / Quit
 *
 * M23 cinematic options:
 *   --quality=cinematic --fstop=2.8 [--focal-mm=50] engages the physical lens
 *   (depth of field + tour-target rack focus). --letterbox=2.39, --grain=0.12
 *   and --ca=1 add the lens/framing post effects.
 *   --export-shot=<dir> renders fixed-rate frames offscreen (PPM) with
 *   --export-frames=N (default 48), --export-fps=24 and --accumulate=N
 *   (subframes averaged across the 180-degree shutter for reference motion
 *   blur and DoF). Combine with --no-taa for the accumulation reference.
 *
 * M25 projected decals:
 *   --decals=N scatters N clustered PBR decals (area-weighted, on surfaces near
 *   the camera presets) evaluated inside the forward pass; the benchmark report
 *   prints the decal binning stats and render passes per frame.
 */
#include "sage/sage_asset.h"
#include "sage/sage_bistro_format.h"
#include "sage/sage_build_info.h"
#include "sage/sage_material.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"
#include "sage/sage_probe.h"
#include "sage/sage_ui.h"
#include "sage/sage_vfx.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

static const uint32_t kMaxFrameSamples = 8192u;
static const float kEyeHeightAboveCenter = 0.72f;

struct BistroMeshRuntime {
    SageMesh3D mesh;
    SageMaterial3D mat;
    SageMaterialHandle mat_handle;
    int32_t cast_shadow;
    int32_t is_glass;
    uint32_t tri_count;
};

struct BistroState {
    const char* pack_dir;
    const char* scene_file;
    const char* phys_pack_file;
    const char* phys_asset_path;
    const char* probe_pack_file;
    const char* probe_asset_path;
    int32_t probe_gi_off;
    float initial_hour;
    SageProbeVolume* probe_volume;
    int bench_mode;
    int32_t shadows_enabled;
    int32_t prepass_enabled;
    int32_t lights_enabled;
    int32_t glass_enabled;

    /* M25 --decals=N: surface decals sampled at load time */
    uint32_t decal_target;
    SageR3dDecal* decals;
    uint32_t decal_count;
    uint32_t decal_seen;      /* Candidate triangles streamed through the reservoir */
    SageR3dDecalImage decal_images[4];
    double sum_decals_visible;
    double sum_decal_entries;

    SagePlatform* platform;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageVfxWorld* vfx;
    SageUiContext* ui;
    SageCharacterController* character;
    SageMesh3D m_unit_box;
    SageShaderAssetView sh_ui_vs, sh_ui_fs;
    int ui_gpu_inited;
    int show_hud;

    /* Ink fallback offscreen readback (when --backend=ink) */
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;

    /* Loaded SAGEBST1 scene data */
    SageBistroHeader header;
    SageMaterialLib* mat_lib;
    uint32_t loaded_mtl1_count;
    SageTexture3D* textures;
    uint32_t texture_count;
    BistroMeshRuntime* meshes;
    uint32_t mesh_count;
    uint32_t collider_mesh_count;
    uint32_t collider_tri_count;
    int phys_prebaked;
    double load_ms;
    double phys_ms;

    /* Camera, walk/fly mode & weather controls */
    float cam_pos[3];
    float cam_yaw;
    float cam_pitch;
    float cam_fov;
    int active_preset;
    int cinematic_tour;
    int walk_mode;    /* 1 = Jolt character collision, 0 = Free-Fly no-clip */
    float tour_time;
    int time_mode;    /* 0=Afternoon, 1=Golden Hour, 2=Night, 3=Morning */
    int weather_mode; /* 0=Partly Cloudy, 1=Heavy Rain, 2=Thunderstorm */
    uint32_t rng_state;
    SageTonemapMode tonemap;
    int prev_keys[16];

    /* M23 cinematic lens & offline shot export */
    float cine_fstop; /* > 0 engages DoF on the cinematic tour with target autofocus */
    float cine_focal_mm;
    float letterbox_aspect;
    float film_grain;
    float chromatic_aberration;
    int export_active;
    int export_frames;
    int export_accum;
    float export_fps;
    int export_done;
    int32_t export_w, export_h;
    const char* export_dir;
    float* export_acc;
    uint8_t* export_px;

    /* HUD widgets */
    SageUiId ui_panel;
    SageUiId ui_title;
    SageUiId ui_perf;
    SageUiId ui_geo;
    SageUiId ui_scene;
    SageUiId ui_hint;

    /* Benchmark telemetry */
    float frame_ms_samples[kMaxFrameSamples];
    uint32_t sample_count;
    uint64_t frames_rendered;
    double sum_frame_ms;
    double sum_gpu_ms;
    double sum_tris_drawn;
    double sum_draw_calls;
    double hud_accum_s;
    double hud_fps;
    double hud_frame_ms;
    double hud_p99_ms;

    /* M21 quality profiles: --quality=, --quality-cycle=, --no-dynres */
    int quality_preset;   /* -1 = legacy SageRender3DConfig profile */
    float quality_cycle_s; /* > 0 cycles all presets mid-shot */
    int dynres_off;
    float dynres_target_ms; /* > 0 overrides the preset's GPU-time target */
    int taa_off;            /* M22 --no-taa: the preset's tiers without the temporal resolve */
    float render_scale;     /* > 0: --render-scale= fixes the internal resolution (implies --no-dynres) */
    int q_idx;            /* Preset requested for the frame being built */
    int q_prev_idx;       /* Preset that rendered the frame whose dt we just measured */
    int q_switch_frames;  /* Remaining samples attributed to a switch */
    uint32_t q_cycles;    /* Completed passes over all presets */
    double q_clock;
    float q_samples[SAGE_R3D_QUALITY_PRESET_COUNT][kMaxFrameSamples / 4u];
    uint32_t q_count[SAGE_R3D_QUALITY_PRESET_COUNT];
    float q_switch_worst[SAGE_R3D_QUALITY_PRESET_COUNT];
    double q_gpu_sum[SAGE_R3D_QUALITY_PRESET_COUNT];
    double q_scale_sum[SAGE_R3D_QUALITY_PRESET_COUNT];
    uint32_t q_gpu_n[SAGE_R3D_QUALITY_PRESET_COUNT];
    float q_switch_ratio[SAGE_R3D_QUALITY_PRESET_COUNT]; /* worst switch frame / median of the 8 frames before */
    float q_recent[8];
    uint32_t q_recent_n;
    uint32_t q_first_sample; /* frame_ms_samples index where recording started */
    int q_recording;
};

static float compute_percentile_ms(const float* samples, uint32_t count, float pct);

static SageR3dQualityProfile bistro_profile(const BistroState* st, int idx) {
    SageR3dQualityProfile q;
    (void)sage_r3d_quality_preset((SageR3dQualityPreset)idx, &q);
    if (st->dynres_off) q.dynamic_resolution = 0u;
    if (st->dynres_target_ms > 0.0f && q.dynamic_resolution) q.dynres_target_gpu_ms = st->dynres_target_ms;
    if (st->taa_off) {
        q.temporal_aa = SAGE_R3D_TAA_OFF;
        q.upscaler = SAGE_R3D_UPSCALE_BILINEAR;
        q.motion_vectors = SAGE_R3D_MOTION_CAMERA;
        q.taa_sharpen = 0.0f;
    }
    if (st->render_scale > 0.0f) {
        q.dynamic_resolution = 0u;
        q.render_scale = st->render_scale;
        q.dynres_min_scale = q.dynres_max_scale = st->render_scale;
    }
    return q;
}

static void bistro_apply_quality(BistroState* st) {
    if (!st->r3d || st->quality_preset < 0) return;
    if (st->quality_cycle_s > 0.0f) {
        SageR3dQualityProfile all[SAGE_R3D_QUALITY_PRESET_COUNT];
        for (int i = 0; i < (int)SAGE_R3D_QUALITY_PRESET_COUNT; ++i) all[i] = bistro_profile(st, i);
        SageResult rr = sage_r3d_reserve_quality_profiles(st->r3d, all, SAGE_R3D_QUALITY_PRESET_COUNT);
        std::printf("Quality: reserved targets for all presets (%s)\n", rr == SAGE_OK ? "ok" : "over budget");
    }
    SageR3dQualityProfile q = bistro_profile(st, st->quality_preset);
    (void)sage_r3d_set_quality_profile(st->r3d, &q);
    st->q_idx = st->q_prev_idx = st->quality_preset;
    std::printf("Quality: %s%s%s\n", sage_r3d_quality_preset_name((SageR3dQualityPreset)st->quality_preset),
                q.dynamic_resolution ? " + dynamic resolution" : "",
                st->quality_cycle_s > 0.0f ? " (cycling presets)" : "");
}

/* Attributes the measured frame to the profile that rendered it, then advances the cycle. */
static void bistro_quality_frame(BistroState* st, float ms, float dt) {
    if (st->quality_preset < 0 || !st->r3d) return;
    int pi = st->q_prev_idx;
    int record = st->quality_cycle_s <= 0.0f || st->q_cycles >= 1u; /* first cycle warms up */
    if (record && !st->q_recording) {
        st->q_recording = 1;
        st->q_first_sample = st->sample_count > 0u ? st->sample_count - 1u : 0u;
    }
    if (record && pi >= 0 && pi < (int)SAGE_R3D_QUALITY_PRESET_COUNT) {
        if (st->q_switch_frames > 0) {
            if (ms > st->q_switch_worst[pi]) st->q_switch_worst[pi] = ms;
            if (st->q_recent_n >= 8u) {
                float local = compute_percentile_ms(st->q_recent, 8u, 0.50f);
                float ratio = local > 0.0f ? ms / local : 0.0f;
                if (ratio > st->q_switch_ratio[pi]) st->q_switch_ratio[pi] = ratio;
            }
        } else if (st->q_count[pi] < kMaxFrameSamples / 4u) {
            st->q_samples[pi][st->q_count[pi]++] = ms;
        }
        SageRender3DStats rs;
        sage_r3d_get_stats(st->r3d, &rs);
        st->q_gpu_sum[pi] += rs.gpu_time_ms;
        st->q_scale_sum[pi] += rs.render_scale;
        st->q_gpu_n[pi]++;
    }
    if (st->q_switch_frames > 0) {
        st->q_switch_frames--;
    } else {
        st->q_recent[st->q_recent_n % 8u] = ms;
        st->q_recent_n++;
    }
    if (st->quality_cycle_s > 0.0f) {
        st->q_clock += dt;
        if (st->q_clock >= st->quality_cycle_s) {
            st->q_clock -= st->quality_cycle_s;
            st->q_idx = (st->q_idx + 1) % (int)SAGE_R3D_QUALITY_PRESET_COUNT;
            if (st->q_idx == st->quality_preset) st->q_cycles++;
            SageR3dQualityProfile q = bistro_profile(st, st->q_idx);
            (void)sage_r3d_set_quality_profile(st->r3d, &q);
            st->q_switch_frames = 2; /* the switch frame and the one after it */
        }
    }
    st->q_prev_idx = st->q_idx;
}

static float next_rand01(uint32_t* s) {
    uint32_t x = *s;
    if (x == 0u) x = 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return (float)(x & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

static int name_contains_ci(const char* hay, const char* needle) {
    size_t nlen = std::strlen(needle);
    if (nlen == 0u) return 1;
    for (size_t i = 0u; hay[i] != '\0'; ++i) {
        size_t j = 0u;
        while (j < nlen && hay[i + j] != '\0') {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            ++j;
        }
        if (j == nlen) return 1;
    }
    return 0;
}

static int is_clear_glass_mesh(const char* name) {
    return (name_contains_ci(name, "glass") && !name_contains_ci(name, "stained")) ||
           name_contains_ci(name, "liquorbottle");
}

static int is_non_solid_collider_mesh(const char* name) {
    return name_contains_ci(name, "foliage") ||
           name_contains_ci(name, "leaves") ||
           name_contains_ci(name, "flower") ||
           name_contains_ci(name, "ivy") ||
           name_contains_ci(name, "stringlight") ||
           name_contains_ci(name, "emissive") ||
           name_contains_ci(name, "bulb") ||
           name_contains_ci(name, "chains") ||
           name_contains_ci(name, "curtain") ||
           name_contains_ci(name, "cutlery") ||
           name_contains_ci(name, "ashtray");
}

static void sync_character_to_camera(BistroState* st) {
    if (!st->character) return;
    float cpos[3] = { st->cam_pos[0], st->cam_pos[1] - kEyeHeightAboveCenter, st->cam_pos[2] };
    sage_char_set_position(st->character, cpos);
}

static void apply_camera_preset(BistroState* st, int idx) {
    if (st->header.camera_count == 0u) return;
    if (idx < 0) idx = 0;
    if ((uint32_t)idx >= st->header.camera_count) idx = (int)st->header.camera_count - 1;
    const SageBistroCameraDesc& c = st->header.cameras[idx];
    st->cam_pos[0] = c.position[0];
    st->cam_pos[1] = c.position[1];
    st->cam_pos[2] = c.position[2];
    float dx = c.target[0] - c.position[0];
    float dy = c.target[1] - c.position[1];
    float dz = c.target[2] - c.position[2];
    float horiz = std::sqrt(dx * dx + dz * dz);
    st->cam_yaw = std::atan2(dx, dz);
    st->cam_pitch = std::atan2(dy, horiz > 1e-4f ? horiz : 1e-4f);
    st->cam_fov = (c.fov_y_degrees > 20.0f && c.fov_y_degrees < 110.0f) ? c.fov_y_degrees : 52.0f;
    st->active_preset = idx;
    /* Aerial rooftop vista stays in Free-Fly; street presets sync the Jolt walking controller */
    if (c.position[1] > 6.5f) {
        st->walk_mode = 0;
    } else if (st->character) {
        sync_character_to_camera(st);
    }
}

static void apply_time_of_day(BistroState* st) {
    static const float kHours[4] = { 14.50f, 18.05f, 21.15f, 9.85f };
    sage_sky_set_time_of_day(st->sky, kHours[st->time_mode & 3]);
}

static const char* time_mode_name(int mode) {
    static const char* kNames[4] = { "AFTERNOON", "GOLDEN HR", "NIGHT", "MORNING" };
    return kNames[mode & 3];
}

static const char* weather_mode_name(int mode) {
    static const char* kNames[3] = { "CLOUDS", "RAIN", "STORM" };
    return kNames[mode % 3];
}

static void apply_weather_mode(BistroState* st) {
    static const SageWeatherPreset kPres[3] = {
        SAGE_WEATHER_PARTLY_CLOUDY, SAGE_WEATHER_RAIN, SAGE_WEATHER_THUNDERSTORM
    };
    sage_sky_set_weather(st->sky, kPres[st->weather_mode % 3]);
    /* Fast-forward wetness/cloud transition so pressing R gives instant puddles + rain */
    for (int i = 0; i < 60; ++i) {
        sage_sky_update(st->sky, 0.25f);
    }
}

static int cmp_float_asc(const void* a, const void* b) {
    float fa = *static_cast<const float*>(a);
    float fb = *static_cast<const float*>(b);
    return (fa > fb) - (fa < fb);
}

static float compute_percentile_ms(const float* samples, uint32_t count, float pct) {
    if (!samples || count == 0u) return 0.0f;
    float* tmp = static_cast<float*>(sage_alloc(NULL, (size_t)count * sizeof(float)));
    if (!tmp) return 0.0f;
    std::memcpy(tmp, samples, (size_t)count * sizeof(float));
    std::qsort(tmp, count, sizeof(float), cmp_float_asc);
    uint32_t idx = (uint32_t)(pct * (float)(count - 1u) + 0.5f);
    if (idx >= count) idx = count - 1u;
    float val = tmp[idx];
    sage_free(NULL, tmp);
    return val;
}

static void eval_cinematic_camera(const BistroState* st, float t, SageCamera3D* out_cam) {
    if (st->header.camera_count >= 2u) {
        float seg_dur = 4.5f;
        uint32_t n = st->header.camera_count;
        float u_total = std::fmod(t / seg_dur, (float)n);
        uint32_t i0 = (uint32_t)u_total % n;
        uint32_t i1 = (i0 + 1u) % n;
        float f = u_total - std::floor(u_total);
        float s = f * f * (3.0f - 2.0f * f);
        const SageBistroCameraDesc& a = st->header.cameras[i0];
        const SageBistroCameraDesc& b = st->header.cameras[i1];
        for (int k = 0; k < 3; ++k) {
            out_cam->position[k] = a.position[k] + (b.position[k] - a.position[k]) * s;
            out_cam->target[k]   = a.target[k]   + (b.target[k]   - a.target[k])   * s;
        }
        out_cam->position[0] += std::sin(t * 0.45f) * 1.2f;
        out_cam->position[1] += std::sin(t * 0.30f) * 0.25f;
        out_cam->fov_y_degrees = a.fov_y_degrees + (b.fov_y_degrees - a.fov_y_degrees) * s;
    } else {
        out_cam->position[0] = st->cam_pos[0];
        out_cam->position[1] = st->cam_pos[1];
        out_cam->position[2] = st->cam_pos[2];
        out_cam->target[0] = st->cam_pos[0];
        out_cam->target[1] = st->cam_pos[1];
        out_cam->target[2] = st->cam_pos[2] + 10.0f;
        out_cam->fov_y_degrees = 52.0f;
    }
    out_cam->up[0] = 0.0f; out_cam->up[1] = 1.0f; out_cam->up[2] = 0.0f;
    out_cam->near_plane = 0.15f;
    out_cam->far_plane = 280.0f;
}

/* ---- M25 --decals=N ------------------------------------------------------ */
static float decal_hash(uint32_t x, uint32_t y, uint32_t seed) {
    uint32_t h = x * 0x8DA6B343u ^ y * 0xD8163841u ^ seed * 0xCB1AB31Fu;
    h ^= h >> 13;
    h *= 0x5BD1E995u;
    h ^= h >> 15;
    return (float)(h & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

/* Four procedural decal looks: grime stain, painted arrow, crack, drain grate. */
static void bistro_create_decal_images(BistroState* st) {
    const uint32_t N = 128u;
    uint8_t* alb = static_cast<uint8_t*>(sage_alloc(NULL, (size_t)N * N * 12u));
    if (!alb) return;
    uint8_t* nrm = alb + (size_t)N * N * 4u;
    uint8_t* orm = alb + (size_t)N * N * 8u;
    for (uint32_t kind = 0u; kind < 4u; ++kind) {
        for (uint32_t y = 0u; y < N; ++y) {
            for (uint32_t x = 0u; x < N; ++x) {
                float u = ((float)x + 0.5f) / (float)N, v = ((float)y + 0.5f) / (float)N;
                float du = u - 0.5f, dv = v - 0.5f, r = std::sqrt(du * du + dv * dv) * 2.0f;
                float n = decal_hash(x / 8u, y / 8u, kind) * 0.6f + decal_hash(x / 3u, y / 3u, kind + 9u) * 0.4f;
                float a = 0.0f, shade = 1.0f, rough = 0.8f, hx = 0.0f, hy = 0.0f;
                if (kind == 0u) {        /* grime stain */
                    a = std::fmax(0.0f, std::fmin(1.0f, (1.0f - r) * 2.2f - 0.4f + (n - 0.5f) * 0.8f));
                    shade = 0.55f + 0.3f * n;
                    rough = 0.95f;
                } else if (kind == 1u) { /* painted arrow pointing +v */
                    int head = (v > 0.55f) && (std::fabs(du) < (0.95f - v) * 0.9f);
                    int shaft = (v <= 0.58f) && (v > 0.1f) && (std::fabs(du) < 0.12f);
                    a = (head || shaft) ? (0.75f + 0.25f * n) : 0.0f;
                    shade = 1.0f;
                    rough = 0.45f;
                } else if (kind == 2u) { /* crack */
                    float path = 0.5f + 0.18f * std::sin(v * 17.0f) + 0.07f * std::sin(v * 41.0f + 1.3f);
                    float d = std::fabs(u - path);
                    a = d < 0.035f ? 1.0f : (d < 0.08f ? (0.08f - d) / 0.045f * 0.6f : 0.0f);
                    shade = 0.25f;
                    rough = 0.9f;
                    hx = (u < path ? -1.0f : 1.0f) * (d < 0.06f ? 0.6f : 0.0f);
                } else {                 /* drain grate */
                    float gx = std::fabs(std::fmod(u * 8.0f, 1.0f) - 0.5f);
                    int frame = (std::fabs(du) > 0.42f || std::fabs(dv) > 0.42f);
                    a = (std::fabs(du) < 0.48f && std::fabs(dv) < 0.48f) ? 1.0f : 0.0f;
                    shade = (frame || gx > 0.3f) ? 0.45f : 0.05f;
                    rough = 0.55f;
                    hx = (gx > 0.3f && !frame) ? (std::fmod(u * 8.0f, 1.0f) < 0.5f ? 0.7f : -0.7f) : 0.0f;
                    hy = 0.0f;
                }
                size_t o = ((size_t)y * N + x) * 4u;
                float nl = std::sqrt(hx * hx + hy * hy + 1.0f);
                alb[o + 0] = alb[o + 1] = alb[o + 2] = (uint8_t)(std::fmin(1.0f, shade) * 255.0f);
                alb[o + 3] = (uint8_t)(std::fmax(0.0f, std::fmin(1.0f, a)) * 255.0f);
                nrm[o + 0] = (uint8_t)((hx / nl * 0.5f + 0.5f) * 255.0f);
                nrm[o + 1] = (uint8_t)((-hy / nl * 0.5f + 0.5f) * 255.0f);
                nrm[o + 2] = (uint8_t)((1.0f / nl * 0.5f + 0.5f) * 255.0f);
                nrm[o + 3] = 255u;
                orm[o + 0] = 255u;
                orm[o + 1] = (uint8_t)(rough * 255.0f);
                orm[o + 2] = 0u;
                orm[o + 3] = 255u;
            }
        }
        if (sage_r3d_decal_image_create_rgba8(st->r3d, N, N, alb, nrm, orm, &st->decal_images[kind]) != SAGE_OK) {
            st->decal_images[kind] = 0u;
        }
    }
    sage_free(NULL, alb);
}

/* Streams one mesh's triangles through an area-weighted reservoir of decal
 * placements on surfaces within 30 m of a camera preset. */
static void bistro_sample_decals(BistroState* st, const SageMeshVertex* verts, const uint32_t* indices,
                                 uint32_t index_count) {
    for (uint32_t t = 0u; t + 2u < index_count; t += 3u) {
        const float* p0 = verts[indices[t]].position;
        const float* p1 = verts[indices[t + 1u]].position;
        const float* p2 = verts[indices[t + 2u]].position;
        float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
        float e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
        float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
        float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        float area = 0.5f * nl;
        if (area < 0.05f) continue;
        float c[3] = { (p0[0] + p1[0] + p2[0]) / 3.0f, (p0[1] + p1[1] + p2[1]) / 3.0f, (p0[2] + p1[2] + p2[2]) / 3.0f };
        int near_cam = 0;
        for (uint32_t k = 0u; k < st->header.camera_count && !near_cam; ++k) {
            const float* cp = st->header.cameras[k].position;
            float dx = c[0] - cp[0], dy = c[1] - cp[1], dz = c[2] - cp[2];
            near_cam = (dx * dx + dy * dy + dz * dz) < 30.0f * 30.0f;
        }
        if (!near_cam) continue;
        /* Accept with probability ~ area, then reservoir-sample the accepted stream. */
        if (next_rand01(&st->rng_state) > area / 2.0f) continue;
        uint32_t slot = st->decal_seen < st->decal_target
                            ? st->decal_seen
                            : (uint32_t)(next_rand01(&st->rng_state) * (float)(st->decal_seen + 1u));
        st->decal_seen++;
        if (slot >= st->decal_target) continue;
        n[0] /= nl; n[1] /= nl; n[2] /= nl;
        SageR3dDecal d = sage_r3d_decal_default();
        std::memcpy(d.position, c, sizeof(c));
        /* Shortest arc +Y -> n, then a random yaw about the surface normal. */
        float q_al[4];
        if (n[1] < -0.9999f) {
            q_al[0] = 1.0f; q_al[1] = 0.0f; q_al[2] = 0.0f; q_al[3] = 0.0f;
        } else {
            float w = 1.0f + n[1];
            float ql = std::sqrt(n[2] * n[2] + n[0] * n[0] + w * w);
            q_al[0] = n[2] / ql; q_al[1] = 0.0f; q_al[2] = -n[0] / ql; q_al[3] = w / ql;
        }
        float yaw = next_rand01(&st->rng_state) * 6.2831853f;
        float qy[4] = { 0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw) };
        d.rotation_xyzw[0] = q_al[3] * qy[0] + q_al[0] * qy[3] + q_al[1] * qy[2] - q_al[2] * qy[1];
        d.rotation_xyzw[1] = q_al[3] * qy[1] - q_al[0] * qy[2] + q_al[1] * qy[3] + q_al[2] * qy[0];
        d.rotation_xyzw[2] = q_al[3] * qy[2] + q_al[0] * qy[1] - q_al[1] * qy[0] + q_al[2] * qy[3];
        d.rotation_xyzw[3] = q_al[3] * qy[3] - q_al[0] * qy[0] - q_al[1] * qy[1] - q_al[2] * qy[2];
        float sz = 0.5f + next_rand01(&st->rng_state) * 1.1f;
        uint32_t kind = (uint32_t)(next_rand01(&st->rng_state) * 4.0f) & 3u;
        d.size[0] = sz;
        d.size[1] = 0.4f;
        d.size[2] = kind == 2u ? sz * 1.8f : sz;
        d.image = st->decal_images[kind];
        static const float pal[4][3] = { {0.55f, 0.5f, 0.45f}, {0.95f, 0.92f, 0.85f}, {0.4f, 0.4f, 0.4f}, {0.6f, 0.6f, 0.62f} };
        std::memcpy(d.tint, pal[kind], sizeof(pal[kind]));
        d.opacity = 0.9f;
        d.priority = (int32_t)kind;
        st->decals[slot] = d;
        if (slot + 1u > st->decal_count) st->decal_count = slot + 1u;
    }
}

static SageResult load_bistro_scene(BistroState* st, SageApp* app, SageVfs* vfs) {
    uint64_t t0 = sage_platform_time_ns(st->platform);
    uint8_t* file_bytes = NULL;
    size_t file_size = 0u;
    if (sage_vfs_read_all(vfs, st->scene_file, NULL, &file_bytes, &file_size) != SAGE_OK ||
        !file_bytes || file_size < SAGE_BISTRO_HEADER_V2_SIZE) {
        sage_free(NULL, file_bytes);
        std::fprintf(stderr, "ERROR: Failed to read '%s' from '%s'. Run sage_bistro_bake first.\n",
                     st->scene_file, st->pack_dir);
        return SAGE_ERR_NOT_FOUND;
    }

    std::memset(&st->header, 0, sizeof(st->header));
    std::memcpy(&st->header, file_bytes,
                file_size < sizeof(SageBistroHeader) ? file_size : sizeof(SageBistroHeader));
    if (std::memcmp(st->header.magic, SAGE_BISTRO_MAGIC, 8u) != 0 ||
        (st->header.version != SAGE_BISTRO_VERSION_V2 && st->header.version != SAGE_BISTRO_VERSION)) {
        sage_free(NULL, file_bytes);
        std::fprintf(stderr, "ERROR: '%s' is version %u (expected %u or %u). Re-run sage_bistro_bake.\n",
                     st->scene_file, st->header.version, SAGE_BISTRO_VERSION_V2, SAGE_BISTRO_VERSION);
        return SAGE_ERR_ARGUMENT;
    }

    size_t tex_table_off = (st->header.version == SAGE_BISTRO_VERSION_V2)
                               ? SAGE_BISTRO_HEADER_V2_SIZE
                               : sizeof(SageBistroHeader);
    size_t mesh_table_off = tex_table_off + (size_t)st->header.texture_count * sizeof(SageBistroTextureEntry);
    size_t table_end = mesh_table_off + (size_t)st->header.mesh_count * sizeof(SageBistroMeshEntry);
    if (table_end > file_size) {
        sage_free(NULL, file_bytes);
        return SAGE_ERR_ARGUMENT;
    }

    /* M15: Load embedded SAGEMTL1 physically tagged material library when present (v3+) */
    st->loaded_mtl1_count = 0u;
    if (st->header.version >= SAGE_BISTRO_VERSION &&
        st->header.mat_count > 0u &&
        st->header.mat_compressed_size > 0u &&
        st->header.mat_uncompressed_size > 0u &&
        st->header.mat_data_offset + st->header.mat_compressed_size <= file_size) {
        uint8_t* raw_mtl = static_cast<uint8_t*>(sage_alloc(NULL, st->header.mat_uncompressed_size));
        if (raw_mtl) {
            size_t got = sage_lz4_decompress(file_bytes + st->header.mat_data_offset,
                                             st->header.mat_compressed_size,
                                             raw_mtl,
                                             st->header.mat_uncompressed_size);
            if (got == st->header.mat_uncompressed_size) {
                SageMaterialLibConfig mcfg = sage_material_lib_config_default();
                mcfg.max_materials = st->header.mat_count + 64u;
                mcfg.preload_presets = 1;
                st->mat_lib = sage_material_lib_create(&mcfg, NULL);
                if (st->mat_lib) {
                    (void)sage_material_lib_load_blob(st->mat_lib, raw_mtl, got, &st->loaded_mtl1_count);
                }
            }
            sage_free(NULL, raw_mtl);
        }
    }

    /* Upload bundled HDR IBL + sky dome environment map (san_giuseppe_bridge_4k.hdr -> 512x256 RGBA16F) */
    if (st->header.env_width > 0u && st->header.env_height > 0u &&
        st->header.env_compressed_size > 0u &&
        st->header.env_data_offset + st->header.env_compressed_size <= file_size) {
        uint16_t* env_px = static_cast<uint16_t*>(sage_alloc(NULL, st->header.env_uncompressed_size));
        if (env_px) {
            size_t got = sage_lz4_decompress(file_bytes + st->header.env_data_offset,
                                             st->header.env_compressed_size,
                                             env_px,
                                             st->header.env_uncompressed_size);
            if (got == st->header.env_uncompressed_size) {
                (void)sage_r3d_set_env_map_rgba16f(st->r3d, env_px,
                                                   st->header.env_width, st->header.env_height, 1.15f);
            }
            sage_free(NULL, env_px);
        }
    }

    const SageBistroTextureEntry* tex_entries =
        reinterpret_cast<const SageBistroTextureEntry*>(file_bytes + tex_table_off);
    const SageBistroMeshEntry* mesh_entries =
        reinterpret_cast<const SageBistroMeshEntry*>(file_bytes + mesh_table_off);

    /* Upload all LZ4-compressed RGBA8 PBR textures (BaseColor, ORM, DirectX Normal Maps — full GPU mips) */
    st->texture_count = st->header.texture_count;
    if (st->texture_count > 0u) {
        st->textures = static_cast<SageTexture3D*>(
            sage_calloc(NULL, st->texture_count, sizeof(SageTexture3D)));
        if (!st->textures) {
            sage_free(NULL, file_bytes);
            return SAGE_ERR_NOMEM;
        }
        uint8_t* scratch = NULL;
        size_t scratch_cap = 0u;
        for (uint32_t i = 0u; i < st->texture_count; ++i) {
            const SageBistroTextureEntry& te = tex_entries[i];
            if (te.data_offset + te.compressed_size > file_size || te.uncompressed_size == 0u) continue;
            if (te.uncompressed_size > scratch_cap) {
                uint8_t* next = static_cast<uint8_t*>(sage_realloc(NULL, scratch, te.uncompressed_size));
                if (!next) { sage_free(NULL, scratch); sage_free(NULL, file_bytes); return SAGE_ERR_NOMEM; }
                scratch = next;
                scratch_cap = te.uncompressed_size;
            }
            size_t got = sage_lz4_decompress(file_bytes + te.data_offset,
                                             te.compressed_size,
                                             scratch,
                                             te.uncompressed_size);
            if (got == te.uncompressed_size) {
                (void)sage_r3d_texture_create_rgba8(st->r3d, te.width, te.height, scratch, &st->textures[i]);
            }
        }
        sage_free(NULL, scratch);
    }

    /* Upload all LZ4-compressed material mesh buckets & load pre-baked Jolt BVH collider */
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    uint64_t phys_ns = 0u;

    /* Fast path: mount offline-baked SAGEPHY1 BVH from SAGEPAK2 (zero runtime BVH build) */
    if (phys && world && st->assets && st->phys_pack_file && st->phys_asset_path) {
        uint64_t pt0 = sage_platform_time_ns(st->platform);
        if (sage_asset_mount_pack(st->assets, vfs, st->phys_pack_file) == SAGE_OK) {
            SageAssetHandle h_col = SAGE_ASSET_INVALID_HANDLE;
            SageColliderAssetView col_view = {};
            if (sage_asset_load(st->assets, st->phys_asset_path, SAGE_ASSET_COLLIDER, &h_col) == SAGE_OK &&
                sage_asset_get_collider(st->assets, h_col, &col_view) == SAGE_OK) {
                SageEntity e = sage_ecs_entity_create(world);
                if (e != 0u) {
                    SageTransform tf;
                    sage_transform_identity(&tf);
                    SagePhysicsBody pb = {};
                    pb.shape = SAGE_PHYSICS_SHAPE_MESH;
                    pb.flags = SAGE_PHYSICS_BODY_STATIC;
                    pb.mass_kg = 0.0f;
                    pb.friction = 0.75f;
                    pb.restitution = 0.05f;
                    sage_ecs_transform_set(world, e, &tf);
                    sage_ecs_physics_body_set(world, e, &pb);
                    if (sage_phys_body_add_baked(phys, e, col_view.blob_bytes, col_view.blob_size) == SAGE_OK) {
                        st->phys_prebaked = 1;
                        st->collider_mesh_count = 1u;
                        st->collider_tri_count = col_view.triangle_count;
                    }
                }
                (void)sage_asset_release(st->assets, h_col);
            }
        }
        if (st->phys_prebaked) {
            phys_ns += sage_platform_time_ns(st->platform) - pt0;
        }
    }

    st->mesh_count = st->header.mesh_count;
    if (st->mesh_count > 0u) {
        st->meshes = static_cast<BistroMeshRuntime*>(
            sage_calloc(NULL, st->mesh_count, sizeof(BistroMeshRuntime)));
        if (!st->meshes) {
            sage_free(NULL, file_bytes);
            return SAGE_ERR_NOMEM;
        }
        uint8_t* vb_buf = NULL;
        size_t vb_cap = 0u;
        uint8_t* ib_buf = NULL;
        size_t ib_cap = 0u;
        float* col_xyz = NULL;
        size_t col_xyz_cap = 0u;

        for (uint32_t i = 0u; i < st->mesh_count; ++i) {
            const SageBistroMeshEntry& me = mesh_entries[i];
            if (me.vb_offset + me.vb_compressed_size > file_size ||
                me.ib_offset + me.ib_compressed_size > file_size) continue;
            if (me.vb_uncompressed_size > vb_cap) {
                uint8_t* next = static_cast<uint8_t*>(sage_realloc(NULL, vb_buf, me.vb_uncompressed_size));
                if (!next) { sage_free(NULL, vb_buf); sage_free(NULL, ib_buf); sage_free(NULL, col_xyz); sage_free(NULL, file_bytes); return SAGE_ERR_NOMEM; }
                vb_buf = next;
                vb_cap = me.vb_uncompressed_size;
            }
            if (me.ib_uncompressed_size > ib_cap) {
                uint8_t* next = static_cast<uint8_t*>(sage_realloc(NULL, ib_buf, me.ib_uncompressed_size));
                if (!next) { sage_free(NULL, vb_buf); sage_free(NULL, ib_buf); sage_free(NULL, col_xyz); sage_free(NULL, file_bytes); return SAGE_ERR_NOMEM; }
                ib_buf = next;
                ib_cap = me.ib_uncompressed_size;
            }
            size_t got_vb = sage_lz4_decompress(file_bytes + me.vb_offset, me.vb_compressed_size,
                                                vb_buf, me.vb_uncompressed_size);
            size_t got_ib = sage_lz4_decompress(file_bytes + me.ib_offset, me.ib_compressed_size,
                                                ib_buf, me.ib_uncompressed_size);
            if (got_vb != me.vb_uncompressed_size || got_ib != me.ib_uncompressed_size) continue;

            const SageMeshVertex* verts = reinterpret_cast<const SageMeshVertex*>(vb_buf);
            const uint32_t* indices = reinterpret_cast<const uint32_t*>(ib_buf);

            SageMeshAssetView mv = {};
            mv.vertices = verts;
            mv.vertex_count = me.vertex_count;
            mv.indices = indices;
            mv.index_count = me.index_count;
            std::memcpy(mv.aabb_min, me.aabb_min, sizeof(float) * 3u);
            std::memcpy(mv.aabb_max, me.aabb_max, sizeof(float) * 3u);

            SageMesh3D mh = SAGE_R3D_INVALID_MESH;
            if (sage_r3d_mesh_create_from_view(st->r3d, &mv, &mh) != SAGE_OK) {
                continue;
            }
            BistroMeshRuntime& rt = st->meshes[i];
            rt.mesh = mh;
            rt.mat_handle = st->mat_lib ? sage_material_lib_find(st->mat_lib, me.name)
                                        : SAGE_MATERIAL_INVALID_HANDLE;
            const SageMaterialDesc* mdesc = (st->mat_lib && rt.mat_handle != SAGE_MATERIAL_INVALID_HANDLE)
                                                ? sage_material_lib_get(st->mat_lib, rt.mat_handle)
                                                : NULL;
            if (mdesc) {
                rt.mat = sage_r3d_material_from_desc(mdesc);
            } else {
                rt.mat = sage_r3d_material_default();
                std::memcpy(rt.mat.base_color, me.base_color, sizeof(float) * 4u);
                rt.mat.metallic = me.metallic;
                rt.mat.roughness = me.roughness;
                rt.mat.emissive = me.emissive;
                rt.mat.ao = me.ao;
                rt.mat.alpha_cutoff = me.alpha_cutoff;
            }
            rt.mat.albedo_tex = SAGE_R3D_INVALID_TEXTURE;
            rt.mat.orm_tex = SAGE_R3D_INVALID_TEXTURE;
            rt.mat.normal_tex = SAGE_R3D_INVALID_TEXTURE;
            if (me.albedo_tex_index >= 0 && (uint32_t)me.albedo_tex_index < st->texture_count) {
                rt.mat.albedo_tex = st->textures[me.albedo_tex_index];
            }
            if (me.orm_tex_index >= 0 && (uint32_t)me.orm_tex_index < st->texture_count) {
                rt.mat.orm_tex = st->textures[me.orm_tex_index];
            }
            if (me.normal_tex_index >= 0 && (uint32_t)me.normal_tex_index < st->texture_count) {
                rt.mat.normal_tex = st->textures[me.normal_tex_index];
            }
            rt.cast_shadow = me.cast_shadow;
            if (mdesc) {
                rt.is_glass = (sage_material_classify_bucket(mdesc) == SAGE_MAT_BUCKET_TRANSMISSIVE) ? 1 : 0;
            } else {
                rt.is_glass = (is_clear_glass_mesh(me.name) && me.emissive < 0.05f && me.alpha_cutoff <= 0.01f) ? 1 : 0;
            }
            if (rt.is_glass) {
                /* Route glass/bottles to the back-to-front sorted translucent pass after opaque+sky */
                rt.mat.base_color[3] = 0.36f;
                if (rt.mat.roughness > 0.14f) rt.mat.roughness = 0.10f;
            }
            rt.tri_count = me.index_count / 3u;
            if (st->decals && !rt.is_glass && rt.mat.alpha_cutoff <= 0.01f) {
                bistro_sample_decals(st, verts, indices, me.index_count);
            }

            /* Fallback only if offline-baked SAGEPAK2 collider pack is absent */
            if (phys && world && !st->phys_prebaked && !st->bench_mode &&
                me.aabb_min[1] < 5.5f && me.index_count >= 3u &&
                !is_non_solid_collider_mesh(me.name) &&
                st->collider_mesh_count < 160u) {
                uint64_t pt0 = sage_platform_time_ns(st->platform);
                size_t needed_floats = (size_t)me.vertex_count * 3u;
                if (needed_floats > col_xyz_cap) {
                    float* next = static_cast<float*>(sage_realloc(NULL, col_xyz, needed_floats * sizeof(float)));
                    if (next) { col_xyz = next; col_xyz_cap = needed_floats; }
                }
                if (col_xyz && needed_floats <= col_xyz_cap) {
                    for (uint32_t v = 0u; v < me.vertex_count; ++v) {
                        col_xyz[v * 3u + 0u] = verts[v].position[0];
                        col_xyz[v * 3u + 1u] = verts[v].position[1];
                        col_xyz[v * 3u + 2u] = verts[v].position[2];
                    }
                    SageEntity e = sage_ecs_entity_create(world);
                    if (e != 0u) {
                        SageTransform tf;
                        sage_transform_identity(&tf);
                        SagePhysicsBody pb = {};
                        pb.shape = SAGE_PHYSICS_SHAPE_MESH;
                        pb.flags = SAGE_PHYSICS_BODY_STATIC;
                        pb.mass_kg = 0.0f;
                        pb.friction = 0.75f;
                        pb.restitution = 0.05f;
                        sage_ecs_transform_set(world, e, &tf);
                        sage_ecs_physics_body_set(world, e, &pb);
                        if (sage_phys_body_add_triangle_mesh(phys, e, col_xyz, me.vertex_count,
                                                             indices, me.index_count) == SAGE_OK) {
                            st->collider_mesh_count++;
                            st->collider_tri_count += me.index_count / 3u;
                        }
                    }
                }
                phys_ns += sage_platform_time_ns(st->platform) - pt0;
            }
        }
        sage_free(NULL, col_xyz);
        sage_free(NULL, vb_buf);
        sage_free(NULL, ib_buf);
    }

    sage_free(NULL, file_bytes);
    uint64_t t1 = sage_platform_time_ns(st->platform);
    st->load_ms = (double)(t1 - t0) * 1e-6;
    st->phys_ms = (double)phys_ns * 1e-6;
    if (st->phys_prebaked) {
        std::printf("Loaded %s in %.1f ms (%u meshes, %u PBR+normal textures, %u tris, %u streetlamps, pre-baked Jolt BVH %u tris in %.1f ms)\n",
                    st->scene_file, st->load_ms, st->mesh_count, st->texture_count,
                    st->header.total_triangles, st->header.light_count,
                    st->collider_tri_count, st->phys_ms);
    } else {
        std::printf("Loaded %s in %.1f ms (%u meshes, %u PBR+normal textures, %u tris, %u streetlamps, runtime Jolt colliders: %u meshes in %.1f ms)\n",
                    st->scene_file, st->load_ms, st->mesh_count, st->texture_count,
                    st->header.total_triangles, st->header.light_count,
                    st->collider_mesh_count, st->phys_ms);
    }
    return SAGE_OK;
}

static void submit_bistro_scene(BistroState* st, SageApp* app) {
    SageCamera3D cam = sage_r3d_camera_default();
    if (st->cinematic_tour) {
        eval_cinematic_camera(st, st->tour_time, &cam);
    } else {
        float cp = std::cos(st->cam_pitch);
        float sp = std::sin(st->cam_pitch);
        float fx = std::sin(st->cam_yaw) * cp;
        float fy = sp;
        float fz = std::cos(st->cam_yaw) * cp;
        cam.position[0] = st->cam_pos[0];
        cam.position[1] = st->cam_pos[1];
        cam.position[2] = st->cam_pos[2];
        cam.target[0] = st->cam_pos[0] + fx * 12.0f;
        cam.target[1] = st->cam_pos[1] + fy * 12.0f;
        cam.target[2] = st->cam_pos[2] + fz * 12.0f;
        cam.up[0] = 0.0f; cam.up[1] = 1.0f; cam.up[2] = 0.0f;
        cam.fov_y_degrees = st->cam_fov;
        cam.near_plane = 0.15f;
        cam.far_plane = 280.0f;
    }

    /* M23: the cinematic tour can run a physical lens. Focus is left on auto,
     * so the pull between tour targets is the shot's rack focus. */
    if (st->cinematic_tour && st->cine_fstop > 0.0f) {
        cam.f_stop = st->cine_fstop;
        cam.focal_length_mm = st->cine_focal_mm;
        cam.sensor_height_mm = 24.0f;
        cam.shutter_angle_deg = 180.0f;
        cam.focus_distance_m = 0.0f;
    }

    SageSunLight3D sun;
    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 42.0f;
    sun.shadow_bias = 0.0022f;
    sun.cast_shadows = st->shadows_enabled ? 1 : 0;

    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = st->tonemap;
    post.exposure = (st->time_mode == 2) ? 1.50f : ((st->weather_mode >= 1) ? 1.24f : 1.12f);
    post.bloom_threshold = 1.15f;
    post.bloom_strength = (st->time_mode == 2) ? 0.36f : 0.22f;
    /* M23 lens & framing, folded into the combined post pass. */
    post.letterbox_aspect = st->letterbox_aspect;
    post.film_grain = st->film_grain;
    post.chromatic_aberration = st->chromatic_aberration;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    /* Add Parisian streetlamp & bistro terrace warm point lights (brighter at golden hour, night & storm!) */
    if (st->lights_enabled) {
        float lamp_boost = (st->time_mode == 2) ? 2.5f : ((st->time_mode == 1 || st->weather_mode >= 1) ? 1.6f : 0.85f);
        for (uint32_t i = 0u; i < st->header.light_count && i < SAGE_R3D_MAX_POINT_LIGHTS; ++i) {
            SagePointLight3D pl;
            std::memcpy(pl.position, st->header.lights[i].position, sizeof(float) * 3u);
            pl.radius = st->header.lights[i].radius;
            std::memcpy(pl.color, st->header.lights[i].color, sizeof(float) * 3u);
            pl.intensity = st->header.lights[i].intensity * lamp_boost;
            (void)sage_r3d_add_point_light(st->r3d, &pl);
        }
    }

    SageTransform id;
    sage_transform_identity(&id);
    float emis_boost = (st->time_mode == 2) ? 2.3f : ((st->time_mode == 1 || st->weather_mode >= 1) ? 1.5f : 0.90f);
    for (uint32_t i = 0u; i < st->mesh_count; ++i) {
        const BistroMeshRuntime& rt = st->meshes[i];
        if (rt.mesh == SAGE_R3D_INVALID_MESH) continue;
        if (rt.is_glass && !st->glass_enabled) continue;
        SageMaterial3D m = rt.mat;
        m.emissive *= emis_boost;
        (void)sage_r3d_submit_mesh(st->r3d, rt.mesh, &id, &m,
                                   (st->shadows_enabled && rt.cast_shadow) ? 1 : 0);
    }

    /* M25 --decals=N: clustered projected decals, evaluated inside the PBR pass */
    for (uint32_t i = 0u; i < st->decal_count; ++i) {
        (void)sage_r3d_submit_decal(st->r3d, &st->decals[i]);
    }

    /* Submit falling rain streaks & cobblestone splashes from sage_vfx */
    if (st->vfx && st->m_unit_box != SAGE_R3D_INVALID_MESH && st->weather_mode >= 1) {
        sage_vfx_submit_render3d(st->vfx, sage_app_world(app), st->r3d, st->m_unit_box);
    }
}

extern "C" SageResult bistro_ui_overlay(SageGpuDevice* gpu, SageGpuRenderPass pass,
                                        int32_t w, int32_t h, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    if (!st || !st->ui || !st->show_hud) return SAGE_OK;
    if (!st->ui_gpu_inited &&
        sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK) {
        st->ui_gpu_inited = 1;
    }
    if (st->ui_gpu_inited) return sage_ui_render_gpu(st->ui, gpu, w, h);
    return SAGE_OK;
}

/* M23 offline shot export: deterministic fixed-rate frames with optional
 * N-subframe accumulation (reference motion blur / DoF). PPM output, no
 * encoder dependency. */
static int bistro_write_ppm(const char* path, const uint8_t* rgba, int32_t w, int32_t h) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return 0;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int32_t i = 0; i < w * h; ++i) {
        std::fputc(rgba[(size_t)i * 4u + 0u], f);
        std::fputc(rgba[(size_t)i * 4u + 1u], f);
        std::fputc(rgba[(size_t)i * 4u + 2u], f);
    }
    std::fclose(f);
    return 1;
}

static void bistro_export_frame(BistroState* st, SageApp* app) {
    int acc = st->export_accum > 0 ? st->export_accum : 1;
    float fps = st->export_fps > 1.0f ? st->export_fps : 24.0f;
    float frame_dt = 1.0f / fps;
    float t0 = (float)st->export_done * frame_dt;
    int32_t w = st->export_w, h = st->export_h;
    size_t px = (size_t)w * (size_t)h * 4u;
    if (w <= 0 || h <= 0) return;
    if (!st->export_acc) st->export_acc = (float*)sage_calloc(NULL, px * sizeof(float), 1u);
    if (!st->export_px) st->export_px = (uint8_t*)sage_calloc(NULL, px, 1u);
    if (!st->export_acc || !st->export_px) return;
    std::memset(st->export_acc, 0, px * sizeof(float));
    /* Deterministic shot clock: a fresh history and a fixed temporal seed per
     * output frame, so reruns are bit-identical regardless of startup frames. */
    if (st->export_done == 0) sage_r3d_reset_temporal_history(st->r3d);
    sage_r3d_set_frame_seed(st->r3d, st->export_done);
    for (int s = 0; s < acc; ++s) {
        /* 180-degree shutter: subframes span half an output frame. */
        float u = (acc > 1) ? (((float)s + 0.5f) / (float)acc - 0.5f) : 0.0f;
        st->tour_time = t0 + u * 0.5f * frame_dt;
        submit_bistro_scene(st, app);
        if (sage_r3d_render(st->r3d) != SAGE_OK) {
            std::fprintf(stderr, "export: render failed at frame %d subframe %d\n", st->export_done, s);
            return;
        }
        if (sage_r3d_readback_rgba8(st->r3d, st->export_px, w * 4) != SAGE_OK) {
            std::fprintf(stderr, "export: readback failed\n");
            return;
        }
        {   /* M25 benchmarks: exported frames are rendered and read back one by one,
             * so they feed the same GPU-time accounting as the HUD path and
             * --export-shot runs print a full benchmark report. */
            SageRender3DStats xs;
            sage_r3d_get_stats(st->r3d, &xs);
            st->sum_gpu_ms += xs.gpu_time_ms;
            st->frames_rendered++;
        }
        for (size_t i = 0; i < px; ++i) {
            st->export_acc[i] += (float)st->export_px[i] / (float)acc;
        }
    }
    for (size_t i = 0; i < px; ++i) {
        float v = st->export_acc[i] + 0.5f;
        if (v < 0.0f) v = 0.0f;
        if (v > 255.0f) v = 255.0f;
        st->export_px[i] = (uint8_t)v;
    }
    {
        char path[1024];
        std::snprintf(path, sizeof(path), "%s/frame_%04d.ppm",
                      st->export_dir ? st->export_dir : ".", st->export_done);
        if (!bistro_write_ppm(path, st->export_px, w, h)) {
            std::fprintf(stderr, "export: cannot write %s\n", path);
        } else {
            std::printf("[export] frame %d/%d -> %s (%dx%d, %d subframes)\n",
                        st->export_done + 1, st->export_frames, path, w, h, acc);
        }
    }
}

extern "C" SageResult bistro_gpu_render(SageApp* app, SageGpuDevice*, int32_t w, int32_t h, float, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    if (st->export_active) {
        if (st->export_done < st->export_frames) {
            bistro_export_frame(st, app);
            st->export_done++;
        }
        if (st->export_done >= st->export_frames) sage_app_request_quit(app);
        return SAGE_OK;
    }
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_bistro_scene(st, app);
    SageResult r = sage_r3d_render(st->r3d);
    if (r != SAGE_OK && st->frames_rendered == 0u) {
        SageRender3DStats fs;
        sage_r3d_get_stats(st->r3d, &fs);
        std::fprintf(stderr, "sage_r3d_render failed (%d); VRAM %.1f / %.1f MiB\n", (int)r,
                     fs.vram_used_bytes / 1048576.0, fs.vram_budget_bytes / 1048576.0);
    }
    if (r == SAGE_OK) {
        SageRender3DStats stats;
        sage_r3d_get_stats(st->r3d, &stats);
        st->sum_gpu_ms += stats.gpu_time_ms;
        st->sum_tris_drawn += (double)stats.triangles_drawn;
        st->sum_decals_visible += (double)stats.decals_visible;
        st->sum_decal_entries += (double)stats.decal_cluster_entries;
        st->sum_draw_calls += (double)stats.draw_calls;
        st->frames_rendered++;
    }
    return r;
}

extern "C" void bistro_ink_blit(float out_rgba[4], float fx, float fy,
                                float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const BistroState* st = static_cast<const BistroState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.45f; out_rgba[1] = 0.60f; out_rgba[2] = 0.78f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((fx / (rx > 0.0f ? rx : 1.0f)) * (float)st->ink_w);
    int sy = (int)((1.0f - (fy / (ry > 0.0f ? ry : 1.0f))) * (float)st->ink_h);
    if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
    if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
    const uint8_t* px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
    out_rgba[0] = px[0] * (1.0f / 255.0f); out_rgba[1] = px[1] * (1.0f / 255.0f);
    out_rgba[2] = px[2] * (1.0f / 255.0f); out_rgba[3] = 1.0f;
}

extern "C" void bistro_frame(SageApp* app, float dt, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    const SageInput* in = sage_app_input(app);
    SagePhysicsWorld* phys = sage_app_physics(app);

    if (dt > 0.0f) {
        float ms = dt * 1000.0f;
        st->sum_frame_ms += (double)ms;
        if (st->sample_count < kMaxFrameSamples) {
            st->frame_ms_samples[st->sample_count++] = ms;
        }
        st->hud_accum_s += (double)dt;
        bistro_quality_frame(st, ms, dt);
    }

    if (st->cinematic_tour) {
        st->tour_time += dt;
    }

    if (in && !st->bench_mode) {
        float look_spd = 1.65f * dt;
        int manual_input = 0;
        if (sage_input_key_down(in, SAGE_KEY_LEFT))  { st->cam_yaw += look_spd; manual_input = 1; }
        if (sage_input_key_down(in, SAGE_KEY_RIGHT)) { st->cam_yaw -= look_spd; manual_input = 1; }
        if (sage_input_key_down(in, SAGE_KEY_UP))    { st->cam_pitch += look_spd; manual_input = 1; }
        if (sage_input_key_down(in, SAGE_KEY_DOWN))  { st->cam_pitch -= look_spd; manual_input = 1; }
        if (st->cam_pitch > 1.35f) st->cam_pitch = 1.35f;
        if (st->cam_pitch < -1.35f) st->cam_pitch = -1.35f;

        float cp = std::cos(st->cam_pitch);
        float sp = std::sin(st->cam_pitch);
        float fx = std::sin(st->cam_yaw) * cp;
        float fy = sp;
        float fz = std::cos(st->cam_yaw) * cp;
        float hfx = std::sin(st->cam_yaw);
        float hfz = std::cos(st->cam_yaw);
        float rx = std::cos(st->cam_yaw);
        float rz = -std::sin(st->cam_yaw);
        int sprint = (sage_input_key_down(in, SAGE_KEY_LSHIFT) || sage_input_key_down(in, SAGE_KEY_RSHIFT)) ? 1 : 0;

        float move_f = 0.0f, move_s = 0.0f;
        if (sage_input_key_down(in, SAGE_KEY_W)) { move_f += 1.0f; manual_input = 1; }
        if (sage_input_key_down(in, SAGE_KEY_S)) { move_f -= 1.0f; manual_input = 1; }
        if (sage_input_key_down(in, SAGE_KEY_A)) { move_s += 1.0f; manual_input = 1; }
        if (sage_input_key_down(in, SAGE_KEY_D)) { move_s -= 1.0f; manual_input = 1; }
        if (manual_input) st->cinematic_tour = 0;

        if (st->walk_mode && st->character && phys && !st->cinematic_tour) {
            float walk_spd = sprint ? 9.5f : 4.2f;
            float wx = hfx * move_f + rx * move_s;
            float wz = hfz * move_f + rz * move_s;
            float len = std::sqrt(wx * wx + wz * wz);
            float wish_xz[2] = { 0.0f, 0.0f };
            if (len > 1e-4f) {
                wish_xz[0] = (wx / len) * walk_spd;
                wish_xz[1] = (wz / len) * walk_spd;
            }
            int jump = sage_input_key_down(in, SAGE_KEY_SPACE) ? 1 : 0;
            sage_char_update(st->character, phys, wish_xz, jump, dt < 0.05f ? dt : 0.05f);
            const SageCharacterState* cs = sage_char_state(st->character);
            if (cs) {
                st->cam_pos[0] = cs->position_m[0];
                st->cam_pos[1] = cs->position_m[1] + kEyeHeightAboveCenter;
                st->cam_pos[2] = cs->position_m[2];
                /* Safety respawn on street if ever clipped below basement */
                if (st->cam_pos[1] < -2.5f) apply_camera_preset(st, 0);
            }
        } else if (!st->cinematic_tour) {
            float fly_spd = sprint ? 22.0f : 7.5f;
            float step = fly_spd * dt;
            st->cam_pos[0] += (fx * move_f + rx * move_s) * step;
            st->cam_pos[1] += (fy * move_f) * step;
            st->cam_pos[2] += (fz * move_f + rz * move_s) * step;
            if (sage_input_key_down(in, SAGE_KEY_E)) { st->cam_pos[1] += step; }
            if (sage_input_key_down(in, SAGE_KEY_Q)) { st->cam_pos[1] -= step; }
        }

        const SageKey pkeys[4] = { SAGE_KEY_1, SAGE_KEY_2, SAGE_KEY_3, SAGE_KEY_4 };
        for (int i = 0; i < 4; ++i) {
            int down = sage_input_key_down(in, pkeys[i]);
            if (down && !st->prev_keys[i]) {
                st->cinematic_tour = 0;
                apply_camera_preset(st, i);
            }
            st->prev_keys[i] = down;
        }
        int kc = sage_input_key_down(in, SAGE_KEY_C);
        if (kc && !st->prev_keys[4]) st->cinematic_tour = !st->cinematic_tour;
        st->prev_keys[4] = kc;

        int kn = sage_input_key_down(in, SAGE_KEY_N);
        if (kn && !st->prev_keys[5]) {
            st->time_mode = (st->time_mode + 1) & 3;
            apply_time_of_day(st);
        }
        st->prev_keys[5] = kn;

        int kr = sage_input_key_down(in, SAGE_KEY_R);
        if (kr && !st->prev_keys[6]) {
            st->weather_mode = (st->weather_mode + 1) % 3;
            apply_weather_mode(st);
        }
        st->prev_keys[6] = kr;

        int kh = sage_input_key_down(in, SAGE_KEY_H);
        if (kh && !st->prev_keys[7]) st->shadows_enabled = !st->shadows_enabled;
        st->prev_keys[7] = kh;

        int kt = sage_input_key_down(in, SAGE_KEY_T);
        if (kt && !st->prev_keys[8]) {
            st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        }
        st->prev_keys[8] = kt;

        int kf1 = sage_input_key_down(in, SAGE_KEY_F1);
        if (kf1 && !st->prev_keys[9]) st->show_hud = !st->show_hud;
        st->prev_keys[9] = kf1;

        int kf = sage_input_key_down(in, SAGE_KEY_F);
        if (kf && !st->prev_keys[10]) {
            if (st->character) {
                st->walk_mode = !st->walk_mode;
                if (st->walk_mode) sync_character_to_camera(st);
            }
        }
        st->prev_keys[10] = kf;
    }

    /* The offline exporter runs on a fixed shot clock: freeze the sky so reruns
     * are bit-identical. Interactive and bench modes advance weather normally. */
    sage_sky_update(st->sky, st->export_active ? 0.0f : dt);

    /* Step realistic falling rain streaks + cobblestone splashes around viewer when raining */
    if (st->vfx && st->weather_mode >= 1) {
        SageCamera3D cur_cam = {};
        if (st->cinematic_tour) {
            eval_cinematic_camera(st, st->tour_time, &cur_cam);
        } else {
            std::memcpy(cur_cam.position, st->cam_pos, sizeof(float) * 3u);
        }
        sage_vfx_update(st->vfx, cur_cam.position, st->sky, dt);
        /* Spawn fine splash mist puffs hitting the wet cobblestone street around camera */
        int splashes = (st->weather_mode == 2) ? 6 : 3;
        for (int s = 0; s < splashes; ++s) {
            float ox = (next_rand01(&st->rng_state) - 0.5f) * 18.0f;
            float oz = (next_rand01(&st->rng_state) - 0.5f) * 18.0f;
            float sp[3] = { cur_cam.position[0] + ox, 0.22f, cur_cam.position[2] + oz };
            float sv[3] = { (next_rand01(&st->rng_state) - 0.5f) * 0.6f, 0.9f + next_rand01(&st->rng_state) * 0.7f, (next_rand01(&st->rng_state) - 0.5f) * 0.6f };
            float sc[4] = { 0.72f, 0.80f, 0.88f, 0.55f };
            sage_vfx_spawn_particle(st->vfx, SAGE_PARTICLE_SPLASH, sp, sv, sc, 0.045f, 0.22f);
        }
    }

    /* Refresh benchmark HUD 4 times per second */
    int32_t vw = 1280, vh = 720;
    float scale = 1.0f;
    sage_platform_output_size(st->platform, &vw, &vh, &scale);
    if (!sage_app_gpu(app)) { vw = st->ink_w; vh = st->ink_h; }

    if (st->hud_accum_s >= 0.25 || st->frames_rendered < 2u) {
        st->hud_accum_s = 0.0;
        SageRender3DStats stats;
        sage_r3d_get_stats(st->r3d, &stats);
        double avg_ms = st->sample_count > 0u ? (st->sum_frame_ms / (double)st->sample_count) : (dt * 1000.0);
        st->hud_frame_ms = avg_ms;
        st->hud_fps = avg_ms > 0.01 ? (1000.0 / avg_ms) : 0.0;
        uint32_t tail = st->sample_count > 120u ? 120u : st->sample_count;
        st->hud_p99_ms = tail > 0u
                             ? (double)compute_percentile_ms(st->frame_ms_samples + (st->sample_count - tail), tail, 0.99f)
                             : avg_ms;

        char line[128];
        std::snprintf(line, sizeof(line), "FPS %.1f  |  FRAME %.2f MS (P99 %.2f)  |  GPU %.2f MS",
                      st->hud_fps, st->hud_frame_ms, st->hud_p99_ms, stats.gpu_time_ms);
        sage_ui_set_text(st->ui, st->ui_perf, line);

        double mtris_drawn = (double)stats.triangles_drawn / 1e6;
        double mtris_total = (double)st->header.total_triangles / 1e6;
        double vram_mb = (double)stats.vram_used_bytes / (1024.0 * 1024.0);
        double budg_mb = (double)stats.vram_budget_bytes / (1024.0 * 1024.0);
        std::snprintf(line, sizeof(line), "TRIS %.2fM (SCENE %.2fM) | DRAWS %u | VRAM %.0f/%.0f MB",
                      mtris_drawn, mtris_total, stats.draw_calls, vram_mb, budg_mb);
        sage_ui_set_text(st->ui, st->ui_geo, line);

        const char* mode_str = st->cinematic_tour ? "TOUR" : (st->walk_mode ? "WALK:JOLT" : "FLY");
        std::snprintf(line, sizeof(line), "%s | %s | %s | %s | SHD:%s",
                      mode_str, time_mode_name(st->time_mode),
                      weather_mode_name(st->weather_mode),
                      st->tonemap == SAGE_TONEMAP_ACES ? "ACES" : "AGX",
                      st->shadows_enabled ? "2CSM" : "OFF");
        sage_ui_set_text(st->ui, st->ui_scene, line);
    }

    sage_ui_set_rect(st->ui, st->ui_hint, { 16.0f, (float)vh - 28.0f, (float)vw - 32.0f, 20.0f });
    sage_ui_update(st->ui, in, vw, vh, dt);

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_bistro_scene(st, app);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            if (st->show_hud) {
                sage_ui_rasterize_rgba8(st->ui, st->ink_readback, st->ink_w, st->ink_h, st->ink_w * 4);
            }
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult bistro_init(SageApp* app, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    SageGpuDevice* gpu = sage_app_gpu(app);
    st->platform = sage_app_platform(app);
    st->show_hud = st->export_active ? 0 : 1;
    st->tonemap = SAGE_TONEMAP_ACES;
    st->cinematic_tour = st->bench_mode ? 1 : 0;
    st->rng_state = 0x5A6EB157u;

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    /* M24: optional SAGEPRB1 probe brick for the Bistro interior. */
    if (st->probe_pack_file && !st->probe_gi_off) {
        if (sage_asset_mount_pack(st->assets, vfs, st->probe_pack_file) == SAGE_OK) {
            SageAssetHandle h_probe = 0;
            SageProbeAssetView view;
            if (sage_asset_load(st->assets, st->probe_asset_path, SAGE_ASSET_PROBE, &h_probe) == SAGE_OK &&
                sage_asset_get_probe(st->assets, h_probe, &view) == SAGE_OK &&
                sage_probe_volume_from_asset(&view, NULL, &st->probe_volume) == SAGE_OK) {
                std::printf("Probe GI: %s (%u probes, %u valid)\n", st->probe_pack_file,
                            st->probe_volume->header.probe_count, st->probe_volume->header.valid_count);
            } else {
                std::printf("Probe GI: %s has no %s asset\n", st->probe_pack_file, st->probe_asset_path);
            }
        } else {
            std::printf("Probe GI: pack %s not found (ignored)\n", st->probe_pack_file);
        }
    }

    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = st->initial_hour > 0.0f ? st->initial_hour : 14.50f;
    scfg.initial_preset = SAGE_WEATHER_PARTLY_CLOUDY;
    scfg.time_scale_hours_per_sec = 0.0f;
    st->sky = sage_sky_create(&scfg, NULL);

    static const char* kNames[14] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag",
        "shaders/sky_vol.vert",    "shaders/sky_vol.frag",
        "shaders/sky_comp.vert",   "shaders/sky_comp.frag",
        "shaders/r3d_depth.vert",  "shaders/r3d_pbr_cutout.frag"
    };
    SageRender3DShaders sh = {};
    SageShaderAssetView* dst[14] = {
        &sh.shadow_vs,  &sh.shadow_fs,  &sh.pbr_vs,      &sh.pbr_fs,
        &sh.debug_vs,   &sh.debug_fs,   &sh.post_vs,     &sh.post_fs,
        &sh.sky_vol_vs, &sh.sky_vol_fs, &sh.sky_comp_vs, &sh.sky_comp_fs,
        &sh.depth_vs,   &sh.pbr_cutout_fs
    };
    for (int i = 0; i < 14; ++i) {
        SageAssetHandle h = 0u;
        if (sage_asset_load(st->assets, kNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) {
            return SAGE_ERR_NOT_FOUND;
        }
    }
    /* M22 temporal shaders are optional: without them profiles render single-frame. */
    {
        static const char* kTaaNames[6] = {"shaders/r3d_blur.vert", "shaders/r3d_taa.frag",
                                           "shaders/r3d_velocity.vert", "shaders/r3d_velocity.frag",
                                           "shaders/r3d_dof.frag", "shaders/r3d_mblur.frag"};
        SageShaderAssetView* tdst[6] = {&sh.blur_vs, &sh.taa_fs, &sh.velocity_vs, &sh.velocity_fs,
                                        &sh.dof_fs, &sh.mblur_fs};
        for (int i = 0; i < 6; ++i) {
            SageAssetHandle h = 0u;
            if (sage_asset_load(st->assets, kTaaNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
                sage_asset_get_shader(st->assets, h, tdst[i]) != SAGE_OK) {
                *tdst[i] = SageShaderAssetView{};
            }
        }
    }
    SageAssetHandle hui_vs = 0u, hui_fs = 0u;
    if (sage_asset_load(st->assets, "shaders/ui.vert", SAGE_ASSET_SHADER, &hui_vs) != SAGE_OK ||
        sage_asset_get_shader(st->assets, hui_vs, &st->sh_ui_vs) != SAGE_OK ||
        sage_asset_load(st->assets, "shaders/ui.frag", SAGE_ASSET_SHADER, &hui_fs) != SAGE_OK ||
        sage_asset_get_shader(st->assets, hui_fs, &st->sh_ui_fs) != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.shadow_map_size = 2048;
    rcfg.enable_shadows = 1;
    rcfg.enable_hdr_post = 1;
    rcfg.enable_ssao = 0; /* TBDR-clean: keep HDR depth strictly TRANSIENT / STORE_OP_DONT_CARE */
    rcfg.enable_depth_prepass = st->prepass_enabled;

    if (gpu) {
        int32_t w = 1280, h = 720;
        float sc = 1.0f;
        sage_platform_output_size(st->platform, &w, &h, &sc);
        rcfg.width = w > 0 ? w : 1280;
        rcfg.height = h > 0 ? h : 720;
        rcfg.use_swapchain = st->export_active ? 0 : 1;
        st->r3d = sage_r3d_create(gpu, &rcfg, &sh, NULL);
        if (!st->r3d) return SAGE_ERR_RENDER;
        st->export_w = rcfg.width;
        st->export_h = rcfg.height;
        if (st->probe_volume) {
            if (st->quality_preset < 0) {
                SageR3dQualityProfile pq;
                sage_r3d_get_quality_profile(st->r3d, &pq);
                pq.probe_gi = (uint32_t)SAGE_R3D_PROBE_GI_STATIC;
                (void)sage_r3d_set_quality_profile(st->r3d, &pq);
            }
            if (sage_r3d_set_probe_volume(st->r3d, st->probe_volume) != SAGE_OK) {
                std::printf("Probe GI: renderer upload failed\n");
            }
        }
        sage_r3d_set_sky(st->r3d, st->sky);
        sage_r3d_set_overlay_callback(st->r3d, bistro_ui_overlay, st);
        sage_app_set_gpu_render(app, bistro_gpu_render, st);
    } else {
        st->ink_w = 640;
        st->ink_h = 360;
        SageGpuDeviceConfig ig = sage_gpu_device_config_default();
        ig.preferred_backend = SAGE_GPU_BACKEND_INK;
        ig.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        ig.surface_width = st->ink_w;
        ig.surface_height = st->ink_h;
        ig.memory_budget_bytes = 1024ull * 1024ull * 1024ull;
        ig.job_pool = sage_app_jobs(app);
        st->ink_gpu = sage_gpu_device_create(&ig);
        st->ink_readback = static_cast<uint8_t*>(sage_calloc(NULL, (size_t)st->ink_w * st->ink_h * 4u, 1u));
        rcfg.width = st->ink_w;
        rcfg.height = st->ink_h;
        rcfg.use_swapchain = 0;
        st->r3d = sage_r3d_create(st->ink_gpu, &rcfg, NULL, NULL);
        if (!st->r3d) return SAGE_ERR_RENDER;
        sage_r3d_set_sky(st->r3d, st->sky);
        sage_renderer_set_shader(sage_app_renderer(app), bistro_ink_blit, st);
    }

    (void)sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_unit_box);

    /* Rain streak & splash VFX world (water basin disabled in Paris street) */
    SageWaterConfig wcfg = sage_water_config_default();
    wcfg.enabled = 0;
    st->vfx = sage_vfx_create(&wcfg, NULL);
    if (st->vfx && gpu) (void)sage_vfx_create_decal_images(st->vfx, st->r3d);
    if (st->decal_target > 0u) {
        if (st->decal_target > SAGE_R3D_MAX_DECALS) st->decal_target = SAGE_R3D_MAX_DECALS;
        st->decals = static_cast<SageR3dDecal*>(sage_calloc(NULL, st->decal_target, sizeof(SageR3dDecal)));
        if (gpu) bistro_create_decal_images(st);
    }

    /* Load baked SAGEBST1 v2 Bistro geometry, BC5 normal maps, HDR IBL & Jolt colliders */
    SageResult lr = load_bistro_scene(st, app, vfs);
    if (lr != SAGE_OK) return lr;

    bistro_apply_quality(st);
    apply_camera_preset(st, 0);
    if (st->decal_target > 0u) {
        std::printf("Decals: %u placed on surfaces near the %u camera presets (%u candidates)\n",
                    st->decal_count, st->header.camera_count, st->decal_seen);
    }

    /* Create Jolt grounded character controller for Walk Mode (toggled with F) */
    if (sage_app_physics(app) && st->collider_mesh_count > 0u) {
        SageCharacterConfig ccfg = sage_char_config_default();
        ccfg.radius_m = 0.32f;
        ccfg.half_height_m = 0.55f;
        ccfg.step_height_m = 0.42f;
        ccfg.jump_speed_mps = 6.2f;
        float start_pos[3] = { st->cam_pos[0], st->cam_pos[1] - kEyeHeightAboveCenter, st->cam_pos[2] };
        st->character = sage_char_create(&ccfg, start_pos);
        st->walk_mode = st->bench_mode ? 0 : 1;
    }

    /* Build single-draw-call GPU benchmark HUD */
    st->ui = sage_ui_create(NULL);
    const float bg[4]     = { 0.04f, 0.05f, 0.09f, 0.80f };
    const float border[4] = { 0.94f, 0.72f, 0.28f, 0.90f };
    const float gold[4]   = { 0.98f, 0.82f, 0.36f, 1.00f };
    const float white[4]  = { 0.95f, 0.97f, 1.00f, 1.00f };
    const float cyan[4]   = { 0.56f, 0.88f, 0.98f, 1.00f };
    const float dim[4]    = { 0.80f, 0.84f, 0.90f, 0.90f };

    SageGpuInfo gi = {};
    if (gpu) sage_gpu_device_info(gpu, &gi);
    char title_str[128];
    std::snprintf(title_str, sizeof(title_str), "SAGE BISTRO v5.2 PBR+IBL  [%s]",
                  gpu ? gi.device_name : "INK CPU");

    st->ui_panel = sage_ui_add_panel(st->ui, { 14.0f, 14.0f, 595.0f, 96.0f }, bg, border);
    st->ui_title = sage_ui_add_label(st->ui, 26.0f, 24.0f, 1.20f, title_str, gold);
    st->ui_perf  = sage_ui_add_label(st->ui, 26.0f, 46.0f, 1.05f, "WARMING UP...", white);
    st->ui_geo   = sage_ui_add_label(st->ui, 26.0f, 66.0f, 1.00f, "", cyan);
    st->ui_scene = sage_ui_add_label(st->ui, 26.0f, 86.0f, 1.00f, "", dim);
    st->ui_hint  = sage_ui_add_label(st->ui, 16.0f, 692.0f, 0.90f,
                                     "WASD:MOVE  SPACE:JUMP  F:WALK/FLY  ARROWS:LOOK  1-4:CAM  C:TOUR  N:TIME  R:RAIN/STORM  H:SHD  T:TONEMAP  F1:HUD",
                                     dim);
    return SAGE_OK;
}

extern "C" void bistro_shutdown(SageApp* app, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    SageGpuDevice* gpu = sage_app_gpu(app);
    SageGpuInfo gi = {};
    if (gpu) sage_gpu_device_info(gpu, &gi);
    SageRender3DStats last_stats = {};
    if (st->r3d) sage_r3d_get_stats(st->r3d, &last_stats);

    if (st->frames_rendered > 0u) {
        double frames = (double)st->frames_rendered;
        double avg_ms = st->sample_count > 0u ? (st->sum_frame_ms / (double)st->sample_count) : 0.0;
        double avg_fps = avg_ms > 0.01 ? (1000.0 / avg_ms) : 0.0;
        float p50 = compute_percentile_ms(st->frame_ms_samples, st->sample_count, 0.50f);
        float p95 = compute_percentile_ms(st->frame_ms_samples, st->sample_count, 0.95f);
        float p99 = compute_percentile_ms(st->frame_ms_samples, st->sample_count, 0.99f);
        double avg_gpu = st->sum_gpu_ms / frames;
        double avg_tris = st->sum_tris_drawn / frames;
        double avg_draws = st->sum_draw_calls / frames;
        double mtris_per_sec = (avg_tris * avg_fps) / 1e6;
        double vram_mb = (double)last_stats.vram_used_bytes / (1024.0 * 1024.0);

        std::printf("\n=== SAGE Bistro v5.2 Benchmark Report ===\n");
        std::printf("  Scene:          %s (%u meshes, %u PBR+normal textures, %u scene tris)\n",
                    st->scene_file, st->mesh_count, st->texture_count, st->header.total_triangles);
        std::printf("  Backend:        %s (%s)\n",
                    gpu ? sage_gpu_backend_name(gi.backend) : "Ink",
                    gpu ? gi.device_name : "CPU Software");
        std::printf("  Load Time:      %.1f ms (%s Jolt BVH: %u tris in %.1f ms)\n",
                    st->load_ms, st->phys_prebaked ? "pre-baked SAGEPAK2" : "runtime",
                    st->collider_tri_count, st->phys_ms);
        std::printf("  Frames:         %llu | Avg FPS: %.2f\n",
                    (unsigned long long)st->frames_rendered, avg_fps);
        std::printf("  Frame Time:     avg=%.2f ms | p50=%.2f ms | p95=%.2f ms | p99=%.2f ms\n",
                    avg_ms, p50, p95, p99);
        std::printf("  GPU Time:       avg=%.2f ms\n", avg_gpu);
        std::printf("  Throughput:     %.2fM tris/frame (2-CSM+PBR) | %.1f Mtris/sec | %.1f draw calls/frame\n",
                    avg_tris / 1e6, mtris_per_sec, avg_draws);
        std::printf("  VRAM Used:      %.1f MiB / %.0f MiB budget\n",
                    vram_mb, (double)last_stats.vram_budget_bytes / (1024.0 * 1024.0));
        std::printf("  Render Passes:  %u per frame\n", last_stats.render_passes);
        if (st->decal_count > 0u) {
            std::printf("  Decals:         %u submitted | %.1f visible/frame | %.0f cluster entries/frame | "
                        "max %u per cluster, %u clusters overflowed (last frame)\n",
                        last_stats.decals_submitted, st->sum_decals_visible / frames,
                        st->sum_decal_entries / frames, last_stats.decal_max_per_cluster,
                        last_stats.decal_clusters_overflowed);
        }
        if (st->quality_preset >= 0) {
            std::printf("  Quality:        %u switches, %u reallocations, targets %.1f MiB\n",
                        last_stats.quality_switches, last_stats.quality_reallocations,
                        (double)last_stats.quality_target_bytes / (1024.0 * 1024.0));
            std::printf("  Temporal:       TAA %s%s, render %dx%d, history %s, %u resets, %u motion objects\n",
                        last_stats.taa_active ? "on" : "off", last_stats.taa_upscaling ? " (TAAU)" : "",
                        last_stats.render_width, last_stats.render_height,
                        last_stats.taa_history_valid ? "valid" : "invalid", last_stats.taa_history_resets,
                        last_stats.motion_objects);
            std::printf("  Cinematic:      DoF %s (CoC scale %.2f px), motion blur %s\n",
                        last_stats.dof_active ? "on" : "off", last_stats.dof_coc_scale_px,
                        last_stats.motion_blur_active ? "on" : "off");
            if (st->q_recording && st->sample_count > st->q_first_sample + 1u) {
                const float* rs = st->frame_ms_samples + st->q_first_sample;
                uint32_t rn = st->sample_count - st->q_first_sample;
                float rmed = compute_percentile_ms(rs, rn, 0.50f);
                float rmax = 0.0f;
                uint32_t over = 0u;
                for (uint32_t k = 0u; k < rn; ++k) {
                    if (rs[k] > rmax) rmax = rs[k];
                    if (rs[k] > 2.0f * rmed) over++;
                }
                std::printf("  Recorded:       %u frames, median %.2f ms, max %.2f ms (%.2fx), %u frames > 2x median\n",
                            rn, rmed, rmax, rmed > 0.0f ? rmax / rmed : 0.0f, over);
            }
            for (int i = 0; i < (int)SAGE_R3D_QUALITY_PRESET_COUNT; ++i) {
                if (st->q_gpu_n[i] == 0u) continue;
                float qp50 = compute_percentile_ms(st->q_samples[i], st->q_count[i], 0.50f);
                float qp99 = compute_percentile_ms(st->q_samples[i], st->q_count[i], 0.99f);
                std::printf("    %-10s p50=%.2f ms p99=%.2f ms gpu=%.2f ms scale=%.2f",
                            sage_r3d_quality_preset_name((SageR3dQualityPreset)i), qp50, qp99,
                            st->q_gpu_sum[i] / st->q_gpu_n[i], st->q_scale_sum[i] / st->q_gpu_n[i]);
                if (st->quality_cycle_s > 0.0f && qp50 > 0.0f) {
                    std::printf(" | worst switch-in frame %.2f ms (%.2fx the 8 frames before it)",
                                st->q_switch_worst[i], st->q_switch_ratio[i]);
                }
                std::printf("\n");
            }
        }
        std::printf("=========================================\n");
    }

    sage_char_destroy(st->character);
    sage_vfx_destroy(st->vfx);
    sage_ui_destroy(st->ui);
    sage_material_lib_destroy(st->mat_lib);
    sage_free(NULL, st->meshes);
    sage_free(NULL, st->textures);
    sage_free(NULL, st->decals);
    sage_r3d_destroy(st->r3d);
    sage_probe_volume_destroy(st->probe_volume);
    sage_sky_destroy(st->sky);
    sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_asset_manager_destroy(st->assets);
}

} /* namespace */

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;
#ifdef SAGE_DEFAULT_PACK_DIR
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
#else
    const char* pack_dir = ".";
#endif
    const char* scene_file = "bistro_exterior.sagebistro";
    const char* phys_pack_file = "bistro_exterior_phys.sagepack";
    const char* phys_asset_path = "colliders/bistro_exterior";
    const char* probe_pack_file = nullptr;
    const char* probe_asset_path = "probes/bistro_interior";
    int probe_gi_off = 0;
    int interior_scene = 0;
    float initial_hour = 0.0f;
    int32_t shadows_enabled = 1;
    int32_t prepass_enabled = -1; /* -1 = auto (TBDR HSR single-pass on Apple/Mali, pre-pass on IMR) */
    int32_t lights_enabled = 1;
    int32_t glass_enabled = 1;
    uint32_t decal_target = 0u;
    int vsync_explicit = 0;
    int quality_preset = -1;
    float quality_cycle_s = 0.0f;
    int dynres_off = 0;
    float dynres_target_ms = 0.0f;
    int taa_off = 0;
    float render_scale = 0.0f;
    float cine_fstop = 0.0f;
    float cine_focal_mm = 0.0f;
    float letterbox_aspect = 0.0f;
    float film_grain = 0.0f;
    float chromatic_aberration = 0.0f;
    int export_active = 0;
    int export_frames = 48;
    int export_accum = 1;
    float export_fps = 24.0f;
    const char* export_dir = "shot_export";

    app_cfg.width = 1280;
    app_cfg.height = 720;
    app_cfg.enable_physics = 1;
    app_cfg.enable_audio = 0;
    app_cfg.ecs.max_entities = 256u;
    app_cfg.physics.gravity_mps2[1] = -9.81f;
    app_cfg.gpu_memory_budget_bytes = 1024ull * 1024ull * 1024ull; /* 1 GiB desktop benchmark budget */

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) {
            app_cfg.vsync = SAGE_VSYNC_OFF;
            vsync_explicit = 1;
        } else if (std::strcmp(argv[i], "--vsync") == 0) {
            app_cfg.vsync = SAGE_VSYNC_ON;
            vsync_explicit = 1;
        } else if (std::strcmp(argv[i], "--interior") == 0) {
            scene_file = "bistro_interior.sagebistro";
            phys_pack_file = "bistro_interior_phys.sagepack";
            phys_asset_path = "colliders/bistro_interior";
            interior_scene = 1;
        } else if (std::strncmp(argv[i], "--scene=", 8) == 0) {
            scene_file = argv[i] + 8;
        } else if (std::strncmp(argv[i], "--phys-pack=", 12) == 0) {
            phys_pack_file = argv[i] + 12;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) {
            pack_dir = argv[i] + 11;
        } else if (std::strncmp(argv[i], "--width=", 8) == 0) {
            app_cfg.width = std::atoi(argv[i] + 8);
        } else if (std::strncmp(argv[i], "--height=", 9) == 0) {
            app_cfg.height = std::atoi(argv[i] + 9);
        } else if (std::strncmp(argv[i], "--shadows=", 10) == 0) {
            shadows_enabled = std::atoi(argv[i] + 10) ? 1 : 0;
        } else if (std::strcmp(argv[i], "--prepass") == 0) {
            prepass_enabled = 1;
        } else if (std::strcmp(argv[i], "--no-prepass") == 0) {
            prepass_enabled = 0;
        } else if (std::strcmp(argv[i], "--no-lights") == 0) {
            lights_enabled = 0;
        } else if (std::strcmp(argv[i], "--no-glass") == 0) {
            glass_enabled = 0;
        } else if (std::strncmp(argv[i], "--quality=", 10) == 0) {
            SageR3dQualityPreset qp;
            if (sage_r3d_quality_preset_from_name(argv[i] + 10, &qp) == SAGE_OK) {
                quality_preset = (int)qp;
            } else {
                std::fprintf(stderr, "Unknown --quality preset '%s' (kumo, desktop, cinematic, authoring)\n", argv[i] + 10);
                return 2;
            }
        } else if (std::strncmp(argv[i], "--quality-cycle=", 16) == 0) {
            quality_cycle_s = (float)std::atof(argv[i] + 16);
            if (quality_preset < 0) quality_preset = (int)SAGE_R3D_QUALITY_KUMO_G610;
        } else if (std::strncmp(argv[i], "--dynres-target-ms=", 19) == 0) {
            dynres_target_ms = (float)std::atof(argv[i] + 19);
        } else if (std::strcmp(argv[i], "--no-dynres") == 0) {
            dynres_off = 1;
        } else if (std::strcmp(argv[i], "--no-taa") == 0) {
            taa_off = 1;
        } else if (std::strncmp(argv[i], "--render-scale=", 15) == 0) {
            render_scale = (float)std::atof(argv[i] + 15);
        } else if (std::strncmp(argv[i], "--gpu-budget-mib=", 17) == 0) {
            app_cfg.gpu_memory_budget_bytes = (uint64_t)std::atoll(argv[i] + 17) * 1024ull * 1024ull;
        } else if (std::strncmp(argv[i], "--probe-pack=", 13) == 0) {
            probe_pack_file = argv[i] + 13;
        } else if (std::strncmp(argv[i], "--probe-asset=", 14) == 0) {
            probe_asset_path = argv[i] + 14;
        } else if (std::strcmp(argv[i], "--no-probe-gi") == 0) {
            probe_gi_off = 1;
        } else if (std::strncmp(argv[i], "--hour=", 7) == 0) {
            initial_hour = (float)std::atof(argv[i] + 7);
        } else if (std::strncmp(argv[i], "--fstop=", 8) == 0) {
            cine_fstop = (float)std::atof(argv[i] + 8);
        } else if (std::strncmp(argv[i], "--focal-mm=", 11) == 0) {
            cine_focal_mm = (float)std::atof(argv[i] + 11);
        } else if (std::strncmp(argv[i], "--letterbox=", 12) == 0) {
            letterbox_aspect = (float)std::atof(argv[i] + 12);
        } else if (std::strncmp(argv[i], "--grain=", 8) == 0) {
            film_grain = (float)std::atof(argv[i] + 8);
        } else if (std::strncmp(argv[i], "--ca=", 5) == 0) {
            chromatic_aberration = (float)std::atof(argv[i] + 5);
        } else if (std::strncmp(argv[i], "--export-shot=", 14) == 0) {
            export_dir = argv[i] + 14;
            export_active = 1;
        } else if (std::strncmp(argv[i], "--export-frames=", 16) == 0) {
            export_frames = std::atoi(argv[i] + 16);
        } else if (std::strncmp(argv[i], "--export-fps=", 13) == 0) {
            export_fps = (float)std::atof(argv[i] + 13);
        } else if (std::strncmp(argv[i], "--accumulate=", 13) == 0) {
            export_accum = std::atoi(argv[i] + 13);
        } else if (std::strncmp(argv[i], "--decals=", 9) == 0) {
            decal_target = (uint32_t)std::atoi(argv[i] + 9);
        } else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) {
            app_cfg.bench_seconds = std::atof(argv[i] + 16);
        } else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* v = argv[i] + 10;
            if (std::strcmp(v, "vulkan") == 0 || std::strcmp(v, "vk") == 0) requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            else if (std::strcmp(v, "gl") == 0 || std::strcmp(v, "gles") == 0) requested_gpu = SAGE_GPU_BACKEND_GL;
            else if (std::strcmp(v, "ink") == 0) requested_gpu = SAGE_GPU_BACKEND_INK;
            else if (std::strcmp(v, "auto") == 0) requested_gpu = SAGE_GPU_BACKEND_AUTO;
            else return 1;
        }
    }
    if (app_cfg.bench_seconds > 0.0 && !vsync_explicit) {
        app_cfg.vsync = SAGE_VSYNC_OFF; /* Uncapped FPS during automated benchmarks */
    }

    SageGpuBackend try_order[3];
    int try_count = 0;
    if (requested_gpu == SAGE_GPU_BACKEND_AUTO) {
        try_order[try_count++] = SAGE_GPU_BACKEND_VULKAN;
        try_order[try_count++] = SAGE_GPU_BACKEND_GL;
        try_order[try_count++] = SAGE_GPU_BACKEND_INK;
    } else {
        try_order[try_count++] = requested_gpu;
    }

    SageApp* app = NULL;
    char title_buf[128];
    for (int t = 0; t < try_count && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf), "SAGE · %s · Amazon Lumberyard Bistro v5.2 PBR+IBL",
                      sage_gpu_backend_name(cand));
        app_cfg.title = title_buf;
        SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
        sdl_cfg.title = app_cfg.title;
        sdl_cfg.width = app_cfg.width;
        sdl_cfg.height = app_cfg.height;
        sdl_cfg.vsync = app_cfg.vsync;
        if (cand == SAGE_GPU_BACKEND_VULKAN) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
            app_cfg.enable_gpu = 1;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else if (cand == SAGE_GPU_BACKEND_GL) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            app_cfg.enable_gpu = 1;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_GL;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
            app_cfg.enable_gpu = 0;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_INK;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        }
        SagePlatform* plat = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!plat) continue;
        app = sage_app_create(plat, &app_cfg, NULL);
        if (!app) {
            sage_platform_destroy(plat);
            continue;
        }
    }
    if (!app) return 1;

    std::printf("Build: %s\n", sage_build_id_string());
    std::printf("Controls: WASD move, Space jump, F walk/fly, Arrows look, 1-4 presets, C tour, N time, R rain/storm, H shadows, T tonemap, F1 HUD, Esc quit\n");

    if (interior_scene && !probe_pack_file && !probe_gi_off) {
        probe_pack_file = "bistro_interior_probes.sagepack";
    }
    BistroState state = {};
    state.pack_dir = pack_dir;
    state.scene_file = scene_file;
    state.phys_pack_file = phys_pack_file;
    state.phys_asset_path = phys_asset_path;
    state.probe_pack_file = probe_pack_file;
    state.probe_asset_path = probe_asset_path;
    state.probe_gi_off = probe_gi_off;
    state.initial_hour = initial_hour;
    state.bench_mode = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    state.shadows_enabled = shadows_enabled;
    state.prepass_enabled = prepass_enabled;
    state.lights_enabled = lights_enabled;
    state.glass_enabled = glass_enabled;
    state.decal_target = decal_target;
    state.quality_preset = quality_preset;
    state.quality_cycle_s = quality_cycle_s;
    state.dynres_off = dynres_off;
    state.dynres_target_ms = dynres_target_ms;
    state.taa_off = taa_off;
    state.render_scale = render_scale;
    state.cine_fstop = cine_fstop;
    state.cine_focal_mm = cine_focal_mm;
    state.letterbox_aspect = letterbox_aspect;
    state.film_grain = film_grain;
    state.chromatic_aberration = chromatic_aberration;
    state.export_active = export_active;
    state.export_frames = export_frames > 0 ? export_frames : 1;
    state.export_accum = export_accum > 0 ? export_accum : 1;
    state.export_fps = export_fps;
    state.export_dir = export_dir;
    if (export_active) {
        state.bench_mode = 1; /* fixed tour clock, no manual input */
        state.show_hud = 0;
    }

    const SageResult r = sage_app_run(app, bistro_init, bistro_frame, bistro_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
