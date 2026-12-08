/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M3 / M3.5 Asset Manager, .sagepack v1 & v2 (SAGEPAK2) Archive Format,
 * Separated Mip-Streaming Texture Store (SAGETEX1), Seekable QOA Audio Banks
 * (SAGEAUD1), Self-Describing Binary Schemas (SAGEBIN1), Multi-LOD Meshopt
 * Meshes (SAGEMSH2), and Deterministic Scene Serialization.
 *
 * Pure C99, zero ambient filesystem authority: all runtime reads go through
 * SageVfs (memory/VMO grants on KUMO or scoped stdio on desktop) with zero
 * fopen / <fstream> calls inside the runtime library.
 */
#ifndef SAGE_ASSET_H
#define SAGE_ASSET_H

#include <stddef.h>
#include <stdint.h>

#include "sage_ecs.h"
#include "sage_gpu.h"
#include "sage_jobs.h"
#include "sage_material.h"
#include "sage_phys.h"
#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_ASSET_INVALID_HANDLE ((uint64_t)0u)
#define SAGE_ASSET_PATH_CAPACITY 64u

#define SAGE_PACK_MAGIC "SAGEPAK1"
#define SAGE_PACK_VERSION 1u
#define SAGE_PACK2_MAGIC "SAGEPAK2"
#define SAGE_PACK2_VERSION 2u
#define SAGE_PACK2_CHUNK_SIZE (64u * 1024u)
#define SAGE_PACK2_PAGE_ALIGN 4096u

#define SAGE_TEX2_MAGIC "SAGETEX1"
#define SAGE_AUD1_MAGIC "SAGEAUD1"
#define SAGE_BIN1_MAGIC "SAGEBIN1"
#define SAGE_MSH2_MAGIC "SAGEMSH2"
#define SAGE_IBL1_MAGIC "SAGEIBL1"
#define SAGE_IBL1_VERSION 1u
#define SAGE_IBL1_MAX_MIPS 8u
#define SAGE_SCENE_MAGIC "SAGESCN1"
#define SAGE_SCENE_VERSION 1u

#define SAGE_ASSET_MAX_MIPS 16u
#define SAGE_ASSET_MAX_MESH_LODS 4u
#define SAGE_ASSET_MAX_SCHEMA_STRUCTS 32u

typedef uint64_t SageAssetHandle;

typedef enum SageAssetType {
    SAGE_ASSET_BLOB = 0,
    SAGE_ASSET_SHADER = 1,
    SAGE_ASSET_TEXTURE = 2,
    SAGE_ASSET_MESH = 3,
    SAGE_ASSET_AUDIO = 4,
    SAGE_ASSET_SCENE = 5,
    SAGE_ASSET_SUBPACK = 6,
    SAGE_ASSET_AUDIO_BANK = 7,
    SAGE_ASSET_SCHEMA = 8,
    SAGE_ASSET_TEXSTORE = 9,
    SAGE_ASSET_COLLIDER = 10,
    SAGE_ASSET_MATERIAL = 11,
    SAGE_ASSET_IBL = 12
} SageAssetType;

const char* sage_asset_type_name(SageAssetType type);

typedef enum SageAssetState {
    SAGE_ASSET_STATE_INVALID = 0,
    SAGE_ASSET_STATE_LOADING = 1,
    SAGE_ASSET_STATE_READY = 2,
    SAGE_ASSET_STATE_FAILED = 3
} SageAssetState;

typedef enum SagePackCompression {
    SAGE_PACK_COMP_NONE = 0,
    SAGE_PACK_COMP_LZ4 = 1,
    SAGE_PACK_COMP_ZSTD = 2,
    SAGE_PACK_COMP_MESHOPT = 3
} SagePackCompression;

typedef enum SagePack2Flags {
    SAGE_PACK2_FLAG_HAS_TRAILER = 1u << 0,
    SAGE_PACK2_FLAG_IS_PATCH = 1u << 1
} SagePack2Flags;

