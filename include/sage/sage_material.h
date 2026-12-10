/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M14 Unified Physically Based Material System & BSDF Core (sage_material).
 *
 * Pure ISO C99 public API — zero Vulkan, OpenGL, Metal, SDL, Jolt, Bullet, or
 * OS/stdio dependencies (relibc / KUMO safe, passes sage_boundary_check).
 * Kept strictly below sage_asset / sage_render3d / sage_rt in the link DAG so
 * every rendering, ray-tracing, baking, physics, and audio module can share
 * one material definition with zero circular dependencies.
 *
 * Covers:
 *   - Unified optical + physical + acoustic + weather material descriptor
 *     (SageMaterialDesc) & 20 physically grounded presets (SageMaterialPreset)
 *   - Generational material library (SageMaterialLib) with XXH64 name lookup,
 *     refcounting, and monotonic revision tracking for dirty GPU uploads
 *   - Exact 256-byte std140/std430 GPU record (SageMaterialGpu, 16 x vec4,
 *     GLSL 330 / ESSL 310 / Vulkan 1.2 / Metal 3 / CUDA native)
 *   - Self-contained SAGEMTL1 little-endian binary serialization with CRC32
 *   - Physically based CPU reference shading & importance sampling oracle:
 *       * Orthonormal shading frame (Duff et al. 2017) + anisotropy rotation
 *       * Fresnel: exact dielectric (with TIR), Schlick, F82-tint conductor,
 *         Airy thin-film iridescence (Belcour & Barla 2017)
 *       * BRDF: energy-conserving Fujii Oren-Nayar diffuse, anisotropic GGX
 *         with height-correlated Smith G2, Heitz VNDF importance sampling,
 *         Kulla-Conty multiscattering energy compensation, vertical clearcoat,
 *         and Charlie microfiber sheen (Estevez & Kulla 2017)
 *       * BTDF: Walter et al. 2007 microfacet dielectric refraction (radiance
 *         & importance transport modes), TIR, thin-walled mode, Beer-Lambert
 *         volumetric absorption, and Cauchy spectral dispersion
 *       * BSSRDF: Christensen-Burley (2015) normalized diffusion radial profile
 *         + exact closed-form inverse-CDF sampler, Jimenez (2015) separable 1D
 *         SSSS kernel baker, Henyey-Greenstein phase function & free-flight
 *         distance sampling, and thin backlit translucency approximation
 *
 * Direction convention for all local-space BSDF functions:
 *   - Surface shading normal N is +Z = (0, 0, 1).
 *   - Both outgoing/view `wo` and incident/light `wi` are unit vectors pointing
 *     AWAY from the shading point.
 *   - Upper hemisphere (wo[2] > 0) is the exterior medium (air, n = 1.0);
 *     lower hemisphere (wo[2] < 0) is the interior medium (n = mat->ior).
 */
#ifndef SAGE_MATERIAL_H
#define SAGE_MATERIAL_H

#include <stddef.h>
#include <stdint.h>

#include "sage_ecs.h"
#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Handles, Constants & Binary Format Metadata
 * =========================================================================*/
typedef uint32_t SageMaterialHandle;
typedef uint32_t SageMaterialTexId; /* Matches SageTexture3D (0 = unbound/default) */

#define SAGE_MATERIAL_INVALID_HANDLE ((SageMaterialHandle)0u)
#define SAGE_MATERIAL_INDEX_BITS     20u
#define SAGE_MATERIAL_INDEX_MASK     0x000FFFFFu
#define SAGE_MATERIAL_GEN_MASK       0x00000FFFu
#define SAGE_MATERIAL_NAME_CAPACITY  64u

#define SAGE_MATERIAL_INDEX(h) ((uint32_t)((h) & SAGE_MATERIAL_INDEX_MASK))
#define SAGE_MATERIAL_GEN(h)   ((uint32_t)(((h) >> SAGE_MATERIAL_INDEX_BITS) & SAGE_MATERIAL_GEN_MASK))

#define SAGE_MTL1_MAGIC   "SAGEMTL1"
#define SAGE_MTL1_VERSION 1u

#define SAGE_BSDF_DELTA_ALPHA      0.0015f
#define SAGE_BSDF_GGX_LUT_SIZE     16u
#define SAGE_BSSRDF_MAX_KERNEL_TAPS 25u

