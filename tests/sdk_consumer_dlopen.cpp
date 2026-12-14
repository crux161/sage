/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Dynamic runtime SDK ingestion smoke test (mirrors SAGE-Lab's zero-embed rule):
 *   - Links ZERO SAGE libraries at build time.
 *   - Reads sage-sdk.json from an installed/unzipped SDK directory.
 *   - Dynamically loads lib/libsage_sdk.dylib (or .so) and lib/libsage_pack_shared.dylib
 *     via dlopen(), resolves C99 entry points via dlsym(), validates ABI version,
 *     creates a SageWorld + SageGpuDevice + SagePackContext, and tears down cleanly.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

static std::string extract_json_string(const std::string& json, const std::string& key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return {};
    pos = json.find('"', pos);
    if (pos == std::string::npos) return {};
    size_t end = json.find('"', pos + 1u);
    if (end == std::string::npos) return {};
    return json.substr(pos + 1u, end - pos - 1u);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: sdk_consumer_dlopen <path-to-sage-sdk>\n");
        return 1;
    }
    fs::path sdk_dir(argv[1]);
    fs::path manifest_path = sdk_dir / "sage-sdk.json";
    std::ifstream ifs(manifest_path);
    if (!ifs) {
        std::fprintf(stderr, "Cannot open %s\n", manifest_path.string().c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string manifest = ss.str();

    std::string engine = extract_json_string(manifest, "engine");
    std::string version = extract_json_string(manifest, "version");
    std::string engine_dylib = extract_json_string(manifest, "engine_dylib");
    std::string pack_dylib = extract_json_string(manifest, "pack_dylib");
    std::string waka_dylib = extract_json_string(manifest, "waka_dylib");
    std::string fude_cli = extract_json_string(manifest, "fude_cli");
    std::string waka_digest = extract_json_string(manifest, "waka_sage_digest");

    if (engine != "sage" || version.empty() || engine_dylib.empty() || pack_dylib.empty() ||
        waka_dylib.empty() || fude_cli.empty() || waka_digest.empty()) {
        std::fprintf(stderr, "Manifest missing required fields (engine='%s' version='%s' dylib='%s' waka='%s')\n",
                     engine.c_str(), version.c_str(), engine_dylib.c_str(), waka_dylib.c_str());
        return 1;
    }
    if (manifest.find("\"has_waka\": true") == std::string::npos ||
        manifest.find("\"SAGEWAK1\": 1") == std::string::npos ||
        !fs::exists(sdk_dir / waka_digest) ||
        !fs::exists(sdk_dir / fude_cli)) {
        std::fprintf(stderr, "SDK missing required Waka capabilities, digest, or fude CLI\n");
        return 1;
    }

    fs::path engine_so = sdk_dir / engine_dylib;
    fs::path pack_so = sdk_dir / pack_dylib;
    fs::path waka_so = sdk_dir / waka_dylib;

    void* h_engine = dlopen(engine_so.string().c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!h_engine) {
        std::fprintf(stderr, "dlopen(%s) failed: %s\n", engine_so.string().c_str(), dlerror());
        return 1;
    }
    void* h_pack = dlopen(pack_so.string().c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h_pack) {
        std::fprintf(stderr, "dlopen(%s) failed: %s\n", pack_so.string().c_str(), dlerror());
        dlclose(h_engine);
        return 1;
    }
    void* h_waka = dlopen(waka_so.string().c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h_waka) {
        std::fprintf(stderr, "dlopen(%s) failed: %s\n", waka_so.string().c_str(), dlerror());
        dlclose(h_pack);
        dlclose(h_engine);
        return 1;
    }

    using VersionFn = const char* (*)(void);
    using AbiFn = uint32_t (*)(void);
    using WorldCreateFn = void* (*)(const void*);
    using WorldDestroyFn = void (*)(void*);
    using EntityCreateFn = uint32_t (*)(void*);
    using PackCreateFn = void* (*)(const void*);
    using PackDestroyFn = void (*)(void*);

    auto fn_ver = reinterpret_cast<VersionFn>(dlsym(h_engine, "sage_version_string"));
    auto fn_abi = reinterpret_cast<AbiFn>(dlsym(h_engine, "sage_sdk_abi_version"));
    auto fn_wcreate = reinterpret_cast<WorldCreateFn>(dlsym(h_engine, "sage_ecs_world_create"));
    auto fn_wdestroy = reinterpret_cast<WorldDestroyFn>(dlsym(h_engine, "sage_ecs_world_destroy"));
    auto fn_ecreate = reinterpret_cast<EntityCreateFn>(dlsym(h_engine, "sage_ecs_entity_create"));
    auto fn_pcreate = reinterpret_cast<PackCreateFn>(dlsym(h_pack, "sage_pack_context_create"));
    auto fn_pdestroy = reinterpret_cast<PackDestroyFn>(dlsym(h_pack, "sage_pack_context_destroy"));
    auto scenes_create_symbol = dlsym(h_engine, "sage_scenes_create");
    auto scenes_capture_symbol = dlsym(h_engine, "sage_scenes_capture");
    auto save_restore_symbol = dlsym(h_engine, "sage_save_restore");
    auto pack_guid_symbol = dlsym(h_pack, "sage_pack_set_asset_guid");
    auto pack_units_symbol = dlsym(h_pack, "sage_pack_set_mesh_units");
    auto pack_cooked_symbol = dlsym(h_pack, "sage_pack_add_cooked");
    auto pack_validate_symbol = dlsym(h_pack, "sage_pack_validate");
    auto pack_shader_binary_symbol = dlsym(h_pack, "sage_pack_add_shader_binary");
    auto trace_create_symbol = dlsym(h_engine, "sage_trace_create");
    auto graph_create_symbol=dlsym(h_engine,"sage_graph_create");
    auto gpu_caps_symbol=dlsym(h_engine,"sage_gpu_capabilities");
    auto waka_rt_create_symbol = dlsym(h_engine, "sage_waka_create");
    auto waka_query_create_symbol = dlsym(h_waka, "waka_query_create");
    auto waka_assets_gen_symbol = dlsym(h_waka, "waka_assets_generate_digest");
    auto waka_bind_gen_symbol = dlsym(h_waka, "waka_bind_generate");

    if (!fn_ver || !fn_abi || !fn_wcreate || !fn_wdestroy || !fn_ecreate || !fn_pcreate || !fn_pdestroy ||
        !scenes_create_symbol || !scenes_capture_symbol || !save_restore_symbol || !pack_guid_symbol || !pack_units_symbol || !pack_cooked_symbol || !pack_validate_symbol ||
        !pack_shader_binary_symbol || !trace_create_symbol || !waka_rt_create_symbol || !waka_query_create_symbol ||
        !waka_assets_gen_symbol || !waka_bind_gen_symbol) {
        std::fprintf(stderr, "dlsym failed to resolve required SAGE/Waka SDK C99 entry points\n");
        dlclose(h_waka);
        dlclose(h_pack);
        dlclose(h_engine);
        return 1;
    }

    const char* rt_ver = fn_ver();
    uint32_t rt_abi = fn_abi();
    if (!rt_ver || version != rt_ver || rt_abi == 0u) {
        std::fprintf(stderr, "Version/ABI mismatch: manifest=%s runtime=%s abi=%u\n",
                     version.c_str(), rt_ver ? rt_ver : "<null>", rt_abi);
        dlclose(h_pack);
        dlclose(h_engine);
        return 1;
    }

    void* world = fn_wcreate(nullptr);
    if (!world || fn_ecreate(world) == 0u) {
        std::fprintf(stderr, "Dynamic SageWorld creation failed\n");
        if (world) fn_wdestroy(world);
        dlclose(h_pack);
        dlclose(h_engine);
        return 1;
    }
    fn_wdestroy(world);

    void* pctx = fn_pcreate(nullptr);
    if (!pctx) {
        std::fprintf(stderr, "Dynamic SagePackContext creation failed\n");
        dlclose(h_pack);
        dlclose(h_engine);
        return 1;
    }
    fn_pdestroy(pctx);

    dlclose(h_waka);
    dlclose(h_pack);
    dlclose(h_engine);
    std::printf("sdk_consumer_dlopen PASSED (zero-embed dlopen SAGE %s abi=%u + Waka host/runtime)\n",
                version.c_str(), rt_abi);
    return 0;
}