typedef enum SagePack2EntryFlags {
    SAGE_PACK2_ENTRY_HAS_PHYSICAL = 1u << 0,
    SAGE_PACK2_ENTRY_HAS_BASE_GUARD = 1u << 1
} SagePack2EntryFlags;

typedef enum SagePack2ChunkFlags {
    SAGE_PACK2_CHUNK_PHYSICAL = 1u << 0
} SagePack2ChunkFlags;

typedef enum SageAudioCodec {
    SAGE_AUDIO_CODEC_PCM_F32 = 0,
    SAGE_AUDIO_CODEC_QOA = 1
} SageAudioCodec;

typedef enum SageSchemaFieldType {
    SAGE_SCHEMA_FIELD_U32 = 1,
    SAGE_SCHEMA_FIELD_I32 = 2,
    SAGE_SCHEMA_FIELD_F32 = 3,
    SAGE_SCHEMA_FIELD_STR = 4 /* uint32_t offset into STRS section */
} SageSchemaFieldType;

/* =========================================================================
 * Pure-C99 Integrity, xxHash & Runtime Decompression (relibc / KUMO safe)
 * =========================================================================*/
uint32_t sage_crc32(const void* data, size_t size);
uint64_t sage_fnv1a64(const char* str);
uint64_t sage_xxh64(const void* data, size_t size, uint64_t seed);
uint64_t sage_xxh64_str(const char* str);
uint32_t sage_xxh32(const void* data, size_t size, uint32_t seed);

size_t sage_lz4_compress_bound(size_t input_size);
size_t sage_lz4_compress(const void* src, size_t src_size, void* dst, size_t dst_capacity);
size_t sage_lz4_decompress(const void* src, size_t src_size, void* dst, size_t expected_size);
size_t sage_zstd_decompress(const void* src, size_t src_size, void* dst, size_t expected_size);

/* =========================================================================
 * On-Disk Binary Headers — SAGEPAK1 (v1 compat) & SAGEPAK2 (v2)
 * =========================================================================*/
typedef struct SagePackHeader {
    char magic[8];
    uint32_t version;
    uint32_t flags;
    uint32_t entry_count;
    uint32_t reserved;
    uint64_t toc_offset;
    uint64_t total_size;
} SagePackHeader;

typedef struct SagePackTocEntry {
    uint64_t path_hash;
    char path[48];
    uint32_t asset_type;
    uint32_t compression;
    uint64_t data_offset;
    uint64_t compressed_size;
    uint64_t uncompressed_size;
    uint32_t crc32;
    uint32_t reserved;
} SagePackTocEntry;

/* Exact 64-byte header for SAGEPAK2 containers. */
typedef struct SagePack2Header {
    char magic[8];           /* "SAGEPAK2" */
    uint32_t version;        /* 2 */
    uint32_t flags;          /* SagePack2Flags */
    uint64_t archive_id;     /* XXH64 fingerprint */
    uint32_t toc_offset;     /* 64 */
    uint32_t toc_bytes;      /* Hot TOC size (single upfront read) */
    uint64_t trailer_offset; /* Cold debug string trailer (0 if absent) */
    uint32_t trailer_bytes;
    uint32_t entry_count;
    uint32_t chunk_count;
    uint32_t page_alignment; /* 4096 */
    uint64_t total_size;
} SagePack2Header;

/* Stored in the Hot TOC in sorted path_hash order alongside uint64_t hashes[]. */
typedef struct SagePack2Entry {
    uint32_t asset_type;       /* SageAssetType */
    uint32_t flags;            /* SagePack2EntryFlags */
    uint32_t first_virt_chunk;
    uint32_t virt_chunk_count;
    uint32_t first_phys_chunk;
    uint32_t phys_chunk_count;
    uint32_t virt_size;
    uint32_t phys_size;
    uint64_t content_xxh64;
    uint64_t base_xxh64;       /* Non-zero on hash-guarded patch entries */
} SagePack2Entry;

typedef struct SagePack2Chunk {
    uint64_t file_offset;      /* Relative to start of this pack (or subpack slice) */
    uint32_t compressed_size;
    uint32_t uncompressed_size;
    uint16_t codec;            /* SagePackCompression */
    uint16_t flags;            /* SagePack2ChunkFlags */
    uint32_t xxh32;            /* Checksum of uncompressed bytes */
} SagePack2Chunk;

