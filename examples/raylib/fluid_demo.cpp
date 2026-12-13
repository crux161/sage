/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M20/M28 interactive three-tier fluid & volume sandbox (sage_fluid_demo).
 *
 * Public APIs only (no Vulkan/SDL headers):
 *   Tier 1  Liquid   — pour over a hollow glass bowl and jade Suzanne (M19
 *                      SDF colliders), screen-space depth / thickness layers
 *                      shaded with water BTDF + Beer-Lambert. L cycles the
 *                      solver behind the same sage_fluid calls: M20 Vulkan PBF,
 *                      M28 FLIP (blend 0.95) or M28 pure PIC (blend 0).
 *   Tier 2  Gas      — portable sparse Eulerian fire/smoke with an animated
 *                      sphere collider, thermal buoyancy and vorticity.
 *   Tier 3  Cinematic— sage_seq volume track scrubbing a streamed SAGEVDB1
 *                      explosion cache with depth-aware raymarch.
 *
 * Keys: 1/2/3 tier, R reset, Space pause, F1 HUD, WASD/arrows/drag orbit,
 *       Q/E/wheel dolly, C camera mode, L liquid solver (shared examples/raylib/common harness
 *       rig).  `--bench [dir] [pack] [frames]` runs headless acceptance, tier 1 once per
 *       liquid solver; `--liquid=pbf|flip|pic` picks the starting solver and
 *       `--shot-dir=DIR` writes each bench tier's final frame as DIR/fluid_<tier>.ppm.
 */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_ecs.h"
#include "sage/sage_fluid.h"
#include "sage/sage_fluid_render.h"
#include "sage/sage_material.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_seq.h"
#include "sage/sage_ui.h"
#include "sage/sage_volume.h"
#include "sage/sage_volume_pack.h"

#include "sage_demo.h" /* examples/raylib/common shared harness: damped camera rig + HUD strip */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

constexpr float kPi = 3.14159265358979323846f;

struct VolumeFixture {
    uint8_t* bytes = nullptr;
    size_t size = 0;
};

struct DemoState {
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
    int width = 1280, height = 720;
    int interactive = 0;
    SagePlatform* platform = nullptr;
    SageJobPool* jobs = nullptr;
    SageGpuDevice* gpu = nullptr;
    SageVfs* vfs = nullptr;
    SageAssetManager* assets = nullptr;
    SageRender3D* r3d = nullptr;
    SageFluidRender* fr = nullptr;
    SageFluidWorld* liquid = nullptr;
    SageFluidWorld* gas = nullptr;
    SageVolumePlayer* volume = nullptr;
    SageSequencer* seq = nullptr;
    SageSeqVolumeState vol_states[SAGE_SEQ_MAX_VOLUME_TRACKS] = {};
    VolumeFixture fixture;
    /* M20.5 tier-3 source: 0 = auto (vibrant .vbr when present, else vdb1),
     * 1 = force portable SAGEVDB1, 2 = force Vibrant. */
    int volume_backend_mode = 0;
    SageVfs* fixture_vfs = nullptr;
    char fixture_name[256] = {};
    SageVolumeBackend volume_backend = SAGE_VOLUME_OPEN;

    SageMesh3D mesh_floor = 0, mesh_bowl = 0, mesh_suzanne = 0, mesh_sphere = 0;
    SageMaterial3D mat_floor = {}, mat_bowl = {}, mat_suzanne = {}, mat_sphere = {};
    SageMaterialDesc water = {};
    SagePhysMeshSdf bowl_sdf = {}, suzanne_sdf = {};

    SageFluidSdfCollider bowl_col = {}, suzanne_col = {};
    SageFluidCollider liquid_cols[2] = {};
    struct Sphere {
        float center[3];
        float radius;
        float velocity[3];
    } sphere = {{0, -.2f, 0}, .16f, {0, 0, 0}};
    SageFluidCollider gas_col = {};
    SageWeatherState weather = {};

    int tier = 0;
    int liquid_solver = 0; /* LiquidSolver: 0 Vulkan PBF (M20), 1 FLIP, 2 PIC (M28) */
    const char* shot_dir = nullptr;
    int paused = 0;
    int show_hud = 1;
    int prev_keys[8] = {};
    SageDemoCamera camera = {}; /* damped orbit rig, initialised in init_common() */
    float emit_timer = 0;
    float sim_time = 0;
    uint32_t liquid_emitted = 0;
    double last_step_ms = 0, last_frame_ms = 0;
    float fps_accum = 0;
    int fps_frames = 0;
    float fps = 0;

    SageUiContext* ui = nullptr;
    SageUiId ui_panel = 0, ui_title = 0, ui_tier = 0, ui_stats = 0, ui_hint = 0;
    int ui_gpu_inited = 0;
    SageShaderAssetView sh_ui_vs = {}, sh_ui_fs = {};
    float time = 0;
};

static float clampf(float x, float a, float b) { return std::max(a, std::min(b, x)); }

static bool key_pressed(DemoState* st, int slot, int down) {
    bool trig = down != 0 && st->prev_keys[slot] == 0;
    st->prev_keys[slot] = down ? 1 : 0;
    return trig;
}

static SageTransform make_transform(float x, float y, float z, float scale) {
    SageTransform t = {};
    sage_transform_identity(&t);
    t.position_m[0] = x;
    t.position_m[1] = y;
    t.position_m[2] = z;
    t.scale[0] = t.scale[1] = t.scale[2] = scale;
    return t;
}

static bool load_mesh(SageAssetManager* assets, const char* path, SageRender3D* r3d,
                      SageMesh3D* out_mesh, std::vector<float>* out_pos,
                      std::vector<uint32_t>* out_idx) {
    SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
    SageMeshAssetView view = {};
    if (sage_asset_load(assets, path, SAGE_ASSET_MESH, &h) != SAGE_OK ||
        sage_asset_get_mesh(assets, h, &view) != SAGE_OK) {
        return false;
    }
    if (sage_r3d_mesh_create_from_view(r3d, &view, out_mesh) != SAGE_OK) {
        sage_asset_release(assets, h);
        return false;
    }
    if (out_pos && out_idx) {
        out_pos->resize((size_t)view.vertex_count * 3u);
        for (uint32_t i = 0; i < view.vertex_count; ++i) {
            (*out_pos)[3 * i + 0] = view.vertices[i].position[0];
            (*out_pos)[3 * i + 1] = view.vertices[i].position[1];
            (*out_pos)[3 * i + 2] = view.vertices[i].position[2];
        }
        out_idx->assign(view.indices, view.indices + view.index_count);
    }
    sage_asset_release(assets, h);
    return true;
}

static bool build_sdf(const std::vector<float>& pos, const std::vector<uint32_t>& idx,
                      SagePhysMeshSdf* sdf) {
    return sage_phys_build_mesh_sdf(pos.data(), (uint32_t)(pos.size() / 3u), idx.data(),
                                    (uint32_t)idx.size(), 80, sdf) == SAGE_OK;
}

