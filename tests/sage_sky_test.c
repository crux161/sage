/*
 * M5 unit & GPU integration test for sage_sky + sage_render3d volumetric atmosphere.
 *
 * Verifies:
 *   1. SAGEBIN1 "config/timecycle" loading from demo.sagepack.
 *   2. 24-hour circular astronomy & eased keyframes (midnight wrap, sun/moon/stars).
 *   3. Smooth weather preset transitions, REGIONAL overrides (GLOBAL/URBAN/COASTAL),
 *      stackable weather modifiers, wetness -> physics friction, lightning & delayed thunder.
 *   4. Multi-stem adaptive audio (QOA wind/rain stems + storm param + thunder cue).
 *   5. Tileable 3D Perlin-Worley noise atlas & CloudMapA/B bakers.
 *   6. CPU Ink & Vulkan 1.2 full quarter-res volumetric cloud + bilateral upsample +
 *      PBR cloud ground shadow + lightning rendering across Noon / Sunset / Storm.
 */
#include "sage/sage_asset.h"
#include "sage/sage_audio.h"
#include "sage/sage_gpu.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"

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

typedef struct LoadedSkyAssets {
    SageAssetHandle h_sh[12];
    SageAssetHandle h_schema;
    SageAssetHandle h_cloud_map;
    SageAssetHandle h_bank;
    SageRender3DShaders shaders;
    SageSchemaView timecycle_schema;
    SageTextureAssetView cloud_map_view;
    SageAudioBankView audio_bank;
    int has_cloud_map;
    int has_audio_bank;
} LoadedSkyAssets;

static int load_sky_assets(SageAssetManager* mgr, LoadedSkyAssets* out) {
    static const char* kNames[12] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag",
        "shaders/sky_vol.vert",    "shaders/sky_vol.frag",
        "shaders/sky_comp.vert",   "shaders/sky_comp.frag"
    };
    SageShaderAssetView* dst[12];
    int i;

    memset(out, 0, sizeof(*out));
    dst[0] = &out->shaders.shadow_vs;   dst[1] = &out->shaders.shadow_fs;
    dst[2] = &out->shaders.pbr_vs;      dst[3] = &out->shaders.pbr_fs;
    dst[4] = &out->shaders.debug_vs;    dst[5] = &out->shaders.debug_fs;
    dst[6] = &out->shaders.post_vs;     dst[7] = &out->shaders.post_fs;
    dst[8] = &out->shaders.sky_vol_vs;  dst[9] = &out->shaders.sky_vol_fs;
    dst[10] = &out->shaders.sky_comp_vs; dst[11] = &out->shaders.sky_comp_fs;

    for (i = 0; i < 12; ++i) {
        if (sage_asset_load(mgr, kNames[i], SAGE_ASSET_SHADER, &out->h_sh[i]) != SAGE_OK) return 0;
        if (sage_asset_get_shader(mgr, out->h_sh[i], dst[i]) != SAGE_OK) return 0;
        if (dst[i]->spirv_word_count == 0u || !dst[i]->glsl330_source || !dst[i]->essl310_source) return 0;
    }

    if (sage_asset_load(mgr, "config/timecycle", SAGE_ASSET_SCHEMA, &out->h_schema) != SAGE_OK ||
        sage_asset_get_schema(mgr, out->h_schema, &out->timecycle_schema) != SAGE_OK) {
        return 0;
    }

    if (sage_asset_load(mgr, "textures/cloud_map", SAGE_ASSET_TEXTURE, &out->h_cloud_map) == SAGE_OK &&
        sage_asset_get_texture(mgr, out->h_cloud_map, &out->cloud_map_view) == SAGE_OK) {
        out->has_cloud_map = 1;
    }
    if (sage_asset_load(mgr, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &out->h_bank) == SAGE_OK &&
        sage_asset_get_audio_bank(mgr, out->h_bank, &out->audio_bank) == SAGE_OK) {
        out->has_audio_bank = 1;
    }
    return 1;
}

