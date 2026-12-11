/* SPDX-License-Identifier: Apache-2.0 */
/*
 * OS-independent C99 platform HAL, custom allocator contract, capability-safe
 * virtual file / blob I/O, input state + action/axis mapping, and the
 * deterministic sage_app frame loop.
 *
 * No SDL, Vulkan, GL, POSIX, or OS headers cross this boundary. Porting SAGE to
 * a new OS (such as KUMO on RK3588 / relibc) requires implementing a single
 * SagePlatformOps table.
 */
#ifndef SAGE_PLATFORM_H
#define SAGE_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

#include "sage_audio.h"
#include "sage_ecs.h"
#include "sage_gpu.h"
#include "sage_jobs.h"
#include "sage_phys.h"
#include "sage_profile.h"
#include "sage_renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Allocator contract (single-heap relibc default, overridable per subsystem)
 * =========================================================================*/
typedef struct SageAllocator {
    void* (*alloc)(size_t size, void* user_data);
    void* (*realloc)(void* ptr, size_t size, void* user_data);
    void (*free)(void* ptr, void* user_data);
    void* user_data;
} SageAllocator;

SageAllocator sage_allocator_default(void);
void* sage_alloc(const SageAllocator* allocator, size_t size);
void* sage_calloc(const SageAllocator* allocator, size_t count, size_t element_size);
void* sage_realloc(const SageAllocator* allocator, void* ptr, size_t size);
void sage_free(const SageAllocator* allocator, void* ptr);

/* =========================================================================
 * Capability-safe Virtual File / Blob I/O (SageVfs)
 * =========================================================================*/
typedef struct SageVfs SageVfs;

typedef struct SageVfsOps {
    SageResult (*stat_size)(void* backend, const char* path, size_t* out_size);
    SageResult (*read_range)(void* backend,
                             const char* path,
                             size_t offset,
                             void* dst,
                             size_t size,
                             size_t* out_read);
    void (*destroy)(void* backend);
} SageVfsOps;

SageVfs* sage_vfs_create(const SageVfsOps* ops,
                         void* backend,
                         const SageAllocator* allocator);
void sage_vfs_destroy(SageVfs* vfs);

SageResult sage_vfs_size(const SageVfs* vfs, const char* path, size_t* out_size);
SageResult sage_vfs_read_range(const SageVfs* vfs,
                               const char* path,
                               size_t offset,
                               void* dst,
                               size_t size,
                               size_t* out_read);
/*
 * Allocates size + 1 bytes via allocator (default if NULL), reads the entire
 * blob, appends a trailing NUL byte for text convenience, and writes the exact
 * payload byte count to *out_size. Caller frees *out_bytes with sage_free().
 */
SageResult sage_vfs_read_all(const SageVfs* vfs,
                             const char* path,
                             const SageAllocator* allocator,
                             uint8_t** out_bytes,
                             size_t* out_size);

/*
 * Memory / VMO-backed VFS: mounts borrowed read-only byte slices by name.
 * Fits capability-scoped environments (e.g. KUMO VMO grants) with zero ambient
 * filesystem authority, as well as embedded assets and unit tests.
 */
SageVfs* sage_vfs_memory_create(const SageAllocator* allocator);
SageResult sage_vfs_memory_mount(SageVfs* vfs,
                                 const char* path,
                                 const void* bytes,
                                 size_t size);

#ifndef SAGE_NO_STDIO_VFS
/*
 * Scoped ISO C stdio VFS rooted at root_dir (rejects ".." traversal).
 */
SageVfs* sage_vfs_stdio_create(const char* root_dir, const SageAllocator* allocator);
#endif

/* =========================================================================
 * Input state & Action / Axis mapping
 * =========================================================================*/
