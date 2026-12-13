/*
 * SAGE M5 Volumetric Sky, Timecycle & Atmosphere implementation (pure C99).
 */
#include "sage/sage_sky.h"

#include <math.h>
#include <string.h>

#define SAGE_SKY_PI 3.14159265358979323846f
#define SAGE_SKY_TAU (2.0f * SAGE_SKY_PI)
#define SAGE_SKY_KEYFRAME_COUNT 8u

static float clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

static float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static float smoothstepf(float t) {
    t = clampf(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static void lerp3(const float a[3], const float b[3], float t, float out[3]) {
    out[0] = lerpf(a[0], b[0], t);
    out[1] = lerpf(a[1], b[1], t);
    out[2] = lerpf(a[2], b[2], t);
}

static void norm3(float v[3]) {
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-6f) {
        v[0] /= l;
        v[1] /= l;
        v[2] /= l;
    } else {
        v[0] = 0.0f; v[1] = 1.0f; v[2] = 0.0f;
    }
}

static uint32_t xorshift32(uint32_t* s) {
    uint32_t x = *s;
    if (x == 0u) x = 0x5A6E5C1Eu;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static float rand01(uint32_t* s) {
    return (float)(xorshift32(s) & 0x00FFFFFFu) / (float)0x01000000u;
}

/* =========================================================================
 * Authored Data Tables (Overridable via SAGEBIN1 schema)
 * =========================================================================*/
typedef struct WeatherPresetParams {
    float cloud_coverage;
    float cloud_density;
    float cloud_silver_lining;
    float cloud_shadow_strength;
    float rain_intensity;
    float storm_intensity;
    float wind_speed_mps;
    float wind_gust_mps;
    float wind_angle_rad;
    float fog_density;
    float mie_density;
    float sun_mult;
    float wetness_target;
    float lightning_rate_hz;
    float ocean_amp_m;
    float ocean_foam;
} WeatherPresetParams;

typedef struct RegionOverrideParams {
    float fog_scale;
    float aerosol_scale;
    float wind_scale;
    float cloud_bias;
    float ocean_scale;
    float haze_tint[3];
    float haze_strength;
} RegionOverrideParams;

typedef struct TimeKeyframe {
    float hour;
    float sky_zenith[3];
    float sky_horizon[3];
    float ground_albedo[3];
    float sun_color[3];
    float sun_intensity;
    float moon_intensity;
    float stars_intensity;
    float fog_color[3];
} TimeKeyframe;

/* Eased 24-hour cycle (linear HDR RGB) */
static const TimeKeyframe kDefaultKeyframes[SAGE_SKY_KEYFRAME_COUNT] = {
    /* 00:00 Midnight */
    {  0.0f, {0.015f, 0.028f, 0.068f}, {0.032f, 0.052f, 0.105f}, {0.025f, 0.030f, 0.042f},
       {0.18f, 0.24f, 0.36f}, 0.02f, 0.34f, 1.00f, {0.030f, 0.048f, 0.090f} },
    /* 05:30 Dawn */
    {  5.5f, {0.140f, 0.210f, 0.380f}, {0.720f, 0.440f, 0.320f}, {0.220f, 0.185f, 0.165f},
       {1.00f, 0.56f, 0.34f}, 1.15f, 0.08f, 0.22f, {0.520f, 0.380f, 0.320f} },
    /* 07:30 Sunrise / Morning */
    {  7.5f, {0.260f, 0.480f, 0.780f}, {0.820f, 0.780f, 0.680f}, {0.420f, 0.400f, 0.360f},
       {1.00f, 0.86f, 0.68f}, 2.45f, 0.00f, 0.00f, {0.720f, 0.740f, 0.720f} },
    /* 12:00 Noon */
    { 12.0f, {0.240f, 0.520f, 0.880f}, {0.760f, 0.860f, 0.920f}, {0.480f, 0.480f, 0.450f},
       {1.00f, 0.97f, 0.91f}, 3.35f, 0.00f, 0.00f, {0.740f, 0.840f, 0.900f} },
    /* 16:30 Late Afternoon / Golden Hour */
    { 16.5f, {0.260f, 0.460f, 0.760f}, {0.880f, 0.740f, 0.560f}, {0.440f, 0.390f, 0.330f},
       {1.00f, 0.84f, 0.60f}, 2.55f, 0.00f, 0.00f, {0.800f, 0.700f, 0.560f} },
    /* 19:00 Sunset */
    { 19.0f, {0.160f, 0.200f, 0.420f}, {0.960f, 0.420f, 0.220f}, {0.240f, 0.165f, 0.135f},
       {1.00f, 0.44f, 0.18f}, 1.35f, 0.06f, 0.14f, {0.680f, 0.340f, 0.240f} },
    /* 20:30 Dusk / Blue Hour */
    { 20.5f, {0.032f, 0.055f, 0.140f}, {0.120f, 0.135f, 0.240f}, {0.055f, 0.062f, 0.088f},
       {0.34f, 0.36f, 0.52f}, 0.14f, 0.26f, 0.72f, {0.090f, 0.105f, 0.180f} },
    /* 24:00 Wrap Midnight */
    { 24.0f, {0.015f, 0.028f, 0.068f}, {0.032f, 0.052f, 0.105f}, {0.025f, 0.030f, 0.042f},
       {0.18f, 0.24f, 0.36f}, 0.02f, 0.34f, 1.00f, {0.030f, 0.048f, 0.090f} }
};

struct SageSky {
    SageAllocator allocator;
    uint32_t rng;

    float time_of_day;
    float time_scale;
    float elapsed_s;

    float cloud_base_m;
    float cloud_top_m;
    float rayleigh_base[3];
    float mie_anisotropy;
    float ozone_density;

    float sun_dir_override[3];
    int32_t has_sun_dir_override;

    WeatherPresetParams presets[SAGE_WEATHER_PRESET_COUNT];
    RegionOverrideParams regions[SAGE_SKY_REGION_COUNT];

    SageWeatherPreset current_preset;
    SageWeatherPreset target_preset;
    float trans_elapsed;
    float trans_duration;

    SageSkyRegion prev_region;
    SageSkyRegion active_region;
    float region_elapsed;
    float region_duration;

    SageSkyModifier modifiers[SAGE_SKY_MAX_MODIFIERS];
    uint32_t modifier_count;

    /* Dynamic state */
    float cloud_offset[2];
    float wetness;
    float lightning_timer;
    float lightning_age;
    float lightning_duration;
    float lightning_pos[3];
    uint32_t lightning_seed;
    int32_t thunder_armed;
    float thunder_countdown;
    float thunder_pending_intensity;

    SageWeatherState state;
};

static void init_default_presets(SageSky* sky) {
    /* CLEAR */
    sky->presets[SAGE_WEATHER_CLEAR] = (WeatherPresetParams){
        0.16f, 0.55f, 0.65f, 0.22f,
        0.00f, 0.00f, 3.2f, 0.8f, 0.45f,
        0.0012f, 0.18f, 1.05f, 0.00f, 0.00f, 0.35f, 0.12f
    };
    /* PARTLY CLOUDY */
    sky->presets[SAGE_WEATHER_PARTLY_CLOUDY] = (WeatherPresetParams){
        0.44f, 0.85f, 0.80f, 0.48f,
        0.00f, 0.05f, 5.8f, 2.2f, 0.62f,
        0.0022f, 0.32f, 0.92f, 0.00f, 0.00f, 0.65f, 0.24f
    };
    /* OVERCAST */
    sky->presets[SAGE_WEATHER_OVERCAST] = (WeatherPresetParams){
        0.78f, 1.15f, 0.45f, 0.68f,
        0.08f, 0.25f, 8.4f, 3.5f, 0.85f,
        0.0052f, 0.60f, 0.52f, 0.25f, 0.00f, 1.05f, 0.40f
    };
    /* RAIN */
    sky->presets[SAGE_WEATHER_RAIN] = (WeatherPresetParams){
        0.86f, 1.35f, 0.35f, 0.78f,
        0.72f, 0.62f, 12.5f, 5.8f, 1.10f,
        0.0085f, 0.85f, 0.34f, 0.88f, 0.03f, 1.65f, 0.68f
    };
    /* THUNDERSTORM */
    sky->presets[SAGE_WEATHER_THUNDERSTORM] = (WeatherPresetParams){
        0.95f, 1.65f, 0.55f, 0.88f,
        1.00f, 1.00f, 19.0f, 10.5f, 1.28f,
        0.0115f, 1.15f, 0.22f, 1.00f, 0.22f, 2.60f, 0.95f
    };

    /* Regions: GLOBAL / URBAN / COASTAL */
    sky->regions[SAGE_SKY_REGION_GLOBAL] = (RegionOverrideParams){
        1.00f, 1.00f, 1.00f, 0.00f, 1.00f, {0.0f, 0.0f, 0.0f}, 0.00f
    };
    sky->regions[SAGE_SKY_REGION_URBAN] = (RegionOverrideParams){
        1.35f, 1.55f, 0.78f, 0.04f, 0.85f, {0.82f, 0.74f, 0.64f}, 0.24f
    };
    sky->regions[SAGE_SKY_REGION_COASTAL] = (RegionOverrideParams){
        1.20f, 1.25f, 1.32f, 0.08f, 1.45f, {0.66f, 0.82f, 0.90f}, 0.22f
    };
}

static void evaluate_sky_state(SageSky* sky) {
    SageWeatherState* st = &sky->state;
    float h = fmodf(sky->time_of_day, 24.0f);
    if (h < 0.0f) h += 24.0f;
    st->time_of_day_hours = h;
    st->elapsed_seconds = sky->elapsed_s;

    /* 1. Astronomical sun & moon vectors (rise ~06:00 East, zenith 12:00, set ~18:00 West) */
    {
        float day_angle = ((h - 6.0f) / 24.0f) * SAGE_SKY_TAU;
        float sun_y = sinf(day_angle);
        float sun_x = cosf(day_angle);
        float sun_z = -0.34f * cosf(day_angle * 0.5f) - 0.28f;
        st->sun_dir[0] = sun_x;
        st->sun_dir[1] = sun_y;
        st->sun_dir[2] = sun_z;
        norm3(st->sun_dir);
        st->sun_elevation = st->sun_dir[1];
        st->is_night = (st->sun_elevation < -0.04f) ? 1 : 0;

        st->moon_dir[0] = -st->sun_dir[0];
        st->moon_dir[1] = -st->sun_dir[1];
        st->moon_dir[2] = -st->sun_dir[2] * 0.7f + 0.25f;
        norm3(st->moon_dir);

        /* Fixed sun direction override (baked scene parity): replaces the
         * astronomical trajectory while keyframes keep driving colors. */
        if (sky->has_sun_dir_override) {
            memcpy(st->sun_dir, sky->sun_dir_override, sizeof(st->sun_dir));
            st->sun_elevation = st->sun_dir[1];
            st->is_night = (st->sun_elevation < -0.04f) ? 1 : 0;
            st->moon_dir[0] = -st->sun_dir[0];
            st->moon_dir[1] = -st->sun_dir[1];
            st->moon_dir[2] = -st->sun_dir[2] * 0.7f + 0.25f;
            norm3(st->moon_dir);
        }
    }

    /* 2. Eased 24-hour keyframe interpolation */
    uint32_t k0 = 0u, k1 = 1u;
    float kt = 0.0f;
    for (uint32_t i = 0u; i + 1u < SAGE_SKY_KEYFRAME_COUNT; ++i) {
        if (h >= kDefaultKeyframes[i].hour && h <= kDefaultKeyframes[i + 1u].hour) {
            float span = kDefaultKeyframes[i + 1u].hour - kDefaultKeyframes[i].hour;
            k0 = i;
            k1 = i + 1u;
            kt = span > 1e-4f ? smoothstepf((h - kDefaultKeyframes[i].hour) / span) : 0.0f;
            break;
        }
    }
    const TimeKeyframe* a = &kDefaultKeyframes[k0];
    const TimeKeyframe* b = &kDefaultKeyframes[k1];
    lerp3(a->sky_zenith, b->sky_zenith, kt, st->sky_zenith);
    lerp3(a->sky_horizon, b->sky_horizon, kt, st->sky_horizon);
    lerp3(a->ground_albedo, b->ground_albedo, kt, st->ground_albedo);
    lerp3(a->sun_color, b->sun_color, kt, st->sun_color);
    lerp3(a->fog_color, b->fog_color, kt, st->fog_color);
    st->sun_intensity = lerpf(a->sun_intensity, b->sun_intensity, kt);
    st->moon_color[0] = 0.62f; st->moon_color[1] = 0.74f; st->moon_color[2] = 0.96f;
    st->moon_intensity = lerpf(a->moon_intensity, b->moon_intensity, kt);
    st->stars_intensity = lerpf(a->stars_intensity, b->stars_intensity, kt);

    /* 3. Weather preset blend */
    float w_alpha = 1.0f;
    if (sky->current_preset != sky->target_preset && sky->trans_duration > 1e-4f) {
        w_alpha = smoothstepf(sky->trans_elapsed / sky->trans_duration);
    }
    const WeatherPresetParams* wp0 = &sky->presets[sky->current_preset];
    const WeatherPresetParams* wp1 = &sky->presets[sky->target_preset];
    if (sky->current_preset == sky->target_preset) {
        wp1 = wp0;
        w_alpha = 0.0f;
    }

    st->current_preset = sky->current_preset;
    st->target_preset = sky->target_preset;
    st->transition_alpha = w_alpha;

    st->cloud_coverage        = lerpf(wp0->cloud_coverage, wp1->cloud_coverage, w_alpha);
    st->cloud_density         = lerpf(wp0->cloud_density, wp1->cloud_density, w_alpha);
    st->cloud_silver_lining   = lerpf(wp0->cloud_silver_lining, wp1->cloud_silver_lining, w_alpha);
    st->cloud_shadow_strength = lerpf(wp0->cloud_shadow_strength, wp1->cloud_shadow_strength, w_alpha);
    st->rain_intensity        = lerpf(wp0->rain_intensity, wp1->rain_intensity, w_alpha);
    st->storm_intensity       = lerpf(wp0->storm_intensity, wp1->storm_intensity, w_alpha);
    st->wind_speed_mps        = lerpf(wp0->wind_speed_mps, wp1->wind_speed_mps, w_alpha);
    st->wind_gust_mps         = lerpf(wp0->wind_gust_mps, wp1->wind_gust_mps, w_alpha);
    {
        float ang = lerpf(wp0->wind_angle_rad, wp1->wind_angle_rad, w_alpha);
        st->wind_dir[0] = cosf(ang);
        st->wind_dir[1] = sinf(ang);
    }
    st->fog_density = lerpf(wp0->fog_density, wp1->fog_density, w_alpha);
    st->mie_density = lerpf(wp0->mie_density, wp1->mie_density, w_alpha);
    float sun_mult  = lerpf(wp0->sun_mult, wp1->sun_mult, w_alpha);
    float ocean_amp = lerpf(wp0->ocean_amp_m, wp1->ocean_amp_m, w_alpha);
    st->ocean_foam_intensity = lerpf(wp0->ocean_foam, wp1->ocean_foam, w_alpha);

    /* 4. Regional override blend (GLOBAL / URBAN / COASTAL) */
    float r_alpha = 1.0f;
    if (sky->prev_region != sky->active_region && sky->region_duration > 1e-4f) {
        r_alpha = smoothstepf(sky->region_elapsed / sky->region_duration);
    }
    const RegionOverrideParams* r0 = &sky->regions[sky->prev_region];
    const RegionOverrideParams* r1 = &sky->regions[sky->active_region];
    float reg_fog     = lerpf(r0->fog_scale, r1->fog_scale, r_alpha);
    float reg_aerosol = lerpf(r0->aerosol_scale, r1->aerosol_scale, r_alpha);
    float reg_wind    = lerpf(r0->wind_scale, r1->wind_scale, r_alpha);
    float reg_cbias   = lerpf(r0->cloud_bias, r1->cloud_bias, r_alpha);
    float reg_ocean   = lerpf(r0->ocean_scale, r1->ocean_scale, r_alpha);
    float reg_hstr    = lerpf(r0->haze_strength, r1->haze_strength, r_alpha);
    float reg_htint[3];
    lerp3(r0->haze_tint, r1->haze_tint, r_alpha, reg_htint);

    st->active_region = sky->active_region;
    st->region_blend = r_alpha;

    st->fog_density *= reg_fog;
    st->mie_density *= reg_aerosol;
    st->wind_speed_mps *= reg_wind;
    st->cloud_coverage = clampf(st->cloud_coverage + reg_cbias, 0.0f, 1.0f);
    ocean_amp *= reg_ocean;
    if (reg_hstr > 1e-4f) {
        lerp3(st->sky_horizon, reg_htint, reg_hstr * 0.65f, st->sky_horizon);
        lerp3(st->fog_color, reg_htint, reg_hstr, st->fog_color);
    }

    /* 5. Layered modifier stack */
    for (uint32_t i = 0u; i < sky->modifier_count; ++i) {
        const SageSkyModifier* m = &sky->modifiers[i];
        float w = clampf(m->weight, 0.0f, 1.0f);
        if (w <= 1e-4f) continue;
        st->cloud_coverage = clampf(st->cloud_coverage + m->cloud_coverage_add * w, 0.0f, 1.0f);
        if (m->fog_density_mult > 0.0f)  st->fog_density *= lerpf(1.0f, m->fog_density_mult, w);
        if (m->aerosol_mult > 0.0f)      st->mie_density *= lerpf(1.0f, m->aerosol_mult, w);
        if (m->wind_mult > 0.0f)         st->wind_speed_mps *= lerpf(1.0f, m->wind_mult, w);
        if (m->sun_intensity_mult > 0.0f) sun_mult *= lerpf(1.0f, m->sun_intensity_mult, w);
        if (m->haze_tint_strength > 1e-4f) {
            lerp3(st->fog_color, m->haze_tint_rgb, clampf(m->haze_tint_strength * w, 0.0f, 1.0f), st->fog_color);
        }
    }

    /* 6. Storm darkening & star occlusion by cloud cover */
    {
        float storm_dark = 1.0f - 0.58f * st->storm_intensity;
        float storm_desat[3] = { 0.24f, 0.28f, 0.34f };
        for (int c = 0; c < 3; ++c) {
            st->sky_zenith[c] = lerpf(st->sky_zenith[c], storm_desat[c] * (st->is_night ? 0.22f : 0.72f),
                                      st->storm_intensity * 0.68f) * lerpf(1.0f, storm_dark, 0.5f);
            st->sky_horizon[c] = lerpf(st->sky_horizon[c], storm_desat[c] * (st->is_night ? 0.26f : 0.85f),
                                       st->storm_intensity * 0.72f);
            st->fog_color[c] = lerpf(st->fog_color[c], st->sky_horizon[c], 0.45f);
        }
        st->sun_intensity *= sun_mult;
        st->stars_intensity *= clampf(1.0f - st->cloud_coverage * 1.15f, 0.0f, 1.0f);
    }

    /* Physical atmosphere constants */
    memcpy(st->rayleigh_coeff, sky->rayleigh_base, sizeof(st->rayleigh_coeff));
    st->mie_anisotropy = sky->mie_anisotropy;
    st->ozone_density = sky->ozone_density;
    st->cloud_base_m = sky->cloud_base_m;
    st->cloud_top_m = sky->cloud_top_m;
    st->cloud_offset_m[0] = sky->cloud_offset[0];
    st->cloud_offset_m[1] = sky->cloud_offset[1];

    /* Wetness & physics surface friction scaling */
    st->wetness = sky->wetness;
    st->surface_friction_scale = lerpf(1.0f, 0.50f, st->wetness);

    /* Lightning envelope (double-flicker realistic discharge curve) */
    if (sky->lightning_duration > 0.0f && sky->lightning_age < sky->lightning_duration) {
        float u = sky->lightning_age / sky->lightning_duration;
        float p1 = expf(-u * 14.0f);
        float p2 = 0.72f * expf(-fabsf(u - 0.26f) * 26.0f);
        float p3 = 0.38f * expf(-fabsf(u - 0.52f) * 20.0f);
        st->lightning_active = 1;
        st->lightning_flash = clampf(p1 + p2 + p3, 0.0f, 1.0f);
        memcpy(st->lightning_pos, sky->lightning_pos, sizeof(st->lightning_pos));
        st->lightning_color[0] = 0.76f;
        st->lightning_color[1] = 0.86f;
        st->lightning_color[2] = 1.00f;
        st->lightning_seed = sky->lightning_seed;
    } else {
        st->lightning_active = 0;
        st->lightning_flash = 0.0f;
    }

    /* 4 wind-driven ocean wave bands */
    {
        static const float kWl[4]   = { 48.0f, 22.0f, 9.5f, 3.8f };
        static const float kFrac[4] = { 0.52f, 0.28f, 0.14f, 0.06f };
        static const float kChop[4] = { 0.35f, 0.48f, 0.62f, 0.74f };
        for (uint32_t i = 0u; i < SAGE_SKY_OCEAN_BANDS; ++i) {
            st->ocean_bands[i].amplitude_m = ocean_amp * kFrac[i];
            st->ocean_bands[i].wavelength_m = kWl[i];
            st->ocean_bands[i].speed_mps = sqrtf(9.81f * kWl[i] / SAGE_SKY_TAU) + st->wind_speed_mps * 0.12f;
            st->ocean_bands[i].choppiness = clampf(kChop[i] * (0.65f + 0.55f * st->storm_intensity), 0.1f, 0.95f);
        }
    }
}

/* =========================================================================
 * Lifecycle & Controls
 * =========================================================================*/
SageSkyConfig sage_sky_config_default(void) {
    SageSkyConfig c;
    memset(&c, 0, sizeof(c));
    c.initial_hour = 10.5f;
    c.time_scale_hours_per_sec = 0.0f;
    c.initial_preset = SAGE_WEATHER_PARTLY_CLOUDY;
    c.initial_region = SAGE_SKY_REGION_GLOBAL;
    c.rng_seed = 0x5A6E5C1Eu;
    return c;
}

SageSky* sage_sky_create(const SageSkyConfig* config, const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageSkyConfig cfg = config ? *config : sage_sky_config_default();
    SageSky* sky = (SageSky*)sage_alloc(&alloc, sizeof(*sky));
    if (!sky) return NULL;
    memset(sky, 0, sizeof(*sky));

    sky->allocator = alloc;
    sky->rng = cfg.rng_seed ? cfg.rng_seed : 0x5A6E5C1Eu;
    sky->time_of_day = cfg.initial_hour;
    sky->time_scale = cfg.time_scale_hours_per_sec;
    sky->cloud_base_m = 1400.0f;
    sky->cloud_top_m = 3600.0f;
    sky->rayleigh_base[0] = 5.8e-3f;
    sky->rayleigh_base[1] = 13.5e-3f;
    sky->rayleigh_base[2] = 33.1e-3f;
    sky->mie_anisotropy = 0.76f;
    sky->ozone_density = 0.35f;

    init_default_presets(sky);

    sky->current_preset = (cfg.initial_preset < SAGE_WEATHER_PRESET_COUNT)
                              ? cfg.initial_preset : SAGE_WEATHER_PARTLY_CLOUDY;
    sky->target_preset = sky->current_preset;
    sky->prev_region = (cfg.initial_region < SAGE_SKY_REGION_COUNT)
                           ? cfg.initial_region : SAGE_SKY_REGION_GLOBAL;
    sky->active_region = sky->prev_region;
    sky->wetness = sky->presets[sky->current_preset].wetness_target;
    sky->lightning_timer = 3.5f;

    evaluate_sky_state(sky);
    return sky;
}

void sage_sky_destroy(SageSky* sky) {
    SageAllocator alloc;
    if (!sky) return;
    alloc = sky->allocator;
    sage_free(&alloc, sky);
}

static void load_preset_from_schema(const SageSchemaView* sc,
                                    const char* section,
                                    WeatherPresetParams* p) {
    uint32_t sidx = 0u;
    float v = 0.0f;
    if (sage_schema_find_struct(sc, section, &sidx) != SAGE_OK) return;
    if (sage_schema_read_f32(sc, sidx, 0u, "cloud_coverage", &v) == SAGE_OK) p->cloud_coverage = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "cloud_density", &v) == SAGE_OK) p->cloud_density = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "cloud_silver_lining", &v) == SAGE_OK) p->cloud_silver_lining = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "cloud_shadow_strength", &v) == SAGE_OK) p->cloud_shadow_strength = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "rain_intensity", &v) == SAGE_OK) p->rain_intensity = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "storm_intensity", &v) == SAGE_OK) p->storm_intensity = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "wind_speed_mps", &v) == SAGE_OK) p->wind_speed_mps = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "wind_gust_mps", &v) == SAGE_OK) p->wind_gust_mps = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "fog_density", &v) == SAGE_OK) p->fog_density = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "mie_density", &v) == SAGE_OK) p->mie_density = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "sun_mult", &v) == SAGE_OK) p->sun_mult = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "wetness_target", &v) == SAGE_OK) p->wetness_target = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "lightning_rate_hz", &v) == SAGE_OK) p->lightning_rate_hz = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "ocean_amp_m", &v) == SAGE_OK) p->ocean_amp_m = v;
}

