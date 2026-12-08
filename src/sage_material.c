/*
 * SAGE M14 Unified Physically Based Material System & BSDF Core (sage_material).
 *
 * Pure ISO C99, zero OS / SDL / fopen / C++ runtime dependencies (relibc / KUMO
 * safe, passes sage_boundary_check). Zero mutable global state (fully thread-safe
 * across sage_jobs worker threads).
 */
#include "sage/sage_material.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <math.h>
#include <string.h>

/* C99 compile-time layout assertions (no C11 _Static_assert required). */
typedef char sage_assert_mat_gpu_256[(sizeof(SageMaterialGpu) == 256u) ? 1 : -1];
typedef char sage_assert_mat_hdr_32[(sizeof(SageMaterialBlobHeader) == 32u) ? 1 : -1];

#define MAT_PI      3.14159265358979323846f
#define MAT_INV_PI  0.31830988618379067154f
#define MAT_TWO_PI  6.28318530717958647692f
#define MAT_INV_4PI 0.07957747154594766788f
#define MAT_EPS     1e-6f

/* =========================================================================
 * Internal Scalar & Vector Helpers
 * =========================================================================*/
static float clampf(float x, float lo, float hi) {
    if (x != x) return lo; /* NaN guard */
    return x < lo ? lo : (x > hi ? hi : x);
}

static float sanitize_finite(float x, float fallback) {
    return isfinite(x) ? x : fallback;
}

static float maxf(float a, float b) { return a > b ? a : b; }
static float minf(float a, float b) { return a < b ? a : b; }
static float max3f(const float c[3]) { return maxf(c[0], maxf(c[1], c[2])); }
static float lumaf(const float c[3]) {
    return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
}
static float lerpf(float a, float b, float t) { return a + (b - a) * t; }

