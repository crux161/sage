#include "sage/sage_trace.h"
#include "sage/sage_platform.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define SAGE_CONTACT_BATCH_CAPACITY 64
#define SAGE_OVERLAY_LINES 4u

typedef struct AppViewport {
    int32_t output_w;
    int32_t output_h;
    float display_scale;
    SageRectF dst;
    int32_t target_w;
    int32_t target_h;
} AppViewport;

typedef struct AppFrameStats {
    double frame_ms;
    double render_ms;
    double present_ms;
    double steps;
    double accumulated_seconds;
    uint32_t accumulated_frames;
    char lines[SAGE_OVERLAY_LINES][96];
} AppFrameStats;

struct SageApp {
    SageAllocator allocator;
    SageAppConfig config;
    SagePlatform* platform;
    SageVfs* vfs;

    SageJobPool* jobs;
    SageProfiler* profiler;
    SageTrace *trace;
    SageWorld* world;
    SagePhysicsWorld* physics;
    SageAudioMixer* audio;
    int audio_attached;
    SageRenderer* renderer;
    SageGpuDevice* gpu;
    SageAppGpuRenderFn on_gpu_render;
    void* gpu_render_user_data;

    SageInput input;
    SageActionMap* actions;

    AppViewport viewport;
    uint8_t* pixels;
    size_t pixels_capacity;
    SageContactEvent* contact_scratch;

    uint64_t previous_time_ns;
    int has_previous_time;
    double elapsed_seconds;
    int show_stats;
    int interpolate;
    int quit_requested;
    AppFrameStats stats;

    /* S5 play-in-editor: paused frames keep polling/rendering/presenting but
     * do not advance simulation_tick; single_step drives exactly one tick. */
    int paused;
    int single_step_pending;
};

static AppViewport compute_app_viewport(int32_t output_w,
                                        int32_t output_h,
                                        float display_scale,
                                        float aspect_ratio,
                                        float render_scale) {
    AppViewport vp;
    float w;
    float h;
    int32_t tw;
    int32_t th;

    memset(&vp, 0, sizeof(vp));
    vp.output_w = output_w > 1 ? output_w : 1;
    vp.output_h = output_h > 1 ? output_h : 1;
    vp.display_scale = (display_scale >= 1.0f) ? display_scale : 1.0f;

    w = (float)vp.output_w;
    h = w / aspect_ratio;
    if (h > (float)vp.output_h) {
        h = (float)vp.output_h;
        w = h * aspect_ratio;
    }
    vp.dst.w = floorf(w);
    vp.dst.h = floorf(h);
    vp.dst.x = floorf(0.5f * ((float)vp.output_w - vp.dst.w));
    vp.dst.y = floorf(0.5f * ((float)vp.output_h - vp.dst.h));

    tw = (int32_t)(vp.dst.w * render_scale + 0.5f);
    th = (int32_t)(vp.dst.h * render_scale + 0.5f);
    vp.target_w = tw >= 16 ? tw : 16;
    vp.target_h = th >= 9 ? th : 9;
    return vp;
}

static SageResult ensure_pixel_buffer(SageApp* app, int32_t width, int32_t height) {
    size_t needed;
    uint8_t* next;
    if (width <= 0 || height <= 0) return SAGE_ERR_ARGUMENT;
    if ((size_t)width > ((size_t)-1) / 4u ||
        (size_t)height > ((size_t)-1) / ((size_t)width * 4u)) {
        return SAGE_ERR_LIMIT;
    }
    needed = (size_t)width * (size_t)height * 4u;
    if (needed <= app->pixels_capacity && app->pixels) return SAGE_OK;

    next = (uint8_t*)sage_realloc(&app->allocator, app->pixels, needed);
    if (!next) return SAGE_ERR_NOMEM;
    memset(next, 0, needed);
    app->pixels = next;
    app->pixels_capacity = needed;
    return SAGE_OK;
}

SageAppConfig sage_app_config_default(void) {
    SageAppConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.title = "SAGE";
    cfg.width = 960;
    cfg.height = 540;
    cfg.aspect_ratio = 16.0f / 9.0f;
    cfg.render_scale = 1.0f;
    cfg.vsync = SAGE_VSYNC_ON;
    cfg.show_stats = 1;
    cfg.enable_default_hotkeys = 1;
    cfg.job_workers = UINT32_MAX;
    cfg.bench_seconds = 0.0;
    cfg.ecs = sage_ecs_config_default();
    cfg.physics = sage_phys_config_default();
    cfg.enable_physics = 1;
    cfg.audio = sage_audio_config_default();
    cfg.enable_audio = 1;
    return cfg;
}

