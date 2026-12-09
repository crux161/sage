/* SPDX-License-Identifier: Apache-2.0 */
/*
 * libsage_author vector kernels: Bézier paths in flat arrays, adaptive
 * flattening, fill/stroke tessellation, and polygon boolean ops. Host-only C99.
 */
#include "sage_author_internal.h"

typedef struct PathSeg {
    uint8_t type;     /* SageAuthorSegType */
    uint8_t close;
    float p[8];       /* line: x,y ; quad: cx,cy,x,y ; cubic: c1x,c1y,c2x,c2y,x,y */
} PathSeg;

struct SageAuthorPath {
    SageAllocator alloc;
    PathSeg* segs;
    uint32_t count, capacity;
    float start_x, start_y;   /* current contour start (for close) */
    float cur_x, cur_y;
    int has_cur;
};

SageAuthorPath* sage_author_path_create(const SageAllocator* allocator) {
    SageAuthorPath* p = (SageAuthorPath*)sage_calloc(allocator, 1u, sizeof(*p));
    if (!p) return NULL;
    p->alloc = (allocator && allocator->alloc) ? *allocator : sage_allocator_default();
    return p;
}

void sage_author_path_destroy(SageAuthorPath* p) {
    SageAllocator alloc;
    if (!p) return;
    alloc = p->alloc;
    sage_free(&alloc, p->segs);
    sage_free(&alloc, p);
}

static PathSeg* sa_path_push(SageAuthorPath* p) {
    if (p->count == p->capacity) {
        uint32_t cap = p->capacity ? p->capacity * 2u : 16u;
        PathSeg* ns = (PathSeg*)sage_realloc(&p->alloc, p->segs, (size_t)cap * sizeof(PathSeg));
        if (!ns) return NULL;
        p->segs = ns;
        p->capacity = cap;
    }
    return &p->segs[p->count++];
}

void sage_author_path_move_to(SageAuthorPath* p, float x, float y) {
    PathSeg* s;
    if (!p) return;
    s = sa_path_push(p);
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->type = SAGE_AUTHOR_SEG_LINE;
    s->p[0] = x; s->p[1] = y;
    p->start_x = x; p->start_y = y;
    p->cur_x = x; p->cur_y = y;
    p->has_cur = 1;
}

void sage_author_path_line_to(SageAuthorPath* p, float x, float y) {
    PathSeg* s;
    if (!p || !p->has_cur) return;
    s = sa_path_push(p);
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->type = SAGE_AUTHOR_SEG_LINE;
    s->p[0] = x; s->p[1] = y;
    p->cur_x = x; p->cur_y = y;
}

void sage_author_path_quad_to(SageAuthorPath* p, float cx, float cy, float x, float y) {
    PathSeg* s;
    if (!p || !p->has_cur) return;
    s = sa_path_push(p);
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->type = SAGE_AUTHOR_SEG_QUAD;
    s->p[0] = cx; s->p[1] = cy; s->p[2] = x; s->p[3] = y;
    p->cur_x = x; p->cur_y = y;
}

void sage_author_path_cubic_to(SageAuthorPath* p, float c1x, float c1y,
                               float c2x, float c2y, float x, float y) {
    PathSeg* s;
    if (!p || !p->has_cur) return;
    s = sa_path_push(p);
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->type = SAGE_AUTHOR_SEG_CUBIC;
    s->p[0] = c1x; s->p[1] = c1y; s->p[2] = c2x; s->p[3] = c2y;
    s->p[4] = x; s->p[5] = y;
    p->cur_x = x; p->cur_y = y;
}

void sage_author_path_close(SageAuthorPath* p) {
    if (!p || !p->has_cur) return;
    if (p->cur_x != p->start_x || p->cur_y != p->start_y)
        sage_author_path_line_to(p, p->start_x, p->start_y);
    if (p->count > 0u) p->segs[p->count - 1u].close = 1;
}

