/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M37 MarbleCourse full-game tests (handoff steps 3-5).
 *
 *   A. Native kinematic platform physics: a kinematic box driven through the
 *      ECS transform (MoveKinematic) carries a resting dynamic sphere and
 *      pushes a sphere in its path through Jolt.
 *   B. New binding semantics: sage.render visibility (with transactional
 *      undo), sage.ui viewport size, and audio resource guards (unbound mixer
 *      -> UNSUPPORTED, invalid stem handle -> ARGUMENT).
 *   C. Host integration against the built MarbleCourse pack:
 *        - component hierarchy attached from scene tags (inheritance checks)
 *        - countdown lock / GO / timer / paused controls
 *        - coins (deduplicated, hidden), checkpoints, fall-out preserve policy
 *        - bumpers, boost pad, moving bridge planks, goal gate once-only
 *        - goal summary freeze until R; repeated R during countdown, boost,
 *          fall-out and the finished summary leaves no stuck lock
 *        - old run fibers cancelled; widget count stable (no orphans)
 *        - HUD rasterization reflects committed state; audio stems adapt
 *        - a scripted full-course run (hold W) completes through all five
 *          sections and can be replayed.
 *
 * Usage: sage_marble_game_test <sage.digest.waka> <marble_course.sagepack> <project_root>
 */
#include "sage/sage_audio.h"
#include "sage/sage_ecs.h"
#include "sage/sage_guid.h"
#include "sage/sage_host3d.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_ui.h"
#include "sage/sage_waka.h"

#include "sage_waka_bindings.h"
#include "waka/waka_query.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define SAGE_PI 3.14159265358979323846

static int near_f(float a, float b, float tol) {
    return fabsf(a - b) <= tol;
}

static char* load_text_file(const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb");
    long size;
    char* buf;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        return NULL;
    }
    buf = (char*)malloc((size_t)size + 1u);
    if (buf && fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf) {
        buf[size] = '\0';
        if (out_len) *out_len = (size_t)size;
    }
    return buf;
}

/* =========================================================================
 * In-process Waka compilation. The provider serves the digest, the in-memory
 * probe source and project files (for @cm/@mp alias dependencies).
 * =========================================================================*/
static char* g_digest_text = NULL;
static size_t g_digest_len = 0;
static const char* g_project_root = NULL;
static char g_probe_vpath[64];
static const char* g_probe_code = NULL;

typedef struct FileCacheEntry {
    char path[256];
    char* text;
} FileCacheEntry;
static FileCacheEntry g_file_cache[32];
static int g_file_cache_count = 0;

static int provider_read(void* ud, const char* vpath, const char** out_bytes, size_t* out_len) {
    (void)ud;
    if (!vpath) return 1;
    if (g_probe_code && strcmp(vpath, g_probe_vpath) == 0) {
        *out_bytes = g_probe_code;
        *out_len = strlen(g_probe_code);
        return 0;
    }
    if (strcmp(vpath, "sage.digest.waka") == 0) {
        if (!g_digest_text) return 1;
        *out_bytes = g_digest_text;
        *out_len = g_digest_len;
        return 0;
    }
    {
        int i;
        for (i = 0; i < g_file_cache_count; ++i) {
            if (strcmp(g_file_cache[i].path, vpath) == 0) {
                *out_bytes = g_file_cache[i].text;
                *out_len = strlen(g_file_cache[i].text);
                return 0;
            }
        }
        if (g_project_root && g_file_cache_count < 32) {
            char full[512];
            size_t len = 0;
            char* text;
            snprintf(full, sizeof(full), "%s/%s", g_project_root, vpath);
            text = load_text_file(full, &len);
            if (text) {
                snprintf(g_file_cache[g_file_cache_count].path,
                         sizeof(g_file_cache[g_file_cache_count].path), "%s", vpath);
                g_file_cache[g_file_cache_count].text = text;
                g_file_cache_count++;
                *out_bytes = text;
                *out_len = len;
                return 0;
            }
        }
    }
    return 1;
}

static int provider_list(void* ud, const char* root, const char** out_json, size_t* out_len) {
    static const char empty[] = "[]";
    (void)ud;
    (void)root;
    *out_json = empty;
    *out_len = sizeof(empty) - 1u;
    return 0;
}

static uint8_t* compile_module(const char* vpath, const char* code,
                               const char* alias_name, const char* alias_target,
                               const char* alias2_name, const char* alias2_target,
                               size_t* out_size) {
    WakaFileProvider prov;
    WakaQueryConfig qcfg;
    WakaDiagnostic diag;
    WakaQuery* q;
    WakaQueryResult res;
    int rc;
    uint8_t* copy = NULL;

    g_probe_code = code;
    snprintf(g_probe_vpath, sizeof(g_probe_vpath), "%s", vpath);

    memset(&prov, 0, sizeof(prov));
    prov.abi_version = WAKA_QUERY_ABI_VERSION;
    prov.struct_size = (uint32_t)sizeof(prov);
    prov.read = provider_read;
    prov.list = provider_list;

    memset(&qcfg, 0, sizeof(qcfg));
    qcfg.abi_version = WAKA_QUERY_ABI_VERSION;
    qcfg.struct_size = (uint32_t)sizeof(qcfg);
    qcfg.sage_digest = "sage.digest.waka";

    memset(&diag, 0, sizeof(diag));
    q = waka_query_create(&prov, &qcfg, &diag);
    if (!q) {
        fprintf(stderr, "waka_query_create failed: %s\n", diag.message);
        g_probe_code = NULL;
        return NULL;
    }
    if (alias_name) {
        if (waka_query_add_alias(q, alias_name, alias_target, &diag) != 0) {
            fprintf(stderr, "alias %s failed: %s\n", alias_name, diag.message);
            waka_query_destroy(q);
            g_probe_code = NULL;
            return NULL;
        }
    }
    if (alias2_name) {
        if (waka_query_add_alias(q, alias2_name, alias2_target, &diag) != 0) {
            fprintf(stderr, "alias %s failed: %s\n", alias2_name, diag.message);
            waka_query_destroy(q);
            g_probe_code = NULL;
            return NULL;
        }
    }
    memset(&res, 0, sizeof(res));
    rc = waka_query_build(q, vpath, 0u, &res, &diag);
    g_probe_code = NULL;
    if (rc != 0 || !res.container || res.container_size == 0u) {
        fprintf(stderr, "waka_query_build(%s) failed (rc=%d): %s\n",
                vpath, rc, res.diagnostics_json ? res.diagnostics_json : diag.message);
        waka_query_destroy(q);
        return NULL;
    }
    copy = (uint8_t*)malloc(res.container_size);
    if (copy) {
        memcpy(copy, res.container, res.container_size);
        *out_size = res.container_size;
    }
    waka_query_destroy(q);
    return copy;
}

/* =========================================================================
 * Shared helpers
 * =========================================================================*/
typedef struct LogBuf {
    char lines[256][128];
    int count;
} LogBuf;

static void log_cb(int32_t is_warn, const char* message, void* ud) {
    LogBuf* l = (LogBuf*)ud;
    (void)is_warn;
    if (l->count < 256) {
        snprintf(l->lines[l->count], sizeof(l->lines[0]), "%s", message ? message : "");
        l->count++;
    }
}

static int log_has(const LogBuf* l, const char* needle) {
    int i;
    for (i = 0; i < l->count; ++i) {
        if (strstr(l->lines[i], needle)) return 1;
    }
    return 0;
}

static SageEntity add_box_body(SageWorld* world, SagePhysicsWorld* phys,
                               const float pos[3], const float half[3],
                               uint32_t flags, float mass, float friction, float restitution) {
    SageEntity e = sage_ecs_entity_create(world);
    SageTransform tf;
    SagePhysicsBody pb;
    sage_transform_identity(&tf);
    tf.position_m[0] = pos[0];
    tf.position_m[1] = pos[1];
    tf.position_m[2] = pos[2];
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.flags = flags;
    pb.mass_kg = mass;
    pb.friction = friction;
    pb.restitution = restitution;
    pb.dimensions_m[0] = half[0];
    pb.dimensions_m[1] = half[1];
    pb.dimensions_m[2] = half[2];
    (void)sage_ecs_transform_set(world, e, &tf);
    (void)sage_ecs_physics_body_set(world, e, &pb);
    if (phys) (void)sage_phys_body_add(phys, e);
    return e;
}

