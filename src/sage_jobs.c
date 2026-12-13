#if defined(SAGE_ENABLE_PTHREADS) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * SAGE job pool and M32 task scheduler.
 *
 * One mutex guards all scheduling state: the task table, the four priority
 * queues, the main-thread queue and the list of active parallel_for batches.
 * Chunk claiming inside a batch is lock-free (atomic counter). Task slots and
 * dependency edges are preallocated at creation, so submission never
 * allocates and a full table is reported to the caller as SAGE_ERR_LIMIT.
 *
 * Execution order for a worker looking for work: active batches first (their
 * submitter is blocked), then HIGH, NORMAL, LOW and, while a background lane
 * is free, BACKGROUND tasks. Waiting threads help by running ready tasks.
 */

#include "sage/sage_jobs.h"
#include "sage/sage_platform.h"
#include "sage/sage_trace.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(SAGE_ENABLE_PTHREADS)
#include <pthread.h>
#include <unistd.h>
#endif

#define SAGE_MAX_JOB_WORKERS 64u
#define SAGE_JOBS_DEFAULT_TASKS 1024u
#define SAGE_JOBS_MAX_TASKS (1u << 24)
#define SAGE_JOBS_HELP_DEPTH 32u
#define NONE UINT32_MAX

#if defined(__clang__) || defined(__GNUC__)
#define SAGE_TLS __thread
#define ATOMIC_LOAD(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define ATOMIC_STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define ATOMIC_FETCH_ADD(p, v) __atomic_fetch_add((p), (v), __ATOMIC_RELAXED)
#else
#define SAGE_TLS
#define ATOMIC_LOAD(p) (*(p))
#define ATOMIC_STORE(p, v) (*(p) = (v))
#define ATOMIC_FETCH_ADD(p, v) ((*(p) += (v)) - (v))
#endif

enum { T_FREE = 0, T_PENDING, T_READY, T_MAIN, T_RUNNING, T_DONE };
enum { K_TASK = 0, K_LEGACY, K_PLAIN };

typedef struct Task {
    SageTaskFn fn;
    SageParallelForFn legacy;
    SageResult (*plain)(void*);
    void* user;
    const char* name;
    uint64_t trace_parent;
    uint32_t gen;
    uint32_t pending;     /* Unfinished dependencies (+1 while held) */
    uint32_t succ;        /* Outgoing dependency edges, in submission order */
    uint32_t succ_tail;
    uint32_t prev, next;  /* Queue links; next doubles as the free link */
    uint32_t flags;
    int32_t result;
    int cancel;           /* Atomic: read by the running task */
    uint8_t state, priority, kind, held, released;
} Task;

typedef struct Edge {
    uint32_t task;
    uint32_t next;
} Edge;

typedef struct Queue {
    uint32_t head, tail, count;
} Queue;

typedef struct Batch {
    SageParallelForFn fn;
    void* user;
    uint32_t count, grain;
    uint32_t next_index; /* Atomic chunk cursor */
    uint32_t workers;    /* Helpers currently inside (pool lock) */
    uint64_t trace_parent;
    struct Batch* link;
} Batch;

#if defined(SAGE_ENABLE_PTHREADS)
typedef struct SageWorkerArg {
    SageJobPool* pool;
    uint32_t thread_index;
} SageWorkerArg;
#endif

struct SageJobPool {
    SageAllocator allocator;
    uint32_t worker_count;
    SageTrace* trace;
    Task* tasks;
    Edge* edges;
    uint32_t max_tasks, max_edges, background_lanes;
    uint32_t free_task, free_edge;
    uint32_t live, unfinished, edges_used, running, running_background;
    Queue ready[SAGE_TASK_PRIORITY_COUNT];
    Queue main;
    Batch* batches;
    SageJobStats stats;
    int stop;
    uint32_t sleepers;     /* workers blocked on work_cv */
    uint32_t pending_wakes; /* signalled sleepers that have not woken yet */
    uint32_t done_waiters; /* threads blocked on done_cv */
#if defined(SAGE_ENABLE_PTHREADS)
    pthread_t* threads;
    SageWorkerArg* args;
    pthread_mutex_t mutex;
    pthread_cond_t work_cv;
    pthread_cond_t done_cv;
    int sync_ready;
#endif
};

/* The pool and worker lane a thread is currently serving, for helpers. */
static SAGE_TLS SageJobPool* tls_pool;
static SAGE_TLS uint32_t tls_index;
static SAGE_TLS uint32_t tls_help_depth;

