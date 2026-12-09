/* SPDX-License-Identifier: Apache-2.0 */
/*
 * libsage_author paint kernels: sparse tiled layered canvas (256x256 tiles
 * allocated only on touch), soft brush stamping, layer compositing (blend
 * modes + opacity) and flattening to export channels. Host-only, C99.
 */
#include "sage_author_internal.h"

#define SA_TILE_PIXELS (SAGE_AUTHOR_TILE_SIZE * SAGE_AUTHOR_TILE_SIZE)

typedef struct PaintLayer {
    SageAuthorBlend blend;
    float opacity;
    float** tiles;   /* tiles_x * tiles_y pointers; NULL = unallocated */
} PaintLayer;

struct SageAuthorCanvas {
    SageAllocator alloc;
    uint32_t width, height;
    uint32_t tiles_x, tiles_y;
    uint32_t float_channels;
    PaintLayer* layers;
    uint32_t layer_count, layer_capacity;
};

static float* sa_tile_alloc(SageAuthorCanvas* c, PaintLayer* layer, uint32_t tx, uint32_t ty) {
    uint32_t idx = ty * c->tiles_x + tx;
    float* tile = layer->tiles[idx];
    if (!tile) {
        tile = (float*)sage_calloc(&c->alloc, SA_TILE_PIXELS * 4u, sizeof(float));
        layer->tiles[idx] = tile;
    }
    return tile;
}

SageAuthorCanvas* sage_author_canvas_create(const SageAuthorCanvasDesc* desc,
                                            const SageAllocator* allocator) {
    SageAuthorCanvas* c;
    if (!desc || desc->width == 0u || desc->height == 0u) return NULL;
    c = (SageAuthorCanvas*)sage_calloc(allocator, 1u, sizeof(*c));
    if (!c) return NULL;
    c->alloc = (allocator && allocator->alloc) ? *allocator : sage_allocator_default();
    c->width = desc->width;
    c->height = desc->height;
    c->tiles_x = (desc->width + SAGE_AUTHOR_TILE_SIZE - 1u) / SAGE_AUTHOR_TILE_SIZE;
    c->tiles_y = (desc->height + SAGE_AUTHOR_TILE_SIZE - 1u) / SAGE_AUTHOR_TILE_SIZE;
    c->float_channels = desc->float_channels;
    return c;
}

void sage_author_canvas_destroy(SageAuthorCanvas* c) {
    SageAllocator alloc;
    uint32_t l, i;
    if (!c) return;
    alloc = c->alloc;
    for (l = 0u; l < c->layer_count; ++l) {
        uint32_t n = c->tiles_x * c->tiles_y;
        for (i = 0u; i < n; ++i) sage_free(&alloc, c->layers[l].tiles[i]);
        sage_free(&alloc, c->layers[l].tiles);
    }
    sage_free(&alloc, c->layers);
    sage_free(&alloc, c);
}

uint32_t sage_author_canvas_width(const SageAuthorCanvas* c) { return c ? c->width : 0u; }
uint32_t sage_author_canvas_height(const SageAuthorCanvas* c) { return c ? c->height : 0u; }
uint32_t sage_author_canvas_layer_count(const SageAuthorCanvas* c) { return c ? c->layer_count : 0u; }

uint32_t sage_author_canvas_tile_count(const SageAuthorCanvas* c) {
    uint32_t l, i, count = 0u;
    if (!c) return 0u;
    for (l = 0u; l < c->layer_count; ++l) {
        uint32_t n = c->tiles_x * c->tiles_y;
        for (i = 0u; i < n; ++i) if (c->layers[l].tiles[i]) count++;
    }
    return count;
}

uint32_t sage_author_canvas_add_layer(SageAuthorCanvas* c, SageAuthorBlend blend, float opacity) {
    PaintLayer* layer;
    if (!c) return UINT32_MAX;
    if (c->layer_count == c->layer_capacity) {
        uint32_t cap = c->layer_capacity ? c->layer_capacity * 2u : 4u;
        PaintLayer* nl = (PaintLayer*)sage_realloc(&c->alloc, c->layers,
                                                   (size_t)cap * sizeof(PaintLayer));
        if (!nl) return UINT32_MAX;
        c->layers = nl;
        c->layer_capacity = cap;
    }
    layer = &c->layers[c->layer_count];
    layer->blend = blend;
    layer->opacity = sa_clampf(opacity, 0.0f, 1.0f);
    layer->tiles = (float**)sage_calloc(&c->alloc, (size_t)c->tiles_x * c->tiles_y, sizeof(float*));
    if (!layer->tiles) return UINT32_MAX;
    return c->layer_count++;
}

void sage_author_canvas_set_layer_opacity(SageAuthorCanvas* c, uint32_t layer, float opacity) {
    if (c && layer < c->layer_count) c->layers[layer].opacity = sa_clampf(opacity, 0.0f, 1.0f);
}

