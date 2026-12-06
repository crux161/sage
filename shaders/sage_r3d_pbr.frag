#version 450
layout(early_fragment_tests) in;
struct PointLight {
    vec4 pos_radius;
    vec4 color_int;
};

layout(set = 0, binding = 0) uniform SageUbo0 {
    mat4 view_proj;
    mat4 light_vp;
    vec4 camera_pos;
    vec4 sun_dir_bias;
    vec4 sun_color_int;
    vec4 sky_zenith;
    vec4 sky_horizon;
    vec4 ground_color;
    PointLight lights[16];
    vec4 fog_color_density;   /* rgb = fog_color, w = fog_density */
    vec4 cloud_shadow_params; /* xy = wind_offset, z = coverage, w = shadow_strength */
    vec4 lightning_pos_flash; /* xyz = strike_pos, w = flash [0..1] */
    vec4 lightning_col_storm; /* rgb = bolt_color, w = wetness */
    mat4 light_vp_near;       /* Crisp near-camera shadow cascade */
    vec4 env_params;          /* x = env_intensity, y = time_s, z = near_shadow_texel, w = env_max_mip */
} frame;

layout(set = 0, binding = 2) uniform sampler2D u_tex2; /* Far shadow map */
layout(set = 0, binding = 3) uniform sampler2D u_tex3; /* BaseColor + Alpha */
layout(set = 0, binding = 4) uniform sampler2D u_tex4; /* ORM (AO, Roughness, Metalness) */
layout(set = 0, binding = 5) uniform sampler2D u_tex5; /* DirectX Tangent Normal map */
layout(set = 0, binding = 6) uniform sampler2D u_tex6; /* Equirectangular HDR IBL */
layout(set = 0, binding = 7) uniform sampler2D u_tex7; /* Near shadow cascade */

layout(location = 0) in vec3 v_world_pos;
layout(location = 1) in vec3 v_world_normal;
layout(location = 2) in vec4 v_albedo_rough;
layout(location = 3) in vec4 v_metal_emis_ao;
layout(location = 4) in vec4 v_shadow_coord;
layout(location = 5) in vec2 v_uv;

layout(location = 0) out vec4 out_hdr;

const float PI = 3.14159265359;

float dist_ggx(vec3 N, vec3 H, float rough) {
    float a = rough * rough;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float denom = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
    return a2 / max(PI * denom * denom, 1e-5);
}

float geom_smith(float NdotV, float NdotL, float rough) {
    float r = rough + 1.0;
    float k = (r * r) * 0.125;
    float gv = NdotV / (NdotV * (1.0 - k) + k);
    float gl = NdotL / (NdotL * (1.0 - k) + k);
    return gv * gl;
}

vec3 fresnel_schlick(float cos_theta, vec3 F0) {
    float m = clamp(1.0 - cos_theta, 0.0, 1.0);
    float m2 = m * m;
    return F0 + (1.0 - F0) * (m2 * m2 * m);
}

vec3 fresnel_schlick_rough(float cos_theta, vec3 F0, float rough) {
    float m = clamp(1.0 - cos_theta, 0.0, 1.0);
    float m2 = m * m;
    return F0 + (max(vec3(1.0 - rough), F0) - F0) * (m2 * m2 * m);
}

vec3 eval_pbr(vec3 N, vec3 V, vec3 L, vec3 albedo, float metallic, float rough, vec3 radiance) {
    float NdotL = max(dot(N, L), 0.0);
    if (NdotL <= 0.0) return vec3(0.0);
    float NdotV = max(dot(N, V), 1e-4);
    vec3 H = normalize(V + L);
    vec3 F0 = mix(vec3(0.04), albedo, metallic);
    float D = dist_ggx(N, H, rough);
    float G = geom_smith(NdotV, NdotL, rough);
    vec3 F = fresnel_schlick(max(dot(H, V), 0.0), F0);
    vec3 spec = (D * G * F) / max(4.0 * NdotV * NdotL, 1e-4);
    vec3 kd = (vec3(1.0) - F) * (1.0 - metallic);
    return (kd * albedo / PI + spec) * radiance * NdotL;
}