/* =========================================================================
 * On-Disk Asset Payload Headers (v1 + v2)
 * =========================================================================*/
typedef struct SageShaderAssetHeader {
    uint32_t stage;         /* SageGpuShaderStage */
    uint32_t flags;         /* Bit 0: FP16/relaxed-precision annotated */
    uint32_t spirv_bytes;   /* Multiple of 4 */
    uint32_t glsl330_bytes; /* Includes trailing NUL if > 0 */
    uint32_t essl310_bytes; /* Includes trailing NUL if > 0 */
    uint32_t reserved;
} SageShaderAssetHeader;

/* v1 texture header */
typedef struct SageTextureMipEntry {
    uint32_t width;
    uint32_t height;
    uint32_t rgba_offset;
    uint32_t rgba_size;
    uint32_t astc_offset;
    uint32_t astc_size;
} SageTextureMipEntry;

typedef struct SageTextureAssetHeader {
    uint32_t width;
    uint32_t height;
    uint32_t mip_count;
    uint32_t rgba_format;
    uint32_t astc_format;
    uint32_t flags;
} SageTextureAssetHeader;

/* v2 texture header (SAGETEX1): virtual resident mip-tail + physical high mips. */
typedef struct SageTexture2Mip {
    uint32_t width;
    uint32_t height;
    uint32_t in_physical; /* 0 = offset into virtual tail; 1 = offset into physical page */
    uint32_t rgba_offset;
    uint32_t rgba_size;
    uint32_t astc_offset;
    uint32_t astc_size;
    uint32_t bcn_offset;
    uint32_t bcn_size;
} SageTexture2Mip;

typedef struct SageTexture2Header {
    char magic[8];          /* "SAGETEX1" */
    uint32_t width;
    uint32_t height;
    uint32_t mip_count;
    uint32_t tail_first_mip;/* First mip resident in virtual tail (w,h <= 64) */
    uint32_t rgba_format;   /* SAGE_GPU_FORMAT_RGBA8_UNORM */
    uint32_t astc_format;   /* SAGE_GPU_FORMAT_ASTC_4x4_UNORM or UNDEFINED */
    uint32_t bcn_format;    /* SAGE_GPU_FORMAT_BC7_UNORM / BC1 / UNDEFINED */
    uint32_t flags;
} SageTexture2Header;

typedef struct SageMeshVertex {
    float position[3];
    float normal[3];
    float uv[2];
} SageMeshVertex;

/* v1 mesh header */
typedef struct SageMeshAssetHeader {
    uint32_t vertex_count;
    uint32_t index_count;
    float aabb_min[3];
    float aabb_max[3];
    float base_color_rgba[4];
    float metallic;
    float roughness;
    uint32_t flags;
    uint32_t reserved;
} SageMeshAssetHeader;

/* Optional SAGEMSH2 flags (bitmask in SageMesh2Header::flags; 0 = legacy v2 mesh). */
#define SAGE_MSH2_FLAG_HAS_SUBMESHES    (1u << 0)
#define SAGE_MSH2_FLAG_HAS_TRI_MAT_IDS  (1u << 1)
#define SAGE_MSH2_FLAG_HAS_MATERIAL_REF (1u << 2)

typedef struct SageMesh2Submesh {
    uint32_t first_index; /* Starting index inside LOD0 index buffer */
    uint32_t index_count; /* Multiple of 3 */
    uint32_t material_id; /* Index into companion SAGEMTL1 material array */
    uint32_t reserved;
} SageMesh2Submesh;

/* Follows SageMesh2Header in the virtual payload when SAGE_MSH2_FLAG_HAS_SUBMESHES is set. */
typedef struct SageMesh2MaterialExt {
    uint32_t submesh_count;      /* Count of SageMesh2Submesh records immediately following */
    uint32_t tri_mat_id_offset;  /* Physical page offset of uint16_t[tri_mat_id_count] */
    uint32_t tri_mat_id_count;   /* Number of LOD0 triangles (0 if HAS_TRI_MAT_IDS not set) */
    uint32_t material_count;     /* Number of unique materials referenced */
    char material_asset_path[SAGE_ASSET_PATH_CAPACITY]; /* Optional companion SAGEMTL1 vpath */
} SageMesh2MaterialExt;

