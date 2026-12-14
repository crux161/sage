/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE Incremental Offline Asset Compiler & SAGEPAK2 Builder (libsage_pack).
 *
 * Host-only C++17 implementation behind pure C99 include/sage/sage_pack.h.
 * Safely links alongside runtime libsage_asset.a with zero duplicate symbols.
 */
#include "sage/sage_pack.h"
#include "sage/sage_volume.h"
#include "sage/sage_asset.h"
#include "sage/sage_bistro_format.h"
#include "sage/sage_ecs.h"
#include "sage/sage_material.h"
#include "sage/sage_phys.h"
#include "sage/sage_probe.h"
#include "sage/sage_guid.h"
#include "waka/waka_assets.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#define XXH_INLINE_ALL
#include "xxhash.h"

#include "lz4.h"
#include "lz4hc.h"
#include "meshoptimizer.h"

#define QOA_NO_STDIO
#include "qoa.h"

/* Broadened offline image decoding: PNG, JPEG, TGA, BMP, HDR, etc. */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_FAILURE_STRINGS
#include "stb_image.h"

#define CGLTF_IMPLEMENTATION
#include "cgltf.h"

#include "miniaudio.h"
#include "astcenc.h"
#include "bc7enc.h"

extern "C" {
size_t sage_zstd_host_compress_bound(size_t src_size);
size_t sage_zstd_host_compress(void* dst, size_t dst_cap,
                               const void* src, size_t src_size,
                               int level);
size_t sage_zstd_host_decompress(void* dst, size_t dst_cap,
                                 const void* src, size_t src_size);
unsigned sage_zstd_host_is_error(size_t code);
}

namespace fs = std::filesystem;

namespace {

enum class EntryKind {
    Shader,
    ShaderBinary, /* M34: SPIR-V compiled by a bounded host worker. */
    Cooked,       /* M34: validated derived artifact, no importer execution. */
    Texture,
    Mesh,
    ColliderMesh,
    ColliderHull,
    ColliderDynamic,
    AudioBank,
    Schema,
    Blob,
    Volume,
    PongScene,
    Subpack,
    Material,
    BsdfLut,
    SssLut,
    S2lShader,
    Ibl,
    MeshRaw,      /* S7: raw SageMeshVertex buffers from libsage_author */
    TextureRaw,   /* S7: raw RGBA8 pixels from libsage_author */
    Probe,        /* M24: SAGEPRB1 irradiance probe volume baked from a scene spec */
    SchemaRaw,    /* S2: pre-built SAGEBIN1 blob from host bakers */
    Script,       /* W5: compiled SAGEWAK1 container file -> SAGE_ASSET_SCRIPT (15) */
    ScriptRaw     /* W5: raw compiled SAGEWAK1 container bytes -> SAGE_ASSET_SCRIPT (15) */
};

struct RegisteredEntry {
    EntryKind kind = EntryKind::Blob;
    std::string vpath;
    SageAssetType type = SAGE_ASSET_BLOB;
    SagePackCompression preferred_codec = SAGE_PACK_COMP_ZSTD;
    bool phys_raw_no_compress = false;

    SageGuid guid{}; /* Zero means legacy vpath-derived identity. */
    float units_to_meters = 1.0f;
    std::vector<uint8_t> raw_phys;

    /* Kind-specific inputs */
    std::string stage;
    std::string src_a;
    std::string src_b;
    std::string src_c;
    uint32_t max_hulls = 16u;
    std::vector<std::pair<std::string, std::string>> audio_items;

    /* S7 raw-data inputs (MeshRaw / TextureRaw): edited source from
     * libsage_author; LOD generation + compression stay here in sage_pack. */
    std::vector<SageMeshVertex> raw_verts;
    std::vector<uint32_t> raw_indices;
    uint32_t raw_max_lods = 2u;
    std::vector<uint8_t> raw_rgba8;
    uint32_t raw_width = 0u;
    uint32_t raw_height = 0u;
    std::vector<uint8_t> raw_schema;
};

struct CookedEntry {
    std::string vpath;
    uint64_t path_hash = 0u;
    SageAssetType type = SAGE_ASSET_BLOB;
    SagePackCompression preferred_codec = SAGE_PACK_COMP_ZSTD;
    bool phys_raw_no_compress = false;
    bool from_cache = false;
    std::vector<uint8_t> virt;
    std::vector<uint8_t> phys;
    uint64_t content_xxh64 = 0u;
    uint64_t base_xxh64 = 0u;
    SageGuid guid{};
};

static uint64_t pack_xxh64(const void* data, size_t size) {
    return (uint64_t)XXH64(data ? data : "", size, 0u);
}

static uint64_t pack_xxh64_str(const std::string& s) {
    return pack_xxh64(s.data(), s.size());
}

static uint32_t pack_xxh32(const void* data, size_t size) {
    return (uint32_t)XXH32(data ? data : "", size, 0u);
}

static uint64_t compute_content_hash(const std::vector<uint8_t>& virt,
                                     const std::vector<uint8_t>& phys) {
    XXH64_state_t* st = XXH64_createState();
    XXH64_reset(st, 0u);
    if (!virt.empty()) XXH64_update(st, virt.data(), virt.size());
    if (!phys.empty()) XXH64_update(st, phys.data(), phys.size());
    uint64_t h = (uint64_t)XXH64_digest(st);
    XXH64_freeState(st);
    return h;
}

static bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    if (sz < 0) { std::fclose(f); return false; }
    std::fseek(f, 0, SEEK_SET);
    out.resize((size_t)sz);
    if (sz > 0 && std::fread(out.data(), 1, (size_t)sz, f) != (size_t)sz) {
        std::fclose(f);
        return false;
    }
    std::fclose(f);
    return true;
}

static void append_bytes(std::vector<uint8_t>& dst, const void* src, size_t n) {
    if (n == 0u) return;
    size_t old = dst.size();
    dst.resize(old + n);
    std::memcpy(dst.data() + old, src, n);
}

static void pad_align(std::vector<uint8_t>& buf, size_t align) {
    size_t rem = buf.size() % align;
    if (rem != 0u) buf.resize(buf.size() + (align - rem), 0u);
}

static std::string normalize_vpath(const char* in_cstr) {
    if (!in_cstr) return {};
    std::string in(in_cstr);
    size_t pos = 0u;
    while (pos < in.size() &&
           (in[pos] == '/' || (in[pos] == '.' && pos + 1u < in.size() && in[pos + 1u] == '/'))) {
        pos += (in[pos] == '/') ? 1u : 2u;
    }
    return in.substr(pos);
}

static std::string trim_str(const std::string& s) {
    size_t a = 0u, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r' || s[b - 1u] == '\n')) --b;
    return s.substr(a, b - a);
}

struct PackDiagSink {
    SagePackDiagFn fn = nullptr;
    void* ud = nullptr;
    std::mutex* mtx = nullptr;

    void emit(SagePackLogSeverity sev, const char* file, uint32_t line, const char* fmt, ...) const {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (fn) {
            if (mtx) {
                std::lock_guard<std::mutex> lk(*mtx);
                fn(sev, file ? file : "", line, buf, ud);
            } else {
                fn(sev, file ? file : "", line, buf, ud);
            }
        } else if (sev == SAGE_PACK_LOG_ERROR) {
            std::fprintf(stderr, "sage_pack: %s\n", buf);
        }
    }
};

/* =========================================================================
 * Dependency Discovery & Incremental Binary Cache
 * =========================================================================*/
static void collect_shader_includes(const std::string& path,
                                    std::set<std::string>& visited,
                                    std::vector<std::string>& out_deps) {
    if (path.empty() || path == "-" || !visited.insert(path).second) return;
    out_deps.push_back(path);

    std::vector<uint8_t> raw;
    if (!read_file_bytes(path, raw)) return;
    std::string text((const char*)raw.data(), raw.size());
    fs::path base_dir = fs::path(path).parent_path();

    size_t pos = 0u;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = trim_str(nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos));
        pos = (nl == std::string::npos) ? text.size() : (nl + 1u);
        if (line.rfind("#include", 0) == 0) {
            size_t q0 = line.find('"');
            size_t q1 = (q0 != std::string::npos) ? line.find('"', q0 + 1u) : std::string::npos;
            if (q0 != std::string::npos && q1 != std::string::npos && q1 > q0 + 1u) {
                std::string inc = line.substr(q0 + 1u, q1 - q0 - 1u);
                fs::path resolved = base_dir / inc;
                collect_shader_includes(resolved.string(), visited, out_deps);
            }
        }
    }
}

static void collect_gltf_deps(const std::string& gltf_path, std::vector<std::string>& out_deps) {
    out_deps.push_back(gltf_path);
    cgltf_options opts = {};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&opts, gltf_path.c_str(), &data) != cgltf_result_success || !data) {
        return;
    }
    fs::path base_dir = fs::path(gltf_path).parent_path();
    for (cgltf_size i = 0; i < data->buffers_count; ++i) {
        if (data->buffers[i].uri && std::strncmp(data->buffers[i].uri, "data:", 5) != 0) {
            out_deps.push_back((base_dir / data->buffers[i].uri).string());
        }
    }
    for (cgltf_size i = 0; i < data->images_count; ++i) {
        if (data->images[i].uri && std::strncmp(data->images[i].uri, "data:", 5) != 0) {
            out_deps.push_back((base_dir / data->images[i].uri).string());
        }
    }
    cgltf_free(data);
}

static bool probe_spec_scene_paths(const std::string& spec_path,
                                   std::vector<std::string>& out_paths) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(spec_path, raw)) return false;
    std::string text((const char*)raw.data(), raw.size());
    fs::path base = fs::path(spec_path).parent_path();
    size_t start = 0u;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        std::string line = (end == std::string::npos) ? text.substr(start)
                                                      : text.substr(start, end - start);
        if (end == std::string::npos) start = text.size() + 1u;
        else start = end + 1u;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0u, eq);
        std::string val = line.substr(eq + 1u);
        auto trim = [](std::string& v) {
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\r')) v.erase(v.begin());
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) v.pop_back();
        };
        trim(key);
        trim(val);
        for (auto& c : key) c = (char)std::tolower((unsigned char)c);
        if ((key == "scene" || key == "mesh" || key == "source") && !val.empty()) {
            fs::path p = val;
            if (p.is_relative()) p = base / p;
            out_paths.push_back(p.string());
        }
    }
    return true;
}

static void collect_probe_deps(const std::string& spec_path, std::vector<std::string>& out_deps) {
    out_deps.push_back(spec_path);
    std::vector<std::string> scenes;
    if (!probe_spec_scene_paths(spec_path, scenes)) return;
    for (const auto& scene : scenes) {
        std::string ext = fs::path(scene).extension().string();
        for (auto& c : ext) c = (char)std::tolower((unsigned char)c);
        if (ext == ".gltf" || ext == ".glb") collect_gltf_deps(scene, out_deps);
        else out_deps.push_back(scene);
    }
}

static uint64_t compute_entry_fingerprint(const RegisteredEntry& e, const std::string& glslc_path) {
    std::vector<std::string> deps;
    std::set<std::string> visited;

    switch (e.kind) {
        case EntryKind::ShaderBinary:
            deps.push_back(e.src_a);
            deps.push_back(e.src_b);
            deps.push_back(e.src_c);
            break;
        case EntryKind::Cooked:
            break;
        case EntryKind::Shader:
            collect_shader_includes(e.src_a, visited, deps);
            collect_shader_includes(e.src_b, visited, deps);
            collect_shader_includes(e.src_c, visited, deps);
            break;
        case EntryKind::S2lShader:
            collect_shader_includes(e.src_a, visited, deps);
            break;
        case EntryKind::Ibl:
            if (e.src_a.rfind("procedural:", 0) != 0) deps.push_back(e.src_a);
            break;
        case EntryKind::Probe:
            collect_probe_deps(e.src_a, deps);
            break;
        case EntryKind::Mesh:
        case EntryKind::ColliderMesh:
        case EntryKind::ColliderHull:
        case EntryKind::ColliderDynamic:
            collect_gltf_deps(e.src_a, deps);
            break;
        case EntryKind::AudioBank:
            for (const auto& kv : e.audio_items) deps.push_back(kv.second);
            break;
        case EntryKind::Texture:
        case EntryKind::Schema:
        case EntryKind::Blob:
        case EntryKind::Subpack:
        case EntryKind::Material:
        case EntryKind::Script:
            deps.push_back(e.src_a);
            break;
        case EntryKind::PongScene:
        case EntryKind::BsdfLut:
        case EntryKind::SssLut:
        case EntryKind::MeshRaw:
        case EntryKind::TextureRaw:
        case EntryKind::SchemaRaw:
        case EntryKind::ScriptRaw:
        case EntryKind::Volume:
            break;
    }

    XXH64_state_t* st = XXH64_createState();
    XXH64_reset(st, 0x5A6E5041434B32ull);
    uint32_t kind_u = (uint32_t)e.kind;
    uint32_t type_u = (uint32_t)e.type;
    XXH64_update(st, &kind_u, sizeof(kind_u));
    XXH64_update(st, &type_u, sizeof(type_u));
    XXH64_update(st, &e.units_to_meters, sizeof(e.units_to_meters));
    XXH64_update(st, e.vpath.data(), e.vpath.size());
    XXH64_update(st, e.stage.data(), e.stage.size());
    if (e.kind == EntryKind::MeshRaw) {
        XXH64_update(st, e.raw_verts.data(), e.raw_verts.size() * sizeof(SageMeshVertex));
        XXH64_update(st, e.raw_indices.data(), e.raw_indices.size() * sizeof(uint32_t));
        XXH64_update(st, &e.raw_max_lods, sizeof(e.raw_max_lods));
    }
    if (e.kind == EntryKind::TextureRaw) {
        XXH64_update(st, &e.raw_width, sizeof(e.raw_width));
        XXH64_update(st, &e.raw_height, sizeof(e.raw_height));
        XXH64_update(st, e.raw_rgba8.data(), e.raw_rgba8.size());
    }
    if (e.kind == EntryKind::SchemaRaw || e.kind == EntryKind::ScriptRaw) {
        XXH64_update(st, e.raw_schema.data(), e.raw_schema.size());
    }
    if (e.kind == EntryKind::Shader || e.kind == EntryKind::S2lShader) {
        XXH64_update(st, glslc_path.data(), glslc_path.size());
        XXH64_update(st, e.src_b.data(), e.src_b.size()); /* S2L defines_csv */
    }
    if (e.kind == EntryKind::Ibl) {
        XXH64_update(st, e.src_a.data(), e.src_a.size());
    }
    if (e.kind == EntryKind::ColliderDynamic) {
        XXH64_update(st, &e.max_hulls, sizeof(e.max_hulls));
    }
    for (const auto& kv : e.audio_items) {
        XXH64_update(st, kv.first.data(), kv.first.size());
    }
    for (const auto& d : deps) {
        XXH64_update(st, d.data(), d.size());
        std::error_code ec;
        uint64_t fsz = (uint64_t)fs::file_size(d, ec);
        if (ec) fsz = 0u;
        auto mtime = fs::last_write_time(d, ec);
        int64_t mns = ec ? 0 : (int64_t)mtime.time_since_epoch().count();
        XXH64_update(st, &fsz, sizeof(fsz));
        XXH64_update(st, &mns, sizeof(mns));
        std::vector<uint8_t> bytes;
        if (read_file_bytes(d, bytes)) {
            uint64_t ch = pack_xxh64(bytes.data(), bytes.size());
            XXH64_update(st, &ch, sizeof(ch));
        }
    }
    uint64_t fp = (uint64_t)XXH64_digest(st);
    XXH64_freeState(st);
    return fp;
}

struct CacheFileHeader {
    char magic[8];
    uint64_t fingerprint;
    uint32_t virt_size;
    uint32_t phys_size;
};

static std::string cache_path_for(const std::string& cache_dir, uint64_t path_hash) {
    char hex[32];
    std::snprintf(hex, sizeof(hex), "%016llx.sagecache", (unsigned long long)path_hash);
    return (fs::path(cache_dir) / hex).string();
}

static bool try_load_cache(const std::string& cache_dir,
                           uint64_t path_hash,
                           uint64_t expected_fp,
                           std::vector<uint8_t>& out_virt,
                           std::vector<uint8_t>& out_phys) {
    if (cache_dir.empty()) return false;
    std::vector<uint8_t> raw;
    if (!read_file_bytes(cache_path_for(cache_dir, path_hash), raw)) return false;
    if (raw.size() < sizeof(CacheFileHeader)) return false;
    CacheFileHeader hdr = {};
    std::memcpy(&hdr, raw.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, "SGPCH001", 8u) != 0 || hdr.fingerprint != expected_fp) return false;
    if (sizeof(hdr) + (size_t)hdr.virt_size + (size_t)hdr.phys_size != raw.size()) return false;
    out_virt.assign(raw.data() + sizeof(hdr), raw.data() + sizeof(hdr) + hdr.virt_size);
    out_phys.assign(raw.data() + sizeof(hdr) + hdr.virt_size, raw.data() + raw.size());
    return true;
}

static void save_cache(const std::string& cache_dir,
                       uint64_t path_hash,
                       uint64_t fp,
                       const std::vector<uint8_t>& virt,
                       const std::vector<uint8_t>& phys) {
    if (cache_dir.empty()) return;
    std::error_code ec;
    fs::create_directories(cache_dir, ec);
    CacheFileHeader hdr = {};
    std::memcpy(hdr.magic, "SGPCH001", 8u);
    hdr.fingerprint = fp;
    hdr.virt_size = (uint32_t)virt.size();
    hdr.phys_size = (uint32_t)phys.size();
    FILE* f = std::fopen(cache_path_for(cache_dir, path_hash).c_str(), "wb");
    if (!f) return;
    std::fwrite(&hdr, 1, sizeof(hdr), f);
    if (!virt.empty()) std::fwrite(virt.data(), 1, virt.size(), f);
    if (!phys.empty()) std::fwrite(phys.data(), 1, phys.size(), f);
    std::fclose(f);
}

/* =========================================================================
 * 1. Shader compiler (glslc SPIR-V + GLSL 330 + ESSL 310)
 * =========================================================================*/
static bool pack_shader(const std::string& glslc_bin,
                        const std::string& stage_str,
                        const std::string& glsl450_path,
                        const std::string& glsl330_path,
                        const std::string& essl310_path,
                        std::vector<uint8_t>& out_virt,
                        const PackDiagSink& diag) {
    uint32_t stage = SAGE_GPU_STAGE_FRAGMENT;
    const char* glslc_stage = "frag";
    const char* target_env = "--target-env=vulkan1.1";
    if (stage_str == "vert") {
        stage = SAGE_GPU_STAGE_VERTEX; glslc_stage = "vert";
    } else if (stage_str == "frag") {
        stage = SAGE_GPU_STAGE_FRAGMENT; glslc_stage = "frag";
    } else if (stage_str == "comp") {
        stage = SAGE_GPU_STAGE_COMPUTE; glslc_stage = "comp";
    } else if (stage_str == "comp_rq") {
        stage = SAGE_GPU_STAGE_COMPUTE; glslc_stage = "comp";
        target_env = "--target-env=vulkan1.2 --target-spv=spv1.4";
    } else {
        diag.emit(SAGE_PACK_LOG_ERROR, glsl450_path.c_str(), 0u,
                  "unknown shader stage '%s'", stage_str.c_str());
        return false;
    }

    static std::atomic<uint64_t> s_tmp_counter{0u};
    uint64_t tid = s_tmp_counter.fetch_add(1u);
    std::string spv_tmp = "/tmp/sage_pack_shader_" +
                          std::to_string((unsigned long long)pack_xxh64_str(glsl450_path)) + "_" +
                          std::to_string((unsigned long long)tid) + ".spv";
    std::string tool = glslc_bin.empty() ? "glslc" : ("\"" + glslc_bin + "\"");
    std::string cmd = tool + " " + target_env + " -O -DSAGE_FP16=1 -fshader-stage=" +
                      std::string(glslc_stage) + " \"" + glsl450_path + "\" -o \"" + spv_tmp + "\"";
    if (std::system(cmd.c_str()) != 0) {
        diag.emit(SAGE_PACK_LOG_ERROR, glsl450_path.c_str(), 0u,
                  "glslc failed for '%s'", glsl450_path.c_str());
        return false;
    }

    std::vector<uint8_t> spv, g330, e310;
    if (!read_file_bytes(spv_tmp, spv)) return false;
    std::remove(spv_tmp.c_str());
    if (spv.empty() || (spv.size() % 4u) != 0u) return false;

    if (!glsl330_path.empty() && glsl330_path != "-") {
        if (!read_file_bytes(glsl330_path, g330)) {
            diag.emit(SAGE_PACK_LOG_ERROR, glsl330_path.c_str(), 0u, "cannot read GLSL330 source");
            return false;
        }
        g330.push_back(0u);
    }
    if (!essl310_path.empty() && essl310_path != "-") {
        if (!read_file_bytes(essl310_path, e310)) {
            diag.emit(SAGE_PACK_LOG_ERROR, essl310_path.c_str(), 0u, "cannot read ESSL310 source");
            return false;
        }
        e310.push_back(0u);
    }

    SageShaderAssetHeader hdr = {};
    hdr.stage = stage;
    hdr.flags = 1u;
    hdr.spirv_bytes = (uint32_t)spv.size();
    hdr.glsl330_bytes = (uint32_t)g330.size();
    hdr.essl310_bytes = (uint32_t)e310.size();

    out_virt.clear();
    append_bytes(out_virt, &hdr, sizeof(hdr));
    append_bytes(out_virt, spv.data(), spv.size());
    append_bytes(out_virt, g330.data(), g330.size());
    append_bytes(out_virt, e310.data(), e310.size());
    return true;
}

/* =========================================================================
 * 2. Texture compiler (PNG/JPEG/TGA/HDR -> SAGETEX1 ASTC4x4 + BC7 + RGBA8)
 * =========================================================================*/
static bool encode_astc_4x4(const uint8_t* rgba, uint32_t w, uint32_t h,
                            std::vector<uint8_t>& out) {
    astcenc_config cfg;
    if (astcenc_config_init(ASTCENC_PRF_LDR, 4u, 4u, 1u, ASTCENC_PRE_FAST, 0u, &cfg) != ASTCENC_SUCCESS) {
        return false;
    }
    astcenc_context* ctx = nullptr;
    if (astcenc_context_alloc(&cfg, 1u, &ctx, nullptr) != ASTCENC_SUCCESS || !ctx) {
        return false;
    }
    uint32_t bx = (w + 3u) / 4u;
    uint32_t by = (h + 3u) / 4u;
    out.resize((size_t)bx * (size_t)by * 16u);

    std::vector<uint8_t> rgba_copy(rgba, rgba + (size_t)w * (size_t)h * 4u);
    void* slice = rgba_copy.data();
    astcenc_image img = {};
    img.dim_x = w;
    img.dim_y = h;
    img.dim_z = 1u;
    img.data_type = ASTCENC_TYPE_U8;
    img.data = &slice;

    const astcenc_swizzle swz = { ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A };
    astcenc_error err = astcenc_compress_image(ctx, &img, &swz, out.data(), out.size(), 0u);
    astcenc_context_free(ctx);
    return err == ASTCENC_SUCCESS;
}

static std::once_flag g_bc7_once;
static void encode_bc7_rgba(const uint8_t* rgba, uint32_t w, uint32_t h,
                            std::vector<uint8_t>& out) {
    std::call_once(g_bc7_once, []() { bc7enc_compress_block_init(); });
    bc7enc_compress_block_params params;
    bc7enc_compress_block_params_init(&params);
    params.m_max_partitions = 16u;
    params.m_uber_level = 0u;

    uint32_t bx = (w + 3u) / 4u;
    uint32_t by = (h + 3u) / 4u;
    out.resize((size_t)bx * (size_t)by * 16u);

    for (uint32_t ty = 0u; ty < by; ++ty) {
        for (uint32_t tx = 0u; tx < bx; ++tx) {
            uint8_t block_px[64];
            for (uint32_t dy = 0u; dy < 4u; ++dy) {
                uint32_t py = std::min(ty * 4u + dy, h - 1u);
                for (uint32_t dx = 0u; dx < 4u; ++dx) {
                    uint32_t px = std::min(tx * 4u + dx, w - 1u);
                    const uint8_t* p = rgba + ((size_t)py * w + px) * 4u;
                    uint8_t* dst = block_px + (dy * 4u + dx) * 4u;
                    dst[0] = p[0]; dst[1] = p[1]; dst[2] = p[2]; dst[3] = p[3];
                }
            }
            bc7enc_compress_block(out.data() + ((size_t)ty * bx + tx) * 16u, block_px, &params);
        }
    }
}

static void downsample_box(const uint8_t* src, uint32_t sw, uint32_t sh,
                           std::vector<uint8_t>& dst, uint32_t& dw, uint32_t& dh) {
    dw = sw > 1u ? (sw >> 1) : 1u;
    dh = sh > 1u ? (sh >> 1) : 1u;
    dst.resize((size_t)dw * (size_t)dh * 4u);
    for (uint32_t y = 0u; y < dh; ++y) {
        uint32_t sy0 = (y * 2u < sh) ? (y * 2u) : (sh - 1u);
        uint32_t sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : sy0;
        for (uint32_t x = 0u; x < dw; ++x) {
            uint32_t sx0 = (x * 2u < sw) ? (x * 2u) : (sw - 1u);
            uint32_t sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : sx0;
            const uint8_t* p00 = src + ((size_t)sy0 * sw + sx0) * 4u;
            const uint8_t* p10 = src + ((size_t)sy0 * sw + sx1) * 4u;
            const uint8_t* p01 = src + ((size_t)sy1 * sw + sx0) * 4u;
            const uint8_t* p11 = src + ((size_t)sy1 * sw + sx1) * 4u;
            uint8_t* o = dst.data() + ((size_t)y * dw + x) * 4u;
            for (int c = 0; c < 4; ++c) {
                o[c] = (uint8_t)(((uint32_t)p00[c] + p10[c] + p01[c] + p11[c] + 2u) >> 2);
            }
        }
    }
}

static bool pack_texture_cook_rgba(std::vector<uint8_t>& base_rgba, int iw, int ih,
                                   const char* diag_path,
                                   std::vector<uint8_t>& out_virt, std::vector<uint8_t>& out_phys,
                                   const PackDiagSink& diag);

