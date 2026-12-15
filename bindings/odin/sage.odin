// SPDX-License-Identifier: Apache-2.0
// Generated from sage.symbols.json. Do not edit.
// This package binds the scripting host adapters, not the entire SAGE C API.
package sage

import "core:c"

foreign import sage_native "system:sage_sdk"

SCRIPTING_CONTRACT_VERSION :: 1
BIND_ABI_VERSION :: 1

Bind_Status :: c.int
Entity :: u32
Wait :: u64
Guid :: struct { lo, hi: u64 }
Vec2 :: struct { x, y: f32 }
Vec3 :: struct { x, y, z: f32 }
Vec4 :: struct { x, y, z, w: f32 }
Quat :: struct { x, y, z, w: f32 }

OK :: Bind_Status(0)
ERR_ARGUMENT :: Bind_Status(-1)
ERR_INVALID_HANDLE :: Bind_Status(-4)
ERR_NOT_FOUND :: Bind_Status(-5)
ERR_UNSUPPORTED :: Bind_Status(-10)

Transform :: struct {
    position: Vec3,
    rotation: Quat,
    scale: Vec3,
}

BodyState :: struct {
    position: Vec3,
    rotation: Quat,
    linear_velocity: Vec3,
    angular_velocity: Vec3,
}

Contact :: struct {
    entity_a: Entity,
    entity_b: Entity,
    point: Vec3,
    normal: Vec3,
    relative_speed: f32,
    impulse: f32,
    material_tag_a: u32,
    material_tag_b: u32,
}

RayHit :: struct {
    entity: Entity,
    point: Vec3,
    normal: Vec3,
    fraction: f32,
    material_tag: u32,
}

Velocity :: struct {
    linear: Vec3,
    angular: Vec3,
}

