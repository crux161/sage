#version 450
layout(set = 0, binding = 0) uniform SageUbo0 {
    vec4 cam_pos_fov;       /* xyz = pos, w = tan(fov_y/2) */
    vec4 cam_right_aspect;  /* xyz = right, w = aspect */
    vec4 cam_up_time;       /* xyz = up, w = elapsed_s */
    vec4 cam_fwd_frame;     /* xyz = fwd, w = frame_index */
    vec4 sun_dir_int;       /* xyz = to_sun, w = sun_intensity */
    vec4 moon_dir_int;      /* xyz = to_moon, w = moon_intensity */
    vec4 sun_col_stars;     /* rgb = sun_color, w = stars_intensity */
    vec4 sky_zenith_cov;    /* rgb = sky_zenith, w = cloud_coverage */
    vec4 sky_horizon_dens;  /* rgb = sky_horizon, w = cloud_density */
    vec4 ground_silver;     /* rgb = ground_albedo, w = silver_lining */
    vec4 fog_col_dens;      /* rgb = fog_color, w = fog_density */
    vec4 cloud_layer;       /* x = base_m, y = top_m, z = offset_x, w = offset_z */
    vec4 lightning_pos_fl;  /* xyz = strike_pos, w = flash [0..1] */
    vec4 lightning_col_sd;  /* rgb = bolt_color, w = seed_f */
    vec4 atmos_params;      /* x = mie_density, y = mie_g, z = storm_int, w = ozone */
    vec4 moon_col_pad;      /* rgb = moon_color, w = unused */
} sky;

layout(set = 0, binding = 1) uniform sampler2D u_tex1; /* 256x256 32^3 Perlin-Worley atlas */
layout(set = 0, binding = 2) uniform sampler2D u_tex2; /* 128x128 CloudMapA/B */
layout(set = 0, binding = 3) uniform sampler2D u_tex3; /* Optional equirectangular HDR sky dome */

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_sky;

const float PI = 3.14159265359;

float hg_phase(float cos_theta, float g) {
    float g2 = g * g;
    return (1.0 - g2) / max(4.0 * PI * pow(1.0 + g2 - 2.0 * g * cos_theta, 1.5), 1e-4);
}

/* Sample 32x32x32 tileable 3D volume packed in 8x4 slices in a 256x256 2D atlas */
vec4 sample_noise3d(vec3 p) {
    vec3 u = fract(p);
    float zf = u.z * 32.0;
    float z0 = mod(floor(zf), 32.0);
    float z1 = mod(z0 + 1.0, 32.0);
    float fz = fract(zf);

    vec2 tile0 = vec2(mod(z0, 8.0), floor(z0 / 8.0));
    vec2 tile1 = vec2(mod(z1, 8.0), floor(z1 / 8.0));
    vec2 inner = (u.xy * 30.0 + 1.0) / 32.0;
    vec2 uv0 = (tile0 + inner) / vec2(8.0, 4.0);
    vec2 uv1 = (tile1 + inner) / vec2(8.0, 4.0);
    return mix(texture(u_tex1, uv0), texture(u_tex1, uv1), fz);
}

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

float eval_cloud_density(vec3 world_p, float h_norm) {
    vec2 wind_off = sky.cloud_layer.zw;
    vec2 map_uv = fract((world_p.xz + wind_off) * 0.00014);
    vec4 cmap = texture(u_tex2, map_uv);

    /* Blend CloudMapA (cumulus) and CloudMapB (high wispy/anvil) */
    float cov_map = mix(cmap.r, max(cmap.r, cmap.g * 0.85), smoothstep(0.55, 0.95, h_norm));
    float coverage = clamp(sky.sky_zenith_cov.w * 1.18 + (cov_map - 0.5) * 0.65, 0.0, 1.0);
    if (coverage < 0.08) return 0.0;

    /* Vertical cumulus profile: flat bottom, rounded billowing top modulated by cmap.a */
    float top_h = mix(0.65, 1.0, cmap.a);
    float height_grad = smoothstep(0.0, 0.16, h_norm) * (1.0 - smoothstep(top_h * 0.62, top_h, h_norm));
    if (height_grad <= 0.001) return 0.0;

    vec3 np = (world_p + vec3(wind_off.x, 0.0, wind_off.y)) * 0.00032;
    vec4 n = sample_noise3d(np);
    float base_shape = n.r * 0.68 + n.g * 0.22 + n.b * 0.10;
    float d = smoothstep(1.0 - coverage, 1.0 - coverage * 0.25 + 0.12, base_shape);
    /* High-frequency Worley erosion on cloud edges */
    float detail = n.b * 0.6 + n.a * 0.4;
    d = max(d - (1.0 - detail) * 0.28 * (1.0 - h_norm * 0.5), 0.0);
    return d * height_grad * sky.sky_horizon_dens.w * 0.0022;
}

vec2 dir_to_equirect_uv(vec3 d) {
    float u = atan(d.z, d.x) / (2.0 * PI) + 0.5;
    float v = acos(clamp(d.y, -1.0, 1.0)) / PI;
    return vec2(u, v);
}

