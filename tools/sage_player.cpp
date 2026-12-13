/* SPDX-License-Identifier: Apache-2.0 */
/*
 * sage_player — permissive standalone SAGE player CLI (S6).
 *
 * Mounts a .sagepack, loads an entry SAGEBIN1 scene, launches startup user
 * scripts and renders via the built-in software renderer. Zero editor code.
 * Desktop interactive mode uses the SDL3 platform HAL (no SDL headers leak
 * here); --headless runs a bounded golden-frame pass for CI / porting houses.
 */
#include "sage/sage_player.h"
#include "sage/sage_platform.h"
#if defined(SAGE_PLAYER_WITH_SDL3)
#include "sage/sage_platform_sdl3.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

void print_usage() {
    std::fprintf(stderr,
        "sage_player — standalone SAGE player\n"
        "Usage: sage_player --pack=<file.sagepack> [options]\n"
        "  --scene=<vpath>     entry SAGEBIN1 scene (default scenes/entry)\n"
        "  --script=<vpath>    optional startup user script\n"
        "  --entry=<fn>        script entry function (default main)\n"
        "  --width=N --height=N  render resolution (default 320x180)\n"
        "  --frames=N          stop after N frames (golden/bench mode)\n"
        "  --headless          no window; capture a golden-frame CRC32\n");
}

/* Splits a pack file path into a VFS root directory and a leaf name without
 * touching the filesystem (the stdio VFS does all I/O). */
void split_pack_path(const std::string& path, std::string* dir, std::string* name) {
    const size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) {
        *dir = ".";
        *name = path;
    } else {
        *dir = path.substr(0, slash);
        *name = path.substr(slash + 1u);
        if (dir->empty()) *dir = "/";
    }
}

} /* namespace */

int main(int argc, char** argv) {
    std::string pack_path;
    const char* scene = nullptr;
    const char* script = nullptr;
    const char* entry = nullptr;
    int width = 320, height = 180;
    uint32_t frames = 0u;
    int headless = 0;

    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--pack=", 7) == 0) pack_path = argv[i] + 7;
        else if (std::strncmp(argv[i], "--scene=", 8) == 0) scene = argv[i] + 8;
        else if (std::strncmp(argv[i], "--script=", 9) == 0) script = argv[i] + 9;
        else if (std::strncmp(argv[i], "--entry=", 8) == 0) entry = argv[i] + 8;
        else if (std::strncmp(argv[i], "--width=", 8) == 0) width = std::atoi(argv[i] + 8);
        else if (std::strncmp(argv[i], "--height=", 9) == 0) height = std::atoi(argv[i] + 9);
        else if (std::strncmp(argv[i], "--frames=", 9) == 0) frames = (uint32_t)std::atoi(argv[i] + 9);
        else if (std::strcmp(argv[i], "--headless") == 0) headless = 1;
        else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", argv[i]);
            print_usage();
            return 1;
        }
    }
    if (pack_path.empty()) {
        print_usage();
        return 1;
    }
    if (headless && frames == 0u) frames = 60u;

    std::string dir, name;
    split_pack_path(pack_path, &dir, &name);
    SageVfs* vfs = sage_vfs_stdio_create(dir.c_str(), nullptr);
    if (!vfs) {
        std::fprintf(stderr, "sage_player: cannot open VFS root '%s'\n", dir.c_str());
        return 1;
    }

    SagePlatform* platform = nullptr;
    if (headless) {
        SageHeadlessConfig hcfg = { width, height, 16666667ull };
        platform = sage_platform_headless_create(&hcfg, nullptr);
    } else {
#if defined(SAGE_PLAYER_WITH_SDL3)
        SageSdl3Config sdl = sage_platform_sdl3_config_default();
        sdl.title = "SAGE Player";
        sdl.width = width;
        sdl.height = height;
        sdl.video_mode = SAGE_SDL3_VIDEO_RENDERER;
        platform = sage_platform_sdl3_create(&sdl, nullptr);
#else
        std::fprintf(stderr, "Interactive mode is unavailable in this build; use --headless.\n");
#endif
    }
    if (!platform) {
        std::fprintf(stderr, "sage_player: failed to create platform\n");
        sage_vfs_destroy(vfs);
        return 1;
    }

    SagePlayerConfig cfg;
    std::memset(&cfg, 0, sizeof(cfg));
    cfg.vfs = vfs;
    cfg.pack_name = name.c_str();
    cfg.scene_vpath = scene;
    cfg.script_vpath = script;
    cfg.script_entry_fn = entry;
    cfg.width = width;
    cfg.height = height;
    cfg.max_frames = frames;
    uint32_t golden = 0u, entities = 0u;
    cfg.out_golden_crc32 = &golden;
    cfg.out_entity_count = &entities;

    /* sage_player_run consumes the platform; the caller still owns the VFS. */
    const SageResult result = sage_player_run(platform, &cfg);
    sage_vfs_destroy(vfs);

    if (result != SAGE_OK) {
        std::fprintf(stderr, "sage_player: run failed: %s\n", sage_ecs_result_string(result));
        return 1;
    }
    std::printf("sage_player: %u entities, golden CRC32 0x%08X\n", entities, golden);
    return 0;
}