static bool pack_texture_v2(const std::string& img_path,
                            std::vector<uint8_t>& out_virt,
                            std::vector<uint8_t>& out_phys,
                            const PackDiagSink& diag) {
    int iw = 0, ih = 0, ic = 0;
    std::vector<uint8_t> base_rgba;

    if (stbi_is_hdr(img_path.c_str())) {
        float* fpx = stbi_loadf(img_path.c_str(), &iw, &ih, &ic, 4);
        if (!fpx || iw <= 0 || ih <= 0) {
            diag.emit(SAGE_PACK_LOG_ERROR, img_path.c_str(), 0u, "failed to load HDR image");
            return false;
        }
        base_rgba.resize((size_t)iw * (size_t)ih * 4u);
        for (size_t i = 0u; i < (size_t)iw * (size_t)ih * 4u; ++i) {
            float v = fpx[i];
            if ((i & 3u) < 3u) {
                /* Simple Reinhard + sRGB gamma for LDR mip preview */
                v = v > 0.0f ? (v / (1.0f + v)) : 0.0f;
                v = std::pow(v, 1.0f / 2.2f);
            }
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            base_rgba[i] = (uint8_t)(v * 255.0f + 0.5f);
        }
        stbi_image_free(fpx);
    } else {
        stbi_uc* pixels = stbi_load(img_path.c_str(), &iw, &ih, &ic, 4);
        if (!pixels || iw <= 0 || ih <= 0) {
            diag.emit(SAGE_PACK_LOG_ERROR, img_path.c_str(), 0u, "failed to decode image (PNG/JPEG/TGA/BMP/HDR)");
            return false;
        }
        base_rgba.assign(pixels, pixels + (size_t)iw * (size_t)ih * 4u);
        stbi_image_free(pixels);
    }

    return pack_texture_cook_rgba(base_rgba, iw, ih, img_path.c_str(), out_virt, out_phys, diag);
}

static bool pack_texture_cook_rgba(std::vector<uint8_t>& base_rgba, int iw, int ih,
                                   const char* diag_path,
                                   std::vector<uint8_t>& out_virt, std::vector<uint8_t>& out_phys,
                                   const PackDiagSink& diag) {
    struct MipLevel {
        uint32_t w, h;
        std::vector<uint8_t> rgba;
        std::vector<uint8_t> astc;
        std::vector<uint8_t> bc7;
    };
    std::vector<MipLevel> levels;
    {
        MipLevel m0;
        m0.w = (uint32_t)iw;
        m0.h = (uint32_t)ih;
        m0.rgba = std::move(base_rgba);
        levels.push_back(std::move(m0));
    }

    while ((levels.back().w > 1u || levels.back().h > 1u) && levels.size() < SAGE_ASSET_MAX_MIPS) {
        MipLevel next;
        downsample_box(levels.back().rgba.data(), levels.back().w, levels.back().h,
                       next.rgba, next.w, next.h);
        levels.push_back(std::move(next));
    }

    uint32_t tail_first = (uint32_t)levels.size() - 1u;
    for (uint32_t i = 0u; i < (uint32_t)levels.size(); ++i) {
        if (levels[i].w <= 64u && levels[i].h <= 64u) {
            tail_first = i;
            break;
        }
    }

    for (auto& lv : levels) {
        if (!encode_astc_4x4(lv.rgba.data(), lv.w, lv.h, lv.astc)) {
            diag.emit(SAGE_PACK_LOG_ERROR, diag_path, 0u,
                      "astcenc failed on %ux%u mip", lv.w, lv.h);
            return false;
        }
        encode_bc7_rgba(lv.rgba.data(), lv.w, lv.h, lv.bc7);
    }

    SageTexture2Header hdr = {};
    std::memcpy(hdr.magic, SAGE_TEX2_MAGIC, 8u);
    hdr.width = levels[0].w;
    hdr.height = levels[0].h;
    hdr.mip_count = (uint32_t)levels.size();
    hdr.tail_first_mip = tail_first;
    hdr.rgba_format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    hdr.astc_format = SAGE_GPU_FORMAT_ASTC_4x4_UNORM;
    hdr.bcn_format = SAGE_GPU_FORMAT_BC7_UNORM;
    hdr.flags = 1u;

    std::vector<SageTexture2Mip> mip_table(levels.size());
    out_virt.clear();
    out_phys.clear();
    out_virt.resize(sizeof(hdr) + levels.size() * sizeof(SageTexture2Mip), 0u);

    for (uint32_t i = 0u; i < (uint32_t)levels.size(); ++i) {
        const auto& lv = levels[i];
        bool in_phys = (i < tail_first);
        std::vector<uint8_t>& target = in_phys ? out_phys : out_virt;

        SageTexture2Mip m = {};
        m.width = lv.w;
        m.height = lv.h;
        m.in_physical = in_phys ? 1u : 0u;

        pad_align(target, 16u);
        m.rgba_offset = (uint32_t)target.size();
        m.rgba_size = (uint32_t)lv.rgba.size();
        append_bytes(target, lv.rgba.data(), lv.rgba.size());

        pad_align(target, 16u);
        m.astc_offset = (uint32_t)target.size();
        m.astc_size = (uint32_t)lv.astc.size();
        append_bytes(target, lv.astc.data(), lv.astc.size());

        pad_align(target, 16u);
        m.bcn_offset = (uint32_t)target.size();
        m.bcn_size = (uint32_t)lv.bc7.size();
        append_bytes(target, lv.bc7.data(), lv.bc7.size());

        mip_table[i] = m;
    }

    std::memcpy(out_virt.data(), &hdr, sizeof(hdr));
    std::memcpy(out_virt.data() + sizeof(hdr), mip_table.data(),
                mip_table.size() * sizeof(SageTexture2Mip));
    return true;
}

/* =========================================================================
 * 3. Mesh & Collider compilers (SAGEMSH2, SAGEPHY1)
 * =========================================================================*/
struct RawSubmesh {
    uint32_t first_index = 0u;
    uint32_t index_count = 0u;
    uint32_t material_id = 0u;
};

static bool str_ends_with_ci(const std::string& s, const char* suffix) {
    size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = s[s.size() - n + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

/* Minimal Wavefront OBJ loader (positions, UVs, normals, n-gon fan
 * triangulation). Meshes without normals get area-weighted smooth normals.
 * Used for the real Blender Suzanne / Spot assets and any authored .obj. */
struct ObjCornerKey {
    int32_t v = -1;
    int32_t vt = -1;
    int32_t vn = -1;
    bool operator==(const ObjCornerKey& o) const {
        return v == o.v && vt == o.vt && vn == o.vn;
    }
};
struct ObjCornerKeyHash {
    size_t operator()(const ObjCornerKey& k) const {
        size_t h = (size_t)(uint32_t)k.v * 73856093u;
        h ^= (size_t)(uint32_t)k.vt * 19349663u;
        h ^= (size_t)(uint32_t)k.vn * 83492791u;
        return h;
    }
};

static void obj_fix_index(int& i, int count) {
    if (i < 0) i = count + i + 1;
    if (i > 0) i -= 1;
    else i = -1;
}

static bool load_obj_mesh(const std::string& path,
                          std::vector<SageMeshVertex>& out_verts,
                          std::vector<uint32_t>& out_indices,
                          std::vector<std::string>& out_deps) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(path, raw)) return false;
    std::string text((const char*)raw.data(), raw.size());
    std::vector<float> positions, normals, uvs;
    struct Corner { int32_t v, vt, vn; };
    std::vector<Corner> corners;
    std::vector<Corner> polygon;
    std::vector<uint8_t> have_normal;

    size_t start = 0u;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        std::string line = (end == std::string::npos)
                               ? text.substr(start) : text.substr(start, end - start);
        if (end == std::string::npos) start = text.size() + 1u;
        else start = end + 1u;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t lead = 0u;
        while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t')) ++lead;
        if (lead >= line.size() || line[lead] == '#') continue;
        const char* p = line.c_str() + lead;
        if (p[0] == 'v' && (p[1] == ' ' || p[1] == '\t')) {
            float x = 0, y = 0, z = 0;
            if (std::sscanf(p + 1, "%f %f %f", &x, &y, &z) == 3) {
                positions.push_back(x); positions.push_back(y); positions.push_back(z);
            }
        } else if (p[0] == 'v' && p[1] == 'n' && (p[2] == ' ' || p[2] == '\t')) {
            float x = 0, y = 0, z = 0;
            if (std::sscanf(p + 2, "%f %f %f", &x, &y, &z) == 3) {
                normals.push_back(x); normals.push_back(y); normals.push_back(z);
            }
        } else if (p[0] == 'v' && p[1] == 't' && (p[2] == ' ' || p[2] == '\t')) {
            float u = 0, v = 0;
            if (std::sscanf(p + 2, "%f %f", &u, &v) >= 1) {
                uvs.push_back(u); uvs.push_back(v);
            }
        } else if (p[0] == 'm' && std::strncmp(p, "mtllib", 6) == 0 && (p[6] == ' ' || p[6] == '\t')) {
            char dep[512] = {};
            if (std::sscanf(p + 6, "%511s", dep) == 1) {
                out_deps.push_back((fs::path(path).parent_path() / dep).string());
            }
        } else if (p[0] == 'f' && (p[1] == ' ' || p[1] == '\t')) {
            int pos_count = (int)(positions.size() / 3u);
            int uv_count = (int)(uvs.size() / 2u);
            int nrm_count = (int)(normals.size() / 3u);
            polygon.clear();
            const char* q = p + 1;
            while (*q) {
                while (*q == ' ' || *q == '\t') ++q;
                if (!*q) break;
                const char* tok_start = q;
                while (*q && *q != ' ' && *q != '\t') ++q;
                std::string tok(tok_start, (size_t)(q - tok_start));
                Corner c = { -1, -1, -1 };
                int a = 0, b = 0, cc = 0;
                if (std::sscanf(tok.c_str(), "%d/%d/%d", &a, &b, &cc) == 3) {
                    c = { a, b, cc };
                } else if (std::sscanf(tok.c_str(), "%d//%d", &a, &cc) == 2) {
                    c = { a, -1, cc };
                } else if (std::sscanf(tok.c_str(), "%d/%d", &a, &b) == 2) {
                    c = { a, b, -1 };
                } else if (std::sscanf(tok.c_str(), "%d", &a) == 1) {
                    c = { a, -1, -1 };
                }
                obj_fix_index(c.v, pos_count);
                obj_fix_index(c.vt, uv_count);
                obj_fix_index(c.vn, nrm_count);
                if (c.v >= 0 && c.v < pos_count) polygon.push_back(c);
            }
            for (size_t i = 2u; i < polygon.size(); ++i) {
                corners.push_back(polygon[0]);
                corners.push_back(polygon[i - 1u]);
                corners.push_back(polygon[i]);
            }
        }
    }
    if (positions.empty() || corners.size() < 3u) return false;

    /* Compute smooth normals for corners without one. */
    have_normal.assign(corners.size(), 0u);
    bool need_normals = false;
    for (size_t i = 0; i < corners.size(); ++i) {
        if (corners[i].vn < 0) { need_normals = true; break; }
    }
    std::vector<float> computed;
    if (need_normals) {
        computed.assign(positions.size(), 0.0f);
        for (size_t i = 0; i + 2u < corners.size(); i += 3u) {
            int ia = corners[i].v, ib = corners[i + 1u].v, ic = corners[i + 2u].v;
            float ax = positions[(size_t)ia * 3u], ay = positions[(size_t)ia * 3u + 1u], az = positions[(size_t)ia * 3u + 2u];
            float bx = positions[(size_t)ib * 3u], by = positions[(size_t)ib * 3u + 1u], bz = positions[(size_t)ib * 3u + 2u];
            float cx = positions[(size_t)ic * 3u], cy = positions[(size_t)ic * 3u + 1u], cz = positions[(size_t)ic * 3u + 2u];
            float e1x = bx - ax, e1y = by - ay, e1z = bz - az;
            float e2x = cx - ax, e2y = cy - ay, e2z = cz - az;
            float nx = e1y * e2z - e1z * e2y;
            float ny = e1z * e2x - e1x * e2z;
            float nz = e1x * e2y - e1y * e2x;
            computed[(size_t)ia * 3u] += nx; computed[(size_t)ia * 3u + 1u] += ny; computed[(size_t)ia * 3u + 2u] += nz;
            computed[(size_t)ib * 3u] += nx; computed[(size_t)ib * 3u + 1u] += ny; computed[(size_t)ib * 3u + 2u] += nz;
            computed[(size_t)ic * 3u] += nx; computed[(size_t)ic * 3u + 1u] += ny; computed[(size_t)ic * 3u + 2u] += nz;
        }
        for (size_t i = 0; i < computed.size(); i += 3u) {
            float len = std::sqrt(computed[i] * computed[i] + computed[i + 1u] * computed[i + 1u] +
                                  computed[i + 2u] * computed[i + 2u]);
            if (len > 1e-12f) {
                computed[i] /= len; computed[i + 1u] /= len; computed[i + 2u] /= len;
            } else {
                computed[i + 2u] = 1.0f;
            }
        }
    }

    std::unordered_map<ObjCornerKey, uint32_t, ObjCornerKeyHash> remap;
    out_verts.clear();
    out_indices.clear();
    out_indices.reserve(corners.size());
    for (size_t i = 0; i < corners.size(); ++i) {
        Corner c = corners[i];
        ObjCornerKey key = { c.v, c.vt, c.vn };
        auto it = remap.find(key);
        if (it == remap.end()) {
            SageMeshVertex v = {};
            v.position[0] = positions[(size_t)c.v * 3u];
            v.position[1] = positions[(size_t)c.v * 3u + 1u];
            v.position[2] = positions[(size_t)c.v * 3u + 2u];
            if (c.vn >= 0) {
                v.normal[0] = normals[(size_t)c.vn * 3u];
                v.normal[1] = normals[(size_t)c.vn * 3u + 1u];
                v.normal[2] = normals[(size_t)c.vn * 3u + 2u];
            } else if (!computed.empty()) {
                v.normal[0] = computed[(size_t)c.v * 3u];
                v.normal[1] = computed[(size_t)c.v * 3u + 1u];
                v.normal[2] = computed[(size_t)c.v * 3u + 2u];
            } else {
                v.normal[2] = 1.0f;
            }
            if (c.vt >= 0) {
                v.uv[0] = uvs[(size_t)c.vt * 2u];
                v.uv[1] = uvs[(size_t)c.vt * 2u + 1u];
            }
            uint32_t idx = (uint32_t)out_verts.size();
            out_verts.push_back(v);
            remap.emplace(key, idx);
            out_indices.push_back(idx);
        } else {
            out_indices.push_back(it->second);
        }
    }
    return out_indices.size() >= 3u;
}

/* S7: shared meshopt cooking pipeline (remap/optimize/LOD/meshlets/encode) used
 * by both the glTF path and the raw-data path from libsage_author. LOD
 * generation and compression live here, never in the authoring library. */
static bool pack_mesh_cook_raw(std::vector<SageMeshVertex>& raw_verts,
                               std::vector<uint32_t>& raw_indices,
                               const std::vector<RawSubmesh>& raw_submeshes,
                               SageMesh2Header& hdr, uint32_t material_count_hint,
                               std::vector<uint8_t>& out_virt, std::vector<uint8_t>& out_phys,
                               uint32_t max_lods = 2u);

static bool pack_mesh_v2(const std::string& gltf_path,
                         std::vector<uint8_t>& out_virt,
                         std::vector<uint8_t>& out_phys,
                         const PackDiagSink& diag, float units_to_meters = 1.0f) {
    if (str_ends_with_ci(gltf_path, ".obj")) {
        std::vector<SageMeshVertex> verts;
        std::vector<uint32_t> indices;
        std::vector<std::string> deps;
        if (!load_obj_mesh(gltf_path, verts, indices, deps)) {
            diag.emit(SAGE_PACK_LOG_ERROR, gltf_path.c_str(), 0u, "OBJ parse failed");
            return false;
        }
        SageMesh2Header hdr = {};
        std::memcpy(hdr.magic, SAGE_MSH2_MAGIC, 8u);
        hdr.vertex_stride = sizeof(SageMeshVertex);
        hdr.base_color_rgba[0] = hdr.base_color_rgba[1] = hdr.base_color_rgba[2] = hdr.base_color_rgba[3] = 1.0f;
        hdr.roughness = 0.5f;
        for (int k = 0; k < 3; ++k) {
            hdr.aabb_min[k] = 1e30f;
            hdr.aabb_max[k] = -1e30f;
        }
        for (const auto& v : verts) {
            for (int k = 0; k < 3; ++k) {
                if (v.position[k] < hdr.aabb_min[k]) hdr.aabb_min[k] = v.position[k];
                if (v.position[k] > hdr.aabb_max[k]) hdr.aabb_max[k] = v.position[k];
            }
        }
        std::vector<RawSubmesh> submeshes;
        submeshes.push_back({ 0u, (uint32_t)indices.size(), 0u });
        return pack_mesh_cook_raw(verts, indices, submeshes, hdr, 1u, out_virt, out_phys);
    }
    cgltf_options opts = {};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&opts, gltf_path.c_str(), &data) != cgltf_result_success || !data) {
        diag.emit(SAGE_PACK_LOG_ERROR, gltf_path.c_str(), 0u, "cgltf_parse_file failed");
        return false;
    }
    if (cgltf_load_buffers(&opts, data, gltf_path.c_str()) != cgltf_result_success) {
        cgltf_free(data);
        diag.emit(SAGE_PACK_LOG_ERROR, gltf_path.c_str(), 0u, "cgltf_load_buffers failed");
        return false;
    }

    if (cgltf_validate(data) != cgltf_result_success || data->skins_count || data->animations_count) {
        cgltf_free(data);
        diag.emit(SAGE_PACK_LOG_ERROR, gltf_path.c_str(), 0u,
                  "invalid glTF or unsupported skeleton/animation; static mesh import requires an explicit adapter");
        return false;
    }
    for (cgltf_size m = 0; m < data->meshes_count; ++m) {
        for (cgltf_size p = 0; p < data->meshes[m].primitives_count; ++p) {
            if (data->meshes[m].primitives[p].targets_count) {
                cgltf_free(data);
                diag.emit(SAGE_PACK_LOG_ERROR, gltf_path.c_str(), 0u, "morph targets require an explicit adapter");
                return false;
            }
        }
    }
    std::vector<SageMeshVertex> raw_verts;
    std::vector<uint32_t> raw_indices;
    std::vector<RawSubmesh> raw_submeshes;
    uint32_t gltf_material_count = (uint32_t)data->materials_count;
    bool have_first_mat = false;
    SageMesh2Header hdr = {};
    std::memcpy(hdr.magic, SAGE_MSH2_MAGIC, 8u);
    hdr.vertex_stride = sizeof(SageMeshVertex);
    hdr.base_color_rgba[0] = 1.0f; hdr.base_color_rgba[1] = 1.0f;
    hdr.base_color_rgba[2] = 1.0f; hdr.base_color_rgba[3] = 1.0f;
    hdr.roughness = 0.5f;
    bool have_aabb = false;

    for (cgltf_size m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh& mesh = data->meshes[m];
        for (cgltf_size p = 0; p < mesh.primitives_count; ++p) {
            const cgltf_primitive& prim = mesh.primitives[p];
            if (prim.type != cgltf_primitive_type_triangles) continue;
            const cgltf_accessor* pos_acc = nullptr;
            const cgltf_accessor* norm_acc = nullptr;
            const cgltf_accessor* uv_acc = nullptr;
            for (cgltf_size a = 0; a < prim.attributes_count; ++a) {
                if (prim.attributes[a].type == cgltf_attribute_type_position) pos_acc = prim.attributes[a].data;
                else if (prim.attributes[a].type == cgltf_attribute_type_normal) norm_acc = prim.attributes[a].data;
                else if (prim.attributes[a].type == cgltf_attribute_type_texcoord && prim.attributes[a].index == 0)
                    uv_acc = prim.attributes[a].data;
            }
            if (!pos_acc) continue;
            uint32_t mat_idx = 0u;
            if (prim.material && data->materials && prim.material >= data->materials) {
                mat_idx = (uint32_t)(prim.material - data->materials);
            }
            if (!have_first_mat && prim.material && prim.material->has_pbr_metallic_roughness) {
                const auto& pbr = prim.material->pbr_metallic_roughness;
                for (int k = 0; k < 4; ++k) hdr.base_color_rgba[k] = pbr.base_color_factor[k];
                hdr.metallic = pbr.metallic_factor;
                hdr.roughness = pbr.roughness_factor;
                have_first_mat = true;
            }
            uint32_t base_v = (uint32_t)raw_verts.size();
            uint32_t first_idx = (uint32_t)raw_indices.size();
            for (cgltf_size i = 0; i < pos_acc->count; ++i) {
                SageMeshVertex v = {};
                cgltf_accessor_read_float(pos_acc, i, v.position, 3);
                for (int k = 0; k < 3; ++k) v.position[k] *= units_to_meters;
                if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) || !std::isfinite(v.position[2])) {
                    cgltf_free(data);
                    diag.emit(SAGE_PACK_LOG_ERROR, gltf_path.c_str(), 0u, "nonfinite or overflowing mesh position");
                    return false;
                }
                if (norm_acc && i < norm_acc->count) cgltf_accessor_read_float(norm_acc, i, v.normal, 3);
                else v.normal[2] = 1.0f;
                if (uv_acc && i < uv_acc->count) cgltf_accessor_read_float(uv_acc, i, v.uv, 2);
                if (!have_aabb) {
                    for (int k = 0; k < 3; ++k) hdr.aabb_min[k] = hdr.aabb_max[k] = v.position[k];
                    have_aabb = true;
                } else {
                    for (int k = 0; k < 3; ++k) {
                        if (v.position[k] < hdr.aabb_min[k]) hdr.aabb_min[k] = v.position[k];
                        if (v.position[k] > hdr.aabb_max[k]) hdr.aabb_max[k] = v.position[k];
                    }
                }
                raw_verts.push_back(v);
            }
            if (prim.indices) {
                for (cgltf_size i = 0; i < prim.indices->count; ++i) {
                    raw_indices.push_back(base_v + (uint32_t)cgltf_accessor_read_index(prim.indices, i));
                }
            } else {
                for (cgltf_size i = 0; i < pos_acc->count; ++i) {
                    raw_indices.push_back(base_v + (uint32_t)i);
                }
            }
            uint32_t added_idx = (uint32_t)raw_indices.size() - first_idx;
            if (added_idx >= 3u) {
                raw_submeshes.push_back({ first_idx, added_idx, mat_idx });
            }
        }
    }
    cgltf_free(data);
    return pack_mesh_cook_raw(raw_verts, raw_indices, raw_submeshes, hdr,
                              gltf_material_count, out_virt, out_phys);
}

