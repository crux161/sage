/* SPDX-License-Identifier: Apache-2.0 */
/* Generic host-only scene & SAGEPAK2 packer for Waka projects (zero game-specific code).
 * Commands:
 *   waka_pack_tool scene <scene_spec.json> --out <out.sagebin> [--strip-meta]
 *   waka_pack_tool pack  <pack_spec.json>  --out <out.sagepack>
 *   waka_pack_tool roundtrip <scene.sagebin> <script1.wak> [script2.wak ...]
 */
#include "waka/component.h"
#include "waka/container.h"
#include "waka/pack.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

struct ToolHost {
    size_t allocations = 0;
};
void* th_alloc(size_t n, void* u) { void* p = std::malloc(n); if (p) static_cast<ToolHost*>(u)->allocations++; return p; }
void* th_realloc(void* p, size_t n, void* u) {
    auto* h = static_cast<ToolHost*>(u);
    if (!p && n) h->allocations++;
    if (p && !n) h->allocations--;
    return std::realloc(p, n);
}
void th_free(void* p, void* u) { if (p) { static_cast<ToolHost*>(u)->allocations--; std::free(p); } }
uint64_t th_ticks(void*) { return 0; }

WakaHostOps make_host(ToolHost* h) {
    WakaHostOps ops{};
    ops.abi_version = WAKA_ABI_VERSION;
    ops.struct_size = sizeof(ops);
    ops.user = h;
    ops.alloc = th_alloc;
    ops.realloc = th_realloc;
    ops.free = th_free;
    ops.ticks = th_ticks;
    return ops;
}

bool read_bytes(const std::string& path, std::vector<unsigned char>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

bool write_bytes(const std::string& path, const unsigned char* data, size_t size) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    return out.good();
}

void wr32(std::vector<unsigned char>& b, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) b.push_back(static_cast<unsigned char>((v >> (8u * i)) & 0xFFu));
}
void wr64(std::vector<unsigned char>& b, uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) b.push_back(static_cast<unsigned char>((v >> (8u * i)) & 0xFFu));
}
void wrf64(std::vector<unsigned char>& b, double v) {
    uint64_t bits = 0; std::memcpy(&bits, &v, 8); wr64(b, bits);
}
void wrstr(std::vector<unsigned char>& b, const std::string& s, size_t fixed_len) {
    size_t n = s.size() < fixed_len ? s.size() : (fixed_len - 1);
    for (size_t i = 0; i < n; ++i) b.push_back(static_cast<unsigned char>(s[i]));
    for (size_t i = n; i < fixed_len; ++i) b.push_back(0u);
}

