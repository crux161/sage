/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_trace.h"
#include "sage/sage_platform.h"
#include <stdio.h>
#include <string.h>
#if defined(SAGE_TRACE_PTHREADS)
#include <pthread.h>
#endif
#define TRACE_MAX_CAPACITY (1u << 18)
typedef struct TraceLane {
    uint64_t id, parent;
#if defined(SAGE_TRACE_PTHREADS)
    pthread_t thread;
#endif
} TraceLane;
struct SageTrace {
    SageAllocator alloc;
    SageTraceConfig cfg;
    SageTraceEvent *events;
    SageTraceStats stats;
    TraceLane lane[SAGE_TRACE_MAX_LANES];
    uint32_t head, monitors;
    uint64_t next_id, frame, origin;
    int has_origin;
#if defined(SAGE_TRACE_PTHREADS)
    pthread_mutex_t mutex;
    int mutex_valid;
#endif
};
static void trace_lock(SageTrace *t) {
    if (t->cfg.lock)
        t->cfg.lock(t->cfg.lock_context);
#if defined(SAGE_TRACE_PTHREADS)
    else if (t->mutex_valid)
        pthread_mutex_lock(&t->mutex);
#endif
}
static void trace_unlock(SageTrace *t) {
    if (t->cfg.unlock)
        t->cfg.unlock(t->cfg.lock_context);
#if defined(SAGE_TRACE_PTHREADS)
    else if (t->mutex_valid)
        pthread_mutex_unlock(&t->mutex);
#endif
}
static uint32_t trace_lane(SageTrace *t) {
    uint32_t i;
    uint64_t id = t->cfg.thread_id ? t->cfg.thread_id(t->cfg.thread_context) : 0;
    for (i = 0; i < t->stats.lanes; ++i) {
        if (t->cfg.thread_id) {
            if (t->lane[i].id == id)
                return i;
        }
#if defined(SAGE_TRACE_PTHREADS)
        else if (pthread_equal(t->lane[i].thread, pthread_self()))
            return i;
#else
        else
            return 0;
#endif
    }
    if (i == SAGE_TRACE_MAX_LANES) {
        ++t->stats.lane_drops;
        return SAGE_TRACE_AUTO_THREAD;
    }
    t->lane[i].id = id;
#if defined(SAGE_TRACE_PTHREADS)
    t->lane[i].thread = pthread_self();
#endif
    ++t->stats.lanes;
    return i;
}
static void trace_name(SageTrace *t, char *dst, const char *name) {
    size_t n;
    if (!name)
        name = "unnamed";
    n = strlen(name);
    if (n >= SAGE_TRACE_NAME_CAPACITY) {
        n = SAGE_TRACE_NAME_CAPACITY - 1;
        ++t->stats.truncated_names;
    }
    memcpy(dst, name, n);
    dst[n] = 0;
}
static void trace_store(SageTrace *t, const SageTraceEvent *e) {
    uint32_t slot;
    if (t->stats.retained < t->stats.capacity) {
        slot = (t->head + t->stats.retained) % t->stats.capacity;
        ++t->stats.retained;
    } else {
        slot = t->head;
        t->head = (t->head + 1) % t->stats.capacity;
        ++t->stats.overwritten;
    }
    t->events[slot] = *e;
    t->events[slot].name[SAGE_TRACE_NAME_CAPACITY - 1] = 0;
    ++t->stats.recorded;
    if (!t->has_origin || e->timestamp_ns < t->origin) {
        t->origin = e->timestamp_ns;
        t->has_origin = 1;
    }
}
SageTraceConfig sage_trace_config_default(void) {
    SageTraceConfig c;
    memset(&c, 0, sizeof(c));
    c.abi_version = SAGE_TRACE_ABI_VERSION;
    c.capacity = 4096;
    return c;
}
SageTrace *sage_trace_create(const SageTraceConfig *c, const SageAllocator *a) {
    SageTrace *t;
    if (!c || c->abi_version != SAGE_TRACE_ABI_VERSION || !c->clock_ns || !c->capacity ||
        c->capacity > TRACE_MAX_CAPACITY || (!!c->lock != !!c->unlock))
        return NULL;
#if !defined(SAGE_TRACE_PTHREADS)
    if (c->concurrent && (!c->lock || !c->thread_id))
        return NULL;
#endif
    t = (SageTrace *)sage_calloc(a, 1, sizeof(*t));
    if (!t)
        return NULL;
    t->alloc = a ? *a : sage_allocator_default();
    t->cfg = *c;
    t->stats.capacity = c->capacity;
    t->events = (SageTraceEvent *)sage_calloc(&t->alloc, c->capacity, sizeof(*t->events));
    if (!t->events) {
        sage_free(&t->alloc, t);
        return NULL;
    }
#if defined(SAGE_TRACE_PTHREADS)
    if (c->concurrent && !c->lock) {
        if (pthread_mutex_init(&t->mutex, NULL) != 0) {
            sage_free(&t->alloc, t->events);
            sage_free(&t->alloc, t);
            return NULL;
        }
        t->mutex_valid = 1;
    }
#endif
    t->stats.thread_safe = c->concurrent != 0;
    t->stats.allocated_bytes = sizeof(*t) + (size_t)c->capacity * sizeof(*t->events);
    return t;
}
SageResult sage_trace_destroy(SageTrace *t) {
    if (!t)
        return SAGE_OK;
    trace_lock(t);
    if (t->stats.active_scopes || t->monitors) {
        trace_unlock(t);
        return SAGE_ERR_BUSY;
    }
    trace_unlock(t);
#if defined(SAGE_TRACE_PTHREADS)
    if (t->mutex_valid)
        pthread_mutex_destroy(&t->mutex);
#endif
    sage_free(&t->alloc, t->events);
    sage_free(&t->alloc, t);
    return SAGE_OK;
}
uint64_t sage_trace_now(const SageTrace *t) {
    return t ? t->cfg.clock_ns(t->cfg.clock_context) : 0;
}
int32_t sage_trace_thread_safe(const SageTrace *t) { return t ? t->stats.thread_safe : 0; }
void sage_trace_set_frame(SageTrace *t, uint64_t frame) {
    if (!t)
        return;
    trace_lock(t);
    t->frame = frame;
    trace_unlock(t);
}
uint64_t sage_trace_parent(SageTrace *t) {
    uint32_t lane;
    uint64_t parent = 0;
    if (!t)
        return 0;
    trace_lock(t);
    lane = trace_lane(t);
    if (lane != SAGE_TRACE_AUTO_THREAD)
        parent = t->lane[lane].parent;
    trace_unlock(t);
    return parent;
}
SageResult sage_trace_record(SageTrace *t, const SageTraceEvent *input) {
    SageTraceEvent e;
    uint64_t start, end;
    uint32_t lane;
    if (!t || !input || (uint32_t)input->category >= SAGE_TRACE_CATEGORY_COUNT ||
        (uint32_t)input->kind > 2 || (uint32_t)input->clock_source > 1 ||
        !memchr(input->name, 0, sizeof(input->name)))
        return SAGE_ERR_ARGUMENT;
    start = sage_trace_now(t);
    e = *input;
    trace_lock(t);
    lane = trace_lane(t);
    if (lane == SAGE_TRACE_AUTO_THREAD) {
        trace_unlock(t);
        return SAGE_ERR_LIMIT;
    }
    if (e.thread_index == SAGE_TRACE_AUTO_THREAD)
        e.thread_index = lane;
    if (!e.correlation_id)
        e.correlation_id = ++t->next_id;
    if (!e.parent_id)
        e.parent_id = t->lane[lane].parent;
    if (!e.frame)
        e.frame = t->frame;
    trace_store(t, &e);
    end = sage_trace_now(t);
    if (end >= start)
        t->stats.recorder_overhead_ns += end - start;
    else
        ++t->stats.clock_anomalies;
    trace_unlock(t);
    return SAGE_OK;
}
SageTraceScope sage_trace_begin(SageTrace *t, SageTraceCategory category, const char *name,
                                uint64_t parent) {
    SageTraceScope s;
    uint32_t lane;
    uint64_t end;
    memset(&s, 0, sizeof(s));
    if (!t || (uint32_t)category >= SAGE_TRACE_CATEGORY_COUNT)
        return s;
    s.event.timestamp_ns = sage_trace_now(t);
    trace_lock(t);
    lane = trace_lane(t);
    if (lane == SAGE_TRACE_AUTO_THREAD) {
        trace_unlock(t);
        return s;
    }
    s.trace = t;
    s.event.category = category;
    s.event.kind = SAGE_TRACE_SPAN;
    s.event.thread_index = lane;
    s.event.native_execution = 1;
    s.event.frame = t->frame;
    s.event.correlation_id = ++t->next_id;
    s.event.parent_id = parent ? parent : t->lane[lane].parent;
    trace_name(t, s.event.name, name);
    /* Restore the lane's prior scope, not a cross-thread explicit parent. */
    s.previous_scope = t->lane[lane].parent;
    t->lane[lane].parent = s.event.correlation_id;
    ++t->stats.active_scopes;
    end = sage_trace_now(t);
    if (end >= s.event.timestamp_ns)
        t->stats.recorder_overhead_ns += end - s.event.timestamp_ns;
    else
        ++t->stats.clock_anomalies;
    trace_unlock(t);
    return s;
}
SageResult sage_trace_end(SageTraceScope *s, SageResult status) {
    SageTrace *t;
    uint64_t end, done;
    uint32_t lane;
    if (!s || !s->trace)
        return SAGE_OK;
    t = s->trace;
    end = sage_trace_now(t);
    trace_lock(t);
    lane = trace_lane(t);
    if (lane != s->event.thread_index || t->lane[lane].parent != s->event.correlation_id) {
        trace_unlock(t);
        return SAGE_ERR_ARGUMENT;
    }
    t->lane[lane].parent = s->previous_scope;
    if (end < s->event.timestamp_ns) {
        ++t->stats.clock_anomalies;
        s->event.duration_ns = 0;
    } else
        s->event.duration_ns = end - s->event.timestamp_ns;
    s->event.status = status;
    --t->stats.active_scopes;
    trace_store(t, &s->event);
    done = sage_trace_now(t);
    if (done >= end)
        t->stats.recorder_overhead_ns += done - end;
    else
        ++t->stats.clock_anomalies;
    trace_unlock(t);
    s->trace = NULL;
    return SAGE_OK;
}
SageResult sage_trace_counter(SageTrace *t, SageTraceCategory category, const char *name,
                              uint64_t value) {
    SageTraceEvent e;
    if (!t)
        return SAGE_OK;
    memset(&e, 0, sizeof(e));
    e.timestamp_ns = sage_trace_now(t);
    e.category = category;
    e.kind = SAGE_TRACE_COUNTER;
    e.thread_index = SAGE_TRACE_AUTO_THREAD;
    e.value = value;
    e.native_execution = 1;
    trace_lock(t);
    trace_name(t, e.name, name);
    trace_unlock(t);
    return sage_trace_record(t, &e);
}
SageResult sage_trace_stats(SageTrace *t, SageTraceStats *out) {
    if (!t || !out)
        return SAGE_ERR_ARGUMENT;
    trace_lock(t);
    *out = t->stats;
    trace_unlock(t);
    return SAGE_OK;
}
uint32_t sage_trace_read(SageTrace *t, SageTraceEvent *out, uint32_t max) {
    uint32_t i, n;
    if (!t || !out)
        return 0;
    trace_lock(t);
    n = t->stats.retained < max ? t->stats.retained : max;
    for (i = 0; i < n; ++i)
        out[i] = t->events[(t->head + i) % t->stats.capacity];
    trace_unlock(t);
    return n;
}
typedef struct TraceWriter {
    char *out;
    size_t cap, n;
} TraceWriter;
static void tw_text(TraceWriter *w, const char *s) {
    while (*s) {
        if (w->out && w->cap && w->n < w->cap - 1)
            w->out[w->n] = *s;
        ++w->n;
        ++s;
    }
}
static void tw_string(TraceWriter *w, const char *s) {
    tw_text(w, "\"");
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        char b[8];
        if (c == '"')
            tw_text(w, "\\\"");
        else if (c == '\\')
            tw_text(w, "\\\\");
        else if (c < 32) {
            snprintf(b, sizeof(b), "\\u%04x", c);
            tw_text(w, b);
        } else if (c >= 128) {
            /* Preserve valid UTF-8; replace malformed/truncated label bytes so that
             * a bounded name can never invalidate the complete JSON capture. */
            unsigned n = c >= 0xc2 && c <= 0xdf   ? 2
                         : c >= 0xe0 && c <= 0xef ? 3
                         : c >= 0xf0 && c <= 0xf4 ? 4
                                                  : 0;
            unsigned i, valid = n != 0;
            for (i = 1; i < n; ++i) {
                unsigned char next = (unsigned char)s[i - 1];
                if (next < 0x80 || next > 0xbf) {
                    valid = 0;
                    break;
                }
            }
            if (valid && ((c == 0xe0 && (unsigned char)s[0] < 0xa0) ||
                          (c == 0xed && (unsigned char)s[0] >= 0xa0) ||
                          (c == 0xf0 && (unsigned char)s[0] < 0x90) ||
                          (c == 0xf4 && (unsigned char)s[0] > 0x8f)))
                valid = 0;
            if (!valid)
                tw_text(w, "\\ufffd");
            else {
                b[0] = (char)c;
                memcpy(b + 1, s, n - 1);
                b[n] = 0;
                tw_text(w, b);
                s += n - 1;
            }
        } else {
            b[0] = (char)c;
            b[1] = 0;
            tw_text(w, b);
        }
    }
    tw_text(w, "\"");
}
size_t sage_trace_write_json(SageTrace *t, char *out, size_t cap) {
    static const char *cat[] = {"cpu",     "gpu",        "job",    "io",   "asset",
                                "network", "allocation", "shader", "fault"};
    TraceWriter w = {out, cap, 0};
    char b[768];
    uint32_t i;
    if (!t) {
        if (out && cap)
            out[0] = 0;
        return 0;
    }
    trace_lock(t);
    tw_text(&w, "{\"schema_version\":1,\"displayTimeUnit\":\"ns\",\"traceEvents\":[");
    for (i = 0; i < t->stats.retained; ++i) {
        const SageTraceEvent *e = &t->events[(t->head + i) % t->stats.capacity];
        uint64_t ts = e->timestamp_ns >= t->origin ? e->timestamp_ns - t->origin : 0;
        if (i)
            tw_text(&w, ",");
        tw_text(&w, "{\"name\":");
        tw_string(&w, e->name);
        snprintf(b, sizeof(b),
                 ",\"cat\":\"%s\",\"ph\":\"%s\",\"pid\":1,\"tid\":%u,\"ts\":%.3f,"
                 "\"dur\":%.3f,\"args\":{\"frame\":%llu,\"correlation_id\":%llu,"
                 "\"parent_id\":%llu,\"value\":%llu,\"status\":%d,\"native\":%s,\"clock_"
                 "source\":\"%s\",\"uncertainty_ns\":%llu}}",
                 cat[e->category],
                 e->kind == SAGE_TRACE_SPAN ? "X" : (e->kind == SAGE_TRACE_COUNTER ? "C" : "i"),
                 e->thread_index, (double)ts / 1000, (double)e->duration_ns / 1000,
                 (unsigned long long)e->frame, (unsigned long long)e->correlation_id,
                 (unsigned long long)e->parent_id, (unsigned long long)e->value, e->status,
                 e->native_execution ? "true" : "false",
                 e->clock_source == SAGE_TRACE_CPU_CLOCK ? "cpu" : "gpu_duration_cpu_anchor",
                 (unsigned long long)e->uncertainty_ns);
        tw_text(&w, b);
    }
    snprintf(b, sizeof(b),
             "],\"metadata\":{\"recorded\":%llu,\"overwritten\":%llu,\"lane_"
             "drops\":%llu,\"truncated_names\":%llu,\"recorder_overhead_ns\":%"
             "llu,\"clock_anomalies\":%llu,\"retained\":%u,\"capacity\":%u,"
             "\"lanes\":%u,\"allocated_bytes\":%zu,\"thread_safe\":%s}}",
             (unsigned long long)t->stats.recorded, (unsigned long long)t->stats.overwritten,
             (unsigned long long)t->stats.lane_drops, (unsigned long long)t->stats.truncated_names,
             (unsigned long long)t->stats.recorder_overhead_ns,
             (unsigned long long)t->stats.clock_anomalies, t->stats.retained, t->stats.capacity,
             t->stats.lanes, t->stats.allocated_bytes, t->stats.thread_safe ? "true" : "false");
    tw_text(&w, b);
    if (out && cap)
        out[w.n < cap ? w.n : cap - 1] = 0;
    trace_unlock(t);
    return w.n;
}
struct SageTraceAllocator {
    SageTrace *trace;
    SageAllocator base;
    SageTraceAllocationStats stats;
    uint64_t fail_at;
    char owner[SAGE_TRACE_NAME_CAPACITY];
};
typedef union TraceAllocHeader {
    struct {
        size_t bytes;
        SageTraceAllocator *owner;
    } data;
    long double alignment;
} TraceAllocHeader;
static void *ta_alloc(size_t n, void *raw) {
    SageTraceAllocator *a = (SageTraceAllocator *)raw;
    TraceAllocHeader *h;
    int fail = 0;
    trace_lock(a->trace);
    ++a->stats.allocation_calls;
    if (n > SIZE_MAX - sizeof(*h) || (a->fail_at && a->stats.allocation_calls == a->fail_at) ||
        (a->stats.limit_bytes &&
         (n > a->stats.limit_bytes || a->stats.live_bytes > a->stats.limit_bytes - n)))
        fail = 1;
    /* Reserve the budget before another allocating thread can consume it. */
    if (!fail) {
        a->stats.live_bytes += n;
        ++a->stats.live_blocks;
    }
    trace_unlock(a->trace);
    h = fail ? NULL : (TraceAllocHeader *)sage_alloc(&a->base, sizeof(*h) + n);
    trace_lock(a->trace);
    if (!h) {
        if (!fail) {
            a->stats.live_bytes -= n;
            --a->stats.live_blocks;
        }
        ++a->stats.failures;
    } else if (a->stats.live_bytes > a->stats.peak_bytes)
        a->stats.peak_bytes = a->stats.live_bytes;
    {
        uint64_t live = a->stats.live_bytes;
        trace_unlock(a->trace);
        sage_trace_counter(a->trace, SAGE_TRACE_ALLOCATION, a->owner, live);
    }
    if (!h)
        return NULL;
    h->data.bytes = n;
    h->data.owner = a;
    return h + 1;
}
static void ta_free(void *ptr, void *raw) {
    SageTraceAllocator *a = (SageTraceAllocator *)raw;
    TraceAllocHeader *h;
    uint64_t live;
    if (!ptr)
        return;
    h = (TraceAllocHeader *)ptr - 1;
    if (h->data.owner != a)
        return;
    trace_lock(a->trace);
    a->stats.live_bytes -= h->data.bytes;
    --a->stats.live_blocks;
    live = a->stats.live_bytes;
    trace_unlock(a->trace);
    sage_free(&a->base, h);
    sage_trace_counter(a->trace, SAGE_TRACE_ALLOCATION, a->owner, live);
}
static void *ta_realloc(void *ptr, size_t n, void *raw) {
    void *out;
    size_t old;
    if (!ptr)
        return ta_alloc(n, raw);
    if (!n) {
        ta_free(ptr, raw);
        return NULL;
    }
    old = ((TraceAllocHeader *)ptr - 1)->data.bytes;
    out = ta_alloc(n, raw);
    if (out) {
        memcpy(out, ptr, n < old ? n : old);
        ta_free(ptr, raw);
    }
    return out;
}
SageTraceAllocator *sage_trace_allocator_create(SageTrace *t, const SageAllocator *base,
                                                const char *owner, uint64_t limit) {
    SageTraceAllocator *a;
    if (!t || !owner)
        return NULL;
    a = (SageTraceAllocator *)sage_calloc(base, 1, sizeof(*a));
    if (!a)
        return NULL;
    a->base = base ? *base : sage_allocator_default();
    a->trace = t;
    a->stats.limit_bytes = limit;
    trace_lock(t);
    trace_name(t, a->owner, owner);
    ++t->monitors;
    trace_unlock(t);
    return a;
}
SageResult sage_trace_allocator_get(SageTraceAllocator *a, SageAllocator *out) {
    if (!a || !out)
        return SAGE_ERR_ARGUMENT;
    out->alloc = ta_alloc;
    out->realloc = ta_realloc;
    out->free = ta_free;
    out->user_data = a;
    return SAGE_OK;
}
SageResult sage_trace_allocator_stats(SageTraceAllocator *a, SageTraceAllocationStats *out) {
    if (!a || !out)
        return SAGE_ERR_ARGUMENT;
    trace_lock(a->trace);
    *out = a->stats;
    trace_unlock(a->trace);
    return SAGE_OK;
}
SageResult sage_trace_allocator_fail_at(SageTraceAllocator *a, uint64_t call) {
    if (!a)
        return SAGE_ERR_ARGUMENT;
    trace_lock(a->trace);
    a->fail_at = call;
    trace_unlock(a->trace);
    return SAGE_OK;
}
SageResult sage_trace_allocator_destroy(SageTraceAllocator *a) {
    if (!a)
        return SAGE_OK;
    trace_lock(a->trace);
    if (a->stats.live_blocks) {
        trace_unlock(a->trace);
        return SAGE_ERR_BUSY;
    }
    --a->trace->monitors;
    trace_unlock(a->trace);
    sage_free(&a->base, a);
    return SAGE_OK;
}
