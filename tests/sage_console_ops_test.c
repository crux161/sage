/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S6 exit test (part 1): SageConsoleOps versioned registration, lifecycle and
 * save-data dispatch against the reference desktop stub plus a recording mock
 * backend. Zero proprietary SDK code — the mock is a plain in-memory model.
 */
#include "sage/sage_platform_console.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* =========================================================================
 * Recording mock backend (a tiny in-memory save-data model)
 * =========================================================================*/
typedef struct MockBackend {
    int suspend_calls;
    int resume_calls;
    int constrained_last;
    int thermal_state;
    SageConsoleMemoryPressureFn pressure_fn;
    void* pressure_user;
    SageConsoleDiagnosticFn diag_fn;
    void* diag_user;

    uint32_t mounted_slot;
    int mounted;
    uint8_t storage[256];
    size_t stored_size;
    uint64_t quota_total;
    uint64_t quota_used;
    int commit_calls;

    uint32_t last_player_slot;
    uint32_t last_device;
    float last_rumble_low;
    SageConsoleDisconnectFn disconnect_fn;
    void* disconnect_user;

    int unlock_calls;
    char last_achievement[64];
    int64_t last_stat;
    char last_presence[64];

    int hdr_supported;
    int docked;
    SageConsoleResolutionChangeFn res_fn;
    void* res_user;

    uint8_t net_tx[128];
    size_t net_tx_size;
} MockBackend;

static SageResult mock_suspend(void* b) { ((MockBackend*)b)->suspend_calls++; return SAGE_OK; }
static SageResult mock_resume(void* b) { ((MockBackend*)b)->resume_calls++; return SAGE_OK; }
static SageResult mock_constrained(void* b, int32_t c) {
    ((MockBackend*)b)->constrained_last = c; return SAGE_OK;
}
static SageConsoleThermalState mock_thermal(void* b) {
    return (SageConsoleThermalState)((MockBackend*)b)->thermal_state;
}
static SageResult mock_pressure(void* b, SageConsoleMemoryPressureFn fn, void* u) {
    MockBackend* m = (MockBackend*)b; m->pressure_fn = fn; m->pressure_user = u; return SAGE_OK;
}
static SageResult mock_diag(void* b, SageConsoleDiagnosticFn fn, void* u) {
    MockBackend* m = (MockBackend*)b; m->diag_fn = fn; m->diag_user = u; return SAGE_OK;
}

static SageResult mock_mount(void* b, uint32_t slot, const char* id) {
    MockBackend* m = (MockBackend*)b;
    if (!id) return SAGE_ERR_ARGUMENT;
    m->mounted_slot = slot; m->mounted = 1; return SAGE_OK;
}
static SageResult mock_unmount(void* b, uint32_t slot) {
    MockBackend* m = (MockBackend*)b;
    if (!m->mounted || m->mounted_slot != slot) return SAGE_ERR_NOT_FOUND;
    m->mounted = 0; return SAGE_OK;
}
static SageResult mock_write(void* b, uint32_t slot, const char* path,
                             const void* src, size_t n) {
    MockBackend* m = (MockBackend*)b;
    (void)path;
    if (!m->mounted || m->mounted_slot != slot) return SAGE_ERR_NOT_FOUND;
    if (n > sizeof(m->storage)) return SAGE_ERR_LIMIT;
    memcpy(m->storage, src, n); m->stored_size = n; m->quota_used = n;
    return SAGE_OK;
}
static SageResult mock_read(void* b, uint32_t slot, const char* path,
                            void* dst, size_t cap, size_t* out_read) {
    MockBackend* m = (MockBackend*)b;
    (void)path;
    if (!m->mounted || m->mounted_slot != slot) return SAGE_ERR_NOT_FOUND;
    if (cap < m->stored_size) return SAGE_ERR_LIMIT;
    memcpy(dst, m->storage, m->stored_size);
    if (out_read) *out_read = m->stored_size;
    return SAGE_OK;
}
static SageResult mock_commit(void* b, uint32_t slot) {
    MockBackend* m = (MockBackend*)b;
    if (!m->mounted || m->mounted_slot != slot) return SAGE_ERR_NOT_FOUND;
    m->commit_calls++; return SAGE_OK;
}
static SageResult mock_quota(void* b, uint32_t slot, uint64_t* total, uint64_t* used) {
    MockBackend* m = (MockBackend*)b;
    (void)slot;
    if (total) *total = m->quota_total;
    if (used) *used = m->quota_used;
    return SAGE_OK;
}

