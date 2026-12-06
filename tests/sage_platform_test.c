/* Unit tests for sage_platform, sage_jobs, sage_profile, tile parity, and headless sage_app. */
#include "sage/sage_platform.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #condition);                                           \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static int nearf(float a, float b) {
    return fabsf(a - b) < 1e-4f;
}

typedef struct TrackedHeap {
    int32_t live_blocks;
    uint32_t total_allocs;
} TrackedHeap;

static void* tracked_alloc(size_t size, void* user_data) {
    TrackedHeap* heap = (TrackedHeap*)user_data;
    void* ptr = malloc(size ? size : 1u);
    if (ptr) {
        heap->live_blocks++;
        heap->total_allocs++;
    }
    return ptr;
}

static void* tracked_realloc(void* ptr, size_t size, void* user_data) {
    TrackedHeap* heap = (TrackedHeap*)user_data;
    void* next;
    if (size == 0u) {
        if (ptr) {
            free(ptr);
            heap->live_blocks--;
        }
        return NULL;
    }
    next = realloc(ptr, size);
    if (next && !ptr) {
        heap->live_blocks++;
        heap->total_allocs++;
    }
    return next;
}

static void tracked_free(void* ptr, void* user_data) {
    TrackedHeap* heap = (TrackedHeap*)user_data;
    if (!ptr) return;
    free(ptr);
    heap->live_blocks--;
}

static SageAllocator make_tracked_allocator(TrackedHeap* heap) {
    SageAllocator alloc;
    alloc.alloc = tracked_alloc;
    alloc.realloc = tracked_realloc;
    alloc.free = tracked_free;
    alloc.user_data = heap;
    return alloc;
}

static void test_vfs_memory_and_stdio(const char* source_root) {
    TrackedHeap heap = {0, 0};
    SageAllocator alloc = make_tracked_allocator(&heap);
    SageVfs* mem_vfs = sage_vfs_memory_create(&alloc);
    static const char kPayload[] = "SAGE-VMO-BLOB-0123456789";
    size_t size = 0u;
    size_t got = 0u;
    char slice[8] = {0};
    uint8_t* all = NULL;

    CHECK(mem_vfs != NULL);
    CHECK(sage_vfs_memory_mount(mem_vfs, "/packs/test.bin", kPayload, sizeof(kPayload) - 1u) ==
          SAGE_OK);
    CHECK(sage_vfs_memory_mount(mem_vfs, "../escape.bin", kPayload, 4u) == SAGE_ERR_ARGUMENT);

    CHECK(sage_vfs_size(mem_vfs, "packs/test.bin", &size) == SAGE_OK);
    CHECK(size == sizeof(kPayload) - 1u);
    CHECK(sage_vfs_size(mem_vfs, "packs/../test.bin", &size) == SAGE_ERR_ARGUMENT);

    CHECK(sage_vfs_read_range(mem_vfs, "/packs/test.bin", 5u, slice, 3u, &got) == SAGE_OK);
    CHECK(got == 3u && memcmp(slice, "VMO", 3u) == 0);

    CHECK(sage_vfs_read_all(mem_vfs, "packs/test.bin", &alloc, &all, &size) == SAGE_OK);
    CHECK(size == sizeof(kPayload) - 1u);
    CHECK(strcmp((const char*)all, kPayload) == 0);
    sage_free(&alloc, all);

    sage_vfs_destroy(mem_vfs);
    CHECK(heap.live_blocks == 0 && heap.total_allocs > 0u);

#ifndef SAGE_NO_STDIO_VFS
    if (source_root) {
        SageVfs* disk_vfs = sage_vfs_stdio_create(source_root, &alloc);
        CHECK(disk_vfs != NULL);
        CHECK(sage_vfs_size(disk_vfs, "README.md", &size) == SAGE_OK && size > 100u);
        CHECK(sage_vfs_size(disk_vfs, "../outside", &size) == SAGE_ERR_ARGUMENT);
        sage_vfs_destroy(disk_vfs);
        CHECK(heap.live_blocks == 0);
    }
#endif
}

