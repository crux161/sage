/*
 * SAGE M13/M18 Tier 3 · Native Apple Silicon Metal 3 Hardware Ray Tracing Backend.
 *
 * Compiled on macOS/iOS hosts (-fno-exceptions -fno-rtti) as an optional host
 * plugin behind the pure-C99 SageRayTracerOps vtable (zero Objective-C/Metal
 * leakage into portable SAGE core archives):
 *   - Uses native Metal 3 `MTLPrimitiveAccelerationStructureDescriptor` (BLAS)
 *     + `MTLInstanceAccelerationStructureDescriptor` (TLAS) + inline
 *     `metal::raytracing::intersector<triangle_data, instancing>` on Apple M3/M4+
 *     hardware ray-tracing accelerators (`device.supportsRaytracing == YES`).
 *   - Reads the exact shared 256-byte `SageMaterialGpu[]` buffer at `buffer(8)`
 *     for full-spectrum BSDF / BTDF / BSSRDF ray tracing on Apple Silicon RTUs.
 */
#include "sage/sage_rt_hw.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <string.h>
#include <time.h>

typedef struct MetalRtParams {
    float cam_pos[4];
    float cam_fwd[4];
    float cam_right[4];
    float cam_up[4];
    float sun_dir_fov[4];
    float sun_color_aspect[4];
    float sky_zenith[4];
    float sky_horizon[4];
    float prev_vp[16];
    uint32_t dims[4];
    float sdf_min_dimx[4];
    float sdf_max_dimy[4];
    uint32_t counts[4];
    uint32_t mat_meta[4]; /* x=mat_count, y=max_bounces, z=enable_dispersion, w=pad */
} MetalRtParams;

static const char* kEmbeddedMetalRtSource = R"MSL(
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

constant float PI_F = 3.14159265359f;

struct TriMeta {
    float4 normal_mat;
    float4 albedo_rough;
    float4 emissive_meta;
    float4 sphere_geo;
};

struct MaterialGpu {
    float4 base_color_metallic;
    float4 rough_aniso;
    float4 spec_tint_ior;
    float4 f82_spec_level;
    float4 coat_tint_weight;
    float4 coat_irid;
    float4 sheen_col_weight;
    float4 sheen_trans;
    float4 atten_col_dist;
    float4 sss_col_weight;
    float4 sss_rad_aniso;
    float4 emissive_disp;
    float4 alpha_wet_norm;
    float4 uv_xform;
    float4 phys_acoustic;
    uint4 flags_meta;
};

struct MetalRtParams {
    float4 cam_pos, cam_fwd, cam_right, cam_up;
    float4 sun_dir_fov, sun_color_aspect, sky_zenith, sky_horizon;
    float4x4 prev_vp;
    uint4 dims;
    float4 sdf_min_dimx, sdf_max_dimy;
    uint4 counts;
    uint4 mat_meta;
};

static inline float3 eval_sky(constant MetalRtParams& P, float3 d) {
    float t = clamp(d.y * 0.5f + 0.5f, 0.0f, 1.0f);
    float3 col = mix(P.sky_horizon.rgb, P.sky_zenith.rgb, t);
    float sd = max(0.0f, dot(d, P.sun_dir_fov.xyz));
    return col + P.sun_color_aspect.rgb * (pow(sd, 64.0f) * 2.5f);
}

static inline float sample_sdf(constant MetalRtParams& P, device const float* g, float3 pos) {
    if (P.counts.z == 0u) return 10.0f;
    float3 mn = P.sdf_min_dimx.xyz, mx = P.sdf_max_dimy.xyz;
    float3 u = (pos - mn) / max(mx - mn, float3(1e-4f));
    if (any(u < float3(0.0f)) || any(u > float3(1.0f))) return 2.0f;
    uint dx = uint(P.sdf_min_dimx.w), dy = uint(P.sdf_max_dimy.w), dz = P.counts.y;
    uint ix = min(uint(u.x * float(dx - 1u)), dx - 1u);
    uint iy = min(uint(u.y * float(dy - 1u)), dy - 1u);
    uint iz = min(uint(u.z * float(dz - 1u)), dz - 1u);
    return g[(iz * dy + iy) * dx + ix];
}

static inline float3 smooth_hit_normal(TriMeta m, float3 pos) {
    if (m.sphere_geo.w > 0.0f) return normalize(pos - m.sphere_geo.xyz);
    return normalize(m.normal_mat.xyz);
}

static inline uint classify_lobe(MaterialGpu m) {
    if (m.sheen_trans.z > 0.15f) return 4u;
    if (m.coat_tint_weight.w > 0.15f) return 3u;
    if (m.sss_col_weight.w > 0.15f) return 5u;
    if (m.sheen_col_weight.w > 0.15f) return 6u;
    if (m.base_color_metallic.w > 0.5f || m.rough_aniso.x < 0.25f) return 2u;
    return 1u;
}

static inline float pow5f(float x) {
    float m = clamp(1.0f - x, 0.0f, 1.0f);
    float m2 = m * m;
    return m2 * m2 * m;
}

static inline void build_onb(float3 n, float aniso_rot, thread float3& T, thread float3& B) {
    float s = (n.z >= 0.0f) ? 1.0f : -1.0f;
    float a = -1.0f / (s + n.z);
    float b = n.x * n.y * a;
    float3 t0 = float3(1.0f + s * n.x * n.x * a, s * b, -s * n.x);
    float3 b0 = float3(b, s + n.y * n.y * a, -n.y);
    if (fabs(aniso_rot) > 1e-4f) {
        float cr = cos(aniso_rot), sr = sin(aniso_rot);
        T = t0 * cr + b0 * sr;
        B = -t0 * sr + b0 * cr;
    } else {
        T = t0; B = b0;
    }
}

static inline float ggx_g2_aniso(float3 v, float3 l, float3 T, float3 B, float3 N, float ax, float ay) {
    float nv = max(dot(N, v), 1e-4f);
    float nl = max(dot(N, l), 1e-4f);
    float tv = dot(T, v), bv = dot(B, v);
    float tl = dot(T, l), bl = dot(B, l);
    float lv = nl * sqrt(ax * ax * tv * tv + ay * ay * bv * bv + nv * nv);
    float ll = nv * sqrt(ax * ax * tl * tl + ay * ay * bl * bl + nl * nl);
    return (2.0f * nl * nv) / max(lv + ll, 1e-5f);
}

