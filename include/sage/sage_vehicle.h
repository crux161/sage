/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M6 Raycast Vehicle System (sage_vehicle, pure C99).
 *
 * Features:
 *   - Multi-wheel raycast spring-damper suspension with anti-roll bars
 *   - Pacejka-style slip-angle & longitudinal slip tire curves (drifting + handbrake)
 *   - Multi-gear automatic drivetrain (Reverse + 6 forward gears, RPM & torque curve)
 *   - Surface material grip table modulated by live SageWeatherState wetness
 *   - Engine & tire-skid telemetry exported to sage_audio and camera shake
 *   - Deterministic input-stream struct for bit-exact replay testing
 */
#ifndef SAGE_VEHICLE_H
#define SAGE_VEHICLE_H

#include <stdint.h>

#include "sage_audio.h"
#include "sage_ecs.h"
#include "sage_phys.h"
#include "sage_render3d.h"
#include "sage_sky.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_VEHICLE_MAX_WHEELS 8u
#define SAGE_VEHICLE_NUM_GEARS 6u

/* Standard surface material tags for vehicle tire grip lookup. */
#define SAGE_SURFACE_ASPHALT 1u
#define SAGE_SURFACE_DIRT    2u
#define SAGE_SURFACE_GRAVEL  3u
#define SAGE_SURFACE_ICE     4u
#define SAGE_SURFACE_RAMP    5u

typedef struct SageWheelConfig {
    float attach_local_m[3]; /* Local chassis offset of suspension mount */
    float rest_length_m;     /* Unloaded suspension spring length */
    float wheel_radius_m;    /* Tire radius */
    float spring_stiffness;  /* N/m */
    float spring_damping;    /* N*s/m */
    int32_t steerable;       /* 1 = front steering wheel */
    int32_t driven;          /* 1 = receives engine torque */
    int32_t handbrake_wheel; /* 1 = locked by handbrake */
    int32_t axle_index;      /* 0 = front, 1 = rear (for anti-roll bar) */
} SageWheelConfig;

typedef struct SageVehicleConfig {
    uint32_t wheel_count;
    SageWheelConfig wheels[SAGE_VEHICLE_MAX_WHEELS];
    float chassis_mass_kg;       /* Default 1350 kg */
    float max_steer_angle_rad;   /* Default 0.52 rad (~30 deg) */
    float max_engine_torque_nm;  /* Default 460 Nm */
    float max_brake_force_n;     /* Default 12500 N */
    float anti_roll_stiffness;   /* Default 6500 N/m */
    float tire_peak_grip;        /* Base dry lateral/longitudinal grip mu, default 1.25 */
    float tire_drift_grip;       /* Post-peak slide grip mu, default 0.78 */
    float aero_drag;             /* Default 0.34 */
    float aero_downforce;        /* Default 1.4 */
    float gear_ratios[SAGE_VEHICLE_NUM_GEARS];
    float reverse_ratio;
    float final_drive;
    float idle_rpm;
    float redline_rpm;
    uint32_t ray_layer_mask;     /* Default SAGE_PHYS_MASK_ALL */
} SageVehicleConfig;

/* Deterministic per-fixed-step driver input (suitable for replay streams). */
typedef struct SageVehicleInput {
    float throttle;  /* [0, 1] */
    float brake;     /* [0, 1] */
    float steer;     /* [-1 = left, +1 = right] */
    int32_t handbrake; /* 0 or 1 */
} SageVehicleInput;

typedef struct SageWheelState {
    int32_t grounded;
    float compression;        /* [0, 1] */
    float suspension_len_m;
    float steer_angle_rad;
    float spin_angle_rad;
    float angular_vel_rps;
    float slip_angle_rad;
    float slip_ratio;
    float skid_intensity;     /* [0, 1] */
    float world_attach_m[3];
    float world_contact_m[3];
    float world_normal[3];
    float world_wheel_center_m[3];
    uint32_t hit_material_tag;
} SageWheelState;

typedef struct SageVehicleTelemetry {
    float speed_mps;
    float speed_kmh;
    float forward_speed_mps;
    float lateral_speed_mps;
    float rpm;
    float rpm_norm;            /* [0, 1] between idle and redline */
    int32_t gear;              /* -1 = R, 1..6 = forward */
    float throttle;
    float brake;
    float steer_angle_rad;
    int32_t handbrake;
    float skid_intensity;      /* [0, 1] peak wheel skid for tire audio */
    float impact_impulse_ns;   /* Latest chassis impact for audio & shake */
    float camera_shake;        /* [0, 1] smoothed camera shake envelope */
    int32_t grounded_wheels;
    int32_t airborne;
    float active_friction_scale; /* Weather + surface multiplier */
    SageWheelState wheels[SAGE_VEHICLE_MAX_WHEELS];
} SageVehicleTelemetry;

typedef struct SageVehicle SageVehicle;

/* Default 4-wheel sports-rally config (chassis ~ 1.8m x 0.75m x 4.2m). */
SageVehicleConfig sage_vehicle_config_default(void);

/* Creates a vehicle controller bound to an existing dynamic ECS chassis entity. */
SageVehicle* sage_vehicle_create(SageEntity chassis_entity,
                                 const SageVehicleConfig* config,
                                 const SageAllocator* allocator);
void sage_vehicle_destroy(SageVehicle* vehicle);

/*
 * Steps suspension raycasts, Pacejka tire forces, drivetrain, wet-surface
 * friction, and camera shake. Call once per fixed physics step (e.g. 60 Hz).
 * `sky` is optional (NULL -> dry default).
 */
void sage_vehicle_step(SageVehicle* vehicle,
                       SageWorld* world,
                       SagePhysicsWorld* physics,
                       const SageSky* sky,
                       const SageVehicleInput* input,
                       float dt_seconds);

/* Feeds a chassis collision impulse (N*s) into camera shake & impact telemetry. */
void sage_vehicle_notify_impact(SageVehicle* vehicle, float impulse_ns);

const SageVehicleTelemetry* sage_vehicle_telemetry(const SageVehicle* vehicle);
const SageVehicleConfig* sage_vehicle_config(const SageVehicle* vehicle);
SageEntity sage_vehicle_chassis_entity(const SageVehicle* vehicle);

/* Exports engine RPM & tire skid telemetry to sage_audio stems & parameters. */
void sage_vehicle_apply_audio(const SageVehicle* vehicle,
                              SageAudioMixer* mixer,
                              SageAudioStem engine_stem,
                              SageAudioStem skid_stem,
                              SageAudioParameter rpm_param,
                              SageAudioParameter skid_param);

/* Draws 3D suspension rays, wheel contacts, and slip vectors via sage_render3d. */
void sage_vehicle_debug_draw(const SageVehicle* vehicle, SageRender3D* r3d);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_VEHICLE_H */
