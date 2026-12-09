#include "sage/sage_ecs.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define SAGE_DEFAULT_MAX_ENTITIES 4096u
#define SAGE_DEFAULT_FIXED_STEP (1.0f / 60.0f)
#define SAGE_DEFAULT_MAX_STEPS 8u
#define SAGE_MAX_STEPS 64u
#define SAGE_DEFAULT_MAX_FRAME_DELTA 0.1f
#define SAGE_GUID_MAP_INITIAL_CAPACITY 64u
#define SAGE_MAX_HIERARCHY_DEPTH 1024u

typedef enum SagePoolId {
    SAGE_POOL_TRANSFORM = 0,
    SAGE_POOL_RENDER_BINDING,
    SAGE_POOL_PHYSICS_BODY,
    SAGE_POOL_AUDIO_TRIGGER,
    SAGE_POOL_HIERARCHY,
    SAGE_POOL_COUNT
} SagePoolId;

typedef struct SageComponentPool {
    SageEntity* entities;
    uint32_t* sparse;
    void* components;
    /* Optional mirror of components, kept in the same dense order. */
    void* shadow;
    int wants_shadow;
    uint32_t count;
    uint32_t capacity;
    size_t component_size;
} SageComponentPool;

typedef struct SageSystemEntry {
    SageSystemFn function;
    void* user_data;
} SageSystemEntry;

typedef struct SageSystemList {
    SageSystemEntry* entries;
    uint32_t count;
    uint32_t capacity;
} SageSystemList;

/* Open-addressing GUID -> entity index map. A null guid marks an empty slot;
 * a non-null guid with index UINT32_MAX is a tombstone. */
typedef struct SageGuidMapSlot {
    SageGuid guid;
    uint32_t index;
    uint32_t reserved;
} SageGuidMapSlot;

/* Cold outliner / reference metadata, keyed by entity index (linear scan). */
typedef struct SageEntityMeta {
    uint32_t index;
    char* label;
    char** tags;
    uint32_t tag_count;
    uint32_t tag_capacity;
    SageAssetRef* refs;
    uint32_t ref_count;
    uint32_t ref_capacity;
} SageEntityMeta;

struct SageWorld {
    uint32_t max_entities;
    uint32_t live_entities;
    uint16_t* generations;
    uint8_t* alive;
    uint32_t* free_indices;
    uint32_t free_count;

    SageComponentPool pools[SAGE_POOL_COUNT];
    SageSystemList systems[SAGE_PHASE_COUNT];

    SageAllocator allocator;
    SageGuid* entity_guids; /* per-index persistent GUID (null = unassigned) */
    SageGuidMapSlot* guid_map;
    uint32_t guid_map_capacity;
    uint32_t guid_map_used; /* live entries + tombstones */
    SageGuidRng guid_rng;
    SageEntityMeta* meta;
    uint32_t meta_count;
    uint32_t meta_capacity;

    float fixed_step_seconds;
    uint32_t max_fixed_steps_per_frame;
    float max_frame_delta_seconds;
    float last_frame_delta_seconds;
    uint32_t last_fixed_steps;
    double accumulator_seconds;
    uint64_t frame_index;
    uint64_t simulation_tick;
    int stepping;
};

/* Worlds are single-thread owned; the serial only seeds per-world GUID streams
 * so distinct worlds in one process draw distinct auto-GUID sequences. */
static uint64_t sage_world_serial = 0u;

static SageEntity make_entity(uint32_t index, uint16_t generation) {
    return ((SageEntity)generation << SAGE_ENTITY_INDEX_BITS) | index;
}

static int world_entity_valid(const SageWorld* world, SageEntity entity) {
    uint32_t index;
    uint32_t generation;

    if (!world || entity == SAGE_NULL_ENTITY) return 0;
    index = SAGE_ENTITY_INDEX(entity);
    generation = SAGE_ENTITY_GENERATION(entity);
    if (index == 0 || index > world->max_entities || generation == 0) return 0;
    return world->alive[index] && world->generations[index] == generation;
}

static void pool_destroy(SageComponentPool* pool, const SageAllocator* allocator) {
    sage_free(allocator, pool->entities);
    sage_free(allocator, pool->sparse);
    sage_free(allocator, pool->components);
    sage_free(allocator, pool->shadow);
    {
        int wants_shadow = pool->wants_shadow;
        memset(pool, 0, sizeof(*pool));
        pool->wants_shadow = wants_shadow;
    }
}

static SageResult pool_init(SageComponentPool* pool,
                            uint32_t capacity,
                            size_t component_size,
                            const SageAllocator* allocator) {
    SageEntity* entities;
    uint32_t* sparse;
    void* components;
    void* shadow = NULL;

    if (pool->components) return SAGE_OK;
    if (!capacity || !component_size) return SAGE_ERR_ARGUMENT;
    if ((size_t)capacity > ((size_t)-1) / component_size ||
        (size_t)capacity > ((size_t)-1) / sizeof(*entities) ||
        (size_t)capacity + 1u > ((size_t)-1) / sizeof(*sparse))
        return SAGE_ERR_NOMEM;

    entities = (SageEntity*)sage_alloc(allocator, (size_t)capacity * sizeof(*entities));
    sparse = (uint32_t*)sage_calloc(allocator, (size_t)capacity + 1u, sizeof(*sparse));
    components = sage_alloc(allocator, (size_t)capacity * component_size);
    if (pool->wants_shadow) shadow = sage_alloc(allocator, (size_t)capacity * component_size);
    if (!entities || !sparse || !components || (pool->wants_shadow && !shadow)) {
        sage_free(allocator, entities);
        sage_free(allocator, sparse);
        sage_free(allocator, components);
        sage_free(allocator, shadow);
        return SAGE_ERR_NOMEM;
    }

    pool->entities = entities;
    pool->sparse = sparse;
    pool->components = components;
    pool->shadow = shadow;
    pool->capacity = capacity;
    pool->component_size = component_size;
    return SAGE_OK;
}

static uint32_t pool_dense_index(const SageComponentPool* pool, SageEntity entity) {
    uint32_t index = SAGE_ENTITY_INDEX(entity);
    uint32_t encoded;
    uint32_t dense;

    if (!pool->sparse || index > pool->capacity) return UINT32_MAX;
    encoded = pool->sparse[index];
    if (encoded == 0) return UINT32_MAX;
    dense = encoded - 1u;
    if (dense >= pool->count || pool->entities[dense] != entity) return UINT32_MAX;
    return dense;
}

static const void* pool_get(const SageComponentPool* pool, SageEntity entity) {
    uint32_t dense = pool_dense_index(pool, entity);
    if (dense == UINT32_MAX) return NULL;
    return (const unsigned char*)pool->components +
           (size_t)dense * pool->component_size;
}

static void* pool_slot(void* base, const SageComponentPool* pool, uint32_t dense) {
    return (unsigned char*)base + (size_t)dense * pool->component_size;
}

static SageResult pool_set(SageComponentPool* pool,
                           uint32_t max_entities,
                           SageEntity entity,
                           const void* component,
                           size_t component_size,
                           int stepping,
                           const SageAllocator* allocator) {
    uint32_t dense;
    uint32_t index = SAGE_ENTITY_INDEX(entity);
    SageResult result;

    if (!component) return SAGE_ERR_ARGUMENT;
    dense = pool_dense_index(pool, entity);
    if (dense != UINT32_MAX) {
        memcpy(pool_slot(pool->components, pool, dense), component, pool->component_size);
        /* Writes outside advance are teleports: snap the shadow too. */
        if (pool->shadow && !stepping)
            memcpy(pool_slot(pool->shadow, pool, dense), component, pool->component_size);
        return SAGE_OK;
    }
    if (stepping) return SAGE_ERR_BUSY;

    result = pool_init(pool, max_entities, component_size, allocator);
    if (result != SAGE_OK) return result;
    if (pool->count >= pool->capacity) return SAGE_ERR_LIMIT;

    dense = pool->count++;
    pool->entities[dense] = entity;
    pool->sparse[index] = dense + 1u;
    memcpy(pool_slot(pool->components, pool, dense), component, pool->component_size);
    if (pool->shadow)
        memcpy(pool_slot(pool->shadow, pool, dense), component, pool->component_size);
    return SAGE_OK;
}

static void pool_swap_remove(SageComponentPool* pool, SageEntity entity, uint32_t dense) {
    uint32_t last = pool->count - 1u;
    pool->sparse[SAGE_ENTITY_INDEX(entity)] = 0;
    if (dense != last) {
        SageEntity moved = pool->entities[last];
        pool->entities[dense] = moved;
        pool->sparse[SAGE_ENTITY_INDEX(moved)] = dense + 1u;
        memcpy(pool_slot(pool->components, pool, dense),
               pool_slot(pool->components, pool, last), pool->component_size);
        if (pool->shadow) {
            memcpy(pool_slot(pool->shadow, pool, dense),
                   pool_slot(pool->shadow, pool, last), pool->component_size);
        }
    }
    pool->count--;
}

static SageResult pool_remove(SageComponentPool* pool, SageEntity entity, int stepping) {
    uint32_t dense = pool_dense_index(pool, entity);

    if (dense == UINT32_MAX) return SAGE_ERR_NOT_FOUND;
    if (stepping) return SAGE_ERR_BUSY;
    pool_swap_remove(pool, entity, dense);
    return SAGE_OK;
}

static void pool_remove_if_present(SageComponentPool* pool, SageEntity entity) {
    uint32_t dense = pool_dense_index(pool, entity);
    if (dense == UINT32_MAX) return;
    pool_swap_remove(pool, entity, dense);
}

