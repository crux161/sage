/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE 3D gameplay host core — see include/sage/sage_host3d.h.
 *
 * Pure C99; no window, GPU or platform implementation dependency.
 */
#include "sage/sage_host3d.h"

#include "sage/sage_audio.h"
#include "sage/sage_profile.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

const char* const SAGE_HOST3D_ACTION_JUMP = "jump";
const char* const SAGE_HOST3D_ACTION_RESTART = "restart";
const char* const SAGE_HOST3D_ACTION_ORBIT_LEFT = "orbit_left";
const char* const SAGE_HOST3D_ACTION_ORBIT_RIGHT = "orbit_right";
const char* const SAGE_HOST3D_AXIS_MOVE_X = "move_x";
const char* const SAGE_HOST3D_AXIS_MOVE_Y = "move_y";

typedef struct Host3DHook {
    char module[SAGE_HOST3D_PATH_CAPACITY];
    char fn[SAGE_HOST3D_FN_CAPACITY];
} Host3DHook;

typedef struct Host3DAttach {
    char schema[64];
    char module[SAGE_HOST3D_PATH_CAPACITY];
    char tag[64];
} Host3DAttach;

typedef struct Host3DAlias {
    char alias[64];
    char target[SAGE_HOST3D_PATH_CAPACITY];
} Host3DAlias;

/* Procedural placeholder PCM resources registered by the host (see header). */
enum {
    HOST_PCM_BASE = 0,
    HOST_PCM_PERCUSSION,
    HOST_PCM_BASS,
    HOST_PCM_COIN,
    HOST_PCM_BUMPER,
    HOST_PCM_BOOST,
    HOST_PCM_GOAL,
    HOST_PCM_COUNT
};

struct SageHost3D {
    SageHost3DConfig cfg;
    SageAllocator allocator;

    char pack_name[128];
    char scene_vpath[SAGE_HOST3D_PATH_CAPACITY];
    char app_id[128];
    char manifest_scene[SAGE_HOST3D_PATH_CAPACITY];
    int booted;
    int owns_world;
    int script_failed;
    SageResult last_result;
    char last_error[256];

    SageAssetManager* assets;
    SageWorld* world;
    SagePhysicsWorld* physics;
    SageWakaWorld* waka;
    SageActionMap* actions;
    SageWakaCamera camera;

    Host3DHook spawns[SAGE_HOST3D_MAX_HOOKS];
    uint32_t spawn_count;
    Host3DHook fixed_hooks[SAGE_HOST3D_MAX_HOOKS];
    uint32_t fixed_hook_count;
    Host3DAttach attaches[SAGE_HOST3D_MAX_ATTACH];
    uint32_t attach_count;
    Host3DAlias aliases[SAGE_HOST3D_MAX_ALIASES];
    uint32_t alias_count;

    /* Discovered SAGE_ASSET_SCRIPT entries, loaded in dependency order. */
    char script_paths[SAGE_HOST3D_MAX_SCRIPTS][SAGE_HOST3D_PATH_CAPACITY];
    uint32_t script_deps[SAGE_HOST3D_MAX_SCRIPTS]; /* bitmask over script indexes */
    uint32_t script_count;

    /* Lazy pure-Luau package modules discovered under pkg/. */
    char pkg_paths[SAGE_HOST3D_MAX_PACKAGES][SAGE_HOST3D_PATH_CAPACITY];
    uint32_t pkg_count;
    uint32_t package_count;

    /* Audio service (borrowed or host-owned) and procedural resources. */
    SageAudioMixer* audio;
    int owns_audio;
    float* pcm[HOST_PCM_COUNT];
    uint32_t pcm_frames[HOST_PCM_COUNT];
    SageAudioClip clips[HOST_PCM_COUNT];
    SageAudioBus bus_music;
    SageAudioBus bus_sfx;
    SageAudioStem stems[3];   /* 1=base, 2=percussion, 3=bass */
    SageAudioEvent events[4]; /* 1=coin, 2=bumper, 3=boost, 4=goal */
    uint32_t audio_ok;
    uint64_t audio_events_emitted;

    int fixed_registered;
    uint32_t component_count;
    uint64_t fixed_ticks;
    uint64_t contacts_queued;
};

/* =========================================================================
 * Error helpers
 * =========================================================================*/
static void host_clear_error(SageHost3D* h) {
    h->last_result = SAGE_OK;
    h->last_error[0] = '\0';
}

static SageResult host_fail(SageHost3D* h, SageResult result, const char* fmt, ...) {
    va_list ap;
    h->last_result = result;
    va_start(ap, fmt);
    vsnprintf(h->last_error, sizeof(h->last_error), fmt, ap);
    va_end(ap);
    if (h->cfg.verbose) {
        sage_log(SAGE_LOG_WARN, "host3d", h->last_error);
    }
    return result;
}

static SageResult host_map(SageHost3D* h, SageResult r, const char* what) {
    if (r == SAGE_OK) return SAGE_OK;
    return host_fail(h, r, "%s failed (%d)", what, (int)r);
}

static void copy_path(char* dst, size_t cap, const char* src) {
    size_t len;
    if (!dst || cap == 0u) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    len = strlen(src);
    if (len >= cap) len = cap - 1u;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* =========================================================================
 * Config
 * =========================================================================*/
SageHost3DConfig sage_host3d_config_default(void) {
    SageHost3DConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.fixed_step_seconds = 1.0 / 60.0;
    cfg.max_entities = 512u;
    return cfg;
}

/* =========================================================================
 * Manifest parsing
 * =========================================================================*/
static char* trim_span(char* s) {
    char* end;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
    end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
        *--end = '\0';
    }
    return s;
}

static SageResult parse_hook(SageHost3D* h, const char* value, Host3DHook* out, const char* key) {
    const char* colon = strchr(value, ':');
    size_t mlen;
    if (!colon || colon == value || colon[1] == '\0' || strchr(colon + 1, ':') != NULL) {
        return host_fail(h, SAGE_ERR_ARGUMENT, "manifest %s entry must be module:function (got '%s')", key, value);
    }
    mlen = (size_t)(colon - value);
    if (mlen >= SAGE_HOST3D_PATH_CAPACITY || strlen(colon + 1) >= SAGE_HOST3D_FN_CAPACITY) {
        return host_fail(h, SAGE_ERR_LIMIT, "manifest %s entry is too long", key);
    }
    memset(out, 0, sizeof(*out));
    memcpy(out->module, value, mlen);
    out->module[mlen] = '\0';
    copy_path(out->fn, sizeof(out->fn), colon + 1);
    return SAGE_OK;
}

