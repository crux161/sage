/*
 * SAGE Amazon Lumberyard Bistro v5.2 Benchmark Demo (sage_bistro_demo).
 *
 * Pure SAGE public APIs (zero SDL, zero fopen, zero STL streams — loads both
 * demo.sagepack and bistro_exterior.sagebistro exclusively through SageVfs):
 *   - 2.83M-triangle, 132-material textured Parisian Bistro Exterior (or 1.05M
 *     Bistro Interior via --interior) baked offline via sage_bistro_bake
 *   - Real sRGB BaseColor + Alpha-Cutout foliage/vines + Linear ORM PBR maps
 *   - 2048x2048 D32F 3x3 PCF sun shadow map + M5 volumetric sky & rain sheen
 *   - 16 warm Parisian streetlamp point lights + ACES/AgX HDR bloom
 *   - Single-draw-call sage_ui GPU telemetry HUD + --bench-seconds flythrough
 *
 * Controls:
 *   W/A/S/D, Q/E   : Free-fly camera (Shift = 3x speed)
 *   Arrow Keys     : Look yaw / pitch
 *   1..4           : Curated Bistro camera presets
 *   C              : Toggle smooth cinematic benchmark flythrough
 *   N              : Cycle time-of-day (Afternoon / Golden Hour / Night / Morning)
 *   R              : Toggle Rain & wet cobblestone sheen
 *   H              : Toggle sun shadows
 *   T / F1 / Esc   : ACES-AgX tonemap / Toggle HUD / Quit
 */
#include "sage/sage_asset.h"
#include "sage/sage_bistro_format.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"
#include "sage/sage_ui.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

static const float kPi = 3.14159265358979323846f;
static const uint32_t kMaxFrameSamples = 8192u;

struct BistroMeshRuntime {
    SageMesh3D mesh;
    SageMaterial3D mat;
    int32_t cast_shadow;
    uint32_t tri_count;
};

struct BistroState {
    const char* pack_dir;
    const char* scene_file;
    int bench_mode;
    int32_t shadows_enabled;

    SagePlatform* platform;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageUiContext* ui;
    SageShaderAssetView sh_ui_vs, sh_ui_fs;
    int ui_gpu_inited;
    int show_hud;

    /* Ink fallback offscreen readback (when --backend=ink) */
    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;

    /* Loaded SAGEBST1 scene data */
    SageBistroHeader header;
    SageTexture3D* textures;
    uint32_t texture_count;
    BistroMeshRuntime* meshes;
    uint32_t mesh_count;
    double load_ms;

    /* Camera & lighting controls */
    float cam_pos[3];
    float cam_yaw;
    float cam_pitch;
    float cam_fov;
    int active_preset;
    int cinematic_tour;
    float tour_time;
    int time_mode; /* 0=Afternoon, 1=Golden Hour, 2=Night, 3=Morning */
    int rain_enabled;
    SageTonemapMode tonemap;
    int prev_keys[16];

    /* HUD widgets */
    SageUiId ui_panel;
    SageUiId ui_title;
    SageUiId ui_perf;
    SageUiId ui_geo;
    SageUiId ui_scene;
    SageUiId ui_hint;

    /* Benchmark telemetry */
    float frame_ms_samples[kMaxFrameSamples];
    uint32_t sample_count;
    uint64_t frames_rendered;
    double sum_frame_ms;
    double sum_gpu_ms;
    double sum_tris_drawn;
    double sum_draw_calls;
    double hud_accum_s;
    double hud_fps;
    double hud_frame_ms;
    double hud_p99_ms;
};

static void apply_camera_preset(BistroState* st, int idx) {
    if (st->header.camera_count == 0u) return;
    if (idx < 0) idx = 0;
    if ((uint32_t)idx >= st->header.camera_count) idx = (int)st->header.camera_count - 1;
    const SageBistroCameraDesc& c = st->header.cameras[idx];
    st->cam_pos[0] = c.position[0];
    st->cam_pos[1] = c.position[1];
    st->cam_pos[2] = c.position[2];
    float dx = c.target[0] - c.position[0];
    float dy = c.target[1] - c.position[1];
    float dz = c.target[2] - c.position[2];
    float horiz = std::sqrt(dx * dx + dz * dz);
    st->cam_yaw = std::atan2(dx, dz);
    st->cam_pitch = std::atan2(dy, horiz > 1e-4f ? horiz : 1e-4f);
    st->cam_fov = (c.fov_y_degrees > 20.0f && c.fov_y_degrees < 110.0f) ? c.fov_y_degrees : 52.0f;
    st->active_preset = idx;
}

static void apply_time_of_day(BistroState* st) {
    static const float kHours[4] = { 14.25f, 18.00f, 21.00f, 10.00f };
    sage_sky_set_time_of_day(st->sky, kHours[st->time_mode & 3]);
}

static const char* time_mode_name(int mode) {
    static const char* kNames[4] = { "AFTERNOON 14:15", "GOLDEN HR 18:00", "NIGHT 21:00", "MORNING 10:00" };
    return kNames[mode & 3];
}

static int cmp_float_asc(const void* a, const void* b) {
    float fa = *static_cast<const float*>(a);
    float fb = *static_cast<const float*>(b);
    return (fa > fb) - (fa < fb);
}

