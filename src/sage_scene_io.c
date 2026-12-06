/*
 * Deterministic binary scene serialization for SageWorld (pure C99, zero fopen).
 */
#include "sage/sage_asset.h"

#include <stdlib.h>
#include <string.h>

enum {
    SCENE_COMP_TRANSFORM = 1u << 0,
    SCENE_COMP_RENDER = 1u << 1,
    SCENE_COMP_PHYSICS = 1u << 2,
    SCENE_COMP_AUDIO = 1u << 3
};

typedef struct SceneFileHeader {
    char magic[8];
    uint32_t version;
    uint32_t entity_count;
    float fixed_step_seconds;
    uint32_t payload_crc32;
    uint64_t frame_index;
    uint64_t simulation_tick;
} SceneFileHeader;

static int cmp_entity(const void* a, const void* b) {
    SageEntity ea = *(const SageEntity*)a;
    SageEntity eb = *(const SageEntity*)b;
    return (ea < eb) ? -1 : (ea > eb ? 1 : 0);
}

static void add_unique_entities(SageEntity* list,
                                uint32_t* count,
                                uint32_t cap,
                                const SageEntity* src,
                                uint32_t src_count) {
    uint32_t i;
    for (i = 0u; i < src_count; ++i) {
        uint32_t j;
        int found = 0;
        for (j = 0u; j < *count; ++j) {
            if (list[j] == src[i]) { found = 1; break; }
        }
        if (!found && *count < cap) {
            list[(*count)++] = src[i];
        }
    }
}

SageResult sage_scene_serialize(SageWorld* world,
                                const SageAllocator* allocator,
                                uint8_t** out_bytes,
                                size_t* out_size) {
    SageTransformView tv;
    SageRenderBindingView rv;
    SagePhysicsBodyView pv;
    SageAudioTriggerView av;
    uint32_t max_possible;
    SageEntity* entities = NULL;
    uint32_t entity_count = 0u;
    size_t payload_bytes = 0u;
    uint8_t* buf = NULL;
    uint8_t* cursor;
    SceneFileHeader hdr;
    uint32_t i;

    if (!world || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    if (sage_ecs_transform_view(world, &tv) != SAGE_OK ||
        sage_ecs_render_binding_view(world, &rv) != SAGE_OK ||
        sage_ecs_physics_body_view(world, &pv) != SAGE_OK ||
        sage_ecs_audio_trigger_view(world, &av) != SAGE_OK) {
        return SAGE_ERR_ARGUMENT;
    }

    max_possible = tv.count + rv.count + pv.count + av.count;
    if (max_possible > 0u) {
        entities = (SageEntity*)sage_alloc(allocator, (size_t)max_possible * sizeof(SageEntity));
        if (!entities) return SAGE_ERR_NOMEM;
        add_unique_entities(entities, &entity_count, max_possible, tv.entities, tv.count);
        add_unique_entities(entities, &entity_count, max_possible, rv.entities, rv.count);
        add_unique_entities(entities, &entity_count, max_possible, pv.entities, pv.count);
        add_unique_entities(entities, &entity_count, max_possible, av.entities, av.count);
        qsort(entities, entity_count, sizeof(SageEntity), cmp_entity);
    }

    for (i = 0u; i < entity_count; ++i) {
        SageEntity e = entities[i];
        payload_bytes += sizeof(uint32_t); /* component mask */
        if (sage_ecs_transform_get(world, e)) payload_bytes += sizeof(SageTransform);
        if (sage_ecs_render_binding_get(world, e)) payload_bytes += sizeof(SageRenderBinding);
        if (sage_ecs_physics_body_get(world, e)) payload_bytes += sizeof(SagePhysicsBody);
        if (sage_ecs_audio_trigger_get(world, e)) payload_bytes += sizeof(SageAudioTrigger);
    }

    buf = (uint8_t*)sage_calloc(allocator, 1u, sizeof(SceneFileHeader) + payload_bytes);
    if (!buf) {
        sage_free(allocator, entities);
        return SAGE_ERR_NOMEM;
    }

    cursor = buf + sizeof(SceneFileHeader);
    for (i = 0u; i < entity_count; ++i) {
        SageEntity e = entities[i];
        const SageTransform* t = sage_ecs_transform_get(world, e);
        const SageRenderBinding* r = sage_ecs_render_binding_get(world, e);
        const SagePhysicsBody* p = sage_ecs_physics_body_get(world, e);
        const SageAudioTrigger* a = sage_ecs_audio_trigger_get(world, e);
        uint32_t mask = 0u;
        if (t) mask |= SCENE_COMP_TRANSFORM;
        if (r) mask |= SCENE_COMP_RENDER;
        if (p) mask |= SCENE_COMP_PHYSICS;
        if (a) mask |= SCENE_COMP_AUDIO;

        memcpy(cursor, &mask, sizeof(mask));
        cursor += sizeof(mask);
        if (t) {
            memcpy(cursor, t, sizeof(*t));
            cursor += sizeof(*t);
        }
        if (r) {
            memcpy(cursor, r, sizeof(*r));
            cursor += sizeof(*r);
        }
        if (p) {
            SagePhysicsBody clean_p = *p;
            clean_p.backend_handle = 0u; /* Runtime backend handle never serialized. */
            memcpy(cursor, &clean_p, sizeof(clean_p));
            cursor += sizeof(clean_p);
        }
        if (a) {
            memcpy(cursor, a, sizeof(*a));
            cursor += sizeof(*a);
        }
    }

    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SAGE_SCENE_MAGIC, 8u);
    hdr.version = SAGE_SCENE_VERSION;
    hdr.entity_count = entity_count;
    hdr.fixed_step_seconds = sage_ecs_fixed_step(world);
    hdr.frame_index = sage_ecs_frame_index(world);
    hdr.simulation_tick = sage_ecs_simulation_tick(world);
    hdr.payload_crc32 = sage_crc32(buf + sizeof(SceneFileHeader), payload_bytes);
    memcpy(buf, &hdr, sizeof(hdr));

    sage_free(allocator, entities);
    *out_bytes = buf;
    *out_size = sizeof(SceneFileHeader) + payload_bytes;
    return SAGE_OK;
}

