/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/waka_bind.h"
#include "waka/container.h"
#include "guard.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

namespace {

struct Diag {
    std::string code, rule, path, message;
    uint32_t line = 0, col = 0, endLine = 0, endCol = 0;
};

struct FieldDecl {
    std::string name, type;
    uint32_t line = 0;
};

struct TypeDecl {
    std::string moduleName, name, kind, cType, doc, stability = "stable";
    std::string file, header;
    uint32_t line = 0;
    std::vector<FieldDecl> fields;
};

struct ParamDecl {
    std::string name, type;
    bool optional = false;
};

struct FnDecl {
    std::string moduleName, name, qualifiedName, wakaSig, cSymbol, effect, undo, doc, stability = "stable", capability;
    std::string file, header;
    uint32_t line = 0;
    std::vector<ParamDecl> params;
    std::string returnType; // empty => void
    bool returnOptional = false;
};

struct ModuleDecl {
    std::string name, header, doc, file;
    uint32_t version = 1, apiVersion = 1, line = 0;
    std::vector<TypeDecl> types;
    std::vector<FnDecl> fns;
};

std::string jsonQuote(const std::string& s) {
    const char* hex = "0123456789abcdef";
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 32) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += char(c);
    }
    return out + '"';
}

std::string sha256Hex(const std::string& s) {
    unsigned char d[32];
    waka_sha256(s.data(), s.size(), d);
    std::string out; out.reserve(64);
    for (unsigned char c : d) {
        out += "0123456789abcdef"[c >> 4];
        out += "0123456789abcdef"[c & 15];
    }
    return out;
}

bool validUtf8NoNul(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i++]);
        if (c < 128) { if (c == 0) return false; continue; }
        unsigned need = 0; uint32_t val = 0, minv = 0;
        if (c >= 0xc2 && c <= 0xdf) { need = 1; val = c & 31; minv = 0x80; }
        else if (c >= 0xe0 && c <= 0xef) { need = 2; val = c & 15; minv = 0x800; }
        else if (c >= 0xf0 && c <= 0xf4) { need = 3; val = c & 7; minv = 0x10000; }
        else return false;
        if (need > s.size() - i) return false;
        while (need--) {
            c = static_cast<unsigned char>(s[i++]);
            if ((c & 0xc0) != 0x80) return false;
            val = (val << 6) | (c & 63);
        }
        if (val < minv || val > 0x10ffff || (val >= 0xd800 && val <= 0xdfff)) return false;
    }
    return true;
}

