#include "sage/sage_platform_sdl3.h"
#include "sage/sage_audio_sdl3.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <string.h>

typedef struct Sdl3Backend {
    SageAllocator allocator;
    SageSdl3VideoMode video_mode;
    SDL_Window* window;
    int window_owned;
    int video_subsystem_owned;
    int external_event_loop;
    SDL_Renderer* renderer;
    SDL_GLContext gl_context;
    int gl_context_owned;
    int vk_library_loaded;
    SDL_Texture* texture;
    int32_t tex_w;
    int32_t tex_h;
    SDL_Gamepad* gamepad;
    SDL_JoystickID gamepad_id;
    SageAudioDevice* audio_device;
    int audio_subsystem_owned;
    SageVsyncMode vsync;
    uint64_t start_counter;
    uint64_t counter_freq;
} Sdl3Backend;

static SageKey map_scancode(SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
        return (SageKey)(SAGE_KEY_A + (sc - SDL_SCANCODE_A));
    if (sc == SDL_SCANCODE_0) return SAGE_KEY_0;
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9)
        return (SageKey)(SAGE_KEY_1 + (sc - SDL_SCANCODE_1));
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12)
        return (SageKey)(SAGE_KEY_F1 + (sc - SDL_SCANCODE_F1));

    switch (sc) {
        case SDL_SCANCODE_UP:        return SAGE_KEY_UP;
        case SDL_SCANCODE_DOWN:      return SAGE_KEY_DOWN;
        case SDL_SCANCODE_LEFT:      return SAGE_KEY_LEFT;
        case SDL_SCANCODE_RIGHT:     return SAGE_KEY_RIGHT;
        case SDL_SCANCODE_SPACE:     return SAGE_KEY_SPACE;
        case SDL_SCANCODE_RETURN:    return SAGE_KEY_RETURN;
        case SDL_SCANCODE_ESCAPE:    return SAGE_KEY_ESCAPE;
        case SDL_SCANCODE_TAB:       return SAGE_KEY_TAB;
        case SDL_SCANCODE_BACKSPACE: return SAGE_KEY_BACKSPACE;
        case SDL_SCANCODE_LSHIFT:    return SAGE_KEY_LSHIFT;
        case SDL_SCANCODE_RSHIFT:    return SAGE_KEY_RSHIFT;
        case SDL_SCANCODE_LCTRL:     return SAGE_KEY_LCTRL;
        case SDL_SCANCODE_RCTRL:     return SAGE_KEY_RCTRL;
        default:                     return SAGE_KEY_UNKNOWN;
    }
}

static SageGamepadButton map_gamepad_button(SDL_GamepadButton btn, int* out_valid) {
    *out_valid = 1;
    switch (btn) {
        case SDL_GAMEPAD_BUTTON_SOUTH:          return SAGE_GAMEPAD_SOUTH;
        case SDL_GAMEPAD_BUTTON_EAST:           return SAGE_GAMEPAD_EAST;
        case SDL_GAMEPAD_BUTTON_WEST:           return SAGE_GAMEPAD_WEST;
        case SDL_GAMEPAD_BUTTON_NORTH:          return SAGE_GAMEPAD_NORTH;
        case SDL_GAMEPAD_BUTTON_DPAD_UP:        return SAGE_GAMEPAD_DPAD_UP;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN:      return SAGE_GAMEPAD_DPAD_DOWN;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT:      return SAGE_GAMEPAD_DPAD_LEFT;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:     return SAGE_GAMEPAD_DPAD_RIGHT;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:  return SAGE_GAMEPAD_LSHOULDER;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return SAGE_GAMEPAD_RSHOULDER;
        case SDL_GAMEPAD_BUTTON_START:          return SAGE_GAMEPAD_START;
        case SDL_GAMEPAD_BUTTON_BACK:           return SAGE_GAMEPAD_BACK;
        default:
            *out_valid = 0;
            return SAGE_GAMEPAD_SOUTH;
    }
}

