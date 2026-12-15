/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/component.h"
#include "waka/container.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct WakaInstanceSlot {
    WakaOwnerId owner;
    WakaGuid guid;
} WakaInstanceSlot;

typedef struct WakaOwnerBucket {
    WakaOwnerId owner; /* 0 = empty (WAKA_OWNER_WORLD is forbidden as an instance owner) */
    uint32_t slot;
} WakaOwnerBucket;

typedef struct WakaSchemaPool {
    WakaComponentSchema schema;
    WakaInstanceSlot* slots;
    unsigned char* data;
    size_t count, cap;
    WakaOwnerBucket* index;
    size_t index_cap; /* power of two */
} WakaSchemaPool;

struct WakaComponentPool {
    WakaHostOps host;
    size_t used, cap;
    WakaSchemaPool* schemas;
    size_t schema_count, schema_cap;
    char* strs;
    size_t str_size, str_cap;
};

static void* pool_alloc(WakaComponentPool* p, size_t n) {
    if (!n) return NULL;
    if (n > p->cap - p->used) return NULL;
    void* ptr = p->host.alloc(n, p->host.user);
    if (ptr) p->used += n;
    return ptr;
}

static void* pool_realloc(WakaComponentPool* p, void* ptr, size_t old_n, size_t new_n) {
    if (!ptr) old_n = 0;
    if (!new_n) {
        if (ptr) { p->host.free(ptr, p->host.user); p->used -= old_n; }
        return NULL;
    }
    if (new_n > p->cap - (p->used - old_n)) return NULL;
    void* next = ptr ? p->host.realloc(ptr, new_n, p->host.user)
                     : p->host.alloc(new_n, p->host.user);
    if (next) p->used = p->used - old_n + new_n;
    return next;
}

static void pool_free(WakaComponentPool* p, void* ptr, size_t old_n) {
    if (ptr) { p->host.free(ptr, p->host.user); p->used -= old_n; }
}

static uint64_t fnv1a_64(const void* data, size_t len) {
    const unsigned char* b = (const unsigned char*)data;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < len; ++i) { h ^= b[i]; h *= UINT64_C(1099511628211); }
    return h;
}

uint32_t waka_schema_field_size(WakaSchemaFieldType type) {
    switch (type) {
    case WAKA_FIELD_U32: case WAKA_FIELD_I32: case WAKA_FIELD_F32:
    case WAKA_FIELD_STR: case WAKA_FIELD_BOOL:
    case WAKA_FIELD_ENUM_U32: case WAKA_FIELD_FLAGS_U32: return 4u;
    case WAKA_FIELD_U64: case WAKA_FIELD_I64: case WAKA_FIELD_F64:
    case WAKA_FIELD_VEC2: return 8u;
    case WAKA_FIELD_VEC3: case WAKA_FIELD_COLOR_RGB: return 12u;
    case WAKA_FIELD_VEC4: case WAKA_FIELD_QUAT: case WAKA_FIELD_COLOR_RGBA:
    case WAKA_FIELD_GUID: case WAKA_FIELD_ASSET_REF: return 16u;
    default: return 0u;
    }
}

static uint32_t field_align(WakaSchemaFieldType type) {
    uint32_t sz = waka_schema_field_size(type);
    if (sz >= 8u && type != WAKA_FIELD_VEC2 && type != WAKA_FIELD_VEC3 &&
        type != WAKA_FIELD_VEC4 && type != WAKA_FIELD_QUAT &&
        type != WAKA_FIELD_COLOR_RGB && type != WAKA_FIELD_COLOR_RGBA) return 8u;
    return 4u;
}

static uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }

static uint32_t pool_intern_str(WakaComponentPool* p, const char* s) {
    if (!s) return WAKA_SCHEMA_NO_STRING;
    size_t len = strlen(s) + 1u;
    if (p->str_size + len > p->str_cap) {
        size_t ncap = p->str_cap ? p->str_cap * 2u : 256u;
        while (ncap < p->str_size + len) ncap *= 2u;
        char* ns = (char*)pool_realloc(p, p->strs, p->str_cap, ncap);
        if (!ns) return WAKA_SCHEMA_NO_STRING;
        p->strs = ns; p->str_cap = ncap;
    }
    uint32_t off = (uint32_t)p->str_size;
    memcpy(p->strs + off, s, len);
    p->str_size += len;
    return off;
}

WakaComponentPool* waka_pool_create(const WakaHostOps* h, size_t cap) {
    if (!h || h->abi_version != WAKA_ABI_VERSION || h->struct_size < sizeof(*h)
        || !h->alloc || !h->realloc || !h->free || cap < sizeof(WakaComponentPool)) return NULL;
    WakaComponentPool* p = (WakaComponentPool*)h->alloc(sizeof(WakaComponentPool), h->user);
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->host = *h; p->cap = cap; p->used = sizeof(WakaComponentPool);
    return p;
}

void waka_pool_destroy(WakaComponentPool* p) {
    if (!p) return;
    WakaHostOps h = p->host;
    for (size_t i = 0; i < p->schema_count; ++i) {
        WakaSchemaPool* sp = &p->schemas[i];
        pool_free(p, sp->slots, sp->cap * sizeof(WakaInstanceSlot));
        pool_free(p, sp->data, sp->cap * sp->schema.stride);
        pool_free(p, sp->index, sp->index_cap * sizeof(WakaOwnerBucket));
    }
    pool_free(p, p->schemas, p->schema_cap * sizeof(WakaSchemaPool));
    pool_free(p, p->strs, p->str_cap);
    h.free(p, h.user);
}

size_t waka_pool_memory(const WakaComponentPool* p) { return p ? p->used : 0u; }

/* ---------- Minimal deterministic JSON scanner for SCHM / META chunks ---------- */

typedef struct JsonCursor { const char* s; size_t pos, len; } JsonCursor;

static void jskip(JsonCursor* c) {
    while (c->pos < c->len && (c->s[c->pos] == ' ' || c->s[c->pos] == '\t' || c->s[c->pos] == '\n' || c->s[c->pos] == '\r'))
        c->pos++;
}

static int jmatch(JsonCursor* c, char ch) {
    jskip(c);
    if (c->pos < c->len && c->s[c->pos] == ch) { c->pos++; return 1; }
    return 0;
}

static int jstr(JsonCursor* c, char* out, size_t out_sz) {
    jskip(c);
    if (c->pos >= c->len || c->s[c->pos] != '"') return 0;
    c->pos++;
    size_t w = 0;
    while (c->pos < c->len) {
        char ch = c->s[c->pos++];
        if (ch == '"') { if (out && out_sz) out[w < out_sz ? w : out_sz - 1] = '\0'; return 1; }
        if (ch == '\\' && c->pos < c->len) {
            char e = c->s[c->pos++];
            if (e == 'u' && c->pos + 4 <= c->len) { c->pos += 4; ch = '?'; }
            else if (e == 'n') ch = '\n';
            else if (e == 't') ch = '\t';
            else if (e == 'r') ch = '\r';
            else ch = e;
        }
        if (out && w + 1 < out_sz) out[w++] = ch;
    }
    return 0;
}

static int jnum(JsonCursor* c, double* out) {
    jskip(c);
    if (c->pos >= c->len) return 0;
    char buf[64]; size_t w = 0;
    while (c->pos < c->len && w + 1 < sizeof(buf)) {
        char ch = c->s[c->pos];
        if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.' || ch == 'e' || ch == 'E') {
            buf[w++] = ch; c->pos++;
        } else break;
    }
    if (!w) return 0;
    buf[w] = '\0';
    char* endp = NULL;
    double v = strtod(buf, &endp);
    if (!endp || *endp != '\0') return 0;
    if (out) *out = v;
    return 1;
}

static int jbool(JsonCursor* c, int* out) {
    jskip(c);
    if (c->pos + 4 <= c->len && memcmp(c->s + c->pos, "true", 4) == 0) { c->pos += 4; if (out) *out = 1; return 1; }
    if (c->pos + 5 <= c->len && memcmp(c->s + c->pos, "false", 5) == 0) { c->pos += 5; if (out) *out = 0; return 1; }
    return 0;
}

static int jnull(JsonCursor* c) {
    jskip(c);
    if (c->pos + 4 <= c->len && memcmp(c->s + c->pos, "null", 4) == 0) { c->pos += 4; return 1; }
    return 0;
}

static int jskip_value(JsonCursor* c);

static int jskip_value(JsonCursor* c) {
    jskip(c);
    if (c->pos >= c->len) return 0;
    char ch = c->s[c->pos];
    if (ch == '"') return jstr(c, NULL, 0);
    if (ch == '{') {
        c->pos++;
        if (jmatch(c, '}')) return 1;
        do {
            if (!jstr(c, NULL, 0) || !jmatch(c, ':') || !jskip_value(c)) return 0;
        } while (jmatch(c, ','));
        return jmatch(c, '}');
    }
    if (ch == '[') {
        c->pos++;
        if (jmatch(c, ']')) return 1;
        do { if (!jskip_value(c)) return 0; } while (jmatch(c, ','));
        return jmatch(c, ']');
    }
    if (jbool(c, NULL) || jnull(c) || jnum(c, NULL)) return 1;
    return 0;
}

