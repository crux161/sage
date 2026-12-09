/* SPDX-License-Identifier: Apache-2.0 */
/* M20 GPU fluid/volume renderer: depth-aware liquid, sparse gas and streamed
 * SAGEVDB1 composite on Vulkan, including the GPU particle splat path. */
#include "sage/sage_fluid.h"
#include "sage/sage_fluid_render.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_render3d.h"
#include "sage/sage_volume.h"
#include "sage/sage_volume_pack.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
#define W 128
#define H 128

typedef struct Scene {
    SageGpuTexture color, depth, out;
    SageGpuRenderPass clear_pass;
} Scene;

static int make_scene(SageGpuDevice *gpu, Scene *s) {
    SageGpuTextureDesc td;
    SageGpuRenderPassDesc rp;
    memset(s, 0, sizeof(*s));
    memset(&td, 0, sizeof(td));
    td.width = W;
    td.height = H;
    td.mip_levels = 1;
    td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    td.usage = SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED |
               SAGE_GPU_TEXTURE_TRANSFER_SRC;
    if (sage_gpu_texture_create(gpu, &td, &s->color) != SAGE_OK ||
        sage_gpu_texture_create(gpu, &td, &s->out) != SAGE_OK)
        return 0;
    td.format = SAGE_GPU_FORMAT_D32_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT | SAGE_GPU_TEXTURE_SAMPLED;
    if (sage_gpu_texture_create(gpu, &td, &s->depth) != SAGE_OK)
        return 0;
    memset(&rp, 0, sizeof(rp));
    rp.color_attachment_count = 1;
    rp.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    rp.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
    rp.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
    rp.has_depth_attachment = 1;
    rp.depth_attachment.format = SAGE_GPU_FORMAT_D32_FLOAT;
    rp.depth_attachment.load_op = SAGE_GPU_LOAD_OP_CLEAR;
    rp.depth_attachment.store_op = SAGE_GPU_STORE_OP_STORE;
    return sage_gpu_render_pass_create(gpu, &rp, &s->clear_pass) == SAGE_OK;
}

static void destroy_scene(SageGpuDevice *gpu, Scene *s) {
    sage_gpu_texture_destroy(gpu, s->color);
    sage_gpu_texture_destroy(gpu, s->depth);
    sage_gpu_texture_destroy(gpu, s->out);
    sage_gpu_render_pass_destroy(gpu, s->clear_pass);
}

static int clear_scene(SageGpuDevice *gpu, Scene *s, float depth, uint8_t rgb[3]) {
    SageGpuRenderPassBegin rpb;
    memset(&rpb, 0, sizeof(rpb));
    rpb.render_pass = s->clear_pass;
    rpb.color_texture_count = 1;
    rpb.color_textures[0] = s->color;
    rpb.depth_texture = s->depth;
    rpb.color_clears[0].color[0] = (float)rgb[0] / 255.0f;
    rpb.color_clears[0].color[1] = (float)rgb[1] / 255.0f;
    rpb.color_clears[0].color[2] = (float)rgb[2] / 255.0f;
    rpb.color_clears[0].color[3] = 1.0f;
    rpb.depth_clear.depth = depth;
    rpb.width = W;
    rpb.height = H;
    if (sage_gpu_frame_begin(gpu) != SAGE_OK)
        return 0;
    if (sage_gpu_cmd_begin_render_pass(gpu, &rpb) != SAGE_OK ||
        sage_gpu_cmd_end_render_pass(gpu) != SAGE_OK) {
        (void)sage_gpu_frame_end(gpu);
        return 0;
    }
    return sage_gpu_frame_end(gpu) == SAGE_OK;
}

static void make_view(SageFluidRenderView *v) {
    SageMat4 view, proj, vp;
    const float eye[3] = {0, 0, 4}, target[3] = {0, 0, 0}, up[3] = {0, 1, 0};
    sage_mat4_look_at(eye, target, up, &view);
    sage_mat4_perspective(50.0f * (3.14159265f / 180.0f), 1.0f, .1f, 100.0f, 1, 1, &proj);
    sage_mat4_mul(&proj, &view, &vp);
    *v = sage_fluid_render_view_default();
    memcpy(v->view_proj, vp.m, sizeof(v->view_proj));
    v->camera_position[0] = 0;
    v->camera_position[1] = 0;
    v->camera_position[2] = 4;
    v->camera_forward[0] = 0;
    v->camera_forward[1] = 0;
    v->camera_forward[2] = -1;
    v->camera_right[0] = 1;
    v->camera_right[1] = 0;
    v->camera_right[2] = 0;
    v->camera_up[0] = 0;
    v->camera_up[1] = 1;
    v->camera_up[2] = 0;
    v->fov_y_radians = 50.0f * (3.14159265f / 180.0f);
    v->aspect = 1.0f;
    v->near_plane = .1f;
    v->far_plane = 100.0f;
    v->sun_direction[0] = -.3f;
    v->sun_direction[1] = -.8f;
    v->sun_direction[2] = -.5f;
    v->sun_intensity = 3.0f;
    v->width = W;
    v->height = H;
}