SageApp* sage_app_create(SagePlatform* platform,
                         const SageAppConfig* input_config,
                         const SageAllocator* allocator) {
    SageAppConfig cfg = input_config ? *input_config : sage_app_config_default();
    SageApp* app;
    SageJobPoolConfig job_cfg;
    SageRendererConfig renderer_cfg;
    int32_t out_w = 0;
    int32_t out_h = 0;
    float out_scale = 1.0f;

    if (!platform) return NULL;
    if (cfg.width <= 0) cfg.width = 960;
    if (cfg.height <= 0) cfg.height = 540;
    if (!(cfg.aspect_ratio > 0.0f) || !isfinite(cfg.aspect_ratio))
        cfg.aspect_ratio = 16.0f / 9.0f;
    if (cfg.render_scale == 0.0f) cfg.render_scale = 1.0f;
    if (!(cfg.render_scale >= 0.1f && cfg.render_scale <= 2.0f)) return NULL;

    app = (SageApp*)sage_calloc(allocator, 1u, sizeof(*app));
    if (!app) return NULL;
    app->allocator = allocator ? *allocator : sage_allocator_default();
    if (!app->allocator.alloc || !app->allocator.realloc || !app->allocator.free)
        app->allocator = sage_allocator_default();
    app->config = cfg;
    app->platform = platform;
    app->show_stats = cfg.show_stats ? 1 : 0;
    app->interpolate = 1;

    job_cfg.worker_count = (cfg.job_workers == UINT32_MAX)
                               ? sage_jobs_recommended_workers()
                               : cfg.job_workers;
    app->jobs = sage_jobs_create(&job_cfg);
    app->profiler = sage_profiler_create(4096u);
    app->actions = sage_action_map_create(&app->allocator);
    app->world = sage_ecs_world_create(&cfg.ecs);
    app->contact_scratch = (SageContactEvent*)sage_calloc(
        &app->allocator, SAGE_CONTACT_BATCH_CAPACITY, sizeof(SageContactEvent));
    if (!app->jobs || !app->profiler || !app->actions || !app->world ||
        !app->contact_scratch) {
        app->platform = NULL; /* Caller keeps ownership when create fails. */
        sage_app_destroy(app);
        return NULL;
    }

    sage_platform_output_size(platform, &out_w, &out_h, &out_scale);
    app->viewport = compute_app_viewport(out_w, out_h, out_scale,
                                         cfg.aspect_ratio, cfg.render_scale);
    if (ensure_pixel_buffer(app, app->viewport.target_w, app->viewport.target_h) != SAGE_OK) {
        app->platform = NULL;
        sage_app_destroy(app);
        return NULL;
    }

    renderer_cfg = sage_renderer_config_default();
    renderer_cfg.width = app->viewport.target_w;
    renderer_cfg.height = app->viewport.target_h;
    renderer_cfg.interpolate = 1;
    renderer_cfg.job_pool = (sage_jobs_worker_count(app->jobs) > 0u) ? app->jobs : NULL;
    app->renderer = sage_renderer_create(&renderer_cfg);
    if (!app->renderer) {
        app->platform = NULL;
        sage_app_destroy(app);
        return NULL;
    }

    if (cfg.enable_gpu) {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = cfg.gpu_backend;
        gcfg.present_mode = cfg.gpu_present_mode;
        gcfg.surface_width = out_w > 0 ? out_w : cfg.width;
        gcfg.surface_height = out_h > 0 ? out_h : cfg.height;
        gcfg.vsync = (cfg.vsync != SAGE_VSYNC_OFF) ? 1 : 0;
        gcfg.memory_budget_bytes = cfg.gpu_memory_budget_bytes;
        gcfg.job_pool = (sage_jobs_worker_count(app->jobs) > 0u) ? app->jobs : NULL;
        sage_platform_fill_gpu_hooks(platform, &gcfg.host);
        app->gpu = sage_gpu_device_create(&gcfg);
        if (!app->gpu) {
            app->platform = NULL;
            sage_app_destroy(app);
            return NULL;
        }
    }

    if (cfg.enable_physics) {
        app->physics = sage_phys_world_create(&cfg.physics);
        if (!app->physics || sage_phys_world_bind(app->physics, app->world) != SAGE_OK) {
            app->platform = NULL;
            sage_app_destroy(app);
            return NULL;
        }
    }

    if (cfg.enable_audio) {
        app->audio = sage_audio_mixer_create(&cfg.audio);
        if (!app->audio) {
            app->platform = NULL;
            sage_app_destroy(app);
            return NULL;
        }
        if (sage_platform_audio_attach(platform, app->audio) == SAGE_OK) {
            app->audio_attached = 1;
        } else {
            sage_log(SAGE_LOG_WARN, "audio",
                     "Audio output unavailable on this host; running without sound.");
        }
    }

    sage_platform_set_vsync(platform, cfg.vsync);
    return app;
}

