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
    vec4 fog_color_density;
    vec4 cloud_shadow_params;
    vec4 lightning_pos_flash;
    vec4 lightning_col_storm;
    mat4 light_vp_near;
    vec4 env_params;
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

layout(location = 0) out vec3 v_world_pos;
layout(location = 1) out vec3 v_world_normal;
layout(location = 2) out vec4 v_albedo_rough;
layout(location = 3) out vec4 v_metal_emis_ao;
layout(location = 4) out vec4 v_shadow_coord;
layout(location = 5) out vec2 v_uv;

vec3 quat_rot(vec4 q, vec3 v) {
    vec3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

invariant gl_Position;

void main() {
    InstanceData d = batch.inst[gl_InstanceIndex];
    vec3 s = max(abs(d.scale_pad.xyz), vec3(1e-4));
    vec3 wp = d.pos_pad.xyz + quat_rot(d.quat, a_pos * d.scale_pad.xyz);
    vec3 wn = normalize(quat_rot(d.quat, a_normal / s));

    v_world_pos = wp;
    v_world_normal = wn;
    v_albedo_rough = d.albedo_rough;
    v_metal_emis_ao = d.metal_emis_ao;
    v_shadow_coord = frame.light_vp * vec4(wp + wn * 0.03, 1.0);
    v_uv = a_uv;
    gl_Position = frame.view_proj * vec4(wp, 1.0);
}