static SageResult component_set(SageWorld* world,
                                SageEntity entity,
                                SagePoolId pool_id,
                                const void* component,
                                size_t component_size) {
    if (!world || !component) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    return pool_set(&world->pools[pool_id], world->max_entities, entity,
                    component, component_size, world->stepping, &world->allocator);
}

/* Mutable borrowed slot for internal structural edits (hierarchy links). */
static void* component_slot(SageWorld* world, SageEntity entity, SagePoolId pool_id) {
    SageComponentPool* pool = &world->pools[pool_id];
    uint32_t dense = pool_dense_index(pool, entity);
    if (dense == UINT32_MAX) return NULL;
    return pool_slot(pool->components, pool, dense);
}

static SageResult component_remove(SageWorld* world,
                                  SageEntity entity,
                                  SagePoolId pool_id) {
    if (!world) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    return pool_remove(&world->pools[pool_id], entity, world->stepping);
}

static const void* component_get(const SageWorld* world,
                                SageEntity entity,
                                SagePoolId pool_id) {
    if (!world_entity_valid(world, entity)) return NULL;
    return pool_get(&world->pools[pool_id], entity);
}

static SageResult component_view(SageWorld* world,
                                 SagePoolId pool_id,
                                 void* out_view,
                                 size_t entity_offset,
                                 size_t component_offset,
                                 size_t count_offset) {
    SageComponentPool* pool;
    const SageEntity* entities = NULL;
    void* components = NULL;
    uint32_t count = 0;

    if (!world || !out_view) return SAGE_ERR_ARGUMENT;
    pool = &world->pools[pool_id];
    if (pool->components) {
        entities = pool->entities;
        components = pool->components;
        count = pool->count;
    }
    memcpy((unsigned char*)out_view + entity_offset, &entities, sizeof(entities));
    memcpy((unsigned char*)out_view + component_offset, &components, sizeof(components));
    memcpy((unsigned char*)out_view + count_offset, &count, sizeof(count));
    return SAGE_OK;
}

SageWorldConfig sage_ecs_config_default(void) {
    SageWorldConfig config;
    config.max_entities = SAGE_DEFAULT_MAX_ENTITIES;
    config.fixed_step_seconds = SAGE_DEFAULT_FIXED_STEP;
    config.max_fixed_steps_per_frame = SAGE_DEFAULT_MAX_STEPS;
    config.max_frame_delta_seconds = SAGE_DEFAULT_MAX_FRAME_DELTA;
    return config;
}

SageWorld* sage_ecs_world_create_ex(const SageWorldConfig* input_config,
                                    const SageAllocator* allocator) {
    SageWorldConfig config = input_config ? *input_config : sage_ecs_config_default();
    SageWorld* world;
    uint32_t i;

    if (config.max_entities == 0) config.max_entities = SAGE_DEFAULT_MAX_ENTITIES;
    if (config.fixed_step_seconds == 0.0f) config.fixed_step_seconds = SAGE_DEFAULT_FIXED_STEP;
    if (config.max_fixed_steps_per_frame == 0)
        config.max_fixed_steps_per_frame = SAGE_DEFAULT_MAX_STEPS;
    if (config.max_frame_delta_seconds == 0.0f)
        config.max_frame_delta_seconds = SAGE_DEFAULT_MAX_FRAME_DELTA;
    if (config.max_entities > SAGE_MAX_ENTITIES ||
        !isfinite(config.fixed_step_seconds) || config.fixed_step_seconds <= 0.0f ||
        !isfinite(config.max_frame_delta_seconds) || config.max_frame_delta_seconds < 0.0f ||
        config.max_fixed_steps_per_frame > SAGE_MAX_STEPS) {
        return NULL;
    }

    world = (SageWorld*)sage_calloc(allocator, 1u, sizeof(*world));
    if (!world) return NULL;
    world->allocator = (allocator && allocator->alloc && allocator->realloc && allocator->free)
                           ? *allocator : sage_allocator_default();
    world->max_entities = config.max_entities;
    world->fixed_step_seconds = config.fixed_step_seconds;
    world->max_fixed_steps_per_frame = config.max_fixed_steps_per_frame;
    world->max_frame_delta_seconds = config.max_frame_delta_seconds;
    world->pools[SAGE_POOL_TRANSFORM].wants_shadow = 1;

    world->generations = (uint16_t*)sage_calloc(&world->allocator,
                                                (size_t)config.max_entities + 1u,
                                                sizeof(*world->generations));
    world->alive = (uint8_t*)sage_calloc(&world->allocator,
                                         (size_t)config.max_entities + 1u,
                                         sizeof(*world->alive));
    world->free_indices = (uint32_t*)sage_alloc(&world->allocator,
                                                (size_t)config.max_entities *
                                                    sizeof(*world->free_indices));
    world->entity_guids = (SageGuid*)sage_calloc(&world->allocator,
                                                 (size_t)config.max_entities + 1u,
                                                 sizeof(*world->entity_guids));
    world->guid_map = (SageGuidMapSlot*)sage_calloc(&world->allocator,
                                                    SAGE_GUID_MAP_INITIAL_CAPACITY,
                                                    sizeof(*world->guid_map));
    if (!world->generations || !world->alive || !world->free_indices ||
        !world->entity_guids || !world->guid_map) {
        sage_ecs_world_destroy(world);
        return NULL;
    }
    world->guid_map_capacity = SAGE_GUID_MAP_INITIAL_CAPACITY;
    sage_guid_rng_seed(&world->guid_rng,
                       0x5A6E454353000001ull + (sage_world_serial++ * 0x9E3779B97F4A7C15ull));

    for (i = 1; i <= config.max_entities; ++i) {
        world->generations[i] = 1;
        world->free_indices[i - 1u] = config.max_entities - i + 1u;
    }
    world->free_count = config.max_entities;
    /* Retain build/NIMBUS-SDK provenance stamp in every linked SAGE binary. */
    (void)sage_build_id_string();
    return world;
}

SageWorld* sage_ecs_world_create(const SageWorldConfig* config) {
    return sage_ecs_world_create_ex(config, NULL);
}

static void entity_meta_clear(SageWorld* world, SageEntityMeta* meta) {
    uint32_t i;
    sage_free(&world->allocator, meta->label);
    for (i = 0u; i < meta->tag_count; ++i)
        sage_free(&world->allocator, meta->tags[i]);
    sage_free(&world->allocator, meta->tags);
    sage_free(&world->allocator, meta->refs);
    memset(meta, 0, sizeof(*meta));
}

void sage_ecs_world_destroy(SageWorld* world) {
    SageAllocator allocator;
    uint32_t i;
    if (!world) return;
    allocator = world->allocator;
    for (i = 0; i < SAGE_POOL_COUNT; ++i) pool_destroy(&world->pools[i], &allocator);
    for (i = 0; i < SAGE_PHASE_COUNT; ++i) sage_free(&allocator, world->systems[i].entries);
    for (i = 0u; i < world->meta_count; ++i) entity_meta_clear(world, &world->meta[i]);
    sage_free(&allocator, world->meta);
    sage_free(&allocator, world->guid_map);
    sage_free(&allocator, world->entity_guids);
    sage_free(&allocator, world->generations);
    sage_free(&allocator, world->alive);
    sage_free(&allocator, world->free_indices);
    sage_free(&allocator, world);
}

/* =========================================================================
 * Persistent GUID <-> entity map (open addressing, linear probing)
 * =========================================================================*/
static uint32_t guid_map_find(const SageWorld* world, SageGuid guid) {
    uint32_t mask = world->guid_map_capacity - 1u;
    uint32_t pos = (uint32_t)(sage_guid_hash(guid) & (uint64_t)mask);
    uint32_t i;

    for (i = 0u; i < world->guid_map_capacity; ++i) {
        const SageGuidMapSlot* slot = &world->guid_map[(pos + i) & mask];
        if (sage_guid_is_null(slot->guid)) return UINT32_MAX;
        if (slot->index != UINT32_MAX && sage_guid_equal(slot->guid, guid))
            return slot->index;
    }
    return UINT32_MAX;
}

static SageResult guid_map_rehash(SageWorld* world, uint32_t new_capacity) {
    SageGuidMapSlot* new_map;
    uint32_t mask = new_capacity - 1u;
    uint32_t i, j;
    uint32_t live = 0u;

    new_map = (SageGuidMapSlot*)sage_calloc(&world->allocator, new_capacity,
                                            sizeof(*new_map));
    if (!new_map) return SAGE_ERR_NOMEM;
    for (i = 0u; i < world->guid_map_capacity; ++i) {
        const SageGuidMapSlot* slot = &world->guid_map[i];
        if (sage_guid_is_null(slot->guid) || slot->index == UINT32_MAX) continue;
        {
            uint32_t pos = (uint32_t)(sage_guid_hash(slot->guid) & (uint64_t)mask);
            for (j = 0u; j < new_capacity; ++j) {
                SageGuidMapSlot* dst = &new_map[(pos + j) & mask];
                if (sage_guid_is_null(dst->guid)) {
                    dst->guid = slot->guid;
                    dst->index = slot->index;
                    break;
                }
            }
        }
        live++;
    }
    sage_free(&world->allocator, world->guid_map);
    world->guid_map = new_map;
    world->guid_map_capacity = new_capacity;
    world->guid_map_used = live;
    return SAGE_OK;
}

