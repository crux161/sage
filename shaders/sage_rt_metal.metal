/*
 * SAGE M13/M18 Native Apple Silicon Metal 3 Hardware Ray Tracing Shaders.
 *
 * Uses Metal 3 native `instance_acceleration_structure` (TLAS -> BLAS) and
 * inline `metal::raytracing::intersector<triangle_data, instancing>` on M3/M4+
 * hardware ray-tracing accelerators, reading the exact shared 256-byte
 * `SageMaterialGpu` buffer at `buffer(8)`:
 *   - Full-spectrum Disney/OpenPBR BSDF (Oren-Nayar, anisotropic GGX +
 *     Kulla-Conty, F82 conductor, Belcour-Barla iridescence, clearcoat, Charlie sheen)
 *   - Multi-bounce Snell BTDF + nested IOR + Beer-Lambert + 3-channel Cauchy dispersion
 *   - Christensen-Burley wrapped & backlit thickness BSSRDF
 */
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

constant float PI_F = 3.14159265359f;

struct TriMeta {
    float4 normal_mat;     /* xyz = geometric normal, w = 1-based material_index (0 = legacy) */
    float4 albedo_rough;   /* rgb = albedo, w = roughness */
    float4 emissive_meta;  /* rgb = emissive, w = metallic */
    float4 sphere_geo;     /* xyz = sphere center, w = radius (>0 => analytic smooth normal) */
};

/* Exact 256-byte SageMaterialGpu record (16 x float4) */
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
    float4 cam_pos;
    float4 cam_fwd;
    float4 cam_right;
    float4 cam_up;
    float4 sun_dir_fov;      /* xyz = sun_dir, w = fov_y_rad */
    float4 sun_color_aspect; /* rgb = sun_color, w = aspect */
    float4 sky_zenith;
    float4 sky_horizon;
    float4x4 prev_vp;
    uint4 dims;              /* x = w, y = h, z = frame_idx, w = flags */
    float4 sdf_min_dimx;     /* xyz = aabb_min, w = dim_x */
    float4 sdf_max_dimy;     /* xyz = aabb_max, w = dim_y */
    uint4 counts;            /* x = tri_count, y = sdf_dim_z, z = has_sdf, w = pad */
    uint4 mat_meta;          /* x = mat_count, y = max_bounces, z = enable_dispersion, w = scene_has_dispersion */
    uint4 pt_meta;           /* x = total_spp, y = sample_offset, z = chunk_spp, w = flags */
};

static inline float3 eval_sky(constant MetalRtParams& P, float3 d) {
    float t = clamp(d.y * 0.5f + 0.5f, 0.0f, 1.0f);
    float3 col = mix(P.sky_horizon.rgb, P.sky_zenith.rgb, t);
    float sd = max(0.0f, dot(d, P.sun_dir_fov.xyz));
    return col + P.sun_color_aspect.rgb * (pow(sd, 64.0f) * 2.5f);
}

static inline float sample_sdf(constant MetalRtParams& P, device const float* sdf_grid, float3 pos) {
    if (P.counts.z == 0u) return 10.0f;
    float3 mn = P.sdf_min_dimx.xyz;
    float3 mx = P.sdf_max_dimy.xyz;
    float3 u = (pos - mn) / max(mx - mn, float3(1e-4f));
    if (any(u < float3(0.0f)) || any(u > float3(1.0f))) return 2.0f;
    uint dx = uint(P.sdf_min_dimx.w);
    uint dy = uint(P.sdf_max_dimy.w);
    uint dz = P.counts.y;
    uint ix = min(uint(u.x * float(dx - 1u)), dx - 1u);
    uint iy = min(uint(u.y * float(dy - 1u)), dy - 1u);
    uint iz = min(uint(u.z * float(dz - 1u)), dz - 1u);
    return sdf_grid[(iz * dy + iy) * dx + ix];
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
    float3 L = (P.sun_dir_fov.xyz / max(length(P.sun_dir_fov.xyz), 1e-8));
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

    float3 H = ((V + L) / max(length(V + L), 1e-8));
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
    float ior_c, float3 atten_col, float atten_dist, bool thin_entry, float wavelength_nm, int max_steps)
{
    float3 cur_dir = thin_entry ? entry_rd : refract(entry_rd, entry_nrm, 1.0f / max(ior_c, 1.0f));
    if (dot(cur_dir, cur_dir) < 1e-6f) return eval_sky(P, entry_rd);
    cur_dir = normalize(cur_dir);
    float3 cur_pos = entry_pos - entry_nrm * 0.012f;
    float ior_stack[4] = { 1.0f, max(ior_c, 1.0f), 1.0f, 1.0f };
    int sp = thin_entry ? 0 : 1;
    float3 throughput = float3(1.0f);
    /* Beer-Lambert parameters per medium, pushed/popped with ior_stack (nested dielectrics). */
    float3 atten_col_stack[4];
    float atten_dist_stack[4];
    atten_col_stack[0] = float3(1.0f); atten_col_stack[1] = atten_col;
    atten_col_stack[2] = float3(1.0f); atten_col_stack[3] = float3(1.0f);
    atten_dist_stack[0] = 0.0f; atten_dist_stack[1] = atten_dist;
    atten_dist_stack[2] = 0.0f; atten_dist_stack[3] = 0.0f;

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

        if (sp > 0 && atten_dist_stack[sp] > 1e-4f) {
            throughput *= beer_lambert(atten_col_stack[sp], atten_dist_stack[sp], h.distance);
        }
        uint htri = min(h.primitive_id, P.counts.x - 1u);
        TriMeta hm_t = meta[htri];
        float3 hpos = cur_pos + cur_dir * h.distance;
        float3 hnrm = smooth_hit_normal(hm_t, hpos);
        uint hmi = uint(hm_t.normal_mat.w + 0.5f);
        bool is_trans = false;
        float hit_ior = 1.0f;
        float3 nac = float3(1.0f); float nad = 0.0f;
        if (hmi > 0u && hmi <= P.mat_meta.x && materials[hmi - 1u].sheen_trans.z > 0.1f) {
            is_trans = true;
            hit_ior = wavelength_nm>0.0f ? cauchy_ior(materials[hmi-1u].spec_tint_ior.w,materials[hmi-1u].emissive_disp.w,wavelength_nm) : max(materials[hmi - 1u].spec_tint_ior.w, 1.0f);
            nac = materials[hmi - 1u].atten_col_dist.rgb;
            nad = materials[hmi - 1u].atten_col_dist.w;
        }
        if (!is_trans) {
            float3 fn = (dot(hnrm, cur_dir) > 0.0f) ? -hnrm : hnrm;
            float3 dd, ds;
            eval_direct_mtl(tlas, meta, materials, P, hpos, fn, cur_dir, hmi, hm_t.albedo_rough.rgb, hm_t.emissive_meta.rgb, 1.0f, false, dd, ds);
            return (dd + ds) * throughput;
        }
        if ((materials[hmi-1u].flags_meta.y & 2u) != 0u) { cur_pos=hpos+cur_dir*0.012f; continue; }
        bool exiting = (dot(hnrm, cur_dir) > 0.0f && sp > 0);
        float3 face_n = exiting ? -hnrm : hnrm;
        float eta_t = exiting ? ior_stack[sp - 1] : hit_ior;
        float3 next_dir = refract(cur_dir, face_n, ior_stack[sp] / max(eta_t, 1.0f));
        if (dot(next_dir, next_dir) > 1e-6f) {
            if (exiting) { if (sp > 0) sp--; }
            else if (sp < 3) { ++sp; ior_stack[sp] = hit_ior; atten_col_stack[sp] = nac; atten_dist_stack[sp] = nad; }
            cur_dir = normalize(next_dir);
            cur_pos = hpos - face_n * 0.012f;
        } else {
            cur_dir = normalize(reflect(cur_dir, face_n));
            cur_pos = hpos + face_n * 0.012f;
        }
    }
    return eval_sky(P, cur_dir) * throughput;
}

/* =========================================================================
 * M18 Native Metal 3 Hardware Stochastic Multi-SPP BSDF/BTDF/RW-BSSRDF
 * =========================================================================*/
constant float PT_INV_PI = 0.31830988618f;
constant float PT_TWO_PI = 6.28318530718f;
constant float PT_INV_4PI = 0.07957747155f;
constant float PT_DELTA_ALPHA = 0.0015f;

static inline float pt_rng(thread uint& s) {
    s ^= s << 13u;
    s ^= s >> 17u;
    s ^= s << 5u;
    return float(s & 0xFFFFFFu) * (1.0f / 16777216.0f);
}

static inline float pt_mis_power(float a, float b) {
    float a2 = max(a, 0.0f); a2 *= a2;
    float b2 = max(b, 0.0f); b2 *= b2;
    return (a2 + b2 > 0.0f) ? (a2 / (a2 + b2)) : 0.0f;
}

static inline float pt_luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

static inline float pt_fresnel_dielectric(float cos_i, float eta_i, float eta_t) {
    float ci = clamp(fabs(cos_i), 0.0f, 1.0f);
    float ei = max(eta_i, 1e-4f), et = max(eta_t, 1e-4f);
    float eta = ei / et;
    float sin2_t = eta * eta * max(0.0f, 1.0f - ci * ci);
    if (sin2_t >= 1.0f) return 1.0f;
    float ct = sqrt(max(0.0f, 1.0f - sin2_t));
    float rp = (et * ci - ei * ct) / max(et * ci + ei * ct, 1e-8f);
    float rs = (ei * ci - et * ct) / max(ei * ci + et * ct, 1e-8f);
    return clamp(0.5f * (rp * rp + rs * rs), 0.0f, 1.0f);
}

static inline void pt_rough_to_alpha(float rough, float aniso, thread float& ax, thread float& ay) {
    float r = clamp(rough, 0.0f, 1.0f);
    float a = r * r;
    float an = clamp(aniso, -0.99f, 0.99f);
    float asp = sqrt(max(0.01f, 1.0f - 0.9f * fabs(an)));
    ax = clamp(an >= 0.0f ? a / asp : a * asp, 1e-4f, 1.0f);
    ay = clamp(an >= 0.0f ? a * asp : a / asp, 1e-4f, 1.0f);
}

static inline float pt_ggx_d(float3 h, float ax, float ay) {
    if (h.z <= 0.0f) return 0.0f;
    float hx = h.x / ax, hy = h.y / ay;
    float e = hx * hx + hy * hy + h.z * h.z;
    return 1.0f / max(PI_F * ax * ay * e * e, 1e-20f);
}

