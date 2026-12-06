/*
 * SAGE M7 Skeletal Animation, IK & Active Ragdoll Test Suite (pure C99).
 *
 * Verifies:
 *   1. Humanoid 16-joint skeleton inverse binds & 4-bone linear-blend skinning
 *   2. SAGEANM1 compression (smallest-3 16-bit quats + 16-bit pos, virtual/physical
 *      split, round-trip accuracy, and loop-wrapping root-motion extraction)
 *   3. 1D & 2D blend spaces and layered state machine (cross-fade + joint-masked overlay)
 *   4. Analytical two-bone IK, uneven-terrain raycast foot IK, and clamped look-at
 *   5. Active Ragdoll lifecycle on live sage_phys (Jolt / Bullet3):
 *      ACTIVE upright balance -> glancing impact STUMBLE + recovery -> heavy
 *      impact LIMP collapse -> settle -> GET_UP blend back to ACTIVE
 */
#include "sage/sage_anim.h"
#include "sage/sage_ecs.h"
#include "sage/sage_phys.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "sage_anim_test FAILED (%s:%d): %s\n",            \
                    __FILE__, __LINE__, msg);                                 \
            return 1;                                                         \
        }                                                                     \
    } while (0)

static float vec3_dist(const float a[3], const float b[3]) {
    float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

static float quat_angle_diff(const float a[4], const float b[4]) {
    float d = fabsf(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]);
    if (d > 1.0f) d = 1.0f;
    return 2.0f * acosf(d);
}

static void quat_from_axis(float ax, float ay, float az, float angle, float out[4]) {
    float h = 0.5f * angle;
    float s = sinf(h);
    out[0] = ax * s;
    out[1] = ay * s;
    out[2] = az * s;
    out[3] = cosf(h);
}

static int test_skeleton_and_skinning(void) {
    SageSkeleton skel;
    sage_anim_skeleton_build_humanoid(&skel);
    CHECK(skel.joint_count == 16u, "humanoid skeleton has 16 joints");
    CHECK(skel.pelvis_idx == 0 && skel.head_idx > 0 && skel.l_foot_idx > 0 && skel.r_foot_idx > 0,
          "humanoid landmarks populated");

    /* Bind pose must yield identity skinning matrices and preserve vertex positions. */
    SagePose bind_pose;
    sage_anim_pose_from_bind(&skel, &bind_pose);
    SageMat4 skin[SAGE_ANIM_MAX_JOINTS];
    sage_anim_compute_skin_matrices(&skel, &bind_pose, skin);

    SageJointTransform globals[SAGE_ANIM_MAX_JOINTS];
    sage_anim_compute_global_transforms(&skel, &bind_pose, globals);

    SageSkinnedVertex src[2];
    memset(src, 0, sizeof(src));
    /* Vertex 0 right on the right hand joint */
    memcpy(src[0].position, globals[skel.r_hand_idx].pos, sizeof(float) * 3u);
    src[0].normal[2] = 1.0f;
    src[0].joints[0] = (uint16_t)skel.r_hand_idx;
    src[0].weights[0] = 1.0f;
    /* Vertex 1 blended 50/50 between chest and head */
    for (int k = 0; k < 3; ++k) {
        src[1].position[k] = 0.5f * (globals[skel.chest_idx].pos[k] + globals[skel.head_idx].pos[k]);
    }
    src[1].normal[1] = 1.0f;
    src[1].joints[0] = (uint16_t)skel.chest_idx;
    src[1].joints[1] = (uint16_t)skel.head_idx;
    src[1].weights[0] = 0.5f;
    src[1].weights[1] = 0.5f;

    SageMeshVertex dst[2];
    sage_anim_skin_vertices(src, 2u, skin, skel.joint_count, dst);
    CHECK(vec3_dist(dst[0].position, src[0].position) < 1e-4f, "bind pose skinning preserves hand vertex");
    CHECK(vec3_dist(dst[1].position, src[1].position) < 1e-4f, "bind pose skinning preserves blended vertex");

    /* Rotate right shoulder 90 deg forward: hand vertex must move significantly forward/up. */
    SagePose posed = bind_pose;
    quat_from_axis(1.0f, 0.0f, 0.0f, -1.5707963f, posed.local[skel.r_shoulder_idx].rot);
    sage_anim_compute_skin_matrices(&skel, &posed, skin);
    sage_anim_skin_vertices(src, 2u, skin, skel.joint_count, dst);
    CHECK(vec3_dist(dst[0].position, src[0].position) > 0.40f, "posed shoulder moves skinned hand vertex");
    return 0;
}

