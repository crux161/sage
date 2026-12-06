/*
 * SAGE M8.5 Decoupled Hybrid Ray Tracing & SVGF Demo (sage_rt_demo).
 *
 * Interactive real-time hybrid ray-traced plaza showcasing:
 *   - Vulkan Compute SW-RT (RK3588 Mali-G610 8x8 Valhall workgroups) OR
 *     Tier 0 CPU Reference BVH/SDF oracle (--backend=ink)
 *   - Compact 32-byte linear SAH BVH + SAGESDF1 coarse off-screen AO/GI
 *   - Sparse 1-ray-per-4-pixel checkerboard tracing + SVGF spatiotemporal denoiser
 *
 * Controls:
 *   D         : Toggle SVGF spatiotemporal denoiser (noisy vs reconstructed)
 *   Q         : Toggle sparse quarter-res (1 ray / 4 px) vs full-res tracing
 *   F         : Toggle SAGESDF1 coarse ambient occlusion
 *   C         : Toggle Vulkan Compute SW-RT vs CPU Reference BVH/SDF oracle
 *   Esc       : Quit
 */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_denoise.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_rt.h"
#include "sage/sage_rt_hw.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct RtDemoState {
    const char* pack_dir;
    SageRtBackendKind requested_rt;
    SageDenoiserBackendKind requested_dn;
    SageAssetManager* assets;
    SageGpuDevice* vk_gpu;
    SageRtScene* scene;
    SageRayTracer* rt_active;
    SageRayTracer* rt_vk;
    SageRayTracer* rt_cpu;
    SageRayTracer* rt_metal;
    SageRayTracer* rt_cuda;
    SageDenoiser* dn_active;
    SageDenoiser* dn_vk;
    SageDenoiser* dn_cpu;
    SageDenoiser* dn_npu;
    SageRtFrameBuffers bufs;
    float* denoised_rgba;
    uint8_t* display_rgba8;
    uint32_t rt_w, rt_h;

    int rt_mode; /* 0=metal, 1=vk_compute, 2=cuda_gt, 3=cpu_ref */
    int use_npu;
    int enable_denoise;
    int sparse_quarter;
    int enable_sdf_gi;
    float sim_time;
    uint32_t frame_idx;
    int prev_keys[6];
    float last_in_var;
    float last_out_var;
};

static void norm3(float v[3]) {
    float l = std::sqrt(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}

static void cross3(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1]*b[2] - a[2]*b[1];
    out[1] = a[2]*b[0] - a[0]*b[2];
    out[2] = a[0]*b[1] - a[1]*b[0];
}