static SageResult parse_attach(SageHost3D* h, const char* value, Host3DAttach* out) {
    const char* c1 = strchr(value, ':');
    const char* c2;
    size_t l1, l2, l3;
    if (!c1) return host_fail(h, SAGE_ERR_ARGUMENT, "manifest attach entry must be schema:module:tag");
    c2 = strchr(c1 + 1, ':');
    if (!c2 || strchr(c2 + 1, ':') != NULL) {
        return host_fail(h, SAGE_ERR_ARGUMENT, "manifest attach entry must be schema:module:tag (got '%s')", value);
    }
    l1 = (size_t)(c1 - value);
    l2 = (size_t)(c2 - (c1 + 1));
    l3 = strlen(c2 + 1);
    if (l1 == 0u || l2 == 0u || l3 == 0u || l1 >= sizeof(out->schema) ||
        l2 >= sizeof(out->module) || l3 >= sizeof(out->tag)) {
        return host_fail(h, SAGE_ERR_LIMIT, "manifest attach entry is empty or too long");
    }
    memset(out, 0, sizeof(*out));
    memcpy(out->schema, value, l1);
    memcpy(out->module, c1 + 1, l2);
    memcpy(out->tag, c2 + 1, l3);
    return SAGE_OK;
}

static SageResult parse_alias(SageHost3D* h, const char* value, Host3DAlias* out) {
    const char* col = strchr(value, ':');
    size_t la, lt;
    if (!col || value[0] != '@') {
        return host_fail(h, SAGE_ERR_ARGUMENT, "manifest alias entry must be @name:module (got '%s')", value);
    }
    la = (size_t)(col - value);
    lt = strlen(col + 1);
    if (la >= sizeof(out->alias) || lt == 0u || lt >= sizeof(out->target)) {
        return host_fail(h, SAGE_ERR_LIMIT, "manifest alias entry is empty or too long");
    }
    memset(out, 0, sizeof(*out));
    memcpy(out->alias, value, la);
    memcpy(out->target, col + 1, lt);
    return SAGE_OK;
}

static SageResult parse_manifest(SageHost3D* h, const char* text, size_t size) {
    char line[512];
    size_t pos = 0u;
    int saw_version = 0;

    while (pos < size) {
        size_t line_len = 0u;
        char* s;
        char* eq;
        while (pos < size && text[pos] != '\n') {
            if (line_len + 1u < sizeof(line)) line[line_len++] = text[pos];
            ++pos;
        }
        if (pos < size) ++pos; /* consume '\n' */
        line[line_len] = '\0';
        s = trim_span(line);
        if (s[0] == '\0' || s[0] == '#') continue;
        eq = strchr(s, '=');
        if (!eq) {
            return host_fail(h, SAGE_ERR_ARGUMENT, "manifest line is not key=value: '%s'", s);
        }
        *eq = '\0';
        {
            char* key = trim_span(s);
            char* value = trim_span(eq + 1);
            if (strcmp(key, "manifest_version") == 0) {
                if (strcmp(value, "1") != 0) {
                    return host_fail(h, SAGE_ERR_ARGUMENT, "unsupported manifest_version '%s'", value);
                }
                saw_version = 1;
            } else if (strcmp(key, "app_id") == 0) {
                if (h->cfg.app_id && h->cfg.app_id[0] && strcmp(h->cfg.app_id, value) != 0) {
                    return host_fail(h, SAGE_ERR_ARGUMENT,
                                     "app id mismatch: host asked for '%s', pack manifest declares '%s'",
                                     h->cfg.app_id, value);
                }
                if (!h->app_id[0]) copy_path(h->app_id, sizeof(h->app_id), value);
            } else if (strcmp(key, "scene") == 0) {
                copy_path(h->manifest_scene, sizeof(h->manifest_scene), value);
            } else if (strcmp(key, "spawn") == 0) {
                if (h->spawn_count >= SAGE_HOST3D_MAX_HOOKS) {
                    return host_fail(h, SAGE_ERR_LIMIT, "manifest declares too many spawn entries");
                }
                if (parse_hook(h, value, &h->spawns[h->spawn_count], key) != SAGE_OK) return h->last_result;
                h->spawn_count++;
            } else if (strcmp(key, "fixed") == 0) {
                if (h->fixed_hook_count >= SAGE_HOST3D_MAX_HOOKS) {
                    return host_fail(h, SAGE_ERR_LIMIT, "manifest declares too many fixed entries");
                }
                if (parse_hook(h, value, &h->fixed_hooks[h->fixed_hook_count], key) != SAGE_OK) return h->last_result;
                h->fixed_hook_count++;
            } else if (strcmp(key, "attach") == 0) {
                if (h->attach_count >= SAGE_HOST3D_MAX_ATTACH) {
                    return host_fail(h, SAGE_ERR_LIMIT, "manifest declares too many attach entries");
                }
                if (parse_attach(h, value, &h->attaches[h->attach_count]) != SAGE_OK) return h->last_result;
                h->attach_count++;
            } else if (strcmp(key, "alias") == 0) {
                if (h->alias_count >= SAGE_HOST3D_MAX_ALIASES) {
                    return host_fail(h, SAGE_ERR_LIMIT, "manifest declares too many alias entries");
                }
                if (parse_alias(h, value, &h->aliases[h->alias_count]) != SAGE_OK) return h->last_result;
                h->alias_count++;
            } else {
                return host_fail(h, SAGE_ERR_ARGUMENT, "unknown manifest key '%s'", key);
            }
        }
    }
    if (!saw_version) {
        return host_fail(h, SAGE_ERR_ARGUMENT, "manifest is missing manifest_version");
    }
    return SAGE_OK;
}

/* =========================================================================
 * Script discovery and dependency-ordered loading
 * =========================================================================*/
static uint32_t host_le32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t host_le64(const unsigned char* p) {
    return (uint64_t)host_le32(p) | ((uint64_t)host_le32(p + 4) << 32);
}

/* Finds a SAGEWAK1 chunk payload by tag; returns NULL when absent. */
static const unsigned char* host_container_chunk(const unsigned char* b, size_t size,
                                                 const char tag[4], size_t* out_len) {
    uint32_t count, i;
    if (!b || size < 16u || memcmp(b, "SAGEWAK1", 8u) != 0) return NULL;
    count = host_le32(b + 12u);
    if (count > 8u || size < 16u + (size_t)count * 24u) return NULL;
    for (i = 0u; i < count; ++i) {
        const unsigned char* e = b + 16u + (size_t)i * 24u;
        uint64_t off = host_le64(e + 8u);
        uint64_t len = host_le64(e + 16u);
        if (memcmp(e, tag, 4u) != 0) continue;
        if (off > size || len > size - (size_t)off || len == 0u) return NULL;
        if (out_len) *out_len = (size_t)len;
        return b + (size_t)off;
    }
    return NULL;
}

typedef struct ScriptDiscovery {
    SageHost3D* host;
    uint32_t total_scripts;
} ScriptDiscovery;