static inline float pt_ggx_lambda(float3 w, float ax, float ay) {
    float az = fabs(w.z);
    if (az <= 1e-6f) return 1e6f;
    float a2t2 = (ax * ax * w.x * w.x + ay * ay * w.y * w.y) / (az * az);
    return 0.5f * (-1.0f + sqrt(1.0f + max(0.0f, a2t2)));
}

static inline float pt_ggx_g1(float3 w, float ax, float ay) { return 1.0f / (1.0f + pt_ggx_lambda(w, ax, ay)); }
static inline float pt_ggx_g2(float3 wo, float3 wi, float ax, float ay) {
    return 1.0f / (1.0f + pt_ggx_lambda(wo, ax, ay) + pt_ggx_lambda(wi, ax, ay));
}

static inline float3 pt_ggx_sample_vndf(float3 wo_in, float ax, float ay, float u1, float u2) {
    float3 v = (wo_in.z < 0.0f) ? -wo_in : wo_in;
    float3 vh = normalize(float3(ax * v.x, ay * v.y, max(v.z, 1e-6f)));
    float lensq = vh.x * vh.x + vh.y * vh.y;
    float3 t1v = (lensq > 1e-12f) ? float3(-vh.y, vh.x, 0.0f) * rsqrt(lensq) : float3(1.0f, 0.0f, 0.0f);
    float3 t2v = cross(vh, t1v);
    float r = sqrt(clamp(u1, 0.0f, 0.999999f));
    float phi = PT_TWO_PI * clamp(u2, 0.0f, 0.999999f);
    float t1 = r * cos(phi);
    float t2 = r * sin(phi);
    float s = 0.5f * (1.0f + vh.z);
    t2 = (1.0f - s) * sqrt(max(0.0f, 1.0f - t1 * t1)) + s * t2;
    float tz = sqrt(max(0.0f, 1.0f - t1 * t1 - t2 * t2));
    float3 nh = t1 * t1v + t2 * t2v + tz * vh;
    float3 h = float3(ax * nh.x, ay * nh.y, max(0.0f, nh.z));
    float l = length(h);
    return (l > 1e-6f) ? (h / l) : float3(0.0f, 0.0f, 1.0f);
}

static inline float pt_ggx_pdf_vndf(float3 wo, float3 h, float ax, float ay) {
    float az = fabs(wo.z);
    if (h.z <= 0.0f || az <= 1e-6f) return 0.0f;
    float vdh = (wo.z >= 0.0f) ? dot(wo, h) : -dot(wo, h);
    if (vdh <= 0.0f) return 0.0f;
    return pt_ggx_g1(wo, ax, ay) * vdh * pt_ggx_d(h, ax, ay) / az;
}

constant float kPtGgxE[25] = {
    1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f,
    0.99347f, 0.95654f, 0.98624f, 0.99237f, 0.99433f,
    0.99512f, 0.82737f, 0.83630f, 0.86949f, 0.88995f,
    0.99151f, 0.70897f, 0.61299f, 0.56990f, 0.55517f,
    0.98742f, 0.58450f, 0.43675f, 0.35126f, 0.30685f
};
constant float kPtGgxEAvg[5] = { 1.00000f, 0.98411f, 0.85820f, 0.60451f, 0.40950f };

static inline float pt_ggx_dir_albedo(float mu, float rough) {
    float fx = clamp(fabs(mu), 0.0f, 1.0f) * 4.0f;
    float fy = clamp(rough, 0.0f, 1.0f) * 4.0f;
    int x0 = min(int(fx), 3), y0 = min(int(fy), 3);
    float tx = fx - float(x0), ty = fy - float(y0);
    float e0 = mix(kPtGgxE[y0 * 5 + x0], kPtGgxE[y0 * 5 + x0 + 1], tx);
    float e1 = mix(kPtGgxE[(y0 + 1) * 5 + x0], kPtGgxE[(y0 + 1) * 5 + x0 + 1], tx);
    return clamp(mix(e0, e1, ty), 0.0f, 1.0f);
}

static inline float pt_ggx_avg_albedo(float rough) {
    float fy = clamp(rough, 0.0f, 1.0f) * 4.0f;
    int y0 = min(int(fy), 3);
    return clamp(mix(kPtGgxEAvg[y0], kPtGgxEAvg[y0 + 1], fy - float(y0)), 0.0f, 1.0f);
}

static inline float pt_ggx_ms_geo(float mo, float mi, float rough) {
    float eo = pt_ggx_dir_albedo(mo, rough);
    float ei = pt_ggx_dir_albedo(mi, rough);
    float eavg = pt_ggx_avg_albedo(rough);
    float d = 1.0f - eavg;
    return (d > 1e-5f) ? max(0.0f, ((1.0f - eo) * (1.0f - ei)) / (PI_F * d)) : 0.0f;
}

static inline float pt_fresnel_ms(float favg, float eavg) {
    float d = 1.0f - favg * (1.0f - eavg);
    return (d > 1e-5f) ? clamp((favg * favg * eavg) / d, 0.0f, 1.0f) : favg;
}

static inline float pt_oren_nayar(float3 wo, float3 wi, float sig) {
    if (wo.z <= 0.0f || wi.z <= 0.0f) return 0.0f;
    sig = clamp(sig, 0.0f, 1.0f);
    if (sig <= 1e-5f) return PT_INV_PI;
    float mo = max(wo.z, 1e-5f), mi = max(wi.z, 1e-5f);
    float A = 1.0f / (1.0f + 0.295f * sig);
    float s = dot(wo, wi) - mo * mi;
    float t = (s > 0.0f) ? max(mo, mi) : 1.0f;
    return max(0.0f, PT_INV_PI * (A + sig * A * (s / t)));
}

static inline float pt_sheen_l(float x, float ag) {
    float p = (1.0f - ag) * (1.0f - ag);
    float a = mix(21.5473f, 25.3245f, p);
    float b = mix(3.82987f, 3.32435f, p);
    float c = mix(0.19823f, 0.16801f, p);
    float d = mix(-1.97760f, -1.27393f, p);
    float e = mix(-4.32054f, -4.85967f, p);
    return a / (1.0f + b * pow(max(x, 1e-4f), c)) + d * x + e;
}

static inline float pt_sheen_lambda(float ct, float ag) {
    ct = clamp(ct, 0.0f, 1.0f);
    float lam = (ct < 0.5f) ? exp(pt_sheen_l(ct, ag))
                            : exp(2.0f * pt_sheen_l(0.5f, ag) - pt_sheen_l(1.0f - ct, ag));
    return pow(lam, 1.0f + 2.0f * pow(1.0f - ct, 8.0f));
}

static inline float pt_charlie_sheen(float3 wo, float3 wi, float sr) {
    if (wo.z <= 0.0f || wi.z <= 0.0f) return 0.0f;
    float3 hr = wo + wi;
    float hl = length(hr);
    if (hl <= 1e-6f) return 0.0f;
    float3 h = hr / hl;
    if (h.z <= 0.0f) return 0.0f;
    float r = clamp(sr, 0.07f, 1.0f);
    float ag = clamp(r * r, 0.0049f, 1.0f);
    float ia = 1.0f / ag;
    float sh = sqrt(max(0.0f, 1.0f - h.z * h.z));
    float D = (2.0f + ia) * pow(max(sh, 1e-5f), ia) / PT_TWO_PI;
    float G = 1.0f / (1.0f + pt_sheen_lambda(wo.z, ag) + pt_sheen_lambda(wi.z, ag));
    return max(0.0f, (D * G) / max(4.0f * wo.z * wi.z, 1e-4f));
}

static inline float pt_sheen_albedo(float ct, float sr) {
    float m = 1.0f - clamp(ct, 0.0f, 1.0f);
    float r = clamp(sr, 0.07f, 1.0f);
    return clamp(mix(0.08f, 0.42f, r) + mix(0.75f, 0.48f, r) * (m * m * m), 0.0f, 0.95f);
}

static inline bool pt_refract_local(float3 wo, float3 h, float eta_o, float eta_i, thread float3& wi) {
    float co = dot(wo, h);
    float3 hn = h;
    if (co < 0.0f) { hn = -h; co = -co; }
    float eta = max(eta_o, 1e-4f) / max(eta_i, 1e-4f);
    float s2 = eta * eta * max(0.0f, 1.0f - co * co);
    if (s2 >= 1.0f) { wi = float3(0.0f); return false; }
    float ct = sqrt(max(0.0f, 1.0f - s2));
    wi = normalize(-eta * wo + (eta * co - ct) * hn);
    return true;
}

static inline float3 pt_eval_diel_fresnel(MaterialGpu m, float cos_oh, float eta_o, float eta_i) {
    float fb = pt_fresnel_dielectric(cos_oh, eta_o, eta_i);
    if (fb >= 0.999999f) return float3(1.0f);
    return clamp(float3(fb * m.f82_spec_level.w) * m.spec_tint_ior.rgb, 0.0f, 1.0f);
}

static inline float pt_coat_t1(MaterialGpu m, float mu, float coat_ior) {
    return (m.coat_tint_weight.w <= 1e-5f) ? 1.0f : (1.0f - m.coat_tint_weight.w * pt_fresnel_dielectric(mu, 1.0f, coat_ior));
}

static inline float pt_sheen_t1(MaterialGpu m, float mu) {
    float sc = max(m.sheen_col_weight.r, max(m.sheen_col_weight.g, m.sheen_col_weight.b));
    return (m.sheen_col_weight.w <= 1e-5f) ? 1.0f : (1.0f - m.sheen_col_weight.w * sc * pt_sheen_albedo(mu, m.sheen_trans.x));
}

struct PtLobeProbs {
    float p_coat, p_metal, p_glass, p_spec, p_trans, p_cos;
    bool linked_glass, thin_walled, exiting_solid;
    float ax, ay, ax_t, ay_t, a_coat, rough_t, eta_o, eta_i, ior_rel, coat_ior_rel;
};