static WakaSchemaFieldType parse_schema_type_name(const char* s) {
    if (strcmp(s, "U32") == 0) return WAKA_FIELD_U32;
    if (strcmp(s, "I32") == 0) return WAKA_FIELD_I32;
    if (strcmp(s, "F32") == 0) return WAKA_FIELD_F32;
    if (strcmp(s, "STR") == 0) return WAKA_FIELD_STR;
    if (strcmp(s, "U64") == 0) return WAKA_FIELD_U64;
    if (strcmp(s, "BOOL") == 0) return WAKA_FIELD_BOOL;
    if (strcmp(s, "I64") == 0) return WAKA_FIELD_I64;
    if (strcmp(s, "F64") == 0) return WAKA_FIELD_F64;
    if (strcmp(s, "VEC2") == 0) return WAKA_FIELD_VEC2;
    if (strcmp(s, "VEC3") == 0) return WAKA_FIELD_VEC3;
    if (strcmp(s, "VEC4") == 0) return WAKA_FIELD_VEC4;
    if (strcmp(s, "QUAT") == 0) return WAKA_FIELD_QUAT;
    if (strcmp(s, "COLOR_RGB") == 0) return WAKA_FIELD_COLOR_RGB;
    if (strcmp(s, "COLOR_RGBA") == 0) return WAKA_FIELD_COLOR_RGBA;
    if (strcmp(s, "ENUM_U32") == 0) return WAKA_FIELD_ENUM_U32;
    if (strcmp(s, "FLAGS_U32") == 0) return WAKA_FIELD_FLAGS_U32;
    if (strcmp(s, "GUID") == 0) return WAKA_FIELD_GUID;
    if (strcmp(s, "ASSET_REF") == 0) return WAKA_FIELD_ASSET_REF;
    return (WakaSchemaFieldType)0;
}

static void finalize_schema_layout(WakaComponentSchema* sc) {
    /* Offset 0..7 holds uint64_t present_mask for up to 64 fields. */
    uint32_t off = 8u;
    uint64_t sig = UINT64_C(0x57414B415343484D);
    sc->name_hash = fnv1a_64(sc->name, strlen(sc->name));
    sc->base_name_hash = sc->base_name[0] ? fnv1a_64(sc->base_name, strlen(sc->base_name)) : 0u;
    sig ^= sc->name_hash;
    for (uint32_t i = 0; i < sc->field_count; ++i) {
        WakaComponentFieldDesc* f = &sc->fields[i];
        f->name_hash = fnv1a_64(f->name, strlen(f->name));
        f->size = waka_schema_field_size(f->type);
        off = align_up(off, field_align(f->type));
        f->offset = off;
        off += f->size;
        if (f->readonly) f->hint_flags |= WAKA_HINT_READONLY;
        if (!f->editable) f->hint_flags |= WAKA_HINT_HIDDEN;
        if (f->has_range) f->hint_flags |= WAKA_HINT_SLIDER;
        if (f->asset_filter[0]) f->hint_flags |= WAKA_HINT_ASSET_TYPE_FILTER;
        sig = (sig * UINT64_C(1099511628211)) ^ f->name_hash ^ ((uint64_t)f->type << 32u) ^ f->offset;
    }
    sc->stride = align_up(off, 8u);
    sc->layout_sig = sig;
}

static int apply_meta_json(WakaComponentPool* pool, const char* json, size_t len) {
    JsonCursor c = { json, 0, len };
    if (!jmatch(&c, '[')) return 1;
    if (jmatch(&c, ']')) return 0;
    do {
        if (!jmatch(&c, '{')) return 1;
        char comp_name[64] = {0};
        WakaSchemaPool* sp = NULL;
        if (!jmatch(&c, '}')) {
            do {
                char key[32] = {0};
                if (!jstr(&c, key, sizeof(key)) || !jmatch(&c, ':')) return 1;
                if (strcmp(key, "name") == 0) {
                    if (!jstr(&c, comp_name, sizeof(comp_name))) return 1;
                    for (size_t i = 0; i < pool->schema_count; ++i)
                        if (strcmp(pool->schemas[i].schema.name, comp_name) == 0) { sp = &pool->schemas[i]; break; }
                } else if (strcmp(key, "fields") == 0) {
                    if (!jmatch(&c, '[')) return 1;
                    if (!jmatch(&c, ']')) {
                        do {
                            if (!jmatch(&c, '{')) return 1;
                            WakaComponentFieldDesc tmp;
                            memset(&tmp, 0, sizeof(tmp));
                            if (!jmatch(&c, '}')) {
                                do {
                                    char fk[32] = {0};
                                    if (!jstr(&c, fk, sizeof(fk)) || !jmatch(&c, ':')) return 1;
                                    if (strcmp(fk, "name") == 0) { if (!jstr(&c, tmp.name, sizeof(tmp.name))) return 1; }
                                    else if (strcmp(fk, "editable") == 0) { int b = 0; if (!jbool(&c, &b)) return 1; tmp.editable = (uint8_t)b; }
                                    else if (strcmp(fk, "readonly") == 0) { int b = 0; if (!jbool(&c, &b)) return 1; tmp.readonly = (uint8_t)b; }
                                    else if (strcmp(fk, "range") == 0) {
                                        if (!jmatch(&c, '[') || !jnum(&c, &tmp.min_value) || !jmatch(&c, ',') || !jnum(&c, &tmp.max_value) || !jmatch(&c, ']')) return 1;
                                        tmp.has_range = 1;
                                    } else if (strcmp(fk, "step") == 0) {
                                        if (!jnum(&c, &tmp.step)) return 1;
                                        tmp.has_step = 1;
                                    } else if (strcmp(fk, "units") == 0) { if (!jstr(&c, tmp.units, sizeof(tmp.units))) return 1; }
                                    else if (strcmp(fk, "tooltip") == 0) { if (!jstr(&c, tmp.tooltip, sizeof(tmp.tooltip))) return 1; }
                                    else if (strcmp(fk, "category") == 0) { if (!jstr(&c, tmp.category, sizeof(tmp.category))) return 1; }
                                    else if (strcmp(fk, "asset_filter") == 0) { if (!jstr(&c, tmp.asset_filter, sizeof(tmp.asset_filter))) return 1; }
                                    else if (strcmp(fk, "color") == 0) {
                                        char cs[16] = {0}; if (!jstr(&c, cs, sizeof(cs))) return 1;
                                        if (strcmp(cs, "srgb") == 0) tmp.hint_flags |= WAKA_HINT_COLOR_SRGB;
                                        else if (strcmp(cs, "linear") == 0) tmp.hint_flags |= WAKA_HINT_COLOR_LINEAR;
                                        else if (strcmp(cs, "hdr") == 0) tmp.hint_flags |= WAKA_HINT_COLOR_HDR;
                                    } else if (strcmp(fk, "enum_choices") == 0) {
                                        if (!jmatch(&c, '[')) return 1;
                                        if (!jmatch(&c, ']')) {
                                            do {
                                                char choice[32] = {0};
                                                if (!jstr(&c, choice, sizeof(choice))) return 1;
                                                if (tmp.enum_count < WAKA_MAX_ENUM_CHOICES) {
                                                    snprintf(tmp.enum_choices[tmp.enum_count], sizeof(tmp.enum_choices[0]), "%s", choice);
                                                    tmp.enum_count++;
                                                }
                                            } while (jmatch(&c, ','));
                                            if (!jmatch(&c, ']')) return 1;
                                        }
                                    } else {
                                        if (!jskip_value(&c)) return 1;
                                    }
                                } while (jmatch(&c, ','));
                                if (!jmatch(&c, '}')) return 1;
                            }
                            if (sp) {
                                int fi = waka_pool_find_field(&sp->schema, tmp.name);
                                if (fi >= 0) {
                                    WakaComponentFieldDesc* dst = &sp->schema.fields[fi];
                                    dst->has_range = tmp.has_range; dst->min_value = tmp.min_value; dst->max_value = tmp.max_value;
                                    dst->has_step = tmp.has_step; dst->step = tmp.step;
                                    dst->hint_flags |= tmp.hint_flags;
                                    snprintf(dst->units, sizeof(dst->units), "%s", tmp.units);
                                    snprintf(dst->tooltip, sizeof(dst->tooltip), "%s", tmp.tooltip);
                                    snprintf(dst->category, sizeof(dst->category), "%s", tmp.category);
                                    snprintf(dst->asset_filter, sizeof(dst->asset_filter), "%s", tmp.asset_filter);
                                    dst->enum_count = tmp.enum_count;
                                    memcpy(dst->enum_choices, tmp.enum_choices, sizeof(dst->enum_choices));
                                    /* Map string enum default onto its ordinal if present */
                                    if (dst->type == WAKA_FIELD_ENUM_U32 && dst->default_str[0]) {
                                        for (uint32_t k = 0; k < dst->enum_count; ++k)
                                            if (strcmp(dst->enum_choices[k], dst->default_str) == 0) { dst->default_u32 = k; break; }
                                    }
                                }
                            }
                        } while (jmatch(&c, ','));
                        if (!jmatch(&c, ']')) return 1;
                    }
                } else {
                    if (!jskip_value(&c)) return 1;
                }
            } while (jmatch(&c, ','));
            if (!jmatch(&c, '}')) return 1;
        }
        if (sp) finalize_schema_layout(&sp->schema);
    } while (jmatch(&c, ','));
    return jmatch(&c, ']') ? 0 : 1;
}

