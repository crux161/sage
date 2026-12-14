/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE Incremental Offline Asset Compiler & SAGEPAK2 Builder (libsage_pack).
 *
 * Host-only pure C99 public API (never linked into KUMO or exported game
 * runtimes). Safely coexists with runtime libsage_asset.a in the same process
 * with zero duplicate codec symbols.
 *
 * Features:
 *   - Dependency & XXH64/mtime incremental cache (rebuild only dirty entries)
 *   - Shader #include scanning & glTF external .bin/texture URI tracking
 *   - Texture cooking (PNG/JPEG/TGA/HDR -> ASTC 4x4 + BC7 + RGBA8 mip-tail)
 *   - Mesh optimization & LOD/meshlet cooking (SAGEMSH2)
 *   - Offline Jolt collider baking (SAGEPHY1)
 *   - Physically based material libraries (.mat.ini & glTF KHR_materials_* -> SAGEMTL1)
 *   - Precomputed 32x32 RGBA16F GGX DFG + Kulla-Conty + Charlie sheen LUTs (SAGETEX1)
 *   - Multi-stream seekable QOA audio banks (SAGEAUD1)
 *   - Typed INI -> self-describing IFF binary schemas (SAGEBIN1)
 *   - Lightweight delta .sagepack patch overlays consumable by
 *     sage_asset_mount_patch()
 *   - Structured diagnostics, progress/cancellation hooks & explicit glslc path
 */
#ifndef SAGE_PACK_H
#define SAGE_PACK_H

#include <stddef.h>
#include <stdint.h>

#include "sage_ecs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SagePackContext SagePackContext;

typedef enum SagePackLogSeverity {
    SAGE_PACK_LOG_INFO = 0,
    SAGE_PACK_LOG_WARN = 1,
    SAGE_PACK_LOG_ERROR = 2
} SagePackLogSeverity;

typedef void (*SagePackDiagFn)(SagePackLogSeverity severity,
                               const char* file,
                               uint32_t line,
                               const char* message,
                               void* user_data);

/* Return 0 to continue, non-zero to cancel an in-flight build cleanly. */
typedef int (*SagePackProgressFn)(uint32_t completed,
                                  uint32_t total,
                                  const char* current_asset,
                                  void* user_data);

typedef struct SagePackConfig {
    /* Optional directory for incremental dependency/cooked-blob cache (NULL = no cache). */
    const char* cache_dir;
    /* Explicit path to glslc compiler binary (NULL/empty falls back to "glslc" on PATH). */
    const char* glslc_path;
    /* Worker thread count for parallel entry cooking (0 = single-threaded). */
    uint32_t worker_threads;
    /* Nonzero writes cold debug string trailer into SAGEPAK2 (default 1). */
    int32_t write_debug_trailer;
    /* S4: nonzero strips the optional META chunk from cooked SAGEBIN1 schema
     * payloads (shipping / KUMO packs: zero runtime reflection overhead). */
    int32_t strip_meta;
    SagePackDiagFn diag_fn;
    void* diag_user_data;
    SagePackProgressFn progress_fn;
    void* progress_user_data;
} SagePackConfig;

typedef struct SagePackAudioItem {
    const char* name;      /* Logical stream name inside the SAGEAUD1 bank */
    const char* file_path; /* Source WAV/FLAC/MP3/OGG path decoded via miniaudio */
} SagePackAudioItem;

typedef struct SagePackBuildStats {
    uint32_t total_entries;
    uint32_t rebuilt_entries;
    uint32_t cached_entries;
    uint32_t emitted_entries; /* For delta patches: count of modified entries emitted */
    uint32_t chunk_count;
    uint64_t raw_payload_bytes;
    uint64_t compressed_payload_bytes;
    uint64_t output_file_bytes;
    int32_t cancelled;
} SagePackBuildStats;

typedef struct SagePackBudgetReport {
    uint32_t texture_count;
    uint32_t subpack_count;
    uint64_t rgba_bytes[4]; /* Indexed by mip_bias 0..3 */
    uint64_t astc_bytes[4];
    uint64_t bc7_bytes[4];
    /* M15: SAGEMTL1 material libraries & precomputed BSDF LUTs */
    uint32_t material_asset_count;
    uint32_t material_record_count;
    uint64_t material_bytes;
    uint32_t lut_count;
    uint64_t lut_bytes;
    /* M16: SAGEIBL1 convolved HDRI irradiance + GGX radiance maps */
    uint32_t ibl_count;
    uint64_t ibl_bytes;
} SagePackBudgetReport;

SagePackConfig sage_pack_config_default(void);
SagePackContext* sage_pack_context_create(const SagePackConfig* config);
void sage_pack_context_destroy(SagePackContext* ctx);
void sage_pack_context_clear(SagePackContext* ctx);

/* Entry registration API (returns SAGE_OK or SAGE_ERR_ARGUMENT). */
SageResult sage_pack_add_shader(SagePackContext* ctx,
                                const char* vpath,
                                const char* stage, /* "vert", "frag", "comp", "comp_rq" */
                                const char* glsl450_path,
                                const char* glsl330_path,
                                const char* essl310_path);