/* Adaptive cubic subdivision by flatness; emits points (excluding the start). */
static void sa_emit_cubic(float x0, float y0, float c1x, float c1y,
                          float c2x, float c2y, float x3, float y3,
                          float tol, float* out, uint32_t* count, uint32_t max, int depth) {
    float dx = x3 - x0, dy = y3 - y0;
    float d1 = fabsf((c1x - x3) * dy - (c1y - y3) * dx);
    float d2 = fabsf((c2x - x3) * dy - (c2y - y3) * dx);
    float dd = (d1 + d2) * (d1 + d2);
    float len2 = dx * dx + dy * dy;
    if (depth > 16 || dd <= tol * tol * len2 * 0.25f) {
        if (*count < max) { out[*count * 2u] = x3; out[*count * 2u + 1u] = y3; }
        (*count)++;
        return;
    }
    {
        float x01 = (x0 + c1x) * 0.5f, y01 = (y0 + c1y) * 0.5f;
        float x12 = (c1x + c2x) * 0.5f, y12 = (c1y + c2y) * 0.5f;
        float x23 = (c2x + x3) * 0.5f, y23 = (c2y + y3) * 0.5f;
        float x012 = (x01 + x12) * 0.5f, y012 = (y01 + y12) * 0.5f;
        float x123 = (x12 + x23) * 0.5f, y123 = (y12 + y23) * 0.5f;
        float xm = (x012 + x123) * 0.5f, ym = (y012 + y123) * 0.5f;
        sa_emit_cubic(x0, y0, x01, y01, x012, y012, xm, ym, tol, out, count, max, depth + 1);
        sa_emit_cubic(xm, ym, x123, y123, x23, y23, x3, y3, tol, out, count, max, depth + 1);
    }
}

uint32_t sage_author_path_flatten(const SageAuthorPath* path, float tolerance,
                                  float* out_xy, uint32_t max_points) {
    uint32_t count = 0u, i;
    float cx = 0.0f, cy = 0.0f;
    int have = 0;
    if (!path) return 0u;
    if (tolerance <= 0.0f) tolerance = 0.5f;
    for (i = 0u; i < path->count; ++i) {
        const PathSeg* s = &path->segs[i];
        if (i == 0u) {
            if (out_xy && count < max_points) { out_xy[count * 2u] = s->p[0]; out_xy[count * 2u + 1u] = s->p[1]; }
            count++;
            cx = s->p[0]; cy = s->p[1]; have = 1;
            continue;
        }
        if (!have) continue;
        if (s->type == SAGE_AUTHOR_SEG_LINE) {
            if (out_xy && count < max_points) { out_xy[count * 2u] = s->p[0]; out_xy[count * 2u + 1u] = s->p[1]; }
            count++;
            cx = s->p[0]; cy = s->p[1];
        } else if (s->type == SAGE_AUTHOR_SEG_QUAD) {
            /* Elevate quadratic to cubic. */
            float c1x = cx + (s->p[0] - cx) * (2.0f / 3.0f);
            float c1y = cy + (s->p[1] - cy) * (2.0f / 3.0f);
            float c2x = s->p[2] + (s->p[0] - s->p[2]) * (2.0f / 3.0f);
            float c2y = s->p[3] + (s->p[1] - s->p[3]) * (2.0f / 3.0f);
            sa_emit_cubic(cx, cy, c1x, c1y, c2x, c2y, s->p[2], s->p[3],
                          tolerance, out_xy, &count, max_points, 0);
            cx = s->p[2]; cy = s->p[3];
        } else {
            sa_emit_cubic(cx, cy, s->p[0], s->p[1], s->p[2], s->p[3], s->p[4], s->p[5],
                          tolerance, out_xy, &count, max_points, 0);
            cx = s->p[4]; cy = s->p[5];
        }
    }
    return count;
}

/* =========================================================================
 * Fill tessellation (ear clipping)
 * =========================================================================*/
static float sa_tri_area2(const float* a, const float* b, const float* c) {
    return (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);
}

static int sa_point_in_tri(const float* p, const float* a, const float* b, const float* c) {
    float d1 = sa_tri_area2(p, a, b);
    float d2 = sa_tri_area2(p, b, c);
    float d3 = sa_tri_area2(p, c, a);
    int neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    int pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(neg && pos);
}