static uint64_t read_le64(const unsigned char* p) {
    uint64_t v = 0; for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8u * i); return v;
}
static uint32_t read_le32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void write_le32(unsigned char* p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> (8u * i));
}
static void write_le64(unsigned char* p, uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) p[i] = (unsigned char)(v >> (8u * i));
}

int waka_pool_register_container(WakaComponentPool* pool, const void* container, size_t size) {
    if (!pool || !container || size < 16u) return -1;
    const unsigned char* b = (const unsigned char*)container;
    if (memcmp(b, "SAGEWAK1", 8) != 0) return -1;
    uint32_t count = read_le32(b + 12);
    if (count < 5u || count > 8u || size < 16u + 24u * count) return -1;
    const char* schm = NULL; size_t schm_len = 0;
    const char* meta = NULL; size_t meta_len = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char* row = b + 16u + 24u * i;
        uint64_t off = read_le64(row + 8), len = read_le64(row + 16);
        if (off > size || len > size - off) return -1;
        if (memcmp(row, "SCHM", 4) == 0) { schm = (const char*)(b + off); schm_len = (size_t)len; }
        else if (memcmp(row, "META", 4) == 0) { meta = (const char*)(b + off); meta_len = (size_t)len; }
    }
    if (!schm) return -1;

    JsonCursor c = { schm, 0, schm_len };
    if (!jmatch(&c, '[')) return -1;
    if (jmatch(&c, ']')) return 0;
    int registered = 0;
    do {
        if (!jmatch(&c, '{')) return -1;
        WakaComponentSchema sc;
        memset(&sc, 0, sizeof(sc));
        if (!jmatch(&c, '}')) {
            do {
                char key[32] = {0};
                if (!jstr(&c, key, sizeof(key)) || !jmatch(&c, ':')) return -1;
                if (strcmp(key, "name") == 0) { if (!jstr(&c, sc.name, sizeof(sc.name))) return -1; }
                else if (strcmp(key, "base") == 0) { if (!jstr(&c, sc.base_name, sizeof(sc.base_name))) return -1; }
                else if (strcmp(key, "ancestors") == 0) {
                    if (!jmatch(&c, '[')) return -1;
                    if (!jmatch(&c, ']')) {
                        do {
                            char an[64] = {0};
                            if (!jstr(&c, an, sizeof(an))) return -1;
                            if (sc.ancestor_count < WAKA_MAX_COMPONENT_ANCESTORS) {
                                snprintf(sc.ancestors[sc.ancestor_count], sizeof(sc.ancestors[0]), "%s", an);
                                sc.ancestor_count++;
                            }
                        } while (jmatch(&c, ','));
                        if (!jmatch(&c, ']')) return -1;
                    }
                } else if (strcmp(key, "fields") == 0) {
                    if (!jmatch(&c, '[')) return -1;
                    if (!jmatch(&c, ']')) {
                        do {
                            if (!jmatch(&c, '{')) return -1;
                            if (sc.field_count >= WAKA_MAX_COMPONENT_FIELDS) return -1;
                            WakaComponentFieldDesc* f = &sc.fields[sc.field_count++];
                            memset(f, 0, sizeof(*f));
                            f->default_present = 1;
                            if (!jmatch(&c, '}')) {
                                do {
                                    char fk[32] = {0};
                                    if (!jstr(&c, fk, sizeof(fk)) || !jmatch(&c, ':')) return -1;
                                    if (strcmp(fk, "name") == 0) { if (!jstr(&c, f->name, sizeof(f->name))) return -1; }
                                    else if (strcmp(fk, "schema_type") == 0) {
                                        char tn[32] = {0}; if (!jstr(&c, tn, sizeof(tn))) return -1;
                                        f->type = parse_schema_type_name(tn);
                                    } else if (strcmp(fk, "nullable") == 0) { int v = 0; if (!jbool(&c, &v)) return -1; f->nullable = (uint8_t)v; }
                                    else if (strcmp(fk, "var") == 0) { int v = 0; if (!jbool(&c, &v)) return -1; f->is_var = (uint8_t)v; }
                                    else if (strcmp(fk, "editable") == 0) { int v = 0; if (!jbool(&c, &v)) return -1; f->editable = (uint8_t)v; }
                                    else if (strcmp(fk, "readonly") == 0) { int v = 0; if (!jbool(&c, &v)) return -1; f->readonly = (uint8_t)v; }
                                    else if (strcmp(fk, "default") == 0) {
                                        jskip(&c);
                                        if (jnull(&c)) { f->default_present = 0; }
                                        else if (jbool(&c, &f->default_bool)) { f->default_present = 1; }
                                        else if (jnum(&c, &f->default_f64)) {
                                            f->default_present = 1;
                                            /* F64 defaults may be negative/fractional; converting
                                             * every numeric default to u32 is undefined for -1. */
                                            if (isfinite(f->default_f64) && f->default_f64 >= 0.0 &&
                                                f->default_f64 <= 4294967295.0 && floor(f->default_f64) == f->default_f64)
                                                f->default_u32 = (uint32_t)f->default_f64;
                                            else if (f->type == WAKA_FIELD_U32 || f->type == WAKA_FIELD_ENUM_U32 || f->type == WAKA_FIELD_FLAGS_U32)
                                                return -1;
                                        }
                                        else if (jstr(&c, f->default_str, sizeof(f->default_str))) { f->default_present = 1; }
                                        else if (!jskip_value(&c)) return -1;
                                    } else {
                                        if (!jskip_value(&c)) return -1;
                                    }
                                } while (jmatch(&c, ','));
                                if (!jmatch(&c, '}')) return -1;
                            }
                        } while (jmatch(&c, ','));
                        if (!jmatch(&c, ']')) return -1;
                    }
                } else {
                    if (!jskip_value(&c)) return -1;
                }
            } while (jmatch(&c, ','));
            if (!jmatch(&c, '}')) return -1;
        }
        finalize_schema_layout(&sc);
        /* Skip if already registered with identical layout */
        const WakaComponentSchema* ex = waka_pool_find_schema(pool, sc.name);
        if (ex) {
            if (ex->layout_sig != sc.layout_sig) return -1;
            continue;
        }
        if (pool->schema_count == pool->schema_cap) {
            size_t ncap = pool->schema_cap ? pool->schema_cap * 2u : 8u;
            WakaSchemaPool* ns = (WakaSchemaPool*)pool_realloc(pool, pool->schemas, pool->schema_cap * sizeof(WakaSchemaPool), ncap * sizeof(WakaSchemaPool));
            if (!ns) return -1;
            pool->schemas = ns; pool->schema_cap = ncap;
        }
        sc.id = (WakaSchemaId)(pool->schema_count + 1u);
        WakaSchemaPool* slot = &pool->schemas[pool->schema_count++];
        memset(slot, 0, sizeof(*slot));
        slot->schema = sc;
        registered++;
    } while (jmatch(&c, ','));
    if (!jmatch(&c, ']')) return -1;
    if (meta && meta_len >= 2u && apply_meta_json(pool, meta, meta_len) != 0) return -1;
    return registered;
}

size_t waka_pool_schema_count(const WakaComponentPool* p) { return p ? p->schema_count : 0u; }

const WakaComponentSchema* waka_pool_get_schema(const WakaComponentPool* p, WakaSchemaId id) {
    if (!p || id == 0u || id > p->schema_count) return NULL;
    return &p->schemas[id - 1u].schema;
}

const WakaComponentSchema* waka_pool_find_schema(const WakaComponentPool* p, const char* name) {
    if (!p || !name) return NULL;
    for (size_t i = 0; i < p->schema_count; ++i)
        if (strcmp(p->schemas[i].schema.name, name) == 0) return &p->schemas[i].schema;
    return NULL;
}

int waka_pool_find_field(const WakaComponentSchema* sc, const char* name) {
    if (!sc || !name) return -1;
    char c0 = name[0];
    for (uint32_t i = 0; i < sc->field_count; ++i)
        if (sc->fields[i].name[0] == c0 && strcmp(sc->fields[i].name, name) == 0) return (int)i;
    return -1;
}

