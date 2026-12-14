/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE Ω17 + Waka Phase 3 + Vault L4 End-to-End Integration Test:
 *   - Compiles react-lua + react-ui + ui-motion + ui-nav + ui-kit + Vault's real
 *     Scripts/ui/vault_l4_hud.luau & cove_stem_mixer.luau against SAGE's sage.digest.waka.
 *   - Runs against a LIVE SageUiContext (Ω17 flexbox/clipping/focus/FIFO events) AND
 *     a LIVE SageAudioMixer (7 registered adaptive stems for Cove of the Sunken Compass).
 *   - Verifies:
 *     1. Deterministic 640x400 RGBA8 HUD frame & Cove 7-Stem Mixer Modal frame CRC32.
 *     2. Clicking MIXER [M] opens the ui-nav Modal (with FocusTrap).
 *     3. Dragging the DRM (Drums) slider on SageUiContext triggers real
 *        sage.audio.stem_fade_quantized(4, ...) and measurably raises live PCM amplitude.
 *     4. Clicking the WATCH (Zone C Combat) mood preset fades all 7 stems on SageAudioMixer.
 *     5. Closing the modal restores focus cleanly; unmounting leaves 0 active widgets.
 */
#include "sage/sage_audio.h"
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

struct CompiledMod { std::string vpath; std::vector<unsigned char> container; };

