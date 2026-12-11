/* SPDX-License-Identifier: Apache-2.0 */
/* Non-Vulkan / KUMO / OpenGL fallback: the Vibrant tier-3 backend is compiled
 * out and .vbr volumes report unavailable so callers stay on SAGEVDB1. */
#include "sage_volume_vibrant.h"

int32_t sage_volume_vibrant_available(void) { return 0; }
const SageVolumePlaybackOps *sage_volume_vibrant_ops(void) { return NULL; }

SageResult sage_volume_vibrant_gpu_config_default(SageVolumeVibrantGpuConfig *out_config,
                                                  const SageVolumePlayer *player) {
    (void)player;
    if (out_config)
        *out_config = (SageVolumeVibrantGpuConfig){0};
    return SAGE_ERR_NOT_FOUND;
}
SageVolumeVibrantGpu *sage_volume_vibrant_gpu_create(SageGpuDevice *gpu,
                                                     const SageVolumePlayer *player,
                                                     const SageVolumeVibrantGpuConfig *config) {
    (void)gpu;
    (void)player;
    (void)config;
    return NULL;
}
void sage_volume_vibrant_gpu_destroy(SageVolumeVibrantGpu *renderer) { (void)renderer; }
SageResult sage_volume_vibrant_gpu_draw(SageVolumeVibrantGpu *renderer,
                                        const SageVolumePlayer *player, SageGpuTexture scene_depth,
                                        SageGpuTexture target,
                                        const SageFluidRenderView *view) {
    (void)renderer;
    (void)player;
    (void)scene_depth;
    (void)target;
    (void)view;
    return SAGE_ERR_NOT_FOUND;
}
void sage_volume_vibrant_gpu_get_stats(const SageVolumeVibrantGpu *renderer,
                                       SageVolumeVibrantGpuStats *out_stats) {
    (void)renderer;
    if (out_stats)
        *out_stats = (SageVolumeVibrantGpuStats){0};
}
