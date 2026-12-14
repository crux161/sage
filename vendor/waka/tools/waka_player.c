/* SPDX-License-Identifier: Apache-2.0 */
/* Generic standalone pure-C11 Waka 2D micro-player (zero game-specific code).
 * Links ONLY `waka_rt` (no compiler, no analyzer, no desktop GUI dependencies).
 * Mounts a SAGEPAK2 archive, loads a SAGEBIN1 scene (WRLD + SCHM/META/DATA/CHKS)
 * and SAGE_ASSET_SCRIPT (15) SAGEWAK1 modules, executes deterministic fixed-step
 * gameplay with a software RGB24 framebuffer, and outputs a golden CRC32. */
#include "waka/waka.h"
#include "waka/bind_rt.h"
#include "waka/component.h"
#include "waka/pack.h"
#ifdef WAKA_PLAYER_SDL
#include <SDL3/SDL.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ENTITIES 128
#define MAX_WAITS 256
#define MAX_PROMPTS 16
#define MAX_INPUT_CMDS 512
#define MAX_MAP_W 64
#define MAX_MAP_H 40
#define MAX_STEMS 12
#define MAX_SFX_STREAMS 8
#define TILE_PX 32
#define VIEW_TILES_W 16
#define VIEW_TILES_H 11

typedef struct Entity2D {
    WakaOwnerId id;
    WakaGuid guid;
    char tag[32];
    char module_name[64];
    char schema_name[64];
    double x, y;
    double spawn_x, spawn_y;
    double half_w, half_h;
    double trigger_radius;
    uint32_t sprite_frame;
    uint8_t color[3];
    uint8_t has_spawn, has_fixed, has_despawn;
    uint8_t active;
    uint8_t visible;
} Entity2D;

typedef struct MusicStem {
    int active;
    char label[16];
    double gain;
    double start_gain;
    double target_gain;
    uint32_t ramp_ticks;
    uint32_t ramp_elapsed;
    int pending_fade;
    double pending_target;
    double pending_duration;
    int pending_quantize; /* 0=immediate, 1=next_beat, 2=next_bar */
#ifdef WAKA_PLAYER_SDL
    int16_t* pcm;
    uint32_t frame_count;
    uint32_t channels;
    uint32_t sample_rate;
#endif
} MusicStem;

typedef enum WaitKind {
    WAIT_NONE = 0,
    WAIT_OVERLAP_ENTER = 1,
    WAIT_OVERLAP_EXIT = 2
} WaitKind;

typedef struct OverlapWait {
    WakaWait handle;
    WaitKind kind;
    WakaOwnerId entity_id;
    char target_tag[32];
    int signaled;
    int prev_overlapping;
} OverlapWait;

typedef struct Prompt2D {
    uint32_t id;
    WakaOwnerId entity_id;
    char text[64];
    int active;
} Prompt2D;

typedef struct InputCmd {
    uint64_t start_tick, end_tick;
    double ax, ay;
    int interact;
    int restart;
} InputCmd;

typedef struct WorldHost {
    uint64_t tick;
    size_t allocations;
    WakaVm* vm;
    const WakaPackView* pack;

    uint32_t map_w, map_h;
    uint8_t tiles[MAX_MAP_W * MAX_MAP_H];
    uint8_t spawn_tiles[MAX_MAP_W * MAX_MAP_H];

    Entity2D entities[MAX_ENTITIES];
    size_t entity_count;

    OverlapWait waits[MAX_WAITS];
    WakaWait next_wait_id;

    Prompt2D prompts[MAX_PROMPTS];
    uint32_t next_prompt_id;
    char banner[128];

    /* Optional ambient mood tint (alpha == 0 disables) */
    uint8_t tint_r, tint_g, tint_b;
    float tint_alpha;

    /* Deterministic adaptive music transport & stem mixer */
    double music_bpm;
    uint32_t music_beats_per_bar;
    uint32_t music_sr;
    uint64_t music_frame;
    int music_playing;
    int stem_count;
    MusicStem stems[MAX_STEMS];

    double axis_x, axis_y;
    int interact_down, prev_interact_down;
    int restart_down, prev_restart_down;

    int verbose;
    uint32_t event_log_crc;
    uint32_t audio_plays;
    uint32_t stem_fades;
    uint32_t prompts_shown;
    uint32_t prompts_hidden;
    char last_audio[64];
#ifdef WAKA_PLAYER_SDL
    SDL_AudioDeviceID audio_dev;
    SDL_AudioStream* music_stream;
    uint64_t music_mix_cursor;
    SDL_AudioStream* sfx_streams[MAX_SFX_STREAMS];
    uint32_t sfx_stream_next;
#endif
} WorldHost;

/* ---------- Host allocator & utility helpers ---------- */

static void* wh_alloc(size_t n, void* u) {
    void* p = malloc(n);
    if (p) ((WorldHost*)u)->allocations++;
    return p;
}
static void* wh_realloc(void* p, size_t n, void* u) {
    WorldHost* h = (WorldHost*)u;
    if (!p && n) h->allocations++;
    if (p && !n) h->allocations--;
    return realloc(p, n);
}
static void wh_free(void* p, void* u) {
    if (p) { ((WorldHost*)u)->allocations--; free(p); }
}
static uint64_t wh_ticks(void* u) { return ((WorldHost*)u)->tick; }

static uint32_t rd32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}
static uint64_t rd64(const unsigned char* p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i) v |= (uint64_t)p[i] << (8u * i);
    return v;
}
static double rdf64(const unsigned char* p) {
    uint64_t bits = rd64(p);
    double d = 0.0;
    memcpy(&d, &bits, 8u);
    return d;
}

static uint32_t crc32_combine_str(uint32_t acc, const char* s) {
    uint32_t c = waka_crc32(s, strlen(s));
    uint32_t pair[2] = { acc, c };
    return waka_crc32(pair, sizeof(pair));
}

static Entity2D* find_entity(WorldHost* h, WakaOwnerId id) {
    for (size_t i = 0; i < h->entity_count; ++i)
        if (h->entities[i].active && h->entities[i].id == id) return &h->entities[i];
    return NULL;
}

static uint64_t wh_resolve_entity(void* u, uint64_t hi, uint64_t lo) {
    WorldHost* h = (WorldHost*)u;
    for (size_t i = 0; i < h->entity_count; ++i) {
        if (h->entities[i].active && h->entities[i].guid.hi == hi && h->entities[i].guid.lo == lo)
            return h->entities[i].id;
    }
    return 0u;
}

static int check_overlap_tag(const WorldHost* h, WakaOwnerId self_id, const char* tag) {
    const Entity2D* a = NULL;
    for (size_t i = 0; i < h->entity_count; ++i)
        if (h->entities[i].active && h->entities[i].id == self_id) { a = &h->entities[i]; break; }
    if (!a) return 0;
    double r = a->trigger_radius > 0.0 ? a->trigger_radius : (a->half_w + a->half_h);
    for (size_t i = 0; i < h->entity_count; ++i) {
        const Entity2D* b = &h->entities[i];
        if (!b->active || b->id == self_id) continue;
        if (strcmp(b->tag, tag) != 0) continue;
        double dx = a->x - b->x;
        double dy = a->y - b->y;
        double dist2 = dx * dx + dy * dy;
        double rad = r + (b->half_w > b->half_h ? b->half_w : b->half_h);
        if (dist2 <= rad * rad) return 1;
    }
    return 0;
}

static void update_overlap_waits(WorldHost* h) {
    for (size_t i = 0; i < MAX_WAITS; ++i) {
        OverlapWait* w = &h->waits[i];
        if (w->kind == WAIT_NONE || w->signaled) continue;
        int now_ov = check_overlap_tag(h, w->entity_id, w->target_tag);
        if (w->kind == WAIT_OVERLAP_ENTER && now_ov) w->signaled = 1;
        else if (w->kind == WAIT_OVERLAP_EXIT && !now_ov) w->signaled = 1;
        w->prev_overlapping = now_ov;
    }
}

static int wh_wait_poll(void* u, WakaWait handle) {
    WorldHost* h = (WorldHost*)u;
    for (size_t i = 0; i < MAX_WAITS; ++i) {
        if (h->waits[i].kind != WAIT_NONE && h->waits[i].handle == handle) {
            if (h->waits[i].signaled) {
                h->waits[i].kind = WAIT_NONE;
                h->waits[i].handle = 0u;
                return 1;
            }
            return 0;
        }
    }
    return 0;
}
static void wh_wait_signal(void* u, WakaWait handle) {
    WorldHost* h = (WorldHost*)u;
    for (size_t i = 0; i < MAX_WAITS; ++i)
        if (h->waits[i].kind != WAIT_NONE && h->waits[i].handle == handle) h->waits[i].signaled = 1;
}
static void wh_wait_cancel(void* u, WakaWait handle) {
    WorldHost* h = (WorldHost*)u;
    for (size_t i = 0; i < MAX_WAITS; ++i) {
        if (h->waits[i].kind != WAIT_NONE && h->waits[i].handle == handle) {
            h->waits[i].kind = WAIT_NONE;
            h->waits[i].handle = 0u;
            h->waits[i].signaled = 0;
        }
    }
}

static WakaWait alloc_overlap_wait(WorldHost* h, WaitKind kind, WakaOwnerId ent, const char* tag) {
    for (size_t i = 0; i < MAX_WAITS; ++i) {
        if (h->waits[i].kind == WAIT_NONE) {
            WakaWait id = ++h->next_wait_id;
            h->waits[i].handle = id;
            h->waits[i].kind = kind;
            h->waits[i].entity_id = ent;
            snprintf(h->waits[i].target_tag, sizeof(h->waits[i].target_tag), "%s", tag);
            int ov = check_overlap_tag(h, ent, tag);
            h->waits[i].prev_overlapping = ov;
            h->waits[i].signaled = (kind == WAIT_OVERLAP_ENTER && ov) || (kind == WAIT_OVERLAP_EXIT && !ov);
            return id;
        }
    }
    return 0u;
}