static float v3_dot(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void v3_cross(const float a[3], const float b[3], float o[3]) {
    float x = a[1] * b[2] - a[2] * b[1];
    float y = a[2] * b[0] - a[0] * b[2];
    float z = a[0] * b[1] - a[1] * b[0];
    o[0] = x; o[1] = y; o[2] = z;
}

static int v3_normalize(const float a[3], float o[3]) {
    float len2 = v3_dot(a, a);
    if (!isfinite(len2) || len2 <= 1e-12f) {
        o[0] = 0.0f; o[1] = 0.0f; o[2] = 1.0f;
        return 0;
    }
    {
        float inv = 1.0f / sqrtf(len2);
        o[0] = a[0] * inv;
        o[1] = a[1] * inv;
        o[2] = a[2] * inv;
    }
    return 1;
}

static void set_rgb(float dst[3], float r, float g, float b) {
    dst[0] = r; dst[1] = g; dst[2] = b;
}

static void copy_name(char dst[SAGE_MATERIAL_NAME_CAPACITY], const char* src) {
    size_t i = 0u;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (i + 1u < SAGE_MATERIAL_NAME_CAPACITY && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

/* Self-contained stateless IEEE 802.3 CRC32 (no global table init race). */
static uint32_t mat_crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    for (i = 0u; i < size; ++i) {
        uint32_t bit;
        crc ^= (uint32_t)data[i];
        for (bit = 0u; bit < 8u; ++bit) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1u) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint64_t mat_hash_name(const char* name) {
    if (!name || name[0] == '\0') return 0u;
    return (uint64_t)XXH64(name, strlen(name), 0x5A6E14A700000001ULL);
}

/* Little-endian encoding/decoding helpers for portable SAGEMTL1 blobs. */
static void wr_u32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void wr_u64(uint8_t* p, uint64_t v) {
    wr_u32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr_u32(p + 4, (uint32_t)(v >> 32u));
}

static void wr_f32(uint8_t* p, float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    wr_u32(p, u);
}

static uint32_t rd_u32(const uint8_t* p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static uint64_t rd_u64(const uint8_t* p) {
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32u);
}

static float rd_f32(const uint8_t* p) {
    uint32_t u = rd_u32(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

/* =========================================================================
 * Precomputed Static Const 16x16 Height-Correlated Smith GGX Albedo LUT
 *
 * Indexed as [rough_idx][mu_idx] where alpha = roughness^2, mu = |w.z| in [0,1].
 * Generated via 4096-sample Van der Corput VNDF quadrature against our exact
 * height-correlated Smith G2(wo, wi) = 1 / (1 + Lambda(wo) + Lambda(wi)).
 * kGgxEAvg[r] integrates the exact piecewise-linear LUT row: 2 * int E*mu dmu.
 * =========================================================================*/
static const float kGgxE[SAGE_BSDF_GGX_LUT_SIZE][SAGE_BSDF_GGX_LUT_SIZE] = {
    { 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f },
    { 0.92460f, 0.99747f, 0.99947f, 0.99988f, 0.99993f, 0.99996f, 0.99997f, 0.99998f, 0.99999f, 0.99999f, 0.99999f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f },
    { 0.97726f, 0.96037f, 0.98914f, 0.99535f, 0.99726f, 0.99842f, 0.99900f, 0.99919f, 0.99929f, 0.99936f, 0.99963f, 0.99968f, 0.99970f, 0.99972f, 0.99974f, 0.99975f },
    { 0.98937f, 0.90075f, 0.95104f, 0.97499f, 0.98530f, 0.99031f, 0.99322f, 0.99475f, 0.99587f, 0.99655f, 0.99694f, 0.99739f, 0.99772f, 0.99786f, 0.99812f, 0.99824f },
    { 0.99347f, 0.88863f, 0.90458f, 0.93525f, 0.95654f, 0.96968f, 0.97764f, 0.98284f, 0.98624f, 0.98855f, 0.99031f, 0.99147f, 0.99237f, 0.99328f, 0.99388f, 0.99433f },
    { 0.99505f, 0.90023f, 0.88088f, 0.89551f, 0.91631f, 0.93434f, 0.94800f, 0.95810f, 0.96563f, 0.97103f, 0.97512f, 0.97817f, 0.98063f, 0.98252f, 0.98409f, 0.98533f },
    { 0.99552f, 0.91175f, 0.87512f, 0.86976f, 0.87921f, 0.89343f, 0.90787f, 0.92072f, 0.93151f, 0.94041f, 0.94754f, 0.95335f, 0.95804f, 0.96193f, 0.96507f, 0.96770f },
    { 0.99551f, 0.91705f, 0.87383f, 0.85448f, 0.85076f, 0.85582f, 0.86512f, 0.87595f, 0.88688f, 0.89704f, 0.90627f, 0.91438f, 0.92139f, 0.92745f, 0.93268f, 0.93717f },
    { 0.99512f, 0.91634f, 0.86931f, 0.84159f, 0.82737f, 0.82260f, 0.82393f, 0.82902f, 0.83630f, 0.84457f, 0.85315f, 0.86152f, 0.86949f, 0.87691f, 0.88374f, 0.88995f },
    { 0.99449f, 0.91054f, 0.85958f, 0.82576f, 0.80380f, 0.79059f, 0.78388f, 0.78183f, 0.78309f, 0.78673f, 0.79184f, 0.79786f, 0.80439f, 0.81118f, 0.81793f, 0.82453f },
    { 0.99366f, 0.90068f, 0.84439f, 0.80504f, 0.77673f, 0.75660f, 0.74268f, 0.73357f, 0.72822f, 0.72580f, 0.72561f, 0.72715f, 0.72994f, 0.73367f, 0.73809f, 0.74296f },
    { 0.99265f, 0.88762f, 0.82443f, 0.77916f, 0.74506f, 0.71882f, 0.69863f, 0.68318f, 0.67151f, 0.66290f, 0.65680f, 0.65278f, 0.65045f, 0.64949f, 0.64965f, 0.65076f },
    { 0.99151f, 0.87204f, 0.80070f, 0.74893f, 0.70897f, 0.67709f, 0.65133f, 0.63031f, 0.61299f, 0.59879f, 0.58711f, 0.57758f, 0.56990f, 0.56373f, 0.55887f, 0.55517f },
    { 0.99025f, 0.85448f, 0.77387f, 0.71517f, 0.66937f, 0.63222f, 0.60146f, 0.57550f, 0.55349f, 0.53452f, 0.51819f, 0.50395f, 0.49158f, 0.48078f, 0.47133f, 0.46306f },
    { 0.98888f, 0.83533f, 0.74498f, 0.67911f, 0.62750f, 0.58535f, 0.55014f, 0.52012f, 0.49424f, 0.47160f, 0.45164f, 0.43395f, 0.41812f, 0.40388f, 0.39105f, 0.37941f },
    { 0.98742f, 0.81515f, 0.71468f, 0.64163f, 0.58450f, 0.53795f, 0.49888f, 0.46558f, 0.43675f, 0.41149f, 0.38913f, 0.36918f, 0.35126f, 0.33506f, 0.32030f, 0.30685f }
};

static const float kGgxEAvg[SAGE_BSDF_GGX_LUT_SIZE] = {
    1.00000f, 0.99984f, 0.99875f, 0.99399f, 0.98411f, 0.96680f, 0.94045f, 0.90428f,
    0.85820f, 0.80314f, 0.74082f, 0.67369f, 0.60451f, 0.53597f, 0.47039f, 0.40950f
};

/* =========================================================================
 * Defaults, Built-In Presets & Sanitization
 * =========================================================================*/
SageMaterialDesc sage_material_desc_default(void) {
    SageMaterialDesc m;
    memset(&m, 0, sizeof(m));
    copy_name(m.name, "default_clay");

    set_rgb(m.base_color, 0.72f, 0.71f, 0.68f);
    m.base_weight = 1.0f;
    m.metallic = 0.0f;
    m.roughness = 0.55f;
    m.diffuse_roughness = 0.0f;
    m.anisotropy = 0.0f;
    m.anisotropy_rotation = 0.0f;
    m.ior = 1.5f;
    m.specular_ior_level = 1.0f;
    set_rgb(m.specular_tint, 1.0f, 1.0f, 1.0f);
    set_rgb(m.f82_tint, 1.0f, 1.0f, 1.0f);

    m.coat_weight = 0.0f;
    m.coat_roughness = 0.08f;
    m.coat_ior = 1.5f;
    set_rgb(m.coat_tint, 1.0f, 1.0f, 1.0f);

    m.sheen_weight = 0.0f;
    m.sheen_roughness = 0.5f;
    set_rgb(m.sheen_color, 1.0f, 1.0f, 1.0f);

    m.iridescence = 0.0f;
    m.iridescence_ior = 1.3f;
    m.iridescence_thickness_nm = 380.0f;

    m.transmission = 0.0f;
    m.transmission_roughness = -1.0f; /* Linked to base roughness */
    set_rgb(m.attenuation_color, 1.0f, 1.0f, 1.0f);
    m.attenuation_distance_m = 0.0f;  /* Infinite / no Beer-Lambert absorption */
    m.dispersion = 0.0f;

    m.subsurface_weight = 0.0f;
    set_rgb(m.subsurface_color, 0.8f, 0.6f, 0.5f);
    set_rgb(m.subsurface_radius_m, 0.01f, 0.005f, 0.003f);
    m.subsurface_scale_m = 1.0f;
    m.subsurface_anisotropy = 0.0f;

    set_rgb(m.emissive_color, 0.0f, 0.0f, 0.0f);
    m.emissive_strength = 0.0f;
    m.opacity = 1.0f;
    m.alpha_cutoff = 0.0f;
    m.ao = 1.0f;
    m.shading_flags = SAGE_MAT_FLAG_MULTISCATTER;

    m.normal_scale = 1.0f;
    m.uv_scale[0] = 1.0f; m.uv_scale[1] = 1.0f;
    m.uv_offset[0] = 0.0f; m.uv_offset[1] = 0.0f;

    m.density_kg_m3 = 1800.0f;
    m.friction_static = 0.65f;
    m.friction_dynamic = 0.58f;
    m.restitution = 0.15f;
    m.wetness_porosity = 0.55f;
    m.audio_material_tag = 1u;
    m.acoustic_absorption = 0.25f;
    return m;
}

const char* sage_material_preset_name(SageMaterialPreset preset) {
    static const char* const kNames[SAGE_MAT_PRESET_COUNT] = {
        "default_clay",
        "plaster",
        "brushed_aluminum",
        "polished_gold",
        "copper",
        "chrome",
        "asphalt",
        "cobblestone",
        "oak_wood",
        "clear_glass",
        "frosted_glass",
        "diamond",
        "water",
        "car_paint",
        "velvet",
        "human_skin",
        "wax",
        "jade",
        "soap_bubble",
        "emissive_neon"
    };
    if ((uint32_t)preset >= (uint32_t)SAGE_MAT_PRESET_COUNT) return "unknown";
    return kNames[(uint32_t)preset];
}

static int ascii_strcasecmp(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

int sage_material_preset_from_name(const char* name, SageMaterialPreset* out_preset) {
    uint32_t i;
    if (!name || !name[0]) return 0;
    for (i = 0u; i < (uint32_t)SAGE_MAT_PRESET_COUNT; ++i) {
        if (ascii_strcasecmp(name, sage_material_preset_name((SageMaterialPreset)i))) {
            if (out_preset) *out_preset = (SageMaterialPreset)i;
            return 1;
        }
    }
    return 0;
}

SageMaterialDesc sage_material_preset(SageMaterialPreset preset) {
    SageMaterialDesc m = sage_material_desc_default();
    copy_name(m.name, sage_material_preset_name(preset));

    switch (preset) {
        case SAGE_MAT_PRESET_DEFAULT_CLAY:
            set_rgb(m.base_color, 0.66f, 0.62f, 0.58f);
            m.roughness = 0.72f;
            m.diffuse_roughness = 0.45f;
            m.specular_ior_level = 0.35f;
            m.density_kg_m3 = 1900.0f;
            m.friction_static = 0.70f; m.friction_dynamic = 0.62f;
            m.restitution = 0.12f; m.wetness_porosity = 0.65f;
            m.audio_material_tag = 1u; m.acoustic_absorption = 0.30f;
            break;

        case SAGE_MAT_PRESET_PLASTER:
            set_rgb(m.base_color, 0.84f, 0.82f, 0.78f);
            m.roughness = 0.88f;
            m.diffuse_roughness = 0.65f;
            m.specular_ior_level = 0.25f;
            m.density_kg_m3 = 1600.0f;
            m.friction_static = 0.72f; m.friction_dynamic = 0.65f;
            m.restitution = 0.10f; m.wetness_porosity = 0.80f;
            m.audio_material_tag = 2u; m.acoustic_absorption = 0.35f;
            break;

        case SAGE_MAT_PRESET_BRUSHED_ALUMINUM:
            set_rgb(m.base_color, 0.91f, 0.92f, 0.92f);
            set_rgb(m.f82_tint, 0.96f, 0.97f, 0.98f);
            m.metallic = 1.0f;
            m.roughness = 0.28f;
            m.anisotropy = 0.75f;
            m.density_kg_m3 = 2700.0f;
            m.friction_static = 0.42f; m.friction_dynamic = 0.34f;
            m.restitution = 0.35f; m.wetness_porosity = 0.05f;
            m.audio_material_tag = 3u; m.acoustic_absorption = 0.08f;
            break;

        case SAGE_MAT_PRESET_POLISHED_GOLD:
            set_rgb(m.base_color, 0.98f, 0.78f, 0.34f);
            set_rgb(m.f82_tint, 0.99f, 0.94f, 0.76f);
            m.metallic = 1.0f;
            m.roughness = 0.12f;
            m.density_kg_m3 = 19300.0f;
            m.friction_static = 0.38f; m.friction_dynamic = 0.30f;
            m.restitution = 0.32f; m.wetness_porosity = 0.0f;
            m.audio_material_tag = 3u; m.acoustic_absorption = 0.05f;
            break;

        case SAGE_MAT_PRESET_COPPER:
            set_rgb(m.base_color, 0.95f, 0.64f, 0.54f);
            set_rgb(m.f82_tint, 0.99f, 0.88f, 0.81f);
            m.metallic = 1.0f;
            m.roughness = 0.20f;
            m.density_kg_m3 = 8960.0f;
            m.friction_static = 0.45f; m.friction_dynamic = 0.36f;
            m.restitution = 0.30f; m.wetness_porosity = 0.05f;
            m.audio_material_tag = 3u; m.acoustic_absorption = 0.06f;
            break;

        case SAGE_MAT_PRESET_CHROME:
            set_rgb(m.base_color, 0.55f, 0.56f, 0.56f);
            set_rgb(m.f82_tint, 0.92f, 0.94f, 0.95f);
            m.metallic = 1.0f;
            m.roughness = 0.04f;
            m.density_kg_m3 = 7190.0f;
            m.friction_static = 0.28f; m.friction_dynamic = 0.22f;
            m.restitution = 0.42f; m.wetness_porosity = 0.0f;
            m.audio_material_tag = 3u; m.acoustic_absorption = 0.04f;
            break;

        case SAGE_MAT_PRESET_ASPHALT:
            set_rgb(m.base_color, 0.11f, 0.11f, 0.12f);
            m.roughness = 0.82f;
            m.diffuse_roughness = 0.70f;
            m.specular_ior_level = 0.45f;
            m.density_kg_m3 = 2360.0f;
            m.friction_static = 0.92f; m.friction_dynamic = 0.84f;
            m.restitution = 0.08f; m.wetness_porosity = 0.90f;
            m.audio_material_tag = 4u; m.acoustic_absorption = 0.28f;
            break;

        case SAGE_MAT_PRESET_COBBLESTONE:
            set_rgb(m.base_color, 0.24f, 0.23f, 0.21f);
            m.roughness = 0.68f;
            m.diffuse_roughness = 0.55f;
            m.specular_ior_level = 0.55f;
            m.density_kg_m3 = 2600.0f;
            m.friction_static = 0.82f; m.friction_dynamic = 0.74f;
            m.restitution = 0.14f; m.wetness_porosity = 0.75f;
            m.audio_material_tag = 4u; m.acoustic_absorption = 0.18f;
            break;

        case SAGE_MAT_PRESET_OAK_WOOD:
            set_rgb(m.base_color, 0.36f, 0.22f, 0.11f);
            m.roughness = 0.54f;
            m.diffuse_roughness = 0.35f;
            m.anisotropy = 0.25f;
            m.coat_weight = 0.18f;
            m.coat_roughness = 0.30f;
            m.density_kg_m3 = 740.0f;
            m.friction_static = 0.62f; m.friction_dynamic = 0.50f;
            m.restitution = 0.24f; m.wetness_porosity = 0.60f;
            m.audio_material_tag = 5u; m.acoustic_absorption = 0.32f;
            break;

        case SAGE_MAT_PRESET_CLEAR_GLASS:
            set_rgb(m.base_color, 0.98f, 0.99f, 0.98f);
            m.roughness = 0.01f;
            m.ior = 1.52f; /* Crown glass */
            m.transmission = 1.0f;
            set_rgb(m.attenuation_color, 0.94f, 0.99f, 0.96f);
            m.attenuation_distance_m = 1.5f;
            m.dispersion = 0.34f; /* Abbe ~59 -> 20/59 */
            m.density_kg_m3 = 2500.0f;
            m.friction_static = 0.40f; m.friction_dynamic = 0.28f;
            m.restitution = 0.45f; m.wetness_porosity = 0.0f;
            m.audio_material_tag = 6u; m.acoustic_absorption = 0.06f;
            break;

        case SAGE_MAT_PRESET_FROSTED_GLASS:
            set_rgb(m.base_color, 0.95f, 0.97f, 0.98f);
            m.roughness = 0.32f;
            m.ior = 1.52f;
            m.transmission = 1.0f;
            set_rgb(m.attenuation_color, 0.90f, 0.95f, 0.96f);
            m.attenuation_distance_m = 0.8f;
            m.density_kg_m3 = 2500.0f;
            m.friction_static = 0.52f; m.friction_dynamic = 0.42f;
            m.restitution = 0.40f; m.wetness_porosity = 0.10f;
            m.audio_material_tag = 6u; m.acoustic_absorption = 0.08f;
            break;

        case SAGE_MAT_PRESET_DIAMOND:
            set_rgb(m.base_color, 0.99f, 0.99f, 1.0f);
            m.roughness = 0.005f;
            m.ior = 2.417f;
            m.transmission = 1.0f;
            m.dispersion = 0.36f; /* High refractive spread (Abbe 55.3, dn=0.044) */
            set_rgb(m.attenuation_color, 0.99f, 0.99f, 1.0f);
            m.attenuation_distance_m = 5.0f;
            m.density_kg_m3 = 3515.0f;
            m.friction_static = 0.15f; m.friction_dynamic = 0.10f;
            m.restitution = 0.60f; m.wetness_porosity = 0.0f;
            m.audio_material_tag = 6u; m.acoustic_absorption = 0.02f;
            break;

        case SAGE_MAT_PRESET_WATER:
            set_rgb(m.base_color, 0.98f, 1.0f, 1.0f);
            m.roughness = 0.01f;
            m.ior = 1.333f;
            m.transmission = 1.0f;
            set_rgb(m.attenuation_color, 0.62f, 0.91f, 0.96f);
            m.attenuation_distance_m = 2.5f;
            m.dispersion = 0.36f;
            m.density_kg_m3 = 998.0f;
            m.friction_static = 0.02f; m.friction_dynamic = 0.02f;
            m.restitution = 0.0f; m.wetness_porosity = 0.0f;
            m.audio_material_tag = 7u; m.acoustic_absorption = 0.15f;
            break;

        case SAGE_MAT_PRESET_CAR_PAINT:
            set_rgb(m.base_color, 0.62f, 0.04f, 0.05f);
            m.metallic = 0.68f;
            m.roughness = 0.30f;
            m.coat_weight = 1.0f;
            m.coat_roughness = 0.045f;
            m.coat_ior = 1.52f;
            set_rgb(m.coat_tint, 0.98f, 0.94f, 0.94f);
            m.density_kg_m3 = 7850.0f;
            m.friction_static = 0.35f; m.friction_dynamic = 0.28f;
            m.restitution = 0.25f; m.wetness_porosity = 0.05f;
            m.audio_material_tag = 3u; m.acoustic_absorption = 0.08f;
            break;

        case SAGE_MAT_PRESET_VELVET:
            set_rgb(m.base_color, 0.16f, 0.03f, 0.09f);
            m.roughness = 0.85f;
            m.diffuse_roughness = 0.60f;
            m.specular_ior_level = 0.12f;
            m.sheen_weight = 1.0f;
            m.sheen_roughness = 0.35f;
            set_rgb(m.sheen_color, 0.88f, 0.54f, 0.72f);
            m.density_kg_m3 = 320.0f;
            m.friction_static = 0.78f; m.friction_dynamic = 0.70f;
            m.restitution = 0.04f; m.wetness_porosity = 0.92f;
            m.audio_material_tag = 8u; m.acoustic_absorption = 0.78f;
            break;

        case SAGE_MAT_PRESET_HUMAN_SKIN:
            set_rgb(m.base_color, 0.70f, 0.44f, 0.34f);
            m.roughness = 0.44f;
            m.ior = 1.40f;
            m.specular_ior_level = 0.85f;
            m.coat_weight = 0.12f; /* Lipid oil micro-layer */
            m.coat_roughness = 0.22f;
            m.coat_ior = 1.45f;
            m.subsurface_weight = 0.85f;
            set_rgb(m.subsurface_color, 0.74f, 0.41f, 0.30f);
            /* Measured dermal/epidermal RGB mean free paths (m): deep red scatter */
            set_rgb(m.subsurface_radius_m, 0.0116f, 0.0040f, 0.0021f);
            m.subsurface_scale_m = 1.0f;
            m.subsurface_anisotropy = 0.25f;
            m.density_kg_m3 = 1060.0f;
            m.friction_static = 0.58f; m.friction_dynamic = 0.48f;
            m.restitution = 0.08f; m.wetness_porosity = 0.25f;
            m.audio_material_tag = 9u; m.acoustic_absorption = 0.55f;
            break;

        case SAGE_MAT_PRESET_WAX:
            set_rgb(m.base_color, 0.92f, 0.84f, 0.66f);
            m.roughness = 0.38f;
            m.ior = 1.44f;
            m.subsurface_weight = 1.0f;
            set_rgb(m.subsurface_color, 0.95f, 0.76f, 0.42f);
            set_rgb(m.subsurface_radius_m, 0.028f, 0.014f, 0.005f);
            m.subsurface_scale_m = 1.0f;
            m.subsurface_anisotropy = 0.15f;
            m.density_kg_m3 = 930.0f;
            m.friction_static = 0.42f; m.friction_dynamic = 0.32f;
            m.restitution = 0.06f; m.wetness_porosity = 0.05f;
            m.audio_material_tag = 9u; m.acoustic_absorption = 0.42f;
            break;

        case SAGE_MAT_PRESET_JADE:
            set_rgb(m.base_color, 0.18f, 0.52f, 0.34f);
            m.roughness = 0.22f;
            m.ior = 1.66f;
            m.coat_weight = 0.35f;
            m.coat_roughness = 0.10f;
            m.coat_ior = 1.66f;
            m.subsurface_weight = 0.90f;
            set_rgb(m.subsurface_color, 0.22f, 0.68f, 0.42f);
            set_rgb(m.subsurface_radius_m, 0.009f, 0.026f, 0.011f);
            m.subsurface_scale_m = 1.0f;
            m.subsurface_anisotropy = 0.30f;
            m.density_kg_m3 = 3300.0f;
            m.friction_static = 0.36f; m.friction_dynamic = 0.28f;
            m.restitution = 0.48f; m.wetness_porosity = 0.0f;
            m.audio_material_tag = 4u; m.acoustic_absorption = 0.08f;
            break;

        case SAGE_MAT_PRESET_SOAP_BUBBLE:
            set_rgb(m.base_color, 0.99f, 0.99f, 0.99f);
            m.roughness = 0.01f;
            m.ior = 1.333f;
            m.transmission = 1.0f;
            m.iridescence = 1.0f;
            m.iridescence_ior = 1.333f;
            m.iridescence_thickness_nm = 420.0f;
            m.shading_flags |= SAGE_MAT_FLAG_THIN_WALLED | SAGE_MAT_FLAG_DOUBLE_SIDED;
            m.density_kg_m3 = 10.0f;
            m.friction_static = 0.01f; m.friction_dynamic = 0.01f;
            m.restitution = 0.05f; m.wetness_porosity = 0.0f;
            m.audio_material_tag = 7u; m.acoustic_absorption = 0.02f;
            break;

        case SAGE_MAT_PRESET_EMISSIVE_NEON:
            set_rgb(m.base_color, 0.08f, 0.08f, 0.10f);
            m.roughness = 0.18f;
            set_rgb(m.emissive_color, 0.15f, 0.85f, 1.0f);
            m.emissive_strength = 6.5f;
            m.density_kg_m3 = 2200.0f;
            m.friction_static = 0.40f; m.friction_dynamic = 0.30f;
            m.restitution = 0.35f; m.wetness_porosity = 0.0f;
            m.audio_material_tag = 6u; m.acoustic_absorption = 0.08f;
            break;

        default:
            break;
    }

    sage_material_sanitize(&m);
    return m;
}

void sage_material_sanitize(SageMaterialDesc* d) {
    int c;
    if (!d) return;
    d->name[SAGE_MATERIAL_NAME_CAPACITY - 1u] = '\0';

    for (c = 0; c < 3; ++c) {
        d->base_color[c] = clampf(d->base_color[c], 0.0f, 1.0f);
        d->specular_tint[c] = clampf(d->specular_tint[c], 0.0f, 1.0f);
        d->f82_tint[c] = clampf(d->f82_tint[c], 0.0f, 1.0f);
        d->coat_tint[c] = clampf(d->coat_tint[c], 0.0f, 1.0f);
        d->sheen_color[c] = clampf(d->sheen_color[c], 0.0f, 1.0f);
        d->attenuation_color[c] = clampf(d->attenuation_color[c], 1e-4f, 1.0f);
        d->subsurface_color[c] = clampf(d->subsurface_color[c], 0.0f, 1.0f);
        d->subsurface_radius_m[c] = clampf(d->subsurface_radius_m[c], 0.0f, 10.0f);
        d->emissive_color[c] = maxf(0.0f, sanitize_finite(d->emissive_color[c], 0.0f));
    }

    d->base_weight = clampf(d->base_weight, 0.0f, 1.0f);
    d->metallic = clampf(d->metallic, 0.0f, 1.0f);
    d->roughness = clampf(d->roughness, 0.0f, 1.0f);
    d->diffuse_roughness = clampf(d->diffuse_roughness, 0.0f, 1.0f);
    d->anisotropy = clampf(d->anisotropy, -0.99f, 0.99f);
    d->anisotropy_rotation = sanitize_finite(d->anisotropy_rotation, 0.0f);
    d->ior = clampf(sanitize_finite(d->ior, 1.5f), 1.0f, 4.0f);
    d->specular_ior_level = clampf(d->specular_ior_level, 0.0f, 1.0f);

    d->coat_weight = clampf(d->coat_weight, 0.0f, 1.0f);
    d->coat_roughness = clampf(d->coat_roughness, 0.0f, 1.0f);
    d->coat_ior = clampf(sanitize_finite(d->coat_ior, 1.5f), 1.0f, 3.0f);

    d->sheen_weight = clampf(d->sheen_weight, 0.0f, 1.0f);
    d->sheen_roughness = clampf(d->sheen_roughness, 0.04f, 1.0f);

    d->iridescence = clampf(d->iridescence, 0.0f, 1.0f);
    d->iridescence_ior = clampf(sanitize_finite(d->iridescence_ior, 1.3f), 1.0f, 3.0f);
    d->iridescence_thickness_nm = clampf(d->iridescence_thickness_nm, 0.0f, 4000.0f);

    d->transmission = clampf(d->transmission, 0.0f, 1.0f);
    if (!isfinite(d->transmission_roughness) || d->transmission_roughness < 0.0f) {
        d->transmission_roughness = -1.0f;
    } else {
        d->transmission_roughness = clampf(d->transmission_roughness, 0.0f, 1.0f);
    }
    d->attenuation_distance_m = maxf(0.0f, sanitize_finite(d->attenuation_distance_m, 0.0f));
    d->dispersion = clampf(d->dispersion, 0.0f, 5.0f);

    d->subsurface_weight = clampf(d->subsurface_weight, 0.0f, 1.0f);
    d->subsurface_scale_m = clampf(d->subsurface_scale_m, 0.0f, 100.0f);
    d->subsurface_anisotropy = clampf(d->subsurface_anisotropy, -0.95f, 0.95f);

    d->emissive_strength = maxf(0.0f, sanitize_finite(d->emissive_strength, 0.0f));
    d->opacity = clampf(d->opacity, 0.0f, 1.0f);
    d->alpha_cutoff = clampf(d->alpha_cutoff, 0.0f, 1.0f);
    d->ao = clampf(d->ao, 0.0f, 1.0f);

    d->normal_scale = clampf(sanitize_finite(d->normal_scale, 1.0f), 0.0f, 4.0f);
    d->uv_scale[0] = sanitize_finite(d->uv_scale[0], 1.0f);
    d->uv_scale[1] = sanitize_finite(d->uv_scale[1], 1.0f);
    d->uv_offset[0] = sanitize_finite(d->uv_offset[0], 0.0f);
    d->uv_offset[1] = sanitize_finite(d->uv_offset[1], 0.0f);

    d->density_kg_m3 = clampf(sanitize_finite(d->density_kg_m3, 1000.0f), 0.1f, 30000.0f);
    d->friction_static = clampf(d->friction_static, 0.0f, 5.0f);
    d->friction_dynamic = clampf(d->friction_dynamic, 0.0f, 5.0f);
    d->restitution = clampf(d->restitution, 0.0f, 1.0f);
    d->wetness_porosity = clampf(d->wetness_porosity, 0.0f, 1.0f);
    d->acoustic_absorption = clampf(d->acoustic_absorption, 0.0f, 1.0f);
}

uint32_t sage_material_compute_lobe_flags(const SageMaterialDesc* d) {
    uint32_t f = SAGE_MAT_LOBE_NONE;
    if (!d) return f;

    if ((d->shading_flags & SAGE_MAT_FLAG_UNLIT) == 0u) {
        float diel = 1.0f - clampf(d->metallic, 0.0f, 1.0f);
        if (diel > 1e-4f && (1.0f - clampf(d->transmission, 0.0f, 1.0f)) > 1e-4f) {
            if (d->base_weight * max3f(d->base_color) > 1e-4f || d->albedo_tex != 0u) {
                f |= SAGE_MAT_LOBE_DIFFUSE;
            }
        }
        if (diel > 1e-4f && (d->ior > 1.0001f || d->iridescence > 1e-4f) &&
            d->specular_ior_level > 1e-4f) {
            f |= SAGE_MAT_LOBE_SPECULAR;
        }
        if (d->metallic > 1e-4f || d->orm_tex != 0u) {
            f |= SAGE_MAT_LOBE_METALLIC | SAGE_MAT_LOBE_SPECULAR;
        }
        if (d->coat_weight > 1e-4f || d->coat_tex != 0u) {
            f |= SAGE_MAT_LOBE_CLEARCOAT;
        }
        if (d->sheen_weight > 1e-4f || d->sheen_tex != 0u) {
            f |= SAGE_MAT_LOBE_SHEEN;
        }
        if (diel > 1e-4f && (d->transmission > 1e-4f || d->transmission_tex != 0u)) {
            f |= SAGE_MAT_LOBE_TRANSMISSION;
        }
        if (diel > 1e-4f && d->subsurface_weight > 1e-4f &&
            d->subsurface_scale_m * max3f(d->subsurface_radius_m) > 1e-6f) {
            f |= SAGE_MAT_LOBE_SUBSURFACE;
        }
        if (d->iridescence > 1e-4f && d->iridescence_thickness_nm > 1e-3f) {
            f |= SAGE_MAT_LOBE_IRIDESCENCE;
        }
        if (fabsf(d->anisotropy) > 1e-3f || d->anisotropy_tex != 0u) {
            f |= SAGE_MAT_LOBE_ANISOTROPY;
        }
        if (d->dispersion > 1e-4f && (f & SAGE_MAT_LOBE_TRANSMISSION)) {
            f |= SAGE_MAT_LOBE_DISPERSION;
        }
    }
    if ((d->emissive_strength > 1e-4f && max3f(d->emissive_color) > 1e-4f) ||
        d->emissive_tex != 0u) {
        f |= SAGE_MAT_LOBE_EMISSIVE;
    }
    return f;
}

SageMaterialBucket sage_material_classify_bucket(const SageMaterialDesc* d) {
    if (!d) return SAGE_MAT_BUCKET_OPAQUE;
    if ((d->shading_flags & SAGE_MAT_FLAG_ALPHA_CUTOUT) != 0u || d->alpha_cutoff > 0.01f) {
        return SAGE_MAT_BUCKET_CUTOUT;
    }
    if ((1.0f - d->metallic) * d->transmission > 0.01f) {
        return SAGE_MAT_BUCKET_TRANSMISSIVE;
    }
    if (d->opacity < 0.99f) {
        return SAGE_MAT_BUCKET_TRANSLUCENT;
    }
    return SAGE_MAT_BUCKET_OPAQUE;
}

void sage_material_pack_gpu(const SageMaterialDesc* in_desc, SageMaterialGpu* out_gpu) {
    SageMaterialDesc d;
    uint32_t lobes;
    uint32_t bucket;
    uint32_t ao_u16;
    if (!out_gpu) return;
    d = in_desc ? *in_desc : sage_material_desc_default();
    sage_material_sanitize(&d);
    lobes = sage_material_compute_lobe_flags(&d);
    bucket = (uint32_t)sage_material_classify_bucket(&d);
    ao_u16 = (uint32_t)(d.ao * 65535.0f + 0.5f);

    out_gpu->base_color_metallic[0] = d.base_color[0] * d.base_weight;
    out_gpu->base_color_metallic[1] = d.base_color[1] * d.base_weight;
    out_gpu->base_color_metallic[2] = d.base_color[2] * d.base_weight;
    out_gpu->base_color_metallic[3] = d.metallic;

    out_gpu->rough_aniso[0] = d.roughness;
    out_gpu->rough_aniso[1] = d.diffuse_roughness;
    out_gpu->rough_aniso[2] = d.anisotropy;
    out_gpu->rough_aniso[3] = d.anisotropy_rotation;

    out_gpu->spec_tint_ior[0] = d.specular_tint[0];
    out_gpu->spec_tint_ior[1] = d.specular_tint[1];
    out_gpu->spec_tint_ior[2] = d.specular_tint[2];
    out_gpu->spec_tint_ior[3] = d.ior;

    out_gpu->f82_spec_level[0] = d.f82_tint[0];
    out_gpu->f82_spec_level[1] = d.f82_tint[1];
    out_gpu->f82_spec_level[2] = d.f82_tint[2];
    out_gpu->f82_spec_level[3] = d.specular_ior_level;

    out_gpu->coat_tint_weight[0] = d.coat_tint[0];
    out_gpu->coat_tint_weight[1] = d.coat_tint[1];
    out_gpu->coat_tint_weight[2] = d.coat_tint[2];
    out_gpu->coat_tint_weight[3] = d.coat_weight;

    out_gpu->coat_irid[0] = d.coat_roughness;
    out_gpu->coat_irid[1] = d.coat_ior;
    out_gpu->coat_irid[2] = d.iridescence;
    out_gpu->coat_irid[3] = d.iridescence_thickness_nm;

    out_gpu->sheen_col_weight[0] = d.sheen_color[0];
    out_gpu->sheen_col_weight[1] = d.sheen_color[1];
    out_gpu->sheen_col_weight[2] = d.sheen_color[2];
    out_gpu->sheen_col_weight[3] = d.sheen_weight;

    out_gpu->sheen_trans[0] = d.sheen_roughness;
    out_gpu->sheen_trans[1] = d.iridescence_ior;
    out_gpu->sheen_trans[2] = d.transmission;
    out_gpu->sheen_trans[3] = (d.transmission_roughness < 0.0f) ? d.roughness : d.transmission_roughness;

    out_gpu->atten_col_dist[0] = d.attenuation_color[0];
    out_gpu->atten_col_dist[1] = d.attenuation_color[1];
    out_gpu->atten_col_dist[2] = d.attenuation_color[2];
    out_gpu->atten_col_dist[3] = d.attenuation_distance_m;

    out_gpu->sss_col_weight[0] = d.subsurface_color[0];
    out_gpu->sss_col_weight[1] = d.subsurface_color[1];
    out_gpu->sss_col_weight[2] = d.subsurface_color[2];
    out_gpu->sss_col_weight[3] = d.subsurface_weight;

    out_gpu->sss_rad_aniso[0] = d.subsurface_radius_m[0] * d.subsurface_scale_m;
    out_gpu->sss_rad_aniso[1] = d.subsurface_radius_m[1] * d.subsurface_scale_m;
    out_gpu->sss_rad_aniso[2] = d.subsurface_radius_m[2] * d.subsurface_scale_m;
    out_gpu->sss_rad_aniso[3] = d.subsurface_anisotropy;

    out_gpu->emissive_disp[0] = d.emissive_color[0] * d.emissive_strength;
    out_gpu->emissive_disp[1] = d.emissive_color[1] * d.emissive_strength;
    out_gpu->emissive_disp[2] = d.emissive_color[2] * d.emissive_strength;
    out_gpu->emissive_disp[3] = d.dispersion;

    out_gpu->alpha_wet_norm[0] = d.opacity;
    out_gpu->alpha_wet_norm[1] = d.alpha_cutoff;
    out_gpu->alpha_wet_norm[2] = d.wetness_porosity;
    out_gpu->alpha_wet_norm[3] = d.normal_scale;

    out_gpu->uv_xform[0] = d.uv_scale[0];
    out_gpu->uv_xform[1] = d.uv_scale[1];
    out_gpu->uv_xform[2] = d.uv_offset[0];
    out_gpu->uv_xform[3] = d.uv_offset[1];

    out_gpu->phys_acoustic[0] = d.friction_dynamic;
    out_gpu->phys_acoustic[1] = d.restitution;
    out_gpu->phys_acoustic[2] = d.density_kg_m3;
    out_gpu->phys_acoustic[3] = d.acoustic_absorption;

    out_gpu->flags_meta[0] = lobes;
    out_gpu->flags_meta[1] = d.shading_flags;
    out_gpu->flags_meta[2] = d.audio_material_tag;
    out_gpu->flags_meta[3] = ((ao_u16 & 0xFFFFu) << 16u) | (bucket & 0xFFFFu);
}

void sage_material_apply_wetness(const SageMaterialDesc* dry,
                                 float wetness_0_to_1,
                                 SageMaterialDesc* out_wet) {
    SageMaterialDesc m;
    float w, pore, diel, darken, water_coat, grip;
    int c;
    if (!dry || !out_wet) return;
    m = *dry;
    sage_material_sanitize(&m);
    w = clampf(wetness_0_to_1, 0.0f, 1.0f);
    if (w <= 1e-4f) {
        *out_wet = m;
        return;
    }

    pore = m.wetness_porosity;
    diel = 1.0f - m.metallic;

    /* Internal reflections inside water-filled surface pores darken diffuse albedo. */
    darken = lerpf(1.0f, 0.45f, w * pore * diel);
    for (c = 0; c < 3; ++c) {
        m.base_color[c] *= darken;
        m.subsurface_color[c] *= lerpf(1.0f, 0.72f, w * pore * diel);
    }

    /* Wet film smooths micro-roughness and deposits a water clearcoat (IOR 1.333). */
    m.roughness = lerpf(m.roughness, minf(m.roughness, 0.08f), w * (0.35f + 0.50f * pore));
    m.diffuse_roughness *= (1.0f - 0.65f * w * pore);
    water_coat = w * (0.25f + 0.60f * pore) * (1.0f - m.transmission);
    if (water_coat > m.coat_weight) {
        m.coat_weight = water_coat;
        m.coat_ior = lerpf(m.coat_ior, 1.333f, 0.75f);
        m.coat_roughness = minf(m.coat_roughness, lerpf(0.18f, 0.03f, w));
    }

    /* Rain hydroplaning / lubrication lowers static and dynamic friction. */
    grip = lerpf(1.0f, 0.58f, w * (0.45f + 0.55f * (1.0f - 0.3f * pore)));
    m.friction_static *= grip;
    m.friction_dynamic *= grip;
    m.sheen_weight *= (1.0f - 0.60f * w * pore);

    sage_material_sanitize(&m);
    *out_wet = m;
}

void sage_material_apply_to_body(const SageMaterialDesc* mat,
                                 float wetness_0_to_1,
                                 SagePhysicsBody* io_body) {
    SageMaterialDesc eff;
    if (!mat || !io_body) return;
    sage_material_apply_wetness(mat, wetness_0_to_1, &eff);
    io_body->friction = eff.friction_dynamic;
    io_body->restitution = eff.restitution;
    io_body->material_tag = eff.audio_material_tag;
}

/* =========================================================================
 * SAGEMTL1 Explicit Little-Endian Binary Serialization
 *
 * Fixed record size = 64 (name) + 76 * 4 (floats/u32s) = 368 bytes/material.
 * Explicit field packing guarantees ABI- and endian-independence across hosts.
 * =========================================================================*/
#define SAGE_MTL1_RECORD_BYTES (SAGE_MATERIAL_NAME_CAPACITY + 76u * 4u)

static void encode_material_record(const SageMaterialDesc* d, uint8_t* p) {
    size_t o = 0u;
    int c;
    memcpy(p, d->name, SAGE_MATERIAL_NAME_CAPACITY);
    o += SAGE_MATERIAL_NAME_CAPACITY;

    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->base_color[c]); o += 4u; }
    wr_f32(p + o, d->base_weight); o += 4u;
    wr_f32(p + o, d->metallic); o += 4u;
    wr_f32(p + o, d->roughness); o += 4u;
    wr_f32(p + o, d->diffuse_roughness); o += 4u;
    wr_f32(p + o, d->anisotropy); o += 4u;
    wr_f32(p + o, d->anisotropy_rotation); o += 4u;
    wr_f32(p + o, d->ior); o += 4u;
    wr_f32(p + o, d->specular_ior_level); o += 4u;
    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->specular_tint[c]); o += 4u; }
    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->f82_tint[c]); o += 4u; }

    wr_f32(p + o, d->coat_weight); o += 4u;
    wr_f32(p + o, d->coat_roughness); o += 4u;
    wr_f32(p + o, d->coat_ior); o += 4u;
    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->coat_tint[c]); o += 4u; }

    wr_f32(p + o, d->sheen_weight); o += 4u;
    wr_f32(p + o, d->sheen_roughness); o += 4u;
    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->sheen_color[c]); o += 4u; }

    wr_f32(p + o, d->iridescence); o += 4u;
    wr_f32(p + o, d->iridescence_ior); o += 4u;
    wr_f32(p + o, d->iridescence_thickness_nm); o += 4u;

    wr_f32(p + o, d->transmission); o += 4u;
    wr_f32(p + o, d->transmission_roughness); o += 4u;
    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->attenuation_color[c]); o += 4u; }
    wr_f32(p + o, d->attenuation_distance_m); o += 4u;
    wr_f32(p + o, d->dispersion); o += 4u;

    wr_f32(p + o, d->subsurface_weight); o += 4u;
    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->subsurface_color[c]); o += 4u; }
    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->subsurface_radius_m[c]); o += 4u; }
    wr_f32(p + o, d->subsurface_scale_m); o += 4u;
    wr_f32(p + o, d->subsurface_anisotropy); o += 4u;

    for (c = 0; c < 3; ++c) { wr_f32(p + o, d->emissive_color[c]); o += 4u; }
    wr_f32(p + o, d->emissive_strength); o += 4u;
    wr_f32(p + o, d->opacity); o += 4u;
    wr_f32(p + o, d->alpha_cutoff); o += 4u;
    wr_f32(p + o, d->ao); o += 4u;
    wr_u32(p + o, d->shading_flags); o += 4u;

    wr_u32(p + o, d->albedo_tex); o += 4u;
    wr_u32(p + o, d->orm_tex); o += 4u;
    wr_u32(p + o, d->normal_tex); o += 4u;
    wr_u32(p + o, d->emissive_tex); o += 4u;
    wr_u32(p + o, d->transmission_tex); o += 4u;
    wr_u32(p + o, d->thickness_tex); o += 4u;
    wr_u32(p + o, d->coat_tex); o += 4u;
    wr_u32(p + o, d->sheen_tex); o += 4u;
    wr_u32(p + o, d->anisotropy_tex); o += 4u;
    wr_f32(p + o, d->normal_scale); o += 4u;
    wr_f32(p + o, d->uv_scale[0]); o += 4u;
    wr_f32(p + o, d->uv_scale[1]); o += 4u;
    wr_f32(p + o, d->uv_offset[0]); o += 4u;
    wr_f32(p + o, d->uv_offset[1]); o += 4u;

    wr_f32(p + o, d->density_kg_m3); o += 4u;
    wr_f32(p + o, d->friction_static); o += 4u;
    wr_f32(p + o, d->friction_dynamic); o += 4u;
    wr_f32(p + o, d->restitution); o += 4u;
    wr_f32(p + o, d->wetness_porosity); o += 4u;
    wr_u32(p + o, d->audio_material_tag); o += 4u;
    wr_f32(p + o, d->acoustic_absorption); o += 4u;
    (void)o;
}