typedef enum SageKey {
    SAGE_KEY_UNKNOWN = 0,
    SAGE_KEY_A, SAGE_KEY_B, SAGE_KEY_C, SAGE_KEY_D, SAGE_KEY_E, SAGE_KEY_F,
    SAGE_KEY_G, SAGE_KEY_H, SAGE_KEY_I, SAGE_KEY_J, SAGE_KEY_K, SAGE_KEY_L,
    SAGE_KEY_M, SAGE_KEY_N, SAGE_KEY_O, SAGE_KEY_P, SAGE_KEY_Q, SAGE_KEY_R,
    SAGE_KEY_S, SAGE_KEY_T, SAGE_KEY_U, SAGE_KEY_V, SAGE_KEY_W, SAGE_KEY_X,
    SAGE_KEY_Y, SAGE_KEY_Z,
    SAGE_KEY_0, SAGE_KEY_1, SAGE_KEY_2, SAGE_KEY_3, SAGE_KEY_4,
    SAGE_KEY_5, SAGE_KEY_6, SAGE_KEY_7, SAGE_KEY_8, SAGE_KEY_9,
    SAGE_KEY_UP, SAGE_KEY_DOWN, SAGE_KEY_LEFT, SAGE_KEY_RIGHT,
    SAGE_KEY_SPACE, SAGE_KEY_RETURN, SAGE_KEY_ESCAPE, SAGE_KEY_TAB, SAGE_KEY_BACKSPACE,
    SAGE_KEY_LSHIFT, SAGE_KEY_RSHIFT, SAGE_KEY_LCTRL, SAGE_KEY_RCTRL,
    SAGE_KEY_F1, SAGE_KEY_F2, SAGE_KEY_F3, SAGE_KEY_F4, SAGE_KEY_F5, SAGE_KEY_F6,
    SAGE_KEY_F7, SAGE_KEY_F8, SAGE_KEY_F9, SAGE_KEY_F10, SAGE_KEY_F11, SAGE_KEY_F12,
    SAGE_KEY_COUNT
} SageKey;

typedef enum SageMouseButton {
    SAGE_MOUSE_LEFT = 0,
    SAGE_MOUSE_MIDDLE = 1,
    SAGE_MOUSE_RIGHT = 2,
    SAGE_MOUSE_BUTTON_COUNT = 3
} SageMouseButton;

typedef enum SageGamepadButton {
    SAGE_GAMEPAD_SOUTH = 0,
    SAGE_GAMEPAD_EAST,
    SAGE_GAMEPAD_WEST,
    SAGE_GAMEPAD_NORTH,
    SAGE_GAMEPAD_DPAD_UP,
    SAGE_GAMEPAD_DPAD_DOWN,
    SAGE_GAMEPAD_DPAD_LEFT,
    SAGE_GAMEPAD_DPAD_RIGHT,
    SAGE_GAMEPAD_LSHOULDER,
    SAGE_GAMEPAD_RSHOULDER,
    SAGE_GAMEPAD_START,
    SAGE_GAMEPAD_BACK,
    SAGE_GAMEPAD_BUTTON_COUNT
} SageGamepadButton;

typedef enum SageGamepadAxis {
    SAGE_GAMEPAD_AXIS_LEFT_X = 0,
    SAGE_GAMEPAD_AXIS_LEFT_Y,
    SAGE_GAMEPAD_AXIS_RIGHT_X,
    SAGE_GAMEPAD_AXIS_RIGHT_Y,
    SAGE_GAMEPAD_AXIS_TRIGGER_LEFT,
    SAGE_GAMEPAD_AXIS_TRIGGER_RIGHT,
    SAGE_GAMEPAD_AXIS_COUNT
} SageGamepadAxis;

typedef struct SageInput {
    uint8_t key_down[SAGE_KEY_COUNT];
    uint8_t key_pressed[SAGE_KEY_COUNT];
    uint8_t key_released[SAGE_KEY_COUNT];

    uint8_t mouse_down[SAGE_MOUSE_BUTTON_COUNT];
    uint8_t mouse_pressed[SAGE_MOUSE_BUTTON_COUNT];
    uint8_t mouse_released[SAGE_MOUSE_BUTTON_COUNT];
    float mouse_x;
    float mouse_y;
    float mouse_dx;
    float mouse_dy;

    uint8_t gamepad_connected;
    uint8_t gamepad_down[SAGE_GAMEPAD_BUTTON_COUNT];
    uint8_t gamepad_pressed[SAGE_GAMEPAD_BUTTON_COUNT];
    uint8_t gamepad_released[SAGE_GAMEPAD_BUTTON_COUNT];
    float gamepad_axes[SAGE_GAMEPAD_AXIS_COUNT];

    /* Vertical wheel / trackpad scroll accumulated this frame (+ = away from the user). */
    float mouse_wheel;
} SageInput;