static void test_timecycle_weather_and_audio(const LoadedSkyAssets* assets) {
    SageSkyConfig scfg = sage_sky_config_default();
    SageSky* sky = sage_sky_create(&scfg, NULL);
    const SageWeatherState* st;
    float fog_global, fog_urban, wind_global, wind_coastal;
    float fric_dry, fric_wet;
    int saw_thunder = 0;
    int i;

    CHECK(sky != NULL);
    if (!sky) return;

    CHECK(sage_sky_load_schema(sky, &assets->timecycle_schema) == SAGE_OK);

    /* Noon Clear vs Midnight Clear */
    sage_sky_set_weather(sky, SAGE_WEATHER_CLEAR);
    sage_sky_set_time_of_day(sky, 12.0f);
    st = sage_sky_state(sky);
    CHECK(st->is_night == 0);
    CHECK(st->sun_elevation > 0.70f);
    CHECK(st->sun_intensity > 2.0f);
    CHECK(st->stars_intensity < 0.01f);
    fric_dry = sage_sky_friction_for_surface(sky, 0.80f);
    CHECK(fabsf(fric_dry - 0.80f) < 0.01f);

    /* Wrap past midnight (23.5 + 1.0 -> 0.5) */
    sage_sky_set_time_of_day(sky, 23.5f);
    sage_sky_set_time_scale(sky, 1.0f);
    sage_sky_update(sky, 0.5f);
    sage_sky_update(sky, 0.5f);
    st = sage_sky_state(sky);
    CHECK(st->time_of_day_hours > 0.45f && st->time_of_day_hours < 0.55f);
    CHECK(st->is_night == 1);
    CHECK(st->stars_intensity > 0.5f);
    CHECK(st->moon_intensity > 0.2f);
    sage_sky_set_time_scale(sky, 0.0f);

    /* Regional overrides: GLOBAL vs URBAN (higher fog) vs COASTAL (higher wind) */
    sage_sky_set_time_of_day(sky, 14.0f);
    sage_sky_set_region(sky, SAGE_SKY_REGION_GLOBAL, 0.0f);
    fog_global = sage_sky_state(sky)->fog_density;
    wind_global = sage_sky_state(sky)->wind_speed_mps;

    sage_sky_set_region(sky, SAGE_SKY_REGION_URBAN, 0.0f);
    fog_urban = sage_sky_state(sky)->fog_density;
    CHECK(fog_urban > fog_global * 1.2f);

    sage_sky_set_region(sky, SAGE_SKY_REGION_COASTAL, 0.0f);
    wind_coastal = sage_sky_state(sky)->wind_speed_mps;
    CHECK(wind_coastal > wind_global * 1.2f);
    sage_sky_set_region(sky, SAGE_SKY_REGION_GLOBAL, 0.0f);

    /* Stackable modifier */
    {
        SageSkyModifier mod;
        float cov_before = sage_sky_state(sky)->cloud_coverage;
        memset(&mod, 0, sizeof(mod));
        mod.weight = 1.0f;
        mod.cloud_coverage_add = 0.35f;
        mod.fog_density_mult = 2.0f;
        CHECK(sage_sky_modifier_push(sky, &mod) == SAGE_OK);
        CHECK(sage_sky_state(sky)->cloud_coverage > cov_before + 0.25f);
        sage_sky_modifier_clear(sky);
        CHECK(fabsf(sage_sky_state(sky)->cloud_coverage - cov_before) < 0.01f);
    }

    /* Smooth transition CLEAR -> THUNDERSTORM, wetness -> friction, lightning -> thunder */
    sage_sky_transition_to(sky, SAGE_WEATHER_THUNDERSTORM, 1.0f);
    for (i = 0; i < 40; ++i) {
        sage_sky_update(sky, 0.05f);
    }
    st = sage_sky_state(sky);
    CHECK(st->current_preset == SAGE_WEATHER_THUNDERSTORM);
    CHECK(st->storm_intensity > 0.9f);
    CHECK(st->rain_intensity > 0.9f);
    CHECK(st->wetness > 0.35f);
    fric_wet = sage_sky_friction_for_surface(sky, 0.80f);
    CHECK(fric_wet < fric_dry - 0.10f);

    /* Trigger lightning at 300 m -> immediate flash, delayed thunder (~0.87s) */
    sage_sky_trigger_lightning(sky, 0.5f, 300.0f);
    CHECK(sage_sky_state(sky)->lightning_active == 1);
    CHECK(sage_sky_state(sky)->lightning_flash > 0.5f);
    for (i = 0; i < 30; ++i) {
        sage_sky_update(sky, 0.05f);
        if (sage_sky_state(sky)->thunder_triggered) saw_thunder = 1;
    }
    CHECK(saw_thunder == 1);

    /* Multi-stem QOA audio integration */
    if (assets->has_audio_bank) {
        SageAudioConfig acfg = sage_audio_config_default();
        SageAudioMixer* mixer = sage_audio_mixer_create(&acfg);
        uint32_t w_idx = 0u, r_idx = 0u, t_idx = 0u;
        CHECK(mixer != NULL);
        CHECK(sage_audio_bank_find_stream(&assets->audio_bank, "wind", &w_idx) == SAGE_OK);
        CHECK(sage_audio_bank_find_stream(&assets->audio_bank, "rain", &r_idx) == SAGE_OK);
        CHECK(sage_audio_bank_find_stream(&assets->audio_bank, "thunder", &t_idx) == SAGE_OK);
        if (mixer) {
            float wind_pcm[2048], rain_pcm[2048], thun_pcm[2048], mix_out[512];
            uint32_t gw = 0u, gr = 0u, gt = 0u;
            SageAudioClip cw = 0u, cr = 0u, ct = 0u;
            SageAudioBus bus = 0u;
            SageAudioStem sw = 0u, sr = 0u;
            SageAudioParameter sp = 0u;
            SageAudioEvent ev = 0u;
            float energy = 0.0f;

            CHECK(sage_audio_bank_decode_f32(&assets->audio_bank, w_idx, 0u, 2048u, wind_pcm, &gw) == SAGE_OK && gw > 0u);
            CHECK(sage_audio_bank_decode_f32(&assets->audio_bank, r_idx, 0u, 2048u, rain_pcm, &gr) == SAGE_OK && gr > 0u);
            CHECK(sage_audio_bank_decode_f32(&assets->audio_bank, t_idx, 0u, 2048u, thun_pcm, &gt) == SAGE_OK && gt > 0u);

            CHECK(sage_audio_bus_create(mixer, "weather", &bus) == SAGE_OK);
            CHECK(sage_audio_clip_register(mixer, wind_pcm, gw, 1u, &cw) == SAGE_OK);
            CHECK(sage_audio_clip_register(mixer, rain_pcm, gr, 1u, &cr) == SAGE_OK);
            CHECK(sage_audio_clip_register(mixer, thun_pcm, gt, 1u, &ct) == SAGE_OK);
            CHECK(sage_audio_stem_create(mixer, "wind", cw, bus, &sw) == SAGE_OK);
            CHECK(sage_audio_stem_create(mixer, "rain", cr, bus, &sr) == SAGE_OK);
            CHECK(sage_audio_parameter_create(mixer, "storm", 0.0f, &sp) == SAGE_OK);
            CHECK(sage_audio_event_create(mixer, "thunder", ct, bus, 0.1f, 1.0f, 0.8f, 0.9f, 1.1f, 2u, &ev) == SAGE_OK);
            CHECK(sage_audio_music_start(mixer, 1) == SAGE_OK);

            sage_sky_apply_audio(sky, mixer, sw, sr, sp, ev);
            CHECK(sage_audio_mix(mixer, mix_out, 256u) == SAGE_OK);
            for (i = 0; i < 512; ++i) energy += fabsf(mix_out[i]);
            CHECK(energy > 0.01f);
            sage_audio_mixer_destroy(mixer);
        }
    }

    sage_sky_destroy(sky);
}