bool isIdent(const std::string& s) {
    if (s.empty()) return false;
    if (!(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
    for (size_t i = 1; i < s.size(); ++i)
        if (!(std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '_')) return false;
    return true;
}

bool isDottedIdent(const std::string& s) {
    if (s.empty()) return false;
    size_t start = 0;
    while (start <= s.size()) {
        size_t dot = s.find('.', start);
        if (dot == std::string::npos) dot = s.size();
        if (!isIdent(s.substr(start, dot - start))) return false;
        if (dot == s.size()) break;
        start = dot + 1;
    }
    return true;
}

bool isValidHeaderPath(const std::string& h) {
    if (h.empty() || h.size() > 256 || h[0] == '/') return false;
    if (h.find("..") != std::string::npos) return false;
    for (unsigned char c : h)
        if (c < 32 || c == '"' || c == '<' || c == '>' || c == '\\' || c == 127) return false;
    return true;
}

std::string basenameOf(const std::string& p) {
    size_t pos = p.find_last_of("/\\");
    return pos == std::string::npos ? p : p.substr(pos + 1);
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string stripComment(const std::string& line) {
    bool inStr = false;
    for (size_t i = 0; i < line.size(); ++i) {
        if (inStr) {
            if (line[i] == '\\' && i + 1 < line.size()) { ++i; continue; }
            if (line[i] == '"') inStr = false;
        } else {
            if (line[i] == '"') inStr = true;
            else if (line[i] == '#') return line.substr(0, i);
        }
    }
    return line;
}

bool parseQuotedString(const std::string& s, size_t& pos, std::string& out) {
    if (pos >= s.size() || s[pos] != '"') return false;
    ++pos; out.clear();
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '"') return true;
        if (c == '\\') {
            if (pos >= s.size()) return false;
            char e = s[pos++];
            if (e == '"' || e == '\\') out += e;
            else if (e == 'n') out += '\n';
            else if (e == 't') out += '\t';
            else if (e == 'r') out += '\r';
            else return false;
        } else {
            out += c;
        }
    }
    return false;
}

void skipWs(const std::string& s, size_t& pos) {
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
}

bool parseFieldsArray(const std::string& text, uint32_t line, const std::string& path, std::vector<FieldDecl>& out, std::vector<Diag>& diags) {
    size_t pos = 0;
    skipWs(text, pos);
    if (pos >= text.size() || text[pos] != '[') {
        diags.push_back({"W6001", "W-B2.1-1", path, "Expected '[' for fields array", line, 0, line, 1});
        return false;
    }
    ++pos;
    while (true) {
        skipWs(text, pos);
        if (pos >= text.size()) {
            diags.push_back({"W6001", "W-B2.1-1", path, "Unterminated fields array", line, 0, line, 1});
            return false;
        }
        if (text[pos] == ']') { ++pos; break; }
        if (text[pos] != '{') {
            diags.push_back({"W6001", "W-B2.1-1", path, "Expected inline table '{ ... }' in fields array", line, 0, line, 1});
            return false;
        }
        ++pos;
        FieldDecl fd; fd.line = line;
        std::set<std::string> seen;
        while (true) {
            skipWs(text, pos);
            if (pos >= text.size()) {
                diags.push_back({"W6001", "W-B2.1-1", path, "Unterminated inline table in fields", line, 0, line, 1});
                return false;
            }
            if (text[pos] == '}') { ++pos; break; }
            size_t ks = pos;
            while (pos < text.size() && (std::isalnum(static_cast<unsigned char>(text[pos])) || text[pos] == '_')) ++pos;
            std::string k = text.substr(ks, pos - ks);
            skipWs(text, pos);
            if (k.empty() || pos >= text.size() || text[pos] != '=') {
                diags.push_back({"W6001", "W-B2.1-1", path, "Invalid key/value in fields inline table", line, 0, line, 1});
                return false;
            }
            ++pos; skipWs(text, pos);
            std::string val;
            if (!parseQuotedString(text, pos, val)) {
                diags.push_back({"W6001", "W-B2.1-1", path, "Expected quoted string in fields inline table", line, 0, line, 1});
                return false;
            }
            if (!seen.insert(k).second) {
                diags.push_back({"W6001", "W-B2.1-1", path, "Duplicate key in fields inline table", line, 0, line, 1});
                return false;
            }
            if (k == "name") fd.name = val;
            else if (k == "type") fd.type = val;
            else {
                diags.push_back({"W6003", "W-B2.1-2", path, "Unknown field descriptor key '" + k + "'", line, 0, line, 1});
                return false;
            }
            skipWs(text, pos);
            if (pos < text.size() && text[pos] == ',') { ++pos; continue; }
            if (pos < text.size() && text[pos] == '}') { ++pos; break; }
            diags.push_back({"W6001", "W-B2.1-1", path, "Expected ',' or '}' in fields inline table", line, 0, line, 1});
            return false;
        }
        if (!isIdent(fd.name) || fd.type.empty()) {
            diags.push_back({"W6003", "W-B2.1-2", path, "Struct field requires valid 'name' and 'type'", line, 0, line, 1});
            return false;
        }
        out.push_back(std::move(fd));
        skipWs(text, pos);
        if (pos < text.size() && text[pos] == ',') { ++pos; continue; }
        if (pos < text.size() && text[pos] == ']') { ++pos; break; }
        diags.push_back({"W6001", "W-B2.1-1", path, "Expected ',' or ']' in fields array", line, 0, line, 1});
        return false;
    }
    skipWs(text, pos);
    if (pos != text.size()) {
        diags.push_back({"W6001", "W-B2.1-1", path, "Unexpected trailing tokens after fields array", line, 0, line, 1});
        return false;
    }
    return true;
}

bool parseWakaSignature(const std::string& sig, FnDecl& fn, const std::string& path, uint32_t line, std::vector<Diag>& diags) {
    size_t pos = 0;
    auto err = [&](const std::string& msg) {
        diags.push_back({"W6004", "W-B2.1-3", path, msg, line, 0, line, 1});
        return false;
    };
    auto readIdent = [&]() -> std::string {
        skipWs(sig, pos);
        size_t s = pos;
        while (pos < sig.size() && (std::isalnum(static_cast<unsigned char>(sig[pos])) || sig[pos] == '_')) ++pos;
        return sig.substr(s, pos - s);
    };
    fn.name = readIdent();
    if (!isIdent(fn.name)) return err("Invalid function name in waka signature");
    skipWs(sig, pos);
    if (pos >= sig.size() || sig[pos] != '(') return err("Expected '(' in waka signature");
    ++pos;
    std::set<std::string> paramNames;
    while (true) {
        skipWs(sig, pos);
        if (pos >= sig.size()) return err("Unterminated parameter list in waka signature");
        if (sig[pos] == ')') { ++pos; break; }
        std::string pname = readIdent();
        if (!isIdent(pname)) return err("Invalid parameter name in waka signature");
        if (!paramNames.insert(pname).second) return err("Duplicate parameter name '" + pname + "'");
        skipWs(sig, pos);
        if (pos >= sig.size() || sig[pos] != ':') return err("Expected ':' after parameter '" + pname + "'");
        ++pos;
        std::string ptype = readIdent();
        if (!isIdent(ptype)) return err("Invalid parameter type for '" + pname + "'");
        skipWs(sig, pos);
        bool opt = false;
        if (pos < sig.size() && sig[pos] == '?') { opt = true; ++pos; }
        fn.params.push_back({pname, ptype, opt});
        skipWs(sig, pos);
        if (pos < sig.size() && sig[pos] == ',') { ++pos; continue; }
        if (pos < sig.size() && sig[pos] == ')') { ++pos; break; }
        return err("Expected ',' or ')' in parameter list");
    }
    skipWs(sig, pos);
    if (pos < sig.size()) {
        if (sig[pos] != ':') return err("Expected ':' before return type");
        ++pos; skipWs(sig, pos);
        if (pos + 1 < sig.size() && sig[pos] == '(' && sig[pos + 1] == ')') {
            pos += 2;
        } else {
            std::string rtype = readIdent();
            if (!isIdent(rtype)) return err("Invalid return type in waka signature");
            skipWs(sig, pos);
            bool ropt = false;
            if (pos < sig.size() && sig[pos] == '?') { ropt = true; ++pos; }
            fn.returnType = rtype;
            fn.returnOptional = ropt;
        }
    }
    skipWs(sig, pos);
    if (pos != sig.size()) return err("Unexpected trailing tokens in waka signature");
    return true;
}

bool parseModule(const WakaBindInput& input, ModuleDecl& mod, std::vector<Diag>& diags) {
    std::string path = input.virtual_path ? input.virtual_path : "";
    std::string src(input.source ? input.source : "", input.source_size);
    if (!validUtf8NoNul(src)) {
        diags.push_back({"W6001", "W-B2.1-1", path, "Source must be valid UTF-8 without NUL bytes", 0, 0, 0, 1});
        return false;
    }
    mod.file = basenameOf(path);

    std::vector<std::string> rawLines;
    {
        size_t start = 0;
        while (start <= src.size()) {
            size_t nl = src.find('\n', start);
            if (nl == std::string::npos) { rawLines.push_back(src.substr(start)); break; }
            rawLines.push_back(src.substr(start, nl - start));
            start = nl + 1;
        }
    }

    enum class Sec { None, Module, Type, Fn };
    Sec sec = Sec::None;
    bool sawModule = false;
    std::set<std::string> curKeys;

    for (size_t i = 0; i < rawLines.size(); ++i) {
        uint32_t ln = static_cast<uint32_t>(i);
        std::string line = trim(stripComment(rawLines[i]));
        if (line.empty()) continue;

        if (line[0] == '[') {
            curKeys.clear();
            if (line == "[module]") {
                if (sawModule) {
                    diags.push_back({"W6002", "W-B2.1-1", path, "Duplicate [module] section", ln, 0, ln, 8});
                    return false;
                }
                sawModule = true; sec = Sec::Module; mod.line = ln;
            } else if (line == "[[type]]") {
                sec = Sec::Type;
                TypeDecl td; td.file = mod.file; td.line = ln;
                mod.types.push_back(std::move(td));
            } else if (line == "[[fn]]") {
                sec = Sec::Fn;
                FnDecl fd; fd.file = mod.file; fd.line = ln;
                mod.fns.push_back(std::move(fd));
            } else {
                diags.push_back({"W6001", "W-B2.1-1", path, "Unknown section header '" + line + "'", ln, 0, ln, static_cast<uint32_t>(line.size())});
                return false;
            }
            continue;
        }

        if (sec == Sec::None) {
            diags.push_back({"W6001", "W-B2.1-1", path, "Key/value outside of a section", ln, 0, ln, 1});
            return false;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            diags.push_back({"W6001", "W-B2.1-1", path, "Expected '=' in assignment", ln, 0, ln, 1});
            return false;
        }
        std::string key = trim(line.substr(0, eq));
        std::string valRaw = trim(line.substr(eq + 1));
        if (!isIdent(key)) {
            diags.push_back({"W6001", "W-B2.1-1", path, "Invalid key '" + key + "'", ln, 0, ln, 1});
            return false;
        }
        if (!curKeys.insert(key).second) {
            diags.push_back({"W6001", "W-B2.1-1", path, "Duplicate key '" + key + "'", ln, 0, ln, 1});
            return false;
        }

        // Accumulate multi-line [...] array if needed
        if (!valRaw.empty() && valRaw[0] == '[') {
            int depth = 0; bool inStr = false;
            auto countBrackets = [&](const std::string& s) {
                for (size_t k = 0; k < s.size(); ++k) {
                    if (inStr) { if (s[k] == '\\' && k + 1 < s.size()) ++k; else if (s[k] == '"') inStr = false; }
                    else { if (s[k] == '"') inStr = true; else if (s[k] == '[') ++depth; else if (s[k] == ']') --depth; }
                }
            };
            countBrackets(valRaw);
            while (depth > 0 && i + 1 < rawLines.size()) {
                ++i;
                std::string cont = trim(stripComment(rawLines[i]));
                if (cont.empty()) continue;
                valRaw += " " + cont;
                countBrackets(cont);
            }
        }

        auto expectStr = [&](std::string& out) -> bool {
            size_t p = 0;
            if (!parseQuotedString(valRaw, p, out)) {
                diags.push_back({"W6001", "W-B2.1-1", path, "Expected quoted string for '" + key + "'", ln, 0, ln, 1});
                return false;
            }
            skipWs(valRaw, p);
            if (p != valRaw.size()) {
                diags.push_back({"W6001", "W-B2.1-1", path, "Unexpected tokens after string value for '" + key + "'", ln, 0, ln, 1});
                return false;
            }
            return true;
        };

        if (sec == Sec::Module) {
            if (key == "name") { if (!expectStr(mod.name)) return false; }
            else if (key == "header") { if (!expectStr(mod.header)) return false; }
            else if (key == "doc") { if (!expectStr(mod.doc)) return false; }
            else if (key == "version" || key == "api_version") {
                char* endp = nullptr;
                unsigned long v = std::strtoul(valRaw.c_str(), &endp, 10);
                if (!endp || *endp != '\0' || valRaw.empty() || !std::isdigit(static_cast<unsigned char>(valRaw[0])) || v == 0ul || v > UINT32_MAX) {
                    diags.push_back({"W6002", "W-B2.1-1", path, "Module version must be a positive integer", ln, 0, ln, 1});
                    return false;
                }
                if (key == "version") mod.version = static_cast<uint32_t>(v);
                else mod.apiVersion = static_cast<uint32_t>(v);
            } else {
                diags.push_back({"W6002", "W-B2.1-1", path, "Unknown [module] key '" + key + "'", ln, 0, ln, 1});
                return false;
            }
        } else if (sec == Sec::Type) {
            auto& td = mod.types.back();
            if (key == "name") { if (!expectStr(td.name)) return false; }
            else if (key == "kind") { if (!expectStr(td.kind)) return false; }
            else if (key == "c") { if (!expectStr(td.cType)) return false; }
            else if (key == "doc") { if (!expectStr(td.doc)) return false; }
            else if (key == "stability") { if (!expectStr(td.stability)) return false; }
            else if (key == "fields") { if (!parseFieldsArray(valRaw, ln, path, td.fields, diags)) return false; }
            else {
                diags.push_back({"W6003", "W-B2.1-2", path, "Unknown [[type]] key '" + key + "'", ln, 0, ln, 1});
                return false;
            }
        } else if (sec == Sec::Fn) {
            auto& fd = mod.fns.back();
            if (key == "waka") { if (!expectStr(fd.wakaSig)) return false; }
            else if (key == "c") { if (!expectStr(fd.cSymbol)) return false; }
            else if (key == "effect") { if (!expectStr(fd.effect)) return false; }
            else if (key == "undo") { if (!expectStr(fd.undo)) return false; }
            else if (key == "doc") { if (!expectStr(fd.doc)) return false; }
            else if (key == "stability") { if (!expectStr(fd.stability)) return false; }
            else if (key == "capability") { if (!expectStr(fd.capability)) return false; }
            else {
                diags.push_back({"W6004", "W-B2.1-3", path, "Unknown [[fn]] key '" + key + "'", ln, 0, ln, 1});
                return false;
            }
        }
    }

    if (!sawModule) {
        diags.push_back({"W6002", "W-B2.1-1", path, "Missing required [module] section", 0, 0, 0, 1});
        return false;
    }
    if (!isDottedIdent(mod.name))
        diags.push_back({"W6002", "W-B2.1-1", path, "Invalid or missing module name", mod.line, 0, mod.line, 1});
    if (!isValidHeaderPath(mod.header))
        diags.push_back({"W6002", "W-B2.1-1", path, "Invalid or missing module header path", mod.line, 0, mod.line, 1});
    if (mod.version != 1u)
        diags.push_back({"W6002", "W-B2.1-1", path, "Unsupported .wakabind version (expected 1)", mod.line, 0, mod.line, 1});

    for (auto& td : mod.types) {
        td.moduleName = mod.name; td.header = mod.header;
        if (!isIdent(td.name))
            diags.push_back({"W6003", "W-B2.1-2", path, "Invalid or missing [[type]] name", td.line, 0, td.line, 1});
        if (td.kind != "struct" && td.kind != "handle" && td.kind != "opaque")
            diags.push_back({"W6003", "W-B2.1-2", path, "Type kind must be 'struct', 'handle', or 'opaque'", td.line, 0, td.line, 1});
        if (!isIdent(td.cType))
            diags.push_back({"W6003", "W-B2.1-2", path, "Invalid or missing C type identifier", td.line, 0, td.line, 1});
        if (td.stability != "stable" && td.stability != "preview" && td.stability != "deprecated")
            diags.push_back({"W6003", "W-B2.1-2", path, "Type stability must be 'stable', 'preview', or 'deprecated'", td.line, 0, td.line, 1});
        if (td.kind == "struct" && td.fields.empty())
            diags.push_back({"W6003", "W-B2.1-2", path, "Struct type requires non-empty fields array", td.line, 0, td.line, 1});
        if (td.kind != "struct" && !td.fields.empty())
            diags.push_back({"W6003", "W-B2.1-2", path, "Only 'struct' types may declare fields", td.line, 0, td.line, 1});
    }

    for (auto& fd : mod.fns) {
        fd.moduleName = mod.name; fd.header = mod.header;
        if (fd.wakaSig.empty())
            diags.push_back({"W6004", "W-B2.1-3", path, "Missing required 'waka' signature", fd.line, 0, fd.line, 1});
        else
            parseWakaSignature(fd.wakaSig, fd, path, fd.line, diags);
        if (!isIdent(fd.cSymbol))
            diags.push_back({"W6004", "W-B2.1-3", path, "Invalid or missing C symbol identifier", fd.line, 0, fd.line, 1});
        if (fd.effect != "read" && fd.effect != "write" && fd.effect != "deferred" && fd.effect != "suspends")
            diags.push_back({"W6004", "W-B2.1-3", path, "Effect must be 'read', 'write', 'deferred', or 'suspends'", fd.line, 0, fd.line, 1});
        if (!fd.undo.empty()) {
            if (fd.effect != "write")
                diags.push_back({"W6004", "W-B2.1-3", path, "Attribute 'undo' is only allowed when effect = 'write'", fd.line, 0, fd.line, 1});
            else if (!isIdent(fd.undo))
                diags.push_back({"W6004", "W-B2.1-3", path, "Invalid C identifier for 'undo'", fd.line, 0, fd.line, 1});
        }
        if (fd.stability != "stable" && fd.stability != "preview" && fd.stability != "deprecated")
            diags.push_back({"W6004", "W-B2.1-3", path, "Function stability must be 'stable', 'preview', or 'deprecated'", fd.line, 0, fd.line, 1});
        fd.qualifiedName = mod.name + "." + fd.name;
    }
    return diags.empty();
}

bool isBuiltinType(const std::string& t) {
    static const std::set<std::string> builtins = {
        "boolean", "number", "f32", "i32", "u32", "u64", "string",
        "vec2", "vec3", "vec4", "quat",
        "Entity", "EntityRef", "Guid", "AssetRef", "Audio", "Mesh", "Texture", "Prefab"
    };
    return builtins.count(t) != 0;
}

bool isGuidBuiltin(const std::string& t) {
    return t == "EntityRef" || t == "Guid" || t == "AssetRef" || t == "Audio" || t == "Mesh" || t == "Texture" || t == "Prefab";
}

bool isAssetBuiltin(const std::string& t) {
    return t == "AssetRef" || t == "Audio" || t == "Mesh" || t == "Texture" || t == "Prefab";
}

std::string cTypeOf(const std::string& wakaType, const std::map<std::string, const TypeDecl*>& customTypes) {
    if (wakaType == "boolean") return "int";
    if (wakaType == "number") return "double";
    if (wakaType == "f32") return "float";
    if (wakaType == "i32") return "int32_t";
    if (wakaType == "u32") return "uint32_t";
    if (wakaType == "u64") return "uint64_t";
    if (wakaType == "string") return "const char*";
    if (wakaType == "vec2") return "WakaVec2";
    if (wakaType == "vec3") return "WakaVec3";
    if (wakaType == "vec4") return "WakaVec4";
    if (wakaType == "quat") return "WakaQuat";
    if (wakaType == "Entity") return "WakaEntity";
    if (isGuidBuiltin(wakaType)) return "WakaGuid";
    auto it = customTypes.find(wakaType);
    if (it != customTypes.end()) return it->second->cType;
    return "void";
}

std::string cParamTypeOf(const ParamDecl& p, const std::map<std::string, const TypeDecl*>& customTypes) {
    std::string base = cTypeOf(p.type, customTypes);
    if (p.optional) {
        if (p.type == "string") return "const char*";
        return "const " + base + "*";
    }
    auto it = customTypes.find(p.type);
    if (it != customTypes.end() && it->second->kind == "struct")
        return "const " + base + "*";
    return base;
}

std::string luauTypeOf(const std::string& wakaType) {
    if (wakaType == "boolean") return "boolean";
    if (wakaType == "number" || wakaType == "f32" || wakaType == "i32" || wakaType == "u32" || wakaType == "u64") return "number";
    if (wakaType == "string") return "string";
    return wakaType;
}

std::string sanitizeIdent(const std::string& s) {
    std::string out; out.reserve(s.size());
    for (char c : s) out += (c == '.' ? '_' : c);
    return out;
}

std::string serializeDiagnostics(std::vector<Diag> diags) {
    std::sort(diags.begin(), diags.end(), [](const Diag& a, const Diag& b) {
        return std::tie(a.path, a.line, a.col, a.code, a.message) < std::tie(b.path, b.line, b.col, b.code, b.message);
    });
    std::string json = "{\"schema_version\":1,\"diagnostics\":[";
    bool comma = false;
    for (const auto& d : diags) {
        if (comma) json += ','; comma = true;
        json += "{\"code\":" + jsonQuote(d.code) + ",\"rule\":" + jsonQuote(d.rule) +
                ",\"severity\":\"error\",\"span\":{\"path\":" + jsonQuote(d.path) +
                ",\"start\":{\"line\":" + std::to_string(d.line) + ",\"column\":" + std::to_string(d.col) +
                "},\"end\":{\"line\":" + std::to_string(d.endLine) + ",\"column\":" + std::to_string(d.endCol) +
                "}},\"message\":" + jsonQuote(d.message) + ",\"notes\":[],\"related\":[],\"fixes\":[]}";
    }
    return json + "]}";
}

char* dupString(const std::string& s, size_t* outSize) {
    char* p = static_cast<char*>(std::malloc(s.size() + 1));
    if (!p) throw std::bad_alloc();
    std::memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    *outSize = s.size();
    return p;
}

void emitValueMarshalIn(std::ostringstream& out, const ParamDecl& p, size_t idx,
                        const std::map<std::string, const TypeDecl*>& customTypes,
                        const std::map<std::string, uint32_t>& typeIds) {
    std::string ct = cTypeOf(p.type, customTypes);
    std::string var = "arg_" + std::to_string(idx);
    std::string optPtr = "ptr_" + std::to_string(idx);
    auto cit = customTypes.find(p.type);
    bool isStruct = cit != customTypes.end() && cit->second->kind == "struct";
    bool isHandle = cit != customTypes.end() && cit->second->kind == "handle";
    bool isOpaque = cit != customTypes.end() && cit->second->kind == "opaque";

    if (p.type == "string") {
        out << "    const char* " << var << " = NULL;\n";
        if (p.optional) {
            out << "    if (args[" << idx << "].kind != WAKA_VAL_NIL) {\n";
        } else {
            out << "    {\n";
        }
        out << "        if (args[" << idx << "].kind != WAKA_VAL_STRING || !args[" << idx << "].as.string.data || args[" << idx << "].as.string.length > 65536u) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        if (memchr(args[" << idx << "].as.string.data, '\\0', args[" << idx << "].as.string.length) != NULL) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        if (args[" << idx << "].as.string.data[args[" << idx << "].as.string.length] != '\\0') return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = args[" << idx << "].as.string.data;\n"
            << "    }\n";
        return;
    }

    if (isStruct) {
        out << "    const " << ct << "* " << var << " = NULL;\n";
        if (p.optional) out << "    if (args[" << idx << "].kind != WAKA_VAL_NIL) {\n";
        else out << "    {\n";
        out << "        if (args[" << idx << "].kind != WAKA_VAL_STRUCT || args[" << idx << "].as.structure.type_id != " << typeIds.at(p.type)
            << "u || !args[" << idx << "].as.structure.data || args[" << idx << "].as.structure.size != sizeof(" << ct << ")) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = (const " << ct << "*)args[" << idx << "].as.structure.data;\n"
            << "    }\n";
        return;
    }

    out << "    " << ct << " " << var << ";\n"
        << "    memset(&" << var << ", 0, sizeof(" << var << "));\n";
    if (p.optional) {
        out << "    const " << ct << "* " << optPtr << " = NULL;\n"
            << "    if (args[" << idx << "].kind != WAKA_VAL_NIL) {\n";
    } else {
        out << "    {\n";
    }
    if (p.type == "boolean") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_BOOL) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = args[" << idx << "].as.boolean ? 1 : 0;\n";
    } else if (p.type == "number") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_NUMBER || !isfinite(args[" << idx << "].as.number)) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = args[" << idx << "].as.number;\n";
    } else if (p.type == "f32") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_NUMBER || !isfinite(args[" << idx << "].as.number) || !isfinite((float)args[" << idx << "].as.number)) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = (float)args[" << idx << "].as.number;\n";
    } else if (p.type == "i32") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_NUMBER || !isfinite(args[" << idx << "].as.number) || args[" << idx << "].as.number < -2147483648.0 || args[" << idx << "].as.number > 2147483647.0 || floor(args[" << idx << "].as.number) != args[" << idx << "].as.number) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = (int32_t)args[" << idx << "].as.number;\n";
    } else if (p.type == "u32") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_NUMBER || !isfinite(args[" << idx << "].as.number) || args[" << idx << "].as.number < 0.0 || args[" << idx << "].as.number > 4294967295.0 || floor(args[" << idx << "].as.number) != args[" << idx << "].as.number) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = (uint32_t)args[" << idx << "].as.number;\n";
    } else if (p.type == "u64") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_NUMBER || !isfinite(args[" << idx << "].as.number) || args[" << idx << "].as.number < 0.0 || args[" << idx << "].as.number >= 9007199254740992.0 || floor(args[" << idx << "].as.number) != args[" << idx << "].as.number) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = (uint64_t)args[" << idx << "].as.number;\n";
    } else if (p.type == "vec2") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_VEC2 || !isfinite(args[" << idx << "].as.vec2.x) || !isfinite(args[" << idx << "].as.vec2.y)) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = args[" << idx << "].as.vec2;\n";
    } else if (p.type == "vec3") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_VEC3 || !isfinite(args[" << idx << "].as.vec3.x) || !isfinite(args[" << idx << "].as.vec3.y) || !isfinite(args[" << idx << "].as.vec3.z)) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = args[" << idx << "].as.vec3;\n";
    } else if (p.type == "vec4") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_VEC4 || !isfinite(args[" << idx << "].as.vec4.x) || !isfinite(args[" << idx << "].as.vec4.y) || !isfinite(args[" << idx << "].as.vec4.z) || !isfinite(args[" << idx << "].as.vec4.w)) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = args[" << idx << "].as.vec4;\n";
    } else if (p.type == "quat") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_QUAT || !isfinite(args[" << idx << "].as.quat.x) || !isfinite(args[" << idx << "].as.quat.y) || !isfinite(args[" << idx << "].as.quat.z) || !isfinite(args[" << idx << "].as.quat.w)) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = args[" << idx << "].as.quat;\n";
    } else if (p.type == "Entity") {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_ENTITY || args[" << idx << "].as.entity == WAKA_NULL_ENTITY || WAKA_ENTITY_GENERATION(args[" << idx << "].as.entity) == 0u) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        if (ctx->validate_entity && !ctx->validate_entity(ctx->host, args[" << idx << "].as.entity)) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = args[" << idx << "].as.entity;\n";
    } else if (isGuidBuiltin(p.type)) {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_GUID) return WAKA_BIND_ERR_ARGUMENT;\n";
        if (isAssetBuiltin(p.type) && !p.optional)
            out << "        if (args[" << idx << "].as.guid.lo == 0u && args[" << idx << "].as.guid.hi == 0u) return WAKA_BIND_ERR_ARGUMENT;\n";
        out << "        " << var << " = args[" << idx << "].as.guid;\n";
    } else if (isHandle || isOpaque) {
        out << "        if (args[" << idx << "].kind != WAKA_VAL_HANDLE || args[" << idx << "].as.handle == 0u) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        if (ctx->validate_handle && !ctx->validate_handle(ctx->host, " << typeIds.at(p.type) << "u, args[" << idx << "].as.handle)) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        " << var << " = (" << ct << ")args[" << idx << "].as.handle;\n";
    }
    if (p.optional) out << "        " << optPtr << " = &" << var << ";\n";
    out << "    }\n";
}

