#version 450
layout(push_constant) uniform Push {
    vec4 texel_pad; /* xy = 1 / sky target size, zw = uv scale */
} pc;

layout(set = 0, binding = 0) uniform sampler2D u_tex0;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_hdr;

void main() {
    vec2 t = pc.texel_pad.xy;
    /* M21: zw = rendered sub-rectangle of the sky target (uv scale); 0 = whole target. */
    vec2 rs = (pc.texel_pad.z > 0.0) ? pc.texel_pad.zw : vec2(1.0);
    vec2 lo = t * 0.5;
    vec2 hi = rs - t * 0.5;
    vec2 uv = v_uv * rs;
    vec4 c = texture(u_tex0, clamp(uv, lo, hi));
    vec4 s0 = texture(u_tex0, clamp(uv + vec2( t.x, 0.0), lo, hi));
    vec4 s1 = texture(u_tex0, clamp(uv + vec2(-t.x, 0.0), lo, hi));
    vec4 s2 = texture(u_tex0, clamp(uv + vec2(0.0,  t.y), lo, hi));
    vec4 s3 = texture(u_tex0, clamp(uv + vec2(0.0, -t.y), lo, hi));

    /* Edge-preserving bilateral weights on cloud transmittance (alpha) + luma */
    float w0 = exp(-abs(c.a - s0.a) * 6.0);
    float w1 = exp(-abs(c.a - s1.a) * 6.0);
    float w2 = exp(-abs(c.a - s2.a) * 6.0);
    float w3 = exp(-abs(c.a - s3.a) * 6.0);
    float wsum = 1.6 + 0.55 * (w0 + w1 + w2 + w3);
    vec3 col = (c.rgb * 1.6 + 0.55 * (s0.rgb * w0 + s1.rgb * w1 + s2.rgb * w2 + s3.rgb * w3)) / wsum;
    out_hdr = vec4(col, 1.0);
}