static SageResult mock_assign(void* b, uint32_t dev, uint32_t slot) {
    MockBackend* m = (MockBackend*)b; m->last_device = dev; m->last_player_slot = slot; return SAGE_OK;
}
static SageResult mock_disconnect(void* b, SageConsoleDisconnectFn fn, void* u) {
    MockBackend* m = (MockBackend*)b; m->disconnect_fn = fn; m->disconnect_user = u; return SAGE_OK;
}
static SageResult mock_rumble(void* b, uint32_t dev, float lo, float hi, uint32_t ms) {
    MockBackend* m = (MockBackend*)b;
    (void)dev; (void)hi; (void)ms;
    m->last_rumble_low = lo; return SAGE_OK;
}
static int32_t mock_has_gyro(void* b, uint32_t dev) { (void)b; (void)dev; return 1; }
static SageResult mock_gyro(void* b, uint32_t dev, float acc[3], float gyr[3]) {
    (void)b; (void)dev;
    acc[0] = 0.0f; acc[1] = -9.81f; acc[2] = 0.0f;
    gyr[0] = gyr[1] = gyr[2] = 0.0f;
    return SAGE_OK;
}

static SageResult mock_unlock(void* b, const char* id) {
    MockBackend* m = (MockBackend*)b;
    m->unlock_calls++;
    strncpy(m->last_achievement, id ? id : "", sizeof(m->last_achievement) - 1u);
    return SAGE_OK;
}
static SageResult mock_progress(void* b, const char* id, uint32_t pct) {
    (void)b; (void)id; (void)pct; return SAGE_OK;
}
static SageResult mock_stat(void* b, const char* id, int64_t v) {
    MockBackend* m = (MockBackend*)b; (void)id; m->last_stat = v; return SAGE_OK;
}
static SageResult mock_presence(void* b, const char* s) {
    MockBackend* m = (MockBackend*)b;
    strncpy(m->last_presence, s ? s : "", sizeof(m->last_presence) - 1u);
    return SAGE_OK;
}

static int32_t mock_hdr(void* b) { return ((MockBackend*)b)->hdr_supported; }
static SageResult mock_hdr_meta(void* b, SageConsoleHdrMetadata* out) {
    (void)b;
    if (!out) return SAGE_ERR_ARGUMENT;
    out->max_luminance_nits = 1000.0f;
    out->min_luminance_nits = 0.001f;
    out->max_content_light_nits = 1000.0f;
    out->max_frame_avg_light_nits = 400.0f;
    out->color_primaries = 1u;
    out->transfer_function = 2u;
    return SAGE_OK;
}
static int32_t mock_docked(void* b) { return ((MockBackend*)b)->docked; }
static SageResult mock_res(void* b, SageConsoleResolutionChangeFn fn, void* u) {
    MockBackend* m = (MockBackend*)b; m->res_fn = fn; m->res_user = u; return SAGE_OK;
}
static SageResult mock_send(void* b, const void* data, size_t n) {
    MockBackend* m = (MockBackend*)b;
    if (n > sizeof(m->net_tx)) return SAGE_ERR_LIMIT;
    memcpy(m->net_tx, data, n); m->net_tx_size = n; return SAGE_OK;
}
static SageResult mock_recv(void* b, void* dst, size_t cap, size_t* out_read) {
    MockBackend* m = (MockBackend*)b;
    if (cap < m->net_tx_size) return SAGE_ERR_LIMIT;
    memcpy(dst, m->net_tx, m->net_tx_size);
    if (out_read) *out_read = m->net_tx_size;
    return SAGE_OK;
}

static const SageConsoleLifecycleOps mock_lifecycle = {
    (uint32_t)sizeof(SageConsoleLifecycleOps),
    mock_suspend, mock_resume, mock_constrained, mock_thermal, mock_pressure, mock_diag
};
static const SageConsoleSaveDataOps mock_save = {
    (uint32_t)sizeof(SageConsoleSaveDataOps),
    mock_mount, mock_unmount, mock_read, mock_write, mock_commit, mock_quota
};
static const SageConsoleInputOps mock_input = {
    (uint32_t)sizeof(SageConsoleInputOps),
    mock_assign, mock_disconnect, mock_rumble, mock_has_gyro, mock_gyro
};
static const SageConsolePresenceOps mock_presence_ops = {
    (uint32_t)sizeof(SageConsolePresenceOps),
    mock_unlock, mock_progress, mock_stat, mock_presence
};
static const SageConsoleVideoOps mock_video = {
    (uint32_t)sizeof(SageConsoleVideoOps),
    mock_hdr, mock_hdr_meta, mock_docked, mock_res
};
static const SageConsoleNetworkOps mock_network = {
    (uint32_t)sizeof(SageConsoleNetworkOps),
    mock_send, mock_recv
};