static SageGamepadAxis map_gamepad_axis(SDL_GamepadAxis axis, int* out_valid, int* out_invert) {
    *out_valid = 1;
    *out_invert = 0;
    switch (axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:         return SAGE_GAMEPAD_AXIS_LEFT_X;
        case SDL_GAMEPAD_AXIS_LEFTY:         *out_invert = 1; return SAGE_GAMEPAD_AXIS_LEFT_Y;
        case SDL_GAMEPAD_AXIS_RIGHTX:        return SAGE_GAMEPAD_AXIS_RIGHT_X;
        case SDL_GAMEPAD_AXIS_RIGHTY:        *out_invert = 1; return SAGE_GAMEPAD_AXIS_RIGHT_Y;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:  return SAGE_GAMEPAD_AXIS_TRIGGER_LEFT;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return SAGE_GAMEPAD_AXIS_TRIGGER_RIGHT;
        default:
            *out_valid = 0;
            return SAGE_GAMEPAD_AXIS_LEFT_X;
    }
}

static void open_first_gamepad_if_none(Sdl3Backend* sdl) {
    int count = 0;
    SDL_JoystickID* ids;
    if (sdl->gamepad) return;
    ids = SDL_GetGamepads(&count);
    if (ids && count > 0) {
        sdl->gamepad = SDL_OpenGamepad(ids[0]);
        if (sdl->gamepad) sdl->gamepad_id = ids[0];
    }
    SDL_free(ids);
}

static SageResult sdl3_poll_events(void* raw,
                                   SageInput* input,
                                   int* out_quit,
                                   int* out_resized) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    SDL_Event ev;

    if (sdl->external_event_loop) return SAGE_OK;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_EVENT_QUIT:
                if (out_quit) *out_quit = 1;
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
                if (out_resized) *out_resized = 1;
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
                if (!ev.key.repeat) {
                    SageKey key = map_scancode(ev.key.scancode);
                    if (key != SAGE_KEY_UNKNOWN) {
                        sage_input_feed_key(input, key, ev.type == SDL_EVENT_KEY_DOWN ? 1 : 0);
                    }
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                int down = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) ? 1 : 0;
                if (ev.button.button == SDL_BUTTON_LEFT)
                    sage_input_feed_mouse_button(input, SAGE_MOUSE_LEFT, down);
                else if (ev.button.button == SDL_BUTTON_MIDDLE)
                    sage_input_feed_mouse_button(input, SAGE_MOUSE_MIDDLE, down);
                else if (ev.button.button == SDL_BUTTON_RIGHT)
                    sage_input_feed_mouse_button(input, SAGE_MOUSE_RIGHT, down);
                break;
            }
            case SDL_EVENT_MOUSE_MOTION:
                sage_input_feed_mouse_motion(input, ev.motion.x, ev.motion.y,
                                             ev.motion.xrel, ev.motion.yrel);
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                sage_input_feed_mouse_wheel(input, ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED
                                                       ? -ev.wheel.y : ev.wheel.y);
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                open_first_gamepad_if_none(sdl);
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                if (sdl->gamepad && ev.gdevice.which == sdl->gamepad_id) {
                    SDL_CloseGamepad(sdl->gamepad);
                    sdl->gamepad = NULL;
                    sdl->gamepad_id = 0;
                    input->gamepad_connected = 0u;
                    open_first_gamepad_if_none(sdl);
                }
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP: {
                int valid = 0;
                SageGamepadButton gb = map_gamepad_button(
                    (SDL_GamepadButton)ev.gbutton.button, &valid);
                if (valid) {
                    sage_input_feed_gamepad_button(
                        input, gb, ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ? 1 : 0);
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
                int valid = 0;
                int invert = 0;
                SageGamepadAxis ga = map_gamepad_axis(
                    (SDL_GamepadAxis)ev.gaxis.axis, &valid, &invert);
                if (valid) {
                    float norm = (float)ev.gaxis.value / 32767.0f;
                    if (norm < -1.0f) norm = -1.0f;
                    if (norm > 1.0f) norm = 1.0f;
                    if (invert) norm = -norm;
                    sage_input_feed_gamepad_axis(input, ga, norm);
                }
                break;
            }
            default:
                break;
        }
    }
    return SAGE_OK;
}

static void sdl3_output_size(void* raw,
                             int32_t* out_w,
                             int32_t* out_h,
                             float* out_scale) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    int w = 1;
    int h = 1;
    float scale = 1.0f;
    if (sdl->renderer) {
        SDL_GetCurrentRenderOutputSize(sdl->renderer, &w, &h);
    } else if (sdl->window) {
        SDL_GetWindowSizeInPixels(sdl->window, &w, &h);
    }
    if (sdl->window) scale = SDL_GetWindowDisplayScale(sdl->window);
    if (!(scale >= 1.0f)) scale = 1.0f;
    if (out_w) *out_w = (int32_t)w;
    if (out_h) *out_h = (int32_t)h;
    if (out_scale) *out_scale = scale;
}