static inline PtLobeProbs pt_lobe_probs(MaterialGpu m, float ext_ior, float3 wo) {
    PtLobeProbs lp;
    lp.p_coat = 0.0f; lp.p_metal = 0.0f; lp.p_glass = 0.0f; lp.p_spec = 0.0f; lp.p_trans = 0.0f; lp.p_cos = 0.0f;
    lp.linked_glass = false;
    lp.thin_walled = (m.flags_meta.y & 2u) != 0u;
    lp.ior_rel = max(m.spec_tint_ior.w, 1.0f) / max(ext_ior, 1.0f);
    lp.coat_ior_rel = max(m.coat_irid.y, 1.0f) / max(ext_ior, 1.0f);
    lp.rough_t = (m.sheen_trans.w < 0.0f) ? m.rough_aniso.x : m.sheen_trans.w;
    pt_rough_to_alpha(m.rough_aniso.x, m.rough_aniso.z, lp.ax, lp.ay);
    pt_rough_to_alpha(lp.rough_t, m.rough_aniso.z, lp.ax_t, lp.ay_t);
    lp.a_coat = clamp(m.coat_irid.x * m.coat_irid.x, 1e-4f, 1.0f);
    float mu_o = clamp(fabs(wo.z), 1e-5f, 1.0f);
    float diel = 1.0f - m.base_color_metallic.w;
    bool ms_on = (m.flags_meta.y & 16u) != 0u;

    if (lp.thin_walled) {
        lp.eta_o = 1.0f; lp.eta_i = 1.0f; lp.exiting_solid = false;
    } else if (wo.z < 0.0f) {
        lp.eta_o = lp.ior_rel; lp.eta_i = 1.0f; lp.exiting_solid = true;
        if (diel > 1e-4f && m.sheen_trans.z > 1e-4f) {
            lp.linked_glass = (fabs(lp.rough_t - m.rough_aniso.x) <= 1e-4f);
            if (lp.linked_glass) { lp.p_glass = 1.0f; }
            else {
                float fe = pt_fresnel_dielectric(mu_o, lp.eta_o, lp.eta_i);
                float pr = (max(lp.ax_t, lp.ay_t) <= PT_DELTA_ALPHA) ? fe : clamp(fe, 0.1f, 0.9f);
                lp.p_spec = pr; lp.p_trans = 1.0f - pr;
            }
        }
        return lp;
    } else {
        lp.eta_o = 1.0f; lp.eta_i = lp.ior_rel; lp.exiting_solid = false;
    }

    float w_coat = 0.0f, w_metal = 0.0f, w_glass = 0.0f, w_spec = 0.0f, w_trans = 0.0f, w_cos = 0.0f;
    float ts = pt_sheen_t1(m, mu_o), tc = pt_coat_t1(m, mu_o, lp.coat_ior_rel);
    float fc = m.coat_tint_weight.w * pt_fresnel_dielectric(mu_o, 1.0f, lp.coat_ior_rel);
    if (m.sheen_col_weight.w > 1e-4f) {
        float sc = max(m.sheen_col_weight.r, max(m.sheen_col_weight.g, m.sheen_col_weight.b));
        w_cos += m.sheen_col_weight.w * sc * pt_sheen_albedo(mu_o, m.sheen_trans.x);
    }
    if (m.coat_tint_weight.w > 1e-4f) {
        w_coat = ts * max(fc, 0.04f * m.coat_tint_weight.w);
        if (ms_on && lp.a_coat > PT_DELTA_ALPHA)
            w_cos += ts * m.coat_tint_weight.w * 0.05f * (1.0f - pt_ggx_dir_albedo(mu_o, m.coat_irid.x));
    }
    if (m.base_color_metallic.w > 1e-4f) {
        float em = pt_ggx_dir_albedo(mu_o, m.rough_aniso.x);
        float bl = max(0.05f, pt_luma(m.base_color_metallic.rgb));
        w_metal = ts * tc * m.base_color_metallic.w * bl * em;
        if (ms_on && max(lp.ax, lp.ay) > PT_DELTA_ALPHA)
            w_cos += ts * tc * m.base_color_metallic.w * bl * (1.0f - em);
    }
    if (diel > 1e-4f) {
        float3 fd = pt_eval_diel_fresnel(m, mu_o, 1.0f, lp.ior_rel);
        float fdl = max(fd.r, max(fd.g, fd.b));
        if (!lp.thin_walled && m.sheen_trans.z >= 0.999f &&
            fabs(lp.rough_t - m.rough_aniso.x) <= 1e-4f && fabs(lp.ior_rel - 1.0f) > 1e-4f) {
            lp.linked_glass = true;
            w_glass = ts * tc * diel;
        } else {
            if (fdl > 1e-5f || fabs(lp.ior_rel - 1.0f) > 1e-4f || m.coat_irid.z > 1e-4f)
                w_spec = ts * tc * diel * max(fdl, 0.04f * m.f82_spec_level.w);
            if (m.sheen_trans.z > 1e-4f)
                w_trans = ts * tc * diel * m.sheen_trans.z * max(1.0f - fdl, 0.05f);
            if (1.0f - m.sheen_trans.z > 1e-4f) {
                float da = mix(pt_luma(m.base_color_metallic.rgb), pt_luma(m.sss_col_weight.rgb), m.sss_col_weight.w);
                w_cos += ts * tc * diel * (1.0f - m.sheen_trans.z) * (1.0f - fdl) * max(da, 0.02f);
            }
            if (ms_on && (1.0f - m.sheen_trans.z) > 1e-4f && max(lp.ax, lp.ay) > PT_DELTA_ALPHA)
                w_cos += ts * tc * diel * (1.0f - m.sheen_trans.z) * fdl * (1.0f - pt_ggx_dir_albedo(mu_o, m.rough_aniso.x));
        }
    }
    float sum = w_coat + w_metal + w_glass + w_spec + w_trans + w_cos;
    if (sum > 1e-8f) {
        lp.p_coat = w_coat / sum; lp.p_metal = w_metal / sum; lp.p_glass = w_glass / sum;
        lp.p_spec = w_spec / sum; lp.p_trans = w_trans / sum; lp.p_cos = w_cos / sum;
    }
    return lp;
}

