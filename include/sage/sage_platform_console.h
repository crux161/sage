/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SageConsoleOps / SagePlatformLayer — the open, zero-NDA console socket.
 *
 * Licensed studios and porting houses attach NDA-gated console backends
 * OUT-OF-TREE by filling this versioned C99 vtable; no proprietary SDK code
 * lives in the SAGE tree. It extends the SagePlatformOps / KUMO-adapter
 * pattern with the certification seams consoles require beyond windowing:
 * lifecycle & certification, save data & accounts, input extras,
 * achievements/stats/presence, audio/video capabilities, and a reserved
 * (null-defaulted) networking transport seam.
 *
 * Every sub-table is nullable and every hook is null-checked by the dispatch
 * helpers, so a partial backend (or the built-in desktop stub) is always safe.
 * Pure C99: zero OS / SDL / Vulkan / C++ types (relibc / KUMO safe).
 */
#ifndef SAGE_PLATFORM_CONSOLE_H
#define SAGE_PLATFORM_CONSOLE_H

#include <stddef.h>
#include <stdint.h>

#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_CONSOLE_OPS_ABI_VERSION 1u

/* =========================================================================
 * Sub-table: lifecycle & certification
 * =========================================================================*/
typedef enum SageConsoleThermalState {
    SAGE_CONSOLE_THERMAL_NORMAL = 0,
    SAGE_CONSOLE_THERMAL_CONSTRAINED = 1,
    SAGE_CONSOLE_THERMAL_CRITICAL = 2
} SageConsoleThermalState;

/* Memory-pressure levels handed to the registered callback (0 = none). */
typedef void (*SageConsoleMemoryPressureFn)(void* user_data, uint32_t level);
/* Diagnostic sink the backend may emit certification/log lines into. */
typedef void (*SageConsoleDiagnosticFn)(void* user_data, const char* message);

typedef struct SageConsoleLifecycleOps {
    uint32_t struct_size;
    SageResult (*suspend)(void* backend);
    SageResult (*resume)(void* backend);
    /* Constrained / focus mode (low-power, background, or reduced-footprint). */
    SageResult (*set_constrained_mode)(void* backend, int32_t constrained);
    SageConsoleThermalState (*get_thermal_state)(void* backend);
    SageResult (*set_memory_pressure_callback)(void* backend,
                                               SageConsoleMemoryPressureFn fn,
                                               void* user_data);
    SageResult (*set_diagnostic_sink)(void* backend,
                                      SageConsoleDiagnosticFn fn,
                                      void* user_data);
} SageConsoleLifecycleOps;

/* =========================================================================
 * Sub-table: save data & accounts (slot/user-scoped, quota-aware, no ambient
 * POSIX paths — `mount_id` and `path` are opaque container-relative names).
 * =========================================================================*/
typedef struct SageConsoleSaveDataOps {
    uint32_t struct_size;
    SageResult (*mount)(void* backend, uint32_t user_slot, const char* mount_id);
    SageResult (*unmount)(void* backend, uint32_t user_slot);
    SageResult (*read)(void* backend, uint32_t user_slot, const char* path,
                       void* dst, size_t dst_capacity, size_t* out_read);
    SageResult (*write)(void* backend, uint32_t user_slot, const char* path,
                        const void* src, size_t src_size);
    SageResult (*commit)(void* backend, uint32_t user_slot);
    SageResult (*query_quota)(void* backend, uint32_t user_slot,
                              uint64_t* out_total_bytes, uint64_t* out_used_bytes);
} SageConsoleSaveDataOps;

/* =========================================================================
 * Sub-table: input extras
 * =========================================================================*/
typedef void (*SageConsoleDisconnectFn)(void* user_data, uint32_t device_index);

typedef struct SageConsoleInputOps {
    uint32_t struct_size;
    SageResult (*assign_player_slot)(void* backend, uint32_t device_index,
                                     uint32_t player_slot);
    SageResult (*set_disconnect_callback)(void* backend,
                                          SageConsoleDisconnectFn fn,
                                          void* user_data);
    SageResult (*set_rumble)(void* backend, uint32_t device_index,
                             float low_frequency, float high_frequency,
                             uint32_t duration_ms);
    int32_t (*has_motion_gyro)(void* backend, uint32_t device_index);
    SageResult (*read_motion_gyro)(void* backend, uint32_t device_index,
                                   float out_accel_xyz[3], float out_gyro_xyz[3]);
} SageConsoleInputOps;

/* =========================================================================
 * Sub-table: achievements / stats & presence (opaque platform IDs)
 * =========================================================================*/
typedef struct SageConsolePresenceOps {
    uint32_t struct_size;
    SageResult (*unlock_achievement)(void* backend, const char* opaque_id);
    SageResult (*progress_achievement)(void* backend, const char* opaque_id,
                                       uint32_t progress_percent);
    SageResult (*set_stat)(void* backend, const char* opaque_id, int64_t value);
    SageResult (*set_presence)(void* backend, const char* opaque_status);
} SageConsolePresenceOps;

/* =========================================================================
 * Sub-table: audio/video capabilities
 * =========================================================================*/
typedef struct SageConsoleHdrMetadata {
    float max_luminance_nits;
    float min_luminance_nits;
    float max_content_light_nits;
    float max_frame_avg_light_nits;
    uint32_t color_primaries; /* platform-specific enum, opaque here */
    uint32_t transfer_function;
} SageConsoleHdrMetadata;

typedef void (*SageConsoleResolutionChangeFn)(void* user_data,
                                              int32_t width_px,
                                              int32_t height_px,
                                              int32_t docked);