uint32_t sage_author_fill_tessellate(const float* xy, uint32_t n,
                                     uint32_t* out_indices, uint32_t max_tris) {
    uint32_t* idx;
    uint32_t remaining, tris = 0u, guard;
    int ccw;
    uint32_t i;
    float area = 0.0f;
    if (!xy || n < 3u || !out_indices) return 0u;
    idx = (uint32_t*)sage_alloc(NULL, (size_t)n * sizeof(uint32_t));
    if (!idx) return 0u;
    for (i = 0u; i < n; ++i) idx[i] = i;
    for (i = 0u; i < n; ++i) {
        const float* a = &xy[i * 2u];
        const float* b = &xy[((i + 1u) % n) * 2u];
        area += a[0] * b[1] - b[0] * a[1];
    }
    ccw = area > 0.0f;
    remaining = n;
    guard = n * n + 16u;
    while (remaining > 3u && guard-- > 0u) {
        uint32_t k;
        int clipped = 0;
        for (k = 0u; k < remaining; ++k) {
            uint32_t ia = idx[(k + remaining - 1u) % remaining];
            uint32_t ib = idx[k];
            uint32_t ic = idx[(k + 1u) % remaining];
            const float* a = &xy[ia * 2u];
            const float* b = &xy[ib * 2u];
            const float* c = &xy[ic * 2u];
            float cr = sa_tri_area2(a, b, c);
            uint32_t j;
            int ear = 1;
            if (ccw ? cr <= 1e-12f : cr >= -1e-12f) continue; /* reflex */
            for (j = 0u; j < remaining; ++j) {
                uint32_t ip = idx[j];
                if (ip == ia || ip == ib || ip == ic) continue;
                if (sa_point_in_tri(&xy[ip * 2u], a, b, c)) { ear = 0; break; }
            }
            if (!ear) continue;
            if (tris < max_tris) {
                out_indices[tris * 3u] = ia;
                out_indices[tris * 3u + 1u] = ib;
                out_indices[tris * 3u + 2u] = ic;
            }
            tris++;
            /* Remove vertex ib. */
            {
                uint32_t m;
                for (m = k; m + 1u < remaining; ++m) idx[m] = idx[m + 1u];
            }
            remaining--;
            clipped = 1;
            break;
        }
        if (!clipped) break;
    }
    if (remaining == 3u && tris < max_tris) {
        out_indices[tris * 3u] = idx[0];
        out_indices[tris * 3u + 1u] = idx[1];
        out_indices[tris * 3u + 2u] = idx[2];
        tris++;
    }
    sage_free(NULL, idx);
    return tris;
}

uint32_t sage_author_stroke_tessellate(const float* xy, uint32_t n, float width,
                                       float** out_verts, uint32_t** out_indices,
                                       const SageAllocator* allocator) {
    float* verts;
    uint32_t* idx;
    uint32_t i, tris;
    float half = width * 0.5f;
    if (!xy || n < 2u || !out_verts || !out_indices || width <= 0.0f) return 0u;
    *out_verts = NULL; *out_indices = NULL;
    verts = (float*)sage_alloc(allocator, (size_t)n * 2u * 2u * sizeof(float));
    idx = (uint32_t*)sage_alloc(allocator, (size_t)(n - 1u) * 6u * sizeof(uint32_t));
    if (!verts || !idx) { sage_free(allocator, verts); sage_free(allocator, idx); return 0u; }
    for (i = 0u; i < n; ++i) {
        float dx, dy, len, nx, ny;
        uint32_t i0 = i > 0u ? i - 1u : i;
        uint32_t i1 = i + 1u < n ? i + 1u : i;
        dx = xy[i1 * 2u] - xy[i0 * 2u];
        dy = xy[i1 * 2u + 1u] - xy[i0 * 2u + 1u];
        len = sqrtf(dx * dx + dy * dy);
        if (len < 1e-9f) { nx = 0.0f; ny = 1.0f; }
        else { nx = -dy / len; ny = dx / len; }
        verts[(i * 2u) * 2u] = xy[i * 2u] + nx * half;
        verts[(i * 2u) * 2u + 1u] = xy[i * 2u + 1u] + ny * half;
        verts[(i * 2u + 1u) * 2u] = xy[i * 2u] - nx * half;
        verts[(i * 2u + 1u) * 2u + 1u] = xy[i * 2u + 1u] - ny * half;
    }
    for (i = 0u; i + 1u < n; ++i) {
        uint32_t a = i * 2u, b = i * 2u + 1u, c = (i + 1u) * 2u, d = (i + 1u) * 2u + 1u;
        idx[i * 6u] = a; idx[i * 6u + 1u] = b; idx[i * 6u + 2u] = c;
        idx[i * 6u + 3u] = b; idx[i * 6u + 4u] = d; idx[i * 6u + 5u] = c;
    }
    tris = (n - 1u) * 2u;
    *out_verts = verts;
    *out_indices = idx;
    return tris;
}

/* =========================================================================
 * Boolean ops via even-odd coverage + marching-squares contour extraction.
 * Robust for arbitrary (incl. self-touching) closed polylines; output contours
 * are sampled at a resolution derived from the input bounding box.
 * =========================================================================*/