static inline float3 pt_bsdf_eval(MaterialGpu m, float ext_ior, float3 wo, float3 wi) {
    if (fabs(wo.z) <= 1e-6f || fabs(wi.z) <= 1e-6f) return float3(0.0f);
    if ((m.flags_meta.y & 8u) != 0u) return float3(0.0f);
    bool thin = (m.flags_meta.y & 2u) != 0u;
    bool dbl = (m.flags_meta.y & 1u) != 0u;
    bool ms_on = (m.flags_meta.y & 16u) != 0u;
    float ior = max(m.spec_tint_ior.w, 1.0f) / max(ext_ior, 1.0f);
    float cior = max(m.coat_irid.y, 1.0f) / max(ext_ior, 1.0f);
    float rt = (m.sheen_trans.w < 0.0f) ? m.rough_aniso.x : m.sheen_trans.w;
    float ax, ay, ax_t, ay_t;
    pt_rough_to_alpha(m.rough_aniso.x, m.rough_aniso.z, ax, ay);
    pt_rough_to_alpha(rt, m.rough_aniso.z, ax_t, ay_t);
    float ac = clamp(m.coat_irid.x * m.coat_irid.x, 1e-4f, 1.0f);
    if ((thin || (dbl && m.sheen_trans.z <= 1e-4f)) && wo.z < 0.0f) { wo.z = -wo.z; wi.z = -wi.z; }
    float diel = 1.0f - m.base_color_metallic.w;

    if (wo.z < 0.0f && wi.z < 0.0f) {
        if (diel > 1e-4f && m.sheen_trans.z > 1e-4f && max(ax, ay) > PT_DELTA_ALPHA) {
            float3 hr = -(wo + wi); float hl = length(hr);
            if (hl > 1e-6f) {
                float3 h = hr / hl;
                if (h.z > 0.0f) {
                    float F = pt_fresnel_dielectric(fabs(dot(wo, h)), ior, 1.0f);
                    float v = diel * m.sheen_trans.z * F * pt_ggx_d(h, ax, ay) * pt_ggx_g2(wo, wi, ax, ay) / max(4.0f * fabs(wo.z) * fabs(wi.z), 1e-8f);
                    return float3(v);
                }
            }
        }
        return float3(0.0f);
    }

    if (wo.z * wi.z < 0.0f) {
        if (diel <= 1e-4f || m.sheen_trans.z <= 1e-4f) return float3(0.0f);
        if (thin) {
            if (max(ax_t, ay_t) <= PT_DELTA_ALPHA) return float3(0.0f);
            float3 wim = float3(wi.x, wi.y, -wi.z);
            float3 hr = wo + wim; float hl = length(hr);
            if (hl <= 1e-6f) return float3(0.0f);
            float3 h = hr / hl; if (h.z <= 0.0f) return float3(0.0f);
            float3 F = pt_eval_diel_fresnel(m, clamp(dot(wo, h), 0.0f, 1.0f), 1.0f, ior);
            float tt = pt_sheen_t1(m, wo.z) * pt_sheen_t1(m, wim.z) * pt_coat_t1(m, wo.z, cior) * pt_coat_t1(m, wim.z, cior);
            float3 ct = mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
            return max(float3(0.0f), diel * m.sheen_trans.z * tt * ct * m.base_color_metallic.rgb * (1.0f - F) *
                       pt_ggx_d(h, ax_t, ay_t) * pt_ggx_g2(wo, wim, ax_t, ay_t) / max(4.0f * wo.z * wim.z, 1e-8f));
        }
        if (max(ax_t, ay_t) <= PT_DELTA_ALPHA || fabs(ior - 1.0f) <= 1e-5f) return float3(0.0f);
        float eo = (wo.z > 0.0f) ? 1.0f : ior;
        float ei = (wo.z > 0.0f) ? ior : 1.0f;
        float3 hr = eo * wo + ei * wi; float hl = length(hr);
        if (hl <= 1e-6f) return float3(0.0f);
        float3 h = hr / hl; if (h.z < 0.0f) h = -h;
        if (h.z <= 1e-6f) return float3(0.0f);
        float doh = dot(wo, h), dih = dot(wi, h);
        float den = eo * doh + ei * dih;
        if (doh * dih >= 0.0f || den * den <= 1e-12f) return float3(0.0f);
        float3 F = pt_eval_diel_fresnel(m, fabs(doh), eo, ei);
        float sc = (pt_ggx_d(h, ax_t, ay_t) * pt_ggx_g2(wo, wi, ax_t, ay_t) * fabs(doh) * fabs(dih) * eo * eo) /
                   max(fabs(wo.z) * fabs(wi.z) * den * den, 1e-12f);
        float mu_e = (wo.z > 0.0f) ? wo.z : wi.z;
        float te = pt_sheen_t1(m, mu_e) * pt_coat_t1(m, mu_e, cior);
        float3 ct = mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
        return max(float3(0.0f), diel * m.sheen_trans.z * te * ct * m.base_color_metallic.rgb * (1.0f - F) * sc);
    }

    float mo = wo.z, mi = wi.z;
    float3 hr = wo + wi; float hl = length(hr);
    float3 h = (hl > 1e-6f) ? (hr / hl) : float3(0.0f, 0.0f, 1.0f);
    bool has_h = (hl > 1e-6f && h.z > 0.0f);
    float ts = pt_sheen_t1(m, mo) * pt_sheen_t1(m, mi);
    float tc = pt_coat_t1(m, mo, cior) * pt_coat_t1(m, mi, cior);
    float3 res = float3(0.0f);
    if (m.sheen_col_weight.w > 1e-4f)
        res += m.sheen_col_weight.w * pt_charlie_sheen(wo, wi, m.sheen_trans.x) * m.sheen_col_weight.rgb;
    if (m.coat_tint_weight.w > 1e-4f && ac > PT_DELTA_ALPHA && has_h) {
        float doh = clamp(dot(wo, h), 0.0f, 1.0f);
        float Fc = pt_fresnel_dielectric(doh, 1.0f, cior);
        float cv = ts * m.coat_tint_weight.w * (Fc * pt_ggx_d(h, ac, ac) * pt_ggx_g2(wo, wi, ac, ac)) / max(4.0f * mo * mi, 1e-8f);
        if (ms_on) {
            float f0c = (cior - 1.0f) / (cior + 1.0f); f0c *= f0c;
            float eavg = pt_ggx_avg_albedo(m.coat_irid.x);
            cv += ts * m.coat_tint_weight.w * pt_fresnel_ms((20.0f * f0c + 1.0f) / 21.0f, eavg) * pt_ggx_ms_geo(mo, mi, m.coat_irid.x);
        }
        res += float3(cv);
    }
    float3 batt = ts * tc * mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
    if (m.base_color_metallic.w > 1e-4f && max(ax, ay) > PT_DELTA_ALPHA && has_h) {
        float doh = clamp(dot(wo, h), 0.0f, 1.0f);
        float geo = (pt_ggx_d(h, ax, ay) * pt_ggx_g2(wo, wi, ax, ay)) / max(4.0f * mo * mi, 1e-8f);
        float3 F = fresnel_f82(doh, m.base_color_metallic.rgb, m.f82_spec_level.rgb);
        float3 fms = float3(0.0f);
        if (ms_on) {
            float mg = pt_ggx_ms_geo(mo, mi, m.rough_aniso.x);
            float eavg = pt_ggx_avg_albedo(m.rough_aniso.x);
            float3 favg = clamp(((20.0f * m.base_color_metallic.rgb + 1.0f) / 21.0f) * mix(float3(1.0f), m.f82_spec_level.rgb, 0.15f), 0.0f, 1.0f);
            if (m.base_color_metallic.r >= 0.9999f && m.f82_spec_level.r >= 0.9999f) favg.r = 1.0f;
            if (m.base_color_metallic.g >= 0.9999f && m.f82_spec_level.g >= 0.9999f) favg.g = 1.0f;
            if (m.base_color_metallic.b >= 0.9999f && m.f82_spec_level.b >= 0.9999f) favg.b = 1.0f;
            fms = float3(pt_fresnel_ms(favg.r, eavg), pt_fresnel_ms(favg.g, eavg), pt_fresnel_ms(favg.b, eavg)) * mg;
        }
        res += batt * m.base_color_metallic.w * (F * geo + fms);
    }
    if (diel > 1e-4f) {
        float opq = 1.0f - m.sheen_trans.z;
        if (max(ax, ay) > PT_DELTA_ALPHA && has_h) {
            float doh = clamp(dot(wo, h), 0.0f, 1.0f);
            float geo = (pt_ggx_d(h, ax, ay) * pt_ggx_g2(wo, wi, ax, ay)) / max(4.0f * mo * mi, 1e-8f);
            float3 F = pt_eval_diel_fresnel(m, doh, 1.0f, ior);
            float3 fms = float3(0.0f);
            if (ms_on && opq > 1e-4f) {
                float mg = pt_ggx_ms_geo(mo, mi, m.rough_aniso.x);
                float eavg = pt_ggx_avg_albedo(m.rough_aniso.x);
                float f0s = (ior - 1.0f) / (ior + 1.0f); f0s = f0s * f0s * m.f82_spec_level.w;
                float3 f0d = f0s * m.spec_tint_ior.rgb;
                float3 favg = (20.0f * f0d + 1.0f) / 21.0f;
                fms = opq * float3(pt_fresnel_ms(favg.r, eavg), pt_fresnel_ms(favg.g, eavg), pt_fresnel_ms(favg.b, eavg)) * mg;
            }
            res += batt * diel * (F * geo + fms);
        }
        if (opq > 1e-4f) {
            float eo = pt_ggx_dir_albedo(mo, m.rough_aniso.x);
            float ei = pt_ggx_dir_albedo(mi, m.rough_aniso.x);
            float3 fo = pt_eval_diel_fresnel(m, mo, 1.0f, ior);
            float3 fi = pt_eval_diel_fresnel(m, mi, 1.0f, ior);
            float3 kdo = max(float3(0.0f), 1.0f - fo * eo);
            float3 kdi = max(float3(0.0f), 1.0f - fi * ei);
            float3 alb = mix(m.base_color_metallic.rgb, m.sss_col_weight.rgb, m.sss_col_weight.w);
            res += batt * diel * opq * kdo * kdi * alb * pt_oren_nayar(wo, wi, m.rough_aniso.y);
        }
    }
    return max(res, float3(0.0f));
}

static inline float pt_bsdf_pdf(MaterialGpu m, float ext_ior, float3 wo, float3 wi) {
    if (fabs(wo.z) <= 1e-6f || fabs(wi.z) <= 1e-6f || (m.flags_meta.y & 8u) != 0u) return 0.0f;
    bool thin = (m.flags_meta.y & 2u) != 0u;
    bool dbl = (m.flags_meta.y & 1u) != 0u;
    if ((thin || (dbl && m.sheen_trans.z <= 1e-4f)) && wo.z < 0.0f) { wo.z = -wo.z; wi.z = -wi.z; }
    PtLobeProbs lp = pt_lobe_probs(m, ext_ior, wo);
    float pdf = 0.0f;
    if (wo.z * wi.z > 0.0f) {
        float3 hr = (wo.z >= 0.0f ? 1.0f : -1.0f) * (wo + wi);
        float hl = length(hr);
        if (hl > 1e-6f) {
            float3 h = hr / hl;
            float doh = fabs(dot(wo, h));
            if (h.z > 0.0f && doh > 1e-6f) {
                if (lp.p_coat > 0.0f && lp.a_coat > PT_DELTA_ALPHA) pdf += lp.p_coat * pt_ggx_pdf_vndf(wo, h, lp.a_coat, lp.a_coat) / (4.0f * doh);
                if (lp.p_metal > 0.0f && max(lp.ax, lp.ay) > PT_DELTA_ALPHA) pdf += lp.p_metal * pt_ggx_pdf_vndf(wo, h, lp.ax, lp.ay) / (4.0f * doh);
                if (lp.p_spec > 0.0f && max(lp.ax, lp.ay) > PT_DELTA_ALPHA) pdf += lp.p_spec * pt_ggx_pdf_vndf(wo, h, lp.ax, lp.ay) / (4.0f * doh);
                if (lp.p_glass > 0.0f && max(lp.ax, lp.ay) > PT_DELTA_ALPHA) {
                    float fh = pt_fresnel_dielectric(doh, lp.eta_o, lp.eta_i);
                    pdf += lp.p_glass * fh * pt_ggx_pdf_vndf(wo, h, lp.ax, lp.ay) / (4.0f * doh);
                }
            }
        }
        if (lp.p_cos > 0.0f && wo.z > 0.0f && wi.z > 0.0f) pdf += lp.p_cos * (wi.z * PT_INV_PI);
        return max(pdf, 0.0f);
    }
    if (lp.thin_walled) {
        if (lp.p_trans > 0.0f && max(lp.ax_t, lp.ay_t) > PT_DELTA_ALPHA) {
            float3 wim = float3(wi.x, wi.y, -wi.z);
            float3 hr = wo + wim; float hl = length(hr);
            if (hl > 1e-6f) {
                float3 h = hr / hl; float doh = dot(wo, h);
                if (h.z > 0.0f && doh > 1e-6f) pdf += lp.p_trans * pt_ggx_pdf_vndf(wo, h, lp.ax_t, lp.ay_t) / (4.0f * doh);
            }
        }
        return max(pdf, 0.0f);
    }
    if ((lp.p_glass > 0.0f || lp.p_trans > 0.0f) && max(lp.ax_t, lp.ay_t) > PT_DELTA_ALPHA && fabs(lp.eta_o - lp.eta_i) > 1e-5f) {
        float3 hr = lp.eta_o * wo + lp.eta_i * wi; float hl = length(hr);
        if (hl > 1e-6f) {
            float3 h = hr / hl; if (h.z < 0.0f) h = -h;
            float doh = dot(wo, h), dih = dot(wi, h), den = lp.eta_o * doh + lp.eta_i * dih;
            if (h.z > 1e-6f && doh * dih < 0.0f && den * den > 1e-12f) {
                float jac = (lp.eta_i * lp.eta_i * fabs(dih)) / (den * den);
                if (lp.p_glass > 0.0f) {
                    float fh = pt_fresnel_dielectric(fabs(doh), lp.eta_o, lp.eta_i);
                    pdf += lp.p_glass * (1.0f - fh) * pt_ggx_pdf_vndf(wo, h, lp.ax, lp.ay) * jac;
                }
                if (lp.p_trans > 0.0f) pdf += lp.p_trans * pt_ggx_pdf_vndf(wo, h, lp.ax_t, lp.ay_t) * jac;
            }
        }
    }
    return max(pdf, 0.0f);
}

struct PtSample {
    float3 wi;
    float3 f;
    float pdf;
    uint flags;
    bool valid;
};

