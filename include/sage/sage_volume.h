/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_VOLUME_H
#define SAGE_VOLUME_H
#include "sage_asset.h"
#include "sage_platform.h"
#include "sage_field.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SAGE_VOLUME_ABI_VERSION 1u
#define SAGE_VOLUME_BRICK_EDGE 8u
/* Sources remain borrowed until close. Reads must fill exactly size bytes or
 * return an error. The interface supports ranged files and physical pack pages.
 * A player is single-thread owned; distinct players can share a thread-safe
 * source. */
typedef struct SageVolumeSource {
    void *context;
    uint64_t size;
    SageResult (*read)(void *context, uint64_t offset, void *dst, size_t size);
} SageVolumeSource;
/* SAGE_VOLUME_OPEN is the built-in SAGEVDB1 player (or auto-detect on open).
 * SAGE_VOLUME_VIBRANT is the Apache-2.0 Vibrant `.vbr` (VBR1) tier-3 cinematic
 * backend (M20.5), plugged in through SageVolumePlaybackOps. It took over the
 * earlier proprietary ZibraVDB slot, which is no longer planned. */
typedef enum SageVolumeBackend { SAGE_VOLUME_OPEN = 1, SAGE_VOLUME_VIBRANT = 2 } SageVolumeBackend;
/* Deprecated alias kept for source compatibility; same value as SAGE_VOLUME_VIBRANT. */
#define SAGE_VOLUME_ZIBRA SAGE_VOLUME_VIBRANT
typedef struct SageVolumeConfig {
    SageVolumeBackend backend;
    uint64_t memory_budget_bytes;
} SageVolumeConfig;
typedef struct SageVolumeSample {
    float density, temperature_k;
} SageVolumeSample;
typedef struct SageVolumeInfo {
    uint32_t dimensions[3], frame_count, mip_levels;
    float frames_per_second, origin[3], voxel_size_m;
    uint32_t frame_a, frame_b;
    float frame_blend;
    uint64_t allocated_bytes, source_bytes_read, frame_loads;
    int32_t ready;
} SageVolumeInfo;
typedef struct SageVolumePlayer SageVolumePlayer;
typedef struct SageVolumePlaybackOps {
    uint32_t abi_version, struct_size;
    SageVolumeBackend backend;
    void *(*open)(const SageVolumeConfig *, const SageVolumeSource *, const SageAllocator *);
    void (*close)(void *);
    /* Failed seeks must preserve the previously published frame pair. */
    SageResult (*seek)(void *, double seconds, int32_t loop);
    SageResult (*sample)(const void *, const float world_position[3], uint32_t mip,
                         SageVolumeSample *);
    void (*info)(const void *, SageVolumeInfo *);
    /* Optional async-safe split seek (appended in ABI v1; NULL for older plugins).
     * prepare loads/decode staging state on a worker thread without publishing;
     * commit publishes the prepared frame pair on the owning thread. When both are
     * present, sage_volume_seek_async/poll/wait support this backend. */
    SageResult (*prepare)(void *, double seconds, int32_t loop);
    SageResult (*commit)(void *);
} SageVolumePlaybackOps;
SageResult sage_volume_register_backend(const SageVolumePlaybackOps *ops);
int32_t sage_volume_backend_available(SageVolumeBackend backend);
/* Backend that actually opened a player (auto-detect resolves to OPEN or VIBRANT). */
SageVolumeBackend sage_volume_player_backend(const SageVolumePlayer *player);
SageVolumeConfig sage_volume_config_default(void);
SageVolumePlayer *sage_volume_open(const SageVolumeConfig *, const SageVolumeSource *,
                                   const SageAllocator *);
/* VFS and its file remain borrowed; the player owns a copy of path. Size=0
 * selects the rest of the file after offset. No complete-file reads. */
SageVolumePlayer *sage_volume_open_vfs(const SageVolumeConfig *, const SageVfs *, const char *path,
                                       uint64_t offset, uint64_t size, const SageAllocator *);
SageVolumePlayer *sage_volume_open_asset(const SageVolumeConfig *, const SageAssetManager *,
                                         const char *path, const SageAllocator *);
void sage_volume_close(SageVolumePlayer *);
/* Samples default to trilinear in space, linear in time. M30 settings in
 * sage_field.h opt the open backend into limited tricubic (2-cell sparse halo). Outside the domain is vacuum.
 * Clamp duration=(frames-1)/fps; loop period=frames/fps interpolates
 * last->first. Open reads metadata only. Seek reads at most two independently
 * compressed frames. All working storage is allocated at open, including
 * rollback slots. */
SageResult sage_volume_seek(SageVolumePlayer *, double seconds, int32_t loop);
/* Open backend asynchronous seek. The pool and source must outlive the request;
 * source reads occur on a worker and must support that thread. Sampling and info
 * keep exposing the prior frame pair until poll publishes a successful request.
 * Only one request may be outstanding; synchronous seeks then return BUSY.
 * Zero-worker pools decode inline but still publish only at poll. Close waits
 * for an outstanding request before releasing storage. Other plugin backends
 * return NOT_FOUND until they provide an equivalent safe prepare/commit path. */
SageResult sage_volume_seek_async(SageVolumePlayer *, double seconds, int32_t loop,
                                  SageJobPool *pool);
SageResult sage_volume_poll(SageVolumePlayer *);
/* Wait for and publish a pending seek. Intended for teardown/offline work. */
SageResult sage_volume_wait(SageVolumePlayer *);
SageResult sage_volume_sample(const SageVolumePlayer *, const float world_position[3], uint32_t mip,
                              SageVolumeSample *);
/* Copies the currently published frame pair into a dense grid at `mip`:
 * dimensions are ceil(volume dimensions / 2^mip), cells sampled at voxel
 * centres, x-fastest (x + nx*(y + ny*z)). Temporal blending matches
 * sage_volume_sample; cache holes read as zero. */
SageResult sage_volume_copy_dense(const SageVolumePlayer *, uint32_t mip, SageVolumeSample *out,
                                  size_t cell_count);
void sage_volume_info(const SageVolumePlayer *, SageVolumeInfo *);
#ifdef __cplusplus
}
#endif
#endif
