/* SPDX-License-Identifier: Apache-2.0 */
/*
 * sage_rainforest_bake — host-only baker converting the deterministic eshi
 * rainforest shader (vendor/eshi/examples/rainforest.cpp, libsumi CPU math)
 * into a permanent, streamable SAGEPAK2 world: `rainforest.sagepack`.
 *
 * Per 128 m cell (nested subpacks/cell_X_Z.sagepack):
 *   - cells/X_Z/heightfield   SAGEBIN1 65x65 HeightSample (y + analytical normal)
 *   - cells/X_Z/instances     SAGEBIN1 TreeInstance rows (treesMap 2 m grid)
 *   - cells/X_Z/splat         SAGETEX1 slope/elevation/fbmd_7 albedo + rock weight
 *   - cells/X_Z/terrain       SAGEMSH2 65x65 render mesh (exact normals)
 *   - cells/X_Z/canopy_lodN   SAGEMSH2 merged tree canopy (LOD0..LOD2, palette UVs)
 * Root pack:
 *   - meshes/tree_{a,b,c}_lodN  reusable procedural tree variants
 *   - textures/foliage_palette  quantized oMat tints + trunk browns
 *   - config/timecycle          SAGEBIN1 sky preset (fixed kSunDir, 900 m clouds)
 *   - config/manifest           SAGEBIN1 region + per-cell counts/hashes
 *   - scenes/rainforest         SAGEBIN1 spawn + bookmark markers
 *   - audio/rainforest_bank     SAGEAUD1 wind/rain/thunder stems
 *
 * BOUNDARY: rainforest.cpp / libsumi / packing code live ONLY in this host
 * tool. The runtime consumes cooked data through SageVfs exclusively.
 *
 * Usage:
 *   sage_rainforest_bake [--size=1024] [--cell-size=128] [--out=rainforest.sagepack]
 *                        [--audio-dir=<resources/audio>] [--budget]
 */
#include "sage_rainforest_field.h"

#include "sage/sage_pack.h"
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_platform.h"
#include "sage/sage_rt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using namespace rfpack;

#ifndef SAGE_RAINFOREST_AUDIO_DIR
#define SAGE_RAINFOREST_AUDIO_DIR "resources/audio"
#endif
#ifndef SAGE_RAINFOREST_SHADER_DIR
#define SAGE_RAINFOREST_SHADER_DIR "shaders"
#endif

namespace {

struct BakeOptions {
    float size_m = kDefaultSizeM;
    float cell_size_m = kDefaultCellSizeM;
    std::string out = "rainforest.sagepack";
    std::string audio_dir = SAGE_RAINFOREST_AUDIO_DIR;
    std::string shader_dir = SAGE_RAINFOREST_SHADER_DIR;
    bool budget = false;
};

bool parse_args(int argc, char** argv, BakeOptions& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strncmp(a, "--size=", 7) == 0) opt.size_m = (float)std::atof(a + 7);
        else if (std::strncmp(a, "--cell-size=", 12) == 0) opt.cell_size_m = (float)std::atof(a + 12);
        else if (std::strncmp(a, "--out=", 6) == 0) opt.out = a + 6;
        else if (std::strncmp(a, "--audio-dir=", 12) == 0) opt.audio_dir = a + 12;
        else if (std::strncmp(a, "--shader-dir=", 13) == 0) opt.shader_dir = a + 13;
        else if (std::strcmp(a, "--budget") == 0) opt.budget = true;
        else if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            std::printf("Usage: sage_rainforest_bake [--size=1024] [--cell-size=128] "
                        "[--out=rainforest.sagepack] [--audio-dir=DIR] [--budget]\n");
            return false;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", a);
            return false;
        }
    }
    if (opt.cell_size_m < 16.0f || opt.size_m < opt.cell_size_m) {
        std::fprintf(stderr, "invalid size/cell-size\n");
        return false;
    }
    const float cells = opt.size_m / opt.cell_size_m;
    if (std::fabs(cells - std::round(cells)) > 1e-3f) {
        std::fprintf(stderr, "--size must be a multiple of --cell-size\n");
        return false;
    }
    return true;
}

bool write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    FILE* f = std::fopen(p.string().c_str(), "wb");
    if (!f) return false;
    const size_t n = std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    return n == bytes.size();
}

bool write_text(const fs::path& p, const std::string& text) {
    FILE* f = std::fopen(p.string().c_str(), "wb");
    if (!f) return false;
    const size_t n = std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
    return n == text.size();
}

/* ---- Per-cell bake products ---------------------------------------------- */
struct CellBake {
    int cx = 0, cz = 0;
    float origin_x = 0, origin_z = 0;
    float min_h = 0, max_h = 0;
    uint32_t tree_count = 0;
    uint64_t instances_hash = 0;
    uint64_t heightfield_hash = 0;
};