static int test_sageanm1_compression_and_root_motion(void) {
    SageSkeleton skel;
    sage_anim_skeleton_build_humanoid(&skel);

    /* Raw synthetic clip with known translation + rotation curves for round-trip check. */
    const uint32_t frames = 31u;
    float pos[31 * 3];
    float rot[31 * 4];
    for (uint32_t f = 0u; f < frames; ++f) {
        float t = (float)f / (float)(frames - 1u);
        pos[f * 3 + 0] = 0.15f * sinf(t * 6.2831853f);
        pos[f * 3 + 1] = 0.95f + 0.04f * cosf(t * 12.56637f);
        pos[f * 3 + 2] = 2.0f * t;
        quat_from_axis(0.3f, 0.9f, -0.3f, t * 2.2f, &rot[f * 4]);
        /* normalize axis quat */
        float qlen = sqrtf(rot[f * 4 + 0] * rot[f * 4 + 0] + rot[f * 4 + 1] * rot[f * 4 + 1] +
                           rot[f * 4 + 2] * rot[f * 4 + 2] + rot[f * 4 + 3] * rot[f * 4 + 3]);
        for (int k = 0; k < 4; ++k) rot[f * 4 + k] /= qlen;
    }

    SageRawAnimChannel ch[2];
    memset(ch, 0, sizeof(ch));
    ch[0].joint_index = 0u;
    ch[0].has_translation = 1;
    ch[0].has_rotation = 1;
    ch[0].translations_xyz = pos;
    ch[0].rotations_xyzw = rot;
    ch[1].joint_index = 1u;
    ch[1].has_translation = 1;
    ch[1].has_rotation = 1;
    ch[1].translations_xyz = pos;
    ch[1].rotations_xyzw = rot;

    SageAnimClip clip;
    memset(&clip, 0, sizeof(clip));
    CHECK(sage_anim_clip_compress(30.0f, frames, ch, 2u, 1, NULL, &clip) == SAGE_OK,
          "compress SAGEANM1 clip");
    CHECK(memcmp(clip.header.magic, "SAGEANM1", 8u) == 0, "SAGEANM1 magic");
    CHECK(clip.header.virtual_bytes_size > 0u && clip.header.physical_bytes_size > 0u,
          "virtual/physical split populated");

    uint32_t raw_bytes = 2u * frames * (3u + 4u) * 4u;
    CHECK(clip.header.physical_bytes_size < raw_bytes,
          "physical compressed payload smaller than raw float tracks");

    float max_pos_err = 0.0f;
    float max_rot_err = 0.0f;
    for (uint32_t f = 0u; f < frames; ++f) {
        SagePose p;
        sage_anim_pose_from_bind(&skel, &p);
        float ts = (float)f / 30.0f;
        sage_anim_clip_sample(&clip, ts, 0, &p);
        /* Root XZ is zeroed when has_root_motion=1; verify Y + non-root channel 1 full XYZ & quat */
        CHECK(fabsf(p.local[0].pos[0]) < 1e-5f && fabsf(p.local[0].pos[2]) < 1e-5f,
              "root motion strips root XZ in sampled pose");
        float pe = vec3_dist(p.local[1].pos, &pos[f * 3]);
        float re = quat_angle_diff(p.local[1].rot, &rot[f * 4]);
        if (pe > max_pos_err) max_pos_err = pe;
        if (re > max_rot_err) max_rot_err = re;
    }
    CHECK(max_pos_err < 0.002f, "16-bit range-quantized translation accuracy < 2mm");
    CHECK(max_rot_err < 0.003f, "smallest-3 16-bit quaternion accuracy < 0.003 rad");

    /* Root motion across normal step and across loop wrap boundary. */
    SageRootMotionDelta rm_mid, rm_wrap;
    sage_anim_clip_root_motion(&clip, 0.20f, 0.40f, 1, &rm_mid);
    CHECK(fabsf(rm_mid.delta_pos[2] - 0.40f) < 0.03f, "root motion forward delta accurate");
    sage_anim_clip_root_motion(&clip, 0.90f, 1.10f, 1, &rm_wrap);
    CHECK(fabsf(rm_wrap.delta_pos[2] - 0.40f) < 0.05f, "root motion loop wrap delta accurate");

    sage_anim_clip_destroy(&clip);
    return 0;
}