float sample_shadow_map_pcf(sampler2D smap, vec4 sc, float ndotl, float texel, float bias_scale) {
    vec3 proj = sc.xyz / max(sc.w, 1e-5);
    vec2 uv = proj.xy * 0.5 + 0.5;
    float z = (frame.ground_color.w > 0.5) ? (proj.z * 0.5 + 0.5) : proj.z;
    if (uv.x < 0.002 || uv.x > 0.998 || uv.y < 0.002 || uv.y > 0.998 || z < 0.0 || z > 1.0) {
        return -1.0;
    }
    float bias = frame.sun_dir_bias.w * bias_scale * mix(2.1, 0.65, ndotl);
    float lit = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            float d = texture(smap, uv + vec2(float(x), float(y)) * texel).r;
            lit += (z - bias <= d) ? 1.0 : 0.0;
        }
    }
    return lit / 9.0;
}

float sample_shadow_csm(vec3 world_pos, vec3 geom_N, vec4 sc_far, float ndotl) {
    if (frame.camera_pos.w < 0.5) return 1.0;
    /* Try crisp near-camera shadow cascade first */
    vec4 sc_near = frame.light_vp_near * vec4(world_pos + geom_N * 0.015, 1.0);
    vec3 p_near = sc_near.xyz / max(sc_near.w, 1e-5);
    vec2 uv_near = p_near.xy * 0.5 + 0.5;
    float edge_near = max(abs(uv_near.x - 0.5), abs(uv_near.y - 0.5));
    float s_near = -1.0;
    if (edge_near < 0.48 && frame.env_params.z > 0.0) {
        s_near = sample_shadow_map_pcf(u_tex7, sc_near, ndotl, frame.env_params.z, 0.72);
    }
    if (s_near >= 0.0 && edge_near < 0.40) {
        return s_near;
    }
    float s_far = sample_shadow_map_pcf(u_tex2, sc_far, ndotl, frame.sky_horizon.w, 1.0);
    if (s_far < 0.0) s_far = 1.0;
    if (s_near >= 0.0) {
        float blend = smoothstep(0.40, 0.48, edge_near);
        return mix(s_near, s_far, blend);
    }
    return s_far;
}

float hash21(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

float vnoise2(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash21(i), hash21(i + vec2(1.0, 0.0)), u.x),
               mix(hash21(i + vec2(0.0, 1.0)), hash21(i + vec2(1.0, 1.0)), u.x), u.y);
}

float sample_cloud_ground_shadow(vec3 world_pos, vec3 Lsun) {
    float str = frame.cloud_shadow_params.w;
    float cov = frame.cloud_shadow_params.z;
    if (str <= 0.001 || cov <= 0.05 || Lsun.y <= 0.05) return 1.0;
    vec2 proj_xz = world_pos.xz + Lsun.xz * (1400.0 / max(Lsun.y, 0.25)) + frame.cloud_shadow_params.xy;
    vec2 p = proj_xz * 0.022;
    float n = 0.65 * vnoise2(p) + 0.35 * vnoise2(p * 2.13 + vec2(7.1, 3.7));
    float occ = smoothstep(1.0 - cov * 1.15, 1.0 - cov * 0.25, n);
    return 1.0 - occ * str * 0.65;
}

vec3 perturb_normal_dx(vec3 N, vec3 world_pos, vec2 uv, vec3 map_rgb) {
    vec3 tn = map_rgb * 2.0 - 1.0;
    if (dot(tn.xy, tn.xy) < 0.0004) return N;
    /* DirectX BC5 normal maps have +Y pointing down; flip Y for OpenGL/Vulkan top-down UVs */
    tn.y = -tn.y;
    vec3 dp1 = dFdx(world_pos);
    vec3 dp2 = dFdy(world_pos);
    vec2 duv1 = dFdx(uv);
    vec2 duv2 = dFdy(uv);
    vec3 dp2perp = cross(dp2, N);
    vec3 dp1perp = cross(N, dp1);
    vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
    vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
    float invmax = inversesqrt(max(dot(T, T), dot(B, B)) + 1e-8);
    mat3 tbn = mat3(T * invmax, B * invmax, N);
    return normalize(tbn * normalize(tn));
}

