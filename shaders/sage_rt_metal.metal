/*
 * SAGE M13 Native Apple Silicon Metal 3 Hardware Ray Tracing Shaders.
 *
 * Uses Metal 3 native `instance_acceleration_structure` (TLAS -> BLAS) and
 * inline `metal::raytracing::intersector<triangle_data, instancing>` on M3/M4+
 * hardware ray-tracing accelerators, plus a Metal Compute BVH/SDF fallback for
 * M1/M2 GPUs. Packed offline into SAGEPAK2 (zero runtime shader transpilation).
 */
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

struct TriMeta {
    float4 normal_prim;    /* xyz = normal, w = primitive_index */
    float4 albedo_rough;   /* rgb = albedo, w = roughness */
    float4 emissive_meta;  /* rgb = emissive, w = metallic */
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
};

static inline float3 eval_sky(constant MetalRtParams& P, float3 d) {
    float t = clamp(d.y * 0.5f + 0.5f, 0.0f, 1.0f);
    float3 col = mix(P.sky_horizon.rgb, P.sky_zenith.rgb, t);
    float sd = max(0.0f, dot(d, P.sun_dir_fov.xyz));
    return col + P.sun_color_aspect.rgb * (pow(sd, 64.0f) * 2.5f);
}

static inline float sample_sdf(constant MetalRtParams& P, device const float* sdf_grid, float3 pos) {
    if (P.counts.z == 0u) return 4.0f;
    float3 mn = P.sdf_min_dimx.xyz;
    float3 mx = P.sdf_max_dimy.xyz;
    float3 ext = max(mx - mn, float3(1e-4f));
    float3 uvw = clamp((pos - mn) / ext, float3(0.0f), float3(0.999f));
    uint dx = uint(P.sdf_min_dimx.w);
    uint dy = uint(P.sdf_max_dimy.w);
    uint dz = P.counts.y;
    uint ix = min(uint(uvw.x * float(dx)), dx - 1u);
    uint iy = min(uint(uvw.y * float(dy)), dy - 1u);
    uint iz = min(uint(uvw.z * float(dz)), dz - 1u);
    return sdf_grid[(iz * dy + iy) * dx + ix];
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
    device float4* out_motion_miss                        [[buffer(7)]]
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
        out_normal_rough[idx] = float4(0.0f, 1.0f, 0.0f, 1.0f);
        out_albedo_depth[idx] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        out_motion_miss[idx] = float4(0.0f);
        return;
    }

    uint tri = min(hit.primitive_id, P.counts.x - 1u);
    TriMeta m = meta[tri];
    float t = hit.distance;
    float3 pos = r.origin + rd * t;
    float3 nrm = normalize(m.normal_prim.xyz);
    if (dot(nrm, rd) > 0.0f) nrm = -nrm;

    /* Shadow ray with accept_any_intersection for max RTU throughput */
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
        auto sh = shadow_inter.intersect(sr, tlas, 0xFFu);
        if (sh.type != intersection_type::none) vis = 0.0f;
    }

    /* Coarse SAGESDF1 ambient occlusion / off-screen GI bounce */
    float ao = 1.0f;
    if ((P.dims.w & 2u) != 0u && P.counts.z != 0u) {
        float d1 = sample_sdf(P, sdf_grid, pos + nrm * 0.45f);
        float d2 = sample_sdf(P, sdf_grid, pos + nrm * 1.15f);
        ao = clamp(0.35f + 0.65f * clamp((d1 * 1.4f + d2 * 0.6f) * 0.65f, 0.0f, 1.0f), 0.25f, 1.0f);
    }

    float3 direct = m.emissive_meta.rgb +
                    m.albedo_rough.rgb * (P.sun_color_aspect.rgb * (ndl * vis) +
                                          P.sky_horizon.rgb * (0.18f * ao));

    /* Specular hardware reflection ray */
    float3 refl_d = reflect(rd, nrm);
    ray rr;
    rr.origin = pos + nrm * 0.015f;
    rr.direction = refl_d;
    rr.min_distance = 0.005f;
    rr.max_distance = 180.0f;
    auto rhit = inter.intersect(rr, tlas, 0xFFu);
    float3 refl_rad = eval_sky(P, refl_d);
    if (rhit.type != intersection_type::none) {
        uint rtri = min(rhit.primitive_id, P.counts.x - 1u);
        TriMeta rm = meta[rtri];
        float3 rn = normalize(rm.normal_prim.xyz);
        if (dot(rn, refl_d) > 0.0f) rn = -rn;
        float rndl = max(0.0f, dot(rn, P.sun_dir_fov.xyz));
        refl_rad = rm.emissive_meta.rgb + rm.albedo_rough.rgb * (P.sun_color_aspect.rgb * rndl + P.sky_horizon.rgb * 0.20f);
    }

    float fres = clamp(mix(0.04f, 0.92f, m.emissive_meta.w) +
                       (1.0f - max(0.0f, dot(nrm, -rd))) * 0.35f * (1.0f - m.albedo_rough.w),
                       0.0f, 0.95f);
    float spec_w = clamp(1.0f - m.albedo_rough.w * 0.75f, 0.05f, 1.0f);
    float3 rad = mix(direct, direct * (1.0f - fres) + refl_rad * fres, spec_w);

    float4 prev_clip = P.prev_vp * float4(pos, 1.0f);
    float2 mv = float2(0.0f);
    if (fabs(prev_clip.w) > 1e-5f) {
        float2 prev_ndc = prev_clip.xy / prev_clip.w;
        mv = float2(u, v) - prev_ndc;
    }

    out_radiance[idx] = float4(rad, 1.0f);
    out_normal_rough[idx] = float4(nrm, m.albedo_rough.w);
    out_albedo_depth[idx] = float4(m.albedo_rough.rgb, t);
    out_motion_miss[idx] = float4(mv, 1.0f, 0.0f);
}
