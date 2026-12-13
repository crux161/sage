/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M5 Volumetric Sky, Timecycle & Atmosphere (sage_sky).
 *
 * Pure C99 runtime (relibc / KUMO safe, zero OS deps):
 *   - Data-driven 24-hour timecycle with eased circular keyframes
 *   - 5 weather presets + smooth transitions + stackable modifier stack
 *   - Regional overrides (GLOBAL / URBAN / COASTAL) compiled into SAGEBIN1
 *   - Deterministic storm lightning generator with speed-of-sound thunder delay
 *   - Shared SageWeatherState consumed by sky shaders, PBR lighting, audio
 *     stems (sage_audio), and wet-surface physics friction (sage_phys)
 *   - Fast startup bakers for tileable 3D value/Worley cloud noise (legacy v1) atlas
 *     (256x256 RGBA8 = 32^3 packed 8x4 slices) and CloudMapA/CloudMapB coverage
 */
#ifndef SAGE_SKY_H
#define SAGE_SKY_H

#include "sage_field.h"
#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_audio.h"
#include "sage_ecs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_SKY_MAX_MODIFIERS 8u
#define SAGE_SKY_OCEAN_BANDS 4u
#define SAGE_SKY_NOISE_ATLAS_SIZE 256u /* 32x32x32 packed into 8x4 slices */
#define SAGE_SKY_CLOUD_MAP_SIZE 128u

typedef enum SageWeatherPreset {
    SAGE_WEATHER_CLEAR = 0,
    SAGE_WEATHER_PARTLY_CLOUDY = 1,
    SAGE_WEATHER_OVERCAST = 2,
    SAGE_WEATHER_RAIN = 3,
    SAGE_WEATHER_THUNDERSTORM = 4,
    SAGE_WEATHER_PRESET_COUNT = 5
} SageWeatherPreset;

typedef enum SageSkyRegion {
    SAGE_SKY_REGION_GLOBAL = 0,
    SAGE_SKY_REGION_URBAN = 1,
    SAGE_SKY_REGION_COASTAL = 2,
    SAGE_SKY_REGION_COUNT = 3
} SageSkyRegion;

typedef struct SageOceanWaveBand {
    float amplitude_m;
    float wavelength_m;
    float speed_mps;
    float choppiness;
} SageOceanWaveBand;

/* Stackable runtime modifier (e.g. storm darkening, coastal mist, flash boost). */
typedef struct SageSkyModifier {
    float weight;             /* [0, 1] blend weight */
    float cloud_coverage_add; /* Additive coverage delta */
    float fog_density_mult;   /* Multiplicative fog scale (0 -> 1.0) */
    float aerosol_mult;       /* Multiplicative Mie aerosol scale (0 -> 1.0) */
    float wind_mult;          /* Multiplicative wind scale (0 -> 1.0) */
    float sun_intensity_mult; /* Multiplicative sun scale (0 -> 1.0) */
    float haze_tint_rgb[3];   /* Optional tint (0,0,0 -> neutral) */
    float haze_tint_strength; /* [0, 1] */
} SageSkyModifier;

/*
 * Shared live atmosphere & weather snapshot consumed by:
 *   - sage_render3d (quarter-res volumetric sky/clouds, PBR cloud shadows, aerial fog)
 *   - sage_audio    (wind/rain loop stem gains, storm parameter, thunder trigger)
 *   - sage_phys     (wet-surface friction multiplier)
 */
typedef struct SageWeatherState {
    /* Time & astronomy */
    float time_of_day_hours; /* [0, 24) */
    float elapsed_seconds;
    float sun_dir[3];        /* Unit vector pointing FROM scene TOWARD sun */
    float moon_dir[3];       /* Unit vector pointing FROM scene TOWARD moon */
    float sun_elevation;     /* sin(altitude) in [-1, 1] */
    int32_t is_night;

    /* Identity & transition */
    SageWeatherPreset current_preset;
    SageWeatherPreset target_preset;
    float transition_alpha;
    SageSkyRegion active_region;
    float region_blend;

    /* Physically based atmosphere parameters (Hillaire-style) */
    float rayleigh_coeff[3]; /* Wavelength-dependent Rayleigh scattering */
    float mie_density;       /* Aerosol density */
    float mie_anisotropy;    /* Henyey-Greenstein g in [0.5, 0.9] */
    float ozone_density;
    float sky_zenith[3];     /* Linear RGB */
    float sky_horizon[3];    /* Linear RGB */
    float ground_albedo[3];  /* Linear RGB */
    float sun_color[3];      /* Linear RGB */
    float sun_intensity;
    float moon_color[3];     /* Linear RGB */
    float moon_intensity;
    float stars_intensity;
    float fog_density;
    float fog_color[3];

    /* Volumetric clouds & wind advection */
    float cloud_coverage;        /* [0, 1] */
    float cloud_density;         /* Optical extinction scale */
    float cloud_base_m;          /* Base altitude in meters */
    float cloud_top_m;           /* Top altitude in meters */
    float cloud_silver_lining;   /* Forward scattering peak */
    float cloud_shadow_strength; /* Ground shadow darkness [0, 1] */
    float wind_dir[2];           /* Unit XZ wind vector */
    float wind_speed_mps;
    float wind_gust_mps;
    float cloud_offset_m[2];     /* Advected XZ cloud scroll offset */

    /* Precipitation, storm, wetness, physics friction & lightning */
    float rain_intensity;        /* [0, 1] */
    float storm_intensity;       /* [0, 1] */
    float wetness;               /* Smoothly integrated [0, 1] */
    float surface_friction_scale;/* [0.48, 1.0] for sage_phys / vehicles */

    int32_t lightning_active;
    float lightning_flash;       /* [0, 1] instantaneous flash brightness */
    float lightning_pos[3];      /* World-space strike anchor */
    float lightning_color[3];    /* Blue-white HDR tint */
    uint32_t lightning_seed;     /* Deterministic bolt branching seed */
    int32_t thunder_triggered;   /* 1 on the tick thunder arrives at listener */
    float thunder_intensity;     /* [0, 1] distance-attenuated thunder volume */

    /* Ocean wave spectrum bands (for coastal shaders / M6-M10 water) */
    SageOceanWaveBand ocean_bands[SAGE_SKY_OCEAN_BANDS];
    float ocean_foam_intensity;
} SageWeatherState;

