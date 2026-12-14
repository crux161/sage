/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M11 / Ω17 Retained HUD, Flexbox Layout & Input Layer (sage_ui.c).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Configurable retained widget tree with O(1) slot-index sibling links
 *   - Deterministic two-pass pure-C99 flexbox solver (no per-frame heap allocs)
 *   - Nested clip stack using CPU quad clipping (identical on GPU and Ink)
 *   - Pointer + keyboard/gamepad focus navigation + zero-re-entry FIFO events
 *   - Procedurally baked 256x128 signed-distance ASCII glyph atlas + single VB
 */
#include "sage/sage_ui.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define UI_ATLAS_W      256u
#define UI_ATLAS_H      128u
#define UI_CELL_W       16u
#define UI_CELL_H       16u
#define UI_ATLAS_COLS   16u

typedef struct UiPushConstants {
    float res_x;
    float res_y;
    float pad0;
    float pad1;
} UiPushConstants;

typedef struct UiWidget {
    SageUiId id;
    SageUiWidgetKind kind;
    int32_t visible;
    SageUiRect rect;
    SageUiRect computed_rect;
    SageUiLayout layout;

    float color[4];
    float color2[4];
    float value;       /* Progress [0,1], font scale, radar range, slider value, toggle 0/1 */
    float min_val;     /* Slider minimum */
    float max_val;     /* Slider maximum */
    int32_t checked;   /* Toggle state */
    int32_t focusable; /* 1 = participates in Tab/Arrow focus navigation */
    char text[SAGE_UI_MAX_TEXT_LEN];
    int32_t hovered;
    int32_t prev_hovered;
    int32_t clicked;

    /* Tree links (indices into ui->widgets, -1 = none) */
    int32_t in_tree;
    int32_t parent_idx;
    int32_t first_child_idx;
    int32_t last_child_idx;
    int32_t prev_sib_idx;
    int32_t next_sib_idx;

    /* Ephemeral flexbox solver workspace (zero per-frame heap allocs) */
    float intrinsic_w;
    float intrinsic_h;
    float flex_main;
    float flex_grow_eff;
    float flex_shrink_eff;
    uint8_t flex_frozen;

    /* Radar-specific fields */
    float player_x;
    float player_z;
    float player_yaw;
    SageUiRadarBlip blips[SAGE_UI_MAX_RADAR_BLIPS];
    uint32_t blip_count;
} UiWidget;

struct SageUiContext {
    SageAllocator allocator;
    UiWidget* widgets;
    uint32_t max_widgets;
    uint32_t max_quads;
    uint32_t max_events;
    SageUiId next_id;
    float anim_time_s;

    int32_t root_first_idx;
    int32_t root_last_idx;

    SageUiId focused_id;
    int32_t focus_visible;
    SageUiId dragging_id;

    /* FIFO event ring buffer */
    SageUiEvent* events;
    uint32_t event_head;
    uint32_t event_count;

    int32_t inspector_enabled;
    SageUiDebugMetrics inspector_metrics;

    SageUiVertex* verts;
    uint32_t vert_count;
    uint32_t quad_count;

    uint8_t* atlas_rgba; /* 256x128 RGBA8 SDF atlas */
    SageGpuDevice* gpu;
    SageGpuShader vs;
    SageGpuShader fs;
    SageGpuPipeline pipe;
    SageGpuBuffer vb;
    SageGpuTexture tex_atlas;
    SageGpuSampler samp_atlas;
    int32_t gpu_ready;

    SageUiStats stats;

    /* Active scissor (used by both retained clip stack and immediate-mode) */
    int32_t scissor_on;
    SageUiRect scissor;
    SageUiRect clip_stack[SAGE_UI_MAX_CLIP_DEPTH];
    uint32_t clip_depth;
};

