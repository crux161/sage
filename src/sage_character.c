/*
 * SAGE M6 Kinematic Character Controller (pure C99, backend-agnostic over sage_phys).
 * Supports walkable slopes, stair step-up, moving platform carry, and jumping.
 */
#include "sage/sage_phys.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

struct SageCharacterController {
    SageCharacterConfig cfg;
    SageCharacterState state;
};

static float clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

SageCharacterConfig sage_char_config_default(void) {
    SageCharacterConfig c;
    memset(&c, 0, sizeof(c));
    c.radius_m = 0.35f;
    c.half_height_m = 0.55f;
    c.max_slope_radians = 0.82f; /* ~47 degrees */
    c.step_height_m = 0.38f;
    c.gravity_mps2 = -18.0f;
    c.jump_speed_mps = 6.8f;
    c.collision_mask = SAGE_PHYS_MASK_ALL;
    c.ignore_entity = SAGE_NULL_ENTITY;
    return c;
}

SageCharacterController* sage_char_create(const SageCharacterConfig* config,
                                          const float initial_pos_m[3]) {
    SageCharacterController* cc = (SageCharacterController*)calloc(1, sizeof(*cc));
    if (!cc) return NULL;
    cc->cfg = config ? *config : sage_char_config_default();
    if (cc->cfg.radius_m <= 0.05f) cc->cfg.radius_m = 0.35f;
    if (cc->cfg.collision_mask == 0u) cc->cfg.collision_mask = SAGE_PHYS_MASK_ALL;
    if (initial_pos_m) {
        memcpy(cc->state.position_m, initial_pos_m, sizeof(float) * 3u);
    }
    cc->state.ground_normal[1] = 1.0f;
    return cc;
}

void sage_char_destroy(SageCharacterController* cc) {
    free(cc);
}

void sage_char_set_position(SageCharacterController* cc, const float pos_m[3]) {
    if (!cc || !pos_m) return;
    memcpy(cc->state.position_m, pos_m, sizeof(float) * 3u);
    cc->state.velocity_mps[0] = 0.0f;
    cc->state.velocity_mps[1] = 0.0f;
    cc->state.velocity_mps[2] = 0.0f;
}

const SageCharacterState* sage_char_state(const SageCharacterController* cc) {
    return cc ? &cc->state : NULL;
}

