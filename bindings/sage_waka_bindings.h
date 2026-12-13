/* SPDX-License-Identifier: Apache-2.0 */
/* Reference C99 binding contract matching bindings/sage .wakabind files.
 * SAGE Ω7 implements these adapters over sage_ecs/sage_phys/sage_audio/sage_ui. */
#ifndef SAGE_WAKA_BINDINGS_H
#define SAGE_WAKA_BINDINGS_H
#include "waka/bind_rt.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct SageWakaTransform {
    WakaVec3 position;
    WakaQuat rotation;
    WakaVec3 scale;
} SageWakaTransform;

typedef struct SageWakaRayHit {
    WakaEntity entity;
    WakaVec3 point;
    WakaVec3 normal;
    float fraction;
    uint32_t material_tag;
} SageWakaRayHit;

WakaBindStatus sage_waka_wait(void* host, double seconds, WakaWait* out_wait);

WakaBindStatus sage_waka_ecs_get_transform(void* host, WakaEntity entity, SageWakaTransform* out_val, int* out_present);
WakaBindStatus sage_waka_ecs_set_transform(void* host, WakaEntity entity, const SageWakaTransform* transform);
WakaBindStatus sage_waka_ecs_undo_transform(void* host, uint64_t undo_token);
WakaBindStatus sage_waka_ecs_find_by_guid(void* host, WakaGuid guid, WakaEntity* out_val, int* out_present);
WakaBindStatus sage_waka_ecs_entity_alive(void* host, WakaEntity entity, int* out_val);
WakaBindStatus sage_waka_ecs_entity_guid(void* host, WakaEntity entity, WakaGuid* out_val, int* out_present);

WakaBindStatus sage_waka_phys_raycast(void* host, WakaVec3 origin, WakaVec3 dir, double max_dist, SageWakaRayHit* out_val, int* out_present);
WakaBindStatus sage_waka_phys_await_overlap(void* host, const WakaGuid* trigger, WakaWait* out_wait);
WakaBindStatus sage_waka_phys_apply_impulse(void* host, WakaEntity entity, WakaVec3 impulse);

WakaBindStatus sage_waka_audio_play_at(void* host, WakaGuid sound, WakaEntity entity);
WakaBindStatus sage_waka_audio_post_event(void* host, const char* event_name, const WakaEntity* entity);

WakaBindStatus sage_waka_events_post(void* host, const char* event_name, const WakaEntity* entity);
WakaBindStatus sage_waka_events_await(void* host, const char* event_name, WakaWait* out_wait);

WakaBindStatus sage_waka_time_ticks(void* host, uint64_t* out_val);
WakaBindStatus sage_waka_time_fixed_step(void* host, double* out_val);

WakaBindStatus sage_waka_log_info(void* host, const char* message);
WakaBindStatus sage_waka_log_warn(void* host, const char* message);

WakaBindStatus sage_waka_rng_next_u32(void* host, uint32_t* out_val);
WakaBindStatus sage_waka_rng_range_f64(void* host, double min_val, double max_val, double* out_val);
WakaBindStatus sage_waka_rng_undo(void* host, uint64_t undo_token);

WakaBindStatus sage_waka_ui_toast(void* host, WakaEntity who, const char* message);

WakaBindStatus sage_waka_anim_await_clip(void* host, WakaEntity entity, const char* clip, WakaWait* out_wait);

WakaBindStatus sage_waka_inventory_has(void* host, WakaEntity who, const char* item, int* out_val);
WakaBindStatus sage_waka_inventory_consume(void* host, WakaEntity who, const char* item);
WakaBindStatus sage_waka_inventory_undo_consume(void* host, uint64_t undo_token);

#ifdef __cplusplus
}
#endif
#endif
