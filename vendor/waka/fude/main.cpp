/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/waka_query.h"
#include "waka/waka_bind.h"
#include "waka/waka_assets.h"
#include "waka/container.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

static const char* kFudeVersion = "fude 0.0.1-dev; query ABI 1; bind ABI 1; assets ABI 1; container 1; Luau 0.749 (bytecode 14)";

std::string sha256_hex(const void* data, size_t size) {
    unsigned char d[32];
    waka_sha256(data, size, d);
    char out[65];
    for (int i = 0; i < 32; ++i) std::snprintf(out + 2 * i, 3, "%02x", d[i]);
    out[64] = '\0';
    return out;
}

struct Provider {
    std::vector<fs::path> roots;
    std::string buffer;
    std::set<fs::path> inputs;
    std::map<std::string, std::string> read_hashes; // virtual_path -> sha256_hex

    bool resolve_and_read(const char* vpath, std::string& out_bytes, fs::path* out_real = nullptr) const {
        if (!vpath || !vpath[0]) return false;
        for (const auto& r : roots) {
            fs::path resolved = fs::weakly_canonical(r / vpath);
            auto relative = resolved.lexically_relative(r);
            if (relative.empty() || relative.is_absolute()) continue;
            bool escapes = false;
            for (const auto& part : relative) if (part == "..") { escapes = true; break; }
            if (escapes) continue;
            std::ifstream input(resolved, std::ios::binary);
            if (!input) continue;
            out_bytes.clear();
            char block[4096];
            while (input) {
                input.read(block, sizeof(block));
                out_bytes.append(block, static_cast<size_t>(input.gcount()));
                if (out_bytes.size() > 1024 * 1024) {
                    if (out_real) *out_real = resolved;
                    return true;
                }
            }
            if (!input.eof()) continue;
            if (out_real) *out_real = resolved;
            return true;
        }
        return false;
    }

    static int read(void* ud, const char* path, const char** bytes, size_t* size) noexcept {
        try {
            auto& self = *static_cast<Provider*>(ud);
            fs::path real;
            if (!self.resolve_and_read(path, self.buffer, &real)) return 1;
            self.inputs.insert(real);
            self.read_hashes[path] = sha256_hex(self.buffer.data(), self.buffer.size());
            *bytes = self.buffer.data();
            *size = self.buffer.size();
            return 0;
        } catch (...) {
            return 1;
        }
    }
};

void atomic_write(const fs::path& output, const unsigned char* bytes, size_t size) {
    fs::path temporary;
    FILE* stream = nullptr;
    for (unsigned i = 0; i < 64 && !stream; ++i) {
        temporary = output.string() + ".tmp." + std::to_string(getpid()) + "." + std::to_string(i);
        stream = std::fopen(temporary.c_str(), "wbx");
    }
    if (!stream) throw std::runtime_error("Cannot create output temporary file");
    bool okay = std::fwrite(bytes, 1, size, stream) == size;
    if (std::fclose(stream)) okay = false;
    if (!okay || std::rename(temporary.c_str(), output.c_str())) {
        std::remove(temporary.c_str());
        throw std::runtime_error("Cannot atomically write output file");
    }
}