static inline float3 fresnel_f82(float cos_t, float3 f0, float3 f82) {
    const float mu_bar = 1.0f / 7.0f;
    const float om_bar = 6.0f / 7.0f;
    const float p5_bar = om_bar * om_bar * om_bar * om_bar * om_bar;
    const float denom = mu_bar * p5_bar * om_bar;
    float mu = clamp(cos_t, 0.0f, 1.0f);
    float om = 1.0f - mu;
    float om5 = om * om * om * om * om;
    float om6 = om5 * om;
    float3 r0 = clamp(f0, 0.0f, 1.0f);
    float3 t82 = clamp(f82, 0.0f, 1.0f);
    float3 f_bar = r0 + (1.0f - r0) * p5_bar;
    float3 b = f_bar * (1.0f - t82) / denom;
    return clamp(r0 + (1.0f - r0) * om5 - b * mu * om6, 0.0f, 1.0f);
}

static inline float cauchy_ior(float ior_d, float disp, float lam_nm) {
    if (disp <= 1e-6f) return max(ior_d, 1.0f);
    const float inv_c2 = 1.0f / (656.3f * 656.3f);
    const float inv_d2 = 1.0f / (587.6f * 587.6f);
    const float inv_f2 = 1.0f / (486.1f * 486.1f);
    float nd = max(ior_d, 1.0f);
    float dn = (nd - 1.0f) * (disp / 20.0f);
    float B = dn / (inv_f2 - inv_c2);
    return max(1.0f, nd + B * (1.0f / (lam_nm * lam_nm) - inv_d2));
}

static inline float3 beer_lambert(float3 atten_col, float atten_dist, float dist) {
    if (atten_dist <= 1e-4f || dist <= 0.0f) return float3(1.0f);
    float3 sigma_a = -log(clamp(atten_col, float3(1e-5f), float3(1.0f))) / atten_dist;
    return clamp(exp(-sigma_a * dist), 0.0f, 1.0f);
}