void sage_app_destroy(SageApp* app) {
    SageAllocator alloc;
    if (!app) return;
    alloc = app->allocator;

    if (app->platform && app->audio_attached) {
        sage_platform_audio_detach(app->platform);
        app->audio_attached = 0;
    }
    if (app->audio) sage_audio_mixer_destroy(app->audio);
    if (app->physics) sage_phys_world_destroy(app->physics);
    if (app->gpu) sage_gpu_device_destroy(app->gpu);
    if (app->renderer) sage_renderer_destroy(app->renderer);
    if (app->world) sage_ecs_world_destroy(app->world);
    if (app->actions) sage_action_map_destroy(app->actions);
    if (app->profiler) sage_profiler_destroy(app->profiler);
    if (app->jobs) sage_jobs_destroy(app->jobs);
    if (app->vfs) sage_vfs_destroy(app->vfs);
    if (app->platform) sage_platform_destroy(app->platform);

    sage_free(&alloc, app->pixels);
    sage_free(&alloc, app->contact_scratch);
    sage_free(&alloc, app);
}

SageWorld* sage_app_world(SageApp* app) { return app ? app->world : NULL; }
SagePhysicsWorld* sage_app_physics(SageApp* app) { return app ? app->physics : NULL; }
SageAudioMixer* sage_app_audio(SageApp* app) { return app ? app->audio : NULL; }
SageRenderer* sage_app_renderer(SageApp* app) { return app ? app->renderer : NULL; }
SageGpuDevice* sage_app_gpu(SageApp* app) { return app ? app->gpu : NULL; }
void sage_app_set_gpu_render(SageApp* app, SageAppGpuRenderFn on_render, void* user_data) {
    if (!app) return;
    app->on_gpu_render = on_render;
    app->gpu_render_user_data = user_data;
}
int sage_app_interpolation_enabled(const SageApp* app) { return app ? app->interpolate : 0; }
SageJobPool* sage_app_jobs(SageApp* app) { return app ? app->jobs : NULL; }
SageProfiler* sage_app_profiler(SageApp* app) { return app ? app->profiler : NULL; }
SagePlatform* sage_app_platform(SageApp* app) { return app ? app->platform : NULL; }
const SageInput* sage_app_input(const SageApp* app) { return app ? &app->input : NULL; }
SageActionMap* sage_app_actions(SageApp* app) { return app ? app->actions : NULL; }
SageVfs* sage_app_vfs(SageApp* app) { return app ? app->vfs : NULL; }

void sage_app_set_vfs(SageApp* app, SageVfs* vfs) {
    if (!app) return;
    if (app->vfs && app->vfs != vfs) sage_vfs_destroy(app->vfs);
    app->vfs = vfs;
    sage_vfs_set_trace(vfs,app->trace);
}

void sage_app_request_quit(SageApp* app) {
    if (app) app->quit_requested = 1;
}