static void pressure_handler(void* user, uint32_t level) {
    *(uint32_t*)user = level;
}
static void diag_handler(void* user, const char* msg) {
    (void)msg;
    *(int*)user = 1;
}

int main(void) {
    /* ---- Reference stub: versioned registration + null-safe dispatch ---- */
    const SageConsoleOps* stub = sage_console_ops_stub();
    CHECK(stub != NULL);
    CHECK(stub->abi_version == SAGE_CONSOLE_OPS_ABI_VERSION);
    CHECK(stub->struct_size == (uint32_t)sizeof(SageConsoleOps));
    CHECK(sage_console_ops_validate(stub) == SAGE_OK);
    CHECK(stub->lifecycle == NULL && stub->save_data == NULL && stub->network == NULL);

    CHECK(sage_console_suspend(stub) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_resume(stub) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_set_constrained_mode(stub, 1) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_get_thermal_state(stub) == SAGE_CONSOLE_THERMAL_NORMAL);
    CHECK(sage_console_save_mount(stub, 0u, "save") == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_save_write(stub, 0u, "f", "x", 1u) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_save_commit(stub, 0u) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_has_motion_gyro(stub, 0u) == 0);
    CHECK(sage_console_supports_hdr(stub) == 0);
    CHECK(sage_console_is_docked(stub) == 0);
    CHECK(sage_console_unlock_achievement(stub, "a") == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_net_send(stub, "x", 1u) == SAGE_ERR_UNSUPPORTED);
    /* NULL ops is always safe. */
    CHECK(sage_console_suspend(NULL) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_save_read(NULL, 0u, "f", NULL, 0u, NULL) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_get_thermal_state(NULL) == SAGE_CONSOLE_THERMAL_NORMAL);

    /* ---- Versioned validation rejects bad candidates ---- */
    CHECK(sage_console_ops_validate(NULL) == SAGE_ERR_ARGUMENT);
    {
        SageConsoleOps bad = *stub;
        bad.abi_version = SAGE_CONSOLE_OPS_ABI_VERSION + 1u;
        CHECK(sage_console_ops_validate(&bad) == SAGE_ERR_ARGUMENT);
        bad = *stub;
        bad.struct_size = (uint32_t)sizeof(SageConsoleOps) - 1u;
        CHECK(sage_console_ops_validate(&bad) == SAGE_ERR_ARGUMENT);
        /* A newer, larger struct with matching ABI is accepted (forward compat). */
        bad = *stub;
        bad.struct_size = (uint32_t)sizeof(SageConsoleOps) + 16u;
        CHECK(sage_console_ops_validate(&bad) == SAGE_OK);
    }

    /* ---- Recording mock: full dispatch ---- */
    MockBackend mock;
    memset(&mock, 0, sizeof(mock));
    mock.thermal_state = SAGE_CONSOLE_THERMAL_CONSTRAINED;
    mock.quota_total = 1024u * 1024u;
    mock.hdr_supported = 1;
    mock.docked = 1;

    SageConsoleOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.abi_version = SAGE_CONSOLE_OPS_ABI_VERSION;
    ops.struct_size = (uint32_t)sizeof(SageConsoleOps);
    ops.name = "mock-console";
    ops.backend = &mock;
    ops.lifecycle = &mock_lifecycle;
    ops.save_data = &mock_save;
    ops.input = &mock_input;
    ops.presence = &mock_presence_ops;
    ops.video = &mock_video;
    ops.network = &mock_network;
    CHECK(sage_console_ops_validate(&ops) == SAGE_OK);

    /* Lifecycle & certification. */
    CHECK(sage_console_suspend(&ops) == SAGE_OK && mock.suspend_calls == 1);
    CHECK(sage_console_resume(&ops) == SAGE_OK && mock.resume_calls == 1);
    CHECK(sage_console_set_constrained_mode(&ops, 1) == SAGE_OK && mock.constrained_last == 1);
    CHECK(sage_console_get_thermal_state(&ops) == SAGE_CONSOLE_THERMAL_CONSTRAINED);
    uint32_t pressure_level = 0u;
    CHECK(sage_console_set_memory_pressure_callback(&ops, pressure_handler, &pressure_level) == SAGE_OK);
    CHECK(mock.pressure_fn == pressure_handler);
    mock.pressure_fn(mock.pressure_user, 2u);
    CHECK(pressure_level == 2u);
    int diag_seen = 0;
    CHECK(sage_console_set_diagnostic_sink(&ops, diag_handler, &diag_seen) == SAGE_OK);
    mock.diag_fn(mock.diag_user, "cert line");
    CHECK(diag_seen == 1);

    /* Save data & accounts: mount -> write -> commit -> read -> quota. */
    const uint8_t payload[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uint8_t readback[8];
    size_t got = 0u;
    uint64_t total = 0u, used = 0u;
    CHECK(sage_console_save_write(&ops, 0u, "slot0.bin", payload, sizeof(payload)) == SAGE_ERR_NOT_FOUND);
    CHECK(sage_console_save_mount(&ops, 0u, "user0-save") == SAGE_OK && mock.mounted);
    CHECK(sage_console_save_write(&ops, 0u, "slot0.bin", payload, sizeof(payload)) == SAGE_OK);
    CHECK(sage_console_save_commit(&ops, 0u) == SAGE_OK && mock.commit_calls == 1);
    CHECK(sage_console_save_read(&ops, 0u, "slot0.bin", readback, sizeof(readback), &got) == SAGE_OK);
    CHECK(got == sizeof(payload) && memcmp(readback, payload, sizeof(payload)) == 0);
    CHECK(sage_console_save_query_quota(&ops, 0u, &total, &used) == SAGE_OK);
    CHECK(total == 1024u * 1024u && used == sizeof(payload));
    /* Wrong slot is isolated. */
    CHECK(sage_console_save_read(&ops, 1u, "slot0.bin", readback, sizeof(readback), &got) == SAGE_ERR_NOT_FOUND);
    CHECK(sage_console_save_unmount(&ops, 0u) == SAGE_OK && !mock.mounted);

    /* Input extras. */
    CHECK(sage_console_assign_player_slot(&ops, 2u, 1u) == SAGE_OK);
    CHECK(mock.last_device == 2u && mock.last_player_slot == 1u);
    CHECK(sage_console_set_rumble(&ops, 0u, 0.5f, 0.25f, 200u) == SAGE_OK);
    CHECK(mock.last_rumble_low == 0.5f);
    CHECK(sage_console_has_motion_gyro(&ops, 0u) == 1);
    float acc[3], gyr[3];
    CHECK(sage_console_read_motion_gyro(&ops, 0u, acc, gyr) == SAGE_OK);
    CHECK(acc[1] == -9.81f);

    /* Achievements / stats / presence. */
    CHECK(sage_console_unlock_achievement(&ops, "achv_001") == SAGE_OK);
    CHECK(mock.unlock_calls == 1 && strcmp(mock.last_achievement, "achv_001") == 0);
    CHECK(sage_console_progress_achievement(&ops, "achv_002", 50u) == SAGE_OK);
    CHECK(sage_console_set_stat(&ops, "stat_kills", 42) == SAGE_OK && mock.last_stat == 42);
    CHECK(sage_console_set_presence(&ops, "In Menu") == SAGE_OK);
    CHECK(strcmp(mock.last_presence, "In Menu") == 0);

    /* Audio/video capabilities. */
    CHECK(sage_console_supports_hdr(&ops) == 1);
    CHECK(sage_console_is_docked(&ops) == 1);
    SageConsoleHdrMetadata hdr;
    CHECK(sage_console_get_hdr_metadata(&ops, &hdr) == SAGE_OK);
    CHECK(hdr.max_luminance_nits == 1000.0f && hdr.transfer_function == 2u);

    /* Reserved networking seam. */
    const uint8_t net_payload[4] = { 9, 8, 7, 6 };
    uint8_t net_back[4];
    size_t net_got = 0u;
    CHECK(sage_console_net_send(&ops, net_payload, sizeof(net_payload)) == SAGE_OK);
    CHECK(sage_console_net_recv(&ops, net_back, sizeof(net_back), &net_got) == SAGE_OK);
    CHECK(net_got == 4u && memcmp(net_back, net_payload, 4u) == 0);

    /* ---- Partial backend: absent sub-tables stay null-safe ---- */
    SageConsoleOps partial = ops;
    partial.save_data = NULL;
    partial.presence = NULL;
    partial.network = NULL;
    CHECK(sage_console_ops_validate(&partial) == SAGE_OK);
    CHECK(sage_console_save_mount(&partial, 0u, "x") == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_unlock_achievement(&partial, "a") == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_net_send(&partial, "x", 1u) == SAGE_ERR_UNSUPPORTED);
    CHECK(sage_console_suspend(&partial) == SAGE_OK); /* lifecycle still present */

    if (failures == 0) {
        printf("sage_console_ops_test: all checks passed\n");
        return 0;
    }
    fprintf(stderr, "sage_console_ops_test: %d check(s) failed\n", failures);
    return 1;
}