static SageVsyncMode sdl3_set_vsync(void* raw, SageVsyncMode requested) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    if (sdl->video_mode == SAGE_SDL3_VIDEO_OPENGL && sdl->gl_context) {
        int interval = (requested == SAGE_VSYNC_OFF) ? 0 : ((requested == SAGE_VSYNC_ADAPTIVE) ? -1 : 1);
        if (SDL_GL_SetSwapInterval(interval)) {
            sdl->vsync = requested;
            return sdl->vsync;
        }
        if (interval == -1 && SDL_GL_SetSwapInterval(1)) {
            sdl->vsync = SAGE_VSYNC_ON;
            return sdl->vsync;
        }
        sdl->vsync = SAGE_VSYNC_OFF;
        return sdl->vsync;
    }
    if (sdl->video_mode == SAGE_SDL3_VIDEO_VULKAN) {
        sdl->vsync = requested;
        return sdl->vsync;
    }
    if (!sdl->renderer) return SAGE_VSYNC_OFF;

    if (requested == SAGE_VSYNC_OFF) {
        SDL_SetRenderVSync(sdl->renderer, SDL_RENDERER_VSYNC_DISABLED);
        sdl->vsync = SAGE_VSYNC_OFF;
        return sdl->vsync;
    }
    if (requested == SAGE_VSYNC_ADAPTIVE) {
        if (SDL_SetRenderVSync(sdl->renderer, SDL_RENDERER_VSYNC_ADAPTIVE)) {
            sdl->vsync = SAGE_VSYNC_ADAPTIVE;
            return sdl->vsync;
        }
    }
    if (SDL_SetRenderVSync(sdl->renderer, 1)) {
        sdl->vsync = SAGE_VSYNC_ON;
        return sdl->vsync;
    }
    if (SDL_SetRenderVSync(sdl->renderer, SDL_RENDERER_VSYNC_ADAPTIVE)) {
        sdl->vsync = SAGE_VSYNC_ADAPTIVE;
        return sdl->vsync;
    }
    sage_logf(SAGE_LOG_WARN, "sdl3", "V-Sync unavailable: %s", SDL_GetError());
    sdl->vsync = SAGE_VSYNC_OFF;
    return sdl->vsync;
}

static SageVsyncMode sdl3_get_vsync(void* raw) {
    return ((Sdl3Backend*)raw)->vsync;
}

static SageResult ensure_streaming_texture(Sdl3Backend* sdl, int32_t width, int32_t height) {
    if (sdl->texture && sdl->tex_w == width && sdl->tex_h == height) return SAGE_OK;
    if (sdl->texture) {
        SDL_DestroyTexture(sdl->texture);
        sdl->texture = NULL;
    }
    sdl->texture = SDL_CreateTexture(sdl->renderer,
                                     SDL_PIXELFORMAT_RGBA32,
                                     SDL_TEXTUREACCESS_STREAMING,
                                     width,
                                     height);
    if (!sdl->texture) return SAGE_ERR_RENDER;
    SDL_SetTextureScaleMode(sdl->texture, SDL_SCALEMODE_LINEAR);
    sdl->tex_w = width;
    sdl->tex_h = height;
    return SAGE_OK;
}

