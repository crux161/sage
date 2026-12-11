/*
 * SAGE demo harness: damped camera rig (examples only).
 *
 * One-line ORBITAL / FREE / FIRST_PERSON cameras for every demo. Goal poses
 * are driven by raylib's rcamera.h (vendored unmodified, standalone mode,
 * private to sage_demo_camera.c); the rendered pose chases the goal with
 * frame-rate independent exponential damping, and mode switches / resets
 * blend with an eased transition. The result is written into a SageCamera3D,
 * leaving its clip planes and M23 lens fields alone.
 *
 *   SageDemoCameraConfig cc = sage_demo_camera_config_default();
 *   cc.position[2] = 6.0f;                   // look at the origin from +Z
 *   sage_demo_camera_init(&cam, &cc);
 *   ...each frame...
 *   sage_demo_camera_update(&cam, input, dt, gui_has_pointer);
 *   sage_demo_camera_apply(&cam, &camera3d);
 */
#ifndef SAGE_DEMO_CAMERA_H
#define SAGE_DEMO_CAMERA_H

#include <stdint.h>

#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum SageDemoCameraMode {
    SAGE_DEMO_CAMERA_ORBITAL = 0,     /* rotate / zoom around a fixed target */
    SAGE_DEMO_CAMERA_FREE = 1,        /* 6-DOF fly camera */
    SAGE_DEMO_CAMERA_FIRST_PERSON = 2, /* walk in the ground plane, world-up locked */
    SAGE_DEMO_CAMERA_MODE_COUNT = 3
} SageDemoCameraMode;

#define SAGE_DEMO_CAMERA_MODE_BIT(m) (1u << (uint32_t)(m))
#define SAGE_DEMO_CAMERA_ALL_MODES 0x7u

/* Input bindings the rig listens to (bitmask). */
enum {
    SAGE_DEMO_CAMERA_INPUT_DRAG_LEFT = 1u << 0,  /* left-drag orbits / looks */
    SAGE_DEMO_CAMERA_INPUT_DRAG_RIGHT = 1u << 1, /* right-drag orbits / looks */
    SAGE_DEMO_CAMERA_INPUT_WHEEL = 1u << 2,      /* wheel zooms (orbital) / dollies (free) */
    SAGE_DEMO_CAMERA_INPUT_ARROWS = 1u << 3,     /* arrows orbit / look */
    SAGE_DEMO_CAMERA_INPUT_WASD = 1u << 4,       /* orbital: A/D yaw, W/S pitch, Q/E zoom in / out;
                                                    free / first person: WASD move, Q/E down / up, LShift x3 */
    SAGE_DEMO_CAMERA_INPUT_DEFAULT = 0x1Fu
};

typedef struct SageDemoCameraConfig {
    float position[3];
    float target[3];
    float up[3];
    float fov_y_degrees;
    SageDemoCameraMode mode;
    uint32_t allowed_modes;     /* SAGE_DEMO_CAMERA_MODE_BIT mask cycled by cycle_key (0 = all) */
    uint32_t input_flags;       /* SAGE_DEMO_CAMERA_INPUT_* */
    float move_speed;           /* units/s in FREE / FIRST_PERSON (x3 with LShift) */
    float look_sensitivity;     /* radians per mouse pixel */
    float key_turn_speed;       /* radians/s for arrow keys */
    float zoom_step;            /* fraction of orbit distance per wheel notch */
    float key_zoom_speed;       /* Q/E orbital zoom: e-folds of distance per second */
    float min_distance;         /* orbital distance clamp */
    float max_distance;
    float min_elevation_deg;    /* orbital elevation clamp, degrees above the target's horizon */
    float max_elevation_deg;
    float auto_orbit_speed;     /* radians/s idle spin in ORBITAL (0 = off) */
    float damping_half_life_s;  /* goal chase half-life (0 = undamped) */
    float transition_seconds;   /* eased blend for mode switches and resets (0 = cut) */
    SageKey cycle_key;          /* cycles allowed modes (SAGE_KEY_UNKNOWN = none) */
    SageKey reset_key;          /* eases back to the configured pose (SAGE_KEY_UNKNOWN = none) */
} SageDemoCameraConfig;

typedef struct SageDemoCamera {
    SageDemoCameraConfig config;
    SageDemoCameraMode mode;
    float goal_position[3], goal_target[3], goal_up[3]; /* where input says to be */
    float position[3], target[3], up[3];                /* damped chase of the goal */
    float out_position[3], out_target[3], out_up[3];    /* after the transition blend */
    float from_position[3], from_target[3], from_up[3];
    float transition_elapsed;
    float transition_duration;                          /* 0 = no blend in flight */
    float mode_age_s;                                   /* seconds since the last mode switch / reset */
} SageDemoCamera;

SageDemoCameraConfig sage_demo_camera_config_default(void);
void sage_demo_camera_init(SageDemoCamera* cam, const SageDemoCameraConfig* config);

/* Reads mouse / wheel / keys from `input` (may be NULL). `pointer_captured`
 * suppresses mouse and wheel (e.g. while the pointer is over a GUI panel). */
void sage_demo_camera_update(SageDemoCamera* cam, const SageInput* input, float dt_s, int pointer_captured);

void sage_demo_camera_set_mode(SageDemoCamera* cam, SageDemoCameraMode mode);
SageDemoCameraMode sage_demo_camera_cycle_mode(SageDemoCamera* cam);
/* Eases back to config.position / target / up in config.mode. */
void sage_demo_camera_reset(SageDemoCamera* cam);
/* Moves the orbit target (and the camera with it, keeping the offset). */
void sage_demo_camera_set_target(SageDemoCamera* cam, const float target[3]);
/* Sets the goal distance from the target (clamped to min/max_distance); damped. */
void sage_demo_camera_set_distance(SageDemoCamera* cam, float distance);
/* Jumps the rendered pose to the goal, cancelling damping and any blend. */
void sage_demo_camera_snap(SageDemoCamera* cam);

/* Writes position / target / up / fov; other SageCamera3D fields are untouched. */
void sage_demo_camera_apply(const SageDemoCamera* cam, SageCamera3D* out);
float sage_demo_camera_distance(const SageDemoCamera* cam);
const char* sage_demo_camera_mode_name(SageDemoCameraMode mode);

#ifdef __cplusplus
}
#endif

#endif /* SAGE_DEMO_CAMERA_H */