static bool pack_mesh_cook_raw(std::vector<SageMeshVertex>& raw_verts,
                               std::vector<uint32_t>& raw_indices,
                               const std::vector<RawSubmesh>& raw_submeshes,
                               SageMesh2Header& hdr, uint32_t material_count_hint,
                               std::vector<uint8_t>& out_virt, std::vector<uint8_t>& out_phys,
                               uint32_t max_lods) {
    if (raw_verts.empty() || raw_indices.empty()) return false;
    if (max_lods == 0u) max_lods = 1u;
    if (max_lods > 2u) max_lods = 2u;

    std::vector<uint32_t> remap(raw_verts.size());
    size_t unique_v = meshopt_generateVertexRemap(
        remap.data(), raw_indices.data(), raw_indices.size(),
        raw_verts.data(), raw_verts.size(), sizeof(SageMeshVertex));

    std::vector<SageMeshVertex> opt_verts(unique_v);
    std::vector<uint32_t> opt_indices(raw_indices.size());
    meshopt_remapVertexBuffer(opt_verts.data(), raw_verts.data(), raw_verts.size(),
                              sizeof(SageMeshVertex), remap.data());
    meshopt_remapIndexBuffer(opt_indices.data(), raw_indices.data(), raw_indices.size(), remap.data());
    /* Optimize each submesh range independently so per-submesh and per-triangle material_ids stay exact. */
    if (!raw_submeshes.empty()) {
        for (const auto& sm : raw_submeshes) {
            meshopt_optimizeVertexCache(opt_indices.data() + sm.first_index,
                                        opt_indices.data() + sm.first_index,
                                        sm.index_count, unique_v);
            meshopt_optimizeOverdraw(opt_indices.data() + sm.first_index,
                                     opt_indices.data() + sm.first_index,
                                     sm.index_count,
                                     &opt_verts[0].position[0], unique_v, sizeof(SageMeshVertex), 1.05f);
        }
    } else {
        meshopt_optimizeVertexCache(opt_indices.data(), opt_indices.data(), opt_indices.size(), unique_v);
        meshopt_optimizeOverdraw(opt_indices.data(), opt_indices.data(), opt_indices.size(),
                                 &opt_verts[0].position[0], unique_v, sizeof(SageMeshVertex), 1.05f);
    }
    meshopt_optimizeVertexFetch(opt_verts.data(), opt_indices.data(), opt_indices.size(),
                                opt_verts.data(), unique_v, sizeof(SageMeshVertex));

    out_virt.clear();
    out_phys.clear();
    const float lod_ratios[2] = { 1.0f, 0.5f };
    uint32_t lod_count = 0u;

    for (uint32_t li = 0u; li < max_lods; ++li) {
        std::vector<uint32_t> lod_idx = opt_indices;
        std::vector<SageMeshVertex> lod_vtx = opt_verts;
        float err = 0.0f;

        if (li > 0u) {
            size_t target = (size_t)(opt_indices.size() * lod_ratios[li]);
            target = (target / 3u) * 3u;
            if (target < 12u) break;
            std::vector<uint32_t> simp(opt_indices.size());
            size_t got = meshopt_simplify(simp.data(), opt_indices.data(), opt_indices.size(),
                                          &opt_verts[0].position[0], opt_verts.size(),
                                          sizeof(SageMeshVertex), target, 0.05f, 0u, &err);
            if (got == 0u || got == opt_indices.size()) break;
            simp.resize(got);
            std::vector<uint32_t> lremap(opt_verts.size());
            size_t lv = meshopt_generateVertexRemap(lremap.data(), simp.data(), simp.size(),
                                                    opt_verts.data(), opt_verts.size(),
                                                    sizeof(SageMeshVertex));
            lod_vtx.resize(lv);
            lod_idx.resize(simp.size());
            meshopt_remapVertexBuffer(lod_vtx.data(), opt_verts.data(), opt_verts.size(),
                                      sizeof(SageMeshVertex), lremap.data());
            meshopt_remapIndexBuffer(lod_idx.data(), simp.data(), simp.size(), lremap.data());
            meshopt_optimizeVertexCache(lod_idx.data(), lod_idx.data(), lod_idx.size(), lv);
            meshopt_optimizeVertexFetch(lod_vtx.data(), lod_idx.data(), lod_idx.size(),
                                        lod_vtx.data(), lv, sizeof(SageMeshVertex));
        }

        size_t max_meshlets = meshopt_buildMeshletsBound(lod_idx.size(), 64u, 124u);
        std::vector<meshopt_Meshlet> meshlets(max_meshlets);
        std::vector<unsigned int> m_verts(max_meshlets * 64u);
        std::vector<unsigned char> m_tris(max_meshlets * 124u * 3u);
        size_t mcount = meshopt_buildMeshlets(meshlets.data(), m_verts.data(), m_tris.data(),
                                              lod_idx.data(), lod_idx.size(),
                                              &lod_vtx[0].position[0], lod_vtx.size(),
                                              sizeof(SageMeshVertex), 64u, 124u, 0.0f);

        std::vector<uint8_t> vb_enc(meshopt_encodeVertexBufferBound(lod_vtx.size(), sizeof(SageMeshVertex)));
        size_t vb_sz = meshopt_encodeVertexBuffer(vb_enc.data(), vb_enc.size(),
                                                  lod_vtx.data(), lod_vtx.size(), sizeof(SageMeshVertex));
        std::vector<uint8_t> ib_enc(meshopt_encodeIndexBufferBound(lod_idx.size(), lod_vtx.size()));
        size_t ib_sz = meshopt_encodeIndexBuffer(ib_enc.data(), ib_enc.size(),
                                                 lod_idx.data(), lod_idx.size());
        if (vb_sz == 0u || ib_sz == 0u) return false;

        SageMesh2Lod linfo = {};
        linfo.vertex_count = (uint32_t)lod_vtx.size();
        linfo.index_count = (uint32_t)lod_idx.size();
        linfo.meshlet_count = (uint32_t)mcount;
        linfo.error_metric = err;

        pad_align(out_phys, 16u);
        linfo.vb_offset = (uint32_t)out_phys.size();
        linfo.vb_comp_size = (uint32_t)vb_sz;
        append_bytes(out_phys, vb_enc.data(), vb_sz);

        pad_align(out_phys, 16u);
        linfo.ib_offset = (uint32_t)out_phys.size();
        linfo.ib_comp_size = (uint32_t)ib_sz;
        append_bytes(out_phys, ib_enc.data(), ib_sz);

        hdr.lods[lod_count++] = linfo;
    }

    hdr.lod_count = lod_count;
    bool emit_mat_ext = (!raw_submeshes.empty() && (material_count_hint > 0u || raw_submeshes.size() > 1u));
    SageMesh2MaterialExt mat_ext = {};
    std::vector<SageMesh2Submesh> sub_records;
    if (emit_mat_ext) {
        hdr.flags |= SAGE_MSH2_FLAG_HAS_SUBMESHES | SAGE_MSH2_FLAG_HAS_TRI_MAT_IDS;
        uint32_t tri_count = (uint32_t)(opt_indices.size() / 3u);
        std::vector<uint16_t> tri_mat_ids(tri_count, 0u);
        sub_records.reserve(raw_submeshes.size());
        uint32_t max_mat_id = 0u;
        for (const auto& sm : raw_submeshes) {
            SageMesh2Submesh r = {};
            r.first_index = sm.first_index;
            r.index_count = sm.index_count;
            r.material_id = sm.material_id;
            sub_records.push_back(r);
            if (sm.material_id > max_mat_id) max_mat_id = sm.material_id;
            uint32_t t0 = sm.first_index / 3u;
            uint32_t t1 = std::min<uint32_t>((sm.first_index + sm.index_count) / 3u, tri_count);
            uint16_t mid16 = (uint16_t)std::min<uint32_t>(sm.material_id, 65535u);
            for (uint32_t t = t0; t < t1; ++t) tri_mat_ids[t] = mid16;
        }
        pad_align(out_phys, 16u);
        mat_ext.submesh_count = (uint32_t)sub_records.size();
        mat_ext.tri_mat_id_offset = (uint32_t)out_phys.size();
        mat_ext.tri_mat_id_count = tri_count;
        mat_ext.material_count = std::max<uint32_t>(material_count_hint, max_mat_id + 1u);
        if (!tri_mat_ids.empty()) {
            append_bytes(out_phys, tri_mat_ids.data(), tri_mat_ids.size() * sizeof(uint16_t));
        }
    }

    append_bytes(out_virt, &hdr, sizeof(hdr));
    if (emit_mat_ext) {
        append_bytes(out_virt, &mat_ext, sizeof(mat_ext));
        append_bytes(out_virt, sub_records.data(), sub_records.size() * sizeof(SageMesh2Submesh));
    }
    return lod_count > 0u;
}

static bool collider_name_contains_ci(const char* hay, const char* needle) {
    size_t nlen = std::strlen(needle);
    if (nlen == 0u) return true;
    for (size_t i = 0u; hay[i] != '\0'; ++i) {
        size_t j = 0u;
        while (j < nlen && hay[i + j] != '\0') {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            ++j;
        }
        if (j == nlen) return true;
    }
    return false;
}

static bool is_non_solid_bistro_mesh(const char* name) {
    return collider_name_contains_ci(name, "foliage") ||
           collider_name_contains_ci(name, "leaves") ||
           collider_name_contains_ci(name, "flower") ||
           collider_name_contains_ci(name, "ivy") ||
           collider_name_contains_ci(name, "stringlight") ||
           collider_name_contains_ci(name, "emissive") ||
           collider_name_contains_ci(name, "bulb") ||
           collider_name_contains_ci(name, "chains") ||
           collider_name_contains_ci(name, "curtain") ||
           collider_name_contains_ci(name, "cutlery") ||
           collider_name_contains_ci(name, "ashtray");
}

static bool load_gltf_collider_geom(const std::string& gltf_path,
                                    std::vector<float>& out_xyz,
                                    std::vector<uint32_t>& out_indices) {
    cgltf_options opts = {};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&opts, gltf_path.c_str(), &data) != cgltf_result_success) return false;
    if (cgltf_load_buffers(&opts, data, gltf_path.c_str()) != cgltf_result_success) {
        cgltf_free(data);
        return false;
    }
    out_xyz.clear();
    out_indices.clear();
    for (cgltf_size m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh& mesh = data->meshes[m];
        for (cgltf_size p = 0; p < mesh.primitives_count; ++p) {
            const cgltf_primitive& prim = mesh.primitives[p];
            if (prim.type != cgltf_primitive_type_triangles) continue;
            const cgltf_accessor* pos_acc = nullptr;
            for (cgltf_size a = 0; a < prim.attributes_count; ++a) {
                if (prim.attributes[a].type == cgltf_attribute_type_position) {
                    pos_acc = prim.attributes[a].data;
                    break;
                }
            }
            if (!pos_acc) continue;
            uint32_t base_v = (uint32_t)(out_xyz.size() / 3u);
            for (cgltf_size i = 0; i < pos_acc->count; ++i) {
                float pos[3] = { 0.0f, 0.0f, 0.0f };
                cgltf_accessor_read_float(pos_acc, i, pos, 3);
                out_xyz.push_back(pos[0]);
                out_xyz.push_back(pos[1]);
                out_xyz.push_back(pos[2]);
            }
            if (prim.indices) {
                for (cgltf_size i = 0; i + 2 < prim.indices->count; i += 3) {
                    uint32_t i0 = (uint32_t)cgltf_accessor_read_index(prim.indices, i + 0);
                    uint32_t i1 = (uint32_t)cgltf_accessor_read_index(prim.indices, i + 1);
                    uint32_t i2 = (uint32_t)cgltf_accessor_read_index(prim.indices, i + 2);
                    if (i0 == i1 || i1 == i2 || i2 == i0) continue;
                    out_indices.push_back(base_v + i0);
                    out_indices.push_back(base_v + i1);
                    out_indices.push_back(base_v + i2);
                }
            } else {
                for (cgltf_size i = 0; i + 2 < pos_acc->count; i += 3) {
                    out_indices.push_back(base_v + (uint32_t)i + 0u);
                    out_indices.push_back(base_v + (uint32_t)i + 1u);
                    out_indices.push_back(base_v + (uint32_t)i + 2u);
                }
            }
        }
    }
    cgltf_free(data);
    return !out_xyz.empty() && out_indices.size() >= 3u;
}

static bool load_sagebistro_collider_geom(const std::string& bistro_path,
                                          std::vector<float>& out_xyz,
                                          std::vector<uint32_t>& out_indices) {
    std::vector<uint8_t> file;
    if (!read_file_bytes(bistro_path, file) || file.size() < SAGE_BISTRO_HEADER_V2_SIZE) return false;
    SageBistroHeader hdr = {};
    std::memcpy(&hdr, file.data(), std::min<size_t>(sizeof(hdr), file.size()));
    if (std::memcmp(hdr.magic, SAGE_BISTRO_MAGIC, 8u) != 0) return false;
    if (hdr.version != SAGE_BISTRO_VERSION_V2 && hdr.version != SAGE_BISTRO_VERSION) return false;
    size_t tex_off = (hdr.version == SAGE_BISTRO_VERSION_V2) ? SAGE_BISTRO_HEADER_V2_SIZE : sizeof(SageBistroHeader);
    size_t mesh_off = tex_off + (size_t)hdr.texture_count * sizeof(SageBistroTextureEntry);
    size_t table_end = mesh_off + (size_t)hdr.mesh_count * sizeof(SageBistroMeshEntry);
    if (table_end > file.size()) return false;

    const SageBistroMeshEntry* meshes =
        reinterpret_cast<const SageBistroMeshEntry*>(file.data() + mesh_off);
    out_xyz.clear();
    out_indices.clear();
    std::vector<uint8_t> vb_buf, ib_buf;

    for (uint32_t i = 0u; i < hdr.mesh_count; ++i) {
        const SageBistroMeshEntry& me = meshes[i];
        if (me.vertex_count < 3u || me.index_count < 3u) continue;
        if (me.aabb_min[1] >= 5.5f || is_non_solid_bistro_mesh(me.name)) continue;
        if (me.vb_offset + me.vb_compressed_size > file.size() ||
            me.ib_offset + me.ib_compressed_size > file.size()) continue;
        vb_buf.resize(me.vb_uncompressed_size);
        ib_buf.resize(me.ib_uncompressed_size);
        int got_vb = LZ4_decompress_safe((const char*)(file.data() + me.vb_offset),
                                         (char*)vb_buf.data(), (int)me.vb_compressed_size, (int)me.vb_uncompressed_size);
        int got_ib = LZ4_decompress_safe((const char*)(file.data() + me.ib_offset),
                                         (char*)ib_buf.data(), (int)me.ib_compressed_size, (int)me.ib_uncompressed_size);
        if (got_vb != (int)me.vb_uncompressed_size || got_ib != (int)me.ib_uncompressed_size) continue;
        const SageMeshVertex* verts = reinterpret_cast<const SageMeshVertex*>(vb_buf.data());
        const uint32_t* indices = reinterpret_cast<const uint32_t*>(ib_buf.data());
        uint32_t base_v = (uint32_t)(out_xyz.size() / 3u);
        for (uint32_t v = 0u; v < me.vertex_count; ++v) {
            out_xyz.push_back(verts[v].position[0]);
            out_xyz.push_back(verts[v].position[1]);
            out_xyz.push_back(verts[v].position[2]);
        }
        for (uint32_t k = 0u; k + 2u < me.index_count; k += 3u) {
            uint32_t i0 = indices[k], i1 = indices[k + 1u], i2 = indices[k + 2u];
            if (i0 >= me.vertex_count || i1 >= me.vertex_count || i2 >= me.vertex_count) continue;
            if (i0 == i1 || i1 == i2 || i2 == i0) continue;
            out_indices.push_back(base_v + i0);
            out_indices.push_back(base_v + i1);
            out_indices.push_back(base_v + i2);
        }
    }
    return !out_xyz.empty() && out_indices.size() >= 3u;
}

static bool load_collider_input(const std::string& input_path,
                                std::vector<float>& out_xyz,
                                std::vector<uint32_t>& out_indices) {
    bool is_bistro = false;
    FILE* f = std::fopen(input_path.c_str(), "rb");
    if (f) {
        char magic[8] = {};
        if (std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, SAGE_BISTRO_MAGIC, 8) == 0)
            is_bistro = true;
        std::fclose(f);
    }
    if (str_ends_with_ci(input_path, ".obj")) {
        std::vector<SageMeshVertex> verts;
        std::vector<std::string> deps;
        if (!load_obj_mesh(input_path, verts, out_indices, deps)) return false;
        out_xyz.clear();
        out_xyz.reserve(verts.size() * 3u);
        for (const auto& v : verts) {
            out_xyz.push_back(v.position[0]);
            out_xyz.push_back(v.position[1]);
            out_xyz.push_back(v.position[2]);
        }
        return out_indices.size() >= 3u;
    }
    return is_bistro ? load_sagebistro_collider_geom(input_path, out_xyz, out_indices)
                     : load_gltf_collider_geom(input_path, out_xyz, out_indices);
}

static bool pack_collider_mesh(const std::string& input_path, std::vector<uint8_t>& out_virt,
                               const PackDiagSink& diag) {
    std::vector<float> xyz;
    std::vector<uint32_t> indices;
    if (!load_collider_input(input_path, xyz, indices)) return false;
    uint8_t* blob = nullptr;
    size_t blob_size = 0u;
    SageResult res = sage_phys_bake_triangle_mesh(
        xyz.data(), (uint32_t)(xyz.size() / 3u),
        indices.data(), (uint32_t)indices.size(), &blob, &blob_size);
    if (res != SAGE_OK || !blob || blob_size == 0u) {
        diag.emit(SAGE_PACK_LOG_ERROR, input_path.c_str(), 0u,
                  "sage_phys_bake_triangle_mesh failed (%d)", (int)res);
        sage_phys_blob_free(blob);
        return false;
    }
    out_virt.assign(blob, blob + blob_size);
    sage_phys_blob_free(blob);
    diag.emit(SAGE_PACK_LOG_INFO, input_path.c_str(), 0u,
              "[SAGEPHY1 mesh] baked -> %zu B (%zu verts, %zu tris)",
              blob_size, xyz.size() / 3u, indices.size() / 3u);
    return true;
}

static bool pack_collider_hull(const std::string& input_path, std::vector<uint8_t>& out_virt,
                               const PackDiagSink& diag) {
    std::vector<float> xyz;
    std::vector<uint32_t> indices;
    if (!load_collider_input(input_path, xyz, indices)) return false;
    uint8_t* blob = nullptr;
    size_t blob_size = 0u;
    SageResult res = sage_phys_bake_convex_hull(
        xyz.data(), (uint32_t)(xyz.size() / 3u), &blob, &blob_size);
    if (res != SAGE_OK || !blob || blob_size == 0u) {
        diag.emit(SAGE_PACK_LOG_ERROR, input_path.c_str(), 0u,
                  "sage_phys_bake_convex_hull failed (%d)", (int)res);
        sage_phys_blob_free(blob);
        return false;
    }
    out_virt.assign(blob, blob + blob_size);
    sage_phys_blob_free(blob);
    diag.emit(SAGE_PACK_LOG_INFO, input_path.c_str(), 0u,
              "[SAGEPHY1 hull] baked -> %zu B (%zu pts)", blob_size, xyz.size() / 3u);
    return true;
}

static bool pack_collider_dynamic(const std::string& input_path,
                                  uint32_t max_hulls,
                                  std::vector<uint8_t>& out_virt,
                                  const PackDiagSink& diag) {
    std::vector<float> xyz;
    std::vector<uint32_t> indices;
    if (!load_collider_input(input_path, xyz, indices)) return false;
    SagePhysDecompConfig cfg = sage_phys_decomp_config_default();
    if (max_hulls > 0u) cfg.max_hulls = max_hulls;
    uint8_t* blob = nullptr;
    size_t blob_size = 0u;
    SageResult res = sage_phys_bake_compound_hulls(
        xyz.data(), (uint32_t)(xyz.size() / 3u),
        indices.data(), (uint32_t)indices.size(),
        &cfg, 1000.0f, &blob, &blob_size);
    if (res != SAGE_OK || !blob || blob_size == 0u) {
        diag.emit(SAGE_PACK_LOG_ERROR, input_path.c_str(), 0u,
                  "sage_phys_bake_compound_hulls failed (%d)", (int)res);
        sage_phys_blob_free(blob);
        return false;
    }
    out_virt.assign(blob, blob + blob_size);
    sage_phys_blob_free(blob);
    diag.emit(SAGE_PACK_LOG_INFO, input_path.c_str(), 0u,
              "[SAGEPHY1 v2 compound] baked -> %zu B (%zu verts, %zu tris, max_hulls=%u)",
              blob_size, xyz.size() / 3u, indices.size() / 3u, cfg.max_hulls);
    return true;
}

/* =========================================================================
 * 4. Multi-stream QOA Audio Bank (SAGEAUD1)
 * =========================================================================*/
static bool pack_audio_bank(const std::vector<std::pair<std::string, std::string>>& items,
                            std::vector<uint8_t>& out_virt,
                            std::vector<uint8_t>& out_phys,
                            const PackDiagSink& diag) {
    std::vector<SageAudioStreamEntry> streams;
    std::vector<uint16_t> peaks;
    std::vector<SageAudioMarker> markers;
    out_virt.clear();
    out_phys.clear();

    for (const auto& kv : items) {
        ma_decoder_config dcfg = ma_decoder_config_init(ma_format_s16, 0, 48000);
        ma_decoder dec;
        if (ma_decoder_init_file(kv.second.c_str(), &dcfg, &dec) != MA_SUCCESS) {
            diag.emit(SAGE_PACK_LOG_ERROR, kv.second.c_str(), 0u, "failed to decode audio stream");
            return false;
        }
        ma_uint64 total_frames = 0;
        ma_decoder_get_length_in_pcm_frames(&dec, &total_frames);
        uint32_t ch = dec.outputChannels ? dec.outputChannels : 1u;
        uint32_t sr = dec.outputSampleRate ? dec.outputSampleRate : 48000u;

        std::vector<int16_t> pcm;
        if (total_frames > 0) {
            pcm.resize((size_t)total_frames * ch);
            ma_uint64 got = 0;
            ma_decoder_read_pcm_frames(&dec, pcm.data(), total_frames, &got);
            pcm.resize((size_t)got * ch);
            total_frames = got;
        }
        ma_decoder_uninit(&dec);
        if (total_frames == 0) return false;

        uint32_t first_peak = (uint32_t)peaks.size();
        uint16_t global_peak = 1u;
        for (uint64_t f = 0; f < total_frames; f += 1024u) {
            uint16_t win_peak = 0u;
            uint64_t end = std::min<uint64_t>(f + 1024u, total_frames);
            for (uint64_t k = f; k < end; ++k) {
                for (uint32_t c = 0u; c < ch; ++c) {
                    int v = std::abs((int)pcm[(size_t)k * ch + c]);
                    if (v > (int)win_peak) win_peak = (uint16_t)std::min(v, 32767);
                }
            }
            if (win_peak > global_peak) global_peak = win_peak;
            peaks.push_back(win_peak);
        }

        uint32_t first_marker = (uint32_t)markers.size();
        SageAudioMarker m0 = { 0u, 0u, pack_xxh64_str("cue_start") };
        SageAudioMarker m1 = { (uint32_t)(total_frames / 2u), 1u, pack_xxh64_str("cue_mid") };
        markers.push_back(m0);
        markers.push_back(m1);

        qoa_desc qoa = {};
        qoa.channels = ch;
        qoa.samplerate = sr;
        qoa.samples = (unsigned int)total_frames;
        unsigned int qoa_bytes = 0u;
        void* encoded = qoa_encode(pcm.data(), &qoa, &qoa_bytes);
        if (!encoded || qoa_bytes == 0u) return false;

        pad_align(out_phys, 16u);
        SageAudioStreamEntry se = {};
        se.name_hash = pack_xxh64_str(kv.first);
        se.codec = SAGE_AUDIO_CODEC_QOA;
        se.sample_rate_hz = sr;
        se.channels = ch;
        se.frame_count = (uint32_t)total_frames;
        se.loop_begin = 0u;
        se.loop_end = (uint32_t)total_frames;
        se.headroom_db = 20.0f * std::log10((float)global_peak / 32767.0f);
        se.data_offset = (uint32_t)out_phys.size();
        se.data_size = qoa_bytes;
        se.first_peak = first_peak;
        se.peak_count = (uint32_t)peaks.size() - first_peak;
        se.first_marker = first_marker;
        se.marker_count = (uint32_t)markers.size() - first_marker;

        append_bytes(out_phys, encoded, qoa_bytes);
        std::free(encoded);
        streams.push_back(se);
    }

    SageAudioBankHeader hdr = {};
    std::memcpy(hdr.magic, SAGE_AUD1_MAGIC, 8u);
    hdr.stream_count = (uint32_t)streams.size();
    hdr.flags = 1u;
    hdr.peak_table_offset = (uint32_t)(sizeof(hdr) + streams.size() * sizeof(SageAudioStreamEntry));
    hdr.marker_table_offset = hdr.peak_table_offset + (uint32_t)(peaks.size() * sizeof(uint16_t));

    append_bytes(out_virt, &hdr, sizeof(hdr));
    append_bytes(out_virt, streams.data(), streams.size() * sizeof(SageAudioStreamEntry));
    append_bytes(out_virt, peaks.data(), peaks.size() * sizeof(uint16_t));
    append_bytes(out_virt, markers.data(), markers.size() * sizeof(SageAudioMarker));
    return true;
}

/* =========================================================================
 * 5. Self-describing IFF Binary Schema (SAGEBIN1) & Pong Scene
 * =========================================================================*/
/* S4 reflection annotations: @range @step @enum @flags @units @tooltip
 * @category @display @color @readonly @hidden @slider @angle-deg @asset-type.
 * Every compiled schema carries a META chunk with unhashed names + UI hints;
 * --strip-meta removes it for shipping / KUMO packs. */
struct SchemaFieldAnn {
    std::string display, units, tooltip, category;
    double min = -INFINITY, max = INFINITY, step = 0.0, def = 0.0;
    uint32_t hints = 0u;
    uint32_t asset_filter = 0u;
    std::vector<std::pair<uint64_t, std::string>> choices;
};

static std::vector<std::string> schema_tokenize(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0u;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        if (i >= s.size()) break;
        if (s[i] == '"') {
            size_t j = i + 1u;
            while (j < s.size() && s[j] != '"') ++j;
            out.push_back(s.substr(i + 1u, j - i - 1u));
            i = (j < s.size()) ? j + 1u : j;
        } else {
            size_t j = i;
            while (j < s.size() && s[j] != ' ' && s[j] != '\t') ++j;
            out.push_back(s.substr(i, j - i));
            i = j;
        }
    }
    return out;
}

static uint32_t schema_asset_type_from_name(const std::string& name) {
    if (name == "mesh") return SAGE_ASSET_MESH;
    if (name == "material") return SAGE_ASSET_MATERIAL;
    if (name == "texture") return SAGE_ASSET_TEXTURE;
    if (name == "shader") return SAGE_ASSET_SHADER;
    if (name == "audio") return SAGE_ASSET_AUDIO;
    if (name == "audio-bank") return SAGE_ASSET_AUDIO_BANK;
    if (name == "collider") return SAGE_ASSET_COLLIDER;
    if (name == "scene") return SAGE_ASSET_SCENE;
    if (name == "schema") return SAGE_ASSET_SCHEMA;
    if (name == "ibl") return SAGE_ASSET_IBL;
    if (name == "volume") return SAGE_ASSET_VOLUME;
    if (name == "script") return SAGE_ASSET_SCRIPT;
    return SAGE_ASSET_BLOB;
}

