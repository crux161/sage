/*
 * SAGE M13 Tier 2 · Arm Immortalis-G720 & Desktop Vulkan Hardware RT (sage_rt_vk_hw.c).
 *
 * Pure C99, zero OS/stdio/C++ dependencies, KUMO/relibc safe:
 *   - Shared scene triangle tessellator (sage_rt_hw_tessellate_scene) producing
 *     pooled triangle vertex/index buffers + per-triangle material tables for
 *     both VK_KHR_acceleration_structure and Metal 3 MTLAccelerationStructure
 *   - Pooled BLAS/TLAS memory budget accounting against KUMO's 128 MiB ceiling
 *   - Auto-activates ONLY when SageGpuInfo::has_ray_query == 1 (Arm Immortalis-G720
 *     or desktop Vulkan RTX/RDNA2+); returns NULL cleanly on Mali-G610 / MoltenVK
 *     without VK_KHR_ray_query so SAGE_RT_BACKEND_AUTO falls back to Metal / VK Compute.
 *   - Also implements quantitative RMSE & PSNR-dB visual parity verification.
 */
#include "sage/sage_rt_hw.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void v3_sub(const float a[3], const float b[3], float o[3]) {
    o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2];
}

static void v3_cross(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

static void v3_norm(float v[3]) {
    float l = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
    else { v[0] = 0.0f; v[1] = 1.0f; v[2] = 0.0f; }
}

static void unpack_meta_hw(float packed, SageRtPrimType* out_type, float* out_metallic) {
    int t = (int)floorf(packed + 0.0001f);
    if (t < 0) t = 0;
    if (t > 2) t = 2;
    float frac = packed - (float)t;
    float met = frac * 2.0f;
    if (met < 0.0f) met = 0.0f; else if (met > 1.0f) met = 1.0f;
    *out_type = (SageRtPrimType)t;
    *out_metallic = met;
}

typedef struct TessBuilder {
    SageAllocator alloc;
    SageRtHwTriVertex* verts;
    uint32_t v_count, v_cap;
    uint32_t* indices;
    uint32_t i_count, i_cap;
    SageRtHwTriMeta* meta;
    uint32_t t_count, t_cap;
} TessBuilder;

static int tess_ensure(TessBuilder* b, uint32_t add_v, uint32_t add_t) {
    if (b->v_count + add_v > b->v_cap) {
        uint32_t nc = b->v_cap ? b->v_cap * 2u : 512u;
        while (nc < b->v_count + add_v) nc *= 2u;
        SageRtHwTriVertex* nv = (SageRtHwTriVertex*)sage_realloc(&b->alloc, b->verts, (size_t)nc * sizeof(*nv));
        if (!nv) return 0;
        b->verts = nv; b->v_cap = nc;
    }
    if (b->t_count + add_t > b->t_cap) {
        uint32_t nc = b->t_cap ? b->t_cap * 2u : 512u;
        while (nc < b->t_count + add_t) nc *= 2u;
        uint32_t* ni = (uint32_t*)sage_realloc(&b->alloc, b->indices, (size_t)nc * 3u * sizeof(uint32_t));
        SageRtHwTriMeta* nm = (SageRtHwTriMeta*)sage_realloc(&b->alloc, b->meta, (size_t)nc * sizeof(*nm));
        if (!ni || !nm) return 0;
        b->indices = ni; b->i_cap = nc * 3u;
        b->meta = nm; b->t_cap = nc;
    }
    return 1;
}

static int tess_push_tri(TessBuilder* b,
                         const float p0[3], const float p1[3], const float p2[3],
                         const float* override_nrm,
                         const float* sphere_geo_opt,
                         const SageRtPrimitive* src, float metallic) {
    if (!tess_ensure(b, 3u, 1u)) return 0;
    uint32_t base = b->v_count;
    memcpy(b->verts[base + 0u].pos, p0, sizeof(float) * 3u); b->verts[base + 0u].pad = 0.0f;
    memcpy(b->verts[base + 1u].pos, p1, sizeof(float) * 3u); b->verts[base + 1u].pad = 0.0f;
    memcpy(b->verts[base + 2u].pos, p2, sizeof(float) * 3u); b->verts[base + 2u].pad = 0.0f;
    b->v_count += 3u;

    b->indices[b->i_count++] = base + 0u;
    b->indices[b->i_count++] = base + 1u;
    b->indices[b->i_count++] = base + 2u;

    float n[3];
    if (override_nrm) {
        memcpy(n, override_nrm, sizeof(n));
    } else {
        float e1[3], e2[3];
        v3_sub(p1, p0, e1);
        v3_sub(p2, p0, e2);
        v3_cross(e1, e2, n);
    }
    v3_norm(n);

    SageRtHwTriMeta* m = &b->meta[b->t_count++];
    m->normal[0] = n[0]; m->normal[1] = n[1]; m->normal[2] = n[2]; m->normal[3] = src->v2[3];
    memcpy(m->albedo_rough, src->albedo_roughness, sizeof(float) * 4u);
    m->emissive_meta[0] = src->emissive_meta[0];
    m->emissive_meta[1] = src->emissive_meta[1];
    m->emissive_meta[2] = src->emissive_meta[2];
    m->emissive_meta[3] = metallic;
    if (sphere_geo_opt) {
        memcpy(m->sphere_geo, sphere_geo_opt, sizeof(float) * 4u);
    } else {
        memset(m->sphere_geo, 0, sizeof(float) * 4u);
    }
    return 1;
}

static int tess_push_box(TessBuilder* b, const SageRtPrimitive* pr, float metallic) {
    const float* mn = pr->v0;
    const float* mx = pr->v1;
    const float c[8][3] = {
        { mn[0], mn[1], mn[2] }, { mx[0], mn[1], mn[2] },
        { mx[0], mx[1], mn[2] }, { mn[0], mx[1], mn[2] },
        { mn[0], mn[1], mx[2] }, { mx[0], mn[1], mx[2] },
        { mx[0], mx[1], mx[2] }, { mn[0], mx[1], mx[2] }
    };
    const uint8_t f[6][4] = {
        { 0, 3, 2, 1 }, /* -Z */
        { 4, 5, 6, 7 }, /* +Z */
        { 0, 4, 7, 3 }, /* -X */
        { 1, 2, 6, 5 }, /* +X */
        { 0, 1, 5, 4 }, /* -Y */
        { 3, 7, 6, 2 }  /* +Y */
    };
    const float fn[6][3] = {
        { 0, 0, -1 }, { 0, 0, 1 }, { -1, 0, 0 },
        { 1, 0, 0 },  { 0, -1, 0 }, { 0, 1, 0 }
    };
    for (int i = 0; i < 6; ++i) {
        if (!tess_push_tri(b, c[f[i][0]], c[f[i][1]], c[f[i][2]], fn[i], NULL, pr, metallic)) return 0;
        if (!tess_push_tri(b, c[f[i][0]], c[f[i][2]], c[f[i][3]], fn[i], NULL, pr, metallic)) return 0;
    }
    return 1;
}

/* Tessellates a sphere into a high-precision UV grid (24 stacks x 36 slices) with analytic normal metadata */
static int tess_push_sphere(TessBuilder* b, const SageRtPrimitive* pr, float metallic) {
    const float cx = pr->v0[0], cy = pr->v0[1], cz = pr->v0[2], rad = pr->v0[3];
    const float sgeo[4] = { cx, cy, cz, rad };
    const int stacks = 24, slices = 36;
    for (int iy = 0; iy < stacks; ++iy) {
        float phi0 = (float)M_PI * (float)iy / (float)stacks;
        float phi1 = (float)M_PI * (float)(iy + 1) / (float)stacks;
        for (int ix = 0; ix < slices; ++ix) {
            float th0 = (float)(2.0 * M_PI) * (float)ix / (float)slices;
            float th1 = (float)(2.0 * M_PI) * (float)(ix + 1) / (float)slices;
            float p00[3] = { cx + rad * sinf(phi0) * cosf(th0), cy + rad * cosf(phi0), cz + rad * sinf(phi0) * sinf(th0) };
            float p10[3] = { cx + rad * sinf(phi1) * cosf(th0), cy + rad * cosf(phi1), cz + rad * sinf(phi1) * sinf(th0) };
            float p11[3] = { cx + rad * sinf(phi1) * cosf(th1), cy + rad * cosf(phi1), cz + rad * sinf(phi1) * sinf(th1) };
            float p01[3] = { cx + rad * sinf(phi0) * cosf(th1), cy + rad * cosf(phi0), cz + rad * sinf(phi0) * sinf(th1) };
            float mid_phi = 0.5f * (phi0 + phi1), mid_th = 0.5f * (th0 + th1);
            float sn[3] = { sinf(mid_phi) * cosf(mid_th), cosf(mid_phi), sinf(mid_phi) * sinf(mid_th) };
            if (iy > 0) {
                if (!tess_push_tri(b, p00, p10, p11, sn, sgeo, pr, metallic)) return 0;
            }
            if (iy + 1 < stacks) {
                if (!tess_push_tri(b, p00, p11, p01, sn, sgeo, pr, metallic)) return 0;
            }
        }
    }
    return 1;
}

SageResult sage_rt_hw_tessellate_scene(const SageRtScene* scene,
                                       const SageAllocator* allocator,
                                       SageRtHwMeshBlob* out_blob) {
    if (!scene || !out_blob) return SAGE_ERR_ARGUMENT;
    memset(out_blob, 0, sizeof(*out_blob));
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();

    uint32_t pcount = sage_rt_scene_primitive_count(scene);
    const SageRtPrimitive* prims = sage_rt_scene_primitives(scene);
    if (pcount == 0u || !prims) return SAGE_ERR_ARGUMENT;

    TessBuilder tb;
    memset(&tb, 0, sizeof(tb));
    tb.alloc = alloc;

    for (uint32_t i = 0u; i < pcount; ++i) {
        SageRtPrimType ptype;
        float metallic = 0.0f;
        unpack_meta_hw(prims[i].emissive_meta[3], &ptype, &metallic);
        int ok = 1;
        if (ptype == SAGE_RT_PRIM_TRIANGLE) {
            ok = tess_push_tri(&tb, prims[i].v0, prims[i].v1, prims[i].v2, NULL, NULL, &prims[i], metallic);
        } else if (ptype == SAGE_RT_PRIM_BOX) {
            ok = tess_push_box(&tb, &prims[i], metallic);
        } else {
            ok = tess_push_sphere(&tb, &prims[i], metallic);
        }
        if (!ok) {
            sage_free(&alloc, tb.verts);
            sage_free(&alloc, tb.indices);
            sage_free(&alloc, tb.meta);
            return SAGE_ERR_NOMEM;
        }
    }

    out_blob->allocator = alloc;
    out_blob->vertices = tb.verts;
    out_blob->vertex_count = tb.v_count;
    out_blob->indices = tb.indices;
    out_blob->index_count = tb.i_count;
    out_blob->tri_meta = tb.meta;
    out_blob->triangle_count = tb.t_count;
    /* Conservative BLAS + TLAS + scratch VRAM estimate (~128 B/tri on Valhall/RTU) */
    out_blob->estimated_blas_bytes =
        (uint64_t)tb.v_count * sizeof(SageRtHwTriVertex) +
        (uint64_t)tb.i_count * sizeof(uint32_t) +
        (uint64_t)tb.t_count * (sizeof(SageRtHwTriMeta) + 128u);
    return SAGE_OK;
}

void sage_rt_hw_mesh_blob_free(SageRtHwMeshBlob* blob) {
    if (!blob) return;
    SageAllocator alloc = blob->allocator;
    sage_free(&alloc, blob->vertices);
    sage_free(&alloc, blob->indices);
    sage_free(&alloc, blob->tri_meta);
    memset(blob, 0, sizeof(*blob));
}

/* =========================================================================
 * Tier 2 · Vulkan VK_KHR_acceleration_structure + VK_KHR_ray_query Backend
 * =========================================================================*/
typedef struct VkHwRtParams {
    float cam_pos[4];
    float cam_fwd[4];
    float cam_right[4];
    float cam_up[4];
    float sun_dir_fov[4];      /* xyz = sun_dir, w = fov_y_rad */
    float sun_color_aspect[4]; /* rgb = sun_color, w = aspect */
    float sky_zenith[4];
    float sky_horizon[4];
    float prev_vp[16];
    uint32_t dims[4];          /* x = w, y = h, z = frame_idx, w = flags */
    uint32_t mat_meta[4];      /* x = mat_count, y = max_bounces, z = enable_dispersion, w = scene_has_dispersion */
    uint32_t pt_meta[4];       /* x = total_spp, y = sample_offset, z = chunk_spp, w = flags */
} VkHwRtParams;

typedef struct VkHwRtBackend {
    SageAllocator allocator;
    SageGpuDevice* gpu;
    SageJobPool* job_pool;
    uint32_t width;
    uint32_t height;
    uint64_t vram_budget_bytes;
    SageRtHwMeshBlob blas_blob;
    SageGpuShader cs;
    SageGpuPipeline pipe;
    SageGpuAccelStruct tlas;
    SageGpuBuffer ssbo_tri_meta;
    SageGpuBuffer ssbo_verts;
    SageGpuBuffer ssbo_indices;
    SageGpuBuffer ssbo_materials;
    SageGpuBuffer ssbo_params;
    SageGpuBuffer ssbo_rad;
    SageGpuBuffer ssbo_norm;
    SageGpuBuffer ssbo_alb;
    SageGpuBuffer ssbo_mot;
    SageGpuBuffer ssbo_diff;
    SageGpuBuffer ssbo_spec;
    SageGpuBuffer ssbo_trans;
    SageGpuBuffer ssbo_diff_alb;
    SageGpuBuffer ssbo_spec_alb;
    float* scratch_mot;
    uint64_t blas_bytes_allocated;
    uint64_t frame_bytes_allocated;
    uint32_t uploaded_prims;
    uint32_t uploaded_nodes;
    uint32_t mat_count;
    int32_t has_dispersion;
    const SageRtScene* uploaded_scene;
    uint64_t uploaded_revision;
} VkHwRtBackend;

static void vk_hw_rt_destroy(void* impl);

static void* vk_hw_rt_create(const SageRtConfig* cfg, const SageAllocator* alloc) {
    if (!cfg || !cfg->gpu || cfg->width == 0u || cfg->height == 0u) return NULL;
    const SageShaderAssetView* rq_sh = cfg->rayquery_shader
        ? cfg->rayquery_shader
        : (cfg->preferred_backend == SAGE_RT_BACKEND_VK_HW_RQ ? cfg->compute_shader : NULL);
    if (!rq_sh || !rq_sh->spirv_words || rq_sh->spirv_word_count == 0u) {
        return NULL;
    }
    SageGpuInfo info;
    sage_gpu_device_info(cfg->gpu, &info);
    /* Auto-activates ONLY on Vulkan devices advertising VK_KHR_ray_query (Immortalis-G720 / RTX).
     * On Mali-G610 or MoltenVK without ray_query, returns NULL so AUTO selects Metal or VK Compute. */
    if (info.backend != SAGE_GPU_BACKEND_VULKAN || !info.has_ray_query) {
        return NULL;
    }

    VkHwRtBackend* bk = (VkHwRtBackend*)sage_calloc(alloc, 1u, sizeof(*bk));
    if (!bk) return NULL;
    bk->allocator = *alloc;
    bk->gpu = cfg->gpu;
    bk->job_pool = cfg->job_pool;
    bk->width = cfg->width;
    bk->height = cfg->height;
    bk->vram_budget_bytes = info.memory_budget_bytes ? info.memory_budget_bytes
                                                     : SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;

    SageGpuShaderDesc sd;
    memset(&sd, 0, sizeof(sd));
    sd.stage = SAGE_GPU_STAGE_COMPUTE;
    sd.spirv_words = rq_sh->spirv_words;
    sd.spirv_word_count = rq_sh->spirv_word_count;
    sd.entry_point = "main";
    if (sage_gpu_shader_create(bk->gpu, &sd, &bk->cs) != SAGE_OK) {
        vk_hw_rt_destroy(bk);
        return NULL;
    }

    SageGpuComputePipelineDesc pd;
    memset(&pd, 0, sizeof(pd));
    pd.compute_shader = bk->cs;
    pd.accel_struct_count = 1u;   /* binding 0: u_tlas */
    pd.storage_buffer_count = 12u; /* bindings 1..12 */
    if (sage_gpu_compute_pipeline_create(bk->gpu, &pd, &bk->pipe) != SAGE_OK) {
        vk_hw_rt_destroy(bk);
        return NULL;
    }

    size_t npix = (size_t)cfg->width * (size_t)cfg->height;
    size_t vec4_bytes = npix * 4u * sizeof(float);
    bk->scratch_mot = (float*)sage_calloc(alloc, npix * 4u, sizeof(float));
    if (!bk->scratch_mot) {
        vk_hw_rt_destroy(bk);
        return NULL;
    }

    SageGpuBufferDesc bd;
    memset(&bd, 0, sizeof(bd));
    bd.usage = SAGE_GPU_BUFFER_STORAGE;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    bd.size_bytes = sizeof(VkHwRtParams);
    if (sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_params) != SAGE_OK) {
        vk_hw_rt_destroy(bk);
        return NULL;
    }

    bd.size_bytes = (uint64_t)vec4_bytes;
    if (sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_rad) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_norm) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_alb) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_mot) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_diff) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_spec) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_trans) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_diff_alb) != SAGE_OK ||
        sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_spec_alb) != SAGE_OK) {
        vk_hw_rt_destroy(bk);
        return NULL;
    }

    SageMaterialGpu dummy_mat;
    SageMaterialDesc def = sage_material_desc_default();
    sage_material_pack_gpu(&def, &dummy_mat);
    bd.size_bytes = sizeof(SageMaterialGpu);
    bd.initial_data = &dummy_mat;
    if (sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_materials) != SAGE_OK) {
        vk_hw_rt_destroy(bk);
        return NULL;
    }

    bk->frame_bytes_allocated = (uint64_t)vec4_bytes * 9u + sizeof(VkHwRtParams) + sizeof(SageMaterialGpu);
    return bk;
}