static inline PtSample pt_bsdf_sample(MaterialGpu m, float ext_ior, float3 wo, float u, float s1, float s2) {
    PtSample bs;
    bs.wi = float3(0.0f); bs.f = float3(0.0f); bs.pdf = 0.0f; bs.flags = 0u; bs.valid = false;
    if (fabs(wo.z) <= 1e-6f || (m.flags_meta.y & 8u) != 0u) return bs;
    bool thin = (m.flags_meta.y & 2u) != 0u;
    bool dbl = (m.flags_meta.y & 1u) != 0u;
    bool flipped = false;
    if ((thin || (dbl && m.sheen_trans.z <= 1e-4f)) && wo.z < 0.0f) { wo.z = -wo.z; flipped = true; }
    PtLobeProbs lp = pt_lobe_probs(m, ext_ior, wo);
    if (lp.p_coat + lp.p_metal + lp.p_glass + lp.p_spec + lp.p_trans + lp.p_cos <= 0.0f) return bs;
    float diel = 1.0f - m.base_color_metallic.w;
    float3 wi = float3(0.0f);

    if (u < lp.p_coat) {
        if (lp.a_coat <= PT_DELTA_ALPHA) {
            float fc = pt_fresnel_dielectric(wo.z, 1.0f, lp.coat_ior_rel);
            float ts = pt_sheen_t1(m, wo.z);
            wi = float3(-wo.x, -wo.y, flipped ? -wo.z : wo.z);
            bs.wi = wi; bs.f = float3(ts * ts * m.coat_tint_weight.w * fc / max(wo.z, 1e-6f));
            bs.pdf = lp.p_coat; bs.flags = 1u | 16u; bs.valid = true; return bs;
        }
        float3 h = pt_ggx_sample_vndf(wo, lp.a_coat, lp.a_coat, s1, s2);
        wi = 2.0f * dot(wo, h) * h - wo;
        if (wi.z <= 1e-6f) return bs;
        bs.flags = 1u | 8u;
    } else if ((u -= lp.p_coat) < lp.p_metal) {
        if (max(lp.ax, lp.ay) <= PT_DELTA_ALPHA) {
            float ts = pt_sheen_t1(m, wo.z), tc = pt_coat_t1(m, wo.z, lp.coat_ior_rel);
            float3 F = fresnel_f82(wo.z, m.base_color_metallic.rgb, m.f82_spec_level.rgb);
            float3 ct = mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
            bs.wi = float3(-wo.x, -wo.y, flipped ? -wo.z : wo.z);
            bs.f = (ts * ts) * (tc * tc) * ct * m.base_color_metallic.w * F / max(wo.z, 1e-6f);
            bs.pdf = lp.p_metal; bs.flags = 1u | 16u; bs.valid = true; return bs;
        }
        float3 h = pt_ggx_sample_vndf(wo, lp.ax, lp.ay, s1, s2);
        wi = 2.0f * dot(wo, h) * h - wo;
        if (wi.z <= 1e-6f) return bs;
        bs.flags = 1u | 8u;
    } else if ((u -= lp.p_metal) < lp.p_glass) {
        float us = u / max(lp.p_glass, 1e-8f);
        if (max(lp.ax, lp.ay) <= PT_DELTA_ALPHA) {
            float fh = pt_fresnel_dielectric(fabs(wo.z), lp.eta_o, lp.eta_i);
            float te = lp.exiting_solid ? 1.0f : (pt_sheen_t1(m, wo.z) * pt_coat_t1(m, wo.z, lp.coat_ior_rel));
            float3 F = pt_eval_diel_fresnel(m, fabs(wo.z), lp.eta_o, lp.eta_i);
            if (us < fh) {
                wi = float3(-wo.x, -wo.y, wo.z);
                float3 ct = lp.exiting_solid ? float3(1.0f) : mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
                bs.wi = wi; bs.f = diel * te * te * ct * F / max(fabs(wi.z), 1e-6f);
                bs.pdf = lp.p_glass * fh; bs.flags = 1u | 16u; bs.valid = true; return bs;
            }
            if (!pt_refract_local(wo, float3(0.0f, 0.0f, 1.0f), lp.eta_o, lp.eta_i, wi)) return bs;
            if (lp.exiting_solid) te = pt_sheen_t1(m, fabs(wi.z)) * pt_coat_t1(m, fabs(wi.z), lp.coat_ior_rel);
            float es = (lp.eta_o * lp.eta_o) / (lp.eta_i * lp.eta_i);
            float3 ct = mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
            bs.wi = wi; bs.f = diel * m.sheen_trans.z * te * ct * m.base_color_metallic.rgb * (1.0f - F) * es / max(fabs(wi.z), 1e-6f);
            bs.pdf = lp.p_glass * max(1.0f - fh, 1e-8f); bs.flags = 2u | 16u; bs.valid = true; return bs;
        }
        float3 h = pt_ggx_sample_vndf(wo, lp.ax, lp.ay, s1, s2);
        float fh = pt_fresnel_dielectric(fabs(dot(wo, h)), lp.eta_o, lp.eta_i);
        if (us < fh) {
            wi = 2.0f * dot(wo, h) * h - wo;
            if (wo.z * wi.z <= 0.0f || fabs(wi.z) <= 1e-6f) return bs;
            bs.flags = 1u | 8u;
        } else {
            if (!pt_refract_local(wo, h, lp.eta_o, lp.eta_i, wi)) return bs;
            if (wo.z * wi.z >= 0.0f || fabs(wi.z) <= 1e-6f) return bs;
            bs.flags = 2u | 8u;
        }
    } else if ((u -= lp.p_glass) < lp.p_spec) {
        if (max(lp.ax, lp.ay) <= PT_DELTA_ALPHA) {
            float ts = lp.exiting_solid ? 1.0f : pt_sheen_t1(m, wo.z);
            float tc = lp.exiting_solid ? 1.0f : pt_coat_t1(m, wo.z, lp.coat_ior_rel);
            float fac = lp.exiting_solid ? m.sheen_trans.z : 1.0f;
            float3 F = pt_eval_diel_fresnel(m, fabs(wo.z), lp.eta_o, lp.eta_i);
            float3 ct = lp.exiting_solid ? float3(1.0f) : mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
            wi = float3(-wo.x, -wo.y, flipped ? -wo.z : wo.z);
            bs.wi = wi; bs.f = diel * fac * (ts * ts) * (tc * tc) * ct * F / max(fabs(wi.z), 1e-6f);
            bs.pdf = lp.p_spec; bs.flags = 1u | 16u; bs.valid = true; return bs;
        }
        float3 h = pt_ggx_sample_vndf(wo, lp.ax, lp.ay, s1, s2);
        wi = 2.0f * dot(wo, h) * h - wo;
        if (wo.z * wi.z <= 0.0f || fabs(wi.z) <= 1e-6f) return bs;
        bs.flags = 1u | 8u;
    } else if ((u -= lp.p_spec) < lp.p_trans) {
        if (lp.thin_walled) {
            if (max(lp.ax_t, lp.ay_t) <= PT_DELTA_ALPHA) {
                float tt = pt_sheen_t1(m, wo.z) * pt_coat_t1(m, wo.z, lp.coat_ior_rel);
                float3 F = pt_eval_diel_fresnel(m, wo.z, 1.0f, lp.ior_rel);
                float3 ct = mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
                wi = float3(-wo.x, -wo.y, flipped ? wo.z : -wo.z);
                bs.wi = wi; bs.f = diel * m.sheen_trans.z * tt * tt * ct * m.base_color_metallic.rgb * (1.0f - F) / max(fabs(wi.z), 1e-6f);
                bs.pdf = lp.p_trans; bs.flags = 2u | 16u; bs.valid = true; return bs;
            }
            float3 h = pt_ggx_sample_vndf(wo, lp.ax_t, lp.ay_t, s1, s2);
            float3 wim = 2.0f * dot(wo, h) * h - wo;
            if (wim.z <= 1e-6f) return bs;
            wi = float3(wim.x, wim.y, -wim.z); bs.flags = 2u | 8u;
        } else if (max(lp.ax_t, lp.ay_t) <= PT_DELTA_ALPHA || fabs(lp.eta_o - lp.eta_i) <= 1e-5f) {
            if (!pt_refract_local(wo, float3(0.0f, 0.0f, 1.0f), lp.eta_o, lp.eta_i, wi)) return bs;
            float3 F = pt_eval_diel_fresnel(m, fabs(wo.z), lp.eta_o, lp.eta_i);
            float mu_e = (wo.z > 0.0f) ? wo.z : fabs(wi.z);
            float te = pt_sheen_t1(m, mu_e) * pt_coat_t1(m, mu_e, lp.coat_ior_rel);
            float es = (lp.eta_o * lp.eta_o) / (lp.eta_i * lp.eta_i);
            float3 ct = mix(float3(1.0f), m.coat_tint_weight.rgb, m.coat_tint_weight.w);
            bs.wi = wi; bs.f = diel * m.sheen_trans.z * te * ct * m.base_color_metallic.rgb * (1.0f - F) * es / max(fabs(wi.z), 1e-6f);
            bs.pdf = lp.p_trans; bs.flags = 2u | 16u; bs.valid = true; return bs;
        } else {
            float3 h = pt_ggx_sample_vndf(wo, lp.ax_t, lp.ay_t, s1, s2);
            if (!pt_refract_local(wo, h, lp.eta_o, lp.eta_i, wi)) return bs;
            if (wo.z * wi.z >= 0.0f || fabs(wi.z) <= 1e-6f) return bs;
            bs.flags = 2u | 8u;
        }
    } else {
        if (lp.p_cos <= 0.0f) return bs;
        float r = sqrt(clamp(s1, 0.0f, 1.0f));
        float phi = PT_TWO_PI * s2;
        wi = float3(r * cos(phi), r * sin(phi), sqrt(max(0.0f, 1.0f - r * r)));
        if (wi.z <= 1e-6f) return bs;
        bs.flags = 1u | 4u;
    }

    if (flipped) { wo.z = -wo.z; wi.z = -wi.z; }
    bs.wi = wi;
    bs.pdf = pt_bsdf_pdf(m, ext_ior, wo, wi);
    if (bs.pdf <= 1e-12f) return bs;
    bs.f = pt_bsdf_eval(m, ext_ior, wo, wi);
    bs.valid = true;
    return bs;
}

static inline float pt_hg_eval(float ct, float g_in) {
    float g = clamp(g_in, -0.99f, 0.99f);
    float d = max(1.0f + g * g - 2.0f * g * clamp(ct, -1.0f, 1.0f), 1e-6f);
    return PT_INV_4PI * (1.0f - g * g) / (d * sqrt(d));
}