static int test_blend_spaces_and_state_machine(void) {
    SageSkeleton skel;
    sage_anim_skeleton_build_humanoid(&skel);

    SageAnimClip idle, walk, run, wave;
    CHECK(sage_anim_generate_humanoid_clip(&skel, SAGE_CLIP_IDLE, NULL, &idle) == SAGE_OK, "gen idle");
    CHECK(sage_anim_generate_humanoid_clip(&skel, SAGE_CLIP_WALK, NULL, &walk) == SAGE_OK, "gen walk");
    CHECK(sage_anim_generate_humanoid_clip(&skel, SAGE_CLIP_RUN, NULL, &run) == SAGE_OK, "gen run");
    CHECK(sage_anim_generate_humanoid_clip(&skel, SAGE_CLIP_WAVE_UPPER, NULL, &wave) == SAGE_OK, "gen wave");

    /* 1D Blend Space */
    SageBlendSpace1D bs1;
    memset(&bs1, 0, sizeof(bs1));
    sage_anim_blend1d_add(&bs1, &idle, 0.0f);
    sage_anim_blend1d_add(&bs1, &walk, 1.5f);
    sage_anim_blend1d_add(&bs1, &run, 4.5f);
    SagePose p_idle, p_mid, p_run;
    sage_anim_blend1d_sample(&bs1, &skel, 0.0f, 0.25f, &p_idle);
    sage_anim_blend1d_sample(&bs1, &skel, 3.0f, 0.25f, &p_mid);
    sage_anim_blend1d_sample(&bs1, &skel, 4.5f, 0.25f, &p_run);
    float d_ir = quat_angle_diff(p_idle.local[skel.l_hip_idx].rot, p_run.local[skel.l_hip_idx].rot);
    float d_im = quat_angle_diff(p_idle.local[skel.l_hip_idx].rot, p_mid.local[skel.l_hip_idx].rot);
    CHECK(d_ir > 0.35f && d_im > 0.15f && d_im < d_ir, "1D blend space smoothly interpolates stride");

    /* 2D Blend Space */
    SageBlendSpace2D bs2;
    memset(&bs2, 0, sizeof(bs2));
    sage_anim_blend2d_add(&bs2, &idle, 0.0f, 0.0f);
    sage_anim_blend2d_add(&bs2, &walk, 0.0f, 1.0f);
    sage_anim_blend2d_add(&bs2, &run, 1.0f, 1.0f);
    SagePose p2;
    sage_anim_blend2d_sample(&bs2, &skel, 0.5f, 0.8f, 0.25f, &p2);
    CHECK(quat_angle_diff(p_idle.local[skel.l_hip_idx].rot, p2.local[skel.l_hip_idx].rot) > 0.15f,
          "2D blend space produces blended locomotion pose");

    /* Layered state machine: cross-fade + upper-body masked wave preserving walk legs */
    SageAnimStateMachine sm;
    sage_anim_sm_init(&sm);
    uint32_t s_idle = sage_anim_sm_add_state(&sm, &idle, 1);
    uint32_t s_walk = sage_anim_sm_add_state(&sm, &walk, 1);
    CHECK(s_idle == 0u && s_walk == 1u, "state machine states added");

    sage_anim_sm_transition(&sm, s_walk, 0.25f);
    SagePose p_walk_only;
    SageRootMotionDelta rm;
    for (int i = 0; i < 20; ++i) {
        sage_anim_sm_update(&sm, &skel, 1.0f / 60.0f, &p_walk_only, &rm);
    }
    CHECK(rm.delta_pos[2] < -0.005f, "state machine extracts forward (-Z) walk root motion");

    /* Apply upper-body right-arm mask for wave overlay */
    uint64_t upper_mask = (1ULL << skel.r_shoulder_idx) |
                          (1ULL << skel.r_elbow_idx) |
                          (1ULL << skel.r_hand_idx);
    SageAnimStateMachine sm_wave = sm;
    sage_anim_sm_set_overlay(&sm_wave, &wave, 1.0f, upper_mask);
    SagePose p_no_wave, p_with_wave;
    sage_anim_sm_update(&sm, &skel, 1.0f / 60.0f, &p_no_wave, NULL);
    sage_anim_sm_update(&sm_wave, &skel, 1.0f / 60.0f, &p_with_wave, NULL);

    CHECK(quat_angle_diff(p_no_wave.local[skel.l_hip_idx].rot,
                          p_with_wave.local[skel.l_hip_idx].rot) < 1e-4f,
          "masked overlay leaves lower body untouched");
    CHECK(quat_angle_diff(p_no_wave.local[skel.r_shoulder_idx].rot,
                          p_with_wave.local[skel.r_shoulder_idx].rot) > 0.8f,
          "masked overlay drives upper-body wave arm");

    sage_anim_clip_destroy(&idle);
    sage_anim_clip_destroy(&walk);
    sage_anim_clip_destroy(&run);
    sage_anim_clip_destroy(&wave);
    return 0;
}

