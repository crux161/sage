#version 450
// SAGE Half-Pong arena fragment shader for Arm Mali-G610 (panvk).
// Push constants total 112 bytes (within Vulkan's 128-byte minimum guarantee).
layout(push_constant) uniform SagePongPush {
    float res_x;
    float res_y;
    float time_s;
    uint count_and_mats; // bits [0..3]: count; bits [4 + 4*i .. 7 + 4*i]: material_id
    vec4 geom[6];        // (pos_x, pos_y, signed_half_x [+box / -circle], half_y)
} pc;

layout(location = 0) out vec4 out_rgba;

void main() {
    float ppm_x = pc.res_x / 16.0;
    float ppm_y = pc.res_y / 9.0;
    float ppm = min(ppm_x, ppm_y);
    float x_m = (gl_FragCoord.x - 0.5 * pc.res_x) / ppm;
    // Vulkan's gl_FragCoord.y is 0 at the top; SAGE's world is +Y up.
    float y_m = (0.5 * pc.res_y - gl_FragCoord.y) / ppm;

    float ny_bg = 1.0 - (gl_FragCoord.y / pc.res_y);
    vec3 color = vec3(0.84 - 0.04 * ny_bg, 0.86 - 0.02 * ny_bg, 0.83 + 0.01 * ny_bg);

    if (abs(x_m) < 0.04 && abs(y_m) < 4.1 && mod(y_m + 4.5, 0.6) < 0.35) {
        color = vec3(0.70, 0.74, 0.71);
    }

    uint count = pc.count_and_mats & 0xFu;
    for (uint i = 0u; i < 6u; ++i) {
        if (i >= count) break;
        vec4 g = pc.geom[i];
        float half_x = abs(g.z);
        float half_y = abs(g.w);
        if (half_x <= 0.0 || half_y <= 0.0) continue;

        float dx = x_m - g.x;
        float dy = y_m - g.y;
        bool hit = false;
        if (g.z > 0.0) {
            hit = abs(dx) <= half_x && abs(dy) <= half_y;
        } else {
            float nx = dx / half_x;
            float ny = dy / half_y;
            hit = (nx * nx + ny * ny) <= 1.0;
        }
        if (!hit) continue;

        uint mat = (pc.count_and_mats >> (4u + 4u * i)) & 0xFu;
        if (mat == 2u) {
            color = vec3(0.92, 0.34, 0.14);
        } else if (mat == 3u) {
            color = vec3(0.36, 0.45, 0.48);
        } else {
            color = vec3(0.12, 0.54, 0.66);
        }
    }

    out_rgba = vec4(color, 1.0);
}