static int script_entry_cb(const SageAssetPackEntryInfo* info, void* user_data) {
    ScriptDiscovery* d = (ScriptDiscovery*)user_data;
    SageHost3D* h = d->host;
    if (info->asset_type != SAGE_ASSET_SCRIPT) return 0;
    if (strncmp(info->path, "scripts/", 8u) != 0) return 0;
    if (d->total_scripts >= SAGE_HOST3D_MAX_SCRIPTS) return 1; /* stop: limit */
    copy_path(h->script_paths[d->total_scripts], SAGE_HOST3D_PATH_CAPACITY, info->path);
    d->total_scripts++;
    return 0;
}

static int host_script_index(const SageHost3D* h, const char* module_name) {
    uint32_t i;
    for (i = 0u; i < h->script_count; ++i) {
        if (strcmp(h->script_paths[i], module_name) == 0) return (int)i;
    }
    return -1;
}

/* Strips a source extension from a DEPS path and maps it onto a script index. */
static int host_dep_script_index(const SageHost3D* h, const char* path, size_t len) {
    char name[SAGE_HOST3D_PATH_CAPACITY];
    static const char* const kExts[3] = { ".waka", ".luau", ".lua" };
    size_t k;
    if (len >= sizeof(name)) return -1;
    memcpy(name, path, len);
    name[len] = '\0';
    for (k = 0u; k < 3u; ++k) {
        size_t el = strlen(kExts[k]);
        if (len > el && strcmp(name + len - el, kExts[k]) == 0) {
            name[len - el] = '\0';
            break;
        }
    }
    return host_script_index(h, name);
}

/* Scans the container's DEPS chunk (JSON array of {"path":"..."}) for script
 * dependencies and fills the per-script bitmask. */
static void host_scan_deps(SageHost3D* h, uint32_t index,
                           const unsigned char* bytes, size_t size) {
    size_t dlen = 0u;
    const unsigned char* deps = host_container_chunk(bytes, size, "DEPS", &dlen);
    const char* p;
    const char* end;
    if (!deps) return;
    p = (const char*)deps;
    end = p + dlen;
    while (p + 10 <= end) {
        if (memcmp(p, "\"path\":\"", 8u) == 0) {
            const char* path = p + 8u;
            const char* q = path;
            while (q < end && *q != '"') ++q;
            if (q >= end) break;
            {
                int dep = host_dep_script_index(h, path, (size_t)(q - path));
                if (dep >= 0 && dep != (int)index) {
                    h->script_deps[index] |= (1u << (uint32_t)dep);
                }
            }
            p = q + 1;
        } else {
            ++p;
        }
    }
}

static SageResult host_load_scripts(SageHost3D* h) {
    ScriptDiscovery disc;
    uint32_t i;
    uint32_t remaining;
    uint32_t loaded_mask = 0u;
    const unsigned char* bytes[SAGE_HOST3D_MAX_SCRIPTS];
    size_t sizes[SAGE_HOST3D_MAX_SCRIPTS];
    SageAssetHandle handles[SAGE_HOST3D_MAX_SCRIPTS];

    disc.host = h;
    disc.total_scripts = 0u;
    (void)sage_asset_enumerate_entries(h->assets, UINT32_MAX, script_entry_cb, &disc);
    h->script_count = disc.total_scripts;
    if (h->script_count >= SAGE_HOST3D_MAX_SCRIPTS) {
        return host_fail(h, SAGE_ERR_LIMIT, "pack has more than %u scripts/ entries",
                         (unsigned)SAGE_HOST3D_MAX_SCRIPTS);
    }
    if (h->cfg.verbose) {
        sage_log(SAGE_LOG_INFO, "host3d", "discovered scripts under scripts/");
    }

    for (i = 0u; i < h->script_count; ++i) {
        h->script_deps[i] = 0u;
        handles[i] = SAGE_ASSET_INVALID_HANDLE;
        bytes[i] = NULL;
        sizes[i] = 0u;
        if (sage_asset_load(h->assets, h->script_paths[i], SAGE_ASSET_SCRIPT, &handles[i]) != SAGE_OK ||
            sage_asset_get_blob(h->assets, handles[i], &bytes[i], &sizes[i]) != SAGE_OK ||
            !bytes[i] || sizes[i] < 16u) {
            return host_fail(h, SAGE_ERR_NOT_FOUND, "script asset '%s' is missing or unreadable", h->script_paths[i]);
        }
        host_scan_deps(h, i, bytes[i], sizes[i]);
    }

    /* Dependency order: load leaves first so relative require() finds modules. */
    remaining = h->script_count;
    while (remaining > 0u) {
        int progressed = 0;
        for (i = 0u; i < h->script_count; ++i) {
            char err[256];
            SageResult r;
            if (loaded_mask & (1u << i)) continue;
            if ((h->script_deps[i] & ~loaded_mask) != 0u) continue;
            err[0] = '\0';
            r = sage_waka_load_container(h->waka, h->script_paths[i], bytes[i], sizes[i], err, sizeof(err));
            if (r != SAGE_OK) {
                return host_fail(h, SAGE_ERR_ARGUMENT, "script '%s' failed to load: %s",
                                 h->script_paths[i], err[0] ? err : "unknown error");
            }
            loaded_mask |= (1u << i);
            remaining--;
            progressed = 1;
            if (h->cfg.verbose) {
                sage_log(SAGE_LOG_INFO, "host3d", h->script_paths[i]);
            }
        }
        if (!progressed) {
            return host_fail(h, SAGE_ERR_ARGUMENT, "script dependency cycle or missing dependency");
        }
    }
    return SAGE_OK;
}

/* =========================================================================
 * Actions / fixed-tick system
 * =========================================================================*/
/* =========================================================================
 * Lazy pure-Luau package registration (pkg/ SAGE_ASSET_SCRIPT entries)
 * =========================================================================*/
static const char* const kHostPackageAliases[12][2] = {
    { "@pkg/@jsdotlua/luau-polyfill", "luau_polyfill.luau" },
    { "@pkg/@jsdotlua/promise", "promise.luau" },
    { "@pkg/@jsdotlua/shared", "shared/init.luau" },
    { "@pkg/@jsdotlua/scheduler", "scheduler/init.luau" },
    { "@pkg/@jsdotlua/react", "react/init.luau" },
    { "@pkg/@jsdotlua/react-reconciler", "react-reconciler/init.luau" },
    { "@pkg/@waka/react-ui", "react-ui/init.luau" },
    { "@pkg/@waka/ui-motion", "ui-motion/init.luau" },
    { "@pkg/@waka/ui-nav", "ui-nav/init.luau" },
    { "@pkg/@waka/ui-kit", "ui-kit/init.luau" },
    { "@pkg/@waka/ui-shell", "ui-shell/init.luau" },
    { "@pkg/@waka/save", "save/init.luau" }
};

static int host_pkg_entry_cb(const SageAssetPackEntryInfo* info, void* user_data) {
    SageHost3D* h = (SageHost3D*)user_data;
    if (info->asset_type != SAGE_ASSET_SCRIPT) return 0;
    if (strncmp(info->path, "pkg/", 4u) != 0) return 0;
    if (h->pkg_count >= SAGE_HOST3D_MAX_PACKAGES) return 1;
    copy_path(h->pkg_paths[h->pkg_count], SAGE_HOST3D_PATH_CAPACITY, info->path);
    h->pkg_count++;
    return 0;
}

