#version 450
layout(set = 0, binding = 0) uniform sampler2D u_tex0;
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
    float pad0;
    float pad1;
    float pad2;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_rgba;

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
    /* Compact AgX-inspired filmlike curve with gentle highlight desaturation. */
    vec3 y = x * 0.85;
    float lum = dot(y, vec3(0.2126, 0.7152, 0.0722));
    vec3 desat = mix(y, vec3(lum), clamp(lum / (lum + 2.2), 0.0, 0.65));
    return clamp(desat / (desat + vec3(0.65)), 0.0, 1.0);
}

void main() {
    vec2 px = vec2(2.0) / max(vec2(pc.res_x, pc.res_y), vec2(1.0));
    vec3 hdr = texture(u_tex0, v_uv).rgb;

    /* Single-pass lightweight 5-tap bloom (Mali-G610 bandwidth friendly) */
    vec3 bloom = bloom_tap(v_uv) * 0.36
               + bloom_tap(v_uv + vec2( px.x,  px.y)) * 0.16
               + bloom_tap(v_uv + vec2(-px.x,  px.y)) * 0.16
               + bloom_tap(v_uv + vec2( px.x, -px.y)) * 0.16
               + bloom_tap(v_uv + vec2(-px.x, -px.y)) * 0.16;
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