static void vk_hw_rt_destroy(void* impl) {
    VkHwRtBackend* bk = (VkHwRtBackend*)impl;
    if (!bk) return;
    if (bk->gpu) {
        if (bk->tlas) sage_gpu_tlas_destroy(bk->gpu, bk->tlas);
        if (bk->pipe) sage_gpu_pipeline_destroy(bk->gpu, bk->pipe);
        if (bk->cs) sage_gpu_shader_destroy(bk->gpu, bk->cs);
        if (bk->ssbo_tri_meta) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_tri_meta);
        if (bk->ssbo_verts) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_verts);
        if (bk->ssbo_indices) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_indices);
        if (bk->ssbo_materials) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_materials);
        if (bk->ssbo_params) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_params);
        if (bk->ssbo_rad) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_rad);
        if (bk->ssbo_norm) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_norm);
        if (bk->ssbo_alb) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_alb);
        if (bk->ssbo_mot) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_mot);
        if (bk->ssbo_diff) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_diff);
        if (bk->ssbo_spec) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_spec);
        if (bk->ssbo_trans) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_trans);
        if (bk->ssbo_diff_alb) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_diff_alb);
        if (bk->ssbo_spec_alb) sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_spec_alb);
    }
    sage_rt_hw_mesh_blob_free(&bk->blas_blob);
    SageAllocator alloc = bk->allocator;
    sage_free(&alloc, bk->scratch_mot);
    sage_free(&alloc, bk);
}