/* ---------- Generic 2D Tilemap Collision ---------- */

static int tile_solid(const WorldHost* h, int tx, int ty) {
    if (tx < 0 || ty < 0 || (uint32_t)tx >= h->map_w || (uint32_t)ty >= h->map_h) return 1;
    uint8_t t = h->tiles[(uint32_t)ty * h->map_w + (uint32_t)tx];
    return (t >= 1u && t <= 15u) ? 1 : 0;
}

static int box_hits_wall(const WorldHost* h, double x, double y, double hw, double hh) {
    int x0 = (int)floor(x - hw), x1 = (int)floor(x + hw);
    int y0 = (int)floor(y - hh), y1 = (int)floor(y + hh);
    for (int ty = y0; ty <= y1; ++ty)
        for (int tx = x0; tx <= x1; ++tx)
            if (tile_solid(h, tx, ty)) return 1;
    return 0;
}

/* ---------- Generic 2D Engine Bindings (Zero Game-Specific Code) ---------- */

static WakaOwnerId arg_entity_id(const WakaBindValue* v) {
    if (v->kind == WAKA_VAL_NUMBER) return (WakaOwnerId)v->as.number;
    if (v->kind == WAKA_VAL_ENTITY) return (WakaOwnerId)v->as.entity;
    return 0u;
}

