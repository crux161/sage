/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_BIND_RT_H
#define WAKA_BIND_RT_H
#include <stddef.h>
#include <stdint.h>
#include "waka.h"
#ifdef __cplusplus
extern "C" {
#endif

#define WAKA_BIND_ABI_VERSION 1u
#define WAKA_BIND_RECORD_ABI_VERSION 1u
#define WAKA_BIND_RECORD_MAX_BYTES 256u

/* Optional typed-record bridge. Generated descriptors are borrowed for the VM
 * lifetime; native offsets stay private to the current build, never on disk. */
typedef struct WakaBindRecordField {
    const char* name;
    const char* type;
    size_t offset;
    size_t size;
} WakaBindRecordField;
typedef struct WakaBindRecordDesc {
    uint32_t type_id;
    const char* name;
    size_t size;
    const WakaBindRecordField* fields;
    size_t field_count;
} WakaBindRecordDesc;
typedef struct WakaBindRecordArg {
    const char* qualified_name;
    uint32_t argument_index;
    uint32_t type_id;
} WakaBindRecordArg;

/* Matches SAGE's SageResult values (SAGE_OK = 0, SAGE_ERR_ARGUMENT = -1)
 * without introducing any compile-time dependency on SAGE headers. */
typedef enum WakaBindStatus {
    WAKA_BIND_OK = 0,
    WAKA_BIND_ERR_ARGUMENT = -1,
    WAKA_BIND_ERR_INVALID_HANDLE = -4,
    WAKA_BIND_ERR_NOT_FOUND = -5,
    WAKA_BIND_ERR_UNSUPPORTED = -10
} WakaBindStatus;

typedef enum WakaBindEffect {
    WAKA_EFFECT_READ = 0,
    WAKA_EFFECT_WRITE = 1,
    WAKA_EFFECT_DEFERRED = 2,
    WAKA_EFFECT_SUSPENDS = 3
} WakaBindEffect;

/* 20-bit index + 12-bit generation, identical layout to SageEntity. */
typedef uint32_t WakaEntity;
#define WAKA_NULL_ENTITY ((WakaEntity)0u)
#define WAKA_ENTITY_INDEX_BITS 20u
#define WAKA_ENTITY_INDEX_MASK 0x000FFFFFu
#define WAKA_ENTITY_GENERATION_MASK 0x00000FFFu
#define WAKA_ENTITY_INDEX(e) ((uint32_t)((e) & WAKA_ENTITY_INDEX_MASK))
#define WAKA_ENTITY_GENERATION(e) ((uint32_t)(((e) >> WAKA_ENTITY_INDEX_BITS) & WAKA_ENTITY_GENERATION_MASK))

typedef struct WakaGuid { uint64_t lo, hi; } WakaGuid;
typedef struct WakaVec2 { float x, y; } WakaVec2;
typedef struct WakaVec3 { float x, y, z; } WakaVec3;
typedef struct WakaVec4 { float x, y, z, w; } WakaVec4;
typedef struct WakaQuat { float x, y, z, w; } WakaQuat;

typedef enum WakaBindValueKind {
    WAKA_VAL_NIL = 0,
    WAKA_VAL_BOOL = 1,
    WAKA_VAL_NUMBER = 2,
    WAKA_VAL_STRING = 3,
    WAKA_VAL_VEC2 = 4,
    WAKA_VAL_VEC3 = 5,
    WAKA_VAL_VEC4 = 6,
    WAKA_VAL_QUAT = 7,
    WAKA_VAL_ENTITY = 8,
    WAKA_VAL_GUID = 9,
    WAKA_VAL_HANDLE = 10,
    WAKA_VAL_WAIT = 11,
    WAKA_VAL_STRUCT = 12
} WakaBindValueKind;

typedef struct WakaBindString {
    const char* data;
    size_t length;
} WakaBindString;

typedef struct WakaBindStruct {
    uint32_t type_id;
    const void* data;
    size_t size;
} WakaBindStruct;

typedef struct WakaBindValue {
    WakaBindValueKind kind;
    union {
        int boolean;
        double number;
        WakaBindString string;
        WakaVec2 vec2;
        WakaVec3 vec3;
        WakaVec4 vec4;
        WakaQuat quat;
        WakaEntity entity;
        WakaGuid guid;
        uint64_t handle;
        WakaWait wait;
        WakaBindStruct structure;
    } as;
} WakaBindValue;

typedef struct WakaBindContext {
    uint32_t abi_version, struct_size;
    void* host;
    /* Optional host handle-generation validators; return nonzero if live. */
    int (*validate_entity)(void* host, WakaEntity entity);
    int (*validate_handle)(void* host, uint32_t type_id, uint64_t handle);
    /* Optional scratch allocator for struct return values in thunks. */
    void* (*alloc_result)(void* host, size_t size);
} WakaBindContext;

typedef WakaBindStatus (*WakaBindThunkFn)(
    const WakaBindContext* ctx,
    const WakaBindValue* args,
    size_t argc,
    WakaBindValue* out_result);

typedef WakaBindStatus (*WakaBindUndoFn)(void* host, uint64_t undo_token);

typedef struct WakaBindFnDesc {
    const char* qualified_name;
    const char* c_symbol;
    WakaBindEffect effect;
    uint32_t arity;
    WakaBindThunkFn thunk;
    WakaBindUndoFn undo;
} WakaBindFnDesc;

#ifdef __cplusplus
}
#endif
#endif