static void update_stats_lines(SageApp* app, double fps) {
    SageVsyncMode vsync = sage_platform_get_vsync(app->platform);
    snprintf(app->stats.lines[0], sizeof(app->stats.lines[0]),
             "%5.1f fps  frame %5.2f ms", fps, app->stats.frame_ms);
    if (app->gpu && app->on_gpu_render) {
        SageGpuInfo gi;
        sage_gpu_device_info(app->gpu, &gi);
        snprintf(app->stats.lines[1], sizeof(app->stats.lines[1]),
                 "%s %5.3f ms @ %dx%d (%s)",
                 sage_gpu_backend_name(gi.backend),
                 gi.last_gpu_time_ms,
                 (int)app->viewport.output_w,
                 (int)app->viewport.output_h,
                 gi.device_name);
    } else {
        snprintf(app->stats.lines[1], sizeof(app->stats.lines[1]),
                 "ink %5.2f ms @ %dx%d (%u workers)  present %5.2f ms",
                 app->stats.render_ms,
                 (int)app->viewport.target_w,
                 (int)app->viewport.target_h,
                 (unsigned)sage_jobs_worker_count(app->jobs),
                 app->stats.present_ms);
    }
    snprintf(app->stats.lines[2], sizeof(app->stats.lines[2]),
             "sim %4.2f steps/frame @ %.0f Hz  alpha %.2f",
             app->stats.steps,
             1.0 / (double)sage_ecs_fixed_step(app->world),
             (double)sage_ecs_interpolation(app->world));
    snprintf(app->stats.lines[3], sizeof(app->stats.lines[3]),
             "vsync %s [V]  interp %s [I]  stats [F3]",
             sage_vsync_mode_string(vsync),
             app->interpolate ? "on" : "off");
}

void sage_app_set_paused(SageApp* app, int32_t paused) {
    if (!app) return;
    app->paused = paused ? 1 : 0;
    if (!app->paused) app->single_step_pending = 0;
}

int32_t sage_app_is_paused(const SageApp* app) {
    return app ? app->paused : 0;
}

void sage_app_single_step(SageApp* app) {
    if (app && app->paused) app->single_step_pending = 1;
}