static int sweep_move_xz(SageCharacterController* cc,
                         const SagePhysicsWorld* physics,
                         float dx, float dz) {
    const float skin = 0.02f;
    const float min_walkable_ny = cosf(cc->cfg.max_slope_radians);
    float pos[3];
    float rem[3] = { dx, 0.0f, dz };
    int iter;
    int hit_wall = 0;

    memcpy(pos, cc->state.position_m, sizeof(pos));
    for (iter = 0; iter < 3; ++iter) {
        float dist = sqrtf(rem[0] * rem[0] + rem[2] * rem[2]);
        float sweep_from[3], target[3];
        SageSweepHit hit;
        if (dist < 1e-4f) break;
        /* Tiny 5cm foot-hover clears Jolt/Bullet box margins so feet don't snag on flat floors. */
        sweep_from[0] = pos[0];
        sweep_from[1] = pos[1] + 0.05f;
        sweep_from[2] = pos[2];
        target[0] = sweep_from[0] + rem[0];
        target[1] = sweep_from[1];
        target[2] = sweep_from[2] + rem[2];

        if (sage_phys_sweep_capsule(physics, cc->cfg.radius_m, cc->cfg.half_height_m,
                                    sweep_from, target, cc->cfg.collision_mask,
                                    cc->cfg.ignore_entity, &hit) != SAGE_OK) {
            pos[0] += rem[0];
            pos[2] += rem[2];
            break;
        }

        /* Walkable slope encountered: climb smoothly along the slope plane */
        if (hit.normal[1] >= min_walkable_ny) {
            float slope_dy = -(rem[0] * hit.normal[0] + rem[2] * hit.normal[2]) / fmaxf(hit.normal[1], 0.25f);
            pos[0] += rem[0];
            pos[2] += rem[2];
            if (slope_dy > 0.0f) pos[1] += slope_dy;
            break;
        }

        /* Try stair step-up when grounded and hitting a near-vertical step face */
        if (cc->state.grounded && hit.normal[1] < 0.45f && cc->cfg.step_height_m > 0.02f) {
            float dir_x = rem[0] / dist;
            float dir_z = rem[2] / dist;
            float probe_d = dist > 0.08f ? dist : 0.08f;
            float up_pos[3] = { pos[0], pos[1] + cc->cfg.step_height_m, pos[2] };
            float up_tgt[3] = { pos[0] + dir_x * probe_d, pos[1] + cc->cfg.step_height_m, pos[2] + dir_z * probe_d };
            SageSweepHit up_hit, fwd_hit, dn_hit;
            int can_up = (sage_phys_sweep_capsule(physics, cc->cfg.radius_m, cc->cfg.half_height_m,
                                                  sweep_from, up_pos, cc->cfg.collision_mask,
                                                  cc->cfg.ignore_entity, &up_hit) != SAGE_OK);
            if (can_up) {
                float fwd_dist = probe_d;
                if (sage_phys_sweep_capsule(physics, cc->cfg.radius_m, cc->cfg.half_height_m,
                                            up_pos, up_tgt, cc->cfg.collision_mask,
                                            cc->cfg.ignore_entity, &fwd_hit) == SAGE_OK) {
                    fwd_dist = fmaxf(0.0f, probe_d * fwd_hit.fraction - skin);
                }
                if (fwd_dist > dist * hit.fraction + 0.01f) {
                    float step_advance = dist < fwd_dist ? dist : fwd_dist;
                    float step_top[3] = {
                        up_pos[0] + dir_x * step_advance,
                        up_pos[1],
                        up_pos[2] + dir_z * step_advance
                    };
                    float step_bot[3] = {
                        step_top[0],
                        pos[1] - 0.04f,
                        step_top[2]
                    };
                    if (sage_phys_sweep_capsule(physics, cc->cfg.radius_m, cc->cfg.half_height_m,
                                                step_top, step_bot, cc->cfg.collision_mask,
                                                cc->cfg.ignore_entity, &dn_hit) == SAGE_OK &&
                        dn_hit.normal[1] > 0.20f) {
                        float land_y = step_top[1] + (step_bot[1] - step_top[1]) * dn_hit.fraction + 0.008f;
                        if (land_y <= pos[1] + cc->cfg.step_height_m + 0.02f) {
                            pos[0] = step_top[0];
                            pos[1] = land_y;
                            pos[2] = step_top[2];
                            break;
                        }
                    }
                }
            }
        }

        /* Advance up to hit - skin and slide along wall normal */
        {
            float safe_f = clampf(hit.fraction - skin / dist, 0.0f, 1.0f);
            float left_f = 1.0f - safe_f;
            float nx = hit.normal[0], nz = hit.normal[2];
            float nlen = sqrtf(nx * nx + nz * nz);
            pos[0] += rem[0] * safe_f;
            pos[2] += rem[2] * safe_f;
            hit_wall = 1;
            if (nlen > 1e-4f) {
                float dot;
                nx /= nlen; nz /= nlen;
                rem[0] *= left_f; rem[2] *= left_f;
                dot = rem[0] * nx + rem[2] * nz;
                if (dot < 0.0f) {
                    rem[0] -= nx * dot;
                    rem[2] -= nz * dot;
                }
            } else {
                break;
            }
        }
    }

    cc->state.position_m[0] = pos[0];
    cc->state.position_m[1] = pos[1];
    cc->state.position_m[2] = pos[2];
    return hit_wall;
}