static SageEntity add_sphere_body(SageWorld* world, SagePhysicsWorld* phys,
                                  const float pos[3], float radius, float mass,
                                  float friction, float restitution) {
    SageEntity e = sage_ecs_entity_create(world);
    SageTransform tf;
    SagePhysicsBody pb;
    sage_transform_identity(&tf);
    tf.position_m[0] = pos[0];
    tf.position_m[1] = pos[1];
    tf.position_m[2] = pos[2];
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    pb.mass_kg = mass;
    pb.friction = friction;
    pb.restitution = restitution;
    pb.dimensions_m[0] = radius;
    (void)sage_ecs_transform_set(world, e, &tf);
    (void)sage_ecs_physics_body_set(world, e, &pb);
    if (phys) (void)sage_phys_body_add(phys, e);
    return e;
}

/* =========================================================================
 * A. Kinematic platform physics through Jolt (MoveKinematic via ECS)
 * =========================================================================*/
typedef struct KinDriver {
    SageEntity platform;
    float base_x;
    float amplitude;
    float period;
    float y;
    float z;
    uint32_t ticks;
    int active;
} KinDriver;

static KinDriver g_kin;

static void kin_drive_system(SageWorld* world, const SageSystemContext* ctx, void* ud) {
    KinDriver* k = (KinDriver*)ud;
    SageTransform tf;
    float dt = ctx->delta_seconds;
    (void)world;
    k->ticks++;
    sage_transform_identity(&tf);
    tf.position_m[0] = k->base_x + k->amplitude * sinf(2.0f * (float)SAGE_PI * ((float)k->ticks * dt) / k->period);
    tf.position_m[1] = k->y;
    tf.position_m[2] = k->z;
    (void)sage_ecs_transform_set(world, k->platform, &tf);
}

/* Linear pusher: advances +X at 2 m/s while active. */
static void kin_push_system(SageWorld* world, const SageSystemContext* ctx, void* ud) {
    KinDriver* k = (KinDriver*)ud;
    SageTransform tf;
    if (!k->active) return;
    k->ticks++;
    sage_transform_identity(&tf);
    tf.position_m[0] = k->base_x + 2.0f * ((float)k->ticks * ctx->delta_seconds);
    tf.position_m[1] = k->y;
    tf.position_m[2] = k->z;
    (void)sage_ecs_transform_set(world, k->platform, &tf);
}

static void test_kinematic_platform(void) {
    SageWorld* world;
    SagePhysicsWorld* phys;
    SageEntity platform, marble;
    const float platform_pos[3] = { 0.0f, -0.25f, 0.0f };
    const float platform_half[3] = { 1.5f, 0.25f, 1.3f };
    const float marble_pos[3] = { 0.0f, 0.5f, 0.0f };
    SagePhysBodyState st;
    float min_mx = 1e9f, max_mx = -1e9f, max_offset = 0.0f;
    int inline_samples = 0, agree = 0;
    int i;
    float dt;

    world = sage_ecs_world_create(NULL);
    phys = sage_phys_world_create(NULL);
    CHECK(world != NULL && phys != NULL);
    if (!world || !phys) return;
    marble = add_sphere_body(world, NULL, marble_pos, 0.5f, 5.0f, 0.95f, 0.0f);
    platform = add_box_body(world, NULL, platform_pos, platform_half,
                            SAGE_PHYSICS_BODY_KINEMATIC, 0.0f, 0.95f, 0.0f);
    memset(&g_kin, 0, sizeof(g_kin));
    g_kin.platform = platform;
    g_kin.amplitude = 1.5f;
    g_kin.period = 3.0f;
    g_kin.y = -0.25f;
    g_kin.z = 0.0f;
    /* Driver registered BEFORE physics bind: same order as script intents. */
    CHECK(sage_ecs_system_register(world, SAGE_PHASE_FIXED_UPDATE, kin_drive_system, &g_kin) == SAGE_OK);
    CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);
    CHECK(sage_phys_body_add(phys, marble) == SAGE_OK);
    CHECK(sage_phys_body_add(phys, platform) == SAGE_OK);

    dt = sage_ecs_fixed_step(world);
    /* Let the marble settle onto the platform, then ride two periods. */
    for (i = 0; i < 60; ++i) (void)sage_ecs_advance(world, dt);
    for (i = 0; i < 360; ++i) {
        const SageTransform* ptf;
        (void)sage_ecs_advance(world, dt);
        CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
        ptf = sage_ecs_transform_get(world, platform);
        if (ptf) {
            float off = fabsf(st.position_m[0] - ptf->position_m[0]);
            if (st.position_m[0] < min_mx) min_mx = st.position_m[0];
            if (st.position_m[0] > max_mx) max_mx = st.position_m[0];
            if (i > 60 && off > max_offset) max_offset = off;
            /* Friction couples the sphere to the sliding surface: its centre
             * follows the platform direction (a free sphere rolls at ~1/r
             * coupling: centre moves ~A*(2/7) of the belt excursion). */
            if (ptf && fabsf(ptf->position_m[0]) > 0.5f) {
                inline_samples++;
                if ((st.position_m[0] > 0.0f) == (ptf->position_m[0] > 0.0f)) agree++;
            }
        }
    }
    CHECK(max_mx - min_mx > 0.5f);
    CHECK(max_mx - min_mx < 1.2f);
    CHECK(inline_samples > 20 && agree * 10 >= inline_samples * 8);
    CHECK(max_offset < 1.5f);
    CHECK(near_f(st.position_m[1], 0.5f, 0.08f));

    sage_phys_world_unbind(phys);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
}

/* Push test: a kinematic block moving into a resting sphere shoves it. */
static void test_kinematic_platform_pushes(void) {
    SageWorld* world;
    SagePhysicsWorld* phys;
    SageEntity floor_e, pusher, marble;
    const float floor_pos[3] = { 0.0f, -0.5f, 0.0f };
    const float floor_half[3] = { 12.0f, 0.5f, 12.0f };
    const float marble_pos[3] = { 0.6f, 0.5f, 0.0f };
    const float pusher_pos[3] = { -1.5f, 0.5f, 0.0f };
    const float pusher_half[3] = { 0.3f, 0.5f, 1.0f };
    SagePhysBodyState st;
    int i;
    float dt;

    world = sage_ecs_world_create(NULL);
    phys = sage_phys_world_create(NULL);
    floor_e = add_box_body(world, NULL, floor_pos, floor_half, SAGE_PHYSICS_BODY_STATIC, 0.0f, 0.9f, 0.05f);
    marble = add_sphere_body(world, NULL, marble_pos, 0.5f, 5.0f, 0.85f, 0.05f);
    pusher = add_box_body(world, NULL, pusher_pos, pusher_half, SAGE_PHYSICS_BODY_KINEMATIC, 0.0f, 0.4f, 0.0f);
    memset(&g_kin, 0, sizeof(g_kin));
    g_kin.platform = pusher;
    g_kin.base_x = -1.5f;
    g_kin.amplitude = 0.0f; /* we move it linearly below */
    g_kin.period = 1.0f;
    g_kin.y = 0.5f;
    g_kin.z = 0.0f;
    /* Linear push: override base each tick via a simple fixed system. */
    (void)sage_ecs_system_register(world, SAGE_PHASE_FIXED_UPDATE, kin_push_system, &g_kin);
    CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);
    CHECK(sage_phys_body_add(phys, floor_e) == SAGE_OK);
    CHECK(sage_phys_body_add(phys, marble) == SAGE_OK);
    CHECK(sage_phys_body_add(phys, pusher) == SAGE_OK);

    dt = sage_ecs_fixed_step(world);
    for (i = 0; i < 60; ++i) (void)sage_ecs_advance(world, dt); /* settle */
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    CHECK(near_f(st.position_m[0], 0.6f, 0.05f));
    g_kin.ticks = 0;
    g_kin.base_x = -1.5f;
    g_kin.active = 1;
    for (i = 0; i < 90; ++i) (void)sage_ecs_advance(world, dt);
    CHECK(sage_phys_body_get_state(phys, marble, &st) == SAGE_OK);
    /* The pusher's right face is now at -1.5 + 0.3 + 90/60*2.0 = 1.8; the
     * sphere was shoved past its resting x. */
    CHECK(st.position_m[0] > 1.2f);

    sage_phys_world_unbind(phys);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
}

/* =========================================================================
 * B. Binding semantics: render visibility, UI viewport, audio guards
 * =========================================================================*/
