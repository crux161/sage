#version 450
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_color;

struct PointLight {
    vec4 pos_radius;
    vec4 color_int;
};

layout(set = 0, binding = 0) uniform SageUbo0 {
    mat4 view_proj;
    mat4 light_vp;
    vec4 camera_pos;
    vec4 sun_dir_bias;
    vec4 sun_color_int;
    vec4 sky_zenith;
    vec4 sky_horizon;
    vec4 ground_color;
    PointLight lights[16];
} frame;

layout(location = 0) out vec3 v_color;

void main() {
    v_color = a_color;
    gl_Position = frame.view_proj * vec4(a_pos, 1.0);
}