extern "C" void rt_ink_blit(float out_rgba[4], float fx, float fy,
                            float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const RtDemoState* st = static_cast<const RtDemoState*>(ud);
    if (!st || !st->display_rgba8 || st->rt_w == 0u || st->rt_h == 0u) {
        out_rgba[0] = 0.2f; out_rgba[1] = 0.3f; out_rgba[2] = 0.4f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((fx / (rx > 0.0f ? rx : 1.0f)) * (float)st->rt_w);
    int sy = (int)((1.0f - (fy / (ry > 0.0f ? ry : 1.0f))) * (float)st->rt_h);
    if (sx < 0) sx = 0; else if (sx >= (int)st->rt_w) sx = (int)st->rt_w - 1;
    if (sy < 0) sy = 0; else if (sy >= (int)st->rt_h) sy = (int)st->rt_h - 1;
    const uint8_t* px = &st->display_rgba8[((size_t)sy * (size_t)st->rt_w + (size_t)sx) * 4u];
    out_rgba[0] = px[0] * (1.0f / 255.0f);
    out_rgba[1] = px[1] * (1.0f / 255.0f);
    out_rgba[2] = px[2] * (1.0f / 255.0f);
    out_rgba[3] = 1.0f;
}

extern "C" void rt_frame(SageApp* app, float dt, void* ud) {
    RtDemoState* st = static_cast<RtDemoState*>(ud);
    const SageInput* in = sage_app_input(app);
    st->sim_time += dt;

    if (in) {
        int kd = sage_input_key_down(in, SAGE_KEY_D);
        if (kd && !st->prev_keys[0]) st->enable_denoise = !st->enable_denoise;
        st->prev_keys[0] = kd;

        int kq = sage_input_key_down(in, SAGE_KEY_Q);
        if (kq && !st->prev_keys[1]) st->sparse_quarter = !st->sparse_quarter;
        st->prev_keys[1] = kq;

        int kf = sage_input_key_down(in, SAGE_KEY_F);
        if (kf && !st->prev_keys[2]) st->enable_sdf_gi = !st->enable_sdf_gi;
        st->prev_keys[2] = kf;

        int kc = sage_input_key_down(in, SAGE_KEY_C);
        if (kc && !st->prev_keys[3]) {
            st->rt_mode = (st->rt_mode + 1) % 4;
            if (st->rt_mode == 0 && st->rt_metal) st->rt_active = st->rt_metal;
            else if (st->rt_mode == 1 && st->rt_vk) st->rt_active = st->rt_vk;
            else if (st->rt_mode == 2 && st->rt_cuda) st->rt_active = st->rt_cuda;
            else st->rt_active = st->rt_cpu;
            if (st->dn_active) sage_denoise_reset_history(st->dn_active);
        }
        st->prev_keys[3] = kc;

        int kn = sage_input_key_down(in, SAGE_KEY_N);
        if (kn && !st->prev_keys[4] && st->dn_npu) {
            st->use_npu = !st->use_npu;
            st->dn_active = st->use_npu ? st->dn_npu : (st->dn_vk ? st->dn_vk : st->dn_cpu);
            sage_denoise_reset_history(st->dn_active);
        }
        st->prev_keys[4] = kn;
    }

    /* Smooth orbiting camera */
    float ang = st->sim_time * 0.45f;
    SageRtFrameParams fp = {};
    fp.cam_pos[0] = std::sin(ang) * 5.2f;
    fp.cam_pos[1] = 2.0f + 0.35f * std::sin(ang * 1.3f);
    fp.cam_pos[2] = std::cos(ang) * 5.2f - 2.8f;

    float target[3] = { 0.0f, 1.1f, -2.8f };
    fp.cam_forward[0] = target[0] - fp.cam_pos[0];
    fp.cam_forward[1] = target[1] - fp.cam_pos[1];
    fp.cam_forward[2] = target[2] - fp.cam_pos[2];
    norm3(fp.cam_forward);
    float world_up[3] = { 0.0f, 1.0f, 0.0f };
    cross3(fp.cam_forward, world_up, fp.cam_right);
    norm3(fp.cam_right);
    cross3(fp.cam_right, fp.cam_forward, fp.cam_up);
    fp.fov_y_rad = 0.92f;
    fp.prev_view_proj[0] = 1.0f; fp.prev_view_proj[5] = 1.0f;
    fp.prev_view_proj[10] = 1.0f; fp.prev_view_proj[15] = 1.0f;

    fp.sun_dir[0] = 0.48f; fp.sun_dir[1] = 0.76f; fp.sun_dir[2] = 0.44f;
    norm3(fp.sun_dir);
    fp.sun_color[0] = 1.45f; fp.sun_color[1] = 1.32f; fp.sun_color[2] = 1.12f;
    fp.sky_zenith[0] = 0.20f; fp.sky_zenith[1] = 0.44f; fp.sky_zenith[2] = 0.86f;
    fp.sky_horizon[0] = 0.74f; fp.sky_horizon[1] = 0.84f; fp.sky_horizon[2] = 0.94f;
    fp.frame_index = st->frame_idx++;
    fp.enable_ssr = 1;
    fp.enable_sdf_gi = st->enable_sdf_gi;
    fp.sparse_quarter = st->sparse_quarter;

    SageRayTracer* active_rt = st->rt_active ? st->rt_active : st->rt_cpu;
    SageDenoiser* active_dn = st->dn_active ? st->dn_active : st->dn_cpu;

    if (sage_rt_trace_frame(active_rt, st->scene, &fp, &st->bufs) == SAGE_OK) {
        const float* hdr = st->bufs.noisy_radiance_rgba;
        if (st->enable_denoise && active_dn &&
            sage_denoise_run(active_dn, &st->bufs, st->denoised_rgba) == SAGE_OK) {
            hdr = st->denoised_rgba;
            SageDenoiserStats ds;
            sage_denoise_get_stats(active_dn, &ds);
            st->last_in_var = ds.input_variance;
            st->last_out_var = ds.output_variance;
        }
        sage_rt_tonemap_to_rgba8(hdr, st->rt_w, st->rt_h, 1.0f, st->display_rgba8);
    }
}

extern "C" SageResult rt_init(SageApp* app, void* ud) {
    RtDemoState* st = static_cast<RtDemoState*>(ud);
    st->rt_w = 240u;
    st->rt_h = 135u;
    st->enable_denoise = 1;
    st->sparse_quarter = 1;
    st->enable_sdf_gi = 1;

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    /* Build hybrid RT showcase scene (reflective chrome sphere, emissive orbs, pillars, mirror floor) */
    st->scene = sage_rt_scene_create(32u, NULL);
    if (!st->scene) return SAGE_ERR_NOMEM;
    {
        float mn[3] = { -14.0f, -0.4f, -14.0f }, mx[3] = { 14.0f, 0.0f, 14.0f }, alb[3] = { 0.45f, 0.47f, 0.50f };
        sage_rt_scene_add_box(st->scene, mn, mx, alb, 0.14f, 0.35f, NULL);
    }
    {
        float c[3] = { 0.0f, 1.2f, -2.8f }, alb[3] = { 0.90f, 0.92f, 0.96f };
        sage_rt_scene_add_sphere(st->scene, c, 1.2f, alb, 0.06f, 0.95f, NULL);
    }
    {
        float mn[3] = { -3.2f, 0.0f, -4.0f }, mx[3] = { -1.8f, 2.6f, -2.2f }, alb[3] = { 0.86f, 0.32f, 0.18f };
        sage_rt_scene_add_box(st->scene, mn, mx, alb, 0.80f, 0.0f, NULL);
    }
    {
        float mn[3] = { 1.8f, 0.0f, -4.6f }, mx[3] = { 3.2f, 2.2f, -3.2f }, alb[3] = { 0.18f, 0.58f, 0.84f };
        sage_rt_scene_add_box(st->scene, mn, mx, alb, 0.55f, 0.1f, NULL);
    }
    {
        float c[3] = { 1.6f, 0.75f, -1.5f }, alb[3] = { 1.0f, 0.75f, 0.25f }, em[3] = { 2.8f, 1.35f, 0.25f };
        sage_rt_scene_add_sphere(st->scene, c, 0.52f, alb, 0.2f, 0.0f, em);
    }
    if (sage_rt_scene_build(st->scene) != SAGE_OK) return SAGE_ERR_NOMEM;
    {
        float smin[3] = { -6.0f, -0.5f, -8.0f }, smax[3] = { 6.0f, 4.5f, 4.0f };
        (void)sage_rt_scene_bake_sdf(st->scene, smin, smax, 24u, 12u, 24u);
    }

    if (sage_rt_buffers_alloc(st->rt_w, st->rt_h, NULL, &st->bufs) != SAGE_OK) return SAGE_ERR_NOMEM;
    st->denoised_rgba = static_cast<float*>(sage_calloc(NULL, (size_t)st->rt_w * st->rt_h * 4u, sizeof(float)));
    st->display_rgba8 = static_cast<uint8_t*>(sage_calloc(NULL, (size_t)st->rt_w * st->rt_h * 4u, 1u));

    sage_rt_hw_register_all();
    (void)sage_rt_metal_register();

    /* CPU Reference Oracle + SVGF_CPU + RK3588 NPU INT8 Denoiser */
    SageRtConfig ccfg = sage_rt_config_default();
    ccfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    ccfg.width = st->rt_w; ccfg.height = st->rt_h; ccfg.job_pool = sage_app_jobs(app);
    st->rt_cpu = sage_rt_create(&ccfg, NULL);

    SageDenoiserConfig cdcfg = sage_denoise_config_default();
    cdcfg.preferred_backend = SAGE_DENOISER_SVGF_CPU;
    cdcfg.width = st->rt_w; cdcfg.height = st->rt_h; cdcfg.job_pool = sage_app_jobs(app);
    st->dn_cpu = sage_denoise_create(&cdcfg, NULL);

    SageDenoiserConfig npucfg = sage_denoise_config_default();
    npucfg.preferred_backend = SAGE_DENOISER_NPU_RK3588;
    npucfg.width = st->rt_w; npucfg.height = st->rt_h; npucfg.job_pool = sage_app_jobs(app);
    st->dn_npu = sage_denoise_create(&npucfg, NULL);

    /* Tier 3: Native Apple Silicon Metal 3 Hardware RT */
    SageRtConfig mcfg = sage_rt_config_default();
    mcfg.preferred_backend = SAGE_RT_BACKEND_METAL;
    mcfg.width = st->rt_w; mcfg.height = st->rt_h;
    st->rt_metal = sage_rt_create(&mcfg, NULL);
    if (st->rt_metal) (void)sage_rt_upload_scene(st->rt_metal, st->scene);

    /* Tier 4: CUDA / OptiX Unbiased Multi-SPP Ground Truth */
    sage_rt_cuda_set_spp(4u);
    SageRtConfig gcfg_gt = sage_rt_config_default();
    gcfg_gt.preferred_backend = SAGE_RT_BACKEND_CUDA;
    gcfg_gt.width = st->rt_w; gcfg_gt.height = st->rt_h; gcfg_gt.job_pool = sage_app_jobs(app);
    st->rt_cuda = sage_rt_create(&gcfg_gt, NULL);

    /* Tier 1: Vulkan Compute SW-RT + SVGF_VK_COMP */
    if (st->requested_rt == SAGE_RT_BACKEND_AUTO || st->requested_rt == SAGE_RT_BACKEND_VK_COMPUTE) {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        st->vk_gpu = sage_gpu_device_create(&gcfg);
        SageAssetHandle h_rt = 0u, h_sv = 0u;
        SageShaderAssetView v_rt = {}, v_sv = {};
        if (st->vk_gpu &&
            sage_asset_load(st->assets, "shaders/rt_trace", SAGE_ASSET_SHADER, &h_rt) == SAGE_OK &&
            sage_asset_get_shader(st->assets, h_rt, &v_rt) == SAGE_OK &&
            sage_asset_load(st->assets, "shaders/rt_svgf", SAGE_ASSET_SHADER, &h_sv) == SAGE_OK &&
            sage_asset_get_shader(st->assets, h_sv, &v_sv) == SAGE_OK) {
            SageRtConfig vcfg = sage_rt_config_default();
            vcfg.preferred_backend = SAGE_RT_BACKEND_VK_COMPUTE;
            vcfg.width = st->rt_w; vcfg.height = st->rt_h;
            vcfg.gpu = st->vk_gpu; vcfg.compute_shader = &v_rt;
            st->rt_vk = sage_rt_create(&vcfg, NULL);
            if (st->rt_vk) (void)sage_rt_upload_scene(st->rt_vk, st->scene);

            SageDenoiserConfig vdcfg = sage_denoise_config_default();
            vdcfg.preferred_backend = SAGE_DENOISER_SVGF_VK_COMP;
            vdcfg.width = st->rt_w; vdcfg.height = st->rt_h;
            vdcfg.gpu = st->vk_gpu; vdcfg.compute_shader = &v_sv;
            st->dn_vk = sage_denoise_create(&vdcfg, NULL);
        }
    }

    if (st->requested_rt == SAGE_RT_BACKEND_METAL && st->rt_metal) st->rt_active = st->rt_metal;
    else if (st->requested_rt == SAGE_RT_BACKEND_VK_COMPUTE && st->rt_vk) st->rt_active = st->rt_vk;
    else if (st->requested_rt == SAGE_RT_BACKEND_CUDA && st->rt_cuda) st->rt_active = st->rt_cuda;
    else if (st->requested_rt == SAGE_RT_BACKEND_CPU_REF) st->rt_active = st->rt_cpu;
    else st->rt_active = st->rt_metal ? st->rt_metal : (st->rt_vk ? st->rt_vk : st->rt_cpu);

    if (st->requested_dn == SAGE_DENOISER_NPU_RK3588 && st->dn_npu) {
        st->use_npu = 1;
        st->dn_active = st->dn_npu;
    } else {
        st->dn_active = st->dn_vk ? st->dn_vk : st->dn_cpu;
    }

    (void)sage_renderer_set_shader(sage_app_renderer(app), rt_ink_blit, st);
    return SAGE_OK;
}

extern "C" void rt_shutdown(SageApp*, void* ud) {
    RtDemoState* st = static_cast<RtDemoState*>(ud);
    SageRayTracer* active_rt = st->rt_active ? st->rt_active : st->rt_cpu;
    SageDenoiser* active_dn = st->dn_active ? st->dn_active : st->dn_cpu;
    if (active_rt && active_dn) {
        SageRtStats rs;
        SageDenoiserStats ds;
        sage_rt_get_stats(active_rt, &rs);
        sage_denoise_get_stats(active_dn, &ds);
        std::printf("M13 RT Summary: frames=%u, rt=%s, denoiser=%s, res=%ux%u, "
                    "var=%.4f->%.4f, RT=%.2f ms, Denoise=%.2f ms, GPU=%.2f MiB\n",
                    st->frame_idx,
                    sage_rt_backend_name(rs.active_backend),
                    sage_denoise_backend_name(ds.active_backend),
                    rs.width, rs.height,
                    st->last_in_var, st->last_out_var,
                    rs.trace_time_ms, ds.denoise_time_ms,
                    (double)(rs.gpu_bytes_used + ds.gpu_bytes_used) / (1024.0 * 1024.0));
    }
    sage_denoise_destroy(st->dn_npu);
    sage_denoise_destroy(st->dn_vk);
    sage_denoise_destroy(st->dn_cpu);
    sage_rt_destroy(st->rt_metal);
    sage_rt_destroy(st->rt_cuda);
    sage_rt_destroy(st->rt_vk);
    sage_rt_destroy(st->rt_cpu);
    sage_rt_buffers_free(&st->bufs, NULL);
    sage_free(NULL, st->denoised_rgba);
    sage_free(NULL, st->display_rgba8);
    sage_rt_scene_destroy(st->scene);
    sage_gpu_device_destroy(st->vk_gpu);
    sage_asset_manager_destroy(st->assets);
}

} /* namespace */

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    SageRtBackendKind req_rt = SAGE_RT_BACKEND_AUTO;
    SageDenoiserBackendKind req_dn = SAGE_DENOISER_AUTO;