uint32_t sage_author_canvas_touch(SageAuthorCanvas* c, uint32_t layer,
                                  int32_t x, int32_t y, uint32_t w, uint32_t h) {
    uint32_t tx0, ty0, tx1, ty1, tx, ty, count = 0u;
    if (!c || layer >= c->layer_count || w == 0u || h == 0u) return 0u;
    if (x < 0) { w = (uint32_t)((int32_t)w + x); x = 0; }
    if (y < 0) { h = (uint32_t)((int32_t)h + y); y = 0; }
    if (x >= (int32_t)c->width || y >= (int32_t)c->height) return 0u;
    tx0 = (uint32_t)x / SAGE_AUTHOR_TILE_SIZE;
    ty0 = (uint32_t)y / SAGE_AUTHOR_TILE_SIZE;
    tx1 = ((uint32_t)x + w - 1u) / SAGE_AUTHOR_TILE_SIZE;
    ty1 = ((uint32_t)y + h - 1u) / SAGE_AUTHOR_TILE_SIZE;
    if (tx1 >= c->tiles_x) tx1 = c->tiles_x - 1u;
    if (ty1 >= c->tiles_y) ty1 = c->tiles_y - 1u;
    for (ty = ty0; ty <= ty1; ++ty) {
        for (tx = tx0; tx <= tx1; ++tx) {
            uint32_t idx = ty * c->tiles_x + tx;
            if (!c->layers[layer].tiles[idx]) {
                if (sa_tile_alloc(c, &c->layers[layer], tx, ty)) count++;
            }
        }
    }
    return count;
}

SageResult sage_author_paint_stamp(SageAuthorCanvas* c, uint32_t layer,
                                   const SageAuthorPaintStamp* stamp, SageJobPool* jobs) {
    PaintLayer* L;
    int32_t x0, y0, x1, y1, py, px;
    float r, r2;
    if (!c || layer >= c->layer_count || !stamp || stamp->radius <= 0.0f)
        return SAGE_ERR_ARGUMENT;
    (void)jobs; /* stamping is a tight local loop; tiles allocate on touch */
    L = &c->layers[layer];
    r = stamp->radius;
    r2 = r * r;
    x0 = (int32_t)floorf(stamp->center_x - r);
    y0 = (int32_t)floorf(stamp->center_y - r);
    x1 = (int32_t)ceilf(stamp->center_x + r);
    y1 = (int32_t)ceilf(stamp->center_y + r);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= (int32_t)c->width) x1 = (int32_t)c->width - 1;
    if (y1 >= (int32_t)c->height) y1 = (int32_t)c->height - 1;
    for (py = y0; py <= y1; ++py) {
        for (px = x0; px <= x1; ++px) {
            float dx = (float)px + 0.5f - stamp->center_x;
            float dy = (float)py + 0.5f - stamp->center_y;
            float d2 = dx * dx + dy * dy;
            float fall, a;
            uint32_t tx, ty, lx, ly;
            float* tile;
            float* px4;
            if (d2 > r2) continue;
            fall = 1.0f - sqrtf(d2) / r;
            if (stamp->hardness > 0.0f)
                fall = sa_clampf((fall - (1.0f - stamp->hardness)) / stamp->hardness, 0.0f, 1.0f);
            else
                fall = fall * fall * (3.0f - 2.0f * fall);
            a = sa_clampf(stamp->flow * fall, 0.0f, 1.0f);
            if (a <= 0.0f) continue;
            tx = (uint32_t)px / SAGE_AUTHOR_TILE_SIZE;
            ty = (uint32_t)py / SAGE_AUTHOR_TILE_SIZE;
            tile = sa_tile_alloc(c, L, tx, ty);
            if (!tile) return SAGE_ERR_NOMEM;
            lx = (uint32_t)px % SAGE_AUTHOR_TILE_SIZE;
            ly = (uint32_t)py % SAGE_AUTHOR_TILE_SIZE;
            px4 = &tile[(ly * SAGE_AUTHOR_TILE_SIZE + lx) * 4u];
            /* Accumulate premultiplied color over existing (source-over). */
            px4[0] = stamp->color[0] * a + px4[0] * (1.0f - a);
            px4[1] = stamp->color[1] * a + px4[1] * (1.0f - a);
            px4[2] = stamp->color[2] * a + px4[2] * (1.0f - a);
            px4[3] = a + px4[3] * (1.0f - a);
        }
    }
    return SAGE_OK;
}

static float sa_blend_channel(SageAuthorBlend mode, float s, float d) {
    switch (mode) {
        case SAGE_AUTHOR_BLEND_MULTIPLY: return s * d;
        case SAGE_AUTHOR_BLEND_SCREEN: return 1.0f - (1.0f - s) * (1.0f - d);
        case SAGE_AUTHOR_BLEND_OVERLAY:
            return d < 0.5f ? 2.0f * s * d : 1.0f - 2.0f * (1.0f - s) * (1.0f - d);
        case SAGE_AUTHOR_BLEND_ADD: return sa_clampf(s + d, 0.0f, 1.0f);
        case SAGE_AUTHOR_BLEND_NORMAL:
        default: return s;
    }
}

