/* SPDX-License-Identifier: Apache-2.0 */
/* Standalone out-of-tree C++17 consumer built strictly against an installed sage-sdk/ pack. */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_ecs.h"
#include "sage/sage_gpu.h"
#include "sage/sage_render_graph.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_render3d.h"
#include "sage/sage_trace.h"
#include "sage/sage_scenes.h"
#include "sage/sage_save.h"

#include <cstdio>
#include <cstring>
#include <chrono>

static uint64_t clock_ns(void*) {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

int main() {
    SageBuildInfo bi{};
    sage_build_info_get(&bi);
    if (bi.sdk_abi_version != SAGE_SDK_ABI_VERSION || !bi.version_string || !bi.version_string[0]) {
        std::fprintf(stderr, "sdk_consumer: invalid SageBuildInfo\n");
        return 1;
    }

    SageWorldConfig wcfg = sage_ecs_config_default();
    SageWorld* world = sage_ecs_world_create(&wcfg);
    if (!world) return 1;
    SageEntity e = sage_ecs_entity_create(world);
    if (e == SAGE_NULL_ENTITY) {
        sage_ecs_world_destroy(world);
        return 1;
    }
    sage_ecs_world_destroy(world);

    auto trace_config = sage_trace_config_default();
    trace_config.clock_ns = clock_ns;
    auto* trace = sage_trace_create(&trace_config, nullptr);
    if (!trace) return 1;
    auto scope = sage_trace_begin(trace, SAGE_TRACE_CPU, "sdk.consumer", 0);
    if (sage_trace_end(&scope, SAGE_OK) != SAGE_OK ||
        sage_trace_write_json(trace, nullptr, 0) == 0 ||
        sage_trace_destroy(trace) != SAGE_OK) return 1;

    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
    gcfg.budget_profile = SAGE_BUDGET_AUTHORING;
    SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
    if (!gpu) return 1;
    auto *graph=sage_graph_create(gpu,nullptr,nullptr);
    if(!graph || sage_graph_compile(graph)!=SAGE_OK || sage_graph_execute(graph)!=SAGE_OK || sage_graph_destroy(graph)!=SAGE_OK)return 1;
    sage_gpu_device_destroy(gpu);

    auto* scenes = sage_scenes_create(nullptr, nullptr);
    auto* saves = sage_save_create(nullptr, nullptr);
    if (!scenes || !saves || sage_scenes_destroy(scenes) != SAGE_OK || sage_save_destroy(saves) != SAGE_OK) return 1;
    /* Force the host-only adapter archive into this external link. */
    if (sage_save_file_open("/sage/nonexistent/sdk/smoke", nullptr) != nullptr) return 1;

    SagePackConfig pcfg = sage_pack_config_default();
    SagePackContext* pctx = sage_pack_context_create(&pcfg);
    if (!pctx) return 1;
    sage_pack_context_destroy(pctx);

    std::printf("sdk_consumer_cmake PASSED (SAGE %s abi=%u target=%s)\n",
                sage_version_string(), sage_sdk_abi_version(), sage_target_triple_string());
    return 0;
}