int waka_pool_is_derived_from(const WakaComponentPool* pool, WakaSchemaId id, const char* base_name) {
    if (!pool || !base_name || !base_name[0]) return 0;
    const WakaComponentSchema* sc = waka_pool_get_schema(pool, id);
    if (!sc) return 0;
    if (strcmp(sc->name, base_name) == 0) return 1;
    for (uint32_t i = 0; i < sc->ancestor_count; ++i)
        if (strcmp(sc->ancestors[i], base_name) == 0) return 1;
    const WakaComponentSchema* cur = sc;
    for (uint32_t hop = 0; hop < WAKA_MAX_COMPONENT_ANCESTORS && cur && cur->base_name[0]; ++hop) {
        if (strcmp(cur->base_name, base_name) == 0) return 1;
        cur = waka_pool_find_schema(pool, cur->base_name);
    }
    return 0;
}

static WakaSchemaPool* get_sp(WakaComponentPool* p, WakaSchemaId id) {
    if (!p || id == 0u || id > p->schema_count) return NULL;
    return &p->schemas[id - 1u];
}

static const WakaSchemaPool* get_sp_const(const WakaComponentPool* p, WakaSchemaId id) {
    if (!p || id == 0u || id > p->schema_count) return NULL;
    return &p->schemas[id - 1u];
}

static size_t owner_hash(WakaOwnerId owner) {
    uint64_t x = owner;
    x ^= x >> 33; x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33; x *= UINT64_C(0xc4ceb9fe1a85ec53);
    x ^= x >> 33;
    return (size_t)x;
}

static int find_slot(const WakaSchemaPool* sp, WakaOwnerId owner) {
    if (!sp->index || !sp->index_cap || owner == WAKA_OWNER_WORLD) return -1;
    size_t mask = sp->index_cap - 1u;
    size_t pos = owner_hash(owner) & mask;
    for (;;) {
        WakaOwnerId k = sp->index[pos].owner;
        if (k == owner) return (int)sp->index[pos].slot;
        if (k == 0u) return -1;
        pos = (pos + 1u) & mask;
    }
}

static void owner_index_insert_raw(WakaOwnerBucket* buckets, size_t cap, WakaOwnerId owner, uint32_t slot) {
    size_t mask = cap - 1u;
    size_t pos = owner_hash(owner) & mask;
    while (buckets[pos].owner != 0u && buckets[pos].owner != owner) pos = (pos + 1u) & mask;
    buckets[pos].owner = owner;
    buckets[pos].slot = slot;
}

static int owner_index_ensure(WakaComponentPool* p, WakaSchemaPool* sp, size_t need_count) {
    if (sp->index_cap >= 16u && need_count * 2u <= sp->index_cap) return 0;
    size_t ncap = sp->index_cap ? sp->index_cap * 2u : 16u;
    while (need_count * 2u > ncap) ncap *= 2u;
    WakaOwnerBucket* nb = (WakaOwnerBucket*)pool_alloc(p, ncap * sizeof(WakaOwnerBucket));
    if (!nb) return 1;
    memset(nb, 0, ncap * sizeof(WakaOwnerBucket));
    for (size_t i = 0; i < sp->count; ++i)
        owner_index_insert_raw(nb, ncap, sp->slots[i].owner, (uint32_t)i);
    pool_free(p, sp->index, sp->index_cap * sizeof(WakaOwnerBucket));
    sp->index = nb;
    sp->index_cap = ncap;
    return 0;
}

static void owner_index_remove(WakaSchemaPool* sp, WakaOwnerId owner) {
    if (!sp->index || !sp->index_cap) return;
    size_t mask = sp->index_cap - 1u;
    size_t pos = owner_hash(owner) & mask;
    while (sp->index[pos].owner != 0u) {
        if (sp->index[pos].owner == owner) {
            /* Backward-shift deletion preserves probe chains with zero tombstones. */
            size_t next = (pos + 1u) & mask;
            while (sp->index[next].owner != 0u) {
                size_t ideal = owner_hash(sp->index[next].owner) & mask;
                if (((next - ideal) & mask) >= ((next - pos) & mask)) {
                    sp->index[pos] = sp->index[next];
                    pos = next;
                }
                next = (next + 1u) & mask;
            }
            sp->index[pos].owner = 0u;
            sp->index[pos].slot = 0u;
            return;
        }
        pos = (pos + 1u) & mask;
    }
}

static void owner_index_clear(WakaSchemaPool* sp) {
    if (sp->index && sp->index_cap)
        memset(sp->index, 0, sp->index_cap * sizeof(WakaOwnerBucket));
}

int waka_pool_attach(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId owner, WakaGuid guid) {
    WakaSchemaPool* sp = get_sp(p, s);
    if (!sp || owner == WAKA_OWNER_WORLD) return 1;
    if (find_slot(sp, owner) >= 0) return 1;
    if (owner_index_ensure(p, sp, sp->count + 1u) != 0) return 1;
    if (sp->count == sp->cap) {
        size_t ncap = sp->cap ? sp->cap * 2u : 8u;
        WakaInstanceSlot* nsl = (WakaInstanceSlot*)pool_realloc(p, sp->slots, sp->cap * sizeof(WakaInstanceSlot), ncap * sizeof(WakaInstanceSlot));
        if (!nsl) return 1;
        sp->slots = nsl;
        unsigned char* nd = (unsigned char*)pool_realloc(p, sp->data, sp->cap * sp->schema.stride, ncap * sp->schema.stride);
        if (!nd) return 1;
        sp->data = nd;
        sp->cap = ncap;
    }
    size_t idx = sp->count++;
    sp->slots[idx].owner = owner;
    sp->slots[idx].guid = guid;
    owner_index_insert_raw(sp->index, sp->index_cap, owner, (uint32_t)idx);
    unsigned char* row = sp->data + idx * sp->schema.stride;
    memset(row, 0, sp->schema.stride);
    uint64_t mask = 0u;
    for (uint32_t i = 0; i < sp->schema.field_count; ++i) {
        const WakaComponentFieldDesc* f = &sp->schema.fields[i];
        if (!f->default_present && f->nullable) {
            if (f->type == WAKA_FIELD_STR) {
                uint32_t no = WAKA_SCHEMA_NO_STRING;
                memcpy(row + f->offset, &no, 4u);
            }
            continue;
        }
        mask |= UINT64_C(1) << i;
        if (f->type == WAKA_FIELD_F64) memcpy(row + f->offset, &f->default_f64, 8u);
        else if (f->type == WAKA_FIELD_BOOL) { uint32_t b = f->default_bool ? 1u : 0u; memcpy(row + f->offset, &b, 4u); }
        else if (f->type == WAKA_FIELD_ENUM_U32 || f->type == WAKA_FIELD_U32 || f->type == WAKA_FIELD_FLAGS_U32)
            memcpy(row + f->offset, &f->default_u32, 4u);
        else if (f->type == WAKA_FIELD_STR) {
            uint32_t off = pool_intern_str(p, f->default_str);
            memcpy(row + f->offset, &off, 4u);
        } else if (f->type == WAKA_FIELD_GUID || f->type == WAKA_FIELD_ASSET_REF) {
            memcpy(row + f->offset, &f->default_guid, 16u);
        }
    }
    memcpy(row, &mask, 8u);
    return 0;
}

int waka_pool_detach(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId owner) {
    WakaSchemaPool* sp = get_sp(p, s);
    if (!sp) return 1;
    int idx = find_slot(sp, owner);
    if (idx < 0) return 1;
    owner_index_remove(sp, owner);
    size_t last = sp->count - 1u;
    if ((size_t)idx != last) {
        WakaOwnerId moved_owner = sp->slots[last].owner;
        sp->slots[idx] = sp->slots[last];
        memcpy(sp->data + (size_t)idx * sp->schema.stride, sp->data + last * sp->schema.stride, sp->schema.stride);
        owner_index_insert_raw(sp->index, sp->index_cap, moved_owner, (uint32_t)idx);
    }
    sp->count--;
    return 0;
}

int waka_pool_detach_owner(WakaComponentPool* p, WakaOwnerId owner) {
    if (!p) return 1;
    for (size_t i = 0; i < p->schema_count; ++i)
        (void)waka_pool_detach(p, (WakaSchemaId)(i + 1u), owner);
    return 0;
}

int waka_pool_has_instance(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId owner) {
    const WakaSchemaPool* sp = get_sp_const(p, s);
    return (sp && find_slot(sp, owner) >= 0) ? 1 : 0;
}

size_t waka_pool_instance_count(const WakaComponentPool* p, WakaSchemaId s) {
    const WakaSchemaPool* sp = get_sp_const(p, s);
    return sp ? sp->count : 0u;
}

int waka_pool_instance_guid(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId owner, WakaGuid* out) {
    const WakaSchemaPool* sp = get_sp_const(p, s);
    if (!sp || !out) return 1;
    int idx = find_slot(sp, owner);
    if (idx < 0) return 1;
    *out = sp->slots[idx].guid;
    return 0;
}