bool bake_heightfield(float ox, float oz, float cell_size,
                      std::vector<uint8_t>& out_blob,
                      std::vector<SageMeshVertex>& out_terrain_verts,
                      std::vector<uint32_t>& out_terrain_inds,
                      float& out_min_h, float& out_max_h,
                      uint64_t& out_rows_hash) {
    const int G = kHeightGrid;
    const float step = cell_size / (float)(G - 1);
    const float ccx = ox + cell_size * 0.5f, ccz = oz + cell_size * 0.5f;

    BinWriter bw;
    const size_t hs = bw.add_struct("HeightSample", {
        { "x", SAGE_SCHEMA_FIELD_F32, 0 }, { "z", SAGE_SCHEMA_FIELD_F32, 0 },
        { "y", SAGE_SCHEMA_FIELD_F32, 0 }, { "nx", SAGE_SCHEMA_FIELD_F32, 0 },
        { "ny", SAGE_SCHEMA_FIELD_F32, 0 }, { "nz", SAGE_SCHEMA_FIELD_F32, 0 },
    });
    out_terrain_verts.resize((size_t)G * G);
    out_min_h = 1e9f; out_max_h = -1e9f;
    for (int j = 0; j < G; ++j) {
        for (int i = 0; i < G; ++i) {
            const float wx = ox + (float)i * step;
            const float wz = oz + (float)j * step;
            const vec2 p(wx, wz);
            const float h = rf::terrainMap(p).x;
            const vec4 hd = rf::terrainMapD(p);
            const vec3 nor(hd.y, hd.z, hd.w);
            if (h < out_min_h) out_min_h = h;
            if (h > out_max_h) out_max_h = h;

            std::vector<uint8_t> row;
            bin_put_f32(row, wx); bin_put_f32(row, wz); bin_put_f32(row, h);
            bin_put_f32(row, nor.x); bin_put_f32(row, nor.y); bin_put_f32(row, nor.z);
            bw.structs[hs].rows.insert(bw.structs[hs].rows.end(), row.begin(), row.end());

            SageMeshVertex& v = out_terrain_verts[(size_t)j * G + i];
            v.position[0] = wx - ccx; v.position[1] = h; v.position[2] = wz - ccz;
            v.normal[0] = nor.x; v.normal[1] = nor.y; v.normal[2] = nor.z;
            v.uv[0] = (float)i / (float)(G - 1); v.uv[1] = (float)j / (float)(G - 1);
        }
    }
    out_terrain_inds.resize((size_t)(G - 1) * (G - 1) * 6u);
    size_t t = 0;
    for (int j = 0; j + 1 < G; ++j) {
        for (int i = 0; i + 1 < G; ++i) {
            const uint32_t a = (uint32_t)(j * G + i), b = a + 1u;
            const uint32_t c = a + (uint32_t)G, d = c + 1u;
            out_terrain_inds[t++] = a; out_terrain_inds[t++] = c; out_terrain_inds[t++] = b;
            out_terrain_inds[t++] = b; out_terrain_inds[t++] = c; out_terrain_inds[t++] = d;
        }
    }
    /* Hash the DATA rows (single-struct blob): the runtime test re-hashes the
     * parsed schema's DATA section, which equals these rows byte-for-byte. */
    out_rows_hash = sage_xxh64(bw.structs[hs].rows.data(), bw.structs[hs].rows.size(), 0u);
    bw.finalize(out_blob);
    return true;
}

