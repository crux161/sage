/* SPDX-License-Identifier: Apache-2.0 */
/*
 * W8.1 waka-lsp: desktop host-only Language Server Protocol server built on
 * waka_host (A0/A1 C99 services). Shares the exact same analyzer/checker/digest
 * loader as `fude`. Supports diagnostics, hover, completion, go-to-definition
 * into .digest.waka files, find-references across roots, and effect quick fixes.
 */
#include "waka/waka_query.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

/* ---------- Minimal JSON parser & serializer ---------- */

struct Json {
    enum Kind { NUL, BOOL, NUM, STR, ARR, OBJ } kind = NUL;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;

    const Json* get(const std::string& k) const {
        if (kind != OBJ) return nullptr;
        for (const auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    std::string str_val(const std::string& def = "") const { return kind == STR ? str : def; }
    int int_val(int def = 0) const { return kind == NUM ? static_cast<int>(num) : def; }
};

struct JsonParser {
    const std::string& s;
    size_t pos = 0;

    void skip() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) pos++;
    }
    bool match(char c) { skip(); if (pos < s.size() && s[pos] == c) { pos++; return true; } return false; }
    bool parse_str(std::string& out) {
        skip();
        if (pos >= s.size() || s[pos] != '"') return false;
        pos++;
        out.clear();
        while (pos < s.size() && s[pos] != '"') {
            char c = s[pos++];
            if (c == '\\' && pos < s.size()) {
                char e = s[pos++];
                if (e == 'n') out += '\n';
                else if (e == 'r') out += '\r';
                else if (e == 't') out += '\t';
                else if (e == '"' || e == '\\' || e == '/') out += e;
                else if (e == 'u' && pos + 4 <= s.size()) {
                    unsigned code = static_cast<unsigned>(std::strtoul(s.substr(pos, 4).c_str(), nullptr, 16));
                    pos += 4;
                    if (code < 0x80u) out += static_cast<char>(code);
                }
            } else {
                out += c;
            }
        }
        if (pos >= s.size() || s[pos] != '"') return false;
        pos++;
        return true;
    }
    bool parse(Json& out) {
        skip();
        if (pos >= s.size()) return false;
        char c = s[pos];
        if (c == '"') { out.kind = Json::STR; return parse_str(out.str); }
        if (c == '{') {
            out.kind = Json::OBJ; pos++;
            if (match('}')) return true;
            do {
                std::string k; Json v;
                if (!parse_str(k) || !match(':') || !parse(v)) return false;
                out.obj.emplace_back(std::move(k), std::move(v));
            } while (match(','));
            return match('}');
        }
        if (c == '[') {
            out.kind = Json::ARR; pos++;
            if (match(']')) return true;
            do {
                Json v;
                if (!parse(v)) return false;
                out.arr.push_back(std::move(v));
            } while (match(','));
            return match(']');
        }
        if (s.compare(pos, 4, "true") == 0) { out.kind = Json::BOOL; out.b = true; pos += 4; return true; }
        if (s.compare(pos, 5, "false") == 0) { out.kind = Json::BOOL; out.b = false; pos += 5; return true; }
        if (s.compare(pos, 4, "null") == 0) { out.kind = Json::NUL; pos += 4; return true; }
        size_t start = pos;
        if (s[pos] == '-') pos++;
        while (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) ||
               s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E' || s[pos] == '+' || s[pos] == '-')) pos++;
        if (pos == start) return false;
        out.kind = Json::NUM;
        out.num = std::strtod(s.substr(start, pos - start).c_str(), nullptr);
        return true;
    }
};

std::string jquote(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20u) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
        else out += static_cast<char>(c);
    }
    out += '"';
    return out;
}

std::string jid(const Json* id) {
    if (!id) return "null";
    if (id->kind == Json::NUM) return std::to_string(static_cast<long long>(id->num));
    if (id->kind == Json::STR) return jquote(id->str);
    return "null";
}

/* ---------- URI & file helpers ---------- */

std::string uri_to_path(const std::string& uri) {
    const std::string prefix = "file://";
    std::string p = uri.rfind(prefix, 0) == 0 ? uri.substr(prefix.size()) : uri;
    std::string decoded;
    for (size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '%' && i + 2 < p.size()) {
            unsigned v = static_cast<unsigned>(std::strtoul(p.substr(i + 1, 2).c_str(), nullptr, 16));
            decoded += static_cast<char>(v);
            i += 2;
        } else {
            decoded += p[i];
        }
    }
    return decoded;
}

std::string path_to_uri(const fs::path& p) {
    return "file://" + fs::weakly_canonical(fs::absolute(p)).generic_string();
}

bool read_disk_file(const fs::path& p, std::string& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::string cur;
    for (char c : text) {
        if (c == '\n') { lines.push_back(cur); cur.clear(); }
        else if (c != '\r') cur += c;
    }
    lines.push_back(cur);
    return lines;
}

bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

/* Extract dotted symbol under (line, col), e.g. "sage.wait" or "Assets.sfx.door_creak". */
std::string symbol_at(const std::string& text, int line, int col) {
    auto lines = split_lines(text);
    if (line < 0 || static_cast<size_t>(line) >= lines.size()) return "";
    const std::string& ln = lines[static_cast<size_t>(line)];
    if (ln.empty()) return "";
    int c = std::max(0, std::min(col, static_cast<int>(ln.size()) - 1));
    if (!is_ident_char(ln[static_cast<size_t>(c)]) && c > 0 && is_ident_char(ln[static_cast<size_t>(c - 1)])) c--;
    if (!is_ident_char(ln[static_cast<size_t>(c)])) return "";
    int l = c, r = c;
    while (l > 0 && (is_ident_char(ln[static_cast<size_t>(l - 1)]) || ln[static_cast<size_t>(l - 1)] == '.')) l--;
    while (r + 1 < static_cast<int>(ln.size()) && is_ident_char(ln[static_cast<size_t>(r + 1)])) r++;
    while (l <= r && ln[static_cast<size_t>(l)] == '.') l++;
    return ln.substr(static_cast<size_t>(l), static_cast<size_t>(r - l + 1));
}

std::string prefix_before_cursor(const std::string& text, int line, int col) {
    auto lines = split_lines(text);
    if (line < 0 || static_cast<size_t>(line) >= lines.size()) return "";
    const std::string& ln = lines[static_cast<size_t>(line)];
    int c = std::max(0, std::min(col, static_cast<int>(ln.size())));
    int l = c;
    while (l > 0 && (is_ident_char(ln[static_cast<size_t>(l - 1)]) || ln[static_cast<size_t>(l - 1)] == '.')) l--;
    return ln.substr(static_cast<size_t>(l), static_cast<size_t>(c - l));
}

/* ---------- Digest symbol index (hover, completion, go-to-definition) ---------- */

struct SymbolEntry {
    std::string full_name;   /* e.g. "sage.ecs.get_transform" or "Assets.sfx.door_creak" */
    std::string detail;      /* signature or type */
    std::string doc;
    std::string file_uri;
    int line = 0;            /* 0-based */
    int col = 0;
};

struct LspServer {
    std::vector<fs::path> roots;
    std::string sage_digest_path;
    std::string assets_digest_path;
    std::string game_digest_path;
    std::string symbols_json_path;

    std::map<std::string, std::string> open_docs;        /* canonical path -> text */
    std::map<std::string, std::vector<Json>> last_diags; /* canonical path -> waka diagnostics */
    std::vector<SymbolEntry> digest_symbols;
    bool shutdown_requested = false;