bool read_file_bytes(const fs::path& p, std::vector<unsigned char>& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

int usage(const char* message) {
    if (message) std::fprintf(stderr, "fude: %s\n", message);
    std::fprintf(stderr,
        "usage: fude check|build FILE [--root DIR]... [--format=json] [--package]\n"
        "       [--sage-digest PATH] [--assets-digest PATH] [--game-digest PATH]\n"
        "       build: [-o FILE] [--strip-meta] [--strip-debug] [--cache-dir DIR] [--cache-status]\n"
        "       fude bind FILE... [--out-thunks FILE] [--out-conformance FILE]\n"
        "       [--out-digest FILE] [--out-symbols FILE] [--format=json]\n"
        "       fude assets MANIFEST.json [--out-digest FILE] [--out-index FILE] [--format=json]\n"
        "       fude doc FILE [--root DIR]... [--sage-digest PATH] [-o FILE]\n"
        "       fude version\n");
    return 2;
}

/* ---------- Minimal JSON reader for `fude assets` manifest ---------- */

struct JsonReader {
    const std::string& s;
    size_t pos = 0;

    void skip() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) pos++;
    }
    bool match(char c) {
        skip();
        if (pos < s.size() && s[pos] == c) { pos++; return true; }
        return false;
    }
    bool parse_string(std::string& out) {
        skip();
        if (pos >= s.size() || s[pos] != '"') return false;
        pos++;
        out.clear();
        while (pos < s.size() && s[pos] != '"') {
            if (s[pos] == '\\') {
                pos++;
                if (pos >= s.size()) return false;
                char e = s[pos++];
                if (e == 'n') out.push_back('\n');
                else if (e == 't') out.push_back('\t');
                else if (e == 'r') out.push_back('\r');
                else out.push_back(e);
            } else {
                out.push_back(s[pos++]);
            }
        }
        if (pos >= s.size() || s[pos] != '"') return false;
        pos++;
        return true;
    }
    bool parse_u64(uint64_t& out) {
        skip();
        size_t start = pos;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) pos++;
        if (pos == start) return false;
        out = std::strtoull(s.substr(start, pos - start).c_str(), nullptr, 10);
        return true;
    }
    bool skip_value() {
        skip();
        if (pos >= s.size()) return false;
        char ch = s[pos];
        if (ch == '"') { std::string tmp; return parse_string(tmp); }
        if (ch == '{') {
            pos++;
            if (match('}')) return true;
            do { std::string k; if (!parse_string(k) || !match(':') || !skip_value()) return false; } while (match(','));
            return match('}');
        }
        if (ch == '[') {
            pos++;
            if (match(']')) return true;
            do { if (!skip_value()) return false; } while (match(','));
            return match(']');
        }
        if (s.compare(pos, 4, "true") == 0) { pos += 4; return true; }
        if (s.compare(pos, 5, "false") == 0) { pos += 5; return true; }
        if (s.compare(pos, 4, "null") == 0) { pos += 4; return true; }
        size_t start = pos;
        if (s[pos] == '-') pos++;
        while (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E' || s[pos] == '+' || s[pos] == '-')) pos++;
        return pos > start;
    }
};

bool parse_asset_type_str(const std::string& name, WakaAssetType& out) {
    static const std::map<std::string, WakaAssetType> kMap = {
        {"blob", WAKA_ASSET_BLOB}, {"shader", WAKA_ASSET_SHADER}, {"texture", WAKA_ASSET_TEXTURE},
        {"mesh", WAKA_ASSET_MESH}, {"audio", WAKA_ASSET_AUDIO}, {"scene", WAKA_ASSET_SCENE},
        {"subpack", WAKA_ASSET_SUBPACK}, {"audio_bank", WAKA_ASSET_AUDIO_BANK}, {"schema", WAKA_ASSET_SCHEMA},
        {"texstore", WAKA_ASSET_TEXSTORE}, {"collider", WAKA_ASSET_COLLIDER}, {"material", WAKA_ASSET_MATERIAL},
        {"ibl", WAKA_ASSET_IBL}, {"volume", WAKA_ASSET_VOLUME}, {"probe", WAKA_ASSET_PROBE},
        {"script", WAKA_ASSET_SCRIPT}
    };
    std::string lower;
    for (unsigned char c : name) lower.push_back(static_cast<char>(std::tolower(c)));
    auto it = kMap.find(lower);
    if (it == kMap.end()) return false;
    out = it->second;
    return true;
}

