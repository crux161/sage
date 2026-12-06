#include "sage/sage_platform.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Allocator
 * =========================================================================*/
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

/* =========================================================================
 * Virtual File / Blob I/O (SageVfs)
 * =========================================================================*/
struct SageVfs {
    SageAllocator allocator;
    SageVfsOps ops;
    void* backend;
};

static const char* normalize_vfs_path(const char* path) {
    if (!path) return NULL;
    while (path[0] == '/' || (path[0] == '.' && path[1] == '/')) {
        path += (path[0] == '/') ? 1 : 2;
    }
    return path[0] != '\0' ? path : NULL;
}

static int path_has_parent_traversal(const char* path) {
    const char* p = path;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' &&
            (p[2] == '/' || p[2] == '\\' || p[2] == '\0')) {
            return 1;
        }
        while (*p && *p != '/' && *p != '\\') ++p;
        while (*p == '/' || *p == '\\') ++p;
    }
    return 0;
}

SageVfs* sage_vfs_create(const SageVfsOps* ops,
                         void* backend,
                         const SageAllocator* allocator) {
    SageVfs* vfs;
    if (!ops || !ops->stat_size || !ops->read_range) return NULL;
    vfs = (SageVfs*)sage_calloc(allocator, 1u, sizeof(*vfs));
    if (!vfs) return NULL;
    vfs->allocator = resolve_allocator(allocator);
    vfs->ops = *ops;
    vfs->backend = backend;
    return vfs;
}

void sage_vfs_destroy(SageVfs* vfs) {
    SageAllocator alloc;
    if (!vfs) return;
    alloc = vfs->allocator;
    if (vfs->ops.destroy) vfs->ops.destroy(vfs->backend);
    sage_free(&alloc, vfs);
}

SageResult sage_vfs_size(const SageVfs* vfs, const char* path, size_t* out_size) {
    if (!vfs || !path || !out_size) return SAGE_ERR_ARGUMENT;
    if (path_has_parent_traversal(path)) return SAGE_ERR_ARGUMENT;
    return vfs->ops.stat_size(vfs->backend, path, out_size);
}

SageResult sage_vfs_read_range(const SageVfs* vfs,
                               const char* path,
                               size_t offset,
                               void* dst,
                               size_t size,
                               size_t* out_read) {
    if (out_read) *out_read = 0u;
    if (!vfs || !path || (size > 0u && !dst)) return SAGE_ERR_ARGUMENT;
    if (path_has_parent_traversal(path)) return SAGE_ERR_ARGUMENT;
    return vfs->ops.read_range(vfs->backend, path, offset, dst, size, out_read);
}

