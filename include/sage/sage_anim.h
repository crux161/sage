/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M7 Skeletal Animation, IK & Active Ragdoll (sage_anim, pure C99).
 *
 * Features:
 *   - glTF-compatible skeleton descriptors & 4-weight linear-blend skinning
 *   - SAGEANM1 channel-compressed clips (smallest-3 quantized 16-bit quats +
 *     16-bit range-quantized translations, split virtual metadata + physical
 *     keyframe chunks for SAGEPAK2 streaming)
 *   - 1D & 2D blend spaces, layered state machines with joint-masked overlays,
 *     and root-motion delta extraction
 *   - Analytical two-bone IK (foot placement on uneven terrain, hand reach)
 *     and clamped look-at constraints
 *   - Articulated ragdoll generation from skeleton descriptors + Active Ragdoll
 *     (Euphoria-analogue PD joint motors, glancing-impact stumble recovery,
 *     heavy-impact passive collapse, and smooth get-up pose blending)
 */
#ifndef SAGE_ANIM_H
#define SAGE_ANIM_H

#include <stddef.h>
#include <stdint.h>

#include "sage_ecs.h"
#include "sage_phys.h"
#include "sage_platform.h"
#include "sage_render3d.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_ANIM_MAX_JOINTS 64u
#define SAGE_ANIM_NO_PARENT (-1)
#define SAGE_ANIM_MAX_BLEND1D_ENTRIES 8u
#define SAGE_ANIM_MAX_BLEND2D_ENTRIES 16u
#define SAGE_ANIM_MAX_SM_STATES 8u

/* =========================================================================
 * Skeleton, Pose & Skinning
 * =========================================================================*/
typedef struct SageJointDesc {
    char name[24];
    int32_t parent_index;      /* SAGE_ANIM_NO_PARENT (-1) for root */
    float bind_pos[3];         /* Local bind translation (meters) */
    float bind_rot[4];         /* Local bind quaternion (xyzw) */
    float bind_scale[3];       /* Local bind scale */
    SageMat4 inverse_bind;     /* Precomputed inverse bind matrix */
    /* Ragdoll body & anatomical joint limit descriptors */
    float ragdoll_radius_m;    /* 0 -> joint does not spawn its own rigid body */
    float ragdoll_half_len_m;
    float ragdoll_mass_kg;
    float cone_limit_rad;
    float twist_limit_rad;
    int32_t is_hinge_joint;    /* 1 for knees / elbows */
} SageJointDesc;

typedef struct SageSkeleton {
    uint32_t joint_count;
    SageJointDesc joints[SAGE_ANIM_MAX_JOINTS];
    /* Standard humanoid landmark indices (-1 if unused) */
    int32_t pelvis_idx, spine_idx, chest_idx, head_idx;
    int32_t l_hip_idx, l_knee_idx, l_foot_idx;
    int32_t r_hip_idx, r_knee_idx, r_foot_idx;
    int32_t l_shoulder_idx, l_elbow_idx, l_hand_idx;
    int32_t r_shoulder_idx, r_elbow_idx, r_hand_idx;
} SageSkeleton;

typedef struct SageJointTransform {
    float pos[3];
    float rot[4]; /* xyzw */
    float scale[3];
} SageJointTransform;

typedef struct SagePose {
    uint32_t joint_count;
    SageJointTransform local[SAGE_ANIM_MAX_JOINTS];
} SagePose;

typedef struct SageSkinnedVertex {
    float position[3];
    float normal[3];
    float uv[2];
    uint16_t joints[4];
    float weights[4];
} SageSkinnedVertex;

/* Builds a 16-joint 1.80m humanoid skeleton with inverse bind matrices & ragdoll limits. */
void sage_anim_skeleton_build_humanoid(SageSkeleton* out_skel);
/* Recomputes inverse_bind matrices from bind_pos/bind_rot/bind_scale hierarchy. */
void sage_anim_skeleton_compute_inverse_binds(SageSkeleton* skel);

void sage_anim_pose_from_bind(const SageSkeleton* skel, SagePose* out_pose);
void sage_anim_pose_blend(const SagePose* a, const SagePose* b, float t, SagePose* out);
/* Blends only joints whose bit `(1ULL << i)` is set in `joint_mask`. */
void sage_anim_pose_blend_masked(const SagePose* base,
                                 const SagePose* overlay,
                                 float weight,
                                 uint64_t joint_mask,
                                 SagePose* out);

