/*
 * SAGE demo harness: damped camera rig over raylib's rcamera.h.
 *
 * rcamera.h / raymath.h are vendored unmodified in vendor/raylib and compiled
 * here in standalone mode only: rcamera supplies its own Vector3 / Matrix /
 * Camera3D types, so raymath's duplicates are suppressed with its RL_*_TYPE
 * guards, and raymath is used static-inline (no exported symbols). No raylib
 * type escapes this translation unit.
 */
#include "sage_demo_camera.h"

#include "sage_demo_easing.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

#define RCAMERA_STANDALONE
#define RCAMERA_IMPLEMENTATION
#define RAYMATH_STATIC_INLINE
#define RL_VECTOR2_TYPE
#define RL_VECTOR3_TYPE
#define RL_MATRIX_TYPE
#include "rcamera.h"

#define DEMO_CAM_PI 3.14159265358979323846f

/* ---- float[3] helpers --------------------------------------------------- */
static void v3_set(float o[3], const float a[3]) { o[0] = a[0]; o[1] = a[1]; o[2] = a[2]; }
static void v3_sub(float o[3], const float a[3], const float b[3]) {
    o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2];
}
static void v3_mad(float o[3], const float a[3], const float d[3], float s) {
    o[0] = a[0] + d[0] * s; o[1] = a[1] + d[1] * s; o[2] = a[2] + d[2] * s;
}
static void v3_lerp(float o[3], const float a[3], const float b[3], float t) {
    o[0] = a[0] + (b[0] - a[0]) * t; o[1] = a[1] + (b[1] - a[1]) * t; o[2] = a[2] + (b[2] - a[2]) * t;
}
static float v3_dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static float v3_len(const float a[3]) { return sqrtf(v3_dot(a, a)); }
static float v3_norm(float a[3]) {
    float l = v3_len(a);
    if (l > 1e-8f) { a[0] /= l; a[1] /= l; a[2] /= l; }
    return l;
}
/* Normalised lerp of two unit directions; falls back to `b` when they oppose. */
static void v3_nlerp(float o[3], const float a[3], const float b[3], float t) {
    if (v3_dot(a, b) < -0.999f) { v3_set(o, t < 0.5f ? a : b); return; }
    v3_lerp(o, a, b, t);
    v3_norm(o);
}

static Camera to_rl(const float pos[3], const float tgt[3], const float up[3], float fovy) {
    Camera c;
    c.position = (Vector3){ pos[0], pos[1], pos[2] };
    c.target = (Vector3){ tgt[0], tgt[1], tgt[2] };
    c.up = (Vector3){ up[0], up[1], up[2] };
    c.fovy = fovy;
    c.projection = CAMERA_PERSPECTIVE;
    return c;
}
static void from_rl(const Camera* c, float pos[3], float tgt[3], float up[3]) {
    pos[0] = c->position.x; pos[1] = c->position.y; pos[2] = c->position.z;
    tgt[0] = c->target.x; tgt[1] = c->target.y; tgt[2] = c->target.z;
    up[0] = c->up.x; up[1] = c->up.y; up[2] = c->up.z;
}

static void world_up(const SageDemoCamera* cam, float o[3]) {
    v3_set(o, cam->config.up);
    if (v3_norm(o) <= 1e-8f) { o[0] = 0.0f; o[1] = 1.0f; o[2] = 0.0f; }
}

/* Elevation (radians) of the camera above the target's horizon. */
static float orbit_elevation(const SageDemoCamera* cam, const Camera* c) {
    float off[3] = { c->position.x - c->target.x, c->position.y - c->target.y, c->position.z - c->target.z };
    float wu[3];
    if (v3_norm(off) <= 1e-8f) return 0.0f;
    world_up(cam, wu);
    float s = v3_dot(off, wu);
    if (s > 1.0f) s = 1.0f;
    if (s < -1.0f) s = -1.0f;
    return asinf(s);
}

