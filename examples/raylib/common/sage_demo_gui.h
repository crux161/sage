/*
 * SAGE demo harness: raygui immediate-mode widgets drawn through sage_ui
 * (examples only).
 *
 * raygui.h is vendored unmodified (vendor/raylib) and compiled in standalone
 * mode in sage_demo_gui.c, whose backend turns raygui's DrawRectangle /
 * DrawTextCodepoint calls into sage_ui immediate quads. It therefore renders
 * on every SAGE backend, including the CPU Ink rasterizer, in the same single
 * HUD draw call. Intended for lightweight milestone demos and KUMO / Ink
 * diagnostics, deliberately separate from the react-lua product UI path.
 *
 *   sage_ui_update(ui, input, w, h, dt);        // retained widgets first
 *   sage_demo_gui_begin(ui, input, w, h);
 *   if (GuiButton((Rectangle){ 20, 20, 120, 28 }, "RESET")) ...
 *   GuiSliderBar((Rectangle){ 20, 56, 160, 16 }, "ROUGH", NULL, &rough, 0, 1);
 *   sage_demo_gui_end();
 *   ...sage_ui_render_gpu() / sage_ui_rasterize_rgba8() as usual...
 *
 * Text uses sage_ui's built-in 5x7 SDF font (ASCII, upper-case). Text-entry
 * widgets (GuiTextBox / GuiValueBox editing) receive no characters yet.
 */
#ifndef SAGE_DEMO_GUI_H
#define SAGE_DEMO_GUI_H

#include "sage/sage_platform.h"
#include "sage/sage_ui.h"

#ifndef RAYGUI_STANDALONE
#define RAYGUI_STANDALONE
#endif
#include "raygui.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Binds the sage_ui context and this frame's input for raygui calls. Call
 * after sage_ui_update(). The first call also applies the SAGE HUD style. */
void sage_demo_gui_begin(SageUiContext* ui, const SageInput* input, int32_t viewport_w, int32_t viewport_h);
void sage_demo_gui_end(void);

/* 1 while the pointer is over raygui geometry (this or the previous frame), so
 * camera rigs can ignore drags and wheel that belong to the GUI. */
int sage_demo_gui_pointer_captured(void);

/* Re-applies the SAGE HUD palette and the 14 px font size to raygui's style. */
void sage_demo_gui_apply_style(void);

#ifdef __cplusplus
}
#endif

#endif /* SAGE_DEMO_GUI_H */
