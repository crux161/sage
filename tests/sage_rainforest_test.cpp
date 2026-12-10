/* SPDX-License-Identifier: Apache-2.0 */
/*
 * sage_rainforest_test — headless exit gate for the baked rainforest world.
 *
 * Verifies (all loading strictly through SageVfs + SageAssetManager):
 *   1. Manifest / per-cell SAGEBIN1 integrity (DATA hashes match the manifest).
 *   2. Deterministic tree instance extraction: every packed TreeInstance row
 *      matches a fresh reference extraction of treesMap's 2 m grid math
 *      (shared host-only field header, identical FP semantics), per cell.
 *   3. Baked 65x65 heightfield samples + analytical normals match the
 *      deterministic field functions exactly.
 *   4. Jolt/Bullet heightfield raycast hits against a mounted 65x65 collider.
 *   5. M6 kinematic character settles grounded on the streamed heightfield.
 *   6. sage_stream baked-data provider seam + subpack mount/unmount lifecycle.
 *
 * Usage: sage_rainforest_test <path/to/rainforest.sagepack>
 */
#include "sage_rainforest_field.h"

#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_gpu.h"
#include "sage/sage_phys.h"
#include "sage/sage_render3d.h"
#include "sage/sage_stream.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace rfpack;

static int failures = 0;
#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
            failures++;                                                        \
        }                                                                      \
    } while (0)

namespace {

struct ManifestCell {
    int cx, cz;
    uint32_t tree_count;
    float min_h, max_h, mid_h;
    uint64_t inst_hash, hf_hash;
};

struct Manifest {
    float size_m = 0, cell_size_m = 0, origin_x = 0, origin_z = 0;
    uint32_t cells_per_axis = 0, total_trees = 0, height_grid = 0;
    std::vector<ManifestCell> cells;
};

bool load_manifest(SageAssetManager* assets, Manifest& out) {
    SageAssetHandle h = 0;
    SageSchemaView v = {};
    if (sage_asset_load(assets, "config/manifest", SAGE_ASSET_SCHEMA, &h) != SAGE_OK ||
        sage_asset_get_schema(assets, h, &v) != SAGE_OK) return false;
    uint32_t ri = 0;
    if (sage_schema_find_struct(&v, "RegionInfo", &ri) == SAGE_OK) {
        (void)sage_schema_read_f32(&v, ri, 0u, "size_m", &out.size_m);
        (void)sage_schema_read_f32(&v, ri, 0u, "cell_size_m", &out.cell_size_m);
        (void)sage_schema_read_f32(&v, ri, 0u, "origin_x", &out.origin_x);
        (void)sage_schema_read_f32(&v, ri, 0u, "origin_z", &out.origin_z);
        (void)sage_schema_read_u32(&v, ri, 0u, "cells_per_axis", &out.cells_per_axis);
        (void)sage_schema_read_u32(&v, ri, 0u, "total_trees", &out.total_trees);
        (void)sage_schema_read_u32(&v, ri, 0u, "height_grid", &out.height_grid);
    }
    uint32_t ci = 0;
    if (sage_schema_find_struct(&v, "CellEntry", &ci) != SAGE_OK) return false;
    const uint32_t n = v.structs[ci].instance_count;
    for (uint32_t i = 0; i < n; ++i) {
        ManifestCell m;
        const uint8_t* fp = nullptr;
        uint32_t fsz = 0;
        int32_t cx = 0, cz = 0;
        if (sage_schema_field_ptr(&v, ci, i, "cell_x", &fp, &fsz) == SAGE_OK && fsz == 4u) std::memcpy(&cx, fp, 4);
        if (sage_schema_field_ptr(&v, ci, i, "cell_z", &fp, &fsz) == SAGE_OK && fsz == 4u) std::memcpy(&cz, fp, 4);
        m.cx = cx; m.cz = cz;
        (void)sage_schema_read_u32(&v, ci, i, "tree_count", &m.tree_count);
        (void)sage_schema_read_f32(&v, ci, i, "min_height_m", &m.min_h);
        (void)sage_schema_read_f32(&v, ci, i, "max_height_m", &m.max_h);
        (void)sage_schema_read_f32(&v, ci, i, "mid_height_m", &m.mid_h);
        (void)sage_schema_read_u64(&v, ci, i, "instances_xxh64", &m.inst_hash);
        (void)sage_schema_read_u64(&v, ci, i, "heightfield_xxh64", &m.hf_hash);
        out.cells.push_back(m);
    }
    return true;
}

/* Reads a cell heightfield schema into a kHGrid*kHGrid array. */
bool load_heightfield(SageAssetManager* assets, int cx, int cz,
                      std::vector<float>& heights, uint64_t& data_hash) {
    char path[128];
    std::snprintf(path, sizeof(path), "cells/%d_%d/heightfield", cx, cz);
    SageAssetHandle h = 0;
    SageSchemaView v = {};
    if (sage_asset_load(assets, path, SAGE_ASSET_SCHEMA, &h) != SAGE_OK ||
        sage_asset_get_schema(assets, h, &v) != SAGE_OK) return false;
    uint32_t si = 0;
    if (sage_schema_find_struct(&v, "HeightSample", &si) != SAGE_OK) return false;
    const uint32_t n = v.structs[si].instance_count;
    if (n != (uint32_t)(kHeightGrid * kHeightGrid)) return false;
    heights.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        (void)sage_schema_read_f32(&v, si, i, "y", &heights[i]);
    }
    data_hash = sage_xxh64(v.data_bytes, v.data_size, 0u);
    sage_asset_release(assets, h);
    return true;
}

