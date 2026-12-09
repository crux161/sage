/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_VOLUME_PACK_H
#define SAGE_VOLUME_PACK_H
#include "sage_volume.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Host-only compiler. Voxel order is x + nx*(y + ny*z), centres at
 * origin+(index+.5)*voxel_size. Channels are density and temperature (kelvin).
 * Quantization uses round-to-nearest, saturating at the specified maxima.
 * read_frame fills one dense frame; it can decode .vdb via an external host
 * importer without linking that importer into any engine runtime archive. */
typedef enum SageVolumeEncoding {
    SAGE_VOLUME_ENCODING_UINT8 = 0, /* Default; existing version-1 caches. */
    SAGE_VOLUME_ENCODING_FP16 = 1   /* Nonnegative IEEE binary16 in physical units. */
} SageVolumeEncoding;
typedef struct SageVolumeBuildDesc {
    uint32_t dimensions[3], frame_count, mip_levels;
    float frames_per_second, origin[3], voxel_size_m, density_max, temperature_max_k;
    void *context;
    SageResult (*read_frame)(void *, uint32_t frame, SageVolumeSample *voxels, size_t count);
    /* FP16 maxima must be <=65504; values saturate at maxima, round ties to even.
     */
    SageVolumeEncoding encoding;
} SageVolumeBuildDesc;
SageResult sage_volume_compile(const SageVolumeBuildDesc *, const SageAllocator *,
                               uint8_t **out_bytes, size_t *out_size);
#ifdef __cplusplus
}
#endif
#endif
