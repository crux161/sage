/*
 * SAGE M9 Heightfield Terrain, MLO Interior Portal Occlusion Volumes,
 * 6-Plane Frustum + 64x36 Software Hi-Z Occlusion Culling, and LOD Selection.
 *
 * Pure C99, zero OS/stdio dependencies, KUMO/relibc safe.
 */
#include "sage/sage_stream.h"
#include "sage/sage_probe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static float st_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float st_minf(float a, float b) { return a < b ? a : b; }
static float st_maxf(float a, float b) { return a > b ? a : b; }

static void st_copy_name(char dst[32], const char* src) {
    if (!src) { dst[0] = '\0'; return; }
    strncpy(dst, src, 31u);
    dst[31] = '\0';
}

/* =========================================================================
 * MLO Interior Rooms & Portal Occlusion Volumes
 * =========================================================================*/
void sage_mlo_bind_probe(SageMloInterior* mlo, SageProbeVolume* volume) {
    if (!mlo) return;
    mlo->probe_volume = volume;
}

void sage_mlo_init(SageMloInterior* mlo, const char* name) {
    if (!mlo) return;
    memset(mlo, 0, sizeof(*mlo));
    st_copy_name(mlo->name, name);
    for (int k = 0; k < 3; ++k) {
        mlo->outer_min[k] = 1e30f;
        mlo->outer_max[k] = -1e30f;
    }
}

int32_t sage_mlo_add_room(SageMloInterior* mlo,
                          const char* name,
                          const float aabb_min[3],
                          const float aabb_max[3]) {
    if (!mlo || !aabb_min || !aabb_max || mlo->room_count >= SAGE_STREAM_MAX_MLO_ROOMS) {
        return -1;
    }
    int32_t idx = (int32_t)mlo->room_count++;
    SageMloRoom* r = &mlo->rooms[idx];
    memset(r, 0, sizeof(*r));
    st_copy_name(r->name, name);
    memcpy(r->aabb_min, aabb_min, sizeof(float) * 3u);
    memcpy(r->aabb_max, aabb_max, sizeof(float) * 3u);
    for (int k = 0; k < 3; ++k) {
        if (aabb_min[k] < mlo->outer_min[k]) mlo->outer_min[k] = aabb_min[k];
        if (aabb_max[k] > mlo->outer_max[k]) mlo->outer_max[k] = aabb_max[k];
    }
    return idx;
}

int32_t sage_mlo_add_portal(SageMloInterior* mlo,
                            int32_t room_a,
                            int32_t room_b,
                            const float corners[4][3],
                            float open_fraction) {
    if (!mlo || !corners || mlo->portal_count >= SAGE_STREAM_MAX_MLO_PORTALS) {
        return -1;
    }
    int32_t idx = (int32_t)mlo->portal_count++;
    SageMloPortal* p = &mlo->portals[idx];
    memset(p, 0, sizeof(*p));
    p->room_a = room_a;
    p->room_b = room_b;
    memcpy(p->corners, corners, sizeof(float) * 12u);
    p->open_fraction = st_clampf(open_fraction, 0.0f, 1.0f);

    float e1[3] = {
        corners[1][0] - corners[0][0],
        corners[1][1] - corners[0][1],
        corners[1][2] - corners[0][2]
    };
    float e2[3] = {
        corners[2][0] - corners[0][0],
        corners[2][1] - corners[0][1],
        corners[2][2] - corners[0][2]
    };
    p->normal[0] = e1[1] * e2[2] - e1[2] * e2[1];
    p->normal[1] = e1[2] * e2[0] - e1[0] * e2[2];
    p->normal[2] = e1[0] * e2[1] - e1[1] * e2[0];
    float len = sqrtf(p->normal[0]*p->normal[0] + p->normal[1]*p->normal[1] + p->normal[2]*p->normal[2]);
    if (len > 1e-6f) {
        p->normal[0] /= len; p->normal[1] /= len; p->normal[2] /= len;
    }
    return idx;
}

