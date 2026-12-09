// SPDX-License-Identifier: Apache-2.0
#version 450
layout(location = 0) out vec2 v_uv;

void main() {
    vec2 corner = vec2(float((gl_VertexIndex & 1) * 4) - 1.0,
                       float((gl_VertexIndex & 2) * 2) - 1.0);
    gl_Position = vec4(corner, 0.0, 1.0);
    v_uv = corner * 0.5 + 0.5;
}