static float sphere_distance(void* raw, const float p[3], float n[3], float v[3]) {
    DemoState::Sphere* s = (DemoState::Sphere*)raw;
    float d[3] = {p[0] - s->center[0], p[1] - s->center[1], p[2] - s->center[2]};
    float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (len > 1e-5f) {
        n[0] = d[0] / len;
        n[1] = d[1] / len;
        n[2] = d[2] / len;
    } else {
        n[0] = 0;
        n[1] = 1;
        n[2] = 0;
    }
    v[0] = s->velocity[0];
    v[1] = s->velocity[1];
    v[2] = s->velocity[2];
    return len - s->radius;
}

/* Procedural streamed explosion cache: expanding, cooling fireball with swirl. */
static SageResult explosion_frame(void*, uint32_t frame, SageVolumeSample* voxels, size_t count) {
    const float fps = 24.0f;
    const float t = (float)frame / fps;
    const uint32_t dim = 32;
    float phase = fmodf(t, 2.0f);
    for (size_t i = 0; i < count; ++i) {
        uint32_t x = (uint32_t)(i % dim), y = (uint32_t)(i / dim % dim), z = (uint32_t)(i / (dim * dim));
        float px = ((float)x + .5f) / dim * 3.0f - 1.5f;
        float py = ((float)y + .5f) / dim * 3.0f - 1.5f;
        float pz = ((float)z + .5f) / dim * 3.0f - 1.5f;
        float cy = -.7f + .8f * phase;
        float dx = px - .18f * sinf(t * 5.0f + py * 4.0f);
        float dy = py - cy;
        float dz = pz - .15f * cosf(t * 4.0f + px * 3.0f);
        float radius = .22f + .85f * phase;
        float r2 = dx * dx + dy * dy + dz * dz;
        float core = expf(-r2 / (2.0f * radius * radius));
        float shell = expf(-powf(r2 - radius * radius, 2.0f) / (2.0f * .02f)) * .55f;
        float fade = clampf(1.0f - phase * .7f, 0.0f, 1.0f);
        float density = (core + shell) * 9.0f * fade;
        float heat = expf(-r2 / (2.0f * radius * radius * .35f));
        voxels[i].density = density;
        voxels[i].temperature_k = 293.15f + 2600.0f * heat * fade;
    }
    return SAGE_OK;
}

static SageResult volume_memory_read(void* context, uint64_t offset, void* dst, size_t size) {
    VolumeFixture* f = (VolumeFixture*)context;
    if (offset > f->size || size > f->size - offset) return SAGE_ERR_ARGUMENT;
    std::memcpy(dst, f->bytes + offset, size);
    return SAGE_OK;
}

/* M20.5: opens the build-time-cooked VBR1 fixture through a stdio SageVfs.
 * Returns false (leaving st->volume NULL) when the backend is compiled out or
 * the fixture is absent, so auto mode falls back to SAGEVDB1. */
static bool open_vibrant_fixture(DemoState* st) {
#ifdef SAGE_VIBRANT_FIXTURE
    const char* path = SAGE_VIBRANT_FIXTURE;
    const char* slash = std::strrchr(path, '/');
    char dir[1024];
    size_t dir_len = slash ? (size_t)(slash - path) : 1;
    SageVolumeConfig cfg;
    size_t file_size = 0;
    if (!sage_volume_backend_available(SAGE_VOLUME_VIBRANT))
        return false;
    if (dir_len == 0)
        dir_len = 1;
    if (dir_len >= sizeof(dir))
        return false;
    std::memcpy(dir, slash ? path : ".", slash ? dir_len : 1);
    dir[slash ? dir_len : 1] = '\0';
    const char* name = slash ? slash + 1 : path;
    std::snprintf(st->fixture_name, sizeof(st->fixture_name), "%s", name);
    st->fixture_vfs = sage_vfs_stdio_create(dir, nullptr);
    if (!st->fixture_vfs)
        return false;
    if (sage_vfs_size(st->fixture_vfs, st->fixture_name, &file_size) != SAGE_OK ||
        file_size < 64) {
        sage_vfs_destroy(st->fixture_vfs);
        st->fixture_vfs = nullptr;
        return false;
    }
    cfg = sage_volume_config_default();
    cfg.backend = SAGE_VOLUME_VIBRANT;
    cfg.memory_budget_bytes = 128ull * 1024ull * 1024ull;
    sage_volume_close(st->volume);
    st->volume = sage_volume_open_vfs(&cfg, st->fixture_vfs, st->fixture_name, 0, 0, nullptr);
    if (!st->volume || sage_volume_seek(st->volume, 0, 1) != SAGE_OK) {
        sage_volume_close(st->volume);
        st->volume = nullptr;
        sage_vfs_destroy(st->fixture_vfs);
        st->fixture_vfs = nullptr;
        return false;
    }
    return true;
#else
    (void)st;
    return false;
#endif
}

static bool build_explosion(DemoState* st) {
    SageVolumeBuildDesc build = {};
    build.dimensions[0] = build.dimensions[1] = build.dimensions[2] = 32;
    build.frame_count = 48;
    build.mip_levels = 2;
    build.frames_per_second = 24.0f;
    build.origin[0] = build.origin[1] = build.origin[2] = -1.5f;
    build.voxel_size_m = 3.0f / 32.0f;
    build.density_max = 12.0f;
    build.temperature_max_k = 3000.0f;
    build.read_frame = explosion_frame;
    build.encoding = SAGE_VOLUME_ENCODING_FP16;
    if (st->volume_backend_mode != 1 && open_vibrant_fixture(st)) {
        /* Vibrant .vbr selected (explicit or auto with fixture present). */
    } else {
        if (st->volume_backend_mode == 2) {
            std::fprintf(stderr,
                         "--volume-backend=vibrant requested but no .vbr fixture/backend is "
                         "available\n");
            return false;
        }
        if (sage_volume_compile(&build, nullptr, &st->fixture.bytes, &st->fixture.size) != SAGE_OK)
            return false;
        SageVolumeSource source = {&st->fixture, st->fixture.size, volume_memory_read};
        sage_volume_close(st->volume);
        st->volume = sage_volume_open(nullptr, &source, nullptr);
        if (!st->volume || sage_volume_seek(st->volume, 0, 1) != SAGE_OK) return false;
    }
    st->volume_backend = sage_volume_player_backend(st->volume);
    sage_seq_clear(st->seq);
    SageSeqVolumeTrack track = {};
    track.player = st->volume;
    track.start_s = 0;
    track.end_s = 2.0f;
    track.source_offset_s = 0;
    track.playback_rate = 1;
    track.fade_in_s = .1f;
    track.fade_out_s = .1f;
    track.gain = 1;
    track.loop = 1;
    if (sage_seq_add_volume_track(st->seq, &track) != SAGE_OK) return false;
    sage_seq_set_duration(st->seq, 2.0f, 1);
    sage_seq_play(st->seq);
    return true;
}

