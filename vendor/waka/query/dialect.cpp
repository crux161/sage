/* SPDX-License-Identifier: Apache-2.0 */
#include "dialect.h"
#include "waka/container.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <set>
#include <sstream>
#include <tuple>
namespace waka::dialect {
namespace {
using namespace Luau;
constexpr unsigned Write = 1, Suspend = 2, Fail = 4;

std::string quoted(const std::string& s) {
    std::string r = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') r += '\\';
        if (c < 32) {
            const char* h = "0123456789abcdef";
            r += "\\u00"; r += h[c >> 4]; r += h[c & 15];
        } else r += char(c);
    }
    return r + '"';
}
std::string sha256Hex(const std::string& s) {
    unsigned char d[32]; waka_sha256(s.data(), s.size(), d);
    std::string out; out.reserve(64);
    for (unsigned char c : d) { out += "0123456789abcdef"[c >> 4]; out += "0123456789abcdef"[c & 15]; }
    return out;
}
std::string jsonNumber(double v) {
    if (v == 0.0) return "0";
    std::ostringstream os;
    os << std::setprecision(15) << v;
    return os.str();
}
/* W7: byte offset of a 0-based line/column position within source text. */
size_t lineColOffset(const std::string& src, Position p) {
    size_t off = 0; unsigned line = 0;
    while (line < p.line && off < src.size()) {
        size_t nl = src.find('\n', off);
        if (nl == std::string::npos) return src.size();
        off = nl + 1; ++line;
    }
    return std::min(off + (size_t)p.column, src.size());
}
/* W7: content fingerprint of a function's source span (body + signature). */
std::string spanHash(const std::string* src, Location loc) {
    if (!src) return sha256Hex("");
    size_t b = lineColOffset(*src, loc.begin), e = lineColOffset(*src, loc.end);
    if (e < b) e = b;
    return sha256Hex(src->substr(b, e - b));
}
std::string posJson(Position p) {
    return "{\"line\":" + std::to_string(p.line) + ",\"column\":" + std::to_string(p.column) + "}";
}
std::string displayName(AstExpr* e) {
    if (auto* l = e->as<AstExprLocal>()) return l->local->name.value;
    if (auto* g = e->as<AstExprGlobal>()) return g->name.value;
    if (auto* i = e->as<AstExprIndexName>()) {
        auto root = displayName(i->expr);
        return root.empty() ? root : root + "." + i->index.value;
    }
    return {};
}
std::string globalName(AstExpr* e) {
    if (auto* g = e->as<AstExprGlobal>()) return g->name.value;
    if (auto* i = e->as<AstExprIndexName>()) {
        auto root = globalName(i->expr);
        return root.empty() ? root : root + "." + i->index.value;
    }
    return {};
}
template<class Node> unsigned effects(Node* f) {
    unsigned bits = 0;
    for (auto* a : f->attributes) {
        if (a->name == "transacts") bits |= Write;
        else if (a->name == "decides") bits |= Write | Fail;
        else if (a->name == "suspends") bits |= Write | Suspend;
    }
    return bits;
}
bool transactional(AstExprFunction* f) {
    for (auto* a : f->attributes)
        if (a->name == "transacts" || a->name == "decides") return true;
    return false;
}
bool extractNumber(AstExpr* e, double& out) {
    if (auto* n = e->as<AstExprConstantNumber>()) { out = n->value; return std::isfinite(out); }
    if (auto* u = e->as<AstExprUnary>()) {
        if (auto* n = u->expr->as<AstExprConstantNumber>()) {
            if (u->op == AstExprUnary::Op::Minus) { out = -n->value; return std::isfinite(out); }
        }
    }
    return false;
}
std::string defaultJson(AstExpr* e) {
    if (e->is<AstExprConstantNil>()) return "null";
    if (auto* b = e->as<AstExprConstantBool>()) return b->value ? "true" : "false";
    double num = 0;
    if (extractNumber(e, num)) return jsonNumber(num);
    if (auto* s = e->as<AstExprConstantString>()) return quoted(std::string(s->value.data, s->value.size));
    return "{\"expr\":true}";
}
std::string typeText(AstType* t) {
    if (!t) return "";
    if (auto* g = t->as<AstTypeGroup>()) return "(" + typeText(g->type) + ")";
    if (t->is<AstTypeOptional>()) return "nil";
    if (auto* r = t->as<AstTypeReference>()) {
        std::string s = r->prefix ? (std::string(r->prefix->value) + "." + r->name.value) : std::string(r->name.value);
        return s;
    }
    if (auto* u = t->as<AstTypeUnion>()) {
        if (u->types.size == 2 && u->types.data[1]->is<AstTypeOptional>())
            return typeText(u->types.data[0]) + "?";
        std::string s;
        for (size_t i = 0; i < u->types.size; ++i) {
            if (i) s += " | ";
            s += typeText(u->types.data[i]);
        }
        return s;
    }
    if (auto* s = t->as<AstTypeSingletonString>()) return quoted(std::string(s->value.data, s->value.size));
    if (auto* b = t->as<AstTypeSingletonBool>()) return b->value ? "true" : "false";
    return "<complex>";
}

struct Value { AstExpr* expression; std::string module; };
using Values = std::vector<Value>;

struct ReturnValues : AstVisitor {
    Values output; std::string module;
    explicit ReturnValues(std::string m) : module(std::move(m)) {}
    bool visit(AstExprFunction*) override { return false; }
    bool visit(AstStatReturn* n) override {
        if (!n->list.size) return false;
        AstExpr* e = n->list.data[0];
        if (auto* call = e->as<AstExprCall>()) {
            std::string gn = globalName(call->func);
            if (gn == "__waka_scope_run" && call->args.size) {
                if (auto* fn = call->args.data[0]->as<AstExprFunction>()) {
                    fn->body->visit(this);
                    return false;
                }
            }
            while (auto* c = e->as<AstExprCall>()) {
                if (globalName(c->func) == "__waka_scope_exit") {
                    if (c->args.size >= 2) { e = c->args.data[1]; continue; }
                    return false;
                }
                break;
            }
        }
        output.push_back({e, module});
        return false;
    }
};

struct FieldMeta {
    std::string name, schemaType, sourceType, defaultValue;
    Location location;
    bool isVar = false, nullable = false, editable = false, readonly = false;
    bool hasRange = false, hasStep = false;
    double rangeMin = 0, rangeMax = 0, step = 0;
    std::string units, tooltip, category, color, assetFilter;
    std::vector<std::string> enumChoices;
};
struct ComponentInfo {
    std::string module, name;
    Location location;
    AstExprTable* table = nullptr;
    AstExpr* baseExpr = nullptr;
    Location baseLocation{};
    const ComponentInfo* baseComp = nullptr;
    std::string baseName;
    std::vector<std::string> ancestors;
    std::vector<FieldMeta> fields;
    std::map<std::string, size_t> fieldIndex;
};
struct Mapping {
    std::string kind, runtime, name;
    Location location;
    size_t arms = 0;
};

struct Engine;
struct Index : AstVisitor {
    Engine& e; std::string module; AstExprFunction* owner = nullptr;
    Index(Engine& e, std::string m) : e(e), module(std::move(m)) {}
    bool visit(AstStatLocal*) override;
    bool visit(AstStatLocalFunction*) override;
    bool visit(AstStatFunction*) override;
    bool visit(AstStatAssign*) override;
    bool visit(AstStatTypeAlias*) override;
    bool visit(AstExprFunction*) override;
    bool visit(AstStatDeclareFunction*) override;
    bool visit(AstStatDeclareGlobal*) override;
    bool visit(AstExprTable*) override;
    bool visit(AstExprCall*) override;
    bool visit(AstType*) override { return false; }
};

struct Engine {
    std::map<std::string, Result> results;
    std::map<std::string, AstStatBlock*> modules;
    std::set<std::string> packageModules;
    std::map<AstLocal*, Values> locals;
    std::map<std::pair<std::string, std::string>, Values> globals;
    std::map<AstExprFunction*, std::pair<std::string, std::string>> functions;
    std::map<std::pair<std::string, std::string>, unsigned> declarations;
    std::map<std::pair<std::string, std::string>, AstStatDeclareFunction*> declaredFuncs;
    std::map<std::pair<std::string, std::string>, AstType*> declaredGlobals;
    std::map<std::pair<std::string, std::string>, AstType*> typeAliases;
    std::map<std::pair<std::string, std::string>, std::string> requireBindings;
    struct Signature { std::string module, name; Location location; unsigned bits; };
    std::vector<Signature> signatures;
    struct Field { Value base; std::string key; Value value; };
    std::vector<Field> fields;
    std::map<AstExprTable*, AstExprFunction*> owners;
    std::map<AstLocal*, AstExprFunction*> localOwners;
    std::set<AstExprGlobal*> generated;
    std::set<AstExprTable*> escaped;
    std::set<std::pair<AstExprFunction*, bool>> checked;
    std::map<std::string, std::vector<ComponentInfo>> moduleComponents;
    std::map<AstExprTable*, const ComponentInfo*> componentTables;
    std::map<std::string, std::vector<Mapping>> moduleMappings;
    size_t work = 0; bool limited = false;
    Resolver resolve;
    explicit Engine(Resolver r) : resolve(std::move(r)) {}

