/*
 * Shared demo harness gate (examples/raylib/common): damped rcamera modes, easing
 * curves, sage_ui immediate draws and raygui clicking on the CPU Ink raster.
 * Headless: no window, no GPU.
 */
#include "sage_demo.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

#define CHECK_NEAR(a, b, eps) CHECK(fabsf((float)(a) - (float)(b)) <= (float)(eps))

static float dist3(const float a[3], const float b[3]) {
    float d[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
    return sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
}

static void press_key(SageInput* in, SageKey k) {
    sage_input_begin_frame(in);
    sage_input_feed_key(in, k, 1);
}
static void release_all(SageInput* in) {
    sage_input_begin_frame(in);
    for (int k = 0; k < SAGE_KEY_COUNT; ++k) {
        if (in->key_down[k]) sage_input_feed_key(in, (SageKey)k, 0);
    }
    sage_input_begin_frame(in);
}
static void settle(SageDemoCamera* cam, int frames) {
    for (int i = 0; i < frames; ++i) sage_demo_camera_update(cam, NULL, 1.0f / 60.0f, 0);
}

static SageDemoCameraConfig orbit_config(void) {
    SageDemoCameraConfig cc = sage_demo_camera_config_default();
    cc.position[0] = 0.0f; cc.position[1] = 0.0f; cc.position[2] = 5.0f;
    cc.target[0] = cc.target[1] = cc.target[2] = 0.0f;
    return cc;
}

static void test_easing(void) {
    for (int e = 0; e < (int)SAGE_DEMO_EASE_COUNT; ++e) {
        CHECK_NEAR(sage_demo_ease((SageDemoEase)e, 0.0f), 0.0f, 1e-5f);
        CHECK_NEAR(sage_demo_ease((SageDemoEase)e, 1.0f), 1.0f, 1e-5f);
        CHECK(strcmp(sage_demo_ease_name((SageDemoEase)e), "unknown") != 0);
    }
    CHECK_NEAR(sage_demo_ease(SAGE_DEMO_EASE_CUBIC_IN_OUT, 0.5f), 0.5f, 1e-5f);
    CHECK(sage_demo_ease(SAGE_DEMO_EASE_CUBIC_IN, 0.25f) < 0.25f);
    CHECK(sage_demo_ease(SAGE_DEMO_EASE_CUBIC_OUT, 0.25f) > 0.25f);
    CHECK(sage_demo_ease(SAGE_DEMO_EASE_BACK_OUT, 0.7f) > 1.0f); /* overshoot */
    float prev = 0.0f;
    for (int i = 1; i <= 64; ++i) {
        float v = sage_demo_ease(SAGE_DEMO_EASE_SINE_IN_OUT, (float)i / 64.0f);
        CHECK(v >= prev - 1e-6f);
        prev = v;
    }
    CHECK_NEAR(sage_demo_ease_range(SAGE_DEMO_EASE_LINEAR, 0.25f, 10.0f, 20.0f), 12.5f, 1e-4f);
    CHECK_NEAR(sage_demo_ease(SAGE_DEMO_EASE_LINEAR, -3.0f), 0.0f, 0.0f);
    CHECK_NEAR(sage_demo_ease(SAGE_DEMO_EASE_LINEAR, 7.0f), 1.0f, 0.0f);
    /* Half-life semantics, and frame-rate independence (two half steps == one step). */
    CHECK_NEAR(sage_demo_damp_factor(0.1f, 0.1f), 0.5f, 1e-5f);
    float a = sage_demo_damp_factor(0.1f, 0.05f);
    CHECK_NEAR(1.0f - (1.0f - a) * (1.0f - a), sage_demo_damp_factor(0.1f, 0.1f), 1e-5f);
    CHECK_NEAR(sage_demo_damp_factor(0.0f, 0.016f), 1.0f, 0.0f);
}

static void test_orbital(void) {
    SageDemoCameraConfig cc = orbit_config();
    SageDemoCamera cam;
    sage_demo_camera_init(&cam, &cc);
    CHECK(cam.mode == SAGE_DEMO_CAMERA_ORBITAL);
    CHECK_NEAR(sage_demo_camera_distance(&cam), 5.0f, 1e-4f);

    SageCamera3D c3;
    memset(&c3, 0, sizeof(c3));
    c3.near_plane = 0.1f; c3.far_plane = 500.0f; c3.f_stop = 2.8f;
    sage_demo_camera_apply(&cam, &c3);
    CHECK_NEAR(c3.position[2], 5.0f, 1e-5f);
    CHECK_NEAR(c3.fov_y_degrees, cc.fov_y_degrees, 0.0f);
    CHECK_NEAR(c3.f_stop, 2.8f, 0.0f); /* lens fields untouched */
    CHECK_NEAR(c3.far_plane, 500.0f, 0.0f);

    /* Right-drag yaws the goal around the target at constant distance. */
    SageInput in;
    sage_input_reset(&in);
    sage_input_begin_frame(&in);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_RIGHT, 1);
    sage_input_feed_mouse_motion(&in, 100.0f, 100.0f, 300.0f, 0.0f);
    sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    CHECK_NEAR(dist3(cam.goal_position, cam.goal_target), 5.0f, 1e-3f);
    CHECK(fabsf(cam.goal_position[0]) > 1.0f);              /* moved round the orbit */
    CHECK(dist3(cam.position, cam.goal_position) > 1e-3f);  /* damped: still chasing */

    /* Damped pose converges and the chase never cuts inside the orbit sphere. */
    float min_d = 1e9f;
    for (int i = 0; i < 120; ++i) {
        sage_demo_camera_update(&cam, NULL, 1.0f / 60.0f, 0);
        float d = dist3(cam.position, cam.target);
        if (d < min_d) min_d = d;
    }
    CHECK(min_d > 4.99f);
    CHECK(dist3(cam.position, cam.goal_position) < 1e-3f);

    /* A captured pointer (GUI) suppresses the drag. */
    float before[3] = { cam.goal_position[0], cam.goal_position[1], cam.goal_position[2] };
    sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, 120.0f, 100.0f, 200.0f, 0.0f);
    sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 1);
    CHECK(dist3(before, cam.goal_position) < 1e-5f);

    /* Wheel zoom is multiplicative and clamped. */
    sage_input_begin_frame(&in);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_RIGHT, 0);
    sage_input_feed_mouse_wheel(&in, 1.0f);
    sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    CHECK_NEAR(dist3(cam.goal_position, cam.goal_target), 5.0f * (1.0f - cc.zoom_step), 1e-3f);
    sage_input_begin_frame(&in);
    sage_input_feed_mouse_wheel(&in, 200.0f);
    sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    CHECK_NEAR(dist3(cam.goal_position, cam.goal_target), cc.min_distance, 1e-3f);

    /* WASD orbit keys: A yaws at constant distance, E zooms out by e^(speed*t). */
    sage_demo_camera_init(&cam, &cc);
    sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_A, 1);
    sage_demo_camera_update(&cam, &in, 0.25f, 0);
    sage_input_feed_key(&in, SAGE_KEY_A, 0);
    CHECK(fabsf(cam.goal_position[0]) > 1.0f);
    CHECK_NEAR(dist3(cam.goal_position, cam.goal_target), 5.0f, 1e-3f);
    sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_E, 1);
    sage_demo_camera_update(&cam, &in, 0.25f, 0);
    sage_input_feed_key(&in, SAGE_KEY_E, 0);
    CHECK_NEAR(dist3(cam.goal_position, cam.goal_target), 5.0f * expf(cc.key_zoom_speed * 0.25f), 1e-3f);
    sage_input_begin_frame(&in);

    /* Elevation clamp: dragging far "up" stops at max_elevation_deg. */
    sage_demo_camera_init(&cam, &cc);
    for (int i = 0; i < 40; ++i) {
        sage_input_begin_frame(&in);
        sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
        sage_input_feed_mouse_motion(&in, 0.0f, 0.0f, 0.0f, 120.0f);
        sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
        sage_input_begin_frame(&in);
        sage_input_feed_mouse_motion(&in, 0.0f, 0.0f, 0.0f, -120.0f);
        sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    }
    for (int i = 0; i < 40; ++i) {
        sage_input_begin_frame(&in);
        sage_input_feed_mouse_motion(&in, 0.0f, 0.0f, 0.0f, (i & 1) ? 150.0f : -150.0f);
        sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
        float elev = asinf(cam.goal_position[1] / dist3(cam.goal_position, cam.goal_target)) * 57.2957795f;
        CHECK(elev <= cc.max_elevation_deg + 0.5f);
        CHECK(elev >= cc.min_elevation_deg - 0.5f);
    }
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 0);
}

