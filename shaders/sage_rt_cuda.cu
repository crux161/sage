/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M13/M18 Tier 4 · NVIDIA CUDA / OptiX Full-Spectrum BSDF / BTDF / Random-Walk
 * BSSRDF & Hero-Wavelength Cauchy Dispersion Unbiased Ground-Truth Kernel + Launcher.
 *
 * Reads the exact 256-byte SageMaterialGpu record (16 x float4) shared with
 * sage_render3d, sage_rt_trace.comp, sage_rt_rayquery.comp, and sage_rt_metal.metal.
 */
#include <stdint.h>
#include <math.h>
#include <string.h>

struct CudaBvhNode {
    float aabb_min[3];
    uint32_t left_or_first;
    float aabb_max[3];
    uint32_t count;
};

struct CudaPrim {
    float v0[4];
    float v1[4];
    float v2[4]; /* v2[3] = 1-based material_index (0 = legacy) */
    float albedo_rough[4];
    float emissive_meta[4];
};

/* Exact 256-byte SageMaterialGpu layout (16 x float4) */
struct CudaMaterialGpu {
    float base_color_metallic[4];
    float rough_aniso[4];
    float spec_tint_ior[4];
    float f82_spec_level[4];
    float coat_tint_weight[4];
    float coat_irid[4];
    float sheen_col_weight[4];
    float sheen_trans[4];
    float atten_col_dist[4];
    float sss_col_weight[4];
    float sss_rad_aniso[4];
    float emissive_disp[4];
    float alpha_wet_norm[4];
    float uv_xform[4];
    float phys_acoustic[4];
    uint32_t flags_meta[4];
};

struct CudaRtParams {
    float cam_pos[4];
    float cam_fwd[4];
    float cam_right[4];
    float cam_up[4];
    float sun_dir_fov[4];      /* xyz = sun_dir, w = fov_y_rad */
    float sun_color_aspect[4]; /* rgb = sun_color, w = aspect */
    float sky_zenith[4];
    float sky_horizon[4];
    uint32_t width;
    uint32_t height;
    uint32_t spp;
    uint32_t frame_index;
    uint32_t mat_count;
    uint32_t max_bounces;
    uint32_t enable_dispersion;
    uint32_t enable_random_walk_sss;
    uint32_t sample_offset;
    uint32_t chunk_spp;
    uint32_t is_final_chunk;
    uint32_t pad0;
};

#ifdef __CUDACC__
#include <cuda_runtime.h>

static constexpr float CU_PI = 3.14159265359f;
static constexpr float CU_INV_PI = 0.31830988618f;
static constexpr float CU_TWO_PI = 6.28318530718f;
static constexpr float CU_INV_4PI = 0.07957747155f;
static constexpr float CU_DELTA_ALPHA = 0.0015f;