    void error(const std::string& module, const char* code, const char* rule, Location location, const char* message, const char* note = "") {
        auto& issues = results[module].issues;
        for (const auto& i : issues) if (i.code == code && i.location == location) return;
        issues.push_back({code, rule, message, note, location});
    }
    std::string key(AstExpr* x) {
        if (auto* n = x->as<AstExprIndexName>()) return n->index.value;
        if (auto* n = x->as<AstExprIndexExpr>()) {
            if (auto* s = n->index->as<AstExprConstantString>()) return std::string(s->value.data, s->value.size);
            if (auto* i = n->index->as<AstExprConstantNumber>()) return "#" + std::to_string(i->value);
            return "*";
        }
        return {};
    }
    AstExpr* base(AstExpr* x) {
        if (auto* n = x->as<AstExprIndexName>()) return n->expr;
        if (auto* n = x->as<AstExprIndexExpr>()) return n->expr;
        return nullptr;
    }
    void bind(AstExpr* lhs, Value rhs) {
        if (auto* n = lhs->as<AstExprLocal>()) locals[n->local].push_back(rhs);
        else if (auto* n = lhs->as<AstExprGlobal>()) globals[{rhs.module, n->name.value}].push_back(rhs);
        else if (auto* object = base(lhs)) fields.push_back({{object, rhs.module}, key(lhs), rhs});
    }

    std::pair<AstType*, std::string> resolveType(const std::string& mod, AstType* t, std::set<std::pair<std::string, std::string>> seen = {}) {
        while (t) {
            if (auto* g = t->as<AstTypeGroup>()) { t = g->type; continue; }
            if (auto* u = t->as<AstTypeUnion>()) {
                AstType* nonNil = nullptr; size_t nonNilCount = 0;
                for (AstType* arm : u->types) {
                    bool isNil = arm->is<AstTypeOptional>() || (arm->is<AstTypeReference>() && !arm->as<AstTypeReference>()->prefix && arm->as<AstTypeReference>()->name == "nil");
                    if (!isNil) { nonNil = arm; ++nonNilCount; }
                }
                if (nonNilCount == 1) { t = nonNil; continue; }
            }
            if (auto* r = t->as<AstTypeReference>()) {
                std::string targetMod = mod;
                if (r->prefix) {
                    auto it = requireBindings.find({mod, r->prefix->value});
                    if (it == requireBindings.end()) return {t, mod};
                    targetMod = it->second;
                }
                auto keyPair = std::make_pair(targetMod, std::string(r->name.value));
                auto ait = typeAliases.find(keyPair);
                if (ait != typeAliases.end() && seen.insert(keyPair).second) {
                    return resolveType(targetMod, ait->second, seen);
                }
                return {t, mod};
            }
            break;
        }
        return {t, mod};
    }

    unsigned typeCapabilities(const std::string& mod, AstType* t, std::set<AstType*> seen = {}) {
        if (!t || !seen.insert(t).second) return 0;
        auto [rt, rmod] = resolveType(mod, t);
        if (!rt) return 0;
        if (auto* tf = rt->as<AstTypeFunction>()) return effects(tf);
        if (auto* tt = rt->as<AstTypeTable>()) {
            unsigned bits = 0;
            for (const auto& p : tt->props) bits |= typeCapabilities(rmod, p.type, seen);
            return bits;
        }
        if (auto* tu = rt->as<AstTypeUnion>()) {
            unsigned bits = 0;
            for (AstType* arm : tu->types) bits |= typeCapabilities(rmod, arm, seen);
            return bits;
        }
        if (auto* ti = rt->as<AstTypeIntersection>()) {
            unsigned bits = 0;
            for (AstType* arm : ti->types) bits |= typeCapabilities(rmod, arm, seen);
            return bits;
        }
        return 0;
    }

    std::pair<AstType*, std::string> typeOf(Value v, unsigned depth = 0) {
        if (!v.expression || depth > 16) return {nullptr, v.module};
        AstExpr* x = v.expression;
        if (auto* g = x->as<AstExprGroup>()) return typeOf({g->expr, v.module}, depth + 1);
        if (auto* a = x->as<AstExprTypeAssertion>()) return {a->annotation, v.module};
        if (auto* l = x->as<AstExprLocal>()) {
            if (l->local->annotation) return {l->local->annotation, v.module};
            return {nullptr, v.module};
        }
        if (auto* g = x->as<AstExprGlobal>()) {
            auto it = declaredGlobals.find({v.module, g->name.value});
            if (it != declaredGlobals.end()) return {it->second, v.module};
            return {nullptr, v.module};
        }
        if (auto* obj = base(x)) {
            std::string prop = key(x);
            if (!prop.empty() && prop != "*") {
                auto [bt, bmod] = typeOf({obj, v.module}, depth + 1);
                auto [rt, rmod] = resolveType(bmod, bt);
                if (auto* tt = rt ? rt->as<AstTypeTable>() : nullptr) {
                    for (const auto& p : tt->props)
                        if (p.name == prop.c_str()) return {p.type, rmod};
                }
            }
        }
        return {nullptr, v.module};
    }

    bool isTransactionalAnnotated(Value v) {
        auto [t, tmod] = typeOf(v);
        auto [rt, rmod] = resolveType(tmod, t);
        if (auto* tf = rt ? rt->as<AstTypeFunction>() : nullptr) {
            unsigned bits = effects(tf);
            return (bits & Write) && !(bits & Suspend);
        }
        return false;
    }

    /* W6.4: a value is a logged container if it is annotated WakaMap/WakaArray
     * (possibly via alias) or constructed by waka.Map.new()/waka.Array.new(). */
    bool isContainerValue(Value v) {
        auto [t, tmod] = typeOf(v);
        auto [rt, rmod] = resolveType(tmod, t);
        if (auto* r = rt ? rt->as<AstTypeReference>() : nullptr) {
            std::string nm = r->name.value ? r->name.value : "";
            if (nm == "WakaMap" || nm == "WakaArray") return true;
        }
        for (const auto& target : values(v)) {
            if (limited) break;
            if (auto* call = target.expression->as<AstExprCall>()) {
                std::string gn = globalName(call->func);
                if (gn == "waka.Map.new" || gn == "waka.Array.new") return true;
            }
        }
        return false;
    }

    bool mapSchemaType(const std::string& mod, AstType* t, std::string& schemaType, bool& nullable, std::vector<std::string>& enumChoices, std::set<std::pair<std::string, std::string>> seen = {}) {
        if (!t) return false;
        if (auto* g = t->as<AstTypeGroup>()) return mapSchemaType(mod, g->type, schemaType, nullable, enumChoices, seen);
        if (t->is<AstTypeOptional>()) return false;
        if (auto* u = t->as<AstTypeUnion>()) {
            std::vector<AstType*> nonNil;
            bool hasNil = false;
            for (AstType* arm : u->types) {
                if (arm->is<AstTypeOptional>() || (arm->is<AstTypeReference>() && !arm->as<AstTypeReference>()->prefix && arm->as<AstTypeReference>()->name == "nil")) hasNil = true;
                else nonNil.push_back(arm);
            }
            if (hasNil) nullable = true;
            if (nonNil.size() == 1) return mapSchemaType(mod, nonNil[0], schemaType, nullable, enumChoices, seen);
            if (nonNil.size() >= 2) {
                bool allStrings = true;
                std::set<std::string> uniq;
                std::vector<std::string> choices;
                for (AstType* arm : nonNil) {
                    auto* ss = arm->as<AstTypeSingletonString>();
                    if (!ss) { allStrings = false; break; }
                    std::string val(ss->value.data, ss->value.size);
                    if (uniq.insert(val).second) choices.push_back(val);
                }
                if (allStrings && !choices.empty()) {
                    schemaType = "ENUM_U32";
                    enumChoices = std::move(choices);
                    return true;
                }
            }
            return false;
        }
        if (auto* r = t->as<AstTypeReference>()) {
            std::string name = r->name.value ? r->name.value : "";
            auto matchKnown = [&](const std::string& pref) -> bool {
                if (pref == "assets") { schemaType = "ASSET_REF"; return true; }
                if (name == "number" && pref.empty()) { schemaType = "F64"; return true; }
                if (name == "boolean" && pref.empty()) { schemaType = "BOOL"; return true; }
                if (name == "string" && pref.empty()) { schemaType = "STR"; return true; }
                if (name == "vec2" || name == "Vec2") { schemaType = "VEC2"; return true; }
                if (name == "vec3" || name == "Vec3") { schemaType = "VEC3"; return true; }
                if (name == "vec4" || name == "Vec4") { schemaType = "VEC4"; return true; }
                if (name == "quat" || name == "Quat") { schemaType = "QUAT"; return true; }
                if (name == "color3" || name == "ColorRGB") { schemaType = "COLOR_RGB"; return true; }
                if (name == "color4" || name == "ColorRGBA") { schemaType = "COLOR_RGBA"; return true; }
                if (name == "EntityRef" || name == "Guid" || name == "SageGuid") { schemaType = "GUID"; return true; }
                if (name == "AssetRef") { schemaType = "ASSET_REF"; return true; }
                return false;
            };
            if (!r->prefix) {
                if (matchKnown("")) return true;
                auto keyPair = std::make_pair(mod, name);
                auto ait = typeAliases.find(keyPair);
                if (ait != typeAliases.end() && seen.insert(keyPair).second)
                    return mapSchemaType(mod, ait->second, schemaType, nullable, enumChoices, seen);
                return false;
            } else {
                std::string pref = r->prefix->value ? r->prefix->value : "";
                if (matchKnown(pref)) return true;
                auto rit = requireBindings.find({mod, pref});
                if (rit != requireBindings.end()) {
                    auto keyPair = std::make_pair(rit->second, name);
                    auto ait = typeAliases.find(keyPair);
                    if (ait != typeAliases.end() && seen.insert(keyPair).second)
                        return mapSchemaType(rit->second, ait->second, schemaType, nullable, enumChoices, seen);
                }
                return false;
            }
        }
        return false;
    }