void sage_anim_compute_global_transforms(const SageSkeleton* skel,
                                         const SagePose* pose,
                                         SageJointTransform out_global[SAGE_ANIM_MAX_JOINTS]);
void sage_anim_compute_skin_matrices(const SageSkeleton* skel,
                                     const SagePose* pose,
                                     SageMat4 out_skin[SAGE_ANIM_MAX_JOINTS]);
/* Linear-blend skinning (4 weights/vertex) into render-ready SageMeshVertex array. */
void sage_anim_skin_vertices(const SageSkinnedVertex* src,
                             uint32_t vertex_count,
                             const SageMat4* skin_matrices,
                             uint32_t joint_count,
                             SageMeshVertex* dst);

/* =========================================================================
 * Channel-Compressed Clips (SAGEANM1: Virtual Metadata + Physical Tracks)
 * =========================================================================*/
typedef struct SageAnimChannelMeta {
    uint16_t joint_index;
    uint16_t flags; /* bit 0 = has_translation, bit 1 = has_rotation */
    float pos_min[3];
    float pos_max[3];
    uint32_t physical_offset; /* Byte offset into physical_bytes */
} SageAnimChannelMeta;

typedef struct SageAnimClipHeader {
    char magic[8]; /* "SAGEANM1" */
    float duration_s;
    float sample_rate_hz;
    uint32_t frame_count;
    uint32_t channel_count;
    uint32_t has_root_motion;
    uint32_t virtual_bytes_size;
    uint32_t physical_bytes_size;
} SageAnimClipHeader;

typedef struct SageAnimClip {
    SageAllocator allocator;
    SageAnimClipHeader header;
    uint8_t* virtual_bytes;  /* Small CPU header + SageAnimChannelMeta[] */
    uint8_t* physical_bytes; /* Streamable quantized keyframe tracks */
} SageAnimClip;

typedef struct SageRawAnimChannel {
    uint16_t joint_index;
    int32_t has_translation;
    int32_t has_rotation;
    const float* translations_xyz; /* 3 * frame_count floats (or NULL) */
    const float* rotations_xyzw;   /* 4 * frame_count floats (or NULL) */
} SageRawAnimChannel;

typedef struct SageRootMotionDelta {
    float delta_pos[3];
    float delta_yaw_rad;
} SageRootMotionDelta;

/* Compresses raw float channels into smallest-3 16-bit quat + 16-bit translation SAGEANM1. */
SageResult sage_anim_clip_compress(float sample_rate_hz,
                                   uint32_t frame_count,
                                   const SageRawAnimChannel* channels,
                                   uint32_t channel_count,
                                   int32_t has_root_motion,
                                   const SageAllocator* allocator,
                                   SageAnimClip* out_clip);
void sage_anim_clip_destroy(SageAnimClip* clip);

/* Samples a compressed SAGEANM1 clip into `io_pose` (starting from bind/previous pose). */
void sage_anim_clip_sample(const SageAnimClip* clip,
                           float time_seconds,
                           int32_t looping,
                           SagePose* io_pose);

/* Extracts root-motion delta between prev_time_s and curr_time_s (loop-wrap safe). */
void sage_anim_clip_root_motion(const SageAnimClip* clip,
                                float prev_time_s,
                                float curr_time_s,
                                int32_t looping,
                                SageRootMotionDelta* out_delta);

typedef enum SageProceduralClipKind {
    SAGE_CLIP_IDLE = 0,
    SAGE_CLIP_WALK = 1,
    SAGE_CLIP_RUN = 2,
    SAGE_CLIP_WAVE_UPPER = 3
} SageProceduralClipKind;

/* Generates a clean procedural humanoid clip compressed as SAGEANM1. */
SageResult sage_anim_generate_humanoid_clip(const SageSkeleton* skel,
                                            SageProceduralClipKind kind,
                                            const SageAllocator* allocator,
                                            SageAnimClip* out_clip);

/* =========================================================================
 * 1D / 2D Blend Spaces & Layered State Machine
 * =========================================================================*/
typedef struct SageBlendSpace1D {
    uint32_t count;
    const SageAnimClip* clips[SAGE_ANIM_MAX_BLEND1D_ENTRIES];
    float coords[SAGE_ANIM_MAX_BLEND1D_ENTRIES];
} SageBlendSpace1D;