typedef struct SageConsoleVideoOps {
    uint32_t struct_size;
    int32_t (*supports_hdr)(void* backend);
    SageResult (*get_hdr_metadata)(void* backend, SageConsoleHdrMetadata* out_metadata);
    int32_t (*is_docked)(void* backend);
    SageResult (*set_resolution_change_callback)(void* backend,
                                                 SageConsoleResolutionChangeFn fn,
                                                 void* user_data);
} SageConsoleVideoOps;

/* =========================================================================
 * Sub-table: networking transport seam (reserved; null-defaulted so future
 * multiplayer hooks can be added without breaking ABI).
 * =========================================================================*/
typedef struct SageConsoleNetworkOps {
    uint32_t struct_size;
    SageResult (*send)(void* backend, const void* data, size_t size);
    SageResult (*recv)(void* backend, void* dst, size_t capacity, size_t* out_read);
} SageConsoleNetworkOps;

/* =========================================================================
 * Top-level versioned vtable
 * =========================================================================*/
typedef struct SageConsoleOps {
    uint32_t abi_version;   /* SAGE_CONSOLE_OPS_ABI_VERSION */
    uint32_t struct_size;   /* sizeof(SageConsoleOps) of the caller's build */
    const char* name;       /* backend display name (e.g. "desktop-stub") */
    void* backend;          /* opaque backend handle passed to every hook */
    const SageConsoleLifecycleOps* lifecycle; /* nullable */
    const SageConsoleSaveDataOps* save_data;  /* nullable */
    const SageConsoleInputOps* input;         /* nullable */
    const SageConsolePresenceOps* presence;   /* nullable */
    const SageConsoleVideoOps* video;         /* nullable */
    const SageConsoleNetworkOps* network;     /* nullable, reserved */
} SageConsoleOps;

/*
 * Validates a candidate vtable: non-NULL, matching abi_version, and a
 * struct_size at least as large as this build's SageConsoleOps (a newer,
 * larger struct from a future minor build is accepted; only the known prefix
 * is read). Returns SAGE_OK or SAGE_ERR_ARGUMENT.
 */
SageResult sage_console_ops_validate(const SageConsoleOps* ops);

/* Built-in no-op desktop stub: every sub-table NULL, always safe to dispatch. */
const SageConsoleOps* sage_console_ops_stub(void);

/* =========================================================================
 * Null-safe dispatch helpers. Each returns SAGE_ERR_UNSUPPORTED when the
 * corresponding sub-table or hook is absent (never dereferences NULL).
 * =========================================================================*/
SageResult sage_console_suspend(const SageConsoleOps* ops);
SageResult sage_console_resume(const SageConsoleOps* ops);
SageResult sage_console_set_constrained_mode(const SageConsoleOps* ops, int32_t constrained);
SageConsoleThermalState sage_console_get_thermal_state(const SageConsoleOps* ops);
SageResult sage_console_set_memory_pressure_callback(const SageConsoleOps* ops,
                                                     SageConsoleMemoryPressureFn fn,
                                                     void* user_data);
SageResult sage_console_set_diagnostic_sink(const SageConsoleOps* ops,
                                            SageConsoleDiagnosticFn fn,
                                            void* user_data);

SageResult sage_console_save_mount(const SageConsoleOps* ops, uint32_t user_slot,
                                   const char* mount_id);
SageResult sage_console_save_unmount(const SageConsoleOps* ops, uint32_t user_slot);
SageResult sage_console_save_read(const SageConsoleOps* ops, uint32_t user_slot,
                                  const char* path, void* dst, size_t dst_capacity,
                                  size_t* out_read);
SageResult sage_console_save_write(const SageConsoleOps* ops, uint32_t user_slot,
                                   const char* path, const void* src, size_t src_size);
SageResult sage_console_save_commit(const SageConsoleOps* ops, uint32_t user_slot);
SageResult sage_console_save_query_quota(const SageConsoleOps* ops, uint32_t user_slot,
                                         uint64_t* out_total_bytes, uint64_t* out_used_bytes);

SageResult sage_console_assign_player_slot(const SageConsoleOps* ops,
                                           uint32_t device_index, uint32_t player_slot);
SageResult sage_console_set_disconnect_callback(const SageConsoleOps* ops,
                                                SageConsoleDisconnectFn fn, void* user_data);
SageResult sage_console_set_rumble(const SageConsoleOps* ops, uint32_t device_index,
                                   float low_frequency, float high_frequency,
                                   uint32_t duration_ms);
int32_t sage_console_has_motion_gyro(const SageConsoleOps* ops, uint32_t device_index);
SageResult sage_console_read_motion_gyro(const SageConsoleOps* ops, uint32_t device_index,
                                         float out_accel_xyz[3], float out_gyro_xyz[3]);

SageResult sage_console_unlock_achievement(const SageConsoleOps* ops, const char* opaque_id);
SageResult sage_console_progress_achievement(const SageConsoleOps* ops, const char* opaque_id,
                                             uint32_t progress_percent);
SageResult sage_console_set_stat(const SageConsoleOps* ops, const char* opaque_id, int64_t value);
SageResult sage_console_set_presence(const SageConsoleOps* ops, const char* opaque_status);

int32_t sage_console_supports_hdr(const SageConsoleOps* ops);
SageResult sage_console_get_hdr_metadata(const SageConsoleOps* ops,
                                         SageConsoleHdrMetadata* out_metadata);
int32_t sage_console_is_docked(const SageConsoleOps* ops);
SageResult sage_console_set_resolution_change_callback(const SageConsoleOps* ops,
                                                       SageConsoleResolutionChangeFn fn,
                                                       void* user_data);

SageResult sage_console_net_send(const SageConsoleOps* ops, const void* data, size_t size);
SageResult sage_console_net_recv(const SageConsoleOps* ops, void* dst, size_t capacity,
                                 size_t* out_read);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PLATFORM_CONSOLE_H */