static SageResult vk_hw_rt_upload(void* impl, const SageRtScene* scene) {
    VkHwRtBackend* bk = (VkHwRtBackend*)impl;
    if (!bk || !scene) return SAGE_ERR_ARGUMENT;

    sage_rt_hw_mesh_blob_free(&bk->blas_blob);
    SageResult r = sage_rt_hw_tessellate_scene(scene, &bk->allocator, &bk->blas_blob);
    if (r != SAGE_OK) return r;

    /* Respect KUMO/Immortalis VRAM ceiling before allocating pooled BLAS/TLAS buffers */
    if (bk->blas_blob.estimated_blas_bytes > bk->vram_budget_bytes / 2u) {
        return SAGE_ERR_NOMEM;
    }

    if (bk->tlas) { sage_gpu_tlas_destroy(bk->gpu, bk->tlas); bk->tlas = 0u; }
    if (bk->ssbo_tri_meta) { sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_tri_meta); bk->ssbo_tri_meta = 0u; }
    if (bk->ssbo_verts) { sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_verts); bk->ssbo_verts = 0u; }
    if (bk->ssbo_indices) { sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_indices); bk->ssbo_indices = 0u; }
    if (bk->ssbo_materials) { sage_gpu_buffer_destroy(bk->gpu, bk->ssbo_materials); bk->ssbo_materials = 0u; }

    SageGpuBufferDesc bd;
    memset(&bd, 0, sizeof(bd));
    bd.usage = SAGE_GPU_BUFFER_STORAGE;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    bd.size_bytes = (uint64_t)bk->blas_blob.triangle_count * sizeof(SageRtHwTriMeta);
    bd.initial_data = bk->blas_blob.tri_meta;
    r = sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_tri_meta);
    if (r != SAGE_OK) return r;

    bd.usage = SAGE_GPU_BUFFER_STORAGE | SAGE_GPU_BUFFER_ACCEL_INPUT;
    bd.size_bytes = (uint64_t)bk->blas_blob.vertex_count * sizeof(SageRtHwTriVertex);
    bd.initial_data = bk->blas_blob.vertices;
    r = sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_verts);
    if (r != SAGE_OK) return r;

    bd.size_bytes = (uint64_t)bk->blas_blob.index_count * sizeof(uint32_t);
    bd.initial_data = bk->blas_blob.indices;
    r = sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_indices);
    if (r != SAGE_OK) return r;

    uint64_t tlas_bytes = 0u;
    r = sage_gpu_tlas_build_triangles(bk->gpu,
                                      bk->ssbo_verts, bk->blas_blob.vertex_count, (uint32_t)sizeof(SageRtHwTriVertex),
                                      bk->ssbo_indices, bk->blas_blob.triangle_count,
                                      &bk->tlas, &tlas_bytes);
    if (r != SAGE_OK) return r;

    bd.usage = SAGE_GPU_BUFFER_STORAGE;
    uint32_t mcnt = sage_rt_scene_material_count(scene);
    const SageMaterialGpu* mgpus = sage_rt_scene_materials_gpu(scene);
    bk->has_dispersion = 0;
    if (mcnt > 0u && mgpus) {
        bd.size_bytes = (uint64_t)mcnt * sizeof(SageMaterialGpu);
        bd.initial_data = mgpus;
        r = sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_materials);
        if (r != SAGE_OK) return r;
        bk->mat_count = mcnt;
        for (uint32_t i = 0u; i < mcnt; ++i) {
            if (mgpus[i].emissive_disp[3] > 0.001f) bk->has_dispersion = 1;
        }
    } else {
        SageMaterialGpu dummy_mat;
        SageMaterialDesc def = sage_material_desc_default();
        sage_material_pack_gpu(&def, &dummy_mat);
        bd.size_bytes = sizeof(SageMaterialGpu);
        bd.initial_data = &dummy_mat;
        r = sage_gpu_buffer_create(bk->gpu, &bd, &bk->ssbo_materials);
        if (r != SAGE_OK) return r;
        bk->mat_count = 0u;
    }

    bk->blas_bytes_allocated = (tlas_bytes > 0u ? tlas_bytes : bk->blas_blob.estimated_blas_bytes) +
                               (uint64_t)bk->blas_blob.triangle_count * sizeof(SageRtHwTriMeta) +
                               (uint64_t)(bk->mat_count ? bk->mat_count : 1u) * sizeof(SageMaterialGpu);
    bk->uploaded_prims = sage_rt_scene_primitive_count(scene);
    bk->uploaded_nodes = sage_rt_scene_bvh_node_count(scene);
    bk->uploaded_scene = scene;
    bk->uploaded_revision = sage_rt_scene_revision(scene);
    return SAGE_OK;
}