void sage_input_reset(SageInput* input);
void sage_input_begin_frame(SageInput* input);
void sage_input_feed_key(SageInput* input, SageKey key, int down);
void sage_input_feed_mouse_button(SageInput* input, SageMouseButton button, int down);
void sage_input_feed_mouse_motion(SageInput* input, float x, float y, float dx, float dy);
void sage_input_feed_mouse_wheel(SageInput* input, float delta);
void sage_input_feed_gamepad_button(SageInput* input, SageGamepadButton button, int down);
void sage_input_feed_gamepad_axis(SageInput* input, SageGamepadAxis axis, float value);

int sage_input_key_down(const SageInput* input, SageKey key);
int sage_input_key_pressed(const SageInput* input, SageKey key);
int sage_input_key_released(const SageInput* input, SageKey key);

#define SAGE_ACTION_NAME_CAPACITY 48u
#define SAGE_INVALID_BINDING_ID UINT32_MAX

typedef uint32_t SageActionId;
typedef uint32_t SageAxisId;
typedef struct SageActionMap SageActionMap;

SageActionMap* sage_action_map_create(const SageAllocator* allocator);
void sage_action_map_destroy(SageActionMap* map);

SageResult sage_action_define(SageActionMap* map, const char* name, SageActionId* out_id);
SageActionId sage_action_find(const SageActionMap* map, const char* name);
SageResult sage_action_clear_bindings(SageActionMap* map, SageActionId action);
SageResult sage_action_bind_key(SageActionMap* map, SageActionId action, SageKey key);
SageResult sage_action_bind_mouse(SageActionMap* map, SageActionId action, SageMouseButton button);
SageResult sage_action_bind_gamepad(SageActionMap* map,
                                    SageActionId action,
                                    SageGamepadButton button);

SageResult sage_axis_define(SageActionMap* map, const char* name, SageAxisId* out_id);
SageAxisId sage_axis_find(const SageActionMap* map, const char* name);
SageResult sage_axis_clear_bindings(SageActionMap* map, SageAxisId axis);
SageResult sage_axis_bind_keys(SageActionMap* map,
                               SageAxisId axis,
                               SageKey negative_key,
                               SageKey positive_key);
SageResult sage_axis_bind_gamepad_buttons(SageActionMap* map,
                                          SageAxisId axis,
                                          SageGamepadButton negative_button,
                                          SageGamepadButton positive_button);
SageResult sage_axis_bind_gamepad_axis(SageActionMap* map,
                                       SageAxisId axis,
                                       SageGamepadAxis gamepad_axis,
                                       float deadzone,
                                       float scale);

void sage_action_map_update(SageActionMap* map, const SageInput* input);
int sage_action_down(const SageActionMap* map, SageActionId action);
int sage_action_pressed(const SageActionMap* map, SageActionId action);
int sage_action_released(const SageActionMap* map, SageActionId action);
float sage_axis_value(const SageActionMap* map, SageAxisId axis);

/* =========================================================================
 * Platform HAL VTable (window/view, timing, audio stream, GPU proc hooks)
 * =========================================================================*/
typedef enum SageVsyncMode {
    SAGE_VSYNC_ADAPTIVE = -1,
    SAGE_VSYNC_OFF = 0,
    SAGE_VSYNC_ON = 1
} SageVsyncMode;

const char* sage_vsync_mode_string(SageVsyncMode mode);

typedef struct SageRectF {
    float x;
    float y;
    float w;
    float h;
} SageRectF;

typedef void (*SageProcAddress)(void);

typedef struct SagePlatform SagePlatform;

