/* SPDX-License-Identifier: Apache-2.0 */
/*
 * C-compatible rigid-body physics boundary backed by Jolt (default) or Bullet.
 *
 * M6 expansion adds:
 *   - Collision layer/mask filtering
 *   - Compound, convex hull, static triangle-mesh, and heightfield shapes
 *   - Hinge, slider, cone-twist, and 6-DOF spring constraints (+ motors)
 *   - Filtered raycasts, sphere/capsule shape sweeps, and sphere/AABB overlaps
 *   - Point impulses/forces, torques, and live friction updates
 *   - Kinematic/dynamic character controller (slopes, steps, moving platforms)
 */
#ifndef SAGE_PHYS_H
#define SAGE_PHYS_H

#include <stddef.h>
#include "sage_ecs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Standard collision layer bits (game code may define up to 32 layers). */
#define SAGE_PHYS_LAYER_DEFAULT   (1u << 0)
#define SAGE_PHYS_LAYER_STATIC    (1u << 1)
#define SAGE_PHYS_LAYER_CHARACTER (1u << 2)
#define SAGE_PHYS_LAYER_VEHICLE   (1u << 3)
#define SAGE_PHYS_LAYER_DEBRIS    (1u << 4)
#define SAGE_PHYS_MASK_ALL        (0xFFFFFFFFu)

typedef struct SagePhysicsConfig {
    float gravity_mps2[3];
    uint32_t solver_iterations;
} SagePhysicsConfig;

typedef struct SagePhysicsWorld SagePhysicsWorld;
typedef uint64_t SagePhysicsConstraint;

typedef struct SageContactEvent {
    SageEntity entity_a;
    SageEntity entity_b;
    float point_a_m[3];
    float point_b_m[3];
    /* Contact normal pointing from B toward A. */
    float normal_world_on_b[3];
    float relative_speed_mps;
    float applied_impulse_ns;
    float separation_m;
    uint32_t material_tag_a;
    uint32_t material_tag_b;
} SageContactEvent;

typedef struct SageRayHit {
    SageEntity entity;
    float point_m[3];
    float normal[3];
    float fraction;
    uint32_t material_tag;
} SageRayHit;

typedef struct SageSweepHit {
    SageEntity entity;
    float point_m[3];
    float normal[3];
    float fraction;
    uint32_t material_tag;
} SageSweepHit;

typedef struct SageCompoundSubShape {
    SagePhysicsShape shape; /* BOX, SPHERE, or CAPSULE */
    float local_pos_m[3];
    float local_rot_xyzw[4]; /* (0,0,0,1) or all-zero -> identity */
    float dimensions_m[3];
} SageCompoundSubShape;

typedef enum SagePhysicsConstraintType {
    SAGE_CONSTRAINT_HINGE = 1,
    SAGE_CONSTRAINT_SLIDER = 2,
    SAGE_CONSTRAINT_CONE_TWIST = 3,
    SAGE_CONSTRAINT_SIX_DOF_SPRING = 4
} SagePhysicsConstraintType;

typedef struct SagePhysicsConstraintDesc {
    SagePhysicsConstraintType type;
    SageEntity entity_a;
    SageEntity entity_b; /* SAGE_NULL_ENTITY anchors body A to the static world */
    float anchor_world_m[3];
    float axis_world[3];   /* Hinge axis, slider axis, or twist axis (default +Y/+X) */
    float normal_world[3]; /* Optional perpendicular reference axis */
    float limit_min;       /* Hinge min rad or slider min m (min > max -> free) */
    float limit_max;       /* Hinge max rad or slider max m */
    float cone_half_angle_rad;  /* Cone-twist swing cone half-angle */
    float twist_half_angle_rad; /* Cone-twist twist half-angle */
    float linear_limit_min[3];  /* 6-DOF spring min translation per axis */
    float linear_limit_max[3];  /* 6-DOF spring max translation per axis */
    float spring_frequency_hz;  /* > 0 enables soft spring on slider / 6-DOF limits */
    float spring_damping;       /* Damping ratio in [0, 1] */
} SagePhysicsConstraintDesc;

/* Returns the compiled physics backend name ("jolt" or "bullet"). */
const char* sage_phys_backend_name(void);

SagePhysicsConfig sage_phys_config_default(void);
SagePhysicsWorld* sage_phys_world_create(const SagePhysicsConfig* config);

SageResult sage_phys_world_bind(SagePhysicsWorld* physics, SageWorld* world);
SageResult sage_phys_world_unbind(SagePhysicsWorld* physics);
SageResult sage_phys_world_destroy(SagePhysicsWorld* physics);

