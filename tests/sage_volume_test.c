/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_pack.h"
#include "sage/sage_seq.h"
#include "sage/sage_volume_pack.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
typedef struct Heap {
    size_t calls, live, fail_at;
} Heap;
typedef union Header {
    size_t size;
    long double alignment;
} Header;
static void *alloc(size_t n, void *raw) {
    Heap *h = raw;
    if (++h->calls == h->fail_at)
        return NULL;
    Header *p = malloc(sizeof(*p) + n);
    if (!p)
        return NULL;
    p->size = n;
    h->live += n;
    return p + 1;
}
static void release(void *p, void *raw) {
    if (p) {
        Heap *h = raw;
        Header *a = (Header *)p - 1;
        h->live -= a->size;
        free(a);
    }
}
static void *resize(void *p, size_t n, void *raw) {
    if (!p)
        return alloc(n, raw);
    Header *a = (Header *)p - 1;
    size_t copy = a->size < n ? a->size : n;
    void *out = alloc(n, raw);
    if (out) {
        memcpy(out, p, copy);
        release(p, raw);
    }
    return out;
}
typedef struct Source {
    uint8_t *bytes;
    size_t size, reads, total;
    uint64_t fail_offset;
} Source;
static SageResult read_source(void *raw, uint64_t offset, void *dst, size_t n) {
    Source *s = raw;
    ++s->reads;
    if (offset > s->size || n > s->size - offset)
        return SAGE_ERR_ARGUMENT;
    if (s->fail_offset && offset == s->fail_offset)
        return SAGE_ERR_NOT_FOUND;
    memcpy(dst, s->bytes + (size_t)offset, n);
    s->total += n;
    return SAGE_OK;
}
static uint64_t u64(const uint8_t *p) {
    uint64_t x = 0;
    for (int k = 0; k < 8; ++k)
        x |= (uint64_t)p[k] << (8 * k);
    return x;
}
static SageResult frames(void *raw, uint32_t f, SageVolumeSample *p, size_t count) {
    (void)raw;
    for (size_t i = 0; i < count; ++i) {
        p[i].density = 1 + f * 16 + (i % 17) + 2 * (i / 17 % 9) + 3 * (i / (17 * 9));
        p[i].temperature_k = 1000 + 10 * f;
    }
    return SAGE_OK;
}
static SageVolumeBuildDesc build_desc(void) {
    SageVolumeBuildDesc d = {0};
    d.dimensions[0] = 17;
    d.dimensions[1] = 9;
    d.dimensions[2] = 7;
    d.frame_count = 6;
    d.mip_levels = 5;
    d.frames_per_second = 2;
    d.voxel_size_m = .25f;
    d.density_max = 255;
    d.temperature_max_k = 2550;
    d.read_frame = frames;
    return d;
}
static int test_volume(void) {
    SageVolumeBuildDesc desc = build_desc();
    uint8_t *bytes = NULL;
    size_t size = 0;
    CHECK(sage_volume_compile(&desc, NULL, &bytes, &size) == SAGE_OK);
    Source src = {bytes, size, 0, 0, 0};
    SageVolumeSource source = {&src, size, read_source};
    Heap heap = {0};
    SageAllocator a = {alloc, resize, release, &heap};
    SageVolumePlayer *p = sage_volume_open(NULL, &source, &a);
    CHECK(p);
    SageVolumeInfo info;
    sage_volume_info(p, &info);
    CHECK(!info.ready);
    CHECK(src.total == 80 + 6 * 32);
    CHECK(info.allocated_bytes == heap.live);
    size_t calls = heap.calls;
    SageVolumeSample sample;
    float pos[3] = {.125f, .125f, .125f};
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_ERR_BUSY);
    CHECK(sage_volume_seek(p, .25, 0) == SAGE_OK);
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
    CHECK(fabsf(sample.density - 9) < 1e-4f);
    CHECK(fabsf(sample.temperature_k - 1005) < 1e-3f);
    sage_volume_info(p, &info);
    CHECK(info.frame_a == 0 && info.frame_b == 1 && info.frame_blend == .5f);
    size_t reads = src.reads;
    CHECK(sage_volume_seek(p, .2, 0) == SAGE_OK);
    CHECK(src.reads == reads);
    /* Two new frames; the first succeeds, the second fails. Publication is
     * atomic. */
    src.fail_offset = u64(bytes + 80 + 3 * 32);
    CHECK(sage_volume_seek(p, 1.25, 0) == SAGE_ERR_NOT_FOUND);
    sage_volume_info(p, &info);
    CHECK(info.frame_a == 0 && info.frame_b == 1);
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
    CHECK(fabsf(sample.density - 7.4f) < 1e-4f);
    src.fail_offset = 0;
    CHECK(sage_volume_seek(p, 1.25, 0) == SAGE_OK);
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
    CHECK(fabsf(sample.density - 41) < 1e-4f);
    CHECK(sage_volume_seek(p, 2.75, 1) == SAGE_OK);
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
    CHECK(fabsf(sample.density - 41) < 1e-4f);
    CHECK(sage_volume_seek(p, 300, 0) == SAGE_OK);
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
    CHECK(fabsf(sample.density - 81) < 1e-4f);
    CHECK(sage_volume_seek(p, 0, 0) == SAGE_OK);
    float midpoint[3] = {.25f, .25f, .25f};
    CHECK(sage_volume_sample(p, midpoint, 0, &sample) == SAGE_OK);
    CHECK(fabsf(sample.density - 4) < 1e-4f);
    CHECK(sage_volume_sample(p, midpoint, 1, &sample) == SAGE_OK);
    CHECK(fabsf(sample.density - 4) < 1e-4f);
    CHECK(sage_volume_seek(p, NAN, 0) == SAGE_ERR_ARGUMENT);
    CHECK(sage_volume_seek(p, -1, 0) == SAGE_ERR_ARGUMENT);
    CHECK(sage_volume_sample(p, pos, 5, &sample) == SAGE_ERR_ARGUMENT);
    float vacuum[3] = {-10, 0, 0};
    CHECK(sage_volume_sample(p, vacuum, 0, &sample) == SAGE_OK && sample.density == 0);
    /* Dense voxel-centre export matches point sampling (mip 0) and supports mips. */
    {
        SageVolumeSample dense[17 * 9 * 7];
        size_t cells = (size_t)17 * 9 * 7;
        CHECK(sage_volume_copy_dense(p, 0, dense, cells - 1) == SAGE_ERR_LIMIT);
        CHECK(sage_volume_copy_dense(p, 0, dense, cells) == SAGE_OK);
        {
            uint32_t x = 13, y = 5, z = 4;
            size_t i = x + 17u * (y + 9u * z);
            float centre[3] = {((float)x + .5f) * .25f, ((float)y + .5f) * .25f,
                               ((float)z + .5f) * .25f};
            CHECK(sage_volume_sample(p, centre, 0, &sample) == SAGE_OK);
            CHECK(fabsf(sample.density - dense[i].density) < 1e-4f);
            CHECK(fabsf(sample.temperature_k - dense[i].temperature_k) < 1e-3f);
        }
        CHECK(sage_volume_copy_dense(p, 1, dense, 9 * 5 * 4 - 1) == SAGE_ERR_LIMIT);
        CHECK(sage_volume_copy_dense(p, 1, dense, 9 * 5 * 4) == SAGE_OK);
        {
            float centre[3] = {4.5f * .5f, 2.5f * .5f, 1.5f * .5f};
            size_t i = 4 + 9u * (2 + 5u * 1);
            CHECK(sage_volume_sample(p, centre, 1, &sample) == SAGE_OK);
            CHECK(fabsf(sample.density - dense[i].density) < 1e-3f);
        }
        CHECK(sage_volume_copy_dense(p, 5, dense, 1) == SAGE_ERR_ARGUMENT);
    }
    CHECK(heap.calls == calls);
    sage_volume_close(p);
    CHECK(heap.live == 0);
    for (size_t i = 1; i <= calls; ++i) {
        memset(&heap, 0, sizeof(heap));
        heap.fail_at = i;
        CHECK(!sage_volume_open(NULL, &source, &a));
        CHECK(!heap.live);
    }
    SageVolumeConfig cfg = sage_volume_config_default();
    cfg.memory_budget_bytes = 1024;
    CHECK(!sage_volume_open(&cfg, &source, NULL));
    for (size_t i = 0; i < 80 + 6 * 32; ++i) {
        bytes[i] ^= 0x80;
        CHECK(!sage_volume_open(NULL, &source, NULL));
        bytes[i] ^= 0x80;
    }
    size_t sizes[] = {0, 79, 80, 80 + 6 * 32 - 1, size - 1};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        source.size = sizes[i];
        CHECK(!sage_volume_open(NULL, &source, NULL));
    }
    source.size = size;
    p = sage_volume_open(NULL, &source, NULL);
    CHECK(p);
    CHECK(sage_volume_seek(p, 0, 0) == SAGE_OK);
    uint64_t corrupt = u64(bytes + 80 + 5 * 32);
    bytes[corrupt] ^= 127;
    CHECK(sage_volume_seek(p, 2.5, 0) != SAGE_OK);
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK && fabsf(sample.density - 1) < 1e-4);
    bytes[corrupt] ^= 127;
    sage_volume_close(p);
    /* Timeline overlap, loop and checkpoint restore all derive from timeline
     * time. */
    SageVolumePlayer *p1 = sage_volume_open(NULL, &source, NULL);
    SageVolumePlayer *p2 = sage_volume_open(NULL, &source, NULL);
    CHECK(p1 && p2);
    SageSequencer *seq = sage_seq_create(NULL);
    CHECK(seq);
    sage_seq_set_duration(seq, 4, 0);
    SageSeqVolumeTrack t = {p1, 0, 3, 0, 1, 0, 1, 1, 1};
    CHECK(sage_seq_add_volume_track(seq, &t) == SAGE_OK);
    t.player = p2;
    t.start_s = 2;
    t.end_s = 4;
    t.fade_in_s = 1;
    t.fade_out_s = 0;
    CHECK(sage_seq_add_volume_track(seq, &t) == SAGE_OK);
    sage_seq_seek(seq, 2.5f);
    SageSeqVolumeState states[8];
    uint32_t count = 99;
    CHECK(sage_seq_eval_volumes(seq, states, 1, &count) == SAGE_ERR_LIMIT && count == 0);
    CHECK(sage_seq_eval_volumes(seq, states, 8, &count) == SAGE_OK && count == 2);
    CHECK(states[0].weight == .5f && states[1].weight == .5f);
    CHECK(states[0].source_time_s == 2.5 && states[1].source_time_s == .5);
    SageCheckpointState cp;
    sage_checkpoint_capture(&cp, NULL, seq, NULL);
    uint8_t *checkpoint = NULL;
    size_t cp_size = 0;
    CHECK(sage_checkpoint_save_bin1(&cp, NULL, &checkpoint, &cp_size) == SAGE_OK);
    sage_seq_seek(seq, 0);
    CHECK(sage_checkpoint_load_bin1(checkpoint, cp_size, &cp) == SAGE_OK);
    sage_checkpoint_apply(&cp, NULL, seq, NULL);
    CHECK(sage_seq_eval_volumes(seq, states, 8, &count) == SAGE_OK && count == 2 &&
          states[0].weight == .5f);
    sage_free(NULL, checkpoint);
    sage_seq_destroy(seq);
    sage_volume_close(p1);
    sage_volume_close(p2);
    printf("SAGEVDB1 %zu bytes; metadata-only open, temporal/spatial/mip "
           "sampling, seek rollback, "
           "corruption, checkpoint crossfade passed\n",
           size);
    sage_free(NULL, bytes);
    return 0;
}
static int test_pack(void) {
    SageVolumeBuildDesc d = build_desc();
    uint8_t *b;
    size_t n;
    CHECK(sage_volume_compile(&d, NULL, &b, &n) == SAGE_OK);
    const char *cache = "sage_volume_test.sagevdb";
    const char *pack = "sage_volume_test.sagepack";
    const char *nested = "sage_volume_nested_test.sagepack";
    FILE *f = fopen(cache, "wb");
    CHECK(f);
    CHECK(fwrite(b, 1, n, f) == n);
    CHECK(fclose(f) == 0);
    sage_free(NULL, b);
    SagePackContext *ctx = sage_pack_context_create(NULL);
    CHECK(ctx);
    CHECK(sage_pack_add_volume(ctx, "volumes/test", cache) == SAGE_OK);
    SagePackBuildStats stats;
    CHECK(sage_pack_build(ctx, pack, NULL, &stats) == SAGE_OK);
    sage_pack_context_clear(ctx);
    CHECK(sage_pack_add_subpack(ctx, "world/cell", pack) == SAGE_OK);
    CHECK(sage_pack_build(ctx, nested, NULL, &stats) == SAGE_OK);
    sage_pack_context_destroy(ctx);
    SageVfs *vfs = sage_vfs_stdio_create(".", NULL);
    CHECK(vfs);
    SageAssetManager *mgr = sage_asset_manager_create(NULL, NULL);
    CHECK(mgr);
    CHECK(sage_asset_mount_pack(mgr, vfs, nested) == SAGE_OK);
    CHECK(sage_asset_mount_subpack(mgr, "world/cell") == SAGE_OK);
    SageAssetVolumeLocation loc;
    CHECK(sage_asset_volume_location(mgr, "volumes/test", &loc) == SAGE_OK && loc.offset > 0 &&
          loc.size == n);
    SageVolumePlayer *p = sage_volume_open_asset(NULL, mgr, "volumes/test", NULL);
    CHECK(p);
    SageVolumeInfo info;
    sage_volume_info(p, &info);
    CHECK(info.source_bytes_read == 80 + 6 * 32);
    CHECK(sage_asset_physical_bytes_resident(mgr) == 0);
    CHECK(sage_volume_seek(p, 1.25, 0) == SAGE_OK);
    float pos[3] = {.125f, .125f, .125f};
    SageVolumeSample sample;
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK && fabsf(sample.density - 41) < 1e-4f);
    CHECK(sage_asset_physical_bytes_resident(mgr) == 0);
    sage_volume_close(p);
    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);
    CHECK(remove(cache) == 0 && remove(pack) == 0 && remove(nested) == 0);
    return 0;
}
static SageResult empty(void *raw, uint32_t f, SageVolumeSample *p, size_t count) {
    (void)raw;
    (void)f;
    memset(p, 0, count * sizeof(*p));
    return SAGE_OK;
}
#if defined(SAGE_TEST_PTHREADS)
#include <pthread.h>
#include <sched.h>
typedef struct Gate {
    Source source;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int entered, release;
    uint64_t offset;
} Gate;
static SageResult gated_read(void *raw, uint64_t offset, void *dst, size_t n) {
    Gate *g = raw;
    if (g->offset && offset == g->offset) {
        pthread_mutex_lock(&g->mutex);
        g->entered = 1;
        pthread_cond_signal(&g->cond);
        while (!g->release)
            pthread_cond_wait(&g->cond, &g->mutex);
        pthread_mutex_unlock(&g->mutex);
    }
    return read_source(&g->source, offset, dst, n);
}
static void noop(uint32_t a, uint32_t b, uint32_t thread, void *raw) {
    (void)a;
    (void)b;
    (void)thread;
    (void)raw;
}
static int test_async(void) {
    SageVolumeBuildDesc d = build_desc();
    uint8_t *b;
    size_t size;
    CHECK(sage_volume_compile(&d, NULL, &b, &size) == SAGE_OK);
    for (uint32_t workers = 0; workers <= 2; workers += 2) {
        SageJobPoolConfig jc = {workers};
        SageJobPool *jobs = sage_jobs_create(&jc);
        CHECK(jobs);
        Gate gate = {0};
        gate.source.bytes = b;
        gate.source.size = size;
        CHECK(pthread_mutex_init(&gate.mutex, NULL) == 0);
        CHECK(pthread_cond_init(&gate.cond, NULL) == 0);
        SageVolumeSource source = {&gate, size, gated_read};
        SageVolumePlayer *p = sage_volume_open(NULL, &source, NULL);
        CHECK(p);
        CHECK(sage_volume_seek(p, 0, 0) == SAGE_OK);
        float pos[3] = {.125f, .125f, .125f};
        SageVolumeSample sample;
        if (sage_jobs_worker_count(jobs))
            gate.offset = u64(b + 80 + 2 * 32);
        CHECK(sage_volume_seek_async(p, 1.25, 0, jobs) == SAGE_OK);
        CHECK(sage_volume_seek(p, 0, 0) == SAGE_ERR_BUSY);
        CHECK(sage_volume_seek_async(p, 0, 0, jobs) == SAGE_ERR_BUSY);
        if (gate.offset) {
            pthread_mutex_lock(&gate.mutex);
            while (!gate.entered)
                pthread_cond_wait(&gate.cond, &gate.mutex);
            pthread_mutex_unlock(&gate.mutex);
            CHECK(sage_volume_poll(p) == SAGE_ERR_BUSY);
            /* M32: the blocked seek no longer owns the pool; unrelated work
             * dispatched meanwhile completes while the seek is still gated. */
            uint64_t unrelated = 0;
            CHECK(sage_jobs_dispatch(jobs, noop, NULL, &unrelated) == SAGE_OK && unrelated);
            CHECK(sage_jobs_wait(jobs, unrelated) == SAGE_OK);
            CHECK(sage_volume_poll(p) == SAGE_ERR_BUSY);
        }
        for (int i = 0; i < 100; ++i) {
            SageVolumeInfo info;
            sage_volume_info(p, &info);
            CHECK(info.frame_a == 0 && info.frame_b == 0);
            CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK &&
                  fabsf(sample.density - 1) < 1e-4f);
        }
        pthread_mutex_lock(&gate.mutex);
        gate.release = 1;
        pthread_cond_signal(&gate.cond);
        pthread_mutex_unlock(&gate.mutex);
        SageResult r;
        while ((r = sage_volume_poll(p)) == SAGE_ERR_BUSY) {
            CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
            sched_yield();
        }
        CHECK(r == SAGE_OK);
        CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK &&
              fabsf(sample.density - 41) < 1e-4f);
        gate.source.fail_offset = u64(b + 80 + 4 * 32);
        CHECK(sage_volume_seek_async(p, 2.25, 0, jobs) == SAGE_OK);
        while ((r = sage_volume_poll(p)) == SAGE_ERR_BUSY)
            sched_yield();
        CHECK(r == SAGE_ERR_NOT_FOUND);
        CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK &&
              fabsf(sample.density - 41) < 1e-4f);
        gate.source.fail_offset = 0;
        CHECK(sage_volume_seek_async(p, 2.25, 0, jobs) == SAGE_OK);
        sage_volume_close(p);
        sage_jobs_destroy(jobs);
        pthread_cond_destroy(&gate.cond);
        pthread_mutex_destroy(&gate.mutex);
    }
    sage_free(NULL, b);
    return 0;
}
#else
static int test_async(void) { return 0; }
#endif
static int test_empty(void) {
    SageVolumeBuildDesc d = build_desc();
    d.read_frame = empty;
    uint8_t *b;
    size_t n;
    CHECK(sage_volume_compile(&d, NULL, &b, &n) == SAGE_OK);
    CHECK(n == 80 + 6 * 32);
    Source mem = {b, n, 0, 0, 0};
    SageVolumeSource source = {&mem, n, read_source};
    SageVolumePlayer *p = sage_volume_open(NULL, &source, NULL);
    CHECK(p);
    CHECK(sage_volume_seek(p, 2.2, 1) == SAGE_OK);
    SageVolumeSample sample;
    float pos[3] = {1, 1, 1};
    CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK && sample.density == 0);
    sage_volume_close(p);
    sage_free(NULL, b);
    return 0;
}
/* Independent mathematical binary16 oracle (no production conversion helpers).
 */
