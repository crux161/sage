/* SPDX-License-Identifier: Apache-2.0 */
/* Reference C99 binding contract matching bindings/sage .wakabind files.
 * SAGE Ω7/Ω17 implements these adapters over sage_ecs/sage_phys/sage_audio/sage_ui. */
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

typedef struct SageWakaVelocity {
    WakaVec3 linear;
    WakaVec3 angular;
} SageWakaVelocity;

typedef struct SageWakaBodyState {
    WakaVec3 position;
    WakaQuat rotation;
    WakaVec3 linear_velocity;
    WakaVec3 angular_velocity;
} SageWakaBodyState;

typedef struct SageWakaContact {
    WakaEntity entity_a;
    WakaEntity entity_b;
    WakaVec3 point;
    WakaVec3 normal;
    float relative_speed;
    float impulse;
    uint32_t material_tag_a;
    uint32_t material_tag_b;
} SageWakaContact;

WakaBindStatus sage_waka_wait(void* host, double seconds, WakaWait* out_wait);

WakaBindStatus sage_waka_ecs_get_transform(void* host, WakaEntity entity, SageWakaTransform* out_val, int* out_present);
WakaBindStatus sage_waka_ecs_set_transform(void* host, WakaEntity entity, const SageWakaTransform* transform);
WakaBindStatus sage_waka_ecs_undo_transform(void* host, uint64_t undo_token);
WakaBindStatus sage_waka_ecs_find_by_guid(void* host, WakaGuid guid, WakaEntity* out_val, int* out_present);
WakaBindStatus sage_waka_ecs_entity_alive(void* host, WakaEntity entity, int* out_val);
WakaBindStatus sage_waka_ecs_entity_guid(void* host, WakaEntity entity, WakaGuid* out_val, int* out_present);
WakaBindStatus sage_waka_ecs_find_by_label(void* host, const char* label, WakaEntity* out_val, int* out_present);

WakaBindStatus sage_waka_phys_raycast(void* host, WakaVec3 origin, WakaVec3 dir, double max_dist, SageWakaRayHit* out_val, int* out_present);
WakaBindStatus sage_waka_phys_await_overlap(void* host, const WakaGuid* trigger, WakaWait* out_wait);
WakaBindStatus sage_waka_phys_apply_impulse(void* host, WakaEntity entity, WakaVec3 impulse);
WakaBindStatus sage_waka_phys_get_velocity(void* host, WakaEntity entity, SageWakaVelocity* out_val, int* out_present);
WakaBindStatus sage_waka_phys_set_velocity(void* host, WakaEntity entity, WakaVec3 linear, WakaVec3 angular);
WakaBindStatus sage_waka_phys_undo_set_velocity(void* host, uint64_t undo_token);
WakaBindStatus sage_waka_phys_apply_torque(void* host, WakaEntity entity, WakaVec3 torque);
WakaBindStatus sage_waka_phys_apply_force_at_point(void* host, WakaEntity entity, WakaVec3 force, WakaVec3 point);
WakaBindStatus sage_waka_phys_apply_impulse_at_point(void* host, WakaEntity entity, WakaVec3 impulse, WakaVec3 point);
WakaBindStatus sage_waka_phys_set_damping(void* host, WakaEntity entity, double linear, double angular);
WakaBindStatus sage_waka_phys_undo_set_damping(void* host, uint64_t undo_token);
WakaBindStatus sage_waka_phys_get_body_state(void* host, WakaEntity entity, SageWakaBodyState* out_val, int* out_present);
WakaBindStatus sage_waka_phys_reset_body(void* host, WakaEntity entity, const SageWakaBodyState* state);
WakaBindStatus sage_waka_phys_undo_reset_body(void* host, uint64_t undo_token);
WakaBindStatus sage_waka_phys_raycast_filtered(void* host, WakaVec3 origin, WakaVec3 dir, double max_dist, uint32_t layer_mask, const WakaEntity* ignore, SageWakaRayHit* out_val, int* out_present);
WakaBindStatus sage_waka_phys_contact_count(void* host, uint32_t* out_val);
WakaBindStatus sage_waka_phys_contact(void* host, uint32_t index, SageWakaContact* out_val, int* out_present);

WakaBindStatus sage_waka_input_action_down(void* host, const char* name, int* out_val);
WakaBindStatus sage_waka_input_action_pressed(void* host, const char* name, int* out_val);
WakaBindStatus sage_waka_input_action_released(void* host, const char* name, int* out_val);
WakaBindStatus sage_waka_input_axis(void* host, const char* name, double* out_val);
WakaBindStatus sage_waka_input_mouse_dx(void* host, double* out_val);
WakaBindStatus sage_waka_input_mouse_dy(void* host, double* out_val);
WakaBindStatus sage_waka_input_mouse_wheel(void* host, double* out_val);

WakaBindStatus sage_waka_camera_set_pose(void* host, WakaVec3 position, WakaVec3 target);
WakaBindStatus sage_waka_camera_undo_pose(void* host, uint64_t undo_token);
WakaBindStatus sage_waka_camera_set_fov(void* host, double fov_y_degrees);
WakaBindStatus sage_waka_camera_undo_fov(void* host, uint64_t undo_token);
WakaBindStatus sage_waka_camera_get_position(void* host, WakaVec3* out_val);
WakaBindStatus sage_waka_camera_get_target(void* host, WakaVec3* out_val);
WakaBindStatus sage_waka_camera_get_fov(void* host, double* out_val);

WakaBindStatus sage_waka_render_set_visible(void* host, WakaEntity entity, int visible);
WakaBindStatus sage_waka_render_undo_visibility(void* host, uint64_t undo_token);
WakaBindStatus sage_waka_render_is_visible(void* host, WakaEntity entity, int* out_val);

