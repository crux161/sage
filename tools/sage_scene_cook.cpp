/* SPDX-License-Identifier: Apache-2.0 */
/*
 * sage_scene_cook — host-side cooker for simple 3D scene descriptions.
 *
 * Reads a JSON scene document and emits a canonical S3 SAGEBIN1 scene blob
 * (the same SAGE_ASSET_SCENE payload sage_scene_deserialize loads), built
 * through the real ECS component API so the engine owns the wire format.
 *
 *   sage_scene_cook <scene.json> <out.sagebin> [--print-json]
 *
 * Scene schema (version 1):
 * {
 *   "version": 1,
 *   "guid_seed": 1234,                // optional; default 0x4D4152424C450001
 *   "entities": [ {
 *     "id": "floor",                  // unique; stable identity seed
 *     "guid": "hhhhhhhhhhhhhhhh-llllllllllllllll", // optional explicit hi-lo
 *     "label": "floor",               // optional ECS label
 *     "tags": ["static"],             // optional ECS tags
 *     "transform": {"position":[x,y,z], "rotation":[x,y,z,w], "scale":[x,y,z]},
 *     "physics": {
 *        "shape": "box" | "sphere" | "capsule",
 *        "half_extents": [hx,hy,hz],   // box
 *        "radius": r,                  // sphere / capsule
 *        "half_height": hh,            // capsule
 *        "mass": kg, "friction": f, "restitution": e,
 *        "material_tag": u32, "collision_layer": u32, "collision_mask": u32,
 *        "static": false, "kinematic": false, "trigger": false
 *     },
 *     "render": {"primitive": "box"|"sphere"|"plane"|"cylinder", "material": 0..7}
 *   } ]
 * }
 */
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_guid.h"
#include "sage/sage_platform.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

/* =========================================================================
 * Minimal strict JSON DOM
 * =========================================================================*/
struct JVal {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
    bool b = false;
    double num = 0.0;
    bool is_uint = false;   /* exact non-negative integer literal (no '.', 'e') */
    uint64_t u64 = 0;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;

    const JVal* get(const char* key) const {
        if (type != OBJ) return nullptr;
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
};

struct JsonParser {
    const std::string& text;
    size_t pos = 0;
    std::string err;

    explicit JsonParser(const std::string& t) : text(t) {}

    void skip_ws() {
        while (pos < text.size() &&
               (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) {
            ++pos;
        }
    }

    bool fail(const char* message) {
        if (err.empty()) {
            err = std::string(message) + " at byte " + std::to_string(pos);
        }
        return false;
    }

    bool parse_string(std::string* out) {
        if (pos >= text.size() || text[pos] != '"') return fail("expected string");
        ++pos;
        out->clear();
        while (pos < text.size()) {
            char c = text[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= text.size()) return fail("unterminated escape");
                char e = text[pos++];
                switch (e) {
                    case '"': *out += '"'; break;
                    case '\\': *out += '\\'; break;
                    case '/': *out += '/'; break;
                    case 'b': *out += '\b'; break;
                    case 'f': *out += '\f'; break;
                    case 'n': *out += '\n'; break;
                    case 'r': *out += '\r'; break;
                    case 't': *out += '\t'; break;
                    default: return fail("unsupported string escape");
                }
                continue;
            }
            if ((unsigned char)c < 0x20) return fail("control character in string");
            *out += c;
        }
        return fail("unterminated string");
    }