typedef struct SageSkyConfig {
    float initial_hour;         /* [0, 24), default 10.5 */
    float time_scale_hours_per_sec; /* 0 = static, e.g. 0.4 = 60s full day */
    SageWeatherPreset initial_preset;
    SageSkyRegion initial_region;
    uint32_t rng_seed;
} SageSkyConfig;

typedef struct SageSky SageSky;

SageSkyConfig sage_sky_config_default(void);
SageSky* sage_sky_create(const SageSkyConfig* config, const SageAllocator* allocator);
void sage_sky_destroy(SageSky* sky);

/* Loads authored presets & regional modifiers from a SAGEBIN1 schema view. */
SageResult sage_sky_load_schema(SageSky* sky, const SageSchemaView* schema);

/* Time-of-day controls */
void sage_sky_set_time_of_day(SageSky* sky, float hours_0_to_24);
void sage_sky_set_time_scale(SageSky* sky, float hours_per_second);
float sage_sky_time_of_day(const SageSky* sky);

/*
 * Fixed sun direction override (unit vector pointing TOWARD the sun). When
 * set, it replaces the time-of-day astronomical trajectory for sun/moon
 * lighting while the timecycle keeps driving colors & weather. Pass NULL to
 * clear. Also loadable from a TimecycleGlobal schema carrying sun_dir_x/y/z.
 */
void sage_sky_set_sun_dir_override(SageSky* sky, const float toward_sun[3]);

/* Weather presets, smooth transitions, regions, and layered modifiers */
void sage_sky_set_weather(SageSky* sky, SageWeatherPreset preset);
void sage_sky_transition_to(SageSky* sky, SageWeatherPreset target, float duration_seconds);
void sage_sky_set_region(SageSky* sky, SageSkyRegion region, float blend_seconds);
void sage_sky_modifier_clear(SageSky* sky);
SageResult sage_sky_modifier_push(SageSky* sky, const SageSkyModifier* mod);

/* Manually triggers a branching storm lightning bolt (also fires automatically in storms). */
void sage_sky_trigger_lightning(SageSky* sky, float azimuth_radians, float distance_m);

/* Advances timecycle, weather blends, wind advection, wetness, and lightning/thunder. */
void sage_sky_update(SageSky* sky, float delta_seconds);

/* Returns read-only pointer to current evaluated SageWeatherState. */
const SageWeatherState* sage_sky_state(const SageSky* sky);

/* Human-readable preset and region labels for HUDs & logs. */
const char* sage_sky_preset_name(SageWeatherPreset preset);
const char* sage_sky_region_name(SageSkyRegion region);

/* Wetness-adjusted friction multiplier for sage_phys bodies & M6 vehicles. */
float sage_sky_friction_for_surface(const SageSky* sky, float dry_friction);

/*
 * Drives multi-stem adaptive audio from SageWeatherState:
 *   - Fades optional wind_stem / rain_stem / storm_param smoothly
 *   - Emits optional thunder_event when speed-of-sound thunder arrives
 * Caller holds sage_platform_audio_lock() if mixer runs on a background thread.
 */
void sage_sky_apply_audio(const SageSky* sky,
                          SageAudioMixer* mixer,
                          SageAudioStem wind_stem,
                          SageAudioStem rain_stem,
                          SageAudioParameter storm_param,
                          SageAudioEvent thunder_event);

/*
 * Startup procedural texture bakers (deterministic, relibc-safe, zero OS deps):
 *   - Noise atlas: 256x256 RGBA8 packing tileable 32^3 value/Worley base (v1) (R)
 *     and 3 Worley detail octaves (G, B, A) in an 8x4 slice grid (256 KiB).
 *   - Cloud map: 128x128 RGBA8 encoding CloudMapA cumulus coverage (R),
 *     CloudMapB high cirrus/anvil coverage (G), storm cell mask (B), height (A).
 */
void sage_sky_bake_noise_atlas(uint8_t* out_rgba_256x256, uint32_t seed);
/* Explicit opt-in v2 gradient Perlin/Worley; legacy function remains v1.
 * No authored atlas changes unless the recipe is changed and recooked. */
SageResult sage_sky_bake_noise_atlas_recipe(uint8_t *out_rgba_256x256, uint32_t seed,
                                            SageFieldRecipe recipe);

void sage_sky_bake_cloud_map(uint8_t* out_rgba_128x128, uint32_t seed);

/* =========================================================================
 * S5 deterministic tick snapshots: full simulation clock & weather state
 * (time of day, transitions, modifiers, wetness, lightning, evaluated state).
 * Runtime-only opaque blobs (same build); NOT a disk format.
 * =========================================================================*/
struct SageAllocator;
SageResult sage_sky_snapshot(const SageSky* sky,
                             const struct SageAllocator* allocator,
                             uint8_t** out_bytes, size_t* out_size);
SageResult sage_sky_restore(SageSky* sky, const uint8_t* bytes, size_t size);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_SKY_H */
