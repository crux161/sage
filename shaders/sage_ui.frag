#version 450
layout(set = 0, binding = 0) uniform sampler2D u_tex0;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_color;
layout(location = 2) in float v_sdf;

layout(location = 0) out vec4 out_rgba;

void main() {
    vec4 tex = texture(u_tex0, v_uv);
    float alpha = v_color.a;
    if (v_sdf > 0.5) {
        float dist = tex.a;
        float w = max(fwidth(dist), 0.04);
        alpha *= smoothstep(0.5 - w, 0.5 + w, dist);
    } else {
        alpha *= tex.a;
    }
    if (alpha < 0.01) discard;
    out_rgba = vec4(v_color.rgb, alpha);
}
