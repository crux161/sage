/* Unit tests for sage_ecs frame pacing: delta clamping and render interpolation. */
#include "sage/sage_ecs.h"

#include <math.h>
#include <stdio.h>

static int failures = 0;

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #condition);                                           \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static int near(float a, float b) {
    return fabsf(a - b) < 1e-4f;
}

typedef struct MoveState {
    SageEntity entity;
    float velocity_mps;
    float last_frame_delta;
} MoveState;

static void move_fixed(SageWorld* world, const SageSystemContext* context, void* user_data) {
    MoveState* state = (MoveState*)user_data;
    SageTransformView view;
    uint32_t i;
    sage_ecs_transform_view(world, &view);
    for (i = 0; i < view.count; ++i) {
        if (view.entities[i] == state->entity)
            view.components[i].position_m[0] += state->velocity_mps * context->delta_seconds;
    }
}

static void record_input(SageWorld* world, const SageSystemContext* context, void* user_data) {
    (void)world;
    ((MoveState*)user_data)->last_frame_delta = context->delta_seconds;
}

static const SageTransform* find(const SageTransformView* view, SageEntity entity) {
    uint32_t i;
    for (i = 0; i < view->count; ++i) {
        if (view->entities[i] == entity) return &view->components[i];
    }
    return NULL;
}

static void test_delta_clamp(void) {
    SageWorldConfig config = sage_ecs_config_default();
    SageWorld* world;
    MoveState state = {0};

    config.fixed_step_seconds = 0.01f;
    config.max_fixed_steps_per_frame = 64;
    config.max_frame_delta_seconds = 0.05f;
    world = sage_ecs_world_create(&config);
    CHECK(world != NULL);
    CHECK(sage_ecs_system_register(world, SAGE_PHASE_INPUT, record_input, &state) == SAGE_OK);

    CHECK(sage_ecs_advance(world, 2.0f) == SAGE_OK);
    CHECK(near(state.last_frame_delta, 0.05f));
    CHECK(near(sage_ecs_last_frame_delta(world), 0.05f));
    CHECK(sage_ecs_last_fixed_steps(world) == 5u);

    CHECK(sage_ecs_advance(world, 0.02f) == SAGE_OK);
    CHECK(near(state.last_frame_delta, 0.02f));
    CHECK(sage_ecs_last_fixed_steps(world) == 2u);
    sage_ecs_world_destroy(world);

    /* Zero-initialized configs pick the documented 0.1 s default. */
    {
        SageWorldConfig zero = {0};
        world = sage_ecs_world_create(&zero);
        CHECK(world != NULL);
        CHECK(sage_ecs_advance(world, 10.0f) == SAGE_OK);
        CHECK(near(sage_ecs_last_frame_delta(world), 0.1f));
        sage_ecs_world_destroy(world);
    }
}