static SageResult vk_hw_rt_trace(void* impl,
                                 const SageRtScene* scene,
                                 const SageRtFrameParams* params,
                                 SageRtFrameBuffers* io_buffers,
                                 SageRtStats* out_stats) {
    VkHwRtBackend* bk = (VkHwRtBackend*)impl;
    if (!bk || !scene || !params || !io_buffers) return SAGE_ERR_ARGUMENT;

    if (!bk->tlas || bk->uploaded_scene != scene || bk->uploaded_revision != sage_rt_scene_revision(scene)) {
        SageResult ur = vk_hw_rt_upload(bk, scene);
        if (ur != SAGE_OK) return ur;
    }

    VkHwRtParams gp;
    memset(&gp, 0, sizeof(gp));
    memcpy(gp.cam_pos, params->cam_pos, sizeof(float) * 3u);
    memcpy(gp.cam_fwd, params->cam_forward, sizeof(float) * 3u);
    memcpy(gp.cam_right, params->cam_right, sizeof(float) * 3u);
    memcpy(gp.cam_up, params->cam_up, sizeof(float) * 3u);
    memcpy(gp.sun_dir_fov, params->sun_dir, sizeof(float) * 3u);
    gp.sun_dir_fov[3] = params->fov_y_rad;
    memcpy(gp.sun_color_aspect, params->sun_color, sizeof(float) * 3u);
    gp.sun_color_aspect[3] = (float)bk->width / (float)bk->height;
    memcpy(gp.sky_zenith, params->sky_zenith, sizeof(float) * 3u);
    memcpy(gp.sky_horizon, params->sky_horizon, sizeof(float) * 3u);
    memcpy(gp.prev_vp, params->prev_view_proj, sizeof(float) * 16u);
    gp.dims[0] = bk->width;
    gp.dims[1] = bk->height;
    gp.dims[2] = params->frame_index;
    gp.dims[3] = (params->enable_ssr ? 1u : 0u) | (params->enable_sdf_gi ? 2u : 0u);
    gp.mat_meta[0] = bk->mat_count;
    gp.mat_meta[1] = params->max_bounces ? params->max_bounces : 4u;
    gp.mat_meta[2] = (params->enable_dispersion >= 0) ? 1u : 0u;
    gp.mat_meta[3] = (uint32_t)bk->has_dispersion;

    uint32_t spp = params->samples_per_pixel > 0u ? params->samples_per_pixel : 1u;
    int stochastic = (bk->mat_count > 0u && (spp > 1u || params->enable_random_walk_sss == 1));
    uint32_t rw_flag = (params->enable_random_walk_sss != 0) ? 2u : 0u;
    uint32_t chunk_max = stochastic ? 16u : 1u;
    uint32_t total_passes = stochastic ? spp : 1u;

    for (uint32_t soff = 0u; soff < total_passes; soff += chunk_max) {
        uint32_t scnt = (soff + chunk_max <= total_passes) ? chunk_max : (total_passes - soff);
        uint32_t is_final = (soff + scnt >= total_passes) ? 4u : 0u;
        gp.pt_meta[0] = spp;
        gp.pt_meta[1] = soff;
        gp.pt_meta[2] = scnt;
        gp.pt_meta[3] = (stochastic ? (1u | rw_flag) : 0u) | is_final;

        SageResult r = sage_gpu_buffer_upload(bk->gpu, bk->ssbo_params, 0u, &gp, sizeof(gp));
        if (r != SAGE_OK) return r;
        r = sage_gpu_frame_begin(bk->gpu);
        if (r != SAGE_OK) return r;
        sage_gpu_cmd_bind_pipeline(bk->gpu, bk->pipe);
        sage_gpu_cmd_bind_accel_struct(bk->gpu, 0u, bk->tlas);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 1u, bk->ssbo_tri_meta);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 2u, bk->ssbo_params);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 3u, bk->ssbo_rad);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 4u, bk->ssbo_norm);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 5u, bk->ssbo_alb);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 6u, bk->ssbo_mot);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 7u, bk->ssbo_materials);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 8u, bk->ssbo_diff);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 9u, bk->ssbo_spec);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 10u, bk->ssbo_trans);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 11u, bk->ssbo_diff_alb);
        sage_gpu_cmd_bind_storage_buffer(bk->gpu, 12u, bk->ssbo_spec_alb);
        sage_gpu_cmd_dispatch(bk->gpu, (bk->width + 7u) / 8u, (bk->height + 7u) / 8u, 1u);
        sage_gpu_cmd_memory_barrier(bk->gpu);
        r = sage_gpu_frame_end(bk->gpu);
        if (r != SAGE_OK) return r;
    }

    size_t npix = (size_t)bk->width * (size_t)bk->height;
    size_t vec4_bytes = npix * 4u * sizeof(float);
    SageResult r = sage_gpu_buffer_readback(bk->gpu, bk->ssbo_rad, 0u, io_buffers->noisy_radiance_rgba, vec4_bytes);
    if (r != SAGE_OK) return r;
    (void)sage_gpu_buffer_readback(bk->gpu, bk->ssbo_norm, 0u, io_buffers->gbuf_normal_rough, vec4_bytes);
    (void)sage_gpu_buffer_readback(bk->gpu, bk->ssbo_alb, 0u, io_buffers->gbuf_albedo_depth, vec4_bytes);
    (void)sage_gpu_buffer_readback(bk->gpu, bk->ssbo_mot, 0u, bk->scratch_mot, vec4_bytes);
    if (io_buffers->diffuse_radiance_rgba)
        (void)sage_gpu_buffer_readback(bk->gpu, bk->ssbo_diff, 0u, io_buffers->diffuse_radiance_rgba, vec4_bytes);
    if (io_buffers->specular_radiance_rgba)
        (void)sage_gpu_buffer_readback(bk->gpu, bk->ssbo_spec, 0u, io_buffers->specular_radiance_rgba, vec4_bytes);
    if (io_buffers->transmission_radiance_rgba)
        (void)sage_gpu_buffer_readback(bk->gpu, bk->ssbo_trans, 0u, io_buffers->transmission_radiance_rgba, vec4_bytes);
    if (io_buffers->diffuse_albedo_rgba)
        (void)sage_gpu_buffer_readback(bk->gpu, bk->ssbo_diff_alb, 0u, io_buffers->diffuse_albedo_rgba, vec4_bytes);
    if (io_buffers->specular_albedo_rgba)
        (void)sage_gpu_buffer_readback(bk->gpu, bk->ssbo_spec_alb, 0u, io_buffers->specular_albedo_rgba, vec4_bytes);

    uint32_t traced = 0u;
    for (size_t i = 0u; i < npix; ++i) {
        io_buffers->motion_vectors_xy[i * 2u + 0u] = bk->scratch_mot[i * 4u + 0u];
        io_buffers->motion_vectors_xy[i * 2u + 1u] = bk->scratch_mot[i * 4u + 1u];
        uint8_t m = bk->scratch_mot[i * 4u + 2u] > 0.5f ? 1u : 0u;
        io_buffers->miss_mask[i] = m;
        if (io_buffers->lobe_id_mask) {
            io_buffers->lobe_id_mask[i] = (uint8_t)(bk->scratch_mot[i * 4u + 3u] + 0.5f);
        }
        if (m) traced++;
    }

    if (out_stats) {
        out_stats->active_backend = SAGE_RT_BACKEND_VK_HW_RQ;
        out_stats->width = bk->width;
        out_stats->height = bk->height;
        out_stats->total_pixels = (uint32_t)npix;
        out_stats->ssr_hit_pixels = 0u;
        out_stats->rt_traced_pixels = traced;
        out_stats->bvh_nodes = bk->uploaded_nodes;
        out_stats->primitives = bk->uploaded_prims;
        out_stats->gpu_bytes_used = bk->blas_bytes_allocated + bk->frame_bytes_allocated;
        out_stats->trace_time_ms = 0.0;
    }
    return SAGE_OK;
}

