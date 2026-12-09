/* SPDX-License-Identifier: Apache-2.0 */
/*
 * libsage_author — host-only authoring kernels (S7).
 *
 * The compute half of in-editor sculpting, painting and vector authoring.
 * SAGE-Lab (MPL-2.0) owns all interaction; these Apache-2.0 kernels turn strokes
 * into source data and source data into SAGE runtime formats. They ship
 * versioned in the SDK zip for offline CLI tools and console-partner tooling.
 *
 * HARD BOUNDARY: desktop hosts only — never linked into the KUMO runtime,
 * sage_player, or any exported game. Pure C99 ABI: no SDL / Vulkan / C++ types.
 * Edited assets are SOURCE formats (dense mesh + sparse canvas), never the
 * meshopt-encoded SAGEMSH2 / block-compressed SAGETEX1 runtime outputs; LOD
 * generation and compression stay in libsage_pack.
 *
 * Undo contract: every mutating call returns a compact delta the host journal
 * stores and replays; the library keeps no history of its own.
 */
#ifndef SAGE_AUTHOR_H
#define SAGE_AUTHOR_H

#include <stddef.h>
#include <stdint.h>

#include "sage_ecs.h"
#include "sage_jobs.h"
#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_AUTHOR_ABI_VERSION 1u

/* =========================================================================
 * Versioned ABI envelope
 * =========================================================================*/
typedef struct SageAuthorInfo {
    uint32_t abi_version;   /* SAGE_AUTHOR_ABI_VERSION */
    uint32_t struct_size;   /* sizeof(SageAuthorInfo) of this build */
    uint32_t kernel_flags;  /* reserved capability bits */
} SageAuthorInfo;

/* Fills out_info with this build's ABI envelope (for host version gating). */
void sage_author_get_info(SageAuthorInfo* out_info);

/* =========================================================================
 * Authoring mesh: dense vertices + triangle adjacency + per-vertex mask.
 * Positions are editable floats; normals are derived. UVs are preserved.
 * =========================================================================*/
typedef struct SageAuthorMesh SageAuthorMesh;

typedef struct SageAuthorMeshDesc {
    uint32_t struct_size;
    const float* positions;   /* vertex_count * 3 */
    const float* normals;     /* vertex_count * 3 (may be NULL -> computed) */
    const float* uvs;         /* vertex_count * 2 (may be NULL -> zero) */
    const uint32_t* indices;  /* index_count (multiple of 3) */
    uint32_t vertex_count;
    uint32_t index_count;
} SageAuthorMeshDesc;

SageAuthorMesh* sage_author_mesh_create(const SageAuthorMeshDesc* desc,
                                        const SageAllocator* allocator);
void sage_author_mesh_destroy(SageAuthorMesh* mesh);
uint32_t sage_author_mesh_vertex_count(const SageAuthorMesh* mesh);
uint32_t sage_author_mesh_triangle_count(const SageAuthorMesh* mesh);
/* Borrowed live position buffer (vertex_count * 3 floats). */
const float* sage_author_mesh_positions(const SageAuthorMesh* mesh);
const float* sage_author_mesh_normals(const SageAuthorMesh* mesh);
const uint32_t* sage_author_mesh_indices(const SageAuthorMesh* mesh);
/* Per-vertex sculpt mask in [0,1] (1 = fully brushable). */
float* sage_author_mesh_mask(SageAuthorMesh* mesh);

/* =========================================================================
 * Dynamic BVH over the authoring mesh (shared 32-byte node layout with
 * sage_rt). Leaves hold 64..256 triangles; only dirty leaves refit after a
 * stroke. Built once, refit incrementally — never a full per-stroke rebuild.
 * =========================================================================*/
typedef struct SageAuthorBvh SageAuthorBvh;

