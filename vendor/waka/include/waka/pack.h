/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WAKA_PACK_H
#define WAKA_PACK_H
#include "waka.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WAKA_PACK2_MAGIC "SAGEPAK2"
#define WAKA_PACK2_VERSION 2u
#define WAKA_PACK2_PAGE_ALIGN 4096u
#define WAKA_PACK2_TRAILER_MAGIC 0x32475254u /* "TRG2" */
#define WAKA_PACK2_FLAG_HAS_TRAILER (1u << 0)
#define WAKA_PACK2_ASSET_SCRIPT 15u

typedef struct WakaPackView {
    const unsigned char* base;
    size_t size;
    uint32_t entry_count;
    uint32_t chunk_count;
    uint32_t toc_offset;
    uint64_t trailer_offset;
    uint32_t trailer_bytes;
    uint32_t flags;
    uint64_t archive_id;
} WakaPackView;

typedef struct WakaPackEntryView {
    const char* virtual_path; /* NULL if trailer stripped */
    uint64_t path_hash;
    uint32_t asset_type;      /* 1:1 with SageAssetType (15 = SAGE_ASSET_SCRIPT) */
    uint64_t guid_lo;
    uint64_t guid_hi;
    const unsigned char* payload;
    size_t payload_size;
} WakaPackEntryView;

typedef struct WakaPackBuildItem {
    const char* virtual_path;
    uint32_t asset_type;
    uint64_t guid_lo;
    uint64_t guid_hi;
    const void* payload;
    size_t payload_size;
} WakaPackBuildItem;

/* Pure-C11 IEEE 802.3 CRC-32 (polynomial 0xEDB88320, matches sage_crc32). */
uint32_t waka_crc32(const void* data, size_t size);

/* Allocation-free SAGEPAK2 + TRG2 in-memory view (zero ambient filesystem access).
 * Returns 0 on success, nonzero on malformed or truncated archive. */
int waka_pack_view_open(const void* data, size_t size, WakaPackView* out_view);
uint32_t waka_pack_view_count(const WakaPackView* view);
int waka_pack_view_entry(const WakaPackView* view, uint32_t index, WakaPackEntryView* out_entry);
int waka_pack_view_find_path(const WakaPackView* view, const char* vpath, WakaPackEntryView* out_entry);
int waka_pack_view_find_guid(const WakaPackView* view, uint64_t guid_lo, uint64_t guid_hi, WakaPackEntryView* out_entry);

/* Deterministic SAGEPAK2 + TRG2 memory archive builder (allocated through WakaHostOps).
 * Input items may be supplied in any order; archive is canonically sorted by path_hash.
 * Free output via host->free(out_bytes, host->user). */
int waka_pack_build_memory(
    const WakaHostOps* host,
    const WakaPackBuildItem* items,
    size_t item_count,
    int write_trailer,
    unsigned char** out_bytes,
    size_t* out_size);

/* Load a SAGE_ASSET_SCRIPT (15) SAGEWAK1 entry directly from a mounted SAGEPAK2 view. */
int waka_vm_load_pack_script(
    WakaVm* vm,
    const char* module_name,
    const WakaPackView* pack,
    const char* script_vpath,
    const WakaContainerPolicy* policy,
    char* error,
    size_t error_size);

#ifdef __cplusplus
}
#endif
#endif
