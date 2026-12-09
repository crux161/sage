/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S4 exit test: editor-reflective SAGEBIN1 schemas. Built-in engine
 * descriptors expose unhashed names + META UI hints, sage_schema_validate()
 * rejects out-of-range / enum / flag violations, edited blobs round-trip
 * through write -> serialize -> load byte-identically, and META strips
 * cleanly to zero runtime overhead. Headless, zero GPU / SDL dependencies.
 */
#include "sage/sage_asset.h"
#include "sage/sage_guid.h"
#include "sage/sage_platform.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* =========================================================================
 * Field type sizes
 * =========================================================================*/
static void test_field_sizes(void) {
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_U32) == 4u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_I32) == 4u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_F32) == 4u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_STR) == 4u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_U64) == 8u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_BOOL) == 4u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_I64) == 8u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_F64) == 8u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_VEC2) == 8u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_VEC3) == 12u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_VEC4) == 16u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_QUAT) == 16u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_COLOR_RGB) == 12u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_COLOR_RGBA) == 16u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_ENUM_U32) == 4u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_FLAGS_U32) == 4u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_GUID) == 16u);
    CHECK(sage_schema_field_size(SAGE_SCHEMA_FIELD_ASSET_REF) == 16u);
    CHECK(sage_schema_field_size((SageSchemaFieldType)999) == 0u);
}

/* =========================================================================
 * Built-in engine reflection descriptors
 * =========================================================================*/
static const char* meta_str(const SageSchemaView* sv, uint32_t off) {
    if (off == SAGE_SCHEMA_NO_STRING || !sv->string_table ||
        (size_t)off >= sv->string_table_size)
        return NULL;
    return sv->string_table + off;
}

static void test_builtins(void) {
    uint32_t count = sage_schema_builtin_count();
    uint32_t i;
    const char* names[16];

    CHECK(count == 10u);
    for (i = 0u; i < count; ++i) {
        const char* name = NULL;
        uint8_t* blob = NULL;
        uint8_t* stripped = NULL;
        uint8_t* stripped2 = NULL;
        size_t sz = 0u, ssz = 0u, ssz2 = 0u;
        SageSchemaView sv;
        uint32_t sidx = 0u;

        CHECK(sage_schema_builtin_name(i, &name) == SAGE_OK);
        names[i] = name;
        CHECK(sage_schema_builtin_serialize(name, NULL, &blob, &sz) == SAGE_OK);
        CHECK(sage_schema_parse(blob, sz, &sv) == SAGE_OK);
        CHECK(sv.struct_count == 1u);
        CHECK(sv.struct_meta != NULL && sv.field_meta != NULL);
        CHECK(sage_schema_validate(&sv) == SAGE_OK);
        CHECK(sv.structs[0].instance_count == 0u);

        /* Unhashed names + UI hints exposed. */
        CHECK(strcmp(meta_str(&sv, sv.struct_meta[0].name_off), name) == 0);
        CHECK(meta_str(&sv, sv.struct_meta[0].display_name_off) != NULL);
        CHECK(sage_schema_find_struct(&sv, name, &sidx) == SAGE_OK);
        {
            uint32_t f;
            for (f = 0u; f < sv.field_count; ++f) {
                CHECK(meta_str(&sv, sv.field_meta[f].name_off) != NULL);
            }
        }

        /* Strip cleanly: no META, still parses & validates, smaller, idempotent. */
        CHECK(sage_schema_strip_meta(blob, sz, NULL, &stripped, &ssz) == SAGE_OK);
        CHECK(ssz < sz);
        {
            SageSchemaView sv2;
            CHECK(sage_schema_parse(stripped, ssz, &sv2) == SAGE_OK);
            CHECK(sv2.struct_meta == NULL && sv2.field_meta == NULL);
            CHECK(sage_schema_validate(&sv2) == SAGE_OK);
        }
        CHECK(sage_schema_strip_meta(stripped, ssz, NULL, &stripped2, &ssz2) == SAGE_OK);
        CHECK(ssz2 == ssz && memcmp(stripped, stripped2, ssz) == 0);

        sage_free(NULL, blob);
        sage_free(NULL, stripped);
        sage_free(NULL, stripped2);
    }

    /* Spot checks: Transform fields, PhysicsBody enum choices, Material breadth. */
    {
        uint8_t* blob = NULL;
        size_t sz = 0u;
        SageSchemaView sv;
        uint32_t sidx = 0u;
        const uint8_t* p = NULL;
        uint32_t ps = 0u;

        CHECK(sage_schema_builtin_serialize("SageTransform", NULL, &blob, &sz) == SAGE_OK);
        CHECK(sage_schema_parse(blob, sz, &sv) == SAGE_OK);
        CHECK(sage_schema_find_struct(&sv, "SageTransform", &sidx) == SAGE_OK);
        CHECK(sv.structs[sidx].stride == sizeof(SageTransform));
        CHECK(sage_schema_field_ptr(&sv, sidx, 0u, "position_m", &p, &ps) == SAGE_ERR_NOT_FOUND);
        {
            uint32_t f;
            int found_pos = 0, found_rot = 0;
            for (f = 0u; f < sv.field_count; ++f) {
                const char* fn = meta_str(&sv, sv.field_meta[f].name_off);
                if (fn && strcmp(fn, "position_m") == 0) {
                    found_pos = 1;
                    CHECK(sv.fields[f].field_type == SAGE_SCHEMA_FIELD_VEC3);
                    CHECK(strcmp(meta_str(&sv, sv.field_meta[f].units_off), "m") == 0);
                }
                if (fn && strcmp(fn, "rotation_xyzw") == 0) {
                    found_rot = 1;
                    CHECK(sv.fields[f].field_type == SAGE_SCHEMA_FIELD_QUAT);
                }
            }
            CHECK(found_pos && found_rot);
        }
        sage_free(NULL, blob);

        CHECK(sage_schema_builtin_serialize("SagePhysicsBody", NULL, &blob, &sz) == SAGE_OK);
        CHECK(sage_schema_parse(blob, sz, &sv) == SAGE_OK);
        {
            uint32_t f;
            for (f = 0u; f < sv.field_count; ++f) {
                const char* fn = meta_str(&sv, sv.field_meta[f].name_off);
                if (fn && strcmp(fn, "shape") == 0) {
                    CHECK(sv.fields[f].field_type == SAGE_SCHEMA_FIELD_ENUM_U32);
                    CHECK(sv.field_meta[f].enum_choice_count == 7u);
                }
                if (fn && strcmp(fn, "backend_handle") == 0) {
                    CHECK(sv.field_meta[f].flags & SAGE_SCHEMA_HINT_READONLY);
                    CHECK(sv.field_meta[f].flags & SAGE_SCHEMA_HINT_HIDDEN);
                }
                if (fn && strcmp(fn, "restitution") == 0) {
                    CHECK(sv.field_meta[f].min_value == 0.0);
                    CHECK(sv.field_meta[f].max_value == 1.0);
                }
            }
        }
        sage_free(NULL, blob);

        CHECK(sage_schema_builtin_serialize("SageMaterialDesc", NULL, &blob, &sz) == SAGE_OK);
        CHECK(sage_schema_parse(blob, sz, &sv) == SAGE_OK);
        CHECK(sv.field_count > 50u);
        CHECK(sv.structs[0].stride == sizeof(SageMaterialDesc));
        sage_free(NULL, blob);

        CHECK(sage_schema_builtin_serialize("NoSuchType", NULL, &blob, &sz) == SAGE_ERR_ARGUMENT);
    }
}