static void test_new_binding_semantics(const char* digest_path, const char* project_root) {
    const char* code =
        "--!strict\n"
        "local sage = require(\"@sage\")\n"
        "local M = {}\n"
        "local done = waka.Map.new()\n"
        "@transacts\n"
        "function M:on_fixed(dt: number)\n"
        "    if sage.ui.viewport_width() == 800 and sage.ui.viewport_height() == 600 then\n"
        "        sage.log.info(\"vp_ok\")\n"
        "    end\n"
        "    if done:has(\"hid\") then return end\n"
        "    done:set(\"hid\", true)\n"
        "    local target = sage.ecs.find_by_label(\"coin_a\")\n"
        "    if target ~= nil then\n"
        "        sage.render.set_visible(target, false)\n"
        "        if not sage.render.is_visible(target) then\n"
        "            sage.log.info(\"hidden\")\n"
        "        end\n"
        "    end\n"
        "end\n"
        "@decides @transacts\n"
        "function M:spec_fail()\n"
        "    local target = sage.ecs.find_by_label(\"coin_a\")\n"
        "    if target ~= nil then\n"
        "        sage.render.set_visible(target, false)\n"
        "    end\n"
        "    fail()\n"
        "end\n"
        "@transacts\n"
        "function M:run_rollback()\n"
        "    local ok = try self:spec_fail()\n"
        "    if not ok then sage.log.info(\"vis_rolled_back\") end\n"
        "end\n"
        "return M\n";
    char digest_path_buf[512];
    size_t bin_sz = 0u;
    uint8_t* bin;
    SageWorld* world;
    SageWakaWorld* waka;
    SageWakaConfig wcfg;
    SageWakaCallbacks cbs;
    LogBuf log;
    SageEntity coin_a, plain;
    SageRenderBinding rb;
    char err[256];
    double v = -1.0;
    SageAudioMixer* mixer;
    SageAudioClip clip;
    SageAudioBus bus;
    SageAudioStem stem;
    float pcm[256];
    int i;
    uint64_t fiber;

    (void)digest_path;
    snprintf(digest_path_buf, sizeof(digest_path_buf), "%s", digest_path);
    if (!g_digest_text) return;
    bin = compile_module("vis_probe.waka", code, NULL, NULL, NULL, NULL, &bin_sz);
    CHECK(bin != NULL);
    if (!bin) return;
    (void)project_root;

    world = sage_ecs_world_create(NULL);
    coin_a = sage_ecs_entity_create(world);
    memset(&rb, 0, sizeof(rb));
    rb.material_id = 4u;
    CHECK(sage_ecs_render_binding_set(world, coin_a, &rb) == SAGE_OK);
    CHECK(sage_ecs_entity_set_label(world, coin_a, "coin_a") == SAGE_OK);
    plain = sage_ecs_entity_create(world);

    memset(&log, 0, sizeof(log));
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_log = log_cb;
    cbs.user_data = &log;
    wcfg = sage_waka_config_default();
    wcfg.register_fixed_system = 0;
    waka = sage_waka_create(world, &wcfg);
    CHECK(waka != NULL);
    sage_waka_set_callbacks(waka, &cbs);
    CHECK(sage_waka_set_viewport(waka, 800, 600) == SAGE_OK);
    CHECK(sage_waka_ui_viewport_width(waka, &v) == WAKA_BIND_OK && v == 800.0);
    CHECK(sage_waka_ui_viewport_height(waka, &v) == WAKA_BIND_OK && v == 600.0);
    CHECK(sage_waka_set_viewport(waka, -1, 10) == SAGE_ERR_ARGUMENT);

    CHECK(sage_waka_load_container(waka, "vis_probe", bin, bin_sz, err, sizeof(err)) == SAGE_OK);
    CHECK(sage_waka_register_fixed(waka, SAGE_NULL_ENTITY, "vis_probe", "on_fixed") == SAGE_OK);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
    CHECK(log_has(&log, "vp_ok"));
    CHECK(log_has(&log, "hidden"));
    CHECK(sage_ecs_render_binding_get(world, coin_a)->flags & SAGE_RENDER_BINDING_HIDDEN);
    /* Missing render binding is an explicit NOT_FOUND, not a silent no-op. */
    CHECK(sage_waka_render_set_visible(waka, plain, 1) == WAKA_BIND_ERR_NOT_FOUND);
    CHECK(sage_waka_render_set_visible(waka, coin_a, 1) == WAKA_BIND_OK);
    {
        int vis = 0;
        CHECK(sage_waka_render_is_visible(waka, coin_a, &vis) == WAKA_BIND_OK && vis == 1);
    }
    /* Failed transaction rolls the visibility write back. */
    log.count = 0;
    fiber = sage_waka_spawn(waka, SAGE_NULL_ENTITY, "vis_probe", "run_rollback", err, sizeof(err));
    CHECK(fiber != 0u);
    CHECK(sage_waka_step(waka, err, sizeof(err)) == SAGE_OK);
    CHECK(log_has(&log, "vis_rolled_back"));
    CHECK((sage_ecs_render_binding_get(world, coin_a)->flags & SAGE_RENDER_BINDING_HIDDEN) == 0u);

    /* Audio guards: unbound mixer is UNSUPPORTED (never a silent no-op)... */
    CHECK(sage_waka_audio_stem_fade_quantized(waka, 1u, 0.5, 0.1, "immediate") == WAKA_BIND_ERR_UNSUPPORTED);
    CHECK(sage_waka_audio_stem_fade(waka, 1u, 0.5, 0.1) == WAKA_BIND_ERR_UNSUPPORTED);
    CHECK(sage_waka_audio_music_start(waka, 1) == WAKA_BIND_ERR_UNSUPPORTED);
    {
        uint32_t bar_out = 0u;
        CHECK(sage_waka_audio_music_bar(waka, &bar_out) == WAKA_BIND_ERR_UNSUPPORTED);
    }
    /* ...while a bound mixer rejects invalid stem handles explicitly. */
    mixer = sage_audio_mixer_create(NULL);
    CHECK(mixer != NULL);
    if (mixer) {
        for (i = 0; i < 256; ++i) pcm[i] = 0.0f;
        CHECK(sage_audio_clip_register(mixer, pcm, 128u, 1u, &clip) == SAGE_OK);
        CHECK(sage_audio_bus_create(mixer, "music", &bus) == SAGE_OK);
        CHECK(sage_audio_stem_create(mixer, "base", clip, bus, &stem) == SAGE_OK);
        sage_waka_set_audio(waka, mixer);
        CHECK(sage_waka_audio_stem_fade_quantized(waka, 99u, 0.5, 0.1, "immediate") == WAKA_BIND_ERR_ARGUMENT);
        CHECK(sage_waka_audio_stem_fade_quantized(waka, stem, 0.5, 0.1, "immediate") == WAKA_BIND_OK);
        sage_waka_set_audio(waka, NULL);
        sage_audio_mixer_destroy(mixer);
    }

    sage_waka_destroy(waka);
    sage_ecs_world_destroy(world);
    free(bin);
}

/* =========================================================================
 * C. Host integration: full MarbleCourse game
 * =========================================================================*/
#define MARBLE_GUID_SEED UINT64_C(1181646973859864575)

static SageEntity entity_by_scene_id(SageWorld* world, const char* id) {
    SageGuid g = sage_guid_from_name(id, MARBLE_GUID_SEED);
    return sage_ecs_entity_find_by_guid(world, g);
}

typedef struct GameSnap {
    double run_id, running, elapsed, coins, coins_total, spawn_x, spawn_z;
    double boost, speed, airborne, finished_time, finish_coins;
    double runs_started, runs_finished, best_time, new_best;
    char phase[32], label[16], timer[32], message[64], best_text[32];
} GameSnap;

typedef struct GameCtx {
    SageHost3D* host;
    SageWorld* world;
    SagePhysicsWorld* phys;
    SageWakaWorld* waka;
    SageUiContext* ui;
    SageAudioMixer* audio;
    SageEntity marble;
    SageInput input;
    float step;
    uint8_t* probe_bin;
    size_t probe_sz;
} GameCtx;

static int probe_read(GameCtx* c, GameSnap* s) {
    char err[256];
    uint64_t fid;
    memset(s, 0, sizeof(*s));
    err[0] = '\0';
    fid = sage_waka_spawn(c->waka, SAGE_NULL_ENTITY, "probe", "snapshot", err, sizeof(err));
    if (fid == 0u) {
        fprintf(stderr, "probe spawn failed: %s\n", err);
        return 0;
    }
    return 1;
}