static SageResult host_register_packages(SageHost3D* h) {
    uint32_t i, k;
    h->pkg_count = 0u;
    (void)sage_asset_enumerate_entries(h->assets, UINT32_MAX, host_pkg_entry_cb, h);
    if (h->pkg_count == 0u) return SAGE_OK;
    if (sage_waka_enable_package_shims(h->waka) != SAGE_OK) {
        return host_fail(h, SAGE_ERR_ARGUMENT, "package shim installation failed");
    }
    for (k = 0u; k < 12u; ++k) {
        if (sage_waka_add_module_alias(h->waka, kHostPackageAliases[k][0],
                                       kHostPackageAliases[k][1]) != SAGE_OK) {
            return host_fail(h, SAGE_ERR_ARGUMENT, "package alias '%s' failed",
                             kHostPackageAliases[k][0]);
        }
    }
    for (i = 0u; i < h->pkg_count; ++i) {
        SageAssetHandle handle = SAGE_ASSET_INVALID_HANDLE;
        const uint8_t* bytes = NULL;
        size_t size = 0u;
        char vname[SAGE_HOST3D_PATH_CAPACITY];
        char err[256];
        size_t len;
        if (sage_asset_load(h->assets, h->pkg_paths[i], SAGE_ASSET_SCRIPT, &handle) != SAGE_OK ||
            sage_asset_get_blob(h->assets, handle, &bytes, &size) != SAGE_OK ||
            !bytes || size < 16u) {
            return host_fail(h, SAGE_ERR_NOT_FOUND, "package asset '%s' is unreadable", h->pkg_paths[i]);
        }
        copy_path(vname, sizeof(vname), h->pkg_paths[i] + 4u); /* strip pkg/ */
        len = strlen(vname);
        if (len >= 4u && strcmp(vname + len - 4u, ".wak") == 0) {
            copy_path(vname + len - 4u, sizeof(vname) - (len - 4u), ".luau");
        }
        err[0] = '\0';
        if (sage_waka_register_module_container(h->waka, vname, bytes, size, err, sizeof(err)) != SAGE_OK) {
            return host_fail(h, SAGE_ERR_ARGUMENT, "package module '%s' registration failed: %s",
                             vname, err[0] ? err : "unknown error");
        }
    }
    h->package_count = h->pkg_count;
    if (h->cfg.verbose) sage_log(SAGE_LOG_INFO, "host3d", "registered pkg/ package modules");
    return SAGE_OK;
}

/* =========================================================================
 * Procedural audio resources (deterministic placeholder clips)
 * =========================================================================*/
#define HOST_TWO_PI 6.283185307179586

static float host_hash_noise(uint32_t i) {
    uint32_t x = i * 2654435761u + 0x9E3779B9u;
    x ^= x >> 15;
    x *= 2246822519u;
    x ^= x >> 13;
    return (float)((int32_t)x) * (1.0f / 2147483648.0f);
}

/* Loop-safe sine: frequency rounded to an integer number of cycles over the clip. */
static float host_loop_sine(double freq_hz, double duration_s, double t) {
    double cycles = floor(freq_hz * duration_s + 0.5);
    double w = HOST_TWO_PI * cycles / duration_s;
    return (float)sin(w * t);
}

static void host_synth_base(float* out, uint32_t frames, uint32_t rate) {
    double dur = (double)frames / (double)rate;
    uint32_t i;
    for (i = 0u; i < frames; ++i) {
        double t = (double)i / (double)rate;
        float pad = 0.11f * host_loop_sine(131.0, dur, t) + 0.09f * host_loop_sine(196.0, dur, t) +
                    0.08f * host_loop_sine(262.0, dur, t) + 0.06f * host_loop_sine(330.0, dur, t);
        float trem = 0.85f + 0.15f * host_loop_sine(0.5, dur, t);
        out[i] = pad * trem;
    }
}

static void host_synth_percussion(float* out, uint32_t frames, uint32_t rate) {
    double dur = (double)frames / (double)rate;
    double beat = dur / 4.0;
    uint32_t i;
    for (i = 0u; i < frames; ++i) {
        double t = (double)i / (double)rate;
        double ph = fmod(t, beat);
        float env = (float)exp(-ph / 0.045);
        float tick = 0.5f * host_hash_noise(i) + 0.35f * (float)sin(HOST_TWO_PI * 180.0 * ph);
        out[i] = (ph < 0.25) ? env * tick * 0.55f : 0.0f;
    }
}

static void host_synth_bass(float* out, uint32_t frames, uint32_t rate) {
    static const double kFreq[4] = { 110.0, 110.0, 87.3, 98.0 };
    double dur = (double)frames / (double)rate;
    double beat = dur / 4.0;
    uint32_t i;
    for (i = 0u; i < frames; ++i) {
        double t = (double)i / (double)rate;
        double ph = fmod(t, beat);
        int b = (int)(t / beat);
        double f;
        float env;
        float v;
        if (b < 0) b = 0;
        if (b > 3) b = 3;
        f = kFreq[b];
        env = (float)(exp(-ph / 0.22) * (0.65 + 0.35 * exp(-ph / 0.03)));
        v = (float)(sin(HOST_TWO_PI * f * ph) + 0.3 * sin(HOST_TWO_PI * 2.0 * f * ph));
        out[i] = v * env * 0.24f;
    }
}

static void host_synth_coin(float* out, uint32_t frames, uint32_t rate) {
    uint32_t i;
    for (i = 0u; i < frames; ++i) {
        double t = (double)i / (double)rate;
        double f = (t < 0.05) ? 987.8 : 1318.5;
        double amp = (t < 0.003) ? (t / 0.003) : 1.0;
        out[i] = (float)(sin(HOST_TWO_PI * f * t) * exp(-t / 0.07) * amp * 0.30);
    }
}

static void host_synth_bumper(float* out, uint32_t frames, uint32_t rate) {
    uint32_t i;
    for (i = 0u; i < frames; ++i) {
        double t = (double)i / (double)rate;
        double v = sin(HOST_TWO_PI * 140.0 * t) + 0.4 * sin(HOST_TWO_PI * 280.0 * t);
        out[i] = (float)(v * exp(-t / 0.055) * 0.45);
    }
}

static void host_synth_boost(float* out, uint32_t frames, uint32_t rate) {
    uint32_t i;
    double dur = (double)frames / (double)rate;
    for (i = 0u; i < frames; ++i) {
        double t = (double)i / (double)rate;
        double phase = HOST_TWO_PI * (200.0 * t + 250.0 * t * t / dur);
        double amp = (t < 0.02) ? (t / 0.02) : 1.0;
        float v = (float)sin(phase) + 0.15f * host_hash_noise(i);
        out[i] = v * (float)(amp * exp(-t / 0.25) * 0.30);
    }
}