/* Active optical lobe bitmask (enables mobile/Mali-G610 lobe skipping). */
typedef enum SageMaterialLobeFlags {
    SAGE_MAT_LOBE_NONE         = 0u,
    SAGE_MAT_LOBE_DIFFUSE      = 1u << 0,
    SAGE_MAT_LOBE_SPECULAR     = 1u << 1,
    SAGE_MAT_LOBE_METALLIC     = 1u << 2,
    SAGE_MAT_LOBE_CLEARCOAT    = 1u << 3,
    SAGE_MAT_LOBE_SHEEN        = 1u << 4,
    SAGE_MAT_LOBE_TRANSMISSION = 1u << 5,
    SAGE_MAT_LOBE_SUBSURFACE   = 1u << 6,
    SAGE_MAT_LOBE_IRIDESCENCE  = 1u << 7,
    SAGE_MAT_LOBE_ANISOTROPY   = 1u << 8,
    SAGE_MAT_LOBE_EMISSIVE     = 1u << 9,
    SAGE_MAT_LOBE_DISPERSION   = 1u << 10
} SageMaterialLobeFlags;

/* Surface routing / rasterization behavior flags. */
typedef enum SageMaterialShadingFlags {
    SAGE_MAT_FLAG_NONE         = 0u,
    SAGE_MAT_FLAG_DOUBLE_SIDED = 1u << 0,
    SAGE_MAT_FLAG_THIN_WALLED  = 1u << 1, /* Leaves, paper, soap films, single-pane glass */
    SAGE_MAT_FLAG_ALPHA_CUTOUT = 1u << 2, /* Alpha test using alpha_cutoff */
    SAGE_MAT_FLAG_UNLIT        = 1u << 3, /* Emit base_color + emissive without BSDF */
    SAGE_MAT_FLAG_MULTISCATTER = 1u << 4, /* Kulla-Conty GGX energy compensation (default ON) */
    SAGE_MAT_FLAG_DECAL        = 1u << 5  /* M25: authored projected decal (sage_r3d_decal_apply_material) */
} SageMaterialShadingFlags;

/* Coarse render-pass bucket matching sage_render3d pipeline splits. */
typedef enum SageMaterialBucket {
    SAGE_MAT_BUCKET_OPAQUE       = 0, /* Pure opaque (Early-Z / TBDR HSR, no discard) */
    SAGE_MAT_BUCKET_CUTOUT       = 1, /* Alpha-tested cutout */
    SAGE_MAT_BUCKET_TRANSLUCENT  = 2, /* Alpha-blended non-refractive */
    SAGE_MAT_BUCKET_TRANSMISSIVE = 3  /* Refractive / BTDF background-sampling pass */
} SageMaterialBucket;

/* Built-in physically grounded calibration & real-world presets. */
typedef enum SageMaterialPreset {
    SAGE_MAT_PRESET_DEFAULT_CLAY = 0,
    SAGE_MAT_PRESET_PLASTER = 1,
    SAGE_MAT_PRESET_BRUSHED_ALUMINUM = 2,
    SAGE_MAT_PRESET_POLISHED_GOLD = 3,
    SAGE_MAT_PRESET_COPPER = 4,
    SAGE_MAT_PRESET_CHROME = 5,
    SAGE_MAT_PRESET_ASPHALT = 6,
    SAGE_MAT_PRESET_COBBLESTONE = 7,
    SAGE_MAT_PRESET_OAK_WOOD = 8,
    SAGE_MAT_PRESET_CLEAR_GLASS = 9,
    SAGE_MAT_PRESET_FROSTED_GLASS = 10,
    SAGE_MAT_PRESET_DIAMOND = 11,
    SAGE_MAT_PRESET_WATER = 12,
    SAGE_MAT_PRESET_CAR_PAINT = 13,
    SAGE_MAT_PRESET_VELVET = 14,
    SAGE_MAT_PRESET_HUMAN_SKIN = 15,
    SAGE_MAT_PRESET_WAX = 16,
    SAGE_MAT_PRESET_JADE = 17,
    SAGE_MAT_PRESET_SOAP_BUBBLE = 18,
    SAGE_MAT_PRESET_EMISSIVE_NEON = 19,
    SAGE_MAT_PRESET_COUNT = 20
} SageMaterialPreset;

/* =========================================================================
 * Unified Material Descriptor (Optical + Physical + Acoustic + Weather)
 * =========================================================================*/