static void test_action_and_axis_mapping(void) {
    TrackedHeap heap = {0, 0};
    SageAllocator alloc = make_tracked_allocator(&heap);
    SageActionMap* map = sage_action_map_create(&alloc);
    SageInput input;
    SageActionId jump = SAGE_INVALID_BINDING_ID;
    SageAxisId move_y = SAGE_INVALID_BINDING_ID;

    sage_input_reset(&input);
    CHECK(map != NULL);
    CHECK(sage_action_define(map, "jump", &jump) == SAGE_OK);
    CHECK(sage_action_find(map, "jump") == jump);
    CHECK(sage_action_bind_key(map, jump, SAGE_KEY_SPACE) == SAGE_OK);
    CHECK(sage_action_bind_gamepad(map, jump, SAGE_GAMEPAD_SOUTH) == SAGE_OK);

    CHECK(sage_axis_define(map, "move_y", &move_y) == SAGE_OK);
    CHECK(sage_axis_bind_keys(map, move_y, SAGE_KEY_S, SAGE_KEY_W) == SAGE_OK);
    CHECK(sage_axis_bind_gamepad_axis(map, move_y, SAGE_GAMEPAD_AXIS_LEFT_Y, 0.2f, 1.0f) ==
          SAGE_OK);

    /* Press SPACE: pressed & down on frame 1, down only on frame 2, released on frame 3. */
    sage_input_begin_frame(&input);
    sage_input_feed_key(&input, SAGE_KEY_SPACE, 1);
    sage_action_map_update(map, &input);
    CHECK(sage_action_down(map, jump) == 1);
    CHECK(sage_action_pressed(map, jump) == 1);
    CHECK(sage_action_released(map, jump) == 0);

    sage_input_begin_frame(&input);
    sage_action_map_update(map, &input);
    CHECK(sage_action_down(map, jump) == 1);
    CHECK(sage_action_pressed(map, jump) == 0);

    sage_input_begin_frame(&input);
    sage_input_feed_key(&input, SAGE_KEY_SPACE, 0);
    sage_action_map_update(map, &input);
    CHECK(sage_action_down(map, jump) == 0);
    CHECK(sage_action_released(map, jump) == 1);

    /* Deadzone ignores 0.15, scales 0.6 -> (0.6 - 0.2) / 0.8 = 0.5, clamps key + stick <= 1. */
    sage_input_begin_frame(&input);
    sage_input_feed_gamepad_axis(&input, SAGE_GAMEPAD_AXIS_LEFT_Y, 0.15f);
    sage_action_map_update(map, &input);
    CHECK(nearf(sage_axis_value(map, move_y), 0.0f));

    sage_input_feed_gamepad_axis(&input, SAGE_GAMEPAD_AXIS_LEFT_Y, 0.6f);
    sage_action_map_update(map, &input);
    CHECK(nearf(sage_axis_value(map, move_y), 0.5f));

    sage_input_feed_key(&input, SAGE_KEY_W, 1);
    sage_action_map_update(map, &input);
    CHECK(nearf(sage_axis_value(map, move_y), 1.0f));

    /* Live rebinding clears old bindings and binds a new key. */
    CHECK(sage_action_clear_bindings(map, jump) == SAGE_OK);
    CHECK(sage_action_bind_key(map, jump, SAGE_KEY_RETURN) == SAGE_OK);
    sage_input_begin_frame(&input);
    sage_input_feed_key(&input, SAGE_KEY_SPACE, 1);
    sage_action_map_update(map, &input);
    CHECK(sage_action_down(map, jump) == 0);
    sage_input_feed_key(&input, SAGE_KEY_RETURN, 1);
    sage_action_map_update(map, &input);
    CHECK(sage_action_down(map, jump) == 1);

    sage_action_map_destroy(map);
    CHECK(heap.live_blocks == 0);
}

typedef struct ParallelSquares {
    uint32_t* out;
} ParallelSquares;

static void compute_squares(uint32_t begin, uint32_t end, uint32_t thread_idx, void* user) {
    ParallelSquares* ps = (ParallelSquares*)user;
    uint32_t i;
    (void)thread_idx;
    for (i = begin; i < end; ++i) ps->out[i] = i * i + 3u;
}

