// SPDX-License-Identifier: Apache-2.0
#version 450
// M20 depth-aware liquid + volumetric composite.
//
// Liquid path (Tier 1): screen-space particle depth / thickness layers are
// bilaterally smoothed, normals are reconstructed from the smoothed surface,
// and M16-style optics (Fresnel, Snell refraction of the scene color,
// Beer-Lambert absorption, GGX-ish sun highlight) shade the interface.
//
// Gas / cinematic path (Tier 2/3): a depth-clipped ray march reads the sparse
// gas grid or the streamed SAGEVDB1 frame pair from SSBOs, with temperature
// blackbody emission and Beer-Lambert extinction.

layout(set = 0, binding = 0) uniform SageFluidView {
    mat4 view_proj;
    vec4 camera_pos;      // xyz; w = time seconds
    vec4 camera_forward;  // xyz; w = tan(fov_y / 2)
    vec4 camera_right;    // xyz; w = aspect
    vec4 camera_up;       // xyz; w = near plane
    vec4 sun_dir;         // xyz; w = far plane
    vec4 sun_color;       // rgb; w = intensity
    vec4 liquid_base;     // rgb; w = IOR
    vec4 liquid_atten;    // rgb attenuation color; w = attenuation distance (m)
    vec4 liquid_params;   // x = F0, y = roughness, z = refraction scale, w = thickness units/m
    vec4 liquid_size;     // x = layer width, y = layer height, z = 1/w, w = 1/h
    vec4 gas_origin;      // xyz origin; w = active
    vec4 gas_voxel;       // xyz voxel size; w = ambient K
    vec4 gas_dims;        // xyz dimensions
    vec4 cin_origin;      // xyz origin; w = active
    vec4 cin_voxel;       // xyz voxel size; w = ambient K
    vec4 cin_dims;        // xyz dimensions
    vec4 vol_params;      // x = extinction, y = emission gain, z = step scale, w = 1 vibrant image
    vec4 sky_zenith;
    vec4 sky_horizon;
    vec4 flags;           // x = liquid, y = gas, z = cinematic, w = exposure
} v;

layout(set = 0, binding = 1) uniform sampler2D u_scene;
layout(set = 0, binding = 2) uniform sampler2D u_depth;
/* M20.5 Tier 3 (Vibrant): full-res RGBA16F premultiplied volume color + (1-T)
 * alpha, produced by the vibrant::vk HDDA raymarch. vol_params.w selects it. */
layout(set = 0, binding = 3) uniform sampler2D u_vibrant;
layout(std430, binding = 4) readonly buffer LiquidDepth { uint liquid_depth[]; };
layout(std430, binding = 5) readonly buffer LiquidThickness { uint liquid_thickness[]; };
layout(std430, binding = 6) readonly buffer GasCells { vec2 gas_cells[]; };
layout(std430, binding = 7) readonly buffer CinCells { vec2 cin_cells[]; };

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_hdr;

const float PI = 3.14159265358979323846;

float linearize_depth(float d) {
    float n = max(v.camera_up.w, 0.02);
    float f = max(v.sun_dir.w, n + 1.0);
    return (n * f) / max(f - d * (f - n), 1e-4);
}

vec3 ray_for_uv(vec2 uv) {
    float tan_h = v.camera_forward.w;
    float aspect = v.camera_right.w;
    float x = (uv.x * 2.0 - 1.0) * tan_h * aspect;
    float y = (1.0 - uv.y * 2.0) * tan_h;
    return v.camera_forward.xyz + v.camera_right.xyz * x + v.camera_up.xyz * y;
}

float layer_depth(ivec2 p) {
    int w = int(v.liquid_size.x), h = int(v.liquid_size.y);
    if (p.x < 0 || p.y < 0 || p.x >= w || p.y >= h)
        return -1.0;
    uint bits = liquid_depth[p.y * w + p.x];
    if (bits == 0xffffffffu)
        return -1.0;
    return uintBitsToFloat(bits);
}

float layer_thickness(ivec2 p) {
    int w = int(v.liquid_size.x), h = int(v.liquid_size.y);
    if (p.x < 0 || p.y < 0 || p.x >= w || p.y >= h)
        return 0.0;
    return float(liquid_thickness[p.y * w + p.x]);
}

