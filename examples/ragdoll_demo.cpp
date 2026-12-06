/*
 * SAGE M7 Skeletal Animation, IK & Active Ragdoll Demo (sage_ragdoll_demo).
 *
 * Interactive 3D humanoid walking across uneven terrain (steps + sloped ramp)
 * with 1D locomotion blend space, joint-masked upper-body wave overlay,
 * raycasted two-bone foot IK, clamped head look-at, and Active Ragdoll PD
 * balance / glancing stumble / heavy knockdown / smooth get-up under M5 sky.
 *
 * Controls:
 *   W/S/A/D or Arrows : Walk / Sprint / Turn
 *   1                 : Glancing chest push (STUMBLE -> recover)
 *   2                 : Heavy impact knockdown (LIMP -> settle -> GET_UP)
 *   3                 : Toggle upper-body masked wave overlay
 *   G / T / Esc       : Toggle ragdoll bone debug draw / ACES-AgX / Quit
 */
#include "sage/sage_anim.h"
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct RagdollDemoState {
    const char* pack_dir;
    int bench_autopilot;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;
    SagePlatform* platform;

    /* Meshes */
    SageMesh3D m_ground, m_step, m_ramp, m_unit_box, m_orb;

    /* Animation + Active Ragdoll */
    SageSkeleton skel;
    SageAnimClip clip_idle, clip_walk, clip_run, clip_wave;
    SageBlendSpace1D loco_bs;
    SageAnimStateMachine sm;
    SageRagdoll* ragdoll;
    SagePose rendered_pose;

    float char_pos[3];
    float char_yaw;
    float walk_speed;
    float phase;
    int wave_enabled;
    float sim_time;
    int bench_stage;

    int show_debug;
    SageTonemapMode tonemap;
    int prev_keys[6];
    uint64_t frames_rendered;
};

static void quat_yaw(float yaw, float out[4]) {
    float h = 0.5f * yaw;
    out[0] = 0.0f; out[1] = std::sin(h); out[2] = 0.0f; out[3] = std::cos(h);
}

static void quat_mul(const float a[4], const float b[4], float out[4]) {
    out[0] = a[3]*b[0] + a[0]*b[3] + a[1]*b[2] - a[2]*b[1];
    out[1] = a[3]*b[1] - a[0]*b[2] + a[1]*b[3] + a[2]*b[0];
    out[2] = a[3]*b[2] + a[0]*b[1] - a[1]*b[0] + a[2]*b[3];
    out[3] = a[3]*b[3] - a[0]*b[0] - a[1]*b[1] - a[2]*b[2];
}