static inline float3 pt_hg_sample(float3 dir_in, float g_in, float u1, float u2) {
    float g = clamp(g_in, -0.99f, 0.99f);
    float ct;
    if (fabs(g) < 1e-4f) ct = 1.0f - 2.0f * u1;
    else {
        float s = (1.0f - g * g) / max(1.0f - g + 2.0f * g * u1, 1e-6f);
        ct = clamp((1.0f + g * g - s * s) / (2.0f * g), -1.0f, 1.0f);
    }
    float st = sqrt(max(0.0f, 1.0f - ct * ct));
    float phi = PT_TWO_PI * u2;
    float3 T, B; build_onb(dir_in, 0.0f, T, B);
    return normalize(T * (st * cos(phi)) + B * (st * sin(phi)) + dir_in * ct);
}

struct PtHit {
    bool ok;
    float t;
    float3 pos;
    float3 n_geom;
    float3 n_tri;
    float3 albedo;
    float3 emissive;
    uint mat_idx;
};

static inline PtHit pt_trace_hw(
    instance_acceleration_structure tlas, device const TriMeta* meta, constant MetalRtParams& P,
    float3 ro, float3 rd, float tmin, float tmax)
{
    PtHit res;
    res.ok = false; res.t = tmax; res.pos = float3(0.0f); res.n_geom = float3(0.0f, 1.0f, 0.0f);
    res.n_tri = float3(0.0f, 1.0f, 0.0f); res.albedo = float3(0.0f); res.emissive = float3(0.0f); res.mat_idx = 0u;
    intersector<triangle_data, instancing> inter;
    inter.assume_geometry_type(geometry_type::triangle);
    inter.force_opacity(forced_opacity::opaque);
    ray r;
    r.origin = ro; r.direction = rd; r.min_distance = tmin; r.max_distance = tmax;
    auto h = inter.intersect(r, tlas, 0xFFu);
    if (h.type == intersection_type::none) return res;
    uint tri = min(h.primitive_id, P.counts.x - 1u);
    TriMeta tm = meta[tri];
    res.ok = true;
    res.t = h.distance;
    res.pos = ro + rd * h.distance;
    res.n_geom = smooth_hit_normal(tm, res.pos);
    res.n_tri = normalize(tm.normal_mat.xyz);
    res.albedo = tm.albedo_rough.rgb;
    res.emissive = tm.emissive_meta.rgb;
    res.mat_idx = uint(tm.normal_mat.w + 0.5f);
    return res;
}

static inline int pt_random_walk_mtl(
    instance_acceleration_structure tlas, device const TriMeta* meta, constant MetalRtParams& P,
    MaterialGpu mat, uint mat_idx, float ext_ior, float3 entry_pos, float3 entry_nrm, float3 entry_tri_n,
    float3 inc_rd, float3 sun_dir, uint ch, thread uint& rng,
    thread float3& exit_pos, thread float3& exit_nrm, thread float3& exit_dir,
    thread float& exit_pdf, thread bool& diff_exit, thread float& weight, thread float& in_vol_nee)
{
    float rad = (ch == 0u) ? mat.sss_rad_aniso.x : ((ch == 1u) ? mat.sss_rad_aniso.y : mat.sss_rad_aniso.z);
    float alb = clamp((ch == 0u) ? mat.sss_col_weight.x : ((ch == 1u) ? mat.sss_col_weight.y : mat.sss_col_weight.z), 0.0f, 1.0f);
    float sun_c = (ch == 0u) ? P.sun_color_aspect.x : ((ch == 1u) ? P.sun_color_aspect.y : P.sun_color_aspect.z);
    float sigma_t = 1.0f / max(rad, 0.0001f);
    float alpha = (alb >= 0.99999f) ? 1.0f
        : clamp((1.0f - exp(-5.09406f * alb + 2.61188f * alb * alb - 4.31805f * alb * alb * alb)) / 0.9988864f, 0.0f, 1.0f);
    float mat_ior = max(mat.spec_tint_ior.w, 1.0f);
    bool idx_match = fabs(mat_ior - ext_ior) <= 1e-3f;
    float3 inward = -entry_nrm;
    float3 inward_tri = (dot(entry_tri_n, entry_nrm) >= 0.0f) ? -entry_tri_n : entry_tri_n;
    float3 dir;
    if (idx_match) { dir = normalize(inc_rd); }
    else {
        float3 T, B; build_onb(inward, 0.0f, T, B);
        float u = pt_rng(rng), phi = PT_TWO_PI * pt_rng(rng);
        float r = sqrt(u);
        dir = normalize(T * (r * cos(phi)) + B * (r * sin(phi)) + inward * sqrt(max(0.0f, 1.0f - u)));
    }
    float3 pos = entry_pos + inward_tri * 0.0005f;
    float thr = 1.0f;
    in_vol_nee = 0.0f; diff_exit = false; exit_pdf = 0.0f; weight = 0.0f;
    exit_pos = pos; exit_nrm = entry_nrm; exit_dir = dir;

    for (uint step = 0u; step < 128u; ++step) {
        float dist = -log(1.0f - clamp(pt_rng(rng), 0.0f, 0.999999f)) / sigma_t;
        PtHit h = pt_trace_hw(tlas, meta, P, pos, dir, 0.0002f, dist);
        if (h.ok) {
            if (h.mat_idx != mat_idx) {
                exit_pos = pos + dir * max(0.0f, h.t - 0.0003f);
                exit_nrm = h.n_geom; exit_dir = dir; weight = thr;
                return 2;
            }
            if (dot(h.n_geom, dir) <= 0.0f) { pos = h.pos + dir * 0.0005f; continue; }
            float3 out_tri = (dot(h.n_tri, h.n_geom) >= 0.0f) ? h.n_tri : -h.n_tri;
            if (idx_match) {
                exit_pos = h.pos + out_tri * 0.0005f; exit_nrm = h.n_geom; exit_dir = dir; weight = thr;
                return 1;
            }
            float fr = pt_fresnel_dielectric(fabs(dot(dir, h.n_geom)), mat_ior, ext_ior);
            if (pt_rng(rng) < fr) {
                dir = normalize(reflect(dir, h.n_geom));
                pos = h.pos - out_tri * 0.0005f;
            } else {
                float3 T, B; build_onb(h.n_geom, 0.0f, T, B);
                float u1 = pt_rng(rng), u2 = pt_rng(rng);
                float r = sqrt(u1), phi = PT_TWO_PI * u2, cz = sqrt(max(1e-6f, 1.0f - u1));
                exit_dir = normalize(T * (r * cos(phi)) + B * (r * sin(phi)) + h.n_geom * cz);
                exit_pos = h.pos + out_tri * 0.0005f; exit_nrm = h.n_geom;
                exit_pdf = cz * PT_INV_PI; diff_exit = true; weight = thr;
                return 1;
            }
        } else {
            pos += dir * dist;
            thr *= alpha;
            if (thr <= 1e-6f) break;
            if (idx_match && sun_c > 1e-6f) {
                PtHit bh = pt_trace_hw(tlas, meta, P, pos, sun_dir, 0.0002f, 100.0f);
                if (bh.ok && bh.mat_idx == mat_idx && dot(bh.n_geom, sun_dir) > 0.0f) {
                    float3 bt = (dot(bh.n_tri, bh.n_geom) >= 0.0f) ? bh.n_tri : -bh.n_tri;
                    PtHit sh = pt_trace_hw(tlas, meta, P, bh.pos + bt * 0.0005f, sun_dir, 0.0003f, 200.0f);
                    if (!sh.ok) in_vol_nee += thr * exp(-sigma_t * bh.t) * pt_hg_eval(dot(dir, sun_dir), mat.sss_rad_aniso.w) * sun_c;
                }
            }
            float u1 = pt_rng(rng), u2 = pt_rng(rng);
            dir = pt_hg_sample(dir, mat.sss_rad_aniso.w, u1, u2);
        }
        if (step >= 6u) {
            float surv = clamp(thr, 0.05f, 0.95f);
            if (pt_rng(rng) >= surv) break;
            thr /= surv;
        }
    }
    return 0;
}

static inline void compute_demod_albedos(MaterialGpu m, thread float4& out_da, thread float4& out_sa) {
    float em_l = m.emissive_disp.r + m.emissive_disp.g + m.emissive_disp.b;
    float met = m.base_color_metallic.w;
    float sss_w = m.sss_col_weight.w;
    float sheen_w = m.sheen_col_weight.w;
    float3 da = mix(m.base_color_metallic.rgb, m.sss_col_weight.rgb, sss_w);
    float3 sa = mix(m.spec_tint_ior.rgb, m.base_color_metallic.rgb, met);
    if (sheen_w > 0.3f && met < 0.1f) sa = mix(sa, m.sheen_col_weight.rgb, 0.5f * sheen_w);
    out_da = float4((em_l > 0.01f) ? float3(1.0f) : clamp(da, 0.03f, 1.0f), 1.0f);
    out_sa = float4(clamp(sa, 0.03f, 1.0f), 1.0f);
}