    Values values(Value v, std::set<std::pair<AstExpr*, std::string>> seen = {}, unsigned depth = 0, bool fieldsToo = true) {
        auto* x = v.expression;
        if (limited) return {};
        if (++work > 100000) { limited = true; error(v.module, "W9002", "W-S5.2-4", x ? x->location : Location{}, "Effect analysis complexity limit exceeded"); return {}; }
        if (depth > 64) { limited = true; error(v.module, "W9002", "W-S5.2-4", x ? x->location : Location{}, "Effect alias depth limit exceeded"); return {}; }
        if (!x) return {};
        if (x->is<AstExprTable>() || x->is<AstExprFunction>()) return {v};
        if (!seen.insert({x, v.module}).second) return {};
        auto expand = [&](const Values& input) {
            Values out;
            for (const auto& item : input) {
                if (limited) break;
                auto r = values(item, seen, depth + 1, fieldsToo);
                out.insert(out.end(), r.begin(), r.end());
            }
            return out;
        };
        if (auto* g = x->as<AstExprGroup>()) return values({g->expr, v.module}, seen, depth + 1, fieldsToo);
        if (auto* a = x->as<AstExprTypeAssertion>()) return values({a->expr, v.module}, seen, depth + 1, fieldsToo);
        if (auto* l = x->as<AstExprLocal>()) {
            auto it = locals.find(l->local);
            return it == locals.end() ? Values{v} : expand(it->second);
        }
        if (auto* g = x->as<AstExprGlobal>()) {
            auto it = globals.find({v.module, g->name.value});
            return it == globals.end() ? Values{v} : expand(it->second);
        }
        if (auto* object = base(x)) {
            std::string property = key(x); Values found;
            for (const auto& b : values({object, v.module}, seen, depth + 1, fieldsToo)) {
                if (limited) break;
                if (auto* table = b.expression->as<AstExprTable>()) {
                    unsigned index = 0;
                    for (const auto& item : table->items) {
                        std::string itemKey;
                        if (item.kind == AstExprTable::Item::Kind::List) itemKey = "#" + std::to_string(double(++index));
                        else if (auto* s = item.key->as<AstExprConstantString>()) itemKey = std::string(s->value.data, s->value.size);
                        else if (auto* n = item.key->as<AstExprConstantNumber>()) itemKey = "#" + std::to_string(n->value);
                        else itemKey = "*";
                        if (property == "*" || itemKey == "*" || property == itemKey) found.push_back({item.value, b.module});
                    }
                    if (fieldsToo) for (const auto& field : fields) {
                        if (limited) break;
                        if (field.key != property && field.key != "*" && property != "*") continue;
                        for (const auto& anchor : values(field.base, {}, 0, false))
                            if (anchor.expression == table) found.push_back(field.value);
                    }
                    if (found.empty()) {
                        auto cit = componentTables.find(table);
                        const ComponentInfo* anc = (cit != componentTables.end()) ? cit->second->baseComp : nullptr;
                        while (anc && found.empty() && !limited) {
                            for (const auto& item : anc->table->items) {
                                std::string itemKey;
                                if (!item.key) itemKey = "#";
                                else if (auto* s = item.key->as<AstExprConstantString>()) itemKey = std::string(s->value.data, s->value.size);
                                else if (auto* n = item.key->as<AstExprConstantNumber>()) itemKey = "#" + std::to_string(n->value);
                                else itemKey = "*";
                                if (property == "*" || itemKey == "*" || property == itemKey) found.push_back({item.value, anc->module});
                            }
                            if (fieldsToo) for (const auto& field : fields) {
                                if (limited) break;
                                if (field.key != property && field.key != "*" && property != "*") continue;
                                for (const auto& anchor : values(field.base, {}, 0, false))
                                    if (anchor.expression == anc->table) found.push_back(field.value);
                            }
                            anc = anc->baseComp;
                        }
                    }
                }
            }
            return found.empty() ? Values{v} : expand(found);
        }
        if (auto* call = x->as<AstExprCall>()) {
            if (globalName(call->func) == "require" && call->args.size == 1) {
                if (auto* name = call->args.data[0]->as<AstExprConstantString>()) {
                    auto target = resolve(v.module, std::string(name->value.data, name->value.size));
                    if (packageModules.count(target)) return {v}; // effect-opaque package boundary
                    auto it = modules.find(target);
                    if (it != modules.end()) { ReturnValues r(target); it->second->visit(&r); return expand(r.output); }
                }
            }
            if (globalName(call->func) == "__waka_component" && call->args.size)
                return values({call->args.data[0], v.module}, seen, depth + 1, fieldsToo);
            if (auto* inst = call->func->as<AstExprInstantiate>()) {
                if (globalName(inst->expr) == "__waka_field" && call->args.size)
                    return values({call->args.data[0], v.module}, seen, depth + 1, fieldsToo);
            }
            Values returned;
            for (const auto& target : values({call->func, v.module}, seen, depth + 1, fieldsToo)) {
                if (auto* f = target.expression->as<AstExprFunction>()) {
                    ReturnValues r(target.module); f->body->visit(&r);
                    returned.insert(returned.end(), r.output.begin(), r.output.end());
                }
            }
            return returned.empty() ? Values{v} : expand(returned);
        }
        return {v};
    }

    unsigned capabilities(Value value, std::set<AstExpr*> seen = {}) {
        if (limited) return 0;
        unsigned bits = 0;
        auto [directType, dtMod] = typeOf(value);
        if (directType) bits |= typeCapabilities(dtMod, directType);
        for (const auto& v : values(value)) {
            if (limited) break;
            if (!seen.insert(v.expression).second) continue;
            auto [vt, vtMod] = typeOf(v);
            if (vt) bits |= typeCapabilities(vtMod, vt);
            auto declared = declarations.find({v.module, globalName(v.expression)});
            if (declared != declarations.end()) bits |= declared->second;
            if (globalName(v.expression) == "fail") bits |= Write | Fail;
            if (auto* f = v.expression->as<AstExprFunction>()) bits |= effects(f);
            if (auto* table = v.expression->as<AstExprTable>()) {
                for (const auto& item : table->items) bits |= capabilities({item.value, v.module}, seen);
                for (const auto& field : fields) {
                    if (limited) break;
                    for (const auto& anchor : values(field.base, {}, 0, false))
                        if (anchor.expression == table) bits |= capabilities(field.value, seen);
                }
            }
        }
        return bits;
    }

    bool owned(Value v, const std::set<AstExprFunction*>& scopes, std::set<AstExpr*> seen = {}) {
        auto* x = v.expression; if (!seen.insert(x).second) return false;
        if (auto* g = x->as<AstExprGroup>()) return owned({g->expr, v.module}, scopes, seen);
        if (auto* a = x->as<AstExprTypeAssertion>()) return owned({a->expr, v.module}, scopes, seen);
        if (auto* l = x->as<AstExprLocal>()) {
            if (!localOwners.count(l->local) || !scopes.count(localOwners.at(l->local))) return false;
            auto it = locals.find(l->local); if (it == locals.end() || it->second.empty()) return false;
            for (const auto& rhs : it->second) if (!owned(rhs, scopes, seen)) return false;
            return true;
        }
        auto* table = x->as<AstExprTable>();
        return table && owners.count(table) && scopes.count(owners.at(table)) && !escaped.count(table);
    }
    void escape(Value value) {
        for (const auto& v : values(value))
            if (auto* table = v.expression->as<AstExprTable>()) escaped.insert(table);
    }