/* ---- public API --------------------------------------------------------- */
SageDemoCameraConfig sage_demo_camera_config_default(void) {
    SageDemoCameraConfig c;
    memset(&c, 0, sizeof(c));
    c.position[1] = 1.5f; c.position[2] = 5.0f;
    c.up[1] = 1.0f;
    c.fov_y_degrees = 50.0f;
    c.mode = SAGE_DEMO_CAMERA_ORBITAL;
    c.allowed_modes = SAGE_DEMO_CAMERA_ALL_MODES;
    c.input_flags = SAGE_DEMO_CAMERA_INPUT_DEFAULT;
    c.move_speed = 5.4f;          /* rcamera CAMERA_MOVE_SPEED */
    c.look_sensitivity = 0.003f;  /* rcamera CAMERA_MOUSE_MOVE_SENSITIVITY */
    c.key_turn_speed = 1.6f;
    c.zoom_step = 0.12f;
    c.key_zoom_speed = 0.8f;
    c.min_distance = 0.5f;
    c.max_distance = 60.0f;
    c.min_elevation_deg = -80.0f;
    c.max_elevation_deg = 85.0f;
    c.damping_half_life_s = 0.06f;
    c.transition_seconds = 0.45f;
    c.cycle_key = SAGE_KEY_C;
    c.reset_key = SAGE_KEY_UNKNOWN;
    return c;
}

static void begin_transition(SageDemoCamera* cam) {
    v3_set(cam->from_position, cam->out_position);
    v3_set(cam->from_target, cam->out_target);
    v3_set(cam->from_up, cam->out_up);
    cam->transition_elapsed = 0.0f;
    cam->mode_age_s = 0.0f;
    cam->transition_duration = cam->config.transition_seconds > 0.0f ? cam->config.transition_seconds : 0.0f;
}

void sage_demo_camera_snap(SageDemoCamera* cam) {
    if (!cam) return;
    v3_set(cam->position, cam->goal_position);
    v3_set(cam->target, cam->goal_target);
    v3_set(cam->up, cam->goal_up);
    v3_set(cam->out_position, cam->position);
    v3_set(cam->out_target, cam->target);
    v3_set(cam->out_up, cam->up);
    cam->transition_duration = 0.0f;
}

void sage_demo_camera_init(SageDemoCamera* cam, const SageDemoCameraConfig* config) {
    if (!cam) return;
    memset(cam, 0, sizeof(*cam));
    cam->config = config ? *config : sage_demo_camera_config_default();
    if (cam->config.allowed_modes == 0u) cam->config.allowed_modes = SAGE_DEMO_CAMERA_ALL_MODES;
    if ((unsigned)cam->config.mode >= (unsigned)SAGE_DEMO_CAMERA_MODE_COUNT) cam->config.mode = SAGE_DEMO_CAMERA_ORBITAL;
    if (cam->config.fov_y_degrees <= 0.0f) cam->config.fov_y_degrees = 50.0f;
    cam->mode = cam->config.mode;
    v3_set(cam->goal_position, cam->config.position);
    v3_set(cam->goal_target, cam->config.target);
    world_up(cam, cam->goal_up);
    sage_demo_camera_snap(cam);
    cam->mode_age_s = 1e6f; /* no "mode changed" toast at start-up */
}

void sage_demo_camera_set_mode(SageDemoCamera* cam, SageDemoCameraMode mode) {
    if (!cam || (unsigned)mode >= (unsigned)SAGE_DEMO_CAMERA_MODE_COUNT || mode == cam->mode) return;
    begin_transition(cam);
    if (mode == SAGE_DEMO_CAMERA_ORBITAL) {
        /* Re-enter orbit around the configured focus, keeping the current eye point. */
        v3_set(cam->goal_target, cam->config.target);
        float off[3];
        v3_sub(off, cam->goal_position, cam->goal_target);
        float d = v3_norm(off);
        if (d < cam->config.min_distance || d > cam->config.max_distance || d <= 1e-6f) {
            if (d <= 1e-6f) { v3_sub(off, cam->config.position, cam->config.target); v3_norm(off); }
            d = d < cam->config.min_distance ? cam->config.min_distance : cam->config.max_distance;
            v3_mad(cam->goal_position, cam->goal_target, off, d);
        }
    }
    world_up(cam, cam->goal_up);
    cam->mode = mode;
    /* The eased blend carries the visual transition; restart damping from the new goal. */
    v3_set(cam->position, cam->goal_position);
    v3_set(cam->target, cam->goal_target);
    v3_set(cam->up, cam->goal_up);
}