static void host_synth_goal(float* out, uint32_t frames, uint32_t rate) {
    static const double kFreq[4] = { 523.25, 659.25, 783.99, 1046.5 };
    static const double kStart[4] = { 0.0, 0.12, 0.24, 0.40 };
    uint32_t i, k;
    for (i = 0u; i < frames; ++i) {
        double t = (double)i / (double)rate;
        double v = 0.0;
        for (k = 0u; k < 4u; ++k) {
            if (t >= kStart[k]) {
                double tn = t - kStart[k];
                v += sin(HOST_TWO_PI * kFreq[k] * tn) * exp(-tn / 0.18) * 0.26;
            }
        }
        out[i] = (float)v;
    }
}

static SageResult host_audio_clip(SageHost3D* h, int slot, double seconds, uint32_t rate,
                                  void (*synth)(float*, uint32_t, uint32_t), SageAudioClip* out) {
    uint32_t frames = (uint32_t)(seconds * (double)rate + 0.5);
    float* buf;
    if (frames == 0u) return host_fail(h, SAGE_ERR_ARGUMENT, "audio clip has zero length");
    buf = (float*)h->allocator.alloc((size_t)frames * sizeof(float), h->allocator.user_data);
    if (!buf) return host_fail(h, SAGE_ERR_NOMEM, "audio clip allocation failed");
    synth(buf, frames, rate);
    h->pcm[slot] = buf;
    h->pcm_frames[slot] = frames;
    if (sage_audio_clip_register(h->audio, buf, frames, 1u, out) != SAGE_OK) {
        return host_fail(h, SAGE_ERR_AUDIO, "audio clip %d registration failed", slot);
    }
    return SAGE_OK;
}

static SageResult host_init_audio(SageHost3D* h) {
    uint32_t rate;
    uint32_t i;
    if (!h->audio) return host_fail(h, SAGE_ERR_AUDIO, "no audio mixer available");
    rate = sage_audio_sample_rate(h->audio);
    if (rate == 0u) rate = 48000u;

    if (host_audio_clip(h, HOST_PCM_BASE, 2.0, rate, host_synth_base, &h->clips[HOST_PCM_BASE]) != SAGE_OK ||
        host_audio_clip(h, HOST_PCM_PERCUSSION, 2.0, rate, host_synth_percussion, &h->clips[HOST_PCM_PERCUSSION]) != SAGE_OK ||
        host_audio_clip(h, HOST_PCM_BASS, 2.0, rate, host_synth_bass, &h->clips[HOST_PCM_BASS]) != SAGE_OK ||
        host_audio_clip(h, HOST_PCM_COIN, 0.16, rate, host_synth_coin, &h->clips[HOST_PCM_COIN]) != SAGE_OK ||
        host_audio_clip(h, HOST_PCM_BUMPER, 0.22, rate, host_synth_bumper, &h->clips[HOST_PCM_BUMPER]) != SAGE_OK ||
        host_audio_clip(h, HOST_PCM_BOOST, 0.35, rate, host_synth_boost, &h->clips[HOST_PCM_BOOST]) != SAGE_OK ||
        host_audio_clip(h, HOST_PCM_GOAL, 0.95, rate, host_synth_goal, &h->clips[HOST_PCM_GOAL]) != SAGE_OK) {
        return h->last_result;
    }
    if (sage_audio_bus_create(h->audio, "music", &h->bus_music) != SAGE_OK ||
        sage_audio_bus_create(h->audio, "sfx", &h->bus_sfx) != SAGE_OK) {
        return host_fail(h, SAGE_ERR_AUDIO, "audio bus registration failed");
    }
    {
        static const char* const kStemNames[3] = { "base", "percussion", "bass" };
        static const int kStemPcm[3] = { HOST_PCM_BASE, HOST_PCM_PERCUSSION, HOST_PCM_BASS };
        for (i = 0u; i < 3u; ++i) {
            if (sage_audio_stem_create(h->audio, kStemNames[i], h->clips[kStemPcm[i]],
                                       h->bus_music, &h->stems[i]) != SAGE_OK) {
                return host_fail(h, SAGE_ERR_AUDIO, "audio stem '%s' registration failed", kStemNames[i]);
            }
        }
        /* Stem 1 (base) runs from the start; percussion/bass fade in adaptively. */
        if (sage_audio_stem_fade(h->audio, h->stems[0], 1.0f, 0.0f) != SAGE_OK ||
            sage_audio_stem_fade(h->audio, h->stems[1], 0.0f, 0.0f) != SAGE_OK ||
            sage_audio_stem_fade(h->audio, h->stems[2], 0.0f, 0.0f) != SAGE_OK) {
            return host_fail(h, SAGE_ERR_AUDIO, "audio stem initial fade failed");
        }
    }
    {
        static const char* const kEventNames[4] = { "coin", "bumper", "boost", "goal" };
        static const int kEventPcm[4] = { HOST_PCM_COIN, HOST_PCM_BUMPER, HOST_PCM_BOOST, HOST_PCM_GOAL };
        for (i = 0u; i < 4u; ++i) {
            if (sage_audio_event_create(h->audio, kEventNames[i], h->clips[kEventPcm[i]], h->bus_sfx,
                                        0.0f, 1.0f, 0.9f, 1.0f, 1.0f, 4u, &h->events[i]) != SAGE_OK) {
                return host_fail(h, SAGE_ERR_AUDIO, "audio event '%s' registration failed", kEventNames[i]);
            }
        }
    }
    if (sage_audio_music_set_tempo(h->audio, 120.0f, 4u) != SAGE_OK ||
        sage_audio_music_start(h->audio, 1) != SAGE_OK) {
        return host_fail(h, SAGE_ERR_AUDIO, "audio music transport start failed");
    }
    h->audio_ok = 1u;
    return SAGE_OK;
}

static void host_on_waka_audio(SageGuid sound, SageEntity entity, const char* event_name, void* user_data) {
    SageHost3D* h = (SageHost3D*)user_data;
    SageAudioEvent ev = 0u;
    (void)sound;
    (void)entity;
    if (!h || !h->audio || !event_name) return;
    if (strcmp(event_name, "coin") == 0) ev = h->events[0];
    else if (strcmp(event_name, "bumper") == 0) ev = h->events[1];
    else if (strcmp(event_name, "boost") == 0) ev = h->events[2];
    else if (strcmp(event_name, "goal") == 0) ev = h->events[3];
    else {
        if (h->cfg.verbose) sage_log(SAGE_LOG_WARN, "host3d", "unknown audio event name");
        return;
    }
    if (ev == 0u) return;
    if (sage_audio_event_emit(h->audio, ev, 1.0f) == SAGE_OK) h->audio_events_emitted++;
}

/* =========================================================================
 * Waka component attachment for tagged scene entities (attach=)
 * =========================================================================*/
