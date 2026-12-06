/*
 * SAGE M10 Navigation Mesh Baker, A* Pathfinder & String-Pulling Smoother.
 *
 * Pure C99, zero OS/stdio/C++ dependencies, deterministic on macOS and KUMO.
 */
#include "sage/sage_ai.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

struct SageNavMesh {
    SageAllocator allocator;
    SageNavMeshConfig cfg;
    uint8_t* cells; /* SageNavArea per grid cell */
    uint32_t walkable_count;
};

SageNavMeshConfig sage_nav_config_default(void) {
    SageNavMeshConfig c;
    memset(&c, 0, sizeof(c));
    c.origin_xz[0] = -40.0f;
    c.origin_xz[1] = -40.0f;
    c.cell_size_m = 1.0f;
    c.width_cells = 80u;
    c.depth_cells = 80u;
    c.agent_radius_m = 0.40f;
    return c;
}

static int nav_world_to_cell(const SageNavMesh* nav, float wx, float wz, int32_t* out_cx, int32_t* out_cz) {
    int32_t cx = (int32_t)floorf((wx - nav->cfg.origin_xz[0]) / nav->cfg.cell_size_m);
    int32_t cz = (int32_t)floorf((wz - nav->cfg.origin_xz[1]) / nav->cfg.cell_size_m);
    if (cx < 0 || cz < 0 || (uint32_t)cx >= nav->cfg.width_cells || (uint32_t)cz >= nav->cfg.depth_cells) {
        return 0;
    }
    *out_cx = cx;
    *out_cz = cz;
    return 1;
}

static void nav_cell_to_world(const SageNavMesh* nav, int32_t cx, int32_t cz, float out[3]) {
    out[0] = nav->cfg.origin_xz[0] + ((float)cx + 0.5f) * nav->cfg.cell_size_m;
    out[1] = 0.0f;
    out[2] = nav->cfg.origin_xz[1] + ((float)cz + 0.5f) * nav->cfg.cell_size_m;
}

