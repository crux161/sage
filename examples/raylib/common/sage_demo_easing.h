/*
 * SAGE demo harness: easing curves (examples only).
 *
 * Normalised wrappers over raylib's reasings.h (Robert Penner's equations,
 * vendored unmodified in vendor/raylib). Used for HUD transitions and
 * camera-rig blends; the same curve set is the candidate vocabulary for
 * sage_seq keyframe interpolation (see ROADMAP "Shared demo harness").
 */
#ifndef SAGE_DEMO_EASING_H
#define SAGE_DEMO_EASING_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum SageDemoEase {
    SAGE_DEMO_EASE_LINEAR = 0,
    SAGE_DEMO_EASE_SINE_IN,
    SAGE_DEMO_EASE_SINE_OUT,
    SAGE_DEMO_EASE_SINE_IN_OUT,
    SAGE_DEMO_EASE_QUAD_IN,
    SAGE_DEMO_EASE_QUAD_OUT,
    SAGE_DEMO_EASE_QUAD_IN_OUT,
    SAGE_DEMO_EASE_CUBIC_IN,
    SAGE_DEMO_EASE_CUBIC_OUT,
    SAGE_DEMO_EASE_CUBIC_IN_OUT,
    SAGE_DEMO_EASE_EXPO_IN,
    SAGE_DEMO_EASE_EXPO_OUT,
    SAGE_DEMO_EASE_EXPO_IN_OUT,
    SAGE_DEMO_EASE_CIRC_IN,
    SAGE_DEMO_EASE_CIRC_OUT,
    SAGE_DEMO_EASE_CIRC_IN_OUT,
    SAGE_DEMO_EASE_BACK_IN,
    SAGE_DEMO_EASE_BACK_OUT,
    SAGE_DEMO_EASE_BACK_IN_OUT,
    SAGE_DEMO_EASE_BOUNCE_IN,
    SAGE_DEMO_EASE_BOUNCE_OUT,
    SAGE_DEMO_EASE_BOUNCE_IN_OUT,
    SAGE_DEMO_EASE_ELASTIC_IN,
    SAGE_DEMO_EASE_ELASTIC_OUT,
    SAGE_DEMO_EASE_ELASTIC_IN_OUT,
    SAGE_DEMO_EASE_COUNT
} SageDemoEase;

/* Maps t in [0,1] (clamped) through the curve; returns 0 at t=0 and 1 at t=1
 * (back/elastic overshoot in between). */
float sage_demo_ease(SageDemoEase ease, float t);
/* from + (to - from) * sage_demo_ease(ease, t). */
float sage_demo_ease_range(SageDemoEase ease, float t, float from, float to);
const char* sage_demo_ease_name(SageDemoEase ease);

/* Frame-rate independent exponential smoothing factor: the fraction of the
 * remaining distance to cover this frame so that half of it is gone after
 * `half_life_s`. 1 when half_life_s <= 0 (undamped). */
float sage_demo_damp_factor(float half_life_s, float dt_s);

#ifdef __cplusplus
}
#endif

#endif /* SAGE_DEMO_EASING_H */