static void load_region_from_schema(const SageSchemaView* sc,
                                    const char* section,
                                    RegionOverrideParams* r) {
    uint32_t sidx = 0u;
    float v = 0.0f;
    if (sage_schema_find_struct(sc, section, &sidx) != SAGE_OK) return;
    if (sage_schema_read_f32(sc, sidx, 0u, "fog_scale", &v) == SAGE_OK) r->fog_scale = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "aerosol_scale", &v) == SAGE_OK) r->aerosol_scale = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "wind_scale", &v) == SAGE_OK) r->wind_scale = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "cloud_bias", &v) == SAGE_OK) r->cloud_bias = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "ocean_scale", &v) == SAGE_OK) r->ocean_scale = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "haze_tint_r", &v) == SAGE_OK) r->haze_tint[0] = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "haze_tint_g", &v) == SAGE_OK) r->haze_tint[1] = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "haze_tint_b", &v) == SAGE_OK) r->haze_tint[2] = v;
    if (sage_schema_read_f32(sc, sidx, 0u, "haze_strength", &v) == SAGE_OK) r->haze_strength = v;
}

SageResult sage_sky_load_schema(SageSky* sky, const SageSchemaView* schema) {
    uint32_t sidx = 0u;
    float v = 0.0f;
    if (!sky || !schema) return SAGE_ERR_ARGUMENT;

    if (sage_schema_find_struct(schema, "TimecycleGlobal", &sidx) == SAGE_OK) {
        if (sage_schema_read_f32(schema, sidx, 0u, "cloud_base_m", &v) == SAGE_OK) sky->cloud_base_m = v;
        if (sage_schema_read_f32(schema, sidx, 0u, "cloud_top_m", &v) == SAGE_OK) sky->cloud_top_m = v;
        if (sage_schema_read_f32(schema, sidx, 0u, "mie_anisotropy", &v) == SAGE_OK) sky->mie_anisotropy = v;
        if (sage_schema_read_f32(schema, sidx, 0u, "ozone_density", &v) == SAGE_OK) sky->ozone_density = v;
        {
            float sx = 0.0f, sy = 0.0f, sz = 0.0f;
            if (sage_schema_read_f32(schema, sidx, 0u, "sun_dir_x", &sx) == SAGE_OK &&
                sage_schema_read_f32(schema, sidx, 0u, "sun_dir_y", &sy) == SAGE_OK &&
                sage_schema_read_f32(schema, sidx, 0u, "sun_dir_z", &sz) == SAGE_OK) {
                const float dir[3] = { sx, sy, sz };
                sage_sky_set_sun_dir_override(sky, dir);
            }
        }
    }

    load_preset_from_schema(schema, "WeatherClear", &sky->presets[SAGE_WEATHER_CLEAR]);
    load_preset_from_schema(schema, "WeatherPartlyCloudy", &sky->presets[SAGE_WEATHER_PARTLY_CLOUDY]);
    load_preset_from_schema(schema, "WeatherOvercast", &sky->presets[SAGE_WEATHER_OVERCAST]);
    load_preset_from_schema(schema, "WeatherRain", &sky->presets[SAGE_WEATHER_RAIN]);
    load_preset_from_schema(schema, "WeatherThunderstorm", &sky->presets[SAGE_WEATHER_THUNDERSTORM]);

    load_region_from_schema(schema, "RegionGlobal", &sky->regions[SAGE_SKY_REGION_GLOBAL]);
    load_region_from_schema(schema, "RegionUrban", &sky->regions[SAGE_SKY_REGION_URBAN]);
    load_region_from_schema(schema, "RegionCoastal", &sky->regions[SAGE_SKY_REGION_COASTAL]);

    evaluate_sky_state(sky);
    return SAGE_OK;
}

