/*
 * SAGE M7 Skeletal Animation, SAGEANM1 Compression, Blend Spaces,
 * State Machine, Analytical Two-Bone IK & Look-At (pure C99).
 */
#include "sage/sage_anim.h"

#include <math.h>
#include <string.h>

#define SAGE_ANIM_PI 3.14159265358979323846f
#define SAGE_ANIM_TAU (2.0f * SAGE_ANIM_PI)
#define SAGE_ANIM_SQRT2_INV 0.70710678118654752440f

static float clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

static float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static void v3_add(const float a[3], const float b[3], float o[3]) {
    o[0] = a[0] + b[0]; o[1] = a[1] + b[1]; o[2] = a[2] + b[2];
}

static void v3_sub(const float a[3], const float b[3], float o[3]) {
    o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2];
}

static float v3_dot(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void v3_cross(const float a[3], const float b[3], float o[3]) {
    float x = a[1] * b[2] - a[2] * b[1];
    float y = a[2] * b[0] - a[0] * b[2];
    float z = a[0] * b[1] - a[1] * b[0];
    o[0] = x; o[1] = y; o[2] = z;
}

static float v3_len(const float a[3]) {
    return sqrtf(v3_dot(a, a));
}

static void v3_norm(float a[3]) {
    float l = v3_len(a);
    if (l > 1e-6f) { a[0] /= l; a[1] /= l; a[2] /= l; }
}

static void q_identity(float q[4]) {
    q[0] = 0.0f; q[1] = 0.0f; q[2] = 0.0f; q[3] = 1.0f;
}

static void q_norm(float q[4]) {
    float l = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    if (l > 1e-6f) { q[0] /= l; q[1] /= l; q[2] /= l; q[3] /= l; }
    else q_identity(q);
}

static void q_conj(const float q[4], float o[4]) {
    o[0] = -q[0]; o[1] = -q[1]; o[2] = -q[2]; o[3] = q[3];
}

static void q_mul(const float a[4], const float b[4], float o[4]) {
    float x = a[3]*b[0] + a[0]*b[3] + a[1]*b[2] - a[2]*b[1];
    float y = a[3]*b[1] - a[0]*b[2] + a[1]*b[3] + a[2]*b[0];
    float z = a[3]*b[2] + a[0]*b[1] - a[1]*b[0] + a[2]*b[3];
    float w = a[3]*b[3] - a[0]*b[0] - a[1]*b[1] - a[2]*b[2];
    o[0] = x; o[1] = y; o[2] = z; o[3] = w;
}

static void q_rot(const float q[4], const float v[3], float o[3]) {
    float tx = 2.0f * (q[1]*v[2] - q[2]*v[1]);
    float ty = 2.0f * (q[2]*v[0] - q[0]*v[2]);
    float tz = 2.0f * (q[0]*v[1] - q[1]*v[0]);
    o[0] = v[0] + q[3]*tx + (q[1]*tz - q[2]*ty);
    o[1] = v[1] + q[3]*ty + (q[2]*tx - q[0]*tz);
    o[2] = v[2] + q[3]*tz + (q[0]*ty - q[1]*tx);
}

static void q_from_axis_angle(const float axis[3], float angle, float o[4]) {
    float half = angle * 0.5f;
    float s = sinf(half);
    float a[3] = { axis[0], axis[1], axis[2] };
    v3_norm(a);
    o[0] = a[0] * s; o[1] = a[1] * s; o[2] = a[2] * s; o[3] = cosf(half);
    q_norm(o);
}

static void q_from_to(const float from_u[3], const float to_u[3], float o[4]) {
    float d = clampf(v3_dot(from_u, to_u), -1.0f, 1.0f);
    if (d > 0.9999f) { q_identity(o); return; }
    if (d < -0.9999f) {
        float ortho[3] = { 1.0f, 0.0f, 0.0f };
        if (fabsf(from_u[0]) > 0.8f) { ortho[0] = 0.0f; ortho[1] = 1.0f; }
        float ax[3];
        v3_cross(from_u, ortho, ax);
        q_from_axis_angle(ax, SAGE_ANIM_PI, o);
        return;
    }
    {
        float c[3];
        v3_cross(from_u, to_u, c);
        o[0] = c[0]; o[1] = c[1]; o[2] = c[2]; o[3] = 1.0f + d;
        q_norm(o);
    }
}

static void q_slerp(const float a[4], const float b[4], float t, float o[4]) {
    float dot = a[0]*b[0] + a[1]*b[1] + a[2]*b[2] + a[3]*b[3];
    float b2[4] = { b[0], b[1], b[2], b[3] };
    if (dot < 0.0f) {
        dot = -dot;
        b2[0] = -b2[0]; b2[1] = -b2[1]; b2[2] = -b2[2]; b2[3] = -b2[3];
    }
    if (dot > 0.9995f) {
        o[0] = lerpf(a[0], b2[0], t); o[1] = lerpf(a[1], b2[1], t);
        o[2] = lerpf(a[2], b2[2], t); o[3] = lerpf(a[3], b2[3], t);
        q_norm(o);
        return;
    }
    {
        float theta = acosf(clampf(dot, -1.0f, 1.0f));
        float sn = sinf(theta);
        float w0 = sinf((1.0f - t) * theta) / sn;
        float w1 = sinf(t * theta) / sn;
        o[0] = a[0]*w0 + b2[0]*w1; o[1] = a[1]*w0 + b2[1]*w1;
        o[2] = a[2]*w0 + b2[2]*w1; o[3] = a[3]*w0 + b2[3]*w1;
        q_norm(o);
    }
}

static void jt_compose(const SageJointTransform* parent,
                       const SageJointTransform* local,
                       SageJointTransform* out) {
    float sp[3] = {
        local->pos[0] * parent->scale[0],
        local->pos[1] * parent->scale[1],
        local->pos[2] * parent->scale[2]
    };
    float rp[3];
    q_rot(parent->rot, sp, rp);
    out->pos[0] = parent->pos[0] + rp[0];
    out->pos[1] = parent->pos[1] + rp[1];
    out->pos[2] = parent->pos[2] + rp[2];
    q_mul(parent->rot, local->rot, out->rot);
    q_norm(out->rot);
    out->scale[0] = parent->scale[0] * local->scale[0];
    out->scale[1] = parent->scale[1] * local->scale[1];
    out->scale[2] = parent->scale[2] * local->scale[2];
}

static void jt_to_mat4(const SageJointTransform* jt, SageMat4* m) {
    float x = jt->rot[0], y = jt->rot[1], z = jt->rot[2], w = jt->rot[3];
    float xx = x*x, yy = y*y, zz = z*z;
    float xy = x*y, xz = x*z, yz = y*z;
    float wx = w*x, wy = w*y, wz = w*z;
    float sx = jt->scale[0], sy = jt->scale[1], sz = jt->scale[2];

    m->m[0]  = (1.0f - 2.0f*(yy + zz)) * sx;
    m->m[1]  = (2.0f*(xy + wz)) * sx;
    m->m[2]  = (2.0f*(xz - wy)) * sx;
    m->m[3]  = 0.0f;

    m->m[4]  = (2.0f*(xy - wz)) * sy;
    m->m[5]  = (1.0f - 2.0f*(xx + zz)) * sy;
    m->m[6]  = (2.0f*(yz + wx)) * sy;
    m->m[7]  = 0.0f;

    m->m[8]  = (2.0f*(xz + wy)) * sz;
    m->m[9]  = (2.0f*(yz - wx)) * sz;
    m->m[10] = (1.0f - 2.0f*(xx + yy)) * sz;
    m->m[11] = 0.0f;

    m->m[12] = jt->pos[0];
    m->m[13] = jt->pos[1];
    m->m[14] = jt->pos[2];
    m->m[15] = 1.0f;
}

static void jt_inverse(const SageJointTransform* jt, SageJointTransform* out) {
    float inv_q[4];
    float neg_p[3] = { -jt->pos[0], -jt->pos[1], -jt->pos[2] };
    float rp[3];
    q_conj(jt->rot, inv_q);
    out->scale[0] = fabsf(jt->scale[0]) > 1e-5f ? (1.0f / jt->scale[0]) : 1.0f;
    out->scale[1] = fabsf(jt->scale[1]) > 1e-5f ? (1.0f / jt->scale[1]) : 1.0f;
    out->scale[2] = fabsf(jt->scale[2]) > 1e-5f ? (1.0f / jt->scale[2]) : 1.0f;
    q_rot(inv_q, neg_p, rp);
    out->pos[0] = rp[0] * out->scale[0];
    out->pos[1] = rp[1] * out->scale[1];
    out->pos[2] = rp[2] * out->scale[2];
    memcpy(out->rot, inv_q, sizeof(float) * 4u);
}

/* =========================================================================
 * Skeleton & Skinning
 * =========================================================================*/
static void add_joint(SageSkeleton* skel, const char* name, int32_t parent,
                      float x, float y, float z,
                      float r_rad, float r_hlen, float r_mass,
                      float cone_lim, float twist_lim, int32_t is_hinge) {
    uint32_t idx = skel->joint_count++;
    SageJointDesc* j = &skel->joints[idx];
    memset(j, 0, sizeof(*j));
    strncpy(j->name, name, sizeof(j->name) - 1u);
    j->parent_index = parent;
    j->bind_pos[0] = x; j->bind_pos[1] = y; j->bind_pos[2] = z;
    q_identity(j->bind_rot);
    j->bind_scale[0] = j->bind_scale[1] = j->bind_scale[2] = 1.0f;
    j->ragdoll_radius_m = r_rad;
    j->ragdoll_half_len_m = r_hlen;
    j->ragdoll_mass_kg = r_mass;
    j->cone_limit_rad = cone_lim;
    j->twist_limit_rad = twist_lim;
    j->is_hinge_joint = is_hinge;
}

void sage_anim_skeleton_compute_inverse_binds(SageSkeleton* skel) {
    SagePose bind;
    SageJointTransform glob[SAGE_ANIM_MAX_JOINTS];
    uint32_t i;
    if (!skel) return;
    sage_anim_pose_from_bind(skel, &bind);
    sage_anim_compute_global_transforms(skel, &bind, glob);
    for (i = 0u; i < skel->joint_count; ++i) {
        SageJointTransform inv;
        jt_inverse(&glob[i], &inv);
        jt_to_mat4(&inv, &skel->joints[i].inverse_bind);
    }
}

void sage_anim_skeleton_build_humanoid(SageSkeleton* out_skel) {
    if (!out_skel) return;
    memset(out_skel, 0, sizeof(*out_skel));
    /* 16-joint 1.80m humanoid (+Y up, -Z forward) */
    add_joint(out_skel, "pelvis",     -1,  0.00f,  0.96f, 0.00f, 0.14f, 0.08f, 16.0f, 0.00f, 0.00f, 0); /* 0 */
    add_joint(out_skel, "spine",       0,  0.00f,  0.18f, 0.00f, 0.13f, 0.10f, 12.0f, 0.40f, 0.35f, 0); /* 1 */
    add_joint(out_skel, "chest",       1,  0.00f,  0.22f, 0.00f, 0.15f, 0.11f, 14.0f, 0.42f, 0.38f, 0); /* 2 */
    add_joint(out_skel, "head",        2,  0.00f,  0.26f, 0.00f, 0.12f, 0.06f,  5.0f, 0.65f, 0.70f, 0); /* 3 */

    add_joint(out_skel, "l_hip",       0, -0.11f, -0.06f, 0.00f, 0.085f, 0.17f, 8.5f, 0.95f, 0.45f, 0); /* 4 */
    add_joint(out_skel, "l_knee",      4,  0.00f, -0.44f, 0.00f, 0.070f, 0.17f, 5.5f, 1.35f, 0.10f, 1); /* 5 */
    add_joint(out_skel, "l_foot",      5,  0.00f, -0.44f, 0.00f, 0.000f, 0.00f, 0.0f, 0.00f, 0.00f, 0); /* 6 */

    add_joint(out_skel, "r_hip",       0,  0.11f, -0.06f, 0.00f, 0.085f, 0.17f, 8.5f, 0.95f, 0.45f, 0); /* 7 */
    add_joint(out_skel, "r_knee",      7,  0.00f, -0.44f, 0.00f, 0.070f, 0.17f, 5.5f, 1.35f, 0.10f, 1); /* 8 */
    add_joint(out_skel, "r_foot",      8,  0.00f, -0.44f, 0.00f, 0.000f, 0.00f, 0.0f, 0.00f, 0.00f, 0); /* 9 */

    add_joint(out_skel, "l_shoulder",  2, -0.22f,  0.12f, 0.00f, 0.065f, 0.13f, 3.2f, 1.25f, 0.65f, 0); /* 10 */
    add_joint(out_skel, "l_elbow",    10,  0.00f, -0.30f, 0.00f, 0.055f, 0.12f, 2.2f, 1.40f, 0.15f, 1); /* 11 */
    add_joint(out_skel, "l_hand",     11,  0.00f, -0.28f, 0.00f, 0.000f, 0.00f, 0.0f, 0.00f, 0.00f, 0); /* 12 */

    add_joint(out_skel, "r_shoulder",  2,  0.22f,  0.12f, 0.00f, 0.065f, 0.13f, 3.2f, 1.25f, 0.65f, 0); /* 13 */
    add_joint(out_skel, "r_elbow",    13,  0.00f, -0.30f, 0.00f, 0.055f, 0.12f, 2.2f, 1.40f, 0.15f, 1); /* 14 */
    add_joint(out_skel, "r_hand",     14,  0.00f, -0.28f, 0.00f, 0.000f, 0.00f, 0.0f, 0.00f, 0.00f, 0); /* 15 */

    out_skel->pelvis_idx = 0; out_skel->spine_idx = 1; out_skel->chest_idx = 2; out_skel->head_idx = 3;
    out_skel->l_hip_idx = 4;  out_skel->l_knee_idx = 5; out_skel->l_foot_idx = 6;
    out_skel->r_hip_idx = 7;  out_skel->r_knee_idx = 8; out_skel->r_foot_idx = 9;
    out_skel->l_shoulder_idx = 10; out_skel->l_elbow_idx = 11; out_skel->l_hand_idx = 12;
    out_skel->r_shoulder_idx = 13; out_skel->r_elbow_idx = 14; out_skel->r_hand_idx = 15;

    sage_anim_skeleton_compute_inverse_binds(out_skel);
}

void sage_anim_pose_from_bind(const SageSkeleton* skel, SagePose* out_pose) {
    uint32_t i;
    if (!skel || !out_pose) return;
    out_pose->joint_count = skel->joint_count;
    for (i = 0u; i < skel->joint_count; ++i) {
        memcpy(out_pose->local[i].pos, skel->joints[i].bind_pos, sizeof(float) * 3u);
        memcpy(out_pose->local[i].rot, skel->joints[i].bind_rot, sizeof(float) * 4u);
        memcpy(out_pose->local[i].scale, skel->joints[i].bind_scale, sizeof(float) * 3u);
    }
}

void sage_anim_pose_blend(const SagePose* a, const SagePose* b, float t, SagePose* out) {
    sage_anim_pose_blend_masked(a, b, t, ~0ULL, out);
}

void sage_anim_pose_blend_masked(const SagePose* base,
                                 const SagePose* overlay,
                                 float weight,
                                 uint64_t joint_mask,
                                 SagePose* out) {
    uint32_t i, n;
    float w = clampf(weight, 0.0f, 1.0f);
    if (!base || !overlay || !out) return;
    n = base->joint_count < overlay->joint_count ? base->joint_count : overlay->joint_count;
    out->joint_count = n;
    for (i = 0u; i < n; ++i) {
        if ((joint_mask & (1ULL << i)) == 0ULL || w <= 1e-5f) {
            out->local[i] = base->local[i];
            continue;
        }
        out->local[i].pos[0] = lerpf(base->local[i].pos[0], overlay->local[i].pos[0], w);
        out->local[i].pos[1] = lerpf(base->local[i].pos[1], overlay->local[i].pos[1], w);
        out->local[i].pos[2] = lerpf(base->local[i].pos[2], overlay->local[i].pos[2], w);
        q_slerp(base->local[i].rot, overlay->local[i].rot, w, out->local[i].rot);
        out->local[i].scale[0] = lerpf(base->local[i].scale[0], overlay->local[i].scale[0], w);
        out->local[i].scale[1] = lerpf(base->local[i].scale[1], overlay->local[i].scale[1], w);
        out->local[i].scale[2] = lerpf(base->local[i].scale[2], overlay->local[i].scale[2], w);
    }
}

void sage_anim_compute_global_transforms(const SageSkeleton* skel,
                                         const SagePose* pose,
                                         SageJointTransform out_global[SAGE_ANIM_MAX_JOINTS]) {
    uint32_t i;
    if (!skel || !pose || !out_global) return;
    for (i = 0u; i < skel->joint_count; ++i) {
        int32_t p = skel->joints[i].parent_index;
        if (p < 0 || (uint32_t)p >= i) {
            out_global[i] = pose->local[i];
        } else {
            jt_compose(&out_global[p], &pose->local[i], &out_global[i]);
        }
    }
}

void sage_anim_compute_skin_matrices(const SageSkeleton* skel,
                                     const SagePose* pose,
                                     SageMat4 out_skin[SAGE_ANIM_MAX_JOINTS]) {
    SageJointTransform glob[SAGE_ANIM_MAX_JOINTS];
    uint32_t i;
    if (!skel || !pose || !out_skin) return;
    sage_anim_compute_global_transforms(skel, pose, glob);
    for (i = 0u; i < skel->joint_count; ++i) {
        SageMat4 gm;
        jt_to_mat4(&glob[i], &gm);
        sage_mat4_mul(&gm, &skel->joints[i].inverse_bind, &out_skin[i]);
    }
}

void sage_anim_skin_vertices(const SageSkinnedVertex* src,
                             uint32_t vertex_count,
                             const SageMat4* skin_matrices,
                             uint32_t joint_count,
                             SageMeshVertex* dst) {
    uint32_t v;
    if (!src || !skin_matrices || !dst || joint_count == 0u) return;
    for (v = 0u; v < vertex_count; ++v) {
        float px = 0.0f, py = 0.0f, pz = 0.0f;
        float nx = 0.0f, ny = 0.0f, nz = 0.0f;
        const float* sp = src[v].position;
        const float* sn = src[v].normal;
        int k;
        for (k = 0; k < 4; ++k) {
            float w = src[v].weights[k];
            uint32_t ji = src[v].joints[k];
            const float* m;
            if (w <= 1e-6f || ji >= joint_count) continue;
            m = skin_matrices[ji].m;
            px += w * (m[0]*sp[0] + m[4]*sp[1] + m[8]*sp[2]  + m[12]);
            py += w * (m[1]*sp[0] + m[5]*sp[1] + m[9]*sp[2]  + m[13]);
            pz += w * (m[2]*sp[0] + m[6]*sp[1] + m[10]*sp[2] + m[14]);
            nx += w * (m[0]*sn[0] + m[4]*sn[1] + m[8]*sn[2]);
            ny += w * (m[1]*sn[0] + m[5]*sn[1] + m[9]*sn[2]);
            nz += w * (m[2]*sn[0] + m[6]*sn[1] + m[10]*sn[2]);
        }
        {
            float n[3] = { nx, ny, nz };
            v3_norm(n);
            dst[v].position[0] = px; dst[v].position[1] = py; dst[v].position[2] = pz;
            dst[v].normal[0] = n[0]; dst[v].normal[1] = n[1]; dst[v].normal[2] = n[2];
            dst[v].uv[0] = src[v].uv[0]; dst[v].uv[1] = src[v].uv[1];
        }
    }
}

/* =========================================================================
 * SAGEANM1 Smallest-3 16-bit Quaternion & 16-bit Range Translation Codec
 * =========================================================================*/
typedef struct QuantQuat {
    int16_t c[3];
    uint16_t largest_idx; /* 0..3 */
} QuantQuat;

typedef struct QuantVec3 {
    uint16_t v[3];
} QuantVec3;

static void encode_quat_s3(const float q_in[4], QuantQuat* out) {
    float q[4] = { q_in[0], q_in[1], q_in[2], q_in[3] };
    int best = 0, i, k = 0;
    float best_abs;
    q_norm(q);
    best_abs = fabsf(q[0]);
    for (i = 1; i < 4; ++i) {
        if (fabsf(q[i]) > best_abs) { best_abs = fabsf(q[i]); best = i; }
    }
    if (q[best] < 0.0f) {
        q[0] = -q[0]; q[1] = -q[1]; q[2] = -q[2]; q[3] = -q[3];
    }
    out->largest_idx = (uint16_t)best;
    for (i = 0; i < 4; ++i) {
        float scaled;
        if (i == best) continue;
        scaled = clampf(q[i] / SAGE_ANIM_SQRT2_INV, -1.0f, 1.0f);
        out->c[k++] = (int16_t)(scaled * 32767.0f);
    }
}

static void decode_quat_s3(const QuantQuat* in, float out[4]) {
    int best = (int)(in->largest_idx & 3u);
    int i, k = 0;
    float sum_sq = 0.0f;
    for (i = 0; i < 4; ++i) {
        if (i == best) continue;
        out[i] = ((float)in->c[k++] / 32767.0f) * SAGE_ANIM_SQRT2_INV;
        sum_sq += out[i] * out[i];
    }
    out[best] = sqrtf(fmaxf(0.0f, 1.0f - sum_sq));
    q_norm(out);
}

static void encode_pos16(const float p[3], const float mn[3], const float mx[3], QuantVec3* out) {
    int k;
    for (k = 0; k < 3; ++k) {
        float span = mx[k] - mn[k];
        float u = span > 1e-6f ? clampf((p[k] - mn[k]) / span, 0.0f, 1.0f) : 0.0f;
        out->v[k] = (uint16_t)(u * 65535.0f + 0.5f);
    }
}

static void decode_pos16(const QuantVec3* in, const float mn[3], const float mx[3], float out[3]) {
    int k;
    for (k = 0; k < 3; ++k) {
        float u = (float)in->v[k] / 65535.0f;
        out[k] = lerpf(mn[k], mx[k], u);
    }
}

SageResult sage_anim_clip_compress(float sample_rate_hz,
                                   uint32_t frame_count,
                                   const SageRawAnimChannel* channels,
                                   uint32_t channel_count,
                                   int32_t has_root_motion,
                                   const SageAllocator* allocator,
                                   SageAnimClip* out_clip) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    size_t virt_size, phys_size = 0u;
    SageAnimChannelMeta* metas;
    uint32_t c, f;

    if (!channels || channel_count == 0u || frame_count < 2u || sample_rate_hz <= 0.0f || !out_clip) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(out_clip, 0, sizeof(*out_clip));
    out_clip->allocator = alloc;

    virt_size = sizeof(SageAnimClipHeader) + (size_t)channel_count * sizeof(SageAnimChannelMeta);
    for (c = 0u; c < channel_count; ++c) {
        size_t stride = 0u;
        if (channels[c].has_translation && channels[c].translations_xyz) stride += sizeof(QuantVec3);
        if (channels[c].has_rotation && channels[c].rotations_xyzw) stride += sizeof(QuantQuat);
        phys_size += stride * (size_t)frame_count;
    }

    out_clip->virtual_bytes = (uint8_t*)sage_alloc(&alloc, virt_size);
    out_clip->physical_bytes = (uint8_t*)sage_alloc(&alloc, phys_size > 0u ? phys_size : 1u);
    if (!out_clip->virtual_bytes || !out_clip->physical_bytes) {
        sage_anim_clip_destroy(out_clip);
        return SAGE_ERR_NOMEM;
    }
    memset(out_clip->virtual_bytes, 0, virt_size);
    memset(out_clip->physical_bytes, 0, phys_size > 0u ? phys_size : 1u);

    memcpy(out_clip->header.magic, "SAGEANM1", 8u);
    out_clip->header.sample_rate_hz = sample_rate_hz;
    out_clip->header.frame_count = frame_count;
    out_clip->header.duration_s = (float)(frame_count - 1u) / sample_rate_hz;
    out_clip->header.channel_count = channel_count;
    out_clip->header.has_root_motion = has_root_motion ? 1u : 0u;
    out_clip->header.virtual_bytes_size = (uint32_t)virt_size;
    out_clip->header.physical_bytes_size = (uint32_t)phys_size;
    memcpy(out_clip->virtual_bytes, &out_clip->header, sizeof(SageAnimClipHeader));

    metas = (SageAnimChannelMeta*)(out_clip->virtual_bytes + sizeof(SageAnimClipHeader));
    size_t cursor = 0u;
    for (c = 0u; c < channel_count; ++c) {
        const SageRawAnimChannel* rc = &channels[c];
        SageAnimChannelMeta* m = &metas[c];
        m->joint_index = rc->joint_index;
        m->flags = 0u;
        m->physical_offset = (uint32_t)cursor;

        if (rc->has_translation && rc->translations_xyz) {
            m->flags |= 1u;
            for (int k = 0; k < 3; ++k) m->pos_min[k] = m->pos_max[k] = rc->translations_xyz[k];
            for (f = 1u; f < frame_count; ++f) {
                for (int k = 0; k < 3; ++k) {
                    float v = rc->translations_xyz[f * 3u + (uint32_t)k];
                    if (v < m->pos_min[k]) m->pos_min[k] = v;
                    if (v > m->pos_max[k]) m->pos_max[k] = v;
                }
            }
            for (f = 0u; f < frame_count; ++f) {
                QuantVec3 qv;
                encode_pos16(&rc->translations_xyz[f * 3u], m->pos_min, m->pos_max, &qv);
                memcpy(out_clip->physical_bytes + cursor, &qv, sizeof(qv));
                cursor += sizeof(qv);
            }
        }
        if (rc->has_rotation && rc->rotations_xyzw) {
            m->flags |= 2u;
            for (f = 0u; f < frame_count; ++f) {
                QuantQuat qq;
                encode_quat_s3(&rc->rotations_xyzw[f * 4u], &qq);
                memcpy(out_clip->physical_bytes + cursor, &qq, sizeof(qq));
                cursor += sizeof(qq);
            }
        }
    }
    return SAGE_OK;
}

