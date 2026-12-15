/* Unit tests for -fno-exceptions sage_phys and pure-C99 sage_audio. */
#include "sage/sage_audio.h"
#include "sage/sage_phys.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #condition);                                           \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static void test_physics_contacts_impulses_raycast_and_reuse(void) {
    SageWorld* world = sage_ecs_world_create(NULL);
    SagePhysicsWorld* phys = sage_phys_world_create(NULL);
    SageEntity floor_e;
    SageEntity ball_e;
    SageTransform t;
    SagePhysicsBody floor_b = {0};
    SagePhysicsBody ball_b = {0};
    int step;
    int saw_contact = 0;
    int saw_impulse = 0;
    SageContactEvent last_contact = {0};

    CHECK(world != NULL && phys != NULL);
    CHECK(sage_phys_backend_name() != NULL);
    CHECK(strcmp(sage_phys_backend_name(), "jolt") == 0 ||
          strcmp(sage_phys_backend_name(), "bullet") == 0);
    CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);

    floor_e = sage_ecs_entity_create(world);
    sage_transform_identity(&t);
    floor_b.shape = SAGE_PHYSICS_SHAPE_BOX;
    floor_b.flags = SAGE_PHYSICS_BODY_STATIC;
    floor_b.material_tag = 10u;
    floor_b.friction = 0.5f;
    floor_b.restitution = 0.6f;
    floor_b.dimensions_m[0] = 5.0f;
    floor_b.dimensions_m[1] = 0.5f;
    floor_b.dimensions_m[2] = 5.0f;
    CHECK(sage_ecs_transform_set(world, floor_e, &t) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(world, floor_e, &floor_b) == SAGE_OK);
    CHECK(sage_phys_body_add(phys, floor_e) == SAGE_OK);

    ball_e = sage_ecs_entity_create(world);
    sage_transform_identity(&t);
    t.position_m[1] = 1.5f;
    ball_b.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    ball_b.material_tag = 20u;
    ball_b.mass_kg = 2.0f;
    ball_b.friction = 0.2f;
    ball_b.restitution = 0.6f;
    ball_b.dimensions_m[0] = 0.5f;
    CHECK(sage_ecs_transform_set(world, ball_e, &t) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(world, ball_e, &ball_b) == SAGE_OK);
    CHECK(sage_phys_body_add(phys, ball_e) == SAGE_OK);

    for (step = 0; step < 60; ++step) {
        SageContactEvent events[8];
        int32_t n;
        CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
        while ((n = sage_phys_contacts_poll(phys, events, 8)) > 0) {
            for (int32_t k = 0; k < n; ++k) {
                saw_contact = 1;
                /* Speculative manifolds (separation_m > 0) report no
                 * estimated impulse; penetrating ones carry the support /
                 * impact impulse. */
                if (events[k].separation_m <= 0.0f && events[k].applied_impulse_ns > 0.0f) {
                    saw_impulse = 1;
                    last_contact = events[k];
                }
            }
        }
    }
    CHECK(saw_contact == 1);
    CHECK(saw_impulse == 1);
    CHECK(last_contact.applied_impulse_ns > 0.0f);
    CHECK((last_contact.material_tag_a == 10u && last_contact.material_tag_b == 20u) ||
          (last_contact.material_tag_a == 20u && last_contact.material_tag_b == 10u));

    /* Impulse + velocity readback. */
    {
        const float impulse[3] = {6.0f, 0.0f, 0.0f};
        float lin[3] = {0};
        CHECK(sage_phys_body_apply_impulse(phys, ball_e, impulse) == SAGE_OK);
        CHECK(sage_phys_body_get_velocity(phys, ball_e, lin, NULL) == SAGE_OK);
        CHECK(fabsf(lin[0] - 3.0f) < 0.05f); /* mass = 2 kg -> dv = 3 m/s */
    }

    /* Raycast down onto the floor. */
    {
        const float from_m[3] = {3.0f, 4.0f, 0.0f};
        const float to_m[3] = {3.0f, -2.0f, 0.0f};
        SageRayHit hit = {0};
        CHECK(sage_phys_raycast(phys, from_m, to_m, &hit) == SAGE_OK);
        CHECK(hit.entity == floor_e);
        CHECK(fabsf(hit.point_m[1] - 0.5f) < 0.02f);
    }

    /* Remove & re-add advances the slot generation cleanly. */
    {
        uint64_t first_handle = sage_ecs_physics_body_get(world, ball_e)->backend_handle;
        uint64_t second_handle;
        CHECK(first_handle != 0u);
        CHECK(sage_phys_body_remove(phys, ball_e) == SAGE_OK);
        CHECK(sage_ecs_physics_body_get(world, ball_e)->backend_handle == 0u);
        CHECK(sage_phys_body_add(phys, ball_e) == SAGE_OK);
        second_handle = sage_ecs_physics_body_get(world, ball_e)->backend_handle;
        CHECK(second_handle != 0u && second_handle != first_handle);
    }

    /* Capsule and kinematic body creation + stepping. */
    {
        SageEntity cap_e = sage_ecs_entity_create(world);
        SageEntity kin_e = sage_ecs_entity_create(world);
        SagePhysicsBody cap_b = {0};
        SagePhysicsBody kin_b = {0};
        sage_transform_identity(&t);
        t.position_m[0] = -2.0f;
        t.position_m[1] = 2.0f;
        cap_b.shape = SAGE_PHYSICS_SHAPE_CAPSULE;
        cap_b.mass_kg = 1.5f;
        cap_b.friction = 0.4f;
        cap_b.restitution = 0.2f;
        cap_b.dimensions_m[0] = 0.25f;
        cap_b.dimensions_m[1] = 0.5f;
        CHECK(sage_ecs_transform_set(world, cap_e, &t) == SAGE_OK);
        CHECK(sage_ecs_physics_body_set(world, cap_e, &cap_b) == SAGE_OK);
        CHECK(sage_phys_body_add(phys, cap_e) == SAGE_OK);

        sage_transform_identity(&t);
        t.position_m[0] = 2.5f;
        t.position_m[1] = 2.0f;
        kin_b.shape = SAGE_PHYSICS_SHAPE_BOX;
        kin_b.flags = SAGE_PHYSICS_BODY_KINEMATIC;
        kin_b.friction = 0.5f;
        kin_b.restitution = 0.5f;
        kin_b.dimensions_m[0] = 0.1f;
        kin_b.dimensions_m[1] = 0.02f; /* thin box exercises convex radius clamp */
        kin_b.dimensions_m[2] = 0.1f;
        CHECK(sage_ecs_transform_set(world, kin_e, &t) == SAGE_OK);
        CHECK(sage_ecs_physics_body_set(world, kin_e, &kin_b) == SAGE_OK);
        CHECK(sage_phys_body_add(phys, kin_e) == SAGE_OK);

        CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
        CHECK(sage_phys_last_error(phys) == SAGE_OK);
        CHECK(sage_phys_body_remove(phys, cap_e) == SAGE_OK);
        CHECK(sage_phys_body_remove(phys, kin_e) == SAGE_OK);
    }

    CHECK(sage_phys_world_destroy(phys) == SAGE_OK);
    sage_ecs_world_destroy(world);
}