    void index_sage_digest() {
        if (sage_digest_path.empty()) return;
        std::string text;
        if (!read_disk_file(sage_digest_path, text)) return;
        std::string uri = path_to_uri(sage_digest_path);
        auto lines = split_lines(text);
        /* Track declare function _sage_xxx(...) and return { ... } entries. */
        std::map<std::string, std::pair<std::string, int>> fn_sigs;
        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string& ln = lines[i];
            size_t df = ln.find("declare function ");
            if (df != std::string::npos) {
                size_t ns = df + 17;
                size_t ne = ns;
                while (ne < ln.size() && is_ident_char(ln[ne])) ne++;
                std::string fname = ln.substr(ns, ne - ns);
                fn_sigs[fname] = { ln.substr(df), static_cast<int>(i) };
            }
            size_t et = ln.find("export type ");
            if (et != std::string::npos) {
                size_t ns = et + 12;
                size_t ne = ns;
                while (ne < ln.size() && is_ident_char(ln[ne])) ne++;
                std::string tname = ln.substr(ns, ne - ns);
                digest_symbols.push_back({ "sage." + tname, ln.substr(et), "Waka SAGE binding type", uri, static_cast<int>(i), static_cast<int>(ns) });
            }
        }
        /* Walk the return { ... } table to map qualified sage.<mod>.<fn> paths. */
        std::vector<std::string> stack = { "sage" };
        bool in_return = false;
        for (size_t i = 0; i < lines.size(); ++i) {
            std::string ln = lines[i];
            size_t t = ln.find_first_not_of(" \t");
            if (t == std::string::npos) continue;
            std::string trim = ln.substr(t);
            if (trim.rfind("return {", 0) == 0) { in_return = true; continue; }
            if (!in_return) continue;
            if (trim[0] == '}') {
                if (stack.size() > 1) stack.pop_back();
                else in_return = false;
                continue;
            }
            size_t eq = trim.find(" = ");
            if (eq == std::string::npos) continue;
            std::string key = trim.substr(0, eq);
            std::string val = trim.substr(eq + 3);
            if (!val.empty() && val.back() == ',') val.pop_back();
            if (val == "{") {
                stack.push_back(key);
            } else {
                std::string qual;
                for (const auto& seg : stack) qual += seg + ".";
                qual += key;
                std::string sig = val;
                int def_line = static_cast<int>(i);
                auto it = fn_sigs.find(val);
                if (it != fn_sigs.end()) { sig = it->second.first; def_line = it->second.second; }
                digest_symbols.push_back({ qual, sig, "SAGE first-party binding (`" + qual + "`)", uri, def_line, 0 });
            }
        }
    }

    void index_assets_digest() {
        if (assets_digest_path.empty()) return;
        std::string text;
        if (!read_disk_file(assets_digest_path, text)) return;
        std::string uri = path_to_uri(assets_digest_path);
        auto lines = split_lines(text);
        std::map<std::string, std::pair<std::string, int>> locals;
        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string& ln = lines[i];
            if (ln.rfind("local _a", 0) == 0) {
                size_t colon = ln.find(':');
                size_t eq = ln.find('=');
                if (colon != std::string::npos && eq != std::string::npos) {
                    std::string var = ln.substr(6, colon - 6);
                    std::string type_and_val = ln.substr(colon + 2);
                    locals[var] = { type_and_val, static_cast<int>(i) };
                }
            }
        }
        std::vector<std::string> stack = { "Assets" };
        bool in_return = false;
        for (size_t i = 0; i < lines.size(); ++i) {
            std::string ln = lines[i];
            size_t t = ln.find_first_not_of(" \t");
            if (t == std::string::npos) continue;
            std::string trim = ln.substr(t);
            if (trim.rfind("return {", 0) == 0) { in_return = true; continue; }
            if (!in_return) continue;
            if (trim[0] == '}') {
                if (stack.size() > 1) stack.pop_back();
                else in_return = false;
                continue;
            }
            size_t eq = trim.find(" = ");
            if (eq == std::string::npos) continue;
            std::string key = trim.substr(0, eq);
            std::string val = trim.substr(eq + 3);
            if (!val.empty() && val.back() == ',') val.pop_back();
            if (val == "{") {
                stack.push_back(key);
            } else {
                std::string qual;
                for (const auto& seg : stack) qual += seg + ".";
                qual += key;
                std::string det = val;
                int def_line = static_cast<int>(i);
                auto it = locals.find(val);
                if (it != locals.end()) { det = it->second.first; def_line = it->second.second; }
                digest_symbols.push_back({ qual, det, "Typed asset handle (`" + qual + "`)", uri, def_line, 0 });
            }
        }
    }

    void index_symbols_json() {
        if (symbols_json_path.empty()) return;
        std::string text;
        if (!read_disk_file(symbols_json_path, text)) return;
        Json root;
        JsonParser p{text, 0};
        if (!p.parse(root)) return;
        const Json* fns = root.get("functions");
        if (!fns || fns->kind != Json::ARR) return;
        for (const auto& fn : fns->arr) {
            const Json* nm = fn.get("name");
            const Json* dc = fn.get("doc");
            const Json* ef = fn.get("effect");
            if (!nm) continue;
            for (auto& sym : digest_symbols) {
                if (sym.full_name == nm->str_val()) {
                    std::string doc;
                    if (dc) doc = dc->str_val();
                    if (ef) doc += " (effect: `" + ef->str_val() + "`)";
                    if (!doc.empty()) sym.doc = doc;
                }
            }
        }
    }

    struct QueryProvider {
        LspServer* srv;
        std::vector<fs::path> search_roots;
        std::string scratch;

        static int read(void* ud, const char* vpath, const char** bytes, size_t* length) {
            auto* qp = static_cast<QueryProvider*>(ud);
            if (!qp || !vpath) return 1;
            if (std::strcmp(vpath, "__waka_lsp_sage.digest.waka") == 0 && !qp->srv->sage_digest_path.empty()) {
                if (read_disk_file(qp->srv->sage_digest_path, qp->scratch)) {
                    *bytes = qp->scratch.data(); *length = qp->scratch.size();
                    return 0;
                }
                return 1;
            }
            if (std::strcmp(vpath, "__waka_lsp_assets.digest.waka") == 0 && !qp->srv->assets_digest_path.empty()) {
                if (read_disk_file(qp->srv->assets_digest_path, qp->scratch)) {
                    *bytes = qp->scratch.data(); *length = qp->scratch.size();
                    return 0;
                }
                return 1;
            }
            if (std::strcmp(vpath, "__waka_lsp_game.digest.waka") == 0 && !qp->srv->game_digest_path.empty()) {
                if (read_disk_file(qp->srv->game_digest_path, qp->scratch)) {
                    *bytes = qp->scratch.data(); *length = qp->scratch.size();
                    return 0;
                }
                return 1;
            }
            fs::path req(vpath);
            if (req.is_absolute()) {
                std::string canon = fs::weakly_canonical(req).generic_string();
                auto it = qp->srv->open_docs.find(canon);
                if (it != qp->srv->open_docs.end()) {
                    qp->scratch = it->second;
                    *bytes = qp->scratch.data(); *length = qp->scratch.size();
                    return 0;
                }
                if (read_disk_file(req, qp->scratch)) {
                    *bytes = qp->scratch.data(); *length = qp->scratch.size();
                    return 0;
                }
                return 1;
            }
            for (const auto& r : qp->search_roots) {
                fs::path full = fs::weakly_canonical(r / req);
                std::string canon = full.generic_string();
                auto it = qp->srv->open_docs.find(canon);
                if (it != qp->srv->open_docs.end()) {
                    qp->scratch = it->second;
                    *bytes = qp->scratch.data(); *length = qp->scratch.size();
                    return 0;
                }
                if (read_disk_file(full, qp->scratch)) {
                    *bytes = qp->scratch.data(); *length = qp->scratch.size();
                    return 0;
                }
            }
            return 1;
        }
    };

    std::string run_check_and_publish(const std::string& uri, const std::string& canon_path) {
        QueryProvider qp;
        qp.srv = this;
        qp.search_roots = roots;
        fs::path fp(canon_path);
        fs::path parent = fs::weakly_canonical(fp.parent_path());
        if (std::find(qp.search_roots.begin(), qp.search_roots.end(), parent) == qp.search_roots.end()) {
            qp.search_roots.push_back(parent);
        }
        std::string entry_vpath = fp.filename().generic_string();
        for (const auto& r : qp.search_roots) {
            auto rel = fp.lexically_relative(r);
            if (!rel.empty() && !rel.is_absolute()) {
                bool esc = false;
                for (const auto& part : rel) if (part == "..") { esc = true; break; }
                if (!esc) { entry_vpath = rel.generic_string(); break; }
            }
        }

        WakaFileProvider wfp{1, sizeof(wfp), &qp, QueryProvider::read, nullptr};
        WakaQueryConfig cfg{1, sizeof(cfg),
            sage_digest_path.empty() ? nullptr : "__waka_lsp_sage.digest.waka",
            assets_digest_path.empty() ? nullptr : "__waka_lsp_assets.digest.waka",
            game_digest_path.empty() ? nullptr : "__waka_lsp_game.digest.waka"};
        WakaDiagnostic diag{};
        std::vector<Json> stored;
        std::ostringstream darr;
        darr << "[";
        bool first = true;

        WakaQuery* q = waka_query_create(&wfp, &cfg, &diag);
        if (q) {
            WakaQueryResult res{};
            (void)waka_query_check(q, entry_vpath.c_str(), 0, &res, &diag);
            if (res.diagnostics_json) {
                Json parsed;
                std::string dstr(res.diagnostics_json, res.diagnostics_size);
                JsonParser jp{dstr, 0};
                if (jp.parse(parsed)) {
                    if (const Json* arr = parsed.get("diagnostics"); arr && arr->kind == Json::ARR) {
                        for (const auto& d : arr->arr) {
                            stored.push_back(d);
                            const Json* sp = d.get("span");
                            const Json* st = sp ? sp->get("start") : nullptr;
                            const Json* en = sp ? sp->get("end") : nullptr;
                            int sl = st && st->get("line") ? st->get("line")->int_val() : 0;
                            int sc = st && st->get("column") ? st->get("column")->int_val() : 0;
                            int el = en && en->get("line") ? en->get("line")->int_val() : sl;
                            int ec = en && en->get("column") ? en->get("column")->int_val() : sc + 1;
                            if (!first) darr << ",";
                            first = false;
                            darr << "{\"range\":{\"start\":{\"line\":" << sl << ",\"character\":" << sc
                                 << "},\"end\":{\"line\":" << el << ",\"character\":" << ec
                                 << "}},\"severity\":1,\"code\":" << jquote(d.get("code") ? d.get("code")->str_val() : "")
                                 << ",\"source\":\"waka\",\"message\":" << jquote(d.get("message") ? d.get("message")->str_val() : "")
                                 << "}";
                        }
                    }
                }
            }
            waka_query_destroy(q);
        }
        darr << "]";
        last_diags[canon_path] = std::move(stored);
        return "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":" +
               jquote(uri) + ",\"diagnostics\":" + darr.str() + "}}";
    }

    /* Extract local component fields and functions from a document for hover/completion/def. */
    std::vector<SymbolEntry> local_symbols(const std::string& uri, const std::string& text) const {
        std::vector<SymbolEntry> out;
        auto lines = split_lines(text);
        std::string cur_comp;
        std::map<std::string, std::string> comp_base;
        std::map<std::string, std::vector<SymbolEntry>> comp_fields;
        for (size_t i = 0; i < lines.size(); ++i) {
            std::string ln = lines[i];
            size_t t = ln.find_first_not_of(" \t");
            if (t == std::string::npos) continue;
            std::string trim = ln.substr(t);
            if (trim.rfind("component ", 0) == 0) {
                size_t ns = 10, ne = ns;
                while (ne < trim.size() && is_ident_char(trim[ne])) ne++;
                cur_comp = trim.substr(ns, ne - ns);
                std::string detail = "component " + cur_comp;
                std::string doc = "Waka component declaration";
                size_t rest = trim.find_first_not_of(" \t", ne);
                if (rest != std::string::npos && trim.compare(rest, 8, "extends ") == 0) {
                    size_t bs = trim.find_first_not_of(" \t", rest + 8);
                    if (bs != std::string::npos) {
                        size_t be = bs;
                        while (be < trim.size() && (is_ident_char(trim[be]) || trim[be] == '.')) be++;
                        std::string base = trim.substr(bs, be - bs);
                        if (!base.empty()) {
                            comp_base[cur_comp] = base;
                            detail += " extends " + base;
                            doc = "Waka component extending `" + base + "`";
                        }
                    }
                }
                out.push_back({ cur_comp, detail, doc, uri, static_cast<int>(i), static_cast<int>(t + ns) });
            } else if (!cur_comp.empty() && trim == "end") {
                cur_comp.clear();
            } else if (!cur_comp.empty() && trim[0] != '@' && trim.rfind("--", 0) != 0) {
                std::string f = trim;
                bool is_var = false;
                if (f.rfind("var ", 0) == 0) { is_var = true; f = f.substr(4); }
                size_t col = f.find(':');
                if (col != std::string::npos) {
                    std::string fname = f.substr(0, col);
                    while (!fname.empty() && fname.back() == ' ') fname.pop_back();
                    std::string detail = (is_var ? "var " : "") + f;
                    SymbolEntry fe{ cur_comp + "." + fname, detail, "Component field of `" + cur_comp + "`", uri, static_cast<int>(i), static_cast<int>(t) };
                    comp_fields[cur_comp].push_back(fe);
                    out.push_back(fe);
                    out.push_back({ "self." + fname, detail, "Component field of `" + cur_comp + "`", uri, static_cast<int>(i), static_cast<int>(t) });
                }
            } else if (trim.rfind("function ", 0) == 0) {
                size_t ns = 9, ne = ns;
                while (ne < trim.size() && (is_ident_char(trim[ne]) || trim[ne] == '.' || trim[ne] == ':')) ne++;
                std::string fn = trim.substr(ns, ne - ns);
                out.push_back({ fn, trim, "Waka function", uri, static_cast<int>(i), static_cast<int>(t + ns) });
            }
        }
        /* Surface inherited fields for derived components in hover/completion. */
        for (const auto& kv : comp_base) {
            const std::string& derived = kv.first;
            std::set<std::string> seen_fields;
            for (const auto& fe : comp_fields[derived]) {
                size_t dot = fe.full_name.find('.');
                if (dot != std::string::npos) seen_fields.insert(fe.full_name.substr(dot + 1));
            }
            std::string anc = kv.second;
            std::set<std::string> visited;
            while (!anc.empty() && visited.insert(anc).second) {
                auto fit = comp_fields.find(anc);
                if (fit != comp_fields.end()) {
                    for (const auto& bf : fit->second) {
                        size_t dot = bf.full_name.find('.');
                        if (dot == std::string::npos) continue;
                        std::string fname = bf.full_name.substr(dot + 1);
                        if (seen_fields.insert(fname).second) {
                            out.push_back({ derived + "." + fname, bf.detail, "Inherited field from `" + anc + "`", bf.file_uri, bf.line, bf.col });
                        }
                    }
                }
                auto bit = comp_base.find(anc);
                anc = (bit != comp_base.end()) ? bit->second : "";
            }
        }
        return out;
    }

    std::string handle_hover(const Json* id, const Json* params) {
        const Json* td = params ? params->get("textDocument") : nullptr;
        const Json* pos = params ? params->get("position") : nullptr;
        if (!td || !pos) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}";
        std::string uri = td->get("uri") ? td->get("uri")->str_val() : "";
        std::string canon = fs::weakly_canonical(fs::path(uri_to_path(uri))).generic_string();
        int line = pos->get("line") ? pos->get("line")->int_val() : 0;
        int col = pos->get("character") ? pos->get("character")->int_val() : 0;
        auto it = open_docs.find(canon);
        if (it == open_docs.end()) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}";
        std::string sym = symbol_at(it->second, line, col);
        if (sym.empty()) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}";

        auto locals = local_symbols(uri, it->second);
        for (const auto& s : locals) {
            if (s.full_name == sym) {
                std::string md = "```waka\n" + s.detail + "\n```\n" + s.doc;
                return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":{\"contents\":{\"kind\":\"markdown\",\"value\":" + jquote(md) + "}}}";
            }
        }
        for (const auto& s : digest_symbols) {
            if (s.full_name == sym) {
                std::string md = "```waka\n" + s.detail + "\n```\n" + s.doc;
                return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":{\"contents\":{\"kind\":\"markdown\",\"value\":" + jquote(md) + "}}}";
            }
        }
        return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}";
    }

    std::string handle_completion(const Json* id, const Json* params) {
        const Json* td = params ? params->get("textDocument") : nullptr;
        const Json* pos = params ? params->get("position") : nullptr;
        if (!td || !pos) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":[]}";
        std::string uri = td->get("uri") ? td->get("uri")->str_val() : "";
        std::string canon = fs::weakly_canonical(fs::path(uri_to_path(uri))).generic_string();
        int line = pos->get("line") ? pos->get("line")->int_val() : 0;
        int col = pos->get("character") ? pos->get("character")->int_val() : 0;
        std::string pref;
        auto it = open_docs.find(canon);
        if (it != open_docs.end()) pref = prefix_before_cursor(it->second, line, col);

        std::set<std::string> emitted;
        std::ostringstream items;
        items << "[";
        bool first = true;
        auto add_candidate = [&](const SymbolEntry& s) {
            if (!pref.empty() && s.full_name.rfind(pref, 0) != 0) return;
            std::string rest = s.full_name.substr(pref.size());
            size_t dot = rest.find('.');
            std::string label = dot == std::string::npos ? rest : rest.substr(0, dot);
            if (label.empty() || !emitted.insert(label).second) return;
            if (!first) items << ",";
            first = false;
            items << "{\"label\":" << jquote(label)
                  << ",\"kind\":" << (dot == std::string::npos ? 3 : 9)
                  << ",\"detail\":" << jquote(s.detail) << "}";
        };
        if (it != open_docs.end()) {
            for (const auto& s : local_symbols(uri, it->second)) add_candidate(s);
        }
        for (const auto& s : digest_symbols) add_candidate(s);
        items << "]";
        return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":" + items.str() + "}";
    }

    std::string handle_definition(const Json* id, const Json* params) {
        const Json* td = params ? params->get("textDocument") : nullptr;
        const Json* pos = params ? params->get("position") : nullptr;
        if (!td || !pos) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}";
        std::string uri = td->get("uri") ? td->get("uri")->str_val() : "";
        std::string canon = fs::weakly_canonical(fs::path(uri_to_path(uri))).generic_string();
        int line = pos->get("line") ? pos->get("line")->int_val() : 0;
        int col = pos->get("character") ? pos->get("character")->int_val() : 0;
        auto it = open_docs.find(canon);
        if (it == open_docs.end()) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}";
        std::string sym = symbol_at(it->second, line, col);
        if (sym.empty()) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}";

        auto emit_loc = [&](const SymbolEntry& s) {
            std::ostringstream os;
            os << "{\"jsonrpc\":\"2.0\",\"id\":" << jid(id)
               << ",\"result\":{\"uri\":" << jquote(s.file_uri)
               << ",\"range\":{\"start\":{\"line\":" << s.line << ",\"character\":" << s.col
               << "},\"end\":{\"line\":" << s.line << ",\"character\":" << (s.col + 1) << "}}}}";
            return os.str();
        };
        for (const auto& s : local_symbols(uri, it->second)) if (s.full_name == sym) return emit_loc(s);
        for (const auto& s : digest_symbols) if (s.full_name == sym) return emit_loc(s);
        return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}";
    }

    std::string handle_references(const Json* id, const Json* params) {
        const Json* td = params ? params->get("textDocument") : nullptr;
        const Json* pos = params ? params->get("position") : nullptr;
        if (!td || !pos) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":[]}";
        std::string uri = td->get("uri") ? td->get("uri")->str_val() : "";
        std::string canon = fs::weakly_canonical(fs::path(uri_to_path(uri))).generic_string();
        int line = pos->get("line") ? pos->get("line")->int_val() : 0;
        int col = pos->get("character") ? pos->get("character")->int_val() : 0;
        auto it = open_docs.find(canon);
        if (it == open_docs.end()) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":[]}";
        std::string sym = symbol_at(it->second, line, col);
        if (sym.empty()) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":[]}";

        std::map<std::string, std::string> corpus = open_docs;
        for (const auto& r : roots) {
            std::error_code ec;
            if (!fs::exists(r, ec)) continue;
            for (const auto& ent : fs::recursive_directory_iterator(r, ec)) {
                if (!ent.is_regular_file() || ent.path().extension() != ".waka") continue;
                std::string cp = fs::weakly_canonical(ent.path()).generic_string();
                if (corpus.count(cp)) continue;
                std::string txt;
                if (read_disk_file(ent.path(), txt)) corpus[cp] = std::move(txt);
            }
        }

        std::ostringstream locs;
        locs << "[";
        bool first = true;
        for (const auto& [path, txt] : corpus) {
            auto lines = split_lines(txt);
            std::string furi = path_to_uri(path);
            for (size_t li = 0; li < lines.size(); ++li) {
                size_t search = 0;
                while ((search = lines[li].find(sym, search)) != std::string::npos) {
                    bool left_ok = (search == 0 || !is_ident_char(lines[li][search - 1]));
                    size_t end = search + sym.size();
                    bool right_ok = (end >= lines[li].size() || !is_ident_char(lines[li][end]));
                    if (left_ok && right_ok) {
                        if (!first) locs << ",";
                        first = false;
                        locs << "{\"uri\":" << jquote(furi)
                             << ",\"range\":{\"start\":{\"line\":" << li << ",\"character\":" << search
                             << "},\"end\":{\"line\":" << li << ",\"character\":" << end << "}}}";
                    }
                    search = end;
                }
            }
        }
        locs << "]";
        return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":" + locs.str() + "}";
    }

    std::string handle_code_action(const Json* id, const Json* params) {
        const Json* td = params ? params->get("textDocument") : nullptr;
        const Json* rng = params ? params->get("range") : nullptr;
        if (!td || !rng) return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":[]}";
        std::string uri = td->get("uri") ? td->get("uri")->str_val() : "";
        std::string canon = fs::weakly_canonical(fs::path(uri_to_path(uri))).generic_string();
        int req_line = rng->get("start") && rng->get("start")->get("line") ? rng->get("start")->get("line")->int_val() : 0;
        auto dit = last_diags.find(canon);
        auto oit = open_docs.find(canon);
        if (dit == last_diags.end() || oit == open_docs.end()) {
            return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":[]}";
        }
        auto lines = split_lines(oit->second);
        std::ostringstream acts;
        acts << "[";
        bool first = true;
        for (const auto& d : dit->second) {
            std::string code = d.get("code") ? d.get("code")->str_val() : "";
            const Json* sp = d.get("span");
            int dl = sp && sp->get("start") && sp->get("start")->get("line") ? sp->get("start")->get("line")->int_val() : 0;
            if (std::abs(dl - req_line) > 3) continue;

            auto find_enclosing_fn = [&](int from_line) {
                for (int i = std::min(from_line, static_cast<int>(lines.size()) - 1); i >= 0; --i) {
                    if (lines[static_cast<size_t>(i)].find("function ") != std::string::npos) return i;
                }
                return from_line;
            };
            std::string title, new_text;
            int edit_line = dl;
            if (code == "W4001" || code == "W4002") {
                title = "Add @suspends annotation to enclosing function";
                new_text = "@suspends\n";
                edit_line = find_enclosing_fn(dl);
            } else if (code == "W4003" || code == "W4004") {
                title = "Add @transacts annotation to enclosing function";
                new_text = "@transacts\n";
                edit_line = find_enclosing_fn(dl);
            } else if (code == "W4005") {
                title = "Mark component field with 'var' for transactional writes";
                new_text = "var ";
                edit_line = dl;
            } else {
                continue;
            }
            if (!first) acts << ",";
            first = false;
            acts << "{\"title\":" << jquote(title)
                 << ",\"kind\":\"quickfix\",\"edit\":{\"changes\":{" << jquote(uri)
                 << ":[{\"range\":{\"start\":{\"line\":" << edit_line << ",\"character\":0},\"end\":{\"line\":" << edit_line
                 << ",\"character\":0}},\"newText\":" << jquote(new_text) << "}]}}}";
        }
        acts << "]";
        return "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":" + acts.str() + "}";
    }
};

