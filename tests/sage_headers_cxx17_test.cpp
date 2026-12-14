/* SPDX-License-Identifier: Apache-2.0 */
/* Strict ISO C++17 public SDK header hygiene & extern "C" linkage test. */
#include "sage/sage_ai.h"
#include "sage/sage_anim.h"
#include "sage/sage_asset.h"
#include "sage/sage_audio.h"
#include "sage/sage_audio_sdl3.h"
#include "sage/sage_build_info.h"
#include "sage/sage_denoise.h"
#include "sage/sage_ecs.h"
#include "sage/sage_gpu.h"
#include "sage/sage_gpu_ext.h"
#include "sage/sage_render_graph.h"
#include "sage/sage_guid.h"
#include "sage/sage_fluid.h"
#include "sage/sage_fluid_render.h"
#include "sage/sage_volume.h"
#include "sage/sage_volume_pack.h"
#include "sage/sage_jobs.h"
#include "sage/sage_material.h"
#include "sage/sage_npu_contract.h"
#include "sage/sage_pack.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_console.h"
#include "sage/sage_platform_kumo.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_player.h"
#include "sage/sage_profile.h"
#include "sage/sage_radio.h"
#include "sage/sage_render3d.h"
#include "sage/sage_renderer.h"
#include "sage/sage_replay.h"
#include "sage/sage_rt.h"
#include "sage/sage_rt_hw.h"
#include "sage/sage_script.h"
#include "sage/sage_seq.h"
#include "sage/sage_sky.h"
#include "sage/sage_stream.h"
#include "sage/sage_trace.h"
#include "sage/sage_ui.h"
#include "sage/sage_vehicle.h"
#include "sage/sage_vfx.h"

#include <cstdio>
#include <cstring>

int main() {
    SageBuildInfo bi{};
    sage_build_info_get(&bi);
    if (bi.sdk_abi_version != SAGE_SDK_ABI_VERSION) {
        std::fprintf(stderr, "ABI mismatch in C++17 test\n");
        return 1;
    }
    SageWorldConfig cfg = sage_ecs_config_default();
    SageWorld* w = sage_ecs_world_create(&cfg);
    if (!w) {
        std::fprintf(stderr, "sage_ecs_world_create failed\n");
        return 1;
    }
    SageEntity e = sage_ecs_entity_create(w);
    if (e == SAGE_NULL_ENTITY) {
        sage_ecs_world_destroy(w);
        return 1;
    }
    sage_ecs_world_destroy(w);
    std::printf("sage_headers_cxx17_test PASSED (SAGE %s abi=%u)\n",
                sage_version_string(), sage_sdk_abi_version());
    return 0;
}
