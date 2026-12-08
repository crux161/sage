/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M19 Unified Render-Mesh Collision Core (sage_phys_mesh.c).
 *
 * Pure ISO C99, zero external dependencies, KUMO/relibc safe:
 *   - Mirtich (1996) / Eberly divergence-theorem exact closed-mesh mass & inertia
 *   - 32-byte L2-aligned linear triangle BVH (closest point, raycast, inside test)
 *   - Exact local SAGESDF1 signed-distance grid builder & analytical trilinear grad
 *   - Clean-room volumetric hierarchical convex decomposition (V-HACD style)
 *   - Concave fit error metric (mm) & Möller tri-tri overlap test
 */
#include "sage_phys_mesh.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double pm_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static inline float pm_minf(float a, float b) { return a < b ? a : b; }
static inline float pm_maxf(float a, float b) { return a > b ? a : b; }
static inline float pm_clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static inline float pm_dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
static inline void pm_sub3(const float a[3], const float b[3], float o[3]) {
    o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2];
}
static inline void pm_cross3(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}
static inline float pm_norm3(float v[3]) {
    float l = sqrtf(pm_dot3(v, v));
    if (l > 1e-8f) { v[0] /= l; v[1] /= l; v[2] /= l; }
    else { v[0] = 0.0f; v[1] = 1.0f; v[2] = 0.0f; }
    return l;
}

/* =========================================================================
 * 1. Exact Mirtich (1996) / Eberly Closed-Mesh Mass Properties + Jacobi 3x3
 * =========================================================================*/
static void rotmat_to_quat(const double R[3][3], float out_q[4]) {
    double tr = R[0][0] + R[1][1] + R[2][2];
    double x, y, z, w;
    if (tr > 0.0) {
        double s = sqrt(tr + 1.0) * 2.0;
        w = 0.25 * s;
        x = (R[2][1] - R[1][2]) / s;
        y = (R[0][2] - R[2][0]) / s;
        z = (R[1][0] - R[0][1]) / s;
    } else if (R[0][0] > R[1][1] && R[0][0] > R[2][2]) {
        double s = sqrt(1.0 + R[0][0] - R[1][1] - R[2][2]) * 2.0;
        w = (R[2][1] - R[1][2]) / s;
        x = 0.25 * s;
        y = (R[0][1] + R[1][0]) / s;
        z = (R[0][2] + R[2][0]) / s;
    } else if (R[1][1] > R[2][2]) {
        double s = sqrt(1.0 + R[1][1] - R[0][0] - R[2][2]) * 2.0;
        w = (R[0][2] - R[2][0]) / s;
        x = (R[0][1] + R[1][0]) / s;
        y = 0.25 * s;
        z = (R[1][2] + R[2][1]) / s;
    } else {
        double s = sqrt(1.0 + R[2][2] - R[0][0] - R[1][1]) * 2.0;
        w = (R[1][0] - R[0][1]) / s;
        x = (R[0][2] + R[2][0]) / s;
        y = (R[1][2] + R[2][1]) / s;
        z = 0.25 * s;
    }
    double l = sqrt(x * x + y * y + z * z + w * w);
    if (l > 1e-12) { x /= l; y /= l; z /= l; w /= l; }
    else { x = 0.0; y = 0.0; z = 0.0; w = 1.0; }
    out_q[0] = (float)x; out_q[1] = (float)y; out_q[2] = (float)z; out_q[3] = (float)w;
}

static void jacobi_eigen_3x3(const double in_A[3][3], double out_eval[3], double out_V[3][3]) {
    double A[3][3];
    memcpy(A, in_A, sizeof(A));
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            out_V[i][j] = (i == j) ? 1.0 : 0.0;

    for (int iter = 0; iter < 24; ++iter) {
        int p = 0, q = 1;
        double max_off = fabs(A[0][1]);
        if (fabs(A[0][2]) > max_off) { max_off = fabs(A[0][2]); p = 0; q = 2; }
        if (fabs(A[1][2]) > max_off) { max_off = fabs(A[1][2]); p = 1; q = 2; }
        if (max_off < 1e-13) break;

        double app = A[p][p], aqq = A[q][q], apq = A[p][q];
        double tau = (aqq - app) / (2.0 * apq);
        double t = (tau >= 0.0) ? (1.0 / (tau + sqrt(1.0 + tau * tau)))
                                : (-1.0 / (-tau + sqrt(1.0 + tau * tau)));
        double c = 1.0 / sqrt(1.0 + t * t);
        double s = t * c;

        A[p][p] = app - t * apq;
        A[q][q] = aqq + t * apq;
        A[p][q] = A[q][p] = 0.0;
        for (int r = 0; r < 3; ++r) {
            if (r == p || r == q) continue;
            double arp = A[r][p], arq = A[r][q];
            A[r][p] = A[p][r] = c * arp - s * arq;
            A[r][q] = A[q][r] = s * arp + c * arq;
        }
        for (int r = 0; r < 3; ++r) {
            double vrp = out_V[r][p], vrq = out_V[r][q];
            out_V[r][p] = c * vrp - s * vrq;
            out_V[r][q] = s * vrp + c * vrq;
        }
    }
    /* Ensure right-handed eigenvector basis (det == +1) */
    double det =
        out_V[0][0] * (out_V[1][1] * out_V[2][2] - out_V[1][2] * out_V[2][1]) -
        out_V[0][1] * (out_V[1][0] * out_V[2][2] - out_V[1][2] * out_V[2][0]) +
        out_V[0][2] * (out_V[1][0] * out_V[2][1] - out_V[1][1] * out_V[2][0]);
    if (det < 0.0) {
        for (int r = 0; r < 3; ++r) out_V[r][2] = -out_V[r][2];
    }
    out_eval[0] = A[0][0];
    out_eval[1] = A[1][1];
    out_eval[2] = A[2][2];
}

SageResult sage_phys_compute_mesh_mass_properties(const float* positions_xyz,
                                                  uint32_t vertex_count,
                                                  const uint32_t* indices,
                                                  uint32_t index_count,
                                                  float density_kg_m3,
                                                  SagePhysMeshMassProperties* out_props) {
    if (!positions_xyz || !indices || !out_props ||
        vertex_count < 3u || index_count < 3u || (index_count % 3u) != 0u ||
        !isfinite(density_kg_m3) || density_kg_m3 <= 0.0f) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(out_props, 0, sizeof(*out_props));

    double aabb_min[3] = { DBL_MAX, DBL_MAX, DBL_MAX };
    double aabb_max[3] = { -DBL_MAX, -DBL_MAX, -DBL_MAX };
    for (uint32_t i = 0u; i < vertex_count; ++i) {
        for (int k = 0; k < 3; ++k) {
            double v = (double)positions_xyz[i * 3u + (uint32_t)k];
            if (!isfinite(v)) return SAGE_ERR_ARGUMENT;
            if (v < aabb_min[k]) aabb_min[k] = v;
            if (v > aabb_max[k]) aabb_max[k] = v;
        }
    }

    /* Eberly/Mirtich canonical divergence-theorem integrals */
    double intg[10] = { 0 };
    uint32_t tri_count = index_count / 3u;
    for (uint32_t t = 0u; t < tri_count; ++t) {
        uint32_t i0 = indices[t * 3u + 0u];
        uint32_t i1 = indices[t * 3u + 1u];
        uint32_t i2 = indices[t * 3u + 2u];
        if (i0 >= vertex_count || i1 >= vertex_count || i2 >= vertex_count) return SAGE_ERR_ARGUMENT;

        double x0 = positions_xyz[i0 * 3u + 0u], y0 = positions_xyz[i0 * 3u + 1u], z0 = positions_xyz[i0 * 3u + 2u];
        double x1 = positions_xyz[i1 * 3u + 0u], y1 = positions_xyz[i1 * 3u + 1u], z1 = positions_xyz[i1 * 3u + 2u];
        double x2 = positions_xyz[i2 * 3u + 0u], y2 = positions_xyz[i2 * 3u + 1u], z2 = positions_xyz[i2 * 3u + 2u];

        double d1x = x1 - x0, d1y = y1 - y0, d1z = z1 - z0;
        double d2x = x2 - x0, d2y = y2 - y0, d2z = z2 - z0;
        double nx = d1y * d2z - d1z * d2y;
        double ny = d1z * d2x - d1x * d2z;
        double nz = d1x * d2y - d1y * d2x;

        double f1x = x0 + x1 + x2;
        double t0x = x0 * x0, t1x = t0x + x1 * (x0 + x1);
        double f2x = t1x + x2 * f1x;
        double f3x = x0 * t0x + x1 * t1x + x2 * f2x;
        double g0x = f2x + x0 * (f1x + x0);
        double g1x = f2x + x1 * (f1x + x1);
        double g2x = f2x + x2 * (f1x + x2);

        double f1y = y0 + y1 + y2;
        double t0y = y0 * y0, t1y = t0y + y1 * (y0 + y1);
        double f2y = t1y + y2 * f1y;
        double f3y = y0 * t0y + y1 * t1y + y2 * f2y;
        double g0y = f2y + y0 * (f1y + y0);
        double g1y = f2y + y1 * (f1y + y1);
        double g2y = f2y + y2 * (f1y + y2);

        double f1z = z0 + z1 + z2;
        double t0z = z0 * z0, t1z = t0z + z1 * (z0 + z1);
        double f2z = t1z + z2 * f1z;
        double f3z = z0 * t0z + z1 * t1z + z2 * f2z;
        double g0z = f2z + z0 * (f1z + z0);
        double g1z = f2z + z1 * (f1z + z1);
        double g2z = f2z + z2 * (f1z + z2);

        intg[0] += nx * f1x;
        intg[1] += nx * f2x; intg[2] += ny * f2y; intg[3] += nz * f2z;
        intg[4] += nx * f3x; intg[5] += ny * f3y; intg[6] += nz * f3z;
        intg[7] += nx * (y0 * g0x + y1 * g1x + y2 * g2x);
        intg[8] += ny * (z0 * g0y + z1 * g1y + z2 * g2y);
        intg[9] += nz * (x0 * g0z + x1 * g1z + x2 * g2z);
    }

    double vol = intg[0] / 6.0;
    double box_dx = fmax(aabb_max[0] - aabb_min[0], 0.01);
    double box_dy = fmax(aabb_max[1] - aabb_min[1], 0.01);
    double box_dz = fmax(aabb_max[2] - aabb_min[2], 0.01);
    double box_vol = box_dx * box_dy * box_dz;

    int valid_closed = (vol > 1e-7 && vol <= box_vol * 1.05);
    if (valid_closed) {
        double cx = (intg[1] / 24.0) / vol;
        double cy = (intg[2] / 24.0) / vol;
        double cz = (intg[3] / 24.0) / vol;
        double rho = (double)density_kg_m3;
        double mass = rho * vol;

        /* Moments about origin -> parallel-axis shift to COM */
        double xx = intg[4] / 60.0 - vol * cx * cx;
        double yy = intg[5] / 60.0 - vol * cy * cy;
        double zz = intg[6] / 60.0 - vol * cz * cz;
        double xy = intg[7] / 120.0 - vol * cx * cy;
        double yz = intg[8] / 120.0 - vol * cy * cz;
        double xz = intg[9] / 120.0 - vol * cz * cx;

        double I[3][3] = {
            {  rho * (yy + zz), -rho * xy,        -rho * xz        },
            { -rho * xy,         rho * (xx + zz), -rho * yz        },
            { -rho * xz,        -rho * yz,         rho * (xx + yy) }
        };
        double eval[3], V[3][3];
        jacobi_eigen_3x3(I, eval, V);

        if (eval[0] > 1e-9 && eval[1] > 1e-9 && eval[2] > 1e-9 &&
            cx >= aabb_min[0] - box_dx && cx <= aabb_max[0] + box_dx &&
            cy >= aabb_min[1] - box_dy && cy <= aabb_max[1] + box_dy &&
            cz >= aabb_min[2] - box_dz && cz <= aabb_max[2] + box_dz) {
            out_props->signed_volume_m3 = (float)vol;
            out_props->mass_kg = (float)mass;
            out_props->center_of_mass_m[0] = (float)cx;
            out_props->center_of_mass_m[1] = (float)cy;
            out_props->center_of_mass_m[2] = (float)cz;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    out_props->inertia_tensor_kg_m2[r * 3 + c] = (float)I[r][c];
            out_props->principal_inertia[0] = (float)eval[0];
            out_props->principal_inertia[1] = (float)eval[1];
            out_props->principal_inertia[2] = (float)eval[2];
            rotmat_to_quat(V, out_props->principal_axes_rot_xyzw);
            out_props->is_watertight = 1;
            out_props->used_fallback_box = 0;
            return SAGE_OK;
        }
    }

    /* Safe fallback bounding-box inertia for open/thin/non-watertight shells */
    double fvol = fmax(box_vol * 0.35, 1e-5);
    double fmass = (double)density_kg_m3 * fvol;
    double ix = (fmass / 12.0) * (box_dy * box_dy + box_dz * box_dz);
    double iy = (fmass / 12.0) * (box_dx * box_dx + box_dz * box_dz);
    double iz = (fmass / 12.0) * (box_dx * box_dx + box_dy * box_dy);
    out_props->signed_volume_m3 = (float)(vol > 0.0 ? vol : 0.0);
    out_props->mass_kg = (float)fmass;
    out_props->center_of_mass_m[0] = (float)(0.5 * (aabb_min[0] + aabb_max[0]));
    out_props->center_of_mass_m[1] = (float)(0.5 * (aabb_min[1] + aabb_max[1]));
    out_props->center_of_mass_m[2] = (float)(0.5 * (aabb_min[2] + aabb_max[2]));
    out_props->inertia_tensor_kg_m2[0] = (float)ix;
    out_props->inertia_tensor_kg_m2[4] = (float)iy;
    out_props->inertia_tensor_kg_m2[8] = (float)iz;
    out_props->principal_inertia[0] = (float)ix;
    out_props->principal_inertia[1] = (float)iy;
    out_props->principal_inertia[2] = (float)iz;
    out_props->principal_axes_rot_xyzw[3] = 1.0f;
    out_props->is_watertight = 0;
    out_props->used_fallback_box = 1;
    return SAGE_OK;
}