static SageResult sdl3_present_rgba8(void* raw,
                                     const uint8_t* pixels,
                                     int32_t width,
                                     int32_t height,
                                     int32_t stride_bytes,
                                     const SageRectF* dst_viewport,
                                     const char* const* overlay_lines,
                                     uint32_t overlay_line_count) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    SDL_FRect dst;
    const SDL_FRect* dst_ptr = NULL;
    SageResult res = ensure_streaming_texture(sdl, width, height);
    if (res != SAGE_OK) return res;

    if (dst_viewport) {
        dst.x = dst_viewport->x;
        dst.y = dst_viewport->y;
        dst.w = dst_viewport->w;
        dst.h = dst_viewport->h;
        dst_ptr = &dst;
    }

    if (!SDL_UpdateTexture(sdl->texture, NULL, pixels, stride_bytes) ||
        !SDL_SetRenderDrawColor(sdl->renderer, 0, 0, 0, 255) ||
        !SDL_RenderClear(sdl->renderer) ||
        !SDL_RenderTexture(sdl->renderer, sdl->texture, NULL, dst_ptr)) {
        return SAGE_ERR_RENDER;
    }

    if (overlay_lines && overlay_line_count > 0u) {
        float scale = sdl->window ? SDL_GetWindowDisplayScale(sdl->window) : 1.0f;
        float line_h = (float)SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE + 4.0f;
        float base_x = (dst_viewport ? dst_viewport->x : 0.0f) / (scale >= 1.0f ? scale : 1.0f) + 8.0f;
        float base_y = (dst_viewport ? dst_viewport->y : 0.0f) / (scale >= 1.0f ? scale : 1.0f) + 8.0f;
        uint32_t i;

        if (!(scale >= 1.0f)) scale = 1.0f;
        SDL_SetRenderScale(sdl->renderer, scale, scale);
        SDL_SetRenderDrawColor(sdl->renderer, 235, 235, 235, 255);
        for (i = 0u; i < overlay_line_count; ++i) {
            if (overlay_lines[i] && overlay_lines[i][0] != '\0') {
                SDL_RenderDebugText(sdl->renderer, base_x,
                                    base_y + line_h * (float)i, overlay_lines[i]);
            }
        }
        SDL_SetRenderScale(sdl->renderer, 1.0f, 1.0f);
    }

    return SDL_RenderPresent(sdl->renderer) ? SAGE_OK : SAGE_ERR_RENDER;
}

static uint64_t sdl3_time_ns(void* raw) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    uint64_t ticks = SDL_GetPerformanceCounter() - sdl->start_counter;
    uint64_t freq = sdl->counter_freq;
    uint64_t sec;
    uint64_t rem;
    if (!freq) return 0u;
    sec = ticks / freq;
    rem = ticks % freq;
    return sec * 1000000000ull + (rem * 1000000000ull) / freq;
}

static SageResult sdl3_audio_attach(void* raw, SageAudioMixer* mixer) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    if (!mixer) return SAGE_ERR_ARGUMENT;
    if (sdl->audio_device) {
        sage_audio_sdl3_device_close(sdl->audio_device);
        sdl->audio_device = NULL;
    }
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return SAGE_ERR_AUDIO;
        sdl->audio_subsystem_owned = 1;
    }
    sdl->audio_device = sage_audio_sdl3_device_open(mixer);
    return sdl->audio_device ? SAGE_OK : SAGE_ERR_AUDIO;
}

static void sdl3_audio_detach(void* raw) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    if (sdl->audio_device) {
        sage_audio_sdl3_device_close(sdl->audio_device);
        sdl->audio_device = NULL;
    }
    if (sdl->audio_subsystem_owned) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        sdl->audio_subsystem_owned = 0;
    }
}

static SageResult sdl3_audio_lock(void* raw) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    return sdl->audio_device ? sage_audio_sdl3_device_lock(sdl->audio_device) : SAGE_OK;
}

static SageResult sdl3_audio_unlock(void* raw) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    return sdl->audio_device ? sage_audio_sdl3_device_unlock(sdl->audio_device) : SAGE_OK;
}

typedef SageProcAddress (*SageVkGetInstanceProcAddrFn)(VkInstance instance, const char* name);

static SageProcAddress sdl3_get_vk_proc_addr(void* raw, void* vk_instance, const char* name) {
    SageVkGetInstanceProcAddrFn loader;
    (void)raw;
    loader = (SageVkGetInstanceProcAddrFn)SDL_Vulkan_GetVkGetInstanceProcAddr();
    if (!loader) return NULL;
    return loader((VkInstance)vk_instance, name);
}

static const char* const* sdl3_get_vk_instance_extensions(void* raw, uint32_t* out_count) {
    Uint32 count = 0u;
    const char* const* exts;
    (void)raw;
    exts = SDL_Vulkan_GetInstanceExtensions(&count);
    if (out_count) *out_count = (uint32_t)count;
    return exts;
}

static SageResult sdl3_create_vk_surface(void* raw, void* vk_instance, uint64_t* out_surface) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    VkSurfaceKHR surf = 0;
    if (!sdl || !sdl->window || !vk_instance || !out_surface) return SAGE_ERR_ARGUMENT;
    if (!SDL_Vulkan_CreateSurface(sdl->window, (VkInstance)vk_instance, NULL, &surf)) {
        sage_logf(SAGE_LOG_ERROR, "sdl3", "SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
        return SAGE_ERR_RENDER;
    }
    *out_surface = (uint64_t)(uintptr_t)surf;
    return SAGE_OK;
}