/* v2 mesh header (SAGEMSH2): multi-LOD + meshlet counts + meshopt physical buffers. */
typedef struct SageMesh2Lod {
    uint32_t vertex_count;
    uint32_t index_count;
    uint32_t meshlet_count;
    uint32_t vb_offset;    /* Offset into physical page */
    uint32_t vb_comp_size; /* meshopt_encodeVertexBuffer bytes */
    uint32_t ib_offset;    /* Offset into physical page */
    uint32_t ib_comp_size; /* meshopt_encodeIndexBuffer bytes */
    float error_metric;
} SageMesh2Lod;

typedef struct SageMesh2Header {
    char magic[8]; /* "SAGEMSH2" */
    uint32_t lod_count;
    uint32_t vertex_stride;
    float aabb_min[3];
    float aabb_max[3];
    float base_color_rgba[4];
    float metallic;
    float roughness;
    uint32_t flags;
    uint32_t reserved;
    SageMesh2Lod lods[SAGE_ASSET_MAX_MESH_LODS];
} SageMesh2Header;

/* Pre-convolved Image-Based Lighting payload (SAGEIBL1):
 *   - Virtual page: header + RGBA16F cosine-convolved diffuse irradiance (e.g. 64x32)
 *   - Physical page: RGBA16F GGX prefiltered specular radiance mip chain (e.g. 128x64, 5 mips) */
typedef struct SageIblMipDesc {
    uint32_t width;
    uint32_t height;
    uint32_t data_offset; /* Byte offset into physical payload */
    uint32_t data_size;   /* width * height * 8 bytes (RGBA16F) */
    float roughness;      /* Perceptual roughness [0, 1] baked into this mip */
    uint32_t reserved;
} SageIblMipDesc;

typedef struct SageIblHeader {
    char magic[8];           /* "SAGEIBL1" */
    uint32_t version;        /* SAGE_IBL1_VERSION (1) */
    uint32_t flags;
    uint32_t irr_width;
    uint32_t irr_height;
    uint32_t irr_offset;     /* Offset into virtual payload (RGBA16F) */
    uint32_t irr_size;
    uint32_t rad_width;
    uint32_t rad_height;
    uint32_t rad_mip_count;  /* 1..SAGE_IBL1_MAX_MIPS */
    uint32_t reserved;
    SageIblMipDesc rad_mips[SAGE_IBL1_MAX_MIPS];
} SageIblHeader;

/* v1 single-stream audio header */
typedef struct SageAudioAssetHeader {
    uint32_t sample_rate_hz;
    uint32_t channels;
    uint32_t frame_count;
    uint32_t reserved;
} SageAudioAssetHeader;

/* v2 multi-stream seekable audio bank (SAGEAUD1) */
typedef struct SageAudioBankHeader {
    char magic[8]; /* "SAGEAUD1" */
    uint32_t stream_count;
    uint32_t flags;
    uint32_t peak_table_offset;   /* Virtual offset */
    uint32_t marker_table_offset; /* Virtual offset */
} SageAudioBankHeader;

typedef struct SageAudioStreamEntry {
    uint64_t name_hash; /* XXH64 of stream name */
    uint32_t codec;     /* SageAudioCodec */
    uint32_t sample_rate_hz;
    uint32_t channels;
    uint32_t frame_count;
    uint32_t loop_begin;
    uint32_t loop_end;
    float headroom_db;
    uint32_t data_offset;   /* Physical page offset */
    uint32_t data_size;
    uint32_t first_peak;    /* Index into uint16_t peak envelope table */
    uint32_t peak_count;
    uint32_t first_marker;  /* Index into SageAudioMarker table */
    uint32_t marker_count;
    uint32_t reserved;
} SageAudioStreamEntry;