static void probe_fill(GameCtx* c, GameSnap* s) {
    (void)sage_waka_module_get_number(c->waka, "probe", "run_id", &s->run_id);
    (void)sage_waka_module_get_number(c->waka, "probe", "running", &s->running);
    (void)sage_waka_module_get_number(c->waka, "probe", "elapsed", &s->elapsed);
    (void)sage_waka_module_get_number(c->waka, "probe", "coins", &s->coins);
    (void)sage_waka_module_get_number(c->waka, "probe", "coins_total", &s->coins_total);
    (void)sage_waka_module_get_number(c->waka, "probe", "spawn_x", &s->spawn_x);
    (void)sage_waka_module_get_number(c->waka, "probe", "spawn_z", &s->spawn_z);
    (void)sage_waka_module_get_number(c->waka, "probe", "boost", &s->boost);
    (void)sage_waka_module_get_number(c->waka, "probe", "speed", &s->speed);
    (void)sage_waka_module_get_number(c->waka, "probe", "airborne", &s->airborne);
    (void)sage_waka_module_get_number(c->waka, "probe", "finished_time", &s->finished_time);
    (void)sage_waka_module_get_number(c->waka, "probe", "finish_coins", &s->finish_coins);
    (void)sage_waka_module_get_number(c->waka, "probe", "runs_started", &s->runs_started);
    (void)sage_waka_module_get_number(c->waka, "probe", "runs_finished", &s->runs_finished);
    (void)sage_waka_module_get_number(c->waka, "probe", "best_time", &s->best_time);
    (void)sage_waka_module_get_number(c->waka, "probe", "new_best", &s->new_best);
    (void)sage_waka_module_get_string(c->waka, "probe", "phase", s->phase, sizeof(s->phase));
    (void)sage_waka_module_get_string(c->waka, "probe", "label", s->label, sizeof(s->label));
    (void)sage_waka_module_get_string(c->waka, "probe", "timer", s->timer, sizeof(s->timer));
    (void)sage_waka_module_get_string(c->waka, "probe", "message", s->message, sizeof(s->message));
    (void)sage_waka_module_get_string(c->waka, "probe", "best_text", s->best_text, sizeof(s->best_text));
}

static void game_tick(GameCtx* c) {
    sage_input_begin_frame(&c->input);
    CHECK(sage_host3d_sample_input(c->host, &c->input) == SAGE_OK);
    (void)sage_ecs_advance(c->world, c->step);
}

static void game_ticks(GameCtx* c, int n) {
    int i;
    for (i = 0; i < n; ++i) game_tick(c);
}

static void game_snap(GameCtx* c, GameSnap* s) {
    probe_read(c, s);
    game_tick(c);
    probe_fill(c, s);
}

static void teleport_marble(GameCtx* c, float x, float y, float z,
                            float vx, float vy, float vz) {
    SagePhysBodyState s;
    memset(&s, 0, sizeof(s));
    s.rotation_xyzw[3] = 1.0f;
    s.position_m[0] = x; s.position_m[1] = y; s.position_m[2] = z;
    s.linear_velocity_mps[0] = vx; s.linear_velocity_mps[1] = vy; s.linear_velocity_mps[2] = vz;
    CHECK(sage_phys_body_reset(c->phys, c->marble, &s, NULL) == SAGE_OK);
}

static void wait_for_running(GameCtx* c) {
    GameSnap s;
    int i;
    for (i = 0; i < 400; ++i) {
        probe_read(c, &s);
        game_tick(c);
        probe_fill(c, &s);
        if (s.running == 1.0) return;
    }
    CHECK(!"phase never became running");
}

static void set_key(GameCtx* c, SageKey key, int down) {
    sage_input_feed_key(&c->input, key, down);
}

/* Waits until the given phase appears (bounded). */
static int wait_for_phase(GameCtx* c, const char* phase, int max_ticks) {
    GameSnap s;
    int i;
    for (i = 0; i < max_ticks; ++i) {
        probe_read(c, &s);
        game_tick(c);
        probe_fill(c, &s);
        if (strcmp(s.phase, phase) == 0) return 1;
    }
    return 0;
}