static void test_noise_bakers(void) {
    uint8_t* noise = (uint8_t*)malloc((size_t)SAGE_SKY_NOISE_ATLAS_SIZE * SAGE_SKY_NOISE_ATLAS_SIZE * 4u);
    uint8_t* cmap = (uint8_t*)malloc((size_t)SAGE_SKY_CLOUD_MAP_SIZE * SAGE_SKY_CLOUD_MAP_SIZE * 4u);
    uint8_t mn = 255u, mx = 0u;
    size_t i;

    CHECK(noise && cmap);
    if (noise && cmap) {
        sage_sky_bake_noise_atlas(noise, 0x12345678u);
        sage_sky_bake_cloud_map(cmap, 0x87654321u);
        for (i = 0u; i < (size_t)SAGE_SKY_NOISE_ATLAS_SIZE * SAGE_SKY_NOISE_ATLAS_SIZE; ++i) {
            uint8_t r = noise[i * 4u];
            if (r < mn) mn = r;
            if (r > mx) mx = r;
        }
        CHECK((mx - mn) >= 80);

        mn = 255u; mx = 0u;
        for (i = 0u; i < (size_t)SAGE_SKY_CLOUD_MAP_SIZE * SAGE_SKY_CLOUD_MAP_SIZE; ++i) {
            uint8_t r = cmap[i * 4u];
            if (r < mn) mn = r;
            if (r > mx) mx = r;
        }
        CHECK((mx - mn) >= 60);
    }
    free(noise);
    free(cmap);
}