SageAuthorBvh* sage_author_bvh_create(SageAuthorMesh* mesh, const SageAllocator* allocator);
void sage_author_bvh_destroy(SageAuthorBvh* bvh);
/* Refits only leaves touched since the last refit (O(dirty), not O(N)). */
void sage_author_bvh_refit(SageAuthorBvh* bvh);
/* Marks the leaf owning triangle `tri` dirty (called by brush kernels). */
void sage_author_bvh_mark_dirty(SageAuthorBvh* bvh, uint32_t tri);
uint32_t sage_author_bvh_dirty_leaf_count(const SageAuthorBvh* bvh);
/* Nearest-ray hit against the mesh; returns 1 on hit. out_tri may be NULL. */
int sage_author_bvh_ray_hit(const SageAuthorBvh* bvh,
                            const float origin[3], const float dir[3],
                            float max_dist, float* out_dist, uint32_t* out_tri);

/* =========================================================================
 * Sculpt brushes. Each kernel mutates positions in a brush radius, respects
 * the per-vertex mask, optionally mirrors across the X symmetry plane, marks
 * dirty BVH leaves, recomputes normals on dirty triangles, and returns a
 * compact undo delta. `jobs` may be NULL (inline execution).
 * =========================================================================*/
typedef enum SageAuthorBrush {
    SAGE_AUTHOR_BRUSH_DRAW = 0,    /* displace along normal */
    SAGE_AUTHOR_BRUSH_GRAB,        /* translate with the stroke */
    SAGE_AUTHOR_BRUSH_INFLATE,     /* displace along vertex normal */
    SAGE_AUTHOR_BRUSH_CREASE,      /* sharpen edges (pinch + lift) */
    SAGE_AUTHOR_BRUSH_SMOOTH,      /* Laplacian relax */
    SAGE_AUTHOR_BRUSH_PINCH        /* pull toward brush center */
} SageAuthorBrush;

typedef struct SageAuthorBrushStroke {
    uint32_t struct_size;
    float center[3];
    float radius;
    float strength;       /* signed; falloff scales it */
    float direction[3];   /* grab/draw direction (normalized internally) */
    uint32_t symmetry;    /* nonzero mirrors across the X=0 plane */
    float falloff_exp;    /* 0 = smoothstep, >0 = sharper */
} SageAuthorBrushStroke;

/* Compact undo delta: sparse (vertex_id, old_position) runs. The host owns the
 * returned buffer and frees it with sage_free(allocator, ...). */
typedef struct SageAuthorMeshDelta {
    uint32_t count;
    uint32_t* vertex_ids;   /* count entries */
    float* old_positions;   /* count * 3 */
} SageAuthorMeshDelta;

void sage_author_mesh_delta_free(SageAuthorMeshDelta* delta, const SageAllocator* allocator);
/* Re-applies a delta's old positions (undo) or re-runs a stroke (redo is the
 * host re-issuing the stroke). Returns SAGE_OK. */
SageResult sage_author_mesh_apply_delta(SageAuthorMesh* mesh, const SageAuthorMeshDelta* delta);

SageResult sage_author_sculpt(SageAuthorMesh* mesh, SageAuthorBvh* bvh,
                              const SageAuthorBrushStroke* stroke, SageAuthorBrush brush,
                              SageJobPool* jobs, SageAuthorMeshDelta* out_delta);

/* =========================================================================
 * Paint canvas: sparse tiled layered surface. Tiles are 256x256 and allocated
 * only on touch. Channels are 16-bit unsigned or 32-bit float per layer.
 * =========================================================================*/
#define SAGE_AUTHOR_TILE_SIZE 256u

typedef struct SageAuthorCanvas SageAuthorCanvas;

typedef enum SageAuthorBlend {
    SAGE_AUTHOR_BLEND_NORMAL = 0,
    SAGE_AUTHOR_BLEND_MULTIPLY,
    SAGE_AUTHOR_BLEND_SCREEN,
    SAGE_AUTHOR_BLEND_OVERLAY,
    SAGE_AUTHOR_BLEND_ADD
} SageAuthorBlend;