SageDemoCameraMode sage_demo_camera_cycle_mode(SageDemoCamera* cam) {
    if (!cam) return SAGE_DEMO_CAMERA_ORBITAL;
    for (int i = 1; i <= (int)SAGE_DEMO_CAMERA_MODE_COUNT; ++i) {
        SageDemoCameraMode m = (SageDemoCameraMode)(((int)cam->mode + i) % (int)SAGE_DEMO_CAMERA_MODE_COUNT);
        if (cam->config.allowed_modes & SAGE_DEMO_CAMERA_MODE_BIT(m)) {
            sage_demo_camera_set_mode(cam, m);
            break;
        }
    }
    return cam->mode;
}

void sage_demo_camera_reset(SageDemoCamera* cam) {
    if (!cam) return;
    begin_transition(cam);
    cam->mode = cam->config.mode;
    v3_set(cam->goal_position, cam->config.position);
    v3_set(cam->goal_target, cam->config.target);
    world_up(cam, cam->goal_up);
    v3_set(cam->position, cam->goal_position);
    v3_set(cam->target, cam->goal_target);
    v3_set(cam->up, cam->goal_up);
}

void sage_demo_camera_set_target(SageDemoCamera* cam, const float target[3]) {
    if (!cam || !target) return;
    float delta[3];
    v3_sub(delta, target, cam->goal_target);
    v3_mad(cam->goal_position, cam->goal_position, delta, 1.0f);
    v3_set(cam->goal_target, target);
}

void sage_demo_camera_set_distance(SageDemoCamera* cam, float distance) {
    if (!cam) return;
    float off[3];
    v3_sub(off, cam->goal_position, cam->goal_target);
    if (v3_norm(off) <= 1e-6f) { off[0] = 0.0f; off[1] = 0.0f; off[2] = 1.0f; }
    if (distance < cam->config.min_distance) distance = cam->config.min_distance;
    if (distance > cam->config.max_distance) distance = cam->config.max_distance;
    v3_mad(cam->goal_position, cam->goal_target, off, distance);
}

static void update_orbital(SageDemoCamera* cam, const SageInput* in, float dt, int mouse_ok) {
    const SageDemoCameraConfig* cc = &cam->config;
    Camera c = to_rl(cam->goal_position, cam->goal_target, cam->goal_up, cc->fov_y_degrees);
    float yaw = cc->auto_orbit_speed * dt, pitch = 0.0f, wheel = 0.0f, key_zoom = 0.0f;
    if (in) {
        int drag = mouse_ok &&
                   (((cc->input_flags & SAGE_DEMO_CAMERA_INPUT_DRAG_LEFT) && in->mouse_down[SAGE_MOUSE_LEFT]) ||
                    ((cc->input_flags & SAGE_DEMO_CAMERA_INPUT_DRAG_RIGHT) && in->mouse_down[SAGE_MOUSE_RIGHT]));
        if (drag) {
            yaw -= in->mouse_dx * cc->look_sensitivity;
            pitch -= in->mouse_dy * cc->look_sensitivity;
        }
        if (cc->input_flags & SAGE_DEMO_CAMERA_INPUT_ARROWS) {
            float k = cc->key_turn_speed * dt;
            if (sage_input_key_down(in, SAGE_KEY_LEFT)) yaw += k;
            if (sage_input_key_down(in, SAGE_KEY_RIGHT)) yaw -= k;
            if (sage_input_key_down(in, SAGE_KEY_UP)) pitch += k;
            if (sage_input_key_down(in, SAGE_KEY_DOWN)) pitch -= k;
        }
        if (cc->input_flags & SAGE_DEMO_CAMERA_INPUT_WASD) {
            float k = cc->key_turn_speed * dt;
            if (sage_input_key_down(in, SAGE_KEY_A)) yaw += k;
            if (sage_input_key_down(in, SAGE_KEY_D)) yaw -= k;
            if (sage_input_key_down(in, SAGE_KEY_W)) pitch += k;
            if (sage_input_key_down(in, SAGE_KEY_S)) pitch -= k;
            if (sage_input_key_down(in, SAGE_KEY_Q)) key_zoom -= cc->key_zoom_speed * dt;
            if (sage_input_key_down(in, SAGE_KEY_E)) key_zoom += cc->key_zoom_speed * dt;
        }
        if (mouse_ok && (cc->input_flags & SAGE_DEMO_CAMERA_INPUT_WHEEL)) wheel = in->mouse_wheel;
    }
    if (yaw != 0.0f) CameraYaw(&c, yaw, true);
    if (pitch != 0.0f) {
        const Camera before = c;
        const float lo = cc->min_elevation_deg * DEMO_CAM_PI / 180.0f;
        const float hi = cc->max_elevation_deg * DEMO_CAM_PI / 180.0f;
        float e0 = orbit_elevation(cam, &c);
        CameraPitch(&c, pitch, true, true, false);
        float e1 = orbit_elevation(cam, &c);
        float lim = e1 < lo ? lo : (e1 > hi ? hi : e1);
        if (lim != e1) {
            c = before;
            float span = e1 - e0;
            float s = fabsf(span) > 1e-6f ? (lim - e0) / span : 0.0f;
            if (s > 0.0f) CameraPitch(&c, pitch * s, true, true, false);
        }
    }
    from_rl(&c, cam->goal_position, cam->goal_target, cam->goal_up);
    /* Zoom: scale the offset multiplicatively so each notch feels the same at any distance. */
    float off[3];
    v3_sub(off, cam->goal_position, cam->goal_target);
    float d = v3_norm(off);
    if (wheel != 0.0f) d *= powf(1.0f - cc->zoom_step, wheel);
    if (key_zoom != 0.0f) d *= expf(key_zoom);
    if (d < cc->min_distance) d = cc->min_distance;
    if (d > cc->max_distance) d = cc->max_distance;
    v3_mad(cam->goal_position, cam->goal_target, off, d);
    world_up(cam, cam->goal_up);
}