__device__ static inline float cu_clamp(float x, float lo, float hi) { return fminf(fmaxf(x, lo), hi); }
__device__ static inline float3 cu_f3(float x, float y, float z) { return make_float3(x, y, z); }
__device__ static inline float3 cu_add(float3 a, float3 b) { return cu_f3(a.x + b.x, a.y + b.y, a.z + b.z); }
__device__ static inline float3 cu_sub(float3 a, float3 b) { return cu_f3(a.x - b.x, a.y - b.y, a.z - b.z); }
__device__ static inline float3 cu_mul(float3 a, float3 b) { return cu_f3(a.x * b.x, a.y * b.y, a.z * b.z); }
__device__ static inline float3 cu_scale(float3 a, float s) { return cu_f3(a.x * s, a.y * s, a.z * s); }
__device__ static inline float cu_dot(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
__device__ static inline float3 cu_cross(float3 a, float3 b) {
    return cu_f3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
__device__ static inline float3 cu_norm(float3 a) {
    float l2 = cu_dot(a, a);
    return (l2 > 1e-12f) ? cu_scale(a, rsqrtf(l2)) : cu_f3(0.0f, 1.0f, 0.0f);
}
__device__ static inline float3 cu_mix(float3 a, float3 b, float t) {
    return cu_f3(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t);
}
__device__ static inline float3 cu_reflect(float3 d, float3 n) { return cu_sub(d, cu_scale(n, 2.0f * cu_dot(d, n))); }

__device__ static inline float cu_rng(uint32_t& s) {
    s ^= s << 13u; s ^= s >> 17u; s ^= s << 5u;
    return (float)(s & 0xFFFFFFu) * (1.0f / 16777216.0f);
}
__device__ static inline float cu_mis_power(float a, float b) {
    float a2 = fmaxf(a, 0.0f); a2 *= a2;
    float b2 = fmaxf(b, 0.0f); b2 *= b2;
    return (a2 + b2 > 0.0f) ? (a2 / (a2 + b2)) : 0.0f;
}
__device__ static inline float cu_cauchy_ior(float ior_d, float disp, float lam_nm) {
    if (disp <= 1e-6f) return fmaxf(ior_d, 1.0f);
    const float inv_c2 = 1.0f / (656.3f * 656.3f);
    const float inv_d2 = 1.0f / (587.6f * 587.6f);
    const float inv_f2 = 1.0f / (486.1f * 486.1f);
    float nd = fmaxf(ior_d, 1.0f);
    float B = ((nd - 1.0f) * (disp / 20.0f)) / (inv_f2 - inv_c2);
    return fmaxf(1.0f, nd + B * (1.0f / (lam_nm * lam_nm) - inv_d2));
}
__device__ static inline float3 cu_beer_lambert(float3 ac, float ad, float dist) {
    if (ad <= 1e-4f || dist <= 0.0f) return cu_f3(1.0f, 1.0f, 1.0f);
    return cu_f3(
        cu_clamp(expf(logf(cu_clamp(ac.x, 1e-5f, 1.0f)) * (dist / ad)), 0.0f, 1.0f),
        cu_clamp(expf(logf(cu_clamp(ac.y, 1e-5f, 1.0f)) * (dist / ad)), 0.0f, 1.0f),
        cu_clamp(expf(logf(cu_clamp(ac.z, 1e-5f, 1.0f)) * (dist / ad)), 0.0f, 1.0f));
}
__device__ static inline float cu_fresnel_dielectric(float cos_i, float eta_i, float eta_t) {
    float ci = cu_clamp(fabsf(cos_i), 0.0f, 1.0f);
    float ei = fmaxf(eta_i, 1e-4f), et = fmaxf(eta_t, 1e-4f);
    float eta = ei / et;
    float s2 = eta * eta * fmaxf(0.0f, 1.0f - ci * ci);
    if (s2 >= 1.0f) return 1.0f;
    float ct = sqrtf(fmaxf(0.0f, 1.0f - s2));
    float rp = (et * ci - ei * ct) / fmaxf(et * ci + ei * ct, 1e-8f);
    float rs = (ei * ci - et * ct) / fmaxf(ei * ci + et * ct, 1e-8f);
    return cu_clamp(0.5f * (rp * rp + rs * rs), 0.0f, 1.0f);
}
__device__ static inline float3 cu_fresnel_f82(float cos_t, float3 f0, float3 f82) {
    const float mu_bar = 1.0f / 7.0f, om_bar = 6.0f / 7.0f;
    const float p5_bar = om_bar * om_bar * om_bar * om_bar * om_bar;
    const float denom = mu_bar * p5_bar * om_bar;
    float mu = cu_clamp(cos_t, 0.0f, 1.0f), om = 1.0f - mu;
    float om5 = om * om * om * om * om, om6 = om5 * om;
    float3 r0 = cu_f3(cu_clamp(f0.x, 0.0f, 1.0f), cu_clamp(f0.y, 0.0f, 1.0f), cu_clamp(f0.z, 0.0f, 1.0f));
    float3 t82 = cu_f3(cu_clamp(f82.x, 0.0f, 1.0f), cu_clamp(f82.y, 0.0f, 1.0f), cu_clamp(f82.z, 0.0f, 1.0f));
    float3 fb = cu_f3(r0.x + (1.0f - r0.x) * p5_bar, r0.y + (1.0f - r0.y) * p5_bar, r0.z + (1.0f - r0.z) * p5_bar);
    float3 b = cu_f3(fb.x * (1.0f - t82.x) / denom, fb.y * (1.0f - t82.y) / denom, fb.z * (1.0f - t82.z) / denom);
    return cu_f3(cu_clamp(r0.x + (1.0f - r0.x) * om5 - b.x * mu * om6, 0.0f, 1.0f),
                 cu_clamp(r0.y + (1.0f - r0.y) * om5 - b.y * mu * om6, 0.0f, 1.0f),
                 cu_clamp(r0.z + (1.0f - r0.z) * om5 - b.z * mu * om6, 0.0f, 1.0f));
}
__device__ static inline void cu_build_onb(float3 n, float rot, float3& T, float3& B) {
    float s = (n.z >= 0.0f) ? 1.0f : -1.0f;
    float a = -1.0f / (s + n.z);
    float b = n.x * n.y * a;
    float3 t0 = cu_f3(1.0f + s * n.x * n.x * a, s * b, -s * n.x);
    float3 b0 = cu_f3(b, s + n.y * n.y * a, -n.y);
    if (fabsf(rot) > 1e-4f) {
        float cr = cosf(rot), sr = sinf(rot);
        T = cu_add(cu_scale(t0, cr), cu_scale(b0, sr));
        B = cu_add(cu_scale(t0, -sr), cu_scale(b0, cr));
    } else { T = t0; B = b0; }
}
__device__ static inline float3 cu_eval_sky(const CudaRtParams& P, float3 d) {
    float t = cu_clamp(d.y * 0.5f + 0.5f, 0.0f, 1.0f);
    float3 col = cu_f3(
        P.sky_horizon[0] + (P.sky_zenith[0] - P.sky_horizon[0]) * t,
        P.sky_horizon[1] + (P.sky_zenith[1] - P.sky_horizon[1]) * t,
        P.sky_horizon[2] + (P.sky_zenith[2] - P.sky_horizon[2]) * t);
    float sd = fmaxf(0.0f, d.x * P.sun_dir_fov[0] + d.y * P.sun_dir_fov[1] + d.z * P.sun_dir_fov[2]);
    float h = powf(sd, 64.0f) * 2.5f;
    return cu_f3(col.x + P.sun_color_aspect[0] * h, col.y + P.sun_color_aspect[1] * h, col.z + P.sun_color_aspect[2] * h);
}

struct CuHit {
    bool ok;
    float t;
    float3 pos;
    float3 nrm;
    float3 albedo;
    float3 emissive;
    float rough;
    uint32_t mat_idx;
};

__device__ static inline bool cu_slab_hit(const float mn[3], const float mx[3], float3 ro, float3 inv_d, float tmin, float tmax) {
    float t0x = (mn[0] - ro.x) * inv_d.x, t1x = (mx[0] - ro.x) * inv_d.x;
    float t0y = (mn[1] - ro.y) * inv_d.y, t1y = (mx[1] - ro.y) * inv_d.y;
    float t0z = (mn[2] - ro.z) * inv_d.z, t1z = (mx[2] - ro.z) * inv_d.z;
    float tn = fmaxf(tmin, fmaxf(fminf(t0x, t1x), fmaxf(fminf(t0y, t1y), fminf(t0z, t1z))));
    float tf = fminf(tmax, fminf(fmaxf(t0x, t1x), fminf(fmaxf(t0y, t1y), fmaxf(t0z, t1z))));
    return tf >= tn;
}

__device__ static CuHit cu_trace_bvh(
    const CudaBvhNode* nodes, uint32_t node_count, const CudaPrim* prims,
    float3 ro, float3 rd, float tmin, float tmax)
{
    CuHit best;
    best.ok = false; best.t = tmax; best.pos = cu_f3(0,0,0); best.nrm = cu_f3(0,1,0);
    best.albedo = cu_f3(0,0,0); best.emissive = cu_f3(0,0,0); best.rough = 1.0f; best.mat_idx = 0u;
    if (!nodes || node_count == 0u || !prims) return best;

    float3 inv_d = cu_f3(1.0f / (fabsf(rd.x) > 1e-6f ? rd.x : (rd.x < 0.0f ? -1e-6f : 1e-6f)),
                         1.0f / (fabsf(rd.y) > 1e-6f ? rd.y : (rd.y < 0.0f ? -1e-6f : 1e-6f)),
                         1.0f / (fabsf(rd.z) > 1e-6f ? rd.z : (rd.z < 0.0f ? -1e-6f : 1e-6f)));
    uint32_t stack[32];
    int sp = 0;
    stack[sp++] = 0u;

    while (sp > 0) {
        uint32_t ni = stack[--sp];
        if (ni >= node_count) continue;
        const CudaBvhNode& nd = nodes[ni];
        if (!cu_slab_hit(nd.aabb_min, nd.aabb_max, ro, inv_d, tmin, best.t)) continue;
        if (nd.count > 0u) {
            for (uint32_t i = 0u; i < nd.count; ++i) {
                const CudaPrim& pr = prims[nd.left_or_first + i];
                int ptype = (int)floorf(pr.emissive_meta[3] + 0.0001f);
                float ht = -1.0f;
                float3 hn = cu_f3(0,1,0);
                if (ptype == 0) { /* Triangle */
                    float3 p0 = cu_f3(pr.v0[0], pr.v0[1], pr.v0[2]);
                    float3 e1 = cu_sub(cu_f3(pr.v1[0], pr.v1[1], pr.v1[2]), p0);
                    float3 e2 = cu_sub(cu_f3(pr.v2[0], pr.v2[1], pr.v2[2]), p0);
                    float3 pvec = cu_cross(rd, e2);
                    float det = cu_dot(e1, pvec);
                    if (fabsf(det) > 1e-7f) {
                        float idet = 1.0f / det;
                        float3 tvec = cu_sub(ro, p0);
                        float u = cu_dot(tvec, pvec) * idet;
                        if (u >= 0.0f && u <= 1.0f) {
                            float3 qvec = cu_cross(tvec, e1);
                            float v = cu_dot(rd, qvec) * idet;
                            if (v >= 0.0f && u + v <= 1.0f) {
                                float t = cu_dot(e2, qvec) * idet;
                                if (t >= tmin && t < best.t) { ht = t; hn = cu_norm(cu_cross(e1, e2)); }
                            }
                        }
                    }
                } else if (ptype == 1) { /* AABB Box */
                    float t0x = (pr.v0[0] - ro.x) * inv_d.x, t1x = (pr.v1[0] - ro.x) * inv_d.x;
                    float t0y = (pr.v0[1] - ro.y) * inv_d.y, t1y = (pr.v1[1] - ro.y) * inv_d.y;
                    float t0z = (pr.v0[2] - ro.z) * inv_d.z, t1z = (pr.v1[2] - ro.z) * inv_d.z;
                    float mnx = fminf(t0x, t1x), mxx = fmaxf(t0x, t1x);
                    float mny = fminf(t0y, t1y), mxy = fmaxf(t0y, t1y);
                    float mnz = fminf(t0z, t1z), mxz = fmaxf(t0z, t1z);
                    float tn = fmaxf(mnx, fmaxf(mny, mnz));
                    float tf = fminf(mxx, fminf(mxy, mxz));
                    if (tf >= fmaxf(tn, tmin)) {
                        float t = (tn >= tmin) ? tn : tf;
                        if (t < best.t) {
                            ht = t;
                            float3 hp = cu_add(ro, cu_scale(rd, t));
                            float eps = 1e-3f;
                            if (fabsf(hp.x - pr.v0[0]) < eps) hn = cu_f3(-1,0,0);
                            else if (fabsf(hp.x - pr.v1[0]) < eps) hn = cu_f3(1,0,0);
                            else if (fabsf(hp.y - pr.v0[1]) < eps) hn = cu_f3(0,-1,0);
                            else if (fabsf(hp.y - pr.v1[1]) < eps) hn = cu_f3(0,1,0);
                            else if (fabsf(hp.z - pr.v0[2]) < eps) hn = cu_f3(0,0,-1);
                            else hn = cu_f3(0,0,1);
                        }
                    }
                } else { /* Sphere */
                    float3 c = cu_f3(pr.v0[0], pr.v0[1], pr.v0[2]);
                    float rad = pr.v0[3];
                    float3 oc = cu_sub(ro, c);
                    float b = cu_dot(oc, rd);
                    float disc = b * b - (cu_dot(oc, oc) - rad * rad);
                    if (disc >= 0.0f) {
                        float sq = sqrtf(disc);
                        float t = -b - sq;
                        if (t < tmin) t = -b + sq;
                        if (t >= tmin && t < best.t) {
                            ht = t;
                            hn = cu_norm(cu_sub(cu_add(ro, cu_scale(rd, t)), c));
                        }
                    }
                }
                if (ht >= tmin && ht < best.t) {
                    best.ok = true; best.t = ht; best.pos = cu_add(ro, cu_scale(rd, ht));
                    best.nrm = hn; best.albedo = cu_f3(pr.albedo_rough[0], pr.albedo_rough[1], pr.albedo_rough[2]);
                    best.rough = pr.albedo_rough[3];
                    best.emissive = cu_f3(pr.emissive_meta[0], pr.emissive_meta[1], pr.emissive_meta[2]);
                    best.mat_idx = (uint32_t)(pr.v2[3] + 0.5f);
                }
            }
        } else {
            if (sp + 2 <= 32) { stack[sp++] = nd.left_or_first + 1u; stack[sp++] = nd.left_or_first; }
        }
    }
    return best;
}

__device__ static inline float cu_hg_eval(float ct, float g_in) {
    float g = cu_clamp(g_in, -0.99f, 0.99f);
    float d = fmaxf(1.0f + g * g - 2.0f * g * cu_clamp(ct, -1.0f, 1.0f), 1e-6f);
    return CU_INV_4PI * (1.0f - g * g) / (d * sqrtf(d));
}
__device__ static inline float3 cu_hg_sample(float3 dir_in, float g_in, float u1, float u2) {
    float g = cu_clamp(g_in, -0.99f, 0.99f);
    float ct = (fabsf(g) < 1e-4f) ? (1.0f - 2.0f * u1)
        : cu_clamp((1.0f + g * g - powf((1.0f - g * g) / fmaxf(1.0f - g + 2.0f * g * u1, 1e-6f), 2.0f)) / (2.0f * g), -1.0f, 1.0f);
    float st = sqrtf(fmaxf(0.0f, 1.0f - ct * ct)), phi = CU_TWO_PI * u2;
    float3 T, B; cu_build_onb(dir_in, 0.0f, T, B);
    return cu_norm(cu_add(cu_add(cu_scale(T, st * cosf(phi)), cu_scale(B, st * sinf(phi))), cu_scale(dir_in, ct)));
}

__device__ static inline uint32_t cu_classify_lobe(const CudaMaterialGpu& m) {
    if (m.sheen_trans[2] > 0.15f) return 4u;
    if (m.coat_tint_weight[3] > 0.15f) return 3u;
    if (m.sss_col_weight[3] > 0.15f) return 5u;
    if (m.sheen_col_weight[3] > 0.15f) return 6u;
    if (m.base_color_metallic[3] > 0.5f || m.rough_aniso[0] < 0.25f) return 2u;
    return 1u;
}

__device__ static inline float3 cu_ggx_sample_vndf(float3 wo_in, float ax, float ay, float u1, float u2) {
    float3 v = (wo_in.z < 0.0f) ? cu_scale(wo_in, -1.0f) : wo_in;
    float3 vh = cu_norm(cu_f3(ax * v.x, ay * v.y, fmaxf(v.z, 1e-6f)));
    float lensq = vh.x * vh.x + vh.y * vh.y;
    float3 t1v = (lensq > 1e-12f) ? cu_scale(cu_f3(-vh.y, vh.x, 0.0f), rsqrtf(lensq)) : cu_f3(1.0f, 0.0f, 0.0f);
    float3 t2v = cu_cross(vh, t1v);
    float r = sqrtf(cu_clamp(u1, 0.0f, 0.999999f)), phi = CU_TWO_PI * cu_clamp(u2, 0.0f, 0.999999f);
    float t1 = r * cosf(phi), t2 = r * sinf(phi);
    float s = 0.5f * (1.0f + vh.z);
    t2 = (1.0f - s) * sqrtf(fmaxf(0.0f, 1.0f - t1 * t1)) + s * t2;
    float tz = sqrtf(fmaxf(0.0f, 1.0f - t1 * t1 - t2 * t2));
    float3 nh = cu_add(cu_add(cu_scale(t1v, t1), cu_scale(t2v, t2)), cu_scale(vh, tz));
    return cu_norm(cu_f3(ax * nh.x, ay * nh.y, fmaxf(0.0f, nh.z)));
}
__device__ static inline float cu_ggx_d(float3 h, float ax, float ay) {
    if (h.z <= 0.0f) return 0.0f;
    float hx = h.x / ax, hy = h.y / ay, e = hx * hx + hy * hy + h.z * h.z;
    return 1.0f / fmaxf(CU_PI * ax * ay * e * e, 1e-20f);
}
__device__ static inline float cu_ggx_lambda(float3 w, float ax, float ay) {
    float az = fabsf(w.z);
    if (az <= 1e-6f) return 1e6f;
    return 0.5f * (-1.0f + sqrtf(1.0f + fmaxf(0.0f, (ax * ax * w.x * w.x + ay * ay * w.y * w.y) / (az * az))));
}
__device__ static inline float cu_ggx_g2(float3 wo, float3 wi, float ax, float ay) {
    return 1.0f / (1.0f + cu_ggx_lambda(wo, ax, ay) + cu_ggx_lambda(wi, ax, ay));
}
__device__ static inline float cu_ggx_g1(float3 w, float ax, float ay) {
    return 1.0f / (1.0f + cu_ggx_lambda(w, ax, ay));
}

__device__ static int cu_random_walk(
    const CudaBvhNode* nodes, uint32_t node_count, const CudaPrim* prims, const CudaRtParams& P,
    const CudaMaterialGpu& mat, uint32_t mat_idx, float ext_ior, float3 entry_pos, float3 entry_nrm,
    float3 inc_rd, float3 sun_dir, uint32_t ch, uint32_t& rng,
    float3& exit_pos, float3& exit_nrm, float3& exit_dir, float& exit_pdf, bool& diff_exit, float& weight, float& in_vol_nee)
{
    float rad = mat.sss_rad_aniso[ch];
    float alb = cu_clamp(mat.sss_col_weight[ch], 0.0f, 1.0f);
    float sun_c = P.sun_color_aspect[ch];
    float sigma_t = 1.0f / fmaxf(rad, 0.0001f);
    float alpha = (alb >= 0.99999f) ? 1.0f
        : cu_clamp((1.0f - expf(-5.09406f * alb + 2.61188f * alb * alb - 4.31805f * alb * alb * alb)) / 0.9988864f, 0.0f, 1.0f);
    float mat_ior = fmaxf(mat.spec_tint_ior[3], 1.0f);
    bool idx_match = fabsf(mat_ior - ext_ior) <= 1e-3f;
    float3 inward = cu_scale(entry_nrm, -1.0f);
    float3 dir;
    if (idx_match) dir = cu_norm(inc_rd);
    else {
        float3 T, B; cu_build_onb(inward, 0.0f, T, B);
        float u = cu_rng(rng), phi = CU_TWO_PI * cu_rng(rng), r = sqrtf(u);
        dir = cu_norm(cu_add(cu_add(cu_scale(T, r * cosf(phi)), cu_scale(B, r * sinf(phi))), cu_scale(inward, sqrtf(fmaxf(0.0f, 1.0f - u)))));
    }
    float3 pos = cu_add(entry_pos, cu_scale(inward, 0.0002f));
    float thr = 1.0f; in_vol_nee = 0.0f; diff_exit = false; exit_pdf = 0.0f; weight = 0.0f;
    exit_pos = pos; exit_nrm = entry_nrm; exit_dir = dir;

    for (uint32_t step = 0u; step < 128u; ++step) {
        float dist = -logf(1.0f - cu_clamp(cu_rng(rng), 0.0f, 0.999999f)) / sigma_t;
        CuHit h = cu_trace_bvh(nodes, node_count, prims, pos, dir, 0.00005f, dist);
        if (h.ok) {
            if (h.mat_idx != mat_idx) {
                exit_pos = cu_add(pos, cu_scale(dir, fmaxf(0.0f, h.t - 0.0001f)));
                exit_nrm = h.nrm; exit_dir = dir; weight = thr; return 2;
            }
            if (cu_dot(h.nrm, dir) <= 0.0f) { pos = cu_add(h.pos, cu_scale(dir, 0.0002f)); continue; }
            if (idx_match) { exit_pos = cu_add(h.pos, cu_scale(h.nrm, 0.0002f)); exit_nrm = h.nrm; exit_dir = dir; weight = thr; return 1; }
            float fr = cu_fresnel_dielectric(fabsf(cu_dot(dir, h.nrm)), mat_ior, ext_ior);
            if (cu_rng(rng) < fr) { dir = cu_norm(cu_reflect(dir, h.nrm)); pos = cu_sub(h.pos, cu_scale(h.nrm, 0.0002f)); }
            else {
                float3 T, B; cu_build_onb(h.nrm, 0.0f, T, B);
                float u1 = cu_rng(rng), u2 = cu_rng(rng), r = sqrtf(u1), phi = CU_TWO_PI * u2, cz = sqrtf(fmaxf(1e-6f, 1.0f - u1));
                exit_dir = cu_norm(cu_add(cu_add(cu_scale(T, r * cosf(phi)), cu_scale(B, r * sinf(phi))), cu_scale(h.nrm, cz)));
                exit_pos = cu_add(h.pos, cu_scale(h.nrm, 0.0002f)); exit_nrm = h.nrm;
                exit_pdf = cz * CU_INV_PI; diff_exit = true; weight = thr; return 1;
            }
        } else {
            pos = cu_add(pos, cu_scale(dir, dist));
            thr *= alpha; if (thr <= 1e-6f) break;
            if (idx_match && sun_c > 1e-6f) {
                CuHit bh = cu_trace_bvh(nodes, node_count, prims, pos, sun_dir, 0.00005f, 100.0f);
                if (bh.ok && bh.mat_idx == mat_idx && cu_dot(bh.nrm, sun_dir) > 0.0f) {
                    CuHit sh = cu_trace_bvh(nodes, node_count, prims, cu_add(bh.pos, cu_scale(bh.nrm, 0.0002f)), sun_dir, 0.0001f, 200.0f);
                    if (!sh.ok) in_vol_nee += thr * expf(-sigma_t * bh.t) * cu_hg_eval(cu_dot(dir, sun_dir), mat.sss_rad_aniso[3]) * sun_c;
                }
            }
            float u1 = cu_rng(rng), u2 = cu_rng(rng);
            dir = cu_hg_sample(dir, mat.sss_rad_aniso[3], u1, u2);
        }
        if (step >= 6u) {
            float surv = cu_clamp(thr, 0.05f, 0.95f);
            if (cu_rng(rng) >= surv) break;
            thr /= surv;
        }
    }
    return 0;
}

extern "C" __global__ void sage_rt_cuda_pathtrace_kernel(
    const CudaBvhNode* __restrict__ nodes,
    uint32_t node_count,
    const CudaPrim* __restrict__ prims,
    uint32_t prim_count,
    const CudaMaterialGpu* __restrict__ materials,
    CudaRtParams P,
    float* __restrict__ out_radiance_rgba,
    float* __restrict__ out_normal_rough,
    float* __restrict__ out_albedo_depth,
    float* __restrict__ out_diffuse_rgba,
    float* __restrict__ out_specular_rgba,
    float* __restrict__ out_transmission_rgba,
    float* __restrict__ out_diff_albedo,
    float* __restrict__ out_spec_albedo,
    uint8_t* __restrict__ out_miss_mask,
    uint8_t* __restrict__ out_lobe_mask)
{
    (void)prim_count;
    uint32_t px = blockIdx.x * blockDim.x + threadIdx.x;
    uint32_t py = blockIdx.y * blockDim.y + threadIdx.y;
    if (px >= P.width || py >= P.height) return;
    uint32_t idx = py * P.width + px;

    float u = (((float)px + 0.5f) / (float)P.width) * 2.0f - 1.0f;
    float v = 1.0f - (((float)py + 0.5f) / (float)P.height) * 2.0f;
    float half_h = tanf(P.sun_dir_fov[3] * 0.5f);
    float half_w = half_h * P.sun_color_aspect[3];
    float3 primary_rd = cu_norm(cu_f3(
        P.cam_fwd[0] + P.cam_right[0] * (u * half_w) + P.cam_up[0] * (v * half_h),
        P.cam_fwd[1] + P.cam_right[1] * (u * half_w) + P.cam_up[1] * (v * half_h),
        P.cam_fwd[2] + P.cam_right[2] * (u * half_w) + P.cam_up[2] * (v * half_h)));
    float3 cam_pos = cu_f3(P.cam_pos[0], P.cam_pos[1], P.cam_pos[2]);
    float3 sun_dir = cu_norm(cu_f3(P.sun_dir_fov[0], P.sun_dir_fov[1], P.sun_dir_fov[2]));
    float3 sun_col = cu_f3(P.sun_color_aspect[0], P.sun_color_aspect[1], P.sun_color_aspect[2]);

    CuHit ph = cu_trace_bvh(nodes, node_count, prims, cam_pos, primary_rd, 0.0001f, 200.0f);
    if (!ph.ok) {
        float3 sky = cu_eval_sky(P, primary_rd);
        out_radiance_rgba[idx * 4u + 0u] = sky.x; out_radiance_rgba[idx * 4u + 1u] = sky.y;
        out_radiance_rgba[idx * 4u + 2u] = sky.z; out_radiance_rgba[idx * 4u + 3u] = 1.0f;
        out_diffuse_rgba[idx * 4u + 0u] = sky.x; out_diffuse_rgba[idx * 4u + 1u] = sky.y;
        out_diffuse_rgba[idx * 4u + 2u] = sky.z; out_diffuse_rgba[idx * 4u + 3u] = 1.0f;
        for (int k = 0; k < 3; ++k) { out_specular_rgba[idx * 4u + k] = 0.0f; out_transmission_rgba[idx * 4u + k] = 0.0f; }
        out_specular_rgba[idx * 4u + 3u] = 1.0f; out_transmission_rgba[idx * 4u + 3u] = 1.0f;
        for (int k = 0; k < 4; ++k) { out_diff_albedo[idx * 4u + k] = 1.0f; out_spec_albedo[idx * 4u + k] = 1.0f; }
        out_normal_rough[idx * 4u + 0u] = 0.0f; out_normal_rough[idx * 4u + 1u] = 1.0f;
        out_normal_rough[idx * 4u + 2u] = 0.0f; out_normal_rough[idx * 4u + 3u] = 1.0f;
        out_albedo_depth[idx * 4u + 0u] = sky.x; out_albedo_depth[idx * 4u + 1u] = sky.y;
        out_albedo_depth[idx * 4u + 2u] = sky.z; out_albedo_depth[idx * 4u + 3u] = 0.0f;
        out_miss_mask[idx] = 0u; out_lobe_mask[idx] = 0u;
        return;
    }

    float3 gn = (cu_dot(ph.nrm, primary_rd) > 0.0f) ? cu_scale(ph.nrm, -1.0f) : ph.nrm;
    out_normal_rough[idx * 4u + 0u] = gn.x; out_normal_rough[idx * 4u + 1u] = gn.y;
    out_normal_rough[idx * 4u + 2u] = gn.z; out_normal_rough[idx * 4u + 3u] = ph.rough;
    out_albedo_depth[idx * 4u + 0u] = ph.albedo.x; out_albedo_depth[idx * 4u + 1u] = ph.albedo.y;
    out_albedo_depth[idx * 4u + 2u] = ph.albedo.z; out_albedo_depth[idx * 4u + 3u] = ph.t;
    out_miss_mask[idx] = 1u;

    uint32_t lobe_id = (ph.mat_idx > 0u && ph.mat_idx <= P.mat_count && materials)
        ? cu_classify_lobe(materials[ph.mat_idx - 1u]) : (ph.rough < 0.25f ? 2u : 1u);
    out_lobe_mask[idx] = (uint8_t)lobe_id;

    if (ph.mat_idx > 0u && ph.mat_idx <= P.mat_count && materials) {
        const CudaMaterialGpu& pm = materials[ph.mat_idx - 1u];
        float em_l = pm.emissive_disp[0] + pm.emissive_disp[1] + pm.emissive_disp[2];
        float3 da = cu_mix(cu_f3(pm.base_color_metallic[0], pm.base_color_metallic[1], pm.base_color_metallic[2]),
                           cu_f3(pm.sss_col_weight[0], pm.sss_col_weight[1], pm.sss_col_weight[2]), pm.sss_col_weight[3]);
        float3 sa = cu_mix(cu_f3(pm.spec_tint_ior[0], pm.spec_tint_ior[1], pm.spec_tint_ior[2]),
                           cu_f3(pm.base_color_metallic[0], pm.base_color_metallic[1], pm.base_color_metallic[2]), pm.base_color_metallic[3]);
        out_diff_albedo[idx * 4u + 0u] = em_l > 0.01f ? 1.0f : cu_clamp(da.x, 0.03f, 1.0f);
        out_diff_albedo[idx * 4u + 1u] = em_l > 0.01f ? 1.0f : cu_clamp(da.y, 0.03f, 1.0f);
        out_diff_albedo[idx * 4u + 2u] = em_l > 0.01f ? 1.0f : cu_clamp(da.z, 0.03f, 1.0f);
        out_diff_albedo[idx * 4u + 3u] = 1.0f;
        out_spec_albedo[idx * 4u + 0u] = cu_clamp(sa.x, 0.03f, 1.0f);
        out_spec_albedo[idx * 4u + 1u] = cu_clamp(sa.y, 0.03f, 1.0f);
        out_spec_albedo[idx * 4u + 2u] = cu_clamp(sa.z, 0.03f, 1.0f);
        out_spec_albedo[idx * 4u + 3u] = 1.0f;
    } else {
        out_diff_albedo[idx * 4u + 0u] = cu_clamp(ph.albedo.x, 0.03f, 1.0f);
        out_diff_albedo[idx * 4u + 1u] = cu_clamp(ph.albedo.y, 0.03f, 1.0f);
        out_diff_albedo[idx * 4u + 2u] = cu_clamp(ph.albedo.z, 0.03f, 1.0f);
        out_diff_albedo[idx * 4u + 3u] = 1.0f;
        for (int k = 0; k < 4; ++k) out_spec_albedo[idx * 4u + k] = 1.0f;
    }

    static const float kHeroLam[3] = { 656.3f, 587.6f, 486.1f };
    uint32_t soff = P.sample_offset;
    uint32_t scnt = P.chunk_spp > 0u ? P.chunk_spp : (P.spp > 0u ? P.spp : 1u);
    uint32_t max_b = P.max_bounces > 0u ? (P.max_bounces < 64u ? P.max_bounces : 64u) : 6u;
    float3 sum_tot = cu_f3(0,0,0), sum_d = cu_f3(0,0,0), sum_s = cu_f3(0,0,0), sum_t = cu_f3(0,0,0);

    for (uint32_t s = soff; s < soff + scnt; ++s) {
        uint32_t rng = (px * 747796405u + py * 2891336453u + (P.frame_index * 4096u + s + 1u) * 277803737u) | 1u;
        float3 ro = cam_pos, rd = primary_rd, thr = cu_f3(1.0f, 1.0f, 1.0f);
        float ior_stack[8]; ior_stack[0] = 1.0f;
        float3 att_col_stack[8]; float att_dist_stack[8];
        att_col_stack[0] = cu_f3(1,1,1); att_dist_stack[0] = 0.0f;
        int ior_sp = 0;
        uint32_t hero_ch = (uint32_t)(cu_rng(rng) * 3.0f); if (hero_ch > 2u) hero_ch = 2u;
        bool spec_active = false;
        int first_lobe = 0;

        for (uint32_t bounce = 0u; bounce < max_b; ++bounce) {
            CuHit h = cu_trace_bvh(nodes, node_count, prims, ro, rd, 0.00005f, 200.0f);
            if (!h.ok) {
                float3 c = cu_mul(cu_eval_sky(P, rd), thr);
                sum_tot = cu_add(sum_tot, c);
                if (first_lobe == 0) sum_d = cu_add(sum_d, c);
                else if (first_lobe == 1) sum_s = cu_add(sum_s, c);
                else sum_t = cu_add(sum_t, c);
                break;
            }
            if (ior_sp > 0 && att_dist_stack[ior_sp] > 1e-4f)
                thr = cu_mul(thr, cu_beer_lambert(att_col_stack[ior_sp], att_dist_stack[ior_sp], h.t));

            if (h.mat_idx == 0u || h.mat_idx > P.mat_count || !materials) {
                float3 nf = cu_dot(h.nrm, rd) > 0.0f ? cu_scale(h.nrm, -1.0f) : h.nrm;
                float ndl = fmaxf(0.0f, cu_dot(nf, sun_dir));
                CuHit sh = cu_trace_bvh(nodes, node_count, prims, cu_add(h.pos, cu_scale(nf, 0.001f)), sun_dir, 0.0002f, 120.0f);
                float3 dir_l = cu_add(h.emissive, cu_mul(h.albedo, cu_scale(sun_col, sh.ok ? 0.0f : ndl * CU_INV_PI)));
                float3 c = cu_mul(dir_l, thr);
                sum_tot = cu_add(sum_tot, c); sum_d = cu_add(sum_d, c);
                break;
            }

            CudaMaterialGpu mat = materials[h.mat_idx - 1u];
            if (P.enable_dispersion && mat.emissive_disp[3] > 0.001f && mat.sheen_trans[2] > 0.05f) {
                mat.spec_tint_ior[3] = cu_cauchy_ior(mat.spec_tint_ior[3], mat.emissive_disp[3], kHeroLam[hero_ch]);
                if (!spec_active) {
                    spec_active = true;
                    thr = cu_mul(thr, cu_f3(hero_ch == 0u ? 3.0f : 0.0f, hero_ch == 1u ? 3.0f : 0.0f, hero_ch == 2u ? 3.0f : 0.0f));
                }
            }
            float3 em = cu_mul(cu_f3(mat.emissive_disp[0], mat.emissive_disp[1], mat.emissive_disp[2]), thr);
            sum_tot = cu_add(sum_tot, em);
            if (first_lobe == 0) sum_d = cu_add(sum_d, em);
            else if (first_lobe == 1) sum_s = cu_add(sum_s, em);
            else sum_t = cu_add(sum_t, em);

            bool exiting = cu_dot(h.nrm, rd) > 0.0f;
            float3 n_face = exiting ? cu_scale(h.nrm, -1.0f) : h.nrm;
            float3 T, B; cu_build_onb(n_face, mat.rough_aniso[3], T, B);
            float3 V = cu_scale(rd, -1.0f);
            float ext_ior = (exiting && ior_sp > 0) ? ior_stack[ior_sp - 1] : ior_stack[ior_sp];
            float mat_ior = fmaxf(mat.spec_tint_ior[3], 1.0f);
            float met = mat.base_color_metallic[3], trans = mat.sheen_trans[2], sss_w = mat.sss_col_weight[3];
            float3 base_col = cu_f3(mat.base_color_metallic[0], mat.base_color_metallic[1], mat.base_color_metallic[2]);
            float entry_f = cu_fresnel_dielectric(fabsf(cu_dot(V, n_face)), ext_ior, mat_ior);
            float sss_raw = (!exiting && P.enable_random_walk_sss) ? sss_w * (1.0f - met) * (1.0f - trans) * (1.0f - entry_f) : 0.0f;
            float p_sss = cu_clamp(sss_raw, 0.0f, 0.90f);

            /* Direct sun NEE */
            float ndl = cu_dot(n_face, sun_dir);
            if (!exiting && ndl > 0.001f) {
                CuHit sh = cu_trace_bvh(nodes, node_count, prims, cu_add(h.pos, cu_scale(n_face, 0.0002f)), sun_dir, 0.0001f, 120.0f);
                if (!sh.ok) {
                    float diff_f = (1.0f - met) * (1.0f - trans) * (1.0f - entry_f) * (1.0f - sss_w);
                    float3 c = cu_mul(thr, cu_mul(base_col, cu_scale(sun_col, diff_f * ndl * CU_INV_PI)));
                    sum_tot = cu_add(sum_tot, c);
                    if (first_lobe == 0) sum_d = cu_add(sum_d, c);
                    else if (first_lobe == 1) sum_s = cu_add(sum_s, c);
                    else sum_t = cu_add(sum_t, c);
                }
            }

            /* Random-walk BSSRDF branch */
            if (p_sss > 0.0f && cu_rng(rng) < p_sss) {
                if (bounce == 0u) first_lobe = 0;
                if (!spec_active) {
                    spec_active = true;
                    thr = cu_mul(thr, cu_f3(hero_ch == 0u ? 3.0f : 0.0f, hero_ch == 1u ? 3.0f : 0.0f, hero_ch == 2u ? 3.0f : 0.0f));
                }
                float entry_w = sss_raw / fmaxf(p_sss, 1e-6f);
                float3 epos, enrm, edir_w; float epdf, ww, ivn; bool de;
                int ws = cu_random_walk(nodes, node_count, prims, P, mat, h.mat_idx, ext_ior, h.pos, n_face, rd, sun_dir, hero_ch, rng,
                                        epos, enrm, edir_w, epdf, de, ww, ivn);
                if (ivn > 0.0f) {
                    float3 cv = cu_f3(hero_ch == 0u ? thr.x * entry_w * ivn : 0.0f,
                                      hero_ch == 1u ? thr.y * entry_w * ivn : 0.0f,
                                      hero_ch == 2u ? thr.z * entry_w * ivn : 0.0f);
                    sum_tot = cu_add(sum_tot, cv); sum_d = cu_add(sum_d, cv);
                }
                if (ws == 0) break;
                thr = cu_scale(thr, ww * entry_w);
                if (ws == 1 && de) {
                    float ndl_e = cu_dot(enrm, sun_dir);
                    if (ndl_e > 0.001f) {
                        CuHit sh = cu_trace_bvh(nodes, node_count, prims, epos, sun_dir, 0.0001f, 200.0f);
                        if (!sh.ok) {
                            float3 cs = cu_mul(thr, cu_scale(sun_col, ndl_e * CU_INV_PI));
                            sum_tot = cu_add(sum_tot, cs); sum_d = cu_add(sum_d, cs);
                        }
                    }
                }
                ro = epos; rd = edir_w;
                continue;
            }
            thr = cu_scale(thr, 1.0f / fmaxf(1.0f - p_sss, 1e-6f));

            /* Surface reflection / refraction / diffuse sampling */
            float r_val = cu_clamp(mat.rough_aniso[0], 0.0f, 1.0f);
            float a = fmaxf(r_val * r_val, 1e-4f);
            float asp = sqrtf(fmaxf(0.01f, 1.0f - 0.9f * fabsf(mat.rough_aniso[2])));
            float ax = cu_clamp(mat.rough_aniso[2] >= 0.0f ? a / asp : a * asp, 1e-4f, 1.0f);
            float ay = cu_clamp(mat.rough_aniso[2] >= 0.0f ? a * asp : a / asp, 1e-4f, 1.0f);
            float3 wo_l = cu_f3(cu_dot(V, T), cu_dot(V, B), fmaxf(cu_dot(V, n_face), 1e-5f));

            float ul = cu_rng(rng), u1 = cu_rng(rng), u2 = cu_rng(rng);
            float p_spec = met + (1.0f - met) * entry_f;
            float p_trans = (1.0f - met) * (1.0f - entry_f) * trans;
            if (ul < p_spec) {
                if (bounce == 0u) first_lobe = 1;
                float3 h_l = (fmaxf(ax, ay) <= CU_DELTA_ALPHA) ? cu_f3(0,0,1) : cu_ggx_sample_vndf(wo_l, ax, ay, u1, u2);
                float3 wi_l = cu_sub(cu_scale(h_l, 2.0f * cu_dot(wo_l, h_l)), wo_l);
                if (wi_l.z <= 1e-6f) break;
                float3 F = (met > 0.5f) ? cu_fresnel_f82(fmaxf(cu_dot(wo_l, h_l), 0.0f), base_col, cu_f3(mat.f82_spec_level[0], mat.f82_spec_level[1], mat.f82_spec_level[2]))
                                        : cu_f3(entry_f, entry_f, entry_f);
                float gw = (fmaxf(ax, ay) <= CU_DELTA_ALPHA) ? 1.0f : (cu_ggx_g2(wo_l, wi_l, ax, ay) / fmaxf(cu_ggx_g1(wo_l, ax, ay), 1e-5f));
                thr = cu_mul(thr, cu_scale(F, gw / fmaxf(p_spec, 1e-5f)));
                rd = cu_norm(cu_add(cu_add(cu_scale(T, wi_l.x), cu_scale(B, wi_l.y)), cu_scale(n_face, wi_l.z)));
                ro = cu_add(h.pos, cu_scale(n_face, 0.0002f));
            } else if (ul < p_spec + p_trans) {
                if (bounce == 0u) first_lobe = 2;
                float eo = exiting ? mat_ior : ext_ior, ei = exiting ? ext_ior : mat_ior;
                float eta = eo / fmaxf(ei, 1e-4f);
                float3 h_l = (fmaxf(ax, ay) <= CU_DELTA_ALPHA) ? cu_f3(0,0,1) : cu_ggx_sample_vndf(wo_l, ax, ay, u1, u2);
                float co = cu_dot(wo_l, h_l);
                float s2 = eta * eta * fmaxf(0.0f, 1.0f - co * co);
                if (s2 >= 1.0f) {
                    float3 wi_l = cu_sub(cu_scale(h_l, 2.0f * co), wo_l);
                    rd = cu_norm(cu_add(cu_add(cu_scale(T, wi_l.x), cu_scale(B, wi_l.y)), cu_scale(n_face, wi_l.z)));
                    ro = cu_add(h.pos, cu_scale(n_face, 0.0002f));
                } else {
                    float3 wi_l = cu_norm(cu_add(cu_scale(wo_l, -eta), cu_scale(h_l, eta * co - sqrtf(1.0f - s2))));
                    thr = cu_mul(thr, cu_scale(base_col, (1.0f - met) * (1.0f - entry_f) * trans / fmaxf(p_trans, 1e-5f)));
                    bool thin = (mat.flags_meta[1] & 2u) != 0u;
                    if (!thin && !exiting && ior_sp < 7) {
                        ior_stack[++ior_sp] = mat_ior;
                        att_col_stack[ior_sp] = cu_f3(mat.atten_col_dist[0], mat.atten_col_dist[1], mat.atten_col_dist[2]);
                        att_dist_stack[ior_sp] = mat.atten_col_dist[3];
                    } else if (!thin && exiting && ior_sp > 0) { ior_sp--; }
                    rd = cu_norm(cu_add(cu_add(cu_scale(T, wi_l.x), cu_scale(B, wi_l.y)), cu_scale(n_face, wi_l.z)));
                    ro = cu_sub(h.pos, cu_scale(n_face, 0.0002f));
                }
            } else {
                if (bounce == 0u) first_lobe = 0;
                float r = sqrtf(u1), phi = CU_TWO_PI * u2, cz = sqrtf(fmaxf(1e-6f, 1.0f - u1));
                rd = cu_norm(cu_add(cu_add(cu_scale(T, r * cosf(phi)), cu_scale(B, r * sinf(phi))), cu_scale(n_face, cz)));
                float p_diff = fmaxf(1.0f - p_spec - p_trans, 1e-5f);
                thr = cu_mul(thr, cu_scale(base_col, (1.0f - met) * (1.0f - entry_f) * (1.0f - trans) * (1.0f - sss_w) / p_diff));
                ro = cu_add(h.pos, cu_scale(n_face, 0.0002f));
            }
            if (bounce >= 2u) {
                float ps = cu_clamp(fmaxf(thr.x, fmaxf(thr.y, thr.z)), 0.05f, 0.95f);
                if (cu_rng(rng) > ps) break;
                thr = cu_scale(thr, 1.0f / ps);
            }
        }
    }

    float scale = P.is_final_chunk ? (1.0f / (float)(P.spp > 0u ? P.spp : 1u)) : 1.0f;
    float prev_w = (soff > 0u) ? 1.0f : 0.0f;
    out_radiance_rgba[idx * 4u + 0u] = (out_radiance_rgba[idx * 4u + 0u] * prev_w + sum_tot.x) * scale;
    out_radiance_rgba[idx * 4u + 1u] = (out_radiance_rgba[idx * 4u + 1u] * prev_w + sum_tot.y) * scale;
    out_radiance_rgba[idx * 4u + 2u] = (out_radiance_rgba[idx * 4u + 2u] * prev_w + sum_tot.z) * scale;
    out_radiance_rgba[idx * 4u + 3u] = 1.0f;
    out_diffuse_rgba[idx * 4u + 0u] = (out_diffuse_rgba[idx * 4u + 0u] * prev_w + sum_d.x) * scale;
    out_diffuse_rgba[idx * 4u + 1u] = (out_diffuse_rgba[idx * 4u + 1u] * prev_w + sum_d.y) * scale;
    out_diffuse_rgba[idx * 4u + 2u] = (out_diffuse_rgba[idx * 4u + 2u] * prev_w + sum_d.z) * scale;
    out_diffuse_rgba[idx * 4u + 3u] = 1.0f;
    out_specular_rgba[idx * 4u + 0u] = (out_specular_rgba[idx * 4u + 0u] * prev_w + sum_s.x) * scale;
    out_specular_rgba[idx * 4u + 1u] = (out_specular_rgba[idx * 4u + 1u] * prev_w + sum_s.y) * scale;
    out_specular_rgba[idx * 4u + 2u] = (out_specular_rgba[idx * 4u + 2u] * prev_w + sum_s.z) * scale;
    out_specular_rgba[idx * 4u + 3u] = 1.0f;
    out_transmission_rgba[idx * 4u + 0u] = (out_transmission_rgba[idx * 4u + 0u] * prev_w + sum_t.x) * scale;
    out_transmission_rgba[idx * 4u + 1u] = (out_transmission_rgba[idx * 4u + 1u] * prev_w + sum_t.y) * scale;
    out_transmission_rgba[idx * 4u + 2u] = (out_transmission_rgba[idx * 4u + 2u] * prev_w + sum_t.z) * scale;
    out_transmission_rgba[idx * 4u + 3u] = 1.0f;
}

extern "C" int sage_rt_cuda_launch_pathtrace(
    const void* h_nodes, uint32_t node_count,
    const void* h_prims, uint32_t prim_count,
    const void* h_mats, uint32_t mat_count,
    const CudaRtParams* params,
    float* h_rad, float* h_norm, float* h_alb,
    float* h_diff, float* h_spec, float* h_trans,
    float* h_diff_alb, float* h_spec_alb,
    uint8_t* h_miss, uint8_t* h_lobe,
    uint64_t* out_gpu_bytes)
{
    if (!params || !h_nodes || !h_prims || !h_rad) return -1;
    int dev_count = 0;
    if (cudaGetDeviceCount(&dev_count) != cudaSuccess || dev_count <= 0) return -2;

    size_t npix = (size_t)params->width * (size_t)params->height;
    size_t v4b = npix * 4u * sizeof(float);
    size_t nb = (size_t)node_count * sizeof(CudaBvhNode);
    size_t pb = (size_t)prim_count * sizeof(CudaPrim);
    size_t mb = (size_t)(mat_count > 0u ? mat_count : 1u) * sizeof(CudaMaterialGpu);

    CudaBvhNode* d_nodes = nullptr; CudaPrim* d_prims = nullptr; CudaMaterialGpu* d_mats = nullptr;
    float *d_rad = nullptr, *d_norm = nullptr, *d_alb = nullptr;
    float *d_diff = nullptr, *d_spec = nullptr, *d_trans = nullptr;
    float *d_da = nullptr, *d_sa = nullptr;
    uint8_t *d_miss = nullptr, *d_lobe = nullptr;

    bool ok = (cudaMalloc(&d_nodes, nb) == cudaSuccess &&
               cudaMalloc(&d_prims, pb) == cudaSuccess &&
               cudaMalloc(&d_mats, mb) == cudaSuccess &&
               cudaMalloc(&d_rad, v4b) == cudaSuccess &&
               cudaMalloc(&d_norm, v4b) == cudaSuccess &&
               cudaMalloc(&d_alb, v4b) == cudaSuccess &&
               cudaMalloc(&d_diff, v4b) == cudaSuccess &&
               cudaMalloc(&d_spec, v4b) == cudaSuccess &&
               cudaMalloc(&d_trans, v4b) == cudaSuccess &&
               cudaMalloc(&d_da, v4b) == cudaSuccess &&
               cudaMalloc(&d_sa, v4b) == cudaSuccess &&
               cudaMalloc(&d_miss, npix) == cudaSuccess &&
               cudaMalloc(&d_lobe, npix) == cudaSuccess);

    if (ok) {
        cudaMemcpy(d_nodes, h_nodes, nb, cudaMemcpyHostToDevice);
        cudaMemcpy(d_prims, h_prims, pb, cudaMemcpyHostToDevice);
        if (h_mats && mat_count > 0u) cudaMemcpy(d_mats, h_mats, mb, cudaMemcpyHostToDevice);
        else cudaMemset(d_mats, 0, mb);

        dim3 block(8u, 8u, 1u);
        dim3 grid((params->width + 7u) / 8u, (params->height + 7u) / 8u, 1u);
        uint32_t total_spp = params->spp > 0u ? params->spp : 1u;
        uint32_t chunk_max = 16u;
        for (uint32_t soff = 0u; soff < total_spp; soff += chunk_max) {
            CudaRtParams lp = *params;
            lp.sample_offset = soff;
            lp.chunk_spp = (soff + chunk_max <= total_spp) ? chunk_max : (total_spp - soff);
            lp.is_final_chunk = (soff + lp.chunk_spp >= total_spp) ? 1u : 0u;
            sage_rt_cuda_pathtrace_kernel<<<grid, block>>>(
                d_nodes, node_count, d_prims, prim_count, d_mats, lp,
                d_rad, d_norm, d_alb, d_diff, d_spec, d_trans, d_da, d_sa, d_miss, d_lobe);
        }
        ok = (cudaDeviceSynchronize() == cudaSuccess);
    }
    if (ok) {
        cudaMemcpy(h_rad, d_rad, v4b, cudaMemcpyDeviceToHost);
        if (h_norm) cudaMemcpy(h_norm, d_norm, v4b, cudaMemcpyDeviceToHost);
        if (h_alb) cudaMemcpy(h_alb, d_alb, v4b, cudaMemcpyDeviceToHost);
        if (h_diff) cudaMemcpy(h_diff, d_diff, v4b, cudaMemcpyDeviceToHost);
        if (h_spec) cudaMemcpy(h_spec, d_spec, v4b, cudaMemcpyDeviceToHost);
        if (h_trans) cudaMemcpy(h_trans, d_trans, v4b, cudaMemcpyDeviceToHost);
        if (h_diff_alb) cudaMemcpy(h_diff_alb, d_da, v4b, cudaMemcpyDeviceToHost);
        if (h_spec_alb) cudaMemcpy(h_spec_alb, d_sa, v4b, cudaMemcpyDeviceToHost);
        if (h_miss) cudaMemcpy(h_miss, d_miss, npix, cudaMemcpyDeviceToHost);
        if (h_lobe) cudaMemcpy(h_lobe, d_lobe, npix, cudaMemcpyDeviceToHost);
        if (out_gpu_bytes) *out_gpu_bytes = (uint64_t)(nb + pb + mb + v4b * 8u + npix * 2u);
    }

    if (d_nodes) cudaFree(d_nodes); if (d_prims) cudaFree(d_prims); if (d_mats) cudaFree(d_mats);
    if (d_rad) cudaFree(d_rad); if (d_norm) cudaFree(d_norm); if (d_alb) cudaFree(d_alb);
    if (d_diff) cudaFree(d_diff); if (d_spec) cudaFree(d_spec); if (d_trans) cudaFree(d_trans);
    if (d_da) cudaFree(d_da); if (d_sa) cudaFree(d_sa);
    if (d_miss) cudaFree(d_miss); if (d_lobe) cudaFree(d_lobe);
    return ok ? 0 : -3;
}
#endif
