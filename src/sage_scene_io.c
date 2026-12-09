/*
 * Deterministic binary scene serialization for SageWorld (pure C99, zero fopen).
 *
 * S3: scenes are self-describing little-endian SAGEBIN1 IFF containers:
 *   SCNH  scene header (version, entity count, clock state)
 *   SCHM  component layout descriptors (SageSchemaStructDesc / FieldDesc)
 *   DATA  fixed-stride component rows, canonically sorted by SageGuid
 *   STRS  label / tag string pool
 *   CHKS  XXH64 over all preceding bytes (matching sage_asset / sage_seq)
 * Runtime-only state (physics backend handles, hierarchy child/sibling caches)
 * is stripped; save -> load -> save is byte-identical. Legacy SAGESCN1
 * snapshots remain readable.
 */
#include "sage/sage_asset.h"

#include <stdlib.h>
#include <string.h>

enum {
    SCENE_COMP_TRANSFORM = 1u << 0,
    SCENE_COMP_RENDER = 1u << 1,
    SCENE_COMP_PHYSICS = 1u << 2,
    SCENE_COMP_AUDIO = 1u << 3,
    SCENE_COMP_HIERARCHY = 1u << 4
};

enum {
    SCENE_STRUCT_ENTITY = 0,
    SCENE_STRUCT_TRANSFORM,
    SCENE_STRUCT_RENDER,
    SCENE_STRUCT_PHYSICS,
    SCENE_STRUCT_AUDIO,
    SCENE_STRUCT_HIERARCHY,
    SCENE_STRUCT_ASSET_REF,
    SCENE_STRUCT_TAG,
    SCENE_STRUCT_COUNT
};

#define SCENE_ENTITY_STRIDE 32u
#define SCENE_TRANSFORM_STRIDE 56u
#define SCENE_RENDER_STRIDE 32u
#define SCENE_PHYSICS_STRIDE 64u
#define SCENE_AUDIO_STRIDE 32u
#define SCENE_HIERARCHY_STRIDE 32u
#define SCENE_ASSET_REF_STRIDE 40u
#define SCENE_TAG_STRIDE 24u
#define SCENE_SCNH_BYTES 40u
#define SCENE_NO_STRING UINT32_MAX

/* =========================================================================
 * Little-endian wire helpers
 * =========================================================================*/
static void put_u32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_u64(uint8_t* p, uint64_t v) {
    put_u32(p, (uint32_t)(v & 0xFFFFFFFFu));
    put_u32(p + 4, (uint32_t)(v >> 32));
}

static void put_f32(uint8_t* p, float v) {
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    put_u32(p, bits);
}