SageResult sage_vfs_read_all(const SageVfs* vfs,
                             const char* path,
                             const SageAllocator* allocator,
                             uint8_t** out_bytes,
                             size_t* out_size) {
    size_t size = 0u;
    size_t got = 0u;
    uint8_t* bytes;
    SageResult result;

    if (!vfs || !path || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL;
    *out_size = 0u;

    result = sage_vfs_size(vfs, path, &size);
    if (result != SAGE_OK) return result;
    if (size == (size_t)-1) return SAGE_ERR_LIMIT;

    bytes = (uint8_t*)sage_alloc(allocator, size + 1u);
    if (!bytes) return SAGE_ERR_NOMEM;

    if (size > 0u) {
        result = sage_vfs_read_range(vfs, path, 0u, bytes, size, &got);
        if (result != SAGE_OK || got != size) {
            sage_free(allocator, bytes);
            return result != SAGE_OK ? result : SAGE_ERR_NOT_FOUND;
        }
    }
    bytes[size] = 0u;
    *out_bytes = bytes;
    *out_size = size;
    return SAGE_OK;
}

/* Memory / VMO VFS backend */
typedef struct MemoryVfsEntry {
    char* path;
    const uint8_t* bytes;
    size_t size;
} MemoryVfsEntry;

typedef struct MemoryVfs {
    SageAllocator allocator;
    MemoryVfsEntry* entries;
    uint32_t count;
    uint32_t capacity;
} MemoryVfs;

static const MemoryVfsEntry* memory_vfs_find(const MemoryVfs* mem, const char* raw_path) {
    const char* norm = normalize_vfs_path(raw_path);
    uint32_t i;
    if (!norm) return NULL;
    for (i = 0; i < mem->count; ++i) {
        if (strcmp(mem->entries[i].path, norm) == 0) return &mem->entries[i];
    }
    return NULL;
}

static SageResult memory_vfs_stat(void* backend, const char* path, size_t* out_size) {
    const MemoryVfs* mem = (const MemoryVfs*)backend;
    const MemoryVfsEntry* entry = memory_vfs_find(mem, path);
    if (!entry) return SAGE_ERR_NOT_FOUND;
    *out_size = entry->size;
    return SAGE_OK;
}

static SageResult memory_vfs_read(void* backend,
                                  const char* path,
                                  size_t offset,
                                  void* dst,
                                  size_t size,
                                  size_t* out_read) {
    const MemoryVfs* mem = (const MemoryVfs*)backend;
    const MemoryVfsEntry* entry = memory_vfs_find(mem, path);
    size_t avail;
    size_t n;

    if (!entry) return SAGE_ERR_NOT_FOUND;
    if (offset >= entry->size) {
        if (out_read) *out_read = 0u;
        return SAGE_OK;
    }
    avail = entry->size - offset;
    n = size < avail ? size : avail;
    if (n > 0u) memcpy(dst, entry->bytes + offset, n);
    if (out_read) *out_read = n;
    return SAGE_OK;
}

static void memory_vfs_destroy(void* backend) {
    MemoryVfs* mem = (MemoryVfs*)backend;
    SageAllocator alloc;
    uint32_t i;
    if (!mem) return;
    alloc = mem->allocator;
    for (i = 0; i < mem->count; ++i) sage_free(&alloc, mem->entries[i].path);
    sage_free(&alloc, mem->entries);
    sage_free(&alloc, mem);
}

static const SageVfsOps kMemoryVfsOps = {
    memory_vfs_stat,
    memory_vfs_read,
    memory_vfs_destroy
};

SageVfs* sage_vfs_memory_create(const SageAllocator* allocator) {
    MemoryVfs* mem = (MemoryVfs*)sage_calloc(allocator, 1u, sizeof(*mem));
    SageVfs* vfs;
    if (!mem) return NULL;
    mem->allocator = resolve_allocator(allocator);
    vfs = sage_vfs_create(&kMemoryVfsOps, mem, allocator);
    if (!vfs) {
        memory_vfs_destroy(mem);
        return NULL;
    }
    return vfs;
}

SageResult sage_vfs_memory_mount(SageVfs* vfs,
                                 const char* path,
                                 const void* bytes,
                                 size_t size) {
    MemoryVfs* mem;
    const char* norm;
    size_t path_len;
    char* copy;
    uint32_t i;

    if (!vfs || vfs->ops.stat_size != memory_vfs_stat || !path || (size > 0u && !bytes))
        return SAGE_ERR_ARGUMENT;
    if (path_has_parent_traversal(path)) return SAGE_ERR_ARGUMENT;
    norm = normalize_vfs_path(path);
    if (!norm) return SAGE_ERR_ARGUMENT;

    mem = (MemoryVfs*)vfs->backend;
    for (i = 0; i < mem->count; ++i) {
        if (strcmp(mem->entries[i].path, norm) == 0) {
            mem->entries[i].bytes = (const uint8_t*)bytes;
            mem->entries[i].size = size;
            return SAGE_OK;
        }
    }

    if (mem->count == mem->capacity) {
        uint32_t next_cap = mem->capacity ? mem->capacity * 2u : 8u;
        MemoryVfsEntry* next = (MemoryVfsEntry*)sage_realloc(
            &mem->allocator, mem->entries, (size_t)next_cap * sizeof(*next));
        if (!next) return SAGE_ERR_NOMEM;
        mem->entries = next;
        mem->capacity = next_cap;
    }

    path_len = strlen(norm);
    copy = (char*)sage_alloc(&mem->allocator, path_len + 1u);
    if (!copy) return SAGE_ERR_NOMEM;
    memcpy(copy, norm, path_len + 1u);

    mem->entries[mem->count].path = copy;
    mem->entries[mem->count].bytes = (const uint8_t*)bytes;
    mem->entries[mem->count].size = size;
    mem->count++;
    return SAGE_OK;
}

#ifndef SAGE_NO_STDIO_VFS
typedef struct StdioVfs {
    SageAllocator allocator;
    char* root;
    size_t root_len;
} StdioVfs;

static FILE* stdio_vfs_open(const StdioVfs* svfs, const char* raw_path) {
    const char* norm = normalize_vfs_path(raw_path);
    char full_path[1024];
    int written;
    if (!norm) return NULL;
    written = snprintf(full_path, sizeof(full_path), "%s/%s", svfs->root, norm);
    if (written <= 0 || (size_t)written >= sizeof(full_path)) return NULL;
    return fopen(full_path, "rb");
}

static SageResult stdio_vfs_stat(void* backend, const char* path, size_t* out_size) {
    const StdioVfs* svfs = (const StdioVfs*)backend;
    FILE* f = stdio_vfs_open(svfs, path);
    long end;
    if (!f) return SAGE_ERR_NOT_FOUND;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return SAGE_ERR_ARGUMENT;
    }
    end = ftell(f);
    fclose(f);
    if (end < 0) return SAGE_ERR_ARGUMENT;
    *out_size = (size_t)end;
    return SAGE_OK;
}

static SageResult stdio_vfs_read(void* backend,
                                 const char* path,
                                 size_t offset,
                                 void* dst,
                                 size_t size,
                                 size_t* out_read) {
    const StdioVfs* svfs = (const StdioVfs*)backend;
    FILE* f = stdio_vfs_open(svfs, path);
    size_t got;
    if (!f) return SAGE_ERR_NOT_FOUND;
    if (offset > (size_t)LONG_MAX || fseek(f, (long)offset, SEEK_SET) != 0) {
        fclose(f);
        if (out_read) *out_read = 0u;
        return SAGE_OK;
    }
    got = size > 0u ? fread(dst, 1u, size, f) : 0u;
    fclose(f);
    if (out_read) *out_read = got;
    return SAGE_OK;
}

static void stdio_vfs_destroy(void* backend) {
    StdioVfs* svfs = (StdioVfs*)backend;
    SageAllocator alloc;
    if (!svfs) return;
    alloc = svfs->allocator;
    sage_free(&alloc, svfs->root);
    sage_free(&alloc, svfs);
}

static const SageVfsOps kStdioVfsOps = {
    stdio_vfs_stat,
    stdio_vfs_read,
    stdio_vfs_destroy
};

SageVfs* sage_vfs_stdio_create(const char* root_dir, const SageAllocator* allocator) {
    StdioVfs* svfs;
    SageVfs* vfs;
    size_t len;

    if (!root_dir || root_dir[0] == '\0') return NULL;
    len = strlen(root_dir);
    while (len > 1u && (root_dir[len - 1u] == '/' || root_dir[len - 1u] == '\\')) {
        len--;
    }

    svfs = (StdioVfs*)sage_calloc(allocator, 1u, sizeof(*svfs));
    if (!svfs) return NULL;
    svfs->allocator = resolve_allocator(allocator);
    svfs->root = (char*)sage_alloc(&svfs->allocator, len + 1u);
    if (!svfs->root) {
        sage_free(&svfs->allocator, svfs);
        return NULL;
    }
    memcpy(svfs->root, root_dir, len);
    svfs->root[len] = '\0';
    svfs->root_len = len;

    vfs = sage_vfs_create(&kStdioVfsOps, svfs, allocator);
    if (!vfs) {
        stdio_vfs_destroy(svfs);
        return NULL;
    }
    return vfs;
}
#endif /* !SAGE_NO_STDIO_VFS */