typedef struct SageAudioMarker {
    uint32_t frame_index;
    uint32_t beat_index;
    uint64_t tag_hash;
} SageAudioMarker;

/* v2 self-describing IFF binary schema (SAGEBIN1) */
typedef struct SageSchemaIffChunk {
    char tag[4];
    uint32_t byte_size; /* Payload size following this 8-byte header */
} SageSchemaIffChunk;

typedef struct SageSchemaStructDesc {
    uint64_t name_hash;
    uint64_t layout_sig;
    uint32_t stride;
    uint32_t instance_count;
    uint32_t data_offset;   /* Byte offset into DATA section */
    uint32_t first_field;   /* Index into field array inside SCHM */
    uint32_t field_count;
    uint32_t reserved;
} SageSchemaStructDesc;

typedef struct SageSchemaFieldDesc {
    uint64_t name_hash;
    uint32_t offset;
    uint16_t field_type; /* SageSchemaFieldType */
    uint16_t reserved;
} SageSchemaFieldDesc;

/* =========================================================================
 * Borrowed Runtime Views (valid while asset handle is retained)
 * =========================================================================*/
typedef struct SageShaderAssetView {
    SageGpuShaderStage stage;
    uint32_t flags;
    const uint32_t* spirv_words;
    size_t spirv_word_count;
    const char* glsl330_source;
    const char* essl310_source;
} SageShaderAssetView;

typedef struct SageTextureAssetView {
    uint32_t width;
    uint32_t height;
    uint32_t mip_count;
    uint32_t tail_first_mip;
    uint32_t active_min_mip; /* Effective mip 0 after mip_bias / physical residency */
    SageGpuFormat rgba_format;
    SageGpuFormat astc_format;
    SageGpuFormat bcn_format;
    SageTexture2Mip mips[SAGE_ASSET_MAX_MIPS];
    const uint8_t* virtual_base;
    size_t virtual_size;
    const uint8_t* physical_base;
    size_t physical_size;
} SageTextureAssetView;

SageResult sage_asset_texture_get_mip(const SageTextureAssetView* view,
                                      uint32_t mip_level,
                                      SageGpuFormat format,
                                      const uint8_t** out_bytes,
                                      size_t* out_size);

typedef struct SageMeshAssetView {
    uint32_t vertex_count;
    uint32_t index_count;
    uint32_t lod_count;
    uint32_t meshlet_count;
    const SageMeshVertex* vertices;
    const uint32_t* indices;
    float aabb_min[3];
    float aabb_max[3];
    float base_color_rgba[4];
    float metallic;
    float roughness;
    SageMesh2Lod lods[SAGE_ASSET_MAX_MESH_LODS];
    /* Optional M15 per-submesh & per-triangle material stream (zero when absent). */
    uint32_t flags;
    uint32_t submesh_count;
    const SageMesh2Submesh* submeshes;
    uint32_t tri_material_id_count;
    const uint16_t* tri_material_ids;
    uint32_t material_count;
    char material_asset_path[SAGE_ASSET_PATH_CAPACITY];
} SageMeshAssetView;

typedef struct SageMaterialAssetView {
    uint32_t material_count;
    const SageMaterialDesc* materials; /* Borrowed SAGEMTL1 descriptors */
    const uint8_t* blob_bytes;         /* Raw SAGEMTL1 binary blob */
    size_t blob_size;
} SageMaterialAssetView;

typedef struct SageIblAssetView {
    uint32_t irr_width;
    uint32_t irr_height;
    const uint16_t* irr_rgba16f; /* Borrowed diffuse irradiance RGBA16F pixels (virtual) */
    size_t irr_bytes;
    uint32_t rad_width;
    uint32_t rad_height;
    uint32_t rad_mip_count;
    SageIblMipDesc rad_mips[SAGE_IBL1_MAX_MIPS];
    const uint8_t* physical_base; /* Borrowed physical radiance mip buffer */
    size_t physical_size;
} SageIblAssetView;