static void update_free(SageDemoCamera* cam, const SageInput* in, float dt, int mouse_ok, int first_person) {
    const SageDemoCameraConfig* cc = &cam->config;
    Camera c = to_rl(cam->goal_position, cam->goal_target, cam->goal_up, cc->fov_y_degrees);
    if (!in) return;
    float yaw = 0.0f, pitch = 0.0f;
    int drag = mouse_ok &&
               (((cc->input_flags & SAGE_DEMO_CAMERA_INPUT_DRAG_LEFT) && in->mouse_down[SAGE_MOUSE_LEFT]) ||
                ((cc->input_flags & SAGE_DEMO_CAMERA_INPUT_DRAG_RIGHT) && in->mouse_down[SAGE_MOUSE_RIGHT]));
    if (drag) {
        yaw -= in->mouse_dx * cc->look_sensitivity;
        pitch -= in->mouse_dy * cc->look_sensitivity;
    }
    if (cc->input_flags & SAGE_DEMO_CAMERA_INPUT_ARROWS) {
        float k = cc->key_turn_speed * dt;
        if (sage_input_key_down(in, SAGE_KEY_LEFT)) yaw += k;
        if (sage_input_key_down(in, SAGE_KEY_RIGHT)) yaw -= k;
        if (sage_input_key_down(in, SAGE_KEY_UP)) pitch += k;
        if (sage_input_key_down(in, SAGE_KEY_DOWN)) pitch -= k;
    }
    if (yaw != 0.0f) CameraYaw(&c, yaw, false);
    if (pitch != 0.0f) CameraPitch(&c, pitch, true, false, false);
    if (cc->input_flags & SAGE_DEMO_CAMERA_INPUT_WASD) {
        float step = cc->move_speed * dt * (sage_input_key_down(in, SAGE_KEY_LSHIFT) ? 3.0f : 1.0f);
        const bool plane = first_person ? true : false;
        if (sage_input_key_down(in, SAGE_KEY_W)) CameraMoveForward(&c, step, plane);
        if (sage_input_key_down(in, SAGE_KEY_S)) CameraMoveForward(&c, -step, plane);
        if (sage_input_key_down(in, SAGE_KEY_D)) CameraMoveRight(&c, step, plane);
        if (sage_input_key_down(in, SAGE_KEY_A)) CameraMoveRight(&c, -step, plane);
        if (!first_person) {
            if (sage_input_key_down(in, SAGE_KEY_E)) CameraMoveUp(&c, step);
            if (sage_input_key_down(in, SAGE_KEY_Q)) CameraMoveUp(&c, -step);
        }
    }
    if (mouse_ok && (cc->input_flags & SAGE_DEMO_CAMERA_INPUT_WHEEL) && in->mouse_wheel != 0.0f) {
        CameraMoveForward(&c, in->mouse_wheel * cc->move_speed * 0.25f, first_person ? true : false);
    }
    from_rl(&c, cam->goal_position, cam->goal_target, cam->goal_up);
    world_up(cam, cam->goal_up);
}