bool parse_guid_string(const std::string& g, uint64_t& hi, uint64_t& lo) {
    size_t dash = g.find('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 >= g.size()) return false;
    char* e1 = nullptr;
    char* e2 = nullptr;
    hi = std::strtoull(g.substr(0, dash).c_str(), &e1, 16);
    lo = std::strtoull(g.substr(dash + 1).c_str(), &e2, 16);
    return e1 && *e1 == '\0' && e2 && *e2 == '\0';
}

struct OwnedAsset {
    std::string path;
    std::string alias;
    WakaAssetType type = WAKA_ASSET_BLOB;
    uint64_t guid_lo = 0;
    uint64_t guid_hi = 0;
};

bool parse_asset_array(JsonReader& r, std::vector<OwnedAsset>& out) {
    if (!r.match('[')) return false;
    if (r.match(']')) return true;
    do {
        if (!r.match('{')) return false;
        OwnedAsset a;
        if (!r.match('}')) {
            do {
                std::string key;
                if (!r.parse_string(key) || !r.match(':')) return false;
                if (key == "path" || key == "vpath" || key == "virtual_path") {
                    if (!r.parse_string(a.path)) return false;
                } else if (key == "deprecated_alias" || key == "alias") {
                    r.skip();
                    if (r.pos + 4 <= r.s.size() && r.s.compare(r.pos, 4, "null") == 0) { r.pos += 4; }
                    else if (!r.parse_string(a.alias)) return false;
                } else if (key == "type" || key == "asset_type") {
                    r.skip();
                    if (r.pos < r.s.size() && r.s[r.pos] == '"') {
                        std::string ts;
                        if (!r.parse_string(ts) || !parse_asset_type_str(ts, a.type)) return false;
                    } else {
                        uint64_t tv = 0;
                        if (!r.parse_u64(tv)) return false;
                        a.type = static_cast<WakaAssetType>(tv);
                    }
                } else if (key == "guid_lo") {
                    if (!r.parse_u64(a.guid_lo)) return false;
                } else if (key == "guid_hi") {
                    if (!r.parse_u64(a.guid_hi)) return false;
                } else if (key == "guid") {
                    std::string gs;
                    if (!r.parse_string(gs) || !parse_guid_string(gs, a.guid_hi, a.guid_lo)) return false;
                } else {
                    if (!r.skip_value()) return false;
                }
            } while (r.match(','));
            if (!r.match('}')) return false;
        }
        out.push_back(std::move(a));
    } while (r.match(','));
    return r.match(']');
}

int run_assets(int argc, char** argv) {
    std::string manifest_path, out_digest, out_index;
    bool json = false;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--format=json") json = true;
        else if (arg == "--out-digest" || arg == "--out-index") {
            if (++i == argc) return usage("Missing option value");
            if (arg == "--out-digest") out_digest = argv[i];
            else out_index = argv[i];
        } else if (!arg.empty() && arg[0] == '-') return usage("Unknown option");
        else if (manifest_path.empty()) manifest_path = arg;
        else return usage("Expected one asset manifest file");
    }
    if (manifest_path.empty()) return usage("Missing asset manifest file");
    fs::path mp = fs::weakly_canonical(fs::absolute(manifest_path));
    std::ifstream in(mp, std::ios::binary);
    if (!in) { std::fprintf(stderr, "fude: cannot read %s\n", manifest_path.c_str()); return 2; }
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    JsonReader reader{raw, 0};
    std::vector<OwnedAsset> owned;
    reader.skip();
    bool ok = false;
    if (reader.pos < raw.size() && raw[reader.pos] == '[') {
        ok = parse_asset_array(reader, owned);
    } else if (reader.match('{')) {
        if (!reader.match('}')) {
            do {
                std::string k;
                if (!reader.parse_string(k) || !reader.match(':')) { ok = false; break; }
                if (k == "entries" || k == "assets") { ok = parse_asset_array(reader, owned); if (!ok) break; }
                else if (!reader.skip_value()) { ok = false; break; }
            } while (reader.match(','));
            if (ok && !reader.match('}')) ok = false;
        } else {
            ok = true;
        }
    }
    if (!ok) { std::fprintf(stderr, "fude: malformed asset manifest JSON\n"); return 2; }

    for (const auto& dst : {out_digest, out_index}) {
        if (!dst.empty() && fs::weakly_canonical(fs::absolute(dst)) == mp)
            return usage("Output cannot replace input manifest");
    }

    std::vector<WakaAssetEntry> entries;
    entries.reserve(owned.size());
    for (const auto& a : owned) {
        entries.push_back({
            a.path.c_str(), a.type, a.guid_lo, a.guid_hi,
            a.alias.empty() ? nullptr : a.alias.c_str()
        });
    }

    WakaAssetsOutput out{};
    WakaDiagnostic diag{};
    int status = waka_assets_generate_digest(entries.data(), entries.size(), &out, &diag);
    if (status == 0) {
        if (!out_digest.empty()) atomic_write(out_digest, reinterpret_cast<const unsigned char*>(out.digest_waka), out.digest_waka_size);
        if (!out_index.empty()) atomic_write(out_index, reinterpret_cast<const unsigned char*>(out.index_json), out.index_json_size);
    }
    if (json && out.diagnostics_json) {
        std::fwrite(out.diagnostics_json, 1, out.diagnostics_json_size, stdout);
        std::putchar('\n');
    } else if (status == 1 && out.diagnostics_json) {
        std::fprintf(stderr, "%s\n", out.diagnostics_json);
    }
    if (status >= 2 && diag.message[0]) std::fprintf(stderr, "fude: %s\n", diag.message);
    waka_assets_output_free(&out);
    return status;
}