/* =========================================================================
 * Hand-built annotated schema for validation & editor round-trips
 * =========================================================================*/
typedef struct BuiltSchema {
    uint8_t bytes[16384];
    size_t size;
    size_t data_abs;  /* absolute offset of DATA body */
    size_t schm_abs;  /* absolute offset of SCHM body */
} BuiltSchema;

typedef struct StrBuild {
    char buf[4096];
    size_t size;
} StrBuild;

static uint32_t sb_add(StrBuild* sb, const char* s) {
    size_t len = strlen(s) + 1u;
    uint32_t off = (uint32_t)sb->size;
    memcpy(sb->buf + sb->size, s, len);
    sb->size += len;
    return off;
}

static size_t append_chunk(uint8_t* buf, size_t off, const char* tag,
                           const void* body, uint32_t size) {
    SageSchemaIffChunk ch;
    memcpy(ch.tag, tag, 4u);
    ch.byte_size = size;
    memcpy(buf + off, &ch, sizeof(ch));
    off += sizeof(ch);
    if (size > 0u) memcpy(buf + off, body, size);
    return off + size;
}

/*
 * Tuning: speed F32 [0,100], mode ENUM {Idle,Run,Boost}, label STR,
 * count U32 [0,10], flags FLAGS {1,2,4}, pos VEC3 [-10,10], big F64, id GUID.
 */