/* =========================================================================
 * 2. Exact Closest-Point on Triangle, Möller Tri-Tri, and 32B Linear BVH
 * =========================================================================*/
void sage_phys_closest_pt_triangle(const float p[3],
                                   const float a[3],
                                   const float b[3],
                                   const float c[3],
                                   float out_q[3]) {
    float ab[3], ac[3], ap[3];
    pm_sub3(b, a, ab); pm_sub3(c, a, ac); pm_sub3(p, a, ap);
    float d1 = pm_dot3(ab, ap), d2 = pm_dot3(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) { memcpy(out_q, a, 12u); return; }

    float bp[3]; pm_sub3(p, b, bp);
    float d3 = pm_dot3(ab, bp), d4 = pm_dot3(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) { memcpy(out_q, b, 12u); return; }

    float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
        float v = d1 / (d1 - d3);
        for (int k = 0; k < 3; ++k) out_q[k] = a[k] + v * ab[k];
        return;
    }

    float cp[3]; pm_sub3(p, c, cp);
    float d5 = pm_dot3(ab, cp), d6 = pm_dot3(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) { memcpy(out_q, c, 12u); return; }

    float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
        float w = d2 / (d2 - d6);
        for (int k = 0; k < 3; ++k) out_q[k] = a[k] + w * ac[k];
        return;
    }

    float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
        float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        for (int k = 0; k < 3; ++k) out_q[k] = b[k] + w * (c[k] - b[k]);
        return;
    }

    float denom = 1.0f / (va + vb + vc);
    float v = vb * denom, w = vc * denom;
    for (int k = 0; k < 3; ++k) out_q[k] = a[k] + ab[k] * v + ac[k] * w;
}

/* Exact segment-vs-triangle intersection helper for Möller tri-tri overlap */
static int seg_hit_tri(const float p0[3], const float p1[3],
                       const float t0[3], const float t1[3], const float t2[3],
                       float out_hit[3]) {
    float d[3], e1[3], e2[3], pvec[3], tvec[3], qvec[3];
    pm_sub3(p1, p0, d);
    pm_sub3(t1, t0, e1); pm_sub3(t2, t0, e2);
    pm_cross3(d, e2, pvec);
    float det = pm_dot3(e1, pvec);
    if (fabsf(det) < 1e-8f) return 0;
    float inv_det = 1.0f / det;
    pm_sub3(p0, t0, tvec);
    float u = pm_dot3(tvec, pvec) * inv_det;
    if (u < -1e-5f || u > 1.0f + 1e-5f) return 0;
    pm_cross3(tvec, e1, qvec);
    float v = pm_dot3(d, qvec) * inv_det;
    if (v < -1e-5f || u + v > 1.0f + 1e-5f) return 0;
    float t = pm_dot3(e2, qvec) * inv_det;
    if (t < 0.0f || t > 1.0f) return 0;
    for (int k = 0; k < 3; ++k) out_hit[k] = p0[k] + d[k] * t;
    return 1;
}

int32_t sage_phys_tri_tri_intersect(const float a0[3], const float a1[3], const float a2[3],
                                    const float b0[3], const float b1[3], const float b2[3],
                                    float out_point[3]) {
    /* Quick separating-plane rejection (Möller plane test) */
    float e1[3], e2[3], nb[3], na[3], tmp[3];
    pm_sub3(b1, b0, e1); pm_sub3(b2, b0, e2); pm_cross3(e1, e2, nb);
    pm_sub3(a0, b0, tmp); float da0 = pm_dot3(nb, tmp);
    pm_sub3(a1, b0, tmp); float da1 = pm_dot3(nb, tmp);
    pm_sub3(a2, b0, tmp); float da2 = pm_dot3(nb, tmp);
    if ((da0 > 1e-7f && da1 > 1e-7f && da2 > 1e-7f) ||
        (da0 < -1e-7f && da1 < -1e-7f && da2 < -1e-7f)) return 0;

    pm_sub3(a1, a0, e1); pm_sub3(a2, a0, e2); pm_cross3(e1, e2, na);
    pm_sub3(b0, a0, tmp); float db0 = pm_dot3(na, tmp);
    pm_sub3(b1, a0, tmp); float db1 = pm_dot3(na, tmp);
    pm_sub3(b2, a0, tmp); float db2 = pm_dot3(na, tmp);
    if ((db0 > 1e-7f && db1 > 1e-7f && db2 > 1e-7f) ||
        (db0 < -1e-7f && db1 < -1e-7f && db2 < -1e-7f)) return 0;

    const float* ea[3][2] = { {a0, a1}, {a1, a2}, {a2, a0} };
    const float* eb[3][2] = { {b0, b1}, {b1, b2}, {b2, b0} };
    float acc[3] = { 0.0f, 0.0f, 0.0f };
    int hits = 0;
    for (int i = 0; i < 3; ++i) {
        float h[3];
        if (seg_hit_tri(ea[i][0], ea[i][1], b0, b1, b2, h)) {
            acc[0] += h[0]; acc[1] += h[1]; acc[2] += h[2]; hits++;
        }
        if (seg_hit_tri(eb[i][0], eb[i][1], a0, a1, a2, h)) {
            acc[0] += h[0]; acc[1] += h[1]; acc[2] += h[2]; hits++;
        }
    }
    if (hits == 0) return 0;
    if (out_point) {
        float inv = 1.0f / (float)hits;
        out_point[0] = acc[0] * inv; out_point[1] = acc[1] * inv; out_point[2] = acc[2] * inv;
    }
    return 1;
}

typedef struct BvhBuildCtx {
    SagePhysBvhNode* nodes;
    uint32_t node_count;
    uint32_t node_cap;
    SagePhysBvhTri* tris;
    float* centroids;
} BvhBuildCtx;

static void bvh_tri_bounds(const SagePhysBvhTri* t, float mn[3], float mx[3]) {
    for (int k = 0; k < 3; ++k) {
        mn[k] = pm_minf(t->v0[k], pm_minf(t->v1[k], t->v2[k]));
        mx[k] = pm_maxf(t->v0[k], pm_maxf(t->v1[k], t->v2[k]));
    }
}

static void bvh_build_node(BvhBuildCtx* ctx, uint32_t node_idx, uint32_t first, uint32_t count) {
    SagePhysBvhNode* nd = &ctx->nodes[node_idx];
    nd->aabb_min[0] = nd->aabb_min[1] = nd->aabb_min[2] = FLT_MAX;
    nd->aabb_max[0] = nd->aabb_max[1] = nd->aabb_max[2] = -FLT_MAX;
    float cmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
    float cmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };

    for (uint32_t i = 0u; i < count; ++i) {
        float tmn[3], tmx[3];
        bvh_tri_bounds(&ctx->tris[first + i], tmn, tmx);
        const float* c = &ctx->centroids[(first + i) * 3u];
        for (int k = 0; k < 3; ++k) {
            if (tmn[k] < nd->aabb_min[k]) nd->aabb_min[k] = tmn[k];
            if (tmx[k] > nd->aabb_max[k]) nd->aabb_max[k] = tmx[k];
            if (c[k] < cmin[k]) cmin[k] = c[k];
            if (c[k] > cmax[k]) cmax[k] = c[k];
        }
    }

    if (count <= 4u || ctx->node_count + 2u > ctx->node_cap) {
        nd->left_or_first = first;
        nd->count = count;
        return;
    }

    int axis = 0;
    float ext0 = cmax[0] - cmin[0], ext1 = cmax[1] - cmin[1], ext2 = cmax[2] - cmin[2];
    if (ext1 > ext0 && ext1 >= ext2) axis = 1;
    else if (ext2 > ext0 && ext2 > ext1) axis = 2;

    float split = 0.5f * (cmin[axis] + cmax[axis]);
    uint32_t i = first, j = first + count - 1u;
    while (i <= j) {
        if (ctx->centroids[i * 3u + (uint32_t)axis] < split) {
            i++;
        } else {
            SagePhysBvhTri tmp_t = ctx->tris[i]; ctx->tris[i] = ctx->tris[j]; ctx->tris[j] = tmp_t;
            float tc[3];
            memcpy(tc, &ctx->centroids[i * 3u], 12u);
            memcpy(&ctx->centroids[i * 3u], &ctx->centroids[j * 3u], 12u);
            memcpy(&ctx->centroids[j * 3u], tc, 12u);
            if (j == 0u) break;
            j--;
        }
    }
    uint32_t left_count = i - first;
    if (left_count == 0u || left_count == count) left_count = count / 2u;

    uint32_t left_idx = ctx->node_count;
    ctx->node_count += 2u;
    nd->left_or_first = left_idx;
    nd->count = 0u;
    bvh_build_node(ctx, left_idx, first, left_count);
    bvh_build_node(ctx, left_idx + 1u, first + left_count, count - left_count);
}

