/* SAGE demo harness: standard HUD strip + eased camera-mode toast. */
#include "sage_demo_hud.h"

#include "sage_demo_easing.h"

#include <stdio.h>

#define HUD_TOAST_IN_S 0.35f
#define HUD_TOAST_HOLD_S 1.1f
#define HUD_TOAST_OUT_S 0.4f

static const float kPanel[4] = { 0.07f, 0.10f, 0.16f, 0.82f };
static const float kEdge[4] = { 0.43f, 0.78f, 1.00f, 0.95f };
static const float kTitle[4] = { 0.55f, 0.85f, 1.00f, 1.00f };
static const float kText[4] = { 0.86f, 0.91f, 0.96f, 1.00f };
static const float kDim[4] = { 0.62f, 0.68f, 0.78f, 1.00f };

void sage_demo_hud_draw(SageUiContext* ui, int32_t vw, int32_t vh, const SageDemoHud* hud) {
    if (!ui || !hud || vw <= 0 || vh <= 0) return;
    char status[160];
    int n = snprintf(status, sizeof(status), "FPS %5.1f  %5.2f MS", (double)hud->fps, (double)hud->frame_ms);
    if (hud->camera_mode && n > 0 && (size_t)n < sizeof(status)) {
        if (hud->camera_key) {
            snprintf(status + n, sizeof(status) - (size_t)n, "  CAM %s [%s]", hud->camera_mode, hud->camera_key);
        } else {
            snprintf(status + n, sizeof(status) - (size_t)n, "  CAM %s", hud->camera_mode);
        }
    }

    const float pad = 8.0f, line = sage_ui_text_height(1.0f) + 5.0f;
    float w = sage_ui_text_width(1.0f, status);
    if (hud->title && sage_ui_text_width(1.0f, hud->title) > w) w = sage_ui_text_width(1.0f, hud->title);
    if (hud->hint && sage_ui_text_width(0.85f, hud->hint) > w) w = sage_ui_text_width(0.85f, hud->hint);
    int lines = 1 + (hud->title ? 1 : 0) + (hud->hint ? 1 : 0);
    SageUiRect panel = { 12.0f, (float)vh - 12.0f - (float)lines * line - 2.0f * pad + 5.0f,
                         w + 2.0f * pad, (float)lines * line + 2.0f * pad - 5.0f };
    sage_ui_draw_rect(ui, panel, kPanel);
    SageUiRect edge = { panel.x, panel.y, 3.0f, panel.h };
    sage_ui_draw_rect(ui, edge, kEdge);

    float y = panel.y + pad;
    if (hud->title) {
        sage_ui_draw_text(ui, panel.x + pad, y, 1.0f, hud->title, kTitle);
        y += line;
    }
    sage_ui_draw_text(ui, panel.x + pad, y, 1.0f, status, kText);
    y += line;
    if (hud->hint) sage_ui_draw_text(ui, panel.x + pad, y + 1.0f, 0.85f, hud->hint, kDim);

    /* Camera-mode toast: slides down with back-out, fades with cubic-in. */
    const float age = hud->mode_age_s;
    if (hud->camera_mode && age >= 0.0f && age < HUD_TOAST_IN_S + HUD_TOAST_HOLD_S + HUD_TOAST_OUT_S) {
        char toast[64];
        snprintf(toast, sizeof(toast), "CAMERA: %s", hud->camera_mode);
        const float scale = 1.4f;
        const float tw = sage_ui_text_width(scale, toast) + 28.0f;
        const float th = sage_ui_text_height(scale) + 16.0f;
        float slide = sage_demo_ease(SAGE_DEMO_EASE_BACK_OUT, age / HUD_TOAST_IN_S);
        float fade = 1.0f;
        if (age > HUD_TOAST_IN_S + HUD_TOAST_HOLD_S) {
            fade = 1.0f - sage_demo_ease(SAGE_DEMO_EASE_CUBIC_IN,
                                         (age - HUD_TOAST_IN_S - HUD_TOAST_HOLD_S) / HUD_TOAST_OUT_S);
        }
        SageUiRect r = { 0.5f * ((float)vw - tw), -th + slide * (th + 18.0f), tw, th };
        float bg[4] = { kPanel[0], kPanel[1], kPanel[2], kPanel[3] * fade };
        float ed[4] = { kEdge[0], kEdge[1], kEdge[2], kEdge[3] * fade };
        float tx[4] = { kText[0], kText[1], kText[2], fade };
        sage_ui_draw_rect(ui, r, bg);
        SageUiRect bar = { r.x, r.y + r.h - 3.0f, r.w, 3.0f };
        sage_ui_draw_rect(ui, bar, ed);
        sage_ui_draw_text(ui, r.x + 14.0f, r.y + 8.0f, scale, toast, tx);
    }
}