typedef struct SagePlatformOps {
    const char* name;

    SageResult (*poll_events)(void* backend, SageInput* input, int* out_quit, int* out_resized);
    void (*output_size)(void* backend,
                        int32_t* out_width_px,
                        int32_t* out_height_px,
                        float* out_display_scale);
    SageVsyncMode (*set_vsync)(void* backend, SageVsyncMode requested);
    SageVsyncMode (*get_vsync)(void* backend);

    /*
     * Presents a top-down RGBA8 buffer into dst_viewport (or full output if
     * NULL) and optionally draws debug overlay text lines. Matches both SDL3
     * streaming presentation and KUMO's top-down View VMO / NativeExchange lane.
     */
    SageResult (*present_rgba8)(void* backend,
                                const uint8_t* pixels,
                                int32_t width,
                                int32_t height,
                                int32_t stride_bytes,
                                const SageRectF* dst_viewport,
                                const char* const* overlay_lines,
                                uint32_t overlay_line_count);

    /* Monotonic clock in nanoseconds. */
    uint64_t (*time_ns)(void* backend);

    /* Optional audio stream output bound to a SageAudioMixer. */
    SageResult (*audio_attach)(void* backend, SageAudioMixer* mixer);
    void (*audio_detach)(void* backend);
    SageResult (*audio_lock)(void* backend);
    SageResult (*audio_unlock)(void* backend);

    /*
     * Optional GPU proc-loader & presentation seams for M2 (Vulkan 1.2 +
     * GL/GLES). All hooks are opaque so no Vulkan/GL/SDL headers leak here.
     */
    SageProcAddress (*get_vk_proc_addr)(void* backend, void* vk_instance, const char* name);
    const char* const* (*get_vk_instance_extensions)(void* backend, uint32_t* out_count);
    SageResult (*create_vk_surface)(void* backend, void* vk_instance, uint64_t* out_surface);
    void (*destroy_vk_surface)(void* backend, void* vk_instance, uint64_t surface);
    SageProcAddress (*get_gl_proc_addr)(void* backend, const char* name);
    SageResult (*gl_make_current)(void* backend);
    SageResult (*gl_swap_buffers)(void* backend);

    void (*destroy)(void* backend);
} SagePlatformOps;

SagePlatform* sage_platform_create(const SagePlatformOps* ops,
                                   void* backend,
                                   const SageAllocator* allocator);
void sage_platform_destroy(SagePlatform* platform);
const char* sage_platform_name(const SagePlatform* platform);
void* sage_platform_backend(const SagePlatform* platform);

SageResult sage_platform_poll_events(SagePlatform* platform,
                                     SageInput* input,
                                     int* out_quit,
                                     int* out_resized);
void sage_platform_output_size(SagePlatform* platform,
                               int32_t* out_width_px,
                               int32_t* out_height_px,
                               float* out_display_scale);
SageVsyncMode sage_platform_set_vsync(SagePlatform* platform, SageVsyncMode requested);
SageVsyncMode sage_platform_get_vsync(SagePlatform* platform);
SageResult sage_platform_present_rgba8(SagePlatform* platform,
                                       const uint8_t* pixels,
                                       int32_t width,
                                       int32_t height,
                                       int32_t stride_bytes,
                                       const SageRectF* dst_viewport,
                                       const char* const* overlay_lines,
                                       uint32_t overlay_line_count);
uint64_t sage_platform_time_ns(SagePlatform* platform);

SageResult sage_platform_audio_attach(SagePlatform* platform, SageAudioMixer* mixer);
void sage_platform_audio_detach(SagePlatform* platform);
SageResult sage_platform_audio_lock(SagePlatform* platform);
SageResult sage_platform_audio_unlock(SagePlatform* platform);

SageProcAddress sage_platform_get_vk_proc_addr(SagePlatform* platform,
                                               void* vk_instance,
                                               const char* name);
SageProcAddress sage_platform_get_gl_proc_addr(SagePlatform* platform, const char* name);

/* Populates SageGpuHostHooks pointing at `platform` for sage_gpu_device_create(). */
void sage_platform_fill_gpu_hooks(SagePlatform* platform, SageGpuHostHooks* out_hooks);

/*
 * Built-in headless platform backend for unit tests, CI golden-image checks,
 * and bring-up before a display server is available.
 */
typedef struct SageHeadlessConfig {
    int32_t width_px;
    int32_t height_px;
    uint64_t step_ns; /* Time advanced per poll_events call; 0 selects 16,666,667 ns. */
} SageHeadlessConfig;

SagePlatform* sage_platform_headless_create(const SageHeadlessConfig* config,
                                            const SageAllocator* allocator);
/* Mutable input state injected before the next poll_events() in headless tests. */
SageInput* sage_platform_headless_input(SagePlatform* headless_platform);
void sage_platform_headless_request_quit(SagePlatform* headless_platform);
/* Borrowed pointer to the most recently presented RGBA8 framebuffer. */
const uint8_t* sage_platform_headless_framebuffer(const SagePlatform* headless_platform,
                                                  int32_t* out_width,
                                                  int32_t* out_height);

