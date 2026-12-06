#include "sage/sage_asset.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_pong_shaders.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct SageSpritePush {
    float res_x;
    float res_y;
    float pos_x;
    float pos_y;
    float size_x;
    float size_y;
    float uv_u0;
    float uv_v0;
    float uv_u1;
    float uv_v1;
    float tint_r;
    float tint_a;
};

struct ChaseSim {
    /* Tunables loaded from SAGEBIN1 schema ("config/demo_chase") */
    float mouse_speed;
    float cat_speed;
    float cheese_radius;
    float catch_radius;
    float mouse_scale;
    float cat_scale;
    float cheese_scale;
    uint32_t cheese_varieties;
    uint32_t neko_frame_count;
    uint32_t mouse_first_frame;
    uint32_t mouse_frame_count;
    float anim_fps;

    /* Live deterministic state */
    uint32_t rng_state;
    float cheese_x, cheese_y;
    uint32_t cheese_kind;

    float mouse_x, mouse_y, mouse_prev_x, mouse_prev_y;
    float mouse_vx, mouse_vy;
    int mouse_facing_right;

    float cat_x, cat_y, cat_prev_x, cat_prev_y;
    float cat_vx, cat_vy;
    float cat_pause_s;

    float sim_time_s;
    uint32_t cheese_eaten;
    uint32_t mouse_caught;
};

struct DemoState {
    const char* pack_dir;
    SageAssetManager* assets;
    SageAssetHandle h_vs;
    SageAssetHandle h_fs;
    SageAssetHandle h_sprite_vs;
    SageAssetHandle h_sprite_fs;
    SageAssetHandle h_audio_bank;
    SageAssetHandle h_scene;
    SageAssetHandle h_mesh;
    SageAssetHandle h_schema;
    SageAssetHandle h_sprite_neko;
    SageAssetHandle h_sprite_cheese;
    SageAssetHandle h_sprite_sheet;

    SageTextureAssetView neko_view;
    SageTextureAssetView cheese_view;
    const uint8_t* neko_rgba;
    const uint8_t* cheese_rgba;
    int has_sprite_views;

    SageActionMap* actions;
    SageAxisId paddle_axis;
    SageEntity paddle;
    SageAudioMixer* audio;
    SagePlatform* platform;
    SageAudioEvent munch_event;
    SageAudioEvent pounce_event;
    float* impact_pcm;
    float* munch_pcm;
    float* pounce_pcm;

    SageGpuShader vert_shader;
    SageGpuShader frag_shader;
    SageGpuShader sprite_vs;
    SageGpuShader sprite_fs;
    SageGpuRenderPass render_pass;
    SageGpuPipeline pipeline;
    SageGpuPipeline sprite_pipeline;
    SageGpuTexture neko_gpu_tex;
    SageGpuTexture cheese_gpu_tex;
    SageGpuSampler pixel_sampler;

    ChaseSim chase;
};

