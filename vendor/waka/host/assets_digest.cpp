/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/waka_assets.h"
#include "waka/container.h"
#include "guard.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct AssetTypeMeta {
    const char* luau_type;
    const char* kind_tag;
};

const AssetTypeMeta* lookup_type_meta(WakaAssetType t) {
    static const AssetTypeMeta kTable[16] = {
        { "Blob",      "blob" },
        { "Shader",    "shader" },
        { "Texture",   "texture" },
        { "Mesh",      "mesh" },
        { "Audio",     "audio" },
        { "Scene",     "scene" },
        { "Subpack",   "subpack" },
        { "AudioBank", "audio_bank" },
        { "Schema",    "schema" },
        { "TexStore",  "texstore" },
        { "Collider",  "collider" },
        { "Material",  "material" },
        { "Ibl",       "ibl" },
        { "Volume",    "volume" },
        { "Probe",     "probe" },
        { "Script",    "script" },
    };
    unsigned idx = static_cast<unsigned>(t);
    return idx < 16u ? &kTable[idx] : nullptr;
}

bool is_keyword(const std::string& s) {
    static const std::set<std::string> kw = {
        "and", "break", "do", "else", "elseif", "end", "false", "for",
        "function", "if", "in", "local", "nil", "not", "or", "repeat",
        "return", "then", "true", "until", "while", "type", "export",
        "component", "var", "defer", "try", "sync", "race", "rush", "branch"
    };
    return kw.count(s) > 0;
}

std::string sanitize_ident(const std::string& raw, bool strip_ext) {
    std::string s = raw;
    if (strip_ext) {
        size_t dot = s.rfind('.');
        if (dot != std::string::npos && dot > 0) s.resize(dot);
    }
    std::string out;
    out.reserve(s.size() + 1);
    for (unsigned char ch : s) {
        if (std::isalnum(ch) || ch == '_') out.push_back(static_cast<char>(ch));
        else out.push_back('_');
    }
    if (out.empty() || std::isdigit(static_cast<unsigned char>(out[0])) || is_keyword(out))
        out.insert(out.begin(), '_');
    return out;
}

bool split_vpath(const char* raw, std::vector<std::string>& out_segments, std::string& out_norm) {
    out_segments.clear();
    out_norm.clear();
    if (!raw || !raw[0]) return false;
    std::string cur;
    std::vector<std::string> parts;
    for (const char* p = raw; ; ++p) {
        char ch = *p;
        if (ch == '/' || ch == '\\' || ch == '\0') {
            if (!cur.empty()) {
                if (cur == "..") return false;
                if (cur != ".") parts.push_back(cur);
                cur.clear();
            }
            if (ch == '\0') break;
        } else {
            cur.push_back(ch);
        }
    }
    if (parts.empty()) return false;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out_norm.push_back('/');
        out_norm += parts[i];
        bool is_leaf = (i + 1 == parts.size());
        out_segments.push_back(sanitize_ident(parts[i], is_leaf));
    }
    return true;
}

std::string join_dots(const std::vector<std::string>& segs) {
    std::string r;
    for (size_t i = 0; i < segs.size(); ++i) {
        if (i) r.push_back('.');
        r += segs[i];
    }
    return r;
}

std::string format_guid_hex(uint64_t hi, uint64_t lo) {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%016llx-%016llx",
                  static_cast<unsigned long long>(hi),
                  static_cast<unsigned long long>(lo));
    return buf;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char ch : s) {
        if (ch == '"') out += "\\\"";
        else if (ch == '\\') out += "\\\\";
        else if (ch == '\n') out += "\\n";
        else if (ch == '\r') out += "\\r";
        else if (ch == '\t') out += "\\t";
        else if (ch < 0x20) {
            char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", ch); out += b;
        } else out.push_back(static_cast<char>(ch));
    }
    return out;
}

struct DiagItem {
    std::string code;
    std::string path;
    std::string message;
};

struct LeafAsset {
    std::string vpath;
    std::string dot_path;
    WakaAssetType type = WAKA_ASSET_BLOB;
    uint64_t guid_lo = 0;
    uint64_t guid_hi = 0;
    bool deprecated = false;
    std::string moved_to;
    std::string local_var;
};

struct TreeNode {
    bool is_leaf = false;
    LeafAsset leaf;
    std::map<std::string, TreeNode> children;
};

bool insert_leaf(TreeNode& root, const std::vector<std::string>& segs, const LeafAsset& leaf,
                 std::vector<DiagItem>& diags) {
    TreeNode* cur = &root;
    for (size_t i = 0; i < segs.size(); ++i) {
        bool last = (i + 1 == segs.size());
        auto it = cur->children.find(segs[i]);
        if (it == cur->children.end()) {
            TreeNode node;
            if (last) {
                node.is_leaf = true;
                node.leaf = leaf;
            }
            cur = &cur->children.emplace(segs[i], std::move(node)).first->second;
        } else {
            if (last || it->second.is_leaf) {
                diags.push_back({ "W5102", leaf.vpath,
                    "Asset namespace collision at 'assets." + leaf.dot_path + "'" });
                return false;
            }
            cur = &it->second;
        }
    }
    return true;
}

