#version 450
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_normal;
layout(location = 2) in vec2 a_uv;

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

struct InstanceData {
    vec4 pos_pad;
    vec4 scale_pad;
    vec4 quat;
    vec4 albedo_rough;
    vec4 metal_emis_ao;
};

layout(set = 0, binding = 1) uniform SageUbo1 {
    InstanceData inst[128];
} batch;

vec3 quat_rot(vec4 q, vec3 v) {
    vec3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

invariant gl_Position;

void main() {
    InstanceData d = batch.inst[gl_InstanceIndex];
    vec3 wp = d.pos_pad.xyz + quat_rot(d.quat, a_pos * d.scale_pad.xyz);
    gl_Position = frame.view_proj * vec4(wp, 1.0);
}