uint64_t waka_pool_resolve_entity_field(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId owner, uint32_t field) {
    WakaGuid g = {0u, 0u}; int present = 0;
    if (waka_pool_get_guid(p, s, owner, field, &g, &present) != 0 || !present) return 0u;
    if (!p->host.entities || !p->host.entities->resolve_entity) return 0u;
    return p->host.entities->resolve_entity(p->host.user, g.hi, g.lo);
}

/* ---------- Typed O(1) field accessors with META validation ---------- */

static unsigned char* locate_row(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, const WakaComponentFieldDesc** out_f) {
    WakaSchemaPool* sp = get_sp(p, s);
    if (!sp || fi >= sp->schema.field_count) return NULL;
    int idx = find_slot(sp, o);
    if (idx < 0) return NULL;
    *out_f = &sp->schema.fields[fi];
    return sp->data + (size_t)idx * sp->schema.stride;
}

static const unsigned char* locate_row_const(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, const WakaComponentFieldDesc** out_f) {
    const WakaSchemaPool* sp = get_sp_const(p, s);
    if (!sp || fi >= sp->schema.field_count) return NULL;
    int idx = find_slot(sp, o);
    if (idx < 0) return NULL;
    *out_f = &sp->schema.fields[fi];
    return sp->data + (size_t)idx * sp->schema.stride;
}

static int get_present(const unsigned char* row, uint32_t fi) {
    uint64_t mask = 0; memcpy(&mask, row, 8u);
    return (int)((mask >> fi) & 1u);
}

static void set_present(unsigned char* row, uint32_t fi, int present) {
    uint64_t mask = 0; memcpy(&mask, row, 8u);
    if (present) mask |= UINT64_C(1) << fi;
    else mask &= ~(UINT64_C(1) << fi);
    memcpy(row, &mask, 8u);
}

int waka_pool_get_f64(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, double* out, int* out_present) {
    const WakaComponentFieldDesc* f = NULL;
    const unsigned char* row = locate_row_const(p, s, o, fi, &f);
    if (!row || f->type != WAKA_FIELD_F64) return 1;
    int pr = get_present(row, fi);
    if (out_present) *out_present = pr;
    if (out) { if (pr) memcpy(out, row + f->offset, 8u); else *out = 0.0; }
    return 0;
}

int waka_pool_set_f64(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, double val, int present, int validate_meta) {
    const WakaComponentFieldDesc* f = NULL;
    unsigned char* row = locate_row(p, s, o, fi, &f);
    if (!row || f->type != WAKA_FIELD_F64) return 1;
    if (validate_meta && f->readonly) return 1;
    if (!present) {
        if (!f->nullable) return 1;
        set_present(row, fi, 0);
        return 0;
    }
    if (!isfinite(val)) return 1;
    if (validate_meta && f->has_range && (val < f->min_value || val > f->max_value)) return 1;
    set_present(row, fi, 1);
    memcpy(row + f->offset, &val, 8u);
    return 0;
}

int waka_pool_get_bool(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, int* out, int* out_present) {
    const WakaComponentFieldDesc* f = NULL;
    const unsigned char* row = locate_row_const(p, s, o, fi, &f);
    if (!row || f->type != WAKA_FIELD_BOOL) return 1;
    int pr = get_present(row, fi);
    if (out_present) *out_present = pr;
    if (out) { uint32_t v = 0; if (pr) memcpy(&v, row + f->offset, 4u); *out = v ? 1 : 0; }
    return 0;
}

int waka_pool_set_bool(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, int val, int present, int validate_meta) {
    const WakaComponentFieldDesc* f = NULL;
    unsigned char* row = locate_row(p, s, o, fi, &f);
    if (!row || f->type != WAKA_FIELD_BOOL) return 1;
    if (validate_meta && f->readonly) return 1;
    if (!present) { if (!f->nullable) return 1; set_present(row, fi, 0); return 0; }
    uint32_t b = val ? 1u : 0u;
    set_present(row, fi, 1);
    memcpy(row + f->offset, &b, 4u);
    return 0;
}

int waka_pool_get_u32(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, uint32_t* out, int* out_present) {
    const WakaComponentFieldDesc* f = NULL;
    const unsigned char* row = locate_row_const(p, s, o, fi, &f);
    if (!row || (f->type != WAKA_FIELD_U32 && f->type != WAKA_FIELD_ENUM_U32 && f->type != WAKA_FIELD_FLAGS_U32)) return 1;
    int pr = get_present(row, fi);
    if (out_present) *out_present = pr;
    if (out) { if (pr) memcpy(out, row + f->offset, 4u); else *out = 0u; }
    return 0;
}

int waka_pool_set_u32(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, uint32_t val, int present, int validate_meta) {
    const WakaComponentFieldDesc* f = NULL;
    unsigned char* row = locate_row(p, s, o, fi, &f);
    if (!row || (f->type != WAKA_FIELD_U32 && f->type != WAKA_FIELD_ENUM_U32 && f->type != WAKA_FIELD_FLAGS_U32)) return 1;
    if (validate_meta && f->readonly) return 1;
    if (!present) { if (!f->nullable) return 1; set_present(row, fi, 0); return 0; }
    if (validate_meta && f->type == WAKA_FIELD_ENUM_U32 && f->enum_count > 0u && val >= f->enum_count) return 1;
    set_present(row, fi, 1);
    memcpy(row + f->offset, &val, 4u);
    return 0;
}

int waka_pool_get_str(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, const char** out, int* out_present) {
    const WakaComponentFieldDesc* f = NULL;
    const unsigned char* row = locate_row_const(p, s, o, fi, &f);
    if (!row || f->type != WAKA_FIELD_STR) return 1;
    int pr = get_present(row, fi);
    if (out_present) *out_present = pr;
    if (out) {
        uint32_t off = WAKA_SCHEMA_NO_STRING;
        if (pr) memcpy(&off, row + f->offset, 4u);
        *out = (pr && off < p->str_size) ? (p->strs + off) : NULL;
    }
    return 0;
}

int waka_pool_set_str(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, const char* val, int present, int validate_meta) {
    const WakaComponentFieldDesc* f = NULL;
    unsigned char* row = locate_row(p, s, o, fi, &f);
    if (!row || f->type != WAKA_FIELD_STR) return 1;
    if (validate_meta && f->readonly) return 1;
    if (!present || !val) {
        if (!f->nullable) return 1;
        uint32_t no = WAKA_SCHEMA_NO_STRING;
        set_present(row, fi, 0);
        memcpy(row + f->offset, &no, 4u);
        return 0;
    }
    uint32_t off = pool_intern_str(p, val);
    if (off == WAKA_SCHEMA_NO_STRING) return 1;
    set_present(row, fi, 1);
    memcpy(row + f->offset, &off, 4u);
    return 0;
}

int waka_pool_get_guid(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, WakaGuid* out, int* out_present) {
    const WakaComponentFieldDesc* f = NULL;
    const unsigned char* row = locate_row_const(p, s, o, fi, &f);
    if (!row || (f->type != WAKA_FIELD_GUID && f->type != WAKA_FIELD_ASSET_REF)) return 1;
    int pr = get_present(row, fi);
    if (out_present) *out_present = pr;
    if (out) { if (pr) memcpy(out, row + f->offset, 16u); else { out->lo = 0u; out->hi = 0u; } }
    return 0;
}

int waka_pool_set_guid(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, WakaGuid val, int present, int validate_meta) {
    const WakaComponentFieldDesc* f = NULL;
    unsigned char* row = locate_row(p, s, o, fi, &f);
    if (!row || (f->type != WAKA_FIELD_GUID && f->type != WAKA_FIELD_ASSET_REF)) return 1;
    if (validate_meta && f->readonly) return 1;
    if (!present) { if (!f->nullable) return 1; set_present(row, fi, 0); return 0; }
    set_present(row, fi, 1);
    memcpy(row + f->offset, &val, 16u);
    return 0;
}

static uint32_t f32n_count(WakaSchemaFieldType t) {
    if (t == WAKA_FIELD_VEC2) return 2u;
    if (t == WAKA_FIELD_VEC3 || t == WAKA_FIELD_COLOR_RGB) return 3u;
    if (t == WAKA_FIELD_VEC4 || t == WAKA_FIELD_QUAT || t == WAKA_FIELD_COLOR_RGBA) return 4u;
    return 0u;
}

int waka_pool_get_f32n(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, float* out, uint32_t count, int* out_present) {
    const WakaComponentFieldDesc* f = NULL;
    const unsigned char* row = locate_row_const(p, s, o, fi, &f);
    uint32_t n = f ? f32n_count(f->type) : 0u;
    if (!row || !n || count < n) return 1;
    int pr = get_present(row, fi);
    if (out_present) *out_present = pr;
    if (out) { if (pr) memcpy(out, row + f->offset, n * sizeof(float)); else memset(out, 0, n * sizeof(float)); }
    return 0;
}