typedef struct SageColliderAssetView {
    uint32_t kind;            /* SagePhysBlobKind (Jolt mesh BVH or convex hull) */
    uint32_t vertex_count;
    uint32_t triangle_count;
    float aabb_min[3];
    float aabb_max[3];
    const uint8_t* blob_bytes; /* Borrowed SAGEPHY1 blob ready for sage_phys_body_add_baked() */
    size_t blob_size;
} SageColliderAssetView;

typedef struct SageAudioAssetView {
    uint32_t sample_rate_hz;
    uint32_t channels;
    uint32_t frame_count;
    const float* samples; /* Interleaved float32 PCM in [-1, 1]. */
} SageAudioAssetView;

typedef struct SageAudioBankView {
    uint32_t stream_count;
    const SageAudioStreamEntry* streams;
    const uint16_t* peaks;
    uint32_t peak_total;
    const SageAudioMarker* markers;
    uint32_t marker_total;
    const uint8_t* physical_base;
    size_t physical_size;
} SageAudioBankView;

SageResult sage_audio_bank_find_stream(const SageAudioBankView* bank,
                                       const char* stream_name,
                                       uint32_t* out_stream_index);

/*
 * Decodes up to `frame_count` frames starting at `start_frame` (O(1) slice seek
 * for QOA streams!) into caller-provided interleaved float32 buffer `out_pcm`
 * (size >= frame_count * channels floats).
 */
SageResult sage_audio_bank_decode_f32(const SageAudioBankView* bank,
                                      uint32_t stream_index,
                                      uint32_t start_frame,
                                      uint32_t frame_count,
                                      float* out_pcm,
                                      uint32_t* out_decoded_frames);

typedef struct SageSchemaView {
    uint32_t struct_count;
    const SageSchemaStructDesc* structs;
    uint32_t field_count;
    const SageSchemaFieldDesc* fields;
    const uint8_t* data_bytes;
    size_t data_size;
    const char* string_table;
    size_t string_table_size;
} SageSchemaView;

SageResult sage_schema_find_struct(const SageSchemaView* schema,
                                   const char* struct_name,
                                   uint32_t* out_struct_index);
SageResult sage_schema_read_f32(const SageSchemaView* schema,
                                uint32_t struct_index,
                                uint32_t instance_index,
                                const char* field_name,
                                float* out_value);
SageResult sage_schema_read_u32(const SageSchemaView* schema,
                                uint32_t struct_index,
                                uint32_t instance_index,
                                const char* field_name,
                                uint32_t* out_value);
SageResult sage_schema_read_str(const SageSchemaView* schema,
                                uint32_t struct_index,
                                uint32_t instance_index,
                                const char* field_name,
                                const char** out_str);

/* =========================================================================
 * Asset Manager (Generational Handles, Refcounting, Async, Hot Reload,
 * Virtual/Physical Residency, Nested Sub-Packs & Hash-Guarded Patches)
 * =========================================================================*/
typedef struct SageAssetManager SageAssetManager;

typedef void (*SageAssetLoadCallback)(SageAssetManager* manager,
                                      SageAssetHandle handle,
                                      SageResult status,
                                      void* user_data);

typedef struct SageAssetManagerConfig {
    uint32_t max_assets; /* 0 selects 256. */
    SageJobPool* job_pool;
    uint32_t texture_mip_bias; /* 0..3 global high-mip clamp (128 MiB budget knob) */
} SageAssetManagerConfig;

SageAssetManagerConfig sage_asset_manager_config_default(void);
SageAssetManager* sage_asset_manager_create(const SageAssetManagerConfig* config,
                                            const SageAllocator* allocator);
void sage_asset_manager_destroy(SageAssetManager* manager);

/* Mounts a SAGEPAK1 or SAGEPAK2 archive strictly through `vfs`. */
SageResult sage_asset_mount_pack(SageAssetManager* manager,
                                 const SageVfs* vfs,
                                 const char* pack_path);

/*
 * Zero-copy nested sub-pack mount: locates an uncompressed 4 KiB-aligned
 * SAGE_ASSET_SUBPACK entry in any already-mounted pack and mounts it as a
 * direct VFS slice without copying bytes.
 */