static void build_tuning_schema(BuiltSchema* out, int with_meta) {
    StrBuild sb;
    SageSchemaStructDesc sd;
    SageSchemaFieldDesc fields[8];
    SageSchemaStructMeta sm;
    SageSchemaFieldMeta fm[8];
    SageSchemaEnumChoice choices[6];
    uint8_t data[56];
    uint8_t schm[8 + 40 + 8 * 16];
    uint8_t meta[16 + 32 + 8 * 72 + 6 * 16];
    uint32_t name_offs[8];
    uint32_t label_off, str_off;
    float speed = 50.0f, pos[3] = { 1.0f, 2.0f, 3.0f };
    uint32_t mode = 1u, count = 3u, flags = 1u;
    double big = 1.5;
    SageGuid id = { 7u, 9u };
    uint32_t mode_choice_off, count_min_off;
    size_t off;
    int i;
    static const char* field_names[8] = {
        "speed", "mode", "label", "count", "flags", "pos", "big", "id"
    };
    static const uint16_t field_types[8] = {
        SAGE_SCHEMA_FIELD_F32, SAGE_SCHEMA_FIELD_ENUM_U32, SAGE_SCHEMA_FIELD_STR,
        SAGE_SCHEMA_FIELD_U32, SAGE_SCHEMA_FIELD_FLAGS_U32, SAGE_SCHEMA_FIELD_VEC3,
        SAGE_SCHEMA_FIELD_F64, SAGE_SCHEMA_FIELD_GUID
    };
    static const uint32_t field_offsets[8] = { 0u, 4u, 8u, 12u, 16u, 20u, 32u, 40u };

    memset(out, 0, sizeof(*out));
    memset(&sb, 0, sizeof(sb));
    sb_add(&sb, ""); /* offset 0: empty string */
    for (i = 0; i < 8; ++i) name_offs[i] = sb_add(&sb, field_names[i]);
    label_off = sb_add(&sb, "initial");
    sb_add(&sb, "Idle"); sb_add(&sb, "Run"); sb_add(&sb, "Boost");
    sb_add(&sb, "Bit A"); sb_add(&sb, "Bit B"); sb_add(&sb, "Bit C");
    mode_choice_off = sb_add(&sb, "Mode");
    count_min_off = sb_add(&sb, "m/s");
    sb_add(&sb, "Tuning");
    sb_add(&sb, "Speed");
    sb_add(&sb, "Test category");
    sb_add(&sb, "How fast");

    memset(data, 0, sizeof(data));
    memcpy(data + 0, &speed, 4u);
    memcpy(data + 4, &mode, 4u);
    str_off = label_off;
    memcpy(data + 8, &str_off, 4u);
    memcpy(data + 12, &count, 4u);
    memcpy(data + 16, &flags, 4u);
    memcpy(data + 20, pos, 12u);
    memcpy(data + 32, &big, 8u);
    memcpy(data + 40, &id.lo, 8u);
    memcpy(data + 48, &id.hi, 8u);

    memset(fields, 0, sizeof(fields));
    for (i = 0; i < 8; ++i) {
        fields[i].name_hash = sage_xxh64_str(field_names[i]);
        fields[i].offset = field_offsets[i];
        fields[i].field_type = field_types[i];
    }
    memset(&sd, 0, sizeof(sd));
    sd.name_hash = sage_xxh64_str("Tuning");
    sd.layout_sig = sage_xxh64(fields, sizeof(fields), 0u);
    sd.stride = 56u;
    sd.instance_count = 1u;
    sd.data_offset = 0u;
    sd.first_field = 0u;
    sd.field_count = 8u;

    off = 0u;
    memcpy(schm + off, &(uint32_t){ 1u }, 4u); off += 4u;
    memcpy(schm + off, &(uint32_t){ 8u }, 4u); off += 4u;
    memcpy(schm + off, &sd, sizeof(sd)); off += sizeof(sd);
    memcpy(schm + off, fields, sizeof(fields));

    memset(&sm, 0, sizeof(sm));
    memset(fm, 0, sizeof(fm));
    memset(choices, 0, sizeof(choices));
    if (with_meta) {
        sm.name_off = sb_add(&sb, "Tuning");
        sm.display_name_off = sm.name_off;
        for (i = 0; i < 8; ++i) {
            fm[i].name_off = name_offs[i];
            fm[i].display_name_off = name_offs[i];
            fm[i].min_value = -INFINITY;
            fm[i].max_value = INFINITY;
        }
        fm[0].min_value = 0.0; fm[0].max_value = 100.0; fm[0].step = 0.5;
        fm[0].default_value = 50.0;
        fm[0].units_off = count_min_off;
        fm[0].flags = SAGE_SCHEMA_HINT_SLIDER;
        fm[0].display_name_off = sb_add(&sb, "Speed");
        fm[0].tooltip_off = sb_add(&sb, "How fast");
        fm[0].category_off = sb_add(&sb, "Test category");
        fm[1].first_enum_choice = 0u; fm[1].enum_choice_count = 3u;
        fm[1].default_value = 1.0;
        fm[1].category_off = mode_choice_off;
        fm[3].min_value = 0.0; fm[3].max_value = 10.0; fm[3].default_value = 3.0;
        fm[4].first_enum_choice = 3u; fm[4].enum_choice_count = 3u;
        fm[5].min_value = -10.0; fm[5].max_value = 10.0;
        choices[0].value = 0u; choices[0].label_off = name_offs[1] /* placeholder */;
        /* Proper label offsets: recompute from the pool built above. */
        {
            uint32_t idle_off = 0u, run_off = 0u, boost_off = 0u;
            uint32_t ba_off = 0u, bb_off = 0u, bc_off = 0u;
            size_t p;
            for (p = 0u; p + 4u <= sb.size; ++p) {
                if (strcmp(sb.buf + p, "Idle") == 0) idle_off = (uint32_t)p;
                if (strcmp(sb.buf + p, "Run") == 0) run_off = (uint32_t)p;
                if (strcmp(sb.buf + p, "Boost") == 0) boost_off = (uint32_t)p;
                if (strcmp(sb.buf + p, "Bit A") == 0) ba_off = (uint32_t)p;
                if (strcmp(sb.buf + p, "Bit B") == 0) bb_off = (uint32_t)p;
                if (strcmp(sb.buf + p, "Bit C") == 0) bc_off = (uint32_t)p;
            }
            choices[0].label_off = idle_off;
            choices[1].label_off = run_off; choices[1].value = 1u;
            choices[2].label_off = boost_off; choices[2].value = 2u;
            choices[3].label_off = ba_off; choices[3].value = 1u;
            choices[4].label_off = bb_off; choices[4].value = 2u;
            choices[5].label_off = bc_off; choices[5].value = 4u;
        }
        off = 0u;
        memcpy(meta + off, &(uint32_t){ SAGE_SCHEMA_META_VERSION }, 4u); off += 4u;
        memcpy(meta + off, &(uint32_t){ 1u }, 4u); off += 4u;
        memcpy(meta + off, &(uint32_t){ 8u }, 4u); off += 4u;
        memcpy(meta + off, &(uint32_t){ 6u }, 4u); off += 4u;
        memcpy(meta + off, &sm, sizeof(sm)); off += sizeof(sm);
        memcpy(meta + off, fm, sizeof(fm)); off += sizeof(fm);
        memcpy(meta + off, choices, sizeof(choices));
    }

    off = 0u;
    memcpy(out->bytes + off, SAGE_BIN1_MAGIC, 8u); off += 8u;
    out->schm_abs = off + 8u;
    off = append_chunk(out->bytes, off, "SCHM", schm, (uint32_t)sizeof(schm));
    out->data_abs = off + 8u;
    off = append_chunk(out->bytes, off, "DATA", data, (uint32_t)sizeof(data));
    off = append_chunk(out->bytes, off, "STRS", sb.buf, (uint32_t)sb.size);
    if (with_meta)
        off = append_chunk(out->bytes, off, "META", meta, (uint32_t)sizeof(meta));
    {
        uint64_t hash = sage_xxh64(out->bytes, off, 0u);
        off = append_chunk(out->bytes, off, "CHKS", &hash, 8u);
    }
    out->size = off;
}