static SageResult guid_map_insert(SageWorld* world, SageGuid guid, uint32_t index) {
    uint32_t mask, pos, i;
    uint32_t tombstone = UINT32_MAX;

    if (world->guid_map_capacity == 0u) return SAGE_ERR_NOMEM;
    if ((uint64_t)(world->guid_map_used + 1u) * 4u >=
        (uint64_t)world->guid_map_capacity * 3u) {
        uint32_t new_capacity = world->guid_map_capacity * 2u;
        SageResult r;
        if (new_capacity < world->guid_map_capacity) return SAGE_ERR_LIMIT;
        r = guid_map_rehash(world, new_capacity);
        if (r != SAGE_OK) return r;
    }
    mask = world->guid_map_capacity - 1u;
    pos = (uint32_t)(sage_guid_hash(guid) & (uint64_t)mask);
    for (i = 0u; i < world->guid_map_capacity; ++i) {
        SageGuidMapSlot* slot = &world->guid_map[(pos + i) & mask];
        if (sage_guid_is_null(slot->guid)) {
            uint32_t at = (tombstone != UINT32_MAX) ? tombstone : ((pos + i) & mask);
            world->guid_map[at].guid = guid;
            world->guid_map[at].index = index;
            if (tombstone == UINT32_MAX) world->guid_map_used++;
            return SAGE_OK;
        }
        if (sage_guid_equal(slot->guid, guid)) {
            if (slot->index != UINT32_MAX) return SAGE_ERR_ARGUMENT;
            if (tombstone == UINT32_MAX) tombstone = (pos + i) & mask;
        }
    }
    return SAGE_ERR_LIMIT;
}

static void guid_map_remove(SageWorld* world, SageGuid guid) {
    uint32_t mask = world->guid_map_capacity - 1u;
    uint32_t pos = (uint32_t)(sage_guid_hash(guid) & (uint64_t)mask);
    uint32_t i;

    for (i = 0u; i < world->guid_map_capacity; ++i) {
        SageGuidMapSlot* slot = &world->guid_map[(pos + i) & mask];
        if (sage_guid_is_null(slot->guid)) return;
        if (slot->index != UINT32_MAX && sage_guid_equal(slot->guid, guid)) {
            slot->index = UINT32_MAX; /* tombstone: guid stays for probe chains */
            return;
        }
    }
}

static SageEntity entity_create_internal(SageWorld* world, SageGuid guid) {
    uint32_t index;
    if (!world || world->stepping || world->free_count == 0) return SAGE_NULL_ENTITY;
    if (sage_guid_is_null(guid)) return SAGE_NULL_ENTITY;
    if (guid_map_find(world, guid) != UINT32_MAX) return SAGE_NULL_ENTITY;

    index = world->free_indices[--world->free_count];
    world->alive[index] = 1;
    world->live_entities++;
    world->entity_guids[index] = guid;
    if (guid_map_insert(world, guid, index) != SAGE_OK) {
        world->entity_guids[index] = sage_guid_null();
        world->alive[index] = 0;
        world->free_indices[world->free_count++] = index;
        world->live_entities--;
        return SAGE_NULL_ENTITY;
    }
    return make_entity(index, world->generations[index]);
}

SageEntity sage_ecs_entity_create(SageWorld* world) {
    uint32_t attempt;
    if (!world) return SAGE_NULL_ENTITY;
    for (attempt = 0u; attempt < 4u; ++attempt) {
        SageGuid guid = sage_guid_random(&world->guid_rng);
        if (guid_map_find(world, guid) == UINT32_MAX)
            return entity_create_internal(world, guid);
    }
    return SAGE_NULL_ENTITY;
}

SageEntity sage_ecs_entity_create_with_guid(SageWorld* world, SageGuid guid) {
    return entity_create_internal(world, guid);
}

SageGuid sage_ecs_entity_guid(const SageWorld* world, SageEntity entity) {
    if (!world_entity_valid(world, entity)) return sage_guid_null();
    return world->entity_guids[SAGE_ENTITY_INDEX(entity)];
}

SageEntity sage_ecs_entity_find_by_guid(const SageWorld* world, SageGuid guid) {
    uint32_t index;
    if (!world || sage_guid_is_null(guid)) return SAGE_NULL_ENTITY;
    index = guid_map_find(world, guid);
    if (index == UINT32_MAX || !world->alive[index]) return SAGE_NULL_ENTITY;
    return make_entity(index, world->generations[index]);
}

/* =========================================================================
 * Hierarchy structural maintenance
 * =========================================================================*/
static void hierarchy_unlink(SageWorld* world, SageEntity entity, SageHierarchy* eh) {
    SageEntity parent = eh->parent;
    SageHierarchy* ph;
    if (parent == SAGE_NULL_ENTITY) return;
    ph = (SageHierarchy*)component_slot(world, parent, SAGE_POOL_HIERARCHY);
    if (!ph) return;
    if (ph->first_child == entity) {
        ph->first_child = eh->next_sibling;
    } else {
        SageEntity sib = ph->first_child;
        SageHierarchy* sh = (SageHierarchy*)component_slot(world, sib, SAGE_POOL_HIERARCHY);
        while (sh && sh->next_sibling != entity) {
            sib = sh->next_sibling;
            sh = (SageHierarchy*)component_slot(world, sib, SAGE_POOL_HIERARCHY);
        }
        if (sh) sh->next_sibling = eh->next_sibling;
    }
}

/* Children survive their parent's destruction: reparented to the grandparent
 * (or root) in sibling order, then the dead entity is unlinked. */
static void hierarchy_repair_on_destroy(SageWorld* world, SageEntity entity) {
    SageHierarchy* eh = (SageHierarchy*)component_slot(world, entity, SAGE_POOL_HIERARCHY);
    SageEntity parent, child;
    if (!eh) return;
    parent = eh->parent;
    child = eh->first_child;
    while (child != SAGE_NULL_ENTITY) {
        SageHierarchy* ch = (SageHierarchy*)component_slot(world, child, SAGE_POOL_HIERARCHY);
        SageEntity next;
        if (!ch) break;
        next = ch->next_sibling;
        ch->parent = parent;
        ch->next_sibling = SAGE_NULL_ENTITY;
        if (parent != SAGE_NULL_ENTITY) {
            SageHierarchy* ph = (SageHierarchy*)component_slot(world, parent, SAGE_POOL_HIERARCHY);
            if (ph) {
                if (ph->first_child == SAGE_NULL_ENTITY) {
                    ph->first_child = child;
                } else {
                    SageEntity tail = ph->first_child;
                    SageHierarchy* th = (SageHierarchy*)component_slot(world, tail, SAGE_POOL_HIERARCHY);
                    while (th && th->next_sibling != SAGE_NULL_ENTITY) {
                        tail = th->next_sibling;
                        th = (SageHierarchy*)component_slot(world, tail, SAGE_POOL_HIERARCHY);
                    }
                    if (th) th->next_sibling = child;
                }
            }
        }
        child = next;
    }
    eh->first_child = SAGE_NULL_ENTITY;
    hierarchy_unlink(world, entity, eh);
}

SageResult sage_ecs_set_parent(SageWorld* world, SageEntity entity, SageEntity parent) {
    SageHierarchy init;
    SageHierarchy* eh;
    SageEntity cur, old_parent;

    if (!world) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    if (parent != SAGE_NULL_ENTITY && !world_entity_valid(world, parent))
        return SAGE_ERR_INVALID_ENTITY;
    if (parent == entity) return SAGE_ERR_ARGUMENT;
    if (world->stepping) return SAGE_ERR_BUSY;

    /* Cycle check: the entity must not be an ancestor of the new parent. */
    cur = parent;
    while (cur != SAGE_NULL_ENTITY) {
        const SageHierarchy* ch = (const SageHierarchy*)component_get(world, cur, SAGE_POOL_HIERARCHY);
        if (cur == entity) return SAGE_ERR_ARGUMENT;
        cur = ch ? ch->parent : SAGE_NULL_ENTITY;
    }

    if (!component_get(world, entity, SAGE_POOL_HIERARCHY)) {
        SageResult r;
        init.parent = SAGE_NULL_ENTITY;
        init.first_child = SAGE_NULL_ENTITY;
        init.next_sibling = SAGE_NULL_ENTITY;
        r = component_set(world, entity, SAGE_POOL_HIERARCHY, &init, sizeof(init));
        if (r != SAGE_OK) return r;
    }
    eh = (SageHierarchy*)component_slot(world, entity, SAGE_POOL_HIERARCHY);
    old_parent = eh->parent;
    if (old_parent == parent) return SAGE_OK;

    hierarchy_unlink(world, entity, eh);
    eh->parent = parent;
    eh->next_sibling = SAGE_NULL_ENTITY;
    if (parent != SAGE_NULL_ENTITY) {
        SageHierarchy* ph;
        if (!component_get(world, parent, SAGE_POOL_HIERARCHY)) {
            SageResult r;
            init.parent = SAGE_NULL_ENTITY;
            init.first_child = SAGE_NULL_ENTITY;
            init.next_sibling = SAGE_NULL_ENTITY;
            r = component_set(world, parent, SAGE_POOL_HIERARCHY, &init, sizeof(init));
            if (r != SAGE_OK) return r;
            eh = (SageHierarchy*)component_slot(world, entity, SAGE_POOL_HIERARCHY);
        }
        ph = (SageHierarchy*)component_slot(world, parent, SAGE_POOL_HIERARCHY);
        eh->next_sibling = ph->first_child;
        ph->first_child = entity;
    }
    return SAGE_OK;
}

const SageHierarchy* sage_ecs_hierarchy_get(const SageWorld* world, SageEntity entity) {
    return (const SageHierarchy*)component_get(world, entity, SAGE_POOL_HIERARCHY);
}

SageResult sage_ecs_hierarchy_view(SageWorld* world, SageHierarchyView* out_view) {
    if (!out_view) return SAGE_ERR_ARGUMENT;
    return component_view(world, SAGE_POOL_HIERARCHY, out_view,
                          offsetof(SageHierarchyView, entities),
                          offsetof(SageHierarchyView, components),
                          offsetof(SageHierarchyView, count));
}