void emitReturnMarshalOut(std::ostringstream& out, const std::string& rtype,
                          const std::map<std::string, const TypeDecl*>& customTypes,
                          const std::map<std::string, uint32_t>& typeIds) {
    auto cit = customTypes.find(rtype);
    bool isStruct = cit != customTypes.end() && cit->second->kind == "struct";
    bool isHandle = cit != customTypes.end() && (cit->second->kind == "handle" || cit->second->kind == "opaque");
    if (rtype == "boolean") {
        out << "        out_result->kind = WAKA_VAL_BOOL;\n        out_result->as.boolean = ret_val ? 1 : 0;\n";
    } else if (rtype == "number" || rtype == "f32" || rtype == "i32" || rtype == "u32" || rtype == "u64") {
        out << "        out_result->kind = WAKA_VAL_NUMBER;\n        out_result->as.number = (double)ret_val;\n";
    } else if (rtype == "string") {
        out << "        if (!ret_val) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        out_result->kind = WAKA_VAL_STRING;\n"
            << "        out_result->as.string.data = ret_val;\n"
            << "        out_result->as.string.length = strlen(ret_val);\n";
    } else if (rtype == "vec2") {
        out << "        out_result->kind = WAKA_VAL_VEC2;\n        out_result->as.vec2 = ret_val;\n";
    } else if (rtype == "vec3") {
        out << "        out_result->kind = WAKA_VAL_VEC3;\n        out_result->as.vec3 = ret_val;\n";
    } else if (rtype == "vec4") {
        out << "        out_result->kind = WAKA_VAL_VEC4;\n        out_result->as.vec4 = ret_val;\n";
    } else if (rtype == "quat") {
        out << "        out_result->kind = WAKA_VAL_QUAT;\n        out_result->as.quat = ret_val;\n";
    } else if (rtype == "Entity") {
        out << "        out_result->kind = WAKA_VAL_ENTITY;\n        out_result->as.entity = ret_val;\n";
    } else if (isGuidBuiltin(rtype)) {
        out << "        out_result->kind = WAKA_VAL_GUID;\n        out_result->as.guid = ret_val;\n";
    } else if (isHandle) {
        out << "        out_result->kind = WAKA_VAL_HANDLE;\n        out_result->as.handle = (uint64_t)ret_val;\n";
    } else if (isStruct) {
        out << "        if (!ctx->alloc_result) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        void* dst = ctx->alloc_result(ctx->host, sizeof(ret_val));\n"
            << "        if (!dst) return WAKA_BIND_ERR_ARGUMENT;\n"
            << "        memcpy(dst, &ret_val, sizeof(ret_val));\n"
            << "        out_result->kind = WAKA_VAL_STRUCT;\n"
            << "        out_result->as.structure.type_id = " << typeIds.at(rtype) << "u;\n"
            << "        out_result->as.structure.data = dst;\n"
            << "        out_result->as.structure.size = sizeof(ret_val);\n";
    }
}