static int test_ik_foot_placement_and_look_at(void) {
    SageSkeleton skel;
    sage_anim_skeleton_build_humanoid(&skel);
    SagePose pose;
    sage_anim_pose_from_bind(&skel, &pose);

    float root_pos[3] = {0.0f, 0.0f, 0.0f};
    float root_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    /* 1. Analytical two-bone hand reach IK */
    float target_hand[3] = {0.32f, 1.45f, 0.42f};
    float pole_elbow[3] = {0.55f, 1.10f, -0.30f};
    sage_anim_solve_two_bone_ik(&skel, &pose, root_pos, root_rot,
                                skel.r_shoulder_idx, skel.r_elbow_idx, skel.r_hand_idx,
                                target_hand, pole_elbow, 1.0f);
    SageJointTransform g[SAGE_ANIM_MAX_JOINTS];
    sage_anim_compute_global_transforms(&skel, &pose, g);
    CHECK(vec3_dist(g[skel.r_hand_idx].pos, target_hand) < 0.025f,
          "two-bone IK reaches hand target within 2.5cm");

    /* 2. Uneven-terrain raycast foot IK: flat floor at Y=0, step under right foot at Y=+0.22m */
    SageWorldConfig wcfg = sage_ecs_config_default();
    SageWorld* world = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    CHECK(world && phys && sage_phys_world_bind(phys, world) == SAGE_OK, "create physics for foot IK");

    /* Ground plane box: top surface at Y = 0.0 */
    SageEntity floor_e = sage_ecs_entity_create(world);
    SageTransform ftf; sage_transform_identity(&ftf);
    ftf.position_m[1] = -0.5f;
    SagePhysicsBody fpb; memset(&fpb, 0, sizeof(fpb));
    fpb.shape = SAGE_PHYSICS_SHAPE_BOX;
    fpb.flags = SAGE_PHYSICS_BODY_STATIC;
    fpb.collision_layer = SAGE_PHYS_LAYER_STATIC;
    fpb.collision_mask = SAGE_PHYS_MASK_ALL;
    fpb.dimensions_m[0] = 20.0f; fpb.dimensions_m[1] = 0.5f; fpb.dimensions_m[2] = 20.0f;
    sage_ecs_transform_set(world, floor_e, &ftf);
    sage_ecs_physics_body_set(world, floor_e, &fpb);
    CHECK(sage_phys_body_add(phys, floor_e) == SAGE_OK, "add floor");

    /* Step under right foot (+X side): top surface at Y = +0.22m */
    SageEntity step_e = sage_ecs_entity_create(world);
    SageTransform stf; sage_transform_identity(&stf);
    stf.position_m[0] = 0.25f; stf.position_m[1] = 0.11f; stf.position_m[2] = 0.0f;
    SagePhysicsBody spb; memset(&spb, 0, sizeof(spb));
    spb.shape = SAGE_PHYSICS_SHAPE_BOX;
    spb.flags = SAGE_PHYSICS_BODY_STATIC;
    spb.collision_layer = SAGE_PHYS_LAYER_STATIC;
    spb.collision_mask = SAGE_PHYS_MASK_ALL;
    spb.dimensions_m[0] = 0.22f; spb.dimensions_m[1] = 0.11f; spb.dimensions_m[2] = 1.0f;
    sage_ecs_transform_set(world, step_e, &stf);
    sage_ecs_physics_body_set(world, step_e, &spb);
    CHECK(sage_phys_body_add(phys, step_e) == SAGE_OK, "add right-foot step");

    sage_anim_pose_from_bind(&skel, &pose);
    float pelvis_off = 0.0f;
    sage_anim_solve_foot_ik(&skel, &pose, root_pos, root_rot, phys,
                            SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY, &pelvis_off);
    sage_anim_compute_global_transforms(&skel, &pose, g);
    CHECK(g[skel.r_foot_idx].pos[1] > g[skel.l_foot_idx].pos[1] + 0.14f,
          "foot IK raises right foot onto 22cm step while left stays on floor");

    /* 3. Clamped Look-At */
    float look_target[3] = {2.0f, 1.8f, 1.0f};
    SagePose before_look = pose;
    sage_anim_solve_look_at(&skel, &pose, root_pos, root_rot, skel.head_idx,
                            look_target, 0.90f, 1.0f);
    float head_turn = quat_angle_diff(before_look.local[skel.head_idx].rot,
                                      pose.local[skel.head_idx].rot);
    CHECK(head_turn > 0.35f && head_turn <= 0.95f, "look-at turns head toward target within clamp");

    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
    return 0;
}

