/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_BIND_H
#define WAKA_BIND_H
#include "host.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WAKA_BIND_GENERATOR_ABI_VERSION 1u

typedef struct WakaBindInput {
    const char* virtual_path;
    const char* source;
    size_t source_size;
} WakaBindInput;

typedef struct WakaBindOutput {
    char* thunks_c;
    size_t thunks_c_size;
    char* conformance_c;
    size_t conformance_c_size;
    char* digest_waka;
    size_t digest_waka_size;
    char* symbols_json;
    size_t symbols_json_size;
    char* diagnostics_json;
    size_t diagnostics_json_size;
} WakaBindOutput;

/* Host-only, deterministic `.wakabind` generator.
 * Status: 0 success, 1 IDL/validation diagnostics, 2 invalid request, 3 internal error.
 * Caller releases buffers with waka_bind_output_free(). */
WAKA_API int waka_bind_generate(
    const WakaBindInput* inputs,
    size_t input_count,
    WakaBindOutput* output,
    WakaDiagnostic* diagnostic);

WAKA_API void waka_bind_output_free(WakaBindOutput* output);

#ifdef __cplusplus
}
#endif
#endif