    void extractComponent(const std::string& mod, AstStatLocal* stat, AstExprCall* compCall) {
        if (compCall->args.size < 2) return;
        auto* fieldsTable = compCall->args.data[0]->as<AstExprTable>();
        auto* nameLit = compCall->args.data[1]->as<AstExprConstantString>();
        if (!fieldsTable || !nameLit) return;
        std::string compName(nameLit->value.data, nameLit->value.size);
        for (const auto& existing : moduleComponents[mod]) {
            if (existing.name == compName) {
                error(mod, "W4010", "W-S8.1-2", nameLit->location, "Duplicate component declaration");
                return;
            }
        }
        ComponentInfo comp;
        comp.module = mod; comp.name = compName; comp.location = stat->location; comp.table = fieldsTable;
        if (compCall->args.size >= 3 && compCall->args.data[2]) {
            comp.baseExpr = compCall->args.data[2];
            comp.baseLocation = comp.baseExpr->location;
        }
        moduleMappings[mod].push_back({"component", "__waka_component", compName, compCall->location, 0});
        for (const auto& item : fieldsTable->items) {
            auto* keyStr = item.key ? item.key->as<AstExprConstantString>() : nullptr;
            auto* fieldCall = item.value ? item.value->as<AstExprCall>() : nullptr;
            if (!keyStr || !fieldCall || fieldCall->args.size < 3) continue;
            auto* inst = fieldCall->func->as<AstExprInstantiate>();
            if (!inst || inst->typeArguments.size < 1 || !inst->typeArguments.data[0].type) continue;
            AstType* fieldType = inst->typeArguments.data[0].type;
            AstExpr* defaultExpr = fieldCall->args.data[0];
            auto* varBool = fieldCall->args.data[1]->as<AstExprConstantBool>();
            auto* attrsTable = fieldCall->args.data[2]->as<AstExprTable>();
            FieldMeta fm;
            fm.name = std::string(keyStr->value.data, keyStr->value.size);
            fm.location = keyStr->location;
            fm.isVar = varBool ? varBool->value : false;
            fm.sourceType = typeText(fieldType);
            fm.defaultValue = defaultJson(defaultExpr);
            moduleMappings[mod].push_back({"field", "__waka_field", compName + "." + fm.name, fieldCall->location, 0});
            if (comp.fieldIndex.count(fm.name)) {
                error(mod, "W4010", "W-S8.1-2", keyStr->location, "Duplicate component field");
                continue;
            }
            bool validType = mapSchemaType(mod, fieldType, fm.schemaType, fm.nullable, fm.enumChoices);
            if (!validType) {
                error(mod, "W4010", "W-S8.1-2", fieldType->location, "Component field type has no schema mapping");
            }
            std::set<std::string> seenAttrs;
            bool hasEditorHint = false;
            Location firstHintLoc{};
            if (attrsTable) {
                for (const auto& aitem : attrsTable->items) {
                    auto* entry = aitem.value->as<AstExprTable>();
                    if (!entry || entry->items.size == 0) continue;
                    auto* anameLit = entry->items.data[0].value->as<AstExprConstantString>();
                    if (!anameLit) continue;
                    std::string aname(anameLit->value.data, anameLit->value.size);
                    size_t argc = entry->items.size - 1;
                    if (!seenAttrs.insert(aname).second) {
                        error(mod, "W4009", "W-S8.1-1", entry->location, "Duplicate component field attribute");
                        continue;
                    }
                    if (aname == "transacts" || aname == "decides" || aname == "suspends") {
                        error(mod, "W4009", "W-S8.1-1", entry->location, "Effect attribute cannot be used on a component field");
                        continue;
                    }
                    if (aname == "editable") {
                        if (argc != 0) error(mod, "W4009", "W-S8.1-1", entry->location, "Attribute '@editable' takes no arguments");
                        else fm.editable = true;
                    } else if (aname == "readonly") {
                        if (argc != 0) error(mod, "W4009", "W-S8.1-1", entry->location, "Attribute '@readonly' takes no arguments");
                        else fm.readonly = true;
                    } else if (aname == "range") {
                        double lo = 0, hi = 0;
                        if (argc != 2 || !extractNumber(entry->items.data[1].value, lo) || !extractNumber(entry->items.data[2].value, hi) || lo > hi)
                            error(mod, "W4009", "W-S8.1-1", entry->location, "Attribute '@range' requires two ascending finite numbers");
                        else { fm.hasRange = true; fm.rangeMin = lo; fm.rangeMax = hi; }
                        if (!hasEditorHint) { hasEditorHint = true; firstHintLoc = entry->location; }
                    } else if (aname == "step") {
                        double s = 0;
                        if (argc != 1 || !extractNumber(entry->items.data[1].value, s) || s <= 0.0)
                            error(mod, "W4009", "W-S8.1-1", entry->location, "Attribute '@step' requires one positive finite number");
                        else { fm.hasStep = true; fm.step = s; }
                        if (!hasEditorHint) { hasEditorHint = true; firstHintLoc = entry->location; }
                    } else if (aname == "units" || aname == "tooltip" || aname == "category" || aname == "asset_filter") {
                        auto* str = argc == 1 ? entry->items.data[1].value->as<AstExprConstantString>() : nullptr;
                        if (!str) error(mod, "W4009", "W-S8.1-1", entry->location, "Attribute requires one string literal argument");
                        else {
                            std::string val(str->value.data, str->value.size);
                            if (aname == "units") fm.units = val;
                            else if (aname == "tooltip") fm.tooltip = val;
                            else if (aname == "category") fm.category = val;
                            else fm.assetFilter = val;
                        }
                        if (!hasEditorHint) { hasEditorHint = true; firstHintLoc = entry->location; }
                    } else if (aname == "color") {
                        auto* str = argc == 1 ? entry->items.data[1].value->as<AstExprConstantString>() : nullptr;
                        std::string val = str ? std::string(str->value.data, str->value.size) : "";
                        if (!str || (val != "srgb" && val != "linear" && val != "hdr"))
                            error(mod, "W4009", "W-S8.1-1", entry->location, "Attribute '@color' requires 'srgb', 'linear' or 'hdr'");
                        else fm.color = val;
                        if (!hasEditorHint) { hasEditorHint = true; firstHintLoc = entry->location; }
                    } else {
                        error(mod, "W4009", "W-S8.1-1", entry->location, "Unknown component field attribute");
                    }
                    if (fm.isVar && (aname == "editable" || aname == "readonly" || aname == "range" || aname == "step" ||
                        aname == "units" || aname == "tooltip" || aname == "category" || aname == "color" || aname == "asset_filter")) {
                        error(mod, "W4009", "W-S8.1-1", entry->location, "Editor field attributes cannot be used on a 'var' field");
                    }
                }
            }
            if (!fm.isVar && hasEditorHint && !fm.editable) {
                error(mod, "W4009", "W-S8.1-1", firstHintLoc, "Editor hint attribute requires '@editable'");
            }
            if (validType) {
                bool numeric = fm.schemaType == "F64" || fm.schemaType == "F32" || fm.schemaType == "I32" || fm.schemaType == "U32" ||
                    fm.schemaType == "VEC2" || fm.schemaType == "VEC3" || fm.schemaType == "VEC4";
                if ((fm.hasRange || fm.hasStep) && !numeric)
                    error(mod, "W4009", "W-S8.1-1", keyStr->location, "Numeric range/step attribute requires a numeric field type");
                if (!fm.color.empty() && fm.schemaType != "COLOR_RGB" && fm.schemaType != "COLOR_RGBA")
                    error(mod, "W4009", "W-S8.1-1", keyStr->location, "Attribute '@color' requires a color field type");
                if (!fm.assetFilter.empty() && fm.schemaType != "ASSET_REF")
                    error(mod, "W4009", "W-S8.1-1", keyStr->location, "Attribute '@asset_filter' requires an asset reference field type");
            }
            comp.fieldIndex[fm.name] = comp.fields.size();
            comp.fields.push_back(std::move(fm));
        }
        moduleComponents[mod].push_back(std::move(comp));
    }

    AstExprFunction* findDirectMethod(const ComponentInfo* comp, const std::string& methodName) {
        if (!comp) return nullptr;
        for (const auto& field : fields) {
            if (field.key != methodName) continue;
            auto* fn = field.value.expression ? field.value.expression->as<AstExprFunction>() : nullptr;
            if (!fn) continue;
            for (const auto& anchor : values(field.base, {}, 0, false))
                if (anchor.expression == comp->table) return fn;
        }
        return nullptr;
    }