void sage_anim_clip_destroy(SageAnimClip* clip) {
    if (!clip) return;
    sage_free(&clip->allocator, clip->virtual_bytes);
    sage_free(&clip->allocator, clip->physical_bytes);
    memset(clip, 0, sizeof(*clip));
}

static void sample_channel_at(const SageAnimClip* clip,
                              const SageAnimChannelMeta* m,
                              uint32_t f0, uint32_t f1, float alpha,
                              float out_pos[3], float out_rot[4]) {
    size_t off = m->physical_offset;
    if (m->flags & 1u) {
        const QuantVec3* arr = (const QuantVec3*)(clip->physical_bytes + off);
        float p0[3], p1[3];
        decode_pos16(&arr[f0], m->pos_min, m->pos_max, p0);
        decode_pos16(&arr[f1], m->pos_min, m->pos_max, p1);
        if (out_pos) {
            out_pos[0] = lerpf(p0[0], p1[0], alpha);
            out_pos[1] = lerpf(p0[1], p1[1], alpha);
            out_pos[2] = lerpf(p0[2], p1[2], alpha);
        }
        off += (size_t)clip->header.frame_count * sizeof(QuantVec3);
    }
    if (m->flags & 2u) {
        const QuantQuat* arr = (const QuantQuat*)(clip->physical_bytes + off);
        float q0[4], q1[4];
        decode_quat_s3(&arr[f0], q0);
        decode_quat_s3(&arr[f1], q1);
        if (out_rot) q_slerp(q0, q1, alpha, out_rot);
    }
}