static SageResult host_attach_components(SageHost3D* h) {
    uint32_t a, i;
    for (a = 0u; a < h->attach_count; ++a) {
        const Host3DAttach* at = &h->attaches[a];
        SageEntity ents[1024];
        uint32_t total = sage_ecs_entity_snapshot(h->world, ents, 1024u);
        uint32_t n = total < 1024u ? total : 1024u;
        uint32_t matched = 0u;
        for (i = 0u; i < n; ++i) {
            char err[256];
            if (!sage_ecs_entity_has_tag(h->world, ents[i], at->tag)) continue;
            matched++;
            if (sage_waka_component_attach(h->waka, at->schema, ents[i]) != SAGE_OK) {
                return host_fail(h, SAGE_ERR_ARGUMENT,
                                 "component '%s' attach failed on entity %u (tag '%s')",
                                 at->schema, (unsigned)ents[i], at->tag);
            }
            err[0] = '\0';
            if (sage_waka_component_spawn(h->waka, ents[i], at->module, at->schema, "on_spawn",
                                          err, sizeof(err)) == 0u) {
                return host_fail(h, SAGE_ERR_ARGUMENT, "component '%s' on_spawn failed: %s",
                                 at->schema, err[0] ? err : "unknown error");
            }
            if (sage_waka_component_register_fixed(h->waka, ents[i], at->module, at->schema,
                                                   "on_fixed") != SAGE_OK) {
                return host_fail(h, SAGE_ERR_ARGUMENT, "component '%s' on_fixed registration failed",
                                 at->schema);
            }
            h->component_count++;
        }
        if (matched == 0u && h->cfg.verbose) {
            sage_log(SAGE_LOG_WARN, "host3d", at->tag);
        }
    }
    return SAGE_OK;
}

static SageResult host_init_actions(SageHost3D* h) {
    SageActionId a_jump, a_restart, a_orbit_left, a_orbit_right;
    SageAxisId x_move_x, x_move_y;
    SageActionMap* map = h->actions;
    SageResult r;

    if ((r = sage_action_define(map, SAGE_HOST3D_ACTION_JUMP, &a_jump)) != SAGE_OK ||
        (r = sage_action_define(map, SAGE_HOST3D_ACTION_RESTART, &a_restart)) != SAGE_OK ||
        (r = sage_action_define(map, SAGE_HOST3D_ACTION_ORBIT_LEFT, &a_orbit_left)) != SAGE_OK ||
        (r = sage_action_define(map, SAGE_HOST3D_ACTION_ORBIT_RIGHT, &a_orbit_right)) != SAGE_OK ||
        (r = sage_axis_define(map, SAGE_HOST3D_AXIS_MOVE_X, &x_move_x)) != SAGE_OK ||
        (r = sage_axis_define(map, SAGE_HOST3D_AXIS_MOVE_Y, &x_move_y)) != SAGE_OK) {
        return r;
    }
    (void)sage_action_bind_key(map, a_jump, SAGE_KEY_SPACE);
    (void)sage_action_bind_gamepad(map, a_jump, SAGE_GAMEPAD_SOUTH);
    (void)sage_action_bind_key(map, a_restart, SAGE_KEY_R);
    (void)sage_action_bind_gamepad(map, a_restart, SAGE_GAMEPAD_START);
    (void)sage_action_bind_key(map, a_orbit_left, SAGE_KEY_Q);
    (void)sage_action_bind_key(map, a_orbit_right, SAGE_KEY_E);

    (void)sage_axis_bind_keys(map, x_move_x, SAGE_KEY_A, SAGE_KEY_D);
    (void)sage_axis_bind_keys(map, x_move_x, SAGE_KEY_LEFT, SAGE_KEY_RIGHT);
    (void)sage_axis_bind_gamepad_axis(map, x_move_x, SAGE_GAMEPAD_AXIS_LEFT_X, 0.2f, 1.0f);
    (void)sage_axis_bind_keys(map, x_move_y, SAGE_KEY_S, SAGE_KEY_W);
    (void)sage_axis_bind_keys(map, x_move_y, SAGE_KEY_DOWN, SAGE_KEY_UP);
    (void)sage_axis_bind_gamepad_axis(map, x_move_y, SAGE_GAMEPAD_AXIS_LEFT_Y, 0.2f, -1.0f);
    return SAGE_OK;
}

static void host3d_fixed_system(SageWorld* world, const SageSystemContext* context, void* user_data) {
    SageHost3D* h = (SageHost3D*)user_data;
    SageContactEvent ev;
    int32_t n;
    char err[256];
    SageResult r;
    (void)world;
    (void)context;
    if (!h || !h->waka) return;
    if (h->script_failed) return;

    /* 1a. Drain contacts produced by the previous physics step (owner thread,
     * never inside a physics callback) and queue them for this Waka step. */
    if (h->physics) {
        while ((n = sage_phys_contacts_poll(h->physics, &ev, 1)) > 0) {
            if (sage_waka_queue_contact(h->waka, &ev) == SAGE_OK) {
                h->contacts_queued++;
            }
        }
    }

    /* 1b. Exactly one Waka step per fixed tick. */
    err[0] = '\0';
    r = sage_waka_step(h->waka, err, sizeof(err));
    h->fixed_ticks++;
    if (r != SAGE_OK) {
        h->script_failed = 1;
        host_fail(h, r, "waka step failed at tick %llu: %s",
                  (unsigned long long)h->fixed_ticks, err[0] ? err : "unknown error");
    }
}

/* =========================================================================
 * Boot
 * =========================================================================*/
SageHost3D* sage_host3d_create(const SageHost3DConfig* config, const SageAllocator* allocator) {
    SageAllocator alloc = (allocator && allocator->alloc && allocator->realloc && allocator->free)
                              ? *allocator
                              : sage_allocator_default();
    SageHost3D* h;
    if (!config || !config->pack_name || !config->pack_name[0] ||
        !config->scene_vpath || !config->scene_vpath[0]) {
        return NULL;
    }
    if (strlen(config->pack_name) >= 128u ||
        strlen(config->scene_vpath) >= SAGE_HOST3D_PATH_CAPACITY ||
        (config->app_id && strlen(config->app_id) >= 128u)) {
        return NULL;
    }
    h = (SageHost3D*)alloc.alloc(sizeof(*h), alloc.user_data);
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    h->cfg = *config;
    h->allocator = alloc;
    copy_path(h->pack_name, sizeof(h->pack_name), config->pack_name);
    copy_path(h->scene_vpath, sizeof(h->scene_vpath), config->scene_vpath);
    if (config->app_id) copy_path(h->app_id, sizeof(h->app_id), config->app_id);
    h->last_result = SAGE_OK;
    return h;
}