/* Primitive body registration (BOX / SPHERE / CAPSULE). */
SageResult sage_phys_body_add(SagePhysicsWorld* physics, SageEntity entity);
/* Compound body composed of multiple primitive sub-shapes. */
SageResult sage_phys_body_add_compound(SagePhysicsWorld* physics,
                                       SageEntity entity,
                                       const SageCompoundSubShape* sub_shapes,
                                       uint32_t sub_shape_count);
/* Dynamic or static convex hull from flat xyz floats (3 * point_count). */
SageResult sage_phys_body_add_convex_hull(SagePhysicsWorld* physics,
                                          SageEntity entity,
                                          const float* points_xyz,
                                          uint32_t point_count);
/* Static triangle-mesh collider (e.g. from glTF / SAGEMSH2). */
SageResult sage_phys_body_add_triangle_mesh(SagePhysicsWorld* physics,
                                            SageEntity entity,
                                            const float* positions_xyz,
                                            uint32_t vertex_count,
                                            const uint32_t* indices,
                                            uint32_t index_count);
/* Static heightfield collider (grid_size x grid_size row-major Y samples). */
SageResult sage_phys_body_add_heightfield(SagePhysicsWorld* physics,
                                          SageEntity entity,
                                          const float* heights_y,
                                          uint32_t grid_size,
                                          float cell_size_m,
                                          float height_scale);

/* =========================================================================
 * Pre-baked Binary Collider Blobs (SAGEPHY1 — zero-build runtime restore)
 * =========================================================================*/
#define SAGE_PHYS_BLOB_MAGIC   "SAGEPHY1"
#define SAGE_PHYS_BLOB_VERSION 1u

typedef enum SagePhysBlobKind {
    SAGE_PHYS_BLOB_JOLT_MESH        = 1u,
    SAGE_PHYS_BLOB_JOLT_CONVEX_HULL = 2u
} SagePhysBlobKind;

typedef struct SagePhysBlobHeader {
    char     magic[8];       /* "SAGEPHY1" */
    uint32_t version;        /* SAGE_PHYS_BLOB_VERSION (1) */
    uint32_t kind;           /* SagePhysBlobKind */
    uint32_t vertex_count;
    uint32_t triangle_count;
    float    aabb_min[3];
    float    aabb_max[3];
    uint32_t payload_bytes;
    uint32_t payload_crc32;
} SagePhysBlobHeader;

/* Offline/runtime pre-baking: builds Jolt BVH or convex hull and serializes
 * into a self-contained SAGEPHY1 blob. Free with sage_phys_blob_free(). */
SageResult sage_phys_bake_triangle_mesh(const float* positions_xyz,
                                        uint32_t vertex_count,
                                        const uint32_t* indices,
                                        uint32_t index_count,
                                        uint8_t** out_blob,
                                        size_t* out_size);
SageResult sage_phys_bake_convex_hull(const float* points_xyz,
                                      uint32_t point_count,
                                      uint8_t** out_blob,
                                      size_t* out_size);
void sage_phys_blob_free(void* blob);

/* Zero-build runtime restore from a SAGEPHY1 blob (e.g. mmap/SAGEPAK2). */
SageResult sage_phys_body_add_baked(SagePhysicsWorld* physics,
                                    SageEntity entity,
                                    const void* blob,
                                    size_t blob_size);

SageResult sage_phys_body_remove(SagePhysicsWorld* physics, SageEntity entity);

SageResult sage_phys_body_set_velocity(SagePhysicsWorld* physics,
                                       SageEntity entity,
                                       const float linear_velocity_mps[3],
                                       const float angular_velocity_rps[3]);
SageResult sage_phys_body_get_velocity(const SagePhysicsWorld* physics,
                                       SageEntity entity,
                                       float out_linear_velocity_mps[3],
                                       float out_angular_velocity_rps[3]);
SageResult sage_phys_body_apply_impulse(SagePhysicsWorld* physics,
                                        SageEntity entity,
                                        const float impulse_ns[3]);
SageResult sage_phys_body_apply_impulse_at_point(SagePhysicsWorld* physics,
                                                 SageEntity entity,
                                                 const float impulse_ns[3],
                                                 const float world_point_m[3]);
SageResult sage_phys_body_apply_force_at_point(SagePhysicsWorld* physics,
                                               SageEntity entity,
                                               const float force_n[3],
                                               const float world_point_m[3]);
SageResult sage_phys_body_apply_torque(SagePhysicsWorld* physics,
                                       SageEntity entity,
                                       const float torque_nm[3]);