/* Recomputes the trailing CHKS after a deliberate payload tamper so parse
 * succeeds and sage_schema_validate() is the rejecting layer. */
static void reseal_chks(BuiltSchema* bs) {
    uint64_t hash = sage_xxh64(bs->bytes, bs->size - 16u, 0u);
    memcpy(bs->bytes + bs->size - 8u, &hash, 8u);
}

static void test_validate(void) {
    BuiltSchema bs;
    SageSchemaView sv;
    uint8_t pristine[16384];
    size_t pristine_sz;
    float bad_speed = 200.0f;
    uint32_t bad_mode = 9u, bad_flags = 8u;
    float bad_pos[3] = { 1.0f, 2.0f, 50.0f };

    build_tuning_schema(&bs, 1);
    memcpy(pristine, bs.bytes, bs.size);
    pristine_sz = bs.size;

    CHECK(sage_schema_parse(bs.bytes, bs.size, &sv) == SAGE_OK);
    CHECK(sv.struct_meta != NULL);
    CHECK(sage_schema_validate(&sv) == SAGE_OK);

    /* Out-of-range float. */
    memcpy(bs.bytes + bs.data_abs + 0, &bad_speed, 4u);
    reseal_chks(&bs);
    CHECK(sage_schema_parse(bs.bytes, bs.size, &sv) == SAGE_OK);
    CHECK(sage_schema_validate(&sv) == SAGE_ERR_ARGUMENT);
    memcpy(bs.bytes, pristine, pristine_sz);

    /* Invalid enum value. */
    memcpy(bs.bytes + bs.data_abs + 4, &bad_mode, 4u);
    reseal_chks(&bs);
    CHECK(sage_schema_parse(bs.bytes, bs.size, &sv) == SAGE_OK);
    CHECK(sage_schema_validate(&sv) == SAGE_ERR_ARGUMENT);
    memcpy(bs.bytes, pristine, pristine_sz);

    /* Flag bit outside the choice mask union. */
    memcpy(bs.bytes + bs.data_abs + 16, &bad_flags, 4u);
    reseal_chks(&bs);
    CHECK(sage_schema_parse(bs.bytes, bs.size, &sv) == SAGE_OK);
    CHECK(sage_schema_validate(&sv) == SAGE_ERR_ARGUMENT);
    memcpy(bs.bytes, pristine, pristine_sz);

    /* Vector component out of bounds. */
    memcpy(bs.bytes + bs.data_abs + 20, bad_pos, 12u);
    reseal_chks(&bs);
    CHECK(sage_schema_parse(bs.bytes, bs.size, &sv) == SAGE_OK);
    CHECK(sage_schema_validate(&sv) == SAGE_ERR_ARGUMENT);
    memcpy(bs.bytes, pristine, pristine_sz);

    /* Layout signature tamper. */
    bs.bytes[bs.schm_abs + 8u + 8u] ^= 0xFFu;
    reseal_chks(&bs);
    CHECK(sage_schema_parse(bs.bytes, bs.size, &sv) == SAGE_OK);
    CHECK(sage_schema_validate(&sv) == SAGE_ERR_ARGUMENT);
    memcpy(bs.bytes, pristine, pristine_sz);

    /* CHKS tamper rejected at parse. */
    bs.bytes[bs.size - 1u] ^= 0xFFu;
    CHECK(sage_schema_parse(bs.bytes, bs.size, &sv) != SAGE_OK);
    memcpy(bs.bytes, pristine, pristine_sz);

    /* Without META: bounds inactive, everything parses & validates. */
    {
        BuiltSchema nm;
        build_tuning_schema(&nm, 0);
        memcpy(nm.bytes + nm.data_abs + 0, &bad_speed, 4u);
        reseal_chks(&nm);
        CHECK(sage_schema_parse(nm.bytes, nm.size, &sv) == SAGE_OK);
        CHECK(sv.struct_meta == NULL);
        CHECK(sage_schema_validate(&sv) == SAGE_OK);
    }

    /* Direct value validation. */
    {
        SageSchemaFieldMeta m;
        SageSchemaEnumChoice ch[3];
        float v = 5.0f;
        uint32_t e = 1u, f = 3u, b = 2u;
        memset(&m, 0, sizeof(m));
        m.min_value = 0.0; m.max_value = 10.0;
        CHECK(sage_schema_validate_value(&m, NULL, 0u, SAGE_SCHEMA_FIELD_F32, &v) == SAGE_OK);
        v = 11.0f;
        CHECK(sage_schema_validate_value(&m, NULL, 0u, SAGE_SCHEMA_FIELD_F32, &v) == SAGE_ERR_ARGUMENT);
        memset(ch, 0, sizeof(ch));
        ch[0].value = 0u; ch[1].value = 1u; ch[2].value = 2u;
        m.first_enum_choice = 0u; m.enum_choice_count = 3u;
        CHECK(sage_schema_validate_value(&m, ch, 3u, SAGE_SCHEMA_FIELD_ENUM_U32, &e) == SAGE_OK);
        e = 3u;
        CHECK(sage_schema_validate_value(&m, ch, 3u, SAGE_SCHEMA_FIELD_ENUM_U32, &e) == SAGE_ERR_ARGUMENT);
        ch[0].value = 1u; ch[1].value = 2u; ch[2].value = 4u;
        CHECK(sage_schema_validate_value(&m, ch, 3u, SAGE_SCHEMA_FIELD_FLAGS_U32, &f) == SAGE_OK);
        f = 8u;
        CHECK(sage_schema_validate_value(&m, ch, 3u, SAGE_SCHEMA_FIELD_FLAGS_U32, &f) == SAGE_ERR_ARGUMENT);
        b = 1u;
        CHECK(sage_schema_validate_value(NULL, NULL, 0u, SAGE_SCHEMA_FIELD_BOOL, &b) == SAGE_OK);
        b = 2u;
        CHECK(sage_schema_validate_value(NULL, NULL, 0u, SAGE_SCHEMA_FIELD_BOOL, &b) == SAGE_ERR_ARGUMENT);
    }
}