static WakaBindStatus bind_input_axis_x(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)a; (void)n;
    out->kind = WAKA_VAL_NUMBER;
    out->as.number = ((WorldHost*)c->host)->axis_x;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_input_axis_y(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)a; (void)n;
    out->kind = WAKA_VAL_NUMBER;
    out->as.number = ((WorldHost*)c->host)->axis_y;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ecs_get_pos(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    if (n < 1) return WAKA_BIND_ERR_ARGUMENT;
    Entity2D* e = find_entity((WorldHost*)c->host, arg_entity_id(&a[0]));
    if (!e) return WAKA_BIND_ERR_NOT_FOUND;
    out->kind = WAKA_VAL_VEC2;
    out->as.vec2.x = (float)e->x;
    out->as.vec2.y = (float)e->y;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ecs_set_pos(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 3 || a[1].kind != WAKA_VAL_NUMBER || a[2].kind != WAKA_VAL_NUMBER) return WAKA_BIND_ERR_ARGUMENT;
    Entity2D* e = find_entity((WorldHost*)c->host, arg_entity_id(&a[0]));
    if (!e) return WAKA_BIND_ERR_NOT_FOUND;
    e->x = a[1].as.number;
    e->y = a[2].as.number;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ecs_reset_all(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)a; (void)n; (void)out;
    WorldHost* h = (WorldHost*)c->host;
    memcpy(h->tiles, h->spawn_tiles, (size_t)h->map_w * (size_t)h->map_h);
    for (size_t i = 0; i < h->entity_count; ++i) {
        h->entities[i].x = h->entities[i].spawn_x;
        h->entities[i].y = h->entities[i].spawn_y;
    }
    h->event_log_crc = crc32_combine_str(h->event_log_crc, "ecs.reset_all");
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ecs_set_visible(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 2) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    Entity2D* e = find_entity(h, arg_entity_id(&a[0]));
    if (!e) return WAKA_BIND_ERR_NOT_FOUND;
    int vis = 1;
    if (a[1].kind == WAKA_VAL_BOOL) vis = a[1].as.boolean ? 1 : 0;
    else if (a[1].kind == WAKA_VAL_NUMBER) vis = (a[1].as.number != 0.0) ? 1 : 0;
    else return WAKA_BIND_ERR_ARGUMENT;
    e->visible = (uint8_t)vis;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ecs_set_tile(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 3 || a[0].kind != WAKA_VAL_NUMBER || a[1].kind != WAKA_VAL_NUMBER || a[2].kind != WAKA_VAL_NUMBER)
        return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    int tx = (int)a[0].as.number;
    int ty = (int)a[1].as.number;
    int tile = (int)a[2].as.number;
    if (tx < 0 || ty < 0 || (uint32_t)tx >= h->map_w || (uint32_t)ty >= h->map_h || tile < 0 || tile > 255)
        return WAKA_BIND_ERR_ARGUMENT;
    h->tiles[(uint32_t)ty * h->map_w + (uint32_t)tx] = (uint8_t)tile;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ecs_set_frame(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 2 || a[1].kind != WAKA_VAL_NUMBER) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    Entity2D* e = find_entity(h, arg_entity_id(&a[0]));
    if (!e) return WAKA_BIND_ERR_NOT_FOUND;
    e->sprite_frame = (uint32_t)a[1].as.number;
    char msg[64];
    snprintf(msg, sizeof(msg), "frame:%llu=%u", (unsigned long long)e->id, e->sprite_frame);
    h->event_log_crc = crc32_combine_str(h->event_log_crc, msg);
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ecs_find_by_tag(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    if (n < 1 || a[0].kind != WAKA_VAL_STRING) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    for (size_t i = 0; i < h->entity_count; ++i) {
        if (h->entities[i].active && strcmp(h->entities[i].tag, a[0].as.string.data) == 0) {
            out->kind = WAKA_VAL_NUMBER;
            out->as.number = (double)h->entities[i].id;
            return WAKA_BIND_OK;
        }
    }
    out->kind = WAKA_VAL_NUMBER;
    out->as.number = 0.0;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_phys_move_slide(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    if (n < 3 || a[1].kind != WAKA_VAL_NUMBER || a[2].kind != WAKA_VAL_NUMBER) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    Entity2D* e = find_entity(h, arg_entity_id(&a[0]));
    if (!e) return WAKA_BIND_ERR_NOT_FOUND;
    double nx = e->x + a[1].as.number;
    if (!box_hits_wall(h, nx, e->y, e->half_w, e->half_h)) e->x = nx;
    double ny = e->y + a[2].as.number;
    if (!box_hits_wall(h, e->x, ny, e->half_w, e->half_h)) e->y = ny;
    out->kind = WAKA_VAL_VEC2;
    out->as.vec2.x = (float)e->x;
    out->as.vec2.y = (float)e->y;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_phys_await_enter(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    if (n < 2 || a[1].kind != WAKA_VAL_STRING) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    WakaWait w = alloc_overlap_wait(h, WAIT_OVERLAP_ENTER, arg_entity_id(&a[0]), a[1].as.string.data);
    if (!w) return WAKA_BIND_ERR_UNSUPPORTED;
    out->kind = WAKA_VAL_WAIT;
    out->as.wait = w;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_phys_await_exit(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    if (n < 2 || a[1].kind != WAKA_VAL_STRING) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    WakaWait w = alloc_overlap_wait(h, WAIT_OVERLAP_EXIT, arg_entity_id(&a[0]), a[1].as.string.data);
    if (!w) return WAKA_BIND_ERR_UNSUPPORTED;
    out->kind = WAKA_VAL_WAIT;
    out->as.wait = w;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_audio_play(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 1 || a[0].kind != WAKA_VAL_GUID) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    WakaPackEntryView ev;
    int found_ev = (h->pack && waka_pack_view_find_guid(h->pack, a[0].as.guid.lo, a[0].as.guid.hi, &ev) == 0);
    const char* name = (found_ev && ev.virtual_path) ? ev.virtual_path : "<unresolved>";
    h->audio_plays++;
    snprintf(h->last_audio, sizeof(h->last_audio), "%s", name);
#ifdef WAKA_PLAYER_SDL
    if (h->audio_dev && found_ev && ev.payload && ev.payload_size > 44u) {
        SDL_AudioSpec spec;
        Uint8* wav_buf = NULL;
        Uint32 wav_len = 0;
        SDL_IOStream* io = SDL_IOFromConstMem(ev.payload, ev.payload_size);
        if (io && SDL_LoadWAV_IO(io, true, &spec, &wav_buf, &wav_len)) {
            uint32_t slot = h->sfx_stream_next++ % MAX_SFX_STREAMS;
            if (h->sfx_streams[slot]) {
                SDL_DestroyAudioStream(h->sfx_streams[slot]);
                h->sfx_streams[slot] = NULL;
            }
            SDL_AudioStream* stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
            if (stream) {
                SDL_PutAudioStreamData(stream, wav_buf, (int)wav_len);
                SDL_FlushAudioStream(stream);
                SDL_ResumeAudioStreamDevice(stream);
                h->sfx_streams[slot] = stream;
            }
            SDL_free(wav_buf);
        }
    }
#endif
    char msg[128];
    snprintf(msg, sizeof(msg), "t=%llu:audio:%016llx-%016llx",
             (unsigned long long)h->tick,
             (unsigned long long)a[0].as.guid.hi, (unsigned long long)a[0].as.guid.lo);
    h->event_log_crc = crc32_combine_str(h->event_log_crc, msg);
    if (h->verbose) fprintf(stderr, "[t=%03llu] AUDIO play %s (%016llx-%016llx)\n",
                            (unsigned long long)h->tick, name,
                            (unsigned long long)a[0].as.guid.hi, (unsigned long long)a[0].as.guid.lo);
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_events_post(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 1 || a[0].kind != WAKA_VAL_STRING) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    uint64_t target = 0u;
    if (n >= 2) {
        if (a[1].kind == WAKA_VAL_NUMBER) target = (uint64_t)a[1].as.number;
        else if (a[1].kind == WAKA_VAL_GUID) target = wh_resolve_entity(h, a[1].as.guid.hi, a[1].as.guid.lo);
    }
    waka_vm_post_event_target(h->vm, a[0].as.string.data, target);
    char msg[128];
    snprintf(msg, sizeof(msg), "t=%llu:ev:%s:%llu",
             (unsigned long long)h->tick, a[0].as.string.data, (unsigned long long)target);
    h->event_log_crc = crc32_combine_str(h->event_log_crc, msg);
    if (h->verbose) fprintf(stderr, "[t=%03llu] EVENT post '%s' target=%llu\n",
                            (unsigned long long)h->tick, a[0].as.string.data, (unsigned long long)target);
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ui_show_prompt(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    if (n < 2 || a[1].kind != WAKA_VAL_STRING) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    WakaOwnerId ent = arg_entity_id(&a[0]);
    for (size_t i = 0; i < MAX_PROMPTS; ++i) {
        if (!h->prompts[i].active) {
            uint32_t id = ++h->next_prompt_id;
            h->prompts[i].id = id;
            h->prompts[i].entity_id = ent;
            snprintf(h->prompts[i].text, sizeof(h->prompts[i].text), "%s", a[1].as.string.data);
            h->prompts[i].active = 1;
            h->prompts_shown++;
            char msg[128];
            snprintf(msg, sizeof(msg), "t=%llu:prompt_show:%u:%s", (unsigned long long)h->tick, id, h->prompts[i].text);
            h->event_log_crc = crc32_combine_str(h->event_log_crc, msg);
            if (h->verbose) fprintf(stderr, "[t=%03llu] UI show_prompt #%u \"%s\"\n",
                                    (unsigned long long)h->tick, id, h->prompts[i].text);
            out->kind = WAKA_VAL_NUMBER;
            out->as.number = (double)id;
            return WAKA_BIND_OK;
        }
    }
    return WAKA_BIND_ERR_UNSUPPORTED;
}
static WakaBindStatus bind_ui_hide_prompt(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 1 || a[0].kind != WAKA_VAL_NUMBER) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    uint32_t id = (uint32_t)a[0].as.number;
    for (size_t i = 0; i < MAX_PROMPTS; ++i) {
        if (h->prompts[i].active && h->prompts[i].id == id) {
            h->prompts[i].active = 0;
            h->prompts_hidden++;
            char msg[64];
            snprintf(msg, sizeof(msg), "t=%llu:prompt_hide:%u", (unsigned long long)h->tick, id);
            h->event_log_crc = crc32_combine_str(h->event_log_crc, msg);
            if (h->verbose) fprintf(stderr, "[t=%03llu] UI hide_prompt #%u\n", (unsigned long long)h->tick, id);
            return WAKA_BIND_OK;
        }
    }
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ui_set_banner(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 1 || a[0].kind != WAKA_VAL_STRING) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    snprintf(h->banner, sizeof(h->banner), "%s", a[0].as.string.data);
    char msg[160];
    snprintf(msg, sizeof(msg), "t=%llu:banner:%s", (unsigned long long)h->tick, h->banner);
    h->event_log_crc = crc32_combine_str(h->event_log_crc, msg);
    if (h->verbose) fprintf(stderr, "[t=%03llu] UI banner \"%s\"\n", (unsigned long long)h->tick, h->banner);
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_time_ticks(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)a; (void)n;
    out->kind = WAKA_VAL_NUMBER;
    out->as.number = (double)((WorldHost*)c->host)->tick;
    return WAKA_BIND_OK;
}
static WakaBindStatus bind_ui_set_mood_tint(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 4 || a[0].kind != WAKA_VAL_NUMBER || a[1].kind != WAKA_VAL_NUMBER ||
        a[2].kind != WAKA_VAL_NUMBER || a[3].kind != WAKA_VAL_NUMBER) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    double r = a[0].as.number, g = a[1].as.number, b = a[2].as.number, al = a[3].as.number;
    if (r < 0.0) r = 0.0; else if (r > 255.0) r = 255.0;
    if (g < 0.0) g = 0.0; else if (g > 255.0) g = 255.0;
    if (b < 0.0) b = 0.0; else if (b > 255.0) b = 255.0;
    if (al < 0.0) al = 0.0; else if (al > 0.75) al = 0.75;
    h->tint_r = (uint8_t)r; h->tint_g = (uint8_t)g; h->tint_b = (uint8_t)b;
    h->tint_alpha = (float)al;
    return WAKA_BIND_OK;
}

/* ---------- Adaptive Multi-Stem Music Transport & Mixer ---------- */

static uint64_t music_frames_per_beat(const WorldHost* h) {
    double bpm = h->music_bpm > 1.0 ? h->music_bpm : 120.0;
    uint32_t sr = h->music_sr ? h->music_sr : 24000u;
    double fpb = ((double)sr * 60.0) / bpm;
    return fpb < 1.0 ? 1u : (uint64_t)(fpb + 0.5);
}

static void stem_start_ramp(MusicStem* st, double target, double duration_sec) {
    if (target < 0.0) target = 0.0;
    if (target > 1.0) target = 1.0;
    st->pending_fade = 0;
    st->start_gain = st->gain;
    st->target_gain = target;
    if (duration_sec <= 0.0) {
        st->gain = target;
        st->ramp_ticks = 0u;
        st->ramp_elapsed = 0u;
    } else {
        uint32_t ticks = (uint32_t)(duration_sec * 60.0 + 0.5);
        st->ramp_ticks = ticks ? ticks : 1u;
        st->ramp_elapsed = 0u;
    }
}

static void step_music_transport(WorldHost* h) {
    if (!h->music_playing) return;
    uint32_t sr = h->music_sr ? h->music_sr : 24000u;
    uint64_t step = (uint64_t)(sr / 60u);
    uint64_t fpb = music_frames_per_beat(h);
    uint64_t bpb = h->music_beats_per_bar ? h->music_beats_per_bar : 4u;
    uint64_t prev_beat = h->music_frame / fpb;
    uint64_t prev_bar = prev_beat / bpb;
    h->music_frame += step;
    uint64_t cur_beat = h->music_frame / fpb;
    uint64_t cur_bar = cur_beat / bpb;
    int on_beat = (cur_beat != prev_beat);
    int on_bar = (cur_bar != prev_bar);

    for (int i = 0; i < MAX_STEMS; ++i) {
        MusicStem* st = &h->stems[i];
        if (!st->active) continue;
        if (st->pending_fade) {
            if ((st->pending_quantize == 1 && on_beat) || (st->pending_quantize == 2 && on_bar)) {
                stem_start_ramp(st, st->pending_target, st->pending_duration);
                char msg[96];
                snprintf(msg, sizeof(msg), "t=%llu:stem_fire:%d=%.2f",
                         (unsigned long long)h->tick, i + 1, st->target_gain);
                h->event_log_crc = crc32_combine_str(h->event_log_crc, msg);
            }
        }
        if (st->ramp_ticks > 0u) {
            st->ramp_elapsed++;
            if (st->ramp_elapsed >= st->ramp_ticks) {
                st->gain = st->target_gain;
                st->ramp_ticks = 0u;
                st->ramp_elapsed = 0u;
            } else {
                double t = (double)st->ramp_elapsed / (double)st->ramp_ticks;
                st->gain = st->start_gain + (st->target_gain - st->start_gain) * t;
            }
        }
    }
}

#ifdef WAKA_PLAYER_SDL
static int decode_wav_pcm16(const unsigned char* data, size_t sz,
                            int16_t** out_pcm, uint32_t* out_frames,
                            uint32_t* out_channels, uint32_t* out_sr) {
    if (!data || sz < 44u || memcmp(data, "RIFF", 4u) != 0 || memcmp(data + 8u, "WAVE", 4u) != 0)
        return 1;
    uint16_t fmt = 0, ch = 0, bps = 0;
    uint32_t sr = 0;
    const unsigned char* pcm_ptr = NULL;
    uint32_t pcm_bytes = 0;
    size_t pos = 12u;
    while (pos + 8u <= sz) {
        uint32_t clen = rd32(data + pos + 4u);
        if (pos + 8u + clen > sz) break;
        if (memcmp(data + pos, "fmt ", 4u) == 0 && clen >= 16u) {
            fmt = (uint16_t)(data[pos + 8u] | ((uint16_t)data[pos + 9u] << 8u));
            ch  = (uint16_t)(data[pos + 10u] | ((uint16_t)data[pos + 11u] << 8u));
            sr  = rd32(data + pos + 12u);
            bps = (uint16_t)(data[pos + 22u] | ((uint16_t)data[pos + 23u] << 8u));
        } else if (memcmp(data + pos, "data", 4u) == 0) {
            pcm_ptr = data + pos + 8u;
            pcm_bytes = clen;
        }
        pos += 8u + clen + (clen & 1u);
    }
    if (fmt != 1u || bps != 16u || (ch != 1u && ch != 2u) || sr == 0u || !pcm_ptr || pcm_bytes < (uint32_t)(ch * 2u))
        return 1;
    uint32_t frames = pcm_bytes / (uint32_t)(ch * 2u);
    int16_t* buf = (int16_t*)malloc((size_t)frames * (size_t)ch * sizeof(int16_t));
    if (!buf) return 1;
    memcpy(buf, pcm_ptr, (size_t)frames * (size_t)ch * sizeof(int16_t));
    *out_pcm = buf;
    *out_frames = frames;
    *out_channels = ch;
    *out_sr = sr;
    return 0;
}

static void pump_sdl_music_mixer(WorldHost* h) {
    if (!h->audio_dev || !h->music_playing || h->stem_count <= 0) return;
    uint32_t sr = h->music_sr ? h->music_sr : 24000u;
    if (!h->music_stream) {
        SDL_AudioSpec spec;
        spec.format = SDL_AUDIO_S16;
        spec.channels = 2;
        spec.freq = (int)sr;
        h->music_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (h->music_stream) SDL_ResumeAudioStreamDevice(h->music_stream);
    }
    if (!h->music_stream) return;
    const int target_bytes = (int)(sr / 15u) * 4; /* ~66ms stereo S16 buffer */
    int queued = SDL_GetAudioStreamQueued(h->music_stream);
    if (queued >= target_bytes) return;
    uint32_t chunk = sr / 60u;
    if (chunk > 1024u) chunk = 1024u;
    int16_t mix[2048];
    while (queued < target_bytes) {
        for (uint32_t f = 0; f < chunk; ++f) {
            double l = 0.0, r = 0.0;
            uint64_t pos = h->music_mix_cursor++;
            for (int i = 0; i < MAX_STEMS; ++i) {
                const MusicStem* st = &h->stems[i];
                if (!st->active || !st->pcm || st->frame_count == 0u || st->gain <= 0.0005) continue;
                uint32_t idx = (uint32_t)(pos % st->frame_count);
                double g = st->gain;
                if (st->channels == 1u) {
                    double s = (double)st->pcm[idx] * g;
                    l += s; r += s;
                } else {
                    l += (double)st->pcm[idx * 2u] * g;
                    r += (double)st->pcm[idx * 2u + 1u] * g;
                }
            }
            /* Gentle soft saturation to prevent clipping when all 7 stems peak in Climax */
            l *= 0.85; r *= 0.85;
            if (l > 32000.0) l = 32000.0; else if (l < -32000.0) l = -32000.0;
            if (r > 32000.0) r = 32000.0; else if (r < -32000.0) r = -32000.0;
            mix[f * 2u]     = (int16_t)l;
            mix[f * 2u + 1u] = (int16_t)r;
        }
        SDL_PutAudioStreamData(h->music_stream, mix, (int)(chunk * 4u));
        queued += (int)(chunk * 4u);
    }
}
#endif

static void free_music_stems(WorldHost* h) {
#ifdef WAKA_PLAYER_SDL
    for (int i = 0; i < MAX_STEMS; ++i) {
        if (h->stems[i].pcm) { free(h->stems[i].pcm); h->stems[i].pcm = NULL; }
    }
    if (h->music_stream) { SDL_DestroyAudioStream(h->music_stream); h->music_stream = NULL; }
    for (int i = 0; i < MAX_SFX_STREAMS; ++i) {
        if (h->sfx_streams[i]) { SDL_DestroyAudioStream(h->sfx_streams[i]); h->sfx_streams[i] = NULL; }
    }
#else
    (void)h;
#endif
}

static WakaBindStatus bind_audio_music_set_tempo(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 2 || a[0].kind != WAKA_VAL_NUMBER || a[1].kind != WAKA_VAL_NUMBER) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    double bpm = a[0].as.number;
    uint32_t bpb = (uint32_t)a[1].as.number;
    if (bpm < 30.0 || bpm > 300.0 || bpb == 0u || bpb > 16u) return WAKA_BIND_ERR_ARGUMENT;
    h->music_bpm = bpm;
    h->music_beats_per_bar = bpb;
    return WAKA_BIND_OK;
}

static WakaBindStatus bind_audio_music_register_stem(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 3 || a[0].kind != WAKA_VAL_NUMBER || a[1].kind != WAKA_VAL_STRING || a[2].kind != WAKA_VAL_GUID)
        return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    int id = (int)a[0].as.number;
    if (id < 1 || id > MAX_STEMS) return WAKA_BIND_ERR_ARGUMENT;
    MusicStem* st = &h->stems[id - 1];
    if (!st->active) {
        memset(st, 0, sizeof(*st));
        st->active = 1;
        h->stem_count++;
    }
    snprintf(st->label, sizeof(st->label), "%s", a[1].as.string.data);
#ifdef WAKA_PLAYER_SDL
    WakaPackEntryView ev;
    if (h->pack && waka_pack_view_find_guid(h->pack, a[2].as.guid.lo, a[2].as.guid.hi, &ev) == 0 && ev.payload) {
        if (st->pcm) { free(st->pcm); st->pcm = NULL; }
        if (decode_wav_pcm16(ev.payload, ev.payload_size, &st->pcm, &st->frame_count, &st->channels, &st->sample_rate) == 0) {
            h->music_sr = st->sample_rate;
        }
    }
#endif
    if (h->verbose) fprintf(stderr, "[t=%03llu] MUSIC stem #%d (%s) registered\n",
                            (unsigned long long)h->tick, id, st->label);
    return WAKA_BIND_OK;
}

static WakaBindStatus bind_audio_music_start(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    WorldHost* h = (WorldHost*)c->host;
    int restart = (n >= 1 && a[0].kind == WAKA_VAL_BOOL) ? a[0].as.boolean : 0;
    if (restart) {
        h->music_frame = 0u;
#ifdef WAKA_PLAYER_SDL
        h->music_mix_cursor = 0u;
#endif
    }
    h->music_playing = 1;
    return WAKA_BIND_OK;
}

static WakaBindStatus bind_audio_music_pause(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)a; (void)n; (void)out;
    ((WorldHost*)c->host)->music_playing = 0;
    return WAKA_BIND_OK;
}