/* =========================================================================
 * Input state & Action / Axis mapping
 * =========================================================================*/
void sage_input_reset(SageInput* input) {
    if (input) memset(input, 0, sizeof(*input));
}

void sage_input_begin_frame(SageInput* input) {
    if (!input) return;
    memset(input->key_pressed, 0, sizeof(input->key_pressed));
    memset(input->key_released, 0, sizeof(input->key_released));
    memset(input->mouse_pressed, 0, sizeof(input->mouse_pressed));
    memset(input->mouse_released, 0, sizeof(input->mouse_released));
    memset(input->gamepad_pressed, 0, sizeof(input->gamepad_pressed));
    memset(input->gamepad_released, 0, sizeof(input->gamepad_released));
    input->mouse_dx = 0.0f;
    input->mouse_dy = 0.0f;
}

void sage_input_feed_key(SageInput* input, SageKey key, int down) {
    uint8_t is_down = down ? 1u : 0u;
    if (!input || (unsigned)key >= (unsigned)SAGE_KEY_COUNT || key == SAGE_KEY_UNKNOWN)
        return;
    if (is_down && !input->key_down[key]) input->key_pressed[key] = 1u;
    if (!is_down && input->key_down[key]) input->key_released[key] = 1u;
    input->key_down[key] = is_down;
}

void sage_input_feed_mouse_button(SageInput* input, SageMouseButton button, int down) {
    uint8_t is_down = down ? 1u : 0u;
    if (!input || (unsigned)button >= (unsigned)SAGE_MOUSE_BUTTON_COUNT) return;
    if (is_down && !input->mouse_down[button]) input->mouse_pressed[button] = 1u;
    if (!is_down && input->mouse_down[button]) input->mouse_released[button] = 1u;
    input->mouse_down[button] = is_down;
}

void sage_input_feed_mouse_motion(SageInput* input, float x, float y, float dx, float dy) {
    if (!input) return;
    input->mouse_x = x;
    input->mouse_y = y;
    input->mouse_dx += dx;
    input->mouse_dy += dy;
}

void sage_input_feed_gamepad_button(SageInput* input, SageGamepadButton button, int down) {
    uint8_t is_down = down ? 1u : 0u;
    if (!input || (unsigned)button >= (unsigned)SAGE_GAMEPAD_BUTTON_COUNT) return;
    input->gamepad_connected = 1u;
    if (is_down && !input->gamepad_down[button]) input->gamepad_pressed[button] = 1u;
    if (!is_down && input->gamepad_down[button]) input->gamepad_released[button] = 1u;
    input->gamepad_down[button] = is_down;
}

void sage_input_feed_gamepad_axis(SageInput* input, SageGamepadAxis axis, float value) {
    if (!input || (unsigned)axis >= (unsigned)SAGE_GAMEPAD_AXIS_COUNT) return;
    if (!(value >= -1.0f)) value = (value < -1.0f) ? -1.0f : 0.0f;
    if (value > 1.0f) value = 1.0f;
    input->gamepad_connected = 1u;
    input->gamepad_axes[axis] = value;
}

int sage_input_key_down(const SageInput* input, SageKey key) {
    if (!input || (unsigned)key >= (unsigned)SAGE_KEY_COUNT) return 0;
    return input->key_down[key] != 0u;
}

int sage_input_key_pressed(const SageInput* input, SageKey key) {
    if (!input || (unsigned)key >= (unsigned)SAGE_KEY_COUNT) return 0;
    return input->key_pressed[key] != 0u;
}

int sage_input_key_released(const SageInput* input, SageKey key) {
    if (!input || (unsigned)key >= (unsigned)SAGE_KEY_COUNT) return 0;
    return input->key_released[key] != 0u;
}

/* Action & Axis mapping */
#define SAGE_MAX_ACTION_BINDINGS 8u
#define SAGE_MAX_AXIS_BINDINGS 8u

typedef enum ActionSourceKind {
    ACTION_SRC_KEY = 1,
    ACTION_SRC_MOUSE = 2,
    ACTION_SRC_GAMEPAD = 3
} ActionSourceKind;

typedef struct ActionBinding {
    ActionSourceKind kind;
    uint32_t code;
} ActionBinding;

typedef struct ActionEntry {
    char name[SAGE_ACTION_NAME_CAPACITY];
    ActionBinding bindings[SAGE_MAX_ACTION_BINDINGS];
    uint32_t binding_count;
    uint8_t down;
    uint8_t pressed;
    uint8_t released;
} ActionEntry;

typedef enum AxisSourceKind {
    AXIS_SRC_KEYS = 1,
    AXIS_SRC_GAMEPAD_BUTTONS = 2,
    AXIS_SRC_GAMEPAD_AXIS = 3
} AxisSourceKind;

typedef struct AxisBinding {
    AxisSourceKind kind;
    uint32_t negative_code;
    uint32_t positive_code;
    uint32_t axis_code;
    float deadzone;
    float scale;
} AxisBinding;

typedef struct AxisEntry {
    char name[SAGE_ACTION_NAME_CAPACITY];
    AxisBinding bindings[SAGE_MAX_AXIS_BINDINGS];
    uint32_t binding_count;
    float value;
} AxisEntry;

