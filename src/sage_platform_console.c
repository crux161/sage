/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SageConsoleOps dispatch seam + built-in desktop stub. Pure ISO C99, zero OS /
 * SDL / proprietary SDK dependencies (relibc / KUMO safe). NDA console backends
 * fill the vtable out-of-tree; everything here is permissive reference code.
 */
#include "sage/sage_platform_console.h"

#include <string.h>

SageResult sage_console_ops_validate(const SageConsoleOps* ops) {
    if (!ops) return SAGE_ERR_ARGUMENT;
    if (ops->abi_version != SAGE_CONSOLE_OPS_ABI_VERSION) return SAGE_ERR_ARGUMENT;
    if (ops->struct_size < (uint32_t)sizeof(SageConsoleOps)) return SAGE_ERR_ARGUMENT;
    return SAGE_OK;
}

const SageConsoleOps* sage_console_ops_stub(void) {
    static const SageConsoleOps stub = {
        SAGE_CONSOLE_OPS_ABI_VERSION,
        (uint32_t)sizeof(SageConsoleOps),
        "desktop-stub",
        NULL,
        NULL, NULL, NULL, NULL, NULL, NULL
    };
    return &stub;
}

/* Dispatch helpers: guard the top-level ops, the nullable sub-table, and the
 * individual hook before calling. Absent seams return SAGE_ERR_UNSUPPORTED. */
#define CONSOLE_DISPATCH(ops, sub, hook, unsupported, ...)                    \
    do {                                                                      \
        if (!(ops) || !(ops)->sub || !(ops)->sub->hook) return (unsupported);  \
        return (ops)->sub->hook((ops)->backend, __VA_ARGS__);                 \
    } while (0)

SageResult sage_console_suspend(const SageConsoleOps* ops) {
    if (!ops || !ops->lifecycle || !ops->lifecycle->suspend) return SAGE_ERR_UNSUPPORTED;
    return ops->lifecycle->suspend(ops->backend);
}
SageResult sage_console_resume(const SageConsoleOps* ops) {
    if (!ops || !ops->lifecycle || !ops->lifecycle->resume) return SAGE_ERR_UNSUPPORTED;
    return ops->lifecycle->resume(ops->backend);
}
SageResult sage_console_set_constrained_mode(const SageConsoleOps* ops, int32_t constrained) {
    CONSOLE_DISPATCH(ops, lifecycle, set_constrained_mode, SAGE_ERR_UNSUPPORTED, constrained);
}
SageConsoleThermalState sage_console_get_thermal_state(const SageConsoleOps* ops) {
    if (!ops || !ops->lifecycle || !ops->lifecycle->get_thermal_state)
        return SAGE_CONSOLE_THERMAL_NORMAL;
    return ops->lifecycle->get_thermal_state(ops->backend);
}
SageResult sage_console_set_memory_pressure_callback(const SageConsoleOps* ops,
                                                     SageConsoleMemoryPressureFn fn,
                                                     void* user_data) {
    CONSOLE_DISPATCH(ops, lifecycle, set_memory_pressure_callback, SAGE_ERR_UNSUPPORTED, fn, user_data);
}
SageResult sage_console_set_diagnostic_sink(const SageConsoleOps* ops,
                                            SageConsoleDiagnosticFn fn,
                                            void* user_data) {
    CONSOLE_DISPATCH(ops, lifecycle, set_diagnostic_sink, SAGE_ERR_UNSUPPORTED, fn, user_data);
}

SageResult sage_console_save_mount(const SageConsoleOps* ops, uint32_t user_slot,
                                   const char* mount_id) {
    CONSOLE_DISPATCH(ops, save_data, mount, SAGE_ERR_UNSUPPORTED, user_slot, mount_id);
}
SageResult sage_console_save_unmount(const SageConsoleOps* ops, uint32_t user_slot) {
    CONSOLE_DISPATCH(ops, save_data, unmount, SAGE_ERR_UNSUPPORTED, user_slot);
}
SageResult sage_console_save_read(const SageConsoleOps* ops, uint32_t user_slot,
                                  const char* path, void* dst, size_t dst_capacity,
                                  size_t* out_read) {
    CONSOLE_DISPATCH(ops, save_data, read, SAGE_ERR_UNSUPPORTED, user_slot, path, dst,
                     dst_capacity, out_read);
}
SageResult sage_console_save_write(const SageConsoleOps* ops, uint32_t user_slot,
                                   const char* path, const void* src, size_t src_size) {
    CONSOLE_DISPATCH(ops, save_data, write, SAGE_ERR_UNSUPPORTED, user_slot, path, src, src_size);
}
SageResult sage_console_save_commit(const SageConsoleOps* ops, uint32_t user_slot) {
    CONSOLE_DISPATCH(ops, save_data, commit, SAGE_ERR_UNSUPPORTED, user_slot);
}
SageResult sage_console_save_query_quota(const SageConsoleOps* ops, uint32_t user_slot,
                                         uint64_t* out_total_bytes, uint64_t* out_used_bytes) {
    CONSOLE_DISPATCH(ops, save_data, query_quota, SAGE_ERR_UNSUPPORTED, user_slot,
                     out_total_bytes, out_used_bytes);
}