static int draw_and_read(SageGpuDevice *gpu, SageFluidRender *fr, Scene *s,
                         const SageFluidRenderView *v, uint8_t *pixels) {
    if (sage_gpu_frame_begin(gpu) != SAGE_OK)
        return 0;
    if (sage_fluid_render_draw(fr, s->color, s->depth, s->out, v) != SAGE_OK) {
        (void)sage_gpu_frame_end(gpu);
        return 0;
    }
    if (sage_gpu_frame_end(gpu) != SAGE_OK)
        return 0;
    return sage_gpu_texture_readback_rgba8(gpu, s->out, pixels, W * 4) == SAGE_OK;
}

static uint32_t changed_pixels(const uint8_t *a, const uint8_t *b, int tol) {
    uint32_t count = 0;
    for (int i = 0; i < W * H; ++i)
        if (abs((int)a[4 * i] - (int)b[4 * i]) > tol ||
            abs((int)a[4 * i + 1] - (int)b[4 * i + 1]) > tol ||
            abs((int)a[4 * i + 2] - (int)b[4 * i + 2]) > tol)
            ++count;
    return count;
}

static int all_equal(const uint8_t *a, const uint8_t *b, int tol) {
    return changed_pixels(a, b, tol) == 0;
}

static int test_liquid(SageGpuDevice *gpu, Scene *s, const SageFluidRenderView *v,
                       SageFluidRender *fr, uint8_t *scene_px, uint8_t *out_px) {
    SageFluidConfig c = sage_fluid_config_default();
    SageFluidParticle p[512];
    SageFluidWorld *world;
    SageFluidRenderStats stats;
    uint32_t i;
    memset(p, 0, sizeof(p));
    for (i = 0; i < 512; ++i) {
        p[i].position[0] = ((int)(i % 8) - 3.5f) * .09f;
        p[i].position[1] = ((int)(i / 8 % 8) - 3.5f) * .09f;
        p[i].position[2] = ((int)(i / 64) - 3.5f) * .09f;
        p[i].temperature_k = 293;
    }
    c.backend = SAGE_FLUID_CPU_PBF;
    c.capacity = 512;
    c.spacing_m = .05f;
    c.gravity[1] = 0;
    world = sage_fluid_create(&c, NULL);
    CHECK(world);
    CHECK(sage_fluid_emit(world, p, 512) == SAGE_OK);
    CHECK(sage_fluid_render_set_liquid(fr, world, NULL) == SAGE_OK);
    {
        uint8_t rgb[3] = {33, 70, 110};
        CHECK(clear_scene(gpu, s, 1.0f, rgb));
        CHECK(sage_gpu_texture_readback_rgba8(gpu, s->color, scene_px, W * 4) == SAGE_OK);
        CHECK(draw_and_read(gpu, fr, s, v, out_px));
        printf("CPU liquid changed=%u center scene=(%u,%u,%u) out=(%u,%u,%u)\n",
               changed_pixels(scene_px, out_px, 1),
               scene_px[4 * (H / 2 * W + W / 2)], scene_px[4 * (H / 2 * W + W / 2) + 1],
               scene_px[4 * (H / 2 * W + W / 2) + 2],
               out_px[4 * (H / 2 * W + W / 2)], out_px[4 * (H / 2 * W + W / 2) + 1],
               out_px[4 * (H / 2 * W + W / 2) + 2]);
        CHECK(changed_pixels(scene_px, out_px, 1) > 200);
        sage_fluid_render_get_stats(fr, &stats);
        CHECK(stats.liquid_particles == 512 && stats.liquid_gpu == 0 &&
              stats.liquid_width == W && stats.draw_calls == 1);
        printf("CPU liquid: %u/16384 pixels shaded, %ux%u layer\n",
               changed_pixels(scene_px, out_px, 2), stats.liquid_width, stats.liquid_height);
        /* Depth occlusion: an opaque layer closer than the particles hides them. */
        CHECK(clear_scene(gpu, s, 0.5f, rgb));
        CHECK(sage_gpu_texture_readback_rgba8(gpu, s->color, scene_px, W * 4) == SAGE_OK);
        CHECK(draw_and_read(gpu, fr, s, v, out_px));
        CHECK(all_equal(scene_px, out_px, 1));
    }
    sage_fluid_render_clear(fr, 1);
    sage_fluid_destroy(world);
    /* GPU particle buffer splat (Vulkan compute path). */
    c = sage_fluid_config_default();
    c.backend = SAGE_FLUID_VK_PBF;
    c.gpu = gpu;
    c.capacity = 8;
    c.gravity[1] = 0;
    world = sage_fluid_create(&c, NULL);
    CHECK(world);
    memset(p, 0, sizeof(p));
    for (i = 0; i < 8; ++i) {
        p[i].position[0] = -.1f + .05f * (float)i;
        p[i].temperature_k = 293;
    }
    CHECK(sage_fluid_emit(world, p, 8) == SAGE_OK);
    CHECK(sage_fluid_render_set_liquid(fr, world, NULL) == SAGE_OK);
    {
        uint8_t rgb[3] = {33, 70, 110};
        CHECK(clear_scene(gpu, s, 1.0f, rgb));
        CHECK(sage_gpu_texture_readback_rgba8(gpu, s->color, scene_px, W * 4) == SAGE_OK);
        CHECK(draw_and_read(gpu, fr, s, v, out_px));
        sage_fluid_render_get_stats(fr, &stats);
        printf("GPU liquid stats: particles=%u gpu=%d dispatches=%u layer=%ux%u changed=%u\n",
               stats.liquid_particles, stats.liquid_gpu, stats.compute_dispatches,
               stats.liquid_width, stats.liquid_height, changed_pixels(scene_px, out_px, 1));
        CHECK(stats.liquid_particles == 8 && stats.liquid_gpu == 1 &&
              stats.compute_dispatches == 2);
        CHECK(changed_pixels(scene_px, out_px, 1) > 0);
        printf("GPU liquid: compute splat + composite, %u px changed\n",
               changed_pixels(scene_px, out_px, 2));
    }
    sage_fluid_render_clear(fr, 1);
    sage_fluid_destroy(world);
    return 0;
}