enum LiquidSolver { LIQUID_VK_PBF = 0, LIQUID_FLIP = 1, LIQUID_PIC = 2, LIQUID_COUNT = 3 };
static const char* liquid_solver_name(int s) {
    return s == LIQUID_FLIP ? "M28 FLIP 0.95" : s == LIQUID_PIC ? "M28 PIC" : "M20 VULKAN PBF";
}
static const char* liquid_solver_tag(int s) {
    return s == LIQUID_FLIP ? "flip" : s == LIQUID_PIC ? "pic" : "pbf";
}

/* Same scene, emitter and colliders for every solver: only the config differs.
 * PBF keeps its M20 settings (GPU, 4,096 particles, +/-2.2 m bounds) except the
 * domain floor, now the drawn floor (y = -1.45) rather than 0.75 m below it,
 * where the poured liquid used to collect out of sight. FLIP/PIC
 * run on the CPU with sage_jobs over a box fitted to the bowl scene (floor at
 * the grid bottom, 28x29x28 cells of 0.084 m) and hold 16,384 particles. Their
 * pressure solve stays on the CPU (no `gpu`): the advance runs inside the
 * demo's GPU frame, where a Vulkan pressure solve would return SAGE_ERR_BUSY. */
static void reset_liquid(DemoState* st) {
    SageFluidConfig c = sage_fluid_config_default();
    sage_fluid_render_clear(st->fr, 1);
    sage_fluid_destroy(st->liquid);
    st->liquid = nullptr;
    st->liquid_emitted = 0;
    st->emit_timer = .5f;
    c.spacing_m = .042f;
    c.iterations = 4;
    c.max_substeps = 8;
    c.gravity[1] = -9.81f;
    if (st->liquid_solver == LIQUID_VK_PBF) {
        c.backend = SAGE_FLUID_VK_PBF;
        c.gpu = st->gpu;
        c.capacity = 4096;
        for (int k = 0; k < 3; ++k) {
            c.bounds_min[k] = -2.2f;
            c.bounds_max[k] = 2.2f;
        }
        c.bounds_min[1] = -1.45f; /* the floor */
    } else {
        c.backend = SAGE_FLUID_CPU_FLIP;
        c.jobs = st->jobs;
        c.capacity = 16384;
        c.memory_budget_bytes = 32u * 1024u * 1024u;
        c.flip_blend = st->liquid_solver == LIQUID_PIC ? 0.0f : 0.95f;
        c.bounds_min[0] = c.bounds_min[2] = -1.2f;
        c.bounds_max[0] = c.bounds_max[2] = 1.2f;
        c.bounds_min[1] = -1.45f; /* the floor */
        c.bounds_max[1] = 1.05f;
    }
    st->liquid = sage_fluid_create(&c, nullptr);
    st->bowl_col.sdf = &st->bowl_sdf;
    st->bowl_col.translation[0] = 0;
    st->bowl_col.translation[1] = -.95f;
    st->bowl_col.translation[2] = 0;
    st->bowl_col.scale = 1.0f;
    st->suzanne_col.sdf = &st->suzanne_sdf;
    st->suzanne_col.translation[0] = 0;
    st->suzanne_col.translation[1] = -.15f;
    st->suzanne_col.translation[2] = 0;
    st->suzanne_col.scale = .7f;
    st->liquid_cols[0] = {&st->bowl_col, sage_fluid_mesh_distance, nullptr};
    st->liquid_cols[1] = {&st->suzanne_col, sage_fluid_mesh_distance, nullptr};
    if (st->liquid) sage_fluid_render_set_liquid(st->fr, st->liquid, &st->water);
}

static void reset_gas(DemoState* st) {
    SageFluidConfig c = sage_fluid_config_default();
    SageFluidParticle emitters[3] = {};
    sage_fluid_render_clear(st->fr, 2);
    sage_fluid_destroy(st->gas);
    st->gas = nullptr;
    c.backend = SAGE_FLUID_CPU_GAS;
    c.capacity = 8;
    c.dimensions = 3;
    c.fixed_dt = 1.0f / 60.0f;
    c.max_substeps = 2;
    c.iterations = 10;
    c.gas_dimensions[0] = c.gas_dimensions[1] = c.gas_dimensions[2] = 32;
    c.gas_emitter_radius_m = .3f;
    c.gas_emission_density = 12.0f;
    c.gas_vorticity = .9f;
    c.gas_dissipation_per_second = .28f;
    c.memory_budget_bytes = 8u * 1024u * 1024u;
    for (int k = 0; k < 3; ++k) {
        c.bounds_min[k] = -1.5f;
        c.bounds_max[k] = 1.5f;
    }
    st->gas = sage_fluid_create(&c, nullptr);
    if (!st->gas) return;
    for (int i = 0; i < 3; ++i) {
        emitters[i].position[0] = -.18f + .18f * (float)i;
        emitters[i].position[1] = -1.15f;
        emitters[i].velocity[1] = .9f;
        emitters[i].temperature_k = 1350.0f + 180.0f * (float)i;
    }
    (void)sage_fluid_emit(st->gas, emitters, 3);
    st->sphere.center[0] = 0;
    st->sphere.center[1] = -.25f;
    st->sphere.center[2] = 0;
    st->sphere.velocity[0] = st->sphere.velocity[1] = st->sphere.velocity[2] = 0;
    st->gas_col = {&st->sphere, sphere_distance, nullptr};
    sage_fluid_render_set_gas(st->fr, st->gas);
}

static void apply_tier(DemoState* st, int tier) {
    st->tier = tier;
    sage_fluid_render_clear(st->fr, 7);
    if (tier == 0 && st->liquid) sage_fluid_render_set_liquid(st->fr, st->liquid, &st->water);
    if (tier == 1 && st->gas) sage_fluid_render_set_gas(st->fr, st->gas);
    if (tier == 2 && st->volume) sage_fluid_render_set_volume(st->fr, st->volume, 0);
}

static void emit_liquid(DemoState* st, float dt) {
    if (!st->liquid || st->paused) return;
    st->emit_timer += dt;
    if (st->emit_timer < .12f) return;
    st->emit_timer = 0;
    SageFluidParticle batch[64];
    std::memset(batch, 0, sizeof(batch));
    for (int i = 0; i < 64; ++i) {
        batch[i].position[0] = ((i % 4) - 1.5f) * .05f;
        batch[i].position[1] = .75f + (i / 16) * .05f;
        batch[i].position[2] = (((i / 4) % 4) - 1.5f) * .05f;
        batch[i].velocity[0] = .25f * std::sin(st->sim_time * 1.7f + (float)i);
        batch[i].velocity[1] = -1.3f;
        batch[i].velocity[2] = .2f * std::cos(st->sim_time * 1.3f + (float)i * .7f);
        batch[i].temperature_k = 293.0f;
    }
    SageResult r = sage_fluid_emit(st->liquid, batch, 64);
    if (r == SAGE_OK) st->liquid_emitted += 64;
}