static void ui_copy_str(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static float ui_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float ui_clamp_dim(float v, float min_v, float max_v) {
    if (v < min_v) v = min_v;
    if (max_v > 0.0f && v > max_v) v = max_v;
    return v < 0.0f ? 0.0f : v;
}

static SageUiRect rect_intersect(SageUiRect a, SageUiRect b) {
    float x0 = a.x > b.x ? a.x : b.x;
    float y0 = a.y > b.y ? a.y : b.y;
    float x1 = (a.x + a.w) < (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    float y1 = (a.y + a.h) < (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    SageUiRect r;
    r.x = x0;
    r.y = y0;
    r.w = x1 > x0 ? (x1 - x0) : 0.0f;
    r.h = y1 > y0 ? (y1 - y0) : 0.0f;
    return r;
}

static int point_in_rect(float px, float py, SageUiRect r) {
    return (r.w > 0.0f && r.h > 0.0f &&
            px >= r.x && px <= r.x + r.w &&
            py >= r.y && py <= r.y + r.h);
}

/* =========================================================================
 * Event Queue (FIFO ring, zero re-entry)
 * =========================================================================*/
static void push_event(SageUiContext* ui, SageUiEventKind kind, SageUiId widget_id,
                       float value, int32_t int_value) {
    if (!ui || !ui->events || ui->max_events == 0u || kind == SAGE_UI_EVENT_NONE) return;
    if (ui->event_count >= ui->max_events) {
        /* Drop oldest event to remain bounded without allocations */
        ui->event_head = (ui->event_head + 1u) % ui->max_events;
        ui->event_count--;
    }
    uint32_t tail = (ui->event_head + ui->event_count) % ui->max_events;
    ui->events[tail].kind = kind;
    ui->events[tail].widget_id = widget_id;
    ui->events[tail].value = value;
    ui->events[tail].int_value = int_value;
    ui->event_count++;
}

/* =========================================================================
 * Glyph Bitmap & SDF Atlas
 * =========================================================================*/
static void glyph_bitmap_5x7(unsigned char ch, uint8_t rows[7]) {
    memset(rows, 0, 7u);
    if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
    switch (ch) {
        case 'A': { uint8_t d[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(rows,d,7); break; }
        case 'B': { uint8_t d[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; memcpy(rows,d,7); break; }
        case 'C': { uint8_t d[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; memcpy(rows,d,7); break; }
        case 'D': { uint8_t d[7]={0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}; memcpy(rows,d,7); break; }
        case 'E': { uint8_t d[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; memcpy(rows,d,7); break; }
        case 'F': { uint8_t d[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}; memcpy(rows,d,7); break; }
        case 'G': { uint8_t d[7]={0x0E,0x11,0x10,0x17,0x11,0x11,0x0E}; memcpy(rows,d,7); break; }
        case 'H': { uint8_t d[7]={0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(rows,d,7); break; }
        case 'I': { uint8_t d[7]={0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; memcpy(rows,d,7); break; }
        case 'J': { uint8_t d[7]={0x07,0x02,0x02,0x02,0x12,0x12,0x0C}; memcpy(rows,d,7); break; }
        case 'K': { uint8_t d[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; memcpy(rows,d,7); break; }
        case 'L': { uint8_t d[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; memcpy(rows,d,7); break; }
        case 'M': { uint8_t d[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; memcpy(rows,d,7); break; }
        case 'N': { uint8_t d[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; memcpy(rows,d,7); break; }
        case 'O': { uint8_t d[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,d,7); break; }
        case 'P': { uint8_t d[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; memcpy(rows,d,7); break; }
        case 'Q': { uint8_t d[7]={0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}; memcpy(rows,d,7); break; }
        case 'R': { uint8_t d[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; memcpy(rows,d,7); break; }
        case 'S': { uint8_t d[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; memcpy(rows,d,7); break; }
        case 'T': { uint8_t d[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(rows,d,7); break; }
        case 'U': { uint8_t d[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,d,7); break; }
        case 'V': { uint8_t d[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; memcpy(rows,d,7); break; }
        case 'W': { uint8_t d[7]={0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; memcpy(rows,d,7); break; }
        case 'X': { uint8_t d[7]={0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; memcpy(rows,d,7); break; }
        case 'Y': { uint8_t d[7]={0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; memcpy(rows,d,7); break; }
        case 'Z': { uint8_t d[7]={0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; memcpy(rows,d,7); break; }
        case '0': { uint8_t d[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; memcpy(rows,d,7); break; }
        case '1': { uint8_t d[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; memcpy(rows,d,7); break; }
        case '2': { uint8_t d[7]={0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}; memcpy(rows,d,7); break; }
        case '3': { uint8_t d[7]={0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}; memcpy(rows,d,7); break; }
        case '4': { uint8_t d[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; memcpy(rows,d,7); break; }
        case '5': { uint8_t d[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; memcpy(rows,d,7); break; }
        case '6': { uint8_t d[7]={0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E}; memcpy(rows,d,7); break; }
        case '7': { uint8_t d[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; memcpy(rows,d,7); break; }
        case '8': { uint8_t d[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; memcpy(rows,d,7); break; }
        case '9': { uint8_t d[7]={0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E}; memcpy(rows,d,7); break; }
        case ':': { uint8_t d[7]={0x00,0x04,0x04,0x00,0x04,0x04,0x00}; memcpy(rows,d,7); break; }
        case '.': { uint8_t d[7]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; memcpy(rows,d,7); break; }
        case ',': { uint8_t d[7]={0x00,0x00,0x00,0x00,0x04,0x04,0x08}; memcpy(rows,d,7); break; }
        case '-': { uint8_t d[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; memcpy(rows,d,7); break; }
        case '+': { uint8_t d[7]={0x00,0x04,0x04,0x1F,0x04,0x04,0x00}; memcpy(rows,d,7); break; }
        case '/': { uint8_t d[7]={0x01,0x02,0x02,0x04,0x08,0x08,0x10}; memcpy(rows,d,7); break; }
        case '!': { uint8_t d[7]={0x04,0x04,0x04,0x04,0x04,0x00,0x04}; memcpy(rows,d,7); break; }
        case '?': { uint8_t d[7]={0x0E,0x11,0x02,0x04,0x04,0x00,0x04}; memcpy(rows,d,7); break; }
        case '(': { uint8_t d[7]={0x02,0x04,0x08,0x08,0x08,0x04,0x02}; memcpy(rows,d,7); break; }
        case ')': { uint8_t d[7]={0x08,0x04,0x02,0x02,0x02,0x04,0x08}; memcpy(rows,d,7); break; }
        case '[': { uint8_t d[7]={0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}; memcpy(rows,d,7); break; }
        case ']': { uint8_t d[7]={0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}; memcpy(rows,d,7); break; }
        case '=': { uint8_t d[7]={0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}; memcpy(rows,d,7); break; }
        case '%': { uint8_t d[7]={0x19,0x1A,0x02,0x04,0x08,0x0B,0x13}; memcpy(rows,d,7); break; }
        case '_': { uint8_t d[7]={0x00,0x00,0x00,0x00,0x00,0x00,0x1F}; memcpy(rows,d,7); break; }
        default: break;
    }
}

static void bake_sdf_atlas(uint8_t* rgba) {
    memset(rgba, 0, (size_t)UI_ATLAS_W * UI_ATLAS_H * 4u);
    for (uint32_t y = 0u; y < UI_CELL_H; ++y) {
        for (uint32_t x = 0u; x < UI_CELL_W; ++x) {
            size_t o = ((size_t)y * UI_ATLAS_W + x) * 4u;
            rgba[o + 0] = 255u; rgba[o + 1] = 255u; rgba[o + 2] = 255u; rgba[o + 3] = 255u;
        }
    }
    for (uint32_t ci = 1u; ci < 96u; ++ci) {
        uint8_t bmp[7];
        glyph_bitmap_5x7((unsigned char)(32u + ci), bmp);
        uint32_t cell_x = (ci % UI_ATLAS_COLS) * UI_CELL_W;
        uint32_t cell_y = (ci / UI_ATLAS_COLS) * UI_CELL_H;
        uint8_t mask[16][16];
        memset(mask, 0, sizeof(mask));
        for (int gy = 0; gy < 7; ++gy) {
            for (int gx = 0; gx < 5; ++gx) {
                if ((bmp[gy] >> (4 - gx)) & 1u) {
                    int px = 3 + gx * 2;
                    int py = 1 + gy * 2;
                    mask[py][px] = 1u;     mask[py][px + 1] = 1u;
                    mask[py + 1][px] = 1u; mask[py + 1][px + 1] = 1u;
                }
            }
        }
        const float spread = 3.0f;
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                uint8_t inside = mask[y][x];
                float min_d2 = spread * spread;
                for (int sy = y - 3; sy <= y + 3; ++sy) {
                    if (sy < 0 || sy >= 16) continue;
                    for (int sx = x - 3; sx <= x + 3; ++sx) {
                        if (sx < 0 || sx >= 16) continue;
                        if (mask[sy][sx] != inside) {
                            float dx = (float)(sx - x);
                            float dy = (float)(sy - y);
                            float d2 = dx * dx + dy * dy;
                            if (d2 < min_d2) min_d2 = d2;
                        }
                    }
                }
                float dist = sqrtf(min_d2) / spread;
                float sdf = inside ? (0.5f + 0.5f * dist) : (0.5f - 0.5f * dist);
                uint8_t a = (uint8_t)(ui_clampf(sdf, 0.0f, 1.0f) * 255.0f + 0.5f);
                size_t o = ((size_t)(cell_y + (uint32_t)y) * UI_ATLAS_W + (cell_x + (uint32_t)x)) * 4u;
                rgba[o + 0] = 255u; rgba[o + 1] = 255u; rgba[o + 2] = 255u; rgba[o + 3] = a;
            }
        }
    }
}

/* =========================================================================
 * Quad Batching & Clip Stack
 * =========================================================================*/
static void push_quad(SageUiContext* ui,
                      float x, float y, float w, float h,
                      float u0, float v0, float u1, float v1,
                      const float rgba[4], float is_sdf) {
    if (!ui || !ui->verts || ui->quad_count >= ui->max_quads || w <= 0.0f || h <= 0.0f) return;
    SageUiVertex* v = &ui->verts[ui->vert_count];
    const float x1 = x + w, y1 = y + h;

    v[0].pos_xy[0] = x;  v[0].pos_xy[1] = y;  v[0].uv[0] = u0; v[0].uv[1] = v0;
    v[1].pos_xy[0] = x1; v[1].pos_xy[1] = y;  v[1].uv[0] = u1; v[1].uv[1] = v0;
    v[2].pos_xy[0] = x1; v[2].pos_xy[1] = y1; v[2].uv[0] = u1; v[2].uv[1] = v1;

    v[3].pos_xy[0] = x;  v[3].pos_xy[1] = y;  v[3].uv[0] = u0; v[3].uv[1] = v0;
    v[4].pos_xy[0] = x1; v[4].pos_xy[1] = y1; v[4].uv[0] = u1; v[4].uv[1] = v1;
    v[5].pos_xy[0] = x;  v[5].pos_xy[1] = y1; v[5].uv[0] = u0; v[5].uv[1] = v1;

    for (int i = 0; i < 6; ++i) {
        memcpy(v[i].color_rgba, rgba, sizeof(float) * 4u);
        v[i].is_sdf = is_sdf;
    }
    ui->vert_count += 6u;
    ui->quad_count += 1u;
}

static int clip_quad(const SageUiContext* ui, float* x, float* y, float* w, float* h,
                     float* u0, float* v0, float* u1, float* v1) {
    if (!ui->scissor_on) return 1;
    float x0 = *x, y0 = *y, x1 = *x + *w, y1 = *y + *h;
    const float sx0 = ui->scissor.x, sy0 = ui->scissor.y;
    const float sx1 = ui->scissor.x + ui->scissor.w, sy1 = ui->scissor.y + ui->scissor.h;
    float cx0 = x0 > sx0 ? x0 : sx0, cy0 = y0 > sy0 ? y0 : sy0;
    float cx1 = x1 < sx1 ? x1 : sx1, cy1 = y1 < sy1 ? y1 : sy1;
    if (cx1 <= cx0 || cy1 <= cy0) return 0;
    const float du = (*u1 - *u0) / (x1 - x0), dv = (*v1 - *v0) / (y1 - y0);
    float nu0 = *u0 + (cx0 - x0) * du, nu1 = *u0 + (cx1 - x0) * du;
    float nv0 = *v0 + (cy0 - y0) * dv, nv1 = *v0 + (cy1 - y0) * dv;
    *x = cx0; *y = cy0; *w = cx1 - cx0; *h = cy1 - cy0;
    *u0 = nu0; *u1 = nu1; *v0 = nv0; *v1 = nv1;
    return 1;
}

static void clip_push(SageUiContext* ui, SageUiRect r) {
    if (ui->clip_depth >= SAGE_UI_MAX_CLIP_DEPTH) return;
    if (ui->clip_depth > 0u) {
        r = rect_intersect(ui->clip_stack[ui->clip_depth - 1u], r);
    }
    ui->clip_stack[ui->clip_depth++] = r;
    ui->scissor_on = 1;
    ui->scissor = r;
}

static void clip_pop(SageUiContext* ui) {
    if (ui->clip_depth == 0u) return;
    ui->clip_depth--;
    if (ui->clip_depth > 0u) {
        ui->scissor_on = 1;
        ui->scissor = ui->clip_stack[ui->clip_depth - 1u];
    } else {
        ui->scissor_on = 0;
    }
}

static void push_solid_rect(SageUiContext* ui, float x, float y, float w, float h, const float rgba[4]) {
    if (!rgba || rgba[3] <= 0.001f || w <= 0.0f || h <= 0.0f) return;
    float u0 = 4.0f / (float)UI_ATLAS_W;
    float v0 = 4.0f / (float)UI_ATLAS_H;
    float u1 = u0, v1 = v0;
    if (!clip_quad(ui, &x, &y, &w, &h, &u0, &v0, &u1, &v1)) return;
    push_quad(ui, x, y, w, h, u0, v0, u1, v1, rgba, 0.0f);
}

static void push_border_rect(SageUiContext* ui, SageUiRect r, float thick, const float rgba[4]) {
    if (!rgba || rgba[3] <= 0.001f || r.w <= 0.0f || r.h <= 0.0f) return;
    push_solid_rect(ui, r.x, r.y, r.w, thick, rgba);
    push_solid_rect(ui, r.x, r.y + r.h - thick, r.w, thick, rgba);
    push_solid_rect(ui, r.x, r.y + thick, thick, r.h - 2.0f * thick, rgba);
    push_solid_rect(ui, r.x + r.w - thick, r.y + thick, thick, r.h - 2.0f * thick, rgba);
}

static void push_text(SageUiContext* ui, float x, float y, float scale, const char* text, const float rgba[4]) {
    if (!text || !text[0] || !rgba || scale <= 0.0f) return;
    float gw = 12.0f * scale;
    float gh = 14.0f * scale;
    float adv = 10.0f * scale;
    float cx = x;
    for (size_t i = 0u; text[i]; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (ch == '\n') { cx = x; y += gh + 3.0f * scale; continue; }
        if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
        if (ch > 32u && ch < 127u) {
            uint32_t ci = (uint32_t)(ch - 32u);
            float u0 = (float)((ci % UI_ATLAS_COLS) * UI_CELL_W) / (float)UI_ATLAS_W;
            float v0 = (float)((ci / UI_ATLAS_COLS) * UI_CELL_H) / (float)UI_ATLAS_H;
            float u1 = u0 + (float)UI_CELL_W / (float)UI_ATLAS_W;
            float v1 = v0 + (float)UI_CELL_H / (float)UI_ATLAS_H;
            float qx = cx, qy = y, qw = gw, qh = gh;
            if (clip_quad(ui, &qx, &qy, &qw, &qh, &u0, &v0, &u1, &v1)) {
                push_quad(ui, qx, qy, qw, qh, u0, v0, u1, v1, rgba, 1.0f);
            }
        }
        cx += adv;
    }
}

/* =========================================================================
 * Config, Defaults & Creation
 * =========================================================================*/
SageUiConfig sage_ui_config_default(void) {
    SageUiConfig cfg;
    cfg.max_widgets = SAGE_UI_DEFAULT_MAX_WIDGETS;
    cfg.max_quads = SAGE_UI_DEFAULT_MAX_QUADS;
    cfg.max_events = SAGE_UI_DEFAULT_MAX_EVENTS;
    return cfg;
}

SageUiLayout sage_ui_layout_default(void) {
    SageUiLayout l;
    memset(&l, 0, sizeof(l));
    l.mode = SAGE_UI_LAYOUT_MANUAL;
    l.position = SAGE_UI_POS_RELATIVE;
    l.direction = SAGE_UI_FLEX_ROW;
    l.justify_content = SAGE_UI_JUSTIFY_START;
    l.align_items = SAGE_UI_ALIGN_START;
    l.width_mode = SAGE_UI_SIZE_FIXED;
    l.height_mode = SAGE_UI_SIZE_FIXED;
    l.flex_shrink = 1.0f;
    return l;
}

SageUiContext* sage_ui_create_ex(const SageAllocator* allocator, const SageUiConfig* config) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageUiConfig cfg = config ? *config : sage_ui_config_default();
    if (cfg.max_widgets == 0u) cfg.max_widgets = SAGE_UI_DEFAULT_MAX_WIDGETS;
    if (cfg.max_quads == 0u) cfg.max_quads = SAGE_UI_DEFAULT_MAX_QUADS;
    if (cfg.max_events == 0u) cfg.max_events = SAGE_UI_DEFAULT_MAX_EVENTS;

    SageUiContext* ui = (SageUiContext*)sage_calloc(&alloc, 1u, sizeof(*ui));
    if (!ui) return NULL;
    ui->allocator = alloc;
    ui->max_widgets = cfg.max_widgets;
    ui->max_quads = cfg.max_quads;
    ui->max_events = cfg.max_events;
    ui->next_id = 1u;
    ui->root_first_idx = -1;
    ui->root_last_idx = -1;

    ui->widgets = (UiWidget*)sage_calloc(&alloc, ui->max_widgets, sizeof(UiWidget));
    ui->verts = (SageUiVertex*)sage_calloc(&alloc, (size_t)ui->max_quads * 6u, sizeof(SageUiVertex));
    ui->events = (SageUiEvent*)sage_calloc(&alloc, ui->max_events, sizeof(SageUiEvent));
    ui->atlas_rgba = (uint8_t*)sage_alloc(&alloc, (size_t)UI_ATLAS_W * UI_ATLAS_H * 4u);
    if (!ui->widgets || !ui->verts || !ui->events || !ui->atlas_rgba) {
        sage_ui_destroy(ui);
        return NULL;
    }
    bake_sdf_atlas(ui->atlas_rgba);
    ui->stats.max_widgets = ui->max_widgets;
    return ui;
}

SageUiContext* sage_ui_create(const SageAllocator* allocator) {
    return sage_ui_create_ex(allocator, NULL);
}

void sage_ui_destroy(SageUiContext* ui) {
    if (!ui) return;
    if (ui->gpu) {
        if (ui->pipe) sage_gpu_pipeline_destroy(ui->gpu, ui->pipe);
        if (ui->vb) sage_gpu_buffer_destroy(ui->gpu, ui->vb);
        if (ui->tex_atlas) sage_gpu_texture_destroy(ui->gpu, ui->tex_atlas);
        if (ui->samp_atlas) sage_gpu_sampler_destroy(ui->gpu, ui->samp_atlas);
        if (ui->vs) sage_gpu_shader_destroy(ui->gpu, ui->vs);
        if (ui->fs) sage_gpu_shader_destroy(ui->gpu, ui->fs);
    }
    SageAllocator alloc = ui->allocator;
    sage_free(&alloc, ui->widgets);
    sage_free(&alloc, ui->verts);
    sage_free(&alloc, ui->events);
    sage_free(&alloc, ui->atlas_rgba);
    sage_free(&alloc, ui);
}

SageResult sage_ui_init_gpu(SageUiContext* ui,
                            SageGpuDevice* gpu,
                            SageGpuRenderPass render_pass,
                            const SageShaderAssetView* ui_vs,
                            const SageShaderAssetView* ui_fs) {
    if (!ui || !gpu || !render_pass || !ui_vs || !ui_fs) return SAGE_ERR_ARGUMENT;
    ui->gpu = gpu;

    SageGpuShaderDesc sd;
    if (sage_asset_fill_gpu_shader_desc(ui_vs, NULL, NULL, &sd) != SAGE_OK ||
        sage_gpu_shader_create(gpu, &sd, &ui->vs) != SAGE_OK ||
        sage_asset_fill_gpu_shader_desc(ui_fs, NULL, NULL, &sd) != SAGE_OK ||
        sage_gpu_shader_create(gpu, &sd, &ui->fs) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    SageGpuTextureDesc td;
    memset(&td, 0, sizeof(td));
    td.width = UI_ATLAS_W;
    td.height = UI_ATLAS_H;
    td.mip_levels = 1u;
    td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(gpu, &td, &ui->tex_atlas) != SAGE_OK ||
        sage_gpu_texture_upload(gpu, ui->tex_atlas, ui->atlas_rgba,
                                (size_t)UI_ATLAS_W * UI_ATLAS_H * 4u) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    SageGpuSamplerDesc smd;
    memset(&smd, 0, sizeof(smd));
    smd.min_filter = SAGE_GPU_FILTER_LINEAR;
    smd.mag_filter = SAGE_GPU_FILTER_LINEAR;
    smd.mip_filter = SAGE_GPU_FILTER_NEAREST;
    smd.address_u = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
    smd.address_v = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
    smd.address_w = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
    if (sage_gpu_sampler_create(gpu, &smd, &ui->samp_atlas) != SAGE_OK) return SAGE_ERR_RENDER;

    SageGpuBufferDesc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size_bytes = (uint64_t)ui->max_quads * 6u * sizeof(SageUiVertex);
    bd.usage = SAGE_GPU_BUFFER_VERTEX;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    if (sage_gpu_buffer_create(gpu, &bd, &ui->vb) != SAGE_OK) return SAGE_ERR_RENDER;

    SageGpuGraphicsPipelineDesc pd;
    memset(&pd, 0, sizeof(pd));
    pd.vertex_shader = ui->vs;
    pd.fragment_shader = ui->fs;
    pd.render_pass = render_pass;
    pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
    pd.cull_mode = SAGE_GPU_CULL_NONE;
    pd.depth_test = 0;
    pd.depth_write = 0;
    pd.blend_enable = 1;
    pd.push_constant_size = sizeof(UiPushConstants);
    pd.vertex_stride_bytes = sizeof(SageUiVertex);
    pd.vertex_attribute_count = 4u;
    pd.vertex_attributes[0].location = 0u; pd.vertex_attributes[0].offset_bytes = 0u;  pd.vertex_attributes[0].component_count = 2u;
    pd.vertex_attributes[1].location = 1u; pd.vertex_attributes[1].offset_bytes = 8u;  pd.vertex_attributes[1].component_count = 2u;
    pd.vertex_attributes[2].location = 2u; pd.vertex_attributes[2].offset_bytes = 16u; pd.vertex_attributes[2].component_count = 4u;
    pd.vertex_attributes[3].location = 3u; pd.vertex_attributes[3].offset_bytes = 32u; pd.vertex_attributes[3].component_count = 1u;
    pd.sampled_texture_count = 1u;
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &ui->pipe) != SAGE_OK) return SAGE_ERR_RENDER;

    ui->gpu_ready = 1;
    return SAGE_OK;
}

/* =========================================================================
 * Retained Tree Storage & Link Helpers
 * =========================================================================*/
static int32_t find_widget_idx(const SageUiContext* ui, SageUiId id) {
    if (!ui || id == 0u) return -1;
    for (uint32_t i = 0u; i < ui->max_widgets; ++i) {
        if (ui->widgets[i].kind != SAGE_UI_WIDGET_NONE && ui->widgets[i].id == id) {
            return (int32_t)i;
        }
    }
    return -1;
}

static UiWidget* find_widget(SageUiContext* ui, SageUiId id) {
    int32_t idx = find_widget_idx(ui, id);
    return idx >= 0 ? &ui->widgets[idx] : NULL;
}

static void tree_detach_idx(SageUiContext* ui, int32_t idx) {
    UiWidget* w = &ui->widgets[idx];
    if (!w->in_tree) return;
    int32_t p = w->parent_idx;
    int32_t prev = w->prev_sib_idx;
    int32_t next = w->next_sib_idx;

    if (prev >= 0) {
        ui->widgets[prev].next_sib_idx = next;
    } else if (p >= 0) {
        ui->widgets[p].first_child_idx = next;
    } else {
        ui->root_first_idx = next;
    }

    if (next >= 0) {
        ui->widgets[next].prev_sib_idx = prev;
    } else if (p >= 0) {
        ui->widgets[p].last_child_idx = prev;
    } else {
        ui->root_last_idx = prev;
    }

    w->in_tree = 0;
    w->parent_idx = -1;
    w->prev_sib_idx = -1;
    w->next_sib_idx = -1;
}

static void tree_attach_before_idx(SageUiContext* ui, int32_t parent_idx, int32_t child_idx, int32_t before_idx) {
    UiWidget* c = &ui->widgets[child_idx];
    c->in_tree = 1;
    c->parent_idx = parent_idx;

    if (before_idx >= 0) {
        UiWidget* b = &ui->widgets[before_idx];
        int32_t prev = b->prev_sib_idx;
        c->prev_sib_idx = prev;
        c->next_sib_idx = before_idx;
        b->prev_sib_idx = child_idx;
        if (prev >= 0) {
            ui->widgets[prev].next_sib_idx = child_idx;
        } else if (parent_idx >= 0) {
            ui->widgets[parent_idx].first_child_idx = child_idx;
        } else {
            ui->root_first_idx = child_idx;
        }
    } else {
        /* Append to end */
        int32_t last = (parent_idx >= 0) ? ui->widgets[parent_idx].last_child_idx : ui->root_last_idx;
        c->prev_sib_idx = last;
        c->next_sib_idx = -1;
        if (last >= 0) {
            ui->widgets[last].next_sib_idx = child_idx;
        } else if (parent_idx >= 0) {
            ui->widgets[parent_idx].first_child_idx = child_idx;
        } else {
            ui->root_first_idx = child_idx;
        }
        if (parent_idx >= 0) {
            ui->widgets[parent_idx].last_child_idx = child_idx;
        } else {
            ui->root_last_idx = child_idx;
        }
    }
}

static int tree_is_ancestor(const SageUiContext* ui, int32_t ancestor_idx, int32_t node_idx) {
    if (ancestor_idx < 0 || node_idx < 0) return 0;
    int32_t cur = node_idx;
    uint32_t guard = 0u;
    while (cur >= 0 && guard++ <= ui->max_widgets) {
        if (cur == ancestor_idx) return 1;
        cur = ui->widgets[cur].parent_idx;
    }
    return 0;
}

static int32_t alloc_widget_idx(SageUiContext* ui, SageUiWidgetKind kind) {
    if (!ui || !ui->widgets) return -1;
    for (uint32_t i = 0u; i < ui->max_widgets; ++i) {
        if (ui->widgets[i].kind == SAGE_UI_WIDGET_NONE) {
            UiWidget* w = &ui->widgets[i];
            memset(w, 0, sizeof(*w));
            w->id = ui->next_id++;
            if (w->id == 0u) w->id = ui->next_id++;
            w->kind = kind;
            w->visible = 1;
            w->layout = sage_ui_layout_default();
            w->parent_idx = -1;
            w->first_child_idx = -1;
            w->last_child_idx = -1;
            w->prev_sib_idx = -1;
            w->next_sib_idx = -1;
            /* Attach to root list by default for M11 flat compatibility */
            tree_attach_before_idx(ui, -1, (int32_t)i, -1);
            return (int32_t)i;
        }
    }
    return -1;
}

SageUiId sage_ui_add_panel(SageUiContext* ui, SageUiRect rect,
                           const float bg_rgba[4], const float border_rgba[4]) {
    int32_t idx = alloc_widget_idx(ui, SAGE_UI_WIDGET_PANEL);
    if (idx < 0) return 0u;
    UiWidget* w = &ui->widgets[idx];
    w->rect = rect;
    w->computed_rect = rect;
    if (bg_rgba) memcpy(w->color, bg_rgba, sizeof(float) * 4u);
    if (border_rgba) memcpy(w->color2, border_rgba, sizeof(float) * 4u);
    return w->id;
}

SageUiId sage_ui_add_label(SageUiContext* ui, float x, float y, float font_scale,
                           const char* text, const float color_rgba[4]) {
    int32_t idx = alloc_widget_idx(ui, SAGE_UI_WIDGET_LABEL);
    if (idx < 0) return 0u;
    UiWidget* w = &ui->widgets[idx];
    w->rect.x = x; w->rect.y = y;
    w->value = font_scale > 0.2f ? font_scale : 1.0f;
    ui_copy_str(w->text, sizeof(w->text), text);
    if (color_rgba) memcpy(w->color, color_rgba, sizeof(float) * 4u);
    else { w->color[0] = 1.0f; w->color[1] = 1.0f; w->color[2] = 1.0f; w->color[3] = 1.0f; }
    w->computed_rect = w->rect;
    return w->id;
}

SageUiId sage_ui_add_progress_bar(SageUiContext* ui, SageUiRect rect, float value_01,
                                  const float bg_rgba[4], const float fill_rgba[4]) {
    int32_t idx = alloc_widget_idx(ui, SAGE_UI_WIDGET_PROGRESS_BAR);
    if (idx < 0) return 0u;
    UiWidget* w = &ui->widgets[idx];
    w->rect = rect;
    w->computed_rect = rect;
    w->value = ui_clampf(value_01, 0.0f, 1.0f);
    if (bg_rgba) memcpy(w->color, bg_rgba, sizeof(float) * 4u);
    if (fill_rgba) memcpy(w->color2, fill_rgba, sizeof(float) * 4u);
    return w->id;
}

SageUiId sage_ui_add_button(SageUiContext* ui, SageUiRect rect, const char* label,
                            const float bg_rgba[4], const float hover_rgba[4]) {
    int32_t idx = alloc_widget_idx(ui, SAGE_UI_WIDGET_BUTTON);
    if (idx < 0) return 0u;
    UiWidget* w = &ui->widgets[idx];
    w->rect = rect;
    w->computed_rect = rect;
    w->focusable = 1;
    ui_copy_str(w->text, sizeof(w->text), label);
    if (bg_rgba) memcpy(w->color, bg_rgba, sizeof(float) * 4u);
    if (hover_rgba) memcpy(w->color2, hover_rgba, sizeof(float) * 4u);
    return w->id;
}

SageUiId sage_ui_add_radar(SageUiContext* ui, SageUiRect rect, float world_range_m) {
    int32_t idx = alloc_widget_idx(ui, SAGE_UI_WIDGET_RADAR);
    if (idx < 0) return 0u;
    UiWidget* w = &ui->widgets[idx];
    w->rect = rect;
    w->computed_rect = rect;
    w->value = world_range_m > 5.0f ? world_range_m : 40.0f;
    return w->id;
}

SageUiId sage_ui_add_toggle(SageUiContext* ui, SageUiRect rect, const char* label,
                            int32_t checked, const float bg_rgba[4], const float active_rgba[4]) {
    int32_t idx = alloc_widget_idx(ui, SAGE_UI_WIDGET_TOGGLE);
    if (idx < 0) return 0u;
    UiWidget* w = &ui->widgets[idx];
    w->rect = rect;
    w->computed_rect = rect;
    w->focusable = 1;
    w->checked = checked ? 1 : 0;
    w->value = w->checked ? 1.0f : 0.0f;
    ui_copy_str(w->text, sizeof(w->text), label);
    if (bg_rgba) {
        memcpy(w->color, bg_rgba, sizeof(float) * 4u);
    } else {
        w->color[0] = 0.14f; w->color[1] = 0.18f; w->color[2] = 0.24f; w->color[3] = 0.92f;
    }
    if (active_rgba) {
        memcpy(w->color2, active_rgba, sizeof(float) * 4u);
    } else {
        w->color2[0] = 0.22f; w->color2[1] = 0.78f; w->color2[2] = 0.45f; w->color2[3] = 1.0f;
    }
    return w->id;
}

SageUiId sage_ui_add_slider(SageUiContext* ui, SageUiRect rect, const char* label,
                            float min_val, float max_val, float value,
                            const float track_rgba[4], const float fill_rgba[4]) {
    int32_t idx = alloc_widget_idx(ui, SAGE_UI_WIDGET_SLIDER);
    if (idx < 0) return 0u;
    UiWidget* w = &ui->widgets[idx];
    w->rect = rect;
    w->computed_rect = rect;
    w->focusable = 1;
    if (max_val <= min_val) max_val = min_val + 1.0f;
    w->min_val = min_val;
    w->max_val = max_val;
    w->value = ui_clampf(value, min_val, max_val);
    ui_copy_str(w->text, sizeof(w->text), label);
    if (track_rgba) {
        memcpy(w->color, track_rgba, sizeof(float) * 4u);
    } else {
        w->color[0] = 0.12f; w->color[1] = 0.15f; w->color[2] = 0.20f; w->color[3] = 0.92f;
    }
    if (fill_rgba) {
        memcpy(w->color2, fill_rgba, sizeof(float) * 4u);
    } else {
        w->color2[0] = 0.26f; w->color2[1] = 0.68f; w->color2[2] = 0.96f; w->color2[3] = 1.0f;
    }
    return w->id;
}

static void destroy_subtree_idx(SageUiContext* ui, int32_t idx) {
    UiWidget* w = &ui->widgets[idx];
    while (w->first_child_idx >= 0) {
        int32_t child = w->first_child_idx;
        tree_detach_idx(ui, child);
        destroy_subtree_idx(ui, child);
    }
    if (ui->focused_id == w->id) {
        ui->focused_id = 0u;
        ui->focus_visible = 0;
    }
    if (ui->dragging_id == w->id) {
        ui->dragging_id = 0u;
    }
    w->kind = SAGE_UI_WIDGET_NONE;
    w->id = 0u;
    w->in_tree = 0;
    w->parent_idx = -1;
    w->first_child_idx = -1;
    w->last_child_idx = -1;
    w->prev_sib_idx = -1;
    w->next_sib_idx = -1;
}

void sage_ui_remove(SageUiContext* ui, SageUiId id) {
    int32_t idx = find_widget_idx(ui, id);
    if (idx < 0) return;
    tree_detach_idx(ui, idx);
    destroy_subtree_idx(ui, idx);
}

void sage_ui_clear(SageUiContext* ui) {
    if (!ui) return;
    memset(ui->widgets, 0, (size_t)ui->max_widgets * sizeof(UiWidget));
    ui->root_first_idx = -1;
    ui->root_last_idx = -1;
    ui->focused_id = 0u;
    ui->focus_visible = 0;
    ui->dragging_id = 0u;
    ui->event_head = 0u;
    ui->event_count = 0u;
    ui->vert_count = 0u;
    ui->quad_count = 0u;
    ui->clip_depth = 0u;
    ui->scissor_on = 0;
}

SageResult sage_ui_append_child(SageUiContext* ui, SageUiId parent_id, SageUiId child_id) {
    return sage_ui_insert_before(ui, parent_id, child_id, 0u);
}

SageResult sage_ui_insert_before(SageUiContext* ui, SageUiId parent_id, SageUiId child_id, SageUiId before_id) {
    if (!ui || child_id == 0u) return SAGE_ERR_ARGUMENT;
    int32_t c_idx = find_widget_idx(ui, child_id);
    if (c_idx < 0) return SAGE_ERR_NOT_FOUND;

    int32_t p_idx = -1;
    if (parent_id != 0u) {
        p_idx = find_widget_idx(ui, parent_id);
        if (p_idx < 0) return SAGE_ERR_NOT_FOUND;
        if (p_idx == c_idx || tree_is_ancestor(ui, c_idx, p_idx)) return SAGE_ERR_ARGUMENT;
    }

    int32_t b_idx = -1;
    if (before_id != 0u) {
        if (before_id == child_id) return SAGE_OK;
        b_idx = find_widget_idx(ui, before_id);
        if (b_idx < 0) return SAGE_ERR_NOT_FOUND;
        if (!ui->widgets[b_idx].in_tree || ui->widgets[b_idx].parent_idx != p_idx) {
            return SAGE_ERR_ARGUMENT;
        }
    }

    tree_detach_idx(ui, c_idx);
    tree_attach_before_idx(ui, p_idx, c_idx, b_idx);
    return SAGE_OK;
}

SageResult sage_ui_remove_child(SageUiContext* ui, SageUiId parent_id, SageUiId child_id) {
    if (!ui || child_id == 0u) return SAGE_ERR_ARGUMENT;
    int32_t c_idx = find_widget_idx(ui, child_id);
    if (c_idx < 0) return SAGE_ERR_NOT_FOUND;
    int32_t p_idx = -1;
    if (parent_id != 0u) {
        p_idx = find_widget_idx(ui, parent_id);
        if (p_idx < 0) return SAGE_ERR_NOT_FOUND;
    }
    if (!ui->widgets[c_idx].in_tree || ui->widgets[c_idx].parent_idx != p_idx) {
        return SAGE_ERR_ARGUMENT;
    }
    tree_detach_idx(ui, c_idx);
    return SAGE_OK;
}

SageUiId sage_ui_get_parent(const SageUiContext* ui, SageUiId id) {
    int32_t idx = find_widget_idx(ui, id);
    if (idx < 0 || !ui->widgets[idx].in_tree) return 0u;
    int32_t p = ui->widgets[idx].parent_idx;
    return p >= 0 ? ui->widgets[p].id : 0u;
}

uint32_t sage_ui_get_child_count(const SageUiContext* ui, SageUiId id) {
    if (!ui) return 0u;
    int32_t cur = -1;
    if (id == 0u) {
        cur = ui->root_first_idx;
    } else {
        int32_t idx = find_widget_idx(ui, id);
        if (idx < 0) return 0u;
        cur = ui->widgets[idx].first_child_idx;
    }
    uint32_t count = 0u;
    while (cur >= 0 && count <= ui->max_widgets) {
        count++;
        cur = ui->widgets[cur].next_sib_idx;
    }
    return count;
}

SageUiId sage_ui_get_child_at(const SageUiContext* ui, SageUiId id, uint32_t index) {
    if (!ui) return 0u;
    int32_t cur = -1;
    if (id == 0u) {
        cur = ui->root_first_idx;
    } else {
        int32_t idx = find_widget_idx(ui, id);
        if (idx < 0) return 0u;
        cur = ui->widgets[idx].first_child_idx;
    }
    uint32_t i = 0u;
    while (cur >= 0 && i <= ui->max_widgets) {
        if (i == index) return ui->widgets[cur].id;
        i++;
        cur = ui->widgets[cur].next_sib_idx;
    }
    return 0u;
}

/* =========================================================================
 * Property Mutators & Queries
 * =========================================================================*/
void sage_ui_set_visible(SageUiContext* ui, SageUiId id, int32_t visible) {
    UiWidget* w = find_widget(ui, id);
    if (w) w->visible = visible ? 1 : 0;
}

void sage_ui_set_rect(SageUiContext* ui, SageUiId id, SageUiRect rect) {
    UiWidget* w = find_widget(ui, id);
    if (w) w->rect = rect;
}

void sage_ui_set_text(SageUiContext* ui, SageUiId id, const char* text) {
    UiWidget* w = find_widget(ui, id);
    if (w) ui_copy_str(w->text, sizeof(w->text), text);
}

void sage_ui_set_color(SageUiContext* ui, SageUiId id, const float rgba[4]) {
    UiWidget* w = find_widget(ui, id);
    if (w && rgba) memcpy(w->color, rgba, sizeof(float) * 4u);
}

void sage_ui_set_color2(SageUiContext* ui, SageUiId id, const float rgba[4]) {
    UiWidget* w = find_widget(ui, id);
    if (w && rgba) memcpy(w->color2, rgba, sizeof(float) * 4u);
}

void sage_ui_set_progress(SageUiContext* ui, SageUiId id, float value_01) {
    UiWidget* w = find_widget(ui, id);
    if (w) w->value = ui_clampf(value_01, 0.0f, 1.0f);
}

void sage_ui_set_value(SageUiContext* ui, SageUiId id, float value) {
    UiWidget* w = find_widget(ui, id);
    if (!w) return;
    if (w->kind == SAGE_UI_WIDGET_SLIDER) {
        w->value = ui_clampf(value, w->min_val, w->max_val);
    } else if (w->kind == SAGE_UI_WIDGET_PROGRESS_BAR) {
        w->value = ui_clampf(value, 0.0f, 1.0f);
    } else if (w->kind == SAGE_UI_WIDGET_TOGGLE) {
        w->checked = (value >= 0.5f) ? 1 : 0;
        w->value = w->checked ? 1.0f : 0.0f;
    } else if (w->kind == SAGE_UI_WIDGET_LABEL) {
        w->value = value > 0.2f ? value : 1.0f;
    } else {
        w->value = value;
    }
}

float sage_ui_get_value(const SageUiContext* ui, SageUiId id) {
    int32_t idx = find_widget_idx(ui, id);
    return idx >= 0 ? ui->widgets[idx].value : 0.0f;
}

void sage_ui_set_slider_range(SageUiContext* ui, SageUiId id, float min_val, float max_val) {
    UiWidget* w = find_widget(ui, id);
    if (!w || w->kind != SAGE_UI_WIDGET_SLIDER) return;
    if (max_val <= min_val) max_val = min_val + 1.0f;
    w->min_val = min_val;
    w->max_val = max_val;
    w->value = ui_clampf(w->value, min_val, max_val);
}

void sage_ui_set_toggle(SageUiContext* ui, SageUiId id, int32_t checked) {
    UiWidget* w = find_widget(ui, id);
    if (!w || w->kind != SAGE_UI_WIDGET_TOGGLE) return;
    w->checked = checked ? 1 : 0;
    w->value = w->checked ? 1.0f : 0.0f;
}

int32_t sage_ui_get_toggle(const SageUiContext* ui, SageUiId id) {
    int32_t idx = find_widget_idx(ui, id);
    return (idx >= 0 && ui->widgets[idx].kind == SAGE_UI_WIDGET_TOGGLE) ? ui->widgets[idx].checked : 0;
}

void sage_ui_set_layout(SageUiContext* ui, SageUiId id, const SageUiLayout* layout) {
    UiWidget* w = find_widget(ui, id);
    if (w && layout) w->layout = *layout;
}

int32_t sage_ui_get_layout(const SageUiContext* ui, SageUiId id, SageUiLayout* out_layout) {
    int32_t idx = find_widget_idx(ui, id);
    if (idx < 0 || !out_layout) return 0;
    *out_layout = ui->widgets[idx].layout;
    return 1;
}

void sage_ui_set_scroll(SageUiContext* ui, SageUiId id, float scroll_x, float scroll_y) {
    UiWidget* w = find_widget(ui, id);
    if (!w) return;
    w->layout.scroll_x = scroll_x > 0.0f ? scroll_x : 0.0f;
    w->layout.scroll_y = scroll_y > 0.0f ? scroll_y : 0.0f;
}

int32_t sage_ui_get_computed_rect(const SageUiContext* ui, SageUiId id, SageUiRect* out_rect) {
    int32_t idx = find_widget_idx(ui, id);
    if (idx < 0 || !out_rect) return 0;
    *out_rect = ui->widgets[idx].computed_rect;
    return 1;
}

void sage_ui_set_focusable(SageUiContext* ui, SageUiId id, int32_t focusable) {
    UiWidget* w = find_widget(ui, id);
    if (w) w->focusable = focusable ? 1 : 0;
}

/* =========================================================================
 * Focus Management
 * =========================================================================*/
static void set_focus_internal(SageUiContext* ui, SageUiId id, int32_t visible_ring) {
    if (!ui) return;
    if (id != 0u) {
        int32_t idx = find_widget_idx(ui, id);
        if (idx < 0 || !ui->widgets[idx].visible || !ui->widgets[idx].in_tree) {
            id = 0u;
        }
    }
    if (ui->focused_id != id) {
        if (ui->focused_id != 0u) {
            push_event(ui, SAGE_UI_EVENT_FOCUS_LOSS, ui->focused_id, 0.0f, 0);
        }
        ui->focused_id = id;
        if (ui->focused_id != 0u) {
            push_event(ui, SAGE_UI_EVENT_FOCUS_GAIN, ui->focused_id, 0.0f, 0);
        }
    }
    ui->focus_visible = (ui->focused_id != 0u && visible_ring) ? 1 : 0;
}

void sage_ui_set_focus(SageUiContext* ui, SageUiId id) {
    set_focus_internal(ui, id, id != 0u ? 1 : 0);
}

SageUiId sage_ui_get_focus(const SageUiContext* ui) {
    return ui ? ui->focused_id : 0u;
}

static void collect_focusables_rec(const SageUiContext* ui, int32_t idx,
                                   SageUiId* first_id, SageUiId* last_id,
                                   SageUiId* prev_of_cur, SageUiId* next_of_cur,
                                   SageUiId* running_prev, int* saw_cur) {
    const UiWidget* w = &ui->widgets[idx];
    if (!w->visible) return;
    if (w->focusable) {
        if (*first_id == 0u) *first_id = w->id;
        *last_id = w->id;
        if (*saw_cur && *next_of_cur == 0u) *next_of_cur = w->id;
        if (w->id == ui->focused_id) {
            *prev_of_cur = *running_prev;
            *saw_cur = 1;
        }
        *running_prev = w->id;
    }
    for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
        collect_focusables_rec(ui, c, first_id, last_id, prev_of_cur, next_of_cur, running_prev, saw_cur);
    }
}

SageUiId sage_ui_focus_next(SageUiContext* ui) {
    if (!ui) return 0u;
    SageUiId first = 0u, last = 0u, prev = 0u, next = 0u, run_prev = 0u;
    int saw = 0;
    for (int32_t r = ui->root_first_idx; r >= 0; r = ui->widgets[r].next_sib_idx) {
        collect_focusables_rec(ui, r, &first, &last, &prev, &next, &run_prev, &saw);
    }
    SageUiId target = (saw && next != 0u) ? next : first;
    set_focus_internal(ui, target, target != 0u ? 1 : 0);
    return ui->focused_id;
}

SageUiId sage_ui_focus_prev(SageUiContext* ui) {
    if (!ui) return 0u;
    SageUiId first = 0u, last = 0u, prev = 0u, next = 0u, run_prev = 0u;
    int saw = 0;
    for (int32_t r = ui->root_first_idx; r >= 0; r = ui->widgets[r].next_sib_idx) {
        collect_focusables_rec(ui, r, &first, &last, &prev, &next, &run_prev, &saw);
    }
    SageUiId target = (saw && prev != 0u) ? prev : last;
    set_focus_internal(ui, target, target != 0u ? 1 : 0);
    return ui->focused_id;
}

int32_t sage_ui_activate_focused(SageUiContext* ui) {
    if (!ui || ui->focused_id == 0u) return 0;
    UiWidget* w = find_widget(ui, ui->focused_id);
    if (!w || !w->visible || !w->in_tree) return 0;
    if (w->kind == SAGE_UI_WIDGET_BUTTON) {
        w->clicked = 1;
        push_event(ui, SAGE_UI_EVENT_CLICK, w->id, 1.0f, 1);
        return 1;
    } else if (w->kind == SAGE_UI_WIDGET_TOGGLE) {
        w->checked = w->checked ? 0 : 1;
        w->value = w->checked ? 1.0f : 0.0f;
        w->clicked = 1;
        push_event(ui, SAGE_UI_EVENT_TOGGLE_CHANGE, w->id, w->value, w->checked);
        return 1;
    }
    return 0;
}

int32_t sage_ui_poll_event(SageUiContext* ui, SageUiEvent* out_event) {
    if (!ui || !out_event || ui->event_count == 0u) return 0;
    *out_event = ui->events[ui->event_head];
    ui->event_head = (ui->event_head + 1u) % ui->max_events;
    ui->event_count--;
    return 1;
}

uint32_t sage_ui_pending_event_count(const SageUiContext* ui) {
    return ui ? ui->event_count : 0u;
}

void sage_ui_clear_events(SageUiContext* ui) {
    if (!ui) return;
    ui->event_head = 0u;
    ui->event_count = 0u;
}

/* =========================================================================
 * Radar & Inspector Mutators
 * =========================================================================*/
void sage_ui_radar_set_player(SageUiContext* ui, SageUiId radar_id,
                              float world_x, float world_z, float yaw_rad) {
    UiWidget* w = find_widget(ui, radar_id);
    if (!w || w->kind != SAGE_UI_WIDGET_RADAR) return;
    w->player_x = world_x; w->player_z = world_z; w->player_yaw = yaw_rad;
}

void sage_ui_radar_clear_blips(SageUiContext* ui, SageUiId radar_id) {
    UiWidget* w = find_widget(ui, radar_id);
    if (w && w->kind == SAGE_UI_WIDGET_RADAR) w->blip_count = 0u;
}

void sage_ui_radar_add_blip(SageUiContext* ui, SageUiId radar_id, const SageUiRadarBlip* blip) {
    UiWidget* w = find_widget(ui, radar_id);
    if (!w || w->kind != SAGE_UI_WIDGET_RADAR || !blip || w->blip_count >= SAGE_UI_MAX_RADAR_BLIPS) return;
    w->blips[w->blip_count++] = *blip;
}

void sage_ui_set_debug_inspector(SageUiContext* ui, int32_t enabled, const SageUiDebugMetrics* metrics) {
    if (!ui) return;
    ui->inspector_enabled = enabled ? 1 : 0;
    if (metrics) ui->inspector_metrics = *metrics;
}

/* =========================================================================
 * Built-In Two-Pass Pure-C99 Flexbox Layout Engine
 * =========================================================================*/
static void widget_natural_size(const UiWidget* w, float* out_w, float* out_h) {
    float nw = w->rect.w;
    float nh = w->rect.h;
    if (w->kind == SAGE_UI_WIDGET_LABEL) {
        float sc = w->value > 0.2f ? w->value : 1.0f;
        if (nw <= 0.0f) nw = sage_ui_text_width(sc, w->text);
        if (nh <= 0.0f) nh = sage_ui_text_height(sc);
    } else if (w->kind == SAGE_UI_WIDGET_BUTTON) {
        if (nw <= 0.0f) nw = sage_ui_text_width(1.0f, w->text) + 20.0f;
        if (nh <= 0.0f) nh = 28.0f;
    } else if (w->kind == SAGE_UI_WIDGET_TOGGLE) {
        if (nw <= 0.0f) nw = sage_ui_text_width(1.0f, w->text) + 34.0f;
        if (nh <= 0.0f) nh = 24.0f;
    } else if (w->kind == SAGE_UI_WIDGET_SLIDER) {
        if (nw <= 0.0f) nw = 180.0f;
        if (nh <= 0.0f) nh = 26.0f;
    }
    *out_w = nw;
    *out_h = nh;
}

/* Pass 1: Bottom-up intrinsic sizing */
static void layout_measure_rec(SageUiContext* ui, int32_t idx) {
    UiWidget* w = &ui->widgets[idx];
    if (!w->visible) {
        w->intrinsic_w = 0.0f;
        w->intrinsic_h = 0.0f;
        return;
    }

    float content_w = 0.0f;
    float content_h = 0.0f;
    uint32_t rel_count = 0u;
    const int is_row = (w->layout.direction == SAGE_UI_FLEX_ROW);

    for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
        layout_measure_rec(ui, c);
        const UiWidget* cw = &ui->widgets[c];
        if (!cw->visible || cw->layout.position != SAGE_UI_POS_RELATIVE) continue;

        if (w->layout.mode == SAGE_UI_LAYOUT_FLEX) {
            if (is_row) {
                content_w += cw->intrinsic_w;
                if (cw->intrinsic_h > content_h) content_h = cw->intrinsic_h;
            } else {
                if (cw->intrinsic_w > content_w) content_w = cw->intrinsic_w;
                content_h += cw->intrinsic_h;
            }
            rel_count++;
        } else {
            float rx = cw->rect.x + cw->intrinsic_w;
            float ry = cw->rect.y + cw->intrinsic_h;
            if (rx > content_w) content_w = rx;
            if (ry > content_h) content_h = ry;
        }
    }

    if (w->layout.mode == SAGE_UI_LAYOUT_FLEX && rel_count > 1u) {
        float total_gap = w->layout.gap * (float)(rel_count - 1u);
        if (is_row) content_w += total_gap;
        else content_h += total_gap;
    }

    content_w += w->layout.pad_left + w->layout.pad_right;
    content_h += w->layout.pad_top + w->layout.pad_bottom;

    float nat_w = 0.0f, nat_h = 0.0f;
    widget_natural_size(w, &nat_w, &nat_h);
    if (rel_count == 0u && w->first_child_idx < 0) {
        if (nat_w > content_w) content_w = nat_w;
        if (nat_h > content_h) content_h = nat_h;
    }

    float iw = 0.0f;
    switch (w->layout.width_mode) {
        case SAGE_UI_SIZE_FIXED:
            iw = w->layout.width > 0.0f ? w->layout.width : nat_w;
            break;
        case SAGE_UI_SIZE_FIT:
            iw = content_w;
            break;
        case SAGE_UI_SIZE_GROW:
            iw = w->layout.width > 0.0f ? w->layout.width : content_w;
            break;
        case SAGE_UI_SIZE_PERCENT:
            iw = w->layout.min_width;
            break;
    }

    float ih = 0.0f;
    switch (w->layout.height_mode) {
        case SAGE_UI_SIZE_FIXED:
            ih = w->layout.height > 0.0f ? w->layout.height : nat_h;
            break;
        case SAGE_UI_SIZE_FIT:
            ih = content_h;
            break;
        case SAGE_UI_SIZE_GROW:
            ih = w->layout.height > 0.0f ? w->layout.height : content_h;
            break;
        case SAGE_UI_SIZE_PERCENT:
            ih = w->layout.min_height;
            break;
    }

    w->intrinsic_w = ui_clamp_dim(iw, w->layout.min_width, w->layout.max_width);
    w->intrinsic_h = ui_clamp_dim(ih, w->layout.min_height, w->layout.max_height);
}

static float resolve_axis_size(SageUiSizeMode mode, float spec, float fallback_rect,
                               float intrinsic, float avail, float min_v, float max_v) {
    float v = 0.0f;
    switch (mode) {
        case SAGE_UI_SIZE_FIXED:
            v = spec > 0.0f ? spec : fallback_rect;
            break;
        case SAGE_UI_SIZE_FIT:
            v = intrinsic;
            break;
        case SAGE_UI_SIZE_GROW:
            v = avail;
            break;
        case SAGE_UI_SIZE_PERCENT:
            v = (spec * 0.01f) * avail;
            break;
    }
    return ui_clamp_dim(v, min_v, max_v);
}

/* Pass 2: Top-down flexbox & manual placement */
static void layout_place_children_rec(SageUiContext* ui, int32_t idx) {
    UiWidget* w = &ui->widgets[idx];
    if (!w->visible || w->first_child_idx < 0) return;

    float cx = w->computed_rect.x + w->layout.pad_left;
    float cy = w->computed_rect.y + w->layout.pad_top;
    float cw = w->computed_rect.w - w->layout.pad_left - w->layout.pad_right;
    float ch = w->computed_rect.h - w->layout.pad_top - w->layout.pad_bottom;
    if (cw < 0.0f) cw = 0.0f;
    if (ch < 0.0f) ch = 0.0f;

    if (w->layout.mode == SAGE_UI_LAYOUT_MANUAL) {
        for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
            UiWidget* ch_w = &ui->widgets[c];
            if (!ch_w->visible) continue;
            float nat_w = 0.0f, nat_h = 0.0f;
            widget_natural_size(ch_w, &nat_w, &nat_h);
            float sx = (ch_w->layout.position == SAGE_UI_POS_RELATIVE) ? w->layout.scroll_x : 0.0f;
            float sy = (ch_w->layout.position == SAGE_UI_POS_RELATIVE) ? w->layout.scroll_y : 0.0f;
            ch_w->computed_rect.x = cx - sx + ch_w->rect.x;
            ch_w->computed_rect.y = cy - sy + ch_w->rect.y;
            ch_w->computed_rect.w = resolve_axis_size(ch_w->layout.width_mode, ch_w->layout.width,
                                                      nat_w, ch_w->intrinsic_w,
                                                      cw > ch_w->rect.x ? (cw - ch_w->rect.x) : 0.0f,
                                                      ch_w->layout.min_width, ch_w->layout.max_width);
            ch_w->computed_rect.h = resolve_axis_size(ch_w->layout.height_mode, ch_w->layout.height,
                                                      nat_h, ch_w->intrinsic_h,
                                                      ch > ch_w->rect.y ? (ch - ch_w->rect.y) : 0.0f,
                                                      ch_w->layout.min_height, ch_w->layout.max_height);
            layout_place_children_rec(ui, c);
        }
        return;
    }

    /* FLEX container */
    const int is_row = (w->layout.direction == SAGE_UI_FLEX_ROW);
    const float avail_main = is_row ? cw : ch;
    const float avail_cross = is_row ? ch : cw;
    uint32_t rel_count = 0u;
    float base_sum = 0.0f;

    for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
        UiWidget* ch_w = &ui->widgets[c];
        if (!ch_w->visible) continue;

        float nat_w = 0.0f, nat_h = 0.0f;
        widget_natural_size(ch_w, &nat_w, &nat_h);

        if (ch_w->layout.position == SAGE_UI_POS_ABSOLUTE) {
            ch_w->computed_rect.x = cx + ch_w->rect.x;
            ch_w->computed_rect.y = cy + ch_w->rect.y;
            ch_w->computed_rect.w = resolve_axis_size(ch_w->layout.width_mode, ch_w->layout.width,
                                                      nat_w, ch_w->intrinsic_w, cw,
                                                      ch_w->layout.min_width, ch_w->layout.max_width);
            ch_w->computed_rect.h = resolve_axis_size(ch_w->layout.height_mode, ch_w->layout.height,
                                                      nat_h, ch_w->intrinsic_h, ch,
                                                      ch_w->layout.min_height, ch_w->layout.max_height);
            layout_place_children_rec(ui, c);
            continue;
        }

        SageUiSizeMode m_mode = is_row ? ch_w->layout.width_mode : ch_w->layout.height_mode;
        float m_spec = is_row ? ch_w->layout.width : ch_w->layout.height;
        float m_nat = is_row ? nat_w : nat_h;
        float m_intr = is_row ? ch_w->intrinsic_w : ch_w->intrinsic_h;
        float m_min = is_row ? ch_w->layout.min_width : ch_w->layout.min_height;
        float m_max = is_row ? ch_w->layout.max_width : ch_w->layout.max_height;

        float base_m = 0.0f;
        if (m_mode == SAGE_UI_SIZE_FIXED) {
            base_m = m_spec > 0.0f ? m_spec : m_nat;
        } else if (m_mode == SAGE_UI_SIZE_FIT) {
            base_m = m_intr;
        } else if (m_mode == SAGE_UI_SIZE_PERCENT) {
            base_m = (m_spec * 0.01f) * avail_main;
        } else { /* SAGE_UI_SIZE_GROW */
            base_m = m_spec > 0.0f ? m_spec : 0.0f;
        }
        base_m = ui_clamp_dim(base_m, m_min, m_max);

        ch_w->flex_main = base_m;
        if (ch_w->layout.flex_grow > 0.0f) {
            ch_w->flex_grow_eff = ch_w->layout.flex_grow;
        } else if (m_mode == SAGE_UI_SIZE_GROW) {
            ch_w->flex_grow_eff = 1.0f;
        } else {
            ch_w->flex_grow_eff = 0.0f;
        }
        ch_w->flex_shrink_eff = ch_w->layout.flex_shrink > 0.0f ? ch_w->layout.flex_shrink : 0.0f;
        ch_w->flex_frozen = 0u;

        base_sum += base_m;
        rel_count++;
    }

    if (rel_count == 0u) return;

    const float total_gaps = (rel_count > 1u) ? w->layout.gap * (float)(rel_count - 1u) : 0.0f;
    float free_space = avail_main - (base_sum + total_gaps);

    /* Iterative flex distribution (handles min/max clamping cleanly, bounded to 4 passes) */
    if (free_space > 0.001f) {
        for (int pass = 0; pass < 4; ++pass) {
            float total_grow = 0.0f;
            float used = total_gaps;
            for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
                UiWidget* ch_w = &ui->widgets[c];
                if (!ch_w->visible || ch_w->layout.position != SAGE_UI_POS_RELATIVE) continue;
                used += ch_w->flex_main;
                if (!ch_w->flex_frozen && ch_w->flex_grow_eff > 0.0f) {
                    total_grow += ch_w->flex_grow_eff;
                }
            }
            float rem = avail_main - used;
            if (rem <= 0.001f || total_grow <= 0.0f) break;
            int clamped_any = 0;
            for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
                UiWidget* ch_w = &ui->widgets[c];
                if (!ch_w->visible || ch_w->layout.position != SAGE_UI_POS_RELATIVE) continue;
                if (ch_w->flex_frozen || ch_w->flex_grow_eff <= 0.0f) continue;
                float m_max = is_row ? ch_w->layout.max_width : ch_w->layout.max_height;
                float share = rem * (ch_w->flex_grow_eff / total_grow);
                float next_m = ch_w->flex_main + share;
                if (m_max > 0.0f && next_m > m_max) {
                    ch_w->flex_main = m_max;
                    ch_w->flex_frozen = 1u;
                    clamped_any = 1;
                } else {
                    ch_w->flex_main = next_m;
                }
            }
            if (!clamped_any) break;
        }
    } else if (free_space < -0.001f) {
        for (int pass = 0; pass < 4; ++pass) {
            float total_shrink_w = 0.0f;
            float used = total_gaps;
            for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
                UiWidget* ch_w = &ui->widgets[c];
                if (!ch_w->visible || ch_w->layout.position != SAGE_UI_POS_RELATIVE) continue;
                used += ch_w->flex_main;
                if (!ch_w->flex_frozen && ch_w->flex_shrink_eff > 0.0f && ch_w->flex_main > 0.0f) {
                    total_shrink_w += ch_w->flex_shrink_eff * ch_w->flex_main;
                }
            }
            float overflow = used - avail_main;
            if (overflow <= 0.001f || total_shrink_w <= 0.0f) break;
            int clamped_any = 0;
            for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
                UiWidget* ch_w = &ui->widgets[c];
                if (!ch_w->visible || ch_w->layout.position != SAGE_UI_POS_RELATIVE) continue;
                if (ch_w->flex_frozen || ch_w->flex_shrink_eff <= 0.0f || ch_w->flex_main <= 0.0f) continue;
                float m_min = is_row ? ch_w->layout.min_width : ch_w->layout.min_height;
                float wgt = ch_w->flex_shrink_eff * ch_w->flex_main;
                float cut = overflow * (wgt / total_shrink_w);
                float next_m = ch_w->flex_main - cut;
                if (next_m < m_min) {
                    ch_w->flex_main = m_min;
                    ch_w->flex_frozen = 1u;
                    clamped_any = 1;
                } else {
                    ch_w->flex_main = next_m;
                }
            }
            if (!clamped_any) break;
        }
    }

    float final_used = total_gaps;
    for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
        const UiWidget* ch_w = &ui->widgets[c];
        if (!ch_w->visible || ch_w->layout.position != SAGE_UI_POS_RELATIVE) continue;
        final_used += ch_w->flex_main;
    }
    float leftover = avail_main - final_used;
    if (leftover < 0.0f) leftover = 0.0f;

    float cursor = 0.0f;
    float extra_gap = 0.0f;
    switch (w->layout.justify_content) {
        case SAGE_UI_JUSTIFY_START:
            cursor = 0.0f; extra_gap = 0.0f; break;
        case SAGE_UI_JUSTIFY_CENTER:
            cursor = leftover * 0.5f; extra_gap = 0.0f; break;
        case SAGE_UI_JUSTIFY_END:
            cursor = leftover; extra_gap = 0.0f; break;
        case SAGE_UI_JUSTIFY_SPACE_BETWEEN:
            cursor = 0.0f;
            extra_gap = (rel_count > 1u) ? (leftover / (float)(rel_count - 1u)) : 0.0f;
            break;
        case SAGE_UI_JUSTIFY_SPACE_AROUND: {
            float slot = leftover / (float)rel_count;
            cursor = slot * 0.5f;
            extra_gap = slot;
            break;
        }
    }

    for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
        UiWidget* ch_w = &ui->widgets[c];
        if (!ch_w->visible || ch_w->layout.position != SAGE_UI_POS_RELATIVE) continue;

        float nat_w = 0.0f, nat_h = 0.0f;
        widget_natural_size(ch_w, &nat_w, &nat_h);

        SageUiSizeMode c_mode = is_row ? ch_w->layout.height_mode : ch_w->layout.width_mode;
        float c_spec = is_row ? ch_w->layout.height : ch_w->layout.width;
        float c_nat = is_row ? nat_h : nat_w;
        float c_intr = is_row ? ch_w->intrinsic_h : ch_w->intrinsic_w;
        float c_min = is_row ? ch_w->layout.min_height : ch_w->layout.min_width;
        float c_max = is_row ? ch_w->layout.max_height : ch_w->layout.max_width;

        float final_cross = 0.0f;
        if (c_mode == SAGE_UI_SIZE_GROW) {
            final_cross = avail_cross;
        } else if (c_mode == SAGE_UI_SIZE_PERCENT) {
            final_cross = (c_spec * 0.01f) * avail_cross;
        } else if (c_mode == SAGE_UI_SIZE_FIT) {
            final_cross = (w->layout.align_items == SAGE_UI_ALIGN_STRETCH) ? avail_cross : c_intr;
        } else { /* FIXED */
            float fixed_c = c_spec > 0.0f ? c_spec : c_nat;
            if (w->layout.align_items == SAGE_UI_ALIGN_STRETCH && c_spec <= 0.0f &&
                (is_row ? ch_w->rect.h : ch_w->rect.w) <= 0.0f) {
                final_cross = avail_cross;
            } else {
                final_cross = fixed_c;
            }
        }
        final_cross = ui_clamp_dim(final_cross, c_min, c_max);

        float cross_off = 0.0f;
        if (w->layout.align_items == SAGE_UI_ALIGN_CENTER) {
            cross_off = (avail_cross - final_cross) * 0.5f;
        } else if (w->layout.align_items == SAGE_UI_ALIGN_END) {
            cross_off = avail_cross - final_cross;
        }

        if (is_row) {
            ch_w->computed_rect.x = cx - w->layout.scroll_x + cursor;
            ch_w->computed_rect.y = cy - w->layout.scroll_y + cross_off;
            ch_w->computed_rect.w = ch_w->flex_main;
            ch_w->computed_rect.h = final_cross;
        } else {
            ch_w->computed_rect.x = cx - w->layout.scroll_x + cross_off;
            ch_w->computed_rect.y = cy - w->layout.scroll_y + cursor;
            ch_w->computed_rect.w = final_cross;
            ch_w->computed_rect.h = ch_w->flex_main;
        }

        cursor += ch_w->flex_main + w->layout.gap + extra_gap;
        layout_place_children_rec(ui, c);
    }
}

static void solve_layout(SageUiContext* ui, float vw, float vh) {
    /* Pass 1: Bottom-up intrinsic measurement */
    for (int32_t r = ui->root_first_idx; r >= 0; r = ui->widgets[r].next_sib_idx) {
        layout_measure_rec(ui, r);
    }
    /* Pass 2: Top-down placement */
    for (int32_t r = ui->root_first_idx; r >= 0; r = ui->widgets[r].next_sib_idx) {
        UiWidget* w = &ui->widgets[r];
        if (!w->visible) continue;
        float nat_w = 0.0f, nat_h = 0.0f;
        widget_natural_size(w, &nat_w, &nat_h);
        w->computed_rect.x = w->rect.x;
        w->computed_rect.y = w->rect.y;
        w->computed_rect.w = resolve_axis_size(w->layout.width_mode, w->layout.width,
                                               nat_w, w->intrinsic_w,
                                               vw > w->rect.x ? (vw - w->rect.x) : 0.0f,
                                               w->layout.min_width, w->layout.max_width);
        w->computed_rect.h = resolve_axis_size(w->layout.height_mode, w->layout.height,
                                               nat_h, w->intrinsic_h,
                                               vh > w->rect.y ? (vh - w->rect.y) : 0.0f,
                                               w->layout.min_height, w->layout.max_height);
        layout_place_children_rec(ui, r);
    }
}

/* =========================================================================
 * Tree Interaction, Rendering & Update
 * =========================================================================*/
static void find_scroll_target_rec(SageUiContext* ui, int32_t idx, float mx, float my,
                                   int has_clip, SageUiRect clip_r, int32_t* out_idx) {
    UiWidget* w = &ui->widgets[idx];
    if (!w->visible) return;
    SageUiRect hit_r = has_clip ? rect_intersect(clip_r, w->computed_rect) : w->computed_rect;
    if (w->layout.clip_children && point_in_rect(mx, my, hit_r)) {
        *out_idx = idx;
    }
    int child_has_clip = has_clip;
    SageUiRect child_clip = clip_r;
    if (w->layout.clip_children) {
        child_has_clip = 1;
        child_clip = hit_r;
    }
    for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
        find_scroll_target_rec(ui, c, mx, my, child_has_clip, child_clip, out_idx);
    }
}

static void update_and_draw_rec(SageUiContext* ui, int32_t idx,
                                float mx, float my, int click, int mouse_down,
                                int has_clip, SageUiRect clip_r,
                                uint32_t* active_w, uint32_t* clicked_b) {
    UiWidget* w = &ui->widgets[idx];
    if (!w->visible) return;
    (*active_w)++;

    const SageUiRect r = w->computed_rect;
    const SageUiRect hit_r = has_clip ? rect_intersect(clip_r, r) : r;

    w->prev_hovered = w->hovered;
    w->hovered = 0;
    w->clicked = 0;

    if (w->kind == SAGE_UI_WIDGET_PANEL) {
        push_solid_rect(ui, r.x, r.y, r.w, r.h, w->color);
        push_border_rect(ui, r, 2.0f, w->color2);
    } else if (w->kind == SAGE_UI_WIDGET_LABEL) {
        push_text(ui, r.x, r.y, w->value, w->text, w->color);
    } else if (w->kind == SAGE_UI_WIDGET_PROGRESS_BAR) {
        const float border[4] = { 0.85f, 0.88f, 0.92f, 0.70f };
        push_solid_rect(ui, r.x, r.y, r.w, r.h, w->color);
        push_solid_rect(ui, r.x + 2.0f, r.y + 2.0f,
                        (r.w - 4.0f) * ui_clampf(w->value, 0.0f, 1.0f),
                        r.h - 4.0f, w->color2);
        push_border_rect(ui, r, 1.5f, border);
    } else if (w->kind == SAGE_UI_WIDGET_BUTTON) {
        if (point_in_rect(mx, my, hit_r)) {
            w->hovered = 1;
            if (click) {
                w->clicked = 1;
                (*clicked_b)++;
                set_focus_internal(ui, w->id, 0);
                push_event(ui, SAGE_UI_EVENT_CLICK, w->id, 1.0f, 0);
            }
        }
        const float* bg = w->hovered ? w->color2 : w->color;
        const float bdr[4] = { 0.95f, 0.95f, 0.98f, w->hovered ? 0.95f : 0.55f };
        const float txt[4] = { 0.98f, 0.98f, 1.0f, 1.0f };
        push_solid_rect(ui, r.x, r.y, r.w, r.h, bg);
        push_border_rect(ui, r, 2.0f, bdr);
        push_text(ui, r.x + 10.0f, r.y + (r.h - 14.0f) * 0.5f, 1.0f, w->text, txt);
    } else if (w->kind == SAGE_UI_WIDGET_TOGGLE) {
        if (point_in_rect(mx, my, hit_r)) {
            w->hovered = 1;
            if (click) {
                w->clicked = 1;
                w->checked = w->checked ? 0 : 1;
                w->value = w->checked ? 1.0f : 0.0f;
                (*clicked_b)++;
                set_focus_internal(ui, w->id, 0);
                push_event(ui, SAGE_UI_EVENT_TOGGLE_CHANGE, w->id, w->value, w->checked);
            }
        }
        float box_sz = r.h < 20.0f ? (r.h > 8.0f ? r.h - 2.0f : 8.0f) : 18.0f;
        float bx = r.x + 2.0f;
        float by = r.y + (r.h - box_sz) * 0.5f;
        SageUiRect box_r = { bx, by, box_sz, box_sz };
        const float bdr[4] = { 0.90f, 0.92f, 0.96f, w->hovered ? 0.95f : 0.65f };
        const float txt[4] = { 0.96f, 0.97f, 1.0f, 1.0f };
        push_solid_rect(ui, bx, by, box_sz, box_sz, w->color);
        if (w->checked) {
            push_solid_rect(ui, bx + 3.0f, by + 3.0f, box_sz - 6.0f, box_sz - 6.0f, w->color2);
        }
        push_border_rect(ui, box_r, 1.5f, bdr);
        if (w->text[0]) {
            push_text(ui, bx + box_sz + 8.0f, r.y + (r.h - 14.0f) * 0.5f, 1.0f, w->text, txt);
        }
    } else if (w->kind == SAGE_UI_WIDGET_SLIDER) {
        if (point_in_rect(mx, my, hit_r)) {
            w->hovered = 1;
            if (click) {
                ui->dragging_id = w->id;
                set_focus_internal(ui, w->id, 0);
            }
        }
        if (ui->dragging_id == w->id && mouse_down && r.w > 4.0f) {
            float t = ui_clampf((mx - (r.x + 2.0f)) / (r.w - 4.0f), 0.0f, 1.0f);
            float new_val = w->min_val + t * (w->max_val - w->min_val);
            if (fabsf(new_val - w->value) > 1e-5f) {
                w->value = new_val;
                push_event(ui, SAGE_UI_EVENT_SLIDER_CHANGE, w->id, w->value, 0);
            }
        }
        float range = w->max_val - w->min_val;
        float t = (range > 1e-6f) ? ui_clampf((w->value - w->min_val) / range, 0.0f, 1.0f) : 0.0f;
        const float bdr[4] = { 0.85f, 0.88f, 0.94f, (w->hovered || ui->dragging_id == w->id) ? 0.95f : 0.60f };
        const float knob[4] = { 0.98f, 0.98f, 1.0f, 1.0f };
        const float txt[4] = { 0.96f, 0.97f, 1.0f, 1.0f };
        push_solid_rect(ui, r.x, r.y, r.w, r.h, w->color);
        push_solid_rect(ui, r.x + 2.0f, r.y + 2.0f, (r.w - 4.0f) * t, r.h - 4.0f, w->color2);
        push_border_rect(ui, r, 1.5f, bdr);
        float kx = r.x + 2.0f + (r.w - 10.0f) * t;
        push_solid_rect(ui, kx, r.y + 1.0f, 6.0f, r.h - 2.0f, knob);
        if (w->text[0]) {
            push_text(ui, r.x + 8.0f, r.y + (r.h - 14.0f) * 0.5f, 0.85f, w->text, txt);
        }
    } else if (w->kind == SAGE_UI_WIDGET_RADAR) {
        const float bg[4]    = { 0.06f, 0.10f, 0.14f, 0.82f };
        const float grid[4]  = { 0.22f, 0.32f, 0.40f, 0.55f };
        const float bdr[4]   = { 0.35f, 0.78f, 0.96f, 0.90f };
        const float plyr[4]  = { 0.20f, 0.95f, 0.40f, 1.00f };
        const float north[4] = { 0.95f, 0.85f, 0.25f, 0.95f };
        push_solid_rect(ui, r.x, r.y, r.w, r.h, bg);
        float cx = r.x + r.w * 0.5f;
        float cy = r.y + r.h * 0.5f;
        push_solid_rect(ui, cx - 1.0f, r.y + 4.0f, 2.0f, r.h - 8.0f, grid);
        push_solid_rect(ui, r.x + 4.0f, cy - 1.0f, r.w - 8.0f, 2.0f, grid);
        push_border_rect(ui, r, 2.0f, bdr);
        push_text(ui, cx - 5.0f, r.y + 4.0f, 0.85f, "N", north);

        float half_w = r.w * 0.45f;
        float half_h = r.h * 0.45f;
        float inv_r = 1.0f / (w->value > 1.0f ? w->value : 40.0f);
        for (uint32_t b = 0u; b < w->blip_count; ++b) {
            const SageUiRadarBlip* bl = &w->blips[b];
            float nx = ui_clampf((bl->world_x - w->player_x) * inv_r, -1.0f, 1.0f);
            float nz = ui_clampf((bl->world_z - w->player_z) * inv_r, -1.0f, 1.0f);
            float sz = bl->size_px > 2.0f ? bl->size_px : 5.0f;
            if (bl->pulse) sz += 2.0f * (0.5f + 0.5f * sinf(ui->anim_time_s * 7.0f));
            push_solid_rect(ui, cx + nx * half_w - sz * 0.5f, cy + nz * half_h - sz * 0.5f,
                            sz, sz, bl->color_rgba);
        }
        push_solid_rect(ui, cx - 3.5f, cy - 3.5f, 7.0f, 7.0f, plyr);
        float fx = sinf(w->player_yaw) * 7.0f;
        float fz = cosf(w->player_yaw) * 7.0f;
        push_solid_rect(ui, cx + fx - 2.0f, cy + fz - 2.0f, 4.0f, 4.0f, north);
    }

    if (w->hovered && !w->prev_hovered) {
        push_event(ui, SAGE_UI_EVENT_HOVER_ENTER, w->id, 0.0f, 0);
    } else if (!w->hovered && w->prev_hovered) {
        push_event(ui, SAGE_UI_EVENT_HOVER_EXIT, w->id, 0.0f, 0);
    }

    /* High-contrast focus ring when focused via keyboard/gamepad or explicit API */
    if (ui->focused_id == w->id && ui->focus_visible) {
        const float ring[4] = { 1.0f, 0.84f, 0.24f, 0.98f };
        push_border_rect(ui, r, 2.0f, ring);
    }

    /* Recurse into children, pushing clip viewport if clip_children is enabled */
    int child_has_clip = has_clip;
    SageUiRect child_clip = clip_r;
    if (w->layout.clip_children) {
        clip_push(ui, r);
        child_has_clip = 1;
        child_clip = hit_r;
    }

    for (int32_t c = w->first_child_idx; c >= 0; c = ui->widgets[c].next_sib_idx) {
        update_and_draw_rec(ui, c, mx, my, click, mouse_down,
                            child_has_clip, child_clip, active_w, clicked_b);
    }

    if (w->layout.clip_children) {
        clip_pop(ui);
    }
}

void sage_ui_update(SageUiContext* ui, const SageInput* input,
                    int32_t viewport_w, int32_t viewport_h, float dt_seconds) {
    if (!ui) return;
    ui->anim_time_s += dt_seconds;
    ui->vert_count = 0u;
    ui->quad_count = 0u;
    ui->clip_depth = 0u;
    ui->scissor_on = 0;

    const float vw = (float)(viewport_w > 0 ? viewport_w : 1);
    const float vh = (float)(viewport_h > 0 ? viewport_h : 1);

    /* 1. Two-pass deterministic layout */
    solve_layout(ui, vw, vh);

    /* 2. Keyboard / gamepad focus navigation & slider stepping */
    uint32_t clicked_b = 0u;
    if (input) {
        int shift = (input->key_down[SAGE_KEY_LSHIFT] || input->key_down[SAGE_KEY_RSHIFT]) ? 1 : 0;
        if ((input->key_pressed[SAGE_KEY_TAB] && !shift) ||
            input->key_pressed[SAGE_KEY_DOWN] ||
            input->gamepad_pressed[SAGE_GAMEPAD_DPAD_DOWN]) {
            sage_ui_focus_next(ui);
        } else if ((input->key_pressed[SAGE_KEY_TAB] && shift) ||
                   input->key_pressed[SAGE_KEY_UP] ||
                   input->gamepad_pressed[SAGE_GAMEPAD_DPAD_UP]) {
            sage_ui_focus_prev(ui);
        }

        if (ui->focused_id != 0u) {
            UiWidget* fw = find_widget(ui, ui->focused_id);
            if (fw && fw->kind == SAGE_UI_WIDGET_SLIDER && fw->visible && fw->in_tree) {
                float step = (fw->max_val - fw->min_val) * 0.05f;
                if (input->key_pressed[SAGE_KEY_LEFT] || input->gamepad_pressed[SAGE_GAMEPAD_DPAD_LEFT]) {
                    float nv = ui_clampf(fw->value - step, fw->min_val, fw->max_val);
                    if (fabsf(nv - fw->value) > 1e-5f) {
                        fw->value = nv;
                        push_event(ui, SAGE_UI_EVENT_SLIDER_CHANGE, fw->id, fw->value, 1);
                    }
                } else if (input->key_pressed[SAGE_KEY_RIGHT] || input->gamepad_pressed[SAGE_GAMEPAD_DPAD_RIGHT]) {
                    float nv = ui_clampf(fw->value + step, fw->min_val, fw->max_val);
                    if (fabsf(nv - fw->value) > 1e-5f) {
                        fw->value = nv;
                        push_event(ui, SAGE_UI_EVENT_SLIDER_CHANGE, fw->id, fw->value, 1);
                    }
                }
            }
        }

        if (input->key_pressed[SAGE_KEY_RETURN] ||
            input->key_pressed[SAGE_KEY_SPACE] ||
            input->gamepad_pressed[SAGE_GAMEPAD_SOUTH]) {
            if (sage_ui_activate_focused(ui)) {
                clicked_b++;
            }
        }

        /* Mouse wheel scrolling on deepest clipped container under pointer */
        if (fabsf(input->mouse_wheel) > 1e-4f) {
            int32_t scroll_idx = -1;
            SageUiRect empty = { 0.0f, 0.0f, vw, vh };
            for (int32_t r = ui->root_first_idx; r >= 0; r = ui->widgets[r].next_sib_idx) {
                find_scroll_target_rec(ui, r, input->mouse_x, input->mouse_y, 0, empty, &scroll_idx);
            }
            if (scroll_idx >= 0) {
                UiWidget* sw = &ui->widgets[scroll_idx];
                float ny = sw->layout.scroll_y - input->mouse_wheel * 24.0f;
                if (ny < 0.0f) ny = 0.0f;
                if (fabsf(ny - sw->layout.scroll_y) > 1e-4f) {
                    sw->layout.scroll_y = ny;
                    push_event(ui, SAGE_UI_EVENT_SCROLL, sw->id, ny, 0);
                    /* Re-run layout so children immediately reflect scroll offset this frame */
                    solve_layout(ui, vw, vh);
                }
            }
        }
    }

    const float mx = input ? input->mouse_x : -1000.0f;
    const float my = input ? input->mouse_y : -1000.0f;
    const int click = input ? (input->mouse_pressed[SAGE_MOUSE_LEFT] != 0u) : 0;
    const int mouse_down = input ? (input->mouse_down[SAGE_MOUSE_LEFT] != 0u) : 0;
    if (!mouse_down || click) {
        ui->dragging_id = 0u;
    }

    /* 3. Tree traversal: pointer hit-testing + clipped quad generation */
    uint32_t active_w = 0u;
    SageUiRect full_vp = { 0.0f, 0.0f, vw, vh };
    for (int32_t r = ui->root_first_idx; r >= 0; r = ui->widgets[r].next_sib_idx) {
        update_and_draw_rec(ui, r, mx, my, click, mouse_down, 0, full_vp, &active_w, &clicked_b);
    }

    /* Ensure clip stack is clean before inspector / immediate draws */
    ui->clip_depth = 0u;
    ui->scissor_on = 0;

    /* 4. Optional dev-only debug inspector panel in top-right */
    if (ui->inspector_enabled) {
        float pw = 290.0f, ph = 116.0f;
        float px = (viewport_w > 320 ? (float)viewport_w - pw - 14.0f : 14.0f);
        float py = 14.0f;
        const float ibg[4]  = { 0.05f, 0.07f, 0.11f, 0.84f };
        const float ibdr[4] = { 0.92f, 0.55f, 0.18f, 0.90f };
        const float itxt[4] = { 0.95f, 0.96f, 0.98f, 1.00f };
        const float ihdr[4] = { 0.98f, 0.78f, 0.30f, 1.00f };
        SageUiRect ir = { px, py, pw, ph };
        push_solid_rect(ui, px, py, pw, ph, ibg);
        push_border_rect(ui, ir, 1.5f, ibdr);
        push_text(ui, px + 8.0f, py + 7.0f, 0.85f, "SAGE DEV INSPECTOR [F1]", ihdr);

        char l1[96], l2[96], l3[96], l4[96];
        const SageUiDebugMetrics* m = &ui->inspector_metrics;
        snprintf(l1, sizeof(l1), "FPS: %.1f (%.2f MS)", m->fps, m->frame_ms);
        snprintf(l2, sizeof(l2), "FIBERS:%u PEDS:%u CARS:%u",
                 m->active_fibers, m->active_peds, m->active_traffic);
        snprintf(l3, sizeof(l3), "SEQ:%s %.2fS  CHK:%u/%u",
                 m->seq_active ? "PLAY" : "IDLE", m->seq_time_s,
                 m->checkpoint_saves, m->checkpoint_loads);
        snprintf(l4, sizeof(l4), "%s", m->status_line[0] ? m->status_line : "READY");
        push_text(ui, px + 8.0f, py + 26.0f, 0.80f, l1, itxt);
        push_text(ui, px + 8.0f, py + 45.0f, 0.80f, l2, itxt);
        push_text(ui, px + 8.0f, py + 64.0f, 0.80f, l3, itxt);
        push_text(ui, px + 8.0f, py + 84.0f, 0.80f, l4, ihdr);
    }

    ui->stats.active_widgets = active_w;
    ui->stats.batched_quads = ui->quad_count;
    ui->stats.batched_vertices = ui->vert_count;
    ui->stats.clicked_buttons = clicked_b;
    ui->stats.max_widgets = ui->max_widgets;
    ui->stats.pending_events = ui->event_count;
}

int32_t sage_ui_button_hovered(const SageUiContext* ui, SageUiId button_id) {
    int32_t idx = find_widget_idx(ui, button_id);
    return idx >= 0 ? ui->widgets[idx].hovered : 0;
}

int32_t sage_ui_button_clicked(const SageUiContext* ui, SageUiId button_id) {
    int32_t idx = find_widget_idx(ui, button_id);
    return idx >= 0 ? ui->widgets[idx].clicked : 0;
}

SageResult sage_ui_render_gpu(SageUiContext* ui, SageGpuDevice* gpu,
                              int32_t viewport_w, int32_t viewport_h) {
    if (!ui || !gpu || !ui->gpu_ready) return SAGE_ERR_ARGUMENT;
    if (ui->vert_count == 0u) return SAGE_OK;

    if (sage_gpu_buffer_upload(gpu, ui->vb, 0u, ui->verts,
                               (size_t)ui->vert_count * sizeof(SageUiVertex)) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    UiPushConstants pc;
    pc.res_x = (float)(viewport_w > 0 ? viewport_w : 1);
    pc.res_y = (float)(viewport_h > 0 ? viewport_h : 1);
    pc.pad0 = 0.0f; pc.pad1 = 0.0f;

    if (sage_gpu_cmd_bind_pipeline(gpu, ui->pipe) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(gpu, 0u, ui->tex_atlas, ui->samp_atlas) != SAGE_OK ||
        sage_gpu_cmd_push_constants(gpu, &pc, sizeof(pc)) != SAGE_OK ||
        sage_gpu_cmd_bind_vertex_buffer(gpu, ui->vb, 0u) != SAGE_OK ||
        sage_gpu_cmd_draw(gpu, ui->vert_count, 1u, 0u, 0u) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    ui->stats.draw_calls++;
    return SAGE_OK;
}

void sage_ui_rasterize_rgba8(const SageUiContext* ui, uint8_t* rgba8_buf,
                             int32_t width, int32_t height, int32_t stride_bytes) {
    if (!ui || !rgba8_buf || width <= 0 || height <= 0 || stride_bytes < width * 4) return;
    for (uint32_t q = 0u; q < ui->quad_count; ++q) {
        const SageUiVertex* v0 = &ui->verts[q * 6u + 0u];
        const SageUiVertex* v2 = &ui->verts[q * 6u + 2u];
        int x0 = (int)floorf(v0->pos_xy[0]);
        int y0 = (int)floorf(v0->pos_xy[1]);
        int x1 = (int)ceilf(v2->pos_xy[0]);
        int y1 = (int)ceilf(v2->pos_xy[1]);
        if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
        if (x1 > width) x1 = width; if (y1 > height) y1 = height;
        float inv_w = (v2->pos_xy[0] > v0->pos_xy[0]) ? 1.0f / (v2->pos_xy[0] - v0->pos_xy[0]) : 0.0f;
        float inv_h = (v2->pos_xy[1] > v0->pos_xy[1]) ? 1.0f / (v2->pos_xy[1] - v0->pos_xy[1]) : 0.0f;

        const SageUiVertex* v1 = &ui->verts[q * 6u + 1u];
        const SageUiVertex* v5 = &ui->verts[q * 6u + 5u];
        const int gradient = memcmp(v0->color_rgba, v1->color_rgba, sizeof(v0->color_rgba)) != 0 ||
                             memcmp(v0->color_rgba, v2->color_rgba, sizeof(v0->color_rgba)) != 0 ||
                             memcmp(v0->color_rgba, v5->color_rgba, sizeof(v0->color_rgba)) != 0;

        for (int y = y0; y < y1; ++y) {
            uint8_t* row = rgba8_buf + (size_t)y * (size_t)stride_bytes;
            float tv = ((float)y + 0.5f - v0->pos_xy[1]) * inv_h;
            float v_coord = v0->uv[1] + (v2->uv[1] - v0->uv[1]) * tv;
            int ay = (int)(ui_clampf(v_coord, 0.0f, 0.9999f) * (float)UI_ATLAS_H);
            for (int x = x0; x < x1; ++x) {
                float tu = ((float)x + 0.5f - v0->pos_xy[0]) * inv_w;
                float u_coord = v0->uv[0] + (v2->uv[0] - v0->uv[0]) * tu;
                int ax = (int)(ui_clampf(u_coord, 0.0f, 0.9999f) * (float)UI_ATLAS_W);
                float sample_a = (float)ui->atlas_rgba[((size_t)ay * UI_ATLAS_W + (size_t)ax) * 4u + 3u] * (1.0f / 255.0f);
                float col[4];
                if (gradient) {
                    float fu = ui_clampf(tu, 0.0f, 1.0f), fv = ui_clampf(tv, 0.0f, 1.0f);
                    for (int c = 0; c < 4; ++c) {
                        float top = v0->color_rgba[c] + (v1->color_rgba[c] - v0->color_rgba[c]) * fu;
                        float bot = v5->color_rgba[c] + (v2->color_rgba[c] - v5->color_rgba[c]) * fu;
                        col[c] = top + (bot - top) * fv;
                    }
                } else {
                    memcpy(col, v0->color_rgba, sizeof(col));
                }
                float a = col[3];
                if (v0->is_sdf > 0.5f) {
                    float s = ui_clampf((sample_a - 0.44f) / 0.12f, 0.0f, 1.0f);
                    a *= s * s * (3.0f - 2.0f * s);
                } else {
                    a *= sample_a;
                }
                if (a <= 0.005f) continue;
                uint8_t* px = row + (size_t)x * 4u;
                float inv_a = 1.0f - a;
                px[0] = (uint8_t)ui_clampf(col[0] * 255.0f * a + (float)px[0] * inv_a, 0.0f, 255.0f);
                px[1] = (uint8_t)ui_clampf(col[1] * 255.0f * a + (float)px[1] * inv_a, 0.0f, 255.0f);
                px[2] = (uint8_t)ui_clampf(col[2] * 255.0f * a + (float)px[2] * inv_a, 0.0f, 255.0f);
                px[3] = 255u;
            }
        }
    }
}

void sage_ui_get_stats(const SageUiContext* ui, SageUiStats* out_stats) {
    if (!ui || !out_stats) return;
    *out_stats = ui->stats;
    out_stats->batched_quads = ui->quad_count;
    out_stats->batched_vertices = ui->vert_count;
    out_stats->max_widgets = ui->max_widgets;
    out_stats->pending_events = ui->event_count;
}

/* =========================================================================
 * Immediate-mode drawing
 * =========================================================================*/
void sage_ui_draw_rect(SageUiContext* ui, SageUiRect rect, const float rgba[4]) {
    if (!ui || !rgba || rgba[3] <= 0.0f) return;
    float x = rect.x, y = rect.y, w = rect.w, h = rect.h;
    float u0 = 4.0f / (float)UI_ATLAS_W, v0 = 4.0f / (float)UI_ATLAS_H, u1 = u0, v1 = v0;
    if (w <= 0.0f || h <= 0.0f || !clip_quad(ui, &x, &y, &w, &h, &u0, &v0, &u1, &v1)) return;
    push_quad(ui, x, y, w, h, u0, v0, u1, v1, rgba, 0.0f);
}

void sage_ui_draw_rect_gradient(SageUiContext* ui, SageUiRect rect,
                                const float top_left[4], const float top_right[4],
                                const float bottom_right[4], const float bottom_left[4]) {
    if (!ui || !top_left || !top_right || !bottom_right || !bottom_left) return;
    if (rect.w <= 0.0f || rect.h <= 0.0f) return;
    float x = rect.x, y = rect.y, w = rect.w, h = rect.h;
    float u0 = 4.0f / (float)UI_ATLAS_W, v0 = 4.0f / (float)UI_ATLAS_H, u1 = u0, v1 = v0;
    if (!clip_quad(ui, &x, &y, &w, &h, &u0, &v0, &u1, &v1)) return;
    const float* corner[4] = { top_left, top_right, bottom_right, bottom_left };
    float fx[2] = { (x - rect.x) / rect.w, (x + w - rect.x) / rect.w };
    float fy[2] = { (y - rect.y) / rect.h, (y + h - rect.y) / rect.h };
    float c[4][4];
    const int ix[4] = { 0, 1, 1, 0 }, iy[4] = { 0, 0, 1, 1 };
    for (int k = 0; k < 4; ++k) {
        for (int ch = 0; ch < 4; ++ch) {
            float top = corner[0][ch] + (corner[1][ch] - corner[0][ch]) * fx[ix[k]];
            float bot = corner[3][ch] + (corner[2][ch] - corner[3][ch]) * fx[ix[k]];
            c[k][ch] = top + (bot - top) * fy[iy[k]];
        }
    }
    uint32_t base = ui->vert_count;
    push_quad(ui, x, y, w, h, u0, v0, u1, v1, c[0], 0.0f);
    if (ui->vert_count == base) return;
    SageUiVertex* v = &ui->verts[base];
    memcpy(v[1].color_rgba, c[1], sizeof(c[1]));
    memcpy(v[2].color_rgba, c[2], sizeof(c[2]));
    memcpy(v[4].color_rgba, c[2], sizeof(c[2]));
    memcpy(v[5].color_rgba, c[3], sizeof(c[3]));
}

void sage_ui_draw_text(SageUiContext* ui, float x, float y, float scale, const char* text, const float rgba[4]) {
    if (!ui || !text || !rgba || scale <= 0.0f) return;
    const float gw = 12.0f * scale, gh = 14.0f * scale, adv = 10.0f * scale;
    float cx = x;
    for (size_t i = 0u; text[i]; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (ch == '\n') { cx = x; y += gh + 3.0f * scale; continue; }
        if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
        if (ch > 32u && ch < 127u) {
            uint32_t ci = (uint32_t)(ch - 32u);
            float u0 = (float)((ci % UI_ATLAS_COLS) * UI_CELL_W) / (float)UI_ATLAS_W;
            float v0 = (float)((ci / UI_ATLAS_COLS) * UI_CELL_H) / (float)UI_ATLAS_H;
            float u1 = u0 + (float)UI_CELL_W / (float)UI_ATLAS_W;
            float v1 = v0 + (float)UI_CELL_H / (float)UI_ATLAS_H;
            float qx = cx, qy = y, qw = gw, qh = gh;
            if (clip_quad(ui, &qx, &qy, &qw, &qh, &u0, &v0, &u1, &v1)) {
                push_quad(ui, qx, qy, qw, qh, u0, v0, u1, v1, rgba, 1.0f);
            }
        }
        cx += adv;
    }
}

float sage_ui_text_width(float scale, const char* text) {
    if (!text || scale <= 0.0f) return 0.0f;
    uint32_t line = 0u, longest = 0u;
    for (size_t i = 0u; text[i]; ++i) {
        if (text[i] == '\n') { line = 0u; continue; }
        if (++line > longest) longest = line;
    }
    return longest ? ((float)(longest - 1u) * 10.0f + 12.0f) * scale : 0.0f;
}

float sage_ui_text_height(float scale) {
    return 14.0f * (scale > 0.0f ? scale : 1.0f);
}

void sage_ui_set_scissor(SageUiContext* ui, const SageUiRect* rect) {
    if (!ui) return;
    ui->scissor_on = rect ? 1 : 0;
    if (rect) ui->scissor = *rect;
}