foreign sage_native {
    // sage.anim.await_clip; effect=suspends; stable
    @(link_name="sage_waka_anim_await_clip")
    anim_await_clip :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_clip: cstring, arg_out_wait: ^Wait) -> Bind_Status ---

    // sage.audio.bus_fade; effect=deferred; stable
    @(link_name="sage_waka_audio_bus_fade")
    audio_bus_fade :: proc "c" (arg_host: rawptr, arg_bus: u32, arg_gain: f64, arg_duration_seconds: f64) -> Bind_Status ---

    // sage.audio.music_bar; effect=read; stable
    @(link_name="sage_waka_audio_music_bar")
    audio_music_bar :: proc "c" (arg_host: rawptr, arg_out_val: ^u32) -> Bind_Status ---

    // sage.audio.music_beat; effect=read; stable
    @(link_name="sage_waka_audio_music_beat")
    audio_music_beat :: proc "c" (arg_host: rawptr, arg_out_val: ^u32) -> Bind_Status ---

    // sage.audio.music_beat_fraction; effect=read; stable
    @(link_name="sage_waka_audio_music_beat_fraction")
    audio_music_beat_fraction :: proc "c" (arg_host: rawptr, arg_out_val: ^f64) -> Bind_Status ---

    // sage.audio.music_pause; effect=deferred; stable
    @(link_name="sage_waka_audio_music_pause")
    audio_music_pause :: proc "c" (arg_host: rawptr) -> Bind_Status ---

    // sage.audio.music_set_tempo; effect=deferred; stable
    @(link_name="sage_waka_audio_music_set_tempo")
    audio_music_set_tempo :: proc "c" (arg_host: rawptr, arg_bpm: f64, arg_beats_per_bar: u32) -> Bind_Status ---

    // sage.audio.music_start; effect=deferred; stable
    @(link_name="sage_waka_audio_music_start")
    audio_music_start :: proc "c" (arg_host: rawptr, arg_restart_transport: c.int) -> Bind_Status ---

    // sage.audio.parameter_fade; effect=deferred; stable
    @(link_name="sage_waka_audio_parameter_fade")
    audio_parameter_fade :: proc "c" (arg_host: rawptr, arg_parameter: u32, arg_value: f64, arg_duration_seconds: f64) -> Bind_Status ---

    // sage.audio.play_at; effect=deferred; stable
    @(link_name="sage_waka_audio_play_at")
    audio_play_at :: proc "c" (arg_host: rawptr, arg_sound: Guid, arg_entity: Entity) -> Bind_Status ---

    // sage.audio.post_event; effect=deferred; stable
    @(link_name="sage_waka_audio_post_event")
    audio_post_event :: proc "c" (arg_host: rawptr, arg_event_name: cstring, arg_entity: ^Entity) -> Bind_Status ---

    // sage.audio.stem_fade; effect=deferred; stable
    @(link_name="sage_waka_audio_stem_fade")
    audio_stem_fade :: proc "c" (arg_host: rawptr, arg_stem: u32, arg_gain: f64, arg_duration_seconds: f64) -> Bind_Status ---

    // sage.audio.stem_fade_quantized; effect=deferred; stable
    @(link_name="sage_waka_audio_stem_fade_quantized")
    audio_stem_fade_quantized :: proc "c" (arg_host: rawptr, arg_stem: u32, arg_gain: f64, arg_duration_seconds: f64, arg_quantize: cstring) -> Bind_Status ---

    // sage.audio.stinger_queue; effect=deferred; stable
    @(link_name="sage_waka_audio_stinger_queue")
    audio_stinger_queue :: proc "c" (arg_host: rawptr, arg_event: u32, arg_intensity: f64, arg_quantize: cstring) -> Bind_Status ---

    // sage.camera.get_fov; effect=read; stable
    @(link_name="sage_waka_camera_get_fov")
    camera_get_fov :: proc "c" (arg_host: rawptr, arg_out_val: ^f64) -> Bind_Status ---

    // sage.camera.get_position; effect=read; stable
    @(link_name="sage_waka_camera_get_position")
    camera_get_position :: proc "c" (arg_host: rawptr, arg_out_val: ^Vec3) -> Bind_Status ---

    // sage.camera.get_target; effect=read; stable
    @(link_name="sage_waka_camera_get_target")
    camera_get_target :: proc "c" (arg_host: rawptr, arg_out_val: ^Vec3) -> Bind_Status ---

    // sage.camera.set_fov; effect=write; stable
    @(link_name="sage_waka_camera_set_fov")
    camera_set_fov :: proc "c" (arg_host: rawptr, arg_fov_y_degrees: f64) -> Bind_Status ---

    // sage.camera.set_pose; effect=write; stable
    @(link_name="sage_waka_camera_set_pose")
    camera_set_pose :: proc "c" (arg_host: rawptr, arg_position: Vec3, arg_target: Vec3) -> Bind_Status ---

    // sage.ecs.entity_alive; effect=read; stable
    @(link_name="sage_waka_ecs_entity_alive")
    ecs_entity_alive :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_out_val: ^c.int) -> Bind_Status ---

    // sage.ecs.entity_guid; effect=read; stable
    @(link_name="sage_waka_ecs_entity_guid")
    ecs_entity_guid :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_out_val: ^Guid, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.ecs.find_by_guid; effect=read; stable
    @(link_name="sage_waka_ecs_find_by_guid")
    ecs_find_by_guid :: proc "c" (arg_host: rawptr, arg_guid: Guid, arg_out_val: ^Entity, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.ecs.find_by_label; effect=read; stable
    @(link_name="sage_waka_ecs_find_by_label")
    ecs_find_by_label :: proc "c" (arg_host: rawptr, arg_label: cstring, arg_out_val: ^Entity, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.ecs.get_transform; effect=read; stable
    @(link_name="sage_waka_ecs_get_transform")
    ecs_get_transform :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_out_val: ^Transform, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.ecs.set_transform; effect=write; stable
    @(link_name="sage_waka_ecs_set_transform")
    ecs_set_transform :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_transform: ^Transform) -> Bind_Status ---

    // sage.events.await_event; effect=suspends; stable
    @(link_name="sage_waka_events_await")
    events_await_event :: proc "c" (arg_host: rawptr, arg_event_name: cstring, arg_out_wait: ^Wait) -> Bind_Status ---

    // sage.events.post; effect=deferred; stable
    @(link_name="sage_waka_events_post")
    events_post :: proc "c" (arg_host: rawptr, arg_event_name: cstring, arg_entity: ^Entity) -> Bind_Status ---

    // sage.input.action_down; effect=read; stable
    @(link_name="sage_waka_input_action_down")
    input_action_down :: proc "c" (arg_host: rawptr, arg_name: cstring, arg_out_val: ^c.int) -> Bind_Status ---

    // sage.input.action_pressed; effect=read; stable
    @(link_name="sage_waka_input_action_pressed")
    input_action_pressed :: proc "c" (arg_host: rawptr, arg_name: cstring, arg_out_val: ^c.int) -> Bind_Status ---

    // sage.input.action_released; effect=read; stable
    @(link_name="sage_waka_input_action_released")
    input_action_released :: proc "c" (arg_host: rawptr, arg_name: cstring, arg_out_val: ^c.int) -> Bind_Status ---

    // sage.input.axis; effect=read; stable
    @(link_name="sage_waka_input_axis")
    input_axis :: proc "c" (arg_host: rawptr, arg_name: cstring, arg_out_val: ^f64) -> Bind_Status ---

    // sage.input.mouse_dx; effect=read; stable
    @(link_name="sage_waka_input_mouse_dx")
    input_mouse_dx :: proc "c" (arg_host: rawptr, arg_out_val: ^f64) -> Bind_Status ---

    // sage.input.mouse_dy; effect=read; stable
    @(link_name="sage_waka_input_mouse_dy")
    input_mouse_dy :: proc "c" (arg_host: rawptr, arg_out_val: ^f64) -> Bind_Status ---

    // sage.input.mouse_wheel; effect=read; stable
    @(link_name="sage_waka_input_mouse_wheel")
    input_mouse_wheel :: proc "c" (arg_host: rawptr, arg_out_val: ^f64) -> Bind_Status ---

    // sage.inventory.consume; effect=write; preview
    @(link_name="sage_waka_inventory_consume")
    inventory_consume :: proc "c" (arg_host: rawptr, arg_who: Entity, arg_item: cstring) -> Bind_Status ---

    // sage.inventory.has; effect=read; preview
    @(link_name="sage_waka_inventory_has")
    inventory_has :: proc "c" (arg_host: rawptr, arg_who: Entity, arg_item: cstring, arg_out_val: ^c.int) -> Bind_Status ---

    // sage.log.info; effect=deferred; stable
    @(link_name="sage_waka_log_info")
    log_info :: proc "c" (arg_host: rawptr, arg_message: cstring) -> Bind_Status ---

    // sage.log.warn; effect=deferred; stable
    @(link_name="sage_waka_log_warn")
    log_warn :: proc "c" (arg_host: rawptr, arg_message: cstring) -> Bind_Status ---

    // sage.phys.apply_force_at_point; effect=deferred; stable
    @(link_name="sage_waka_phys_apply_force_at_point")
    phys_apply_force_at_point :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_force: Vec3, arg_point: Vec3) -> Bind_Status ---

    // sage.phys.apply_impulse; effect=deferred; stable
    @(link_name="sage_waka_phys_apply_impulse")
    phys_apply_impulse :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_impulse: Vec3) -> Bind_Status ---

    // sage.phys.apply_impulse_at_point; effect=deferred; stable
    @(link_name="sage_waka_phys_apply_impulse_at_point")
    phys_apply_impulse_at_point :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_impulse: Vec3, arg_point: Vec3) -> Bind_Status ---

    // sage.phys.apply_torque; effect=deferred; stable
    @(link_name="sage_waka_phys_apply_torque")
    phys_apply_torque :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_torque: Vec3) -> Bind_Status ---

    // sage.phys.await_overlap; effect=suspends; stable
    @(link_name="sage_waka_phys_await_overlap")
    phys_await_overlap :: proc "c" (arg_host: rawptr, arg_trigger: ^Guid, arg_out_wait: ^Wait) -> Bind_Status ---

    // sage.phys.contact; effect=read; stable
    @(link_name="sage_waka_phys_contact")
    phys_contact :: proc "c" (arg_host: rawptr, arg_index: u32, arg_out_val: ^Contact, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.phys.contact_count; effect=read; stable
    @(link_name="sage_waka_phys_contact_count")
    phys_contact_count :: proc "c" (arg_host: rawptr, arg_out_val: ^u32) -> Bind_Status ---

    // sage.phys.get_body_state; effect=read; stable
    @(link_name="sage_waka_phys_get_body_state")
    phys_get_body_state :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_out_val: ^BodyState, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.phys.get_velocity; effect=read; stable
    @(link_name="sage_waka_phys_get_velocity")
    phys_get_velocity :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_out_val: ^Velocity, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.phys.raycast; effect=read; stable
    @(link_name="sage_waka_phys_raycast")
    phys_raycast :: proc "c" (arg_host: rawptr, arg_origin: Vec3, arg_dir: Vec3, arg_max_dist: f64, arg_out_val: ^RayHit, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.phys.raycast_filtered; effect=read; stable
    @(link_name="sage_waka_phys_raycast_filtered")
    phys_raycast_filtered :: proc "c" (arg_host: rawptr, arg_origin: Vec3, arg_dir: Vec3, arg_max_dist: f64, arg_layer_mask: u32, arg_ignore: ^Entity, arg_out_val: ^RayHit, arg_out_present: ^c.int) -> Bind_Status ---

    // sage.phys.reset_body; effect=write; stable
    @(link_name="sage_waka_phys_reset_body")
    phys_reset_body :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_state: ^BodyState) -> Bind_Status ---

    // sage.phys.set_damping; effect=write; stable
    @(link_name="sage_waka_phys_set_damping")
    phys_set_damping :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_linear: f64, arg_angular: f64) -> Bind_Status ---

    // sage.phys.set_velocity; effect=write; stable
    @(link_name="sage_waka_phys_set_velocity")
    phys_set_velocity :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_linear: Vec3, arg_angular: Vec3) -> Bind_Status ---

    // sage.render.is_visible; effect=read; stable
    @(link_name="sage_waka_render_is_visible")
    render_is_visible :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_out_val: ^c.int) -> Bind_Status ---

    // sage.render.set_visible; effect=write; stable
    @(link_name="sage_waka_render_set_visible")
    render_set_visible :: proc "c" (arg_host: rawptr, arg_entity: Entity, arg_visible: c.int) -> Bind_Status ---

    // sage.rng.next_u32; effect=write; stable
    @(link_name="sage_waka_rng_next_u32")
    rng_next_u32 :: proc "c" (arg_host: rawptr, arg_out_val: ^u32) -> Bind_Status ---

    // sage.rng.range_f64; effect=write; stable
    @(link_name="sage_waka_rng_range_f64")
    rng_range_f64 :: proc "c" (arg_host: rawptr, arg_min_val: f64, arg_max_val: f64, arg_out_val: ^f64) -> Bind_Status ---

    // sage.time.fixed_step; effect=read; stable
    @(link_name="sage_waka_time_fixed_step")
    time_fixed_step :: proc "c" (arg_host: rawptr, arg_out_val: ^f64) -> Bind_Status ---

    // sage.time.ticks; effect=read; stable
    @(link_name="sage_waka_time_ticks")
    time_ticks :: proc "c" (arg_host: rawptr, arg_out_val: ^u64) -> Bind_Status ---

    // sage.ui.append_child; effect=write; preview
    @(link_name="sage_waka_ui_append_child")
    ui_append_child :: proc "c" (arg_host: rawptr, arg_parent_id: u32, arg_child_id: u32) -> Bind_Status ---

    // sage.ui.clear; effect=write; preview
    @(link_name="sage_waka_ui_clear")
    ui_clear :: proc "c" (arg_host: rawptr) -> Bind_Status ---

    // sage.ui.create_button; effect=write; preview
    @(link_name="sage_waka_ui_create_button")
    ui_create_button :: proc "c" (arg_host: rawptr, arg_x: f64, arg_y: f64, arg_w: f64, arg_h: f64, arg_label: cstring, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.create_label; effect=write; preview
    @(link_name="sage_waka_ui_create_label")
    ui_create_label :: proc "c" (arg_host: rawptr, arg_x: f64, arg_y: f64, arg_font_scale: f64, arg_text: cstring, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.create_panel; effect=write; preview
    @(link_name="sage_waka_ui_create_panel")
    ui_create_panel :: proc "c" (arg_host: rawptr, arg_x: f64, arg_y: f64, arg_w: f64, arg_h: f64, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.create_progress_bar; effect=write; preview
    @(link_name="sage_waka_ui_create_progress_bar")
    ui_create_progress_bar :: proc "c" (arg_host: rawptr, arg_x: f64, arg_y: f64, arg_w: f64, arg_h: f64, arg_value: f64, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.create_slider; effect=write; preview
    @(link_name="sage_waka_ui_create_slider")
    ui_create_slider :: proc "c" (arg_host: rawptr, arg_x: f64, arg_y: f64, arg_w: f64, arg_h: f64, arg_label: cstring, arg_min_val: f64, arg_max_val: f64, arg_value: f64, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.create_toggle; effect=write; preview
    @(link_name="sage_waka_ui_create_toggle")
    ui_create_toggle :: proc "c" (arg_host: rawptr, arg_x: f64, arg_y: f64, arg_w: f64, arg_h: f64, arg_label: cstring, arg_checked: c.int, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.event_count; effect=read; preview
    @(link_name="sage_waka_ui_event_count")
    ui_event_count :: proc "c" (arg_host: rawptr, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.event_kind; effect=read; preview
    @(link_name="sage_waka_ui_event_kind")
    ui_event_kind :: proc "c" (arg_host: rawptr, arg_index: u32, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.event_value; effect=read; preview
    @(link_name="sage_waka_ui_event_value")
    ui_event_value :: proc "c" (arg_host: rawptr, arg_index: u32, arg_out_val: ^f64) -> Bind_Status ---

    // sage.ui.event_widget; effect=read; preview
    @(link_name="sage_waka_ui_event_widget")
    ui_event_widget :: proc "c" (arg_host: rawptr, arg_index: u32, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.get_focus; effect=read; preview
    @(link_name="sage_waka_ui_get_focus")
    ui_get_focus :: proc "c" (arg_host: rawptr, arg_out_val: ^u32) -> Bind_Status ---

    // sage.ui.get_value; effect=read; preview
    @(link_name="sage_waka_ui_get_value")
    ui_get_value :: proc "c" (arg_host: rawptr, arg_id: u32, arg_out_val: ^f64) -> Bind_Status ---

    // sage.ui.insert_before; effect=write; preview
    @(link_name="sage_waka_ui_insert_before")
    ui_insert_before :: proc "c" (arg_host: rawptr, arg_parent_id: u32, arg_child_id: u32, arg_before_id: u32) -> Bind_Status ---

    // sage.ui.remove; effect=write; preview
    @(link_name="sage_waka_ui_remove")
    ui_remove :: proc "c" (arg_host: rawptr, arg_id: u32) -> Bind_Status ---

    // sage.ui.remove_child; effect=write; preview
    @(link_name="sage_waka_ui_remove_child")
    ui_remove_child :: proc "c" (arg_host: rawptr, arg_parent_id: u32, arg_child_id: u32) -> Bind_Status ---

    // sage.ui.set_bounds; effect=write; preview
    @(link_name="sage_waka_ui_set_bounds")
    ui_set_bounds :: proc "c" (arg_host: rawptr, arg_id: u32, arg_min_w: f64, arg_max_w: f64, arg_min_h: f64, arg_max_h: f64, arg_absolute: c.int) -> Bind_Status ---

    // sage.ui.set_clip_scroll; effect=write; preview
    @(link_name="sage_waka_ui_set_clip_scroll")
    ui_set_clip_scroll :: proc "c" (arg_host: rawptr, arg_id: u32, arg_clip_children: c.int, arg_scroll_x: f64, arg_scroll_y: f64) -> Bind_Status ---

    // sage.ui.set_color; effect=write; preview
    @(link_name="sage_waka_ui_set_color")
    ui_set_color :: proc "c" (arg_host: rawptr, arg_id: u32, arg_slot: u32, arg_r: f64, arg_g: f64, arg_b: f64, arg_a: f64) -> Bind_Status ---

    // sage.ui.set_focus; effect=write; preview
    @(link_name="sage_waka_ui_set_focus")
    ui_set_focus :: proc "c" (arg_host: rawptr, arg_id: u32) -> Bind_Status ---

    // sage.ui.set_focusable; effect=write; preview
    @(link_name="sage_waka_ui_set_focusable")
    ui_set_focusable :: proc "c" (arg_host: rawptr, arg_id: u32, arg_focusable: c.int) -> Bind_Status ---

    // sage.ui.set_layout; effect=write; preview
    @(link_name="sage_waka_ui_set_layout")
    ui_set_layout :: proc "c" (arg_host: rawptr, arg_id: u32, arg_mode: cstring, arg_direction: cstring, arg_justify: cstring, arg_align: cstring, arg_gap: f64) -> Bind_Status ---

    // sage.ui.set_padding; effect=write; preview
    @(link_name="sage_waka_ui_set_padding")
    ui_set_padding :: proc "c" (arg_host: rawptr, arg_id: u32, arg_left: f64, arg_top: f64, arg_right: f64, arg_bottom: f64) -> Bind_Status ---

    // sage.ui.set_rect; effect=write; preview
    @(link_name="sage_waka_ui_set_rect")
    ui_set_rect :: proc "c" (arg_host: rawptr, arg_id: u32, arg_x: f64, arg_y: f64, arg_w: f64, arg_h: f64) -> Bind_Status ---

    // sage.ui.set_sizing; effect=write; preview
    @(link_name="sage_waka_ui_set_sizing")
    ui_set_sizing :: proc "c" (arg_host: rawptr, arg_id: u32, arg_w_mode: cstring, arg_w: f64, arg_h_mode: cstring, arg_h: f64, arg_grow: f64, arg_shrink: f64) -> Bind_Status ---

    // sage.ui.set_text; effect=write; preview
    @(link_name="sage_waka_ui_set_text")
    ui_set_text :: proc "c" (arg_host: rawptr, arg_id: u32, arg_text: cstring) -> Bind_Status ---

    // sage.ui.set_value; effect=write; preview
    @(link_name="sage_waka_ui_set_value")
    ui_set_value :: proc "c" (arg_host: rawptr, arg_id: u32, arg_value: f64) -> Bind_Status ---

    // sage.ui.set_visible; effect=write; preview
    @(link_name="sage_waka_ui_set_visible")
    ui_set_visible :: proc "c" (arg_host: rawptr, arg_id: u32, arg_visible: c.int) -> Bind_Status ---

    // sage.ui.toast; effect=deferred; preview
    @(link_name="sage_waka_ui_toast")
    ui_toast :: proc "c" (arg_host: rawptr, arg_who: Entity, arg_message: cstring) -> Bind_Status ---

    // sage.ui.viewport_height; effect=read; stable
    @(link_name="sage_waka_ui_viewport_height")
    ui_viewport_height :: proc "c" (arg_host: rawptr, arg_out_val: ^f64) -> Bind_Status ---

    // sage.ui.viewport_width; effect=read; stable
    @(link_name="sage_waka_ui_viewport_width")
    ui_viewport_width :: proc "c" (arg_host: rawptr, arg_out_val: ^f64) -> Bind_Status ---

    // sage.wait; effect=suspends; stable
    @(link_name="sage_waka_wait")
    wait :: proc "c" (arg_host: rawptr, arg_seconds: f64, arg_out_wait: ^Wait) -> Bind_Status ---

    @(link_name="sage_waka_camera_undo_fov")
    camera_undo_fov :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

    @(link_name="sage_waka_camera_undo_pose")
    camera_undo_pose :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

    @(link_name="sage_waka_ecs_undo_transform")
    ecs_undo_transform :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

    @(link_name="sage_waka_inventory_undo_consume")
    inventory_undo_consume :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

    @(link_name="sage_waka_phys_undo_reset_body")
    phys_undo_reset_body :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

    @(link_name="sage_waka_phys_undo_set_damping")
    phys_undo_set_damping :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

    @(link_name="sage_waka_phys_undo_set_velocity")
    phys_undo_set_velocity :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

    @(link_name="sage_waka_render_undo_visibility")
    render_undo_visibility :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

    @(link_name="sage_waka_rng_undo")
    rng_undo :: proc "c" (host: rawptr, token: u64) -> Bind_Status ---

}
