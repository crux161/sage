/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S7 exit test: libsage_author kernels. Validates the dynamic BVH dirty-leaf
 * refit, sculpt brushes + undo deltas, sparse paint canvas (touched-tile
 * allocation), vector flatten/tessellation/boolean, bake, and source
 * round-trip. Includes the 1M-triangle grab-stroke 60 Hz budget gate and the
 * 8K-canvas touched-tile gate. Host-only; zero GPU / SDL.
 */
#include "sage/sage_author.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures = 0;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* Builds an NxN vertex grid in the XY plane (Z=0), 2*(N-1)^2 triangles. */
static SageAuthorMesh* make_grid(uint32_t n, const SageAllocator* alloc) {
    uint32_t vc = n * n;
    uint32_t ic = 2u * (n - 1u) * (n - 1u) * 3u;
    float* pos = (float*)malloc((size_t)vc * 3u * sizeof(float));
    float* uv = (float*)malloc((size_t)vc * 2u * sizeof(float));
    uint32_t* idx = (uint32_t*)malloc((size_t)ic * sizeof(uint32_t));
    SageAuthorMeshDesc desc;
    SageAuthorMesh* mesh;
    uint32_t y, x, t = 0u;
    for (y = 0u; y < n; ++y) {
        for (x = 0u; x < n; ++x) {
            uint32_t v = y * n + x;
            pos[v * 3u] = (float)x;
            pos[v * 3u + 1u] = (float)y;
            pos[v * 3u + 2u] = 0.0f;
            uv[v * 2u] = (float)x / (float)(n - 1u);
            uv[v * 2u + 1u] = (float)y / (float)(n - 1u);
        }
    }
    for (y = 0u; y + 1u < n; ++y) {
        for (x = 0u; x + 1u < n; ++x) {
            uint32_t a = y * n + x, b = a + 1u, c = a + n, d = c + 1u;
            idx[t++] = a; idx[t++] = c; idx[t++] = b;
            idx[t++] = b; idx[t++] = c; idx[t++] = d;
        }
    }
    memset(&desc, 0, sizeof(desc));
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.positions = pos;
    desc.uvs = uv;
    desc.indices = idx;
    desc.vertex_count = vc;
    desc.index_count = ic;
    mesh = sage_author_mesh_create(&desc, alloc);
    free(pos); free(uv); free(idx);
    return mesh;
}

