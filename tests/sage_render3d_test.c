/*
 * M4 unit & GPU integration test for sage_render3d (3D Tile-Friendly PBR Renderer).
 *
 * Verifies:
 *   1. Pure-C99 3D matrix math & 6-plane frustum AABB culling (Vulkan & GL conventions).
 *   2. Loading all 8 M4 3D shaders + SAGEMSH2 mesh + SAGETEX1 textures from SAGEPAK2.
 *   3. CPU Ink fallback rendering, frustum culling stats, 3D debug draw, & residency budget.
 *   4. Full Vulkan 1.2 PBR pipeline (if Vulkan ICD available): D32_FLOAT sun shadow map,
 *      GPU-instanced metallic-roughness PBR, point lights, 3D debug wireframes,
 *      single-pass HDR post-processing (ACES vs AgX diff), resize, & VkPipelineCache
 *      save/load round-trip within the 128 MiB KUMO VRAM budget.
 */
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_gpu.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static void test_math_and_frustum(void) {
    SageMat4 view, proj_vk, proj_gl, vp_vk, vp_gl, ortho;
    SageFrustum3D f_vk, f_gl;
    const float eye[3] = { 0.0f, 3.0f, 10.0f };
    const float tgt[3] = { 0.0f, 0.0f, 0.0f };
    const float up[3] = { 0.0f, 1.0f, 0.0f };
    const float box_center_min[3] = { -1.0f, -1.0f, -1.0f };
    const float box_center_max[3] = {  1.0f,  1.0f,  1.0f };
    const float box_behind_min[3] = { -1.0f, -1.0f, 22.0f };
    const float box_behind_max[3] = {  1.0f,  1.0f, 24.0f };
    const float box_left_min[3]   = { -45.0f, -1.0f, -1.0f };
    const float box_left_max[3]   = { -42.0f,  1.0f,  1.0f };
    const float box_far_min[3]    = { -1.0f, -1.0f, -260.0f };
    const float box_far_max[3]    = {  1.0f,  1.0f, -255.0f };

    sage_mat4_look_at(eye, tgt, up, &view);
    sage_mat4_perspective(60.0f * (3.14159265f / 180.0f), 16.0f / 9.0f, 0.1f, 100.0f, 1, 1, &proj_vk);
    sage_mat4_perspective(60.0f * (3.14159265f / 180.0f), 16.0f / 9.0f, 0.1f, 100.0f, 0, 0, &proj_gl);
    sage_mat4_ortho(-16.0f, 16.0f, -16.0f, 16.0f, 0.5f, 64.0f, 1, 1, &ortho);
    CHECK(fabsf(ortho.m[0]) > 0.01f && fabsf(ortho.m[5]) > 0.01f);

    sage_mat4_mul(&proj_vk, &view, &vp_vk);
    sage_mat4_mul(&proj_gl, &view, &vp_gl);
    sage_frustum_extract(&vp_vk, 1, &f_vk);
    sage_frustum_extract(&vp_gl, 0, &f_gl);

    CHECK(sage_frustum_intersects_aabb(&f_vk, box_center_min, box_center_max) == 1);
    CHECK(sage_frustum_intersects_aabb(&f_vk, box_behind_min, box_behind_max) == 0);
    CHECK(sage_frustum_intersects_aabb(&f_vk, box_left_min, box_left_max) == 0);
    CHECK(sage_frustum_intersects_aabb(&f_vk, box_far_min, box_far_max) == 0);

    CHECK(sage_frustum_intersects_aabb(&f_gl, box_center_min, box_center_max) == 1);
    CHECK(sage_frustum_intersects_aabb(&f_gl, box_behind_min, box_behind_max) == 0);
    CHECK(sage_frustum_intersects_aabb(&f_gl, box_left_min, box_left_max) == 0);
    CHECK(sage_frustum_intersects_aabb(&f_gl, box_far_min, box_far_max) == 0);
}