static void quat_rot(const float q[4], const float v[3], float out[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

static void add_static_box(SageWorld* world, SagePhysicsWorld* phys,
                           float x, float y, float z,
                           float hx, float hy, float hz,
                           float pitch_rad) {
    SageEntity e = sage_ecs_entity_create(world);
    SageTransform tf;
    sage_transform_identity(&tf);
    tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
    if (std::fabs(pitch_rad) > 1e-4f) {
        tf.rotation_xyzw[0] = std::sin(pitch_rad * 0.5f);
        tf.rotation_xyzw[3] = std::cos(pitch_rad * 0.5f);
    }
    SagePhysicsBody pb = {};
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.flags = SAGE_PHYSICS_BODY_STATIC;
    pb.collision_layer = SAGE_PHYS_LAYER_STATIC;
    pb.collision_mask = SAGE_PHYS_MASK_ALL;
    pb.friction = 0.85f;
    pb.dimensions_m[0] = hx; pb.dimensions_m[1] = hy; pb.dimensions_m[2] = hz;
    (void)sage_ecs_transform_set(world, e, &tf);
    (void)sage_ecs_physics_body_set(world, e, &pb);
    (void)sage_phys_body_add(phys, e);
}

static void submit_scene(RagdollDemoState* st, SageApp* app) {
    SageWorld* world = sage_app_world(app);
    const SageRagdollState* rst = sage_ragdoll_state(st->ragdoll);

    SageCamera3D cam = sage_r3d_camera_default();
    cam.fov_y_degrees = 48.0f;
    cam.position[0] = st->char_pos[0] + 4.2f;
    cam.position[1] = st->char_pos[1] + 2.5f;
    cam.position[2] = st->char_pos[2] + 5.0f;
    cam.target[0] = rst ? rst->com_world_m[0] : st->char_pos[0];
    cam.target[1] = rst ? rst->com_world_m[1] : (st->char_pos[1] + 1.0f);
    cam.target[2] = rst ? rst->com_world_m[2] : st->char_pos[2];

    SageSunLight3D sun;
    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 18.0f;
    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = st->tonemap;
    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    /* Ground plaza */
    {
        SageTransform tf; sage_transform_identity(&tf);
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.42f; mat.base_color[1] = 0.44f; mat.base_color[2] = 0.40f;
        mat.roughness = 0.88f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_ground, &tf, &mat, 0);
    }

    /* Uneven steps for foot IK demonstration */
    for (int s = 0; s < 3; ++s) {
        SageTransform tf; sage_transform_identity(&tf);
        tf.position_m[0] = 0.0f;
        tf.position_m[1] = 0.09f * (float)(s + 1);
        tf.position_m[2] = -2.2f - (float)s * 1.15f;
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.62f; mat.base_color[1] = 0.56f; mat.base_color[2] = 0.46f;
        mat.roughness = 0.72f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_step, &tf, &mat, 1);
    }

    /* Sloped ramp */
    {
        SageTransform tf; sage_transform_identity(&tf);
        tf.position_m[0] = 2.8f; tf.position_m[1] = 0.22f; tf.position_m[2] = -2.0f;
        tf.rotation_xyzw[0] = std::sin(0.18f * 0.5f);
        tf.rotation_xyzw[3] = std::cos(0.18f * 0.5f);
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.48f; mat.base_color[1] = 0.54f; mat.base_color[2] = 0.60f;
        mat.roughness = 0.65f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_ramp, &tf, &mat, 1);
    }

    /* Orbiting look-at target orb */
    {
        SageTransform tf; sage_transform_identity(&tf);
        tf.position_m[0] = st->char_pos[0] + 1.8f * std::cos(st->sim_time * 1.1f);
        tf.position_m[1] = 1.65f + 0.25f * std::sin(st->sim_time * 2.2f);
        tf.position_m[2] = st->char_pos[2] + 1.8f * std::sin(st->sim_time * 1.1f);
        SageMaterial3D mat = sage_r3d_material_default();
        mat.base_color[0] = 0.98f; mat.base_color[1] = 0.68f; mat.base_color[2] = 0.16f;
        mat.emissive = 1.4f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_orb, &tf, &mat, 0);
    }

    /* Render articulated humanoid body segments from extracted pose + ragdoll pelvis */
    SageJointTransform globals[SAGE_ANIM_MAX_JOINTS];
    sage_anim_compute_global_transforms(&st->skel, &st->rendered_pose, globals);

    float pel_world[3] = { st->char_pos[0], st->char_pos[1] + 0.95f, st->char_pos[2] };
    SagePose dummy_out;
    sage_ragdoll_extract_pose(st->ragdoll, world, &st->rendered_pose, &dummy_out, pel_world);
    float root_rot[4];
    quat_yaw(st->char_yaw, root_rot);

    for (uint32_t i = 0u; i < st->skel.joint_count; ++i) {
        const SageJointDesc* jd = &st->skel.joints[i];
        SageTransform tf;
        sage_transform_identity(&tf);

        if (rst && rst->mode == SAGE_RAGDOLL_MODE_LIMP &&
            sage_ragdoll_bone_entity(st->ragdoll, (int32_t)i) != SAGE_NULL_ENTITY) {
            const SageTransform* bxf = sage_ecs_transform_get(
                world, sage_ragdoll_bone_entity(st->ragdoll, (int32_t)i));
            if (bxf) {
                memcpy(tf.position_m, bxf->position_m, sizeof(float) * 3u);
                memcpy(tf.rotation_xyzw, bxf->rotation_xyzw, sizeof(float) * 4u);
            }
        } else {
            float rel[3] = {
                globals[i].pos[0] - globals[0].pos[0],
                globals[i].pos[1] - globals[0].pos[1],
                globals[i].pos[2] - globals[0].pos[2]
            };
            float rrel[3];
            quat_rot(root_rot, rel, rrel);
            tf.position_m[0] = pel_world[0] + rrel[0];
            tf.position_m[1] = pel_world[1] + rrel[1];
            tf.position_m[2] = pel_world[2] + rrel[2];
            quat_mul(root_rot, globals[i].rot, tf.rotation_xyzw);
        }

        float rad = (jd->ragdoll_radius_m > 0.0f) ? jd->ragdoll_radius_m : 0.065f;
        float len = (jd->ragdoll_half_len_m > 0.0f) ? (jd->ragdoll_half_len_m * 2.0f + rad) : 0.14f;
        tf.scale[0] = rad * 2.0f;
        tf.scale[1] = len;
        tf.scale[2] = rad * 2.0f;

        SageMaterial3D mat = sage_r3d_material_default();
        if ((int32_t)i == st->skel.head_idx) {
            mat.base_color[0] = 0.92f; mat.base_color[1] = 0.78f; mat.base_color[2] = 0.66f;
        } else if ((int32_t)i == st->skel.chest_idx || (int32_t)i == st->skel.spine_idx) {
            mat.base_color[0] = 0.18f; mat.base_color[1] = 0.48f; mat.base_color[2] = 0.82f;
        } else if ((int32_t)i == st->skel.pelvis_idx) {
            mat.base_color[0] = 0.24f; mat.base_color[1] = 0.28f; mat.base_color[2] = 0.36f;
        } else {
            mat.base_color[0] = 0.78f; mat.base_color[1] = 0.34f; mat.base_color[2] = 0.24f;
        }
        mat.roughness = 0.55f;
        (void)sage_r3d_submit_mesh(st->r3d, st->m_unit_box, &tf, &mat, 1);
    }

    if (st->show_debug) {
        sage_ragdoll_debug_draw(st->ragdoll, world, st->r3d);
    }
}