static void test_editor_roundtrip(void) {
    BuiltSchema bs;
    SageSchemaEditor* ed = NULL;
    const uint8_t* out1 = NULL;
    const uint8_t* out2 = NULL;
    size_t sz1 = 0u, sz2 = 0u;
    uint8_t snap1[16384];
    size_t snap1_sz = 0u;
    SageSchemaView sv;
    float speed = 0.0f, pos[3] = { 0.0f, 0.0f, 0.0f };
    const char* label = NULL;
    double big = 0.0;
    SageGuid guid;
    const uint8_t* p = NULL;
    uint32_t ps = 0u, mode = 0u, flags = 0u;
    float new_pos[3] = { -4.0f, 5.0f, 6.0f };
    float bad_pos[3] = { 1.0f, 2.0f, 50.0f };
    SageGuid new_guid = { 0xABCDu, 0x1234u };

    build_tuning_schema(&bs, 1);

    /* Unedited finish reproduces the input bytes exactly. */
    CHECK(sage_schema_editor_open(bs.bytes, bs.size, NULL, &ed) == SAGE_OK);
    CHECK(sage_schema_editor_view(ed) != NULL);
    CHECK(sage_schema_editor_finish(ed, &out1, &sz1) == SAGE_OK);
    CHECK(sz1 == bs.size && memcmp(out1, bs.bytes, sz1) == 0);

    /* Constrained writes: accepted in range, rejected out of range. */
    CHECK(sage_schema_editor_write_f32(ed, 0u, 0u, "speed", 75.5f) == SAGE_OK);
    CHECK(sage_schema_editor_write_f32(ed, 0u, 0u, "speed", 150.0f) == SAGE_ERR_ARGUMENT);
    CHECK(sage_schema_editor_write_f32(ed, 0u, 0u, "speed", -1.0f) == SAGE_ERR_ARGUMENT);
    CHECK(sage_schema_editor_write_enum_u32(ed, 0u, 0u, "mode", 2u) == SAGE_OK);
    CHECK(sage_schema_editor_write_enum_u32(ed, 0u, 0u, "mode", 9u) == SAGE_ERR_ARGUMENT);
    CHECK(sage_schema_editor_write_u32(ed, 0u, 0u, "count", 10u) == SAGE_OK);
    CHECK(sage_schema_editor_write_u32(ed, 0u, 0u, "count", 11u) == SAGE_ERR_ARGUMENT);
    CHECK(sage_schema_editor_write_flags_u32(ed, 0u, 0u, "flags", 5u) == SAGE_OK);
    CHECK(sage_schema_editor_write_flags_u32(ed, 0u, 0u, "flags", 8u) == SAGE_ERR_ARGUMENT);
    CHECK(sage_schema_editor_write_f32n(ed, 0u, 0u, "pos", new_pos, 3u) == SAGE_OK);
    CHECK(sage_schema_editor_write_f32n(ed, 0u, 0u, "pos", bad_pos, 3u) == SAGE_ERR_ARGUMENT);
    CHECK(sage_schema_editor_write_f64(ed, 0u, 0u, "big", 3.25) == SAGE_OK);
    CHECK(sage_schema_editor_write_guid(ed, 0u, 0u, "id", new_guid) == SAGE_OK);
    CHECK(sage_schema_editor_write_str(ed, 0u, 0u, "label", "edited label") == SAGE_OK);
    /* Type mismatches rejected. */
    CHECK(sage_schema_editor_write_u32(ed, 0u, 0u, "speed", 1u) == SAGE_ERR_ARGUMENT);
    CHECK(sage_schema_editor_write_f32(ed, 0u, 0u, "nope", 1.0f) == SAGE_ERR_NOT_FOUND);
    CHECK(sage_schema_editor_write_f32(ed, 0u, 5u, "speed", 1.0f) == SAGE_ERR_NOT_FOUND);

    CHECK(sage_schema_editor_finish(ed, &out1, &sz1) == SAGE_OK);
    CHECK(sz1 <= sizeof(snap1));
    memcpy(snap1, out1, sz1);
    snap1_sz = sz1;
    CHECK(sage_schema_parse(out1, sz1, &sv) == SAGE_OK);
    CHECK(sage_schema_validate(&sv) == SAGE_OK);
    CHECK(sage_schema_read_f32(&sv, 0u, 0u, "speed", &speed) == SAGE_OK);
    CHECK(speed == 75.5f);
    CHECK(sage_schema_field_ptr(&sv, 0u, 0u, "mode", &p, &ps) == SAGE_OK && ps == 4u);
    memcpy(&mode, p, 4u);
    CHECK(mode == 2u);
    CHECK(sage_schema_field_ptr(&sv, 0u, 0u, "flags", &p, &ps) == SAGE_OK);
    memcpy(&flags, p, 4u);
    CHECK(flags == 5u);
    CHECK(sage_schema_read_str(&sv, 0u, 0u, "label", &label) == SAGE_OK);
    CHECK(strcmp(label, "edited label") == 0);
    CHECK(sage_schema_read_f32n(&sv, 0u, 0u, "pos", pos, 3u) == SAGE_OK);
    CHECK(pos[0] == -4.0f && pos[1] == 5.0f && pos[2] == 6.0f);
    CHECK(sage_schema_read_f64(&sv, 0u, 0u, "big", &big) == SAGE_OK);
    CHECK(big == 3.25);
    CHECK(sage_schema_read_guid(&sv, 0u, 0u, "id", &guid) == SAGE_OK);
    CHECK(sage_guid_equal(guid, new_guid));

    /* Second finish without further edits is byte-identical. */
    CHECK(sage_schema_editor_finish(ed, &out2, &sz2) == SAGE_OK);
    CHECK(sz2 == snap1_sz && memcmp(out2, snap1, snap1_sz) == 0);
    sage_schema_editor_close(ed);

    /* Reopen the edited blob and finish untouched: stable fixed point. */
    CHECK(sage_schema_editor_open(snap1, snap1_sz, NULL, &ed) == SAGE_OK);
    CHECK(sage_schema_editor_finish(ed, &out2, &sz2) == SAGE_OK);
    CHECK(sz2 == snap1_sz && memcmp(out2, snap1, snap1_sz) == 0);
    sage_schema_editor_close(ed);

    /* Unknown chunks survive editing. */
    {
        BuiltSchema junk;
        size_t chks_at;
        uint64_t hash;
        build_tuning_schema(&junk, 1);
        /* Splice a JUNK chunk in before CHKS and recompute the hash. */
        chks_at = junk.size - 16u;
        memmove(junk.bytes + chks_at + 12u, junk.bytes + chks_at, 16u);
        {
            SageSchemaIffChunk jch;
            memcpy(jch.tag, "JUNK", 4u);
            jch.byte_size = 4u;
            memcpy(junk.bytes + chks_at, &jch, sizeof(jch));
            memcpy(junk.bytes + chks_at + 8u, "abcd", 4u);
        }
        junk.size += 12u;
        hash = sage_xxh64(junk.bytes, junk.size - 16u, 0u);
        memcpy(junk.bytes + junk.size - 8u, &hash, 8u);

        CHECK(sage_schema_editor_open(junk.bytes, junk.size, NULL, &ed) == SAGE_OK);
        CHECK(sage_schema_editor_write_f32(ed, 0u, 0u, "speed", 10.0f) == SAGE_OK);
        CHECK(sage_schema_editor_finish(ed, &out1, &sz1) == SAGE_OK);
        CHECK(sz1 == junk.size);
        CHECK(memcmp(out1 + chks_at, "JUNK", 4u) == 0);
        CHECK(memcmp(out1 + chks_at + 8u, "abcd", 4u) == 0);
        CHECK(sage_schema_parse(out1, sz1, &sv) == SAGE_OK);
        sage_schema_editor_close(ed);
    }
}

