/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE standalone player boot logic. Pure ISO C99 over the runtime core; zero
 * editor / SDL / proprietary SDK code (relibc / KUMO safe). The desktop CLI and
 * console templates supply the SagePlatform and SageVfs.
 */
#include "sage/sage_player.h"

#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_phys.h"
#include "sage/sage_renderer.h"
#include "sage/sage_script.h"
#ifdef SAGE_PLAYER_WITH_WAKA
#include "sage/sage_waka.h"
#endif

#include <math.h>
#include <string.h>

typedef struct PlayerState {
    SageVfs* vfs;
    const char* pack_name;
    const char* scene_vpath;
    const char* script_vpath;
    const char* script_entry_fn;
    uint32_t max_frames;
    uint32_t frames;
    uint32_t entity_count;
    SageAssetManager* assets;
    SageScriptVm* vm;
#ifdef SAGE_PLAYER_WITH_WAKA
    SageWakaWorld* waka;
#endif
} PlayerState;

/* Deterministic Ink fragment shader: orthographic front projection of the
 * scene's render-bound entities as material-colored discs over a sky gradient.
 * Exercises the real ECS transform/binding views through the software renderer. */
static void player_shader(float out_rgba[4],
                          float frag_x, float frag_y,
                          float resolution_x, float resolution_y,
                          float time_seconds,
                          const SageRenderScene* scene,
                          const void* user_data) {
    const float ny = frag_y / resolution_y;
    float r = 0.08f + 0.05f * ny;
    float g = 0.10f + 0.06f * ny;
    float b = 0.16f + 0.10f * ny;
    const float ppm = resolution_x / 24.0f;
    const float sx = frag_x - 0.5f * resolution_x;
    const float sy = frag_y - 0.5f * resolution_y;
    uint32_t i, j;

    (void)time_seconds;
    (void)user_data;

    for (i = 0u; i < scene->transform_count; ++i) {
        const SageEntity entity = scene->transform_entities[i];
        const SageTransform* t = &scene->transforms[i];
        const SageRenderBinding* binding = NULL;
        float ex, ey, rad, dx, dy;
        for (j = 0u; j < scene->binding_count; ++j) {
            if (scene->binding_entities[j] == entity) {
                binding = &scene->bindings[j];
                break;
            }
        }
        if (!binding) continue;
        ex = t->position_m[0] * ppm;
        ey = -t->position_m[1] * ppm;
        rad = (t->scale[0] > 0.0f ? t->scale[0] : 1.0f) * ppm;
        dx = sx - ex;
        dy = sy - ey;
        if (dx * dx + dy * dy <= rad * rad) {
            switch (binding->material_id) {
                case 1u: r = 0.90f; g = 0.45f; b = 0.20f; break;
                case 2u: r = 0.30f; g = 0.65f; b = 0.85f; break;
                case 3u: r = 0.55f; g = 0.80f; b = 0.45f; break;
                default: r = 0.80f; g = 0.78f; b = 0.72f; break;
            }
        }
    }
    out_rgba[0] = r;
    out_rgba[1] = g;
    out_rgba[2] = b;
    out_rgba[3] = 1.0f;
}

static void player_script_system(SageWorld* world, const SageSystemContext* ctx, void* ud) {
    PlayerState* st = (PlayerState*)ud;
    (void)world;
    if (st->vm) sage_script_tick(st->vm, ctx->delta_seconds);
}