int32_t sage_mlo_find_room(const SageMloInterior* mlo, const float p[3]) {
    if (!mlo || !p) return SAGE_MLO_EXTERIOR;
    for (uint32_t i = 0u; i < mlo->room_count; ++i) {
        const SageMloRoom* r = &mlo->rooms[i];
        if (p[0] >= r->aabb_min[0] && p[0] <= r->aabb_max[0] &&
            p[1] >= r->aabb_min[1] && p[1] <= r->aabb_max[1] &&
            p[2] >= r->aabb_min[2] && p[2] <= r->aabb_max[2]) {
            return (int32_t)i;
        }
    }
    return SAGE_MLO_EXTERIOR;
}

static int aabb_in_frustum(const float planes[6][4], const float mn[3], const float mx[3]) {
    for (int i = 0; i < 6; ++i) {
        float px = planes[i][0] >= 0.0f ? mx[0] : mn[0];
        float py = planes[i][1] >= 0.0f ? mx[1] : mn[1];
        float pz = planes[i][2] >= 0.0f ? mx[2] : mn[2];
        if (planes[i][0] * px + planes[i][1] * py + planes[i][2] * pz + planes[i][3] < 0.0f) {
            return 0;
        }
    }
    return 1;
}

static int portal_in_frustum(const float planes[6][4], const SageMloPortal* p) {
    float mn[3] = { 1e30f, 1e30f, 1e30f };
    float mx[3] = { -1e30f, -1e30f, -1e30f };
    for (int c = 0; c < 4; ++c) {
        for (int k = 0; k < 3; ++k) {
            if (p->corners[c][k] < mn[k]) mn[k] = p->corners[c][k];
            if (p->corners[c][k] > mx[k]) mx[k] = p->corners[c][k];
        }
    }
    return aabb_in_frustum(planes, mn, mx);
}

static void mlo_walk_portals(const SageMloInterior* mlo,
                             int32_t cur_room,
                             const float frustum_planes[6][4],
                             int depth,
                             uint32_t visited_portals_mask,
                             SageMloVisibility* vis) {
    if (depth >= 4) return;
    for (uint32_t i = 0u; i < mlo->portal_count; ++i) {
        if (visited_portals_mask & (1u << i)) continue;
        const SageMloPortal* p = &mlo->portals[i];
        if (p->open_fraction <= 0.01f) continue;

        int32_t next_room = -999;
        if (p->room_a == cur_room) next_room = p->room_b;
        else if (p->room_b == cur_room) next_room = p->room_a;
        else continue;

        if (!portal_in_frustum(frustum_planes, p)) continue;

        vis->portals_traversed++;
        if (next_room == SAGE_MLO_EXTERIOR) {
            vis->exterior_visible = 1;
        } else if (next_room >= 0 && (uint32_t)next_room < mlo->room_count) {
            vis->visible_room_mask |= (1u << (uint32_t)next_room);
            mlo_walk_portals(mlo, next_room, frustum_planes, depth + 1,
                             visited_portals_mask | (1u << i), vis);
        }
    }
}

void sage_mlo_evaluate_visibility(const SageMloInterior* mlo,
                                  const float cam_pos[3],
                                  const float frustum_planes[6][4],
                                  SageMloVisibility* out_vis) {
    if (!out_vis) return;
    memset(out_vis, 0, sizeof(*out_vis));
    out_vis->camera_room = SAGE_MLO_EXTERIOR;
    out_vis->exterior_visible = 1;
    if (!mlo || !cam_pos || !frustum_planes) return;

    int32_t cur = sage_mlo_find_room(mlo, cam_pos);
    out_vis->camera_room = cur;
    if (cur == SAGE_MLO_EXTERIOR) {
        out_vis->exterior_visible = 1;
        mlo_walk_portals(mlo, SAGE_MLO_EXTERIOR, frustum_planes, 0, 0u, out_vis);
    } else {
        /* Inside an MLO room: exterior is culled unless an open portal reaches it! */
        out_vis->exterior_visible = 0;
        out_vis->visible_room_mask = (1u << (uint32_t)cur);
        mlo_walk_portals(mlo, cur, frustum_planes, 0, 0u, out_vis);
    }
}

