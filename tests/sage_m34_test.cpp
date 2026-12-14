/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_asset.h"
#include "sage/sage_pack.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)
static void text(const fs::path& p, const char* s) { std::ofstream(p) << s; }
static std::vector<char> bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
int main(int argc, char** argv) {
    CHECK(argc == 2);
    fs::path root = fs::path(argv[1]) / "m34-native";
    fs::create_directories(root);
    const float positions[] = {0,0,0, 100,0,0, 0,100,0};
    const uint16_t indices[] = {0,1,2};
    {
        std::ofstream f(root / "triangle.bin", std::ios::binary);
        f.write(reinterpret_cast<const char*>(positions), sizeof(positions));
        f.write(reinterpret_cast<const char*>(indices), sizeof(indices));
    }
    text(root / "triangle.gltf", R"({"asset":{"version":"2.0"},"buffers":[{"uri":"triangle.bin","byteLength":42}],"bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":6}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[100,100,0]},{"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"}],"materials":[{"pbrMetallicRoughness":{"baseColorFactor":[0.25,0.5,0.75,1],"metallicFactor":0.2,"roughnessFactor":0.6}}],"meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":1,"material":0}]}]})");
    SagePackContext* ctx = sage_pack_context_create(nullptr);
    CHECK(ctx);
    const auto src = (root / "triangle.gltf").string();
    CHECK(sage_pack_add_mesh(ctx, "mesh/original", src.c_str()) == SAGE_OK);
    CHECK(sage_pack_set_mesh_units(ctx, "mesh/original", .01f) == SAGE_OK);
    CHECK(sage_pack_set_mesh_units(ctx, "mesh/original", 0) == SAGE_ERR_ARGUMENT);
    CHECK(sage_pack_set_mesh_units(ctx, "mesh/original", std::numeric_limits<float>::infinity()) == SAGE_ERR_ARGUMENT);
    CHECK(sage_pack_set_asset_guid(ctx, "mesh/original", 0, 0) == SAGE_ERR_ARGUMENT);
    CHECK(sage_pack_set_asset_guid(ctx, "mesh/original", 0x1234, 0x5678) == SAGE_OK);
    SagePackBuildStats stats{};
    auto original = (root / "original.sagepack").string();
    CHECK(sage_pack_build(ctx, original.c_str(), nullptr, &stats) == SAGE_OK);
    CHECK(sage_pack_validate(original.c_str()) == SAGE_OK);
    sage_pack_context_clear(ctx);
    CHECK(sage_pack_add_cooked(ctx, original.c_str()) == SAGE_OK);
    auto merged = (root / "merged.sagepack").string();
    CHECK(sage_pack_build(ctx, merged.c_str(), nullptr, &stats) == SAGE_OK);
    CHECK(bytes(original) == bytes(merged));
    CHECK(stats.cached_entries == 1);
    SageVfs* vfs = sage_vfs_stdio_create(root.string().c_str(), nullptr);
    auto config = sage_asset_manager_config_default();
    SageAssetManager* mgr = sage_asset_manager_create(&config, nullptr);
    CHECK(mgr && vfs);
    CHECK(sage_asset_mount_pack(mgr, vfs, "merged.sagepack") == SAGE_OK);
    SageGuid guid{0x1234, 0x5678};
    char path[SAGE_ASSET_PATH_CAPACITY]{};
    CHECK(sage_asset_find_path_by_guid(mgr, guid, path) == SAGE_OK);
    CHECK(std::strcmp(path, "mesh/original") == 0);
    SageAssetHandle handle = SAGE_ASSET_INVALID_HANDLE;
    CHECK(sage_asset_load(mgr, path, SAGE_ASSET_MESH, &handle) == SAGE_OK);
    SageMeshAssetView mesh{};
    CHECK(sage_asset_get_mesh(mgr, handle, &mesh) == SAGE_OK);
    CHECK(mesh.vertex_count == 3 && mesh.index_count == 3);
    CHECK(std::fabs(mesh.aabb_max[0] - 1.0f) < .0001f && std::fabs(mesh.aabb_max[1] - 1.0f) < .0001f);
    CHECK(std::fabs(mesh.base_color_rgba[0] - .25f) < .0001f && std::fabs(mesh.metallic - .2f) < .0001f);
    CHECK(mesh.material_count == 1 && mesh.submeshes[0].material_id == 0);
    sage_asset_release(mgr, handle);
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);
    // Reimport under another virtual path while retaining the persistent GUID.
    sage_pack_context_clear(ctx);
    CHECK(sage_pack_add_mesh(ctx, "mesh/renamed", src.c_str()) == SAGE_OK);
    CHECK(sage_pack_set_asset_guid(ctx, "mesh/renamed", guid.lo, guid.hi) == SAGE_OK);
    CHECK(sage_pack_build(ctx, merged.c_str(), nullptr, &stats) == SAGE_OK);
    mgr = sage_asset_manager_create(&config, nullptr);
    vfs = sage_vfs_stdio_create(root.string().c_str(), nullptr);
    CHECK(sage_asset_mount_pack(mgr, vfs, "merged.sagepack") == SAGE_OK);
    CHECK(sage_asset_find_path_by_guid(mgr, guid, path) == SAGE_OK && std::strcmp(path, "mesh/renamed") == 0);
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);
    auto digest_path = (root / "assets.digest.waka").string();
    auto index_path = (root / "assets.index.json").string();
    CHECK(sage_pack_write_waka_assets_digest(ctx, digest_path.c_str(), index_path.c_str()) == SAGE_OK);
    auto index = bytes(index_path);
    std::string index_text(index.begin(), index.end());
    CHECK(index_text.find("0000000000005678-0000000000001234") != std::string::npos);
    // Failed cooked registration leaves the existing context unchanged.
    text(root / "bad.sagepack", "SAGEPAK2");
    CHECK(sage_pack_add_cooked(ctx, (root / "bad.sagepack").string().c_str()) != SAGE_OK);
    CHECK(sage_pack_build(ctx, merged.c_str(), nullptr, &stats) == SAGE_OK && stats.total_entries == 1);
    CHECK(sage_pack_add_mesh(ctx, "mesh/duplicate-guid", src.c_str()) == SAGE_OK);
    CHECK(sage_pack_set_asset_guid(ctx, "mesh/duplicate-guid", guid.lo, guid.hi) == SAGE_OK);
    CHECK(sage_pack_build(ctx, merged.c_str(), nullptr, &stats) == SAGE_ERR_ARGUMENT);
    // Raw physical extents (subpacks, and by the same policy VDB volumes) must
    // retain their zero-copy storage policy through cooked assembly.
    sage_pack_context_clear(ctx);
    CHECK(sage_pack_add_subpack(ctx, "nested/mesh", original.c_str()) == SAGE_OK);
    auto nested = (root / "nested.sagepack").string();
    CHECK(sage_pack_build(ctx, nested.c_str(), nullptr, &stats) == SAGE_OK);
    sage_pack_context_clear(ctx);
    CHECK(sage_pack_add_cooked(ctx, nested.c_str()) == SAGE_OK);
    CHECK(sage_pack_build(ctx, merged.c_str(), nullptr, &stats) == SAGE_OK);
    CHECK(bytes(nested) == bytes(merged));
    sage_pack_context_destroy(ctx);
    std::puts("M34 runtime identity, unit/material conversion, cooked reuse and rejection checks passed");
    return 0;
}