static void decode_material_record(const uint8_t* p, SageMaterialDesc* d) {
    size_t o = 0u;
    int c;
    memset(d, 0, sizeof(*d));
    memcpy(d->name, p, SAGE_MATERIAL_NAME_CAPACITY);
    d->name[SAGE_MATERIAL_NAME_CAPACITY - 1u] = '\0';
    o += SAGE_MATERIAL_NAME_CAPACITY;

    for (c = 0; c < 3; ++c) { d->base_color[c] = rd_f32(p + o); o += 4u; }
    d->base_weight = rd_f32(p + o); o += 4u;
    d->metallic = rd_f32(p + o); o += 4u;
    d->roughness = rd_f32(p + o); o += 4u;
    d->diffuse_roughness = rd_f32(p + o); o += 4u;
    d->anisotropy = rd_f32(p + o); o += 4u;
    d->anisotropy_rotation = rd_f32(p + o); o += 4u;
    d->ior = rd_f32(p + o); o += 4u;
    d->specular_ior_level = rd_f32(p + o); o += 4u;
    for (c = 0; c < 3; ++c) { d->specular_tint[c] = rd_f32(p + o); o += 4u; }
    for (c = 0; c < 3; ++c) { d->f82_tint[c] = rd_f32(p + o); o += 4u; }

    d->coat_weight = rd_f32(p + o); o += 4u;
    d->coat_roughness = rd_f32(p + o); o += 4u;
    d->coat_ior = rd_f32(p + o); o += 4u;
    for (c = 0; c < 3; ++c) { d->coat_tint[c] = rd_f32(p + o); o += 4u; }

    d->sheen_weight = rd_f32(p + o); o += 4u;
    d->sheen_roughness = rd_f32(p + o); o += 4u;
    for (c = 0; c < 3; ++c) { d->sheen_color[c] = rd_f32(p + o); o += 4u; }

    d->iridescence = rd_f32(p + o); o += 4u;
    d->iridescence_ior = rd_f32(p + o); o += 4u;
    d->iridescence_thickness_nm = rd_f32(p + o); o += 4u;

    d->transmission = rd_f32(p + o); o += 4u;
    d->transmission_roughness = rd_f32(p + o); o += 4u;
    for (c = 0; c < 3; ++c) { d->attenuation_color[c] = rd_f32(p + o); o += 4u; }
    d->attenuation_distance_m = rd_f32(p + o); o += 4u;
    d->dispersion = rd_f32(p + o); o += 4u;

    d->subsurface_weight = rd_f32(p + o); o += 4u;
    for (c = 0; c < 3; ++c) { d->subsurface_color[c] = rd_f32(p + o); o += 4u; }
    for (c = 0; c < 3; ++c) { d->subsurface_radius_m[c] = rd_f32(p + o); o += 4u; }
    d->subsurface_scale_m = rd_f32(p + o); o += 4u;
    d->subsurface_anisotropy = rd_f32(p + o); o += 4u;

    for (c = 0; c < 3; ++c) { d->emissive_color[c] = rd_f32(p + o); o += 4u; }
    d->emissive_strength = rd_f32(p + o); o += 4u;
    d->opacity = rd_f32(p + o); o += 4u;
    d->alpha_cutoff = rd_f32(p + o); o += 4u;
    d->ao = rd_f32(p + o); o += 4u;
    d->shading_flags = rd_u32(p + o); o += 4u;

    d->albedo_tex = rd_u32(p + o); o += 4u;
    d->orm_tex = rd_u32(p + o); o += 4u;
    d->normal_tex = rd_u32(p + o); o += 4u;
    d->emissive_tex = rd_u32(p + o); o += 4u;
    d->transmission_tex = rd_u32(p + o); o += 4u;
    d->thickness_tex = rd_u32(p + o); o += 4u;
    d->coat_tex = rd_u32(p + o); o += 4u;
    d->sheen_tex = rd_u32(p + o); o += 4u;
    d->anisotropy_tex = rd_u32(p + o); o += 4u;
    d->normal_scale = rd_f32(p + o); o += 4u;
    d->uv_scale[0] = rd_f32(p + o); o += 4u;
    d->uv_scale[1] = rd_f32(p + o); o += 4u;
    d->uv_offset[0] = rd_f32(p + o); o += 4u;
    d->uv_offset[1] = rd_f32(p + o); o += 4u;

    d->density_kg_m3 = rd_f32(p + o); o += 4u;
    d->friction_static = rd_f32(p + o); o += 4u;
    d->friction_dynamic = rd_f32(p + o); o += 4u;
    d->restitution = rd_f32(p + o); o += 4u;
    d->wetness_porosity = rd_f32(p + o); o += 4u;
    d->audio_material_tag = rd_u32(p + o); o += 4u;
    d->acoustic_absorption = rd_f32(p + o); o += 4u;
    (void)o;

    sage_material_sanitize(d);
}

SageResult sage_material_serialize(const SageMaterialDesc* descs,
                                   uint32_t count,
                                   const SageAllocator* allocator,
                                   uint8_t** out_bytes,
                                   size_t* out_size) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    size_t payload_bytes, total_bytes;
    uint8_t* buf;
    uint32_t i;
    uint32_t crc;
    uint64_t xxh;

    if (!out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    if (count > 0u && !descs) return SAGE_ERR_ARGUMENT;
    if (count > (uint32_t)(((size_t)-1 - 32u) / SAGE_MTL1_RECORD_BYTES)) {
        return SAGE_ERR_LIMIT;
    }

    payload_bytes = (size_t)count * (size_t)SAGE_MTL1_RECORD_BYTES;
    total_bytes = 32u + payload_bytes;
    buf = (uint8_t*)sage_alloc(&alloc, total_bytes);
    if (!buf) return SAGE_ERR_NOMEM;

    for (i = 0u; i < count; ++i) {
        SageMaterialDesc clean = descs[i];
        sage_material_sanitize(&clean);
        encode_material_record(&clean, buf + 32u + (size_t)i * SAGE_MTL1_RECORD_BYTES);
    }

    crc = mat_crc32(buf + 32u, payload_bytes);
    xxh = (uint64_t)XXH64(buf + 32u, payload_bytes, 0x5A6E4D544C310001ULL);

    memcpy(buf, SAGE_MTL1_MAGIC, 8u);
    wr_u32(buf + 8u, SAGE_MTL1_VERSION);
    wr_u32(buf + 12u, count);
    wr_u32(buf + 16u, (uint32_t)SAGE_MTL1_RECORD_BYTES);
    wr_u32(buf + 20u, crc);
    wr_u64(buf + 24u, xxh);

    *out_bytes = buf;
    *out_size = total_bytes;
    return SAGE_OK;
}

SageResult sage_material_deserialize(const uint8_t* bytes,
                                     size_t size,
                                     const SageAllocator* allocator,
                                     SageMaterialDesc** out_descs,
                                     uint32_t* out_count) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    uint32_t version, count, rec_bytes, expected_crc, actual_crc;
    uint64_t expected_xxh, actual_xxh;
    size_t payload_bytes;
    SageMaterialDesc* list = NULL;
    uint32_t i;

    if (!bytes || !out_descs || !out_count || size < 32u) return SAGE_ERR_ARGUMENT;
    if (memcmp(bytes, SAGE_MTL1_MAGIC, 8u) != 0) return SAGE_ERR_ARGUMENT;

    version = rd_u32(bytes + 8u);
    count = rd_u32(bytes + 12u);
    rec_bytes = rd_u32(bytes + 16u);
    expected_crc = rd_u32(bytes + 20u);
    expected_xxh = rd_u64(bytes + 24u);

    if (version != SAGE_MTL1_VERSION || rec_bytes != (uint32_t)SAGE_MTL1_RECORD_BYTES) {
        return SAGE_ERR_ARGUMENT;
    }
    if (count > (uint32_t)((size - 32u) / SAGE_MTL1_RECORD_BYTES)) {
        return SAGE_ERR_ARGUMENT;
    }
    payload_bytes = (size_t)count * (size_t)SAGE_MTL1_RECORD_BYTES;
    if (32u + payload_bytes != size) {
        return SAGE_ERR_ARGUMENT;
    }

    actual_crc = mat_crc32(bytes + 32u, payload_bytes);
    if (actual_crc != expected_crc) return SAGE_ERR_ARGUMENT;
    actual_xxh = (uint64_t)XXH64(bytes + 32u, payload_bytes, 0x5A6E4D544C310001ULL);
    if (actual_xxh != expected_xxh) return SAGE_ERR_ARGUMENT;

    if (count > 0u) {
        list = (SageMaterialDesc*)sage_alloc(&alloc, (size_t)count * sizeof(SageMaterialDesc));
        if (!list) return SAGE_ERR_NOMEM;
        for (i = 0u; i < count; ++i) {
            decode_material_record(bytes + 32u + (size_t)i * SAGE_MTL1_RECORD_BYTES, &list[i]);
        }
    }

    *out_descs = list;
    *out_count = count;
    return SAGE_OK;
}

/* =========================================================================
 * Generational Material Library (SageMaterialLib)
 * =========================================================================*/
typedef struct MaterialSlot {
    uint16_t generation; /* 1..4095 wrapping */
    uint8_t occupied;
    uint8_t reserved;
    uint32_t refcount;
    uint64_t name_hash;
    SageMaterialDesc desc;
    SageMaterialGpu gpu;
} MaterialSlot;

typedef struct HashBucket {
    uint64_t hash;
    uint32_t slot_index; /* 1-based slot index (0 = empty, 0xFFFFFFFF = tombstone) */
} HashBucket;

#define MAT_HASH_EMPTY     0u
#define MAT_HASH_TOMBSTONE 0xFFFFFFFFu

struct SageMaterialLib {
    SageAllocator allocator;
    uint32_t capacity;
    uint32_t count;
    uint32_t highest_slot;
    uint64_t revision;
    MaterialSlot* slots;     /* [capacity], 0-indexed internally; handles are 1-based */
    HashBucket* hash_table;  /* Power-of-two >= 2 * capacity */
    uint32_t hash_mask;
};

static uint32_t next_pow2_u32(uint32_t v) {
    uint32_t p = 16u;
    while (p < v && p < 0x80000000u) p <<= 1u;
    return p;
}

static SageMaterialHandle make_handle(uint32_t zero_idx, uint16_t gen) {
    uint32_t idx1 = (zero_idx + 1u) & SAGE_MATERIAL_INDEX_MASK;
    uint32_t g = ((uint32_t)gen) & SAGE_MATERIAL_GEN_MASK;
    return (SageMaterialHandle)((g << SAGE_MATERIAL_INDEX_BITS) | idx1);
}

static MaterialSlot* resolve_slot(const SageMaterialLib* lib, SageMaterialHandle handle) {
    uint32_t idx1, gen;
    MaterialSlot* s;
    if (!lib || handle == SAGE_MATERIAL_INVALID_HANDLE) return NULL;
    idx1 = SAGE_MATERIAL_INDEX(handle);
    gen = SAGE_MATERIAL_GEN(handle);
    if (idx1 == 0u || idx1 > lib->capacity) return NULL;
    s = &lib->slots[idx1 - 1u];
    if (!s->occupied || (uint32_t)s->generation != gen) return NULL;
    return s;
}

static void hash_insert(SageMaterialLib* lib, uint64_t hash, uint32_t slot_idx1) {
    uint32_t pos, first_tomb = MAT_HASH_TOMBSTONE;
    if (hash == 0u || !lib->hash_table) return;
    pos = (uint32_t)(hash & (uint64_t)lib->hash_mask);
    for (;;) {
        HashBucket* b = &lib->hash_table[pos];
        if (b->slot_index == MAT_HASH_EMPTY) {
            if (first_tomb != MAT_HASH_TOMBSTONE) {
                lib->hash_table[first_tomb].hash = hash;
                lib->hash_table[first_tomb].slot_index = slot_idx1;
            } else {
                b->hash = hash;
                b->slot_index = slot_idx1;
            }
            return;
        }
        if (b->slot_index == MAT_HASH_TOMBSTONE && first_tomb == MAT_HASH_TOMBSTONE) {
            first_tomb = pos;
        }
        pos = (pos + 1u) & lib->hash_mask;
    }
}

static void hash_remove(SageMaterialLib* lib, uint64_t hash, uint32_t slot_idx1) {
    uint32_t pos;
    if (hash == 0u || !lib->hash_table) return;
    pos = (uint32_t)(hash & (uint64_t)lib->hash_mask);
    for (;;) {
        HashBucket* b = &lib->hash_table[pos];
        if (b->slot_index == MAT_HASH_EMPTY) return;
        if (b->slot_index == slot_idx1 && b->hash == hash) {
            b->slot_index = MAT_HASH_TOMBSTONE;
            b->hash = 0u;
            return;
        }
        pos = (pos + 1u) & lib->hash_mask;
    }
}

SageMaterialLibConfig sage_material_lib_config_default(void) {
    SageMaterialLibConfig c;
    c.max_materials = 512u;
    c.preload_presets = 0;
    return c;
}

SageMaterialLib* sage_material_lib_create(const SageMaterialLibConfig* config,
                                          const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageMaterialLibConfig cfg = config ? *config : sage_material_lib_config_default();
    SageMaterialLib* lib;
    uint32_t ht_cap, i;

    if (cfg.max_materials == 0u) cfg.max_materials = 512u;
    if (cfg.max_materials > SAGE_MATERIAL_INDEX_MASK) cfg.max_materials = SAGE_MATERIAL_INDEX_MASK;

    lib = (SageMaterialLib*)sage_calloc(&alloc, 1u, sizeof(*lib));
    if (!lib) return NULL;
    lib->allocator = alloc;
    lib->capacity = cfg.max_materials;
    lib->revision = 1u;

    ht_cap = next_pow2_u32(cfg.max_materials * 2u + 8u);
    lib->hash_mask = ht_cap - 1u;

    lib->slots = (MaterialSlot*)sage_calloc(&alloc, cfg.max_materials, sizeof(MaterialSlot));
    lib->hash_table = (HashBucket*)sage_calloc(&alloc, ht_cap, sizeof(HashBucket));
    if (!lib->slots || !lib->hash_table) {
        sage_material_lib_destroy(lib);
        return NULL;
    }

    for (i = 0u; i < cfg.max_materials; ++i) {
        lib->slots[i].generation = 1u;
    }

    if (cfg.preload_presets) {
        for (i = 0u; i < (uint32_t)SAGE_MAT_PRESET_COUNT && i < cfg.max_materials; ++i) {
            SageMaterialDesc p = sage_material_preset((SageMaterialPreset)i);
            SageMaterialHandle h = SAGE_MATERIAL_INVALID_HANDLE;
            (void)sage_material_lib_add(lib, &p, &h);
        }
    }
    return lib;
}

void sage_material_lib_destroy(SageMaterialLib* lib) {
    SageAllocator alloc;
    if (!lib) return;
    alloc = lib->allocator;
    sage_free(&alloc, lib->slots);
    sage_free(&alloc, lib->hash_table);
    sage_free(&alloc, lib);
}

SageMaterialHandle sage_material_lib_find_hash(const SageMaterialLib* lib, uint64_t name_xxh64) {
    uint32_t pos, probed = 0u;
    if (!lib || name_xxh64 == 0u || !lib->hash_table) return SAGE_MATERIAL_INVALID_HANDLE;
    pos = (uint32_t)(name_xxh64 & (uint64_t)lib->hash_mask);
    while (probed <= lib->hash_mask) {
        const HashBucket* b = &lib->hash_table[pos];
        if (b->slot_index == MAT_HASH_EMPTY) return SAGE_MATERIAL_INVALID_HANDLE;
        if (b->slot_index != MAT_HASH_TOMBSTONE && b->hash == name_xxh64) {
            const MaterialSlot* s = &lib->slots[b->slot_index - 1u];
            if (s->occupied) return make_handle(b->slot_index - 1u, s->generation);
        }
        pos = (pos + 1u) & lib->hash_mask;
        ++probed;
    }
    return SAGE_MATERIAL_INVALID_HANDLE;
}

SageMaterialHandle sage_material_lib_find(const SageMaterialLib* lib, const char* name) {
    uint64_t h;
    uint32_t pos, probed = 0u;
    if (!lib || !name || name[0] == '\0' || !lib->hash_table) return SAGE_MATERIAL_INVALID_HANDLE;
    h = mat_hash_name(name);
    pos = (uint32_t)(h & (uint64_t)lib->hash_mask);
    while (probed <= lib->hash_mask) {
        const HashBucket* b = &lib->hash_table[pos];
        if (b->slot_index == MAT_HASH_EMPTY) return SAGE_MATERIAL_INVALID_HANDLE;
        if (b->slot_index != MAT_HASH_TOMBSTONE && b->hash == h) {
            const MaterialSlot* s = &lib->slots[b->slot_index - 1u];
            if (s->occupied && strcmp(s->desc.name, name) == 0) {
                return make_handle(b->slot_index - 1u, s->generation);
            }
        }
        pos = (pos + 1u) & lib->hash_mask;
        ++probed;
    }
    return SAGE_MATERIAL_INVALID_HANDLE;
}

SageResult sage_material_lib_add(SageMaterialLib* lib,
                                 const SageMaterialDesc* desc,
                                 SageMaterialHandle* out_handle) {
    SageMaterialDesc clean;
    uint32_t i;
    if (!lib || !desc || !out_handle) return SAGE_ERR_ARGUMENT;
    *out_handle = SAGE_MATERIAL_INVALID_HANDLE;

    clean = *desc;
    sage_material_sanitize(&clean);
    if (clean.name[0] != '\0' &&
        sage_material_lib_find(lib, clean.name) != SAGE_MATERIAL_INVALID_HANDLE) {
        return SAGE_ERR_BUSY;
    }
    if (lib->count >= lib->capacity) return SAGE_ERR_LIMIT;

    for (i = 0u; i < lib->capacity; ++i) {
        MaterialSlot* s = &lib->slots[i];
        if (!s->occupied) {
            s->occupied = 1u;
            s->refcount = 1u;
            s->desc = clean;
            s->name_hash = mat_hash_name(clean.name);
            sage_material_pack_gpu(&s->desc, &s->gpu);
            if (s->name_hash != 0u) hash_insert(lib, s->name_hash, i + 1u);
            lib->count++;
            if (i + 1u > lib->highest_slot) lib->highest_slot = i + 1u;
            lib->revision++;
            *out_handle = make_handle(i, s->generation);
            return SAGE_OK;
        }
    }
    return SAGE_ERR_LIMIT;
}

SageResult sage_material_lib_upsert(SageMaterialLib* lib,
                                    const SageMaterialDesc* desc,
                                    SageMaterialHandle* out_handle) {
    SageMaterialHandle existing;
    SageMaterialDesc clean;
    if (!lib || !desc) return SAGE_ERR_ARGUMENT;
    clean = *desc;
    sage_material_sanitize(&clean);
    if (clean.name[0] != '\0') {
        existing = sage_material_lib_find(lib, clean.name);
        if (existing != SAGE_MATERIAL_INVALID_HANDLE) {
            SageResult r = sage_material_lib_update(lib, existing, &clean);
            if (r == SAGE_OK && out_handle) *out_handle = existing;
            return r;
        }
    }
    {
        SageMaterialHandle created = SAGE_MATERIAL_INVALID_HANDLE;
        SageResult r = sage_material_lib_add(lib, &clean, &created);
        if (out_handle) *out_handle = created;
        return r;
    }
}

SageResult sage_material_lib_update(SageMaterialLib* lib,
                                    SageMaterialHandle handle,
                                    const SageMaterialDesc* desc) {
    MaterialSlot* s;
    SageMaterialDesc clean;
    uint32_t idx1;
    uint64_t new_hash;
    if (!lib || !desc) return SAGE_ERR_ARGUMENT;
    s = resolve_slot(lib, handle);
    if (!s) return SAGE_ERR_NOT_FOUND;

    clean = *desc;
    sage_material_sanitize(&clean);
    if (clean.name[0] != '\0' && strcmp(clean.name, s->desc.name) != 0) {
        if (sage_material_lib_find(lib, clean.name) != SAGE_MATERIAL_INVALID_HANDLE) {
            return SAGE_ERR_BUSY;
        }
    }

    idx1 = SAGE_MATERIAL_INDEX(handle);
    new_hash = mat_hash_name(clean.name);
    if (new_hash != s->name_hash) {
        if (s->name_hash != 0u) hash_remove(lib, s->name_hash, idx1);
        if (new_hash != 0u) hash_insert(lib, new_hash, idx1);
        s->name_hash = new_hash;
    }
    s->desc = clean;
    sage_material_pack_gpu(&s->desc, &s->gpu);
    lib->revision++;
    return SAGE_OK;
}

SageResult sage_material_lib_retain(SageMaterialLib* lib, SageMaterialHandle handle) {
    MaterialSlot* s = resolve_slot(lib, handle);
    if (!s) return SAGE_ERR_NOT_FOUND;
    s->refcount++;
    return SAGE_OK;
}

SageResult sage_material_lib_release(SageMaterialLib* lib, SageMaterialHandle handle) {
    MaterialSlot* s = resolve_slot(lib, handle);
    uint32_t idx1;
    if (!s) return SAGE_ERR_NOT_FOUND;
    if (s->refcount > 1u) {
        s->refcount--;
        return SAGE_OK;
    }
    idx1 = SAGE_MATERIAL_INDEX(handle);
    if (s->name_hash != 0u) hash_remove(lib, s->name_hash, idx1);
    s->occupied = 0u;
    s->refcount = 0u;
    s->name_hash = 0u;
    s->generation = (uint16_t)((s->generation + 1u) & SAGE_MATERIAL_GEN_MASK);
    if (s->generation == 0u) s->generation = 1u;
    if (lib->count > 0u) lib->count--;
    while (lib->highest_slot > 0u && !lib->slots[lib->highest_slot - 1u].occupied) {
        lib->highest_slot--;
    }
    lib->revision++;
    return SAGE_OK;
}

int sage_material_lib_valid(const SageMaterialLib* lib, SageMaterialHandle handle) {
    return resolve_slot(lib, handle) != NULL;
}

uint32_t sage_material_lib_refcount(const SageMaterialLib* lib, SageMaterialHandle handle) {
    const MaterialSlot* s = resolve_slot(lib, handle);
    return s ? s->refcount : 0u;
}