static bool pack_schema_ini(const std::string& ini_path, std::vector<uint8_t>& out_virt,
                            const PackDiagSink& diag) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(ini_path, raw)) {
        diag.emit(SAGE_PACK_LOG_ERROR, ini_path.c_str(), 0u, "cannot read schema INI");
        return false;
    }
    std::string text((const char*)raw.data(), raw.size());

    std::vector<SageSchemaStructDesc> structs;
    std::vector<SageSchemaFieldDesc> fields;
    std::vector<std::string> struct_names, field_names, field_values;
    std::vector<SchemaFieldAnn> anns;
    std::vector<uint8_t> data_sec;
    std::vector<char> strs_sec;
    strs_sec.push_back('\0');

    int cur_struct = -1;
    uint32_t line_no = 0u;
    size_t pos = 0u;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = trim_str(nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos));
        pos = (nl == std::string::npos) ? text.size() : (nl + 1u);
        line_no++;
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        if (line.front() == '[' && line.back() == ']') {
            std::string sname = trim_str(line.substr(1u, line.size() - 2u));
            SageSchemaStructDesc sd = {};
            sd.name_hash = pack_xxh64_str(sname);
            sd.instance_count = 1u;
            sd.data_offset = (uint32_t)data_sec.size();
            sd.first_field = (uint32_t)fields.size();
            structs.push_back(sd);
            struct_names.push_back(sname);
            cur_struct = (int)structs.size() - 1;
            continue;
        }

        if (line[0] == '@') {
            std::vector<std::string> tok = schema_tokenize(line);
            if (tok.size() < 2u || cur_struct < 0) {
                diag.emit(SAGE_PACK_LOG_WARN, ini_path.c_str(), line_no,
                          "malformed schema annotation");
                continue;
            }
            std::string dir = tok[0].substr(1u);
            const std::string& target = tok[1];
            SageSchemaStructDesc& sd = structs[(size_t)cur_struct];
            int fi = -1;
            for (uint32_t k = sd.first_field; k < (uint32_t)fields.size(); ++k) {
                if (field_names[k] == target) { fi = (int)k; break; }
            }
            if (fi < 0) {
                diag.emit(SAGE_PACK_LOG_WARN, ini_path.c_str(), line_no,
                          "annotation targets unknown field");
                continue;
            }
            SchemaFieldAnn& a = anns[(size_t)fi];
            SageSchemaFieldDesc& fd = fields[(size_t)fi];
            if (dir == "range" && tok.size() >= 4u) {
                a.min = std::strtod(tok[2].c_str(), nullptr);
                a.max = std::strtod(tok[3].c_str(), nullptr);
            } else if (dir == "step" && tok.size() >= 3u) {
                a.step = std::strtod(tok[2].c_str(), nullptr);
                a.hints |= SAGE_SCHEMA_HINT_SLIDER;
            } else if ((dir == "enum" || dir == "flags") && tok.size() >= 4u &&
                       (tok.size() % 2u) == 0u) {
                for (size_t t = 2u; t + 1u < tok.size(); t += 2u) {
                    a.choices.emplace_back(
                        (uint64_t)std::strtoull(tok[t].c_str(), nullptr, 0), tok[t + 1u]);
                }
                fd.field_type = (dir == "enum") ? SAGE_SCHEMA_FIELD_ENUM_U32
                                                : SAGE_SCHEMA_FIELD_FLAGS_U32;
                {
                    uint32_t uval = (uint32_t)std::strtoul(field_values[(size_t)fi].c_str(),
                                                           nullptr, 0);
                    std::memcpy(data_sec.data() + sd.data_offset + fd.offset, &uval, 4u);
                    a.def = (double)uval;
                }
            } else if (dir == "units" && tok.size() >= 3u) {
                a.units = tok[2];
            } else if (dir == "tooltip" && tok.size() >= 3u) {
                a.tooltip = tok[2];
            } else if (dir == "category" && tok.size() >= 3u) {
                a.category = tok[2];
            } else if (dir == "display" && tok.size() >= 3u) {
                a.display = tok[2];
            } else if (dir == "color" && tok.size() >= 3u) {
                if (tok[2] == "srgb") a.hints |= SAGE_SCHEMA_HINT_COLOR_SRGB;
                else if (tok[2] == "linear") a.hints |= SAGE_SCHEMA_HINT_COLOR_LINEAR;
                else if (tok[2] == "hdr") a.hints |= SAGE_SCHEMA_HINT_COLOR_HDR;
            } else if (dir == "readonly") {
                a.hints |= SAGE_SCHEMA_HINT_READONLY;
            } else if (dir == "hidden") {
                a.hints |= SAGE_SCHEMA_HINT_HIDDEN;
            } else if (dir == "slider") {
                a.hints |= SAGE_SCHEMA_HINT_SLIDER;
            } else if (dir == "angle-deg") {
                a.hints |= SAGE_SCHEMA_HINT_ANGLE_RAD_AS_DEG;
            } else if (dir == "asset-type" && tok.size() >= 3u) {
                a.hints |= SAGE_SCHEMA_HINT_ASSET_TYPE_FILTER;
                a.asset_filter = schema_asset_type_from_name(tok[2]);
            } else {
                diag.emit(SAGE_PACK_LOG_WARN, ini_path.c_str(), line_no,
                          "unknown or malformed schema annotation");
            }
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos || cur_struct < 0) continue;
        std::string k = trim_str(line.substr(0u, eq));
        std::string v = trim_str(line.substr(eq + 1u));
        if (k.empty() || v.empty()) continue;

        SageSchemaStructDesc& sd = structs[(size_t)cur_struct];
        SageSchemaFieldDesc fd = {};
        fd.name_hash = pack_xxh64_str(k);
        fd.offset = sd.stride;
        SchemaFieldAnn ann;

        if (v.size() >= 2u && v.front() == '"' && v.back() == '"') {
            std::string str_val = v.substr(1u, v.size() - 2u);
            uint32_t str_off = (uint32_t)strs_sec.size();
            strs_sec.insert(strs_sec.end(), str_val.begin(), str_val.end());
            strs_sec.push_back('\0');
            fd.field_type = SAGE_SCHEMA_FIELD_STR;
            append_bytes(data_sec, &str_off, sizeof(uint32_t));
        } else if (v.back() == 'u' || v.back() == 'U') {
            uint32_t uval = (uint32_t)std::strtoul(v.c_str(), nullptr, 0);
            fd.field_type = SAGE_SCHEMA_FIELD_U32;
            append_bytes(data_sec, &uval, sizeof(uint32_t));
            ann.def = (double)uval;
        } else {
            float fval = (float)std::strtod(v.c_str(), nullptr);
            fd.field_type = SAGE_SCHEMA_FIELD_F32;
            append_bytes(data_sec, &fval, sizeof(float));
            ann.def = (double)fval;
        }
        sd.stride += 4u;
        sd.field_count++;
        fields.push_back(fd);
        field_names.push_back(k);
        field_values.push_back(v);
        anns.push_back(std::move(ann));
    }

    if (structs.empty()) return false;
    for (auto& sd : structs) {
        sd.layout_sig = pack_xxh64(fields.data() + sd.first_field,
                                   (size_t)sd.field_count * sizeof(SageSchemaFieldDesc));
    }

    /* META: unhashed names + UI hints, parallel 1:1 with SCHM. */
    auto str_off = [&](const std::string& s) -> uint32_t {
        if (s.empty()) return SAGE_SCHEMA_NO_STRING;
        uint32_t off = (uint32_t)strs_sec.size();
        strs_sec.insert(strs_sec.end(), s.begin(), s.end());
        strs_sec.push_back('\0');
        return off;
    };
    std::vector<SageSchemaStructMeta> smetas(structs.size());
    std::vector<SageSchemaFieldMeta> fmetas(fields.size());
    std::vector<SageSchemaEnumChoice> choices;
    for (size_t s = 0u; s < structs.size(); ++s) {
        smetas[s].name_off = str_off(struct_names[s]);
        smetas[s].display_name_off = smetas[s].name_off;
    }
    for (size_t f = 0u; f < fields.size(); ++f) {
        const SchemaFieldAnn& a = anns[f];
        SageSchemaFieldMeta& fm = fmetas[f];
        fm.name_off = str_off(field_names[f]);
        fm.display_name_off = a.display.empty() ? fm.name_off : str_off(a.display);
        fm.units_off = str_off(a.units);
        fm.tooltip_off = str_off(a.tooltip);
        fm.category_off = str_off(a.category);
        fm.flags = a.hints;
        fm.min_value = a.min;
        fm.max_value = a.max;
        fm.step = a.step;
        fm.default_value = a.def;
        fm.asset_type_filter = a.asset_filter;
        if (!a.choices.empty()) {
            fm.first_enum_choice = (uint32_t)choices.size();
            fm.enum_choice_count = (uint32_t)a.choices.size();
            for (const auto& cv : a.choices) {
                SageSchemaEnumChoice ec = {};
                ec.label_off = str_off(cv.second);
                ec.value = cv.first;
                choices.push_back(ec);
            }
        }
    }

    auto emit_chunk = [&](const char tag[4], const void* payload, uint32_t len) {
        SageSchemaIffChunk ch;
        std::memcpy(ch.tag, tag, 4u);
        ch.byte_size = len;
        append_bytes(out_virt, &ch, sizeof(ch));
        append_bytes(out_virt, payload, len);
    };

    out_virt.clear();
    append_bytes(out_virt, SAGE_BIN1_MAGIC, 8u);

    std::vector<uint8_t> schm;
    uint32_t sc = (uint32_t)structs.size();
    uint32_t fc = (uint32_t)fields.size();
    append_bytes(schm, &sc, 4u);
    append_bytes(schm, &fc, 4u);
    append_bytes(schm, structs.data(), structs.size() * sizeof(SageSchemaStructDesc));
    append_bytes(schm, fields.data(), fields.size() * sizeof(SageSchemaFieldDesc));
    emit_chunk("SCHM", schm.data(), (uint32_t)schm.size());
    emit_chunk("DATA", data_sec.data(), (uint32_t)data_sec.size());
    emit_chunk("STRS", strs_sec.data(), (uint32_t)strs_sec.size());

    {
        std::vector<uint8_t> meta;
        uint32_t ver = SAGE_SCHEMA_META_VERSION;
        uint32_t ec = (uint32_t)choices.size();
        append_bytes(meta, &ver, 4u);
        append_bytes(meta, &sc, 4u);
        append_bytes(meta, &fc, 4u);
        append_bytes(meta, &ec, 4u);
        append_bytes(meta, smetas.data(), smetas.size() * sizeof(SageSchemaStructMeta));
        append_bytes(meta, fmetas.data(), fmetas.size() * sizeof(SageSchemaFieldMeta));
        if (!choices.empty())
            append_bytes(meta, choices.data(), choices.size() * sizeof(SageSchemaEnumChoice));
        emit_chunk("META", meta.data(), (uint32_t)meta.size());
    }

    uint64_t chks = pack_xxh64(out_virt.data(), out_virt.size());
    emit_chunk("CHKS", &chks, sizeof(chks));
    return true;
}

static bool build_pong_scene(std::vector<uint8_t>& out_virt) {
    SageWorldConfig wcfg = {};
    wcfg.max_entities = 16u;
    wcfg.fixed_step_seconds = 1.0f / 60.0f;
    wcfg.max_fixed_steps_per_frame = 8u;
    SageWorld* world = sage_ecs_world_create(&wcfg);
    if (!world) return false;

    SageEntity paddle = sage_ecs_entity_create(world);
    SageEntity ball = sage_ecs_entity_create(world);
    SageEntity walls[4];
    for (int i = 0; i < 4; ++i) walls[i] = sage_ecs_entity_create(world);

    SageTransform tr[6];
    SageRenderBinding rb[6];
    SagePhysicsBody pb[6];
    for (int i = 0; i < 6; ++i) {
        sage_transform_identity(&tr[i]);
        rb[i] = { 1u, 3u, 0u };
        pb[i] = {};
    }

    tr[0].position_m[0] = -6.5f; tr[0].scale[0] = 0.38f; tr[0].scale[1] = 1.8f;
    rb[0].material_id = 1u;
    pb[0].shape = SAGE_PHYSICS_SHAPE_BOX; pb[0].flags = SAGE_PHYSICS_BODY_KINEMATIC;
    pb[0].material_tag = 3u; pb[0].friction = 0.5f; pb[0].restitution = 0.85f;
    pb[0].dimensions_m[0] = 0.19f; pb[0].dimensions_m[1] = 0.9f; pb[0].dimensions_m[2] = 0.3f;

    tr[1].scale[0] = 0.72f; tr[1].scale[1] = 0.72f;
    rb[1].shader_id = 2u; rb[1].material_id = 2u;
    pb[1].shape = SAGE_PHYSICS_SHAPE_SPHERE; pb[1].material_tag = 2u;
    pb[1].mass_kg = 1.0f; pb[1].friction = 0.12f; pb[1].restitution = 0.96f;
    pb[1].dimensions_m[0] = 0.36f;

    const float wx[4] = {-7.8f, 7.8f, 0.0f, 0.0f};
    const float wy[4] = {0.0f, 0.0f, -4.3f, 4.3f};
    const float hx[4] = {0.2f, 0.2f, 7.6f, 7.6f};
    const float hy[4] = {4.5f, 4.5f, 0.2f, 0.2f};
    for (int i = 0; i < 4; ++i) {
        int k = i + 2;
        tr[k].position_m[0] = wx[i]; tr[k].position_m[1] = wy[i];
        tr[k].scale[0] = hx[i] * 2.0f; tr[k].scale[1] = hy[i] * 2.0f;
        pb[k].shape = SAGE_PHYSICS_SHAPE_BOX; pb[k].flags = SAGE_PHYSICS_BODY_STATIC;
        pb[k].material_tag = 1u; pb[k].friction = 0.4f; pb[k].restitution = 0.9f;
        pb[k].dimensions_m[0] = hx[i]; pb[k].dimensions_m[1] = hy[i]; pb[k].dimensions_m[2] = 0.5f;
    }

    SageEntity ents[6] = { paddle, ball, walls[0], walls[1], walls[2], walls[3] };
    for (int i = 0; i < 6; ++i) {
        sage_ecs_transform_set(world, ents[i], &tr[i]);
        sage_ecs_render_binding_set(world, ents[i], &rb[i]);
        sage_ecs_physics_body_set(world, ents[i], &pb[i]);
    }

    uint8_t* bytes = nullptr;
    size_t sz = 0u;
    SageResult res = sage_scene_serialize(world, nullptr, &bytes, &sz);
    sage_ecs_world_destroy(world);
    if (res != SAGE_OK || !bytes) return false;
    out_virt.assign(bytes, bytes + sz);
    sage_free(nullptr, bytes);
    return true;
}

/* =========================================================================
 * 6. M15 Materials (.mat.ini + glTF 2.0 KHR_materials_* -> SAGEMTL1)
 *    & Precomputed BSDF GGX DFG + Sheen LUT (32x32 RGBA16F SAGETEX1)
 * =========================================================================*/
static std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

static bool parse_bool_str(const std::string& v) {
    std::string l = to_lower_ascii(trim_str(v));
    return l == "1" || l == "true" || l == "yes" || l == "on";
}

static int parse_float_list(const std::string& s, float* out, int max_n) {
    int count = 0;
    const char* p = s.c_str();
    while (*p && count < max_n) {
        while (*p && (*p == ' ' || *p == '\t' || *p == ',' || *p == '[' || *p == ']')) ++p;
        if (!*p) break;
        char* end = nullptr;
        double val = std::strtod(p, &end);
        if (end == p) break;
        out[count++] = (float)val;
        p = end;
    }
    return count;
}

static bool json_find_key_value(const char* json, const char* key, const char** out_val) {
    if (!json || !key || !out_val) return false;
    std::string pat = std::string("\"") + key + "\"";
    const char* p = std::strstr(json, pat.c_str());
    while (p) {
        const char* q = p + pat.size();
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
        if (*q == ':') {
            ++q;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
            *out_val = q;
            return true;
        }
        p = std::strstr(q, pat.c_str());
    }
    return false;
}

static bool json_read_float(const char* json, const char* key, float* out_v) {
    const char* p = nullptr;
    if (!json_find_key_value(json, key, &p)) return false;
    char* end = nullptr;
    double v = std::strtod(p, &end);
    if (end == p) return false;
    *out_v = (float)v;
    return true;
}

static bool json_read_vec3(const char* json, const char* key, float out_v[3]) {
    const char* p = nullptr;
    if (!json_find_key_value(json, key, &p) || *p != '[') return false;
    ++p;
    float tmp[3] = { 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < 3; ++i) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') ++p;
        char* end = nullptr;
        double v = std::strtod(p, &end);
        if (end == p) return false;
        tmp[i] = (float)v;
        p = end;
    }
    out_v[0] = tmp[0]; out_v[1] = tmp[1]; out_v[2] = tmp[2];
    return true;
}

static void extract_gltf_material(const cgltf_material& gm, uint32_t idx, SageMaterialDesc& out) {
    out = sage_material_desc_default();
    if (gm.name && gm.name[0]) {
        std::snprintf(out.name, sizeof(out.name), "%s", gm.name);
    } else {
        std::snprintf(out.name, sizeof(out.name), "gltf_mat_%u", idx);
    }

    if (gm.has_pbr_metallic_roughness) {
        const auto& pbr = gm.pbr_metallic_roughness;
        out.base_color[0] = pbr.base_color_factor[0];
        out.base_color[1] = pbr.base_color_factor[1];
        out.base_color[2] = pbr.base_color_factor[2];
        out.opacity = pbr.base_color_factor[3];
        out.metallic = pbr.metallic_factor;
        out.roughness = pbr.roughness_factor;
    }

    out.emissive_color[0] = gm.emissive_factor[0];
    out.emissive_color[1] = gm.emissive_factor[1];
    out.emissive_color[2] = gm.emissive_factor[2];
    if (out.emissive_color[0] > 1e-4f || out.emissive_color[1] > 1e-4f || out.emissive_color[2] > 1e-4f) {
        out.emissive_strength = 1.0f;
    }

    if (gm.alpha_mode == cgltf_alpha_mode_opaque) {
        out.opacity = 1.0f;
    } else if (gm.alpha_mode == cgltf_alpha_mode_mask) {
        out.shading_flags |= SAGE_MAT_FLAG_ALPHA_CUTOUT;
        out.alpha_cutoff = gm.alpha_cutoff > 0.0f ? gm.alpha_cutoff : 0.5f;
    }
    if (gm.double_sided) out.shading_flags |= SAGE_MAT_FLAG_DOUBLE_SIDED;
    if (gm.normal_texture.texture && gm.normal_texture.scale > 0.0f) {
        out.normal_scale = gm.normal_texture.scale;
    }

    /* Native cgltf KHR_materials_* extensions (6 extensions) */
    if (gm.unlit) {
        out.shading_flags |= SAGE_MAT_FLAG_UNLIT;
    }
    if (gm.has_ior) {
        out.ior = gm.ior.ior;
    }
    if (gm.has_specular) {
        out.specular_ior_level = gm.specular.specular_factor;
        out.specular_tint[0] = gm.specular.specular_color_factor[0];
        out.specular_tint[1] = gm.specular.specular_color_factor[1];
        out.specular_tint[2] = gm.specular.specular_color_factor[2];
    }
    if (gm.has_transmission) {
        out.transmission = gm.transmission.transmission_factor;
    }
    if (gm.has_clearcoat) {
        out.coat_weight = gm.clearcoat.clearcoat_factor;
        out.coat_roughness = gm.clearcoat.clearcoat_roughness_factor;
    }
    if (gm.has_sheen) {
        out.sheen_color[0] = gm.sheen.sheen_color_factor[0];
        out.sheen_color[1] = gm.sheen.sheen_color_factor[1];
        out.sheen_color[2] = gm.sheen.sheen_color_factor[2];
        out.sheen_roughness = gm.sheen.sheen_roughness_factor;
        float smax = std::max(out.sheen_color[0], std::max(out.sheen_color[1], out.sheen_color[2]));
        out.sheen_weight = (smax > 1e-4f || gm.sheen.sheen_color_texture.texture != nullptr) ? 1.0f : 0.0f;
    }

    /* Extended KHR_materials_* extensions via cgltf raw JSON extension list (5 extensions) */
    bool has_volume = false;
    for (cgltf_size ei = 0u; ei < gm.extensions_count; ++ei) {
        const cgltf_extension& ext = gm.extensions[ei];
        if (!ext.name || !ext.data) continue;

        if (std::strcmp(ext.name, "KHR_materials_volume") == 0) {
            has_volume = true;
            float thickness = 0.0f;
            (void)json_read_float(ext.data, "thicknessFactor", &thickness);
            if (thickness <= 1e-4f) {
                out.shading_flags |= SAGE_MAT_FLAG_THIN_WALLED;
            } else {
                out.shading_flags &= ~SAGE_MAT_FLAG_THIN_WALLED;
            }
            float att_col[3] = { 1.0f, 1.0f, 1.0f };
            if (json_read_vec3(ext.data, "attenuationColor", att_col)) {
                out.attenuation_color[0] = att_col[0];
                out.attenuation_color[1] = att_col[1];
                out.attenuation_color[2] = att_col[2];
            }
            float att_dist = 0.0f;
            if (json_read_float(ext.data, "attenuationDistance", &att_dist) && att_dist > 0.0f) {
                out.attenuation_distance_m = att_dist;
            }
        } else if (std::strcmp(ext.name, "KHR_materials_iridescence") == 0) {
            float factor = 0.0f, ior = 1.3f, tmax = 400.0f;
            if (json_read_float(ext.data, "iridescenceFactor", &factor)) out.iridescence = factor;
            if (json_read_float(ext.data, "iridescenceIor", &ior)) out.iridescence_ior = ior;
            if (json_read_float(ext.data, "iridescenceThicknessMaximum", &tmax)) {
                out.iridescence_thickness_nm = tmax;
            } else {
                float tmin = 0.0f;
                if (json_read_float(ext.data, "iridescenceThicknessMinimum", &tmin)) {
                    out.iridescence_thickness_nm = tmin;
                }
            }
        } else if (std::strcmp(ext.name, "KHR_materials_anisotropy") == 0) {
            float strength = 0.0f, rot = 0.0f;
            if (json_read_float(ext.data, "anisotropyStrength", &strength)) out.anisotropy = strength;
            if (json_read_float(ext.data, "anisotropyRotation", &rot)) out.anisotropy_rotation = rot;
        } else if (std::strcmp(ext.name, "KHR_materials_dispersion") == 0) {
            float disp = 0.0f;
            if (json_read_float(ext.data, "dispersion", &disp)) out.dispersion = disp;
        } else if (std::strcmp(ext.name, "KHR_materials_emissive_strength") == 0) {
            float es = 1.0f;
            if (json_read_float(ext.data, "emissiveStrength", &es)) out.emissive_strength = es;
        }
    }

    /* Per glTF 2.0 spec: KHR_materials_transmission without KHR_materials_volume is thin-walled. */
    if (gm.has_transmission && !has_volume && out.transmission > 1e-4f) {
        out.shading_flags |= SAGE_MAT_FLAG_THIN_WALLED;
    }

    sage_material_sanitize(&out);
}

static bool pack_material_gltf(const std::string& gltf_path,
                               std::vector<uint8_t>& out_virt,
                               const PackDiagSink& diag) {
    cgltf_options opts = {};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&opts, gltf_path.c_str(), &data) != cgltf_result_success || !data) {
        diag.emit(SAGE_PACK_LOG_ERROR, gltf_path.c_str(), 0u, "cgltf_parse_file failed for material extraction");
        return false;
    }

    std::vector<SageMaterialDesc> mats;
    if (data->materials_count == 0u) {
        mats.push_back(sage_material_desc_default());
    } else {
        mats.resize(data->materials_count);
        for (cgltf_size i = 0u; i < data->materials_count; ++i) {
            extract_gltf_material(data->materials[i], (uint32_t)i, mats[i]);
        }
    }
    cgltf_free(data);

    uint8_t* blob = nullptr;
    size_t blob_sz = 0u;
    if (sage_material_serialize(mats.data(), (uint32_t)mats.size(), nullptr, &blob, &blob_sz) != SAGE_OK || !blob) {
        diag.emit(SAGE_PACK_LOG_ERROR, gltf_path.c_str(), 0u, "sage_material_serialize failed");
        return false;
    }
    out_virt.assign(blob, blob + blob_sz);
    sage_free(nullptr, blob);
    diag.emit(SAGE_PACK_LOG_INFO, gltf_path.c_str(), 0u,
              "[SAGEMTL1 glTF] extracted %u material(s) (%zu B)",
              (unsigned)mats.size(), out_virt.size());
    return true;
}