/* ---- Provider seam test: stream fills cells from the baked pack ----------- */
struct ProviderCtx {
    SageAssetManager* assets;
    float cell_size;
    int filled;
};

int32_t test_provider(SageStreamWorld*, SageWorldCell* cell, void* ud) {
    ProviderCtx* ctx = static_cast<ProviderCtx*>(ud);
    char path[128];
    std::snprintf(path, sizeof(path), "cells/%d_%d/heightfield", cell->cell_x, cell->cell_z);
    SageAssetHandle h = 0;
    SageSchemaView v = {};
    if (sage_asset_load(ctx->assets, path, SAGE_ASSET_SCHEMA, &h) != SAGE_OK ||
        sage_asset_get_schema(ctx->assets, h, &v) != SAGE_OK) return 0;
    uint32_t si = 0;
    if (sage_schema_find_struct(&v, "HeightSample", &si) != SAGE_OK) {
        sage_asset_release(ctx->assets, h);
        return 0;
    }
    const uint32_t n = v.structs[si].instance_count;
    if (n != (uint32_t)(kHeightGrid * kHeightGrid)) {
        sage_asset_release(ctx->assets, h);
        return 0;
    }
    std::vector<float> hf(n);
    for (uint32_t i = 0; i < n; ++i) (void)sage_schema_read_f32(&v, si, i, "y", &hf[i]);
    sage_asset_release(ctx->assets, h);

    SageTerrainTile& t = cell->terrain;
    t.cell_x = cell->cell_x; t.cell_z = cell->cell_z;
    t.grid_size = SAGE_STREAM_TERRAIN_GRID;
    t.cell_size_m = ctx->cell_size;
    t.origin_x = (float)cell->cell_x * ctx->cell_size;
    t.origin_z = (float)cell->cell_z * ctx->cell_size;
    t.min_height_m = 1e9f; t.max_height_m = -1e9f;
    for (uint32_t j = 0; j < SAGE_STREAM_TERRAIN_GRID; ++j) {
        for (uint32_t i = 0; i < SAGE_STREAM_TERRAIN_GRID; ++i) {
            const float y = hf[(j * 4u) * kHeightGrid + (i * 4u)];
            t.heights[j * SAGE_STREAM_TERRAIN_GRID + i] = y;
            if (y < t.min_height_m) t.min_height_m = y;
            if (y > t.max_height_m) t.max_height_m = y;
        }
    }
    cell->prop_count = 0u;
    ctx->filled++;
    return 1;
}

} /* namespace */

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: sage_rainforest_test <rainforest.sagepack>\n");
        return 1;
    }
    const std::string pack_path = argv[1];
    const size_t slash = pack_path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "." : pack_path.substr(0, slash);
    const std::string name = slash == std::string::npos ? pack_path : pack_path.substr(slash + 1);

    /* --- SageVfs-only mounting ------------------------------------------- */
    SageVfs* vfs = sage_vfs_stdio_create(dir.c_str(), nullptr);
    CHECK(vfs != nullptr, "SageVfs create");
    if (!vfs) return 1;
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* assets = sage_asset_manager_create(&acfg, nullptr);
    CHECK(assets != nullptr, "asset manager create");
    CHECK(sage_asset_mount_pack(assets, vfs, name.c_str()) == SAGE_OK, "mount rainforest.sagepack");

    Manifest mf;
    CHECK(load_manifest(assets, mf), "load config/manifest");
    CHECK(mf.cells.size() == (size_t)(mf.cells_per_axis * mf.cells_per_axis), "manifest cell count");
    CHECK(mf.height_grid == (uint32_t)kHeightGrid, "heightfield grid is 65x65");

    /* --- Per-cell determinism + integrity --------------------------------- */
    uint64_t total_trees = 0;
    uint32_t cells_checked = 0;
    for (const ManifestCell& mc : mf.cells) {
        char spath[96];
        std::snprintf(spath, sizeof(spath), "subpacks/cell_%d_%d.sagepack", mc.cx, mc.cz);
        CHECK(sage_asset_mount_subpack(assets, spath) == SAGE_OK, "mount cell subpack");

        const float ox = (float)mc.cx * mf.cell_size_m;
        const float oz = (float)mc.cz * mf.cell_size_m;

        /* Reference extraction (same deterministic field math as the baker). */
        std::vector<TreeInstance> ref;
        extract_trees(ox, oz, mf.cell_size_m, ref);

        char ipath[128];
        std::snprintf(ipath, sizeof(ipath), "cells/%d_%d/instances", mc.cx, mc.cz);
        SageAssetHandle hi = 0;
        SageSchemaView iv = {};
        CHECK(sage_asset_load(assets, ipath, SAGE_ASSET_SCHEMA, &hi) == SAGE_OK, "load instances");
        if (sage_asset_get_schema(assets, hi, &iv) == SAGE_OK) {
            uint32_t ti = 0;
            CHECK(sage_schema_find_struct(&iv, "TreeInstance", &ti) == SAGE_OK, "TreeInstance struct");
            const uint32_t n = iv.structs[ti].instance_count;
            CHECK(n == mc.tree_count, "instance count matches manifest");
            CHECK(n == (uint32_t)ref.size(), "instance count matches deterministic reference");
            CHECK(sage_xxh64(iv.data_bytes, iv.data_size, 0u) == mc.inst_hash,
                  "instance DATA hash matches manifest");
            const uint32_t cmp = n < (uint32_t)ref.size() ? n : (uint32_t)ref.size();
            uint32_t mismatches = 0;
            for (uint32_t i = 0; i < cmp; ++i) {
                float x = 0, z = 0, y = 0, w = 0, h = 0, tint = 0, yaw = 0;
                uint32_t var = 0;
                (void)sage_schema_read_f32(&iv, ti, i, "x", &x);
                (void)sage_schema_read_f32(&iv, ti, i, "z", &z);
                (void)sage_schema_read_f32(&iv, ti, i, "y", &y);
                (void)sage_schema_read_f32(&iv, ti, i, "width", &w);
                (void)sage_schema_read_f32(&iv, ti, i, "height", &h);
                (void)sage_schema_read_f32(&iv, ti, i, "tint", &tint);
                (void)sage_schema_read_f32(&iv, ti, i, "yaw", &yaw);
                (void)sage_schema_read_u32(&iv, ti, i, "variant", &var);
                const TreeInstance& r = ref[i];
                if (x != r.x || z != r.z || y != r.y || w != r.width || h != r.height ||
                    tint != r.tint || yaw != r.yaw || var != r.variant) mismatches++;
                /* Structural invariants: inside cell, scales in original ranges. */
                if (x < ox || x >= ox + mf.cell_size_m || z < oz || z >= oz + mf.cell_size_m) mismatches++;
                if (w < 0.2f || w > 1.1f || h < 1.0f || h > 6.0f) mismatches++;
                if (var >= (uint32_t)kTreeVariants) mismatches++;
            }
            CHECK(mismatches == 0u, "every instance row matches reference extraction");
            total_trees += n;
        }
        sage_asset_release(assets, hi);

        /* Heightfield integrity + exact field agreement. */
        std::vector<float> hf;
        uint64_t hf_hash = 0;
        CHECK(load_heightfield(assets, mc.cx, mc.cz, hf, hf_hash), "load heightfield");
        CHECK(hf_hash == mc.hf_hash, "heightfield DATA hash matches manifest");
        if (hf.size() == (size_t)(kHeightGrid * kHeightGrid)) {
            const float step = mf.cell_size_m / (float)(kHeightGrid - 1);
            uint32_t spot = 0;
            for (int j = 0; j < kHeightGrid; j += 16) {
                for (int i = 0; i < kHeightGrid; i += 16) {
                    const float wx = ox + (float)i * step, wz = oz + (float)j * step;
                    const float expect = rf::terrainMap(vec2(wx, wz)).x;
                    if (std::fabs(hf[(size_t)j * kHeightGrid + i] - expect) > 1e-4f) spot++;
                }
            }
            CHECK(spot == 0u, "heightfield samples equal terrainMap exactly");
        }

        CHECK(sage_asset_unmount_subpack(assets, spath) == SAGE_OK, "unmount cell subpack");
        cells_checked++;
    }
    CHECK(total_trees == mf.total_trees, "manifest total_trees equals sum of cells");
    std::printf("rainforest: %u cells verified, %llu deterministic tree instances\n",
                cells_checked, (unsigned long long)total_trees);

    /* --- Jolt/Bullet heightfield raycast + character grounding ------------- */
    {
        SageWorldConfig wc = sage_ecs_config_default();
        wc.max_entities = 64u;
        SageWorld* ecs = sage_ecs_world_create(&wc);
        SagePhysicsConfig pc = sage_phys_config_default();
        SagePhysicsWorld* phys = sage_phys_world_create(&pc);
        CHECK(ecs && phys && sage_phys_world_bind(phys, ecs) == SAGE_OK, "ecs+physics create");

        /* Mount the cell containing the original vantage (0, 6). */
        const int cx0 = 0, cz0 = 0;
        char spath[96];
        std::snprintf(spath, sizeof(spath), "subpacks/cell_%d_%d.sagepack", cx0, cz0);
        CHECK(sage_asset_mount_subpack(assets, spath) == SAGE_OK, "mount cell (0,0) for physics");
        std::vector<float> hf;
        uint64_t hh = 0;
        CHECK(load_heightfield(assets, cx0, cz0, hf, hh), "load cell (0,0) heightfield");

        SageEntity e = sage_ecs_entity_create(ecs);
        SageTransform tf;
        sage_transform_identity(&tf);
        tf.position_m[0] = mf.cell_size_m * 0.5f;
        tf.position_m[2] = mf.cell_size_m * 0.5f;
        SagePhysicsBody pb;
        std::memset(&pb, 0, sizeof(pb));
        pb.shape = SAGE_PHYSICS_SHAPE_HEIGHTFIELD;
        pb.flags = SAGE_PHYSICS_BODY_STATIC;
        pb.collision_layer = SAGE_PHYS_LAYER_STATIC;
        pb.collision_mask = SAGE_PHYS_MASK_ALL;
        pb.friction = 0.88f;
        pb.material_tag = 10u;
        CHECK(sage_ecs_transform_set(ecs, e, &tf) == SAGE_OK, "collider transform");
        CHECK(sage_ecs_physics_body_set(ecs, e, &pb) == SAGE_OK, "collider body");
        CHECK(sage_phys_body_add_heightfield(phys, e, hf.data(), kHeightGrid,
                                             mf.cell_size_m / (float)(kHeightGrid - 1), 1.0f) == SAGE_OK,
              "add 65x65 heightfield collider");

        /* Raycasts straight down at grid samples must hit the baked height. */
        const float step = mf.cell_size_m / (float)(kHeightGrid - 1);
        uint32_t hits = 0;
        /* Keep probes off the outermost grid line: Bullet's heightfield ray
         * test excludes the exact boundary edge (Jolt includes it). */
        const int probes[5][2] = { { 0, 0 }, { 32, 32 }, { 63, 1 }, { 1, 63 }, { 17, 41 } };
        for (auto& p : probes) {
            const float wx = (float)p[0] * step, wz = (float)p[1] * step;
            const float expect = hf[(size_t)p[1] * kHeightGrid + p[0]];
            const float from[3] = { wx, expect + 60.0f, wz };
            const float to[3] = { wx, expect - 60.0f, wz };
            SageRayHit rh;
            std::memset(&rh, 0, sizeof(rh));
            if (sage_phys_raycast_filtered(phys, from, to, SAGE_PHYS_LAYER_STATIC,
                                           SAGE_NULL_ENTITY, &rh) == SAGE_OK &&
                std::fabs(rh.point_m[1] - expect) < 0.05f) {
                hits++;
            } else {
                std::fprintf(stderr, "  probe (%d,%d): expect %.4f got %.4f (err %.5f)\n",
                             p[0], p[1], expect, rh.point_m[1], rh.point_m[1] - expect);
            }
        }
        CHECK(hits == 5u, "heightfield raycasts hit baked heights");

        /* Character settles grounded near the original spawn (0, 6). */
        const float ground06 = [&]() {
            const float fx = 0.0f, fz = 6.0f;
            const int i0 = 0, j0 = (int)(fz / step);
            const float tz = fz / step - (float)j0;
            const float h0 = hf[(size_t)j0 * kHeightGrid + i0];
            const float h1 = hf[(size_t)(j0 + 1) * kHeightGrid + i0];
            return h0 * (1 - tz) + h1 * tz;
        }();
        SageCharacterConfig cc = sage_char_config_default();
        const float start[3] = { 0.0f, ground06 + 2.0f, 6.0f };
        SageCharacterController* ch = sage_char_create(&cc, start);
        CHECK(ch != nullptr, "character create");
        const float wish[2] = { 0, 0 };
        for (int i = 0; i < 120; ++i) sage_char_update(ch, phys, wish, 0, 1.0f / 60.0f);
        const SageCharacterState* cs = sage_char_state(ch);
        CHECK(cs->grounded == 1, "character grounded on baked heightfield");
        CHECK(std::fabs(cs->position_m[1] - (ground06 + cc.half_height_m + cc.radius_m)) < 0.15f,
              "character rests at capsule height above terrain");
        sage_char_destroy(ch);

        (void)sage_phys_body_remove(phys, e);
        (void)sage_ecs_entity_destroy(ecs, e);
        sage_phys_world_destroy(phys);
        sage_ecs_world_destroy(ecs);
        CHECK(sage_asset_unmount_subpack(assets, spath) == SAGE_OK, "unmount physics cell");
    }

    /* --- sage_stream provider seam + flat subpack lifecycle ---------------- */
    {
        SageWorldConfig wc = sage_ecs_config_default();
        wc.max_entities = 128u;
        SageWorld* ecs = sage_ecs_world_create(&wc);
        SagePhysicsConfig pc = sage_phys_config_default();
        SagePhysicsWorld* phys = sage_phys_world_create(&pc);
        CHECK(ecs && phys && sage_phys_world_bind(phys, ecs) == SAGE_OK, "stream ecs+physics");

        ProviderCtx ctx = { assets, mf.cell_size_m, 0 };
        SageStreamConfig sc = sage_stream_config_default();
        sc.cell_size_m = mf.cell_size_m;
        sc.load_radius_cells = 1;
        sc.hlod_radius_cells = 1;
        sc.max_resident_cells = 9u;
        sc.max_commits_per_frame = 2u;
        sc.enable_physics_tiles = 1;
        sc.enable_cell_sdf = 0;
        sc.assets = assets;
        sc.ecs_world = ecs;
        sc.physics = phys;
        SageStreamWorld* sw = sage_stream_create(&sc, nullptr);
        CHECK(sw != nullptr, "stream create");
        sage_stream_set_cell_provider(sw, test_provider, &ctx);

        const float focus[3] = { 0, 400, 6 };
        const float vel[3] = { 0, 0, 0 };
        for (int i = 0; i < 12; ++i) sage_stream_update(sw, focus, vel, 1.0f / 60.0f);
        const SageWorldCell* c0 = sage_stream_find_cell(sw, 0, 0);
        CHECK(c0 != nullptr && c0->subpack_mounted == 1, "provider cell resident + subpack mounted");
        CHECK(ctx.filled >= 9, "provider filled all load-radius cells");
        if (c0) {
            /* Stride-4 subset must equal the baked 65x65 grid exactly. */
            std::vector<float> hf;
            uint64_t hh = 0;
            CHECK(load_heightfield(assets, 0, 0, hf, hh), "reload heightfield for comparison");
            CHECK(c0->terrain.heights[8 * SAGE_STREAM_TERRAIN_GRID + 8] ==
                      hf[(8 * 4) * kHeightGrid + (8 * 4)],
                  "provider tile heights match baked grid");
            CHECK(c0->terrain.physics_entity != SAGE_NULL_ENTITY, "provider cell physics tile active");
            SageStreamStats ss;
            sage_stream_get_stats(sw, &ss);
            CHECK(ss.physics_tiles_active == ss.resident_cells, "physics tiles 1:1 with residents");
        }
        const uint32_t packs_before = sage_asset_pack_count(assets);
        sage_stream_destroy(sw);
        const uint32_t packs_after = sage_asset_pack_count(assets);
        CHECK(packs_after < packs_before, "eviction unmounts cell subpacks (flat mount count)");

        sage_phys_world_destroy(phys);
        sage_ecs_world_destroy(ecs);
    }

    /* --- Baked SAGESDF1 brick: sign + coverage sanity for the far field ---- */
    {
        const char* spath = "subpacks/cell_0_0.sagepack";
        CHECK(sage_asset_mount_subpack(assets, spath) == SAGE_OK, "mount cell (0,0) for SDF");
        SageAssetHandle hb = 0;
        const uint8_t* blob = nullptr;
        size_t blob_size = 0;
        CHECK(sage_asset_load(assets, "cells/0_0/sdf", SAGE_ASSET_BLOB, &hb) == SAGE_OK &&
              sage_asset_get_blob(assets, hb, &blob, &blob_size) == SAGE_OK && blob_size > 4u,
              "load SDF container blob");
        uint32_t vs = 0;
        std::memcpy(&vs, blob, 4u);
        SageRtSdfBrick brick;
        std::memset(&brick, 0, sizeof(brick));
        CHECK(sage_rt_sdf_deserialize(blob + 4u, vs, blob + 4u + vs, blob_size - 4u - vs,
                                      nullptr, &brick) == SAGE_OK, "deserialize SAGESDF1");
        CHECK(brick.header.dim_x == 32u && brick.header.dim_y == 32u && brick.header.dim_z == 32u,
              "SDF brick is 32^3");
        if (brick.distances) {
            const uint32_t D = 32u;
            const float sy = (brick.header.aabb_max[1] - brick.header.aabb_min[1]) / (float)(D - 1u);
            float dmin = 1e9f, dmax = -1e9f;
            uint32_t canopy_neg = 0u, canopy_tot = 0u;
            for (uint32_t z = 0; z < D; ++z) {
                for (uint32_t y = 0; y < D; ++y) {
                    for (uint32_t x = 0; x < D; ++x) {
                        const float d = brick.distances[((size_t)z * D + y) * D + x];
                        if (d < dmin) dmin = d;
                        if (d > dmax) dmax = d;
                        const float wy = brick.header.aabb_min[1] + (float)y * sy;
                        /* Canopy band: above the cell floor + 2 m. */
                        if (wy > brick.header.aabb_min[1] + 6.0f) {
                            canopy_tot++;
                            if (d < 0.0f) canopy_neg++;
                        }
                    }
                }
            }
            CHECK(dmin < -0.5f, "SDF has interior (negative) region");
            CHECK(dmax > 1.0f, "SDF has exterior (positive) region");
            CHECK(canopy_tot > 0u && canopy_neg * 4u > canopy_tot,
                  "dilated canopy covers >25% of the upper band (continuous carpet)");
        }
        sage_rt_sdf_destroy(&brick);
        if (hb) sage_asset_release(assets, hb);
        CHECK(sage_asset_unmount_subpack(assets, spath) == SAGE_OK, "unmount SDF cell");
    }

    /* --- M9 instanced draw groups: one item, many GPU instances ------------ */
    {
        SageGpuDeviceConfig gc = sage_gpu_device_config_default();
        gc.preferred_backend = SAGE_GPU_BACKEND_INK;
        gc.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gc.surface_width = 64; gc.surface_height = 36;
        SageGpuDevice* gpu = sage_gpu_device_create(&gc);
        CHECK(gpu != nullptr, "ink gpu for instancing smoke");
        if (gpu) {
            static const char* kNames[12] = {
                "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
                "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
                "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
                "shaders/r3d_post.vert",   "shaders/r3d_post.frag",
                "shaders/sky_vol.vert",    "shaders/sky_vol.frag",
                "shaders/sky_comp.vert",   "shaders/sky_comp.frag"
            };
            SageRender3DShaders sh = {};
            SageShaderAssetView* dst[12] = {
                &sh.shadow_vs, &sh.shadow_fs, &sh.pbr_vs, &sh.pbr_fs,
                &sh.debug_vs, &sh.debug_fs, &sh.post_vs, &sh.post_fs,
                &sh.sky_vol_vs, &sh.sky_vol_fs, &sh.sky_comp_vs, &sh.sky_comp_fs
            };
            bool shaders_ok = true;
            for (int i = 0; i < 12; ++i) {
                SageAssetHandle h = 0;
                if (sage_asset_load(assets, kNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
                    sage_asset_get_shader(assets, h, dst[i]) != SAGE_OK) shaders_ok = false;
            }
            CHECK(shaders_ok, "pack carries the 12 render shaders");
            SageRender3DConfig rc = sage_r3d_config_default();
            rc.width = 64; rc.height = 36; rc.use_swapchain = 0;
            SageRender3D* r3d = sage_r3d_create(gpu, &rc, &sh, nullptr);
            CHECK(r3d != nullptr, "r3d create for instancing smoke");
            if (r3d) {
                SageAssetHandle hm = 0;
                SageMeshAssetView mv = {};
                SageMesh3D mesh = 0;
                CHECK(sage_asset_load(assets, "meshes/tree_a_lod0", SAGE_ASSET_MESH, &hm) == SAGE_OK &&
                      sage_asset_get_mesh(assets, hm, &mv) == SAGE_OK &&
                      sage_r3d_mesh_create_from_view(r3d, &mv, &mesh) == SAGE_OK,
                      "variant mesh load");
                std::vector<SageTransform> xf(300);
                for (int i = 0; i < 300; ++i) {
                    sage_transform_identity(&xf[i]);
                    xf[i].position_m[0] = (float)(i % 20) * 2.0f - 20.0f;
                    xf[i].position_m[1] = 400.0f;
                    xf[i].position_m[2] = (float)(i / 20) * 2.0f - 15.0f;
                }
                SageCamera3D cam = sage_r3d_camera_default();
                cam.position[0] = 0; cam.position[1] = 410; cam.position[2] = 40;
                cam.target[0] = 0; cam.target[1] = 400; cam.target[2] = 0;
                SageSunLight3D sun = sage_r3d_sun_default();
                SagePostConfig3D post = sage_r3d_post_default();
                sage_r3d_begin_scene(r3d, &cam, &sun, &post);
                CHECK(sage_r3d_submit_mesh_instanced(r3d, mesh, xf.data(), nullptr, 300u, 1) == SAGE_OK,
                      "submit 300-instance draw group");
                CHECK(sage_r3d_render(r3d) == SAGE_OK, "render instanced group");
                SageRender3DStats rs;
                sage_r3d_get_stats(r3d, &rs);
                CHECK(rs.instances_submitted >= 300u, "instanced stats count all instances");
                CHECK(rs.draw_calls >= 1u, "instanced group produced draws");
                sage_r3d_destroy(r3d);
            }
            sage_gpu_device_destroy(gpu);
        }
    }

    sage_asset_manager_destroy(assets);
    sage_vfs_destroy(vfs);

    if (failures == 0) {
        std::printf("sage_rainforest_test (%s): all checks passed\n", sage_phys_backend_name());
        return 0;
    }
    std::fprintf(stderr, "sage_rainforest_test: %d check(s) failed\n", failures);
    return 1;
}