static inline void eval_direct_mtl(
    instance_acceleration_structure tlas,
    device const TriMeta* meta,
    device const MaterialGpu* materials,
    constant MetalRtParams& P,
    float3 pos, float3 nrm, float3 view_dir, uint mat_idx,
    float3 fallback_alb, float3 fallback_em, float sdf_ao, bool do_shadow,
    thread float3& out_diff, thread float3& out_spec)
{
    out_diff = float3(0.0f);
    out_spec = float3(0.0f);
    float3 L = normalize(P.sun_dir_fov.xyz);
    float3 V = -view_dir;
    float ndl = max(0.0f, dot(nrm, L));
    float ndv = max(1e-4f, dot(nrm, V));

    intersector<triangle_data, instancing> inter;
    inter.assume_geometry_type(geometry_type::triangle);
    inter.force_opacity(forced_opacity::opaque);

    float vis = 1.0f;
    if (do_shadow && ndl > 0.001f) {
        ray sr;
        sr.origin = pos + nrm * 0.015f;
        sr.direction = L;
        sr.min_distance = 0.008f;
        sr.max_distance = 120.0f;
        auto sh = inter.intersect(sr, tlas, 0xFFu);
        if (sh.type != intersection_type::none) {
            uint stri = min(sh.primitive_id, P.counts.x - 1u);
            uint smi = uint(meta[stri].normal_mat.w + 0.5f);
            if (smi > 0u && smi <= P.mat_meta.x) {
                vis = materials[smi - 1u].sheen_trans.z * 0.75f;
            } else {
                vis = 0.0f;
            }
        }
    }

    if (mat_idx == 0u || mat_idx > P.mat_meta.x) {
        out_diff = fallback_em + fallback_alb * (P.sun_color_aspect.rgb * ndl * vis + 0.16f * P.sky_horizon.rgb * sdf_ao);
        return;
    }

    MaterialGpu m = materials[mat_idx - 1u];
    float3 base_col = m.base_color_metallic.rgb;
    float metallic = m.base_color_metallic.w;
    float rough = clamp(m.rough_aniso.x, 0.04f, 1.0f);
    float diff_rough = m.rough_aniso.y;
    float aniso = m.rough_aniso.z;
    float ior = max(m.spec_tint_ior.w, 1.0f);
    float spec_level = m.f82_spec_level.w;
    float coat_w = m.coat_tint_weight.w;
    float coat_rough = clamp(m.coat_irid.x, 0.04f, 1.0f);
    float coat_ior = max(m.coat_irid.y, 1.0f);
    float irid = m.coat_irid.z;
    float irid_thick = m.coat_irid.w;
    float irid_ior = max(m.sheen_trans.y, 1.0f);
    float sheen_w = m.sheen_col_weight.w;
    float sheen_rough = clamp(m.sheen_trans.x, 0.04f, 1.0f);
    float trans = m.sheen_trans.z;
    float sss_w = m.sss_col_weight.w;

    float3 T, B;
    build_onb(nrm, m.rough_aniso.w, T, B);
    float aspect_a = sqrt(max(0.01f, 1.0f - 0.9f * fabs(aniso)));
    float a = rough * rough;
    float ax = clamp((aniso >= 0.0f) ? (a / aspect_a) : (a * aspect_a), 0.002f, 1.0f);
    float ay = clamp((aniso >= 0.0f) ? (a * aspect_a) : (a / aspect_a), 0.002f, 1.0f);

    float3 H = normalize(V + L);
    float ndh = max(dot(nrm, H), 1e-4f);
    float vdh = max(dot(V, H), 1e-4f);

    float f0_s = (ior - 1.0f) / (ior + 1.0f);
    f0_s = f0_s * f0_s * spec_level;
    float3 f0_d = min(float3(f0_s) * m.spec_tint_ior.rgb, float3(1.0f));
    float p5_h = pow5f(vdh);
    float3 F_d = f0_d + (1.0f - f0_d) * p5_h;
    float3 F_base = mix(F_d, fresnel_f82(vdh, base_col, m.f82_spec_level.rgb), metallic);

    if (irid > 0.001f && irid_thick > 1.0f) {
        float eta_r = 1.0f / irid_ior;
        float sin2_t = eta_r * eta_r * max(0.0f, 1.0f - vdh * vdh);
        float cos_t2 = sqrt(max(0.0f, 1.0f - sin2_t));
        float opd = 2.0f * irid_ior * irid_thick * cos_t2;
        float3 ic = 0.5f + 0.5f * cos(2.0f * PI_F * opd / float3(650.0f, 510.0f, 475.0f));
        F_base = mix(F_base, clamp(F_base * 0.35f + ic * 0.75f, 0.0f, 1.0f), irid);
    }

    float hx = dot(H, T) / ax;
    float hy = dot(H, B) / ay;
    float e_ggx = hx * hx + hy * hy + ndh * ndh;
    float D_ggx = 1.0f / max(PI_F * ax * ay * e_ggx * e_ggx, 1e-6f);
    float G2 = ggx_g2_aniso(V, L, T, B, nrm, ax, ay);
    float kc_scale = (1.0f / max(1.0f - 0.35f * rough * (1.0f - ndv), 0.25f) - 1.0f) * 0.35f;

    float A_on = 1.0f / (PI_F + (0.5f * PI_F - 2.0f / 3.0f) * diff_rough);
    float s_on = dot(L, V) - ndl * ndv;
    float on_f = A_on + (diff_rough * A_on) * (s_on / max((s_on > 0.0f) ? max(ndl, ndv) : 1.0f, 1e-4f));
    float diff_weight = (1.0f - metallic) * (1.0f - trans) * (1.0f - max(F_d.r, max(F_d.g, F_d.b)));

    float f0_c = (coat_ior - 1.0f) / (coat_ior + 1.0f); f0_c *= f0_c;
    float F_coat = f0_c + (1.0f - f0_c) * p5_h;
    float ac = coat_rough * coat_rough;
    float ec = ndh * ndh * (ac * ac - 1.0f) + 1.0f;
    float coat_spec = (coat_w > 0.001f && ndl > 0.0f)
        ? (coat_w * F_coat * ((ac * ac) / max(PI_F * ec * ec, 1e-6f)) * ggx_g2_aniso(V, L, T, B, nrm, ac, ac) / max(4.0f * ndv * ndl, 1e-4f)) : 0.0f;

    float sheen_f = 0.0f;
    if (sheen_w > 0.001f && ndl > 0.0f) {
        float inv_r = 1.0f / max(sheen_rough * sheen_rough, 0.04f);
        sheen_f = sheen_w * ((2.0f + inv_r) * pow(max(1.0f - ndh * ndh, 1e-5f), 0.5f * inv_r) / (2.0f * PI_F)) * 0.25f / max(ndv + ndl - ndv * ndl, 0.15f);
    }

    float3 sss_backlit = float3(0.0f);
    if (sss_w > 0.001f && do_shadow) {
        ray pr;
        pr.origin = pos - nrm * 0.015f;
        pr.direction = L;
        pr.min_distance = 0.005f;
        pr.max_distance = 4.0f;
        auto th = inter.intersect(pr, tlas, 0xFFu);
        float thick = (th.type != intersection_type::none) ? th.distance : 0.18f;
        float g = clamp(m.sss_rad_aniso.w, -0.9f, 0.9f);
        float dhg = max(1.0f + g * g + 2.0f * g * dot(V, L), 0.05f);
        float hg = (1.0f - g * g) / (4.0f * PI_F * dhg * sqrt(dhg));
        sss_backlit = m.sss_col_weight.rgb * exp(-float3(thick) / max(m.sss_rad_aniso.xyz * 4.0f, float3(0.004f))) * (0.35f + hg * 1.4f) * P.sun_color_aspect.rgb * 0.75f;
    }

    float3 sky_amb = (0.20f * P.sky_horizon.rgb + 0.10f * P.sky_zenith.rgb) * sdf_ao;
    float3 coat_att = mix(float3(1.0f), m.coat_tint_weight.rgb * (1.0f - F_coat), coat_w);
    float3 d_tot = (base_col * diff_weight * on_f * P.sun_color_aspect.rgb * ndl * vis * PI_F + base_col * diff_weight * sky_amb) *
                   (1.0f - sheen_w * 0.35f * (1.0f - ndv) * (1.0f - ndv));

    if (sss_w > 0.001f) {
        float3 wrap = clamp(m.sss_rad_aniso.xyz * 18.0f, float3(0.06f), float3(0.75f));
        float3 ndl_w = clamp((float3(dot(nrm, L)) + wrap) / ((1.0f + wrap) * (1.0f + wrap)), 0.0f, 1.0f);
        float3 s_dir = m.sss_col_weight.rgb * (1.0f - metallic) * (1.0f - trans) *
                       (P.sun_color_aspect.rgb * ndl_w * (0.28f + 0.72f * vis) + sky_amb * 1.15f) + sss_backlit;
        d_tot = mix(d_tot, s_dir, sss_w);
    }

    float3 s_base = (ndl > 0.0f) ? (F_base * (1.0f + F_base * kc_scale) * D_ggx * G2 / max(4.0f * ndv * ndl, 1e-4f)) * P.sun_color_aspect.rgb * ndl * vis : float3(0.0f);
    float3 s_sheen = (ndl > 0.0f) ? (sheen_f * m.sheen_col_weight.rgb * P.sun_color_aspect.rgb * ndl * vis) : float3(0.0f);
    out_diff = m.emissive_disp.rgb + d_tot * coat_att;
    out_spec = s_base * coat_att + s_sheen * coat_att + float3(coat_spec) * P.sun_color_aspect.rgb * ndl * vis;
}