void collect_leaves(TreeNode& node, std::vector<LeafAsset*>& out) {
    if (node.is_leaf) {
        out.push_back(&node.leaf);
        return;
    }
    for (auto& kv : node.children) collect_leaves(kv.second, out);
}

void emit_tree(const TreeNode& node, int indent, std::ostringstream& os) {
    std::string pad(static_cast<size_t>(indent) * 4u, ' ');
    for (const auto& kv : node.children) {
        if (kv.second.is_leaf) {
            if (kv.second.leaf.deprecated) {
                os << pad << "-- @deprecated moved to assets." << kv.second.leaf.moved_to << "\n";
            }
            os << pad << kv.first << " = " << kv.second.leaf.local_var << ",\n";
        } else {
            os << pad << kv.first << " = {\n";
            emit_tree(kv.second, indent + 1, os);
            os << pad << "},\n";
        }
    }
}

char* dup_str(const std::string& s, size_t* out_size) {
    char* p = static_cast<char*>(std::malloc(s.size() + 1u));
    if (!p) throw std::bad_alloc();
    std::memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    *out_size = s.size();
    return p;
}

std::string build_diag_json(const std::vector<DiagItem>& diags) {
    std::ostringstream os;
    os << "{\"schema_version\":1,\"diagnostics\":[";
    for (size_t i = 0; i < diags.size(); ++i) {
        if (i) os << ",";
        os << "{\"code\":\"" << json_escape(diags[i].code)
           << "\",\"rule\":\"W-S8.3-1\",\"severity\":\"error\""
           << ",\"path\":\"" << json_escape(diags[i].path)
           << "\",\"message\":\"" << json_escape(diags[i].message) << "\"}";
    }
    os << "]}";
    return os.str();
}

} // namespace

