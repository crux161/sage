#if defined(SAGE_ENABLE_PTHREADS) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "sage/sage_jobs.h"
#include "sage/sage_trace.h"

#include <stdlib.h>
#include <string.h>

#if defined(SAGE_ENABLE_PTHREADS)
#include <pthread.h>
#include <unistd.h>
#endif

#define SAGE_MAX_JOB_WORKERS 64u

#if defined(SAGE_ENABLE_PTHREADS)
typedef struct SageWorkerArg {
    SageJobPool* pool;
    uint32_t thread_index;
} SageWorkerArg;
#endif

struct SageJobPool {
    uint32_t worker_count;
    SageTrace *trace;
    uint64_t trace_parent;
    uint64_t generation, completed_async;
#if defined(SAGE_ENABLE_PTHREADS)
    pthread_t* threads;
    SageWorkerArg* args;
    pthread_mutex_t mutex;
    pthread_cond_t work_cv;
    pthread_cond_t done_cv;
    int busy;
    int stop;
    int async;
    uint32_t active_workers;

    SageParallelForFn fn;
    void* user_data;
    uint32_t item_count;
    uint32_t grain_size;
    uint32_t next_index;
#endif
};

#if defined(SAGE_ENABLE_PTHREADS)
static uint32_t claim_batch(SageJobPool* pool, uint32_t* out_end) {
    uint32_t begin;
    uint32_t grain = pool->grain_size;
    uint32_t total = pool->item_count;
    uint32_t end;

#if defined(__clang__) || defined(__GNUC__)
    begin = __atomic_fetch_add(&pool->next_index, grain, __ATOMIC_RELAXED);
#else
    pthread_mutex_lock(&pool->mutex);
    begin = pool->next_index;
    if (begin < total) {
        pool->next_index = (total - begin > grain) ? (begin + grain) : total;
    }
    pthread_mutex_unlock(&pool->mutex);
#endif

    if (begin >= total) return total;
    end = (total - begin > grain) ? (begin + grain) : total;
    *out_end = end;
    return begin;
}

static void drain_batches(SageJobPool* pool, uint32_t thread_index) {
    for (;;) {
        uint32_t end = 0;
        uint32_t begin = claim_batch(pool, &end);
        if (begin >= pool->item_count) break;
        SageTraceScope scope=sage_trace_begin(pool->trace,SAGE_TRACE_JOB,"job.chunk",pool->trace_parent);
        pool->fn(begin, end, thread_index, pool->user_data);
        (void)sage_trace_end(&scope,SAGE_OK);
    }
}

static void* worker_main(void* raw_arg) {
    SageWorkerArg* arg = (SageWorkerArg*)raw_arg;
    SageJobPool* pool = arg->pool;
    uint64_t seen_generation = 0;

    pthread_mutex_lock(&pool->mutex);
    for (;;) {
        while (!pool->stop && pool->generation == seen_generation) {
            pthread_cond_wait(&pool->work_cv, &pool->mutex);
        }
        if (pool->stop) {
            pthread_mutex_unlock(&pool->mutex);
            return NULL;
        }
        seen_generation = pool->generation;
        pthread_mutex_unlock(&pool->mutex);

        drain_batches(pool, arg->thread_index);

        pthread_mutex_lock(&pool->mutex);
        if (--pool->active_workers == 0u) {
            pthread_cond_signal(&pool->done_cv);
        }
    }
}
#endif /* SAGE_ENABLE_PTHREADS */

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