    void resolveComponentInheritance() {
        std::map<AstExprTable*, ComponentInfo*> mutTables;
        for (auto& kv : moduleComponents) {
            for (auto& comp : kv.second) {
                componentTables[comp.table] = &comp;
                mutTables[comp.table] = &comp;
            }
        }
        for (auto& kv : moduleComponents) {
            for (auto& comp : kv.second) {
                if (!comp.baseExpr) continue;
                auto resolved = values({comp.baseExpr, comp.module});
                ComponentInfo* base = nullptr;
                bool ok = !resolved.empty();
                for (const auto& target : resolved) {
                    auto* tbl = target.expression ? target.expression->as<AstExprTable>() : nullptr;
                    auto it = tbl ? mutTables.find(tbl) : mutTables.end();
                    if (it == mutTables.end()) { ok = false; break; }
                    if (!base) base = it->second;
                    else if (base != it->second) { ok = false; break; }
                }
                if (!ok || !base) {
                    error(comp.module, "W4011", "W-S8.1-3", comp.baseLocation,
                        "Component extends target must be a Waka component");
                } else {
                    comp.baseComp = base;
                }
            }
        }
        std::set<ComponentInfo*> done;
        std::function<void(ComponentInfo*)> flatten = [&](ComponentInfo* comp) {
            if (!comp || done.count(comp)) return;
            if (!comp->baseComp) { done.insert(comp); return; }
            std::set<const ComponentInfo*> chain;
            chain.insert(comp);
            const ComponentInfo* cur = comp->baseComp;
            size_t depth = 0;
            while (cur) {
                ++depth;
                if (!chain.insert(cur).second) {
                    error(comp->module, "W4011", "W-S8.1-3", comp->baseLocation,
                        "Component inheritance cycle detected");
                    comp->baseComp = nullptr;
                    done.insert(comp);
                    return;
                }
                if (depth > 16) {
                    error(comp->module, "W4011", "W-S8.1-3", comp->baseLocation,
                        "Component inheritance depth exceeds limit (16)");
                    comp->baseComp = nullptr;
                    done.insert(comp);
                    return;
                }
                cur = cur->baseComp;
            }
            ComponentInfo* baseMut = mutTables[comp->baseComp->table];
            flatten(baseMut);
            if (!comp->baseComp) { done.insert(comp); return; }
            std::vector<FieldMeta> merged = comp->baseComp->fields;
            std::map<std::string, size_t> mergedIdx = comp->baseComp->fieldIndex;
            for (const auto& own : comp->fields) {
                auto it = mergedIdx.find(own.name);
                if (it != mergedIdx.end()) {
                    FieldMeta& bf = merged[it->second];
                    bool compatible = (bf.schemaType == own.schemaType && bf.nullable == own.nullable &&
                        bf.isVar == own.isVar && bf.readonly == own.readonly && bf.enumChoices == own.enumChoices);
                    if (!compatible) {
                        error(comp->module, "W4011", "W-S8.1-3", own.location,
                            "Derived component field override must match base field type and kind");
                        continue;
                    }
                    bf.defaultValue = own.defaultValue;
                    bf.location = own.location;
                    if (own.editable) bf.editable = true;
                    if (own.hasRange) { bf.hasRange = true; bf.rangeMin = own.rangeMin; bf.rangeMax = own.rangeMax; }
                    if (own.hasStep) { bf.hasStep = true; bf.step = own.step; }
                    if (!own.units.empty()) bf.units = own.units;
                    if (!own.tooltip.empty()) bf.tooltip = own.tooltip;
                    if (!own.category.empty()) bf.category = own.category;
                    if (!own.color.empty()) bf.color = own.color;
                    if (!own.assetFilter.empty()) bf.assetFilter = own.assetFilter;
                } else {
                    mergedIdx[own.name] = merged.size();
                    merged.push_back(own);
                }
            }
            if (merged.size() > 64) {
                error(comp->module, "W4010", "W-S8.1-2", comp->location,
                    "Flattened component exceeds maximum of 64 fields");
            }
            comp->fields = std::move(merged);
            comp->fieldIndex = std::move(mergedIdx);
            comp->baseName = comp->baseComp->name;
            comp->ancestors.clear();
            comp->ancestors.push_back(comp->baseComp->name);
            comp->ancestors.insert(comp->ancestors.end(), comp->baseComp->ancestors.begin(), comp->baseComp->ancestors.end());
            done.insert(comp);
        };
        for (auto& kv : moduleComponents)
            for (auto& comp : kv.second) flatten(&comp);

        /* W-S8.1-4: check method override effect covariance. */
        for (const auto& kv : moduleComponents) {
            for (const auto& comp : kv.second) {
                if (!comp.baseComp) continue;
                for (const auto& field : fields) {
                    auto* derivedFn = field.value.expression ? field.value.expression->as<AstExprFunction>() : nullptr;
                    if (!derivedFn) continue;
                    bool onComp = false;
                    for (const auto& anchor : values(field.base, {}, 0, false))
                        if (anchor.expression == comp.table) { onComp = true; break; }
                    if (!onComp) continue;
                    const ComponentInfo* anc = comp.baseComp;
                    while (anc) {
                        if (AstExprFunction* baseFn = findDirectMethod(anc, field.key)) {
                            unsigned dBits = effects(derivedFn);
                            unsigned bBits = effects(baseFn);
                            if (dBits & ~bBits) {
                                error(comp.module, "W4012", "W-S8.1-4", derivedFn->location,
                                    "Overriding component method cannot require broader effects than base method");
                            }
                            break;
                        }
                        anc = anc->baseComp;
                    }
                }
            }
        }
    }

