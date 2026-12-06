#version 450
layout(location = 0) out vec2 v_uv;
void main() {
    vec2 pos[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    vec2 p = pos[gl_VertexIndex];
    gl_Position = vec4(p, 0.0, 1.0);
    /* Vulkan NDC: y=-1 is top, y=+1 is bottom; flip v so uv.y=1 is UP (zenith) */
    v_uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
}