void sage_anim_blend1d_add(SageBlendSpace1D* bs, const SageAnimClip* clip, float coord);
void sage_anim_blend1d_sample(const SageBlendSpace1D* bs,
                              const SageSkeleton* skel,
                              float param,
                              float normalized_phase,
                              SagePose* out_pose);

typedef struct SageBlendSpace2D {
    uint32_t count;
    const SageAnimClip* clips[SAGE_ANIM_MAX_BLEND2D_ENTRIES];
    float coords_x[SAGE_ANIM_MAX_BLEND2D_ENTRIES];
    float coords_y[SAGE_ANIM_MAX_BLEND2D_ENTRIES];
} SageBlendSpace2D;

void sage_anim_blend2d_add(SageBlendSpace2D* bs, const SageAnimClip* clip, float x, float y);
void sage_anim_blend2d_sample(const SageBlendSpace2D* bs,
                              const SageSkeleton* skel,
                              float x,
                              float y,
                              float normalized_phase,
                              SagePose* out_pose);

typedef struct SageAnimStateMachine {
    uint32_t state_count;
    const SageAnimClip* state_clips[SAGE_ANIM_MAX_SM_STATES];
    int32_t state_looping[SAGE_ANIM_MAX_SM_STATES];

    uint32_t current_state;
    uint32_t prev_state;
    float state_time;
    float prev_state_time;
    float blend_elapsed;
    float blend_duration;

    /* Optional masked upper-body overlay layer */
    const SageAnimClip* overlay_clip;
    float overlay_time;
    float overlay_weight;
    uint64_t overlay_mask;
} SageAnimStateMachine;

void sage_anim_sm_init(SageAnimStateMachine* sm);
uint32_t sage_anim_sm_add_state(SageAnimStateMachine* sm, const SageAnimClip* clip, int32_t looping);
void sage_anim_sm_transition(SageAnimStateMachine* sm, uint32_t target_state, float blend_seconds);
void sage_anim_sm_set_overlay(SageAnimStateMachine* sm,
                              const SageAnimClip* clip,
                              float weight,
                              uint64_t joint_mask);
void sage_anim_sm_update(SageAnimStateMachine* sm,
                         const SageSkeleton* skel,
                         float dt_seconds,
                         SagePose* out_pose,
                         SageRootMotionDelta* out_root_motion);

/* =========================================================================
 * Analytical Two-Bone IK (Foot Placement / Hand Reach) & Look-At
 * =========================================================================*/
void sage_anim_solve_two_bone_ik(const SageSkeleton* skel,
                                 SagePose* io_pose,
                                 const float root_world_pos[3],
                                 const float root_world_rot[4],
                                 int32_t upper_idx,
                                 int32_t mid_idx,
                                 int32_t end_idx,
                                 const float target_world[3],
                                 const float pole_world[3],
                                 float weight);

/* Raycasts both feet onto terrain & solves lower-body IK + pelvis offset. */
void sage_anim_solve_foot_ik(const SageSkeleton* skel,
                             SagePose* io_pose,
                             const float root_world_pos[3],
                             const float root_world_rot[4],
                             const SagePhysicsWorld* physics,
                             uint32_t layer_mask,
                             SageEntity ignore_entity,
                             float* out_pelvis_offset_y);

void sage_anim_solve_look_at(const SageSkeleton* skel,
                             SagePose* io_pose,
                             const float root_world_pos[3],
                             const float root_world_rot[4],
                             int32_t joint_idx,
                             const float target_world[3],
                             float max_angle_rad,
                             float weight);

/* =========================================================================
 * Articulated Ragdoll & Active Ragdoll (Euphoria Analogue: PD Motors,
 * Glancing Stumble, Heavy Knockdown, and Smooth Recovery Get-Up Blend)
 * =========================================================================*/
typedef enum SageRagdollMode {
    SAGE_RAGDOLL_MODE_ACTIVE = 0,  /* PD motors track animated pose */
    SAGE_RAGDOLL_MODE_STUMBLE = 1, /* Glancing hit: relaxed PD + protective stumble recovery */
    SAGE_RAGDOLL_MODE_LIMP = 2,    /* Heavy hit: passive ragdoll collapse under gravity */
    SAGE_RAGDOLL_MODE_GET_UP = 3   /* Settled: blending smoothly from fallen pose to standing */
} SageRagdollMode;