static void parity_shader(float out_rgba[4],
                          float frag_x,
                          float frag_y,
                          float res_x,
                          float res_y,
                          float time_s,
                          const SageRenderScene* scene,
                          const void* user_data) {
    (void)user_data;
    out_rgba[0] = frag_x / res_x;
    out_rgba[1] = frag_y / res_y;
    out_rgba[2] = 0.25f + 0.1f * time_s + (scene->transform_count ? 0.1f : 0.0f);
    out_rgba[3] = 1.0f;
}

static void test_jobs_and_tile_render_parity(void) {
    const uint32_t kCount = 4097u;
    uint32_t* values = (uint32_t*)calloc(kCount, sizeof(uint32_t));
    ParallelSquares ps = {values};
    SageJobPoolConfig pool_cfg = {4u};
    SageJobPool* pool = sage_jobs_create(&pool_cfg);
    uint32_t i;

    CHECK(values != NULL && pool != NULL);
    CHECK(sage_jobs_parallel_for(pool, kCount, 17u, compute_squares, &ps) == SAGE_OK);
    for (i = 0u; i < kCount; ++i) {
        if (values[i] != i * i + 3u) {
            CHECK(values[i] == i * i + 3u);
            break;
        }
    }

    /* Non-multiple-of-32 dimensions verify partial edge tiles match Eshi Ink bit-for-bit. */
    {
        const int32_t w = 100;
        const int32_t h = 67;
        const int32_t stride = w * 4 + 16;
        uint8_t* ink_px = (uint8_t*)calloc((size_t)stride * (size_t)h, 1u);
        uint8_t* tile_px = (uint8_t*)calloc((size_t)stride * (size_t)h, 1u);
        SageWorld* world = sage_ecs_world_create(NULL);
        SageEntity e = sage_ecs_entity_create(world);
        SageTransform t;
        SageRendererConfig rcfg = sage_renderer_config_default();
        SageRenderer* r_ink;
        SageRenderer* r_tile;

        sage_transform_identity(&t);
        sage_ecs_transform_set(world, e, &t);

        rcfg.width = w;
        rcfg.height = h;
        rcfg.job_pool = NULL;
        r_ink = sage_renderer_create(&rcfg);

        rcfg.job_pool = pool;
        rcfg.tile_size = 32;
        r_tile = sage_renderer_create(&rcfg);

        CHECK(r_ink != NULL && r_tile != NULL);
        CHECK(sage_renderer_set_shader(r_ink, parity_shader, NULL) == SAGE_OK);
        CHECK(sage_renderer_set_shader(r_tile, parity_shader, NULL) == SAGE_OK);
        CHECK(sage_renderer_render(r_ink, world, ink_px, stride, 1.25f) == SAGE_OK);
        CHECK(sage_renderer_render(r_tile, world, tile_px, stride, 1.25f) == SAGE_OK);
        CHECK(memcmp(ink_px, tile_px, (size_t)stride * (size_t)h) == 0);

        sage_renderer_destroy(r_tile);
        sage_renderer_destroy(r_ink);
        sage_ecs_world_destroy(world);
        free(tile_px);
        free(ink_px);
    }

    sage_jobs_destroy(pool);
    free(values);
}

static int g_captured_logs = 0;
static void capture_log(SageLogLevel level, const char* sub, const char* msg, void* ud) {
    (void)level;
    (void)sub;
    (void)msg;
    (*(int*)ud)++;
}