SageResult sage_console_assign_player_slot(const SageConsoleOps* ops,
                                           uint32_t device_index, uint32_t player_slot) {
    CONSOLE_DISPATCH(ops, input, assign_player_slot, SAGE_ERR_UNSUPPORTED, device_index, player_slot);
}
SageResult sage_console_set_disconnect_callback(const SageConsoleOps* ops,
                                                SageConsoleDisconnectFn fn, void* user_data) {
    CONSOLE_DISPATCH(ops, input, set_disconnect_callback, SAGE_ERR_UNSUPPORTED, fn, user_data);
}
SageResult sage_console_set_rumble(const SageConsoleOps* ops, uint32_t device_index,
                                   float low_frequency, float high_frequency,
                                   uint32_t duration_ms) {
    CONSOLE_DISPATCH(ops, input, set_rumble, SAGE_ERR_UNSUPPORTED, device_index,
                     low_frequency, high_frequency, duration_ms);
}
int32_t sage_console_has_motion_gyro(const SageConsoleOps* ops, uint32_t device_index) {
    if (!ops || !ops->input || !ops->input->has_motion_gyro) return 0;
    return ops->input->has_motion_gyro(ops->backend, device_index);
}
SageResult sage_console_read_motion_gyro(const SageConsoleOps* ops, uint32_t device_index,
                                         float out_accel_xyz[3], float out_gyro_xyz[3]) {
    CONSOLE_DISPATCH(ops, input, read_motion_gyro, SAGE_ERR_UNSUPPORTED, device_index,
                     out_accel_xyz, out_gyro_xyz);
}

SageResult sage_console_unlock_achievement(const SageConsoleOps* ops, const char* opaque_id) {
    CONSOLE_DISPATCH(ops, presence, unlock_achievement, SAGE_ERR_UNSUPPORTED, opaque_id);
}
SageResult sage_console_progress_achievement(const SageConsoleOps* ops, const char* opaque_id,
                                             uint32_t progress_percent) {
    CONSOLE_DISPATCH(ops, presence, progress_achievement, SAGE_ERR_UNSUPPORTED, opaque_id, progress_percent);
}
SageResult sage_console_set_stat(const SageConsoleOps* ops, const char* opaque_id, int64_t value) {
    CONSOLE_DISPATCH(ops, presence, set_stat, SAGE_ERR_UNSUPPORTED, opaque_id, value);
}
SageResult sage_console_set_presence(const SageConsoleOps* ops, const char* opaque_status) {
    CONSOLE_DISPATCH(ops, presence, set_presence, SAGE_ERR_UNSUPPORTED, opaque_status);
}

int32_t sage_console_supports_hdr(const SageConsoleOps* ops) {
    if (!ops || !ops->video || !ops->video->supports_hdr) return 0;
    return ops->video->supports_hdr(ops->backend);
}
SageResult sage_console_get_hdr_metadata(const SageConsoleOps* ops,
                                         SageConsoleHdrMetadata* out_metadata) {
    CONSOLE_DISPATCH(ops, video, get_hdr_metadata, SAGE_ERR_UNSUPPORTED, out_metadata);
}
int32_t sage_console_is_docked(const SageConsoleOps* ops) {
    if (!ops || !ops->video || !ops->video->is_docked) return 0;
    return ops->video->is_docked(ops->backend);
}
SageResult sage_console_set_resolution_change_callback(const SageConsoleOps* ops,
                                                       SageConsoleResolutionChangeFn fn,
                                                       void* user_data) {
    CONSOLE_DISPATCH(ops, video, set_resolution_change_callback, SAGE_ERR_UNSUPPORTED, fn, user_data);
}

SageResult sage_console_net_send(const SageConsoleOps* ops, const void* data, size_t size) {
    CONSOLE_DISPATCH(ops, network, send, SAGE_ERR_UNSUPPORTED, data, size);
}
SageResult sage_console_net_recv(const SageConsoleOps* ops, void* dst, size_t capacity,
                                 size_t* out_read) {
    CONSOLE_DISPATCH(ops, network, recv, SAGE_ERR_UNSUPPORTED, dst, capacity, out_read);
}