static inline float3 trace_refract_mtl(
    instance_acceleration_structure tlas,
    device const TriMeta* meta,
    device const MaterialGpu* materials,
    constant MetalRtParams& P,
    float3 entry_pos, float3 entry_rd, float3 entry_nrm,
    float ior_c, float3 atten_col, float atten_dist, int max_steps)
{
    float3 cur_dir = refract(entry_rd, entry_nrm, 1.0f / max(ior_c, 1.0f));
    if (dot(cur_dir, cur_dir) < 1e-6f) return eval_sky(P, entry_rd);
    cur_dir = normalize(cur_dir);
    float3 cur_pos = entry_pos - entry_nrm * 0.012f;
    float ior_stack[4] = { 1.0f, max(ior_c, 1.0f), 1.0f, 1.0f };
    int sp = 1;
    float3 throughput = float3(1.0f);
    float3 cur_atten_col = atten_col;
    float cur_atten_dist = atten_dist;

    intersector<triangle_data, instancing> inter;
    inter.assume_geometry_type(geometry_type::triangle);
    inter.force_opacity(forced_opacity::opaque);

    for (int step = 0; step < max_steps; ++step) {
        ray r;
        r.origin = cur_pos;
        r.direction = cur_dir;
        r.min_distance = 0.006f;
        r.max_distance = 160.0f;
        auto h = inter.intersect(r, tlas, 0xFFu);
        if (h.type == intersection_type::none) return eval_sky(P, cur_dir) * throughput;

        if (sp > 0 && cur_atten_dist > 1e-4f) {
            throughput *= beer_lambert(cur_atten_col, cur_atten_dist, h.distance);
        }
        uint htri = min(h.primitive_id, P.counts.x - 1u);
        TriMeta hm_t = meta[htri];
        float3 hpos = cur_pos + cur_dir * h.distance;
        float3 hnrm = smooth_hit_normal(hm_t, hpos);
        uint hmi = uint(hm_t.normal_mat.w + 0.5f);
        bool is_trans = false;
        float hit_ior = 1.0f;
        float3 nac = cur_atten_col; float nad = cur_atten_dist;
        if (hmi > 0u && hmi <= P.mat_meta.x && materials[hmi - 1u].sheen_trans.z > 0.1f) {
            is_trans = true;
            hit_ior = max(materials[hmi - 1u].spec_tint_ior.w, 1.0f);
            nac = materials[hmi - 1u].atten_col_dist.rgb;
            nad = materials[hmi - 1u].atten_col_dist.w;
        }
        if (!is_trans) {
            float3 fn = (dot(hnrm, cur_dir) > 0.0f) ? -hnrm : hnrm;
            float3 dd, ds;
            eval_direct_mtl(tlas, meta, materials, P, hpos, fn, cur_dir, hmi, hm_t.albedo_rough.rgb, hm_t.emissive_meta.rgb, 1.0f, false, dd, ds);
            return (dd + ds) * throughput;
        }
        bool exiting = (dot(hnrm, cur_dir) > 0.0f && sp > 0);
        float3 face_n = exiting ? -hnrm : hnrm;
        float eta_t = exiting ? ior_stack[sp - 1] : hit_ior;
        float3 next_dir = refract(cur_dir, face_n, ior_stack[sp] / max(eta_t, 1.0f));
        if (dot(next_dir, next_dir) > 1e-6f) {
            if (exiting) { if (sp > 0) sp--; }
            else { if (sp < 3) ior_stack[++sp] = hit_ior; cur_atten_col = nac; cur_atten_dist = nad; }
            cur_dir = normalize(next_dir);
            cur_pos = hpos - face_n * 0.012f;
        } else {
            cur_dir = normalize(reflect(cur_dir, face_n));
            cur_pos = hpos + face_n * 0.012f;
        }
    }
    return eval_sky(P, cur_dir) * throughput;
}