SageResult sage_phys_tri_bvh_build(const float* positions_xyz,
                                   uint32_t vertex_count,
                                   const uint32_t* indices,
                                   uint32_t index_count,
                                   SagePhysTriBvh* out_bvh) {
    if (!positions_xyz || !indices || !out_bvh ||
        vertex_count < 3u || index_count < 3u || (index_count % 3u) != 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(out_bvh, 0, sizeof(*out_bvh));
    uint32_t tri_count = index_count / 3u;
    uint32_t max_nodes = tri_count * 2u + 2u;

    SagePhysBvhNode* nodes = (SagePhysBvhNode*)calloc(max_nodes, sizeof(SagePhysBvhNode));
    SagePhysBvhTri* tris = (SagePhysBvhTri*)calloc(tri_count, sizeof(SagePhysBvhTri));
    float* centroids = (float*)malloc((size_t)tri_count * 3u * sizeof(float));
    if (!nodes || !tris || !centroids) {
        free(nodes); free(tris); free(centroids);
        return SAGE_ERR_NOMEM;
    }

    for (uint32_t t = 0u; t < tri_count; ++t) {
        uint32_t i0 = indices[t * 3u + 0u];
        uint32_t i1 = indices[t * 3u + 1u];
        uint32_t i2 = indices[t * 3u + 2u];
        if (i0 >= vertex_count || i1 >= vertex_count || i2 >= vertex_count) {
            free(nodes); free(tris); free(centroids);
            return SAGE_ERR_ARGUMENT;
        }
        memcpy(tris[t].v0, &positions_xyz[i0 * 3u], 12u);
        memcpy(tris[t].v1, &positions_xyz[i1 * 3u], 12u);
        memcpy(tris[t].v2, &positions_xyz[i2 * 3u], 12u);
        float e1[3], e2[3];
        pm_sub3(tris[t].v1, tris[t].v0, e1);
        pm_sub3(tris[t].v2, tris[t].v0, e2);
        pm_cross3(e1, e2, tris[t].normal);
        pm_norm3(tris[t].normal);
        tris[t].orig_tri_index = t;
        for (int k = 0; k < 3; ++k)
            centroids[t * 3u + (uint32_t)k] = (tris[t].v0[k] + tris[t].v1[k] + tris[t].v2[k]) * (1.0f / 3.0f);
    }

    BvhBuildCtx ctx;
    ctx.nodes = nodes;
    ctx.node_count = 1u;
    ctx.node_cap = max_nodes;
    ctx.tris = tris;
    ctx.centroids = centroids;
    bvh_build_node(&ctx, 0u, 0u, tri_count);
    free(centroids);

    out_bvh->nodes = nodes;
    out_bvh->node_count = ctx.node_count;
    out_bvh->tris = tris;
    out_bvh->tri_count = tri_count;
    memcpy(out_bvh->aabb_min, nodes[0].aabb_min, 12u);
    memcpy(out_bvh->aabb_max, nodes[0].aabb_max, 12u);
    out_bvh->memory_bytes = (size_t)ctx.node_count * sizeof(SagePhysBvhNode) +
                            (size_t)tri_count * sizeof(SagePhysBvhTri);
    return SAGE_OK;
}

void sage_phys_tri_bvh_free(SagePhysTriBvh* bvh) {
    if (!bvh) return;
    free(bvh->nodes);
    free(bvh->tris);
    memset(bvh, 0, sizeof(*bvh));
}

static inline float pt_aabb_dist_sq(const float p[3], const float mn[3], const float mx[3]) {
    float d2 = 0.0f;
    for (int k = 0; k < 3; ++k) {
        if (p[k] < mn[k]) { float d = mn[k] - p[k]; d2 += d * d; }
        else if (p[k] > mx[k]) { float d = p[k] - mx[k]; d2 += d * d; }
    }
    return d2;
}

float sage_phys_tri_bvh_closest_point(const SagePhysTriBvh* bvh,
                                      const float p[3],
                                      float out_closest[3],
                                      float out_normal[3]) {
    if (!bvh || bvh->node_count == 0u) return FLT_MAX;
    uint32_t stack[64];
    int sp = 0;
    stack[sp++] = 0u;
    float best_d2 = FLT_MAX;
    float best_q[3] = { 0, 0, 0 };
    float best_n[3] = { 0, 1, 0 };

    while (sp > 0) {
        const SagePhysBvhNode* nd = &bvh->nodes[stack[--sp]];
        if (pt_aabb_dist_sq(p, nd->aabb_min, nd->aabb_max) >= best_d2) continue;
        if (nd->count > 0u) {
            for (uint32_t i = 0u; i < nd->count; ++i) {
                const SagePhysBvhTri* tr = &bvh->tris[nd->left_or_first + i];
                float q[3], diff[3];
                sage_phys_closest_pt_triangle(p, tr->v0, tr->v1, tr->v2, q);
                pm_sub3(p, q, diff);
                float d2 = pm_dot3(diff, diff);
                if (d2 < best_d2) {
                    best_d2 = d2;
                    memcpy(best_q, q, 12u);
                    memcpy(best_n, tr->normal, 12u);
                }
            }
        } else {
            uint32_t l = nd->left_or_first, r = l + 1u;
            float dl = pt_aabb_dist_sq(p, bvh->nodes[l].aabb_min, bvh->nodes[l].aabb_max);
            float dr = pt_aabb_dist_sq(p, bvh->nodes[r].aabb_min, bvh->nodes[r].aabb_max);
            if (dl < dr) {
                if (dr < best_d2 && sp < 64) stack[sp++] = r;
                if (dl < best_d2 && sp < 64) stack[sp++] = l;
            } else {
                if (dl < best_d2 && sp < 64) stack[sp++] = l;
                if (dr < best_d2 && sp < 64) stack[sp++] = r;
            }
        }
    }
    if (out_closest) memcpy(out_closest, best_q, 12u);
    if (out_normal) memcpy(out_normal, best_n, 12u);
    return sqrtf(best_d2);
}

static inline int ray_aabb_hit(const float ro[3], const float inv_d[3],
                               const float mn[3], const float mx[3],
                               float tmin, float tmax) {
    for (int k = 0; k < 3; ++k) {
        float t0 = (mn[k] - ro[k]) * inv_d[k];
        float t1 = (mx[k] - ro[k]) * inv_d[k];
        if (t0 > t1) { float tmp = t0; t0 = t1; t1 = tmp; }
        if (t0 > tmin) tmin = t0;
        if (t1 < tmax) tmax = t1;
        if (tmax < tmin) return 0;
    }
    return 1;
}

int32_t sage_phys_tri_bvh_raycast(const SagePhysTriBvh* bvh,
                                  const float ro[3],
                                  const float rd[3],
                                  float t_min,
                                  float t_max,
                                  float* out_t,
                                  float out_normal[3],
                                  uint32_t* out_tri_idx) {
    if (!bvh || bvh->node_count == 0u) return 0;
    float inv_d[3];
    for (int k = 0; k < 3; ++k)
        inv_d[k] = fabsf(rd[k]) > 1e-8f ? (1.0f / rd[k]) : (rd[k] < 0.0f ? -1e8f : 1e8f);

    uint32_t stack[64];
    int sp = 0;
    if (!ray_aabb_hit(ro, inv_d, bvh->nodes[0].aabb_min, bvh->nodes[0].aabb_max, t_min, t_max)) return 0;
    stack[sp++] = 0u;

    float best_t = t_max;
    int hit = 0;
    uint32_t best_tri = 0u;
    float best_n[3] = { 0, 1, 0 };

    while (sp > 0) {
        const SagePhysBvhNode* nd = &bvh->nodes[stack[--sp]];
        if (!ray_aabb_hit(ro, inv_d, nd->aabb_min, nd->aabb_max, t_min, best_t)) continue;
        if (nd->count > 0u) {
            for (uint32_t i = 0u; i < nd->count; ++i) {
                const SagePhysBvhTri* tr = &bvh->tris[nd->left_or_first + i];
                float e1[3], e2[3], pvec[3], tvec[3], qvec[3];
                pm_sub3(tr->v1, tr->v0, e1); pm_sub3(tr->v2, tr->v0, e2);
                pm_cross3(rd, e2, pvec);
                float det = pm_dot3(e1, pvec);
                if (fabsf(det) < 1e-8f) continue;
                float inv_det = 1.0f / det;
                pm_sub3(ro, tr->v0, tvec);
                float u = pm_dot3(tvec, pvec) * inv_det;
                if (u < 0.0f || u > 1.0f) continue;
                pm_cross3(tvec, e1, qvec);
                float v = pm_dot3(rd, qvec) * inv_det;
                if (v < 0.0f || u + v > 1.0f) continue;
                float t = pm_dot3(e2, qvec) * inv_det;
                if (t >= t_min && t < best_t) {
                    best_t = t;
                    best_tri = tr->orig_tri_index;
                    memcpy(best_n, tr->normal, 12u);
                    hit = 1;
                }
            }
        } else if (sp + 2 <= 64) {
            stack[sp++] = nd->left_or_first + 1u;
            stack[sp++] = nd->left_or_first;
        }
    }
    if (hit) {
        if (out_t) *out_t = best_t;
        if (out_normal) memcpy(out_normal, best_n, 12u);
        if (out_tri_idx) *out_tri_idx = best_tri;
    }
    return hit;
}

static uint32_t bvh_ray_parity_count(const SagePhysTriBvh* bvh, const float ro[3], const float rd[3]) {
    float inv_d[3];
    for (int k = 0; k < 3; ++k) inv_d[k] = 1.0f / rd[k];
    uint32_t stack[64];
    int sp = 0;
    if (!ray_aabb_hit(ro, inv_d, bvh->nodes[0].aabb_min, bvh->nodes[0].aabb_max, 0.0f, 1e6f)) return 0u;
    stack[sp++] = 0u;
    uint32_t hits = 0u;
    while (sp > 0) {
        const SagePhysBvhNode* nd = &bvh->nodes[stack[--sp]];
        if (!ray_aabb_hit(ro, inv_d, nd->aabb_min, nd->aabb_max, 0.0f, 1e6f)) continue;
        if (nd->count > 0u) {
            for (uint32_t i = 0u; i < nd->count; ++i) {
                const SagePhysBvhTri* tr = &bvh->tris[nd->left_or_first + i];
                float e1[3], e2[3], pvec[3], tvec[3], qvec[3];
                pm_sub3(tr->v1, tr->v0, e1); pm_sub3(tr->v2, tr->v0, e2);
                pm_cross3(rd, e2, pvec);
                float det = pm_dot3(e1, pvec);
                if (fabsf(det) < 1e-8f) continue;
                float inv_det = 1.0f / det;
                pm_sub3(ro, tr->v0, tvec);
                float u = pm_dot3(tvec, pvec) * inv_det;
                if (u < 0.0f || u > 1.0f) continue;
                pm_cross3(tvec, e1, qvec);
                float v = pm_dot3(rd, qvec) * inv_det;
                if (v < 0.0f || u + v > 1.0f) continue;
                float t = pm_dot3(e2, qvec) * inv_det;
                if (t > 0.0f) hits++;
            }
        } else if (sp + 2 <= 64) {
            stack[sp++] = nd->left_or_first + 1u;
            stack[sp++] = nd->left_or_first;
        }
    }
    return hits;
}

int32_t sage_phys_tri_bvh_is_inside(const SagePhysTriBvh* bvh, const float p[3]) {
    if (!bvh || bvh->node_count == 0u) return 0;
    for (int k = 0; k < 3; ++k) {
        if (p[k] < bvh->aabb_min[k] - 1e-5f || p[k] > bvh->aabb_max[k] + 1e-5f) return 0;
    }
    /* Three irrational-slope rays for rock-solid edge-immune majority parity vote */
    static const float kDirs[3][3] = {
        {  0.954123f,  0.143217f,  0.262901f },
        {  0.171934f,  0.958711f, -0.226521f },
        { -0.281412f,  0.193102f,  0.939957f }
    };
    int votes = 0;
    for (int r = 0; r < 3; ++r) {
        if ((bvh_ray_parity_count(bvh, p, kDirs[r]) & 1u) != 0u) votes++;
    }
    return votes >= 2 ? 1 : 0;
}

/* =========================================================================
 * 3. Exact Local SAGESDF1 Grid Builder & Analytical Trilinear Sampler
 * =========================================================================*/
SageResult sage_phys_build_mesh_sdf(const float* positions_xyz,
                                    uint32_t vertex_count,
                                    const uint32_t* indices,
                                    uint32_t index_count,
                                    uint32_t resolution,
                                    SagePhysMeshSdf* out_sdf) {
    if (!positions_xyz || !indices || !out_sdf ||
        vertex_count < 3u || index_count < 3u || (index_count % 3u) != 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(out_sdf, 0, sizeof(*out_sdf));
    if (resolution < 12u) resolution = 12u;
    if (resolution > 64u) resolution = 64u;

    SagePhysTriBvh bvh;
    SageResult r = sage_phys_tri_bvh_build(positions_xyz, vertex_count, indices, index_count, &bvh);
    if (r != SAGE_OK) return r;

    float ext[3];
    float max_ext = 0.01f;
    for (int k = 0; k < 3; ++k) {
        ext[k] = fmaxf(bvh.aabb_max[k] - bvh.aabb_min[k], 0.01f);
        if (ext[k] > max_ext) max_ext = ext[k];
    }
    float voxel = max_ext / (float)(resolution - 4u);
    float pad = voxel * 2.0f;

    uint32_t dims[3];
    for (int k = 0; k < 3; ++k) {
        float span = ext[k] + 2.0f * pad;
        uint32_t d = (uint32_t)ceilf(span / voxel) + 1u;
        if (d < 8u) d = 8u;
        if (d > resolution) d = resolution;
        dims[k] = d;
        float center = 0.5f * (bvh.aabb_min[k] + bvh.aabb_max[k]);
        float half_s = 0.5f * (float)(d - 1u) * voxel;
        out_sdf->aabb_min[k] = center - half_s;
        out_sdf->aabb_max[k] = center + half_s;
    }

    size_t count = (size_t)dims[0] * (size_t)dims[1] * (size_t)dims[2];
    float* dists = (float*)malloc(count * sizeof(float));
    if (!dists) {
        sage_phys_tri_bvh_free(&bvh);
        return SAGE_ERR_NOMEM;
    }

    for (uint32_t iz = 0u; iz < dims[2]; ++iz) {
        float pz = out_sdf->aabb_min[2] + (float)iz * voxel;
        for (uint32_t iy = 0u; iy < dims[1]; ++iy) {
            float py = out_sdf->aabb_min[1] + (float)iy * voxel;
            for (uint32_t ix = 0u; ix < dims[0]; ++ix) {
                float p[3] = { out_sdf->aabb_min[0] + (float)ix * voxel, py, pz };
                float d = sage_phys_tri_bvh_closest_point(&bvh, p, NULL, NULL);
                if (sage_phys_tri_bvh_is_inside(&bvh, p)) d = -d;
                dists[((size_t)iz * dims[1] + iy) * dims[0] + ix] = d;
            }
        }
    }

    sage_phys_tri_bvh_free(&bvh);
    out_sdf->dim_x = dims[0];
    out_sdf->dim_y = dims[1];
    out_sdf->dim_z = dims[2];
    out_sdf->voxel_size_m = voxel;
    out_sdf->distances = dists;
    out_sdf->memory_bytes = count * sizeof(float);
    return SAGE_OK;
}

void sage_phys_mesh_sdf_free(SagePhysMeshSdf* sdf) {
    if (!sdf) return;
    free(sdf->distances);
    memset(sdf, 0, sizeof(*sdf));
}

float sage_phys_mesh_sdf_sample(const SagePhysMeshSdf* sdf,
                                const float local_pos[3],
                                float out_grad[3]) {
    if (!sdf || !sdf->distances || sdf->dim_x < 2u || sdf->dim_y < 2u || sdf->dim_z < 2u) {
        if (out_grad) { out_grad[0] = 0.0f; out_grad[1] = 1.0f; out_grad[2] = 0.0f; }
        return 10.0f;
    }
    float cp[3], out_vec[3];
    float ext_d2 = 0.0f;
    for (int k = 0; k < 3; ++k) {
        cp[k] = pm_clampf(local_pos[k], sdf->aabb_min[k], sdf->aabb_max[k]);
        out_vec[k] = local_pos[k] - cp[k];
        ext_d2 += out_vec[k] * out_vec[k];
    }

    float inv_v = 1.0f / fmaxf(sdf->voxel_size_m, 1e-6f);
    float fx = pm_clampf((cp[0] - sdf->aabb_min[0]) * inv_v, 0.0f, (float)(sdf->dim_x - 1u) - 1e-4f);
    float fy = pm_clampf((cp[1] - sdf->aabb_min[1]) * inv_v, 0.0f, (float)(sdf->dim_y - 1u) - 1e-4f);
    float fz = pm_clampf((cp[2] - sdf->aabb_min[2]) * inv_v, 0.0f, (float)(sdf->dim_z - 1u) - 1e-4f);
    uint32_t x0 = (uint32_t)fx, y0 = (uint32_t)fy, z0 = (uint32_t)fz;
    uint32_t x1 = x0 + 1u, y1 = y0 + 1u, z1 = z0 + 1u;
    float tx = fx - (float)x0, ty = fy - (float)y0, tz = fz - (float)z0;
    float ox = 1.0f - tx, oy = 1.0f - ty, oz = 1.0f - tz;

    size_t dx = sdf->dim_x, dy = sdf->dim_y;
    const float* d = sdf->distances;
    float c000 = d[(z0 * dy + y0) * dx + x0];
    float c100 = d[(z0 * dy + y0) * dx + x1];
    float c010 = d[(z0 * dy + y1) * dx + x0];
    float c110 = d[(z0 * dy + y1) * dx + x1];
    float c001 = d[(z1 * dy + y0) * dx + x0];
    float c101 = d[(z1 * dy + y0) * dx + x1];
    float c011 = d[(z1 * dy + y1) * dx + x0];
    float c111 = d[(z1 * dy + y1) * dx + x1];

    float val =
        c000 * ox * oy * oz + c100 * tx * oy * oz +
        c010 * ox * ty * oz + c110 * tx * ty * oz +
        c001 * ox * oy * tz + c101 * tx * oy * tz +
        c011 * ox * ty * tz + c111 * tx * ty * tz;

    if (ext_d2 > 1e-10f) {
        float ed = sqrtf(ext_d2);
        if (out_grad) {
            out_grad[0] = out_vec[0] / ed;
            out_grad[1] = out_vec[1] / ed;
            out_grad[2] = out_vec[2] / ed;
        }
        return fmaxf(val, 0.0f) + ed;
    }

    if (out_grad) {
        /* Analytical trilinear partial derivatives */
        float gx = ((c100 - c000) * oy * oz + (c110 - c010) * ty * oz +
                    (c101 - c001) * oy * tz + (c111 - c011) * ty * tz) * inv_v;
        float gy = ((c010 - c000) * ox * oz + (c110 - c100) * tx * oz +
                    (c011 - c001) * ox * tz + (c111 - c101) * tx * tz) * inv_v;
        float gz = ((c001 - c000) * ox * oy + (c101 - c100) * tx * oy +
                    (c011 - c010) * ox * ty + (c111 - c110) * tx * ty) * inv_v;
        out_grad[0] = gx; out_grad[1] = gy; out_grad[2] = gz;
        pm_norm3(out_grad);
    }
    return val;
}

/* =========================================================================
 * 4. Clean-Room 3D Convex Hull Builder (Incremental Horizon Quickhull)
 * =========================================================================*/
typedef struct QhFace {
    uint32_t v[3];
    double normal[3];
    double d;
    int alive;
} QhFace;

static int qh_make_face_d(const double* pts, uint32_t a, uint32_t b, uint32_t c,
                          const double center[3], QhFace* out_f) {
    const double* pa = &pts[a * 3u];
    const double* pb = &pts[b * 3u];
    const double* pc = &pts[c * 3u];
    double e1[3] = { pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2] };
    double e2[3] = { pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2] };
    double n[3] = {
        e1[1] * e2[2] - e1[2] * e2[1],
        e1[2] * e2[0] - e1[0] * e2[2],
        e1[0] * e2[1] - e1[1] * e2[0]
    };
    double l = sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (l < 1e-14) return 0;
    n[0] /= l; n[1] /= l; n[2] /= l;
    double d = n[0] * pa[0] + n[1] * pa[1] + n[2] * pa[2];
    if (n[0] * center[0] + n[1] * center[1] + n[2] * center[2] > d) {
        uint32_t tmp = b; b = c; c = tmp;
        n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2];
        d = -d;
    }
    out_f->v[0] = a; out_f->v[1] = b; out_f->v[2] = c;
    out_f->normal[0] = n[0]; out_f->normal[1] = n[1]; out_f->normal[2] = n[2];
    out_f->d = d;
    out_f->alive = 1;
    return 1;
}