struct NsNode {
    std::map<std::string, std::unique_ptr<NsNode>> children;
    std::map<std::string, std::string> funcs; // leaf name -> flat declare symbol
};

void emitNsTable(std::ostringstream& out, const NsNode& node, int indent) {
    std::string pad(static_cast<size_t>(indent), ' ');
    std::string inner(static_cast<size_t>(indent + 4), ' ');
    out << "{\n";
    for (const auto& [k, sym] : node.funcs)
        out << inner << k << " = " << sym << ",\n";
    for (const auto& [k, child] : node.children) {
        out << inner << k << " = ";
        emitNsTable(out, *child, indent + 4);
        out << ",\n";
    }
    out << pad << "}";
}

int generateImpl(const WakaBindInput* inputs, size_t inputCount, WakaBindOutput* output) {
    std::vector<ModuleDecl> modules;
    std::vector<Diag> diags;

    for (size_t i = 0; i < inputCount; ++i) {
        if (!inputs[i].virtual_path || (!inputs[i].source && inputs[i].source_size))
            return 2;
        ModuleDecl mod;
        parseModule(inputs[i], mod, diags);
        modules.push_back(std::move(mod));
    }

    // Sort deterministically by module name then file basename
    std::sort(modules.begin(), modules.end(), [](const ModuleDecl& a, const ModuleDecl& b) {
        return std::tie(a.name, a.file) < std::tie(b.name, b.file);
    });

    std::string rootNs;
    std::set<std::string> modNames;
    std::map<std::string, const TypeDecl*> customTypes;
    std::map<std::string, const FnDecl*> allFns;
    std::set<std::string> allHeaders;

    for (const auto& m : modules) {
        if (m.name.empty()) continue;
        size_t dot = m.name.find('.');
        std::string root = dot == std::string::npos ? m.name : m.name.substr(0, dot);
        if (rootNs.empty()) rootNs = root;
        else if (rootNs != root)
            diags.push_back({"W6002", "W-B2.1-1", m.file, "All .wakabind modules in a digest must share root namespace '" + rootNs + "'", m.line, 0, m.line, 1});
        if (!modNames.insert(m.name).second)
            diags.push_back({"W6002", "W-B2.1-1", m.file, "Duplicate module declaration '" + m.name + "'", m.line, 0, m.line, 1});
        if (!m.header.empty()) allHeaders.insert(m.header);
        for (const auto& t : m.types) {
            if (!t.name.empty()) {
                if (isBuiltinType(t.name) || !customTypes.emplace(t.name, &t).second)
                    diags.push_back({"W6003", "W-B2.1-2", m.file, "Duplicate or builtin-colliding type '" + t.name + "'", t.line, 0, t.line, 1});
            }
        }
    }

    // Validate field types and function parameter/return types against builtins + customTypes
    for (const auto& m : modules) {
        for (const auto& t : m.types) {
            std::set<std::string> seenFields;
            for (const auto& f : t.fields) {
                if (!seenFields.insert(f.name).second)
                    diags.push_back({"W6003", "W-B2.1-2", m.file, "Duplicate struct field '" + f.name + "'", f.line, 0, f.line, 1});
                if (!isBuiltinType(f.type) && !customTypes.count(f.type))
                    diags.push_back({"W6003", "W-B2.1-2", m.file, "Unknown struct field type '" + f.type + "'", f.line, 0, f.line, 1});
            }
        }
        for (const auto& fn : m.fns) {
            if (!fn.name.empty() && !allFns.emplace(fn.qualifiedName, &fn).second)
                diags.push_back({"W6004", "W-B2.1-3", m.file, "Duplicate function binding '" + fn.qualifiedName + "'", fn.line, 0, fn.line, 1});
            for (const auto& p : fn.params) {
                if (!isBuiltinType(p.type) && !customTypes.count(p.type))
                    diags.push_back({"W6004", "W-B2.1-3", m.file, "Unknown parameter type '" + p.type + "'", fn.line, 0, fn.line, 1});
            }
            if (!fn.returnType.empty() && !isBuiltinType(fn.returnType) && !customTypes.count(fn.returnType))
                diags.push_back({"W6004", "W-B2.1-3", m.file, "Unknown return type '" + fn.returnType + "'", fn.line, 0, fn.line, 1});
        }
    }

    std::string diagJson = serializeDiagnostics(diags);
    output->diagnostics_json = dupString(diagJson, &output->diagnostics_json_size);
    if (!diags.empty()) return 1;

    // Deterministic type IDs
    std::map<std::string, uint32_t> typeIds;
    uint32_t nextTypeId = 1;
    for (const auto& [tname, _] : customTypes) typeIds[tname] = nextTypeId++;

    // Collect referenced builtin types for digest export
    std::set<std::string> usedBuiltins;
    auto recordBuiltin = [&](const std::string& t) {
        if (t == "vec2" || t == "vec3" || t == "vec4" || t == "quat" || t == "Entity" || isGuidBuiltin(t))
            usedBuiltins.insert(t);
    };
    for (const auto& [_, td] : customTypes)
        for (const auto& f : td->fields) recordBuiltin(f.type);
    for (const auto& [_, fn] : allFns) {
        for (const auto& p : fn->params) recordBuiltin(p.type);
        if (!fn->returnType.empty()) recordBuiltin(fn->returnType);
    }

    // 1. Emit C99 thunks
    std::ostringstream thunks;
    thunks << "/* Generated by fude bind (Waka IDL v1). Do not edit by hand. */\n"
           << "#include <math.h>\n#include <stddef.h>\n#include <stdint.h>\n#include <string.h>\n"
           << "#include \"waka/bind_rt.h\"\n";
    for (const auto& h : allHeaders) thunks << "#include \"" << h << "\"\n";
    thunks << "\n";
    for (const auto& [tname, tid] : typeIds)
        thunks << "#define WAKA_BIND_TYPE_" << sanitizeIdent(rootNs) << "_" << tname << " " << tid << "u\n";
    thunks << "\n";

    for (const auto& entry : allFns) {
        const std::string& qname = entry.first;
        const FnDecl* fn = entry.second;
        std::string sym = "waka_thunk_" + sanitizeIdent(qname);
        thunks << "static WakaBindStatus " << sym
               << "(const WakaBindContext* ctx, const WakaBindValue* args, size_t argc, WakaBindValue* out_result) {\n"
               << "    if (!ctx || ctx->abi_version != WAKA_BIND_ABI_VERSION || ctx->struct_size < sizeof(WakaBindContext) || !out_result) return WAKA_BIND_ERR_ARGUMENT;\n"
               << "    if (argc != " << fn->params.size() << "u" << (fn->params.empty() ? "" : " || !args") << ") return WAKA_BIND_ERR_ARGUMENT;\n"
               << "    (void)args;\n"
               << "    memset(out_result, 0, sizeof(*out_result));\n"
               << "    out_result->kind = WAKA_VAL_NIL;\n";
        for (size_t i = 0; i < fn->params.size(); ++i)
            emitValueMarshalIn(thunks, fn->params[i], i, customTypes, typeIds);

        auto argExpr = [&](size_t i) -> std::string {
            const auto& p = fn->params[i];
            auto cit = customTypes.find(p.type);
            bool isStruct = cit != customTypes.end() && cit->second->kind == "struct";
            if (p.type == "string" || isStruct) return "arg_" + std::to_string(i);
            return p.optional ? ("ptr_" + std::to_string(i)) : ("arg_" + std::to_string(i));
        };

        if (fn->effect == "suspends") {
            thunks << "    WakaWait wait_handle = 0u;\n"
                   << "    WakaBindStatus status = " << fn->cSymbol << "(ctx->host";
            for (size_t i = 0; i < fn->params.size(); ++i) thunks << ", " << argExpr(i);
            thunks << ", &wait_handle);\n"
                   << "    if (status != WAKA_BIND_OK) return status;\n"
                   << "    out_result->kind = WAKA_VAL_WAIT;\n"
                   << "    out_result->as.wait = wait_handle;\n"
                   << "    return WAKA_BIND_OK;\n";
        } else if (fn->returnType.empty()) {
            thunks << "    return " << fn->cSymbol << "(ctx->host";
            for (size_t i = 0; i < fn->params.size(); ++i) thunks << ", " << argExpr(i);
            thunks << ");\n";
        } else {
            std::string rct = cTypeOf(fn->returnType, customTypes);
            thunks << "    " << rct << " ret_val;\n"
                   << "    memset(&ret_val, 0, sizeof(ret_val));\n";
            if (fn->returnOptional) {
                thunks << "    int ret_present = 0;\n"
                       << "    WakaBindStatus status = " << fn->cSymbol << "(ctx->host";
                for (size_t i = 0; i < fn->params.size(); ++i) thunks << ", " << argExpr(i);
                thunks << ", &ret_val, &ret_present);\n"
                       << "    if (status != WAKA_BIND_OK) return status;\n"
                       << "    if (ret_present) {\n";
                emitReturnMarshalOut(thunks, fn->returnType, customTypes, typeIds);
                thunks << "    }\n    return WAKA_BIND_OK;\n";
            } else {
                thunks << "    WakaBindStatus status = " << fn->cSymbol << "(ctx->host";
                for (size_t i = 0; i < fn->params.size(); ++i) thunks << ", " << argExpr(i);
                thunks << ", &ret_val);\n"
                       << "    if (status != WAKA_BIND_OK) return status;\n"
                       << "    {\n";
                emitReturnMarshalOut(thunks, fn->returnType, customTypes, typeIds);
                thunks << "    }\n    return WAKA_BIND_OK;\n";
            }
        }
        thunks << "}\n\n";
    }

    std::string rootC = sanitizeIdent(rootNs);
    thunks << "static const WakaBindFnDesc waka_bind_" << rootC << "_table[] = {\n";
    for (const auto& entry : allFns) {
        const std::string& qname = entry.first;
        const FnDecl* fn = entry.second;
        const char* effEnum = fn->effect == "read" ? "WAKA_EFFECT_READ"
                            : fn->effect == "write" ? "WAKA_EFFECT_WRITE"
                            : fn->effect == "deferred" ? "WAKA_EFFECT_DEFERRED"
                            : "WAKA_EFFECT_SUSPENDS";
        thunks << "    { " << jsonQuote(qname) << ", " << jsonQuote(fn->cSymbol) << ", "
               << effEnum << ", " << fn->params.size() << "u, &waka_thunk_" << sanitizeIdent(qname)
               << ", " << (fn->undo.empty() ? "NULL" : ("&" + fn->undo)) << " },\n";
    }
    thunks << "};\n\n"
           << "const WakaBindFnDesc* waka_bind_" << rootC << "_descriptors(size_t* out_count) {\n"
           << "    if (out_count) *out_count = sizeof(waka_bind_" << rootC << "_table) / sizeof(waka_bind_" << rootC << "_table[0]);\n"
           << "    return waka_bind_" << rootC << "_table;\n"
           << "}\n";

    // Optional record bridge: native layout descriptors are generated beside
    // thunks, so the runtime never guesses a struct from a table's shape.
    for (const auto& [tname, td] : customTypes) {
        if (td->kind != "struct") continue;
        thunks << "static const WakaBindRecordField waka_fields_" << tname << "[] = {\n";
        for (const auto& field : td->fields)
            thunks << "    {" << jsonQuote(field.name) << ", " << jsonQuote(field.type)
                   << ", offsetof(" << td->cType << ", " << field.name << "), sizeof((("
                   << td->cType << "*)0)->" << field.name << ")},\n";
        thunks << "};\n";
    }
    thunks << "static const WakaBindRecordDesc waka_records_" << rootC << "[] = {\n";
    for (const auto& [tname, td] : customTypes) {
        if (td->kind != "struct") continue;
        thunks << "    {" << typeIds.at(tname) << "u, " << jsonQuote(tname) << ", sizeof(" << td->cType
               << "), waka_fields_" << tname << ", " << td->fields.size() << "u},\n";
    }
    // Sentinel keeps empty IDL catalogs valid ISO C99.
    thunks << "    {0u, NULL, 0u, NULL, 0u}\n};\n"
           << "const WakaBindRecordDesc* waka_bind_" << rootC << "_records(size_t* count) {\n"
           << "    *count = sizeof(waka_records_" << rootC << ") / sizeof(waka_records_" << rootC << "[0]) - 1u;\n"
           << "    return waka_records_" << rootC << ";\n}\n";
    thunks << "static const WakaBindRecordArg waka_record_args_" << rootC << "[] = {\n";
    for (const auto& [qname, fn] : allFns)
        for (size_t i = 0; i < fn->params.size(); ++i) {
            auto it = customTypes.find(fn->params[i].type);
            if (it != customTypes.end() && it->second->kind == "struct")
                thunks << "    {" << jsonQuote(qname) << ", " << i << "u, " << typeIds.at(it->first) << "u},\n";
        }
    thunks << "    {NULL, 0u, 0u}\n};\n"
           << "const WakaBindRecordArg* waka_bind_" << rootC << "_record_args(size_t* count) {\n"
           << "    *count = sizeof(waka_record_args_" << rootC << ") / sizeof(waka_record_args_" << rootC << "[0]) - 1u;\n"
           << "    return waka_record_args_" << rootC << ";\n}\n";

    // 2. Emit C99 header conformance translation unit
    std::ostringstream conf;
    conf << "/* Generated by fude bind (Waka IDL v1) — C header conformance TU. */\n"
         << "#include <stddef.h>\n#include <stdint.h>\n#include \"waka/bind_rt.h\"\n";
    for (const auto& h : allHeaders) conf << "#include \"" << h << "\"\n";
    conf << "\n";

    for (const auto& [tname, td] : customTypes) {
        if (td->kind == "struct") {
            conf << "static void waka_conform_type_" << tname << "(const " << td->cType << "* p) {\n"
                 << "    (void)p;\n";
            for (size_t fi = 0; fi < td->fields.size(); ++fi) {
                std::string fct = cTypeOf(td->fields[fi].type, customTypes);
                conf << "    const " << fct << "* f_" << fi << " = &p->" << td->fields[fi].name << "; (void)f_" << fi << ";\n";
            }
            conf << "}\n";
        } else if (td->kind == "handle") {
            conf << "_Static_assert(sizeof(" << td->cType << ") <= sizeof(uint64_t), \"Handle type exceeds 64 bits\");\n";
        } else {
            conf << "typedef " << td->cType << " waka_conform_opaque_" << tname << ";\n";
        }
    }
    conf << "\n";

    for (const auto& entry : allFns) {
        const std::string& qname = entry.first;
        const FnDecl* fn = entry.second;
        std::string id = sanitizeIdent(qname);
        conf << "static WakaBindStatus (*const waka_conform_fn_" << id << ")(void*";
        for (const auto& p : fn->params) conf << ", " << cParamTypeOf(p, customTypes);
        if (fn->effect == "suspends") {
            conf << ", WakaWait*";
        } else if (!fn->returnType.empty()) {
            conf << ", " << cTypeOf(fn->returnType, customTypes) << "*";
            if (fn->returnOptional) conf << ", int*";
        }
        conf << ") = &" << fn->cSymbol << ";\n";
        if (!fn->undo.empty())
            conf << "static WakaBindUndoFn const waka_conform_undo_" << id << " = &" << fn->undo << ";\n";
    }
    conf << "\nint waka_bind_" << rootC << "_conformance_anchor(void) {\n"
         << "    uintptr_t acc = 0;\n";
    for (const auto& [tname, td] : customTypes)
        if (td->kind == "struct") conf << "    acc ^= (uintptr_t)&waka_conform_type_" << tname << ";\n";
    for (const auto& entry : allFns) {
        const std::string& qname = entry.first;
        const FnDecl* fn = entry.second;
        std::string id = sanitizeIdent(qname);
        conf << "    acc ^= (uintptr_t)waka_conform_fn_" << id << ";\n";
        if (!fn->undo.empty()) conf << "    acc ^= (uintptr_t)waka_conform_undo_" << id << ";\n";
    }
    conf << "    return acc != 0;\n}\n";

    // 3. Emit `.digest.waka`
    std::ostringstream dig;
    dig << "-- Generated by fude bind (Waka IDL v1). Do not edit by hand.\n";
    for (const auto& bt : usedBuiltins) {
        if (bt == "vec2") dig << "export type vec2 = { x: number, y: number }\n";
        else if (bt == "vec3") dig << "export type vec3 = { x: number, y: number, z: number }\n";
        else if (bt == "vec4") dig << "export type vec4 = { x: number, y: number, z: number, w: number }\n";
        else if (bt == "quat") dig << "export type quat = { x: number, y: number, z: number, w: number }\n";
        else if (bt == "Entity") dig << "export type Entity = { __entity: number }\n";
        else if (bt == "EntityRef") dig << "export type EntityRef = { guid_lo: number, guid_hi: number }\n";
        else if (bt == "Guid") dig << "export type Guid = { guid_lo: number, guid_hi: number }\n";
        else if (isAssetBuiltin(bt)) {
            if (bt == "AssetRef") {
                dig << "export type AssetRef = { guid: string, guid_lo: number, guid_hi: number, kind: string }\n";
            } else {
                std::string lower = bt;
                for (char& ch : lower) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                dig << "export type " << bt << " = { guid: string, guid_lo: number, guid_hi: number, kind: " << jsonQuote(lower) << " }\n";
            }
        }
    }
    for (const auto& [tname, td] : customTypes) {
        if (td->kind == "struct") {
            dig << "export type " << tname << " = { ";
            for (size_t i = 0; i < td->fields.size(); ++i) {
                if (i) dig << ", ";
                dig << td->fields[i].name << ": " << luauTypeOf(td->fields[i].type);
            }
            dig << " }\n";
        } else {
            dig << "export type " << tname << " = { __handle: " << jsonQuote(tname) << " }\n";
        }
    }
    dig << "\n";

    NsNode rootNode;
    for (const auto& entry : allFns) {
        const std::string& qname = entry.first;
        const FnDecl* fn = entry.second;
        std::string flatSym = "_bind_" + sanitizeIdent(qname);
        if (fn->effect == "write" || fn->effect == "deferred") dig << "@transacts\n";
        else if (fn->effect == "suspends") dig << "@suspends\n";
        dig << "declare function " << flatSym << "(";
        for (size_t i = 0; i < fn->params.size(); ++i) {
            if (i) dig << ", ";
            dig << fn->params[i].name << ": " << luauTypeOf(fn->params[i].type) << (fn->params[i].optional ? "?" : "");
        }
        dig << "): ";
        if (fn->returnType.empty()) dig << "()\n";
        else dig << luauTypeOf(fn->returnType) << (fn->returnOptional ? "?" : "") << "\n";

        // Insert into nested namespace tree below rootNs
        NsNode* cur = &rootNode;
        std::string rest = qname.size() > rootNs.size() + 1 ? qname.substr(rootNs.size() + 1) : fn->name;
        size_t pos = 0;
        while (true) {
            size_t dot = rest.find('.', pos);
            if (dot == std::string::npos) {
                cur->funcs[rest.substr(pos)] = flatSym;
                break;
            }
            std::string seg = rest.substr(pos, dot - pos);
            auto& child = cur->children[seg];
            if (!child) child = std::make_unique<NsNode>();
            cur = child.get();
            pos = dot + 1;
        }
    }
    dig << "\nreturn ";
    emitNsTable(dig, rootNode, 0);
    dig << "\n";

    std::string thunksStr = thunks.str();
    std::string confStr = conf.str();
    std::string digStr = dig.str();

    // 4. Emit A0.3 Symbol Index JSON
    struct SymEntry { std::string qname, json; };
    std::vector<SymEntry> entries;
    for (const auto& [tname, td] : customTypes) {
        std::string qn = td->moduleName + "." + tname;
        std::string j = "{\"qualified_name\":" + jsonQuote(qn) +
                        ",\"kind\":\"type\",\"type_kind\":" + jsonQuote(td->kind) +
                        ",\"waka_signature\":" + jsonQuote("type " + tname) +
                        ",\"effect\":\"none\",\"stability\":" + jsonQuote(td->stability) +
                        ",\"doc\":" + jsonQuote(td->doc) +
                        ",\"origin\":{\"file\":" + jsonQuote(td->file) +
                        ",\"line\":" + std::to_string(td->line + 1) +
                        ",\"c_symbol\":" + jsonQuote(td->cType) +
                        ",\"header\":" + jsonQuote(td->header) + "},\"fields\":[";
        for (size_t i = 0; i < td->fields.size(); ++i) {
            if (i) j += ',';
            j += "{\"name\":" + jsonQuote(td->fields[i].name) +
                 ",\"type\":" + jsonQuote(td->fields[i].type) +
                 ",\"c_type\":" + jsonQuote(cTypeOf(td->fields[i].type, customTypes)) + "}";
        }
        j += "]}";
        entries.push_back({qn, std::move(j)});
    }
    for (const auto& entry : allFns) {
        const std::string& qname = entry.first;
        const FnDecl* fn = entry.second;
        std::string j = "{\"qualified_name\":" + jsonQuote(qname) +
                        ",\"kind\":\"function\",\"waka_signature\":" + jsonQuote(fn->wakaSig) +
                        ",\"effect\":" + jsonQuote(fn->effect) +
                        ",\"stability\":" + jsonQuote(fn->stability) +
                        ",\"doc\":" + jsonQuote(fn->doc);
        if (!fn->undo.empty()) j += ",\"undo\":" + jsonQuote(fn->undo);
        if (!fn->capability.empty()) j += ",\"capability\":" + jsonQuote(fn->capability);
        j += ",\"origin\":{\"file\":" + jsonQuote(fn->file) +
             ",\"line\":" + std::to_string(fn->line + 1) +
             ",\"c_symbol\":" + jsonQuote(fn->cSymbol) +
             ",\"header\":" + jsonQuote(fn->header) + "},\"parameters\":[";
        for (size_t i = 0; i < fn->params.size(); ++i) {
            if (i) j += ',';
            j += "{\"name\":" + jsonQuote(fn->params[i].name) +
                 ",\"type\":" + jsonQuote(fn->params[i].type) +
                 ",\"nullable\":" + (fn->params[i].optional ? "true" : "false") + "}";
        }
        j += "],\"returns\":{\"type\":" + jsonQuote(fn->returnType.empty() ? "void" : fn->returnType) +
             ",\"nullable\":" + (fn->returnOptional ? "true" : "false") + "}";
        for (const auto& mod : modules) {
            if (mod.name == fn->moduleName) {
                j += ",\"module_version\":" + std::to_string(mod.apiVersion);
                break;
            }
        }
        j += ",\"c_return_type\":\"WakaBindStatus\",\"c_parameters\":[{\"name\":\"host\",\"type\":\"void*\"}";
        for (const auto& p : fn->params)
            j += ",{\"name\":" + jsonQuote(p.name) + ",\"type\":" + jsonQuote(cParamTypeOf(p, customTypes)) + "}";
        if (fn->effect == "suspends")
            j += ",{\"name\":\"out_wait\",\"type\":\"WakaWait*\"}";
        else if (!fn->returnType.empty()) {
            j += ",{\"name\":\"out_val\",\"type\":" + jsonQuote(cTypeOf(fn->returnType, customTypes) + "*") + "}";
            if (fn->returnOptional) j += ",{\"name\":\"out_present\",\"type\":\"int*\"}";
        }
        j += "]}";
        entries.push_back({qname, std::move(j)});
    }
    std::sort(entries.begin(), entries.end(), [](const SymEntry& a, const SymEntry& b) { return a.qname < b.qname; });
    std::string entriesArr = "[";
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i) entriesArr += ',';
        entriesArr += entries[i].json;
    }
    entriesArr += "]";
    std::string symsJson = "{\"schema_version\":1,\"root_namespace\":" + jsonQuote(rootNs) +
                           ",\"digest_sha256\":" + jsonQuote(sha256Hex(digStr)) +
                           ",\"entries_sha256\":" + jsonQuote(sha256Hex(entriesArr)) +
                           ",\"entries\":" + entriesArr + "}";

    output->thunks_c = dupString(thunksStr, &output->thunks_c_size);
    output->conformance_c = dupString(confStr, &output->conformance_c_size);
    output->digest_waka = dupString(digStr, &output->digest_waka_size);
    output->symbols_json = dupString(symsJson, &output->symbols_json_size);
    return 0;
}

} // namespace

extern "C" WAKA_API int waka_bind_generate(
    const WakaBindInput* inputs,
    size_t input_count,
    WakaBindOutput* output,
    WakaDiagnostic* diagnostic)
{
    if (output) *output = {};
    if (!inputs || input_count == 0 || !output)
        return waka::diagnostic(diagnostic, 2, "Invalid waka_bind_generate arguments");
    return waka::guard(diagnostic, [&]() -> int {
        int status = generateImpl(inputs, input_count, output);
        if (status != 0 && status != 1) waka_bind_output_free(output);
        return waka::diagnostic(diagnostic, status, status == 2 ? "Invalid input entry" : "");
    });
}

extern "C" WAKA_API void waka_bind_output_free(WakaBindOutput* output) {
    if (!output) return;
    std::free(output->thunks_c);
    std::free(output->conformance_c);
    std::free(output->digest_waka);
    std::free(output->symbols_json);
    std::free(output->diagnostics_json);
    *output = {};
}
