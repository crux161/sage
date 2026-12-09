/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S4 mutable SAGEBIN1 schema editor: edit -> validate -> deterministic
 * write-back. Pure ISO C99, zero OS dependencies (relibc / KUMO safe).
 *
 * The editor owns copies of every IFF chunk (unknown chunks are preserved),
 * patches DATA in place, appends to STRS on string writes, and re-emits the
 * blob in original chunk order with a recomputed CHKS. An unedited editor
 * reproduces the input bytes exactly. Writes violating META constraints
 * (numeric bounds, enum membership, flag masks, BOOL domain) are rejected.
 */
#include "sage/sage_asset.h"

#include <stdlib.h>
#include <string.h>

typedef struct EditorChunk {
    char tag[4];
    uint8_t* body;
    size_t size;
    size_t capacity;
} EditorChunk;

struct SageSchemaEditor {
    SageAllocator allocator;
    EditorChunk* chunks;
    uint32_t chunk_count;
    uint32_t chunk_capacity;
    int schm_index;
    int data_index;
    int strs_index;
    int chks_index;
    SageSchemaView view;
    uint8_t* out;
    size_t out_size;
};

static void editor_free_chunks(SageSchemaEditor* editor) {
    uint32_t i;
    for (i = 0u; i < editor->chunk_count; ++i)
        sage_free(&editor->allocator, editor->chunks[i].body);
    sage_free(&editor->allocator, editor->chunks);
    editor->chunks = NULL;
    editor->chunk_count = 0u;
    editor->chunk_capacity = 0u;
}

static SageResult editor_push_chunk(SageSchemaEditor* editor,
                                    const char* tag,
                                    const uint8_t* body,
                                    size_t size,
                                    uint32_t* out_index) {
    EditorChunk* chunk;
    if (editor->chunk_count == editor->chunk_capacity) {
        uint32_t capacity = editor->chunk_capacity ? editor->chunk_capacity * 2u : 8u;
        EditorChunk* grown = (EditorChunk*)sage_realloc(&editor->allocator, editor->chunks,
                                                        (size_t)capacity * sizeof(*grown));
        if (!grown) return SAGE_ERR_NOMEM;
        editor->chunks = grown;
        editor->chunk_capacity = capacity;
    }
    chunk = &editor->chunks[editor->chunk_count];
    memset(chunk, 0, sizeof(*chunk));
    memcpy(chunk->tag, tag, 4u);
    if (size > 0u) {
        chunk->body = (uint8_t*)sage_alloc(&editor->allocator, size);
        if (!chunk->body) return SAGE_ERR_NOMEM;
        memcpy(chunk->body, body, size);
    }
    chunk->size = size;
    chunk->capacity = size;
    if (out_index) *out_index = editor->chunk_count;
    editor->chunk_count++;
    return SAGE_OK;
}