struct SageActionMap {
    SageAllocator allocator;
    ActionEntry* actions;
    uint32_t action_count;
    uint32_t action_capacity;
    AxisEntry* axes;
    uint32_t axis_count;
    uint32_t axis_capacity;
};

SageActionMap* sage_action_map_create(const SageAllocator* allocator) {
    SageActionMap* map = (SageActionMap*)sage_calloc(allocator, 1u, sizeof(*map));
    if (!map) return NULL;
    map->allocator = resolve_allocator(allocator);
    return map;
}

void sage_action_map_destroy(SageActionMap* map) {
    SageAllocator alloc;
    if (!map) return;
    alloc = map->allocator;
    sage_free(&alloc, map->actions);
    sage_free(&alloc, map->axes);
    sage_free(&alloc, map);
}

SageActionId sage_action_find(const SageActionMap* map, const char* name) {
    uint32_t i;
    if (!map || !name) return SAGE_INVALID_BINDING_ID;
    for (i = 0; i < map->action_count; ++i) {
        if (strcmp(map->actions[i].name, name) == 0) return i;
    }
    return SAGE_INVALID_BINDING_ID;
}

SageResult sage_action_define(SageActionMap* map, const char* name, SageActionId* out_id) {
    size_t len;
    SageActionId existing;

    if (!map || !name || name[0] == '\0') return SAGE_ERR_ARGUMENT;
    len = strlen(name);
    if (len >= SAGE_ACTION_NAME_CAPACITY) return SAGE_ERR_ARGUMENT;

    existing = sage_action_find(map, name);
    if (existing != SAGE_INVALID_BINDING_ID) {
        if (out_id) *out_id = existing;
        return SAGE_OK;
    }

    if (map->action_count == map->action_capacity) {
        uint32_t next_cap = map->action_capacity ? map->action_capacity * 2u : 16u;
        ActionEntry* next = (ActionEntry*)sage_realloc(
            &map->allocator, map->actions, (size_t)next_cap * sizeof(*next));
        if (!next) return SAGE_ERR_NOMEM;
        map->actions = next;
        map->action_capacity = next_cap;
    }

    memset(&map->actions[map->action_count], 0, sizeof(ActionEntry));
    memcpy(map->actions[map->action_count].name, name, len + 1u);
    if (out_id) *out_id = map->action_count;
    map->action_count++;
    return SAGE_OK;
}

SageResult sage_action_clear_bindings(SageActionMap* map, SageActionId action) {
    if (!map || action >= map->action_count) return SAGE_ERR_ARGUMENT;
    map->actions[action].binding_count = 0u;
    return SAGE_OK;
}

static SageResult add_action_binding(SageActionMap* map,
                                     SageActionId action,
                                     ActionSourceKind kind,
                                     uint32_t code) {
    ActionEntry* entry;
    uint32_t i;

    if (!map || action >= map->action_count) return SAGE_ERR_ARGUMENT;
    entry = &map->actions[action];
    for (i = 0; i < entry->binding_count; ++i) {
        if (entry->bindings[i].kind == kind && entry->bindings[i].code == code)
            return SAGE_OK;
    }
    if (entry->binding_count >= SAGE_MAX_ACTION_BINDINGS) return SAGE_ERR_LIMIT;
    entry->bindings[entry->binding_count].kind = kind;
    entry->bindings[entry->binding_count].code = code;
    entry->binding_count++;
    return SAGE_OK;
}

SageResult sage_action_bind_key(SageActionMap* map, SageActionId action, SageKey key) {
    if ((unsigned)key >= (unsigned)SAGE_KEY_COUNT || key == SAGE_KEY_UNKNOWN)
        return SAGE_ERR_ARGUMENT;
    return add_action_binding(map, action, ACTION_SRC_KEY, (uint32_t)key);
}

SageResult sage_action_bind_mouse(SageActionMap* map, SageActionId action, SageMouseButton button) {
    if ((unsigned)button >= (unsigned)SAGE_MOUSE_BUTTON_COUNT) return SAGE_ERR_ARGUMENT;
    return add_action_binding(map, action, ACTION_SRC_MOUSE, (uint32_t)button);
}

SageResult sage_action_bind_gamepad(SageActionMap* map,
                                    SageActionId action,
                                    SageGamepadButton button) {
    if ((unsigned)button >= (unsigned)SAGE_GAMEPAD_BUTTON_COUNT) return SAGE_ERR_ARGUMENT;
    return add_action_binding(map, action, ACTION_SRC_GAMEPAD, (uint32_t)button);
}

SageAxisId sage_axis_find(const SageActionMap* map, const char* name) {
    uint32_t i;
    if (!map || !name) return SAGE_INVALID_BINDING_ID;
    for (i = 0; i < map->axis_count; ++i) {
        if (strcmp(map->axes[i].name, name) == 0) return i;
    }
    return SAGE_INVALID_BINDING_ID;
}

SageResult sage_axis_define(SageActionMap* map, const char* name, SageAxisId* out_id) {
    size_t len;
    SageAxisId existing;

    if (!map || !name || name[0] == '\0') return SAGE_ERR_ARGUMENT;
    len = strlen(name);
    if (len >= SAGE_ACTION_NAME_CAPACITY) return SAGE_ERR_ARGUMENT;

    existing = sage_axis_find(map, name);
    if (existing != SAGE_INVALID_BINDING_ID) {
        if (out_id) *out_id = existing;
        return SAGE_OK;
    }

    if (map->axis_count == map->axis_capacity) {
        uint32_t next_cap = map->axis_capacity ? map->axis_capacity * 2u : 8u;
        AxisEntry* next = (AxisEntry*)sage_realloc(
            &map->allocator, map->axes, (size_t)next_cap * sizeof(*next));
        if (!next) return SAGE_ERR_NOMEM;
        map->axes = next;
        map->axis_capacity = next_cap;
    }

    memset(&map->axes[map->axis_count], 0, sizeof(AxisEntry));
    memcpy(map->axes[map->axis_count].name, name, len + 1u);
    if (out_id) *out_id = map->axis_count;
    map->axis_count++;
    return SAGE_OK;
}

