/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_QUERY_H
#define WAKA_QUERY_H
#include "host.h"
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define WAKA_QUERY_ABI_VERSION 1u
typedef struct WakaQuery WakaQuery;
typedef struct WakaFileProvider {
    uint32_t abi_version, struct_size;
    void* user;
    /* 0 success. Borrowed bytes are copied before another provider call.
     * No filesystem access occurs outside these host callbacks. */
    int (*read)(void*, const char* virtual_path, const char** bytes, size_t* length);
    int (*list)(void*, const char* root, const char** json, size_t* length);
} WakaFileProvider;
typedef struct WakaQueryConfig {
    uint32_t abi_version, struct_size;
    const char* sage_digest;
    const char* assets_digest;
    const char* game_digest;
} WakaQueryConfig;
typedef struct WakaQueryResult {
    const char* diagnostics_json;
    size_t diagnostics_size;
    const unsigned char* container;
    size_t container_size;
    const struct WakaQueryDiagnostic* diagnostics;
    size_t diagnostic_count;
} WakaQueryResult;
typedef struct WakaQueryDiagnostic {
    const char *code, *rule, *path, *message;
    uint32_t start_line, start_column, end_line, end_column;
} WakaQueryDiagnostic;
/* Result pointers are session-owned, invalidated by the next check/build.
 * Sessions are single-thread owned. Callbacks must not throw across C. */
WAKA_API WakaQuery* waka_query_create(const WakaFileProvider*,const WakaQueryConfig*,WakaDiagnostic*);
WAKA_API void waka_query_destroy(WakaQuery*);
/* Register an extra @alias -> virtual_path mapping (e.g. "@pkg/@jsdotlua/shared"). */
WAKA_API int waka_query_add_alias(WakaQuery*,const char* alias,const char* virtual_path,WakaDiagnostic*);
/* Status: 0 success, 1 source diagnostics, 2 invalid request, 3 internal error.
 * Flags: 1 strip META, 2 strip DBUG, 4 pure-Luau package mode. */
WAKA_API int waka_query_check(WakaQuery*,const char* entry,uint32_t flags,WakaQueryResult*,WakaDiagnostic*);
WAKA_API int waka_query_build(WakaQuery*,const char* entry,uint32_t flags,WakaQueryResult*,WakaDiagnostic*);
#ifdef __cplusplus
}
#endif
#endif