static float compute_percentile_ms(const float* samples, uint32_t count, float pct) {
    if (!samples || count == 0u) return 0.0f;
    float* tmp = static_cast<float*>(sage_alloc(NULL, (size_t)count * sizeof(float)));
    if (!tmp) return 0.0f;
    std::memcpy(tmp, samples, (size_t)count * sizeof(float));
    std::qsort(tmp, count, sizeof(float), cmp_float_asc);
    uint32_t idx = (uint32_t)(pct * (float)(count - 1u) + 0.5f);
    if (idx >= count) idx = count - 1u;
    float val = tmp[idx];
    sage_free(NULL, tmp);
    return val;
}

static void eval_cinematic_camera(const BistroState* st, float t, SageCamera3D* out_cam) {
    if (st->header.camera_count >= 2u) {
        /* Smooth cyclic Catmull-like cubic blend between curated street & vista presets. */
        float seg_dur = 4.5f;
        uint32_t n = st->header.camera_count;
        float u_total = std::fmod(t / seg_dur, (float)n);
        uint32_t i0 = (uint32_t)u_total % n;
        uint32_t i1 = (i0 + 1u) % n;
        float f = u_total - std::floor(u_total);
        /* Smoothstep cubic easing */
        float s = f * f * (3.0f - 2.0f * f);
        const SageBistroCameraDesc& a = st->header.cameras[i0];
        const SageBistroCameraDesc& b = st->header.cameras[i1];
        for (int k = 0; k < 3; ++k) {
            out_cam->position[k] = a.position[k] + (b.position[k] - a.position[k]) * s;
            out_cam->target[k]   = a.target[k]   + (b.target[k]   - a.target[k])   * s;
        }
        /* Gentle horizontal drift on the Hero Street shot so even short 3s benches move visibly */
        out_cam->position[0] += std::sin(t * 0.45f) * 1.2f;
        out_cam->position[1] += std::sin(t * 0.30f) * 0.25f;
        out_cam->fov_y_degrees = a.fov_y_degrees + (b.fov_y_degrees - a.fov_y_degrees) * s;
    } else {
        out_cam->position[0] = st->cam_pos[0];
        out_cam->position[1] = st->cam_pos[1];
        out_cam->position[2] = st->cam_pos[2];
        out_cam->target[0] = st->cam_pos[0];
        out_cam->target[1] = st->cam_pos[1];
        out_cam->target[2] = st->cam_pos[2] + 10.0f;
        out_cam->fov_y_degrees = 52.0f;
    }
    out_cam->up[0] = 0.0f; out_cam->up[1] = 1.0f; out_cam->up[2] = 0.0f;
    out_cam->near_plane = 0.15f;
    out_cam->far_plane = 280.0f;
}