static SageResult app_step_impl(SageApp* app,
                         SageAppFrameFn on_frame,
                         void* user_data,
                         int* out_running) {
    int quit = 0;
    int resized = 0;
    int simulated = 0;
    uint64_t frame_begin_ns;
    uint64_t t0;
    uint64_t t1;
    uint64_t render_begin_ns;
    uint64_t present_begin_ns;
    uint64_t frame_end_ns;
    float raw_delta_seconds = 0.0f;
    SageResult result;

    if (out_running) *out_running = 0;
    if (!app) return SAGE_ERR_ARGUMENT;
    if (app->quit_requested) return SAGE_OK;

    frame_begin_ns = sage_platform_time_ns(app->platform);
    sage_profiler_set_frame(app->profiler, sage_ecs_frame_index(app->world) + 1u);

    sage_input_begin_frame(&app->input);
    result = sage_platform_poll_events(app->platform, &app->input, &quit, &resized);
    if (result != SAGE_OK) return result;
    t1 = sage_platform_time_ns(app->platform);
    sage_profiler_record(app->profiler, "poll_events", frame_begin_ns, t1, 0u);

    if (quit || app->quit_requested) {
        app->quit_requested = 1;
        return SAGE_OK;
    }

    if (app->config.enable_default_hotkeys) {
        if (sage_input_key_pressed(&app->input, SAGE_KEY_ESCAPE)) {
            app->quit_requested = 1;
            return SAGE_OK;
        }
        if (sage_input_key_pressed(&app->input, SAGE_KEY_V)) {
            SageVsyncMode cur = sage_platform_get_vsync(app->platform);
            SageVsyncMode next = (cur == SAGE_VSYNC_OFF) ? SAGE_VSYNC_ON : SAGE_VSYNC_OFF;
            SageVsyncMode applied = sage_platform_set_vsync(app->platform, next);
            if (app->gpu) {
                sage_gpu_swapchain_resize(app->gpu,
                                          app->viewport.output_w,
                                          app->viewport.output_h,
                                          applied != SAGE_VSYNC_OFF ? 1 : 0);
            }
            printf("V-Sync: %s\n", sage_vsync_mode_string(applied));
        }
        if (sage_input_key_pressed(&app->input, SAGE_KEY_I)) {
            app->interpolate = !app->interpolate;
            sage_renderer_set_interpolation(app->renderer, app->interpolate);
            printf("Interpolation: %s\n", app->interpolate ? "on" : "off");
        }
        if (sage_input_key_pressed(&app->input, SAGE_KEY_F3)) {
            app->show_stats = !app->show_stats;
        }
    }

    sage_action_map_update(app->actions, &app->input);

    if (resized) {
        int32_t out_w = 0;
        int32_t out_h = 0;
        float out_scale = 1.0f;
        AppViewport next_vp;
        sage_platform_output_size(app->platform, &out_w, &out_h, &out_scale);
        next_vp = compute_app_viewport(out_w, out_h, out_scale,
                                       app->config.aspect_ratio,
                                       app->config.render_scale);
        if (next_vp.target_w != app->viewport.target_w ||
            next_vp.target_h != app->viewport.target_h) {
            result = ensure_pixel_buffer(app, next_vp.target_w, next_vp.target_h);
            if (result != SAGE_OK) return result;
            result = sage_renderer_resize(app->renderer, next_vp.target_w, next_vp.target_h);
            if (result != SAGE_OK) return result;
        }
        if (app->gpu) {
            result = sage_gpu_swapchain_resize(app->gpu,
                                               next_vp.output_w,
                                               next_vp.output_h,
                                               sage_platform_get_vsync(app->platform) != SAGE_VSYNC_OFF ? 1 : 0);
            if (result != SAGE_OK) return result;
        }
        app->viewport = next_vp;
    }

    t0 = sage_platform_time_ns(app->platform);
    if (app->has_previous_time && t0 >= app->previous_time_ns) {
        raw_delta_seconds = (float)((double)(t0 - app->previous_time_ns) / 1000000000.0);
    } else {
        app->has_previous_time = 1;
    }
    app->previous_time_ns = t0;

    if (on_frame) {
        on_frame(app, raw_delta_seconds, user_data);
        if (app->quit_requested) return SAGE_OK;
    }

    t0 = sage_platform_time_ns(app->platform);
    if (!app->paused || app->single_step_pending) {
        /* Single-step drives exactly one fixed tick regardless of wall time. */
        float sim_delta = app->single_step_pending
                              ? sage_ecs_fixed_step(app->world)
                              : raw_delta_seconds;
        app->single_step_pending = 0;
        result = sage_ecs_advance(app->world, sim_delta);
        simulated = 1;
    } else {
        result = SAGE_OK;
    }
    t1 = sage_platform_time_ns(app->platform);
    sage_profiler_record(app->profiler, "ecs_advance", t0, t1, 0u);
    if (result != SAGE_OK) return result;
    if (app->physics && sage_phys_last_error(app->physics) != SAGE_OK)
        return sage_phys_last_error(app->physics);

    if (simulated)
        app->elapsed_seconds += (double)sage_ecs_last_frame_delta(app->world);

    if (app->physics && simulated) {
        int32_t contact_count;
        t0 = sage_platform_time_ns(app->platform);
        while ((contact_count = sage_phys_contacts_poll(
                    app->physics, app->contact_scratch, SAGE_CONTACT_BATCH_CAPACITY)) > 0) {
            int32_t i;
            if (!app->audio || !app->audio_attached) continue;
            result = sage_platform_audio_lock(app->platform);
            if (result != SAGE_OK) return result;
            for (i = 0; i < contact_count; ++i) {
                SageResult ar = sage_audio_contact_consume(app->audio, &app->contact_scratch[i]);
                if (ar != SAGE_OK && ar != SAGE_ERR_NOT_FOUND && ar != SAGE_ERR_LIMIT) {
                    sage_platform_audio_unlock(app->platform);
                    return ar;
                }
            }
            result = sage_platform_audio_unlock(app->platform);
            if (result != SAGE_OK) return result;
        }
        t1 = sage_platform_time_ns(app->platform);
        sage_profiler_record(app->profiler, "audio_contacts", t0, t1, 0u);
    }

    render_begin_ns = sage_platform_time_ns(app->platform);
    if (app->gpu && app->on_gpu_render) {
        result = app->on_gpu_render(app, app->gpu,
                                    app->viewport.output_w,
                                    app->viewport.output_h,
                                    (float)app->elapsed_seconds,
                                    app->gpu_render_user_data);
        present_begin_ns = sage_platform_time_ns(app->platform);
        sage_profiler_record(app->profiler, "gpu_render_present", render_begin_ns, present_begin_ns, 0u);
        if (result != SAGE_OK) return result;
    } else {
        result = sage_renderer_render(app->renderer,
                                      app->world,
                                      app->pixels,
                                      app->viewport.target_w * 4,
                                      (float)app->elapsed_seconds);
        present_begin_ns = sage_platform_time_ns(app->platform);
        sage_profiler_record(app->profiler, "render", render_begin_ns, present_begin_ns, 0u);
        if (result != SAGE_OK) return result;

        {
            const char* overlay_ptrs[SAGE_OVERLAY_LINES];
            uint32_t overlay_count = 0u;
            if (app->show_stats && app->stats.lines[0][0] != '\0') {
                uint32_t k;
                for (k = 0u; k < SAGE_OVERLAY_LINES; ++k) overlay_ptrs[k] = app->stats.lines[k];
                overlay_count = SAGE_OVERLAY_LINES;
            }
            result = sage_platform_present_rgba8(app->platform,
                                                 app->pixels,
                                                 app->viewport.target_w,
                                                 app->viewport.target_h,
                                                 app->viewport.target_w * 4,
                                                 &app->viewport.dst,
                                                 overlay_ptrs,
                                                 overlay_count);
        }
        if (result != SAGE_OK) return result;
    }
    frame_end_ns = sage_platform_time_ns(app->platform);
    sage_profiler_record(app->profiler, "present", present_begin_ns, frame_end_ns, 0u);
    sage_profiler_record(app->profiler, "frame", frame_begin_ns, frame_end_ns, 0u);

    {
        const double k = 0.1;
        double frame_ms = 1000.0 * (double)raw_delta_seconds;
        double render_ms = (double)(present_begin_ns - render_begin_ns) / 1000000.0;
        double present_ms = (double)(frame_end_ns - present_begin_ns) / 1000000.0;
        uint32_t steps = sage_ecs_last_fixed_steps(app->world);

        app->stats.frame_ms += k * (frame_ms - app->stats.frame_ms);
        app->stats.render_ms += k * (render_ms - app->stats.render_ms);
        app->stats.present_ms += k * (present_ms - app->stats.present_ms);
        app->stats.steps += k * ((double)steps - app->stats.steps);
        app->stats.accumulated_seconds += (double)raw_delta_seconds;
        app->stats.accumulated_frames++;

        if (app->stats.accumulated_seconds >= 0.5) {
            double fps = (double)app->stats.accumulated_frames /
                         app->stats.accumulated_seconds;
            update_stats_lines(app, fps);
            app->stats.accumulated_seconds = 0.0;
            app->stats.accumulated_frames = 0u;

            if (app->config.bench_seconds > 0.0 &&
                app->elapsed_seconds >= app->config.bench_seconds) {
                uint32_t line_idx;
                for (line_idx = 0u; line_idx < SAGE_OVERLAY_LINES; ++line_idx) {
                    printf("%s\n", app->stats.lines[line_idx]);
                }
                app->quit_requested = 1;
                return SAGE_OK;
            }
        }
    }

    if (out_running) *out_running = 1;
    return SAGE_OK;
}

