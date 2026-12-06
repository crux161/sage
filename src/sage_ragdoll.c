/*
 * SAGE M7 Articulated Ragdoll & Active Ragdoll (Euphoria Analogue).
 *
 * Pure C99. Spawns articulated rigid bodies & anatomical cone-twist/hinge
 * constraints from SageSkeleton descriptors, drives PD joint motors to track
 * animated poses in ACTIVE mode, detects glancing vs heavy impacts for
 * STUMBLE recovery vs passive LIMP collapse, and smoothly blends fallen poses
 * back into standing locomotion during GET_UP.
 */
#include "sage/sage_anim.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static float rd_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void rd_quat_norm(float q[4]) {
    float len = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (len < 1e-8f) {
        q[0] = 0.0f;
        q[1] = 0.0f;
        q[2] = 0.0f;
        q[3] = 1.0f;
        return;
    }
    float inv = 1.0f / len;
    q[0] *= inv;
    q[1] *= inv;
    q[2] *= inv;
    q[3] *= inv;
}

static void rd_quat_mul(const float a[4], const float b[4], float out[4]) {
    float x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    float y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    float z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    float w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    out[0] = x;
    out[1] = y;
    out[2] = z;
    out[3] = w;
}

static void rd_quat_conj(const float q[4], float out[4]) {
    out[0] = -q[0];
    out[1] = -q[1];
    out[2] = -q[2];
    out[3] = q[3];
}