    bool parse_value(JVal* out, int depth) {
        if (depth > 64) return fail("nesting too deep");
        skip_ws();
        if (pos >= text.size()) return fail("unexpected end of input");
        char c = text[pos];
        if (c == '{') {
            ++pos;
            out->type = JVal::OBJ;
            skip_ws();
            if (pos < text.size() && text[pos] == '}') { ++pos; return true; }
            for (;;) {
                std::string key;
                skip_ws();
                if (!parse_string(&key)) return false;
                for (const auto& kv : out->obj) {
                    if (kv.first == key) return fail("duplicate object key");
                }
                skip_ws();
                if (pos >= text.size() || text[pos] != ':') return fail("expected ':'");
                ++pos;
                JVal value;
                if (!parse_value(&value, depth + 1)) return false;
                out->obj.emplace_back(std::move(key), std::move(value));
                skip_ws();
                if (pos >= text.size()) return fail("unterminated object");
                if (text[pos] == ',') { ++pos; continue; }
                if (text[pos] == '}') { ++pos; return true; }
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            ++pos;
            out->type = JVal::ARR;
            skip_ws();
            if (pos < text.size() && text[pos] == ']') { ++pos; return true; }
            for (;;) {
                JVal value;
                if (!parse_value(&value, depth + 1)) return false;
                out->arr.push_back(std::move(value));
                skip_ws();
                if (pos >= text.size()) return fail("unterminated array");
                if (text[pos] == ',') { ++pos; continue; }
                if (text[pos] == ']') { ++pos; return true; }
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') {
            out->type = JVal::STR;
            return parse_string(&out->str);
        }
        if (text.compare(pos, 4, "true") == 0) {
            pos += 4; out->type = JVal::BOOL; out->b = true; return true;
        }
        if (text.compare(pos, 5, "false") == 0) {
            pos += 5; out->type = JVal::BOOL; out->b = false; return true;
        }
        if (text.compare(pos, 4, "null") == 0) {
            pos += 4; out->type = JVal::NUL; return true;
        }
        if (c == '-' || std::isdigit((unsigned char)c)) {
            size_t start = pos;
            char* end = nullptr;
            double v = std::strtod(text.c_str() + pos, &end);
            if (end == text.c_str() + pos || !std::isfinite(v)) return fail("invalid number");
            pos = (size_t)(end - text.c_str());
            out->type = JVal::NUM;
            out->num = v;
            /* Exact unsigned 64-bit integers (e.g. guid seeds above 2^53). */
            if (std::isdigit((unsigned char)c)) {
                bool digits_only = true;
                for (size_t k = start; k < pos; ++k) {
                    if (!std::isdigit((unsigned char)text[k])) { digits_only = false; break; }
                }
                if (digits_only && pos - start <= 19u) {
                    out->is_uint = true;
                    out->u64 = std::strtoull(text.c_str() + start, nullptr, 10);
                }
            }
            return true;
        }
        return fail("unexpected character");
    }
};

/* =========================================================================
 * Scene construction
 * =========================================================================*/
struct Cooker {
    std::string err;
    explicit Cooker() {}

    bool fail(const std::string& message) {
        err = message;
        return false;
    }

    bool num_array(const JVal* v, float* out, size_t count, const char* what) {
        if (!v || v->type != JVal::ARR || v->arr.size() != count) {
            return fail(std::string(what) + " must be an array of " + std::to_string(count) + " numbers");
        }
        for (size_t i = 0; i < count; ++i) {
            if (v->arr[i].type != JVal::NUM || !std::isfinite(v->arr[i].num) ||
                std::fabs(v->arr[i].num) > 1e6) {
                return fail(std::string(what) + " has an invalid number");
            }
            out[i] = (float)v->arr[i].num;
        }
        return true;
    }

    bool optional_number(const JVal* obj, const char* key, double def, double* out) {
        const JVal* v = obj ? obj->get(key) : nullptr;
        if (!v) { *out = def; return true; }
        if (v->type != JVal::NUM || !std::isfinite(v->num)) {
            return fail(std::string(key) + " must be a finite number");
        }
        *out = v->num;
        return true;
    }

    bool optional_bool(const JVal* obj, const char* key, bool def, bool* out) {
        const JVal* v = obj ? obj->get(key) : nullptr;
        if (!v) { *out = def; return true; }
        if (v->type != JVal::BOOL) return fail(std::string(key) + " must be a boolean");
        *out = v->b;
        return true;
    }

    bool cook(const JVal& root, std::vector<uint8_t>* out_bytes) {
        SageWorldConfig wcfg = sage_ecs_config_default();
        SageWorld* world = nullptr;
        const JVal* entities;
        uint64_t guid_seed = 0x4D4152424C450001ull;
        std::map<std::string, bool> seen_ids;
        uint32_t index = 0u;
        SageResult sr;
        uint8_t* bytes = nullptr;
        size_t size = 0u;

        if (root.type != JVal::OBJ) return fail("scene root must be an object");
        for (const auto& kv : root.obj) {
            if (kv.first != "version" && kv.first != "guid_seed" && kv.first != "entities") {
                return fail("unknown scene property '" + kv.first + "'");
            }
        }
        {
            const JVal* v = root.get("version");
            if (!v || v->type != JVal::NUM || v->num != 1.0) return fail("scene version must be 1");
        }
        {
            const JVal* v = root.get("guid_seed");
            if (v) {
                if (v->type != JVal::NUM) {
                    return fail("guid_seed must be a non-negative integer");
                }
                if (v->is_uint) {
                    guid_seed = v->u64;
                } else if (v->num >= 0.0 && v->num == std::floor(v->num) && v->num <= 9007199254740991.0) {
                    guid_seed = (uint64_t)v->num;
                } else {
                    return fail("guid_seed must be an exact non-negative integer");
                }
            }
        }
        entities = root.get("entities");
        if (!entities || entities->type != JVal::ARR || entities->arr.empty()) {
            return fail("scene requires a non-empty entities array");
        }
        wcfg.max_entities = (uint32_t)entities->arr.size() + 16u;
        world = sage_ecs_world_create(&wcfg);
        if (!world) return fail("cannot create scene world");

        for (const JVal& ent : entities->arr) {
            const JVal* id;
            const JVal* guid_v;
            const JVal* label_v;
            const JVal* tags_v;
            SageEntity e;
            SageGuid guid;
            SageTransform tf;

            if (ent.type != JVal::OBJ) { sage_ecs_world_destroy(world); return fail("entity must be an object"); }
            for (const auto& kv : ent.obj) {
                if (kv.first != "id" && kv.first != "guid" && kv.first != "label" && kv.first != "tags" &&
                    kv.first != "transform" && kv.first != "physics" && kv.first != "render") {
                    sage_ecs_world_destroy(world);
                    return fail("unknown entity property '" + kv.first + "'");
                }
            }
            id = ent.get("id");
            if (!id || id->type != JVal::STR || id->str.empty() || id->str.size() > 63u) {
                sage_ecs_world_destroy(world);
                return fail("entity requires an id (1..63 bytes)");
            }
            if (!seen_ids.emplace(id->str, true).second) {
                sage_ecs_world_destroy(world);
                return fail("duplicate entity id '" + id->str + "'");
            }
            guid_v = ent.get("guid");
            if (guid_v) {
                const std::string& s = guid_v->str;
                size_t dash;
                char* end = nullptr;
                if (guid_v->type != JVal::STR) { sage_ecs_world_destroy(world); return fail("guid must be a string"); }
                dash = s.find('-');
                if (dash == std::string::npos || dash == 0 || dash > 16u || s.size() - dash - 1 > 16u) {
                    sage_ecs_world_destroy(world);
                    return fail("guid must be 'hhhhhhhhhhhhhhhh-llllllllllllllll'");
                }
                guid.hi = std::strtoull(s.substr(0, dash).c_str(), &end, 16);
                if (!end || *end != '\0') { sage_ecs_world_destroy(world); return fail("guid high word is not hex"); }
                guid.lo = std::strtoull(s.substr(dash + 1).c_str(), &end, 16);
                if (!end || *end != '\0') { sage_ecs_world_destroy(world); return fail("guid low word is not hex"); }
                if (guid.lo == 0u && guid.hi == 0u) { sage_ecs_world_destroy(world); return fail("guid must be nonzero"); }
            } else {
                guid = sage_guid_from_name(id->str.c_str(), guid_seed);
            }
            if (sage_ecs_entity_find_by_guid(world, guid) != SAGE_NULL_ENTITY) {
                sage_ecs_world_destroy(world);
                return fail("duplicate entity guid for '" + id->str + "'");
            }
            e = sage_ecs_entity_create_with_guid(world, guid);
            if (e == SAGE_NULL_ENTITY) { sage_ecs_world_destroy(world); return fail("entity creation failed"); }

            label_v = ent.get("label");
            if (label_v) {
                if (label_v->type != JVal::STR || label_v->str.size() > 63u) {
                    sage_ecs_world_destroy(world);
                    return fail("label must be a string of at most 63 bytes");
                }
                (void)sage_ecs_entity_set_label(world, e, label_v->str.c_str());
            }
            tags_v = ent.get("tags");
            if (tags_v) {
                if (tags_v->type != JVal::ARR) { sage_ecs_world_destroy(world); return fail("tags must be an array"); }
                for (const JVal& tag : tags_v->arr) {
                    if (tag.type != JVal::STR || tag.str.empty() || tag.str.size() > 63u) {
                        sage_ecs_world_destroy(world);
                        return fail("tag must be a non-empty string");
                    }
                    (void)sage_ecs_entity_add_tag(world, e, tag.str.c_str());
                }
            }

            /* Transform (defaults: identity). */
            sage_transform_identity(&tf);
            {
                const JVal* tr = ent.get("transform");
                if (tr) {
                    if (tr->type != JVal::OBJ) { sage_ecs_world_destroy(world); return fail("transform must be an object"); }
                    for (const auto& kv : tr->obj) {
                        if (kv.first != "position" && kv.first != "rotation" && kv.first != "scale") {
                            sage_ecs_world_destroy(world);
                            return fail("unknown transform property '" + kv.first + "'");
                        }
                    }
                    if (!num_array(tr->get("position"), tf.position_m, 3, "transform.position") ||
                        !num_array(tr->get("rotation"), tf.rotation_xyzw, 4, "transform.rotation") ||
                        !num_array(tr->get("scale"), tf.scale, 3, "transform.scale")) {
                        sage_ecs_world_destroy(world);
                        return false;
                    }
                }
                (void)sage_ecs_transform_set(world, e, &tf);
            }

            /* Physics body. */
            {
                const JVal* ph = ent.get("physics");
                if (ph) {
                    SagePhysicsBody body;
                    bool is_static = false, kinematic = false, trigger = false;
                    double mass = 1.0, friction = 0.5, restitution = 0.0, tag = 0.0;
                    double layer = 0.0, mask = 0.0;
                    const JVal* shape_v = ph->get("shape");
                    if (ph->type != JVal::OBJ || !shape_v || shape_v->type != JVal::STR) {
                        sage_ecs_world_destroy(world);
                        return fail("physics requires a shape string");
                    }
                    std::memset(&body, 0, sizeof(body));
                    for (const auto& kv : ph->obj) {
                        if (kv.first != "shape" && kv.first != "half_extents" && kv.first != "radius" &&
                            kv.first != "half_height" && kv.first != "mass" && kv.first != "friction" &&
                            kv.first != "restitution" && kv.first != "material_tag" && kv.first != "static" &&
                            kv.first != "kinematic" && kv.first != "trigger" &&
                            kv.first != "collision_layer" && kv.first != "collision_mask") {
                            sage_ecs_world_destroy(world);
                            return fail("unknown physics property '" + kv.first + "'");
                        }
                    }
                    if (!optional_bool(ph, "static", false, &is_static) ||
                        !optional_bool(ph, "kinematic", false, &kinematic) ||
                        !optional_bool(ph, "trigger", false, &trigger) ||
                        !optional_number(ph, "mass", 1.0, &mass) ||
                        !optional_number(ph, "friction", 0.5, &friction) ||
                        !optional_number(ph, "restitution", 0.0, &restitution) ||
                        !optional_number(ph, "material_tag", 0.0, &tag) ||
                        !optional_number(ph, "collision_layer", 0.0, &layer) ||
                        !optional_number(ph, "collision_mask", 0.0, &mask)) {
                        sage_ecs_world_destroy(world);
                        return false;
                    }
                    if (is_static && kinematic) {
                        sage_ecs_world_destroy(world);
                        return fail("physics cannot be both static and kinematic");
                    }
                    body.flags = (is_static ? SAGE_PHYSICS_BODY_STATIC : 0u) |
                                 (kinematic ? SAGE_PHYSICS_BODY_KINEMATIC : 0u) |
                                 (trigger ? SAGE_PHYSICS_BODY_TRIGGER : 0u);
                    body.mass_kg = (float)mass;
                    body.friction = (float)friction;
                    body.restitution = (float)restitution;
                    body.material_tag = (uint32_t)tag;
                    body.collision_layer = (uint32_t)layer;
                    body.collision_mask = (uint32_t)mask;
                    if (shape_v->str == "box") {
                        float he[3];
                        if (!num_array(ph->get("half_extents"), he, 3, "physics.half_extents")) {
                            sage_ecs_world_destroy(world);
                            return false;
                        }
                        if (he[0] <= 0.0f || he[1] <= 0.0f || he[2] <= 0.0f) {
                            sage_ecs_world_destroy(world);
                            return fail("box half_extents must be positive");
                        }
                        body.shape = SAGE_PHYSICS_SHAPE_BOX;
                        body.dimensions_m[0] = he[0];
                        body.dimensions_m[1] = he[1];
                        body.dimensions_m[2] = he[2];
                    } else if (shape_v->str == "sphere") {
                        double radius = 0.0;
                        if (!optional_number(ph, "radius", 0.0, &radius) || radius <= 0.0) {
                            sage_ecs_world_destroy(world);
                            return fail("sphere physics requires a positive radius");
                        }
                        body.shape = SAGE_PHYSICS_SHAPE_SPHERE;
                        body.dimensions_m[0] = (float)radius;
                    } else if (shape_v->str == "capsule") {
                        double radius = 0.0, half_height = 0.0;
                        if (!optional_number(ph, "radius", 0.0, &radius) ||
                            !optional_number(ph, "half_height", 0.0, &half_height) ||
                            radius <= 0.0 || half_height < 0.0) {
                            sage_ecs_world_destroy(world);
                            return fail("capsule physics requires radius > 0 and half_height >= 0");
                        }
                        body.shape = SAGE_PHYSICS_SHAPE_CAPSULE;
                        body.dimensions_m[0] = (float)radius;
                        body.dimensions_m[1] = (float)half_height;
                    } else {
                        sage_ecs_world_destroy(world);
                        return fail("unsupported physics shape '" + shape_v->str + "'");
                    }
                    if (!is_static && !kinematic && mass <= 0.0) {
                        sage_ecs_world_destroy(world);
                        return fail("dynamic physics body requires positive mass");
                    }
                    (void)sage_ecs_physics_body_set(world, e, &body);
                }
            }

            /* Render binding: primitive kind in shader_id, palette index in material_id. */
            {
                const JVal* rv = ent.get("render");
                if (rv) {
                    SageRenderBinding rb;
                    const JVal* prim = rv->get("primitive");
                    double material = 0.0;
                    std::memset(&rb, 0, sizeof(rb));
                    if (rv->type != JVal::OBJ || !prim || prim->type != JVal::STR) {
                        sage_ecs_world_destroy(world);
                        return fail("render requires a primitive string");
                    }
                    for (const auto& kv : rv->obj) {
                        if (kv.first != "primitive" && kv.first != "material") {
                            sage_ecs_world_destroy(world);
                            return fail("unknown render property '" + kv.first + "'");
                        }
                    }
                    if (!optional_number(rv, "material", 0.0, &material) ||
                        material < 0.0 || material > 255.0 || material != std::floor(material)) {
                        sage_ecs_world_destroy(world);
                        return fail("render.material must be an integer palette index");
                    }
                    if (prim->str == "box") rb.shader_id = 0u;
                    else if (prim->str == "sphere") rb.shader_id = 1u;
                    else if (prim->str == "plane") rb.shader_id = 2u;
                    else if (prim->str == "cylinder") rb.shader_id = 3u;
                    else {
                        sage_ecs_world_destroy(world);
                        return fail("unsupported render primitive '" + prim->str + "'");
                    }
                    rb.material_id = (uint32_t)material;
                    (void)sage_ecs_render_binding_set(world, e, &rb);
                }
            }
            ++index;
        }

        sr = sage_scene_serialize(world, nullptr, &bytes, &size);
        sage_ecs_world_destroy(world);
        if (sr != SAGE_OK || !bytes || size == 0u) {
            return fail("scene serialization failed (" + std::to_string((int)sr) + ")");
        }
        out_bytes->assign(bytes, bytes + size);
        sage_free(nullptr, bytes);
        return true;
    }
};

std::string read_file(const char* path) {
    FILE* f = std::fopen(path, "rb");
    std::string out;
    char buf[4096];
    size_t n;
    if (!f) return out;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}

} /* namespace */

int main(int argc, char** argv) {
    const char* input;
    const char* output;
    if (argc < 3) {
        std::fprintf(stderr, "usage: sage_scene_cook <scene.json> <out.sagebin>\n");
        return 2;
    }
    input = argv[1];
    output = argv[2];
    {
        std::string text = read_file(input);
        JVal root;
        JsonParser parser(text);
        Cooker cooker;
        std::vector<uint8_t> bytes;
        if (text.empty()) {
            std::fprintf(stderr, "sage_scene_cook: cannot read %s\n", input);
            return 1;
        }
        if (!parser.parse_value(&root, 0)) {
            std::fprintf(stderr, "sage_scene_cook: %s: %s\n", input, parser.err.c_str());
            return 1;
        }
        parser.skip_ws();
        if (parser.pos != text.size()) {
            std::fprintf(stderr, "sage_scene_cook: %s: trailing data at byte %zu\n", input, parser.pos);
            return 1;
        }
        if (!cooker.cook(root, &bytes)) {
            std::fprintf(stderr, "sage_scene_cook: %s: %s\n", input, cooker.err.c_str());
            return 1;
        }
        {
            FILE* f = std::fopen(output, "wb");
            if (!f || std::fwrite(bytes.data(), 1, bytes.size(), f) != bytes.size()) {
                std::fprintf(stderr, "sage_scene_cook: cannot write %s\n", output);
                if (f) std::fclose(f);
                return 1;
            }
            std::fclose(f);
            std::printf("sage_scene_cook: %s -> %s (%zu bytes)\n", input, output, bytes.size());
        }
    }
    return 0;
}