static void host_destroy_runtime(SageHost3D* h) {
    if (h->waka) {
        sage_waka_destroy(h->waka);
        h->waka = NULL;
    }
    if (h->world && h->fixed_registered) {
        (void)sage_ecs_system_unregister(h->world, SAGE_PHASE_FIXED_UPDATE, host3d_fixed_system, h);
        h->fixed_registered = 0;
    }
    if (h->physics) {
        (void)sage_phys_world_unbind(h->physics);
        sage_phys_world_destroy(h->physics);
        h->physics = NULL;
    }
    if (h->actions) {
        sage_action_map_destroy(h->actions);
        h->actions = NULL;
    }
    if (h->audio && h->owns_audio) {
        sage_audio_mixer_destroy(h->audio);
    }
    h->audio = NULL;
    h->owns_audio = 0;
    {
        int s;
        for (s = 0; s < HOST_PCM_COUNT; ++s) {
            if (h->pcm[s]) h->allocator.free(h->pcm[s], h->allocator.user_data);
            h->pcm[s] = NULL;
            h->pcm_frames[s] = 0u;
            h->clips[s] = 0u;
        }
    }
    h->bus_music = 0u;
    h->bus_sfx = 0u;
    h->stems[0] = h->stems[1] = h->stems[2] = 0u;
    h->events[0] = h->events[1] = h->events[2] = h->events[3] = 0u;
    h->audio_ok = 0u;
    h->component_count = 0u;
    h->package_count = 0u;
    if (h->assets) {
        sage_asset_manager_destroy(h->assets);
        h->assets = NULL;
    }
    if (h->world && h->owns_world) {
        sage_ecs_world_destroy(h->world);
    }
    h->world = NULL;
    h->owns_world = 0;
    h->booted = 0;
}

void sage_host3d_destroy(SageHost3D* h) {
    SageAllocator alloc;
    if (!h) return;
    host_destroy_runtime(h);
    alloc = h->allocator;
    alloc.free(h, alloc.user_data);
}

SageResult sage_host3d_boot(SageHost3D* h, SageVfs* vfs, SageWorld* world) {
    SageAssetManagerConfig acfg;
    SageAssetHandle h_manifest = SAGE_ASSET_INVALID_HANDLE;
    SageAssetHandle h_scene = SAGE_ASSET_INVALID_HANDLE;
    const uint8_t* scene_bytes = NULL;
    size_t scene_size = 0u;
    SagePhysicsConfig pcfg;
    SageWakaConfig wcfg;
    SageResult r;
    float step;
    uint32_t entity_count = 0u;
    uint32_t i;

    if (!h || !vfs) return SAGE_ERR_ARGUMENT;
    if (h->booted) return SAGE_ERR_BUSY;
    host_clear_error(h);
    h->script_failed = 0;

    step = h->cfg.fixed_step_seconds > 0.0 ? (float)h->cfg.fixed_step_seconds : (1.0f / 60.0f);
    if (!isfinite(step) || step <= 0.0f) {
        return host_fail(h, SAGE_ERR_ARGUMENT, "invalid fixed step %g", h->cfg.fixed_step_seconds);
    }

    acfg = sage_asset_manager_config_default();
    acfg.job_pool = h->cfg.jobs;
    h->assets = sage_asset_manager_create(&acfg, &h->allocator);
    if (!h->assets) return host_fail(h, SAGE_ERR_NOMEM, "asset manager creation failed");
    r = sage_asset_mount_pack(h->assets, vfs, h->pack_name);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return host_fail(h, r, "cannot mount pack '%s'", h->pack_name);
    }

    /* Optional app manifest (app/manifest SAGE_ASSET_BLOB). */
    if (sage_asset_load(h->assets, "app/manifest", SAGE_ASSET_BLOB, &h_manifest) == SAGE_OK) {
        const uint8_t* mb = NULL;
        size_t ms = 0u;
        if (sage_asset_get_blob(h->assets, h_manifest, &mb, &ms) != SAGE_OK || !mb) {
            host_destroy_runtime(h);
            return host_fail(h, SAGE_ERR_ARGUMENT, "app/manifest blob is unreadable");
        }
        r = parse_manifest(h, (const char*)mb, ms);
        if (r != SAGE_OK) {
            host_destroy_runtime(h);
            return r;
        }
    } else if (h->cfg.verbose) {
        sage_log(SAGE_LOG_INFO, "host3d", "no app/manifest blob; using --scene and no script hooks");
    }

    r = sage_asset_load(h->assets, h->scene_vpath, SAGE_ASSET_SCENE, &h_scene);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return host_fail(h, r, "scene '%s' is not present as SAGE_ASSET_SCENE", h->scene_vpath);
    }
    r = sage_asset_get_blob(h->assets, h_scene, &scene_bytes, &scene_size);
    if (r != SAGE_OK || !scene_bytes || scene_size == 0u) {
        host_destroy_runtime(h);
        return host_fail(h, SAGE_ERR_ARGUMENT, "scene '%s' blob is unreadable", h->scene_vpath);
    }

    if (world) {
        float existing_step = sage_ecs_fixed_step(world);
        if (!(fabsf(existing_step - step) <= 1e-5f)) {
            host_destroy_runtime(h);
            return host_fail(h, SAGE_ERR_ARGUMENT,
                             "existing world fixed step %.6f differs from host step %.6f",
                             (double)existing_step, (double)step);
        }
        h->world = world;
        h->owns_world = 0;
    } else {
        SageWorldConfig wcfg = sage_ecs_config_default();
        wcfg.max_entities = h->cfg.max_entities ? h->cfg.max_entities : 512u;
        wcfg.fixed_step_seconds = step;
        h->world = sage_ecs_world_create(&wcfg);
        if (!h->world) return host_fail(h, SAGE_ERR_NOMEM, "world creation failed");
        h->owns_world = 1;
    }

    pcfg = sage_phys_config_default();
    if (h->cfg.gravity_mps2[0] != 0.0f || h->cfg.gravity_mps2[1] != 0.0f ||
        h->cfg.gravity_mps2[2] != 0.0f) {
        pcfg.gravity_mps2[0] = h->cfg.gravity_mps2[0];
        pcfg.gravity_mps2[1] = h->cfg.gravity_mps2[1];
        pcfg.gravity_mps2[2] = h->cfg.gravity_mps2[2];
    }
    h->physics = sage_phys_world_create(&pcfg);
    if (!h->physics) {
        host_destroy_runtime(h);
        return host_fail(h, SAGE_ERR_NOMEM, "physics world creation failed");
    }

    h->actions = sage_action_map_create(&h->allocator);
    if (!h->actions || host_init_actions(h) != SAGE_OK) {
        host_destroy_runtime(h);
        return host_fail(h, SAGE_ERR_NOMEM, "action map creation failed");
    }

    if (h->cfg.audio) {
        h->audio = h->cfg.audio;
        h->owns_audio = 0;
    } else {
        h->audio = sage_audio_mixer_create(NULL);
        if (!h->audio) {
            host_destroy_runtime(h);
            return host_fail(h, SAGE_ERR_AUDIO, "audio mixer creation failed");
        }
        h->owns_audio = 1;
    }
    r = host_init_audio(h);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return r;
    }

    wcfg = sage_waka_config_default();
    wcfg.fixed_step_seconds = (double)step;
    wcfg.physics = h->physics;
    wcfg.audio = h->audio;
    wcfg.ui = h->cfg.ui;
    wcfg.profiler = h->cfg.profiler;
    /* Manual stepping only: the host fixed system calls sage_waka_step once. */
    wcfg.register_fixed_system = 0;
    h->waka = sage_waka_create(h->world, &wcfg);
    if (!h->waka) {
        host_destroy_runtime(h);
        return host_fail(h, SAGE_ERR_NOMEM, "Waka world creation failed");
    }

    h->camera.position[0] = 0.0f;
    h->camera.position[1] = 6.0f;
    h->camera.position[2] = 9.0f;
    h->camera.target[0] = 0.0f;
    h->camera.target[1] = 1.0f;
    h->camera.target[2] = 0.0f;
    h->camera.fov_y_degrees = 60.0f;
    h->camera.valid = 1;
    (void)sage_waka_set_camera(h->waka, &h->camera);

    {
        SageWakaCallbacks cbs;
        memset(&cbs, 0, sizeof(cbs));
        cbs.on_audio = host_on_waka_audio;
        cbs.user_data = h;
        sage_waka_set_callbacks(h->waka, &cbs);
    }

    /* Lazy Luau packages (pkg/), then manifest runtime aliases. */
    r = host_register_packages(h);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return r;
    }
    for (i = 0u; i < h->alias_count; ++i) {
        r = sage_waka_add_module_alias(h->waka, h->aliases[i].alias, h->aliases[i].target);
        if (r != SAGE_OK) {
            host_destroy_runtime(h);
            return host_fail(h, r, "module alias '%s' registration failed", h->aliases[i].alias);
        }
    }

    /* Register the host system BEFORE binding physics so script intents run
     * ahead of the solver in the same fixed tick. */
    r = sage_ecs_system_register(h->world, SAGE_PHASE_FIXED_UPDATE, host3d_fixed_system, h);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return host_fail(h, r, "host fixed system registration failed");
    }
    h->fixed_registered = 1;
    r = sage_phys_world_bind(h->physics, h->world);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return host_fail(h, r, "physics world bind failed");
    }

    /* Cooked scene: creates entities; entities with transform + physics body
     * get real Jolt bodies through sage_scene_deserialize. */
    r = sage_scene_deserialize(scene_bytes, scene_size, h->world, h->physics, &entity_count);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return host_fail(h, r, "scene '%s' failed to load", h->scene_vpath);
    }
    /* The host's fixed step is authoritative for the simulation clock. */
    (void)sage_ecs_world_set_clock(h->world, step, 0u, 0u);

    r = host_load_scripts(h);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return r;
    }

    for (i = 0u; i < h->spawn_count; ++i) {
        char err[256];
        err[0] = '\0';
        if (sage_waka_spawn(h->waka, SAGE_NULL_ENTITY, h->spawns[i].module, h->spawns[i].fn,
                            err, sizeof(err)) == 0u) {
            host_destroy_runtime(h);
            return host_fail(h, SAGE_ERR_ARGUMENT, "spawn '%s.%s' failed: %s",
                             h->spawns[i].module, h->spawns[i].fn, err[0] ? err : "unknown error");
        }
        if (h->cfg.verbose) {
            sage_log(SAGE_LOG_INFO, "host3d", h->spawns[i].module);
        }
    }
    for (i = 0u; i < h->fixed_hook_count; ++i) {
        r = sage_waka_register_fixed(h->waka, SAGE_NULL_ENTITY, h->fixed_hooks[i].module,
                                     h->fixed_hooks[i].fn);
        if (r != SAGE_OK) {
            host_destroy_runtime(h);
            return host_fail(h, r, "fixed hook '%s.%s' registration failed",
                             h->fixed_hooks[i].module, h->fixed_hooks[i].fn);
        }
    }

    r = host_attach_components(h);
    if (r != SAGE_OK) {
        host_destroy_runtime(h);
        return r;
    }

    h->booted = 1;
    if (h->cfg.verbose) {
        sage_log(SAGE_LOG_INFO, "host3d", "booted");
    }
    return SAGE_OK;
}

