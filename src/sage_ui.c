/*
 * SAGE M11 Retained HUD, Menu & Debug Inspector Layer (sage_ui.c).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Procedurally bakes a 256x128 signed-distance ASCII glyph atlas (16x8 cells
 *     of 16x16 SDF texels + solid white cell 0) so panels, borders, progress bars,
 *     radar blips, and SDF text batch into ONE vertex buffer and ONE GPU draw call.
 *   - Supports Vulkan 1.2, OpenGL 3.3, GLES 3.1 (via sage_gpu), plus software
 *     RGBA8 compositing for CPU Ink and headless tests.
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
#define UI_MAX_VERTS    (SAGE_UI_MAX_QUADS * 6u)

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
    float color[4];
    float color2[4];
    float value;      /* Progress [0,1], font scale, or radar range */
    char text[SAGE_UI_MAX_TEXT_LEN];
    int32_t hovered;
    int32_t clicked;

    /* Radar-specific fields */
    float player_x;
    float player_z;
    float player_yaw;
    SageUiRadarBlip blips[SAGE_UI_MAX_RADAR_BLIPS];
    uint32_t blip_count;
} UiWidget;

struct SageUiContext {
    SageAllocator allocator;
    UiWidget widgets[SAGE_UI_MAX_WIDGETS];
    SageUiId next_id;
    float anim_time_s;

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