int run_bind(int argc, char** argv) {
    std::vector<std::string> files;
    std::string out_thunks, out_conf, out_digest, out_symbols;
    bool json = false;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--format=json") json = true;
        else if (arg == "--out-thunks" || arg == "--out-conformance" || arg == "--out-digest" || arg == "--out-symbols") {
            if (++i == argc) return usage("Missing option value");
            if (arg == "--out-thunks") out_thunks = argv[i];
            else if (arg == "--out-conformance") out_conf = argv[i];
            else if (arg == "--out-digest") out_digest = argv[i];
            else out_symbols = argv[i];
        } else if (!arg.empty() && arg[0] == '-') return usage("Unknown option");
        else files.push_back(arg);
    }
    if (files.empty()) return usage("Missing .wakabind input file");
    std::vector<std::string> names, contents;
    std::set<fs::path> inputPaths;
    for (const auto& f : files) {
        fs::path p = fs::weakly_canonical(fs::absolute(f));
        inputPaths.insert(p);
        std::ifstream in(p, std::ios::binary);
        if (!in) { std::fprintf(stderr, "fude: cannot read %s\n", f.c_str()); return 2; }
        std::string buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        names.push_back(p.filename().generic_string());
        contents.push_back(std::move(buf));
    }
    for (const auto& dst : {out_thunks, out_conf, out_digest, out_symbols}) {
        if (!dst.empty() && inputPaths.count(fs::weakly_canonical(fs::absolute(dst))))
            return usage("Output cannot replace an input source");
    }
    std::vector<WakaBindInput> inputs;
    for (size_t i = 0; i < names.size(); ++i) inputs.push_back({names[i].c_str(), contents[i].data(), contents[i].size()});
    WakaBindOutput out{};
    WakaDiagnostic diag{};
    int status = waka_bind_generate(inputs.data(), inputs.size(), &out, &diag);
    if (status == 0) {
        if (!out_thunks.empty()) atomic_write(out_thunks, reinterpret_cast<const unsigned char*>(out.thunks_c), out.thunks_c_size);
        if (!out_conf.empty()) atomic_write(out_conf, reinterpret_cast<const unsigned char*>(out.conformance_c), out.conformance_c_size);
        if (!out_digest.empty()) atomic_write(out_digest, reinterpret_cast<const unsigned char*>(out.digest_waka), out.digest_waka_size);
        if (!out_symbols.empty()) atomic_write(out_symbols, reinterpret_cast<const unsigned char*>(out.symbols_json), out.symbols_json_size);
    }
    if (json && out.diagnostics_json) { std::fwrite(out.diagnostics_json, 1, out.diagnostics_json_size, stdout); std::putchar('\n'); }
    else if (status == 1 && out.diagnostics_json) std::fprintf(stderr, "%s\n", out.diagnostics_json);
    if (status >= 2 && diag.message[0]) std::fprintf(stderr, "fude: %s\n", diag.message);
    waka_bind_output_free(&out);
    return status;
}

/* ---------- Content-hash build cache (W5.2 / M34-compatible) ---------- */

std::string compute_primary_cache_key(
    const Provider& provider,
    const std::string& entry_vpath,
    uint32_t flags,
    const std::string& sage,
    const std::string& assets,
    const std::string& game)
{
    std::ostringstream key;
    key << "WAKA_CACHE_V1\n" << kFudeVersion << "\nflags=" << flags << "\nentry=" << entry_vpath << "\n";
    auto add_file = [&](const char* label, const std::string& p) {
        if (p.empty()) { key << label << "=NONE\n"; return; }
        std::string bytes;
        if (provider.resolve_and_read(p.c_str(), bytes))
            key << label << "=" << p << ":" << sha256_hex(bytes.data(), bytes.size()) << "\n";
        else
            key << label << "=" << p << ":MISSING\n";
    };
    add_file("entry_src", entry_vpath);
    add_file("sage_digest", sage);
    add_file("assets_digest", assets);
    add_file("game_digest", game);
    std::string k = key.str();
    return sha256_hex(k.data(), k.size());
}

bool try_cache_hit(const fs::path& cache_dir, const std::string& primary_key,
                   const Provider& provider, std::vector<unsigned char>& out_blob)
{
    fs::path meta_path = cache_dir / (primary_key + ".meta");
    std::ifstream mf(meta_path, std::ios::binary);
    if (!mf) return false;
    std::map<std::string, std::string> checked_cache;
    std::string line;
    while (std::getline(mf, line)) {
        if (line.rfind("v1\t", 0) != 0) continue;
        size_t pos = 3;
        size_t tab = line.find('\t', pos);
        std::string blob_key = (tab == std::string::npos) ? line.substr(pos) : line.substr(pos, tab - pos);
        if (blob_key.size() != 64) continue;
        bool all_match = true;
        if (tab != std::string::npos) {
            pos = tab + 1;
            while (pos < line.size()) {
                size_t next = line.find('\t', pos);
                std::string pair = (next == std::string::npos) ? line.substr(pos) : line.substr(pos, next - pos);
                size_t eq = pair.rfind('=');
                if (eq == std::string::npos || eq == 0) { all_match = false; break; }
                std::string dpath = pair.substr(0, eq);
                std::string dsha = pair.substr(eq + 1);
                auto it = checked_cache.find(dpath);
                if (it == checked_cache.end()) {
                    std::string buf;
                    if (!provider.resolve_and_read(dpath.c_str(), buf)) { all_match = false; break; }
                    it = checked_cache.emplace(dpath, sha256_hex(buf.data(), buf.size())).first;
                }
                if (it->second != dsha) { all_match = false; break; }
                if (next == std::string::npos) break;
                pos = next + 1;
            }
        }
        if (!all_match) continue;
        fs::path blob_path = cache_dir / (blob_key + ".wak");
        if (read_file_bytes(blob_path, out_blob) && sha256_hex(out_blob.data(), out_blob.size()) == blob_key)
            return true;
    }
    return false;
}

