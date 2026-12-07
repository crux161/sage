/* SPDX-License-Identifier: Apache-2.0 */
/* Standalone out-of-tree C++17 consumer built strictly against an installed sage-sdk/ pack. */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_ecs.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_render3d.h"

#include <cstdio>
#include <cstring>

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

    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
    gcfg.budget_profile = SAGE_BUDGET_AUTHORING;
    SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
    if (!gpu) return 1;
    sage_gpu_device_destroy(gpu);

    SagePackConfig pcfg = sage_pack_config_default();
    SagePackContext* pctx = sage_pack_context_create(&pcfg);
    if (!pctx) return 1;
    sage_pack_context_destroy(pctx);

    std::printf("sdk_consumer_cmake PASSED (SAGE %s abi=%u target=%s)\n",
                sage_version_string(), sage_sdk_abi_version(), sage_target_triple_string());
    return 0;
}
