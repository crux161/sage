/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S6 exit test (part 2): the standalone player boots a packed SAGEBIN1 scene,
 * launches a startup user script purely via SageVfs, and renders a deterministic
 * golden frame. Builds its own pack (scene + script) with libsage_pack; zero
 * editor code. Headless, no GPU / SDL window required.
 */
#include "sage/sage_player.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"
#ifdef SAGE_PLAYER_TEST_WITH_WAKA
#include "waka/waka_query.h"
#include <vector>
#endif

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static bool write_file(const fs::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary);
    if (!out) return false;
    out.write(text.data(), (std::streamsize)text.size());
    return out.good();
}

#ifdef SAGE_PLAYER_TEST_WITH_WAKA
static bool read_file_str(const fs::path& p, std::string& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

struct PlayerWakaFiles {
    std::string entry_path;
    std::string entry_code;
    std::string sage_digest;
    std::string assets_digest;
};

static int player_waka_read(void* ud, const char* vpath, const char** out_bytes, size_t* out_len) {
    const PlayerWakaFiles* f = static_cast<const PlayerWakaFiles*>(ud);
    if (!f || !vpath) return 1;
    if (f->entry_path == vpath) { *out_bytes = f->entry_code.data(); *out_len = f->entry_code.size(); return 0; }
    if (std::strcmp(vpath, "sage.digest.waka") == 0 && !f->sage_digest.empty()) {
        *out_bytes = f->sage_digest.data(); *out_len = f->sage_digest.size(); return 0;
    }
    if (std::strcmp(vpath, "assets.digest.waka") == 0 && !f->assets_digest.empty()) {
        *out_bytes = f->assets_digest.data(); *out_len = f->assets_digest.size(); return 0;
    }
    return 1;
}

static bool compile_player_waka(const PlayerWakaFiles& files, std::vector<uint8_t>& out_bin) {
    WakaFileProvider prov{};
    prov.abi_version = WAKA_QUERY_ABI_VERSION;
    prov.struct_size = sizeof(prov);
    prov.user = const_cast<PlayerWakaFiles*>(&files);
    prov.read = player_waka_read;

    WakaQueryConfig qcfg{};
    qcfg.abi_version = WAKA_QUERY_ABI_VERSION;
    qcfg.struct_size = sizeof(qcfg);
    qcfg.sage_digest = files.sage_digest.empty() ? nullptr : "sage.digest.waka";
    qcfg.assets_digest = files.assets_digest.empty() ? nullptr : "assets.digest.waka";

    WakaDiagnostic diag{};
    WakaQuery* q = waka_query_create(&prov, &qcfg, &diag);
    if (!q) return false;
    WakaQueryResult res{};
    int rc = waka_query_build(q, files.entry_path.c_str(), 0u, &res, &diag);
    if (rc == 0 && res.container && res.container_size > 0u) {
        out_bin.assign(res.container, res.container + res.container_size);
        waka_query_destroy(q);
        return true;
    }
    std::fprintf(stderr, "compile_player_waka failed (%d): %s\n",
                 rc, res.diagnostics_json ? res.diagnostics_json : diag.message);
    waka_query_destroy(q);
    return false;
}
#endif

/* Boots the player headless on the given pack/scene/script, returning the
 * golden CRC32 and restored entity count. */
static SageResult boot(const fs::path& pack, const char* scene, const char* script,
                       uint32_t frames, uint32_t* crc, uint32_t* entities) {
    SageVfs* vfs = sage_vfs_stdio_create(pack.parent_path().string().c_str(), nullptr);
    if (!vfs) return SAGE_ERR_ARGUMENT;
    SageHeadlessConfig hcfg = { 160, 90, 16666667ull };
    SagePlatform* platform = sage_platform_headless_create(&hcfg, nullptr);
    if (!platform) { sage_vfs_destroy(vfs); return SAGE_ERR_RENDER; }

    const std::string pack_name = pack.filename().string();
    SagePlayerConfig cfg;
    std::memset(&cfg, 0, sizeof(cfg));
    cfg.vfs = vfs;
    cfg.pack_name = pack_name.c_str();
    cfg.scene_vpath = scene;
    cfg.script_vpath = script;
    cfg.width = 160;
    cfg.height = 90;
    cfg.max_frames = frames;
    cfg.out_golden_crc32 = crc;
    cfg.out_entity_count = entities;
    /* sage_player_run consumes the platform; the VFS stays caller-owned. */
    SageResult r = sage_player_run(platform, &cfg);
    sage_vfs_destroy(vfs);
    return r;
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    std::error_code ec;
    fs::path work = fs::temp_directory_path() / "sage_player_test_work";
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);

    /* Startup user script: increments a global on a cooperative fiber. */
    const fs::path script_src = work / "startup.script";
    CHECK(write_file(script_src,
        "let boot_counter = 0;\n"
        "fn main() {\n"
        "  while (1) {\n"
        "    boot_counter = boot_counter + 1;\n"
        "    wait(0.1);\n"
        "  }\n"
        "}\n"));

    /* Build a pack: entry SAGEBIN1 scene + the startup script blob. */
    const fs::path pack = work / "player.sagepack";
    SagePackConfig pcfg = sage_pack_config_default();
    SagePackContext* ctx = sage_pack_context_create(&pcfg);
    CHECK(ctx != nullptr);
    CHECK(sage_pack_add_pong_scene(ctx, "scenes/entry") == SAGE_OK);
    CHECK(sage_pack_add_blob(ctx, "scripts/startup", script_src.string().c_str()) == SAGE_OK);
    SagePackBuildStats stats = {};
    CHECK(sage_pack_build(ctx, pack.string().c_str(), nullptr, &stats) == SAGE_OK);
    sage_pack_context_destroy(ctx);
    CHECK(fs::exists(pack));

    /* Boot with the startup script: a clean run proves load + spawn + tick. */
    uint32_t crc_a = 0u, ent_a = 0u;
    CHECK(boot(pack, "scenes/entry", "scripts/startup", 60u, &crc_a, &ent_a) == SAGE_OK);
    CHECK(ent_a >= 2u);
    CHECK(crc_a != 0u);

    /* Determinism: a second identical run matches the golden CRC32 exactly. */
    uint32_t crc_b = 0u, ent_b = 0u;
    CHECK(boot(pack, "scenes/entry", "scripts/startup", 60u, &crc_b, &ent_b) == SAGE_OK);
    CHECK(crc_b == crc_a);
    CHECK(ent_b == ent_a);

    /* Boot without a script also works (script launch is optional). */
    uint32_t crc_c = 0u, ent_c = 0u;
    CHECK(boot(pack, "scenes/entry", nullptr, 60u, &crc_c, &ent_c) == SAGE_OK);
    CHECK(ent_c == ent_a);

    /* A missing scene is a clean error, not a crash. */
    uint32_t crc_d = 0u, ent_d = 0u;
    CHECK(boot(pack, "scenes/does_not_exist", nullptr, 10u, &crc_d, &ent_d) != SAGE_OK);

#ifdef SAGE_PLAYER_TEST_WITH_WAKA
    /* W5 / Ω6 / Ω10: generate assets.digest.waka from pack entries, compile a Waka
     * startup script (SAGEWAK1), pack as SAGE_ASSET_SCRIPT (15), boot headlessly
     * through sage_player_run, and verify deterministic golden CRC32 parity. */
    if (argc >= 2) {
        std::string sage_digest;
        CHECK(read_file_str(fs::path(argv[1]), sage_digest));

        const fs::path waka_pack = work / "waka_player.sagepack";
        const fs::path digest_path = work / "assets.digest.waka";
        const fs::path index_path = work / "assets.index.json";

        SagePackContext* wctx = sage_pack_context_create(&pcfg);
        CHECK(wctx != nullptr);
        CHECK(sage_pack_add_pong_scene(wctx, "scenes/entry") == SAGE_OK);
        CHECK(sage_pack_write_waka_assets_digest(
            wctx, digest_path.string().c_str(), index_path.string().c_str()) == SAGE_OK);
        CHECK(fs::exists(digest_path) && fs::exists(index_path));

        std::string assets_digest;
        CHECK(read_file_str(digest_path, assets_digest));
        CHECK(assets_digest.find("entry") != std::string::npos);

        PlayerWakaFiles af{ "assets_mod.waka", assets_digest, sage_digest, "" };
        std::vector<uint8_t> assets_wak;
        CHECK(compile_player_waka(af, assets_wak));

        const std::string startup_waka =
            "--!strict\n"
            "local sage = require(\"@sage\")\n"
            "local Assets = require(\"@assets\")\n"
            "local M = { steps = 0 }\n"
            "@suspends\n"
            "function M:main()\n"
            "    local _scene_ref = Assets.scenes.entry\n"
            "    for i = 1, 5 do\n"
            "        M.steps += 1\n"
            "        sage.wait(0.05)\n"
            "    end\n"
            "    sage.events.post(\"waka_boot_done\", nil)\n"
            "end\n"
            "return M\n";
        PlayerWakaFiles sf{ "startup.waka", startup_waka, sage_digest, assets_digest };
        std::vector<uint8_t> startup_wak;
        CHECK(compile_player_waka(sf, startup_wak));

        CHECK(sage_pack_add_script_raw(wctx, "scripts/@assets", assets_wak.data(), assets_wak.size()) == SAGE_OK);
        CHECK(sage_pack_add_script_raw(wctx, "scripts/startup", startup_wak.data(), startup_wak.size()) == SAGE_OK);
        SagePackBuildStats wstats = {};
        CHECK(sage_pack_build(wctx, waka_pack.string().c_str(), nullptr, &wstats) == SAGE_OK);
        sage_pack_context_destroy(wctx);

        uint32_t wcrc_a = 0u, went_a = 0u;
        CHECK(boot(waka_pack, "scenes/entry", "scripts/startup", 60u, &wcrc_a, &went_a) == SAGE_OK);
        CHECK(went_a >= 2u);
        CHECK(wcrc_a != 0u);

        uint32_t wcrc_b = 0u, went_b = 0u;
        CHECK(boot(waka_pack, "scenes/entry", "scripts/startup", 60u, &wcrc_b, &went_b) == SAGE_OK);
        CHECK(wcrc_b == wcrc_a);
        CHECK(went_b == went_a);
    }
#endif

    fs::remove_all(work, ec);
    if (failures == 0) {
        std::printf("sage_player_test: all checks passed (golden CRC32 0x%08X, %u entities)\n",
                    crc_a, ent_a);
        return 0;
    }
    std::fprintf(stderr, "sage_player_test: %d check(s) failed\n", failures);
    return 1;
}
