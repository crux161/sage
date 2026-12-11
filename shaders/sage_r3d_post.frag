#version 450
layout(set = 0, binding = 0) uniform sampler2D u_tex0; /* HDR color */
layout(set = 0, binding = 1) uniform sampler2D u_tex1; /* D32F scene depth (when GTAO enabled) */

layout(push_constant) uniform SagePostPush {
    float res_x;
    float res_y;
    float exposure;
    float bloom_threshold;
    float bloom_strength;
    float saturation;
    float vignette;
    float tonemap_mode;
    float flip_v;
    float ssao_strength; /* >0 = Vulkan [0,1] depth, <0 = GL [-1,1] depth, 0 = off */
    float near_plane;
    float far_plane;
    float stylized_grade;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_rgba;

float linearize_depth(float d, bool is_opengl_ndc) {
    float z = is_opengl_ndc ? (d * 2.0 - 1.0) : d;
    float n = max(pc.near_plane, 0.02);
    float f = max(pc.far_plane, n + 1.0);
    if (is_opengl_ndc) {
        return (2.0 * n * f) / max(f + n - z * (f - n), 1e-4);
    }
    return (n * f) / max(f - z * (f - n), 1e-4);
}

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

/* 8-direction x 2-ring screen-space contact occlusion (GTAO-style) on stored D32F depth */
float compute_gtao(vec2 uv, vec2 inv_res) {
    float strength = abs(pc.ssao_strength);
    if (strength < 0.01) return 1.0;
    bool is_opengl_ndc = (pc.ssao_strength < 0.0);
    float d0 = texture(u_tex1, uv).r;
    if (d0 >= 0.9994) return 1.0; /* Sky pixels stay unoccluded */

    float z0 = linearize_depth(d0, is_opengl_ndc);
    float rad_px = clamp(24.0 / max(z0 * 0.28, 0.75), 5.0, 26.0);
    float ang0 = hash12(gl_FragCoord.xy) * 6.2831853;
    float occ = 0.0;
    float range_m = clamp(z0 * 0.14, 0.35, 2.2);

    for (int i = 0; i < 8; ++i) {
        float a = ang0 + float(i) * 0.78539816;
        vec2 dir = vec2(cos(a), sin(a)) * inv_res;
        for (int r = 1; r <= 2; ++r) {
            float scale = (r == 1) ? 0.48 : 1.0;
            vec2 suv = clamp(uv + dir * (rad_px * scale), vec2(0.001), vec2(0.999));
            float ds = texture(u_tex1, suv).r;
            if (ds >= 0.9994) continue;
            float zs = linearize_depth(ds, is_opengl_ndc);
            float dz = z0 - zs; /* Positive when neighbor is closer to camera -> occludes center */
            if (dz > 0.03 && dz < range_m) {
                float att = 1.0 - smoothstep(0.0, range_m, dz);
                float slope = smoothstep(0.03, 0.35, dz / (scale * 0.55 + 0.15));
                occ += slope * att;
            }
        }
    }
    float ao = 1.0 - clamp((occ / 16.0) * 1.45, 0.0, 0.68);
    return mix(1.0, ao, clamp(strength, 0.0, 1.0));
}

vec3 bloom_tap(vec2 uv) {
    vec3 c = texture(u_tex0, uv).rgb;
    float lum = dot(c, vec3(0.2126, 0.7152, 0.0722));
    float w = max(lum - pc.bloom_threshold, 0.0) / max(lum, 1e-4);
    return c * w;
}

vec3 aces_tonemap(vec3 x) {
    const float a = 2.51, b = 0.03, c = 2.43, d = 0.59, e = 0.14;
    return clamp((x * (a * x + b)) / (x * (c * x + d) + e), 0.0, 1.0);
}

vec3 agx_tonemap(vec3 x) {
    vec3 y = x * 0.85;
    float lum = dot(y, vec3(0.2126, 0.7152, 0.0722));
    vec3 desat = mix(y, vec3(lum), clamp(lum / (lum + 2.2), 0.0, 0.65));
    return clamp(desat / (desat + vec3(0.65)), 0.0, 1.0);
}

void main() {
    vec2 inv_res = vec2(1.0) / max(vec2(pc.res_x, pc.res_y), vec2(1.0));
    vec2 px = inv_res * 2.5;
    vec3 hdr = texture(u_tex0, v_uv).rgb;

    /* Screen-space contact occlusion (GTAO) grounding chairs, curbs, foliage, and facades */
    float gtao = compute_gtao(v_uv, inv_res);
    hdr *= gtao;

    /* 9-tap wide filmic bloom halo for glowing Parisian lanterns & highlights */
    vec3 bloom = bloom_tap(v_uv) * 0.24
               + bloom_tap(v_uv + vec2( px.x,  px.y)) * 0.11
               + bloom_tap(v_uv + vec2(-px.x,  px.y)) * 0.11
               + bloom_tap(v_uv + vec2( px.x, -px.y)) * 0.11
               + bloom_tap(v_uv + vec2(-px.x, -px.y)) * 0.11
               + bloom_tap(v_uv + vec2( px.x * 2.2, 0.0)) * 0.08
               + bloom_tap(v_uv + vec2(-px.x * 2.2, 0.0)) * 0.08
               + bloom_tap(v_uv + vec2(0.0,  px.y * 2.2)) * 0.08
               + bloom_tap(v_uv + vec2(0.0, -px.y * 2.2)) * 0.08;
    hdr += bloom * pc.bloom_strength;
    hdr *= pc.exposure;

    vec3 mapped = (pc.tonemap_mode > 0.5) ? agx_tonemap(hdr) : aces_tonemap(hdr);

    /* Color grading saturation + subtle vignette */
    float lum = dot(mapped, vec3(0.2126, 0.7152, 0.0722));
    mapped = clamp(mix(vec3(lum), mapped, pc.saturation), 0.0, 1.0);
    vec2 d = v_uv - vec2(0.5);
    mapped *= clamp(1.0 - dot(d, d) * pc.vignette * 2.0, 0.5, 1.0);

    /* Linear -> sRGB */
    vec3 srgb = pow(max(mapped, vec3(0.0)), vec3(1.0 / 2.2));
    out_rgba = vec4(srgb, 1.0);
}