/* Rebuilds the borrowed view over the editor's owned chunk bodies. */
static SageResult editor_build_view(SageSchemaEditor* editor) {
    SageSchemaView* v = &editor->view;
    const EditorChunk* schm;
    const EditorChunk* data;
    uint32_t scount, fcount;
    size_t need;
    uint32_t i;

    memset(v, 0, sizeof(*v));
    if (editor->schm_index < 0 || editor->data_index < 0) return SAGE_ERR_ARGUMENT;
    schm = &editor->chunks[editor->schm_index];
    data = &editor->chunks[editor->data_index];
    if (schm->size < 8u) return SAGE_ERR_ARGUMENT;
    memcpy(&scount, schm->body, 4u);
    memcpy(&fcount, schm->body + 4u, 4u);
    need = 8u + (size_t)scount * sizeof(SageSchemaStructDesc) +
           (size_t)fcount * sizeof(SageSchemaFieldDesc);
    if (need > schm->size) return SAGE_ERR_ARGUMENT;
    v->struct_count = scount;
    v->structs = (const SageSchemaStructDesc*)(schm->body + 8u);
    v->field_count = fcount;
    v->fields = (const SageSchemaFieldDesc*)(schm->body + 8u +
                 (size_t)scount * sizeof(SageSchemaStructDesc));
    v->data_bytes = data->body;
    v->data_size = data->size;

    for (i = 0u; i < editor->chunk_count; ++i) {
        const EditorChunk* ch = &editor->chunks[i];
        if (memcmp(ch->tag, "STRS", 4u) == 0) {
            v->string_table = (const char*)ch->body;
            v->string_table_size = ch->size;
        } else if (memcmp(ch->tag, "META", 4u) == 0) {
            uint32_t version, msc, mfc, mec;
            if (ch->size < 16u) return SAGE_ERR_ARGUMENT;
            memcpy(&version, ch->body, 4u);
            memcpy(&msc, ch->body + 4u, 4u);
            memcpy(&mfc, ch->body + 8u, 4u);
            memcpy(&mec, ch->body + 12u, 4u);
            if (version != SAGE_SCHEMA_META_VERSION) return SAGE_ERR_ARGUMENT;
            if (msc != scount || mfc != fcount) return SAGE_ERR_ARGUMENT;
            if (16u + (size_t)msc * sizeof(SageSchemaStructMeta) +
                    (size_t)mfc * sizeof(SageSchemaFieldMeta) +
                    (size_t)mec * sizeof(SageSchemaEnumChoice) > ch->size)
                return SAGE_ERR_ARGUMENT;
            v->struct_meta = (const SageSchemaStructMeta*)(ch->body + 16u);
            v->field_meta = (const SageSchemaFieldMeta*)(ch->body + 16u +
                             (size_t)msc * sizeof(SageSchemaStructMeta));
            v->enum_choices = (const SageSchemaEnumChoice*)(ch->body + 16u +
                               (size_t)msc * sizeof(SageSchemaStructMeta) +
                               (size_t)mfc * sizeof(SageSchemaFieldMeta));
            v->enum_choice_count = mec;
        }
    }
    return SAGE_OK;
}

SageResult sage_schema_editor_open(const uint8_t* bytes, size_t size,
                                   const SageAllocator* allocator,
                                   SageSchemaEditor** out_editor) {
    SageSchemaEditor* editor;
    SageSchemaView probe;
    size_t off = 8u;
    SageResult result;

    if (!bytes || !out_editor) return SAGE_ERR_ARGUMENT;
    *out_editor = NULL;
    /* Validates magic, SCHM/DATA presence, META parallelism and CHKS hash. */
    result = sage_schema_parse(bytes, size, &probe);
    if (result != SAGE_OK) return result;

    editor = (SageSchemaEditor*)sage_calloc(allocator, 1u, sizeof(*editor));
    if (!editor) return SAGE_ERR_NOMEM;
    editor->allocator = (allocator && allocator->alloc && allocator->realloc && allocator->free)
                            ? *allocator : sage_allocator_default();
    editor->schm_index = -1;
    editor->data_index = -1;
    editor->strs_index = -1;
    editor->chks_index = -1;

    while (off + sizeof(SageSchemaIffChunk) <= size) {
        SageSchemaIffChunk ch;
        uint32_t index = 0u;
        memcpy(&ch, bytes + off, sizeof(ch));
        off += sizeof(ch);
        if (off + (size_t)ch.byte_size > size) { result = SAGE_ERR_ARGUMENT; goto fail; }
        result = editor_push_chunk(editor, ch.tag, bytes + off, ch.byte_size, &index);
        if (result != SAGE_OK) goto fail;
        if (memcmp(ch.tag, "SCHM", 4u) == 0) editor->schm_index = (int)index;
        else if (memcmp(ch.tag, "DATA", 4u) == 0) editor->data_index = (int)index;
        else if (memcmp(ch.tag, "STRS", 4u) == 0) editor->strs_index = (int)index;
        else if (memcmp(ch.tag, "CHKS", 4u) == 0) editor->chks_index = (int)index;
        off += ch.byte_size;
    }
    /* Deterministic write-back requires CHKS present and final. */
    if (editor->chks_index < 0 ||
        (uint32_t)editor->chks_index != editor->chunk_count - 1u ||
        editor->chunks[editor->chks_index].size != 8u) {
        result = SAGE_ERR_ARGUMENT;
        goto fail;
    }
    result = editor_build_view(editor);
    if (result != SAGE_OK) goto fail;
    *out_editor = editor;
    return SAGE_OK;

fail:
    editor_free_chunks(editor);
    sage_free(&editor->allocator, editor);
    return result;
}