static void rd_quat_rotate(const float q[4], const float v[3], float out[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

static void rd_quat_nlerp(const float a[4], const float b[4], float t, float out[4]) {
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    float sign = (dot < 0.0f) ? -1.0f : 1.0f;
    float omt = 1.0f - t;
    out[0] = omt * a[0] + t * sign * b[0];
    out[1] = omt * a[1] + t * sign * b[1];
    out[2] = omt * a[2] + t * sign * b[2];
    out[3] = omt * a[3] + t * sign * b[3];
    rd_quat_norm(out);
}

static void rd_eval_pose_world(const SageSkeleton* skel,
                               const SagePose* pose,
                               const float root_pos[3],
                               const float root_rot[4],
                               float out_pos[SAGE_ANIM_MAX_JOINTS][3],
                               float out_rot[SAGE_ANIM_MAX_JOINTS][4]) {
    float rrot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (root_rot) {
        memcpy(rrot, root_rot, sizeof(rrot));
        rd_quat_norm(rrot);
    }
    float rpos[3] = {0.0f, 0.0f, 0.0f};
    if (root_pos) {
        memcpy(rpos, root_pos, sizeof(rpos));
    }
    for (uint32_t i = 0u; i < skel->joint_count; ++i) {
        int32_t p = skel->joints[i].parent_index;
        const SageJointTransform* jt = &pose->local[i];
        if (p < 0) {
            float rp[3];
            rd_quat_rotate(rrot, jt->pos, rp);
            out_pos[i][0] = rpos[0] + rp[0];
            out_pos[i][1] = rpos[1] + rp[1];
            out_pos[i][2] = rpos[2] + rp[2];
            rd_quat_mul(rrot, jt->rot, out_rot[i]);
            rd_quat_norm(out_rot[i]);
        } else {
            float rp[3];
            rd_quat_rotate(out_rot[p], jt->pos, rp);
            out_pos[i][0] = out_pos[p][0] + rp[0];
            out_pos[i][1] = out_pos[p][1] + rp[1];
            out_pos[i][2] = out_pos[p][2] + rp[2];
            rd_quat_mul(out_rot[p], jt->rot, out_rot[i]);
            rd_quat_norm(out_rot[i]);
        }
    }
}

static void rd_clamp_vec3(float v[3], float max_len) {
    float len2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (len2 > max_len * max_len && len2 > 1e-12f) {
        float s = max_len / sqrtf(len2);
        v[0] *= s;
        v[1] *= s;
        v[2] *= s;
    }
}

struct SageRagdoll {
    SageAllocator allocator;
    SageSkeleton skeleton;
    SageRagdollConfig config;
    SageRagdollState state;

    SageEntity bone_entities[SAGE_ANIM_MAX_JOINTS];
    SagePhysicsConstraint bone_constraints[SAGE_ANIM_MAX_JOINTS];
    int32_t bone_parent_phys[SAGE_ANIM_MAX_JOINTS];
    float bone_mass_kg[SAGE_ANIM_MAX_JOINTS];
    float total_mass_kg;

    float settle_timer_s;
    int32_t has_fallen_snapshot;
    SagePose fallen_pose;
    float fallen_pelvis_pos[3];
};

SageRagdollConfig sage_ragdoll_config_default(void) {
    SageRagdollConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.kp_torque = 260.0f;
    cfg.kd_damping = 26.0f;
    cfg.max_torque_nm = 180.0f;
    cfg.pelvis_upright_kp = 420.0f;
    cfg.stumble_impulse_threshold = 45.0f;
    cfg.knockdown_impulse_threshold = 160.0f;
    cfg.knockdown_tilt_rad = 0.95f;
    cfg.stumble_duration_s = 0.90f;
    cfg.settle_speed_mps = 0.45f;
    cfg.settle_time_s = 0.70f;
    cfg.get_up_duration_s = 1.00f;
    cfg.collision_layer = SAGE_PHYS_LAYER_CHARACTER;
    cfg.collision_mask = SAGE_PHYS_MASK_ALL & ~SAGE_PHYS_LAYER_CHARACTER;
    return cfg;
}

static int32_t rd_find_phys_ancestor(const SageRagdoll* rd, int32_t joint_idx) {
    int32_t p = rd->skeleton.joints[joint_idx].parent_index;
    while (p >= 0 && (uint32_t)p < rd->skeleton.joint_count) {
        if (rd->bone_entities[p] != SAGE_NULL_ENTITY) {
            return p;
        }
        p = rd->skeleton.joints[p].parent_index;
    }
    return -1;
}

SageRagdoll* sage_ragdoll_create(const SageSkeleton* skel,
                                 SageWorld* world,
                                 SagePhysicsWorld* physics,
                                 const float root_world_pos[3],
                                 const SageRagdollConfig* config,
                                 const SageAllocator* allocator) {
    if (!skel || !world || !physics || skel->joint_count == 0u ||
        skel->joint_count > SAGE_ANIM_MAX_JOINTS) {
        return NULL;
    }
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageRagdoll* rd = (SageRagdoll*)sage_calloc(&alloc, 1u, sizeof(SageRagdoll));
    if (!rd) return NULL;

    rd->allocator = alloc;
    rd->skeleton = *skel;
    rd->config = config ? *config : sage_ragdoll_config_default();
    if (rd->config.collision_layer == 0u) {
        rd->config.collision_layer = SAGE_PHYS_LAYER_CHARACTER;
    }
    if (rd->config.collision_mask == 0u) {
        rd->config.collision_mask = SAGE_PHYS_MASK_ALL & ~rd->config.collision_layer;
    }
    /* Never self-collide ragdoll limbs with their own layer to avoid constraint bind. */
    rd->config.collision_mask &= ~rd->config.collision_layer;

    rd->state.mode = SAGE_RAGDOLL_MODE_ACTIVE;
    for (uint32_t i = 0u; i < SAGE_ANIM_MAX_JOINTS; ++i) {
        rd->bone_entities[i] = SAGE_NULL_ENTITY;
        rd->bone_constraints[i] = 0u;
        rd->bone_parent_phys[i] = -1;
    }

    SagePose bind_pose;
    sage_anim_pose_from_bind(skel, &bind_pose);
    float world_pos[SAGE_ANIM_MAX_JOINTS][3];
    float world_rot[SAGE_ANIM_MAX_JOINTS][4];
    float identity_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    rd_eval_pose_world(skel, &bind_pose, root_world_pos, identity_rot, world_pos, world_rot);

    /* Spawn articulated rigid bodies for all physical joints. */
    for (uint32_t i = 0u; i < skel->joint_count; ++i) {
        const SageJointDesc* jd = &skel->joints[i];
        if (jd->ragdoll_radius_m <= 0.0f) continue;

        SageEntity ent = sage_ecs_entity_create(world);
        if (ent == SAGE_NULL_ENTITY) {
            sage_ragdoll_destroy(rd, world, physics);
            return NULL;
        }
        SageTransform xf;
        sage_transform_identity(&xf);
        xf.position_m[0] = world_pos[i][0];
        xf.position_m[1] = world_pos[i][1];
        xf.position_m[2] = world_pos[i][2];
        xf.rotation_xyzw[0] = world_rot[i][0];
        xf.rotation_xyzw[1] = world_rot[i][1];
        xf.rotation_xyzw[2] = world_rot[i][2];
        xf.rotation_xyzw[3] = world_rot[i][3];
        sage_ecs_transform_set(world, ent, &xf);

        SagePhysicsBody body;
        memset(&body, 0, sizeof(body));
        if (jd->ragdoll_half_len_m > 0.02f) {
            body.shape = SAGE_PHYSICS_SHAPE_CAPSULE;
            body.dimensions_m[0] = jd->ragdoll_radius_m;
            body.dimensions_m[1] = jd->ragdoll_half_len_m;
            body.dimensions_m[2] = jd->ragdoll_radius_m;
        } else {
            body.shape = SAGE_PHYSICS_SHAPE_SPHERE;
            body.dimensions_m[0] = jd->ragdoll_radius_m;
            body.dimensions_m[1] = jd->ragdoll_radius_m;
            body.dimensions_m[2] = jd->ragdoll_radius_m;
        }
        body.collision_layer = rd->config.collision_layer;
        body.collision_mask = rd->config.collision_mask;
        body.mass_kg = (jd->ragdoll_mass_kg > 0.1f) ? jd->ragdoll_mass_kg : 4.0f;
        body.friction = 0.72f;
        body.restitution = 0.06f;
        body.material_tag = 7u;
        sage_ecs_physics_body_set(world, ent, &body);

        if (sage_phys_body_add(physics, ent) != SAGE_OK) {
            sage_ecs_entity_destroy(world, ent);
            sage_ragdoll_destroy(rd, world, physics);
            return NULL;
        }

        rd->bone_entities[i] = ent;
        rd->bone_mass_kg[i] = body.mass_kg;
        rd->total_mass_kg += body.mass_kg;
    }

    /* Connect child physical bones to their nearest physical parent via anatomical joints. */
    for (uint32_t i = 0u; i < skel->joint_count; ++i) {
        if (rd->bone_entities[i] == SAGE_NULL_ENTITY) continue;
        int32_t p = rd_find_phys_ancestor(rd, (int32_t)i);
        rd->bone_parent_phys[i] = p;
        if (p < 0) continue;

        const SageJointDesc* jd = &skel->joints[i];
        SagePhysicsConstraintDesc cdesc;
        memset(&cdesc, 0, sizeof(cdesc));
        cdesc.entity_a = rd->bone_entities[p];
        cdesc.entity_b = rd->bone_entities[i];
        /* Place joint anchor halfway between parent and child joint pivot for stable leverage. */
        cdesc.anchor_world_m[0] = 0.5f * (world_pos[p][0] + world_pos[i][0]);
        cdesc.anchor_world_m[1] = 0.5f * (world_pos[p][1] + world_pos[i][1]);
        cdesc.anchor_world_m[2] = 0.5f * (world_pos[p][2] + world_pos[i][2]);

        if (jd->is_hinge_joint) {
            cdesc.type = SAGE_CONSTRAINT_HINGE;
            cdesc.axis_world[0] = 1.0f;
            cdesc.axis_world[1] = 0.0f;
            cdesc.axis_world[2] = 0.0f;
            float lim = (jd->cone_limit_rad > 0.05f) ? jd->cone_limit_rad : 1.5f;
            cdesc.limit_min = -lim;
            cdesc.limit_max = lim;
        } else {
            cdesc.type = SAGE_CONSTRAINT_CONE_TWIST;
            cdesc.axis_world[0] = 0.0f;
            cdesc.axis_world[1] = 1.0f;
            cdesc.axis_world[2] = 0.0f;
            cdesc.normal_world[0] = 1.0f;
            cdesc.normal_world[1] = 0.0f;
            cdesc.normal_world[2] = 0.0f;
            cdesc.cone_half_angle_rad = (jd->cone_limit_rad > 0.05f) ? jd->cone_limit_rad : 0.75f;
            cdesc.twist_half_angle_rad = (jd->twist_limit_rad > 0.05f) ? jd->twist_limit_rad : 0.45f;
        }

        SagePhysicsConstraint cid = 0u;
        if (sage_phys_constraint_create(physics, &cdesc, &cid) == SAGE_OK) {
            rd->bone_constraints[i] = cid;
        }
    }

    if (root_world_pos) {
        memcpy(rd->state.com_world_m, root_world_pos, sizeof(rd->state.com_world_m));
        memcpy(rd->fallen_pelvis_pos, root_world_pos, sizeof(rd->fallen_pelvis_pos));
    }
    rd->fallen_pose = bind_pose;
    return rd;
}

void sage_ragdoll_destroy(SageRagdoll* rd, SageWorld* world, SagePhysicsWorld* physics) {
    if (!rd) return;
    if (physics) {
        for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
            if (rd->bone_constraints[i] != 0u) {
                sage_phys_constraint_destroy(physics, rd->bone_constraints[i]);
                rd->bone_constraints[i] = 0u;
            }
        }
        for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
            if (rd->bone_entities[i] != SAGE_NULL_ENTITY) {
                sage_phys_body_remove(physics, rd->bone_entities[i]);
            }
        }
    }
    if (world) {
        for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
            if (rd->bone_entities[i] != SAGE_NULL_ENTITY) {
                sage_ecs_entity_destroy(world, rd->bone_entities[i]);
                rd->bone_entities[i] = SAGE_NULL_ENTITY;
            }
        }
    }
    SageAllocator alloc = rd->allocator;
    sage_free(&alloc, rd);
}