static size_t count_diff_pixels(const uint8_t* a, const uint8_t* b, size_t npix) {
    size_t i, diff = 0u;
    for (i = 0u; i < npix; ++i) {
        int dr = abs((int)a[i * 4u + 0u] - (int)b[i * 4u + 0u]);
        int dg = abs((int)a[i * 4u + 1u] - (int)b[i * 4u + 1u]);
        int db = abs((int)a[i * 4u + 2u] - (int)b[i * 4u + 2u]);
        if (dr + dg + db >= 12) diff++;
    }
    return diff;
}

static void render_sky_snapshot(SageRender3D* r3d,
                                SageSky* sky,
                                SageMesh3D m_plane,
                                SageMesh3D m_box,
                                uint8_t* out_rgba,
                                int32_t w) {
    SageCamera3D cam = sage_r3d_camera_default();
    SageSunLight3D sun;
    SagePostConfig3D post = sage_r3d_post_default();
    SageTransform tf;
    SageMaterial3D mat;

    /* Look slightly upward across arena floor + monoliths into the volumetric cloud sky */
    cam.position[0] = 0.0f; cam.position[1] = 2.2f; cam.position[2] = 9.0f;
    cam.target[0] = 0.0f;   cam.target[1] = 3.8f;   cam.target[2] = -6.0f;
    cam.fov_y_degrees = 58.0f;
    sage_r3d_sun_from_sky(sky, &sun);

    sage_r3d_begin_scene(r3d, &cam, &sun, &post);
    sage_transform_identity(&tf);
    mat = sage_r3d_material_default();
    mat.base_color[0] = 0.72f; mat.base_color[1] = 0.70f; mat.base_color[2] = 0.64f;
    (void)sage_r3d_submit_mesh(r3d, m_plane, &tf, &mat, 0);

    tf.position_m[0] = -2.2f; tf.position_m[1] = 1.1f; tf.position_m[2] = 0.0f;
    mat.base_color[0] = 0.78f; mat.base_color[1] = 0.36f; mat.base_color[2] = 0.28f;
    (void)sage_r3d_submit_mesh(r3d, m_box, &tf, &mat, 1);

    CHECK(sage_r3d_render(r3d) == SAGE_OK);
    CHECK(sage_r3d_readback_rgba8(r3d, out_rgba, w * 4) == SAGE_OK);
}

