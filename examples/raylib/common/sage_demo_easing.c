/* SAGE demo harness: easing wrappers over vendor/raylib/reasings.h. */
#include "sage_demo_easing.h"

#include <math.h>

#define REASINGS_STATIC_INLINE
#include "reasings.h"

typedef float (*EaseFn)(float t, float b, float c, float d);

static const struct {
    EaseFn fn;
    const char* name;
} kEases[SAGE_DEMO_EASE_COUNT] = {
    { EaseLinearNone, "linear" },
    { EaseSineIn, "sine-in" },       { EaseSineOut, "sine-out" },       { EaseSineInOut, "sine-in-out" },
    { EaseQuadIn, "quad-in" },       { EaseQuadOut, "quad-out" },       { EaseQuadInOut, "quad-in-out" },
    { EaseCubicIn, "cubic-in" },     { EaseCubicOut, "cubic-out" },     { EaseCubicInOut, "cubic-in-out" },
    { EaseExpoIn, "expo-in" },       { EaseExpoOut, "expo-out" },       { EaseExpoInOut, "expo-in-out" },
    { EaseCircIn, "circ-in" },       { EaseCircOut, "circ-out" },       { EaseCircInOut, "circ-in-out" },
    { EaseBackIn, "back-in" },       { EaseBackOut, "back-out" },       { EaseBackInOut, "back-in-out" },
    { EaseBounceIn, "bounce-in" },   { EaseBounceOut, "bounce-out" },   { EaseBounceInOut, "bounce-in-out" },
    { EaseElasticIn, "elastic-in" }, { EaseElasticOut, "elastic-out" }, { EaseElasticInOut, "elastic-in-out" },
};

float sage_demo_ease(SageDemoEase ease, float t) {
    if ((unsigned)ease >= (unsigned)SAGE_DEMO_EASE_COUNT) ease = SAGE_DEMO_EASE_LINEAR;
    if (!(t > 0.0f)) return 0.0f; /* also catches NaN */
    if (t >= 1.0f) return 1.0f;
    return kEases[ease].fn(t, 0.0f, 1.0f, 1.0f);
}

float sage_demo_ease_range(SageDemoEase ease, float t, float from, float to) {
    return from + (to - from) * sage_demo_ease(ease, t);
}

const char* sage_demo_ease_name(SageDemoEase ease) {
    if ((unsigned)ease >= (unsigned)SAGE_DEMO_EASE_COUNT) return "unknown";
    return kEases[ease].name;
}

float sage_demo_damp_factor(float half_life_s, float dt_s) {
    if (half_life_s <= 0.0f) return 1.0f;
    if (dt_s <= 0.0f) return 0.0f;
    return 1.0f - exp2f(-dt_s / half_life_s);
}