typedef struct SageMaterialDesc {
    char name[SAGE_MATERIAL_NAME_CAPACITY];

    /* --- Base BRDF (OpenPBR / glTF 2.0 KHR_* superset, linear RGB) --- */
    float base_color[3];         /* Linear diffuse/conductor F0 albedo, [0, 1] */
    float base_weight;           /* Multiplier on base_color, default 1.0 */
    float metallic;              /* 0 = dielectric, 1 = conductor */
    float roughness;             /* Perceptual roughness [0, 1]; alpha = r^2 */
    float diffuse_roughness;     /* Oren-Nayar / Fujii diffuse roughness [0, 1] */
    float anisotropy;            /* [-0.99, 0.99]; 0 = isotropic */
    float anisotropy_rotation;   /* Tangent rotation angle in radians */
    float ior;                   /* Interior index of refraction (>= 1.0, default 1.5) */
    float specular_ior_level;    /* glTF KHR_materials_specular weight [0, 1], default 1.0 */
    float specular_tint[3];      /* Dielectric specular tint (default 1, 1, 1) */
    float f82_tint[3];           /* Conductor grazing edge tint (Adobe/OpenPBR F82, default 1,1,1) */

    /* --- Clearcoat Dielectric Layer --- */
    float coat_weight;           /* [0, 1] */
    float coat_roughness;        /* [0, 1] */
    float coat_ior;              /* Default 1.5 */
    float coat_tint[3];          /* Absorption tint for light traversing coat (default 1,1,1) */

    /* --- Sheen Microfiber Layer (Charlie / Estevez-Kulla) --- */
    float sheen_weight;          /* [0, 1] */
    float sheen_roughness;       /* [0.04, 1] */
    float sheen_color[3];        /* Linear RGB */

    /* --- Thin-Film Iridescence (Belcour & Barla 2017 Airy Interference) --- */
    float iridescence;           /* [0, 1] blend weight */
    float iridescence_ior;       /* Film IOR (e.g. 1.33 soap, 1.5 oxide), default 1.3 */
    float iridescence_thickness_nm; /* Optical thickness in nanometers [0, 1200] */

    /* --- BTDF Transmission & Volume Absorption --- */
    float transmission;          /* [0, 1] fraction of dielectric base transmitted */
    float transmission_roughness;/* < 0 links to base `roughness`; else [0, 1] */
    float attenuation_color[3];  /* Beer-Lambert color at attenuation_distance_m */
    float attenuation_distance_m;/* Meters (<= 0 disables absorption, infinite mean distance) */
    float dispersion;            /* glTF KHR_materials_dispersion = 20 / Abbe number (0 = off) */

    /* --- BSSRDF Subsurface Scattering --- */
    float subsurface_weight;     /* [0, 1] blends diffuse into normalized diffusion/walk */
    float subsurface_color[3];   /* Surface subsurface scattering albedo (linear RGB) */
    float subsurface_radius_m[3];/* Per-channel RGB mean free path in meters */
    float subsurface_scale_m;    /* Scalar multiplier on subsurface_radius_m (default 1.0) */
    float subsurface_anisotropy; /* Henyey-Greenstein g in [-0.95, 0.95] */

    /* --- Emission, Alpha & Surface Flags --- */
    float emissive_color[3];     /* Linear RGB */
    float emissive_strength;     /* HDR multiplier (>= 0) */
    float opacity;               /* [0, 1], default 1.0 */
    float alpha_cutoff;          /* > 0 with ALPHA_CUTOUT discards alpha < cutoff */
    float ao;                    /* Default scalar ambient occlusion [0, 1], default 1.0 */
    uint32_t shading_flags;      /* Bitmask of SageMaterialShadingFlags */

    /* --- Logical Texture Bindings & UV Transform (0 = unbound/default) --- */
    SageMaterialTexId albedo_tex;
    SageMaterialTexId orm_tex;          /* R=AO, G=Roughness, B=Metallic */
    SageMaterialTexId normal_tex;
    SageMaterialTexId emissive_tex;
    SageMaterialTexId transmission_tex;
    SageMaterialTexId thickness_tex;
    SageMaterialTexId coat_tex;
    SageMaterialTexId sheen_tex;
    SageMaterialTexId anisotropy_tex;
    float normal_scale;          /* Default 1.0 */
    float uv_scale[2];           /* Default (1, 1) */
    float uv_offset[2];          /* Default (0, 0) */

    /* --- Physical, Weather & Acoustic Coupling --- */
    float density_kg_m3;         /* Bulk material density for mesh inertia (e.g. 2400 stone) */
    float friction_static;       /* Dry static friction coefficient (>= 0) */
    float friction_dynamic;      /* Dry dynamic friction coefficient (>= 0) */
    float restitution;           /* Bounciness [0, 1] */
    float wetness_porosity;      /* [0, 1]: rain darkening, rough drop, coat sheen & grip loss */
    uint32_t audio_material_tag; /* Maps to SagePhysicsBody::material_tag & audio profiles */
    float acoustic_absorption;   /* [0, 1]: HF damping / occlusion weight for sage_audio */
} SageMaterialDesc;

/*
 * Exact 256-byte std140/std430 GPU material record (16 x vec4).
 *   - 256-byte aligned for Vulkan minUniformBufferOffsetAlignment & L2 caches.
 *   - Unpacked float4 fields: natively readable in GLSL 330 Core, ESSL 310,
 *     Vulkan GLSL 450, Metal 3 MSL, and CUDA with zero half-float unpacking.
 */