static bool pack_material_ini(const std::string& ini_path,
                              std::vector<uint8_t>& out_virt,
                              const PackDiagSink& diag) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(ini_path, raw)) {
        diag.emit(SAGE_PACK_LOG_ERROR, ini_path.c_str(), 0u, "cannot read material .mat.ini file");
        return false;
    }
    std::string text((const char*)raw.data(), raw.size());
    std::vector<SageMaterialDesc> mats;
    int cur = -1;
    uint32_t line_no = 0u;
    size_t pos = 0u;

    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = trim_str(nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos));
        pos = (nl == std::string::npos) ? text.size() : (nl + 1u);
        line_no++;
        /* Strip inline comments unless inside quotes */
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        if (line.front() == '[' && line.back() == ']') {
            std::string mname = trim_str(line.substr(1u, line.size() - 2u));
            SageMaterialDesc d = sage_material_desc_default();
            std::snprintf(d.name, sizeof(d.name), "%s", mname.c_str());
            mats.push_back(d);
            cur = (int)mats.size() - 1;
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos || cur < 0) continue;
        std::string k = to_lower_ascii(trim_str(line.substr(0u, eq)));
        std::string v = trim_str(line.substr(eq + 1u));
        if (v.size() >= 2u && v.front() == '"' && v.back() == '"') {
            v = v.substr(1u, v.size() - 2u);
        }
        if (k.empty() || v.empty()) continue;

        SageMaterialDesc& m = mats[(size_t)cur];
        float vec[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        auto fval = [&]() -> float { return (float)std::strtod(v.c_str(), nullptr); };
        auto uval = [&]() -> uint32_t { return (uint32_t)std::strtoul(v.c_str(), nullptr, 0); };

        if (k == "preset") {
            SageMaterialPreset pr = SAGE_MAT_PRESET_DEFAULT_CLAY;
            if (sage_material_preset_from_name(v.c_str(), &pr)) {
                char saved_name[SAGE_MATERIAL_NAME_CAPACITY];
                std::memcpy(saved_name, m.name, sizeof(saved_name));
                m = sage_material_preset(pr);
                if (saved_name[0] != '\0') std::memcpy(m.name, saved_name, sizeof(saved_name));
            } else {
                diag.emit(SAGE_PACK_LOG_WARN, ini_path.c_str(), line_no,
                          "unknown material preset '%s'", v.c_str());
            }
        } else if (k == "base_color") {
            if (parse_float_list(v, vec, 3) >= 3) { m.base_color[0] = vec[0]; m.base_color[1] = vec[1]; m.base_color[2] = vec[2]; }
        } else if (k == "base_weight") { m.base_weight = fval(); }
        else if (k == "metallic") { m.metallic = fval(); }
        else if (k == "roughness") { m.roughness = fval(); }
        else if (k == "diffuse_roughness") { m.diffuse_roughness = fval(); }
        else if (k == "anisotropy") { m.anisotropy = fval(); }
        else if (k == "anisotropy_rotation") { m.anisotropy_rotation = fval(); }
        else if (k == "ior") { m.ior = fval(); }
        else if (k == "specular_ior_level") { m.specular_ior_level = fval(); }
        else if (k == "specular_tint") {
            if (parse_float_list(v, vec, 3) >= 3) { m.specular_tint[0] = vec[0]; m.specular_tint[1] = vec[1]; m.specular_tint[2] = vec[2]; }
        } else if (k == "f82_tint") {
            if (parse_float_list(v, vec, 3) >= 3) { m.f82_tint[0] = vec[0]; m.f82_tint[1] = vec[1]; m.f82_tint[2] = vec[2]; }
        } else if (k == "coat_weight") { m.coat_weight = fval(); }
        else if (k == "coat_roughness") { m.coat_roughness = fval(); }
        else if (k == "coat_ior") { m.coat_ior = fval(); }
        else if (k == "coat_tint") {
            if (parse_float_list(v, vec, 3) >= 3) { m.coat_tint[0] = vec[0]; m.coat_tint[1] = vec[1]; m.coat_tint[2] = vec[2]; }
        } else if (k == "sheen_weight") { m.sheen_weight = fval(); }
        else if (k == "sheen_roughness") { m.sheen_roughness = fval(); }
        else if (k == "sheen_color") {
            if (parse_float_list(v, vec, 3) >= 3) { m.sheen_color[0] = vec[0]; m.sheen_color[1] = vec[1]; m.sheen_color[2] = vec[2]; }
        } else if (k == "iridescence") { m.iridescence = fval(); }
        else if (k == "iridescence_ior") { m.iridescence_ior = fval(); }
        else if (k == "iridescence_thickness_nm") { m.iridescence_thickness_nm = fval(); }
        else if (k == "transmission") { m.transmission = fval(); }
        else if (k == "transmission_roughness") { m.transmission_roughness = fval(); }
        else if (k == "attenuation_color") {
            if (parse_float_list(v, vec, 3) >= 3) { m.attenuation_color[0] = vec[0]; m.attenuation_color[1] = vec[1]; m.attenuation_color[2] = vec[2]; }
        } else if (k == "attenuation_distance_m") { m.attenuation_distance_m = fval(); }
        else if (k == "dispersion") { m.dispersion = fval(); }
        else if (k == "subsurface_weight") { m.subsurface_weight = fval(); }
        else if (k == "subsurface_color") {
            if (parse_float_list(v, vec, 3) >= 3) { m.subsurface_color[0] = vec[0]; m.subsurface_color[1] = vec[1]; m.subsurface_color[2] = vec[2]; }
        } else if (k == "subsurface_radius_m") {
            if (parse_float_list(v, vec, 3) >= 3) { m.subsurface_radius_m[0] = vec[0]; m.subsurface_radius_m[1] = vec[1]; m.subsurface_radius_m[2] = vec[2]; }
        } else if (k == "subsurface_scale_m") { m.subsurface_scale_m = fval(); }
        else if (k == "subsurface_anisotropy") { m.subsurface_anisotropy = fval(); }
        else if (k == "emissive_color") {
            if (parse_float_list(v, vec, 3) >= 3) { m.emissive_color[0] = vec[0]; m.emissive_color[1] = vec[1]; m.emissive_color[2] = vec[2]; }
        } else if (k == "emissive_strength") { m.emissive_strength = fval(); }
        else if (k == "opacity") { m.opacity = fval(); }
        else if (k == "alpha_cutoff") { m.alpha_cutoff = fval(); if (m.alpha_cutoff > 0.0f) m.shading_flags |= SAGE_MAT_FLAG_ALPHA_CUTOUT; }
        else if (k == "ao") { m.ao = fval(); }
        else if (k == "double_sided") { if (parse_bool_str(v)) m.shading_flags |= SAGE_MAT_FLAG_DOUBLE_SIDED; else m.shading_flags &= ~SAGE_MAT_FLAG_DOUBLE_SIDED; }
        else if (k == "thin_walled") { if (parse_bool_str(v)) m.shading_flags |= SAGE_MAT_FLAG_THIN_WALLED; else m.shading_flags &= ~SAGE_MAT_FLAG_THIN_WALLED; }
        else if (k == "alpha_cutout") { if (parse_bool_str(v)) m.shading_flags |= SAGE_MAT_FLAG_ALPHA_CUTOUT; else m.shading_flags &= ~SAGE_MAT_FLAG_ALPHA_CUTOUT; }
        else if (k == "unlit") { if (parse_bool_str(v)) m.shading_flags |= SAGE_MAT_FLAG_UNLIT; else m.shading_flags &= ~SAGE_MAT_FLAG_UNLIT; }
        else if (k == "multiscatter") { if (parse_bool_str(v)) m.shading_flags |= SAGE_MAT_FLAG_MULTISCATTER; else m.shading_flags &= ~SAGE_MAT_FLAG_MULTISCATTER; }
        else if (k == "decal") { if (parse_bool_str(v)) m.shading_flags |= SAGE_MAT_FLAG_DECAL; else m.shading_flags &= ~SAGE_MAT_FLAG_DECAL; }
        else if (k == "albedo_tex") { m.albedo_tex = uval(); }
        else if (k == "orm_tex") { m.orm_tex = uval(); }
        else if (k == "normal_tex") { m.normal_tex = uval(); }
        else if (k == "emissive_tex") { m.emissive_tex = uval(); }
        else if (k == "transmission_tex") { m.transmission_tex = uval(); }
        else if (k == "thickness_tex") { m.thickness_tex = uval(); }
        else if (k == "coat_tex") { m.coat_tex = uval(); }
        else if (k == "sheen_tex") { m.sheen_tex = uval(); }
        else if (k == "anisotropy_tex") { m.anisotropy_tex = uval(); }
        else if (k == "normal_scale") { m.normal_scale = fval(); }
        else if (k == "uv_scale") { if (parse_float_list(v, vec, 2) >= 2) { m.uv_scale[0] = vec[0]; m.uv_scale[1] = vec[1]; } }
        else if (k == "uv_offset") { if (parse_float_list(v, vec, 2) >= 2) { m.uv_offset[0] = vec[0]; m.uv_offset[1] = vec[1]; } }
        else if (k == "density_kg_m3") { m.density_kg_m3 = fval(); }
        else if (k == "friction_static") { m.friction_static = fval(); }
        else if (k == "friction_dynamic") { m.friction_dynamic = fval(); }
        else if (k == "restitution") { m.restitution = fval(); }
        else if (k == "wetness_porosity") { m.wetness_porosity = fval(); }
        else if (k == "audio_material_tag") { m.audio_material_tag = uval(); }
        else if (k == "acoustic_absorption") { m.acoustic_absorption = fval(); }
    }

    if (mats.empty()) {
        diag.emit(SAGE_PACK_LOG_ERROR, ini_path.c_str(), 0u, "no [Material] sections found in .mat.ini");
        return false;
    }
    for (auto& m : mats) sage_material_sanitize(&m);

    uint8_t* blob = nullptr;
    size_t blob_sz = 0u;
    if (sage_material_serialize(mats.data(), (uint32_t)mats.size(), nullptr, &blob, &blob_sz) != SAGE_OK || !blob) {
        diag.emit(SAGE_PACK_LOG_ERROR, ini_path.c_str(), 0u, "sage_material_serialize failed");
        return false;
    }
    out_virt.assign(blob, blob + blob_sz);
    sage_free(nullptr, blob);
    diag.emit(SAGE_PACK_LOG_INFO, ini_path.c_str(), 0u,
              "[SAGEMTL1 ini] packed %u material(s) (%zu B)",
              (unsigned)mats.size(), out_virt.size());
    return true;
}

static bool pack_material_auto(const std::string& src_path,
                               std::vector<uint8_t>& out_virt,
                               const PackDiagSink& diag) {
    std::string ext = to_lower_ascii(fs::path(src_path).extension().string());
    if (ext == ".gltf" || ext == ".glb") {
        return pack_material_gltf(src_path, out_virt, diag);
    }
    return pack_material_ini(src_path, out_virt, diag);
}

static uint16_t pack_f32_to_f16(float f) {
    if (!std::isfinite(f) || f <= 0.0f) return 0u;
    if (f > 65504.0f) f = 65504.0f;
    uint32_t x = 0u;
    std::memcpy(&x, &f, sizeof(x));
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x00800000u) >> (uint32_t)(1 - exp);
        return (uint16_t)(sign | ((mant + 0x00001000u) >> 13));
    }
    if (exp >= 31) return (uint16_t)(sign | 0x7BFFu);
    uint32_t rounded = mant + 0x00001000u;
    if (rounded >= 0x00800000u) {
        rounded = 0u;
        exp++;
        if (exp >= 31) return (uint16_t)(sign | 0x7BFFu);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (rounded >> 13));
}

static bool pack_bsdf_lut(std::vector<uint8_t>& out_virt,
                          std::vector<uint8_t>& out_phys,
                          const PackDiagSink& diag) {
    const uint32_t kDim = 32u;
    const uint32_t kSamples = 128u;
    std::vector<float> rgba32f((size_t)kDim * kDim * 4u, 0.0f);
    if (sage_bsdf_bake_dfg_sheen_lut(kDim, kDim, kSamples, rgba32f.data()) != SAGE_OK) {
        diag.emit(SAGE_PACK_LOG_ERROR, "bsdf_lut", 0u, "sage_bsdf_bake_dfg_sheen_lut failed");
        return false;
    }

    std::vector<uint16_t> rgba16f(rgba32f.size());
    for (size_t i = 0u; i < rgba32f.size(); ++i) {
        rgba16f[i] = pack_f32_to_f16(rgba32f[i]);
    }

    out_virt.clear();
    out_phys.clear(); /* 100% resident in virtual page (~8 KiB) for zero-stall startup! */

    SageTexture2Header hdr = {};
    std::memcpy(hdr.magic, SAGE_TEX2_MAGIC, 8u);
    hdr.width = kDim;
    hdr.height = kDim;
    hdr.mip_count = 1u;
    hdr.tail_first_mip = 0u;
    hdr.rgba_format = (uint32_t)SAGE_GPU_FORMAT_RGBA16_FLOAT;
    hdr.astc_format = (uint32_t)SAGE_GPU_FORMAT_UNDEFINED;
    hdr.bcn_format  = (uint32_t)SAGE_GPU_FORMAT_UNDEFINED;
    hdr.flags = 1u; /* Bit 0: precomputed virtual LUT */

    SageTexture2Mip mip = {};
    mip.width = kDim;
    mip.height = kDim;
    mip.in_physical = 0u;
    mip.rgba_offset = (uint32_t)(sizeof(hdr) + sizeof(mip));
    mip.rgba_size = (uint32_t)(rgba16f.size() * sizeof(uint16_t));

    append_bytes(out_virt, &hdr, sizeof(hdr));
    append_bytes(out_virt, &mip, sizeof(mip));
    append_bytes(out_virt, rgba16f.data(), rgba16f.size() * sizeof(uint16_t));
    diag.emit(SAGE_PACK_LOG_INFO, "luts/bsdf_ggx_sheen", 0u,
              "[SAGETEX1 LUT] baked %ux%u RGBA16F GGX+Sheen LUT (%zu B virtual)",
              kDim, kDim, out_virt.size());
    return true;
}

static bool pack_sss_lut(std::vector<uint8_t>& out_virt,
                         std::vector<uint8_t>& out_phys,
                         const PackDiagSink& diag) {
    const uint32_t kDim = 32u;
    std::vector<float> rgba32f((size_t)kDim * kDim * 4u, 0.0f);
    if (sage_bssrdf_bake_preintegrated_lut(kDim, kDim, rgba32f.data()) != SAGE_OK) {
        diag.emit(SAGE_PACK_LOG_ERROR, "sss_lut", 0u, "sage_bssrdf_bake_preintegrated_lut failed");
        return false;
    }

    std::vector<uint16_t> rgba16f(rgba32f.size());
    for (size_t i = 0u; i < rgba32f.size(); ++i) {
        rgba16f[i] = pack_f32_to_f16(rgba32f[i]);
    }

    out_virt.clear();
    out_phys.clear();

    SageTexture2Header hdr = {};
    std::memcpy(hdr.magic, SAGE_TEX2_MAGIC, 8u);
    hdr.width = kDim;
    hdr.height = kDim;
    hdr.mip_count = 1u;
    hdr.tail_first_mip = 0u;
    hdr.rgba_format = (uint32_t)SAGE_GPU_FORMAT_RGBA16_FLOAT;
    hdr.astc_format = (uint32_t)SAGE_GPU_FORMAT_UNDEFINED;
    hdr.bcn_format  = (uint32_t)SAGE_GPU_FORMAT_UNDEFINED;
    hdr.flags = 1u;

    SageTexture2Mip mip = {};
    mip.width = kDim;
    mip.height = kDim;
    mip.in_physical = 0u;
    mip.rgba_offset = (uint32_t)(sizeof(hdr) + sizeof(mip));
    mip.rgba_size = (uint32_t)(rgba16f.size() * sizeof(uint16_t));

    append_bytes(out_virt, &hdr, sizeof(hdr));
    append_bytes(out_virt, &mip, sizeof(mip));
    append_bytes(out_virt, rgba16f.data(), rgba16f.size() * sizeof(uint16_t));
    diag.emit(SAGE_PACK_LOG_INFO, "luts/bssrdf_preintegrated", 0u,
              "[SAGETEX1 LUT] baked %ux%u RGBA16F Pre-Integrated Burley SSS LUT (%zu B virtual)",
              kDim, kDim, out_virt.size());
    return true;
}

/* =========================================================================
 * 7. M16 S2L (SAGE Shader Language) Transpiler & Offline HDRI IBL Baker
 * =========================================================================*/
static std::vector<std::string> split_csv_args(const std::string& inside) {
    std::vector<std::string> out;
    size_t start = 0u;
    while (start <= inside.size()) {
        size_t comma = inside.find(',', start);
        if (comma == std::string::npos) {
            std::string tok = trim_str(inside.substr(start));
            if (!tok.empty()) out.push_back(tok);
            break;
        }
        std::string tok = trim_str(inside.substr(start, comma - start));
        if (!tok.empty()) out.push_back(tok);
        start = comma + 1u;
    }
    return out;
}

static bool parse_s2l_directive(const std::string& line,
                                const char* name,
                                std::vector<std::string>& out_args,
                                std::string& out_tail) {
    size_t nlen = std::strlen(name);
    if (line.size() < nlen || line.compare(0u, nlen, name) != 0) return false;
    size_t lp = line.find('(', nlen);
    size_t rp = (lp != std::string::npos) ? line.find(')', lp + 1u) : std::string::npos;
    if (lp == std::string::npos || rp == std::string::npos) return false;
    out_args = split_csv_args(line.substr(lp + 1u, rp - lp - 1u));
    out_tail = trim_str(line.substr(rp + 1u));
    return true;
}

static bool expand_s2l_includes_rec(const std::string& path,
                                    std::set<std::string>& active,
                                    std::string& out_src,
                                    const PackDiagSink& diag) {
    if (!active.insert(path).second) return true;
    std::vector<uint8_t> raw;
    if (!read_file_bytes(path, raw)) {
        diag.emit(SAGE_PACK_LOG_ERROR, path.c_str(), 0u, "cannot read S2L shader source");
        return false;
    }
    std::string text((const char*)raw.data(), raw.size());
    fs::path base_dir = fs::path(path).parent_path();
    size_t pos = 0u;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string raw_line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? text.size() : (nl + 1u);
        std::string trimmed = trim_str(raw_line);
        if (trimmed.rfind("#include", 0) == 0) {
            size_t q0 = trimmed.find('"');
            size_t q1 = (q0 != std::string::npos) ? trimmed.find('"', q0 + 1u) : std::string::npos;
            if (q0 != std::string::npos && q1 != std::string::npos && q1 > q0 + 1u) {
                std::string inc = trimmed.substr(q0 + 1u, q1 - q0 - 1u);
                if (!expand_s2l_includes_rec((base_dir / inc).string(), active, out_src, diag)) {
                    return false;
                }
                continue;
            }
        }
        out_src += raw_line;
        out_src.push_back('\n');
    }
    active.erase(path);
    return true;
}

static bool transpile_s2l_string(const std::string& s2l_src,
                                 const std::string& stage_str,
                                 SageS2lTarget target,
                                 const std::string& defines_csv,
                                 std::string& out_glsl) {
    (void)stage_str;
    out_glsl.clear();
    out_glsl.reserve(s2l_src.size() + 512u);

    if (target == SAGE_S2L_TARGET_VULKAN_450) {
        out_glsl += "#version 450\n";
        out_glsl += "#define S2L_VULKAN 1\n";
        out_glsl += "#define S2L_INSTANCE_ID gl_InstanceIndex\n";
        out_glsl += "#define S2L_VERTEX_ID gl_VertexIndex\n";
    } else if (target == SAGE_S2L_TARGET_GLSL_330) {
        out_glsl += "#version 330 core\n";
        out_glsl += "#define S2L_GL330 1\n";
        out_glsl += "#define S2L_INSTANCE_ID gl_InstanceID\n";
        out_glsl += "#define S2L_VERTEX_ID gl_VertexID\n";
    } else {
        out_glsl += "#version 310 es\n";
        out_glsl += "precision highp float;\n";
        out_glsl += "precision highp int;\n";
        out_glsl += "precision highp sampler2D;\n"; /* M24/M25 float data textures via texelFetch */
        out_glsl += "#define S2L_ESSL310 1\n";
        out_glsl += "#define S2L_INSTANCE_ID gl_InstanceID\n";
        out_glsl += "#define S2L_VERTEX_ID gl_VertexID\n";
    }

    if (!defines_csv.empty()) {
        std::vector<std::string> defs = split_csv_args(defines_csv);
        for (const auto& d : defs) {
            size_t eq = d.find('=');
            if (eq != std::string::npos) {
                std::string k = trim_str(d.substr(0u, eq));
                std::string v = trim_str(d.substr(eq + 1u));
                if (!k.empty()) out_glsl += "#define " + k + " " + (v.empty() ? "1" : v) + "\n";
            } else if (!d.empty()) {
                out_glsl += "#define " + d + " 1\n";
            }
        }
    }

    size_t pos = 0u;
    while (pos < s2l_src.size()) {
        size_t nl = s2l_src.find('\n', pos);
        std::string raw_line = (nl == std::string::npos) ? s2l_src.substr(pos) : s2l_src.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? s2l_src.size() : (nl + 1u);
        std::string trimmed = trim_str(raw_line);

        if (trimmed == "@s2l_early_z" || trimmed == "@s2l_early_z;") {
            if (target != SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "layout(early_fragment_tests) in;\n";
            }
            continue;
        }

        std::vector<std::string> args;
        std::string tail;
        if (parse_s2l_directive(trimmed, "@s2l_ubo", args, tail) && args.size() >= 2u) {
            if (target == SAGE_S2L_TARGET_VULKAN_450) {
                out_glsl += "layout(set = 0, binding = " + args[0] + ") uniform " + args[1] + " " + tail + "\n";
            } else if (target == SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "layout(std140) uniform " + args[1] + " " + tail + "\n";
            } else {
                out_glsl += "layout(std140, binding = " + args[0] + ") uniform " + args[1] + " " + tail + "\n";
            }
            continue;
        }
        if (parse_s2l_directive(trimmed, "@s2l_push", args, tail) && args.size() >= 1u) {
            if (target == SAGE_S2L_TARGET_VULKAN_450) {
                out_glsl += "layout(push_constant) uniform " + args[0] + " " + tail + "\n";
            } else if (target == SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "layout(std140) uniform SagePushConstants " + tail + "\n";
            } else {
                out_glsl += "layout(std140, binding = 7) uniform SagePushConstants " + tail + "\n";
            }
            continue;
        }
        if (parse_s2l_directive(trimmed, "@s2l_tex2d", args, tail) && args.size() >= 2u) {
            if (target == SAGE_S2L_TARGET_VULKAN_450) {
                out_glsl += "layout(set = 0, binding = " + args[0] + ") uniform sampler2D " + args[1] + ";\n";
            } else if (target == SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "uniform sampler2D " + args[1] + ";\n";
            } else {
                out_glsl += "layout(binding = " + args[0] + ") uniform sampler2D " + args[1] + ";\n";
            }
            continue;
        }
        if (parse_s2l_directive(trimmed, "@s2l_attr", args, tail) && args.size() >= 3u) {
            out_glsl += "layout(location = " + args[0] + ") in " + args[1] + " " + args[2] + ";\n";
            continue;
        }
        if (parse_s2l_directive(trimmed, "@s2l_frag_out", args, tail) && args.size() >= 3u) {
            if (target == SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "out " + args[1] + " " + args[2] + ";\n";
            } else {
                out_glsl += "layout(location = " + args[0] + ") out " + args[1] + " " + args[2] + ";\n";
            }
            continue;
        }
        if (parse_s2l_directive(trimmed, "@s2l_in", args, tail) && args.size() >= 3u) {
            if (target == SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "in " + args[1] + " " + args[2] + ";\n";
            } else {
                out_glsl += "layout(location = " + args[0] + ") in " + args[1] + " " + args[2] + ";\n";
            }
            continue;
        }
        if (parse_s2l_directive(trimmed, "@s2l_out", args, tail) && args.size() >= 3u) {
            if (target == SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "out " + args[1] + " " + args[2] + ";\n";
            } else {
                out_glsl += "layout(location = " + args[0] + ") out " + args[1] + " " + args[2] + ";\n";
            }
            continue;
        }
        if (parse_s2l_directive(trimmed, "@s2l_flat_in", args, tail) && args.size() >= 3u) {
            if (target == SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "flat in " + args[1] + " " + args[2] + ";\n";
            } else {
                out_glsl += "layout(location = " + args[0] + ") flat in " + args[1] + " " + args[2] + ";\n";
            }
            continue;
        }
        if (parse_s2l_directive(trimmed, "@s2l_flat_out", args, tail) && args.size() >= 3u) {
            if (target == SAGE_S2L_TARGET_GLSL_330) {
                out_glsl += "flat out " + args[1] + " " + args[2] + ";\n";
            } else {
                out_glsl += "layout(location = " + args[0] + ") flat out " + args[1] + " " + args[2] + ";\n";
            }
            continue;
        }

        out_glsl += raw_line;
        out_glsl.push_back('\n');
    }
    return true;
}

static bool pack_s2l_shader(const std::string& glslc_bin,
                            const std::string& stage_str,
                            const std::string& s2l_path,
                            const std::string& defines_csv,
                            std::vector<uint8_t>& out_virt,
                            const PackDiagSink& diag) {
    std::set<std::string> active;
    std::string expanded;
    if (!expand_s2l_includes_rec(s2l_path, active, expanded, diag)) return false;

    std::string glsl450, glsl330, essl310;
    if (!transpile_s2l_string(expanded, stage_str, SAGE_S2L_TARGET_VULKAN_450, defines_csv, glsl450) ||
        !transpile_s2l_string(expanded, stage_str, SAGE_S2L_TARGET_GLSL_330, defines_csv, glsl330) ||
        !transpile_s2l_string(expanded, stage_str, SAGE_S2L_TARGET_ESSL_310, defines_csv, essl310)) {
        diag.emit(SAGE_PACK_LOG_ERROR, s2l_path.c_str(), 0u, "S2L transpilation failed");
        return false;
    }

    static std::atomic<uint64_t> s_s2l_tmp{0u};
    uint64_t tid = s_s2l_tmp.fetch_add(1u);
    std::string base_tmp = "/tmp/sage_s2l_" +
                           std::to_string((unsigned long long)pack_xxh64_str(s2l_path + defines_csv)) + "_" +
                           std::to_string((unsigned long long)tid);
    std::string p450 = base_tmp + ".vk.glsl";
    std::string p330 = base_tmp + ".gl330.glsl";
    std::string p310 = base_tmp + ".essl310.glsl";

    auto write_str = [](const std::string& p, const std::string& s) -> bool {
        FILE* f = std::fopen(p.c_str(), "wb");
        if (!f) return false;
        bool ok = (std::fwrite(s.data(), 1, s.size(), f) == s.size());
        std::fclose(f);
        return ok;
    };
    if (!write_str(p450, glsl450) || !write_str(p330, glsl330) || !write_str(p310, essl310)) {
        diag.emit(SAGE_PACK_LOG_ERROR, s2l_path.c_str(), 0u, "failed to write temp S2L outputs");
        return false;
    }

    bool ok = pack_shader(glslc_bin, stage_str, p450, p330, p310, out_virt, diag);
    if (std::getenv("SAGE_S2L_KEEP")) {
        std::fprintf(stderr, "[S2L KEEP] %s %s %s\n", p450.c_str(), p330.c_str(), p310.c_str());
    } else {
        std::remove(p450.c_str());
        std::remove(p330.c_str());
        std::remove(p310.c_str());
    }
    if (ok) {
        diag.emit(SAGE_PACK_LOG_INFO, s2l_path.c_str(), 0u,
                  "[S2L %s%s%s] compiled -> SPIR-V + GLSL330 + ESSL310 (%zu B)",
                  stage_str.c_str(),
                  defines_csv.empty() ? "" : " ",
                  defines_csv.c_str(),
                  out_virt.size());
    }
    return ok;
}

static bool pack_ibl(const std::string& source_spec,
                     std::vector<uint8_t>& out_virt,
                     std::vector<uint8_t>& out_phys,
                     const PackDiagSink& diag) {
    std::vector<float> src_rgba;
    uint32_t src_w = 0u, src_h = 0u;

    if (source_spec.rfind("procedural:", 0) == 0) {
        std::string kind = to_lower_ascii(source_spec.substr(11u));
        int32_t style = (kind == "outdoor" || kind == "sky") ? 1 : 0;
        src_w = 128u;
        src_h = 64u;
        src_rgba.resize((size_t)src_w * src_h * 4u);
        if (sage_ibl_generate_procedural_hdr(style, src_w, src_h, src_rgba.data()) != SAGE_OK) {
            diag.emit(SAGE_PACK_LOG_ERROR, source_spec.c_str(), 0u, "procedural HDRI generation failed");
            return false;
        }
    } else {
        int iw = 0, ih = 0, ic = 0;
        float* loaded = stbi_loadf(source_spec.c_str(), &iw, &ih, &ic, 4);
        if (!loaded || iw < 2 || ih < 2) {
            diag.emit(SAGE_PACK_LOG_ERROR, source_spec.c_str(), 0u, "stbi_loadf failed for HDRI");
            return false;
        }
        src_w = (uint32_t)iw;
        src_h = (uint32_t)ih;
        src_rgba.assign(loaded, loaded + (size_t)src_w * src_h * 4u);
        stbi_image_free(loaded);
    }

    const uint32_t irr_w = 64u, irr_h = 32u;
    const uint32_t rad_w = 128u, rad_h = 64u;
    const uint32_t rad_mips = 5u;

    size_t total_rad_texels = 0u;
    {
        uint32_t mw = rad_w, mh = rad_h;
        for (uint32_t m = 0u; m < rad_mips; ++m) {
            total_rad_texels += (size_t)mw * (size_t)mh;
            mw = mw > 1u ? mw / 2u : 1u;
            mh = mh > 1u ? mh / 2u : 1u;
        }
    }

    std::vector<uint16_t> irr_f16((size_t)irr_w * irr_h * 4u, 0u);
    std::vector<uint16_t> rad_f16(total_rad_texels * 4u, 0u);
    if (sage_ibl_convolve_equirect_f32(src_rgba.data(), src_w, src_h,
                                       irr_w, irr_h, 64u, irr_f16.data(),
                                       rad_w, rad_h, rad_mips, 48u, rad_f16.data()) != SAGE_OK) {
        diag.emit(SAGE_PACK_LOG_ERROR, source_spec.c_str(), 0u, "IBL convolution failed");
        return false;
    }

    SageIblHeader hdr = {};
    std::memcpy(hdr.magic, SAGE_IBL1_MAGIC, 8u);
    hdr.version = SAGE_IBL1_VERSION;
    hdr.irr_width = irr_w;
    hdr.irr_height = irr_h;
    hdr.irr_offset = (uint32_t)sizeof(hdr);
    hdr.irr_size = (uint32_t)(irr_f16.size() * sizeof(uint16_t));
    hdr.rad_width = rad_w;
    hdr.rad_height = rad_h;
    hdr.rad_mip_count = rad_mips;

    out_virt.clear();
    out_phys.clear();
    size_t texel_off = 0u;
    uint32_t mw = rad_w, mh = rad_h;
    for (uint32_t m = 0u; m < rad_mips; ++m) {
        size_t sz = (size_t)mw * (size_t)mh * 8u;
        pad_align(out_phys, 16u);
        hdr.rad_mips[m].width = mw;
        hdr.rad_mips[m].height = mh;
        hdr.rad_mips[m].data_offset = (uint32_t)out_phys.size();
        hdr.rad_mips[m].data_size = (uint32_t)sz;
        hdr.rad_mips[m].roughness = (rad_mips > 1u) ? ((float)m / (float)(rad_mips - 1u)) : 0.0f;
        append_bytes(out_phys, rad_f16.data() + texel_off * 4u, sz);
        texel_off += (size_t)mw * (size_t)mh;
        mw = mw > 1u ? mw / 2u : 1u;
        mh = mh > 1u ? mh / 2u : 1u;
    }

    append_bytes(out_virt, &hdr, sizeof(hdr));
    append_bytes(out_virt, irr_f16.data(), irr_f16.size() * sizeof(uint16_t));
    diag.emit(SAGE_PACK_LOG_INFO, source_spec.c_str(), 0u,
              "[SAGEIBL1] convolved irr=%ux%u (%zu B virt) + rad=%ux%ux%u (%zu B phys)",
              irr_w, irr_h, out_virt.size(), rad_w, rad_h, rad_mips, out_phys.size());
    return true;
}