static void clip_frame_indices(const SageAnimClip* clip, float t, int32_t looping,
                               uint32_t* f0, uint32_t* f1, float* alpha) {
    float dur = clip->header.duration_s;
    float wt = t;
    if (dur <= 1e-5f) { *f0 = *f1 = 0u; *alpha = 0.0f; return; }
    if (looping) {
        wt = fmodf(t, dur);
        if (wt < 0.0f) wt += dur;
    } else {
        wt = clampf(t, 0.0f, dur);
    }
    float ff = wt * clip->header.sample_rate_hz;
    uint32_t i0 = (uint32_t)floorf(ff);
    uint32_t last = clip->header.frame_count - 1u;
    if (i0 >= last) { *f0 = last; *f1 = last; *alpha = 0.0f; }
    else { *f0 = i0; *f1 = i0 + 1u; *alpha = ff - (float)i0; }
}

void sage_anim_clip_sample(const SageAnimClip* clip,
                           float time_seconds,
                           int32_t looping,
                           SagePose* io_pose) {
    const SageAnimChannelMeta* metas;
    uint32_t f0, f1, c;
    float alpha;
    if (!clip || !clip->virtual_bytes || !clip->physical_bytes || !io_pose) return;
    clip_frame_indices(clip, time_seconds, looping, &f0, &f1, &alpha);
    metas = (const SageAnimChannelMeta*)(clip->virtual_bytes + sizeof(SageAnimClipHeader));
    for (c = 0u; c < clip->header.channel_count; ++c) {
        const SageAnimChannelMeta* m = &metas[c];
        if (m->joint_index >= io_pose->joint_count) continue;
        sample_channel_at(clip, m, f0, f1, alpha,
                          (m->flags & 1u) ? io_pose->local[m->joint_index].pos : NULL,
                          (m->flags & 2u) ? io_pose->local[m->joint_index].rot : NULL);
        /* Keep root XZ in place when root motion is extracted separately */
        if (clip->header.has_root_motion && m->joint_index == 0u && (m->flags & 1u)) {
            io_pose->local[0].pos[0] = 0.0f;
            io_pose->local[0].pos[2] = 0.0f;
        }
    }
}