void sage_char_update(SageCharacterController* cc,
                      const SagePhysicsWorld* physics,
                      const float wish_vel_xz_mps[2],
                      int32_t jump_requested,
                      float dt_seconds) {
    const float dt = clampf(dt_seconds, 0.0f, 0.1f);
    const float min_walkable_ny = cosf(cc->cfg.max_slope_radians);
    float wx = wish_vel_xz_mps ? wish_vel_xz_mps[0] : 0.0f;
    float wz = wish_vel_xz_mps ? wish_vel_xz_mps[1] : 0.0f;
    float platform_vel[3] = { 0.0f, 0.0f, 0.0f };
    float platform_ang[3] = { 0.0f, 0.0f, 0.0f };

    if (!cc || !physics || dt <= 1e-6f) return;

    /* 1. Inherit moving platform velocity when standing on a kinematic/dynamic ground entity */
    if (cc->state.grounded && cc->state.ground_entity != SAGE_NULL_ENTITY) {
        if (sage_phys_body_get_velocity(physics, cc->state.ground_entity,
                                        platform_vel, platform_ang) == SAGE_OK) {
            cc->state.position_m[0] += platform_vel[0] * dt;
            cc->state.position_m[1] += platform_vel[1] * dt;
            cc->state.position_m[2] += platform_vel[2] * dt;
        }
    }

    /* 2. Jump or gravity */
    if (cc->state.grounded && jump_requested && !cc->state.on_steep_slope) {
        cc->state.velocity_mps[1] = cc->cfg.jump_speed_mps + platform_vel[1];
        cc->state.grounded = 0;
        cc->state.ground_entity = SAGE_NULL_ENTITY;
    } else {
        cc->state.velocity_mps[1] += cc->cfg.gravity_mps2 * dt;
    }

    /* 3. Horizontal movement with slope projection & stair step-up */
    cc->state.velocity_mps[0] = wx;
    cc->state.velocity_mps[2] = wz;
    if (cc->state.grounded && cc->state.on_steep_slope) {
        /* Slide downhill on steep slopes */
        cc->state.velocity_mps[0] += cc->state.ground_normal[0] * 4.5f;
        cc->state.velocity_mps[2] += cc->state.ground_normal[2] * 4.5f;
    }
    (void)sweep_move_xz(cc, physics, cc->state.velocity_mps[0] * dt, cc->state.velocity_mps[2] * dt);

    /* 4. Vertical sweep & ground snap */
    {
        float dy = cc->state.velocity_mps[1] * dt;
        float snap = cc->state.grounded ? 0.14f : 0.02f;
        float from[3], to[3];
        SageSweepHit vhit;

        memcpy(from, cc->state.position_m, sizeof(from));
        memcpy(to, cc->state.position_m, sizeof(to));
        to[1] += dy - (dy <= 0.0f ? snap : 0.0f);

        if (sage_phys_sweep_capsule(physics, cc->cfg.radius_m, cc->cfg.half_height_m,
                                    from, to, cc->cfg.collision_mask,
                                    cc->cfg.ignore_entity, &vhit) == SAGE_OK) {
            float travel = to[1] - from[1];
            cc->state.position_m[1] = from[1] + travel * vhit.fraction + (travel < 0.0f ? 0.008f : -0.008f);
            if (travel <= 0.0f) {
                float ray_to[3] = {
                    cc->state.position_m[0],
                    cc->state.position_m[1] - (cc->cfg.half_height_m + cc->cfg.radius_m + 0.25f),
                    cc->state.position_m[2]
                };
                SageRayHit rhit;
                int steep = (vhit.normal[1] < min_walkable_ny) ? 1 : 0;
                /* Avoid false steep-slope classification on sharp horizontal stair edges */
                if (steep &&
                    sage_phys_raycast_filtered(physics, cc->state.position_m, ray_to,
                                               cc->cfg.collision_mask, cc->cfg.ignore_entity,
                                               &rhit) == SAGE_OK &&
                    rhit.normal[1] >= min_walkable_ny) {
                    steep = 0;
                    memcpy(vhit.normal, rhit.normal, sizeof(float) * 3u);
                }
                cc->state.grounded = 1;
                cc->state.velocity_mps[1] = 0.0f;
                memcpy(cc->state.ground_normal, vhit.normal, sizeof(float) * 3u);
                cc->state.ground_entity = vhit.entity;
                cc->state.ground_material_tag = vhit.material_tag;
                cc->state.on_steep_slope = steep;
            } else {
                /* Hit ceiling */
                if (cc->state.velocity_mps[1] > 0.0f) cc->state.velocity_mps[1] = 0.0f;
            }
        } else {
            cc->state.position_m[1] = from[1] + dy;
            cc->state.grounded = 0;
            cc->state.on_steep_slope = 0;
            cc->state.ground_entity = SAGE_NULL_ENTITY;
            cc->state.ground_normal[0] = 0.0f;
            cc->state.ground_normal[1] = 1.0f;
            cc->state.ground_normal[2] = 0.0f;
        }
    }
}