static SageResult load_bistro_scene(BistroState* st, SageVfs* vfs) {
    uint64_t t0 = sage_platform_time_ns(st->platform);
    uint8_t* file_bytes = NULL;
    size_t file_size = 0u;
    if (sage_vfs_read_all(vfs, st->scene_file, NULL, &file_bytes, &file_size) != SAGE_OK ||
        !file_bytes || file_size < sizeof(SageBistroHeader)) {
        sage_free(NULL, file_bytes);
        std::fprintf(stderr, "ERROR: Failed to read '%s' from '%s'. Run sage_bistro_bake first.\n",
                     st->scene_file, st->pack_dir);
        return SAGE_ERR_NOT_FOUND;
    }

    std::memcpy(&st->header, file_bytes, sizeof(SageBistroHeader));
    if (std::memcmp(st->header.magic, SAGE_BISTRO_MAGIC, 8u) != 0 ||
        st->header.version != SAGE_BISTRO_VERSION) {
        sage_free(NULL, file_bytes);
        return SAGE_ERR_ARGUMENT;
    }

    size_t tex_table_off = sizeof(SageBistroHeader);
    size_t mesh_table_off = tex_table_off + (size_t)st->header.texture_count * sizeof(SageBistroTextureEntry);
    size_t table_end = mesh_table_off + (size_t)st->header.mesh_count * sizeof(SageBistroMeshEntry);
    if (table_end > file_size) {
        sage_free(NULL, file_bytes);
        return SAGE_ERR_ARGUMENT;
    }

    const SageBistroTextureEntry* tex_entries =
        reinterpret_cast<const SageBistroTextureEntry*>(file_bytes + tex_table_off);
    const SageBistroMeshEntry* mesh_entries =
        reinterpret_cast<const SageBistroMeshEntry*>(file_bytes + mesh_table_off);

    /* Upload all LZ4-compressed RGBA8 PBR textures (BaseColor + ORM) */
    st->texture_count = st->header.texture_count;
    if (st->texture_count > 0u) {
        st->textures = static_cast<SageTexture3D*>(
            sage_calloc(NULL, st->texture_count, sizeof(SageTexture3D)));
        if (!st->textures) {
            sage_free(NULL, file_bytes);
            return SAGE_ERR_NOMEM;
        }
        uint8_t* scratch = NULL;
        size_t scratch_cap = 0u;
        for (uint32_t i = 0u; i < st->texture_count; ++i) {
            const SageBistroTextureEntry& te = tex_entries[i];
            if (te.data_offset + te.compressed_size > file_size || te.uncompressed_size == 0u) continue;
            if (te.uncompressed_size > scratch_cap) {
                uint8_t* next = static_cast<uint8_t*>(sage_realloc(NULL, scratch, te.uncompressed_size));
                if (!next) { sage_free(NULL, scratch); sage_free(NULL, file_bytes); return SAGE_ERR_NOMEM; }
                scratch = next;
                scratch_cap = te.uncompressed_size;
            }
            size_t got = sage_lz4_decompress(file_bytes + te.data_offset,
                                             te.compressed_size,
                                             scratch,
                                             te.uncompressed_size);
            if (got == te.uncompressed_size) {
                (void)sage_r3d_texture_create_rgba8(st->r3d, te.width, te.height, scratch, &st->textures[i]);
            }
        }
        sage_free(NULL, scratch);
    }

    /* Upload all LZ4-compressed material mesh buckets (2.83M tris across 132 buckets) */
    st->mesh_count = st->header.mesh_count;
    if (st->mesh_count > 0u) {
        st->meshes = static_cast<BistroMeshRuntime*>(
            sage_calloc(NULL, st->mesh_count, sizeof(BistroMeshRuntime)));
        if (!st->meshes) {
            sage_free(NULL, file_bytes);
            return SAGE_ERR_NOMEM;
        }
        uint8_t* vb_buf = NULL;
        size_t vb_cap = 0u;
        uint8_t* ib_buf = NULL;
        size_t ib_cap = 0u;

        for (uint32_t i = 0u; i < st->mesh_count; ++i) {
            const SageBistroMeshEntry& me = mesh_entries[i];
            if (me.vb_offset + me.vb_compressed_size > file_size ||
                me.ib_offset + me.ib_compressed_size > file_size) continue;
            if (me.vb_uncompressed_size > vb_cap) {
                uint8_t* next = static_cast<uint8_t*>(sage_realloc(NULL, vb_buf, me.vb_uncompressed_size));
                if (!next) { sage_free(NULL, vb_buf); sage_free(NULL, ib_buf); sage_free(NULL, file_bytes); return SAGE_ERR_NOMEM; }
                vb_buf = next;
                vb_cap = me.vb_uncompressed_size;
            }
            if (me.ib_uncompressed_size > ib_cap) {
                uint8_t* next = static_cast<uint8_t*>(sage_realloc(NULL, ib_buf, me.ib_uncompressed_size));
                if (!next) { sage_free(NULL, vb_buf); sage_free(NULL, ib_buf); sage_free(NULL, file_bytes); return SAGE_ERR_NOMEM; }
                ib_buf = next;
                ib_cap = me.ib_uncompressed_size;
            }
            size_t got_vb = sage_lz4_decompress(file_bytes + me.vb_offset, me.vb_compressed_size,
                                                vb_buf, me.vb_uncompressed_size);
            size_t got_ib = sage_lz4_decompress(file_bytes + me.ib_offset, me.ib_compressed_size,
                                                ib_buf, me.ib_uncompressed_size);
            if (got_vb != me.vb_uncompressed_size || got_ib != me.ib_uncompressed_size) continue;

            SageMeshAssetView mv = {};
            mv.vertices = reinterpret_cast<const SageMeshVertex*>(vb_buf);
            mv.vertex_count = me.vertex_count;
            mv.indices = reinterpret_cast<const uint32_t*>(ib_buf);
            mv.index_count = me.index_count;
            std::memcpy(mv.aabb_min, me.aabb_min, sizeof(float) * 3u);
            std::memcpy(mv.aabb_max, me.aabb_max, sizeof(float) * 3u);

            SageMesh3D mh = SAGE_R3D_INVALID_MESH;
            if (sage_r3d_mesh_create_from_view(st->r3d, &mv, &mh) != SAGE_OK) {
                continue;
            }
            BistroMeshRuntime& rt = st->meshes[i];
            rt.mesh = mh;
            rt.mat = sage_r3d_material_default();
            std::memcpy(rt.mat.base_color, me.base_color, sizeof(float) * 4u);
            rt.mat.metallic = me.metallic;
            rt.mat.roughness = me.roughness;
            rt.mat.emissive = me.emissive;
            rt.mat.ao = me.ao;
            rt.mat.alpha_cutoff = me.alpha_cutoff;
            if (me.albedo_tex_index >= 0 && (uint32_t)me.albedo_tex_index < st->texture_count) {
                rt.mat.albedo_tex = st->textures[me.albedo_tex_index];
            }
            if (me.orm_tex_index >= 0 && (uint32_t)me.orm_tex_index < st->texture_count) {
                rt.mat.orm_tex = st->textures[me.orm_tex_index];
            }
            rt.cast_shadow = me.cast_shadow;
            rt.tri_count = me.index_count / 3u;
        }
        sage_free(NULL, vb_buf);
        sage_free(NULL, ib_buf);
    }

    sage_free(NULL, file_bytes);
    uint64_t t1 = sage_platform_time_ns(st->platform);
    st->load_ms = (double)(t1 - t0) * 1e-6;
    std::printf("Loaded %s in %.1f ms (%u meshes, %u textures, %u tris, %u streetlamps)\n",
                st->scene_file, st->load_ms, st->mesh_count, st->texture_count,
                st->header.total_triangles, st->header.light_count);
    return SAGE_OK;
}