static void test_previous_snapshot(void) {
    SageWorldConfig config = sage_ecs_config_default();
    SageWorld* world;
    MoveState state = {0};
    SageTransform transform;
    SageTransformView current;
    SageTransformView previous;

    config.fixed_step_seconds = 0.1f;
    config.max_frame_delta_seconds = 1.0f;
    world = sage_ecs_world_create(&config);
    CHECK(world != NULL);
    state.entity = sage_ecs_entity_create(world);
    state.velocity_mps = 10.0f;
    sage_transform_identity(&transform);
    CHECK(sage_ecs_transform_set(world, state.entity, &transform) == SAGE_OK);
    CHECK(sage_ecs_system_register(world, SAGE_PHASE_FIXED_UPDATE, move_fixed, &state) ==
          SAGE_OK);

    /* New components start with previous == current. */
    CHECK(sage_ecs_transform_previous_view(world, &previous) == SAGE_OK);
    CHECK(previous.count == 1u);
    CHECK(near(previous.components[0].position_m[0], 0.0f));

    /* 0.15 s: one fixed step (0 -> 1 m) and alpha 0.5. */
    CHECK(sage_ecs_advance(world, 0.15f) == SAGE_OK);
    sage_ecs_transform_view(world, &current);
    sage_ecs_transform_previous_view(world, &previous);
    CHECK(near(current.components[0].position_m[0], 1.0f));
    CHECK(near(previous.components[0].position_m[0], 0.0f));
    CHECK(near(sage_ecs_interpolation(world), 0.5f));

    /* No fixed step this frame: snapshot is unchanged, alpha grows. */
    CHECK(sage_ecs_advance(world, 0.04f) == SAGE_OK);
    CHECK(sage_ecs_last_fixed_steps(world) == 0u);
    sage_ecs_transform_previous_view(world, &previous);
    CHECK(near(previous.components[0].position_m[0], 0.0f));
    CHECK(near(sage_ecs_interpolation(world), 0.9f));

    /* Two fixed steps: previous holds the pose before the final step. */
    CHECK(sage_ecs_advance(world, 0.11f) == SAGE_OK);
    CHECK(sage_ecs_last_fixed_steps(world) == 2u);
    sage_ecs_transform_view(world, &current);
    sage_ecs_transform_previous_view(world, &previous);
    CHECK(near(current.components[0].position_m[0], 3.0f));
    CHECK(near(previous.components[0].position_m[0], 2.0f));

    /* A set outside advance is a teleport and snaps the snapshot. */
    transform.position_m[0] = 50.0f;
    CHECK(sage_ecs_transform_set(world, state.entity, &transform) == SAGE_OK);
    sage_ecs_transform_previous_view(world, &previous);
    CHECK(near(previous.components[0].position_m[0], 50.0f));
    sage_ecs_world_destroy(world);
}

static void test_swap_remove_keeps_alignment(void) {
    SageWorld* world = sage_ecs_world_create(NULL);
    SageEntity entities[3];
    SageTransform transform;
    SageTransformView current;
    SageTransformView previous;
    int i;

    CHECK(world != NULL);
    sage_transform_identity(&transform);
    for (i = 0; i < 3; ++i) {
        entities[i] = sage_ecs_entity_create(world);
        transform.position_m[0] = (float)(i + 1);
        CHECK(sage_ecs_transform_set(world, entities[i], &transform) == SAGE_OK);
    }
    CHECK(sage_ecs_entity_destroy(world, entities[0]) == SAGE_OK);

    sage_ecs_transform_view(world, &current);
    sage_ecs_transform_previous_view(world, &previous);
    CHECK(current.count == 2u && previous.count == 2u);
    CHECK(previous.entities == current.entities);
    for (i = 0; i < (int)current.count; ++i) {
        CHECK(near(previous.components[i].position_m[0],
                   current.components[i].position_m[0]));
    }
    CHECK(find(&current, entities[2]) != NULL);
    CHECK(near(find(&previous, entities[2])->position_m[0], 3.0f));
    sage_ecs_world_destroy(world);
}

static void test_lerp(void) {
    SageTransform a;
    SageTransform b;
    SageTransform out;
    const float s = sqrtf(0.5f);

    sage_transform_identity(&a);
    sage_transform_identity(&b);
    b.position_m[0] = 2.0f;
    b.scale[1] = 3.0f;
    /* 90 degrees about Z, expressed with negative w (same rotation). */
    b.rotation_xyzw[2] = -s;
    b.rotation_xyzw[3] = -s;

    sage_transform_lerp(&a, &b, 0.5f, &out);
    CHECK(near(out.position_m[0], 1.0f));
    CHECK(near(out.scale[1], 2.0f));
    /* Shortest arc: 45 degrees about +Z with positive w. */
    CHECK(near(out.rotation_xyzw[2], sinf(0.3926991f)));
    CHECK(near(out.rotation_xyzw[3], cosf(0.3926991f)));

    sage_transform_lerp(&a, &b, 5.0f, &out);
    CHECK(near(out.position_m[0], 2.0f));
    sage_transform_lerp(&a, &b, -1.0f, &out);
    CHECK(near(out.position_m[0], 0.0f));
}

int main(void) {
    test_delta_clamp();
    test_previous_snapshot();
    test_swap_remove_keeps_alignment();
    test_lerp();
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("sage_ecs_test: all checks passed\n");
    return 0;
}
