#version 450
layout(location = 0) in vec3 v_color;
layout(location = 0) out vec4 out_hdr;

void main() {
    out_hdr = vec4(v_color * 1.15, 1.0);
}