uint32_t xorshift32(uint32_t& s) {
    if (s == 0u) s = 0x5A6E1234u;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

float rand_range(uint32_t& rng, float lo, float hi) {
    float t = (float)(xorshift32(rng) & 0x00FFFFFFu) / (float)0x01000000u;
    return lo + t * (hi - lo);
}

void spawn_random_cheese(ChaseSim& c) {
    for (int tries = 0; tries < 16; ++tries) {
        float cx = rand_range(c.rng_state, -4.8f, 6.4f);
        float cy = rand_range(c.rng_state, -3.2f, 3.2f);
        float dx = cx - c.mouse_x;
        float dy = cy - c.mouse_y;
        if (dx * dx + dy * dy >= 9.0f || tries == 15) {
            c.cheese_x = cx;
            c.cheese_y = cy;
            break;
        }
    }
    uint32_t n = c.cheese_varieties ? c.cheese_varieties : 15u;
    c.cheese_kind = xorshift32(c.rng_state) % n;
}

void init_chase_defaults(ChaseSim& c) {
    c.mouse_speed = 4.6f;
    c.cat_speed = 3.55f;
    c.cheese_radius = 0.58f;
    c.catch_radius = 0.65f;
    c.mouse_scale = 1.05f;
    c.cat_scale = 1.28f;
    c.cheese_scale = 0.92f;
    c.cheese_varieties = 15u;
    c.neko_frame_count = 36u;
    c.mouse_first_frame = 33u;
    c.mouse_frame_count = 3u;
    c.anim_fps = 10.0f;

    c.rng_state = 0xC0FFEE42u;
    c.mouse_x = c.mouse_prev_x = 1.5f;
    c.mouse_y = c.mouse_prev_y = 0.8f;
    c.cat_x = c.cat_prev_x = -3.8f;
    c.cat_y = c.cat_prev_y = -1.6f;
    c.cat_pause_s = 0.0f;
    c.sim_time_s = 0.0f;
    c.cheese_eaten = 0u;
    c.mouse_caught = 0u;
    spawn_random_cheese(c);
}

/* Picks the exact 2-frame Neko running animation for an 8-way direction vector. */
uint32_t pick_neko_cat_frame(const ChaseSim& c) {
    if (c.cat_pause_s > 0.0f) {
        return (c.cat_pause_s > 0.35f) ? 7u : 0u; /* Alert '!' then sit */
    }
    const float speed2 = c.cat_vx * c.cat_vx + c.cat_vy * c.cat_vy;
    if (speed2 < 0.01f) return 0u;

    const float angle = std::atan2(c.cat_vy, c.cat_vx); /* +Y up, radians in [-pi, pi] */
    const float pi = 3.14159265359f;
    /* Map [-pi, pi] into 8 octants: 0=E, 1=NE, 2=N, 3=NW, 4=W, 5=SW, 6=S, 7=SE */
    int oct = (int)std::floor((angle + pi / 8.0f) / (pi / 4.0f));
    oct = ((oct % 8) + 8) % 8;

    static const uint32_t kOctantBaseFrame[8] = {
        14u, /* E  */
        18u, /* NE */
        8u,  /* N  */
        16u, /* NW */
        12u, /* W  */
        20u, /* SW */
        10u, /* S  */
        22u  /* SE */
    };
    uint32_t phase = ((uint32_t)(c.sim_time_s * c.anim_fps)) & 1u;
    return kOctantBaseFrame[oct] + phase;
}

uint32_t pick_mouse_frame(const ChaseSim& c) {
    uint32_t cnt = c.mouse_frame_count ? c.mouse_frame_count : 3u;
    uint32_t phase = ((uint32_t)(c.sim_time_s * c.anim_fps * 1.2f)) % cnt;
    return c.mouse_first_frame + phase;
}

SageTransform* find_transform(SageWorld* world, SageEntity entity) {
    SageTransformView view;
    if (sage_ecs_transform_view(world, &view) != SAGE_OK) return NULL;
    for (uint32_t i = 0; i < view.count; ++i) {
        if (view.entities[i] == entity) return &view.components[i];
    }
    return NULL;
}

const SageRenderBinding* find_binding(const SageRenderScene* scene, SageEntity entity) {
    for (uint32_t i = 0; i < scene->binding_count; ++i) {
        if (scene->binding_entities[i] == entity) return &scene->bindings[i];
    }
    return NULL;
}

bool inside_shape(const SageTransform& transform,
                  const SageRenderBinding& binding,
                  float x_m,
                  float y_m) {
    const float half_x = 0.5f * std::fabs(transform.scale[0]);
    const float half_y = 0.5f * std::fabs(transform.scale[1]);
    const float dx = x_m - transform.position_m[0];
    const float dy = y_m - transform.position_m[1];
    if (half_x <= 0.0f || half_y <= 0.0f) return false;

    if (binding.shader_id == 1u) {
        return std::fabs(dx) <= half_x && std::fabs(dy) <= half_y;
    }
    const float nx = dx / half_x;
    const float ny = dy / half_y;
    return nx * nx + ny * ny <= 1.0f;
}

void trigger_sound(DemoState* state, SageAudioEvent ev, float intensity) {
    if (!state || !state->audio || !state->platform || ev == 0u) return;
    if (sage_platform_audio_lock(state->platform) == SAGE_OK) {
        (void)sage_audio_event_emit(state->audio, ev, intensity);
        sage_platform_audio_unlock(state->platform);
    }
}

void blend_ink_sprite(float out_rgba[4],
                      float x_m, float y_m,
                      float cx, float cy,
                      float sx, float sy,
                      const uint8_t* rgba, uint32_t tex_w, uint32_t tex_h,
                      float u0, float v0, float u1, float v1) {
    if (!rgba || tex_w == 0u || tex_h == 0u) return;
    float lx = (x_m - cx) / sx + 0.5f;
    float ly = 0.5f - (y_m - cy) / sy; /* +Y up -> top of sprite is ly=0 */
    if (lx < 0.0f || lx >= 1.0f || ly < 0.0f || ly >= 1.0f) return;
    float u = u0 + (u1 - u0) * lx;
    float v = v0 + (v1 - v0) * ly;
    int px = (int)(u * (float)tex_w);
    int py = (int)(v * (float)tex_h);
    if (px < 0) px = 0;
    if (px >= (int)tex_w) px = (int)tex_w - 1;
    if (py < 0) py = 0;
    if (py >= (int)tex_h) py = (int)tex_h - 1;
    const uint8_t* p = rgba + ((size_t)py * tex_w + (size_t)px) * 4u;
    float a = (float)p[3] / 255.0f;
    if (a < 0.05f) return;
    float r = (float)p[0] / 255.0f;
    float g = (float)p[1] / 255.0f;
    float b = (float)p[2] / 255.0f;
    out_rgba[0] = r * a + out_rgba[0] * (1.0f - a);
    out_rgba[1] = g * a + out_rgba[1] * (1.0f - a);
    out_rgba[2] = b * a + out_rgba[2] * (1.0f - a);
}

} // namespace

// Runs in SAGE_PHASE_FIXED_UPDATE ahead of physics: drives player paddle plus
// the deterministic Cheese / Mouse / Neko Cat chase simulation.
extern "C" void sage_demo_fixed_system(SageWorld* world,
                                       const SageSystemContext* context,
                                       void* user_data) {
    DemoState* state = static_cast<DemoState*>(user_data);
    const float dt = context->delta_seconds;

    /* 1. Player kinematic paddle */
    SageTransform* paddle = find_transform(world, state->paddle);
    if (paddle && state->actions) {
        const float direction = sage_axis_value(state->actions, state->paddle_axis);
        paddle->position_m[1] += direction * 6.0f * dt;
        if (paddle->position_m[1] > 3.2f) paddle->position_m[1] = 3.2f;
        if (paddle->position_m[1] < -3.2f) paddle->position_m[1] = -3.2f;
    }

    /* 2. Mouse chases random Cheese; Neko Cat chases Mouse */
    ChaseSim& c = state->chase;
    c.sim_time_s += dt;
    c.mouse_prev_x = c.mouse_x;
    c.mouse_prev_y = c.mouse_y;
    c.cat_prev_x = c.cat_x;
    c.cat_prev_y = c.cat_y;

    /* Mouse steering: seek cheese + lightly dodge cat if close */
    float to_ch_x = c.cheese_x - c.mouse_x;
    float to_ch_y = c.cheese_y - c.mouse_y;
    float ch_dist = std::sqrt(to_ch_x * to_ch_x + to_ch_y * to_ch_y);
    float steer_x = (ch_dist > 1e-4f) ? (to_ch_x / ch_dist) : 0.0f;
    float steer_y = (ch_dist > 1e-4f) ? (to_ch_y / ch_dist) : 0.0f;

    float from_cat_x = c.mouse_x - c.cat_x;
    float from_cat_y = c.mouse_y - c.cat_y;
    float cat_dist = std::sqrt(from_cat_x * from_cat_x + from_cat_y * from_cat_y);
    if (cat_dist > 1e-4f && cat_dist < 2.2f) {
        float flee = (2.2f - cat_dist) / 2.2f * 0.75f;
        steer_x += (from_cat_x / cat_dist) * flee;
        steer_y += (from_cat_y / cat_dist) * flee;
    }
    float slen = std::sqrt(steer_x * steer_x + steer_y * steer_y);
    if (slen > 1e-4f) {
        c.mouse_vx = (steer_x / slen) * c.mouse_speed;
        c.mouse_vy = (steer_y / slen) * c.mouse_speed;
    }
    c.mouse_x += c.mouse_vx * dt;
    c.mouse_y += c.mouse_vy * dt;
    if (c.mouse_x < -5.6f) c.mouse_x = -5.6f;
    if (c.mouse_x >  6.8f) c.mouse_x =  6.8f;
    if (c.mouse_y < -3.4f) c.mouse_y = -3.4f;
    if (c.mouse_y >  3.4f) c.mouse_y =  3.4f;
    if (std::fabs(c.mouse_vx) > 0.1f) c.mouse_facing_right = (c.mouse_vx > 0.0f) ? 1 : 0;

    /* Did the mouse eat the cheese? */
    float dx_ch = c.cheese_x - c.mouse_x;
    float dy_ch = c.cheese_y - c.mouse_y;
    if (dx_ch * dx_ch + dy_ch * dy_ch <= c.cheese_radius * c.cheese_radius) {
        c.cheese_eaten++;
        spawn_random_cheese(c);
        trigger_sound(state, state->munch_event, 0.85f);
    }

    /* Cat steering: chase the mouse (or pause briefly after a playful pounce) */
    if (c.cat_pause_s > 0.0f) {
        c.cat_pause_s -= dt;
        c.cat_vx = 0.0f;
        c.cat_vy = 0.0f;
    } else {
        float to_m_x = c.mouse_x - c.cat_x;
        float to_m_y = c.mouse_y - c.cat_y;
        float m_dist = std::sqrt(to_m_x * to_m_x + to_m_y * to_m_y);
        if (m_dist > 1e-4f) {
            c.cat_vx = (to_m_x / m_dist) * c.cat_speed;
            c.cat_vy = (to_m_y / m_dist) * c.cat_speed;
        }
        c.cat_x += c.cat_vx * dt;
        c.cat_y += c.cat_vy * dt;

        if (m_dist <= c.catch_radius) {
            c.mouse_caught++;
            c.cat_pause_s = 0.65f;
            /* Mouse scurries away to opposite quadrant */
            c.mouse_x = c.mouse_prev_x = (c.cat_x > 0.0f) ? -4.5f : 5.5f;
            c.mouse_y = c.mouse_prev_y = (c.cat_y > 0.0f) ? -2.6f : 2.6f;
            trigger_sound(state, state->pounce_event, 0.9f);
        }
    }
}

