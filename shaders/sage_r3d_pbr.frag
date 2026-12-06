#version 450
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
} frame;

layout(set = 0, binding = 2) uniform sampler2D u_tex2;
layout(set = 0, binding = 3) uniform sampler2D u_tex3;
layout(set = 0, binding = 4) uniform sampler2D u_tex4;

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

float sample_shadow_pcf(vec4 sc, float ndotl) {
    if (frame.camera_pos.w < 0.5) return 1.0;
    vec3 proj = sc.xyz / max(sc.w, 1e-5);
    vec2 uv = proj.xy * 0.5 + 0.5;
    float z = (frame.ground_color.w > 0.5) ? (proj.z * 0.5 + 0.5) : proj.z;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0 || z < 0.0 || z > 1.0) {
        return 1.0;
    }
    float bias = frame.sun_dir_bias.w * mix(2.2, 0.7, ndotl);
    float texel = frame.sky_horizon.w;
    float lit = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            float d = texture(u_tex2, uv + vec2(float(x), float(y)) * texel).r;
            lit += (z - bias <= d) ? 1.0 : 0.0;
        }
    }
    return lit / 9.0;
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

void main() {
    vec4 base_s = texture(u_tex3, v_uv);
    if (v_metal_emis_ao.w > 0.01 && base_s.a < v_metal_emis_ao.w) discard;
    vec3 orm_s = texture(u_tex4, v_uv).rgb;

    vec3 N = normalize(v_world_normal);
    vec3 V = normalize(frame.camera_pos.xyz - v_world_pos);
    if (v_metal_emis_ao.w > 0.01 && dot(N, V) < 0.0) N = -N;

    vec3 albedo = v_albedo_rough.rgb * pow(max(base_s.rgb, vec3(0.0)), vec3(2.2));
    float metallic = clamp(v_metal_emis_ao.x * orm_s.b, 0.0, 1.0);
    float wetness = clamp(frame.lightning_col_storm.w, 0.0, 1.0);
    /* Wet surfaces darken slightly and get smoother/glossier */
    albedo *= mix(1.0, 0.78, wetness * (1.0 - metallic));
    float rough = clamp(v_albedo_rough.w * orm_s.g * mix(1.0, 0.42, wetness), 0.05, 1.0);
    float emissive = v_metal_emis_ao.y;
    float ao = clamp(v_metal_emis_ao.z * orm_s.r, 0.0, 1.0);

    /* Sun directional light + 3x3 PCF shadow + M5 cloud ground shadow */
    vec3 Lsun = normalize(frame.sun_dir_bias.xyz);
    float ndotl = max(dot(N, Lsun), 0.0);
    float shadow = sample_shadow_pcf(v_shadow_coord, ndotl) * sample_cloud_ground_shadow(v_world_pos, Lsun);
    vec3 Lo = eval_pbr(N, V, Lsun, albedo, metallic, rough,
                       frame.sun_color_int.rgb * frame.sun_color_int.w) * shadow;

    /* M5 Lightning flash directional burst illuminating scene surfaces */
    if (frame.lightning_pos_flash.w > 0.01) {
        vec3 Lbolt = normalize(frame.lightning_pos_flash.xyz - v_world_pos);
        Lo += eval_pbr(N, V, Lbolt, albedo, metallic, rough,
                       frame.lightning_col_storm.rgb * (frame.lightning_pos_flash.w * 4.5));
    }

    /* Clustered/looped point lights */
    int lcount = int(frame.sky_zenith.w + 0.5);
    for (int i = 0; i < 16; ++i) {
        if (i >= lcount) break;
        vec3 delta = frame.lights[i].pos_radius.xyz - v_world_pos;
        float dist = length(delta);
        float radius = max(frame.lights[i].pos_radius.w, 0.01);
        if (dist >= radius) continue;
        float att = clamp(1.0 - (dist * dist) / (radius * radius), 0.0, 1.0);
        att = (att * att) / max(dist * dist + 0.25, 0.25);
        Lo += eval_pbr(N, V, delta / max(dist, 1e-4), albedo, metallic, rough,
                       frame.lights[i].color_int.rgb * frame.lights[i].color_int.w * att);
    }

    /* Hemisphere sky/ground ambient + subtle specular reflection */
    float up_w = N.y * 0.5 + 0.5;
    vec3 hemi = mix(frame.ground_color.rgb,
                    mix(frame.sky_horizon.rgb, frame.sky_zenith.rgb, clamp(N.y, 0.0, 1.0)),
                    up_w);
    vec3 R = reflect(-V, N);
    vec3 env_spec = mix(frame.ground_color.rgb,
                        mix(frame.sky_horizon.rgb, frame.sky_zenith.rgb, clamp(R.y, 0.0, 1.0)),
                        R.y * 0.5 + 0.5);
    vec3 F0 = mix(vec3(0.04), albedo, metallic);
    vec3 F = fresnel_schlick(max(dot(N, V), 0.0), F0);
    vec3 ambient = (albedo * (1.0 - metallic) * hemi * 0.42 +
                    F * env_spec * (1.0 - rough * 0.72) * 0.38) * ao;

    vec3 color = ambient + Lo + albedo * emissive;
    /* M5 Aerial perspective distance fog */
    if (frame.fog_color_density.w > 0.00001) {
        float cam_dist = length(frame.camera_pos.xyz - v_world_pos);
        float fog_f = 1.0 - exp(-cam_dist * frame.fog_color_density.w);
        color = mix(color, frame.fog_color_density.rgb, clamp(fog_f, 0.0, 0.92));
    }
    out_hdr = vec4(color, 1.0);
}