#ifdef SAGE_DEFAULT_PACK_DIR
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
#else
    const char* pack_dir = ".";
#endif

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) app_cfg.vsync = SAGE_VSYNC_OFF;
        else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* v = argv[i] + 10;
            if (std::strcmp(v, "metal") == 0) req_rt = SAGE_RT_BACKEND_METAL;
            else if (std::strcmp(v, "vulkan") == 0 || std::strcmp(v, "vk") == 0) req_rt = SAGE_RT_BACKEND_VK_COMPUTE;
            else if (std::strcmp(v, "cuda") == 0 || std::strcmp(v, "gt") == 0) req_rt = SAGE_RT_BACKEND_CUDA;
            else if (std::strcmp(v, "ink") == 0 || std::strcmp(v, "cpu") == 0) req_rt = SAGE_RT_BACKEND_CPU_REF;
        } else if (std::strncmp(argv[i], "--denoiser=", 11) == 0) {
            const char* v = argv[i] + 11;
            if (std::strcmp(v, "npu") == 0) req_dn = SAGE_DENOISER_NPU_RK3588;
            else if (std::strcmp(v, "svgf") == 0) req_dn = SAGE_DENOISER_SVGF_VK_COMP;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) pack_dir = argv[i] + 11;
        else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) app_cfg.bench_seconds = std::atof(argv[i] + 16);
    }

    app_cfg.title = "SAGE M13 · Hybrid HW/SW Ray Tracing (Metal 3 / Vulkan / CUDA GT / NPU)";
    app_cfg.enable_gpu = 0;
    SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
    sdl_cfg.title = app_cfg.title;
    sdl_cfg.width = app_cfg.width;
    sdl_cfg.height = app_cfg.height;
    sdl_cfg.vsync = app_cfg.vsync;
    sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;

    SagePlatform* plat = sage_platform_sdl3_create(&sdl_cfg, NULL);
    if (!plat) return 1;
    SageApp* app = sage_app_create(plat, &app_cfg, NULL);
    if (!app) { sage_platform_destroy(plat); return 1; }

    std::printf("Build: %s\n", sage_build_id_string());
    std::printf("Controls: D denoiser, N NPU/SVGF toggle, Q quarter-res, F SAGESDF1 AO, C cycle RT backend\n");

    RtDemoState state = {};
    state.pack_dir = pack_dir;
    state.requested_rt = req_rt;
    state.requested_dn = req_dn;
    const SageResult r = sage_app_run(app, rt_init, rt_frame, rt_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