static int build_convex_hull_3d(const float* pts, uint32_t pt_count, uint32_t max_verts,
                                SagePhysConvexHullData* out_hull) {
    memset(out_hull, 0, sizeof(*out_hull));
    if (!pts || pt_count < 4u) return 0;
    if (max_verts < 8u) max_verts = 8u;
    if (max_verts > 64u) max_verts = 64u;

    /* Compute AABB & extremal indices */
    uint32_t ext_idx[6] = { 0, 0, 0, 0, 0, 0 };
    for (int k = 0; k < 3; ++k) {
        out_hull->aabb_min[k] = FLT_MAX;
        out_hull->aabb_max[k] = -FLT_MAX;
    }
    for (uint32_t i = 0u; i < pt_count; ++i) {
        for (int k = 0; k < 3; ++k) {
            float v = pts[i * 3u + (uint32_t)k];
            if (v < out_hull->aabb_min[k]) { out_hull->aabb_min[k] = v; ext_idx[k * 2] = i; }
            if (v > out_hull->aabb_max[k]) { out_hull->aabb_max[k] = v; ext_idx[k * 2 + 1] = i; }
        }
    }
    double dx = (double)out_hull->aabb_max[0] - (double)out_hull->aabb_min[0];
    double dy = (double)out_hull->aabb_max[1] - (double)out_hull->aabb_min[1];
    double dz = (double)out_hull->aabb_max[2] - (double)out_hull->aabb_min[2];
    double diag = sqrt(dx * dx + dy * dy + dz * dz);
    if (diag < 1e-6) return 0;

    /* Deterministic general-position double-precision working copy (Simulation of Simplicity):
     * guarantees zero coplanar 4-tuples on regular voxel grids & flat faces -> exact 2-manifold! */
    double* wpts = (double*)malloc((size_t)pt_count * 3u * sizeof(double));
    if (!wpts) return 0;
    double jitter_amp = diag * 1e-5;
    for (uint32_t i = 0u; i < pt_count; ++i) {
        uint64_t h0 = ((uint64_t)i * 6364136223846793005ull + 1442695040888963407ull);
        uint64_t h1 = (h0 * 6364136223846793005ull + 1442695040888963407ull);
        uint64_t h2 = (h1 * 6364136223846793005ull + 1442695040888963407ull);
        double jx = ((double)(h0 >> 33) * (1.0 / 2147483648.0) - 0.5) * jitter_amp;
        double jy = ((double)(h1 >> 33) * (1.0 / 2147483648.0) - 0.5) * jitter_amp;
        double jz = ((double)(h2 >> 33) * (1.0 / 2147483648.0) - 0.5) * jitter_amp;
        wpts[i * 3u + 0u] = (double)pts[i * 3u + 0u] + jx;
        wpts[i * 3u + 1u] = (double)pts[i * 3u + 1u] + jy;
        wpts[i * 3u + 2u] = (double)pts[i * 3u + 2u] + jz;
    }

    double eps = diag * 1e-6;

    /* Initial tetrahedron: farthest pair -> farthest from line -> farthest from plane */
    uint32_t i0 = ext_idx[0], i1 = ext_idx[1];
    double best_d2 = -1.0;
    for (int a = 0; a < 6; ++a) {
        for (int b = a + 1; b < 6; ++b) {
            double df0 = wpts[ext_idx[a] * 3u + 0u] - wpts[ext_idx[b] * 3u + 0u];
            double df1 = wpts[ext_idx[a] * 3u + 1u] - wpts[ext_idx[b] * 3u + 1u];
            double df2 = wpts[ext_idx[a] * 3u + 2u] - wpts[ext_idx[b] * 3u + 2u];
            double d2 = df0 * df0 + df1 * df1 + df2 * df2;
            if (d2 > best_d2) { best_d2 = d2; i0 = ext_idx[a]; i1 = ext_idx[b]; }
        }
    }
    if (best_d2 < 1e-14) { free(wpts); return 0; }

    double e01[3] = {
        wpts[i1 * 3u + 0u] - wpts[i0 * 3u + 0u],
        wpts[i1 * 3u + 1u] - wpts[i0 * 3u + 1u],
        wpts[i1 * 3u + 2u] - wpts[i0 * 3u + 2u]
    };
    double e01_len2 = e01[0] * e01[0] + e01[1] * e01[1] + e01[2] * e01[2];
    uint32_t i2 = i0; best_d2 = -1.0;
    for (uint32_t i = 0u; i < pt_count; ++i) {
        double v[3] = {
            wpts[i * 3u + 0u] - wpts[i0 * 3u + 0u],
            wpts[i * 3u + 1u] - wpts[i0 * 3u + 1u],
            wpts[i * 3u + 2u] - wpts[i0 * 3u + 2u]
        };
        double cr[3] = {
            e01[1] * v[2] - e01[2] * v[1],
            e01[2] * v[0] - e01[0] * v[2],
            e01[0] * v[1] - e01[1] * v[0]
        };
        double d2 = (cr[0] * cr[0] + cr[1] * cr[1] + cr[2] * cr[2]) / e01_len2;
        if (d2 > best_d2) { best_d2 = d2; i2 = i; }
    }
    if (best_d2 < 1e-14) { free(wpts); return 0; }

    double e02[3] = {
        wpts[i2 * 3u + 0u] - wpts[i0 * 3u + 0u],
        wpts[i2 * 3u + 1u] - wpts[i0 * 3u + 1u],
        wpts[i2 * 3u + 2u] - wpts[i0 * 3u + 2u]
    };
    double pn[3] = {
        e01[1] * e02[2] - e01[2] * e02[1],
        e01[2] * e02[0] - e01[0] * e02[2],
        e01[0] * e02[1] - e01[1] * e02[0]
    };
    double pnl = sqrt(pn[0] * pn[0] + pn[1] * pn[1] + pn[2] * pn[2]);
    if (pnl < 1e-14) { free(wpts); return 0; }
    pn[0] /= pnl; pn[1] /= pnl; pn[2] /= pnl;
    double pd = pn[0] * wpts[i0 * 3u + 0u] + pn[1] * wpts[i0 * 3u + 1u] + pn[2] * wpts[i0 * 3u + 2u];
    uint32_t i3 = i0; double best_dist = -1.0;
    for (uint32_t i = 0u; i < pt_count; ++i) {
        double dist = fabs(pn[0] * wpts[i * 3u + 0u] + pn[1] * wpts[i * 3u + 1u] + pn[2] * wpts[i * 3u + 2u] - pd);
        if (dist > best_dist) { best_dist = dist; i3 = i; }
    }
    if (best_dist < 1e-11) { free(wpts); return 0; }

    double center[3];
    for (int k = 0; k < 3; ++k)
        center[k] = 0.25 * (wpts[i0 * 3u + (uint32_t)k] + wpts[i1 * 3u + (uint32_t)k] +
                            wpts[i2 * 3u + (uint32_t)k] + wpts[i3 * 3u + (uint32_t)k]);

    uint32_t face_cap = 512u;
    QhFace* faces = (QhFace*)calloc(face_cap, sizeof(QhFace));
    if (!faces) { free(wpts); return 0; }
    uint32_t face_count = 0u;
    qh_make_face_d(wpts, i0, i1, i2, center, &faces[face_count++]);
    qh_make_face_d(wpts, i0, i1, i3, center, &faces[face_count++]);
    qh_make_face_d(wpts, i1, i2, i3, center, &faces[face_count++]);
    qh_make_face_d(wpts, i2, i0, i3, center, &faces[face_count++]);

    uint32_t* horiz_u = (uint32_t*)malloc(face_cap * 3u * sizeof(uint32_t));
    uint32_t* horiz_v = (uint32_t*)malloc(face_cap * 3u * sizeof(uint32_t));
    uint8_t* used_pt = (uint8_t*)calloc(pt_count, 1u);
    if (!horiz_u || !horiz_v || !used_pt) {
        free(wpts); free(faces); free(horiz_u); free(horiz_v); free(used_pt);
        return 0;
    }
    used_pt[i0] = used_pt[i1] = used_pt[i2] = used_pt[i3] = 1u;
    uint32_t added_verts = 4u;

    /* Farthest-point incremental Quickhull capped cleanly at max_verts */
    while (added_verts < max_verts) {
        uint32_t best_pt = UINT32_MAX;
        double best_out = eps;
        for (uint32_t i = 0u; i < pt_count; ++i) {
            if (used_pt[i]) continue;
            const double* p = &wpts[i * 3u];
            double max_f = -1e30;
            for (uint32_t f = 0u; f < face_count; ++f) {
                if (!faces[f].alive) continue;
                double dist = faces[f].normal[0] * p[0] + faces[f].normal[1] * p[1] +
                              faces[f].normal[2] * p[2] - faces[f].d;
                if (dist > max_f) max_f = dist;
            }
            if (max_f > best_out) { best_out = max_f; best_pt = i; }
        }
        if (best_pt == UINT32_MAX) break;
        used_pt[best_pt] = 1u;

        const double* p = &wpts[best_pt * 3u];
        uint32_t vis_count = 0u;
        for (uint32_t f = 0u; f < face_count; ++f) {
            if (!faces[f].alive) continue;
            double dist = faces[f].normal[0] * p[0] + faces[f].normal[1] * p[1] +
                          faces[f].normal[2] * p[2] - faces[f].d;
            if (dist > 0.0) {
                faces[f].alive = 2; /* strictly visible */
                vis_count++;
            }
        }
        if (vis_count == 0u) break;

        /* Collect exact horizon edges: edge (u, v) on visible face whose twin (v, u) is alive & non-visible */
        uint32_t hcount = 0u;
        for (uint32_t f = 0u; f < face_count; ++f) {
            if (faces[f].alive != 2) continue;
            for (int e = 0; e < 3; ++e) {
                uint32_t u = faces[f].v[e];
                uint32_t v = faces[f].v[(e + 1) % 3];
                int twin_nonvis = 0;
                for (uint32_t g = 0u; g < face_count; ++g) {
                    if (g == f || faces[g].alive == 0) continue;
                    if ((faces[g].v[0] == v && faces[g].v[1] == u) ||
                        (faces[g].v[1] == v && faces[g].v[2] == u) ||
                        (faces[g].v[2] == v && faces[g].v[0] == u)) {
                        twin_nonvis = (faces[g].alive == 1);
                        break;
                    }
                }
                if (twin_nonvis && hcount < face_cap * 3u) {
                    horiz_u[hcount] = u;
                    horiz_v[hcount] = v;
                    hcount++;
                }
            }
        }
        if (hcount < 3u) {
            for (uint32_t f = 0u; f < face_count; ++f)
                if (faces[f].alive == 2) faces[f].alive = 1;
            continue;
        }
        for (uint32_t f = 0u; f < face_count; ++f)
            if (faces[f].alive == 2) faces[f].alive = 0;

        /* Compact dead faces periodically */
        if (face_count + hcount >= face_cap) {
            uint32_t dst = 0u;
            for (uint32_t f = 0u; f < face_count; ++f)
                if (faces[f].alive) faces[dst++] = faces[f];
            face_count = dst;
            if (face_count + hcount >= face_cap) {
                uint32_t nc = (face_cap + hcount) * 2u;
                QhFace* nf = (QhFace*)realloc(faces, nc * sizeof(QhFace));
                uint32_t* nhu = (uint32_t*)realloc(horiz_u, nc * 3u * sizeof(uint32_t));
                uint32_t* nhv = (uint32_t*)realloc(horiz_v, nc * 3u * sizeof(uint32_t));
                if (!nf || !nhu || !nhv) {
                    if (nf) faces = nf; if (nhu) horiz_u = nhu; if (nhv) horiz_v = nhv;
                    break;
                }
                faces = nf; horiz_u = nhu; horiz_v = nhv; face_cap = nc;
            }
        }
        for (uint32_t h = 0u; h < hcount; ++h) {
            QhFace nf;
            if (qh_make_face_d(wpts, horiz_u[h], horiz_v[h], best_pt, center, &nf)) {
                faces[face_count++] = nf;
            }
        }
        added_verts++;
    }

    /* Compact unique vertices & face triangles (using ORIGINAL unperturbed pts!) */
    uint32_t* remap = (uint32_t*)malloc(pt_count * sizeof(uint32_t));
    if (!remap) { free(wpts); free(faces); free(horiz_u); free(horiz_v); free(used_pt); return 0; }
    for (uint32_t i = 0u; i < pt_count; ++i) remap[i] = UINT32_MAX;

    uint32_t alive_faces = 0u;
    uint32_t uniq_verts = 0u;
    for (uint32_t f = 0u; f < face_count; ++f) {
        if (!faces[f].alive) continue;
        alive_faces++;
        for (int e = 0; e < 3; ++e) {
            uint32_t vi = faces[f].v[e];
            if (remap[vi] == UINT32_MAX) remap[vi] = uniq_verts++;
        }
    }

    float* out_v = (float*)malloc((size_t)uniq_verts * 3u * sizeof(float));
    uint32_t* out_ix = (uint32_t*)malloc((size_t)alive_faces * 3u * sizeof(uint32_t));
    if (!out_v || !out_ix || uniq_verts < 4u || alive_faces < 4u) {
        free(wpts); free(out_v); free(out_ix); free(remap);
        free(faces); free(horiz_u); free(horiz_v); free(used_pt);
        return 0;
    }

    for (uint32_t i = 0u; i < pt_count; ++i) {
        if (remap[i] != UINT32_MAX) memcpy(&out_v[remap[i] * 3u], &pts[i * 3u], 12u);
    }
    uint32_t ti = 0u;
    double vol = 0.0;
    for (uint32_t f = 0u; f < face_count; ++f) {
        if (!faces[f].alive) continue;
        uint32_t a = remap[faces[f].v[0]], b = remap[faces[f].v[1]], c = remap[faces[f].v[2]];
        out_ix[ti * 3u + 0u] = a; out_ix[ti * 3u + 1u] = b; out_ix[ti * 3u + 2u] = c;
        const float* pa = &out_v[a * 3u];
        const float* pb = &out_v[b * 3u];
        const float* pc = &out_v[c * 3u];
        double cx = (double)pb[1] * pc[2] - (double)pb[2] * pc[1];
        double cy = (double)pb[2] * pc[0] - (double)pb[0] * pc[2];
        double cz = (double)pb[0] * pc[1] - (double)pb[1] * pc[0];
        vol += ((double)pa[0] * cx + (double)pa[1] * cy + (double)pa[2] * cz) / 6.0;
        ti++;
    }

    out_hull->vertices_xyz = out_v;
    out_hull->vertex_count = uniq_verts;
    out_hull->indices = out_ix;
    out_hull->triangle_count = alive_faces;
    out_hull->volume_m3 = (float)fabs(vol);
    out_hull->aabb_min[0] = out_hull->aabb_min[1] = out_hull->aabb_min[2] = FLT_MAX;
    out_hull->aabb_max[0] = out_hull->aabb_max[1] = out_hull->aabb_max[2] = -FLT_MAX;
    for (uint32_t i = 0u; i < uniq_verts; ++i) {
        for (int k = 0; k < 3; ++k) {
            float v = out_v[i * 3u + k];
            if (v < out_hull->aabb_min[k]) out_hull->aabb_min[k] = v;
            if (v > out_hull->aabb_max[k]) out_hull->aabb_max[k] = v;
        }
    }

    free(wpts); free(remap); free(faces); free(horiz_u); free(horiz_v); free(used_pt);
    return 1;
}