SageResult sage_axis_clear_bindings(SageActionMap* map, SageAxisId axis) {
    if (!map || axis >= map->axis_count) return SAGE_ERR_ARGUMENT;
    map->axes[axis].binding_count = 0u;
    return SAGE_OK;
}

SageResult sage_axis_bind_keys(SageActionMap* map,
                               SageAxisId axis,
                               SageKey negative_key,
                               SageKey positive_key) {
    AxisEntry* entry;
    AxisBinding* b;
    if (!map || axis >= map->axis_count) return SAGE_ERR_ARGUMENT;
    if ((unsigned)negative_key >= (unsigned)SAGE_KEY_COUNT ||
        (unsigned)positive_key >= (unsigned)SAGE_KEY_COUNT) return SAGE_ERR_ARGUMENT;
    entry = &map->axes[axis];
    if (entry->binding_count >= SAGE_MAX_AXIS_BINDINGS) return SAGE_ERR_LIMIT;
    b = &entry->bindings[entry->binding_count++];
    memset(b, 0, sizeof(*b));
    b->kind = AXIS_SRC_KEYS;
    b->negative_code = (uint32_t)negative_key;
    b->positive_code = (uint32_t)positive_key;
    return SAGE_OK;
}

SageResult sage_axis_bind_gamepad_buttons(SageActionMap* map,
                                          SageAxisId axis,
                                          SageGamepadButton negative_button,
                                          SageGamepadButton positive_button) {
    AxisEntry* entry;
    AxisBinding* b;
    if (!map || axis >= map->axis_count) return SAGE_ERR_ARGUMENT;
    if ((unsigned)negative_button >= (unsigned)SAGE_GAMEPAD_BUTTON_COUNT ||
        (unsigned)positive_button >= (unsigned)SAGE_GAMEPAD_BUTTON_COUNT)
        return SAGE_ERR_ARGUMENT;
    entry = &map->axes[axis];
    if (entry->binding_count >= SAGE_MAX_AXIS_BINDINGS) return SAGE_ERR_LIMIT;
    b = &entry->bindings[entry->binding_count++];
    memset(b, 0, sizeof(*b));
    b->kind = AXIS_SRC_GAMEPAD_BUTTONS;
    b->negative_code = (uint32_t)negative_button;
    b->positive_code = (uint32_t)positive_button;
    return SAGE_OK;
}

SageResult sage_axis_bind_gamepad_axis(SageActionMap* map,
                                       SageAxisId axis,
                                       SageGamepadAxis gamepad_axis,
                                       float deadzone,
                                       float scale) {
    AxisEntry* entry;
    AxisBinding* b;
    if (!map || axis >= map->axis_count) return SAGE_ERR_ARGUMENT;
    if ((unsigned)gamepad_axis >= (unsigned)SAGE_GAMEPAD_AXIS_COUNT)
        return SAGE_ERR_ARGUMENT;
    if (!isfinite(deadzone) || deadzone < 0.0f || deadzone >= 0.99f || !isfinite(scale))
        return SAGE_ERR_ARGUMENT;
    entry = &map->axes[axis];
    if (entry->binding_count >= SAGE_MAX_AXIS_BINDINGS) return SAGE_ERR_LIMIT;
    b = &entry->bindings[entry->binding_count++];
    memset(b, 0, sizeof(*b));
    b->kind = AXIS_SRC_GAMEPAD_AXIS;
    b->axis_code = (uint32_t)gamepad_axis;
    b->deadzone = deadzone;
    b->scale = scale;
    return SAGE_OK;
}

void sage_action_map_update(SageActionMap* map, const SageInput* input) {
    uint32_t i;
    uint32_t j;

    if (!map || !input) return;

    for (i = 0; i < map->action_count; ++i) {
        ActionEntry* a = &map->actions[i];
        uint8_t was_down = a->down;
        uint8_t now_down = 0u;
        uint8_t any_pressed = 0u;

        for (j = 0; j < a->binding_count; ++j) {
            const ActionBinding* b = &a->bindings[j];
            if (b->kind == ACTION_SRC_KEY) {
                now_down |= input->key_down[b->code];
                any_pressed |= input->key_pressed[b->code];
            } else if (b->kind == ACTION_SRC_MOUSE) {
                now_down |= input->mouse_down[b->code];
                any_pressed |= input->mouse_pressed[b->code];
            } else if (b->kind == ACTION_SRC_GAMEPAD) {
                now_down |= input->gamepad_down[b->code];
                any_pressed |= input->gamepad_pressed[b->code];
            }
        }
        a->down = now_down ? 1u : 0u;
        a->pressed = ((!was_down && a->down) || any_pressed) ? 1u : 0u;
        a->released = (was_down && !a->down) ? 1u : 0u;
    }

    for (i = 0; i < map->axis_count; ++i) {
        AxisEntry* ax = &map->axes[i];
        float sum = 0.0f;

        for (j = 0; j < ax->binding_count; ++j) {
            const AxisBinding* b = &ax->bindings[j];
            if (b->kind == AXIS_SRC_KEYS) {
                sum += (input->key_down[b->positive_code] ? 1.0f : 0.0f) -
                       (input->key_down[b->negative_code] ? 1.0f : 0.0f);
            } else if (b->kind == AXIS_SRC_GAMEPAD_BUTTONS) {
                sum += (input->gamepad_down[b->positive_code] ? 1.0f : 0.0f) -
                       (input->gamepad_down[b->negative_code] ? 1.0f : 0.0f);
            } else if (b->kind == AXIS_SRC_GAMEPAD_AXIS) {
                float raw = input->gamepad_axes[b->axis_code];
                float mag = fabsf(raw);
                if (mag > b->deadzone) {
                    float norm = (mag - b->deadzone) / (1.0f - b->deadzone);
                    sum += (raw < 0.0f ? -norm : norm) * b->scale;
                }
            }
        }
        if (sum > 1.0f) sum = 1.0f;
        if (sum < -1.0f) sum = -1.0f;
        ax->value = sum;
    }
}