void sage_anim_clip_root_motion(const SageAnimClip* clip,
                                float prev_time_s,
                                float curr_time_s,
                                int32_t looping,
                                SageRootMotionDelta* out_delta) {
    const SageAnimChannelMeta* metas;
    uint32_t f0a, f1a, f0b, f1b, last;
    float aa, ab;
    float pa[3] = {0}, pb[3] = {0}, pstart[3] = {0}, pend[3] = {0};
    if (!out_delta) return;
    memset(out_delta, 0, sizeof(*out_delta));
    if (!clip || !clip->header.has_root_motion || clip->header.channel_count == 0u) return;
    metas = (const SageAnimChannelMeta*)(clip->virtual_bytes + sizeof(SageAnimClipHeader));
    if (metas[0].joint_index != 0u || (metas[0].flags & 1u) == 0u) return;

    clip_frame_indices(clip, prev_time_s, looping, &f0a, &f1a, &aa);
    clip_frame_indices(clip, curr_time_s, looping, &f0b, &f1b, &ab);
    sample_channel_at(clip, &metas[0], f0a, f1a, aa, pa, NULL);
    sample_channel_at(clip, &metas[0], f0b, f1b, ab, pb, NULL);

    if (looping && curr_time_s >= prev_time_s && f0b < f0a) {
        last = clip->header.frame_count - 1u;
        sample_channel_at(clip, &metas[0], 0u, 0u, 0.0f, pstart, NULL);
        sample_channel_at(clip, &metas[0], last, last, 0.0f, pend, NULL);
        out_delta->delta_pos[0] = (pend[0] - pa[0]) + (pb[0] - pstart[0]);
        out_delta->delta_pos[2] = (pend[2] - pa[2]) + (pb[2] - pstart[2]);
    } else {
        out_delta->delta_pos[0] = pb[0] - pa[0];
        out_delta->delta_pos[2] = pb[2] - pa[2];
    }
}