kernel void sage_rt_metal_hw_trace(
    uint2 gid [[thread_position_in_grid]],
    instance_acceleration_structure tlas [[buffer(0)]],
    device const TriMeta* meta [[buffer(1)]],
    device const float* sdf_grid [[buffer(2)]],
    constant MetalRtParams& P [[buffer(3)]],
    device float4* out_radiance [[buffer(4)]],
    device float4* out_normal_rough [[buffer(5)]],
    device float4* out_albedo_depth [[buffer(6)]],
    device float4* out_motion_miss [[buffer(7)]],
    device const MaterialGpu* materials [[buffer(8)]])
{
    if (gid.x >= P.dims.x || gid.y >= P.dims.y) return;
    uint idx = gid.y * P.dims.x + gid.x;
    float u = ((float(gid.x) + 0.5f) / float(P.dims.x)) * 2.0f - 1.0f;
    float v = 1.0f - ((float(gid.y) + 0.5f) / float(P.dims.y)) * 2.0f;
    float half_h = tan(P.sun_dir_fov.w * 0.5f);
    float half_w = half_h * P.sun_color_aspect.w;
    float3 rd = normalize(P.cam_fwd.xyz + P.cam_right.xyz * (u * half_w) + P.cam_up.xyz * (v * half_h));

    intersector<triangle_data, instancing> inter;
    inter.assume_geometry_type(geometry_type::triangle);
    inter.force_opacity(forced_opacity::opaque);
    ray r; r.origin = P.cam_pos.xyz; r.direction = rd; r.min_distance = 0.002f; r.max_distance = 500.0f;
    auto hit = inter.intersect(r, tlas, 0xFFu);
    if (hit.type == intersection_type::none) {
        out_radiance[idx] = float4(eval_sky(P, rd), 1.0f);
        out_normal_rough[idx] = float4(0.0f, 1.0f, 0.0f, 1.0f);
        out_albedo_depth[idx] = float4(0.0f);
        out_motion_miss[idx] = float4(0.0f);
        return;
    }

    uint tri = min(hit.primitive_id, P.counts.x - 1u);
    TriMeta m = meta[tri];
    float t = hit.distance;
    float3 pos = r.origin + rd * t;
    float3 nrm = smooth_hit_normal(m, pos);
    if (dot(nrm, rd) > 0.0f) nrm = -nrm;
    uint mat_idx = uint(m.normal_mat.w + 0.5f);

    float4 prev_clip = P.prev_vp * float4(pos, 1.0f);
    float2 mv = (fabs(prev_clip.w) > 1e-5f) ? (float2(u, v) - prev_clip.xy / prev_clip.w) : float2(0.0f);

    out_normal_rough[idx] = float4(nrm, m.albedo_rough.w);
    out_albedo_depth[idx] = float4(m.albedo_rough.rgb, t);

    float sdf_ao = 1.0f;
    if ((P.dims.w & 2u) != 0u && P.counts.z != 0u) {
        float acc = 0.0f;
        for (int s = 1; s <= 3; ++s) {
            float sd_step = 0.25f * float(s);
            acc += clamp(sample_sdf(P, sdf_grid, pos + nrm * sd_step) / sd_step, 0.0f, 1.0f);
        }
        sdf_ao = 0.35f + 0.65f * (acc / 3.0f);
    }

    if (mat_idx > 0u && mat_idx <= P.mat_meta.x) {
        MaterialGpu mg = materials[mat_idx - 1u];
        uint lobe_id = classify_lobe(mg);
        float3 dd, ds;
        eval_direct_mtl(tlas, meta, materials, P, pos, nrm, rd, mat_idx, m.albedo_rough.rgb, m.emissive_meta.rgb, sdf_ao, true, dd, ds);

        float ndv = max(1e-4f, dot(nrm, -rd));
        float metallic = mg.base_color_metallic.w;
        float rough = clamp(mg.rough_aniso.x, 0.04f, 1.0f);
        float ior = max(mg.spec_tint_ior.w, 1.0f);
        float coat_w = mg.coat_tint_weight.w;
        float coat_rough = clamp(mg.coat_irid.x, 0.04f, 1.0f);
        float coat_ior = max(mg.coat_irid.y, 1.0f);
        float sheen_w = mg.sheen_col_weight.w;
        float trans = mg.sheen_trans.z;
        float disp = mg.emissive_disp.w;

        float f0_s = (ior - 1.0f) / (ior + 1.0f);
        f0_s = f0_s * f0_s * mg.f82_spec_level.w;
        float3 f0_d = min(float3(f0_s) * mg.spec_tint_ior.rgb, float3(1.0f));
        float p5_v = pow5f(ndv);
        float3 F_d_v = f0_d + (1.0f - f0_d) * p5_v;
        float3 F_env = mix(F_d_v, fresnel_f82(ndv, mg.base_color_metallic.rgb, mg.f82_spec_level.rgb), metallic);
        float f0_c = (coat_ior - 1.0f) / (coat_ior + 1.0f); f0_c *= f0_c;
        float F_coat_v = f0_c + (1.0f - f0_c) * p5_v;

        float3 rdir = normalize(reflect(rd, nrm));
        ray rr; rr.origin = pos + nrm * 0.015f; rr.direction = rdir; rr.min_distance = 0.008f; rr.max_distance = 160.0f;
        auto rhit = inter.intersect(rr, tlas, 0xFFu);
        float3 refl_rad = eval_sky(P, rdir);
        if (rhit.type != intersection_type::none) {
            uint rtri = min(rhit.primitive_id, P.counts.x - 1u);
            TriMeta rm = meta[rtri];
            float3 rpos = rr.origin + rdir * rhit.distance;
            float3 rn = smooth_hit_normal(rm, rpos);
            if (dot(rn, rdir) > 0.0f) rn = -rn;
            uint rmi = uint(rm.normal_mat.w + 0.5f);
            float3 rdd, rds;
            eval_direct_mtl(tlas, meta, materials, P, rpos, rn, rdir, rmi, rm.albedo_rough.rgb, rm.emissive_meta.rgb, 1.0f, false, rdd, rds);
            refl_rad = rdd + rds;
            if (rmi > 0u && rmi <= P.mat_meta.x) {
                MaterialGpu rmg = materials[rmi - 1u];
                if (rmg.base_color_metallic.w > 0.5f && rmg.rough_aniso.x < 0.35f) {
                    float3 r2dir = normalize(reflect(rdir, rn));
                    refl_rad += eval_sky(P, r2dir) * rmg.base_color_metallic.rgb * (1.0f - rmg.rough_aniso.x) * 0.55f;
                }
            }
        }

        float rough_att = clamp(1.0f - rough * 0.72f, 0.05f, 1.0f);
        float coat_env_att = clamp(1.0f - coat_rough * 0.65f, 0.1f, 1.0f);
        float3 sky_env = (0.20f * P.sky_horizon.rgb + 0.12f * P.sky_zenith.rgb) * sdf_ao;
        float3 coat_att = mix(float3(1.0f), mg.coat_tint_weight.rgb * (1.0f - F_coat_v), coat_w);

        ds += refl_rad * F_env * rough_att * coat_att +
              ((coat_w > 0.001f) ? (refl_rad * coat_w * F_coat_v * coat_env_att) : float3(0.0f)) +
              ((sheen_w > 0.001f) ? (sheen_w * mg.sheen_col_weight.rgb * pow(1.0f - ndv, 3.0f) * sky_env * 1.15f * coat_att) : float3(0.0f));

        float3 trans_rgb = float3(0.0f);
        if (trans > 0.01f && metallic < 0.99f) {
            int max_steps = int(clamp(float(P.mat_meta.y > 0u ? P.mat_meta.y : 4u), 2.0f, 8.0f));
            float3 refr_c;
            if (P.mat_meta.z != 0u && disp > 0.001f) {
                float cr = trace_refract_mtl(tlas, meta, materials, P, pos, rd, nrm, cauchy_ior(ior, disp, 656.3f), mg.atten_col_dist.rgb, mg.atten_col_dist.w, max_steps).r;
                float cg = trace_refract_mtl(tlas, meta, materials, P, pos, rd, nrm, cauchy_ior(ior, disp, 587.6f), mg.atten_col_dist.rgb, mg.atten_col_dist.w, max_steps).g;
                float cb = trace_refract_mtl(tlas, meta, materials, P, pos, rd, nrm, cauchy_ior(ior, disp, 486.1f), mg.atten_col_dist.rgb, mg.atten_col_dist.w, max_steps).b;
                refr_c = float3(cr, cg, cb);
            } else {
                refr_c = trace_refract_mtl(tlas, meta, materials, P, pos, rd, nrm, ior, mg.atten_col_dist.rgb, mg.atten_col_dist.w, max_steps);
            }
            trans_rgb = refr_c * mg.base_color_metallic.rgb * trans * (1.0f - metallic) * (1.0f - F_d_v) * coat_att;
        }

        out_radiance[idx] = float4(dd + ds + trans_rgb, 1.0f);
        out_motion_miss[idx] = float4(mv, 1.0f, float(lobe_id));
        return;
    }

    float ndl = max(0.0f, dot(nrm, P.sun_dir_fov.xyz));
    float vis = 1.0f;
    if (ndl > 0.001f) {
        intersector<triangle_data, instancing> si;
        si.assume_geometry_type(geometry_type::triangle);
        si.force_opacity(forced_opacity::opaque);
        si.accept_any_intersection(true);
        ray sr; sr.origin = pos + nrm * 0.015f; sr.direction = P.sun_dir_fov.xyz;
        sr.min_distance = 0.005f; sr.max_distance = 250.0f;
        if (si.intersect(sr, tlas, 0xFFu).type != intersection_type::none) vis = 0.0f;
    }
    float3 direct = m.emissive_meta.rgb + m.albedo_rough.rgb * (P.sun_color_aspect.rgb * (ndl * vis) + P.sky_horizon.rgb * (0.18f * sdf_ao));
    float3 refl_d = reflect(rd, nrm);
    ray rr; rr.origin = pos + nrm * 0.015f; rr.direction = refl_d; rr.min_distance = 0.005f; rr.max_distance = 180.0f;
    auto rhit = inter.intersect(rr, tlas, 0xFFu);
    float3 refl_rad = eval_sky(P, refl_d);
    if (rhit.type != intersection_type::none) {
        TriMeta rm = meta[min(rhit.primitive_id, P.counts.x - 1u)];
        float3 rn = smooth_hit_normal(rm, rr.origin + refl_d * rhit.distance);
        if (dot(rn, refl_d) > 0.0f) rn = -rn;
        float rndl = max(0.0f, dot(rn, P.sun_dir_fov.xyz));
        refl_rad = rm.emissive_meta.rgb + rm.albedo_rough.rgb * (P.sun_color_aspect.rgb * rndl + P.sky_horizon.rgb * 0.20f);
    }
    float fres = clamp(mix(0.04f, 0.92f, m.emissive_meta.w) + (1.0f - max(0.0f, dot(nrm, -rd))) * 0.35f * (1.0f - m.albedo_rough.w), 0.0f, 0.95f);
    float3 rad = mix(direct, direct * (1.0f - fres) + refl_rad * fres, clamp(1.0f - m.albedo_rough.w * 0.75f, 0.05f, 1.0f));
    out_radiance[idx] = float4(rad, 1.0f);
    out_motion_miss[idx] = float4(mv, 1.0f, (m.albedo_rough.w < 0.25f) ? 2.0f : 1.0f);
}
)MSL";