static void test_modes(void) {
    SageDemoCameraConfig cc = orbit_config();
    SageDemoCamera cam;
    SageInput in;
    sage_input_reset(&in);
    sage_demo_camera_init(&cam, &cc);
    CHECK(cam.mode_age_s > 100.0f); /* no start-up toast */

    press_key(&in, SAGE_KEY_C);
    sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    CHECK(cam.mode == SAGE_DEMO_CAMERA_FREE);
    CHECK(cam.mode_age_s < 0.1f);
    CHECK(cam.transition_duration > 0.0f);
    release_all(&in);
    settle(&cam, 60); /* transition (0.45 s) finishes */
    CHECK(cam.transition_duration == 0.0f);

    /* FREE: W flies along the view direction (here -Z) at move_speed. */
    float p0[3] = { cam.goal_position[0], cam.goal_position[1], cam.goal_position[2] };
    sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_W, 1);
    for (int i = 0; i < 10; ++i) sage_demo_camera_update(&cam, &in, 0.1f, 0);
    CHECK_NEAR(p0[2] - cam.goal_position[2], cc.move_speed, 1e-2f);
    release_all(&in);

    /* FIRST_PERSON: looking down, W stays in the ground plane. */
    press_key(&in, SAGE_KEY_C);
    sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    CHECK(cam.mode == SAGE_DEMO_CAMERA_FIRST_PERSON);
    release_all(&in);
    sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_DOWN, 1);
    for (int i = 0; i < 20; ++i) sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    release_all(&in);
    CHECK(cam.goal_target[1] < cam.goal_position[1] - 0.05f); /* now looking down */
    float y0 = cam.goal_position[1];
    sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_W, 1);
    for (int i = 0; i < 10; ++i) sage_demo_camera_update(&cam, &in, 0.1f, 0);
    release_all(&in);
    CHECK_NEAR(cam.goal_position[1], y0, 1e-4f);

    /* Back to ORBITAL: re-centres on the configured focus. */
    press_key(&in, SAGE_KEY_C);
    sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    release_all(&in);
    CHECK(cam.mode == SAGE_DEMO_CAMERA_ORBITAL);
    CHECK(dist3(cam.goal_target, cc.target) < 1e-5f);

    /* Allowed-mode mask: orbital <-> first person only. */
    cc.allowed_modes = SAGE_DEMO_CAMERA_MODE_BIT(SAGE_DEMO_CAMERA_ORBITAL) |
                       SAGE_DEMO_CAMERA_MODE_BIT(SAGE_DEMO_CAMERA_FIRST_PERSON);
    sage_demo_camera_init(&cam, &cc);
    CHECK(sage_demo_camera_cycle_mode(&cam) == SAGE_DEMO_CAMERA_FIRST_PERSON);
    CHECK(sage_demo_camera_cycle_mode(&cam) == SAGE_DEMO_CAMERA_ORBITAL);

    /* Reset eases back to the configured pose; the blend starts at the old pose. */
    cc.allowed_modes = 0u;
    cc.reset_key = SAGE_KEY_R;
    sage_demo_camera_init(&cam, &cc);
    float moved[3] = { 3.0f, 0.0f, 0.0f };
    sage_demo_camera_set_target(&cam, moved);
    settle(&cam, 120);
    CHECK_NEAR(cam.out_position[0], 3.0f, 1e-3f);
    press_key(&in, SAGE_KEY_R);
    sage_demo_camera_update(&cam, &in, 1.0f / 60.0f, 0);
    release_all(&in);
    CHECK(cam.out_position[0] > 2.5f);  /* blend has barely begun */
    settle(&cam, 60);
    CHECK(dist3(cam.out_position, cc.position) < 1e-3f);
    CHECK(strcmp(sage_demo_camera_mode_name(SAGE_DEMO_CAMERA_FIRST_PERSON), "FIRST-PERSON") == 0);
}