/* =========================================================================
 * Cold entity metadata: labels, tags, persistent asset references
 * =========================================================================*/
static SageEntityMeta* meta_find(const SageWorld* world, uint32_t index) {
    uint32_t i;
    for (i = 0u; i < world->meta_count; ++i)
        if (world->meta[i].index == index) return &world->meta[i];
    return NULL;
}

static SageEntityMeta* meta_ensure(SageWorld* world, uint32_t index) {
    SageEntityMeta* meta = meta_find(world, index);
    if (meta) return meta;
    if (world->meta_count == world->meta_capacity) {
        uint32_t capacity = world->meta_capacity ? world->meta_capacity * 2u : 8u;
        SageEntityMeta* grown;
        if (capacity < world->meta_capacity ||
            (size_t)capacity > ((size_t)-1) / sizeof(*grown))
            return NULL;
        grown = (SageEntityMeta*)sage_realloc(&world->allocator, world->meta,
                                              (size_t)capacity * sizeof(*grown));
        if (!grown) return NULL;
        world->meta = grown;
        world->meta_capacity = capacity;
    }
    meta = &world->meta[world->meta_count++];
    memset(meta, 0, sizeof(*meta));
    meta->index = index;
    return meta;
}

static void meta_remove(SageWorld* world, uint32_t index) {
    uint32_t i;
    for (i = 0u; i < world->meta_count; ++i) {
        if (world->meta[i].index == index) {
            entity_meta_clear(world, &world->meta[i]);
            if (i + 1u < world->meta_count)
                world->meta[i] = world->meta[world->meta_count - 1u];
            world->meta_count--;
            return;
        }
    }
}

static char* meta_strdup(SageWorld* world, const char* text) {
    size_t len = strlen(text) + 1u;
    char* copy = (char*)sage_alloc(&world->allocator, len);
    if (copy) memcpy(copy, text, len);
    return copy;
}

SageResult sage_ecs_entity_set_label(SageWorld* world, SageEntity entity, const char* label) {
    SageEntityMeta* meta;
    char* copy;

    if (!world) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    if (world->stepping) return SAGE_ERR_BUSY;
    if (!label || !label[0]) {
        meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
        if (meta) {
            sage_free(&world->allocator, meta->label);
            meta->label = NULL;
        }
        return SAGE_OK;
    }
    meta = meta_ensure(world, SAGE_ENTITY_INDEX(entity));
    if (!meta) return SAGE_ERR_NOMEM;
    copy = meta_strdup(world, label);
    if (!copy) return SAGE_ERR_NOMEM;
    sage_free(&world->allocator, meta->label);
    meta->label = copy;
    return SAGE_OK;
}

const char* sage_ecs_entity_label(const SageWorld* world, SageEntity entity) {
    const SageEntityMeta* meta;
    if (!world_entity_valid(world, entity)) return NULL;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    return meta ? meta->label : NULL;
}

SageResult sage_ecs_entity_add_tag(SageWorld* world, SageEntity entity, const char* tag) {
    SageEntityMeta* meta;
    char* copy;
    uint32_t i;

    if (!world || !tag || !tag[0]) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    if (world->stepping) return SAGE_ERR_BUSY;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    if (meta) {
        for (i = 0u; i < meta->tag_count; ++i)
            if (strcmp(meta->tags[i], tag) == 0) return SAGE_OK;
    }
    meta = meta_ensure(world, SAGE_ENTITY_INDEX(entity));
    if (!meta) return SAGE_ERR_NOMEM;
    if (meta->tag_count == meta->tag_capacity) {
        uint32_t capacity = meta->tag_capacity ? meta->tag_capacity * 2u : 4u;
        char** grown;
        if (capacity < meta->tag_capacity ||
            (size_t)capacity > ((size_t)-1) / sizeof(*grown))
            return SAGE_ERR_LIMIT;
        grown = (char**)sage_realloc(&world->allocator, meta->tags,
                                     (size_t)capacity * sizeof(*grown));
        if (!grown) return SAGE_ERR_NOMEM;
        meta->tags = grown;
        meta->tag_capacity = capacity;
    }
    copy = meta_strdup(world, tag);
    if (!copy) return SAGE_ERR_NOMEM;
    meta->tags[meta->tag_count++] = copy;
    return SAGE_OK;
}

