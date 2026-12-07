/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE Bistro Binary Scene Container (SAGEBST1).
 *
 * Shared pure-C99 POD header used by both the offline host baker
 * (tools/sage_bistro_bake.cpp) and the runtime benchmark demo
 * (examples/bistro_demo.cpp, loaded exclusively through SageVfs + sage_lz4).
 */
#ifndef SAGE_BISTRO_FORMAT_H
#define SAGE_BISTRO_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_BISTRO_MAGIC "SAGEBST1"
#define SAGE_BISTRO_VERSION_V2 2u
#define SAGE_BISTRO_VERSION 3u
#define SAGE_BISTRO_MAX_CAMERAS 4u
#define SAGE_BISTRO_MAX_LIGHTS 16u

#define SAGE_BISTRO_TEX_FLAG_ALPHA_CUTOUT (1u << 0)
#define SAGE_BISTRO_TEX_FLAG_ORM          (1u << 1)
#define SAGE_BISTRO_TEX_FLAG_NORMAL       (1u << 2)

typedef struct SageBistroCameraDesc {
    char name[32];
    float position[3];
    float target[3];
    float up[3];
    float fov_y_degrees;
} SageBistroCameraDesc;

typedef struct SageBistroLightDesc {
    float position[3];
    float radius;
    float color[3];
    float intensity;
} SageBistroLightDesc;

typedef struct SageBistroHeader {
    char magic[8];
    uint32_t version;
    uint32_t texture_count;
    uint32_t mesh_count;
    uint32_t camera_count;
    uint32_t light_count;
    uint32_t total_vertices;
    uint32_t total_triangles;
    float aabb_min[3];
    float aabb_max[3];
    /* Optional equirectangular RGBA16F HDR environment map (IBL + sky dome) */
    uint32_t env_width;
    uint32_t env_height;
    uint64_t env_data_offset;
    uint32_t env_compressed_size;
    uint32_t env_uncompressed_size;
    SageBistroCameraDesc cameras[SAGE_BISTRO_MAX_CAMERAS];
    SageBistroLightDesc lights[SAGE_BISTRO_MAX_LIGHTS];
    /* M15 (v3+): Optional LZ4-compressed SAGEMTL1 physically tagged material table */
    uint64_t mat_data_offset;
    uint32_t mat_compressed_size;
    uint32_t mat_uncompressed_size;
    uint32_t mat_count;
} SageBistroHeader;

/* Exact byte size of v2 SageBistroHeader before v3 SAGEMTL1 fields were appended. */
#define SAGE_BISTRO_HEADER_V2_SIZE ((size_t)offsetof(SageBistroHeader, mat_data_offset))

typedef struct SageBistroTextureEntry {
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t reserved;
    uint64_t data_offset;
    uint32_t compressed_size;
    uint32_t uncompressed_size;
} SageBistroTextureEntry;

typedef struct SageBistroMeshEntry {
    char name[64];
    uint32_t vertex_count;
    uint32_t index_count;
    int32_t albedo_tex_index;
    int32_t orm_tex_index;
    int32_t normal_tex_index;
    float base_color[4];
    float metallic;
    float roughness;
    float emissive;
    float ao;
    float alpha_cutoff;
    int32_t cast_shadow;
    float aabb_min[3];
    float aabb_max[3];
    uint64_t vb_offset;
    uint32_t vb_compressed_size;
    uint32_t vb_uncompressed_size;
    uint64_t ib_offset;
    uint32_t ib_compressed_size;
    uint32_t ib_uncompressed_size;
} SageBistroMeshEntry;

#ifdef __cplusplus
}
#endif

#endif /* SAGE_BISTRO_FORMAT_H */