static const uint8_t* px(const uint8_t* buf, int w, int x, int y) { return &buf[((size_t)y * (size_t)w + (size_t)x) * 4u]; }

static void test_ui_immediate(void) {
    enum { W = 160, H = 120 };
    SageUiContext* ui = sage_ui_create(NULL);
    CHECK(ui != NULL);
    if (!ui) return;
    uint8_t* buf = (uint8_t*)calloc((size_t)W * H * 4u, 1u);
    SageInput in;
    sage_input_reset(&in);
    sage_ui_update(ui, &in, W, H, 0.016f);

    const float red[4] = { 1, 0, 0, 1 }, blue[4] = { 0, 0, 1, 1 }, white[4] = { 1, 1, 1, 1 };
    SageUiRect g = { 0, 0, 100, 20 };
    sage_ui_draw_rect_gradient(ui, g, red, blue, blue, red);
    SageUiRect clip = { 0, 40, 50, 20 };
    sage_ui_set_scissor(ui, &clip);
    SageUiRect wide = { 0, 40, 100, 20 };
    sage_ui_draw_rect(ui, wide, white);
    sage_ui_set_scissor(ui, NULL);
    sage_ui_draw_text(ui, 4, 80, 1.0f, "SAGE", white);
    sage_ui_rasterize_rgba8(ui, buf, W, H, W * 4);

    CHECK(px(buf, W, 2, 10)[0] > 200 && px(buf, W, 2, 10)[2] < 50);    /* left: red */
    CHECK(px(buf, W, 97, 10)[2] > 200 && px(buf, W, 97, 10)[0] < 50);  /* right: blue */
    CHECK(px(buf, W, 50, 10)[0] > 90 && px(buf, W, 50, 10)[2] > 90);   /* middle: blend */
    CHECK(px(buf, W, 25, 50)[1] > 200);                                /* inside scissor */
    CHECK(px(buf, W, 75, 50)[1] == 0);                                 /* clipped */
    int lit = 0;
    for (int y = 80; y < 94; ++y)
        for (int x = 4; x < 46; ++x) lit += px(buf, W, x, y)[0] > 128;
    CHECK(lit > 40); /* text glyphs rasterised */
    CHECK_NEAR(sage_ui_text_width(1.0f, "SAGE"), 42.0f, 1e-4f);
    CHECK_NEAR(sage_ui_text_width(2.0f, "AB\nC"), 44.0f, 1e-4f);

    /* immediate quads are cleared by the next update */
    SageUiStats st;
    sage_ui_update(ui, &in, W, H, 0.016f);
    sage_ui_get_stats(ui, &st);
    CHECK(st.batched_quads == 0u);
    free(buf);
    sage_ui_destroy(ui);
}