bool bake_splat(float ox, float oz, float cell_size, std::vector<uint8_t>& out_rgba) {
    const int R = kSplatRes;
    out_rgba.resize((size_t)R * R * 4u);
    for (int j = 0; j < R; ++j) {
        for (int i = 0; i < R; ++i) {
            const float wx = ox + ((float)i + 0.5f) / (float)R * cell_size;
            const float wz = oz + ((float)j + 0.5f) / (float)R * cell_size;
            float lin[3], rock_w;
            terrain_albedo(wx, wz, lin, &rock_w);
            uint8_t* px = &out_rgba[((size_t)j * R + i) * 4u];
            px[0] = (uint8_t)linear_to_srgb8(lin[0]);
            px[1] = (uint8_t)linear_to_srgb8(lin[1]);
            px[2] = (uint8_t)linear_to_srgb8(lin[2]);
            px[3] = (uint8_t)(rf::clamp(rock_w, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
    return true;
}

/* Coarse per-cell SAGESDF1 brick: min(terrain, treesMap) over the cell's
 * active height band, for the far-field raymarched canopy HLOD + soft sun
 * shadows beyond the CSM cutoff. Packed as a BLOB container:
 * [u32 virt_size][SAGESDF1 virtual][SAGESDF1 physical]. */
bool bake_cell_sdf(float ox, float oz, float cell, float min_h, float max_h,
                   const fs::path& tmp_dir, SagePackContext* cell_ctx,
                   const std::string& pfx, int cx, int cz) {
    const uint32_t D = 32u;
    const float y0 = min_h - 4.0f, y1 = max_h + 10.0f;
    SageRtSdfBrick brick;
    std::memset(&brick, 0, sizeof(brick));
    std::memcpy(brick.header.magic, SAGE_RT_SDF_MAGIC, 8u);
    brick.header.dim_x = D; brick.header.dim_y = D; brick.header.dim_z = D;
    brick.header.aabb_min[0] = ox; brick.header.aabb_min[1] = y0; brick.header.aabb_min[2] = oz;
    brick.header.aabb_max[0] = ox + cell; brick.header.aabb_max[1] = y1; brick.header.aabb_max[2] = oz + cell;
    brick.header.voxel_size_m = cell / (float)(D - 1u);
    brick.header.physical_bytes = D * D * D * 4u;
    brick.distances = (float*)sage_alloc(nullptr, (size_t)D * D * D * sizeof(float));
    if (!brick.distances) return false;
    const float sx = cell / (float)(D - 1u), sy = (y1 - y0) / (float)(D - 1u);
    for (uint32_t z = 0; z < D; ++z) {
        for (uint32_t y = 0; y < D; ++y) {
            for (uint32_t x = 0; x < D; ++x) {
                const vec3 p(ox + (float)x * sx, y0 + (float)y * sy, oz + (float)z * sx);
                float hei = 1.0f, mat = 0.0f, dis = 0.0f;
                const float d_terr = p.y - rf::terrainMap(p.xz()).x;
                /* Dilate canopy by 0.8 m: 4 m voxels would otherwise erode the
                 * 1-2 m crowns into sparse speckle instead of a carpet. */
                const float d_tree = rf::treesMap(p, 0.0f, hei, mat, dis) - 0.8f;
                brick.distances[((size_t)z * D + y) * D + x] = d_terr < d_tree ? d_terr : d_tree;
            }
        }
    }
    uint8_t* virt = nullptr; size_t virt_size = 0;
    uint8_t* phys = nullptr; size_t phys_size = 0;
    const bool ser = sage_rt_sdf_serialize(&brick, nullptr, &virt, &virt_size, &phys, &phys_size) == SAGE_OK;
    sage_free(nullptr, brick.distances);
    if (!ser) return false;
    std::vector<uint8_t> container;
    container.resize(4u + virt_size + phys_size);
    const uint32_t vs = (uint32_t)virt_size;
    std::memcpy(container.data(), &vs, 4u);
    std::memcpy(container.data() + 4u, virt, virt_size);
    std::memcpy(container.data() + 4u + virt_size, phys, phys_size);
    sage_free(nullptr, virt);
    sage_free(nullptr, phys);
    char name[96];
    std::snprintf(name, sizeof(name), "cell_%d_%d.sdf", cx, cz);
    const fs::path sp = tmp_dir / name;
    if (!write_bytes(sp, container)) return false;
    return sage_pack_add_blob(cell_ctx, (pfx + "/sdf").c_str(), sp.string().c_str()) == SAGE_OK;
}

bool bake_cell(const BakeOptions& opt, int cx, int cz, const fs::path& tmp_dir,
               SagePackContext* root, CellBake& out_info) {
    const float cell = opt.cell_size_m;
    const float ox = (float)cx * cell, oz = (float)cz * cell;
    const std::string pfx = cell_prefix(cx, cz);
    out_info.cx = cx; out_info.cz = cz;
    out_info.origin_x = ox; out_info.origin_z = oz;

    /* 1. Deterministic tree extraction (treesMap 2 m grid). */
    std::vector<TreeInstance> trees;
    extract_trees(ox, oz, cell, trees);
    out_info.tree_count = (uint32_t)trees.size();

    /* 2. Heightfield + analytical normals + 65x65 render mesh. */
    std::vector<uint8_t> hf_blob;
    std::vector<SageMeshVertex> terrain_verts;
    std::vector<uint32_t> terrain_inds;
    if (!bake_heightfield(ox, oz, cell, hf_blob, terrain_verts, terrain_inds,
                          out_info.min_h, out_info.max_h, out_info.heightfield_hash)) return false;

    /* 3. Splat/albedo texture. */
    std::vector<uint8_t> splat;
    if (!bake_splat(ox, oz, cell, splat)) return false;

    /* 4. Instance table. */
    BinWriter ibw;
    const size_t ti = ibw.add_struct("TreeInstance", {
        { "x", SAGE_SCHEMA_FIELD_F32, 0 }, { "z", SAGE_SCHEMA_FIELD_F32, 0 },
        { "y", SAGE_SCHEMA_FIELD_F32, 0 }, { "width", SAGE_SCHEMA_FIELD_F32, 0 },
        { "height", SAGE_SCHEMA_FIELD_F32, 0 }, { "tint", SAGE_SCHEMA_FIELD_F32, 0 },
        { "yaw", SAGE_SCHEMA_FIELD_F32, 0 }, { "variant", SAGE_SCHEMA_FIELD_U32, 0 },
    });
    for (const TreeInstance& t : trees) {
        std::vector<uint8_t> row;
        bin_put_f32(row, t.x); bin_put_f32(row, t.z); bin_put_f32(row, t.y);
        bin_put_f32(row, t.width); bin_put_f32(row, t.height); bin_put_f32(row, t.tint);
        bin_put_f32(row, t.yaw); bin_put_u32(row, t.variant);
        ibw.structs[ti].rows.insert(ibw.structs[ti].rows.end(), row.begin(), row.end());
    }
    out_info.instances_hash = sage_xxh64(ibw.structs[ti].rows.data(), ibw.structs[ti].rows.size(), 0u);
    std::vector<uint8_t> inst_blob;
    ibw.finalize(inst_blob);

    /* 5. Near-field trees are GPU-instanced from the instance table at runtime
     * (shared variant meshes); far-field canopy is the SDF brick below, so no
     * merged per-cell canopy meshes are needed. */

    /* 6. Cook the cell sub-pack. */
    SagePackContext* cell_ctx = sage_pack_context_create(nullptr);
    if (!cell_ctx) return false;
    bool ok = true;
    ok = ok && sage_pack_add_schema_raw(cell_ctx, (pfx + "/heightfield").c_str(),
                                        hf_blob.data(), hf_blob.size()) == SAGE_OK;
    ok = ok && sage_pack_add_schema_raw(cell_ctx, (pfx + "/instances").c_str(),
                                        inst_blob.data(), inst_blob.size()) == SAGE_OK;
    ok = ok && sage_pack_add_texture_raw(cell_ctx, (pfx + "/splat").c_str(),
                                         splat.data(), kSplatRes, kSplatRes) == SAGE_OK;
    /* LODs are authored as separate assets: skip the cook's auto LOD1. */
    ok = ok && sage_pack_add_mesh_raw_lod(cell_ctx, (pfx + "/terrain").c_str(),
                                          &terrain_verts[0].position[0], (uint32_t)terrain_verts.size(),
                                          terrain_inds.data(), (uint32_t)terrain_inds.size(), 1u) == SAGE_OK;
    ok = ok && bake_cell_sdf(ox, oz, cell, out_info.min_h, out_info.max_h,
                             tmp_dir, cell_ctx, pfx, cx, cz);
    if (ok) {
        char sp_name[96];
        std::snprintf(sp_name, sizeof(sp_name), "cell_%d_%d.sagepack", cx, cz);
        const fs::path sp_path = tmp_dir / sp_name;
        SagePackBuildStats cs;
        ok = sage_pack_build(cell_ctx, sp_path.string().c_str(), nullptr, &cs) == SAGE_OK;
        if (ok) {
            char entry[128];
            std::snprintf(entry, sizeof(entry), "subpacks/%s", sp_name);
            ok = sage_pack_add_subpack(root, entry, sp_path.string().c_str()) == SAGE_OK;
        }
    }
    sage_pack_context_destroy(cell_ctx);
    return ok;
}

/* ---- Root-level assets ---------------------------------------------------- */
bool add_shaders(SagePackContext* root, const std::string& shader_dir) {
    /* Same 12 M4/M5 shader assets the other SAGE demos load, cooked into the
     * pack so the rainforest world is fully self-contained. */
    static const char* kPlain[][2] = {
        { "shaders/r3d_shadow.vert", "sage_r3d_shadow.vert" },
        { "shaders/r3d_shadow.frag", "sage_r3d_shadow.frag" },
        { "shaders/r3d_debug.vert",  "sage_r3d_debug.vert" },
        { "shaders/r3d_debug.frag",  "sage_r3d_debug.frag" },
        { "shaders/r3d_post.vert",   "sage_r3d_post.vert" },
        { "shaders/sky_vol.vert",    "sage_sky_vol.vert" },
        { "shaders/sky_vol.frag",    "sage_sky_vol.frag" },
        { "shaders/sky_comp.vert",   "sage_sky_comp.vert" },
        { "shaders/sky_comp.frag",   "sage_sky_comp.frag" },
    };
    for (const auto& s : kPlain) {
        const fs::path base = fs::path(shader_dir) / s[1];
        const std::string g450 = base.string();
        const std::string g330 = g450 + ".glsl330";
        const std::string e310 = g450 + ".essl310";
        if (!fs::exists(g450) || !fs::exists(g330) || !fs::exists(e310)) {
            std::fprintf(stderr, "missing shader variants for %s\n", s[0]);
            return false;
        }
        const char* stage = std::strstr(s[0], ".vert") ? "vert" : "frag";
        if (sage_pack_add_shader(root, s[0], stage, g450.c_str(), g330.c_str(), e310.c_str()) != SAGE_OK) {
            return false;
        }
    }
    static const char* kS2l[][3] = {
        { "shaders/r3d_pbr.vert",  "sage_r3d_pbr.vert.s2l", "" },
        { "shaders/r3d_pbr.frag",  "sage_r3d_pbr.frag.s2l", "" },
        { "shaders/r3d_post.frag", "sage_r3d_post.frag.s2l", "" },
        /* Foliage variant: palette tint + vertex AO in uv, wrap/backlit terms,
         * dithered distance crossfade into the far-field SDF pass. */
        { "shaders/r3d_pbr_foliage.frag", "sage_r3d_pbr.frag.s2l", "S2L_FOLIAGE=1" },
        { "shaders/rainforest_fs.vert", "sage_rainforest_fs.vert.s2l", "" },
        { "shaders/rainforest_sdf.frag", "sage_rainforest_sdf.frag.s2l", "" },
        { "shaders/rainforest_sdf_comp.frag", "sage_rainforest_sdf_comp.frag.s2l", "" },
    };
    for (const auto& s : kS2l) {
        const fs::path src = fs::path(shader_dir) / s[1];
        if (!fs::exists(src)) {
            std::fprintf(stderr, "missing S2L shader %s\n", s[0]);
            return false;
        }
        const char* stage = std::strstr(s[0], ".vert") ? "vert" : "frag";
        if (sage_pack_add_s2l_shader(root, s[0], stage, src.string().c_str(), s[2]) != SAGE_OK) {
            return false;
        }
    }
    return true;
}

bool add_tree_variants(SagePackContext* root) {
    static const char kNames[3] = { 'a', 'b', 'c' };
    for (int v = 0; v < kTreeVariants; ++v) {
        for (int lod = 0; lod < 3; ++lod) {
            TreeInstance t = {};
            t.x = 0; t.z = 0; t.y = 0;
            t.width = 1.0f; t.height = 1.0f; t.tint = 0.5f; t.yaw = 0;
            t.variant = (uint32_t)v;
            MeshBuf m;
            const float tnor[3] = { 0.0f, 1.0f, 0.0f };
            append_tree(m, t, lod, 0.0f, 0.0f, tnor);
            char name[64];
            std::snprintf(name, sizeof(name), "meshes/tree_%c_lod%d", kNames[v], lod);
            if (sage_pack_add_mesh_raw(root, name, &m.v[0].position[0], (uint32_t)m.v.size(),
                                       m.i.data(), (uint32_t)m.i.size()) != SAGE_OK) return false;
        }
    }
    return true;
}

/* Coarse whole-region terrain (8 m grid) submitted under the streamed cells
 * so the horizon stays continuous beyond the resident window (replaces flat
 * HLOD box proxies, which cannot match ridge silhouettes). */
bool add_horizon_terrain(SagePackContext* root, float origin, float size_m) {
    const int G = 129;
    const float step = size_m / (float)(G - 1);
    const float ccx = origin + size_m * 0.5f, ccz = origin + size_m * 0.5f;
    std::vector<SageMeshVertex> verts((size_t)G * G);
    std::vector<uint32_t> inds((size_t)(G - 1) * (G - 1) * 6u);
    for (int j = 0; j < G; ++j) {
        for (int i = 0; i < G; ++i) {
            const float wx = origin + (float)i * step;
            const float wz = origin + (float)j * step;
            const vec2 p(wx, wz);
            const vec4 hd = rf::terrainMapD(p);
            SageMeshVertex& v = verts[(size_t)j * G + i];
            v.position[0] = wx - ccx; v.position[1] = hd.x; v.position[2] = wz - ccz;
            v.normal[0] = hd.y; v.normal[1] = hd.z; v.normal[2] = hd.w;
            v.uv[0] = (float)i / (float)(G - 1); v.uv[1] = (float)j / (float)(G - 1);
        }
    }
    size_t t = 0;
    for (int j = 0; j + 1 < G; ++j) {
        for (int i = 0; i + 1 < G; ++i) {
            const uint32_t a = (uint32_t)(j * G + i), b = a + 1u;
            const uint32_t c = a + (uint32_t)G, d = c + 1u;
            inds[t++] = a; inds[t++] = c; inds[t++] = b;
            inds[t++] = b; inds[t++] = c; inds[t++] = d;
        }
    }
    if (sage_pack_add_mesh_raw_lod(root, "meshes/horizon_terrain",
                                   &verts[0].position[0], (uint32_t)verts.size(),
                                   inds.data(), (uint32_t)inds.size(), 1u) != SAGE_OK) {
        return false;
    }

    /* Distant canopy speckle: every 4th tree as a slightly oversized tetra
     * blob, merged into one always-resident draw (palette-tinted). */
    std::vector<TreeInstance> all;
    extract_trees(origin, origin, size_m, all);
    MeshBuf hc;
    for (size_t i = 0; i < all.size(); i += 4u) {
        TreeInstance t = all[i];
        t.width *= 1.3f;
        t.height *= 1.3f;
        const vec3 tn = rf::terrainNormal(vec2(t.x, t.z));
        const float tnor[3] = { tn.x, tn.y, tn.z };
        append_tree(hc, t, 2, ccx, ccz, tnor);
    }
    if (hc.v.empty()) return true;
    return sage_pack_add_mesh_raw_lod(root, "meshes/horizon_canopy",
                                      &hc.v[0].position[0], (uint32_t)hc.v.size(),
                                      hc.i.data(), (uint32_t)hc.i.size(), 1u) == SAGE_OK;
}

bool add_timecycle(SagePackContext* root, const fs::path& tmp_dir) {
    /* Matches rainforest.cpp: fixed kSunDir, exponential fog extinction
     * 0.00025*(1,1.5,4) (green-channel equivalent density 0.00025*1.5*ln2),
     * in-scatter (0.55,0.55,0.58) via RegionGlobal haze, 900 m cloud layer
     * (march slab 600..1200 m centered on 900 m). */
    char ini[4096];
    std::snprintf(ini, sizeof(ini),
        "# Rainforest timecycle (baked from rainforest.cpp constants)\n"
        "[TimecycleGlobal]\n"
        "cloud_base_m = 600.0f\n"
        "cloud_top_m = 1200.0f\n"
        "mie_anisotropy = 0.76f\n"
        "ozone_density = 0.35f\n"
        "sun_dir_x = %.6ff\n"
        "sun_dir_y = %.6ff\n"
        "sun_dir_z = %.6ff\n"
        "\n"
        "[WeatherClear]\n"
        "cloud_coverage = 0.55f\n"
        "cloud_density = 0.90f\n"
        "cloud_silver_lining = 0.70f\n"
        "cloud_shadow_strength = 0.55f\n"
        "rain_intensity = 0.0f\n"
        "storm_intensity = 0.0f\n"
        "wind_speed_mps = 4.5f\n"
        "wind_gust_mps = 1.8f\n"
        "fog_density = 0.00026f\n"
        "mie_density = 0.25f\n"
        "sun_mult = 1.0f\n"
        "wetness_target = 0.0f\n"
        "lightning_rate_hz = 0.0f\n"
        "ocean_amp_m = 0.35f\n"
        "\n"
        "[WeatherRain]\n"
        "cloud_coverage = 0.90f\n"
        "cloud_density = 1.40f\n"
        "cloud_silver_lining = 0.35f\n"
        "cloud_shadow_strength = 0.85f\n"
        "rain_intensity = 0.80f\n"
        "storm_intensity = 0.50f\n"
        "wind_speed_mps = 11.0f\n"
        "wind_gust_mps = 5.0f\n"
        "fog_density = 0.00060f\n"
        "mie_density = 0.70f\n"
        "sun_mult = 0.45f\n"
        "wetness_target = 0.90f\n"
        "lightning_rate_hz = 0.03f\n"
        "ocean_amp_m = 1.20f\n"
        "\n"
        "[RegionGlobal]\n"
        "fog_scale = 1.0f\n"
        "aerosol_scale = 1.0f\n"
        "wind_scale = 1.0f\n"
        "cloud_bias = 0.0f\n"
        "ocean_scale = 1.0f\n"
        "haze_tint_r = %.3ff\n"
        "haze_tint_g = %.3ff\n"
        "haze_tint_b = %.3ff\n"
        "haze_strength = 1.0f\n",
        kSunDir[0], kSunDir[1], kSunDir[2],
        kFogInscatter[0], kFogInscatter[1], kFogInscatter[2]);
    const fs::path ini_path = tmp_dir / "rainforest_timecycle.ini";
    if (!write_text(ini_path, ini)) return false;
    return sage_pack_add_schema(root, "config/timecycle", ini_path.string().c_str()) == SAGE_OK;
}

bool add_scene(SagePackContext* root, const fs::path& tmp_dir) {
    SageWorldConfig wc = sage_ecs_config_default();
    SageWorld* w = sage_ecs_world_create(&wc);
    if (!w) return false;
    const float spawn_y = rf::terrainMap(vec2(kBookmarkEye[0], kBookmarkEye[2])).x;
    const float pts[3][3] = {
        { kBookmarkEye[0], spawn_y, kBookmarkEye[2] },   /* ground spawn marker */
        { kBookmarkEye[0], kBookmarkEye[1], kBookmarkEye[2] },     /* bookmark eye */
        { kBookmarkTarget[0], kBookmarkTarget[1], kBookmarkTarget[2] }, /* bookmark target */
    };
    for (int i = 0; i < 3; ++i) {
        const SageEntity e = sage_ecs_entity_create(w);
        SageTransform tf;
        sage_transform_identity(&tf);
        tf.position_m[0] = pts[i][0]; tf.position_m[1] = pts[i][1]; tf.position_m[2] = pts[i][2];
        (void)sage_ecs_transform_set(w, e, &tf);
    }
    uint8_t* blob = nullptr;
    size_t blob_size = 0;
    const bool ser = sage_scene_serialize(w, nullptr, &blob, &blob_size) == SAGE_OK;
    sage_ecs_world_destroy(w);
    if (!ser) return false;
    const fs::path scene_path = tmp_dir / "rainforest.scene";
    const bool wr = write_bytes(scene_path, std::vector<uint8_t>(blob, blob + blob_size));
    sage_free(nullptr, blob);
    if (!wr) return false;
    return sage_pack_add_scene(root, "scenes/rainforest", scene_path.string().c_str()) == SAGE_OK;
}

bool add_audio(SagePackContext* root, const std::string& audio_dir) {
    const fs::path wind = fs::path(audio_dir) / "wind_loop.wav";
    const fs::path rain = fs::path(audio_dir) / "rain_loop.wav";
    const fs::path thunder = fs::path(audio_dir) / "thunder.wav";
    if (!fs::exists(wind) || !fs::exists(rain) || !fs::exists(thunder)) {
        std::fprintf(stderr, "warning: audio stems missing in %s (skipping bank)\n", audio_dir.c_str());
        return true;
    }
    const std::string wind_s = wind.string(), rain_s = rain.string(), thunder_s = thunder.string();
    const SagePackAudioItem items[3] = {
        { "wind", wind_s.c_str() },
        { "rain", rain_s.c_str() },
        { "thunder", thunder_s.c_str() },
    };
    return sage_pack_add_audio_bank(root, "audio/rainforest_bank", items, 3u) == SAGE_OK;
}

/* ---- Budget audit ---------------------------------------------------------- */
struct AuditState {
    uint64_t total_virt = 0, total_phys = 0;
    uint64_t cell_virt = 0, cell_phys = 0;
    uint64_t tex_phys = 0, mesh_phys = 0;
    uint64_t canopy_phys[3] = { 0, 0, 0 };
    uint64_t terrain_phys = 0, splat_phys = 0, table_virt = 0;
    uint32_t entries = 0, cells = 0;
    uint32_t only_pack = UINT32_MAX; /* filter to one mounted pack index */
};

int audit_cb(const SageAssetPackEntryInfo* info, void* ud) {
    AuditState* st = static_cast<AuditState*>(ud);
    if (st->only_pack != UINT32_MAX && info->pack_index != st->only_pack) return 0;
    /* Subpack extents are audited via their inner entries (no double count). */
    if (info->asset_type == SAGE_ASSET_SUBPACK) return 0;
    st->entries++;
    st->total_virt += info->virt_size;
    st->total_phys += info->phys_size;
    if (std::strncmp(info->path, "cells/", 6) == 0) {
        st->cell_virt += info->virt_size;
        st->cell_phys += info->phys_size;
        if (std::strstr(info->path, "/canopy_lod0")) st->canopy_phys[0] += info->phys_size;
        else if (std::strstr(info->path, "/canopy_lod1")) st->canopy_phys[1] += info->phys_size;
        else if (std::strstr(info->path, "/canopy_lod2")) st->canopy_phys[2] += info->phys_size;
        else if (std::strstr(info->path, "/terrain")) st->terrain_phys += info->phys_size;
        else if (std::strstr(info->path, "/splat")) st->splat_phys += info->phys_size;
        else st->table_virt += info->virt_size;
    }
    if (info->asset_type == SAGE_ASSET_TEXTURE) st->tex_phys += info->phys_size;
    if (info->asset_type == SAGE_ASSET_MESH) st->mesh_phys += info->phys_size;
    return 0;
}

void run_budget_audit(const std::string& pack_path) {
    const fs::path p(pack_path);
    SageVfs* vfs = sage_vfs_stdio_create(p.parent_path().string().c_str(), nullptr);
    if (!vfs) { std::fprintf(stderr, "budget: cannot open pack dir\n"); return; }
    SageAssetManagerConfig mc = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&mc, nullptr);
    if (!mgr || sage_asset_mount_pack(mgr, vfs, p.filename().string().c_str()) != SAGE_OK) {
        std::fprintf(stderr, "budget: mount failed\n");
        if (mgr) sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(vfs);
        return;
    }
    AuditState st;
    (void)sage_asset_enumerate_entries(mgr, UINT32_MAX, audit_cb, &st);

    /* Enumerate nested cell subpacks one at a time (mount -> audit -> unmount). */
    struct SubList { std::vector<std::string> paths; };
    SubList subs;
    auto sub_cb = [](const SageAssetPackEntryInfo* info, void* ud) -> int {
        if (info->asset_type == SAGE_ASSET_SUBPACK) {
            static_cast<SubList*>(ud)->paths.push_back(info->path);
        }
        return 0;
    };
    (void)sage_asset_enumerate_entries(mgr, UINT32_MAX, sub_cb, &subs);
    AuditState cell_st;
    for (const std::string& sp : subs.paths) {
        if (sage_asset_mount_subpack(mgr, sp.c_str()) != SAGE_OK) continue;
        cell_st.cells++;
        cell_st.only_pack = sage_asset_pack_count(mgr) - 1u;
        (void)sage_asset_enumerate_entries(mgr, UINT32_MAX, audit_cb, &cell_st);
        (void)sage_asset_unmount_subpack(mgr, sp.c_str());
    }
    cell_st.only_pack = UINT32_MAX;
    st.entries += cell_st.entries;
    st.total_virt += cell_st.total_virt;
    st.total_phys += cell_st.total_phys;
    st.cell_virt += cell_st.cell_virt;
    st.cell_phys += cell_st.cell_phys;
    st.tex_phys += cell_st.tex_phys;
    st.mesh_phys += cell_st.mesh_phys;
    for (int l = 0; l < 3; ++l) st.canopy_phys[l] += cell_st.canopy_phys[l];
    st.terrain_phys += cell_st.terrain_phys;
    st.splat_phys += cell_st.splat_phys;
    st.table_virt += cell_st.table_virt;

    const double mib = 1024.0 * 1024.0;
    const double ncells = cell_st.cells > 0 ? (double)cell_st.cells : 1.0;
    std::printf("\n--- KUMO_128M budget audit ---\n");
    std::printf("entries=%u (%u cells)  virtual=%.2f MiB  physical=%.2f MiB\n",
                st.entries, cell_st.cells, (double)st.total_virt / mib, (double)st.total_phys / mib);
    std::printf("per-cell: canopy LOD0=%.0f KiB LOD1=%.0f KiB LOD2=%.0f KiB terrain=%.0f KiB "
                "splat=%.0f KiB tables=%.0f KiB\n",
                (double)st.canopy_phys[0] / ncells / 1024.0,
                (double)st.canopy_phys[1] / ncells / 1024.0,
                (double)st.canopy_phys[2] / ncells / 1024.0,
                (double)st.terrain_phys / ncells / 1024.0,
                (double)st.splat_phys / ncells / 1024.0,
                (double)st.table_virt / ncells / 1024.0);
    /* Resident-set estimate: 25 cells; near cells (~9) hold LOD0 canopy, the
     * rest LOD1/2; terrain + splat + tables resident for all. */
    const double ram_per_cell = (double)(st.table_virt + st.splat_phys + st.terrain_phys) / ncells;
    const double canopy_mix = ((double)st.canopy_phys[0] * 9.0 +
                               (double)st.canopy_phys[1] * 12.0 +
                               (double)st.canopy_phys[2] * 4.0) / 25.0 / ncells;
    const double vram_per_cell = (double)(st.splat_phys + st.terrain_phys) / ncells + canopy_mix;
    std::printf("resident estimate (25 cells): RAM~%.2f MiB / 16 MiB slice, "
                "VRAM~%.2f MiB / 64 MiB slice (128 MiB session)\n",
                (ram_per_cell + canopy_mix) * 25.0 / mib, vram_per_cell * 25.0 / mib);
    std::printf("note: runtime loads one canopy LOD per cell (LOD0 near only) and "
                "SAGETEX1 mip-bias steps in above 70%% VRAM utilization.\n");
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);

    SagePackBudgetReport rep;
    if (sage_pack_audit_budget(pack_path.c_str(), &rep) == SAGE_OK) {
        std::printf("texture VRAM by mip_bias:");
        for (int b = 0; b < 4; ++b) {
            const uint64_t gpu = rep.astc_bytes[b] + rep.bc7_bytes[b];
            std::printf(" bias%d=%.2f MiB", b, (double)gpu / mib);
        }
        std::printf(" (%u textures)\n", rep.texture_count);
    }
}

} /* namespace */

int main(int argc, char** argv) {
    BakeOptions opt;
    if (!parse_args(argc, argv, opt)) return 1;

    const int cells_per_axis = (int)std::round(opt.size_m / opt.cell_size_m);
    const float origin = -opt.size_m * 0.5f;
    const int c0 = (int)std::round(origin / opt.cell_size_m);

    std::error_code ec;
    const fs::path tmp_dir = fs::temp_directory_path() / "sage_rainforest_bake";
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    std::printf("sage_rainforest_bake: %.0f m region, %.0f m cells (%dx%d), origin (%.0f, %.0f)\n",
                opt.size_m, opt.cell_size_m, cells_per_axis, cells_per_axis, origin, origin);

    SagePackContext* root = sage_pack_context_create(nullptr);
    if (!root) { std::fprintf(stderr, "pack context create failed\n"); return 1; }

    /* Per-cell sub-packs. */
    std::vector<CellBake> cells;
    uint64_t total_trees = 0;
    for (int j = 0; j < cells_per_axis; ++j) {
        for (int i = 0; i < cells_per_axis; ++i) {
            CellBake info;
            if (!bake_cell(opt, c0 + i, c0 + j, tmp_dir, root, info)) {
                std::fprintf(stderr, "cell (%d,%d) bake failed\n", info.cx, info.cz);
                sage_pack_context_destroy(root);
                return 1;
            }
            total_trees += info.tree_count;
            cells.push_back(info);
        }
        std::printf("  baked row %d/%d (%llu trees so far)\n", j + 1, cells_per_axis,
                    (unsigned long long)total_trees);
    }

    /* Root assets. */
    uint8_t palette[kPaletteSize * 4];
    build_palette(palette);
    bool ok = sage_pack_add_texture_raw(root, "textures/foliage_palette",
                                        palette, kPaletteSize, 1u) == SAGE_OK;
    ok = ok && add_shaders(root, opt.shader_dir);
    ok = ok && add_tree_variants(root);
    ok = ok && add_horizon_terrain(root, origin, opt.size_m);
    ok = ok && add_timecycle(root, tmp_dir);
    ok = ok && add_scene(root, tmp_dir);
    ok = ok && add_audio(root, opt.audio_dir);

    /* Manifest. */
    if (ok) {
        BinWriter mbw;
        const size_t ri = mbw.add_struct("RegionInfo", {
            { "size_m", SAGE_SCHEMA_FIELD_F32, 0 },
            { "cell_size_m", SAGE_SCHEMA_FIELD_F32, 0 },
            { "cells_per_axis", SAGE_SCHEMA_FIELD_U32, 0 },
            { "origin_x", SAGE_SCHEMA_FIELD_F32, 0 },
            { "origin_z", SAGE_SCHEMA_FIELD_F32, 0 },
            { "total_trees", SAGE_SCHEMA_FIELD_U32, 0 },
            { "height_grid", SAGE_SCHEMA_FIELD_U32, 0 },
            { "sun_dir_x", SAGE_SCHEMA_FIELD_F32, 0 },
            { "sun_dir_y", SAGE_SCHEMA_FIELD_F32, 0 },
            { "sun_dir_z", SAGE_SCHEMA_FIELD_F32, 0 },
            { "cloud_altitude_m", SAGE_SCHEMA_FIELD_F32, 0 },
        });
        std::vector<uint8_t> row;
        bin_put_f32(row, opt.size_m); bin_put_f32(row, opt.cell_size_m);
        bin_put_u32(row, (uint32_t)cells_per_axis);
        bin_put_f32(row, origin); bin_put_f32(row, origin);
        bin_put_u32(row, (uint32_t)total_trees);
        bin_put_u32(row, (uint32_t)kHeightGrid);
        bin_put_f32(row, kSunDir[0]); bin_put_f32(row, kSunDir[1]); bin_put_f32(row, kSunDir[2]);
        bin_put_f32(row, kCloudAltitudeM);
        mbw.structs[ri].rows = row;

        const size_t ce = mbw.add_struct("CellEntry", {
            { "cell_x", SAGE_SCHEMA_FIELD_I32, 0 },
            { "cell_z", SAGE_SCHEMA_FIELD_I32, 0 },
            { "tree_count", SAGE_SCHEMA_FIELD_U32, 0 },
            { "min_height_m", SAGE_SCHEMA_FIELD_F32, 0 },
            { "max_height_m", SAGE_SCHEMA_FIELD_F32, 0 },
            { "mid_height_m", SAGE_SCHEMA_FIELD_F32, 0 },
            { "instances_xxh64", SAGE_SCHEMA_FIELD_U64, 0 },
            { "heightfield_xxh64", SAGE_SCHEMA_FIELD_U64, 0 },
        });
        for (const CellBake& c : cells) {
            std::vector<uint8_t> r;
            bin_put_u32(r, (uint32_t)c.cx); bin_put_u32(r, (uint32_t)c.cz);
            bin_put_u32(r, c.tree_count);
            bin_put_f32(r, c.min_h); bin_put_f32(r, c.max_h);
            bin_put_f32(r, 0.5f * (c.min_h + c.max_h));
            bin_put_u64(r, c.instances_hash);
            bin_put_u64(r, c.heightfield_hash);
            mbw.structs[ce].rows.insert(mbw.structs[ce].rows.end(), r.begin(), r.end());
        }
        std::vector<uint8_t> manifest;
        mbw.finalize(manifest);
        ok = sage_pack_add_schema_raw(root, "config/manifest", manifest.data(), manifest.size()) == SAGE_OK;
    }

    if (!ok) {
        std::fprintf(stderr, "root asset registration failed\n");
        sage_pack_context_destroy(root);
        return 1;
    }

    SagePackBuildStats stats;
    if (sage_pack_build(root, opt.out.c_str(), nullptr, &stats) != SAGE_OK) {
        std::fprintf(stderr, "sage_pack_build failed\n");
        sage_pack_context_destroy(root);
        return 1;
    }
    sage_pack_context_destroy(root);
    fs::remove_all(tmp_dir, ec);

    std::printf("Built %s: %u entries, %llu trees, %.2f MiB on disk\n",
                opt.out.c_str(), stats.total_entries, (unsigned long long)total_trees,
                (double)stats.output_file_bytes / (1024.0 * 1024.0));
    if (opt.budget) run_budget_audit(opt.out);
    return 0;
}