int sage_action_down(const SageActionMap* map, SageActionId action) {
    return (map && action < map->action_count) ? (map->actions[action].down != 0u) : 0;
}

int sage_action_pressed(const SageActionMap* map, SageActionId action) {
    return (map && action < map->action_count) ? (map->actions[action].pressed != 0u) : 0;
}

int sage_action_released(const SageActionMap* map, SageActionId action) {
    return (map && action < map->action_count) ? (map->actions[action].released != 0u) : 0;
}

float sage_axis_value(const SageActionMap* map, SageAxisId axis) {
    return (map && axis < map->axis_count) ? map->axes[axis].value : 0.0f;
}

/* =========================================================================
 * Platform wrapper & Headless backend
 * =========================================================================*/
const char* sage_vsync_mode_string(SageVsyncMode mode) {
    if (mode == SAGE_VSYNC_ADAPTIVE) return "adaptive";
    return mode == SAGE_VSYNC_OFF ? "off" : "on";
}

struct SagePlatform {
    SageAllocator allocator;
    SagePlatformOps ops;
    void* backend;
};

SagePlatform* sage_platform_create(const SagePlatformOps* ops,
                                   void* backend,
                                   const SageAllocator* allocator) {
    SagePlatform* platform;
    if (!ops || !ops->poll_events || !ops->output_size || !ops->present_rgba8 ||
        !ops->time_ns) {
        return NULL;
    }
    platform = (SagePlatform*)sage_calloc(allocator, 1u, sizeof(*platform));
    if (!platform) return NULL;
    platform->allocator = resolve_allocator(allocator);
    platform->ops = *ops;
    platform->backend = backend;
    return platform;
}

void sage_platform_destroy(SagePlatform* platform) {
    SageAllocator alloc;
    if (!platform) return;
    alloc = platform->allocator;
    if (platform->ops.destroy) platform->ops.destroy(platform->backend);
    sage_free(&alloc, platform);
}

const char* sage_platform_name(const SagePlatform* platform) {
    return (platform && platform->ops.name) ? platform->ops.name : "unknown";
}

void* sage_platform_backend(const SagePlatform* platform) {
    return platform ? platform->backend : NULL;
}

SageResult sage_platform_poll_events(SagePlatform* platform,
                                     SageInput* input,
                                     int* out_quit,
                                     int* out_resized) {
    if (out_quit) *out_quit = 0;
    if (out_resized) *out_resized = 0;
    if (!platform || !input) return SAGE_ERR_ARGUMENT;
    return platform->ops.poll_events(platform->backend, input, out_quit, out_resized);
}

void sage_platform_output_size(SagePlatform* platform,
                               int32_t* out_width_px,
                               int32_t* out_height_px,
                               float* out_display_scale) {
    if (out_width_px) *out_width_px = 1;
    if (out_height_px) *out_height_px = 1;
    if (out_display_scale) *out_display_scale = 1.0f;
    if (platform) {
        platform->ops.output_size(platform->backend, out_width_px, out_height_px,
                                  out_display_scale);
    }
}

SageVsyncMode sage_platform_set_vsync(SagePlatform* platform, SageVsyncMode requested) {
    if (!platform || !platform->ops.set_vsync) return SAGE_VSYNC_OFF;
    return platform->ops.set_vsync(platform->backend, requested);
}

SageVsyncMode sage_platform_get_vsync(SagePlatform* platform) {
    if (!platform || !platform->ops.get_vsync) return SAGE_VSYNC_OFF;
    return platform->ops.get_vsync(platform->backend);
}

SageResult sage_platform_present_rgba8(SagePlatform* platform,
                                       const uint8_t* pixels,
                                       int32_t width,
                                       int32_t height,
                                       int32_t stride_bytes,
                                       const SageRectF* dst_viewport,
                                       const char* const* overlay_lines,
                                       uint32_t overlay_line_count) {
    if (!platform || !pixels || width <= 0 || height <= 0 || stride_bytes < width * 4)
        return SAGE_ERR_ARGUMENT;
    return platform->ops.present_rgba8(platform->backend, pixels, width, height,
                                       stride_bytes, dst_viewport, overlay_lines,
                                       overlay_line_count);
}

uint64_t sage_platform_time_ns(SagePlatform* platform) {
    return platform ? platform->ops.time_ns(platform->backend) : 0u;
}

SageResult sage_platform_audio_attach(SagePlatform* platform, SageAudioMixer* mixer) {
    if (!platform || !mixer) return SAGE_ERR_ARGUMENT;
    if (!platform->ops.audio_attach) return SAGE_ERR_NOT_FOUND;
    return platform->ops.audio_attach(platform->backend, mixer);
}

void sage_platform_audio_detach(SagePlatform* platform) {
    if (platform && platform->ops.audio_detach)
        platform->ops.audio_detach(platform->backend);
}

SageResult sage_platform_audio_lock(SagePlatform* platform) {
    if (!platform) return SAGE_ERR_ARGUMENT;
    return platform->ops.audio_lock ? platform->ops.audio_lock(platform->backend) : SAGE_OK;
}