static int test_gas(SageGpuDevice *gpu, Scene *s, const SageFluidRenderView *v,
                    SageFluidRender *fr, uint8_t *scene_px, uint8_t *out_px) {
    SageFluidConfig c = sage_fluid_config_default();
    SageFluidParticle src;
    SageFluidWorld *world;
    SageFluidRenderStats stats;
    uint8_t rgb[3] = {33, 70, 110};
    memset(&src, 0, sizeof(src));
    src.position[1] = -.4f;
    src.temperature_k = 1400;
    src.density = 1;
    c.backend = SAGE_FLUID_CPU_GAS;
    c.capacity = 4;
    c.fixed_dt = 1.0f / 60.0f;
    c.iterations = 8;
    c.gas_dimensions[0] = c.gas_dimensions[1] = c.gas_dimensions[2] = 16;
    c.gas_emitter_radius_m = .35f;
    for (int k = 0; k < 3; ++k) {
        c.bounds_min[k] = -1;
        c.bounds_max[k] = 1;
    }
    world = sage_fluid_create(&c, NULL);
    CHECK(world);
    CHECK(sage_fluid_emit(world, &src, 1) == SAGE_OK);
    for (int i = 0; i < 40; ++i)
        CHECK(sage_fluid_advance(world, c.fixed_dt, NULL, NULL, 0) == SAGE_OK);
    CHECK(sage_fluid_render_set_gas(fr, world) == SAGE_OK);
    CHECK(clear_scene(gpu, s, 1.0f, rgb));
    CHECK(sage_gpu_texture_readback_rgba8(gpu, s->color, scene_px, W * 4) == SAGE_OK);
    CHECK(draw_and_read(gpu, fr, s, v, out_px));
    sage_fluid_render_get_stats(fr, &stats);
    CHECK(stats.gas_cells == 16u * 16u * 16u && stats.draw_calls == 1);
    CHECK(changed_pixels(scene_px, out_px, 2) > 200);
    printf("gas volume: %u cells, %u px shaded\n", stats.gas_cells,
           changed_pixels(scene_px, out_px, 2));
    CHECK(clear_scene(gpu, s, 0.5f, rgb));
    CHECK(sage_gpu_texture_readback_rgba8(gpu, s->color, scene_px, W * 4) == SAGE_OK);
    CHECK(draw_and_read(gpu, fr, s, v, out_px));
    CHECK(all_equal(scene_px, out_px, 1));
    sage_fluid_render_clear(fr, 2);
    sage_fluid_destroy(world);
    return 0;
}

typedef struct VolumeFixture {
    uint8_t *bytes;
    size_t size;
    uint64_t read;
} VolumeFixture;

static SageResult volume_frame(void *context, uint32_t frame, SageVolumeSample *voxels,
                               size_t count) {
    (void)context;
    (void)frame;
    for (size_t i = 0; i < count; ++i) {
        uint32_t x = (uint32_t)(i % 16), y = (uint32_t)(i / 16 % 16), z = (uint32_t)(i / 256);
        float dx = (float)x - 7.5f, dy = (float)y - 7.5f, dz = (float)z - 7.5f;
        float r2 = dx * dx + dy * dy + dz * dz;
        float density = expf(-r2 / 24.0f) * 6.0f;
        voxels[i].density = density;
        voxels[i].temperature_k = 293.15f + density * 260.0f;
    }
    return SAGE_OK;
}