static SageResult player_init(SageApp* app, void* user_data) {
    PlayerState* st = (PlayerState*)user_data;
    SageAssetManagerConfig mcfg = sage_asset_manager_config_default();
    SageAssetHandle h_scene = SAGE_ASSET_INVALID_HANDLE;
    const uint8_t* scene_bytes = NULL;
    size_t scene_size = 0u;
    uint32_t restored = 0u;

    mcfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&mcfg, NULL);
    if (!st->assets) return SAGE_ERR_NOMEM;
    if (sage_asset_mount_pack(st->assets, st->vfs, st->pack_name) != SAGE_OK)
        return SAGE_ERR_NOT_FOUND;

    if (sage_asset_load(st->assets, st->scene_vpath, SAGE_ASSET_SCENE, &h_scene) != SAGE_OK ||
        sage_asset_get_blob(st->assets, h_scene, &scene_bytes, &scene_size) != SAGE_OK)
        return SAGE_ERR_NOT_FOUND;
    if (sage_scene_deserialize(scene_bytes, scene_size,
                               sage_app_world(app), sage_app_physics(app), &restored) != SAGE_OK)
        return SAGE_ERR_ARGUMENT;
    st->entity_count = restored;

    if (st->script_vpath) {
        /* Startup scripts live in the pack; read through the SageVfs-backed asset
         * manager. Prefer compiled Waka SAGEWAK1 containers (SAGE_ASSET_SCRIPT = 15)
         * and fall back to legacy M11 SAGE_ASSET_BLOB scripts. */
        SageAssetHandle h_script = SAGE_ASSET_INVALID_HANDLE;
        const uint8_t* script_bytes = NULL;
        size_t script_size = 0u;
#ifdef SAGE_PLAYER_WITH_WAKA
        if (sage_asset_load(st->assets, st->script_vpath, SAGE_ASSET_SCRIPT, &h_script) == SAGE_OK &&
            sage_asset_get_blob(st->assets, h_script, &script_bytes, &script_size) == SAGE_OK &&
            script_size >= 16u && memcmp(script_bytes, SAGE_WAK1_MAGIC, 8u) == 0) {
            SageWakaConfig wcfg = sage_waka_config_default();
            char werr[128];
            SageAssetHandle h_assets = SAGE_ASSET_INVALID_HANDLE;
            const uint8_t* assets_bytes = NULL;
            size_t assets_size = 0u;
            uint64_t fid = 0u;
            werr[0] = '\0';
            wcfg.physics = sage_app_physics(app);
            wcfg.register_fixed_system = 1;
            st->waka = sage_waka_create(sage_app_world(app), &wcfg);
            if (!st->waka) return SAGE_ERR_NOMEM;
            if (sage_asset_load(st->assets, "scripts/@assets", SAGE_ASSET_SCRIPT, &h_assets) == SAGE_OK &&
                sage_asset_get_blob(st->assets, h_assets, &assets_bytes, &assets_size) == SAGE_OK &&
                assets_size >= 16u && memcmp(assets_bytes, SAGE_WAK1_MAGIC, 8u) == 0) {
                if (sage_waka_load_container(st->waka, "@assets", assets_bytes, assets_size, werr, sizeof(werr)) != SAGE_OK)
                    return SAGE_ERR_ARGUMENT;
            }
            if (sage_waka_load_container(st->waka, "startup", script_bytes, script_size, werr, sizeof(werr)) != SAGE_OK)
                return SAGE_ERR_ARGUMENT;
            fid = sage_waka_spawn(st->waka, SAGE_NULL_ENTITY, "startup", st->script_entry_fn, werr, sizeof(werr));
            if (fid == 0u && strcmp(st->script_entry_fn, SAGE_PLAYER_DEFAULT_SCRIPT_ENTRY) == 0) {
                fid = sage_waka_spawn(st->waka, SAGE_NULL_ENTITY, "startup", "on_spawn", werr, sizeof(werr));
            }
            if (fid == 0u) {
                fid = sage_waka_spawn(st->waka, SAGE_NULL_ENTITY, "startup", NULL, werr, sizeof(werr));
            }
            if (fid == 0u) return SAGE_ERR_NOT_FOUND;
        } else
#endif
        {
            char* source = NULL;
            if (sage_asset_load(st->assets, st->script_vpath, SAGE_ASSET_BLOB, &h_script) != SAGE_OK ||
                sage_asset_get_blob(st->assets, h_script, &script_bytes, &script_size) != SAGE_OK)
                return SAGE_ERR_NOT_FOUND;
            source = (char*)sage_alloc(NULL, script_size + 1u);
            if (!source) return SAGE_ERR_NOMEM;
            memcpy(source, script_bytes, script_size);
            source[script_size] = '\0';

            st->vm = sage_script_vm_create(NULL, NULL);
            if (!st->vm) { sage_free(NULL, source); return SAGE_ERR_NOMEM; }
            if (sage_script_load_source(st->vm, "startup", source) != SAGE_OK) {
                sage_free(NULL, source);
                return SAGE_ERR_ARGUMENT;
            }
            sage_free(NULL, source);
            if (sage_script_spawn_fiber(st->vm, st->script_entry_fn) == 0u)
                return SAGE_ERR_NOT_FOUND;
            if (sage_ecs_system_register(sage_app_world(app), SAGE_PHASE_FIXED_UPDATE,
                                         player_script_system, st) != SAGE_OK)
                return SAGE_ERR_ARGUMENT;
        }
    }

    if (sage_renderer_set_shader(sage_app_renderer(app), player_shader, st) != SAGE_OK)
        return SAGE_ERR_RENDER;
    return SAGE_OK;
}

