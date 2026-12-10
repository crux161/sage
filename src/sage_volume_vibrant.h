/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M20.5 Tier 3 cinematic volume backend: Vibrant (VBR1) .vbr player + Vulkan
 * HDDA renderer adapter. Private to the engine; the public boundary stays
 * C99-only and free of Vulkan types.
 *
 * Non-Vulkan/KUMO builds compile sage_volume_vibrant_stub.c instead; every
 * entry point below then reports unavailable and volume opens fall back to
 * SAGEVDB1 with zero broken symbols.
 */
#ifndef SAGE_VOLUME_VIBRANT_H
#define SAGE_VOLUME_VIBRANT_H
#include "sage/sage_fluid_render.h"
#include "sage/sage_gpu.h"
#include "sage/sage_volume.h"
#ifdef __cplusplus
extern "C" {
#endif

int32_t sage_volume_vibrant_available(void);
const SageVolumePlaybackOps *sage_volume_vibrant_ops(void);

typedef struct SageVolumeVibrantGpu SageVolumeVibrantGpu;
typedef struct SageVolumeVibrantGpuConfig {
    uint32_t atlas_slots;        /* 0 = 2 x max leaves per frame (Vibrant M5 default) */
    uint64_t ring_payload_bytes; /* 0 = max frame payload bytes */
    uint32_t shadow_dim;         /* 0 = 64 */
    float sigma_scale;           /* 0 = 0.12 extinction per density metre */
    float albedo;                /* 0 = 0.9 */
    float ambient;               /* 0 = 0.12 */
    float history_blend;         /* 0 = 0.9 temporal blend weight */
    uint64_t memory_budget_bytes; /* atlas + ring + transient image budget */
} SageVolumeVibrantGpuConfig;
typedef struct SageVolumeVibrantGpuStats {
    uint32_t frame_index;
    uint32_t leaf_count;
    uint32_t atlas_slots;
    uint32_t uploads;
    uint32_t decodes;
    uint32_t frames_drawn;
    uint64_t payload_bytes;
    uint64_t gpu_bytes;
} SageVolumeVibrantGpuStats;

/* Fills defaults from the player's frame statistics (image size is chosen at
 * draw time). Returns SAGE_ERR_NOT_FOUND when the backend is compiled out. */
SageResult sage_volume_vibrant_gpu_config_default(SageVolumeVibrantGpuConfig *out_config,
                                                  const SageVolumePlayer *player);
SageVolumeVibrantGpu *sage_volume_vibrant_gpu_create(SageGpuDevice *gpu,
                                                     const SageVolumePlayer *player,
                                                     const SageVolumeVibrantGpuConfig *config);
void sage_volume_vibrant_gpu_destroy(SageVolumeVibrantGpu *renderer);
/* Records the stream upload + HDDA raymarch into SAGE's active frame command
 * buffer (must be inside sage_gpu_frame_begin and outside a render pass).
 * `target` is an RGBA16F SAMPLED|STORAGE texture; after the call it is in the
 * layout SAGE expects for sampling. `scene_depth` clips rays at opaque
 * geometry. Image size must match view->width/height. */
SageResult sage_volume_vibrant_gpu_draw(SageVolumeVibrantGpu *renderer,
                                        const SageVolumePlayer *player, SageGpuTexture scene_depth,
                                        SageGpuTexture target,
                                        const SageFluidRenderView *view);
void sage_volume_vibrant_gpu_get_stats(const SageVolumeVibrantGpu *renderer,
                                       SageVolumeVibrantGpuStats *out_stats);

#ifdef __cplusplus
}
#endif
#endif