SageResult sage_anim_generate_humanoid_clip(const SageSkeleton* skel,
                                            SageProceduralClipKind kind,
                                            const SageAllocator* allocator,
                                            SageAnimClip* out_clip) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    const uint32_t frames = 31u;
    const float rate = 30.0f; /* 1.0 second cycle */
    const uint32_t nch = skel->joint_count;
    SageRawAnimChannel chans[SAGE_ANIM_MAX_JOINTS];
    float* pos_buf = NULL;
    float* rot_buf = NULL;
    uint32_t j, f;
    SageResult res;
    const float ax_x[3] = {1.0f, 0.0f, 0.0f};
    const float ax_y[3] = {0.0f, 1.0f, 0.0f};
    const float ax_z[3] = {0.0f, 0.0f, 1.0f};

    if (!skel || !out_clip || nch == 0u) return SAGE_ERR_ARGUMENT;
    pos_buf = (float*)sage_alloc(&alloc, (size_t)frames * 3u * sizeof(float));
    rot_buf = (float*)sage_alloc(&alloc, (size_t)nch * (size_t)frames * 4u * sizeof(float));
    if (!pos_buf || !rot_buf) {
        sage_free(&alloc, pos_buf); sage_free(&alloc, rot_buf);
        return SAGE_ERR_NOMEM;
    }

    memset(chans, 0, sizeof(chans));
    for (j = 0u; j < nch; ++j) {
        chans[j].joint_index = (uint16_t)j;
        chans[j].has_translation = (j == 0u) ? 1 : 0;
        chans[j].translations_xyz = (j == 0u) ? pos_buf : NULL;
        chans[j].has_rotation = 1;
        chans[j].rotations_xyzw = &rot_buf[j * frames * 4u];
    }

    for (f = 0u; f < frames; ++f) {
        float u = (float)f / (float)(frames - 1u);
        float ph = u * SAGE_ANIM_TAU;
        float speed = (kind == SAGE_CLIP_WALK) ? 1.8f : ((kind == SAGE_CLIP_RUN) ? 4.4f : 0.0f);
        float swing = (kind == SAGE_CLIP_WALK) ? 0.42f : ((kind == SAGE_CLIP_RUN) ? 0.78f : 0.03f);
        float bob   = (kind == SAGE_CLIP_WALK) ? 0.035f : ((kind == SAGE_CLIP_RUN) ? 0.075f : 0.012f);

        /* Root translation (includes forward -Z root motion for walk/run!) */
        pos_buf[f * 3u + 0u] = 0.0f;
        pos_buf[f * 3u + 1u] = skel->joints[0].bind_pos[1] + fabsf(sinf(ph)) * bob;
        pos_buf[f * 3u + 2u] = -speed * u;

        for (j = 0u; j < nch; ++j) {
            float q[4];
            q_identity(q);
            if ((int32_t)j == skel->spine_idx) {
                float pitch = (kind == SAGE_CLIP_RUN) ? -0.14f : ((kind == SAGE_CLIP_WALK) ? -0.05f : 0.0f);
                float yaw = sinf(ph) * swing * 0.18f;
                float q1[4], q2[4];
                q_from_axis_angle(ax_x, pitch, q1);
                q_from_axis_angle(ax_y, yaw, q2);
                q_mul(q2, q1, q);
            } else if ((int32_t)j == skel->l_hip_idx) {
                q_from_axis_angle(ax_x, sinf(ph) * swing, q);
            } else if ((int32_t)j == skel->r_hip_idx) {
                q_from_axis_angle(ax_x, -sinf(ph) * swing, q);
            } else if ((int32_t)j == skel->l_knee_idx) {
                float bend = fmaxf(0.0f, -cosf(ph)) * swing * 1.15f;
                q_from_axis_angle(ax_x, -bend, q);
            } else if ((int32_t)j == skel->r_knee_idx) {
                float bend = fmaxf(0.0f, cosf(ph)) * swing * 1.15f;
                q_from_axis_angle(ax_x, -bend, q);
            } else if ((int32_t)j == skel->l_shoulder_idx) {
                q_from_axis_angle(ax_x, -sinf(ph) * swing * 0.75f, q);
            } else if ((int32_t)j == skel->r_shoulder_idx) {
                if (kind == SAGE_CLIP_WAVE_UPPER) {
                    q_from_axis_angle(ax_z, 2.35f + 0.35f * sinf(ph * 2.0f), q);
                } else {
                    q_from_axis_angle(ax_x, sinf(ph) * swing * 0.75f, q);
                }
            } else if ((int32_t)j == skel->l_elbow_idx || (int32_t)j == skel->r_elbow_idx) {
                float bend = (kind == SAGE_CLIP_RUN) ? 0.95f : 0.25f;
                q_from_axis_angle(ax_x, bend, q);
            }
            memcpy(&rot_buf[(j * frames + f) * 4u], q, sizeof(float) * 4u);
        }
    }

    res = sage_anim_clip_compress(rate, frames, chans, nch,
                                  (kind == SAGE_CLIP_WALK || kind == SAGE_CLIP_RUN) ? 1 : 0,
                                  &alloc, out_clip);
    sage_free(&alloc, pos_buf);
    sage_free(&alloc, rot_buf);
    return res;
}