    void checkFunction(AstExprFunction*, const std::string&, bool);
};

bool Index::visit(AstStatLocal* n) {
    for (size_t i = 0; i < n->vars.size; ++i) {
        e.localOwners[n->vars.data[i]] = owner;
        if (i < n->values.size) {
            e.locals[n->vars.data[i]].push_back({n->values.data[i], module});
            if (auto* call = n->values.data[i]->as<AstExprCall>()) {
                if (globalName(call->func) == "require" && call->args.size == 1) {
                    if (auto* lit = call->args.data[0]->as<AstExprConstantString>()) {
                        std::string target = e.resolve(module, std::string(lit->value.data, lit->value.size));
                        if (!target.empty()) e.requireBindings[{module, n->vars.data[i]->name.value}] = target;
                    }
                }
            }
        }
    }
    return true;
}
bool Index::visit(AstStatLocalFunction* n) {
    e.localOwners[n->name] = owner;
    e.locals[n->name].push_back({n->func, module});
    e.functions[n->func] = {module, n->name->name.value};
    return true;
}
bool Index::visit(AstStatFunction* n) {
    e.bind(n->name, {n->func, module});
    e.functions[n->func] = {module, displayName(n->name)};
    if (n->func->self && e.base(n->name)) e.locals[n->func->self].push_back({e.base(n->name), module});
    else if (!n->func->self && n->func->args.size && e.base(n->name) && n->func->args.data[0]->name == "self")
        e.locals[n->func->args.data[0]].push_back({e.base(n->name), module});
    return true;
}
bool Index::visit(AstStatAssign* n) {
    for (size_t i = 0; i < n->vars.size && i < n->values.size; ++i)
        e.bind(n->vars.data[i], {n->values.data[i], module});
    return true;
}
bool Index::visit(AstStatTypeAlias* n) {
    e.typeAliases[{module, n->name.value}] = n->type;
    return false;
}
bool Index::visit(AstExprFunction* n) {
    if (!e.functions.count(n))
        e.functions[n] = {module, "@" + std::to_string(n->location.begin.line) + ":" + std::to_string(n->location.begin.column)};
    auto* old = owner; owner = n; n->body->visit(this); owner = old;
    return false;
}
bool Index::visit(AstStatDeclareFunction* n) {
    unsigned bits = effects(n);
    e.declarations[{module, n->name.value}] |= bits;
    e.declaredFuncs[{module, n->name.value}] = n;
    if (bits) e.signatures.push_back({module, n->name.value, n->location, bits});
    return false;
}
bool Index::visit(AstStatDeclareGlobal* n) {
    e.declaredGlobals[{module, n->name.value}] = n->type;
    return false;
}
bool Index::visit(AstExprTable* n) { e.owners[n] = owner; return true; }
bool Index::visit(AstExprCall* n) {
    if (auto* g = n->func->as<AstExprGlobal>(); g && globalName(g).compare(0, 7, "__waka_") == 0 && g->location == n->location) {
        e.generated.insert(g);
        std::string gn = globalName(g);
        if (gn == "__waka_try") e.moduleMappings[module].push_back({"try", gn, "", n->location, 0});
        else if (gn == "__waka_sync" || gn == "__waka_race" || gn == "__waka_rush") {
            size_t arms = (n->args.size && n->args.data[0]->is<AstExprTable>()) ? n->args.data[0]->as<AstExprTable>()->items.size : 0;
            e.moduleMappings[module].push_back({gn.substr(7), gn, "", n->location, arms});
        } else if (gn == "__waka_branch" || gn == "__waka_defer" || gn == "__waka_scope_run" || gn == "__waka_scope_enter" || gn == "__waka_scope_exit") {
            e.moduleMappings[module].push_back({gn.substr(7), gn, "", n->location, 0});
        }
    } else if (auto* inst = n->func->as<AstExprInstantiate>()) {
        if (auto* g = inst->expr->as<AstExprGlobal>(); g && globalName(g) == "__waka_field" && g->location == n->location)
            e.generated.insert(g);
    }
    return true;
}

struct ComponentExtractor : AstVisitor {
    Engine& e; std::string module;
    ComponentExtractor(Engine& e, std::string m) : e(e), module(std::move(m)) {}
    bool visit(AstType*) override { return false; }
    bool visit(AstStatLocal* n) override {
        if (n->vars.size == 1 && n->values.size == 1) {
            if (auto* call = n->values.data[0]->as<AstExprCall>()) {
                if (auto* g = call->func->as<AstExprGlobal>(); g && globalName(g) == "__waka_component" && e.generated.count(g)) {
                    e.extractComponent(module, n, call);
                }
            }
        }
        return true;
    }
};

struct TypeAttrValidator : AstVisitor {
    Engine& e; std::string module;
    TypeAttrValidator(Engine& e, std::string m) : e(e), module(std::move(m)) {}
    bool visit(AstTypeFunction* n) override {
        unsigned bits = effects(n);
        if ((bits & Fail) && (bits & Suspend))
            e.error(module, "W4001", "W-S7.1-1", n->location, "decides and suspends cannot be combined");
        return true;
    }
};

bool pureNative(const std::string& n) {
    static const std::set<std::string> plain = {"assert", "error", "type", "typeof", "tostring", "tonumber", "select",
        "ipairs", "pairs", "next", "rawequal", "rawget", "getmetatable", "table.concat", "table.find",
        "table.unpack", "table.pack", "table.create", "table.clone", "table.isfrozen", "waka.is_a"};
    return plain.count(n) || n.compare(0, 7, "string.") == 0 || (n.compare(0, 5, "math.") == 0 && n != "math.random" && n != "math.randomseed");
}

struct Checker : AstVisitor {
    Engine& e; std::string module; unsigned caps; bool transaction, cleanup = false, decidesFunction = false;
    size_t depth; std::set<AstExprFunction*> scopes;
    Checker(Engine& e, std::string m, unsigned c, bool t, size_t d)
        : e(e), module(std::move(m)), caps(c), transaction(t), decidesFunction((c & Fail) != 0), depth(d) {}
    void error(AstNode* n, const char* code, const char* rule, const char* message, const char* note = "") { e.error(module, code, rule, n->location, message, note); }
    bool visit(AstExprFunction* n) override { e.checkFunction(n, module, false); return false; }
    bool visit(AstType*) override { return false; }
    bool visit(AstExprGlobal* n) override {
        if (globalName(n).compare(0, 7, "__waka_") == 0 && !e.generated.count(n))
            error(n, "W4008", "W-S5.1-3", "The __waka_ namespace is reserved");
        return true;
    }

    void checkCallbackValue(AstExpr* arg, const std::string& argMod, AstType* expectedType, const std::string& expMod) {
        auto [rt, rmod] = e.resolveType(expMod, expectedType);
        if (auto* tf = rt ? rt->as<AstTypeFunction>() : nullptr) {
            unsigned allowed = effects(tf);
            unsigned actual = e.capabilities({arg, argMod});
            if (actual & ~allowed) {
                error(arg, "W4007", "W-S7.1-1", allowed == 0
                    ? "Effectful callback cannot cross an unannotated parameter boundary"
                    : "Callback effects exceed parameter annotation");
            } else if ((allowed & Write) && !(allowed & Suspend)) {
                auto targets = e.values({arg, argMod});
                bool proven = !targets.empty();
                for (const auto& target : targets) {
                    if (auto* f = target.expression->as<AstExprFunction>()) e.checkFunction(f, target.module, true);
                    else if (!e.isTransactionalAnnotated(target) && globalName(target.expression) != "fail" &&
                             !e.declarations.count({target.module, globalName(target.expression)}) && !pureNative(globalName(target.expression)))
                        proven = false;
                }
                if (!proven) error(arg, "W4006", "W-S7.2-1", "Transactional callback argument must be transaction-safe");
            }
            return;
        }
        if (auto* tt = rt ? rt->as<AstTypeTable>() : nullptr) {
            if (auto* tbl = arg->as<AstExprTable>()) {
                for (const auto& item : tbl->items) {
                    std::string propName;
                    if (auto* ks = item.key ? item.key->as<AstExprConstantString>() : nullptr)
                        propName = std::string(ks->value.data, ks->value.size);
                    AstType* propType = nullptr;
                    if (!propName.empty()) {
                        for (const auto& p : tt->props)
                            if (p.name == propName.c_str()) { propType = p.type; break; }
                    }
                    checkCallbackValue(item.value, argMod, propType, rmod);
                }
                return;
            }
            auto [at, amod] = e.typeOf({arg, argMod});
            auto [rat, ramod] = e.resolveType(amod, at);
            if (auto* att = rat ? rat->as<AstTypeTable>() : nullptr) {
                for (const auto& ap : att->props) {
                    unsigned ac = e.typeCapabilities(ramod, ap.type);
                    if (!ac) continue;
                    unsigned allowed = 0;
                    for (const auto& ep : tt->props)
                        if (ep.name == ap.name) { allowed = e.typeCapabilities(rmod, ep.type); break; }
                    if (ac & ~allowed) {
                        error(arg, "W4007", "W-S7.1-1", allowed == 0
                            ? "Effectful callback cannot cross an unannotated parameter boundary"
                            : "Callback effects exceed parameter annotation");
                        return;
                    }
                }
                return;
            }
        }
        if (e.capabilities({arg, argMod}))
            error(arg, "W4007", "W-S7.1-1", "Effectful callback cannot cross an unannotated parameter boundary");
    }

    void write(AstExpr* lhs) {
        if (e.limited) return;
        if (auto* object = e.base(lhs)) {
            std::string prop = e.key(lhs);
            bool isCompField = false;
            for (const auto& target : e.values({object, module})) {
                auto* tbl = target.expression->as<AstExprTable>();
                auto it = tbl ? e.componentTables.find(tbl) : e.componentTables.end();
                if (it != e.componentTables.end()) {
                    const ComponentInfo* comp = it->second;
                    auto fit = comp->fieldIndex.find(prop);
                    if (fit != comp->fieldIndex.end()) {
                        isCompField = true;
                        const FieldMeta& fm = comp->fields[fit->second];
                        if (fm.readonly) error(lhs, "W4005", "W-S7.2-1", "Cannot write a readonly component field");
                        else if (!(caps & Write)) error(lhs, "W4002", "W-S7.1-1", "Component write requires write capability");
                        else if (transaction && !fm.isVar) error(lhs, "W4005", "W-S7.2-1", "Transaction can only write component var fields",
                            "Declare the field with 'var' to make it transactional, or write it outside the transaction.");
                    }
                }
            }
            if (isCompField) return;
        }
        if (!transaction) return;
        const char* const kMoveState = "Move this state into a component 'var' field or a logged container (waka.Map / waka.Array) so it rolls back with the transaction.";
        if (auto* local = lhs->as<AstExprLocal>()) {
            if (local->local->functionDepth < depth) error(lhs, "W4005", "W-S7.2-1", "Transaction cannot write an upvalue", kMoveState);
        } else if (lhs->is<AstExprGlobal>()) {
            error(lhs, "W4005", "W-S7.2-1", "Transaction cannot write a global", kMoveState);
        } else if (auto* object = e.base(lhs); object && !e.owned({object, module}, scopes)) {
            error(lhs, "W4005", "W-S7.2-1", "Transaction cannot mutate a shared or unproven table", kMoveState);
        }
    }

    /* W6.4: logged-container constructors and methods are sanctioned transactional
     * mutations (their undo is captured by the runtime). */
    bool containerOp(AstExprCall* n) {
        std::string gn = globalName(n->func);
        if (gn == "waka.Map.new" || gn == "waka.Array.new") return true;
        if (auto* in = n->func->as<AstExprIndexName>()) {
            static const std::set<std::string> methods = {"set", "get", "has", "delete", "len", "keys", "clear", "push", "pop", "insert", "remove"};
            if (methods.count(in->index.value) && e.isContainerValue({in->expr, module})) return true;
        }
        return false;
    }