static int test_active_ragdoll_lifecycle(void) {
    SageSkeleton skel;
    sage_anim_skeleton_build_humanoid(&skel);

    SageWorldConfig wcfg = sage_ecs_config_default();
    SageWorld* world = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    CHECK(world && phys && sage_phys_world_bind(phys, world) == SAGE_OK, "create ragdoll physics");

    /* Static ground at Y = 0 */
    SageEntity floor_e = sage_ecs_entity_create(world);
    SageTransform ftf; sage_transform_identity(&ftf);
    ftf.position_m[1] = -0.5f;
    SagePhysicsBody fpb; memset(&fpb, 0, sizeof(fpb));
    fpb.shape = SAGE_PHYSICS_SHAPE_BOX;
    fpb.flags = SAGE_PHYSICS_BODY_STATIC;
    fpb.collision_layer = SAGE_PHYS_LAYER_STATIC;
    fpb.collision_mask = SAGE_PHYS_MASK_ALL;
    fpb.friction = 0.85f;
    fpb.dimensions_m[0] = 30.0f; fpb.dimensions_m[1] = 0.5f; fpb.dimensions_m[2] = 30.0f;
    sage_ecs_transform_set(world, floor_e, &ftf);
    sage_ecs_physics_body_set(world, floor_e, &fpb);
    CHECK(sage_phys_body_add(phys, floor_e) == SAGE_OK, "add ground");

    float root_pos[3] = {0.0f, 0.0f, 0.0f};
    float root_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    SageRagdollConfig rcfg = sage_ragdoll_config_default();
    rcfg.stumble_duration_s = 0.60f;
    rcfg.settle_time_s = 0.45f;
    rcfg.get_up_duration_s = 0.65f;

    SageRagdoll* rd = sage_ragdoll_create(&skel, world, phys, root_pos, &rcfg, NULL);
    CHECK(rd != NULL, "create articulated active ragdoll");
    CHECK(sage_ragdoll_bone_entity(rd, skel.pelvis_idx) != SAGE_NULL_ENTITY, "pelvis entity created");
    CHECK(sage_ragdoll_bone_entity(rd, skel.head_idx) != SAGE_NULL_ENTITY, "head entity created");

    SagePose target_pose;
    sage_anim_pose_from_bind(&skel, &target_pose);

    const float dt = 1.0f / 60.0f;

    /* Phase 1: ACTIVE PD motors hold character upright under gravity for 0.8s */
    for (int i = 0; i < 48; ++i) {
        sage_ragdoll_update(rd, world, phys, &target_pose, root_pos, root_rot, dt);
        sage_ecs_advance(world, dt);
    }
    const SageRagdollState* st = sage_ragdoll_state(rd);
    CHECK(st->mode == SAGE_RAGDOLL_MODE_ACTIVE, "active ragdoll stays ACTIVE");
    CHECK(st->torso_tilt_rad < 0.45f, "active PD motors keep torso upright");
    CHECK(st->com_world_m[1] > 0.65f, "active ragdoll keeps CoM at standing height");

    /* Phase 2: Glancing impulse triggers STUMBLE and recovers back to ACTIVE */
    float glancing[3] = {65.0f, 5.0f, 15.0f};
    CHECK(sage_ragdoll_apply_impact(rd, phys, skel.chest_idx, glancing, NULL) == SAGE_OK,
          "apply glancing impulse");
    CHECK(sage_ragdoll_state(rd)->mode == SAGE_RAGDOLL_MODE_STUMBLE, "glancing hit enters STUMBLE");
    for (int i = 0; i < 55; ++i) {
        sage_ragdoll_update(rd, world, phys, &target_pose, root_pos, root_rot, dt);
        sage_ecs_advance(world, dt);
    }
    CHECK(sage_ragdoll_state(rd)->mode == SAGE_RAGDOLL_MODE_ACTIVE,
          "glancing stumble recovers to ACTIVE");
    CHECK(sage_ragdoll_state(rd)->stumble_count == 1u &&
          sage_ragdoll_state(rd)->recovery_count >= 1u,
          "stumble & recovery counters incremented");

    /* Phase 3: Heavy impulse triggers LIMP collapse -> settle -> GET_UP -> ACTIVE */
    float heavy[3] = {240.0f, 30.0f, 120.0f};
    CHECK(sage_ragdoll_apply_impact(rd, phys, skel.chest_idx, heavy, NULL) == SAGE_OK,
          "apply heavy knockdown impulse");
    CHECK(sage_ragdoll_state(rd)->mode == SAGE_RAGDOLL_MODE_LIMP, "heavy hit enters LIMP");

    int saw_limp_fall = 0;
    int saw_get_up = 0;
    int recovered_active = 0;
    for (int i = 0; i < 360; ++i) {
        sage_ragdoll_update(rd, world, phys, &target_pose, root_pos, root_rot, dt);
        sage_ecs_advance(world, dt);
        st = sage_ragdoll_state(rd);
        if (st->mode == SAGE_RAGDOLL_MODE_LIMP && st->com_world_m[1] < 0.72f) {
            saw_limp_fall = 1;
        }
        if (st->mode == SAGE_RAGDOLL_MODE_GET_UP) {
            saw_get_up = 1;
            SagePose blend_pose;
            float pel_pos[3];
            sage_ragdoll_extract_pose(rd, world, &target_pose, &blend_pose, pel_pos);
            CHECK(blend_pose.joint_count == skel.joint_count, "extracted GET_UP pose valid");
        }
        if (saw_get_up && st->mode == SAGE_RAGDOLL_MODE_ACTIVE) {
            recovered_active = 1;
            break;
        }
    }
    CHECK(saw_limp_fall, "limp ragdoll collapsed under gravity");
    CHECK(saw_get_up, "settled limp ragdoll transitioned into GET_UP");
    CHECK(recovered_active, "GET_UP blended cleanly back to ACTIVE");
    CHECK(sage_ragdoll_state(rd)->knockdown_count >= 1u &&
          sage_ragdoll_state(rd)->recovery_count >= 2u,
          "knockdown & full get-up recovery recorded");

    sage_ragdoll_destroy(rd, world, phys);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
    return 0;
}

int main(void) {
    if (test_skeleton_and_skinning() != 0) return 1;
    if (test_sageanm1_compression_and_root_motion() != 0) return 1;
    if (test_blend_spaces_and_state_machine() != 0) return 1;
    if (test_ik_foot_placement_and_look_at() != 0) return 1;
    if (test_active_ragdoll_lifecycle() != 0) return 1;
    printf("sage_anim_test (%s): all checks passed\n", sage_phys_backend_name());
    return 0;
}