static void test_host_game(const char* pack_path, const char* digest_path, const char* project_root) {
    char dir[512];
    char name[128];
    const char* slash = strrchr(pack_path, '/');
    const char* project = project_root && project_root[0] ? project_root : "MarbleCourse";
    SageVfs* vfs;
    SageHost3DConfig hcfg;
    GameCtx c;
    SageHost3DStats stats;
    GameSnap snap;
    SagePhysBodyState st;
    char err[256];
    int i;
    uint32_t ui_buf_bytes;
    uint8_t* ui_buf = NULL;
    uint32_t widgets_countdown = 0u, widgets_after_restart = 0u;
    uint32_t lit = 0u, lit_after = 0u;
    uint32_t crc_a = 0u, crc_b = 0u;
    uint64_t fibers_before, fibers_after;
    size_t probe_bin_sz = 0u;
    uint8_t* probe_bin;

    CHECK(g_digest_text != NULL);
    if (!g_digest_text) return;
    g_project_root = project;
    memset(&c, 0, sizeof(c));
    if (slash) {
        size_t n = (size_t)(slash - pack_path);
        if (n >= sizeof(dir)) return;
        memcpy(dir, pack_path, n);
        dir[n] = '\0';
        snprintf(name, sizeof(name), "%s", slash + 1);
    } else {
        snprintf(dir, sizeof(dir), ".");
        snprintf(name, sizeof(name), "%s", pack_path);
    }
    vfs = sage_vfs_stdio_create(dir, NULL);
    CHECK(vfs != NULL);
    if (!vfs) return;

    c.ui = sage_ui_create(NULL);
    CHECK(c.ui != NULL);
    hcfg = sage_host3d_config_default();
    hcfg.pack_name = name;
    hcfg.scene_vpath = "scenes/course_01";
    hcfg.app_id = "dev.sage.marble_course";
    hcfg.verbose = 0;
    hcfg.ui = c.ui;
    hcfg.audio = NULL; /* host creates and owns its mixer */
    c.host = sage_host3d_create(&hcfg, NULL);
    CHECK(c.host != NULL);
    if (!c.host) return;
    {
        SageResult r = sage_host3d_boot(c.host, vfs, NULL);
        if (r != SAGE_OK) {
            char eb[256];
            (void)sage_host3d_last_error(c.host, eb, sizeof(eb));
            fprintf(stderr, "game host boot failed: %s\n", eb);
        }
        CHECK(r == SAGE_OK);
    }
    if (sage_host3d_script_failed(c.host) || !sage_host3d_world(c.host)) {
        sage_host3d_destroy(c.host);
        sage_vfs_destroy(vfs);
        return;
    }
    c.world = sage_host3d_world(c.host);
    c.phys = sage_host3d_physics(c.host);
    c.waka = sage_host3d_waka(c.host);
    c.audio = sage_host3d_audio(c.host);
    c.step = sage_ecs_fixed_step(c.world);
    c.marble = sage_ecs_find_by_label(c.world, "marble");
    CHECK(c.marble != SAGE_NULL_ENTITY);
    CHECK(c.audio != NULL);
    sage_input_reset(&c.input);
    CHECK(sage_host3d_set_viewport(c.host, 640, 360) == SAGE_OK);

    /* --- Boot statistics and component hierarchy --- */
    sage_host3d_get_stats(c.host, &stats);
    CHECK(stats.entities == 33u);
    CHECK(stats.scripts == 7u);
    CHECK(stats.spawns == 4u);
    CHECK(stats.fixed_hooks == 4u);
    CHECK(stats.components == 22u); /* 4 bumpers, 1 boost, 3 planks, 10 coins, 3 checkpoints, 1 goal */
    CHECK(stats.packages == 129u);
    CHECK(stats.audio_ok == 1u);
    CHECK(sage_waka_component_count(c.waka, "Bumper") == 4u);
    CHECK(sage_waka_component_count(c.waka, "BoostPad") == 1u);
    CHECK(sage_waka_component_count(c.waka, "MovingPlatform") == 3u);
    CHECK(sage_waka_component_count(c.waka, "Coin") == 10u);
    CHECK(sage_waka_component_count(c.waka, "Checkpoint") == 3u);
    CHECK(sage_waka_component_count(c.waka, "GoalGate") == 1u);
    CHECK(sage_waka_schema_is_derived_from(c.waka, "Bumper", "CourseElement") == 1);
    CHECK(sage_waka_schema_is_derived_from(c.waka, "BoostPad", "CourseElement") == 1);
    CHECK(sage_waka_schema_is_derived_from(c.waka, "MovingPlatform", "CourseElement") == 1);
    CHECK(sage_waka_schema_is_derived_from(c.waka, "Coin", "CourseElement") == 1);
    CHECK(sage_waka_schema_is_derived_from(c.waka, "Checkpoint", "CourseElement") == 1);
    CHECK(sage_waka_schema_is_derived_from(c.waka, "GoalGate", "CourseElement") == 1);
    CHECK(sage_waka_schema_is_derived_from(c.waka, "Coin", "Bumper") == 0);
    CHECK(sage_waka_schema_is_derived_from(c.waka, "CourseElement", "CourseElement") == 1);

    /* Load the observation probe module into the live host Waka world. */
    {
        static const char* probe_src =
            "--!strict\n"
            "local cm = require(\"@cm\")\n"
            "local mp = require(\"@mp\")\n"
            "local M = {\n"
            "    run_id = 0.0, running = 0.0, elapsed = 0.0, coins = 0.0, coins_total = 0.0,\n"
            "    spawn_x = 0.0, spawn_y = 0.0, spawn_z = 0.0, boost = 0.0, speed = 0.0, airborne = 0.0,\n"
            "    finished_time = 0.0, finish_coins = 0.0, runs_started = 0.0, runs_finished = 0.0,\n"
            "    best_time = 0.0, new_best = 0.0, phase = \"\", label = \"\", timer = \"\", message = \"\", best_text = \"\",\n"
            "}\n"
            "@suspends\n"
            "function M:snapshot()\n"
            "    M.run_id = cm.run_id()\n"
            "    M.phase = cm.phase()\n"
            "    if cm.phase() == \"running\" then M.running = 1.0 else M.running = 0.0 end\n"
            "    M.elapsed = cm.elapsed()\n"
            "    M.coins = cm.coins()\n"
            "    M.coins_total = cm.coins_total()\n"
            "    M.spawn_x = cm.spawn_x()\n"
            "    M.spawn_y = cm.spawn_y()\n"
            "    M.spawn_z = cm.spawn_z()\n"
            "    M.boost = cm.boost_active() and 1.0 or 0.0\n"
            "    M.speed = mp.speed()\n"
            "    M.airborne = mp.airborne() and 1.0 or 0.0\n"
            "    M.finished_time = cm.finish_time()\n"
            "    M.finish_coins = cm.finish_coins()\n"
            "    M.runs_started = cm.runs_started()\n"
            "    M.runs_finished = cm.runs_finished()\n"
            "    M.best_time = cm.best_time()\n"
            "    M.new_best = cm.new_best() and 1.0 or 0.0\n"
            "    M.label = cm.countdown_label()\n"
            "    M.timer = cm.timer_text()\n"
            "    M.message = cm.message()\n"
            "    M.best_text = cm.best_text()\n"
            "end\n"
            "return M\n";
        CHECK(sage_waka_add_module_alias(c.waka, "@cm", "scripts/course_manager") == SAGE_OK);
        CHECK(sage_waka_add_module_alias(c.waka, "@mp", "scripts/marble_player") == SAGE_OK);
        probe_bin = compile_module("probe.waka", probe_src, "@cm", "scripts/course_manager.waka",
                                       "@mp", "scripts/marble_player.waka", &probe_bin_sz);
        if (!probe_bin) {
            fprintf(stderr, "probe compile failed\n");
            failures++;
        } else {
            c.probe_bin = probe_bin;
            c.probe_sz = probe_bin_sz;
            err[0] = '\0';
            CHECK(sage_waka_load_container(c.waka, "probe", probe_bin, probe_bin_sz, err, sizeof(err)) == SAGE_OK);
        }
    }
    if (!c.probe_bin) {
        sage_host3d_destroy(c.host);
        sage_vfs_destroy(vfs);
        return;
    }

    /* --- 1. Countdown: input locked for 3 seconds, labels 3 -> 2 -> 1 -> GO! --- */
    probe_read(&c, &snap);
    game_tick(&c);
    probe_fill(&c, &snap);
    CHECK(snap.run_id >= 1.0);
    CHECK(strcmp(snap.phase, "countdown") == 0);
    CHECK(snap.running == 0.0);
    CHECK(snap.coins_total == 10.0); /* all 10 coin on_spawn registrations ran */
    CHECK(snap.elapsed == 0.0);
    {
        float x0 = 0.0f, z0 = 0.0f;
        const SageTransform* tf = sage_ecs_transform_get(c.world, c.marble);
        CHECK(tf != NULL);
        if (tf) { x0 = tf->position_m[0]; z0 = tf->position_m[2]; }
        /* Hold forward + jump during the countdown: nothing moves. */
        set_key(&c, SAGE_KEY_W, 1);
        set_key(&c, SAGE_KEY_SPACE, 1);
        game_ticks(&c, 40);
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(near_f(st.position_m[0], x0, 0.02f));
        CHECK(near_f(st.position_m[2], z0, 0.02f));
        CHECK(near_f(st.position_m[1], 0.5f, 0.03f));
        CHECK(fabsf(st.linear_velocity_mps[1]) < 0.3f);
        set_key(&c, SAGE_KEY_W, 0);
        set_key(&c, SAGE_KEY_SPACE, 0);
    }
    /* HUD rasterization during the countdown: committed state is reflected and
     * the frame is non-empty. */
    {
        SageUiStats ust;
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(strcmp(snap.phase, "countdown") == 0);
        CHECK(strcmp(snap.label, "3") == 0);
        sage_ui_update(c.ui, NULL, 640, 360, 0.016f);
        sage_ui_get_stats(c.ui, &ust);
        widgets_countdown = ust.active_widgets;
        CHECK(widgets_countdown >= 7u);
        ui_buf_bytes = 640u * 360u * 4u;
        ui_buf = (uint8_t*)calloc(1, ui_buf_bytes);
        CHECK(ui_buf != NULL);
        sage_ui_rasterize_rgba8(c.ui, ui_buf, 640, 360, 640 * 4);
        for (i = 0; i < (int)(640u * 360u); ++i) {
            if (ui_buf[i * 4] > 10 || ui_buf[i * 4 + 1] > 10 || ui_buf[i * 4 + 2] > 10) lit++;
        }
        CHECK(lit > 1500u);
        crc_a = 2166136261u;
        for (i = 0; i < (int)ui_buf_bytes; ++i) crc_a = (crc_a ^ ui_buf[i]) * 16777619u;
    }
    /* Instrument the countdown labels across the remaining ticks. */
    {
        int saw3 = 0, saw2 = 0, saw1 = 0;
        int reached_running = 0;
        int go_ticks = 0;
        for (i = 0; i < 220; ++i) {
            probe_read(&c, &snap);
            game_tick(&c);
            probe_fill(&c, &snap);
            if (strcmp(snap.phase, "countdown") == 0) {
                if (strcmp(snap.label, "3") == 0) saw3 = 1;
                if (strcmp(snap.label, "2") == 0) saw2 = 1;
                if (strcmp(snap.label, "1") == 0) saw1 = 1;
                CHECK(snap.running == 0.0);
            } else if (strcmp(snap.phase, "running") == 0) {
                reached_running = 1;
                if (strcmp(snap.label, "GO!") == 0) go_ticks++;
                break;
            }
        }
        CHECK(saw3 == 1);
        CHECK(saw2 == 1);
        CHECK(saw1 == 1);
        CHECK(reached_running == 1);
    }
    /* GO! banner shows briefly, then clears while running. */
    game_ticks(&c, 5);
    probe_read(&c, &snap);
    game_tick(&c);
    probe_fill(&c, &snap);
    CHECK(snap.running == 1.0);
    CHECK(strcmp(snap.label, "GO!") == 0);
    game_ticks(&c, 60);
    probe_read(&c, &snap);
    game_tick(&c);
    probe_fill(&c, &snap);
    CHECK(strcmp(snap.label, "") == 0);
    CHECK(snap.elapsed > 0.8);

    /* --- 2. Basic mechanics: movement + hop once the countdown unlocks --- */
    {
        SagePhysBodyState before;
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &before) == SAGE_OK);
        set_key(&c, SAGE_KEY_W, 1);
        game_ticks(&c, 40);
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(st.position_m[2] < before.position_m[2] - 0.5f);
        CHECK(fabsf(st.position_m[0]) < 0.4f);
        CHECK(fabsf(st.angular_velocity_rps[0]) + fabsf(st.angular_velocity_rps[2]) > 0.5f);
        set_key(&c, SAGE_KEY_W, 0);
        game_ticks(&c, 40);
        set_key(&c, SAGE_KEY_SPACE, 1);
        game_tick(&c);
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(st.linear_velocity_mps[1] > 3.0f);
        set_key(&c, SAGE_KEY_SPACE, 0);
        game_ticks(&c, 90);
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(near_f(st.position_m[1], 0.5f, 0.08f));
    }

    /* --- 4. Audio: quiet base at rest, percussion/bass fade in while airborne --- */
    {
        static float mix_buf[4800 * 2];
        float rms_quiet = 0.0f, rms_loud = 0.0f, rms_rest = 0.0f;
        /* At rest (running, still): base layer only. */
        CHECK(sage_audio_mix(c.audio, mix_buf, 4800u) == SAGE_OK);
        for (i = 0; i < 4800 * 2; ++i) rms_quiet += mix_buf[i] * mix_buf[i];
        rms_quiet = sqrtf(rms_quiet / (4800.0f * 2.0f));
        CHECK(rms_quiet > 0.02f); /* base stem is running */
        /* Teleport the marble into the air: audio director requests next-beat fades. */
        teleport_marble(&c, 0.0f, 8.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        game_ticks(&c, 4);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.airborne == 1.0);
        /* Mix 2 s: next beat boundary (<=0.5 s) + 0.25 s fade completes. */
        CHECK(sage_audio_mix(c.audio, mix_buf, 4800u) == SAGE_OK);
        for (i = 0; i < 4; ++i) {
            static float tail[24000 * 2];
            CHECK(sage_audio_mix(c.audio, tail, 24000u) == SAGE_OK);
            if (i == 3) {
                float sum = 0.0f;
                int k;
                for (k = 24000 * 2 - 24000; k < 24000 * 2; ++k) sum += tail[k] * tail[k];
                rms_loud = sqrtf(sum / 12000.0f);
            }
        }
        CHECK(rms_loud > rms_quiet * 1.15f);
        /* Let the marble land and settle: the drive fades back out. */
        game_ticks(&c, 300);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.airborne == 0.0);
        CHECK(snap.speed < 6.0);
        /* Mix past the next beat + fade, then measure the resting mix again. */
        for (i = 0; i < 6; ++i) CHECK(sage_audio_mix(c.audio, mix_buf, 4800u) == SAGE_OK);
        CHECK(sage_audio_mix(c.audio, mix_buf, 4800u) == SAGE_OK);
        for (i = 0; i < 4800 * 2; ++i) rms_rest += mix_buf[i] * mix_buf[i];
        rms_rest = sqrtf(rms_rest / (4800.0f * 2.0f));
        CHECK(rms_rest < rms_loud * 0.9f);
        /* Noise floor sanity: outputs stay bounded. */
        CHECK(rms_quiet < 1.0f && rms_loud < 1.0f);
    }

    /* --- 5. Coin: one award, hidden until reset, duplicate-safe --- */
    {
        SageEntity coin1 = entity_by_scene_id(c.world, "coin_01");
        double collected = 0.0, trigger_count = 0.0;
        int32_t present = 0, vis = 1;
        CHECK(coin1 != SAGE_NULL_ENTITY);
        teleport_marble(&c, 0.0f, 0.5f, -3.0f, 0.0f, 0.0f, 0.0f);
        game_ticks(&c, 6);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.coins == 1.0);
        CHECK(sage_waka_field_get_bool(c.waka, "Coin", coin1, "collected", &present, NULL) == SAGE_OK);
        CHECK(sage_waka_field_get_f64(c.waka, "Coin", coin1, "trigger_count", &trigger_count, NULL) == SAGE_OK);
        CHECK(trigger_count == 1.0); /* repeated contact ticks did not re-award */
        CHECK(sage_waka_render_is_visible(c.waka, coin1, &vis) == WAKA_BIND_OK && vis == 0);
        (void)collected;
        /* Staying on the coin spot for 20 more ticks never awards again. */
        game_ticks(&c, 20);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.coins == 1.0);
        /* HUD frame changed (coin counter text). */
        sage_ui_update(c.ui, NULL, 640, 360, 0.016f);
        memset(ui_buf, 0, ui_buf_bytes);
        sage_ui_rasterize_rgba8(c.ui, ui_buf, 640, 360, 640 * 4);
        crc_b = 2166136261u;
        for (i = 0; i < (int)ui_buf_bytes; ++i) crc_b = (crc_b ^ ui_buf[i]) * 16777619u;
        CHECK(crc_b != crc_a);
        lit_after = 0u;
        for (i = 0; i < (int)(640u * 360u); ++i) {
            if (ui_buf[i * 4] > 10 || ui_buf[i * 4 + 1] > 10 || ui_buf[i * 4 + 2] > 10) lit_after++;
        }
        CHECK(lit_after > 1500u);
    }

    /* --- 6. Checkpoint + fall-out policy (preserve time & coins) --- */
    {
        double elapsed_before, coins_before, run_before;
        /* checkpoint_1 sits at z = -9.0, clear of coins and the boost pad. */
        teleport_marble(&c, 0.0f, 0.5f, -9.0f, 0.0f, 0.0f, 0.0f);
        game_ticks(&c, 6);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(near_f((float)snap.spawn_z, -9.0f, 0.1f));
        CHECK(strcmp(snap.message, "CHECKPOINT") == 0);
        elapsed_before = snap.elapsed;
        coins_before = snap.coins;
        run_before = snap.run_id;
        /* Drop far below the course. */
        teleport_marble(&c, 1.0f, -11.0f, 2.0f, 0.0f, -3.0f, 0.0f);
        game_tick(&c);
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(near_f(st.position_m[0], 0.0f, 0.05f));
        CHECK(near_f(st.position_m[2], -9.0f, 0.1f));
        CHECK(near_f(st.position_m[1], 0.5f, 0.08f));
        CHECK(fabsf(st.linear_velocity_mps[1]) < 0.5f);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.run_id == run_before);            /* same run */
        CHECK(snap.coins == coins_before);           /* coins preserved */
        CHECK(snap.elapsed >= elapsed_before);       /* elapsed preserved (still running) */
        CHECK(strcmp(snap.message, "FELL OUT - RESPAWNING") == 0);
        game_ticks(&c, 70);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(strcmp(snap.message, "") == 0);        /* brief message clears */
    }

    /* --- 7. Bumper: radial impulse, cooldown, one trigger, SFX --- */
    {
        SageEntity bumper2 = entity_by_scene_id(c.world, "bumper_2");
        double triggers = 0.0;
        uint64_t emitted_before = 0;
        sage_host3d_get_stats(c.host, &stats);
        emitted_before = stats.audio_events_emitted;
        CHECK(bumper2 != SAGE_NULL_ENTITY);
        /* Approach bumper_2 at (-1.8, ..., -16.5) from +x. Contacts are
         * processed by the script on the step after Jolt reports them. */
        teleport_marble(&c, -0.2f, 0.5f, -16.5f, -3.0f, 0.0f, 0.0f);
        for (i = 0; i < 40; ++i) {
            game_tick(&c);
            CHECK(sage_waka_field_get_f64(c.waka, "Bumper", bumper2, "trigger_count", &triggers, NULL) == SAGE_OK);
            if (triggers > 0.0) break;
        }
        CHECK(triggers == 1.0);
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        /* Script impulse (strength 30 / mass 5 => +6 m/s) dominates the
         * restitution bounce and points radially away from the pillar (+x). */
        CHECK(st.linear_velocity_mps[0] > 4.0f);
        CHECK(fabsf(st.linear_velocity_mps[2]) < 1.0f);
        /* Staying clear through the cooldown never re-triggers or re-sounds. */
        game_ticks(&c, 24);
        CHECK(sage_waka_field_get_f64(c.waka, "Bumper", bumper2, "trigger_count", &triggers, NULL) == SAGE_OK);
        CHECK(triggers == 1.0);
        sage_host3d_get_stats(c.host, &stats);
        CHECK(stats.audio_events_emitted == emitted_before + 1u);
    }

    /* --- 8. Boost pad: facing-relative impulse along -Z, boost state + SFX --- */
    {
        SageEntity boost = entity_by_scene_id(c.world, "boost_pad_1");
        double triggers = 0.0;
        uint64_t emitted_before = 0;
        sage_host3d_get_stats(c.host, &stats);
        emitted_before = stats.audio_events_emitted;
        CHECK(boost != SAGE_NULL_ENTITY);
        teleport_marble(&c, 0.0f, 0.5f, -35.0f, 0.0f, 0.0f, -1.5f);
        for (i = 0; i < 12; ++i) {
            game_tick(&c);
            CHECK(sage_waka_field_get_f64(c.waka, "BoostPad", boost, "trigger_count", &triggers, NULL) == SAGE_OK);
            if (triggers > 0.0) break;
        }
        CHECK(triggers == 1.0);
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(st.linear_velocity_mps[2] < -6.0f); /* boosted along facing (-Z) */
        CHECK(fabsf(st.linear_velocity_mps[0]) < 0.5f);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.boost == 1.0);
        /* Crossing the rest of the pad is one continuous contact: no re-boost,
         * no second trigger, no extra SFX. */
        game_ticks(&c, 14);
        CHECK(sage_waka_field_get_f64(c.waka, "BoostPad", boost, "trigger_count", &triggers, NULL) == SAGE_OK);
        CHECK(triggers == 1.0);
        sage_host3d_get_stats(c.host, &stats);
        CHECK(stats.audio_events_emitted == emitted_before + 1u);
        /* Fresh run before the platform/restart checks: an unsteered boosted
         * marble would otherwise roll on through the rest of the course. */
        set_key(&c, SAGE_KEY_R, 1);
        game_tick(&c);
        set_key(&c, SAGE_KEY_R, 0);
        game_ticks(&c, 3);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(strcmp(snap.phase, "countdown") == 0);
    }

    /* --- 9. Moving platform: oscillates and resets deterministically --- */
    {
        SageEntity plank1 = entity_by_scene_id(c.world, "bridge_plank_1");
        const SageTransform* tf;
        float min_x = 1e9f, max_x = -1e9f, first_x = 0.0f;
        CHECK(plank1 != SAGE_NULL_ENTITY);
        game_ticks(&c, 300);
        for (i = 0; i < 240; ++i) {
            game_tick(&c);
            tf = sage_ecs_transform_get(c.world, plank1);
            if (!tf) continue;
            if (tf->position_m[0] < min_x) min_x = tf->position_m[0];
            if (tf->position_m[0] > max_x) max_x = tf->position_m[0];
        }
        tf = sage_ecs_transform_get(c.world, plank1);
        first_x = tf ? tf->position_m[0] : 0.0f;
        CHECK(max_x - min_x > 2.0f); /* amplitude 1.2 => ~2.4 range */
        CHECK(max_x - min_x < 2.6f);
        CHECK(near_f(tf->position_m[1], -0.25f, 0.01f));
    }

    /* --- 10. R restart: fresh run, everything resets, HUD widgets stable --- */
    {
        double run_before = snap.run_id;
        SageEntity coin1 = entity_by_scene_id(c.world, "coin_01");
        int vis = 0;
        double starts_before;
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        starts_before = snap.runs_started;
        /* Press R: fresh run. */
        set_key(&c, SAGE_KEY_R, 1);
        game_tick(&c);
        set_key(&c, SAGE_KEY_R, 0);
        game_ticks(&c, 3);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.run_id == run_before + 1.0);
        CHECK(snap.runs_started == starts_before + 1.0);
        CHECK(strcmp(snap.phase, "countdown") == 0);
        CHECK(snap.coins == 0.0);
        CHECK(snap.elapsed == 0.0);
        CHECK(snap.boost == 0.0);
        CHECK(snap.spawn_z == 0.0);
        CHECK(snap.running == 0.0);
        CHECK(sage_waka_render_is_visible(c.waka, coin1, &vis) == WAKA_BIND_OK && vis == 1);
        {
            int32_t present = 1;
            CHECK(sage_waka_field_get_bool(c.waka, "Coin", coin1, "collected", &present, NULL) == SAGE_OK);
        }
        /* Marble is back at the start pad. */
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(near_f(st.position_m[0], 0.0f, 0.05f));
        CHECK(near_f(st.position_m[2], 0.0f, 0.05f));
        CHECK(near_f(st.position_m[1], 0.5f, 0.05f));
        /* HUD widget tree is reused after a restart (no orphaned widgets). */
        game_ticks(&c, 8);
        sage_ui_update(c.ui, NULL, 640, 360, 0.016f);
        {
            SageUiStats ust;
            sage_ui_get_stats(c.ui, &ust);
            widgets_after_restart = ust.active_widgets;
            CHECK(widgets_after_restart == widgets_countdown);
        }
    }

    /* --- 11. Repeated R during the countdown: no stuck lock, stale fibers gone --- */
    {
        fibers_before = sage_waka_fiber_count(c.waka);
        for (i = 0; i < 6; ++i) {
            set_key(&c, SAGE_KEY_R, 1);
            game_tick(&c);
            set_key(&c, SAGE_KEY_R, 0);
            game_ticks(&c, 5 + i);
        }
        game_ticks(&c, 4);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(strcmp(snap.phase, "countdown") == 0);
        /* The newest countdown completes and controls are unlocked. */
        wait_for_running(&c);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.running == 1.0);
        {
            float z0;
            const SageTransform* tf = sage_ecs_transform_get(c.world, c.marble);
            z0 = tf ? tf->position_m[2] : 0.0f;
            set_key(&c, SAGE_KEY_W, 1);
            game_ticks(&c, 45);
            set_key(&c, SAGE_KEY_W, 0);
            CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
            CHECK(st.position_m[2] < z0 - 0.5f); /* control works after R spam */
        }
        game_ticks(&c, 10);
        fibers_after = sage_waka_fiber_count(c.waka);
        /* Only the fixed set of long-lived fibers remains (no leaked run arms). */
        CHECK(fibers_after <= fibers_before + 1u);
    }

    /* --- 12. R during boost and during fall-out --- */
    {
        double run_before;
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        run_before = snap.run_id;
        /* Trigger the boost pad, then press R while the boost is active. */
        teleport_marble(&c, 0.0f, 0.5f, -35.0f, 0.0f, 0.0f, -1.5f);
        game_ticks(&c, 8);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.boost == 1.0);
        set_key(&c, SAGE_KEY_R, 1);
        game_tick(&c);
        set_key(&c, SAGE_KEY_R, 0);
        game_ticks(&c, 3);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.run_id == run_before + 1.0);
        CHECK(snap.boost == 0.0); /* boost cleaned up before the next run */
        CHECK(snap.coins == 0.0);
        wait_for_running(&c);
        game_ticks(&c, 30);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.running == 1.0);
        /* R immediately after a fall-out teleport (same tick). */
        run_before = snap.run_id;
        teleport_marble(&c, 0.0f, -11.0f, 0.0f, 0.0f, -2.0f, 0.0f);
        set_key(&c, SAGE_KEY_R, 1);
        game_tick(&c); /* script sees y < -10 and R in the same tick */
        set_key(&c, SAGE_KEY_R, 0);
        game_ticks(&c, 4);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(snap.run_id > run_before);
        CHECK(strcmp(snap.phase, "countdown") == 0);
        CHECK(near_f((float)snap.spawn_z, 0.0f, 0.05f));
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(near_f(st.position_m[1], 0.5f, 0.08f));
        wait_for_running(&c);
    }

    /* --- 13. Goal: completes once, freezes timer, summary until R --- */
    {
        double finish_time_a;
        int32_t present = 0;
        SageEntity goal = entity_by_scene_id(c.world, "goal_gate");
        double triggers = 0.0;
        uint64_t emitted_before;
        CHECK(goal != SAGE_NULL_ENTITY);
        sage_host3d_get_stats(c.host, &stats);
        emitted_before = stats.audio_events_emitted;
        teleport_marble(&c, 0.0f, 0.5f, -70.5f, 0.0f, 0.0f, -1.0f);
        game_ticks(&c, 4);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(strcmp(snap.phase, "finished") == 0);
        CHECK(snap.running == 0.0);
        finish_time_a = snap.finished_time;
        CHECK(finish_time_a > 0.0);
        CHECK(sage_waka_field_get_f64(c.waka, "GoalGate", goal, "trigger_count", &triggers, NULL) == SAGE_OK);
        CHECK(triggers == 1.0);
        CHECK(sage_waka_field_get_bool(c.waka, "GoalGate", goal, "completed", &present, NULL) == SAGE_OK);
        sage_host3d_get_stats(c.host, &stats);
        /* The goal SFX fires once; the goal-line coin ahead of the gate may be
         * collected in the same step (coin + goal = at most 2 events). */
        CHECK(stats.audio_events_emitted >= emitted_before + 1u);
        CHECK(stats.audio_events_emitted <= emitted_before + 2u);
        /* Timer frozen and controls locked while the summary is shown. */
        set_key(&c, SAGE_KEY_W, 1);
        game_ticks(&c, 40);
        set_key(&c, SAGE_KEY_W, 0);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(strcmp(snap.phase, "finished") == 0);
        CHECK(snap.elapsed == finish_time_a); /* timer frozen */
        CHECK(snap.runs_finished == 1.0);
        CHECK(sage_waka_field_get_f64(c.waka, "GoalGate", goal, "trigger_count", &triggers, NULL) == SAGE_OK);
        CHECK(triggers == 1.0); /* repeated contact ticks never re-complete */
        CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
        CHECK(st.position_m[2] > -75.0f && st.position_m[2] < -66.0f); /* stayed put */
        /* HUD summary visible: widget count grew (panel + lines). */
        sage_ui_update(c.ui, NULL, 640, 360, 0.016f);
        {
            SageUiStats ust;
            sage_ui_get_stats(c.ui, &ust);
            CHECK(ust.active_widgets > widgets_countdown);
        }
        /* R during the frozen summary starts a clean new run; goal re-arms. */
        set_key(&c, SAGE_KEY_R, 1);
        game_tick(&c);
        set_key(&c, SAGE_KEY_R, 0);
        game_ticks(&c, 4);
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        CHECK(strcmp(snap.phase, "countdown") == 0);
        CHECK(snap.elapsed == 0.0);
        CHECK(snap.finished_time == 0.0);
        CHECK(snap.best_time > 0.0);       /* best persists across runs */
        CHECK(snap.runs_finished == 1.0);
        CHECK(sage_waka_field_get_bool(c.waka, "GoalGate", goal, "completed", &present, NULL) == SAGE_OK);
        CHECK(present == 0); /* re-armed for the next run */
    }

    /* --- 14. Full scripted run: hold W from the start and finish the course --- */
    {
        double starts_before, finishes_before;
        double elapsed_finish = 0.0, coins_finish = 0.0;
        int completed = 0;
        probe_read(&c, &snap);
        game_tick(&c);
        probe_fill(&c, &snap);
        starts_before = snap.runs_started;
        finishes_before = snap.runs_finished;
        wait_for_running(&c);
        set_key(&c, SAGE_KEY_W, 1);
        for (i = 0; i < 60 * 40; ++i) {
            probe_read(&c, &snap);
            game_tick(&c);
            probe_fill(&c, &snap);
            if (strcmp(snap.phase, "finished") == 0) {
                completed = 1;
                elapsed_finish = snap.finished_time;
                coins_finish = snap.finish_coins;
                break;
            }
        }
        set_key(&c, SAGE_KEY_W, 0);
        if (!completed) {
            CHECK(sage_phys_body_get_state(c.phys, c.marble, &st) == SAGE_OK);
            fprintf(stderr, "  full run stalled at (%.2f, %.2f, %.2f) phase=%s\n",
                    st.position_m[0], st.position_m[1], st.position_m[2], snap.phase);
        }
        CHECK(completed == 1);
        CHECK(snap.runs_finished == finishes_before + 1.0);
        CHECK(snap.runs_started == starts_before); /* the run started by the last R */
        CHECK(elapsed_finish > 4.0 && elapsed_finish < 40.0);
        CHECK(coins_finish >= 6.0); /* center-line coins along the course */
        /* The best time persists from earlier runs (section 13's short run). */
        CHECK(snap.best_time > 0.0 && snap.best_time <= elapsed_finish);
        CHECK(strcmp(snap.best_text, "--:--.-") != 0);
        /* Replay with R; the second full run can complete again. */
        set_key(&c, SAGE_KEY_R, 1);
        game_tick(&c);
        set_key(&c, SAGE_KEY_R, 0);
        wait_for_running(&c);
        set_key(&c, SAGE_KEY_W, 1);
        completed = 0;
        for (i = 0; i < 60 * 40; ++i) {
            probe_read(&c, &snap);
            game_tick(&c);
            probe_fill(&c, &snap);
            if (strcmp(snap.phase, "finished") == 0) { completed = 1; break; }
        }
        set_key(&c, SAGE_KEY_W, 0);
        CHECK(completed == 1);
        CHECK(snap.runs_finished == finishes_before + 2.0);
        CHECK(snap.runs_started == starts_before + 1.0); /* R replay started a run */
        CHECK(snap.finish_coins >= 6.0);
    }

    CHECK(!sage_host3d_script_failed(c.host));
    free(ui_buf);
    sage_host3d_destroy(c.host);
    sage_ui_destroy(c.ui);
    sage_vfs_destroy(vfs);
}