static void hull_data_free(SagePhysConvexHullData* h) {
    if (!h) return;
    free(h->vertices_xyz);
    free(h->indices);
    memset(h, 0, sizeof(*h));
}

/* Signed distance from point p to convex hull (negative = inside hull, positive = outside) */
static float hull_signed_distance(const SagePhysConvexHullData* h, const float p[3]) {
    if (!h || h->triangle_count == 0u || !h->vertices_xyz || !h->indices) return FLT_MAX;
    float max_plane = -FLT_MAX;
    for (uint32_t t = 0u; t < h->triangle_count; ++t) {
        const float* a = &h->vertices_xyz[h->indices[t * 3u + 0u] * 3u];
        const float* b = &h->vertices_xyz[h->indices[t * 3u + 1u] * 3u];
        const float* c = &h->vertices_xyz[h->indices[t * 3u + 2u] * 3u];
        float e1[3], e2[3], n[3], ap[3];
        pm_sub3(b, a, e1); pm_sub3(c, a, e2); pm_cross3(e1, e2, n);
        float l = sqrtf(pm_dot3(n, n));
        if (l < 1e-9f) continue;
        n[0] /= l; n[1] /= l; n[2] /= l;
        pm_sub3(p, a, ap);
        float sd = pm_dot3(n, ap);
        if (sd > max_plane) max_plane = sd;
    }
    return max_plane;
}

/* =========================================================================
 * 5. Clean-Room Volumetric Hierarchical Convex Decomposition (Tier B)
 * =========================================================================*/
SagePhysDecompConfig sage_phys_decomp_config_default(void) {
    SagePhysDecompConfig c;
    c.max_hulls = 16u;
    c.max_concavity = 0.004f;
    c.max_verts_per_hull = 32u;
    c.voxel_resolution = 26u;
    c.shrink_wrap_to_render_mesh = 1;
    c.use_meshlet_seeding = 1;
    return c;
}

typedef struct VoxelCluster {
    uint32_t* vox_indices; /* packed (iz * dy + iy) * dx + ix */
    uint32_t count;
    uint32_t empty_inside; /* empty mesh voxels strictly trapped inside convex hull */
    float voxel_vol;
    float hull_vol;
    float concavity;
    float max_depth;
    float hole_pt[3];
    SagePhysConvexHullData hull;
} VoxelCluster;

static void cluster_free(VoxelCluster* cl) {
    free(cl->vox_indices);
    hull_data_free(&cl->hull);
    memset(cl, 0, sizeof(*cl));
}