#if defined(SAGE_ENABLE_PTHREADS)
#define LOCK(p) do { if ((p)->sync_ready) pthread_mutex_lock(&(p)->mutex); } while (0)
#define UNLOCK(p) do { if ((p)->sync_ready) pthread_mutex_unlock(&(p)->mutex); } while (0)
/* All four run with the pool mutex held; the counters skip wakeups (and their
 * system calls) when nobody is blocked. A sleeper is woken only while ready
 * tasks outnumber wakeups already in flight: a woken worker drains the queues
 * before it sleeps again, so fewer wakeups never strand a ready task, and a
 * burst of tiny tasks does not wake every worker onto one contended mutex. */
static uint32_t ready_total(const SageJobPool* p) {
    uint32_t n = 0u, pri;
    for (pri = 0u; pri < SAGE_TASK_PRIORITY_COUNT; ++pri) n += p->ready[pri].count;
    return n;
}
#define SIGNAL_WORK(p)                                                                   \
    do {                                                                                 \
        if ((p)->sleepers > (p)->pending_wakes && (p)->pending_wakes < ready_total(p)) { \
            (p)->pending_wakes++;                                                        \
            pthread_cond_signal(&(p)->work_cv);                                          \
        }                                                                                \
    } while (0)
#define BROADCAST_WORK(p)                                  \
    do {                                                   \
        if ((p)->sleepers) {                               \
            (p)->pending_wakes = (p)->sleepers;            \
            pthread_cond_broadcast(&(p)->work_cv);         \
        }                                                  \
    } while (0)
#define BROADCAST_DONE(p) do { if ((p)->done_waiters) pthread_cond_broadcast(&(p)->done_cv); } while (0)
#define WAIT_DONE(p)                                         \
    do {                                                     \
        (p)->done_waiters++;                                 \
        pthread_cond_wait(&(p)->done_cv, &(p)->mutex);       \
        (p)->done_waiters--;                                 \
    } while (0)
#else
#define LOCK(p) ((void)(p))
#define UNLOCK(p) ((void)(p))
#define SIGNAL_WORK(p) ((void)(p))
#define BROADCAST_WORK(p) ((void)(p))
#define BROADCAST_DONE(p) ((void)(p))
#endif

static uint64_t now_ns(void) {
#if defined(CLOCK_MONOTONIC) && !defined(_WIN32)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    return (uint64_t)clock() * (1000000000ull / CLOCKS_PER_SEC);
#endif
}

/* ---------------------------------------------------------------- queues */

static void q_push(SageJobPool* p, Queue* q, uint32_t i) {
    Task* t = &p->tasks[i];
    t->next = NONE;
    t->prev = q->tail;
    if (q->tail != NONE) p->tasks[q->tail].next = i;
    else q->head = i;
    q->tail = i;
    q->count++;
}

static void q_unlink(SageJobPool* p, Queue* q, uint32_t i) {
    Task* t = &p->tasks[i];
    if (t->prev != NONE) p->tasks[t->prev].next = t->next;
    else q->head = t->next;
    if (t->next != NONE) p->tasks[t->next].prev = t->prev;
    else q->tail = t->prev;
    t->prev = t->next = NONE;
    q->count--;
}

static SageTaskHandle make_handle(const SageJobPool* p, uint32_t i) {
    return ((uint64_t)p->tasks[i].gen << 32) | (uint64_t)(i + 1u);
}

static uint32_t lookup(const SageJobPool* p, SageTaskHandle h) {
    uint32_t i = (uint32_t)(h & 0xFFFFFFFFu);
    if (!h || i == 0u || i > p->max_tasks) return NONE;
    i -= 1u;
    if (p->tasks[i].state == T_FREE || p->tasks[i].gen != (uint32_t)(h >> 32)) return NONE;
    return i;
}

static void free_task(SageJobPool* p, uint32_t i) {
    Task* t = &p->tasks[i];
    t->state = T_FREE;
    t->gen = t->gen + 1u ? t->gen + 1u : 1u;
    t->next = p->free_task;
    p->free_task = i;
    p->live--;
}

/* ---------------------------------------------------------- completion */

static void enqueue(SageJobPool* p, uint32_t i) {
    Task* t = &p->tasks[i];
    if (t->flags & SAGE_TASK_MAIN_THREAD) {
        t->state = T_MAIN;
        q_push(p, &p->main, i);
    } else {
        t->state = T_READY;
        q_push(p, &p->ready[t->priority], i);
        SIGNAL_WORK(p);
    }
}

/*
 * Completes task i and everything its completion cancels, iteratively so
 * long chains cannot overflow the stack. Dependents that become runnable
 * are queued; cancelled ones finish here without running.
 */