bool read_lsp_message(std::string& out_body) {
    size_t content_length = 0;
    std::string header;
    while (std::getline(std::cin, header)) {
        if (!header.empty() && header.back() == '\r') header.pop_back();
        if (header.empty()) break;
        const std::string key = "Content-Length:";
        if (header.rfind(key, 0) == 0) {
            content_length = static_cast<size_t>(std::strtoull(header.c_str() + key.size(), nullptr, 10));
        }
    }
    if (!std::cin || content_length == 0) return false;
    out_body.resize(content_length);
    std::cin.read(&out_body[0], static_cast<std::streamsize>(content_length));
    return std::cin.gcount() == static_cast<std::streamsize>(content_length);
}

void write_lsp_message(const std::string& body) {
    std::cout << "Content-Length: " << body.size() << "\r\n\r\n" << body << std::flush;
}

} // namespace

int main(int argc, char** argv) {
    LspServer srv;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--root" || arg == "--sage-digest" || arg == "--assets-digest" ||
             arg == "--game-digest" || arg == "--symbols") && i + 1 < argc) {
            std::string val = argv[++i];
            if (arg == "--root") srv.roots.push_back(fs::weakly_canonical(fs::absolute(val)));
            else if (arg == "--sage-digest") srv.sage_digest_path = fs::weakly_canonical(fs::absolute(val)).generic_string();
            else if (arg == "--assets-digest") srv.assets_digest_path = fs::weakly_canonical(fs::absolute(val)).generic_string();
            else if (arg == "--game-digest") srv.game_digest_path = fs::weakly_canonical(fs::absolute(val)).generic_string();
            else if (arg == "--symbols") srv.symbols_json_path = fs::weakly_canonical(fs::absolute(val)).generic_string();
        }
    }
    srv.index_sage_digest();
    srv.index_assets_digest();
    srv.index_symbols_json();

    std::string body;
    while (read_lsp_message(body)) {
        Json msg;
        JsonParser jp{body, 0};
        if (!jp.parse(msg) || msg.kind != Json::OBJ) continue;
        std::string method = msg.get("method") ? msg.get("method")->str_val() : "";
        const Json* id = msg.get("id");
        const Json* params = msg.get("params");

        if (method == "initialize") {
            if (params) {
                if (const Json* ru = params->get("rootUri"); ru && ru->kind == Json::STR && !ru->str.empty()) {
                    fs::path rp = fs::weakly_canonical(fs::path(uri_to_path(ru->str)));
                    if (std::find(srv.roots.begin(), srv.roots.end(), rp) == srv.roots.end())
                        srv.roots.push_back(rp);
                }
            }
            write_lsp_message(
                "{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) +
                ",\"result\":{\"capabilities\":{"
                "\"textDocumentSync\":1,"
                "\"hoverProvider\":true,"
                "\"completionProvider\":{\"triggerCharacters\":[\".\",\":\"]},"
                "\"definitionProvider\":true,"
                "\"referencesProvider\":true,"
                "\"codeActionProvider\":true"
                "},\"serverInfo\":{\"name\":\"waka-lsp\",\"version\":\"0.0.1-dev\"}}}");
        } else if (method == "shutdown") {
            srv.shutdown_requested = true;
            write_lsp_message("{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}");
        } else if (method == "exit") {
            return srv.shutdown_requested ? 0 : 1;
        } else if (method == "textDocument/didOpen" && params) {
            const Json* td = params->get("textDocument");
            if (td && td->get("uri") && td->get("text")) {
                std::string uri = td->get("uri")->str_val();
                std::string canon = fs::weakly_canonical(fs::path(uri_to_path(uri))).generic_string();
                srv.open_docs[canon] = td->get("text")->str_val();
                write_lsp_message(srv.run_check_and_publish(uri, canon));
            }
        } else if (method == "textDocument/didChange" && params) {
            const Json* td = params->get("textDocument");
            const Json* ch = params->get("contentChanges");
            if (td && td->get("uri") && ch && ch->kind == Json::ARR && !ch->arr.empty()) {
                std::string uri = td->get("uri")->str_val();
                std::string canon = fs::weakly_canonical(fs::path(uri_to_path(uri))).generic_string();
                if (const Json* txt = ch->arr.back().get("text")) {
                    srv.open_docs[canon] = txt->str_val();
                    write_lsp_message(srv.run_check_and_publish(uri, canon));
                }
            }
        } else if (method == "textDocument/didClose" && params) {
            const Json* td = params->get("textDocument");
            if (td && td->get("uri")) {
                std::string uri = td->get("uri")->str_val();
                std::string canon = fs::weakly_canonical(fs::path(uri_to_path(uri))).generic_string();
                srv.open_docs.erase(canon);
                srv.last_diags.erase(canon);
            }
        } else if (method == "textDocument/hover") {
            write_lsp_message(srv.handle_hover(id, params));
        } else if (method == "textDocument/completion") {
            write_lsp_message(srv.handle_completion(id, params));
        } else if (method == "textDocument/definition") {
            write_lsp_message(srv.handle_definition(id, params));
        } else if (method == "textDocument/references") {
            write_lsp_message(srv.handle_references(id, params));
        } else if (method == "textDocument/codeAction") {
            write_lsp_message(srv.handle_code_action(id, params));
        } else if (id) {
            write_lsp_message("{\"jsonrpc\":\"2.0\",\"id\":" + jid(id) + ",\"result\":null}");
        }
    }
    return 0;
}