static uint64_t metal_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

typedef struct MetalRtBackend {
    SageAllocator allocator;
    uint32_t width;
    uint32_t height;
    int32_t hw_raytracing;

    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> pipe_hw;

    id<MTLAccelerationStructure> blas;
    id<MTLAccelerationStructure> tlas;
    id<MTLBuffer> buf_meta;
    id<MTLBuffer> buf_sdf;
    id<MTLBuffer> buf_mats;
    id<MTLBuffer> buf_rad;
    id<MTLBuffer> buf_nrm;
    id<MTLBuffer> buf_alb;
    id<MTLBuffer> buf_mot;

    uint32_t tri_count;
    uint32_t prim_count;
    uint32_t bvh_nodes;
    uint32_t mat_count;
    uint32_t sdf_dims[3];
    float sdf_min[3];
    float sdf_max[3];
    int32_t has_sdf;
    uint64_t gpu_bytes;
} MetalRtBackend;

static void* metal_rt_create(const SageRtConfig* cfg, const SageAllocator* alloc) {
    if (!cfg || cfg->width == 0u || cfg->height == 0u) return NULL;
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev || !dev.supportsRaytracing) return NULL;

        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) return NULL;

        MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
        opts.languageVersion = MTLLanguageVersion3_0;
        NSError* err = nil;
        NSString* src = [NSString stringWithUTF8String:kEmbeddedMetalRtSource];
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
        if (!lib) return NULL;
        id<MTLFunction> fn = [lib newFunctionWithName:@"sage_rt_metal_hw_trace"];
        if (!fn) return NULL;
        id<MTLComputePipelineState> pipe = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pipe) return NULL;

        MetalRtBackend* bk = (MetalRtBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
        if (!bk) return NULL;
        bk->allocator = *alloc;
        bk->width = cfg->width;
        bk->height = cfg->height;
        bk->hw_raytracing = 1;
        bk->device = dev;
        bk->queue = queue;
        bk->pipe_hw = pipe;

        size_t npix = (size_t)cfg->width * (size_t)cfg->height;
        size_t vec4_bytes = npix * 4u * sizeof(float);
        bk->buf_rad = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        bk->buf_nrm = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        bk->buf_alb = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        bk->buf_mot = [dev newBufferWithLength:vec4_bytes options:MTLResourceStorageModeShared];
        float dummy_sdf = 4.0f;
        bk->buf_sdf = [dev newBufferWithBytes:&dummy_sdf length:sizeof(float) options:MTLResourceStorageModeShared];
        SageMaterialGpu dummy_mat;
        SageMaterialDesc def = sage_material_desc_default();
        sage_material_pack_gpu(&def, &dummy_mat);
        bk->buf_mats = [dev newBufferWithBytes:&dummy_mat length:sizeof(SageMaterialGpu) options:MTLResourceStorageModeShared];
        if (!bk->buf_rad || !bk->buf_nrm || !bk->buf_alb || !bk->buf_mot || !bk->buf_sdf || !bk->buf_mats) {
            sage_free(alloc, bk);
            return NULL;
        }
        bk->gpu_bytes = (uint64_t)vec4_bytes * 4u + sizeof(SageMaterialGpu);
        return bk;
    }
}

static void metal_rt_destroy(void* impl) {
    MetalRtBackend* bk = (MetalRtBackend*)impl;
    if (!bk) return;
    @autoreleasepool {
        bk->blas = nil;
        bk->tlas = nil;
        bk->buf_meta = nil;
        bk->buf_sdf = nil;
        bk->buf_mats = nil;
        bk->buf_rad = nil;
        bk->buf_nrm = nil;
        bk->buf_alb = nil;
        bk->buf_mot = nil;
        bk->pipe_hw = nil;
        bk->queue = nil;
        bk->device = nil;
    }
    SageAllocator alloc = bk->allocator;
    sage_free(&alloc, bk);
}