/* =========================================================================
 * M24: SAGEPRB1 irradiance probe volume baker (`--probe <vpath> <spec.ini>`)
 *
 * The spec is a small INI-like scene description:
 *   scene = path/to/scene.gltf|.obj|.sagebistro   (repeatable; mesh= also works)
 *   bounds_min = x,y,z      bounds_max = x,y,z
 *   grid = nx,ny,nz         oct = 8      face = 8
 *   spp = 32                bounces = 4  depth_rays = 4
 *   sky_zenith = r,g,b      sky_horizon = r,g,b
 *   sun_dir = x,y,z         sun_color = r,g,b     sun_intensity = 1
 * The bake runs through sage_probe_bake_volume (sage_rt CPU reference); the
 * resulting volume is packed as SAGE_ASSET_PROBE and streamable per cell.
 * =========================================================================*/
struct ProbeBakeSpec {
    std::vector<std::string> scenes;
    SageProbeBakeConfig cfg;
};

static std::string probe_trim(std::string v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\r')) v.erase(v.begin());
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) v.pop_back();
    return v;
}

static bool probe_parse_floats(const std::string& text, float* out, int count) {
    const char* p = text.c_str();
    for (int i = 0; i < count; ++i) {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        char* end = nullptr;
        float v = std::strtof(p, &end);
        if (end == p) return false;
        out[i] = v;
        p = end;
    }
    return true;
}

static bool probe_parse_uints(const std::string& text, uint32_t* out, int count) {
    const char* p = text.c_str();
    for (int i = 0; i < count; ++i) {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        char* end = nullptr;
        long v = std::strtol(p, &end, 10);
        if (end == p || v < 0) return false;
        out[i] = (uint32_t)v;
        p = end;
    }
    return true;
}

static bool parse_probe_spec(const std::string& spec_path,
                             ProbeBakeSpec& out,
                             const PackDiagSink& diag) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(spec_path, raw)) {
        diag.emit(SAGE_PACK_LOG_ERROR, spec_path.c_str(), 0u, "cannot read probe spec");
        return false;
    }
    out.scenes.clear();
    out.cfg = sage_probe_bake_config_default();
    std::string text((const char*)raw.data(), raw.size());
    fs::path base = fs::path(spec_path).parent_path();
    size_t start = 0u;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        std::string line = (end == std::string::npos) ? text.substr(start)
                                                      : text.substr(start, end - start);
        if (end == std::string::npos) start = text.size() + 1u;
        else start = end + 1u;
        line = probe_trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = probe_trim(line.substr(0u, eq));
        std::string val = probe_trim(line.substr(eq + 1u));
        for (auto& c : key) c = (char)std::tolower((unsigned char)c);
        bool ok = true;
        if (key == "scene" || key == "mesh" || key == "source") {
            fs::path p = val;
            if (p.is_relative()) p = base / p;
            out.scenes.push_back(p.string());
        } else if (key == "bounds_min") {
            ok = probe_parse_floats(val, out.cfg.bounds_min, 3);
        } else if (key == "bounds_max") {
            ok = probe_parse_floats(val, out.cfg.bounds_max, 3);
        } else if (key == "grid") {
            uint32_t g[3] = { 0, 0, 0 };
            ok = probe_parse_uints(val, g, 3);
            out.cfg.dim_x = g[0]; out.cfg.dim_y = g[1]; out.cfg.dim_z = g[2];
        } else if (key == "oct") {
            out.cfg.oct_depth = (uint32_t)std::strtoul(val.c_str(), nullptr, 10);
        } else if (key == "face" || key == "face_resolution") {
            out.cfg.face_resolution = (uint32_t)std::strtoul(val.c_str(), nullptr, 10);
        } else if (key == "spp" || key == "samples") {
            out.cfg.samples_per_pixel = (uint32_t)std::strtoul(val.c_str(), nullptr, 10);
        } else if (key == "bounces") {
            out.cfg.max_bounces = (uint32_t)std::strtoul(val.c_str(), nullptr, 10);
        } else if (key == "depth_rays") {
            out.cfg.depth_rays = (uint32_t)std::strtoul(val.c_str(), nullptr, 10);
        } else if (key == "sky_zenith") {
            ok = probe_parse_floats(val, out.cfg.sky_zenith, 3);
        } else if (key == "sky_horizon") {
            ok = probe_parse_floats(val, out.cfg.sky_horizon, 3);
        } else if (key == "sun_dir" || key == "sun_direction") {
            ok = probe_parse_floats(val, out.cfg.sun_direction, 3);
        } else if (key == "sun_color") {
            ok = probe_parse_floats(val, out.cfg.sun_color, 3);
        } else if (key == "sun_intensity") {
            out.cfg.sun_intensity = std::strtof(val.c_str(), nullptr);
        } else if (key == "clearance") {
            out.cfg.probe_clearance = std::strtof(val.c_str(), nullptr);
        }
        if (!ok) {
            diag.emit(SAGE_PACK_LOG_ERROR, spec_path.c_str(), 0u,
                      "invalid probe spec value for '%s'", key.c_str());
            return false;
        }
    }
    if (out.scenes.empty()) {
        diag.emit(SAGE_PACK_LOG_ERROR, spec_path.c_str(), 0u, "probe spec has no scene/mesh");
        return false;
    }
    return true;
}

static void probe_transform_positions(std::vector<SageMeshVertex>& verts, const cgltf_float m[16]) {
    bool identity = std::fabs(m[0] - 1.0f) < 1e-8f && std::fabs(m[5] - 1.0f) < 1e-8f &&
                    std::fabs(m[10] - 1.0f) < 1e-8f && std::fabs(m[15] - 1.0f) < 1e-8f &&
                    std::fabs(m[4]) < 1e-8f && std::fabs(m[8]) < 1e-8f && std::fabs(m[12]) < 1e-8f &&
                    std::fabs(m[1]) < 1e-8f && std::fabs(m[9]) < 1e-8f && std::fabs(m[13]) < 1e-8f &&
                    std::fabs(m[2]) < 1e-8f && std::fabs(m[6]) < 1e-8f && std::fabs(m[14]) < 1e-8f;
    if (identity) return;
    for (auto& v : verts) {
        float x = v.position[0], y = v.position[1], z = v.position[2];
        v.position[0] = m[0] * x + m[4] * y + m[8] * z + m[12];
        v.position[1] = m[1] * x + m[5] * y + m[9] * z + m[13];
        v.position[2] = m[2] * x + m[6] * y + m[10] * z + m[14];
    }
}

static SageMaterialHandle probe_add_material(SageMaterialLib* lib, SageMaterialDesc& md, uint32_t* serial) {
    std::snprintf(md.name, sizeof(md.name), "pb_mat_%u", (*serial)++);
    SageMaterialHandle h = 0;
    if (sage_material_lib_add(lib, &md, &h) != SAGE_OK) return 0;
    return h;
}

static bool add_gltf_probe_geometry(SageRtScene* sc,
                                    SageMaterialLib* lib,
                                    const std::string& path,
                                    uint32_t* serial,
                                    const PackDiagSink& diag) {
    cgltf_options opts = {};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&opts, path.c_str(), &data) != cgltf_result_success || !data) {
        diag.emit(SAGE_PACK_LOG_ERROR, path.c_str(), 0u, "cgltf_parse_file failed");
        return false;
    }
    if (cgltf_load_buffers(&opts, data, path.c_str()) != cgltf_result_success) {
        cgltf_free(data);
        diag.emit(SAGE_PACK_LOG_ERROR, path.c_str(), 0u, "cgltf_load_buffers failed");
        return false;
    }
    std::unordered_map<uint32_t, SageMaterialHandle> mat_cache;
    SageMaterialDesc default_md = sage_material_desc_default();
    default_md.base_color[0] = default_md.base_color[1] = default_md.base_color[2] = 0.8f;
    default_md.roughness = 0.7f;
    SageMaterialHandle default_handle = probe_add_material(lib, default_md, serial);

    auto handle_for = [&](const cgltf_primitive& prim) -> SageMaterialHandle {
        if (!prim.material || !data->materials) return default_handle;
        uint32_t idx = (uint32_t)(prim.material - data->materials);
        auto it = mat_cache.find(idx);
        if (it != mat_cache.end()) return it->second;
        SageMaterialDesc md = sage_material_desc_default();
        if (prim.material->has_pbr_metallic_roughness) {
            const auto& pbr = prim.material->pbr_metallic_roughness;
            md.base_color[0] = pbr.base_color_factor[0];
            md.base_color[1] = pbr.base_color_factor[1];
            md.base_color[2] = pbr.base_color_factor[2];
            md.metallic = pbr.metallic_factor;
            md.roughness = pbr.roughness_factor;
        }
        if (prim.material->emissive_factor[0] > 0.0f || prim.material->emissive_factor[1] > 0.0f ||
            prim.material->emissive_factor[2] > 0.0f) {
            md.emissive_color[0] = prim.material->emissive_factor[0];
            md.emissive_color[1] = prim.material->emissive_factor[1];
            md.emissive_color[2] = prim.material->emissive_factor[2];
            md.emissive_strength = 1.0f;
        }
        SageMaterialHandle h = probe_add_material(lib, md, serial);
        mat_cache.emplace(idx, h);
        return h;
    };

    auto add_mesh_with_matrix = [&](const cgltf_mesh* mesh, const cgltf_float* world) -> bool {
        bool any = false;
        for (cgltf_size p = 0; p < mesh->primitives_count; ++p) {
            const cgltf_primitive& prim = mesh->primitives[p];
            if (prim.type != cgltf_primitive_type_triangles) continue;
            const cgltf_accessor* pos_acc = nullptr;
            const cgltf_accessor* nrm_acc = nullptr;
            const cgltf_accessor* uv_acc = nullptr;
            for (cgltf_size a = 0; a < prim.attributes_count; ++a) {
                if (prim.attributes[a].type == cgltf_attribute_type_position) pos_acc = prim.attributes[a].data;
                else if (prim.attributes[a].type == cgltf_attribute_type_normal) nrm_acc = prim.attributes[a].data;
                else if (prim.attributes[a].type == cgltf_attribute_type_texcoord &&
                         prim.attributes[a].index == 0) uv_acc = prim.attributes[a].data;
            }
            if (!pos_acc) continue;
            std::vector<SageMeshVertex> verts(pos_acc->count);
            for (cgltf_size i = 0; i < pos_acc->count; ++i) {
                cgltf_accessor_read_float(pos_acc, i, verts[i].position, 3);
                if (nrm_acc && i < nrm_acc->count) cgltf_accessor_read_float(nrm_acc, i, verts[i].normal, 3);
                else verts[i].normal[2] = 1.0f;
                if (uv_acc && i < uv_acc->count) cgltf_accessor_read_float(uv_acc, i, verts[i].uv, 2);
            }
            if (world) probe_transform_positions(verts, world);
            std::vector<uint32_t> indices;
            if (prim.indices) {
                indices.resize(prim.indices->count);
                for (cgltf_size i = 0; i < prim.indices->count; ++i) {
                    indices[i] = (uint32_t)cgltf_accessor_read_index(prim.indices, i);
                }
            } else {
                indices.resize((size_t)pos_acc->count);
                for (cgltf_size i = 0; i < pos_acc->count; ++i) indices[(size_t)i] = (uint32_t)i;
            }
            if (indices.size() < 3u) continue;
            SageTransform xf;
            sage_transform_identity(&xf);
            if (sage_rt_scene_add_mesh_mat(sc, verts.data(), (uint32_t)verts.size(),
                                           indices.data(), (uint32_t)indices.size(),
                                           &xf, handle_for(prim)) == SAGE_OK) {
                any = true;
            }
        }
        return any;
    };

    bool any_node = false;
    for (cgltf_size n = 0; n < data->nodes_count; ++n) {
        const cgltf_node* node = &data->nodes[n];
        if (!node->mesh) continue;
        cgltf_float world[16];
        cgltf_node_transform_world(node, world);
        add_mesh_with_matrix(node->mesh, world);
        any_node = true;
    }
    if (!any_node) {
        for (cgltf_size m = 0; m < data->meshes_count; ++m) {
            add_mesh_with_matrix(&data->meshes[m], nullptr);
        }
    }
    cgltf_free(data);
    return true;
}

static bool add_obj_probe_geometry(SageRtScene* sc,
                                   SageMaterialLib* lib,
                                   const std::string& path,
                                   uint32_t* serial,
                                   const PackDiagSink& diag) {
    std::vector<SageMeshVertex> verts;
    std::vector<uint32_t> indices;
    std::vector<std::string> deps;
    if (!load_obj_mesh(path, verts, indices, deps)) {
        diag.emit(SAGE_PACK_LOG_ERROR, path.c_str(), 0u, "OBJ parse failed");
        return false;
    }
    SageMaterialDesc md = sage_material_desc_default();
    md.base_color[0] = md.base_color[1] = md.base_color[2] = 0.8f;
    md.roughness = 0.65f;
    SageMaterialHandle h = probe_add_material(lib, md, serial);
    SageTransform xf;
    sage_transform_identity(&xf);
    return sage_rt_scene_add_mesh_mat(sc, verts.data(), (uint32_t)verts.size(),
                                      indices.data(), (uint32_t)indices.size(), &xf, h) == SAGE_OK;
}

static bool add_sagebistro_probe_geometry(SageRtScene* sc,
                                          SageMaterialLib* lib,
                                          const std::string& path,
                                          uint32_t* serial,
                                          const PackDiagSink& diag) {
    std::vector<uint8_t> file;
    if (!read_file_bytes(path, file) || file.size() < SAGE_BISTRO_HEADER_V2_SIZE) {
        diag.emit(SAGE_PACK_LOG_ERROR, path.c_str(), 0u, "cannot read SAGEBST1 scene");
        return false;
    }
    SageBistroHeader hdr = {};
    std::memcpy(&hdr, file.data(), std::min<size_t>(sizeof(hdr), file.size()));
    if (std::memcmp(hdr.magic, SAGE_BISTRO_MAGIC, 8u) != 0) return false;
    if (hdr.version != SAGE_BISTRO_VERSION_V2 && hdr.version != SAGE_BISTRO_VERSION) return false;
    size_t tex_off = (hdr.version == SAGE_BISTRO_VERSION_V2) ? SAGE_BISTRO_HEADER_V2_SIZE
                                                             : sizeof(SageBistroHeader);
    size_t mesh_off = tex_off + (size_t)hdr.texture_count * sizeof(SageBistroTextureEntry);
    size_t table_end = mesh_off + (size_t)hdr.mesh_count * sizeof(SageBistroMeshEntry);
    if (table_end > file.size()) return false;
    const SageBistroMeshEntry* meshes =
        reinterpret_cast<const SageBistroMeshEntry*>(file.data() + mesh_off);
    std::vector<uint8_t> vb_buf, ib_buf;
    SageTransform xf;
    sage_transform_identity(&xf);
    bool any = false;
    for (uint32_t i = 0u; i < hdr.mesh_count; ++i) {
        const SageBistroMeshEntry& me = meshes[i];
        if (me.vertex_count < 3u || me.index_count < 3u) continue;
        if (me.vb_offset + me.vb_compressed_size > file.size() ||
            me.ib_offset + me.ib_compressed_size > file.size()) continue;
        vb_buf.resize(me.vb_uncompressed_size);
        ib_buf.resize(me.ib_uncompressed_size);
        int got_vb = LZ4_decompress_safe((const char*)(file.data() + me.vb_offset),
                                         (char*)vb_buf.data(), (int)me.vb_compressed_size,
                                         (int)me.vb_uncompressed_size);
        int got_ib = LZ4_decompress_safe((const char*)(file.data() + me.ib_offset),
                                         (char*)ib_buf.data(), (int)me.ib_compressed_size,
                                         (int)me.ib_uncompressed_size);
        if (got_vb != (int)me.vb_uncompressed_size || got_ib != (int)me.ib_uncompressed_size) continue;
        SageMaterialDesc md = sage_material_desc_default();
        md.base_color[0] = me.base_color[0] > 0.0f ? me.base_color[0] : 0.8f;
        md.base_color[1] = me.base_color[1] > 0.0f ? me.base_color[1] : 0.8f;
        md.base_color[2] = me.base_color[2] > 0.0f ? me.base_color[2] : 0.8f;
        md.metallic = me.metallic;
        md.roughness = me.roughness > 0.0f ? me.roughness : 0.7f;
        if (me.emissive > 0.0f) {
            md.emissive_color[0] = md.base_color[0];
            md.emissive_color[1] = md.base_color[1];
            md.emissive_color[2] = md.base_color[2];
            md.emissive_strength = me.emissive;
        }
        SageMaterialHandle h = probe_add_material(lib, md, serial);
        const SageMeshVertex* verts = reinterpret_cast<const SageMeshVertex*>(vb_buf.data());
        const uint32_t* indices = reinterpret_cast<const uint32_t*>(ib_buf.data());
        if (sage_rt_scene_add_mesh_mat(sc, verts, me.vertex_count, indices, me.index_count,
                                       &xf, h) == SAGE_OK) {
            any = true;
        }
    }
    return any;
}

static SageRtScene* probe_build_scene(const ProbeBakeSpec& spec,
                                      SageMaterialLib** out_lib,
                                      const PackDiagSink& diag) {
    SageMaterialLib* lib = sage_material_lib_create(nullptr, nullptr);
    SageRtScene* sc = sage_rt_scene_create(4096u, nullptr);
    if (!lib || !sc) {
        if (lib) sage_material_lib_destroy(lib);
        if (sc) sage_rt_scene_destroy(sc);
        return nullptr;
    }
    sage_rt_scene_set_material_lib(sc, lib);
    uint32_t serial = 0u;
    for (const auto& path : spec.scenes) {
        bool is_bistro = false;
        FILE* f = std::fopen(path.c_str(), "rb");
        if (f) {
            char magic[8] = {};
            if (std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, SAGE_BISTRO_MAGIC, 8) == 0) {
                is_bistro = true;
            }
            std::fclose(f);
        }
        bool ok;
        if (is_bistro) {
            ok = add_sagebistro_probe_geometry(sc, lib, path, &serial, diag);
        } else if (str_ends_with_ci(path, ".obj")) {
            ok = add_obj_probe_geometry(sc, lib, path, &serial, diag);
        } else {
            ok = add_gltf_probe_geometry(sc, lib, path, &serial, diag);
        }
        if (!ok) {
            diag.emit(SAGE_PACK_LOG_ERROR, path.c_str(), 0u, "probe scene geometry failed");
            sage_rt_scene_destroy(sc);
            sage_material_lib_destroy(lib);
            return nullptr;
        }
    }
    if (sage_rt_scene_primitive_count(sc) == 0u || sage_rt_scene_build(sc) != SAGE_OK) {
        diag.emit(SAGE_PACK_LOG_ERROR, "", 0u, "probe scene has no usable triangles");
        sage_rt_scene_destroy(sc);
        sage_material_lib_destroy(lib);
        return nullptr;
    }
    *out_lib = lib;
    return sc;
}

static bool pack_probe(const std::string& spec_path,
                       std::vector<uint8_t>& out_virt,
                       std::vector<uint8_t>& out_phys,
                       const PackDiagSink& diag) {
    ProbeBakeSpec spec;
    if (!parse_probe_spec(spec_path, spec, diag)) return false;
    SageMaterialLib* lib = nullptr;
    SageRtScene* scene = probe_build_scene(spec, &lib, diag);
    if (!scene) return false;

    SageProbeBakeStats stats = {};
    SageProbeVolume* vol = nullptr;
    SageResult res = sage_probe_bake_volume(scene, &spec.cfg, nullptr, &vol, &stats);
    const uint32_t prims = sage_rt_scene_primitive_count(scene);
    sage_rt_scene_destroy(scene);
    sage_material_lib_destroy(lib);
    if (res != SAGE_OK || !vol) {
        diag.emit(SAGE_PACK_LOG_ERROR, spec_path.c_str(), 0u,
                  "probe bake failed (%d)", (int)res);
        return false;
    }
    uint8_t* virt = nullptr;
    uint8_t* phys = nullptr;
    size_t virt_size = 0u, phys_size = 0u;
    res = sage_probe_volume_serialize(vol, nullptr, &virt, &virt_size, &phys, &phys_size);
    sage_probe_volume_destroy(vol);
    if (res != SAGE_OK || !virt) {
        diag.emit(SAGE_PACK_LOG_ERROR, spec_path.c_str(), 0u, "SAGEPRB1 serialization failed");
        return false;
    }
    out_virt.assign(virt, virt + virt_size);
    out_phys.assign(phys, phys + phys_size);
    sage_free(nullptr, virt);
    sage_free(nullptr, phys);
    diag.emit(SAGE_PACK_LOG_INFO, spec_path.c_str(), 0u,
              "[SAGEPRB1] baked %ux%ux%u probes (%u valid, %.2f M face rays, %.2f M depth rays) from %u tris",
              spec.cfg.dim_x, spec.cfg.dim_y, spec.cfg.dim_z, stats.probes_valid,
              (double)stats.face_rays * 1e-6, (double)stats.depth_rays * 1e-6, prims);
    return true;
}

/* S4: META stripping happens after caching so one cooked-blob cache serves
 * both authoring (META kept) and shipping (META stripped) builds. */
static void apply_schema_strip(CookedEntry& out, bool strip_meta) {
    if (!strip_meta || out.type != SAGE_ASSET_SCHEMA || out.virt.empty()) return;
    uint8_t* stripped = nullptr;
    size_t stripped_sz = 0u;
    if (sage_schema_strip_meta(out.virt.data(), out.virt.size(), nullptr,
                               &stripped, &stripped_sz) == SAGE_OK) {
        out.virt.assign(stripped, stripped + stripped_sz);
        sage_free(nullptr, stripped);
        out.content_xxh64 = compute_content_hash(out.virt, out.phys);
    }
}