static void step_active(DemoState* st, float dt) {
    st->sim_time += dt;
    if (st->paused) return;
    if (st->tier == 0 && st->liquid) {
        auto t0 = std::chrono::steady_clock::now();
        (void)sage_fluid_advance(st->liquid, std::min(dt, .05f), &st->weather, st->liquid_cols, 2);
        st->last_step_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - t0)
                               .count();
    } else if (st->tier == 1 && st->gas) {
        st->sphere.center[0] = .55f * std::sin(st->sim_time * 1.15f);
        st->sphere.center[1] = -.25f + .22f * std::sin(st->sim_time * .7f);
        st->sphere.velocity[0] = .55f * 1.15f * std::cos(st->sim_time * 1.15f);
        st->sphere.velocity[1] = .22f * .7f * std::cos(st->sim_time * .7f);
        st->weather.wind_dir[0] = .7f;
        st->weather.wind_dir[1] = .25f;
        st->weather.wind_speed_mps = .6f + .35f * std::sin(st->sim_time * .4f);
        auto t0 = std::chrono::steady_clock::now();
        (void)sage_fluid_advance(st->gas, std::min(dt, .05f), &st->weather, &st->gas_col, 1);
        st->last_step_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - t0)
                               .count();
    } else if (st->tier == 2 && st->seq) {
        uint32_t count = 0;
        sage_seq_update(st->seq, dt, nullptr, nullptr);
        (void)sage_seq_eval_volumes(st->seq, st->vol_states, SAGE_SEQ_MAX_VOLUME_TRACKS, &count);
        st->last_step_ms = 0;
    }
}

static void submit_scene(DemoState* st) {
    SageCamera3D cam = sage_r3d_camera_default();
    sage_demo_camera_apply(&st->camera, &cam);

    SageSunLight3D sun = sage_r3d_sun_default();
    sun.direction[0] = -.35f;
    sun.direction[1] = -.8f;
    sun.direction[2] = -.45f;
    sun.color[0] = 1.0f;
    sun.color[1] = .93f;
    sun.color[2] = .82f;
    sun.intensity = 3.1f;
    sun.cast_shadows = 1;

    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = SAGE_TONEMAP_ACES;
    post.exposure = 1.15f;
    post.bloom_strength = .32f;

    const float sky_zenith[3] = {.5f, .66f, .84f};
    const float sky_horizon[3] = {.86f, .89f, .89f};
    const float ground[3] = {.36f, .38f, .35f};

    sage_r3d_set_sky_colors(st->r3d, sky_zenith, sky_horizon, ground);
    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    SageTransform floor_tf = make_transform(0, -1.45f, 0, 1);
    (void)sage_r3d_submit_mesh(st->r3d, st->mesh_floor, &floor_tf, &st->mat_floor, 1);
    SageTransform bowl_tf = make_transform(0, -.95f, 0, 1);
    (void)sage_r3d_submit_mesh(st->r3d, st->mesh_bowl, &bowl_tf, &st->mat_bowl, 1);
    SageTransform suz_tf = make_transform(0, -.15f, 0, .7f);
    suz_tf.rotation_xyzw[3] = std::cos(.6f);
    suz_tf.rotation_xyzw[1] = std::sin(.6f);
    (void)sage_r3d_submit_mesh(st->r3d, st->mesh_suzanne, &suz_tf, &st->mat_suzanne, 1);

    if (st->tier == 1) {
        SageTransform s = make_transform(st->sphere.center[0], st->sphere.center[1],
                                         st->sphere.center[2], 1);
        (void)sage_r3d_submit_mesh(st->r3d, st->mesh_sphere, &s, &st->mat_sphere, 0);
    }
    if (st->tier == 2) {
        const float mn[3] = {-1.5f, -1.5f, -1.5f}, mx[3] = {1.5f, 1.5f, 1.5f};
        const float color[3] = {.35f, .75f, 1.0f};
        sage_r3d_debug_aabb(st->r3d, mn, mx, color);
    }
}

extern "C" SageResult demo_volumetric_cb(SageGpuDevice* gpu, SageGpuTexture scene_color,
                                         SageGpuTexture scene_depth, SageGpuTexture out_color,
                                         const SageR3DVolumetricView* vv, void* ud) {
    DemoState* st = (DemoState*)ud;
    SageFluidRenderView v = sage_fluid_render_view_default();
    (void)gpu;
    if (!st || !st->fr || !vv) return SAGE_ERR_ARGUMENT;
    std::memcpy(v.view_proj, vv->view_proj.m, sizeof(v.view_proj));
    std::memcpy(v.camera_position, vv->camera_position, sizeof(v.camera_position));
    std::memcpy(v.camera_forward, vv->camera_forward, sizeof(v.camera_forward));
    std::memcpy(v.camera_right, vv->camera_right, sizeof(v.camera_right));
    std::memcpy(v.camera_up, vv->camera_up, sizeof(v.camera_up));
    std::memcpy(v.sun_direction, vv->sun_direction, sizeof(v.sun_direction));
    std::memcpy(v.sun_color, vv->sun_color, sizeof(v.sun_color));
    std::memcpy(v.sky_zenith, vv->sky_zenith, sizeof(v.sky_zenith));
    std::memcpy(v.sky_horizon, vv->sky_horizon, sizeof(v.sky_horizon));
    v.near_plane = vv->near_plane;
    v.far_plane = vv->far_plane;
    v.fov_y_radians = vv->fov_y_radians;
    v.aspect = vv->aspect;
    v.sun_intensity = vv->sun_intensity;
    v.exposure = vv->exposure;
    v.time_seconds = vv->time_seconds;
    v.width = vv->width;
    v.height = vv->height;
    return sage_fluid_render_draw(st->fr, scene_color, scene_depth, out_color, &v);
}

static SageResult render_frame(DemoState* st, float dt) {
    auto f0 = std::chrono::steady_clock::now();
    if (st->tier == 0 && st->liquid) emit_liquid(st, dt);
    if (sage_gpu_frame_begin(st->gpu) != SAGE_OK) return SAGE_ERR_RENDER;
    step_active(st, dt);
    submit_scene(st);
    SageResult r = sage_r3d_render_in_frame(st->r3d);
    SageResult end = sage_gpu_frame_end(st->gpu);
    st->last_frame_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - f0)
                            .count();
    return r == SAGE_OK ? end : r;
}

extern "C" SageResult demo_gpu_render(SageApp*, SageGpuDevice*, int32_t w, int32_t h, float dt,
                                      void* ud) {
    DemoState* st = (DemoState*)ud;
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    st->width = w;
    st->height = h;
    return render_frame(st, dt);
}