uint32_t sage_material_lib_count(const SageMaterialLib* lib) {
    return lib ? lib->count : 0u;
}

uint64_t sage_material_lib_revision(const SageMaterialLib* lib) {
    return lib ? lib->revision : 0u;
}

const SageMaterialDesc* sage_material_lib_get(const SageMaterialLib* lib,
                                              SageMaterialHandle handle) {
    const MaterialSlot* s = resolve_slot(lib, handle);
    return s ? &s->desc : NULL;
}

const SageMaterialGpu* sage_material_lib_get_gpu(const SageMaterialLib* lib,
                                                 SageMaterialHandle handle) {
    const MaterialSlot* s = resolve_slot(lib, handle);
    return s ? &s->gpu : NULL;
}

uint32_t sage_material_lib_pack_table(const SageMaterialLib* lib,
                                      SageMaterialGpu* out_table,
                                      uint32_t table_capacity) {
    uint32_t n, i;
    SageMaterialGpu fallback;
    if (!lib || !out_table || table_capacity == 0u) return 0u;
    n = lib->highest_slot < table_capacity ? lib->highest_slot : table_capacity;
    sage_material_pack_gpu(NULL, &fallback);
    for (i = 0u; i < n; ++i) {
        out_table[i] = lib->slots[i].occupied ? lib->slots[i].gpu : fallback;
    }
    return n;
}

SageResult sage_material_lib_save_blob(const SageMaterialLib* lib,
                                       const SageAllocator* allocator,
                                       uint8_t** out_bytes,
                                       size_t* out_size) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageMaterialDesc* tmp = NULL;
    uint32_t i, n = 0u;
    SageResult r;
    if (!lib || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    if (lib->count > 0u) {
        tmp = (SageMaterialDesc*)sage_alloc(&alloc, (size_t)lib->count * sizeof(SageMaterialDesc));
        if (!tmp) return SAGE_ERR_NOMEM;
        for (i = 0u; i < lib->highest_slot && n < lib->count; ++i) {
            if (lib->slots[i].occupied) tmp[n++] = lib->slots[i].desc;
        }
    }
    r = sage_material_serialize(tmp, n, &alloc, out_bytes, out_size);
    sage_free(&alloc, tmp);
    return r;
}

SageResult sage_material_lib_load_blob(SageMaterialLib* lib,
                                       const uint8_t* bytes,
                                       size_t size,
                                       uint32_t* out_loaded_count) {
    SageMaterialDesc* list = NULL;
    uint32_t count = 0u, i, loaded = 0u;
    SageResult r;
    if (!lib || !bytes) return SAGE_ERR_ARGUMENT;
    r = sage_material_deserialize(bytes, size, &lib->allocator, &list, &count);
    if (r != SAGE_OK) return r;
    for (i = 0u; i < count; ++i) {
        SageResult ur = sage_material_lib_upsert(lib, &list[i], NULL);
        if (ur != SAGE_OK) {
            r = ur;
            break;
        }
        loaded++;
    }
    sage_free(&lib->allocator, list);
    if (out_loaded_count) *out_loaded_count = loaded;
    return r;
}

/* =========================================================================
 * Shading Frame (Duff et al. 2017 Branchless ONB) & MIS Heuristics
 * =========================================================================*/
void sage_bsdf_frame_from_normal(const float n_in[3], SageBsdfFrame* out) {
    float n[3], s, a, b;
    if (!out) return;
    if (!n_in || !v3_normalize(n_in, n)) {
        n[0] = 0.0f; n[1] = 0.0f; n[2] = 1.0f;
    }
    s = (n[2] >= 0.0f) ? 1.0f : -1.0f;
    a = -1.0f / (s + n[2]);
    b = n[0] * n[1] * a;
    out->tangent[0] = 1.0f + s * n[0] * n[0] * a;
    out->tangent[1] = s * b;
    out->tangent[2] = -s * n[0];
    out->bitangent[0] = b;
    out->bitangent[1] = s + n[1] * n[1] * a;
    out->bitangent[2] = -n[1];
    out->normal[0] = n[0];
    out->normal[1] = n[1];
    out->normal[2] = n[2];
}

void sage_bsdf_frame_from_nt(const float n_in[3],
                             const float tangent_hint[3],
                             float aniso_rotation_rad,
                             SageBsdfFrame* out) {
    float n[3], proj[3], t[3], b[3];
    if (!out) return;
    if (!n_in || !v3_normalize(n_in, n)) {
        sage_bsdf_frame_from_normal(NULL, out);
        return;
    }
    if (tangent_hint) {
        float d = v3_dot(tangent_hint, n);
        proj[0] = tangent_hint[0] - d * n[0];
        proj[1] = tangent_hint[1] - d * n[1];
        proj[2] = tangent_hint[2] - d * n[2];
        if (v3_normalize(proj, t)) {
            v3_cross(n, t, b);
            v3_normalize(b, b);
            out->tangent[0] = t[0]; out->tangent[1] = t[1]; out->tangent[2] = t[2];
            out->bitangent[0] = b[0]; out->bitangent[1] = b[1]; out->bitangent[2] = b[2];
            out->normal[0] = n[0]; out->normal[1] = n[1]; out->normal[2] = n[2];
        } else {
            sage_bsdf_frame_from_normal(n, out);
        }
    } else {
        sage_bsdf_frame_from_normal(n, out);
    }

    if (fabsf(aniso_rotation_rad) > 1e-6f && isfinite(aniso_rotation_rad)) {
        float ca = cosf(aniso_rotation_rad);
        float sa = sinf(aniso_rotation_rad);
        float rt[3], rb[3];
        int k;
        for (k = 0; k < 3; ++k) {
            rt[k] = ca * out->tangent[k] + sa * out->bitangent[k];
            rb[k] = -sa * out->tangent[k] + ca * out->bitangent[k];
        }
        v3_normalize(rt, out->tangent);
        v3_normalize(rb, out->bitangent);
    }
}

void sage_bsdf_frame_to_local(const SageBsdfFrame* f,
                              const float world_v[3],
                              float out_local[3]) {
    float lx, ly, lz;
    if (!f || !world_v || !out_local) return;
    lx = v3_dot(world_v, f->tangent);
    ly = v3_dot(world_v, f->bitangent);
    lz = v3_dot(world_v, f->normal);
    out_local[0] = lx; out_local[1] = ly; out_local[2] = lz;
}

void sage_bsdf_frame_to_world(const SageBsdfFrame* f,
                              const float local_v[3],
                              float out_world[3]) {
    float x, y, z;
    if (!f || !local_v || !out_world) return;
    x = local_v[0] * f->tangent[0] + local_v[1] * f->bitangent[0] + local_v[2] * f->normal[0];
    y = local_v[0] * f->tangent[1] + local_v[1] * f->bitangent[1] + local_v[2] * f->normal[1];
    z = local_v[0] * f->tangent[2] + local_v[1] * f->bitangent[2] + local_v[2] * f->normal[2];
    out_world[0] = x; out_world[1] = y; out_world[2] = z;
}

float sage_mis_balance_heuristic(float pdf_a, float pdf_b) {
    float a = maxf(pdf_a, 0.0f);
    float b = maxf(pdf_b, 0.0f);
    float sum = a + b;
    return sum > 0.0f ? (a / sum) : 0.0f;
}

float sage_mis_power_heuristic(float pdf_a, float pdf_b) {
    float a = maxf(pdf_a, 0.0f);
    float b = maxf(pdf_b, 0.0f);
    float a2 = a * a;
    float sum = a2 + b * b;
    return sum > 0.0f ? (a2 / sum) : 0.0f;
}

/* =========================================================================
 * Fresnel Suite & Spectral / Volumetric Helpers
 * =========================================================================*/
float sage_fresnel_dielectric(float cos_theta_i, float eta_i, float eta_t) {
    float ci = clampf(fabsf(cos_theta_i), 0.0f, 1.0f);
    float ei = maxf(eta_i, 1e-4f);
    float et = maxf(eta_t, 1e-4f);
    float eta = ei / et;
    float sin2_t = eta * eta * maxf(0.0f, 1.0f - ci * ci);
    float ct, r_parl, r_perp;
    if (sin2_t >= 1.0f) return 1.0f; /* Total Internal Reflection */
    ct = sqrtf(maxf(0.0f, 1.0f - sin2_t));
    r_parl = (et * ci - ei * ct) / maxf(et * ci + ei * ct, 1e-8f);
    r_perp = (ei * ci - et * ct) / maxf(ei * ci + et * ct, 1e-8f);
    return clampf(0.5f * (r_parl * r_parl + r_perp * r_perp), 0.0f, 1.0f);
}

static float schlick_pow5(float cos_theta) {
    float m = clampf(1.0f - cos_theta, 0.0f, 1.0f);
    float m2 = m * m;
    return m2 * m2 * m;
}

void sage_fresnel_schlick(float cos_theta, const float f0[3], float out_f[3]) {
    float p5 = schlick_pow5(cos_theta);
    int c;
    for (c = 0; c < 3; ++c) {
        float base = clampf(f0[c], 0.0f, 1.0f);
        out_f[c] = clampf(base + (1.0f - base) * p5, 0.0f, 1.0f);
    }
}

/* Adobe/OpenPBR F82-tint conductor Fresnel (Kutz et al. 2021). */
void sage_fresnel_conductor_f82(float cos_theta,
                                const float f0[3],
                                const float f82_tint[3],
                                float out_f[3]) {
    const float mu_bar = 1.0f / 7.0f; /* cos(81.8 deg) */
    const float denom = mu_bar * (1.0f - mu_bar) * (1.0f - mu_bar) *
                        (1.0f - mu_bar) * (1.0f - mu_bar) * (1.0f - mu_bar) * (1.0f - mu_bar);
    const float p5_bar = schlick_pow5(mu_bar);
    float mu = clampf(cos_theta, 0.0f, 1.0f);
    float om = 1.0f - mu;
    float om2 = om * om;
    float om5 = om2 * om2 * om;
    float om6 = om5 * om;
    int c;
    for (c = 0; c < 3; ++c) {
        float r0 = clampf(f0[c], 0.0f, 1.0f);
        float t82 = clampf(f82_tint[c], 0.0f, 1.0f);
        float f_schlick_bar = r0 + (1.0f - r0) * p5_bar;
        float b = f_schlick_bar * (1.0f - t82) / denom;
        float val = r0 + (1.0f - r0) * om5 - b * mu * om6;
        out_f[c] = clampf(val, 0.0f, 1.0f);
    }
}

/* CIE XYZ Gaussian sensitivity curve integration (Belcour & Barla 2017 / glTF KHR_materials_iridescence). */
static void irid_eval_sensitivity(float opd_nm, const float shift[3], float out_xyz[3]) {
    float phase = MAT_TWO_PI * opd_nm * 1.0e-9f;
    static const float val[3] = { 5.4856e-13f, 4.4201e-13f, 5.2481e-13f };
    static const float pos[3] = { 1.6810e+06f, 1.7953e+06f, 2.2084e+06f };
    static const float var[3] = { 4.3278e+09f, 9.3046e+09f, 6.6121e+09f };
    float xyz[3];
    int c;
    for (c = 0; c < 3; ++c) {
        float w = val[c] * sqrtf(MAT_TWO_PI * var[c]);
        xyz[c] = w * cosf(pos[c] * phase + shift[c]) * expf(-var[c] * phase * phase);
    }
    xyz[0] += 9.7470e-14f * sqrtf(MAT_TWO_PI * 4.5282e+09f) *
              cosf(2.2399e+06f * phase + shift[0]) * expf(-4.5282e+09f * phase * phase);
    /* Scale equal-energy XYZ fit to D65 white so opd = 0 maps cleanly to sRGB (1, 1, 1). */
    out_xyz[0] = (xyz[0] / 1.0685e-7f) * 0.95047f;
    out_xyz[1] = (xyz[1] / 1.0685e-7f) * 1.00000f;
    out_xyz[2] = (xyz[2] / 1.0685e-7f) * 1.08883f;
}

void sage_fresnel_thin_film(float outside_ior,
                            float film_ior,
                            float cos_theta_1,
                            float thickness_nm,
                            const float base_f0[3],
                            float out_rgb[3]) {
    static const float kXyzToSrgb[3][3] = {
        {  3.2404542f, -1.5371385f, -0.4985314f },
        { -0.9692660f,  1.8760108f,  0.0415560f },
        {  0.0556434f, -0.2040259f,  1.0572252f }
    };
    float eta1 = maxf(outside_ior, 1.0f);
    float eta2 = maxf(film_ior, 1.0f);
    float c1 = clampf(fabsf(cos_theta_1), 0.0f, 1.0f);
    float eta_ratio, sin2_t2, cos_t2, r12, phi21, r123_c, opd;
    float f23[3], r123[3], r_base[3], phi23[3], phi_sum[3], i_rgb[3];
    float t121;
    int c, m;

    if (thickness_nm <= 1e-3f) {
        sage_fresnel_schlick(c1, base_f0, out_rgb);
        return;
    }

    eta_ratio = eta1 / eta2;
    sin2_t2 = eta_ratio * eta_ratio * maxf(0.0f, 1.0f - c1 * c1);
    if (sin2_t2 >= 1.0f) {
        set_rgb(out_rgb, 1.0f, 1.0f, 1.0f);
        return;
    }
    cos_t2 = sqrtf(maxf(0.0f, 1.0f - sin2_t2));

    /* First interface (outside -> film) reflectance & phase shift (pi if entering denser medium). */
    r12 = sage_fresnel_dielectric(c1, eta1, eta2);
    t121 = 1.0f - r12;
    phi21 = (eta2 > eta1) ? MAT_PI : 0.0f;

    /* Second interface (film -> base) Schlick reflectance & phase shift (pi if entering denser medium). */
    for (c = 0; c < 3; ++c) {
        float bf0 = clampf(base_f0[c], 0.0f, 0.9999f);
        float sqrt_f0 = sqrtf(bf0);
        float base_ior = (1.0f + sqrt_f0) / maxf(1.0f - sqrt_f0, 1e-4f);
        float f0_23 = (base_ior - eta2) / (base_ior + eta2);
        f0_23 *= f0_23;
        f23[c] = clampf(f0_23 + (1.0f - f0_23) * schlick_pow5(cos_t2), 0.0f, 0.9999f);
        phi23[c] = (base_ior > eta2) ? MAT_PI : 0.0f;
        r123_c = clampf(r12 * f23[c], 0.0f, 0.9999f);
        r123[c] = sqrtf(r123_c);
        r_base[c] = (t121 * t121 * f23[c]) / maxf(1.0f - r123_c, 1e-4f);
        i_rgb[c] = r12 + r_base[c];
        phi_sum[c] = phi21 + phi23[c];
    }

    /* Exact two-order Airy Fourier interference expansion in CIE XYZ -> linear sRGB:
     *   C_0 = R12 + (1 - R12)^2 * R23 / (1 - R12*R23)
     *   C_m = -(1 - R12)*(1 - R23) / (1 - R12*R23) * (-sqrt(R12*R23))^m  (m >= 1) */
    opd = 2.0f * eta2 * thickness_nm * cos_t2;
    {
        float factor[3], q_pow[3];
        for (c = 0; c < 3; ++c) {
            float q2 = clampf(r12 * f23[c], 0.0f, 0.9999f);
            factor[c] = ((1.0f - r12) * (1.0f - f23[c])) / maxf(1.0f - q2, 1e-4f);
            q_pow[c] = 1.0f;
        }
        for (m = 1; m <= 2; ++m) {
            float shift_m[3], sm_xyz[3];
            float sign_m = (m & 1) ? 1.0f : -1.0f; /* -(-1)^m = +1 for m=1, -1 for m=2 */
            for (c = 0; c < 3; ++c) {
                q_pow[c] *= r123[c];
                shift_m[c] = (float)m * phi_sum[c];
            }
            irid_eval_sensitivity((float)m * opd, shift_m, sm_xyz);
            for (c = 0; c < 3; ++c) {
                float sm_rgb = kXyzToSrgb[c][0] * sm_xyz[0] +
                               kXyzToSrgb[c][1] * sm_xyz[1] +
                               kXyzToSrgb[c][2] * sm_xyz[2];
                i_rgb[c] += 2.0f * sign_m * factor[c] * q_pow[c] * sm_rgb;
            }
        }
    }

    for (c = 0; c < 3; ++c) {
        out_rgb[c] = clampf(i_rgb[c], 0.0f, 1.0f);
    }
}

float sage_bsdf_ior_to_f0(float ior, float specular_ior_level) {
    float n = maxf(ior, 1.0f);
    float r = (n - 1.0f) / (n + 1.0f);
    return clampf(r * r * clampf(specular_ior_level, 0.0f, 1.0f), 0.0f, 1.0f);
}

void sage_bsdf_beer_lambert(const float attenuation_color[3],
                            float attenuation_distance_m,
                            float distance_m,
                            float out_t[3]) {
    int c;
    if (!out_t) return;
    if (!attenuation_color || attenuation_distance_m <= 1e-6f || distance_m <= 0.0f) {
        set_rgb(out_t, 1.0f, 1.0f, 1.0f);
        return;
    }
    for (c = 0; c < 3; ++c) {
        float col = clampf(attenuation_color[c], 1e-5f, 1.0f);
        float sigma_a = -logf(col) / attenuation_distance_m;
        out_t[c] = clampf(expf(-sigma_a * distance_m), 0.0f, 1.0f);
    }
}

float sage_bsdf_cauchy_ior(float ior_d, float dispersion, float wavelength_nm) {
    float n_d = maxf(ior_d, 1.0f);
    float disp = maxf(dispersion, 0.0f);
    if (disp <= 1e-6f) return n_d;
    /* glTF KHR_materials_dispersion: dispersion = 20 / V_d, V_d = (n_d - 1) / (n_F - n_C).
     * Fraunhofer lines: lambda_C = 656.3 nm, lambda_d = 587.6 nm, lambda_F = 486.1 nm.
     * Cauchy 2-term: n(lambda) = n_d + B * (1/lambda^2 - 1/lambda_d^2),
     * with B = (n_F - n_C) / (1/lambda_F^2 - 1/lambda_C^2). */
    {
        const float inv_c2 = 1.0f / (656.3f * 656.3f);
        const float inv_d2 = 1.0f / (587.6f * 587.6f);
        const float inv_f2 = 1.0f / (486.1f * 486.1f);
        float lam = clampf(wavelength_nm, 300.0f, 1000.0f);
        float dn = (n_d - 1.0f) * (disp / 20.0f);
        float B = dn / (inv_f2 - inv_c2);
        return maxf(1.0f, n_d + B * (1.0f / (lam * lam) - inv_d2));
    }
}

/* =========================================================================
 * Microfacet Anisotropic GGX, VNDF Sampling & Multiscattering LUT
 * =========================================================================*/
void sage_bsdf_roughness_to_alpha(float roughness,
                                  float anisotropy,
                                  float* out_ax,
                                  float* out_ay) {
    float r = clampf(roughness, 0.0f, 1.0f);
    float alpha = r * r;
    float aniso = clampf(anisotropy, -0.99f, 0.99f);
    float aspect = sqrtf(maxf(0.01f, 1.0f - 0.9f * fabsf(aniso)));
    float ax, ay;
    if (aniso >= 0.0f) {
        ax = alpha / aspect;
        ay = alpha * aspect;
    } else {
        ax = alpha * aspect;
        ay = alpha / aspect;
    }
    ax = clampf(ax, 1e-4f, 1.0f);
    ay = clampf(ay, 1e-4f, 1.0f);
    if (out_ax) *out_ax = ax;
    if (out_ay) *out_ay = ay;
}

float sage_bsdf_ggx_d(const float h[3], float ax, float ay) {
    float hx, hy, hz, e;
    if (!h || h[2] <= 0.0f) return 0.0f;
    ax = maxf(ax, 1e-4f);
    ay = maxf(ay, 1e-4f);
    hx = h[0] / ax;
    hy = h[1] / ay;
    hz = h[2];
    e = hx * hx + hy * hy + hz * hz;
    return 1.0f / maxf(MAT_PI * ax * ay * e * e, 1e-20f);
}

float sage_bsdf_ggx_lambda(const float w[3], float ax, float ay) {
    float az, a2_tan2;
    if (!w) return 0.0f;
    az = fabsf(w[2]);
    if (az <= 1e-6f) return 1e6f;
    ax = maxf(ax, 1e-4f);
    ay = maxf(ay, 1e-4f);
    a2_tan2 = (ax * ax * w[0] * w[0] + ay * ay * w[1] * w[1]) / (az * az);
    return 0.5f * (-1.0f + sqrtf(1.0f + maxf(0.0f, a2_tan2)));
}

float sage_bsdf_ggx_g1(const float w[3], float ax, float ay) {
    return 1.0f / (1.0f + sage_bsdf_ggx_lambda(w, ax, ay));
}

float sage_bsdf_ggx_g2(const float wo[3], const float wi[3], float ax, float ay) {
    return 1.0f / (1.0f + sage_bsdf_ggx_lambda(wo, ax, ay) + sage_bsdf_ggx_lambda(wi, ax, ay));
}

void sage_bsdf_ggx_sample_vndf(const float wo_in[3],
                               float ax,
                               float ay,
                               float u1,
                               float u2,
                               float out_h[3]) {
    float v[3], vh[3], t1_vec[3], t2_vec[3], nh[3], h[3];
    float lensq, r, phi, t1, t2, s, tz;
    if (!wo_in || !out_h) return;
    ax = maxf(ax, 1e-4f);
    ay = maxf(ay, 1e-4f);
    u1 = clampf(u1, 0.0f, 0.999999f);
    u2 = clampf(u2, 0.0f, 0.999999f);

    /* Flip into upper hemisphere so sampled microfacet normal always has z >= 0. */
    if (wo_in[2] < 0.0f) {
        v[0] = -wo_in[0]; v[1] = -wo_in[1]; v[2] = -wo_in[2];
    } else {
        v[0] = wo_in[0]; v[1] = wo_in[1]; v[2] = wo_in[2];
    }

    vh[0] = ax * v[0];
    vh[1] = ay * v[1];
    vh[2] = maxf(v[2], 1e-6f);
    v3_normalize(vh, vh);

    lensq = vh[0] * vh[0] + vh[1] * vh[1];
    if (lensq > 1e-12f) {
        float inv = 1.0f / sqrtf(lensq);
        t1_vec[0] = -vh[1] * inv;
        t1_vec[1] = vh[0] * inv;
        t1_vec[2] = 0.0f;
    } else {
        t1_vec[0] = 1.0f; t1_vec[1] = 0.0f; t1_vec[2] = 0.0f;
    }
    v3_cross(vh, t1_vec, t2_vec);

    r = sqrtf(u1);
    phi = MAT_TWO_PI * u2;
    t1 = r * cosf(phi);
    t2 = r * sinf(phi);
    s = 0.5f * (1.0f + vh[2]);
    t2 = (1.0f - s) * sqrtf(maxf(0.0f, 1.0f - t1 * t1)) + s * t2;
    tz = sqrtf(maxf(0.0f, 1.0f - t1 * t1 - t2 * t2));

    nh[0] = t1 * t1_vec[0] + t2 * t2_vec[0] + tz * vh[0];
    nh[1] = t1 * t1_vec[1] + t2 * t2_vec[1] + tz * vh[1];
    nh[2] = t1 * t1_vec[2] + t2 * t2_vec[2] + tz * vh[2];

    h[0] = ax * nh[0];
    h[1] = ay * nh[1];
    h[2] = maxf(0.0f, nh[2]);
    if (!v3_normalize(h, out_h)) {
        out_h[0] = 0.0f; out_h[1] = 0.0f; out_h[2] = 1.0f;
    }
}

