/*
 * SAGE M6 Raycast Vehicle Implementation (pure C99, backend-agnostic over sage_phys).
 */
#include "sage/sage_vehicle.h"

#include <math.h>
#include <string.h>

struct SageVehicle {
    SageAllocator allocator;
    SageEntity chassis;
    SageVehicleConfig cfg;
    SageVehicleTelemetry tel;
    float prev_compression[SAGE_VEHICLE_MAX_WHEELS];
    float shift_cooldown_s;
};

static float clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

static float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static void quat_rot(const float q[4], const float v[3], float out[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

static float dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void cross3(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

static float surface_grip_for_material(uint32_t material_tag) {
    switch (material_tag) {
        case SAGE_SURFACE_ASPHALT: return 1.00f;
        case SAGE_SURFACE_DIRT:    return 0.78f;
        case SAGE_SURFACE_GRAVEL:  return 0.68f;
        case SAGE_SURFACE_ICE:     return 0.34f;
        case SAGE_SURFACE_RAMP:    return 0.96f;
        default:                   return 0.95f;
    }
}

/* Simplified Pacejka magic formula mapping normalized slip -> lateral/longitudinal coeff */
static float pacejka_curve(float slip, float peak_mu, float drift_mu) {
    float s = fabsf(slip);
    float sign = slip >= 0.0f ? 1.0f : -1.0f;
    /* B=7.5, C=1.35 gives crisp rise to peak near ~12 deg and smooth controllable drift tail */
    float x = s * 7.5f;
    float curve = sinf(1.35f * atanf(x));
    float mu = lerpf(peak_mu, drift_mu, clampf((s - 0.22f) * 1.6f, 0.0f, 1.0f));
    return sign * curve * mu;
}

SageVehicleConfig sage_vehicle_config_default(void) {
    SageVehicleConfig c;
    int i;
    static const float kWheelPos[4][3] = {
        { -0.84f, -0.18f, -1.32f }, /* Front-Left  (-Z = forward) */
        {  0.84f, -0.18f, -1.32f }, /* Front-Right */
        { -0.84f, -0.18f,  1.32f }, /* Rear-Left */
        {  0.84f, -0.18f,  1.32f }  /* Rear-Right */
    };

    memset(&c, 0, sizeof(c));
    c.wheel_count = 4u;
    for (i = 0; i < 4; ++i) {
        SageWheelConfig* w = &c.wheels[i];
        memcpy(w->attach_local_m, kWheelPos[i], sizeof(float) * 3u);
        w->rest_length_m = 0.42f;
        w->wheel_radius_m = 0.36f;
        w->spring_stiffness = 28500.0f;
        w->spring_damping = 3400.0f;
        w->steerable = (i < 2) ? 1 : 0;
        w->driven = 1; /* Sporty AWD with rear bias */
        w->handbrake_wheel = (i >= 2) ? 1 : 0;
        w->axle_index = (i < 2) ? 0 : 1;
    }
    c.chassis_mass_kg = 1350.0f;
    c.max_steer_angle_rad = 0.50f;
    c.max_engine_torque_nm = 520.0f;
    c.max_brake_force_n = 13500.0f;
    c.anti_roll_stiffness = 6200.0f;
    c.tire_peak_grip = 1.28f;
    c.tire_drift_grip = 0.80f;
    c.aero_drag = 0.34f;
    c.aero_downforce = 1.6f;
    c.gear_ratios[0] = 3.45f;
    c.gear_ratios[1] = 2.15f;
    c.gear_ratios[2] = 1.48f;
    c.gear_ratios[3] = 1.12f;
    c.gear_ratios[4] = 0.88f;
    c.gear_ratios[5] = 0.72f;
    c.reverse_ratio = -3.10f;
    c.final_drive = 3.70f;
    c.idle_rpm = 950.0f;
    c.redline_rpm = 7200.0f;
    c.ray_layer_mask = SAGE_PHYS_MASK_ALL;
    return c;
}

SageVehicle* sage_vehicle_create(SageEntity chassis_entity,
                                 const SageVehicleConfig* config,
                                 const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageVehicle* v;
    if (chassis_entity == SAGE_NULL_ENTITY) return NULL;
    v = (SageVehicle*)sage_alloc(&alloc, sizeof(*v));
    if (!v) return NULL;
    memset(v, 0, sizeof(*v));
    v->allocator = alloc;
    v->chassis = chassis_entity;
    v->cfg = config ? *config : sage_vehicle_config_default();
    if (v->cfg.wheel_count == 0u || v->cfg.wheel_count > SAGE_VEHICLE_MAX_WHEELS) {
        v->cfg.wheel_count = 4u;
    }
    if (v->cfg.ray_layer_mask == 0u) v->cfg.ray_layer_mask = SAGE_PHYS_MASK_ALL;
    v->tel.gear = 1;
    v->tel.rpm = v->cfg.idle_rpm;
    v->tel.active_friction_scale = 1.0f;
    return v;
}

void sage_vehicle_destroy(SageVehicle* vehicle) {
    SageAllocator alloc;
    if (!vehicle) return;
    alloc = vehicle->allocator;
    sage_free(&alloc, vehicle);
}

void sage_vehicle_notify_impact(SageVehicle* vehicle, float impulse_ns) {
    if (!vehicle || impulse_ns <= 0.0f) return;
    vehicle->tel.impact_impulse_ns = impulse_ns;
    float shake = clampf(impulse_ns / 4500.0f, 0.0f, 1.0f);
    if (shake > vehicle->tel.camera_shake) {
        vehicle->tel.camera_shake = shake;
    }
}

void sage_vehicle_step(SageVehicle* v,
                       SageWorld* world,
                       SagePhysicsWorld* physics,
                       const SageSky* sky,
                       const SageVehicleInput* input,
                       float dt_seconds) {
    const SageTransform* tf;
    float lin_vel[3] = { 0.0f, 0.0f, 0.0f };
    float ang_vel[3] = { 0.0f, 0.0f, 0.0f };
    float fwd[3], right[3], up[3];
    const float local_fwd[3]   = { 0.0f, 0.0f, -1.0f };
    const float local_right[3] = { 1.0f, 0.0f,  0.0f };
    const float local_up[3]    = { 0.0f, 1.0f,  0.0f };
    float throttle = 0.0f, brake = 0.0f, steer = 0.0f;
    int32_t handbrake = 0;
    float weather_fric = 1.0f;
    float dt = clampf(dt_seconds, 1e-4f, 0.05f);
    uint32_t i;
    float driven_count = 0.0f;
    float peak_skid = 0.0f;
    int32_t grounded_count = 0;
    float axle_comp[4][2]; /* [axle][0=left, 1=right] */
    int axle_has[4][2];

    if (!v || !world || !physics) return;
    tf = sage_ecs_transform_get(world, v->chassis);
    if (!tf) return;
    if (sage_phys_body_get_velocity(physics, v->chassis, lin_vel, ang_vel) != SAGE_OK) return;

    if (input) {
        throttle = clampf(input->throttle, 0.0f, 1.0f);
        brake = clampf(input->brake, 0.0f, 1.0f);
        steer = clampf(input->steer, -1.0f, 1.0f);
        handbrake = input->handbrake ? 1 : 0;
    }

    if (sky) {
        weather_fric = sage_sky_friction_for_surface(sky, 1.0f);
    }

    quat_rot(tf->rotation_xyzw, local_fwd, fwd);
    quat_rot(tf->rotation_xyzw, local_right, right);
    quat_rot(tf->rotation_xyzw, local_up, up);

    /* Speed & chassis basis */
    {
        float speed = sqrtf(dot3(lin_vel, lin_vel));
        float vf = dot3(lin_vel, fwd);
        float vl = dot3(lin_vel, right);
        v->tel.speed_mps = speed;
        v->tel.speed_kmh = speed * 3.6f;
        v->tel.forward_speed_mps = vf;
        v->tel.lateral_speed_mps = vl;
        v->tel.throttle = throttle;
        v->tel.brake = brake;
        v->tel.handbrake = handbrake;
        v->tel.active_friction_scale = weather_fric;

        /* Speed-sensitive steering (full lock at low speed, gentler at high speed) */
        float steer_scale = 1.0f / (1.0f + speed * 0.035f);
        v->tel.steer_angle_rad = steer * v->cfg.max_steer_angle_rad * steer_scale;
    }

    /* Automatic multi-gear transmission & RPM curve */
    {
        float wheel_r = v->cfg.wheels[0].wheel_radius_m > 0.05f ? v->cfg.wheels[0].wheel_radius_m : 0.36f;
        float wheel_rpm = (fabsf(v->tel.forward_speed_mps) / (2.0f * 3.14159265f * wheel_r)) * 60.0f;
        float ratio;

        if (v->shift_cooldown_s > 0.0f) v->shift_cooldown_s -= dt;

        /* Reverse entry / exit */
        if (brake > 0.25f && throttle < 0.05f && v->tel.forward_speed_mps < 0.8f) {
            v->tel.gear = -1;
        } else if (v->tel.gear < 0 && throttle > 0.15f && v->tel.forward_speed_mps > -0.8f) {
            v->tel.gear = 1;
        }

        if (v->tel.gear < 0) {
            ratio = fabsf(v->cfg.reverse_ratio);
        } else {
            int g = v->tel.gear;
            if (g < 1) g = 1;
            if (g > (int)SAGE_VEHICLE_NUM_GEARS) g = (int)SAGE_VEHICLE_NUM_GEARS;
            v->tel.gear = g;
            ratio = v->cfg.gear_ratios[g - 1];
        }

        float target_rpm = v->cfg.idle_rpm + wheel_rpm * ratio * v->cfg.final_drive;
        if (throttle > 0.05f) {
            float free_rev = v->cfg.idle_rpm + throttle * (v->cfg.redline_rpm - v->cfg.idle_rpm) * 0.55f;
            if (free_rev > target_rpm) target_rpm = lerpf(target_rpm, free_rev, 0.35f);
        }
        target_rpm = clampf(target_rpm, v->cfg.idle_rpm, v->cfg.redline_rpm);
        v->tel.rpm = lerpf(v->tel.rpm, target_rpm, clampf(10.0f * dt, 0.0f, 1.0f));
        v->tel.rpm_norm = clampf((v->tel.rpm - v->cfg.idle_rpm) /
                                     fmaxf(v->cfg.redline_rpm - v->cfg.idle_rpm, 100.0f),
                                 0.0f, 1.0f);

        /* Automatic upshift / downshift with hysteresis */
        if (v->tel.gear > 0 && v->shift_cooldown_s <= 0.0f) {
            if (v->tel.rpm > v->cfg.redline_rpm * 0.86f && v->tel.gear < (int)SAGE_VEHICLE_NUM_GEARS) {
                v->tel.gear++;
                v->shift_cooldown_s = 0.28f;
            } else if (v->tel.rpm < v->cfg.redline_rpm * 0.34f && v->tel.gear > 1) {
                v->tel.gear--;
                v->shift_cooldown_s = 0.28f;
            }
        }
    }

    for (i = 0u; i < v->cfg.wheel_count; ++i) {
        if (v->cfg.wheels[i].driven) driven_count += 1.0f;
    }
    if (driven_count < 1.0f) driven_count = 1.0f;

    memset(axle_comp, 0, sizeof(axle_comp));
    memset(axle_has, 0, sizeof(axle_has));

    /* Engine drive torque curve (peaks in mid-band 3500..5500 RPM) */
    float rpm_n = v->tel.rpm_norm;
    float torque_bell = 0.68f + 0.32f * sinf(clampf(rpm_n, 0.0f, 1.0f) * 3.14159265f);
    float gear_ratio = (v->tel.gear < 0)
                           ? v->cfg.reverse_ratio
                           : v->cfg.gear_ratios[clampf((float)(v->tel.gear - 1), 0.0f, 5.0f) > 0.0f ? (v->tel.gear - 1) : 0];
    float drive_input = (v->tel.gear < 0) ? brake : throttle;
    float total_wheel_torque = v->cfg.max_engine_torque_nm * torque_bell *
                               gear_ratio * v->cfg.final_drive * drive_input * 0.55f;

    /* Pass 1: Raycast each wheel & collect axle compressions */
    for (i = 0u; i < v->cfg.wheel_count; ++i) {
        const SageWheelConfig* wc = &v->cfg.wheels[i];
        SageWheelState* ws = &v->tel.wheels[i];
        float local_off_world[3];
        float ray_from[3], ray_to[3];
        float ray_len = wc->rest_length_m + wc->wheel_radius_m;
        SageRayHit hit;

        quat_rot(tf->rotation_xyzw, wc->attach_local_m, local_off_world);
        ray_from[0] = tf->position_m[0] + local_off_world[0];
        ray_from[1] = tf->position_m[1] + local_off_world[1];
        ray_from[2] = tf->position_m[2] + local_off_world[2];
        ray_to[0] = ray_from[0] - up[0] * ray_len;
        ray_to[1] = ray_from[1] - up[1] * ray_len;
        ray_to[2] = ray_from[2] - up[2] * ray_len;

        memcpy(ws->world_attach_m, ray_from, sizeof(float) * 3u);
        ws->steer_angle_rad = wc->steerable ? v->tel.steer_angle_rad : 0.0f;

        if (sage_phys_raycast_filtered(physics, ray_from, ray_to,
                                       v->cfg.ray_layer_mask, v->chassis, &hit) == SAGE_OK) {
            float hit_dist = hit.fraction * ray_len;
            float susp_len = clampf(hit_dist - wc->wheel_radius_m, 0.0f, wc->rest_length_m);
            ws->grounded = 1;
            ws->suspension_len_m = susp_len;
            ws->compression = clampf(1.0f - (susp_len / fmaxf(wc->rest_length_m, 0.05f)), 0.0f, 1.0f);
            memcpy(ws->world_contact_m, hit.point_m, sizeof(float) * 3u);
            memcpy(ws->world_normal, hit.normal, sizeof(float) * 3u);
            ws->hit_material_tag = hit.material_tag;
            ws->world_wheel_center_m[0] = ray_from[0] - up[0] * susp_len;
            ws->world_wheel_center_m[1] = ray_from[1] - up[1] * susp_len;
            ws->world_wheel_center_m[2] = ray_from[2] - up[2] * susp_len;
            grounded_count++;

            if (wc->axle_index >= 0 && wc->axle_index < 4) {
                int side = (wc->attach_local_m[0] >= 0.0f) ? 1 : 0;
                axle_comp[wc->axle_index][side] = ws->compression;
                axle_has[wc->axle_index][side] = 1;
            }
        } else {
            ws->grounded = 0;
            ws->suspension_len_m = wc->rest_length_m;
            ws->compression = 0.0f;
            ws->skid_intensity = 0.0f;
            ws->slip_angle_rad = 0.0f;
            ws->slip_ratio = 0.0f;
            ws->world_wheel_center_m[0] = ray_from[0] - up[0] * wc->rest_length_m;
            ws->world_wheel_center_m[1] = ray_from[1] - up[1] * wc->rest_length_m;
            ws->world_wheel_center_m[2] = ray_from[2] - up[2] * wc->rest_length_m;
            memcpy(ws->world_contact_m, ray_to, sizeof(float) * 3u);
            ws->world_normal[0] = up[0]; ws->world_normal[1] = up[1]; ws->world_normal[2] = up[2];
        }
    }

    /* Pass 2: Apply suspension, anti-roll, and Pacejka tire impulses at wheel contacts */
    for (i = 0u; i < v->cfg.wheel_count; ++i) {
        const SageWheelConfig* wc = &v->cfg.wheels[i];
        SageWheelState* ws = &v->tel.wheels[i];
        float comp_vel = (ws->compression - v->prev_compression[i]) / dt;
        v->prev_compression[i] = ws->compression;

        if (!ws->grounded) {
            ws->angular_vel_rps *= (1.0f - 1.5f * dt);
            ws->spin_angle_rad += ws->angular_vel_rps * dt;
            continue;
        }

        /* 1. Spring-damper + anti-roll normal load */
        float spring_f = wc->spring_stiffness * (ws->compression * wc->rest_length_m);
        float damper_f = wc->spring_damping * (comp_vel * wc->rest_length_m);
        float anti_roll_f = 0.0f;
        if (wc->axle_index >= 0 && wc->axle_index < 4 &&
            axle_has[wc->axle_index][0] && axle_has[wc->axle_index][1]) {
            int side = (wc->attach_local_m[0] >= 0.0f) ? 1 : 0;
            float diff = axle_comp[wc->axle_index][side] - axle_comp[wc->axle_index][1 - side];
            anti_roll_f = diff * v->cfg.anti_roll_stiffness;
        }
        float normal_force = clampf(spring_f + damper_f + anti_roll_f, 0.0f, v->cfg.chassis_mass_kg * 28.0f);

        /* 2. Wheel world velocity v_pt = lin_vel + ang_vel x r */
        float r_arm[3] = {
            ws->world_contact_m[0] - tf->position_m[0],
            ws->world_contact_m[1] - tf->position_m[1],
            ws->world_contact_m[2] - tf->position_m[2]
        };
        float wxr[3], pt_vel[3];
        cross3(ang_vel, r_arm, wxr);
        pt_vel[0] = lin_vel[0] + wxr[0];
        pt_vel[1] = lin_vel[1] + wxr[1];
        pt_vel[2] = lin_vel[2] + wxr[2];

        /* Steered wheel forward & right basis in chassis plane */
        float cs = cosf(ws->steer_angle_rad), sn = sinf(ws->steer_angle_rad);
        float w_fwd[3], w_right[3];
        w_fwd[0]   = fwd[0] * cs + right[0] * sn;
        w_fwd[1]   = fwd[1] * cs + right[1] * sn;
        w_fwd[2]   = fwd[2] * cs + right[2] * sn;
        w_right[0] = right[0] * cs - fwd[0] * sn;
        w_right[1] = right[1] * cs - fwd[1] * sn;
        w_right[2] = right[2] * cs - fwd[2] * sn;

        float v_long = dot3(pt_vel, w_fwd);
        float v_lat  = dot3(pt_vel, w_right);

        /* 3. Tire grip scaled by surface material + SageWeatherState wetness */
        float surf_mu = surface_grip_for_material(ws->hit_material_tag) * weather_fric;
        float peak_mu = v->cfg.tire_peak_grip * surf_mu;
        float drift_mu = v->cfg.tire_drift_grip * surf_mu;
        if (handbrake && wc->handbrake_wheel) {
            peak_mu *= 0.42f;
            drift_mu *= 0.48f;
        }

        /* Slip angle & lateral force (Pacejka) */
        float slip_angle = atan2f(v_lat, fabsf(v_long) + 1.8f);
        ws->slip_angle_rad = slip_angle;
        float lat_force = -pacejka_curve(slip_angle, peak_mu, drift_mu) * normal_force;
        /* Low-speed lateral damping so car rests without micro-sliding */
        if (fabsf(v_long) < 1.0f && fabsf(v_lat) < 0.8f) {
            lat_force = clampf(-v_lat * (v->cfg.chassis_mass_kg / (float)v->cfg.wheel_count) * 6.0f,
                               -peak_mu * normal_force, peak_mu * normal_force);
        }

        /* Longitudinal drive / brake / handbrake force */
        float long_force = 0.0f;
        if (wc->driven) {
            long_force += (total_wheel_torque / driven_count) / fmaxf(wc->wheel_radius_m, 0.1f);
        }
        float brake_effort = (v->tel.gear < 0) ? throttle : brake;
        if (handbrake && wc->handbrake_wheel) brake_effort = 1.0f;
        if (brake_effort > 0.01f && fabsf(v_long) > 0.08f) {
            long_force -= (v_long > 0.0f ? 1.0f : -1.0f) * brake_effort *
                          (v->cfg.max_brake_force_n / (float)v->cfg.wheel_count);
        } else if (fabsf(drive_input) < 0.05f) {
            /* Gentle rolling resistance */
            long_force -= v_long * 32.0f;
        }

        /* Combined friction ellipse clamp (produces realistic drift oversteer!) */
        float max_tire_f = peak_mu * normal_force;
        float horiz_mag = sqrtf(long_force * long_force + lat_force * lat_force);
        float slip_excess = 0.0f;
        if (horiz_mag > max_tire_f && horiz_mag > 1e-4f) {
            float s = max_tire_f / horiz_mag;
            slip_excess = clampf((horiz_mag - max_tire_f) / fmaxf(max_tire_f, 100.0f), 0.0f, 1.0f);
            long_force *= s;
            lat_force *= s;
        }

        /* Tire skid intensity for audio & visual feedback */
        ws->slip_ratio = clampf(slip_excess + (handbrake && wc->handbrake_wheel && fabsf(v_long) > 2.0f ? 0.85f : 0.0f),
                                0.0f, 1.0f);
        {
            float lat_skid = clampf((fabsf(slip_angle) - 0.18f) * 2.4f, 0.0f, 1.0f) *
                             clampf(v->tel.speed_mps / 6.0f, 0.0f, 1.0f);
            ws->skid_intensity = clampf(fmaxf(lat_skid, ws->slip_ratio), 0.0f, 1.0f);
            if (ws->skid_intensity > peak_skid) peak_skid = ws->skid_intensity;
        }

        /* Wheel spin visualization */
        ws->angular_vel_rps = (handbrake && wc->handbrake_wheel)
                                  ? 0.0f
                                  : (v_long / fmaxf(wc->wheel_radius_m, 0.1f));
        ws->spin_angle_rad += ws->angular_vel_rps * dt;

        /* Apply combined suspension + tire impulse slightly above contact to keep roll stable */
        {
            float impulse[3];
            float apply_pt[3] = {
                ws->world_attach_m[0] - up[0] * (ws->suspension_len_m * 0.45f),
                ws->world_attach_m[1] - up[1] * (ws->suspension_len_m * 0.45f),
                ws->world_attach_m[2] - up[2] * (ws->suspension_len_m * 0.45f)
            };
            impulse[0] = (ws->world_normal[0] * normal_force + w_fwd[0] * long_force + w_right[0] * lat_force) * dt;
            impulse[1] = (ws->world_normal[1] * normal_force + w_fwd[1] * long_force + w_right[1] * lat_force) * dt;
            impulse[2] = (ws->world_normal[2] * normal_force + w_fwd[2] * long_force + w_right[2] * lat_force) * dt;
            (void)sage_phys_body_apply_impulse_at_point(physics, v->chassis, impulse, apply_pt);
        }
    }

    /* Aerodynamic drag + speed-squared downforce */
    if (v->tel.speed_mps > 0.5f) {
        float sp2 = v->tel.speed_mps * v->tel.speed_mps;
        float drag_f = v->cfg.aero_drag * sp2;
        float down_f = v->cfg.aero_downforce * sp2;
        float inv_s = 1.0f / v->tel.speed_mps;
        float aero_imp[3] = {
            (-lin_vel[0] * inv_s * drag_f - up[0] * down_f) * dt,
            (-lin_vel[1] * inv_s * drag_f - up[1] * down_f) * dt,
            (-lin_vel[2] * inv_s * drag_f - up[2] * down_f) * dt
        };
        (void)sage_phys_body_apply_impulse(physics, v->chassis, aero_imp);
    }

    v->tel.grounded_wheels = grounded_count;
    v->tel.airborne = (grounded_count == 0) ? 1 : 0;
    v->tel.skid_intensity = lerpf(v->tel.skid_intensity, peak_skid, clampf(14.0f * dt, 0.0f, 1.0f));
    /* Decay camera shake smoothly, plus subtle high-speed & skid rumble */
    v->tel.camera_shake = fmaxf(0.0f, v->tel.camera_shake - 2.6f * dt);
    {
        float rumble = clampf(v->tel.skid_intensity * 0.18f + (v->tel.speed_mps > 22.0f ? 0.06f : 0.0f), 0.0f, 0.25f);
        if (rumble > v->tel.camera_shake) v->tel.camera_shake = lerpf(v->tel.camera_shake, rumble, 0.2f);
    }
    v->tel.impact_impulse_ns *= expf(-8.0f * dt);
}

const SageVehicleTelemetry* sage_vehicle_telemetry(const SageVehicle* vehicle) {
    return vehicle ? &vehicle->tel : NULL;
}

const SageVehicleConfig* sage_vehicle_config(const SageVehicle* vehicle) {
    return vehicle ? &vehicle->cfg : NULL;
}

SageEntity sage_vehicle_chassis_entity(const SageVehicle* vehicle) {
    return vehicle ? vehicle->chassis : SAGE_NULL_ENTITY;
}

void sage_vehicle_apply_audio(const SageVehicle* v,
                              SageAudioMixer* mixer,
                              SageAudioStem engine_stem,
                              SageAudioStem skid_stem,
                              SageAudioParameter rpm_param,
                              SageAudioParameter skid_param) {
    float eng_gain, skid_gain;
    if (!v || !mixer) return;
    eng_gain = clampf(0.22f + 0.52f * v->tel.rpm_norm + 0.16f * v->tel.throttle, 0.15f, 0.85f);
    skid_gain = clampf(v->tel.skid_intensity * 0.78f, 0.0f, 0.78f);

    if (engine_stem != 0u) (void)sage_audio_stem_fade(mixer, engine_stem, eng_gain, 0.08f);
    if (skid_stem != 0u)   (void)sage_audio_stem_fade(mixer, skid_stem, skid_gain, 0.06f);
    if (rpm_param != 0u)   (void)sage_audio_parameter_fade(mixer, rpm_param, v->tel.rpm_norm, 0.08f);
    if (skid_param != 0u)  (void)sage_audio_parameter_fade(mixer, skid_param, v->tel.skid_intensity, 0.06f);
}

void sage_vehicle_debug_draw(const SageVehicle* v, SageRender3D* r3d) {
    uint32_t i;
    const float col_ok[3]   = { 0.18f, 0.90f, 0.32f };
    const float col_skid[3] = { 0.98f, 0.32f, 0.18f };
    const float col_air[3]  = { 0.95f, 0.82f, 0.22f };

    if (!v || !r3d) return;
    for (i = 0u; i < v->cfg.wheel_count; ++i) {
        const SageWheelState* ws = &v->tel.wheels[i];
        const float* col = !ws->grounded ? col_air : (ws->skid_intensity > 0.25f ? col_skid : col_ok);
        sage_r3d_debug_line(r3d, ws->world_attach_m, ws->world_contact_m, col);
        if (ws->grounded) {
            float mn[3] = { ws->world_contact_m[0] - 0.12f, ws->world_contact_m[1] - 0.05f, ws->world_contact_m[2] - 0.12f };
            float mx[3] = { ws->world_contact_m[0] + 0.12f, ws->world_contact_m[1] + 0.05f, ws->world_contact_m[2] + 0.12f };
            sage_r3d_debug_aabb(r3d, mn, mx, col);
        }
    }
}
