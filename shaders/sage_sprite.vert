#version 450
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

layout(location = 0) out vec2 v_uv;

void main() {
    const vec2 corners[6] = vec2[6](
        vec2(-0.5, -0.5),
        vec2( 0.5, -0.5),
        vec2( 0.5,  0.5),
        vec2(-0.5, -0.5),
        vec2( 0.5,  0.5),
        vec2(-0.5,  0.5)
    );
    vec2 c = corners[gl_VertexIndex % 6];
    float ppm = min(pc.res_x / 16.0, pc.res_y / 9.0);
    float wx = pc.pos_x + c.x * pc.size_x;
    float wy = pc.pos_y + c.y * pc.size_y;
    float ndc_x = (wx * ppm) / (0.5 * pc.res_x);
    float ndc_y = -(wy * ppm) / (0.5 * pc.res_y);
    gl_Position = vec4(ndc_x, ndc_y, 0.0, 1.0);
    v_uv = vec2(mix(pc.uv_u0, pc.uv_u1, c.x + 0.5),
                mix(pc.uv_v1, pc.uv_v0, c.y + 0.5));
}