float sage_bsdf_ggx_pdf_vndf(const float wo[3], const float h[3], float ax, float ay) {
    float v_dot_h, az;
    if (!wo || !h || h[2] <= 0.0f) return 0.0f;
    az = fabsf(wo[2]);
    if (az <= 1e-6f) return 0.0f;
    v_dot_h = (wo[2] >= 0.0f) ? v3_dot(wo, h) : -v3_dot(wo, h);
    if (v_dot_h <= 0.0f) return 0.0f;
    return sage_bsdf_ggx_g1(wo, ax, ay) * v_dot_h * sage_bsdf_ggx_d(h, ax, ay) / az;
}

float sage_bsdf_ggx_directional_albedo(float cos_theta, float roughness) {
    float mu = clampf(fabsf(cos_theta), 0.0f, 1.0f);
    float r = clampf(roughness, 0.0f, 1.0f);
    float fx = mu * (float)(SAGE_BSDF_GGX_LUT_SIZE - 1u);
    float fy = r * (float)(SAGE_BSDF_GGX_LUT_SIZE - 1u);
    uint32_t x0 = (uint32_t)fx;
    uint32_t y0 = (uint32_t)fy;
    uint32_t x1 = (x0 + 1u < SAGE_BSDF_GGX_LUT_SIZE) ? (x0 + 1u) : x0;
    uint32_t y1 = (y0 + 1u < SAGE_BSDF_GGX_LUT_SIZE) ? (y0 + 1u) : y0;
    float tx = fx - (float)x0;
    float ty = fy - (float)y0;
    float e0 = lerpf(kGgxE[y0][x0], kGgxE[y0][x1], tx);
    float e1 = lerpf(kGgxE[y1][x0], kGgxE[y1][x1], tx);
    return clampf(lerpf(e0, e1, ty), 0.0f, 1.0f);
}

float sage_bsdf_ggx_average_albedo(float roughness) {
    float r = clampf(roughness, 0.0f, 1.0f);
    float fy = r * (float)(SAGE_BSDF_GGX_LUT_SIZE - 1u);
    uint32_t y0 = (uint32_t)fy;
    uint32_t y1 = (y0 + 1u < SAGE_BSDF_GGX_LUT_SIZE) ? (y0 + 1u) : y0;
    float ty = fy - (float)y0;
    return clampf(lerpf(kGgxEAvg[y0], kGgxEAvg[y1], ty), 0.0f, 1.0f);
}

static float radical_inverse_vdc(uint32_t bits) {
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return (float)bits * 2.3283064365386963e-10f;
}

SageResult sage_bsdf_bake_ggx_lut(uint32_t width_mu,
                                  uint32_t height_rough,
                                  uint32_t samples_per_texel,
                                  float* out_e_table,
                                  float* out_e_avg) {
    uint32_t j, i, k;
    if (width_mu < 2u || height_rough < 2u || samples_per_texel == 0u || !out_e_table) {
        return SAGE_ERR_ARGUMENT;
    }
    for (j = 0u; j < height_rough; ++j) {
        float r = (float)j / (float)(height_rough - 1u);
        float a = r * r;
        float* row = out_e_table + (size_t)j * (size_t)width_mu;
        for (i = 0u; i < width_mu; ++i) {
            float mu = maxf(0.002f, (float)i / (float)(width_mu - 1u));
            if (a <= 1e-4f) {
                row[i] = 1.0f;
            } else {
                float wo[3];
                float lam_o, acc = 0.0f;
                wo[0] = sqrtf(maxf(0.0f, 1.0f - mu * mu));
                wo[1] = 0.0f;
                wo[2] = mu;
                lam_o = sage_bsdf_ggx_lambda(wo, a, a);
                for (k = 0u; k < samples_per_texel; ++k) {
                    float u1 = ((float)k + 0.5f) / (float)samples_per_texel;
                    float u2 = radical_inverse_vdc(k);
                    float h[3], vdh, wi[3];
                    sage_bsdf_ggx_sample_vndf(wo, a, a, u1, u2, h);
                    vdh = v3_dot(wo, h);
                    wi[0] = 2.0f * vdh * h[0] - wo[0];
                    wi[1] = 2.0f * vdh * h[1] - wo[1];
                    wi[2] = 2.0f * vdh * h[2] - wo[2];
                    if (wi[2] > 0.0f) {
                        float lam_i = sage_bsdf_ggx_lambda(wi, a, a);
                        acc += (1.0f + lam_o) / (1.0f + lam_o + lam_i);
                    }
                }
                row[i] = clampf(acc / (float)samples_per_texel, 0.0f, 1.0f);
            }
        }
        if (out_e_avg) {
            float integral = 0.0f;
            for (i = 0u; i + 1u < width_mu; ++i) {
                float m0 = (float)i / (float)(width_mu - 1u);
                float m1 = (float)(i + 1u) / (float)(width_mu - 1u);
                float dm = m1 - m0;
                integral += dm * (row[i] * (2.0f * m0 + m1) + row[i + 1u] * (m0 + 2.0f * m1)) / 6.0f;
            }
            out_e_avg[j] = clampf(2.0f * integral, 0.0f, 1.0f);
        }
    }
    return SAGE_OK;
}

/* =========================================================================
 * Individual BRDF Lobes: Fujii Oren-Nayar & Charlie Sheen
 * =========================================================================*/
float sage_bsdf_oren_nayar_eval(const float wo[3], const float wi[3], float diffuse_roughness) {
    float mo, mi, sig, A, B, s, t;
    if (!wo || !wi || wo[2] <= 0.0f || wi[2] <= 0.0f) return 0.0f;
    sig = clampf(diffuse_roughness, 0.0f, 1.0f);
    if (sig <= 1e-5f) return MAT_INV_PI;
    mo = clampf(wo[2], 1e-5f, 1.0f);
    mi = clampf(wi[2], 1e-5f, 1.0f);
    /* Strictly energy-conserving qualitative Fujii Oren-Nayar (denominator 0.295 guarantees E <= 1). */
    A = 1.0f / (1.0f + 0.295f * sig);
    B = sig * A;
    s = v3_dot(wo, wi) - mo * mi;
    t = (s > 0.0f) ? maxf(mo, mi) : 1.0f;
    return maxf(0.0f, MAT_INV_PI * (A + B * (s / t)));
}

static float sheen_l(float x, float alpha_g) {
    float one_m = 1.0f - alpha_g;
    float p = one_m * one_m;
    float a = lerpf(21.5473f, 25.3245f, p);
    float b = lerpf(3.82987f, 3.32435f, p);
    float c = lerpf(0.19823f, 0.16801f, p);
    float d = lerpf(-1.97760f, -1.27393f, p);
    float e = lerpf(-4.32054f, -4.85967f, p);
    return a / (1.0f + b * powf(maxf(x, 1e-4f), c)) + d * x + e;
}

static float sheen_lambda(float cos_t, float alpha_g) {
    float ct = clampf(cos_t, 0.0f, 1.0f);
    float lam;
    if (ct < 0.5f) {
        lam = expf(sheen_l(ct, alpha_g));
    } else {
        lam = expf(2.0f * sheen_l(0.5f, alpha_g) - sheen_l(1.0f - ct, alpha_g));
    }
    /* Estevez-Kulla grazing darkening clamp preventing blow-up at micro-grazing angles. */
    return powf(lam, 1.0f + 2.0f * powf(1.0f - ct, 8.0f));
}

float sage_bsdf_charlie_sheen_eval(const float wo[3], const float wi[3], float sheen_roughness) {
    float h_raw[3], h[3], r, alpha_g, inv_a, sin2_h, sin_h, D, G, denom;
    if (!wo || !wi || wo[2] <= 0.0f || wi[2] <= 0.0f) return 0.0f;
    h_raw[0] = wo[0] + wi[0];
    h_raw[1] = wo[1] + wi[1];
    h_raw[2] = wo[2] + wi[2];
    if (!v3_normalize(h_raw, h) || h[2] <= 0.0f) return 0.0f;

    r = clampf(sheen_roughness, 0.07f, 1.0f);
    alpha_g = clampf(r * r, 0.0049f, 1.0f);
    inv_a = 1.0f / alpha_g;
    sin2_h = maxf(0.0f, 1.0f - h[2] * h[2]);
    sin_h = sqrtf(sin2_h);
    D = (2.0f + inv_a) * powf(maxf(sin_h, 1e-5f), inv_a) / MAT_TWO_PI;
    G = 1.0f / (1.0f + sheen_lambda(wo[2], alpha_g) + sheen_lambda(wi[2], alpha_g));
    denom = maxf(4.0f * wo[2] * wi[2], 1e-4f);
    return maxf(0.0f, (D * G) / denom);
}

/* Smooth conservative directional albedo bound for Charlie sheen attenuation. */
static float sheen_albedo_approx(float cos_t, float sheen_roughness) {
    float mu = clampf(cos_t, 0.0f, 1.0f);
    float r = clampf(sheen_roughness, 0.07f, 1.0f);
    float m = 1.0f - mu;
    float e = lerpf(0.08f, 0.42f, r) + lerpf(0.75f, 0.48f, r) * (m * m * m);
    return clampf(e, 0.0f, 0.95f);
}

SageResult sage_bsdf_bake_dfg_sheen_lut(uint32_t width_mu,
                                        uint32_t height_rough,
                                        uint32_t samples_per_texel,
                                        float* out_rgba32f) {
    uint32_t j, i, k;
    if (width_mu < 2u || height_rough < 2u || samples_per_texel == 0u || !out_rgba32f) {
        return SAGE_ERR_ARGUMENT;
    }

    for (j = 0u; j < height_rough; ++j) {
        float r = (float)j / (float)(height_rough - 1u);
        float a = r * r;
        float e_avg_integral = 0.0f;

        for (i = 0u; i < width_mu; ++i) {
            float mu = maxf(0.002f, (float)i / (float)(width_mu - 1u));
            float wo[3];
            float dfg_a = 0.0f, dfg_b = 0.0f, e_sheen = 0.0f;
            float* px = out_rgba32f + ((size_t)j * (size_t)width_mu + (size_t)i) * 4u;

            wo[0] = sqrtf(maxf(0.0f, 1.0f - mu * mu));
            wo[1] = 0.0f;
            wo[2] = mu;

            if (a <= 1e-4f) {
                float om = clampf(1.0f - mu, 0.0f, 1.0f);
                float om2 = om * om;
                float fc = om2 * om2 * om;
                dfg_a = 1.0f - fc;
                dfg_b = fc;
            } else {
                float lam_o = sage_bsdf_ggx_lambda(wo, a, a);
                float acc_a = 0.0f, acc_b = 0.0f;
                for (k = 0u; k < samples_per_texel; ++k) {
                    float u1 = ((float)k + 0.5f) / (float)samples_per_texel;
                    float u2 = radical_inverse_vdc(k);
                    float h[3], vdh, wi[3];
                    sage_bsdf_ggx_sample_vndf(wo, a, a, u1, u2, h);
                    vdh = clampf(v3_dot(wo, h), 0.0f, 1.0f);
                    wi[0] = 2.0f * vdh * h[0] - wo[0];
                    wi[1] = 2.0f * vdh * h[1] - wo[1];
                    wi[2] = 2.0f * vdh * h[2] - wo[2];
                    if (wi[2] > 0.0f) {
                        float lam_i = sage_bsdf_ggx_lambda(wi, a, a);
                        float weight = (1.0f + lam_o) / (1.0f + lam_o + lam_i);
                        float om = 1.0f - vdh;
                        float om2 = om * om;
                        float fc = om2 * om2 * om;
                        acc_a += weight * (1.0f - fc);
                        acc_b += weight * fc;
                    }
                }
                dfg_a = clampf(acc_a / (float)samples_per_texel, 0.0f, 1.0f);
                dfg_b = clampf(acc_b / (float)samples_per_texel, 0.0f, 1.0f);
            }

            /* Uniform hemisphere QMC integration for Charlie sheen directional albedo E_sheen. */
            {
                float sheen_r = maxf(r, 0.07f);
                float acc_sh = 0.0f;
                for (k = 0u; k < samples_per_texel; ++k) {
                    float u1 = ((float)k + 0.5f) / (float)samples_per_texel;
                    float u2 = radical_inverse_vdc(k);
                    float cos_t = clampf(u1, 1e-4f, 1.0f);
                    float sin_t = sqrtf(maxf(0.0f, 1.0f - cos_t * cos_t));
                    float phi = MAT_TWO_PI * u2;
                    float wi[3];
                    wi[0] = sin_t * cosf(phi);
                    wi[1] = sin_t * sinf(phi);
                    wi[2] = cos_t;
                    acc_sh += sage_bsdf_charlie_sheen_eval(wo, wi, sheen_r) * cos_t * MAT_TWO_PI;
                }
                e_sheen = clampf(acc_sh / (float)samples_per_texel, 0.0f, 1.0f);
            }

            px[0] = dfg_a;
            px[1] = dfg_b;
            px[2] = 0.0f; /* Filled with row E_avg below */
            px[3] = e_sheen;
        }

        /* Integrate E_avg(r) = 2 * integral_0^1 mu * E_ggx(mu, r) dmu */
        for (i = 0u; i + 1u < width_mu; ++i) {
            const float* p0 = out_rgba32f + ((size_t)j * (size_t)width_mu + (size_t)i) * 4u;
            const float* p1 = out_rgba32f + ((size_t)j * (size_t)width_mu + (size_t)(i + 1u)) * 4u;
            float e0 = clampf(p0[0] + p0[1], 0.0f, 1.0f);
            float e1 = clampf(p1[0] + p1[1], 0.0f, 1.0f);
            float m0 = (float)i / (float)(width_mu - 1u);
            float m1 = (float)(i + 1u) / (float)(width_mu - 1u);
            float dm = m1 - m0;
            e_avg_integral += dm * (e0 * (2.0f * m0 + m1) + e1 * (m0 + 2.0f * m1)) / 6.0f;
        }
        {
            float e_avg = clampf(2.0f * e_avg_integral, 0.0f, 1.0f);
            for (i = 0u; i < width_mu; ++i) {
                float* px = out_rgba32f + ((size_t)j * (size_t)width_mu + (size_t)i) * 4u;
                px[2] = e_avg;
            }
        }
    }
    return SAGE_OK;
}

/* =========================================================================
 * IEEE 754 Binary16 Helpers & Equirectangular HDRI IBL Convolution (M16)
 * =========================================================================*/
uint16_t sage_f32_to_f16(float f) {
    uint32_t x, sign, mant, rounded;
    int32_t exp;
    if (!isfinite(f)) return 0u;
    if (f > 65504.0f) f = 65504.0f;
    if (f < -65504.0f) f = -65504.0f;
    memcpy(&x, &f, sizeof(x));
    sign = (x >> 16) & 0x8000u;
    exp = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    mant = x & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x00800000u) >> (uint32_t)(1 - exp);
        return (uint16_t)(sign | ((mant + 0x00001000u) >> 13));
    }
    if (exp >= 31) return (uint16_t)(sign | 0x7BFFu);
    rounded = mant + 0x00001000u;
    if (rounded >= 0x00800000u) {
        rounded = 0u;
        exp++;
        if (exp >= 31) return (uint16_t)(sign | 0x7BFFu);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (rounded >> 13));
}