static void finalize(SageJobPool* p, uint32_t first, SageResult first_result, int ran) {
    uint32_t stack = NONE; /* Tasks to finish as cancelled, linked by next */
    uint32_t i = first;
    SageResult result = first_result;
    for (;;) {
        Task* t = &p->tasks[i];
        uint32_t e = t->succ;
        t->state = T_DONE;
        t->result = result;
        p->unfinished--;
        if (ran) {
            if (result == SAGE_OK) p->stats.completed++;
            else p->stats.failed++;
        } else {
            p->stats.cancelled++;
        }
        while (e != NONE) {
            Edge* edge = &p->edges[e];
            uint32_t next_edge = edge->next;
            Task* s = &p->tasks[edge->task];
            if (result != SAGE_OK && !(s->flags & SAGE_TASK_ALWAYS_RUN))
                ATOMIC_STORE(&s->cancel, 1);
            if (--s->pending == 0u) {
                if (ATOMIC_LOAD(&s->cancel)) {
                    s->next = stack;
                    stack = edge->task;
                } else {
                    enqueue(p, edge->task);
                }
            }
            edge->next = p->free_edge;
            p->free_edge = e;
            p->edges_used--;
            e = next_edge;
        }
        t->succ = t->succ_tail = NONE;
        if (t->released || (t->flags & SAGE_TASK_DETACHED)) free_task(p, i);
        if (stack == NONE) break;
        i = stack;
        stack = p->tasks[i].next;
        result = SAGE_ERR_CANCELLED;
        ran = 0;
    }
    BROADCAST_DONE(p);
}

static void make_runnable(SageJobPool* p, uint32_t i) {
    if (ATOMIC_LOAD(&p->tasks[i].cancel)) finalize(p, i, SAGE_ERR_CANCELLED, 0);
    else enqueue(p, i);
}

static uint32_t pop_ready(SageJobPool* p) {
    uint32_t pri;
    for (pri = 0u; pri < SAGE_TASK_PRIORITY_COUNT; ++pri) {
        Queue* q = &p->ready[pri];
        uint32_t i;
        if (q->head == NONE) continue;
        if (pri == SAGE_TASK_PRIORITY_BACKGROUND && p->running_background >= p->background_lanes)
            continue;
        i = q->head;
        q_unlink(p, q, i);
        return i;
    }
    return NONE;
}

/* Called and returns with the pool lock held. */
static void run_task(SageJobPool* p, uint32_t i, uint32_t thread_index) {
    Task* t = &p->tasks[i];
    int background = t->priority == SAGE_TASK_PRIORITY_BACKGROUND;
    SageTaskContext ctx;
    SageResult result = SAGE_OK;
    SageJobPool* saved_pool = tls_pool;
    uint32_t saved_index = tls_index;
    SageTraceScope scope;

    t->state = T_RUNNING;
    p->running++;
    if (background) p->running_background++;
    ctx.pool = p;
    ctx.handle = make_handle(p, i);
    ctx.thread_index = thread_index;
    ctx.priority = t->priority;
    UNLOCK(p);

    tls_pool = p;
    tls_index = thread_index;
    scope = sage_trace_begin(p->trace, SAGE_TRACE_JOB, t->name ? t->name : "job.task",
                             t->trace_parent);
    if (t->kind == K_TASK) result = t->fn(&ctx, t->user);
    else if (t->kind == K_LEGACY) t->legacy(0u, 1u, thread_index, t->user);
    else result = t->plain(t->user);
    (void)sage_trace_end(&scope, result);
    tls_pool = saved_pool;
    tls_index = saved_index;

    LOCK(p);
    p->running--;
    if (background) {
        p->running_background--;
        if (p->ready[SAGE_TASK_PRIORITY_BACKGROUND].head != NONE) SIGNAL_WORK(p);
    }
    finalize(p, i, result, 1);
}

static uint32_t thread_lane(const SageJobPool* p) {
    return tls_pool == p ? tls_index : 0u;
}

/* Zero-worker pools run ready work on the submitting thread. */
static void drain_inline(SageJobPool* p) {
    uint32_t i;
    if (p->worker_count) return;
    while ((i = pop_ready(p)) != NONE) run_task(p, i, thread_lane(p));
}

/* --------------------------------------------------------------- batches */

static void drain_batch(SageJobPool* p, Batch* b, uint32_t thread_index) {
    for (;;) {
        uint32_t begin = ATOMIC_FETCH_ADD(&b->next_index, b->grain);
        uint32_t end;
        SageTraceScope scope;
        if (begin >= b->count) break;
        end = (b->count - begin > b->grain) ? begin + b->grain : b->count;
        scope = sage_trace_begin(p->trace, SAGE_TRACE_JOB, "job.chunk", b->trace_parent);
        b->fn(begin, end, thread_index, b->user);
        (void)sage_trace_end(&scope, SAGE_OK);
    }
}