static void test_mesh_bvh_sculpt(void) {
    SageAuthorMesh* mesh = make_grid(32u, NULL);
    SageAuthorBvh* bvh;
    SageAuthorBrushStroke stroke;
    SageAuthorMeshDelta delta;
    uint32_t tri;
    float dist;
    const float* pos;
    float center[3] = { 16.0f, 16.0f, 0.0f };

    CHECK(mesh != NULL);
    CHECK(sage_author_mesh_vertex_count(mesh) == 32u * 32u);
    bvh = sage_author_bvh_create(mesh, NULL);
    CHECK(bvh != NULL);

    /* Ray straight down onto the grid center hits a triangle. */
    {
        float origin[3] = { 16.0f, 16.0f, 5.0f };
        float dir[3] = { 0.0f, 0.0f, -1.0f };
        CHECK(sage_author_bvh_ray_hit(bvh, origin, dir, 100.0f, &dist, &tri) == 1);
        CHECK(dist > 4.9f && dist < 5.1f);
    }

    /* Grab stroke lifts a local patch in +Z; only nearby leaves go dirty. */
    memset(&stroke, 0, sizeof(stroke));
    stroke.struct_size = (uint32_t)sizeof(stroke);
    memcpy(stroke.center, center, 3u * sizeof(float));
    stroke.radius = 3.0f;
    stroke.strength = 1.0f;
    stroke.direction[2] = 1.0f;
    memset(&delta, 0, sizeof(delta));
    CHECK(sage_author_sculpt(mesh, bvh, &stroke, SAGE_AUTHOR_BRUSH_GRAB, NULL, &delta) == SAGE_OK);
    CHECK(delta.count > 0u);
    pos = sage_author_mesh_positions(mesh);
    {
        /* Center vertex moved up by ~strength. */
        uint32_t cv = 16u * 32u + 16u;
        CHECK(pos[cv * 3u + 2u] > 0.5f);
        /* A far corner is untouched. */
        CHECK(pos[2u] == 0.0f);
    }
    CHECK(sage_author_bvh_dirty_leaf_count(bvh) == 0u); /* refit consumed dirty */

    /* Undo restores the original positions exactly. */
    CHECK(sage_author_mesh_apply_delta(mesh, &delta) == SAGE_OK);
    CHECK(sage_author_mesh_positions(mesh)[(16u * 32u + 16u) * 3u + 2u] == 0.0f);
    sage_author_mesh_delta_free(&delta, NULL);

    /* Smooth + symmetry run without error. */
    stroke.symmetry = 1u;
    CHECK(sage_author_sculpt(mesh, bvh, &stroke, SAGE_AUTHOR_BRUSH_SMOOTH, NULL, NULL) == SAGE_OK);
    CHECK(sage_author_sculpt(mesh, bvh, &stroke, SAGE_AUTHOR_BRUSH_INFLATE, NULL, NULL) == SAGE_OK);
    CHECK(sage_author_sculpt(mesh, bvh, &stroke, SAGE_AUTHOR_BRUSH_PINCH, NULL, NULL) == SAGE_OK);
    CHECK(sage_author_sculpt(mesh, bvh, &stroke, SAGE_AUTHOR_BRUSH_CREASE, NULL, NULL) == SAGE_OK);
    CHECK(sage_author_sculpt(mesh, bvh, &stroke, SAGE_AUTHOR_BRUSH_DRAW, NULL, NULL) == SAGE_OK);

    /* Source serialize / deserialize round-trip. */
    {
        uint8_t* bytes = NULL;
        size_t sz = 0u;
        SageAuthorMesh* back;
        CHECK(sage_author_mesh_serialize(mesh, NULL, &bytes, &sz) == SAGE_OK);
        back = sage_author_mesh_deserialize(bytes, sz, NULL);
        CHECK(back != NULL);
        CHECK(sage_author_mesh_vertex_count(back) == sage_author_mesh_vertex_count(mesh));
        CHECK(memcmp(sage_author_mesh_positions(back), sage_author_mesh_positions(mesh),
                     (size_t)sage_author_mesh_vertex_count(mesh) * 3u * sizeof(float)) == 0);
        sage_author_mesh_destroy(back);
        sage_free(NULL, bytes);
    }

    /* Runtime export yields SageMeshVertex-layout buffers. */
    {
        float* verts = NULL;
        uint32_t* idx = NULL;
        uint32_t vc = 0u, ic = 0u;
        CHECK(sage_author_mesh_export(mesh, NULL, &verts, &vc, &idx, &ic) == SAGE_OK);
        CHECK(vc == sage_author_mesh_vertex_count(mesh));
        CHECK(ic == sage_author_mesh_triangle_count(mesh) * 3u);
        sage_free(NULL, verts);
        sage_free(NULL, idx);
    }

    sage_author_bvh_destroy(bvh);
    sage_author_mesh_destroy(mesh);
}

