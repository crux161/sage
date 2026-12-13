/* SPDX-License-Identifier: Apache-2.0 */
/* libFuzzer parser entry points. All owning parsers share a strict allocation
 * budget, so malformed dimensions/counts cannot turn a tiny input into OOM. */
#include "sage/sage_asset.h"
#include "sage/sage_field.h"
#include "sage/sage_swe.h"
#include "sage/sage_trace.h"
#include "sage/sage_volume.h"
#include <cstring>
struct Input {
    const uint8_t *data;
    size_t size;
};
static uint64_t clock_ns(void *) { return 0; }
static SageResult read(void *raw, uint64_t offset, void *out, size_t size) {
    const auto *in = (const Input *)raw;
    if (offset > in->size || size > in->size - offset)
        return SAGE_ERR_NOT_FOUND;
    std::memcpy(out, in->data + (size_t)offset, size);
    return SAGE_OK;
}
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > 1024 * 1024)
        return 0;
    auto config = sage_trace_config_default();
    config.capacity = 1;
    config.clock_ns = clock_ns;
    auto *trace = sage_trace_create(&config, nullptr);
    auto *monitor = sage_trace_allocator_create(trace, nullptr, "fuzz.parsers", 8u << 20);
    if (!monitor) {
        sage_trace_destroy(trace);
        return 0;
    }
    SageAllocator allocator{};
    sage_trace_allocator_get(monitor, &allocator);
    SageSchemaView schema{};
    (void)sage_schema_parse(data, size, &schema);
    SageFieldQuality quality{};
    (void)sage_field_settings_read(data, size, &quality);
    auto *world = sage_swe_checkpoint_read(data, size, &allocator);
    if (world)
        sage_swe_destroy(world);
    Input input{data, size};
    SageVolumeSource source{&input, size, read};
    auto vc = sage_volume_config_default();
    vc.memory_budget_bytes = 8u << 20;
    auto *volume = sage_volume_open(&vc, &source, &allocator);
    if (volume) {
        sage_volume_seek(volume, 0, 0);
        sage_volume_close(volume);
    }
    auto *vfs = sage_vfs_memory_create(&allocator);
    if (vfs) {
        sage_vfs_memory_mount(vfs, "fuzz.sagepack", data, size);
        auto ac = sage_asset_manager_config_default();
        ac.max_assets = 4;
        auto *assets = sage_asset_manager_create(&ac, &allocator);
        if (assets) {
            (void)sage_asset_mount_pack(assets, vfs, "fuzz.sagepack");
            sage_asset_manager_destroy(assets);
        }
        sage_vfs_destroy(vfs);
    }
    // A parser leaking ownership is itself a fuzz failure.
    if (sage_trace_allocator_destroy(monitor) != SAGE_OK)
        __builtin_trap();
    sage_trace_destroy(trace);
    return 0;
}