static WakaBindStatus bind_audio_stem_fade(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 3 || a[0].kind != WAKA_VAL_NUMBER || a[1].kind != WAKA_VAL_NUMBER || a[2].kind != WAKA_VAL_NUMBER)
        return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    int id = (int)a[0].as.number;
    if (id < 1 || id > MAX_STEMS || !h->stems[id - 1].active) return WAKA_BIND_ERR_ARGUMENT;
    stem_start_ramp(&h->stems[id - 1], a[1].as.number, a[2].as.number);
    h->stem_fades++;
    return WAKA_BIND_OK;
}

static WakaBindStatus bind_audio_stem_fade_quantized(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)out;
    if (n < 4 || a[0].kind != WAKA_VAL_NUMBER || a[1].kind != WAKA_VAL_NUMBER ||
        a[2].kind != WAKA_VAL_NUMBER || a[3].kind != WAKA_VAL_STRING) return WAKA_BIND_ERR_ARGUMENT;
    WorldHost* h = (WorldHost*)c->host;
    int id = (int)a[0].as.number;
    if (id < 1 || id > MAX_STEMS || !h->stems[id - 1].active) return WAKA_BIND_ERR_ARGUMENT;
    const char* qstr = a[3].as.string.data;
    int q = -1;
    if (strcmp(qstr, "immediate") == 0) q = 0;
    else if (strcmp(qstr, "next_beat") == 0) q = 1;
    else if (strcmp(qstr, "next_bar") == 0) q = 2;
    else return WAKA_BIND_ERR_ARGUMENT;
    MusicStem* st = &h->stems[id - 1];
    h->stem_fades++;
    if (q == 0 || !h->music_playing) {
        stem_start_ramp(st, a[1].as.number, a[2].as.number);
    } else {
        st->pending_fade = 1;
        st->pending_target = a[1].as.number;
        st->pending_duration = a[2].as.number;
        st->pending_quantize = q;
    }
    return WAKA_BIND_OK;
}

static WakaBindStatus bind_audio_music_bar(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)a; (void)n;
    const WorldHost* h = (const WorldHost*)c->host;
    uint64_t fpb = music_frames_per_beat(h);
    uint64_t bpb = h->music_beats_per_bar ? h->music_beats_per_bar : 4u;
    out->kind = WAKA_VAL_NUMBER;
    out->as.number = (double)((h->music_frame / fpb) / bpb);
    return WAKA_BIND_OK;
}

static WakaBindStatus bind_audio_music_beat(const WakaBindContext* c, const WakaBindValue* a, size_t n, WakaBindValue* out) {
    (void)a; (void)n;
    const WorldHost* h = (const WorldHost*)c->host;
    uint64_t fpb = music_frames_per_beat(h);
    uint64_t bpb = h->music_beats_per_bar ? h->music_beats_per_bar : 4u;
    out->kind = WAKA_VAL_NUMBER;
    out->as.number = (double)((h->music_frame / fpb) % bpb);
    return WAKA_BIND_OK;
}

/* ---------- Generic SAGEBIN1 WRLD chunk parser ---------- */

static int parse_wrld_chunk(WorldHost* h, const unsigned char* bin, size_t bin_sz) {
    if (bin_sz < 16u || memcmp(bin, "SAGEBIN1", 8u) != 0) return 1;
    size_t pos = 8u;
    const unsigned char* wrld = NULL;
    size_t wrld_sz = 0u;
    while (pos + 8u <= bin_sz) {
        uint32_t clen = rd32(bin + pos + 4u);
        if (pos + 8u + clen > bin_sz) return 1;
        if (memcmp(bin + pos, "WRLD", 4u) == 0) { wrld = bin + pos + 8u; wrld_sz = clen; }
        pos += 8u + clen;
    }
    if (!wrld || wrld_sz < 12u) return 1;
    h->map_w = rd32(wrld + 0u);
    h->map_h = rd32(wrld + 4u);
    uint32_t ent_count = rd32(wrld + 8u);
    if (h->map_w == 0 || h->map_w > MAX_MAP_W || h->map_h == 0 || h->map_h > MAX_MAP_H || ent_count > MAX_ENTITIES)
        return 1;
    size_t cur = 12u;
    size_t map_bytes = (size_t)h->map_w * (size_t)h->map_h;
    if (cur + map_bytes > wrld_sz) return 1;
    memcpy(h->tiles, wrld + cur, map_bytes);
    memcpy(h->spawn_tiles, wrld + cur, map_bytes);
    cur += map_bytes;
    h->music_bpm = 120.0;
    h->music_beats_per_bar = 4u;
    h->music_sr = 24000u;

    /* Fixed 208-byte entity descriptor record in WRLD chunk */
    h->entity_count = 0u;
    for (uint32_t i = 0; i < ent_count; ++i) {
        if (cur + 208u > wrld_sz) return 1;
        Entity2D* e = &h->entities[h->entity_count++];
        memset(e, 0, sizeof(*e));
        e->id = rd64(wrld + cur + 0u);
        e->guid.lo = rd64(wrld + cur + 8u);
        e->guid.hi = rd64(wrld + cur + 16u);
        e->x = e->spawn_x = rdf64(wrld + cur + 24u);
        e->y = e->spawn_y = rdf64(wrld + cur + 32u);
        e->half_w = rdf64(wrld + cur + 40u);
        e->half_h = rdf64(wrld + cur + 48u);
        e->trigger_radius = rdf64(wrld + cur + 56u);
        e->sprite_frame = rd32(wrld + cur + 64u);
        e->color[0] = wrld[cur + 68u];
        e->color[1] = wrld[cur + 69u];
        e->color[2] = wrld[cur + 70u];
        uint8_t flags = wrld[cur + 71u];
        e->has_spawn = (flags & 1u) ? 1u : 0u;
        e->has_fixed = (flags & 2u) ? 1u : 0u;
        e->has_despawn = (flags & 4u) ? 1u : 0u;
        memcpy(e->tag, wrld + cur + 72u, 31u);
        memcpy(e->module_name, wrld + cur + 104u, 51u);
        memcpy(e->schema_name, wrld + cur + 156u, 51u);
        e->active = 1u;
        e->visible = 1u;
        cur += 208u;
    }
    return 0;
}