/* =========================================================================
 * 6-Plane Frustum + 64x36 Software Hi-Z Occlusion Culler
 * =========================================================================*/
static void mat4_mul_col(const float a[16], const float b[16], float out[16]) {
    float r[16];
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            r[c * 4 + row] = a[0 * 4 + row] * b[c * 4 + 0] +
                             a[1 * 4 + row] * b[c * 4 + 1] +
                             a[2 * 4 + row] * b[c * 4 + 2] +
                             a[3 * 4 + row] * b[c * 4 + 3];
        }
    }
    memcpy(out, r, sizeof(r));
}

static void norm_plane(float p[4]) {
    float l = sqrtf(p[0]*p[0] + p[1]*p[1] + p[2]*p[2]);
    if (l > 1e-7f) {
        float inv = 1.0f / l;
        p[0] *= inv; p[1] *= inv; p[2] *= inv; p[3] *= inv;
    }
}

void sage_culler_begin(SageStreamCuller* culler,
                       const SageCamera3D* cam,
                       float aspect) {
    if (!culler || !cam) return;
    memset(culler, 0, sizeof(*culler));
    for (uint32_t i = 0u; i < 64u * 36u; ++i) culler->depth_buf[i] = 1.0f;
    memcpy(culler->cam_pos, cam->position, sizeof(float) * 3u);

    float fwd[3] = {
        cam->target[0] - cam->position[0],
        cam->target[1] - cam->position[1],
        cam->target[2] - cam->position[2]
    };
    float fl = sqrtf(fwd[0]*fwd[0] + fwd[1]*fwd[1] + fwd[2]*fwd[2]);
    if (fl > 1e-6f) { fwd[0] /= fl; fwd[1] /= fl; fwd[2] /= fl; }
    else { fwd[0] = 0.0f; fwd[1] = 0.0f; fwd[2] = -1.0f; }

    float r[3] = {
        fwd[1]*cam->up[2] - fwd[2]*cam->up[1],
        fwd[2]*cam->up[0] - fwd[0]*cam->up[2],
        fwd[0]*cam->up[1] - fwd[1]*cam->up[0]
    };
    float rl = sqrtf(r[0]*r[0] + r[1]*r[1] + r[2]*r[2]);
    if (rl > 1e-6f) { r[0] /= rl; r[1] /= rl; r[2] /= rl; }
    else { r[0] = 1.0f; r[1] = 0.0f; r[2] = 0.0f; }

    float u[3] = {
        r[1]*fwd[2] - r[2]*fwd[1],
        r[2]*fwd[0] - r[0]*fwd[2],
        r[0]*fwd[1] - r[1]*fwd[0]
    };

    float view[16] = {
        r[0], u[0], -fwd[0], 0.0f,
        r[1], u[1], -fwd[1], 0.0f,
        r[2], u[2], -fwd[2], 0.0f,
        -(r[0]*cam->position[0] + r[1]*cam->position[1] + r[2]*cam->position[2]),
        -(u[0]*cam->position[0] + u[1]*cam->position[1] + u[2]*cam->position[2]),
         (fwd[0]*cam->position[0] + fwd[1]*cam->position[1] + fwd[2]*cam->position[2]),
        1.0f
    };

    float fov = (cam->fov_y_degrees > 5.0f ? cam->fov_y_degrees : 60.0f) * (float)(M_PI / 180.0);
    culler->fov_y_rad = fov;
    float f = 1.0f / tanf(fov * 0.5f);
    float zn = cam->near_plane > 0.05f ? cam->near_plane : 0.1f;
    float zf = cam->far_plane > zn + 1.0f ? cam->far_plane : 1500.0f;
    float asp = aspect > 0.1f ? aspect : (16.0f / 9.0f);

    float proj[16] = {
        f / asp, 0.0f, 0.0f, 0.0f,
        0.0f, f, 0.0f, 0.0f,
        0.0f, 0.0f, zf / (zn - zf), -1.0f,
        0.0f, 0.0f, (zn * zf) / (zn - zf), 0.0f
    };

    mat4_mul_col(proj, view, culler->view_proj);
    const float* m = culler->view_proj;

    /* Gribb-Hartmann frustum plane extraction (column-major, Z in [0, 1]). */
    float r0[4] = { m[0], m[4], m[8],  m[12] };
    float r1[4] = { m[1], m[5], m[9],  m[13] };
    float r2[4] = { m[2], m[6], m[10], m[14] };
    float r3[4] = { m[3], m[7], m[11], m[15] };
    for (int k = 0; k < 4; ++k) {
        culler->frustum_planes[0][k] = r3[k] + r0[k]; /* Left */
        culler->frustum_planes[1][k] = r3[k] - r0[k]; /* Right */
        culler->frustum_planes[2][k] = r3[k] + r1[k]; /* Bottom */
        culler->frustum_planes[3][k] = r3[k] - r1[k]; /* Top */
        culler->frustum_planes[4][k] = r2[k];         /* Near (z >= 0) */
        culler->frustum_planes[5][k] = r3[k] - r2[k]; /* Far  (z <= w) */
    }
    for (int i = 0; i < 6; ++i) norm_plane(culler->frustum_planes[i]);
}