/* Count empty (non-solid) voxels strictly inside a cluster's convex hull: exact V(CH(C) \ M). */
static uint32_t hull_count_empty_voxels(const SagePhysConvexHullData* h,
                                        const uint8_t* solid,
                                        const uint32_t dims[3],
                                        const float origin[3],
                                        float vox_size,
                                        float* out_max_depth,
                                        float out_hole_pt[3]) {
    if (out_max_depth) *out_max_depth = 0.0f;
    if (out_hole_pt) { out_hole_pt[0] = out_hole_pt[1] = out_hole_pt[2] = 0.0f; }
    if (!h || h->triangle_count < 4u || !h->vertices_xyz || !h->indices) return 0u;

    /* Precompute face planes (nx, ny, nz, d) for fast early-out */
    uint32_t nf = h->triangle_count;
    float planes_stack[128 * 4];
    float* planes = (nf <= 128u) ? planes_stack : (float*)malloc((size_t)nf * 4u * sizeof(float));
    if (!planes) return 0u;
    uint32_t pc = 0u;
    for (uint32_t t = 0u; t < nf; ++t) {
        const float* a = &h->vertices_xyz[h->indices[t * 3u + 0u] * 3u];
        const float* b = &h->vertices_xyz[h->indices[t * 3u + 1u] * 3u];
        const float* c = &h->vertices_xyz[h->indices[t * 3u + 2u] * 3u];
        float e1[3], e2[3], n[3];
        pm_sub3(b, a, e1); pm_sub3(c, a, e2); pm_cross3(e1, e2, n);
        float l = sqrtf(pm_dot3(n, n));
        if (l < 1e-8f) continue;
        n[0] /= l; n[1] /= l; n[2] /= l;
        planes[pc * 4u + 0u] = n[0];
        planes[pc * 4u + 1u] = n[1];
        planes[pc * 4u + 2u] = n[2];
        planes[pc * 4u + 3u] = pm_dot3(n, a);
        pc++;
    }
    if (pc < 4u) {
        if (planes != planes_stack) free(planes);
        return 0u;
    }

    int ix0 = (int)floorf((h->aabb_min[0] - origin[0]) / vox_size);
    int iy0 = (int)floorf((h->aabb_min[1] - origin[1]) / vox_size);
    int iz0 = (int)floorf((h->aabb_min[2] - origin[2]) / vox_size);
    int ix1 = (int)ceilf((h->aabb_max[0] - origin[0]) / vox_size);
    int iy1 = (int)ceilf((h->aabb_max[1] - origin[1]) / vox_size);
    int iz1 = (int)ceilf((h->aabb_max[2] - origin[2]) / vox_size);
    if (ix0 < 0) ix0 = 0; if (iy0 < 0) iy0 = 0; if (iz0 < 0) iz0 = 0;
    if (ix1 >= (int)dims[0]) ix1 = (int)dims[0] - 1;
    if (iy1 >= (int)dims[1]) iy1 = (int)dims[1] - 1;
    if (iz1 >= (int)dims[2]) iz1 = (int)dims[2] - 1;

    const float thresh = -0.005f * vox_size;
    uint32_t empty_cnt = 0u;
    float max_d = 0.0f;
    float best_p[3] = { 0.0f, 0.0f, 0.0f };
    for (int iz = iz0; iz <= iz1; ++iz) {
        float pz = origin[2] + ((float)iz + 0.5f) * vox_size;
        for (int iy = iy0; iy <= iy1; ++iy) {
            float py = origin[1] + ((float)iy + 0.5f) * vox_size;
            size_t row = ((size_t)iz * dims[1] + (size_t)iy) * dims[0];
            for (int ix = ix0; ix <= ix1; ++ix) {
                if (solid[row + (size_t)ix]) continue;
                float px = origin[0] + ((float)ix + 0.5f) * vox_size;
                float max_sd = -FLT_MAX;
                int inside = 1;
                for (uint32_t p = 0u; p < pc; ++p) {
                    float sd = planes[p * 4u + 0u] * px + planes[p * 4u + 1u] * py +
                               planes[p * 4u + 2u] * pz - planes[p * 4u + 3u];
                    if (sd > thresh) { inside = 0; break; }
                    if (sd > max_sd) max_sd = sd;
                }
                if (inside) {
                    empty_cnt++;
                    float depth = -max_sd;
                    if (depth > max_d) {
                        max_d = depth;
                        best_p[0] = px; best_p[1] = py; best_p[2] = pz;
                    }
                }
            }
        }
    }
    if (planes != planes_stack) free(planes);
    if (out_max_depth) *out_max_depth = max_d;
    if (out_hole_pt) { out_hole_pt[0] = best_p[0]; out_hole_pt[1] = best_p[1]; out_hole_pt[2] = best_p[2]; }
    return empty_cnt;
}

static void cluster_eval_hull(VoxelCluster* cl, const uint8_t* solid,
                              const uint32_t dims[3],
                              const float origin[3], float vox_size,
                              float root_vol, float max_ext, uint32_t max_verts) {
    hull_data_free(&cl->hull);
    cl->voxel_vol = (float)cl->count * vox_size * vox_size * vox_size;
    cl->empty_inside = 0u;
    cl->max_depth = 0.0f;
    if (cl->count == 0u) { cl->hull_vol = 0.0f; cl->concavity = 0.0f; return; }

    uint32_t n = cl->count;
    /* Find integer voxel span so thin 1-2 voxel slices keep full physical thickness (+/-0.45*vox_size)
     * and never collapse to a 0-volume wafer that falsely hides cavity empty voxels! */
    uint32_t min_i[3] = { dims[0], dims[1], dims[2] };
    uint32_t max_i[3] = { 0u, 0u, 0u };
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t id = cl->vox_indices[i];
        uint32_t ix = id % dims[0];
        uint32_t iy = (id / dims[0]) % dims[1];
        uint32_t iz = id / (dims[0] * dims[1]);
        if (ix < min_i[0]) min_i[0] = ix; if (ix > max_i[0]) max_i[0] = ix;
        if (iy < min_i[1]) min_i[1] = iy; if (iy > max_i[1]) max_i[1] = iy;
        if (iz < min_i[2]) min_i[2] = iz; if (iz > max_i[2]) max_i[2] = iz;
    }
    int thin_axis = -1;
    for (int k = 0; k < 3; ++k) {
        if (max_i[k] - min_i[k] <= 2u) { thin_axis = k; break; }
    }
    uint32_t pt_n = (thin_axis >= 0) ? (n * 2u) : n;
    float* pts = (float*)malloc((size_t)pt_n * 3u * sizeof(float));
    if (!pts) { cl->hull_vol = cl->voxel_vol; cl->concavity = 0.0f; return; }
    float pad = 0.45f * vox_size;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t id = cl->vox_indices[i];
        uint32_t ix = id % dims[0];
        uint32_t iy = (id / dims[0]) % dims[1];
        uint32_t iz = id / (dims[0] * dims[1]);
        float px = origin[0] + ((float)ix + 0.5f) * vox_size;
        float py = origin[1] + ((float)iy + 0.5f) * vox_size;
        float pz = origin[2] + ((float)iz + 0.5f) * vox_size;
        if (thin_axis >= 0) {
            pts[(i * 2u) * 3u + 0u] = px - (thin_axis == 0 ? pad : 0.0f);
            pts[(i * 2u) * 3u + 1u] = py - (thin_axis == 1 ? pad : 0.0f);
            pts[(i * 2u) * 3u + 2u] = pz - (thin_axis == 2 ? pad : 0.0f);
            pts[(i * 2u + 1u) * 3u + 0u] = px + (thin_axis == 0 ? pad : 0.0f);
            pts[(i * 2u + 1u) * 3u + 1u] = py + (thin_axis == 1 ? pad : 0.0f);
            pts[(i * 2u + 1u) * 3u + 2u] = pz + (thin_axis == 2 ? pad : 0.0f);
        } else {
            pts[i * 3u + 0u] = px;
            pts[i * 3u + 1u] = py;
            pts[i * 3u + 2u] = pz;
        }
    }
    if (build_convex_hull_3d(pts, pt_n, max_verts, &cl->hull)) {
        cl->hull_vol = cl->hull.volume_m3;
        cl->empty_inside = hull_count_empty_voxels(&cl->hull, solid, dims, origin, vox_size,
                                                   &cl->max_depth, cl->hole_pt);
        float empty_vol = (float)cl->empty_inside * vox_size * vox_size * vox_size;
        float vol_conc = (root_vol > 1e-8f) ? (empty_vol / root_vol) : 0.0f;
        float depth_conc = (max_ext > 1e-6f && cl->empty_inside > 0u) ? (cl->max_depth / max_ext) * 0.40f : 0.0f;
        cl->concavity = (vol_conc > depth_conc) ? vol_conc : depth_conc;
    } else {
        cl->hull_vol = cl->voxel_vol;
        cl->concavity = 0.0f;
    }
    free(pts);
}

static void cluster_compute_pca_axes(const VoxelCluster* cl, const uint32_t dims[3],
                                     const float origin[3], float vox_size,
                                     float out_mean[3], float out_axes[3][3]) {
    double mean[3] = { 0, 0, 0 };
    for (uint32_t i = 0u; i < cl->count; ++i) {
        uint32_t id = cl->vox_indices[i];
        double px = origin[0] + ((double)(id % dims[0]) + 0.5) * vox_size;
        double py = origin[1] + ((double)((id / dims[0]) % dims[1]) + 0.5) * vox_size;
        double pz = origin[2] + ((double)(id / (dims[0] * dims[1])) + 0.5) * vox_size;
        mean[0] += px; mean[1] += py; mean[2] += pz;
    }
    double inv = cl->count ? (1.0 / (double)cl->count) : 0.0;
    mean[0] *= inv; mean[1] *= inv; mean[2] *= inv;

    double cov[3][3] = { {0,0,0}, {0,0,0}, {0,0,0} };
    for (uint32_t i = 0u; i < cl->count; ++i) {
        uint32_t id = cl->vox_indices[i];
        double d[3] = {
            origin[0] + ((double)(id % dims[0]) + 0.5) * vox_size - mean[0],
            origin[1] + ((double)((id / dims[0]) % dims[1]) + 0.5) * vox_size - mean[1],
            origin[2] + ((double)(id / (dims[0] * dims[1])) + 0.5) * vox_size - mean[2]
        };
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                cov[r][c] += d[r] * d[c];
    }
    double eval[3], V[3][3];
    jacobi_eigen_3x3(cov, eval, V);
    for (int k = 0; k < 3; ++k) {
        out_mean[k] = (float)mean[k];
        for (int a = 0; a < 3; ++a) out_axes[a][k] = (float)V[k][a];
    }
}