#if defined(SAGE_ENABLE_PTHREADS)
static Batch* open_batch(SageJobPool* p) {
    Batch* b;
    for (b = p->batches; b; b = b->link)
        if (ATOMIC_LOAD(&b->next_index) < b->count) return b;
    return NULL;
}

static void* worker_main(void* raw_arg) {
    SageWorkerArg* arg = (SageWorkerArg*)raw_arg;
    SageJobPool* p = arg->pool;
    tls_pool = p;
    tls_index = arg->thread_index;
    LOCK(p);
    for (;;) {
        Batch* b = open_batch(p);
        uint32_t i;
        if (b) {
            b->workers++;
            UNLOCK(p);
            drain_batch(p, b, arg->thread_index);
            LOCK(p);
            if (--b->workers == 0u) BROADCAST_DONE(p);
            continue;
        }
        i = pop_ready(p);
        if (i != NONE) {
            run_task(p, i, arg->thread_index);
            continue;
        }
        if (p->stop) break;
        p->sleepers++;
        pthread_cond_wait(&p->work_cv, &p->mutex);
        p->sleepers--;
        if (p->pending_wakes) p->pending_wakes--;
    }
    UNLOCK(p);
    return NULL;
}
#endif /* SAGE_ENABLE_PTHREADS */

/* ------------------------------------------------------------ lifecycle */

uint32_t sage_jobs_recommended_workers(void) {
#if defined(SAGE_ENABLE_PTHREADS)
    long online = -1;
#ifdef _SC_NPROCESSORS_ONLN
    online = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (online <= 1) return 3u; /* Sensible fallback when sysconf is unimplemented (-1). */
    if (online > 16) online = 16;
    return (uint32_t)(online - 1);
#else
    return 0u;
#endif
}

SageJobPoolConfigEx sage_jobs_config_default(void) {
    SageJobPoolConfigEx c;
    memset(&c, 0, sizeof(c));
    c.struct_size = (uint32_t)sizeof(c);
    c.worker_count = sage_jobs_recommended_workers();
    return c;
}

SageJobPool* sage_jobs_create_ex(const SageJobPoolConfigEx* in) {
    SageJobPoolConfigEx c = sage_jobs_config_default();
    SageJobPool* p;
    uint32_t i, requested;

    if (in) {
        if (in->struct_size < sizeof(SageJobPoolConfigEx)) return NULL;
        c = *in;
    }
    requested = c.worker_count;
    if (requested > SAGE_MAX_JOB_WORKERS) return NULL;
    if (!c.max_tasks) c.max_tasks = SAGE_JOBS_DEFAULT_TASKS;
    if (c.max_tasks > SAGE_JOBS_MAX_TASKS) return NULL;
    if (!c.max_dependencies) c.max_dependencies = 4u * c.max_tasks;
    if (c.max_dependencies > 4u * SAGE_JOBS_MAX_TASKS) return NULL;

    {
        SageAllocator a = (c.allocator && c.allocator->alloc && c.allocator->realloc &&
                           c.allocator->free) ? *c.allocator : sage_allocator_default();
        p = (SageJobPool*)sage_calloc(&a, 1u, sizeof(*p));
        if (!p) return NULL;
        p->allocator = a;
    }
    p->max_tasks = c.max_tasks;
    p->max_edges = c.max_dependencies;
    p->tasks = (Task*)sage_calloc(&p->allocator, p->max_tasks, sizeof(Task));
    p->edges = (Edge*)sage_calloc(&p->allocator, p->max_edges, sizeof(Edge));
    if (!p->tasks || !p->edges) {
        sage_free(&p->allocator, p->tasks);
        sage_free(&p->allocator, p->edges);
        sage_free(&p->allocator, p);
        return NULL;
    }
    for (i = 0u; i < p->max_tasks; ++i) {
        p->tasks[i].gen = 1u;
        p->tasks[i].succ = NONE;
        p->tasks[i].succ_tail = NONE;
        p->tasks[i].prev = NONE;
        p->tasks[i].next = i + 1u < p->max_tasks ? i + 1u : NONE;
    }
    for (i = 0u; i < p->max_edges; ++i) p->edges[i].next = i + 1u < p->max_edges ? i + 1u : NONE;
    p->free_task = 0u;
    p->free_edge = 0u;
    for (i = 0u; i < SAGE_TASK_PRIORITY_COUNT; ++i) p->ready[i].head = p->ready[i].tail = NONE;
    p->main.head = p->main.tail = NONE;
    p->stats.struct_size = (uint32_t)sizeof(SageJobStats);

#if defined(SAGE_ENABLE_PTHREADS)
    if (pthread_mutex_init(&p->mutex, NULL) == 0) {
        if (pthread_cond_init(&p->work_cv, NULL) == 0) {
            if (pthread_cond_init(&p->done_cv, NULL) == 0) p->sync_ready = 1;
            else pthread_cond_destroy(&p->work_cv);
        }
        if (!p->sync_ready) pthread_mutex_destroy(&p->mutex);
    }
    if (requested > 0u && p->sync_ready) {
        p->threads = (pthread_t*)calloc((size_t)requested, sizeof(*p->threads));
        p->args = (SageWorkerArg*)calloc((size_t)requested, sizeof(*p->args));
        if (p->threads && p->args) {
            for (i = 0; i < requested; ++i) {
                p->args[i].pool = p;
                p->args[i].thread_index = i + 1u;
                if (pthread_create(&p->threads[i], NULL, worker_main, &p->args[i]) != 0) break;
                p->worker_count++;
            }
        }
        if (p->worker_count == 0u) {
            free(p->threads);
            free(p->args);
            p->threads = NULL;
            p->args = NULL;
        }
    }
#else
    (void)requested;
#endif
    p->background_lanes = c.background_lanes ? c.background_lanes
                          : (p->worker_count > 1u ? p->worker_count - 1u : 1u);
    p->stats.worker_count = p->worker_count;
    p->stats.max_tasks = p->max_tasks;
    p->stats.max_dependencies = p->max_edges;
    return p;
}