typedef struct LoadedR3DAssets {
    SageAssetHandle h[8];
    SageAssetHandle h_mesh;
    SageAssetHandle h_tex;
    SageRender3DShaders shaders;
    SageMeshAssetView mesh_view;
} LoadedR3DAssets;

static int load_r3d_assets(SageAssetManager* mgr, LoadedR3DAssets* out) {
    static const char* kShaderNames[8] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag"
    };
    SageShaderAssetView* dst[8];
    int i;

    memset(out, 0, sizeof(*out));
    dst[0] = &out->shaders.shadow_vs;
    dst[1] = &out->shaders.shadow_fs;
    dst[2] = &out->shaders.pbr_vs;
    dst[3] = &out->shaders.pbr_fs;
    dst[4] = &out->shaders.debug_vs;
    dst[5] = &out->shaders.debug_fs;
    dst[6] = &out->shaders.post_vs;
    dst[7] = &out->shaders.post_fs;

    for (i = 0; i < 8; ++i) {
        if (sage_asset_load(mgr, kShaderNames[i], SAGE_ASSET_SHADER, &out->h[i]) != SAGE_OK) return 0;
        if (sage_asset_get_shader(mgr, out->h[i], dst[i]) != SAGE_OK) return 0;
        if (dst[i]->spirv_word_count == 0u || !dst[i]->glsl330_source || !dst[i]->essl310_source) {
            return 0;
        }
    }

    if (sage_asset_load(mgr, "meshes/arena_cube", SAGE_ASSET_MESH, &out->h_mesh) != SAGE_OK) return 0;
    if (sage_asset_get_mesh(mgr, out->h_mesh, &out->mesh_view) != SAGE_OK) return 0;

    if (sage_asset_mount_subpack(mgr, "subpacks/sprites.sagepack") == SAGE_OK) {
        (void)sage_asset_load(mgr, "textures/neko", SAGE_ASSET_TEXTURE, &out->h_tex);
    }
    return 1;
}