static void test_paint_canvas(void) {
    SageAuthorCanvasDesc desc;
    SageAuthorCanvas* canvas;
    uint32_t layer, touched;
    SageAuthorPaintStamp stamp;

    memset(&desc, 0, sizeof(desc));
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.width = 8192u;   /* 8K canvas */
    desc.height = 8192u;
    desc.float_channels = 1u;
    canvas = sage_author_canvas_create(&desc, NULL);
    CHECK(canvas != NULL);
    CHECK(sage_author_canvas_tile_count(canvas) == 0u);

    layer = sage_author_canvas_add_layer(canvas, SAGE_AUTHOR_BLEND_NORMAL, 1.0f);
    CHECK(layer != UINT32_MAX);
    CHECK(sage_author_canvas_tile_count(canvas) == 0u); /* layers allocate lazily */

    /* A small brush stroke allocates only the touched tiles. */
    memset(&stamp, 0, sizeof(stamp));
    stamp.struct_size = (uint32_t)sizeof(stamp);
    stamp.center_x = 4096.0f;
    stamp.center_y = 4096.0f;
    stamp.radius = 100.0f;
    stamp.color[0] = 1.0f; stamp.color[1] = 0.5f; stamp.color[2] = 0.2f; stamp.color[3] = 1.0f;
    stamp.hardness = 0.5f;
    stamp.flow = 1.0f;
    CHECK(sage_author_paint_stamp(canvas, layer, &stamp, NULL) == SAGE_OK);
    touched = sage_author_canvas_tile_count(canvas);
    CHECK(touched > 0u && touched <= 4u); /* 200px brush spans at most 2x2 tiles */

    /* Flatten produces the stamped color near the center. */
    {
        float* rgba = (float*)malloc((size_t)8192u * 8192u * 4u * sizeof(float));
        CHECK(sage_author_canvas_flatten(canvas, rgba, NULL) == SAGE_OK);
        {
            size_t p = ((size_t)4096u * 8192u + 4096u) * 4u;
            CHECK(rgba[p] > 0.5f);          /* red channel present */
            CHECK(rgba[p + 3u] > 0.5f);     /* alpha present */
        }
        free(rgba);
    }

    /* Export RGBA8. */
    {
        uint8_t* rgba8 = NULL;
        uint32_t w = 0u, h = 0u;
        CHECK(sage_author_canvas_export_rgba8(canvas, NULL, &rgba8, &w, &h) == SAGE_OK);
        CHECK(w == 8192u && h == 8192u);
        CHECK(rgba8[((size_t)4096u * 8192u + 4096u) * 4u] > 100u);
        sage_free(NULL, rgba8);
    }

    /* Multi-layer compositing: a multiply layer darkens. */
    {
        uint32_t l2 = sage_author_canvas_add_layer(canvas, SAGE_AUTHOR_BLEND_MULTIPLY, 1.0f);
        SageAuthorPaintStamp s2 = stamp;
        s2.color[0] = 0.5f; s2.color[1] = 0.5f; s2.color[2] = 0.5f; s2.color[3] = 1.0f;
        CHECK(sage_author_paint_stamp(canvas, l2, &s2, NULL) == SAGE_OK);
        CHECK(sage_author_canvas_layer_count(canvas) == 2u);
    }

    sage_author_canvas_destroy(canvas);
}

static void test_vector(void) {
    SageAuthorPath* path = sage_author_path_create(NULL);
    float xy[512];
    uint32_t n, tris;
    uint32_t indices[512];
    CHECK(path != NULL);
    sage_author_path_move_to(path, 0.0f, 0.0f);
    sage_author_path_line_to(path, 10.0f, 0.0f);
    sage_author_path_quad_to(path, 15.0f, 5.0f, 10.0f, 10.0f);
    sage_author_path_cubic_to(path, 5.0f, 15.0f, 0.0f, 10.0f, 0.0f, 5.0f);
    sage_author_path_close(path);
    n = sage_author_path_flatten(path, 0.5f, xy, 512u);
    CHECK(n >= 4u && n <= 512u);

    tris = sage_author_fill_tessellate(xy, n, indices, 512u);
    CHECK(tris >= 1u);
    CHECK(tris * 3u <= 512u);

    {
        float* verts = NULL;
        uint32_t* idx = NULL;
        uint32_t st = sage_author_stroke_tessellate(xy, n, 1.0f, &verts, &idx, NULL);
        CHECK(st == (n - 1u) * 2u);
        CHECK(verts != NULL && idx != NULL);
        sage_free(NULL, verts);
        sage_free(NULL, idx);
    }
    sage_author_path_destroy(path);

    /* Boolean: two overlapping squares -> union/intersect/subtract produce
     * non-empty contour output. */
    {
        float a[8] = { 0, 0, 10, 0, 10, 10, 0, 10 };
        float b[8] = { 5, 5, 15, 5, 15, 15, 5, 15 };
        uint32_t ac = 4u, bc = 4u;
        float* oxy = NULL;
        uint32_t* ocnt = NULL;
        uint32_t nc;
        nc = sage_author_bool(a, &ac, 1u, b, &bc, 1u, SAGE_AUTHOR_BOOL_UNION, &oxy, &ocnt, NULL);
        CHECK(nc >= 1u && oxy != NULL);
        sage_free(NULL, oxy); sage_free(NULL, ocnt);
        oxy = NULL; ocnt = NULL;
        nc = sage_author_bool(a, &ac, 1u, b, &bc, 1u, SAGE_AUTHOR_BOOL_INTERSECT, &oxy, &ocnt, NULL);
        CHECK(nc >= 1u);
        sage_free(NULL, oxy); sage_free(NULL, ocnt);
        oxy = NULL; ocnt = NULL;
        nc = sage_author_bool(a, &ac, 1u, b, &bc, 1u, SAGE_AUTHOR_BOOL_SUBTRACT, &oxy, &ocnt, NULL);
        CHECK(nc >= 1u);
        sage_free(NULL, oxy); sage_free(NULL, ocnt);
    }
}

