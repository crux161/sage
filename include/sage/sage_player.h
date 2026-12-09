/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE standalone player — the permissive, zero-editor runtime boot seam.
 *
 * Mounts a .sagepack through a caller-provided SageVfs, loads an entry
 * SAGEBIN1 scene into the ECS + physics world, launches startup user scripts,
 * and renders through the built-in software (Ink) renderer. Contains zero
 * editor code and zero proprietary SDK code; console partners link
 * libsage_player_main.a and supply their own SagePlatform / SageVfs.
 *
 * Pure C99 over the runtime core (relibc / KUMO safe). The desktop `sage_player`
 * CLI wraps this with an SDL or headless platform; a KUMO template supplies a
 * ROM/memory VFS and the KUMO Ink platform.
 */
#ifndef SAGE_PLAYER_H
#define SAGE_PLAYER_H

#include <stdint.h>

#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_PLAYER_DEFAULT_SCENE "scenes/entry"
#define SAGE_PLAYER_DEFAULT_SCRIPT_ENTRY "main"

typedef struct SagePlayerConfig {
    SageVfs* vfs;                 /* caller-owned VFS containing the pack */
    const char* pack_name;        /* pack file name within the VFS (required) */
    const char* scene_vpath;      /* NULL selects SAGE_PLAYER_DEFAULT_SCENE */
    const char* script_vpath;     /* optional startup script (NULL = none) */
    const char* script_entry_fn;  /* NULL selects "main" */
    int32_t width;                /* 0 selects 320 */
    int32_t height;               /* 0 selects 180 */
    uint32_t max_frames;          /* 0 = run until quit (interactive) */
    uint32_t* out_golden_crc32;   /* optional: CRC32 of last presented frame */
    uint32_t* out_entity_count;   /* optional: restored scene entity count */
} SagePlayerConfig;

/*
 * Boots and runs the player. CONSUMES `platform` (it is destroyed on return,
 * on success or failure, because the internal SageApp owns it). The caller
 * retains ownership of config->vfs. Returns SAGE_OK on a clean run. When
 * max_frames > 0 the loop stops after that many frames (golden-frame / bench
 * mode); otherwise it runs until the platform reports quit. out_golden_crc32
 * is filled only when the platform exposes a readable framebuffer (headless /
 * KUMO Ink).
 */
SageResult sage_player_run(SagePlatform* platform, const SagePlayerConfig* config);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PLAYER_H */