static SageResult volume_read(void *context, uint64_t offset, void *dst, size_t size) {
    VolumeFixture *f = (VolumeFixture *)context;
    if (offset > f->size || size > f->size - offset)
        return SAGE_ERR_ARGUMENT;
    memcpy(dst, f->bytes + offset, size);
    f->read += size;
    return SAGE_OK;
}

static int test_volume(SageGpuDevice *gpu, Scene *s, const SageFluidRenderView *v,
                       SageFluidRender *fr, uint8_t *scene_px, uint8_t *out_px) {
    SageVolumeBuildDesc build;
    VolumeFixture fixture;
    SageVolumeSource source;
    SageVolumeConfig vc = sage_volume_config_default();
    SageVolumePlayer *player;
    SageFluidRenderStats stats;
    uint8_t rgb[3] = {33, 70, 110};
    memset(&build, 0, sizeof(build));
    build.dimensions[0] = build.dimensions[1] = build.dimensions[2] = 16;
    build.frame_count = 1;
    build.mip_levels = 1;
    build.frames_per_second = 24;
    build.origin[0] = build.origin[1] = build.origin[2] = -1;
    build.voxel_size_m = .125f;
    build.density_max = 8;
    build.temperature_max_k = 2000;
    build.context = NULL;
    build.read_frame = volume_frame;
    build.encoding = SAGE_VOLUME_ENCODING_FP16;
    memset(&fixture, 0, sizeof(fixture));
    CHECK(sage_volume_compile(&build, NULL, &fixture.bytes, &fixture.size) == SAGE_OK);
    source.context = &fixture;
    source.size = fixture.size;
    source.read = volume_read;
    player = sage_volume_open(&vc, &source, NULL);
    CHECK(player);
    CHECK(sage_volume_seek(player, 0, 1) == SAGE_OK);
    CHECK(sage_fluid_render_set_volume(fr, player, 0) == SAGE_OK);
    CHECK(clear_scene(gpu, s, 1.0f, rgb));
    CHECK(sage_gpu_texture_readback_rgba8(gpu, s->color, scene_px, W * 4) == SAGE_OK);
    CHECK(draw_and_read(gpu, fr, s, v, out_px));
    sage_fluid_render_get_stats(fr, &stats);
    CHECK(stats.volume_cells == 16u * 16u * 16u && stats.draw_calls == 1);
    CHECK(changed_pixels(scene_px, out_px, 2) > 200);
    printf("cinematic volume: %u cells, %u px shaded\n", stats.volume_cells,
           changed_pixels(scene_px, out_px, 2));
    CHECK(clear_scene(gpu, s, 0.5f, rgb));
    CHECK(sage_gpu_texture_readback_rgba8(gpu, s->color, scene_px, W * 4) == SAGE_OK);
    CHECK(draw_and_read(gpu, fr, s, v, out_px));
    CHECK(all_equal(scene_px, out_px, 1));
    sage_fluid_render_clear(fr, 4);
    sage_volume_close(player);
    free(fixture.bytes);
    return 0;
}

int main(void) {
    SageGpuDeviceConfig gc = sage_gpu_device_config_default();
    SageGpuDevice *gpu;
    SageFluidRenderConfig rc;
    SageFluidRender *fr;
    SageFluidRenderView v;
    Scene scene;
    uint8_t *scene_px, *out_px;
    int result = 0;
    gc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    gc.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gc.surface_width = W;
    gc.surface_height = H;
    gpu = sage_gpu_device_create(&gc);
    if (!gpu) {
        puts("SKIP: Vulkan ICD unavailable");
        return 77;
    }
    rc = sage_fluid_render_config_default();
    rc.color_format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    rc.liquid_layer_scale = 1.0f;
    fr = sage_fluid_render_create(gpu, &rc, NULL);
    CHECK(fr);
    CHECK(make_scene(gpu, &scene));
    scene_px = (uint8_t *)malloc((size_t)W * H * 4);
    out_px = (uint8_t *)malloc((size_t)W * H * 4);
    CHECK(scene_px && out_px);
    make_view(&v);
    if (test_liquid(gpu, &scene, &v, fr, scene_px, out_px) ||
        test_gas(gpu, &scene, &v, fr, scene_px, out_px) ||
        test_volume(gpu, &scene, &v, fr, scene_px, out_px))
        result = 1;
    free(scene_px);
    free(out_px);
    destroy_scene(gpu, &scene);
    sage_fluid_render_destroy(fr);
    sage_gpu_device_destroy(gpu);
    if (!result)
        puts("sage_fluid_render_test PASSED");
    return result;
}
