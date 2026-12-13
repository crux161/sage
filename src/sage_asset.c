/*
 * Pure C99 SAGE Asset Manager (M3 / M3.5):
 *   - SAGEPAK1 (v1 compat) & SAGEPAK2 (v2 hot hash-sorted TOC, 64 KiB chunks,
 *     LZ4 + Zstd + meshopt, virtual/physical page split, zero-copy nested
 *     sub-packs, hash-guarded patch overlays)
 *   - SAGETEX1 mip-tail + ASTC/BCn streaming texture views
 *   - SAGEAUD1 multi-stream seekable QOA audio banks
 *   - SAGEMSH2 multi-LOD meshoptimizer meshes
 *   - SAGEBIN1 self-describing IFF binary schemas
 *
 * Zero fopen / OS file I/O: all runtime reads go exclusively through SageVfs.
 */
#include "sage/sage_trace.h"
#include "sage/sage_asset.h"

#include <math.h>
#include <string.h>

#define XXH_INLINE_ALL
#include "xxhash.h"

#include "lz4.h"
#include "zstd.h"
#include "meshoptimizer.h"

#define QOA_NO_STDIO
#define QOA_IMPLEMENTATION
#include "qoa.h"

/* =========================================================================
 * Hashing, Checksums & Runtime Codecs
 * =========================================================================*/
const char* sage_asset_type_name(SageAssetType type) {
    switch (type) {
        case SAGE_ASSET_SHADER:     return "shader";
        case SAGE_ASSET_TEXTURE:    return "texture";
        case SAGE_ASSET_MESH:       return "mesh";
        case SAGE_ASSET_AUDIO:      return "audio";
        case SAGE_ASSET_SCENE:      return "scene";
        case SAGE_ASSET_SUBPACK:    return "subpack";
        case SAGE_ASSET_AUDIO_BANK: return "audio_bank";
        case SAGE_ASSET_SCHEMA:     return "schema";
        case SAGE_ASSET_TEXSTORE:   return "texstore";
        case SAGE_ASSET_COLLIDER:   return "collider";
        case SAGE_ASSET_MATERIAL:   return "material";
        case SAGE_ASSET_IBL:        return "ibl";
        case SAGE_ASSET_VOLUME:     return "volume";
        case SAGE_ASSET_PROBE:      return "probe";
        case SAGE_ASSET_SCRIPT:     return "script";
        default:                    return "blob";
    }
}