WakaBindStatus sage_waka_ui_viewport_width(void* host, double* out_val);
WakaBindStatus sage_waka_ui_viewport_height(void* host, double* out_val);

WakaBindStatus sage_waka_audio_play_at(void* host, WakaGuid sound, WakaEntity entity);
WakaBindStatus sage_waka_audio_post_event(void* host, const char* event_name, const WakaEntity* entity);
WakaBindStatus sage_waka_audio_music_set_tempo(void* host, double bpm, uint32_t beats_per_bar);
WakaBindStatus sage_waka_audio_music_start(void* host, int restart_transport);
WakaBindStatus sage_waka_audio_music_pause(void* host);
WakaBindStatus sage_waka_audio_music_bar(void* host, uint32_t* out_val);
WakaBindStatus sage_waka_audio_music_beat(void* host, uint32_t* out_val);
WakaBindStatus sage_waka_audio_music_beat_fraction(void* host, double* out_val);
WakaBindStatus sage_waka_audio_stem_fade(void* host, uint32_t stem, double gain, double duration_seconds);
WakaBindStatus sage_waka_audio_stem_fade_quantized(void* host, uint32_t stem, double gain, double duration_seconds, const char* quantize);
WakaBindStatus sage_waka_audio_stinger_queue(void* host, uint32_t event, double intensity, const char* quantize);
WakaBindStatus sage_waka_audio_parameter_fade(void* host, uint32_t parameter, double value, double duration_seconds);
WakaBindStatus sage_waka_audio_bus_fade(void* host, uint32_t bus, double gain, double duration_seconds);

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
WakaBindStatus sage_waka_ui_create_panel(void* host, double x, double y, double w, double h, uint32_t* out_val);
WakaBindStatus sage_waka_ui_create_label(void* host, double x, double y, double font_scale, const char* text, uint32_t* out_val);
WakaBindStatus sage_waka_ui_create_progress_bar(void* host, double x, double y, double w, double h, double value, uint32_t* out_val);
WakaBindStatus sage_waka_ui_create_button(void* host, double x, double y, double w, double h, const char* label, uint32_t* out_val);
WakaBindStatus sage_waka_ui_create_toggle(void* host, double x, double y, double w, double h, const char* label, int checked, uint32_t* out_val);
WakaBindStatus sage_waka_ui_create_slider(void* host, double x, double y, double w, double h, const char* label, double min_val, double max_val, double value, uint32_t* out_val);
WakaBindStatus sage_waka_ui_remove(void* host, uint32_t id);
WakaBindStatus sage_waka_ui_clear(void* host);
WakaBindStatus sage_waka_ui_append_child(void* host, uint32_t parent_id, uint32_t child_id);
WakaBindStatus sage_waka_ui_insert_before(void* host, uint32_t parent_id, uint32_t child_id, uint32_t before_id);
WakaBindStatus sage_waka_ui_remove_child(void* host, uint32_t parent_id, uint32_t child_id);
WakaBindStatus sage_waka_ui_set_visible(void* host, uint32_t id, int visible);
WakaBindStatus sage_waka_ui_set_rect(void* host, uint32_t id, double x, double y, double w, double h);
WakaBindStatus sage_waka_ui_set_text(void* host, uint32_t id, const char* text);
WakaBindStatus sage_waka_ui_set_color(void* host, uint32_t id, uint32_t slot, double r, double g, double b, double a);
WakaBindStatus sage_waka_ui_set_value(void* host, uint32_t id, double value);
WakaBindStatus sage_waka_ui_get_value(void* host, uint32_t id, double* out_val);
WakaBindStatus sage_waka_ui_set_layout(void* host, uint32_t id, const char* mode, const char* direction, const char* justify, const char* align, double gap);
WakaBindStatus sage_waka_ui_set_sizing(void* host, uint32_t id, const char* w_mode, double w, const char* h_mode, double h, double grow, double shrink);
WakaBindStatus sage_waka_ui_set_bounds(void* host, uint32_t id, double min_w, double max_w, double min_h, double max_h, int absolute);
WakaBindStatus sage_waka_ui_set_padding(void* host, uint32_t id, double left, double top, double right, double bottom);
WakaBindStatus sage_waka_ui_set_clip_scroll(void* host, uint32_t id, int clip_children, double scroll_x, double scroll_y);
WakaBindStatus sage_waka_ui_set_focusable(void* host, uint32_t id, int focusable);
WakaBindStatus sage_waka_ui_set_focus(void* host, uint32_t id);
WakaBindStatus sage_waka_ui_get_focus(void* host, uint32_t* out_val);
WakaBindStatus sage_waka_ui_event_count(void* host, uint32_t* out_val);
WakaBindStatus sage_waka_ui_event_kind(void* host, uint32_t index, uint32_t* out_val);
WakaBindStatus sage_waka_ui_event_widget(void* host, uint32_t index, uint32_t* out_val);
WakaBindStatus sage_waka_ui_event_value(void* host, uint32_t index, double* out_val);

WakaBindStatus sage_waka_anim_await_clip(void* host, WakaEntity entity, const char* clip, WakaWait* out_wait);

WakaBindStatus sage_waka_inventory_has(void* host, WakaEntity who, const char* item, int* out_val);
WakaBindStatus sage_waka_inventory_consume(void* host, WakaEntity who, const char* item);
WakaBindStatus sage_waka_inventory_undo_consume(void* host, uint64_t undo_token);

#ifdef __cplusplus
}
#endif
#endif