void sage_sky_set_time_of_day(SageSky* sky, float hours_0_to_24) {
    if (!sky) return;
    sky->time_of_day = fmodf(hours_0_to_24, 24.0f);
    if (sky->time_of_day < 0.0f) sky->time_of_day += 24.0f;
    evaluate_sky_state(sky);
}

void sage_sky_set_time_scale(SageSky* sky, float hours_per_second) {
    if (!sky) return;
    sky->time_scale = hours_per_second;
}

void sage_sky_set_sun_dir_override(SageSky* sky, const float toward_sun[3]) {
    if (!sky) return;
    if (!toward_sun) {
        sky->has_sun_dir_override = 0;
    } else {
        float d[3] = { toward_sun[0], toward_sun[1], toward_sun[2] };
        norm3(d);
        memcpy(sky->sun_dir_override, d, sizeof(d));
        sky->has_sun_dir_override = 1;
    }
    evaluate_sky_state(sky);
}

float sage_sky_time_of_day(const SageSky* sky) {
    return sky ? sky->state.time_of_day_hours : 12.0f;
}

void sage_sky_set_weather(SageSky* sky, SageWeatherPreset preset) {
    if (!sky || preset >= SAGE_WEATHER_PRESET_COUNT) return;
    sky->current_preset = preset;
    sky->target_preset = preset;
    sky->trans_elapsed = 0.0f;
    sky->trans_duration = 0.0f;
    sky->wetness = sky->presets[preset].wetness_target;
    evaluate_sky_state(sky);
}