static int project_aabb_screen(const float vp[16],
                               const float mn[3],
                               const float mx[3],
                               int* out_x0, int* out_y0,
                               int* out_x1, int* out_y1,
                               float* out_zmin, float* out_zmax) {
    float sx0 = 1e9f, sy0 = 1e9f, sx1 = -1e9f, sy1 = -1e9f;
    float zmin = 1.0f, zmax = 0.0f;
    int any_in_front = 0;

    for (int c = 0; c < 8; ++c) {
        float px = (c & 1) ? mx[0] : mn[0];
        float py = (c & 2) ? mx[1] : mn[1];
        float pz = (c & 4) ? mx[2] : mn[2];
        float cx = vp[0]*px + vp[4]*py + vp[8]*pz  + vp[12];
        float cy = vp[1]*px + vp[5]*py + vp[9]*pz  + vp[13];
        float cz = vp[2]*px + vp[6]*py + vp[10]*pz + vp[14];
        float cw = vp[3]*px + vp[7]*py + vp[11]*pz + vp[15];
        if (cw <= 0.1f) {
            /* Box straddles near plane: cannot safely use as occluder or occlusion-cull */
            return 0;
        }
        any_in_front = 1;
        float invw = 1.0f / cw;
        float u = (cx * invw) * 0.5f + 0.5f;
        float v = 0.5f - (cy * invw) * 0.5f;
        float z = st_clampf(cz * invw, 0.0f, 1.0f);
        if (u < sx0) sx0 = u;
        if (u > sx1) sx1 = u;
        if (v < sy0) sy0 = v;
        if (v > sy1) sy1 = v;
        if (z < zmin) zmin = z;
        if (z > zmax) zmax = z;
    }
    if (!any_in_front) return 0;
    *out_x0 = (int)floorf(st_clampf(sx0, 0.0f, 1.0f) * 63.0f);
    *out_x1 = (int)ceilf(st_clampf(sx1, 0.0f, 1.0f) * 63.0f);
    *out_y0 = (int)floorf(st_clampf(sy0, 0.0f, 1.0f) * 35.0f);
    *out_y1 = (int)ceilf(st_clampf(sy1, 0.0f, 1.0f) * 35.0f);
    *out_zmin = zmin;
    *out_zmax = zmax;
    return 1;
}

void sage_culler_add_occluder_aabb(SageStreamCuller* culler,
                                   const float aabb_min[3],
                                   const float aabb_max[3]) {
    int x0, y0, x1, y1;
    float zmin, zmax;
    if (!culler || !aabb_min || !aabb_max) return;
    if (!aabb_in_frustum(culler->frustum_planes, aabb_min, aabb_max)) return;
    if (!project_aabb_screen(culler->view_proj, aabb_min, aabb_max,
                             &x0, &y0, &x1, &y1, &zmin, &zmax)) return;
    /* Conservative inner rectangle (shrink by 1 cell on borders) & far depth zmax so we never false-cull! */
    if (x1 - x0 < 3 || y1 - y0 < 3) return;
    for (int y = y0 + 1; y <= y1 - 1; ++y) {
        for (int x = x0 + 1; x <= x1 - 1; ++x) {
            uint32_t idx = (uint32_t)y * 64u + (uint32_t)x;
            if (zmax < culler->depth_buf[idx]) {
                culler->depth_buf[idx] = zmax;
            }
        }
    }
}