SageResult sage_ecs_entity_remove_tag(SageWorld* world, SageEntity entity, const char* tag) {
    SageEntityMeta* meta;
    uint32_t i;

    if (!world || !tag || !tag[0]) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    if (world->stepping) return SAGE_ERR_BUSY;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    if (!meta) return SAGE_ERR_NOT_FOUND;
    for (i = 0u; i < meta->tag_count; ++i) {
        if (strcmp(meta->tags[i], tag) == 0) {
            sage_free(&world->allocator, meta->tags[i]);
            if (i + 1u < meta->tag_count)
                memmove(&meta->tags[i], &meta->tags[i + 1u],
                        (size_t)(meta->tag_count - i - 1u) * sizeof(*meta->tags));
            meta->tag_count--;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

int sage_ecs_entity_has_tag(const SageWorld* world, SageEntity entity, const char* tag) {
    const SageEntityMeta* meta;
    uint32_t i;
    if (!world || !tag || !world_entity_valid(world, entity)) return 0;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    if (!meta) return 0;
    for (i = 0u; i < meta->tag_count; ++i)
        if (strcmp(meta->tags[i], tag) == 0) return 1;
    return 0;
}

uint32_t sage_ecs_entity_tag_count(const SageWorld* world, SageEntity entity) {
    const SageEntityMeta* meta;
    if (!world_entity_valid(world, entity)) return 0u;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    return meta ? meta->tag_count : 0u;
}

const char* sage_ecs_entity_tag(const SageWorld* world, SageEntity entity, uint32_t index) {
    const SageEntityMeta* meta;
    if (!world_entity_valid(world, entity)) return NULL;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    if (!meta || index >= meta->tag_count) return NULL;
    return meta->tags[index];
}

SageResult sage_ecs_asset_ref_set(SageWorld* world, SageEntity entity, const SageAssetRef* ref) {
    SageEntityMeta* meta;
    uint32_t i;

    if (!world || !ref) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    if (world->stepping) return SAGE_ERR_BUSY;
    if (sage_guid_is_null(ref->guid)) {
        SageResult r = sage_ecs_asset_ref_remove(world, entity, ref->kind, ref->slot);
        return (r == SAGE_ERR_NOT_FOUND) ? SAGE_OK : r;
    }
    meta = meta_ensure(world, SAGE_ENTITY_INDEX(entity));
    if (!meta) return SAGE_ERR_NOMEM;
    for (i = 0u; i < meta->ref_count; ++i) {
        if (meta->refs[i].kind == ref->kind && meta->refs[i].slot == ref->slot) {
            meta->refs[i].guid = ref->guid;
            return SAGE_OK;
        }
    }
    if (meta->ref_count == meta->ref_capacity) {
        uint32_t capacity = meta->ref_capacity ? meta->ref_capacity * 2u : 4u;
        SageAssetRef* grown;
        if (capacity < meta->ref_capacity ||
            (size_t)capacity > ((size_t)-1) / sizeof(*grown))
            return SAGE_ERR_LIMIT;
        grown = (SageAssetRef*)sage_realloc(&world->allocator, meta->refs,
                                            (size_t)capacity * sizeof(*grown));
        if (!grown) return SAGE_ERR_NOMEM;
        meta->refs = grown;
        meta->ref_capacity = capacity;
    }
    meta->refs[meta->ref_count++] = *ref;
    return SAGE_OK;
}

SageResult sage_ecs_asset_ref_remove(SageWorld* world, SageEntity entity,
                                     uint32_t kind, uint32_t slot) {
    SageEntityMeta* meta;
    uint32_t i;

    if (!world) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    if (world->stepping) return SAGE_ERR_BUSY;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    if (!meta) return SAGE_ERR_NOT_FOUND;
    for (i = 0u; i < meta->ref_count; ++i) {
        if (meta->refs[i].kind == kind && meta->refs[i].slot == slot) {
            if (i + 1u < meta->ref_count)
                memmove(&meta->refs[i], &meta->refs[i + 1u],
                        (size_t)(meta->ref_count - i - 1u) * sizeof(*meta->refs));
            meta->ref_count--;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

uint32_t sage_ecs_asset_ref_count(const SageWorld* world, SageEntity entity) {
    const SageEntityMeta* meta;
    if (!world_entity_valid(world, entity)) return 0u;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    return meta ? meta->ref_count : 0u;
}

SageResult sage_ecs_asset_ref_get(const SageWorld* world, SageEntity entity,
                                  uint32_t index, SageAssetRef* out_ref) {
    const SageEntityMeta* meta;
    if (!world || !out_ref) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    meta = meta_find(world, SAGE_ENTITY_INDEX(entity));
    if (!meta || index >= meta->ref_count) return SAGE_ERR_NOT_FOUND;
    *out_ref = meta->refs[index];
    return SAGE_OK;
}

SageResult sage_ecs_world_set_clock(SageWorld* world,
                                    float fixed_step_seconds,
                                    uint64_t frame_index,
                                    uint64_t simulation_tick) {
    if (!world) return SAGE_ERR_ARGUMENT;
    if (world->stepping) return SAGE_ERR_BUSY;
    if (!isfinite(fixed_step_seconds) || fixed_step_seconds <= 0.0f)
        return SAGE_ERR_ARGUMENT;
    world->fixed_step_seconds = fixed_step_seconds;
    world->frame_index = frame_index;
    world->simulation_tick = simulation_tick;
    world->accumulator_seconds = 0.0;
    world->last_frame_delta_seconds = 0.0f;
    world->last_fixed_steps = 0u;
    return SAGE_OK;
}

SageResult sage_ecs_entity_destroy(SageWorld* world, SageEntity entity) {
    uint32_t index;
    uint32_t generation;
    uint32_t i;
    SageGuid guid;

    if (!world) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    if (world->stepping) return SAGE_ERR_BUSY;

    index = SAGE_ENTITY_INDEX(entity);
    hierarchy_repair_on_destroy(world, entity);
    guid = world->entity_guids[index];
    if (!sage_guid_is_null(guid)) guid_map_remove(world, guid);
    world->entity_guids[index] = sage_guid_null();
    meta_remove(world, index);
    for (i = 0; i < SAGE_POOL_COUNT; ++i)
        pool_remove_if_present(&world->pools[i], entity);

    world->alive[index] = 0;
    generation = (world->generations[index] + 1u) & SAGE_ENTITY_GENERATION_MASK;
    if (generation == 0) generation = 1;
    world->generations[index] = (uint16_t)generation;
    world->free_indices[world->free_count++] = index;
    world->live_entities--;
    return SAGE_OK;
}

int sage_ecs_entity_alive(const SageWorld* world, SageEntity entity) {
    return world_entity_valid(world, entity);
}

uint32_t sage_ecs_entity_count(const SageWorld* world) {
    return world ? world->live_entities : 0;
}

uint32_t sage_ecs_entity_snapshot(const SageWorld* world,
                                  SageEntity* out_entities,
                                  uint32_t capacity) {
    uint32_t index;
    uint32_t written = 0u;

    if (!world) return 0u;
    for (index = 1u; index <= world->max_entities; ++index) {
        if (!world->alive[index]) continue;
        if (out_entities && written < capacity)
            out_entities[written++] = make_entity(index, world->generations[index]);
    }
    return world->live_entities;
}

int sage_ecs_world_is_advancing(const SageWorld* world) {
    return world ? world->stepping : 0;
}

void sage_transform_identity(SageTransform* transform) {
    if (!transform) return;
    memset(transform, 0, sizeof(*transform));
    transform->rotation_xyzw[3] = 1.0f;
    transform->scale[0] = 1.0f;
    transform->scale[1] = 1.0f;
    transform->scale[2] = 1.0f;
}

static float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

void sage_transform_lerp(const SageTransform* a,
                         const SageTransform* b,
                         float t,
                         SageTransform* out) {
    float qb[4];
    float q[4];
    float dot = 0.0f;
    float length_sq = 0.0f;
    int i;

    if (!a || !b || !out) return;
    if (!(t > 0.0f)) t = 0.0f; /* Also maps NaN to 0. */
    if (t > 1.0f) t = 1.0f;

    for (i = 0; i < 4; ++i) {
        qb[i] = b->rotation_xyzw[i];
        dot += a->rotation_xyzw[i] * qb[i];
    }
    if (dot < 0.0f) {
        for (i = 0; i < 4; ++i) qb[i] = -qb[i];
    }
    for (i = 0; i < 4; ++i) {
        q[i] = lerpf(a->rotation_xyzw[i], qb[i], t);
        length_sq += q[i] * q[i];
    }
    if (length_sq > 1e-12f) {
        const float inv_length = 1.0f / sqrtf(length_sq);
        for (i = 0; i < 4; ++i) q[i] *= inv_length;
    } else {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
    }

    for (i = 0; i < 3; ++i) {
        out->position_m[i] = lerpf(a->position_m[i], b->position_m[i], t);
        out->scale[i] = lerpf(a->scale[i], b->scale[i], t);
    }
    for (i = 0; i < 4; ++i) out->rotation_xyzw[i] = q[i];
}

/* Hamilton product, x/y/z/w order. out must not alias a or b. */
static void quat_mul(const float a[4], const float b[4], float out[4]) {
    out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

static void quat_normalize(float q[4]) {
    float len_sq = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (len_sq > 1e-12f) {
        const float inv = 1.0f / sqrtf(len_sq);
        q[0] *= inv; q[1] *= inv; q[2] *= inv; q[3] *= inv;
    } else {
        q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f;
    }
}

/* Rotates v by unit quaternion q (v' = q v q*). out may alias v. */
static void quat_rotate(const float q[4], const float v[3], float out[3]) {
    float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

static void quat_conj_rotate(const float q[4], const float v[3], float out[3]) {
    float cq[4];
    cq[0] = -q[0]; cq[1] = -q[1]; cq[2] = -q[2]; cq[3] = q[3];
    quat_rotate(cq, v, out);
}

void sage_transform_mul(const SageTransform* a, const SageTransform* b, SageTransform* out) {
    SageTransform result;
    float scaled_pos[3];
    float rotated_pos[3];
    int i;

    if (!a || !b || !out) return;
    for (i = 0; i < 3; ++i)
        scaled_pos[i] = a->scale[i] * b->position_m[i];
    quat_rotate(a->rotation_xyzw, scaled_pos, rotated_pos);
    for (i = 0; i < 3; ++i) {
        result.position_m[i] = a->position_m[i] + rotated_pos[i];
        result.scale[i] = a->scale[i] * b->scale[i];
    }
    quat_mul(a->rotation_xyzw, b->rotation_xyzw, result.rotation_xyzw);
    quat_normalize(result.rotation_xyzw);
    *out = result;
}

static SageResult transform_world_rec(const SageWorld* world,
                                      SageEntity entity,
                                      SageTransform* out_world,
                                      uint32_t depth) {
    const SageTransform* local;
    const SageHierarchy* hierarchy;
    SageTransform parent_world;
    SageResult result;

    if (depth > SAGE_MAX_HIERARCHY_DEPTH) return SAGE_ERR_LIMIT;
    local = sage_ecs_transform_get(world, entity);
    hierarchy = sage_ecs_hierarchy_get(world, entity);
    if (hierarchy && hierarchy->parent != SAGE_NULL_ENTITY) {
        result = transform_world_rec(world, hierarchy->parent, &parent_world, depth + 1u);
        if (result != SAGE_OK) return result;
        if (local) sage_transform_mul(&parent_world, local, out_world);
        else *out_world = parent_world;
    } else {
        if (local) *out_world = *local;
        else sage_transform_identity(out_world);
    }
    return SAGE_OK;
}

SageResult sage_ecs_transform_world_get(const SageWorld* world,
                                        SageEntity entity,
                                        SageTransform* out_world) {
    if (!world || !out_world) return SAGE_ERR_ARGUMENT;
    if (!world_entity_valid(world, entity)) return SAGE_ERR_INVALID_ENTITY;
    return transform_world_rec(world, entity, out_world, 0u);
}

#define SAGE_DEFINE_COMPONENT_API(name, type, view_type, pool_id) \
    SageResult sage_ecs_##name##_set(SageWorld* world, SageEntity entity, \
                                     const type* component) { \
        return component_set(world, entity, pool_id, component, sizeof(*component)); \
    } \
    SageResult sage_ecs_##name##_remove(SageWorld* world, SageEntity entity) { \
        return component_remove(world, entity, pool_id); \
    } \
    const type* sage_ecs_##name##_get(const SageWorld* world, SageEntity entity) { \
        return (const type*)component_get(world, entity, pool_id); \
    } \
    SageResult sage_ecs_##name##_view(SageWorld* world, view_type* out_view) { \
        if (!out_view) return SAGE_ERR_ARGUMENT; \
        return component_view(world, pool_id, out_view, \
                             offsetof(view_type, entities), \
                             offsetof(view_type, components), \
                             offsetof(view_type, count)); \
    }

SAGE_DEFINE_COMPONENT_API(transform, SageTransform, SageTransformView,
                          SAGE_POOL_TRANSFORM)
SAGE_DEFINE_COMPONENT_API(render_binding, SageRenderBinding, SageRenderBindingView,
                          SAGE_POOL_RENDER_BINDING)
SAGE_DEFINE_COMPONENT_API(physics_body, SagePhysicsBody, SagePhysicsBodyView,
                          SAGE_POOL_PHYSICS_BODY)
SAGE_DEFINE_COMPONENT_API(audio_trigger, SageAudioTrigger, SageAudioTriggerView,
                          SAGE_POOL_AUDIO_TRIGGER)

#undef SAGE_DEFINE_COMPONENT_API

SageResult sage_ecs_system_register(SageWorld* world,
                                    SageSystemPhase phase,
                                    SageSystemFn function,
                                    void* user_data) {
    SageSystemList* list;
    SageSystemEntry* entries;
    uint32_t capacity;

    if (!world || !function || (unsigned)phase >= (unsigned)SAGE_PHASE_COUNT)
        return SAGE_ERR_ARGUMENT;
    if (world->stepping) return SAGE_ERR_BUSY;

    list = &world->systems[phase];
    if (list->count == list->capacity) {
        capacity = list->capacity ? list->capacity * 2u : 4u;
        if (capacity < list->capacity ||
            (size_t)capacity > ((size_t)-1) / sizeof(*entries))
            return SAGE_ERR_LIMIT;
        entries = (SageSystemEntry*)sage_realloc(&world->allocator, list->entries,
                                                 (size_t)capacity * sizeof(*entries));
        if (!entries) return SAGE_ERR_NOMEM;
        list->entries = entries;
        list->capacity = capacity;
    }
    list->entries[list->count].function = function;
    list->entries[list->count].user_data = user_data;
    list->count++;
    return SAGE_OK;
}

SageResult sage_ecs_system_unregister(SageWorld* world,
                                      SageSystemPhase phase,
                                      SageSystemFn function,
                                      void* user_data) {
    SageSystemList* list;
    uint32_t i;

    if (!world || !function || (unsigned)phase >= (unsigned)SAGE_PHASE_COUNT)
        return SAGE_ERR_ARGUMENT;
    if (world->stepping) return SAGE_ERR_BUSY;

    list = &world->systems[phase];
    for (i = 0; i < list->count; ++i) {
        if (list->entries[i].function == function &&
            list->entries[i].user_data == user_data) {
            if (i + 1u < list->count) {
                memmove(&list->entries[i], &list->entries[i + 1u],
                        (size_t)(list->count - i - 1u) * sizeof(*list->entries));
            }
            list->count--;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

static void run_phase(SageWorld* world,
                      SageSystemPhase phase,
                      float delta_seconds,
                      float interpolation) {
    SageSystemList* list = &world->systems[phase];
    SageSystemContext context;
    uint32_t i;

    context.phase = phase;
    context.delta_seconds = delta_seconds;
    context.interpolation = interpolation;
    context.frame_index = world->frame_index;
    context.simulation_tick = world->simulation_tick;
    for (i = 0; i < list->count; ++i)
        list->entries[i].function(world, &context, list->entries[i].user_data);
}

SageResult sage_ecs_advance(SageWorld* world, float frame_delta_seconds) {
    double fixed_step;
    double max_accumulated;
    double accepted_delta;
    uint32_t fixed_steps = 0;

    if (!world || !isfinite(frame_delta_seconds) || frame_delta_seconds < 0.0f)
        return SAGE_ERR_ARGUMENT;
    if (world->stepping) return SAGE_ERR_BUSY;

    world->stepping = 1;
    world->frame_index++;
    if (frame_delta_seconds > world->max_frame_delta_seconds)
        frame_delta_seconds = world->max_frame_delta_seconds;
    world->last_frame_delta_seconds = frame_delta_seconds;
    run_phase(world, SAGE_PHASE_INPUT, frame_delta_seconds, 0.0f);

    fixed_step = (double)world->fixed_step_seconds;
    max_accumulated = fixed_step * world->max_fixed_steps_per_frame;
    accepted_delta = (double)frame_delta_seconds;
    if (accepted_delta > max_accumulated) accepted_delta = max_accumulated;
    world->accumulator_seconds += accepted_delta;

    while (world->accumulator_seconds + fixed_step * 0.000001 >= fixed_step &&
           fixed_steps < world->max_fixed_steps_per_frame) {
        world->accumulator_seconds -= fixed_step;
        if (world->accumulator_seconds < 0.0) world->accumulator_seconds = 0.0;
        {
            SageComponentPool* transforms = &world->pools[SAGE_POOL_TRANSFORM];
            if (transforms->shadow && transforms->count) {
                memcpy(transforms->shadow, transforms->components,
                       (size_t)transforms->count * transforms->component_size);
            }
        }
        run_phase(world, SAGE_PHASE_FIXED_UPDATE,
                  world->fixed_step_seconds,
                  0.0f);
        world->simulation_tick++;
        fixed_steps++;
    }
    world->last_fixed_steps = fixed_steps;

    run_phase(world, SAGE_PHASE_EVENTS, frame_delta_seconds, 0.0f);
    run_phase(world, SAGE_PHASE_RENDER, frame_delta_seconds,
              (float)(world->accumulator_seconds / fixed_step));
    world->stepping = 0;
    return SAGE_OK;
}

uint64_t sage_ecs_frame_index(const SageWorld* world) {
    return world ? world->frame_index : 0;
}

uint64_t sage_ecs_simulation_tick(const SageWorld* world) {
    return world ? world->simulation_tick : 0;
}

float sage_ecs_interpolation(const SageWorld* world) {
    if (!world || world->fixed_step_seconds <= 0.0f) return 0.0f;
    return (float)(world->accumulator_seconds / world->fixed_step_seconds);
}

SageResult sage_ecs_transform_previous_view(SageWorld* world, SageTransformView* out_view) {
    SageComponentPool* pool;
    if (!world || !out_view) return SAGE_ERR_ARGUMENT;
    pool = &world->pools[SAGE_POOL_TRANSFORM];
    out_view->entities = pool->shadow ? pool->entities : NULL;
    out_view->components = (SageTransform*)pool->shadow;
    out_view->count = pool->shadow ? pool->count : 0u;
    return SAGE_OK;
}

float sage_ecs_last_frame_delta(const SageWorld* world) {
    return world ? world->last_frame_delta_seconds : 0.0f;
}

uint32_t sage_ecs_last_fixed_steps(const SageWorld* world) {
    return world ? world->last_fixed_steps : 0u;
}

float sage_ecs_fixed_step(const SageWorld* world) {
    return world ? world->fixed_step_seconds : 0.0f;
}

/* =========================================================================
 * S5 deterministic tick snapshots
 * =========================================================================*/
#define SAGE_ECS_SNAP_MAGIC "SAGEECS1"
#define SAGE_ECS_SNAP_VERSION 1u

typedef struct SnapBuf {
    uint8_t* data;
    size_t size;
    size_t capacity;
    const SageAllocator* allocator;
    int failed;
} SnapBuf;

static void snap_put(SnapBuf* b, const void* src, size_t n) {
    if (b->failed || n == 0u) return;
    if (b->size + n > b->capacity) {
        size_t cap = b->capacity ? b->capacity : 4096u;
        uint8_t* grown;
        while (cap < b->size + n) cap *= 2u;
        grown = (uint8_t*)sage_realloc(b->allocator, b->data, cap);
        if (!grown) { b->failed = 1; return; }
        b->data = grown;
        b->capacity = cap;
    }
    memcpy(b->data + b->size, src, n);
    b->size += n;
}

static void snap_u8(SnapBuf* b, uint8_t v) { snap_put(b, &v, 1u); }
static void snap_u16(SnapBuf* b, uint16_t v) { snap_put(b, &v, 2u); }
static void snap_u32(SnapBuf* b, uint32_t v) { snap_put(b, &v, 4u); }
static void snap_u64(SnapBuf* b, uint64_t v) { snap_put(b, &v, 8u); }
static void snap_f32(SnapBuf* b, float v) { snap_put(b, &v, 4u); }
static void snap_f64(SnapBuf* b, double v) { snap_put(b, &v, 8u); }

typedef struct SnapReader {
    const uint8_t* data;
    size_t size;
    size_t pos;
    int failed;
} SnapReader;

static const void* snap_read(SnapReader* r, size_t n) {
    const void* p;
    if (r->failed || r->pos + n > r->size) { r->failed = 1; return NULL; }
    p = r->data + r->pos;
    r->pos += n;
    return p;
}

static uint8_t read_u8(SnapReader* r) {
    const uint8_t* p = (const uint8_t*)snap_read(r, 1u);
    return p ? *p : 0u;
}
static uint16_t read_u16(SnapReader* r) {
    const uint16_t* p = (const uint16_t*)snap_read(r, 2u);
    uint16_t v = 0u;
    if (p) memcpy(&v, p, 2u);
    return v;
}
static uint32_t read_u32(SnapReader* r) {
    const uint8_t* p = (const uint8_t*)snap_read(r, 4u);
    uint32_t v = 0u;
    if (p) memcpy(&v, p, 4u);
    return v;
}
static uint64_t read_u64(SnapReader* r) {
    const uint8_t* p = (const uint8_t*)snap_read(r, 8u);
    uint64_t v = 0u;
    if (p) memcpy(&v, p, 8u);
    return v;
}
static float read_f32(SnapReader* r) {
    const uint8_t* p = (const uint8_t*)snap_read(r, 4u);
    float v = 0.0f;
    if (p) memcpy(&v, p, 4u);
    return v;
}
static double read_f64(SnapReader* r) {
    const uint8_t* p = (const uint8_t*)snap_read(r, 8u);
    double v = 0.0;
    if (p) memcpy(&v, p, 8u);
    return v;
}

SageResult sage_ecs_world_snapshot(const SageWorld* world,
                                   const SageAllocator* allocator,
                                   uint8_t** out_bytes, size_t* out_size) {
    SnapBuf b;
    uint32_t i, p, m;

    if (!world || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL;
    *out_size = 0u;
    memset(&b, 0, sizeof(b));
    b.allocator = allocator;

    snap_put(&b, SAGE_ECS_SNAP_MAGIC, 8u);
    snap_u32(&b, SAGE_ECS_SNAP_VERSION);
    snap_u32(&b, world->max_entities);
    snap_f32(&b, world->fixed_step_seconds);
    snap_u32(&b, world->max_fixed_steps_per_frame);
    snap_f32(&b, world->max_frame_delta_seconds);
    snap_u32(&b, world->live_entities);
    snap_u64(&b, world->frame_index);
    snap_u64(&b, world->simulation_tick);
    snap_f64(&b, world->accumulator_seconds);
    snap_f32(&b, world->last_frame_delta_seconds);
    snap_u32(&b, world->last_fixed_steps);
    snap_u64(&b, world->guid_rng.state);
    snap_u32(&b, world->free_count);
    snap_u32(&b, world->meta_count);

    snap_put(&b, world->generations, ((size_t)world->max_entities + 1u) * sizeof(uint16_t));
    snap_put(&b, world->alive, ((size_t)world->max_entities + 1u) * sizeof(uint8_t));
    snap_put(&b, world->free_indices, (size_t)world->max_entities * sizeof(uint32_t));
    snap_put(&b, world->entity_guids, ((size_t)world->max_entities + 1u) * sizeof(SageGuid));

    for (p = 0u; p < SAGE_POOL_COUNT; ++p) {
        const SageComponentPool* pool = &world->pools[p];
        snap_u32(&b, pool->count);
        if (pool->count > 0u) {
            snap_put(&b, pool->entities, (size_t)pool->count * sizeof(SageEntity));
            snap_put(&b, pool->components, (size_t)pool->count * pool->component_size);
            if (pool->shadow)
                snap_put(&b, pool->shadow, (size_t)pool->count * pool->component_size);
        }
    }

    for (m = 0u; m < world->meta_count; ++m) {
        const SageEntityMeta* meta = &world->meta[m];
        uint32_t t;
        snap_u32(&b, meta->index);
        if (meta->label) {
            uint32_t len = (uint32_t)strlen(meta->label);
            snap_u32(&b, len);
            snap_put(&b, meta->label, len);
        } else {
            snap_u32(&b, 0u);
        }
        snap_u32(&b, meta->tag_count);
        for (t = 0u; t < meta->tag_count; ++t) {
            uint32_t len = (uint32_t)strlen(meta->tags[t]);
            snap_u32(&b, len);
            snap_put(&b, meta->tags[t], len);
        }
        snap_u32(&b, meta->ref_count);
        for (t = 0u; t < meta->ref_count; ++t) {
            snap_u64(&b, meta->refs[t].guid.lo);
            snap_u64(&b, meta->refs[t].guid.hi);
            snap_u32(&b, meta->refs[t].kind);
            snap_u32(&b, meta->refs[t].slot);
        }
    }

    if (b.failed) {
        sage_free(allocator, b.data);
        return SAGE_ERR_NOMEM;
    }
    *out_bytes = b.data;
    *out_size = b.size;
    return SAGE_OK;
}

SageResult sage_ecs_world_restore(SageWorld* world, const uint8_t* bytes, size_t size) {
    SnapReader r;
    uint32_t version, max_entities, live, free_count, meta_count, i, p, m;
    uint64_t rng_state;
    SageGuid* restored_guids = NULL;

    if (!world || !bytes) return SAGE_ERR_ARGUMENT;
    memset(&r, 0, sizeof(r));
    r.data = bytes;
    r.size = size;
    {
        const char* magic = (const char*)snap_read(&r, 8u);
        if (!magic || memcmp(magic, SAGE_ECS_SNAP_MAGIC, 8u) != 0) return SAGE_ERR_ARGUMENT;
    }
    version = read_u32(&r);
    max_entities = read_u32(&r);
    if (version != SAGE_ECS_SNAP_VERSION || max_entities != world->max_entities)
        return SAGE_ERR_ARGUMENT;

    world->fixed_step_seconds = read_f32(&r);
    world->max_fixed_steps_per_frame = read_u32(&r);
    world->max_frame_delta_seconds = read_f32(&r);
    live = read_u32(&r);
    world->frame_index = read_u64(&r);
    world->simulation_tick = read_u64(&r);
    world->accumulator_seconds = read_f64(&r);
    world->last_frame_delta_seconds = read_f32(&r);
    world->last_fixed_steps = read_u32(&r);
    rng_state = read_u64(&r);
    free_count = read_u32(&r);
    meta_count = read_u32(&r);
    if (r.failed || live > max_entities || free_count > max_entities ||
        meta_count > max_entities)
        return SAGE_ERR_ARGUMENT;
    world->live_entities = live;
    world->free_count = free_count;
    world->guid_rng.state = rng_state;
    world->stepping = 0;

    {
        const void* gens = snap_read(&r, ((size_t)max_entities + 1u) * sizeof(uint16_t));
        const void* alive = snap_read(&r, ((size_t)max_entities + 1u) * sizeof(uint8_t));
        const void* free_idx = snap_read(&r, (size_t)max_entities * sizeof(uint32_t));
        const void* guids = snap_read(&r, ((size_t)max_entities + 1u) * sizeof(SageGuid));
        if (r.failed) return SAGE_ERR_ARGUMENT;
        memcpy(world->generations, gens, ((size_t)max_entities + 1u) * sizeof(uint16_t));
        memcpy(world->alive, alive, ((size_t)max_entities + 1u) * sizeof(uint8_t));
        memcpy(world->free_indices, free_idx, (size_t)max_entities * sizeof(uint32_t));
        memcpy(world->entity_guids, guids, ((size_t)max_entities + 1u) * sizeof(SageGuid));
        restored_guids = world->entity_guids;
    }

    for (p = 0u; p < SAGE_POOL_COUNT; ++p) {
        SageComponentPool* pool = &world->pools[p];
        uint32_t count = read_u32(&r);
        size_t comp_size = pool->component_size;
        if (r.failed || count > max_entities) return SAGE_ERR_ARGUMENT;
        if (count > 0u) {
            const void* ents;
            const void* comps;
            const void* shadow = NULL;
            if (comp_size == 0u) {
                /* Pool never initialized in this world: derive stride from the
                 * canonical component sizes. */
                static const size_t canonical[SAGE_POOL_COUNT] = {
                    sizeof(SageTransform), sizeof(SageRenderBinding),
                    sizeof(SagePhysicsBody), sizeof(SageAudioTrigger),
                    sizeof(SageHierarchy)
                };
                comp_size = canonical[p];
            }
            ents = snap_read(&r, (size_t)count * sizeof(SageEntity));
            comps = snap_read(&r, (size_t)count * comp_size);
            if (pool->wants_shadow) shadow = snap_read(&r, (size_t)count * comp_size);
            if (r.failed) return SAGE_ERR_ARGUMENT;
            if (pool_init(pool, max_entities, comp_size, &world->allocator) != SAGE_OK)
                return SAGE_ERR_NOMEM;
            memcpy(pool->entities, ents, (size_t)count * sizeof(SageEntity));
            memcpy(pool->components, comps, (size_t)count * comp_size);
            if (pool->shadow && shadow)
                memcpy(pool->shadow, shadow, (size_t)count * comp_size);
            pool->count = count;
            memset(pool->sparse, 0, ((size_t)max_entities + 1u) * sizeof(uint32_t));
            for (i = 0u; i < count; ++i)
                pool->sparse[SAGE_ENTITY_INDEX(pool->entities[i])] = i + 1u;
        } else {
            pool->count = 0u;
            if (pool->sparse)
                memset(pool->sparse, 0, ((size_t)max_entities + 1u) * sizeof(uint32_t));
        }
    }

    /* Rebuild the GUID map from the restored per-index GUIDs. */
    sage_free(&world->allocator, world->guid_map);
    world->guid_map = (SageGuidMapSlot*)sage_calloc(&world->allocator,
                                                    SAGE_GUID_MAP_INITIAL_CAPACITY,
                                                    sizeof(*world->guid_map));
    if (!world->guid_map) return SAGE_ERR_NOMEM;
    world->guid_map_capacity = SAGE_GUID_MAP_INITIAL_CAPACITY;
    world->guid_map_used = 0u;
    for (i = 1u; i <= max_entities; ++i) {
        if (!world->alive[i] || sage_guid_is_null(restored_guids[i])) continue;
        if (guid_map_insert(world, restored_guids[i], i) != SAGE_OK) return SAGE_ERR_NOMEM;
    }

    /* Rebuild cold metadata. */
    for (m = 0u; m < world->meta_count; ++m) entity_meta_clear(world, &world->meta[m]);
    world->meta_count = 0u;
    for (m = 0u; m < meta_count; ++m) {
        uint32_t index = read_u32(&r);
        uint32_t label_len = read_u32(&r);
        uint32_t tag_count, ref_count, t;
        SageEntityMeta* meta;
        if (r.failed || index == 0u || index > max_entities) return SAGE_ERR_ARGUMENT;
        meta = meta_ensure(world, index);
        if (!meta) return SAGE_ERR_NOMEM;
        if (label_len > 0u) {
            const char* label = (const char*)snap_read(&r, label_len);
            if (r.failed) return SAGE_ERR_ARGUMENT;
            meta->label = (char*)sage_alloc(&world->allocator, (size_t)label_len + 1u);
            if (!meta->label) return SAGE_ERR_NOMEM;
            memcpy(meta->label, label, label_len);
            meta->label[label_len] = '\0';
        }
        tag_count = read_u32(&r);
        for (t = 0u; t < tag_count; ++t) {
            uint32_t len = read_u32(&r);
            const char* tag = (const char*)snap_read(&r, len);
            char* copy;
            if (r.failed) return SAGE_ERR_ARGUMENT;
            copy = (char*)sage_alloc(&world->allocator, (size_t)len + 1u);
            if (!copy) return SAGE_ERR_NOMEM;
            memcpy(copy, tag, len);
            copy[len] = '\0';
            if (meta->tag_count == meta->tag_capacity) {
                uint32_t cap = meta->tag_capacity ? meta->tag_capacity * 2u : 4u;
                char** grown = (char**)sage_realloc(&world->allocator, meta->tags,
                                                    (size_t)cap * sizeof(*grown));
                if (!grown) { sage_free(&world->allocator, copy); return SAGE_ERR_NOMEM; }
                meta->tags = grown;
                meta->tag_capacity = cap;
            }
            meta->tags[meta->tag_count++] = copy;
        }
        ref_count = read_u32(&r);
        for (t = 0u; t < ref_count; ++t) {
            SageAssetRef ref;
            ref.guid.lo = read_u64(&r);
            ref.guid.hi = read_u64(&r);
            ref.kind = read_u32(&r);
            ref.slot = read_u32(&r);
            if (r.failed) return SAGE_ERR_ARGUMENT;
            if (meta->ref_count == meta->ref_capacity) {
                uint32_t cap = meta->ref_capacity ? meta->ref_capacity * 2u : 4u;
                SageAssetRef* grown = (SageAssetRef*)sage_realloc(&world->allocator,
                                        meta->refs, (size_t)cap * sizeof(*grown));
                if (!grown) return SAGE_ERR_NOMEM;
                meta->refs = grown;
                meta->ref_capacity = cap;
            }
            meta->refs[meta->ref_count++] = ref;
        }
    }
    return r.failed ? SAGE_ERR_ARGUMENT : SAGE_OK;
}

/* =========================================================================
 * Entity picking: analytic ray vs colliders (local space, unit direction)
 * =========================================================================*/
static int pick_slab(const float lo[3], const float ld[3], const float half[3],
                     float max_t, float* out_t, float out_normal[3]) {
    float tmin = 0.0f;
    float tmax = max_t;
    int enter_axis = -1;
    float enter_sign = 0.0f;
    int exit_axis = 1;
    float exit_sign = 1.0f;
    int a;

    for (a = 0; a < 3; ++a) {
        if (fabsf(ld[a]) < 1e-9f) {
            if (fabsf(lo[a]) > half[a]) return 0;
        } else {
            float t_near, t_far, s;
            if (ld[a] > 0.0f) {
                t_near = (-half[a] - lo[a]) / ld[a];
                t_far = (half[a] - lo[a]) / ld[a];
                s = -1.0f;
            } else {
                t_near = (half[a] - lo[a]) / ld[a];
                t_far = (-half[a] - lo[a]) / ld[a];
                s = 1.0f;
            }
            if (t_near > tmin) { tmin = t_near; enter_axis = a; enter_sign = s; }
            if (t_far < tmax) { tmax = t_far; exit_axis = a; exit_sign = -s; }
            if (tmin > tmax) return 0;
        }
    }
    out_normal[0] = out_normal[1] = out_normal[2] = 0.0f;
    if (enter_axis >= 0) out_normal[enter_axis] = enter_sign;
    else out_normal[exit_axis] = exit_sign;
    *out_t = tmin;
    return 1;
}

static int pick_sphere(const float lo[3], const float ld[3], float radius,
                       float max_t, float* out_t, float out_normal[3]) {
    float b = lo[0] * ld[0] + lo[1] * ld[1] + lo[2] * ld[2];
    float c = lo[0] * lo[0] + lo[1] * lo[1] + lo[2] * lo[2] - radius * radius;
    float disc = b * b - c;
    float t;

    if (disc < 0.0f || radius <= 1e-9f) return 0;
    disc = sqrtf(disc);
    t = -b - disc;
    if (t < 0.0f) t = -b + disc;
    if (t < 0.0f || t > max_t) return 0;
    out_normal[0] = (lo[0] + t * ld[0]) / radius;
    out_normal[1] = (lo[1] + t * ld[1]) / radius;
    out_normal[2] = (lo[2] + t * ld[2]) / radius;
    *out_t = t;
    return 1;
}

static int pick_capsule(const float lo[3], const float ld[3], float radius,
                        float half_height, float max_t, float* out_t, float out_normal[3]) {
    float a = ld[0] * ld[0] + ld[2] * ld[2];
    float b = 2.0f * (lo[0] * ld[0] + lo[2] * ld[2]);
    float c = lo[0] * lo[0] + lo[2] * lo[2] - radius * radius;
    float best = -1.0f;
    float best_n[3];
    int side;

    if (radius <= 1e-9f) return 0;
    if (a > 1e-12f) {
        float disc = b * b - 4.0f * a * c;
        if (disc >= 0.0f) {
            float sq = sqrtf(disc);
            float t = (-b - sq) / (2.0f * a);
            if (t < 0.0f) t = (-b + sq) / (2.0f * a);
            if (t >= 0.0f && t <= max_t) {
                float y = lo[1] + t * ld[1];
                if (fabsf(y) <= half_height) {
                    best = t;
                    best_n[0] = (lo[0] + t * ld[0]) / radius;
                    best_n[1] = 0.0f;
                    best_n[2] = (lo[2] + t * ld[2]) / radius;
                }
            }
        }
    }
    for (side = -1; side <= 1; side += 2) {
        float oc[3];
        float bb, cc, disc, sq, t;
        oc[0] = lo[0];
        oc[1] = lo[1] - (float)side * half_height;
        oc[2] = lo[2];
        bb = oc[0] * ld[0] + oc[1] * ld[1] + oc[2] * ld[2];
        cc = oc[0] * oc[0] + oc[1] * oc[1] + oc[2] * oc[2] - radius * radius;
        disc = bb * bb - cc;
        if (disc < 0.0f) continue;
        sq = sqrtf(disc);
        {
            float roots[2];
            int k;
            roots[0] = -bb - sq;
            roots[1] = -bb + sq;
            for (k = 0; k < 2; ++k) {
                float y;
                t = roots[k];
                if (t < 0.0f || t > max_t) continue;
                y = lo[1] + t * ld[1];
                if ((side > 0 && y >= half_height) || (side < 0 && y <= -half_height)) {
                    if (best < 0.0f || t < best) {
                        best = t;
                        best_n[0] = (oc[0] + t * ld[0]) / radius;
                        best_n[1] = (oc[1] + t * ld[1]) / radius;
                        best_n[2] = (oc[2] + t * ld[2]) / radius;
                    }
                }
                if (sq == 0.0f) break;
            }
        }
    }
    if (best < 0.0f) return 0;
    *out_t = best;
    out_normal[0] = best_n[0];
    out_normal[1] = best_n[1];
    out_normal[2] = best_n[2];
    return 1;
}

SageResult sage_ecs_pick_ray(const SageWorld* world,
                             const float origin_m[3],
                             const float direction[3],
                             float max_distance_m,
                             uint32_t flags,
                             SagePickHit* out_hit) {
    SagePhysicsBodyView view;
    float dir[3];
    float len;
    float best_t;
    float best_n[3];
    float best_rot[4];
    SageEntity best_entity = SAGE_NULL_ENTITY;
    uint32_t i;
    int a;

    if (!world || !origin_m || !direction || !out_hit) return SAGE_ERR_ARGUMENT;
    if (!isfinite(max_distance_m) || max_distance_m <= 0.0f) return SAGE_ERR_ARGUMENT;
    for (a = 0; a < 3; ++a)
        if (!isfinite(origin_m[a]) || !isfinite(direction[a])) return SAGE_ERR_ARGUMENT;
    len = sqrtf(direction[0] * direction[0] + direction[1] * direction[1] +
                direction[2] * direction[2]);
    if (!(len > 1e-12f)) return SAGE_ERR_ARGUMENT;
    for (a = 0; a < 3; ++a) dir[a] = direction[a] / len;

    if (sage_ecs_physics_body_view((SageWorld*)world, &view) != SAGE_OK)
        return SAGE_ERR_ARGUMENT;
    best_t = max_distance_m;
    for (i = 0u; i < view.count; ++i) {
        SageEntity entity = view.entities[i];
        const SagePhysicsBody* body = &view.components[i];
        SageTransform pose;
        float rel[3], lo[3], ld[3], t, n[3];
        int hit = 0;

        if ((body->flags & SAGE_PHYSICS_BODY_TRIGGER) &&
            !(flags & SAGE_PICK_INCLUDE_TRIGGERS))
            continue;
        if (transform_world_rec(world, entity, &pose, 0u) != SAGE_OK) continue;
        for (a = 0; a < 3; ++a) rel[a] = origin_m[a] - pose.position_m[a];
        quat_conj_rotate(pose.rotation_xyzw, rel, lo);
        quat_conj_rotate(pose.rotation_xyzw, dir, ld);

        switch (body->shape) {
            case SAGE_PHYSICS_SHAPE_BOX:
                hit = pick_slab(lo, ld, body->dimensions_m, best_t, &t, n);
                break;
            case SAGE_PHYSICS_SHAPE_SPHERE:
                hit = pick_sphere(lo, ld, body->dimensions_m[0], best_t, &t, n);
                break;
            case SAGE_PHYSICS_SHAPE_CAPSULE:
                hit = pick_capsule(lo, ld, body->dimensions_m[0], body->dimensions_m[1],
                                   best_t, &t, n);
                break;
            default:
                /* Convex / mesh / heightfield / compound: dimensions AABB. */
                hit = pick_slab(lo, ld, body->dimensions_m, best_t, &t, n);
                break;
        }
        if (hit && t <= best_t) {
            best_t = t;
            best_entity = entity;
            best_n[0] = n[0]; best_n[1] = n[1]; best_n[2] = n[2];
            best_rot[0] = pose.rotation_xyzw[0]; best_rot[1] = pose.rotation_xyzw[1];
            best_rot[2] = pose.rotation_xyzw[2]; best_rot[3] = pose.rotation_xyzw[3];
        }
    }
    if (best_entity == SAGE_NULL_ENTITY) return SAGE_ERR_NOT_FOUND;

    out_hit->entity = best_entity;
    out_hit->guid = sage_ecs_entity_guid(world, best_entity);
    out_hit->distance_m = best_t;
    for (a = 0; a < 3; ++a) out_hit->point_m[a] = origin_m[a] + dir[a] * best_t;
    quat_rotate(best_rot, best_n, out_hit->normal);
    return SAGE_OK;
}

const char* sage_ecs_result_string(SageResult result) {
    switch (result) {
        case SAGE_OK: return "ok";
        case SAGE_ERR_ARGUMENT: return "invalid argument";
        case SAGE_ERR_LIMIT: return "configured limit reached";
        case SAGE_ERR_NOMEM: return "out of memory";
        case SAGE_ERR_INVALID_ENTITY: return "invalid or stale entity";
        case SAGE_ERR_NOT_FOUND: return "component not found";
        case SAGE_ERR_BUSY: return "world is advancing";
        case SAGE_ERR_RENDER: return "renderer failed";
        case SAGE_ERR_PHYSICS: return "physics operation failed";
        case SAGE_ERR_AUDIO: return "audio operation failed";
        case SAGE_ERR_UNSUPPORTED: return "optional seam not implemented";
        default: return "unknown error";
    }
}