static void submit_bistro_scene(BistroState* st) {
    SageCamera3D cam = sage_r3d_camera_default();
    if (st->cinematic_tour) {
        eval_cinematic_camera(st, st->tour_time, &cam);
    } else {
        float cp = std::cos(st->cam_pitch);
        float sp = std::sin(st->cam_pitch);
        float fx = std::sin(st->cam_yaw) * cp;
        float fy = sp;
        float fz = std::cos(st->cam_yaw) * cp;
        cam.position[0] = st->cam_pos[0];
        cam.position[1] = st->cam_pos[1];
        cam.position[2] = st->cam_pos[2];
        cam.target[0] = st->cam_pos[0] + fx * 12.0f;
        cam.target[1] = st->cam_pos[1] + fy * 12.0f;
        cam.target[2] = st->cam_pos[2] + fz * 12.0f;
        cam.up[0] = 0.0f; cam.up[1] = 1.0f; cam.up[2] = 0.0f;
        cam.fov_y_degrees = st->cam_fov;
        cam.near_plane = 0.15f;
        cam.far_plane = 280.0f;
    }

    SageSunLight3D sun;
    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 42.0f;
    sun.shadow_bias = 0.0022f;
    sun.cast_shadows = st->shadows_enabled ? 1 : 0;

    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = st->tonemap;
    post.exposure = (st->time_mode == 2) ? 1.55f : 1.18f;
    post.bloom_threshold = 1.20f;
    post.bloom_strength = (st->time_mode == 2) ? 0.34f : 0.20f;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    /* Add Parisian streetlamp & bistro terrace warm point lights (stronger at golden hour/night!) */
    float lamp_boost = (st->time_mode == 2) ? 2.4f : ((st->time_mode == 1) ? 1.5f : 0.75f);
    for (uint32_t i = 0u; i < st->header.light_count && i < SAGE_R3D_MAX_POINT_LIGHTS; ++i) {
        SagePointLight3D pl;
        std::memcpy(pl.position, st->header.lights[i].position, sizeof(float) * 3u);
        pl.radius = st->header.lights[i].radius;
        std::memcpy(pl.color, st->header.lights[i].color, sizeof(float) * 3u);
        pl.intensity = st->header.lights[i].intensity * lamp_boost;
        (void)sage_r3d_add_point_light(st->r3d, &pl);
    }

    SageTransform id;
    sage_transform_identity(&id);
    float emis_boost = (st->time_mode == 2) ? 2.2f : ((st->time_mode == 1) ? 1.35f : 0.85f);
    for (uint32_t i = 0u; i < st->mesh_count; ++i) {
        const BistroMeshRuntime& rt = st->meshes[i];
        if (rt.mesh == SAGE_R3D_INVALID_MESH) continue;
        SageMaterial3D m = rt.mat;
        m.emissive *= emis_boost;
        (void)sage_r3d_submit_mesh(st->r3d, rt.mesh, &id, &m,
                                   (st->shadows_enabled && rt.cast_shadow) ? 1 : 0);
    }
}

extern "C" SageResult bistro_ui_overlay(SageGpuDevice* gpu, SageGpuRenderPass pass,
                                        int32_t w, int32_t h, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    if (!st || !st->ui || !st->show_hud) return SAGE_OK;
    if (!st->ui_gpu_inited &&
        sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK) {
        st->ui_gpu_inited = 1;
    }
    if (st->ui_gpu_inited) return sage_ui_render_gpu(st->ui, gpu, w, h);
    return SAGE_OK;
}

extern "C" SageResult bistro_gpu_render(SageApp*, SageGpuDevice*, int32_t w, int32_t h, float, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_bistro_scene(st);
    SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        SageRender3DStats stats;
        sage_r3d_get_stats(st->r3d, &stats);
        st->sum_gpu_ms += stats.gpu_time_ms;
        st->sum_tris_drawn += (double)stats.triangles_drawn;
        st->sum_draw_calls += (double)stats.draw_calls;
        st->frames_rendered++;
    }
    return r;
}

extern "C" void bistro_ink_blit(float out_rgba[4], float fx, float fy,
                                float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const BistroState* st = static_cast<const BistroState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.45f; out_rgba[1] = 0.60f; out_rgba[2] = 0.78f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((fx / (rx > 0.0f ? rx : 1.0f)) * (float)st->ink_w);
    int sy = (int)((1.0f - (fy / (ry > 0.0f ? ry : 1.0f))) * (float)st->ink_h);
    if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
    if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
    const uint8_t* px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
    out_rgba[0] = px[0] * (1.0f / 255.0f); out_rgba[1] = px[1] * (1.0f / 255.0f);
    out_rgba[2] = px[2] * (1.0f / 255.0f); out_rgba[3] = 1.0f;
}