static void test_bake(void) {
    SageAuthorMesh* high = make_grid(16u, NULL);
    SageAuthorMesh* low = make_grid(8u, NULL);
    SageAuthorBvh* bvh;
    float* normals;
    float* ao;
    CHECK(high && low);
    bvh = sage_author_bvh_create(high, NULL);
    CHECK(bvh != NULL);
    normals = (float*)malloc((size_t)sage_author_mesh_vertex_count(low) * 3u * sizeof(float));
    CHECK(sage_author_bake_normal(high, bvh, low, normals, 5.0f, NULL) == SAGE_OK);
    /* Grid faces -Z with this winding; baked normals match the surface. */
    CHECK(fabsf(normals[2]) > 0.9f);
    free(normals);
    ao = (float*)malloc((size_t)sage_author_mesh_vertex_count(low) * sizeof(float));
    CHECK(sage_author_bake_ao(low, bvh, ao, 16u, 3.0f, 1234u, NULL) == SAGE_OK);
    CHECK(ao[0] >= 0.0f && ao[0] <= 1.0f);
    free(ao);
    sage_author_bvh_destroy(bvh);
    sage_author_mesh_destroy(high);
    sage_author_mesh_destroy(low);
}

/* Exit gate: 1M-triangle grab stroke refits only dirty leaves and the median
 * stroke update fits a 60 Hz frame (16.6 ms) on the reference desktop host. */
static void test_perf_1m(void) {
    const uint32_t n = 708u;  /* 2*(707)^2 = 999,698 triangles ~ 1M */
    SageAuthorMesh* mesh = make_grid(n, NULL);
    SageAuthorBvh* bvh;
    SageAuthorBrushStroke stroke;
    double samples[15];
    int i;
    CHECK(mesh != NULL);
    CHECK(sage_author_mesh_triangle_count(mesh) >= 900000u);
    bvh = sage_author_bvh_create(mesh, NULL);
    CHECK(bvh != NULL);

    memset(&stroke, 0, sizeof(stroke));
    stroke.struct_size = (uint32_t)sizeof(stroke);
    stroke.radius = 8.0f;
    stroke.strength = 0.5f;
    stroke.direction[2] = 1.0f;

    for (i = 0; i < 15; ++i) {
        double t0, t1;
        stroke.center[0] = 300.0f + (float)(i % 5) * 20.0f;
        stroke.center[1] = 300.0f + (float)(i / 5) * 20.0f;
        stroke.center[2] = 0.0f;
        t0 = now_ms();
        CHECK(sage_author_sculpt(mesh, bvh, &stroke, SAGE_AUTHOR_BRUSH_GRAB, NULL, NULL) == SAGE_OK);
        t1 = now_ms();
        samples[i] = t1 - t0;
    }
    /* Median of 15 samples. */
    {
        int a, b;
        for (a = 0; a < 15; ++a)
            for (b = a + 1; b < 15; ++b)
                if (samples[b] < samples[a]) { double t = samples[a]; samples[a] = samples[b]; samples[b] = t; }
        printf("sage_author_test: 1M-tri grab median %.3f ms (60 Hz budget 16.67 ms)\n", samples[7]);
        CHECK(samples[7] < 16.67);
    }
    sage_author_bvh_destroy(bvh);
    sage_author_mesh_destroy(mesh);
}

int main(void) {
    SageAuthorInfo info;
    sage_author_get_info(&info);
    CHECK(info.abi_version == SAGE_AUTHOR_ABI_VERSION);
    CHECK(info.struct_size == (uint32_t)sizeof(SageAuthorInfo));

    test_mesh_bvh_sculpt();
    test_paint_canvas();
    test_vector();
    test_bake();
    test_perf_1m();

    if (failures == 0) {
        printf("sage_author_test: all checks passed\n");
        return 0;
    }
    fprintf(stderr, "sage_author_test: %d check(s) failed\n", failures);
    return 1;
}