SageResult sage_platform_audio_unlock(SagePlatform* platform) {
    if (!platform) return SAGE_ERR_ARGUMENT;
    return platform->ops.audio_unlock ? platform->ops.audio_unlock(platform->backend) : SAGE_OK;
}

SageProcAddress sage_platform_get_vk_proc_addr(SagePlatform* platform,
                                               void* vk_instance,
                                               const char* name) {
    if (!platform || !name || !platform->ops.get_vk_proc_addr) return NULL;
    return platform->ops.get_vk_proc_addr(platform->backend, vk_instance, name);
}

SageProcAddress sage_platform_get_gl_proc_addr(SagePlatform* platform, const char* name) {
    if (!platform || !name || !platform->ops.get_gl_proc_addr) return NULL;
    return platform->ops.get_gl_proc_addr(platform->backend, name);
}

static SageGpuProcAddress platform_gpu_vk_proc(void* user_data,
                                               void* vk_instance,
                                               const char* name) {
    SagePlatform* p = (SagePlatform*)user_data;
    return (SageGpuProcAddress)sage_platform_get_vk_proc_addr(p, vk_instance, name);
}

static const char* const* platform_gpu_vk_exts(void* user_data, uint32_t* out_count) {
    SagePlatform* p = (SagePlatform*)user_data;
    if (!p || !p->ops.get_vk_instance_extensions) {
        if (out_count) *out_count = 0u;
        return NULL;
    }
    return p->ops.get_vk_instance_extensions(p->backend, out_count);
}

static SageResult platform_gpu_vk_create_surface(void* user_data,
                                                 void* vk_instance,
                                                 uint64_t* out_surface) {
    SagePlatform* p = (SagePlatform*)user_data;
    if (!p || !p->ops.create_vk_surface) return SAGE_ERR_NOT_FOUND;
    return p->ops.create_vk_surface(p->backend, vk_instance, out_surface);
}

static void platform_gpu_vk_destroy_surface(void* user_data,
                                            void* vk_instance,
                                            uint64_t surface) {
    SagePlatform* p = (SagePlatform*)user_data;
    if (p && p->ops.destroy_vk_surface)
        p->ops.destroy_vk_surface(p->backend, vk_instance, surface);
}

static SageGpuProcAddress platform_gpu_gl_proc(void* user_data, const char* name) {
    SagePlatform* p = (SagePlatform*)user_data;
    return (SageGpuProcAddress)sage_platform_get_gl_proc_addr(p, name);
}

static SageResult platform_gpu_gl_make_current(void* user_data) {
    SagePlatform* p = (SagePlatform*)user_data;
    if (!p || !p->ops.gl_make_current) return SAGE_ERR_NOT_FOUND;
    return p->ops.gl_make_current(p->backend);
}

static SageResult platform_gpu_gl_swap(void* user_data) {
    SagePlatform* p = (SagePlatform*)user_data;
    if (!p || !p->ops.gl_swap_buffers) return SAGE_ERR_NOT_FOUND;
    return p->ops.gl_swap_buffers(p->backend);
}

static void platform_gpu_drawable_size(void* user_data, int32_t* out_w, int32_t* out_h) {
    SagePlatform* p = (SagePlatform*)user_data;
    sage_platform_output_size(p, out_w, out_h, NULL);
}

void sage_platform_fill_gpu_hooks(SagePlatform* platform, SageGpuHostHooks* out_hooks) {
    if (!out_hooks) return;
    memset(out_hooks, 0, sizeof(*out_hooks));
    if (!platform) return;
    out_hooks->user_data = platform;
    if (platform->ops.get_vk_proc_addr)
        out_hooks->get_vk_proc_addr = platform_gpu_vk_proc;
    if (platform->ops.get_vk_instance_extensions)
        out_hooks->get_vk_instance_extensions = platform_gpu_vk_exts;
    if (platform->ops.create_vk_surface)
        out_hooks->create_vk_surface = platform_gpu_vk_create_surface;
    if (platform->ops.destroy_vk_surface)
        out_hooks->destroy_vk_surface = platform_gpu_vk_destroy_surface;
    if (platform->ops.get_gl_proc_addr)
        out_hooks->get_gl_proc_addr = platform_gpu_gl_proc;
    if (platform->ops.gl_make_current)
        out_hooks->gl_make_current = platform_gpu_gl_make_current;
    if (platform->ops.gl_swap_buffers)
        out_hooks->gl_swap_buffers = platform_gpu_gl_swap;
    out_hooks->get_drawable_size = platform_gpu_drawable_size;
}

/* Headless platform implementation */
typedef struct HeadlessBackend {
    SageAllocator allocator;
    int32_t width_px;
    int32_t height_px;
    uint64_t now_ns;
    uint64_t step_ns;
    SageVsyncMode vsync;
    int quit_requested;
    SageInput staged_input;
    SageAudioMixer* mixer;
    float* audio_scratch;
    uint32_t audio_scratch_frames;
    uint8_t* fb;
    int32_t fb_width;
    int32_t fb_height;
} HeadlessBackend;

static SageResult headless_poll_events(void* raw,
                                       SageInput* input,
                                       int* out_quit,
                                       int* out_resized) {
    HeadlessBackend* h = (HeadlessBackend*)raw;
    *input = h->staged_input;
    sage_input_begin_frame(&h->staged_input);
    h->now_ns += h->step_ns;
    if (out_quit) *out_quit = h->quit_requested;
    if (out_resized) *out_resized = 0;

    if (h->mixer && h->audio_scratch && h->audio_scratch_frames > 0u) {
        sage_audio_mix(h->mixer, h->audio_scratch, h->audio_scratch_frames);
    }
    return SAGE_OK;
}

