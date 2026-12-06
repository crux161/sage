/*
 * NIMBUS / KUMO Platform HAL backend implementing 031-SAGE-CONTRACT.md (v0).
 *
 * Auto-activates when compiled for __kumo__ with SAGE_HAVE_NIMBUS_GPU=1 (once
 * PLAN/031 Phase S2 publishes <nimbus/gpu.h> in NIMBUS_SDK). On other targets
 * or pre-S2 SDKs, compiles to a zero-dependency stub.
 */
#include "sage/sage_platform_kumo.h"

#if defined(__kumo__) && defined(SAGE_HAVE_NIMBUS_GPU)

#include <nimbus/gpu.h>
#include <string.h>
#include <time.h>

typedef struct SageKumoBackend {
    SageAllocator allocator;
    NimbusGpu* gpu;
    NimbusView view;
    uint8_t* scale_scratch;
    size_t scale_scratch_bytes;
} SageKumoBackend;

static SageResult kumo_poll_events(void* backend,
                                   SageInput* input,
                                   int* out_quit,
                                   int* out_resized) {
    (void)backend;
    (void)input;
    if (out_quit) *out_quit = 0;
    if (out_resized) *out_resized = 0;
    return SAGE_OK;
}

static void kumo_output_size(void* backend,
                             int32_t* out_width_px,
                             int32_t* out_height_px,
                             float* out_display_scale) {
    SageKumoBackend* k = (SageKumoBackend*)backend;
    if (out_width_px) *out_width_px = (int32_t)k->view.width;
    if (out_height_px) *out_height_px = (int32_t)k->view.height;
    if (out_display_scale) *out_display_scale = 1.0f;
}

static SageVsyncMode kumo_set_vsync(void* backend, SageVsyncMode requested) {
    (void)backend;
    (void)requested;
    return SAGE_VSYNC_ON;
}

static SageVsyncMode kumo_get_vsync(void* backend) {
    (void)backend;
    return SAGE_VSYNC_ON;
}

static SageResult kumo_present_rgba8(void* backend,
                                     const uint8_t* pixels,
                                     int32_t width,
                                     int32_t height,
                                     int32_t stride_bytes,
                                     const SageRectF* dst_viewport,
                                     const char* const* overlay_lines,
                                     uint32_t overlay_line_count) {
    SageKumoBackend* k = (SageKumoBackend*)backend;
    (void)dst_viewport;
    (void)overlay_lines;
    (void)overlay_line_count;
    if (!k || !k->gpu || !pixels || width <= 0 || height <= 0) {
        return SAGE_ERR_ARGUMENT;
    }

    uint32_t vw = k->view.width;
    uint32_t vh = k->view.height;
    if (vw == 0u || vh == 0u) {
        return SAGE_ERR_RENDER;
    }

    int32_t src_stride = (stride_bytes > 0) ? stride_bytes : (width * 4);
    if ((uint32_t)width == vw && (uint32_t)height == vh) {
        return nimbus_view_present_rgba8(k->gpu, pixels, vw, vh, (uint32_t)src_stride) == 0
                   ? SAGE_OK
                   : SAGE_ERR_RENDER;
    }

    /* Nearest-neighbor scale into view dimensions when render target size differs. */
    size_t dst_stride = (size_t)vw * 4u;
    size_t needed = dst_stride * (size_t)vh;
    if (k->scale_scratch_bytes < needed) {
        uint8_t* next = (uint8_t*)sage_realloc(&k->allocator, k->scale_scratch, needed);
        if (!next) return SAGE_ERR_NOMEM;
        k->scale_scratch = next;
        k->scale_scratch_bytes = needed;
    }

    for (uint32_t y = 0u; y < vh; ++y) {
        uint32_t sy = (uint32_t)(((uint64_t)y * (uint64_t)height) / (uint64_t)vh);
        const uint8_t* src_row = pixels + (size_t)sy * (size_t)src_stride;
        uint8_t* dst_row = k->scale_scratch + (size_t)y * dst_stride;
        for (uint32_t x = 0u; x < vw; ++x) {
            uint32_t sx = (uint32_t)(((uint64_t)x * (uint64_t)width) / (uint64_t)vw);
            memcpy(dst_row + (size_t)x * 4u, src_row + (size_t)sx * 4u, 4u);
        }
    }

    return nimbus_view_present_rgba8(k->gpu, k->scale_scratch, vw, vh, (uint32_t)dst_stride) == 0
               ? SAGE_OK
               : SAGE_ERR_RENDER;
}