typedef struct SageMaterialGpu {
    float base_color_metallic[4]; /* rgb = base_color * base_weight, w = metallic */
    float rough_aniso[4];         /* x = roughness, y = diffuse_rough, z = aniso, w = aniso_rot */
    float spec_tint_ior[4];       /* rgb = specular_tint, w = ior */
    float f82_spec_level[4];      /* rgb = f82_tint, w = specular_ior_level */
    float coat_tint_weight[4];    /* rgb = coat_tint, w = coat_weight */
    float coat_irid[4];           /* x = coat_rough, y = coat_ior, z = irid, w = thickness_nm */
    float sheen_col_weight[4];    /* rgb = sheen_color, w = sheen_weight */
    float sheen_trans[4];         /* x = sheen_rough, y = irid_ior, z = trans, w = trans_rough */
    float atten_col_dist[4];      /* rgb = attenuation_color, w = attenuation_distance_m */
    float sss_col_weight[4];      /* rgb = subsurface_color, w = subsurface_weight */
    float sss_rad_aniso[4];       /* xyz = radius_m * scale_m, w = subsurface_anisotropy */
    float emissive_disp[4];       /* rgb = emissive_color * emissive_strength, w = dispersion */
    float alpha_wet_norm[4];      /* x = opacity, y = alpha_cutoff, z = porosity, w = normal_scale */
    float uv_xform[4];            /* xy = uv_scale, zw = uv_offset */
    float phys_acoustic[4];       /* x = friction_dyn, y = restitution, z = density, w = absorption */
    uint32_t flags_meta[4];       /* x = lobe_flags, y = shading_flags, z = audio_tag, w = ao_u16|bucket */
} SageMaterialGpu;

/* Self-contained binary material archive header ("SAGEMTL1", little-endian). */
typedef struct SageMaterialBlobHeader {
    char magic[8];           /* "SAGEMTL1" */
    uint32_t version;        /* SAGE_MTL1_VERSION (1) */
    uint32_t material_count; /* Number of SageMaterialDesc records following */
    uint32_t record_bytes;   /* sizeof(SageMaterialDesc) layout sanity guard */
    uint32_t payload_crc32;  /* IEEE 802.3 CRC32 over serialized payload bytes */
    uint64_t payload_xxh64;  /* XXH64 over serialized payload bytes */
} SageMaterialBlobHeader;

/* =========================================================================
 * Descriptor Defaults, Presets, Sanitization, Packing & Interop
 * =========================================================================*/
SageMaterialDesc sage_material_desc_default(void);
SageMaterialDesc sage_material_preset(SageMaterialPreset preset);
const char* sage_material_preset_name(SageMaterialPreset preset);
/* Case-insensitive lookup by preset name (returns 1 on match, 0 otherwise). */
int sage_material_preset_from_name(const char* name, SageMaterialPreset* out_preset);

/* Clamps parameters to valid physical ranges and replaces NaN/Inf safely. */
void sage_material_sanitize(SageMaterialDesc* desc);

/* Computes active optical lobe flags (SageMaterialLobeFlags) for fast shader branching. */
uint32_t sage_material_compute_lobe_flags(const SageMaterialDesc* desc);

/* Classifies the material into a coarse rasterizer pass bucket. */
SageMaterialBucket sage_material_classify_bucket(const SageMaterialDesc* desc);

/* Packs a sanitized descriptor into the exact 256-byte GPU record. */
void sage_material_pack_gpu(const SageMaterialDesc* desc, SageMaterialGpu* out_gpu);

/*
 * Applies dynamic rain/surface wetness [0, 1] (e.g. SageWeatherState::wetness):
 * porous dielectrics darken, compress roughness, gain a thin water clearcoat
 * (IOR 1.333), and lose surface friction. `out_wet` may alias `dry`.
 */
void sage_material_apply_wetness(const SageMaterialDesc* dry,
                                 float wetness_0_to_1,
                                 SageMaterialDesc* out_wet);

/*
 * Copies dynamic friction (adjusted by `wetness_0_to_1`), restitution, and
 * `audio_material_tag` onto a SagePhysicsBody component.
 */
void sage_material_apply_to_body(const SageMaterialDesc* mat,
                                 float wetness_0_to_1,
                                 SagePhysicsBody* io_body);

/* =========================================================================
 * SAGEMTL1 Binary Serialization (Little-Endian, CRC32 + XXH64 Verified)
 * =========================================================================*/
SageResult sage_material_serialize(const SageMaterialDesc* descs,
                                   uint32_t count,
                                   const SageAllocator* allocator,
                                   uint8_t** out_bytes,
                                   size_t* out_size);

SageResult sage_material_deserialize(const uint8_t* bytes,
                                     size_t size,
                                     const SageAllocator* allocator,
                                     SageMaterialDesc** out_descs,
                                     uint32_t* out_count);