/* Concentric animated raindrop ripples in cobblestone puddles */
vec2 rain_ripples_xz(vec2 p, float t) {
    vec2 grad = vec2(0.0);
    for (int k = 0; k < 2; ++k) {
        vec2 sc = p * (k == 0 ? 1.85 : 3.25) + vec2(float(k) * 17.3, float(k) * 9.1);
        vec2 cell = floor(sc);
        vec2 f = fract(sc) - 0.5;
        float h1 = hash21(cell);
        float h2 = hash21(cell + vec2(31.7, 11.3));
        vec2 center = (vec2(h1, h2) - 0.5) * 0.55;
        float phase = fract(t * (1.15 + 0.45 * h1) + h2);
        vec2 d = f - center;
        float dist = length(d);
        float ring = sin((dist - phase * 0.48) * 38.0) * exp(-dist * 7.5) * (1.0 - phase) * smoothstep(0.0, 0.08, phase);
        grad += (d / max(dist, 0.02)) * (ring * 0.16);
    }
    return grad;
}

vec2 dir_to_equirect_uv(vec3 d) {
    float u = atan(d.z, d.x) / (2.0 * PI) + 0.5;
    float v = acos(clamp(d.y, -1.0, 1.0)) / PI;
    return vec2(u, v);
}

void main() {
    vec4 base_s = texture(u_tex3, v_uv);
    vec3 orm_s = texture(u_tex4, v_uv).rgb;
    vec3 nmap_s = texture(u_tex5, v_uv).rgb;

    vec3 geom_N = normalize(v_world_normal);
    vec3 V = normalize(frame.camera_pos.xyz - v_world_pos);
    if (dot(geom_N, V) < 0.0) geom_N = -geom_N;

    vec3 N = perturb_normal_dx(geom_N, v_world_pos, v_uv, nmap_s);

    vec3 albedo = v_albedo_rough.rgb * pow(max(base_s.rgb, vec3(0.0)), vec3(2.2));
    float metallic = clamp(v_metal_emis_ao.x * orm_s.b, 0.0, 1.0);
    float rough = clamp(v_albedo_rough.w * orm_s.g, 0.05, 1.0);
    float emissive = v_metal_emis_ao.y;
    float ao = clamp(v_metal_emis_ao.z * orm_s.r, 0.0, 1.0);

    /* Realistic rain: dark damp stone + organic mirror puddles + expanding raindrop ripples */
    float wetness = clamp(frame.lightning_col_storm.w, 0.0, 1.0);
    if (wetness > 0.01) {
        float up_mask = smoothstep(0.55, 0.88, geom_N.y);
        float pn = 0.62 * vnoise2(v_world_pos.xz * 0.32) +
                   0.38 * vnoise2(v_world_pos.xz * 0.95 + vec2(4.7, 9.2));
        float puddle = smoothstep(0.62 - wetness * 0.28, 0.80 - wetness * 0.22, pn) * up_mask * wetness;
        albedo *= mix(1.0, 0.58, wetness * (0.45 + 0.55 * puddle) * (1.0 - metallic));
        rough = mix(rough * mix(1.0, 0.46, wetness), 0.035, puddle);
        if (puddle > 0.02) {
            vec2 rip = rain_ripples_xz(v_world_pos.xz, frame.env_params.y) * puddle;
            vec3 puddle_n = normalize(vec3(rip.x, 1.0, rip.y));
            N = normalize(mix(N, puddle_n, puddle * 0.92));
        }
    }

    /* Sun directional light + 2-Cascade 3x3 PCF shadow + M5 cloud ground shadow */
    vec3 Lsun = normalize(frame.sun_dir_bias.xyz);
    float ndotl = max(dot(N, Lsun), 0.0);
    float shadow = sample_shadow_csm(v_world_pos, geom_N, v_shadow_coord, ndotl) *
                   sample_cloud_ground_shadow(v_world_pos, Lsun);
    vec3 Lo = eval_pbr(N, V, Lsun, albedo, metallic, rough,
                       frame.sun_color_int.rgb * frame.sun_color_int.w) * shadow;

    /* M5 Lightning flash directional burst illuminating scene surfaces */
    if (frame.lightning_pos_flash.w > 0.01) {
        vec3 Lbolt = normalize(frame.lightning_pos_flash.xyz - v_world_pos);
        Lo += eval_pbr(N, V, Lbolt, albedo, metallic, rough,
                       frame.lightning_col_storm.rgb * (frame.lightning_pos_flash.w * 4.5));
    }

    /* Tight squared-distance culled local point lights */
    int lcount = min(int(frame.sky_zenith.w + 0.5), 16);
    for (int i = 0; i < lcount; ++i) {
        vec3 delta = frame.lights[i].pos_radius.xyz - v_world_pos;
        float radius = max(frame.lights[i].pos_radius.w, 0.01);
        float dist2 = dot(delta, delta);
        float r2 = radius * radius;
        if (dist2 >= r2) continue;
        float inv_d = inversesqrt(max(dist2, 1e-6));
        float att = clamp(1.0 - dist2 / r2, 0.0, 1.0);
        att = (att * att) / max(dist2 + 0.25, 0.25);
        Lo += eval_pbr(N, V, delta * inv_d, albedo, metallic, rough,
                       frame.lights[i].color_int.rgb * frame.lights[i].color_int.w * att);
    }

    /* Image-Based Lighting (HDR equirectangular env map when bound, else analytic hemisphere) */
    vec3 R = reflect(-V, N);
    float NdotV = max(dot(N, V), 0.0);
    vec3 F0 = mix(vec3(0.04), albedo, metallic);
    vec3 F = fresnel_schlick_rough(NdotV, F0, rough);
    vec3 kd_amb = (1.0 - F) * (1.0 - metallic);

    float up_w = N.y * 0.5 + 0.5;
    vec3 hemi_diff = mix(frame.ground_color.rgb,
                         mix(frame.sky_horizon.rgb, frame.sky_zenith.rgb, clamp(N.y, 0.0, 1.0)),
                         up_w);
    vec3 hemi_spec = mix(frame.ground_color.rgb,
                         mix(frame.sky_horizon.rgb, frame.sky_zenith.rgb, clamp(R.y, 0.0, 1.0)),
                         R.y * 0.5 + 0.5);

    vec3 diff_ibl = hemi_diff * 0.42;
    vec3 spec_ibl = hemi_spec * (1.0 - rough * 0.72) * 0.38;

    if (frame.env_params.x > 0.001) {
        /* Modulate HDRI intensity smoothly with time-of-day sky energy so Night & Storm stay natural */
        float sky_luma = clamp(dot(frame.sky_horizon.rgb + frame.sky_zenith.rgb, vec3(0.18)), 0.05, 1.25);
        float env_scale = frame.env_params.x * sky_luma;
        float max_mip = max(frame.env_params.w, 1.0);
        vec3 env_d = textureLod(u_tex6, dir_to_equirect_uv(N), max(max_mip - 1.2, 0.0)).rgb;
        vec3 env_s = textureLod(u_tex6, dir_to_equirect_uv(R), clamp(rough * rough * max_mip, 0.0, max_mip)).rgb;
        /* Soft tint toward live sky zenith/horizon for Golden Hour & Storm cohesion */
        vec3 sky_tint = mix(vec3(1.0), normalize(frame.sky_horizon.rgb + vec3(0.15)) * 1.45, 0.35);
        diff_ibl = mix(diff_ibl, env_d * sky_tint * env_scale * 0.58, 0.80);
        spec_ibl = mix(spec_ibl, env_s * sky_tint * env_scale * (1.05 - rough * 0.65), 0.88);
    }

    /* On-tile micro-cavity AO from normal map slope + downward crease darkening (zero VRAM depth writeback!) */
    float micro_ao = mix(0.76, 1.0, clamp(dot(N, geom_N), 0.0, 1.0)) * mix(0.86, 1.0, clamp(N.y * 0.5 + 0.5, 0.0, 1.0));
    vec3 ambient = (kd_amb * albedo * diff_ibl + F * spec_ibl) * (ao * micro_ao);
    vec3 color = ambient + Lo + albedo * emissive;

    /* M5 Aerial perspective distance fog */
    if (frame.fog_color_density.w > 0.00001) {
        float cam_dist = length(frame.camera_pos.xyz - v_world_pos);
        float fog_f = 1.0 - exp(-cam_dist * frame.fog_color_density.w);
        color = mix(color, frame.fog_color_density.rgb, clamp(fog_f, 0.0, 0.92));
    }
    float out_a = (v_metal_emis_ao.w > 0.01) ? clamp(v_metal_emis_ao.w, 0.05, 1.0) : 1.0;
    out_hdr = vec4(color, out_a);
}
