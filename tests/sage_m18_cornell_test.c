/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M18 exit test: full-spectrum BSDF / BTDF / random-walk BSSRDF across
 * the sage_rt tiers (sage_m18_cornell_test). Pure C99.
 *
 * Scene: an open-top, open-front Cornell-style box (white floor/back wall,
 * red & green side walls) lit by sun + sky, holding the exit-criterion set:
 * anisotropic gold, velvet, clearcoat red paint, refractive dispersive glass,
 * and closed triangle-mesh "Suzanne-style" busts in jade and wax.
 *
 *   1. Shared SageMaterialGpu table plumbing (slots, hit material_index, lobe ids).
 *   2. Closed triangle meshes report front/back faces correctly, and a
 *      triangle-mesh glass block renders like the analytic glass box
 *      (regression for face-forward normals breaking the IOR / absorption stack).
 *   3. Cauchy dispersion changes the refracted image only when enabled.
 *   4. Tier 0 CPU multi-SPP path tracer: random-walk BSSRDF jade reads green,
 *      wax reads warm, output finite; lobe-separated SVGF reduces variance.
 *   5. Exit criterion: >= 30 dB PSNR between Tier 0 CPU reference, Tier 1
 *      Vulkan Compute (when an ICD and demo.sagepack are present) and Tier 3
 *      Metal 3 HW RT (on Apple Silicon with hardware ray tracing).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "sage/sage_asset.h"
#include "sage/sage_denoise.h"
#include "sage/sage_gpu.h"
#include "sage/sage_jobs.h"
#include "sage/sage_material.h"
#include "sage/sage_rt.h"
#include "sage/sage_rt_hw.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            return 1;                                                         \
        }                                                                     \
    } while (0)

#define M18_W 160u
#define M18_H 90u
#define M18_EXIT_PSNR_DB 30.0f

typedef struct M18Materials {
    SageMaterialHandle white, red, green;
    SageMaterialHandle gold_aniso, velvet, clearcoat_red, glass_disp, jade, wax;
    SageMaterialHandle tinted_glass;
} M18Materials;

/* ------------------------------------------------------------------------- */
/* Materials                                                                 */
/* ------------------------------------------------------------------------- */
static SageResult add_named(SageMaterialLib* lib, SageMaterialDesc d, const char* name,
                            SageMaterialHandle* out) {
    memset(d.name, 0, sizeof(d.name));
    strncpy(d.name, name, sizeof(d.name) - 1u);
    return sage_material_lib_add(lib, &d, out);
}