/* =========================================================================
 * Generational Material Library (SageMaterialLib)
 * =========================================================================*/
typedef struct SageMaterialLib SageMaterialLib;

typedef struct SageMaterialLibConfig {
    uint32_t max_materials;   /* 0 selects 512 */
    int32_t preload_presets;  /* 1 = register all built-in presets at creation */
} SageMaterialLibConfig;

SageMaterialLibConfig sage_material_lib_config_default(void);
SageMaterialLib* sage_material_lib_create(const SageMaterialLibConfig* config,
                                          const SageAllocator* allocator);
void sage_material_lib_destroy(SageMaterialLib* lib);

/* Registers a new material (refcount = 1). Duplicate non-empty names return SAGE_ERR_BUSY. */
SageResult sage_material_lib_add(SageMaterialLib* lib,
                                 const SageMaterialDesc* desc,
                                 SageMaterialHandle* out_handle);

/* Registers or updates an existing material by name (ideal for hot reload). */
SageResult sage_material_lib_upsert(SageMaterialLib* lib,
                                    const SageMaterialDesc* desc,
                                    SageMaterialHandle* out_handle);

SageResult sage_material_lib_update(SageMaterialLib* lib,
                                    SageMaterialHandle handle,
                                    const SageMaterialDesc* desc);

SageResult sage_material_lib_retain(SageMaterialLib* lib, SageMaterialHandle handle);
SageResult sage_material_lib_release(SageMaterialLib* lib, SageMaterialHandle handle);

int sage_material_lib_valid(const SageMaterialLib* lib, SageMaterialHandle handle);
uint32_t sage_material_lib_refcount(const SageMaterialLib* lib, SageMaterialHandle handle);
uint32_t sage_material_lib_count(const SageMaterialLib* lib);
uint64_t sage_material_lib_revision(const SageMaterialLib* lib);

/* O(1) average XXH64 lookup by name; returns SAGE_MATERIAL_INVALID_HANDLE if absent. */
SageMaterialHandle sage_material_lib_find(const SageMaterialLib* lib, const char* name);
SageMaterialHandle sage_material_lib_find_hash(const SageMaterialLib* lib, uint64_t name_xxh64);

/* Returns borrowed read-only pointer (valid until update/destroy of that slot). */
const SageMaterialDesc* sage_material_lib_get(const SageMaterialLib* lib,
                                              SageMaterialHandle handle);
const SageMaterialGpu* sage_material_lib_get_gpu(const SageMaterialLib* lib,
                                                 SageMaterialHandle handle);

/*
 * Exports packed GPU records for all slots in [0, capacity) indexed directly
 * by `SAGE_MATERIAL_INDEX(handle) - 1`, returning highest slot count written.
 */
uint32_t sage_material_lib_pack_table(const SageMaterialLib* lib,
                                      SageMaterialGpu* out_table,
                                      uint32_t table_capacity);

/* Serializes all live materials in `lib` to SAGEMTL1, or upserts from a blob. */
SageResult sage_material_lib_save_blob(const SageMaterialLib* lib,
                                       const SageAllocator* allocator,
                                       uint8_t** out_bytes,
                                       size_t* out_size);
SageResult sage_material_lib_load_blob(SageMaterialLib* lib,
                                       const uint8_t* bytes,
                                       size_t size,
                                       uint32_t* out_loaded_count);

/* =========================================================================
 * Shading Frame & Math Utilities
 * =========================================================================*/
typedef struct SageBsdfFrame {
    float tangent[3];   /* Local +X */
    float bitangent[3]; /* Local +Y */
    float normal[3];    /* Local +Z */
} SageBsdfFrame;

/* Builds a branchless right-handed ONB (Duff et al. 2017) from unit normal `n`. */
void sage_bsdf_frame_from_normal(const float n[3], SageBsdfFrame* out_frame);

/* Builds ONB from normal + tangent hint, rotated around `n` by `aniso_rotation_rad`. */
void sage_bsdf_frame_from_nt(const float n[3],
                             const float tangent_hint[3],
                             float aniso_rotation_rad,
                             SageBsdfFrame* out_frame);

void sage_bsdf_frame_to_local(const SageBsdfFrame* frame,
                              const float world_v[3],
                              float out_local[3]);
void sage_bsdf_frame_to_world(const SageBsdfFrame* frame,
                              const float local_v[3],
                              float out_world[3]);

/* Multiple Importance Sampling heuristics (Veach 1995). */
float sage_mis_balance_heuristic(float pdf_a, float pdf_b);
float sage_mis_power_heuristic(float pdf_a, float pdf_b);

/* =========================================================================
 * Fresnel Suite & Spectral / Volumetric Helpers
 * =========================================================================*/