static void test_sky_ink_and_vulkan(SageAssetManager* mgr, const LoadedSkyAssets* assets) {
    SageSkyConfig scfg = sage_sky_config_default();
    SageSky* sky = sage_sky_create(&scfg, NULL);
    CHECK(sky != NULL);
    if (!sky) return;
    CHECK(sage_sky_load_schema(sky, &assets->timecycle_schema) == SAGE_OK);

    /* 1. Ink fallback test (runs everywhere, including KUMO QEMU) */
    {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        SageGpuDevice* gpu;
        SageRender3DConfig rcfg = sage_r3d_config_default();
        SageRender3D* r3d;
        SageMesh3D mp = 0u, mb = 0u;
        const int32_t w = 128, h = 72;
        uint8_t* img_noon = (uint8_t*)malloc((size_t)w * (size_t)h * 4u);
        uint8_t* img_night = (uint8_t*)malloc((size_t)w * (size_t)h * 4u);

        gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gcfg.surface_width = w; gcfg.surface_height = h;
        gpu = sage_gpu_device_create(&gcfg);
        rcfg.width = w; rcfg.height = h; rcfg.use_swapchain = 0;
        r3d = sage_r3d_create(gpu, &rcfg, &assets->shaders, NULL);
        CHECK(gpu && r3d && img_noon && img_night);
        if (r3d && img_noon && img_night) {
            sage_r3d_set_sky(r3d, sky);
            CHECK(sage_r3d_mesh_create_plane(r3d, 20.0f, 20.0f, &mp) == SAGE_OK);
            CHECK(sage_r3d_mesh_create_box(r3d, 1.0f, 2.0f, 1.0f, &mb) == SAGE_OK);

            sage_sky_set_time_of_day(sky, 12.0f);
            sage_sky_set_weather(sky, SAGE_WEATHER_CLEAR);
            render_sky_snapshot(r3d, sky, mp, mb, img_noon, w);

            sage_sky_set_time_of_day(sky, 0.5f);
            sage_sky_set_weather(sky, SAGE_WEATHER_THUNDERSTORM);
            render_sky_snapshot(r3d, sky, mp, mb, img_night, w);

            CHECK(count_diff_pixels(img_noon, img_night, (size_t)w * (size_t)h) > 1000u);
        }
        free(img_noon);
        free(img_night);
        sage_r3d_destroy(r3d);
        sage_gpu_device_destroy(gpu);
    }

    /* 2. Vulkan 1.2 full quarter-res volumetric clouds + bilateral upsample + lightning */
    {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        SageGpuDevice* gpu;
        const int32_t w = 256, h = 144;
        const size_t npix = (size_t)w * (size_t)h;

        gcfg.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gcfg.surface_width = w; gcfg.surface_height = h;
        gpu = sage_gpu_device_create(&gcfg);
        if (!gpu) {
            printf("sage_sky_test: Vulkan ICD unavailable on this host; skipping Vulkan volumetric sky tests\n");
        } else {
            SageRender3DConfig rcfg = sage_r3d_config_default();
            SageRender3D* r3d;
            SageMesh3D mp = 0u, mb = 0u;
            uint8_t* img_noon = (uint8_t*)malloc(npix * 4u);
            uint8_t* img_sunset = (uint8_t*)malloc(npix * 4u);
            uint8_t* img_storm = (uint8_t*)malloc(npix * 4u);
            SageRender3DStats stats;

            rcfg.width = w; rcfg.height = h;
            rcfg.shadow_map_size = 512;
            rcfg.use_swapchain = 0;
            rcfg.enable_shadows = 1;
            rcfg.enable_hdr_post = 1;
            r3d = sage_r3d_create(gpu, &rcfg, &assets->shaders, NULL);
            CHECK(r3d && img_noon && img_sunset && img_storm);

            if (r3d && img_noon && img_sunset && img_storm) {
                sage_r3d_set_sky(r3d, sky);
                /* Upload SAGETEX1 CloudMapA/B from demo.sagepack when available */
                if (assets->has_cloud_map) {
                    const uint8_t* rgba = NULL;
                    size_t rsz = 0u;
                    if (sage_asset_texture_get_mip(&assets->cloud_map_view, 0u,
                                                   SAGE_GPU_FORMAT_RGBA8_UNORM, &rgba, &rsz) == SAGE_OK &&
                        rgba && rsz >= (size_t)assets->cloud_map_view.width * assets->cloud_map_view.height * 4u) {
                        CHECK(sage_r3d_set_cloud_map_rgba8(r3d, rgba,
                                                           assets->cloud_map_view.width,
                                                           assets->cloud_map_view.height) == SAGE_OK);
                    }
                }
                CHECK(sage_r3d_mesh_create_plane(r3d, 22.0f, 22.0f, &mp) == SAGE_OK);
                CHECK(sage_r3d_mesh_create_box(r3d, 1.2f, 2.2f, 1.2f, &mb) == SAGE_OK);

                /* Snapshot 1: Noon Clear (GLOBAL) */
                sage_sky_set_region(sky, SAGE_SKY_REGION_GLOBAL, 0.0f);
                sage_sky_set_weather(sky, SAGE_WEATHER_CLEAR);
                sage_sky_set_time_of_day(sky, 12.0f);
                render_sky_snapshot(r3d, sky, mp, mb, img_noon, w);

                /* Snapshot 2: Sunset Partly Cloudy (COASTAL) */
                sage_sky_set_region(sky, SAGE_SKY_REGION_COASTAL, 0.0f);
                sage_sky_set_weather(sky, SAGE_WEATHER_PARTLY_CLOUDY);
                sage_sky_set_time_of_day(sky, 19.0f);
                render_sky_snapshot(r3d, sky, mp, mb, img_sunset, w);

                /* Snapshot 3: Night Thunderstorm + Active Branching Lightning Bolt (URBAN) */
                sage_sky_set_region(sky, SAGE_SKY_REGION_URBAN, 0.0f);
                sage_sky_set_weather(sky, SAGE_WEATHER_THUNDERSTORM);
                sage_sky_set_time_of_day(sky, 0.5f);
                sage_sky_trigger_lightning(sky, -1.57f, 450.0f);
                render_sky_snapshot(r3d, sky, mp, mb, img_storm, w);

                sage_r3d_update_residency(r3d, mgr);
                sage_r3d_get_stats(r3d, &stats);

                size_t d_ns = count_diff_pixels(img_noon, img_sunset, npix);
                size_t d_nt = count_diff_pixels(img_noon, img_storm, npix);
                size_t d_st = count_diff_pixels(img_sunset, img_storm, npix);
                CHECK(d_ns > 8000u);
                CHECK(d_nt > 8000u);
                CHECK(d_st > 8000u);
                CHECK(stats.vram_used_bytes > 0u);
                CHECK(stats.vram_used_bytes < (32u * 1024u * 1024u));

                printf("sage_sky_test: Vulkan 1.2 volumetric sky verified (Noon/Sunset/Storm diffs=%zu/%zu/%zu px, VRAM=%.2f MiB, %.2f ms)\n",
                       d_ns, d_nt, d_st,
                       (double)stats.vram_used_bytes / (1024.0 * 1024.0),
                       stats.gpu_time_ms);
            }

            free(img_noon);
            free(img_sunset);
            free(img_storm);
            sage_r3d_destroy(r3d);
            sage_gpu_device_destroy(gpu);
        }
    }

    sage_sky_destroy(sky);
}