/* Split disconnected 6-neighbor voxel islands inside a cluster so holes/arms separate cleanly */
static uint32_t split_connected_components(VoxelCluster* cl, const uint32_t dims[3],
                                           uint8_t* grid_scratch, uint32_t* queue_scratch,
                                           VoxelCluster* out_clusters, uint32_t max_out) {
    size_t grid_n = (size_t)dims[0] * dims[1] * dims[2];
    for (uint32_t i = 0u; i < cl->count; ++i) grid_scratch[cl->vox_indices[i]] = 1u;

    uint32_t emitted = 0u;
    static const int kOff[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
    for (uint32_t i = 0u; i < cl->count; ++i) {
        uint32_t seed = cl->vox_indices[i];
        if (grid_scratch[seed] != 1u) continue;

        uint32_t qh = 0u, qt = 0u;
        queue_scratch[qt++] = seed;
        grid_scratch[seed] = 2u;
        while (qh < qt) {
            uint32_t cur = queue_scratch[qh++];
            int ix = (int)(cur % dims[0]);
            int iy = (int)((cur / dims[0]) % dims[1]);
            int iz = (int)(cur / (dims[0] * dims[1]));
            for (int n = 0; n < 6; ++n) {
                int nx = ix + kOff[n][0], ny = iy + kOff[n][1], nz = iz + kOff[n][2];
                if (nx < 0 || ny < 0 || nz < 0 ||
                    nx >= (int)dims[0] || ny >= (int)dims[1] || nz >= (int)dims[2]) continue;
                uint32_t nid = ((uint32_t)nz * dims[1] + (uint32_t)ny) * dims[0] + (uint32_t)nx;
                if (grid_scratch[nid] == 1u) {
                    grid_scratch[nid] = 2u;
                    queue_scratch[qt++] = nid;
                }
            }
        }
        if (emitted < max_out) {
            memset(&out_clusters[emitted], 0, sizeof(VoxelCluster));
            out_clusters[emitted].vox_indices = (uint32_t*)malloc(qt * sizeof(uint32_t));
            if (out_clusters[emitted].vox_indices) {
                memcpy(out_clusters[emitted].vox_indices, queue_scratch, qt * sizeof(uint32_t));
                out_clusters[emitted].count = qt;
                emitted++;
            }
        } else if (emitted > 0u) {
            /* Merge tiny leftover into last component if cap hit */
            uint32_t prev = out_clusters[emitted - 1u].count;
            uint32_t* merged = (uint32_t*)realloc(out_clusters[emitted - 1u].vox_indices, (prev + qt) * sizeof(uint32_t));
            if (merged) {
                memcpy(merged + prev, queue_scratch, qt * sizeof(uint32_t));
                out_clusters[emitted - 1u].vox_indices = merged;
                out_clusters[emitted - 1u].count = prev + qt;
            }
        }
    }
    for (uint32_t i = 0u; i < cl->count; ++i) grid_scratch[cl->vox_indices[i]] = 0u;
    (void)grid_n;
    return emitted;
}

SageResult sage_phys_decompose_mesh(const float* positions_xyz,
                                    uint32_t vertex_count,
                                    const uint32_t* indices,
                                    uint32_t index_count,
                                    const SagePhysDecompConfig* config,
                                    SagePhysConvexDecompResult* out_result) {
    if (!positions_xyz || !indices || !out_result ||
        vertex_count < 4u || index_count < 12u || (index_count % 3u) != 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    double t0 = pm_now_ms();
    memset(out_result, 0, sizeof(*out_result));
    SagePhysDecompConfig cfg = config ? *config : sage_phys_decomp_config_default();
    if (cfg.max_hulls < 1u) cfg.max_hulls = 1u;
    if (cfg.max_hulls > 64u) cfg.max_hulls = 64u;
    if (cfg.max_verts_per_hull < 8u) cfg.max_verts_per_hull = 8u;
    if (cfg.max_verts_per_hull > 64u) cfg.max_verts_per_hull = 64u;
    if (cfg.voxel_resolution < 12u) cfg.voxel_resolution = 12u;
    if (cfg.voxel_resolution > 48u) cfg.voxel_resolution = 48u;

    /* Special fast path: single convex hull */
    if (cfg.max_hulls == 1u) {
        SagePhysConvexHullData* h = (SagePhysConvexHullData*)calloc(1u, sizeof(*h));
        if (!h) return SAGE_ERR_NOMEM;
        if (!build_convex_hull_3d(positions_xyz, vertex_count, cfg.max_verts_per_hull, h)) {
            free(h);
            return SAGE_ERR_PHYSICS;
        }
        SagePhysMeshMassProperties mp;
        sage_phys_compute_mesh_mass_properties(positions_xyz, vertex_count, indices, index_count, 1000.0f, &mp);
        out_result->hulls = h;
        out_result->hull_count = 1u;
        out_result->total_hull_volume_m3 = h->volume_m3;
        out_result->source_volume_m3 = mp.signed_volume_m3;
        out_result->max_concavity_error_m =
            sage_phys_measure_concave_fit_error_mm(positions_xyz, vertex_count, indices, index_count, h, 1u) * 0.001f;
        out_result->compute_time_ms = pm_now_ms() - t0;
        return SAGE_OK;
    }

    SagePhysTriBvh bvh;
    SageResult r = sage_phys_tri_bvh_build(positions_xyz, vertex_count, indices, index_count, &bvh);
    if (r != SAGE_OK) return r;

    SagePhysMeshMassProperties mp;
    sage_phys_compute_mesh_mass_properties(positions_xyz, vertex_count, indices, index_count, 1000.0f, &mp);

    float ext[3], max_ext = 0.01f;
    for (int k = 0; k < 3; ++k) {
        ext[k] = fmaxf(bvh.aabb_max[k] - bvh.aabb_min[k], 0.01f);
        if (ext[k] > max_ext) max_ext = ext[k];
    }
    float vox_size = max_ext / (float)cfg.voxel_resolution;
    uint32_t dims[3];
    float origin[3];
    for (int k = 0; k < 3; ++k) {
        uint32_t d = (uint32_t)ceilf(ext[k] / vox_size) + 2u;
        if (d < 4u) d = 4u;
        if (d > cfg.voxel_resolution + 2u) d = cfg.voxel_resolution + 2u;
        dims[k] = d;
        origin[k] = 0.5f * (bvh.aabb_min[k] + bvh.aabb_max[k]) - 0.5f * (float)d * vox_size;
    }

    size_t grid_n = (size_t)dims[0] * dims[1] * dims[2];
    uint8_t* solid = (uint8_t*)calloc(grid_n, 1u);
    uint8_t* scratch = (uint8_t*)calloc(grid_n, 1u);
    uint32_t* queue = (uint32_t*)malloc(grid_n * sizeof(uint32_t));
    if (!solid || !scratch || !queue) {
        free(solid); free(scratch); free(queue);
        sage_phys_tri_bvh_free(&bvh);
        return SAGE_ERR_NOMEM;
    }

    /* 1. Exact solid + thin-surface voxelization */
    float surf_thresh = vox_size * 0.50f;
    uint32_t solid_count = 0u;
    for (uint32_t iz = 0u; iz < dims[2]; ++iz) {
        float pz = origin[2] + ((float)iz + 0.5f) * vox_size;
        for (uint32_t iy = 0u; iy < dims[1]; ++iy) {
            float py = origin[1] + ((float)iy + 0.5f) * vox_size;
            for (uint32_t ix = 0u; ix < dims[0]; ++ix) {
                float p[3] = { origin[0] + ((float)ix + 0.5f) * vox_size, py, pz };
                int inside = sage_phys_tri_bvh_is_inside(&bvh, p);
                if (!inside) {
                    float d = sage_phys_tri_bvh_closest_point(&bvh, p, NULL, NULL);
                    if (d <= surf_thresh) inside = 1;
                }
                if (inside) {
                    size_t id = ((size_t)iz * dims[1] + iy) * dims[0] + ix;
                    solid[id] = 1u;
                    solid_count++;
                }
            }
        }
    }

    if (solid_count < 4u) {
        free(solid); free(scratch); free(queue);
        sage_phys_tri_bvh_free(&bvh);
        SagePhysDecompConfig fallback_cfg = cfg;
        fallback_cfg.max_hulls = 1u;
        return sage_phys_decompose_mesh(positions_xyz, vertex_count, indices, index_count, &fallback_cfg, out_result);
    }

    VoxelCluster clusters[64];
    memset(clusters, 0, sizeof(clusters));
    uint32_t cluster_count = 1u;
    clusters[0].vox_indices = (uint32_t*)malloc(solid_count * sizeof(uint32_t));
    if (!clusters[0].vox_indices) {
        free(solid); free(scratch); free(queue);
        sage_phys_tri_bvh_free(&bvh);
        return SAGE_ERR_NOMEM;
    }
    uint32_t ci = 0u;
    for (size_t id = 0u; id < grid_n; ++id)
        if (solid[id]) clusters[0].vox_indices[ci++] = (uint32_t)id;
    clusters[0].count = ci;
    float root_vol = (float)solid_count * vox_size * vox_size * vox_size;
    cluster_eval_hull(&clusters[0], solid, dims, origin, vox_size, root_vol, max_ext, 24u);

    /* 2. Hierarchical PCA-guided V-HACD splitting + connected-component separation */
    while (cluster_count < cfg.max_hulls) {
        /* Pick cluster with worst concavity (or largest hull excess volume) */
        int worst = -1;
        float worst_score = cfg.max_concavity;
        for (uint32_t c = 0u; c < cluster_count; ++c) {
            if (clusters[c].count < 10u) continue;
            if (clusters[c].concavity > worst_score) {
                worst_score = clusters[c].concavity;
                worst = (int)c;
            }
        }
        if (worst < 0) break;

        VoxelCluster* target = &clusters[worst];
        float mean[3], axes[3][3];
        cluster_compute_pca_axes(target, dims, origin, vox_size, mean, axes);

        /* Candidate directions: 3 PCA axes + 3 world axes */
        float cand_dirs[6][3];
        for (int a = 0; a < 3; ++a) memcpy(cand_dirs[a], axes[a], 12u);
        cand_dirs[3][0] = 1; cand_dirs[3][1] = 0; cand_dirs[3][2] = 0;
        cand_dirs[4][0] = 0; cand_dirs[4][1] = 1; cand_dirs[4][2] = 0;
        cand_dirs[5][0] = 0; cand_dirs[5][1] = 0; cand_dirs[5][2] = 1;

        float* proj = (float*)malloc(target->count * sizeof(float));
        uint32_t* buf_l = (uint32_t*)malloc(target->count * sizeof(uint32_t));
        uint32_t* buf_r = (uint32_t*)malloc(target->count * sizeof(uint32_t));
        if (!proj || !buf_l || !buf_r) { free(proj); free(buf_l); free(buf_r); break; }

        float best_cost = FLT_MAX;
        int best_dir = -1;
        float best_split_val = 0.0f;

        /* Precompute span along all 6 candidate axes so we never pancake a thin ring along its thin axis */
        float axis_pmin[6], axis_pmax[6], max_span = 1e-4f;
        for (int d = 0; d < 6; ++d) {
            float pmin = FLT_MAX, pmax = -FLT_MAX;
            for (uint32_t i = 0u; i < target->count; ++i) {
                uint32_t id = target->vox_indices[i];
                float px = origin[0] + ((float)(id % dims[0]) + 0.5f) * vox_size;
                float py = origin[1] + ((float)((id / dims[0]) % dims[1]) + 0.5f) * vox_size;
                float pz = origin[2] + ((float)(id / (dims[0] * dims[1])) + 0.5f) * vox_size;
                float pr = px * cand_dirs[d][0] + py * cand_dirs[d][1] + pz * cand_dirs[d][2];
                if (pr < pmin) pmin = pr;
                if (pr > pmax) pmax = pr;
            }
            axis_pmin[d] = pmin;
            axis_pmax[d] = pmax;
            if (pmax - pmin > max_span) max_span = pmax - pmin;
        }

        for (int d = 0; d < 6; ++d) {
            float span = axis_pmax[d] - axis_pmin[d];
            if (span < vox_size * 2.2f) continue;
            for (uint32_t i = 0u; i < target->count; ++i) {
                uint32_t id = target->vox_indices[i];
                float px = origin[0] + ((float)(id % dims[0]) + 0.5f) * vox_size;
                float py = origin[1] + ((float)((id / dims[0]) % dims[1]) + 0.5f) * vox_size;
                float pz = origin[2] + ((float)(id / (dims[0] * dims[1])) + 0.5f) * vox_size;
                proj[i] = px * cand_dirs[d][0] + py * cand_dirs[d][1] + pz * cand_dirs[d][2];
            }

            /* Evaluate 5 quantiles + direct cut through deepest cavity point hole_pt */
            float splits[6];
            for (int q = 0; q < 5; ++q) {
                splits[q] = axis_pmin[d] + span * ((float)(q + 1) / 6.0f);
            }
            splits[5] = target->hole_pt[0] * cand_dirs[d][0] +
                        target->hole_pt[1] * cand_dirs[d][1] +
                        target->hole_pt[2] * cand_dirs[d][2];

            for (int q = 0; q < 6; ++q) {
                float sv = splits[q];
                if (sv <= axis_pmin[d] + vox_size * 0.5f || sv >= axis_pmax[d] - vox_size * 0.5f) continue;
                uint32_t nl = 0u, nr = 0u;
                for (uint32_t i = 0u; i < target->count; ++i) {
                    if (proj[i] <= sv) buf_l[nl++] = target->vox_indices[i];
                    else buf_r[nr++] = target->vox_indices[i];
                }
                if (nl < 4u || nr < 4u) continue;
                VoxelCluster tmp_l = { buf_l, nl, 0, 0, 0, 0, 0, {0,0,0}, {0} };
                VoxelCluster tmp_r = { buf_r, nr, 0, 0, 0, 0, 0, {0,0,0}, {0} };
                cluster_eval_hull(&tmp_l, solid, dims, origin, vox_size, root_vol, max_ext, 16u);
                cluster_eval_hull(&tmp_r, solid, dims, origin, vox_size, root_vol, max_ext, 16u);
                float v3 = vox_size * vox_size * vox_size;
                uint32_t sum_empty = tmp_l.empty_inside + tmp_r.empty_inside;
                float empty_cost = (float)sum_empty;
                float depth_cost = 4.0f * (tmp_l.max_depth + tmp_r.max_depth) / vox_size;
                float vol_cost = 0.04f * (tmp_l.hull_vol + tmp_r.hull_vol) / (v3 > 1e-12f ? v3 : 1.0f);
                /* Strongly discourage slicing a ring/bowl along its short axis unless it genuinely eliminates concavity */
                float span_ratio = span / max_span;
                float span_pen = (span_ratio < 0.65f && sum_empty >= (uint32_t)(0.82f * (float)target->empty_inside))
                                     ? (1.5f * (float)(target->empty_inside + 32u) * (1.0f - span_ratio))
                                     : (0.15f * (float)(target->empty_inside + 16u) * (1.0f - span_ratio));
                float balance_pen = 0.015f * fabsf((float)nl - (float)nr);
                float cost = empty_cost + depth_cost + vol_cost + span_pen + balance_pen;
                hull_data_free(&tmp_l.hull);
                hull_data_free(&tmp_r.hull);
                if (cost < best_cost) {
                    best_cost = cost;
                    best_dir = d;
                    best_split_val = sv;
                }
            }
        }

        if (best_dir < 0) {
            free(proj); free(buf_l); free(buf_r);
            target->concavity = 0.0f; /* cannot improve further */
            continue;
        }

        /* Execute best split */
        uint32_t nl = 0u, nr = 0u;
        for (uint32_t i = 0u; i < target->count; ++i) {
            uint32_t id = target->vox_indices[i];
            float px = origin[0] + ((float)(id % dims[0]) + 0.5f) * vox_size;
            float py = origin[1] + ((float)((id / dims[0]) % dims[1]) + 0.5f) * vox_size;
            float pz = origin[2] + ((float)(id / (dims[0] * dims[1])) + 0.5f) * vox_size;
            float pr = px * cand_dirs[best_dir][0] + py * cand_dirs[best_dir][1] + pz * cand_dirs[best_dir][2];
            if (pr <= best_split_val) buf_l[nl++] = id;
            else buf_r[nr++] = id;
        }
        free(proj);

        VoxelCluster halves[2];
        memset(halves, 0, sizeof(halves));
        halves[0].vox_indices = buf_l; halves[0].count = nl;
        halves[1].vox_indices = buf_r; halves[1].count = nr;

        /* Remove target cluster and insert connected components of both halves */
        cluster_free(target);
        clusters[worst] = clusters[--cluster_count];
        memset(&clusters[cluster_count], 0, sizeof(VoxelCluster));

        for (int h = 0; h < 2; ++h) {
            uint32_t room = cfg.max_hulls - cluster_count;
            if (room == 0u) { free(halves[h].vox_indices); continue; }
            uint32_t max_cc = (h == 0 && room > 1u) ? (room - 1u) : room;
            VoxelCluster cc_out[8];
            uint32_t ncc = split_connected_components(&halves[h], dims, scratch, queue, cc_out, max_cc < 8u ? max_cc : 8u);
            free(halves[h].vox_indices);
            for (uint32_t k = 0u; k < ncc && cluster_count < cfg.max_hulls; ++k) {
                cluster_eval_hull(&cc_out[k], solid, dims, origin, vox_size, root_vol, max_ext, 24u);
                clusters[cluster_count++] = cc_out[k];
            }
        }
    }

    /* 3. Build final hulls (optionally shrink-wrapped to exact render-mesh vertices) */
    /* Map each solid voxel to its owning cluster ID */
    uint8_t* vox_owner = scratch;
    memset(vox_owner, 0xFF, grid_n);
    for (uint32_t c = 0u; c < cluster_count; ++c) {
        for (uint32_t i = 0u; i < clusters[c].count; ++i)
            vox_owner[clusters[c].vox_indices[i]] = (uint8_t)c;
    }

    SagePhysConvexHullData* final_hulls = (SagePhysConvexHullData*)calloc(cluster_count, sizeof(*final_hulls));
    if (!final_hulls) {
        for (uint32_t c = 0u; c < cluster_count; ++c) cluster_free(&clusters[c]);
        free(solid); free(scratch); free(queue);
        sage_phys_tri_bvh_free(&bvh);
        return SAGE_ERR_NOMEM;
    }

    /* Collect exact render-mesh vertices per cluster if shrink_wrap_to_render_mesh */
    float** cl_pts = (float**)calloc(cluster_count, sizeof(float*));
    uint32_t* cl_pcnt = (uint32_t*)calloc(cluster_count, sizeof(uint32_t));
    uint32_t* cl_pcap = (uint32_t*)calloc(cluster_count, sizeof(uint32_t));
    if (cfg.shrink_wrap_to_render_mesh && cl_pts && cl_pcnt && cl_pcap) {
        uint32_t tri_count = index_count / 3u;
        /* Assign vertices + triangle edge midpoints to nearest cluster voxel */
        for (uint32_t i = 0u; i < vertex_count + tri_count; ++i) {
            float p[3];
            if (i < vertex_count) {
                memcpy(p, &positions_xyz[i * 3u], 12u);
            } else {
                uint32_t t = i - vertex_count;
                const float* a = &positions_xyz[indices[t * 3u + 0u] * 3u];
                const float* b = &positions_xyz[indices[t * 3u + 1u] * 3u];
                const float* c = &positions_xyz[indices[t * 3u + 2u] * 3u];
                for (int k = 0; k < 3; ++k) p[k] = (a[k] + b[k] + c[k]) * (1.0f / 3.0f);
            }
            int ix = (int)floorf((p[0] - origin[0]) / vox_size);
            int iy = (int)floorf((p[1] - origin[1]) / vox_size);
            int iz = (int)floorf((p[2] - origin[2]) / vox_size);
            uint8_t owner = 0xFFu;
            /* Search immediate 3x3x3 neighborhood for owning voxel */
            float best_d2 = FLT_MAX;
            for (int dz = -1; dz <= 1; ++dz) {
                int nz = iz + dz; if (nz < 0 || nz >= (int)dims[2]) continue;
                for (int dy = -1; dy <= 1; ++dy) {
                    int ny = iy + dy; if (ny < 0 || ny >= (int)dims[1]) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        int nx = ix + dx; if (nx < 0 || nx >= (int)dims[0]) continue;
                        size_t nid = ((size_t)nz * dims[1] + (size_t)ny) * dims[0] + (size_t)nx;
                        uint8_t ow = vox_owner[nid];
                        if (ow == 0xFFu) continue;
                        float vx = origin[0] + ((float)nx + 0.5f) * vox_size - p[0];
                        float vy = origin[1] + ((float)ny + 0.5f) * vox_size - p[1];
                        float vz = origin[2] + ((float)nz + 0.5f) * vox_size - p[2];
                        float d2 = vx * vx + vy * vy + vz * vz;
                        if (d2 < best_d2) { best_d2 = d2; owner = ow; }
                    }
                }
            }
            if (owner < cluster_count) {
                if (cl_pcnt[owner] == cl_pcap[owner]) {
                    uint32_t nc = cl_pcap[owner] ? cl_pcap[owner] * 2u : 64u;
                    float* np = (float*)realloc(cl_pts[owner], (size_t)nc * 3u * sizeof(float));
                    if (!np) continue;
                    cl_pts[owner] = np; cl_pcap[owner] = nc;
                }
                memcpy(&cl_pts[owner][cl_pcnt[owner] * 3u], p, 12u);
                cl_pcnt[owner]++;
            }
        }
    }

    uint32_t out_h = 0u;
    float total_hull_vol = 0.0f;
    for (uint32_t c = 0u; c < cluster_count; ++c) {
        int ok = 0;
        if (cfg.shrink_wrap_to_render_mesh && cl_pts && cl_pcnt[c] >= 6u) {
            ok = build_convex_hull_3d(cl_pts[c], cl_pcnt[c], cfg.max_verts_per_hull, &final_hulls[out_h]);
        }
        if (!ok) {
            /* Rebuild from voxel corners for guaranteed watertight solid volume */
            uint32_t n = clusters[c].count;
            float* vpts = (float*)malloc((size_t)n * 3u * sizeof(float));
            if (vpts) {
                for (uint32_t i = 0u; i < n; ++i) {
                    uint32_t id = clusters[c].vox_indices[i];
                    vpts[i * 3u + 0u] = origin[0] + ((float)(id % dims[0]) + 0.5f) * vox_size;
                    vpts[i * 3u + 1u] = origin[1] + ((float)((id / dims[0]) % dims[1]) + 0.5f) * vox_size;
                    vpts[i * 3u + 2u] = origin[2] + ((float)(id / (dims[0] * dims[1])) + 0.5f) * vox_size;
                }
                ok = build_convex_hull_3d(vpts, n, cfg.max_verts_per_hull, &final_hulls[out_h]);
                free(vpts);
            }
        }
        if (ok) {
            total_hull_vol += final_hulls[out_h].volume_m3;
            out_h++;
        }
        cluster_free(&clusters[c]);
        if (cl_pts) free(cl_pts[c]);
    }
    free(cl_pts); free(cl_pcnt); free(cl_pcap);
    free(solid); free(scratch); free(queue);
    sage_phys_tri_bvh_free(&bvh);

    if (out_h == 0u) {
        free(final_hulls);
        return SAGE_ERR_PHYSICS;
    }
    out_result->hulls = final_hulls;
    out_result->hull_count = out_h;
    out_result->total_hull_volume_m3 = total_hull_vol;
    out_result->source_volume_m3 = mp.signed_volume_m3;
    out_result->max_concavity_error_m =
        sage_phys_measure_concave_fit_error_mm(positions_xyz, vertex_count, indices, index_count, final_hulls, out_h) * 0.001f;
    out_result->compute_time_ms = pm_now_ms() - t0;
    return SAGE_OK;
}

void sage_phys_decomp_free(SagePhysConvexDecompResult* result) {
    if (!result) return;
    if (result->hulls) {
        for (uint32_t i = 0u; i < result->hull_count; ++i)
            hull_data_free(&result->hulls[i]);
        free(result->hulls);
    }
    memset(result, 0, sizeof(*result));
}

float sage_phys_measure_concave_fit_error_mm(const float* positions_xyz,
                                             uint32_t vertex_count,
                                             const uint32_t* indices,
                                             uint32_t index_count,
                                             const SagePhysConvexHullData* hulls,
                                             uint32_t hull_count) {
    if (!positions_xyz || !indices || !hulls || hull_count == 0u) return 0.0f;
    SagePhysTriBvh bvh;
    if (sage_phys_tri_bvh_build(positions_xyz, vertex_count, indices, index_count, &bvh) != SAGE_OK) {
        return 0.0f;
    }
    /* Sample a 16^3 probe grid across the mesh AABB: for every exterior point (outside the
     * render mesh) that lies INSIDE the union of convex hulls, measure how far it is from the
     * true render-mesh surface (exact concavity intrusion depth in meters -> mm). */
    float max_err_m = 0.0f;
    const int N = 16;
    for (int iz = 0; iz < N; ++iz) {
        float tz = ((float)iz + 0.5f) / (float)N;
        float pz = bvh.aabb_min[2] + (bvh.aabb_max[2] - bvh.aabb_min[2]) * tz;
        for (int iy = 0; iy < N; ++iy) {
            float ty = ((float)iy + 0.5f) / (float)N;
            float py = bvh.aabb_min[1] + (bvh.aabb_max[1] - bvh.aabb_min[1]) * ty;
            for (int ix = 0; ix < N; ++ix) {
                float tx = ((float)ix + 0.5f) / (float)N;
                float p[3] = { bvh.aabb_min[0] + (bvh.aabb_max[0] - bvh.aabb_min[0]) * tx, py, pz };
                if (sage_phys_tri_bvh_is_inside(&bvh, p)) continue;
                int inside_any_hull = 0;
                for (uint32_t h = 0u; h < hull_count; ++h) {
                    if (p[0] < hulls[h].aabb_min[0] || p[0] > hulls[h].aabb_max[0] ||
                        p[1] < hulls[h].aabb_min[1] || p[1] > hulls[h].aabb_max[1] ||
                        p[2] < hulls[h].aabb_min[2] || p[2] > hulls[h].aabb_max[2]) continue;
                    if (hull_signed_distance(&hulls[h], p) < -1e-4f) {
                        inside_any_hull = 1;
                        break;
                    }
                }
                if (inside_any_hull) {
                    float d = sage_phys_tri_bvh_closest_point(&bvh, p, NULL, NULL);
                    if (d > max_err_m) max_err_m = d;
                }
            }
        }
    }
    sage_phys_tri_bvh_free(&bvh);
    return max_err_m * 1000.0f; /* meters -> millimeters */
}

SagePhysMeshColliderDesc sage_phys_mesh_collider_desc_default(SagePhysMeshCollisionPolicy policy) {
    SagePhysMeshColliderDesc d;
    memset(&d, 0, sizeof(d));
    d.policy = policy;
    d.density_kg_m3 = 1000.0f;
    d.decomp = sage_phys_decomp_config_default();
    d.sdf_resolution = 28u;
    return d;
}