extern "C" void bistro_frame(SageApp* app, float dt, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    const SageInput* in = sage_app_input(app);

    if (dt > 0.0f) {
        float ms = dt * 1000.0f;
        st->sum_frame_ms += (double)ms;
        if (st->sample_count < kMaxFrameSamples) {
            st->frame_ms_samples[st->sample_count++] = ms;
        }
        st->hud_accum_s += (double)dt;
    }

    if (st->cinematic_tour) {
        st->tour_time += dt;
    }

    if (in && !st->bench_mode) {
        float look_spd = 1.65f * dt;
        int moved = 0;
        if (sage_input_key_down(in, SAGE_KEY_LEFT))  { st->cam_yaw += look_spd; moved = 1; }
        if (sage_input_key_down(in, SAGE_KEY_RIGHT)) { st->cam_yaw -= look_spd; moved = 1; }
        if (sage_input_key_down(in, SAGE_KEY_UP))    { st->cam_pitch += look_spd; moved = 1; }
        if (sage_input_key_down(in, SAGE_KEY_DOWN))  { st->cam_pitch -= look_spd; moved = 1; }
        if (st->cam_pitch > 1.35f) st->cam_pitch = 1.35f;
        if (st->cam_pitch < -1.35f) st->cam_pitch = -1.35f;

        float cp = std::cos(st->cam_pitch);
        float sp = std::sin(st->cam_pitch);
        float fx = std::sin(st->cam_yaw) * cp;
        float fy = sp;
        float fz = std::cos(st->cam_yaw) * cp;
        float rx = std::cos(st->cam_yaw);
        float rz = -std::sin(st->cam_yaw);

        float spd = (sage_input_key_down(in, SAGE_KEY_LSHIFT) || sage_input_key_down(in, SAGE_KEY_RSHIFT))
                        ? 22.0f : 7.5f;
        float step = spd * dt;
        if (sage_input_key_down(in, SAGE_KEY_W)) { st->cam_pos[0] += fx * step; st->cam_pos[1] += fy * step; st->cam_pos[2] += fz * step; moved = 1; }
        if (sage_input_key_down(in, SAGE_KEY_S)) { st->cam_pos[0] -= fx * step; st->cam_pos[1] -= fy * step; st->cam_pos[2] -= fz * step; moved = 1; }
        if (sage_input_key_down(in, SAGE_KEY_A)) { st->cam_pos[0] += rx * step; st->cam_pos[2] += rz * step; moved = 1; }
        if (sage_input_key_down(in, SAGE_KEY_D)) { st->cam_pos[0] -= rx * step; st->cam_pos[2] -= rz * step; moved = 1; }
        if (sage_input_key_down(in, SAGE_KEY_E)) { st->cam_pos[1] += step; moved = 1; }
        if (sage_input_key_down(in, SAGE_KEY_Q)) { st->cam_pos[1] -= step; moved = 1; }
        if (moved) st->cinematic_tour = 0;

        const SageKey pkeys[4] = { SAGE_KEY_1, SAGE_KEY_2, SAGE_KEY_3, SAGE_KEY_4 };
        for (int i = 0; i < 4; ++i) {
            int down = sage_input_key_down(in, pkeys[i]);
            if (down && !st->prev_keys[i]) {
                st->cinematic_tour = 0;
                apply_camera_preset(st, i);
            }
            st->prev_keys[i] = down;
        }
        int kc = sage_input_key_down(in, SAGE_KEY_C);
        if (kc && !st->prev_keys[4]) st->cinematic_tour = !st->cinematic_tour;
        st->prev_keys[4] = kc;

        int kn = sage_input_key_down(in, SAGE_KEY_N);
        if (kn && !st->prev_keys[5]) {
            st->time_mode = (st->time_mode + 1) & 3;
            apply_time_of_day(st);
        }
        st->prev_keys[5] = kn;

        int kr = sage_input_key_down(in, SAGE_KEY_R);
        if (kr && !st->prev_keys[6]) {
            st->rain_enabled = !st->rain_enabled;
            sage_sky_set_weather(st->sky, st->rain_enabled ? SAGE_WEATHER_RAIN : SAGE_WEATHER_CLEAR);
        }
        st->prev_keys[6] = kr;

        int kh = sage_input_key_down(in, SAGE_KEY_H);
        if (kh && !st->prev_keys[7]) st->shadows_enabled = !st->shadows_enabled;
        st->prev_keys[7] = kh;

        int kt = sage_input_key_down(in, SAGE_KEY_T);
        if (kt && !st->prev_keys[8]) {
            st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        }
        st->prev_keys[8] = kt;

        int kf1 = sage_input_key_down(in, SAGE_KEY_F1);
        if (kf1 && !st->prev_keys[9]) st->show_hud = !st->show_hud;
        st->prev_keys[9] = kf1;
    }

    sage_sky_update(st->sky, dt);

    /* Refresh benchmark HUD 4 times per second */
    int32_t vw = 1280, vh = 720;
    float scale = 1.0f;
    sage_platform_output_size(st->platform, &vw, &vh, &scale);
    if (!sage_app_gpu(app)) { vw = st->ink_w; vh = st->ink_h; }

    if (st->hud_accum_s >= 0.25 || st->frames_rendered < 2u) {
        st->hud_accum_s = 0.0;
        SageRender3DStats stats;
        sage_r3d_get_stats(st->r3d, &stats);
        double avg_ms = st->sample_count > 0u ? (st->sum_frame_ms / (double)st->sample_count) : (dt * 1000.0);
        st->hud_frame_ms = avg_ms;
        st->hud_fps = avg_ms > 0.01 ? (1000.0 / avg_ms) : 0.0;
        uint32_t tail = st->sample_count > 120u ? 120u : st->sample_count;
        st->hud_p99_ms = tail > 0u
                             ? (double)compute_percentile_ms(st->frame_ms_samples + (st->sample_count - tail), tail, 0.99f)
                             : avg_ms;

        char line[128];
        std::snprintf(line, sizeof(line), "FPS %.1f  |  FRAME %.2f MS (P99 %.2f)  |  GPU %.2f MS",
                      st->hud_fps, st->hud_frame_ms, st->hud_p99_ms, stats.gpu_time_ms);
        sage_ui_set_text(st->ui, st->ui_perf, line);

        double mtris_drawn = (double)stats.triangles_drawn / 1e6;
        double mtris_total = (double)st->header.total_triangles / 1e6;
        double vram_mb = (double)stats.vram_used_bytes / (1024.0 * 1024.0);
        double budg_mb = (double)stats.vram_budget_bytes / (1024.0 * 1024.0);
        std::snprintf(line, sizeof(line), "TRIS %.2fM (SCENE %.2fM) | DRAWS %u | VRAM %.0f/%.0f MB",
                      mtris_drawn, mtris_total, stats.draw_calls, vram_mb, budg_mb);
        sage_ui_set_text(st->ui, st->ui_geo, line);

        const char* cam_name = st->cinematic_tour
                                   ? "CINEMATIC TOUR"
                                   : ((uint32_t)st->active_preset < st->header.camera_count
                                          ? st->header.cameras[st->active_preset].name
                                          : "FREE FLY");
        std::snprintf(line, sizeof(line), "CAM: %s | %s | %s | SHD:%s",
                      cam_name, time_mode_name(st->time_mode),
                      st->tonemap == SAGE_TONEMAP_ACES ? "ACES" : "AGX",
                      st->shadows_enabled ? "ON" : "OFF");
        sage_ui_set_text(st->ui, st->ui_scene, line);
    }

    sage_ui_set_rect(st->ui, st->ui_hint, { 16.0f, (float)vh - 28.0f, (float)vw - 32.0f, 20.0f });
    sage_ui_update(st->ui, in, vw, vh, dt);

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_bistro_scene(st);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            if (st->show_hud) {
                sage_ui_rasterize_rgba8(st->ui, st->ink_readback, st->ink_w, st->ink_h, st->ink_w * 4);
            }
            st->frames_rendered++;
        }
    }
}

