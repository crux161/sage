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
#define SAGE_PHYS_BLOB_MAGIC      "SAGEPHY1"
#define SAGE_PHYS_BLOB_VERSION    1u
#define SAGE_PHYS_BLOB_VERSION_V2 2u

typedef enum SagePhysBlobKind {
    SAGE_PHYS_BLOB_JOLT_MESH           = 1u,
    SAGE_PHYS_BLOB_JOLT_CONVEX_HULL    = 2u,
    SAGE_PHYS_BLOB_JOLT_COMPOUND_HULLS = 3u, /* M19 Tier B: exact-source compound hulls + Mirtich inertia */
    SAGE_PHYS_BLOB_SDF_MESH            = 4u  /* M19 Tier C1: shared SAGESDF1 + render vert/edge */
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

/* Zero-build runtime restore from a SAGEPHY1 (v1 or v2) blob (e.g. mmap/SAGEPAK2). */
SageResult sage_phys_body_add_baked(SagePhysicsWorld* physics,
                                    SageEntity entity,
                                    const void* blob,
                                    size_t blob_size);

/* =========================================================================
 * M19 Unified Render-Mesh Collision (Exact Inertia, Per-Tri Materials,
 * Tier B Compound Hulls, Tier C1 Shared SDF, Tier C2 Direct Linear Tri-BVH)
 * =========================================================================*/
typedef struct SagePhysMeshMassProperties {
    float signed_volume_m3;
    float mass_kg;
    float center_of_mass_m[3];
    float inertia_tensor_kg_m2[9];    /* 3x3 symmetric row-major about COM */
    float principal_inertia[3];       /* Eigenvalues (Ix, Iy, Iz) */
    float principal_axes_rot_xyzw[4]; /* Unit quaternion rotating principal -> local space */
    int32_t is_watertight;            /* 1 = valid positive closed-mesh volume */
    int32_t used_fallback_box;        /* 1 = fell back to AABB inertia */
} SagePhysMeshMassProperties;

typedef struct SagePhysTriangleMaterial {
    float friction;              /* Coulomb friction coefficient */
    float restitution;           /* Bounciness [0, 1] */
    float wetness;               /* Weather wetness [0, 1] -> reduces effective friction */
    uint32_t audio_material_tag; /* Emitted on SageContactEvent / SageRayHit */
    uint32_t material_id;        /* Original SAGEMSH2 / SAGEMTL1 material slot */
} SagePhysTriangleMaterial;

typedef struct SagePhysDecompConfig {
    uint32_t max_hulls;                 /* Default 16 (range 1..64) */
    float max_concavity;                /* Default 0.025f */
    uint32_t max_verts_per_hull;        /* Default 32 (range 8..64) */
    uint32_t voxel_resolution;          /* Default 28 (range 12..64) */
    int32_t shrink_wrap_to_render_mesh; /* Default 1 */
    int32_t use_meshlet_seeding;        /* Default 1 */
} SagePhysDecompConfig;

typedef struct SagePhysConvexHullData {
    float* vertices_xyz;    /* 3 * vertex_count floats */
    uint32_t vertex_count;
    uint32_t* indices;      /* 3 * triangle_count indices */
    uint32_t triangle_count;
    float volume_m3;
    float aabb_min[3];
    float aabb_max[3];
} SagePhysConvexHullData;

typedef struct SagePhysConvexDecompResult {
    SagePhysConvexHullData* hulls;
    uint32_t hull_count;
    float total_hull_volume_m3;
    float source_volume_m3;
    float max_concavity_error_m;
    double compute_time_ms;
} SagePhysConvexDecompResult;

typedef struct SagePhysMeshSdf {
    uint32_t dim_x;
    uint32_t dim_y;
    uint32_t dim_z;
    float aabb_min[3];
    float aabb_max[3];
    float voxel_size_m;
    float* distances;     /* dim_x * dim_y * dim_z signed distances in meters */
    size_t memory_bytes;
} SagePhysMeshSdf;

typedef enum SagePhysMeshCollisionPolicy {
    SAGE_PHYS_COLLIDER_STATIC_EXACT    = 0,
    SAGE_PHYS_COLLIDER_CONVEX_HULL     = 1,
    SAGE_PHYS_COLLIDER_DYNAMIC_HULLS   = 2, /* Tier B: Exact-source compound hulls */
    SAGE_PHYS_COLLIDER_DYNAMIC_SDF     = 3, /* Tier C1: Shared SAGESDF1 + render vert/edge */
    SAGE_PHYS_COLLIDER_DYNAMIC_TRI_BVH = 4  /* Tier C2: Direct linear BVH tri-vs-tri */
} SagePhysMeshCollisionPolicy;

typedef struct SagePhysMeshColliderDesc {
    SagePhysMeshCollisionPolicy policy;
    float density_kg_m3;               /* Default 1000.0f */
    SagePhysDecompConfig decomp;       /* Used by DYNAMIC_HULLS */
    uint32_t sdf_resolution;           /* Default 28 (range 16..64), used by DYNAMIC_SDF */
    uint32_t tri_material_id_count;    /* Optional per-triangle material indices */
    const uint16_t* tri_material_ids;  /* Length == index_count / 3 */
    const SagePhysTriangleMaterial* materials;
    uint32_t material_count;
} SagePhysMeshColliderDesc;

typedef struct SagePhysMeshArchetype SagePhysMeshArchetype;

typedef struct SagePhysWorldStats {
    uint32_t total_bodies;
    uint32_t dynamic_bodies;
    uint32_t sleeping_bodies;
    uint32_t active_bodies;
    uint64_t estimated_shape_bytes;
} SagePhysWorldStats;

/* M19.1: Exact Mirtich (1996) divergence-theorem closed-mesh mass & inertia. */
SageResult sage_phys_compute_mesh_mass_properties(const float* positions_xyz,
                                                  uint32_t vertex_count,
                                                  const uint32_t* indices,
                                                  uint32_t index_count,
                                                  float density_kg_m3,
                                                  SagePhysMeshMassProperties* out_props);

/* M19.1: Static triangle-mesh collider with per-triangle materials (friction/restitution/wetness/audio tag). */
SageResult sage_phys_body_add_triangle_mesh_ex(SagePhysicsWorld* physics,
                                               SageEntity entity,
                                               const float* positions_xyz,
                                               uint32_t vertex_count,
                                               const uint32_t* indices,
                                               uint32_t index_count,
                                               const uint16_t* tri_material_ids,
                                               const SagePhysTriangleMaterial* materials,
                                               uint32_t material_count);

/* M19.2: Clean-room volumetric hierarchical convex decomposition (Tier B). */
SagePhysDecompConfig sage_phys_decomp_config_default(void);
SageResult sage_phys_decompose_mesh(const float* positions_xyz,
                                    uint32_t vertex_count,
                                    const uint32_t* indices,
                                    uint32_t index_count,
                                    const SagePhysDecompConfig* config,
                                    SagePhysConvexDecompResult* out_result);
void sage_phys_decomp_free(SagePhysConvexDecompResult* result);

/* M19.2: Bake exact-source dynamic compound hulls + Mirtich inertia into SAGEPHY1 v2 blob. */
SageResult sage_phys_bake_compound_hulls(const float* positions_xyz,
                                         uint32_t vertex_count,
                                         const uint32_t* indices,
                                         uint32_t index_count,
                                         const SagePhysDecompConfig* config,
                                         float density_kg_m3,
                                         uint8_t** out_blob,
                                         size_t* out_size);

/* M19.3: Build local exact SAGESDF1 signed-distance grid from render mesh. */
SageResult sage_phys_build_mesh_sdf(const float* positions_xyz,
                                    uint32_t vertex_count,
                                    const uint32_t* indices,
                                    uint32_t index_count,
                                    uint32_t resolution,
                                    SagePhysMeshSdf* out_sdf);
void sage_phys_mesh_sdf_free(SagePhysMeshSdf* sdf);
float sage_phys_mesh_sdf_sample(const SagePhysMeshSdf* sdf,
                                const float local_pos[3],
                                float out_grad[3]);

/* M19: Concave fit error (mm) of a single hull or compound hull set vs render mesh surface. */
float sage_phys_measure_concave_fit_error_mm(const float* positions_xyz,
                                             uint32_t vertex_count,
                                             const uint32_t* indices,
                                             uint32_t index_count,
                                             const SagePhysConvexHullData* hulls,
                                             uint32_t hull_count);

/* M19: Unified single-source render-mesh collider archetype (shared across pile instances!). */
SagePhysMeshColliderDesc sage_phys_mesh_collider_desc_default(SagePhysMeshCollisionPolicy policy);
SagePhysMeshArchetype* sage_phys_archetype_create_render_mesh(const float* positions_xyz,
                                                              uint32_t vertex_count,
                                                              const uint32_t* indices,
                                                              uint32_t index_count,
                                                              const SagePhysMeshColliderDesc* desc);
SagePhysMeshArchetype* sage_phys_archetype_create_baked(const void* blob, size_t blob_size);
void sage_phys_archetype_destroy(SagePhysMeshArchetype* archetype);
size_t sage_phys_archetype_memory_bytes(const SagePhysMeshArchetype* archetype);
SageResult sage_phys_archetype_mass_properties(const SagePhysMeshArchetype* archetype,
                                               SagePhysMeshMassProperties* out_props);

/* Attaches a shared archetype OR one-off render mesh directly to an ECS entity. */
SageResult sage_phys_body_add_archetype(SagePhysicsWorld* physics,
                                        SageEntity entity,
                                        const SagePhysMeshArchetype* archetype);
SageResult sage_phys_body_add_render_mesh(SagePhysicsWorld* physics,
                                          SageEntity entity,
                                          const float* positions_xyz,
                                          uint32_t vertex_count,
                                          const uint32_t* indices,
                                          uint32_t index_count,
                                          const SagePhysMeshColliderDesc* desc);

/* M19: Sleeping state, memory/body stats, and deterministic 64-bit pose hash for replay checks. */
int32_t sage_phys_body_is_sleeping(const SagePhysicsWorld* physics, SageEntity entity);
SageResult sage_phys_world_get_stats(const SagePhysicsWorld* physics, SagePhysWorldStats* out_stats);
uint64_t sage_phys_world_pose_hash64(const SagePhysicsWorld* physics);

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

/* =========================================================================
 * M37: live body-state control for scripted gameplay (reset, damping, state)
 *
 * These operations act on the real backend body. They are safe to call from
 * an owner-thread SAGE_PHASE_FIXED_UPDATE system (for example the Waka fixed
 * step) as long as the physics solver itself is not mid-update; only a call
 * made while the physics fixed system is executing returns SAGE_ERR_BUSY.
 * =========================================================================*/
typedef struct SagePhysBodyState {
    float position_m[3];
    float rotation_xyzw[4];      /* x,y,z,w; normalized before it is written */
    float linear_velocity_mps[3];
    float angular_velocity_rps[3];
} SagePhysBodyState;

/* Reads the live backend pose and both velocities of a registered body.
 * Static/kinematic bodies report zero velocities. */
SageResult sage_phys_body_get_state(const SagePhysicsWorld* physics,
                                    SageEntity entity,
                                    SagePhysBodyState* out_state);

/*
 * Staged, validated reset of a live dynamic body (teleport + velocity set):
 *   1. Validates physics/entity/body/state (finite values, non-degenerate
 *      quaternion, live ECS transform) BEFORE any mutation.
 *   2. Captures the prior pose and velocities into *out_previous when given.
 *   3. Writes the real backend pose and both velocities, then activates/wakes
 *      the body (documented wake policy: a reset body is always awake).
 *   4. Synchronizes the ECS transform immediately; outside a fixed phase the
 *      render-interpolation shadow snaps as well (teleport semantics), and
 *      inside a fixed phase the transform is written without a simulation
 *      step between pose and velocities.
 *   5. Discards buffered, not-yet-polled contact events that involve this
 *      entity, so stale contacts cannot undo or re-trigger the reset.
 * On any failure the previous body and ECS state remain untouched.
 * Returns SAGE_ERR_ARGUMENT for invalid state or a non-dynamic body,
 * SAGE_ERR_INVALID_ENTITY for stale handles, SAGE_ERR_NOT_FOUND when the
 * entity has no live body, and SAGE_ERR_BUSY while the solver is executing. */
SageResult sage_phys_body_reset(SagePhysicsWorld* physics,
                                SageEntity entity,
                                const SagePhysBodyState* state,
                                SagePhysBodyState* out_previous);

/* Per-body damping coefficients applied by the solver each step
 * (dv/dt = -c*v). Creation currently leaves both at zero; this setter is the
 * gameplay control for rolling/settling behavior. Valid range [0, 10]. */
SageResult sage_phys_body_set_damping(SagePhysicsWorld* physics,
                                      SageEntity entity,
                                      float linear_damping,
                                      float angular_damping);
SageResult sage_phys_body_get_damping(const SagePhysicsWorld* physics,
                                      SageEntity entity,
                                      float* out_linear_damping,
                                      float* out_angular_damping);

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

/* =========================================================================
 * S5 deterministic tick snapshots (play-in-editor rollback / replay).
 * Runtime-only opaque blobs (same build & backend); NOT a disk format.
 * Restore requires the identical live body set (same entities, same creation
 * order); pair with sage_ecs_world_restore() for full simulation rollback.
 * =========================================================================*/
struct SageAllocator;

/*
 * Captures dynamic body transforms, linear/angular velocities, sleep states,
 * friction/restitution and constraint state (Jolt: full PhysicsSystem state
 * incl. contact cache; Bullet3: per-body state + constraint enable flags).
 * Caller frees *out_bytes with sage_free(allocator, ...).
 */
SageResult sage_phys_snapshot(const SagePhysicsWorld* physics,
                              const struct SageAllocator* allocator,
                              uint8_t** out_bytes, size_t* out_size);
SageResult sage_phys_restore(SagePhysicsWorld* physics,
                             const uint8_t* bytes, size_t size);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PHYS_H */