/* =========================================================================
 * 1D & 2D Blend Spaces + Layered State Machine
 * =========================================================================*/
void sage_anim_blend1d_add(SageBlendSpace1D* bs, const SageAnimClip* clip, float coord) {
    uint32_t i, pos;
    if (!bs || !clip || bs->count >= SAGE_ANIM_MAX_BLEND1D_ENTRIES) return;
    pos = bs->count;
    while (pos > 0u && bs->coords[pos - 1u] > coord) {
        bs->coords[pos] = bs->coords[pos - 1u];
        bs->clips[pos] = bs->clips[pos - 1u];
        pos--;
    }
    bs->coords[pos] = coord;
    bs->clips[pos] = clip;
    bs->count++;
    (void)i;
}

void sage_anim_blend1d_sample(const SageBlendSpace1D* bs,
                              const SageSkeleton* skel,
                              float param,
                              float normalized_phase,
                              SagePose* out_pose) {
    uint32_t i;
    SagePose pa, pb;
    if (!bs || !skel || !out_pose || bs->count == 0u) return;
    sage_anim_pose_from_bind(skel, &pa);
    if (bs->count == 1u || param <= bs->coords[0]) {
        sage_anim_clip_sample(bs->clips[0], normalized_phase * bs->clips[0]->header.duration_s, 1, &pa);
        *out_pose = pa;
        return;
    }
    if (param >= bs->coords[bs->count - 1u]) {
        const SageAnimClip* last = bs->clips[bs->count - 1u];
        sage_anim_clip_sample(last, normalized_phase * last->header.duration_s, 1, &pa);
        *out_pose = pa;
        return;
    }
    for (i = 0u; i + 1u < bs->count; ++i) {
        if (param >= bs->coords[i] && param <= bs->coords[i + 1u]) {
            float span = bs->coords[i + 1u] - bs->coords[i];
            float t = span > 1e-5f ? (param - bs->coords[i]) / span : 0.0f;
            sage_anim_pose_from_bind(skel, &pb);
            sage_anim_clip_sample(bs->clips[i], normalized_phase * bs->clips[i]->header.duration_s, 1, &pa);
            sage_anim_clip_sample(bs->clips[i + 1u], normalized_phase * bs->clips[i + 1u]->header.duration_s, 1, &pb);
            sage_anim_pose_blend(&pa, &pb, t, out_pose);
            return;
        }
    }
}

void sage_anim_blend2d_add(SageBlendSpace2D* bs, const SageAnimClip* clip, float x, float y) {
    if (!bs || !clip || bs->count >= SAGE_ANIM_MAX_BLEND2D_ENTRIES) return;
    bs->clips[bs->count] = clip;
    bs->coords_x[bs->count] = x;
    bs->coords_y[bs->count] = y;
    bs->count++;
}

void sage_anim_blend2d_sample(const SageBlendSpace2D* bs,
                              const SageSkeleton* skel,
                              float x, float y,
                              float normalized_phase,
                              SagePose* out_pose) {
    float weights[SAGE_ANIM_MAX_BLEND2D_ENTRIES];
    float wsum = 0.0f;
    uint32_t i;
    SagePose acc, tmp;
    float accum_w = 0.0f;

    if (!bs || !skel || !out_pose || bs->count == 0u) return;
    for (i = 0u; i < bs->count; ++i) {
        float dx = x - bs->coords_x[i];
        float dy = y - bs->coords_y[i];
        float d2 = dx * dx + dy * dy;
        if (d2 < 1e-6f) {
            sage_anim_pose_from_bind(skel, out_pose);
            sage_anim_clip_sample(bs->clips[i], normalized_phase * bs->clips[i]->header.duration_s, 1, out_pose);
            return;
        }
        weights[i] = 1.0f / d2;
        wsum += weights[i];
    }
    sage_anim_pose_from_bind(skel, &acc);
    for (i = 0u; i < bs->count; ++i) {
        float w = weights[i] / fmaxf(wsum, 1e-6f);
        if (w < 0.01f) continue;
        sage_anim_pose_from_bind(skel, &tmp);
        sage_anim_clip_sample(bs->clips[i], normalized_phase * bs->clips[i]->header.duration_s, 1, &tmp);
        if (accum_w <= 1e-5f) {
            acc = tmp;
            accum_w = w;
        } else {
            accum_w += w;
            sage_anim_pose_blend(&acc, &tmp, w / accum_w, &acc);
        }
    }
    *out_pose = acc;
}

void sage_anim_sm_init(SageAnimStateMachine* sm) {
    if (!sm) return;
    memset(sm, 0, sizeof(*sm));
}

uint32_t sage_anim_sm_add_state(SageAnimStateMachine* sm, const SageAnimClip* clip, int32_t looping) {
    uint32_t id;
    if (!sm || !clip || sm->state_count >= SAGE_ANIM_MAX_SM_STATES) return UINT32_MAX;
    id = sm->state_count++;
    sm->state_clips[id] = clip;
    sm->state_looping[id] = looping ? 1 : 0;
    return id;
}

void sage_anim_sm_transition(SageAnimStateMachine* sm, uint32_t target_state, float blend_seconds) {
    if (!sm || target_state >= sm->state_count || target_state == sm->current_state) return;
    sm->prev_state = sm->current_state;
    sm->prev_state_time = sm->state_time;
    sm->current_state = target_state;
    sm->state_time = 0.0f;
    sm->blend_elapsed = 0.0f;
    sm->blend_duration = blend_seconds > 0.0f ? blend_seconds : 0.0f;
}