static uint32_t get_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const uint8_t* p) {
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

static float get_f32(const uint8_t* p) {
    uint32_t bits = get_u32(p);
    float v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static void put_guid(uint8_t* p, SageGuid guid) {
    put_u64(p, guid.lo);
    put_u64(p + 8, guid.hi);
}

static SageGuid get_guid(const uint8_t* p) {
    SageGuid guid;
    guid.lo = get_u64(p);
    guid.hi = get_u64(p + 8);
    return guid;
}

/* =========================================================================
 * Self-describing component layout (wire offsets are explicit, never host
 * struct padding). GUIDs serialize as lo/hi U64 field pairs.
 * =========================================================================*/
typedef struct SceneFieldDef {
    const char* name;
    uint32_t offset;
    uint16_t type;
} SceneFieldDef;

typedef struct SceneStructDef {
    const char* name;
    uint32_t stride;
    const SceneFieldDef* fields;
    uint32_t field_count;
} SceneStructDef;

static const SceneFieldDef entity_fields[] = {
    { "guid_lo", 0u, SAGE_SCHEMA_FIELD_U64 },
    { "guid_hi", 8u, SAGE_SCHEMA_FIELD_U64 },
    { "comp_mask", 16u, SAGE_SCHEMA_FIELD_U32 },
    { "label_off", 20u, SAGE_SCHEMA_FIELD_STR },
    { "tag_count", 24u, SAGE_SCHEMA_FIELD_U32 },
    { "asset_ref_count", 28u, SAGE_SCHEMA_FIELD_U32 }
};

static const SceneFieldDef transform_fields[] = {
    { "guid_lo", 0u, SAGE_SCHEMA_FIELD_U64 },
    { "guid_hi", 8u, SAGE_SCHEMA_FIELD_U64 },
    { "position_x", 16u, SAGE_SCHEMA_FIELD_F32 },
    { "position_y", 20u, SAGE_SCHEMA_FIELD_F32 },
    { "position_z", 24u, SAGE_SCHEMA_FIELD_F32 },
    { "rotation_x", 28u, SAGE_SCHEMA_FIELD_F32 },
    { "rotation_y", 32u, SAGE_SCHEMA_FIELD_F32 },
    { "rotation_z", 36u, SAGE_SCHEMA_FIELD_F32 },
    { "rotation_w", 40u, SAGE_SCHEMA_FIELD_F32 },
    { "scale_x", 44u, SAGE_SCHEMA_FIELD_F32 },
    { "scale_y", 48u, SAGE_SCHEMA_FIELD_F32 },
    { "scale_z", 52u, SAGE_SCHEMA_FIELD_F32 }
};

static const SceneFieldDef render_fields[] = {
    { "guid_lo", 0u, SAGE_SCHEMA_FIELD_U64 },
    { "guid_hi", 8u, SAGE_SCHEMA_FIELD_U64 },
    { "shader_id", 16u, SAGE_SCHEMA_FIELD_U32 },
    { "material_id", 20u, SAGE_SCHEMA_FIELD_U32 },
    { "flags", 24u, SAGE_SCHEMA_FIELD_U32 },
    { "reserved", 28u, SAGE_SCHEMA_FIELD_U32 }
};

static const SceneFieldDef physics_fields[] = {
    { "guid_lo", 0u, SAGE_SCHEMA_FIELD_U64 },
    { "guid_hi", 8u, SAGE_SCHEMA_FIELD_U64 },
    { "shape", 16u, SAGE_SCHEMA_FIELD_U32 },
    { "flags", 20u, SAGE_SCHEMA_FIELD_U32 },
    { "material_tag", 24u, SAGE_SCHEMA_FIELD_U32 },
    { "collision_layer", 28u, SAGE_SCHEMA_FIELD_U32 },
    { "collision_mask", 32u, SAGE_SCHEMA_FIELD_U32 },
    { "mass_kg", 36u, SAGE_SCHEMA_FIELD_F32 },
    { "friction", 40u, SAGE_SCHEMA_FIELD_F32 },
    { "restitution", 44u, SAGE_SCHEMA_FIELD_F32 },
    { "dimensions_x", 48u, SAGE_SCHEMA_FIELD_F32 },
    { "dimensions_y", 52u, SAGE_SCHEMA_FIELD_F32 },
    { "dimensions_z", 56u, SAGE_SCHEMA_FIELD_F32 },
    { "reserved", 60u, SAGE_SCHEMA_FIELD_U32 }
};

static const SceneFieldDef audio_fields[] = {
    { "guid_lo", 0u, SAGE_SCHEMA_FIELD_U64 },
    { "guid_hi", 8u, SAGE_SCHEMA_FIELD_U64 },
    { "event_id", 16u, SAGE_SCHEMA_FIELD_U32 },
    { "flags", 20u, SAGE_SCHEMA_FIELD_U32 },
    { "gain", 24u, SAGE_SCHEMA_FIELD_F32 },
    { "pitch", 28u, SAGE_SCHEMA_FIELD_F32 }
};

static const SceneFieldDef hierarchy_fields[] = {
    { "guid_lo", 0u, SAGE_SCHEMA_FIELD_U64 },
    { "guid_hi", 8u, SAGE_SCHEMA_FIELD_U64 },
    { "parent_guid_lo", 16u, SAGE_SCHEMA_FIELD_U64 },
    { "parent_guid_hi", 24u, SAGE_SCHEMA_FIELD_U64 }
};

static const SceneFieldDef asset_ref_fields[] = {
    { "owner_guid_lo", 0u, SAGE_SCHEMA_FIELD_U64 },
    { "owner_guid_hi", 8u, SAGE_SCHEMA_FIELD_U64 },
    { "asset_guid_lo", 16u, SAGE_SCHEMA_FIELD_U64 },
    { "asset_guid_hi", 24u, SAGE_SCHEMA_FIELD_U64 },
    { "kind", 32u, SAGE_SCHEMA_FIELD_U32 },
    { "slot", 36u, SAGE_SCHEMA_FIELD_U32 }
};

static const SceneFieldDef tag_fields[] = {
    { "owner_guid_lo", 0u, SAGE_SCHEMA_FIELD_U64 },
    { "owner_guid_hi", 8u, SAGE_SCHEMA_FIELD_U64 },
    { "str_off", 16u, SAGE_SCHEMA_FIELD_STR },
    { "reserved", 20u, SAGE_SCHEMA_FIELD_U32 }
};

static const SceneStructDef scene_structs[SCENE_STRUCT_COUNT] = {
    { "entity", SCENE_ENTITY_STRIDE, entity_fields, 6u },
    { "transform", SCENE_TRANSFORM_STRIDE, transform_fields, 12u },
    { "render_binding", SCENE_RENDER_STRIDE, render_fields, 6u },
    { "physics_body", SCENE_PHYSICS_STRIDE, physics_fields, 14u },
    { "audio_trigger", SCENE_AUDIO_STRIDE, audio_fields, 6u },
    { "hierarchy", SCENE_HIERARCHY_STRIDE, hierarchy_fields, 4u },
    { "asset_ref", SCENE_ASSET_REF_STRIDE, asset_ref_fields, 6u },
    { "tag", SCENE_TAG_STRIDE, tag_fields, 4u }
};

static uint64_t scene_name_hash(const char* name) {
    return sage_xxh64(name, strlen(name), 0u);
}

static uint32_t scene_total_fields(void) {
    uint32_t total = 0u;
    uint32_t s;
    for (s = 0u; s < SCENE_STRUCT_COUNT; ++s) total += scene_structs[s].field_count;
    return total;
}

/* =========================================================================
 * Serialization
 * =========================================================================*/
typedef struct SceneEntityAux {
    SageEntity entity;
    SageGuid guid;
    const SageTransform* transform;
    const SageRenderBinding* render;
    const SagePhysicsBody* physics;
    const SageAudioTrigger* audio;
    const SageHierarchy* hierarchy;
    const char* label;
    uint32_t label_off;
    uint32_t tag_count;
    uint32_t tag_base;
    uint32_t ref_count;
    uint32_t ref_base;
} SceneEntityAux;

static int cmp_aux_guid(const void* a, const void* b) {
    return sage_guid_compare(((const SceneEntityAux*)a)->guid,
                             ((const SceneEntityAux*)b)->guid);
}

static int cmp_tag_str(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static int cmp_asset_ref(const void* a, const void* b) {
    const SageAssetRef* ra = (const SageAssetRef*)a;
    const SageAssetRef* rb = (const SageAssetRef*)b;
    if (ra->kind != rb->kind) return (ra->kind < rb->kind) ? -1 : 1;
    if (ra->slot != rb->slot) return (ra->slot < rb->slot) ? -1 : 1;
    return 0;
}

static void write_chunk_header(uint8_t* p, const char* tag, uint32_t byte_size) {
    memcpy(p, tag, 4u);
    put_u32(p + 4, byte_size);
}

static void write_entity_row(uint8_t* p, const SceneEntityAux* aux) {
    uint32_t mask = 0u;
    if (aux->transform) mask |= SCENE_COMP_TRANSFORM;
    if (aux->render) mask |= SCENE_COMP_RENDER;
    if (aux->physics) mask |= SCENE_COMP_PHYSICS;
    if (aux->audio) mask |= SCENE_COMP_AUDIO;
    if (aux->hierarchy) mask |= SCENE_COMP_HIERARCHY;
    put_guid(p, aux->guid);
    put_u32(p + 16, mask);
    put_u32(p + 20, aux->label_off);
    put_u32(p + 24, aux->tag_count);
    put_u32(p + 28, aux->ref_count);
}

static void write_transform_row(uint8_t* p, SageGuid guid, const SageTransform* t) {
    int i;
    put_guid(p, guid);
    for (i = 0; i < 3; ++i) put_f32(p + 16 + 4 * i, t->position_m[i]);
    for (i = 0; i < 4; ++i) put_f32(p + 28 + 4 * i, t->rotation_xyzw[i]);
    for (i = 0; i < 3; ++i) put_f32(p + 44 + 4 * i, t->scale[i]);
}

static void write_render_row(uint8_t* p, SageGuid guid, const SageRenderBinding* r) {
    put_guid(p, guid);
    put_u32(p + 16, r->shader_id);
    put_u32(p + 20, r->material_id);
    put_u32(p + 24, r->flags);
    put_u32(p + 28, 0u);
}

static void write_physics_row(uint8_t* p, SageGuid guid, const SagePhysicsBody* b) {
    int i;
    put_guid(p, guid);
    put_u32(p + 16, (uint32_t)b->shape);
    put_u32(p + 20, b->flags);
    put_u32(p + 24, b->material_tag);
    put_u32(p + 28, b->collision_layer);
    put_u32(p + 32, b->collision_mask);
    put_f32(p + 36, b->mass_kg);
    put_f32(p + 40, b->friction);
    put_f32(p + 44, b->restitution);
    for (i = 0; i < 3; ++i) put_f32(p + 48 + 4 * i, b->dimensions_m[i]);
    put_u32(p + 60, 0u); /* backend_handle is runtime-only: never serialized */
}

static void write_audio_row(uint8_t* p, SageGuid guid, const SageAudioTrigger* a) {
    put_guid(p, guid);
    put_u32(p + 16, a->event_id);
    put_u32(p + 20, a->flags);
    put_f32(p + 24, a->gain);
    put_f32(p + 28, a->pitch);
}

SageResult sage_scene_serialize(SageWorld* world,
                                const SageAllocator* allocator,
                                uint8_t** out_bytes,
                                size_t* out_size) {
    uint32_t entity_count, i, j, s;
    SageEntity* entities = NULL;
    SceneEntityAux* aux = NULL;
    const char** tag_ptrs = NULL;
    uint32_t* tag_offs = NULL;
    SageAssetRef* refs = NULL;
    uint8_t* strs = NULL;
    uint8_t* buf = NULL;
    uint8_t* cursor;
    uint32_t counts[SCENE_STRUCT_COUNT];
    uint32_t data_offsets[SCENE_STRUCT_COUNT];
    uint32_t first_field[SCENE_STRUCT_COUNT];
    size_t total_tags = 0u, total_refs = 0u, strs_bytes = 0u;
    size_t schm_body, data_body, total;
    uint32_t total_fields = scene_total_fields();
    SageResult result = SAGE_ERR_NOMEM;

    if (!world || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL;
    *out_size = 0u;

    entity_count = sage_ecs_entity_count(world);
    if (entity_count > 0u) {
        entities = (SageEntity*)sage_alloc(allocator, (size_t)entity_count * sizeof(SageEntity));
        if (!entities) return SAGE_ERR_NOMEM;
        if (sage_ecs_entity_snapshot(world, entities, entity_count) != entity_count) {
            sage_free(allocator, entities);
            return SAGE_ERR_ARGUMENT;
        }
    }
    aux = (SceneEntityAux*)sage_calloc(allocator, entity_count ? entity_count : 1u,
                                       sizeof(SceneEntityAux));
    if (!aux) goto done;

    for (i = 0u; i < entity_count; ++i) {
        SageEntity e = entities[i];
        aux[i].entity = e;
        aux[i].guid = sage_ecs_entity_guid(world, e);
        aux[i].transform = sage_ecs_transform_get(world, e);
        aux[i].render = sage_ecs_render_binding_get(world, e);
        aux[i].physics = sage_ecs_physics_body_get(world, e);
        aux[i].audio = sage_ecs_audio_trigger_get(world, e);
        aux[i].hierarchy = sage_ecs_hierarchy_get(world, e);
        aux[i].label = sage_ecs_entity_label(world, e);
        aux[i].label_off = SCENE_NO_STRING;
        aux[i].tag_count = sage_ecs_entity_tag_count(world, e);
        aux[i].ref_count = sage_ecs_asset_ref_count(world, e);
        total_tags += aux[i].tag_count;
        total_refs += aux[i].ref_count;
        if (aux[i].label) strs_bytes += strlen(aux[i].label) + 1u;
        for (j = 0u; j < aux[i].tag_count; ++j) {
            const char* tag = sage_ecs_entity_tag(world, e, j);
            strs_bytes += strlen(tag) + 1u;
        }
    }
    qsort(aux, entity_count, sizeof(SceneEntityAux), cmp_aux_guid);

    memset(counts, 0, sizeof(counts));
    counts[SCENE_STRUCT_ENTITY] = entity_count;
    for (i = 0u; i < entity_count; ++i) {
        if (aux[i].transform) counts[SCENE_STRUCT_TRANSFORM]++;
        if (aux[i].render) counts[SCENE_STRUCT_RENDER]++;
        if (aux[i].physics) counts[SCENE_STRUCT_PHYSICS]++;
        if (aux[i].audio) counts[SCENE_STRUCT_AUDIO]++;
        if (aux[i].hierarchy) counts[SCENE_STRUCT_HIERARCHY]++;
    }
    counts[SCENE_STRUCT_ASSET_REF] = (uint32_t)total_refs;
    counts[SCENE_STRUCT_TAG] = (uint32_t)total_tags;

    if (strs_bytes > 0xFFFFFFFFu) { result = SAGE_ERR_LIMIT; goto done; }
    if (total_tags > 0u) {
        tag_ptrs = (const char**)sage_alloc(allocator, total_tags * sizeof(*tag_ptrs));
        tag_offs = (uint32_t*)sage_alloc(allocator, total_tags * sizeof(*tag_offs));
        if (!tag_ptrs || !tag_offs) goto done;
    }
    if (total_refs > 0u) {
        refs = (SageAssetRef*)sage_alloc(allocator, total_refs * sizeof(*refs));
        if (!refs) goto done;
    }

    /* Gather tags (sorted lexicographically) and refs (sorted by kind/slot)
     * into per-entity segments so the wire order is canonical. */
    {
        uint32_t tag_base = 0u, ref_base = 0u;
        for (i = 0u; i < entity_count; ++i) {
            aux[i].tag_base = tag_base;
            for (j = 0u; j < aux[i].tag_count; ++j)
                tag_ptrs[tag_base + j] = sage_ecs_entity_tag(world, aux[i].entity, j);
            if (aux[i].tag_count > 1u)
                qsort(tag_ptrs + tag_base, aux[i].tag_count, sizeof(*tag_ptrs), cmp_tag_str);
            tag_base += aux[i].tag_count;

            aux[i].ref_base = ref_base;
            for (j = 0u; j < aux[i].ref_count; ++j) {
                if (sage_ecs_asset_ref_get(world, aux[i].entity, j, &refs[ref_base + j]) != SAGE_OK) {
                    result = SAGE_ERR_ARGUMENT;
                    goto done;
                }
            }
            if (aux[i].ref_count > 1u)
                qsort(refs + ref_base, aux[i].ref_count, sizeof(*refs), cmp_asset_ref);
            ref_base += aux[i].ref_count;
        }
    }

    if (strs_bytes > 0u) {
        strs = (uint8_t*)sage_alloc(allocator, strs_bytes);
        if (!strs) goto done;
    }
    {
        size_t strs_len = 0u;
        for (i = 0u; i < entity_count; ++i) {
            if (aux[i].label) {
                size_t len = strlen(aux[i].label) + 1u;
                memcpy(strs + strs_len, aux[i].label, len);
                aux[i].label_off = (uint32_t)strs_len;
                strs_len += len;
            }
            for (j = 0u; j < aux[i].tag_count; ++j) {
                size_t len = strlen(tag_ptrs[aux[i].tag_base + j]) + 1u;
                memcpy(strs + strs_len, tag_ptrs[aux[i].tag_base + j], len);
                tag_offs[aux[i].tag_base + j] = (uint32_t)strs_len;
                strs_len += len;
            }
        }
    }

    schm_body = 8u + (size_t)SCENE_STRUCT_COUNT * sizeof(SageSchemaStructDesc) +
                (size_t)total_fields * sizeof(SageSchemaFieldDesc);
    data_body = 0u;
    {
        uint32_t offset = 0u, field = 0u;
        for (s = 0u; s < SCENE_STRUCT_COUNT; ++s) {
            data_offsets[s] = offset;
            first_field[s] = field;
            offset += counts[s] * scene_structs[s].stride;
            field += scene_structs[s].field_count;
        }
        data_body = offset;
    }
    total = 8u + (8u + SCENE_SCNH_BYTES) + (8u + schm_body) +
            (8u + data_body) + (8u + strs_bytes) + (8u + 8u);

    buf = (uint8_t*)sage_calloc(allocator, 1u, total);
    if (!buf) goto done;
    cursor = buf;
    memcpy(cursor, SAGE_BIN1_MAGIC, 8u);
    cursor += 8u;

    /* SCNH */
    write_chunk_header(cursor, "SCNH", SCENE_SCNH_BYTES);
    cursor += 8u;
    put_u32(cursor + 0, SAGE_SCENE_BIN1_VERSION);
    put_u32(cursor + 4, 0u);
    put_u32(cursor + 8, entity_count);
    put_u32(cursor + 12, 0u);
    put_f32(cursor + 16, sage_ecs_fixed_step(world));
    put_u32(cursor + 20, 0u);
    put_u64(cursor + 24, sage_ecs_frame_index(world));
    put_u64(cursor + 32, sage_ecs_simulation_tick(world));
    cursor += SCENE_SCNH_BYTES;

    /* SCHM: struct descriptors (layout_sig patched after fields are written) */
    write_chunk_header(cursor, "SCHM", (uint32_t)schm_body);
    cursor += 8u;
    put_u32(cursor + 0, SCENE_STRUCT_COUNT);
    put_u32(cursor + 4, total_fields);
    {
        uint8_t* struct_base = cursor + 8u;
        uint8_t* field_base = struct_base + (size_t)SCENE_STRUCT_COUNT * sizeof(SageSchemaStructDesc);
        uint8_t* fp = field_base;
        for (s = 0u; s < SCENE_STRUCT_COUNT; ++s) {
            const SceneStructDef* def = &scene_structs[s];
            uint8_t* sp = struct_base + (size_t)s * sizeof(SageSchemaStructDesc);
            put_u64(sp + 0, scene_name_hash(def->name));
            put_u64(sp + 8, 0u); /* layout_sig patched below */
            put_u32(sp + 16, def->stride);
            put_u32(sp + 20, counts[s]);
            put_u32(sp + 24, data_offsets[s]);
            put_u32(sp + 28, first_field[s]);
            put_u32(sp + 32, def->field_count);
            put_u32(sp + 36, 0u);
            for (j = 0u; j < def->field_count; ++j) {
                put_u64(fp + 0, scene_name_hash(def->fields[j].name));
                put_u32(fp + 8, def->fields[j].offset);
                fp[12] = (uint8_t)(def->fields[j].type & 0xFFu);
                fp[13] = (uint8_t)((def->fields[j].type >> 8) & 0xFFu);
                fp[14] = 0u;
                fp[15] = 0u;
                fp += sizeof(SageSchemaFieldDesc);
            }
            put_u64(sp + 8, sage_xxh64(field_base + (size_t)first_field[s] * sizeof(SageSchemaFieldDesc),
                                       (size_t)def->field_count * sizeof(SageSchemaFieldDesc), 0u));
        }
        cursor = fp;
    }

    /* DATA */
    write_chunk_header(cursor, "DATA", (uint32_t)data_body);
    cursor += 8u;
    for (i = 0u; i < entity_count; ++i) {
        write_entity_row(cursor, &aux[i]);
        cursor += SCENE_ENTITY_STRIDE;
    }
    for (i = 0u; i < entity_count; ++i) {
        if (aux[i].transform) {
            write_transform_row(cursor, aux[i].guid, aux[i].transform);
            cursor += SCENE_TRANSFORM_STRIDE;
        }
    }
    for (i = 0u; i < entity_count; ++i) {
        if (aux[i].render) {
            write_render_row(cursor, aux[i].guid, aux[i].render);
            cursor += SCENE_RENDER_STRIDE;
        }
    }
    for (i = 0u; i < entity_count; ++i) {
        if (aux[i].physics) {
            write_physics_row(cursor, aux[i].guid, aux[i].physics);
            cursor += SCENE_PHYSICS_STRIDE;
        }
    }
    for (i = 0u; i < entity_count; ++i) {
        if (aux[i].audio) {
            write_audio_row(cursor, aux[i].guid, aux[i].audio);
            cursor += SCENE_AUDIO_STRIDE;
        }
    }
    for (i = 0u; i < entity_count; ++i) {
        if (aux[i].hierarchy) {
            put_guid(cursor, aux[i].guid);
            put_guid(cursor + 16, sage_ecs_entity_guid(world, aux[i].hierarchy->parent));
            cursor += SCENE_HIERARCHY_STRIDE;
        }
    }
    {
        uint32_t ref_index = 0u;
        for (i = 0u; i < entity_count; ++i) {
            for (j = 0u; j < aux[i].ref_count; ++j) {
                const SageAssetRef* ref = &refs[ref_index++];
                put_guid(cursor, aux[i].guid);
                put_guid(cursor + 16, ref->guid);
                put_u32(cursor + 32, ref->kind);
                put_u32(cursor + 36, ref->slot);
                cursor += SCENE_ASSET_REF_STRIDE;
            }
        }
    }
    {
        uint32_t tag_index = 0u;
        for (i = 0u; i < entity_count; ++i) {
            for (j = 0u; j < aux[i].tag_count; ++j) {
                put_guid(cursor, aux[i].guid);
                put_u32(cursor + 16, tag_offs[tag_index++]);
                put_u32(cursor + 20, 0u);
                cursor += SCENE_TAG_STRIDE;
            }
        }
    }

    /* STRS */
    write_chunk_header(cursor, "STRS", (uint32_t)strs_bytes);
    cursor += 8u;
    if (strs_bytes > 0u) {
        memcpy(cursor, strs, strs_bytes);
        cursor += strs_bytes;
    }

    /* CHKS: XXH64 over all bytes preceding the CHKS chunk (sage_seq convention). */
    {
        uint64_t hash = sage_xxh64(buf, (size_t)(cursor - buf), 0u);
        write_chunk_header(cursor, "CHKS", 8u);
        cursor += 8u;
        put_u64(cursor, hash);
        cursor += 8u;
    }

    *out_bytes = buf;
    *out_size = (size_t)(cursor - buf);
    buf = NULL;
    result = SAGE_OK;

done:
    sage_free(allocator, entities);
    sage_free(allocator, aux);
    sage_free(allocator, tag_ptrs);
    sage_free(allocator, tag_offs);
    sage_free(allocator, refs);
    sage_free(allocator, strs);
    sage_free(allocator, buf);
    return result;
}

/* =========================================================================
 * Deserialization — SAGEBIN1
 * =========================================================================*/
typedef struct Bin1StructView {
    uint32_t instance_count;
    uint32_t data_offset;
    uint32_t stride;
} Bin1StructView;

static const char* strs_get(const uint8_t* strs, size_t strs_size, uint32_t off) {
    size_t len = 0u;
    if (!strs || (size_t)off >= strs_size) return NULL;
    while ((size_t)off + len < strs_size && strs[off + len] != 0u) len++;
    if ((size_t)off + len >= strs_size) return NULL; /* unterminated */
    return (const char*)(strs + off);
}

static SageResult bin1_validate_schema(const uint8_t* schm, size_t schm_size,
                                       const uint8_t* data, size_t data_size,
                                       Bin1StructView* out_views) {
    uint32_t struct_count, field_count, s, j;
    const uint8_t* structs;
    const uint8_t* fields;
    uint32_t matched = 0u;

    if (schm_size < 8u) return SAGE_ERR_ARGUMENT;
    struct_count = get_u32(schm);
    field_count = get_u32(schm + 4);
    if (struct_count != SCENE_STRUCT_COUNT || field_count != scene_total_fields())
        return SAGE_ERR_ARGUMENT;
    if (schm_size < 8u + (size_t)struct_count * sizeof(SageSchemaStructDesc) +
                        (size_t)field_count * sizeof(SageSchemaFieldDesc))
        return SAGE_ERR_ARGUMENT;
    structs = schm + 8u;
    fields = structs + (size_t)struct_count * sizeof(SageSchemaStructDesc);

    for (s = 0u; s < SCENE_STRUCT_COUNT; ++s) {
        const SceneStructDef* def = &scene_structs[s];
        uint64_t want_hash = scene_name_hash(def->name);
        const uint8_t* sp = NULL;
        uint32_t k;
        for (k = 0u; k < struct_count; ++k) {
            const uint8_t* cand = structs + (size_t)k * sizeof(SageSchemaStructDesc);
            if (get_u64(cand) == want_hash) { sp = cand; break; }
        }
        if (!sp) return SAGE_ERR_ARGUMENT;
        if (get_u32(sp + 16) != def->stride || get_u32(sp + 32) != def->field_count)
            return SAGE_ERR_ARGUMENT;
        {
            uint32_t first = get_u32(sp + 28);
            uint64_t sig;
            if ((size_t)first + def->field_count > field_count) return SAGE_ERR_ARGUMENT;
            for (j = 0u; j < def->field_count; ++j) {
                const uint8_t* fp = fields + (size_t)(first + j) * sizeof(SageSchemaFieldDesc);
                uint16_t type = (uint16_t)(fp[12] | ((uint16_t)fp[13] << 8));
                if (get_u64(fp) != scene_name_hash(def->fields[j].name) ||
                    get_u32(fp + 8) != def->fields[j].offset ||
                    type != def->fields[j].type)
                    return SAGE_ERR_ARGUMENT;
            }
            sig = sage_xxh64(fields + (size_t)first * sizeof(SageSchemaFieldDesc),
                             (size_t)def->field_count * sizeof(SageSchemaFieldDesc), 0u);
            if (get_u64(sp + 8) != sig) return SAGE_ERR_ARGUMENT;
            out_views[s].stride = def->stride;
            out_views[s].instance_count = get_u32(sp + 20);
            out_views[s].data_offset = get_u32(sp + 24);
            if ((size_t)out_views[s].data_offset +
                    (size_t)out_views[s].instance_count * def->stride > data_size)
                return SAGE_ERR_ARGUMENT;
        }
        matched++;
    }
    return (matched == SCENE_STRUCT_COUNT) ? SAGE_OK : SAGE_ERR_ARGUMENT;
}

static SageResult bin1_deserialize(const uint8_t* bytes, size_t size,
                                   SageWorld* world, SagePhysicsWorld* physics,
                                   uint32_t* out_entity_count) {
    const uint8_t* scnh = NULL;
    const uint8_t* schm = NULL;
    const uint8_t* data = NULL;
    const uint8_t* strs = NULL;
    size_t scnh_size = 0u, schm_size = 0u, data_size = 0u, strs_size = 0u;
    int saw_chks = 0;
    size_t off = 8u;
    Bin1StructView views[SCENE_STRUCT_COUNT];
    uint32_t entity_count, i, k;
    uint32_t cursors[SCENE_STRUCT_COUNT];
    uint32_t mask_counts[SCENE_STRUCT_COUNT];
    uint32_t total_tags = 0u, total_refs = 0u;
    float fixed_step;
    uint64_t frame_index, simulation_tick;
    SageResult result;

    while (off + sizeof(SageSchemaIffChunk) <= size) {
        SageSchemaIffChunk ch;
        size_t chunk_start = off;
        memcpy(&ch, bytes + off, sizeof(ch));
        off += sizeof(ch);
        if ((size_t)ch.byte_size > size - off) return SAGE_ERR_ARGUMENT;
        {
            const uint8_t* body = bytes + off;
            if (memcmp(ch.tag, "SCNH", 4u) == 0) {
                scnh = body; scnh_size = ch.byte_size;
            } else if (memcmp(ch.tag, "SCHM", 4u) == 0) {
                schm = body; schm_size = ch.byte_size;
            } else if (memcmp(ch.tag, "DATA", 4u) == 0) {
                data = body; data_size = ch.byte_size;
            } else if (memcmp(ch.tag, "STRS", 4u) == 0) {
                strs = body; strs_size = ch.byte_size;
            } else if (memcmp(ch.tag, "CHKS", 4u) == 0) {
                if (ch.byte_size != 8u) return SAGE_ERR_ARGUMENT;
                if (sage_xxh64(bytes, chunk_start, 0u) != get_u64(body))
                    return SAGE_ERR_ARGUMENT;
                saw_chks = 1;
            }
        }
        off += ch.byte_size;
    }
    if (!scnh || !schm || !data || !saw_chks) return SAGE_ERR_ARGUMENT;
    if (scnh_size < SCENE_SCNH_BYTES) return SAGE_ERR_ARGUMENT;
    if (get_u32(scnh) != SAGE_SCENE_BIN1_VERSION) return SAGE_ERR_ARGUMENT;
    entity_count = get_u32(scnh + 8);
    fixed_step = get_f32(scnh + 16);
    frame_index = get_u64(scnh + 24);
    simulation_tick = get_u64(scnh + 32);

    memset(views, 0, sizeof(views));
    result = bin1_validate_schema(schm, schm_size, data, data_size, views);
    if (result != SAGE_OK) return result;
    if (views[SCENE_STRUCT_ENTITY].instance_count != entity_count)
        return SAGE_ERR_ARGUMENT;

    memset(cursors, 0, sizeof(cursors));
    memset(mask_counts, 0, sizeof(mask_counts));
    for (i = 0u; i < entity_count; ++i) {
        const uint8_t* row = data + views[SCENE_STRUCT_ENTITY].data_offset +
                             (size_t)i * SCENE_ENTITY_STRIDE;
        SageGuid guid = get_guid(row);
        uint32_t mask = get_u32(row + 16);
        uint32_t label_off = get_u32(row + 20);
        SageEntity e;
        int has_t = 0, has_p = 0;

        if (sage_guid_is_null(guid)) return SAGE_ERR_ARGUMENT;
        if (sage_ecs_entity_find_by_guid(world, guid) != SAGE_NULL_ENTITY)
            return SAGE_ERR_ARGUMENT;
        e = sage_ecs_entity_create_with_guid(world, guid);
        if (e == SAGE_NULL_ENTITY) return SAGE_ERR_LIMIT;

        if (mask & SCENE_COMP_TRANSFORM) {
            SageTransform t;
            const uint8_t* tr;
            int a;
            if (cursors[SCENE_STRUCT_TRANSFORM] >= views[SCENE_STRUCT_TRANSFORM].instance_count)
                return SAGE_ERR_ARGUMENT;
            tr = data + views[SCENE_STRUCT_TRANSFORM].data_offset +
                 (size_t)cursors[SCENE_STRUCT_TRANSFORM]++ * SCENE_TRANSFORM_STRIDE;
            if (get_guid(tr).lo != guid.lo || get_guid(tr).hi != guid.hi)
                return SAGE_ERR_ARGUMENT;
            for (a = 0; a < 3; ++a) t.position_m[a] = get_f32(tr + 16 + 4 * a);
            for (a = 0; a < 4; ++a) t.rotation_xyzw[a] = get_f32(tr + 28 + 4 * a);
            for (a = 0; a < 3; ++a) t.scale[a] = get_f32(tr + 44 + 4 * a);
            if (sage_ecs_transform_set(world, e, &t) != SAGE_OK) return SAGE_ERR_ARGUMENT;
            has_t = 1;
            mask_counts[SCENE_STRUCT_TRANSFORM]++;
        }
        if (mask & SCENE_COMP_RENDER) {
            SageRenderBinding r;
            const uint8_t* rr;
            if (cursors[SCENE_STRUCT_RENDER] >= views[SCENE_STRUCT_RENDER].instance_count)
                return SAGE_ERR_ARGUMENT;
            rr = data + views[SCENE_STRUCT_RENDER].data_offset +
                 (size_t)cursors[SCENE_STRUCT_RENDER]++ * SCENE_RENDER_STRIDE;
            if (get_guid(rr).lo != guid.lo || get_guid(rr).hi != guid.hi)
                return SAGE_ERR_ARGUMENT;
            r.shader_id = get_u32(rr + 16);
            r.material_id = get_u32(rr + 20);
            r.flags = get_u32(rr + 24);
            if (sage_ecs_render_binding_set(world, e, &r) != SAGE_OK) return SAGE_ERR_ARGUMENT;
            mask_counts[SCENE_STRUCT_RENDER]++;
        }
        if (mask & SCENE_COMP_PHYSICS) {
            SagePhysicsBody b;
            const uint8_t* pr;
            int a;
            if (cursors[SCENE_STRUCT_PHYSICS] >= views[SCENE_STRUCT_PHYSICS].instance_count)
                return SAGE_ERR_ARGUMENT;
            pr = data + views[SCENE_STRUCT_PHYSICS].data_offset +
                 (size_t)cursors[SCENE_STRUCT_PHYSICS]++ * SCENE_PHYSICS_STRIDE;
            if (get_guid(pr).lo != guid.lo || get_guid(pr).hi != guid.hi)
                return SAGE_ERR_ARGUMENT;
            memset(&b, 0, sizeof(b));
            b.shape = (SagePhysicsShape)get_u32(pr + 16);
            b.flags = get_u32(pr + 20);
            b.material_tag = get_u32(pr + 24);
            b.collision_layer = get_u32(pr + 28);
            b.collision_mask = get_u32(pr + 32);
            b.mass_kg = get_f32(pr + 36);
            b.friction = get_f32(pr + 40);
            b.restitution = get_f32(pr + 44);
            for (a = 0; a < 3; ++a) b.dimensions_m[a] = get_f32(pr + 48 + 4 * a);
            b.backend_handle = 0u;
            if (sage_ecs_physics_body_set(world, e, &b) != SAGE_OK) return SAGE_ERR_ARGUMENT;
            has_p = 1;
            mask_counts[SCENE_STRUCT_PHYSICS]++;
        }
        if (mask & SCENE_COMP_AUDIO) {
            SageAudioTrigger a;
            const uint8_t* ar;
            if (cursors[SCENE_STRUCT_AUDIO] >= views[SCENE_STRUCT_AUDIO].instance_count)
                return SAGE_ERR_ARGUMENT;
            ar = data + views[SCENE_STRUCT_AUDIO].data_offset +
                 (size_t)cursors[SCENE_STRUCT_AUDIO]++ * SCENE_AUDIO_STRIDE;
            if (get_guid(ar).lo != guid.lo || get_guid(ar).hi != guid.hi)
                return SAGE_ERR_ARGUMENT;
            a.event_id = get_u32(ar + 16);
            a.flags = get_u32(ar + 20);
            a.gain = get_f32(ar + 24);
            a.pitch = get_f32(ar + 28);
            if (sage_ecs_audio_trigger_set(world, e, &a) != SAGE_OK) return SAGE_ERR_ARGUMENT;
            mask_counts[SCENE_STRUCT_AUDIO]++;
        }
        if (mask & SCENE_COMP_HIERARCHY) mask_counts[SCENE_STRUCT_HIERARCHY]++;
        if (mask & ~(SCENE_COMP_TRANSFORM | SCENE_COMP_RENDER | SCENE_COMP_PHYSICS |
                     SCENE_COMP_AUDIO | SCENE_COMP_HIERARCHY))
            return SAGE_ERR_ARGUMENT;

        if (label_off != SCENE_NO_STRING) {
            const char* label = strs_get(strs, strs_size, label_off);
            if (!label) return SAGE_ERR_ARGUMENT;
            if (sage_ecs_entity_set_label(world, e, label) != SAGE_OK) return SAGE_ERR_ARGUMENT;
        }
        total_tags += get_u32(row + 24);
        total_refs += get_u32(row + 28);

        if (physics && has_t && has_p) {
            SageResult pr = sage_phys_body_add(physics, e);
            if (pr != SAGE_OK) return pr;
        }
    }

    for (k = 0u; k < SCENE_STRUCT_COUNT; ++k) {
        if (k == SCENE_STRUCT_ENTITY) continue;
        if (k == SCENE_STRUCT_ASSET_REF || k == SCENE_STRUCT_TAG) continue;
        if (mask_counts[k] != views[k].instance_count) return SAGE_ERR_ARGUMENT;
    }
    if (total_tags != views[SCENE_STRUCT_TAG].instance_count ||
        total_refs != views[SCENE_STRUCT_ASSET_REF].instance_count)
        return SAGE_ERR_ARGUMENT;

    /* Hierarchy pass: every entity exists, so parent GUIDs resolve. */
    for (i = 0u; i < views[SCENE_STRUCT_HIERARCHY].instance_count; ++i) {
        const uint8_t* row = data + views[SCENE_STRUCT_HIERARCHY].data_offset +
                             (size_t)i * SCENE_HIERARCHY_STRIDE;
        SageGuid guid = get_guid(row);
        SageGuid parent_guid = get_guid(row + 16);
        SageEntity e = sage_ecs_entity_find_by_guid(world, guid);
        SageEntity parent = SAGE_NULL_ENTITY;
        if (e == SAGE_NULL_ENTITY) return SAGE_ERR_ARGUMENT;
        if (!sage_guid_is_null(parent_guid)) {
            parent = sage_ecs_entity_find_by_guid(world, parent_guid);
            if (parent == SAGE_NULL_ENTITY) return SAGE_ERR_ARGUMENT;
        }
        result = sage_ecs_set_parent(world, e, parent);
        if (result != SAGE_OK) return result;
    }

    for (i = 0u; i < views[SCENE_STRUCT_TAG].instance_count; ++i) {
        const uint8_t* row = data + views[SCENE_STRUCT_TAG].data_offset +
                             (size_t)i * SCENE_TAG_STRIDE;
        SageEntity e = sage_ecs_entity_find_by_guid(world, get_guid(row));
        const char* tag = strs_get(strs, strs_size, get_u32(row + 16));
        if (e == SAGE_NULL_ENTITY || !tag) return SAGE_ERR_ARGUMENT;
        if (sage_ecs_entity_add_tag(world, e, tag) != SAGE_OK) return SAGE_ERR_ARGUMENT;
    }

    for (i = 0u; i < views[SCENE_STRUCT_ASSET_REF].instance_count; ++i) {
        const uint8_t* row = data + views[SCENE_STRUCT_ASSET_REF].data_offset +
                             (size_t)i * SCENE_ASSET_REF_STRIDE;
        SageEntity e = sage_ecs_entity_find_by_guid(world, get_guid(row));
        SageAssetRef ref;
        if (e == SAGE_NULL_ENTITY) return SAGE_ERR_ARGUMENT;
        ref.guid = get_guid(row + 16);
        ref.kind = get_u32(row + 32);
        ref.slot = get_u32(row + 36);
        if (sage_guid_is_null(ref.guid)) return SAGE_ERR_ARGUMENT;
        if (sage_ecs_asset_ref_set(world, e, &ref) != SAGE_OK) return SAGE_ERR_ARGUMENT;
    }

    result = sage_ecs_world_set_clock(world, fixed_step, frame_index, simulation_tick);
    if (result != SAGE_OK) return result;
    if (out_entity_count) *out_entity_count = entity_count;
    return SAGE_OK;
}

/* =========================================================================
 * Deserialization — legacy SAGESCN1 (read compatibility)
 * =========================================================================*/
typedef struct SceneFileHeader {
    char magic[8];
    uint32_t version;
    uint32_t entity_count;
    float fixed_step_seconds;
    uint32_t payload_crc32;
    uint64_t frame_index;
    uint64_t simulation_tick;
} SceneFileHeader;

static SageResult legacy_deserialize(const uint8_t* bytes, size_t size,
                                     SageWorld* world, SagePhysicsWorld* physics,
                                     uint32_t* out_entity_count) {
    SceneFileHeader hdr;
    const uint8_t* cursor;
    const uint8_t* end;
    uint32_t i;

    if (size < sizeof(SceneFileHeader)) return SAGE_ERR_ARGUMENT;
    memcpy(&hdr, bytes, sizeof(hdr));
    if (hdr.version != SAGE_SCENE_VERSION) return SAGE_ERR_ARGUMENT;
    if (sage_crc32(bytes + sizeof(SceneFileHeader), size - sizeof(SceneFileHeader)) != hdr.payload_crc32)
        return SAGE_ERR_ARGUMENT;

    cursor = bytes + sizeof(SceneFileHeader);
    end = bytes + size;

    for (i = 0u; i < hdr.entity_count; ++i) {
        uint32_t mask = 0u;
        SageEntity e;
        int has_t = 0;
        int has_p = 0;

        if ((size_t)(end - cursor) < sizeof(mask)) return SAGE_ERR_ARGUMENT;
        memcpy(&mask, cursor, sizeof(mask));
        cursor += sizeof(mask);

        e = sage_ecs_entity_create(world);
        if (e == SAGE_NULL_ENTITY) return SAGE_ERR_LIMIT;

        if (mask & SCENE_COMP_TRANSFORM) {
            SageTransform t;
            if ((size_t)(end - cursor) < sizeof(t)) return SAGE_ERR_ARGUMENT;
            memcpy(&t, cursor, sizeof(t));
            cursor += sizeof(t);
            if (sage_ecs_transform_set(world, e, &t) != SAGE_OK) return SAGE_ERR_ARGUMENT;
            has_t = 1;
        }
        if (mask & SCENE_COMP_RENDER) {
            SageRenderBinding r;
            if ((size_t)(end - cursor) < sizeof(r)) return SAGE_ERR_ARGUMENT;
            memcpy(&r, cursor, sizeof(r));
            cursor += sizeof(r);
            if (sage_ecs_render_binding_set(world, e, &r) != SAGE_OK) return SAGE_ERR_ARGUMENT;
        }
        if (mask & SCENE_COMP_PHYSICS) {
            SagePhysicsBody p;
            if ((size_t)(end - cursor) < sizeof(p)) return SAGE_ERR_ARGUMENT;
            memcpy(&p, cursor, sizeof(p));
            cursor += sizeof(p);
            p.backend_handle = 0u;
            if (sage_ecs_physics_body_set(world, e, &p) != SAGE_OK) return SAGE_ERR_ARGUMENT;
            has_p = 1;
        }
        if (mask & SCENE_COMP_AUDIO) {
            SageAudioTrigger a;
            if ((size_t)(end - cursor) < sizeof(a)) return SAGE_ERR_ARGUMENT;
            memcpy(&a, cursor, sizeof(a));
            cursor += sizeof(a);
            if (sage_ecs_audio_trigger_set(world, e, &a) != SAGE_OK) return SAGE_ERR_ARGUMENT;
        }
        if (physics && has_t && has_p) {
            SageResult pr = sage_phys_body_add(physics, e);
            if (pr != SAGE_OK) return pr;
        }
    }

    if (out_entity_count) *out_entity_count = hdr.entity_count;
    return SAGE_OK;
}

SageResult sage_scene_deserialize(const uint8_t* bytes,
                                  size_t size,
                                  SageWorld* world,
                                  SagePhysicsWorld* physics,
                                  uint32_t* out_entity_count) {
    if (!bytes || !world || size < 8u) return SAGE_ERR_ARGUMENT;
    if (memcmp(bytes, SAGE_SCENE_MAGIC, 8u) == 0)
        return legacy_deserialize(bytes, size, world, physics, out_entity_count);
    if (memcmp(bytes, SAGE_BIN1_MAGIC, 8u) == 0)
        return bin1_deserialize(bytes, size, world, physics, out_entity_count);
    return SAGE_ERR_ARGUMENT;
}