/* Exact unpolarized dielectric Fresnel reflectance for entering/exiting ray.
 * `cos_theta_i` may be signed or >= 0 (magnitude is used against eta_i -> eta_t).
 * Returns 1.0 under Total Internal Reflection (TIR). */
float sage_fresnel_dielectric(float cos_theta_i, float eta_i, float eta_t);

/* Schlick dielectric/conductor reflectance approximation. */
void sage_fresnel_schlick(float cos_theta, const float f0[3], float out_f[3]);

/* Adobe/OpenPBR F82-tint conductor Fresnel (accurate metallic edge darkening). */
void sage_fresnel_conductor_f82(float cos_theta,
                                const float f0[3],
                                const float f82_tint[3],
                                float out_f[3]);

/* Belcour & Barla (2017) Airy thin-film iridescence reflectance in linear sRGB. */
void sage_fresnel_thin_film(float outside_ior,
                            float film_ior,
                            float cos_theta_1,
                            float thickness_nm,
                            const float base_f0[3],
                            float out_rgb[3]);

/* Computes dielectric F0 from interior IOR and KHR_materials_specular level. */
float sage_bsdf_ior_to_f0(float ior, float specular_ior_level);

/* Beer-Lambert volumetric transmittance T(d) = exp(-sigma_a * distance_m). */
void sage_bsdf_beer_lambert(const float attenuation_color[3],
                            float attenuation_distance_m,
                            float distance_m,
                            float out_transmittance[3]);

/* Cauchy dispersion IOR at `wavelength_nm` (Fraunhofer C/d/F: 656.3 / 587.6 / 486.1 nm).
 * `dispersion` follows glTF KHR_materials_dispersion = 20 / V_d (0 = non-dispersive). */
float sage_bsdf_cauchy_ior(float ior_d, float dispersion, float wavelength_nm);

/* =========================================================================
 * Microfacet GGX, Multiscattering LUT & Individual BRDF Lobes
 * =========================================================================*/
/* Maps perceptual roughness [0,1] and anisotropy [-0.99,0.99] -> (ax, ay). */
void sage_bsdf_roughness_to_alpha(float roughness,
                                  float anisotropy,
                                  float* out_ax,
                                  float* out_ay);

float sage_bsdf_ggx_d(const float h[3], float ax, float ay);
float sage_bsdf_ggx_lambda(const float w[3], float ax, float ay);
float sage_bsdf_ggx_g1(const float w[3], float ax, float ay);
float sage_bsdf_ggx_g2(const float wo[3], const float wi[3], float ax, float ay);

/* Heitz (2018) GGX visible normal distribution (VNDF) importance sampler.
 * `wo` may be in upper or lower hemisphere; returned `out_h` always has z >= 0. */
void sage_bsdf_ggx_sample_vndf(const float wo[3],
                               float ax,
                               float ay,
                               float u1,
                               float u2,
                               float out_h[3]);
float sage_bsdf_ggx_pdf_vndf(const float wo[3], const float h[3], float ax, float ay);

/* Bilinear lookup into precomputed static const height-correlated Smith GGX
 * single-scattering directional albedo E(mu, roughness) and E_avg(roughness). */
float sage_bsdf_ggx_directional_albedo(float cos_theta, float roughness);
float sage_bsdf_ggx_average_albedo(float roughness);

/* Offline/runtime baker generating an arbitrary-size `width x height` (mu x rough)
 * directional albedo table and `height`-entry E_avg curve using QMC VNDF quadrature. */
SageResult sage_bsdf_bake_ggx_lut(uint32_t width_mu,
                                  uint32_t height_rough,
                                  uint32_t samples_per_texel,
                                  float* out_e_table,
                                  float* out_e_avg);

/*
 * Offline/runtime baker generating a combined 4-channel BSDF lookup table
 * (`width_mu * height_rough * 4` floats, row-major by roughness y then mu x)
 * for M15/M16 precomputed GPU LUTs (`luts/bsdf_ggx_sheen`, 32x32 RGBA16F):
 *   R = Karis split-sum DFG scale A(mu, rough)
 *   G = Karis split-sum DFG bias  B(mu, rough)  [note: R + G == E_ggx(mu, rough)]
 *   B = Kulla-Conty hemispherical average GGX albedo E_avg(rough)
 *   A = Charlie microfiber sheen directional albedo E_sheen(mu, sheen_rough)
 */
SageResult sage_bsdf_bake_dfg_sheen_lut(uint32_t width_mu,
                                        uint32_t height_rough,
                                        uint32_t samples_per_texel,
                                        float* out_rgba32f);