extern "C" void sage_demo_shader(float out_rgba[4],
                                 float frag_x,
                                 float frag_y,
                                 float resolution_x,
                                 float resolution_y,
                                 float,
                                 const SageRenderScene* scene,
                                 const void* user_data) {
    const DemoState* state = static_cast<const DemoState*>(user_data);
    const float ppm = (resolution_x / 16.0f < resolution_y / 9.0f)
                          ? (resolution_x / 16.0f)
                          : (resolution_y / 9.0f);
    const float x_m = (frag_x - 0.5f * resolution_x) / ppm;
    const float y_m = (frag_y - 0.5f * resolution_y) / ppm;

    const float ny_bg = frag_y / resolution_y;
    out_rgba[0] = 0.84f - 0.04f * ny_bg;
    out_rgba[1] = 0.86f - 0.02f * ny_bg;
    out_rgba[2] = 0.83f + 0.01f * ny_bg;
    out_rgba[3] = 1.0f;

    if (std::fabs(x_m) < 0.04f && std::fabs(y_m) < 4.1f) {
        const float t = y_m + 4.5f;
        if (t - 0.6f * std::floor(t / 0.6f) < 0.35f) {
            out_rgba[0] = 0.70f;
            out_rgba[1] = 0.74f;
            out_rgba[2] = 0.71f;
        }
    }

    for (uint32_t i = 0; i < scene->transform_count; ++i) {
        const SageEntity entity = scene->transform_entities[i];
        const SageRenderBinding* binding = find_binding(scene, entity);
        const SageTransform& transform = scene->transforms[i];
        if (!binding || !inside_shape(transform, *binding, x_m, y_m)) continue;

        if (binding->material_id == 2u) {
            out_rgba[0] = 0.92f; out_rgba[1] = 0.34f; out_rgba[2] = 0.14f;
        } else if (binding->material_id == 3u) {
            out_rgba[0] = 0.36f; out_rgba[1] = 0.45f; out_rgba[2] = 0.48f;
        } else {
            out_rgba[0] = 0.12f; out_rgba[1] = 0.54f; out_rgba[2] = 0.66f;
        }
    }

    /* CPU Ink sprite overlay for Cheese, Mouse & Neko Cat */
    if (state && state->has_sprite_views) {
        const ChaseSim& c = state->chase;
        const float bob = 0.07f * std::sin(c.sim_time_s * 4.5f);
        const uint32_t cc = c.cheese_kind % 4u;
        const uint32_t cr = c.cheese_kind / 4u;
        blend_ink_sprite(out_rgba, x_m, y_m,
                         c.cheese_x, c.cheese_y + bob, c.cheese_scale, c.cheese_scale,
                         state->cheese_rgba, state->cheese_view.width, state->cheese_view.height,
                         cc * 0.25f, cr * 0.25f, (cc + 1u) * 0.25f, (cr + 1u) * 0.25f);

        const float inv_n = 1.0f / (float)(c.neko_frame_count ? c.neko_frame_count : 36u);
        const uint32_t mf = pick_mouse_frame(c);
        float mu0 = mf * inv_n, mu1 = (mf + 1u) * inv_n;
        if (c.mouse_facing_right) { float tmp = mu0; mu0 = mu1; mu1 = tmp; }
        blend_ink_sprite(out_rgba, x_m, y_m,
                         c.mouse_x, c.mouse_y, c.mouse_scale, c.mouse_scale,
                         state->neko_rgba, state->neko_view.width, state->neko_view.height,
                         mu0, 0.0f, mu1, 1.0f);

        const uint32_t cf = pick_neko_cat_frame(c);
        blend_ink_sprite(out_rgba, x_m, y_m,
                         c.cat_x, c.cat_y, c.cat_scale, c.cat_scale,
                         state->neko_rgba, state->neko_view.width, state->neko_view.height,
                         cf * inv_n, 0.0f, (cf + 1u) * inv_n, 1.0f);
    }
}