void sage_sky_transition_to(SageSky* sky, SageWeatherPreset target, float duration_seconds) {
    if (!sky || target >= SAGE_WEATHER_PRESET_COUNT) return;
    if (duration_seconds <= 1e-4f) {
        sage_sky_set_weather(sky, target);
        return;
    }
    sky->target_preset = target;
    sky->trans_elapsed = 0.0f;
    sky->trans_duration = duration_seconds;
    evaluate_sky_state(sky);
}

void sage_sky_set_region(SageSky* sky, SageSkyRegion region, float blend_seconds) {
    if (!sky || region >= SAGE_SKY_REGION_COUNT) return;
    if (blend_seconds <= 1e-4f) {
        sky->prev_region = region;
        sky->active_region = region;
        sky->region_elapsed = 0.0f;
        sky->region_duration = 0.0f;
    } else {
        sky->prev_region = sky->active_region;
        sky->active_region = region;
        sky->region_elapsed = 0.0f;
        sky->region_duration = blend_seconds;
    }
    evaluate_sky_state(sky);
}

void sage_sky_modifier_clear(SageSky* sky) {
    if (!sky) return;
    sky->modifier_count = 0u;
    evaluate_sky_state(sky);
}

SageResult sage_sky_modifier_push(SageSky* sky, const SageSkyModifier* mod) {
    if (!sky || !mod) return SAGE_ERR_ARGUMENT;
    if (sky->modifier_count >= SAGE_SKY_MAX_MODIFIERS) return SAGE_ERR_LIMIT;
    sky->modifiers[sky->modifier_count++] = *mod;
    evaluate_sky_state(sky);
    return SAGE_OK;
}

