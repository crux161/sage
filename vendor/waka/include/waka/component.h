/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_COMPONENT_H
#define WAKA_COMPONENT_H
#include "waka.h"
#include "bind_rt.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WAKA_COMPONENT_ABI_VERSION 1u
#define WAKA_SCHEMA_NO_STRING UINT32_MAX
#define WAKA_MAX_COMPONENT_FIELDS 64u
#define WAKA_MAX_COMPONENT_ANCESTORS 16u
#define WAKA_MAX_ENUM_CHOICES 16u

/* 1:1 numeric alignment with SAGE S4 SageSchemaFieldType. */
typedef enum WakaSchemaFieldType {
    WAKA_FIELD_U32 = 1,
    WAKA_FIELD_I32 = 2,
    WAKA_FIELD_F32 = 3,
    WAKA_FIELD_STR = 4,
    WAKA_FIELD_U64 = 5,
    WAKA_FIELD_BOOL = 6,
    WAKA_FIELD_I64 = 7,
    WAKA_FIELD_F64 = 8,
    WAKA_FIELD_VEC2 = 9,
    WAKA_FIELD_VEC3 = 10,
    WAKA_FIELD_VEC4 = 11,
    WAKA_FIELD_QUAT = 12,
    WAKA_FIELD_COLOR_RGB = 13,
    WAKA_FIELD_COLOR_RGBA = 14,
    WAKA_FIELD_ENUM_U32 = 15,
    WAKA_FIELD_FLAGS_U32 = 16,
    WAKA_FIELD_GUID = 17,
    WAKA_FIELD_ASSET_REF = 18
} WakaSchemaFieldType;

/* 1:1 bitmask alignment with SAGE S4 SageSchemaHintFlags. */
typedef enum WakaSchemaHintFlags {
    WAKA_HINT_READONLY = 1u << 0,
    WAKA_HINT_HIDDEN = 1u << 1,
    WAKA_HINT_SLIDER = 1u << 2,
    WAKA_HINT_COLOR_SRGB = 1u << 3,
    WAKA_HINT_COLOR_LINEAR = 1u << 4,
    WAKA_HINT_COLOR_HDR = 1u << 5,
    WAKA_HINT_ANGLE_RAD_AS_DEG = 1u << 6,
    WAKA_HINT_ASSET_TYPE_FILTER = 1u << 7
} WakaSchemaHintFlags;

typedef uint32_t WakaSchemaId;

typedef struct WakaComponentFieldDesc {
    char name[64];
    uint64_t name_hash;
    WakaSchemaFieldType type;
    uint32_t offset;
    uint32_t size;
    uint8_t is_var;
    uint8_t nullable;
    uint8_t editable;
    uint8_t readonly;
    uint32_t hint_flags;
    uint8_t has_range;
    uint8_t has_step;
    double min_value;
    double max_value;
    double step;
    char units[32];
    char tooltip[128];
    char category[64];
    char asset_filter[32];
    uint32_t enum_count;
    char enum_choices[WAKA_MAX_ENUM_CHOICES][32];
    uint8_t default_present;
    double default_f64;
    int32_t default_bool;
    uint32_t default_u32;
    char default_str[64];
    WakaGuid default_guid;
} WakaComponentFieldDesc;

typedef struct WakaComponentSchema {
    WakaSchemaId id;
    char name[64];
    uint64_t name_hash;
    char base_name[64];
    uint64_t base_name_hash;
    uint32_t ancestor_count;
    char ancestors[WAKA_MAX_COMPONENT_ANCESTORS][64];
    uint64_t layout_sig;
    uint32_t stride;
    uint32_t field_count;
    WakaComponentFieldDesc fields[WAKA_MAX_COMPONENT_FIELDS];
} WakaComponentSchema;

typedef struct WakaComponentPool WakaComponentPool;

uint32_t waka_schema_field_size(WakaSchemaFieldType type);

/* Pool lifecycle (all allocations routed through WakaHostOps). */
WakaComponentPool* waka_pool_create(const WakaHostOps* host, size_t memory_cap);
void waka_pool_destroy(WakaComponentPool* pool);
size_t waka_pool_memory(const WakaComponentPool* pool);

/* Register schemas from a validated SAGEWAK1 container (parses SCHM + optional META).
 * Returns number of schemas registered (or negative error). */
int waka_pool_register_container(WakaComponentPool* pool, const void* container, size_t size);
size_t waka_pool_schema_count(const WakaComponentPool* pool);
const WakaComponentSchema* waka_pool_get_schema(const WakaComponentPool* pool, WakaSchemaId id);
const WakaComponentSchema* waka_pool_find_schema(const WakaComponentPool* pool, const char* name);
int waka_pool_find_field(const WakaComponentSchema* schema, const char* field_name);
/* W8b: returns 1 if schema `id` equals `base_name` or descends from it (O(depth), zero alloc). */
int waka_pool_is_derived_from(const WakaComponentPool* pool, WakaSchemaId id, const char* base_name);