void store_cache(const fs::path& cache_dir, const std::string& primary_key,
                 const Provider& provider, const unsigned char* container, size_t container_size)
{
    fs::create_directories(cache_dir);
    std::string blob_key = sha256_hex(container, container_size);
    fs::path blob_path = cache_dir / (blob_key + ".wak");
    if (!fs::exists(blob_path)) atomic_write(blob_path, container, container_size);
    std::ostringstream rec;
    rec << "v1\t" << blob_key;
    for (const auto& kv : provider.read_hashes)
        rec << "\t" << kv.first << "=" << kv.second;
    std::string new_line = rec.str();

    fs::path meta_path = cache_dir / (primary_key + ".meta");
    std::vector<std::string> lines;
    bool present = false;
    {
        std::ifstream in(meta_path, std::ios::binary);
        std::string cur;
        while (std::getline(in, cur)) {
            if (!cur.empty()) {
                if (cur == new_line) present = true;
                lines.push_back(cur);
            }
        }
    }
    if (!present) {
        lines.push_back(new_line);
        std::ostringstream out;
        for (const auto& l : lines) out << l << "\n";
        std::string mstr = out.str();
        atomic_write(meta_path, reinterpret_cast<const unsigned char*>(mstr.data()), mstr.size());
    }
}

/* ---------- W8.5 `fude doc`: generated reference from schemas/effects ---------- */

