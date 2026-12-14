/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE Ω17 Retained UI Tree, C99 Flexbox Layout, Clipping/Scrolling,
 * Focus Navigation & Queued Event Verification Suite (DR-W-0019).
 */
#include "sage/sage_ui.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
        g_failures++; \
    } \
} while (0)

static int near_f(float a, float b, float eps) {
    return fabsf(a - b) <= eps;
}

static uint32_t crc32_bytes(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

/* =========================================================================
 * 1. Retained Tree Operations, Sibling Order & Configurable Cap
 * =========================================================================*/
static void test_retained_tree_and_cap(void) {
    SageUiConfig cfg = sage_ui_config_default();
    cfg.max_widgets = 6u;
    cfg.max_quads = 512u;
    cfg.max_events = 32u;

    SageUiContext* ui = sage_ui_create_ex(NULL, &cfg);
    CHECK(ui != NULL, "sage_ui_create_ex succeeded");
    if (!ui) return;

    const float c0[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
    SageUiRect r = { 0, 0, 50, 20 };

    SageUiId root = sage_ui_add_panel(ui, r, c0, c0);
    SageUiId a = sage_ui_add_panel(ui, r, c0, c0);
    SageUiId b = sage_ui_add_panel(ui, r, c0, c0);
    SageUiId c = sage_ui_add_panel(ui, r, c0, c0);
    SageUiId sub = sage_ui_add_panel(ui, r, c0, c0);
    SageUiId leaf = sage_ui_add_label(ui, 0, 0, 1.0f, "LEAF", c0);
    SageUiId overflow = sage_ui_add_panel(ui, r, c0, c0);

    CHECK(root != 0u && a != 0u && b != 0u && c != 0u && sub != 0u && leaf != 0u,
          "allocated up to configurable cap=6");
    CHECK(overflow == 0u, "7th widget rejected cleanly at cap=6");

    /* Build tree: root -> [a, b, c], b -> [sub], sub -> [leaf] */
    CHECK(sage_ui_append_child(ui, root, a) == SAGE_OK, "append a");
    CHECK(sage_ui_append_child(ui, root, c) == SAGE_OK, "append c");
    CHECK(sage_ui_insert_before(ui, root, b, c) == SAGE_OK, "insert b before c");
    CHECK(sage_ui_append_child(ui, b, sub) == SAGE_OK, "append sub to b");
    CHECK(sage_ui_append_child(ui, sub, leaf) == SAGE_OK, "append leaf to sub");

    CHECK(sage_ui_get_child_count(ui, 0u) == 1u, "only 1 root widget remains");
    CHECK(sage_ui_get_child_count(ui, root) == 3u, "root has 3 children");
    CHECK(sage_ui_get_child_at(ui, root, 0u) == a &&
          sage_ui_get_child_at(ui, root, 1u) == b &&
          sage_ui_get_child_at(ui, root, 2u) == c, "sibling order is [a, b, c]");
    CHECK(sage_ui_get_parent(ui, leaf) == sub, "leaf parent is sub");

    /* Cycle rejection */
    CHECK(sage_ui_append_child(ui, leaf, root) == SAGE_ERR_ARGUMENT, "cycle rejected");
    CHECK(sage_ui_append_child(ui, b, b) == SAGE_ERR_ARGUMENT, "self-parent rejected");

    /* Detach without destroy, then re-insert at front */
    CHECK(sage_ui_remove_child(ui, root, c) == SAGE_OK, "detach c");
    CHECK(sage_ui_get_child_count(ui, root) == 2u, "root now has 2 children");
    CHECK(sage_ui_insert_before(ui, root, c, a) == SAGE_OK, "re-insert c before a");
    CHECK(sage_ui_get_child_at(ui, root, 0u) == c &&
          sage_ui_get_child_at(ui, root, 1u) == a &&
          sage_ui_get_child_at(ui, root, 2u) == b, "reordered to [c, a, b]");

    /* Recursive remove of b frees b + sub + leaf (3 slots!) */
    sage_ui_remove(ui, b);
    CHECK(sage_ui_get_child_count(ui, root) == 2u, "root has 2 children after removing b");
    SageUiId n1 = sage_ui_add_panel(ui, r, c0, c0);
    SageUiId n2 = sage_ui_add_panel(ui, r, c0, c0);
    SageUiId n3 = sage_ui_add_panel(ui, r, c0, c0);
    SageUiId n4 = sage_ui_add_panel(ui, r, c0, c0);
    CHECK(n1 != 0u && n2 != 0u && n3 != 0u && n4 == 0u,
          "recursive subtree removal reclaimed exactly 3 slots");

    /* Clear wipes entire tree cleanly */
    sage_ui_clear(ui);
    CHECK(sage_ui_get_child_count(ui, 0u) == 0u, "sage_ui_clear emptied root list");
    SageUiStats st;
    sage_ui_update(ui, NULL, 320, 240, 0.016f);
    sage_ui_get_stats(ui, &st);
    CHECK(st.active_widgets == 0u && st.max_widgets == 6u, "stats reflect cleared tree and cap=6");

    sage_ui_destroy(ui);
    printf("  [PASS] retained tree, sibling order, cycle guard & configurable cap\n");
}

/* =========================================================================
 * 2. Pure-C99 Two-Pass Flexbox Solver
 * =========================================================================*/
static void test_flexbox_solver(void) {
    SageUiContext* ui = sage_ui_create(NULL);
    CHECK(ui != NULL, "create ui");
    if (!ui) return;

    const float bg[4] = { 0.1f, 0.12f, 0.16f, 0.9f };
    const float fg[4] = { 0.4f, 0.7f, 0.95f, 1.0f };
    SageUiRect zero = { 0, 0, 0, 0 };

    /* 2a. ROW container (400x120), pad=10 all sides -> content 380x100, gap=8.
     * Children: fixed 64px, GROW(1), GROW(2).
     * Remaining = 380 - 64 - 16 = 300 -> exact 100px and 200px! */
    SageUiRect row_r = { 20, 30, 400, 120 };
    SageUiId row = sage_ui_add_panel(ui, row_r, bg, fg);
    SageUiLayout rl = sage_ui_layout_default();
    rl.mode = SAGE_UI_LAYOUT_FLEX;
    rl.direction = SAGE_UI_FLEX_ROW;
    rl.align_items = SAGE_UI_ALIGN_CENTER;
    rl.gap = 8.0f;
    rl.pad_left = rl.pad_top = rl.pad_right = rl.pad_bottom = 10.0f;
    sage_ui_set_layout(ui, row, &rl);

    SageUiId c1 = sage_ui_add_panel(ui, zero, fg, bg);
    SageUiLayout l1 = sage_ui_layout_default();
    l1.width_mode = SAGE_UI_SIZE_FIXED;  l1.width = 64.0f;
    l1.height_mode = SAGE_UI_SIZE_FIXED; l1.height = 40.0f;
    sage_ui_set_layout(ui, c1, &l1);

    SageUiId c2 = sage_ui_add_panel(ui, zero, fg, bg);
    SageUiLayout l2 = sage_ui_layout_default();
    l2.width_mode = SAGE_UI_SIZE_GROW;   l2.flex_grow = 1.0f;
    l2.height_mode = SAGE_UI_SIZE_FIXED; l2.height = 60.0f;
    sage_ui_set_layout(ui, c2, &l2);

    SageUiId c3 = sage_ui_add_panel(ui, zero, fg, bg);
    SageUiLayout l3 = sage_ui_layout_default();
    l3.width_mode = SAGE_UI_SIZE_GROW;   l3.flex_grow = 2.0f;
    l3.height_mode = SAGE_UI_SIZE_GROW;
    sage_ui_set_layout(ui, c3, &l3);

    /* Out-of-flow ABSOLUTE badge inside row at (5, 5) relative to content box (30, 40) */
    SageUiRect badge_r = { 5, 5, 24, 16 };
    SageUiId badge = sage_ui_add_panel(ui, badge_r, fg, bg);
    SageUiLayout lb = sage_ui_layout_default();
    lb.position = SAGE_UI_POS_ABSOLUTE;
    sage_ui_set_layout(ui, badge, &lb);

    sage_ui_append_child(ui, row, c1);
    sage_ui_append_child(ui, row, c2);
    sage_ui_append_child(ui, row, c3);
    sage_ui_append_child(ui, row, badge);

    /* 2b. COLUMN container with FIT height, SPACE_BETWEEN, STRETCH, PERCENT, and shrink clamping */
    SageUiRect col_r = { 20, 170, 220, 0 };
    SageUiId col = sage_ui_add_panel(ui, col_r, bg, fg);
    SageUiLayout cl = sage_ui_layout_default();
    cl.mode = SAGE_UI_LAYOUT_FLEX;
    cl.direction = SAGE_UI_FLEX_COLUMN;
    cl.align_items = SAGE_UI_ALIGN_STRETCH;
    cl.width_mode = SAGE_UI_SIZE_FIXED; cl.width = 220.0f;
    cl.height_mode = SAGE_UI_SIZE_FIT;
    cl.gap = 6.0f;
    cl.pad_left = cl.pad_top = cl.pad_right = cl.pad_bottom = 10.0f;
    sage_ui_set_layout(ui, col, &cl);

    /* Nested shrink row inside col (content width = 200): two 150px items -> overflow 100px.
     * First has min_width=120 -> clamps to 120; second shrinks to 80! */
    SageUiId srow = sage_ui_add_panel(ui, zero, bg, fg);
    SageUiLayout srl = sage_ui_layout_default();
    srl.mode = SAGE_UI_LAYOUT_FLEX;
    srl.direction = SAGE_UI_FLEX_ROW;
    srl.height_mode = SAGE_UI_SIZE_FIXED; srl.height = 30.0f;
    sage_ui_set_layout(ui, srow, &srl);

    SageUiId s1 = sage_ui_add_panel(ui, zero, fg, bg);
    SageUiLayout sl1 = sage_ui_layout_default();
    sl1.width_mode = SAGE_UI_SIZE_FIXED; sl1.width = 150.0f; sl1.min_width = 120.0f;
    sl1.height_mode = SAGE_UI_SIZE_FIXED; sl1.height = 30.0f;
    sage_ui_set_layout(ui, s1, &sl1);

    SageUiId s2 = sage_ui_add_panel(ui, zero, fg, bg);
    SageUiLayout sl2 = sage_ui_layout_default();
    sl2.width_mode = SAGE_UI_SIZE_FIXED; sl2.width = 150.0f;
    sl2.height_mode = SAGE_UI_SIZE_FIXED; sl2.height = 30.0f;
    sage_ui_set_layout(ui, s2, &sl2);

    SageUiId pct = sage_ui_add_panel(ui, zero, fg, bg);
    SageUiLayout pl = sage_ui_layout_default();
    pl.width_mode = SAGE_UI_SIZE_PERCENT; pl.width = 50.0f;
    pl.height_mode = SAGE_UI_SIZE_FIXED;  pl.height = 24.0f;
    sage_ui_set_layout(ui, pct, &pl);

    sage_ui_append_child(ui, srow, s1);
    sage_ui_append_child(ui, srow, s2);
    sage_ui_append_child(ui, col, srow);
    sage_ui_append_child(ui, col, pct);

    sage_ui_update(ui, NULL, 640, 480, 0.016f);

    SageUiRect rc1, rc2, rc3, rbdg, rcol, rs1, rs2, rpct;
    CHECK(sage_ui_get_computed_rect(ui, c1, &rc1), "get rc1");
    CHECK(sage_ui_get_computed_rect(ui, c2, &rc2), "get rc2");
    CHECK(sage_ui_get_computed_rect(ui, c3, &rc3), "get rc3");
    CHECK(sage_ui_get_computed_rect(ui, badge, &rbdg), "get badge");
    CHECK(sage_ui_get_computed_rect(ui, col, &rcol), "get col");
    CHECK(sage_ui_get_computed_rect(ui, s1, &rs1), "get s1");
    CHECK(sage_ui_get_computed_rect(ui, s2, &rs2), "get s2");
    CHECK(sage_ui_get_computed_rect(ui, pct, &rpct), "get pct");

    CHECK(near_f(rc1.x, 30.0f, 0.1f) && near_f(rc1.y, 70.0f, 0.1f) &&
          near_f(rc1.w, 64.0f, 0.1f) && near_f(rc1.h, 40.0f, 0.1f), "c1 fixed + center align");
    CHECK(near_f(rc2.x, 102.0f, 0.1f) && near_f(rc2.y, 60.0f, 0.1f) &&
          near_f(rc2.w, 100.0f, 0.1f) && near_f(rc2.h, 60.0f, 0.1f), "c2 flex_grow=1 -> 100px");
    CHECK(near_f(rc3.x, 210.0f, 0.1f) && near_f(rc3.y, 40.0f, 0.1f) &&
          near_f(rc3.w, 200.0f, 0.1f) && near_f(rc3.h, 100.0f, 0.1f), "c3 flex_grow=2 -> 200px, height GROW");
    CHECK(near_f(rbdg.x, 35.0f, 0.1f) && near_f(rbdg.y, 45.0f, 0.1f) &&
          near_f(rbdg.w, 24.0f, 0.1f) && near_f(rbdg.h, 16.0f, 0.1f), "absolute badge out-of-flow");

    /* col FIT height = 10 + 30 + 6 + 24 + 10 = 80 */
    CHECK(near_f(rcol.w, 220.0f, 0.1f) && near_f(rcol.h, 80.0f, 0.1f), "col FIT height == 80px");
    CHECK(near_f(rs1.w, 120.0f, 0.1f) && near_f(rs2.w, 80.0f, 0.1f), "flex_shrink respects min_width=120");
    CHECK(near_f(rpct.w, 100.0f, 0.1f) && near_f(rpct.y, 216.0f, 0.1f), "50% width == 100px");

    sage_ui_destroy(ui);
    printf("  [PASS] C99 two-pass flexbox (ROW/COLUMN, GROW/FIT/PERCENT/SHRINK, ABSOLUTE)\n");
}

/* =========================================================================
 * 3. Container Clipping, Scrolling & Deterministic RGBA8 CRC32
 * =========================================================================*/
static uint32_t build_and_render_clipped_scene(float scroll_y, int click_x, int click_y, int* out_clicked_b3) {
    SageUiContext* ui = sage_ui_create(NULL);
    const float vp_bg[4] = { 0.05f, 0.05f, 0.08f, 1.0f };
    const float vp_bdr[4] = { 0.3f, 0.4f, 0.5f, 1.0f };
    const float btn_bg[4] = { 0.85f, 0.20f, 0.20f, 1.0f };
    const float btn_hov[4] = { 0.95f, 0.40f, 0.40f, 1.0f };

    SageUiRect vp_r = { 20, 20, 180, 80 };
    SageUiId vp = sage_ui_add_panel(ui, vp_r, vp_bg, vp_bdr);
    SageUiLayout vl = sage_ui_layout_default();
    vl.mode = SAGE_UI_LAYOUT_FLEX;
    vl.direction = SAGE_UI_FLEX_COLUMN;
    vl.align_items = SAGE_UI_ALIGN_STRETCH;
    vl.clip_children = 1;
    vl.scroll_y = scroll_y;
    sage_ui_set_layout(ui, vp, &vl);

    SageUiRect item_r = { 0, 0, 180, 40 };
    SageUiLayout il = sage_ui_layout_default();
    il.height_mode = SAGE_UI_SIZE_FIXED;
    il.height = 40.0f;
    il.flex_shrink = 0.0f; /* Scroll list items keep fixed height and overflow the viewport */

    SageUiId b1 = sage_ui_add_button(ui, item_r, "ITEM 1", btn_bg, btn_hov);
    SageUiId b2 = sage_ui_add_button(ui, item_r, "ITEM 2", btn_bg, btn_hov);
    SageUiId b3 = sage_ui_add_button(ui, item_r, "ITEM 3", btn_bg, btn_hov);
    SageUiId b4 = sage_ui_add_button(ui, item_r, "ITEM 4", btn_bg, btn_hov);
    sage_ui_set_layout(ui, b1, &il);
    sage_ui_set_layout(ui, b2, &il);
    sage_ui_set_layout(ui, b3, &il);
    sage_ui_set_layout(ui, b4, &il);
    sage_ui_append_child(ui, vp, b1);
    sage_ui_append_child(ui, vp, b2);
    sage_ui_append_child(ui, vp, b3);
    sage_ui_append_child(ui, vp, b4);

    SageInput in;
    sage_input_reset(&in);
    sage_input_begin_frame(&in);
    if (click_x >= 0 && click_y >= 0) {
        sage_input_feed_mouse_motion(&in, (float)click_x, (float)click_y, 0.0f, 0.0f);
        sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    }

    sage_ui_update(ui, &in, 240, 220, 0.016f);
    if (out_clicked_b3) *out_clicked_b3 = sage_ui_button_clicked(ui, b3);

    uint8_t* img = (uint8_t*)calloc(240u * 220u, 4u);
    sage_ui_rasterize_rgba8(ui, img, 240, 220, 240 * 4);

    /* Assert zero pixels leaked outside the clip viewport [20..200, 20..100] */
    uint32_t leaked = 0u;
    for (int y = 102; y < 220; ++y) {
        for (int x = 0; x < 240; ++x) {
            const uint8_t* p = img + ((size_t)y * 240u + (size_t)x) * 4u;
            if (p[0] > 0u || p[1] > 0u || p[2] > 0u) leaked++;
        }
    }
    CHECK(leaked == 0u, "zero clipped pixels leaked below viewport y=100");

    uint32_t crc = crc32_bytes(img, 240u * 220u * 4u);
    free(img);
    sage_ui_destroy(ui);
    return crc;
}

static void test_clipping_scrolling_and_determinism(void) {
    int clicked_clipped = 1;
    uint32_t crc_a = build_and_render_clipped_scene(0.0f, 60, 120, &clicked_clipped);
    CHECK(clicked_clipped == 0, "clipped off-viewport button b3 rejected click");

    int clicked_scrolled = 0;
    uint32_t crc_b1 = build_and_render_clipped_scene(80.0f, 60, 40, &clicked_scrolled);
    uint32_t crc_b2 = build_and_render_clipped_scene(80.0f, 60, 40, NULL);
    CHECK(clicked_scrolled == 1, "scrolled-into-view button b3 accepted click");
    CHECK(crc_b1 == crc_b2 && crc_b1 != crc_a, "scrolled RGBA8 frame is bit-identical across runs");

    printf("  [PASS] clipping, scroll hit-test & deterministic RGBA8 CRC32=0x%08x\n", crc_b1);
}

/* =========================================================================
 * 4. Interactive Toggle/Slider, Keyboard Focus & Zero-Re-Entry FIFO Events
 * =========================================================================*/
static void test_focus_controls_and_events(void) {
    SageUiContext* ui = sage_ui_create(NULL);
    CHECK(ui != NULL, "create ui");
    if (!ui) return;

    const float bg[4] = { 0.15f, 0.18f, 0.24f, 1.0f };
    const float hi[4] = { 0.30f, 0.65f, 0.90f, 1.0f };
    SageUiRect br = { 10, 10, 140, 28 };
    SageUiRect tr = { 10, 46, 140, 24 };
    SageUiRect sr = { 10, 80, 200, 24 };

    SageUiId btn = sage_ui_add_button(ui, br, "PLAY", bg, hi);
    SageUiId tog = sage_ui_add_toggle(ui, tr, "MUTE", 0, bg, hi);
    SageUiId sld = sage_ui_add_slider(ui, sr, "VOL", 0.0f, 1.0f, 0.5f, bg, hi);

    /* Tab 1 -> btn; Tab 2 -> tog; Return -> toggle flips to 1 */
    SageInput in;
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_TAB, 1);
    sage_ui_update(ui, &in, 320, 200, 0.016f);
    CHECK(sage_ui_get_focus(ui) == btn, "Tab 1 focused btn");

    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_TAB, 1);
    sage_ui_update(ui, &in, 320, 200, 0.016f);
    CHECK(sage_ui_get_focus(ui) == tog, "Tab 2 focused tog");

    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_RETURN, 1);
    sage_ui_update(ui, &in, 320, 200, 0.016f);
    CHECK(sage_ui_get_toggle(ui, tog) == 1, "Return flipped toggle to 1");

    /* Tab 3 -> slider; Right arrow steps slider by +0.05 -> 0.55 */
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_TAB, 1);
    sage_ui_update(ui, &in, 320, 200, 0.016f);
    CHECK(sage_ui_get_focus(ui) == sld, "Tab 3 focused slider");

    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_key(&in, SAGE_KEY_RIGHT, 1);
    sage_ui_update(ui, &in, 320, 200, 0.016f);
    CHECK(near_f(sage_ui_get_value(ui, sld), 0.55f, 0.005f), "Right arrow stepped slider to 0.55");

    /* Pointer drag slider to ~75% */
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, 12.0f + 196.0f * 0.75f, 92.0f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 320, 200, 0.016f);
    CHECK(near_f(sage_ui_get_value(ui, sld), 0.75f, 0.01f), "Pointer drag set slider to 0.75");

    /* Drain FIFO event queue and verify expected event types arrived cleanly */
    int saw_focus = 0, saw_toggle = 0, saw_slider_kbd = 0, saw_slider_ptr = 0;
    SageUiEvent ev;
    while (sage_ui_poll_event(ui, &ev)) {
        if (ev.kind == SAGE_UI_EVENT_FOCUS_GAIN && ev.widget_id == tog) saw_focus = 1;
        if (ev.kind == SAGE_UI_EVENT_TOGGLE_CHANGE && ev.widget_id == tog && ev.int_value == 1) saw_toggle = 1;
        if (ev.kind == SAGE_UI_EVENT_SLIDER_CHANGE && ev.widget_id == sld && near_f(ev.value, 0.55f, 0.01f)) saw_slider_kbd = 1;
        if (ev.kind == SAGE_UI_EVENT_SLIDER_CHANGE && ev.widget_id == sld && near_f(ev.value, 0.75f, 0.01f)) saw_slider_ptr = 1;
    }
    CHECK(saw_focus && saw_toggle && saw_slider_kbd && saw_slider_ptr,
          "FIFO queue captured focus, toggle, kbd slider & pointer slider events");
    CHECK(sage_ui_pending_event_count(ui) == 0u, "FIFO queue drained completely");

    sage_ui_destroy(ui);
    printf("  [PASS] keyboard/pointer focus, Toggle/Slider & zero-re-entry FIFO events\n");
}

int main(void) {
    printf("Running SAGE Ω17 sage_ui suite...\n");
    test_retained_tree_and_cap();
    test_flexbox_solver();
    test_clipping_scrolling_and_determinism();
    test_focus_controls_and_events();
    if (g_failures > 0) {
        fprintf(stderr, "sage_ui_o17_test: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("sage_ui_o17_test: ALL PASS\n");
    return 0;
}