extern "C" SageResult demo_overlay(SageGpuDevice* gpu, SageGpuRenderPass pass, int32_t width,
                                   int32_t height, void* ud) {
    DemoState* st = (DemoState*)ud;
    if (!st || !st->ui || !st->show_hud) return SAGE_OK;
    if (!st->ui_gpu_inited &&
        sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK)
        st->ui_gpu_inited = 1;
    if (st->ui_gpu_inited) return sage_ui_render_gpu(st->ui, gpu, width, height);
    return SAGE_OK;
}

static void init_camera(DemoState* st) {
    /* Pre-harness framing: yaw .55, pitch .28, 4.2 m, looking at the bowl. */
    SageDemoCameraConfig cc = sage_demo_camera_config_default();
    const float yaw = .55f, pitch = .28f, dist = 4.2f;
    cc.position[0] = dist * std::sin(yaw) * std::cos(pitch);
    cc.position[1] = dist * std::sin(pitch);
    cc.position[2] = dist * std::cos(yaw) * std::cos(pitch);
    cc.target[1] = -.35f;
    cc.fov_y_degrees = 50.0f;
    cc.min_distance = 2.0f;
    cc.max_distance = 12.0f;
    cc.min_elevation_deg = 2.0f;
    cc.max_elevation_deg = 72.0f;
    /* 1/2/3, R, Space are demo keys; WASD/arrows/QE orbit, drag + wheel too. */
    sage_demo_camera_init(&st->camera, &cc);
}

static bool init_common(DemoState* st, SageGpuDevice* gpu, int use_swapchain) {
    init_camera(st);
    SageRender3DShaders sh = {};
    struct ShMap {
        const char* name;
        SageShaderAssetView* dst;
    } maps[] = {
        {"shaders/r3d_shadow.vert", &sh.shadow_vs},
        {"shaders/r3d_shadow.frag", &sh.shadow_fs},
        {"shaders/r3d_depth.vert", &sh.depth_vs},
        {"shaders/r3d_pbr.vert", &sh.pbr_vs},
        {"shaders/r3d_pbr.frag", &sh.pbr_fs},
        {"shaders/r3d_pbr_cutout.frag", &sh.pbr_cutout_fs},
        {"shaders/r3d_pbr_trans.frag", &sh.pbr_trans_fs},
        {"shaders/r3d_pbr_sss_diff.frag", &sh.pbr_sss_diff_fs},
        {"shaders/r3d_pbr_sss_spec.frag", &sh.pbr_sss_spec_fs},
        {"shaders/r3d_ssss.frag", &sh.ssss_fs},
        {"shaders/r3d_blur.vert", &sh.blur_vs},
        {"shaders/r3d_blur.frag", &sh.blur_fs},
        {"shaders/r3d_debug.vert", &sh.debug_vs},
        {"shaders/r3d_debug.frag", &sh.debug_fs},
        {"shaders/r3d_post.vert", &sh.post_vs},
        {"shaders/r3d_post.frag", &sh.post_fs},
        {"shaders/sky_vol.vert", &sh.sky_vol_vs},
        {"shaders/sky_vol.frag", &sh.sky_vol_fs},
        {"shaders/sky_comp.vert", &sh.sky_comp_vs},
        {"shaders/sky_comp.frag", &sh.sky_comp_fs},
        {"shaders/ui.vert", &st->sh_ui_vs},
        {"shaders/ui.frag", &st->sh_ui_fs},
    };
    std::vector<float> bowl_pos, suz_pos;
    std::vector<uint32_t> bowl_idx, suz_idx;
    st->gpu = gpu;
    st->vfs = sage_vfs_stdio_create(st->pack_dir, nullptr);
    if (!st->vfs) return false;
    SageAssetManagerConfig ac = sage_asset_manager_config_default();
    ac.job_pool = st->jobs;
    st->assets = sage_asset_manager_create(&ac, nullptr);
    if (!st->assets || sage_asset_mount_pack(st->assets, st->vfs, "demo.sagepack") != SAGE_OK)
        return false;
    for (auto& m : maps) {
        SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
        if (sage_asset_load(st->assets, m.name, SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, m.dst) != SAGE_OK)
            return false;
    }

    SageRender3DConfig rc = sage_r3d_config_default();
    rc.width = st->width;
    rc.height = st->height;
    rc.use_swapchain = use_swapchain;
    rc.enable_shadows = 1;
    rc.enable_hdr_post = 1;
    rc.enable_ssao = 0;
    st->r3d = sage_r3d_create(gpu, &rc, &sh, nullptr);
    if (!st->r3d) return false;
    if (!load_mesh(st->assets, "meshes/hollow_bowl", st->r3d, &st->mesh_bowl, &bowl_pos, &bowl_idx) ||
        !load_mesh(st->assets, "meshes/suzanne", st->r3d, &st->mesh_suzanne, &suz_pos, &suz_idx))
        return false;
    if (sage_r3d_mesh_create_plane(st->r3d, 60, 60, &st->mesh_floor) != SAGE_OK ||
        sage_r3d_mesh_create_sphere(st->r3d, .16f, 18, 26, &st->mesh_sphere) != SAGE_OK)
        return false;
    if (!build_sdf(bowl_pos, bowl_idx, &st->bowl_sdf) ||
        !build_sdf(suz_pos, suz_idx, &st->suzanne_sdf))
        return false;

    {
        SageMaterialDesc d = sage_material_preset(SAGE_MAT_PRESET_COBBLESTONE);
        st->mat_floor = sage_r3d_material_from_desc(&d);
        d = sage_material_preset(SAGE_MAT_PRESET_CLEAR_GLASS);
        st->mat_bowl = sage_r3d_material_from_desc(&d);
        d = sage_material_preset(SAGE_MAT_PRESET_JADE);
        st->mat_suzanne = sage_r3d_material_from_desc(&d);
        d = sage_material_preset(SAGE_MAT_PRESET_EMISSIVE_NEON);
        d.base_color[0] = .35f;
        d.base_color[1] = .8f;
        d.base_color[2] = 1.0f;
        st->mat_sphere = sage_r3d_material_from_desc(&d);
        st->water = sage_material_preset(SAGE_MAT_PRESET_WATER);
        sage_material_sanitize(&st->water);
    }

    {
        SageFluidRenderConfig fc = sage_fluid_render_config_default();
        fc.color_format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        fc.liquid_layer_scale = .5f;
        fc.max_gas_cells = 32u * 32u * 32u;
        fc.max_volume_cells = 32u * 32u * 32u;
        fc.volume_extinction = .42f;
        fc.volume_emission = 1.6f;
        st->fr = sage_fluid_render_create(gpu, &fc, nullptr);
        if (!st->fr) return false;
    }
    st->seq = sage_seq_create(nullptr);
    if (!st->seq) return false;
    if (!build_explosion(st)) return false;
    reset_liquid(st);
    reset_gas(st);
    if (!st->liquid || !st->gas) return false;
    apply_tier(st, 0);

    sage_r3d_set_volumetric_pass(st->r3d, demo_volumetric_cb, st);
    st->ui = sage_ui_create(nullptr);
    if (st->ui) {
        const float bg[4] = {.04f, .05f, .08f, .82f};
        const float border[4] = {.3f, .6f, .9f, .85f};
        const float white[4] = {.95f, .97f, 1.0f, 1.0f};
        const float cyan[4] = {.45f, .88f, 1.0f, 1.0f};
        const float gold[4] = {1.0f, .84f, .38f, 1.0f};
        st->ui_panel = sage_ui_add_panel(st->ui, {14, 14, 660, 122}, bg, border);
        st->ui_title = sage_ui_add_label(st->ui, 26, 24, 1.35f,
                                         "SAGE M20/M28 THREE-TIER FLUIDS", cyan);
        st->ui_tier = sage_ui_add_label(st->ui, 26, 52, 1.1f, "", gold);
        st->ui_stats = sage_ui_add_label(st->ui, 26, 76, 1.0f, "", white);
        st->ui_hint = sage_ui_add_label(
            st->ui, 26, 100, .92f,
            "1:Liquid  2:Gas  3:Cinematic  L:Liquid solver  R:Reset  Space:Pause  F1:HUD", white);
    }
    return true;
}

