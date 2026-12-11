#version 450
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
    float ssao_strength;
    float near_plane;
    float far_plane;
    float src_uv_x; /* M21: render width / HDR target width */
    float src_uv_y;
    float sharpen; /* M22: 0..1 neighbourhood-limited sharpening after the TAA resolve */
    float pad0;
    float chromatic_aberration; /* M23 fields: GL links one block definition per program */
    float film_grain;
    float letterbox_aspect;
    float frame_index;
    float stylized_grade; /* M20.5 rainforest warm/cool grade, 0 = off */
} pc;

layout(location = 0) out vec2 v_uv;

void main() {
    vec2 corner = vec2(float((gl_VertexIndex & 1) * 4) - 1.0,
                       float((gl_VertexIndex & 2) * 2) - 1.0);
    gl_Position = vec4(corner, 0.0, 1.0);
    vec2 uv = corner * 0.5 + 0.5;
    v_uv = vec2(uv.x, (pc.flip_v > 0.5) ? (1.0 - uv.y) : uv.y);
}
