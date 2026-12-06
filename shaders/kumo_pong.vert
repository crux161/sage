#version 450
// Fullscreen triangle placed from gl_VertexIndex (no vertex buffer required).
void main() {
    vec2 corner = vec2(float((gl_VertexIndex & 1) * 4) - 1.0,
                       float((gl_VertexIndex & 2) * 2) - 1.0);
    gl_Position = vec4(corner, 0.0, 1.0);
}