    bool visit(AstStatLocal* n) override {
        for (size_t i = 0; i < n->vars.size && i < n->values.size; ++i) {
            if (n->vars.data[i]->annotation)
                checkCallbackValue(n->values.data[i], module, n->vars.data[i]->annotation, module);
        }
        return true;
    }
    bool visit(AstStatDeclareFunction* n) override {
        unsigned bits = effects(n);
        if ((bits & Fail) && (bits & Suspend)) error(n, "W4001", "W-S7.1-1", "decides and suspends cannot be combined");
        if (n->name == "fail" || std::string(n->name.value).compare(0, 7, "__waka_") == 0)
            error(n, "W4008", "W-S5.1-3", "Runtime intrinsics cannot be redeclared");
        return false;
    }
    bool visit(AstStatFunction* n) override {
        if (globalName(n->name) == "fail" || e.declarations.count({module, globalName(n->name)}))
            error(n->name, "W4008", "W-S5.1-3", "The fail intrinsic cannot be replaced");
        return true;
    }
    bool visit(AstStatAssign* n) override {
        for (size_t i = 0; i < n->vars.size; ++i) {
            auto* lhs = n->vars.data[i];
            if (globalName(lhs) == "fail" || e.declarations.count({module, globalName(lhs)}))
                error(lhs, "W4008", "W-S5.1-3", "The fail intrinsic cannot be replaced");
            write(lhs);
            if (i < n->values.size) {
                auto [lt, lmod] = e.typeOf({lhs, module});
                if (lt) checkCallbackValue(n->values.data[i], module, lt, lmod);
            }
        }
        return true;
    }
    bool visit(AstStatCompoundAssign* n) override { write(n->var); return true; }

    void body(AstExprFunction* f, unsigned capabilities, bool tx, bool deferred) {
        Checker child(e, module, capabilities, tx, depth);
        child.cleanup = deferred; child.decidesFunction = decidesFunction;
        child.scopes = scopes; child.scopes.insert(f);
        f->body->visit(&child);
    }

    bool visit(AstExprCall* n) override {
        if (e.limited) return false;
        if (auto* inst = n->func->as<AstExprInstantiate>()) {
            if (auto* g = inst->expr->as<AstExprGlobal>(); g && globalName(g) == "__waka_field") {
                if (!e.generated.count(g)) { error(n, "W4008", "W-S5.1-3", "The __waka_ namespace is reserved"); return false; }
                if (n->args.size) n->args.data[0]->visit(this);
                return false;
            }
        }
        std::string name = globalName(n->func);
        if (name.compare(0, 7, "__waka_") == 0) {
            auto* global = n->func->as<AstExprGlobal>();
            if (!global || !e.generated.count(global)) { error(n, "W4008", "W-S5.1-3", "The __waka_ namespace is reserved"); return false; }
            if (name == "__waka_component") {
                if (n->args.size) n->args.data[0]->visit(this);
                return false;
            }
            if (name == "__waka_scope_enter") return false;
            if (name == "__waka_scope_exit") {
                for (size_t i = 1; i < n->args.size; ++i) n->args.data[i]->visit(this);
                return false;
            }
            if (name == "__waka_scope_run") {
                if (n->args.size) if (auto* f = n->args.data[0]->as<AstExprFunction>()) body(f, caps, transaction, cleanup);
                return false;
            }
            if (name == "__waka_try") {
                if (cleanup) { error(n, "W4004", "W-S6.4-2", "Deferred cleanup cannot open a failure context"); return false; }
                if (n->args.size) if (auto* f = n->args.data[0]->as<AstExprFunction>()) {
                    auto saved = scopes; scopes.clear();
                    body(f, (caps | Write | Fail) & ~Suspend, true, false);
                    scopes = std::move(saved);
                }
                return false;
            }
            if (name == "__waka_defer") {
                AstExprFunction* f = nullptr;
                if (n->args.size >= 2) f = n->args.data[1]->as<AstExprFunction>();
                if (!f && n->args.size >= 1) f = n->args.data[0]->as<AstExprFunction>();
                if (f) body(f, caps & Write, transaction, true);
                return false;
            }
            if (name == "__waka_sync" || name == "__waka_race" || name == "__waka_rush" || name == "__waka_branch") {
                if (!(caps & Suspend) || transaction || cleanup)
                    error(n, "W4004", "W-S6.4-1", "Concurrency requires a suspends function outside a transaction or cleanup");
                if (n->args.size) {
                    auto* arg = n->args.data[0];
                    if (auto* f = arg->as<AstExprFunction>()) body(f, caps, transaction, cleanup);
                    else if (auto* table = arg->as<AstExprTable>())
                        for (const auto& item : table->items)
                            if (auto* f = item.value->as<AstExprFunction>()) body(f, caps, transaction, cleanup);
                }
                return false;
            }
        }
        if (name == "fail") {
            if (cleanup) error(n, "W4004", "W-S6.4-2", "Deferred cleanup cannot fail");
            else if (!decidesFunction) error(n, "W4003", "W-S7.1-2", "fail requires a decides function");
        } else {
            auto resolved = e.values({n->func, module});
            unsigned required = e.capabilities({n->func, module});
            for (const auto& target : resolved)
                if (globalName(target.expression) == "fail" && !decidesFunction)
                    error(n, "W4003", "W-S7.1-2", "fail requires a decides function");
            bool cannotSuspend = (required & Suspend) && (transaction || cleanup);
            if (cannotSuspend) error(n, "W4004", "W-S6.4-2", "Transaction or deferred cleanup cannot suspend");
            else if (cleanup && (required & Fail)) error(n, "W4004", "W-S6.4-2", "Deferred cleanup cannot fail");
            else if (required & Fail) { if (!(caps & Fail)) error(n, "W4003", "W-S7.1-2", "Decides call requires try or a decides caller"); }
            else if (required & ~caps) error(n, "W4002", "W-S7.1-1", "Caller does not cover callee effects");
            if (transaction && !cannotSuspend) {
                bool proven = !resolved.empty();
                for (const auto& target : resolved) {
                    if (auto* f = target.expression->as<AstExprFunction>()) e.checkFunction(f, target.module, true);
                    else if (!e.isTransactionalAnnotated(target) && globalName(target.expression) != "fail" &&
                             !e.declarations.count({target.module, globalName(target.expression)}) && !pureNative(globalName(target.expression)))
                        proven = false;
                }
                bool mutation = name == "table.insert" || name == "table.remove" || name == "table.clear" || name == "rawset";
                if (mutation && n->args.size && e.owned({n->args.data[0], module}, scopes)) proven = true;
                if (containerOp(n)) proven = true;
                if (!proven) error(n, "W4006", "W-S7.2-1", "Transaction cannot call an opaque or unproven function");
            }
        }
        auto callees = e.values({n->func, module});
        bool isTypePred = (name == "waka.is_a");
        for (size_t i = 0; i < n->args.size; ++i) {
            AstExpr* arg = n->args.data[i];
            std::pair<AstType*, std::string> expected{nullptr, module};
            bool foundParam = false, ambiguous = false;
            bool isExplicitSelf = (i == 0 && !n->self && !callees.empty());
            auto recordParam = [&](AstType* pt, const std::string& pm) {
                if (!foundParam) { expected = {pt, pm}; foundParam = true; }
                else if (expected.first != pt) ambiguous = true;
            };
            for (const auto& target : callees) {
                if (auto* f = target.expression->as<AstExprFunction>()) {
                    if (!f->self) isExplicitSelf = false;
                    if (f->self && !n->self) {
                        if (i > 0 && i - 1 < f->args.size) recordParam(f->args.data[i - 1]->annotation, target.module);
                        else recordParam(nullptr, target.module);
                    } else if (!f->self && n->self) {
                        if (i + 1 < f->args.size) recordParam(f->args.data[i + 1]->annotation, target.module);
                        else recordParam(nullptr, target.module);
                    } else if (i < f->args.size) {
                        recordParam(f->args.data[i]->annotation, target.module);
                    } else {
                        recordParam(nullptr, target.module);
                    }
                } else {
                    isExplicitSelf = false;
                    auto [ft, fmod] = e.typeOf(target);
                    auto [rft, rfmod] = e.resolveType(fmod, ft);
                    if (auto* tf = rft ? rft->as<AstTypeFunction>() : nullptr) {
                        if (i < tf->argTypes.types.size) recordParam(tf->argTypes.types.data[i], rfmod);
                        else recordParam(nullptr, rfmod);
                    } else if (auto dit = e.declaredFuncs.find({target.module, globalName(target.expression)}); dit != e.declaredFuncs.end()) {
                        if (i < dit->second->params.types.size) recordParam(dit->second->params.types.data[i], target.module);
                        else recordParam(nullptr, target.module);
                    } else {
                        recordParam(nullptr, target.module);
                    }
                }
            }
            if (ambiguous) expected = {nullptr, module};
            if (!isExplicitSelf && !isTypePred)
                checkCallbackValue(arg, module, expected.first, expected.second);
            bool readonly = true;
            for (const auto& target : callees) if (!pureNative(globalName(target.expression))) readonly = false;
            if (!readonly && name != "table.insert" && name != "table.remove" && name != "table.clear" && name != "rawset")
                e.escape({arg, module});
        }
        return true;
    }
};

void Engine::checkFunction(AstExprFunction* f, const std::string& module, bool tx) {
    if (limited) return;
    bool transaction = tx || transactional(f);
    if (!checked.insert({f, transaction}).second) return;
    unsigned caps = effects(f);
    if ((caps & Fail) && (caps & Suspend)) error(module, "W4001", "W-S7.1-1", f->location, "decides and suspends cannot be combined");
    Checker checker(*this, module, caps, transaction, f->functionDepth);
    checker.scopes.insert(f);
    f->body->visit(&checker);
}

std::string serializeSchemas(const std::vector<ComponentInfo>& comps) {
    std::string out = "[";
    bool firstComp = true;
    for (const auto& c : comps) {
        if (!firstComp) out += ','; firstComp = false;
        out += "{\"name\":" + quoted(c.name) + ",\"name_sha256\":" + quoted(sha256Hex(c.name));
        if (!c.baseName.empty()) {
            out += ",\"base\":" + quoted(c.baseName) + ",\"base_sha256\":" + quoted(sha256Hex(c.baseName)) + ",\"ancestors\":[";
            for (size_t i = 0; i < c.ancestors.size(); ++i) {
                if (i) out += ',';
                out += quoted(c.ancestors[i]);
            }
            out += "]";
        }
        out += ",\"line\":" + std::to_string(c.location.begin.line) + ",\"column\":" + std::to_string(c.location.begin.column) + ",\"fields\":[";
        bool firstField = true;
        for (const auto& f : c.fields) {
            if (!firstField) out += ','; firstField = false;
            out += "{\"name\":" + quoted(f.name) + ",\"name_sha256\":" + quoted(sha256Hex(f.name)) +
                   ",\"schema_type\":" + quoted(f.schemaType) + ",\"source_type\":" + quoted(f.sourceType) +
                   ",\"nullable\":" + (f.nullable ? "true" : "false") + ",\"var\":" + (f.isVar ? "true" : "false") +
                   ",\"editable\":" + (f.editable ? "true" : "false") + ",\"readonly\":" + (f.readonly ? "true" : "false") +
                   ",\"default\":" + f.defaultValue +
                   ",\"line\":" + std::to_string(f.location.begin.line) + ",\"column\":" + std::to_string(f.location.begin.column) + "}";
        }
        out += "]}";
    }
    return out + "]";
}

std::string serializeMeta(const std::vector<ComponentInfo>& comps) {
    std::string out = "[";
    bool firstComp = true;
    for (const auto& c : comps) {
        if (!firstComp) out += ','; firstComp = false;
        out += "{\"name\":" + quoted(c.name) + ",\"fields\":[";
        bool firstField = true;
        for (const auto& f : c.fields) {
            if (!firstField) out += ','; firstField = false;
            out += "{\"name\":" + quoted(f.name) + ",\"editable\":" + (f.editable ? "true" : "false") +
                   ",\"readonly\":" + (f.readonly ? "true" : "false");
            if (f.hasRange) out += ",\"range\":[" + jsonNumber(f.rangeMin) + "," + jsonNumber(f.rangeMax) + "]";
            if (f.hasStep) out += ",\"step\":" + jsonNumber(f.step);
            if (!f.units.empty()) out += ",\"units\":" + quoted(f.units);
            if (!f.tooltip.empty()) out += ",\"tooltip\":" + quoted(f.tooltip);
            if (!f.category.empty()) out += ",\"category\":" + quoted(f.category);
            if (!f.color.empty()) out += ",\"color\":" + quoted(f.color);
            if (!f.assetFilter.empty()) out += ",\"asset_filter\":" + quoted(f.assetFilter);
            if (!f.enumChoices.empty()) {
                out += ",\"enum_choices\":[";
                for (size_t i = 0; i < f.enumChoices.size(); ++i) {
                    if (i) out += ',';
                    out += quoted(f.enumChoices[i]);
                }
                out += "]";
            }
            out += "}";
        }
        out += "]}";
    }
    return out + "]";
}

std::string serializeMappings(std::vector<Mapping> list) {
    std::sort(list.begin(), list.end(), [](const Mapping& a, const Mapping& b) {
        return std::tie(a.location.begin.line, a.location.begin.column, a.location.end.line, a.location.end.column, a.kind, a.runtime, a.name) <
               std::tie(b.location.begin.line, b.location.begin.column, b.location.end.line, b.location.end.column, b.kind, b.runtime, b.name);
    });
    std::string out = "[";
    bool first = true;
    for (const auto& m : list) {
        if (!first) out += ','; first = false;
        out += "{\"kind\":" + quoted(m.kind) + ",\"runtime\":" + quoted(m.runtime);
        if (!m.name.empty()) out += ",\"name\":" + quoted(m.name);
        if (m.arms) out += ",\"arms\":" + std::to_string(m.arms);
        out += ",\"start\":" + posJson(m.location.begin) + ",\"end\":" + posJson(m.location.end) + "}";
    }
    return out + "]";
}
}