extern "C" SageResult sage_demo_gpu_render(SageApp* app,
                                           SageGpuDevice* gpu,
                                           int32_t width,
                                           int32_t height,
                                           float time_seconds,
                                           void* user_data) {
    DemoState* state = static_cast<DemoState*>(user_data);
    SageWorld* world = sage_app_world(app);
    SagePongPush pc;
    sage_pong_pack_scene(world, (float)width, (float)height,
                         time_seconds, sage_app_interpolation_enabled(app), &pc);

    SageGpuRenderPassBegin rp = {};
    rp.render_pass = state->render_pass;
    rp.use_swapchain = 1;
    rp.width = width;
    rp.height = height;
    rp.color_clears[0].color[3] = 1.0f;

    if (sage_gpu_frame_begin(gpu) != SAGE_OK ||
        sage_gpu_cmd_begin_render_pass(gpu, &rp) != SAGE_OK ||
        sage_gpu_cmd_bind_pipeline(gpu, state->pipeline) != SAGE_OK ||
        sage_gpu_cmd_push_constants(gpu, &pc, sizeof(pc)) != SAGE_OK ||
        sage_gpu_cmd_draw(gpu, 3u, 1u, 0u, 0u) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    /* Draw animated Cheese, Mouse & Neko Cat sprites from SAGETEX1 textures! */
    if (state->sprite_pipeline && state->neko_gpu_tex && state->cheese_gpu_tex && state->pixel_sampler) {
        const ChaseSim& c = state->chase;
        const float alpha = sage_app_interpolation_enabled(app)
                                ? sage_ecs_interpolation(world) : 1.0f;
        const float mx = c.mouse_prev_x + (c.mouse_x - c.mouse_prev_x) * alpha;
        const float my = c.mouse_prev_y + (c.mouse_y - c.mouse_prev_y) * alpha;
        const float cx = c.cat_prev_x + (c.cat_x - c.cat_prev_x) * alpha;
        const float cy = c.cat_prev_y + (c.cat_y - c.cat_prev_y) * alpha;
        const float bob = 0.07f * std::sin(c.sim_time_s * 4.5f);
        const float inv_n = 1.0f / (float)(c.neko_frame_count ? c.neko_frame_count : 36u);

        if (sage_gpu_cmd_bind_pipeline(gpu, state->sprite_pipeline) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }

        /* 1. Random Cheese sprite (4x4 atlas in cheese-001.png) */
        {
            uint32_t col = c.cheese_kind % 4u;
            uint32_t row = c.cheese_kind / 4u;
            SageSpritePush sp = {};
            sp.res_x = (float)width; sp.res_y = (float)height;
            sp.pos_x = c.cheese_x; sp.pos_y = c.cheese_y + bob;
            sp.size_x = c.cheese_scale; sp.size_y = c.cheese_scale;
            sp.uv_u0 = col * 0.25f; sp.uv_v0 = row * 0.25f;
            sp.uv_u1 = (col + 1u) * 0.25f; sp.uv_v1 = (row + 1u) * 0.25f;
            sp.tint_r = 1.0f; sp.tint_a = 1.0f;
            if (sage_gpu_cmd_bind_texture(gpu, 0u, state->cheese_gpu_tex, state->pixel_sampler) != SAGE_OK ||
                sage_gpu_cmd_push_constants(gpu, &sp, sizeof(sp)) != SAGE_OK ||
                sage_gpu_cmd_draw(gpu, 6u, 1u, 0u, 0u) != SAGE_OK) {
                return SAGE_ERR_RENDER;
            }
        }

        /* 2. Mouse sprite (frames 33..35 of neko-001.png, flipped when facing right) */
        {
            uint32_t mf = pick_mouse_frame(c);
            SageSpritePush sp = {};
            sp.res_x = (float)width; sp.res_y = (float)height;
            sp.pos_x = mx; sp.pos_y = my;
            sp.size_x = c.mouse_scale; sp.size_y = c.mouse_scale;
            sp.uv_u0 = mf * inv_n; sp.uv_v0 = 0.0f;
            sp.uv_u1 = (mf + 1u) * inv_n; sp.uv_v1 = 1.0f;
            if (c.mouse_facing_right) { float tmp = sp.uv_u0; sp.uv_u0 = sp.uv_u1; sp.uv_u1 = tmp; }
            sp.tint_r = 1.0f; sp.tint_a = 1.0f;
            if (sage_gpu_cmd_bind_texture(gpu, 0u, state->neko_gpu_tex, state->pixel_sampler) != SAGE_OK ||
                sage_gpu_cmd_push_constants(gpu, &sp, sizeof(sp)) != SAGE_OK ||
                sage_gpu_cmd_draw(gpu, 6u, 1u, 0u, 0u) != SAGE_OK) {
                return SAGE_ERR_RENDER;
            }
        }

        /* 3. Neko Cat sprite (8-way run animations in neko-001.png) */
        {
            uint32_t cf = pick_neko_cat_frame(c);
            SageSpritePush sp = {};
            sp.res_x = (float)width; sp.res_y = (float)height;
            sp.pos_x = cx; sp.pos_y = cy;
            sp.size_x = c.cat_scale; sp.size_y = c.cat_scale;
            sp.uv_u0 = cf * inv_n; sp.uv_v0 = 0.0f;
            sp.uv_u1 = (cf + 1u) * inv_n; sp.uv_v1 = 1.0f;
            sp.tint_r = 1.0f; sp.tint_a = 1.0f;
            if (sage_gpu_cmd_push_constants(gpu, &sp, sizeof(sp)) != SAGE_OK ||
                sage_gpu_cmd_draw(gpu, 6u, 1u, 0u, 0u) != SAGE_OK) {
                return SAGE_ERR_RENDER;
            }
        }
    }

    if (sage_gpu_cmd_end_render_pass(gpu) != SAGE_OK ||
        sage_gpu_frame_end(gpu) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    return SAGE_OK;
}

extern "C" SageResult sage_demo_init(SageApp* app, void* user_data) {
    DemoState* state = static_cast<DemoState*>(user_data);
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* physics = sage_app_physics(app);
    SageAudioMixer* audio = sage_app_audio(app);
    SageRenderer* renderer = sage_app_renderer(app);
    SagePlatform* platform = sage_app_platform(app);

    state->audio = audio;
    state->platform = platform;
    init_chase_defaults(state->chase);

    state->actions = sage_app_actions(app);
    if (sage_axis_define(state->actions, "paddle_y", &state->paddle_axis) != SAGE_OK ||
        sage_axis_bind_keys(state->actions, state->paddle_axis, SAGE_KEY_S, SAGE_KEY_W) != SAGE_OK ||
        sage_axis_bind_keys(state->actions, state->paddle_axis, SAGE_KEY_DOWN, SAGE_KEY_UP) != SAGE_OK ||
        sage_axis_bind_gamepad_buttons(state->actions, state->paddle_axis,
                                       SAGE_GAMEPAD_DPAD_DOWN, SAGE_GAMEPAD_DPAD_UP) != SAGE_OK ||
        sage_axis_bind_gamepad_axis(state->actions, state->paddle_axis,
                                    SAGE_GAMEPAD_AXIS_LEFT_Y, 0.15f, 1.0f) != SAGE_OK) {
        return SAGE_ERR_ARGUMENT;
    }

    /* Mount SAGEPAK2 demo.sagepack + zero-copy nested sprites.sagepack via SageVfs. */
    SageVfs* vfs = sage_vfs_stdio_create(state->pack_dir ? state->pack_dir : ".", NULL);
    if (vfs) {
        sage_app_set_vfs(app, vfs);
        SageAssetManagerConfig mcfg = sage_asset_manager_config_default();
        mcfg.job_pool = sage_app_jobs(app);
        state->assets = sage_asset_manager_create(&mcfg, NULL);
        if (state->assets &&
            sage_asset_mount_pack(state->assets, vfs, "demo.sagepack") == SAGE_OK) {
            /* Zero-copy nested sub-pack mount! */
            (void)sage_asset_mount_subpack(state->assets, "subpacks/sprites.sagepack");

            (void)sage_asset_load(state->assets, "shaders/pong.vert", SAGE_ASSET_SHADER, &state->h_vs);
            (void)sage_asset_load(state->assets, "shaders/pong.frag", SAGE_ASSET_SHADER, &state->h_fs);
            (void)sage_asset_load(state->assets, "shaders/sprite.vert", SAGE_ASSET_SHADER, &state->h_sprite_vs);
            (void)sage_asset_load(state->assets, "shaders/sprite.frag", SAGE_ASSET_SHADER, &state->h_sprite_fs);
            (void)sage_asset_load(state->assets, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &state->h_audio_bank);
            (void)sage_asset_load(state->assets, "scenes/pong", SAGE_ASSET_SCENE, &state->h_scene);
            (void)sage_asset_load(state->assets, "meshes/arena_cube", SAGE_ASSET_MESH, &state->h_mesh);
            (void)sage_asset_load(state->assets, "config/demo_chase", SAGE_ASSET_SCHEMA, &state->h_schema);
            (void)sage_asset_load(state->assets, "textures/neko", SAGE_ASSET_TEXTURE, &state->h_sprite_neko);
            (void)sage_asset_load(state->assets, "textures/cheese", SAGE_ASSET_TEXTURE, &state->h_sprite_cheese);
            (void)sage_asset_load(state->assets, "textures/spritesheet", SAGE_ASSET_TEXTURE, &state->h_sprite_sheet);

            /* Apply binary schema gameplay tunables (SAGEBIN1) */
            SageSchemaView sv = {};
            uint32_t sidx = 0u;
            const char* mode_name = "Neko & Mouse Chase";
            if (state->h_schema &&
                sage_asset_get_schema(state->assets, state->h_schema, &sv) == SAGE_OK &&
                sage_schema_find_struct(&sv, "ChaseConfig", &sidx) == SAGE_OK) {
                (void)sage_schema_read_f32(&sv, sidx, 0u, "mouse_speed_mps", &state->chase.mouse_speed);
                (void)sage_schema_read_f32(&sv, sidx, 0u, "cat_speed_mps", &state->chase.cat_speed);
                (void)sage_schema_read_f32(&sv, sidx, 0u, "cheese_radius_m", &state->chase.cheese_radius);
                (void)sage_schema_read_f32(&sv, sidx, 0u, "catch_radius_m", &state->chase.catch_radius);
                (void)sage_schema_read_f32(&sv, sidx, 0u, "mouse_scale_m", &state->chase.mouse_scale);
                (void)sage_schema_read_f32(&sv, sidx, 0u, "cat_scale_m", &state->chase.cat_scale);
                (void)sage_schema_read_f32(&sv, sidx, 0u, "cheese_scale_m", &state->chase.cheese_scale);
                (void)sage_schema_read_u32(&sv, sidx, 0u, "cheese_varieties", &state->chase.cheese_varieties);
                (void)sage_schema_read_u32(&sv, sidx, 0u, "neko_frame_count", &state->chase.neko_frame_count);
                (void)sage_schema_read_u32(&sv, sidx, 0u, "mouse_first_frame", &state->chase.mouse_first_frame);
                (void)sage_schema_read_u32(&sv, sidx, 0u, "mouse_frame_count", &state->chase.mouse_frame_count);
                (void)sage_schema_read_f32(&sv, sidx, 0u, "anim_fps", &state->chase.anim_fps);
                (void)sage_schema_read_str(&sv, sidx, 0u, "mode_name", &mode_name);
            }

            size_t neko_sz = 0u, cheese_sz = 0u;
            if (sage_asset_get_texture(state->assets, state->h_sprite_neko, &state->neko_view) == SAGE_OK &&
                sage_asset_get_texture(state->assets, state->h_sprite_cheese, &state->cheese_view) == SAGE_OK &&
                sage_asset_texture_get_mip(&state->neko_view, 0u, SAGE_GPU_FORMAT_RGBA8_UNORM,
                                           &state->neko_rgba, &neko_sz) == SAGE_OK &&
                sage_asset_texture_get_mip(&state->cheese_view, 0u, SAGE_GPU_FORMAT_RGBA8_UNORM,
                                           &state->cheese_rgba, &cheese_sz) == SAGE_OK) {
                state->has_sprite_views = 1;
            }

            SageMeshAssetView mv = {};
            SageAudioBankView bv = {};
            if (sage_asset_get_mesh(state->assets, state->h_mesh, &mv) == SAGE_OK &&
                sage_asset_get_audio_bank(state->assets, state->h_audio_bank, &bv) == SAGE_OK &&
                state->has_sprite_views) {
                std::printf("Assets [SAGEPAK2 via SageVfs]: mode='%s', nested sprites (%ux%u + %ux%u ASTC+BC7), "
                            "SAGEMSH2 (%u verts, %u LODs, %u meshlets), SAGEAUD1 QOA bank (%u streams)\n",
                            mode_name,
                            (unsigned)state->neko_view.width, (unsigned)state->neko_view.height,
                            (unsigned)state->cheese_view.width, (unsigned)state->cheese_view.height,
                            (unsigned)mv.vertex_count, (unsigned)mv.lod_count, (unsigned)mv.meshlet_count,
                            (unsigned)bv.stream_count);
            }
        }
    }

    /* Decode impact, munch & pounce streams from the SAGEAUD1 QOA audio bank. */
    uint32_t impact_frames = 0u, impact_ch = 1u;
    uint32_t munch_frames = 0u, munch_ch = 1u;
    uint32_t pounce_frames = 0u, pounce_ch = 1u;
    SageAudioBankView bank = {};
    if (state->assets && state->h_audio_bank &&
        sage_asset_get_audio_bank(state->assets, state->h_audio_bank, &bank) == SAGE_OK) {
        auto decode_stream = [&](const char* name, float** out_buf, uint32_t* out_frames, uint32_t* out_ch) {
            uint32_t idx = 0u;
            if (sage_audio_bank_find_stream(&bank, name, &idx) != SAGE_OK) return;
            const SageAudioStreamEntry& st = bank.streams[idx];
            float* buf = static_cast<float*>(
                sage_alloc(NULL, (size_t)st.frame_count * st.channels * sizeof(float)));
            if (!buf) return;
            uint32_t got = 0u;
            if (sage_audio_bank_decode_f32(&bank, idx, 0u, st.frame_count, buf, &got) == SAGE_OK && got > 0u) {
                *out_buf = buf;
                *out_frames = got;
                *out_ch = st.channels;
            } else {
                sage_free(NULL, buf);
            }
        };
        decode_stream("impact", &state->impact_pcm, &impact_frames, &impact_ch);
        decode_stream("munch",  &state->munch_pcm,  &munch_frames,  &munch_ch);
        decode_stream("pounce", &state->pounce_pcm, &pounce_frames, &pounce_ch);
    }

    if (!state->impact_pcm) {
        const uint32_t sr = sage_audio_sample_rate(audio);
        impact_frames = sr / 8u;
        state->impact_pcm = static_cast<float*>(sage_alloc(NULL, (size_t)impact_frames * sizeof(float)));
        if (!state->impact_pcm) return SAGE_ERR_NOMEM;
        for (uint32_t i = 0; i < impact_frames; ++i) {
            float t = (float)i / (float)sr;
            state->impact_pcm[i] = 0.55f * std::exp(-34.0f * t) * std::sin(6.2831853f * (1400.0f - 700.0f * t) * t);
        }
    }

    if (sage_platform_audio_lock(platform) != SAGE_OK) return SAGE_ERR_AUDIO;
    SageAudioClip impact_clip = 0, munch_clip = 0, pounce_clip = 0;
    SageAudioBus effects_bus = 0;
    SageAudioEvent impact_event = 0;
    SageAudioContactProfile wall_profile = {};
    wall_profile.material_tag_a = 1u;
    wall_profile.material_tag_b = 2u;
    wall_profile.signal = SAGE_AUDIO_CONTACT_IMPULSE;
    wall_profile.minimum_signal = 0.15f;
    wall_profile.full_gain_signal = 5.0f;
    wall_profile.cooldown_seconds = 0.12f;

    bool audio_ok =
        sage_audio_clip_register(audio, state->impact_pcm, impact_frames, impact_ch, &impact_clip) == SAGE_OK &&
        sage_audio_bus_create(audio, "effects", &effects_bus) == SAGE_OK &&
        sage_audio_event_create(audio, "impact", impact_clip, effects_bus,
                                0.15f, 6.0f, 0.8f, 0.82f, 1.3f, 8, &impact_event) == SAGE_OK;
    if (audio_ok && state->munch_pcm && munch_frames > 0u) {
        if (sage_audio_clip_register(audio, state->munch_pcm, munch_frames, munch_ch, &munch_clip) == SAGE_OK) {
            (void)sage_audio_event_create(audio, "munch", munch_clip, effects_bus,
                                          0.1f, 1.0f, 0.7f, 0.95f, 1.15f, 4, &state->munch_event);
        }
    }
    if (audio_ok && state->pounce_pcm && pounce_frames > 0u) {
        if (sage_audio_clip_register(audio, state->pounce_pcm, pounce_frames, pounce_ch, &pounce_clip) == SAGE_OK) {
            (void)sage_audio_event_create(audio, "pounce", pounce_clip, effects_bus,
                                          0.1f, 1.0f, 0.75f, 0.95f, 1.1f, 4, &state->pounce_event);
        }
    }
    wall_profile.event = impact_event;
    SageAudioContactProfile paddle_profile = wall_profile;
    paddle_profile.material_tag_a = 2u;
    paddle_profile.material_tag_b = 3u;
    const bool profiles_ok =
        audio_ok &&
        sage_audio_contact_profile_set(audio, &wall_profile) == SAGE_OK &&
        sage_audio_contact_profile_set(audio, &paddle_profile) == SAGE_OK;
    sage_platform_audio_unlock(platform);
    if (!profiles_ok) return SAGE_ERR_AUDIO;

    if (sage_phys_world_unbind(physics) != SAGE_OK ||
        sage_ecs_system_register(world, SAGE_PHASE_FIXED_UPDATE,
                                 sage_demo_fixed_system, state) != SAGE_OK ||
        sage_phys_world_bind(physics, world) != SAGE_OK ||
        sage_renderer_set_shader(renderer, sage_demo_shader, state) != SAGE_OK) {
        return SAGE_ERR_ARGUMENT;
    }

    SageEntity ball = SAGE_NULL_ENTITY;
    const uint8_t* scene_bytes = NULL;
    size_t scene_size = 0u;
    uint32_t restored_count = 0u;
    if (state->assets && state->h_scene &&
        sage_asset_get_blob(state->assets, state->h_scene, &scene_bytes, &scene_size) == SAGE_OK &&
        sage_scene_deserialize(scene_bytes, scene_size, world, physics, &restored_count) == SAGE_OK &&
        restored_count >= 2u) {
        SagePhysicsBodyView pbv;
        if (sage_ecs_physics_body_view(world, &pbv) == SAGE_OK) {
            for (uint32_t i = 0; i < pbv.count; ++i) {
                if (pbv.components[i].flags & SAGE_PHYSICS_BODY_KINEMATIC) {
                    state->paddle = pbv.entities[i];
                } else if (pbv.components[i].shape == SAGE_PHYSICS_SHAPE_SPHERE) {
                    ball = pbv.entities[i];
                }
            }
        }
    }
    if (state->paddle == SAGE_NULL_ENTITY || ball == SAGE_NULL_ENTITY) {
        return SAGE_ERR_NOT_FOUND;
    }

    SageGpuDevice* gpu = sage_app_gpu(app);
    if (gpu) {
        SageGpuShaderDesc vs_desc = {}, fs_desc = {};
        SageShaderAssetView vs_view = {}, fs_view = {};
        if (state->assets && state->h_vs && state->h_fs &&
            sage_asset_get_shader(state->assets, state->h_vs, &vs_view) == SAGE_OK &&
            sage_asset_get_shader(state->assets, state->h_fs, &fs_view) == SAGE_OK) {
            sage_asset_fill_gpu_shader_desc(&vs_view, NULL, NULL, &vs_desc);
            sage_asset_fill_gpu_shader_desc(&fs_view, sage_pong_ink_fragment, NULL, &fs_desc);
        } else {
            vs_desc.stage = SAGE_GPU_STAGE_VERTEX;
            vs_desc.spirv_words = kSageKumoPongVertSpv;
            vs_desc.spirv_word_count = sizeof(kSageKumoPongVertSpv) / sizeof(uint32_t);
            vs_desc.glsl330_source = kSagePongVertGlsl330;
            vs_desc.essl310_source = kSagePongVertEssl310;
            fs_desc.stage = SAGE_GPU_STAGE_FRAGMENT;
            fs_desc.spirv_words = kSageKumoPongFragSpv;
            fs_desc.spirv_word_count = sizeof(kSageKumoPongFragSpv) / sizeof(uint32_t);
            fs_desc.glsl330_source = kSagePongFragGlsl330;
            fs_desc.essl310_source = kSagePongFragEssl310;
            fs_desc.ink_fragment_fn = sage_pong_ink_fragment;
        }

        SageGpuRenderPassDesc rp_desc = {};
        rp_desc.color_attachment_count = 1u;
        rp_desc.color_attachments[0].format = SAGE_GPU_FORMAT_BGRA8_UNORM;
        rp_desc.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_CLEAR;
        rp_desc.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
        rp_desc.color_attachments[0].is_swapchain = 1;

        if (sage_gpu_shader_create(gpu, &vs_desc, &state->vert_shader) != SAGE_OK ||
            sage_gpu_shader_create(gpu, &fs_desc, &state->frag_shader) != SAGE_OK ||
            sage_gpu_render_pass_create(gpu, &rp_desc, &state->render_pass) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }

        SageGpuGraphicsPipelineDesc pipe_desc = {};
        pipe_desc.vertex_shader = state->vert_shader;
        pipe_desc.fragment_shader = state->frag_shader;
        pipe_desc.render_pass = state->render_pass;
        pipe_desc.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
        pipe_desc.cull_mode = SAGE_GPU_CULL_NONE;
        pipe_desc.push_constant_size = sizeof(SagePongPush);
        if (sage_gpu_graphics_pipeline_create(gpu, &pipe_desc, &state->pipeline) != SAGE_OK) {
            return SAGE_ERR_RENDER;
        }

        /* Build pixel-art sprite pipeline + upload SAGETEX1 textures to GPU. */
        SageShaderAssetView svs_view = {}, sfs_view = {};
        if (state->has_sprite_views && state->h_sprite_vs && state->h_sprite_fs &&
            sage_asset_get_shader(state->assets, state->h_sprite_vs, &svs_view) == SAGE_OK &&
            sage_asset_get_shader(state->assets, state->h_sprite_fs, &sfs_view) == SAGE_OK) {
            SageGpuShaderDesc svs_d = {}, sfs_d = {};
            sage_asset_fill_gpu_shader_desc(&svs_view, NULL, NULL, &svs_d);
            sage_asset_fill_gpu_shader_desc(&sfs_view, NULL, NULL, &sfs_d);
            if (sage_gpu_shader_create(gpu, &svs_d, &state->sprite_vs) == SAGE_OK &&
                sage_gpu_shader_create(gpu, &sfs_d, &state->sprite_fs) == SAGE_OK) {
                SageGpuGraphicsPipelineDesc sp_desc = {};
                sp_desc.vertex_shader = state->sprite_vs;
                sp_desc.fragment_shader = state->sprite_fs;
                sp_desc.render_pass = state->render_pass;
                sp_desc.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
                sp_desc.cull_mode = SAGE_GPU_CULL_NONE;
                sp_desc.blend_enable = 1;
                sp_desc.push_constant_size = sizeof(SageSpritePush);
                sp_desc.sampled_texture_count = 1u;
                (void)sage_gpu_graphics_pipeline_create(gpu, &sp_desc, &state->sprite_pipeline);

                SageGpuSamplerDesc samp_d = {};
                samp_d.min_filter = SAGE_GPU_FILTER_NEAREST;
                samp_d.mag_filter = SAGE_GPU_FILTER_NEAREST;
                samp_d.mip_filter = SAGE_GPU_FILTER_NEAREST;
                samp_d.address_u = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
                samp_d.address_v = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
                samp_d.address_w = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
                (void)sage_gpu_sampler_create(gpu, &samp_d, &state->pixel_sampler);

                SageGpuTextureDesc td = {};
                td.width = state->neko_view.width;
                td.height = state->neko_view.height;
                td.mip_levels = 1u;
                td.format = SAGE_GPU_FORMAT_RGBA8_UNORM;
                td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
                if (sage_gpu_texture_create(gpu, &td, &state->neko_gpu_tex) == SAGE_OK) {
                    (void)sage_gpu_texture_upload(gpu, state->neko_gpu_tex, state->neko_rgba,
                                                  (size_t)td.width * td.height * 4u);
                }

                td.width = state->cheese_view.width;
                td.height = state->cheese_view.height;
                if (sage_gpu_texture_create(gpu, &td, &state->cheese_gpu_tex) == SAGE_OK) {
                    (void)sage_gpu_texture_upload(gpu, state->cheese_gpu_tex, state->cheese_rgba,
                                                  (size_t)td.width * td.height * 4u);
                }
            }
        }

        sage_app_set_gpu_render(app, sage_demo_gpu_render, state);
    }

    const float initial_linear_velocity[3] = {4.0f, 2.2f, 0.0f};
    const float initial_angular_velocity[3] = {0.0f, 0.0f, 0.0f};
    return sage_phys_body_set_velocity(physics, ball, initial_linear_velocity,
                                       initial_angular_velocity);
}

extern "C" void sage_demo_shutdown(SageApp* app, void* user_data) {
    DemoState* state = static_cast<DemoState*>(user_data);
    std::printf("Chase summary: cheese eaten=%u, mouse caught=%u\n",
                (unsigned)state->chase.cheese_eaten,
                (unsigned)state->chase.mouse_caught);
    SageGpuDevice* gpu = sage_app_gpu(app);
    if (gpu) {
        sage_gpu_texture_destroy(gpu, state->neko_gpu_tex);
        sage_gpu_texture_destroy(gpu, state->cheese_gpu_tex);
        sage_gpu_sampler_destroy(gpu, state->pixel_sampler);
        sage_gpu_pipeline_destroy(gpu, state->sprite_pipeline);
        sage_gpu_shader_destroy(gpu, state->sprite_vs);
        sage_gpu_shader_destroy(gpu, state->sprite_fs);
        sage_gpu_pipeline_destroy(gpu, state->pipeline);
        sage_gpu_render_pass_destroy(gpu, state->render_pass);
        sage_gpu_shader_destroy(gpu, state->vert_shader);
        sage_gpu_shader_destroy(gpu, state->frag_shader);
    }
    if (state->assets) {
        sage_asset_manager_destroy(state->assets);
        state->assets = NULL;
    }
    sage_free(NULL, state->impact_pcm);
    sage_free(NULL, state->munch_pcm);
    sage_free(NULL, state->pounce_pcm);
    state->impact_pcm = state->munch_pcm = state->pounce_pcm = NULL;
}

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;
#ifdef SAGE_DEFAULT_PACK_DIR
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
#else
    const char* pack_dir = ".";
#endif
    app_cfg.ecs.max_entities = 16;
    app_cfg.physics.gravity_mps2[0] = 0.0f;
    app_cfg.physics.gravity_mps2[1] = 0.0f;
    app_cfg.physics.gravity_mps2[2] = 0.0f;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) {
            app_cfg.vsync = SAGE_VSYNC_OFF;
        } else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* val = argv[i] + 10;
            if (std::strcmp(val, "vulkan") == 0 || std::strcmp(val, "vk") == 0) {
                requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            } else if (std::strcmp(val, "gl") == 0 || std::strcmp(val, "gles") == 0) {
                requested_gpu = SAGE_GPU_BACKEND_GL;
            } else if (std::strcmp(val, "ink") == 0) {
                requested_gpu = SAGE_GPU_BACKEND_INK;
            } else if (std::strcmp(val, "auto") == 0) {
                requested_gpu = SAGE_GPU_BACKEND_AUTO;
            } else {
                std::fprintf(stderr, "--backend must be vulkan, gl, ink, or auto\n");
                return 1;
            }
        } else if (std::strncmp(argv[i], "--render-scale=", 15) == 0) {
            app_cfg.render_scale = (float)std::atof(argv[i] + 15);
            if (!(app_cfg.render_scale >= 0.1f && app_cfg.render_scale <= 2.0f)) {
                std::fprintf(stderr, "--render-scale must be in [0.1, 2]\n");
                return 1;
            }
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) {
            pack_dir = argv[i] + 11;
        } else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) {
            app_cfg.bench_seconds = std::atof(argv[i] + 16);
        } else if (std::strncmp(argv[i], "--workers=", 10) == 0) {
            const int w = std::atoi(argv[i] + 10);
            if (w < 0 || w > 64) {
                std::fprintf(stderr, "--workers must be in [0, 64]\n");
                return 1;
            }
            app_cfg.job_workers = (uint32_t)w;
        }
    }

    SageGpuBackend try_order[3];
    int try_count = 0;
    if (requested_gpu == SAGE_GPU_BACKEND_AUTO) {
        try_order[try_count++] = SAGE_GPU_BACKEND_VULKAN;
        try_order[try_count++] = SAGE_GPU_BACKEND_GL;
        try_order[try_count++] = SAGE_GPU_BACKEND_INK;
    } else {
        try_order[try_count++] = requested_gpu;
    }

    SageApp* app = NULL;
    SageGpuBackend active_backend = SAGE_GPU_BACKEND_INK;
    char title_buf[128];

    for (int t = 0; t < try_count && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf),
                      "SAGE · %s + %s (Neko & Mouse Chase)",
                      sage_gpu_backend_name(cand),
                      sage_phys_backend_name());
        app_cfg.title = title_buf;

        SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
        sdl_cfg.title = app_cfg.title;
        sdl_cfg.width = app_cfg.width;
        sdl_cfg.height = app_cfg.height;
        sdl_cfg.vsync = app_cfg.vsync;
        if (cand == SAGE_GPU_BACKEND_VULKAN) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
            app_cfg.enable_gpu = 1;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else if (cand == SAGE_GPU_BACKEND_GL) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            app_cfg.enable_gpu = 1;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_GL;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
            app_cfg.enable_gpu = 0;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_INK;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        }

        SagePlatform* platform = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!platform) continue;
        app = sage_app_create(platform, &app_cfg, NULL);
        if (!app) {
            sage_platform_destroy(platform);
            continue;
        }
        active_backend = cand;
    }
    if (!app) {
        std::fprintf(stderr, "SAGE demo failed to initialize graphics backend\n");
        return 1;
    }

    if (sage_app_gpu(app)) {
        SageGpuInfo gi;
        sage_gpu_device_info(sage_app_gpu(app), &gi);
        std::printf("GPU backend: %s (%s, %s)\n",
                    sage_gpu_backend_name(gi.backend), gi.device_name, gi.api_version);
    } else {
        std::printf("GPU backend: %s (CPU tile renderer)\n",
                    sage_gpu_backend_name(active_backend));
    }
    std::printf("V-Sync: %s (V toggles, I toggles interpolation, F3 toggles stats)\n",
                sage_vsync_mode_string(sage_platform_get_vsync(sage_app_platform(app))));

    DemoState state = {};
    state.pack_dir = pack_dir;
    const SageResult result = sage_app_run(app, sage_demo_init, NULL, sage_demo_shutdown, &state);
    sage_app_destroy(app);
    if (result != SAGE_OK) {
        std::fprintf(stderr, "SAGE demo failed: %s\n", sage_ecs_result_string(result));
        return 1;
    }
    return 0;
}