int waka_assets_generate_digest(
    const WakaAssetEntry* entries,
    size_t entry_count,
    WakaAssetsOutput* output,
    WakaDiagnostic* diagnostic)
{
    if (!output || (entry_count > 0 && !entries))
        return waka::diagnostic(diagnostic, 2, "Invalid assets digest request");
    std::memset(output, 0, sizeof(*output));
    return waka::guard(diagnostic, [&]() -> int {
        std::vector<DiagItem> diags;
        TreeNode root;

        struct Normalized {
            std::string norm_path;
            std::vector<std::string> segs;
            std::string dot_path;
            WakaAssetType type;
            uint64_t guid_lo;
            uint64_t guid_hi;
            bool has_alias;
            std::string norm_alias;
            std::vector<std::string> alias_segs;
            std::string alias_dot;
        };

        std::vector<Normalized> norm;
        norm.reserve(entry_count);
        for (size_t i = 0; i < entry_count; ++i) {
            const WakaAssetEntry& e = entries[i];
            if (!lookup_type_meta(e.asset_type)) {
                diags.push_back({ "W5101", e.virtual_path ? e.virtual_path : "",
                    "Invalid WakaAssetType enum value" });
                continue;
            }
            Normalized n{};
            n.type = e.asset_type;
            n.guid_lo = e.guid_lo;
            n.guid_hi = e.guid_hi;
            if (!split_vpath(e.virtual_path, n.segs, n.norm_path)) {
                diags.push_back({ "W5101", e.virtual_path ? e.virtual_path : "",
                    "Invalid or escaping asset virtual path" });
                continue;
            }
            n.dot_path = join_dots(n.segs);
            if (e.deprecated_alias && e.deprecated_alias[0]) {
                if (!split_vpath(e.deprecated_alias, n.alias_segs, n.norm_alias)) {
                    diags.push_back({ "W5101", e.deprecated_alias,
                        "Invalid deprecated alias virtual path" });
                    continue;
                }
                n.alias_dot = join_dots(n.alias_segs);
                n.has_alias = (n.alias_dot != n.dot_path);
            }
            norm.push_back(std::move(n));
        }

        // Canonical sort by dot_path (then guid) so input order never affects output.
        std::sort(norm.begin(), norm.end(), [](const Normalized& a, const Normalized& b) {
            if (a.dot_path != b.dot_path) return a.dot_path < b.dot_path;
            if (a.guid_hi != b.guid_hi) return a.guid_hi < b.guid_hi;
            return a.guid_lo < b.guid_lo;
        });

        // Duplicate non-zero GUID check across primary entries.
        std::map<std::pair<uint64_t, uint64_t>, std::string> seen_guids;
        for (const auto& n : norm) {
            if (n.guid_hi != 0u || n.guid_lo != 0u) {
                auto key = std::make_pair(n.guid_hi, n.guid_lo);
                auto it = seen_guids.find(key);
                if (it != seen_guids.end()) {
                    diags.push_back({ "W5103", n.norm_path,
                        "Duplicate asset GUID shared with '" + it->second + "'" });
                } else {
                    seen_guids.emplace(key, n.norm_path);
                }
            }
            LeafAsset leaf{};
            leaf.vpath = n.norm_path;
            leaf.dot_path = n.dot_path;
            leaf.type = n.type;
            leaf.guid_lo = n.guid_lo;
            leaf.guid_hi = n.guid_hi;
            leaf.deprecated = false;
            insert_leaf(root, n.segs, leaf, diags);
        }

        // Insert deprecated aliases after primary entries so collisions surface clearly.
        for (const auto& n : norm) {
            if (!n.has_alias) continue;
            LeafAsset alias{};
            alias.vpath = n.norm_alias;
            alias.dot_path = n.alias_dot;
            alias.type = n.type;
            alias.guid_lo = n.guid_lo;
            alias.guid_hi = n.guid_hi;
            alias.deprecated = true;
            alias.moved_to = n.dot_path;
            insert_leaf(root, n.alias_segs, alias, diags);
        }

        std::string diag_str = build_diag_json(diags);
        output->diagnostics_json = dup_str(diag_str, &output->diagnostics_json_size);
        if (!diags.empty())
            return waka::diagnostic(diagnostic, 1, diags[0].message.c_str());

        std::vector<LeafAsset*> leaves;
        collect_leaves(root, leaves);
        for (size_t i = 0; i < leaves.size(); ++i)
            leaves[i]->local_var = "_a" + std::to_string(i);

        std::ostringstream digest;
        digest << "-- Generated by fude assets (Waka W5 asset digest). Do not edit or check in.\n";
        digest << "export type AssetRef = { read guid: string, read guid_lo: number, read guid_hi: number, read kind: string }\n";
        for (unsigned t = 0; t < 16u; ++t) {
            const AssetTypeMeta* m = lookup_type_meta(static_cast<WakaAssetType>(t));
            digest << "export type " << m->luau_type
                   << " = { read guid: string, read guid_lo: number, read guid_hi: number, read kind: \"" << m->kind_tag << "\" }\n";
        }
        digest << "\n";

        constexpr uint64_t kMaxExactDouble = (UINT64_C(1) << 53) - 1u;
        for (const LeafAsset* l : leaves) {
            const AssetTypeMeta* m = lookup_type_meta(l->type);
            std::string gstr = format_guid_hex(l->guid_hi, l->guid_lo);
            uint64_t lo_safe = l->guid_lo & kMaxExactDouble;
            uint64_t hi_safe = l->guid_hi & kMaxExactDouble;
            digest << "local " << l->local_var << ": " << m->luau_type
                   << " = { guid = \"" << gstr << "\", guid_lo = " << lo_safe
                   << ", guid_hi = " << hi_safe << ", kind = \"" << m->kind_tag << "\" }\n";
        }
        digest << "\nreturn {\n";
        emit_tree(root, 1, digest);
        digest << "}\n";

        std::string digest_str = digest.str();
        waka_sha256(digest_str.data(), digest_str.size(), output->digest_sha256);

        // Deterministic JSON asset index
        std::ostringstream idx;
        char sha_hex[65];
        for (int i = 0; i < 32; ++i) std::snprintf(sha_hex + 2 * i, 3, "%02x", output->digest_sha256[i]);
        sha_hex[64] = '\0';
        idx << "{\"schema_version\":1,\"digest_sha256\":\"" << sha_hex << "\",\"entries\":[";
        for (size_t i = 0; i < leaves.size(); ++i) {
            const LeafAsset* l = leaves[i];
            const AssetTypeMeta* m = lookup_type_meta(l->type);
            if (i) idx << ",";
            idx << "{\"symbol\":\"assets." << json_escape(l->dot_path)
                << "\",\"vpath\":\"" << json_escape(l->vpath)
                << "\",\"asset_type\":" << static_cast<unsigned>(l->type)
                << ",\"kind\":\"" << m->kind_tag
                << "\",\"luau_type\":\"" << m->luau_type
                << "\",\"guid\":\"" << format_guid_hex(l->guid_hi, l->guid_lo)
                << "\",\"deprecated\":" << (l->deprecated ? "true" : "false");
            if (l->deprecated) idx << ",\"moved_to\":\"assets." << json_escape(l->moved_to) << "\"";
            idx << "}";
        }
        idx << "]}";
        std::string idx_str = idx.str();

        output->digest_waka = dup_str(digest_str, &output->digest_waka_size);
        output->index_json = dup_str(idx_str, &output->index_json_size);
        return waka::diagnostic(diagnostic, 0, "");
    });
}

void waka_assets_output_free(WakaAssetsOutput* output) {
    if (!output) return;
    std::free(output->digest_waka);
    std::free(output->index_json);
    std::free(output->diagnostics_json);
    std::memset(output, 0, sizeof(*output));
}
