#version 450
layout(set = 0, binding = 0) uniform sampler2D u_tex0;
layout(push_constant) uniform SageSpritePush {
    float res_x;
    float res_y;
    float pos_x;
    float pos_y;
    float size_x;
    float size_y;
    float uv_u0;
    float uv_v0;
    float uv_u1;
    float uv_v1;
    float tint_r;
    float tint_a;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_rgba;

void main() {
    vec4 tex = texture(u_tex0, v_uv);
    if (tex.a < 0.05) discard;
    out_rgba = vec4(tex.rgb, tex.a * pc.tint_a);
}