static uint64_t kumo_time_ns(void* backend) {
    (void)backend;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static SageResult kumo_audio_attach(void* backend, SageAudioMixer* mixer) {
    (void)backend;
    (void)mixer;
    return SAGE_ERR_AUDIO;
}

static SageProcAddress kumo_get_vk_proc_addr(void* backend, void* vk_instance, const char* name) {
    SageKumoBackend* k = (SageKumoBackend*)backend;
    if (!k || !k->gpu || !name) return NULL;
    return (SageProcAddress)nimbus_gpu_vk_proc_addr(k->gpu, vk_instance, name);
}

static void kumo_destroy(void* backend) {
    SageKumoBackend* k = (SageKumoBackend*)backend;
    if (!k) return;
    SageAllocator alloc = k->allocator;
    sage_free(&alloc, k->scale_scratch);
    sage_free(&alloc, k);
}

static const SagePlatformOps kSageKumoOps = {
    "kumo",
    kumo_poll_events,
    kumo_output_size,
    kumo_set_vsync,
    kumo_get_vsync,
    kumo_present_rgba8,
    kumo_time_ns,
    kumo_audio_attach,
    NULL, /* audio_detach */
    NULL, /* audio_lock */
    NULL, /* audio_unlock */
    kumo_get_vk_proc_addr,
    NULL, /* get_vk_instance_extensions (offscreen per R1) */
    NULL, /* create_vk_surface */
    NULL, /* destroy_vk_surface */
    NULL, /* get_gl_proc_addr */
    NULL, /* gl_make_current */
    NULL, /* gl_swap_buffers */
    kumo_destroy
};

SagePlatform* sage_platform_kumo_create(void* nimbus_gpu, const SageAllocator* allocator) {
    if (!nimbus_gpu) return NULL;
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageKumoBackend* k = (SageKumoBackend*)sage_calloc(&alloc, 1u, sizeof(SageKumoBackend));
    if (!k) return NULL;
    k->allocator = alloc;
    k->gpu = (NimbusGpu*)nimbus_gpu;
    if (nimbus_view_get(k->gpu, &k->view) != 0) {
        sage_free(&alloc, k);
        return NULL;
    }
    SagePlatform* p = sage_platform_create(&kSageKumoOps, k, &alloc);
    if (!p) {
        sage_free(&alloc, k);
        return NULL;
    }
    return p;
}

uint64_t sage_platform_kumo_budget_bytes(const SagePlatform* platform) {
    if (!platform) return 0u;
    const char* name = sage_platform_name(platform);
    if (!name || strcmp(name, "kumo") != 0) return 0u;
    const SageKumoBackend* k = (const SageKumoBackend*)sage_platform_backend(platform);
    if (!k || !k->gpu) return 0u;
    return (uint64_t)nimbus_gpu_budget_bytes(k->gpu);
}

#else

SagePlatform* sage_platform_kumo_create(void* nimbus_gpu, const SageAllocator* allocator) {
    (void)nimbus_gpu;
    (void)allocator;
    return NULL;
}

uint64_t sage_platform_kumo_budget_bytes(const SagePlatform* platform) {
    (void)platform;
    return 0u;
}

#endif

/* =========================================================================
 * KUMO / RK3588 Custom-OS Ink Bring-Up HAL & Golden-Frame CRC32 Parity
 * =========================================================================*/
#include <string.h>
#include <time.h>

typedef struct SageKumoInkBackend {
    SageAllocator allocator;
    int32_t width;
    int32_t height;
    uint32_t last_crc32;
    uint64_t frames_presented;
    uint64_t fallback_ticks;
} SageKumoInkBackend;

static uint32_t kumo_ink_crc32_bytes(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static SageResult kumo_ink_poll(void* backend, SageInput* input, int* out_quit, int* out_resized) {
    (void)backend; (void)input;
    if (out_quit) *out_quit = 0;
    if (out_resized) *out_resized = 0;
    return SAGE_OK;
}

static void kumo_ink_output_size(void* backend, int32_t* w, int32_t* h, float* scale) {
    const SageKumoInkBackend* k = (const SageKumoInkBackend*)backend;
    if (w) *w = k ? k->width : 320;
    if (h) *h = k ? k->height : 180;
    if (scale) *scale = 1.0f;
}

static SageVsyncMode kumo_ink_vsync(void* backend, SageVsyncMode req) { (void)backend; return req; }
static SageVsyncMode kumo_ink_get_vsync(void* backend) { (void)backend; return SAGE_VSYNC_OFF; }

static SageResult kumo_ink_present(void* backend,
                                   const uint8_t* pixels,
                                   int32_t width,
                                   int32_t height,
                                   int32_t stride_bytes,
                                   const SageRectF* dst_viewport,
                                   const char* const* overlay_lines,
                                   uint32_t overlay_line_count) {
    SageKumoInkBackend* k = (SageKumoInkBackend*)backend;
    (void)dst_viewport; (void)overlay_lines; (void)overlay_line_count;
    if (!k || !pixels || width <= 0 || height <= 0) return SAGE_ERR_ARGUMENT;
    int32_t stride = (stride_bytes > 0) ? stride_bytes : (width * 4);
    uint32_t crc = 0xFFFFFFFFu;
    for (int32_t y = 0; y < height; ++y) {
        const uint8_t* row = pixels + (size_t)y * (size_t)stride;
        for (int32_t x = 0; x < width * 4; ++x) {
            crc ^= (uint32_t)row[x];
            for (int b = 0; b < 8; ++b) {
                uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
                crc = (crc >> 1) ^ (0xEDB88320u & mask);
            }
        }
    }
    k->last_crc32 = ~crc;
    k->frames_presented++;
    return SAGE_OK;
}

static uint64_t kumo_ink_time_ns(void* backend) {
    SageKumoInkBackend* k = (SageKumoInkBackend*)backend;
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
#endif
    if (k) {
        k->fallback_ticks += 16666667ull;
        return k->fallback_ticks;
    }
    return 0u;
}

static void kumo_ink_destroy(void* backend) {
    SageKumoInkBackend* k = (SageKumoInkBackend*)backend;
    if (!k) return;
    SageAllocator alloc = k->allocator;
    sage_free(&alloc, k);
}

static const SagePlatformOps kSageKumoInkOps = {
    "kumo-ink",
    kumo_ink_poll,
    kumo_ink_output_size,
    kumo_ink_vsync,
    kumo_ink_get_vsync,
    kumo_ink_present,
    kumo_ink_time_ns,
    NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL,
    NULL, NULL, NULL,
    kumo_ink_destroy
};

SagePlatform* sage_platform_kumo_ink_create(int32_t width,
                                            int32_t height,
                                            const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageKumoInkBackend* k = (SageKumoInkBackend*)sage_calloc(&alloc, 1u, sizeof(*k));
    if (!k) return NULL;
    k->allocator = alloc;
    k->width = width > 16 ? width : 320;
    k->height = height > 16 ? height : 180;
    SagePlatform* p = sage_platform_create(&kSageKumoInkOps, k, &alloc);
    if (!p) {
        sage_free(&alloc, k);
        return NULL;
    }
    (void)kumo_ink_crc32_bytes;
    return p;
}

uint32_t sage_platform_kumo_golden_crc32(const SagePlatform* platform,
                                         uint64_t* out_frames_presented) {
    if (!platform) return 0u;
    const char* name = sage_platform_name(platform);
    if (!name || strcmp(name, "kumo-ink") != 0) return 0u;
    const SageKumoInkBackend* k = (const SageKumoInkBackend*)sage_platform_backend(platform);
    if (!k) return 0u;
    if (out_frames_presented) *out_frames_presented = k->frames_presented;
    return k->last_crc32;
}