static void update_hud(DemoState* st) {
    if (!st->ui) return;
    char buf[192], liquid_name[96];
    std::snprintf(liquid_name, sizeof(liquid_name), "TIER 1 · %s LIQUID + BTDF WATER",
                  liquid_solver_name(st->liquid_solver));
    const char* names[3] = {liquid_name,
                            "TIER 2 · SPARSE GAS FIRE/SMOKE",
                            st->volume_backend == SAGE_VOLUME_VIBRANT
                                ? "TIER 3 · VIBRANT .VBR HDDA CINEMATIC VOLUME"
                                : "TIER 3 · SAGEVDB1 CINEMATIC VOLUME"};
    if (st->fps_frames > 0 && st->fps_accum > 0)
        st->fps = (float)st->fps_frames / st->fps_accum;
    sage_ui_set_text(st->ui, st->ui_tier, names[st->tier]);
    if (st->tier == 0 && st->liquid) {
        SageFluidStats fs;
        sage_fluid_stats(st->liquid, &fs);
        if (fs.backend == SAGE_FLUID_CPU_FLIP)
            std::snprintf(buf, sizeof(buf),
                          "particles %u | grid %ux%ux%u, %u wet | pressure %u it %.0e | step "
                          "%.2f ms | %.1f fps",
                          fs.particle_count, fs.grid_dims[0], fs.grid_dims[1], fs.grid_dims[2],
                          fs.fluid_cells, fs.pressure_iterations, (double)fs.pressure_residual,
                          st->last_step_ms, st->fps);
        else
            std::snprintf(buf, sizeof(buf),
                          "particles %u | step %.2f ms | frame %.2f ms | %.1f fps",
                          fs.particle_count, st->last_step_ms, st->last_frame_ms, st->fps);
    } else if (st->tier == 1 && st->gas) {
        SageFluidStats fs;
        sage_fluid_stats(st->gas, &fs);
        std::snprintf(buf, sizeof(buf),
                      "smoke %u blocks | %.0f K | step %.2f ms | frame %.2f ms | %.1f fps",
                      fs.active_blocks, fs.max_temperature_k, st->last_step_ms,
                      st->last_frame_ms, st->fps);
    } else {
        SageVolumeInfo vi;
        sage_volume_info(st->volume, &vi);
        std::snprintf(buf, sizeof(buf),
                      "frames %u/%u | blend %.2f | loads %llu | frame %.2f ms | %.1f fps",
                      vi.frame_a, vi.frame_b, vi.frame_blend,
                      (unsigned long long)vi.frame_loads, st->last_frame_ms, st->fps);
    }
    sage_ui_set_text(st->ui, st->ui_stats, buf);
}

extern "C" SageResult demo_init(SageApp* app, void* ud) {
    DemoState* st = (DemoState*)ud;
    SageGpuDevice* gpu = sage_app_gpu(app);
    st->platform = sage_app_platform(app);
    st->jobs = sage_app_jobs(app);
    if (!gpu) return SAGE_ERR_UNSUPPORTED;
    sage_platform_output_size(st->platform, &st->width, &st->height, nullptr);
    if (!init_common(st, gpu, 1)) return SAGE_ERR_NOT_FOUND;
    sage_r3d_set_overlay_callback(st->r3d, demo_overlay, st);
    sage_app_set_gpu_render(app, demo_gpu_render, st);
    std::printf("SAGE M20/M28 fluid demo ready (%s), liquid solver %s\n",
                sage_build_id_string(), liquid_solver_name(st->liquid_solver));
    return SAGE_OK;
}

extern "C" void demo_frame(SageApp* app, float dt, void* ud) {
    DemoState* st = (DemoState*)ud;
    const SageInput* in = sage_app_input(app);
    float fdt = (dt > 0 && dt <= .25f) ? dt : .016f;
    st->time += fdt;
    st->fps_accum += fdt;
    st->fps_frames++;
    if (in) {
        if (sage_input_key_down(in, SAGE_KEY_ESCAPE)) {
            sage_app_request_quit(app);
            return;
        }
        if (key_pressed(st, 0, sage_input_key_down(in, SAGE_KEY_1))) apply_tier(st, 0);
        if (key_pressed(st, 1, sage_input_key_down(in, SAGE_KEY_2))) apply_tier(st, 1);
        if (key_pressed(st, 2, sage_input_key_down(in, SAGE_KEY_3))) apply_tier(st, 2);
        if (key_pressed(st, 3, sage_input_key_down(in, SAGE_KEY_R))) {
            reset_liquid(st);
            reset_gas(st);
            build_explosion(st);
            apply_tier(st, st->tier);
        }
        if (key_pressed(st, 4, sage_input_key_down(in, SAGE_KEY_SPACE))) st->paused = !st->paused;
        if (key_pressed(st, 5, sage_input_key_down(in, SAGE_KEY_F1))) st->show_hud = !st->show_hud;
        if (key_pressed(st, 6, sage_input_key_down(in, SAGE_KEY_L))) {
            st->liquid_solver = (st->liquid_solver + 1) % LIQUID_COUNT;
            reset_liquid(st);
            apply_tier(st, st->tier);
            update_hud(st);
        }
    }
    const int on_panel = st->show_hud && in && in->mouse_x < 674.0f && in->mouse_y < 136.0f;
    sage_demo_camera_update(&st->camera, in, fdt, on_panel);
    if (st->fps_accum >= .5f) {
        update_hud(st);
        st->fps_accum = 0;
        st->fps_frames = 0;
    }
    if (st->ui && in) {
        /* Rebuild the retained panel batch every frame (it was never built before
         * the harness port, so the M20 panel did not draw), then the shared strip. */
        sage_ui_update(st->ui, in, st->width, st->height, fdt);
        SageDemoHud hud = {};
        hud.fps = st->fps;
        hud.frame_ms = (float)st->last_frame_ms;
        hud.camera_mode = sage_demo_camera_mode_name(st->camera.mode);
        hud.camera_key = "C";
        hud.mode_age_s = st->camera.mode_age_s;
        hud.hint = "WASD/DRAG ORBIT  Q/E/WHEEL ZOOM";
        sage_demo_hud_draw(st->ui, st->width, st->height, &hud);
    }
}

