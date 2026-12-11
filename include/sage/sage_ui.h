/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M11 Retained HUD, Menu & Debug Inspector Layer (sage_ui).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Lightweight retained widget tree: PANEL, LABEL (MSDF/SDF glyph atlas),
 *     PROGRESS_BAR, BUTTON (hover/click hit testing), RADAR (minimap + blips),
 *     and optional dev-only DEBUG_INSPECTOR overlay
 *   - Generates a single batched quad vertex buffer (pos2 + uv2 + rgba4) using
 *     a procedurally baked 256x128 signed-distance ASCII glyph atlas + solid
 *     white texel for single-draw-call rendering on sage_gpu (Vulkan/GL/GLES/Ink)
 *   - Includes CPU RGBA8 software composite helper for headless/Ink verification
 */
#ifndef SAGE_UI_H
#define SAGE_UI_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_ecs.h"
#include "sage_gpu.h"
#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_UI_MAX_WIDGETS      128u
#define SAGE_UI_MAX_RADAR_BLIPS  32u
#define SAGE_UI_MAX_TEXT_LEN     128u
#define SAGE_UI_MAX_QUADS        2048u

typedef uint32_t SageUiId;

typedef enum SageUiWidgetKind {
    SAGE_UI_WIDGET_NONE         = 0,
    SAGE_UI_WIDGET_PANEL        = 1,
    SAGE_UI_WIDGET_LABEL        = 2,
    SAGE_UI_WIDGET_PROGRESS_BAR = 3,
    SAGE_UI_WIDGET_BUTTON       = 4,
    SAGE_UI_WIDGET_RADAR        = 5
} SageUiWidgetKind;

typedef struct SageUiRect {
    float x;
    float y;
    float w;
    float h;
} SageUiRect;

typedef struct SageUiRadarBlip {
    float world_x;
    float world_z;
    float color_rgba[4];
    float size_px;
    int32_t pulse; /* 1 = pulsing objective marker */
} SageUiRadarBlip;

typedef struct SageUiVertex {
    float pos_xy[2];     /* Screen-space pixels (top-left origin) */
    float uv[2];         /* Atlas UV (0,0 = solid white texel; >= glyph cells = SDF font) */
    float color_rgba[4]; /* Linear/sRGB tint + alpha */
    float is_sdf;        /* 0.0 = solid/textured quad, 1.0 = SDF glyph alpha */
} SageUiVertex;

typedef struct SageUiDebugMetrics {
    float fps;
    float frame_ms;
    uint32_t active_fibers;
    uint32_t active_peds;
    uint32_t active_traffic;
    float seq_time_s;
    int32_t seq_active;
    uint32_t checkpoint_saves;
    uint32_t checkpoint_loads;
    char status_line[96];
} SageUiDebugMetrics;

typedef struct SageUiStats {
    uint32_t active_widgets;
    uint32_t batched_quads;
    uint32_t batched_vertices;
    uint32_t draw_calls;
    uint32_t clicked_buttons;
} SageUiStats;

typedef struct SageUiContext SageUiContext;

SageUiContext* sage_ui_create(const SageAllocator* allocator);
void sage_ui_destroy(SageUiContext* ui);

/*
 * Initializes optional sage_gpu pipeline, dynamic VB, and baked 256x128 SDF
 * font atlas for rendering directly inside sage_r3d_set_overlay_callback().
 */
SageResult sage_ui_init_gpu(SageUiContext* ui,
                            SageGpuDevice* gpu,
                            SageGpuRenderPass render_pass,
                            const SageShaderAssetView* ui_vs,
                            const SageShaderAssetView* ui_fs);

/* Retained widget creation & mutation */
SageUiId sage_ui_add_panel(SageUiContext* ui,
                           SageUiRect rect,
                           const float bg_rgba[4],
                           const float border_rgba[4]);
SageUiId sage_ui_add_label(SageUiContext* ui,
                           float x,
                           float y,
                           float font_scale,
                           const char* text,
                           const float color_rgba[4]);
SageUiId sage_ui_add_progress_bar(SageUiContext* ui,
                                  SageUiRect rect,
                                  float value_01,
                                  const float bg_rgba[4],
                                  const float fill_rgba[4]);