extern "C" SageResult bistro_init(SageApp* app, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    SageGpuDevice* gpu = sage_app_gpu(app);
    st->platform = sage_app_platform(app);
    st->show_hud = 1;
    st->tonemap = SAGE_TONEMAP_ACES;
    st->cinematic_tour = st->bench_mode ? 1 : 0;

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 14.25f;
    scfg.initial_preset = SAGE_WEATHER_CLEAR;
    scfg.time_scale_hours_per_sec = 0.0f; /* Keep sun steady for reproducible benchmark lighting */
    st->sky = sage_sky_create(&scfg, NULL);

    static const char* kNames[12] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag",
        "shaders/sky_vol.vert",    "shaders/sky_vol.frag",
        "shaders/sky_comp.vert",   "shaders/sky_comp.frag"
    };
    SageRender3DShaders sh = {};
    SageShaderAssetView* dst[12] = {
        &sh.shadow_vs,  &sh.shadow_fs,  &sh.pbr_vs,      &sh.pbr_fs,
        &sh.debug_vs,   &sh.debug_fs,   &sh.post_vs,     &sh.post_fs,
        &sh.sky_vol_vs, &sh.sky_vol_fs, &sh.sky_comp_vs, &sh.sky_comp_fs
    };
    for (int i = 0; i < 12; ++i) {
        SageAssetHandle h = 0u;
        if (sage_asset_load(st->assets, kNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) {
            return SAGE_ERR_NOT_FOUND;
        }
    }
    SageAssetHandle hui_vs = 0u, hui_fs = 0u;
    if (sage_asset_load(st->assets, "shaders/ui.vert", SAGE_ASSET_SHADER, &hui_vs) != SAGE_OK ||
        sage_asset_get_shader(st->assets, hui_vs, &st->sh_ui_vs) != SAGE_OK ||
        sage_asset_load(st->assets, "shaders/ui.frag", SAGE_ASSET_SHADER, &hui_fs) != SAGE_OK ||
        sage_asset_get_shader(st->assets, hui_fs, &st->sh_ui_fs) != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.shadow_map_size = 2048;
    rcfg.enable_shadows = 1;
    rcfg.enable_hdr_post = 1;

    if (gpu) {
        int32_t w = 1280, h = 720;
        float sc = 1.0f;
        sage_platform_output_size(st->platform, &w, &h, &sc);
        rcfg.width = w > 0 ? w : 1280;
        rcfg.height = h > 0 ? h : 720;
        rcfg.use_swapchain = 1;
        st->r3d = sage_r3d_create(gpu, &rcfg, &sh, NULL);
        if (!st->r3d) return SAGE_ERR_RENDER;
        sage_r3d_set_sky(st->r3d, st->sky);
        sage_r3d_set_overlay_callback(st->r3d, bistro_ui_overlay, st);
        sage_app_set_gpu_render(app, bistro_gpu_render, st);
    } else {
        st->ink_w = 640;
        st->ink_h = 360;
        SageGpuDeviceConfig ig = sage_gpu_device_config_default();
        ig.preferred_backend = SAGE_GPU_BACKEND_INK;
        ig.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        ig.surface_width = st->ink_w;
        ig.surface_height = st->ink_h;
        ig.memory_budget_bytes = 1024ull * 1024ull * 1024ull;
        ig.job_pool = sage_app_jobs(app);
        st->ink_gpu = sage_gpu_device_create(&ig);
        st->ink_readback = static_cast<uint8_t*>(sage_calloc(NULL, (size_t)st->ink_w * st->ink_h * 4u, 1u));
        rcfg.width = st->ink_w;
        rcfg.height = st->ink_h;
        rcfg.use_swapchain = 0;
        st->r3d = sage_r3d_create(st->ink_gpu, &rcfg, NULL, NULL);
        if (!st->r3d) return SAGE_ERR_RENDER;
        sage_r3d_set_sky(st->r3d, st->sky);
        sage_renderer_set_shader(sage_app_renderer(app), bistro_ink_blit, st);
    }

    /* Load baked SAGEBST1 Bistro geometry & PBR textures via SageVfs */
    SageResult lr = load_bistro_scene(st, vfs);
    if (lr != SAGE_OK) return lr;

    apply_camera_preset(st, 0);

    /* Build single-draw-call GPU benchmark HUD */
    st->ui = sage_ui_create(NULL);
    const float bg[4]     = { 0.04f, 0.05f, 0.09f, 0.80f };
    const float border[4] = { 0.94f, 0.72f, 0.28f, 0.90f };
    const float gold[4]   = { 0.98f, 0.82f, 0.36f, 1.00f };
    const float white[4]  = { 0.95f, 0.97f, 1.00f, 1.00f };
    const float cyan[4]   = { 0.56f, 0.88f, 0.98f, 1.00f };
    const float dim[4]    = { 0.80f, 0.84f, 0.90f, 0.90f };

    SageGpuInfo gi = {};
    if (gpu) sage_gpu_device_info(gpu, &gi);
    char title_str[128];
    std::snprintf(title_str, sizeof(title_str), "SAGE BISTRO v5.2 BENCHMARK  [%s]",
                  gpu ? gi.device_name : "INK CPU");

    st->ui_panel = sage_ui_add_panel(st->ui, { 14.0f, 14.0f, 590.0f, 96.0f }, bg, border);
    st->ui_title = sage_ui_add_label(st->ui, 26.0f, 24.0f, 1.20f, title_str, gold);
    st->ui_perf  = sage_ui_add_label(st->ui, 26.0f, 46.0f, 1.05f, "WARMING UP...", white);
    st->ui_geo   = sage_ui_add_label(st->ui, 26.0f, 66.0f, 1.00f, "", cyan);
    st->ui_scene = sage_ui_add_label(st->ui, 26.0f, 86.0f, 1.00f, "", dim);
    st->ui_hint  = sage_ui_add_label(st->ui, 16.0f, 692.0f, 0.92f,
                                     "WASD/QE:FLY  ARROWS:LOOK  1-4:CAM  C:TOUR  N:TIME  R:RAIN  H:SHADOWS  T:TONEMAP  F1:HUD",
                                     dim);
    return SAGE_OK;
}

extern "C" void bistro_shutdown(SageApp* app, void* ud) {
    BistroState* st = static_cast<BistroState*>(ud);
    SageGpuDevice* gpu = sage_app_gpu(app);
    SageGpuInfo gi = {};
    if (gpu) sage_gpu_device_info(gpu, &gi);
    SageRender3DStats last_stats = {};
    if (st->r3d) sage_r3d_get_stats(st->r3d, &last_stats);

    if (st->frames_rendered > 0u) {
        double frames = (double)st->frames_rendered;
        double avg_ms = st->sample_count > 0u ? (st->sum_frame_ms / (double)st->sample_count) : 0.0;
        double avg_fps = avg_ms > 0.01 ? (1000.0 / avg_ms) : 0.0;
        float p50 = compute_percentile_ms(st->frame_ms_samples, st->sample_count, 0.50f);
        float p95 = compute_percentile_ms(st->frame_ms_samples, st->sample_count, 0.95f);
        float p99 = compute_percentile_ms(st->frame_ms_samples, st->sample_count, 0.99f);
        double avg_gpu = st->sum_gpu_ms / frames;
        double avg_tris = st->sum_tris_drawn / frames;
        double avg_draws = st->sum_draw_calls / frames;
        double mtris_per_sec = (avg_tris * avg_fps) / 1e6;
        double vram_mb = (double)last_stats.vram_used_bytes / (1024.0 * 1024.0);

        std::printf("\n=== SAGE Bistro v5.2 Benchmark Report ===\n");
        std::printf("  Scene:          %s (%u meshes, %u PBR textures, %u scene tris)\n",
                    st->scene_file, st->mesh_count, st->texture_count, st->header.total_triangles);
        std::printf("  Backend:        %s (%s)\n",
                    gpu ? sage_gpu_backend_name(gi.backend) : "Ink",
                    gpu ? gi.device_name : "CPU Software");
        std::printf("  Load Time:      %.1f ms (SageVfs + LZ4 + GPU upload)\n", st->load_ms);
        std::printf("  Frames:         %llu | Avg FPS: %.2f\n",
                    (unsigned long long)st->frames_rendered, avg_fps);
        std::printf("  Frame Time:     avg=%.2f ms | p50=%.2f ms | p95=%.2f ms | p99=%.2f ms\n",
                    avg_ms, p50, p95, p99);
        std::printf("  GPU Time:       avg=%.2f ms\n", avg_gpu);
        std::printf("  Throughput:     %.2fM tris/frame (shadow+PBR) | %.1f Mtris/sec | %.1f draw calls/frame\n",
                    avg_tris / 1e6, mtris_per_sec, avg_draws);
        std::printf("  VRAM Used:      %.1f MiB / %.0f MiB budget\n",
                    vram_mb, (double)last_stats.vram_budget_bytes / (1024.0 * 1024.0));
        std::printf("=========================================\n");
    }

    sage_ui_destroy(st->ui);
    sage_free(NULL, st->meshes);
    sage_free(NULL, st->textures);
    sage_r3d_destroy(st->r3d);
    sage_sky_destroy(st->sky);
    sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_asset_manager_destroy(st->assets);
}

} /* namespace */

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;
#ifdef SAGE_DEFAULT_PACK_DIR
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
#else
    const char* pack_dir = ".";