static void damp_toward_goal(SageDemoCamera* cam, float dt) {
    float a = sage_demo_damp_factor(cam->config.damping_half_life_s, dt);
    if (cam->mode == SAGE_DEMO_CAMERA_ORBITAL) {
        /* Chase the target linearly, but swing the offset on the sphere (direction
         * nlerp + length lerp) so damping never cuts through the subject. */
        float cur[3], goal[3];
        v3_sub(cur, cam->position, cam->target);
        v3_sub(goal, cam->goal_position, cam->goal_target);
        float lc = v3_norm(cur), lg = v3_norm(goal);
        if (lc <= 1e-6f) v3_set(cur, goal);
        v3_lerp(cam->target, cam->target, cam->goal_target, a);
        float dir[3];
        v3_nlerp(dir, cur, goal, a);
        v3_mad(cam->position, cam->target, dir, lc + (lg - lc) * a);
    } else {
        /* Chase the eye linearly and the view direction on the sphere. */
        float cur[3], goal[3];
        v3_sub(cur, cam->target, cam->position);
        v3_sub(goal, cam->goal_target, cam->goal_position);
        v3_norm(cur);
        float lg = v3_norm(goal);
        if (lg <= 1e-6f) lg = 1.0f;
        v3_lerp(cam->position, cam->position, cam->goal_position, a);
        float dir[3];
        v3_nlerp(dir, cur, goal, a);
        v3_mad(cam->target, cam->position, dir, lg);
    }
    v3_nlerp(cam->up, cam->up, cam->goal_up, a);
}

void sage_demo_camera_update(SageDemoCamera* cam, const SageInput* in, float dt, int pointer_captured) {
    if (!cam) return;
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 0.25f) dt = 0.25f; /* hitch guard: never integrate a stall */
    if (in) {
        if (cam->config.cycle_key != SAGE_KEY_UNKNOWN && sage_input_key_pressed(in, cam->config.cycle_key)) {
            sage_demo_camera_cycle_mode(cam);
        }
        if (cam->config.reset_key != SAGE_KEY_UNKNOWN && sage_input_key_pressed(in, cam->config.reset_key)) {
            sage_demo_camera_reset(cam);
        }
    }
    cam->mode_age_s += dt;
    const int mouse_ok = !pointer_captured;
    switch (cam->mode) {
    case SAGE_DEMO_CAMERA_FREE: update_free(cam, in, dt, mouse_ok, 0); break;
    case SAGE_DEMO_CAMERA_FIRST_PERSON: update_free(cam, in, dt, mouse_ok, 1); break;
    case SAGE_DEMO_CAMERA_ORBITAL:
    default: update_orbital(cam, in, dt, mouse_ok); break;
    }
    damp_toward_goal(cam, dt);

    if (cam->transition_duration > 0.0f) {
        cam->transition_elapsed += dt;
        float t = cam->transition_elapsed / cam->transition_duration;
        if (t >= 1.0f) {
            cam->transition_duration = 0.0f;
        } else {
            float k = sage_demo_ease(SAGE_DEMO_EASE_CUBIC_IN_OUT, t);
            v3_lerp(cam->out_position, cam->from_position, cam->position, k);
            v3_lerp(cam->out_target, cam->from_target, cam->target, k);
            v3_nlerp(cam->out_up, cam->from_up, cam->up, k);
            return;
        }
    }
    v3_set(cam->out_position, cam->position);
    v3_set(cam->out_target, cam->target);
    v3_set(cam->out_up, cam->up);
}

void sage_demo_camera_apply(const SageDemoCamera* cam, SageCamera3D* out) {
    if (!cam || !out) return;
    v3_set(out->position, cam->out_position);
    v3_set(out->target, cam->out_target);
    v3_set(out->up, cam->out_up);
    out->fov_y_degrees = cam->config.fov_y_degrees;
}

float sage_demo_camera_distance(const SageDemoCamera* cam) {
    if (!cam) return 0.0f;
    float off[3];
    v3_sub(off, cam->out_position, cam->out_target);
    return v3_len(off);
}

const char* sage_demo_camera_mode_name(SageDemoCameraMode mode) {
    switch (mode) {
    case SAGE_DEMO_CAMERA_ORBITAL: return "ORBITAL";
    case SAGE_DEMO_CAMERA_FREE: return "FREE";
    case SAGE_DEMO_CAMERA_FIRST_PERSON: return "FIRST-PERSON";
    default: return "UNKNOWN";
    }
}