static bool cook_single_entry(const RegisteredEntry& reg,
                              const std::string& cache_dir,
                              const std::string& glslc_bin,
                              bool strip_meta,
                              const PackDiagSink& diag,
                              CookedEntry& out) {
    out = {};
    out.vpath = reg.vpath;
    out.path_hash = pack_xxh64_str(reg.vpath);
    out.type = reg.type;
    out.preferred_codec = reg.preferred_codec;
    out.phys_raw_no_compress = reg.phys_raw_no_compress;
    out.guid = reg.guid;
    if (reg.kind == EntryKind::Cooked) {
        out.virt = reg.raw_schema;
        out.phys = reg.raw_phys;
        out.content_xxh64 = compute_content_hash(out.virt, out.phys);
        out.from_cache = true;
        apply_schema_strip(out, strip_meta);
        return true;
    }

    uint64_t fp = compute_entry_fingerprint(reg, glslc_bin);
    if (try_load_cache(cache_dir, out.path_hash, fp, out.virt, out.phys)) {
        out.from_cache = true;
        out.content_xxh64 = compute_content_hash(out.virt, out.phys);
        apply_schema_strip(out, strip_meta);
        return true;
    }

    bool ok = false;
    switch (reg.kind) {
        case EntryKind::Cooked: break; /* handled above */
        case EntryKind::ShaderBinary: {
            std::vector<uint8_t> spv, g330, e310;
            ok = read_file_bytes(reg.src_a, spv) && spv.size() >= 20u && spv.size() % 4u == 0u;
            uint32_t magic = 0;
            if (ok) std::memcpy(&magic, spv.data(), 4u);
            ok = ok && magic == 0x07230203u;
            if (reg.src_b != "-" && !reg.src_b.empty()) ok = read_file_bytes(reg.src_b, g330) && ok;
            if (reg.src_c != "-" && !reg.src_c.empty()) ok = read_file_bytes(reg.src_c, e310) && ok;
            if (!g330.empty()) g330.push_back(0u);
            if (!e310.empty()) e310.push_back(0u);
            SageShaderAssetHeader h = {};
            h.stage = reg.stage == "vert" ? SAGE_GPU_STAGE_VERTEX :
                      reg.stage == "frag" ? SAGE_GPU_STAGE_FRAGMENT : SAGE_GPU_STAGE_COMPUTE;
            h.flags = 1u; h.spirv_bytes = (uint32_t)spv.size();
            h.glsl330_bytes = (uint32_t)g330.size(); h.essl310_bytes = (uint32_t)e310.size();
            if (ok) {
                append_bytes(out.virt, &h, sizeof(h));
                append_bytes(out.virt, spv.data(), spv.size());
                append_bytes(out.virt, g330.data(), g330.size());
                append_bytes(out.virt, e310.data(), e310.size());
            } else diag.emit(SAGE_PACK_LOG_ERROR, reg.src_a.c_str(), 0u, "invalid compiled shader inputs");
            break;
        }
        case EntryKind::Shader:
            ok = pack_shader(glslc_bin, reg.stage, reg.src_a, reg.src_b, reg.src_c, out.virt, diag);
            break;
        case EntryKind::Texture:
            ok = pack_texture_v2(reg.src_a, out.virt, out.phys, diag);
            break;
        case EntryKind::Mesh:
            ok = pack_mesh_v2(reg.src_a, out.virt, out.phys, diag, reg.units_to_meters);
            break;
        case EntryKind::ColliderMesh:
            ok = pack_collider_mesh(reg.src_a, out.virt, diag);
            break;
        case EntryKind::ColliderHull:
            ok = pack_collider_hull(reg.src_a, out.virt, diag);
            break;
        case EntryKind::ColliderDynamic:
            ok = pack_collider_dynamic(reg.src_a, reg.max_hulls, out.virt, diag);
            break;
        case EntryKind::AudioBank:
            ok = pack_audio_bank(reg.audio_items, out.virt, out.phys, diag);
            break;
        case EntryKind::Schema:
            ok = pack_schema_ini(reg.src_a, out.virt, diag);
            break;
        case EntryKind::Volume: {
            ok=read_file_bytes(reg.src_a,out.phys);
            if(ok){
                SageVolumeSource source={&out.phys,(uint64_t)out.phys.size(),
                    [](void* context,uint64_t offset,void* dst,size_t size)->SageResult{
                        const auto& data=*static_cast<const std::vector<uint8_t>*>(context);
                        if(offset>data.size()||size>data.size()-offset)return SAGE_ERR_ARGUMENT;
                        std::memcpy(dst,data.data()+(size_t)offset,size);return SAGE_OK;
                    }};
                SageVolumeConfig config=sage_volume_config_default();config.memory_budget_bytes=256ull*1024ull*1024ull;
                SageVolumePlayer* player=sage_volume_open(&config,&source,nullptr);ok=player!=nullptr;
                if(player){SageVolumeInfo info;sage_volume_info(player,&info);for(uint32_t f=0;ok&&f<info.frame_count;++f)ok=sage_volume_seek(player,(f+.25)/info.frames_per_second,0)==SAGE_OK;sage_volume_close(player);}
            }
            if(!ok)diag.emit(SAGE_PACK_LOG_ERROR,reg.src_a.c_str(),0u,"invalid volume cache (SAGEVDB1 or VBR1)");
            break;
        }
        case EntryKind::Blob:
            ok = read_file_bytes(reg.src_a, out.virt);
            if (!ok) diag.emit(SAGE_PACK_LOG_ERROR, reg.src_a.c_str(), 0u, "cannot read blob file");
            break;
        case EntryKind::PongScene:
            ok = build_pong_scene(out.virt);
            break;
        case EntryKind::Subpack:
            ok = read_file_bytes(reg.src_a, out.phys);
            if (!ok) diag.emit(SAGE_PACK_LOG_ERROR, reg.src_a.c_str(), 0u, "cannot read subpack file");
            break;
        case EntryKind::Material:
            ok = pack_material_auto(reg.src_a, out.virt, diag);
            break;
        case EntryKind::BsdfLut:
            ok = pack_bsdf_lut(out.virt, out.phys, diag);
            break;
        case EntryKind::SssLut:
            ok = pack_sss_lut(out.virt, out.phys, diag);
            break;
        case EntryKind::S2lShader:
            ok = pack_s2l_shader(glslc_bin, reg.stage, reg.src_a, reg.src_b, out.virt, diag);
            break;
        case EntryKind::Ibl:
            ok = pack_ibl(reg.src_a, out.virt, out.phys, diag);
            break;
        case EntryKind::Probe:
            ok = pack_probe(reg.src_a, out.virt, out.phys, diag);
            break;
        case EntryKind::MeshRaw: {
            /* S7: cook raw authoring vertices through the shared meshopt path. */
            SageMesh2Header hdr = {};
            std::memcpy(hdr.magic, SAGE_MSH2_MAGIC, 8u);
            hdr.vertex_stride = sizeof(SageMeshVertex);
            hdr.base_color_rgba[0] = 1.0f; hdr.base_color_rgba[1] = 1.0f;
            hdr.base_color_rgba[2] = 1.0f; hdr.base_color_rgba[3] = 1.0f;
            hdr.roughness = 0.5f;
            bool have_aabb = false;
            for (const auto& v : reg.raw_verts) {
                if (!have_aabb) {
                    for (int k = 0; k < 3; ++k) hdr.aabb_min[k] = hdr.aabb_max[k] = v.position[k];
                    have_aabb = true;
                } else {
                    for (int k = 0; k < 3; ++k) {
                        if (v.position[k] < hdr.aabb_min[k]) hdr.aabb_min[k] = v.position[k];
                        if (v.position[k] > hdr.aabb_max[k]) hdr.aabb_max[k] = v.position[k];
                    }
                }
            }
            std::vector<SageMeshVertex> verts = reg.raw_verts;
            std::vector<uint32_t> indices = reg.raw_indices;
            std::vector<RawSubmesh> submeshes;
            if (indices.size() >= 3u) submeshes.push_back({ 0u, (uint32_t)indices.size(), 0u });
            ok = pack_mesh_cook_raw(verts, indices, submeshes, hdr, 0u, out.virt, out.phys,
                                    reg.raw_max_lods);
            if (!ok) diag.emit(SAGE_PACK_LOG_ERROR, reg.vpath.c_str(), 0u, "raw mesh cook failed");
            break;
        }
        case EntryKind::TextureRaw: {
            /* S7: cook raw authoring RGBA8 pixels through the shared mip path. */
            std::vector<uint8_t> rgba = reg.raw_rgba8;
            ok = pack_texture_cook_rgba(rgba, (int)reg.raw_width, (int)reg.raw_height,
                                        reg.vpath.c_str(), out.virt, out.phys, diag);
            if (!ok) diag.emit(SAGE_PACK_LOG_ERROR, reg.vpath.c_str(), 0u, "raw texture cook failed");
            break;
        }
        case EntryKind::SchemaRaw: {
            /* S2: pre-built SAGEBIN1 blob (host baker); validate magic only. */
            if (reg.raw_schema.size() >= 16u &&
                std::memcmp(reg.raw_schema.data(), SAGE_BIN1_MAGIC, 8u) == 0) {
                out.virt = reg.raw_schema;
                ok = true;
            } else {
                diag.emit(SAGE_PACK_LOG_ERROR, reg.vpath.c_str(), 0u, "invalid SAGEBIN1 schema blob");
            }
            break;
        }
        case EntryKind::Script: {
            std::vector<uint8_t> raw;
            if (!read_file_bytes(reg.src_a, raw) || raw.size() < 16u ||
                std::memcmp(raw.data(), "SAGEWAK1", 8u) != 0) {
                diag.emit(SAGE_PACK_LOG_ERROR, reg.src_a.c_str(), 0u,
                          "invalid or unreadable SAGEWAK1 script container");
            } else {
                out.virt = std::move(raw);
                ok = true;
            }
            break;
        }
        case EntryKind::ScriptRaw: {
            if (reg.raw_schema.size() >= 16u &&
                std::memcmp(reg.raw_schema.data(), "SAGEWAK1", 8u) == 0) {
                out.virt = reg.raw_schema;
                ok = true;
            } else {
                diag.emit(SAGE_PACK_LOG_ERROR, reg.vpath.c_str(), 0u,
                          "invalid SAGEWAK1 script container bytes");
            }
            break;
        }
    }
    if (!ok) return false;

    out.from_cache = false;
    out.content_xxh64 = compute_content_hash(out.virt, out.phys);
    save_cache(cache_dir, out.path_hash, fp, out.virt, out.phys);
    apply_schema_strip(out, strip_meta);
    return true;
}

static void emit_chunked_stream(const std::vector<uint8_t>& raw,
                                SagePackCompression codec,
                                bool is_physical,
                                bool force_raw_single_chunk,
                                std::vector<SagePack2Chunk>& chunks,
                                std::vector<uint8_t>& data_blob,
                                uint32_t& out_first,
                                uint32_t& out_count) {
    out_first = (uint32_t)chunks.size();
    out_count = 0u;
    if (raw.empty()) return;

    if (force_raw_single_chunk) {
        pad_align(data_blob, SAGE_PACK2_PAGE_ALIGN);
        SagePack2Chunk ch = {};
        ch.file_offset = (uint64_t)data_blob.size();
        ch.compressed_size = (uint32_t)raw.size();
        ch.uncompressed_size = (uint32_t)raw.size();
        ch.codec = SAGE_PACK_COMP_NONE;
        ch.flags = is_physical ? SAGE_PACK2_CHUNK_PHYSICAL : 0u;
        ch.xxh32 = pack_xxh32(raw.data(), raw.size());
        append_bytes(data_blob, raw.data(), raw.size());
        chunks.push_back(ch);
        out_count = 1u;
        return;
    }

    for (size_t off = 0u; off < raw.size(); off += SAGE_PACK2_CHUNK_SIZE) {
        size_t len = std::min<size_t>(SAGE_PACK2_CHUNK_SIZE, raw.size() - off);
        const uint8_t* ptr = raw.data() + off;

        if (is_physical) pad_align(data_blob, SAGE_PACK2_PAGE_ALIGN);
        else pad_align(data_blob, 16u);

        SagePack2Chunk ch = {};
        ch.file_offset = (uint64_t)data_blob.size();
        ch.uncompressed_size = (uint32_t)len;
        ch.flags = is_physical ? SAGE_PACK2_CHUNK_PHYSICAL : 0u;
        ch.xxh32 = pack_xxh32(ptr, len);

        std::vector<uint8_t> comp;
        uint16_t chosen = SAGE_PACK_COMP_NONE;
        if (codec == SAGE_PACK_COMP_ZSTD && len >= 64u) {
            comp.resize(sage_zstd_host_compress_bound(len));
            size_t csz = sage_zstd_host_compress(comp.data(), comp.size(), ptr, len, 6);
            if (!sage_zstd_host_is_error(csz) && csz < len) {
                comp.resize(csz);
                chosen = SAGE_PACK_COMP_ZSTD;
            }
        } else if (codec == SAGE_PACK_COMP_LZ4 && len >= 64u) {
            comp.resize((size_t)LZ4_compressBound((int)len));
            int csz = LZ4_compress_HC((const char*)ptr, (char*)comp.data(),
                                      (int)len, (int)comp.size(), LZ4HC_CLEVEL_DEFAULT);
            if (csz > 0 && (size_t)csz < len) {
                comp.resize((size_t)csz);
                chosen = SAGE_PACK_COMP_LZ4;
            }
        }

        if (chosen != SAGE_PACK_COMP_NONE) {
            ch.codec = chosen;
            ch.compressed_size = (uint32_t)comp.size();
            append_bytes(data_blob, comp.data(), comp.size());
        } else {
            ch.codec = SAGE_PACK_COMP_NONE;
            ch.compressed_size = (uint32_t)len;
            append_bytes(data_blob, ptr, len);
        }
        chunks.push_back(ch);
        out_count++;
    }
}

static bool load_base_hashes(const std::string& base_pack_path,
                             std::unordered_map<uint64_t, uint64_t>& out_map) {
    std::vector<uint8_t> file;
    if (!read_file_bytes(base_pack_path, file) || file.size() < sizeof(SagePack2Header)) return false;
    SagePack2Header hdr = {};
    std::memcpy(&hdr, file.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, SAGE_PACK2_MAGIC, 8u) != 0) return false;
    const uint8_t* toc = file.data() + hdr.toc_offset;
    const uint64_t* hashes = reinterpret_cast<const uint64_t*>(toc);
    const SagePack2Entry* entries = reinterpret_cast<const SagePack2Entry*>(
        toc + hdr.entry_count * sizeof(uint64_t));
    for (uint32_t i = 0u; i < hdr.entry_count; ++i) {
        out_map[hashes[i]] = entries[i].content_xxh64;
    }
    return true;
}

static SageResult write_sagepak2_file(const std::string& output_path,
                                      std::vector<CookedEntry>& items,
                                      bool write_trailer,
                                      bool is_patch,
                                      SagePackBuildStats& stats,
                                      const PackDiagSink& diag) {
    std::sort(items.begin(), items.end(),
              [](const CookedEntry& a, const CookedEntry& b) { return a.path_hash < b.path_hash; });

    std::vector<SagePack2Entry> entries(items.size());
    std::vector<SagePack2Chunk> chunks;
    std::vector<uint8_t> data_blob;
    uint64_t raw_total = 0u;
    uint64_t comp_total = 0u;

    for (size_t i = 0u; i < items.size(); ++i) {
        const auto& it = items[i];
        SagePack2Entry e = {};
        e.asset_type = (uint32_t)it.type;
        if (!it.phys.empty()) e.flags |= SAGE_PACK2_ENTRY_HAS_PHYSICAL;
        if (it.base_xxh64 != 0u) e.flags |= SAGE_PACK2_ENTRY_HAS_BASE_GUARD;
        e.virt_size = (uint32_t)it.virt.size();
        e.phys_size = (uint32_t)it.phys.size();
        e.base_xxh64 = it.base_xxh64;
        e.content_xxh64 = it.content_xxh64;

        emit_chunked_stream(it.virt, it.preferred_codec, false, false,
                            chunks, data_blob, e.first_virt_chunk, e.virt_chunk_count);
        emit_chunked_stream(it.phys, it.preferred_codec, true, it.phys_raw_no_compress,
                            chunks, data_blob, e.first_phys_chunk, e.phys_chunk_count);

        raw_total += it.virt.size() + it.phys.size();
        entries[i] = e;
    }

    for (const auto& ch : chunks) comp_total += ch.compressed_size;

    uint32_t toc_offset = (uint32_t)sizeof(SagePack2Header);
    uint32_t toc_bytes = (uint32_t)(items.size() * (sizeof(uint64_t) + sizeof(SagePack2Entry)) +
                                    chunks.size() * sizeof(SagePack2Chunk));
    size_t data_base = ((size_t)toc_offset + (size_t)toc_bytes + SAGE_PACK2_PAGE_ALIGN - 1u) &
                       ~(size_t)(SAGE_PACK2_PAGE_ALIGN - 1u);
    for (auto& ch : chunks) ch.file_offset += (uint64_t)data_base;

    std::vector<uint8_t> trailer;
    if (write_trailer && !items.empty()) {
        /* S3 cold trailer v2 ("TRG2"): string offsets + pool followed by a
         * persistent per-entry GUID table. M34 explicit IDs survive virtual
         * renames; legacy registrations derive IDs from the vpath. Readers prefer the stored
         * table over any derived fallback. Legacy offset-only trailers stay
         * readable (their first u32 is always 0, never the magic). */
        std::vector<uint32_t> str_offs(items.size());
        std::vector<char> pool;
        for (size_t i = 0u; i < items.size(); ++i) {
            str_offs[i] = (uint32_t)pool.size();
            pool.insert(pool.end(), items[i].vpath.begin(), items[i].vpath.end());
            pool.push_back('\0');
        }
        const uint32_t magic = 0x32475254u; /* "TRG2" little-endian */
        const uint32_t count = (uint32_t)items.size();
        const uint32_t guid_table_offset =
            (uint32_t)(8u + str_offs.size() * sizeof(uint32_t) + 4u + pool.size());
        append_bytes(trailer, &magic, sizeof(magic));
        append_bytes(trailer, &count, sizeof(count));
        append_bytes(trailer, str_offs.data(), str_offs.size() * sizeof(uint32_t));
        append_bytes(trailer, &guid_table_offset, sizeof(guid_table_offset));
        append_bytes(trailer, pool.data(), pool.size());
        for (size_t i = 0u; i < items.size(); ++i) {
            const std::string& vp = items[i].vpath;
            const SageGuid g = (items[i].guid.lo || items[i].guid.hi)
                ? items[i].guid : sage_guid_from_name(vp.c_str(), 0u);
            uint64_t lo = g.lo;
            uint64_t hi = g.hi;
            append_bytes(trailer, &lo, sizeof(lo));
            append_bytes(trailer, &hi, sizeof(hi));
        }
    }

    std::vector<uint8_t> out;
    out.resize(data_base, 0u);
    append_bytes(out, data_blob.data(), data_blob.size());
    pad_align(out, 16u);

    uint64_t trailer_off = trailer.empty() ? 0u : (uint64_t)out.size();
    append_bytes(out, trailer.data(), trailer.size());

    SagePack2Header hdr = {};
    std::memcpy(hdr.magic, SAGE_PACK2_MAGIC, 8u);
    hdr.version = SAGE_PACK2_VERSION;
    hdr.flags = (trailer.empty() ? 0u : SAGE_PACK2_FLAG_HAS_TRAILER) |
                (is_patch ? SAGE_PACK2_FLAG_IS_PATCH : 0u);
    hdr.toc_offset = toc_offset;
    hdr.toc_bytes = toc_bytes;
    hdr.trailer_offset = trailer_off;
    hdr.trailer_bytes = (uint32_t)trailer.size();
    hdr.entry_count = (uint32_t)items.size();
    hdr.chunk_count = (uint32_t)chunks.size();
    hdr.page_alignment = SAGE_PACK2_PAGE_ALIGN;
    hdr.total_size = (uint64_t)out.size();
    hdr.archive_id = entries.empty() ? 0u : pack_xxh64(entries.data(), entries.size() * sizeof(SagePack2Entry));

    std::memcpy(out.data(), &hdr, sizeof(hdr));
    size_t tcur = toc_offset;
    for (const auto& it : items) {
        std::memcpy(out.data() + tcur, &it.path_hash, sizeof(uint64_t));
        tcur += sizeof(uint64_t);
    }
    if (!entries.empty()) {
        std::memcpy(out.data() + tcur, entries.data(), entries.size() * sizeof(SagePack2Entry));
        tcur += entries.size() * sizeof(SagePack2Entry);
    }
    if (!chunks.empty()) {
        std::memcpy(out.data() + tcur, chunks.data(), chunks.size() * sizeof(SagePack2Chunk));
    }

    FILE* fp = std::fopen(output_path.c_str(), "wb");
    if (!fp || std::fwrite(out.data(), 1, out.size(), fp) != out.size()) {
        if (fp) std::fclose(fp);
        diag.emit(SAGE_PACK_LOG_ERROR, output_path.c_str(), 0u, "failed to write SAGEPAK2 archive");
        return SAGE_ERR_RENDER;
    }
    std::fclose(fp);

    stats.emitted_entries = (uint32_t)items.size();
    stats.chunk_count = (uint32_t)chunks.size();
    stats.raw_payload_bytes = raw_total;
    stats.compressed_payload_bytes = comp_total;
    stats.output_file_bytes = (uint64_t)out.size();
    return SAGE_OK;
}

/* M34: strict reader for derived artifacts. Never reinterpret an untrusted
 * offset as an aligned pointer, and bound every allocation before decoding. */
static bool read_cooked_archive(const char* path, std::vector<RegisteredEntry>& out) {
    std::vector<uint8_t> file;
    std::error_code size_error;
    if (!path || fs::file_size(path, size_error) > (1ull << 30) || size_error) return false;
    if (!path || !read_file_bytes(path, file) || file.size() < sizeof(SagePack2Header)) return false;
    auto range = [&](uint64_t off, uint64_t n) { return off <= file.size() && n <= file.size() - off; };
    SagePack2Header h{};
    std::memcpy(&h, file.data(), sizeof(h));
    const uint64_t toc_size = uint64_t(h.entry_count) * (8u + sizeof(SagePack2Entry)) +
                              uint64_t(h.chunk_count) * sizeof(SagePack2Chunk);
    if (std::memcmp(h.magic, SAGE_PACK2_MAGIC, 8u) || h.version != 2u ||
        h.flags != SAGE_PACK2_FLAG_HAS_TRAILER || h.total_size != file.size() ||
        h.page_alignment != SAGE_PACK2_PAGE_ALIGN || h.toc_offset != sizeof(h) ||
        !h.entry_count || h.toc_bytes != toc_size || !range(h.toc_offset, toc_size) ||
        !range(h.trailer_offset, h.trailer_bytes) ||
        h.trailer_offset < uint64_t(h.toc_offset) + toc_size ||
        h.trailer_offset + h.trailer_bytes != file.size()) return false;
    const uint8_t* t = file.data() + h.trailer_offset;
    auto u32 = [](const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4u); return v; };
    const uint64_t prefix = 12ull + uint64_t(h.entry_count) * 4u;
    if (h.trailer_bytes < prefix || u32(t) != 0x32475254u || u32(t + 4) != h.entry_count) return false;
    uint32_t guid_off = u32(t + 8u + size_t(h.entry_count) * 4u);
    if (guid_off < prefix || uint64_t(guid_off) + uint64_t(h.entry_count) * 16u != h.trailer_bytes) return false;
    const uint8_t* hashes = file.data() + h.toc_offset;
    const uint8_t* entries = hashes + size_t(h.entry_count) * 8u;
    const uint8_t* chunks = entries + size_t(h.entry_count) * sizeof(SagePack2Entry);
    if (pack_xxh64(entries, size_t(h.entry_count) * sizeof(SagePack2Entry)) != h.archive_id) return false;
    uint64_t decoded = 0u, prev_hash = 0u;
    uint32_t used_chunks = 0u;
    std::set<std::pair<uint64_t, uint64_t>> identities;
    std::vector<RegisteredEntry> result;
    const uint64_t data_start = (uint64_t(h.toc_offset) + toc_size + 4095u) & ~uint64_t(4095u);
    if (h.trailer_offset < data_start) return false;
    uint64_t last_end = data_start;
    for (uint32_t i = 0; i < h.entry_count; ++i) {
        uint64_t hash;
        SagePack2Entry e{};
        std::memcpy(&hash, hashes + size_t(i) * 8u, 8u);
        std::memcpy(&e, entries + size_t(i) * sizeof(e), sizeof(e));
        uint32_t so = u32(t + 8u + size_t(i) * 4u);
        if ((i && hash <= prev_hash) || so >= guid_off - prefix ||
            (e.flags & ~SAGE_PACK2_ENTRY_HAS_PHYSICAL) || e.base_xxh64 ||
            bool(e.flags & SAGE_PACK2_ENTRY_HAS_PHYSICAL) != bool(e.phys_size)) return false;
        prev_hash = hash;
        const char* name = reinterpret_cast<const char*>(t + prefix + so);
        const char* nul = static_cast<const char*>(std::memchr(name, 0, size_t(guid_off - prefix - so)));
        if (!nul) return false;
        RegisteredEntry r;
        r.kind = EntryKind::Cooked;
        r.vpath.assign(name, nul);
        if (r.vpath.empty() || r.vpath.size() >= SAGE_ASSET_PATH_CAPACITY || r.vpath != normalize_vpath(r.vpath.c_str()) ||
            pack_xxh64_str(r.vpath) != hash) return false;
        std::memcpy(&r.guid.lo, t + guid_off + size_t(i) * 16u, 8u);
        std::memcpy(&r.guid.hi, t + guid_off + size_t(i) * 16u + 8u, 8u);
        if ((!r.guid.lo && !r.guid.hi) || !identities.insert({r.guid.lo, r.guid.hi}).second) return false;
        if (e.asset_type > SAGE_ASSET_SCRIPT) return false;
        r.type = static_cast<SageAssetType>(e.asset_type);
        r.preferred_codec = (r.type == SAGE_ASSET_MESH || r.type == SAGE_ASSET_COLLIDER)
            ? SAGE_PACK_COMP_LZ4 : SAGE_PACK_COMP_ZSTD;
        r.phys_raw_no_compress = r.type == SAGE_ASSET_SUBPACK || r.type == SAGE_ASSET_VOLUME;
        if (r.phys_raw_no_compress) r.preferred_codec = SAGE_PACK_COMP_NONE;
        decoded += uint64_t(e.virt_size) + e.phys_size;
        if (decoded > (1ull << 30)) return false;
        auto stream = [&](uint32_t first, uint32_t count, uint32_t size, bool physical,
                          std::vector<uint8_t>& dst) {
            if (first != used_chunks || first > h.chunk_count || count > h.chunk_count - first ||
                bool(count) != bool(size)) return false;
            dst.resize(size);
            size_t off = 0;
            for (uint32_t c = 0; c < count; ++c) {
                SagePack2Chunk ch{};
                std::memcpy(&ch, chunks + size_t(first + c) * sizeof(ch), sizeof(ch));
                if (!ch.uncompressed_size || ch.uncompressed_size > size - off ||
                    ch.flags != (physical ? SAGE_PACK2_CHUNK_PHYSICAL : 0u) ||
                    !range(ch.file_offset, ch.compressed_size) || ch.file_offset < last_end ||
                    ch.file_offset % (physical ? SAGE_PACK2_PAGE_ALIGN : 16u) != 0u ||
                    ch.file_offset + ch.compressed_size > h.trailer_offset ||
                    ch.compressed_size > INT32_MAX || ch.uncompressed_size > INT32_MAX) return false;
                const uint8_t* src = file.data() + ch.file_offset;
                uint8_t* dest = dst.data() + off;
                if (ch.codec == SAGE_PACK_COMP_NONE) {
                    if (ch.compressed_size != ch.uncompressed_size) return false;
                    std::memcpy(dest, src, ch.uncompressed_size);
                } else if (ch.codec == SAGE_PACK_COMP_LZ4) {
                    if (LZ4_decompress_safe(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(dest),
                        int(ch.compressed_size), int(ch.uncompressed_size)) != int(ch.uncompressed_size)) return false;
                } else if (ch.codec == SAGE_PACK_COMP_ZSTD) {
                    size_t n = sage_zstd_host_decompress(dest, ch.uncompressed_size, src, ch.compressed_size);
                    if (sage_zstd_host_is_error(n) || n != ch.uncompressed_size) return false;
                } else return false;
                if (pack_xxh32(dest, ch.uncompressed_size) != ch.xxh32) return false;
                off += ch.uncompressed_size;
                last_end = ch.file_offset + ch.compressed_size;
            }
            used_chunks += count;
            return off == size;
        };
        if (!stream(e.first_virt_chunk, e.virt_chunk_count, e.virt_size, false, r.raw_schema) ||
            !stream(e.first_phys_chunk, e.phys_chunk_count, e.phys_size, true, r.raw_phys) ||
            compute_content_hash(r.raw_schema, r.raw_phys) != e.content_xxh64) return false;
        result.push_back(std::move(r));
    }
    if (used_chunks != h.chunk_count) return false;
    out = std::move(result);
    return true;
}

} // namespace