extern "C" SageResult ragdoll_gpu_render(SageApp* app, SageGpuDevice*,
                                         int32_t w, int32_t h, float, void* ud) {
    RagdollDemoState* st = static_cast<RagdollDemoState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_scene(st, app);
    SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
    }
    return r;
}

extern "C" void ragdoll_ink_blit(float out_rgba[4], float fx, float fy,
                                 float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const RagdollDemoState* st = static_cast<const RagdollDemoState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.68f; out_rgba[1] = 0.78f; out_rgba[2] = 0.88f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((fx / (rx > 0.0f ? rx : 1.0f)) * (float)st->ink_w);
    int sy = (int)((1.0f - (fy / (ry > 0.0f ? ry : 1.0f))) * (float)st->ink_h);
    if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
    if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
    const uint8_t* px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
    out_rgba[0] = px[0] * (1.0f / 255.0f); out_rgba[1] = px[1] * (1.0f / 255.0f);
    out_rgba[2] = px[2] * (1.0f / 255.0f); out_rgba[3] = 1.0f;
}

extern "C" void ragdoll_frame(SageApp* app, float dt, void* ud) {
    RagdollDemoState* st = static_cast<RagdollDemoState*>(ud);
    const SageInput* in = sage_app_input(app);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);

    st->sim_time += dt;
    float wish_speed = 0.0f;
    float turn = 0.0f;

    if (st->bench_autopilot) {
        wish_speed = 1.6f;
        if (st->bench_stage == 0 && st->sim_time > 0.65f) {
            float imp[3] = { 65.0f, 5.0f, 10.0f };
            (void)sage_ragdoll_apply_impact(st->ragdoll, phys, st->skel.chest_idx, imp, NULL);
            st->bench_stage = 1;
        } else if (st->bench_stage == 1 && st->sim_time > 1.75f) {
            float imp[3] = { 230.0f, 25.0f, 100.0f };
            (void)sage_ragdoll_apply_impact(st->ragdoll, phys, st->skel.chest_idx, imp, NULL);
            st->bench_stage = 2;
        }
    } else if (in) {
        if (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP)) wish_speed = 2.2f;
        if (sage_input_key_down(in, SAGE_KEY_LSHIFT)) wish_speed *= 1.8f;
        if (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT)) turn += 1.6f;
        if (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT)) turn -= 1.6f;

        int k1 = sage_input_key_down(in, SAGE_KEY_1);
        if (k1 && !st->prev_keys[0]) {
            float imp[3] = { 68.0f, 6.0f, 15.0f };
            (void)sage_ragdoll_apply_impact(st->ragdoll, phys, st->skel.chest_idx, imp, NULL);
            std::printf("Applied glancing impact -> %s\n",
                        sage_ragdoll_mode_name(sage_ragdoll_state(st->ragdoll)->mode));
        }
        st->prev_keys[0] = k1;

        int k2 = sage_input_key_down(in, SAGE_KEY_2);
        if (k2 && !st->prev_keys[1]) {
            float imp[3] = { 235.0f, 25.0f, 110.0f };
            (void)sage_ragdoll_apply_impact(st->ragdoll, phys, st->skel.chest_idx, imp, NULL);
            std::printf("Applied heavy knockdown -> %s\n",
                        sage_ragdoll_mode_name(sage_ragdoll_state(st->ragdoll)->mode));
        }
        st->prev_keys[1] = k2;

        int k3 = sage_input_key_down(in, SAGE_KEY_3);
        if (k3 && !st->prev_keys[2]) {
            st->wave_enabled = !st->wave_enabled;
            uint64_t mask = (1ULL << st->skel.r_shoulder_idx) |
                            (1ULL << st->skel.r_elbow_idx) |
                            (1ULL << st->skel.r_hand_idx);
            sage_anim_sm_set_overlay(&st->sm, st->wave_enabled ? &st->clip_wave : NULL,
                                     st->wave_enabled ? 1.0f : 0.0f, mask);
        }
        st->prev_keys[2] = k3;

        int kg = sage_input_key_down(in, SAGE_KEY_G);
        if (kg && !st->prev_keys[3]) st->show_debug = !st->show_debug;
        st->prev_keys[3] = kg;

        int kt = sage_input_key_down(in, SAGE_KEY_T);
        if (kt && !st->prev_keys[4]) {
            st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        }
        st->prev_keys[4] = kt;
    }

    st->walk_speed += (wish_speed - st->walk_speed) * (dt * 6.0f > 1.0f ? 1.0f : dt * 6.0f);
    st->char_yaw += turn * dt;

    /* Advance locomotion only while standing/stumbling */
    const SageRagdollState* rst = sage_ragdoll_state(st->ragdoll);
    if (rst && (rst->mode == SAGE_RAGDOLL_MODE_ACTIVE || rst->mode == SAGE_RAGDOLL_MODE_STUMBLE)) {
        st->char_pos[0] += std::sin(st->char_yaw) * st->walk_speed * dt;
        st->char_pos[2] -= std::cos(st->char_yaw) * st->walk_speed * dt;
        if (st->char_pos[2] < -7.0f) st->char_pos[2] = 2.0f;
    }
    st->phase += dt * (0.85f + st->walk_speed * 0.42f);
    st->phase -= std::floor(st->phase);

    /* Sample 1D locomotion blend space + optional masked wave overlay */
    SagePose anim_pose;
    sage_anim_blend1d_sample(&st->loco_bs, &st->skel, st->walk_speed, st->phase, &anim_pose);
    if (st->wave_enabled) {
        SagePose wave_pose;
        sage_anim_pose_from_bind(&st->skel, &wave_pose);
        sage_anim_clip_sample(&st->clip_wave, st->sim_time, 1, &wave_pose);
        uint64_t mask = (1ULL << st->skel.r_shoulder_idx) |
                        (1ULL << st->skel.r_elbow_idx) |
                        (1ULL << st->skel.r_hand_idx);
        sage_anim_pose_blend_masked(&anim_pose, &wave_pose, 1.0f, mask, &anim_pose);
    }

    float root_rot[4];
    quat_yaw(st->char_yaw, root_rot);

    /* Uneven-terrain raycast foot IK + orbiting look-at */
    float pelvis_off_y = 0.0f;
    sage_anim_solve_foot_ik(&st->skel, &anim_pose, st->char_pos, root_rot, phys,
                            SAGE_PHYS_LAYER_STATIC, SAGE_NULL_ENTITY, &pelvis_off_y);
    float look_target[3] = {
        st->char_pos[0] + 1.8f * std::cos(st->sim_time * 1.1f),
        1.65f + 0.25f * std::sin(st->sim_time * 2.2f),
        st->char_pos[2] + 1.8f * std::sin(st->sim_time * 1.1f)
    };
    sage_anim_solve_look_at(&st->skel, &anim_pose, st->char_pos, root_rot,
                            st->skel.head_idx, look_target, 0.85f, 0.85f);

    sage_ragdoll_update(st->ragdoll, world, phys, &anim_pose, st->char_pos, root_rot, dt);
    sage_ragdoll_extract_pose(st->ragdoll, world, &anim_pose, &st->rendered_pose, NULL);
    sage_sky_update(st->sky, dt);

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_scene(st, app);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult ragdoll_init(SageApp* app, void* ud) {
    RagdollDemoState* st = static_cast<RagdollDemoState*>(ud);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageGpuDevice* gpu = sage_app_gpu(app);

    st->platform = sage_app_platform(app);
    st->show_debug = 1;
    st->tonemap = SAGE_TONEMAP_ACES;

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 10.5f;
    scfg.initial_preset = SAGE_WEATHER_PARTLY_CLOUDY;
    st->sky = sage_sky_create(&scfg, NULL);

    static const char* kNames[12] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag",
        "shaders/sky_vol.vert",    "shaders/sky_vol.frag",
        "shaders/sky_comp.vert",   "shaders/sky_comp.frag"
    };
    SageRender3DShaders sh = {};
    SageShaderAssetView* dst[12] = {
        &sh.shadow_vs,  &sh.shadow_fs,  &sh.pbr_vs,      &sh.pbr_fs,
        &sh.debug_vs,   &sh.debug_fs,   &sh.post_vs,     &sh.post_fs,
        &sh.sky_vol_vs, &sh.sky_vol_fs, &sh.sky_comp_vs, &sh.sky_comp_fs
    };
    for (int i = 0; i < 12; ++i) {
        SageAssetHandle h = 0u;
        if (sage_asset_load(st->assets, kNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) return SAGE_ERR_NOT_FOUND;
    }

    /* Static uneven terrain colliders: ground + 3 steps + sloped ramp */
    add_static_box(world, phys, 0.0f, -0.5f, 0.0f, 30.0f, 0.5f, 30.0f, 0.0f);
    for (int s = 0; s < 3; ++s) {
        float h = 0.09f * (float)(s + 1);
        add_static_box(world, phys, 0.0f, h, -2.2f - (float)s * 1.15f, 1.5f, h, 0.55f, 0.0f);
    }
    add_static_box(world, phys, 2.8f, 0.22f, -2.0f, 1.4f, 0.12f, 2.5f, 0.18f);

    /* Skeleton, compressed SAGEANM1 clips, blend space & Active Ragdoll */
    sage_anim_skeleton_build_humanoid(&st->skel);
    if (sage_anim_generate_humanoid_clip(&st->skel, SAGE_CLIP_IDLE, NULL, &st->clip_idle) != SAGE_OK ||
        sage_anim_generate_humanoid_clip(&st->skel, SAGE_CLIP_WALK, NULL, &st->clip_walk) != SAGE_OK ||
        sage_anim_generate_humanoid_clip(&st->skel, SAGE_CLIP_RUN, NULL, &st->clip_run) != SAGE_OK ||
        sage_anim_generate_humanoid_clip(&st->skel, SAGE_CLIP_WAVE_UPPER, NULL, &st->clip_wave) != SAGE_OK) {
        return SAGE_ERR_NOMEM;
    }
    sage_anim_blend1d_add(&st->loco_bs, &st->clip_idle, 0.0f);
    sage_anim_blend1d_add(&st->loco_bs, &st->clip_walk, 1.6f);
    sage_anim_blend1d_add(&st->loco_bs, &st->clip_run, 4.0f);
    sage_anim_sm_init(&st->sm);
    sage_anim_sm_add_state(&st->sm, &st->clip_walk, 1);
    sage_anim_pose_from_bind(&st->skel, &st->rendered_pose);

    SageRagdollConfig rcfg = sage_ragdoll_config_default();
    st->ragdoll = sage_ragdoll_create(&st->skel, world, phys, st->char_pos, &rcfg, NULL);
    if (!st->ragdoll) return SAGE_ERR_NOMEM;

    int32_t out_w = 960, out_h = 540; float scale = 1.0f;
    sage_platform_output_size(st->platform, &out_w, &out_h, &scale);
    SageRender3DConfig rcfg3 = sage_r3d_config_default();
    rcfg3.width = out_w > 0 ? out_w : 960; rcfg3.height = out_h > 0 ? out_h : 540;
    rcfg3.shadow_map_size = 1024; rcfg3.enable_shadows = 1; rcfg3.enable_hdr_post = 1;

    SageGpuDevice* r3d_gpu = gpu;
    if (!r3d_gpu) {
        SageGpuDeviceConfig icfg = sage_gpu_device_config_default();
        icfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        icfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        icfg.surface_width = 480; icfg.surface_height = 270;
        st->ink_gpu = sage_gpu_device_create(&icfg);
        r3d_gpu = st->ink_gpu;
        rcfg3.width = 480; rcfg3.height = 270; rcfg3.use_swapchain = 0;
        st->ink_w = 480; st->ink_h = 270;
        st->ink_readback = static_cast<uint8_t*>(sage_alloc(NULL, (size_t)480 * 270u * 4u));
    } else {
        rcfg3.use_swapchain = 1;
    }

    st->r3d = sage_r3d_create(r3d_gpu, &rcfg3, &sh, NULL);
    if (!st->r3d) return SAGE_ERR_RENDER;
    sage_r3d_set_sky(st->r3d, st->sky);

    if (sage_r3d_mesh_create_plane(st->r3d, 60.0f, 60.0f, &st->m_ground) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 3.0f, 0.18f, 1.1f, &st->m_step) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 2.8f, 0.24f, 5.0f, &st->m_ramp) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->m_unit_box) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 0.22f, 0.22f, 0.22f, &st->m_orb) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    if (gpu) sage_app_set_gpu_render(app, ragdoll_gpu_render, st);
    else (void)sage_renderer_set_shader(sage_app_renderer(app), ragdoll_ink_blit, st);
    return SAGE_OK;
}