static void test_profiler_and_logger(void) {
    SageProfiler* prof = sage_profiler_create(3u);
    SageProfileSample samples[3];
    char json[1024];
    size_t len;

    CHECK(prof != NULL);
    sage_profiler_set_frame(prof, 1u);
    CHECK(sage_profiler_record(prof, "a", 1000u, 2500u, 0u) == SAGE_OK);
    CHECK(sage_profiler_record(prof, "b", 3000u, 5000u, 0u) == SAGE_OK);
    CHECK(sage_profiler_record(prof, "c", 6000u, 7000u, 1u) == SAGE_OK);
    /* Fourth sample overwrites oldest ("a") in the ring buffer. */
    sage_profiler_set_frame(prof, 2u);
    CHECK(sage_profiler_record(prof, "d\"quote", 8000u, 9500u, 0u) == SAGE_OK);

    CHECK(sage_profiler_count(prof) == 3u);
    CHECK(sage_profiler_read(prof, samples, 3u) == 3u);
    CHECK(strcmp(samples[0].name, "b") == 0);
    CHECK(strcmp(samples[2].name, "d_quote") == 0);
    CHECK(samples[2].duration_ns == 1500u);

    len = sage_profiler_write_chrome_trace(prof, json, sizeof(json));
    CHECK(len > 20u && len < sizeof(json));
    CHECK(strstr(json, "\"traceEvents\":[") != NULL);
    CHECK(strstr(json, "\"name\":\"d_quote\"") != NULL);
    sage_profiler_destroy(prof);

    g_captured_logs = 0;
    sage_log_set_handler(capture_log, &g_captured_logs);
    sage_log_set_level(SAGE_LOG_WARN);
    sage_log(SAGE_LOG_INFO, "test", "filtered");
    CHECK(g_captured_logs == 0);
    sage_logf(SAGE_LOG_WARN, "test", "kept %d", 42);
    CHECK(g_captured_logs == 1);
    sage_log_set_handler(NULL, NULL);
    sage_log_set_level(SAGE_LOG_INFO);
}

static SageResult headless_init(SageApp* app, void* user_data) {
    SageEntity* out_ball = (SageEntity*)user_data;
    SageWorld* world = sage_app_world(app);
    SagePhysicsWorld* phys = sage_app_physics(app);
    SageTransform t;
    SagePhysicsBody body = {0};

    CHECK(sage_renderer_set_shader(sage_app_renderer(app), parity_shader, NULL) == SAGE_OK);
    *out_ball = sage_ecs_entity_create(world);
    sage_transform_identity(&t);
    t.position_m[1] = 5.0f;
    body.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    body.mass_kg = 1.0f;
    body.friction = 0.2f;
    body.restitution = 0.5f;
    body.dimensions_m[0] = 0.5f;
    CHECK(sage_ecs_transform_set(world, *out_ball, &t) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(world, *out_ball, &body) == SAGE_OK);
    return sage_phys_body_add(phys, *out_ball);
}

static void headless_frame(SageApp* app, float dt, void* user_data) {
    (void)dt;
    (void)user_data;
    if (sage_ecs_frame_index(sage_app_world(app)) >= 20u) {
        sage_app_request_quit(app);
    }
}

static void test_headless_app_loop(void) {
    TrackedHeap heap = {0, 0};
    SageAllocator alloc = make_tracked_allocator(&heap);
    SageHeadlessConfig hcfg = {160, 90, 16666667ull};
    SagePlatform* platform = sage_platform_headless_create(&hcfg, &alloc);
    SageAppConfig acfg = sage_app_config_default();
    SageApp* app;
    SageEntity ball = SAGE_NULL_ENTITY;
    const SageTransform* final_t;
    int32_t fb_w = 0;
    int32_t fb_h = 0;
    const uint8_t* fb;

    CHECK(platform != NULL);
    acfg.width = 160;
    acfg.height = 90;
    acfg.job_workers = 2u;
    app = sage_app_create(platform, &acfg, &alloc);
    CHECK(app != NULL);

    CHECK(sage_app_run(app, headless_init, headless_frame, NULL, &ball) == SAGE_OK);
    final_t = sage_ecs_transform_get(sage_app_world(app), ball);
    CHECK(final_t != NULL && final_t->position_m[1] < 4.5f);

    fb = sage_platform_headless_framebuffer(sage_app_platform(app), &fb_w, &fb_h);
    CHECK(fb != NULL && fb_w == 160 && fb_h == 90);
    CHECK(fb[3] == 255u);
    CHECK(sage_profiler_count(sage_app_profiler(app)) > 20u);

    sage_app_destroy(app);
    CHECK(heap.live_blocks == 0);
}

int main(int argc, char** argv) {
    const char* source_root = (argc > 1) ? argv[1] : NULL;
    test_vfs_memory_and_stdio(source_root);
    test_action_and_axis_mapping();
    test_jobs_and_tile_render_parity();
    test_profiler_and_logger();
    test_headless_app_loop();
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("sage_platform_test: all checks passed\n");
    return 0;
}