int waka_pool_set_f32n(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, const float* vals, uint32_t count, int present, int validate_meta) {
    const WakaComponentFieldDesc* f = NULL;
    unsigned char* row = locate_row(p, s, o, fi, &f);
    uint32_t n = f ? f32n_count(f->type) : 0u;
    if (!row || !n || count < n) return 1;
    if (validate_meta && f->readonly) return 1;
    if (!present) { if (!f->nullable) return 1; set_present(row, fi, 0); return 0; }
    if (!vals) return 1;
    for (uint32_t i = 0; i < n; ++i) if (!isfinite(vals[i])) return 1;
    set_present(row, fi, 1);
    memcpy(row + f->offset, vals, n * sizeof(float));
    return 0;
}

int waka_pool_capture_field(const WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, unsigned char* out_bytes, uint32_t cap, int* out_present) {
    const WakaComponentFieldDesc* f = NULL;
    const unsigned char* row = locate_row_const(p, s, o, fi, &f);
    if (!row || !out_bytes) return 1;
    uint32_t sz = waka_schema_field_size(f->type);
    if (!sz || cap < sz) return 1;
    int pr = get_present(row, fi);
    if (out_present) *out_present = pr;
    memcpy(out_bytes, row + f->offset, sz);
    return 0;
}

int waka_pool_restore_field(WakaComponentPool* p, WakaSchemaId s, WakaOwnerId o, uint32_t fi, const unsigned char* bytes, int present) {
    const WakaComponentFieldDesc* f = NULL;
    unsigned char* row = locate_row(p, s, o, fi, &f);
    if (!row || !bytes) return 1;
    uint32_t sz = waka_schema_field_size(f->type);
    if (!sz) return 1;
    set_present(row, fi, present);
    memcpy(row + f->offset, bytes, sz);
    return 0;
}

/* ---------- W7.1 hot-reload schema migration (SEED §10) ---------- */

static void init_field_default(WakaComponentPool* p, unsigned char* row, const WakaComponentFieldDesc* f, uint32_t fi, uint64_t* mask) {
    if (!f->default_present && f->nullable) {
        if (f->type == WAKA_FIELD_STR) { uint32_t no = WAKA_SCHEMA_NO_STRING; memcpy(row + f->offset, &no, 4u); }
        return;
    }
    *mask |= UINT64_C(1) << fi;
    if (f->type == WAKA_FIELD_F64) memcpy(row + f->offset, &f->default_f64, 8u);
    else if (f->type == WAKA_FIELD_BOOL) { uint32_t b = f->default_bool ? 1u : 0u; memcpy(row + f->offset, &b, 4u); }
    else if (f->type == WAKA_FIELD_ENUM_U32 || f->type == WAKA_FIELD_U32 || f->type == WAKA_FIELD_FLAGS_U32)
        memcpy(row + f->offset, &f->default_u32, 4u);
    else if (f->type == WAKA_FIELD_STR) { uint32_t off = pool_intern_str(p, f->default_str); memcpy(row + f->offset, &off, 4u); }
    else if (f->type == WAKA_FIELD_GUID || f->type == WAKA_FIELD_ASSET_REF) memcpy(row + f->offset, &f->default_guid, 16u);
}

int waka_pool_migrate_schema(WakaComponentPool* pool, const void* new_container, size_t new_size,
    const char* schema_name, WakaMigrateFieldCb cb, void* user, WakaMigrationReport* report) {
    if (report) memset(report, 0, sizeof(*report));
    if (!pool || !new_container || !schema_name) return 1;
    const WakaComponentSchema* old_sc = waka_pool_find_schema(pool, schema_name);
    if (!old_sc) return 1;
    WakaSchemaPool* sp = get_sp(pool, old_sc->id);
    if (!sp) return 1;

    WakaSchemaId saved_id = old_sc->id;
    /* Parse the new layout by registering the new container into a scratch pool. */
    WakaComponentPool* tmp = waka_pool_create(&pool->host, pool->cap);
    if (!tmp) return 1;
    if (waka_pool_register_container(tmp, new_container, new_size) < 0) { waka_pool_destroy(tmp); return 1; }
    const WakaComponentSchema* new_sc = waka_pool_find_schema(tmp, schema_name);
    if (!new_sc) { waka_pool_destroy(tmp); return 1; }
    if (new_sc->layout_sig == old_sc->layout_sig && new_sc->stride == old_sc->stride) {
        sp->schema = *new_sc; sp->schema.id = saved_id; /* refresh META hints only */
        waka_pool_destroy(tmp);
        return 0;
    }

    /* Map each new field to its old index (-1 = added); detect type changes. */
    int old_idx[WAKA_MAX_COMPONENT_FIELDS];
    int type_chg[WAKA_MAX_COMPONENT_FIELDS];
    size_t added = 0, migrated = 0;
    for (uint32_t ni = 0; ni < new_sc->field_count; ++ni) {
        int oi = waka_pool_find_field(old_sc, new_sc->fields[ni].name);
        old_idx[ni] = oi;
        type_chg[ni] = (oi >= 0 && old_sc->fields[oi].type != new_sc->fields[ni].type) ? 1 : 0;
        if (oi < 0) added++;
        if (type_chg[ni]) migrated++;
    }
    size_t removed = 0;
    for (uint32_t oi = 0; oi < old_sc->field_count; ++oi) {
        if (waka_pool_find_field(new_sc, old_sc->fields[oi].name) < 0) removed++;
    }
    if (migrated && !cb) { waka_pool_destroy(tmp); return 1; }

    size_t count = sp->count;
    size_t cap = sp->cap;
    uint32_t new_stride = new_sc->stride;
    unsigned char* nd = cap ? (unsigned char*)pool_alloc(pool, cap * new_stride) : NULL;
    if (cap && !nd) { waka_pool_destroy(tmp); return 1; }
    if (nd) memset(nd, 0, cap * new_stride);

    for (size_t k = 0; k < count; ++k) {
        const unsigned char* orow = sp->data + k * old_sc->stride;
        unsigned char* nrow = nd + k * new_stride;
        uint64_t old_mask = 0; memcpy(&old_mask, orow, 8u);
        uint64_t new_mask = 0;
        WakaOwnerId owner = sp->slots[k].owner;
        for (uint32_t ni = 0; ni < new_sc->field_count; ++ni) {
            const WakaComponentFieldDesc* nf = &new_sc->fields[ni];
            int oi = old_idx[ni];
            if (oi < 0) { init_field_default(pool, nrow, nf, ni, &new_mask); continue; }
            const WakaComponentFieldDesc* of = &old_sc->fields[oi];
            int opresent = (int)((old_mask >> oi) & 1u);
            if (!type_chg[ni]) {
                memcpy(nrow + nf->offset, orow + of->offset, waka_schema_field_size(nf->type));
                if (opresent) new_mask |= UINT64_C(1) << ni;
            } else {
                int npresent = 0;
                if (cb(user, owner, nf->name, of->type, orow + of->offset, opresent,
                       nf->type, nrow + nf->offset, &npresent) != 0) {
                    if (nd) pool_free(pool, nd, cap * new_stride);
                    waka_pool_destroy(tmp);
                    return 1;
                }
                if (npresent) new_mask |= UINT64_C(1) << ni;
            }
        }
        memcpy(nrow, &new_mask, 8u);
    }

    /* Commit the evolved layout. Slots/index/count are preserved (same owners). */
    if (sp->data) pool_free(pool, sp->data, sp->cap * old_sc->stride);
    sp->data = nd;
    sp->schema = *new_sc;
    sp->schema.id = saved_id;
    if (report) {
        report->added_fields = added;
        report->removed_fields = removed;
        report->migrated_fields = migrated;
        report->affected_instances = removed ? count : 0u;
    }
    waka_pool_destroy(tmp);
    return 0;
}

uint32_t waka_pool_intern_string(WakaComponentPool* pool, const char* s) {
    if (!pool) return WAKA_SCHEMA_NO_STRING;
    return pool_intern_str(pool, s);
}

const char* waka_pool_str_at(const WakaComponentPool* pool, uint32_t offset) {
    if (!pool || offset >= pool->str_size) return NULL;
    return pool->strs + offset;
}

int waka_pool_instance_at(const WakaComponentPool* pool, WakaSchemaId s, size_t index, WakaOwnerId* owner, WakaGuid* guid) {
    const WakaSchemaPool* sp = get_sp_const(pool, s);
    if (!sp || index >= sp->count) return 1;
    if (owner) *owner = sp->slots[index].owner;
    if (guid) *guid = sp->slots[index].guid;
    return 0;
}

/* ---------- Canonical SAGEBIN1 serialization & PIE snapshots ---------- */

typedef struct ByteBuf {
    WakaComponentPool* pool;
    unsigned char* data;
    size_t len, cap;
    int oom;
} ByteBuf;