int main(int argc, char** argv) {
    const char* pack_dir = (argc >= 2) ? argv[1] : ".";
    const char* pack_name = (argc >= 3) ? argv[2] : "demo.sagepack";
    SageVfs* vfs;
    SageAssetManagerConfig acfg;
    SageAssetManager* mgr;
    LoadedSkyAssets assets;

    test_noise_bakers();

    vfs = sage_vfs_stdio_create(pack_dir, NULL);
    CHECK(vfs != NULL);
    if (!vfs) return 1;

    acfg = sage_asset_manager_config_default();
    mgr = sage_asset_manager_create(&acfg, NULL);
    CHECK(mgr != NULL);
    if (!mgr) {
        sage_vfs_destroy(vfs);
        return 1;
    }

    if (sage_asset_mount_pack(mgr, vfs, pack_name) != SAGE_OK) {
        fprintf(stderr, "sage_sky_test: failed to mount %s/%s\n", pack_dir, pack_name);
        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(vfs);
        return 1;
    }

    CHECK(load_sky_assets(mgr, &assets) == 1);
    if (g_failures == 0) {
        test_timecycle_weather_and_audio(&assets);
        test_sky_ink_and_vulkan(mgr, &assets);
    }

    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(vfs);

    if (g_failures > 0) {
        fprintf(stderr, "sage_sky_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("sage_sky_test: all checks passed\n");
    return 0;
}