static void submit_test_scene(SageRender3D* r3d,
                              SageWorld* world,
                              SageMesh3D m_plane,
                              SageMesh3D m_box,
                              SageMesh3D m_sphere,
                              SageMesh3D m_gltf,
                              SageTonemapMode tonemap) {
    SageCamera3D cam = sage_r3d_camera_default();
    SageSunLight3D sun = sage_r3d_sun_default();
    SagePostConfig3D post = sage_r3d_post_default();
    SagePointLight3D pl;
    SageTransform tf;
    SageMaterial3D mat;
    const float dyn_col[3] = { 0.15f, 0.85f, 0.35f };
    const float sta_col[3] = { 0.25f, 0.55f, 0.90f };
    const float grid_col[3] = { 0.45f, 0.50f, 0.55f };
    const float ray_o[3] = { 0.0f, 2.5f, 0.0f };
    const float ray_d[3] = { 0.5f, -0.5f, 0.5f };
    int gx, gz;

    cam.position[0] = 6.5f; cam.position[1] = 5.5f; cam.position[2] = 9.0f;
    cam.target[0] = 0.0f;   cam.target[1] = 0.8f;   cam.target[2] = 0.0f;
    post.tonemap = tonemap;

    sage_r3d_begin_scene(r3d, &cam, &sun, &post);

    memset(&pl, 0, sizeof(pl));
    pl.position[0] = -2.5f; pl.position[1] = 2.0f; pl.position[2] = 2.0f;
    pl.radius = 9.0f;
    pl.color[0] = 1.0f; pl.color[1] = 0.58f; pl.color[2] = 0.28f;
    pl.intensity = 6.0f;
    (void)sage_r3d_add_point_light(r3d, &pl);

    pl.position[0] = 3.0f; pl.position[1] = 2.4f; pl.position[2] = -1.5f;
    pl.color[0] = 0.28f; pl.color[1] = 0.72f; pl.color[2] = 1.0f;
    pl.intensity = 5.5f;
    (void)sage_r3d_add_point_light(r3d, &pl);

    /* Floor plane */
    sage_transform_identity(&tf);
    mat = sage_r3d_material_default();
    mat.base_color[0] = 0.76f; mat.base_color[1] = 0.73f; mat.base_color[2] = 0.67f;
    mat.metallic = 0.0f; mat.roughness = 0.78f;
    (void)sage_r3d_submit_mesh(r3d, m_plane, &tf, &mat, 0);

    /* 3x3 instanced PBR boxes sweeping metallic & roughness */
    for (gz = -1; gz <= 1; ++gz) {
        for (gx = -1; gx <= 1; ++gx) {
            sage_transform_identity(&tf);
            tf.position_m[0] = (float)gx * 2.2f;
            tf.position_m[1] = 0.75f;
            tf.position_m[2] = (float)gz * 2.2f;
            mat = sage_r3d_material_default();
            mat.base_color[0] = 0.25f + 0.30f * (float)(gx + 1);
            mat.base_color[1] = 0.42f + 0.20f * (float)(gz + 1);
            mat.base_color[2] = 0.68f - 0.18f * (float)(gx + 1);
            mat.metallic = (gx == 1) ? 0.90f : 0.10f;
            mat.roughness = 0.22f + 0.30f * (float)(gz + 1);
            (void)sage_r3d_submit_mesh(r3d, m_box, &tf, &mat, 1);
        }
    }

    /* Emissive sphere (triggers HDR bloom) */
    sage_transform_identity(&tf);
    tf.position_m[0] = 0.0f; tf.position_m[1] = 2.4f; tf.position_m[2] = 0.0f;
    mat = sage_r3d_material_default();
    mat.base_color[0] = 1.0f; mat.base_color[1] = 0.78f; mat.base_color[2] = 0.35f;
    mat.metallic = 0.1f; mat.roughness = 0.25f; mat.emissive = 2.8f;
    (void)sage_r3d_submit_mesh(r3d, m_sphere, &tf, &mat, 1);

    /* SAGEMSH2 cube loaded from demo.sagepack */
    sage_transform_identity(&tf);
    tf.position_m[0] = -3.4f; tf.position_m[1] = 1.0f; tf.position_m[2] = 2.4f;
    tf.scale[0] = tf.scale[1] = tf.scale[2] = 1.2f;
    mat = sage_r3d_material_default();
    mat.base_color[0] = 0.88f; mat.base_color[1] = 0.34f; mat.base_color[2] = 0.26f;
    mat.metallic = 0.25f; mat.roughness = 0.35f;
    (void)sage_r3d_submit_mesh(r3d, m_gltf, &tf, &mat, 1);

    /* 2 off-frustum boxes that MUST be culled */
    sage_transform_identity(&tf);
    tf.position_m[0] = 0.0f; tf.position_m[1] = 0.5f; tf.position_m[2] = 55.0f;
    (void)sage_r3d_submit_mesh(r3d, m_box, &tf, &mat, 0);
    tf.position_m[0] = -80.0f; tf.position_m[1] = 0.5f; tf.position_m[2] = 0.0f;
    (void)sage_r3d_submit_mesh(r3d, m_box, &tf, &mat, 0);

    /* Immediate-mode 3D debug draw */
    sage_r3d_debug_grid(r3d, 6.0f, 2.0f, 0.02f, grid_col);
    sage_r3d_debug_ray(r3d, ray_o, ray_d, 2.5f, dyn_col);
    sage_r3d_debug_physics_world(r3d, world, dyn_col, sta_col);
}