int32_t sage_culler_test_aabb(SageStreamCuller* culler,
                              const float aabb_min[3],
                              const float aabb_max[3]) {
    int x0, y0, x1, y1;
    float zmin, zmax;
    if (!culler || !aabb_min || !aabb_max) return 1;
    culler->tested++;
    if (!aabb_in_frustum(culler->frustum_planes, aabb_min, aabb_max)) {
        culler->frustum_culled++;
        return 0;
    }
    if (project_aabb_screen(culler->view_proj, aabb_min, aabb_max,
                            &x0, &y0, &x1, &y1, &zmin, &zmax)) {
        int any_visible = 0;
        for (int y = y0; y <= y1 && !any_visible; ++y) {
            for (int x = x0; x <= x1; ++x) {
                if (zmin <= culler->depth_buf[(uint32_t)y * 64u + (uint32_t)x] + 1e-4f) {
                    any_visible = 1;
                    break;
                }
            }
        }
        if (!any_visible) {
            culler->occlusion_culled++;
            return 0;
        }
    }
    culler->visible++;
    return 1;
}

SageLodTier sage_stream_select_lod(float dist_m,
                                   float bounding_radius_m,
                                   SageLodTier prev_tier) {
    float r = bounding_radius_m > 1.0f ? bounding_radius_m : 1.0f;
    float metric = dist_m / r; /* Normalized distance in object radii */
    /* Hysteresis band (+/- 10%) prevents rapid LOD popping at thresholds */
    float h0 = (prev_tier == SAGE_LOD_0) ? 16.5f : 14.5f;
    float h1 = (prev_tier == SAGE_LOD_1) ? 38.0f : 34.0f;
    float h2 = (prev_tier == SAGE_LOD_2) ? 85.0f : 76.0f;
    if (metric < h0) return SAGE_LOD_0;
    if (metric < h1) return SAGE_LOD_1;
    if (metric < h2) return SAGE_LOD_2;
    return SAGE_LOD_HLOD_IMPOSTER;
}

/* =========================================================================
 * Multi-Kilometer Deterministic Heightfield Terrain & Splat Weights
 * =========================================================================*/
float sage_terrain_sample_height(float wx, float wz, uint32_t seed) {
    float phase = (float)(seed & 1023u) * 0.017f;
    /* Keep a smooth gently rolling coastal highway valley along X near 0,
     * with dramatic mountain ridges flanking +/-X and rolling hills along Z! */
    float valley = st_clampf((fabsf(wx) - 18.0f) / 65.0f, 0.0f, 1.0f);
    valley = valley * valley * (3.0f - 2.0f * valley);

    float h_road = 2.2f * sinf(wz * 0.0065f + phase) + 0.9f * cosf(wz * 0.015f);
    float h_hills = 16.0f * sinf(wx * 0.0082f + phase) * cosf(wz * 0.0074f - phase) +
                    7.5f * sinf((wx + wz) * 0.017f + phase * 1.7f) +
                    2.4f * cosf(wx * 0.041f - wz * 0.036f);
    return h_road + valley * (10.0f + h_hills);
}