/* Minimal recursive-descent JSON value tree */
struct JVal {
    enum Kind { JNULL, JBOOL, JNUM, JSTR, JARR, JOBJ } kind = JNULL;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JVal> arr;
    std::map<std::string, JVal> obj;
    const JVal* get(const char* k) const {
        if (kind != JOBJ) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
};

struct JParser {
    const std::string& s;
    size_t pos = 0;
    void skip() { while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) pos++; }
    bool match(char c) { skip(); if (pos < s.size() && s[pos] == c) { pos++; return true; } return false; }
    bool parse_str(std::string& out) {
        skip(); if (pos >= s.size() || s[pos] != '"') return false; pos++; out.clear();
        while (pos < s.size() && s[pos] != '"') {
            if (s[pos] == '\\') { pos++; if (pos >= s.size()) return false; char e = s[pos++]; out.push_back(e == 'n' ? '\n' : e == 't' ? '\t' : e); }
            else out.push_back(s[pos++]);
        }
        if (pos >= s.size() || s[pos] != '"') return false; pos++; return true;
    }
    bool parse(JVal& out) {
        skip(); if (pos >= s.size()) return false;
        char c = s[pos];
        if (c == '"') { out.kind = JVal::JSTR; return parse_str(out.str); }
        if (c == '{') {
            out.kind = JVal::JOBJ; pos++;
            if (match('}')) return true;
            do { std::string k; JVal v; if (!parse_str(k) || !match(':') || !parse(v)) return false; out.obj[k] = std::move(v); } while (match(','));
            return match('}');
        }
        if (c == '[') {
            out.kind = JVal::JARR; pos++;
            if (match(']')) return true;
            do { JVal v; if (!parse(v)) return false; out.arr.push_back(std::move(v)); } while (match(','));
            return match(']');
        }
        if (s.compare(pos, 4, "true") == 0) { out.kind = JVal::JBOOL; out.b = true; pos += 4; return true; }
        if (s.compare(pos, 5, "false") == 0) { out.kind = JVal::JBOOL; out.b = false; pos += 5; return true; }
        if (s.compare(pos, 4, "null") == 0) { out.kind = JVal::JNULL; pos += 4; return true; }
        size_t st = pos; if (s[pos] == '-') pos++;
        while (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E' || s[pos] == '+' || s[pos] == '-')) pos++;
        if (pos == st) return false;
        out.kind = JVal::JNUM; out.num = std::strtod(s.substr(st, pos - st).c_str(), nullptr); return true;
    }
};

bool parse_guid(const std::string& g, WakaGuid& out) {
    size_t dash = g.find('-');
    if (dash == std::string::npos) return false;
    char *e1 = nullptr, *e2 = nullptr;
    out.hi = std::strtoull(g.substr(0, dash).c_str(), &e1, 16);
    out.lo = std::strtoull(g.substr(dash + 1).c_str(), &e2, 16);
    return e1 && *e1 == '\0' && e2 && *e2 == '\0';
}

int cmd_scene(const std::string& spec_path, const std::string& out_path, int strip_meta) {
    std::vector<unsigned char> raw;
    if (!read_bytes(spec_path, raw)) { std::fprintf(stderr, "Cannot read %s\n", spec_path.c_str()); return 1; }
    std::string text(raw.begin(), raw.end());
    JParser jp{text, 0}; JVal root;
    if (!jp.parse(root) || root.kind != JVal::JOBJ) { std::fprintf(stderr, "Invalid scene JSON\n"); return 1; }

    ToolHost th{}; WakaHostOps ops = make_host(&th);
    WakaComponentPool* pool = waka_pool_create(&ops, 8 * 1024 * 1024);
    if (!pool) return 1;

    if (const JVal* scripts = root.get("script_containers"); scripts && scripts->kind == JVal::JARR) {
        for (const auto& sp : scripts->arr) {
            std::vector<unsigned char> wak;
            if (!read_bytes(sp.str, wak) || waka_pool_register_container(pool, wak.data(), wak.size()) < 0) {
                std::fprintf(stderr, "Failed registering schema from %s\n", sp.str.c_str());
                waka_pool_destroy(pool); return 1;
            }
        }
    }

    // Build WRLD chunk payload + attach component instances + apply META-validated overrides
    uint32_t map_w = static_cast<uint32_t>(root.get("map_w")->num);
    uint32_t map_h = static_cast<uint32_t>(root.get("map_h")->num);
    const JVal* tiles = root.get("tiles");
    const JVal* ents = root.get("entities");
    if (!tiles || !ents || tiles->arr.size() != map_w * map_h) {
        std::fprintf(stderr, "Invalid map/entities in scene JSON\n");
        waka_pool_destroy(pool); return 1;
    }

    std::vector<unsigned char> wrld;
    wr32(wrld, map_w); wr32(wrld, map_h); wr32(wrld, static_cast<uint32_t>(ents->arr.size()));
    for (const auto& t : tiles->arr) wrld.push_back(static_cast<unsigned char>(t.num));

    for (const auto& ev : ents->arr) {
        uint64_t id = static_cast<uint64_t>(ev.get("id")->num);
        WakaGuid g{0, 0};
        if (!parse_guid(ev.get("guid")->str, g)) { std::fprintf(stderr, "Bad entity GUID\n"); waka_pool_destroy(pool); return 1; }
        double x = ev.get("x")->num, y = ev.get("y")->num;
        double hw = ev.get("half_w") ? ev.get("half_w")->num : 0.0;
        double hh = ev.get("half_h") ? ev.get("half_h")->num : 0.0;
        double tr = ev.get("trigger_radius") ? ev.get("trigger_radius")->num : 0.0;
        uint32_t frame = ev.get("sprite_frame") ? static_cast<uint32_t>(ev.get("sprite_frame")->num) : 0u;
        uint8_t cr = 200, cg = 200, cb = 200;
        if (const JVal* c = ev.get("color"); c && c->arr.size() == 3) {
            cr = static_cast<uint8_t>(c->arr[0].num);
            cg = static_cast<uint8_t>(c->arr[1].num);
            cb = static_cast<uint8_t>(c->arr[2].num);
        }
        uint8_t flags = 0;
        if (ev.get("has_spawn") && ev.get("has_spawn")->b) flags |= 1u;
        if (ev.get("has_fixed") && ev.get("has_fixed")->b) flags |= 2u;
        if (ev.get("has_despawn") && ev.get("has_despawn")->b) flags |= 4u;
        std::string tag = ev.get("tag") ? ev.get("tag")->str : "";
        std::string mod = ev.get("module") ? ev.get("module")->str : "";
        std::string sc_name = ev.get("schema") ? ev.get("schema")->str : "";

        // 208-byte fixed WRLD entity record
        wr64(wrld, id); wr64(wrld, g.lo); wr64(wrld, g.hi);
        wrf64(wrld, x); wrf64(wrld, y); wrf64(wrld, hw); wrf64(wrld, hh); wrf64(wrld, tr);
        wr32(wrld, frame);
        wrld.push_back(cr); wrld.push_back(cg); wrld.push_back(cb); wrld.push_back(flags);
        wrstr(wrld, tag, 32); wrstr(wrld, mod, 52); wrstr(wrld, sc_name, 52);

        if (!sc_name.empty()) {
            const WakaComponentSchema* sc = waka_pool_find_schema(pool, sc_name.c_str());
            if (!sc) { std::fprintf(stderr, "Unknown schema '%s'\n", sc_name.c_str()); waka_pool_destroy(pool); return 1; }
            if (waka_pool_attach(pool, sc->id, id, g) != 0) { std::fprintf(stderr, "Attach failed\n"); waka_pool_destroy(pool); return 1; }
            if (const JVal* fields = ev.get("fields"); fields && fields->kind == JVal::JOBJ) {
                for (const auto& kv : fields->obj) {
                    int fi = waka_pool_find_field(sc, kv.first.c_str());
                    if (fi < 0) { std::fprintf(stderr, "Unknown field %s.%s\n", sc_name.c_str(), kv.first.c_str()); waka_pool_destroy(pool); return 1; }
                    const WakaComponentFieldDesc* f = &sc->fields[fi];
                    int rc = 1;
                    if (kv.second.kind == JVal::JNULL) {
                        if (f->type == WAKA_FIELD_F64) rc = waka_pool_set_f64(pool, sc->id, id, (uint32_t)fi, 0, 0, 1);
                        else if (f->type == WAKA_FIELD_STR) rc = waka_pool_set_str(pool, sc->id, id, (uint32_t)fi, nullptr, 0, 1);
                        else if (f->type == WAKA_FIELD_GUID || f->type == WAKA_FIELD_ASSET_REF) rc = waka_pool_set_guid(pool, sc->id, id, (uint32_t)fi, {0,0}, 0, 1);
                    } else if (f->type == WAKA_FIELD_F64) {
                        rc = waka_pool_set_f64(pool, sc->id, id, (uint32_t)fi, kv.second.num, 1, 1);
                    } else if (f->type == WAKA_FIELD_BOOL) {
                        rc = waka_pool_set_bool(pool, sc->id, id, (uint32_t)fi, kv.second.b ? 1 : 0, 1, 1);
                    } else if (f->type == WAKA_FIELD_STR) {
                        rc = waka_pool_set_str(pool, sc->id, id, (uint32_t)fi, kv.second.str.c_str(), 1, 1);
                    } else if (f->type == WAKA_FIELD_GUID || f->type == WAKA_FIELD_ASSET_REF) {
                        WakaGuid fg{0, 0};
                        if (!parse_guid(kv.second.str, fg)) rc = 1;
                        else rc = waka_pool_set_guid(pool, sc->id, id, (uint32_t)fi, fg, 1, 1);
                    }
                    if (rc != 0) {
                        std::fprintf(stderr, "META validation rejected field %s.%s\n", sc_name.c_str(), kv.first.c_str());
                        waka_pool_destroy(pool); return 1;
                    }
                }
            }
        }
    }

    // Serialize SAGEBIN1 component pool, inject WRLD chunk before CHKS, and recompute CHKS SHA-256!
    unsigned char* base_bin = nullptr;
    size_t base_sz = 0;
    if (waka_pool_serialize(pool, strip_meta, &base_bin, &base_sz) != 0 || base_sz < 48) {
        std::fprintf(stderr, "waka_pool_serialize failed\n");
        waka_pool_destroy(pool); return 1;
    }
    // Strip trailing 40-byte CHKS chunk, append WRLD chunk, compute fresh CHKS SHA-256
    std::vector<unsigned char> final_bin(base_bin, base_bin + (base_sz - 40));
    final_bin.insert(final_bin.end(), {'W', 'R', 'L', 'D'});
    wr32(final_bin, static_cast<uint32_t>(wrld.size()));
    final_bin.insert(final_bin.end(), wrld.begin(), wrld.end());
    unsigned char digest[32];
    waka_sha256(final_bin.data(), final_bin.size(), digest);
    final_bin.insert(final_bin.end(), {'C', 'H', 'K', 'S'});
    wr32(final_bin, 32u);
    final_bin.insert(final_bin.end(), digest, digest + 32);

    waka_pool_free_buffer(pool, base_bin, base_sz);
    waka_pool_destroy(pool);
    if (th.allocations != 0) { std::fprintf(stderr, "Pool leak %zu\n", th.allocations); return 1; }
    if (!write_bytes(out_path, final_bin.data(), final_bin.size())) return 1;
    return 0;
}

int cmd_pack(const std::string& spec_path, const std::string& out_path) {
    std::vector<unsigned char> raw;
    if (!read_bytes(spec_path, raw)) return 1;
    std::string text(raw.begin(), raw.end());
    JParser jp{text, 0}; JVal root;
    if (!jp.parse(root) || root.kind != JVal::JOBJ) return 1;
    const JVal* entries = root.get("entries");
    if (!entries || entries->kind != JVal::JARR) return 1;

    std::vector<std::string> vpaths;
    std::vector<std::vector<unsigned char>> payloads;
    std::vector<WakaPackBuildItem> items;
    vpaths.reserve(entries->arr.size());
    payloads.reserve(entries->arr.size());
    for (const auto& e : entries->arr) {
        vpaths.push_back(e.get("vpath")->str);
        std::vector<unsigned char> data;
        if (!read_bytes(e.get("file")->str, data)) {
            std::fprintf(stderr, "Cannot read pack input %s\n", e.get("file")->str.c_str());
            return 1;
        }
        payloads.push_back(std::move(data));
        WakaGuid g{0, 0};
        if (!parse_guid(e.get("guid")->str, g)) return 1;
        uint32_t atype = static_cast<uint32_t>(e.get("asset_type")->num);
        items.push_back({ vpaths.back().c_str(), atype, g.lo, g.hi, payloads.back().data(), payloads.back().size() });
    }

    ToolHost th{}; WakaHostOps ops = make_host(&th);
    unsigned char* pack_bytes = nullptr; size_t pack_sz = 0;
    if (waka_pack_build_memory(&ops, items.data(), items.size(), 1, &pack_bytes, &pack_sz) != 0) return 1;
    bool ok = write_bytes(out_path, pack_bytes, pack_sz);
    ops.free(pack_bytes, ops.user);
    if (!ok || th.allocations != 0) return 1;
    return 0;
}

int cmd_roundtrip(int argc, char** argv) {
    std::vector<unsigned char> bin;
    if (!read_bytes(argv[2], bin)) return 1;
    ToolHost th{}; WakaHostOps ops = make_host(&th);
    WakaComponentPool* p1 = waka_pool_create(&ops, 8 * 1024 * 1024);
    WakaComponentPool* p2 = waka_pool_create(&ops, 8 * 1024 * 1024);
    for (int i = 3; i < argc; ++i) {
        std::vector<unsigned char> wak;
        if (!read_bytes(argv[i], wak) || waka_pool_register_container(p1, wak.data(), wak.size()) < 0 ||
            waka_pool_register_container(p2, wak.data(), wak.size()) < 0) return 1;
    }
    if (waka_pool_deserialize(p1, bin.data(), bin.size(), 1u) != 0) return 1;
    unsigned char *s1 = nullptr, *s2 = nullptr; size_t sz1 = 0, sz2 = 0;
    if (waka_pool_serialize(p1, 0, &s1, &sz1) != 0) return 1;
    if (waka_pool_deserialize(p2, s1, sz1, 50u) != 0) return 1;
    if (waka_pool_serialize(p2, 0, &s2, &sz2) != 0) return 1;
    bool eq = (sz1 == sz2 && std::memcmp(s1, s2, sz1) == 0);
    waka_pool_free_buffer(p1, s1, sz1);
    waka_pool_free_buffer(p2, s2, sz2);
    waka_pool_destroy(p1);
    waka_pool_destroy(p2);
    if (!eq || th.allocations != 0) { std::fprintf(stderr, "SAGEBIN1 roundtrip mismatch or leak\n"); return 1; }
    std::printf("SAGEBIN1 save->load->save roundtrip PASS (%zu bytes, 0 leaks)\n", sz1);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 5 && std::strcmp(argv[1], "scene") == 0 && std::strcmp(argv[3], "--out") == 0) {
        int strip = (argc >= 6 && std::strcmp(argv[5], "--strip-meta") == 0) ? 1 : 0;
        return cmd_scene(argv[2], argv[4], strip);
    }
    if (argc >= 5 && std::strcmp(argv[1], "pack") == 0 && std::strcmp(argv[3], "--out") == 0) {
        return cmd_pack(argv[2], argv[4]);
    }
    if (argc >= 4 && std::strcmp(argv[1], "roundtrip") == 0) {
        return cmd_roundtrip(argc, argv);
    }
    std::fprintf(stderr, "usage: waka_pack_tool scene <spec.json> --out <out.sagebin> [--strip-meta]\n"
                         "       waka_pack_tool pack <spec.json> --out <out.sagepack>\n"
                         "       waka_pack_tool roundtrip <scene.sagebin> <script.wak...>\n");
    return 2;
}
