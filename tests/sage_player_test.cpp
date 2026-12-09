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

int main() {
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

    fs::remove_all(work, ec);
    if (failures == 0) {
        std::printf("sage_player_test: all checks passed (golden CRC32 0x%08X, %u entities)\n",
                    crc_a, ent_a);
        return 0;
    }
    std::fprintf(stderr, "sage_player_test: %d check(s) failed\n", failures);
    return 1;
}