static void player_frame(SageApp* app, float delta_seconds, void* user_data) {
    PlayerState* st = (PlayerState*)user_data;
    (void)delta_seconds;
    st->frames++;
    if (st->max_frames > 0u && st->frames >= st->max_frames)
        sage_app_request_quit(app);
}

static void player_shutdown(SageApp* app, void* user_data) {
    PlayerState* st = (PlayerState*)user_data;
    (void)app;
#ifdef SAGE_PLAYER_WITH_WAKA
    if (st->waka) {
        sage_waka_destroy(st->waka);
        st->waka = NULL;
    }
#endif
    if (st->vm) {
        sage_script_vm_destroy(st->vm);
        st->vm = NULL;
    }
    if (st->assets) {
        sage_asset_manager_destroy(st->assets);
        st->assets = NULL;
    }
}

SageResult sage_player_run(SagePlatform* platform, const SagePlayerConfig* config) {
    PlayerState st;
    SageAppConfig acfg;
    SageApp* app;
    SageResult result;

    if (!platform || !config || !config->vfs || !config->pack_name)
        return SAGE_ERR_ARGUMENT;

    memset(&st, 0, sizeof(st));
    st.vfs = config->vfs;
    st.pack_name = config->pack_name;
    st.scene_vpath = config->scene_vpath ? config->scene_vpath : SAGE_PLAYER_DEFAULT_SCENE;
    st.script_vpath = config->script_vpath;
    st.script_entry_fn = config->script_entry_fn ? config->script_entry_fn
                                                 : SAGE_PLAYER_DEFAULT_SCRIPT_ENTRY;
    st.max_frames = config->max_frames;

    acfg = sage_app_config_default();
    acfg.width = config->width > 0 ? config->width : 320;
    acfg.height = config->height > 0 ? config->height : 180;
    acfg.title = "SAGE Player";
    acfg.enable_gpu = 0;      /* built-in software (Ink) renderer */
    acfg.enable_audio = 0;    /* minimal player: silent */
    acfg.enable_physics = 1;
    acfg.enable_default_hotkeys = 0;

    app = sage_app_create(platform, &acfg, NULL);
    if (!app) {
        /* app_create failed without taking ownership; consume the platform so
         * the contract is uniform: sage_player_run always consumes platform. */
        sage_platform_destroy(platform);
        return SAGE_ERR_RENDER;
    }

    result = sage_app_run(app, player_init, player_frame, player_shutdown, &st);

    if (config->out_golden_crc32) {
        int32_t fw = 0, fh = 0;
        const uint8_t* fb = sage_platform_headless_framebuffer(platform, &fw, &fh);
        *config->out_golden_crc32 =
            (fb && fw > 0 && fh > 0) ? sage_crc32(fb, (size_t)fw * (size_t)fh * 4u) : 0u;
    }
    if (config->out_entity_count) *config->out_entity_count = st.entity_count;

    /* sage_app_destroy consumes the platform (the app owns it). */
    sage_app_destroy(app);
    return result;
}