static const SageRayTracerOps kVkHwRtOps = {
    SAGE_RT_BACKEND_VK_HW_RQ, "vk_hw_ray_query",
    vk_hw_rt_create, vk_hw_rt_destroy, vk_hw_rt_upload, vk_hw_rt_trace
};

SageResult sage_rt_vk_hw_register(void) {
    return sage_rt_register_backend(&kVkHwRtOps);
}

/* =========================================================================
 * Quantitative Visual Parity Verification (ACES-tonemapped RMSE & PSNR dB)
 * =========================================================================*/
static float tonemap_unit(float x) {
    float v = x < 0.0f ? 0.0f : x;
    float num = v * (2.51f * v + 0.03f);
    float den = v * (2.43f * v + 0.59f) + 0.14f;
    float y = num / den;
    return y < 0.0f ? 0.0f : (y > 1.0f ? 1.0f : y);
}

void sage_rt_hw_compare_psnr(const float* hdr_rgba_a,
                             const float* hdr_rgba_b,
                             uint32_t width,
                             uint32_t height,
                             float* out_rmse,
                             float* out_psnr_db) {
    if (!hdr_rgba_a || !hdr_rgba_b || width == 0u || height == 0u) {
        if (out_rmse) *out_rmse = 1.0f;
        if (out_psnr_db) *out_psnr_db = 0.0f;
        return;
    }
    size_t n = (size_t)width * (size_t)height;
    double mse = 0.0;
    for (size_t i = 0u; i < n; ++i) {
        for (int c = 0; c < 3; ++c) {
            float a = tonemap_unit(hdr_rgba_a[i * 4u + (size_t)c]);
            float b = tonemap_unit(hdr_rgba_b[i * 4u + (size_t)c]);
            double d = (double)a - (double)b;
            mse += d * d;
        }
    }
    mse /= (double)(n * 3u);
    float rmse = (float)sqrt(mse);
    float psnr = (mse > 1e-10) ? (float)(10.0 * log10(1.0 / mse)) : 99.0f;
    if (out_rmse) *out_rmse = rmse;
    if (out_psnr_db) *out_psnr_db = psnr;
}