void sage_terrain_build_tile(int32_t cell_x,
                             int32_t cell_z,
                             float cell_size_m,
                             uint32_t world_seed,
                             SageTerrainTile* out_tile) {
    if (!out_tile) return;
    memset(out_tile, 0, sizeof(*out_tile));
    out_tile->cell_x = cell_x;
    out_tile->cell_z = cell_z;
    out_tile->grid_size = SAGE_STREAM_TERRAIN_GRID;
    out_tile->cell_size_m = cell_size_m;
    out_tile->origin_x = (float)cell_x * cell_size_m;
    out_tile->origin_z = (float)cell_z * cell_size_m;
    out_tile->min_height_m = 1e30f;
    out_tile->max_height_m = -1e30f;

    float step = cell_size_m / (float)(SAGE_STREAM_TERRAIN_GRID - 1u);
    for (uint32_t z = 0u; z < SAGE_STREAM_TERRAIN_GRID; ++z) {
        float wz = out_tile->origin_z + (float)z * step;
        for (uint32_t x = 0u; x < SAGE_STREAM_TERRAIN_GRID; ++x) {
            float wx = out_tile->origin_x + (float)x * step;
            float h = sage_terrain_sample_height(wx, wz, world_seed);
            uint32_t idx = z * SAGE_STREAM_TERRAIN_GRID + x;
            out_tile->heights[idx] = h;
            if (h < out_tile->min_height_m) out_tile->min_height_m = h;
            if (h > out_tile->max_height_m) out_tile->max_height_m = h;

            /* Compute 4-channel RGBA splat weights: R=grass, G=rock, B=sand/road, A=snow */
            float hx = sage_terrain_sample_height(wx + 2.0f, wz, world_seed) - h;
            float hz = sage_terrain_sample_height(wx, wz + 2.0f, world_seed) - h;
            float slope = sqrtf(hx * hx + hz * hz) * 0.5f;
            float w_snow = st_clampf((h - 14.0f) / 8.0f, 0.0f, 1.0f);
            float w_rock = st_clampf((slope - 0.22f) / 0.35f, 0.0f, 1.0f) * (1.0f - w_snow * 0.5f);
            float w_sand = st_clampf(1.0f - fabsf(wx) / 16.0f, 0.0f, 1.0f) * (1.0f - w_rock);
            float w_grass = st_maxf(0.0f, 1.0f - w_snow - w_rock - w_sand);
            float sum = w_grass + w_rock + w_sand + w_snow + 1e-5f;
            out_tile->splat_rgba[idx * 4u + 0u] = (uint8_t)(st_clampf(w_grass / sum, 0.0f, 1.0f) * 255.0f);
            out_tile->splat_rgba[idx * 4u + 1u] = (uint8_t)(st_clampf(w_rock / sum, 0.0f, 1.0f) * 255.0f);
            out_tile->splat_rgba[idx * 4u + 2u] = (uint8_t)(st_clampf(w_sand / sum, 0.0f, 1.0f) * 255.0f);
            out_tile->splat_rgba[idx * 4u + 3u] = (uint8_t)(st_clampf(w_snow / sum, 0.0f, 1.0f) * 255.0f);
        }
    }
}

SageResult sage_terrain_build_mesh_data(const SageTerrainTile* tile,
                                        const SageAllocator* allocator,
                                        SageMeshVertex** out_vertices,
                                        uint32_t* out_vertex_count,
                                        uint32_t** out_indices,
                                        uint32_t* out_index_count) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    if (!tile || !out_vertices || !out_vertex_count || !out_indices || !out_index_count) {
        return SAGE_ERR_ARGUMENT;
    }
    uint32_t g = tile->grid_size;
    uint32_t vcount = g * g;
    uint32_t icount = (g - 1u) * (g - 1u) * 6u;
    SageMeshVertex* verts = (SageMeshVertex*)sage_alloc(&alloc, (size_t)vcount * sizeof(SageMeshVertex));
    uint32_t* inds = (uint32_t*)sage_alloc(&alloc, (size_t)icount * sizeof(uint32_t));
    if (!verts || !inds) {
        sage_free(&alloc, verts);
        sage_free(&alloc, inds);
        return SAGE_ERR_NOMEM;
    }

    float step = tile->cell_size_m / (float)(g - 1u);
    float half = tile->cell_size_m * 0.5f;
    for (uint32_t z = 0u; z < g; ++z) {
        for (uint32_t x = 0u; x < g; ++x) {
            uint32_t idx = z * g + x;
            float lx = (float)x * step - half;
            float lz = (float)z * step - half;
            float h = tile->heights[idx];
            float hl = tile->heights[z * g + (x > 0u ? x - 1u : x)];
            float hr = tile->heights[z * g + (x + 1u < g ? x + 1u : x)];
            float hd = tile->heights[(z > 0u ? z - 1u : z) * g + x];
            float hu = tile->heights[(z + 1u < g ? z + 1u : z) * g + x];
            float nx = hl - hr;
            float ny = 2.0f * step;
            float nz = hd - hu;
            float nl = sqrtf(nx * nx + ny * ny + nz * nz);
            if (nl > 1e-6f) { nx /= nl; ny /= nl; nz /= nl; }
            verts[idx].position[0] = lx;
            verts[idx].position[1] = h;
            verts[idx].position[2] = lz;
            verts[idx].normal[0] = nx;
            verts[idx].normal[1] = ny;
            verts[idx].normal[2] = nz;
            verts[idx].uv[0] = (float)x / (float)(g - 1u);
            verts[idx].uv[1] = (float)z / (float)(g - 1u);
        }
    }

    uint32_t k = 0u;
    for (uint32_t z = 0u; z + 1u < g; ++z) {
        for (uint32_t x = 0u; x + 1u < g; ++x) {
            uint32_t a = z * g + x;
            uint32_t b = a + 1u;
            uint32_t c = (z + 1u) * g + x;
            uint32_t d = c + 1u;
            inds[k++] = a; inds[k++] = c; inds[k++] = b;
            inds[k++] = b; inds[k++] = c; inds[k++] = d;
        }
    }

    *out_vertices = verts;
    *out_vertex_count = vcount;
    *out_indices = inds;
    *out_index_count = icount;
    return SAGE_OK;
}