SageJobPool* sage_jobs_create(const SageJobPoolConfig* config) {
    uint32_t requested = config ? config->worker_count : sage_jobs_recommended_workers();
    SageJobPool* pool;

    if (requested > SAGE_MAX_JOB_WORKERS) return NULL;
    pool = (SageJobPool*)calloc(1, sizeof(*pool));
    if (!pool) return NULL;

#if defined(SAGE_ENABLE_PTHREADS)
    if (requested > 0u) {
        uint32_t i;
        if (pthread_mutex_init(&pool->mutex, NULL) != 0) {
            free(pool);
            return NULL;
        }
        if (pthread_cond_init(&pool->work_cv, NULL) != 0) {
            pthread_mutex_destroy(&pool->mutex);
            free(pool);
            return NULL;
        }
        if (pthread_cond_init(&pool->done_cv, NULL) != 0) {
            pthread_cond_destroy(&pool->work_cv);
            pthread_mutex_destroy(&pool->mutex);
            free(pool);
            return NULL;
        }

        pool->threads = (pthread_t*)calloc((size_t)requested, sizeof(*pool->threads));
        pool->args = (SageWorkerArg*)calloc((size_t)requested, sizeof(*pool->args));
        if (!pool->threads || !pool->args) {
            free(pool->threads);
            free(pool->args);
            pthread_cond_destroy(&pool->done_cv);
            pthread_cond_destroy(&pool->work_cv);
            pthread_mutex_destroy(&pool->mutex);
            free(pool);
            return NULL;
        }

        for (i = 0; i < requested; ++i) {
            pool->args[i].pool = pool;
            pool->args[i].thread_index = i + 1u;
            if (pthread_create(&pool->threads[i], NULL, worker_main, &pool->args[i]) != 0) {
                break;
            }
            pool->worker_count++;
        }
        if (pool->worker_count == 0u) {
            free(pool->threads);
            free(pool->args);
            pool->threads = NULL;
            pool->args = NULL;
            pthread_cond_destroy(&pool->done_cv);
            pthread_cond_destroy(&pool->work_cv);
            pthread_mutex_destroy(&pool->mutex);
        }
    }
#else
    (void)requested;
#endif
    return pool;
}

void sage_jobs_destroy(SageJobPool* pool) {
    if (!pool) return;
#if defined(SAGE_ENABLE_PTHREADS)
    if (pool->worker_count > 0u) {
        uint32_t i;
        pthread_mutex_lock(&pool->mutex);
        pool->stop = 1;
        pthread_cond_broadcast(&pool->work_cv);
        pthread_mutex_unlock(&pool->mutex);

        for (i = 0; i < pool->worker_count; ++i) {
            pthread_join(pool->threads[i], NULL);
        }
        free(pool->threads);
        free(pool->args);
        pthread_cond_destroy(&pool->done_cv);
        pthread_cond_destroy(&pool->work_cv);
        pthread_mutex_destroy(&pool->mutex);
    }
#endif
    free(pool);
}

uint32_t sage_jobs_worker_count(const SageJobPool* pool) {
    return pool ? pool->worker_count : 0u;
}

SageResult sage_jobs_parallel_for(SageJobPool* pool,
                                  uint32_t item_count,
                                  uint32_t grain_size,
                                  SageParallelForFn function,
                                  void* user_data) {
    if (!function) return SAGE_ERR_ARGUMENT;
    if (item_count == 0u) return SAGE_OK;
    if (grain_size == 0u) grain_size = 1u;

    /* Single-batch or pool-less fast path runs inline without touching locks. */
    if (!pool || pool->worker_count == 0u || item_count <= grain_size) {
        uint32_t begin = 0u;
        while (begin < item_count) {
            uint32_t end = (item_count - begin > grain_size)
                               ? (begin + grain_size)
                               : item_count;
            SageTraceScope scope=sage_trace_begin(pool?pool->trace:NULL,SAGE_TRACE_JOB,"job.inline",0);
            function(begin, end, 0u, user_data);
            (void)sage_trace_end(&scope,SAGE_OK);
            begin = end;
        }
        return SAGE_OK;
    }

#if defined(SAGE_ENABLE_PTHREADS)
    pthread_mutex_lock(&pool->mutex);
    if (pool->busy) {
        pthread_mutex_unlock(&pool->mutex);
        return SAGE_ERR_BUSY;
    }
    pool->busy = 1;
    pool->trace_parent=sage_trace_parent(pool->trace);
    pool->fn = function;
    pool->user_data = user_data;
    pool->item_count = item_count;
    pool->grain_size = grain_size;
    pool->next_index = 0u;
    pool->active_workers = pool->worker_count;
    pool->generation++;
    pthread_cond_broadcast(&pool->work_cv);
    pthread_mutex_unlock(&pool->mutex);

    drain_batches(pool, 0u);

    pthread_mutex_lock(&pool->mutex);
    while (pool->active_workers > 0u) {
        pthread_cond_wait(&pool->done_cv, &pool->mutex);
    }
    pool->fn = NULL;
    pool->user_data = NULL;
    pool->busy = 0;
    pthread_mutex_unlock(&pool->mutex);
    return SAGE_OK;
#else
    return SAGE_OK;
#endif
}