static int build_materials(SageMaterialLib* lib, M18Materials* m) {
    SageMaterialDesc d;

    d = sage_material_preset(SAGE_MAT_PRESET_PLASTER);
    d.base_color[0] = 0.78f; d.base_color[1] = 0.78f; d.base_color[2] = 0.76f;
    if (add_named(lib, d, "m18_white", &m->white) != SAGE_OK) return 0;

    d = sage_material_preset(SAGE_MAT_PRESET_DEFAULT_CLAY);
    d.base_color[0] = 0.70f; d.base_color[1] = 0.08f; d.base_color[2] = 0.06f;
    if (add_named(lib, d, "m18_red_wall", &m->red) != SAGE_OK) return 0;

    d = sage_material_preset(SAGE_MAT_PRESET_DEFAULT_CLAY);
    d.base_color[0] = 0.10f; d.base_color[1] = 0.55f; d.base_color[2] = 0.12f;
    if (add_named(lib, d, "m18_green_wall", &m->green) != SAGE_OK) return 0;

    d = sage_material_preset(SAGE_MAT_PRESET_POLISHED_GOLD);
    d.roughness = 0.32f;
    d.anisotropy = 0.80f;
    d.anisotropy_rotation = 0.6f;
    if (add_named(lib, d, "m18_gold_aniso", &m->gold_aniso) != SAGE_OK) return 0;

    d = sage_material_preset(SAGE_MAT_PRESET_VELVET);
    if (add_named(lib, d, "m18_velvet", &m->velvet) != SAGE_OK) return 0;

    d = sage_material_preset(SAGE_MAT_PRESET_CAR_PAINT);
    d.base_color[0] = 0.62f; d.base_color[1] = 0.03f; d.base_color[2] = 0.04f;
    d.coat_weight = 1.0f;
    d.coat_roughness = 0.05f;
    if (add_named(lib, d, "m18_clearcoat_red", &m->clearcoat_red) != SAGE_OK) return 0;

    d = sage_material_preset(SAGE_MAT_PRESET_DIAMOND);
    if (d.dispersion < 0.05f) d.dispersion = 0.36f; /* Abbe ~55 -> keep fire visible */
    if (add_named(lib, d, "m18_glass_disp", &m->glass_disp) != SAGE_OK) return 0;

    d = sage_material_preset(SAGE_MAT_PRESET_JADE);
    if (add_named(lib, d, "m18_jade", &m->jade) != SAGE_OK) return 0;

    d = sage_material_preset(SAGE_MAT_PRESET_WAX);
    if (add_named(lib, d, "m18_wax", &m->wax) != SAGE_OK) return 0;

    /* Strongly absorbing glass (no dispersion) for the medium-stack regression scene. */
    d = sage_material_preset(SAGE_MAT_PRESET_CLEAR_GLASS);
    d.dispersion = 0.0f;
    d.attenuation_color[0] = 0.15f; d.attenuation_color[1] = 0.55f; d.attenuation_color[2] = 0.95f;
    d.attenuation_distance_m = 0.35f;
    if (add_named(lib, d, "m18_tinted_glass", &m->tinted_glass) != SAGE_OK) return 0;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Closed "Suzanne-style" bust: sphere with ears, nose and brow (outward CCW) */
/* ------------------------------------------------------------------------- */
static void bust_displace(float nx, float ny, float nz, float out_p[3]) {
    const float r = 0.62f;
    float sx = 0.90f - 0.14f * (ny < 0.0f ? -ny : 0.0f);
    float px = nx * r * sx, py = ny * r * 1.08f, pz = nz * r * 0.94f;
    float ear_side = fabsf(nx) - 0.80f;
    if (ear_side > 0.0f) {
        float ey = (ny - 0.06f) / 0.34f, ez = (nz + 0.04f) / 0.22f;
        float d2 = ey * ey + ez * ez;
        if (d2 < 1.0f) {
            float lobe = (1.0f - d2) * (1.0f - d2) * (ear_side / 0.20f);
            px += (nx >= 0.0f ? 1.0f : -1.0f) * lobe * 0.28f;
            pz -= lobe * 0.05f;
        }
    }
    if (nz > 0.55f) {
        float ax = nx / 0.16f, ay = (ny + 0.04f) / 0.24f;
        float d2 = ax * ax + ay * ay;
        if (d2 < 1.0f) {
            float nose = (1.0f - d2) * (1.0f - d2) * ((nz - 0.55f) / 0.45f);
            pz += nose * 0.20f;
            py -= nose * 0.04f;
        }
    }
    if (nz > 0.40f) {
        float bx = nx / 0.48f, by = (ny - 0.24f) / 0.14f;
        float bd2 = bx * bx + by * by;
        if (bd2 < 1.0f) pz += (1.0f - bd2) * 0.07f;
    }
    out_p[0] = px; out_p[1] = py; out_p[2] = pz;
}

#define BUST_STACKS 16u
#define BUST_SLICES 24u
#define BUST_VCOUNT ((BUST_STACKS + 1u) * (BUST_SLICES + 1u))
#define BUST_ICOUNT (BUST_STACKS * BUST_SLICES * 6u)

static SageMeshVertex g_bust_verts[BUST_VCOUNT];
static uint32_t g_bust_idx[BUST_ICOUNT];

static void build_bust_mesh(void) {
    uint32_t vi = 0u, ii = 0u;
    memset(g_bust_verts, 0, sizeof(g_bust_verts));
    for (uint32_t r = 0u; r <= BUST_STACKS; ++r) {
        float phi = (float)M_PI * (float)r / (float)BUST_STACKS;
        for (uint32_t s = 0u; s <= BUST_SLICES; ++s) {
            float th = 2.0f * (float)M_PI * (float)s / (float)BUST_SLICES;
            /* Snap seam and poles to identical positions so the mesh is closed. */
            float nx = (r == 0u || r == BUST_STACKS) ? 0.0f : sinf(phi) * cosf(s == BUST_SLICES ? 0.0f : th);
            float ny = (r == 0u) ? 1.0f : (r == BUST_STACKS) ? -1.0f : cosf(phi);
            float nz = (r == 0u || r == BUST_STACKS) ? 0.0f : sinf(phi) * sinf(s == BUST_SLICES ? 0.0f : th);
            bust_displace(nx, ny, nz, g_bust_verts[vi++].position);
        }
    }
    for (uint32_t r = 0u; r < BUST_STACKS; ++r) {
        for (uint32_t s = 0u; s < BUST_SLICES; ++s) {
            uint32_t a = r * (BUST_SLICES + 1u) + s, b = a + BUST_SLICES + 1u;
            g_bust_idx[ii++] = a; g_bust_idx[ii++] = b; g_bust_idx[ii++] = a + 1u;
            g_bust_idx[ii++] = a + 1u; g_bust_idx[ii++] = b; g_bust_idx[ii++] = b + 1u;
        }
    }
}

/* Signed volume of a triangle soup: > 0 means outward counter-clockwise winding. */
static double mesh_signed_volume(const SageMeshVertex* v, const uint32_t* idx, uint32_t icount) {
    double vol = 0.0;
    for (uint32_t i = 0u; i + 2u < icount; i += 3u) {
        const float* a = v[idx[i]].position;
        const float* b = v[idx[i + 1u]].position;
        const float* c = v[idx[i + 2u]].position;
        vol += ((double)a[0] * ((double)b[1] * c[2] - (double)b[2] * c[1]) -
                (double)a[1] * ((double)b[0] * c[2] - (double)b[2] * c[0]) +
                (double)a[2] * ((double)b[0] * c[1] - (double)b[1] * c[0])) / 6.0;
    }
    return vol;
}

static void flip_winding(uint32_t* idx, uint32_t icount) {
    for (uint32_t i = 0u; i + 2u < icount; i += 3u) {
        uint32_t t = idx[i + 1u]; idx[i + 1u] = idx[i + 2u]; idx[i + 2u] = t;
    }
}

/* Axis-aligned cube as 12 outward-wound triangles. */
static void cube_mesh(const float mn[3], const float mx[3], SageMeshVertex v[8], uint32_t idx[36]) {
    static const uint32_t k[36] = {
        0, 2, 1, 0, 3, 2,  4, 5, 6, 4, 6, 7,  0, 1, 5, 0, 5, 4,
        3, 7, 6, 3, 6, 2,  0, 4, 7, 0, 7, 3,  1, 2, 6, 1, 6, 5
    };
    memset(v, 0, sizeof(SageMeshVertex) * 8u);
    for (uint32_t i = 0u; i < 8u; ++i) {
        v[i].position[0] = (i == 1u || i == 2u || i == 5u || i == 6u) ? mx[0] : mn[0];
        v[i].position[1] = (i == 2u || i == 3u || i == 6u || i == 7u) ? mx[1] : mn[1];
        v[i].position[2] = (i >= 4u) ? mx[2] : mn[2];
    }
    memcpy(idx, k, sizeof(k));
}

/* ------------------------------------------------------------------------- */
/* Scenes & frame parameters                                                 */
/* ------------------------------------------------------------------------- */
static SageTransform make_xf(float x, float y, float z, float s, float yaw) {
    SageTransform xf;
    sage_transform_identity(&xf);
    xf.position_m[0] = x; xf.position_m[1] = y; xf.position_m[2] = z;
    xf.scale[0] = xf.scale[1] = xf.scale[2] = s;
    xf.rotation_xyzw[0] = 0.0f; xf.rotation_xyzw[1] = sinf(0.5f * yaw);
    xf.rotation_xyzw[2] = 0.0f; xf.rotation_xyzw[3] = cosf(0.5f * yaw);
    return xf;
}

static SageRtScene* build_cornell_scene(const SageMaterialLib* lib, const M18Materials* m) {
    SageRtScene* sc = sage_rt_scene_create(64u, NULL);
    if (!sc || sage_rt_scene_set_material_lib(sc, lib) != SAGE_OK) return NULL;
    SageResult r = SAGE_OK;
    /* Room: floor, back wall, red left wall, green right wall (open top & front). */
    { const float a[3] = { -2.6f, -0.2f, -5.2f }, b[3] = { 2.6f, 0.0f, 0.6f };
      r |= sage_rt_scene_add_box_mat(sc, a, b, m->white); }
    { const float a[3] = { -2.6f, 0.0f, -5.4f }, b[3] = { 2.6f, 3.2f, -5.2f };
      r |= sage_rt_scene_add_box_mat(sc, a, b, m->white); }
    { const float a[3] = { -2.8f, 0.0f, -5.2f }, b[3] = { -2.6f, 3.2f, 0.6f };
      r |= sage_rt_scene_add_box_mat(sc, a, b, m->red); }
    { const float a[3] = { 2.6f, 0.0f, -5.2f }, b[3] = { 2.8f, 3.2f, 0.6f };
      r |= sage_rt_scene_add_box_mat(sc, a, b, m->green); }
    /* Exit-criterion material set. */
    { const float c[3] = { -1.55f, 0.62f, -3.6f }; r |= sage_rt_scene_add_sphere_mat(sc, c, 0.62f, m->gold_aniso); }
    { const float c[3] = { 1.55f, 0.58f, -3.7f };  r |= sage_rt_scene_add_sphere_mat(sc, c, 0.58f, m->velvet); }
    { const float a[3] = { -0.45f, 0.0f, -4.7f }, b[3] = { 0.45f, 0.9f, -3.9f };
      r |= sage_rt_scene_add_box_mat(sc, a, b, m->clearcoat_red); }
    { const float c[3] = { 0.0f, 0.48f, -2.2f };   r |= sage_rt_scene_add_sphere_mat(sc, c, 0.48f, m->glass_disp); }
    {
        SageTransform xj = make_xf(-1.05f, 0.40f, -1.75f, 0.58f, 0.35f);
        SageTransform xw = make_xf(1.05f, 0.40f, -1.85f, 0.58f, -0.35f);
        r |= sage_rt_scene_add_mesh_mat(sc, g_bust_verts, BUST_VCOUNT, g_bust_idx, BUST_ICOUNT, &xj, m->jade);
        r |= sage_rt_scene_add_mesh_mat(sc, g_bust_verts, BUST_VCOUNT, g_bust_idx, BUST_ICOUNT, &xw, m->wax);
    }
    if (r != SAGE_OK || sage_rt_scene_build(sc) != SAGE_OK) {
        sage_rt_scene_destroy(sc);
        return NULL;
    }
    return sc;
}

static SageRtFrameParams make_params(void) {
    SageRtFrameParams fp;
    memset(&fp, 0, sizeof(fp));
    fp.cam_pos[0] = 0.0f; fp.cam_pos[1] = 1.45f; fp.cam_pos[2] = 2.6f;
    fp.cam_forward[0] = 0.0f; fp.cam_forward[1] = -0.2425f; fp.cam_forward[2] = -0.9701f;
    fp.cam_right[0] = 1.0f; fp.cam_right[1] = 0.0f; fp.cam_right[2] = 0.0f;
    fp.cam_up[0] = 0.0f; fp.cam_up[1] = 0.9701f; fp.cam_up[2] = -0.2425f;
    fp.fov_y_rad = 0.90f;
    fp.sun_dir[0] = 0.32f; fp.sun_dir[1] = 0.86f; fp.sun_dir[2] = 0.40f;
    {
        float l = sqrtf(fp.sun_dir[0] * fp.sun_dir[0] + fp.sun_dir[1] * fp.sun_dir[1] + fp.sun_dir[2] * fp.sun_dir[2]);
        fp.sun_dir[0] /= l; fp.sun_dir[1] /= l; fp.sun_dir[2] /= l;
    }
    fp.sun_color[0] = 1.45f; fp.sun_color[1] = 1.35f; fp.sun_color[2] = 1.18f;
    fp.sky_zenith[0] = 0.20f; fp.sky_zenith[1] = 0.40f; fp.sky_zenith[2] = 0.80f;
    fp.sky_horizon[0] = 0.62f; fp.sky_horizon[1] = 0.72f; fp.sky_horizon[2] = 0.86f;
    fp.enable_ssr = 0;      /* Compare pure BVH/BSDF shading across tiers */
    fp.enable_sdf_gi = 0;
    fp.sparse_quarter = 0;
    fp.max_bounces = 4u;
    return fp;
}

static int trace_cpu(SageRtScene* sc, const SageRtFrameParams* fp, SageJobPool* jobs,
                     uint32_t w, uint32_t h, SageRtFrameBuffers* out) {
    SageRtConfig cfg = sage_rt_config_default();
    cfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    cfg.width = w; cfg.height = h; cfg.job_pool = jobs;
    SageRayTracer* rt = sage_rt_create(&cfg, NULL);
    if (!rt) return 0;
    int ok = sage_rt_trace_frame(rt, sc, fp, out) == SAGE_OK;
    sage_rt_destroy(rt);
    return ok;
}

static void region_mean(const float* rgba, uint32_t w, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                        float out[3]) {
    double acc[3] = { 0.0, 0.0, 0.0 };
    uint32_t n = 0u;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            for (int c = 0; c < 3; ++c) acc[c] += rgba[((size_t)y * w + x) * 4u + (size_t)c];
            n++;
        }
    }
    for (int c = 0; c < 3; ++c) out[c] = n ? (float)(acc[c] / (double)n) : 0.0f;
}