struct SagePackContext {
    std::string cache_dir;
    std::string glslc_path;
    uint32_t worker_threads = 0u;
    bool write_debug_trailer = true;
    bool strip_meta = false;
    SagePackDiagFn diag_fn = nullptr;
    void* diag_ud = nullptr;
    SagePackProgressFn progress_fn = nullptr;
    void* progress_ud = nullptr;
    std::vector<RegisteredEntry> entries;
};

extern "C" {

SagePackConfig sage_pack_config_default(void) {
    SagePackConfig c;
    std::memset(&c, 0, sizeof(c));
    c.write_debug_trailer = 1;
    return c;
}

SagePackContext* sage_pack_context_create(const SagePackConfig* cfg) {
    SagePackConfig c = cfg ? *cfg : sage_pack_config_default();
    SagePackContext* ctx = new (std::nothrow) SagePackContext();
    if (!ctx) return nullptr;
    if (c.cache_dir) ctx->cache_dir = c.cache_dir;
    if (c.glslc_path) ctx->glslc_path = c.glslc_path;
    ctx->worker_threads = c.worker_threads;
    ctx->write_debug_trailer = (c.write_debug_trailer != 0);
    ctx->strip_meta = (c.strip_meta != 0);
    ctx->diag_fn = c.diag_fn;
    ctx->diag_ud = c.diag_user_data;
    ctx->progress_fn = c.progress_fn;
    ctx->progress_ud = c.progress_user_data;
    return ctx;
}

void sage_pack_context_destroy(SagePackContext* ctx) {
    delete ctx;
}

void sage_pack_context_clear(SagePackContext* ctx) {
    if (ctx) ctx->entries.clear();
}

SageResult sage_pack_set_asset_guid(SagePackContext* ctx, const char* vpath, uint64_t lo, uint64_t hi) {
    if (!ctx || !vpath || (!lo && !hi)) return SAGE_ERR_ARGUMENT;
    for (auto& e : ctx->entries) if (e.vpath == normalize_vpath(vpath)) {
        e.guid.lo = lo; e.guid.hi = hi;
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_pack_set_mesh_units(SagePackContext* ctx, const char* vpath, float scale) {
    if (!ctx || !vpath || !std::isfinite(scale) || scale <= 0.0f) return SAGE_ERR_ARGUMENT;
    for (auto& e : ctx->entries) if (e.vpath == normalize_vpath(vpath) && e.kind == EntryKind::Mesh) {
        if (!str_ends_with_ci(e.src_a, ".gltf") && !str_ends_with_ci(e.src_a, ".glb")) return SAGE_ERR_UNSUPPORTED;
        e.units_to_meters = scale;
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_pack_add_shader_binary(SagePackContext* ctx, const char* vpath, const char* stage,
                                       const char* spv, const char* gl330, const char* es310) {
    if (!stage || (std::strcmp(stage, "vert") && std::strcmp(stage, "frag") &&
                   std::strcmp(stage, "comp") && std::strcmp(stage, "comp_rq"))) return SAGE_ERR_ARGUMENT;
    SageResult res = sage_pack_add_shader(ctx, vpath, stage, spv, gl330, es310);
    if (res == SAGE_OK) ctx->entries.back().kind = EntryKind::ShaderBinary;
    return res;
}

SageResult sage_pack_add_cooked(SagePackContext* ctx, const char* path) {
    if (!ctx || !path) return SAGE_ERR_ARGUMENT;
    std::vector<RegisteredEntry> loaded;
    if (!read_cooked_archive(path, loaded)) return SAGE_ERR_ARGUMENT;
    for (auto& e : loaded) ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_validate(const char* path) {
    std::vector<RegisteredEntry> loaded;
    return read_cooked_archive(path, loaded) ? SAGE_OK : SAGE_ERR_ARGUMENT;
}

SageResult sage_pack_add_shader(SagePackContext* ctx,
                                const char* vpath,
                                const char* stage,
                                const char* glsl450_path,
                                const char* glsl330_path,
                                const char* essl310_path) {
    if (!ctx || !vpath || !stage || !glsl450_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Shader;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SHADER;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.stage = stage;
    e.src_a = glsl450_path;
    e.src_b = glsl330_path ? glsl330_path : "";
    e.src_c = essl310_path ? essl310_path : "";
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_texture(SagePackContext* ctx,
                                 const char* vpath,
                                 const char* image_path) {
    if (!ctx || !vpath || !image_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Texture;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_TEXTURE;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.src_a = image_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_mesh(SagePackContext* ctx,
                              const char* vpath,
                              const char* gltf_path) {
    if (!ctx || !vpath || !gltf_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Mesh;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_MESH;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    e.src_a = gltf_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

/* S7: raw authoring data seams. `vertices` is vertex_count SageMeshVertex
 * records (position[3], normal[3], uv[2]); LOD + compression stay in sage_pack. */
SageResult sage_pack_add_mesh_raw(SagePackContext* ctx, const char* vpath,
                                  const float* vertices, uint32_t vertex_count,
                                  const uint32_t* indices, uint32_t index_count) {
    return sage_pack_add_mesh_raw_lod(ctx, vpath, vertices, vertex_count,
                                      indices, index_count, 2u);
}

/* S7: raw mesh seam with explicit LOD-chain length (1 = no auto-simplified
 * LOD1; for pre-batched geometry whose LODs are authored as separate assets). */
SageResult sage_pack_add_mesh_raw_lod(SagePackContext* ctx, const char* vpath,
                                      const float* vertices, uint32_t vertex_count,
                                      const uint32_t* indices, uint32_t index_count,
                                      uint32_t max_lods) {
    if (!ctx || !vpath || !vertices || !indices || vertex_count == 0u || index_count < 3u)
        return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::MeshRaw;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_MESH;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    e.raw_verts.resize(vertex_count);
    std::memcpy(e.raw_verts.data(), vertices, (size_t)vertex_count * sizeof(SageMeshVertex));
    e.raw_indices.assign(indices, indices + index_count);
    e.raw_max_lods = max_lods ? max_lods : 1u;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_texture_raw(SagePackContext* ctx, const char* vpath,
                                     const uint8_t* rgba8, uint32_t width, uint32_t height) {
    if (!ctx || !vpath || !rgba8 || width == 0u || height == 0u) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::TextureRaw;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_TEXTURE;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.raw_width = width;
    e.raw_height = height;
    e.raw_rgba8.assign(rgba8, rgba8 + (size_t)width * (size_t)height * 4u);
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_collider_mesh(SagePackContext* ctx,
                                       const char* vpath,
                                       const char* source_path) {
    if (!ctx || !vpath || !source_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::ColliderMesh;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_COLLIDER;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    e.src_a = source_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_collider_hull(SagePackContext* ctx,
                                       const char* vpath,
                                       const char* source_path) {
    if (!ctx || !vpath || !source_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::ColliderHull;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_COLLIDER;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    e.src_a = source_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_collider_dynamic(SagePackContext* ctx,
                                          const char* vpath,
                                          const char* source_path,
                                          uint32_t max_hulls) {
    if (!ctx || !vpath || !source_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::ColliderDynamic;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_COLLIDER;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    e.src_a = source_path;
    e.max_hulls = max_hulls ? max_hulls : 16u;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_audio_bank(SagePackContext* ctx,
                                    const char* vpath,
                                    const SagePackAudioItem* items,
                                    uint32_t item_count) {
    if (!ctx || !vpath || !items || item_count == 0u) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::AudioBank;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_AUDIO_BANK;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    for (uint32_t i = 0u; i < item_count; ++i) {
        if (!items[i].name || !items[i].file_path) return SAGE_ERR_ARGUMENT;
        e.audio_items.push_back({ items[i].name, items[i].file_path });
    }
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_schema(SagePackContext* ctx,
                                const char* vpath,
                                const char* ini_path) {
    if (!ctx || !vpath || !ini_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Schema;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SCHEMA;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.src_a = ini_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

/* S2: packs a pre-built SAGEBIN1 schema blob (multi-instance tables authored
 * by host bakers); compression stays in sage_pack. */
SageResult sage_pack_add_schema_raw(SagePackContext* ctx,
                                    const char* vpath,
                                    const uint8_t* bin1_bytes,
                                    size_t byte_size) {
    if (!ctx || !vpath || !bin1_bytes || byte_size < 16u) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::SchemaRaw;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SCHEMA;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.raw_schema.assign(bin1_bytes, bin1_bytes + byte_size);
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_blob(SagePackContext* ctx,
                              const char* vpath,
                              const char* file_path) {
    if (!ctx || !vpath || !file_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Blob;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_BLOB;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.src_a = file_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_script(SagePackContext* ctx,
                                const char* vpath,
                                const char* wak_file_path) {
    if (!ctx || !vpath || !wak_file_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Script;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SCRIPT;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.src_a = wak_file_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_script_raw(SagePackContext* ctx,
                                    const char* vpath,
                                    const uint8_t* wak1_bytes,
                                    size_t byte_size) {
    if (!ctx || !vpath || !wak1_bytes || byte_size < 16u) return SAGE_ERR_ARGUMENT;
    if (std::memcmp(wak1_bytes, "SAGEWAK1", 8u) != 0) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::ScriptRaw;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SCRIPT;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.raw_schema.assign(wak1_bytes, wak1_bytes + byte_size);
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

static bool write_host_bytes(const char* path, const void* data, size_t size) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    bool ok = (size == 0u || std::fwrite(data, 1u, size, f) == size);
    if (std::fclose(f) != 0) ok = false;
    return ok;
}

SageResult sage_pack_write_waka_assets_digest(const SagePackContext* ctx,
                                              const char* out_digest_path,
                                              const char* out_index_json_path) {
    if (!ctx || !out_digest_path || !out_digest_path[0]) return SAGE_ERR_ARGUMENT;
    std::vector<WakaAssetEntry> entries;
    entries.reserve(ctx->entries.size());
    for (const auto& e : ctx->entries) {
        SageGuid g = (e.guid.lo || e.guid.hi) ? e.guid : sage_guid_from_name(e.vpath.c_str(), 0u);
        WakaAssetEntry wa{};
        wa.virtual_path = e.vpath.c_str();
        wa.asset_type = static_cast<WakaAssetType>(e.type);
        wa.guid_lo = g.lo;
        wa.guid_hi = g.hi;
        wa.deprecated_alias = nullptr;
        entries.push_back(wa);
    }
    WakaAssetsOutput out{};
    WakaDiagnostic diag{};
    int rc = waka_assets_generate_digest(
        entries.empty() ? nullptr : entries.data(), entries.size(), &out, &diag);
    if (rc != 0 || !out.digest_waka) {
        waka_assets_output_free(&out);
        return SAGE_ERR_ARGUMENT;
    }
    bool wrote = write_host_bytes(out_digest_path, out.digest_waka, out.digest_waka_size);
    if (wrote && out_index_json_path && out_index_json_path[0] && out.index_json) {
        wrote = write_host_bytes(out_index_json_path, out.index_json, out.index_json_size);
    }
    waka_assets_output_free(&out);
    return wrote ? SAGE_OK : SAGE_ERR_ARGUMENT;
}

/* S7: packs a pre-serialized SAGEBIN1 scene blob with the SCENE asset type so
 * the player / runtime can load it via sage_asset_load(..., SAGE_ASSET_SCENE). */
SageResult sage_pack_add_scene(SagePackContext* ctx, const char* vpath, const char* file_path) {
    if (!ctx || !vpath || !file_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Blob;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SCENE;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.src_a = file_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_volume(SagePackContext* ctx,const char* vpath,const char* file_path) {
    if(!ctx||!vpath||!file_path)return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;e.kind=EntryKind::Volume;e.vpath=normalize_vpath(vpath);e.type=SAGE_ASSET_VOLUME;e.preferred_codec=SAGE_PACK_COMP_NONE;e.phys_raw_no_compress=true;e.src_a=file_path;
    if(e.vpath.empty())return SAGE_ERR_ARGUMENT;ctx->entries.push_back(std::move(e));return SAGE_OK;
}

SageResult sage_pack_add_pong_scene(SagePackContext* ctx, const char* vpath) {
    if (!ctx || !vpath) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::PongScene;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SCENE;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_subpack(SagePackContext* ctx,
                                 const char* vpath,
                                 const char* subpack_path) {
    if (!ctx || !vpath || !subpack_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Subpack;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SUBPACK;
    e.preferred_codec = SAGE_PACK_COMP_NONE;
    e.phys_raw_no_compress = true;
    e.src_a = subpack_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_material(SagePackContext* ctx,
                                  const char* vpath,
                                  const char* source_path) {
    if (!ctx || !vpath || !source_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Material;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_MATERIAL;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.src_a = source_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_bsdf_lut(SagePackContext* ctx,
                                  const char* vpath) {
    if (!ctx || !vpath) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::BsdfLut;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_TEXTURE;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_sss_lut(SagePackContext* ctx,
                                 const char* vpath) {
    if (!ctx || !vpath) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::SssLut;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_TEXTURE;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_s2l_shader(SagePackContext* ctx,
                                    const char* vpath,
                                    const char* stage,
                                    const char* s2l_path,
                                    const char* defines_csv) {
    if (!ctx || !vpath || !stage || !s2l_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::S2lShader;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_SHADER;
    e.preferred_codec = SAGE_PACK_COMP_ZSTD;
    e.stage = stage;
    e.src_a = s2l_path;
    e.src_b = defines_csv ? defines_csv : "";
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_transpile_s2l(const char* s2l_source,
                                   const char* stage,
                                   SageS2lTarget target,
                                   const char* defines_csv,
                                   char* out_buf,
                                   size_t out_cap,
                                   size_t* out_len) {
    if (!s2l_source || !stage || !out_buf || out_cap == 0u) return SAGE_ERR_ARGUMENT;
    std::string out;
    if (!transpile_s2l_string(s2l_source, stage, target, defines_csv ? defines_csv : "", out)) {
        return SAGE_ERR_ARGUMENT;
    }
    if (out_len) *out_len = out.size();
    if (out.size() + 1u > out_cap) return SAGE_ERR_LIMIT;
    std::memcpy(out_buf, out.data(), out.size());
    out_buf[out.size()] = '\0';
    return SAGE_OK;
}

SageResult sage_pack_add_ibl(SagePackContext* ctx,
                             const char* vpath,
                             const char* source_spec) {
    if (!ctx || !vpath || !source_spec) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Ibl;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_IBL;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    e.src_a = source_spec;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

SageResult sage_pack_add_probe(SagePackContext* ctx,
                               const char* vpath,
                               const char* spec_path) {
    if (!ctx || !vpath || !spec_path) return SAGE_ERR_ARGUMENT;
    RegisteredEntry e;
    e.kind = EntryKind::Probe;
    e.vpath = normalize_vpath(vpath);
    e.type = SAGE_ASSET_PROBE;
    e.preferred_codec = SAGE_PACK_COMP_LZ4;
    e.src_a = spec_path;
    if (e.vpath.empty()) return SAGE_ERR_ARGUMENT;
    ctx->entries.push_back(std::move(e));
    return SAGE_OK;
}

static SageResult run_cook_and_pack(SagePackContext* ctx,
                                    const char* output_pack_path,
                                    const char* base_pack_path,
                                    bool delta_only,
                                    SagePackBuildStats* out_stats) {
    if (!ctx || !output_pack_path || !output_pack_path[0] || ctx->entries.empty()) {
        return SAGE_ERR_ARGUMENT;
    }

    std::set<uint64_t> paths;
    std::set<std::pair<uint64_t, uint64_t>> guids;
    for (const auto& e : ctx->entries) {
        SageGuid g = (e.guid.lo || e.guid.hi) ? e.guid : sage_guid_from_name(e.vpath.c_str(), 0u);
        if (!paths.insert(pack_xxh64_str(e.vpath)).second || !guids.insert({g.lo, g.hi}).second)
            return SAGE_ERR_ARGUMENT;
    }
    std::mutex cb_mtx;
    PackDiagSink diag{ ctx->diag_fn, ctx->diag_ud, &cb_mtx };

    std::unordered_map<uint64_t, uint64_t> base_map;
    bool is_patch = (base_pack_path && base_pack_path[0] != '\0');
    if (is_patch) {
        if (!load_base_hashes(base_pack_path, base_map)) {
            diag.emit(SAGE_PACK_LOG_ERROR, base_pack_path, 0u, "failed to load base archive hashes");
            return SAGE_ERR_NOT_FOUND;
        }
    }

    const uint32_t total = (uint32_t)ctx->entries.size();
    std::vector<CookedEntry> cooked(total);
    std::vector<uint8_t> ok_flags(total, 0u);
    std::atomic<uint32_t> next_idx{0u};
    std::atomic<uint32_t> completed{0u};
    std::atomic<bool> failed{false};
    std::atomic<bool> cancelled{false};

    auto worker = [&]() {
        while (true) {
            if (failed.load() || cancelled.load()) break;
            uint32_t idx = next_idx.fetch_add(1u);
            if (idx >= total) break;
            if (!cook_single_entry(ctx->entries[idx], ctx->cache_dir, ctx->glslc_path, ctx->strip_meta, diag, cooked[idx])) {
                failed.store(true);
                break;
            }
            ok_flags[idx] = 1u;
            uint32_t done = completed.fetch_add(1u) + 1u;
            if (ctx->progress_fn) {
                std::lock_guard<std::mutex> lk(cb_mtx);
                if (ctx->progress_fn(done, total, ctx->entries[idx].vpath.c_str(), ctx->progress_ud) != 0) {
                    cancelled.store(true);
                }
            }
        }
    };

    uint32_t nthreads = ctx->worker_threads;
    if (nthreads > total) nthreads = total;
    if (nthreads > 1u) {
        std::vector<std::thread> threads;
        threads.reserve(nthreads);
        for (uint32_t t = 0u; t < nthreads; ++t) threads.emplace_back(worker);
        for (auto& th : threads) th.join();
    } else {
        worker();
    }

    SagePackBuildStats stats = {};
    stats.total_entries = total;
    for (uint32_t i = 0u; i < total; ++i) {
        if (ok_flags[i]) {
            if (cooked[i].from_cache) stats.cached_entries++;
            else stats.rebuilt_entries++;
        }
    }

    if (cancelled.load()) {
        stats.cancelled = 1;
        if (out_stats) *out_stats = stats;
        return SAGE_ERR_BUSY;
    }
    if (failed.load()) {
        if (out_stats) *out_stats = stats;
        return SAGE_ERR_RENDER;
    }

    std::vector<CookedEntry> to_emit;
    to_emit.reserve(total);
    for (auto& it : cooked) {
        auto found = base_map.find(it.path_hash);
        if (found != base_map.end()) {
            it.base_xxh64 = found->second;
            if (delta_only && found->second == it.content_xxh64) {
                continue; /* Identical to base pack — skip in delta patch! */
            }
        }
        to_emit.push_back(std::move(it));
    }

    SageResult res = write_sagepak2_file(output_pack_path, to_emit,
                                         ctx->write_debug_trailer, is_patch, stats, diag);
    if (out_stats) *out_stats = stats;
    return res;
}

SageResult sage_pack_build(SagePackContext* ctx,
                           const char* output_pack_path,
                           const char* optional_patch_base_path,
                           SagePackBuildStats* out_stats) {
    return run_cook_and_pack(ctx, output_pack_path, optional_patch_base_path, false, out_stats);
}

SageResult sage_pack_build_delta_patch(SagePackContext* ctx,
                                       const char* base_pack_path,
                                       const char* output_patch_path,
                                       SagePackBuildStats* out_stats) {
    if (!base_pack_path || !base_pack_path[0]) return SAGE_ERR_ARGUMENT;
    return run_cook_and_pack(ctx, output_patch_path, base_pack_path, true, out_stats);
}

SageResult sage_pack_audit_budget(const char* pack_path, SagePackBudgetReport* out_report) {
    if (!pack_path || !out_report) return SAGE_ERR_ARGUMENT;
    std::memset(out_report, 0, sizeof(*out_report));

    std::vector<uint8_t> file;
    if (!read_file_bytes(pack_path, file) || file.size() < sizeof(SagePack2Header)) {
        return SAGE_ERR_NOT_FOUND;
    }

    auto audit_slice = [&](auto& self, size_t base_off, size_t slice_len) -> bool {
        if (base_off + sizeof(SagePack2Header) > file.size()) return false;
        SagePack2Header hdr = {};
        std::memcpy(&hdr, file.data() + base_off, sizeof(hdr));
        if (std::memcmp(hdr.magic, SAGE_PACK2_MAGIC, 8u) != 0) return false;

        const uint8_t* toc = file.data() + base_off + hdr.toc_offset;
        const SagePack2Entry* entries = reinterpret_cast<const SagePack2Entry*>(
            toc + hdr.entry_count * sizeof(uint64_t));
        const SagePack2Chunk* chunks = reinterpret_cast<const SagePack2Chunk*>(
            reinterpret_cast<const uint8_t*>(entries) + hdr.entry_count * sizeof(SagePack2Entry));
        (void)slice_len;

        for (uint32_t i = 0u; i < hdr.entry_count; ++i) {
            const SagePack2Entry& e = entries[i];
            if (e.asset_type == SAGE_ASSET_SUBPACK && e.phys_chunk_count == 1u) {
                const SagePack2Chunk& ch = chunks[e.first_phys_chunk];
                if (ch.codec == SAGE_PACK_COMP_NONE) {
                    out_report->subpack_count++;
                    self(self, base_off + (size_t)ch.file_offset, (size_t)ch.uncompressed_size);
                }
            } else if (e.asset_type == SAGE_ASSET_TEXTURE && e.virt_chunk_count > 0u) {
                std::vector<uint8_t> vbuf(e.virt_size);
                size_t cur = 0u;
                for (uint32_t c = 0u; c < e.virt_chunk_count; ++c) {
                    const SagePack2Chunk& ch = chunks[e.first_virt_chunk + c];
                    const uint8_t* src = file.data() + base_off + ch.file_offset;
                    if (ch.codec == SAGE_PACK_COMP_NONE) {
                        std::memcpy(vbuf.data() + cur, src, ch.uncompressed_size);
                    } else if (ch.codec == SAGE_PACK_COMP_LZ4) {
                        LZ4_decompress_safe((const char*)src, (char*)(vbuf.data() + cur),
                                            (int)ch.compressed_size, (int)ch.uncompressed_size);
                    } else if (ch.codec == SAGE_PACK_COMP_ZSTD) {
                        sage_zstd_host_decompress(vbuf.data() + cur, ch.uncompressed_size,
                                                  src, ch.compressed_size);
                    }
                    cur += ch.uncompressed_size;
                }
                if (vbuf.size() >= sizeof(SageTexture2Header) &&
                    std::memcmp(vbuf.data(), SAGE_TEX2_MAGIC, 8u) == 0) {
                    SageTexture2Header th = {};
                    std::memcpy(&th, vbuf.data(), sizeof(th));
                    const SageTexture2Mip* mips = reinterpret_cast<const SageTexture2Mip*>(
                        vbuf.data() + sizeof(th));
                    out_report->texture_count++;
                    if (th.rgba_format == (uint32_t)SAGE_GPU_FORMAT_RGBA16_FLOAT &&
                        th.astc_format == (uint32_t)SAGE_GPU_FORMAT_UNDEFINED &&
                        th.bcn_format  == (uint32_t)SAGE_GPU_FORMAT_UNDEFINED) {
                        out_report->lut_count++;
                        for (uint32_t m = 0u; m < th.mip_count; ++m) {
                            out_report->lut_bytes += mips[m].rgba_size;
                        }
                    }
                    for (uint32_t bias = 0u; bias < 4u; ++bias) {
                        uint32_t start = std::min(bias, th.mip_count - 1u);
                        for (uint32_t m = start; m < th.mip_count; ++m) {
                            out_report->rgba_bytes[bias] += mips[m].rgba_size;
                            out_report->astc_bytes[bias] += mips[m].astc_size;
                            out_report->bc7_bytes[bias]  += mips[m].bcn_size;
                        }
                    }
                }
            } else if (e.asset_type == SAGE_ASSET_MATERIAL && e.virt_chunk_count > 0u) {
                std::vector<uint8_t> vbuf(e.virt_size);
                size_t cur = 0u;
                for (uint32_t c = 0u; c < e.virt_chunk_count; ++c) {
                    const SagePack2Chunk& ch = chunks[e.first_virt_chunk + c];
                    const uint8_t* src = file.data() + base_off + ch.file_offset;
                    if (ch.codec == SAGE_PACK_COMP_NONE) {
                        std::memcpy(vbuf.data() + cur, src, ch.uncompressed_size);
                    } else if (ch.codec == SAGE_PACK_COMP_LZ4) {
                        LZ4_decompress_safe((const char*)src, (char*)(vbuf.data() + cur),
                                            (int)ch.compressed_size, (int)ch.uncompressed_size);
                    } else if (ch.codec == SAGE_PACK_COMP_ZSTD) {
                        sage_zstd_host_decompress(vbuf.data() + cur, ch.uncompressed_size,
                                                  src, ch.compressed_size);
                    }
                    cur += ch.uncompressed_size;
                }
                out_report->material_asset_count++;
                out_report->material_bytes += e.virt_size;
                if (vbuf.size() >= sizeof(SageMaterialBlobHeader) &&
                    std::memcmp(vbuf.data(), SAGE_MTL1_MAGIC, 8u) == 0) {
                    uint32_t mcount = 0u;
                    std::memcpy(&mcount, vbuf.data() + 12u, sizeof(uint32_t));
                    out_report->material_record_count += mcount;
                }
            } else if (e.asset_type == SAGE_ASSET_IBL) {
                out_report->ibl_count++;
                out_report->ibl_bytes += (uint64_t)e.virt_size + (uint64_t)e.phys_size;
            }
        }
        return true;
    };

    return audit_slice(audit_slice, 0u, file.size()) ? SAGE_OK : SAGE_ERR_ARGUMENT;
}

} /* extern "C" */
