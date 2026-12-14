/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE Ω17 + Waka U1 End-to-End Integration & Golden RGBA8 Frame Test:
 *   - Compiles vendored react-lua + shims + waka/react-ui + u1_mission_hud.luau
 *     against SAGE's real generated sage.digest.waka.
 *   - Runs the declarative Luau Builder DSL Mission Demo HUD inside a live
 *     SageWakaWorld attached to a real Ω17 SageUiContext.
 *   - Verifies C99 flexbox computed rects, pointer click & slider drag through
 *     the zero-re-entry FIFO event pump -> React dispatchEvents -> synchronous
 *     re-render, non-zero RGBA8 rasterization, bit-identical RGBA8 CRC32 across
 *     independent runs, and 0 active widgets after unmount.
 */
#include "sage/sage_ecs.h"
#include "sage/sage_platform.h"
#include "sage/sage_ui.h"
#include "sage/sage_waka.h"
#include "waka/waka_query.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

static int g_checks = 0;
static int g_fails = 0;
#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); g_fails++; } \
} while (0)

static uint32_t crc32_bytes(const uint8_t* b, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= b[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

struct FsProvider {
    std::vector<fs::path> roots;
    std::map<std::string, std::string> mem;
    std::map<std::string, std::string> cache;
    static int read(void* u, const char* vpath, const char** bytes, size_t* length) {
        auto* self = static_cast<FsProvider*>(u);
        std::string key = vpath ? vpath : "";
        auto mit = self->mem.find(key);
        if (mit != self->mem.end()) { *bytes = mit->second.data(); *length = mit->second.size(); return 0; }
        auto cit = self->cache.find(key);
        if (cit != self->cache.end()) { *bytes = cit->second.data(); *length = cit->second.size(); return 0; }
        for (const auto& r : self->roots) {
            fs::path p = r / key;
            if (fs::is_regular_file(p)) {
                std::ifstream in(p, std::ios::binary);
                if (!in) continue;
                std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                auto [ins, _] = self->cache.emplace(key, std::move(text));
                *bytes = ins->second.data();
                *length = ins->second.size();
                return 0;
            }
        }
        return 1;
    }
};

struct CompiledMod {
    std::string vpath;
    std::vector<unsigned char> container;
};

static bool compile_stack(const fs::path& waka_dir, const fs::path& digest_path,
                          std::vector<CompiledMod>& out_pkgs,
                          std::vector<unsigned char>& out_driver) {
    FsProvider fp;
    fp.roots.push_back(waka_dir / "vendor/react-lua");
    fp.roots.push_back(waka_dir / "packages/react-shims");
    fp.roots.push_back(waka_dir / "packages");
    fp.roots.push_back(waka_dir / "examples");
    fp.roots.push_back(digest_path.parent_path());

    fp.mem["sage_hud_driver.luau"] = R"LUAU(
--!strict
local ui = require("@pkg/@waka/react-ui")
local hud = require("./u1_mission_hud.luau")

local M: { [string]: any } = {
    root = nil,
    rootId = 0,
    btnId = 0,
    togId = 0,
    sldId = 0,
    reloads = 0,
    muted = false,
    drums = 0.5,
}

local objs = {
    { guid = "0001-0001", label = "FIND KEY", done = true },
    { guid = "0001-0002", label = "REACH BEACON", done = false },
}

function M.mount()
    local root = ui.createRoot()
    M.root = root
    local props: hud.HudProps = {
        hp = 72,
        maxHp = 100,
        alert = "caution",
        objectives = objs,
        showTicker = true,
        onReload = function() M.reloads += 1 end,
        onToggleMute = function(v: boolean) M.muted = v end,
        onDrumsChange = function(v: number) M.drums = v end,
    }
    root.render(hud.createHudElement(props))
    M.rootId = root.getWidgetIdByTag("hud_root")
    M.btnId = root.getWidgetIdByTag("reload_btn")
    M.togId = root.getWidgetIdByTag("mute_toggle")
    M.sldId = root.getWidgetIdByTag("drums_slider")
end

function M.dispatch()
    M.root.dispatchEvents()
end

function M.unmount()
    M.root.unmount()
end

return M
)LUAU";

    WakaFileProvider prov{ 1, sizeof(prov), &fp, FsProvider::read, nullptr };
    std::string digest_name = digest_path.filename().string();
    WakaQueryConfig qcfg{ 1, sizeof(qcfg), digest_name.c_str(), nullptr, nullptr };
    WakaDiagnostic diag{};
    WakaQuery* q = waka_query_create(&prov, &qcfg, &diag);
    if (!q) {
        std::fprintf(stderr, "waka_query_create failed: %s\n", diag.message);
        return false;
    }

    const std::pair<const char*, const char*> aliases[] = {
        { "@pkg/@jsdotlua/luau-polyfill", "luau_polyfill.luau" },
        { "@pkg/@jsdotlua/promise",       "promise.luau" },
        { "@pkg/@jsdotlua/shared",        "shared/src/init.luau" },
        { "@pkg/@jsdotlua/scheduler",     "scheduler/src/init.luau" },
        { "@pkg/@jsdotlua/react",         "react/src/init.luau" },
        { "@pkg/@jsdotlua/react-reconciler", "react-reconciler/src/init.luau" },
        { "@pkg/@waka/react-ui",          "react-ui/init.luau" },
    };
    for (const auto& a : aliases) {
        if (waka_query_add_alias(q, a.first, a.second, &diag) != 0) {
            waka_query_destroy(q);
            return false;
        }
    }

    std::vector<std::string> targets = {
        "luau_polyfill.luau",
        "promise.luau",
        "react-ui/theme.luau",
        "react-ui/hooks.luau",
        "react-ui/reconciler.luau",
        "react-ui/builder.luau",
        "react-ui/init.luau",
        "u1_mission_hud.luau",
    };
    for (const char* pkg : { "shared", "scheduler", "react", "react-reconciler" }) {
        fs::path pdir = waka_dir / "vendor/react-lua" / pkg / "src";
        std::vector<std::string> pkg_files;
        for (const auto& ent : fs::recursive_directory_iterator(pdir)) {
            if (!ent.is_regular_file() || ent.path().extension() != ".luau") continue;
            std::string rel = fs::relative(ent.path(), waka_dir / "vendor/react-lua").generic_string();
            if (rel.find("ReactFiberHostConfig.test.luau") != std::string::npos) continue;
            pkg_files.push_back(rel);
        }
        std::sort(pkg_files.begin(), pkg_files.end());
        targets.insert(targets.end(), pkg_files.begin(), pkg_files.end());
    }

    for (const auto& vpath : targets) {
        WakaQueryResult res{};
        int rc = waka_query_build(q, vpath.c_str(), 4u | 1u | 2u, &res, &diag);
        if (rc != 0 || !res.container) {
            std::fprintf(stderr, "package build failed on %s: %s\n", vpath.c_str(), res.diagnostics_json ? res.diagnostics_json : diag.message);
            waka_query_destroy(q);
            return false;
        }
        out_pkgs.push_back({ vpath, std::vector<unsigned char>(res.container, res.container + res.container_size) });
    }

    WakaQueryResult res{};
    int rc = waka_query_build(q, "sage_hud_driver.luau", 4u | 1u | 2u, &res, &diag);
    if (rc != 0 || !res.container) {
        std::fprintf(stderr, "sage_hud_driver build failed: %s\n", res.diagnostics_json ? res.diagnostics_json : diag.message);
        waka_query_destroy(q);
        return false;
    }
    out_driver.assign(res.container, res.container + res.container_size);
    waka_query_destroy(q);
    return true;
}

struct FrameRun {
    uint32_t initial_crc = 0;
    uint32_t interacted_crc = 0;
    uint32_t lit_pixels = 0;
};

static FrameRun run_real_sage_ui_hud(const std::vector<CompiledMod>& pkgs,
                                     const std::vector<unsigned char>& driver) {
    FrameRun out{};
    SageWorld* world = sage_ecs_world_create(NULL);
    SageUiContext* ui = sage_ui_create(NULL);
    SageWakaConfig cfg = sage_waka_config_default();
    cfg.ui = ui;
    cfg.register_fixed_system = 0;
    cfg.max_instructions_per_step = 500000u;
    SageWakaWorld* waka = sage_waka_create(world, &cfg);
    CHECK(world && ui && waka, "created real SageWorld + SageUiContext + SageWakaWorld");
    if (!world || !ui || !waka) return out;

    CHECK(sage_waka_enable_package_shims(waka) == SAGE_OK, "enable package shims");
    const std::pair<const char*, const char*> aliases[] = {
        { "@pkg/@jsdotlua/luau-polyfill", "luau_polyfill.luau" },
        { "@pkg/@jsdotlua/promise",       "promise.luau" },
        { "@pkg/@jsdotlua/shared",        "shared/src/init.luau" },
        { "@pkg/@jsdotlua/scheduler",     "scheduler/src/init.luau" },
        { "@pkg/@jsdotlua/react",         "react/src/init.luau" },
        { "@pkg/@jsdotlua/react-reconciler", "react-reconciler/src/init.luau" },
        { "@pkg/@waka/react-ui",          "react-ui/init.luau" },
    };
    for (const auto& a : aliases) {
        CHECK(sage_waka_add_module_alias(waka, a.first, a.second) == SAGE_OK, "add alias");
    }

    char err[256] = {};
    for (const auto& m : pkgs) {
        CHECK(sage_waka_register_module_container(waka, m.vpath.c_str(), m.container.data(), m.container.size(), err, sizeof(err)) == SAGE_OK,
              "register package module");
    }
    CHECK(sage_waka_load_container(waka, "sage_hud_driver", driver.data(), driver.size(), err, sizeof(err)) == SAGE_OK,
          "load sage_hud_driver");

    // 1. Mount declarative Mission Demo HUD onto real Ω17 SageUiContext
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "sage_hud_driver", "mount", err, sizeof(err)) != 0, "spawn mount");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step mount");

    double root_d = 0, btn_d = 0, tog_d = 0, sld_d = 0;
    CHECK(sage_waka_module_get_number(waka, "sage_hud_driver", "rootId", &root_d) == SAGE_OK && root_d > 0, "rootId > 0");
    CHECK(sage_waka_module_get_number(waka, "sage_hud_driver", "btnId", &btn_d) == SAGE_OK && btn_d > 0, "btnId > 0");
    CHECK(sage_waka_module_get_number(waka, "sage_hud_driver", "togId", &tog_d) == SAGE_OK && tog_d > 0, "togId > 0");
    CHECK(sage_waka_module_get_number(waka, "sage_hud_driver", "sldId", &sld_d) == SAGE_OK && sld_d > 0, "sldId > 0");

    // 2. Solve C99 flexbox layout and rasterize initial HUD frame to 400x280 RGBA8
    sage_ui_update(ui, NULL, 400, 280, 0.016f);

    SageUiRect r_root{}, r_btn{}, r_tog{}, r_sld{};
    CHECK(sage_ui_get_computed_rect(ui, static_cast<SageUiId>(root_d), &r_root) == 1, "get root rect");
    CHECK(sage_ui_get_computed_rect(ui, static_cast<SageUiId>(btn_d), &r_btn) == 1, "get btn rect");
    CHECK(sage_ui_get_computed_rect(ui, static_cast<SageUiId>(tog_d), &r_tog) == 1, "get tog rect");
    CHECK(sage_ui_get_computed_rect(ui, static_cast<SageUiId>(sld_d), &r_sld) == 1, "get sld rect");

    // Verify real flexbox geometry: root at (16,16,320, FIT>150), btn+tog share controls_row width (296)
    CHECK(std::fabs(r_root.x - 16.0f) < 0.5f && std::fabs(r_root.w - 320.0f) < 0.5f && r_root.h > 150.0f,
          "flexbox FIT root panel geometry valid");
    CHECK(std::fabs(r_btn.w - 184.0f) < 1.0f && std::fabs(r_tog.w - 104.0f) < 1.0f && r_tog.x > r_btn.x + r_btn.w,
          "controls_row flex_grow button (184px) + 8px gap + 104px toggle == 296px");
    CHECK(std::fabs(r_sld.w - 296.0f) < 1.0f && r_sld.y > r_btn.y + r_btn.h,
          "drums_slider stretched across column below controls_row");

    std::vector<uint8_t> fb(400u * 280u * 4u, 0u);
    sage_ui_rasterize_rgba8(ui, fb.data(), 400, 280, 400 * 4);
    out.initial_crc = crc32_bytes(fb.data(), fb.size());
    for (size_t i = 0; i < 400u * 280u; ++i) {
        if (fb[i * 4u] > 10u || fb[i * 4u + 1u] > 10u || fb[i * 4u + 2u] > 10u) out.lit_pixels++;
    }
    CHECK(out.lit_pixels > 20000u, "HUD rasterizer produced substantial visible RGBA8 HUD");

    // 3. Real pointer click on Reload button -> sage_ui FIFO -> sage_waka_step -> React dispatchEvents!
    SageInput in;
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, r_btn.x + r_btn.w * 0.5f, r_btn.y + r_btn.h * 0.5f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 400, 280, 0.016f);

    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "sage_hud_driver", "dispatch", err, sizeof(err)) != 0, "spawn dispatch 1");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step dispatch 1");

    // 4. Real pointer drag on Drums slider to ~80%
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, r_sld.x + 2.0f + (r_sld.w - 4.0f) * 0.80f, r_sld.y + r_sld.h * 0.5f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 400, 280, 0.016f);

    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "sage_hud_driver", "dispatch", err, sizeof(err)) != 0, "spawn dispatch 2");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step dispatch 2");

    double reloads = 0.0, drums = 0.0;
    CHECK(sage_waka_module_get_number(waka, "sage_hud_driver", "reloads", &reloads) == SAGE_OK && reloads == 1.0,
          "real pointer click incremented React reloads state");
    CHECK(sage_waka_module_get_number(waka, "sage_hud_driver", "drums", &drums) == SAGE_OK && std::fabs(drums - 0.80) < 0.02,
          "real pointer slider drag updated React drums state to ~0.80");

    // Rasterize updated frame (shows "RELOAD #1" + 80% slider fill)
    sage_ui_update(ui, NULL, 400, 280, 0.016f);
    std::fill(fb.begin(), fb.end(), 0u);
    sage_ui_rasterize_rgba8(ui, fb.data(), 400, 280, 400 * 4);
    out.interacted_crc = crc32_bytes(fb.data(), fb.size());
    CHECK(out.interacted_crc != out.initial_crc, "interacted RGBA8 frame reflects updated button & slider state");

    // 5. Unmount HUD -> 0 active widgets remain in real SageUiContext
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "sage_hud_driver", "unmount", err, sizeof(err)) != 0, "spawn unmount");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step unmount");
    sage_ui_update(ui, NULL, 400, 280, 0.016f);
    SageUiStats ust{};
    sage_ui_get_stats(ui, &ust);
    CHECK(ust.active_widgets == 0u, "0 active widgets left in real SageUiContext after React unmount");

    sage_waka_destroy(waka);
    sage_ui_destroy(ui);
    sage_ecs_world_destroy(world);
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: sage_react_ui_test <path-to-sage.digest.waka>\n");
        return 1;
    }
    fs::path waka_dir = SAGE_WAKA_VENDOR_DIR;
    fs::path digest_path = argv[1];

    std::vector<CompiledMod> pkgs;
    std::vector<unsigned char> driver;
    CHECK(compile_stack(waka_dir, digest_path, pkgs, driver),
          "compiled waka/react-ui + u1_mission_hud against SAGE sage.digest.waka");
    if (g_fails > 0) return 1;

    FrameRun r1 = run_real_sage_ui_hud(pkgs, driver);
    FrameRun r2 = run_real_sage_ui_hud(pkgs, driver);

    CHECK(r1.initial_crc == r2.initial_crc && r1.interacted_crc == r2.interacted_crc,
          "real sage_ui RGBA8 golden frames are bit-identical across independent runs");

    if (g_fails > 0) {
        std::fprintf(stderr, "sage_react_ui_test: %d/%d checks FAILED\n", g_fails, g_checks);
        return 1;
    }
    std::printf("sage_react_ui_test: ALL %d CHECKS PASS (lit_px=%u initial_crc=%08x interacted_crc=%08x)\n",
                g_checks, r1.lit_pixels, r1.initial_crc, r1.interacted_crc);
    return 0;
}