/* =========================================================================
 * main
 * =========================================================================*/
static void test_missing_audio_resources(const char* pack_path) {
    /* A mixer too small for the host's placeholder stems fails boot
     * deliberately instead of silently dropping audio resources. */
    char dir[512];
    char name[128];
    const char* slash = strrchr(pack_path, '/');
    SageVfs* vfs;
    SageAudioConfig acfg;
    SageAudioMixer* tiny;
    SageHost3DConfig hcfg;
    SageHost3D* host;
    if (slash) {
        size_t n = (size_t)(slash - pack_path);
        if (n >= sizeof(dir)) return;
        memcpy(dir, pack_path, n);
        dir[n] = '\0';
        snprintf(name, sizeof(name), "%s", slash + 1);
    } else {
        snprintf(dir, sizeof(dir), ".");
        snprintf(name, sizeof(name), "%s", pack_path);
    }
    vfs = sage_vfs_stdio_create(dir, NULL);
    CHECK(vfs != NULL);
    if (!vfs) return;
    acfg = sage_audio_config_default();
    acfg.max_stems = 1u; /* the host registers 3 stems */
    tiny = sage_audio_mixer_create(&acfg);
    CHECK(tiny != NULL);
    hcfg = sage_host3d_config_default();
    hcfg.pack_name = name;
    hcfg.scene_vpath = "scenes/course_01";
    hcfg.app_id = "dev.sage.marble_course";
    hcfg.audio = tiny;
    host = sage_host3d_create(&hcfg, NULL);
    CHECK(host != NULL);
    if (host) {
        SageResult r = sage_host3d_boot(host, vfs, NULL);
        CHECK(r == SAGE_ERR_AUDIO);
        sage_host3d_destroy(host);
    }
    sage_audio_mixer_destroy(tiny);
    sage_vfs_destroy(vfs);
}