/* Instance management keyed by (schema_id, owner, persistent WakaGuid). */
int waka_pool_attach(WakaComponentPool* pool, WakaSchemaId schema_id, WakaOwnerId owner, WakaGuid guid);
int waka_pool_detach(WakaComponentPool* pool, WakaSchemaId schema_id, WakaOwnerId owner);
int waka_pool_detach_owner(WakaComponentPool* pool, WakaOwnerId owner);
int waka_pool_has_instance(const WakaComponentPool* pool, WakaSchemaId schema_id, WakaOwnerId owner);
size_t waka_pool_instance_count(const WakaComponentPool* pool, WakaSchemaId schema_id);
int waka_pool_instance_guid(const WakaComponentPool* pool, WakaSchemaId schema_id, WakaOwnerId owner, WakaGuid* out_guid);
/* Resolve EntityRef field's stored WakaGuid through WakaHostOps::entities->resolve_entity. */
uint64_t waka_pool_resolve_entity_field(const WakaComponentPool* pool, WakaSchemaId schema_id, WakaOwnerId owner, uint32_t field_index);

/* Typed O(1) field accessors. When validate_meta != 0, enforces META range/enum/readonly rules. */
int waka_pool_get_f64(const WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, double* out, int* out_present);
int waka_pool_set_f64(WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, double val, int present, int validate_meta);
int waka_pool_get_bool(const WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, int* out, int* out_present);
int waka_pool_set_bool(WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, int val, int present, int validate_meta);
int waka_pool_get_u32(const WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, uint32_t* out, int* out_present);
int waka_pool_set_u32(WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, uint32_t val, int present, int validate_meta);
int waka_pool_get_str(const WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, const char** out, int* out_present);
int waka_pool_set_str(WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, const char* val, int present, int validate_meta);
int waka_pool_get_guid(const WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, WakaGuid* out, int* out_present);
int waka_pool_set_guid(WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, WakaGuid val, int present, int validate_meta);
int waka_pool_get_f32n(const WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, float* out, uint32_t count, int* out_present);
int waka_pool_set_f32n(WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, const float* vals, uint32_t count, int present, int validate_meta);

/* W6 transaction substrate: capture/restore a field's raw storage bytes and presence bit.
 * out_bytes must hold waka_schema_field_size(type) bytes (max 16). Restore bypasses META
 * validation because the captured value was already valid when written. */
int waka_pool_capture_field(const WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, unsigned char* out_bytes, uint32_t cap, int* out_present);
int waka_pool_restore_field(WakaComponentPool* pool, WakaSchemaId s, WakaOwnerId o, uint32_t field, const unsigned char* bytes, int present);

/* W7.1 hot-reload schema migration (SEED §10). Evolves an existing schema to the
 * layout declared in new_container: added fields take defaults, removed fields are
 * dropped (counted in report), type-changed fields require cb to convert each
 * instance value (cb == NULL or a nonzero return rejects the migration). Returns 0
 * on success, 1 on rejection/error; on rejection the pool is left unchanged. */
typedef struct WakaMigrationReport {
    size_t added_fields;
    size_t removed_fields;
    size_t migrated_fields;
    size_t affected_instances;
} WakaMigrationReport;
typedef int (*WakaMigrateFieldCb)(void* user, WakaOwnerId owner, const char* field,
    WakaSchemaFieldType old_type, const unsigned char* old_bytes, int old_present,
    WakaSchemaFieldType new_type, unsigned char* new_bytes, int* new_present);
int waka_pool_migrate_schema(WakaComponentPool* pool, const void* new_container, size_t new_size,
    const char* schema_name, WakaMigrateFieldCb cb, void* user, WakaMigrationReport* report);

/* W7: intern a string into the pool arena, returning its storage offset (or
 * WAKA_SCHEMA_NO_STRING on overflow). Used by reload field migration. */
uint32_t waka_pool_intern_string(WakaComponentPool* pool, const char* s);
/* W7: resolve an interned string offset (NULL if out of range). */
const char* waka_pool_str_at(const WakaComponentPool* pool, uint32_t offset);
/* W7: enumerate instances by index for lifecycle restart after reload. */
int waka_pool_instance_at(const WakaComponentPool* pool, WakaSchemaId s, size_t index, WakaOwnerId* owner, WakaGuid* guid);

/* Canonical SAGEBIN1-aligned IFF serialization (SCHM / optional META / STRS / DATA / CHKS).
 * Instances sorted canonically by 128-bit WakaGuid (hi, lo); runtime owner IDs stripped.
 * Free returned buffer with waka_pool_free_buffer(). */
int waka_pool_serialize(const WakaComponentPool* pool, int strip_meta, unsigned char** out_bytes, size_t* out_size);
int waka_pool_deserialize(WakaComponentPool* pool, const void* bytes, size_t size, WakaOwnerId base_owner);
void waka_pool_free_buffer(WakaComponentPool* pool, void* buf, size_t size);

/* PIE Snapshot / Restore (preserves exact owners, GUIDs, and all component + var state). */
int waka_pool_snapshot(const WakaComponentPool* pool, unsigned char** out_bytes, size_t* out_size);
int waka_pool_restore(WakaComponentPool* pool, const void* bytes, size_t size);

#ifdef __cplusplus
}
#endif
#endif
