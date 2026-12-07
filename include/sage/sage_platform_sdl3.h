/* SPDX-License-Identifier: Apache-2.0 */
/* Desktop SDL3 implementation of SAGE's C99 SagePlatformOps HAL. */
#ifndef SAGE_PLATFORM_SDL3_H
#define SAGE_PLATFORM_SDL3_H

#include "sage_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum SageSdl3VideoMode {
    SAGE_SDL3_VIDEO_RENDERER = 0, /* SDL_Renderer streaming texture (Grade 1 · Ink) */
    SAGE_SDL3_VIDEO_VULKAN = 1,   /* SDL_WINDOW_VULKAN zero-copy swapchain (Grade 3 · Brush) */
    SAGE_SDL3_VIDEO_OPENGL = 2    /* SDL_WINDOW_OPENGL 3.3 Core / ES 3.1 (Grade 2 · Paper) */
} SageSdl3VideoMode;

typedef struct SageSdl3Config {
    const char* title;
    int32_t width;
    int32_t height;
    int32_t resizable;
    int32_t high_pixel_density;
    SageVsyncMode vsync;
    SageSdl3VideoMode video_mode;
    int32_t hidden; /* Nonzero creates a hidden window (for headless GL golden tests). */
    /* Optional external window embedding (caller owns SDL_Window* & event loop). */
    void* external_window;
    void* external_gl_context;
    int32_t external_event_loop;
} SageSdl3Config;

SageSdl3Config sage_platform_sdl3_config_default(void);
SagePlatform* sage_platform_sdl3_create(const SageSdl3Config* config,
                                        const SageAllocator* allocator);

/*
 * Convenience wrapper attaching a SagePlatform (and its SageGpuHostHooks) to
 * an already-created caller-owned SDL_Window* passed opaquely. Does not create
 * or destroy the window, nor quit SDL_INIT_VIDEO on destroy.
 */
SagePlatform* sage_platform_sdl3_attach_window(void* sdl_window,
                                               SageSdl3VideoMode video_mode,
                                               const SageAllocator* allocator);

/*
 * Populates a SageGpuHostHooks struct bound directly to a caller-owned
 * SDL_Window* (for creating a SageGpuDevice or secondary SageGpuSwapchain
 * without spinning up a full SagePlatform).
 */
SageResult sage_platform_sdl3_fill_gpu_hooks(void* sdl_window,
                                             SageSdl3VideoMode video_mode,
                                             SageGpuHostHooks* out_hooks);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PLATFORM_SDL3_H */