static void test_raygui(void) {
    enum { W = 200, H = 100 };
    SageUiContext* ui = sage_ui_create(NULL);
    CHECK(ui != NULL);
    if (!ui) return;
    uint8_t* buf = (uint8_t*)calloc((size_t)W * H * 4u, 1u);
    SageInput in;
    sage_input_reset(&in);
    const Rectangle btn = { 20, 20, 100, 30 };
    float slider = 0.25f;
    int clicks = 0;

    /* frame 1: hover, frame 2: press, frame 3: release over the button */
    for (int frame = 0; frame < 3; ++frame) {
        sage_input_begin_frame(&in);
        sage_input_feed_mouse_motion(&in, 60.0f, 35.0f, 0.0f, 0.0f);
        if (frame == 1) sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
        if (frame == 2) sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 0);
        sage_ui_update(ui, &in, W, H, 0.016f);
        sage_demo_gui_begin(ui, &in, W, H);
        clicks += GuiButton(btn, "RESET");
        GuiSliderBar((Rectangle){ 20, 70, 120, 14 }, NULL, NULL, &slider, 0.0f, 1.0f);
        sage_demo_gui_end();
    }
    CHECK(clicks == 1);
    CHECK(sage_demo_gui_pointer_captured());
    CHECK_NEAR(slider, 0.25f, 1e-6f); /* untouched: pointer never over it */

    SageUiStats st;
    sage_ui_get_stats(ui, &st);
    CHECK(st.batched_quads > 4u); /* button body + border + glyphs + slider */
    sage_ui_rasterize_rgba8(ui, buf, W, H, W * 4);
    CHECK(px(buf, W, 22, 35)[3] != 0 || px(buf, W, 22, 35)[0] + px(buf, W, 22, 35)[1] + px(buf, W, 22, 35)[2] > 0);
    int lit = 0;
    for (int y = 25; y < 45; ++y)
        for (int x = 30; x < 110; ++x) lit += px(buf, W, x, y)[0] > 160;
    CHECK(lit > 30); /* button label drawn through DrawTextCodepoint */

    /* Pointer away from all widgets: capture clears after a frame. */
    for (int frame = 0; frame < 2; ++frame) {
        sage_input_begin_frame(&in);
        sage_input_feed_mouse_motion(&in, 190.0f, 95.0f, 0.0f, 0.0f);
        sage_ui_update(ui, &in, W, H, 0.016f);
        sage_demo_gui_begin(ui, &in, W, H);
        GuiButton(btn, "RESET");
        sage_demo_gui_end();
    }
    CHECK(!sage_demo_gui_pointer_captured());

    /* Dragging the slider moves its value. */
    for (int frame = 0; frame < 3; ++frame) {
        sage_input_begin_frame(&in);
        sage_input_feed_mouse_motion(&in, frame == 0 ? 50.0f : 128.0f, 77.0f, 0.0f, 0.0f);
        if (frame == 0) sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
        sage_ui_update(ui, &in, W, H, 0.016f);
        sage_demo_gui_begin(ui, &in, W, H);
        GuiSliderBar((Rectangle){ 20, 70, 120, 14 }, NULL, NULL, &slider, 0.0f, 1.0f);
        sage_demo_gui_end();
    }
    CHECK(slider > 0.8f);

    free(buf);
    sage_ui_destroy(ui);
}