void sage_schema_editor_close(SageSchemaEditor* editor) {
    SageAllocator allocator;
    if (!editor) return;
    allocator = editor->allocator;
    editor_free_chunks(editor);
    sage_free(&allocator, editor->out);
    sage_free(&allocator, editor);
}

const SageSchemaView* sage_schema_editor_view(const SageSchemaEditor* editor) {
    return editor ? &editor->view : NULL;
}

/* Locates a writable field slot, type-checked and META-validated. */
static SageResult editor_field(SageSchemaEditor* editor,
                               uint32_t struct_index,
                               uint32_t instance_index,
                               const char* field_name,
                               SageSchemaFieldType type,
                               uint8_t** out_ptr,
                               const SageSchemaFieldMeta** out_meta) {
    const SageSchemaView* v = &editor->view;
    const SageSchemaStructDesc* sd;
    uint64_t fhash;
    uint32_t i;
    uint32_t size = sage_schema_field_size(type);

    if (!editor || !field_name || !out_ptr || !out_meta || size == 0u)
        return SAGE_ERR_ARGUMENT;
    if (struct_index >= v->struct_count) return SAGE_ERR_ARGUMENT;
    sd = &v->structs[struct_index];
    if (instance_index >= sd->instance_count) return SAGE_ERR_NOT_FOUND;
    fhash = sage_xxh64_str(field_name);
    for (i = 0u; i < sd->field_count; ++i) {
        uint32_t fi = sd->first_field + i;
        size_t pos;
        if (fi >= v->field_count) return SAGE_ERR_ARGUMENT;
        if (v->fields[fi].name_hash != fhash) continue;
        if (v->fields[fi].field_type != (uint16_t)type) return SAGE_ERR_ARGUMENT;
        pos = (size_t)sd->data_offset + (size_t)instance_index * sd->stride +
              v->fields[fi].offset;
        if (pos + size > v->data_size) return SAGE_ERR_ARGUMENT;
        *out_ptr = editor->chunks[editor->data_index].body + pos;
        *out_meta = v->field_meta ? &v->field_meta[fi] : NULL;
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

static SageResult editor_write_checked(SageSchemaEditor* editor,
                                       uint32_t struct_index,
                                       uint32_t instance_index,
                                       const char* field_name,
                                       SageSchemaFieldType type,
                                       const void* value) {
    uint8_t* slot = NULL;
    const SageSchemaFieldMeta* meta = NULL;
    SageResult r = editor_field(editor, struct_index, instance_index, field_name,
                                type, &slot, &meta);
    if (r != SAGE_OK) return r;
    r = sage_schema_validate_value(meta, editor->view.enum_choices,
                                   editor->view.enum_choice_count, type, value);
    if (r != SAGE_OK) return r;
    memcpy(slot, value, sage_schema_field_size(type));
    return SAGE_OK;
}

SageResult sage_schema_editor_write_u32(SageSchemaEditor* editor, uint32_t struct_index,
                                        uint32_t instance_index, const char* field_name,
                                        uint32_t value) {
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_U32, &value);
}

SageResult sage_schema_editor_write_i32(SageSchemaEditor* editor, uint32_t struct_index,
                                        uint32_t instance_index, const char* field_name,
                                        int32_t value) {
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_I32, &value);
}

SageResult sage_schema_editor_write_f32(SageSchemaEditor* editor, uint32_t struct_index,
                                        uint32_t instance_index, const char* field_name,
                                        float value) {
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_F32, &value);
}

SageResult sage_schema_editor_write_bool(SageSchemaEditor* editor, uint32_t struct_index,
                                         uint32_t instance_index, const char* field_name,
                                         int32_t value) {
    uint32_t raw = value ? 1u : 0u;
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_BOOL, &raw);
}

SageResult sage_schema_editor_write_u64(SageSchemaEditor* editor, uint32_t struct_index,
                                        uint32_t instance_index, const char* field_name,
                                        uint64_t value) {
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_U64, &value);
}

