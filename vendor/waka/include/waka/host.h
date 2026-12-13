/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_HOST_H
#define WAKA_HOST_H
#include <stddef.h>
#if defined(_WIN32)
#define WAKA_API __declspec(dllexport)
#else
#define WAKA_API __attribute__((visibility("default")))
#endif
#ifdef __cplusplus
extern "C" {
#endif
typedef struct WakaDiagnostic { int status; char message[512]; } WakaDiagnostic;
/* Host-only, malloc-owned bytecode. On failure, outputs are NULL/0. */
WAKA_API int waka_host_compile(const char*, size_t, unsigned char**, size_t*, WakaDiagnostic*);
WAKA_API int waka_host_analyze(const char*, size_t, WakaDiagnostic*);
WAKA_API void waka_host_free(void*);
#ifdef __cplusplus
}
#endif
#endif