static void test_hud(void) {
    enum { W = 320, H = 200 };
    SageUiContext* ui = sage_ui_create(NULL);
    if (!ui) { ++failures; return; }
    SageInput in;
    sage_input_reset(&in);
    SageDemoHud hud;
    memset(&hud, 0, sizeof(hud));
    hud.title = "HARNESS";
    hud.fps = 60.0f; hud.frame_ms = 16.7f;
    hud.camera_mode = "ORBITAL"; hud.camera_key = "C";
    hud.hint = "RMB ORBIT  WHEEL ZOOM";
    SageUiStats st;

    hud.mode_age_s = 1e6f;
    sage_ui_update(ui, &in, W, H, 0.016f);
    sage_demo_hud_draw(ui, W, H, &hud);
    sage_ui_get_stats(ui, &st);
    uint32_t base = st.batched_quads;
    CHECK(base > 20u);

    hud.mode_age_s = 0.6f; /* toast fully shown */
    sage_ui_update(ui, &in, W, H, 0.016f);
    sage_demo_hud_draw(ui, W, H, &hud);
    sage_ui_get_stats(ui, &st);
    CHECK(st.batched_quads > base + 10u);
    sage_ui_destroy(ui);
}

int main(void) {
    test_easing();
    test_orbital();
    test_modes();
    test_ui_immediate();
    test_raygui();
    test_hud();
    if (failures) {
        fprintf(stderr, "sage_demo_harness_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("sage_demo_harness_test: OK\n");
    return 0;
}