void sage_sky_trigger_lightning(SageSky* sky, float azimuth_radians, float distance_m) {
    if (!sky) return;
    if (distance_m < 60.0f) distance_m = 60.0f;
    if (distance_m > 3200.0f) distance_m = 3200.0f;
    sky->lightning_pos[0] = cosf(azimuth_radians) * distance_m;
    sky->lightning_pos[1] = sky->cloud_base_m * 0.55f;
    sky->lightning_pos[2] = sinf(azimuth_radians) * distance_m;
    sky->lightning_age = 0.0f;
    sky->lightning_duration = 0.42f + 0.18f * rand01(&sky->rng);
    sky->lightning_seed = xorshift32(&sky->rng);
    /* Physical speed of sound ~343 m/s (clamped to <= 2.4s so gameplay feels responsive) */
    sky->thunder_armed = 1;
    sky->thunder_countdown = clampf(distance_m / 343.0f, 0.12f, 2.4f);
    sky->thunder_pending_intensity = clampf(1.0f - (distance_m / 3600.0f), 0.25f, 1.0f);
    evaluate_sky_state(sky);
}

void sage_sky_update(SageSky* sky, float delta_seconds) {
    float dt;
    float wetness_target;
    float lightning_rate;

    if (!sky) return;
    dt = clampf(delta_seconds, 0.0f, 0.5f);
    sky->elapsed_s += dt;
    sky->state.thunder_triggered = 0;
    sky->state.thunder_intensity = 0.0f;

    /* Advance 24h clock */
    if (fabsf(sky->time_scale) > 1e-6f) {
        sky->time_of_day = fmodf(sky->time_of_day + sky->time_scale * dt, 24.0f);
        if (sky->time_of_day < 0.0f) sky->time_of_day += 24.0f;
    }

    /* Advance preset transition */
    if (sky->current_preset != sky->target_preset) {
        sky->trans_elapsed += dt;
        if (sky->trans_elapsed >= sky->trans_duration) {
            sky->current_preset = sky->target_preset;
            sky->trans_elapsed = 0.0f;
            sky->trans_duration = 0.0f;
        }
    }

    /* Advance region blend */
    if (sky->prev_region != sky->active_region) {
        sky->region_elapsed += dt;
        if (sky->region_elapsed >= sky->region_duration) {
            sky->prev_region = sky->active_region;
            sky->region_elapsed = 0.0f;
            sky->region_duration = 0.0f;
        }
    }

    /* Advect clouds along wind vector */
    {
        float speed = sky->state.wind_speed_mps +
                      sky->state.wind_gust_mps * (0.5f + 0.5f * sinf(sky->elapsed_s * 0.65f));
        sky->cloud_offset[0] += sky->state.wind_dir[0] * speed * dt * 14.0f;
        sky->cloud_offset[1] += sky->state.wind_dir[1] * speed * dt * 14.0f;
        sky->cloud_offset[0] = fmodf(sky->cloud_offset[0], 65536.0f);
        sky->cloud_offset[1] = fmodf(sky->cloud_offset[1], 65536.0f);
    }

    /* Smoothly integrate surface wetness (rises quickly in rain, dries gently after) */
    wetness_target = (sky->current_preset == sky->target_preset)
                         ? sky->presets[sky->current_preset].wetness_target
                         : lerpf(sky->presets[sky->current_preset].wetness_target,
                                 sky->presets[sky->target_preset].wetness_target,
                                 sky->state.transition_alpha);
    {
        float rate = (wetness_target > sky->wetness) ? 0.35f : 0.08f;
        sky->wetness += (wetness_target - sky->wetness) * clampf(rate * dt, 0.0f, 1.0f);
        sky->wetness = clampf(sky->wetness, 0.0f, 1.0f);
    }

    /* Advance active lightning flash */
    if (sky->lightning_duration > 0.0f) {
        sky->lightning_age += dt;
        if (sky->lightning_age >= sky->lightning_duration) {
            sky->lightning_duration = 0.0f;
            sky->lightning_age = 0.0f;
        }
    }

    /* Automatic storm lightning scheduling */
    lightning_rate = (sky->current_preset == sky->target_preset)
                         ? sky->presets[sky->current_preset].lightning_rate_hz
                         : lerpf(sky->presets[sky->current_preset].lightning_rate_hz,
                                 sky->presets[sky->target_preset].lightning_rate_hz,
                                 sky->state.transition_alpha);
    if (lightning_rate > 0.005f) {
        sky->lightning_timer -= dt * lightning_rate;
        if (sky->lightning_timer <= 0.0f) {
            float az = rand01(&sky->rng) * SAGE_SKY_TAU;
            float dist = 260.0f + rand01(&sky->rng) * 1400.0f;
            sage_sky_trigger_lightning(sky, az, dist);
            sky->lightning_timer = 0.55f + rand01(&sky->rng) * 1.15f;
        }
    }

    /* Speed-of-sound thunder arrival */
    if (sky->thunder_armed) {
        sky->thunder_countdown -= dt;
        if (sky->thunder_countdown <= 0.0f) {
            sky->thunder_armed = 0;
            sky->state.thunder_triggered = 1;
            sky->state.thunder_intensity = sky->thunder_pending_intensity;
        }
    }

    evaluate_sky_state(sky);
}