static void sdl3_destroy_vk_surface(void* raw, void* vk_instance, uint64_t surface) {
    (void)raw;
    if (vk_instance && surface) {
        SDL_Vulkan_DestroySurface((VkInstance)vk_instance, (VkSurfaceKHR)(uintptr_t)surface, NULL);
    }
}

static SageProcAddress sdl3_get_gl_proc_addr(void* raw, const char* name) {
    (void)raw;
    return (SageProcAddress)SDL_GL_GetProcAddress(name);
}

static SageResult sdl3_gl_make_current(void* raw) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    if (!sdl || !sdl->window || !sdl->gl_context) return SAGE_ERR_NOT_FOUND;
    return SDL_GL_MakeCurrent(sdl->window, sdl->gl_context) ? SAGE_OK : SAGE_ERR_RENDER;
}

static SageResult sdl3_gl_swap_buffers(void* raw) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    if (!sdl || !sdl->window || !sdl->gl_context) return SAGE_ERR_NOT_FOUND;
    return SDL_GL_SwapWindow(sdl->window) ? SAGE_OK : SAGE_ERR_RENDER;
}

static void sdl3_destroy(void* raw) {
    Sdl3Backend* sdl = (Sdl3Backend*)raw;
    SageAllocator alloc;
    if (!sdl) return;
    alloc = sdl->allocator;

    sdl3_audio_detach(sdl);
    if (sdl->gamepad) SDL_CloseGamepad(sdl->gamepad);
    if (sdl->texture) SDL_DestroyTexture(sdl->texture);
    if (sdl->renderer) SDL_DestroyRenderer(sdl->renderer);
    if (sdl->gl_context && sdl->gl_context_owned) SDL_GL_DestroyContext(sdl->gl_context);
    if (sdl->window && sdl->window_owned) SDL_DestroyWindow(sdl->window);
    if (sdl->vk_library_loaded) SDL_Vulkan_UnloadLibrary();
    if (sdl->video_subsystem_owned) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        if (SDL_WasInit(0) == 0) SDL_Quit();
    }
    sage_free(&alloc, sdl);
}

static const SagePlatformOps kSdl3Ops = {
    "sdl3",
    sdl3_poll_events,
    sdl3_output_size,
    sdl3_set_vsync,
    sdl3_get_vsync,
    sdl3_present_rgba8,
    sdl3_time_ns,
    sdl3_audio_attach,
    sdl3_audio_detach,
    sdl3_audio_lock,
    sdl3_audio_unlock,
    sdl3_get_vk_proc_addr,
    sdl3_get_vk_instance_extensions,
    sdl3_create_vk_surface,
    sdl3_destroy_vk_surface,
    sdl3_get_gl_proc_addr,
    sdl3_gl_make_current,
    sdl3_gl_swap_buffers,
    sdl3_destroy
};

SageSdl3Config sage_platform_sdl3_config_default(void) {
    SageSdl3Config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.title = "SAGE";
    cfg.width = 960;
    cfg.height = 540;
    cfg.resizable = 1;
    cfg.high_pixel_density = 1;
    cfg.vsync = SAGE_VSYNC_ON;
    cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
    cfg.hidden = 0;
    return cfg;
}

