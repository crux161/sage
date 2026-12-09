/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S4 built-in engine reflection descriptors: one source of truth driving
 * property panels, validation and documentation for the core engine types.
 * Pure ISO C99, zero OS dependencies (relibc / KUMO safe).
 *
 * Each built-in serializes to a complete SAGEBIN1 schema blob (SCHM + empty
 * DATA + STRS + META + CHKS) with unhashed names, units, ranges, defaults,
 * enum choices and UI hint flags. instance_count is 0: these are reflection
 * templates; content pipelines (libsage_pack INI compiler) supply instances.
 *
 * Note: SageMaterialDesc::name is an inline char[64], not a schema value
 * type, so it is intentionally absent from the reflected field list.
 */
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_material.h"
#include "sage/sage_radio.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"

#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct BuiltinEnumChoice {
    const char* label;
    uint64_t value;
} BuiltinEnumChoice;

typedef struct BuiltinField {
    const char* name;
    uint32_t offset;
    uint16_t type;
    uint16_t hints;
    const char* units;
    const char* category;
    const char* tooltip;
    double min_value;
    double max_value;
    double step;
    double default_value;
    const BuiltinEnumChoice* choices;
    uint32_t choice_count;
    uint32_t asset_type_filter;
} BuiltinField;

typedef struct BuiltinType {
    const char* name;
    const char* display_name;
    const char* category;
    uint32_t stride;
    const BuiltinField* fields;
    uint32_t field_count;
} BuiltinType;

/* Unbounded numeric range (inactive bounds). */
#define NB .min_value = -INFINITY, .max_value = INFINITY
#define COUNT_OF(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

/* =========================================================================
 * Enum choice tables
 * =========================================================================*/
static const BuiltinEnumChoice physics_shape_choices[] = {
    { "Box", 1u }, { "Sphere", 2u }, { "Capsule", 3u }, { "Convex Hull", 4u },
    { "Mesh", 5u }, { "Heightfield", 6u }, { "Compound", 7u }
};

static const BuiltinEnumChoice physics_flag_choices[] = {
    { "Static", 1u }, { "Kinematic", 2u }, { "Trigger", 4u }
};

static const BuiltinEnumChoice tonemap_choices[] = {
    { "ACES", 0u }, { "AgX", 1u }
};

static const BuiltinEnumChoice weather_choices[] = {
    { "Clear", 0u }, { "Partly Cloudy", 1u }, { "Overcast", 2u },
    { "Rain", 3u }, { "Thunderstorm", 4u }
};

static const BuiltinEnumChoice sky_region_choices[] = {
    { "Global", 0u }, { "Urban", 1u }, { "Coastal", 2u }
};

static const BuiltinEnumChoice material_flag_choices[] = {
    { "Double Sided", 1u }, { "Thin Walled", 2u }, { "Alpha Cutout", 4u },
    { "Unlit", 8u }, { "Multiscatter", 16u }
};

/* =========================================================================
 * Field tables (offsets via offsetof; wire types from SageSchemaFieldType)
 * =========================================================================*/
static const BuiltinField transform_fields[] = {
    { .name = "position_m", .offset = offsetof(SageTransform, position_m),
      .type = SAGE_SCHEMA_FIELD_VEC3, NB, .units = "m", .category = "Transform" },
    { .name = "rotation_xyzw", .offset = offsetof(SageTransform, rotation_xyzw),
      .type = SAGE_SCHEMA_FIELD_QUAT, NB, .category = "Transform",
      .tooltip = "Unit quaternion, x/y/z/w order" },
    { .name = "scale", .offset = offsetof(SageTransform, scale),
      .type = SAGE_SCHEMA_FIELD_VEC3, NB, .default_value = 1.0, .category = "Transform" }
};