SageResult sage_asset_mount_subpack(SageAssetManager* manager,
                                    const char* subpack_entry_path);

/*
 * Mounts a hash-guarded SAGEPAK2 patch archive: verifies every entry carrying
 * SAGE_PACK2_ENTRY_HAS_BASE_GUARD matches an already-mounted base entry's
 * content_xxh64. Fails closed with SAGE_ERR_CORRUPT on any version mismatch.
 */
SageResult sage_asset_mount_patch(SageAssetManager* manager,
                                  const SageVfs* vfs,
                                  const char* patch_pack_path);

/* Unmounts the most recently mounted pack matching `pack_path`. */
SageResult sage_asset_unmount_pack(SageAssetManager* manager,
                                   const char* pack_path);

/* Read-only mounted pack & cold-trailer enumeration (S2 asset browser API). */
typedef struct SageAssetPackInfo {
    char pack_path[128];
    uint32_t version;     /* 1 = SAGEPAK1, 2 = SAGEPAK2 */
    uint32_t entry_count;
    uint32_t chunk_count;
    uint32_t flags;       /* SAGE_PACK2_FLAG_* */
    uint64_t archive_id;
    uint64_t total_size;
    int32_t has_trailer;  /* 1 if cold debug string trailer is present */
    int32_t is_subpack;   /* 1 if zero-copy nested subpack slice */
} SageAssetPackInfo;

typedef struct SageAssetPackEntryInfo {
    char path[SAGE_ASSET_PATH_CAPACITY]; /* Unhashed path from cold trailer (or "" if stripped) */
    uint64_t path_hash;                  /* XXH64 (v2) or FNV1a-64 (v1) */
    uint64_t content_xxh64;              /* Content XXH64 (v2) or CRC32 (v1) */
    uint64_t asset_guid_lo;              /* Deterministic 128-bit persistent asset GUID */
    uint64_t asset_guid_hi;
    SageAssetType asset_type;
    uint32_t flags;                      /* SAGE_PACK2_ENTRY_* */
    uint32_t virt_size;
    uint32_t phys_size;
    uint32_t pack_index;
} SageAssetPackEntryInfo;

/* Return 0 to continue enumeration, non-zero to stop early. */
typedef int (*SageAssetEnumCallback)(const SageAssetPackEntryInfo* info, void* user_data);

uint32_t sage_asset_pack_count(const SageAssetManager* manager);
SageResult sage_asset_pack_info(const SageAssetManager* manager,
                                uint32_t pack_index,
                                SageAssetPackInfo* out_info);
/* Pass pack_index == UINT32_MAX to enumerate entries across all mounted packs. */
uint32_t sage_asset_enumerate_entries(const SageAssetManager* manager,
                                      uint32_t pack_index,
                                      SageAssetEnumCallback callback,
                                      void* user_data);
SageResult sage_asset_entry_info(const SageAssetManager* manager,
                                 const char* path,
                                 SageAssetPackEntryInfo* out_info);

void sage_asset_set_texture_mip_bias(SageAssetManager* manager, uint32_t mip_bias);
uint32_t sage_asset_get_texture_mip_bias(const SageAssetManager* manager);

void sage_asset_set_hot_reload_vfs(SageAssetManager* manager, const SageVfs* hot_vfs);
uint32_t sage_asset_check_hot_reload(SageAssetManager* manager);
/* Forces an immediate reload of one live asset handle from mounted packs / hot VFS. */
SageResult sage_asset_reload(SageAssetManager* manager, SageAssetHandle handle);

SageResult sage_asset_load(SageAssetManager* manager,
                           const char* path,
                           SageAssetType expected_type,
                           SageAssetHandle* out_handle);

SageResult sage_asset_load_async(SageAssetManager* manager,
                                 const char* path,
                                 SageAssetType expected_type,
                                 SageAssetLoadCallback callback,
                                 void* user_data,
                                 SageAssetHandle* out_handle);

uint32_t sage_asset_poll_async(SageAssetManager* manager);