SageUiId sage_ui_add_button(SageUiContext* ui,
                            SageUiRect rect,
                            const char* label,
                            const float bg_rgba[4],
                            const float hover_rgba[4]);
SageUiId sage_ui_add_radar(SageUiContext* ui,
                           SageUiRect rect,
                           float world_range_m);

void sage_ui_remove(SageUiContext* ui, SageUiId id);
void sage_ui_set_visible(SageUiContext* ui, SageUiId id, int32_t visible);
void sage_ui_set_rect(SageUiContext* ui, SageUiId id, SageUiRect rect);
void sage_ui_set_text(SageUiContext* ui, SageUiId id, const char* text);
void sage_ui_set_color(SageUiContext* ui, SageUiId id, const float rgba[4]);
void sage_ui_set_progress(SageUiContext* ui, SageUiId id, float value_01);

/* Radar data updates (player world pos/yaw + objective/NPC blips) */
void sage_ui_radar_set_player(SageUiContext* ui,
                              SageUiId radar_id,
                              float world_x,
                              float world_z,
                              float yaw_rad);
void sage_ui_radar_clear_blips(SageUiContext* ui, SageUiId radar_id);
void sage_ui_radar_add_blip(SageUiContext* ui,
                            SageUiId radar_id,
                            const SageUiRadarBlip* blip);

/* Optional dev-only debug inspector overlay */
void sage_ui_set_debug_inspector(SageUiContext* ui,
                                 int32_t enabled,
                                 const SageUiDebugMetrics* metrics);

/* Processes pointer hover/click hit-testing and builds the batched quad buffer. */
void sage_ui_update(SageUiContext* ui,
                    const SageInput* input,
                    int32_t viewport_w,
                    int32_t viewport_h,
                    float dt_seconds);

int32_t sage_ui_button_hovered(const SageUiContext* ui, SageUiId button_id);
int32_t sage_ui_button_clicked(const SageUiContext* ui, SageUiId button_id);

/*
 * Draws all batched HUD quads & SDF text in a single GPU draw call inside an
 * active render pass (e.g. from sage_r3d_set_overlay_callback).
 */
SageResult sage_ui_render_gpu(SageUiContext* ui,
                              SageGpuDevice* gpu,
                              int32_t viewport_w,
                              int32_t viewport_h);

/*
 * Software-composites the batched HUD quads + SDF glyphs onto an RGBA8 buffer
 * (top-left origin, stride_bytes >= width * 4). Great for Ink & headless tests.
 */
void sage_ui_rasterize_rgba8(const SageUiContext* ui,
                             uint8_t* rgba8_buf,
                             int32_t width,
                             int32_t height,
                             int32_t stride_bytes);

void sage_ui_get_stats(const SageUiContext* ui, SageUiStats* out_stats);

/*
 * Immediate-mode drawing (demo harness, raygui backend, diagnostics).
 * Call after sage_ui_update() and before sage_ui_render_gpu() /
 * sage_ui_rasterize_rgba8() in the same frame: these quads are appended to the
 * batch on top of the retained widgets and cleared by the next sage_ui_update().
 * Quads beyond SAGE_UI_MAX_QUADS are dropped. Text uses the built-in 5x7 SDF
 * font (ASCII, rendered upper-case); one glyph advances 10 px at scale 1.
 */
void sage_ui_draw_rect(SageUiContext* ui, SageUiRect rect, const float rgba[4]);
/* Corner colours in order top-left, top-right, bottom-right, bottom-left. */
void sage_ui_draw_rect_gradient(SageUiContext* ui,
                                SageUiRect rect,
                                const float top_left[4],
                                const float top_right[4],
                                const float bottom_right[4],
                                const float bottom_left[4]);
/* '\n' starts a new line at x. */
void sage_ui_draw_text(SageUiContext* ui, float x, float y, float scale, const char* text, const float rgba[4]);
/* Width in pixels of the longest line of `text` at `scale`. */
float sage_ui_text_width(float scale, const char* text);
/* Glyph cell height at `scale` (14 px at scale 1); lines advance by this plus 3 px * scale. */
float sage_ui_text_height(float scale);
/* Clips subsequent immediate draws to `rect` (NULL clears). Reset by sage_ui_update(). */
void sage_ui_set_scissor(SageUiContext* ui, const SageUiRect* rect);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_UI_H */