/* Minimal schema: one U32 field + one STR field, no STRS / no META. */
static void build_minimal_schema(BuiltSchema* out) {
    SageSchemaStructDesc sd;
    SageSchemaFieldDesc fields[2];
    uint8_t data[8];
    uint8_t schm[8 + 40 + 2 * 16];
    uint32_t zero = 0u, value = 42u;
    size_t off;

    memset(out, 0, sizeof(*out));
    memset(fields, 0, sizeof(fields));
    fields[0].name_hash = sage_xxh64_str("value");
    fields[0].offset = 0u;
    fields[0].field_type = SAGE_SCHEMA_FIELD_U32;
    fields[1].name_hash = sage_xxh64_str("text");
    fields[1].offset = 4u;
    fields[1].field_type = SAGE_SCHEMA_FIELD_STR;
    memset(&sd, 0, sizeof(sd));
    sd.name_hash = sage_xxh64_str("Minimal");
    sd.layout_sig = sage_xxh64(fields, sizeof(fields), 0u);
    sd.stride = 8u;
    sd.instance_count = 1u;
    sd.field_count = 2u;
    memcpy(data, &value, 4u);
    memcpy(data + 4, &zero, 4u);
    off = 0u;
    memcpy(schm + off, &(uint32_t){ 1u }, 4u); off += 4u;
    memcpy(schm + off, &(uint32_t){ 2u }, 4u); off += 4u;
    memcpy(schm + off, &sd, sizeof(sd)); off += sizeof(sd);
    memcpy(schm + off, fields, sizeof(fields));

    off = 0u;
    memcpy(out->bytes + off, SAGE_BIN1_MAGIC, 8u); off += 8u;
    out->schm_abs = off + 8u;
    off = append_chunk(out->bytes, off, "SCHM", schm, (uint32_t)sizeof(schm));
    out->data_abs = off + 8u;
    off = append_chunk(out->bytes, off, "DATA", data, (uint32_t)sizeof(data));
    {
        uint64_t hash = sage_xxh64(out->bytes, off, 0u);
        off = append_chunk(out->bytes, off, "CHKS", &hash, 8u);
    }
    out->size = off;
}

