/* SPDX-License-Identifier: Apache-2.0 */
/*
 * S1 verification test:
 *   - Vulkan device / texture / sampler interop & native render-pass hook
 *   - Multi-viewport + thumbnail preview rendering on one shared SageGpuDevice
 *     inside a single GPU frame (zero-readback sampled output textures)
 *   - Desktop authoring VRAM budget (> 128 MiB + non-fatal warning threshold)
 *     vs strict KUMO 128 MiB deployment cap
 *   - Explicit SageGpuSwapchain handle lifecycle
 */
#include "sage/sage_asset.h"
#include "sage/sage_gpu.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct HookCheck {
    int called;
    void* cmd;
    uint64_t rp;
    int32_t w;
    int32_t h;
} HookCheck;

static void test_native_hook(SageGpuDevice* dev,
                             void* native_cmd,
                             uint64_t native_rp,
                             int32_t w,
                             int32_t h,
                             void* ud) {
    HookCheck* hc = (HookCheck*)ud;
    (void)dev;
    hc->called++;
    hc->cmd = native_cmd;
    hc->rp = native_rp;
    hc->w = w;
    hc->h = h;
}

static SageResult test_overlay_hook(SageGpuDevice* gpu,
                                    SageGpuRenderPass pass,
                                    int32_t w,
                                    int32_t h,
                                    void* ud) {
    (void)pass;
    (void)w;
    (void)h;
    return sage_gpu_cmd_invoke_native_pass_hook(gpu, test_native_hook, ud);
}

static int load_r3d_shaders(SageAssetManager* mgr, SageAssetHandle out_h[8], SageRender3DShaders* out) {
    static const char* kNames[8] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag"
    };
    SageShaderAssetView* dst[8];
    int i;
    memset(out, 0, sizeof(*out));
    dst[0] = &out->shadow_vs; dst[1] = &out->shadow_fs;
    dst[2] = &out->pbr_vs;    dst[3] = &out->pbr_fs;
    dst[4] = &out->debug_vs;  dst[5] = &out->debug_fs;
    dst[6] = &out->post_vs;   dst[7] = &out->post_fs;
    for (i = 0; i < 8; ++i) {
        if (sage_asset_load(mgr, kNames[i], SAGE_ASSET_SHADER, &out_h[i]) != SAGE_OK ||
            sage_asset_get_shader(mgr, out_h[i], dst[i]) != SAGE_OK) {
            return 0;
        }
    }
    return 1;
}

static uint64_t checksum_rgba(const uint8_t* px, size_t n) {
    uint64_t h = 14695981039346656037ull;
    size_t i;
    for (i = 0u; i < n; ++i) {
        h ^= (uint64_t)px[i];
        h *= 1099511628211ull;
    }
    return h;
}