/* Bilateral depth smoothing: keep the surface but reject unrelated particles
 * that splat into the same pixel from far behind. */
float smooth_depth(ivec2 p, float reference) {
    float sum = 0.0, wsum = 0.0;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            float d = layer_depth(p + ivec2(dx, dy));
            if (d <= 0.0)
                continue;
            float w = exp(-abs(d - reference) * 6.0 / max(reference, 0.1));
            sum += d * w;
            wsum += w;
        }
    return wsum > 1e-5 ? sum / wsum : reference;
}

float smooth_thickness(ivec2 p, float reference) {
    float sum = 0.0, wsum = 0.0;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            float d = layer_depth(p + ivec2(dx, dy));
            if (d <= 0.0)
                continue;
            float w = exp(-abs(d - reference) * 6.0 / max(reference, 0.1));
            sum += layer_thickness(p + ivec2(dx, dy)) * w;
            wsum += w;
        }
    return wsum > 1e-5 ? sum / wsum : 0.0;
}

vec2 gas_at(ivec3 c) {
    ivec3 d = ivec3(v.gas_dims.xyz);
    return gas_cells[c.x + d.x * (c.y + d.y * c.z)];
}

vec2 cin_at(ivec3 c) {
    ivec3 d = ivec3(v.cin_dims.xyz);
    return cin_cells[c.x + d.x * (c.y + d.y * c.z)];
}

vec2 trilerp_axis(vec3 p, vec3 origin, vec3 voxel, vec3 dims, bool gas) {
    vec3 f = (p - origin) / voxel - 0.5;
    vec3 lo = floor(f);
    vec3 hi = min(lo + 1.0, dims - 1.0);
    lo = clamp(lo, vec3(0.0), dims - 1.0);
    vec3 t = clamp(f - lo, vec3(0.0), vec3(1.0));
    ivec3 a = ivec3(lo), b = ivec3(hi);
    vec2 c000 = gas ? gas_at(ivec3(a.x, a.y, a.z)) : cin_at(ivec3(a.x, a.y, a.z));
    vec2 c100 = gas ? gas_at(ivec3(b.x, a.y, a.z)) : cin_at(ivec3(b.x, a.y, a.z));
    vec2 c010 = gas ? gas_at(ivec3(a.x, b.y, a.z)) : cin_at(ivec3(a.x, b.y, a.z));
    vec2 c110 = gas ? gas_at(ivec3(b.x, b.y, a.z)) : cin_at(ivec3(b.x, b.y, a.z));
    vec2 c001 = gas ? gas_at(ivec3(a.x, a.y, b.z)) : cin_at(ivec3(a.x, a.y, b.z));
    vec2 c101 = gas ? gas_at(ivec3(b.x, a.y, b.z)) : cin_at(ivec3(b.x, a.y, b.z));
    vec2 c011 = gas ? gas_at(ivec3(a.x, b.y, b.z)) : cin_at(ivec3(a.x, b.y, b.z));
    vec2 c111 = gas ? gas_at(ivec3(b.x, b.y, b.z)) : cin_at(ivec3(b.x, b.y, b.z));
    vec2 x00 = mix(c000, c100, t.x);
    vec2 x10 = mix(c010, c110, t.x);
    vec2 x01 = mix(c001, c101, t.x);
    vec2 x11 = mix(c011, c111, t.x);
    return mix(mix(x00, x10, t.y), mix(x01, x11, t.y), t.z);
}

bool aabb_hit(vec3 ro, vec3 rd, vec3 mn, vec3 mx, float tmax, out float t0, out float t1) {
    t0 = 0.0;
    t1 = tmax;
    for (int k = 0; k < 3; ++k) {
        float o = ro[k], d = rd[k], a = mn[k], b = mx[k];
        if (abs(d) < 1e-6) {
            if (o < a || o > b)
                return false;
        } else {
            float ta = (a - o) / d, tb = (b - o) / d;
            if (ta > tb) {
                float tmp = ta;
                ta = tb;
                tb = tmp;
            }
            t0 = max(t0, ta);
            t1 = min(t1, tb);
        }
    }
    return t1 > t0;
}