SageJobPool* sage_jobs_create(const SageJobPoolConfig* config) {
    SageJobPoolConfigEx c = sage_jobs_config_default();
    if (config) c.worker_count = config->worker_count;
    return sage_jobs_create_ex(&c);
}

void sage_jobs_destroy(SageJobPool* p) {
    if (!p) return;
    (void)sage_jobs_quiesce(p, SAGE_JOBS_QUIESCE_CANCEL);
#if defined(SAGE_ENABLE_PTHREADS)
    if (p->worker_count > 0u) {
        uint32_t i;
        LOCK(p);
        p->stop = 1;
        BROADCAST_WORK(p);
        UNLOCK(p);
        for (i = 0; i < p->worker_count; ++i) pthread_join(p->threads[i], NULL);
        free(p->threads);
        free(p->args);
    }
    if (p->sync_ready) {
        pthread_cond_destroy(&p->done_cv);
        pthread_cond_destroy(&p->work_cv);
        pthread_mutex_destroy(&p->mutex);
    }
#endif
    {
        SageAllocator a = p->allocator;
        sage_free(&a, p->tasks);
        sage_free(&a, p->edges);
        sage_free(&a, p);
    }
}

uint32_t sage_jobs_worker_count(const SageJobPool* pool) {
    return pool ? pool->worker_count : 0u;
}

/* ---------------------------------------------------------- parallel_for */

SageResult sage_jobs_parallel_for(SageJobPool* pool,
                                  uint32_t item_count,
                                  uint32_t grain_size,
                                  SageParallelForFn function,
                                  void* user_data) {
    if (!function) return SAGE_ERR_ARGUMENT;
    if (item_count == 0u) return SAGE_OK;
    if (grain_size == 0u) grain_size = 1u;

    /* Single-chunk or pool-less fast path runs inline without touching locks. */
    if (!pool || pool->worker_count == 0u || item_count <= grain_size) {
        uint32_t begin = 0u;
        uint32_t lane = pool ? thread_lane(pool) : 0u;
        while (begin < item_count) {
            uint32_t end = (item_count - begin > grain_size) ? (begin + grain_size) : item_count;
            SageTraceScope scope = sage_trace_begin(pool ? pool->trace : NULL, SAGE_TRACE_JOB,
                                                    "job.inline", 0);
            function(begin, end, lane, user_data);
            (void)sage_trace_end(&scope, SAGE_OK);
            begin = end;
        }
        return SAGE_OK;
    }

#if defined(SAGE_ENABLE_PTHREADS)
    {
        Batch b;
        Batch** link;
        memset(&b, 0, sizeof(b));
        b.fn = function;
        b.user = user_data;
        b.count = item_count;
        b.grain = grain_size;
        LOCK(pool);
        b.trace_parent = sage_trace_parent(pool->trace);
        b.link = pool->batches;
        pool->batches = &b;
        pool->stats.parallel_for_batches++;
        pool->stats.parallel_for_chunks += (item_count + grain_size - 1u) / grain_size;
        BROADCAST_WORK(pool);
        UNLOCK(pool);

        drain_batch(pool, &b, thread_lane(pool));

        LOCK(pool);
        for (link = &pool->batches; *link; link = &(*link)->link) {
            if (*link == &b) {
                *link = b.link;
                break;
            }
        }
        while (b.workers > 0u) WAIT_DONE(pool);
        UNLOCK(pool);
    }
#endif
    return SAGE_OK;
}

/* ----------------------------------------------------------------- tasks */

