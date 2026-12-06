#include "sage/sage_renderer.h"

#include "eshi/eshi.h"

#include <cstdlib>
#include <new>

#define SAGE_DEFAULT_TILE_SIZE 32

struct SageRendererFrame {
    SageFragmentShaderFn shader;
    const void* user_data;
    SageRenderScene scene;
};

struct SageRenderer {
    EshiWorld* eshi_world;
    SageRendererFrame frame;
    int32_t width;
    int32_t height;
    int32_t interpolate;
    int32_t tile_size;
    SageJobPool* job_pool;
    SageTransform* blended;
    uint32_t blended_capacity;
};

extern "C" void sage_eshi_material_shader(float out_rgba[4],
                                           float frag_x,
                                           float frag_y,
                                           float resolution_x,
                                           float resolution_y,
                                           float time_seconds,
                                           const void* uniforms) {
    const SageRendererFrame* frame =
        static_cast<const SageRendererFrame*>(uniforms);
    if (!frame || !frame->shader) {
        out_rgba[0] = 0.0f;
        out_rgba[1] = 0.0f;
        out_rgba[2] = 0.0f;
        out_rgba[3] = 1.0f;
        return;
    }

    frame->shader(out_rgba, frag_x, frag_y, resolution_x, resolution_y,
                  time_seconds, &frame->scene, frame->user_data);
}

namespace {

bool valid_size(int32_t width, int32_t height) {
    return width > 0 && height > 0 && width <= INT32_MAX / 4;
}

EshiWorld* create_eshi_world(SageRenderer* renderer, int32_t width, int32_t height) {
    EshiConfig eshi_config = eshi_config_default();
    eshi_config.width = width;
    eshi_config.height = height;
    eshi_config.grade = ESHI_GRADE_INK;
    EshiWorld* world = eshi_world_create(&eshi_config);
    if (!world) return NULL;

    EshiMaterial material = {};
    material.cpu_shader = sage_eshi_material_shader;
    material.uniform_data = &renderer->frame;
    material.uniform_size = sizeof(renderer->frame);
    if (eshi_material_set(world, &material) != ESHI_OK) {
        eshi_world_destroy(world);
        return NULL;
    }
    return world;
}

bool ensure_blended_capacity(SageRenderer* renderer, uint32_t count) {
    if (count <= renderer->blended_capacity) return true;
    uint32_t next_cap = renderer->blended_capacity ? renderer->blended_capacity * 2u : 64u;
    while (next_cap < count) {
        if (next_cap > UINT32_MAX / 2u) {
            next_cap = count;
            break;
        }
        next_cap *= 2u;
    }
    if ((size_t)next_cap > ((size_t)-1) / sizeof(SageTransform)) return false;

    SageTransform* next = static_cast<SageTransform*>(
        std::realloc(renderer->blended, (size_t)next_cap * sizeof(SageTransform)));
    if (!next) return false;
    renderer->blended = next;
    renderer->blended_capacity = next_cap;
    return true;
}

struct TileDispatchContext {
    const SageRendererFrame* frame;
    uint8_t* pixels;
    int32_t stride_bytes;
    int32_t width;
    int32_t height;
    int32_t tile_size;
    int32_t tiles_x;
    float time_seconds;
};

void render_tile_range(uint32_t begin_tile,
                       uint32_t end_tile,
                       uint32_t /*thread_index*/,
                       void* user_data) {
    const TileDispatchContext* ctx = static_cast<const TileDispatchContext*>(user_data);
    const float res_x = (float)ctx->width;
    const float res_y = (float)ctx->height;

    for (uint32_t tile = begin_tile; tile < end_tile; ++tile) {
        const int32_t tx = (int32_t)(tile % (uint32_t)ctx->tiles_x);
        const int32_t ty = (int32_t)(tile / (uint32_t)ctx->tiles_x);
        const int32_t x0 = tx * ctx->tile_size;
        const int32_t y0 = ty * ctx->tile_size;
        const int32_t x1 = (x0 + ctx->tile_size < ctx->width) ? (x0 + ctx->tile_size) : ctx->width;
        const int32_t y1 = (y0 + ctx->tile_size < ctx->height) ? (y0 + ctx->tile_size) : ctx->height;

        for (int32_t y = y0; y < y1; ++y) {
            uint8_t* row = ctx->pixels + (ptrdiff_t)y * ctx->stride_bytes;
            const float frag_y = (float)(ctx->height - 1 - y) + 0.5f;
            for (int32_t x = x0; x < x1; ++x) {
                float rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                ctx->frame->shader(rgba,
                                   (float)x + 0.5f,
                                   frag_y,
                                   res_x,
                                   res_y,
                                   ctx->time_seconds,
                                   &ctx->frame->scene,
                                   ctx->frame->user_data);

                for (int c = 0; c < 4; ++c) {
                    float v = rgba[c];
                    if (!(v > 0.0f)) v = 0.0f; /* Also catches NaN, matching Eshi Ink. */
                    if (v > 1.0f) v = 1.0f;
                    row[x * 4 + c] = (uint8_t)(v * 255.0f + 0.5f);
                }
            }
        }
    }
}

} // namespace

extern "C" SageRendererConfig sage_renderer_config_default(void) {
    SageRendererConfig config;
    config.width = 960;
    config.height = 540;
    config.interpolate = 1;
    config.job_pool = NULL;
    config.tile_size = SAGE_DEFAULT_TILE_SIZE;
    return config;
}