typedef struct SageRagdollConfig {
    float kp_torque;                 /* Proportional joint stiffness (N*m/rad), default 260 */
    float kd_damping;                /* Derivative angular damping (N*m*s/rad), default 26 */
    float max_torque_nm;             /* Per-joint torque clamp, default 180 */
    float pelvis_upright_kp;         /* Balance spring keeping pelvis upright in ACTIVE, default 420 */
    float stumble_impulse_threshold; /* Impulse N*s triggering STUMBLE, default 45 */
    float knockdown_impulse_threshold; /* Impulse N*s triggering LIMP, default 160 */
    float knockdown_tilt_rad;        /* Pelvis tilt triggering LIMP, default 0.95 rad */
    float stumble_duration_s;        /* Default 0.90 s */
    float settle_speed_mps;          /* Pelvis speed below which LIMP settles, default 0.45 */
    float settle_time_s;             /* Seconds settled before GET_UP, default 0.70 */
    float get_up_duration_s;         /* Blend time back to ACTIVE, default 1.00 */
    uint32_t collision_layer;        /* Default SAGE_PHYS_LAYER_CHARACTER */
    uint32_t collision_mask;         /* Default SAGE_PHYS_MASK_ALL */
} SageRagdollConfig;

typedef struct SageRagdollState {
    SageRagdollMode mode;
    float mode_timer_s;
    float get_up_alpha;         /* [0, 1] during GET_UP */
    float balance_error_m;      /* Horizontal CoM offset from support center */
    float torso_tilt_rad;       /* Angle of torso up-axis from +Y */
    float com_world_m[3];       /* Live physics Center of Mass */
    float last_impact_ns;
    uint32_t stumble_count;
    uint32_t knockdown_count;
    uint32_t recovery_count;
} SageRagdollState;

typedef struct SageRagdoll SageRagdoll;

SageRagdollConfig sage_ragdoll_config_default(void);
SageRagdoll* sage_ragdoll_create(const SageSkeleton* skel,
                                 SageWorld* world,
                                 SagePhysicsWorld* physics,
                                 const float root_world_pos[3],
                                 const SageRagdollConfig* config,
                                 const SageAllocator* allocator);
void sage_ragdoll_destroy(SageRagdoll* ragdoll, SageWorld* world, SagePhysicsWorld* physics);

/* Applies an external physical impact to `joint_index` (triggers STUMBLE or LIMP). */
SageResult sage_ragdoll_apply_impact(SageRagdoll* ragdoll,
                                     SagePhysicsWorld* physics,
                                     int32_t joint_index,
                                     const float impulse_ns[3],
                                     const float world_point_m[3]);

/* Forces a ragdoll mode transition (e.g. demo key or gameplay trigger). */
void sage_ragdoll_set_mode(SageRagdoll* ragdoll, SageRagdollMode mode);

/* Steps PD joint motors, balance detection, stumble/limp/get-up state machine. */
void sage_ragdoll_update(SageRagdoll* ragdoll,
                         SageWorld* world,
                         SagePhysicsWorld* physics,
                         const SagePose* target_pose,
                         const float root_world_pos[3],
                         const float root_world_rot[4],
                         float dt_seconds);

/* Extracts the live rendered pose (blending fallen ragdoll -> target during GET_UP). */
void sage_ragdoll_extract_pose(const SageRagdoll* ragdoll,
                               const SageWorld* world,
                               const SagePose* target_pose,
                               SagePose* out_pose,
                               float out_pelvis_pos[3]);

/* Returns the ECS entity of a ragdoll bone (or SAGE_NULL_ENTITY if non-physical). */
SageEntity sage_ragdoll_bone_entity(const SageRagdoll* ragdoll, int32_t joint_index);
const SageRagdollState* sage_ragdoll_state(const SageRagdoll* ragdoll);
const char* sage_ragdoll_mode_name(SageRagdollMode mode);

/* Renders articulated ragdoll bones & CoM indicator into sage_render3d debug draw. */
void sage_ragdoll_debug_draw(const SageRagdoll* ragdoll,
                             const SageWorld* world,
                             SageRender3D* r3d);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_ANIM_H */
