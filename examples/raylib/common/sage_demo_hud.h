/*
 * SAGE demo harness: standard demo HUD strip (examples only).
 *
 * A bottom-left status strip every demo shares (title, FPS / frame time,
 * camera mode, one hint line) plus an eased toast when the camera mode
 * changes. Drawn with sage_ui immediate quads, so it works on GPU and Ink.
 * Call after sage_ui_update() in the frame.
 */
#ifndef SAGE_DEMO_HUD_H
#define SAGE_DEMO_HUD_H

#include <stdint.h>

#include "sage/sage_ui.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SageDemoHud {
    const char* title;        /* e.g. "M17 MATERIAL LAB"; NULL hides */
    float fps;
    float frame_ms;
    const char* camera_mode;  /* sage_demo_camera_mode_name(); NULL hides */
    const char* camera_key;   /* key label shown next to the mode, e.g. "C"; NULL hides */
    float mode_age_s;         /* SageDemoCamera.mode_age_s: drives the mode toast */
    const char* hint;         /* one help line; NULL hides */
} SageDemoHud;

void sage_demo_hud_draw(SageUiContext* ui, int32_t viewport_w, int32_t viewport_h, const SageDemoHud* hud);

#ifdef __cplusplus
}
#endif

#endif /* SAGE_DEMO_HUD_H */