typedef enum SageAuthorChannel {
    SAGE_AUTHOR_CHANNEL_ALBEDO = 0,
    SAGE_AUTHOR_CHANNEL_ROUGHNESS,
    SAGE_AUTHOR_CHANNEL_METALLIC,
    SAGE_AUTHOR_CHANNEL_HEIGHT,
    SAGE_AUTHOR_CHANNEL_NORMAL,
    SAGE_AUTHOR_CHANNEL_COUNT
} SageAuthorChannel;

typedef struct SageAuthorCanvasDesc {
    uint32_t struct_size;
    uint32_t width;
    uint32_t height;
    uint32_t float_channels;  /* nonzero = 32-bit float tiles, else 16-bit */
} SageAuthorCanvasDesc;

SageAuthorCanvas* sage_author_canvas_create(const SageAuthorCanvasDesc* desc,
                                            const SageAllocator* allocator);
void sage_author_canvas_destroy(SageAuthorCanvas* canvas);
uint32_t sage_author_canvas_width(const SageAuthorCanvas* canvas);
uint32_t sage_author_canvas_height(const SageAuthorCanvas* canvas);
uint32_t sage_author_canvas_tile_count(const SageAuthorCanvas* canvas);
uint32_t sage_author_canvas_layer_count(const SageAuthorCanvas* canvas);

/* Adds a layer (RGBA, blend mode, opacity). Returns layer id or UINT32_MAX. */
uint32_t sage_author_canvas_add_layer(SageAuthorCanvas* canvas, SageAuthorBlend blend,
                                      float opacity);
/* Per-layer mask scale in [0,1] applied at composite time. */
void sage_author_canvas_set_layer_opacity(SageAuthorCanvas* canvas, uint32_t layer,
                                          float opacity);

/* Touches (allocates) the tiles covering a pixel rect; returns touched count. */
uint32_t sage_author_canvas_touch(SageAuthorCanvas* canvas, uint32_t layer,
                                  int32_t x, int32_t y, uint32_t w, uint32_t h);

/* Stamps a soft radial brush into a layer's RGBA tiles (allocates on touch). */
typedef struct SageAuthorPaintStamp {
    uint32_t struct_size;
    float center_x, center_y;
    float radius;
    float color[4];     /* RGBA premultiplied by opacity at composite */
    float hardness;     /* 0 = soft falloff, 1 = hard edge */
    float flow;         /* per-stamp accumulation [0,1] */
} SageAuthorPaintStamp;

SageResult sage_author_paint_stamp(SageAuthorCanvas* canvas, uint32_t layer,
                                   const SageAuthorPaintStamp* stamp, SageJobPool* jobs);

/* Composites all layers into the export channels (flattening). out_rgba must
 * hold width*height*4 floats (albedo RGB + alpha). Returns SAGE_OK. */
SageResult sage_author_canvas_flatten(const SageAuthorCanvas* canvas, float* out_rgba,
                                      SageJobPool* jobs);
/* Flattens a single export channel to a width*height float buffer. */
SageResult sage_author_canvas_flatten_channel(const SageAuthorCanvas* canvas,
                                              SageAuthorChannel channel, float* out_values,
                                              SageJobPool* jobs);

/* =========================================================================
 * Vector kernels: quadratic/cubic Bézier paths in flat arrays, flattening,
 * boolean ops, and fill/stroke tessellation.
 * =========================================================================*/
typedef struct SageAuthorPath SageAuthorPath;

typedef enum SageAuthorSegType {
    SAGE_AUTHOR_SEG_LINE = 0,
    SAGE_AUTHOR_SEG_QUAD,
    SAGE_AUTHOR_SEG_CUBIC
} SageAuthorSegType;

SageAuthorPath* sage_author_path_create(const SageAllocator* allocator);
void sage_author_path_destroy(SageAuthorPath* path);
void sage_author_path_move_to(SageAuthorPath* path, float x, float y);
void sage_author_path_line_to(SageAuthorPath* path, float x, float y);
void sage_author_path_quad_to(SageAuthorPath* path, float cx, float cy, float x, float y);
void sage_author_path_cubic_to(SageAuthorPath* path, float c1x, float c1y,
                               float c2x, float c2y, float x, float y);
