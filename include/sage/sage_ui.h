/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M11 / Ω17 Retained HUD, Flexbox Layout & Input Layer (sage_ui).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Configurable retained widget tree: PANEL, LABEL (SDF glyph atlas),
 *     PROGRESS_BAR, BUTTON, RADAR, TOGGLE, SLIDER, plus dev DEBUG_INSPECTOR
 *   - Built-in deterministic two-pass C99 flexbox layout solver (ROW/COLUMN,
 *     FIXED/FIT/GROW/PERCENT, flex_grow/flex_shrink, min/max, gap, padding,
 *     justify_content, align_items, RELATIVE/ABSOLUTE), nested clip stack,
 *     and container scroll offsets (DR-W-0019 / Ω17)
 *   - Engine-level keyboard/gamepad/pointer focus navigation and zero-re-entry
 *     FIFO queued UI event ring (polled on fixed tick; no native callbacks)
 *   - Single batched quad vertex buffer (pos2 + uv2 + rgba4) + 256x128 SDF
 *     ASCII glyph atlas for single-draw-call rendering on sage_gpu and CPU RGBA8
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

#define SAGE_UI_MAX_WIDGETS          128u  /* Legacy M11 constant (kept for API compat) */
#define SAGE_UI_DEFAULT_MAX_WIDGETS  256u
#define SAGE_UI_MAX_RADAR_BLIPS      32u
#define SAGE_UI_MAX_TEXT_LEN         128u
#define SAGE_UI_MAX_QUADS            2048u
#define SAGE_UI_DEFAULT_MAX_QUADS    2048u
#define SAGE_UI_DEFAULT_MAX_EVENTS   128u
#define SAGE_UI_MAX_CLIP_DEPTH       32u

typedef uint32_t SageUiId;

typedef enum SageUiWidgetKind {
    SAGE_UI_WIDGET_NONE         = 0,
    SAGE_UI_WIDGET_PANEL        = 1,
    SAGE_UI_WIDGET_LABEL        = 2,
    SAGE_UI_WIDGET_PROGRESS_BAR = 3,
    SAGE_UI_WIDGET_BUTTON       = 4,
    SAGE_UI_WIDGET_RADAR        = 5,
    SAGE_UI_WIDGET_TOGGLE       = 6,
    SAGE_UI_WIDGET_SLIDER       = 7
} SageUiWidgetKind;

typedef enum SageUiLayoutMode {
    SAGE_UI_LAYOUT_MANUAL = 0, /* Direct/relative rect placement (M11 default) */
    SAGE_UI_LAYOUT_FLEX   = 1  /* Deterministic two-pass C99 flexbox container */
} SageUiLayoutMode;

typedef enum SageUiPositionMode {
    SAGE_UI_POS_RELATIVE = 0,  /* Participates in parent flex/manual flow */
    SAGE_UI_POS_ABSOLUTE = 1   /* Out-of-flow, placed at rect.x/y inside parent content box */
} SageUiPositionMode;

typedef enum SageUiFlexDir {
    SAGE_UI_FLEX_ROW    = 0,
    SAGE_UI_FLEX_COLUMN = 1
} SageUiFlexDir;

typedef enum SageUiJustify {
    SAGE_UI_JUSTIFY_START         = 0,
    SAGE_UI_JUSTIFY_CENTER        = 1,
    SAGE_UI_JUSTIFY_END           = 2,
    SAGE_UI_JUSTIFY_SPACE_BETWEEN = 3,
    SAGE_UI_JUSTIFY_SPACE_AROUND  = 4
} SageUiJustify;

typedef enum SageUiAlign {
    SAGE_UI_ALIGN_START   = 0,
    SAGE_UI_ALIGN_CENTER  = 1,
    SAGE_UI_ALIGN_END     = 2,
    SAGE_UI_ALIGN_STRETCH = 3
} SageUiAlign;

typedef enum SageUiSizeMode {
    SAGE_UI_SIZE_FIXED   = 0, /* Explicit px (layout.width/height, fallback rect.w/h) */
    SAGE_UI_SIZE_FIT     = 1, /* Shrink-wrap children or intrinsic widget size */
    SAGE_UI_SIZE_GROW    = 2, /* Distribute remaining main space via flex_grow (default 1) */
    SAGE_UI_SIZE_PERCENT = 3  /* Percentage 0..100 of parent content size */
} SageUiSizeMode;

typedef struct SageUiLayout {
    SageUiLayoutMode mode;
    SageUiPositionMode position;
    SageUiFlexDir direction;
    SageUiJustify justify_content;
    SageUiAlign align_items;
    SageUiSizeMode width_mode;
    SageUiSizeMode height_mode;
    float width;
    float height;
    float min_width;
    float max_width;       /* 0 = unbounded */
    float min_height;
    float max_height;      /* 0 = unbounded */
    float flex_grow;       /* 0 unless GROW (treated as 1.0 when mode == GROW & grow <= 0) */
    float flex_shrink;     /* Default 1.0 */
    float gap;
    float pad_left;
    float pad_top;
    float pad_right;
    float pad_bottom;
    int32_t clip_children; /* 1 = clip subtree & hit-tests to computed_rect */
    float scroll_x;        /* Horizontal scroll offset in px (>= 0 shifts children left) */
    float scroll_y;        /* Vertical scroll offset in px (>= 0 shifts children up) */
} SageUiLayout;