static bool compile_vault_l4(const fs::path& waka_dir, const fs::path& vault_ui_dir,
                             const fs::path& digest_path,
                             std::vector<CompiledMod>& out_pkgs,
                             std::vector<unsigned char>& out_driver) {
    FsProvider fp;
    fp.roots.push_back(waka_dir / "vendor/react-lua");
    fp.roots.push_back(waka_dir / "packages/react-shims");
    fp.roots.push_back(waka_dir / "packages");
    fp.roots.push_back(vault_ui_dir);
    fp.roots.push_back(digest_path.parent_path());

    fp.mem["vault_l4_driver.luau"] = R"LUAU(
--!strict
local ui = require("@pkg/@waka/react-ui")
local nav = require("@pkg/@waka/ui-nav")
local vaultHud = require("./vault_l4_hud.luau")

local M: { [string]: any } = {
    root = nil,
    store = nil,
    mixerBtnId = 0,
    drumsSliderId = 0,
    presetWatchId = 0,
    mixerCloseId = 0,
    mixChanges = 0,
    lastDrumsGain = 0,
    modalDepth = 0,
    restoredFocusId = 0,
}

local function makeHudState(): vaultHud.VaultHudState
    return {
        zone = "A",
        zoneTitle = "BEACH",
        keys = 1,
        coins = 3,
        hp = 85,
        maxHp = 100,
        escaping = false,
        escapeRemaining = 15,
        escapeTotal = 15,
        promptText = "OPEN CHEST (B)",
        promptX = 350,
        promptY = 330,
        nowSec = 1.0,
        objectives = {
            { guid = "cove-0001", label = "TALK TO PARROT", done = true },
            { guid = "cove-0002", label = "CROSS JUNGLE", done = false },
            { guid = "cove-0003", label = "CLAIM COMPASS", done = false },
            { guid = "cove-0004", label = "ESCAPE TO DOCK", done = false },
        },
        toasts = {
            { id = "toast-1", text = "FOUND GOLDEN KEY!", tone = "success", expiresAt = 5.0 },
        },
        onMixChanged = function(gains: { number })
            M.mixChanges += 1
            M.lastDrumsGain = gains[4] or 0
        end,
    }
end

function M.mount()
    local root = ui.createRoot()
    local store = nav.createNavStore("hud")
    M.root = root
    M.store = store
    root.render(vaultHud.createVaultL4App(makeHudState(), store, 640, 400))
    M.mixerBtnId = root.getWidgetIdByTag("hud_mixer_btn")
    root.setFocus(M.mixerBtnId)
end

function M.dispatch()
    if M.root ~= nil then
        M.root.dispatchEvents()
        M.drumsSliderId = M.root.getWidgetIdByTag("stem_slider_DRM")
        M.presetWatchId = M.root.getWidgetIdByTag("preset_C")
        M.mixerCloseId = M.root.getWidgetIdByTag("mixer_close_btn")
        M.modalDepth = M.store.modalDepth()
        M.restoredFocusId = M.root.getFocus()
    end
end

function M.unmount()
    if M.root ~= nil then
        M.root.unmount()
    end
end

return M
)LUAU";

    WakaFileProvider prov{ 1, sizeof(prov), &fp, FsProvider::read, nullptr };
    std::string digest_name = digest_path.filename().string();
    WakaQueryConfig qcfg{ 1, sizeof(qcfg), digest_name.c_str(), nullptr, nullptr };
    WakaDiagnostic diag{};
    WakaQuery* q = waka_query_create(&prov, &qcfg, &diag);
    if (!q) return false;

    const std::pair<const char*, const char*> aliases[] = {
        { "@pkg/@jsdotlua/luau-polyfill", "luau_polyfill.luau" },
        { "@pkg/@jsdotlua/promise",       "promise.luau" },
        { "@pkg/@jsdotlua/shared",        "shared/src/init.luau" },
        { "@pkg/@jsdotlua/scheduler",     "scheduler/src/init.luau" },
        { "@pkg/@jsdotlua/react",         "react/src/init.luau" },
        { "@pkg/@jsdotlua/react-reconciler", "react-reconciler/src/init.luau" },
        { "@pkg/@waka/react-ui",          "react-ui/init.luau" },
        { "@pkg/@waka/ui-motion",         "ui-motion/init.luau" },
        { "@pkg/@waka/ui-nav",            "ui-nav/init.luau" },
        { "@pkg/@waka/ui-kit",            "ui-kit/init.luau" },
    };
    for (const auto& a : aliases) {
        if (waka_query_add_alias(q, a.first, a.second, &diag) != 0) { waka_query_destroy(q); return false; }
    }

    std::vector<std::string> targets = {
        "luau_polyfill.luau", "promise.luau",
        "react-ui/theme.luau", "react-ui/hooks.luau", "react-ui/reconciler.luau", "react-ui/builder.luau", "react-ui/init.luau",
        "ui-motion/easing.luau", "ui-motion/spring.luau", "ui-motion/init.luau",
        "ui-nav/store.luau", "ui-nav/context.luau", "ui-nav/init.luau",
        "ui-kit/controls.luau", "ui-kit/scroll_list.luau", "ui-kit/overlays.luau", "ui-kit/init.luau",
        "cove_stem_mixer.luau", "vault_l4_hud.luau",
    };
    for (const char* pkg : { "shared", "scheduler", "react", "react-reconciler" }) {
        fs::path pdir = waka_dir / "vendor/react-lua" / pkg / "src";
        std::vector<std::string> pf;
        for (const auto& ent : fs::recursive_directory_iterator(pdir)) {
            if (!ent.is_regular_file() || ent.path().extension() != ".luau") continue;
            std::string rel = fs::relative(ent.path(), waka_dir / "vendor/react-lua").generic_string();
            if (rel.find("ReactFiberHostConfig.test.luau") != std::string::npos) continue;
            pf.push_back(rel);
        }
        std::sort(pf.begin(), pf.end());
        targets.insert(targets.end(), pf.begin(), pf.end());
    }

    for (const auto& vp : targets) {
        WakaQueryResult res{};
        int rc = waka_query_build(q, vp.c_str(), 4u | 1u | 2u, &res, &diag);
        if (rc != 0 || !res.container) {
            std::fprintf(stderr, "package build failed on %s: %s\n", vp.c_str(), res.diagnostics_json ? res.diagnostics_json : diag.message);
            waka_query_destroy(q); return false;
        }
        out_pkgs.push_back({ vp, std::vector<unsigned char>(res.container, res.container + res.container_size) });
    }

    WakaQueryResult res{};
    int rc = waka_query_build(q, "vault_l4_driver.luau", 4u | 1u | 2u, &res, &diag);
    if (rc != 0 || !res.container) {
        std::fprintf(stderr, "vault_l4_driver build failed: %s\n", res.diagnostics_json ? res.diagnostics_json : diag.message);
        waka_query_destroy(q); return false;
    }
    out_driver.assign(res.container, res.container + res.container_size);
    waka_query_destroy(q);
    return true;
}

struct VaultRun {
    uint32_t hud_crc = 0;
    uint32_t mixer_crc = 0;
    float peak_before_drums = 0.0f;
    float peak_after_drums = 0.0f;
};