    /* Immediate-mode scissor (CPU-clipped quads). */
    int32_t scissor_on;
    SageUiRect scissor;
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

/* Compact 5x7 uppercase + digit + punctuation bitmap font (rows 0..6, 5 bits MSB..LSB) */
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

/* Bakes the 256x128 signed-distance ASCII glyph atlas (cell 0 = solid white quad texel). */
static void bake_sdf_atlas(uint8_t* rgba) {
    memset(rgba, 0, (size_t)UI_ATLAS_W * UI_ATLAS_H * 4u);

    /* Cell 0 (0..15, 0..15): solid white for flat colored UI rectangles */
    for (uint32_t y = 0u; y < UI_CELL_H; ++y) {
        for (uint32_t x = 0u; x < UI_CELL_W; ++x) {
            size_t o = ((size_t)y * UI_ATLAS_W + x) * 4u;
            rgba[o + 0] = 255u; rgba[o + 1] = 255u; rgba[o + 2] = 255u; rgba[o + 3] = 255u;
        }
    }

    /* Cells 1..95 correspond to ASCII 33 ('!') .. 127 */
    for (uint32_t ci = 1u; ci < 96u; ++ci) {
        uint8_t bmp[7];
        glyph_bitmap_5x7((unsigned char)(32u + ci), bmp);

        uint32_t cell_x = (ci % UI_ATLAS_COLS) * UI_CELL_W;
        uint32_t cell_y = (ci / UI_ATLAS_COLS) * UI_CELL_H;

        /* Upscale 5x7 into a 10x14 mask centered inside 16x16 with 1-3px padding, then compute SDF */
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

static void push_quad(SageUiContext* ui,
                      float x, float y, float w, float h,
                      float u0, float v0, float u1, float v1,
                      const float rgba[4], float is_sdf) {
    if (!ui || !ui->verts || ui->quad_count >= SAGE_UI_MAX_QUADS || w <= 0.0f || h <= 0.0f) return;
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

/* Clips an axis-aligned quad to the active scissor, adjusting UVs proportionally.
 * Returns 0 when nothing remains. */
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

static void push_solid_rect(SageUiContext* ui, float x, float y, float w, float h, const float rgba[4]) {
    const float u = 4.0f / (float)UI_ATLAS_W;
    const float v = 4.0f / (float)UI_ATLAS_H;
    push_quad(ui, x, y, w, h, u, v, u, v, rgba, 0.0f);
}

static void push_border_rect(SageUiContext* ui, SageUiRect r, float thick, const float rgba[4]) {
    if (rgba[3] <= 0.001f) return;
    push_solid_rect(ui, r.x, r.y, r.w, thick, rgba);
    push_solid_rect(ui, r.x, r.y + r.h - thick, r.w, thick, rgba);
    push_solid_rect(ui, r.x, r.y + thick, thick, r.h - 2.0f * thick, rgba);
    push_solid_rect(ui, r.x + r.w - thick, r.y + thick, thick, r.h - 2.0f * thick, rgba);
}

static void push_text(SageUiContext* ui, float x, float y, float scale, const char* text, const float rgba[4]) {
    if (!text || !text[0]) return;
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
            push_quad(ui, cx, y, gw, gh, u0, v0, u1, v1, rgba, 1.0f);
        }
        cx += adv;
    }
}

/* =========================================================================
 * Public API
 * =========================================================================*/
SageUiContext* sage_ui_create(const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageUiContext* ui = (SageUiContext*)sage_calloc(&alloc, 1u, sizeof(*ui));
    if (!ui) return NULL;
    ui->allocator = alloc;
    ui->next_id = 1u;
    ui->verts = (SageUiVertex*)sage_calloc(&alloc, UI_MAX_VERTS, sizeof(SageUiVertex));
    ui->atlas_rgba = (uint8_t*)sage_alloc(&alloc, (size_t)UI_ATLAS_W * UI_ATLAS_H * 4u);
    if (!ui->verts || !ui->atlas_rgba) {
        sage_ui_destroy(ui);
        return NULL;
    }
    bake_sdf_atlas(ui->atlas_rgba);
    return ui;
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
    sage_free(&alloc, ui->verts);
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
    bd.size_bytes = (uint64_t)UI_MAX_VERTS * sizeof(SageUiVertex);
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

static UiWidget* alloc_widget(SageUiContext* ui, SageUiWidgetKind kind) {
    if (!ui) return NULL;
    for (uint32_t i = 0u; i < SAGE_UI_MAX_WIDGETS; ++i) {
        if (ui->widgets[i].kind == SAGE_UI_WIDGET_NONE) {
            UiWidget* w = &ui->widgets[i];
            memset(w, 0, sizeof(*w));
            w->id = ui->next_id++;
            if (w->id == 0u) w->id = ui->next_id++;
            w->kind = kind;
            w->visible = 1;
            return w;
        }
    }
    return NULL;
}

static UiWidget* find_widget(SageUiContext* ui, SageUiId id) {
    if (!ui || id == 0u) return NULL;
    for (uint32_t i = 0u; i < SAGE_UI_MAX_WIDGETS; ++i) {
        if (ui->widgets[i].kind != SAGE_UI_WIDGET_NONE && ui->widgets[i].id == id) {
            return &ui->widgets[i];
        }
    }
    return NULL;
}

SageUiId sage_ui_add_panel(SageUiContext* ui, SageUiRect rect,
                           const float bg_rgba[4], const float border_rgba[4]) {
    UiWidget* w = alloc_widget(ui, SAGE_UI_WIDGET_PANEL);
    if (!w) return 0u;
    w->rect = rect;
    if (bg_rgba) memcpy(w->color, bg_rgba, sizeof(float) * 4u);
    if (border_rgba) memcpy(w->color2, border_rgba, sizeof(float) * 4u);
    return w->id;
}

SageUiId sage_ui_add_label(SageUiContext* ui, float x, float y, float font_scale,
                           const char* text, const float color_rgba[4]) {
    UiWidget* w = alloc_widget(ui, SAGE_UI_WIDGET_LABEL);
    if (!w) return 0u;
    w->rect.x = x; w->rect.y = y;
    w->value = font_scale > 0.2f ? font_scale : 1.0f;
    ui_copy_str(w->text, sizeof(w->text), text);
    if (color_rgba) memcpy(w->color, color_rgba, sizeof(float) * 4u);
    else { w->color[0] = 1.0f; w->color[1] = 1.0f; w->color[2] = 1.0f; w->color[3] = 1.0f; }
    return w->id;
}

SageUiId sage_ui_add_progress_bar(SageUiContext* ui, SageUiRect rect, float value_01,
                                  const float bg_rgba[4], const float fill_rgba[4]) {
    UiWidget* w = alloc_widget(ui, SAGE_UI_WIDGET_PROGRESS_BAR);
    if (!w) return 0u;
    w->rect = rect;
    w->value = ui_clampf(value_01, 0.0f, 1.0f);
    if (bg_rgba) memcpy(w->color, bg_rgba, sizeof(float) * 4u);
    if (fill_rgba) memcpy(w->color2, fill_rgba, sizeof(float) * 4u);
    return w->id;
}

SageUiId sage_ui_add_button(SageUiContext* ui, SageUiRect rect, const char* label,
                            const float bg_rgba[4], const float hover_rgba[4]) {
    UiWidget* w = alloc_widget(ui, SAGE_UI_WIDGET_BUTTON);
    if (!w) return 0u;
    w->rect = rect;
    ui_copy_str(w->text, sizeof(w->text), label);
    if (bg_rgba) memcpy(w->color, bg_rgba, sizeof(float) * 4u);
    if (hover_rgba) memcpy(w->color2, hover_rgba, sizeof(float) * 4u);
    return w->id;
}

SageUiId sage_ui_add_radar(SageUiContext* ui, SageUiRect rect, float world_range_m) {
    UiWidget* w = alloc_widget(ui, SAGE_UI_WIDGET_RADAR);
    if (!w) return 0u;
    w->rect = rect;
    w->value = world_range_m > 5.0f ? world_range_m : 40.0f;
    return w->id;
}

void sage_ui_remove(SageUiContext* ui, SageUiId id) {
    UiWidget* w = find_widget(ui, id);
    if (w) w->kind = SAGE_UI_WIDGET_NONE;
}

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

void sage_ui_set_progress(SageUiContext* ui, SageUiId id, float value_01) {
    UiWidget* w = find_widget(ui, id);
    if (w) w->value = ui_clampf(value_01, 0.0f, 1.0f);
}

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

void sage_ui_update(SageUiContext* ui, const SageInput* input,
                    int32_t viewport_w, int32_t viewport_h, float dt_seconds) {
    if (!ui) return;
    ui->anim_time_s += dt_seconds;
    ui->vert_count = 0u;
    ui->quad_count = 0u;
    ui->scissor_on = 0;

    uint32_t active_w = 0u;
    uint32_t clicked_b = 0u;
    const float mx = input ? input->mouse_x : -1000.0f;
    const float my = input ? input->mouse_y : -1000.0f;
    const int click = input ? (input->mouse_pressed[SAGE_MOUSE_LEFT] != 0u) : 0;

    for (uint32_t i = 0u; i < SAGE_UI_MAX_WIDGETS; ++i) {
        UiWidget* w = &ui->widgets[i];
        if (w->kind == SAGE_UI_WIDGET_NONE || !w->visible) continue;
        active_w++;
        w->hovered = 0;
        w->clicked = 0;

        if (w->kind == SAGE_UI_WIDGET_PANEL) {
            push_solid_rect(ui, w->rect.x, w->rect.y, w->rect.w, w->rect.h, w->color);
            push_border_rect(ui, w->rect, 2.0f, w->color2);
        } else if (w->kind == SAGE_UI_WIDGET_LABEL) {
            push_text(ui, w->rect.x, w->rect.y, w->value, w->text, w->color);
        } else if (w->kind == SAGE_UI_WIDGET_PROGRESS_BAR) {
            const float border[4] = { 0.85f, 0.88f, 0.92f, 0.70f };
            push_solid_rect(ui, w->rect.x, w->rect.y, w->rect.w, w->rect.h, w->color);
            push_solid_rect(ui, w->rect.x + 2.0f, w->rect.y + 2.0f,
                            (w->rect.w - 4.0f) * ui_clampf(w->value, 0.0f, 1.0f),
                            w->rect.h - 4.0f, w->color2);
            push_border_rect(ui, w->rect, 1.5f, border);
        } else if (w->kind == SAGE_UI_WIDGET_BUTTON) {
            if (mx >= w->rect.x && mx <= w->rect.x + w->rect.w &&
                my >= w->rect.y && my <= w->rect.y + w->rect.h) {
                w->hovered = 1;
                if (click) { w->clicked = 1; clicked_b++; }
            }
            const float* bg = w->hovered ? w->color2 : w->color;
            const float bdr[4] = { 0.95f, 0.95f, 0.98f, w->hovered ? 0.95f : 0.55f };
            const float txt[4] = { 0.98f, 0.98f, 1.0f, 1.0f };
            push_solid_rect(ui, w->rect.x, w->rect.y, w->rect.w, w->rect.h, bg);
            push_border_rect(ui, w->rect, 2.0f, bdr);
            push_text(ui, w->rect.x + 10.0f, w->rect.y + (w->rect.h - 14.0f) * 0.5f, 1.0f, w->text, txt);
        } else if (w->kind == SAGE_UI_WIDGET_RADAR) {
            const float bg[4]    = { 0.06f, 0.10f, 0.14f, 0.82f };
            const float grid[4]  = { 0.22f, 0.32f, 0.40f, 0.55f };
            const float bdr[4]   = { 0.35f, 0.78f, 0.96f, 0.90f };
            const float plyr[4]  = { 0.20f, 0.95f, 0.40f, 1.00f };
            const float north[4] = { 0.95f, 0.85f, 0.25f, 0.95f };
            push_solid_rect(ui, w->rect.x, w->rect.y, w->rect.w, w->rect.h, bg);
            /* Crosshair streets on radar */
            float cx = w->rect.x + w->rect.w * 0.5f;
            float cy = w->rect.y + w->rect.h * 0.5f;
            push_solid_rect(ui, cx - 1.0f, w->rect.y + 4.0f, 2.0f, w->rect.h - 8.0f, grid);
            push_solid_rect(ui, w->rect.x + 4.0f, cy - 1.0f, w->rect.w - 8.0f, 2.0f, grid);
            push_border_rect(ui, w->rect, 2.0f, bdr);
            push_text(ui, cx - 5.0f, w->rect.y + 4.0f, 0.85f, "N", north);

            float half_w = w->rect.w * 0.45f;
            float half_h = w->rect.h * 0.45f;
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
            /* Player marker at center + facing pip */
            push_solid_rect(ui, cx - 3.5f, cy - 3.5f, 7.0f, 7.0f, plyr);
            float fx = sinf(w->player_yaw) * 7.0f;
            float fz = cosf(w->player_yaw) * 7.0f;
            push_solid_rect(ui, cx + fx - 2.0f, cy + fz - 2.0f, 4.0f, 4.0f, north);
        }
    }

    /* Optional dev-only debug inspector panel in top-right */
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
    (void)viewport_h;

    ui->stats.active_widgets = active_w;
    ui->stats.batched_quads = ui->quad_count;
    ui->stats.batched_vertices = ui->vert_count;
    ui->stats.clicked_buttons = clicked_b;
}

int32_t sage_ui_button_hovered(const SageUiContext* ui, SageUiId button_id) {
    const UiWidget* w = find_widget((SageUiContext*)ui, button_id);
    return w ? w->hovered : 0;
}

int32_t sage_ui_button_clicked(const SageUiContext* ui, SageUiId button_id) {
    const UiWidget* w = find_widget((SageUiContext*)ui, button_id);
    return w ? w->clicked : 0;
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
    /* Live batch size: includes immediate draws appended after sage_ui_update(). */
    out_stats->batched_quads = ui->quad_count;
    out_stats->batched_vertices = ui->vert_count;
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
    /* Re-evaluate the corner colours at the clipped corners (bilinear). */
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
    /* push_quad order: v0 TL, v1 TR, v2 BR, v3 TL, v4 BR, v5 BL */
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
    /* Last glyph draws 12 px wide at a 10 px advance. */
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