static SageResult metal_rt_upload(void* impl, const SageRtScene* scene) {
    MetalRtBackend* bk = (MetalRtBackend*)impl;
    if (!bk || !scene) return SAGE_ERR_ARGUMENT;

    SageRtHwMeshBlob blob;
    SageResult r = sage_rt_hw_tessellate_scene(scene, &bk->allocator, &blob);
    if (r != SAGE_OK) return r;

    @autoreleasepool {
        id<MTLBuffer> vbuf = [bk->device newBufferWithBytes:blob.vertices
                                                     length:(NSUInteger)blob.vertex_count * sizeof(SageRtHwTriVertex)
                                                    options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibuf = [bk->device newBufferWithBytes:blob.indices
                                                     length:(NSUInteger)blob.index_count * sizeof(uint32_t)
                                                    options:MTLResourceStorageModeShared];
        bk->buf_meta = [bk->device newBufferWithBytes:blob.tri_meta
                                               length:(NSUInteger)blob.triangle_count * sizeof(SageRtHwTriMeta)
                                              options:MTLResourceStorageModeShared];
        if (!vbuf || !ibuf || !bk->buf_meta) {
            sage_rt_hw_mesh_blob_free(&blob);
            return SAGE_ERR_NOMEM;
        }

        /* 1. Build Metal 3 BLAS (MTLPrimitiveAccelerationStructureDescriptor) */
        MTLAccelerationStructureTriangleGeometryDescriptor* geom =
            [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        geom.vertexBuffer = vbuf;
        geom.vertexStride = sizeof(SageRtHwTriVertex);
        geom.indexBuffer = ibuf;
        geom.indexType = MTLIndexTypeUInt32;
        geom.triangleCount = blob.triangle_count;
        geom.opaque = YES;

        MTLPrimitiveAccelerationStructureDescriptor* blas_desc =
            [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        blas_desc.geometryDescriptors = @[ geom ];

        MTLAccelerationStructureSizes blas_sizes =
            [bk->device accelerationStructureSizesWithDescriptor:blas_desc];
        id<MTLAccelerationStructure> blas =
            [bk->device newAccelerationStructureWithSize:blas_sizes.accelerationStructureSize];
        id<MTLBuffer> blas_scratch =
            [bk->device newBufferWithLength:blas_sizes.buildScratchBufferSize
                                    options:MTLResourceStorageModePrivate];

        /* 2. Build Metal 3 TLAS (MTLInstanceAccelerationStructureDescriptor) */
        MTLAccelerationStructureInstanceDescriptor inst;
        memset(&inst, 0, sizeof(inst));
        inst.transformationMatrix.columns[0] = MTLPackedFloat3Make(1.0f, 0.0f, 0.0f);
        inst.transformationMatrix.columns[1] = MTLPackedFloat3Make(0.0f, 1.0f, 0.0f);
        inst.transformationMatrix.columns[2] = MTLPackedFloat3Make(0.0f, 0.0f, 1.0f);
        inst.transformationMatrix.columns[3] = MTLPackedFloat3Make(0.0f, 0.0f, 0.0f);
        inst.options = MTLAccelerationStructureInstanceOptionOpaque;
        inst.mask = 0xFFu;
        inst.accelerationStructureIndex = 0u;

        id<MTLBuffer> inst_buf = [bk->device newBufferWithBytes:&inst
                                                         length:sizeof(inst)
                                                        options:MTLResourceStorageModeShared];
        MTLInstanceAccelerationStructureDescriptor* tlas_desc =
            [MTLInstanceAccelerationStructureDescriptor descriptor];
        tlas_desc.instancedAccelerationStructures = @[ blas ];
        tlas_desc.instanceCount = 1u;
        tlas_desc.instanceDescriptorBuffer = inst_buf;

        MTLAccelerationStructureSizes tlas_sizes =
            [bk->device accelerationStructureSizesWithDescriptor:tlas_desc];
        id<MTLAccelerationStructure> tlas =
            [bk->device newAccelerationStructureWithSize:tlas_sizes.accelerationStructureSize];
        id<MTLBuffer> tlas_scratch =
            [bk->device newBufferWithLength:tlas_sizes.buildScratchBufferSize
                                    options:MTLResourceStorageModePrivate];

        id<MTLCommandBuffer> cmd = [bk->queue commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> enc = [cmd accelerationStructureCommandEncoder];
        [enc buildAccelerationStructure:blas descriptor:blas_desc scratchBuffer:blas_scratch scratchBufferOffset:0];
        [enc buildAccelerationStructure:tlas descriptor:tlas_desc scratchBuffer:tlas_scratch scratchBufferOffset:0];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];

        /* 3. Upload shared 256-byte SageMaterialGpu[] buffer */
        uint32_t mcnt = sage_rt_scene_material_count(scene);
        const SageMaterialGpu* mgpus = sage_rt_scene_materials_gpu(scene);
        if (mcnt > 0u && mgpus) {
            bk->buf_mats = [bk->device newBufferWithBytes:mgpus
                                                   length:(NSUInteger)mcnt * sizeof(SageMaterialGpu)
                                                  options:MTLResourceStorageModeShared];
            bk->mat_count = mcnt;
        } else {
            SageMaterialGpu dummy_mat;
            SageMaterialDesc def = sage_material_desc_default();
            sage_material_pack_gpu(&def, &dummy_mat);
            bk->buf_mats = [bk->device newBufferWithBytes:&dummy_mat
                                                   length:sizeof(SageMaterialGpu)
                                                  options:MTLResourceStorageModeShared];
            bk->mat_count = 0u;
        }

        bk->blas = blas;
        bk->tlas = tlas;
        bk->tri_count = blob.triangle_count;
        bk->prim_count = sage_rt_scene_primitive_count(scene);
        bk->bvh_nodes = sage_rt_scene_bvh_node_count(scene);
        bk->gpu_bytes = (uint64_t)bk->width * (uint64_t)bk->height * 64u +
                        (uint64_t)blas_sizes.accelerationStructureSize +
                        (uint64_t)tlas_sizes.accelerationStructureSize +
                        (uint64_t)blob.triangle_count * sizeof(SageRtHwTriMeta) +
                        (uint64_t)(bk->mat_count ? bk->mat_count : 1u) * sizeof(SageMaterialGpu);

        const SageRtSdfBrick* sdf = sage_rt_scene_sdf(scene);
        if (sdf && sdf->distances && sdf->header.dim_x > 0u) {
            size_t cnt = (size_t)sdf->header.dim_x * sdf->header.dim_y * sdf->header.dim_z;
            bk->buf_sdf = [bk->device newBufferWithBytes:sdf->distances
                                                 length:cnt * sizeof(float)
                                                options:MTLResourceStorageModeShared];
            bk->sdf_dims[0] = sdf->header.dim_x;
            bk->sdf_dims[1] = sdf->header.dim_y;
            bk->sdf_dims[2] = sdf->header.dim_z;
            memcpy(bk->sdf_min, sdf->header.aabb_min, sizeof(float) * 3u);
            memcpy(bk->sdf_max, sdf->header.aabb_max, sizeof(float) * 3u);
            bk->has_sdf = 1;
        } else {
            bk->has_sdf = 0;
        }
    }

    sage_rt_hw_mesh_blob_free(&blob);
    return SAGE_OK;
}

static SageResult metal_rt_trace(void* impl,
                                 const SageRtScene* scene,
                                 const SageRtFrameParams* params,
                                 SageRtFrameBuffers* io_buffers,
                                 SageRtStats* out_stats) {
    MetalRtBackend* bk = (MetalRtBackend*)impl;
    if (!bk || !scene || !params || !io_buffers) return SAGE_ERR_ARGUMENT;
    if (!bk->tlas) {
        SageResult ur = metal_rt_upload(bk, scene);
        if (ur != SAGE_OK) return ur;
    }

    uint64_t t0 = metal_now_ns();
    @autoreleasepool {
        MetalRtParams mp;
        memset(&mp, 0, sizeof(mp));
        memcpy(mp.cam_pos, params->cam_pos, sizeof(float) * 3u);
        memcpy(mp.cam_fwd, params->cam_forward, sizeof(float) * 3u);
        memcpy(mp.cam_right, params->cam_right, sizeof(float) * 3u);
        memcpy(mp.cam_up, params->cam_up, sizeof(float) * 3u);
        memcpy(mp.sun_dir_fov, params->sun_dir, sizeof(float) * 3u);
        mp.sun_dir_fov[3] = params->fov_y_rad;
        memcpy(mp.sun_color_aspect, params->sun_color, sizeof(float) * 3u);
        mp.sun_color_aspect[3] = (float)bk->width / (float)bk->height;
        memcpy(mp.sky_zenith, params->sky_zenith, sizeof(float) * 3u);
        memcpy(mp.sky_horizon, params->sky_horizon, sizeof(float) * 3u);
        memcpy(mp.prev_vp, params->prev_view_proj, sizeof(float) * 16u);
        mp.dims[0] = bk->width;
        mp.dims[1] = bk->height;
        mp.dims[2] = params->frame_index;
        mp.dims[3] = (params->enable_ssr ? 1u : 0u) | (params->enable_sdf_gi ? 2u : 0u);
        memcpy(mp.sdf_min_dimx, bk->sdf_min, sizeof(float) * 3u);
        mp.sdf_min_dimx[3] = (float)bk->sdf_dims[0];
        memcpy(mp.sdf_max_dimy, bk->sdf_max, sizeof(float) * 3u);
        mp.sdf_max_dimy[3] = (float)bk->sdf_dims[1];
        mp.counts[0] = bk->tri_count;
        mp.counts[1] = bk->sdf_dims[2];
        mp.counts[2] = (uint32_t)bk->has_sdf;
        mp.mat_meta[0] = bk->mat_count;
        mp.mat_meta[1] = params->max_bounces ? params->max_bounces : 4u;
        mp.mat_meta[2] = (params->enable_dispersion >= 0) ? 1u : 0u;

        id<MTLCommandBuffer> cmd = [bk->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:bk->pipe_hw];
        [enc useResource:bk->blas usage:MTLResourceUsageRead];
        [enc setAccelerationStructure:bk->tlas atBufferIndex:0];
        [enc setBuffer:bk->buf_meta offset:0 atIndex:1];
        [enc setBuffer:bk->buf_sdf offset:0 atIndex:2];
        [enc setBytes:&mp length:sizeof(mp) atIndex:3];
        [enc setBuffer:bk->buf_rad offset:0 atIndex:4];
        [enc setBuffer:bk->buf_nrm offset:0 atIndex:5];
        [enc setBuffer:bk->buf_alb offset:0 atIndex:6];
        [enc setBuffer:bk->buf_mot offset:0 atIndex:7];
        [enc setBuffer:bk->buf_mats offset:0 atIndex:8];
        [enc dispatchThreads:MTLSizeMake(bk->width, bk->height, 1)
       threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];

        size_t npix = (size_t)bk->width * (size_t)bk->height;
        memcpy(io_buffers->noisy_radiance_rgba, [bk->buf_rad contents], npix * 4u * sizeof(float));
        memcpy(io_buffers->gbuf_normal_rough,   [bk->buf_nrm contents], npix * 4u * sizeof(float));
        memcpy(io_buffers->gbuf_albedo_depth,   [bk->buf_alb contents], npix * 4u * sizeof(float));
        const float* mot = (const float*)[bk->buf_mot contents];
        uint32_t traced = 0u;
        for (size_t i = 0u; i < npix; ++i) {
            io_buffers->motion_vectors_xy[i * 2u + 0u] = mot[i * 4u + 0u];
            io_buffers->motion_vectors_xy[i * 2u + 1u] = mot[i * 4u + 1u];
            uint8_t m = mot[i * 4u + 2u] > 0.5f ? 1u : 0u;
            io_buffers->miss_mask[i] = m;
            if (io_buffers->lobe_id_mask) {
                io_buffers->lobe_id_mask[i] = (uint8_t)(mot[i * 4u + 3u] + 0.5f);
            }
            if (m) traced++;
        }

        uint64_t t1 = metal_now_ns();
        if (out_stats) {
            out_stats->active_backend = SAGE_RT_BACKEND_METAL;
            out_stats->width = bk->width;
            out_stats->height = bk->height;
            out_stats->total_pixels = (uint32_t)npix;
            out_stats->ssr_hit_pixels = 0u;
            out_stats->rt_traced_pixels = traced;
            out_stats->bvh_nodes = bk->bvh_nodes;
            out_stats->primitives = bk->prim_count;
            out_stats->gpu_bytes_used = bk->gpu_bytes;
            out_stats->trace_time_ms = (double)(t1 - t0) / 1e6;
        }
    }
    return SAGE_OK;
}

static const SageRayTracerOps kMetalRtOps = {
    SAGE_RT_BACKEND_METAL, "metal3_hw_rt",
    metal_rt_create, metal_rt_destroy, metal_rt_upload, metal_rt_trace
};

extern "C" void sage_rt_hw_set_metal_probe(void (*fn)(int32_t*, int32_t*, char*, size_t));

static void metal_probe_device(int32_t* out_avail, int32_t* out_hw_rt,
                               char* out_name, size_t name_cap) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (out_avail) *out_avail = dev ? 1 : 0;
        if (out_hw_rt) *out_hw_rt = (dev && dev.supportsRaytracing) ? 1 : 0;
        if (out_name && name_cap > 0u) {
            if (dev && dev.name) {
                const char* s = [dev.name UTF8String];
                strncpy(out_name, s ? s : "Apple Metal", name_cap - 1u);
                out_name[name_cap - 1u] = '\0';
            } else {
                out_name[0] = '\0';
            }
        }
    }
}

extern "C" SageResult sage_rt_metal_register(void) {
    sage_rt_hw_set_metal_probe(metal_probe_device);
    return sage_rt_register_backend(&kMetalRtOps);
}