SageResult sage_pack_add_texture(SagePackContext* ctx,
                                 const char* vpath,
                                 const char* image_path);
SageResult sage_pack_add_mesh(SagePackContext* ctx,
                              const char* vpath,
                              const char* gltf_path);
/* S7 raw authoring-data seams (libsage_author exports). `vertices` is
 * vertex_count SageMeshVertex records (position[3], normal[3], uv[2]); LOD
 * generation and compression stay in libsage_pack. */
SageResult sage_pack_add_mesh_raw(SagePackContext* ctx, const char* vpath,
                                  const float* vertices, uint32_t vertex_count,
                                  const uint32_t* indices, uint32_t index_count);
/* Raw mesh seam with explicit LOD-chain length: max_lods=1 skips the auto-
 * simplified LOD1 (pre-batched geometry whose LODs are separate assets). */
SageResult sage_pack_add_mesh_raw_lod(SagePackContext* ctx, const char* vpath,
                                      const float* vertices, uint32_t vertex_count,
                                      const uint32_t* indices, uint32_t index_count,
                                      uint32_t max_lods);
SageResult sage_pack_add_texture_raw(SagePackContext* ctx, const char* vpath,
                                     const uint8_t* rgba8, uint32_t width, uint32_t height);
/* Packs a pre-serialized SAGEBIN1 scene blob with the SCENE asset type. */
SageResult sage_pack_add_scene(SagePackContext* ctx, const char* vpath, const char* file_path);
SageResult sage_pack_add_collider_mesh(SagePackContext* ctx,
                                       const char* vpath,
                                       const char* source_path);
SageResult sage_pack_add_collider_hull(SagePackContext* ctx,
                                       const char* vpath,
                                       const char* source_path);
/* M19 Tier B: Offline volumetric convex decomposition -> SAGEPHY1 v2 compound hulls. */
SageResult sage_pack_add_collider_dynamic(SagePackContext* ctx,
                                          const char* vpath,
                                          const char* source_path,
                                          uint32_t max_hulls);
SageResult sage_pack_add_audio_bank(SagePackContext* ctx,
                                    const char* vpath,
                                    const SagePackAudioItem* items,
                                    uint32_t item_count);
SageResult sage_pack_add_schema(SagePackContext* ctx,
                                const char* vpath,
                                const char* ini_path);
/* S2: packs a pre-built SAGEBIN1 schema blob (multi-instance tables authored
 * by host bakers) with the SCHEMA asset type; compression stays in sage_pack. */
SageResult sage_pack_add_schema_raw(SagePackContext* ctx,
                                    const char* vpath,
                                    const uint8_t* bin1_bytes,
                                    size_t byte_size);
SageResult sage_pack_add_blob(SagePackContext* ctx,
                              const char* vpath,
                              const char* file_path);
/* W5 / Ω6: packs a compiled SAGEWAK1 script container as SAGE_ASSET_SCRIPT (15). */
SageResult sage_pack_add_script(SagePackContext* ctx,
                                const char* vpath,
                                const char* wak_file_path);
SageResult sage_pack_add_script_raw(SagePackContext* ctx,
                                    const char* vpath,
                                    const uint8_t* wak1_bytes,
                                    size_t byte_size);
/* W5 / Ω6: enumerates registered pack entries (with S3 TRG2 GUIDs) and emits
 * a deterministic assets.digest.waka (and optional assets.index.json). */
SageResult sage_pack_write_waka_assets_digest(const SagePackContext* ctx,
                                              const char* out_digest_path,
                                              const char* out_index_json_path);
/* Validates a compiled SAGEVDB1 cache and packs it for ranged playback. */
SageResult sage_pack_add_volume(SagePackContext* ctx, const char* vpath,
                                const char* file_path);
SageResult sage_pack_add_pong_scene(SagePackContext* ctx,
                                    const char* vpath);
SageResult sage_pack_add_subpack(SagePackContext* ctx,
                                 const char* vpath,
                                 const char* subpack_path);
/* Compiles a .mat.ini library OR glTF 2.0 (.gltf/.glb) KHR_materials_* into SAGEMTL1. */
SageResult sage_pack_add_material(SagePackContext* ctx,
                                  const char* vpath,
                                  const char* source_path);
/* Pre-bakes a 32x32 RGBA16F GGX DFG + Kulla-Conty + Charlie sheen LUT (SAGETEX1 virtual). */
SageResult sage_pack_add_bsdf_lut(SagePackContext* ctx,
                                  const char* vpath);
/* Pre-bakes a 32x32 RGBA16F Pre-Integrated Burley Curvature SSS LUT (SAGETEX1 virtual). */
SageResult sage_pack_add_sss_lut(SagePackContext* ctx,
                                 const char* vpath);