struct JVal {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
    bool b = false; double num = 0; std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;
    const JVal* get(const std::string& k) const {
        for (const auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    std::string scalar() const {
        if (type == STR) return str;
        if (type == BOOL) return b ? "true" : "false";
        if (type == NUM) { std::ostringstream os; os << num; return os.str(); }
        if (type == NUL) return "nil";
        return "";
    }
};

bool parse_jval(JsonReader& r, JVal& out) {
    r.skip();
    if (r.pos >= r.s.size()) return false;
    char c = r.s[r.pos];
    if (c == '"') { out.type = JVal::STR; return r.parse_string(out.str); }
    if (c == '{') {
        out.type = JVal::OBJ; r.pos++;
        if (r.match('}')) return true;
        do {
            std::string k; JVal v;
            if (!r.parse_string(k) || !r.match(':') || !parse_jval(r, v)) return false;
            out.obj.emplace_back(k, std::move(v));
        } while (r.match(','));
        return r.match('}');
    }
    if (c == '[') {
        out.type = JVal::ARR; r.pos++;
        if (r.match(']')) return true;
        do { JVal v; if (!parse_jval(r, v)) return false; out.arr.push_back(std::move(v)); } while (r.match(','));
        return r.match(']');
    }
    if (r.s.compare(r.pos, 4, "true") == 0) { out.type = JVal::BOOL; out.b = true; r.pos += 4; return true; }
    if (r.s.compare(r.pos, 5, "false") == 0) { out.type = JVal::BOOL; out.b = false; r.pos += 5; return true; }
    if (r.s.compare(r.pos, 4, "null") == 0) { out.type = JVal::NUL; r.pos += 4; return true; }
    size_t start = r.pos;
    if (r.s[r.pos] == '-') r.pos++;
    while (r.pos < r.s.size() && (std::isdigit((unsigned char)r.s[r.pos]) || r.s[r.pos] == '.' || r.s[r.pos] == 'e' || r.s[r.pos] == 'E' || r.s[r.pos] == '+' || r.s[r.pos] == '-')) r.pos++;
    if (r.pos == start) return false;
    out.type = JVal::NUM; out.num = std::strtod(r.s.substr(start, r.pos - start).c_str(), nullptr);
    return true;
}

std::string extract_chunk(const std::vector<unsigned char>& cc, const char tag[4]) {
    if (cc.size() < 16 || std::memcmp(cc.data(), "SAGEWAK1", 8) != 0) return "";
    uint32_t count = (uint32_t)cc[12] | ((uint32_t)cc[13] << 8) | ((uint32_t)cc[14] << 16) | ((uint32_t)cc[15] << 24);
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char* row = cc.data() + 16 + 24 * i;
        if (std::memcmp(row, tag, 4) != 0) continue;
        uint64_t off = 0, len = 0;
        for (int k = 0; k < 8; ++k) { off |= (uint64_t)row[8 + k] << (8 * k); len |= (uint64_t)row[16 + k] << (8 * k); }
        if (off > cc.size() || len > cc.size() - off) return "";
        return std::string((const char*)cc.data() + off, (size_t)len);
    }
    return "";
}

std::string md_escape(const std::string& s) {
    std::string out;
    for (char c : s) { if (c == '|') out += "\\|"; else if (c == '\n') out += ' '; else out += c; }
    return out;
}

std::string render_doc(const std::string& entry, const std::string& schm, const std::string& meta, const std::string& effx) {
    JVal schemas, metas, effects;
    { JsonReader r{schm, 0}; parse_jval(r, schemas); }
    { JsonReader r{meta, 0}; parse_jval(r, metas); }
    { JsonReader r{effx, 0}; parse_jval(r, effects); }
    std::ostringstream os;
    os << "# " << entry << " — generated reference\n\n";
    os << "Generated by `fude doc` from a successfully compiled module; the documented\n"
          "API is compile-verified (A2.1). Do not edit by hand.\n\n";
    if (schemas.type == JVal::ARR && !schemas.arr.empty()) {
        os << "## Components\n\n";
        for (size_t ci = 0; ci < schemas.arr.size(); ++ci) {
            const JVal& comp = schemas.arr[ci];
            const JVal* name = comp.get("name");
            const JVal* base = comp.get("base");
            const JVal* ancs = comp.get("ancestors");
            os << "### " << (name ? name->scalar() : "?");
            if (ancs && ancs->type == JVal::ARR && !ancs->arr.empty()) {
                os << " *(extends ";
                for (size_t ai = 0; ai < ancs->arr.size(); ++ai) {
                    if (ai) os << " -> ";
                    os << ancs->arr[ai].scalar();
                }
                os << ")*";
            } else if (base) {
                os << " *(extends " << base->scalar() << ")*";
            }
            os << "\n\n";
            const JVal* fields = comp.get("fields");
            if (fields && fields->type == JVal::ARR && !fields->arr.empty()) {
                os << "| Field | Type | Var | Default | Editor |\n| --- | --- | --- | --- | --- |\n";
                const JVal* mcomp = (metas.type == JVal::ARR && ci < metas.arr.size()) ? &metas.arr[ci] : nullptr;
                const JVal* mfields = mcomp ? mcomp->get("fields") : nullptr;
                for (size_t fi = 0; fi < fields->arr.size(); ++fi) {
                    const JVal& f = fields->arr[fi];
                    auto sv = [&](const char* k) { const JVal* v = f.get(k); return v ? v->scalar() : std::string(); };
                    auto bv = [&](const char* k) { const JVal* v = f.get(k); return v && v->type == JVal::BOOL && v->b; };
                    std::string editor;
                    if (mfields && mfields->type == JVal::ARR && fi < mfields->arr.size()) {
                        const JVal& mf = mfields->arr[fi];
                        if (const JVal* r = mf.get("range")) { if (r->type == JVal::ARR && r->arr.size() == 2) editor += "range [" + r->arr[0].scalar() + ", " + r->arr[1].scalar() + "] "; }
                        if (const JVal* u = mf.get("units")) editor += "units " + u->scalar() + " ";
                        if (const JVal* t = mf.get("tooltip")) editor += "— " + t->scalar();
                    }
                    if (bv("editable")) editor += " editable";
                    if (bv("readonly")) editor += " readonly";
                    os << "| " << md_escape(sv("name")) << " | " << md_escape(sv("source_type"))
                       << " | " << (bv("var") ? "yes" : "no") << " | " << md_escape(sv("default"))
                       << " | " << md_escape(editor) << " |\n";
                }
                os << "\n";
            }
        }
    }
    if (effects.type == JVal::ARR && !effects.arr.empty()) {
        os << "## Functions\n\n| Name | Effects |\n| --- | --- |\n";
        for (const JVal& f : effects.arr) {
            const JVal* name = f.get("name");
            std::string eff;
            auto bv = [&](const char* k) { const JVal* v = f.get(k); return v && v->type == JVal::BOOL && v->b; };
            if (bv("writes")) eff += "@transacts ";
            if (bv("suspends")) eff += "@suspends ";
            if (bv("decides")) eff += "@decides ";
            if (eff.empty()) eff = "read-only";
            os << "| " << md_escape(name ? name->scalar() : "?") << " | " << eff << "|\n";
        }
        os << "\n";
    }
    return os.str();
}

int run_doc(int argc, char** argv) {
    std::string entry, output, sage, assets, game;
    std::vector<std::string> root_args;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--root" || arg == "-o" || arg == "--sage-digest" || arg == "--assets-digest" || arg == "--game-digest") {
            if (++i == argc) return usage("Missing option value");
            if (arg == "--root") root_args.push_back(argv[i]);
            else if (arg == "-o") output = argv[i];
            else if (arg == "--sage-digest") sage = argv[i];
            else if (arg == "--assets-digest") assets = argv[i];
            else game = argv[i];
        } else if (!arg.empty() && arg[0] == '-') return usage("Unknown option");
        else if (entry.empty()) entry = arg;
        else return usage("Expected one entry module");
    }
    if (entry.empty()) return usage("Missing entry module");
    fs::path file = fs::weakly_canonical(fs::absolute(entry));
    Provider provider;
    if (root_args.empty()) provider.roots.push_back(fs::weakly_canonical(file.parent_path()));
    else for (const auto& r : root_args) provider.roots.push_back(fs::weakly_canonical(fs::absolute(r)));
    std::string entry_vpath;
    for (const auto& r : provider.roots) {
        auto rel = file.lexically_relative(r);
        if (rel.empty() || rel.is_absolute()) continue;
        bool escapes = false;
        for (const auto& part : rel) if (part == "..") { escapes = true; break; }
        if (!escapes) { entry_vpath = rel.generic_string(); break; }
    }
    if (entry_vpath.empty()) return usage("Entry is outside the source root(s)");
    WakaFileProvider files{1, sizeof(files), &provider, Provider::read, nullptr};
    WakaQueryConfig config{1, sizeof(config), sage.empty() ? nullptr : sage.c_str(),
                           assets.empty() ? nullptr : assets.c_str(), game.empty() ? nullptr : game.c_str()};
    WakaDiagnostic diag{};
    WakaQuery* q = waka_query_create(&files, &config, &diag);
    if (!q) { std::fprintf(stderr, "fude: %s\n", diag.message); return 3; }
    WakaQueryResult res{};
    int status = waka_query_build(q, entry_vpath.c_str(), 0, &res, &diag);
    if (status != 0 || !res.container) {
        if (res.diagnostics_json) std::fprintf(stderr, "%s\n", res.diagnostics_json);
        waka_query_destroy(q);
        return status == 0 ? 1 : status;
    }
    std::vector<unsigned char> cc(res.container, res.container + res.container_size);
    waka_query_destroy(q);
    std::string doc = render_doc(entry_vpath, extract_chunk(cc, "SCHM"), extract_chunk(cc, "META"), extract_chunk(cc, "EFFX"));
    if (output.empty()) { std::fwrite(doc.data(), 1, doc.size(), stdout); }
    else atomic_write(output, reinterpret_cast<const unsigned char*>(doc.data()), doc.size());
    return 0;
}