const SageWeatherState* sage_sky_state(const SageSky* sky) {
    return sky ? &sky->state : NULL;
}

const char* sage_sky_preset_name(SageWeatherPreset preset) {
    switch (preset) {
        case SAGE_WEATHER_CLEAR:         return "Clear";
        case SAGE_WEATHER_PARTLY_CLOUDY: return "Partly Cloudy";
        case SAGE_WEATHER_OVERCAST:      return "Overcast";
        case SAGE_WEATHER_RAIN:          return "Rain";
        case SAGE_WEATHER_THUNDERSTORM:  return "Thunderstorm";
        default:                         return "Unknown";
    }
}

const char* sage_sky_region_name(SageSkyRegion region) {
    switch (region) {
        case SAGE_SKY_REGION_GLOBAL:  return "GLOBAL";
        case SAGE_SKY_REGION_URBAN:   return "URBAN";
        case SAGE_SKY_REGION_COASTAL: return "COASTAL";
        default:                      return "GLOBAL";
    }
}

float sage_sky_friction_for_surface(const SageSky* sky, float dry_friction) {
    if (!sky) return dry_friction;
    return dry_friction * sky->state.surface_friction_scale;
}

void sage_sky_apply_audio(const SageSky* sky,
                          SageAudioMixer* mixer,
                          SageAudioStem wind_stem,
                          SageAudioStem rain_stem,
                          SageAudioParameter storm_param,
                          SageAudioEvent thunder_event) {
    const SageWeatherState* st;
    float wind_gain, rain_gain;

    if (!sky || !mixer) return;
    st = &sky->state;

    wind_gain = clampf((st->wind_speed_mps - 2.0f) / 18.0f, 0.04f, 0.85f);
    rain_gain = clampf(st->rain_intensity * 0.90f, 0.0f, 0.90f);

    if (wind_stem != 0u) {
        (void)sage_audio_stem_fade(mixer, wind_stem, wind_gain, 0.25f);
    }
    if (rain_stem != 0u) {
        (void)sage_audio_stem_fade(mixer, rain_stem, rain_gain, 0.25f);
    }
    if (storm_param != 0u) {
        (void)sage_audio_parameter_fade(mixer, storm_param, st->storm_intensity, 0.25f);
    }
    if (thunder_event != 0u && st->thunder_triggered) {
        (void)sage_audio_event_emit(mixer, thunder_event, st->thunder_intensity);
    }
}