extern "C" void demo_shutdown(SageApp*, void* ud) {
    DemoState* st = (DemoState*)ud;
    if (!st) return;
    if (st->fr) sage_fluid_render_clear(st->fr, 7);
    if (st->ui) sage_ui_destroy(st->ui);
    if (st->liquid) sage_fluid_destroy(st->liquid);
    if (st->gas) sage_fluid_destroy(st->gas);
    if (st->seq) sage_seq_destroy(st->seq);
    if (st->volume) sage_volume_close(st->volume);
    if (st->fr) sage_fluid_render_destroy(st->fr);
    if (st->r3d) sage_r3d_destroy(st->r3d);
    if (st->bowl_sdf.distances) sage_phys_mesh_sdf_free(&st->bowl_sdf);
    if (st->suzanne_sdf.distances) sage_phys_mesh_sdf_free(&st->suzanne_sdf);
    if (st->assets) sage_asset_manager_destroy(st->assets);
    if (st->vfs) sage_vfs_destroy(st->vfs);
    if (st->fixture_vfs) sage_vfs_destroy(st->fixture_vfs);
    if (st->fixture.bytes) sage_free(nullptr, st->fixture.bytes);
}

/* Where the poured liquid is: [0] on the floor, [1] on the bowl or Suzanne
 * (within 6 cm of either surface), [2] in flight, [3] inside a collider deeper
 * than a quarter particle spacing (penetration). Suzanne's ears overhang the
 * bowl rim, so the stream runs off her into the bowl's shadow, not into it.
 * Call after frame_end (PBF reads back from the GPU). */
static void liquid_census(DemoState* st, uint32_t out[4]) {
    std::vector<SageFluidParticle> buf;
    const SageFluidParticle* p = nullptr;
    SageFluidConfig c;
    uint32_t n = 0;
    out[0] = out[1] = out[2] = out[3] = 0;
    if (sage_fluid_world_config(st->liquid, &c) != SAGE_OK) return;
    p = sage_fluid_particles(st->liquid, &n);
    if (!p && n) {
        buf.resize(n);
        if (sage_fluid_readback(st->liquid, buf.data(), n) != SAGE_OK) return;
        p = buf.data();
    }
    for (uint32_t i = 0; i < n; ++i) {
        float nrm[3], vel[3];
        float d = std::min(sage_fluid_mesh_distance(&st->bowl_col, p[i].position, nrm, vel),
                           sage_fluid_mesh_distance(&st->suzanne_col, p[i].position, nrm, vel));
        if (d < -.25f * c.spacing_m)
            ++out[3];
        else if (p[i].position[1] < -1.45f + 2.0f * c.spacing_m)
            ++out[0];
        else if (d < .06f)
            ++out[1];
        else
            ++out[2];
    }
}

/* Writes the current frame as binary PPM (RGB) when a shot directory is set. */
static void write_shot(DemoState* st, const char* tag) {
    if (!st->shot_dir) return;
    std::vector<uint8_t> px((size_t)st->width * st->height * 4u);
    if (sage_r3d_readback_rgba8(st->r3d, px.data(), st->width * 4) != SAGE_OK) return;
    char path[1024];
    std::snprintf(path, sizeof(path), "%s/fluid_%s.ppm", st->shot_dir, tag);
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", st->width, st->height);
    for (size_t i = 0; i < px.size(); i += 4) std::fwrite(&px[i], 1, 3, f);
    std::fclose(f);
    std::printf("  wrote %s\n", path);
}

