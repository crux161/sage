/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M20 fluid & volume renderer (sage_fluid_render).
 *
 * Depth-aware composite of three open-core sources:
 *   - Tier 1 liquid: screen-space particle depth/thickness layers, bilateral
 *     surface reconstruction and M16-style Fresnel/refraction/Beer-Lambert
 *     shading of the resolved scene color.
 *   - Tier 2 gas: sparse Eulerian smoke/fire (SAGE_FLUID_CPU_GAS) ray marched
 *     with temperature blackbody emission.
 *   - Tier 3 cinematic: streamed SAGEVDB1 frame pairs sampled from a dense
 *     GPU upload of the currently published cache frames.
 *
 * The renderer records inside an active sage_gpu_frame_begin() block, outside
 * a render pass, and writes a composited HDR color into a caller target. The
 * intended integration is sage_r3d_set_volumetric_pass(); standalone tests may
 * call sage_fluid_render_draw directly with a depth texture.
 */
#ifndef SAGE_FLUID_RENDER_H
#define SAGE_FLUID_RENDER_H

#include "sage/sage_fluid.h"
#include "sage/sage_gpu.h"
#include "sage/sage_material.h"
#include "sage/sage_volume.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_FLUID_RENDER_ABI_VERSION 1u
#define SAGE_FLUID_RENDER_DEFAULT_MAX_PARTICLES 32768u
#define SAGE_FLUID_RENDER_DEFAULT_MAX_GAS_CELLS (64u * 64u * 64u)
#define SAGE_FLUID_RENDER_DEFAULT_MAX_VOLUME_CELLS (64u * 64u * 64u)

typedef struct SageFluidRenderConfig {
    uint32_t max_particles;
    uint32_t max_gas_cells;
    uint32_t max_volume_cells;
    float liquid_layer_scale;   /* Internal layer resolution scale, default 0.5 */
    float volume_extinction;    /* Extinction per density metre, default 0.35 */
    float volume_emission;      /* Emission gain, default 2.0 */
    float volume_step_scale;    /* Voxel step multiplier, default 0.75 */
    SageGpuFormat color_format; /* Output target format: RGBA16F (default) or RGBA8 */
} SageFluidRenderConfig;

typedef struct SageFluidRenderView {
    float view_proj[16];        /* Column-major, same convention as sage_render3d */
    float camera_position[3];
    float camera_forward[3];    /* Unit view direction */
    float camera_right[3];
    float camera_up[3];
    float near_plane, far_plane, fov_y_radians, aspect;
    float sun_direction[3];     /* Direction light travels */
    float sun_color[3];
    float sun_intensity;
    float sky_zenith[3];
    float sky_horizon[3];
    float exposure;
    float time_seconds;
    int32_t width, height;      /* Target dimensions; 0 uses the config default */
} SageFluidRenderView;

typedef struct SageFluidRenderStats {
    uint32_t liquid_particles, gas_cells, volume_cells;
    uint32_t liquid_width, liquid_height;
    uint32_t draw_calls, compute_dispatches;
    uint64_t gpu_bytes, host_bytes;
    int32_t liquid_gpu; /* 1 = particle buffer splatted on GPU; 0 = CPU upload */
} SageFluidRenderStats;

typedef struct SageFluidRender SageFluidRender;

SageFluidRenderConfig sage_fluid_render_config_default(void);
SageFluidRenderView sage_fluid_render_view_default(void);

SageFluidRender *sage_fluid_render_create(SageGpuDevice *gpu,
                                          const SageFluidRenderConfig *config,
                                          const SageAllocator *allocator);
void sage_fluid_render_destroy(SageFluidRender *renderer);

/* Borrowed sources; NULL clears an individual tier. sage_fluid_render_set_liquid
 * keeps a copy of the material description. */
SageResult sage_fluid_render_set_liquid(SageFluidRender *renderer, const SageFluidWorld *world,
                                        const SageMaterialDesc *material);
SageResult sage_fluid_render_set_gas(SageFluidRender *renderer, const SageFluidWorld *world);
SageResult sage_fluid_render_set_volume(SageFluidRender *renderer, const SageVolumePlayer *player,
                                        uint32_t mip);
/* Bitmask: 1 liquid, 2 gas, 4 cinematic volume. */
SageResult sage_fluid_render_clear(SageFluidRender *renderer, uint32_t tiers);

/* Records compute (liquid layers) and one fullscreen composite pass writing
 * out_color. scene_color/scene_depth are sampled; out_color must be RGBA16F
 * and distinct from scene_color. returns SAGE_ERR_NOT_FOUND when no tier is
 * active (the caller keeps its scene color). */
SageResult sage_fluid_render_draw(SageFluidRender *renderer, SageGpuTexture scene_color,
                                  SageGpuTexture scene_depth, SageGpuTexture out_color,
                                  const SageFluidRenderView *view);
void sage_fluid_render_get_stats(const SageFluidRender *renderer, SageFluidRenderStats *stats);

#ifdef __cplusplus
}
#endif
#endif