/* =========================================================================
 * Tileable 3D Value/Worley v1 and Gradient Perlin/Worley v2 Noise Atlas & CloudMapA/CloudMapB Bakers
 * (Pure C99, inspired by sumi_noise.h stateless hashing + Schneider/Hillaire)
 * =========================================================================*/
static uint32_t hash3u(int x, int y, int z, uint32_t seed) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u +
                 (uint32_t)z * 2147483647u + seed * 1597334677u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

static float hash3f(int x, int y, int z, uint32_t seed) {
    return (float)(hash3u(x, y, z, seed) & 0xFFFFu) / 65535.0f;
}

static int wrap_i(int v, int period) {
    int r = v % period;
    return r < 0 ? r + period : r;
}

static float tileable_value3(float x, float y, float z, int period, uint32_t seed) {
    float px = x * (float)period;
    float py = y * (float)period;
    float pz = z * (float)period;
    int ix = (int)floorf(px), iy = (int)floorf(py), iz = (int)floorf(pz);
    float fx = px - (float)ix, fy = py - (float)iy, fz = pz - (float)iz;
    float ux = fx * fx * (3.0f - 2.0f * fx);
    float uy = fy * fy * (3.0f - 2.0f * fy);
    float uz = fz * fz * (3.0f - 2.0f * fz);
    int x0 = wrap_i(ix, period), x1 = wrap_i(ix + 1, period);
    int y0 = wrap_i(iy, period), y1 = wrap_i(iy + 1, period);
    int z0 = wrap_i(iz, period), z1 = wrap_i(iz + 1, period);

    float c000 = hash3f(x0, y0, z0, seed);
    float c100 = hash3f(x1, y0, z0, seed);
    float c010 = hash3f(x0, y1, z0, seed);
    float c110 = hash3f(x1, y1, z0, seed);
    float c001 = hash3f(x0, y0, z1, seed);
    float c101 = hash3f(x1, y0, z1, seed);
    float c011 = hash3f(x0, y1, z1, seed);
    float c111 = hash3f(x1, y1, z1, seed);

    float c00 = lerpf(c000, c100, ux);
    float c10 = lerpf(c010, c110, ux);
    float c01 = lerpf(c001, c101, ux);
    float c11 = lerpf(c011, c111, ux);
    return lerpf(lerpf(c00, c10, uy), lerpf(c01, c11, uy), uz);
}

static float tileable_worley3(float x, float y, float z, int cells, uint32_t seed) {
    float px = x * (float)cells;
    float py = y * (float)cells;
    float pz = z * (float)cells;
    int ix = (int)floorf(px), iy = (int)floorf(py), iz = (int)floorf(pz);
    float fx = px - (float)ix, fy = py - (float)iy, fz = pz - (float)iz;
    float min_d2 = 4.0f;
    int dx, dy, dz;

    for (dz = -1; dz <= 1; ++dz) {
        for (dy = -1; dy <= 1; ++dy) {
            for (dx = -1; dx <= 1; ++dx) {
                int cx = wrap_i(ix + dx, cells);
                int cy = wrap_i(iy + dy, cells);
                int cz = wrap_i(iz + dz, cells);
                uint32_t h = hash3u(cx, cy, cz, seed);
                float jx = (float)(h & 255u) / 255.0f;
                float jy = (float)((h >> 8) & 255u) / 255.0f;
                float jz = (float)((h >> 16) & 255u) / 255.0f;
                float rx = (float)dx + jx - fx;
                float ry = (float)dy + jy - fy;
                float rz = (float)dz + jz - fz;
                float d2 = rx * rx + ry * ry + rz * rz;
                if (d2 < min_d2) min_d2 = d2;
            }
        }
    }
    return clampf(1.0f - sqrtf(min_d2), 0.0f, 1.0f);
}