SageResult sage_phys_body_set_friction(SagePhysicsWorld* physics,
                                       SageEntity entity,
                                       float friction);
SageResult sage_phys_last_error(const SagePhysicsWorld* physics);

/* Constraints (hinge, slider, cone-twist, 6-DOF spring). */
SageResult sage_phys_constraint_create(SagePhysicsWorld* physics,
                                       const SagePhysicsConstraintDesc* desc,
                                       SagePhysicsConstraint* out_constraint);
SageResult sage_phys_constraint_set_motor(SagePhysicsWorld* physics,
                                          SagePhysicsConstraint constraint,
                                          float target_velocity,
                                          float max_effort);
SageResult sage_phys_constraint_destroy(SagePhysicsWorld* physics,
                                        SagePhysicsConstraint constraint);

/* Drains buffered contact points generated by fixed updates. */
int32_t sage_phys_contacts_poll(SagePhysicsWorld* physics,
                                SageContactEvent* output,
                                int32_t capacity);

/* Closest hit along the segment, or SAGE_ERR_NOT_FOUND. */
SageResult sage_phys_raycast(const SagePhysicsWorld* physics,
                             const float from_m[3],
                             const float to_m[3],
                             SageRayHit* out_hit);

SageResult sage_phys_raycast_filtered(const SagePhysicsWorld* physics,
                                      const float from_m[3],
                                      const float to_m[3],
                                      uint32_t layer_mask,
                                      SageEntity ignore_entity,
                                      SageRayHit* out_hit);

/* Shape casts (sphere / capsule sweep). */
SageResult sage_phys_sweep_sphere(const SagePhysicsWorld* physics,
                                  float radius_m,
                                  const float from_m[3],
                                  const float to_m[3],
                                  uint32_t layer_mask,
                                  SageEntity ignore_entity,
                                  SageSweepHit* out_hit);

SageResult sage_phys_sweep_capsule(const SagePhysicsWorld* physics,
                                   float radius_m,
                                   float half_height_m,
                                   const float from_m[3],
                                   const float to_m[3],
                                   uint32_t layer_mask,
                                   SageEntity ignore_entity,
                                   SageSweepHit* out_hit);

/* Overlap queries returning number of overlapping entities written (<= max_entities). */
int32_t sage_phys_overlap_sphere(const SagePhysicsWorld* physics,
                                 const float center_m[3],
                                 float radius_m,
                                 uint32_t layer_mask,
                                 SageEntity ignore_entity,
                                 SageEntity* out_entities,
                                 int32_t max_entities);

int32_t sage_phys_overlap_aabb(const SagePhysicsWorld* physics,
                               const float min_m[3],
                               const float max_m[3],
                               uint32_t layer_mask,
                               SageEntity ignore_entity,
                               SageEntity* out_entities,
                               int32_t max_entities);

/* =========================================================================
 * Kinematic Character Controller (slopes, stair stepping, moving platforms)
 * =========================================================================*/
typedef struct SageCharacterConfig {
    float radius_m;          /* Default 0.35 m */
    float half_height_m;     /* Default 0.55 m (total height ~1.8 m) */
    float max_slope_radians; /* Default ~0.82 rad (~47 deg) */
    float step_height_m;     /* Max stair step-up height, default 0.38 m */
    float gravity_mps2;      /* Default -18.0 m/s^2 */
    float jump_speed_mps;    /* Default 6.8 m/s */
    uint32_t collision_mask; /* Default SAGE_PHYS_MASK_ALL */
    SageEntity ignore_entity;
} SageCharacterConfig;

typedef struct SageCharacterState {
    float position_m[3];
    float velocity_mps[3];
    float ground_normal[3];
    SageEntity ground_entity;
    uint32_t ground_material_tag;
    int32_t grounded;
    int32_t on_steep_slope;
} SageCharacterState;

typedef struct SageCharacterController SageCharacterController;

SageCharacterConfig sage_char_config_default(void);
SageCharacterController* sage_char_create(const SageCharacterConfig* config,
                                          const float initial_pos_m[3]);
void sage_char_destroy(SageCharacterController* cc);
void sage_char_set_position(SageCharacterController* cc, const float pos_m[3]);
/* Steps character with desired horizontal XZ velocity (m/s) and jump trigger. */
void sage_char_update(SageCharacterController* cc,
                      const SagePhysicsWorld* physics,
                      const float wish_vel_xz_mps[2],
                      int32_t jump_requested,
                      float dt_seconds);
const SageCharacterState* sage_char_state(const SageCharacterController* cc);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PHYS_H */