static void bb_append(ByteBuf* bb, const void* src, size_t n) {
    if (bb->oom || !n) return;
    if (bb->len + n > bb->cap) {
        size_t ncap = bb->cap ? bb->cap * 2u : 512u;
        while (ncap < bb->len + n) ncap *= 2u;
        unsigned char* nd = (unsigned char*)pool_realloc(bb->pool, bb->data, bb->cap, ncap);
        if (!nd) { bb->oom = 1; return; }
        bb->data = nd; bb->cap = ncap;
    }
    memcpy(bb->data + bb->len, src, n);
    bb->len += n;
}

static void bb_u32(ByteBuf* bb, uint32_t v) { unsigned char b[4]; write_le32(b, v); bb_append(bb, b, 4u); }
static void bb_u64(ByteBuf* bb, uint64_t v) { unsigned char b[8]; write_le64(b, v); bb_append(bb, b, 8u); }
static void bb_f64(ByteBuf* bb, double v) { uint64_t bits = 0; memcpy(&bits, &v, 8u); bb_u64(bb, bits); }

static uint32_t bb_intern_str(ByteBuf* strs, const char* s) {
    if (!s) return WAKA_SCHEMA_NO_STRING;
    size_t slen = strlen(s) + 1u;
    /* Deduplicate deterministically so save->load->save stays byte-identical */
    size_t p = 0;
    while (p < strs->len) {
        size_t cur_len = strlen((const char*)(strs->data + p)) + 1u;
        if (cur_len == slen && memcmp(strs->data + p, s, slen) == 0) return (uint32_t)p;
        p += cur_len;
    }
    uint32_t off = (uint32_t)strs->len;
    bb_append(strs, s, slen);
    return off;
}

static void bb_chunk(ByteBuf* dst, const char tag[4], const ByteBuf* payload) {
    bb_append(dst, tag, 4u);
    bb_u32(dst, (uint32_t)payload->len);
    bb_append(dst, payload->data, payload->len);
}

static int guid_less(WakaGuid a, WakaGuid b) {
    return (a.hi != b.hi) ? (a.hi < b.hi) : (a.lo < b.lo);
}

int waka_pool_serialize(const WakaComponentPool* cpool, int strip_meta, unsigned char** out_bytes, size_t* out_size) {
    WakaComponentPool* pool = (WakaComponentPool*)cpool;
    if (!pool || !out_bytes || !out_size) return 1;
    *out_bytes = NULL; *out_size = 0u;

    /* Order schemas canonically by name_hash */
    size_t* sorder = NULL;
    if (pool->schema_count) {
        sorder = (size_t*)pool_alloc(pool, pool->schema_count * sizeof(size_t));
        if (!sorder) return 1;
        for (size_t i = 0; i < pool->schema_count; ++i) sorder[i] = i;
        for (size_t i = 1; i < pool->schema_count; ++i) {
            size_t key = sorder[i], j = i;
            while (j > 0 && pool->schemas[sorder[j - 1]].schema.name_hash > pool->schemas[key].schema.name_hash) {
                sorder[j] = sorder[j - 1]; j--;
            }
            sorder[j] = key;
        }
    }

    ByteBuf schm = {pool, NULL, 0, 0, 0};
    ByteBuf meta = {pool, NULL, 0, 0, 0};
    ByteBuf strs = {pool, NULL, 0, 0, 0};
    ByteBuf data = {pool, NULL, 0, 0, 0};

    uint32_t total_fields = 0u;
    for (size_t i = 0; i < pool->schema_count; ++i) total_fields += pool->schemas[i].schema.field_count;
    bb_u32(&schm, (uint32_t)pool->schema_count);
    bb_u32(&schm, total_fields);
    if (!strip_meta) {
        bb_u32(&meta, 1u); /* META version */
        bb_u32(&meta, (uint32_t)pool->schema_count);
        bb_u32(&meta, total_fields);
    }

    uint32_t first_field = 0u;
    for (size_t si = 0; si < pool->schema_count; ++si) {
        const WakaSchemaPool* sp = &pool->schemas[sorder[si]];
        const WakaComponentSchema* sc = &sp->schema;
        uint32_t data_off = (uint32_t)data.len;

        /* Sort instances canonically by 128-bit WakaGuid (hi, lo) */
        size_t* iorder = NULL;
        if (sp->count) {
            iorder = (size_t*)pool_alloc(pool, sp->count * sizeof(size_t));
            if (!iorder) { schm.oom = 1; break; }
            for (size_t k = 0; k < sp->count; ++k) iorder[k] = k;
            for (size_t k = 1; k < sp->count; ++k) {
                size_t key = iorder[k], j = k;
                while (j > 0 && guid_less(sp->slots[key].guid, sp->slots[iorder[j - 1]].guid)) {
                    iorder[j] = iorder[j - 1]; j--;
                }
                iorder[j] = key;
            }
            unsigned char* row_copy = (unsigned char*)pool_alloc(pool, sc->stride);
            if (!row_copy) { pool_free(pool, iorder, sp->count * sizeof(size_t)); schm.oom = 1; break; }
            for (size_t k = 0; k < sp->count; ++k) {
                size_t slot_idx = iorder[k];
                bb_u64(&data, sp->slots[slot_idx].guid.lo);
                bb_u64(&data, sp->slots[slot_idx].guid.hi);
                memcpy(row_copy, sp->data + slot_idx * sc->stride, sc->stride);
                /* Remap STR offsets into fresh canonical STRS table */
                for (uint32_t fi = 0; fi < sc->field_count; ++fi) {
                    if (sc->fields[fi].type == WAKA_FIELD_STR && get_present(row_copy, fi)) {
                        uint32_t old_off = WAKA_SCHEMA_NO_STRING;
                        memcpy(&old_off, row_copy + sc->fields[fi].offset, 4u);
                        uint32_t new_off = (old_off < pool->str_size) ? bb_intern_str(&strs, pool->strs + old_off) : WAKA_SCHEMA_NO_STRING;
                        memcpy(row_copy + sc->fields[fi].offset, &new_off, 4u);
                    }
                }
                bb_append(&data, row_copy, sc->stride);
            }
            pool_free(pool, row_copy, sc->stride);
            pool_free(pool, iorder, sp->count * sizeof(size_t));
        }

        bb_u64(&schm, sc->name_hash);
        bb_u64(&schm, sc->layout_sig);
        bb_u32(&schm, sc->stride);
        bb_u32(&schm, (uint32_t)sp->count);
        bb_u32(&schm, data_off);
        bb_u32(&schm, first_field);
        bb_u32(&schm, sc->field_count);
        first_field += sc->field_count;

        if (!strip_meta) {
            bb_u32(&meta, bb_intern_str(&strs, sc->name));
            bb_u32(&meta, sc->field_count);
        }
    }

    for (size_t si = 0; si < pool->schema_count; ++si) {
        const WakaComponentSchema* sc = &pool->schemas[sorder[si]].schema;
        for (uint32_t fi = 0; fi < sc->field_count; ++fi) {
            const WakaComponentFieldDesc* f = &sc->fields[fi];
            bb_u64(&schm, f->name_hash);
            bb_u32(&schm, f->offset);
            bb_u32(&schm, ((uint32_t)f->type) | ((uint32_t)f->is_var << 16u) | ((uint32_t)f->nullable << 17u));
            if (!strip_meta) {
                bb_u32(&meta, bb_intern_str(&strs, f->name));
                bb_u32(&meta, bb_intern_str(&strs, f->units[0] ? f->units : NULL));
                bb_u32(&meta, bb_intern_str(&strs, f->tooltip[0] ? f->tooltip : NULL));
                bb_u32(&meta, bb_intern_str(&strs, f->category[0] ? f->category : NULL));
                bb_u32(&meta, bb_intern_str(&strs, f->asset_filter[0] ? f->asset_filter : NULL));
                bb_u32(&meta, f->hint_flags);
                bb_f64(&meta, f->has_range ? f->min_value : NAN);
                bb_f64(&meta, f->has_range ? f->max_value : NAN);
                bb_f64(&meta, f->has_step ? f->step : 0.0);
                bb_u32(&meta, f->enum_count);
                for (uint32_t e = 0; e < f->enum_count; ++e)
                    bb_u32(&meta, bb_intern_str(&strs, f->enum_choices[e]));
            }
        }
    }

    ByteBuf out = {pool, NULL, 0, 0, 0};
    bb_append(&out, "SAGEBIN1", 8u);
    bb_chunk(&out, "SCHM", &schm);
    if (!strip_meta) bb_chunk(&out, "META", &meta);
    bb_chunk(&out, "STRS", &strs);
    bb_chunk(&out, "DATA", &data);
    unsigned char digest[32];
    waka_sha256(out.data, out.len, digest);
    bb_append(&out, "CHKS", 4u);
    bb_u32(&out, 32u);
    bb_append(&out, digest, 32u);

    int failed = schm.oom || meta.oom || strs.oom || data.oom || out.oom;
    pool_free(pool, sorder, pool->schema_count * sizeof(size_t));
    pool_free(pool, schm.data, schm.cap);
    pool_free(pool, meta.data, meta.cap);
    pool_free(pool, strs.data, strs.cap);
    pool_free(pool, data.data, data.cap);
    if (failed) { pool_free(pool, out.data, out.cap); return 1; }
    /* Shrink-exact to out.len so waka_pool_free_buffer frees exact size */
    unsigned char* exact = (unsigned char*)pool_alloc(pool, out.len);
    if (!exact) { pool_free(pool, out.data, out.cap); return 1; }
    memcpy(exact, out.data, out.len);
    size_t exact_len = out.len;
    pool_free(pool, out.data, out.cap);
    *out_bytes = exact;
    *out_size = exact_len;
    return 0;
}