/* Projects a world point to pixel coordinates for make_params()'s camera. */
static void project(const SageRtFrameParams* fp, uint32_t w, uint32_t h, const float p[3], int* px, int* py) {
    float rel[3] = { p[0] - fp->cam_pos[0], p[1] - fp->cam_pos[1], p[2] - fp->cam_pos[2] };
    float z = rel[0] * fp->cam_forward[0] + rel[1] * fp->cam_forward[1] + rel[2] * fp->cam_forward[2];
    float t = tanf(fp->fov_y_rad * 0.5f), aspect = (float)w / (float)h;
    float sx = (rel[0] * fp->cam_right[0] + rel[1] * fp->cam_right[1] + rel[2] * fp->cam_right[2]) / (z * aspect * t);
    float sy = (rel[0] * fp->cam_up[0] + rel[1] * fp->cam_up[1] + rel[2] * fp->cam_up[2]) / (z * t);
    *px = (int)((sx * 0.5f + 0.5f) * (float)w);
    *py = (int)((0.5f - sy * 0.5f) * (float)h);
}

static int all_finite(const float* rgba, size_t n) {
    for (size_t i = 0u; i < n * 4u; ++i) {
        if (!(rgba[i] == rgba[i]) || rgba[i] < 0.0f || rgba[i] > 1e4f) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 1. Material table plumbing                                                */
/* ------------------------------------------------------------------------- */
static int test_material_table(SageRtScene* sc, const SageMaterialLib* lib, const M18Materials* m,
                               SageJobPool* jobs) {
    CHECK(sage_rt_scene_material_lib(sc) == lib, "scene keeps bound SageMaterialLib");
    CHECK(sage_rt_scene_material_count(sc) == 9u, "9 distinct materials interned into the RT table");
    const SageMaterialGpu* gpu = sage_rt_scene_materials_gpu(sc);
    const SageMaterialDesc* desc = sage_rt_scene_materials_desc(sc);
    CHECK(gpu && desc, "material GPU + desc tables exposed");

    SageMaterialGpu expect;
    sage_material_pack_gpu(sage_material_lib_get(lib, m->gold_aniso), &expect);
    int found = 0;
    for (uint32_t i = 0u; i < sage_rt_scene_material_count(sc); ++i) {
        if (memcmp(&gpu[i], &expect, sizeof(expect)) == 0) found = 1;
    }
    CHECK(found, "RT table holds the exact 256-byte SageMaterialGpu record from sage_material");

    /* Primary ray at the gold sphere centre must report its 1-based material slot. */
    const float ro[3] = { -1.55f, 0.62f, 1.0f }, rd[3] = { 0.0f, 0.0f, -1.0f };
    SageRtHit hit;
    CHECK(sage_rt_scene_trace_ray(sc, ro, rd, 0.001f, 100.0f, &hit) && hit.material_index > 0u,
          "hit reports material_index");
    CHECK(memcmp(&gpu[hit.material_index - 1u], &expect, sizeof(expect)) == 0,
          "hit material_index addresses the gold record");

    /* Live edit propagates through sage_rt_scene_build(). */
    SageMaterialDesc gold = *sage_material_lib_get(lib, m->gold_aniso);
    float old_r = gold.roughness;
    gold.roughness = 0.9f;
    CHECK(sage_material_lib_update((SageMaterialLib*)lib, m->gold_aniso, &gold) == SAGE_OK, "edit gold");
    CHECK(sage_rt_scene_build(sc) == SAGE_OK, "rebuild after edit");
    CHECK(fabsf(sage_rt_scene_materials_desc(sc)[hit.material_index - 1u].roughness - 0.9f) < 1e-5f,
          "live material edit re-synced on build");
    gold.roughness = old_r;
    (void)sage_material_lib_update((SageMaterialLib*)lib, m->gold_aniso, &gold);
    CHECK(sage_rt_scene_build(sc) == SAGE_OK, "rebuild after restore");

    /* Coherent CPU frame classifies every exit-criterion lobe. */
    SageRtFrameBuffers fb;
    SageRtFrameParams fp = make_params();
    CHECK(sage_rt_buffers_alloc(M18_W, M18_H, NULL, &fb) == SAGE_OK, "alloc fb");
    CHECK(trace_cpu(sc, &fp, jobs, M18_W, M18_H, &fb), "CPU coherent trace");
    uint32_t lobe_hist[8] = { 0 };
    for (uint32_t i = 0u; i < M18_W * M18_H; ++i) lobe_hist[fb.lobe_id_mask[i] & 7u]++;
    CHECK(lobe_hist[SAGE_RT_LOBE_DIFFUSE] > 0u && lobe_hist[SAGE_RT_LOBE_SPECULAR] > 0u &&
          lobe_hist[SAGE_RT_LOBE_CLEARCOAT] > 0u && lobe_hist[SAGE_RT_LOBE_TRANSMISSION] > 0u &&
          lobe_hist[SAGE_RT_LOBE_SUBSURFACE] > 0u && lobe_hist[SAGE_RT_LOBE_SHEEN] > 0u,
          "lobe-id mask covers diffuse, specular, clearcoat, transmission, subsurface and sheen");
    CHECK(all_finite(fb.noisy_radiance_rgba, (size_t)M18_W * M18_H), "coherent radiance finite");
    printf("  [PASS] Shared SageMaterialGpu table: %u materials, lobes diff=%u spec=%u coat=%u trans=%u sss=%u sheen=%u px\n",
           sage_rt_scene_material_count(sc), lobe_hist[1], lobe_hist[2], lobe_hist[3], lobe_hist[4],
           lobe_hist[5], lobe_hist[6]);
    sage_rt_buffers_free(&fb, NULL);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* 2. Closed triangle meshes: front faces & medium stack                     */
/* ------------------------------------------------------------------------- */
static SageRtScene* glass_block_scene(const SageMaterialLib* lib, const M18Materials* m, int as_mesh) {
    SageRtScene* sc = sage_rt_scene_create(32u, NULL);
    if (!sc || sage_rt_scene_set_material_lib(sc, lib) != SAGE_OK) return NULL;
    SageResult r = SAGE_OK;
    { const float a[3] = { -4.0f, -0.2f, -6.0f }, b[3] = { 4.0f, 0.0f, 2.0f };
      r |= sage_rt_scene_add_box_mat(sc, a, b, m->white); }
    { const float a[3] = { -4.0f, 0.0f, -6.2f }, b[3] = { 4.0f, 3.0f, -6.0f };
      r |= sage_rt_scene_add_box_mat(sc, a, b, m->white); }
    /* Lifted off the floor: coplanar faces would make the comparison a tie-break test. */
    const float mn[3] = { -0.8f, 0.15f, -2.6f }, mx[3] = { 0.8f, 1.75f, -1.0f };
    if (as_mesh) {
        SageMeshVertex v[8];
        uint32_t idx[36];
        cube_mesh(mn, mx, v, idx);
        r |= sage_rt_scene_add_mesh_mat(sc, v, 8u, idx, 36u, NULL, m->tinted_glass);
    } else {
        r |= sage_rt_scene_add_box_mat(sc, mn, mx, m->tinted_glass);
    }
    if (r != SAGE_OK || sage_rt_scene_build(sc) != SAGE_OK) {
        sage_rt_scene_destroy(sc);
        return NULL;
    }
    return sc;
}

static int test_closed_mesh_media(const SageMaterialLib* lib, const M18Materials* m, SageJobPool* jobs) {
    SageMeshVertex v[8];
    uint32_t idx[36];
    const float mn[3] = { -1.0f, -1.0f, -1.0f }, mx[3] = { 1.0f, 1.0f, 1.0f };
    cube_mesh(mn, mx, v, idx);
    CHECK(mesh_signed_volume(v, idx, 36u) > 7.9, "reference cube mesh is outward-wound");
    CHECK(mesh_signed_volume(g_bust_verts, g_bust_idx, BUST_ICOUNT) > 0.0, "bust mesh is outward-wound");

    SageRtScene* sc = sage_rt_scene_create(16u, NULL);
    CHECK(sc && sage_rt_scene_set_material_lib(sc, lib) == SAGE_OK &&
          sage_rt_scene_add_mesh_mat(sc, v, 8u, idx, 36u, NULL, m->tinted_glass) == SAGE_OK &&
          sage_rt_scene_build(sc) == SAGE_OK, "cube mesh scene");

    const float outside[3] = { 0.1f, 0.2f, 5.0f }, inside[3] = { 0.1f, 0.2f, 0.0f };
    const float dir[3] = { 0.0f, 0.0f, -1.0f };
    SageRtHit h;
    float on[3];
    CHECK(sage_rt_scene_trace_ray(sc, outside, dir, 0.001f, 100.0f, &h) && h.front_face == 1,
          "ray from outside strikes the triangle mesh front face");
    sage_rt_hit_outward_normal(&h, dir, on);
    CHECK(on[2] > 0.99f, "outward normal of entry face points back toward the ray origin (+Z)");
    CHECK(sage_rt_scene_trace_ray(sc, inside, dir, 0.001f, 100.0f, &h) && h.front_face == 0,
          "ray from inside strikes the triangle mesh back face");
    CHECK(h.normal[2] < -0.99f, "triangle hit normal is the geometric winding normal (not face-forwarded)");
    sage_rt_hit_outward_normal(&h, dir, on);
    CHECK(on[2] < -0.99f, "outward normal of exit face points along the ray (-Z)");
    sage_rt_scene_destroy(sc);

    /* Triangle-mesh glass block must refract & absorb like the analytic glass box. */
    SageRtScene* box_sc = glass_block_scene(lib, m, 0);
    SageRtScene* mesh_sc = glass_block_scene(lib, m, 1);
    CHECK(box_sc && mesh_sc, "glass block scenes");
    SageRtFrameParams fp = make_params();
    fp.cam_pos[0] = 0.0f; fp.cam_pos[1] = 0.8f; fp.cam_pos[2] = 2.0f;
    fp.cam_forward[0] = 0.0f; fp.cam_forward[1] = 0.0f; fp.cam_forward[2] = -1.0f;
    fp.cam_up[0] = 0.0f; fp.cam_up[1] = 1.0f; fp.cam_up[2] = 0.0f;
    fp.max_bounces = 6u;
    const uint32_t w = 96u, hgt = 54u;
    SageRtFrameBuffers fb_box, fb_mesh;
    CHECK(sage_rt_buffers_alloc(w, hgt, NULL, &fb_box) == SAGE_OK &&
          sage_rt_buffers_alloc(w, hgt, NULL, &fb_mesh) == SAGE_OK, "alloc glass fbs");
    CHECK(trace_cpu(box_sc, &fp, jobs, w, hgt, &fb_box) && trace_cpu(mesh_sc, &fp, jobs, w, hgt, &fb_mesh),
          "trace glass block scenes");
    float rmse = 0.0f, psnr = 0.0f;
    sage_rt_hw_compare_psnr(fb_box.noisy_radiance_rgba, fb_mesh.noisy_radiance_rgba, w, hgt, &rmse, &psnr);
    float c_box[3], c_mesh[3];
    region_mean(fb_box.transmission_radiance_rgba, w, w / 2u - 6u, hgt / 2u - 4u, w / 2u + 6u, hgt / 2u + 4u, c_box);
    region_mean(fb_mesh.transmission_radiance_rgba, w, w / 2u - 6u, hgt / 2u - 4u, w / 2u + 6u, hgt / 2u + 4u, c_mesh);
    printf("  [%s] Closed triangle meshes: mesh vs analytic glass PSNR=%.2f dB "
           "(trans box=(%.3f,%.3f,%.3f) mesh=(%.3f,%.3f,%.3f))\n",
           psnr > 38.0f ? "PASS" : "FAIL", psnr, c_box[0], c_box[1], c_box[2], c_mesh[0], c_mesh[1], c_mesh[2]);
    CHECK(c_box[2] > c_box[0] && c_box[2] > 0.02f, "analytic glass box transmits blue-tinted light");
    CHECK(psnr > 38.0f, "triangle-mesh glass matches analytic glass box (IOR + absorption stack)");
    sage_rt_buffers_free(&fb_box, NULL);
    sage_rt_buffers_free(&fb_mesh, NULL);
    sage_rt_scene_destroy(box_sc);
    sage_rt_scene_destroy(mesh_sc);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* 3. Dispersion                                                             */
/* ------------------------------------------------------------------------- */
static int test_dispersion(SageRtScene* sc, SageJobPool* jobs) {
    SageRtFrameParams fp = make_params();
    SageRtFrameBuffers on, off;
    CHECK(sage_rt_buffers_alloc(M18_W, M18_H, NULL, &on) == SAGE_OK &&
          sage_rt_buffers_alloc(M18_W, M18_H, NULL, &off) == SAGE_OK, "alloc dispersion fbs");
    fp.enable_dispersion = 0;
    CHECK(trace_cpu(sc, &fp, jobs, M18_W, M18_H, &on), "trace dispersion on");
    fp.enable_dispersion = -1;
    CHECK(trace_cpu(sc, &fp, jobs, M18_W, M18_H, &off), "trace dispersion off");

    double glass_diff = 0.0, other_diff = 0.0;
    uint32_t glass_n = 0u, other_n = 0u;
    for (uint32_t i = 0u; i < M18_W * M18_H; ++i) {
        double d = 0.0;
        for (int c = 0; c < 3; ++c) d += fabs((double)on.noisy_radiance_rgba[i * 4u + c] - off.noisy_radiance_rgba[i * 4u + c]);
        if (on.lobe_id_mask[i] == SAGE_RT_LOBE_TRANSMISSION) { glass_diff += d; glass_n++; }
        else { other_diff += d; other_n++; }
    }
    glass_diff /= glass_n ? glass_n : 1u;
    other_diff /= other_n ? other_n : 1u;
    CHECK(glass_n > 50u, "dispersive glass visible");
    /* Diamond (Abbe ~55) splits n by only ~0.026 across F..C lines: a small but non-zero shift. */
    CHECK(glass_diff > 0.001 && other_diff < 1e-6, "Cauchy dispersion changes only the refractive pixels");
    printf("  [PASS] Cauchy dispersion: glass |on-off| = %.4f over %u px, elsewhere %.1e\n",
           glass_diff, glass_n, other_diff);
    sage_rt_buffers_free(&on, NULL);
    sage_rt_buffers_free(&off, NULL);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* 4. CPU multi-SPP path tracer + random-walk BSSRDF + lobe-separated SVGF   */
/* ------------------------------------------------------------------------- */
static int test_path_tracer(SageRtScene* sc, SageJobPool* jobs) {
    const uint32_t w = 96u, h = 54u;
    SageRtFrameParams fp = make_params();
    fp.samples_per_pixel = 16u;
    fp.max_bounces = 6u;
    fp.enable_random_walk_sss = 1;

    SageRtFrameBuffers fb;
    CHECK(sage_rt_buffers_alloc(w, h, NULL, &fb) == SAGE_OK, "alloc pt fb");
    CHECK(trace_cpu(sc, &fp, jobs, w, h, &fb), "CPU multi-SPP path trace");
    CHECK(all_finite(fb.noisy_radiance_rgba, (size_t)w * h), "path-traced radiance finite and non-negative");

    const float jade_c[3] = { -1.05f, 0.42f, -1.75f }, wax_c[3] = { 1.05f, 0.42f, -1.85f };
    int jx, jy, wx, wy;
    project(&fp, w, h, jade_c, &jx, &jy);
    project(&fp, w, h, wax_c, &wx, &wy);
    CHECK(jx > 3 && jx < (int)w - 3 && jy > 3 && jy < (int)h - 3 &&
          wx > 3 && wx < (int)w - 3 && wy > 3 && wy < (int)h - 3, "busts on screen");
    float jade[3], wax[3];
    region_mean(fb.noisy_radiance_rgba, w, (uint32_t)jx - 3u, (uint32_t)jy - 3u, (uint32_t)jx + 3u, (uint32_t)jy + 3u, jade);
    region_mean(fb.noisy_radiance_rgba, w, (uint32_t)wx - 3u, (uint32_t)wy - 3u, (uint32_t)wx + 3u, (uint32_t)wy + 3u, wax);
    /* Exit colour must keep the subsurface albedo's channel ordering: jade (0.22,0.68,0.42)
     * G > B > R, wax (0.95,0.76,0.42) R > G > B. A clamped/biased walk darkens the
     * long-mean-free-path channel and flips this ordering. */
    CHECK(jade[1] > jade[2] && jade[2] > jade[0] && jade[1] > 0.05f, "random-walk jade scatters green");
    CHECK(wax[0] > wax[1] && wax[1] > wax[2] && wax[0] > 0.05f, "random-walk wax scatters warm amber");

    /* Tier 4 CUDA/OptiX ground truth (host fallback when no CUDA driver) on the same scene. */
    {
        SageRtFrameBuffers fb_gt;
        CHECK(sage_rt_buffers_alloc(w, h, NULL, &fb_gt) == SAGE_OK, "alloc cuda fb");
        sage_rt_cuda_set_spp(16u);
        SageRtConfig gcfg = sage_rt_config_default();
        gcfg.preferred_backend = SAGE_RT_BACKEND_CUDA;
        gcfg.width = w; gcfg.height = h; gcfg.job_pool = jobs;
        SageRayTracer* gt = sage_rt_create(&gcfg, NULL);
        CHECK(gt != NULL && sage_rt_trace_frame(gt, sc, &fp, &fb_gt) == SAGE_OK, "Tier 4 CUDA traced");
        CHECK(all_finite(fb_gt.noisy_radiance_rgba, (size_t)w * h), "Tier 4 radiance finite");
        float rmse_gt = 0.0f, psnr_gt = 0.0f;
        sage_rt_hw_compare_psnr(fb.noisy_radiance_rgba, fb_gt.noisy_radiance_rgba, w, h, &rmse_gt, &psnr_gt);
        printf("  [INFO] Tier 4 CUDA (16 SPP) vs Tier 0 CPU path tracer (16 SPP): PSNR=%.2f dB (RMSE=%.4f)\n",
               psnr_gt, rmse_gt);
        CHECK(psnr_gt > 20.0f, "Tier 4 and Tier 0 path tracers converge to the same image");
        sage_rt_destroy(gt);
        sage_rt_buffers_free(&fb_gt, NULL);
    }

    /* Lobe-separated SVGF on the 1-SPP noisy path-traced frame. */
    fp.samples_per_pixel = 2u;
    CHECK(trace_cpu(sc, &fp, jobs, w, h, &fb), "low-SPP path trace for denoise");
    SageDenoiserConfig dcfg = sage_denoise_config_default();
    dcfg.preferred_backend = SAGE_DENOISER_SVGF_CPU;
    dcfg.width = w; dcfg.height = h; dcfg.job_pool = jobs;
    dcfg.enable_separated_lobes = 1;
    SageDenoiser* dn = sage_denoise_create(&dcfg, NULL);
    CHECK(dn != NULL, "lobe-separated SVGF created");
    float* out = (float*)sage_calloc(NULL, (size_t)w * h * 4u, sizeof(float));
    CHECK(out != NULL, "denoise output");
    CHECK(sage_denoise_run(dn, &fb, out) == SAGE_OK, "lobe-separated SVGF ran");
    SageDenoiserStats ds;
    sage_denoise_get_stats(dn, &ds);
    CHECK(all_finite(out, (size_t)w * h), "denoised output finite");
    CHECK(ds.output_variance < ds.input_variance, "lobe-separated SVGF reduces variance");
    printf("  [PASS] CPU path tracer (16 SPP, NEE + random-walk BSSRDF): jade=(%.3f,%.3f,%.3f) wax=(%.3f,%.3f,%.3f); "
           "separated-lobe SVGF var %.4f -> %.4f\n",
           jade[0], jade[1], jade[2], wax[0], wax[1], wax[2], ds.input_variance, ds.output_variance);
    sage_free(NULL, out);
    sage_denoise_destroy(dn);
    sage_rt_buffers_free(&fb, NULL);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* 5. Exit criterion: cross-tier PSNR                                        */
/* ------------------------------------------------------------------------- */
static int test_cross_tier(SageRtScene* sc, SageJobPool* jobs, const char* pack_dir, const char* pack_file) {
    SageRtFrameParams fp = make_params();
    SageRtFrameBuffers fb_cpu, fb_vk, fb_mtl;
    CHECK(sage_rt_buffers_alloc(M18_W, M18_H, NULL, &fb_cpu) == SAGE_OK &&
          sage_rt_buffers_alloc(M18_W, M18_H, NULL, &fb_vk) == SAGE_OK &&
          sage_rt_buffers_alloc(M18_W, M18_H, NULL, &fb_mtl) == SAGE_OK, "alloc tier fbs");
    CHECK(trace_cpu(sc, &fp, jobs, M18_W, M18_H, &fb_cpu), "Tier 0 CPU reference");
    int have_vk = 0, have_mtl = 0;

    /* Tier 1 · Vulkan Compute SW-RT */
    SageGpuDevice* gpu = NULL;
    SageVfs* vfs = NULL;
    SageAssetManager* mgr = NULL;
    if (pack_dir && pack_file) {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gpu = sage_gpu_device_create(&gcfg);
    }
    if (gpu) {
        vfs = sage_vfs_stdio_create(pack_dir, NULL);
        SageAssetManagerConfig acfg = sage_asset_manager_config_default();
        mgr = sage_asset_manager_create(&acfg, NULL);
        CHECK(vfs && mgr && sage_asset_mount_pack(mgr, vfs, pack_file) == SAGE_OK, "mount demo.sagepack");
        SageAssetHandle h_rt = 0u;
        SageShaderAssetView v_rt;
        CHECK(sage_asset_load(mgr, "shaders/rt_trace", SAGE_ASSET_SHADER, &h_rt) == SAGE_OK &&
              sage_asset_get_shader(mgr, h_rt, &v_rt) == SAGE_OK, "load shaders/rt_trace");
        SageRtConfig vcfg = sage_rt_config_default();
        vcfg.preferred_backend = SAGE_RT_BACKEND_VK_COMPUTE;
        vcfg.width = M18_W; vcfg.height = M18_H; vcfg.gpu = gpu; vcfg.compute_shader = &v_rt;
        SageRayTracer* vk = sage_rt_create(&vcfg, NULL);
        CHECK(vk != NULL, "Tier 1 Vulkan Compute RT created");
        CHECK(sage_rt_upload_scene(vk, sc) == SAGE_OK, "upload BVH + material SSBOs");
        CHECK(sage_rt_trace_frame(vk, sc, &fp, &fb_vk) == SAGE_OK, "Tier 1 traced");
        SageRtStats st;
        sage_rt_get_stats(vk, &st);
        CHECK(st.active_backend == SAGE_RT_BACKEND_VK_COMPUTE, "Vulkan Compute active");
        printf("  [INFO] Tier 1 Vulkan Compute SW-RT: %.2f ms, GPU=%.1f KiB\n",
               st.trace_time_ms, (double)st.gpu_bytes_used / 1024.0);
        sage_rt_destroy(vk);
        have_vk = 1;
    } else {
        printf("  [SKIP] Tier 1 Vulkan Compute (no Vulkan ICD or demo.sagepack)\n");
    }

    /* Tier 3 · Metal 3 HW RT */
    SageRtHwCaps caps;
    sage_rt_hw_query_caps(NULL, &caps);
    if (caps.metal_rt_available && caps.metal_hw_raytracing) {
        SageRtConfig mcfg = sage_rt_config_default();
        mcfg.preferred_backend = SAGE_RT_BACKEND_METAL;
        mcfg.width = M18_W; mcfg.height = M18_H;
        SageRayTracer* mtl = sage_rt_create(&mcfg, NULL);
        CHECK(mtl != NULL, "Tier 3 Metal 3 RT created");
        CHECK(sage_rt_upload_scene(mtl, sc) == SAGE_OK, "Metal BLAS/TLAS + material buffer");
        CHECK(sage_rt_trace_frame(mtl, sc, &fp, &fb_mtl) == SAGE_OK, "Tier 3 traced");
        SageRtStats st;
        sage_rt_get_stats(mtl, &st);
        CHECK(st.active_backend == SAGE_RT_BACKEND_METAL, "Metal active");
        printf("  [INFO] Tier 3 Metal 3 HW RT ('%s'): %.2f ms, GPU=%.1f KiB\n",
               caps.metal_device_name, st.trace_time_ms, (double)st.gpu_bytes_used / 1024.0);
        sage_rt_destroy(mtl);
        have_mtl = 1;
    } else {
        printf("  [SKIP] Tier 3 Metal 3 HW RT (no hardware ray tracing on this host)\n");
    }

    float rmse = 0.0f, psnr = 0.0f;
    if (have_vk) {
        sage_rt_hw_compare_psnr(fb_cpu.noisy_radiance_rgba, fb_vk.noisy_radiance_rgba, M18_W, M18_H, &rmse, &psnr);
        /* compare_psnr caps at 99 dB; also report raw HDR deltas so a capped score
         * still proves the GPU produced its own (float-rounding-level) image. */
        double max_abs = 0.0;
        uint32_t differing = 0u;
        for (uint32_t i = 0u; i < M18_W * M18_H * 4u; ++i) {
            double d = fabs((double)fb_cpu.noisy_radiance_rgba[i] - (double)fb_vk.noisy_radiance_rgba[i]);
            if (d > max_abs) max_abs = d;
            if (d > 0.0) differing++;
        }
        printf("  [%s] Vulkan Compute vs CPU reference: PSNR=%.2f dB (RMSE=%.4f, max |dHDR|=%.2e, %u values differ)\n",
               psnr >= M18_EXIT_PSNR_DB ? "PASS" : "FAIL", psnr, rmse, max_abs, differing);
        CHECK(differing > 0u, "Vulkan Compute output is an independent GPU image");
        CHECK(psnr >= M18_EXIT_PSNR_DB, "Tier 1 Vulkan Compute >= 30 dB vs Tier 0 CPU");
    }
    if (have_mtl) {
        sage_rt_hw_compare_psnr(fb_cpu.noisy_radiance_rgba, fb_mtl.noisy_radiance_rgba, M18_W, M18_H, &rmse, &psnr);
        printf("  [%s] Metal 3 vs CPU reference: PSNR=%.2f dB (RMSE=%.4f)\n",
               psnr >= M18_EXIT_PSNR_DB ? "PASS" : "FAIL", psnr, rmse);
        CHECK(psnr >= M18_EXIT_PSNR_DB, "Tier 3 Metal 3 >= 30 dB vs Tier 0 CPU");
    }
    if (have_vk && have_mtl) {
        sage_rt_hw_compare_psnr(fb_vk.noisy_radiance_rgba, fb_mtl.noisy_radiance_rgba, M18_W, M18_H, &rmse, &psnr);
        printf("  [%s] Metal 3 vs Vulkan Compute: PSNR=%.2f dB (RMSE=%.4f)\n",
               psnr >= M18_EXIT_PSNR_DB ? "PASS" : "FAIL", psnr, rmse);
        CHECK(psnr >= M18_EXIT_PSNR_DB, "Tier 3 Metal 3 >= 30 dB vs Tier 1 Vulkan Compute");
    }

    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);
    if (gpu) sage_gpu_device_destroy(gpu);
    sage_rt_buffers_free(&fb_cpu, NULL);
    sage_rt_buffers_free(&fb_vk, NULL);
    sage_rt_buffers_free(&fb_mtl, NULL);
    return 0;
}

int main(int argc, char** argv) {
    const char* pack_dir = (argc >= 3) ? argv[1] : NULL;
    const char* pack_file = (argc >= 3) ? argv[2] : NULL;
    printf("Running sage_m18_cornell_test (full-spectrum BSDF/BTDF/random-walk BSSRDF across RT tiers)...\n");

    sage_rt_hw_register_all();
    (void)sage_rt_metal_register();

    build_bust_mesh();
    if (mesh_signed_volume(g_bust_verts, g_bust_idx, BUST_ICOUNT) < 0.0) flip_winding(g_bust_idx, BUST_ICOUNT);

    SageMaterialLibConfig lcfg = sage_material_lib_config_default();
    SageMaterialLib* lib = sage_material_lib_create(&lcfg, NULL);
    M18Materials mats;
    memset(&mats, 0, sizeof(mats));
    CHECK(lib && build_materials(lib, &mats), "material library");

    SageJobPoolConfig jcfg = { 4u };
    SageJobPool* jobs = sage_jobs_create(&jcfg);
    CHECK(jobs != NULL, "job pool");

    SageRtScene* sc = build_cornell_scene(lib, &mats);
    CHECK(sc != NULL, "Cornell-style M18 scene");
    printf("  [INFO] Cornell scene: %u primitives (2 x %u-tri busts), %u BVH nodes\n",
           sage_rt_scene_primitive_count(sc), BUST_ICOUNT / 3u, sage_rt_scene_bvh_node_count(sc));

    if (test_material_table(sc, lib, &mats, jobs) != 0) return 1;
    if (test_closed_mesh_media(lib, &mats, jobs) != 0) return 1;
    if (test_dispersion(sc, jobs) != 0) return 1;
    if (test_path_tracer(sc, jobs) != 0) return 1;
    if (test_cross_tier(sc, jobs, pack_dir, pack_file) != 0) return 1;

    sage_rt_scene_destroy(sc);
    sage_jobs_destroy(jobs);
    sage_material_lib_destroy(lib);
    printf("ALL sage_m18_cornell_test CHECKS PASSED!\n");
    return 0;
}