static const BuiltinField physics_body_fields[] = {
    { .name = "shape", .offset = offsetof(SagePhysicsBody, shape),
      .type = SAGE_SCHEMA_FIELD_ENUM_U32, NB, .default_value = 1.0,
      .choices = physics_shape_choices, .choice_count = COUNT_OF(physics_shape_choices),
      .category = "Collider" },
    { .name = "flags", .offset = offsetof(SagePhysicsBody, flags),
      .type = SAGE_SCHEMA_FIELD_FLAGS_U32, NB,
      .choices = physics_flag_choices, .choice_count = COUNT_OF(physics_flag_choices),
      .category = "Collider" },
    { .name = "material_tag", .offset = offsetof(SagePhysicsBody, material_tag),
      .type = SAGE_SCHEMA_FIELD_U32, NB, .category = "Surface" },
    { .name = "collision_layer", .offset = offsetof(SagePhysicsBody, collision_layer),
      .type = SAGE_SCHEMA_FIELD_FLAGS_U32, NB, .default_value = 1.0, .category = "Filtering" },
    { .name = "collision_mask", .offset = offsetof(SagePhysicsBody, collision_mask),
      .type = SAGE_SCHEMA_FIELD_FLAGS_U32, NB, .default_value = 4294967295.0,
      .category = "Filtering" },
    { .name = "mass_kg", .offset = offsetof(SagePhysicsBody, mass_kg),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1e9,
      .units = "kg", .category = "Dynamics" },
    { .name = "friction", .offset = offsetof(SagePhysicsBody, friction),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 10.0,
      .step = 0.01, .default_value = 0.5, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Surface" },
    { .name = "restitution", .offset = offsetof(SagePhysicsBody, restitution),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1.0,
      .step = 0.01, .hints = SAGE_SCHEMA_HINT_SLIDER, .category = "Surface" },
    { .name = "dimensions_m", .offset = offsetof(SagePhysicsBody, dimensions_m),
      .type = SAGE_SCHEMA_FIELD_VEC3, .min_value = 0.0, .max_value = 1e6,
      .units = "m", .category = "Collider",
      .tooltip = "Box half-extents; sphere radius in x; capsule radius x / half-height y" },
    { .name = "backend_handle", .offset = offsetof(SagePhysicsBody, backend_handle),
      .type = SAGE_SCHEMA_FIELD_U64, NB,
      .hints = SAGE_SCHEMA_HINT_READONLY | SAGE_SCHEMA_HINT_HIDDEN,
      .category = "Runtime", .tooltip = "Opaque physics adapter handle (runtime-only)" }
};

static const BuiltinField audio_trigger_fields[] = {
    { .name = "event_id", .offset = offsetof(SageAudioTrigger, event_id),
      .type = SAGE_SCHEMA_FIELD_U32, NB, .category = "Audio" },
    { .name = "flags", .offset = offsetof(SageAudioTrigger, flags),
      .type = SAGE_SCHEMA_FIELD_FLAGS_U32, NB, .category = "Audio" },
    { .name = "gain", .offset = offsetof(SageAudioTrigger, gain),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 16.0,
      .step = 0.01, .default_value = 1.0, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Audio" },
    { .name = "pitch", .offset = offsetof(SageAudioTrigger, pitch),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.25, .max_value = 4.0,
      .step = 0.01, .default_value = 1.0, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Audio" }
};

static const BuiltinField camera_fields[] = {
    { .name = "position", .offset = offsetof(SageCamera3D, position),
      .type = SAGE_SCHEMA_FIELD_VEC3, NB, .units = "m", .category = "Camera" },
    { .name = "target", .offset = offsetof(SageCamera3D, target),
      .type = SAGE_SCHEMA_FIELD_VEC3, NB, .units = "m", .category = "Camera" },
    { .name = "up", .offset = offsetof(SageCamera3D, up),
      .type = SAGE_SCHEMA_FIELD_VEC3, NB, .default_value = 1.0, .category = "Camera",
      .tooltip = "Only the y component defaults to 1; supply a unit up vector" },
    { .name = "fov_y_degrees", .offset = offsetof(SageCamera3D, fov_y_degrees),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 1.0, .max_value = 179.0,
      .step = 0.5, .default_value = 60.0, .units = "deg",
      .hints = SAGE_SCHEMA_HINT_SLIDER, .category = "Lens" },
    { .name = "near_plane", .offset = offsetof(SageCamera3D, near_plane),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.001, .max_value = 10000.0,
      .default_value = 0.1, .units = "m", .category = "Lens" },
    { .name = "far_plane", .offset = offsetof(SageCamera3D, far_plane),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.1, .max_value = 1e7,
      .default_value = 1000.0, .units = "m", .category = "Lens" }
};

static const BuiltinField sun_light_fields[] = {
    { .name = "direction", .offset = offsetof(SageSunLight3D, direction),
      .type = SAGE_SCHEMA_FIELD_VEC3, NB, .category = "Sun",
      .tooltip = "Direction light travels (normalized internally)" },
    { .name = "color", .offset = offsetof(SageSunLight3D, color),
      .type = SAGE_SCHEMA_FIELD_COLOR_RGB, .min_value = 0.0, .max_value = 1.0,
      .default_value = 1.0, .hints = SAGE_SCHEMA_HINT_COLOR_LINEAR, .category = "Sun" },
    { .name = "intensity", .offset = offsetof(SageSunLight3D, intensity),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1e6,
      .default_value = 3.0, .category = "Sun" },
    { .name = "shadow_extent", .offset = offsetof(SageSunLight3D, shadow_extent),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.1, .max_value = 10000.0,
      .default_value = 50.0, .units = "m", .category = "Shadows",
      .tooltip = "Half-width of the orthographic shadow frustum" },
    { .name = "shadow_bias", .offset = offsetof(SageSunLight3D, shadow_bias),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1.0,
      .step = 0.0001, .default_value = 0.001, .category = "Shadows" },
    { .name = "cast_shadows", .offset = offsetof(SageSunLight3D, cast_shadows),
      .type = SAGE_SCHEMA_FIELD_BOOL, NB, .default_value = 1.0, .category = "Shadows" }
};

static const BuiltinField point_light_fields[] = {
    { .name = "position", .offset = offsetof(SagePointLight3D, position),
      .type = SAGE_SCHEMA_FIELD_VEC3, NB, .units = "m", .category = "Point Light" },
    { .name = "radius", .offset = offsetof(SagePointLight3D, radius),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.001, .max_value = 1e5,
      .default_value = 5.0, .units = "m", .category = "Point Light" },
    { .name = "color", .offset = offsetof(SagePointLight3D, color),
      .type = SAGE_SCHEMA_FIELD_COLOR_RGB, .min_value = 0.0, .max_value = 1.0,
      .default_value = 1.0, .hints = SAGE_SCHEMA_HINT_COLOR_LINEAR,
      .category = "Point Light" },
    { .name = "intensity", .offset = offsetof(SagePointLight3D, intensity),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1e6,
      .default_value = 1.0, .category = "Point Light" }
};

static const BuiltinField post_config_fields[] = {
    { .name = "tonemap", .offset = offsetof(SagePostConfig3D, tonemap),
      .type = SAGE_SCHEMA_FIELD_ENUM_U32, NB,
      .choices = tonemap_choices, .choice_count = COUNT_OF(tonemap_choices),
      .category = "Tonemap" },
    { .name = "exposure", .offset = offsetof(SagePostConfig3D, exposure),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.01, .max_value = 100.0,
      .step = 0.01, .default_value = 1.0, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Tonemap" },
    { .name = "bloom_threshold", .offset = offsetof(SagePostConfig3D, bloom_threshold),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 100.0,
      .step = 0.01, .default_value = 1.1, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Bloom" },
    { .name = "bloom_strength", .offset = offsetof(SagePostConfig3D, bloom_strength),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 4.0,
      .step = 0.01, .default_value = 0.28, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Bloom" },
    { .name = "saturation", .offset = offsetof(SagePostConfig3D, saturation),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 4.0,
      .step = 0.01, .default_value = 1.06, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Grading" },
    { .name = "vignette", .offset = offsetof(SagePostConfig3D, vignette),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1.0,
      .step = 0.01, .default_value = 0.18, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Grading" }
};

#define MAT_COLOR(nm, member, def) \
    { .name = nm, .offset = offsetof(SageMaterialDesc, member), \
      .type = SAGE_SCHEMA_FIELD_COLOR_RGB, .min_value = 0.0, .max_value = 1.0, \
      .default_value = def, .hints = SAGE_SCHEMA_HINT_COLOR_LINEAR, .category = "Optical" }
#define MAT_UNIT(nm, member, mn, mx, def, cat) \
    { .name = nm, .offset = offsetof(SageMaterialDesc, member), \
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = mn, .max_value = mx, \
      .step = 0.01, .default_value = def, .hints = SAGE_SCHEMA_HINT_SLIDER, .category = cat }
#define MAT_TEX(nm, member) \
    { .name = nm, .offset = offsetof(SageMaterialDesc, member), \
      .type = SAGE_SCHEMA_FIELD_U32, NB, \
      .hints = SAGE_SCHEMA_HINT_ASSET_TYPE_FILTER, \
      .asset_type_filter = SAGE_ASSET_TEXTURE, .category = "Textures" }

static const BuiltinField material_fields[] = {
    MAT_COLOR("base_color", base_color, 0.8),
    MAT_UNIT("base_weight", base_weight, 0.0, 4.0, 1.0, "Optical"),
    MAT_UNIT("metallic", metallic, 0.0, 1.0, 0.0, "Optical"),
    MAT_UNIT("roughness", roughness, 0.0, 1.0, 0.5, "Optical"),
    MAT_UNIT("diffuse_roughness", diffuse_roughness, 0.0, 1.0, 0.0, "Optical"),
    { .name = "anisotropy", .offset = offsetof(SageMaterialDesc, anisotropy),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = -0.99, .max_value = 0.99,
      .step = 0.01, .hints = SAGE_SCHEMA_HINT_SLIDER, .category = "Optical" },
    { .name = "anisotropy_rotation", .offset = offsetof(SageMaterialDesc, anisotropy_rotation),
      .type = SAGE_SCHEMA_FIELD_F32, NB, .units = "rad",
      .hints = SAGE_SCHEMA_HINT_ANGLE_RAD_AS_DEG, .category = "Optical" },
    { .name = "ior", .offset = offsetof(SageMaterialDesc, ior),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 1.0, .max_value = 3.0,
      .step = 0.01, .default_value = 1.5, .category = "Optical" },
    MAT_UNIT("specular_ior_level", specular_ior_level, 0.0, 1.0, 1.0, "Optical"),
    MAT_COLOR("specular_tint", specular_tint, 1.0),
    MAT_COLOR("f82_tint", f82_tint, 1.0),
    MAT_UNIT("coat_weight", coat_weight, 0.0, 1.0, 0.0, "Clearcoat"),
    MAT_UNIT("coat_roughness", coat_roughness, 0.0, 1.0, 0.0, "Clearcoat"),
    { .name = "coat_ior", .offset = offsetof(SageMaterialDesc, coat_ior),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 1.0, .max_value = 3.0,
      .step = 0.01, .default_value = 1.5, .category = "Clearcoat" },
    MAT_COLOR("coat_tint", coat_tint, 1.0),
    MAT_UNIT("sheen_weight", sheen_weight, 0.0, 1.0, 0.0, "Sheen"),
    { .name = "sheen_roughness", .offset = offsetof(SageMaterialDesc, sheen_roughness),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.04, .max_value = 1.0,
      .step = 0.01, .default_value = 0.3, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Sheen" },
    MAT_COLOR("sheen_color", sheen_color, 1.0),
    MAT_UNIT("iridescence", iridescence, 0.0, 1.0, 0.0, "Iridescence"),
    { .name = "iridescence_ior", .offset = offsetof(SageMaterialDesc, iridescence_ior),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 1.0, .max_value = 3.0,
      .step = 0.01, .default_value = 1.3, .category = "Iridescence" },
    { .name = "iridescence_thickness_nm", .offset = offsetof(SageMaterialDesc, iridescence_thickness_nm),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1200.0,
      .step = 1.0, .units = "nm", .category = "Iridescence" },
    MAT_UNIT("transmission", transmission, 0.0, 1.0, 0.0, "Transmission"),
    { .name = "transmission_roughness", .offset = offsetof(SageMaterialDesc, transmission_roughness),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = -1.0, .max_value = 1.0,
      .step = 0.01, .default_value = -1.0, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Transmission", .tooltip = "< 0 links to base roughness" },
    MAT_COLOR("attenuation_color", attenuation_color, 1.0),
    { .name = "attenuation_distance_m", .offset = offsetof(SageMaterialDesc, attenuation_distance_m),
      .type = SAGE_SCHEMA_FIELD_F32, NB, .units = "m", .category = "Transmission",
      .tooltip = "<= 0 disables Beer-Lambert absorption" },
    { .name = "dispersion", .offset = offsetof(SageMaterialDesc, dispersion),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 10.0,
      .step = 0.01, .category = "Transmission",
      .tooltip = "20 / Abbe number (0 = off)" },
    MAT_UNIT("subsurface_weight", subsurface_weight, 0.0, 1.0, 0.0, "Subsurface"),
    MAT_COLOR("subsurface_color", subsurface_color, 1.0),
    { .name = "subsurface_radius_m", .offset = offsetof(SageMaterialDesc, subsurface_radius_m),
      .type = SAGE_SCHEMA_FIELD_VEC3, .min_value = 0.0, .max_value = 1000.0,
      .default_value = 1.0, .units = "m", .category = "Subsurface" },
    { .name = "subsurface_scale_m", .offset = offsetof(SageMaterialDesc, subsurface_scale_m),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1000.0,
      .step = 0.01, .default_value = 1.0, .units = "m", .category = "Subsurface" },
    { .name = "subsurface_anisotropy", .offset = offsetof(SageMaterialDesc, subsurface_anisotropy),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = -0.95, .max_value = 0.95,
      .step = 0.01, .category = "Subsurface" },
    MAT_COLOR("emissive_color", emissive_color, 0.0),
    { .name = "emissive_strength", .offset = offsetof(SageMaterialDesc, emissive_strength),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1e6,
      .hints = SAGE_SCHEMA_HINT_COLOR_HDR, .category = "Emission" },
    MAT_UNIT("opacity", opacity, 0.0, 1.0, 1.0, "Surface"),
    MAT_UNIT("alpha_cutoff", alpha_cutoff, 0.0, 1.0, 0.0, "Surface"),
    MAT_UNIT("ao", ao, 0.0, 1.0, 1.0, "Surface"),
    { .name = "shading_flags", .offset = offsetof(SageMaterialDesc, shading_flags),
      .type = SAGE_SCHEMA_FIELD_FLAGS_U32, NB, .default_value = 16.0,
      .choices = material_flag_choices, .choice_count = COUNT_OF(material_flag_choices),
      .category = "Surface" },
    MAT_TEX("albedo_tex", albedo_tex),
    MAT_TEX("orm_tex", orm_tex),
    MAT_TEX("normal_tex", normal_tex),
    MAT_TEX("emissive_tex", emissive_tex),
    MAT_TEX("transmission_tex", transmission_tex),
    MAT_TEX("thickness_tex", thickness_tex),
    MAT_TEX("coat_tex", coat_tex),
    MAT_TEX("sheen_tex", sheen_tex),
    MAT_TEX("anisotropy_tex", anisotropy_tex),
    { .name = "normal_scale", .offset = offsetof(SageMaterialDesc, normal_scale),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 4.0,
      .step = 0.01, .default_value = 1.0, .hints = SAGE_SCHEMA_HINT_SLIDER,
      .category = "Textures" },
    { .name = "uv_scale", .offset = offsetof(SageMaterialDesc, uv_scale),
      .type = SAGE_SCHEMA_FIELD_VEC2, NB, .default_value = 1.0, .category = "UV" },
    { .name = "uv_offset", .offset = offsetof(SageMaterialDesc, uv_offset),
      .type = SAGE_SCHEMA_FIELD_VEC2, NB, .category = "UV" },
    { .name = "density_kg_m3", .offset = offsetof(SageMaterialDesc, density_kg_m3),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 1e6,
      .default_value = 1000.0, .units = "kg/m^3", .category = "Physical" },
    { .name = "friction_static", .offset = offsetof(SageMaterialDesc, friction_static),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 10.0,
      .step = 0.01, .default_value = 0.5, .category = "Physical" },
    { .name = "friction_dynamic", .offset = offsetof(SageMaterialDesc, friction_dynamic),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 10.0,
      .step = 0.01, .default_value = 0.4, .category = "Physical" },
    MAT_UNIT("restitution", restitution, 0.0, 1.0, 0.0, "Physical"),
    MAT_UNIT("wetness_porosity", wetness_porosity, 0.0, 1.0, 0.0, "Weather"),
    { .name = "audio_material_tag", .offset = offsetof(SageMaterialDesc, audio_material_tag),
      .type = SAGE_SCHEMA_FIELD_U32, NB, .category = "Acoustic" },
    MAT_UNIT("acoustic_absorption", acoustic_absorption, 0.0, 1.0, 0.1, "Acoustic")
};

static const BuiltinField sky_config_fields[] = {
    { .name = "initial_hour", .offset = offsetof(SageSkyConfig, initial_hour),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 24.0,
      .step = 0.05, .default_value = 10.5, .units = "h",
      .hints = SAGE_SCHEMA_HINT_SLIDER, .category = "Timecycle",
      .tooltip = "[0, 24) wraps at midnight" },
    { .name = "time_scale_hours_per_sec", .offset = offsetof(SageSkyConfig, time_scale_hours_per_sec),
      .type = SAGE_SCHEMA_FIELD_F32, .min_value = 0.0, .max_value = 100.0,
      .step = 0.01, .units = "h/s", .category = "Timecycle",
      .tooltip = "0 = static sky" },
    { .name = "initial_preset", .offset = offsetof(SageSkyConfig, initial_preset),
      .type = SAGE_SCHEMA_FIELD_ENUM_U32, NB,
      .choices = weather_choices, .choice_count = COUNT_OF(weather_choices),
      .category = "Weather" },
    { .name = "initial_region", .offset = offsetof(SageSkyConfig, initial_region),
      .type = SAGE_SCHEMA_FIELD_ENUM_U32, NB,
      .choices = sky_region_choices, .choice_count = COUNT_OF(sky_region_choices),
      .category = "Weather" },
    { .name = "rng_seed", .offset = offsetof(SageSkyConfig, rng_seed),
      .type = SAGE_SCHEMA_FIELD_U32, NB, .category = "Determinism" }
};

static const BuiltinField radio_station_fields[] = {
    { .name = "name", .offset = 0u, .type = SAGE_SCHEMA_FIELD_STR, NB,
      .category = "Station" },
    { .name = "frequency_mhz", .offset = 4u, .type = SAGE_SCHEMA_FIELD_F32,
      .min_value = 87.5, .max_value = 108.0, .step = 0.1, .default_value = 88.5,
      .units = "MHz", .hints = SAGE_SCHEMA_HINT_SLIDER, .category = "Station" },
    { .name = "track0", .offset = 8u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Playlist" },
    { .name = "track1", .offset = 12u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Playlist" },
    { .name = "track2", .offset = 16u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Playlist" },
    { .name = "track3", .offset = 20u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Playlist" },
    { .name = "track4", .offset = 24u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Playlist" },
    { .name = "track5", .offset = 28u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Playlist" },
    { .name = "track6", .offset = 32u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Playlist" },
    { .name = "track7", .offset = 36u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Playlist" },
    { .name = "ident", .offset = 40u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Segments" },
    { .name = "dj_day", .offset = 44u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Segments" },
    { .name = "dj_night", .offset = 48u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Segments" },
    { .name = "dj_storm", .offset = 52u, .type = SAGE_SCHEMA_FIELD_STR, NB, .category = "Segments" }
};

static const BuiltinType builtin_types[] = {
    { "SageTransform", "Transform", "Scene",
      (uint32_t)sizeof(SageTransform), transform_fields, COUNT_OF(transform_fields) },
    { "SagePhysicsBody", "Physics Body", "Physics",
      (uint32_t)sizeof(SagePhysicsBody), physics_body_fields, COUNT_OF(physics_body_fields) },
    { "SageAudioTrigger", "Audio Trigger", "Audio",
      (uint32_t)sizeof(SageAudioTrigger), audio_trigger_fields, COUNT_OF(audio_trigger_fields) },
    { "SageCamera3D", "Camera", "Rendering",
      (uint32_t)sizeof(SageCamera3D), camera_fields, COUNT_OF(camera_fields) },
    { "SageSunLight3D", "Sun Light", "Rendering",
      (uint32_t)sizeof(SageSunLight3D), sun_light_fields, COUNT_OF(sun_light_fields) },
    { "SagePointLight3D", "Point Light", "Rendering",
      (uint32_t)sizeof(SagePointLight3D), point_light_fields, COUNT_OF(point_light_fields) },
    { "SagePostConfig3D", "Post Processing", "Rendering",
      (uint32_t)sizeof(SagePostConfig3D), post_config_fields, COUNT_OF(post_config_fields) },
    { "SageMaterialDesc", "Material", "Materials",
      (uint32_t)sizeof(SageMaterialDesc), material_fields, COUNT_OF(material_fields) },
    { "SageSkyConfig", "Sky Timecycle", "Sky",
      (uint32_t)sizeof(SageSkyConfig), sky_config_fields, COUNT_OF(sky_config_fields) },
    { "SageRadioStation", "Radio Station", "Audio",
      56u, radio_station_fields, COUNT_OF(radio_station_fields) }
};

uint32_t sage_schema_builtin_count(void) {
    return COUNT_OF(builtin_types);
}

SageResult sage_schema_builtin_name(uint32_t index, const char** out_name) {
    if (!out_name || index >= COUNT_OF(builtin_types)) return SAGE_ERR_ARGUMENT;
    *out_name = builtin_types[index].name;
    return SAGE_OK;
}

static const BuiltinType* builtin_find(const char* type_name) {
    uint32_t i;
    if (!type_name) return NULL;
    for (i = 0u; i < COUNT_OF(builtin_types); ++i)
        if (strcmp(builtin_types[i].name, type_name) == 0) return &builtin_types[i];
    return NULL;
}

/* =========================================================================
 * Serialization: SCHM + empty DATA + STRS + META + CHKS
 * =========================================================================*/
typedef struct StrPool {
    const SageAllocator* allocator;
    char* data;
    size_t size;
    size_t capacity;
} StrPool;

static uint32_t str_pool_off(StrPool* pool, const char* text) {
    size_t len, i;
    if (!text) return SAGE_SCHEMA_NO_STRING;
    len = strlen(text) + 1u;
    if (pool->size > 0u) {
        for (i = 0u; i + len <= pool->size; ++i) {
            if (memcmp(pool->data + i, text, len) == 0) return (uint32_t)i;
        }
    }
    if (pool->size + len > pool->capacity) {
        size_t capacity = pool->capacity ? pool->capacity : 256u;
        char* grown;
        while (capacity < pool->size + len) capacity *= 2u;
        grown = (char*)sage_realloc(pool->allocator, pool->data, capacity);
        if (!grown) return SAGE_SCHEMA_NO_STRING;
        pool->data = grown;
        pool->capacity = capacity;
    }
    {
        uint32_t off = (uint32_t)pool->size;
        memcpy(pool->data + pool->size, text, len);
        pool->size += len;
        return off;
    }
}

static void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4u); }
static void put64(uint8_t* p, uint64_t v) { memcpy(p, &v, 8u); }

SageResult sage_schema_builtin_serialize(const char* type_name,
                                         const SageAllocator* allocator,
                                         uint8_t** out_bytes, size_t* out_size) {
    const BuiltinType* type = builtin_find(type_name);
    StrPool strs;
    SageSchemaFieldDesc* field_descs = NULL;
    SageSchemaFieldMeta* field_metas = NULL;
    SageSchemaEnumChoice* choices = NULL;
    SageSchemaStructDesc sd;
    SageSchemaStructMeta sm;
    uint8_t* schm = NULL;
    uint8_t* meta = NULL;
    uint8_t* out = NULL;
    size_t schm_size, meta_size, total, off;
    uint32_t f, choice_total = 0u, choice_base = 0u;
    SageResult result = SAGE_ERR_NOMEM;

    if (!type || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL;
    *out_size = 0u;

    memset(&strs, 0, sizeof(strs));
    strs.allocator = allocator;

    for (f = 0u; f < type->field_count; ++f)
        choice_total += type->fields[f].choice_count;

    field_descs = (SageSchemaFieldDesc*)sage_calloc(allocator,
                      type->field_count ? type->field_count : 1u, sizeof(*field_descs));
    field_metas = (SageSchemaFieldMeta*)sage_calloc(allocator,
                      type->field_count ? type->field_count : 1u, sizeof(*field_metas));
    if (choice_total > 0u)
        choices = (SageSchemaEnumChoice*)sage_calloc(allocator, choice_total, sizeof(*choices));
    if (!field_descs || !field_metas || (choice_total > 0u && !choices)) goto done;

    /* STRS + descriptors + META records. */
    memset(&sd, 0, sizeof(sd));
    sd.name_hash = sage_xxh64_str(type->name);
    sd.stride = type->stride;
    sd.instance_count = 0u;
    sd.data_offset = 0u;
    sd.first_field = 0u;
    sd.field_count = type->field_count;

    memset(&sm, 0, sizeof(sm));
    sm.name_off = str_pool_off(&strs, type->name);
    sm.display_name_off = str_pool_off(&strs, type->display_name);
    sm.category_off = str_pool_off(&strs, type->category);

    for (f = 0u; f < type->field_count; ++f) {
        const BuiltinField* bf = &type->fields[f];
        SageSchemaFieldDesc* fd = &field_descs[f];
        SageSchemaFieldMeta* fm = &field_metas[f];
        uint32_t c;

        fd->name_hash = sage_xxh64_str(bf->name);
        fd->offset = bf->offset;
        fd->field_type = bf->type;

        fm->name_off = str_pool_off(&strs, bf->name);
        fm->display_name_off = fm->name_off;
        fm->units_off = str_pool_off(&strs, bf->units);
        fm->tooltip_off = str_pool_off(&strs, bf->tooltip);
        fm->category_off = str_pool_off(&strs, bf->category);
        fm->flags = bf->hints;
        fm->min_value = bf->min_value;
        fm->max_value = bf->max_value;
        fm->step = bf->step;
        fm->default_value = bf->default_value;
        fm->asset_type_filter = bf->asset_type_filter;
        if (bf->choice_count > 0u) {
            fm->first_enum_choice = choice_base;
            fm->enum_choice_count = bf->choice_count;
            for (c = 0u; c < bf->choice_count; ++c) {
                choices[choice_base + c].label_off =
                    str_pool_off(&strs, bf->choices[c].label);
                choices[choice_base + c].value = bf->choices[c].value;
            }
            choice_base += bf->choice_count;
        }
    }
    sd.layout_sig = sage_xxh64(field_descs,
                               (size_t)type->field_count * sizeof(*field_descs), 0u);

    schm_size = 8u + sizeof(sd) + (size_t)type->field_count * sizeof(*field_descs);
    meta_size = 16u + sizeof(sm) + (size_t)type->field_count * sizeof(*field_metas) +
                (size_t)choice_total * sizeof(*choices);
    total = 8u + (8u + schm_size) + 8u /* empty DATA */ +
            (8u + strs.size) + (8u + meta_size) + 16u /* CHKS */;

    schm = (uint8_t*)sage_alloc(allocator, schm_size);
    meta = (uint8_t*)sage_alloc(allocator, meta_size);
    out = (uint8_t*)sage_alloc(allocator, total);
    if (!schm || !meta || !out) goto done;

    put32(schm, 1u);
    put32(schm + 4, type->field_count);
    memcpy(schm + 8, &sd, sizeof(sd));
    memcpy(schm + 8 + sizeof(sd), field_descs,
           (size_t)type->field_count * sizeof(*field_descs));

    put32(meta, SAGE_SCHEMA_META_VERSION);
    put32(meta + 4, 1u);
    put32(meta + 8, type->field_count);
    put32(meta + 12, choice_total);
    memcpy(meta + 16, &sm, sizeof(sm));
    memcpy(meta + 16 + sizeof(sm), field_metas,
           (size_t)type->field_count * sizeof(*field_metas));
    if (choice_total > 0u)
        memcpy(meta + 16 + sizeof(sm) + (size_t)type->field_count * sizeof(*field_metas),
               choices, (size_t)choice_total * sizeof(*choices));

    off = 0u;
    memcpy(out + off, SAGE_BIN1_MAGIC, 8u); off += 8u;
    {
        SageSchemaIffChunk ch;
        uint64_t hash;
        memcpy(ch.tag, "SCHM", 4u); ch.byte_size = (uint32_t)schm_size;
        memcpy(out + off, &ch, sizeof(ch)); off += sizeof(ch);
        memcpy(out + off, schm, schm_size); off += schm_size;
        memcpy(ch.tag, "DATA", 4u); ch.byte_size = 0u;
        memcpy(out + off, &ch, sizeof(ch)); off += sizeof(ch);
        memcpy(ch.tag, "STRS", 4u); ch.byte_size = (uint32_t)strs.size;
        memcpy(out + off, &ch, sizeof(ch)); off += sizeof(ch);
        if (strs.size > 0u) { memcpy(out + off, strs.data, strs.size); off += strs.size; }
        memcpy(ch.tag, "META", 4u); ch.byte_size = (uint32_t)meta_size;
        memcpy(out + off, &ch, sizeof(ch)); off += sizeof(ch);
        memcpy(out + off, meta, meta_size); off += meta_size;
        hash = sage_xxh64(out, off, 0u);
        memcpy(ch.tag, "CHKS", 4u); ch.byte_size = 8u;
        memcpy(out + off, &ch, sizeof(ch)); off += sizeof(ch);
        put64(out + off, hash); off += 8u;
    }

    *out_bytes = out;
    *out_size = off;
    out = NULL;
    result = SAGE_OK;

done:
    sage_free(allocator, field_descs);
    sage_free(allocator, field_metas);
    sage_free(allocator, choices);
    sage_free(allocator, strs.data);
    sage_free(allocator, schm);
    sage_free(allocator, meta);
    sage_free(allocator, out);
    return result;
}