vec3 eval_sky_background(vec3 rd) {
    float elev = clamp(rd.y, -0.3, 1.0);
    float h_t = pow(clamp(elev, 0.0, 1.0), 0.42);
    vec3 sky_col = mix(sky.sky_horizon_dens.rgb, sky.sky_zenith_cov.rgb, h_t);

    /* Blend physical HDRI sky dome (e.g. san_giuseppe_bridge_4k.hdr) when provided */
    if (sky.moon_col_pad.w > 0.001) {
        vec3 env = textureLod(u_tex3, dir_to_equirect_uv(rd), 0.0).rgb;
        float sun_el = smoothstep(-0.08, 0.28, sky.sun_dir_int.y);
        float storm_dim = 1.0 - sky.atmos_params.z * 0.65;
        vec3 hdr_sky = env * (sky.moon_col_pad.w * 0.62 * sun_el * storm_dim);
        /* Keep vibrant daytime/sunset HDRI clouds & blue zenith while respecting night starfield */
        sky_col = mix(sky_col, hdr_sky, 0.72 * sun_el * (1.0 - sky.atmos_params.z * 0.55));
    }

    /* Below horizon blends into muted ground haze */
    if (rd.y < 0.0) {
        sky_col = mix(sky.sky_horizon_dens.rgb, sky.ground_silver.rgb, clamp(-rd.y * 3.5, 0.0, 1.0));
    }

    /* Hillaire-style Mie forward scattering halo around sun + crisp sun disc */
    vec3 sun_d = normalize(sky.sun_dir_int.xyz);
    float cos_s = dot(rd, sun_d);
    float mie = hg_phase(cos_s, sky.atmos_params.y) * sky.atmos_params.x;
    float sun_vis = smoothstep(-0.08, 0.08, sun_d.y);
    sky_col += sky.sun_col_stars.rgb * (mie * 0.35 * sky.sun_dir_int.w * sun_vis);
    float sun_disc = smoothstep(0.9991, 0.9997, cos_s) * sun_vis * (1.0 - sky.atmos_params.z * 0.85);
    sky_col += sky.sun_col_stars.rgb * (sun_disc * 14.0 * max(sky.sun_dir_int.w, 0.4));

    /* Moon glow & disc at night */
    vec3 moon_d = normalize(sky.moon_dir_int.xyz);
    float cos_m = dot(rd, moon_d);
    float moon_vis = smoothstep(-0.05, 0.10, moon_d.y);
    sky_col += sky.moon_col_pad.rgb * (pow(max(cos_m, 0.0), 48.0) * 0.25 + smoothstep(0.9993, 0.9998, cos_m) * 3.5)
               * sky.moon_dir_int.w * moon_vis;

    /* Procedural night starfield */
    if (sky.sun_col_stars.w > 0.01 && rd.y > 0.02) {
        vec2 suv = floor(vec2(atan(rd.z, rd.x) * 180.0, asin(clamp(rd.y, -1.0, 1.0)) * 180.0));
        float h = hash12(suv);
        if (h > 0.994) {
            float twinkle = 0.65 + 0.35 * sin(sky.cam_up_time.w * 2.5 + h * 400.0);
            sky_col += vec3(0.85, 0.90, 1.0) * ((h - 0.994) * 260.0 * twinkle * sky.sun_col_stars.w * smoothstep(0.02, 0.22, rd.y));
        }
    }

    /* Subtle horizon haze that preserves blue sky & clouds visible above street rooftops */
    float hor_fog = exp(-abs(rd.y) * mix(18.0, 6.0, clamp(sky.fog_col_dens.w * 80.0, 0.0, 1.0)));
    sky_col = mix(sky_col, sky.fog_col_dens.rgb, hor_fog * 0.18);
    return sky_col;
}

/* Procedural branching lightning bolt rendered onto the sky dome */
vec3 eval_lightning_bolt(vec3 rd) {
    float flash = sky.lightning_pos_fl.w;
    if (flash <= 0.01 || rd.y < -0.02) return vec3(0.0);

    vec3 bolt_dir = normalize(sky.lightning_pos_fl.xyz);
    float az_diff = atan(rd.x * bolt_dir.z - rd.z * bolt_dir.x, dot(rd.xz, bolt_dir.xz));
    float y_coord = clamp(rd.y / 0.42, 0.0, 1.0);
    if (rd.y > 0.46) return vec3(0.0);

    float sd = sky.lightning_col_sd.w;
    float jag = sin(y_coord * 28.0 + sd * 6.28) * 0.018 +
                sin(y_coord * 71.0 + sd * 19.3) * 0.007 +
                sin(y_coord * 149.0 + sd * 41.7) * 0.003;
    float dist_main = abs(az_diff - jag);
    float core = exp(-dist_main * 520.0) * 16.0 + exp(-dist_main * 75.0) * 1.4;

    /* Secondary fork branch */
    float fork_start = 0.48;
    float fork_az = jag + max(0.0, fork_start - y_coord) * 0.22 * (fract(sd * 7.3) > 0.5 ? 1.0 : -1.0);
    float dist_fork = abs(az_diff - fork_az);
    float fork = (y_coord < fork_start) ? (exp(-dist_fork * 480.0) * 7.0 * (1.0 - y_coord / fork_start)) : 0.0;

    return sky.lightning_col_sd.rgb * ((core + fork) * flash * smoothstep(0.46, 0.32, rd.y));
}