std::map<std::string, Result> analyze(const std::vector<Module>& modules, const Resolver& resolver) {
    Engine e(resolver);
    for (const auto& m : modules) {
        e.results[m.path] = {};
        if (m.packageMode) { e.packageModules.insert(m.path); continue; }
        e.modules[m.path] = m.root;
        Index index(e, m.path);
        m.root->visit(&index);
    }
    for (const auto& m : modules) {
        if (m.packageMode) continue;
        ComponentExtractor extractor(e, m.path);
        m.root->visit(&extractor);
        TypeAttrValidator tv(e, m.path);
        m.root->visit(&tv);
    }
    e.resolveComponentInheritance();
    for (const auto& m : modules) {
        if (m.packageMode) continue;
        Checker checker(e, m.path, 0, false, 0);
        m.root->visit(&checker);
    }
    for (auto& item : e.results) {
        std::vector<Engine::Signature> list;
        for (const auto& f : e.functions)
            if (f.second.first == item.first && effects(f.first))
                list.push_back({item.first, f.second.second, f.first->location, effects(f.first)});
        for (const auto& signature : e.signatures)
            if (signature.module == item.first) list.push_back(signature);
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
            return std::tie(a.location.begin.line, a.location.begin.column, a.name) <
                   std::tie(b.location.begin.line, b.location.begin.column, b.name);
        });
        std::string json = "["; bool comma = false;
        for (const auto& f : list) {
            if (comma) json += ','; comma = true;
            unsigned bits = f.bits;
            json += "{\"name\":" + quoted(f.name) + ",\"line\":" + std::to_string(f.location.begin.line) +
                    ",\"column\":" + std::to_string(f.location.begin.column) +
                    ",\"writes\":" + ((bits & Write) ? "true" : "false") +
                    ",\"suspends\":" + ((bits & Suspend) ? "true" : "false") +
                    ",\"decides\":" + ((bits & Fail) ? "true" : "false") + "}";
        }
        item.second.effects = json + "]";
        /* W7 FNHS: per-named-function body fingerprints for hot-reload change detection. */
        {
            const std::string* src = nullptr;
            for (const auto& m : modules) if (m.path == item.first) { src = m.source; break; }
            std::vector<std::pair<std::string, std::string>> fns;
            for (const auto& f : e.functions)
                if (f.second.first == item.first && !f.second.second.empty() && f.second.second[0] != '@')
                    fns.push_back({f.second.second, spanHash(src, f.first->location)});
            std::sort(fns.begin(), fns.end());
            fns.erase(std::unique(fns.begin(), fns.end()), fns.end());
            std::string fj = "["; bool fc = false;
            for (const auto& fn : fns) {
                if (fc) fj += ','; fc = true;
                fj += "{\"name\":" + quoted(fn.first) + ",\"body_sha256\":" + quoted(fn.second) + "}";
            }
            item.second.fnhs = fj + "]";
        }
        if (auto cit = e.moduleComponents.find(item.first); cit != e.moduleComponents.end()) {
            item.second.schemas = serializeSchemas(cit->second);
            item.second.metadata = serializeMeta(cit->second);
        }
        if (auto mit = e.moduleMappings.find(item.first); mit != e.moduleMappings.end()) {
            item.second.mappings = serializeMappings(mit->second);
        }
    }
    return e.results;
}
}