SageResult sage_host3d_sample_input(SageHost3D* h, const SageInput* input) {
    if (!h || !input) return SAGE_ERR_ARGUMENT;
    if (!h->actions || !h->waka) return SAGE_ERR_ARGUMENT;
    sage_action_map_update(h->actions, input);
    return sage_waka_set_input(h->waka, h->actions, input);
}

/* =========================================================================
 * Getters
 * =========================================================================*/
SageWorld* sage_host3d_world(const SageHost3D* h) { return h ? h->world : NULL; }
SagePhysicsWorld* sage_host3d_physics(const SageHost3D* h) { return h ? h->physics : NULL; }
SageWakaWorld* sage_host3d_waka(const SageHost3D* h) { return h ? h->waka : NULL; }
SageAssetManager* sage_host3d_assets(const SageHost3D* h) { return h ? h->assets : NULL; }
SageActionMap* sage_host3d_actions(SageHost3D* h) { return h ? h->actions : NULL; }
SageWakaCamera* sage_host3d_camera(SageHost3D* h) { return h ? &h->camera : NULL; }
SageAudioMixer* sage_host3d_audio(SageHost3D* h) { return h ? h->audio : NULL; }
const char* sage_host3d_app_id(const SageHost3D* h) { return h ? h->app_id : ""; }

SageResult sage_host3d_set_viewport(SageHost3D* h, int32_t width, int32_t height) {
    if (!h) return SAGE_ERR_ARGUMENT;
    if (!h->waka) return SAGE_ERR_ARGUMENT;
    return sage_waka_set_viewport(h->waka, width, height);
}
int sage_host3d_script_failed(const SageHost3D* h) { return h ? h->script_failed : 1; }

SageResult sage_host3d_last_error(const SageHost3D* h, char* out_buf, size_t cap) {
    if (!h) return SAGE_ERR_ARGUMENT;
    if (out_buf && cap > 0u) copy_path(out_buf, cap, h->last_error);
    return h->last_result;
}

void sage_host3d_get_stats(const SageHost3D* h, SageHost3DStats* out_stats) {
    if (!h || !out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    out_stats->entities = h->world ? sage_ecs_entity_count(h->world) : 0u;
    out_stats->scripts = h->script_count;
    out_stats->spawns = h->spawn_count;
    out_stats->fixed_hooks = h->fixed_hook_count;
    out_stats->components = h->component_count;
    out_stats->packages = h->package_count;
    out_stats->audio_ok = h->audio_ok;
    out_stats->fixed_ticks = h->fixed_ticks;
    out_stats->contacts_queued = h->contacts_queued;
    out_stats->audio_events_emitted = h->audio_events_emitted;
}
