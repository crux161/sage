/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_gpu_ext.h"
#include <string.h>
typedef struct UploadPending {
    uint64_t end, serial;
} UploadPending;
struct SageGpuUploadRing {
    SageAllocator alloc;
    SageGpuDevice *gpu;
    SageGpuBuffer buffer;
    UploadPending *pending;
    uint32_t capacity, count, first;
    uint64_t head, tail;
    SageGpuUploadStats stats;
};
SageGpuUploadRing *sage_gpu_upload_ring_create(SageGpuDevice *gpu, uint64_t bytes,
                                               uint32_t max_pending, const SageAllocator *a) {
    SageGpuUploadRing *r;
    SageGpuBufferDesc d;
    if (!gpu || bytes < 64 || (bytes & 63) || bytes > SIZE_MAX || !max_pending ||
        max_pending > 65536)
        return NULL;
    r = (SageGpuUploadRing *)sage_calloc(a, 1, sizeof(*r));
    if (!r)
        return NULL;
    r->alloc = a ? *a : sage_allocator_default();
    r->gpu = gpu;
    r->capacity = max_pending;
    r->pending = (UploadPending *)sage_calloc(&r->alloc, max_pending, sizeof(*r->pending));
    if (!r->pending) {
        sage_free(&r->alloc, r);
        return NULL;
    }
    memset(&d, 0, sizeof(d));
    d.size_bytes = bytes;
    d.usage = SAGE_GPU_BUFFER_TRANSFER_SRC;
    d.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    if (sage_gpu_buffer_create(gpu, &d, &r->buffer) != SAGE_OK) {
        sage_free(&r->alloc, r->pending);
        sage_free(&r->alloc, r);
        return NULL;
    }
    r->stats.capacity = bytes;
    return r;
}
SageResult sage_gpu_upload_ring_collect(SageGpuUploadRing *r) {
    if (!r)
        return SAGE_ERR_ARGUMENT;
    while (r->count) {
        UploadPending *p = &r->pending[r->first];
        int32_t done = 0;
        SageResult result;
        if (p->serial >= sage_gpu_submission_next(r->gpu))
            break;
        result = sage_gpu_submission_poll(r->gpu, p->serial, &done);
        if (result != SAGE_OK)
            return result;
        if (!done)
            break;
        r->tail = p->end;
        r->first = (r->first + 1) % r->capacity;
        --r->count;
    }
    if (!r->count)
        r->head = r->tail = 0;
    r->stats.used = r->head - r->tail;
    r->stats.pending = r->count;
    return SAGE_OK;
}
SageResult sage_gpu_upload_ring_copy(SageGpuUploadRing *r, SageGpuBuffer dst, uint64_t off,
                                     const void *data, uint64_t n) {
    uint64_t head, padded, at, serial;
    SageResult result;
    SageGpuResourceBarrier b;
    if (!r || !data || !n || (n & 3) || n > UINT64_MAX - 63)
        return SAGE_ERR_ARGUMENT;
    result = sage_gpu_upload_ring_collect(r);
    if (result != SAGE_OK)
        return result;
    padded = (n + 63) & ~UINT64_C(63);
    head = r->head;
    at = head % r->stats.capacity;
    if (padded > r->stats.capacity)
        return SAGE_ERR_LIMIT;
    if (padded > r->stats.capacity - at) {
        if (head > UINT64_MAX - (r->stats.capacity - at))
            return SAGE_ERR_LIMIT;
        head += r->stats.capacity - at;
        at = 0;
    }
    if (head > UINT64_MAX - padded)
        return SAGE_ERR_LIMIT;
    if (r->count == r->capacity || head + padded - r->tail > r->stats.capacity) {
        ++r->stats.backpressure;
        return SAGE_ERR_BUSY;
    }
    serial = sage_gpu_submission_next(r->gpu);
    result = sage_gpu_buffer_upload(r->gpu, r->buffer, at, data, n);
    if (result != SAGE_OK)
        return result;
    memset(&b, 0, sizeof(b));
    b.buffer = r->buffer;
    b.before = SAGE_GPU_ACCESS_HOST_WRITE;
    b.after = SAGE_GPU_ACCESS_TRANSFER_READ;
    result = sage_gpu_cmd_resource_barrier(r->gpu, &b);
    if (result != SAGE_OK)
        return result;
    result = sage_gpu_cmd_copy_buffer(r->gpu, r->buffer, at, dst, off, n);
    if (result != SAGE_OK)
        return result;
    r->head = head + padded;
    r->pending[(r->first + r->count) % r->capacity].end = r->head;
    r->pending[(r->first + r->count) % r->capacity].serial = serial;
    ++r->count;
    r->stats.uploaded += n;
    r->stats.used = r->head - r->tail;
    r->stats.pending = r->count;
    if (r->stats.used > r->stats.high_water)
        r->stats.high_water = r->stats.used;
    return SAGE_OK;
}
void sage_gpu_upload_ring_stats(const SageGpuUploadRing *r, SageGpuUploadStats *out) {
    if (r && out)
        *out = r->stats;
}
SageResult sage_gpu_upload_ring_destroy(SageGpuUploadRing *r) {
    SageResult result;
    SageAllocator a;
    if (!r)
        return SAGE_OK;
    result = sage_gpu_upload_ring_collect(r);
    if (result != SAGE_OK) {
        SageGpuCapabilities c;
        if (sage_gpu_capabilities(r->gpu, &c, sizeof(c)) != SAGE_OK ||
            !(c.device_lost || c.device_error))
            return result;
        r->count = 0;
    }
    if (r->count)
        return SAGE_ERR_BUSY;
    a = r->alloc;
    sage_gpu_buffer_destroy(r->gpu, r->buffer);
    sage_free(&a, r->pending);
    sage_free(&a, r);
    return SAGE_OK;
}