static void rd_capture_fallen_pose(SageRagdoll* rd,
                                   const SageWorld* world,
                                   const SagePose* fallback_pose) {
    sage_ragdoll_extract_pose(rd, world, fallback_pose, &rd->fallen_pose, rd->fallen_pelvis_pos);
    rd->has_fallen_snapshot = 1;
}

void sage_ragdoll_set_mode(SageRagdoll* rd, SageRagdollMode mode) {
    if (!rd || rd->state.mode == mode) return;
    rd->state.mode = mode;
    rd->state.mode_timer_s = 0.0f;
    rd->settle_timer_s = 0.0f;
    if (mode == SAGE_RAGDOLL_MODE_STUMBLE) {
        rd->state.stumble_count++;
    } else if (mode == SAGE_RAGDOLL_MODE_LIMP) {
        rd->state.knockdown_count++;
        rd->has_fallen_snapshot = 0;
    } else if (mode == SAGE_RAGDOLL_MODE_GET_UP) {
        rd->state.get_up_alpha = 0.0f;
    } else if (mode == SAGE_RAGDOLL_MODE_ACTIVE) {
        rd->state.get_up_alpha = 1.0f;
    }
}

SageResult sage_ragdoll_apply_impact(SageRagdoll* rd,
                                     SagePhysicsWorld* physics,
                                     int32_t joint_index,
                                     const float impulse_ns[3],
                                     const float world_point_m[3]) {
    if (!rd || !physics || !impulse_ns) return SAGE_ERR_ARGUMENT;

    int32_t target_idx = joint_index;
    if (target_idx < 0 || (uint32_t)target_idx >= rd->skeleton.joint_count ||
        rd->bone_entities[target_idx] == SAGE_NULL_ENTITY) {
        target_idx = (rd->skeleton.chest_idx >= 0) ? rd->skeleton.chest_idx : rd->skeleton.pelvis_idx;
    }
    if (target_idx < 0 || rd->bone_entities[target_idx] == SAGE_NULL_ENTITY) {
        return SAGE_ERR_NOT_FOUND;
    }

    float mag = sqrtf(impulse_ns[0] * impulse_ns[0] +
                      impulse_ns[1] * impulse_ns[1] +
                      impulse_ns[2] * impulse_ns[2]);
    rd->state.last_impact_ns = mag;

    /* Classify impact strength BEFORE applying impulse so PD motors yield immediately on hit. */
    if (mag >= rd->config.knockdown_impulse_threshold) {
        if (rd->state.mode != SAGE_RAGDOLL_MODE_LIMP) {
            sage_ragdoll_set_mode(rd, SAGE_RAGDOLL_MODE_LIMP);
        } else {
            rd->settle_timer_s = 0.0f;
        }
    } else if (mag >= rd->config.stumble_impulse_threshold) {
        if (rd->state.mode == SAGE_RAGDOLL_MODE_ACTIVE) {
            sage_ragdoll_set_mode(rd, SAGE_RAGDOLL_MODE_STUMBLE);
        }
    }

    SageEntity ent = rd->bone_entities[target_idx];
    SageResult r;
    if (world_point_m) {
        r = sage_phys_body_apply_impulse_at_point(physics, ent, impulse_ns, world_point_m);
    } else {
        r = sage_phys_body_apply_impulse(physics, ent, impulse_ns);
    }

    /* Distribute 35% of heavy impact into pelvis/torso so the whole body reacts cleanly. */
    if (r == SAGE_OK && rd->skeleton.pelvis_idx >= 0 &&
        rd->skeleton.pelvis_idx != target_idx &&
        rd->bone_entities[rd->skeleton.pelvis_idx] != SAGE_NULL_ENTITY) {
        float share[3] = {impulse_ns[0] * 0.35f, impulse_ns[1] * 0.35f, impulse_ns[2] * 0.35f};
        sage_phys_body_apply_impulse(physics, rd->bone_entities[rd->skeleton.pelvis_idx], share);
    }
    return r;
}