static SageResult submit_internal(SageJobPool* p, const SageTaskDesc* d, int kind,
                                  SageParallelForFn legacy, SageResult (*plain)(void*),
                                  SageTaskHandle* out) {
    uint32_t i, k, edges_needed = 0u;
    int dep_failed = 0;
    Task* t;

    if (d->priority >= SAGE_TASK_PRIORITY_COUNT) return SAGE_ERR_ARGUMENT;
    if (d->dependency_count && !d->dependencies) return SAGE_ERR_ARGUMENT;
    if (!out && !(d->flags & SAGE_TASK_DETACHED)) return SAGE_ERR_ARGUMENT;

    LOCK(p);
    for (k = 0u; k < d->dependency_count; ++k) {
        uint32_t j = lookup(p, d->dependencies[k]);
        if (j == NONE) continue;
        if (p->tasks[j].state == T_DONE) {
            if (p->tasks[j].result != SAGE_OK) dep_failed = 1;
        } else {
            edges_needed++;
        }
    }
    if (p->free_task == NONE || p->max_edges - p->edges_used < edges_needed) {
        p->stats.rejected++;
        UNLOCK(p);
        return SAGE_ERR_LIMIT;
    }
    i = p->free_task;
    t = &p->tasks[i];
    p->free_task = t->next;
    p->live++;
    p->unfinished++;
    p->stats.submitted++;
    if (p->live > p->stats.peak_live_tasks) p->stats.peak_live_tasks = p->live;

    t->fn = d->function;
    t->legacy = legacy;
    t->plain = plain;
    t->user = d->user_data;
    t->name = d->name;
    t->trace_parent = sage_trace_parent(p->trace);
    t->kind = (uint8_t)kind;
    t->priority = (uint8_t)d->priority;
    t->flags = d->flags;
    t->result = SAGE_OK;
    t->released = 0u;
    t->held = (d->flags & SAGE_TASK_HELD) ? 1u : 0u;
    t->cancel = (dep_failed && !(d->flags & SAGE_TASK_ALWAYS_RUN)) ? 1 : 0;
    t->succ = t->succ_tail = NONE;
    t->prev = t->next = NONE;
    t->pending = t->held;
    t->state = T_PENDING;

    for (k = 0u; k < d->dependency_count; ++k) {
        uint32_t j = lookup(p, d->dependencies[k]);
        uint32_t e;
        if (j == NONE || p->tasks[j].state == T_DONE) continue;
        e = p->free_edge;
        p->free_edge = p->edges[e].next;
        p->edges_used++;
        p->edges[e].task = i;
        p->edges[e].next = NONE;
        if (p->tasks[j].succ_tail == NONE) p->tasks[j].succ = e;
        else p->edges[p->tasks[j].succ_tail].next = e;
        p->tasks[j].succ_tail = e;
        t->pending++;
    }
    if (p->edges_used > p->stats.peak_dependencies) p->stats.peak_dependencies = p->edges_used;

    if (out) *out = (d->flags & SAGE_TASK_DETACHED) ? SAGE_TASK_NULL : make_handle(p, i);
    if (t->pending == 0u) make_runnable(p, i);
    drain_inline(p);
    UNLOCK(p);
    return SAGE_OK;
}

SageResult sage_jobs_submit(SageJobPool* pool, const SageTaskDesc* desc, SageTaskHandle* out) {
    if (!pool || !desc || !desc->function || desc->struct_size < sizeof(SageTaskDesc))
        return SAGE_ERR_ARGUMENT;
    return submit_internal(pool, desc, K_TASK, NULL, NULL, out);
}

static void cancel_locked(SageJobPool* p, uint32_t i) {
    Task* t = &p->tasks[i];
    ATOMIC_STORE(&t->cancel, 1);
    if (t->state == T_READY) {
        q_unlink(p, &p->ready[t->priority], i);
        finalize(p, i, SAGE_ERR_CANCELLED, 0);
    } else if (t->state == T_MAIN) {
        q_unlink(p, &p->main, i);
        finalize(p, i, SAGE_ERR_CANCELLED, 0);
    } else if (t->state == T_PENDING && t->held) {
        t->held = 0u;
        if (--t->pending == 0u) finalize(p, i, SAGE_ERR_CANCELLED, 0);
    }
}

SageResult sage_jobs_task_cancel(SageJobPool* p, SageTaskHandle h) {
    uint32_t i;
    if (!p) return SAGE_ERR_ARGUMENT;
    LOCK(p);
    i = lookup(p, h);
    if (i == NONE) {
        UNLOCK(p);
        return SAGE_ERR_NOT_FOUND;
    }
    cancel_locked(p, i);
    UNLOCK(p);
    return SAGE_OK;
}