typedef enum SageUiEventKind {
    SAGE_UI_EVENT_NONE          = 0,
    SAGE_UI_EVENT_CLICK         = 1,
    SAGE_UI_EVENT_HOVER_ENTER   = 2,
    SAGE_UI_EVENT_HOVER_EXIT    = 3,
    SAGE_UI_EVENT_FOCUS_GAIN    = 4,
    SAGE_UI_EVENT_FOCUS_LOSS    = 5,
    SAGE_UI_EVENT_TOGGLE_CHANGE = 6,
    SAGE_UI_EVENT_SLIDER_CHANGE = 7,
    SAGE_UI_EVENT_SCROLL        = 8
} SageUiEventKind;

typedef struct SageUiEvent {
    SageUiEventKind kind;
    SageUiId widget_id;
    float value;       /* Slider value, scroll_y, or 0/1 for toggle */
    int32_t int_value; /* Toggle 0/1, keyboard=1 vs pointer=0 for click */
} SageUiEvent;

typedef struct SageUiConfig {
    uint32_t max_widgets; /* 0 => SAGE_UI_DEFAULT_MAX_WIDGETS */
    uint32_t max_quads;   /* 0 => SAGE_UI_DEFAULT_MAX_QUADS */
    uint32_t max_events;  /* 0 => SAGE_UI_DEFAULT_MAX_EVENTS */
} SageUiConfig;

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
    uint32_t max_widgets;
    uint32_t pending_events;
} SageUiStats;

typedef struct SageUiContext SageUiContext;

SageUiConfig sage_ui_config_default(void);
SageUiLayout sage_ui_layout_default(void);

SageUiContext* sage_ui_create(const SageAllocator* allocator);
SageUiContext* sage_ui_create_ex(const SageAllocator* allocator, const SageUiConfig* config);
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
SageUiId sage_ui_add_toggle(SageUiContext* ui,
                            SageUiRect rect,
                            const char* label,
                            int32_t checked,
                            const float bg_rgba[4],
                            const float active_rgba[4]);
SageUiId sage_ui_add_slider(SageUiContext* ui,
                            SageUiRect rect,
                            const char* label,
                            float min_val,
                            float max_val,
                            float value,
                            const float track_rgba[4],
                            const float fill_rgba[4]);

/* Removes widget and recursively destroys any descendants. */
void sage_ui_remove(SageUiContext* ui, SageUiId id);
/* Removes all retained widgets, clears focus, drag state, and pending events. */
void sage_ui_clear(SageUiContext* ui);

/* Retained tree hierarchy & sibling order (parent_id == 0 targets root list). */
SageResult sage_ui_append_child(SageUiContext* ui, SageUiId parent_id, SageUiId child_id);
SageResult sage_ui_insert_before(SageUiContext* ui, SageUiId parent_id, SageUiId child_id, SageUiId before_id);
/* Detaches child from parent without destroying it (so a reconciler can reparent or remove). */
SageResult sage_ui_remove_child(SageUiContext* ui, SageUiId parent_id, SageUiId child_id);
SageUiId sage_ui_get_parent(const SageUiContext* ui, SageUiId id);
uint32_t sage_ui_get_child_count(const SageUiContext* ui, SageUiId id);
SageUiId sage_ui_get_child_at(const SageUiContext* ui, SageUiId id, uint32_t index);

void sage_ui_set_visible(SageUiContext* ui, SageUiId id, int32_t visible);
void sage_ui_set_rect(SageUiContext* ui, SageUiId id, SageUiRect rect);
void sage_ui_set_text(SageUiContext* ui, SageUiId id, const char* text);
void sage_ui_set_color(SageUiContext* ui, SageUiId id, const float rgba[4]);
void sage_ui_set_color2(SageUiContext* ui, SageUiId id, const float rgba[4]);
void sage_ui_set_progress(SageUiContext* ui, SageUiId id, float value_01);
void sage_ui_set_value(SageUiContext* ui, SageUiId id, float value);
float sage_ui_get_value(const SageUiContext* ui, SageUiId id);
void sage_ui_set_slider_range(SageUiContext* ui, SageUiId id, float min_val, float max_val);
void sage_ui_set_toggle(SageUiContext* ui, SageUiId id, int32_t checked);
int32_t sage_ui_get_toggle(const SageUiContext* ui, SageUiId id);

/* Flexbox layout, clipping & scrolling */
void sage_ui_set_layout(SageUiContext* ui, SageUiId id, const SageUiLayout* layout);
int32_t sage_ui_get_layout(const SageUiContext* ui, SageUiId id, SageUiLayout* out_layout);
void sage_ui_set_scroll(SageUiContext* ui, SageUiId id, float scroll_x, float scroll_y);
int32_t sage_ui_get_computed_rect(const SageUiContext* ui, SageUiId id, SageUiRect* out_rect);

/* Focus management (keyboard/gamepad/pointer) */
void sage_ui_set_focusable(SageUiContext* ui, SageUiId id, int32_t focusable);
void sage_ui_set_focus(SageUiContext* ui, SageUiId id);
SageUiId sage_ui_get_focus(const SageUiContext* ui);
SageUiId sage_ui_focus_next(SageUiContext* ui);
SageUiId sage_ui_focus_prev(SageUiContext* ui);
int32_t sage_ui_activate_focused(SageUiContext* ui);

/* Zero-re-entry FIFO UI event queue */
int32_t sage_ui_poll_event(SageUiContext* ui, SageUiEvent* out_event);
uint32_t sage_ui_pending_event_count(const SageUiContext* ui);
void sage_ui_clear_events(SageUiContext* ui);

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

/* Solves layout, processes pointer/keyboard/focus interaction, queues events,
 * and builds the single batched quad vertex buffer. */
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
 * Quads beyond max_quads are dropped. Text uses the built-in 5x7 SDF font
 * (ASCII, rendered upper-case); one glyph advances 10 px at scale 1.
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