SageResult sage_jobs_dispatch(SageJobPool* pool,SageParallelForFn fn,void* data,uint64_t* token) {
    if(!pool||!fn||!token)return SAGE_ERR_ARGUMENT;
#if defined(SAGE_ENABLE_PTHREADS)
    if(pool->worker_count){
        pthread_mutex_lock(&pool->mutex);
        if(pool->busy){pthread_mutex_unlock(&pool->mutex);return SAGE_ERR_BUSY;}
        pool->busy=1;pool->async=1;pool->trace_parent=sage_trace_parent(pool->trace);pool->fn=fn;pool->user_data=data;pool->item_count=1;pool->grain_size=1;pool->next_index=0;pool->active_workers=pool->worker_count;
        *token=++pool->generation;pthread_cond_broadcast(&pool->work_cv);pthread_mutex_unlock(&pool->mutex);return SAGE_OK;
    }
#endif
    *token=++pool->generation;SageTraceScope scope=sage_trace_begin(pool->trace,SAGE_TRACE_JOB,"job.async.inline",0);fn(0,1,0,data);sage_trace_end(&scope,SAGE_OK);pool->completed_async=*token;return SAGE_OK;
}
static SageResult async_complete(SageJobPool* pool,uint64_t token,int wait){
    if(!pool||!token)return SAGE_ERR_ARGUMENT;
#if defined(SAGE_ENABLE_PTHREADS)
    if(pool->worker_count){
        pthread_mutex_lock(&pool->mutex);
        if(token==pool->completed_async){pthread_mutex_unlock(&pool->mutex);return SAGE_OK;}
        if(token!=pool->generation||!pool->async){pthread_mutex_unlock(&pool->mutex);return SAGE_ERR_NOT_FOUND;}
        if(wait){while(pool->active_workers)pthread_cond_wait(&pool->done_cv,&pool->mutex);}
        if(pool->active_workers){pthread_mutex_unlock(&pool->mutex);return SAGE_ERR_BUSY;}
        pool->fn=NULL;pool->user_data=NULL;pool->async=0;pool->busy=0;pool->completed_async=token;
        pthread_mutex_unlock(&pool->mutex);return SAGE_OK;
    }
#else
    (void)wait;
#endif
    return token==pool->completed_async?SAGE_OK:SAGE_ERR_NOT_FOUND;
}
SageResult sage_jobs_poll(SageJobPool* pool,uint64_t token){return async_complete(pool,token,0);}
SageResult sage_jobs_wait(SageJobPool* pool,uint64_t token){return async_complete(pool,token,1);}

SageResult sage_jobs_set_trace(SageJobPool *pool,SageTrace *trace) {
    if(!pool)return SAGE_ERR_ARGUMENT;
    if(trace && pool->worker_count && !sage_trace_thread_safe(trace))return SAGE_ERR_UNSUPPORTED;
#if defined(SAGE_ENABLE_PTHREADS)
    if(pool->worker_count) {
        pthread_mutex_lock(&pool->mutex);
        if(pool->busy) { pthread_mutex_unlock(&pool->mutex); return SAGE_ERR_BUSY; }
        pool->trace=trace; pthread_mutex_unlock(&pool->mutex); return SAGE_OK;
    }
#endif
    pool->trace=trace; return SAGE_OK;
}