/*
 * Pure-C99 equirectangular HDRI -> Image-Based Lighting (IBL) convolution:
 *   - Converts float32 RGB/RGBA equirectangular HDR environment (`src_w x src_h`)
 *     into a cosine-weighted Lambertian Diffuse Irradiance map (`irr_w x irr_h`,
 *     RGBA16F) and a GGX importance-sampled Prefiltered Specular Radiance mip
 *     chain (`rad_w x rad_h`, `rad_mip_count` mips, RGBA16F packed tightly in
 *     `out_rad_mips_rgba16f` in mip order 0..rad_mip_count-1).
 *   - IEEE 754 binary16 conversion helpers exposed for runtime & offline packers.
 */
uint16_t sage_f32_to_f16(float f);
float sage_f16_to_f32(uint16_t h);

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
                                          uint16_t* out_rad_mips_rgba16f);

/* Generates a clean procedural equirectangular HDR studio or outdoor sky dome (RGBA32F). */
SageResult sage_ibl_generate_procedural_hdr(int32_t style, /* 0 = studio, 1 = outdoor */
                                            uint32_t width,
                                            uint32_t height,
                                            float* out_rgba32f);

/* Energy-conserving Fujii qualitative Oren-Nayar diffuse reflectance factor (includes 1/pi). */
float sage_bsdf_oren_nayar_eval(const float wo[3], const float wi[3], float diffuse_roughness);

/* Charlie microfiber sheen NDF & Estevez-Kulla shadowing (includes 1/(4*mu_o*mu_i)). */
float sage_bsdf_charlie_sheen_eval(const float wo[3], const float wi[3], float sheen_roughness);

/* =========================================================================
 * Unified Layered BSDF (BRDF + BTDF) Evaluation, PDF & Importance Sampling
 * =========================================================================*/
typedef enum SageBsdfTransportMode {
    SAGE_BSDF_TRANSPORT_RADIANCE = 0,   /* Camera -> light path tracing (includes eta_o^2/eta_i^2) */
    SAGE_BSDF_TRANSPORT_IMPORTANCE = 1  /* Light -> camera / white-furnace albedo test */
} SageBsdfTransportMode;

typedef enum SageBsdfSampleFlags {
    SAGE_BSDF_SAMPLE_NONE         = 0u,
    SAGE_BSDF_SAMPLE_REFLECTION   = 1u << 0,
    SAGE_BSDF_SAMPLE_TRANSMISSION = 1u << 1,
    SAGE_BSDF_SAMPLE_DIFFUSE      = 1u << 2,
    SAGE_BSDF_SAMPLE_GLOSSY       = 1u << 3,
    SAGE_BSDF_SAMPLE_DELTA        = 1u << 4,
    SAGE_BSDF_SAMPLE_CLEARCOAT    = 1u << 5,
    SAGE_BSDF_SAMPLE_SHEEN        = 1u << 6,
    SAGE_BSDF_SAMPLE_SUBSURFACE   = 1u << 7
} SageBsdfSampleFlags;

typedef struct SageBsdfSample {
    float wi[3];         /* Sampled local incident direction (pointing away from surface) */
    float f[3];          /* Evaluated BSDF value (for delta events, reflectance / |wi.z|) */
    float pdf;           /* Solid-angle PDF (or discrete lobe prob for delta events) */
    float eta;           /* Relative IOR eta_o / eta_i on transmission (1.0 on reflection) */
    uint32_t flags;      /* Bitmask of SageBsdfSampleFlags */
    int32_t valid;       /* 1 if sample succeeded with pdf > 0 */
} SageBsdfSample;

/* Evaluates the continuous (non-delta) layered BSDF f(wo, wi) in local shading space. */
void sage_bsdf_eval(const SageMaterialDesc* mat,
                    const float wo[3],
                    const float wi[3],
                    SageBsdfTransportMode mode,
                    float out_f[3]);

/* Returns the solid-angle PDF p(wi | wo) matching sage_bsdf_sample() for non-delta lobes. */
float sage_bsdf_pdf(const SageMaterialDesc* mat,
                    const float wo[3],
                    const float wi[3]);

/* Importance-samples one outgoing scattering direction wi given local wo and
 * uniform random numbers u_lobe, u1, u2 in [0, 1). */
void sage_bsdf_sample(const SageMaterialDesc* mat,
                      const float wo[3],
                      float u_lobe,
                      float u1,
                      float u2,
                      SageBsdfTransportMode mode,
                      SageBsdfSample* out_sample);

/* Evaluates smooth/rough refraction direction wi across microfacet normal h (h·wo > 0).
 * Returns 1 on refraction, 0 on Total Internal Reflection (TIR). */
int sage_bsdf_refract(const float wo[3],
                      const float h[3],
                      float eta_o,
                      float eta_i,
                      float out_wi[3]);

/* Nested dielectric transport. exterior_ior is the IOR on the +normal side;
 * wo.z selects entering/exiting exactly as in the air-interface functions.
 * The authored material IOR is absolute; air bubbles in denser media work too. */