static inline void pt_trace_pixel_mtl(
    instance_acceleration_structure tlas, device const TriMeta* meta, device const MaterialGpu* materials,
    constant MetalRtParams& P, uint x, uint y, float3 primary_rd,
    thread float3& sum_tot, thread float3& sum_d, thread float3& sum_s, thread float3& sum_t)
{
    uint soff = P.pt_meta.y;
    uint scnt = max(P.pt_meta.z, 1u);
    int max_b = int(clamp(float(P.mat_meta.y > 0u ? P.mat_meta.y : 6u), 1.0f, 64.0f));
    bool allow_rw = (P.pt_meta.w & 2u) != 0u;
    float3 L = P.sun_dir_fov.xyz / max(length(P.sun_dir_fov.xyz), 1e-8f);
    const float kHeroLam[3] = { 656.3f, 587.6f, 486.1f };

    sum_tot = float3(0.0f); sum_d = float3(0.0f); sum_s = float3(0.0f); sum_t = float3(0.0f);
    for (uint s = soff; s < soff + scnt; ++s) {
        uint rng = (x * 747796405u + y * 2891336453u + (P.dims.z * 4096u + s + 1u) * 277803737u) | 1u;
        float3 ro = P.cam_pos.xyz;
        float3 rd = primary_rd;
        float3 thr = float3(1.0f);
        float ior_stack[8]; ior_stack[0] = 1.0f;
        float4 atten_stack[8]; atten_stack[0] = float4(1.0f, 1.0f, 1.0f, 0.0f);
        int ior_sp = 0;
        float3 cur_atten_col = float3(1.0f);
        float cur_atten_dist = 0.0f;
        float prev_pdf = 0.0f;
        bool prev_delta = true;
        int first_lobe = 0;
        uint hero_ch = min(uint(pt_rng(rng) * 3.0f), 2u);
        bool spec_active = false;

        for (int bounce = 0; bounce < max_b; ++bounce) {
            PtHit h = pt_trace_hw(tlas, meta, P, ro, rd, 0.0002f, 200.0f);
            if (!h.ok) {
                float3 sky = eval_sky(P, rd);
                float mis = prev_delta ? 1.0f : pt_mis_power(prev_pdf, PT_INV_4PI);
                float3 c = sky * thr * mis;
                sum_tot += c;
                if (first_lobe == 0) sum_d += c; else if (first_lobe == 1) sum_s += c; else sum_t += c;
                break;
            }
            if (ior_sp > 0 && cur_atten_dist > 1e-4f) thr *= beer_lambert(cur_atten_col, cur_atten_dist, h.t);
            if (h.mat_idx == 0u || h.mat_idx > P.mat_meta.x) {
                float3 fn = dot(h.n_geom, rd) > 0.0f ? -h.n_geom : h.n_geom;
                float3 dd, ds;
                eval_direct_mtl(tlas, meta, materials, P, h.pos, fn, rd, 0u, h.albedo, h.emissive, 1.0f, true, dd, ds);
                float3 c = (dd + ds) * thr;
                sum_tot += c;
                if (first_lobe == 0) sum_d += c; else if (first_lobe == 1) sum_s += c; else sum_t += c;
                break;
            }

            MaterialGpu mat = materials[h.mat_idx - 1u];
            if (P.mat_meta.z != 0u && mat.emissive_disp.w > 0.001f && mat.sheen_trans.z > 0.05f) {
                mat.spec_tint_ior.w = cauchy_ior(mat.spec_tint_ior.w, mat.emissive_disp.w, kHeroLam[hero_ch]);
                if (!spec_active) {
                    spec_active = true;
                    thr *= float3(hero_ch == 0u ? 3.0f : 0.0f, hero_ch == 1u ? 3.0f : 0.0f, hero_ch == 2u ? 3.0f : 0.0f);
                }
            }
            float3 em = mat.emissive_disp.rgb * thr;
            sum_tot += em;
            if (first_lobe == 0) sum_d += em; else if (first_lobe == 1) sum_s += em; else sum_t += em;

            bool exiting = (dot(h.n_geom, rd) > 0.0f);
            float3 n_geom = h.n_geom;
            float3 n_face = exiting ? -n_geom : n_geom;
            float3 off_n = (dot(h.n_tri, n_face) >= 0.0f) ? h.n_tri : -h.n_tri;
            float3 T, B; build_onb(n_geom, mat.rough_aniso.w, T, B);
            float3 wo_w = -rd;
            float3 wo_l = float3(dot(wo_w, T), dot(wo_w, B), dot(wo_w, n_geom));
            float3 wi_sun_l = float3(dot(L, T), dot(L, B), dot(L, n_geom));

            float ext_ior = (exiting && ior_sp > 0) ? ior_stack[ior_sp - 1] : ior_stack[ior_sp];
            float sss_w = mat.sss_col_weight.w;
            float entry_f = pt_fresnel_dielectric(fabs(wo_l.z), ext_ior, max(mat.spec_tint_ior.w, 1.0f));
            float coat_t1 = (mat.coat_tint_weight.w > 1e-4f)
                ? (1.0f - mat.coat_tint_weight.w * pt_fresnel_dielectric(fabs(wo_l.z), ext_ior, max(mat.coat_irid.y, 1.0f))) : 1.0f;
            float sss_raw = (!exiting && allow_rw)
                ? sss_w * (1.0f - mat.base_color_metallic.w) * (1.0f - mat.sheen_trans.z) * (1.0f - entry_f) * coat_t1 : 0.0f;
            bool has_refl = (entry_f > 1e-4f || mat.coat_tint_weight.w > 1e-4f || mat.sheen_col_weight.w > 1e-4f ||
                             mat.base_color_metallic.w > 1e-4f || mat.sheen_trans.z > 1e-4f || sss_w < 0.999f);
            float p_sss = has_refl ? clamp(sss_raw, 0.0f, 0.90f) : clamp(sss_raw, 0.0f, 1.0f);
            MaterialGpu surf = mat;
            if (p_sss > 0.0f) { surf.sss_col_weight.w = 0.0f; surf.base_color_metallic.rgb *= (1.0f - sss_w); }

            float ndl = dot(n_face, L);
            if (!exiting && ndl > 0.001f) {
                PtHit sh = pt_trace_hw(tlas, meta, P, h.pos + off_n * 0.0005f, L, 0.0002f, 120.0f);
                if (!sh.ok) {
                    float3 fb = pt_bsdf_eval(surf, ext_ior, wo_l, wi_sun_l);
                    float3 c = thr * fb * P.sun_color_aspect.rgb * ndl;
                    sum_tot += c;
                    if (bounce == 0) {
                        if (mat.base_color_metallic.w > 0.5f || mat.coat_tint_weight.w > 0.2f) sum_s += c; else sum_d += c;
                    } else if (first_lobe == 0) sum_d += c; else if (first_lobe == 1) sum_s += c; else sum_t += c;
                }
            }

            float eu = pt_rng(rng), ev = pt_rng(rng);
            float ey = 1.0f - 2.0f * eu, er = sqrt(max(0.0f, 1.0f - ey * ey)), ephi = PT_TWO_PI * ev;
            float3 edir = float3(er * cos(ephi), ey, er * sin(ephi));
            float3 eloc = float3(dot(edir, T), dot(edir, B), dot(edir, n_geom));
            float3 e_off = (dot(edir, h.n_tri) >= 0.0f) ? h.n_tri : -h.n_tri;
            PtHit eh = pt_trace_hw(tlas, meta, P, h.pos + e_off * 0.001f, edir, 0.0005f, 200.0f);
            if (!eh.ok) {
                float3 f = pt_bsdf_eval(surf, ext_ior, wo_l, eloc);
                float pdf = pt_bsdf_pdf(surf, ext_ior, wo_l, eloc) * (1.0f - p_sss);
                float mis = pt_mis_power(PT_INV_4PI, pdf);
                float3 c = thr * f * fabs(eloc.z) * eval_sky(P, edir) * mis / PT_INV_4PI;
                sum_tot += c;
                if (first_lobe == 0) sum_d += c; else if (first_lobe == 1) sum_s += c; else sum_t += c;
            }

            if (p_sss > 0.0f && pt_rng(rng) < p_sss) {
                if (bounce == 0) first_lobe = 0;
                if ((mat.flags_meta.y & 2u) != 0u) break;
                if (!spec_active) {
                    spec_active = true;
                    thr *= float3(hero_ch == 0u ? 3.0f : 0.0f, hero_ch == 1u ? 3.0f : 0.0f, hero_ch == 2u ? 3.0f : 0.0f);
                }
                float ct_c = 1.0f - mat.coat_tint_weight.w + mat.coat_tint_weight.w *
                    ((hero_ch == 0u) ? mat.coat_tint_weight.r : ((hero_ch == 1u) ? mat.coat_tint_weight.g : mat.coat_tint_weight.b));
                float entry_w = (sss_raw / max(p_sss, 1e-6f)) * ct_c;
                float3 epos, enrm, edir_w; float epdf, ww, ivn; bool de;
                int ws = pt_random_walk_mtl(tlas, meta, P, mat, h.mat_idx, ext_ior, h.pos, n_face, h.n_tri, rd, L, hero_ch, rng,
                                            epos, enrm, edir_w, epdf, de, ww, ivn);
                if (ivn > 0.0f) {
                    float3 cv = float3(hero_ch == 0u ? thr.r * entry_w * ivn : 0.0f,
                                       hero_ch == 1u ? thr.g * entry_w * ivn : 0.0f,
                                       hero_ch == 2u ? thr.b * entry_w * ivn : 0.0f);
                    sum_tot += cv;
                    if (first_lobe == 0) sum_d += cv; else if (first_lobe == 1) sum_s += cv; else sum_t += cv;
                }
                if (ws == 0) break;
                thr *= ww * entry_w;
                if (ws == 1 && de) {
                    float ndl_e = dot(enrm, L);
                    if (ndl_e > 0.001f) {
                        PtHit sh = pt_trace_hw(tlas, meta, P, epos, L, 0.0002f, 200.0f);
                        if (!sh.ok) {
                            float3 cs = thr * (ndl_e * PT_INV_PI) * P.sun_color_aspect.rgb;
                            sum_tot += cs;
                            if (first_lobe == 0) sum_d += cs; else if (first_lobe == 1) sum_s += cs; else sum_t += cs;
                        }
                    }
                    float eu2 = pt_rng(rng), ev2 = pt_rng(rng);
                    float ey2 = 1.0f - 2.0f * eu2, er2 = sqrt(max(0.0f, 1.0f - ey2 * ey2)), ep2 = PT_TWO_PI * ev2;
                    float3 ed2 = float3(er2 * cos(ep2), ey2, er2 * sin(ep2));
                    float end2 = dot(enrm, ed2);
                    if (end2 > 0.0f) {
                        PtHit eh2 = pt_trace_hw(tlas, meta, P, epos, ed2, 0.0002f, 200.0f);
                        if (!eh2.ok) {
                            float mis2 = pt_mis_power(PT_INV_4PI, end2 * PT_INV_PI);
                            float3 ce = thr * (end2 * PT_INV_PI) * eval_sky(P, ed2) * mis2 / PT_INV_4PI;
                            sum_tot += ce;
                            if (first_lobe == 0) sum_d += ce; else if (first_lobe == 1) sum_s += ce; else sum_t += ce;
                        }
                    }
                    prev_pdf = epdf; prev_delta = false;
                } else {
                    prev_pdf = 0.0f; prev_delta = true;
                }
                ro = epos; rd = edir_w;
                continue;
            }
            if (p_sss >= 0.999999f) break;

            float ul = pt_rng(rng), u1 = pt_rng(rng), u2 = pt_rng(rng);
            PtSample bs = pt_bsdf_sample(surf, ext_ior, wo_l, ul, u1, u2);
            if (!bs.valid || bs.pdf <= 1e-6f) break;
            if (bounce == 0) {
                if ((bs.flags & 2u) != 0u) first_lobe = 2;
                else if ((bs.flags & (8u | 16u)) != 0u) first_lobe = 1;
                else first_lobe = 0;
            }
            float3 wi_w = normalize(T * bs.wi.x + B * bs.wi.y + n_geom * bs.wi.z);
            thr *= bs.f * fabs(bs.wi.z) / (bs.pdf * (1.0f - p_sss));
            prev_pdf = bs.pdf * (1.0f - p_sss);
            prev_delta = (bs.flags & 16u) != 0u;
            if ((bs.flags & 2u) != 0u) {
                bool thin = (mat.flags_meta.y & 2u) != 0u;
                if (!thin && !exiting) {
                    if (ior_sp == 7) break;
                    ior_stack[++ior_sp] = max(mat.spec_tint_ior.w, 1.0f);
                    cur_atten_col = mat.atten_col_dist.rgb; cur_atten_dist = mat.atten_col_dist.w;
                    atten_stack[ior_sp] = mat.atten_col_dist;
                } else if (!thin) {
                    if (ior_sp > 0) ior_sp--;
                    cur_atten_col = atten_stack[ior_sp].rgb; cur_atten_dist = atten_stack[ior_sp].w;
                }
                ro = h.pos - off_n * 0.0005f;
            } else {
                ro = h.pos + off_n * 0.0005f;
            }
            rd = wi_w;

            if (bounce >= 2) {
                float ps = clamp(max(thr.r, max(thr.g, thr.b)), 0.05f, 0.95f);
                if (pt_rng(rng) > ps) break;
                thr /= ps;
            }
        }
    }
}

