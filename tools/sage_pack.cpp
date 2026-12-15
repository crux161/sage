/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE Offline Asset Compiler CLI (thin wrapper over libsage_pack).
 *
 * Host-only tool (never linked into runtime or KUMO targets).
 */
#include "sage/sage_pack.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

static void cli_diag_callback(SagePackLogSeverity sev,
                              const char* file,
                              uint32_t line,
                              const char* msg,
                              void* ud) {
    (void)ud;
    if (sev == SAGE_PACK_LOG_ERROR) {
        if (file && file[0]) {
            if (line > 0u) std::fprintf(stderr, "sage_pack: %s:%u: error: %s\n", file, line, msg);
            else std::fprintf(stderr, "sage_pack: %s: error: %s\n", file, msg);
        } else {
            std::fprintf(stderr, "sage_pack: error: %s\n", msg);
        }
    } else if (sev == SAGE_PACK_LOG_WARN) {
        std::fprintf(stderr, "sage_pack: warning: %s\n", msg);
    } else if (sev == SAGE_PACK_LOG_INFO) {
        if (file && file[0]) std::printf("sage_pack: %s: %s\n", file, msg);
        else std::printf("sage_pack: %s\n", msg);
    }
}

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--validate") == 0) {
        if (sage_pack_validate(argv[2]) == SAGE_OK) return 0;
        std::fprintf(stderr, "sage_pack: invalid cooked SAGEPAK2 archive: %s\n", argv[2]);
        return 1;
    }
    if (argc == 3 && std::strcmp(argv[1], "--budget") == 0) {
        SagePackBudgetReport rep = {};
        if (sage_pack_audit_budget(argv[2], &rep) != SAGE_OK) {
            std::fprintf(stderr, "sage_pack --budget: '%s' is not a valid SAGEPAK2 archive\n", argv[2]);
            return 1;
        }
        const uint64_t kumo_budget = 128ull * 1024ull * 1024ull;
        std::printf("SAGE Texture Budget Report (%s): %u textures (%u nested subpacks), KUMO ceiling = 128.0 MiB\n",
                    argv[2], rep.texture_count, rep.subpack_count);
        for (uint32_t b = 0u; b < 4u; ++b) {
            std::printf("  mip_bias=%u: ASTC4x4=%8llu B (%.3f%% of 128MiB) | BC7=%8llu B | RGBA=%8llu B\n",
                        b,
                        (unsigned long long)rep.astc_bytes[b],
                        100.0 * (double)rep.astc_bytes[b] / (double)kumo_budget,
                        (unsigned long long)rep.bc7_bytes[b],
                        (unsigned long long)rep.rgba_bytes[b]);
        }
        std::printf("  Materials: %u SAGEMTL1 pack(s), %u records (%llu B) | BSDF LUTs: %u (%llu B RGBA16F) | IBL: %u (%llu B)\n",
                    rep.material_asset_count,
                    rep.material_record_count,
                    (unsigned long long)rep.material_bytes,
                    rep.lut_count,
                    (unsigned long long)rep.lut_bytes,
                    rep.ibl_count,
                    (unsigned long long)rep.ibl_bytes);
        return 0;
    }

    SagePackConfig cfg = sage_pack_config_default();
    cfg.diag_fn = cli_diag_callback;

    std::string output_path;
    std::string patch_base_path;
    std::string cache_dir;
    std::string glslc_path;
    bool delta_only = false;

    /* Pre-scan global config flags before creating context. */
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-trailer") == 0) {
            cfg.write_debug_trailer = 0;
        } else if (std::strcmp(argv[i], "--strip-meta") == 0) {
            cfg.strip_meta = 1;
        } else if (std::strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            cache_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--glslc") == 0 && i + 1 < argc) {
            glslc_path = argv[++i];
        } else if (std::strcmp(argv[i], "--jobs") == 0 && i + 1 < argc) {
            cfg.worker_threads = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--delta-patch") == 0) {
            delta_only = true;
        }
    }
    if (!cache_dir.empty()) cfg.cache_dir = cache_dir.c_str();
    if (!glslc_path.empty()) cfg.glslc_path = glslc_path.c_str();

    SagePackContext* ctx = sage_pack_context_create(&cfg);
    if (!ctx) {
        std::fprintf(stderr, "sage_pack: failed to create pack context\n");
        return 1;
    }

    bool ok = true;
    for (int i = 1; i < argc && ok; ++i) {
        if (std::strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            output_path = argv[++i];
        } else if (std::strcmp(argv[i], "--patch-base") == 0 && i + 1 < argc) {
            patch_base_path = argv[++i];
        } else if (std::strcmp(argv[i], "--no-trailer") == 0 ||
                   std::strcmp(argv[i], "--strip-meta") == 0 ||
                   std::strcmp(argv[i], "--delta-patch") == 0) {
            /* handled in pre-scan */
        } else if ((std::strcmp(argv[i], "--cache-dir") == 0 ||
                    std::strcmp(argv[i], "--glslc") == 0 ||
                    std::strcmp(argv[i], "--jobs") == 0) && i + 1 < argc) {
            ++i; /* handled in pre-scan */
        } else if (std::strcmp(argv[i], "--cooked") == 0 && i + 1 < argc) {
            ok = sage_pack_add_cooked(ctx, argv[++i]) == SAGE_OK;
        } else if (std::strcmp(argv[i], "--cooked-list") == 0 && i + 1 < argc) {
            std::ifstream list(argv[++i]);
            ok = list.is_open();
            std::string path;
            while (ok && std::getline(list, path)) {
                if (!path.empty() && path.back() == '\r') path.pop_back();
                ok = !path.empty() && sage_pack_add_cooked(ctx, path.c_str()) == SAGE_OK;
            }
        } else if (std::strcmp(argv[i], "--asset-id") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            std::string hex = argv[++i];
            ok = hex.size() == 32u && hex.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
            if (ok) {
                uint64_t hi = std::strtoull(hex.substr(0u, 16u).c_str(), nullptr, 16);
                uint64_t lo = std::strtoull(hex.substr(16u).c_str(), nullptr, 16);
                ok = sage_pack_set_asset_guid(ctx, vp, lo, hi) == SAGE_OK;
            }
        } else if (std::strcmp(argv[i], "--mesh-units") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            char* end = nullptr;
            float scale = std::strtof(argv[++i], &end);
            ok = end && !*end && sage_pack_set_mesh_units(ctx, vp, scale) == SAGE_OK;
        } else if ((std::strcmp(argv[i], "--shader") == 0 || std::strcmp(argv[i], "--shader-binary") == 0) && i + 5 < argc) {
            bool binary = std::strcmp(argv[i], "--shader-binary") == 0;
            const char* vp = argv[++i];
            const char* st = argv[++i];
            const char* g4 = argv[++i];
            const char* g3 = argv[++i];
            const char* e3 = argv[++i];
            ok = ((binary ? sage_pack_add_shader_binary : sage_pack_add_shader)(ctx, vp, st, g4, g3, e3) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--scene") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* src = argv[++i];
            ok = sage_pack_add_scene(ctx, vp, src) == SAGE_OK;
        } else if (std::strcmp(argv[i], "--texture") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* img = argv[++i];
            ok = (sage_pack_add_texture(ctx, vp, img) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--mesh") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* gltf = argv[++i];
            ok = (sage_pack_add_mesh(ctx, vp, gltf) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--collider-mesh") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* src = argv[++i];
            ok = (sage_pack_add_collider_mesh(ctx, vp, src) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--collider-hull") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* src = argv[++i];
            ok = (sage_pack_add_collider_hull(ctx, vp, src) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--collider-dynamic") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* src = argv[++i];
            uint32_t max_hulls = 16u;
            if (i + 1 < argc && std::strncmp(argv[i + 1], "--", 2) != 0) {
                char* endp = nullptr;
                unsigned long val = std::strtoul(argv[i + 1], &endp, 10);
                if (endp && *endp == '\0' && val > 0ul) {
                    max_hulls = (uint32_t)val;
                    ++i;
                }
            }
            ok = (sage_pack_add_collider_dynamic(ctx, vp, src, max_hulls) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--audio-bank") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            std::vector<std::string> names, paths;
            while (i + 1 < argc && std::strncmp(argv[i + 1], "--", 2) != 0) {
                std::string spec = argv[++i];
                size_t eq = spec.find('=');
                if (eq == std::string::npos) {
                    std::fprintf(stderr, "sage_pack: --audio-bank item must be name=path.wav\n");
                    ok = false;
                    break;
                }
                names.push_back(spec.substr(0u, eq));
                paths.push_back(spec.substr(eq + 1u));
            }
            if (ok) {
                std::vector<SagePackAudioItem> items(names.size());
                for (size_t k = 0u; k < names.size(); ++k) {
                    items[k].name = names[k].c_str();
                    items[k].file_path = paths[k].c_str();
                }
                ok = (!items.empty() &&
                      sage_pack_add_audio_bank(ctx, vp, items.data(), (uint32_t)items.size()) == SAGE_OK);
            }
        } else if (std::strcmp(argv[i], "--schema") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* ini = argv[++i];
            ok = (sage_pack_add_schema(ctx, vp, ini) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--volume") == 0 && i + 2 < argc) {
            const char* vp=argv[++i];const char* fp=argv[++i];
            ok=sage_pack_add_volume(ctx,vp,fp)==SAGE_OK;
        } else if (std::strcmp(argv[i], "--script") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* fp = argv[++i];
            ok = (sage_pack_add_script(ctx, vp, fp) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--blob") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* fp = argv[++i];
            ok = (sage_pack_add_blob(ctx, vp, fp) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--pong-scene") == 0 && i + 1 < argc) {
            const char* vp = argv[++i];
            ok = (sage_pack_add_pong_scene(ctx, vp) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--subpack") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* sp = argv[++i];
            ok = (sage_pack_add_subpack(ctx, vp, sp) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--material") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* src = argv[++i];
            ok = (sage_pack_add_material(ctx, vp, src) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--bsdf-lut") == 0 && i + 1 < argc) {
            const char* vp = argv[++i];
            ok = (sage_pack_add_bsdf_lut(ctx, vp) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--sss-lut") == 0 && i + 1 < argc) {
            const char* vp = argv[++i];
            ok = (sage_pack_add_sss_lut(ctx, vp) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--s2l") == 0 && i + 3 < argc) {
            const char* vp = argv[++i];
            const char* st = argv[++i];
            const char* src = argv[++i];
            const char* defs = "";
            if (i + 1 < argc && std::strncmp(argv[i + 1], "--", 2) != 0) {
                defs = argv[++i];
            }
            ok = (sage_pack_add_s2l_shader(ctx, vp, st, src, defs) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--ibl") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* src = argv[++i];
            ok = (sage_pack_add_ibl(ctx, vp, src) == SAGE_OK);
        } else if (std::strcmp(argv[i], "--probe") == 0 && i + 2 < argc) {
            const char* vp = argv[++i];
            const char* src = argv[++i];
            ok = (sage_pack_add_probe(ctx, vp, src) == SAGE_OK);
        } else {
            std::fprintf(stderr, "sage_pack: unknown or incomplete arg '%s'\n", argv[i]);
            ok = false;
        }
    }

    if (!ok || output_path.empty()) {
        sage_pack_context_destroy(ctx);
        if (output_path.empty()) {
            std::fprintf(stderr,
                "Usage: sage_pack --output <out.sagepack> [--cache-dir <dir>] [--glslc <path>] [--jobs <N>] "
                "[--shader|--shader-binary|--s2l|--texture|--mesh|--collider-mesh|--collider-hull|--collider-dynamic|--audio-bank|--schema|--material|--bsdf-lut|--ibl|--probe|--volume|--blob|--pong-scene|--subpack|--patch-base|--delta-patch|--budget] [--strip-meta] "
                "[--script <vpath> <file.wak>] [--cooked <pack>|--cooked-list <file>] [--asset-id <vpath> <32hex>] [--mesh-units <vpath> <scale>]\n");
        }
        return 1;
    }

    SagePackBuildStats st = {};
    SageResult res = delta_only
                         ? sage_pack_build_delta_patch(ctx, patch_base_path.c_str(), output_path.c_str(), &st)
                         : sage_pack_build(ctx, output_path.c_str(),
                                           patch_base_path.empty() ? nullptr : patch_base_path.c_str(), &st);
    sage_pack_context_destroy(ctx);
    if (res != SAGE_OK) return 1;

    double ratio = st.raw_payload_bytes
                       ? (100.0 * (double)st.compressed_payload_bytes / (double)st.raw_payload_bytes)
                       : 100.0;
    std::printf("sage_pack [SAGEPAK2]: wrote '%s' (%u assets [%u rebuilt, %u cached], %u chunks, %llu -> %llu B payload, %.1f%%, %llu B file)\n",
                output_path.c_str(),
                st.emitted_entries,
                st.rebuilt_entries,
                st.cached_entries,
                st.chunk_count,
                (unsigned long long)st.raw_payload_bytes,
                (unsigned long long)st.compressed_payload_bytes,
                ratio,
                (unsigned long long)st.output_file_bytes);
    return 0;
}