/* ---------- Deterministic Software RGB24 2D Framebuffer ---------- */

static void fill_rect(unsigned char* fb, uint32_t fw, uint32_t fh,
                      int x0, int y0, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    for (int y = y0; y < y0 + h; ++y) {
        if (y < 0 || (uint32_t)y >= fh) continue;
        for (int x = x0; x < x0 + w; ++x) {
            if (x < 0 || (uint32_t)x >= fw) continue;
            size_t idx = ((size_t)y * fw + (size_t)x) * 3u;
            fb[idx] = r; fb[idx + 1] = g; fb[idx + 2] = b;
        }
    }
}

static void blit_rgba_frame(unsigned char* fb, uint32_t fw, uint32_t fh,
                            const unsigned char* tex, size_t tex_sz,
                            uint32_t frame_idx, int dst_x, int dst_y) {
    if (!tex || tex_sz < 16u || memcmp(tex, "RGBA", 4u) != 0) return;
    uint32_t tw = rd32(tex + 4u), th = rd32(tex + 8u), frame_w = rd32(tex + 12u);
    if (!tw || !th || !frame_w || frame_w > tw) return;
    if ((size_t)tw * (size_t)th * 4u + 16u > tex_sz) return;
    uint32_t num_frames = tw / frame_w;
    if (num_frames == 0u) return;
    uint32_t fx = (frame_idx % num_frames) * frame_w;
    const unsigned char* pix = tex + 16u;
    for (uint32_t y = 0; y < th; ++y) {
        int dy = dst_y + (int)y;
        if (dy < 0 || (uint32_t)dy >= fh) continue;
        for (uint32_t x = 0; x < frame_w; ++x) {
            int dx = dst_x + (int)x;
            if (dx < 0 || (uint32_t)dx >= fw) continue;
            size_t si = ((size_t)y * tw + (size_t)(fx + x)) * 4u;
            uint32_t a = pix[si + 3u];
            if (a == 0u) continue;
            size_t di = ((size_t)dy * fw + (size_t)dx) * 3u;
            if (a == 255u) {
                fb[di] = pix[si]; fb[di + 1] = pix[si + 1]; fb[di + 2] = pix[si + 2];
            } else {
                uint32_t inv = 255u - a;
                fb[di]     = (unsigned char)((pix[si]     * a + fb[di]     * inv) / 255u);
                fb[di + 1] = (unsigned char)((pix[si + 1] * a + fb[di + 1] * inv) / 255u);
                fb[di + 2] = (unsigned char)((pix[si + 2] * a + fb[di + 2] * inv) / 255u);
            }
        }
    }
}

static void compute_camera(const WorldHost* h, uint32_t fw, uint32_t fh, int* out_cx, int* out_cy) {
    int world_w = (int)(h->map_w * TILE_PX);
    int world_h = (int)(h->map_h * TILE_PX);
    if (world_w <= (int)fw && world_h <= (int)fh) {
        *out_cx = 0;
        *out_cy = 0;
        return;
    }
    int cx = 0, cy = 0;
    for (size_t i = 0; i < h->entity_count; ++i) {
        if (h->entities[i].active && strcmp(h->entities[i].tag, "player") == 0) {
            cx = (int)floor(h->entities[i].x * TILE_PX) - (int)(fw / 2u);
            cy = (int)floor(h->entities[i].y * TILE_PX) - (int)(fh / 2u);
            break;
        }
    }
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx > world_w - (int)fw) cx = world_w - (int)fw;
    if (cy > world_h - (int)fh) cy = world_h - (int)fh;
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    *out_cx = cx;
    *out_cy = cy;
}

static void render_frame(const WorldHost* h, unsigned char* fb, uint32_t fw, uint32_t fh) {
    int cam_x = 0, cam_y = 0;
    compute_camera(h, fw, fh, &cam_x, &cam_y);
    WakaPackEntryView tiles_tex;
    int has_tiles = (h->pack && waka_pack_view_find_path(h->pack, "textures/tiles.rgba", &tiles_tex) == 0);
    int tx0 = cam_x / TILE_PX; if (tx0 < 0) tx0 = 0;
    int ty0 = cam_y / TILE_PX; if (ty0 < 0) ty0 = 0;
    int tx1 = (cam_x + (int)fw) / TILE_PX + 1; if (tx1 > (int)h->map_w) tx1 = (int)h->map_w;
    int ty1 = (cam_y + (int)fh) / TILE_PX + 1; if (ty1 > (int)h->map_h) ty1 = (int)h->map_h;
    for (int ty = ty0; ty < ty1; ++ty) {
        for (int tx = tx0; tx < tx1; ++tx) {
            uint8_t t = h->tiles[(uint32_t)ty * h->map_w + (uint32_t)tx];
            int sx = tx * TILE_PX - cam_x;
            int sy = ty * TILE_PX - cam_y;
            if (has_tiles) {
                blit_rgba_frame(fb, fw, fh, tiles_tex.payload, tiles_tex.payload_size,
                                (uint32_t)t, sx, sy);
            } else {
                uint8_t r = 34, g = 38, b = 46;
                if (t >= 1u && t <= 15u) { r = 74; g = 80; b = 96; }
                else if ((tx + ty) & 1u) { r = 40; g = 44; b = 54; }
                fill_rect(fb, fw, fh, sx, sy, TILE_PX, TILE_PX, r, g, b);
            }
        }
    }
    /* Pass 0: trigger/prop entities; Pass 1: foreground actors; Pass 2: VFX overlays (explosion). */
    for (int pass = 0; pass < 3; ++pass) {
        for (size_t i = 0; i < h->entity_count; ++i) {
            const Entity2D* e = &h->entities[i];
            if (!e->active || !e->visible || (e->half_w <= 0.0 && e->half_h <= 0.0)) continue;
            int epass = (strcmp(e->tag, "explosion") == 0) ? 2 : ((e->trigger_radius <= 0.0) ? 1 : 0);
            if (epass != pass) continue;
            char tpath[64];
            snprintf(tpath, sizeof(tpath), "textures/%s.rgba", e->tag);
            WakaPackEntryView etex;
            if (h->pack && waka_pack_view_find_path(h->pack, tpath, &etex) == 0 &&
                etex.payload && etex.payload_size >= 16u && memcmp(etex.payload, "RGBA", 4u) == 0) {
                uint32_t th = rd32(etex.payload + 8u);
                uint32_t frame_w = rd32(etex.payload + 12u);
                int cx = (int)floor(e->x * TILE_PX) - (int)(frame_w / 2u) - cam_x;
                int cy = (int)floor(e->y * TILE_PX) - (int)(th / 2u) - cam_y;
                blit_rgba_frame(fb, fw, fh, etex.payload, etex.payload_size, e->sprite_frame, cx, cy);
            } else {
                int px = (int)floor((e->x - e->half_w) * TILE_PX) - cam_x;
                int py = (int)floor((e->y - e->half_h) * TILE_PX) - cam_y;
                int pw = (int)floor(e->half_w * 2.0 * TILE_PX);
                int ph = (int)floor(e->half_h * 2.0 * TILE_PX);
                uint8_t r = e->color[0], g = e->color[1], b = e->color[2];
                if (e->sprite_frame > 0u) {
                    r = (uint8_t)(r / 2u + 110u);
                    g = (uint8_t)(g / 2u + 125u);
                    b = (uint8_t)(b / 2u + 40u);
                }
                fill_rect(fb, fw, fh, px, py, pw, ph, r, g, b);
            }
        }
    }
    if (h->tint_alpha > 0.001f) {
        uint32_t a = (uint32_t)(h->tint_alpha * 255.0f + 0.5f);
        if (a > 200u) a = 200u;
        uint32_t inv = 255u - a;
        size_t px_count = (size_t)fw * (size_t)fh;
        for (size_t k = 0; k < px_count; ++k) {
            size_t di = k * 3u;
            fb[di]     = (unsigned char)((h->tint_r * a + fb[di]     * inv) / 255u);
            fb[di + 1] = (unsigned char)((h->tint_g * a + fb[di + 1] * inv) / 255u);
            fb[di + 2] = (unsigned char)((h->tint_b * a + fb[di + 2] * inv) / 255u);
        }
    }
    for (size_t i = 0; i < MAX_PROMPTS; ++i) {
        if (!h->prompts[i].active) continue;
        const Entity2D* e = NULL;
        for (size_t k = 0; k < h->entity_count; ++k)
            if (h->entities[k].id == h->prompts[i].entity_id) { e = &h->entities[k]; break; }
        if (e) {
            int px = (int)floor(e->x * TILE_PX) - 24 - cam_x;
            int py = (int)floor(e->y * TILE_PX) - 28 - cam_y;
            fill_rect(fb, fw, fh, px, py, 48, 10, 245, 220, 90);
        }
    }
    if (h->banner[0]) {
        uint8_t br = 60, bg = 180, bb = 110;
        if (strstr(h->banner, "Caught") != NULL || strstr(h->banner, "ESCAPE") != NULL || strstr(h->banner, "Danger") != NULL) {
            br = 210; bg = 65; bb = 65;
        } else if (strstr(h->banner, "Cave") != NULL) {
            br = 55; bg = 95; bb = 175;
        } else if (strstr(h->banner, "Vault") != NULL) {
            br = 195; bg = 150; bb = 45;
        } else if (strstr(h->banner, "Jungle") != NULL) {
            br = 55; bg = 145; bb = 80;
        } else if (strstr(h->banner, "Beach") != NULL) {
            br = 45; bg = 145; bb = 175;
        }
        fill_rect(fb, fw, fh, 0, 0, (int)fw, 14, br, bg, bb);
    }
    /* Adaptive stem meter bar in bottom strip (only when stems are registered) */
    if (h->stem_count > 0 && fh >= 32u) {
        int bar_y = (int)fh - 16;
        fill_rect(fb, fw, fh, 0, bar_y, (int)fw, 16, 16, 20, 28);
        int bx = 6;
        for (int i = 0; i < MAX_STEMS; ++i) {
            const MusicStem* st = &h->stems[i];
            if (!st->active) continue;
            int w = 52;
            fill_rect(fb, fw, fh, bx, bar_y + 3, w, 10, 36, 42, 56);
            int fill_w = (int)(st->gain * (double)w + 0.5);
            if (fill_w > 0) {
                uint8_t cr = 75, cg = 210, cb = 140;
                if (i == 3 || i == 5) { cr = 240; cg = 115; cb = 75; } /* drums/brass warm */
                else if (i == 1 || i == 2) { cr = 95; cg = 185; cb = 245; } /* synth/bass cyan */
                fill_rect(fb, fw, fh, bx, bar_y + 3, fill_w, 10, cr, cg, cb);
            }
            bx += w + 6;
            if (bx + w > (int)fw) break;
        }
    }
}