/* =========================================================================
 * Deterministic Engine Run Loop (sage_app)
 * =========================================================================*/
typedef struct SageApp SageApp;

typedef SageResult (*SageAppInitFn)(SageApp* app, void* user_data);
typedef void (*SageAppFrameFn)(SageApp* app, float delta_seconds, void* user_data);
typedef void (*SageAppShutdownFn)(SageApp* app, void* user_data);
typedef SageResult (*SageAppGpuRenderFn)(SageApp* app,
                                         SageGpuDevice* gpu,
                                         int32_t width,
                                         int32_t height,
                                         float time_seconds,
                                         void* user_data);

typedef struct SageAppConfig {
    const char* title;
    int32_t width;
    int32_t height;
    float aspect_ratio;   /* 0 selects 16/9. */
    float render_scale;   /* 0 selects 1.0; clamped to [0.1, 2.0]. */
    SageVsyncMode vsync;
    int32_t show_stats;
    int32_t enable_default_hotkeys; /* Escape=quit, V=vsync, I=interp, F3=stats. */
    uint32_t job_workers; /* UINT32_MAX selects sage_jobs_recommended_workers(); 0 = inline. */
    double bench_seconds; /* > 0 exits automatically and prints timing summary. */

    /* M2 portable GPU backend selection (defaults to Ink when zero-initialized). */
    SageGpuBackend gpu_backend;
    SageGpuPresentMode gpu_present_mode;
    int32_t enable_gpu;
    uint64_t gpu_memory_budget_bytes; /* 0 selects SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES (128 MiB). */

    SageWorldConfig ecs;
    SagePhysicsConfig physics;
    int32_t enable_physics;
    SageAudioConfig audio;
    int32_t enable_audio;
} SageAppConfig;

SageAppConfig sage_app_config_default(void);

/*
 * Creates an engine instance over a caller-provided SagePlatform (such as
 * sage_platform_sdl3_create() or sage_platform_headless_create()). Takes
 * ownership of `platform` on success and destroys it in sage_app_destroy().
 */
SageApp* sage_app_create(SagePlatform* platform,
                         const SageAppConfig* config,
                         const SageAllocator* allocator);
void sage_app_destroy(SageApp* app);

SageWorld* sage_app_world(SageApp* app);
SagePhysicsWorld* sage_app_physics(SageApp* app);
SageAudioMixer* sage_app_audio(SageApp* app);
SageRenderer* sage_app_renderer(SageApp* app);
SageGpuDevice* sage_app_gpu(SageApp* app);
void sage_app_set_gpu_render(SageApp* app, SageAppGpuRenderFn on_render, void* user_data);
int sage_app_interpolation_enabled(const SageApp* app);
SageJobPool* sage_app_jobs(SageApp* app);
SageProfiler* sage_app_profiler(SageApp* app);
SagePlatform* sage_app_platform(SageApp* app);
const SageInput* sage_app_input(const SageApp* app);
SageActionMap* sage_app_actions(SageApp* app);
SageVfs* sage_app_vfs(SageApp* app);
void sage_app_set_vfs(SageApp* app, SageVfs* vfs);
void sage_app_request_quit(SageApp* app);

/* Executes one deterministic frame tick (events -> ECS -> contacts/audio -> render -> present). */
SageResult sage_app_step(SageApp* app, SageAppFrameFn on_frame, void* user_data, int* out_running);

/* =========================================================================
 * S5 play-in-editor host controls: while paused, sage_app_step() keeps
 * polling input and rendering/presenting (live camera orbits, gizmos and
 * inspector edits stay responsive) but does not advance simulation_tick.
 * sage_app_single_step() requests exactly one fixed tick on the next step.
 * =========================================================================*/
void sage_app_set_paused(SageApp* app, int32_t paused);
int32_t sage_app_is_paused(const SageApp* app);
void sage_app_single_step(SageApp* app);

/* Runs init (optional), loops sage_app_step until quit or bench completion, then runs shutdown. */
SageResult sage_app_run(SageApp* app,
                        SageAppInitFn on_init,
                        SageAppFrameFn on_frame,
                        SageAppShutdownFn on_shutdown,
                        void* user_data);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PLATFORM_H */