int run(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "version") { std::puts(kFudeVersion); return 0; }
    if (argc < 3) return usage(nullptr);
    std::string command = argv[1];
    if (command == "bind") return run_bind(argc, argv);
    if (command == "assets") return run_assets(argc, argv);
    if (command == "doc") return run_doc(argc, argv);
    if (command != "check" && command != "build") return usage("Unknown command");

    std::string entry, output, sage, assets, game, cache_dir;
    std::vector<std::string> root_args;
    std::vector<std::pair<std::string, std::string>> alias_args;
    bool json = false, cache_status = false;
    uint32_t flags = 0;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--format=json") json = true;
        else if (arg == "--package") flags |= 4;
        else if (arg == "--strip-meta") flags |= 1;
        else if (arg == "--strip-debug") flags |= 2;
        else if (arg == "--cache-status") cache_status = true;
        else if (arg == "--root" || arg == "-o" || arg == "--sage-digest" ||
                 arg == "--assets-digest" || arg == "--game-digest" || arg == "--cache-dir" ||
                 arg == "--alias") {
            if (++i == argc) return usage("Missing option value");
            if (arg == "--root") root_args.push_back(argv[i]);
            else if (arg == "-o") output = argv[i];
            else if (arg == "--sage-digest") sage = argv[i];
            else if (arg == "--assets-digest") assets = argv[i];
            else if (arg == "--game-digest") game = argv[i];
            else if (arg == "--alias") {
                std::string spec = argv[i];
                auto eq = spec.find('=');
                if (eq == std::string::npos || eq == 0 || eq + 1 == spec.size()) return usage("Invalid --alias NAME=PATH");
                alias_args.push_back({spec.substr(0, eq), spec.substr(eq + 1)});
            }
            else cache_dir = argv[i];
        } else if (!arg.empty() && arg[0] == '-') return usage("Unknown option");
        else if (entry.empty()) entry = arg;
        else return usage("Expected one entry module");
    }
    if (entry.empty()) return usage("Missing entry module");
    if (command == "check" && (!output.empty() || (flags & 3) || !cache_dir.empty() || cache_status))
        return usage("Output/strip/cache options require build");

    fs::path file = fs::weakly_canonical(fs::absolute(entry));
    Provider provider;
    if (root_args.empty()) {
        provider.roots.push_back(fs::weakly_canonical(file.parent_path()));
    } else {
        for (const auto& r : root_args) provider.roots.push_back(fs::weakly_canonical(fs::absolute(r)));
    }

    std::string entry_vpath;
    for (const auto& r : provider.roots) {
        auto rel = file.lexically_relative(r);
        if (rel.empty() || rel.is_absolute()) continue;
        bool escapes = false;
        for (const auto& part : rel) if (part == "..") { escapes = true; break; }
        if (!escapes) { entry_vpath = rel.generic_string(); break; }
    }
    if (entry_vpath.empty()) return usage("Entry is outside the source root(s)");

    fs::path destination = output.empty() ? fs::path(file).replace_extension(".wak") : fs::path(output);
    fs::path abs_dest = fs::weakly_canonical(fs::absolute(destination));

    std::string primary_key;
    if (command == "build" && !cache_dir.empty()) {
        primary_key = compute_primary_cache_key(provider, entry_vpath, flags, sage, assets, game);
        std::vector<unsigned char> cached;
        if (try_cache_hit(fs::path(cache_dir), primary_key, provider, cached)) {
            if (abs_dest == file) return usage("Output cannot replace an input source");
            atomic_write(destination, cached.data(), cached.size());
            if (cache_status) std::fprintf(stderr, "fude cache: HIT %s\n", primary_key.substr(0, 16).c_str());
            if (json) std::puts("{\"schema_version\":1,\"diagnostics\":[],\"cache\":\"hit\"}");
            return 0;
        }
    }

    WakaFileProvider files{1, sizeof(files), &provider, Provider::read, nullptr};
    WakaQueryConfig config{1, sizeof(config),
                           sage.empty() ? nullptr : sage.c_str(),
                           assets.empty() ? nullptr : assets.c_str(),
                           game.empty() ? nullptr : game.c_str()};
    WakaDiagnostic diagnostic{};
    std::unique_ptr<WakaQuery, decltype(&waka_query_destroy)> query(
        waka_query_create(&files, &config, &diagnostic), waka_query_destroy);
    if (!query) { std::fprintf(stderr, "fude: %s\n", diagnostic.message); return 2; }
    for (const auto& al : alias_args) {
        if (waka_query_add_alias(query.get(), al.first.c_str(), al.second.c_str(), &diagnostic) != 0) {
            std::fprintf(stderr, "fude: %s\n", diagnostic.message);
            return 2;
        }
    }
    WakaQueryResult result{};
    int status = (command == "check")
        ? waka_query_check(query.get(), entry_vpath.c_str(), flags, &result, &diagnostic)
        : waka_query_build(query.get(), entry_vpath.c_str(), flags, &result, &diagnostic);

    if (!status && command == "build") {
        if (provider.inputs.count(abs_dest)) return usage("Output cannot replace an input source");
        atomic_write(destination, result.container, result.container_size);
        if (!cache_dir.empty()) {
            store_cache(fs::path(cache_dir), primary_key, provider, result.container, result.container_size);
            if (cache_status) std::fprintf(stderr, "fude cache: MISS %s\n", primary_key.substr(0, 16).c_str());
        }
    }
    if (json && result.diagnostics_json) {
        std::fwrite(result.diagnostics_json, 1, result.diagnostics_size, stdout);
        std::putchar('\n');
    } else if (!json) {
        for (size_t i = 0; i < result.diagnostic_count; ++i) {
            const auto& d = result.diagnostics[i];
            std::fprintf(stderr, "%s:%u:%u: error %s (%s): %s\n",
                         d.path, d.start_line + 1, d.start_column + 1, d.code, d.rule, d.message);
        }
    }
    if (status == 3) std::fprintf(stderr, "fude: %s\n", diagnostic.message);
    return status;
}

} // namespace

int main(int argc, char** argv) {
    try { return run(argc, argv); }
    catch (const std::exception& e) { std::fprintf(stderr, "fude: %s\n", e.what()); return 3; }
    catch (...) { std::fprintf(stderr, "fude: unknown internal exception\n"); return 3; }
}