SageResult sage_scene_deserialize(const uint8_t* bytes,
                                  size_t size,
                                  SageWorld* world,
                                  SagePhysicsWorld* physics,
                                  uint32_t* out_entity_count) {
    SceneFileHeader hdr;
    const uint8_t* cursor;
    const uint8_t* end;
    uint32_t i;

    if (!bytes || size < sizeof(SceneFileHeader) || !world) return SAGE_ERR_ARGUMENT;
    memcpy(&hdr, bytes, sizeof(hdr));
    if (memcmp(hdr.magic, SAGE_SCENE_MAGIC, 8u) != 0 ||
        hdr.version != SAGE_SCENE_VERSION) {
        return SAGE_ERR_ARGUMENT;
    }
    if (sage_crc32(bytes + sizeof(SceneFileHeader), size - sizeof(SceneFileHeader)) != hdr.payload_crc32) {
        return SAGE_ERR_ARGUMENT;
    }

    cursor = bytes + sizeof(SceneFileHeader);
    end = bytes + size;

    for (i = 0u; i < hdr.entity_count; ++i) {
        uint32_t mask = 0u;
        SageEntity e;
        int has_t = 0;
        int has_p = 0;

        if ((size_t)(end - cursor) < sizeof(mask)) return SAGE_ERR_ARGUMENT;
        memcpy(&mask, cursor, sizeof(mask));
        cursor += sizeof(mask);

        e = sage_ecs_entity_create(world);
        if (e == SAGE_NULL_ENTITY) return SAGE_ERR_LIMIT;

        if (mask & SCENE_COMP_TRANSFORM) {
            SageTransform t;
            if ((size_t)(end - cursor) < sizeof(t)) return SAGE_ERR_ARGUMENT;
            memcpy(&t, cursor, sizeof(t));
            cursor += sizeof(t);
            if (sage_ecs_transform_set(world, e, &t) != SAGE_OK) return SAGE_ERR_ARGUMENT;
            has_t = 1;
        }
        if (mask & SCENE_COMP_RENDER) {
            SageRenderBinding r;
            if ((size_t)(end - cursor) < sizeof(r)) return SAGE_ERR_ARGUMENT;
            memcpy(&r, cursor, sizeof(r));
            cursor += sizeof(r);
            if (sage_ecs_render_binding_set(world, e, &r) != SAGE_OK) return SAGE_ERR_ARGUMENT;
        }
        if (mask & SCENE_COMP_PHYSICS) {
            SagePhysicsBody p;
            if ((size_t)(end - cursor) < sizeof(p)) return SAGE_ERR_ARGUMENT;
            memcpy(&p, cursor, sizeof(p));
            cursor += sizeof(p);
            p.backend_handle = 0u;
            if (sage_ecs_physics_body_set(world, e, &p) != SAGE_OK) return SAGE_ERR_ARGUMENT;
            has_p = 1;
        }
        if (mask & SCENE_COMP_AUDIO) {
            SageAudioTrigger a;
            if ((size_t)(end - cursor) < sizeof(a)) return SAGE_ERR_ARGUMENT;
            memcpy(&a, cursor, sizeof(a));
            cursor += sizeof(a);
            if (sage_ecs_audio_trigger_set(world, e, &a) != SAGE_OK) return SAGE_ERR_ARGUMENT;
        }
        if (physics && has_t && has_p) {
            SageResult pr = sage_phys_body_add(physics, e);
            if (pr != SAGE_OK) return pr;
        }
    }

    if (out_entity_count) *out_entity_count = hdr.entity_count;
    return SAGE_OK;
}