#endif
    const char* scene_file = "bistro_exterior.sagebistro";
    int32_t shadows_enabled = 1;
    int vsync_explicit = 0;

    app_cfg.width = 1280;
    app_cfg.height = 720;
    app_cfg.enable_physics = 0;
    app_cfg.enable_audio = 0;
    app_cfg.ecs.max_entities = 64u;
    app_cfg.gpu_memory_budget_bytes = 1024ull * 1024ull * 1024ull; /* 1 GiB desktop benchmark budget */

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) {
            app_cfg.vsync = SAGE_VSYNC_OFF;
            vsync_explicit = 1;
        } else if (std::strcmp(argv[i], "--vsync") == 0) {
            app_cfg.vsync = SAGE_VSYNC_ON;
            vsync_explicit = 1;
        } else if (std::strcmp(argv[i], "--interior") == 0) {
            scene_file = "bistro_interior.sagebistro";
        } else if (std::strncmp(argv[i], "--scene=", 8) == 0) {
            scene_file = argv[i] + 8;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) {
            pack_dir = argv[i] + 11;
        } else if (std::strncmp(argv[i], "--width=", 8) == 0) {
            app_cfg.width = std::atoi(argv[i] + 8);
        } else if (std::strncmp(argv[i], "--height=", 9) == 0) {
            app_cfg.height = std::atoi(argv[i] + 9);
        } else if (std::strncmp(argv[i], "--shadows=", 10) == 0) {
            shadows_enabled = std::atoi(argv[i] + 10) ? 1 : 0;
        } else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) {
            app_cfg.bench_seconds = std::atof(argv[i] + 16);
        } else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* v = argv[i] + 10;
            if (std::strcmp(v, "vulkan") == 0 || std::strcmp(v, "vk") == 0) requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            else if (std::strcmp(v, "gl") == 0 || std::strcmp(v, "gles") == 0) requested_gpu = SAGE_GPU_BACKEND_GL;
            else if (std::strcmp(v, "ink") == 0) requested_gpu = SAGE_GPU_BACKEND_INK;
            else if (std::strcmp(v, "auto") == 0) requested_gpu = SAGE_GPU_BACKEND_AUTO;
            else return 1;
        }
    }
    if (app_cfg.bench_seconds > 0.0 && !vsync_explicit) {
        app_cfg.vsync = SAGE_VSYNC_OFF; /* Uncapped FPS during automated benchmarks */
    }

    SageGpuBackend try_order[3];
    int try_count = 0;
    if (requested_gpu == SAGE_GPU_BACKEND_AUTO) {
        try_order[try_count++] = SAGE_GPU_BACKEND_VULKAN;
        try_order[try_count++] = SAGE_GPU_BACKEND_GL;
        try_order[try_count++] = SAGE_GPU_BACKEND_INK;
    } else {
        try_order[try_count++] = requested_gpu;
    }

    SageApp* app = NULL;
    char title_buf[128];
    for (int t = 0; t < try_count && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf), "SAGE · %s · Amazon Lumberyard Bistro v5.2 Benchmark",
                      sage_gpu_backend_name(cand));
        app_cfg.title = title_buf;
        SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
        sdl_cfg.title = app_cfg.title;
        sdl_cfg.width = app_cfg.width;
        sdl_cfg.height = app_cfg.height;
        sdl_cfg.vsync = app_cfg.vsync;
        if (cand == SAGE_GPU_BACKEND_VULKAN) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
            app_cfg.enable_gpu = 1;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else if (cand == SAGE_GPU_BACKEND_GL) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            app_cfg.enable_gpu = 1;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_GL;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_SWAPCHAIN;
        } else {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
            app_cfg.enable_gpu = 0;
            app_cfg.gpu_backend = SAGE_GPU_BACKEND_INK;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        }
        SagePlatform* plat = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!plat) continue;
        app = sage_app_create(plat, &app_cfg, NULL);
        if (!app) {
            sage_platform_destroy(plat);
            continue;
        }
    }
    if (!app) return 1;

    std::printf("Build: %s\n", sage_build_id_string());
    std::printf("Controls: WASD/QE fly, Arrows look, 1-4 presets, C tour, N time, R rain, H shadows, T tonemap, F1 HUD, Esc quit\n");

    BistroState state = {};
    state.pack_dir = pack_dir;
    state.scene_file = scene_file;
    state.bench_mode = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    state.shadows_enabled = shadows_enabled;

    const SageResult r = sage_app_run(app, bistro_init, bistro_frame, bistro_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