SagePlatform* sage_platform_sdl3_create(const SageSdl3Config* input_config,
                                        const SageAllocator* allocator) {
    SageSdl3Config cfg = input_config ? *input_config : sage_platform_sdl3_config_default();
    Sdl3Backend* sdl;
    SagePlatform* platform;
    SDL_WindowFlags flags = 0;

    if (!cfg.external_window && (cfg.width <= 0 || cfg.height <= 0)) return NULL;
    if (!cfg.external_window) {
        if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
            sage_logf(SAGE_LOG_ERROR, "sdl3", "SDL_InitSubSystem(VIDEO) failed: %s", SDL_GetError());
            return NULL;
        }
        SDL_InitSubSystem(SDL_INIT_GAMEPAD); /* Optional; ignore failure if unavailable. */
    }

    sdl = (Sdl3Backend*)sage_calloc(allocator, 1u, sizeof(*sdl));
    if (!sdl) {
        if (!cfg.external_window) SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        return NULL;
    }
    sdl->allocator = allocator ? *allocator : sage_allocator_default();
    if (!sdl->allocator.alloc || !sdl->allocator.realloc || !sdl->allocator.free)
        sdl->allocator = sage_allocator_default();
    sdl->video_mode = cfg.video_mode;
    sdl->window_owned = cfg.external_window ? 0 : 1;
    sdl->video_subsystem_owned = cfg.external_window ? 0 : 1;
    sdl->external_event_loop = cfg.external_event_loop ? 1 : 0;

    if (cfg.external_window) {
        sdl->window = (SDL_Window*)cfg.external_window;
        if (cfg.video_mode == SAGE_SDL3_VIDEO_VULKAN) {
            int vk_loaded = SDL_Vulkan_LoadLibrary(NULL);
#if defined(__APPLE__)
            if (!vk_loaded) vk_loaded = SDL_Vulkan_LoadLibrary("/opt/homebrew/lib/libvulkan.1.dylib");
            if (!vk_loaded) vk_loaded = SDL_Vulkan_LoadLibrary("/usr/local/lib/libvulkan.1.dylib");
            if (!vk_loaded) vk_loaded = SDL_Vulkan_LoadLibrary("/opt/homebrew/lib/libMoltenVK.dylib");
            if (!vk_loaded) vk_loaded = SDL_Vulkan_LoadLibrary("/usr/local/lib/libMoltenVK.dylib");
#endif
            if (vk_loaded) sdl->vk_library_loaded = 1;
        } else if (cfg.video_mode == SAGE_SDL3_VIDEO_OPENGL) {
            if (cfg.external_gl_context) {
                sdl->gl_context = (SDL_GLContext)cfg.external_gl_context;
                sdl->gl_context_owned = 0;
            } else {
                sdl->gl_context = SDL_GL_CreateContext(sdl->window);
                sdl->gl_context_owned = sdl->gl_context ? 1 : 0;
            }
            if (sdl->gl_context) SDL_GL_MakeCurrent(sdl->window, sdl->gl_context);
        }
    } else {
        if (cfg.resizable) flags |= SDL_WINDOW_RESIZABLE;
        if (cfg.high_pixel_density) flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (cfg.hidden) flags |= SDL_WINDOW_HIDDEN;

        if (cfg.video_mode == SAGE_SDL3_VIDEO_VULKAN) {
            int vk_loaded = SDL_Vulkan_LoadLibrary(NULL);
#if defined(__APPLE__)
            if (!vk_loaded) vk_loaded = SDL_Vulkan_LoadLibrary("/opt/homebrew/lib/libvulkan.1.dylib");
            if (!vk_loaded) vk_loaded = SDL_Vulkan_LoadLibrary("/usr/local/lib/libvulkan.1.dylib");
            if (!vk_loaded) vk_loaded = SDL_Vulkan_LoadLibrary("/opt/homebrew/lib/libMoltenVK.dylib");
            if (!vk_loaded) vk_loaded = SDL_Vulkan_LoadLibrary("/usr/local/lib/libMoltenVK.dylib");
#endif
            if (!vk_loaded) {
                sage_logf(SAGE_LOG_ERROR, "sdl3", "SDL_Vulkan_LoadLibrary failed: %s", SDL_GetError());
                sdl3_destroy(sdl);
                return NULL;
            }
            sdl->vk_library_loaded = 1;
            flags |= SDL_WINDOW_VULKAN;
            sdl->window = SDL_CreateWindow(cfg.title ? cfg.title : "SAGE", cfg.width, cfg.height, flags);
            if (!sdl->window) {
                sage_logf(SAGE_LOG_ERROR, "sdl3", "SDL_CreateWindow(VULKAN) failed: %s", SDL_GetError());
                sdl3_destroy(sdl);
                return NULL;
            }
        } else if (cfg.video_mode == SAGE_SDL3_VIDEO_OPENGL) {
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
            SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
            flags |= SDL_WINDOW_OPENGL;
            sdl->window = SDL_CreateWindow(cfg.title ? cfg.title : "SAGE", cfg.width, cfg.height, flags);
            if (!sdl->window) {
                sage_logf(SAGE_LOG_ERROR, "sdl3", "SDL_CreateWindow(OPENGL) failed: %s", SDL_GetError());
                sdl3_destroy(sdl);
                return NULL;
            }
            sdl->gl_context = SDL_GL_CreateContext(sdl->window);
            if (!sdl->gl_context) {
                sage_logf(SAGE_LOG_ERROR, "sdl3", "SDL_GL_CreateContext failed: %s", SDL_GetError());
                sdl3_destroy(sdl);
                return NULL;
            }
            sdl->gl_context_owned = 1;
            SDL_GL_MakeCurrent(sdl->window, sdl->gl_context);
        } else {
            if (!SDL_CreateWindowAndRenderer(cfg.title ? cfg.title : "SAGE",
                                             cfg.width, cfg.height, flags,
                                             &sdl->window, &sdl->renderer)) {
                sage_logf(SAGE_LOG_ERROR, "sdl3", "SDL_CreateWindowAndRenderer failed: %s", SDL_GetError());
                sdl3_destroy(sdl);
                return NULL;
            }
        }
    }

    sdl->start_counter = SDL_GetPerformanceCounter();
    sdl->counter_freq = SDL_GetPerformanceFrequency();
    sdl3_set_vsync(sdl, cfg.vsync);
    if (!cfg.external_window) open_first_gamepad_if_none(sdl);

    platform = sage_platform_create(&kSdl3Ops, sdl, allocator);
    if (!platform) {
        sdl3_destroy(sdl);
        return NULL;
    }
    return platform;
}