static float half_oracle(uint32_t h) {
    uint32_t e = h >> 10, m = h & 1023;
    return e ? ldexpf(1.0f + (float)m / 1024, (int)e - 15) : ldexpf((float)m, -24);
}
static SageResult half_frames(void *raw, uint32_t frame, SageVolumeSample *p, size_t count) {
    (void)raw;
    (void)frame;
    for (size_t i = 0; i < count; ++i) {
        p[i].density = half_oracle((uint32_t)i);
        p[i].temperature_k = half_oracle(31743 - (uint32_t)i);
    }
    return SAGE_OK;
}
static SageResult half_ties(void *raw, uint32_t frame, SageVolumeSample *p, size_t count) {
    (void)raw;
    (void)frame;
    const float values[] = {0x1p-25f,       0x1.8p-24f, 1.00048828125f,
                            1.00146484375f, 70000.0f,   0.00001f};
    for (size_t i = 0; i < count; ++i) {
        p[i].density = values[i];
        p[i].temperature_k = 1000.25f;
    }
    return SAGE_OK;
}
static int test_fp16(void) {
    SageVolumeBuildDesc d = build_desc();
    d.dimensions[0] = 32;
    d.dimensions[1] = 32;
    d.dimensions[2] = 31;
    d.frame_count = 1;
    d.mip_levels = 6;
    d.density_max = d.temperature_max_k = 65504;
    d.encoding = SAGE_VOLUME_ENCODING_FP16;
    d.read_frame = half_frames;
    uint8_t *b = NULL;
    size_t n = 0;
    CHECK(sage_volume_compile(&d, NULL, &b, &n) == SAGE_OK);
    CHECK(b[12] == 2);
    Source mem = {b, n, 0, 0, 0};
    SageVolumeSource source = {&mem, n, read_source};
    Heap heap = {0};
    SageAllocator a = {alloc, resize, release, &heap};
    SageVolumePlayer *p = sage_volume_open(NULL, &source, &a);
    CHECK(p && sage_volume_seek(p, 0, 0) == SAGE_OK);
    size_t calls = heap.calls;
    for (uint32_t i = 0; i < 31744; ++i) {
        float pos[3] = {(i % 32 + .5f) * .25f, (i / 32 % 32 + .5f) * .25f, (i / 1024 + .5f) * .25f};
        SageVolumeSample sample;
        CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
        CHECK(sample.density == half_oracle(i));
        CHECK(sample.temperature_k == half_oracle(31743 - i));
    }
    CHECK(calls == heap.calls);
    sage_volume_close(p);
    CHECK(heap.live == 0);
    sage_free(NULL, b);
    d.dimensions[0] = 6;
    d.dimensions[1] = d.dimensions[2] = 1;
    d.mip_levels = 1;
    d.read_frame = half_ties;
    CHECK(sage_volume_compile(&d, NULL, &b, &n) == SAGE_OK);
    mem.bytes = b;
    mem.size = n;
    source.size = n;
    p = sage_volume_open(NULL, &source, NULL);
    CHECK(p && sage_volume_seek(p, 0, 0) == SAGE_OK);
    const float expected[] = {0, 0x1p-23f, 1, 1.001953125f, 65504, 0.000010013580322265625f};
    for (uint32_t i = 0; i < 6; ++i) {
        float pos[3] = {(i + .5f) * .25f, .125f, .125f};
        SageVolumeSample sample;
        CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
        CHECK(sample.density == expected[i] && sample.temperature_k == 1000);
    }
    sage_volume_close(p);
    sage_free(NULL, b);
    d.density_max = 65505;
    CHECK(sage_volume_compile(&d, NULL, &b, &n) == SAGE_ERR_ARGUMENT && b == NULL && n == 0);
    d.density_max = 65504;
    d.encoding = (SageVolumeEncoding)3;
    CHECK(sage_volume_compile(&d, NULL, &b, &n) == SAGE_ERR_ARGUMENT);
    return 0;
}
static int test_seq_async(void) {
    SageVolumeBuildDesc d = build_desc();
    uint8_t *bytes; size_t size;
    CHECK(sage_volume_compile(&d, NULL, &bytes, &size) == SAGE_OK);
    for (uint32_t workers = 0; workers <= 2; workers += 2) {
        Source mem[2] = {{bytes,size,0,0,0}, {bytes,size,0,0,0}};
        SageVolumeSource src[2] = {{mem,size,read_source}, {mem+1,size,read_source}};
        SageVolumePlayer *players[2] = {sage_volume_open(NULL,src,NULL), sage_volume_open(NULL,src+1,NULL)};
        SageSequencer *seq = sage_seq_create(NULL);
        SageJobPoolConfig config = {workers};
        SageJobPool *pool = sage_jobs_create(&config);
        CHECK(players[0] && players[1] && seq && pool);
        for (int i = 0; i < 2; ++i) {
            SageSeqVolumeTrack track = {players[i],0,3,0,1,0,0,.5f,0};
            CHECK(sage_seq_add_volume_track(seq,&track) == SAGE_OK);
        }
        sage_seq_set_duration(seq,3,0);
        sage_seq_seek(seq,1.25f);
        CHECK(sage_seq_prepare_volumes_async(seq,pool) == SAGE_OK);
        CHECK(sage_seq_prepare_volumes_async(seq,pool) == SAGE_ERR_BUSY);
        SageSeqVolumeState states[2]; uint32_t count = 99;
        CHECK(sage_seq_poll_volumes(seq,NULL,0,&count) == SAGE_ERR_LIMIT && count == 0);
        CHECK(sage_seq_eval_volumes(seq,states,2,&count) == SAGE_ERR_BUSY);
        sage_seq_seek(seq,2.25f); /* The request keeps its original timeline. */
        SageResult r;
        do { r = sage_seq_poll_volumes(seq,states,2,&count); } while (r == SAGE_ERR_BUSY);
        CHECK(r == SAGE_OK && count == 2);
        for (int i = 0; i < 2; ++i) {
            float pos[3] = {.125f,.125f,.125f}; SageVolumeSample sample;
            CHECK(states[i].source_time_s == 1.25 && states[i].weight == .5f);
            CHECK(sage_volume_sample(players[i],pos,0,&sample) == SAGE_OK);
            CHECK(fabsf(sample.density - 41) < 1e-4f);
        }
        mem[1].fail_offset = u64(bytes+80+4*32);
        CHECK(sage_seq_prepare_volumes_async(seq,pool) == SAGE_OK);
        do { r = sage_seq_poll_volumes(seq,states,2,&count); } while (r == SAGE_ERR_BUSY);
        CHECK(r == SAGE_ERR_NOT_FOUND && count == 0);
        mem[1].fail_offset = 0;
        CHECK(sage_seq_prepare_volumes_async(seq,pool) == SAGE_OK);
        sage_seq_clear(seq); /* Drains borrowed player/pool ownership safely. */
        CHECK(sage_seq_poll_volumes(seq,states,2,&count) == SAGE_ERR_NOT_FOUND);
        sage_seq_destroy(seq);
        sage_volume_close(players[0]); sage_volume_close(players[1]);
        sage_jobs_destroy(pool);
    }
    sage_free(NULL,bytes);
    return 0;
}
int main(void) {
    if (test_seq_async() || test_fp16() || test_volume() || test_empty() || test_pack() || test_async())
        return 1;
    puts("sage_volume_test PASSED");
    return 0;
}