static void write_ppm(const char* dir, uint64_t tick, const unsigned char* fb, uint32_t fw, uint32_t fh) {
    char path[512];
    snprintf(path, sizeof(path), "%s/frame_%04llu.ppm", dir, (unsigned long long)tick);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", fw, fh);
    fwrite(fb, 1, (size_t)fw * fh * 3u, f);
    fclose(f);
}

static unsigned char* read_file_all(const char* path, size_t* out_sz) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    unsigned char* b = (unsigned char*)malloc((size_t)sz);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
    fclose(f);
    *out_sz = (size_t)sz;
    return b;
}

static size_t load_input_script(const char* path, InputCmd* cmds, size_t cap) {
    FILE* f = fopen(path, "r");
    if (!f) return 0u;
    size_t n = 0u;
    char line[256];
    while (fgets(line, sizeof(line), f) && n < cap) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        unsigned long long s = 0, e = 0;
        double ax = 0, ay = 0;
        int inter = 0, rest = 0;
        if (sscanf(line, "%llu %llu %lf %lf %d %d", &s, &e, &ax, &ay, &inter, &rest) == 6) {
            cmds[n].start_tick = s; cmds[n].end_tick = e;
            cmds[n].ax = ax; cmds[n].ay = ay;
            cmds[n].interact = inter; cmds[n].restart = rest;
            n++;
        }
    }
    fclose(f);
    return n;
}

static void extract_container_hashes(const unsigned char* wak, size_t sz,
                                     unsigned char effx[32], int* has_e,
                                     unsigned char deps[32], int* has_d) {
    *has_e = 0; *has_d = 0;
    if (sz < 16u || memcmp(wak, "SAGEWAK1", 8u) != 0) return;
    uint32_t count = (uint32_t)wak[12];
    for (uint32_t i = 0; i < count && 16u + 24u * (i + 1u) <= sz; ++i) {
        const unsigned char* row = wak + 16u + 24u * i;
        uint64_t off = rd64(row + 8u), len = rd64(row + 16u);
        if (off > sz || len > sz - off) continue;
        if (memcmp(row, "EFFX", 4u) == 0 && len > 2u) { waka_sha256(wak + off, (size_t)len, effx); *has_e = 1; }
        else if (memcmp(row, "DEPS", 4u) == 0 && len > 2u) { waka_sha256(wak + off, (size_t)len, deps); *has_d = 1; }
    }
}

