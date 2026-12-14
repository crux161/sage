/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_scenes.h"
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#define MAX_FIELDS 32u
#define MAX_LEASES 256u
#define DOC_HEADER 64u
#define DOC_RECORD 128u
#define MAX_DOC_RECORDS 1048576u
typedef struct Doc {
    SageGuid asset;
    SageSceneRecord *r;
    uint32_t n;
} Doc;
typedef struct Component {
    SageSceneComponent d;
    SageSceneField fields[MAX_FIELDS];
    char name[64];
} Component;
typedef struct Slot {
    SageGuid id;
    SageWorld *world;
    Doc base, delta;
    Doc *undo;
    uint32_t undo_n;
    uint64_t epoch, rng_state;
    int persistent;
} Slot;
typedef struct Held {
    uint32_t token, slot;
    uint64_t epoch;
} Held;
struct SageScenes {
    SageAllocator a;
    SageScenesConfig cfg;
    Component *components;
    uint32_t nc;
    Slot *slots;
    Held held[MAX_LEASES];
    uint64_t cookie, next_epoch;
    uint32_t next_token;
    int preparing;
};
static volatile long long cookie_counter;
static uint64_t new_cookie(void) {
    uint64_t old;
    for (;;) {
#ifdef _MSC_VER
        old = (uint64_t)_InterlockedCompareExchange64(&cookie_counter, 0, 0);
#else
        old = (uint64_t)__sync_val_compare_and_swap(&cookie_counter, 0, 0);
#endif
        if (old == UINT64_MAX)
            return 0;
#ifdef _MSC_VER
        if ((uint64_t)_InterlockedCompareExchange64(&cookie_counter, (long long)(old + 1),
                                                    (long long)old) == old)
            return old + 1;
#else
        if ((uint64_t)__sync_val_compare_and_swap(&cookie_counter, (long long)old,
                                                  (long long)(old + 1)) == old)
            return old + 1;
#endif
    }
}
static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }
static void w32(uint8_t *p, uint32_t v) {
    uint32_t i;
    for (i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (i * 8));
}
static void w64(uint8_t *p, uint64_t v) {
    w32(p, (uint32_t)v);
    w32(p + 4, (uint32_t)(v >> 32));
}
static SageGuid rguid(const uint8_t *p) {
    SageGuid g;
    g.lo = u64(p);
    g.hi = u64(p + 8);
    return g;
}
static void wguid(uint8_t *p, SageGuid g) {
    w64(p, g.lo);
    w64(p + 8, g.hi);
}
static int is(SageGuid g, uint32_t id) { return sage_guid_equal(g, sage_scene_builtin(id)); }
static int key(const void *aa, const void *bb) {
    const SageSceneRecord *a = (const SageSceneRecord *)aa, *b = (const SageSceneRecord *)bb;
    int c = sage_guid_compare(a->entity, b->entity);
    if (c)
        return c;
    c = sage_guid_compare(a->component, b->component);
    return c ? c : sage_guid_compare(a->field, b->field);
}
static int equal(const SageSceneRecord *a, const SageSceneRecord *b) {
    return a->type == b->type && a->size == b->size && !memcmp(a->value, b->value, a->size);
}
static SageSceneRecord *find(const Doc *d, const SageSceneRecord *r) {
    return d->n ? (SageSceneRecord *)bsearch(r, d->r, d->n, sizeof(*d->r), key) : NULL;
}
static void drop(SageScenes *m, Doc *d) {
    sage_free(&m->a, d->r);
    memset(d, 0, sizeof(*d));
}
static SageResult copy(SageScenes *m, const Doc *src, Doc *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->asset = src->asset;
    if (src->n) {
        dst->r = (SageSceneRecord *)sage_alloc(&m->a, (size_t)src->n * sizeof(*src->r));
        if (!dst->r)
            return SAGE_ERR_NOMEM;
        memcpy(dst->r, src->r, (size_t)src->n * sizeof(*src->r));
        dst->n = src->n;
    }
    return SAGE_OK;
}
static SageResult append(SageScenes *m, Doc *d, const SageSceneRecord *r) {
    SageSceneRecord *p;
    if (d->n >= m->cfg.max_records)
        return SAGE_ERR_LIMIT;
    p = (SageSceneRecord *)sage_realloc(&m->a, d->r, (size_t)(d->n + 1) * sizeof(*p));
    if (!p)
        return SAGE_ERR_NOMEM;
    d->r = p;
    d->r[d->n++] = *r;
    return SAGE_OK;
}
static SageResult upsert(SageScenes *m, Doc *d, const SageSceneRecord *r) {
    SageSceneRecord *p = find(d, r);
    SageResult x;
    if (p) {
        *p = *r;
        return SAGE_OK;
    }
    x = append(m, d, r);
    if (x == SAGE_OK)
        if (d->n > 1)
            qsort(d->r, d->n, sizeof(*d->r), key);
    return x;
}
static int builtin(SageGuid c) { return is(c, SAGE_SCENE_TRANSFORM) || is(c, SAGE_SCENE_META); }
static Component *component(SageScenes *m, SageGuid c) {
    uint32_t i;
    for (i = 0; i < m->nc; i++)
        if (sage_guid_equal(c, m->components[i].d.id))
            return m->components + i;
    return NULL;
}
static uint32_t type_size(uint32_t t) {
    if (t == SAGE_SCENE_REFERENCE)
        return 32;
    if (t == SAGE_SCENE_TEXT)
        return 0;
    return sage_schema_field_size((SageSchemaFieldType)t);
}
/* Only field bytes cross the wire. Native padding/pointers are never copied. */
static void transcode(uint8_t *dst, const uint8_t *src, uint32_t type, uint32_t n, int decode) {
    uint32_t i, unit = 4;
    if (type == SAGE_SCHEMA_FIELD_U64 || type == SAGE_SCHEMA_FIELD_I64 ||
        type == SAGE_SCHEMA_FIELD_F64 || type == SAGE_SCHEMA_FIELD_GUID ||
        type == SAGE_SCHEMA_FIELD_ASSET_REF || type == SAGE_SCENE_REFERENCE)
        unit = 8;
    for (i = 0; i < n; i += unit)
        if (unit == 8) {
            uint64_t v;
            if (decode) {
                v = u64(src + i);
                memcpy(dst + i, &v, 8);
            } else {
                memcpy(&v, src + i, 8);
                w64(dst + i, v);
            }
        } else {
            uint32_t v;
            if (decode) {
                v = u32(src + i);
                memcpy(dst + i, &v, 4);
            } else {
                memcpy(&v, src + i, 4);
                w32(dst + i, v);
            }
        }
}
static int value_valid(const SageSceneRecord *r, int delta) {
    uint32_t n = type_size(r->type), i;
    if (sage_guid_is_null(r->entity) || r->size > 64)
        return 0;
    if (r->type == SAGE_SCENE_RESET)
        return 0;
    if (r->type == SAGE_SCENE_DELETE_ENTITY)
        return delta && sage_guid_is_null(r->component) && sage_guid_is_null(r->field) && !r->size;
    if (r->type == SAGE_SCENE_DELETE_COMPONENT)
        return delta && !sage_guid_is_null(r->component) && sage_guid_is_null(r->field) &&
               !r->size && !is(r->component, SAGE_SCENE_META);
    if (!r->type)
        return sage_guid_is_null(r->field) &&
               ((sage_guid_is_null(r->component) && !r->size) ||
                (!sage_guid_is_null(r->component) && r->size == 4 && u32(r->value) > 0));
    if (sage_guid_is_null(r->component) || sage_guid_is_null(r->field))
        return 0;
    if (r->type == SAGE_SCENE_TEXT)
        return r->size > 0 && r->value[r->size - 1] == 0 && !memchr(r->value, 0, r->size - 1);
    if (!n || r->type == SAGE_SCHEMA_FIELD_STR || r->size != n)
        return 0;
    if (r->type == SAGE_SCHEMA_FIELD_BOOL && u32(r->value) > 1)
        return 0;
    if (r->type == SAGE_SCHEMA_FIELD_F64) {
        uint64_t bits = u64(r->value);
        double d;
        memcpy(&d, &bits, 8);
        if (!isfinite(d))
            return 0;
    }
    if (r->type == SAGE_SCHEMA_FIELD_F32 ||
        (r->type >= SAGE_SCHEMA_FIELD_VEC2 && r->type <= SAGE_SCHEMA_FIELD_COLOR_RGBA))
        for (i = 0; i < n; i += 4) {
            uint32_t bits = u32(r->value + i);
            float f;
            memcpy(&f, &bits, 4);
            if (!isfinite(f))
                return 0;
        }
    if (r->type == SAGE_SCHEMA_FIELD_QUAT) {
        float q[4];
        double length = 0;
        transcode((uint8_t *)q, r->value, r->type, 16, 1);
        for (i = 0; i < 4; i++)
            length += (double)q[i] * q[i];
        if (length < 1e-12)
            return 0;
    }
    return 1;
}
static SageResult doc_write(const Doc *d, uint32_t kind, const SageAllocator *a, uint8_t **out,
                            size_t *size) {
    uint8_t *b;
    SageSceneRecord *sorted;
    uint32_t i;
    size_t total;
    if (!out || !size || !d || d->n > MAX_DOC_RECORDS || (d->n && !d->r) ||
        sage_guid_is_null(d->asset))
        return SAGE_ERR_ARGUMENT;
    *out = NULL;
    *size = 0;
    total = DOC_HEADER + (size_t)d->n * DOC_RECORD;
    sorted = (SageSceneRecord *)sage_alloc(a, (d->n ? d->n : 1) * sizeof(*sorted));
    if (!sorted)
        return SAGE_ERR_NOMEM;
    if (d->n)
        memcpy(sorted, d->r, (size_t)d->n * sizeof(*sorted));
    qsort(sorted, d->n, sizeof(*sorted), key);
    for (i = 0; i < d->n; i++)
        if (!value_valid(sorted + i, kind == 2) || (i && !key(sorted + i - 1, sorted + i))) {
            sage_free(a, sorted);
            return SAGE_ERR_ARGUMENT;
        }
    b = (uint8_t *)sage_calloc(a, 1, total);
    if (!b) {
        sage_free(a, sorted);
        return SAGE_ERR_NOMEM;
    }
    memcpy(b, "SAGEWRL1", 8);
    w32(b + 8, 1);
    w32(b + 12, d->n);
    w64(b + 16, total);
    w32(b + 28, kind);
    wguid(b + 32, d->asset);
    for (i = 0; i < d->n; i++) {
        uint8_t *p = b + DOC_HEADER + (size_t)i * DOC_RECORD;
        SageSceneRecord *r = sorted + i;
        wguid(p, r->entity);
        wguid(p + 16, r->component);
        wguid(p + 32, r->field);
        w32(p + 48, r->type);
        w32(p + 52, r->size);
        memcpy(p + 56, r->value, r->size);
    }
    w32(b + 24, sage_crc32(b + DOC_HEADER, total - DOC_HEADER));
    w32(b + 48, sage_crc32(b, 48));
    sage_free(a, sorted);
    *out = b;
    *size = total;
    return SAGE_OK;
}
SageResult sage_scene_document_write(SageGuid asset, const SageSceneRecord *r, uint32_t n,
                                     const SageAllocator *a, uint8_t **out, size_t *size) {
    Doc d;
    d.asset = asset;
    d.r = (SageSceneRecord *)r;
    d.n = n;
    return doc_write(&d, 1, a, out, size);
}
static SageResult parse(SageScenes *m, const uint8_t *b, size_t n, uint32_t kind, Doc *d) {
    uint32_t count, i, j;
    memset(d, 0, sizeof(*d));
    if (!b || n < DOC_HEADER || memcmp(b, "SAGEWRL1", 8) || u32(b + 8) != 1 ||
        u32(b + 28) != kind || u64(b + 16) != n || u32(b + 48) != sage_crc32(b, 48) ||
        u32(b + 52) || u64(b + 56) || u32(b + 24) != sage_crc32(b + DOC_HEADER, n - DOC_HEADER))
        return SAGE_ERR_ARGUMENT;
    count = u32(b + 12);
    if (count > m->cfg.max_records || n != DOC_HEADER + (uint64_t)count * DOC_RECORD)
        return SAGE_ERR_LIMIT;
    d->asset = rguid(b + 32);
    if (sage_guid_is_null(d->asset))
        return SAGE_ERR_ARGUMENT;
    d->r = (SageSceneRecord *)sage_calloc(&m->a, count ? count : 1, sizeof(*d->r));
    if (!d->r)
        return SAGE_ERR_NOMEM;
    d->n = count;
    for (i = 0; i < count; i++) {
        const uint8_t *p = b + DOC_HEADER + (size_t)i * DOC_RECORD;
        SageSceneRecord *r = d->r + i;
        r->entity = rguid(p);
        r->component = rguid(p + 16);
        r->field = rguid(p + 32);
        r->type = u32(p + 48);
        r->size = u32(p + 52);
        if (r->size > 64)
            goto bad;
        memcpy(r->value, p + 56, r->size);
        for (j = 56 + r->size; j < DOC_RECORD; j++)
            if (p[j])
                goto bad;
        if (!value_valid(r, kind == 2) || (i && key(r - 1, r) >= 0))
            goto bad;
    }
    return SAGE_OK;
bad:
    drop(m, d);
    return SAGE_ERR_ARGUMENT;
}
static uint32_t field_info(SageScenes *m, const SageSceneRecord *r, uint32_t *offset) {
    Component *c;
    uint32_t i;
    if (is(r->component, SAGE_SCENE_TRANSFORM)) {
        if (is(r->field, SAGE_SCENE_POSITION)) {
            *offset = (uint32_t)offsetof(SageTransform, position_m);
            return SAGE_SCHEMA_FIELD_VEC3;
        }
        if (is(r->field, SAGE_SCENE_ROTATION)) {
            *offset = (uint32_t)offsetof(SageTransform, rotation_xyzw);
            return SAGE_SCHEMA_FIELD_QUAT;
        }
        if (is(r->field, SAGE_SCENE_SCALE)) {
            *offset = (uint32_t)offsetof(SageTransform, scale);
            return SAGE_SCHEMA_FIELD_VEC3;
        }
        return 0;
    }
    if (is(r->component, SAGE_SCENE_META)) {
        if (is(r->field, SAGE_SCENE_PARENT))
            return SAGE_SCHEMA_FIELD_GUID;
        if (is(r->field, SAGE_SCENE_LABEL))
            return SAGE_SCENE_TEXT;
        return 0;
    }
    c = component(m, r->component);
    if (!c)
        return 0;
    for (i = 0; i < c->d.field_count; i++)
        if (sage_guid_equal(c->fields[i].id, r->field)) {
            *offset = c->fields[i].offset;
            return c->fields[i].type;
        }
    return 0;
}
static uint32_t native_id(SageScenes *m, SageWorld *w, SageGuid id) {
    Component *c;
    if (is(id, SAGE_SCENE_TRANSFORM))
        return SAGE_ECS_COMPONENT_TRANSFORM;
    c = component(m, id);
    return c ? sage_ecs_component_find(w, c->name) : SAGE_ECS_COMPONENT_INVALID;
}
static SageResult build_world(SageScenes *m, const Doc *d, SageWorld **out) {
    SageWorld *w;
    uint32_t i;
    SageResult result = SAGE_ERR_ARGUMENT;
    uint8_t native[4096];
    *out = NULL;
    w = sage_ecs_world_create_ex(&m->cfg.world, &m->a);
    if (!w)
        return SAGE_ERR_NOMEM;
    for (i = 0; i < m->nc; i++) {
        SageComponentDesc desc;
        uint32_t id;
        memset(&desc, 0, sizeof(desc));
        desc.struct_size = sizeof(desc);
        desc.size = m->components[i].d.native_size;
        desc.alignment = 8;
        desc.name = m->components[i].name;
        result = sage_ecs_component_register(w, &desc, &id);
        if (result != SAGE_OK)
            goto fail;
    }
    result = SAGE_ERR_ARGUMENT;
    for (i = 0; i < d->n; i++) {
        const SageSceneRecord *r = d->r + i;
        if (!r->type && sage_guid_is_null(r->component)) {
            if (sage_ecs_entity_create_with_guid(w, r->entity) == SAGE_NULL_ENTITY) {
                result = SAGE_ERR_LIMIT;
                goto fail;
            }
        }
    }
    for (i = 0; i < d->n; i++) {
        const SageSceneRecord *r = d->r + i;
        SageEntity e = sage_ecs_entity_find_by_guid(w, r->entity);
        uint32_t id, off = 0, type;
        const void *current;
        if (e == SAGE_NULL_ENTITY)
            goto fail;
        if (sage_guid_is_null(r->component))
            continue;
        if (!r->type) {
            Component *c = component(m, r->component);
            uint32_t v = builtin(r->component) ? 1 : (c ? c->d.version : 0);
            if (!v || u32(r->value) != v) {
                result = SAGE_ERR_UNSUPPORTED;
                goto fail;
            }
            if (is(r->component, SAGE_SCENE_META))
                continue;
            id = native_id(m, w, r->component);
            memset(native, 0, sizeof(native));
            if (is(r->component, SAGE_SCENE_TRANSFORM)) {
                SageTransform t;
                sage_transform_identity(&t);
                memcpy(native, &t, sizeof(t));
            }
            if (sage_ecs_component_set(w, e, id, native) != SAGE_OK)
                goto fail;
            continue;
        }
        type = field_info(m, r, &off);
        if (!type || type != r->type)
            goto fail;
        if (is(r->component, SAGE_SCENE_META)) {
            if (is(r->field, SAGE_SCENE_LABEL)) {
                if (sage_ecs_entity_set_label(w, e, (const char *)r->value) != SAGE_OK)
                    goto fail;
            }
            continue; /* parents after all native fields */
        }
        id = native_id(m, w, r->component);
        current = sage_ecs_component_get(w, e, id);
        if (!current)
            goto fail;
        memset(native, 0, sizeof(native));
        memcpy(native, current, sage_ecs_component_size(w, id));
        transcode(native + off, r->value, r->type, r->size, 1);
        if (sage_ecs_component_set(w, e, id, native) != SAGE_OK)
            goto fail;
    }
    for (i = 0; i < d->n; i++) {
        const SageSceneRecord *r = d->r + i;
        if (is(r->component, SAGE_SCENE_META) && is(r->field, SAGE_SCENE_PARENT)) {
            SageGuid p = rguid(r->value);
            SageEntity e = sage_ecs_entity_find_by_guid(w, r->entity),
                       parent = sage_guid_is_null(p) ? SAGE_NULL_ENTITY
                                                     : sage_ecs_entity_find_by_guid(w, p);
            if (!sage_guid_is_null(p) && parent == SAGE_NULL_ENTITY)
                goto fail;
            if (sage_ecs_set_parent(w, e, parent) != SAGE_OK)
                goto fail;
        }
    }
    *out = w;
    return SAGE_OK;
fail:
    sage_ecs_world_destroy(w);
    return result == SAGE_OK ? SAGE_ERR_ARGUMENT : result;
}
static SageResult add_marker(SageScenes *m, Doc *d, SageGuid e, SageGuid c, uint32_t version) {
    SageSceneRecord r;
    memset(&r, 0, sizeof(r));
    r.entity = e;
    r.component = c;
    if (!sage_guid_is_null(c)) {
        r.size = 4;
        w32(r.value, version);
    }
    return append(m, d, &r);
}
static SageResult add_field(SageScenes *m, Doc *d, SageGuid e, SageGuid c, SageGuid f,
                            uint32_t type, const void *native, uint32_t n) {
    SageSceneRecord r;
    memset(&r, 0, sizeof(r));
    r.entity = e;
    r.component = c;
    r.field = f;
    r.type = type;
    r.size = n;
    if (type == SAGE_SCENE_TEXT)
        memcpy(r.value, native, n);
    else
        transcode(r.value, (const uint8_t *)native, type, n, 0);
    if (!value_valid(&r, 0))
        return SAGE_ERR_ARGUMENT;
    return append(m, d, &r);
}
static SageResult capture_world(SageScenes *m, SageWorld *w, SageGuid asset, Doc *d) {
    uint32_t count = sage_ecs_entity_count(w), i, j, k;
    SageEntity *entities;
    SageResult r = SAGE_OK;
    memset(d, 0, sizeof(*d));
    d->asset = asset;
    entities = (SageEntity *)sage_alloc(&m->a, (count ? count : 1) * sizeof(*entities));
    if (!entities)
        return SAGE_ERR_NOMEM;
    if (sage_ecs_entity_snapshot(w, entities, count) != count) {
        r = SAGE_ERR_BUSY;
        goto done;
    }
#define ADD(call)                                                                                  \
    do {                                                                                           \
        r = (call);                                                                                \
        if (r != SAGE_OK)                                                                          \
            goto done;                                                                             \
    } while (0)
    for (i = 0; i < count; i++) {
        SageEntity e = entities[i];
        SageGuid g = sage_ecs_entity_guid(w, e), parent = sage_guid_null();
        const SageTransform *t = sage_ecs_transform_get(w, e);
        const SageHierarchy *h = sage_ecs_hierarchy_get(w, e);
        const char *label = sage_ecs_entity_label(w, e);
        ADD(add_marker(m, d, g, sage_guid_null(), 0));
        ADD(add_marker(m, d, g, sage_scene_builtin(SAGE_SCENE_META), 1));
        if (h && h->parent != SAGE_NULL_ENTITY)
            parent = sage_ecs_entity_guid(w, h->parent);
        ADD(add_field(m, d, g, sage_scene_builtin(SAGE_SCENE_META),
                      sage_scene_builtin(SAGE_SCENE_PARENT), SAGE_SCHEMA_FIELD_GUID, &parent, 16));
        if (!label)
            label = "";
        if (strlen(label) >= 64) {
            r = SAGE_ERR_LIMIT;
            goto done;
        }
        ADD(add_field(m, d, g, sage_scene_builtin(SAGE_SCENE_META),
                      sage_scene_builtin(SAGE_SCENE_LABEL), SAGE_SCENE_TEXT, label,
                      (uint32_t)strlen(label) + 1));
        if (t) {
            ADD(add_marker(m, d, g, sage_scene_builtin(SAGE_SCENE_TRANSFORM), 1));
            ADD(add_field(m, d, g, sage_scene_builtin(SAGE_SCENE_TRANSFORM),
                          sage_scene_builtin(SAGE_SCENE_POSITION), SAGE_SCHEMA_FIELD_VEC3,
                          t->position_m, 12));
            ADD(add_field(m, d, g, sage_scene_builtin(SAGE_SCENE_TRANSFORM),
                          sage_scene_builtin(SAGE_SCENE_ROTATION), SAGE_SCHEMA_FIELD_QUAT,
                          t->rotation_xyzw, 16));
            ADD(add_field(m, d, g, sage_scene_builtin(SAGE_SCENE_TRANSFORM),
                          sage_scene_builtin(SAGE_SCENE_SCALE), SAGE_SCHEMA_FIELD_VEC3, t->scale,
                          12));
        }
        for (j = 0; j < m->nc; j++) {
            Component *c = m->components + j;
            uint32_t id = native_id(m, w, c->d.id);
            const uint8_t *data = (const uint8_t *)sage_ecs_component_get(w, e, id);
            if (!data)
                continue;
            ADD(add_marker(m, d, g, c->d.id, c->d.version));
            for (k = 0; k < c->d.field_count; k++) {
                SageSceneField *f = c->fields + k;
                ADD(add_field(m, d, g, c->d.id, f->id, f->type, data + f->offset,
                              type_size(f->type)));
            }
        }
    }
    if (d->n > 1)
        qsort(d->r, d->n, sizeof(*d->r), key);
done:
    sage_free(&m->a, entities);
    if (r != SAGE_OK)
        drop(m, d);
    return r;
#undef ADD
}
static int entity_exists(const Doc *d, SageGuid e) {
    SageSceneRecord k;
    memset(&k, 0, sizeof(k));
    k.entity = e;
    {
        SageSceneRecord *p = find(d, &k);
        return p && !p->type;
    }
}
static int component_exists(const Doc *d, SageGuid e, SageGuid c) {
    SageSceneRecord k;
    memset(&k, 0, sizeof(k));
    k.entity = e;
    k.component = c;
    {
        SageSceneRecord *p = find(d, &k);
        return p && !p->type;
    }
}
static int tombstone(const Doc *d, const SageSceneRecord *r) {
    SageSceneRecord k, *p;
    memset(&k, 0, sizeof(k));
    k.entity = r->entity;
    p = find(d, &k);
    if (p && p->type == SAGE_SCENE_DELETE_ENTITY)
        return 1;
    k.component = r->component;
    p = find(d, &k);
    return p && p->type == SAGE_SCENE_DELETE_COMPONENT;
}
static void conflict(SageSceneConflict *c, const SageSceneRecord *r) {
    if (c) {
        if (!c->missing_targets) {
            c->entity = r->entity;
            c->component = r->component;
            c->field = r->field;
        }
        c->missing_targets++;
    }
}
static SageResult merge(SageScenes *m, const Doc *base, const Doc *delta, Doc *out,
                        SageSceneConflict *report) {
    uint32_t i;
    SageResult r;
    memset(out, 0, sizeof(*out));
    out->asset = base->asset;
    if (report)
        memset(report, 0, sizeof(*report));
    for (i = 0; i < delta->n; i++) {
        const SageSceneRecord *p = delta->r + i;
        if (p->type == SAGE_SCENE_DELETE_ENTITY || p->type == SAGE_SCENE_DELETE_COMPONENT)
            continue;
        if (!sage_guid_is_null(p->component) && !entity_exists(base, p->entity) &&
            !entity_exists(delta, p->entity)) {
            conflict(report, p);
            return SAGE_ERR_NOT_FOUND;
        }
        if (!sage_guid_is_null(p->field) && !component_exists(base, p->entity, p->component) &&
            !component_exists(delta, p->entity, p->component)) {
            conflict(report, p);
            return SAGE_ERR_NOT_FOUND;
        }
    }
    for (i = 0; i < base->n; i++)
        if (!tombstone(delta, base->r + i) && !find(delta, base->r + i)) {
            r = append(m, out, base->r + i);
            if (r != SAGE_OK)
                goto bad;
        }
    for (i = 0; i < delta->n; i++)
        if (delta->r[i].type != SAGE_SCENE_DELETE_ENTITY &&
            delta->r[i].type != SAGE_SCENE_DELETE_COMPONENT && !tombstone(delta, delta->r + i)) {
            r = append(m, out, delta->r + i);
            if (r != SAGE_OK)
                goto bad;
        }
    if (out->n > 1)
        qsort(out->r, out->n, sizeof(*out->r), key);
    return SAGE_OK;
bad:
    drop(m, out);
    return r;
}
static SageResult difference(SageScenes *m, const Doc *base, const Doc *current, Doc *delta) {
    uint32_t i;
    SageResult r;
    memset(delta, 0, sizeof(*delta));
    delta->asset = base->asset;
    for (i = 0; i < base->n; i++) {
        SageSceneRecord k = base->r[i];
        if (!sage_guid_is_null(k.field))
            continue;
        if (sage_guid_is_null(k.component) && !entity_exists(current, k.entity)) {
            k.type = SAGE_SCENE_DELETE_ENTITY;
            k.size = 0;
            memset(k.value, 0, 64);
            r = append(m, delta, &k);
            if (r != SAGE_OK)
                goto bad;
        } else if (!sage_guid_is_null(k.component) && entity_exists(current, k.entity) &&
                   !component_exists(current, k.entity, k.component)) {
            k.type = SAGE_SCENE_DELETE_COMPONENT;
            k.size = 0;
            memset(k.value, 0, 64);
            r = append(m, delta, &k);
            if (r != SAGE_OK)
                goto bad;
        }
    }
    for (i = 0; i < current->n; i++) {
        SageSceneRecord *old = find(base, current->r + i);
        if (!old || !equal(old, current->r + i)) {
            r = append(m, delta, current->r + i);
            if (r != SAGE_OK)
                goto bad;
        }
    }
    if (delta->n > 1)
        qsort(delta->r, delta->n, sizeof(*delta->r), key);
    return SAGE_OK;
bad:
    drop(m, delta);
    return r;
}
static SageResult current_delta(SageScenes *m, Slot *s, Doc *out) {
    Doc current;
    SageResult r;
    if (!s->world)
        return copy(m, &s->delta, out);
    r = capture_world(m, s->world, s->base.asset, &current);
    if (r != SAGE_OK)
        return r;
    r = difference(m, &s->base, &current, out);
    if (r == SAGE_OK) {
        uint32_t i;
        for (i = 0; i < s->delta.n; i++) {
            const SageSceneRecord *old = s->delta.r + i;
            SageSceneRecord *now = find(&current, old);
            int keep = now && equal(now, old);
            if (old->type == SAGE_SCENE_DELETE_ENTITY)
                keep = !entity_exists(&current, old->entity);
            if (old->type == SAGE_SCENE_DELETE_COMPONENT)
                keep = !component_exists(&current, old->entity, old->component);
            if (keep) {
                r = upsert(m, out, old);
                if (r != SAGE_OK) {
                    drop(m, out);
                    break;
                }
            }
        }
    }
    drop(m, &current);
    return r;
}
static int held(SageScenes *m, uint32_t slot) {
    uint32_t i;
    for (i = 0; i < MAX_LEASES; i++)
        if (m->held[i].token && (slot == UINT32_MAX || m->held[i].slot == slot))
            return 1;
    return 0;
}
static Slot *slot(SageScenes *m, SageGuid id) {
    uint32_t i;
    if (!m || sage_guid_is_null(id))
        return NULL;
    for (i = 0; i < m->cfg.max_worlds; i++)
        if (sage_guid_equal(m->slots[i].id, id))
            return m->slots + i;
    return NULL;
}
static void free_slot(SageScenes *m, Slot *s) {
    uint32_t i;
    if (s->world)
        sage_ecs_world_destroy(s->world);
    drop(m, &s->base);
    drop(m, &s->delta);
    for (i = 0; i < s->undo_n; i++)
        drop(m, s->undo + i);
    sage_free(&m->a, s->undo);
    memset(s, 0, sizeof(*s));
}
SageScenesConfig sage_scenes_config_default(void) {
    SageScenesConfig c;
    c.max_worlds = 8;
    c.max_components = 32;
    c.max_records = 16384;
    c.undo_depth = 16;
    c.world = sage_ecs_config_default();
    return c;
}
SageScenes *sage_scenes_create(const SageScenesConfig *config, const SageAllocator *a) {
    SageScenesConfig c = config ? *config : sage_scenes_config_default();
    SageScenes *m;
    if (!c.max_worlds || c.max_worlds > 64 || !c.max_components || c.max_components > 128 ||
        !c.max_records || c.max_records > MAX_DOC_RECORDS || c.undo_depth > 256)
        return NULL;
    m = (SageScenes *)sage_calloc(a, 1, sizeof(*m));
    if (!m)
        return NULL;
    m->a = a ? *a : sage_allocator_default();
    m->cfg = c;
    m->cookie = new_cookie();
    m->slots = (Slot *)sage_calloc(&m->a, c.max_worlds, sizeof(*m->slots));
    m->components = (Component *)sage_calloc(&m->a, c.max_components, sizeof(*m->components));
    if (!m->cookie || !m->slots || !m->components) {
        sage_free(&m->a, m->slots);
        sage_free(&m->a, m->components);
        sage_free(&m->a, m);
        return NULL;
    }
    return m;
}
SageResult sage_scenes_destroy(SageScenes *m) {
    SageAllocator a;
    uint32_t i;
    if (!m)
        return SAGE_ERR_ARGUMENT;
    if (m->preparing || held(m, UINT32_MAX))
        return SAGE_ERR_BUSY;
    a = m->a;
    for (i = 0; i < m->cfg.max_worlds; i++)
        free_slot(m, m->slots + i);
    sage_free(&a, m->slots);
    sage_free(&a, m->components);
    sage_free(&a, m);
    return SAGE_OK;
}
SageResult sage_scenes_register(SageScenes *m, const SageSceneComponent *d) {
    uint32_t i, j;
    Component *c;
    if (!m || !d || sage_guid_is_null(d->id) || sage_guid_is_null(d->owner) ||
        d->id.hi == SAGE_SCENE_BUILTIN_HI || !d->version || !d->native_size ||
        d->native_size > 4096 || !d->field_count || d->field_count > MAX_FIELDS || !d->fields ||
        !d->name || !d->name[0] || strlen(d->name) >= 64)
        return SAGE_ERR_ARGUMENT;
    if (m->preparing)
        return SAGE_ERR_BUSY;
    for (i = 0; i < m->cfg.max_worlds; i++)
        if (m->slots[i].world)
            return SAGE_ERR_BUSY;
    if (m->nc == m->cfg.max_components)
        return SAGE_ERR_LIMIT;
    for (i = 0; i < m->nc; i++)
        if (sage_guid_equal(d->id, m->components[i].d.id) ||
            !strcmp(d->name, m->components[i].name))
            return SAGE_ERR_ARGUMENT;
    for (i = 0; i < d->field_count; i++) {
        uint32_t n = type_size(d->fields[i].type);
        if (!n || d->fields[i].type == SAGE_SCHEMA_FIELD_STR ||
            sage_guid_is_null(d->fields[i].id) || n > d->native_size ||
            d->fields[i].offset > d->native_size - n ||
            (d->fields[i].flags & ~SAGE_SCENE_FIELD_SOFT))
            return SAGE_ERR_ARGUMENT;
        for (j = 0; j < i; j++) {
            uint32_t other = type_size(d->fields[j].type);
            if (sage_guid_equal(d->fields[i].id, d->fields[j].id) ||
                (d->fields[i].offset < d->fields[j].offset + other &&
                 d->fields[j].offset < d->fields[i].offset + n))
                return SAGE_ERR_ARGUMENT;
        }
    }
    c = m->components + m->nc++;
    memset(c, 0, sizeof(*c));
    c->d = *d;
    memcpy(c->fields, d->fields, d->field_count * sizeof(*d->fields));
    strcpy(c->name, d->name);
    c->d.fields = c->fields;
    c->d.name = c->name;
    return SAGE_OK;
}
SageResult sage_scenes_unregister_owner(SageScenes *m, SageGuid owner) {
    uint32_t i, j, k;
    if (!m || sage_guid_is_null(owner))
        return SAGE_ERR_ARGUMENT;
    if (m->preparing || held(m, UINT32_MAX))
        return SAGE_ERR_BUSY;
    for (i = 0; i < m->cfg.max_worlds; i++) {
        Slot *s = m->slots + i;
        if (s->world)
            return SAGE_ERR_BUSY;
        for (j = 0; j < m->nc; j++)
            if (sage_guid_equal(m->components[j].d.owner, owner)) {
                for (k = 0; k < s->base.n; k++)
                    if (sage_guid_equal(s->base.r[k].component, m->components[j].d.id))
                        return SAGE_ERR_BUSY;
                for (k = 0; k < s->delta.n; k++)
                    if (sage_guid_equal(s->delta.r[k].component, m->components[j].d.id))
                        return SAGE_ERR_BUSY;
            }
    }
    for (i = 0; i < m->nc;)
        if (sage_guid_equal(m->components[i].d.owner, owner)) {
            memmove(m->components + i, m->components + i + 1,
                    (m->nc - i - 1) * sizeof(*m->components));
            m->nc--;
        } else
            i++;
    for (i = 0; i < m->nc; i++) {
        m->components[i].d.fields = m->components[i].fields;
        m->components[i].d.name = m->components[i].name;
    }
    return SAGE_OK;
}
SageResult sage_scenes_open(SageScenes *m, SageGuid id, const uint8_t *b, size_t n, int persistent,
                            SageSceneConflict *report) {
    Doc input = {0}, base = {0}, delta = {0}, effective = {0};
    SageWorld *initial = NULL, *world = NULL;
    Slot *s;
    uint32_t i;
    SageResult r;
    if (!m || sage_guid_is_null(id))
        return SAGE_ERR_ARGUMENT;
    if (m->preparing)
        return SAGE_ERR_BUSY;
    s = slot(m, id);
    if (s && held(m, (uint32_t)(s - m->slots)))
        return SAGE_ERR_BUSY;
    if (!s) {
        for (i = 0; i < m->cfg.max_worlds; i++)
            if (sage_guid_is_null(m->slots[i].id)) {
                s = m->slots + i;
                break;
            }
        if (!s)
            return SAGE_ERR_LIMIT;
    }
    if (m->next_epoch == UINT64_MAX)
        return SAGE_ERR_LIMIT;
    r = parse(m, b, n, 1, &input);
    if (r != SAGE_OK)
        goto done;
    if (!sage_guid_is_null(s->id) &&
        (!sage_guid_equal(s->base.asset, input.asset) || s->persistent != !!persistent)) {
        r = SAGE_ERR_ARGUMENT;
        goto done;
    }
    r = build_world(m, &input, &initial);
    if (r != SAGE_OK)
        goto done;
    r = capture_world(m, initial, input.asset, &base);
    if (r != SAGE_OK)
        goto done;
    if (!sage_guid_is_null(s->id))
        r = current_delta(m, s, &delta);
    else
        delta.asset = input.asset;
    if (r != SAGE_OK)
        goto done;
    r = merge(m, &base, &delta, &effective, report);
    if (r != SAGE_OK)
        goto done;
    r = build_world(m, &effective, &world);
    if (r != SAGE_OK)
        goto done;
    if (!sage_guid_is_null(s->id))
        s->rng_state = s->world ? sage_ecs_guid_rng_state(s->world) : s->rng_state;
    else
        s->rng_state = sage_ecs_guid_rng_state(world);
    (void)sage_ecs_guid_rng_restore(world, s->rng_state);
    if (s->world)
        sage_ecs_world_destroy(s->world);
    drop(m, &s->base);
    drop(m, &s->delta);
    s->world = world;
    world = NULL;
    s->base = base;
    memset(&base, 0, sizeof(base));
    s->delta = delta;
    memset(&delta, 0, sizeof(delta));
    s->id = id;
    s->persistent = !!persistent;
    s->epoch = ++m->next_epoch;
    r = SAGE_OK;
done:
    if (initial)
        sage_ecs_world_destroy(initial);
    if (world)
        sage_ecs_world_destroy(world);
    drop(m, &input);
    drop(m, &base);
    drop(m, &delta);
    drop(m, &effective);
    return r;
}
SageResult sage_scenes_unload(SageScenes *m, SageGuid id) {
    Slot *s = slot(m, id);
    Doc delta;
    SageResult r;
    if (!s)
        return SAGE_ERR_NOT_FOUND;
    if (m->preparing || held(m, (uint32_t)(s - m->slots)))
        return SAGE_ERR_BUSY;
    if (!s->world)
        return SAGE_OK;
    r = current_delta(m, s, &delta);
    if (r != SAGE_OK)
        return r;
    s->rng_state = sage_ecs_guid_rng_state(s->world);
    sage_ecs_world_destroy(s->world);
    s->world = NULL;
    drop(m, &s->delta);
    s->delta = delta;
    return SAGE_OK;
}
SageResult sage_scenes_forget(SageScenes *m, SageGuid id) {
    Slot *s = slot(m, id);
    if (!s)
        return SAGE_ERR_NOT_FOUND;
    if (m->preparing || held(m, (uint32_t)(s - m->slots)))
        return SAGE_ERR_BUSY;
    free_slot(m, s);
    return SAGE_OK;
}
SageResult sage_scenes_acquire(SageScenes *m, SageGuid id, SageSceneLease *out) {
    Slot *s = slot(m, id);
    uint32_t i;
    if (!s || !s->world)
        return SAGE_ERR_NOT_FOUND;
    if (!out)
        return SAGE_ERR_ARGUMENT;
    if (m->preparing)
        return SAGE_ERR_BUSY;
    if (m->next_token == UINT32_MAX)
        return SAGE_ERR_LIMIT;
    for (i = 0; i < MAX_LEASES; i++)
        if (!m->held[i].token) {
            Held *h = m->held + i;
            h->token = ++m->next_token;
            h->slot = (uint32_t)(s - m->slots);
            h->epoch = s->epoch;
            out->manager = m->cookie;
            out->slot = h->slot;
            out->epoch = h->epoch;
            out->token = h->token;
            return SAGE_OK;
        }
    return SAGE_ERR_LIMIT;
}
static Held *lease(SageScenes *m, SageSceneLease l) {
    uint32_t i;
    if (!m || l.manager != m->cookie || l.slot >= m->cfg.max_worlds || !l.token)
        return NULL;
    for (i = 0; i < MAX_LEASES; i++)
        if (m->held[i].token == l.token && m->held[i].epoch == l.epoch && m->held[i].slot == l.slot)
            return m->held + i;
    return NULL;
}
SageResult sage_scenes_release(SageScenes *m, SageSceneLease l) {
    Held *h = lease(m, l);
    if (!h)
        return SAGE_ERR_INVALID_ENTITY;
    h->token = 0;
    return SAGE_OK;
}
SageWorld *sage_scenes_world(SageScenes *m, SageSceneLease l) {
    return lease(m, l) ? m->slots[l.slot].world : NULL;
}
uint32_t sage_scenes_component_id(SageScenes *m, SageSceneLease l, SageGuid c) {
    SageWorld *w = sage_scenes_world(m, l);
    return w ? native_id(m, w, c) : SAGE_ECS_COMPONENT_INVALID;
}
SageResult sage_scenes_resolve(SageScenes *m, SageSceneRef ref, SageSceneLease *out,
                               SageEntity *entity) {
    Slot *s = slot(m, ref.world);
    SageEntity e;
    if (!s || !s->world)
        return SAGE_ERR_NOT_FOUND;
    if (!out || !entity)
        return SAGE_ERR_ARGUMENT;
    e = sage_ecs_entity_find_by_guid(s->world, ref.entity);
    if (e == SAGE_NULL_ENTITY)
        return SAGE_ERR_NOT_FOUND;
    {
        SageResult r = sage_scenes_acquire(m, ref.world, out);
        if (r == SAGE_OK)
            *entity = e;
        return r;
    }
}
static int reset_match(const SageSceneRecord *target, const SageSceneRecord *p) {
    return sage_guid_equal(target->entity, p->entity) &&
           (sage_guid_is_null(p->component) ||
            (sage_guid_equal(target->component, p->component) &&
             (sage_guid_is_null(p->field) || sage_guid_equal(target->field, p->field))));
}
SageResult sage_scenes_edit(SageScenes *m, SageGuid id, const SageSceneRecord *patches,
                            uint32_t count, SageSceneConflict *report) {
    Slot *s = slot(m, id);
    Doc before = {0}, delta = {0}, effective = {0};
    SageWorld *world = NULL;
    SageResult r;
    uint32_t i, j;
    if (!s)
        return SAGE_ERR_NOT_FOUND;
    if (count && !patches)
        return SAGE_ERR_ARGUMENT;
    if (m->preparing || held(m, (uint32_t)(s - m->slots)))
        return SAGE_ERR_BUSY;
    if (m->next_epoch == UINT64_MAX)
        return SAGE_ERR_LIMIT;
    r = current_delta(m, s, &before);
    if (r != SAGE_OK)
        goto done;
    r = copy(m, &before, &delta);
    if (r != SAGE_OK)
        goto done;
    for (i = 0; i < count; i++) {
        const SageSceneRecord *p = patches + i;
        if (p->type == SAGE_SCENE_RESET || p->type == SAGE_SCENE_DELETE_ENTITY ||
            p->type == SAGE_SCENE_DELETE_COMPONENT) {
            if (sage_guid_is_null(p->entity) || p->size) {
                r = SAGE_ERR_ARGUMENT;
                goto done;
            }
            if (p->type != SAGE_SCENE_RESET && !value_valid(p, 1)) {
                r = SAGE_ERR_ARGUMENT;
                goto done;
            }
            for (j = 0; j < delta.n;)
                if (reset_match(delta.r + j, p)) {
                    memmove(delta.r + j, delta.r + j + 1, (delta.n - j - 1) * sizeof(*delta.r));
                    delta.n--;
                } else
                    j++;
            if (p->type == SAGE_SCENE_RESET)
                continue;
        } else if (!value_valid(p, 1)) {
            r = SAGE_ERR_ARGUMENT;
            goto done;
        }
        r = upsert(m, &delta, p);
        if (r != SAGE_OK)
            goto done;
    }
    r = merge(m, &s->base, &delta, &effective, report);
    if (r != SAGE_OK)
        goto done;
    r = build_world(m, &effective, &world);
    if (r != SAGE_OK)
        goto done;
    if (m->cfg.undo_depth && !s->undo) {
        s->undo = (Doc *)sage_calloc(&m->a, m->cfg.undo_depth, sizeof(*s->undo));
        if (!s->undo) {
            r = SAGE_ERR_NOMEM;
            goto done;
        }
    }
    if (m->cfg.undo_depth) {
        if (s->undo_n == m->cfg.undo_depth) {
            drop(m, s->undo);
            memmove(s->undo, s->undo + 1, (s->undo_n - 1) * sizeof(*s->undo));
            s->undo_n--;
        }
        s->undo[s->undo_n++] = before;
        memset(&before, 0, sizeof(before));
    }
    drop(m, &s->delta);
    s->delta = delta;
    memset(&delta, 0, sizeof(delta));
    s->rng_state = s->world ? sage_ecs_guid_rng_state(s->world) : s->rng_state;
    (void)sage_ecs_guid_rng_restore(world, s->rng_state);
    if (s->world) {
        sage_ecs_world_destroy(s->world);
        s->world = world;
        world = NULL;
    }
    s->epoch = ++m->next_epoch;
    r = SAGE_OK;
done:
    if (world)
        sage_ecs_world_destroy(world);
    drop(m, &before);
    drop(m, &delta);
    drop(m, &effective);
    return r;
}
SageResult sage_scenes_undo(SageScenes *m, SageGuid id) {
    Slot *s = slot(m, id);
    Doc effective = {0};
    SageWorld *world = NULL;
    SageResult r;
    if (!s || !s->undo_n)
        return SAGE_ERR_NOT_FOUND;
    if (m->preparing || held(m, (uint32_t)(s - m->slots)))
        return SAGE_ERR_BUSY;
    if (m->next_epoch == UINT64_MAX)
        return SAGE_ERR_LIMIT;
    r = merge(m, &s->base, s->undo + s->undo_n - 1, &effective, NULL);
    if (r != SAGE_OK)
        return r;
    r = build_world(m, &effective, &world);
    drop(m, &effective);
    if (r != SAGE_OK)
        return r;
    drop(m, &s->delta);
    s->delta = s->undo[--s->undo_n];
    memset(s->undo + s->undo_n, 0, sizeof(*s->undo));
    s->rng_state = s->world ? sage_ecs_guid_rng_state(s->world) : s->rng_state;
    (void)sage_ecs_guid_rng_restore(world, s->rng_state);
    if (s->world) {
        sage_ecs_world_destroy(s->world);
        s->world = world;
    } else
        sage_ecs_world_destroy(world);
    s->epoch = ++m->next_epoch;
    return SAGE_OK;
}
SageResult sage_scenes_begin_play(SageScenes *m, SageGuid authoring, SageGuid session) {
    Slot *s = slot(m, authoring);
    Doc current = {0};
    uint8_t *b = NULL;
    size_t n = 0;
    SageResult r;
    uint32_t i;
    if (!s || !s->world)
        return SAGE_ERR_NOT_FOUND;
    if (sage_guid_is_null(session) || slot(m, session))
        return SAGE_ERR_ARGUMENT;
    if (m->preparing || held(m, (uint32_t)(s - m->slots)))
        return SAGE_ERR_BUSY;
    r = capture_world(m, s->world, s->base.asset, &current);
    if (r != SAGE_OK)
        return r;
    for (i = 0; i < current.n; i++)
        if (current.r[i].type == SAGE_SCENE_REFERENCE &&
            sage_guid_equal(rguid(current.r[i].value), authoring))
            wguid(current.r[i].value, session);
    r = doc_write(&current, 1, &m->a, &b, &n);
    if (r == SAGE_OK)
        r = sage_scenes_open(m, session, b, n, 0, NULL);
    if (r == SAGE_OK) {
        Slot *play = slot(m, session);
        play->rng_state = sage_ecs_guid_rng_state(s->world);
        (void)sage_ecs_guid_rng_restore(play->world, play->rng_state);
    }
    sage_free(&m->a, b);
    drop(m, &current);
    return r;
}
static int slot_order(const void *aa, const void *bb) {
    return sage_guid_compare((*(Slot *const *)aa)->id, (*(Slot *const *)bb)->id);
}
SageResult sage_scenes_capture(SageScenes *m, const SageAllocator *a, uint8_t **out, size_t *size) {
    Slot **sorted;
    Doc *deltas;
    uint8_t **base_bytes, **delta_bytes, *b = NULL;
    size_t *bn, *dn, total = 32, off;
    uint32_t i, count = 0;
    SageResult r = SAGE_OK;
    if (!m || !out || !size)
        return SAGE_ERR_ARGUMENT;
    *out = NULL;
    *size = 0;
    if (m->preparing || held(m, UINT32_MAX))
        return SAGE_ERR_BUSY;
    sorted = (Slot **)sage_calloc(&m->a, m->cfg.max_worlds, sizeof(*sorted));
    deltas = (Doc *)sage_calloc(&m->a, m->cfg.max_worlds, sizeof(*deltas));
    base_bytes = (uint8_t **)sage_calloc(&m->a, m->cfg.max_worlds, sizeof(*base_bytes));
    delta_bytes = (uint8_t **)sage_calloc(&m->a, m->cfg.max_worlds, sizeof(*delta_bytes));
    bn = (size_t *)sage_calloc(&m->a, m->cfg.max_worlds, sizeof(*bn));
    dn = (size_t *)sage_calloc(&m->a, m->cfg.max_worlds, sizeof(*dn));
    if (!sorted || !deltas || !base_bytes || !delta_bytes || !bn || !dn) {
        r = SAGE_ERR_NOMEM;
        goto done;
    }
    for (i = 0; i < m->cfg.max_worlds; i++)
        if (!sage_guid_is_null(m->slots[i].id) && m->slots[i].persistent)
            sorted[count++] = m->slots + i;
    qsort(sorted, count, sizeof(*sorted), slot_order);
    for (i = 0; i < count; i++) {
        r = current_delta(m, sorted[i], deltas + i);
        if (r != SAGE_OK)
            goto done;
        r = doc_write(&sorted[i]->base, 1, &m->a, base_bytes + i, bn + i);
        if (r != SAGE_OK)
            goto done;
        r = doc_write(deltas + i, 2, &m->a, delta_bytes + i, dn + i);
        if (r != SAGE_OK)
            goto done;
        if (total > UINT32_MAX - 64 - bn[i] || dn[i] > UINT32_MAX - total - 64 - bn[i]) {
            r = SAGE_ERR_LIMIT;
            goto done;
        }
        total += 64 + bn[i] + dn[i];
    }
    b = (uint8_t *)sage_calloc(a, 1, total);
    if (!b) {
        r = SAGE_ERR_NOMEM;
        goto done;
    }
    memcpy(b, "SAGEWSS1", 8);
    w32(b + 8, 1);
    w32(b + 12, count);
    w64(b + 16, total);
    off = 32;
    for (i = 0; i < count; i++) {
        wguid(b + off, sorted[i]->id);
        wguid(b + off + 16, sorted[i]->base.asset);
        w64(b + off + 32, bn[i]);
        w64(b + off + 40, dn[i]);
        w32(b + off + 48, 1);
        w32(b + off + 52, 1); /* S3 splitmix64 GUID stream algorithm */
        w64(b + off + 56,
            sorted[i]->world ? sage_ecs_guid_rng_state(sorted[i]->world) : sorted[i]->rng_state);
        memcpy(b + off + 64, base_bytes[i], bn[i]);
        memcpy(b + off + 64 + bn[i], delta_bytes[i], dn[i]);
        off += 64 + bn[i] + dn[i];
    }
    w32(b + 24, sage_crc32(b + 32, total - 32));
    w32(b + 28, sage_crc32(b, 28));
    *out = b;
    *size = total;
    b = NULL;
done:
    for (i = 0; i < m->cfg.max_worlds; i++) {
        if (deltas)
            drop(m, deltas + i);
        if (base_bytes)
            sage_free(&m->a, base_bytes[i]);
        if (delta_bytes)
            sage_free(&m->a, delta_bytes[i]);
    }
    sage_free(&m->a, sorted);
    sage_free(&m->a, deltas);
    sage_free(&m->a, base_bytes);
    sage_free(&m->a, delta_bytes);
    sage_free(&m->a, bn);
    sage_free(&m->a, dn);
    sage_free(a, b);
    return r;
}
static SageScenes *clone_registry(SageScenes *m) {
    SageScenes *stage = sage_scenes_create(&m->cfg, &m->a);
    uint32_t i;
    if (!stage)
        return NULL;
    for (i = 0; i < m->nc; i++)
        if (sage_scenes_register(stage, &m->components[i].d) != SAGE_OK) {
            sage_scenes_destroy(stage);
            return NULL;
        }
    return stage;
}
static SageResult restore_stage(SageScenes *m, const uint8_t *b, size_t n, SageScenes **out) {
    SageScenes *stage = NULL;
    SageGuid prev = sage_guid_null();
    uint32_t i, count;
    size_t off = 32;
    SageResult r = SAGE_ERR_ARGUMENT;
    *out = NULL;
    if (!b || n < 32 || memcmp(b, "SAGEWSS1", 8) || u32(b + 8) != 1 || u64(b + 16) != n ||
        u32(b + 28) != sage_crc32(b, 28) || u32(b + 24) != sage_crc32(b + 32, n - 32))
        return SAGE_ERR_ARGUMENT;
    count = u32(b + 12);
    if (count > m->cfg.max_worlds)
        return SAGE_ERR_LIMIT;
    stage = clone_registry(m);
    if (!stage)
        return SAGE_ERR_NOMEM;
    for (i = 0; i < count; i++) {
        Slot *s = stage->slots + i;
        uint64_t bn, dn;
        Doc effective = {0};
        SageWorld *test = NULL;
        if (off > n || n - off < 64)
            goto bad;
        s->id = rguid(b + off);
        s->persistent = 1;
        bn = u64(b + off + 32);
        dn = u64(b + off + 40);
        if (sage_guid_is_null(s->id) || (i && sage_guid_compare(prev, s->id) >= 0) ||
            u32(b + off + 48) != 1 || u32(b + off + 52) != 1 || bn > n - off - 64 ||
            dn > n - off - 64 - bn)
            goto bad;
        prev = s->id;
        s->rng_state = u64(b + off + 56);
        r = parse(stage, b + off + 64, (size_t)bn, 1, &s->base);
        if (r != SAGE_OK)
            goto bad;
        r = parse(stage, b + off + 64 + bn, (size_t)dn, 2, &s->delta);
        if (r != SAGE_OK)
            goto bad;
        if (!sage_guid_equal(s->base.asset, rguid(b + off + 16)) ||
            !sage_guid_equal(s->base.asset, s->delta.asset)) {
            r = SAGE_ERR_ARGUMENT;
            goto bad;
        }
        /* Validate even base records hidden by a tombstone. Unknown plugin
         * schemas must not be silently accepted just because they are unloaded. */
        r = build_world(stage, &s->base, &test);
        if (r != SAGE_OK)
            goto bad;
        sage_ecs_world_destroy(test);
        test = NULL;
        r = merge(stage, &s->base, &s->delta, &effective, NULL);
        if (r == SAGE_OK)
            r = build_world(stage, &effective, &test);
        if (test)
            sage_ecs_world_destroy(test);
        drop(stage, &effective);
        if (r != SAGE_OK)
            goto bad;
        off += 64 + (size_t)bn + (size_t)dn;
    }
    if (off != n) {
        r = SAGE_ERR_ARGUMENT;
        goto bad;
    }
    *out = stage;
    return SAGE_OK;
bad:
    sage_scenes_destroy(stage);
    return r == SAGE_OK ? SAGE_ERR_ARGUMENT : r;
}
static void commit_stage(SageScenes *m, SageScenes *stage) {
    Slot *old = m->slots;
    m->slots = stage->slots;
    stage->slots = old;
    m->preparing = 0;
    sage_scenes_destroy(stage);
}
SageResult sage_scenes_restore(SageScenes *m, const uint8_t *b, size_t n) {
    SageScenes *stage = NULL;
    SageResult r;
    if (!m)
        return SAGE_ERR_ARGUMENT;
    if (m->preparing || held(m, UINT32_MAX))
        return SAGE_ERR_BUSY;
    r = restore_stage(m, b, n, &stage);
    if (r == SAGE_OK)
        commit_stage(m, stage);
    return r;
}
static SageResult save_capture(void *user, const SageAllocator *a, uint8_t **b, size_t *n) {
    return sage_scenes_capture((SageScenes *)user, a, b, n);
}
static SageResult save_prepare(void *user, const uint8_t *b, size_t n, const SageAllocator *a,
                               void **out) {
    SageScenes *m = (SageScenes *)user;
    SageScenes *stage = NULL;
    SageResult r;
    (void)a;
    if (m->preparing || held(m, UINT32_MAX))
        return SAGE_ERR_BUSY;
    r = restore_stage(m, b, n, &stage);
    if (r == SAGE_OK) {
        m->preparing = 1;
        *out = stage;
    }
    return r;
}
static void save_commit(void *user, void *stage) {
    commit_stage((SageScenes *)user, (SageScenes *)stage);
}
static void save_discard(void *user, void *stage) {
    ((SageScenes *)user)->preparing = 0;
    sage_scenes_destroy((SageScenes *)stage);
}
SageSaveParticipant sage_scenes_save_participant(SageScenes *m, SageGuid id) {
    SageSaveParticipant p;
    memset(&p, 0, sizeof(p));
    p.id = id;
    p.version = 1;
    p.max_bytes = 64u * 1024u * 1024u;
    p.user = m;
    p.capture = save_capture;
    p.prepare = save_prepare;
    p.commit = save_commit;
    p.discard = save_discard;
    return p;
}