void sage_ragdoll_update(SageRagdoll* rd,
                         SageWorld* world,
                         SagePhysicsWorld* physics,
                         const SagePose* target_pose,
                         const float root_world_pos[3],
                         const float root_world_rot[4],
                         float dt_seconds) {
    if (!rd || !world || !physics || !target_pose || dt_seconds <= 0.0f) return;

    rd->state.mode_timer_s += dt_seconds;

    /* Compute target world bone transforms for the desired animated pose. */
    float target_pos[SAGE_ANIM_MAX_JOINTS][3];
    float target_rot[SAGE_ANIM_MAX_JOINTS][4];
    rd_eval_pose_world(&rd->skeleton, target_pose, root_world_pos, root_world_rot,
                       target_pos, target_rot);

    /* Measure live Center of Mass and torso tilt. */
    float com[3] = {0.0f, 0.0f, 0.0f};
    float mass_sum = 0.0f;
    for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
        SageEntity ent = rd->bone_entities[i];
        if (ent == SAGE_NULL_ENTITY) continue;
        const SageTransform* xf = sage_ecs_transform_get(world, ent);
        if (!xf) continue;
        float m = rd->bone_mass_kg[i];
        com[0] += xf->position_m[0] * m;
        com[1] += xf->position_m[1] * m;
        com[2] += xf->position_m[2] * m;
        mass_sum += m;
    }
    if (mass_sum > 1e-4f) {
        com[0] /= mass_sum;
        com[1] /= mass_sum;
        com[2] /= mass_sum;
        memcpy(rd->state.com_world_m, com, sizeof(com));
    }

    int32_t pelvis_idx = (rd->skeleton.pelvis_idx >= 0) ? rd->skeleton.pelvis_idx : 0;
    int32_t chest_idx = (rd->skeleton.chest_idx >= 0) ? rd->skeleton.chest_idx : pelvis_idx;

    float torso_tilt = 0.0f;
    float pelvis_speed = 0.0f;
    float pelvis_ang_speed = 0.0f;
    const SageTransform* pelvis_xf = (rd->bone_entities[pelvis_idx] != SAGE_NULL_ENTITY)
                                         ? sage_ecs_transform_get(world, rd->bone_entities[pelvis_idx])
                                         : NULL;
    const SageTransform* chest_xf = (rd->bone_entities[chest_idx] != SAGE_NULL_ENTITY)
                                        ? sage_ecs_transform_get(world, rd->bone_entities[chest_idx])
                                        : pelvis_xf;
    if (chest_xf) {
        float up_local[3] = {0.0f, 1.0f, 0.0f};
        float up_world[3];
        rd_quat_rotate(chest_xf->rotation_xyzw, up_local, up_world);
        torso_tilt = acosf(rd_clampf(up_world[1], -1.0f, 1.0f));
    }
    rd->state.torso_tilt_rad = torso_tilt;

    if (root_world_pos) {
        float dx = rd->state.com_world_m[0] - root_world_pos[0];
        float dz = rd->state.com_world_m[2] - root_world_pos[2];
        rd->state.balance_error_m = sqrtf(dx * dx + dz * dz);
    }

    if (rd->bone_entities[pelvis_idx] != SAGE_NULL_ENTITY) {
        float lv[3] = {0}, av[3] = {0};
        if (sage_phys_body_get_velocity(physics, rd->bone_entities[pelvis_idx], lv, av) == SAGE_OK) {
            pelvis_speed = sqrtf(lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2]);
            pelvis_ang_speed = sqrtf(av[0] * av[0] + av[1] * av[1] + av[2] * av[2]);
        }
    }

    /* Mode state machine transitions. */
    float motor_gain = 0.0f;
    float pos_track_xz = 0.0f;
    float pos_track_y = 0.0f;

    switch (rd->state.mode) {
    case SAGE_RAGDOLL_MODE_ACTIVE:
        motor_gain = 1.0f;
        pos_track_xz = 1.0f;
        pos_track_y = 1.0f;
        if (rd->state.mode_timer_s > 0.25f && torso_tilt > rd->config.knockdown_tilt_rad) {
            sage_ragdoll_set_mode(rd, SAGE_RAGDOLL_MODE_LIMP);
            motor_gain = 0.0f;
            pos_track_xz = 0.0f;
            pos_track_y = 0.0f;
        }
        break;

    case SAGE_RAGDOLL_MODE_STUMBLE:
        motor_gain = 0.45f;
        pos_track_xz = 0.28f;
        pos_track_y = 0.85f;
        if (torso_tilt > rd->config.knockdown_tilt_rad * 1.18f) {
            sage_ragdoll_set_mode(rd, SAGE_RAGDOLL_MODE_LIMP);
            motor_gain = 0.0f;
            pos_track_xz = 0.0f;
            pos_track_y = 0.0f;
        } else if (rd->state.mode_timer_s >= rd->config.stumble_duration_s) {
            rd->state.recovery_count++;
            sage_ragdoll_set_mode(rd, SAGE_RAGDOLL_MODE_ACTIVE);
            motor_gain = 1.0f;
            pos_track_xz = 1.0f;
            pos_track_y = 1.0f;
        }
        break;

    case SAGE_RAGDOLL_MODE_LIMP:
        motor_gain = 0.0f;
        pos_track_xz = 0.0f;
        pos_track_y = 0.0f;
        if (pelvis_speed < rd->config.settle_speed_mps && pelvis_ang_speed < 1.35f) {
            rd->settle_timer_s += dt_seconds;
        } else {
            rd->settle_timer_s = fmaxf(0.0f, rd->settle_timer_s - dt_seconds * 0.4f);
        }
        if (rd->settle_timer_s >= rd->config.settle_time_s ||
            (rd->state.mode_timer_s > rd->config.settle_time_s + 2.6f &&
             pelvis_speed < rd->config.settle_speed_mps * 2.5f)) {
            rd_capture_fallen_pose(rd, world, target_pose);
            sage_ragdoll_set_mode(rd, SAGE_RAGDOLL_MODE_GET_UP);
            motor_gain = 0.25f;
            pos_track_xz = 0.25f;
            pos_track_y = 0.35f;
        }
        break;

    case SAGE_RAGDOLL_MODE_GET_UP: {
        if (!rd->has_fallen_snapshot) {
            rd_capture_fallen_pose(rd, world, target_pose);
        }
        float dur = (rd->config.get_up_duration_s > 0.05f) ? rd->config.get_up_duration_s : 1.0f;
        float a = rd_clampf(rd->state.mode_timer_s / dur, 0.0f, 1.0f);
        rd->state.get_up_alpha = a;
        float smooth = a * a * (3.0f - 2.0f * a);
        motor_gain = 0.22f + 0.78f * smooth;
        pos_track_xz = 0.30f + 0.70f * smooth;
        pos_track_y = 0.40f + 0.60f * smooth;
        if (a >= 1.0f) {
            rd->state.recovery_count++;
            sage_ragdoll_set_mode(rd, SAGE_RAGDOLL_MODE_ACTIVE);
        }
        break;
    }
    }

    /* Apply PD angular joint torques (or passive joint viscosity in LIMP). */
    for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
        SageEntity ent = rd->bone_entities[i];
        if (ent == SAGE_NULL_ENTITY) continue;
        const SageTransform* xf = sage_ecs_transform_get(world, ent);
        if (!xf) continue;

        float lv[3] = {0}, av[3] = {0};
        sage_phys_body_get_velocity(physics, ent, lv, av);

        float mass_scale = rd_clampf(rd->bone_mass_kg[i] / 12.0f, 0.18f, 1.40f);

        if (motor_gain <= 0.001f) {
            /* Gentle passive joint friction so collapsed ragdoll settles cleanly. */
            float damp[3] = {
                -av[0] * 1.4f * mass_scale,
                -av[1] * 1.4f * mass_scale,
                -av[2] * 1.4f * mass_scale
            };
            sage_phys_body_apply_torque(physics, ent, damp);
            continue;
        }

        float cur_conj[4];
        rd_quat_conj(xf->rotation_xyzw, cur_conj);
        float q_err[4];
        rd_quat_mul(target_rot[i], cur_conj, q_err);
        if (q_err[3] < 0.0f) {
            q_err[0] = -q_err[0];
            q_err[1] = -q_err[1];
            q_err[2] = -q_err[2];
            q_err[3] = -q_err[3];
        }
        float sin_half = sqrtf(q_err[0] * q_err[0] + q_err[1] * q_err[1] + q_err[2] * q_err[2]);
        float err_vec[3] = {0.0f, 0.0f, 0.0f};
        if (sin_half > 1e-6f) {
            float angle = 2.0f * atan2f(sin_half, rd_clampf(q_err[3], -1.0f, 1.0f));
            float s = angle / sin_half;
            err_vec[0] = q_err[0] * s;
            err_vec[1] = q_err[1] * s;
            err_vec[2] = q_err[2] * s;
        }

        float kp = ((int32_t)i == pelvis_idx) ? rd->config.pelvis_upright_kp : rd->config.kp_torque;
        float kd = rd->config.kd_damping * ((int32_t)i == pelvis_idx ? 1.35f : 1.0f);
        float eff_kp = kp * motor_gain * mass_scale;
        float eff_kd = kd * sqrtf(motor_gain) * mass_scale;

        float torque[3] = {
            eff_kp * err_vec[0] - eff_kd * av[0],
            eff_kp * err_vec[1] - eff_kd * av[1],
            eff_kp * err_vec[2] - eff_kd * av[2]
        };
        float max_t = rd->config.max_torque_nm * ((int32_t)i == pelvis_idx ? 1.85f : 1.0f) * mass_scale;
        rd_clamp_vec3(torque, max_t);
        sage_phys_body_apply_torque(physics, ent, torque);
    }

    /* Pelvis active balance & locomotion tracking spring. */
    if ((pos_track_y > 0.001f || pos_track_xz > 0.001f) && pelvis_xf &&
        rd->bone_entities[pelvis_idx] != SAGE_NULL_ENTITY) {
        float lv[3] = {0}, av[3] = {0};
        sage_phys_body_get_velocity(physics, rd->bone_entities[pelvis_idx], lv, av);

        float mass = (rd->total_mass_kg > 1.0f) ? rd->total_mass_kg : 68.0f;
        float kp_xz = 34.0f * mass * pos_track_xz;
        float kd_xz = 9.5f * mass * sqrtf(pos_track_xz + 0.01f);
        float kp_y = 58.0f * mass * pos_track_y;
        float kd_y = 12.0f * mass * sqrtf(pos_track_y + 0.01f);

        float force[3] = {
            kp_xz * (target_pos[pelvis_idx][0] - pelvis_xf->position_m[0]) - kd_xz * lv[0],
            kp_y * (target_pos[pelvis_idx][1] - pelvis_xf->position_m[1]) - kd_y * lv[1] +
                mass * 9.81f * pos_track_y,
            kp_xz * (target_pos[pelvis_idx][2] - pelvis_xf->position_m[2]) - kd_xz * lv[2]
        };
        rd_clamp_vec3(force, mass * 55.0f);
        sage_phys_body_apply_force_at_point(physics, rd->bone_entities[pelvis_idx],
                                            force, pelvis_xf->position_m);
    }
}