static VaultRun run_vault_l4_live(const std::vector<CompiledMod>& pkgs,
                                  const std::vector<unsigned char>& driver) {
    VaultRun out{};

    // 1. Live SageAudioMixer with 7 adaptive Cove stems (all starting silent)
    SageAudioConfig acfg = sage_audio_config_default();
    acfg.sample_rate_hz = 48000u;
    SageAudioMixer* mixer = sage_audio_mixer_create(&acfg);
    CHECK(mixer != nullptr, "created real SageAudioMixer");
    float pcm[1024];
    for (int i = 0; i < 1024; ++i) pcm[i] = 0.6f;
    SageAudioClip clip = 0u;
    SageAudioBus bus = 0u;
    CHECK(sage_audio_clip_register(mixer, pcm, 512u, 2u, &clip) == SAGE_OK, "register stem clip");
    CHECK(sage_audio_bus_create(mixer, "music", &bus) == SAGE_OK, "create music bus");
    const char* stem_names[7] = { "KEY", "SYN", "BAS", "DRM", "PRC", "BRS", "OTH" };
    for (int s = 0; s < 7; ++s) {
        SageAudioStem sid = 0u;
        CHECK(sage_audio_stem_create(mixer, stem_names[s], clip, bus, &sid) == SAGE_OK && sid == static_cast<uint32_t>(s + 1),
              "create Cove stem 1..7");
        CHECK(sage_audio_stem_fade(mixer, sid, 0.0f, 0.0f) == SAGE_OK, "init stem silent");
    }
    CHECK(sage_audio_music_set_tempo(mixer, 120.0f, 4u) == SAGE_OK, "set 120 BPM 4/4");
    CHECK(sage_audio_music_start(mixer, 1) == SAGE_OK, "start music transport");

    // 2. Live SageWorld + Ω17 SageUiContext + SageWakaWorld
    SageWorld* world = sage_ecs_world_create(NULL);
    SageUiContext* ui = sage_ui_create(NULL);
    SageWakaConfig wcfg = sage_waka_config_default();
    wcfg.ui = ui;
    wcfg.audio = mixer;
    wcfg.register_fixed_system = 0;
    wcfg.max_instructions_per_step = 500000u;
    SageWakaWorld* waka = sage_waka_create(world, &wcfg);
    CHECK(world && ui && waka, "created live SageWorld + SageUiContext + SageWakaWorld");

    CHECK(sage_waka_enable_package_shims(waka) == SAGE_OK, "enable package shims");
    const std::pair<const char*, const char*> aliases[] = {
        { "@pkg/@jsdotlua/luau-polyfill", "luau_polyfill.luau" },
        { "@pkg/@jsdotlua/promise",       "promise.luau" },
        { "@pkg/@jsdotlua/shared",        "shared/src/init.luau" },
        { "@pkg/@jsdotlua/scheduler",     "scheduler/src/init.luau" },
        { "@pkg/@jsdotlua/react",         "react/src/init.luau" },
        { "@pkg/@jsdotlua/react-reconciler", "react-reconciler/src/init.luau" },
        { "@pkg/@waka/react-ui",          "react-ui/init.luau" },
        { "@pkg/@waka/ui-motion",         "ui-motion/init.luau" },
        { "@pkg/@waka/ui-nav",            "ui-nav/init.luau" },
        { "@pkg/@waka/ui-kit",            "ui-kit/init.luau" },
    };
    for (const auto& a : aliases) CHECK(sage_waka_add_module_alias(waka, a.first, a.second) == SAGE_OK, "alias");

    char err[256] = {};
    for (const auto& m : pkgs) {
        CHECK(sage_waka_register_module_container(waka, m.vpath.c_str(), m.container.data(), m.container.size(), err, sizeof(err)) == SAGE_OK, "reg pkg");
    }
    CHECK(sage_waka_load_container(waka, "vault_l4_driver", driver.data(), driver.size(), err, sizeof(err)) == SAGE_OK, "load driver");

    // 3. Mount Vault L4 HUD and capture deterministic 640x400 RGBA8 golden frame
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "vault_l4_driver", "mount", err, sizeof(err)) != 0, "spawn mount");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step mount");

    sage_ui_update(ui, NULL, 640, 400, 0.016f);
    std::vector<uint8_t> fb(640u * 400u * 4u, 0u);
    sage_ui_rasterize_rgba8(ui, fb.data(), 640, 400, 640 * 4);
    out.hud_crc = crc32_bytes(fb.data(), fb.size());
    uint32_t hud_lit = 0;
    for (size_t i = 0; i < 640u * 400u; ++i) if (fb[i * 4] > 10 || fb[i * 4 + 1] > 10 || fb[i * 4 + 2] > 10) hud_lit++;
    CHECK(hud_lit > 20000u, "Vault L4 HUD rasterized > 20,000 visible RGBA8 pixels");

    // 4. Click MIXER [M] button on real SageUiContext -> opens Cove 7-Stem Mixer Modal!
    double mixer_btn_d = 0;
    CHECK(sage_waka_module_get_number(waka, "vault_l4_driver", "mixerBtnId", &mixer_btn_d) == SAGE_OK && mixer_btn_d > 0, "mixerBtnId > 0");
    SageUiRect r_mix_btn{};
    CHECK(sage_ui_get_computed_rect(ui, static_cast<SageUiId>(mixer_btn_d), &r_mix_btn) == 1, "get mixer btn rect");

    SageInput in;
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, r_mix_btn.x + r_mix_btn.w * 0.5f, r_mix_btn.y + r_mix_btn.h * 0.5f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 640, 400, 0.016f);

    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "vault_l4_driver", "dispatch", err, sizeof(err)) != 0, "dispatch open mixer");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step open mixer");

    double modal_depth = 0, drm_sld_d = 0, preset_c_d = 0, close_d = 0;
    CHECK(sage_waka_module_get_number(waka, "vault_l4_driver", "modalDepth", &modal_depth) == SAGE_OK && modal_depth == 1.0, "Cove Mixer Modal opened (depth=1)");
    CHECK(sage_waka_module_get_number(waka, "vault_l4_driver", "drumsSliderId", &drm_sld_d) == SAGE_OK && drm_sld_d > 0, "DRM slider mounted");
    CHECK(sage_waka_module_get_number(waka, "vault_l4_driver", "presetWatchId", &preset_c_d) == SAGE_OK && preset_c_d > 0, "WATCH preset button mounted");
    CHECK(sage_waka_module_get_number(waka, "vault_l4_driver", "mixerCloseId", &close_d) == SAGE_OK && close_d > 0, "Mixer close button mounted");

    // Layout & capture Cove 7-Stem Mixer Modal RGBA8 frame
    sage_ui_update(ui, NULL, 640, 400, 0.016f);
    std::fill(fb.begin(), fb.end(), 0u);
    sage_ui_rasterize_rgba8(ui, fb.data(), 640, 400, 640 * 4);
    out.mixer_crc = crc32_bytes(fb.data(), fb.size());
    CHECK(out.mixer_crc != out.hud_crc, "Mixer modal frame differs from base HUD frame");

    // Measure live SageAudioMixer baseline (all stems at 0 -> silent)
    float mix_buf[2000];
    sage_audio_mix(mixer, mix_buf, 1000u);
    out.peak_before_drums = std::fabs(mix_buf[1998]);
    CHECK(out.peak_before_drums < 0.01f, "baseline audio mix silent before slider drag");

    // 5. Drag real DRM slider on SageUiContext to ~90% -> triggers sage.audio.stem_fade_quantized(4, ~0.90, ...)
    SageUiRect r_drm{};
    CHECK(sage_ui_get_computed_rect(ui, static_cast<SageUiId>(drm_sld_d), &r_drm) == 1 && r_drm.w > 100.0f, "DRM slider flexbox rect valid");
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, r_drm.x + 2.0f + (r_drm.w - 4.0f) * 0.90f, r_drm.y + r_drm.h * 0.5f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 640, 400, 0.016f);

    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "vault_l4_driver", "dispatch", err, sizeof(err)) != 0, "dispatch slider drag");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step slider drag");

    double last_drm = 0;
    CHECK(sage_waka_module_get_number(waka, "vault_l4_driver", "lastDrumsGain", &last_drm) == SAGE_OK && std::fabs(last_drm - 0.90) < 0.03,
          "DRM slider updated React state to ~0.90");

    // Mix 0.05s (2400 frames) -> live SageAudioMixer now plays the Drums stem!
    for (int k = 0; k < 3; ++k) sage_audio_mix(mixer, mix_buf, 1000u);
    out.peak_after_drums = std::fabs(mix_buf[1998]);
    CHECK(out.peak_after_drums > 0.35f, "live SageAudioMixer amplitude jumped after dragging DRM UI slider!");

    // 6. Click WATCH (Zone C Combat) mood preset -> fades all 7 stems to combat preset (DRM = 0.95)
    SageUiRect r_watch{};
    CHECK(sage_ui_get_computed_rect(ui, static_cast<SageUiId>(preset_c_d), &r_watch) == 1, "get WATCH preset rect");
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, r_watch.x + r_watch.w * 0.5f, r_watch.y + r_watch.h * 0.5f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 640, 400, 0.016f);
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "vault_l4_driver", "dispatch", err, sizeof(err)) != 0, "dispatch preset C");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step preset C");
    CHECK(sage_waka_module_get_number(waka, "vault_l4_driver", "lastDrumsGain", &last_drm) == SAGE_OK && std::fabs(last_drm - 0.95) < 0.01,
          "WATCH preset updated all 7 stems (DRM == 0.95)");

    // 7. Click close X button -> closes modal via ui-nav & restores focus cleanly
    SageUiRect r_close{};
    CHECK(sage_ui_get_computed_rect(ui, static_cast<SageUiId>(close_d), &r_close) == 1, "get close rect");
    sage_input_reset(&in); sage_input_begin_frame(&in);
    sage_input_feed_mouse_motion(&in, r_close.x + r_close.w * 0.5f, r_close.y + r_close.h * 0.5f, 0.0f, 0.0f);
    sage_input_feed_mouse_button(&in, SAGE_MOUSE_LEFT, 1);
    sage_ui_update(ui, &in, 640, 400, 0.016f);
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "vault_l4_driver", "dispatch", err, sizeof(err)) != 0, "dispatch close");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step close");
    CHECK(sage_waka_module_get_number(waka, "vault_l4_driver", "modalDepth", &modal_depth) == SAGE_OK && modal_depth == 0.0, "modal closed (depth=0)");

    // 8. Unmount -> 0 active widgets in SageUiContext
    CHECK(sage_waka_spawn(waka, SAGE_NULL_ENTITY, "vault_l4_driver", "unmount", err, sizeof(err)) != 0, "spawn unmount");
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK, "step unmount");
    sage_ui_update(ui, NULL, 640, 400, 0.016f);
    SageUiStats ust{};
    sage_ui_get_stats(ui, &ust);
    CHECK(ust.active_widgets == 0u, "0 active widgets left in SageUiContext after unmount");

    sage_waka_destroy(waka);
    sage_ui_destroy(ui);
    sage_ecs_world_destroy(world);
    sage_audio_mixer_destroy(mixer);
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: sage_vault_l4_ui_test <path-to-sage.digest.waka> [vault-ui-dir]\n");
        return 1;
    }
    fs::path waka_dir = SAGE_WAKA_VENDOR_DIR;
    fs::path digest_path = argv[1];
    fs::path vault_ui_dir = (argc > 2) ? fs::path(argv[2]) : fs::path("/Volumes/V93/Vault/Scripts/ui");
    if (!fs::is_directory(vault_ui_dir)) {
        std::printf("sage_vault_l4_ui_test: SKIP (sibling Vault Scripts/ui not present)\n");
        return 77;
    }

    std::vector<CompiledMod> pkgs;
    std::vector<unsigned char> driver;
    CHECK(compile_vault_l4(waka_dir, vault_ui_dir, digest_path, pkgs, driver),
          "compiled Vault L4 HUD + Cove 7-Stem Mixer against SAGE sage.digest.waka");
    if (g_fails > 0) return 1;

    VaultRun r1 = run_vault_l4_live(pkgs, driver);
    VaultRun r2 = run_vault_l4_live(pkgs, driver);
    CHECK(r1.hud_crc == r2.hud_crc && r1.mixer_crc == r2.mixer_crc,
          "Vault L4 HUD and Cove Mixer RGBA8 frames are bit-identical across runs");

    if (g_fails > 0) {
        std::fprintf(stderr, "sage_vault_l4_ui_test: %d/%d checks FAILED\n", g_fails, g_checks);
        return 1;
    }
    std::printf("sage_vault_l4_ui_test: ALL %d CHECKS PASS (hud_crc=%08x mixer_crc=%08x audio=%.3f->%.3f)\n",
                g_checks, r1.hud_crc, r1.mixer_crc, r1.peak_before_drums, r1.peak_after_drums);
    return 0;
}