static SageResult sdl3_ext_create_vk_surface(void* raw, void* vk_instance, uint64_t* out_surface) {
    SDL_Window* win = (SDL_Window*)raw;
    VkSurfaceKHR surf = 0;
    if (!win || !vk_instance || !out_surface) return SAGE_ERR_ARGUMENT;
    if (!SDL_Vulkan_CreateSurface(win, (VkInstance)vk_instance, NULL, &surf)) {
        return SAGE_ERR_RENDER;
    }
    *out_surface = (uint64_t)(uintptr_t)surf;
    return SAGE_OK;
}

static void sdl3_ext_get_drawable_size(void* raw, int32_t* out_w, int32_t* out_h) {
    SDL_Window* win = (SDL_Window*)raw;
    int w = 1, h = 1;
    if (win) SDL_GetWindowSizeInPixels(win, &w, &h);
    if (out_w) *out_w = (int32_t)w;
    if (out_h) *out_h = (int32_t)h;
}

static SageResult sdl3_ext_gl_swap_buffers(void* raw) {
    SDL_Window* win = (SDL_Window*)raw;
    return (win && SDL_GL_SwapWindow(win)) ? SAGE_OK : SAGE_ERR_RENDER;
}

SagePlatform* sage_platform_sdl3_attach_window(void* sdl_window,
                                               SageSdl3VideoMode video_mode,
                                               const SageAllocator* allocator) {
    SageSdl3Config cfg;
    if (!sdl_window) return NULL;
    cfg = sage_platform_sdl3_config_default();
    cfg.video_mode = video_mode;
    cfg.external_window = sdl_window;
    cfg.external_event_loop = 1;
    return sage_platform_sdl3_create(&cfg, allocator);
}

SageResult sage_platform_sdl3_fill_gpu_hooks(void* sdl_window,
                                             SageSdl3VideoMode video_mode,
                                             SageGpuHostHooks* out_hooks) {
    if (!sdl_window || !out_hooks) return SAGE_ERR_ARGUMENT;
    memset(out_hooks, 0, sizeof(*out_hooks));
    out_hooks->user_data = sdl_window;
    out_hooks->get_drawable_size = sdl3_ext_get_drawable_size;
    if (video_mode == SAGE_SDL3_VIDEO_VULKAN) {
        out_hooks->get_vk_proc_addr = (SageGpuProcAddress (*)(void*, void*, const char*))sdl3_get_vk_proc_addr;
        out_hooks->get_vk_instance_extensions = sdl3_get_vk_instance_extensions;
        out_hooks->create_vk_surface = sdl3_ext_create_vk_surface;
        out_hooks->destroy_vk_surface = sdl3_destroy_vk_surface;
    } else if (video_mode == SAGE_SDL3_VIDEO_OPENGL) {
        out_hooks->get_gl_proc_addr = (SageGpuProcAddress (*)(void*, const char*))sdl3_get_gl_proc_addr;
        out_hooks->gl_swap_buffers = sdl3_ext_gl_swap_buffers;
    }
    return SAGE_OK;
}