void sage_ragdoll_extract_pose(const SageRagdoll* rd,
                               const SageWorld* world,
                               const SagePose* target_pose,
                               SagePose* out_pose,
                               float out_pelvis_pos[3]) {
    if (!rd || !world || !out_pose) return;

    SagePose base_pose;
    if (target_pose) {
        base_pose = *target_pose;
    } else {
        sage_anim_pose_from_bind(&rd->skeleton, &base_pose);
    }

    int32_t pelvis_idx = (rd->skeleton.pelvis_idx >= 0) ? rd->skeleton.pelvis_idx : 0;
    const SageTransform* pelvis_xf = (rd->bone_entities[pelvis_idx] != SAGE_NULL_ENTITY)
                                         ? sage_ecs_transform_get(world, rd->bone_entities[pelvis_idx])
                                         : NULL;

    /* Extract pure physics local rotations for physical bones. */
    SagePose phys_pose = base_pose;
    float phys_world_rot[SAGE_ANIM_MAX_JOINTS][4];
    for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
        if (rd->bone_entities[i] != SAGE_NULL_ENTITY) {
            const SageTransform* xf = sage_ecs_transform_get(world, rd->bone_entities[i]);
            if (xf) {
                memcpy(phys_world_rot[i], xf->rotation_xyzw, sizeof(float) * 4u);
                rd_quat_norm(phys_world_rot[i]);
                continue;
            }
        }
        int32_t p = rd->skeleton.joints[i].parent_index;
        if (p < 0) {
            memcpy(phys_world_rot[i], base_pose.local[i].rot, sizeof(float) * 4u);
        } else {
            rd_quat_mul(phys_world_rot[p], base_pose.local[i].rot, phys_world_rot[i]);
            rd_quat_norm(phys_world_rot[i]);
        }
    }

    for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
        if (rd->bone_entities[i] == SAGE_NULL_ENTITY) continue;
        int32_t p = rd->skeleton.joints[i].parent_index;
        if (p < 0) {
            memcpy(phys_pose.local[i].rot, phys_world_rot[i], sizeof(float) * 4u);
        } else {
            float pconj[4];
            rd_quat_conj(phys_world_rot[p], pconj);
            rd_quat_mul(pconj, phys_world_rot[i], phys_pose.local[i].rot);
            rd_quat_norm(phys_pose.local[i].rot);
        }
    }

    /* Blend physics pose with keyframed pose according to active ragdoll mode. */
    if (rd->state.mode == SAGE_RAGDOLL_MODE_LIMP) {
        *out_pose = phys_pose;
    } else if (rd->state.mode == SAGE_RAGDOLL_MODE_GET_UP && rd->has_fallen_snapshot) {
        float a = rd_clampf(rd->state.get_up_alpha, 0.0f, 1.0f);
        float smooth = a * a * (3.0f - 2.0f * a);
        sage_anim_pose_blend(&rd->fallen_pose, &base_pose, smooth, out_pose);
    } else {
        float phys_weight = (rd->state.mode == SAGE_RAGDOLL_MODE_STUMBLE) ? 0.65f : 0.35f;
        *out_pose = base_pose;
        for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
            if (rd->bone_entities[i] != SAGE_NULL_ENTITY) {
                rd_quat_nlerp(base_pose.local[i].rot, phys_pose.local[i].rot,
                              phys_weight, out_pose->local[i].rot);
            }
        }
    }

    if (out_pelvis_pos) {
        if (rd->state.mode == SAGE_RAGDOLL_MODE_GET_UP && rd->has_fallen_snapshot && pelvis_xf) {
            float a = rd_clampf(rd->state.get_up_alpha, 0.0f, 1.0f);
            float smooth = a * a * (3.0f - 2.0f * a);
            out_pelvis_pos[0] = rd->fallen_pelvis_pos[0] +
                                (pelvis_xf->position_m[0] - rd->fallen_pelvis_pos[0]) * smooth;
            out_pelvis_pos[1] = rd->fallen_pelvis_pos[1] +
                                (pelvis_xf->position_m[1] - rd->fallen_pelvis_pos[1]) * smooth;
            out_pelvis_pos[2] = rd->fallen_pelvis_pos[2] +
                                (pelvis_xf->position_m[2] - rd->fallen_pelvis_pos[2]) * smooth;
        } else if (pelvis_xf) {
            memcpy(out_pelvis_pos, pelvis_xf->position_m, sizeof(float) * 3u);
        } else {
            out_pelvis_pos[0] = 0.0f;
            out_pelvis_pos[1] = 0.95f;
            out_pelvis_pos[2] = 0.0f;
        }
    }
}

