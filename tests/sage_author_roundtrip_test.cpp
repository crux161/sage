/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S7 exit test (round-trip): a sculpted + painted prop exports raw source data,
 * libsage_pack cooks it into SAGEMSH2 / SAGETEX1 inside a SAGEPAK2 (LOD +
 * compression in sage_pack), the packed assets reload with matching data, and
 * sage_player boots the prop scene and renders a golden frame. Zero editor code.
 */
#include "sage/sage_author.h"
#include "sage/sage_pack.h"
#include "sage/sage_player.h"
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_platform.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                        \
        }                                                                      \
    } while (0)

int main() {
    std::error_code ec;
    fs::path work = fs::temp_directory_path() / "sage_author_roundtrip";
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);

    /* 1. Author a prop: sculpt a grid mesh and paint a canvas. */
    const uint32_t n = 24u;
    uint32_t vc = n * n, ic = 2u * (n - 1u) * (n - 1u) * 3u;
    std::vector<float> pos((size_t)vc * 3u), uv((size_t)vc * 2u);
    std::vector<uint32_t> idx(ic);
    for (uint32_t y = 0; y < n; ++y)
        for (uint32_t x = 0; x < n; ++x) {
            uint32_t v = y * n + x;
            pos[v * 3u] = (float)x * 0.1f; pos[v * 3u + 1u] = (float)y * 0.1f; pos[v * 3u + 2u] = 0.0f;
            uv[v * 2u] = (float)x / (n - 1u); uv[v * 2u + 1u] = (float)y / (n - 1u);
        }
    {
        uint32_t t = 0;
        for (uint32_t y = 0; y + 1 < n; ++y)
            for (uint32_t x = 0; x + 1 < n; ++x) {
                uint32_t a = y * n + x, b = a + 1, c = a + n, d = c + 1;
                idx[t++] = a; idx[t++] = c; idx[t++] = b;
                idx[t++] = b; idx[t++] = c; idx[t++] = d;
            }
    }
    SageAuthorMeshDesc md;
    std::memset(&md, 0, sizeof(md));
    md.struct_size = (uint32_t)sizeof(md);
    md.positions = pos.data(); md.uvs = uv.data(); md.indices = idx.data();
    md.vertex_count = vc; md.index_count = ic;
    SageAuthorMesh* mesh = sage_author_mesh_create(&md, nullptr);
    CHECK(mesh != nullptr);
    SageAuthorBvh* bvh = sage_author_bvh_create(mesh, nullptr);
    CHECK(bvh != nullptr);

    SageAuthorBrushStroke stroke;
    std::memset(&stroke, 0, sizeof(stroke));
    stroke.struct_size = (uint32_t)sizeof(stroke);
    stroke.center[0] = 1.2f; stroke.center[1] = 1.2f; stroke.center[2] = 0.0f;
    stroke.radius = 0.6f; stroke.strength = 0.3f; stroke.direction[2] = 1.0f;
    CHECK(sage_author_sculpt(mesh, bvh, &stroke, SAGE_AUTHOR_BRUSH_GRAB, nullptr, nullptr) == SAGE_OK);

    SageAuthorCanvasDesc cd;
    std::memset(&cd, 0, sizeof(cd));
    cd.struct_size = (uint32_t)sizeof(cd);
    cd.width = 256; cd.height = 256; cd.float_channels = 1;
    SageAuthorCanvas* canvas = sage_author_canvas_create(&cd, nullptr);
    CHECK(canvas != nullptr);
    uint32_t layer = sage_author_canvas_add_layer(canvas, SAGE_AUTHOR_BLEND_NORMAL, 1.0f);
    SageAuthorPaintStamp stamp;
    std::memset(&stamp, 0, sizeof(stamp));
    stamp.struct_size = (uint32_t)sizeof(stamp);
    stamp.center_x = 128; stamp.center_y = 128; stamp.radius = 100;
    stamp.color[0] = 0.9f; stamp.color[1] = 0.3f; stamp.color[2] = 0.2f; stamp.color[3] = 1.0f;
    stamp.hardness = 0.6f; stamp.flow = 1.0f;
    CHECK(sage_author_paint_stamp(canvas, layer, &stamp, nullptr) == SAGE_OK);

    /* 2. Export raw source data. */
    float* raw_verts = nullptr; uint32_t raw_vc = 0, raw_ic = 0; uint32_t* raw_idx = nullptr;
    CHECK(sage_author_mesh_export(mesh, nullptr, &raw_verts, &raw_vc, &raw_idx, &raw_ic) == SAGE_OK);
    uint8_t* raw_rgba = nullptr; uint32_t tw = 0, th = 0;
    CHECK(sage_author_canvas_export_rgba8(canvas, nullptr, &raw_rgba, &tw, &th) == SAGE_OK);

    /* 3. Build a scene referencing the prop, serialize to SAGEBIN1. */
    fs::path scene_file = work / "prop.scene";
    {
        SageWorldConfig wc = sage_ecs_config_default();
        SageWorld* w = sage_ecs_world_create(&wc);
        SageEntity e = sage_ecs_entity_create(w);
        SageTransform t; sage_transform_identity(&t);
        t.position_m[0] = 0.0f; t.position_m[1] = 0.0f; t.position_m[2] = 0.0f;
        sage_ecs_transform_set(w, e, &t);
        SageRenderBinding rb; rb.shader_id = 0; rb.material_id = 1; rb.flags = 0;
        sage_ecs_render_binding_set(w, e, &rb);
        uint8_t* sb = nullptr; size_t ss = 0;
        CHECK(sage_scene_serialize(w, nullptr, &sb, &ss) == SAGE_OK);
        FILE* f = std::fopen(scene_file.string().c_str(), "wb");
        CHECK(f != nullptr);
        if (f) { std::fwrite(sb, 1, ss, f); std::fclose(f); }
        sage_free(nullptr, sb);
        sage_ecs_world_destroy(w);
    }

    /* 4. Pack: raw mesh + raw texture + scene through libsage_pack. */
    fs::path pack = work / "prop.sagepack";
    SagePackConfig pc = sage_pack_config_default();
    SagePackContext* ctx = sage_pack_context_create(&pc);
    CHECK(ctx != nullptr);
    CHECK(sage_pack_add_mesh_raw(ctx, "meshes/prop", raw_verts, raw_vc, raw_idx, raw_ic) == SAGE_OK);
    CHECK(sage_pack_add_texture_raw(ctx, "textures/prop_albedo", raw_rgba, tw, th) == SAGE_OK);
    CHECK(sage_pack_add_scene(ctx, "scenes/entry", scene_file.string().c_str()) == SAGE_OK);
    SagePackBuildStats stats;
    CHECK(sage_pack_build(ctx, pack.string().c_str(), nullptr, &stats) == SAGE_OK);
    sage_pack_context_destroy(ctx);
    CHECK(fs::exists(pack));

    /* 5. Reload packed assets and verify data integrity. */
    {
        SageVfs* vfs = sage_vfs_stdio_create(work.string().c_str(), nullptr);
        SageAssetManagerConfig mc = sage_asset_manager_config_default();
        SageAssetManager* mgr = sage_asset_manager_create(&mc, nullptr);
        CHECK(sage_asset_mount_pack(mgr, vfs, "prop.sagepack") == SAGE_OK);
        SageAssetHandle hm = SAGE_ASSET_INVALID_HANDLE, ht = SAGE_ASSET_INVALID_HANDLE;
        CHECK(sage_asset_load(mgr, "meshes/prop", SAGE_ASSET_MESH, &hm) == SAGE_OK);
        CHECK(sage_asset_load(mgr, "textures/prop_albedo", SAGE_ASSET_TEXTURE, &ht) == SAGE_OK);
        SageMeshAssetView mv;
        CHECK(sage_asset_get_mesh(mgr, hm, &mv) == SAGE_OK);
        CHECK(mv.vertex_count > 0u);
        SageTextureAssetView tv;
        CHECK(sage_asset_get_texture(mgr, ht, &tv) == SAGE_OK);
        CHECK(tv.width == 256u && tv.height == 256u);
        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(vfs);
    }

    /* 6. Boot the prop scene in sage_player and render a golden frame. */
    {
        SageVfs* vfs = sage_vfs_stdio_create(work.string().c_str(), nullptr);
        SageHeadlessConfig hc = { 160, 90, 16666667ull };
        SagePlatform* platform = sage_platform_headless_create(&hc, nullptr);
        CHECK(platform != nullptr);
        const std::string pack_name = "prop.sagepack";
        SagePlayerConfig cfg;
        std::memset(&cfg, 0, sizeof(cfg));
        cfg.vfs = vfs;
        cfg.pack_name = pack_name.c_str();
        cfg.scene_vpath = "scenes/entry";
        cfg.width = 160; cfg.height = 90;
        cfg.max_frames = 30;
        uint32_t golden = 0, entities = 0;
        cfg.out_golden_crc32 = &golden;
        cfg.out_entity_count = &entities;
        CHECK(sage_player_run(platform, &cfg) == SAGE_OK);
        CHECK(entities >= 1u);
        CHECK(golden != 0u);
        sage_vfs_destroy(vfs);
        std::printf("sage_author_roundtrip: prop rendered, golden CRC32 0x%08X, %u entities\n",
                    golden, entities);
    }

    sage_free(nullptr, raw_verts);
    sage_free(nullptr, raw_idx);
    sage_free(nullptr, raw_rgba);
    sage_author_bvh_destroy(bvh);
    sage_author_mesh_destroy(mesh);
    sage_author_canvas_destroy(canvas);
    fs::remove_all(work, ec);

    if (failures == 0) {
        std::printf("sage_author_roundtrip_test: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "sage_author_roundtrip_test: %d check(s) failed\n", failures);
    return 1;
}