static void headless_output_size(void* raw,
                                 int32_t* out_w,
                                 int32_t* out_h,
                                 float* out_scale) {
    HeadlessBackend* h = (HeadlessBackend*)raw;
    if (out_w) *out_w = h->width_px;
    if (out_h) *out_h = h->height_px;
    if (out_scale) *out_scale = 1.0f;
}

static SageVsyncMode headless_set_vsync(void* raw, SageVsyncMode mode) {
    HeadlessBackend* h = (HeadlessBackend*)raw;
    h->vsync = mode;
    return mode;
}

static SageVsyncMode headless_get_vsync(void* raw) {
    return ((HeadlessBackend*)raw)->vsync;
}

static SageResult headless_present(void* raw,
                                   const uint8_t* pixels,
                                   int32_t width,
                                   int32_t height,
                                   int32_t stride_bytes,
                                   const SageRectF* dst_viewport,
                                   const char* const* overlay_lines,
                                   uint32_t overlay_line_count) {
    HeadlessBackend* h = (HeadlessBackend*)raw;
    size_t row_bytes = (size_t)width * 4u;
    int32_t y;
    (void)dst_viewport;
    (void)overlay_lines;
    (void)overlay_line_count;

    if (width != h->fb_width || height != h->fb_height) {
        uint8_t* next = (uint8_t*)sage_realloc(&h->allocator, h->fb, row_bytes * (size_t)height);
        if (!next) return SAGE_ERR_NOMEM;
        h->fb = next;
        h->fb_width = width;
        h->fb_height = height;
    }
    for (y = 0; y < height; ++y) {
        memcpy(h->fb + (size_t)y * row_bytes,
               pixels + (size_t)y * (size_t)stride_bytes,
               row_bytes);
    }
    return SAGE_OK;
}

static uint64_t headless_time_ns(void* raw) {
    return ((HeadlessBackend*)raw)->now_ns;
}

static SageResult headless_audio_attach(void* raw, SageAudioMixer* mixer) {
    HeadlessBackend* h = (HeadlessBackend*)raw;
    uint32_t frames;
    float* scratch;
    if (!mixer) return SAGE_ERR_ARGUMENT;
    frames = (uint32_t)((double)sage_audio_sample_rate(mixer) *
                        ((double)h->step_ns / 1000000000.0));
    if (frames == 0u) frames = 256u;
    scratch = (float*)sage_realloc(&h->allocator, h->audio_scratch,
                                   (size_t)frames * 2u * sizeof(float));
    if (!scratch) return SAGE_ERR_NOMEM;
    h->audio_scratch = scratch;
    h->audio_scratch_frames = frames;
    h->mixer = mixer;
    return SAGE_OK;
}

static void headless_audio_detach(void* raw) {
    HeadlessBackend* h = (HeadlessBackend*)raw;
    h->mixer = NULL;
}

static void headless_destroy(void* raw) {
    HeadlessBackend* h = (HeadlessBackend*)raw;
    SageAllocator alloc;
    if (!h) return;
    alloc = h->allocator;
    sage_free(&alloc, h->fb);
    sage_free(&alloc, h->audio_scratch);
    sage_free(&alloc, h);
}

static const SagePlatformOps kHeadlessOps = {
    "headless",
    headless_poll_events,
    headless_output_size,
    headless_set_vsync,
    headless_get_vsync,
    headless_present,
    headless_time_ns,
    headless_audio_attach,
    headless_audio_detach,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    headless_destroy
};

SagePlatform* sage_platform_headless_create(const SageHeadlessConfig* input_config,
                                            const SageAllocator* allocator) {
    HeadlessBackend* h;
    SagePlatform* platform;
    int32_t w = (input_config && input_config->width_px > 0) ? input_config->width_px : 320;
    int32_t ht = (input_config && input_config->height_px > 0) ? input_config->height_px : 180;
    uint64_t step_ns = (input_config && input_config->step_ns > 0u)
                           ? input_config->step_ns
                           : 16666667ull;

    h = (HeadlessBackend*)sage_calloc(allocator, 1u, sizeof(*h));
    if (!h) return NULL;
    h->allocator = resolve_allocator(allocator);
    h->width_px = w;
    h->height_px = ht;
    h->step_ns = step_ns;
    h->vsync = SAGE_VSYNC_ON;

    platform = sage_platform_create(&kHeadlessOps, h, allocator);
    if (!platform) {
        headless_destroy(h);
        return NULL;
    }
    return platform;
}

SageInput* sage_platform_headless_input(SagePlatform* headless_platform) {
    HeadlessBackend* h;
    if (!headless_platform || headless_platform->ops.poll_events != headless_poll_events)
        return NULL;
    h = (HeadlessBackend*)headless_platform->backend;
    return &h->staged_input;
}

void sage_platform_headless_request_quit(SagePlatform* headless_platform) {
    HeadlessBackend* h;
    if (!headless_platform || headless_platform->ops.poll_events != headless_poll_events)
        return;
    h = (HeadlessBackend*)headless_platform->backend;
    h->quit_requested = 1;
}

const uint8_t* sage_platform_headless_framebuffer(const SagePlatform* headless_platform,
                                                  int32_t* out_width,
                                                  int32_t* out_height) {
    const HeadlessBackend* h;
    if (!headless_platform || headless_platform->ops.poll_events != headless_poll_events) {
        if (out_width) *out_width = 0;
        if (out_height) *out_height = 0;
        return NULL;
    }
    h = (const HeadlessBackend*)headless_platform->backend;
    if (out_width) *out_width = h->fb_width;
    if (out_height) *out_height = h->fb_height;
    return h->fb;
}