/* Tanner Helland's direct Kelvin -> RGB approximation, linearized and scaled. */
vec3 blackbody(float kelvin) {
    float t = clamp(kelvin, 1000.0, 12000.0) / 100.0;
    float r = t <= 66.0 ? 255.0 : 329.698727446 * pow(max(t - 60.0, 1e-3), -0.1332047592);
    float g = t <= 66.0 ? 99.4708025861 * log(max(t, 1e-3)) - 161.1195681661
                        : 288.1221695283 * pow(max(t - 60.0, 1e-3), -0.0755148492);
    float b = t >= 66.0 ? 255.0 : (t <= 19.0 ? 0.0 : 138.5177312231 * log(max(t - 10.0, 1e-3)) - 305.0447927307);
    vec3 srgb = clamp(vec3(r, g, b) / 255.0, vec3(0.0), vec3(1.0));
    return srgb * srgb;
}

void main() {
    vec2 uv = v_uv;
    float scene_ndc = texture(u_depth, uv).r;
    bool has_scene = scene_ndc < 0.99999;
    float scene_z = has_scene ? linearize_depth(scene_ndc) : v.sun_dir.w;
    vec3 color = texture(u_scene, uv).rgb;
    float occluder = has_scene ? scene_z : v.sun_dir.w;
    vec3 view_ray = ray_for_uv(uv);
    bool vibrant = v.flags.z > 0.5 && v.vol_params.w > 0.5;

    /* M20.5: the Vibrant backend already ray marched (and depth-clipped) the
     * volume; rgb is premultiplied radiance and a = 1 - transmittance. */
    if (vibrant) {
        vec4 vib = texture(u_vibrant, uv);
        color = vib.rgb + clamp(1.0 - vib.a, 0.0, 1.0) * color;
    }

    if (v.flags.x > 0.5) {
        int w = int(v.liquid_size.x), h = int(v.liquid_size.y);
        ivec2 lp = clamp(ivec2(uv * vec2(w, h)), ivec2(0), ivec2(w - 1, h - 1));
        float dc = layer_depth(lp);
        if (dc > 0.0 && dc < occluder + 1e-3) {
            float zs = smooth_depth(lp, dc);
            float zl = smooth_depth(lp + ivec2(-1, 0), zs);
            float zr = smooth_depth(lp + ivec2(1, 0), zs);
            float zu = smooth_depth(lp + ivec2(0, -1), zs);
            float zd = smooth_depth(lp + ivec2(0, 1), zs);
            vec2 uvc = (vec2(lp) + 0.5) * v.liquid_size.zw;
            vec2 uvx = (vec2(lp) + vec2(1.5, 0.5)) * v.liquid_size.zw;
            vec2 uvy = (vec2(lp) + vec2(0.5, 1.5)) * v.liquid_size.zw;
            vec3 pc = v.camera_pos.xyz + ray_for_uv(uvc) * zs;
            vec3 pr = v.camera_pos.xyz + ray_for_uv(uvx) * zr;
            vec3 pd = v.camera_pos.xyz + ray_for_uv(uvy) * zd;
            vec3 pl = v.camera_pos.xyz + ray_for_uv((vec2(lp) + vec2(-0.5, 0.5)) * v.liquid_size.zw) * zl;
            vec3 pu = v.camera_pos.xyz + ray_for_uv((vec2(lp) + vec2(0.5, -0.5)) * v.liquid_size.zw) * zu;
            vec3 n = normalize(cross(pr - pl, pd - pu));
            vec3 vdir = normalize(v.camera_pos.xyz - pc);
            if (dot(n, vdir) < 0.0)
                n = -n;

            float thick_m = smooth_thickness(lp, zs) / max(v.liquid_params.w, 1.0);
            float ior = max(v.liquid_base.w, 1.0);
            float ndv = clamp(dot(n, vdir), 0.0, 1.0);
            vec3 f0 = vec3(v.liquid_params.x);
            vec3 fres = f0 + (vec3(1.0) - f0) * pow(1.0 - ndv, 5.0);

            vec3 refr = refract(-vdir, n, 1.0 / ior);
            if (dot(refr, refr) < 1e-4)
                refr = -vdir;
            vec2 offset = (refr.xy - (-vdir).xy) * v.liquid_params.z *
                          clamp(thick_m * 6.0, 0.35, 2.5);
            offset = clamp(offset, vec2(-0.08), vec2(0.08));
            vec3 bg = texture(u_scene, clamp(uv + offset, vec2(0.001), vec2(0.999))).rgb;

            vec3 sigma = -log(max(v.liquid_atten.rgb, vec3(0.02))) /
                         max(v.liquid_atten.w, 0.01);
            vec3 transmittance = exp(-sigma * max(thick_m, 0.0));
            vec3 reflected = mix(v.sky_horizon.rgb, v.sky_zenith.rgb,
                                 clamp(n.y * 0.5 + 0.5, 0.0, 1.0));
            vec3 h = normalize(-v.sun_dir.xyz + vdir);
            float gloss = mix(512.0, 8.0, clamp(v.liquid_params.y, 0.0, 1.0));
            float spec = pow(max(dot(n, h), 0.0), gloss) * v.sun_color.w;
            color = bg * v.liquid_base.rgb * transmittance * (vec3(1.0) - fres) +
                    reflected * fres + v.sun_color.rgb * spec * fres;
            occluder = min(occluder, zs);
        }
    }

    if (v.flags.y > 0.5 || (v.flags.z > 0.5 && !vibrant)) {
        float t0 = occluder, t1 = 0.0;
        bool any = false;
        float step_world = 1e30;
        if (v.flags.y > 0.5 && v.gas_origin.w > 0.5) {
            float a, b;
            vec3 mn = v.gas_origin.xyz;
            vec3 mx = mn + v.gas_voxel.xyz * v.gas_dims.xyz;
            if (aabb_hit(v.camera_pos.xyz, view_ray, mn, mx, occluder, a, b)) {
                t0 = min(t0, a);
                t1 = max(t1, b);
                any = true;
                step_world = min(step_world, min(v.gas_voxel.x, min(v.gas_voxel.y, v.gas_voxel.z)));
            }
        }
        if (v.flags.z > 0.5 && !vibrant && v.cin_origin.w > 0.5) {
            float a, b;
            vec3 mn = v.cin_origin.xyz;
            vec3 mx = mn + v.cin_voxel.xyz * v.cin_dims.xyz;
            if (aabb_hit(v.camera_pos.xyz, view_ray, mn, mx, occluder, a, b)) {
                t0 = min(t0, a);
                t1 = max(t1, b);
                any = true;
                step_world = min(step_world, min(v.cin_voxel.x, min(v.cin_voxel.y, v.cin_voxel.z)));
            }
        }
        if (any && t1 > t0 + 1e-4) {
            float dir_len = length(view_ray);
            step_world *= max(v.vol_params.z, 0.2);
            int steps = int(clamp((t1 - t0) * dir_len / max(step_world, 1e-4), 8.0, 128.0));
            float dt = (t1 - t0) / float(steps);
            float dt_world = dt * dir_len;
            float transmittance = 1.0;
            vec3 radiance = vec3(0.0);
            for (int i = 0; i < steps; ++i) {
                float t = t0 + (float(i) + 0.5) * dt;
                vec3 p = v.camera_pos.xyz + view_ray * t;
                vec2 g = vec2(0.0);
                vec2 c = vec2(0.0);
                if (v.flags.y > 0.5 && v.gas_origin.w > 0.5)
                    g = trilerp_axis(p, v.gas_origin.xyz, v.gas_voxel.xyz, v.gas_dims.xyz, true);
                if (v.flags.z > 0.5 && !vibrant && v.cin_origin.w > 0.5)
                    c = trilerp_axis(p, v.cin_origin.xyz, v.cin_voxel.xyz, v.cin_dims.xyz, false);
                float rho = g.x + c.x;
                if (rho > 1e-4) {
                    float ambient_k = max(v.gas_voxel.w, 1.0);
                    float temp = max(g.y, c.y);
                    float heat = max(temp - ambient_k, 0.0);
                    vec3 emission = blackbody(temp) * (heat / 1000.0) * rho * v.vol_params.y;
                    vec3 ambient = mix(v.sky_horizon.rgb, v.sky_zenith.rgb, 0.5) * rho * 0.05;
                    radiance += transmittance * (emission + ambient) * dt_world;
                    transmittance *= exp(-rho * v.vol_params.x * dt_world);
                    if (transmittance < 0.02)
                        break;
                }
            }
            color = color * transmittance + radiance;
        }
    }

    out_hdr = vec4(color, 1.0);
}