SageNavMesh* sage_nav_bake(const SageNavMeshConfig* config,
                           const SageNavObstacle* obstacles,
                           uint32_t obstacle_count,
                           const SageNavAreaVolume* areas,
                           uint32_t area_count,
                           const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageNavMeshConfig cfg = config ? *config : sage_nav_config_default();
    if (cfg.width_cells < 4u || cfg.depth_cells < 4u || cfg.cell_size_m <= 0.05f ||
        cfg.width_cells > 512u || cfg.depth_cells > 512u) {
        return NULL;
    }

    SageNavMesh* nav = (SageNavMesh*)sage_calloc(&alloc, 1u, sizeof(*nav));
    if (!nav) return NULL;
    nav->allocator = alloc;
    nav->cfg = cfg;
    size_t total = (size_t)cfg.width_cells * (size_t)cfg.depth_cells;
    nav->cells = (uint8_t*)sage_alloc(&alloc, total);
    if (!nav->cells) {
        sage_free(&alloc, nav);
        return NULL;
    }
    memset(nav->cells, (int)SAGE_NAV_AREA_SIDEWALK, total);

    /* Apply area volumes first (roads, crosswalks, shelters). */
    for (uint32_t a = 0u; a < area_count; ++a) {
        const SageNavAreaVolume* v = &areas[a];
        int32_t x0 = (int32_t)floorf((v->aabb_min[0] - cfg.origin_xz[0]) / cfg.cell_size_m);
        int32_t x1 = (int32_t)floorf((v->aabb_max[0] - cfg.origin_xz[0]) / cfg.cell_size_m);
        int32_t z0 = (int32_t)floorf((v->aabb_min[2] - cfg.origin_xz[1]) / cfg.cell_size_m);
        int32_t z1 = (int32_t)floorf((v->aabb_max[2] - cfg.origin_xz[1]) / cfg.cell_size_m);
        if (x0 < 0) x0 = 0;
        if (z0 < 0) z0 = 0;
        if (x1 >= (int32_t)cfg.width_cells) x1 = (int32_t)cfg.width_cells - 1;
        if (z1 >= (int32_t)cfg.depth_cells) z1 = (int32_t)cfg.depth_cells - 1;
        for (int32_t z = z0; z <= z1; ++z) {
            for (int32_t x = x0; x <= x1; ++x) {
                nav->cells[(size_t)z * cfg.width_cells + (size_t)x] = (uint8_t)v->area;
            }
        }
    }

    /* Carve static obstacles inflated by agent_radius_m. */
    float pad = cfg.agent_radius_m > 0.0f ? cfg.agent_radius_m : 0.0f;
    for (uint32_t o = 0u; o < obstacle_count; ++o) {
        const SageNavObstacle* ob = &obstacles[o];
        int32_t x0 = (int32_t)floorf((ob->aabb_min[0] - pad - cfg.origin_xz[0]) / cfg.cell_size_m);
        int32_t x1 = (int32_t)floorf((ob->aabb_max[0] + pad - cfg.origin_xz[0]) / cfg.cell_size_m);
        int32_t z0 = (int32_t)floorf((ob->aabb_min[2] - pad - cfg.origin_xz[1]) / cfg.cell_size_m);
        int32_t z1 = (int32_t)floorf((ob->aabb_max[2] + pad - cfg.origin_xz[1]) / cfg.cell_size_m);
        if (x0 < 0) x0 = 0;
        if (z0 < 0) z0 = 0;
        if (x1 >= (int32_t)cfg.width_cells) x1 = (int32_t)cfg.width_cells - 1;
        if (z1 >= (int32_t)cfg.depth_cells) z1 = (int32_t)cfg.depth_cells - 1;
        for (int32_t z = z0; z <= z1; ++z) {
            for (int32_t x = x0; x <= x1; ++x) {
                nav->cells[(size_t)z * cfg.width_cells + (size_t)x] = (uint8_t)SAGE_NAV_AREA_BLOCKED;
            }
        }
    }

    uint32_t walk = 0u;
    for (size_t i = 0u; i < total; ++i) {
        if (nav->cells[i] != SAGE_NAV_AREA_BLOCKED) walk++;
    }
    nav->walkable_count = walk;
    return nav;
}

void sage_nav_destroy(SageNavMesh* nav) {
    if (!nav) return;
    SageAllocator alloc = nav->allocator;
    sage_free(&alloc, nav->cells);
    sage_free(&alloc, nav);
}

SageNavArea sage_nav_sample_area(const SageNavMesh* nav, float wx, float wz) {
    int32_t cx, cz;
    if (!nav || !nav_world_to_cell(nav, wx, wz, &cx, &cz)) return SAGE_NAV_AREA_BLOCKED;
    return (SageNavArea)nav->cells[(size_t)cz * nav->cfg.width_cells + (size_t)cx];
}

uint32_t sage_nav_walkable_count(const SageNavMesh* nav) {
    return nav ? nav->walkable_count : 0u;
}

static float area_step_cost(SageNavArea area, int32_t avoid_roads) {
    switch (area) {
    case SAGE_NAV_AREA_SIDEWALK:  return 1.0f;
    case SAGE_NAV_AREA_SHELTER:   return 1.0f;
    case SAGE_NAV_AREA_CROSSWALK: return 1.35f;
    case SAGE_NAV_AREA_ROAD:      return avoid_roads ? 5.5f : 1.2f;
    case SAGE_NAV_AREA_BLOCKED:
    default:                      return 1e9f;
    }
}