uint32_t sage_crc32(const void* data, size_t size) {
    const uint8_t* p = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    if (!p && size > 0u) return 0u;
    for (i = 0u; i < size; ++i) {
        int b;
        crc ^= (uint32_t)p[i];
        for (b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

uint64_t sage_fnv1a64(const char* str) {
    uint64_t h = 14695981039346656037ull;
    if (!str) return 0u;
    while (*str) {
        h ^= (uint64_t)(uint8_t)(*str++);
        h *= 1099511628211ull;
    }
    return h;
}

uint64_t sage_xxh64(const void* data, size_t size, uint64_t seed) {
    if (!data && size > 0u) return 0u;
    return (uint64_t)XXH64(data ? data : "", size, (XXH64_hash_t)seed);
}

uint64_t sage_xxh64_str(const char* str) {
    if (!str) return 0u;
    return sage_xxh64(str, strlen(str), 0u);
}

uint32_t sage_xxh32(const void* data, size_t size, uint32_t seed) {
    if (!data && size > 0u) return 0u;
    return (uint32_t)XXH32(data ? data : "", size, (XXH32_hash_t)seed);
}

size_t sage_lz4_compress_bound(size_t input_size) {
    if (input_size > (size_t)LZ4_MAX_INPUT_SIZE) return 0u;
    return (size_t)LZ4_compressBound((int)input_size);
}

size_t sage_lz4_compress(const void* src, size_t src_size, void* dst, size_t dst_cap) {
    int out;
    if (!src || !dst || src_size == 0u || src_size > (size_t)LZ4_MAX_INPUT_SIZE) return 0u;
    out = LZ4_compress_default((const char*)src, (char*)dst, (int)src_size, (int)dst_cap);
    return out > 0 ? (size_t)out : 0u;
}

size_t sage_lz4_decompress(const void* src, size_t src_size, void* dst, size_t expected_size) {
    int out;
    if (!src || !dst || src_size == 0u || expected_size == 0u) return 0u;
    out = LZ4_decompress_safe((const char*)src, (char*)dst, (int)src_size, (int)expected_size);
    return (out > 0 && (size_t)out == expected_size) ? expected_size : 0u;
}

size_t sage_zstd_decompress(const void* src, size_t src_size, void* dst, size_t expected_size) {
    size_t out;
    if (!src || !dst || src_size == 0u || expected_size == 0u) return 0u;
    out = ZSTD_decompress(dst, expected_size, src, src_size);
    if (ZSTD_isError(out) || out != expected_size) return 0u;
    return out;
}

/* =========================================================================
 * Asset Manager Internal Types
 * =========================================================================*/
#define SAGE_MAX_MOUNTED_PACKS 32u
#define SAGE_MAX_PENDING_ASYNC 64u

typedef struct MountedPack {
    const SageVfs* vfs;
    char pack_path[128];
    uint64_t slice_offset; /* Non-zero for zero-copy nested subpacks */
    uint64_t slice_size;   /* 0 means full file */
    int version;           /* 1 = SAGEPAK1, 2 = SAGEPAK2 */

    /* v1 state */
    SagePackHeader v1_header;
    SagePackTocEntry* v1_toc;
    uint32_t v1_entry_count;

    /* v2 state (single Hot TOC allocation) */
    SagePack2Header v2_header;
    uint8_t* v2_toc_buf;
    const uint64_t* v2_hashes;
    const SagePack2Entry* v2_entries;
    const SagePack2Chunk* v2_chunks;
} MountedPack;

typedef struct AssetSlot {
    int occupied;
    uint32_t gen;
    uint32_t refcount;
    uint32_t reload_gen;
    SageAssetState state;
    SageAssetType type;
    char path[SAGE_ASSET_PATH_CAPACITY];
    uint64_t path_hash_fnv;
    uint64_t path_hash_xxh;

    uint8_t* data;         /* Virtual / CPU payload (always resident while loaded) */
    size_t data_size;
    uint8_t* phys_data;    /* Physical / GPU bulk pages (evictable) */
    size_t phys_size;

    /* Cached decoded LOD0 for SAGEMSH2 so sage_asset_get_mesh returns borrowed views. */
    SageMeshVertex* mesh_lod0_verts;
    uint32_t* mesh_lod0_indices;
    uint32_t mesh_lod0_vcount;
    uint32_t mesh_lod0_icount;

    /* Cached decoded SAGEMTL1 descriptors so sage_asset_get_material returns borrowed views. */
    SageMaterialDesc* materials;
    uint32_t material_count;

    uint64_t content_hash; /* CRC32 for v1, XXH64 for v2 */
    int from_hot_vfs;
} AssetSlot;

typedef struct AsyncJob {
    int active;
    SageAssetManager* manager;
    SageAssetHandle handle;
    SageAssetType expected_type;
    SageAssetLoadCallback callback;
    void* user_data;
    SageResult result;
    uint8_t* loaded_virt;
    size_t loaded_virt_size;
    uint8_t* loaded_phys;
    size_t loaded_phys_size;
    SageAssetType loaded_type;
    uint64_t loaded_hash;
    int from_hot_vfs;
} AsyncJob;

struct SageAssetManager {
    SageAllocator allocator;
    SageTrace *trace;
    SageJobPool* job_pool;
    const SageVfs* hot_vfs;
    uint32_t texture_mip_bias;

    MountedPack packs[SAGE_MAX_MOUNTED_PACKS];
    uint32_t pack_count;

    AssetSlot* slots;
    uint32_t max_assets;

    AsyncJob async_jobs[SAGE_MAX_PENDING_ASYNC];

    /* S5 authoring hot-reload observer (fires when reload_gen increments). */
    SageAssetReloadFn reload_cb;
    void* reload_cb_user;
};

static uint64_t asset_make_handle(uint32_t idx, uint32_t gen) {
    return ((uint64_t)gen << 32) | (uint64_t)(idx + 1u);
}

static uint32_t asset_idx(SageAssetHandle h) {
    uint32_t raw = (uint32_t)(h & 0xFFFFFFFFu);
    return raw ? raw - 1u : UINT32_MAX;
}

static uint32_t asset_gen(SageAssetHandle h) { return (uint32_t)(h >> 32); }

static const char* normalize_asset_path(const char* path) {
    if (!path) return NULL;
    while (path[0] == '/' || (path[0] == '.' && path[1] == '/')) {
        path += (path[0] == '/') ? 1 : 2;
    }
    return path[0] ? path : NULL;
}

static AssetSlot* lookup_slot(const SageAssetManager* mgr, SageAssetHandle h) {
    uint32_t idx = asset_idx(h);
    if (!mgr || idx >= mgr->max_assets) return NULL;
    if (!mgr->slots[idx].occupied || mgr->slots[idx].gen != asset_gen(h)) return NULL;
    return &mgr->slots[idx];
}

static void free_slot_payloads(SageAssetManager* mgr, AssetSlot* s) {
    if (!s) return;
    sage_free(&mgr->allocator, s->data);
    sage_free(&mgr->allocator, s->phys_data);
    sage_free(&mgr->allocator, s->mesh_lod0_verts);
    sage_free(&mgr->allocator, s->mesh_lod0_indices);
    sage_free(&mgr->allocator, s->materials);
    s->data = NULL;
    s->data_size = 0u;
    s->phys_data = NULL;
    s->phys_size = 0u;
    s->mesh_lod0_verts = NULL;
    s->mesh_lod0_indices = NULL;
    s->mesh_lod0_vcount = 0u;
    s->mesh_lod0_icount = 0u;
    s->materials = NULL;
    s->material_count = 0u;
}

/* =========================================================================
 * Low-level VFS Reading & SAGEPAK1/2 Lookup
 * =========================================================================*/
static SageResult vfs_read_slice(const SageVfs* vfs,
                                 const char* path,
                                 uint64_t offset,
                                 void* dst,
                                 size_t size) {
    size_t got = 0u;
    SageResult res;
    if (!vfs || !path || (!dst && size > 0u)) return SAGE_ERR_ARGUMENT;
    if (size == 0u) return SAGE_OK;
    res = sage_vfs_read_range(vfs, path, (size_t)offset, dst, size, &got);
    if (res != SAGE_OK || got != size) return SAGE_ERR_NOT_FOUND;
    return SAGE_OK;
}

static int v2_bsearch_entry(const MountedPack* mp, uint64_t xxh) {
    uint32_t lo = 0u;
    uint32_t hi = mp->v2_header.entry_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint64_t h = mp->v2_hashes[mid];
        if (h == xxh) return (int)mid;
        if (h < xxh) lo = mid + 1u;
        else hi = mid;
    }
    return -1;
}

/* Reads and decompresses a contiguous range of SAGEPAK2 chunks into one buffer. */
static SageResult read_v2_chunk_range(SageAssetManager* mgr,
                                      const MountedPack* mp,
                                      uint32_t first_chunk,
                                      uint32_t chunk_count,
                                      size_t expected_total,
                                      uint8_t** out_buf,
                                      size_t* out_size) {
    uint8_t* dst = NULL;
    size_t cursor = 0u;
    uint32_t i;
    SageResult res = SAGE_OK;

    *out_buf = NULL;
    *out_size = 0u;
    if (expected_total == 0u || chunk_count == 0u) return SAGE_OK;
    if ((uint64_t)first_chunk + (uint64_t)chunk_count > (uint64_t)mp->v2_header.chunk_count) {
        return SAGE_ERR_ARGUMENT;
    }

    dst = (uint8_t*)sage_alloc(&mgr->allocator, expected_total);
    if (!dst) return SAGE_ERR_NOMEM;

    /* Fast path: coalesce contiguous multi-chunk reads into a single VFS I/O call. */
    uint8_t* span_buf = NULL;
    uint64_t span_start = 0u;
    size_t span_bytes = 0u;
    if (chunk_count > 1u) {
        const SagePack2Chunk* first = &mp->v2_chunks[first_chunk];
        uint64_t min_off = first->file_offset;
        uint64_t max_end = first->file_offset + (uint64_t)first->compressed_size;
        int monotonic = 1;
        for (i = 1u; i < chunk_count; ++i) {
            const SagePack2Chunk* ch = &mp->v2_chunks[first_chunk + i];
            uint64_t end = ch->file_offset + (uint64_t)ch->compressed_size;
            if (ch->file_offset < min_off || end < ch->file_offset) {
                monotonic = 0;
                break;
            }
            if (end > max_end) max_end = end;
        }
        if (monotonic && max_end > min_off &&
            (mp->slice_size == 0u || max_end <= mp->slice_size)) {
            uint64_t span64 = max_end - min_off;
            uint64_t cap64 = (uint64_t)expected_total + (uint64_t)chunk_count * 4096u + 4096u;
            if (span64 <= cap64) {
                span_buf = (uint8_t*)sage_alloc(&mgr->allocator, (size_t)span64);
                if (span_buf) {
                    size_t got = 0u;
                    if (sage_vfs_read_range(mp->vfs, mp->pack_path,
                                            (size_t)(mp->slice_offset + min_off),
                                            span_buf, (size_t)span64, &got) == SAGE_OK &&
                        got == (size_t)span64) {
                        span_start = min_off;
                        span_bytes = (size_t)span64;
                    } else {
                        sage_free(&mgr->allocator, span_buf);
                        span_buf = NULL;
                    }
                }
            }
        }
    }

    for (i = 0u; i < chunk_count; ++i) {
        const SagePack2Chunk* ch = &mp->v2_chunks[first_chunk + i];
        uint64_t abs_off = mp->slice_offset + ch->file_offset;
        size_t got = 0u;

        if (cursor + (size_t)ch->uncompressed_size > expected_total) {
            res = SAGE_ERR_ARGUMENT;
            break;
        }
        if (mp->slice_size > 0u &&
            ch->file_offset + (uint64_t)ch->compressed_size > mp->slice_size) {
            res = SAGE_ERR_ARGUMENT;
            break;
        }

        if (span_buf &&
            ch->file_offset >= span_start &&
            (ch->file_offset - span_start) + (uint64_t)ch->compressed_size <= (uint64_t)span_bytes) {
            const uint8_t* src = span_buf + (size_t)(ch->file_offset - span_start);
            if (ch->codec == SAGE_PACK_COMP_NONE) {
                if (ch->compressed_size != ch->uncompressed_size) {
                    res = SAGE_ERR_ARGUMENT;
                    break;
                }
                memcpy(dst + cursor, src, ch->uncompressed_size);
            } else {
                size_t dec = 0u;
                if (ch->codec == SAGE_PACK_COMP_LZ4) {
                    dec = sage_lz4_decompress(src, ch->compressed_size,
                                              dst + cursor, ch->uncompressed_size);
                } else if (ch->codec == SAGE_PACK_COMP_ZSTD) {
                    dec = sage_zstd_decompress(src, ch->compressed_size,
                                               dst + cursor, ch->uncompressed_size);
                }
                if (dec != ch->uncompressed_size) {
                    res = SAGE_ERR_ARGUMENT;
                    break;
                }
            }
        } else if (ch->codec == SAGE_PACK_COMP_NONE) {
            if (ch->compressed_size != ch->uncompressed_size) {
                res = SAGE_ERR_ARGUMENT;
                break;
            }
            res = sage_vfs_read_range(mp->vfs, mp->pack_path, (size_t)abs_off,
                                      dst + cursor, ch->uncompressed_size, &got);
            if (res != SAGE_OK || got != ch->uncompressed_size) {
                res = SAGE_ERR_NOT_FOUND;
                break;
            }
        } else {
            uint8_t* comp = (uint8_t*)sage_alloc(&mgr->allocator, ch->compressed_size);
            size_t dec = 0u;
            if (!comp) {
                res = SAGE_ERR_NOMEM;
                break;
            }
            res = sage_vfs_read_range(mp->vfs, mp->pack_path, (size_t)abs_off,
                                      comp, ch->compressed_size, &got);
            if (res == SAGE_OK && got == ch->compressed_size) {
                if (ch->codec == SAGE_PACK_COMP_LZ4) {
                    dec = sage_lz4_decompress(comp, ch->compressed_size,
                                              dst + cursor, ch->uncompressed_size);
                } else if (ch->codec == SAGE_PACK_COMP_ZSTD) {
                    dec = sage_zstd_decompress(comp, ch->compressed_size,
                                               dst + cursor, ch->uncompressed_size);
                } else {
                    dec = 0u;
                }
                if (dec != ch->uncompressed_size) res = SAGE_ERR_ARGUMENT;
            } else {
                res = SAGE_ERR_NOT_FOUND;
            }
            sage_free(&mgr->allocator, comp);
            if (res != SAGE_OK) break;
        }

        if (ch->xxh32 != 0u &&
            sage_xxh32(dst + cursor, ch->uncompressed_size, 0u) != ch->xxh32) {
            res = SAGE_ERR_ARGUMENT;
            break;
        }
        cursor += ch->uncompressed_size;
    }

    sage_free(&mgr->allocator, span_buf);

    if (res != SAGE_OK || cursor != expected_total) {
        sage_free(&mgr->allocator, dst);
        return (res != SAGE_OK) ? res : SAGE_ERR_ARGUMENT;
    }
    *out_buf = dst;
    *out_size = expected_total;
    return SAGE_OK;
}

static SageResult find_entry_in_packs(const SageAssetManager* mgr,
                                      const char* norm_path,
                                      uint64_t fnv_hash,
                                      uint64_t xxh_hash,
                                      const MountedPack** out_pack,
                                      int* out_index) {
    int p;
    for (p = (int)mgr->pack_count - 1; p >= 0; --p) {
        const MountedPack* mp = &mgr->packs[p];
        if (mp->version == 2) {
            int idx = v2_bsearch_entry(mp, xxh_hash);
            if (idx >= 0) {
                *out_pack = mp;
                *out_index = idx;
                return SAGE_OK;
            }
        } else {
            uint32_t i;
            for (i = 0u; i < mp->v1_entry_count; ++i) {
                if (mp->v1_toc[i].path_hash == fnv_hash &&
                    strcmp(mp->v1_toc[i].path, norm_path) == 0) {
                    *out_pack = mp;
                    *out_index = (int)i;
                    return SAGE_OK;
                }
            }
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_asset_volume_location(const SageAssetManager* mgr,const char* path,SageAssetVolumeLocation* out) {
    if(!mgr||!path||!out)return SAGE_ERR_ARGUMENT;
    const char* normalized=normalize_asset_path(path);
    if(!normalized||!normalized[0])return SAGE_ERR_ARGUMENT;
    const MountedPack* mp=NULL;int index=-1;
    SageResult r=find_entry_in_packs(mgr,normalized,sage_fnv1a64(normalized),sage_xxh64_str(normalized),&mp,&index);
    if(r!=SAGE_OK)return r;if(mp->version!=2)return SAGE_ERR_ARGUMENT;
    const SagePack2Entry* e=mp->v2_entries+index;
    if(e->asset_type!=SAGE_ASSET_VOLUME||e->phys_chunk_count!=1||e->first_phys_chunk>=mp->v2_header.chunk_count)return SAGE_ERR_ARGUMENT;
    const SagePack2Chunk* ch=mp->v2_chunks+e->first_phys_chunk;
    if(ch->codec!=SAGE_PACK_COMP_NONE||ch->compressed_size!=ch->uncompressed_size||ch->uncompressed_size!=e->phys_size||ch->file_offset>mp->v2_header.total_size||ch->compressed_size>mp->v2_header.total_size-ch->file_offset||mp->slice_offset>UINT64_MAX-ch->file_offset||(mp->slice_size&&(ch->file_offset>mp->slice_size||ch->compressed_size>mp->slice_size-ch->file_offset)))return SAGE_ERR_ARGUMENT;
    memset(out,0,sizeof(*out));out->vfs=mp->vfs;memcpy(out->path,mp->pack_path,sizeof(out->path));out->offset=mp->slice_offset+ch->file_offset;out->size=ch->uncompressed_size;return SAGE_OK;
}

static SageResult read_from_vfs_or_packs(SageAssetManager* mgr,
                                         const char* norm_path,
                                         SageAssetType expected_type,
                                         int load_physical,
                                         uint8_t** out_virt,
                                         size_t* out_virt_size,
                                         uint8_t** out_phys,
                                         size_t* out_phys_size,
                                         SageAssetType* out_type,
                                         uint64_t* out_hash,
                                         int* out_from_hot) {
    uint64_t fnv = sage_fnv1a64(norm_path);
    uint64_t xxh = sage_xxh64_str(norm_path);
    const MountedPack* mp = NULL;
    int entry_idx = -1;

    *out_virt = NULL;
    *out_virt_size = 0u;
    *out_phys = NULL;
    *out_phys_size = 0u;
    *out_from_hot = 0;

    /* 1. Dev-host hot-reload VFS takes precedence if present. */
    if (mgr->hot_vfs) {
        uint8_t* raw = NULL;
        size_t sz = 0u;
        if (sage_vfs_read_all(mgr->hot_vfs, norm_path, &mgr->allocator, &raw, &sz) == SAGE_OK) {
            *out_virt = raw;
            *out_virt_size = sz;
            *out_type = expected_type;
            *out_hash = sage_xxh64(raw, sz, 0u);
            *out_from_hot = 1;
            return SAGE_OK;
        }
    }

    /* 2. Search mounted packs newest-first (overlays override base packs). */
    if (find_entry_in_packs(mgr, norm_path, fnv, xxh, &mp, &entry_idx) != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    if (mp->version == 2) {
        const SagePack2Entry* e = &mp->v2_entries[entry_idx];
        SageResult res;
        uint8_t* vbuf = NULL;
        size_t vsz = 0u;
        uint8_t* pbuf = NULL;
        size_t psz = 0u;

        if (expected_type != SAGE_ASSET_BLOB &&
            (SageAssetType)e->asset_type != expected_type) {
            return SAGE_ERR_ARGUMENT;
        }

        res = read_v2_chunk_range(mgr, mp, e->first_virt_chunk, e->virt_chunk_count,
                                  (size_t)e->virt_size, &vbuf, &vsz);
        if (res != SAGE_OK) return res;

        if (load_physical && e->phys_size > 0u && e->phys_chunk_count > 0u) {
            res = read_v2_chunk_range(mgr, mp, e->first_phys_chunk, e->phys_chunk_count,
                                      (size_t)e->phys_size, &pbuf, &psz);
            if (res != SAGE_OK) {
                sage_free(&mgr->allocator, vbuf);
                return res;
            }
        }

        *out_virt = vbuf;
        *out_virt_size = vsz;
        *out_phys = pbuf;
        *out_phys_size = psz;
        *out_type = (SageAssetType)e->asset_type;
        *out_hash = e->content_xxh64;
        return SAGE_OK;
    }

    /* Legacy SAGEPAK1 path */
    {
        const SagePackTocEntry* e = &mp->v1_toc[entry_idx];
        uint8_t* raw_buf = NULL;
        uint8_t* out_buf = NULL;
        SageResult res;

        if (expected_type != SAGE_ASSET_BLOB &&
            (SageAssetType)e->asset_type != expected_type) {
            return SAGE_ERR_ARGUMENT;
        }

        if (e->uncompressed_size == 0u) {
            *out_type = (SageAssetType)e->asset_type;
            *out_hash = (uint64_t)e->crc32;
            return SAGE_OK;
        }

        raw_buf = (uint8_t*)sage_alloc(&mgr->allocator, (size_t)e->compressed_size);
        if (!raw_buf) return SAGE_ERR_NOMEM;

        res = vfs_read_slice(mp->vfs, mp->pack_path, mp->slice_offset + e->data_offset,
                             raw_buf, (size_t)e->compressed_size);
        if (res != SAGE_OK) {
            sage_free(&mgr->allocator, raw_buf);
            return res;
        }

        if (e->compression == SAGE_PACK_COMP_NONE) {
            if (e->compressed_size != e->uncompressed_size) {
                sage_free(&mgr->allocator, raw_buf);
                return SAGE_ERR_ARGUMENT;
            }
            out_buf = raw_buf;
        } else if (e->compression == SAGE_PACK_COMP_LZ4) {
            size_t dec;
            out_buf = (uint8_t*)sage_alloc(&mgr->allocator, (size_t)e->uncompressed_size);
            if (!out_buf) {
                sage_free(&mgr->allocator, raw_buf);
                return SAGE_ERR_NOMEM;
            }
            dec = sage_lz4_decompress(raw_buf, (size_t)e->compressed_size,
                                      out_buf, (size_t)e->uncompressed_size);
            sage_free(&mgr->allocator, raw_buf);
            if (dec != (size_t)e->uncompressed_size) {
                sage_free(&mgr->allocator, out_buf);
                return SAGE_ERR_ARGUMENT;
            }
        } else {
            sage_free(&mgr->allocator, raw_buf);
            return SAGE_ERR_ARGUMENT;
        }

        if (sage_crc32(out_buf, (size_t)e->uncompressed_size) != e->crc32) {
            sage_free(&mgr->allocator, out_buf);
            return SAGE_ERR_ARGUMENT;
        }

        *out_virt = out_buf;
        *out_virt_size = (size_t)e->uncompressed_size;
        *out_type = (SageAssetType)e->asset_type;
        *out_hash = (uint64_t)e->crc32;
        return SAGE_OK;
    }
}

/* =========================================================================
 * Manager Lifecycle & Mounting (v1, v2, Nested Sub-Packs, Guarded Patches)
 * =========================================================================*/
SageAssetManagerConfig sage_asset_manager_config_default(void) {
    SageAssetManagerConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_assets = 256u;
    return cfg;
}

SageAssetManager* sage_asset_manager_create(const SageAssetManagerConfig* config,
                                            const SageAllocator* allocator) {
    SageAssetManagerConfig cfg = config ? *config : sage_asset_manager_config_default();
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageAssetManager* mgr;
    if (cfg.max_assets == 0u) cfg.max_assets = 256u;

    mgr = (SageAssetManager*)sage_alloc(&alloc, sizeof(*mgr));
    if (!mgr) return NULL;
    memset(mgr, 0, sizeof(*mgr));
    mgr->allocator = alloc;
    mgr->job_pool = cfg.job_pool;
    mgr->max_assets = cfg.max_assets;
    mgr->texture_mip_bias = cfg.texture_mip_bias > 3u ? 3u : cfg.texture_mip_bias;

    mgr->slots = (AssetSlot*)sage_alloc(&alloc, (size_t)cfg.max_assets * sizeof(AssetSlot));
    if (!mgr->slots) {
        sage_free(&alloc, mgr);
        return NULL;
    }
    memset(mgr->slots, 0, (size_t)cfg.max_assets * sizeof(AssetSlot));
    return mgr;
}

void sage_asset_manager_destroy(SageAssetManager* mgr) {
    uint32_t i;
    SageAllocator alloc;
    if (!mgr) return;
    alloc = mgr->allocator;

    for (i = 0u; i < SAGE_MAX_PENDING_ASYNC; ++i) {
        if (mgr->async_jobs[i].active) {
            sage_free(&alloc, mgr->async_jobs[i].loaded_virt);
            sage_free(&alloc, mgr->async_jobs[i].loaded_phys);
        }
    }
    for (i = 0u; i < mgr->max_assets; ++i) {
        if (mgr->slots[i].occupied) free_slot_payloads(mgr, &mgr->slots[i]);
    }
    for (i = 0u; i < mgr->pack_count; ++i) {
        sage_free(&alloc, mgr->packs[i].v1_toc);
        sage_free(&alloc, mgr->packs[i].v2_toc_buf);
    }
    sage_free(&alloc, mgr->slots);
    sage_free(&alloc, mgr);
}

static SageResult mount_pack_internal(SageAssetManager* mgr,
                                      const SageVfs* vfs,
                                      const char* pack_path,
                                      uint64_t slice_offset,
                                      uint64_t slice_size,
                                      int verify_patch_guards) {
    char magic[8];
    SageResult res;
    MountedPack mp;
    size_t plen;

    if (!mgr || !vfs || !pack_path) return SAGE_ERR_ARGUMENT;
    if (mgr->pack_count >= SAGE_MAX_MOUNTED_PACKS) return SAGE_ERR_LIMIT;

    plen = strlen(pack_path);
    if (plen == 0u || plen >= sizeof(mp.pack_path)) return SAGE_ERR_ARGUMENT;

    res = vfs_read_slice(vfs, pack_path, slice_offset, magic, sizeof(magic));
    if (res != SAGE_OK) return res;

    memset(&mp, 0, sizeof(mp));
    mp.vfs = vfs;
    memcpy(mp.pack_path, pack_path, plen + 1u);
    mp.slice_offset = slice_offset;
    mp.slice_size = slice_size;

    if (memcmp(magic, SAGE_PACK2_MAGIC, 8u) == 0) {
        size_t expected_toc;
        uint32_t i;
        mp.version = 2;
        res = vfs_read_slice(vfs, pack_path, slice_offset, &mp.v2_header, sizeof(mp.v2_header));
        if (res != SAGE_OK) return res;
        if (mp.v2_header.version != SAGE_PACK2_VERSION ||
            mp.v2_header.toc_offset < sizeof(SagePack2Header)) {
            return SAGE_ERR_ARGUMENT;
        }
        expected_toc = (size_t)mp.v2_header.entry_count * (sizeof(uint64_t) + sizeof(SagePack2Entry)) +
                       (size_t)mp.v2_header.chunk_count * sizeof(SagePack2Chunk);
        if ((size_t)mp.v2_header.toc_bytes < expected_toc) return SAGE_ERR_ARGUMENT;

        if (mp.v2_header.toc_bytes > 0u) {
            mp.v2_toc_buf = (uint8_t*)sage_alloc(&mgr->allocator, mp.v2_header.toc_bytes);
            if (!mp.v2_toc_buf) return SAGE_ERR_NOMEM;
            res = vfs_read_slice(vfs, pack_path, slice_offset + mp.v2_header.toc_offset,
                                 mp.v2_toc_buf, mp.v2_header.toc_bytes);
            if (res != SAGE_OK) {
                sage_free(&mgr->allocator, mp.v2_toc_buf);
                return res;
            }
            mp.v2_hashes = (const uint64_t*)mp.v2_toc_buf;
            mp.v2_entries = (const SagePack2Entry*)(mp.v2_toc_buf +
                            (size_t)mp.v2_header.entry_count * sizeof(uint64_t));
            mp.v2_chunks = (const SagePack2Chunk*)((const uint8_t*)mp.v2_entries +
                           (size_t)mp.v2_header.entry_count * sizeof(SagePack2Entry));
        }

        /* Verify hash table is strictly sorted (required for O(log N) binary search). */
        for (i = 1u; i < mp.v2_header.entry_count; ++i) {
            if (mp.v2_hashes[i] <= mp.v2_hashes[i - 1u]) {
                sage_free(&mgr->allocator, mp.v2_toc_buf);
                return SAGE_ERR_ARGUMENT;
            }
        }

        /* Hash-guarded patch verification: fail closed if any base_xxh64 mismatches. */
        if (verify_patch_guards) {
            for (i = 0u; i < mp.v2_header.entry_count; ++i) {
                const SagePack2Entry* pe = &mp.v2_entries[i];
                if ((pe->flags & SAGE_PACK2_ENTRY_HAS_BASE_GUARD) || pe->base_xxh64 != 0u) {
                    int found_base = 0;
                    int p;
                    for (p = (int)mgr->pack_count - 1; p >= 0; --p) {
                        const MountedPack* bp = &mgr->packs[p];
                        if (bp->version == 2) {
                            int bidx = v2_bsearch_entry(bp, mp.v2_hashes[i]);
                            if (bidx >= 0) {
                                if (bp->v2_entries[bidx].content_xxh64 == pe->base_xxh64) {
                                    found_base = 1;
                                }
                                break;
                            }
                        }
                    }
                    if (!found_base) {
                        sage_free(&mgr->allocator, mp.v2_toc_buf);
                        return SAGE_ERR_ARGUMENT;
                    }
                }
            }
        }

        mgr->packs[mgr->pack_count++] = mp;
        return SAGE_OK;
    }

    if (memcmp(magic, SAGE_PACK_MAGIC, 8u) == 0) {
        size_t toc_bytes;
        if (verify_patch_guards) return SAGE_ERR_ARGUMENT;
        mp.version = 1;
        res = vfs_read_slice(vfs, pack_path, slice_offset, &mp.v1_header, sizeof(mp.v1_header));
        if (res != SAGE_OK) return res;
        if (mp.v1_header.version != SAGE_PACK_VERSION) return SAGE_ERR_ARGUMENT;
        mp.v1_entry_count = mp.v1_header.entry_count;
        toc_bytes = (size_t)mp.v1_entry_count * sizeof(SagePackTocEntry);
        if (toc_bytes > 0u) {
            mp.v1_toc = (SagePackTocEntry*)sage_alloc(&mgr->allocator, toc_bytes);
            if (!mp.v1_toc) return SAGE_ERR_NOMEM;
            res = vfs_read_slice(vfs, pack_path, slice_offset + mp.v1_header.toc_offset,
                                 mp.v1_toc, toc_bytes);
            if (res != SAGE_OK) {
                sage_free(&mgr->allocator, mp.v1_toc);
                return res;
            }
        }
        mgr->packs[mgr->pack_count++] = mp;
        return SAGE_OK;
    }

    return SAGE_ERR_ARGUMENT;
}

SageResult sage_asset_mount_pack(SageAssetManager* mgr,
                                 const SageVfs* vfs,
                                 const char* pack_path) {
    return mount_pack_internal(mgr, vfs, pack_path, 0u, 0u, 0);
}

SageResult sage_asset_mount_patch(SageAssetManager* mgr,
                                  const SageVfs* vfs,
                                  const char* patch_pack_path) {
    return mount_pack_internal(mgr, vfs, patch_pack_path, 0u, 0u, 1);
}

SageResult sage_asset_mount_subpack(SageAssetManager* mgr,
                                    const char* subpack_entry_path) {
    const char* norm = normalize_asset_path(subpack_entry_path);
    const MountedPack* mp = NULL;
    int idx = -1;
    const SagePack2Entry* e;
    const SagePack2Chunk* ch;

    if (!mgr || !norm) return SAGE_ERR_ARGUMENT;
    if (find_entry_in_packs(mgr, norm, sage_fnv1a64(norm), sage_xxh64_str(norm), &mp, &idx) != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }
    if (mp->version != 2) return SAGE_ERR_ARGUMENT;
    e = &mp->v2_entries[idx];
    if ((SageAssetType)e->asset_type != SAGE_ASSET_SUBPACK ||
        e->phys_chunk_count != 1u || e->phys_size < sizeof(SagePack2Header)) {
        return SAGE_ERR_ARGUMENT;
    }
    ch = &mp->v2_chunks[e->first_phys_chunk];
    if (ch->codec != SAGE_PACK_COMP_NONE) return SAGE_ERR_ARGUMENT;

    return mount_pack_internal(mgr, mp->vfs, mp->pack_path,
                               mp->slice_offset + ch->file_offset,
                               (uint64_t)ch->uncompressed_size, 0);
}

SageResult sage_asset_unmount_pack(SageAssetManager* mgr, const char* pack_path) {
    int p;
    if (!mgr || !pack_path || !pack_path[0]) return SAGE_ERR_ARGUMENT;
    for (p = (int)mgr->pack_count - 1; p >= 0; --p) {
        if (strcmp(mgr->packs[p].pack_path, pack_path) == 0) {
            MountedPack* mp = &mgr->packs[p];
            sage_free(&mgr->allocator, mp->v1_toc);
            sage_free(&mgr->allocator, mp->v2_toc_buf);
            if ((uint32_t)p + 1u < mgr->pack_count) {
                memmove(&mgr->packs[p], &mgr->packs[p + 1],
                        (size_t)(mgr->pack_count - (uint32_t)p - 1u) * sizeof(MountedPack));
            }
            mgr->pack_count--;
            memset(&mgr->packs[mgr->pack_count], 0, sizeof(MountedPack));
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_asset_unmount_subpack(SageAssetManager* mgr,
                                      const char* subpack_entry_path) {
    const char* norm;
    const MountedPack* mp = NULL;
    int idx = -1;
    const SagePack2Entry* e;
    const SagePack2Chunk* ch;
    uint64_t slice_offset, slice_size;
    int p;

    if (!mgr || !subpack_entry_path) return SAGE_ERR_ARGUMENT;
    norm = normalize_asset_path(subpack_entry_path);
    if (find_entry_in_packs(mgr, norm, sage_fnv1a64(norm), sage_xxh64_str(norm), &mp, &idx) != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }
    if (mp->version != 2) return SAGE_ERR_ARGUMENT;
    e = &mp->v2_entries[idx];
    if ((SageAssetType)e->asset_type != SAGE_ASSET_SUBPACK || e->phys_chunk_count != 1u) {
        return SAGE_ERR_ARGUMENT;
    }
    ch = &mp->v2_chunks[e->first_phys_chunk];
    slice_offset = mp->slice_offset + ch->file_offset;
    slice_size = (uint64_t)ch->uncompressed_size;

    for (p = (int)mgr->pack_count - 1; p >= 0; --p) {
        MountedPack* cand = &mgr->packs[p];
        if (cand->slice_offset == slice_offset && cand->slice_size == slice_size &&
            strcmp(cand->pack_path, mp->pack_path) == 0) {
            sage_free(&mgr->allocator, cand->v1_toc);
            sage_free(&mgr->allocator, cand->v2_toc_buf);
            if ((uint32_t)p + 1u < mgr->pack_count) {
                memmove(&mgr->packs[p], &mgr->packs[p + 1],
                        (size_t)(mgr->pack_count - (uint32_t)p - 1u) * sizeof(MountedPack));
            }
            mgr->pack_count--;
            memset(&mgr->packs[mgr->pack_count], 0, sizeof(MountedPack));
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

static void fill_entry_guid(const char* path, uint64_t path_hash,
                            uint64_t* out_lo, uint64_t* out_hi) {
    *out_lo = path_hash;
    if (path && path[0]) {
        *out_hi = sage_xxh64(path, strlen(path), 0x5A6E67756964ull);
    } else {
        *out_hi = sage_xxh64(&path_hash, sizeof(path_hash), 0x5A6E67756964ull);
    }
}

uint32_t sage_asset_pack_count(const SageAssetManager* mgr) {
    return mgr ? mgr->pack_count : 0u;
}

SageResult sage_asset_pack_info(const SageAssetManager* mgr,
                                uint32_t pack_index,
                                SageAssetPackInfo* out_info) {
    const MountedPack* mp;
    if (!mgr || !out_info || pack_index >= mgr->pack_count) return SAGE_ERR_ARGUMENT;
    mp = &mgr->packs[pack_index];
    memset(out_info, 0, sizeof(*out_info));
    memcpy(out_info->pack_path, mp->pack_path, sizeof(out_info->pack_path));
    out_info->version = (uint32_t)mp->version;
    out_info->is_subpack = (mp->slice_offset != 0u || mp->slice_size != 0u) ? 1 : 0;
    if (mp->version == 2) {
        out_info->entry_count = mp->v2_header.entry_count;
        out_info->chunk_count = mp->v2_header.chunk_count;
        out_info->flags = mp->v2_header.flags;
        out_info->archive_id = mp->v2_header.archive_id;
        out_info->total_size = mp->v2_header.total_size;
        out_info->has_trailer =
            ((mp->v2_header.flags & SAGE_PACK2_FLAG_HAS_TRAILER) && mp->v2_header.trailer_bytes > 0u) ? 1 : 0;
    } else {
        out_info->entry_count = mp->v1_entry_count;
    }
    return SAGE_OK;
}

static uint8_t* read_pack_v2_trailer(const SageAssetManager* mgr, const MountedPack* mp, size_t* out_sz) {
    uint8_t* buf;
    *out_sz = 0u;
    if (!mgr || !mp || mp->version != 2) return NULL;
    if (!(mp->v2_header.flags & SAGE_PACK2_FLAG_HAS_TRAILER) || mp->v2_header.trailer_bytes == 0u) {
        return NULL;
    }
    buf = (uint8_t*)sage_alloc(&mgr->allocator, mp->v2_header.trailer_bytes);
    if (!buf) return NULL;
    if (vfs_read_slice(mp->vfs, mp->pack_path,
                       mp->slice_offset + mp->v2_header.trailer_offset,
                       buf, mp->v2_header.trailer_bytes) != SAGE_OK) {
        sage_free(&mgr->allocator, buf);
        return NULL;
    }
    *out_sz = (size_t)mp->v2_header.trailer_bytes;
    return buf;
}

/* S3 cold trailer v2 magic ("TRG2"). Legacy trailers start with str_offs[0],
 * which is always 0, so the layouts are unambiguous. */
#define SAGE_PACK2_TRAILER_MAGIC 0x32475254u

static int trailer_is_v2(const uint8_t* trailer, size_t trailer_sz) {
    uint32_t magic = 0u;
    if (!trailer || trailer_sz < 8u) return 0;
    memcpy(&magic, trailer, sizeof(magic));
    return magic == SAGE_PACK2_TRAILER_MAGIC;
}

static void trailer_layout(const uint8_t* trailer,
                           size_t trailer_sz,
                           uint32_t entry_count,
                           size_t* out_offs_base,
                           size_t* out_pool_base,
                           size_t* out_pool_sz) {
    if (trailer_is_v2(trailer, trailer_sz)) {
        size_t guid_off_base = 8u + (size_t)entry_count * sizeof(uint32_t);
        uint32_t guid_off = 0u;
        *out_offs_base = 8u;
        *out_pool_base = guid_off_base + sizeof(uint32_t);
        *out_pool_sz = 0u;
        if (trailer_sz >= guid_off_base + sizeof(uint32_t)) {
            memcpy(&guid_off, trailer + guid_off_base, sizeof(guid_off));
            if ((size_t)guid_off >= *out_pool_base && (size_t)guid_off <= trailer_sz)
                *out_pool_sz = (size_t)guid_off - *out_pool_base;
        }
    } else {
        *out_offs_base = 0u;
        *out_pool_base = (size_t)entry_count * sizeof(uint32_t);
        *out_pool_sz = trailer_sz > *out_pool_base ? trailer_sz - *out_pool_base : 0u;
    }
}

static void extract_v2_trailer_path(const uint8_t* trailer,
                                    size_t trailer_sz,
                                    uint32_t entry_count,
                                    uint32_t entry_idx,
                                    char out_path[SAGE_ASSET_PATH_CAPACITY]) {
    size_t offs_base = 0u, pool_base = 0u, pool_sz = 0u;
    uint32_t rel_off = 0u;
    const char* pool;
    size_t len = 0u;

    out_path[0] = '\0';
    if (!trailer || entry_idx >= entry_count) return;
    trailer_layout(trailer, trailer_sz, entry_count, &offs_base, &pool_base, &pool_sz);
    if (trailer_sz < offs_base + (size_t)entry_count * sizeof(uint32_t)) return;
    memcpy(&rel_off, trailer + offs_base + (size_t)entry_idx * sizeof(uint32_t),
           sizeof(uint32_t));
    pool = (const char*)(trailer + pool_base);
    if ((size_t)rel_off >= pool_sz) return;
    while ((size_t)rel_off + len < pool_sz &&
           len + 1u < SAGE_ASSET_PATH_CAPACITY &&
           pool[rel_off + len] != '\0') {
        out_path[len] = pool[rel_off + len];
        len++;
    }
    out_path[len] = '\0';
}

/* Returns 1 when the trailer carries a stored persistent GUID for the entry. */
static int extract_v2_trailer_guid(const uint8_t* trailer,
                                   size_t trailer_sz,
                                   uint32_t entry_count,
                                   uint32_t entry_idx,
                                   uint64_t* out_lo,
                                   uint64_t* out_hi) {
    size_t guid_off_base = 8u + (size_t)entry_count * sizeof(uint32_t);
    uint32_t guid_off = 0u;

    if (!trailer_is_v2(trailer, trailer_sz) || entry_idx >= entry_count) return 0;
    if (trailer_sz < guid_off_base + sizeof(uint32_t)) return 0;
    memcpy(&guid_off, trailer + guid_off_base, sizeof(guid_off));
    if ((size_t)guid_off + (size_t)entry_count * 16u > trailer_sz) return 0;
    memcpy(out_lo, trailer + (size_t)guid_off + (size_t)entry_idx * 16u, sizeof(uint64_t));
    memcpy(out_hi, trailer + (size_t)guid_off + (size_t)entry_idx * 16u + 8u, sizeof(uint64_t));
    return 1;
}

uint32_t sage_asset_enumerate_entries(const SageAssetManager* mgr,
                                      uint32_t pack_index,
                                      SageAssetEnumCallback callback,
                                      void* user_data) {
    uint32_t p_start, p_end, p;
    uint32_t count = 0u;
    int stopped = 0;

    if (!mgr) return 0u;
    if (pack_index == UINT32_MAX) {
        p_start = 0u;
        p_end = mgr->pack_count;
    } else if (pack_index < mgr->pack_count) {
        p_start = pack_index;
        p_end = pack_index + 1u;
    } else {
        return 0u;
    }

    for (p = p_start; p < p_end && !stopped; ++p) {
        const MountedPack* mp = &mgr->packs[p];
        if (mp->version == 2) {
            size_t trailer_sz = 0u;
            uint8_t* trailer = read_pack_v2_trailer(mgr, mp, &trailer_sz);
            uint32_t i;
            for (i = 0u; i < mp->v2_header.entry_count; ++i) {
                const SagePack2Entry* e = &mp->v2_entries[i];
                SageAssetPackEntryInfo info;
                memset(&info, 0, sizeof(info));
                extract_v2_trailer_path(trailer, trailer_sz, mp->v2_header.entry_count, i, info.path);
                info.path_hash = mp->v2_hashes[i];
                info.content_xxh64 = e->content_xxh64;
                if (!extract_v2_trailer_guid(trailer, trailer_sz, mp->v2_header.entry_count, i,
                                             &info.asset_guid_lo, &info.asset_guid_hi))
                    fill_entry_guid(info.path, info.path_hash, &info.asset_guid_lo, &info.asset_guid_hi);
                info.asset_type = (SageAssetType)e->asset_type;
                info.flags = e->flags;
                info.virt_size = e->virt_size;
                info.phys_size = e->phys_size;
                info.pack_index = p;
                count++;
                if (callback && callback(&info, user_data) != 0) {
                    stopped = 1;
                    break;
                }
            }
            sage_free(&mgr->allocator, trailer);
        } else {
            uint32_t i;
            for (i = 0u; i < mp->v1_entry_count; ++i) {
                const SagePackTocEntry* e = &mp->v1_toc[i];
                SageAssetPackEntryInfo info;
                memset(&info, 0, sizeof(info));
                memcpy(info.path, e->path, sizeof(info.path) < sizeof(e->path) ? sizeof(info.path) : sizeof(e->path));
                info.path[SAGE_ASSET_PATH_CAPACITY - 1u] = '\0';
                info.path_hash = e->path_hash;
                info.content_xxh64 = (uint64_t)e->crc32;
                fill_entry_guid(info.path, info.path_hash, &info.asset_guid_lo, &info.asset_guid_hi);
                info.asset_type = (SageAssetType)e->asset_type;
                info.virt_size = e->uncompressed_size;
                info.pack_index = p;
                count++;
                if (callback && callback(&info, user_data) != 0) {
                    stopped = 1;
                    break;
                }
            }
        }
    }
    return count;
}

SageResult sage_asset_entry_info(const SageAssetManager* mgr,
                                 const char* path,
                                 SageAssetPackEntryInfo* out_info) {
    const char* norm = normalize_asset_path(path);
    const MountedPack* mp = NULL;
    int idx = -1;
    uint32_t p_idx = 0u;
    uint32_t p;

    if (!mgr || !norm || !out_info) return SAGE_ERR_ARGUMENT;
    if (find_entry_in_packs(mgr, norm, sage_fnv1a64(norm), sage_xxh64_str(norm), &mp, &idx) != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }
    for (p = 0u; p < mgr->pack_count; ++p) {
        if (&mgr->packs[p] == mp) { p_idx = p; break; }
    }
    memset(out_info, 0, sizeof(*out_info));
    {
        size_t nlen = strlen(norm);
        if (nlen >= sizeof(out_info->path)) nlen = sizeof(out_info->path) - 1u;
        memcpy(out_info->path, norm, nlen);
        out_info->path[nlen] = '\0';
    }
    out_info->pack_index = p_idx;
    if (mp->version == 2) {
        const SagePack2Entry* e = &mp->v2_entries[idx];
        size_t trailer_sz = 0u;
        uint8_t* trailer = read_pack_v2_trailer(mgr, mp, &trailer_sz);
        out_info->path_hash = mp->v2_hashes[idx];
        out_info->content_xxh64 = e->content_xxh64;
        if (!extract_v2_trailer_guid(trailer, trailer_sz, mp->v2_header.entry_count,
                                     (uint32_t)idx,
                                     &out_info->asset_guid_lo, &out_info->asset_guid_hi))
            fill_entry_guid(out_info->path, out_info->path_hash,
                            &out_info->asset_guid_lo, &out_info->asset_guid_hi);
        sage_free(&mgr->allocator, trailer);
        out_info->asset_type = (SageAssetType)e->asset_type;
        out_info->flags = e->flags;
        out_info->virt_size = e->virt_size;
        out_info->phys_size = e->phys_size;
    } else {
        const SagePackTocEntry* e = &mp->v1_toc[idx];
        out_info->path_hash = e->path_hash;
        out_info->content_xxh64 = (uint64_t)e->crc32;
        fill_entry_guid(out_info->path, out_info->path_hash,
                        &out_info->asset_guid_lo, &out_info->asset_guid_hi);
        out_info->asset_type = (SageAssetType)e->asset_type;
        out_info->virt_size = e->uncompressed_size;
    }
    return SAGE_OK;
}

SageResult sage_asset_find_path_by_guid(const SageAssetManager* mgr,
                                        SageGuid guid,
                                        char out_path[SAGE_ASSET_PATH_CAPACITY]) {
    uint32_t p;

    if (!mgr || !out_path || sage_guid_is_null(guid)) return SAGE_ERR_ARGUMENT;
    out_path[0] = '\0';
    for (p = 0u; p < mgr->pack_count; ++p) {
        const MountedPack* mp = &mgr->packs[p];
        uint32_t i;
        if (mp->version == 2) {
            size_t trailer_sz = 0u;
            uint8_t* trailer = read_pack_v2_trailer(mgr, mp, &trailer_sz);
            for (i = 0u; i < mp->v2_header.entry_count; ++i) {
                uint64_t lo = 0u, hi = 0u;
                if (!extract_v2_trailer_guid(trailer, trailer_sz, mp->v2_header.entry_count,
                                             i, &lo, &hi)) {
                    char path[SAGE_ASSET_PATH_CAPACITY];
                    extract_v2_trailer_path(trailer, trailer_sz, mp->v2_header.entry_count,
                                            i, path);
                    fill_entry_guid(path, mp->v2_hashes[i], &lo, &hi);
                }
                if (lo == guid.lo && hi == guid.hi) {
                    extract_v2_trailer_path(trailer, trailer_sz, mp->v2_header.entry_count,
                                            i, out_path);
                    sage_free(&mgr->allocator, trailer);
                    return out_path[0] ? SAGE_OK : SAGE_ERR_NOT_FOUND;
                }
            }
            sage_free(&mgr->allocator, trailer);
        } else {
            for (i = 0u; i < mp->v1_entry_count; ++i) {
                const SagePackTocEntry* e = &mp->v1_toc[i];
                uint64_t lo = 0u, hi = 0u;
                fill_entry_guid(e->path, e->path_hash, &lo, &hi);
                if (lo == guid.lo && hi == guid.hi) {
                    size_t nlen = strlen(e->path);
                    if (nlen >= SAGE_ASSET_PATH_CAPACITY)
                        nlen = SAGE_ASSET_PATH_CAPACITY - 1u;
                    memcpy(out_path, e->path, nlen);
                    out_path[nlen] = '\0';
                    return SAGE_OK;
                }
            }
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

void sage_asset_set_texture_mip_bias(SageAssetManager* mgr, uint32_t mip_bias) {
    if (!mgr) return;
    mgr->texture_mip_bias = mip_bias > 3u ? 3u : mip_bias;
}

uint32_t sage_asset_get_texture_mip_bias(const SageAssetManager* mgr) {
    return mgr ? mgr->texture_mip_bias : 0u;
}

void sage_asset_set_hot_reload_vfs(SageAssetManager* mgr, const SageVfs* hot_vfs) {
    if (mgr) mgr->hot_vfs = hot_vfs;
}

void sage_asset_set_reload_callback(SageAssetManager* mgr,
                                    SageAssetReloadFn fn,
                                    void* user_data) {
    if (!mgr) return;
    mgr->reload_cb = fn;
    mgr->reload_cb_user = user_data;
}

uint32_t sage_asset_check_hot_reload(SageAssetManager* mgr) {
    uint32_t reloaded = 0u;
    uint32_t i;
    if (!mgr || !mgr->hot_vfs) return 0u;

    for (i = 0u; i < mgr->max_assets; ++i) {
        AssetSlot* s = &mgr->slots[i];
        uint8_t* raw = NULL;
        size_t sz = 0u;
        uint64_t h;
        if (!s->occupied || s->state != SAGE_ASSET_STATE_READY) continue;
        if (sage_vfs_read_all(mgr->hot_vfs, s->path, &mgr->allocator, &raw, &sz) != SAGE_OK) {
            continue;
        }
        h = sage_xxh64(raw, sz, 0u);
        if (!s->from_hot_vfs || h != s->content_hash || sz != s->data_size) {
            free_slot_payloads(mgr, s);
            s->data = raw;
            s->data_size = sz;
            s->content_hash = h;
            s->from_hot_vfs = 1;
            s->reload_gen++;
            reloaded++;
            if (mgr->reload_cb)
                mgr->reload_cb(mgr, asset_make_handle(i, s->gen), s->type, mgr->reload_cb_user);
        } else {
            sage_free(&mgr->allocator, raw);
        }
    }
    return reloaded;
}

SageResult sage_asset_reload(SageAssetManager* mgr, SageAssetHandle handle) {
    AssetSlot* s = lookup_slot(mgr, handle);
    uint8_t* vbuf = NULL;
    size_t vsz = 0u;
    uint8_t* pbuf = NULL;
    size_t psz = 0u;
    SageAssetType atype = SAGE_ASSET_BLOB;
    uint64_t chash = 0u;
    int from_hot = 0;
    SageResult res;

    if (!s) return SAGE_ERR_INVALID_ENTITY;
    res = read_from_vfs_or_packs(mgr, s->path, s->type, 1,
                                 &vbuf, &vsz, &pbuf, &psz,
                                 &atype, &chash, &from_hot);
    if (res != SAGE_OK) return res;

    free_slot_payloads(mgr, s);
    s->data = vbuf;
    s->data_size = vsz;
    s->phys_data = pbuf;
    s->phys_size = psz;
    s->type = atype;
    s->content_hash = chash;
    s->from_hot_vfs = from_hot;
    s->state = SAGE_ASSET_STATE_READY;
    s->reload_gen++;
    if (mgr->reload_cb)
        mgr->reload_cb(mgr, handle, s->type, mgr->reload_cb_user);
    return SAGE_OK;
}

/* =========================================================================
 * Synchronous & Asynchronous Asset Loading + Physical Residency Control
 * =========================================================================*/
static SageResult alloc_or_find_slot(SageAssetManager* mgr,
                                     const char* norm_path,
                                     SageAssetType expected_type,
                                     uint32_t* out_idx,
                                     int* out_existing) {
    uint64_t xxh = sage_xxh64_str(norm_path);
    uint32_t free_idx = UINT32_MAX;
    uint32_t i;
    size_t plen = strlen(norm_path);
    if (plen >= SAGE_ASSET_PATH_CAPACITY) return SAGE_ERR_ARGUMENT;

    for (i = 0u; i < mgr->max_assets; ++i) {
        AssetSlot* s = &mgr->slots[i];
        if (s->occupied) {
            if (s->path_hash_xxh == xxh && strcmp(s->path, norm_path) == 0) {
                if (expected_type != SAGE_ASSET_BLOB && s->type != expected_type) {
                    return SAGE_ERR_ARGUMENT;
                }
                s->refcount++;
                *out_idx = i;
                *out_existing = 1;
                return SAGE_OK;
            }
        } else if (free_idx == UINT32_MAX) {
            free_idx = i;
        }
    }

    if (free_idx == UINT32_MAX) return SAGE_ERR_LIMIT;
    {
        AssetSlot* s = &mgr->slots[free_idx];
        uint32_t next_gen = s->gen + 1u;
        if (next_gen == 0u) next_gen = 1u;
        memset(s, 0, sizeof(*s));
        s->occupied = 1;
        s->gen = next_gen;
        s->refcount = 1u;
        s->state = SAGE_ASSET_STATE_LOADING;
        s->type = expected_type;
        memcpy(s->path, norm_path, plen + 1u);
        s->path_hash_fnv = sage_fnv1a64(norm_path);
        s->path_hash_xxh = xxh;
        *out_idx = free_idx;
        *out_existing = 0;
        return SAGE_OK;
    }
}

static SageResult asset_load_impl(SageAssetManager* mgr,
                           const char* path,
                           SageAssetType expected_type,
                           SageAssetHandle* out_handle) {
    const char* norm = normalize_asset_path(path);
    uint32_t idx = 0u;
    int existing = 0;
    SageResult res;
    AssetSlot* s;

    if (!mgr || !norm || !out_handle) return SAGE_ERR_ARGUMENT;
    *out_handle = SAGE_ASSET_INVALID_HANDLE;

    res = alloc_or_find_slot(mgr, norm, expected_type, &idx, &existing);
    if (res != SAGE_OK) return res;
    s = &mgr->slots[idx];

    if (existing) {
        *out_handle = asset_make_handle(idx, s->gen);
        return (s->state == SAGE_ASSET_STATE_FAILED) ? SAGE_ERR_NOT_FOUND : SAGE_OK;
    }

    res = read_from_vfs_or_packs(mgr, norm, expected_type, 1,
                                 &s->data, &s->data_size,
                                 &s->phys_data, &s->phys_size,
                                 &s->type, &s->content_hash, &s->from_hot_vfs);
    if (res != SAGE_OK) {
        s->occupied = 0;
        s->state = SAGE_ASSET_STATE_INVALID;
        return res;
    }

    s->state = SAGE_ASSET_STATE_READY;
    *out_handle = asset_make_handle(idx, s->gen);
    return SAGE_OK;
}

SageResult sage_asset_load(SageAssetManager *mgr,const char *path,SageAssetType expected,SageAssetHandle *out) {
    SageTraceScope scope=sage_trace_begin(mgr?mgr->trace:NULL,SAGE_TRACE_ASSET,path?path:"asset.invalid",0);
    SageResult result=asset_load_impl(mgr,path,expected,out);
    (void)sage_trace_end(&scope,result); return result;
}

static void async_load_worker_range(uint32_t begin_index,
                                    uint32_t end_index,
                                    uint32_t thread_index,
                                    void* user_data) {
    SageAssetManager* mgr = (SageAssetManager*)user_data;
    uint32_t j;
    (void)thread_index;
    if (!mgr) return;
    for (j = begin_index; j < end_index; ++j) {
        AsyncJob* job = &mgr->async_jobs[j];
        AssetSlot* s;
        if (!job->active || job->result != SAGE_ERR_BUSY) continue;
        s = lookup_slot(mgr, job->handle);
        if (!s) {
            job->result = SAGE_ERR_INVALID_ENTITY;
            continue;
        }
        SageTraceScope scope=sage_trace_begin(mgr->trace,SAGE_TRACE_ASSET,s->path,0);
        job->result = read_from_vfs_or_packs(mgr, s->path, job->expected_type, 1,
                                             &job->loaded_virt, &job->loaded_virt_size,
                                             &job->loaded_phys, &job->loaded_phys_size,
                                             &job->loaded_type, &job->loaded_hash,
                                             &job->from_hot_vfs);
        (void)sage_trace_end(&scope,job->result);
    }
}

SageResult sage_asset_load_async(SageAssetManager* mgr,
                                 const char* path,
                                 SageAssetType expected_type,
                                 SageAssetLoadCallback callback,
                                 void* user_data,
                                 SageAssetHandle* out_handle) {
    const char* norm = normalize_asset_path(path);
    uint32_t idx = 0u;
    int existing = 0;
    uint32_t j;
    SageResult res;
    AssetSlot* s;

    if (!mgr || !norm || !out_handle) return SAGE_ERR_ARGUMENT;
    *out_handle = SAGE_ASSET_INVALID_HANDLE;

    res = alloc_or_find_slot(mgr, norm, expected_type, &idx, &existing);
    if (res != SAGE_OK) return res;
    s = &mgr->slots[idx];
    *out_handle = asset_make_handle(idx, s->gen);

    if (existing) {
        if (callback && s->state != SAGE_ASSET_STATE_LOADING) {
            callback(mgr, *out_handle,
                     s->state == SAGE_ASSET_STATE_READY ? SAGE_OK : SAGE_ERR_NOT_FOUND,
                     user_data);
        }
        return SAGE_OK;
    }

    for (j = 0u; j < SAGE_MAX_PENDING_ASYNC; ++j) {
        if (!mgr->async_jobs[j].active) {
            AsyncJob* job = &mgr->async_jobs[j];
            memset(job, 0, sizeof(*job));
            job->active = 1;
            job->manager = mgr;
            job->handle = *out_handle;
            job->expected_type = expected_type;
            job->callback = callback;
            job->user_data = user_data;
            job->result = SAGE_ERR_BUSY;
            return SAGE_OK;
        }
    }

    s->occupied = 0;
    s->state = SAGE_ASSET_STATE_INVALID;
    *out_handle = SAGE_ASSET_INVALID_HANDLE;
    return SAGE_ERR_LIMIT;
}

uint32_t sage_asset_poll_async(SageAssetManager* mgr) {
    uint32_t completed = 0u;
    uint32_t j;
    if (!mgr) return 0u;
    if (mgr->job_pool) {
        sage_jobs_parallel_for(mgr->job_pool, SAGE_MAX_PENDING_ASYNC, 1u,
                               async_load_worker_range, mgr);
    } else {
        async_load_worker_range(0u, SAGE_MAX_PENDING_ASYNC, 0u, mgr);
    }
    for (j = 0u; j < SAGE_MAX_PENDING_ASYNC; ++j) {
        AsyncJob* job = &mgr->async_jobs[j];
        AssetSlot* s;
        if (!job->active || job->result == SAGE_ERR_BUSY) continue;
        s = lookup_slot(mgr, job->handle);
        if (s) {
            if (job->result == SAGE_OK) {
                free_slot_payloads(mgr, s);
                s->data = job->loaded_virt;
                s->data_size = job->loaded_virt_size;
                s->phys_data = job->loaded_phys;
                s->phys_size = job->loaded_phys_size;
                s->type = job->loaded_type;
                s->content_hash = job->loaded_hash;
                s->from_hot_vfs = job->from_hot_vfs;
                s->state = SAGE_ASSET_STATE_READY;
                job->loaded_virt = NULL;
                job->loaded_phys = NULL;
            } else {
                s->state = SAGE_ASSET_STATE_FAILED;
            }
        }
        sage_free(&mgr->allocator, job->loaded_virt);
        sage_free(&mgr->allocator, job->loaded_phys);
        job->active = 0;
        completed++;
        if (job->callback) {
            job->callback(mgr, job->handle, job->result, job->user_data);
        }
    }
    return completed;
}

SageResult sage_asset_evict_physical(SageAssetManager* mgr, SageAssetHandle handle) {
    AssetSlot* s = lookup_slot(mgr, handle);
    if (!s || s->state != SAGE_ASSET_STATE_READY) return SAGE_ERR_INVALID_ENTITY;
    sage_free(&mgr->allocator, s->phys_data);
    sage_free(&mgr->allocator, s->mesh_lod0_verts);
    sage_free(&mgr->allocator, s->mesh_lod0_indices);
    s->phys_data = NULL;
    s->phys_size = 0u;
    s->mesh_lod0_verts = NULL;
    s->mesh_lod0_indices = NULL;
    s->mesh_lod0_vcount = 0u;
    s->mesh_lod0_icount = 0u;
    return SAGE_OK;
}

SageResult sage_asset_ensure_physical(SageAssetManager* mgr, SageAssetHandle handle) {
    AssetSlot* s = lookup_slot(mgr, handle);
    const MountedPack* mp = NULL;
    int idx = -1;
    const SagePack2Entry* e;
    if (!s || s->state != SAGE_ASSET_STATE_READY) return SAGE_ERR_INVALID_ENTITY;
    if (s->phys_data && s->phys_size > 0u) return SAGE_OK;
    if (find_entry_in_packs(mgr, s->path, s->path_hash_fnv, s->path_hash_xxh, &mp, &idx) != SAGE_OK) {
        return SAGE_OK;
    }
    if (mp->version != 2) return SAGE_OK;
    e = &mp->v2_entries[idx];
    if (e->phys_size == 0u || e->phys_chunk_count == 0u) return SAGE_OK;
    return read_v2_chunk_range(mgr, mp, e->first_phys_chunk, e->phys_chunk_count,
                               (size_t)e->phys_size, &s->phys_data, &s->phys_size);
}

size_t sage_asset_physical_bytes_resident(const SageAssetManager* mgr) {
    size_t total = 0u;
    uint32_t i;
    if (!mgr) return 0u;
    for (i = 0u; i < mgr->max_assets; ++i) {
        if (mgr->slots[i].occupied && mgr->slots[i].phys_data) {
            total += mgr->slots[i].phys_size;
        }
    }
    return total;
}

SageResult sage_asset_retain(SageAssetManager* mgr, SageAssetHandle h) {
    AssetSlot* s = lookup_slot(mgr, h);
    if (!s) return SAGE_ERR_INVALID_ENTITY;
    s->refcount++;
    return SAGE_OK;
}

SageResult sage_asset_release(SageAssetManager* mgr, SageAssetHandle h) {
    AssetSlot* s = lookup_slot(mgr, h);
    if (!s) return SAGE_ERR_INVALID_ENTITY;
    if (s->refcount > 1u) {
        s->refcount--;
        return SAGE_OK;
    }
    free_slot_payloads(mgr, s);
    s->refcount = 0u;
    s->occupied = 0;
    s->state = SAGE_ASSET_STATE_INVALID;
    return SAGE_OK;
}

SageAssetState sage_asset_state(const SageAssetManager* mgr, SageAssetHandle h) {
    AssetSlot* s = lookup_slot(mgr, h);
    return s ? s->state : SAGE_ASSET_STATE_INVALID;
}

SageAssetType sage_asset_type(const SageAssetManager* mgr, SageAssetHandle h) {
    AssetSlot* s = lookup_slot(mgr, h);
    return s ? s->type : SAGE_ASSET_BLOB;
}

uint32_t sage_asset_refcount(const SageAssetManager* mgr, SageAssetHandle h) {
    AssetSlot* s = lookup_slot(mgr, h);
    return s ? s->refcount : 0u;
}

uint32_t sage_asset_reload_generation(const SageAssetManager* mgr, SageAssetHandle h) {
    AssetSlot* s = lookup_slot(mgr, h);
    return s ? s->reload_gen : 0u;
}

const char* sage_asset_path(const SageAssetManager* mgr, SageAssetHandle h) {
    AssetSlot* s = lookup_slot(mgr, h);
    return s ? s->path : NULL;
}

/* =========================================================================
 * Typed Payload Views: Blob, Shader, Texture (v1 + SAGETEX1), Mesh (v1 +
 * SAGEMSH2), Audio (v1 + SAGEAUD1 QOA), Schema (SAGEBIN1)
 * =========================================================================*/
SageResult sage_asset_get_blob(const SageAssetManager* mgr,
                               SageAssetHandle h,
                               const uint8_t** out_bytes,
                               size_t* out_size) {
    AssetSlot* s = lookup_slot(mgr, h);
    if (!s || s->state != SAGE_ASSET_STATE_READY || !out_bytes || !out_size) {
        return SAGE_ERR_ARGUMENT;
    }
    *out_bytes = s->data;
    *out_size = s->data_size;
    return SAGE_OK;
}

SageResult sage_asset_get_shader(const SageAssetManager* mgr,
                                 SageAssetHandle h,
                                 SageShaderAssetView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    SageShaderAssetHeader hdr;
    size_t off;
    if (!s || s->state != SAGE_ASSET_STATE_READY || s->type != SAGE_ASSET_SHADER || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    if (s->data_size < sizeof(hdr)) return SAGE_ERR_ARGUMENT;
    memcpy(&hdr, s->data, sizeof(hdr));
    off = sizeof(hdr);
    if (off + (size_t)hdr.spirv_bytes + (size_t)hdr.glsl330_bytes + (size_t)hdr.essl310_bytes > s->data_size ||
        (hdr.spirv_bytes % 4u) != 0u) {
        return SAGE_ERR_ARGUMENT;
    }

    memset(out_view, 0, sizeof(*out_view));
    out_view->stage = (SageGpuShaderStage)hdr.stage;
    out_view->flags = hdr.flags;
    if (hdr.spirv_bytes > 0u) {
        out_view->spirv_words = (const uint32_t*)(s->data + off);
        out_view->spirv_word_count = hdr.spirv_bytes / 4u;
    }
    off += hdr.spirv_bytes;
    if (hdr.glsl330_bytes > 0u) {
        out_view->glsl330_source = (const char*)(s->data + off);
    }
    off += hdr.glsl330_bytes;
    if (hdr.essl310_bytes > 0u) {
        out_view->essl310_source = (const char*)(s->data + off);
    }
    return SAGE_OK;
}

SageResult sage_asset_fill_gpu_shader_desc(const SageShaderAssetView* view,
                                           SageGpuInkFragmentFn optional_ink_fn,
                                           const void* ink_user_data,
                                           SageGpuShaderDesc* out_desc) {
    if (!view || !out_desc) return SAGE_ERR_ARGUMENT;
    memset(out_desc, 0, sizeof(*out_desc));
    out_desc->stage = view->stage;
    out_desc->entry_point = "main";
    out_desc->spirv_words = view->spirv_words;
    out_desc->spirv_word_count = view->spirv_word_count;
    out_desc->glsl330_source = view->glsl330_source;
    out_desc->essl310_source = view->essl310_source;
    out_desc->ink_fragment_fn = optional_ink_fn;
    out_desc->ink_user_data = ink_user_data;
    return SAGE_OK;
}

SageResult sage_asset_get_texture(const SageAssetManager* mgr,
                                  SageAssetHandle h,
                                  SageTextureAssetView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    uint32_t i;
    if (!s || s->state != SAGE_ASSET_STATE_READY || s->type != SAGE_ASSET_TEXTURE || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(out_view, 0, sizeof(*out_view));

    /* v2 SAGETEX1 payload */
    if (s->data_size >= sizeof(SageTexture2Header) &&
        memcmp(s->data, SAGE_TEX2_MAGIC, 8u) == 0) {
        SageTexture2Header hdr;
        size_t table_bytes;
        uint32_t min_mip;
        memcpy(&hdr, s->data, sizeof(hdr));
        if (hdr.mip_count == 0u || hdr.mip_count > SAGE_ASSET_MAX_MIPS) return SAGE_ERR_ARGUMENT;
        table_bytes = (size_t)hdr.mip_count * sizeof(SageTexture2Mip);
        if (sizeof(hdr) + table_bytes > s->data_size) return SAGE_ERR_ARGUMENT;

        out_view->width = hdr.width;
        out_view->height = hdr.height;
        out_view->mip_count = hdr.mip_count;
        out_view->tail_first_mip = hdr.tail_first_mip;
        out_view->rgba_format = (SageGpuFormat)hdr.rgba_format;
        out_view->astc_format = (SageGpuFormat)hdr.astc_format;
        out_view->bcn_format = (SageGpuFormat)hdr.bcn_format;
        memcpy(out_view->mips, s->data + sizeof(hdr), table_bytes);
        out_view->virtual_base = s->data;
        out_view->virtual_size = s->data_size;
        out_view->physical_base = s->phys_data;
        out_view->physical_size = s->phys_size;

        min_mip = mgr->texture_mip_bias;
        if (!s->phys_data && hdr.tail_first_mip > min_mip) {
            min_mip = hdr.tail_first_mip;
        }
        if (min_mip >= hdr.mip_count) min_mip = hdr.mip_count - 1u;
        out_view->active_min_mip = min_mip;
        return SAGE_OK;
    }

    /* v1 SageTextureAssetHeader compat */
    {
        SageTextureAssetHeader hdr;
        size_t table_bytes;
        if (s->data_size < sizeof(hdr)) return SAGE_ERR_ARGUMENT;
        memcpy(&hdr, s->data, sizeof(hdr));
        if (hdr.mip_count == 0u || hdr.mip_count > SAGE_ASSET_MAX_MIPS) return SAGE_ERR_ARGUMENT;
        table_bytes = (size_t)hdr.mip_count * sizeof(SageTextureMipEntry);
        if (sizeof(hdr) + table_bytes > s->data_size) return SAGE_ERR_ARGUMENT;

        out_view->width = hdr.width;
        out_view->height = hdr.height;
        out_view->mip_count = hdr.mip_count;
        out_view->tail_first_mip = 0u;
        out_view->active_min_mip = (mgr->texture_mip_bias < hdr.mip_count)
                                       ? mgr->texture_mip_bias
                                       : (hdr.mip_count - 1u);
        out_view->rgba_format = (SageGpuFormat)hdr.rgba_format;
        out_view->astc_format = (SageGpuFormat)hdr.astc_format;
        out_view->bcn_format = SAGE_GPU_FORMAT_UNDEFINED;
        out_view->virtual_base = s->data;
        out_view->virtual_size = s->data_size;
        for (i = 0u; i < hdr.mip_count; ++i) {
            SageTextureMipEntry m1;
            memcpy(&m1, s->data + sizeof(hdr) + i * sizeof(m1), sizeof(m1));
            out_view->mips[i].width = m1.width;
            out_view->mips[i].height = m1.height;
            out_view->mips[i].in_physical = 0u;
            out_view->mips[i].rgba_offset = m1.rgba_offset;
            out_view->mips[i].rgba_size = m1.rgba_size;
            out_view->mips[i].astc_offset = m1.astc_offset;
            out_view->mips[i].astc_size = m1.astc_size;
            out_view->mips[i].bcn_offset = 0u;
            out_view->mips[i].bcn_size = 0u;
        }
        return SAGE_OK;
    }
}

SageResult sage_asset_texture_get_mip(const SageTextureAssetView* view,
                                      uint32_t mip_level,
                                      SageGpuFormat format,
                                      const uint8_t** out_bytes,
                                      size_t* out_size) {
    const SageTexture2Mip* m;
    const uint8_t* base;
    size_t base_sz;
    uint32_t off = 0u;
    uint32_t sz = 0u;

    if (!view || !out_bytes || !out_size || mip_level >= view->mip_count) {
        return SAGE_ERR_ARGUMENT;
    }
    m = &view->mips[mip_level];
    if (m->in_physical) {
        base = view->physical_base;
        base_sz = view->physical_size;
    } else {
        base = view->virtual_base;
        base_sz = view->virtual_size;
    }
    if (!base) return SAGE_ERR_NOT_FOUND;

    if (format == view->rgba_format && format != SAGE_GPU_FORMAT_UNDEFINED) {
        off = m->rgba_offset;
        sz = m->rgba_size;
    } else if (format == view->astc_format && format != SAGE_GPU_FORMAT_UNDEFINED) {
        off = m->astc_offset;
        sz = m->astc_size;
    } else if (format == view->bcn_format && format != SAGE_GPU_FORMAT_UNDEFINED) {
        off = m->bcn_offset;
        sz = m->bcn_size;
    } else {
        return SAGE_ERR_ARGUMENT;
    }

    if (sz == 0u || (size_t)off + (size_t)sz > base_sz) return SAGE_ERR_NOT_FOUND;
    *out_bytes = base + off;
    *out_size = sz;
    return SAGE_OK;
}

SageResult sage_asset_decode_mesh_lod(const SageAssetManager* mgr,
                                      SageAssetHandle h,
                                      uint32_t lod_index,
                                      const SageAllocator* allocator,
                                      SageMeshVertex** out_vertices,
                                      uint32_t* out_vertex_count,
                                      uint32_t** out_indices,
                                      uint32_t* out_index_count) {
    AssetSlot* s = lookup_slot(mgr, h);
    SageAllocator alloc = allocator ? *allocator : (mgr ? mgr->allocator : sage_allocator_default());
    SageMesh2Header hdr;
    const SageMesh2Lod* lod;
    SageMeshVertex* verts;
    uint32_t* idxs;

    if (!s || s->state != SAGE_ASSET_STATE_READY || s->type != SAGE_ASSET_MESH ||
        !out_vertices || !out_vertex_count || !out_indices || !out_index_count) {
        return SAGE_ERR_ARGUMENT;
    }
    if (s->data_size < sizeof(hdr) || memcmp(s->data, SAGE_MSH2_MAGIC, 8u) != 0) {
        return SAGE_ERR_ARGUMENT;
    }
    memcpy(&hdr, s->data, sizeof(hdr));
    if (lod_index >= hdr.lod_count || hdr.vertex_stride != sizeof(SageMeshVertex)) {
        return SAGE_ERR_ARGUMENT;
    }
    lod = &hdr.lods[lod_index];
    if (!s->phys_data ||
        (size_t)lod->vb_offset + (size_t)lod->vb_comp_size > s->phys_size ||
        (size_t)lod->ib_offset + (size_t)lod->ib_comp_size > s->phys_size) {
        return SAGE_ERR_ARGUMENT;
    }

    verts = (SageMeshVertex*)sage_alloc(&alloc, (size_t)lod->vertex_count * sizeof(SageMeshVertex));
    idxs = (uint32_t*)sage_alloc(&alloc, (size_t)lod->index_count * sizeof(uint32_t));
    if (!verts || !idxs) {
        sage_free(&alloc, verts);
        sage_free(&alloc, idxs);
        return SAGE_ERR_NOMEM;
    }

    if (meshopt_decodeVertexBuffer(verts, lod->vertex_count, sizeof(SageMeshVertex),
                                   s->phys_data + lod->vb_offset, lod->vb_comp_size) != 0 ||
        meshopt_decodeIndexBuffer(idxs, lod->index_count, sizeof(uint32_t),
                                  s->phys_data + lod->ib_offset, lod->ib_comp_size) != 0) {
        sage_free(&alloc, verts);
        sage_free(&alloc, idxs);
        return SAGE_ERR_ARGUMENT;
    }

    *out_vertices = verts;
    *out_vertex_count = lod->vertex_count;
    *out_indices = idxs;
    *out_index_count = lod->index_count;
    return SAGE_OK;
}

SageResult sage_asset_get_mesh(const SageAssetManager* mgr,
                               SageAssetHandle h,
                               SageMeshAssetView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    if (!s || s->state != SAGE_ASSET_STATE_READY || s->type != SAGE_ASSET_MESH || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(out_view, 0, sizeof(*out_view));

    /* v2 SAGEMSH2 payload (lazy-decode and cache LOD0 via meshoptimizer) */
    if (s->data_size >= sizeof(SageMesh2Header) &&
        memcmp(s->data, SAGE_MSH2_MAGIC, 8u) == 0) {
        SageMesh2Header hdr;
        memcpy(&hdr, s->data, sizeof(hdr));
        if (hdr.lod_count == 0u || hdr.lod_count > SAGE_ASSET_MAX_MESH_LODS) {
            return SAGE_ERR_ARGUMENT;
        }
        if (!s->mesh_lod0_verts && s->phys_data) {
            SageResult dres = sage_asset_decode_mesh_lod(
                mgr, h, 0u, &mgr->allocator,
                &s->mesh_lod0_verts, &s->mesh_lod0_vcount,
                &s->mesh_lod0_indices, &s->mesh_lod0_icount);
            if (dres != SAGE_OK) return dres;
        }
        out_view->vertex_count = hdr.lods[0].vertex_count;
        out_view->index_count = hdr.lods[0].index_count;
        out_view->lod_count = hdr.lod_count;
        out_view->meshlet_count = hdr.lods[0].meshlet_count;
        out_view->vertices = s->mesh_lod0_verts;
        out_view->indices = s->mesh_lod0_indices;
        memcpy(out_view->aabb_min, hdr.aabb_min, sizeof(hdr.aabb_min));
        memcpy(out_view->aabb_max, hdr.aabb_max, sizeof(hdr.aabb_max));
        memcpy(out_view->base_color_rgba, hdr.base_color_rgba, sizeof(hdr.base_color_rgba));
        out_view->metallic = hdr.metallic;
        out_view->roughness = hdr.roughness;
        memcpy(out_view->lods, hdr.lods, sizeof(hdr.lods));
        out_view->flags = hdr.flags;
        if ((hdr.flags & SAGE_MSH2_FLAG_HAS_SUBMESHES) != 0u &&
            s->data_size >= sizeof(SageMesh2Header) + sizeof(SageMesh2MaterialExt)) {
            SageMesh2MaterialExt ext;
            size_t sub_off = sizeof(SageMesh2Header) + sizeof(SageMesh2MaterialExt);
            size_t sub_bytes;
            memcpy(&ext, s->data + sizeof(SageMesh2Header), sizeof(ext));
            sub_bytes = (size_t)ext.submesh_count * sizeof(SageMesh2Submesh);
            if (sub_off + sub_bytes <= s->data_size) {
                out_view->submesh_count = ext.submesh_count;
                out_view->submeshes = (ext.submesh_count > 0u)
                                          ? (const SageMesh2Submesh*)(s->data + sub_off)
                                          : NULL;
                out_view->material_count = ext.material_count;
                if ((hdr.flags & SAGE_MSH2_FLAG_HAS_MATERIAL_REF) != 0u) {
                    memcpy(out_view->material_asset_path, ext.material_asset_path,
                           sizeof(out_view->material_asset_path));
                    out_view->material_asset_path[SAGE_ASSET_PATH_CAPACITY - 1u] = '\0';
                }
                if ((hdr.flags & SAGE_MSH2_FLAG_HAS_TRI_MAT_IDS) != 0u &&
                    ext.tri_mat_id_count > 0u && s->phys_data) {
                    size_t ids_bytes = (size_t)ext.tri_mat_id_count * sizeof(uint16_t);
                    if ((size_t)ext.tri_mat_id_offset + ids_bytes <= s->phys_size) {
                        out_view->tri_material_id_count = ext.tri_mat_id_count;
                        out_view->tri_material_ids =
                            (const uint16_t*)(s->phys_data + ext.tri_mat_id_offset);
                    }
                }
            }
        }
        return SAGE_OK;
    }

    /* v1 SageMeshAssetHeader compat */
    {
        SageMeshAssetHeader hdr;
        size_t vb_bytes;
        size_t ib_bytes;
        if (s->data_size < sizeof(hdr)) return SAGE_ERR_ARGUMENT;
        memcpy(&hdr, s->data, sizeof(hdr));
        vb_bytes = (size_t)hdr.vertex_count * sizeof(SageMeshVertex);
        ib_bytes = (size_t)hdr.index_count * sizeof(uint32_t);
        if (sizeof(hdr) + vb_bytes + ib_bytes > s->data_size) return SAGE_ERR_ARGUMENT;

        out_view->vertex_count = hdr.vertex_count;
        out_view->index_count = hdr.index_count;
        out_view->lod_count = 1u;
        out_view->vertices = (const SageMeshVertex*)(s->data + sizeof(hdr));
        out_view->indices = (const uint32_t*)(s->data + sizeof(hdr) + vb_bytes);
        memcpy(out_view->aabb_min, hdr.aabb_min, sizeof(hdr.aabb_min));
        memcpy(out_view->aabb_max, hdr.aabb_max, sizeof(hdr.aabb_max));
        memcpy(out_view->base_color_rgba, hdr.base_color_rgba, sizeof(hdr.base_color_rgba));
        out_view->metallic = hdr.metallic;
        out_view->roughness = hdr.roughness;
        return SAGE_OK;
    }
}

SageResult sage_asset_get_audio(const SageAssetManager* mgr,
                                SageAssetHandle h,
                                SageAudioAssetView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    SageAudioAssetHeader hdr;
    size_t pcm_bytes;
    if (!s || s->state != SAGE_ASSET_STATE_READY || s->type != SAGE_ASSET_AUDIO || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    if (s->data_size < sizeof(hdr)) return SAGE_ERR_ARGUMENT;
    memcpy(&hdr, s->data, sizeof(hdr));
    pcm_bytes = (size_t)hdr.frame_count * (size_t)hdr.channels * sizeof(float);
    if (sizeof(hdr) + pcm_bytes > s->data_size) return SAGE_ERR_ARGUMENT;

    memset(out_view, 0, sizeof(*out_view));
    out_view->sample_rate_hz = hdr.sample_rate_hz;
    out_view->channels = hdr.channels;
    out_view->frame_count = hdr.frame_count;
    out_view->samples = (const float*)(s->data + sizeof(hdr));
    return SAGE_OK;
}

SageResult sage_asset_get_audio_bank(const SageAssetManager* mgr,
                                     SageAssetHandle h,
                                     SageAudioBankView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    SageAudioBankHeader hdr;
    size_t streams_bytes;
    if (!s || s->state != SAGE_ASSET_STATE_READY ||
        s->type != SAGE_ASSET_AUDIO_BANK || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    if (s->data_size < sizeof(hdr) || memcmp(s->data, SAGE_AUD1_MAGIC, 8u) != 0) {
        return SAGE_ERR_ARGUMENT;
    }
    memcpy(&hdr, s->data, sizeof(hdr));
    streams_bytes = (size_t)hdr.stream_count * sizeof(SageAudioStreamEntry);
    if (sizeof(hdr) + streams_bytes > s->data_size ||
        hdr.peak_table_offset > s->data_size ||
        hdr.marker_table_offset > s->data_size ||
        hdr.peak_table_offset > hdr.marker_table_offset) {
        return SAGE_ERR_ARGUMENT;
    }

    memset(out_view, 0, sizeof(*out_view));
    out_view->stream_count = hdr.stream_count;
    out_view->streams = (const SageAudioStreamEntry*)(s->data + sizeof(hdr));
    out_view->peaks = (const uint16_t*)(s->data + hdr.peak_table_offset);
    out_view->peak_total = (uint32_t)((hdr.marker_table_offset - hdr.peak_table_offset) / sizeof(uint16_t));
    out_view->markers = (const SageAudioMarker*)(s->data + hdr.marker_table_offset);
    out_view->marker_total = (uint32_t)((s->data_size - hdr.marker_table_offset) / sizeof(SageAudioMarker));
    out_view->physical_base = s->phys_data;
    out_view->physical_size = s->phys_size;
    return SAGE_OK;
}

SageResult sage_audio_bank_find_stream(const SageAudioBankView* bank,
                                       const char* stream_name,
                                       uint32_t* out_stream_index) {
    uint64_t target;
    uint32_t i;
    if (!bank || !stream_name || !out_stream_index) return SAGE_ERR_ARGUMENT;
    target = sage_xxh64_str(stream_name);
    for (i = 0u; i < bank->stream_count; ++i) {
        if (bank->streams[i].name_hash == target) {
            *out_stream_index = i;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_audio_bank_decode_f32(const SageAudioBankView* bank,
                                      uint32_t stream_index,
                                      uint32_t start_frame,
                                      uint32_t frame_count,
                                      float* out_pcm,
                                      uint32_t* out_decoded_frames) {
    const SageAudioStreamEntry* st;
    const uint8_t* src;
    uint32_t avail;

    if (!bank || stream_index >= bank->stream_count || !out_pcm || !out_decoded_frames) {
        return SAGE_ERR_ARGUMENT;
    }
    *out_decoded_frames = 0u;
    st = &bank->streams[stream_index];
    if (!bank->physical_base || (size_t)st->data_offset + (size_t)st->data_size > bank->physical_size) {
        return SAGE_ERR_NOT_FOUND;
    }
    if (start_frame >= st->frame_count || frame_count == 0u) return SAGE_OK;
    avail = st->frame_count - start_frame;
    if (frame_count > avail) frame_count = avail;
    src = bank->physical_base + st->data_offset;

    if (st->codec == SAGE_AUDIO_CODEC_PCM_F32) {
        size_t need = (size_t)st->frame_count * (size_t)st->channels * sizeof(float);
        if (st->data_size < need) return SAGE_ERR_ARGUMENT;
        memcpy(out_pcm,
               ((const float*)src) + (size_t)start_frame * (size_t)st->channels,
               (size_t)frame_count * (size_t)st->channels * sizeof(float));
        *out_decoded_frames = frame_count;
        return SAGE_OK;
    }

    if (st->codec == SAGE_AUDIO_CODEC_QOA) {
        qoa_desc qoa;
        unsigned int hdr_bytes;
        uint32_t full_frame_bytes;
        uint32_t qoa_frame_idx;
        uint32_t skip_in_frame;
        size_t byte_pos;
        uint32_t written = 0u;
        short frame_pcm[QOA_FRAME_LEN * 2u]; /* Stack-bounded for 1..2 channels (20 KiB) */

        if (st->channels == 0u || st->channels > 2u) return SAGE_ERR_ARGUMENT;
        hdr_bytes = qoa_decode_header(src, (int)st->data_size, &qoa);
        if (hdr_bytes == 0u || qoa.channels != st->channels) return SAGE_ERR_ARGUMENT;

        /* O(1) exact frame seek! */
        full_frame_bytes = (uint32_t)QOA_FRAME_SIZE(qoa.channels, QOA_SLICES_PER_FRAME);
        qoa_frame_idx = start_frame / (uint32_t)QOA_FRAME_LEN;
        skip_in_frame = start_frame % (uint32_t)QOA_FRAME_LEN;
        byte_pos = (size_t)hdr_bytes + (size_t)qoa_frame_idx * (size_t)full_frame_bytes;

        while (written < frame_count && byte_pos < (size_t)st->data_size) {
            unsigned int decoded_len = 0u;
            unsigned int consumed = qoa_decode_frame(
                src + byte_pos,
                (unsigned int)((size_t)st->data_size - byte_pos),
                &qoa, frame_pcm, &decoded_len);
            uint32_t f;
            if (consumed == 0u || decoded_len == 0u) return SAGE_ERR_ARGUMENT;
            byte_pos += consumed;

            for (f = skip_in_frame; f < decoded_len && written < frame_count; ++f) {
                uint32_t c;
                for (c = 0u; c < st->channels; ++c) {
                    out_pcm[(size_t)written * st->channels + c] =
                        (float)frame_pcm[(size_t)f * st->channels + c] * (1.0f / 32768.0f);
                }
                written++;
            }
            skip_in_frame = 0u;
        }
        *out_decoded_frames = written;
        return SAGE_OK;
    }

    return SAGE_ERR_ARGUMENT;
}

uint32_t sage_schema_field_size(SageSchemaFieldType type) {
    switch (type) {
        case SAGE_SCHEMA_FIELD_U32:
        case SAGE_SCHEMA_FIELD_I32:
        case SAGE_SCHEMA_FIELD_F32:
        case SAGE_SCHEMA_FIELD_STR:
        case SAGE_SCHEMA_FIELD_BOOL:
        case SAGE_SCHEMA_FIELD_ENUM_U32:
        case SAGE_SCHEMA_FIELD_FLAGS_U32:
            return 4u;
        case SAGE_SCHEMA_FIELD_U64:
        case SAGE_SCHEMA_FIELD_I64:
        case SAGE_SCHEMA_FIELD_F64:
        case SAGE_SCHEMA_FIELD_VEC2:
            return 8u;
        case SAGE_SCHEMA_FIELD_VEC3:
        case SAGE_SCHEMA_FIELD_COLOR_RGB:
            return 12u;
        case SAGE_SCHEMA_FIELD_VEC4:
        case SAGE_SCHEMA_FIELD_QUAT:
        case SAGE_SCHEMA_FIELD_COLOR_RGBA:
        case SAGE_SCHEMA_FIELD_GUID:
        case SAGE_SCHEMA_FIELD_ASSET_REF:
            return 16u;
        default:
            return 0u;
    }
}

SageResult sage_schema_parse(const uint8_t* bytes, size_t size, SageSchemaView* out_view) {
    size_t off = 8u;
    int saw_schm = 0;
    int saw_data = 0;
    uint32_t meta_sc = 0u, meta_fc = 0u;

    if (!bytes || !out_view) return SAGE_ERR_ARGUMENT;
    if (size < 16u || memcmp(bytes, SAGE_BIN1_MAGIC, 8u) != 0) return SAGE_ERR_ARGUMENT;

    memset(out_view, 0, sizeof(*out_view));
    while (off + sizeof(SageSchemaIffChunk) <= size) {
        SageSchemaIffChunk ch;
        const uint8_t* body;
        memcpy(&ch, bytes + off, sizeof(ch));
        off += sizeof(ch);
        if (off + (size_t)ch.byte_size > size) return SAGE_ERR_ARGUMENT;
        body = bytes + off;

        if (memcmp(ch.tag, "SCHM", 4u) == 0) {
            uint32_t scount, fcount;
            size_t need;
            if (ch.byte_size < 8u) return SAGE_ERR_ARGUMENT;
            memcpy(&scount, body, 4u);
            memcpy(&fcount, body + 4u, 4u);
            need = 8u + (size_t)scount * sizeof(SageSchemaStructDesc) +
                   (size_t)fcount * sizeof(SageSchemaFieldDesc);
            if (need > ch.byte_size) return SAGE_ERR_ARGUMENT;
            out_view->struct_count = scount;
            out_view->structs = (const SageSchemaStructDesc*)(body + 8u);
            out_view->field_count = fcount;
            out_view->fields = (const SageSchemaFieldDesc*)(body + 8u +
                               (size_t)scount * sizeof(SageSchemaStructDesc));
            saw_schm = 1;
        } else if (memcmp(ch.tag, "DATA", 4u) == 0) {
            out_view->data_bytes = body;
            out_view->data_size = ch.byte_size;
            saw_data = 1;
        } else if (memcmp(ch.tag, "STRS", 4u) == 0) {
            out_view->string_table = (const char*)body;
            out_view->string_table_size = ch.byte_size;
        } else if (memcmp(ch.tag, "META", 4u) == 0) {
            uint32_t version, msc, mfc, mec;
            size_t need;
            if (ch.byte_size < 16u) return SAGE_ERR_ARGUMENT;
            memcpy(&version, body, 4u);
            memcpy(&msc, body + 4u, 4u);
            memcpy(&mfc, body + 8u, 4u);
            memcpy(&mec, body + 12u, 4u);
            if (version != SAGE_SCHEMA_META_VERSION) return SAGE_ERR_ARGUMENT;
            need = 16u + (size_t)msc * sizeof(SageSchemaStructMeta) +
                   (size_t)mfc * sizeof(SageSchemaFieldMeta) +
                   (size_t)mec * sizeof(SageSchemaEnumChoice);
            if (need > ch.byte_size) return SAGE_ERR_ARGUMENT;
            out_view->struct_meta = (const SageSchemaStructMeta*)(body + 16u);
            out_view->field_meta = (const SageSchemaFieldMeta*)(body + 16u +
                                   (size_t)msc * sizeof(SageSchemaStructMeta));
            out_view->enum_choices = (const SageSchemaEnumChoice*)(body + 16u +
                                     (size_t)msc * sizeof(SageSchemaStructMeta) +
                                     (size_t)mfc * sizeof(SageSchemaFieldMeta));
            out_view->enum_choice_count = mec;
            meta_sc = msc;
            meta_fc = mfc;
        } else if (memcmp(ch.tag, "CHKS", 4u) == 0) {
            uint64_t expected_hash = 0u;
            uint64_t computed;
            if (ch.byte_size != sizeof(uint64_t)) return SAGE_ERR_ARGUMENT;
            memcpy(&expected_hash, body, sizeof(uint64_t));
            computed = sage_xxh64(bytes, off - sizeof(SageSchemaIffChunk), 0u);
            if (computed != expected_hash) return SAGE_ERR_ARGUMENT;
        }
        off += ch.byte_size;
    }

    if (!saw_schm || !saw_data) return SAGE_ERR_ARGUMENT;
    /* META must parallel SCHM 1:1 (same struct/field order). */
    if (out_view->struct_meta &&
        (meta_sc != out_view->struct_count || meta_fc != out_view->field_count))
        return SAGE_ERR_ARGUMENT;
    return SAGE_OK;
}

SageResult sage_asset_get_schema(const SageAssetManager* mgr,
                                 SageAssetHandle h,
                                 SageSchemaView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);

    if (!s || s->state != SAGE_ASSET_STATE_READY || s->type != SAGE_ASSET_SCHEMA || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    return sage_schema_parse(s->data, s->data_size, out_view);
}

SageResult sage_schema_find_struct(const SageSchemaView* schema,
                                   const char* struct_name,
                                   uint32_t* out_struct_index) {
    uint64_t target;
    uint32_t i;
    if (!schema || !struct_name || !out_struct_index) return SAGE_ERR_ARGUMENT;
    target = sage_xxh64_str(struct_name);
    for (i = 0u; i < schema->struct_count; ++i) {
        if (schema->structs[i].name_hash == target) {
            *out_struct_index = i;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

static const uint8_t* schema_field_ptr(const SageSchemaView* schema,
                                       uint32_t struct_index,
                                       uint32_t instance_index,
                                       const char* field_name,
                                       SageSchemaFieldType expected_type) {
    const SageSchemaStructDesc* sd;
    uint64_t fhash;
    uint32_t i;
    uint32_t size = sage_schema_field_size(expected_type);
    if (!schema || struct_index >= schema->struct_count || !field_name || size == 0u)
        return NULL;
    sd = &schema->structs[struct_index];
    if (instance_index >= sd->instance_count) return NULL;
    fhash = sage_xxh64_str(field_name);
    for (i = 0u; i < sd->field_count; ++i) {
        uint32_t fi = sd->first_field + i;
        if (fi >= schema->field_count) return NULL;
        if (schema->fields[fi].name_hash == fhash &&
            schema->fields[fi].field_type == (uint16_t)expected_type) {
            size_t pos = (size_t)sd->data_offset +
                         (size_t)instance_index * (size_t)sd->stride +
                         (size_t)schema->fields[fi].offset;
            if (pos + size > schema->data_size) return NULL;
            return schema->data_bytes + pos;
        }
    }
    return NULL;
}

SageResult sage_schema_field_ptr(const SageSchemaView* schema,
                                 uint32_t struct_index,
                                 uint32_t instance_index,
                                 const char* field_name,
                                 const uint8_t** out_ptr,
                                 uint32_t* out_size) {
    const SageSchemaStructDesc* sd;
    uint64_t fhash;
    uint32_t i;
    if (!schema || !out_ptr || !out_size || !field_name ||
        struct_index >= schema->struct_count)
        return SAGE_ERR_ARGUMENT;
    sd = &schema->structs[struct_index];
    if (instance_index >= sd->instance_count) return SAGE_ERR_NOT_FOUND;
    fhash = sage_xxh64_str(field_name);
    for (i = 0u; i < sd->field_count; ++i) {
        uint32_t fi = sd->first_field + i;
        uint32_t size;
        size_t pos;
        if (fi >= schema->field_count) return SAGE_ERR_ARGUMENT;
        if (schema->fields[fi].name_hash != fhash) continue;
        size = sage_schema_field_size((SageSchemaFieldType)schema->fields[fi].field_type);
        if (size == 0u) return SAGE_ERR_ARGUMENT;
        pos = (size_t)sd->data_offset +
              (size_t)instance_index * (size_t)sd->stride +
              (size_t)schema->fields[fi].offset;
        if (pos + size > schema->data_size) return SAGE_ERR_ARGUMENT;
        *out_ptr = schema->data_bytes + pos;
        *out_size = size;
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_schema_read_f32(const SageSchemaView* schema,
                                uint32_t struct_index,
                                uint32_t instance_index,
                                const char* field_name,
                                float* out_value) {
    const uint8_t* p = schema_field_ptr(schema, struct_index, instance_index,
                                        field_name, SAGE_SCHEMA_FIELD_F32);
    if (!p || !out_value) return SAGE_ERR_NOT_FOUND;
    memcpy(out_value, p, sizeof(float));
    return SAGE_OK;
}

SageResult sage_schema_read_u32(const SageSchemaView* schema,
                                uint32_t struct_index,
                                uint32_t instance_index,
                                const char* field_name,
                                uint32_t* out_value) {
    const uint8_t* p = schema_field_ptr(schema, struct_index, instance_index,
                                        field_name, SAGE_SCHEMA_FIELD_U32);
    if (!p || !out_value) return SAGE_ERR_NOT_FOUND;
    memcpy(out_value, p, sizeof(uint32_t));
    return SAGE_OK;
}

SageResult sage_schema_read_str(const SageSchemaView* schema,
                                uint32_t struct_index,
                                uint32_t instance_index,
                                const char* field_name,
                                const char** out_str) {
    const uint8_t* p = schema_field_ptr(schema, struct_index, instance_index,
                                        field_name, SAGE_SCHEMA_FIELD_STR);
    uint32_t off = 0u;
    if (!p || !out_str || !schema->string_table) return SAGE_ERR_NOT_FOUND;
    memcpy(&off, p, sizeof(uint32_t));
    if (off >= schema->string_table_size) return SAGE_ERR_ARGUMENT;
    *out_str = schema->string_table + off;
    return SAGE_OK;
}

SageResult sage_schema_read_bool(const SageSchemaView* schema, uint32_t struct_index,
                                 uint32_t instance_index, const char* field_name,
                                 int32_t* out_value) {
    const uint8_t* p = schema_field_ptr(schema, struct_index, instance_index,
                                        field_name, SAGE_SCHEMA_FIELD_BOOL);
    uint32_t raw = 0u;
    if (!p || !out_value) return SAGE_ERR_NOT_FOUND;
    memcpy(&raw, p, sizeof(raw));
    *out_value = raw ? 1 : 0;
    return SAGE_OK;
}

SageResult sage_schema_read_u64(const SageSchemaView* schema, uint32_t struct_index,
                                uint32_t instance_index, const char* field_name,
                                uint64_t* out_value) {
    const uint8_t* p = schema_field_ptr(schema, struct_index, instance_index,
                                        field_name, SAGE_SCHEMA_FIELD_U64);
    if (!p || !out_value) return SAGE_ERR_NOT_FOUND;
    memcpy(out_value, p, sizeof(uint64_t));
    return SAGE_OK;
}

SageResult sage_schema_read_i64(const SageSchemaView* schema, uint32_t struct_index,
                                uint32_t instance_index, const char* field_name,
                                int64_t* out_value) {
    const uint8_t* p = schema_field_ptr(schema, struct_index, instance_index,
                                        field_name, SAGE_SCHEMA_FIELD_I64);
    if (!p || !out_value) return SAGE_ERR_NOT_FOUND;
    memcpy(out_value, p, sizeof(int64_t));
    return SAGE_OK;
}

SageResult sage_schema_read_f64(const SageSchemaView* schema, uint32_t struct_index,
                                uint32_t instance_index, const char* field_name,
                                double* out_value) {
    const uint8_t* p = schema_field_ptr(schema, struct_index, instance_index,
                                        field_name, SAGE_SCHEMA_FIELD_F64);
    if (!p || !out_value) return SAGE_ERR_NOT_FOUND;
    memcpy(out_value, p, sizeof(double));
    return SAGE_OK;
}

SageResult sage_schema_read_f32n(const SageSchemaView* schema, uint32_t struct_index,
                                 uint32_t instance_index, const char* field_name,
                                 float* out_values, uint32_t max_components) {
    const SageSchemaStructDesc* sd;
    uint64_t fhash;
    uint32_t i;
    if (!schema || !out_values || struct_index >= schema->struct_count)
        return SAGE_ERR_ARGUMENT;
    sd = &schema->structs[struct_index];
    if (instance_index >= sd->instance_count) return SAGE_ERR_NOT_FOUND;
    fhash = sage_xxh64_str(field_name);
    for (i = 0u; i < sd->field_count; ++i) {
        uint32_t fi = sd->first_field + i;
        uint32_t comps;
        size_t pos;
        if (fi >= schema->field_count) return SAGE_ERR_ARGUMENT;
        if (schema->fields[fi].name_hash != fhash) continue;
        switch ((SageSchemaFieldType)schema->fields[fi].field_type) {
            case SAGE_SCHEMA_FIELD_VEC2: comps = 2u; break;
            case SAGE_SCHEMA_FIELD_VEC3:
            case SAGE_SCHEMA_FIELD_COLOR_RGB: comps = 3u; break;
            case SAGE_SCHEMA_FIELD_VEC4:
            case SAGE_SCHEMA_FIELD_QUAT:
            case SAGE_SCHEMA_FIELD_COLOR_RGBA: comps = 4u; break;
            default: return SAGE_ERR_NOT_FOUND;
        }
        if (max_components < comps) return SAGE_ERR_ARGUMENT;
        pos = (size_t)sd->data_offset +
              (size_t)instance_index * (size_t)sd->stride +
              (size_t)schema->fields[fi].offset;
        if (pos + (size_t)comps * 4u > schema->data_size) return SAGE_ERR_ARGUMENT;
        memcpy(out_values, schema->data_bytes + pos, (size_t)comps * 4u);
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_schema_read_guid(const SageSchemaView* schema, uint32_t struct_index,
                                 uint32_t instance_index, const char* field_name,
                                 SageGuid* out_guid) {
    const uint8_t* p = schema_field_ptr(schema, struct_index, instance_index,
                                        field_name, SAGE_SCHEMA_FIELD_GUID);
    if (!p) {
        p = schema_field_ptr(schema, struct_index, instance_index,
                             field_name, SAGE_SCHEMA_FIELD_ASSET_REF);
    }
    if (!p || !out_guid) return SAGE_ERR_NOT_FOUND;
    memcpy(&out_guid->lo, p, sizeof(uint64_t));
    memcpy(&out_guid->hi, p + 8u, sizeof(uint64_t));
    return SAGE_OK;
}

/* =========================================================================
 * S4 validation
 * =========================================================================*/
static int schema_value_in_bounds(double v, const SageSchemaFieldMeta* meta) {
    if (!meta) return 1;
    if (isfinite(meta->min_value) && v < meta->min_value) return 0;
    if (isfinite(meta->max_value) && v > meta->max_value) return 0;
    return 1;
}

SageResult sage_schema_validate_value(const SageSchemaFieldMeta* meta,
                                      const SageSchemaEnumChoice* choices,
                                      uint32_t choice_count,
                                      SageSchemaFieldType type,
                                      const void* value) {
    uint32_t size = sage_schema_field_size(type);
    uint32_t comps, c;
    uint32_t u32v;
    int64_t i64v;
    uint64_t u64v;
    double f64v;
    float f32v[4];

    if (!value || size == 0u) return SAGE_ERR_ARGUMENT;
    switch (type) {
        case SAGE_SCHEMA_FIELD_BOOL:
            memcpy(&u32v, value, 4u);
            return (u32v <= 1u) ? SAGE_OK : SAGE_ERR_ARGUMENT;
        case SAGE_SCHEMA_FIELD_U32:
            memcpy(&u32v, value, 4u);
            return schema_value_in_bounds((double)u32v, meta) ? SAGE_OK : SAGE_ERR_ARGUMENT;
        case SAGE_SCHEMA_FIELD_I32: {
            int32_t i32v;
            memcpy(&i32v, value, 4u);
            return schema_value_in_bounds((double)i32v, meta) ? SAGE_OK : SAGE_ERR_ARGUMENT;
        }
        case SAGE_SCHEMA_FIELD_F32:
            memcpy(&f32v[0], value, 4u);
            if (!isfinite(f32v[0])) return SAGE_ERR_ARGUMENT;
            return schema_value_in_bounds((double)f32v[0], meta) ? SAGE_OK : SAGE_ERR_ARGUMENT;
        case SAGE_SCHEMA_FIELD_U64:
            memcpy(&u64v, value, 8u);
            return schema_value_in_bounds((double)u64v, meta) ? SAGE_OK : SAGE_ERR_ARGUMENT;
        case SAGE_SCHEMA_FIELD_I64:
            memcpy(&i64v, value, 8u);
            return schema_value_in_bounds((double)i64v, meta) ? SAGE_OK : SAGE_ERR_ARGUMENT;
        case SAGE_SCHEMA_FIELD_F64:
            memcpy(&f64v, value, 8u);
            if (!isfinite(f64v)) return SAGE_ERR_ARGUMENT;
            return schema_value_in_bounds(f64v, meta) ? SAGE_OK : SAGE_ERR_ARGUMENT;
        case SAGE_SCHEMA_FIELD_VEC2:
        case SAGE_SCHEMA_FIELD_VEC3:
        case SAGE_SCHEMA_FIELD_VEC4:
        case SAGE_SCHEMA_FIELD_QUAT:
        case SAGE_SCHEMA_FIELD_COLOR_RGB:
        case SAGE_SCHEMA_FIELD_COLOR_RGBA:
            comps = size / 4u;
            memcpy(f32v, value, size);
            for (c = 0u; c < comps; ++c) {
                if (!isfinite(f32v[c])) return SAGE_ERR_ARGUMENT;
                if (!schema_value_in_bounds((double)f32v[c], meta)) return SAGE_ERR_ARGUMENT;
            }
            return SAGE_OK;
        case SAGE_SCHEMA_FIELD_ENUM_U32:
            memcpy(&u32v, value, 4u);
            if (meta && meta->enum_choice_count > 0u) {
                uint32_t k;
                if (!choices ||
                    (size_t)meta->first_enum_choice + meta->enum_choice_count > choice_count)
                    return SAGE_ERR_ARGUMENT;
                for (k = 0u; k < meta->enum_choice_count; ++k) {
                    if ((uint64_t)u32v == choices[meta->first_enum_choice + k].value)
                        return SAGE_OK;
                }
                return SAGE_ERR_ARGUMENT;
            }
            return SAGE_OK;
        case SAGE_SCHEMA_FIELD_FLAGS_U32:
            memcpy(&u32v, value, 4u);
            if (meta && meta->enum_choice_count > 0u) {
                uint32_t k;
                uint64_t allowed = 0u;
                if (!choices ||
                    (size_t)meta->first_enum_choice + meta->enum_choice_count > choice_count)
                    return SAGE_ERR_ARGUMENT;
                for (k = 0u; k < meta->enum_choice_count; ++k)
                    allowed |= choices[meta->first_enum_choice + k].value;
                return ((uint64_t)u32v & ~allowed) ? SAGE_ERR_ARGUMENT : SAGE_OK;
            }
            return SAGE_OK;
        case SAGE_SCHEMA_FIELD_STR:
        case SAGE_SCHEMA_FIELD_GUID:
        case SAGE_SCHEMA_FIELD_ASSET_REF:
            return SAGE_OK;
        default:
            return SAGE_ERR_ARGUMENT;
    }
}

SageResult sage_schema_validate(const SageSchemaView* schema) {
    uint32_t s, i, f;

    if (!schema || !schema->structs || !schema->fields) return SAGE_ERR_ARGUMENT;
    for (s = 0u; s < schema->struct_count; ++s) {
        const SageSchemaStructDesc* sd = &schema->structs[s];
        uint64_t sig;
        if ((size_t)sd->first_field + sd->field_count > schema->field_count)
            return SAGE_ERR_ARGUMENT;
        sig = sage_xxh64(schema->fields + sd->first_field,
                         (size_t)sd->field_count * sizeof(SageSchemaFieldDesc), 0u);
        if (sig != sd->layout_sig) return SAGE_ERR_ARGUMENT;
        if ((size_t)sd->data_offset + (size_t)sd->instance_count * sd->stride >
            schema->data_size)
            return SAGE_ERR_ARGUMENT;

        for (f = 0u; f < sd->field_count; ++f) {
            const SageSchemaFieldDesc* fd = &schema->fields[sd->first_field + f];
            const SageSchemaFieldMeta* meta =
                schema->field_meta ? &schema->field_meta[sd->first_field + f] : NULL;
            uint32_t size = sage_schema_field_size((SageSchemaFieldType)fd->field_type);
            if (size == 0u || (size_t)fd->offset + size > sd->stride)
                return SAGE_ERR_ARGUMENT;
            for (i = 0u; i < sd->instance_count; ++i) {
                const uint8_t* p = schema->data_bytes + sd->data_offset +
                                   (size_t)i * sd->stride + fd->offset;
                SageResult r = sage_schema_validate_value(meta,
                                   schema->enum_choices, schema->enum_choice_count,
                                   (SageSchemaFieldType)fd->field_type, p);
                if (r != SAGE_OK) return r;
                if (fd->field_type == SAGE_SCHEMA_FIELD_STR) {
                    uint32_t off;
                    size_t len = 0u;
                    memcpy(&off, p, 4u);
                    if (!schema->string_table || (size_t)off >= schema->string_table_size)
                        return SAGE_ERR_ARGUMENT;
                    while ((size_t)off + len < schema->string_table_size &&
                           schema->string_table[off + len] != '\0')
                        len++;
                    if ((size_t)off + len >= schema->string_table_size)
                        return SAGE_ERR_ARGUMENT;
                }
            }
        }
    }
    return SAGE_OK;
}

SageResult sage_schema_strip_meta(const uint8_t* bytes, size_t size,
                                  const SageAllocator* allocator,
                                  uint8_t** out_bytes, size_t* out_size) {
    size_t off = 8u;
    size_t meta_start = 0u, meta_end = 0u;
    size_t chks_start = 0u;
    uint8_t* out;
    size_t out_size_local;
    uint64_t hash;

    if (!bytes || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL;
    *out_size = 0u;
    if (size < 16u || memcmp(bytes, SAGE_BIN1_MAGIC, 8u) != 0) return SAGE_ERR_ARGUMENT;

    while (off + sizeof(SageSchemaIffChunk) <= size) {
        SageSchemaIffChunk ch;
        size_t chunk_start = off;
        memcpy(&ch, bytes + off, sizeof(ch));
        off += sizeof(ch);
        if (off + (size_t)ch.byte_size > size) return SAGE_ERR_ARGUMENT;
        if (memcmp(ch.tag, "META", 4u) == 0) {
            if (meta_start != 0u) return SAGE_ERR_ARGUMENT;
            meta_start = chunk_start;
            meta_end = off + ch.byte_size;
        } else if (memcmp(ch.tag, "CHKS", 4u) == 0) {
            chks_start = chunk_start;
        }
        off += ch.byte_size;
    }
    if (chks_start == 0u) return SAGE_ERR_ARGUMENT;
    if (meta_start != 0u && meta_end > chks_start) return SAGE_ERR_ARGUMENT;

    out_size_local = size - (meta_end - meta_start);
    out = (uint8_t*)sage_alloc(allocator, out_size_local);
    if (!out) return SAGE_ERR_NOMEM;
    if (meta_start == 0u) {
        memcpy(out, bytes, size);
    } else {
        memcpy(out, bytes, meta_start);
        memcpy(out + meta_start, bytes + meta_end, size - meta_end);
    }
    /* Recompute CHKS over everything preceding the (final) CHKS chunk. */
    {
        size_t new_chks = chks_start - (meta_end - meta_start);
        hash = sage_xxh64(out, new_chks, 0u);
        memcpy(out + new_chks + sizeof(SageSchemaIffChunk), &hash, sizeof(hash));
    }
    *out_bytes = out;
    *out_size = out_size_local;
    return SAGE_OK;
}

SageResult sage_asset_get_collider(const SageAssetManager* mgr,
                                   SageAssetHandle h,
                                   SageColliderAssetView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    SagePhysBlobHeader hdr;
    if (!s || s->state != SAGE_ASSET_STATE_READY ||
        s->type != SAGE_ASSET_COLLIDER || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    if (!s->data || s->data_size <= sizeof(hdr)) {
        return SAGE_ERR_ARGUMENT;
    }
    memcpy(&hdr, s->data, sizeof(hdr));
    if (memcmp(hdr.magic, SAGE_PHYS_BLOB_MAGIC, 8u) != 0 ||
        (hdr.version != SAGE_PHYS_BLOB_VERSION &&
         hdr.version != SAGE_PHYS_BLOB_VERSION_V2) ||
        hdr.payload_bytes == 0u ||
        sizeof(hdr) + (size_t)hdr.payload_bytes != s->data_size) {
        return SAGE_ERR_ARGUMENT;
    }

    memset(out_view, 0, sizeof(*out_view));
    out_view->kind = hdr.kind;
    out_view->vertex_count = hdr.vertex_count;
    out_view->triangle_count = hdr.triangle_count;
    memcpy(out_view->aabb_min, hdr.aabb_min, sizeof(hdr.aabb_min));
    memcpy(out_view->aabb_max, hdr.aabb_max, sizeof(hdr.aabb_max));
    out_view->blob_bytes = s->data;
    out_view->blob_size = s->data_size;
    return SAGE_OK;
}

SageResult sage_asset_get_material(const SageAssetManager* mgr,
                                   SageAssetHandle h,
                                   SageMaterialAssetView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    if (!s || s->state != SAGE_ASSET_STATE_READY ||
        s->type != SAGE_ASSET_MATERIAL || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    if (!s->data || s->data_size < sizeof(SageMaterialBlobHeader)) {
        return SAGE_ERR_ARGUMENT;
    }
    if (!s->materials) {
        SageMaterialDesc* decoded = NULL;
        uint32_t count = 0u;
        SageResult res = sage_material_deserialize(s->data, s->data_size,
                                                   &mgr->allocator,
                                                   &decoded, &count);
        if (res != SAGE_OK || !decoded || count == 0u) {
            sage_free(&mgr->allocator, decoded);
            return (res != SAGE_OK) ? res : SAGE_ERR_ARGUMENT;
        }
        s->materials = decoded;
        s->material_count = count;
    }

    memset(out_view, 0, sizeof(*out_view));
    out_view->material_count = s->material_count;
    out_view->materials = s->materials;
    out_view->blob_bytes = s->data;
    out_view->blob_size = s->data_size;
    return SAGE_OK;
}

SageResult sage_asset_load_materials_into_lib(const SageAssetManager* mgr,
                                              SageAssetHandle h,
                                              SageMaterialLib* lib,
                                              uint32_t* out_loaded_count) {
    SageMaterialAssetView view;
    SageResult res;
    if (!lib) return SAGE_ERR_ARGUMENT;
    res = sage_asset_get_material(mgr, h, &view);
    if (res != SAGE_OK) return res;
    return sage_material_lib_load_blob(lib, view.blob_bytes, view.blob_size, out_loaded_count);
}

SageResult sage_asset_get_ibl(const SageAssetManager* mgr,
                              SageAssetHandle h,
                              SageIblAssetView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    SageIblHeader hdr;
    uint32_t m;
    if (!s || s->state != SAGE_ASSET_STATE_READY ||
        s->type != SAGE_ASSET_IBL || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    if (!s->data || s->data_size < sizeof(hdr) ||
        memcmp(s->data, SAGE_IBL1_MAGIC, 8u) != 0) {
        return SAGE_ERR_ARGUMENT;
    }
    memcpy(&hdr, s->data, sizeof(hdr));
    if (hdr.version != SAGE_IBL1_VERSION ||
        hdr.rad_mip_count == 0u || hdr.rad_mip_count > SAGE_IBL1_MAX_MIPS ||
        (size_t)hdr.irr_offset + (size_t)hdr.irr_size > s->data_size) {
        return SAGE_ERR_ARGUMENT;
    }
    if (!s->phys_data) return SAGE_ERR_NOT_FOUND;
    for (m = 0u; m < hdr.rad_mip_count; ++m) {
        if ((size_t)hdr.rad_mips[m].data_offset + (size_t)hdr.rad_mips[m].data_size > s->phys_size) {
            return SAGE_ERR_ARGUMENT;
        }
    }

    memset(out_view, 0, sizeof(*out_view));
    out_view->irr_width = hdr.irr_width;
    out_view->irr_height = hdr.irr_height;
    out_view->irr_rgba16f = (const uint16_t*)(s->data + hdr.irr_offset);
    out_view->irr_bytes = hdr.irr_size;
    out_view->rad_width = hdr.rad_width;
    out_view->rad_height = hdr.rad_height;
    out_view->rad_mip_count = hdr.rad_mip_count;
    memcpy(out_view->rad_mips, hdr.rad_mips, sizeof(hdr.rad_mips));
    out_view->physical_base = s->phys_data;
    out_view->physical_size = s->phys_size;
    return SAGE_OK;
}

SageResult sage_asset_get_probe(const SageAssetManager* mgr,
                                SageAssetHandle h,
                                SageProbeAssetView* out_view) {
    AssetSlot* s = lookup_slot(mgr, h);
    if (!s || s->state != SAGE_ASSET_STATE_READY ||
        s->type != SAGE_ASSET_PROBE || !out_view) {
        return SAGE_ERR_ARGUMENT;
    }
    if (!s->data || s->data_size < 8u || memcmp(s->data, "SAGEPRB1", 8u) != 0) {
        return SAGE_ERR_ARGUMENT;
    }
    memset(out_view, 0, sizeof(*out_view));
    out_view->virtual_bytes = s->data;
    out_view->virtual_size = s->data_size;
    out_view->physical_bytes = s->phys_data;
    out_view->physical_size = s->phys_size;
    return SAGE_OK;
}

void sage_asset_manager_set_trace(SageAssetManager *mgr,SageTrace *trace) { if(mgr)mgr->trace=trace; }
