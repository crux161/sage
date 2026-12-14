/* SPDX-License-Identifier: Apache-2.0 */
/* Strict ISO C99 public SDK header hygiene & build-info verification test. */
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

#include <stdio.h>
#include <string.h>

int main(void) {
    SageBuildInfo bi;
    memset(&bi, 0, sizeof(bi));
    sage_build_info_get(&bi);

    if (bi.version_major != SAGE_VERSION_MAJOR ||
        bi.version_minor != SAGE_VERSION_MINOR ||
        bi.version_patch != SAGE_VERSION_PATCH) {
        fprintf(stderr, "version mismatch in SageBuildInfo\n");
        return 1;
    }
    if (bi.sdk_abi_version != SAGE_SDK_ABI_VERSION ||
        sage_sdk_abi_version() != SAGE_SDK_ABI_VERSION) {
        fprintf(stderr, "SDK ABI version mismatch\n");
        return 1;
    }
    if (!bi.version_string || strcmp(bi.version_string, sage_version_string()) != 0 ||
        strcmp(bi.version_string, SAGE_VERSION_STRING) != 0) {
        fprintf(stderr, "version_string mismatch\n");
        return 1;
    }
    if (sage_version_packed() !=
        SAGE_MAKE_VERSION(SAGE_VERSION_MAJOR, SAGE_VERSION_MINOR, SAGE_VERSION_PATCH)) {
        fprintf(stderr, "packed version mismatch\n");
        return 1;
    }
    if (!bi.target_triple || bi.target_triple[0] == '\0' ||
        strcmp(bi.target_triple, sage_target_triple_string()) != 0) {
        fprintf(stderr, "target_triple missing\n");
        return 1;
    }
    if (!bi.git_sha || bi.git_sha[0] == '\0' ||
        strcmp(bi.git_sha, sage_git_sha_string()) != 0) {
        fprintf(stderr, "git_sha missing\n");
        return 1;
    }

    printf("sage_headers_c99_test PASSED (SAGE %s abi=%u target=%s git=%s)\n",
           bi.version_string, bi.sdk_abi_version, bi.target_triple, bi.git_sha);
    return 0;
}