int main(int argc, char** argv) {
    const char* pack_path = NULL;
    const char* scene_vpath = "scenes/room_01";
    const char* input_path = NULL;
    const char* dump_dir = NULL;
    const char* golden_crc = NULL;
    uint64_t total_ticks = 300u;
    int verbose = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--pack") == 0 && i + 1 < argc) pack_path = argv[++i];
        else if (strcmp(argv[i], "--scene") == 0 && i + 1 < argc) scene_vpath = argv[++i];
        else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) input_path = argv[++i];
        else if (strcmp(argv[i], "--ticks") == 0 && i + 1 < argc) total_ticks = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--golden") == 0 && i + 1 < argc) golden_crc = argv[++i];
        else if (strcmp(argv[i], "--dump-ppm") == 0 && i + 1 < argc) dump_dir = argv[++i];
        else if (strcmp(argv[i], "--headless") == 0) { /* default mode */ }
        else if (strcmp(argv[i], "--verbose") == 0) verbose = 1;
    }
    if (!pack_path) {
        fprintf(stderr, "usage: waka_player --pack <file.sagepack> [--scene <vpath>] [--headless]\n"
                        "       [--input <script.txt>] [--ticks N] [--golden HEX] [--dump-ppm DIR] [--verbose]\n");
        return 2;
    }

    size_t pack_sz = 0;
    unsigned char* pack_bytes = read_file_all(pack_path, &pack_sz);
    if (!pack_bytes) { fprintf(stderr, "waka_player: cannot read %s\n", pack_path); return 1; }

    WakaPackView pack;
    if (waka_pack_view_open(pack_bytes, pack_sz, &pack) != 0) {
        fprintf(stderr, "waka_player: invalid SAGEPAK2 archive %s\n", pack_path);
        free(pack_bytes);
        return 1;
    }

    WakaPackEntryView scene_ev;
    if (waka_pack_view_find_path(&pack, scene_vpath, &scene_ev) != 0) {
        char alt[128];
        snprintf(alt, sizeof(alt), "%s.sagebin", scene_vpath);
        if (waka_pack_view_find_path(&pack, alt, &scene_ev) != 0) {
            fprintf(stderr, "waka_player: scene '%s' not found in pack\n", scene_vpath);
            free(pack_bytes);
            return 1;
        }
    }

    WorldHost host;
    memset(&host, 0, sizeof(host));
    host.pack = &pack;
    host.verbose = verbose;
    if (parse_wrld_chunk(&host, scene_ev.payload, scene_ev.payload_size) != 0) {
        fprintf(stderr, "waka_player: failed to parse SAGEBIN1 WRLD chunk\n");
        free(pack_bytes);
        return 1;
    }

    WakaWaitOps wops = { wh_wait_poll, wh_wait_signal, wh_wait_cancel };
    WakaEntityOps eops = { wh_resolve_entity };
    WakaHostOps hops;
    memset(&hops, 0, sizeof(hops));
    hops.abi_version = WAKA_ABI_VERSION;
    hops.struct_size = sizeof(hops);
    hops.user = &host;
    hops.alloc = wh_alloc;
    hops.realloc = wh_realloc;
    hops.free = wh_free;
    hops.ticks = wh_ticks;
    hops.waits = &wops;
    hops.entities = &eops;

    WakaVm* vm = waka_vm_create(&hops, 16u * 1024u * 1024u);
    if (!vm) { free(pack_bytes); return 1; }
    host.vm = vm;

    static const WakaBindFnDesc kBindings[] = {
        { "sage.input.axis_x",            "bind_input_axis_x",     WAKA_EFFECT_READ,     0, bind_input_axis_x,     NULL },
        { "sage.input.axis_y",            "bind_input_axis_y",     WAKA_EFFECT_READ,     0, bind_input_axis_y,     NULL },
        { "sage.ecs.get_pos",             "bind_ecs_get_pos",      WAKA_EFFECT_READ,     1, bind_ecs_get_pos,      NULL },
        { "sage.ecs.set_pos",             "bind_ecs_set_pos",      WAKA_EFFECT_WRITE,    3, bind_ecs_set_pos,      NULL },
        { "sage.ecs.reset_all_positions", "bind_ecs_reset_all",    WAKA_EFFECT_WRITE,    0, bind_ecs_reset_all,    NULL },
        { "sage.ecs.set_sprite_frame",    "bind_ecs_set_frame",    WAKA_EFFECT_WRITE,    2, bind_ecs_set_frame,    NULL },
        { "sage.ecs.set_visible",         "bind_ecs_set_visible",  WAKA_EFFECT_WRITE,    2, bind_ecs_set_visible,  NULL },
        { "sage.ecs.set_tile",            "bind_ecs_set_tile",     WAKA_EFFECT_WRITE,    3, bind_ecs_set_tile,     NULL },
        { "sage.ecs.find_by_tag",         "bind_ecs_find_by_tag",  WAKA_EFFECT_READ,     1, bind_ecs_find_by_tag,  NULL },
        { "sage.phys.move_and_slide",     "bind_phys_move_slide",  WAKA_EFFECT_WRITE,    3, bind_phys_move_slide,  NULL },
        { "sage.phys.await_overlap_enter","bind_phys_await_enter", WAKA_EFFECT_SUSPENDS, 2, bind_phys_await_enter, NULL },
        { "sage.phys.await_overlap_exit", "bind_phys_await_exit",  WAKA_EFFECT_SUSPENDS, 2, bind_phys_await_exit,  NULL },
        { "sage.audio.play",              "bind_audio_play",       WAKA_EFFECT_DEFERRED, 1, bind_audio_play,       NULL },
        { "sage.audio.music_set_tempo",   "bind_audio_music_set_tempo",     WAKA_EFFECT_DEFERRED, 2, bind_audio_music_set_tempo,     NULL },
        { "sage.audio.music_register_stem","bind_audio_music_register_stem",WAKA_EFFECT_DEFERRED, 3, bind_audio_music_register_stem, NULL },
        { "sage.audio.music_start",       "bind_audio_music_start",         WAKA_EFFECT_DEFERRED, 1, bind_audio_music_start,         NULL },
        { "sage.audio.music_pause",       "bind_audio_music_pause",         WAKA_EFFECT_DEFERRED, 0, bind_audio_music_pause,         NULL },
        { "sage.audio.stem_fade",         "bind_audio_stem_fade",           WAKA_EFFECT_DEFERRED, 3, bind_audio_stem_fade,           NULL },
        { "sage.audio.stem_fade_quantized","bind_audio_stem_fade_quantized",WAKA_EFFECT_DEFERRED, 4, bind_audio_stem_fade_quantized, NULL },
        { "sage.audio.music_bar",         "bind_audio_music_bar",           WAKA_EFFECT_READ,     0, bind_audio_music_bar,           NULL },
        { "sage.audio.music_beat",        "bind_audio_music_beat",          WAKA_EFFECT_READ,     0, bind_audio_music_beat,          NULL },
        { "sage.events.post",             "bind_events_post",      WAKA_EFFECT_DEFERRED, 2, bind_events_post,      NULL },
        { "sage.ui.show_prompt",          "bind_ui_show_prompt",   WAKA_EFFECT_WRITE,    2, bind_ui_show_prompt,   NULL },
        { "sage.ui.hide_prompt",          "bind_ui_hide_prompt",   WAKA_EFFECT_WRITE,    1, bind_ui_hide_prompt,   NULL },
        { "sage.ui.set_banner",           "bind_ui_set_banner",    WAKA_EFFECT_DEFERRED, 1, bind_ui_set_banner,    NULL },
        { "sage.ui.set_mood_tint",        "bind_ui_set_mood_tint", WAKA_EFFECT_DEFERRED, 4, bind_ui_set_mood_tint, NULL },
        { "sage.time.ticks",              "bind_time_ticks",       WAKA_EFFECT_READ,     0, bind_time_ticks,       NULL },
    };
    WakaBindContext bctx;
    memset(&bctx, 0, sizeof(bctx));
    bctx.abi_version = WAKA_BIND_ABI_VERSION;
    bctx.struct_size = sizeof(bctx);
    bctx.host = &host;
    if (waka_vm_register_bindings(vm, kBindings, sizeof(kBindings) / sizeof(kBindings[0]), &bctx) != 0) {
        fprintf(stderr, "waka_player: failed to register bindings\n");
        waka_vm_destroy(vm); free(pack_bytes); return 1;
    }

    /* 1. Load @assets digest script first (if packed as scripts/assets.digest.wak), then all other SAGE_ASSET_SCRIPT entries. */
    char err[256] = {0};
    WakaPackEntryView ev;
    if (waka_pack_view_find_path(&pack, "scripts/assets.digest.wak", &ev) == 0 && ev.asset_type == WAKA_PACK2_ASSET_SCRIPT) {
        unsigned char eh[32], dh[32]; int he = 0, hd = 0;
        extract_container_hashes(ev.payload, ev.payload_size, eh, &he, dh, &hd);
        WakaContainerPolicy pol = { WAKA_ABI_VERSION, 1u, 255u, he ? eh : NULL, hd ? dh : NULL };
        if (waka_vm_load_container(vm, "@assets", ev.payload, ev.payload_size, &pol, err, sizeof(err)) != 0) {
            fprintf(stderr, "waka_player: load @assets failed: %s\n", err);
            waka_vm_destroy(vm); free(pack_bytes); return 1;
        }
    }

    uint32_t entry_count = waka_pack_view_count(&pack);
    for (uint32_t i = 0; i < entry_count; ++i) {
        if (waka_pack_view_entry(&pack, i, &ev) != 0) continue;
        if (ev.asset_type != WAKA_PACK2_ASSET_SCRIPT || !ev.virtual_path) continue;
        if (strcmp(ev.virtual_path, "scripts/assets.digest.wak") == 0) continue;
        /* Derive module name from basename without extension (e.g. "scripts/chest.wak" -> "chest") */
        const char* base = strrchr(ev.virtual_path, '/');
        base = base ? base + 1 : ev.virtual_path;
        char mod_name[64];
        snprintf(mod_name, sizeof(mod_name), "%s", base);
        char* dot = strrchr(mod_name, '.');
        if (dot) *dot = '\0';
        unsigned char eh[32], dh[32]; int he = 0, hd = 0;
        extract_container_hashes(ev.payload, ev.payload_size, eh, &he, dh, &hd);
        WakaContainerPolicy pol = { WAKA_ABI_VERSION, 1u, 255u, he ? eh : NULL, hd ? dh : NULL };
        if (waka_vm_load_container(vm, mod_name, ev.payload, ev.payload_size, &pol, err, sizeof(err)) != 0) {
            fprintf(stderr, "waka_player: load script '%s' failed: %s\n", ev.virtual_path, err);
            waka_vm_destroy(vm); free(pack_bytes); return 1;
        }
    }

    /* 2. Populate component pool from SAGEBIN1 scene (restoring inspector-edited fields), then map GUIDs to scene owner IDs. */
    WakaComponentPool* pool = waka_vm_pool(vm);
    /* Deserialize into pool using temporary owners, then re-attach with exact WRLD entity owners by GUID, OR
     * simpler: deserialize into a temp pool and copy? Even simpler: attach each WRLD entity first, then apply
     * SAGEBIN1 scene overrides? Wait: waka_pool_deserialize assigns sequential owners starting at base_owner=1!
     * And WRLD entities carry their exact GUIDs! So deserialize with base_owner=10000 and match by GUID, OR
     * let WRLD entity IDs match the canonical GUID order! Even cleaner: use a scratch pool to load SAGEBIN1,
     * attach each WRLD entity with its exact owner ID, and copy all field values matched by (schema, GUID)! */
    if (waka_pool_deserialize(pool, scene_ev.payload, scene_ev.payload_size, 1u) != 0) {
        fprintf(stderr, "waka_player: SAGEBIN1 component pool deserialize failed\n");
        waka_vm_destroy(vm); free(pack_bytes); return 1;
    }

    /* Sync WRLD entity IDs to the deserialized pool owner IDs via persistent 128-bit WakaGuid! */
    size_t sc_cnt = waka_pool_schema_count(pool);
    for (size_t i = 0; i < host.entity_count; ++i) {
        Entity2D* e = &host.entities[i];
        if (!e->schema_name[0]) continue;
        const WakaComponentSchema* sc = waka_pool_find_schema(pool, e->schema_name);
        if (!sc) { fprintf(stderr, "waka_player: unknown schema '%s'\n", e->schema_name); waka_vm_destroy(vm); free(pack_bytes); return 1; }
        /* Locate deserialized owner ID carrying e->guid in schema sc */
        WakaOwnerId matched_owner = 0u;
        for (WakaOwnerId cand = 1u; cand <= (WakaOwnerId)(sc_cnt * 64u + 64u); ++cand) {
            WakaGuid g = {0, 0};
            if (waka_pool_instance_guid(pool, sc->id, cand, &g) == 0 &&
                g.lo == e->guid.lo && g.hi == e->guid.hi) {
                matched_owner = cand;
                break;
            }
        }
        if (matched_owner == 0u) {
            if (waka_pool_attach(pool, sc->id, e->id, e->guid) != 0) {
                fprintf(stderr, "waka_player: attach '%s' failed\n", e->schema_name);
                waka_vm_destroy(vm); free(pack_bytes); return 1;
            }
        } else {
            e->id = matched_owner;
        }
    }

    /* 3. Spawn component fibers and register fixed hooks from scene descriptors. */
    for (size_t i = 0; i < host.entity_count; ++i) {
        const Entity2D* e = &host.entities[i];
        if (!e->module_name[0] || !e->schema_name[0]) continue;
        if (e->has_spawn) {
            if (waka_vm_spawn_component(vm, e->id, e->module_name, e->schema_name, "on_spawn", err, sizeof(err)) == 0) {
                fprintf(stderr, "waka_player: spawn %s.%s failed: %s\n", e->module_name, e->schema_name, err);
                waka_vm_destroy(vm); free(pack_bytes); return 1;
            }
        }
        if (e->has_fixed) {
            if (waka_vm_register_component_fixed(vm, e->id, e->module_name, e->schema_name, "on_fixed") != 0) {
                fprintf(stderr, "waka_player: register_fixed %s failed\n", e->module_name);
                waka_vm_destroy(vm); free(pack_bytes); return 1;
            }
        }
    }

    InputCmd cmds[MAX_INPUT_CMDS];
    size_t cmd_count = input_path ? load_input_script(input_path, cmds, MAX_INPUT_CMDS) : 0u;

    uint32_t view_w = (host.map_w > VIEW_TILES_W || host.map_h > VIEW_TILES_H) ? VIEW_TILES_W : host.map_w;
    uint32_t view_h = (host.map_w > VIEW_TILES_W || host.map_h > VIEW_TILES_H) ? VIEW_TILES_H : host.map_h;
    uint32_t fw = view_w * TILE_PX, fh = view_h * TILE_PX;
    unsigned char* fb = (unsigned char*)malloc((size_t)fw * fh * 3u);
    if (!fb) { free_music_stems(&host); waka_vm_destroy(vm); free(pack_bytes); return 1; }