int main(int argc, char** argv) {
    const char* digest_path = argc > 1 ? argv[1] : NULL;
    const char* pack_path = argc > 2 ? argv[2] : NULL;
    const char* project_root = argc > 3 ? argv[3] : "MarbleCourse";

    if (argc > 1 && digest_path && digest_path[0] == '\0') digest_path = NULL;
    if (argc > 2 && pack_path && pack_path[0] == '\0') pack_path = NULL;
    if (!digest_path && getenv("SAGE_DIGEST")) digest_path = getenv("SAGE_DIGEST");
    if (!pack_path && getenv("SAGE_MARBLE_PACK")) pack_path = getenv("SAGE_MARBLE_PACK");
    if (!project_root && getenv("SAGE_MARBLE_PROJECT")) project_root = getenv("SAGE_MARBLE_PROJECT");

    if (digest_path && digest_path[0]) g_digest_text = load_text_file(digest_path, &g_digest_len);

    test_kinematic_platform();
    test_kinematic_platform_pushes();
    test_new_binding_semantics(digest_path, project_root);
    if (pack_path && pack_path[0] && g_digest_text) {
        test_missing_audio_resources(pack_path);
        test_host_game(pack_path, digest_path, project_root);
    } else {
        printf("sage_marble_game_test: skipping host pack tests (no pack)\n");
    }

    if (failures) {
        fprintf(stderr, "sage_marble_game_test: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("sage_marble_game_test: %d checks passed\n", checks);
    return 0;
}