int main(int argc, char** argv) {
    const char* pack_dir = (argc >= 2) ? argv[1] : NULL;
    const char* pack_name = (argc >= 3) ? argv[2] : NULL;

    /* 1. Verify KUMO 128 MiB hard cap vs Authoring > 128 MiB + warning threshold */
    {
        SageGpuDeviceConfig kcfg = sage_gpu_device_config_default();
        kcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        kcfg.budget_profile = SAGE_BUDGET_KUMO_128M;
        kcfg.memory_budget_bytes = 256u * 1024u;
        SageGpuDevice* kdev = sage_gpu_device_create(&kcfg);
        SageGpuBufferDesc bd;
        SageGpuBuffer b = 0u;
        if (!kdev) { fprintf(stderr, "KUMO ink device create failed\n"); return 1; }
        memset(&bd, 0, sizeof(bd));
        bd.size_bytes = 512u * 1024u;
        bd.usage = SAGE_GPU_BUFFER_STORAGE;
        if (sage_gpu_buffer_create(kdev, &bd, &b) != SAGE_ERR_LIMIT) {
            fprintf(stderr, "Expected KUMO budget cap to reject 512 KiB allocation\n");
            sage_gpu_device_destroy(kdev);
            return 1;
        }
        sage_gpu_device_destroy(kdev);
    }

    /* 2. Desktop Authoring GPU device (auto Vulkan -> GL -> Ink) */
    SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
    gcfg.preferred_backend = SAGE_GPU_BACKEND_AUTO;
    gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gcfg.budget_profile = SAGE_BUDGET_AUTHORING;
    gcfg.memory_budget_bytes = 512ull * 1024ull * 1024ull; /* 512 MiB > 128 MiB KUMO cap */
    gcfg.warning_budget_bytes = 1024u * 1024u;             /* 1 MiB non-fatal warning */
    SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
    if (!gpu) { fprintf(stderr, "Authoring GPU device create failed\n"); return 1; }

    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    if (info.budget_profile != SAGE_BUDGET_AUTHORING ||
        info.memory_budget_bytes < 256ull * 1024ull * 1024ull) {
        fprintf(stderr, "Authoring budget profile not reflected in SageGpuInfo\n");
        sage_gpu_device_destroy(gpu);
        return 1;
    }

    /* 3. Explicit multi-swapchain handle lifecycle (virtual/headless resize + size query) */
    {
        SageGpuSwapchainDesc scd;
        SageGpuSwapchain sc1 = 0u, sc2 = 0u;
        int32_t sw = 0, sh = 0;
        memset(&scd, 0, sizeof(scd));
        scd.width = 640;
        scd.height = 360;
        scd.vsync = 1;
        if (sage_gpu_swapchain_create(gpu, &scd, &sc1) != SAGE_OK || sc1 == 0u) {
            fprintf(stderr, "swapchain_create #1 failed\n");
            sage_gpu_device_destroy(gpu);
            return 1;
        }
        scd.width = 320;
        scd.height = 240;
        if (sage_gpu_swapchain_create(gpu, &scd, &sc2) != SAGE_OK || sc2 == 0u || sc2 == sc1) {
            fprintf(stderr, "swapchain_create #2 failed\n");
            sage_gpu_device_destroy(gpu);
            return 1;
        }
        if (sage_gpu_swapchain_resize_handle(gpu, sc1, 800, 450, 0) != SAGE_OK ||
            sage_gpu_swapchain_get_size(gpu, sc1, &sw, &sh) != SAGE_OK ||
            sw != 800 || sh != 450) {
            fprintf(stderr, "swapchain_resize_handle / get_size mismatch\n");
            sage_gpu_device_destroy(gpu);
            return 1;
        }
        sage_gpu_swapchain_destroy(gpu, sc1);
        sage_gpu_swapchain_destroy(gpu, sc2);
    }

    /* 4. Multi-viewport + thumbnail preview on ONE shared SageGpuDevice in ONE frame */
    SageVfs* vfs = NULL;
    SageAssetManager* mgr = NULL;
    SageAssetHandle sh_handles[8];
    SageRender3DShaders shaders;
    memset(sh_handles, 0, sizeof(sh_handles));
    memset(&shaders, 0, sizeof(shaders));
    if (pack_dir && pack_name) {
        vfs = sage_vfs_stdio_create(pack_dir, NULL);
        if (vfs) {
            SageAssetManagerConfig ac = sage_asset_manager_config_default();
            mgr = sage_asset_manager_create(&ac, NULL);
            if (mgr && sage_asset_mount_pack(mgr, vfs, pack_name) == SAGE_OK) {
                (void)load_r3d_shaders(mgr, sh_handles, &shaders);
            }
        }
    }

    SageRender3DConfig rc1 = sage_r3d_config_default();
    rc1.width = 256; rc1.height = 144; rc1.use_swapchain = 0; rc1.shadow_map_size = 512;
    rc1.disable_mip_bias_downgrade = 1;
    SageRender3DConfig rc2 = rc1;
    rc2.width = 192; rc2.height = 108;
    SageRender3DConfig rct = rc1;
    rct.width = 128; rct.height = 128;

    SageRender3D* vp1 = sage_r3d_create(gpu, &rc1, shaders.pbr_vs.spirv_words ? &shaders : NULL, NULL);
    SageRender3D* vp2 = sage_r3d_create(gpu, &rc2, shaders.pbr_vs.spirv_words ? &shaders : NULL, NULL);
    SageRender3D* thumb = sage_r3d_create(gpu, &rct, shaders.pbr_vs.spirv_words ? &shaders : NULL, NULL);
    if (!vp1 || !vp2 || !thumb) {
        fprintf(stderr, "Failed to create 3 concurrent SageRender3D viewports on one device\n");
        return 1;
    }

    HookCheck hc;
    memset(&hc, 0, sizeof(hc));
    if (info.backend == SAGE_GPU_BACKEND_VULKAN) {
        sage_r3d_set_overlay_callback(vp1, test_overlay_hook, &hc);
    }

    SageMesh3D box1 = 0u, sph2 = 0u, boxt = 0u;
    if (sage_r3d_mesh_create_box(vp1, 1.5f, 1.5f, 1.5f, &box1) != SAGE_OK ||
        sage_r3d_mesh_create_sphere(vp2, 1.0f, 12u, 16u, &sph2) != SAGE_OK ||
        sage_r3d_mesh_create_box(thumb, 1.0f, 1.0f, 1.0f, &boxt) != SAGE_OK) {
        fprintf(stderr, "Mesh creation failed\n");
        return 1;
    }

    SageCamera3D cam1 = sage_r3d_camera_default();
    cam1.position[0] = 3.0f; cam1.position[1] = 2.0f; cam1.position[2] = 4.0f;
    SageCamera3D cam2 = cam1;
    cam2.position[0] = -4.0f; cam2.position[1] = 1.5f; cam2.position[2] = 3.0f;
    SageSunLight3D sun = sage_r3d_sun_default();
    SagePostConfig3D post = sage_r3d_post_default();
    SageTransform tr;
    sage_transform_identity(&tr);
    SageMaterial3D m1 = sage_r3d_material_default();
    m1.base_color[0] = 0.85f; m1.base_color[1] = 0.2f; m1.base_color[2] = 0.15f;
    SageMaterial3D m2 = sage_r3d_material_default();
    m2.base_color[0] = 0.15f; m2.base_color[1] = 0.45f; m2.base_color[2] = 0.9f;

    sage_r3d_begin_scene(vp1, &cam1, &sun, &post);
    sage_r3d_submit_mesh(vp1, box1, &tr, &m1, 1);

    sage_r3d_begin_scene(vp2, &cam2, &sun, &post);
    sage_r3d_submit_mesh(vp2, sph2, &tr, &m2, 1);

    sage_r3d_begin_scene(thumb, &cam1, &sun, &post);
    sage_r3d_submit_mesh(thumb, boxt, &tr, &m2, 1);

    /* Render ALL THREE viewports inside ONE GPU frame! */
    if (sage_gpu_frame_begin(gpu) != SAGE_OK ||
        sage_r3d_render_in_frame(vp1) != SAGE_OK ||
        sage_r3d_render_in_frame(vp2) != SAGE_OK ||
        sage_r3d_render_in_frame(thumb) != SAGE_OK ||
        sage_gpu_frame_end(gpu) != SAGE_OK) {
        fprintf(stderr, "Multi-viewport single-frame render failed\n");
        return 1;
    }

    SageGpuTexture t1 = sage_r3d_output_texture(vp1);
    SageGpuTexture t2 = sage_r3d_output_texture(vp2);
    SageGpuTexture tt = sage_r3d_output_texture(thumb);
    if (!t1 || !t2 || !tt || t1 == t2 || t1 == tt) {
        fprintf(stderr, "Offscreen output textures invalid or aliased\n");
        return 1;
    }

    /* 5. Verify native Vulkan interop handles & layout == SHADER_READ_ONLY_OPTIMAL (5) */
    if (info.backend == SAGE_GPU_BACKEND_VULKAN) {
        SageGpuVkInteropInfo vki;
        SageGpuVkTextureInteropInfo ti1, ti2;
        SageGpuVkSamplerInteropInfo si;
        if (sage_gpu_vk_get_interop_info(gpu, &vki) != SAGE_OK ||
            !vki.instance || !vki.physical_device || !vki.device || !vki.graphics_queue) {
            fprintf(stderr, "sage_gpu_vk_get_interop_info returned invalid handles\n");
            return 1;
        }
        if (sage_gpu_texture_transition_for_sampling(gpu, t1) != SAGE_OK ||
            sage_gpu_vk_get_texture_interop(gpu, t1, &ti1) != SAGE_OK ||
            sage_gpu_vk_get_texture_interop(gpu, t2, &ti2) != SAGE_OK ||
            !ti1.image || !ti1.image_view || ti1.current_layout != 5 ||
            !ti2.image || !ti2.image_view || ti2.current_layout != 5 ||
            ti1.width != 256u || ti2.width != 192u) {
            fprintf(stderr, "Vulkan texture interop invalid (layout1=%d layout2=%d)\n",
                    ti1.current_layout, ti2.current_layout);
            return 1;
        }
        if (sage_gpu_vk_get_sampler_interop(gpu, sage_r3d_output_sampler(vp1), &si) != SAGE_OK ||
            !si.sampler) {
            fprintf(stderr, "Vulkan sampler interop invalid\n");
            return 1;
        }
        if (hc.called != 1 || !hc.cmd || !hc.rp || hc.w != 256 || hc.h != 144) {
            fprintf(stderr, "Native pass hook not invoked cleanly (called=%d w=%d h=%d)\n",
                    hc.called, hc.w, hc.h);
            return 1;
        }
    }

    /* 6. Verify authoring residency opt-out & non-fatal warning flag */
    sage_r3d_update_residency(vp1, mgr);
    {
        SageRender3DStats st;
        sage_r3d_get_stats(vp1, &st);
        if (st.active_mip_bias != 0u) {
            fprintf(stderr, "Expected disable_mip_bias_downgrade to keep mip_bias=0, got %u\n",
                    st.active_mip_bias);
            return 1;
        }
        if (st.vram_used_bytes > gcfg.warning_budget_bytes && !st.vram_warning_exceeded) {
            fprintf(stderr, "Expected non-fatal warning_budget_exceeded flag when > 1 MiB\n");
            return 1;
        }
    }

    /* 7. Readback sanity check across viewports */
    {
        uint8_t* b1 = (uint8_t*)calloc(1u, 256u * 144u * 4u);
        uint8_t* b2 = (uint8_t*)calloc(1u, 192u * 108u * 4u);
        if (sage_r3d_readback_rgba8(vp1, b1, 256 * 4) != SAGE_OK ||
            sage_r3d_readback_rgba8(vp2, b2, 192 * 4) != SAGE_OK) {
            fprintf(stderr, "Readback failed\n");
            return 1;
        }
        uint64_t c1 = checksum_rgba(b1, 256u * 144u * 4u);
        uint64_t c2 = checksum_rgba(b2, 192u * 108u * 4u);
        if (c1 == 0u || c2 == 0u || c1 == c2) {
            fprintf(stderr, "Viewport readbacks identical or empty\n");
            return 1;
        }
        free(b1);
        free(b2);
    }

    sage_r3d_destroy(thumb);
    sage_r3d_destroy(vp2);
    sage_r3d_destroy(vp1);
    if (mgr) sage_asset_manager_destroy(mgr);
    if (vfs) sage_vfs_destroy(vfs);
    sage_gpu_device_destroy(gpu);

    printf("sage_gpu_interop_test PASSED (backend=%s, 3 concurrent viewports, vk_hook=%d)\n",
           sage_gpu_backend_name(info.backend), hc.called);
    return 0;
}
