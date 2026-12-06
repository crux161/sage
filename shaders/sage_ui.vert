#version 450
layout(push_constant) uniform SageUiPush {
    float res_x;
    float res_y;
    float pad0;
    float pad1;
} pc;

layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_color;
layout(location = 3) in float a_sdf;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_color;
layout(location = 2) out float v_sdf;

void main() {
    float nx = (a_pos.x / max(pc.res_x, 1.0)) * 2.0 - 1.0;
    float ny = (a_pos.y / max(pc.res_y, 1.0)) * 2.0 - 1.0;
    gl_Position = vec4(nx, ny, 0.0, 1.0);
    v_uv = a_uv;
    v_color = a_color;
    v_sdf = a_sdf;
}