static void test_editor_strs_creation_and_no_meta(void) {
    BuiltSchema bs;
    SageSchemaEditor* ed = NULL;
    const uint8_t* out = NULL;
    size_t sz = 0u;
    SageSchemaView sv;
    const char* text = NULL;
    uint32_t value = 0u;

    build_minimal_schema(&bs);
    CHECK(sage_schema_parse(bs.bytes, bs.size, &sv) == SAGE_OK);
    CHECK(sv.string_table == NULL && sv.struct_meta == NULL);

    /* No META: unconstrained writes accepted. */
    CHECK(sage_schema_editor_open(bs.bytes, bs.size, NULL, &ed) == SAGE_OK);
    CHECK(sage_schema_editor_write_u32(ed, 0u, 0u, "value", 4000000000u) == SAGE_OK);
    /* STRS chunk is created on demand, before CHKS. */
    CHECK(sage_schema_editor_write_str(ed, 0u, 0u, "text", "hello schema") == SAGE_OK);
    CHECK(sage_schema_editor_finish(ed, &out, &sz) == SAGE_OK);
    CHECK(sage_schema_parse(out, sz, &sv) == SAGE_OK);
    CHECK(sv.string_table != NULL);
    CHECK(sage_schema_read_str(&sv, 0u, 0u, "text", &text) == SAGE_OK);
    CHECK(strcmp(text, "hello schema") == 0);
    CHECK(sage_schema_read_u32(&sv, 0u, 0u, "value", &value) == SAGE_OK);
    CHECK(value == 4000000000u);
    CHECK(sage_schema_validate(&sv) == SAGE_OK);
    sage_schema_editor_close(ed);
}