/* M29 adapter: bilinear M9 vertex bathymetry -> finite-volume cell centers. */
SageResult sage_terrain_seed_water(const SageTerrainTile *t, SageSweWorld *w, double surface) {
    SageSweConfig c;
    SageAllocator a=sage_allocator_default();
    double *bed,*depth,extent_x,extent_z,ox,oz;
    size_t i,n;
    uint32_t x,z;
    SageResult r;
    if(!t || !w || !isfinite(surface) || t->grid_size<2 || t->grid_size>SAGE_STREAM_TERRAIN_GRID ||
        !isfinite(t->cell_size_m) || t->cell_size_m<=0 || !isfinite(t->origin_x) || !isfinite(t->origin_z)) return SAGE_ERR_ARGUMENT;
    sage_swe_get_config(w,&c);
    extent_x=c.dims[0]*c.cell_size_m; extent_z=c.dims[1]*c.cell_size_m;
    ox=c.origin_xz[0]+t->cell_x*extent_x; oz=c.origin_xz[1]+t->cell_z*extent_z;
    if(fabs(extent_x-t->cell_size_m)>1e-5 || fabs(extent_z-t->cell_size_m)>1e-5 ||
        fabs(ox-t->origin_x)>1e-4 || fabs(oz-t->origin_z)>1e-4) return SAGE_ERR_ARGUMENT;
    for(i=0;i<(size_t)t->grid_size*t->grid_size;++i) if(!isfinite(t->heights[i])) return SAGE_ERR_ARGUMENT;
    n=(size_t)c.dims[0]*c.dims[1]; bed=(double *)sage_alloc(&a,n*2*sizeof(double));
    if(!bed) return SAGE_ERR_NOMEM;
    depth=bed+n;
    for(z=0;z<c.dims[1];++z) for(x=0;x<c.dims[0];++x) {
        double gx=((double)x+0.5)*(t->grid_size-1)/c.dims[0],gz=((double)z+0.5)*(t->grid_size-1)/c.dims[1];
        uint32_t ix=(uint32_t)gx,iz=(uint32_t)gz;
        double fx=gx-ix,fz=gz-iz;
        size_t v=ix+(size_t)t->grid_size*iz;
        double b=(1-fz)*((1-fx)*t->heights[v]+fx*t->heights[v+1])+
            fz*((1-fx)*t->heights[v+t->grid_size]+fx*t->heights[v+t->grid_size+1]);
        i=x+(size_t)c.dims[0]*z; bed[i]=b; depth[i]=fmax(0,surface-b);
    }
    r=sage_swe_tile_add(w,t->cell_x,t->cell_z,bed,depth,NULL);
    sage_free(&a,bed); return r;
}
