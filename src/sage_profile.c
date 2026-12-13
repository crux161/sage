#include "sage/sage_trace.h"
#include "sage/sage_profile.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAGE_DEFAULT_PROFILE_CAPACITY 4096u
#define SAGE_MAX_PROFILE_CAPACITY (1u << 20)

static const char* level_label(SageLogLevel level) {
    switch (level) {
        case SAGE_LOG_TRACE: return "TRACE";
        case SAGE_LOG_DEBUG: return "DEBUG";
        case SAGE_LOG_INFO:  return "INFO";
        case SAGE_LOG_WARN:  return "WARN";
        case SAGE_LOG_ERROR: return "ERROR";
        default:             return "LOG";
    }
}

static void default_log_handler(SageLogLevel level,
                                const char* subsystem,
                                const char* message,
                                void* user_data) {
    (void)user_data;
    fprintf(stderr, "[SAGE/%s %s] %s\n",
            level_label(level),
            subsystem ? subsystem : "core",
            message ? message : "");
}

static SageLogFn g_log_handler = default_log_handler;
static void* g_log_user_data = NULL;
static SageLogLevel g_log_min_level = SAGE_LOG_INFO;

void sage_log_set_handler(SageLogFn handler, void* user_data) {
    g_log_handler = handler ? handler : default_log_handler;
    g_log_user_data = handler ? user_data : NULL;
}

void sage_log_set_level(SageLogLevel min_level) {
    g_log_min_level = min_level;
}

SageLogLevel sage_log_level(void) {
    return g_log_min_level;
}

void sage_log(SageLogLevel level, const char* subsystem, const char* message) {
    SageLogFn fn = g_log_handler;
    if ((int)level < (int)g_log_min_level || level >= SAGE_LOG_OFF || !fn) return;
    fn(level, subsystem ? subsystem : "core", message ? message : "", g_log_user_data);
}

void sage_logf(SageLogLevel level, const char* subsystem, const char* format, ...) {
    char line[512];
    va_list args;

    if ((int)level < (int)g_log_min_level || level >= SAGE_LOG_OFF || !format) return;
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    sage_log(level, subsystem, line);
}

/* -------------------------------------------------------------------------
 * Profiler
 * -------------------------------------------------------------------------*/
struct SageProfiler {
    SageProfileSample* samples;
    SageTrace* trace;
    uint64_t overwritten;
    uint32_t capacity;
    uint32_t head;
    uint32_t count;
    uint64_t frame_index;
    uint64_t origin_ns;
    int has_origin;
};

SageProfiler* sage_profiler_create(uint32_t capacity) {
    SageProfiler* profiler;

    if (capacity == 0u) capacity = SAGE_DEFAULT_PROFILE_CAPACITY;
    if (capacity > SAGE_MAX_PROFILE_CAPACITY) return NULL;
    if ((size_t)capacity > ((size_t)-1) / sizeof(SageProfileSample)) return NULL;

    profiler = (SageProfiler*)calloc(1, sizeof(*profiler));
    if (!profiler) return NULL;
    profiler->samples = (SageProfileSample*)calloc(
        (size_t)capacity, sizeof(*profiler->samples));
    if (!profiler->samples) {
        free(profiler);
        return NULL;
    }
    profiler->capacity = capacity;
    return profiler;
}

void sage_profiler_destroy(SageProfiler* profiler) {
    if (!profiler) return;
    free(profiler->samples);
    free(profiler);
}

void sage_profiler_clear(SageProfiler* profiler) {
    if (!profiler) return;
    profiler->overwritten = 0;
    profiler->head = 0u;
    profiler->count = 0u;
    profiler->has_origin = 0;
    profiler->origin_ns = 0u;
}

void sage_profiler_set_frame(SageProfiler* profiler, uint64_t frame_index) {
    if (profiler) profiler->frame_index = frame_index;
}

static void copy_escaped_name(char dst[SAGE_PROFILE_NAME_CAPACITY], const char* src) {
    size_t out = 0;
    size_t i = 0;
    if (!src) src = "zone";
    while (src[i] != '\0' && out + 1u < SAGE_PROFILE_NAME_CAPACITY) {
        char c = src[i++];
        if (c == '"' || c == '\\' || (unsigned char)c < 0x20u) c = '_';
        dst[out++] = c;
    }
    dst[out] = '\0';
}