SageResult sage_sky_bake_noise_atlas_recipe(uint8_t* out_rgba_256x256, uint32_t seed, SageFieldRecipe recipe) {
    /* 32x32x32 tileable 3D volume packed into 8x4 slices in a 256x256 RGBA8 atlas */
    const int N = 32;
    int x, y, z;
    if (!out_rgba_256x256 || (recipe != SAGE_FIELD_VALUE_WORLEY_V1 && recipe != SAGE_FIELD_GRADIENT_PERLIN_V2)) return SAGE_ERR_ARGUMENT;

    for (z = 0; z < N; ++z) {
        int tile_x = (z & 7) * N;
        int tile_y = (z >> 3) * N;
        float fz = ((float)z + 0.5f) / (float)N;
        for (y = 0; y < N; ++y) {
            float fy = ((float)y + 0.5f) / (float)N;
            for (x = 0; x < N; ++x) {
                float fx = ((float)x + 0.5f) / (float)N;
                float p_fbm = 0.55f * tileable_value3(fx, fy, fz, 4, seed + 1u) +
                              0.30f * tileable_value3(fx, fy, fz, 8, seed + 2u) +
                              0.15f * tileable_value3(fx, fy, fz, 16, seed + 3u);
                if (recipe == SAGE_FIELD_GRADIENT_PERLIN_V2) {
                    const uint32_t periods[3]={4,8,16};
                    const float weights[3]={.55f,.30f,.15f};
                    p_fbm=0;
                    for (int octave=0;octave<3;++octave) {
                        float p[3]={fx*periods[octave],fy*periods[octave],fz*periods[octave]},value;
                        (void)sage_field_perlin(seed+1u+(uint32_t)octave,periods[octave],p,&value,NULL);
                        p_fbm+=weights[octave]*(.5f+.5f*value);
                    }
                }
                float w0 = tileable_worley3(fx, fy, fz, 4, seed + 11u);
                float w1 = tileable_worley3(fx, fy, fz, 8, seed + 23u);
                float w2 = tileable_worley3(fx, fy, fz, 16, seed + 37u);
                /* Versioned base in R; existing Worley detail in G/B/A. */
                float pw = clampf(lerpf(p_fbm, w0, 0.42f) * 1.15f, 0.0f, 1.0f);
                size_t idx = ((size_t)(tile_y + y) * SAGE_SKY_NOISE_ATLAS_SIZE +
                              (size_t)(tile_x + x)) * 4u;
                out_rgba_256x256[idx + 0u] = (uint8_t)(pw * 255.0f + 0.5f);
                out_rgba_256x256[idx + 1u] = (uint8_t)(w0 * 255.0f + 0.5f);
                out_rgba_256x256[idx + 2u] = (uint8_t)(w1 * 255.0f + 0.5f);
                out_rgba_256x256[idx + 3u] = (uint8_t)(w2 * 255.0f + 0.5f);
            }
        }
    }
    return SAGE_OK;
}

void sage_sky_bake_noise_atlas(uint8_t *out, uint32_t seed) {
    (void)sage_sky_bake_noise_atlas_recipe(out, seed, SAGE_FIELD_VALUE_WORLEY_V1);
}

void sage_sky_bake_cloud_map(uint8_t* out_rgba_128x128, uint32_t seed) {
    const int N = (int)SAGE_SKY_CLOUD_MAP_SIZE;
    int x, y;
    if (!out_rgba_128x128) return;

    for (y = 0; y < N; ++y) {
        float fy = ((float)y + 0.5f) / (float)N;
        for (x = 0; x < N; ++x) {
            float fx = ((float)x + 0.5f) / (float)N;
            /* CloudMapA: broad cumulus banks */
            float map_a = 0.55f * tileable_value3(fx, fy, 0.13f, 3, seed + 101u) +
                          0.30f * tileable_value3(fx, fy, 0.27f, 6, seed + 102u) +
                          0.15f * tileable_worley3(fx, fy, 0.41f, 6, seed + 103u);
            /* CloudMapB: high wispy cirrus / storm anvil layer */
            float map_b = 0.50f * tileable_value3(fx * 1.0f, fy, 0.63f, 4, seed + 201u) +
                          0.35f * tileable_value3(fx, fy, 0.77f, 8, seed + 202u) +
                          0.15f * tileable_value3(fx, fy, 0.91f, 16, seed + 203u);
            /* Storm cell mask (concentrated cumulonimbus towers) */
            float storm_cell = smoothstepf((map_a * 0.7f + map_b * 0.3f - 0.38f) * 2.4f);
            /* Cloud top height modulation */
            float top_mod = clampf(0.45f + 0.55f * map_a, 0.0f, 1.0f);

            size_t idx = ((size_t)y * (size_t)N + (size_t)x) * 4u;
            out_rgba_128x128[idx + 0u] = (uint8_t)(clampf(map_a, 0.0f, 1.0f) * 255.0f + 0.5f);
            out_rgba_128x128[idx + 1u] = (uint8_t)(clampf(map_b, 0.0f, 1.0f) * 255.0f + 0.5f);
            out_rgba_128x128[idx + 2u] = (uint8_t)(clampf(storm_cell, 0.0f, 1.0f) * 255.0f + 0.5f);
            out_rgba_128x128[idx + 3u] = (uint8_t)(clampf(top_mod, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
}

/* =========================================================================
 * S5 deterministic tick snapshots (full simulation state; allocator stays).
 * =========================================================================*/
#include <stddef.h>
#include "sage/sage_platform.h"

#define SAGE_SKY_SNAP_MAGIC "SAGESKY1"
#define SAGE_SKY_SNAP_VERSION 1u
#define SAGE_SKY_SNAP_OFFSET offsetof(SageSky, rng)
#define SAGE_SKY_SNAP_BYTES (sizeof(SageSky) - SAGE_SKY_SNAP_OFFSET)

SageResult sage_sky_snapshot(const SageSky* sky,
                             const SageAllocator* allocator,
                             uint8_t** out_bytes, size_t* out_size) {
    size_t total = 8u + 4u + 4u + SAGE_SKY_SNAP_BYTES;
    uint8_t* buf;
    uint32_t version = SAGE_SKY_SNAP_VERSION;
    uint32_t payload = (uint32_t)SAGE_SKY_SNAP_BYTES;

    if (!sky || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL;
    *out_size = 0u;
    buf = (uint8_t*)sage_alloc(allocator, total);
    if (!buf) return SAGE_ERR_NOMEM;
    memcpy(buf, SAGE_SKY_SNAP_MAGIC, 8u);
    memcpy(buf + 8u, &version, 4u);
    memcpy(buf + 12u, &payload, 4u);
    memcpy(buf + 16u, (const uint8_t*)sky + SAGE_SKY_SNAP_OFFSET, SAGE_SKY_SNAP_BYTES);
    *out_bytes = buf;
    *out_size = total;
    return SAGE_OK;
}

SageResult sage_sky_restore(SageSky* sky, const uint8_t* bytes, size_t size) {
    uint32_t version = 0u;
    uint32_t payload = 0u;
    if (!sky || !bytes) return SAGE_ERR_ARGUMENT;
    if (size != 16u + SAGE_SKY_SNAP_BYTES || memcmp(bytes, SAGE_SKY_SNAP_MAGIC, 8u) != 0)
        return SAGE_ERR_ARGUMENT;
    memcpy(&version, bytes + 8u, 4u);
    memcpy(&payload, bytes + 12u, 4u);
    if (version != SAGE_SKY_SNAP_VERSION || payload != SAGE_SKY_SNAP_BYTES)
        return SAGE_ERR_ARGUMENT;
    memcpy((uint8_t*)sky + SAGE_SKY_SNAP_OFFSET, bytes + 16u, SAGE_SKY_SNAP_BYTES);
    return SAGE_OK;
}