void sage_anim_sm_set_overlay(SageAnimStateMachine* sm,
                              const SageAnimClip* clip,
                              float weight,
                              uint64_t joint_mask) {
    if (!sm) return;
    sm->overlay_clip = clip;
    sm->overlay_weight = clampf(weight, 0.0f, 1.0f);
    sm->overlay_mask = joint_mask;
}

void sage_anim_sm_update(SageAnimStateMachine* sm,
                         const SageSkeleton* skel,
                         float dt_seconds,
                         SagePose* out_pose,
                         SageRootMotionDelta* out_root_motion) {
    float prev_t;
    SagePose cur_p, prev_p, ov_p;
    if (!sm || !skel || !out_pose || sm->state_count == 0u) return;

    prev_t = sm->state_time;
    sm->state_time += dt_seconds;
    sm->prev_state_time += dt_seconds;

    sage_anim_pose_from_bind(skel, &cur_p);
    sage_anim_clip_sample(sm->state_clips[sm->current_state], sm->state_time,
                          sm->state_looping[sm->current_state], &cur_p);
    if (out_root_motion) {
        sage_anim_clip_root_motion(sm->state_clips[sm->current_state], prev_t, sm->state_time,
                                   sm->state_looping[sm->current_state], out_root_motion);
    }

    if (sm->blend_duration > 1e-4f && sm->blend_elapsed < sm->blend_duration) {
        float a;
        sm->blend_elapsed += dt_seconds;
        a = clampf(sm->blend_elapsed / sm->blend_duration, 0.0f, 1.0f);
        sage_anim_pose_from_bind(skel, &prev_p);
        sage_anim_clip_sample(sm->state_clips[sm->prev_state], sm->prev_state_time,
                              sm->state_looping[sm->prev_state], &prev_p);
        sage_anim_pose_blend(&prev_p, &cur_p, a, &cur_p);
    }

    if (sm->overlay_clip && sm->overlay_weight > 1e-4f && sm->overlay_mask != 0ULL) {
        sm->overlay_time += dt_seconds;
        sage_anim_pose_from_bind(skel, &ov_p);
        sage_anim_clip_sample(sm->overlay_clip, sm->overlay_time, 1, &ov_p);
        sage_anim_pose_blend_masked(&cur_p, &ov_p, sm->overlay_weight, sm->overlay_mask, &cur_p);
    }
    *out_pose = cur_p;
}

/* =========================================================================
 * Analytical Two-Bone IK (Foot Placement / Hand Reach) & Look-At
 * =========================================================================*/
static void model_to_world_pos(const float rp[3], const float rr[4], const float mp[3], float out[3]) {
    float r[3];
    q_rot(rr, mp, r);
    out[0] = rp[0] + r[0]; out[1] = rp[1] + r[1]; out[2] = rp[2] + r[2];
}

static void world_to_model_pos(const float rp[3], const float rr[4], const float wp[3], float out[3]) {
    float inv_r[4];
    float d[3] = { wp[0] - rp[0], wp[1] - rp[1], wp[2] - rp[2] };
    q_conj(rr, inv_r);
    q_rot(inv_r, d, out);
}

void sage_anim_solve_two_bone_ik(const SageSkeleton* skel,
                                 SagePose* io_pose,
                                 const float root_world_pos[3],
                                 const float root_world_rot[4],
                                 int32_t upper_idx,
                                 int32_t mid_idx,
                                 int32_t end_idx,
                                 const float target_world[3],
                                 const float pole_world[3],
                                 float weight) {
    SageJointTransform glob[SAGE_ANIM_MAX_JOINTS];
    float A[3], B[3], C[3], T[3], P[3];
    float ab[3], bc[3], at[3], ap[3];
    float len1, len2, dist;
    float w = clampf(weight, 0.0f, 1.0f);
    float rpos[3] = {0}, rrot[4] = {0, 0, 0, 1};

    if (!skel || !io_pose || !target_world || w <= 1e-4f) return;
    if (upper_idx < 0 || mid_idx < 0 || end_idx < 0 ||
        (uint32_t)upper_idx >= skel->joint_count ||
        (uint32_t)mid_idx >= skel->joint_count ||
        (uint32_t)end_idx >= skel->joint_count) return;
    if (root_world_pos) memcpy(rpos, root_world_pos, sizeof(rpos));
    if (root_world_rot) memcpy(rrot, root_world_rot, sizeof(rrot));

    sage_anim_compute_global_transforms(skel, io_pose, glob);
    memcpy(A, glob[upper_idx].pos, sizeof(A));
    memcpy(B, glob[mid_idx].pos, sizeof(B));
    memcpy(C, glob[end_idx].pos, sizeof(C));
    world_to_model_pos(rpos, rrot, target_world, T);
    if (pole_world) world_to_model_pos(rpos, rrot, pole_world, P);
    else { P[0] = B[0]; P[1] = B[1]; P[2] = B[2] - 1.0f; }

    v3_sub(B, A, ab);
    v3_sub(C, B, bc);
    v3_sub(T, A, at);
    len1 = v3_len(ab);
    len2 = v3_len(bc);
    dist = clampf(v3_len(at), fabsf(len1 - len2) + 0.005f, len1 + len2 - 0.005f);
    if (len1 < 1e-4f || len2 < 1e-4f || dist < 1e-4f) return;

    /* Law of cosines: compute target mid joint position B_new in the (A, T, P) plane */
    {
        float cos_a = clampf((len1*len1 + dist*dist - len2*len2) / (2.0f * len1 * dist), -1.0f, 1.0f);
        float sin_a = sqrtf(fmaxf(0.0f, 1.0f - cos_a*cos_a));
        float dir_at[3] = { at[0], at[1], at[2] };
        float bend_dir[3];
        float B_new[3];

        v3_norm(dir_at);
        v3_sub(P, A, ap);
        {
            float proj = v3_dot(ap, dir_at);
            bend_dir[0] = ap[0] - dir_at[0] * proj;
            bend_dir[1] = ap[1] - dir_at[1] * proj;
            bend_dir[2] = ap[2] - dir_at[2] * proj;
            if (v3_len(bend_dir) < 1e-4f) {
                bend_dir[0] = 0.0f; bend_dir[1] = 0.0f; bend_dir[2] = -1.0f;
            }
            v3_norm(bend_dir);
        }
        B_new[0] = A[0] + dir_at[0] * (len1 * cos_a) + bend_dir[0] * (len1 * sin_a);
        B_new[1] = A[1] + dir_at[1] * (len1 * cos_a) + bend_dir[1] * (len1 * sin_a);
        B_new[2] = A[2] + dir_at[2] * (len1 * cos_a) + bend_dir[2] * (len1 * sin_a);

        /* Rotate upper joint so ab aligns with (B_new - A) */
        {
            float ab_old[3] = { ab[0], ab[1], ab[2] };
            float ab_new[3];
            float dq_model[4], new_glob_u[4], parent_inv[4], new_loc_u[4];
            v3_sub(B_new, A, ab_new);
            v3_norm(ab_old); v3_norm(ab_new);
            q_from_to(ab_old, ab_new, dq_model);
            q_mul(dq_model, glob[upper_idx].rot, new_glob_u);
            if (skel->joints[upper_idx].parent_index >= 0) {
                q_conj(glob[skel->joints[upper_idx].parent_index].rot, parent_inv);
                q_mul(parent_inv, new_glob_u, new_loc_u);
            } else {
                memcpy(new_loc_u, new_glob_u, sizeof(new_loc_u));
            }
            q_slerp(io_pose->local[upper_idx].rot, new_loc_u, w, io_pose->local[upper_idx].rot);
        }

        /* Recompute globals & rotate mid joint so bc aligns with (T - B_cur) */
        sage_anim_compute_global_transforms(skel, io_pose, glob);
        {
            float bc_old[3], bc_new[3];
            float dq_model[4], new_glob_m[4], parent_inv[4], new_loc_m[4];
            v3_sub(glob[end_idx].pos, glob[mid_idx].pos, bc_old);
            v3_sub(T, glob[mid_idx].pos, bc_new);
            v3_norm(bc_old); v3_norm(bc_new);
            q_from_to(bc_old, bc_new, dq_model);
            q_mul(dq_model, glob[mid_idx].rot, new_glob_m);
            q_conj(glob[upper_idx].rot, parent_inv);
            q_mul(parent_inv, new_glob_m, new_loc_m);
            q_slerp(io_pose->local[mid_idx].rot, new_loc_m, w, io_pose->local[mid_idx].rot);
        }
    }
}