static SageWorld* make_test_physics_ecs(void) {
    SageWorldConfig wcfg = { 16u, 1.0f / 60.0f, 8u };
    SageWorld* w = sage_ecs_world_create(&wcfg);
    SageEntity e_floor, e_ball;
    SageTransform tf;
    SagePhysicsBody pb;

    if (!w) return NULL;
    e_floor = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[1] = -0.25f;
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.flags = SAGE_PHYSICS_BODY_STATIC;
    pb.dimensions_m[0] = 8.0f; pb.dimensions_m[1] = 0.25f; pb.dimensions_m[2] = 8.0f;
    (void)sage_ecs_transform_set(w, e_floor, &tf);
    (void)sage_ecs_physics_body_set(w, e_floor, &pb);

    e_ball = sage_ecs_entity_create(w);
    sage_transform_identity(&tf);
    tf.position_m[1] = 2.4f;
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    pb.mass_kg = 1.5f;
    pb.dimensions_m[0] = 0.6f;
    (void)sage_ecs_transform_set(w, e_ball, &tf);
    (void)sage_ecs_physics_body_set(w, e_ball, &pb);
    return w;
}

static void test_r3d_ink(SageAssetManager* mgr, const LoadedR3DAssets* assets) {
    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    SageGpuDevice* gpu;
    SageRender3DConfig rcfg = sage_r3d_config_default();
    SageRender3D* r3d;
    SageWorld* world;
    SageMesh3D m_plane = 0u, m_box = 0u, m_sphere = 0u, m_gltf = 0u;
    SageRender3DStats stats;
    uint8_t* pixels;
    const int32_t w = 160, h = 90;

    gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gcfg.surface_width = w;
    gcfg.surface_height = h;
    gpu = sage_gpu_device_create(&gcfg);
    CHECK(gpu != NULL);
    if (!gpu) return;

    rcfg.width = w;
    rcfg.height = h;
    rcfg.use_swapchain = 0;
    r3d = sage_r3d_create(gpu, &rcfg, &assets->shaders, NULL);
    CHECK(r3d != NULL);
    world = make_test_physics_ecs();
    CHECK(world != NULL);

    if (r3d && world) {
        CHECK(sage_r3d_mesh_create_plane(r3d, 20.0f, 20.0f, &m_plane) == SAGE_OK);
        CHECK(sage_r3d_mesh_create_box(r3d, 1.0f, 1.5f, 1.0f, &m_box) == SAGE_OK);
        CHECK(sage_r3d_mesh_create_sphere(r3d, 0.65f, 12u, 20u, &m_sphere) == SAGE_OK);
        CHECK(sage_r3d_mesh_create_from_view(r3d, &assets->mesh_view, &m_gltf) == SAGE_OK);

        submit_test_scene(r3d, world, m_plane, m_box, m_sphere, m_gltf, SAGE_TONEMAP_ACES);
        CHECK(sage_r3d_render(r3d) == SAGE_OK);
        sage_r3d_update_residency(r3d, mgr);
        sage_r3d_get_stats(r3d, &stats);

        CHECK(stats.instances_submitted == 14u);
        CHECK(stats.instances_culled == 2u);
        CHECK(stats.instances_drawn == 12u);
        CHECK(stats.active_point_lights == 2u);
        CHECK(stats.debug_lines >= 30u);
        CHECK(stats.vram_budget_bytes == SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES);
        CHECK(stats.active_mip_bias == 0u);

        pixels = (uint8_t*)malloc((size_t)w * (size_t)h * 4u);
        CHECK(pixels != NULL);
        if (pixels) {
            memset(pixels, 0, (size_t)w * (size_t)h * 4u);
            CHECK(sage_r3d_readback_rgba8(r3d, pixels, w * 4) == SAGE_OK);
            CHECK(pixels[3] == 255u);
            CHECK((pixels[0] + pixels[1] + pixels[2]) > 80);
            free(pixels);
        }
    }

    sage_ecs_world_destroy(world);
    sage_r3d_destroy(r3d);
    sage_gpu_device_destroy(gpu);
}