static int sa_point_in_poly(const float* xy, uint32_t n, float x, float y) {
    int inside = 0;
    uint32_t i, j;
    for (i = 0u, j = n - 1u; i < n; j = i++) {
        float xi = xy[i * 2u], yi = xy[i * 2u + 1u];
        float xj = xy[j * 2u], yj = xy[j * 2u + 1u];
        if (((yi > y) != (yj > y)) &&
            (x < (xj - xi) * (y - yi) / (yj - yi + 1e-30f) + xi))
            inside = !inside;
    }
    return inside;
}

uint32_t sage_author_bool(const float* a_xy, const uint32_t* a_counts, uint32_t a_contours,
                          const float* b_xy, const uint32_t* b_counts, uint32_t b_contours,
                          SageAuthorBool op, float** out_xy, uint32_t** out_counts,
                          const SageAllocator* allocator) {
    float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
    uint32_t res, gx, gy, i, c;
    uint8_t* ca;
    uint8_t* cb;
    uint8_t* cov;
    uint32_t a_off = 0u, b_off = 0u;
    uint32_t contours = 0u;
    float* xy_out = NULL;
    uint32_t* counts_out = NULL;
    uint32_t xy_cap = 0u, xy_count = 0u, counts_cap = 0u;
    uint8_t* visited;

    if (!out_xy || !out_counts) return 0u;
    *out_xy = NULL; *out_counts = NULL;
    for (i = 0u; i < a_contours; ++i) {
        uint32_t k;
        for (k = 0u; k < a_counts[i]; ++k) {
            float x = a_xy[(a_off + k) * 2u], y = a_xy[(a_off + k) * 2u + 1u];
            if (x < minx) minx = x; if (x > maxx) maxx = x;
            if (y < miny) miny = y; if (y > maxy) maxy = y;
        }
        a_off += a_counts[i];
    }
    for (i = 0u; i < b_contours; ++i) {
        uint32_t k;
        for (k = 0u; k < b_counts[i]; ++k) {
            float x = b_xy[(b_off + k) * 2u], y = b_xy[(b_off + k) * 2u + 1u];
            if (x < minx) minx = x; if (x > maxx) maxx = x;
            if (y < miny) miny = y; if (y > maxy) maxy = y;
        }
        b_off += b_counts[i];
    }
    if (minx > maxx) return 0u;
    {
        float span = (maxx - minx) > (maxy - miny) ? (maxx - minx) : (maxy - miny);
        res = 256u;
        if (span <= 0.0f) span = 1.0f;
        gx = res; gy = res;
        (void)span;
    }
    ca = (uint8_t*)sage_calloc(allocator, (size_t)gx * gy, 1u);
    cb = (uint8_t*)sage_calloc(allocator, (size_t)gx * gy, 1u);
    cov = (uint8_t*)sage_calloc(allocator, (size_t)gx * gy, 1u);
    visited = (uint8_t*)sage_calloc(allocator, (size_t)gx * gy, 1u);
    if (!ca || !cb || !cov || !visited) {
        sage_free(allocator, ca); sage_free(allocator, cb);
        sage_free(allocator, cov); sage_free(allocator, visited);
        return 0u;
    }
    /* Rasterize coverage by point-in-polygon at cell centers. */
    for (gy = 0u; gy < res; ++gy) {
        for (gx = 0u; gx < res; ++gx) {
            float x = minx + ((float)gx + 0.5f) / (float)res * (maxx - minx);
            float y = miny + ((float)gy + 0.5f) / (float)res * (maxy - miny);
            uint32_t cell = gy * res + gx;
            int in_a = 0, in_b = 0;
            uint32_t ao = 0u, bo = 0u;
            for (c = 0u; c < a_contours; ++c) {
                if (sa_point_in_poly(a_xy + ao * 2u, a_counts[c], x, y)) in_a = !in_a;
                ao += a_counts[c];
            }
            for (c = 0u; c < b_contours; ++c) {
                if (sa_point_in_poly(b_xy + bo * 2u, b_counts[c], x, y)) in_b = !in_b;
                bo += b_counts[c];
            }
            ca[cell] = (uint8_t)in_a;
            cb[cell] = (uint8_t)in_b;
            switch (op) {
                case SAGE_AUTHOR_BOOL_UNION: cov[cell] = (uint8_t)(in_a || in_b); break;
                case SAGE_AUTHOR_BOOL_INTERSECT: cov[cell] = (uint8_t)(in_a && in_b); break;
                case SAGE_AUTHOR_BOOL_SUBTRACT: cov[cell] = (uint8_t)(in_a && !in_b); break;
                default: cov[cell] = 0; break;
            }
        }
    }
    /* Marching squares: trace boundary contours of the coverage mask. */
    {
        float stepx = (maxx - minx) / (float)res;
        float stepy = (maxy - miny) / (float)res;
        uint32_t sx, sy;
        for (sy = 0u; sy < res; ++sy) {
            for (sx = 0u; sx < res; ++sx) {
                uint32_t cell = sy * res + sx;
                int x, y, dir;
                uint32_t start;
                if (!cov[cell] || visited[cell]) continue;
                /* Find a boundary cell to start a contour (cov=1 with a cov=0 neighbor). */
                {
                    int boundary = 0;
                    if (sx == 0u || !cov[cell - 1u]) boundary = 1;
                    if (sx + 1u == res || !cov[cell + 1u]) boundary = 1;
                    if (sy == 0u || !cov[cell - res]) boundary = 1;
                    if (sy + 1u == res || !cov[cell + res]) boundary = 1;
                    if (!boundary) { visited[cell] = 1; continue; }
                }
                /* Trace the contour by wall-following on the cell grid. */
                if (xy_count + 4u > xy_cap) {
                    uint32_t nc = xy_cap ? xy_cap * 2u : 1024u;
                    float* nv = (float*)sage_realloc(allocator, xy_out, (size_t)nc * 2u * sizeof(float));
                    if (!nv) break;
                    xy_out = nv; xy_cap = nc;
                }
                start = cell;
                x = (int)sx; y = (int)sy;
                dir = 0;
                {
                    uint32_t steps = 0u;
                    uint32_t max_steps = res * res * 4u + 16u;
                    do {
                        uint32_t cc = (uint32_t)y * res + (uint32_t)x;
                        float px = minx + ((float)x + 0.5f) * stepx;
                        float py = miny + ((float)y + 0.5f) * stepy;
                        if (xy_count + 1u > xy_cap) {
                            uint32_t nc = xy_cap ? xy_cap * 2u : 1024u;
                            float* nv = (float*)sage_realloc(allocator, xy_out, (size_t)nc * 2u * sizeof(float));
                            if (!nv) break;
                            xy_out = nv; xy_cap = nc;
                        }
                        xy_out[xy_count * 2u] = px;
                        xy_out[xy_count * 2u + 1u] = py;
                        xy_count++;
                        visited[cc] = 1;
                        /* Turn right if possible, else straight, else left, else back. */
                        {
                            static const int dx[4] = { 1, 0, -1, 0 };
                            static const int dy[4] = { 0, 1, 0, -1 };
                            int found = 0, t;
                            for (t = 0; t < 4; ++t) {
                                int nd = (dir + 3 + t) % 4; /* right, straight, left, back */
                                int nx = x + dx[nd], ny = y + dy[nd];
                                if (nx < 0 || ny < 0 || nx >= (int)res || ny >= (int)res) continue;
                                if (cov[(uint32_t)ny * res + (uint32_t)nx]) {
                                    dir = nd; x = nx; y = ny; found = 1; break;
                                }
                            }
                            if (!found) break;
                        }
                        steps++;
                        if ((uint32_t)y * res + (uint32_t)x == start && steps > 2u) break;
                        if (steps > max_steps) break;
                    } while (1);
                }
                if (xy_count > 0u) {
                    if (contours == counts_cap) {
                        uint32_t nc = counts_cap ? counts_cap * 2u : 16u;
                        uint32_t* ncnt = (uint32_t*)sage_realloc(allocator, counts_out, (size_t)nc * sizeof(uint32_t));
                        if (!ncnt) break;
                        counts_out = ncnt; counts_cap = nc;
                    }
                    /* Count points added for this contour. */
                    {
                        uint32_t prev_total = 0u, q;
                        for (q = 0u; q < contours; ++q) prev_total += counts_out[q];
                        counts_out[contours] = xy_count - prev_total;
                    }
                    contours++;
                }
            }
        }
    }
    sage_free(allocator, ca);
    sage_free(allocator, cb);
    sage_free(allocator, cov);
    sage_free(allocator, visited);
    *out_xy = xy_out;
    *out_counts = counts_out;
    return contours;
}