float sage_f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (uint32_t)((h >> 10) & 0x1Fu);
    uint32_t mant = (uint32_t)(h & 0x03FFu);
    uint32_t bits;
    float out;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            float v = (float)mant * (1.0f / 1024.0f) * (1.0f / 16384.0f);
            return sign ? -v : v;
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static float ibl_smoothstep(float e0, float e1, float x) {
    float t = clampf((x - e0) / maxf(e1 - e0, 1e-5f), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static void equirect_uv_to_dir(float u, float v, float out_dir[3]) {
    float phi = (u - 0.5f) * MAT_TWO_PI;
    float theta = clampf(v, 0.0f, 1.0f) * MAT_PI;
    float sin_t = sinf(theta);
    out_dir[0] = sin_t * cosf(phi);
    out_dir[1] = cosf(theta);
    out_dir[2] = sin_t * sinf(phi);
}

static void sample_equirect_bilinear(const float* src,
                                     uint32_t w,
                                     uint32_t h,
                                     const float dir[3],
                                     float out_rgb[3]) {
    float u = atan2f(dir[2], dir[0]) * (1.0f / MAT_TWO_PI) + 0.5f;
    float v = acosf(clampf(dir[1], -1.0f, 1.0f)) * MAT_INV_PI;
    float fx = u * (float)w - 0.5f;
    float fy = v * (float)h - 0.5f;
    int32_t x0 = (int32_t)floorf(fx);
    int32_t y0 = (int32_t)floorf(fy);
    float tx = fx - (float)x0;
    float ty = fy - (float)y0;
    int32_t x1, y1;
    uint32_t ux0, ux1, uy0, uy1;
    const float* p00;
    const float* p10;
    const float* p01;
    const float* p11;
    int c;

    x0 = ((x0 % (int32_t)w) + (int32_t)w) % (int32_t)w;
    x1 = (x0 + 1) % (int32_t)w;
    if (y0 < 0) { y0 = 0; ty = 0.0f; }
    if (y0 >= (int32_t)h - 1) { y0 = (int32_t)h - 1; y1 = y0; ty = 0.0f; }
    else y1 = y0 + 1;

    ux0 = (uint32_t)x0; ux1 = (uint32_t)x1;
    uy0 = (uint32_t)y0; uy1 = (uint32_t)y1;
    p00 = src + ((size_t)uy0 * (size_t)w + (size_t)ux0) * 4u;
    p10 = src + ((size_t)uy0 * (size_t)w + (size_t)ux1) * 4u;
    p01 = src + ((size_t)uy1 * (size_t)w + (size_t)ux0) * 4u;
    p11 = src + ((size_t)uy1 * (size_t)w + (size_t)ux1) * 4u;
    for (c = 0; c < 3; ++c) {
        float top = p00[c] + (p10[c] - p00[c]) * tx;
        float bot = p01[c] + (p11[c] - p01[c]) * tx;
        out_rgb[c] = maxf(0.0f, top + (bot - top) * ty);
    }
}

SageResult sage_ibl_generate_procedural_hdr(int32_t style,
                                            uint32_t width,
                                            uint32_t height,
                                            float* out_rgba32f) {
    uint32_t y, x;
    if (width < 4u || height < 2u || !out_rgba32f) return SAGE_ERR_ARGUMENT;
    for (y = 0u; y < height; ++y) {
        float v = ((float)y + 0.5f) / (float)height;
        for (x = 0u; x < width; ++x) {
            float u = ((float)x + 0.5f) / (float)width;
            float d[3];
            float rgb[3];
            float* dst = out_rgba32f + ((size_t)y * (size_t)width + (size_t)x) * 4u;
            equirect_uv_to_dir(u, v, d);

            if (style == 1) {
                float sun_dir[3] = { 0.58f, 0.52f, 0.627f };
                float up = clampf(d[1], 0.0f, 1.0f);
                float horizon = powf(1.0f - fabsf(d[1]), 4.0f);
                float sdot = maxf(v3_dot(d, sun_dir), 0.0f);
                float sun_disc = powf(sdot, 256.0f) * 18.0f + powf(sdot, 16.0f) * 1.4f;
                if (d[1] >= 0.0f) {
                    rgb[0] = lerpf(0.75f, 0.16f, powf(up, 0.55f)) + horizon * 0.25f + sun_disc * 1.0f;
                    rgb[1] = lerpf(0.82f, 0.36f, powf(up, 0.55f)) + horizon * 0.20f + sun_disc * 0.88f;
                    rgb[2] = lerpf(0.95f, 0.82f, powf(up, 0.55f)) + horizon * 0.10f + sun_disc * 0.68f;
                } else {
                    float g = clampf(-d[1], 0.0f, 1.0f);
                    rgb[0] = lerpf(0.42f, 0.14f, g);
                    rgb[1] = lerpf(0.40f, 0.13f, g);
                    rgb[2] = lerpf(0.38f, 0.12f, g);
                }
            } else {
                float key_dir[3]  = { 0.62f, 0.55f, 0.56f };
                float fill_dir[3] = { -0.72f, 0.38f, 0.58f };
                float rim_dir[3]  = { -0.15f, 0.72f, -0.68f };
                float up_w = d[1] * 0.5f + 0.5f;
                float k = maxf(v3_dot(d, key_dir), 0.0f);
                float fl = maxf(v3_dot(d, fill_dir), 0.0f);
                float rm = maxf(v3_dot(d, rim_dir), 0.0f);
                float soft_key = ibl_smoothstep(0.84f, 0.94f, k) * 6.5f + powf(k, 8.0f) * 0.45f;
                float soft_fill = ibl_smoothstep(0.80f, 0.92f, fl) * 3.2f + powf(fl, 6.0f) * 0.30f;
                float soft_rim = ibl_smoothstep(0.86f, 0.95f, rm) * 4.5f;
                rgb[0] = lerpf(0.14f, 0.34f, up_w) + soft_key * 1.05f + soft_fill * 0.68f + soft_rim * 0.95f;
                rgb[1] = lerpf(0.14f, 0.36f, up_w) + soft_key * 0.95f + soft_fill * 0.85f + soft_rim * 0.97f;
                rgb[2] = lerpf(0.16f, 0.42f, up_w) + soft_key * 0.82f + soft_fill * 1.15f + soft_rim * 1.02f;
            }
            dst[0] = rgb[0]; dst[1] = rgb[1]; dst[2] = rgb[2]; dst[3] = 1.0f;
        }
    }
    return SAGE_OK;
}

SageResult sage_ibl_convolve_equirect_f32(const float* src_rgba32f,
                                          uint32_t src_w,
                                          uint32_t src_h,
                                          uint32_t irr_w,
                                          uint32_t irr_h,
                                          uint32_t irr_samples,
                                          uint16_t* out_irr_rgba16f,
                                          uint32_t rad_w,
                                          uint32_t rad_h,
                                          uint32_t rad_mip_count,
                                          uint32_t rad_samples,
                                          uint16_t* out_rad_mips_rgba16f) {
    uint32_t y, x, k, m;
    if (!src_rgba32f || src_w < 2u || src_h < 2u) return SAGE_ERR_ARGUMENT;

    if (out_irr_rgba16f && irr_w >= 2u && irr_h >= 2u) {
        uint32_t n_irr = irr_samples > 0u ? irr_samples : 64u;
        for (y = 0u; y < irr_h; ++y) {
            float v = ((float)y + 0.5f) / (float)irr_h;
            for (x = 0u; x < irr_w; ++x) {
                float u = ((float)x + 0.5f) / (float)irr_w;
                float n[3];
                SageBsdfFrame frame;
                float acc[3] = { 0.0f, 0.0f, 0.0f };
                uint16_t* dst = out_irr_rgba16f + ((size_t)y * (size_t)irr_w + (size_t)x) * 4u;

                equirect_uv_to_dir(u, v, n);
                sage_bsdf_frame_from_normal(n, &frame);
                for (k = 0u; k < n_irr; ++k) {
                    float u1 = ((float)k + 0.5f) / (float)n_irr;
                    float u2 = radical_inverse_vdc(k);
                    float r_disk = sqrtf(clampf(u1, 0.0f, 1.0f));
                    float phi = MAT_TWO_PI * u2;
                    float local_l[3], world_l[3], srgb[3];
                    local_l[0] = r_disk * cosf(phi);
                    local_l[1] = r_disk * sinf(phi);
                    local_l[2] = sqrtf(maxf(0.0f, 1.0f - u1));
                    sage_bsdf_frame_to_world(&frame, local_l, world_l);
                    sample_equirect_bilinear(src_rgba32f, src_w, src_h, world_l, srgb);
                    acc[0] += srgb[0];
                    acc[1] += srgb[1];
                    acc[2] += srgb[2];
                }
                dst[0] = sage_f32_to_f16(acc[0] / (float)n_irr);
                dst[1] = sage_f32_to_f16(acc[1] / (float)n_irr);
                dst[2] = sage_f32_to_f16(acc[2] / (float)n_irr);
                dst[3] = sage_f32_to_f16(1.0f);
            }
        }
    }

    if (out_rad_mips_rgba16f && rad_w >= 2u && rad_h >= 2u && rad_mip_count >= 1u) {
        uint32_t n_rad = rad_samples > 0u ? rad_samples : 64u;
        uint32_t mw = rad_w;
        uint32_t mh = rad_h;
        size_t out_cursor = 0u;

        for (m = 0u; m < rad_mip_count; ++m) {
            float rough = (rad_mip_count > 1u)
                              ? ((float)m / (float)(rad_mip_count - 1u))
                              : 0.0f;
            float a = rough * rough;
            float a2 = a * a;
            uint32_t scount = (m == 0u) ? 1u : n_rad;

            for (y = 0u; y < mh; ++y) {
                float v = ((float)y + 0.5f) / (float)mh;
                for (x = 0u; x < mw; ++x) {
                    float u = ((float)x + 0.5f) / (float)mw;
                    float R[3];
                    uint16_t* dst = out_rad_mips_rgba16f + (out_cursor + (size_t)y * (size_t)mw + (size_t)x) * 4u;
                    equirect_uv_to_dir(u, v, R);

                    if (m == 0u || a <= 1e-4f) {
                        float srgb[3];
                        sample_equirect_bilinear(src_rgba32f, src_w, src_h, R, srgb);
                        dst[0] = sage_f32_to_f16(srgb[0]);
                        dst[1] = sage_f32_to_f16(srgb[1]);
                        dst[2] = sage_f32_to_f16(srgb[2]);
                        dst[3] = sage_f32_to_f16(1.0f);
                    } else {
                        SageBsdfFrame frame;
                        float acc[3] = { 0.0f, 0.0f, 0.0f };
                        float wsum = 0.0f;
                        sage_bsdf_frame_from_normal(R, &frame);
                        for (k = 0u; k < scount; ++k) {
                            float u1 = ((float)k + 0.5f) / (float)scount;
                            float u2 = radical_inverse_vdc(k);
                            float phi = MAT_TWO_PI * u2;
                            float cos_t = sqrtf(clampf((1.0f - u1) / (1.0f + (a2 - 1.0f) * u1), 0.0f, 1.0f));
                            float sin_t = sqrtf(maxf(0.0f, 1.0f - cos_t * cos_t));
                            float local_h[3], world_h[3], world_l[3], rdh, ndl;
                            local_h[0] = sin_t * cosf(phi);
                            local_h[1] = sin_t * sinf(phi);
                            local_h[2] = cos_t;
                            sage_bsdf_frame_to_world(&frame, local_h, world_h);
                            rdh = v3_dot(R, world_h);
                            world_l[0] = 2.0f * rdh * world_h[0] - R[0];
                            world_l[1] = 2.0f * rdh * world_h[1] - R[1];
                            world_l[2] = 2.0f * rdh * world_h[2] - R[2];
                            ndl = v3_dot(R, world_l);
                            if (ndl > 0.0f) {
                                float srgb[3];
                                sample_equirect_bilinear(src_rgba32f, src_w, src_h, world_l, srgb);
                                acc[0] += srgb[0] * ndl;
                                acc[1] += srgb[1] * ndl;
                                acc[2] += srgb[2] * ndl;
                                wsum += ndl;
                            }
                        }
                        if (wsum > 1e-5f) {
                            dst[0] = sage_f32_to_f16(acc[0] / wsum);
                            dst[1] = sage_f32_to_f16(acc[1] / wsum);
                            dst[2] = sage_f32_to_f16(acc[2] / wsum);
                        } else {
                            dst[0] = dst[1] = dst[2] = 0u;
                        }
                        dst[3] = sage_f32_to_f16(1.0f);
                    }
                }
            }
            out_cursor += (size_t)mw * (size_t)mh;
            mw = mw > 1u ? mw / 2u : 1u;
            mh = mh > 1u ? mh / 2u : 1u;
        }
    }
    return SAGE_OK;
}

/* =========================================================================
 * Refraction Utility & Unified Layered BSDF (BRDF + BTDF)
 * =========================================================================*/
int sage_bsdf_refract(const float wo[3],
                      const float h[3],
                      float eta_o,
                      float eta_i,
                      float out_wi[3]) {
    float hn[3], cos_o, eta, sin2_t, cos_t;
    if (!wo || !h || !out_wi) return 0;
    cos_o = v3_dot(wo, h);
    if (cos_o < 0.0f) {
        hn[0] = -h[0]; hn[1] = -h[1]; hn[2] = -h[2];
        cos_o = -cos_o;
    } else {
        hn[0] = h[0]; hn[1] = h[1]; hn[2] = h[2];
    }
    eta = maxf(eta_o, 1e-4f) / maxf(eta_i, 1e-4f);
    sin2_t = eta * eta * maxf(0.0f, 1.0f - cos_o * cos_o);
    if (sin2_t >= 1.0f) return 0; /* Total Internal Reflection */
    cos_t = sqrtf(maxf(0.0f, 1.0f - sin2_t));
    out_wi[0] = -eta * wo[0] + (eta * cos_o - cos_t) * hn[0];
    out_wi[1] = -eta * wo[1] + (eta * cos_o - cos_t) * hn[1];
    out_wi[2] = -eta * wo[2] + (eta * cos_o - cos_t) * hn[2];
    return v3_normalize(out_wi, out_wi);
}

static void reflect_dir(const float wo[3], const float h[3], float out_wi[3]) {
    float d = 2.0f * v3_dot(wo, h);
    out_wi[0] = d * h[0] - wo[0];
    out_wi[1] = d * h[1] - wo[1];
    out_wi[2] = d * h[2] - wo[2];
}

static void sample_cosine_hemisphere(float u1, float u2, float out_wi[3]) {
    float r = sqrtf(clampf(u1, 0.0f, 1.0f));
    float phi = MAT_TWO_PI * clampf(u2, 0.0f, 1.0f);
    out_wi[0] = r * cosf(phi);
    out_wi[1] = r * sinf(phi);
    out_wi[2] = sqrtf(maxf(0.0f, 1.0f - r * r));
}

static int is_delta_alpha(float ax, float ay) {
    return maxf(ax, ay) <= SAGE_BSDF_DELTA_ALPHA;
}

static void eval_dielectric_fresnel_rgb(const SageMaterialDesc* m,
                                        float cos_oh,
                                        float eta_o,
                                        float eta_i,
                                        float out_f[3]) {
    float f_base = sage_fresnel_dielectric(cos_oh, eta_o, eta_i);
    float f_spec[3];
    int c;
    /* Scale by KHR_materials_specular level & tint symmetrically for non-TIR rays. */
    if (f_base >= 0.999999f) {
        set_rgb(f_spec, 1.0f, 1.0f, 1.0f);
    } else {
        float lvl = m->specular_ior_level;
        for (c = 0; c < 3; ++c) {
            f_spec[c] = clampf(f_base * lvl * m->specular_tint[c], 0.0f, 1.0f);
        }
    }

    if (m->iridescence > 1e-4f && m->iridescence_thickness_nm > 1e-3f && eta_o <= eta_i) {
        int is_thin_film_in_air = ((m->shading_flags & SAGE_MAT_FLAG_THIN_WALLED) != 0u) &&
                                  (m->transmission > 0.5f);
        float f0_val = is_thin_film_in_air ? 0.0f : sage_bsdf_ior_to_f0(m->ior, m->specular_ior_level);
        float f0_rgb[3], f_irid[3];
        for (c = 0; c < 3; ++c) f0_rgb[c] = clampf(f0_val * m->specular_tint[c], 0.0f, 1.0f);
        sage_fresnel_thin_film(eta_o, m->iridescence_ior, cos_oh,
                               m->iridescence_thickness_nm, f0_rgb, f_irid);
        for (c = 0; c < 3; ++c) {
            out_f[c] = clampf(lerpf(f_spec[c], f_irid[c], m->iridescence), 0.0f, 1.0f);
        }
    } else {
        out_f[0] = f_spec[0]; out_f[1] = f_spec[1]; out_f[2] = f_spec[2];
    }
}

static void eval_conductor_fresnel_rgb(const SageMaterialDesc* m,
                                       float cos_oh,
                                       float out_f[3]) {
    float f0[3], f_cond[3];
    int c;
    for (c = 0; c < 3; ++c) f0[c] = clampf(m->base_color[c] * m->base_weight, 0.0f, 1.0f);
    sage_fresnel_conductor_f82(cos_oh, f0, m->f82_tint, f_cond);
    if (m->iridescence > 1e-4f && m->iridescence_thickness_nm > 1e-3f) {
        float f_irid[3];
        sage_fresnel_thin_film(1.0f, m->iridescence_ior, cos_oh,
                               m->iridescence_thickness_nm, f0, f_irid);
        for (c = 0; c < 3; ++c) {
            out_f[c] = clampf(lerpf(f_cond[c], f_irid[c], m->iridescence), 0.0f, 1.0f);
        }
    } else {
        out_f[0] = f_cond[0]; out_f[1] = f_cond[1]; out_f[2] = f_cond[2];
    }
}

/* Computes symmetric Kulla-Conty multiscattering factor f_ms(mu_o, mu_i) / F_ms. */
static float ggx_multiscatter_geo(float mu_o, float mu_i, float rough) {
    float eo = sage_bsdf_ggx_directional_albedo(mu_o, rough);
    float ei = sage_bsdf_ggx_directional_albedo(mu_i, rough);
    float eavg = sage_bsdf_ggx_average_albedo(rough);
    float denom = 1.0f - eavg;
    if (denom <= 1e-5f) return 0.0f;
    return maxf(0.0f, ((1.0f - eo) * (1.0f - ei)) / (MAT_PI * denom));
}

/* Exact average reflectance 2 * int_0^1 F_schlick(mu) mu dmu = (20*f0 + 1)/21. */
static float fresnel_ms_term(float f_avg, float e_avg) {
    float denom = 1.0f - f_avg * (1.0f - e_avg);
    if (denom <= 1e-5f) return f_avg;
    return clampf((f_avg * f_avg * e_avg) / denom, 0.0f, 1.0f);
}

/* Symmetric layer attenuation factors (guarantees exact Helmholtz reciprocity). */
static float coat_trans_1way(const SageMaterialDesc* m, float mu) {
    if (m->coat_weight <= 1e-5f) return 1.0f;
    return 1.0f - m->coat_weight * sage_fresnel_dielectric(mu, 1.0f, m->coat_ior);
}

static float sheen_trans_1way(const SageMaterialDesc* m, float mu) {
    if (m->sheen_weight <= 1e-5f) return 1.0f;
    return 1.0f - m->sheen_weight * max3f(m->sheen_color) *
                  sheen_albedo_approx(mu, m->sheen_roughness);
}

typedef struct BsdfLobeProbs {
    float p_coat;
    float p_metal;
    float p_diel_glass; /* Unified dielectric refl+trans using F(wo·h) when linked alpha */
    float p_diel_spec;  /* Separate dielectric specular (when trans_rough != rough or trans==0) */
    float p_diel_trans; /* Separate dielectric transmission (when trans_rough != rough) */
    float p_cos;        /* Cosine-weighted hemisphere (diffuse + SSS + multiscatter + sheen) */
    int linked_glass;   /* 1 if rough solid dielectric shares single VNDF h for refl+trans */
    int thin_walled;
    float ax, ay;
    float ax_t, ay_t;
    float a_coat;
    float rough_t;
    float eta_o, eta_i;
    int exiting_solid;
} BsdfLobeProbs;

static void compute_lobe_probs(const SageMaterialDesc* m,
                               const float wo[3],
                               BsdfLobeProbs* out) {
    float mu_o = clampf(fabsf(wo[2]), 1e-5f, 1.0f);
    float diel = 1.0f - m->metallic;
    float w_coat = 0.0f, w_metal = 0.0f, w_glass = 0.0f;
    float w_spec = 0.0f, w_trans = 0.0f, w_cos = 0.0f, sum;
    int ms_on = (m->shading_flags & SAGE_MAT_FLAG_MULTISCATTER) != 0u;

    memset(out, 0, sizeof(*out));
    out->thin_walled = (m->shading_flags & SAGE_MAT_FLAG_THIN_WALLED) != 0u;
    out->rough_t = (m->transmission_roughness < 0.0f) ? m->roughness : m->transmission_roughness;
    sage_bsdf_roughness_to_alpha(m->roughness, m->anisotropy, &out->ax, &out->ay);
    sage_bsdf_roughness_to_alpha(out->rough_t, m->anisotropy, &out->ax_t, &out->ay_t);
    out->a_coat = clampf(m->coat_roughness * m->coat_roughness, 1e-4f, 1.0f);

    if (out->thin_walled) {
        out->eta_o = 1.0f;
        out->eta_i = 1.0f;
        out->exiting_solid = 0;
    } else if (wo[2] < 0.0f) {
        out->eta_o = m->ior;
        out->eta_i = 1.0f;
        out->exiting_solid = 1;
        if (diel > 1e-4f && m->transmission > 1e-4f) {
            out->linked_glass = (fabsf(out->rough_t - m->roughness) <= 1e-4f);
            if (out->linked_glass) {
                out->p_diel_glass = 1.0f;
            } else {
                float f_est = sage_fresnel_dielectric(mu_o, out->eta_o, out->eta_i);
                float pr = is_delta_alpha(out->ax_t, out->ay_t) ? f_est : clampf(f_est, 0.1f, 0.9f);
                out->p_diel_spec = pr;
                out->p_diel_trans = 1.0f - pr;
            }
        }
        return;
    } else {
        out->eta_o = 1.0f;
        out->eta_i = m->ior;
        out->exiting_solid = 0;
    }

    /* Exterior hemisphere (wo.z > 0, or flipped thin-walled / double-sided). */
    {
        float t_s = sheen_trans_1way(m, mu_o);
        float t_c = coat_trans_1way(m, mu_o);
        float f_coat = m->coat_weight * sage_fresnel_dielectric(mu_o, 1.0f, m->coat_ior);

        if (m->sheen_weight > 1e-4f) {
            w_cos += m->sheen_weight * max3f(m->sheen_color) * sheen_albedo_approx(mu_o, m->sheen_roughness);
        }
        if (m->coat_weight > 1e-4f) {
            w_coat = t_s * maxf(f_coat, 0.04f * m->coat_weight);
            if (ms_on && !is_delta_alpha(out->a_coat, out->a_coat)) {
                w_cos += t_s * m->coat_weight * 0.05f * (1.0f - sage_bsdf_ggx_directional_albedo(mu_o, m->coat_roughness));
            }
        }
        if (m->metallic > 1e-4f) {
            float e_m = sage_bsdf_ggx_directional_albedo(mu_o, m->roughness);
            float base_l = maxf(0.05f, lumaf(m->base_color) * m->base_weight);
            w_metal = t_s * t_c * m->metallic * base_l * e_m;
            if (ms_on && !is_delta_alpha(out->ax, out->ay)) {
                w_cos += t_s * t_c * m->metallic * base_l * (1.0f - e_m);
            }
        }
        if (diel > 1e-4f) {
            float f_d[3];
            float f_dl;
            eval_dielectric_fresnel_rgb(m, mu_o, 1.0f, m->ior, f_d);
            f_dl = max3f(f_d);
            if (!out->thin_walled && m->transmission >= 0.999f &&
                fabsf(out->rough_t - m->roughness) <= 1e-4f && fabsf(m->ior - 1.0f) > 0.0001f) {
                out->linked_glass = 1;
                w_glass = t_s * t_c * diel;
            } else {
                if (f_dl > 1e-5f || fabsf(m->ior - 1.0f) > 0.0001f || m->iridescence > 1e-4f) {
                    w_spec = t_s * t_c * diel * maxf(f_dl, 0.04f * m->specular_ior_level);
                }
                if (m->transmission > 1e-4f) {
                    w_trans = t_s * t_c * diel * m->transmission * maxf(1.0f - f_dl, 0.05f);
                }
                if (1.0f - m->transmission > 1e-4f) {
                    float diff_a = lerpf(lumaf(m->base_color) * m->base_weight,
                                         lumaf(m->subsurface_color),
                                         m->subsurface_weight);
                    w_cos += t_s * t_c * diel * (1.0f - m->transmission) *
                             (1.0f - f_dl) * maxf(diff_a, 0.02f);
                }
                if (ms_on && (1.0f - m->transmission) > 1e-4f && !is_delta_alpha(out->ax, out->ay)) {
                    w_cos += t_s * t_c * diel * (1.0f - m->transmission) * f_dl *
                             (1.0f - sage_bsdf_ggx_directional_albedo(mu_o, m->roughness));
                }
            }
        }
    }

    sum = w_coat + w_metal + w_glass + w_spec + w_trans + w_cos;
    if (sum <= 1e-8f) return;
    out->p_coat = w_coat / sum;
    out->p_metal = w_metal / sum;
    out->p_diel_glass = w_glass / sum;
    out->p_diel_spec = w_spec / sum;
    out->p_diel_trans = w_trans / sum;
    out->p_cos = w_cos / sum;
}

static void eval_walter_btdf(const SageMaterialDesc* m,
                             const float wo[3],
                             const float wi[3],
                             float ax,
                             float ay,
                             float eta_o,
                             float eta_i,
                             SageBsdfTransportMode mode,
                             float out_f[3]) {
    float h_raw[3], h[3], doh, dih, denom, D, G, scale, F[3], base_tint;
    int c;
    set_rgb(out_f, 0.0f, 0.0f, 0.0f);
    if (wo[2] * wi[2] >= 0.0f) return;
    if (is_delta_alpha(ax, ay)) return;
    if (fabsf(eta_o - eta_i) <= 1e-5f) return; /* IOR == 1 is straight-through delta */

    h_raw[0] = eta_o * wo[0] + eta_i * wi[0];
    h_raw[1] = eta_o * wo[1] + eta_i * wi[1];
    h_raw[2] = eta_o * wo[2] + eta_i * wi[2];
    if (!v3_normalize(h_raw, h)) return;
    if (h[2] < 0.0f) {
        h[0] = -h[0]; h[1] = -h[1]; h[2] = -h[2];
    }
    if (h[2] <= 1e-6f) return;

    doh = v3_dot(wo, h);
    dih = v3_dot(wi, h);
    /* Must lie on opposite sides of the microfacet normal h. */
    if (doh * dih >= 0.0f) return;

    denom = eta_o * doh + eta_i * dih;
    if (denom * denom <= 1e-12f) return;

    D = sage_bsdf_ggx_d(h, ax, ay);
    G = sage_bsdf_ggx_g2(wo, wi, ax, ay);
    /* Exact unpolarized dielectric Fresnel is strictly symmetric: F(|doh|, eta_o, eta_i) == F(|dih|, eta_i, eta_o). */
    eval_dielectric_fresnel_rgb(m, fabsf(doh), eta_o, eta_i, F);

    {
        float eta_num = (mode == SAGE_BSDF_TRANSPORT_RADIANCE) ? (eta_o * eta_o) : (eta_i * eta_i);
        scale = (D * G * fabsf(doh) * fabsf(dih) * eta_num) /
                maxf(fabsf(wo[2]) * fabsf(wi[2]) * denom * denom, 1e-12f);
    }

    for (c = 0; c < 3; ++c) {
        /* Use pure symmetric sqrt/linear base tint across boundary. */
        base_tint = clampf(m->base_color[c] * m->base_weight, 0.0f, 1.0f);
        out_f[c] = maxf(0.0f, base_tint * (1.0f - F[c]) * scale);
    }
}

static void bsdf_eval_medium(const SageMaterialDesc* in_mat,
                    float exterior_ior,
                    const float wo_in[3],
                    const float wi_in[3],
                    SageBsdfTransportMode mode,
                    float out_f[3]) {
    SageMaterialDesc m;
    float wo[3], wi[3];
    float ax, ay, ax_t, ay_t, a_coat, rough_t;
    int thin_walled, double_sided, ms_on;
    int c;

    if (!out_f) return;
    set_rgb(out_f, 0.0f, 0.0f, 0.0f);
    if (!in_mat || !wo_in || !wi_in) return;
    if (!v3_normalize(wo_in, wo) || !v3_normalize(wi_in, wi)) return;
    if (fabsf(wo[2]) <= 1e-6f || fabsf(wi[2]) <= 1e-6f) return;

    m = *in_mat;
    sage_material_sanitize(&m);
    /* Relative IOR may be below one (e.g. air bubble in water). Keep this
     * transport state separate from the sanitized authored material. */
    m.ior /= exterior_ior;
    m.coat_ior /= exterior_ior;
    if ((m.shading_flags & SAGE_MAT_FLAG_UNLIT) != 0u) return;

    thin_walled = (m.shading_flags & SAGE_MAT_FLAG_THIN_WALLED) != 0u;
    double_sided = (m.shading_flags & SAGE_MAT_FLAG_DOUBLE_SIDED) != 0u;
    ms_on = (m.shading_flags & SAGE_MAT_FLAG_MULTISCATTER) != 0u;

    rough_t = (m.transmission_roughness < 0.0f) ? m.roughness : m.transmission_roughness;
    sage_bsdf_roughness_to_alpha(m.roughness, m.anisotropy, &ax, &ay);
    sage_bsdf_roughness_to_alpha(rough_t, m.anisotropy, &ax_t, &ay_t);
    a_coat = clampf(m.coat_roughness * m.coat_roughness, 1e-4f, 1.0f);

    /* Thin-walled or double-sided opaque flips local frame symmetrically when viewing backside. */
    if ((thin_walled || (double_sided && m.transmission <= 1e-4f)) && wo[2] < 0.0f) {
        wo[2] = -wo[2];
        wi[2] = -wi[2];
    }

    /* Solid interior dielectric reflection (wo.z < 0 && wi.z < 0). */
    if (wo[2] < 0.0f && wi[2] < 0.0f) {
        float diel = 1.0f - m.metallic;
        if (diel > 1e-4f && m.transmission > 1e-4f && !is_delta_alpha(ax, ay)) {
            float h_raw[3], h[3], doh, D, G, F;
            h_raw[0] = -(wo[0] + wi[0]);
            h_raw[1] = -(wo[1] + wi[1]);
            h_raw[2] = -(wo[2] + wi[2]);
            if (v3_normalize(h_raw, h) && h[2] > 0.0f) {
                doh = fabsf(v3_dot(wo, h));
                D = sage_bsdf_ggx_d(h, ax, ay);
                G = sage_bsdf_ggx_g2(wo, wi, ax, ay);
                F = sage_fresnel_dielectric(doh, m.ior, 1.0f);
                {
                    float v = diel * m.transmission * F * D * G /
                              maxf(4.0f * fabsf(wo[2]) * fabsf(wi[2]), 1e-8f);
                    set_rgb(out_f, v, v, v);
                }
            }
        }
        return;
    }

    /* Transmission across interface (wo.z * wi.z < 0). */
    if (wo[2] * wi[2] < 0.0f) {
        float diel = 1.0f - m.metallic;
        if (diel <= 1e-4f || m.transmission <= 1e-4f) return;

        if (thin_walled) {
            /* Mirrored-hemisphere symmetric rough thin-walled transmission (eta = 1). */
            if (!is_delta_alpha(ax_t, ay_t)) {
                float wi_m[3], h_raw[3], h[3], doh, D, G, F[3], t_top;
                wi_m[0] = wi[0]; wi_m[1] = wi[1]; wi_m[2] = -wi[2];
                h_raw[0] = wo[0] + wi_m[0];
                h_raw[1] = wo[1] + wi_m[1];
                h_raw[2] = wo[2] + wi_m[2];
                if (v3_normalize(h_raw, h) && h[2] > 0.0f) {
                    doh = clampf(v3_dot(wo, h), 0.0f, 1.0f);
                    D = sage_bsdf_ggx_d(h, ax_t, ay_t);
                    G = sage_bsdf_ggx_g2(wo, wi_m, ax_t, ay_t);
                    eval_dielectric_fresnel_rgb(&m, doh, 1.0f, m.ior, F);
                    t_top = sheen_trans_1way(&m, wo[2]) * sheen_trans_1way(&m, wi_m[2]) *
                            coat_trans_1way(&m, wo[2]) * coat_trans_1way(&m, wi_m[2]);
                    for (c = 0; c < 3; ++c) {
                        float tint = m.base_color[c] * m.base_weight;
                        float ct = lerpf(1.0f, m.coat_tint[c], m.coat_weight);
                        out_f[c] = maxf(0.0f, diel * m.transmission * t_top * ct * tint *
                                        (1.0f - F[c]) * D * G /
                                        maxf(4.0f * wo[2] * wi_m[2], 1e-8f));
                    }
                }
            }
            return;
        }

        /* Solid dielectric Walter et al. 2007 microfacet refraction. */
        {
            float eta_o = (wo[2] > 0.0f) ? 1.0f : m.ior;
            float eta_i = (wo[2] > 0.0f) ? m.ior : 1.0f;
            float mu_ext = (wo[2] > 0.0f) ? wo[2] : wi[2];
            float t_ext = sheen_trans_1way(&m, mu_ext) * coat_trans_1way(&m, mu_ext);
            float btdf[3];
            eval_walter_btdf(&m, wo, wi, ax_t, ay_t, eta_o, eta_i, mode, btdf);
            for (c = 0; c < 3; ++c) {
                float ct = lerpf(1.0f, m.coat_tint[c], m.coat_weight);
                out_f[c] = diel * m.transmission * t_ext * ct * btdf[c];
            }
        }
        return;
    }

    /* Upper-hemisphere reflection (wo.z > 0 && wi.z > 0). */
    {
        float mo = wo[2];
        float mi = wi[2];
        float h_raw[3], h[3];
        int has_h;
        float t_sheen = sheen_trans_1way(&m, mo) * sheen_trans_1way(&m, mi);
        float t_coat = coat_trans_1way(&m, mo) * coat_trans_1way(&m, mi);
        float diel = 1.0f - m.metallic;
        float res[3] = { 0.0f, 0.0f, 0.0f };

        h_raw[0] = wo[0] + wi[0];
        h_raw[1] = wo[1] + wi[1];
        h_raw[2] = wo[2] + wi[2];
        has_h = v3_normalize(h_raw, h) && (h[2] > 0.0f);

        /* 1. Sheen layer (Charlie microfiber). */
        if (m.sheen_weight > 1e-4f) {
            float sh = m.sheen_weight * sage_bsdf_charlie_sheen_eval(wo, wi, m.sheen_roughness);
            for (c = 0; c < 3; ++c) res[c] += sh * m.sheen_color[c];
        }

        /* 2. Clearcoat dielectric layer. */
        if (m.coat_weight > 1e-4f && !is_delta_alpha(a_coat, a_coat) && has_h) {
            float doh = clampf(v3_dot(wo, h), 0.0f, 1.0f);
            float D = sage_bsdf_ggx_d(h, a_coat, a_coat);
            float G = sage_bsdf_ggx_g2(wo, wi, a_coat, a_coat);
            float Fc = sage_fresnel_dielectric(doh, 1.0f, m.coat_ior);
            float coat_val = t_sheen * m.coat_weight * (Fc * D * G) / maxf(4.0f * mo * mi, 1e-8f);
            if (ms_on) {
                float f0c = sage_bsdf_ior_to_f0(m.coat_ior, 1.0f);
                float favg = (20.0f * f0c + 1.0f) / 21.0f;
                float eavg = sage_bsdf_ggx_average_albedo(m.coat_roughness);
                coat_val += t_sheen * m.coat_weight *
                            fresnel_ms_term(favg, eavg) *
                            ggx_multiscatter_geo(mo, mi, m.coat_roughness);
            }
            for (c = 0; c < 3; ++c) res[c] += coat_val;
        }

        /* 3. Base layer (attenuated symmetrically by sheen + clearcoat + coat tint). */
        {
            float base_atten[3];
            for (c = 0; c < 3; ++c) {
                base_atten[c] = t_sheen * t_coat * lerpf(1.0f, m.coat_tint[c], m.coat_weight);
            }

            /* 3a. Metallic conductor BRDF + Kulla-Conty multiscattering compensation. */
            if (m.metallic > 1e-4f && !is_delta_alpha(ax, ay) && has_h) {
                float doh = clampf(v3_dot(wo, h), 0.0f, 1.0f);
                float D = sage_bsdf_ggx_d(h, ax, ay);
                float G = sage_bsdf_ggx_g2(wo, wi, ax, ay);
                float F[3];
                float geo = (D * G) / maxf(4.0f * mo * mi, 1e-8f);
                float ms_geo = ms_on ? ggx_multiscatter_geo(mo, mi, m.roughness) : 0.0f;
                float eavg = ms_on ? sage_bsdf_ggx_average_albedo(m.roughness) : 1.0f;
                eval_conductor_fresnel_rgb(&m, doh, F);
                for (c = 0; c < 3; ++c) {
                    float f_ss = F[c] * geo;
                    float f_ms = 0.0f;
                    if (ms_on && ms_geo > 0.0f) {
                        float f0c = clampf(m.base_color[c] * m.base_weight, 0.0f, 1.0f);
                        float favg = clampf((20.0f * f0c + 1.0f) / 21.0f *
                                            lerpf(1.0f, m.f82_tint[c], 0.15f), 0.0f, 1.0f);
                        /* Preserve exact white-furnace unity when f0 == 1 and f82 == 1. */
                        if (f0c >= 0.9999f && m.f82_tint[c] >= 0.9999f && m.iridescence <= 1e-4f) {
                            favg = 1.0f;
                        }
                        f_ms = fresnel_ms_term(favg, eavg) * ms_geo;
                    }
                    res[c] += base_atten[c] * m.metallic * (f_ss + f_ms);
                }
            }

            /* 3b. Dielectric specular BRDF + energy-conserving Fujii Oren-Nayar diffuse. */
            if (diel > 1e-4f) {
                float opaque_frac = 1.0f - m.transmission;
                if (!is_delta_alpha(ax, ay) && has_h) {
                    float doh = clampf(v3_dot(wo, h), 0.0f, 1.0f);
                    float D = sage_bsdf_ggx_d(h, ax, ay);
                    float G = sage_bsdf_ggx_g2(wo, wi, ax, ay);
                    float F[3];
                    float geo = (D * G) / maxf(4.0f * mo * mi, 1e-8f);
                    float ms_geo = (ms_on && opaque_frac > 1e-4f)
                                       ? ggx_multiscatter_geo(mo, mi, m.roughness)
                                       : 0.0f;
                    float eavg = sage_bsdf_ggx_average_albedo(m.roughness);
                    eval_dielectric_fresnel_rgb(&m, doh, 1.0f, m.ior, F);
                    for (c = 0; c < 3; ++c) {
                        float f_ms = 0.0f;
                        if (ms_geo > 0.0f) {
                            float f0d = sage_bsdf_ior_to_f0(m.ior, m.specular_ior_level) *
                                        m.specular_tint[c];
                            float favg = (20.0f * f0d + 1.0f) / 21.0f;
                            f_ms = opaque_frac * fresnel_ms_term(favg, eavg) * ms_geo;
                        }
                        res[c] += base_atten[c] * diel * (F[c] * geo + f_ms);
                    }
                }

                if (opaque_frac > 1e-4f) {
                    float f_o[3], f_i[3];
                    float eo = sage_bsdf_ggx_directional_albedo(mo, m.roughness);
                    float ei = sage_bsdf_ggx_directional_albedo(mi, m.roughness);
                    float on_val = sage_bsdf_oren_nayar_eval(wo, wi, m.diffuse_roughness);
                    eval_dielectric_fresnel_rgb(&m, mo, 1.0f, m.ior, f_o);
                    eval_dielectric_fresnel_rgb(&m, mi, 1.0f, m.ior, f_i);
                    for (c = 0; c < 3; ++c) {
                        float kd_o = maxf(0.0f, 1.0f - f_o[c] * eo);
                        float kd_i = maxf(0.0f, 1.0f - f_i[c] * ei);
                        float alb = lerpf(m.base_color[c] * m.base_weight,
                                          m.subsurface_color[c],
                                          m.subsurface_weight);
                        res[c] += base_atten[c] * diel * opaque_frac * (kd_o * kd_i) * alb * on_val;
                    }
                }
            }
        }

        for (c = 0; c < 3; ++c) {
            out_f[c] = isfinite(res[c]) ? maxf(0.0f, res[c]) : 0.0f;
        }
    }
}

static float bsdf_pdf_medium(const SageMaterialDesc* in_mat,
                    float exterior_ior,
                    const float wo_in[3],
                    const float wi_in[3]) {
    SageMaterialDesc m;
    BsdfLobeProbs lp;
    float wo[3], wi[3];
    float pdf = 0.0f;
    int thin_walled, double_sided;

    if (!in_mat || !wo_in || !wi_in) return 0.0f;
    if (!v3_normalize(wo_in, wo) || !v3_normalize(wi_in, wi)) return 0.0f;
    if (fabsf(wo[2]) <= 1e-6f || fabsf(wi[2]) <= 1e-6f) return 0.0f;

    m = *in_mat;
    sage_material_sanitize(&m);
    /* Relative IOR may be below one (e.g. air bubble in water). Keep this
     * transport state separate from the sanitized authored material. */
    m.ior /= exterior_ior;
    m.coat_ior /= exterior_ior;
    if ((m.shading_flags & SAGE_MAT_FLAG_UNLIT) != 0u) return 0.0f;

    thin_walled = (m.shading_flags & SAGE_MAT_FLAG_THIN_WALLED) != 0u;
    double_sided = (m.shading_flags & SAGE_MAT_FLAG_DOUBLE_SIDED) != 0u;
    if ((thin_walled || (double_sided && m.transmission <= 1e-4f)) && wo[2] < 0.0f) {
        wo[2] = -wo[2];
        wi[2] = -wi[2];
    }

    compute_lobe_probs(&m, wo, &lp);

    /* Same hemisphere reflection PDF. */
    if (wo[2] * wi[2] > 0.0f) {
        float h_raw[3], h[3], sign_z = (wo[2] >= 0.0f) ? 1.0f : -1.0f;
        int has_h;
        h_raw[0] = sign_z * (wo[0] + wi[0]);
        h_raw[1] = sign_z * (wo[1] + wi[1]);
        h_raw[2] = sign_z * (wo[2] + wi[2]);
        has_h = v3_normalize(h_raw, h) && (h[2] > 0.0f);

        if (has_h) {
            float doh = fabsf(v3_dot(wo, h));
            if (doh > 1e-6f) {
                if (lp.p_coat > 0.0f && !is_delta_alpha(lp.a_coat, lp.a_coat)) {
                    pdf += lp.p_coat * sage_bsdf_ggx_pdf_vndf(wo, h, lp.a_coat, lp.a_coat) / (4.0f * doh);
                }
                if (lp.p_metal > 0.0f && !is_delta_alpha(lp.ax, lp.ay)) {
                    pdf += lp.p_metal * sage_bsdf_ggx_pdf_vndf(wo, h, lp.ax, lp.ay) / (4.0f * doh);
                }
                if (lp.p_diel_spec > 0.0f && !is_delta_alpha(lp.ax, lp.ay)) {
                    pdf += lp.p_diel_spec * sage_bsdf_ggx_pdf_vndf(wo, h, lp.ax, lp.ay) / (4.0f * doh);
                }
                if (lp.p_diel_glass > 0.0f && !is_delta_alpha(lp.ax, lp.ay)) {
                    float fh = sage_fresnel_dielectric(doh, lp.eta_o, lp.eta_i);
                    pdf += lp.p_diel_glass * fh *
                           sage_bsdf_ggx_pdf_vndf(wo, h, lp.ax, lp.ay) / (4.0f * doh);
                }
            }
        }
        if (lp.p_cos > 0.0f && wo[2] > 0.0f && wi[2] > 0.0f) {
            pdf += lp.p_cos * (wi[2] * MAT_INV_PI);
        }
        return isfinite(pdf) ? maxf(0.0f, pdf) : 0.0f;
    }

    /* Opposite hemisphere transmission PDF. */
    if (lp.thin_walled) {
        if (lp.p_diel_trans > 0.0f && !is_delta_alpha(lp.ax_t, lp.ay_t)) {
            float wi_m[3], h_raw[3], h[3];
            wi_m[0] = wi[0]; wi_m[1] = wi[1]; wi_m[2] = -wi[2];
            h_raw[0] = wo[0] + wi_m[0];
            h_raw[1] = wo[1] + wi_m[1];
            h_raw[2] = wo[2] + wi_m[2];
            if (v3_normalize(h_raw, h) && h[2] > 0.0f) {
                float doh = v3_dot(wo, h);
                if (doh > 1e-6f) {
                    pdf += lp.p_diel_trans *
                           sage_bsdf_ggx_pdf_vndf(wo, h, lp.ax_t, lp.ay_t) / (4.0f * doh);
                }
            }
        }
        return isfinite(pdf) ? maxf(0.0f, pdf) : 0.0f;
    }

    if ((lp.p_diel_glass > 0.0f || lp.p_diel_trans > 0.0f) &&
        !is_delta_alpha(lp.ax_t, lp.ay_t) && fabsf(lp.eta_o - lp.eta_i) > 1e-5f) {
        float h_raw[3], h[3], doh, dih, denom, jac;
        h_raw[0] = lp.eta_o * wo[0] + lp.eta_i * wi[0];
        h_raw[1] = lp.eta_o * wo[1] + lp.eta_i * wi[1];
        h_raw[2] = lp.eta_o * wo[2] + lp.eta_i * wi[2];
        if (v3_normalize(h_raw, h)) {
            if (h[2] < 0.0f) { h[0] = -h[0]; h[1] = -h[1]; h[2] = -h[2]; }
            doh = v3_dot(wo, h);
            dih = v3_dot(wi, h);
            denom = lp.eta_o * doh + lp.eta_i * dih;
            if (h[2] > 1e-6f && doh * dih < 0.0f && denom * denom > 1e-12f) {
                jac = (lp.eta_i * lp.eta_i * fabsf(dih)) / (denom * denom);
                if (lp.p_diel_glass > 0.0f) {
                    float fh = sage_fresnel_dielectric(fabsf(doh), lp.eta_o, lp.eta_i);
                    pdf += lp.p_diel_glass * (1.0f - fh) *
                           sage_bsdf_ggx_pdf_vndf(wo, h, lp.ax, lp.ay) * jac;
                }
                if (lp.p_diel_trans > 0.0f) {
                    pdf += lp.p_diel_trans *
                           sage_bsdf_ggx_pdf_vndf(wo, h, lp.ax_t, lp.ay_t) * jac;
                }
            }
        }
    }
    return isfinite(pdf) ? maxf(0.0f, pdf) : 0.0f;
}

static void bsdf_sample_medium(const SageMaterialDesc* in_mat,
                      float exterior_ior,
                      const float wo_in[3],
                      float u_lobe,
                      float u1,
                      float u2,
                      SageBsdfTransportMode mode,
                      SageBsdfSample* out) {
    SageMaterialDesc m;
    BsdfLobeProbs lp;
    float wo[3], wi[3];
    float u = clampf(u_lobe, 0.0f, 0.999999f);
    float s1 = clampf(u1, 0.0f, 0.999999f);
    float s2 = clampf(u2, 0.0f, 0.999999f);
    int flipped = 0, c;
    int thin_walled, double_sided;

    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->eta = 1.0f;
    if (!in_mat || !wo_in) return;
    if (!v3_normalize(wo_in, wo) || fabsf(wo[2]) <= 1e-6f) return;

    m = *in_mat;
    sage_material_sanitize(&m);
    /* Relative IOR may be below one (e.g. air bubble in water). Keep this
     * transport state separate from the sanitized authored material. */
    m.ior /= exterior_ior;
    m.coat_ior /= exterior_ior;
    if ((m.shading_flags & SAGE_MAT_FLAG_UNLIT) != 0u) return;

    thin_walled = (m.shading_flags & SAGE_MAT_FLAG_THIN_WALLED) != 0u;
    double_sided = (m.shading_flags & SAGE_MAT_FLAG_DOUBLE_SIDED) != 0u;
    if ((thin_walled || (double_sided && m.transmission <= 1e-4f)) && wo[2] < 0.0f) {
        wo[2] = -wo[2];
        flipped = 1;
    }

    compute_lobe_probs(&m, wo, &lp);
    if (lp.p_coat + lp.p_metal + lp.p_diel_glass + lp.p_diel_spec + lp.p_diel_trans + lp.p_cos <= 0.0f) {
        return;
    }

    /* 1. Clearcoat lobe */
    if (u < lp.p_coat) {
        if (is_delta_alpha(lp.a_coat, lp.a_coat)) {
            float n[3] = { 0.0f, 0.0f, 1.0f };
            float fc = sage_fresnel_dielectric(wo[2], 1.0f, m.coat_ior);
            float t_s = sheen_trans_1way(&m, wo[2]);
            float w = t_s * t_s * m.coat_weight * fc / maxf(wo[2], 1e-6f);
            reflect_dir(wo, n, wi);
            if (flipped) wi[2] = -wi[2];
            out->wi[0] = wi[0]; out->wi[1] = wi[1]; out->wi[2] = wi[2];
            set_rgb(out->f, w, w, w);
            out->pdf = lp.p_coat;
            out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_DELTA | SAGE_BSDF_SAMPLE_CLEARCOAT;
            out->valid = 1;
            return;
        }
        {
            float h[3];
            sage_bsdf_ggx_sample_vndf(wo, lp.a_coat, lp.a_coat, s1, s2, h);
            reflect_dir(wo, h, wi);
            if (wi[2] <= 1e-6f) return;
            out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_GLOSSY | SAGE_BSDF_SAMPLE_CLEARCOAT;
        }
    }
    /* 2. Metallic conductor lobe */
    else if ((u -= lp.p_coat) < lp.p_metal) {
        if (is_delta_alpha(lp.ax, lp.ay)) {
            float n[3] = { 0.0f, 0.0f, 1.0f };
            float F[3];
            float t_s = sheen_trans_1way(&m, wo[2]);
            float t_c = coat_trans_1way(&m, wo[2]);
            eval_conductor_fresnel_rgb(&m, wo[2], F);
            reflect_dir(wo, n, wi);
            if (flipped) wi[2] = -wi[2];
            out->wi[0] = wi[0]; out->wi[1] = wi[1]; out->wi[2] = wi[2];
            for (c = 0; c < 3; ++c) {
                float ct = lerpf(1.0f, m.coat_tint[c], m.coat_weight);
                out->f[c] = (t_s * t_s) * (t_c * t_c) * ct * m.metallic * F[c] / maxf(wo[2], 1e-6f);
            }
            out->pdf = lp.p_metal;
            out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_DELTA;
            out->valid = 1;
            return;
        }
        {
            float h[3];
            sage_bsdf_ggx_sample_vndf(wo, lp.ax, lp.ay, s1, s2, h);
            reflect_dir(wo, h, wi);
            if (wi[2] <= 1e-6f) return;
            out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_GLOSSY;
        }
    }
    /* 3. Unified dielectric glass lobe (exact F(wo·h) split — zero TIR waste!) */
    else if ((u -= lp.p_metal) < lp.p_diel_glass) {
        float u_split = u / maxf(lp.p_diel_glass, 1e-8f);
        float diel = 1.0f - m.metallic;
        if (is_delta_alpha(lp.ax, lp.ay)) {
            float n[3] = { 0.0f, 0.0f, 1.0f };
            float fh = sage_fresnel_dielectric(fabsf(wo[2]), lp.eta_o, lp.eta_i);
            float t_ext = lp.exiting_solid
                              ? 1.0f
                              : (sheen_trans_1way(&m, wo[2]) * coat_trans_1way(&m, wo[2]));
            if (u_split < fh) {
                float F[3];
                reflect_dir(wo, n, wi);
                eval_dielectric_fresnel_rgb(&m, fabsf(wo[2]), lp.eta_o, lp.eta_i, F);
                out->wi[0] = wi[0]; out->wi[1] = wi[1]; out->wi[2] = wi[2];
                for (c = 0; c < 3; ++c) {
                    float ct = lp.exiting_solid ? 1.0f : lerpf(1.0f, m.coat_tint[c], m.coat_weight);
                    out->f[c] = diel * t_ext * t_ext * ct * F[c] / maxf(fabsf(wi[2]), 1e-6f);
                }
                out->pdf = lp.p_diel_glass * fh;
                out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_DELTA;
                out->valid = 1;
            } else {
                float F[3], eta_scale;
                if (!sage_bsdf_refract(wo, n, lp.eta_o, lp.eta_i, wi)) return;
                eval_dielectric_fresnel_rgb(&m, fabsf(wo[2]), lp.eta_o, lp.eta_i, F);
                eta_scale = (mode == SAGE_BSDF_TRANSPORT_RADIANCE)
                                ? ((lp.eta_o * lp.eta_o) / (lp.eta_i * lp.eta_i))
                                : 1.0f;
                if (lp.exiting_solid) {
                    t_ext = sheen_trans_1way(&m, fabsf(wi[2])) * coat_trans_1way(&m, fabsf(wi[2]));
                }
                out->wi[0] = wi[0]; out->wi[1] = wi[1]; out->wi[2] = wi[2];
                for (c = 0; c < 3; ++c) {
                    float tint = m.base_color[c] * m.base_weight;
                    float ct = lerpf(1.0f, m.coat_tint[c], m.coat_weight);
                    out->f[c] = diel * m.transmission * t_ext * ct * tint * (1.0f - F[c]) *
                                eta_scale / maxf(fabsf(wi[2]), 1e-6f);
                }
                out->pdf = lp.p_diel_glass * maxf(1.0f - fh, 1e-8f);
                out->eta = lp.eta_o / lp.eta_i;
                out->flags = SAGE_BSDF_SAMPLE_TRANSMISSION | SAGE_BSDF_SAMPLE_DELTA;
                out->valid = 1;
            }
            return;
        }
        {
            float h[3], doh, fh;
            sage_bsdf_ggx_sample_vndf(wo, lp.ax, lp.ay, s1, s2, h);
            doh = fabsf(v3_dot(wo, h));
            fh = sage_fresnel_dielectric(doh, lp.eta_o, lp.eta_i);
            if (u_split < fh) {
                reflect_dir(wo, h, wi);
                if (wo[2] * wi[2] <= 0.0f || fabsf(wi[2]) <= 1e-6f) return;
                out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_GLOSSY;
            } else {
                if (!sage_bsdf_refract(wo, h, lp.eta_o, lp.eta_i, wi)) return;
                if (wo[2] * wi[2] >= 0.0f || fabsf(wi[2]) <= 1e-6f) return;
                out->eta = lp.eta_o / lp.eta_i;
                out->flags = SAGE_BSDF_SAMPLE_TRANSMISSION | SAGE_BSDF_SAMPLE_GLOSSY;
            }
        }
    }
    /* 4. Separate dielectric specular reflection lobe */
    else if ((u -= lp.p_diel_glass) < lp.p_diel_spec) {
        if (is_delta_alpha(lp.ax, lp.ay)) {
            float n[3] = { 0.0f, 0.0f, 1.0f };
            float F[3];
            float diel = 1.0f - m.metallic;
            float t_s = lp.exiting_solid ? 1.0f : sheen_trans_1way(&m, wo[2]);
            float t_c = lp.exiting_solid ? 1.0f : coat_trans_1way(&m, wo[2]);
            float factor = lp.exiting_solid ? m.transmission : 1.0f;
            eval_dielectric_fresnel_rgb(&m, fabsf(wo[2]), lp.eta_o, lp.eta_i, F);
            reflect_dir(wo, n, wi);
            if (flipped) wi[2] = -wi[2];
            out->wi[0] = wi[0]; out->wi[1] = wi[1]; out->wi[2] = wi[2];
            for (c = 0; c < 3; ++c) {
                float ct = lp.exiting_solid ? 1.0f : lerpf(1.0f, m.coat_tint[c], m.coat_weight);
                out->f[c] = diel * factor * (t_s * t_s) * (t_c * t_c) * ct * F[c] / maxf(fabsf(wi[2]), 1e-6f);
            }
            out->pdf = lp.p_diel_spec;
            out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_DELTA;
            out->valid = 1;
            return;
        }
        {
            float h[3];
            sage_bsdf_ggx_sample_vndf(wo, lp.ax, lp.ay, s1, s2, h);
            reflect_dir(wo, h, wi);
            if (wo[2] * wi[2] <= 0.0f || fabsf(wi[2]) <= 1e-6f) return;
            out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_GLOSSY;
        }
    }
    /* 5. Separate dielectric transmission lobe (thin-walled or unlinked roughness) */
    else if ((u -= lp.p_diel_spec) < lp.p_diel_trans) {
        float diel = 1.0f - m.metallic;
        if (lp.thin_walled) {
            if (is_delta_alpha(lp.ax_t, lp.ay_t)) {
                float F[3];
                float t_top = sheen_trans_1way(&m, wo[2]) * coat_trans_1way(&m, wo[2]);
                eval_dielectric_fresnel_rgb(&m, wo[2], 1.0f, m.ior, F);
                wi[0] = -wo[0]; wi[1] = -wo[1]; wi[2] = -wo[2];
                if (flipped) wi[2] = -wi[2];
                out->wi[0] = wi[0]; out->wi[1] = wi[1]; out->wi[2] = wi[2];
                for (c = 0; c < 3; ++c) {
                    float tint = m.base_color[c] * m.base_weight;
                    float ct = lerpf(1.0f, m.coat_tint[c], m.coat_weight);
                    out->f[c] = diel * m.transmission * (t_top * t_top) * ct * tint *
                                (1.0f - F[c]) / maxf(fabsf(wi[2]), 1e-6f);
                }
                out->pdf = lp.p_diel_trans;
                out->flags = SAGE_BSDF_SAMPLE_TRANSMISSION | SAGE_BSDF_SAMPLE_DELTA;
                out->valid = 1;
                return;
            }
            {
                float h[3], wi_m[3];
                sage_bsdf_ggx_sample_vndf(wo, lp.ax_t, lp.ay_t, s1, s2, h);
                reflect_dir(wo, h, wi_m);
                if (wi_m[2] <= 1e-6f) return;
                wi[0] = wi_m[0]; wi[1] = wi_m[1]; wi[2] = -wi_m[2];
                out->flags = SAGE_BSDF_SAMPLE_TRANSMISSION | SAGE_BSDF_SAMPLE_GLOSSY;
            }
        } else if (is_delta_alpha(lp.ax_t, lp.ay_t) || fabsf(lp.eta_o - lp.eta_i) <= 1e-5f) {
            float n[3] = { 0.0f, 0.0f, 1.0f };
            float F[3], eta_scale, mu_ext, t_ext;
            if (!sage_bsdf_refract(wo, n, lp.eta_o, lp.eta_i, wi)) return;
            eval_dielectric_fresnel_rgb(&m, fabsf(wo[2]), lp.eta_o, lp.eta_i, F);
            eta_scale = (mode == SAGE_BSDF_TRANSPORT_RADIANCE)
                            ? ((lp.eta_o * lp.eta_o) / (lp.eta_i * lp.eta_i))
                            : 1.0f;
            mu_ext = (wo[2] > 0.0f) ? wo[2] : fabsf(wi[2]);
            t_ext = sheen_trans_1way(&m, mu_ext) * coat_trans_1way(&m, mu_ext);
            out->wi[0] = wi[0]; out->wi[1] = wi[1]; out->wi[2] = wi[2];
            for (c = 0; c < 3; ++c) {
                float tint = m.base_color[c] * m.base_weight;
                float ct = lerpf(1.0f, m.coat_tint[c], m.coat_weight);
                out->f[c] = diel * m.transmission * t_ext * ct * tint * (1.0f - F[c]) *
                            eta_scale / maxf(fabsf(wi[2]), 1e-6f);
            }
            out->pdf = lp.p_diel_trans;
            out->eta = lp.eta_o / lp.eta_i;
            out->flags = SAGE_BSDF_SAMPLE_TRANSMISSION | SAGE_BSDF_SAMPLE_DELTA;
            out->valid = 1;
            return;
        } else {
            float h[3];
            sage_bsdf_ggx_sample_vndf(wo, lp.ax_t, lp.ay_t, s1, s2, h);
            if (!sage_bsdf_refract(wo, h, lp.eta_o, lp.eta_i, wi)) return;
            if (wo[2] * wi[2] >= 0.0f || fabsf(wi[2]) <= 1e-6f) return;
            out->eta = lp.eta_o / lp.eta_i;
            out->flags = SAGE_BSDF_SAMPLE_TRANSMISSION | SAGE_BSDF_SAMPLE_GLOSSY;
        }
    }
    /* 6. Cosine-weighted hemisphere lobe (diffuse / SSS / multiscatter / sheen) */
    else {
        if (lp.p_cos <= 0.0f) return;
        sample_cosine_hemisphere(s1, s2, wi);
        if (wi[2] <= 1e-6f) return;
        out->flags = SAGE_BSDF_SAMPLE_REFLECTION | SAGE_BSDF_SAMPLE_DIFFUSE;
        if (m.sheen_weight > 1e-4f) out->flags |= SAGE_BSDF_SAMPLE_SHEEN;
        if (m.subsurface_weight > 1e-4f) out->flags |= SAGE_BSDF_SAMPLE_SUBSURFACE;
    }

    /* Continuous lobe: evaluate exact combined mixture f and pdf for strict MIS parity. */
    if (flipped) {
        wo[2] = -wo[2];
        wi[2] = -wi[2];
    }
    out->wi[0] = wi[0]; out->wi[1] = wi[1]; out->wi[2] = wi[2];
    out->pdf = bsdf_pdf_medium(in_mat, exterior_ior, wo, wi);
    if (out->pdf <= 1e-12f || !isfinite(out->pdf)) {
        out->pdf = 0.0f;
        out->valid = 0;
        return;
    }
    bsdf_eval_medium(in_mat, exterior_ior, wo, wi, mode, out->f);
    out->valid = 1;
}

/* Air-interface entry points retain the M14 contract. */
void sage_bsdf_eval(const SageMaterialDesc* m, const float wo[3], const float wi[3], SageBsdfTransportMode mode, float f[3]) {
    bsdf_eval_medium(m, 1.0f, wo, wi, mode, f);
}
float sage_bsdf_pdf(const SageMaterialDesc* m, const float wo[3], const float wi[3]) {
    return bsdf_pdf_medium(m, 1.0f, wo, wi);
}
void sage_bsdf_sample(const SageMaterialDesc* m, const float wo[3], float u, float u1, float u2, SageBsdfTransportMode mode, SageBsdfSample* sample) {
    bsdf_sample_medium(m, 1.0f, wo, u, u1, u2, mode, sample);
}
void sage_bsdf_eval_medium(const SageMaterialDesc* m, float exterior_ior, const float wo[3], const float wi[3], SageBsdfTransportMode mode, float f[3]) {
    bsdf_eval_medium(m, clampf(sanitize_finite(exterior_ior,1.0f),1.0f,4.0f), wo, wi, mode, f);
}
float sage_bsdf_pdf_medium(const SageMaterialDesc* m, float exterior_ior, const float wo[3], const float wi[3]) {
    return bsdf_pdf_medium(m, clampf(sanitize_finite(exterior_ior,1.0f),1.0f,4.0f), wo, wi);
}
void sage_bsdf_sample_medium(const SageMaterialDesc* m, float exterior_ior, const float wo[3], float u, float u1, float u2, SageBsdfTransportMode mode, SageBsdfSample* sample) {
    bsdf_sample_medium(m, clampf(sanitize_finite(exterior_ior,1.0f),1.0f,4.0f), wo, u, u1, u2, mode, sample);
}

/* =========================================================================
 * BSSRDF (Christensen-Burley 2015), Separable SSSS Kernel & Volume Phase
 * =========================================================================*/
float sage_bssrdf_burley_scaling(float albedo) {
    float a = clampf(albedo, 0.0f, 1.0f);
    float diff = a - 0.8f;
    /* Searchlight normalized diffusion fit (Burley 2015, Eq. 5). */
    return 1.9f - a + 3.5f * diff * diff;
}

static float burley_shape_d(float albedo, float mean_free_path_m) {
    float s = sage_bssrdf_burley_scaling(albedo);
    float l = maxf(mean_free_path_m, 0.0f);
    return l / maxf(s, 1e-4f);
}

float sage_bssrdf_burley_eval(float radius_m, float albedo, float mean_free_path_m) {
    float a = clampf(albedo, 0.0f, 1.0f);
    float d = burley_shape_d(a, mean_free_path_m);
    float r = maxf(radius_m, 1e-6f);
    float inv_d;
    if (a <= 0.0f || d <= 1e-8f) return 0.0f;
    inv_d = 1.0f / d;
    return a * (expf(-r * inv_d) + expf(-r * (inv_d / 3.0f))) / (8.0f * MAT_PI * d * r);
}

void sage_bssrdf_eval_rgb(const SageMaterialDesc* mat, float radius_m, float out_rd[3]) {
    int c;
    if (!out_rd) return;
    set_rgb(out_rd, 0.0f, 0.0f, 0.0f);
    if (!mat || mat->subsurface_weight <= 0.0f || mat->subsurface_scale_m <= 0.0f) return;
    for (c = 0; c < 3; ++c) {
        float l = mat->subsurface_radius_m[c] * mat->subsurface_scale_m;
        float a = clampf(mat->subsurface_color[c], 0.0f, 1.0f);
        out_rd[c] = mat->subsurface_weight * sage_bssrdf_burley_eval(radius_m, a, l);
    }
}

/* Exact closed-form inverse CDF via Cardano's formula for x^3 + 3x = 4*(1 - u),
 * where x = exp(-r / (3 * d)). Zero iterations, exact stratification. */
float sage_bssrdf_burley_sample_r(float u, float albedo, float mean_free_path_m) {
    float d = burley_shape_d(albedo, mean_free_path_m);
    float uc = clampf(u, 0.0f, 0.9999995f);
    float q, g, x;
    if (d <= 1e-8f) return 0.0f;
    q = 2.0f * (1.0f - uc);
    g = sqrtf(q * q + 1.0f);
    x = cbrtf(g + q) - cbrtf(g - q);
    x = clampf(x, 1e-12f, 1.0f);
    return -3.0f * d * logf(x);
}

float sage_bssrdf_burley_pdf_r(float radius_m, float albedo, float mean_free_path_m) {
    float d = burley_shape_d(albedo, mean_free_path_m);
    float r = maxf(radius_m, 0.0f);
    if (d <= 1e-8f) return 0.0f;
    return (expf(-r / d) + expf(-r / (3.0f * d))) / (4.0f * d);
}

float sage_bssrdf_burley_pdf_area(float radius_m, float albedo, float mean_free_path_m) {
    float d = burley_shape_d(albedo, mean_free_path_m);
    float r = maxf(radius_m, 1e-6f);
    if (d <= 1e-8f) return 0.0f;
    return (expf(-r / d) + expf(-r / (3.0f * d))) / (8.0f * MAT_PI * d * r);
}

SageResult sage_bssrdf_bake_separable_kernel(const SageMaterialDesc* mat,
                                             uint32_t tap_count,
                                             SageSssKernelTap* out_taps) {
    uint32_t half, k;
    int c;
    float d_ch[3], max_d = 0.0f, range;
    float sum[3] = { 0.0f, 0.0f, 0.0f };

    if (!mat || !out_taps) return SAGE_ERR_ARGUMENT;
    if (tap_count < 3u || tap_count > SAGE_BSSRDF_MAX_KERNEL_TAPS || (tap_count & 1u) == 0u) {
        return SAGE_ERR_ARGUMENT;
    }

    for (c = 0; c < 3; ++c) {
        float l = maxf(mat->subsurface_radius_m[c] * mat->subsurface_scale_m, 0.0f);
        d_ch[c] = burley_shape_d(mat->subsurface_color[c], l);
        if (d_ch[c] > max_d) max_d = d_ch[c];
    }

    half = tap_count / 2u;
    if (max_d <= 1e-7f) {
        /* Degenerate zero-radius fallback -> discrete identity impulse at center tap. */
        for (k = 0u; k < tap_count; ++k) {
            out_taps[k].offset_m = 0.0f;
            set_rgb(out_taps[k].weight,
                    k == half ? 1.0f : 0.0f,
                    k == half ? 1.0f : 0.0f,
                    k == half ? 1.0f : 0.0f);
        }
        return SAGE_OK;
    }

    /* Covers ~99% of the 3*d exponential tail with quadratic clustering near r = 0 (Jimenez 2015). */
    range = 4.5f * max_d;
    for (k = 0u; k < tap_count; ++k) {
        float s = ((float)k - (float)half) / (float)half; /* [-1, 1] */
        float sign = s < 0.0f ? -1.0f : 1.0f;
        float u = fabsf(s);
        out_taps[k].offset_m = sign * range * (0.25f * u + 0.75f * u * u);
    }

    for (k = 0u; k < tap_count; ++k) {
        float x = out_taps[k].offset_m;
        float left = (k == 0u) ? (x - 0.5f * (out_taps[1].offset_m - x))
                               : 0.5f * (out_taps[k - 1u].offset_m + x);
        float right = (k + 1u == tap_count) ? (x + 0.5f * (x - out_taps[k - 1u].offset_m))
                                            : 0.5f * (x + out_taps[k + 1u].offset_m);
        float dx = maxf(right - left, 1e-7f);
        float ax = fabsf(x);
        for (c = 0; c < 3; ++c) {
            if (d_ch[c] <= 1e-7f) {
                out_taps[k].weight[c] = (k == half) ? 1.0f : 0.0f;
            } else {
                /* 1D separable marginal proxy matching Burley dual-exponential decay. */
                float w1d = (expf(-ax / d_ch[c]) + 0.35f * expf(-ax / (3.0f * d_ch[c]))) * dx;
                out_taps[k].weight[c] = w1d;
            }
            sum[c] += out_taps[k].weight[c];
        }
    }

    for (k = 0u; k < tap_count; ++k) {
        for (c = 0; c < 3; ++c) {
            out_taps[k].weight[c] = (sum[c] > 0.0f) ? (out_taps[k].weight[c] / sum[c]) : 0.0f;
        }
    }
    return SAGE_OK;
}

SageResult sage_bssrdf_bake_preintegrated_lut(uint32_t width_ndotl,
                                              uint32_t height_curv,
                                              float* out_rgba32f) {
    /* Canonical normalized Christensen-Burley skin mean free paths (meters) */
    static const float kMfp[3] = { 0.0120f, 0.0042f, 0.0024f };
    static const float kAlb[3] = { 0.90f,   0.70f,   0.60f   };
    const uint32_t kSteps = 64u;
    uint32_t j, i, s;
    int c;
    if (width_ndotl < 2u || height_curv < 2u || !out_rgba32f) {
        return SAGE_ERR_ARGUMENT;
    }

    for (j = 0u; j < height_curv; ++j) {
        float curv = ((float)j + 0.5f) / (float)height_curv; /* [0..1] = 1/R normalized */
        float radius_m = 0.010f / maxf(curv, 0.04f);        /* 0.01m (ear/nose) .. 0.25m (flat) */
        for (i = 0u; i < width_ndotl; ++i) {
            float u = (float)i / (float)(width_ndotl - 1u);
            float ndotl = clampf(u * 2.0f - 1.0f, -1.0f, 1.0f);
            float theta0 = acosf(ndotl);
            float num[3] = { 0.0f, 0.0f, 0.0f };
            float den[3] = { 0.0f, 0.0f, 0.0f };
            float* px = out_rgba32f + ((size_t)j * (size_t)width_ndotl + (size_t)i) * 4u;

            for (s = 0u; s < kSteps; ++s) {
                float t = ((float)s + 0.5f) / (float)kSteps;
                float x = (t * 2.0f - 1.0f) * (MAT_PI * 0.5f);
                float chord_m = 2.0f * radius_m * sinf(0.5f * fabsf(x));
                float light = maxf(cosf(theta0 + x), 0.0f);
                for (c = 0; c < 3; ++c) {
                    /* 1D ring marginal weight: r * R_d(r) matches Penner ring integration */
                    float rd = sage_bssrdf_burley_eval(maxf(chord_m, 1e-4f), kAlb[c], kMfp[c]);
                    float w = rd * (chord_m + 1e-4f);
                    num[c] += light * w;
                    den[c] += w;
                }
            }
            for (c = 0; c < 3; ++c) {
                float val = (den[c] > 1e-12f) ? (num[c] / den[c]) : maxf(ndotl, 0.0f);
                px[c] = clampf(val, 0.0f, 1.0f);
            }
            /* Channel A: pre-integrated backlit thin translucency falloff */
            {
                float back_wrap = clampf((-ndotl + 0.45f) / 1.45f, 0.0f, 1.0f);
                px[3] = clampf(back_wrap * sqrtf(back_wrap) * expf(-0.12f / maxf(curv, 0.05f)), 0.0f, 1.0f);
            }
        }
    }
    return SAGE_OK;
}

void sage_bssrdf_eval_thin_translucency(const SageMaterialDesc* mat,
                                        const float wo_in[3],
                                        const float wi_in[3],
                                        float thickness_m,
                                        float out_f[3]) {
    float wo[3], wi[3], thick, wrap_back, back_dir[3], view_dot, phase;
    int c;
    if (!out_f) return;
    set_rgb(out_f, 0.0f, 0.0f, 0.0f);
    if (!mat || !wo_in || !wi_in || mat->subsurface_weight <= 1e-5f) return;
    if (!v3_normalize(wo_in, wo) || !v3_normalize(wi_in, wi)) return;

    thick = maxf(thickness_m, 1e-4f);
    /* Back-lit normal-distorted lobe (Barre-Brisebois & Bouchard 2011) + diffuse wrap. */
    back_dir[0] = -wi[0];
    back_dir[1] = -wi[1];
    back_dir[2] = -wi[2] + 0.35f;
    v3_normalize(back_dir, back_dir);
    view_dot = clampf(v3_dot(wo, back_dir), 0.0f, 1.0f);
    phase = 0.35f + 0.65f * powf(view_dot, 3.0f);
    wrap_back = clampf((-wi[2] + 0.4f) / 1.4f, 0.0f, 1.0f);

    for (c = 0; c < 3; ++c) {
        float l = mat->subsurface_radius_m[c] * mat->subsurface_scale_m;
        float atten = (l > 1e-6f) ? expf(-thick / (3.0f * l)) : 0.0f;
        float alb = clampf(mat->subsurface_color[c], 0.0f, 1.0f);
        out_f[c] = mat->subsurface_weight * alb * atten * wrap_back * phase * MAT_INV_PI;
    }
}

float sage_phase_hg_eval(float cos_theta, float g_in) {
    float g = clampf(g_in, -0.99f, 0.99f);
    float ct = clampf(cos_theta, -1.0f, 1.0f);
    float denom = maxf(1.0f + g * g - 2.0f * g * ct, 1e-6f);
    return MAT_INV_4PI * (1.0f - g * g) / (denom * sqrtf(denom));
}

float sage_phase_hg_sample(const float dir_in[3],
                           float g_in,
                           float u1,
                           float u2,
                           float out_dir[3]) {
    float d[3], g, ct, st, phi, local[3];
    SageBsdfFrame frame;
    if (!dir_in || !out_dir) return 0.0f;
    v3_normalize(dir_in, d);
    g = clampf(g_in, -0.99f, 0.99f);
    u1 = clampf(u1, 0.0f, 1.0f);
    u2 = clampf(u2, 0.0f, 1.0f);

    if (fabsf(g) < 1e-4f) {
        ct = 1.0f - 2.0f * u1;
    } else {
        float s = (1.0f - g * g) / maxf(1.0f - g + 2.0f * g * u1, 1e-6f);
        ct = clampf((1.0f + g * g - s * s) / (2.0f * g), -1.0f, 1.0f);
    }
    st = sqrtf(maxf(0.0f, 1.0f - ct * ct));
    phi = MAT_TWO_PI * u2;
    local[0] = st * cosf(phi);
    local[1] = st * sinf(phi);
    local[2] = ct;

    sage_bsdf_frame_from_normal(d, &frame);
    sage_bsdf_frame_to_world(&frame, local, out_dir);
    v3_normalize(out_dir, out_dir);
    return sage_phase_hg_eval(ct, g);
}

float sage_volume_sample_distance(float sigma_t, float u) {
    float st = maxf(sigma_t, 0.0f);
    float uc = clampf(u, 0.0f, 0.9999995f);
    if (st <= 1e-8f) return 1e30f;
    return -logf(1.0f - uc) / st;
}