/* Tier 3A: Hardware-Accelerated Metal 3 Inline Ray Tracing (Apple M3 / M4+) */
kernel void sage_rt_metal_hw_trace(
    uint2 gid                                             [[thread_position_in_grid]],
    instance_acceleration_structure tlas                  [[buffer(0)]],
    device const TriMeta* meta                            [[buffer(1)]],
    device const float* sdf_grid                          [[buffer(2)]],
    constant MetalRtParams& P                             [[buffer(3)]],
    device float4* out_radiance                           [[buffer(4)]],
    device float4* out_normal_rough                       [[buffer(5)]],
    device float4* out_albedo_depth                       [[buffer(6)]],
    device float4* out_motion_miss                        [[buffer(7)]],
    device const MaterialGpu* materials                   [[buffer(8)]],
    device float4* out_diffuse [[buffer(9)]],
    device float4* out_specular [[buffer(10)]],
    device float4* out_transmission [[buffer(11)]],
    device float4* out_diff_albedo [[buffer(12)]],
    device float4* out_spec_albedo [[buffer(13)]]
) {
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

    ray r;
    r.origin = P.cam_pos.xyz;
    r.direction = rd;
    r.min_distance = 0.002f;
    r.max_distance = 500.0f;

    auto hit = inter.intersect(r, tlas, 0xFFu);
    if (hit.type == intersection_type::none) {
        out_radiance[idx] = float4(eval_sky(P, rd), 1.0f);
        out_diffuse[idx] = out_radiance[idx];
        out_specular[idx] = out_transmission[idx] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        out_diff_albedo[idx] = float4(1.0f);
        out_spec_albedo[idx] = float4(1.0f);
        out_normal_rough[idx] = float4(0.0f, 1.0f, 0.0f, 1.0f);
        out_albedo_depth[idx] = float4(0.0f, 0.0f, 0.0f, 0.0f);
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

    /* Coarse SAGESDF1 ambient occlusion matching Tier 0/1 */
    float sdf_ao = 1.0f;
    if ((P.dims.w & 2u) != 0u && P.counts.z != 0u) {
        float acc = 0.0f;
        for (int s = 1; s <= 3; ++s) {
            float sd_step = 0.25f * float(s);
            acc += clamp(sample_sdf(P, sdf_grid, pos + nrm * sd_step) / sd_step, 0.0f, 1.0f);
        }
        sdf_ao = 0.35f + 0.65f * (acc / 3.0f);
    }

    /* M18 Full-Spectrum Material Table Path */
    if (mat_idx > 0u && mat_idx <= P.mat_meta.x) {
        MaterialGpu mg = materials[mat_idx - 1u];
        float4 da, sa;
        compute_demod_albedos(mg, da, sa);
        out_diff_albedo[idx] = da;
        out_spec_albedo[idx] = sa;
        uint lobe_id = classify_lobe(mg);

        if ((P.pt_meta.w & 1u) != 0u) {
            float3 st, sd, ss, str;
            pt_trace_pixel_mtl(tlas, meta, materials, P, gid.x, gid.y, rd, st, sd, ss, str);
            float3 prev_t = (P.pt_meta.y > 0u) ? out_radiance[idx].rgb : float3(0.0f);
            float3 prev_d = (P.pt_meta.y > 0u) ? out_diffuse[idx].rgb : float3(0.0f);
            float3 prev_s = (P.pt_meta.y > 0u) ? out_specular[idx].rgb : float3(0.0f);
            float3 prev_r = (P.pt_meta.y > 0u) ? out_transmission[idx].rgb : float3(0.0f);
            float scale = ((P.pt_meta.w & 4u) != 0u) ? (1.0f / float(max(P.pt_meta.x, 1u))) : 1.0f;
            out_radiance[idx] = float4((prev_t + st) * scale, 1.0f);
            out_diffuse[idx] = float4((prev_d + sd) * scale, 1.0f);
            out_specular[idx] = float4((prev_s + ss) * scale, 1.0f);
            out_transmission[idx] = float4((prev_r + str) * scale, 1.0f);
            out_motion_miss[idx] = float4(mv, 1.0f, float(lobe_id));
            return;
        }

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
        ray rr;
        rr.origin = pos + nrm * 0.015f;
        rr.direction = rdir;
        rr.min_distance = 0.008f;
        rr.max_distance = 160.0f;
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
            if (P.mat_meta.z != 0u && P.mat_meta.w != 0u) {
                float cr = trace_refract_mtl(tlas, meta, materials, P, pos, rd, nrm, cauchy_ior(ior, disp, 656.3f), mg.atten_col_dist.rgb, mg.atten_col_dist.w, (mg.flags_meta.y & 2u) != 0u, 656.3f, max_steps).r;
                float cg = trace_refract_mtl(tlas, meta, materials, P, pos, rd, nrm, cauchy_ior(ior, disp, 587.6f), mg.atten_col_dist.rgb, mg.atten_col_dist.w, (mg.flags_meta.y & 2u) != 0u, 587.6f, max_steps).g;
                float cb = trace_refract_mtl(tlas, meta, materials, P, pos, rd, nrm, cauchy_ior(ior, disp, 486.1f), mg.atten_col_dist.rgb, mg.atten_col_dist.w, (mg.flags_meta.y & 2u) != 0u, 486.1f, max_steps).b;
                refr_c = float3(cr, cg, cb);
            } else {
                refr_c = trace_refract_mtl(tlas, meta, materials, P, pos, rd, nrm, ior, mg.atten_col_dist.rgb, mg.atten_col_dist.w, (mg.flags_meta.y & 2u) != 0u, 0.0f, max_steps);
            }
            trans_rgb = refr_c * mg.base_color_metallic.rgb * trans * (1.0f - metallic) * (1.0f - F_d_v) * coat_att;
        }

        out_radiance[idx] = float4(dd + ds + trans_rgb, 1.0f);
        out_diffuse[idx] = float4(dd, 1.0f);
        out_specular[idx] = float4(ds, 1.0f);
        out_transmission[idx] = float4(trans_rgb, 1.0f);
        out_motion_miss[idx] = float4(mv, 1.0f, float(lobe_id));
        return;
    }

    /* Legacy M13 inline material path */
    float ndl = max(0.0f, dot(nrm, P.sun_dir_fov.xyz));
    float vis = 1.0f;
    if (ndl > 0.001f) {
        intersector<triangle_data, instancing> shadow_inter;
        shadow_inter.assume_geometry_type(geometry_type::triangle);
        shadow_inter.force_opacity(forced_opacity::opaque);
        shadow_inter.accept_any_intersection(true);
        ray sr;
        sr.origin = pos + nrm * 0.015f;
        sr.direction = P.sun_dir_fov.xyz;
        sr.min_distance = 0.005f;
        sr.max_distance = 250.0f;
        if (shadow_inter.intersect(sr, tlas, 0xFFu).type != intersection_type::none) vis = 0.0f;
    }
    float3 direct = m.emissive_meta.rgb +
                    m.albedo_rough.rgb * (P.sun_color_aspect.rgb * (ndl * vis) +
                                          P.sky_horizon.rgb * (0.18f * sdf_ao));
    float3 refl_d = reflect(rd, nrm);
    ray rr;
    rr.origin = pos + nrm * 0.015f;
    rr.direction = refl_d;
    rr.min_distance = 0.005f;
    rr.max_distance = 180.0f;
    auto rhit = inter.intersect(rr, tlas, 0xFFu);
    float3 refl_rad = eval_sky(P, refl_d);
    if (rhit.type != intersection_type::none) {
        TriMeta rm = meta[min(rhit.primitive_id, P.counts.x - 1u)];
        float3 rn = smooth_hit_normal(rm, rr.origin + refl_d * rhit.distance);
        if (dot(rn, refl_d) > 0.0f) rn = -rn;
        float rndl = max(0.0f, dot(rn, P.sun_dir_fov.xyz));
        refl_rad = rm.emissive_meta.rgb + rm.albedo_rough.rgb * (P.sun_color_aspect.rgb * rndl + P.sky_horizon.rgb * 0.20f);
    }
    float fres = clamp(mix(0.04f, 0.92f, m.emissive_meta.w) +
                       (1.0f - max(0.0f, dot(nrm, -rd))) * 0.35f * (1.0f - m.albedo_rough.w),
                       0.0f, 0.95f);
    float3 rad = mix(direct, direct * (1.0f - fres) + refl_rad * fres, clamp(1.0f - m.albedo_rough.w * 0.75f, 0.05f, 1.0f));
    out_radiance[idx] = float4(rad, 1.0f);
    out_diffuse[idx] = float4(rad, 1.0f);
    out_specular[idx] = out_transmission[idx] = float4(0.0f, 0.0f, 0.0f, 1.0f);
    out_diff_albedo[idx] = float4(clamp(m.albedo_rough.rgb, 0.03f, 1.0f), 1.0f);
    out_spec_albedo[idx] = float4(1.0f);
    out_motion_miss[idx] = float4(mv, 1.0f, (m.albedo_rough.w < 0.25f) ? 2.0f : 1.0f);
}