static int run_bench(const char* pack_dir, const char* pack_name, int frames, int volume_mode,
                     const char* shot_dir) {
    DemoState st;
    SageGpuDeviceConfig gc = sage_gpu_device_config_default();
    SageGpuDevice* gpu;
    int rc = 0;
    st.pack_dir = pack_dir;
    st.width = 960;
    st.height = 540;
    st.volume_backend_mode = volume_mode;
    st.shot_dir = shot_dir;
    (void)pack_name;
    gc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    gc.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gc.surface_width = st.width;
    gc.surface_height = st.height;
    gpu = sage_gpu_device_create(&gc);
    if (!gpu) {
        std::puts("SKIP: Vulkan ICD unavailable");
        return 77;
    }
    st.gpu = gpu;
    if (!init_common(&st, gpu, 0)) {
        std::fprintf(stderr, "bench setup failed\n");
        rc = 1;
        goto done;
    }
    std::printf("M20/M28 three-tier bench @ %dx%d, %d frames/tier | tier 1 liquid: PBF, FLIP, PIC "
                "| tier 3 volume: %s\n",
                st.width, st.height, frames,
                st.volume_backend == SAGE_VOLUME_VIBRANT ? "vibrant .vbr (HDDA)"
                                                         : "SAGEVDB1 (dense)");
    /* Tier 1 runs once per liquid solver from a fresh pour, then tiers 2 and 3. */
    for (int run = 0; run < LIQUID_COUNT + 2 && rc == 0; ++run) {
        int tier = run < LIQUID_COUNT ? 0 : run - LIQUID_COUNT + 1;
        if (tier == 0) {
            st.liquid_solver = run;
            reset_liquid(&st);
            if (!st.liquid) {
                std::fprintf(stderr, "liquid solver %s unavailable\n", liquid_solver_name(run));
                rc = 1;
                break;
            }
        }
        apply_tier(&st, tier);
        for (int i = 0; i < 10; ++i) {
            if (render_frame(&st, 1.0f / 60.0f) != SAGE_OK) {
                rc = 1;
                break;
            }
        }
        auto t0 = std::chrono::steady_clock::now();
        double step_sum = 0;
        for (int i = 0; i < frames; ++i) {
            if (render_frame(&st, 1.0f / 60.0f) != SAGE_OK) {
                rc = 1;
                break;
            }
            step_sum += st.last_step_ms;
        }
        sage_gpu_device_wait_idle(gpu);
        double total_ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        SageFluidRenderStats rs;
        sage_fluid_render_get_stats(st.fr, &rs);
        char label[48];
        if (tier == 0)
            std::snprintf(label, sizeof(label), "tier 1 (%s)", liquid_solver_name(st.liquid_solver));
        else
            std::snprintf(label, sizeof(label), "tier %d", tier + 1);
        std::printf(
            "%s: %.2f ms/frame (%.1f fps) | sim %.2f ms/frame | draw %u | liquid %u "
            "(gpu %d) | gas %u | volume %u | gpu %.2f MiB\n",
            label, total_ms / (double)frames, 1000.0 * (double)frames / total_ms,
            step_sum / (double)frames, rs.draw_calls, rs.liquid_particles, rs.liquid_gpu,
            rs.gas_cells, rs.volume_cells, (double)rs.gpu_bytes / (1024.0 * 1024.0));
        if (tier == 0) {
            SageFluidStats fs;
            uint32_t census[4];
            sage_fluid_stats(st.liquid, &fs);
            liquid_census(&st, census);
            std::printf("  liquid: %u on the floor, %u on bowl/Suzanne, %u in flight, %u inside "
                        "a collider\n",
                        census[0], census[1], census[2], census[3]);
            if (fs.backend == SAGE_FLUID_CPU_FLIP) {
                /* Surface volume is the iso-0.5 reconstruction: low for spray and
                 * one-cell films, so it is reported here rather than on the HUD. */
                std::printf("  %s: %u particles, grid %ux%ux%u, surface volume %.1f%% of "
                            "particle volume, pressure %u it / residual %.1e, %llu failed "
                            "solves, %.2f MiB\n",
                            liquid_solver_tag(st.liquid_solver), fs.particle_count,
                            fs.grid_dims[0], fs.grid_dims[1], fs.grid_dims[2],
                            fs.displaced_volume_m3 > 0
                                ? 100.0 * fs.reconstructed_volume_m3 / fs.displaced_volume_m3
                                : 0.0,
                            fs.pressure_iterations, (double)fs.pressure_residual,
                            (unsigned long long)fs.pressure_failed_solves,
                            (double)fs.allocated_bytes / 1048576.0);
                if (fs.pressure_failed_solves) rc = 1;
            }
            write_shot(&st, liquid_solver_tag(st.liquid_solver));
        } else {
            write_shot(&st, tier == 1 ? "gas" : "volume");
        }
        if (tier == 2) {
            SageFluidRenderVolumeStats vs;
            sage_fluid_render_get_volume_stats(st.fr, &vs);
            std::printf("  tier 3 volume: %s | frame %u | leaves %u | streamed %.2f MiB | "
                        "resident %.2f MiB\n",
                        vs.backend == SAGE_VOLUME_VIBRANT ? "vibrant(.vbr HDDA)"
                                                          : "SAGEVDB1(dense)",
                        vs.frame_index, vs.leaf_count, (double)vs.payload_bytes / 1048576.0,
                        (double)vs.gpu_bytes / 1048576.0);
        }
    }
    {
        std::vector<uint8_t> pixels((size_t)st.width * st.height * 4u);
        if (rc == 0 &&
            sage_r3d_readback_rgba8(st.r3d, pixels.data(), st.width * 4) == SAGE_OK) {
            uint32_t crc = 2166136261u;
            for (uint8_t b : pixels) crc = (crc ^ b) * 16777619u;
            uint32_t nonbg = 0;
            for (size_t i = 0; i < pixels.size(); i += 4)
                if (pixels[i] != pixels[0] || pixels[i + 1] != pixels[1] ||
                    pixels[i + 2] != pixels[2])
                    ++nonbg;
            std::printf("final frame CRC32 %08x, %u non-background pixels\n", crc, nonbg);
            if (nonbg < 1000) rc = 1;
        }
    }
done:
    demo_shutdown(nullptr, &st);
    sage_gpu_device_destroy(gpu);
    return rc;
}

} // namespace

int main(int argc, char** argv) {
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
    const char* pack_name = "demo.sagepack";
    int volume_mode = 0; /* 0 auto, 1 vdb1, 2 vibrant */
    int liquid_solver = LIQUID_VK_PBF;
    const char* shot_dir = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--shot-dir=", 11) == 0) shot_dir = argv[i] + 11;
        if (std::strncmp(argv[i], "--liquid=", 9) == 0) {
            const char* v = argv[i] + 9;
            if (std::strcmp(v, "pbf") == 0)
                liquid_solver = LIQUID_VK_PBF;
            else if (std::strcmp(v, "flip") == 0)
                liquid_solver = LIQUID_FLIP;
            else if (std::strcmp(v, "pic") == 0)
                liquid_solver = LIQUID_PIC;
            else {
                std::fprintf(stderr, "unknown --liquid=%s (pbf|flip|pic)\n", v);
                return 2;
            }
        }
        if (std::strncmp(argv[i], "--volume-backend=", 17) == 0) {
            const char* v = argv[i] + 17;
            if (std::strcmp(v, "auto") == 0)
                volume_mode = 0;
            else if (std::strcmp(v, "vdb1") == 0)
                volume_mode = 1;
            else if (std::strcmp(v, "vibrant") == 0)
                volume_mode = 2;
            else {
                std::fprintf(stderr, "unknown --volume-backend=%s (vibrant|vdb1|auto)\n", v);
                return 2;
            }
        }
    }
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bench") == 0) {
            int frames = 60;
            if (i + 1 < argc && argv[i + 1][0] != '-') pack_dir = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] != '-') pack_name = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] != '-') frames = std::atoi(argv[++i]);
            return run_bench(pack_dir, pack_name, frames, volume_mode, shot_dir);
        }
        if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) pack_dir = argv[i] + 11;
    }

    SageAppConfig app_cfg = sage_app_config_default();
    app_cfg.width = 1280;
    app_cfg.height = 720;
    app_cfg.vsync = SAGE_VSYNC_ON;
    app_cfg.gpu_memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;
    app_cfg.enable_gpu = 1;
    app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
    app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
    app_cfg.title = "SAGE · M20/M28 Three-Tier Fluids";
    SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
    sdl_cfg.title = app_cfg.title;
    sdl_cfg.width = app_cfg.width;
    sdl_cfg.height = app_cfg.height;
    sdl_cfg.vsync = app_cfg.vsync;
    sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
    SagePlatform* plat = sage_platform_sdl3_create(&sdl_cfg, nullptr);
    if (!plat) {
        std::fprintf(stderr, "Vulkan window unavailable; M20 fluid demo needs Vulkan.\n");
        return 1;
    }
    SageApp* app = sage_app_create(plat, &app_cfg, nullptr);
    if (!app) {
        sage_platform_destroy(plat);
        return 1;
    }
    DemoState st;
    st.pack_dir = pack_dir;
    st.volume_backend_mode = volume_mode;
    st.liquid_solver = liquid_solver;
    SageResult r = sage_app_run(app, demo_init, demo_frame, demo_shutdown, &st);
    sage_app_destroy(app);
    return r == SAGE_OK ? 0 : 1;
}