typedef struct FlattenCtx {
    const SageAuthorCanvas* c;
    float* out;        /* width*height*4 */
    int channel;       /* -1 = RGBA, else single channel value */
    float* channel_out;
} FlattenCtx;

static void sa_flatten_range(uint32_t begin, uint32_t end, uint32_t thread, void* ud) {
    FlattenCtx* fc = (FlattenCtx*)ud;
    const SageAuthorCanvas* c = fc->c;
    uint32_t p;
    (void)thread;
    for (p = begin; p < end; ++p) {
        uint32_t px = p % c->width, py = p / c->width;
        uint32_t tx = px / SAGE_AUTHOR_TILE_SIZE, ty = py / SAGE_AUTHOR_TILE_SIZE;
        uint32_t lx = px % SAGE_AUTHOR_TILE_SIZE, ly = py % SAGE_AUTHOR_TILE_SIZE;
        uint32_t tidx = ty * c->tiles_x + tx;
        uint32_t pidx = (ly * SAGE_AUTHOR_TILE_SIZE + lx) * 4u;
        float dst[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        uint32_t l;
        for (l = 0u; l < c->layer_count; ++l) {
            const PaintLayer* L = &c->layers[l];
            const float* tile = L->tiles[tidx];
            float src[4], sa;
            uint32_t k;
            if (!tile) continue;
            src[0] = tile[pidx]; src[1] = tile[pidx + 1u];
            src[2] = tile[pidx + 2u]; src[3] = tile[pidx + 3u];
            sa = src[3] * L->opacity;
            if (sa <= 0.0f) continue;
            for (k = 0u; k < 3u; ++k) {
                float blended = sa_blend_channel(L->blend, src[k], dst[k]);
                dst[k] = blended * sa + dst[k] * (1.0f - sa);
            }
            dst[3] = sa + dst[3] * (1.0f - sa);
        }
        if (fc->channel >= 0) {
            fc->channel_out[p] = dst[fc->channel];
        } else {
            fc->out[p * 4u] = dst[0];
            fc->out[p * 4u + 1u] = dst[1];
            fc->out[p * 4u + 2u] = dst[2];
            fc->out[p * 4u + 3u] = dst[3];
        }
    }
}

SageResult sage_author_canvas_flatten(const SageAuthorCanvas* c, float* out_rgba,
                                      SageJobPool* jobs) {
    FlattenCtx fc;
    uint32_t pixels;
    if (!c || !out_rgba) return SAGE_ERR_ARGUMENT;
    pixels = c->width * c->height;
    fc.c = c; fc.out = out_rgba; fc.channel = -1; fc.channel_out = NULL;
    if (jobs && pixels > 4096u)
        sage_jobs_parallel_for(jobs, pixels, 4096u, sa_flatten_range, &fc);
    else
        sa_flatten_range(0u, pixels, 0u, &fc);
    return SAGE_OK;
}

SageResult sage_author_canvas_flatten_channel(const SageAuthorCanvas* c,
                                              SageAuthorChannel channel, float* out_values,
                                              SageJobPool* jobs) {
    FlattenCtx fc;
    uint32_t pixels;
    if (!c || !out_values || channel >= SAGE_AUTHOR_CHANNEL_COUNT) return SAGE_ERR_ARGUMENT;
    pixels = c->width * c->height;
    fc.c = c; fc.out = NULL; fc.channel = (int)channel; fc.channel_out = out_values;
    if (jobs && pixels > 4096u)
        sage_jobs_parallel_for(jobs, pixels, 4096u, sa_flatten_range, &fc);
    else
        sa_flatten_range(0u, pixels, 0u, &fc);
    return SAGE_OK;
}

SageResult sage_author_canvas_export_rgba8(const SageAuthorCanvas* c,
                                           const SageAllocator* allocator,
                                           uint8_t** out_rgba8, uint32_t* out_w,
                                           uint32_t* out_h) {
    float* flat;
    uint8_t* bytes;
    uint32_t pixels, i;
    SageResult r;
    if (!c || !out_rgba8 || !out_w || !out_h) return SAGE_ERR_ARGUMENT;
    *out_rgba8 = NULL;
    pixels = c->width * c->height;
    flat = (float*)sage_alloc(allocator, (size_t)pixels * 4u * sizeof(float));
    bytes = (uint8_t*)sage_alloc(allocator, (size_t)pixels * 4u);
    if (!flat || !bytes) { sage_free(allocator, flat); sage_free(allocator, bytes); return SAGE_ERR_NOMEM; }
    r = sage_author_canvas_flatten(c, flat, NULL);
    if (r != SAGE_OK) { sage_free(allocator, flat); sage_free(allocator, bytes); return r; }
    for (i = 0u; i < pixels * 4u; ++i) {
        int v = (int)(sa_clampf(flat[i], 0.0f, 1.0f) * 255.0f + 0.5f);
        bytes[i] = (uint8_t)v;
    }
    sage_free(allocator, flat);
    *out_rgba8 = bytes;
    *out_w = c->width;
    *out_h = c->height;
    return SAGE_OK;
}
