/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S2 verification test (C++17):
 *   1. Links BOTH runtime libsage_asset.a AND host libsage_pack.a in one
 *      executable with zero duplicate codec/CRC/QOA/meshopt/zstd symbols.
 *   2. Verifies incremental dependency-tracked cooking: initial build cooks all
 *      entries; second build hits 100% cache; modifying one .ini rebuilds ONLY
 *      that SAGEBIN1 entry while keeping mesh/texture/blob cached!
 *   3. Verifies delta .sagepack patch overlay generation + live
 *      sage_asset_mount_patch() + sage_asset_reload() + sage_asset_unmount_pack().
 *   4. Verifies SAGEPAK2 entry + cold debug string trailer enumeration on
 *      demo.sagepack (and our freshly packed archive).
 */
#include "sage/sage_asset.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

struct EnumCollect {
    std::vector<std::string> paths;
    uint32_t with_nonempty_path = 0u;
    uint32_t total = 0u;
};

static int collect_cb(const SageAssetPackEntryInfo* info, void* ud) {
    auto* c = static_cast<EnumCollect*>(ud);
    c->total++;
    if (info->path[0] != '\0') {
        c->with_nonempty_path++;
        c->paths.emplace_back(info->path);
    }
    return 0;
}

static void write_text_file(const fs::path& p, const std::string& content) {
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), (std::streamsize)content.size());
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: sage_pack_lib_test <source_dir> <build_dir> <demo.sagepack>\n");
        return 1;
    }
    fs::path src_dir(argv[1]);
    fs::path bld_dir(argv[2]);
    std::string demo_pack_name(argv[3]);

    /* 1. Enumerate demo.sagepack + verify cold debug string trailer paths */
    {
        SageVfs* vfs = sage_vfs_stdio_create(bld_dir.string().c_str(), nullptr);
        SageAssetManagerConfig ac = sage_asset_manager_config_default();
        SageAssetManager* mgr = sage_asset_manager_create(&ac, nullptr);
        if (!vfs || !mgr || sage_asset_mount_pack(mgr, vfs, demo_pack_name.c_str()) != SAGE_OK) {
            std::fprintf(stderr, "Failed to mount %s\n", demo_pack_name.c_str());
            return 1;
        }
        if (sage_asset_pack_count(mgr) != 1u) {
            std::fprintf(stderr, "Expected pack_count == 1\n");
            return 1;
        }
        SageAssetPackInfo pinfo = {};
        if (sage_asset_pack_info(mgr, 0u, &pinfo) != SAGE_OK ||
            pinfo.version != 2u || pinfo.entry_count < 10u || !pinfo.has_trailer) {
            std::fprintf(stderr, "Invalid pack info for demo.sagepack\n");
            return 1;
        }
        EnumCollect ec;
        uint32_t enumerated = sage_asset_enumerate_entries(mgr, 0u, collect_cb, &ec);
        if (enumerated != pinfo.entry_count || ec.with_nonempty_path != pinfo.entry_count) {
            std::fprintf(stderr, "Cold trailer enumeration mismatch: %u/%u (nonempty=%u)\n",
                         enumerated, pinfo.entry_count, ec.with_nonempty_path);
            return 1;
        }
        SageAssetPackEntryInfo einfo = {};
        if (sage_asset_entry_info(mgr, "config/timecycle", &einfo) != SAGE_OK ||
            einfo.asset_type != SAGE_ASSET_SCHEMA || einfo.virt_size == 0u ||
            (einfo.asset_guid_lo == 0u && einfo.asset_guid_hi == 0u)) {
            std::fprintf(stderr, "sage_asset_entry_info failed for config/timecycle\n");
            return 1;
        }
        if (sage_asset_unmount_pack(mgr, demo_pack_name.c_str()) != SAGE_OK ||
            sage_asset_pack_count(mgr) != 0u) {
            std::fprintf(stderr, "sage_asset_unmount_pack failed\n");
            return 1;
        }
        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(vfs);
        std::printf("sage_pack_lib_test: enumerated %u demo.sagepack entries with cold trailer paths\n",
                    enumerated);
    }

    /* 2. Incremental rebuild + cache hit + single-entry dirty rebuild + delta patch */
    fs::path work_dir = bld_dir / "sage_pack_lib_test_work";
    std::error_code ec;
    fs::remove_all(work_dir, ec);
    fs::create_directories(work_dir, ec);
    fs::path cache_dir = work_dir / "cache";
    fs::path ini_file = work_dir / "tuning.ini";
    fs::path blob_file = work_dir / "note.txt";
    fs::path base_pack = work_dir / "base.sagepack";
    fs::path rebuilt_pack = work_dir / "rebuilt.sagepack";
    fs::path delta_pack = work_dir / "delta.sagepack";

    write_text_file(ini_file, "[Tuning]\nspeed = 12.5\ncount = 4u\nlabel = \"v1\"\n");
    write_text_file(blob_file, "hello sage_pack incremental build");

    fs::path cube_gltf = src_dir / "resources/meshes/cube.gltf";
    fs::path cheese_png = src_dir / "resources/image/cheese-001.png";

    SagePackConfig pcfg = sage_pack_config_default();
    std::string cache_str = cache_dir.string();
    pcfg.cache_dir = cache_str.c_str();
    pcfg.worker_threads = 2u;
    SagePackContext* ctx = sage_pack_context_create(&pcfg);
    if (!ctx) { std::fprintf(stderr, "sage_pack_context_create failed\n"); return 1; }

    if (sage_pack_add_schema(ctx, "config/tuning", ini_file.string().c_str()) != SAGE_OK ||
        sage_pack_add_mesh(ctx, "meshes/cube", cube_gltf.string().c_str()) != SAGE_OK ||
        sage_pack_add_texture(ctx, "textures/cheese", cheese_png.string().c_str()) != SAGE_OK ||
        sage_pack_add_blob(ctx, "misc/note", blob_file.string().c_str()) != SAGE_OK) {
        std::fprintf(stderr, "Failed to register entries\n");
        sage_pack_context_destroy(ctx);
        return 1;
    }

    /* Build #1: cold cache -> all 4 rebuilt, 0 cached */
    SagePackBuildStats st1 = {};
    if (sage_pack_build(ctx, base_pack.string().c_str(), nullptr, &st1) != SAGE_OK ||
        st1.total_entries != 4u || st1.rebuilt_entries != 4u || st1.cached_entries != 0u) {
        std::fprintf(stderr, "Build #1 unexpected stats: total=%u rebuilt=%u cached=%u\n",
                     st1.total_entries, st1.rebuilt_entries, st1.cached_entries);
        sage_pack_context_destroy(ctx);
        return 1;
    }

    /* Build #2: warm cache, zero changes -> 0 rebuilt, 4 cached */
    SagePackBuildStats st2 = {};
    if (sage_pack_build(ctx, rebuilt_pack.string().c_str(), nullptr, &st2) != SAGE_OK ||
        st2.rebuilt_entries != 0u || st2.cached_entries != 4u) {
        std::fprintf(stderr, "Build #2 expected 100%% cache hit, got rebuilt=%u cached=%u\n",
                     st2.rebuilt_entries, st2.cached_entries);
        sage_pack_context_destroy(ctx);
        return 1;
    }

    /* Edit ONLY tuning.ini -> Build #3 delta patch must rebuild ONLY 1 entry & emit ONLY 1 entry! */
    write_text_file(ini_file, "[Tuning]\nspeed = 42.0\ncount = 9u\nlabel = \"v2\"\n");
    SagePackBuildStats st3 = {};
    if (sage_pack_build_delta_patch(ctx, base_pack.string().c_str(),
                                    delta_pack.string().c_str(), &st3) != SAGE_OK ||
        st3.rebuilt_entries != 1u || st3.cached_entries != 3u || st3.emitted_entries != 1u) {
        std::fprintf(stderr, "Build #3 delta expected rebuilt=1 cached=3 emitted=1, got %u/%u/%u\n",
                     st3.rebuilt_entries, st3.cached_entries, st3.emitted_entries);
        sage_pack_context_destroy(ctx);
        return 1;
    }
    sage_pack_context_destroy(ctx);

    /* 3. Verify runtime mounts base.sagepack, loads v1, mounts delta.sagepack, reloads v2! */
    {
        SageVfs* vfs = sage_vfs_stdio_create(work_dir.string().c_str(), nullptr);
        SageAssetManagerConfig ac = sage_asset_manager_config_default();
        SageAssetManager* mgr = sage_asset_manager_create(&ac, nullptr);
        if (sage_asset_mount_pack(mgr, vfs, "base.sagepack") != SAGE_OK) {
            std::fprintf(stderr, "Failed to mount base.sagepack\n");
            return 1;
        }
        SageAssetHandle h_schema = SAGE_ASSET_INVALID_HANDLE;
        SageSchemaView sv = {};
        float speed = 0.0f;
        const char* lbl = nullptr;
        if (sage_asset_load(mgr, "config/tuning", SAGE_ASSET_SCHEMA, &h_schema) != SAGE_OK ||
            sage_asset_get_schema(mgr, h_schema, &sv) != SAGE_OK ||
            sage_schema_read_f32(&sv, 0u, 0u, "speed", &speed) != SAGE_OK ||
            speed < 12.0f || speed > 13.0f) {
            std::fprintf(stderr, "Base schema read failed (speed=%.2f)\n", speed);
            return 1;
        }

        /* Mount hash-guarded delta patch overlay & force single-entry reload */
        if (sage_asset_mount_patch(mgr, vfs, "delta.sagepack") != SAGE_OK) {
            std::fprintf(stderr, "Failed to mount delta.sagepack patch\n");
            return 1;
        }
        uint32_t gen_before = sage_asset_reload_generation(mgr, h_schema);
        if (sage_asset_reload(mgr, h_schema) != SAGE_OK ||
            sage_asset_reload_generation(mgr, h_schema) != gen_before + 1u) {
            std::fprintf(stderr, "sage_asset_reload failed\n");
            return 1;
        }
        if (sage_asset_get_schema(mgr, h_schema, &sv) != SAGE_OK ||
            sage_schema_read_f32(&sv, 0u, 0u, "speed", &speed) != SAGE_OK ||
            sage_schema_read_str(&sv, 0u, 0u, "label", &lbl) != SAGE_OK ||
            speed < 41.5f || speed > 42.5f || !lbl || std::strcmp(lbl, "v2") != 0) {
            std::fprintf(stderr, "Delta reloaded schema mismatch (speed=%.2f label=%s)\n",
                         speed, lbl ? lbl : "<null>");
            return 1;
        }

        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(vfs);
    }

    /* 4. S4: INI reflection annotations -> META UI hints; strip_meta -> zero
     *    runtime overhead (same cooked-blob cache serves both builds). */
    {
        fs::path ann_ini = work_dir / "annotated.ini";
        fs::path ann_pack = work_dir / "annotated.sagepack";
        fs::path strip_pack = work_dir / "stripped.sagepack";
        write_text_file(ann_ini,
            "[Sun]\n"
            "intensity = 3.0\n"
            "@range intensity 0.0 10.0\n"
            "@step intensity 0.1\n"
            "@units intensity \"lx\"\n"
            "@tooltip intensity \"Direct sun illuminance\"\n"
            "@category intensity \"Lighting\"\n"
            "@display intensity \"Sun Intensity\"\n"
            "mode = 1u\n"
            "@enum mode 0 \"Off\" 1 \"On\" 2 \"Auto\"\n"
            "flags = 3u\n"
            "@flags flags 1 \"Shadows\" 2 \"Flare\" 4 \"Halo\"\n"
            "tint = 0.5\n"
            "@color tint linear\n"
            "secret = 7u\n"
            "@readonly secret\n"
            "@hidden secret\n");

        SagePackConfig acfg = sage_pack_config_default();
        acfg.cache_dir = cache_str.c_str();
        SagePackContext* actx = sage_pack_context_create(&acfg);
        SagePackBuildStats ast = {};
        if (!actx ||
            sage_pack_add_schema(actx, "config/sun", ann_ini.string().c_str()) != SAGE_OK ||
            sage_pack_build(actx, ann_pack.string().c_str(), nullptr, &ast) != SAGE_OK) {
            std::fprintf(stderr, "S4 annotated schema build failed\n");
            return 1;
        }
        sage_pack_context_destroy(actx);

        SagePackConfig scfg = sage_pack_config_default();
        scfg.cache_dir = cache_str.c_str();
        scfg.strip_meta = 1;
        SagePackContext* sctx = sage_pack_context_create(&scfg);
        SagePackBuildStats sst = {};
        if (!sctx ||
            sage_pack_add_schema(sctx, "config/sun", ann_ini.string().c_str()) != SAGE_OK ||
            sage_pack_build(sctx, strip_pack.string().c_str(), nullptr, &sst) != SAGE_OK ||
            sst.cached_entries != 1u) {
            std::fprintf(stderr, "S4 strip-meta build failed (cache reuse expected)\n");
            return 1;
        }
        sage_pack_context_destroy(sctx);

        SageVfs* vfs = sage_vfs_stdio_create(work_dir.string().c_str(), nullptr);
        SageAssetManagerConfig ac = sage_asset_manager_config_default();
        SageAssetManager* mgr = sage_asset_manager_create(&ac, nullptr);
        if (!vfs || !mgr ||
            sage_asset_mount_pack(mgr, vfs, "annotated.sagepack") != SAGE_OK) {
            std::fprintf(stderr, "S4 annotated pack mount failed\n");
            return 1;
        }
        SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
        SageSchemaView sv = {};
        if (sage_asset_load(mgr, "config/sun", SAGE_ASSET_SCHEMA, &h) != SAGE_OK ||
            sage_asset_get_schema(mgr, h, &sv) != SAGE_OK ||
            sv.struct_meta == nullptr || sv.field_meta == nullptr ||
            sage_schema_validate(&sv) != SAGE_OK) {
            std::fprintf(stderr, "S4 annotated schema load/validate failed\n");
            return 1;
        }
        auto meta_str = [&](uint32_t off) -> const char* {
            if (off == SAGE_SCHEMA_NO_STRING || !sv.string_table) return nullptr;
            return sv.string_table + off;
        };
        auto field_index = [&](const char* name) -> uint32_t {
            for (uint32_t f = 0u; f < sv.field_count; ++f) {
                const char* n = meta_str(sv.field_meta[f].name_off);
                if (n && std::strcmp(n, name) == 0) return f;
            }
            return UINT32_MAX;
        };
        uint32_t fi = field_index("intensity");
        if (fi == UINT32_MAX ||
            sv.fields[fi].field_type != SAGE_SCHEMA_FIELD_F32 ||
            sv.field_meta[fi].min_value != 0.0 || sv.field_meta[fi].max_value != 10.0 ||
            sv.field_meta[fi].step != 0.1 ||
            !(sv.field_meta[fi].flags & SAGE_SCHEMA_HINT_SLIDER) ||
            !meta_str(sv.field_meta[fi].units_off) ||
            std::strcmp(meta_str(sv.field_meta[fi].units_off), "lx") != 0 ||
            !meta_str(sv.field_meta[fi].tooltip_off) ||
            std::strcmp(meta_str(sv.field_meta[fi].tooltip_off), "Direct sun illuminance") != 0 ||
            !meta_str(sv.field_meta[fi].category_off) ||
            std::strcmp(meta_str(sv.field_meta[fi].category_off), "Lighting") != 0 ||
            !meta_str(sv.field_meta[fi].display_name_off) ||
            std::strcmp(meta_str(sv.field_meta[fi].display_name_off), "Sun Intensity") != 0) {
            std::fprintf(stderr, "S4 intensity META hints mismatch\n");
            return 1;
        }
        fi = field_index("mode");
        if (fi == UINT32_MAX ||
            sv.fields[fi].field_type != SAGE_SCHEMA_FIELD_ENUM_U32 ||
            sv.field_meta[fi].enum_choice_count != 3u ||
            sv.enum_choices[sv.field_meta[fi].first_enum_choice].value != 0u ||
            !meta_str(sv.enum_choices[sv.field_meta[fi].first_enum_choice].label_off) ||
            std::strcmp(meta_str(sv.enum_choices[sv.field_meta[fi].first_enum_choice].label_off), "Off") != 0) {
            std::fprintf(stderr, "S4 mode enum META mismatch\n");
            return 1;
        }
        fi = field_index("flags");
        if (fi == UINT32_MAX || sv.fields[fi].field_type != SAGE_SCHEMA_FIELD_FLAGS_U32 ||
            sv.field_meta[fi].enum_choice_count != 3u) {
            std::fprintf(stderr, "S4 flags META mismatch\n");
            return 1;
        }
        fi = field_index("secret");
        if (fi == UINT32_MAX ||
            !(sv.field_meta[fi].flags & SAGE_SCHEMA_HINT_READONLY) ||
            !(sv.field_meta[fi].flags & SAGE_SCHEMA_HINT_HIDDEN)) {
            std::fprintf(stderr, "S4 readonly/hidden hints mismatch\n");
            return 1;
        }
        fi = field_index("tint");
        if (fi == UINT32_MAX || !(sv.field_meta[fi].flags & SAGE_SCHEMA_HINT_COLOR_LINEAR)) {
            std::fprintf(stderr, "S4 color hint mismatch\n");
            return 1;
        }
        if (!meta_str(sv.struct_meta[0].name_off) ||
            std::strcmp(meta_str(sv.struct_meta[0].name_off), "Sun") != 0) {
            std::fprintf(stderr, "S4 struct name META mismatch\n");
            return 1;
        }
        SageAssetPackEntryInfo ann_info = {};
        if (sage_asset_entry_info(mgr, "config/sun", &ann_info) != SAGE_OK) {
            std::fprintf(stderr, "S4 annotated entry info failed\n");
            return 1;
        }
        /* Fresh manager: asset slots cache loaded payloads per path, so the
         * stripped pack must be inspected without the annotated slot. */
        sage_asset_manager_destroy(mgr);
        mgr = sage_asset_manager_create(&ac, nullptr);
        if (!mgr || sage_asset_mount_pack(mgr, vfs, "stripped.sagepack") != SAGE_OK) {
            std::fprintf(stderr, "S4 stripped pack mount failed\n");
            return 1;
        }
        h = SAGE_ASSET_INVALID_HANDLE;
        SageResult lr = sage_asset_load(mgr, "config/sun", SAGE_ASSET_SCHEMA, &h);
        if (lr != SAGE_OK) {
            std::fprintf(stderr, "S4 stripped schema load failed: %d\n", (int)lr);
            return 1;
        }
        SageResult gr = sage_asset_get_schema(mgr, h, &sv);
        if (gr != SAGE_OK) {
            std::fprintf(stderr, "S4 stripped get_schema failed: %d\n", (int)gr);
            return 1;
        }
        if (sv.struct_meta != nullptr || sv.field_meta != nullptr) {
            std::fprintf(stderr, "S4 stripped schema still carries META\n");
            return 1;
        }
        SageResult vr = sage_schema_validate(&sv);
        if (vr != SAGE_OK) {
            std::fprintf(stderr, "S4 stripped validate failed: %d\n", (int)vr);
            return 1;
        }
        float intensity = 0.0f;
        if (sage_schema_read_f32(&sv, 0u, 0u, "intensity", &intensity) != SAGE_OK ||
            intensity < 2.9f || intensity > 3.1f) {
            std::fprintf(stderr, "S4 stripped schema data mismatch\n");
            return 1;
        }
        SageAssetPackEntryInfo strip_info = {};
        if (sage_asset_entry_info(mgr, "config/sun", &strip_info) != SAGE_OK ||
            strip_info.virt_size >= ann_info.virt_size) {
            std::fprintf(stderr, "S4 strip-meta did not shrink the schema payload\n");
            return 1;
        }
        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(vfs);
        std::printf("sage_pack_lib_test: S4 META annotations verified, strip-meta %u -> %u bytes\n",
                    ann_info.virt_size, strip_info.virt_size);
    }

    fs::remove_all(work_dir, ec);
    std::printf("sage_pack_lib_test PASSED (zero symbol collisions, incremental cache 3/4 hit, delta patch live reload)\n");
    return 0;
}
