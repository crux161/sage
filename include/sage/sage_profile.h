/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Structured logging and fixed-ring-buffer CPU profiler for SAGE.
 * Pure C99, zero filesystem or OS headers; exports Chrome Trace JSON into a
 * caller-supplied memory buffer.
 */
#ifndef SAGE_PROFILE_H
#define SAGE_PROFILE_H

#include <stddef.h>
#include <stdint.h>
#include "sage_ecs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum SageLogLevel {
    SAGE_LOG_TRACE = 0,
    SAGE_LOG_DEBUG = 1,
    SAGE_LOG_INFO = 2,
    SAGE_LOG_WARN = 3,
    SAGE_LOG_ERROR = 4,
    SAGE_LOG_OFF = 5
} SageLogLevel;

typedef void (*SageLogFn)(SageLogLevel level,
                          const char* subsystem,
                          const char* message,
                          void* user_data);

void sage_log_set_handler(SageLogFn handler, void* user_data);
void sage_log_set_level(SageLogLevel min_level);
SageLogLevel sage_log_level(void);
void sage_log(SageLogLevel level, const char* subsystem, const char* message);
void sage_logf(SageLogLevel level, const char* subsystem, const char* format, ...);

/* -------------------------------------------------------------------------
 * Ring-buffer CPU profiler
 * -------------------------------------------------------------------------*/
#define SAGE_PROFILE_NAME_CAPACITY 48u

typedef struct SageProfileSample {
    char name[SAGE_PROFILE_NAME_CAPACITY];
    uint64_t start_ns;
    uint64_t duration_ns;
    uint64_t frame_index;
    uint32_t thread_index;
} SageProfileSample;

typedef struct SageProfiler SageProfiler;

/* capacity == 0 selects 4096 samples. */
SageProfiler* sage_profiler_create(uint32_t capacity);
void sage_profiler_destroy(SageProfiler* profiler);
void sage_profiler_clear(SageProfiler* profiler);

void sage_profiler_set_frame(SageProfiler* profiler, uint64_t frame_index);

/* Records a completed [start_ns, end_ns] span into the ring buffer. */
SageResult sage_profiler_record(SageProfiler* profiler,
                                const char* name,
                                uint64_t start_ns,
                                uint64_t end_ns,
                                uint32_t thread_index);

uint32_t sage_profiler_count(const SageProfiler* profiler);
uint32_t sage_profiler_capacity(const SageProfiler* profiler);

/* Copies up to max_samples oldest-to-newest samples into out_samples. */
uint32_t sage_profiler_read(const SageProfiler* profiler,
                            SageProfileSample* out_samples,
                            uint32_t max_samples);

/*
 * Serializes buffered samples as Chrome Trace Event Format JSON
 * (`{"traceEvents":[...]}`). Writes at most capacity bytes (always NUL-terminated
 * when capacity > 0) and returns the total byte length (excluding NUL) that
 * would have been written, matching snprintf() semantics.
 */
size_t sage_profiler_write_chrome_trace(const SageProfiler* profiler,
                                        char* buffer,
                                        size_t capacity);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PROFILE_H */