void sage_author_path_close(SageAuthorPath* path);
/* Flattens curves to a polyline (tolerance in pixels). Returns point count;
 * out_xy receives count*2 floats (caller allocates; NULL queries count). */
uint32_t sage_author_path_flatten(const SageAuthorPath* path, float tolerance,
                                  float* out_xy, uint32_t max_points);

typedef enum SageAuthorBool {
    SAGE_AUTHOR_BOOL_UNION = 0,
    SAGE_AUTHOR_BOOL_SUBTRACT,
    SAGE_AUTHOR_BOOL_INTERSECT
} SageAuthorBool;

/* Even-odd polygon boolean on flattened closed polylines. Inputs/outputs are
 * flat (x,y) arrays with per-contour counts. Returns contour count. */
uint32_t sage_author_bool(const float* a_xy, const uint32_t* a_counts, uint32_t a_contours,
                          const float* b_xy, const uint32_t* b_counts, uint32_t b_contours,
                          SageAuthorBool op, float** out_xy, uint32_t** out_counts,
                          const SageAllocator* allocator);

/* Tessellates a closed polyline fill into triangles (ear clipping). Returns
 * triangle count; out_indices receives count*3 uint32 (caller allocates). */
uint32_t sage_author_fill_tessellate(const float* xy, uint32_t point_count,
                                     uint32_t* out_indices, uint32_t max_tris);
/* Strokes a polyline into a triangle mesh of given width. Returns tri count. */
uint32_t sage_author_stroke_tessellate(const float* xy, uint32_t point_count,
                                       float width, float** out_verts,
                                       uint32_t** out_indices, const SageAllocator* allocator);

/* =========================================================================
 * Bake kernels: high-to-low normal & AO through the dynamic BVH.
 * =========================================================================*/
/* Bakes object-space normals from a high mesh onto a low mesh's UV-less
 * per-vertex normals by nearest-surface projection. out_normals = low_vcount*3. */
SageResult sage_author_bake_normal(const SageAuthorMesh* high, SageAuthorBvh* high_bvh,
                                   const SageAuthorMesh* low, float* out_normals,
                                   float max_dist, SageJobPool* jobs);
/* Bakes per-vertex ambient occlusion [0,1] by hemisphere ray sampling. */
SageResult sage_author_bake_ao(const SageAuthorMesh* mesh, SageAuthorBvh* bvh,
                               float* out_ao, uint32_t samples, float radius,
                               uint32_t seed, SageJobPool* jobs);

/* =========================================================================
 * Source serialization + runtime export. Edited assets are sources; export
 * produces raw SageMeshVertex / RGBA8 data that libsage_pack cooks into
 * SAGEMSH2 / SAGETEX1 (LOD + compression stay in sage_pack).
 * =========================================================================*/
#define SAGE_AUTHOR_MESH_MAGIC "SAGEAMS1"
#define SAGE_AUTHOR_CANVAS_MAGIC "SAGEACV1"

SageResult sage_author_mesh_serialize(const SageAuthorMesh* mesh,
                                      const SageAllocator* allocator,
                                      uint8_t** out_bytes, size_t* out_size);
SageAuthorMesh* sage_author_mesh_deserialize(const uint8_t* bytes, size_t size,
                                             const SageAllocator* allocator);

/* Exports raw runtime-ready vertex/index buffers (SageMeshVertex layout:
 * position[3], normal[3], uv[2]). Caller frees with sage_free(allocator,...). */
SageResult sage_author_mesh_export(const SageAuthorMesh* mesh, const SageAllocator* allocator,
                                   float** out_vertices, uint32_t* out_vertex_count,
                                   uint32_t** out_indices, uint32_t* out_index_count);
/* Exports the flattened albedo as width*height*4 RGBA8 bytes. */
SageResult sage_author_canvas_export_rgba8(const SageAuthorCanvas* canvas,
                                           const SageAllocator* allocator,
                                           uint8_t** out_rgba8, uint32_t* out_w,
                                           uint32_t* out_h);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_AUTHOR_H */
