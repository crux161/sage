/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SageAllocator contract implementation (single-heap relibc default,
 * overridable per subsystem). Lives in the core sage_ecs archive so every
 * subsystem — including sage_ecs worlds themselves — can honor custom
 * allocators without linking the full platform HAL.
 */
#include "sage/sage_platform.h"

#include <stdlib.h>
#include <string.h>

static void* default_alloc_fn(size_t size, void* user_data) {
    (void)user_data;
    return malloc(size ? size : 1u);
}

static void* default_realloc_fn(void* ptr, size_t size, void* user_data) {
    (void)user_data;
    if (size == 0u) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, size);
}

static void default_free_fn(void* ptr, void* user_data) {
    (void)user_data;
    free(ptr);
}

SageAllocator sage_allocator_default(void) {
    SageAllocator allocator;
    allocator.alloc = default_alloc_fn;
    allocator.realloc = default_realloc_fn;
    allocator.free = default_free_fn;
    allocator.user_data = NULL;
    return allocator;
}

static SageAllocator resolve_allocator(const SageAllocator* allocator) {
    if (allocator && allocator->alloc && allocator->realloc && allocator->free)
        return *allocator;
    return sage_allocator_default();
}

void* sage_alloc(const SageAllocator* allocator, size_t size) {
    SageAllocator resolved = resolve_allocator(allocator);
    return resolved.alloc(size, resolved.user_data);
}

void* sage_calloc(const SageAllocator* allocator, size_t count, size_t element_size) {
    void* ptr;
    size_t total;
    if (element_size != 0u && count > ((size_t)-1) / element_size) return NULL;
    total = count * element_size;
    ptr = sage_alloc(allocator, total ? total : 1u);
    if (ptr && total) memset(ptr, 0, total);
    return ptr;
}

void* sage_realloc(const SageAllocator* allocator, void* ptr, size_t size) {
    SageAllocator resolved = resolve_allocator(allocator);
    return resolved.realloc(ptr, size, resolved.user_data);
}

void sage_free(const SageAllocator* allocator, void* ptr) {
    SageAllocator resolved;
    if (!ptr) return;
    resolved = resolve_allocator(allocator);
    resolved.free(ptr, resolved.user_data);
}