static void test_r3d_vulkan(SageAssetManager* mgr, const LoadedR3DAssets* assets) {
    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    SageGpuDevice* gpu;
    SageRender3DConfig rcfg = sage_r3d_config_default();
    SageRender3D* r3d;
    SageWorld* world;
    SageMesh3D m_plane = 0u, m_box = 0u, m_sphere = 0u, m_gltf = 0u;
    SageRender3DStats stats;
    uint8_t* img_aces = NULL;
    uint8_t* img_agx = NULL;
    uint8_t* img_resize = NULL;
    const int32_t w = 256, h = 144;
    size_t i, npix = (size_t)w * (size_t)h;
    int min_luma = 255, max_luma = 0;
    size_t diff_pixels = 0u;
    size_t cache_size = 0u;
    void* cache_blob = NULL;

    gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gcfg.surface_width = w;
    gcfg.surface_height = h;
    gpu = sage_gpu_device_create(&gcfg);
    if (!gpu) {
        printf("sage_render3d_test: Vulkan ICD unavailable on this host; skipping Vulkan PBR tests\n");
        return;
    }

    rcfg.width = w;
    rcfg.height = h;
    rcfg.shadow_map_size = 512;
    rcfg.use_swapchain = 0;
    rcfg.enable_shadows = 1;
    rcfg.enable_hdr_post = 1;
    r3d = sage_r3d_create(gpu, &rcfg, &assets->shaders, NULL);
    CHECK(r3d != NULL);
    world = make_test_physics_ecs();
    CHECK(world != NULL);

    if (r3d && world) {
        CHECK(sage_r3d_mesh_create_plane(r3d, 22.0f, 22.0f, &m_plane) == SAGE_OK);
        CHECK(sage_r3d_mesh_create_box(r3d, 1.0f, 1.5f, 1.0f, &m_box) == SAGE_OK);
        CHECK(sage_r3d_mesh_create_sphere(r3d, 0.65f, 14u, 22u, &m_sphere) == SAGE_OK);
        CHECK(sage_r3d_mesh_create_from_view(r3d, &assets->mesh_view, &m_gltf) == SAGE_OK);

        img_aces = (uint8_t*)malloc(npix * 4u);
        img_agx = (uint8_t*)malloc(npix * 4u);
        CHECK(img_aces && img_agx);

        /* Frame 1: ACES tonemap + shadows + PBR + debug wireframes */
        submit_test_scene(r3d, world, m_plane, m_box, m_sphere, m_gltf, SAGE_TONEMAP_ACES);
        CHECK(sage_r3d_render(r3d) == SAGE_OK);
        sage_r3d_update_residency(r3d, mgr);
        sage_r3d_get_stats(r3d, &stats);

        CHECK(stats.draw_calls >= 6u);
        CHECK(stats.instances_culled == 2u);
        CHECK(stats.instances_drawn == 12u);
        CHECK(stats.triangles_drawn > 200u);
        CHECK(stats.vram_used_bytes > 0u);
        CHECK(stats.vram_used_bytes < (32u * 1024u * 1024u)); /* Well under 128 MiB KUMO budget */

        if (img_aces) {
            CHECK(sage_r3d_readback_rgba8(r3d, img_aces, w * 4) == SAGE_OK);
            for (i = 0u; i < npix; ++i) {
                int luma = (img_aces[i * 4u + 0u] * 3 +
                            img_aces[i * 4u + 1u] * 6 +
                            img_aces[i * 4u + 2u]) / 10;
                if (luma < min_luma) min_luma = luma;
                if (luma > max_luma) max_luma = luma;
            }
            /* Expect genuine 3D contrast: lit highlights + shaded/shadowed surfaces */
            CHECK(max_luma >= 180);
            CHECK(min_luma <= 140);
            CHECK((max_luma - min_luma) >= 80);
        }

        /* Frame 2: AgX tonemap — must visibly differ from ACES */
        submit_test_scene(r3d, world, m_plane, m_box, m_sphere, m_gltf, SAGE_TONEMAP_AGX);
        CHECK(sage_r3d_render(r3d) == SAGE_OK);
        if (img_agx && img_aces) {
            CHECK(sage_r3d_readback_rgba8(r3d, img_agx, w * 4) == SAGE_OK);
            for (i = 0u; i < npix; ++i) {
                int dr = abs((int)img_aces[i * 4u + 0u] - (int)img_agx[i * 4u + 0u]);
                int dg = abs((int)img_aces[i * 4u + 1u] - (int)img_agx[i * 4u + 1u]);
                int db = abs((int)img_aces[i * 4u + 2u] - (int)img_agx[i * 4u + 2u]);
                if (dr + dg + db >= 6) diff_pixels++;
            }
            CHECK(diff_pixels > 500u);
        }

        /* Persistent VkPipelineCache save & load round-trip */
        CHECK(sage_gpu_pipeline_cache_save(gpu, NULL, 0u, &cache_size) == SAGE_OK);
        CHECK(cache_size > 0u);
        if (cache_size > 0u) {
            cache_blob = malloc(cache_size);
            CHECK(cache_blob != NULL);
            if (cache_blob) {
                size_t written = 0u;
                CHECK(sage_gpu_pipeline_cache_save(gpu, cache_blob, cache_size, &written) == SAGE_OK);
                CHECK(written > 0u);
                CHECK(sage_gpu_pipeline_cache_load(gpu, cache_blob, written) == SAGE_OK);
                free(cache_blob);
            }
        }

        /* Resize render targets cleanly */
        CHECK(sage_r3d_resize(r3d, 320, 180) == SAGE_OK);
        submit_test_scene(r3d, world, m_plane, m_box, m_sphere, m_gltf, SAGE_TONEMAP_ACES);
        CHECK(sage_r3d_render(r3d) == SAGE_OK);
        img_resize = (uint8_t*)malloc(320u * 180u * 4u);
        if (img_resize) {
            CHECK(sage_r3d_readback_rgba8(r3d, img_resize, 320 * 4) == SAGE_OK);
            free(img_resize);
        }

        printf("sage_render3d_test: Vulkan 1.2 PBR verified (luma %d..%d, ACES vs AgX diff=%zu px, cache=%zu B, VRAM=%.2f MiB, %.2f ms)\n",
               min_luma, max_luma, diff_pixels, cache_size,
               (double)stats.vram_used_bytes / (1024.0 * 1024.0),
               stats.gpu_time_ms);
    }

    free(img_aces);
    free(img_agx);
    sage_ecs_world_destroy(world);
    sage_r3d_destroy(r3d);
    sage_gpu_device_destroy(gpu);
}