extern "C" void ragdoll_shutdown(SageApp* app, void* ud) {
    RagdollDemoState* st = static_cast<RagdollDemoState*>(ud);
    if (st->r3d && st->ragdoll) {
        SageRender3DStats stats;
        const SageRagdollState* rst = sage_ragdoll_state(st->ragdoll);
        sage_r3d_get_stats(st->r3d, &stats);
        std::printf("M7 Ragdoll Summary: frames=%llu, mode=%s, stumbles=%u, knockdowns=%u, "
                    "recoveries=%u, VRAM=%.2f/%.0f MiB, GPU=%.2f ms\n",
                    (unsigned long long)st->frames_rendered,
                    sage_ragdoll_mode_name(rst->mode),
                    rst->stumble_count, rst->knockdown_count, rst->recovery_count,
                    (double)stats.vram_used_bytes / (1024.0 * 1024.0),
                    (double)stats.vram_budget_bytes / (1024.0 * 1024.0),
                    stats.gpu_time_ms);
    }
    sage_ragdoll_destroy(st->ragdoll, sage_app_world(app), sage_app_physics(app));
    sage_anim_clip_destroy(&st->clip_idle);
    sage_anim_clip_destroy(&st->clip_walk);
    sage_anim_clip_destroy(&st->clip_run);
    sage_anim_clip_destroy(&st->clip_wave);
    sage_r3d_destroy(st->r3d);
    sage_sky_destroy(st->sky);
    sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_asset_manager_destroy(st->assets);
}

} /* namespace */

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;
#ifdef SAGE_DEFAULT_PACK_DIR
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
#else
    const char* pack_dir = ".";