SageEntity sage_ragdoll_bone_entity(const SageRagdoll* rd, int32_t joint_index) {
    if (!rd || joint_index < 0 || (uint32_t)joint_index >= rd->skeleton.joint_count) {
        return SAGE_NULL_ENTITY;
    }
    return rd->bone_entities[joint_index];
}

const SageRagdollState* sage_ragdoll_state(const SageRagdoll* rd) {
    return rd ? &rd->state : NULL;
}

const char* sage_ragdoll_mode_name(SageRagdollMode mode) {
    switch (mode) {
    case SAGE_RAGDOLL_MODE_ACTIVE: return "ACTIVE";
    case SAGE_RAGDOLL_MODE_STUMBLE: return "STUMBLE";
    case SAGE_RAGDOLL_MODE_LIMP: return "LIMP";
    case SAGE_RAGDOLL_MODE_GET_UP: return "GET_UP";
    default: return "UNKNOWN";
    }
}

void sage_ragdoll_debug_draw(const SageRagdoll* rd,
                             const SageWorld* world,
                             SageRender3D* r3d) {
    if (!rd || !world || !r3d) return;

    float bone_rgb[3] = {0.15f, 0.92f, 0.45f};
    if (rd->state.mode == SAGE_RAGDOLL_MODE_STUMBLE) {
        bone_rgb[0] = 0.98f; bone_rgb[1] = 0.72f; bone_rgb[2] = 0.15f;
    } else if (rd->state.mode == SAGE_RAGDOLL_MODE_LIMP) {
        bone_rgb[0] = 0.96f; bone_rgb[1] = 0.22f; bone_rgb[2] = 0.18f;
    } else if (rd->state.mode == SAGE_RAGDOLL_MODE_GET_UP) {
        bone_rgb[0] = 0.28f; bone_rgb[1] = 0.68f; bone_rgb[2] = 0.98f;
    }

    for (uint32_t i = 0u; i < rd->skeleton.joint_count; ++i) {
        if (rd->bone_entities[i] == SAGE_NULL_ENTITY) continue;
        const SageTransform* xf = sage_ecs_transform_get(world, rd->bone_entities[i]);
        if (!xf) continue;

        /* Draw bone AABB. */
        float r = rd->skeleton.joints[i].ragdoll_radius_m;
        float hl = rd->skeleton.joints[i].ragdoll_half_len_m + r;
        float mn[3] = {xf->position_m[0] - r, xf->position_m[1] - hl * 0.6f, xf->position_m[2] - r};
        float mx[3] = {xf->position_m[0] + r, xf->position_m[1] + hl * 0.6f, xf->position_m[2] + r};
        sage_r3d_debug_aabb(r3d, mn, mx, bone_rgb);

        /* Draw link to physical parent. */
        int32_t p = rd->bone_parent_phys[i];
        if (p >= 0 && rd->bone_entities[p] != SAGE_NULL_ENTITY) {
            const SageTransform* pxf = sage_ecs_transform_get(world, rd->bone_entities[p]);
            if (pxf) {
                sage_r3d_debug_line(r3d, pxf->position_m, xf->position_m, bone_rgb);
            }
        }
    }

    /* Draw Center of Mass crosshair in bright magenta. */
    float com_rgb[3] = {0.98f, 0.20f, 0.90f};
    const float* c = rd->state.com_world_m;
    float cx0[3] = {c[0] - 0.14f, c[1], c[2]};
    float cx1[3] = {c[0] + 0.14f, c[1], c[2]};
    float cy0[3] = {c[0], c[1] - 0.14f, c[2]};
    float cy1[3] = {c[0], c[1] + 0.14f, c[2]};
    float cz0[3] = {c[0], c[1], c[2] - 0.14f};
    float cz1[3] = {c[0], c[1], c[2] + 0.14f};
    sage_r3d_debug_line(r3d, cx0, cx1, com_rgb);
    sage_r3d_debug_line(r3d, cy0, cy1, com_rgb);
    sage_r3d_debug_line(r3d, cz0, cz1, com_rgb);
}