SageResult sage_jobs_task_release_hold(SageJobPool* p, SageTaskHandle h) {
    uint32_t i;
    SageResult r = SAGE_OK;
    if (!p) return SAGE_ERR_ARGUMENT;
    LOCK(p);
    i = lookup(p, h);
    if (i == NONE) r = SAGE_ERR_NOT_FOUND;
    else if (p->tasks[i].state != T_PENDING || !p->tasks[i].held) r = SAGE_ERR_ARGUMENT;
    else {
        p->tasks[i].held = 0u;
        if (--p->tasks[i].pending == 0u) make_runnable(p, i);
        drain_inline(p);
    }
    UNLOCK(p);
    return r;
}

int sage_jobs_task_cancelled(const SageTaskContext* ctx) {
    uint32_t i;
    if (!ctx || !ctx->pool || !ctx->handle) return 0;
    i = (uint32_t)(ctx->handle & 0xFFFFFFFFu) - 1u;
    if (i >= ctx->pool->max_tasks) return 0;
    return ATOMIC_LOAD(&ctx->pool->tasks[i].cancel) != 0;
}

static SageResult complete(SageJobPool* p, SageTaskHandle h, int wait, SageResult* out) {
    uint32_t i;
    if (!p || !h) return SAGE_ERR_ARGUMENT;
    LOCK(p);
    i = lookup(p, h);
    if (i == NONE || p->tasks[i].released) {
        UNLOCK(p);
        return SAGE_ERR_NOT_FOUND;
    }
    for (;;) {
        uint32_t j;
        if (p->tasks[i].state == T_DONE) {
            if (out) *out = (SageResult)p->tasks[i].result;
            free_task(p, i);
            UNLOCK(p);
            return SAGE_OK;
        }
        if (!wait) break;
        /* Run the target itself when it is queued; otherwise help with other
         * ready work, up to a bounded nesting depth on this thread. */
        if (p->tasks[i].state == T_READY) {
            q_unlink(p, &p->ready[p->tasks[i].priority], i);
            j = i;
        } else {
            j = tls_help_depth < SAGE_JOBS_HELP_DEPTH ? pop_ready(p) : NONE;
        }
        if (j != NONE) {
            tls_help_depth++;
            run_task(p, j, thread_lane(p));
            tls_help_depth--;
            continue;
        }
        if (!p->worker_count) break; /* Needs a hold release or main pump */
#if defined(SAGE_ENABLE_PTHREADS)
        WAIT_DONE(p);
#endif
    }
    UNLOCK(p);
    return SAGE_ERR_BUSY;
}

SageResult sage_jobs_task_poll(SageJobPool* p, SageTaskHandle h, SageResult* out) {
    return complete(p, h, 0, out);
}

SageResult sage_jobs_task_wait(SageJobPool* p, SageTaskHandle h, SageResult* out) {
    return complete(p, h, 1, out);
}

SageResult sage_jobs_task_release(SageJobPool* p, SageTaskHandle h) {
    uint32_t i;
    if (!p) return SAGE_ERR_ARGUMENT;
    LOCK(p);
    i = lookup(p, h);
    if (i == NONE || p->tasks[i].released) {
        UNLOCK(p);
        return SAGE_ERR_NOT_FOUND;
    }
    if (p->tasks[i].state == T_DONE) free_task(p, i);
    else p->tasks[i].released = 1u;
    UNLOCK(p);
    return SAGE_OK;
}

SageResult sage_jobs_pump_main(SageJobPool* p, uint64_t budget_ns, uint32_t max_tasks,
                               uint32_t* out_ran) {
    uint64_t start;
    uint32_t ran = 0u;
    if (!p) return SAGE_ERR_ARGUMENT;
    start = budget_ns ? now_ns() : 0u;
    LOCK(p);
    while (p->main.head != NONE && (!max_tasks || ran < max_tasks)) {
        uint32_t i = p->main.head;
        q_unlink(p, &p->main, i);
        run_task(p, i, 0u);
        ran++;
        drain_inline(p);
        if (budget_ns && now_ns() - start >= budget_ns) break;
    }
    UNLOCK(p);
    if (out_ran) *out_ran = ran;
    return SAGE_OK;
}