#endif

    app_cfg.ecs.max_entities = 128u;
    app_cfg.physics.gravity_mps2[1] = -9.81f;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) app_cfg.vsync = SAGE_VSYNC_OFF;
        else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* v = argv[i] + 10;
            if (std::strcmp(v, "vulkan") == 0 || std::strcmp(v, "vk") == 0) requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            else if (std::strcmp(v, "gl") == 0 || std::strcmp(v, "gles") == 0) requested_gpu = SAGE_GPU_BACKEND_GL;
            else if (std::strcmp(v, "ink") == 0) requested_gpu = SAGE_GPU_BACKEND_INK;
            else if (std::strcmp(v, "auto") == 0) requested_gpu = SAGE_GPU_BACKEND_AUTO;
            else return 1;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) pack_dir = argv[i] + 11;
        else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) app_cfg.bench_seconds = std::atof(argv[i] + 16);
    }

    SageGpuBackend try_order[3];
    int try_count = 0;
    if (requested_gpu == SAGE_GPU_BACKEND_AUTO) {
        try_order[try_count++] = SAGE_GPU_BACKEND_VULKAN;
        try_order[try_count++] = SAGE_GPU_BACKEND_GL;
        try_order[try_count++] = SAGE_GPU_BACKEND_INK;
    } else {
        try_order[try_count++] = requested_gpu;
    }

    SageApp* app = NULL;
    char title_buf[128];
    for (int t = 0; t < try_count && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf), "SAGE M7 · %s + %s (Active Ragdoll & IK)",
                      sage_gpu_backend_name(cand), sage_phys_backend_name());
        app_cfg.title = title_buf;
        SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
        sdl_cfg.title = app_cfg.title; sdl_cfg.width = app_cfg.width;
        sdl_cfg.height = app_cfg.height; sdl_cfg.vsync = app_cfg.vsync;
        if (cand == SAGE_GPU_BACKEND_VULKAN) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
            app_cfg.enable_gpu = 1; app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else if (cand == SAGE_GPU_BACKEND_GL) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            app_cfg.enable_gpu = 1; app_cfg.gpu_backend = SAGE_GPU_BACKEND_GL;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
            app_cfg.enable_gpu = 0; app_cfg.gpu_backend = SAGE_GPU_BACKEND_INK;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        }
        SagePlatform* plat = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!plat) continue;
        app = sage_app_create(plat, &app_cfg, NULL);
        if (!app) { sage_platform_destroy(plat); continue; }
    }
    if (!app) return 1;

    std::printf("Build: %s\n", sage_build_id_string());
    std::printf("Controls: WASD walk, 1 glancing stumble, 2 heavy knockdown, 3 wave overlay, G debug, T ACES/AgX\n");

    RagdollDemoState state = {};
    state.pack_dir = pack_dir;
    state.bench_autopilot = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    const SageResult r = sage_app_run(app, ragdoll_init, ragdoll_frame, ragdoll_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