#ifdef WAKA_PLAYER_SDL
    int interactive = (input_path == NULL && golden_crc == NULL && dump_dir == NULL);
    if (interactive) {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
            fprintf(stderr, "waka_player_sdl: SDL_Init failed: %s\n", SDL_GetError());
            free_music_stems(&host); free(fb); waka_vm_destroy(vm); free(pack_bytes); return 1;
        }
        host.audio_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
        const int scale = (fw > 384u) ? 2 : 3;
        SDL_Window* win = SDL_CreateWindow("Vault — Waka Player (WASD/Arrows, B/Space=Interact, R=Restart, Esc=Quit)",
                                           (int)fw * scale, (int)fh * scale, 0);
        SDL_Renderer* ren = win ? SDL_CreateRenderer(win, NULL) : NULL;
        SDL_Texture* tex = ren ? SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STREAMING, (int)fw, (int)fh) : NULL;
        if (!win || !ren || !tex) {
            fprintf(stderr, "waka_player_sdl: SDL window/renderer failed: %s\n", SDL_GetError());
            if (tex) SDL_DestroyTexture(tex);
            if (ren) SDL_DestroyRenderer(ren);
            if (win) SDL_DestroyWindow(win);
            free_music_stems(&host);
            SDL_Quit(); free(fb); waka_vm_destroy(vm); free(pack_bytes); return 1;
        }
        SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_NEAREST);
        SDL_RaiseWindow(win);

        int running = 1;
        uint64_t tk = 0;
        const Uint64 step_ns = 16666667ULL; /* 60 Hz */
        Uint64 next_tick_ns = SDL_GetTicksNS();
        while (running) {
            SDL_Event ev_sdl;
            while (SDL_PollEvent(&ev_sdl)) {
                if (ev_sdl.type == SDL_EVENT_QUIT) running = 0;
                else if (ev_sdl.type == SDL_EVENT_KEY_DOWN && !ev_sdl.key.repeat) {
                    if (ev_sdl.key.scancode == SDL_SCANCODE_ESCAPE) running = 0;
                    else if (ev_sdl.key.scancode == SDL_SCANCODE_B || ev_sdl.key.scancode == SDL_SCANCODE_SPACE ||
                             ev_sdl.key.scancode == SDL_SCANCODE_E || ev_sdl.key.scancode == SDL_SCANCODE_RETURN)
                        waka_vm_post_event(vm, "input.interact");
                    else if (ev_sdl.key.scancode == SDL_SCANCODE_R)
                        waka_vm_post_event(vm, "input.restart");
                }
            }
            const bool* keys = SDL_GetKeyboardState(NULL);
            host.axis_x = (keys[SDL_SCANCODE_D] || keys[SDL_SCANCODE_RIGHT] ? 1.0 : 0.0) -
                          (keys[SDL_SCANCODE_A] || keys[SDL_SCANCODE_LEFT]  ? 1.0 : 0.0);
            host.axis_y = (keys[SDL_SCANCODE_S] || keys[SDL_SCANCODE_DOWN]  ? 1.0 : 0.0) -
                          (keys[SDL_SCANCODE_W] || keys[SDL_SCANCODE_UP]    ? 1.0 : 0.0);

            host.tick = tk++;
            update_overlap_waits(&host);
            if (waka_vm_step(vm, err, sizeof(err)) != 0) {
                fprintf(stderr, "waka_player_sdl: tick %llu script error: %s\n", (unsigned long long)host.tick, err);
                running = 0;
                break;
            }
            update_overlap_waits(&host);
            step_music_transport(&host);
            pump_sdl_music_mixer(&host);

            int cam_x = 0, cam_y = 0;
            compute_camera(&host, fw, fh, &cam_x, &cam_y);
            render_frame(&host, fb, fw, fh);
            SDL_UpdateTexture(tex, NULL, fb, (int)(fw * 3u));
            SDL_RenderClear(ren);
            SDL_SetRenderScale(ren, 1.0f, 1.0f);
            SDL_RenderTexture(ren, tex, NULL, NULL);

            /* Crisp 2x HUD text overlay for prompts, banner, & live stem labels */
            SDL_SetRenderScale(ren, 2.0f, 2.0f);
            for (size_t i = 0; i < MAX_PROMPTS; ++i) {
                if (!host.prompts[i].active) continue;
                const Entity2D* pe = find_entity(&host, host.prompts[i].entity_id);
                if (!pe) continue;
                float px = (float)((pe->x * TILE_PX - 22.0 - (double)cam_x) * scale / 2.0);
                float py = (float)((pe->y * TILE_PX - 27.0 - (double)cam_y) * scale / 2.0);
                SDL_SetRenderDrawColor(ren, 25, 22, 18, 255);
                SDL_RenderDebugText(ren, px, py, host.prompts[i].text);
            }
            if (host.banner[0]) {
                SDL_SetRenderDrawColor(ren, 255, 255, 255, 255);
                SDL_RenderDebugText(ren, 12.0f, 4.0f, host.banner);
            }
            if (host.stem_count > 0) {
                float bx = 8.0f * scale / 2.0f;
                float by = (float)((fh - 13u) * scale) / 2.0f;
                SDL_SetRenderDrawColor(ren, 18, 20, 26, 255);
                for (int i = 0; i < MAX_STEMS; ++i) {
                    if (!host.stems[i].active) continue;
                    SDL_RenderDebugText(ren, bx, by, host.stems[i].label);
                    bx += 58.0f * scale / 2.0f;
                }
            } else {
                SDL_SetRenderDrawColor(ren, 225, 225, 235, 220);
                SDL_RenderDebugText(ren, 10.0f, (float)(fh * scale / 2 - 14),
                                    "WASD/Arrows: Move | B/Space: Interact | R: Restart | Esc: Quit");
            }
            SDL_RenderPresent(ren);

            next_tick_ns += step_ns;
            Uint64 now_ns = SDL_GetTicksNS();
            if (next_tick_ns > now_ns) SDL_DelayNS(next_tick_ns - now_ns);
            else next_tick_ns = now_ns;
        }
        SDL_DestroyTexture(tex);
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        free_music_stems(&host);
        if (host.audio_dev) SDL_CloseAudioDevice(host.audio_dev);
        SDL_Quit();
        for (size_t i = 0; i < host.entity_count; ++i) {
            const Entity2D* e = &host.entities[i];
            waka_vm_despawn(vm, e->id, e->module_name[0] ? e->module_name : NULL,
                            e->has_despawn ? "on_despawn" : NULL, err, sizeof(err));
        }
        free(fb); waka_vm_destroy(vm); free(pack_bytes);
        return 0;
    }
#endif

    uint32_t frame_crc = 0u;
    for (uint64_t tk = 0; tk < total_ticks; ++tk) {
        host.tick = tk;
        host.axis_x = 0.0; host.axis_y = 0.0;
        host.interact_down = 0; host.restart_down = 0;
        for (size_t c = 0; c < cmd_count; ++c) {
            if (tk >= cmds[c].start_tick && tk <= cmds[c].end_tick) {
                host.axis_x = cmds[c].ax;
                host.axis_y = cmds[c].ay;
                host.interact_down = cmds[c].interact;
                host.restart_down = cmds[c].restart;
            }
        }
        if (host.interact_down && !host.prev_interact_down) waka_vm_post_event(vm, "input.interact");
        if (host.restart_down && !host.prev_restart_down) waka_vm_post_event(vm, "input.restart");
        host.prev_interact_down = host.interact_down;
        host.prev_restart_down = host.restart_down;

        update_overlap_waits(&host);
        if (waka_vm_step(vm, err, sizeof(err)) != 0) {
            fprintf(stderr, "waka_player: tick %llu script error: %s\n", (unsigned long long)tk, err);
            free_music_stems(&host); free(fb); waka_vm_destroy(vm); free(pack_bytes); return 1;
        }
        update_overlap_waits(&host);
        step_music_transport(&host);

        render_frame(&host, fb, fw, fh);
        uint32_t cur_crc = waka_crc32(fb, (size_t)fw * fh * 3u);
        uint32_t pair[3] = { frame_crc, cur_crc, host.event_log_crc };
        frame_crc = waka_crc32(pair, sizeof(pair));

        if (dump_dir) {
            int should_dump = (tk == 0 || tk == total_ticks - 1);
            if (total_ticks <= 400u) {
                if (tk == 55 || tk == 110 || tk == 165 || tk == 220) should_dump = 1;
            } else {
                uint64_t stride = total_ticks / 8u;
                if (stride > 0u && (tk % stride) == 0u) should_dump = 1;
            }
            if (should_dump) write_ppm(dump_dir, tk, fb, fw, fh);
        }
    }

    for (size_t i = 0; i < host.entity_count; ++i) {
        const Entity2D* e = &host.entities[i];
        waka_vm_despawn(vm, e->id, e->module_name[0] ? e->module_name : NULL,
                        e->has_despawn ? "on_despawn" : NULL, err, sizeof(err));
    }

    free_music_stems(&host);
    free(fb);
    waka_vm_destroy(vm);
    free(pack_bytes);

    if (host.allocations != 0u) {
        fprintf(stderr, "waka_player: leaked %zu host allocations\n", host.allocations);
        return 1;
    }

    if (host.stem_count > 0) {
        printf("waka_player ticks=%llu golden_crc32=%08x audio_plays=%u stem_fades=%u prompts_shown=%u prompts_hidden=%u banner=\"%s\" leaks=%zu\n",
               (unsigned long long)total_ticks, frame_crc, host.audio_plays, host.stem_fades,
               host.prompts_shown, host.prompts_hidden, host.banner, host.allocations);
    } else {
        printf("waka_player ticks=%llu golden_crc32=%08x audio_plays=%u prompts_shown=%u prompts_hidden=%u banner=\"%s\" leaks=%zu\n",
               (unsigned long long)total_ticks, frame_crc, host.audio_plays,
               host.prompts_shown, host.prompts_hidden, host.banner, host.allocations);
    }

    if (golden_crc && golden_crc[0]) {
        unsigned long exp = strtoul(golden_crc, NULL, 16);
        if ((uint32_t)exp != frame_crc) {
            fprintf(stderr, "waka_player: golden CRC32 mismatch expected=%08lx actual=%08x\n", exp, frame_crc);
            return 1;
        }
    }
    return 0;
}