extern "C" SageRenderer* sage_renderer_create(const SageRendererConfig* input_config) {
    SageRendererConfig config = input_config ? *input_config : sage_renderer_config_default();
    if (!valid_size(config.width, config.height)) return NULL;
    const int32_t tile_size = config.tile_size == 0 ? SAGE_DEFAULT_TILE_SIZE : config.tile_size;
    if (tile_size < 4 || tile_size > 1024) return NULL;

    SageRenderer* renderer = static_cast<SageRenderer*>(
        std::calloc(1, sizeof(SageRenderer)));
    if (!renderer) return NULL;
    renderer->width = config.width;
    renderer->height = config.height;
    renderer->interpolate = config.interpolate;
    renderer->tile_size = tile_size;
    renderer->job_pool = config.job_pool;
    renderer->eshi_world = create_eshi_world(renderer, config.width, config.height);
    if (!renderer->eshi_world) {
        std::free(renderer);
        return NULL;
    }
    return renderer;
}

extern "C" void sage_renderer_destroy(SageRenderer* renderer) {
    if (!renderer) return;
    eshi_world_destroy(renderer->eshi_world);
    std::free(renderer->blended);
    std::free(renderer);
}

extern "C" SageResult sage_renderer_resize(SageRenderer* renderer,
                                            int32_t width,
                                            int32_t height) {
    if (!renderer || !valid_size(width, height)) return SAGE_ERR_ARGUMENT;
    if (width == renderer->width && height == renderer->height) return SAGE_OK;

    EshiWorld* world = create_eshi_world(renderer, width, height);
    if (!world) return SAGE_ERR_RENDER;
    eshi_world_destroy(renderer->eshi_world);
    renderer->eshi_world = world;
    renderer->width = width;
    renderer->height = height;
    return SAGE_OK;
}

extern "C" void sage_renderer_size(const SageRenderer* renderer,
                                   int32_t* out_width,
                                   int32_t* out_height) {
    if (out_width) *out_width = renderer ? renderer->width : 0;
    if (out_height) *out_height = renderer ? renderer->height : 0;
}

extern "C" void sage_renderer_set_interpolation(SageRenderer* renderer, int32_t enabled) {
    if (renderer) renderer->interpolate = enabled;
}

extern "C" void sage_renderer_set_job_pool(SageRenderer* renderer, SageJobPool* job_pool) {
    if (renderer) renderer->job_pool = job_pool;
}

extern "C" SageResult sage_renderer_set_shader(SageRenderer* renderer,
                                                SageFragmentShaderFn shader,
                                                const void* user_data) {
    if (!renderer || !shader) return SAGE_ERR_ARGUMENT;
    renderer->frame.shader = shader;
    renderer->frame.user_data = user_data;
    return SAGE_OK;
}

extern "C" SageResult sage_renderer_render(SageRenderer* renderer,
                                            SageWorld* world,
                                            uint8_t* rgba_pixels,
                                            int32_t stride_bytes,
                                            float time_seconds) {
    SageTransformView transforms;
    SageRenderBindingView bindings;
    SageResult result;

    if (!renderer || !world || !rgba_pixels || stride_bytes < renderer->width * 4 ||
        !renderer->frame.shader)
        return SAGE_ERR_ARGUMENT;

    result = sage_ecs_transform_view(world, &transforms);
    if (result != SAGE_OK) return result;
    result = sage_ecs_render_binding_view(world, &bindings);
    if (result != SAGE_OK) return result;

    const SageTransform* scene_transforms = transforms.components;
    if (renderer->interpolate && transforms.count) {
        SageTransformView previous;
        result = sage_ecs_transform_previous_view(world, &previous);
        if (result != SAGE_OK) return result;
        if (previous.count == transforms.count && previous.components) {
            if (!ensure_blended_capacity(renderer, transforms.count))
                return SAGE_ERR_NOMEM;
            const float alpha = sage_ecs_interpolation(world);
            for (uint32_t i = 0; i < transforms.count; ++i) {
                sage_transform_lerp(&previous.components[i], &transforms.components[i],
                                    alpha, &renderer->blended[i]);
            }
            scene_transforms = renderer->blended;
        }
    }

    renderer->frame.scene.transform_entities = transforms.entities;
    renderer->frame.scene.transforms = scene_transforms;
    renderer->frame.scene.transform_count = transforms.count;
    renderer->frame.scene.binding_entities = bindings.entities;
    renderer->frame.scene.bindings = bindings.components;
    renderer->frame.scene.binding_count = bindings.count;

    if (renderer->job_pool) {
        TileDispatchContext ctx;
        ctx.frame = &renderer->frame;
        ctx.pixels = rgba_pixels;
        ctx.stride_bytes = stride_bytes;
        ctx.width = renderer->width;
        ctx.height = renderer->height;
        ctx.tile_size = renderer->tile_size;
        ctx.tiles_x = (renderer->width + renderer->tile_size - 1) / renderer->tile_size;
        const int32_t tiles_y = (renderer->height + renderer->tile_size - 1) / renderer->tile_size;
        ctx.time_seconds = time_seconds;
        return sage_jobs_parallel_for(renderer->job_pool,
                                      (uint32_t)(ctx.tiles_x * tiles_y),
                                      1u,
                                      render_tile_range,
                                      &ctx);
    }

    return eshi_render(renderer->eshi_world, rgba_pixels, stride_bytes, time_seconds) == ESHI_OK
               ? SAGE_OK
               : SAGE_ERR_RENDER;
}