void main() {
    vec2 ndc = v_uv * 2.0 - 1.0;
    float tan_fov = sky.cam_pos_fov.w;
    float aspect = sky.cam_right_aspect.w;
    vec3 rd = normalize(sky.cam_fwd_frame.xyz +
                        sky.cam_right_aspect.xyz * (ndc.x * aspect * tan_fov) +
                        sky.cam_up_time.xyz * (ndc.y * tan_fov));

    vec3 bg = eval_sky_background(rd);
    vec3 bolt = eval_lightning_bolt(rd);

    float trans = 1.0;
    vec3 cloud_light = vec3(0.0);

    /* Quarter-res volumetric raymarch across [cloud_base_m, cloud_top_m] slab */
    if (rd.y > 0.012 && sky.sky_zenith_cov.w > 0.04) {
        float base_h = sky.cloud_layer.x;
        float top_h = sky.cloud_layer.y;
        float inv_y = 1.0 / max(rd.y, 0.045);
        float t0 = max((base_h - sky.cam_pos_fov.y) * inv_y, 20.0);
        float t1 = min((top_h - sky.cam_pos_fov.y) * inv_y, 24000.0);

        if (t1 > t0) {
            const int STEPS = 16;
            float dt = (t1 - t0) / float(STEPS);
            /* Checkerboard + temporal sub-step dither */
            float dither = hash12(gl_FragCoord.xy + vec2(sky.cam_fwd_frame.w * 13.7, sky.cam_fwd_frame.w * 7.3));
            float t = t0 + dt * dither;

            vec3 sun_d = normalize(sky.sun_dir_int.xyz);
            vec3 moon_d = normalize(sky.moon_dir_int.xyz);
            int night_mode = (sun_d.y < -0.02) ? 1 : 0;
            vec3 light_d = (night_mode == 1) ? moon_d : sun_d;
            vec3 light_col = (night_mode == 1)
                                 ? (sky.moon_col_pad.rgb * max(sky.moon_dir_int.w, 0.15) * 1.4)
                                 : (sky.sun_col_stars.rgb * max(sky.sun_dir_int.w, 0.35));

            float cos_l = dot(rd, light_d);
            float phase = mix(hg_phase(cos_l, -0.22),
                              hg_phase(cos_l, 0.72),
                              0.65) * mix(1.0, 2.1, sky.ground_silver.w);
            float flash = sky.lightning_pos_fl.w;

            for (int i = 0; i < STEPS; ++i) {
                if (trans < 0.03) break;
                vec3 p = sky.cam_pos_fov.xyz + rd * t;
                float hn = clamp((p.y - base_h) / max(top_h - base_h, 1.0), 0.0, 1.0);
                float dens = eval_cloud_density(p, hn);
                if (dens > 0.00001) {
                    /* 2-tap sun optical depth + Beer-Powder multiple scattering approximation */
                    vec3 p_sun = p + light_d * 260.0;
                    float hn_s = clamp((p_sun.y - base_h) / max(top_h - base_h, 1.0), 0.0, 1.0);
                    float ds = eval_cloud_density(p_sun, hn_s) * 420.0;
                    float beer = exp(-ds * 1.65);
                    float powder = 1.0 - exp(-dens * dt * 2.4);
                    float scatter = mix(beer, beer * (0.55 + 0.85 * powder), 0.55);

                    vec3 amb = mix(sky.ground_silver.rgb * 0.45, sky.sky_zenith_cov.rgb * 0.95, hn);
                    vec3 direct = light_col * (scatter * (0.45 + phase * 1.35));

                    /* Storm lightning illuminating clouds from within */
                    vec3 l_flash = vec3(0.0);
                    if (flash > 0.01) {
                        float ld = length(p.xz - sky.lightning_pos_fl.xz);
                        float latt = exp(-ld * 0.00055);
                        l_flash = sky.lightning_col_sd.rgb * (flash * latt * 5.2);
                    }

                    vec3 step_col = (direct + amb * 0.55 + l_flash);
                    float step_t = exp(-dens * dt);
                    cloud_light += trans * step_col * (1.0 - step_t);
                    trans *= step_t;
                }
                t += dt;
            }
            /* Horizon fade to prevent hard cutoff at grazing angles */
            float horizon_fade = smoothstep(0.012, 0.09, rd.y);
            cloud_light *= horizon_fade;
            trans = mix(1.0, trans, horizon_fade);
        }
    }

    vec3 final_col = bg * trans + cloud_light + bolt * (0.35 + 0.65 * trans);
    out_sky = vec4(final_col, trans);
}