SageResult sage_schema_editor_write_i64(SageSchemaEditor* editor, uint32_t struct_index,
                                        uint32_t instance_index, const char* field_name,
                                        int64_t value) {
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_I64, &value);
}

SageResult sage_schema_editor_write_f64(SageSchemaEditor* editor, uint32_t struct_index,
                                        uint32_t instance_index, const char* field_name,
                                        double value) {
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_F64, &value);
}

SageResult sage_schema_editor_write_enum_u32(SageSchemaEditor* editor, uint32_t struct_index,
                                             uint32_t instance_index, const char* field_name,
                                             uint32_t value) {
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_ENUM_U32, &value);
}

SageResult sage_schema_editor_write_flags_u32(SageSchemaEditor* editor, uint32_t struct_index,
                                              uint32_t instance_index, const char* field_name,
                                              uint32_t value) {
    return editor_write_checked(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_FLAGS_U32, &value);
}

SageResult sage_schema_editor_write_f32n(SageSchemaEditor* editor, uint32_t struct_index,
                                         uint32_t instance_index, const char* field_name,
                                         const float* values, uint32_t component_count) {
    const SageSchemaView* v;
    const SageSchemaStructDesc* sd;
    const SageSchemaFieldMeta* meta;
    uint64_t fhash;
    uint32_t i;
    SageResult r;

    if (!editor || !values || !field_name ||
        component_count < 2u || component_count > 4u)
        return SAGE_ERR_ARGUMENT;
    v = &editor->view;
    if (struct_index >= v->struct_count) return SAGE_ERR_ARGUMENT;
    sd = &v->structs[struct_index];
    if (instance_index >= sd->instance_count) return SAGE_ERR_NOT_FOUND;
    fhash = sage_xxh64_str(field_name);
    for (i = 0u; i < sd->field_count; ++i) {
        uint32_t fi = sd->first_field + i;
        SageSchemaFieldType type;
        size_t pos;
        uint8_t* slot;
        if (fi >= v->field_count) return SAGE_ERR_ARGUMENT;
        if (v->fields[fi].name_hash != fhash) continue;
        type = (SageSchemaFieldType)v->fields[fi].field_type;
        switch (type) {
            case SAGE_SCHEMA_FIELD_VEC2:
            case SAGE_SCHEMA_FIELD_VEC3:
            case SAGE_SCHEMA_FIELD_VEC4:
            case SAGE_SCHEMA_FIELD_QUAT:
            case SAGE_SCHEMA_FIELD_COLOR_RGB:
            case SAGE_SCHEMA_FIELD_COLOR_RGBA:
                break;
            default:
                return SAGE_ERR_ARGUMENT;
        }
        if (sage_schema_field_size(type) != component_count * 4u)
            return SAGE_ERR_ARGUMENT;
        pos = (size_t)sd->data_offset + (size_t)instance_index * sd->stride +
              v->fields[fi].offset;
        if (pos + component_count * 4u > v->data_size) return SAGE_ERR_ARGUMENT;
        slot = editor->chunks[editor->data_index].body + pos;
        meta = v->field_meta ? &v->field_meta[fi] : NULL;
        r = sage_schema_validate_value(meta, v->enum_choices, v->enum_choice_count,
                                       type, values);
        if (r != SAGE_OK) return r;
        memcpy(slot, values, (size_t)component_count * 4u);
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_schema_editor_write_guid(SageSchemaEditor* editor, uint32_t struct_index,
                                         uint32_t instance_index, const char* field_name,
                                         SageGuid guid) {
    uint8_t* slot = NULL;
    const SageSchemaFieldMeta* meta = NULL;
    SageResult r = editor_field(editor, struct_index, instance_index, field_name,
                                SAGE_SCHEMA_FIELD_GUID, &slot, &meta);
    if (r == SAGE_ERR_ARGUMENT) {
        r = editor_field(editor, struct_index, instance_index, field_name,
                         SAGE_SCHEMA_FIELD_ASSET_REF, &slot, &meta);
    }
    if (r != SAGE_OK) return r;
    memcpy(slot, &guid.lo, 8u);
    memcpy(slot + 8u, &guid.hi, 8u);
    return SAGE_OK;
}

SageResult sage_schema_editor_write_str(SageSchemaEditor* editor, uint32_t struct_index,
                                        uint32_t instance_index, const char* field_name,
                                        const char* value) {
    uint8_t* slot = NULL;
    const SageSchemaFieldMeta* meta = NULL;
    EditorChunk* strs;
    size_t len, new_off, needed;
    uint32_t off32;
    SageResult r;

    if (!editor || !value) return SAGE_ERR_ARGUMENT;
    r = editor_field(editor, struct_index, instance_index, field_name,
                     SAGE_SCHEMA_FIELD_STR, &slot, &meta);
    if (r != SAGE_OK) return r;

    if (editor->strs_index < 0) {
        uint32_t index = 0u;
        uint32_t insert_at = (uint32_t)editor->chks_index;
        r = editor_push_chunk(editor, "STRS", NULL, 0u, &index);
        if (r != SAGE_OK) return r;
        /* Rotate the appended STRS chunk in before CHKS so CHKS stays final. */
        {
            EditorChunk moved = editor->chunks[editor->chunk_count - 1u];
            uint32_t k;
            for (k = editor->chunk_count - 1u; k > insert_at; --k)
                editor->chunks[k] = editor->chunks[k - 1u];
            editor->chunks[insert_at] = moved;
        }
        editor->strs_index = (int)insert_at;
        editor->chks_index = (int)editor->chunk_count - 1u;
        r = editor_build_view(editor);
        if (r != SAGE_OK) return r;
        /* Re-resolve the field slot after the view rebuild. */
        r = editor_field(editor, struct_index, instance_index, field_name,
                         SAGE_SCHEMA_FIELD_STR, &slot, &meta);
        if (r != SAGE_OK) return r;
    }
    strs = &editor->chunks[editor->strs_index];
    len = strlen(value) + 1u;
    new_off = strs->size;
    needed = strs->size + len;
    if (needed > strs->capacity) {
        size_t capacity = strs->capacity ? strs->capacity : 64u;
        uint8_t* grown;
        while (capacity < needed) capacity *= 2u;
        grown = (uint8_t*)sage_realloc(&editor->allocator, strs->body, capacity);
        if (!grown) return SAGE_ERR_NOMEM;
        strs->body = grown;
        strs->capacity = capacity;
    }
    memcpy(strs->body + new_off, value, len);
    strs->size = needed;
    off32 = (uint32_t)new_off;
    memcpy(slot, &off32, 4u);
    editor->view.string_table = (const char*)strs->body;
    editor->view.string_table_size = strs->size;
    return SAGE_OK;
}

SageResult sage_schema_editor_finish(SageSchemaEditor* editor,
                                     const uint8_t** out_bytes, size_t* out_size) {
    size_t total = 8u;
    uint32_t i;
    uint8_t* out;
    size_t off;

    if (!editor || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < editor->chunk_count; ++i)
        total += sizeof(SageSchemaIffChunk) + editor->chunks[i].size;
    out = (uint8_t*)sage_alloc(&editor->allocator, total);
    if (!out) return SAGE_ERR_NOMEM;

    off = 0u;
    memcpy(out + off, SAGE_BIN1_MAGIC, 8u);
    off += 8u;
    for (i = 0u; i < editor->chunk_count; ++i) {
        const EditorChunk* ch = &editor->chunks[i];
        SageSchemaIffChunk header;
        memcpy(header.tag, ch->tag, 4u);
        header.byte_size = (uint32_t)ch->size;
        if (memcmp(ch->tag, "CHKS", 4u) == 0) {
            uint64_t hash = sage_xxh64(out, off, 0u);
            memcpy(out + off, &header, sizeof(header));
            off += sizeof(header);
            memcpy(out + off, &hash, sizeof(hash));
            off += sizeof(hash);
        } else {
            memcpy(out + off, &header, sizeof(header));
            off += sizeof(header);
            if (ch->size > 0u) {
                memcpy(out + off, ch->body, ch->size);
                off += ch->size;
            }
        }
    }
    sage_free(&editor->allocator, editor->out);
    editor->out = out;
    editor->out_size = off;
    *out_bytes = out;
    *out_size = off;
    return SAGE_OK;
}
