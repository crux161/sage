/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_ASSETS_H
#define WAKA_ASSETS_H
#include "host.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WAKA_ASSETS_ABI_VERSION 1u

/* 1:1 numeric alignment with SAGE S2/S3 SageAssetType (sage_asset.h),
 * extending with WAKA_ASSET_SCRIPT = 15 (SAGE_ASSET_SCRIPT, W5.3 / Ω5). */
typedef enum WakaAssetType {
    WAKA_ASSET_BLOB = 0,
    WAKA_ASSET_SHADER = 1,
    WAKA_ASSET_TEXTURE = 2,
    WAKA_ASSET_MESH = 3,
    WAKA_ASSET_AUDIO = 4,
    WAKA_ASSET_SCENE = 5,
    WAKA_ASSET_SUBPACK = 6,
    WAKA_ASSET_AUDIO_BANK = 7,
    WAKA_ASSET_SCHEMA = 8,
    WAKA_ASSET_TEXSTORE = 9,
    WAKA_ASSET_COLLIDER = 10,
    WAKA_ASSET_MATERIAL = 11,
    WAKA_ASSET_IBL = 12,
    WAKA_ASSET_VOLUME = 13,
    WAKA_ASSET_PROBE = 14,
    WAKA_ASSET_SCRIPT = 15
} WakaAssetType;

typedef struct WakaAssetEntry {
    const char* virtual_path;      /* e.g. "sfx/door_creak.wav" or "meshes/gate" */
    WakaAssetType asset_type;      /* 1:1 with SageAssetType */
    uint64_t guid_lo;              /* Persistent 128-bit S3 asset GUID (lo) */
    uint64_t guid_hi;              /* Persistent 128-bit S3 asset GUID (hi) */
    const char* deprecated_alias;  /* Optional previous virtual path for moved/renamed asset (NULL if none) */
} WakaAssetEntry;

typedef struct WakaAssetsOutput {
    char* digest_waka;             /* Generated assets.digest.waka source */
    size_t digest_waka_size;
    char* index_json;              /* Deterministic JSON asset index (GUIDs, paths, aliases) */
    size_t index_json_size;
    char* diagnostics_json;        /* Structured JSON diagnostics (empty array on success) */
    size_t diagnostics_json_size;
    unsigned char digest_sha256[32];
} WakaAssetsOutput;

/* Host-only, deterministic assets.digest.waka generator (W5.1 / SEED §8.3).
 * Entries may be supplied in any order; output is sorted canonically and byte-identical.
 * Status: 0 success, 1 validation diagnostics (e.g. identifier collision), 2 invalid request, 3 internal error.
 * Release output buffers with waka_assets_output_free(). */
WAKA_API int waka_assets_generate_digest(
    const WakaAssetEntry* entries,
    size_t entry_count,
    WakaAssetsOutput* output,
    WakaDiagnostic* diagnostic);

WAKA_API void waka_assets_output_free(WakaAssetsOutput* output);

#ifdef __cplusplus
}
#endif
#endif