/* Bresenham / DDA grid LOS check used for string-pulling path smoothing. */
static int nav_grid_los(const SageNavMesh* nav,
                        int32_t x0, int32_t z0,
                        int32_t x1, int32_t z1,
                        int32_t avoid_roads) {
    int32_t dx = abs(x1 - x0), dz = abs(z1 - z0);
    int32_t sx = (x0 < x1) ? 1 : -1;
    int32_t sz = (z0 < z1) ? 1 : -1;
    int32_t err = dx - dz;
    int32_t cx = x0, cz = z0;
    uint32_t w = nav->cfg.width_cells;

    for (;;) {
        SageNavArea a = (SageNavArea)nav->cells[(size_t)cz * w + (size_t)cx];
        if (a == SAGE_NAV_AREA_BLOCKED) return 0;
        if (avoid_roads && a == SAGE_NAV_AREA_ROAD) return 0;
        if (cx == x1 && cz == z1) return 1;
        int32_t e2 = 2 * err;
        if (e2 > -dz) { err -= dz; cx += sx; }
        if (e2 <  dx) { err += dx; cz += sz; }
    }
}

/* Binary min-heap for fast A* search (zero heap thrash inside loops). */
typedef struct HeapNode { uint32_t idx; float f; } HeapNode;

static void heap_push(HeapNode* heap, uint32_t* len, uint32_t idx, float f) {
    uint32_t i = (*len)++;
    heap[i].idx = idx;
    heap[i].f = f;
    while (i > 0u) {
        uint32_t p = (i - 1u) >> 1;
        if (heap[p].f <= heap[i].f) break;
        HeapNode tmp = heap[p]; heap[p] = heap[i]; heap[i] = tmp;
        i = p;
    }
}

static HeapNode heap_pop(HeapNode* heap, uint32_t* len) {
    HeapNode top = heap[0];
    uint32_t n = --(*len);
    heap[0] = heap[n];
    uint32_t i = 0u;
    for (;;) {
        uint32_t l = (i << 1) + 1u, r = l + 1u, smallest = i;
        if (l < n && heap[l].f < heap[smallest].f) smallest = l;
        if (r < n && heap[r].f < heap[smallest].f) smallest = r;
        if (smallest == i) break;
        HeapNode tmp = heap[i]; heap[i] = heap[smallest]; heap[smallest] = tmp;
        i = smallest;
    }
    return top;
}

static int find_nearest_walkable_cell(const SageNavMesh* nav, int32_t cx, int32_t cz,
                                      int32_t* out_cx, int32_t* out_cz) {
    uint32_t w = nav->cfg.width_cells, d = nav->cfg.depth_cells;
    if (cx < 0) cx = 0; if (cz < 0) cz = 0;
    if (cx >= (int32_t)w) cx = (int32_t)w - 1;
    if (cz >= (int32_t)d) cz = (int32_t)d - 1;
    if (nav->cells[(size_t)cz * w + (size_t)cx] != SAGE_NAV_AREA_BLOCKED) {
        *out_cx = cx; *out_cz = cz;
        return 1;
    }
    for (int32_t r = 1; r <= 6; ++r) {
        for (int32_t dz = -r; dz <= r; ++dz) {
            for (int32_t dx = -r; dx <= r; ++dx) {
                int32_t nx = cx + dx, nz = cz + dz;
                if (nx < 0 || nz < 0 || nx >= (int32_t)w || nz >= (int32_t)d) continue;
                if (nav->cells[(size_t)nz * w + (size_t)nx] != SAGE_NAV_AREA_BLOCKED) {
                    *out_cx = nx; *out_cz = nz;
                    return 1;
                }
            }
        }
    }
    return 0;
}