/*
 * S2L (SAGE Shader Language) single-source shader compiler:
 * Compiles one `.s2l` source file (with optional comma-separated `KEY=VAL`
 * defines) offline into Vulkan SPIR-V, OpenGL 3.3 Core GLSL 330, and
 * OpenGL ES 3.1 ESSL 310 inside a single SAGE_ASSET_SHADER entry.
 */
SageResult sage_pack_add_s2l_shader(SagePackContext* ctx,
                                    const char* vpath,
                                    const char* stage, /* "vert", "frag", "comp" */
                                    const char* s2l_path,
                                    const char* defines_csv);

/* Target backend dialect for sage_pack_transpile_s2l(). */
typedef enum SageS2lTarget {
    SAGE_S2L_TARGET_VULKAN_450 = 0,
    SAGE_S2L_TARGET_GLSL_330   = 1,
    SAGE_S2L_TARGET_ESSL_310   = 2
} SageS2lTarget;

/* Transpiles an in-memory S2L source string to GLSL 450 / GLSL 330 / ESSL 310.
 * Writes NUL-terminated output into `out_buf` (returns SAGE_ERR_LIMIT if cap too small). */
SageResult sage_pack_transpile_s2l(const char* s2l_source,
                                   const char* stage,
                                   SageS2lTarget target,
                                   const char* defines_csv,
                                   char* out_buf,
                                   size_t out_cap,
                                   size_t* out_len);

/*
 * Offline HDRI -> Image-Based Lighting (SAGEIBL1) baker:
 * `source_spec` may be an equirectangular `.hdr` file path OR
 * `"procedural:studio"` / `"procedural:outdoor"`.
 * Emits convolved diffuse irradiance (64x32 RGBA16F, virtual) + 5-mip GGX
 * prefiltered specular radiance (128x64 RGBA16F, physical).
 */
SageResult sage_pack_add_ibl(SagePackContext* ctx,
                             const char* vpath,
                             const char* source_spec);

/*
 * M24: Offline SAGEPRB1 irradiance probe volume baker.
 * `spec_path` is a small INI describing the source scene(s) — glTF/GLB, OBJ or
 * a baked SAGEBST1 Bistro scene — the probe grid bounds/resolution, bake
 * reference sky/sun, and path-tracing quality. The bake runs through
 * sage_rt's CPU reference tier; the resulting volume packs as
 * SAGE_ASSET_PROBE for streaming with sage_stream cells.
 */
SageResult sage_pack_add_probe(SagePackContext* ctx,
                               const char* vpath,
                               const char* spec_path);

/* M34 host build services. Explicit GUIDs survive virtual-path renames and are
 * also used by the Waka digest. Setting units scales static glTF mesh positions
 * into meters; axes remain glTF RH/Y-up, material indices/factors are preserved.
 * Skins, animation and morph targets require a separate adapter and are rejected.
 * Call setters after registration. Zero GUIDs and nonpositive/nonfinite scales
 * fail. Existing registration APIs retain vpath-derived GUIDs by default. */
SageResult sage_pack_set_asset_guid(SagePackContext* ctx, const char* vpath,
                                    uint64_t guid_lo, uint64_t guid_hi);
SageResult sage_pack_set_mesh_units(SagePackContext* ctx, const char* vpath,
                                    float units_to_meters);
SageResult sage_pack_add_shader_binary(SagePackContext* ctx, const char* vpath,
                                       const char* stage, const char* spirv_path,
                                       const char* glsl330_path, const char* essl310_path);

/* Imports flat cooked entries, preserving types, GUIDs and both payload streams.
 * Requires a complete non-patch SAGEPAK2 with a TRG2 trailer. Validates bounds,
 * stream sizes, codecs, chunk checksums, path hashes and entry content hashes.
 * Decoded payload is limited to 1 GiB per archive. Registration is transactional.
 * Shared caches are trusted build infrastructure, not an authentication boundary. */
SageResult sage_pack_add_cooked(SagePackContext* ctx, const char* pack_path);
SageResult sage_pack_validate(const char* pack_path);

/*
 * Incrementally cooks any dirty entries (reusing cache_dir hits) and writes a
 * complete SAGEPAK2 archive to `output_pack_path`. If `optional_patch_base_path`
 * is non-NULL, attaches base_xxh64 guards from that base archive.
 */
SageResult sage_pack_build(SagePackContext* ctx,
                           const char* output_pack_path,
                           const char* optional_patch_base_path,
                           SagePackBuildStats* out_stats);

/*
 * Incrementally cooks dirty entries and emits a lightweight hash-guarded delta
 * SAGEPAK2 patch archive containing ONLY entries whose content_xxh64 differs
 * from `base_pack_path` (directly mountable via sage_asset_mount_patch()).
 */
SageResult sage_pack_build_delta_patch(SagePackContext* ctx,
                                       const char* base_pack_path,
                                       const char* output_patch_path,
                                       SagePackBuildStats* out_stats);

/* Audits texture VRAM footprints across mip_bias 0..3 inside a SAGEPAK2 file. */
SageResult sage_pack_audit_budget(const char* pack_path,
                                  SagePackBudgetReport* out_report);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PACK_H */