SageResult sage_scenes_resolve_from(SageScenes *m, SageGuid context, SageSceneRef ref,
                                    SageSceneLease *lease, SageEntity *e) {
    if (sage_guid_is_null(ref.world))
        ref.world = context;
    return sage_scenes_resolve(m, ref, lease, e);
}
SageResult sage_scenes_check_references(SageScenes *m, SageGuid id, SageSceneReferences *out) {
    Slot *s = slot(m, id);
    Doc d = {0};
    uint32_t i, j;
    SageResult r;
    if (!s || !s->world)
        return SAGE_ERR_NOT_FOUND;
    if (!out)
        return SAGE_ERR_ARGUMENT;
    if (m->preparing || held(m, (uint32_t)(s - m->slots)))
        return SAGE_ERR_BUSY;
    memset(out, 0, sizeof(*out));
    r = capture_world(m, s->world, s->base.asset, &d);
    if (r != SAGE_OK)
        return r;
    for (i = 0; i < d.n; i++)
        if (d.r[i].type == SAGE_SCENE_REFERENCE) {
            SageGuid world = rguid(d.r[i].value), entity = rguid(d.r[i].value + 16);
            Slot *target;
            int soft = 0;
            Component *c = component(m, d.r[i].component);
            if (sage_guid_is_null(entity))
                continue;
            if (sage_guid_is_null(world))
                world = id;
            target = slot(m, world);
            if (c)
                for (j = 0; j < c->d.field_count; j++)
                    if (sage_guid_equal(c->fields[j].id, d.r[i].field))
                        soft = !!(c->fields[j].flags & SAGE_SCENE_FIELD_SOFT);
            if (target && target->world &&
                sage_ecs_entity_find_by_guid(target->world, entity) != SAGE_NULL_ENTITY)
                out->resolved++;
            else if (soft)
                out->soft_missing++;
            else
                out->required_missing++;
        }
    drop(m, &d);
    return out->required_missing ? SAGE_ERR_NOT_FOUND : SAGE_OK;
}