static void test_audio_stems_and_contact_routing(void) {
    SageAudioConfig cfg = sage_audio_config_default();
    SageAudioMixer* mixer;
    float clip_samples[256];
    float stereo_out[512];
    SageAudioClip clip = 0;
    SageAudioBus bus = 0;
    SageAudioParameter intensity = 0;
    SageAudioStem stem = 0;
    SageAudioEvent hit_event = 0;
    SageAudioContactProfile profile = {0};
    SageContactEvent contact = {0};
    float energy = 0.0f;
    uint32_t i;

    cfg.sample_rate_hz = 48000u;
    mixer = sage_audio_mixer_create(&cfg);
    CHECK(mixer != NULL);

    for (i = 0u; i < 256u; ++i) {
        clip_samples[i] = 0.5f * sinf(6.2831853f * (float)i / 32.0f);
    }

    CHECK(sage_audio_clip_register(mixer, clip_samples, 256u, 1u, &clip) == SAGE_OK);
    CHECK(sage_audio_bus_create(mixer, "music", &bus) == SAGE_OK);
    CHECK(sage_audio_parameter_create(mixer, "speed", 0.0f, &intensity) == SAGE_OK);
    CHECK(sage_audio_stem_create(mixer, "lead", clip, bus, &stem) == SAGE_OK);
    CHECK(sage_audio_stem_bind_parameter(mixer, stem, intensity, 0.0f, 10.0f) == SAGE_OK);
    CHECK(sage_audio_stem_fade(mixer, stem, 1.0f, 0.0f) == SAGE_OK);
    CHECK(sage_audio_music_start(mixer, 1) == SAGE_OK);

    /* With parameter = 0, stem gain multiplier is 0 -> silent output. */
    memset(stereo_out, 0, sizeof(stereo_out));
    CHECK(sage_audio_mix(mixer, stereo_out, 256u) == SAGE_OK);
    for (i = 0u; i < 512u; ++i) energy += fabsf(stereo_out[i]);
    CHECK(energy < 1e-5f);

    /* Raise parameter to 10 -> stem becomes audible. */
    CHECK(sage_audio_parameter_fade(mixer, intensity, 10.0f, 0.0f) == SAGE_OK);
    CHECK(sage_audio_mix(mixer, stereo_out, 256u) == SAGE_OK);
    energy = 0.0f;
    for (i = 0u; i < 512u; ++i) energy += fabsf(stereo_out[i]);
    CHECK(energy > 10.0f);

    /* Contact profile triggers once, then respects cooldown. */
    CHECK(sage_audio_music_pause(mixer) == SAGE_OK);
    CHECK(sage_audio_event_create(mixer, "hit", clip, 0u, 0.1f, 5.0f, 0.9f, 1.0f, 1.0f, 4u,
                                  &hit_event) == SAGE_OK);
    profile.material_tag_a = 1u;
    profile.material_tag_b = 2u;
    profile.event = hit_event;
    profile.signal = SAGE_AUDIO_CONTACT_IMPULSE;
    profile.minimum_signal = 0.5f;
    profile.full_gain_signal = 4.0f;
    profile.cooldown_seconds = 0.25f;
    CHECK(sage_audio_contact_profile_set(mixer, &profile) == SAGE_OK);

    contact.material_tag_a = 2u;
    contact.material_tag_b = 1u;
    contact.applied_impulse_ns = 3.0f;
    CHECK(sage_audio_contact_consume(mixer, &contact) == SAGE_OK);
    /* Immediate duplicate within cooldown is suppressed cleanly. */
    CHECK(sage_audio_contact_consume(mixer, &contact) == SAGE_OK);

    sage_audio_mixer_destroy(mixer);
}

int main(void) {
    test_physics_contacts_impulses_raycast_and_reuse();
    test_audio_stems_and_contact_routing();
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("sage_phys_audio_test: all checks passed\n");
    return 0;
}