void sage_bsdf_eval_medium(const SageMaterialDesc* mat, float exterior_ior,
                          const float wo[3], const float wi[3],
                          SageBsdfTransportMode mode, float out_f[3]);
float sage_bsdf_pdf_medium(const SageMaterialDesc* mat, float exterior_ior,
                          const float wo[3], const float wi[3]);
void sage_bsdf_sample_medium(const SageMaterialDesc* mat, float exterior_ior,
                            const float wo[3], float u_lobe, float u1, float u2,
                            SageBsdfTransportMode mode, SageBsdfSample* out_sample);

/* =========================================================================
 * BSSRDF (Christensen-Burley 2015), Separable SSSS Kernel & Volume Phase
 * =========================================================================*/
/* Maps target diffuse albedo A in [0, 1] to Burley diffusion scaling factor s(A). */
float sage_bssrdf_burley_scaling(float albedo);

/* Evaluates Christensen-Burley normalized diffusion radial profile R_d(r) [1/m^2],
 * normalized such that integral_0^inf 2*pi*r * R_d(r) dr = albedo. */
float sage_bssrdf_burley_eval(float radius_m, float albedo, float mean_free_path_m);

/* Evaluates per-channel RGB R_d(r) directly from a SageMaterialDesc. */
void sage_bssrdf_eval_rgb(const SageMaterialDesc* mat, float radius_m, float out_rd[3]);

/* Exact closed-form inverse-CDF sampler (Cardano depressed cubic) for radius r >= 0
 * given u in [0, 1). Returns sampled radius in meters. */
float sage_bssrdf_burley_sample_r(float u, float albedo, float mean_free_path_m);

/* 1D radial PDF p_r(r) = 2*pi*r * p_area(r), integrates to 1 over r in [0, inf). */
float sage_bssrdf_burley_pdf_r(float radius_m, float albedo, float mean_free_path_m);

/* 2D surface-area PDF p_area(r) = R_d(r) / albedo, integrates to 1 over R^2. */
float sage_bssrdf_burley_pdf_area(float radius_m, float albedo, float mean_free_path_m);

typedef struct SageSssKernelTap {
    float offset_m;  /* Signed 1D offset in meters from center pixel */
    float weight[3]; /* Linear RGB tap weight (sums to 1.0 per channel across kernel) */
} SageSssKernelTap;

/*
 * Bakes a symmetric odd-length 1D separable Burley diffusion kernel (Jimenez 2015)
 * for screen-space subsurface scattering (tap_count odd in [3, SAGE_BSSRDF_MAX_KERNEL_TAPS]).
 * Per-channel RGB weights strictly sum to 1.0.
 */
SageResult sage_bssrdf_bake_separable_kernel(const SageMaterialDesc* mat,
                                             uint32_t tap_count,
                                             SageSssKernelTap* out_taps);

/*
 * Bakes a 2D Pre-Integrated Skin / Curvature Subsurface LUT (Penner 2011 +
 * Christensen-Burley diffusion profile) for zero-writeback TBDR / Mali-G610
 * single-pass SSS (`width_ndotl * height_curv * 4` floats, RGBA32F):
 *   U = NdotL in [-1, 1] -> (NdotL * 0.5 + 0.5)
 *   V = normalized curvature 1/R in [0, 1] (mapped to radius 0.005..0.08 m)
 *   RGB = pre-integrated diffuse irradiance scatter per RGB channel (human skin
 *         normalized Burley radii [1.0, 0.35, 0.20] * scale)
 *   A   = pre-integrated backlit thin translucency falloff
 */
SageResult sage_bssrdf_bake_preintegrated_lut(uint32_t width_ndotl,
                                              uint32_t height_curv,
                                              float* out_rgba32f);

/* Fast single-pass thin backlit subsurface translucency (for foliage, ears, wax).
 * `thickness_m` is local optical path through the object. */
void sage_bssrdf_eval_thin_translucency(const SageMaterialDesc* mat,
                                        const float wo[3],
                                        const float wi[3],
                                        float thickness_m,
                                        float out_f[3]);

/* Henyey-Greenstein phase function p_HG(cos_theta; g), normalized over 4*pi sphere.
 * `cos_theta = dot(dir_in, dir_out)` (+1 = straight forward). */
float sage_phase_hg_eval(float cos_theta, float g);

/* Importance-samples scattered travel direction `out_dir` given incoming unit
 * travel direction `dir_in`, anisotropy `g`, and uniform `u1, u2` in [0, 1). */
float sage_phase_hg_sample(const float dir_in[3],
                           float g,
                           float u1,
                           float u2,
                           float out_dir[3]);

/* Exponential free-flight distance sampler d = -ln(1 - u) / sigma_t for random-walk SSS. */
float sage_volume_sample_distance(float sigma_t, float u);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_MATERIAL_H */