/* =========================================================================
 * Runtime asset path: META survives pack mount + sage_asset_get_schema
 * =========================================================================*/
static size_t build_schema_pack(uint8_t* out, size_t cap,
                                const uint8_t* payload, size_t payload_sz) {
    SagePack2Header hdr;
    uint64_t phash = sage_xxh64_str("config/tuning");
    SagePack2Entry e;
    SagePack2Chunk ch;
    size_t toc_bytes = sizeof(uint64_t) + sizeof(SagePack2Entry) + sizeof(SagePack2Chunk);
    size_t data_off = (sizeof(hdr) + toc_bytes + 15u) & ~(size_t)15u;
    size_t total = data_off + payload_sz;
    if (total > cap) return 0u;
    memset(out, 0, total);
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SAGE_PACK2_MAGIC, 8u);
    hdr.version = SAGE_PACK2_VERSION;
    hdr.toc_offset = (uint32_t)sizeof(hdr);
    hdr.toc_bytes = (uint32_t)toc_bytes;
    hdr.entry_count = 1u;
    hdr.chunk_count = 1u;
    hdr.page_alignment = SAGE_PACK2_PAGE_ALIGN;
    hdr.total_size = (uint64_t)total;
    memset(&e, 0, sizeof(e));
    e.asset_type = SAGE_ASSET_SCHEMA;
    e.first_virt_chunk = 0u;
    e.virt_chunk_count = 1u;
    e.virt_size = (uint32_t)payload_sz;
    e.content_xxh64 = sage_xxh64(payload, payload_sz, 0u);
    memset(&ch, 0, sizeof(ch));
    ch.file_offset = (uint64_t)data_off;
    ch.compressed_size = (uint32_t)payload_sz;
    ch.uncompressed_size = (uint32_t)payload_sz;
    ch.codec = SAGE_PACK_COMP_NONE;
    ch.xxh32 = sage_xxh32(payload, payload_sz, 0u);
    memcpy(out, &hdr, sizeof(hdr));
    memcpy(out + sizeof(hdr), &phash, sizeof(phash));
    memcpy(out + sizeof(hdr) + sizeof(phash), &e, sizeof(e));
    memcpy(out + sizeof(hdr) + sizeof(phash) + sizeof(e), &ch, sizeof(ch));
    memcpy(out + data_off, payload, payload_sz);
    return total;
}

static void test_asset_manager_meta(void) {
    BuiltSchema bs;
    uint8_t pack[16384];
    size_t pack_sz;
    SageVfs* vfs;
    SageAssetManagerConfig mcfg = sage_asset_manager_config_default();
    SageAssetManager* mgr;
    SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
    SageSchemaView sv;
    float speed = 0.0f;

    build_tuning_schema(&bs, 1);
    pack_sz = build_schema_pack(pack, sizeof(pack), bs.bytes, bs.size);
    CHECK(pack_sz > 0u);
    vfs = sage_vfs_memory_create(NULL);
    CHECK(vfs != NULL);
    CHECK(sage_vfs_memory_mount(vfs, "tuning.sagepack", pack, pack_sz) == SAGE_OK);
    mgr = sage_asset_manager_create(&mcfg, NULL);
    CHECK(mgr != NULL);
    CHECK(sage_asset_mount_pack(mgr, vfs, "tuning.sagepack") == SAGE_OK);
    CHECK(sage_asset_load(mgr, "config/tuning", SAGE_ASSET_SCHEMA, &h) == SAGE_OK);
    CHECK(sage_asset_get_schema(mgr, h, &sv) == SAGE_OK);
    CHECK(sv.struct_meta != NULL && sv.field_meta != NULL);
    CHECK(sv.enum_choice_count == 6u);
    CHECK(sage_schema_validate(&sv) == SAGE_OK);
    CHECK(sage_schema_read_f32(&sv, 0u, 0u, "speed", &speed) == SAGE_OK);
    CHECK(speed == 50.0f);
    CHECK(strcmp(meta_str(&sv, sv.field_meta[0].units_off), "m/s") == 0);
    CHECK(sv.field_meta[0].flags & SAGE_SCHEMA_HINT_SLIDER);
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);
}

int main(void) {
    test_field_sizes();
    test_builtins();
    test_validate();
    test_editor_roundtrip();
    test_editor_strs_creation_and_no_meta();
    test_asset_manager_meta();
    if (failures == 0) {
        printf("sage_schema_test: all checks passed\n");
        return 0;
    }
    fprintf(stderr, "sage_schema_test: %d check(s) failed\n", failures);
    return 1;
}
