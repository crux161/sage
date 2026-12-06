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
} SageSdl3Config;

SageSdl3Config sage_platform_sdl3_config_default(void);
SagePlatform* sage_platform_sdl3_create(const SageSdl3Config* config,
                                        const SageAllocator* allocator);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PLATFORM_SDL3_H */