/* Evicts / reloads the physical (GPU/bulk) pages of an asset independently of its virtual page. */
SageResult sage_asset_evict_physical(SageAssetManager* manager, SageAssetHandle handle);
SageResult sage_asset_ensure_physical(SageAssetManager* manager, SageAssetHandle handle);
size_t sage_asset_physical_bytes_resident(const SageAssetManager* manager);

SageResult sage_asset_retain(SageAssetManager* manager, SageAssetHandle handle);
SageResult sage_asset_release(SageAssetManager* manager, SageAssetHandle handle);

SageAssetState sage_asset_state(const SageAssetManager* manager, SageAssetHandle handle);
SageAssetType sage_asset_type(const SageAssetManager* manager, SageAssetHandle handle);
uint32_t sage_asset_refcount(const SageAssetManager* manager, SageAssetHandle handle);
uint32_t sage_asset_reload_generation(const SageAssetManager* manager, SageAssetHandle handle);
const char* sage_asset_path(const SageAssetManager* manager, SageAssetHandle handle);

/* Typed read-only accessors (valid while asset state is READY and handle is live). */
SageResult sage_asset_get_blob(const SageAssetManager* manager,
                               SageAssetHandle handle,
                               const uint8_t** out_bytes,
                               size_t* out_size);
SageResult sage_asset_get_shader(const SageAssetManager* manager,
                                 SageAssetHandle handle,
                                 SageShaderAssetView* out_view);
SageResult sage_asset_get_texture(const SageAssetManager* manager,
                                  SageAssetHandle handle,
                                  SageTextureAssetView* out_view);
SageResult sage_asset_get_mesh(const SageAssetManager* manager,
                               SageAssetHandle handle,
                               SageMeshAssetView* out_view);
SageResult sage_asset_decode_mesh_lod(const SageAssetManager* manager,
                                      SageAssetHandle handle,
                                      uint32_t lod_index,
                                      const SageAllocator* allocator,
                                      SageMeshVertex** out_vertices,
                                      uint32_t* out_vertex_count,
                                      uint32_t** out_indices,
                                      uint32_t* out_index_count);
SageResult sage_asset_get_audio(const SageAssetManager* manager,
                                SageAssetHandle handle,
                                SageAudioAssetView* out_view);
SageResult sage_asset_get_audio_bank(const SageAssetManager* manager,
                                     SageAssetHandle handle,
                                     SageAudioBankView* out_view);
SageResult sage_asset_get_schema(const SageAssetManager* manager,
                                 SageAssetHandle handle,
                                 SageSchemaView* out_view);
SageResult sage_asset_get_collider(const SageAssetManager* manager,
                                   SageAssetHandle handle,
                                   SageColliderAssetView* out_view);
SageResult sage_asset_get_material(const SageAssetManager* manager,
                                   SageAssetHandle handle,
                                   SageMaterialAssetView* out_view);
/* Upserts all SAGEMTL1 descriptors from a loaded SAGE_ASSET_MATERIAL into `lib`. */
SageResult sage_asset_load_materials_into_lib(const SageAssetManager* manager,
                                              SageAssetHandle handle,
                                              SageMaterialLib* lib,
                                              uint32_t* out_loaded_count);
SageResult sage_asset_get_ibl(const SageAssetManager* manager,
                              SageAssetHandle handle,
                              SageIblAssetView* out_view);

SageResult sage_asset_fill_gpu_shader_desc(const SageShaderAssetView* view,
                                           SageGpuInkFragmentFn optional_ink_fn,
                                           const void* ink_user_data,
                                           SageGpuShaderDesc* out_desc);

/* =========================================================================
 * Deterministic Scene Serialization (SageWorld <-> Binary Snapshot)
 * =========================================================================*/
SageResult sage_scene_serialize(SageWorld* world,
                                const SageAllocator* allocator,
                                uint8_t** out_bytes,
                                size_t* out_size);

SageResult sage_scene_deserialize(const uint8_t* bytes,
                                  size_t size,
                                  SageWorld* world,
                                  SagePhysicsWorld* physics,
                                  uint32_t* out_entity_count);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_ASSET_H */