SageResult sage_jobs_quiesce(SageJobPool* p, uint32_t flags) {
    if (!p) return SAGE_ERR_ARGUMENT;
    LOCK(p);
    if (flags & SAGE_JOBS_QUIESCE_CANCEL) {
        uint32_t i;
        for (i = 0u; i < p->max_tasks; ++i) {
            uint8_t s = p->tasks[i].state;
            if (s == T_PENDING || s == T_READY || s == T_MAIN) cancel_locked(p, i);
            else if (s == T_RUNNING) ATOMIC_STORE(&p->tasks[i].cancel, 1);
        }
    }
    while (p->unfinished) {
        uint32_t i = pop_ready(p);
        if (i != NONE) {
            run_task(p, i, thread_lane(p));
            continue;
        }
        if (p->main.head != NONE) {
            i = p->main.head;
            q_unlink(p, &p->main, i);
            run_task(p, i, 0u);
            continue;
        }
        if (!p->worker_count) {
            UNLOCK(p);
            return SAGE_ERR_BUSY;
        }
#if defined(SAGE_ENABLE_PTHREADS)
        WAIT_DONE(p);
#endif
    }
    UNLOCK(p);
    return SAGE_OK;
}

SageResult sage_jobs_get_stats(const SageJobPool* cp, SageJobStats* out) {
    SageJobPool* p = (SageJobPool*)cp;
    uint32_t size, pri;
    if (!p || !out || out->struct_size < sizeof(uint32_t) * 2u) return SAGE_ERR_ARGUMENT;
    size = out->struct_size < sizeof(SageJobStats) ? out->struct_size : (uint32_t)sizeof(SageJobStats);
    LOCK(p);
    p->stats.live_tasks = p->live;
    p->stats.ready_tasks = 0u;
    for (pri = 0u; pri < SAGE_TASK_PRIORITY_COUNT; ++pri) p->stats.ready_tasks += p->ready[pri].count;
    p->stats.main_tasks = p->main.count;
    p->stats.running_tasks = p->running;
    memcpy(out, &p->stats, size);
    UNLOCK(p);
    out->struct_size = size;
    return SAGE_OK;
}

/* ---------------------------------------------------------------- legacy */

SageResult sage_jobs_dispatch(SageJobPool* pool, SageParallelForFn fn, void* data, uint64_t* token) {
    SageTaskDesc d;
    SageTaskHandle h = SAGE_TASK_NULL;
    SageResult r;
    if (!pool || !fn || !token) return SAGE_ERR_ARGUMENT;
    memset(&d, 0, sizeof(d));
    d.struct_size = (uint32_t)sizeof(d);
    d.priority = SAGE_TASK_PRIORITY_NORMAL;
    d.user_data = data;
    d.name = pool->worker_count ? "job.async" : "job.async.inline";
    r = submit_internal(pool, &d, K_LEGACY, fn, NULL, &h);
    if (r == SAGE_ERR_LIMIT) return SAGE_ERR_BUSY;
    if (r == SAGE_OK) *token = h;
    return r;
}

SageResult sage_jobs_poll(SageJobPool* pool, uint64_t token) {
    return complete(pool, token, 0, NULL);
}

SageResult sage_jobs_wait(SageJobPool* pool, uint64_t token) {
    return complete(pool, token, 1, NULL);
}

/* ------------------------------------------------------------ ECS binding */

static SageResult ecs_submit(void* ctx, SageResult (*fn)(void*), void* arg,
                             const uint64_t* deps, uint32_t dep_count, uint64_t* out) {
    SageTaskDesc d;
    memset(&d, 0, sizeof(d));
    d.struct_size = (uint32_t)sizeof(d);
    d.priority = SAGE_TASK_PRIORITY_HIGH;
    d.dependency_count = dep_count;
    d.dependencies = deps;
    d.user_data = arg;
    d.name = "ecs.system";
    return submit_internal((SageJobPool*)ctx, &d, K_PLAIN, NULL, fn, out);
}

static SageResult ecs_wait(void* ctx, uint64_t h, SageResult* out) {
    return complete((SageJobPool*)ctx, h, 1, out);
}

SageResult sage_jobs_bind_world(SageJobPool* pool, SageWorld* world) {
    SageEcsScheduler s;
    if (!world) return SAGE_ERR_ARGUMENT;
    if (!pool) return sage_ecs_world_set_scheduler(world, NULL);
    memset(&s, 0, sizeof(s));
    s.struct_size = (uint32_t)sizeof(s);
    s.concurrency = pool->worker_count + 1u;
    s.context = pool;
    s.submit = ecs_submit;
    s.wait = ecs_wait;
    return sage_ecs_world_set_scheduler(world, &s);
}

SageResult sage_jobs_set_trace(SageJobPool* pool, SageTrace* trace) {
    if (!pool) return SAGE_ERR_ARGUMENT;
    if (trace && pool->worker_count && !sage_trace_thread_safe(trace)) return SAGE_ERR_UNSUPPORTED;
    LOCK(pool);
    if (pool->unfinished || pool->batches) {
        UNLOCK(pool);
        return SAGE_ERR_BUSY;
    }
    pool->trace = trace;
    UNLOCK(pool);
    return SAGE_OK;
}