SageResult sage_profiler_record(SageProfiler* profiler,
                                const char* name,
                                uint64_t start_ns,
                                uint64_t end_ns,
                                uint32_t thread_index) {
    uint32_t slot;
    SageProfileSample* sample;

    if (!profiler || !name) return SAGE_ERR_ARGUMENT;
    if (end_ns < start_ns) end_ns = start_ns;

    if (!profiler->has_origin) {
        profiler->origin_ns = start_ns;
        profiler->has_origin = 1;
    }

    if (profiler->count < profiler->capacity) {
        slot = (profiler->head + profiler->count) % profiler->capacity;
        profiler->count++;
    } else {
        ++profiler->overwritten;
        slot = profiler->head;
        profiler->head = (profiler->head + 1u) % profiler->capacity;
    }

    sample = &profiler->samples[slot];
    copy_escaped_name(sample->name, name);
    sample->start_ns = start_ns;
    sample->duration_ns = end_ns - start_ns;
    sample->frame_index = profiler->frame_index;
    sample->thread_index = thread_index;
    if(profiler->trace) {
        SageTraceEvent event;
        memset(&event,0,sizeof(event));
        event.timestamp_ns=start_ns; event.duration_ns=end_ns-start_ns;
        event.frame=profiler->frame_index; event.thread_index=SAGE_TRACE_AUTO_THREAD;
        event.category=SAGE_TRACE_CPU; event.kind=SAGE_TRACE_SPAN; event.native_execution=1;
        memcpy(event.name,sample->name,sizeof(sample->name));
        (void)sage_trace_record(profiler->trace,&event);
    }

    return SAGE_OK;
}

uint32_t sage_profiler_count(const SageProfiler* profiler) {
    return profiler ? profiler->count : 0u;
}

uint32_t sage_profiler_capacity(const SageProfiler* profiler) {
    return profiler ? profiler->capacity : 0u;
}

uint32_t sage_profiler_read(const SageProfiler* profiler,
                            SageProfileSample* out_samples,
                            uint32_t max_samples) {
    uint32_t count;
    uint32_t i;

    if (!profiler || !out_samples || max_samples == 0u) return 0u;
    count = profiler->count < max_samples ? profiler->count : max_samples;
    for (i = 0; i < count; ++i) {
        uint32_t slot = (profiler->head + i) % profiler->capacity;
        out_samples[i] = profiler->samples[slot];
    }
    return count;
}

typedef struct TraceWriter {
    char* buffer;
    size_t capacity;
    size_t length;
} TraceWriter;

static void trace_append(TraceWriter* writer, const char* text) {
    size_t n = strlen(text);
    if (writer->buffer && writer->capacity > 0u && writer->length + 1u < writer->capacity) {
        size_t avail = writer->capacity - 1u - writer->length;
        size_t copy = n < avail ? n : avail;
        memcpy(writer->buffer + writer->length, text, copy);
        writer->buffer[writer->length + copy] = '\0';
    }
    writer->length += n;
}

size_t sage_profiler_write_chrome_trace(const SageProfiler* profiler,
                                        char* buffer,
                                        size_t capacity) {
    TraceWriter writer;
    uint32_t i;

    writer.buffer = buffer;
    writer.capacity = capacity;
    writer.length = 0u;
    if (buffer && capacity > 0u) buffer[0] = '\0';

    trace_append(&writer, "{\"traceEvents\":[");
    if (profiler) {
        for (i = 0; i < profiler->count; ++i) {
            const SageProfileSample* s =
                &profiler->samples[(profiler->head + i) % profiler->capacity];
            uint64_t rel_ns = s->start_ns >= profiler->origin_ns
                                  ? (s->start_ns - profiler->origin_ns)
                                  : 0u;
            double ts_us = (double)rel_ns / 1000.0;
            double dur_us = (double)s->duration_ns / 1000.0;
            char entry[192];

            if (i > 0u) trace_append(&writer, ",");
            snprintf(entry, sizeof(entry),
                     "{\"name\":\"%s\",\"ph\":\"X\",\"ts\":%.3f,\"dur\":%.3f,"
                     "\"pid\":1,\"tid\":%u,\"args\":{\"frame\":%llu}}",
                     s->name, ts_us, dur_us, (unsigned)s->thread_index,
                     (unsigned long long)s->frame_index);
            trace_append(&writer, entry);
        }
    }
    trace_append(&writer, "]}\n");
    return writer.length;
}

void sage_profiler_set_trace(SageProfiler *p,SageTrace *trace) { if(p)p->trace=trace; }
uint64_t sage_profiler_overwritten(const SageProfiler *p) { return p?p->overwritten:0; }