void sage_anim_solve_foot_ik(const SageSkeleton* skel,
                             SagePose* io_pose,
                             const float root_world_pos[3],
                             const float root_world_rot[4],
                             const SagePhysicsWorld* physics,
                             uint32_t layer_mask,
                             SageEntity ignore_entity,
                             float* out_pelvis_offset_y) {
    SageJointTransform glob[SAGE_ANIM_MAX_JOINTS];
    int32_t hips[2], knees[2], feet[2];
    float foot_targets[2][3];
    int foot_hit[2] = { 0, 0 };
    float min_dy = 0.0f;
    float rpos[3] = {0}, rrot[4] = {0, 0, 0, 1};
    int s;

    if (out_pelvis_offset_y) *out_pelvis_offset_y = 0.0f;
    if (!skel || !io_pose || !physics) return;
    if (skel->l_hip_idx < 0 || skel->r_hip_idx < 0) return;
    if (root_world_pos) memcpy(rpos, root_world_pos, sizeof(rpos));
    if (root_world_rot) memcpy(rrot, root_world_rot, sizeof(rrot));

    hips[0] = skel->l_hip_idx;  knees[0] = skel->l_knee_idx; feet[0] = skel->l_foot_idx;
    hips[1] = skel->r_hip_idx;  knees[1] = skel->r_knee_idx; feet[1] = skel->r_foot_idx;

    sage_anim_compute_global_transforms(skel, io_pose, glob);
    for (s = 0; s < 2; ++s) {
        float fw[3], from[3], to[3];
        SageRayHit hit;
        model_to_world_pos(rpos, rrot, glob[feet[s]].pos, fw);
        from[0] = fw[0]; from[1] = fw[1] + 0.55f; from[2] = fw[2];
        to[0]   = fw[0]; to[1]   = fw[1] - 0.55f; to[2]   = fw[2];
        if (sage_phys_raycast_filtered(physics, from, to, layer_mask, ignore_entity, &hit) == SAGE_OK) {
            float dy = hit.point_m[1] - fw[1];
            foot_hit[s] = 1;
            foot_targets[s][0] = fw[0];
            foot_targets[s][1] = hit.point_m[1] + 0.02f;
            foot_targets[s][2] = fw[2];
            if (dy < min_dy) min_dy = dy;
        }
    }

    /* Drop pelvis slightly when one foot reaches lower terrain so knees never hyperextend */
    min_dy = clampf(min_dy, -0.35f, 0.0f);
    if (out_pelvis_offset_y) *out_pelvis_offset_y = min_dy;
    io_pose->local[skel->pelvis_idx].pos[1] += min_dy;

    for (s = 0; s < 2; ++s) {
        if (!foot_hit[s]) continue;
        float knee_pole_m[3], knee_pole_w[3];
        sage_anim_compute_global_transforms(skel, io_pose, glob);
        knee_pole_m[0] = glob[knees[s]].pos[0];
        knee_pole_m[1] = glob[knees[s]].pos[1];
        knee_pole_m[2] = glob[knees[s]].pos[2] - 0.8f; /* Knees bend forward (-Z) */
        model_to_world_pos(rpos, rrot, knee_pole_m, knee_pole_w);
        sage_anim_solve_two_bone_ik(skel, io_pose, rpos, rrot,
                                    hips[s], knees[s], feet[s],
                                    foot_targets[s], knee_pole_w, 1.0f);
    }
}

void sage_anim_solve_look_at(const SageSkeleton* skel,
                             SagePose* io_pose,
                             const float root_world_pos[3],
                             const float root_world_rot[4],
                             int32_t joint_idx,
                             const float target_world[3],
                             float max_angle_rad,
                             float weight) {
    SageJointTransform glob[SAGE_ANIM_MAX_JOINTS];
    float rpos[3] = {0}, rrot[4] = {0, 0, 0, 1};
    float tm[3], dir[3], cur_fwd[3];
    const float local_fwd[3] = { 0.0f, 0.0f, -1.0f };
    float w = clampf(weight, 0.0f, 1.0f);

    if (!skel || !io_pose || !target_world || w <= 1e-4f ||
        joint_idx < 0 || (uint32_t)joint_idx >= skel->joint_count) return;
    if (root_world_pos) memcpy(rpos, root_world_pos, sizeof(rpos));
    if (root_world_rot) memcpy(rrot, root_world_rot, sizeof(rrot));

    sage_anim_compute_global_transforms(skel, io_pose, glob);
    world_to_model_pos(rpos, rrot, target_world, tm);
    v3_sub(tm, glob[joint_idx].pos, dir);
    if (v3_len(dir) < 1e-4f) return;
    v3_norm(dir);

    q_rot(glob[joint_idx].rot, local_fwd, cur_fwd);
    v3_norm(cur_fwd);
    {
        float d = clampf(v3_dot(cur_fwd, dir), -1.0f, 1.0f);
        float ang = acosf(d);
        float ax[3], dq[4], new_glob[4], pinv[4], new_loc[4];
        if (ang < 1e-4f) return;
        if (max_angle_rad > 0.0f && ang > max_angle_rad) ang = max_angle_rad;
        v3_cross(cur_fwd, dir, ax);
        if (v3_len(ax) < 1e-5f) return;
        q_from_axis_angle(ax, ang, dq);
        q_mul(dq, glob[joint_idx].rot, new_glob);
        if (skel->joints[joint_idx].parent_index >= 0) {
            q_conj(glob[skel->joints[joint_idx].parent_index].rot, pinv);
            q_mul(pinv, new_glob, new_loc);
        } else {
            memcpy(new_loc, new_glob, sizeof(new_loc));
        }
        q_slerp(io_pose->local[joint_idx].rot, new_loc, w, io_pose->local[joint_idx].rot);
    }
}