SageResult sage_app_run(SageApp* app,
                        SageAppInitFn on_init,
                        SageAppFrameFn on_frame,
                        SageAppShutdownFn on_shutdown,
                        void* user_data) {
    SageResult result = SAGE_OK;
    int running = 1;

    if (!app) return SAGE_ERR_ARGUMENT;
    if (on_init) {
        result = on_init(app, user_data);
        if (result != SAGE_OK) return result;
    }

    while (running && !app->quit_requested) {
        result = sage_app_step(app, on_frame, user_data, &running);
        if (result != SAGE_OK) break;
    }

    if (on_shutdown) on_shutdown(app, user_data);
    return result;
}

SageResult sage_app_set_trace(SageApp *app,SageTrace *trace) {
    SageResult result;
    if(!app)return SAGE_ERR_ARGUMENT;
    result=sage_jobs_set_trace(app->jobs,trace); if(result!=SAGE_OK)return result;
    if(app->gpu) { result=sage_gpu_set_trace(app->gpu,trace); if(result!=SAGE_OK) { sage_jobs_set_trace(app->jobs,app->trace); return result; } }
    app->trace=trace; sage_profiler_set_trace(app->profiler,trace); sage_vfs_set_trace(app->vfs,trace); return SAGE_OK;
}
SageResult sage_app_step(SageApp *app,SageAppFrameFn callback,void *data,int *running) {
    SageTraceScope scope;
    if(app)sage_trace_set_frame(app->trace,sage_ecs_frame_index(app->world)+1);
    scope=sage_trace_begin(app?app->trace:NULL,SAGE_TRACE_CPU,"app.frame",0);
    SageResult result=app_step_impl(app,callback,data,running);
    (void)sage_trace_end(&scope,result); return result;
}