SageResult sage_nav_find_path(const SageNavMesh* nav,
                              const float start_m[3],
                              const float goal_m[3],
                              int32_t avoid_roads,
                              SageNavPath* out_path) {
    if (!nav || !start_m || !goal_m || !out_path) return SAGE_ERR_ARGUMENT;
    memset(out_path, 0, sizeof(*out_path));

    int32_t sx = (int32_t)floorf((start_m[0] - nav->cfg.origin_xz[0]) / nav->cfg.cell_size_m);
    int32_t sz = (int32_t)floorf((start_m[2] - nav->cfg.origin_xz[1]) / nav->cfg.cell_size_m);
    int32_t gx = (int32_t)floorf((goal_m[0]  - nav->cfg.origin_xz[0]) / nav->cfg.cell_size_m);
    int32_t gz = (int32_t)floorf((goal_m[2]  - nav->cfg.origin_xz[1]) / nav->cfg.cell_size_m);
    if (!find_nearest_walkable_cell(nav, sx, sz, &sx, &sz) ||
        !find_nearest_walkable_cell(nav, gx, gz, &gx, &gz)) {
        return SAGE_ERR_NOT_FOUND;
    }

    uint32_t w = nav->cfg.width_cells, d = nav->cfg.depth_cells;
    size_t total = (size_t)w * (size_t)d;
    uint32_t s_idx = (uint32_t)sz * w + (uint32_t)sx;
    uint32_t g_idx = (uint32_t)gz * w + (uint32_t)gx;

    if (s_idx == g_idx) {
        out_path->count = 1u;
        memcpy(out_path->points[0], goal_m, sizeof(float) * 3u);
        return SAGE_OK;
    }

    SageAllocator alloc = nav->allocator;
    float* g_score = (float*)sage_alloc(&alloc, total * sizeof(float));
    int32_t* parent = (int32_t*)sage_alloc(&alloc, total * sizeof(int32_t));
    uint8_t* closed = (uint8_t*)sage_calloc(&alloc, total, 1u);
    HeapNode* heap = (HeapNode*)sage_alloc(&alloc, total * 2u * sizeof(HeapNode));
    if (!g_score || !parent || !closed || !heap) {
        sage_free(&alloc, g_score); sage_free(&alloc, parent);
        sage_free(&alloc, closed); sage_free(&alloc, heap);
        return SAGE_ERR_NOMEM;
    }
    for (size_t i = 0u; i < total; ++i) { g_score[i] = 1e30f; parent[i] = -1; }

    uint32_t heap_len = 0u;
    g_score[s_idx] = 0.0f;
    heap_push(heap, &heap_len, s_idx, hypotf((float)(gx - sx), (float)(gz - sz)));

    static const int32_t kDx[8] = { 1, -1, 0, 0,  1,  1, -1, -1 };
    static const int32_t kDz[8] = { 0,  0, 1, -1, 1, -1,  1, -1 };
    static const float   kDc[8] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.4142135f, 1.4142135f, 1.4142135f, 1.4142135f };

    int found = 0;
    while (heap_len > 0u) {
        HeapNode cur = heap_pop(heap, &heap_len);
        if (closed[cur.idx]) continue;
        closed[cur.idx] = 1u;
        if (cur.idx == g_idx) { found = 1; break; }

        int32_t cx = (int32_t)(cur.idx % w);
        int32_t cz = (int32_t)(cur.idx / w);

        for (int dir = 0; dir < 8; ++dir) {
            int32_t nx = cx + kDx[dir], nz = cz + kDz[dir];
            if (nx < 0 || nz < 0 || nx >= (int32_t)w || nz >= (int32_t)d) continue;
            uint32_t nidx = (uint32_t)nz * w + (uint32_t)nx;
            if (closed[nidx]) continue;
            SageNavArea na = (SageNavArea)nav->cells[nidx];
            if (na == SAGE_NAV_AREA_BLOCKED) continue;
            /* Prevent corner cutting diagonally across blocked walls */
            if (dir >= 4) {
                if (nav->cells[(size_t)cz * w + (size_t)nx] == SAGE_NAV_AREA_BLOCKED ||
                    nav->cells[(size_t)nz * w + (size_t)cx] == SAGE_NAV_AREA_BLOCKED) {
                    continue;
                }
            }
            float tent = g_score[cur.idx] + kDc[dir] * area_step_cost(na, avoid_roads);
            if (tent < g_score[nidx]) {
                g_score[nidx] = tent;
                parent[nidx] = (int32_t)cur.idx;
                float h = hypotf((float)(gx - nx), (float)(gz - nz));
                if (heap_len < total * 2u) heap_push(heap, &heap_len, nidx, tent + h);
            }
        }
    }

    if (!found) {
        sage_free(&alloc, g_score); sage_free(&alloc, parent);
        sage_free(&alloc, closed); sage_free(&alloc, heap);
        return SAGE_ERR_NOT_FOUND;
    }

    /* Reconstruct raw cell chain backwards, then reverse. */
    uint32_t raw_cap = (uint32_t)total;
    uint32_t* raw = (uint32_t*)sage_alloc(&alloc, raw_cap * sizeof(uint32_t));
    uint32_t raw_len = 0u;
    if (raw) {
        int32_t cur = (int32_t)g_idx;
        while (cur >= 0 && raw_len < raw_cap) {
            raw[raw_len++] = (uint32_t)cur;
            if ((uint32_t)cur == s_idx) break;
            cur = parent[cur];
        }
        /* Reverse into start -> goal order */
        for (uint32_t i = 0u; i < raw_len / 2u; ++i) {
            uint32_t tmp = raw[i]; raw[i] = raw[raw_len - 1u - i]; raw[raw_len - 1u - i] = tmp;
        }

        /* String-pulling LOS smoothing: greedily skip intermediate waypoints with clear LOS */
        uint32_t anchor = 0u;
        nav_cell_to_world(nav, (int32_t)(raw[0] % w), (int32_t)(raw[0] / w), out_path->points[out_path->count++]);
        while (anchor + 1u < raw_len && out_path->count < SAGE_AI_MAX_PATH_POINTS) {
            int32_t ax = (int32_t)(raw[anchor] % w), az = (int32_t)(raw[anchor] / w);
            uint32_t best = anchor + 1u;
            for (uint32_t probe = raw_len - 1u; probe > anchor + 1u; --probe) {
                int32_t px = (int32_t)(raw[probe] % w), pz = (int32_t)(raw[probe] / w);
                if (nav_grid_los(nav, ax, az, px, pz, avoid_roads)) {
                    best = probe;
                    break;
                }
            }
            anchor = best;
            nav_cell_to_world(nav, (int32_t)(raw[anchor] % w), (int32_t)(raw[anchor] / w),
                              out_path->points[out_path->count++]);
        }
        /* Snap final waypoint precisely to goal XZ */
        if (out_path->count > 0u) {
            out_path->points[out_path->count - 1u][0] = goal_m[0];
            out_path->points[out_path->count - 1u][1] = goal_m[1];
            out_path->points[out_path->count - 1u][2] = goal_m[2];
        }
        sage_free(&alloc, raw);
    }

    sage_free(&alloc, g_score); sage_free(&alloc, parent);
    sage_free(&alloc, closed); sage_free(&alloc, heap);
    return (out_path->count > 0u) ? SAGE_OK : SAGE_ERR_NOT_FOUND;
}

SageResult sage_nav_find_nearest_area(const SageNavMesh* nav,
                                      const float origin_m[3],
                                      SageNavArea desired_area,
                                      float out_pos_m[3]) {
    if (!nav || !origin_m || !out_pos_m) return SAGE_ERR_ARGUMENT;
    uint32_t w = nav->cfg.width_cells, d = nav->cfg.depth_cells;
    float best_d2 = 1e30f;
    int found = 0;
    for (uint32_t z = 0u; z < d; ++z) {
        for (uint32_t x = 0u; x < w; ++x) {
            if ((SageNavArea)nav->cells[(size_t)z * w + x] != desired_area) continue;
            float p[3];
            nav_cell_to_world(nav, (int32_t)x, (int32_t)z, p);
            float dx = p[0] - origin_m[0], dz = p[2] - origin_m[2];
            float d2 = dx * dx + dz * dz;
            if (d2 < best_d2) {
                best_d2 = d2;
                memcpy(out_pos_m, p, sizeof(float) * 3u);
                found = 1;
            }
        }
    }
    return found ? SAGE_OK : SAGE_ERR_NOT_FOUND;
}