int main(int argc, char** argv) {
    const char* pack_dir = (argc >= 2) ? argv[1] : ".";
    const char* pack_name = (argc >= 3) ? argv[2] : "demo.sagepack";
    SageVfs* vfs;
    SageAssetManager* mgr;
    LoadedR3DAssets assets;

    test_math_and_frustum();

    vfs = sage_vfs_stdio_create(pack_dir, NULL);
    CHECK(vfs != NULL);
    if (!vfs) return 1;

    {
        SageAssetManagerConfig acfg = sage_asset_manager_config_default();
        mgr = sage_asset_manager_create(&acfg, NULL);
    }
    CHECK(mgr != NULL);
    if (!mgr) {
        sage_vfs_destroy(vfs);
        return 1;
    }

    if (sage_asset_mount_pack(mgr, vfs, pack_name) != SAGE_OK) {
        fprintf(stderr, "sage_render3d_test: failed to mount %s/%s\n", pack_dir, pack_name);
        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(vfs);
        return 1;
    }

    CHECK(load_r3d_assets(mgr, &assets) == 1);
    if (g_failures == 0) {
        test_r3d_ink(mgr, &assets);
        test_r3d_vulkan(mgr, &assets);
    }

    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);

    if (g_failures > 0) {
        fprintf(stderr, "sage_render3d_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("sage_render3d_test: all checks passed\n");
    return 0;
}