int waka_pool_deserialize(WakaComponentPool* pool, const void* bytes, size_t size, WakaOwnerId base_owner) {
    if (!pool || !bytes || size < 16u) return 1;
    const unsigned char* b = (const unsigned char*)bytes;
    if (memcmp(b, "SAGEBIN1", 8) != 0) return 1;
    const unsigned char *schm = NULL, *strs = NULL, *data = NULL;
    size_t schm_len = 0, strs_len = 0, data_len = 0;
    size_t pos = 8u;
    int saw_chks = 0;
    while (pos + 8u <= size) {
        const unsigned char* tag = b + pos;
        uint32_t clen = read_le32(b + pos + 4u);
        if (pos + 8u + clen > size) return 1;
        if (memcmp(tag, "CHKS", 4) == 0) {
            if (clen != 32u || pos + 40u != size) return 1;
            unsigned char expected[32];
            waka_sha256(b, pos, expected);
            if (memcmp(expected, b + pos + 8u, 32u) != 0) return 1;
            saw_chks = 1;
        } else if (memcmp(tag, "SCHM", 4) == 0) { schm = b + pos + 8u; schm_len = clen; }
        else if (memcmp(tag, "STRS", 4) == 0) { strs = b + pos + 8u; strs_len = clen; }
        else if (memcmp(tag, "DATA", 4) == 0) { data = b + pos + 8u; data_len = clen; }
        pos += 8u + clen;
    }
    if (!saw_chks || !schm || !data || schm_len < 8u) return 1;
    uint32_t sc_count = read_le32(schm);
    if (schm_len < 8u + (size_t)sc_count * 36u) return 1;

    /* Clear existing instances */
    for (size_t i = 0; i < pool->schema_count; ++i) {
        pool->schemas[i].count = 0u;
        owner_index_clear(&pool->schemas[i]);
    }
    pool->str_size = 0u;

    WakaOwnerId next_owner = base_owner ? base_owner : 1u;
    for (uint32_t si = 0; si < sc_count; ++si) {
        const unsigned char* entry = schm + 8u + (size_t)si * 36u;
        uint64_t name_hash = read_le64(entry + 0);
        uint64_t layout_sig = read_le64(entry + 8);
        uint32_t stride = read_le32(entry + 16);
        uint32_t inst_count = read_le32(entry + 20);
        uint32_t data_off = read_le32(entry + 24);
        WakaSchemaPool* sp = NULL;
        for (size_t k = 0; k < pool->schema_count; ++k)
            if (pool->schemas[k].schema.name_hash == name_hash) { sp = &pool->schemas[k]; break; }
        if (!sp || sp->schema.layout_sig != layout_sig || sp->schema.stride != stride) return 1;
        size_t rec_size = 16u + (size_t)stride;
        if ((size_t)data_off + (size_t)inst_count * rec_size > data_len) return 1;
        for (uint32_t k = 0; k < inst_count; ++k) {
            const unsigned char* rec = data + data_off + (size_t)k * rec_size;
            WakaGuid g = { read_le64(rec), read_le64(rec + 8) };
            WakaOwnerId owner = 0u;
            if (base_owner == 0u && pool->host.entities && pool->host.entities->resolve_entity)
                owner = (WakaOwnerId)pool->host.entities->resolve_entity(pool->host.user, g.hi, g.lo);
            if (owner == 0u) owner = next_owner++;
            if (waka_pool_attach(pool, sp->schema.id, owner, g) != 0) return 1;
            unsigned char* dst_row = sp->data + (sp->count - 1u) * stride;
            memcpy(dst_row, rec + 16u, stride);
            for (uint32_t fi = 0; fi < sp->schema.field_count; ++fi) {
                if (sp->schema.fields[fi].type == WAKA_FIELD_STR && get_present(dst_row, fi)) {
                    uint32_t soff = WAKA_SCHEMA_NO_STRING;
                    memcpy(&soff, dst_row + sp->schema.fields[fi].offset, 4u);
                    if (soff == WAKA_SCHEMA_NO_STRING) {
                        uint32_t noff = pool_intern_str(pool, "");
                        memcpy(dst_row + sp->schema.fields[fi].offset, &noff, 4u);
                    } else {
                        if (!strs || soff >= strs_len) return 1;
                        uint32_t noff = pool_intern_str(pool, (const char*)(strs + soff));
                        memcpy(dst_row + sp->schema.fields[fi].offset, &noff, 4u);
                    }
                }
            }
        }
    }
    return 0;
}

void waka_pool_free_buffer(WakaComponentPool* pool, void* buf, size_t size) {
    if (pool && buf) pool_free(pool, buf, size);
}

int waka_pool_snapshot(const WakaComponentPool* cpool, unsigned char** out_bytes, size_t* out_size) {
    WakaComponentPool* pool = (WakaComponentPool*)cpool;
    if (!pool || !out_bytes || !out_size) return 1;
    *out_bytes = NULL; *out_size = 0u;
    ByteBuf out = {pool, NULL, 0, 0, 0};
    bb_append(&out, "WAKASNP1", 8u);
    bb_u32(&out, (uint32_t)pool->schema_count);
    bb_u32(&out, (uint32_t)pool->str_size);
    bb_append(&out, pool->strs, pool->str_size);
    for (size_t i = 0; i < pool->schema_count; ++i) {
        const WakaSchemaPool* sp = &pool->schemas[i];
        bb_u64(&out, sp->schema.layout_sig);
        bb_u32(&out, sp->schema.stride);
        bb_u32(&out, (uint32_t)sp->count);
        for (size_t k = 0; k < sp->count; ++k) {
            bb_u64(&out, sp->slots[k].owner);
            bb_u64(&out, sp->slots[k].guid.lo);
            bb_u64(&out, sp->slots[k].guid.hi);
            bb_append(&out, sp->data + k * sp->schema.stride, sp->schema.stride);
        }
    }
    if (out.oom) { pool_free(pool, out.data, out.cap); return 1; }
    unsigned char* exact = (unsigned char*)pool_alloc(pool, out.len);
    if (!exact) { pool_free(pool, out.data, out.cap); return 1; }
    memcpy(exact, out.data, out.len);
    size_t exact_len = out.len;
    pool_free(pool, out.data, out.cap);
    *out_bytes = exact; *out_size = exact_len;
    return 0;
}

int waka_pool_restore(WakaComponentPool* pool, const void* bytes, size_t size) {
    if (!pool || !bytes || size < 16u) return 1;
    const unsigned char* b = (const unsigned char*)bytes;
    if (memcmp(b, "WAKASNP1", 8) != 0) return 1;
    uint32_t sc_count = read_le32(b + 8);
    uint32_t str_sz = read_le32(b + 12);
    if (sc_count != pool->schema_count || 16u + str_sz > size) return 1;
    if (str_sz > pool->str_cap) {
        char* ns = (char*)pool_realloc(pool, pool->strs, pool->str_cap, str_sz);
        if (!ns) return 1;
        pool->strs = ns; pool->str_cap = str_sz;
    }
    if (str_sz) memcpy(pool->strs, b + 16u, str_sz);
    pool->str_size = str_sz;
    size_t pos = 16u + str_sz;
    for (uint32_t i = 0; i < sc_count; ++i) {
        if (pos + 16u > size) return 1;
        WakaSchemaPool* sp = &pool->schemas[i];
        uint64_t sig = read_le64(b + pos);
        uint32_t stride = read_le32(b + pos + 8);
        uint32_t cnt = read_le32(b + pos + 12);
        pos += 16u;
        if (sig != sp->schema.layout_sig || stride != sp->schema.stride) return 1;
        size_t rec_sz = 24u + (size_t)stride;
        if (pos + (size_t)cnt * rec_sz > size) return 1;
        sp->count = 0u;
        owner_index_clear(sp);
        for (uint32_t k = 0; k < cnt; ++k) {
            WakaOwnerId owner = read_le64(b + pos);
            WakaGuid g = { read_le64(b + pos + 8), read_le64(b + pos + 16) };
            if (waka_pool_attach(pool, sp->schema.id, owner, g) != 0) return 1;
            memcpy(sp->data + k * stride, b + pos + 24u, stride);
            pos += rec_sz;
        }
    }
    return pos == size ? 0 : 1;
}
