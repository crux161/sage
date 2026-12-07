/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M17 Physically Based Material Calibration & BSSRDF Showcase (sage_material_demo).
 *
 * Pure SAGE public APIs (zero SDL, zero fopen, zero <iostream>, -fno-exceptions -fno-rtti):
 *   - Hero turntable (Thin-Eared Sculpted Bust + Shader-Ball Torus) AND 20-Preset Gallery
 *     showcasing all 20 built-in presets:
 *       * BRDF: clay, plaster, brushed aluminum (aniso), F82 gold/copper/chrome, car paint
 *         (clearcoat), velvet (Charlie sheen), soap bubble (Belcour-Barla iridescence),
 *         asphalt, cobblestone, oak wood
 *       * BTDF: clear glass, frosted glass, dispersive diamond, water (lazy half-res Kawase)
 *       * BSSRDF: human skin, wax, jade, marble, foliage (Two-Tier SSS!)
 *   - Runtime Two-Tier SSS switcher (S key / UI button):
 *       * Desktop Separable SSSS (Jimenez 2015 Christensen-Burley H+V + crisp additive spec)
 *       * Mobile On-Tile TBDR SSS (32x32 Pre-Integrated Burley LUT + shadow-thickness backlit)
 *   - Built-in White-Furnace Energy Conservation Test Mode (W key / UI button)
 *   - Live sage_ui inspector panel (roughness, metallic, SSS weight/radius, transmission,
 *     wetness, backlit rim light, ACES AP1 vs AgX tonemap)
 *
 * Controls:
 *   [ / ] or Left/Right : Previous / Next Material Preset (all 20 presets)
 *   G                   : Toggle Hero Turntable <-> 20-Preset Gallery Grid
 *   M                   : Cycle Hero Mesh (Thin-Eared Bust / Shader-Ball Torus / Sphere)
 *   S                   : Toggle SSS Tier (Desktop Separable SSSS <-> Mobile On-Tile SSS)
 *   W                   : Toggle White-Furnace Calibration Mode (uniform white dome)
 *   B                   : Toggle Backlit Rim Sun (highlights warm ear/rim BSSRDF bleed!)
 *   1/2, 3/4, 5/6, 7/8  : Adjust Roughness, Metallic, SSS Weight, Transmission
 *   R / N / T / F1      : Toggle Wetness / Time-of-Day / ACES-AgX / HUD
 *   WASD / Arrows / Esc : Orbit camera / Quit
 */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_material.h"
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

struct MaterialDemoState {
    const char* pack_dir;
    int bench_mode;

    SagePlatform* platform;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageMaterialLib* mat_lib;
    SageUiContext* ui;
    SageShaderAssetView sh_ui_vs, sh_ui_fs;
    int ui_gpu_inited;
    int show_hud;

    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;

    /* Loaded assets */
    SageIblAssetView studio_ibl;
    SageTextureAssetView bsdf_lut;
    SageTextureAssetView sss_lut;
    uint16_t* white_furnace_env; /* 32x16 uniform white (1,1,1) RGBA16F dome */

    /* Meshes */
    SageMesh3D m_bust;
    SageMesh3D m_torus;
    SageMesh3D m_sphere;
    SageMesh3D m_plinth;
    SageMesh3D m_backdrop;

    /* Material handles */
    SageMaterialHandle preset_handles[SAGE_MAT_PRESET_COUNT];
    SageMaterialHandle h_hero_live;
    SageMaterialHandle h_plinth;
    SageMaterialHandle h_backdrop;
    SageMaterialDesc hero_desc;
    int active_preset;

    /* Interactive showcase modes */
    int gallery_mode;      /* 0 = Hero Turntable, 1 = 20-Preset Grid */
    int hero_mesh_mode;    /* 0 = Thin-Eared Bust, 1 = Shader-Ball Torus, 2 = Calibration Sphere */
    int white_furnace;     /* 1 = Uniform white dome + albedo=1 energy conservation test */
    int backlit_mode;      /* 1 = Sun behind bust for warm ear/edge BSSRDF translucency */
    int sss_tier_toggle;   /* 0 = Desktop Separable SSSS, 1 = Mobile On-Tile SSS */
    int time_mode;         /* 0 = Studio Day, 1 = Golden Hour, 2 = Twilight */
    float wetness;
    SageTonemapMode tonemap;

    float cam_yaw;
    float cam_pitch;
    float cam_dist;
    float spin_angle;
    int prev_keys[24];

    /* sage_ui widgets */
    SageUiId ui_panel;
    SageUiId ui_title;
    SageUiId ui_preset_lbl;
    SageUiId ui_perf_lbl;
    SageUiId ui_mode_lbl;
    SageUiId ui_rough_lbl, ui_rough_bar;
    SageUiId ui_metal_lbl, ui_metal_bar;
    SageUiId ui_sss_lbl, ui_sss_bar;
    SageUiId ui_trans_lbl, ui_trans_bar;
    SageUiId ui_btn_prev, ui_btn_next;
    SageUiId ui_btn_tier, ui_btn_furnace, ui_btn_gallery, ui_btn_backlit;
    SageUiId ui_hint;

    /* Perf counters */
    uint64_t frames_rendered;
    double sum_frame_ms;
    double hud_accum_s;
    double hud_fps;
    double hud_frame_ms;
};

/* =========================================================================
 * Procedural Calibration Geometry: Thin-Eared Bust + Shader-Ball Torus
 * =========================================================================*/
static void v3_norm(float v[3]) {
    float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-6f) { float inv = 1.0f / l; v[0] *= inv; v[1] *= inv; v[2] *= inv; }
}

static void bust_displace(float nx, float ny, float nz, float out_p[3]) {
    /* Smooth organic head + thin protruding ears + nose bridge + brow ridge (Suzanne-inspired) */
    float r = 0.62f;
    /* Elongate skull slightly along Y and taper jaw */
    float sx = 0.90f - 0.14f * (ny < 0.0f ? -ny : 0.0f);
    float sy = 1.08f;
    float sz = 0.94f;
    float px = nx * r * sx;
    float py = ny * r * sy;
    float pz = nz * r * sz;

    /* Protruding thin ears at (+/-0.92, +0.06, -0.05) — ideal for backlit BSSRDF ear glow! */
    float ear_side = std::fabs(nx) - 0.80f;
    if (ear_side > 0.0f) {
        float ey = (ny - 0.06f) / 0.34f;
        float ez = (nz + 0.04f) / 0.22f;
        float d2 = ey * ey + ez * ez;
        if (d2 < 1.0f) {
            float lobe = (1.0f - d2);
            lobe = lobe * lobe * (ear_side / 0.20f);
            px += (nx >= 0.0f ? 1.0f : -1.0f) * lobe * 0.28f;
            pz -= lobe * 0.05f;
        }
    }
    /* Nose bridge (+Z) */
    if (nz > 0.55f) {
        float nx_d = nx / 0.16f;
        float ny_d = (ny + 0.04f) / 0.24f;
        float d2 = nx_d * nx_d + ny_d * ny_d;
        if (d2 < 1.0f) {
            float nose = (1.0f - d2) * (1.0f - d2) * ((nz - 0.55f) / 0.45f);
            pz += nose * 0.20f;
            py -= nose * 0.04f;
        }
    }
    /* Subtle brow ridge & eye sockets for SSSS shadow-terminator bleed */
    if (nz > 0.40f) {
        float brow_y = (ny - 0.24f) / 0.14f;
        float brow_x = nx / 0.48f;
        float bd2 = brow_x * brow_x + brow_y * brow_y;
        if (bd2 < 1.0f) pz += (1.0f - bd2) * 0.07f;

        float eye_x = (std::fabs(nx) - 0.22f) / 0.14f;
        float eye_y = (ny - 0.08f) / 0.12f;
        float ed2 = eye_x * eye_x + eye_y * eye_y;
        if (ed2 < 1.0f) pz -= (1.0f - ed2) * 0.06f;
    }
    out_p[0] = px;
    out_p[1] = py;
    out_p[2] = pz;
}

static SageResult create_sculpted_bust_mesh(SageRender3D* r3d, SageMesh3D* out_mesh) {
    const uint32_t stacks = 44u;
    const uint32_t slices = 64u;
    const uint32_t vcount = (stacks + 1u) * (slices + 1u);
    const uint32_t icount = stacks * slices * 6u;
    SageMeshVertex* verts = static_cast<SageMeshVertex*>(sage_alloc(NULL, (size_t)vcount * sizeof(SageMeshVertex)));
    uint32_t* idx = static_cast<uint32_t*>(sage_alloc(NULL, (size_t)icount * sizeof(uint32_t)));
    if (!verts || !idx) {
        sage_free(NULL, verts);
        sage_free(NULL, idx);
        return SAGE_ERR_NOMEM;
    }
    std::memset(verts, 0, (size_t)vcount * sizeof(SageMeshVertex));

    float mn[3] = { 1e9f, 1e9f, 1e9f }, mx[3] = { -1e9f, -1e9f, -1e9f };
    uint32_t vi = 0u;
    for (uint32_t r = 0u; r <= stacks; ++r) {
        float v = (float)r / (float)stacks;
        float phi = v * kPi;
        float sp = std::sin(phi), cp = std::cos(phi);
        for (uint32_t s = 0u; s <= slices; ++s) {
            float u = (float)s / (float)slices;
            float theta = u * 2.0f * kPi;
            float nx = sp * std::cos(theta);
            float ny = cp;
            float nz = sp * std::sin(theta);
            float p[3];
            bust_displace(nx, ny, nz, p);
            verts[vi].position[0] = p[0];
            verts[vi].position[1] = p[1];
            verts[vi].position[2] = p[2];
            verts[vi].uv[0] = u;
            verts[vi].uv[1] = v;
            for (int c = 0; c < 3; ++c) {
                if (p[c] < mn[c]) mn[c] = p[c];
                if (p[c] > mx[c]) mx[c] = p[c];
            }
            vi++;
        }
    }
    uint32_t ii = 0u;
    for (uint32_t r = 0u; r < stacks; ++r) {
        for (uint32_t s = 0u; s < slices; ++s) {
            uint32_t a = r * (slices + 1u) + s;
            uint32_t b = a + slices + 1u;
            idx[ii++] = a; idx[ii++] = b; idx[ii++] = a + 1u;
            idx[ii++] = a + 1u; idx[ii++] = b; idx[ii++] = b + 1u;
        }
    }
    /* Accumulate smooth area-weighted vertex normals */
    for (uint32_t t = 0u; t < icount; t += 3u) {
        SageMeshVertex& v0 = verts[idx[t + 0u]];
        SageMeshVertex& v1 = verts[idx[t + 1u]];
        SageMeshVertex& v2 = verts[idx[t + 2u]];
        float e1[3] = { v1.position[0] - v0.position[0], v1.position[1] - v0.position[1], v1.position[2] - v0.position[2] };
        float e2[3] = { v2.position[0] - v0.position[0], v2.position[1] - v0.position[1], v2.position[2] - v0.position[2] };
        float fn[3] = {
            e1[1] * e2[2] - e1[2] * e2[1],
            e1[2] * e2[0] - e1[0] * e2[2],
            e1[0] * e2[1] - e1[1] * e2[0]
        };
        for (int c = 0; c < 3; ++c) {
            v0.normal[c] += fn[c];
            v1.normal[c] += fn[c];
            v2.normal[c] += fn[c];
        }
    }
    for (uint32_t i = 0u; i < vcount; ++i) {
        v3_norm(verts[i].normal);
    }

    SageMeshAssetView mv = {};
    mv.vertices = verts;
    mv.vertex_count = vcount;
    mv.indices = idx;
    mv.index_count = icount;
    std::memcpy(mv.aabb_min, mn, sizeof(mn));
    std::memcpy(mv.aabb_max, mx, sizeof(mx));
    SageResult res = sage_r3d_mesh_create_from_view(r3d, &mv, out_mesh);
    sage_free(NULL, verts);
    sage_free(NULL, idx);
    return res;
}

static SageResult create_shader_ball_torus_mesh(SageRender3D* r3d, SageMesh3D* out_mesh) {
    const uint32_t seg_u = 64u;
    const uint32_t seg_v = 32u;
    const uint32_t vcount = (seg_u + 1u) * (seg_v + 1u);
    const uint32_t icount = seg_u * seg_v * 6u;
    const float R = 0.56f;
    const float r_tube = 0.24f;
    SageMeshVertex* verts = static_cast<SageMeshVertex*>(sage_alloc(NULL, (size_t)vcount * sizeof(SageMeshVertex)));
    uint32_t* idx = static_cast<uint32_t*>(sage_alloc(NULL, (size_t)icount * sizeof(uint32_t)));
    if (!verts || !idx) {
        sage_free(NULL, verts);
        sage_free(NULL, idx);
        return SAGE_ERR_NOMEM;
    }
    float mn[3] = { -(R + r_tube), -r_tube, -(R + r_tube) };
    float mx[3] = {  (R + r_tube),  r_tube,  (R + r_tube) };
    uint32_t vi = 0u;
    for (uint32_t iu = 0u; iu <= seg_u; ++iu) {
        float fu = (float)iu / (float)seg_u;
        float a = fu * 2.0f * kPi;
        float ca = std::cos(a), sa = std::sin(a);
        for (uint32_t iv = 0u; iv <= seg_v; ++iv) {
            float fv = (float)iv / (float)seg_v;
            float b = fv * 2.0f * kPi;
            float cb = std::cos(b), sb = std::sin(b);
            float rr = R + r_tube * cb;
            verts[vi].position[0] = rr * ca;
            verts[vi].position[1] = r_tube * sb;
            verts[vi].position[2] = rr * sa;
            verts[vi].normal[0] = cb * ca;
            verts[vi].normal[1] = sb;
            verts[vi].normal[2] = cb * sa;
            verts[vi].uv[0] = fu * 4.0f;
            verts[vi].uv[1] = fv * 2.0f;
            vi++;
        }
    }
    uint32_t ii = 0u;
    for (uint32_t iu = 0u; iu < seg_u; ++iu) {
        for (uint32_t iv = 0u; iv < seg_v; ++iv) {
            uint32_t a = iu * (seg_v + 1u) + iv;
            uint32_t b = a + seg_v + 1u;
            idx[ii++] = a; idx[ii++] = b; idx[ii++] = a + 1u;
            idx[ii++] = a + 1u; idx[ii++] = b; idx[ii++] = b + 1u;
        }
    }
    SageMeshAssetView mv = {};
    mv.vertices = verts;
    mv.vertex_count = vcount;
    mv.indices = idx;
    mv.index_count = icount;
    std::memcpy(mv.aabb_min, mn, sizeof(mn));
    std::memcpy(mv.aabb_max, mx, sizeof(mx));
    SageResult res = sage_r3d_mesh_create_from_view(r3d, &mv, out_mesh);
    sage_free(NULL, verts);
    sage_free(NULL, idx);
    return res;
}

static void select_preset(MaterialDemoState* st, int idx) {
    int n = (int)SAGE_MAT_PRESET_COUNT;
    st->active_preset = ((idx % n) + n) % n;
    st->hero_desc = sage_material_preset(static_cast<SageMaterialPreset>(st->active_preset));
    std::snprintf(st->hero_desc.name, sizeof(st->hero_desc.name), "m17_hero_live");
    if (st->mat_lib && st->h_hero_live != SAGE_MATERIAL_INVALID_HANDLE) {
        (void)sage_material_lib_update(st->mat_lib, st->h_hero_live, &st->hero_desc);
    }
}

static void apply_white_furnace_env(MaterialDemoState* st) {
    if (!st->r3d) return;
    if (st->white_furnace) {
        if (st->white_furnace_env) {
            (void)sage_r3d_set_env_map_rgba16f(st->r3d, st->white_furnace_env, 32u, 16u, 1.0f);
        }
        const float w_sky[3] = { 1.0f, 1.0f, 1.0f };
        sage_r3d_set_sky_colors(st->r3d, w_sky, w_sky, w_sky);
        sage_r3d_set_sky(st->r3d, NULL);
        /* Set calibration hero albedo = (1,1,1) to test Kulla-Conty white-furnace conservation */
        SageMaterialDesc wf = st->hero_desc;
        wf.base_color[0] = 1.0f; wf.base_color[1] = 1.0f; wf.base_color[2] = 1.0f;
        wf.base_weight = 1.0f;
        wf.ao = 1.0f;
        wf.emissive_strength = 0.0f;
        (void)sage_material_lib_update(st->mat_lib, st->h_hero_live, &wf);
    } else {
        (void)sage_r3d_set_ibl(st->r3d, &st->studio_ibl, 1.05f);
        sage_r3d_set_sky(st->r3d, st->sky);
        (void)sage_material_lib_update(st->mat_lib, st->h_hero_live, &st->hero_desc);
    }
}

static void apply_time_of_day(MaterialDemoState* st) {
    static const float kHours[3] = { 14.2f, 17.85f, 20.6f };
    if (st->sky) {
        sage_sky_set_time_of_day(st->sky, kHours[st->time_mode % 3]);
        sage_sky_update(st->sky, 0.016f);
    }
}

static void submit_material_scene(MaterialDemoState* st) {
    SageCamera3D cam = sage_r3d_camera_default();
    cam.target[0] = 0.0f; cam.target[1] = 0.85f; cam.target[2] = 0.0f;
    cam.position[0] = cam.target[0] + st->cam_dist * std::cos(st->cam_pitch) * std::sin(st->cam_yaw);
    cam.position[1] = cam.target[1] + st->cam_dist * std::sin(st->cam_pitch);
    cam.position[2] = cam.target[2] + st->cam_dist * std::cos(st->cam_pitch) * std::cos(st->cam_yaw);
    cam.fov_y_degrees = 42.0f;

    SageSunLight3D sun = sage_r3d_sun_default();
    if (st->white_furnace) {
        sun.intensity = 0.0f;
        sun.cast_shadows = 0;
    } else if (st->backlit_mode) {
        sun.direction[0] = 0.25f;
        sun.direction[1] = -0.32f;
        sun.direction[2] = 0.91f;
        sun.color[0] = 1.0f; sun.color[1] = 0.93f; sun.color[2] = 0.82f;
        sun.intensity = 3.8f;
        sun.shadow_extent = 6.0f;
        sun.cast_shadows = 1;
    } else {
        sun.direction[0] = -0.52f;
        sun.direction[1] = -0.68f;
        sun.direction[2] = -0.51f;
        sun.intensity = 3.1f;
        sun.shadow_extent = 8.0f;
        sun.cast_shadows = 1;
    }

    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = st->tonemap;
    post.exposure = st->white_furnace ? 1.0f : 1.08f;
    post.bloom_strength = st->white_furnace ? 0.0f : 0.20f;
    post.vignette = st->white_furnace ? 0.0f : 0.14f;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    if (!st->white_furnace) {
        SagePointLight3D key = {};
        key.position[0] = -2.2f; key.position[1] = 2.4f; key.position[2] = 2.6f;
        key.color[0] = 1.0f; key.color[1] = 0.96f; key.color[2] = 0.90f;
        key.intensity = 4.2f; key.radius = 12.0f;
        (void)sage_r3d_add_point_light(st->r3d, &key);

        SageTransform ptf = {};
        ptf.scale[0] = ptf.scale[1] = ptf.scale[2] = 1.0f;
        ptf.rotation_xyzw[3] = 1.0f;
        (void)sage_r3d_submit_mesh_mat(st->r3d, st->m_plinth, &ptf, st->h_plinth, 0);

        for (int c = -2; c <= 2; ++c) {
            SageTransform btf = {};
            btf.position_m[0] = (float)c * 1.65f;
            btf.position_m[1] = 1.1f;
            btf.position_m[2] = -3.6f;
            btf.scale[0] = btf.scale[1] = btf.scale[2] = 1.0f;
            btf.rotation_xyzw[3] = 1.0f;
            (void)sage_r3d_submit_mesh_mat(st->r3d, st->m_backdrop, &btf, st->h_backdrop, 0);
        }
    }

    auto make_tf_local = [](float x, float y, float z, float yaw, float s) {
        SageTransform tf = {};
        tf.position_m[0] = x; tf.position_m[1] = y; tf.position_m[2] = z;
        tf.scale[0] = s; tf.scale[1] = s; tf.scale[2] = s;
        float hy = yaw * 0.5f;
        tf.rotation_xyzw[1] = std::sin(hy);
        tf.rotation_xyzw[3] = std::cos(hy);
        return tf;
    };

    if (st->gallery_mode) {
        for (int p = 0; p < (int)SAGE_MAT_PRESET_COUNT; ++p) {
            int col = p % 5;
            int row = p / 5;
            float gx = ((float)col - 2.0f) * 1.45f;
            float gy = 0.65f + (float)(3 - row) * 1.25f;
            float gz = -0.35f * std::fabs((float)col - 2.0f);
            SageMesh3D m = (p >= (int)SAGE_MAT_PRESET_HUMAN_SKIN && p <= (int)SAGE_MAT_PRESET_JADE)
                               ? st->m_bust
                               : ((p == (int)SAGE_MAT_PRESET_BRUSHED_ALUMINUM || p == (int)SAGE_MAT_PRESET_CAR_PAINT)
                                      ? st->m_torus : st->m_sphere);
            SageTransform gtf = make_tf_local(gx, gy, gz, st->spin_angle * 0.6f, 0.62f);
            (void)sage_r3d_submit_mesh_mat(st->r3d, m, &gtf, st->preset_handles[p], 1);
        }
    } else {
        SageMesh3D hero_m = (st->hero_mesh_mode == 0) ? st->m_bust
                                                      : (st->hero_mesh_mode == 1 ? st->m_torus : st->m_sphere);
        SageTransform htf = make_tf_local(0.0f, 0.92f, 0.0f, st->spin_angle, 1.05f);
        (void)sage_r3d_submit_mesh_mat(st->r3d, hero_m, &htf, st->h_hero_live, 1);
    }
}

extern "C" SageResult demo_gpu_render(SageApp*, SageGpuDevice*, int32_t w, int32_t h, float, void* ud) {
    MaterialDemoState* st = static_cast<MaterialDemoState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_material_scene(st);
    SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) st->frames_rendered++;
    return r;
}

extern "C" void demo_ink_blit(float out_rgba[4], float fx, float fy,
                              float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const MaterialDemoState* st = static_cast<const MaterialDemoState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.25f; out_rgba[1] = 0.30f; out_rgba[2] = 0.38f; out_rgba[3] = 1.0f;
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

extern "C" SageResult demo_overlay_cb(SageGpuDevice* gpu,
                                      SageGpuRenderPass pass,
                                      int32_t width,
                                      int32_t height,
                                      void* ud) {
    MaterialDemoState* st = static_cast<MaterialDemoState*>(ud);
    if (!st || !st->ui || !st->show_hud) return SAGE_OK;
    if (!st->ui_gpu_inited) {
        if (sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK) {
            st->ui_gpu_inited = 1;
        }
    }
    if (st->ui_gpu_inited) {
        return sage_ui_render_gpu(st->ui, gpu, width, height);
    }
    return SAGE_OK;
}

static bool key_just_pressed(MaterialDemoState* st, int slot, int down) {
    bool trig = (down != 0 && st->prev_keys[slot] == 0);
    st->prev_keys[slot] = down ? 1 : 0;
    return trig;
}

extern "C" SageResult demo_init(SageApp* app, void* ud) {
    MaterialDemoState* st = static_cast<MaterialDemoState*>(ud);
    SageGpuDevice* gpu = sage_app_gpu(app);
    st->platform = sage_app_platform(app);
    st->show_hud = 1;
    st->tonemap = SAGE_TONEMAP_ACES;
    st->cam_yaw = 0.25f;
    st->cam_pitch = 0.14f;
    st->cam_dist = 3.2f;
    st->backlit_mode = 1; /* Start with backlit rim light so Human Skin ear glow shines immediately! */

    /* Mount demo.sagepack via SageVfs */
    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);
    SageAssetManagerConfig ac = sage_asset_manager_config_default();
    ac.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&ac, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    /* Load all M16+M17 S2L shaders, SAGEIBL1, BSDF LUT & Pre-Integrated SSS LUT */
    SageRender3DShaders sh = {};
    struct ShMap { const char* name; SageShaderAssetView* dst; } maps[] = {
        { "shaders/r3d_shadow.vert",       &sh.shadow_vs },
        { "shaders/r3d_shadow.frag",       &sh.shadow_fs },
        { "shaders/r3d_depth.vert",        &sh.depth_vs },
        { "shaders/r3d_pbr.vert",          &sh.pbr_vs },
        { "shaders/r3d_pbr.frag",          &sh.pbr_fs },
        { "shaders/r3d_pbr_cutout.frag",   &sh.pbr_cutout_fs },
        { "shaders/r3d_pbr_trans.frag",    &sh.pbr_trans_fs },
        { "shaders/r3d_pbr_sss_diff.frag", &sh.pbr_sss_diff_fs },
        { "shaders/r3d_pbr_sss_spec.frag", &sh.pbr_sss_spec_fs },
        { "shaders/r3d_ssss.frag",         &sh.ssss_fs },
        { "shaders/r3d_blur.vert",         &sh.blur_vs },
        { "shaders/r3d_blur.frag",         &sh.blur_fs },
        { "shaders/r3d_debug.vert",        &sh.debug_vs },
        { "shaders/r3d_debug.frag",        &sh.debug_fs },
        { "shaders/r3d_post.vert",         &sh.post_vs },
        { "shaders/r3d_post.frag",         &sh.post_fs },
        { "shaders/sky_vol.vert",          &sh.sky_vol_vs },
        { "shaders/sky_vol.frag",          &sh.sky_vol_fs },
        { "shaders/sky_comp.vert",         &sh.sky_comp_vs },
        { "shaders/sky_comp.frag",         &sh.sky_comp_fs },
        { "shaders/ui.vert",               &st->sh_ui_vs },
        { "shaders/ui.frag",               &st->sh_ui_fs }
    };
    for (size_t i = 0u; i < sizeof(maps) / sizeof(maps[0]); ++i) {
        SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
        if (sage_asset_load(st->assets, maps[i].name, SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, maps[i].dst) != SAGE_OK) {
            std::fprintf(stderr, "sage_material_demo: failed to load %s\n", maps[i].name);
            return SAGE_ERR_NOT_FOUND;
        }
    }

    SageAssetHandle h_ibl = SAGE_ASSET_INVALID_HANDLE;
    SageAssetHandle h_bsdf = SAGE_ASSET_INVALID_HANDLE;
    SageAssetHandle h_sss = SAGE_ASSET_INVALID_HANDLE;
    if (sage_asset_load(st->assets, "ibl/studio", SAGE_ASSET_IBL, &h_ibl) != SAGE_OK ||
        sage_asset_get_ibl(st->assets, h_ibl, &st->studio_ibl) != SAGE_OK ||
        sage_asset_load(st->assets, "luts/bsdf_ggx_sheen", SAGE_ASSET_TEXTURE, &h_bsdf) != SAGE_OK ||
        sage_asset_get_texture(st->assets, h_bsdf, &st->bsdf_lut) != SAGE_OK ||
        sage_asset_load(st->assets, "luts/bssrdf_preintegrated", SAGE_ASSET_TEXTURE, &h_sss) != SAGE_OK ||
        sage_asset_get_texture(st->assets, h_sss, &st->sss_lut) != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    /* Ink fallback GPU device when running with --backend=ink */
    int32_t w = 1280, h = 720;
    sage_platform_output_size(st->platform, &w, &h, NULL);
    if (!gpu) {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gcfg.surface_width = w;
        gcfg.surface_height = h;
        st->ink_gpu = sage_gpu_device_create(&gcfg);
        gpu = st->ink_gpu;
        st->ink_w = w; st->ink_h = h;
        st->ink_readback = static_cast<uint8_t*>(sage_alloc(NULL, (size_t)w * (size_t)h * 4u));
    }

    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = w;
    rcfg.height = h;
    rcfg.shadow_map_size = 1024;
    rcfg.use_swapchain = (st->ink_gpu == NULL) ? 1 : 0;
    st->r3d = sage_r3d_create(gpu, &rcfg, &sh, NULL);
    if (!st->r3d) return SAGE_ERR_RENDER;

    SageSkyConfig scfg = sage_sky_config_default();
    st->sky = sage_sky_create(&scfg, NULL);
    apply_time_of_day(st);
    sage_r3d_set_sky(st->r3d, st->sky);
    (void)sage_r3d_set_ibl(st->r3d, &st->studio_ibl, 1.05f);
    (void)sage_r3d_set_bsdf_lut(st->r3d, &st->bsdf_lut);
    (void)sage_r3d_set_sss_lut(st->r3d, &st->sss_lut);
    sage_r3d_set_sss_tier(st->r3d, SAGE_SSS_TIER_DESKTOP_SEPARABLE);

    /* Bake uniform white (1,1,1) RGBA16F dome for White-Furnace test mode */
    st->white_furnace_env = static_cast<uint16_t*>(sage_alloc(NULL, 32u * 16u * 4u * sizeof(uint16_t)));
    if (st->white_furnace_env) {
        const uint16_t one_f16 = sage_f32_to_f16(1.0f);
        for (uint32_t i = 0u; i < 32u * 16u * 4u; ++i) st->white_furnace_env[i] = one_f16;
    }

    /* Create calibration geometry */
    if (create_sculpted_bust_mesh(st->r3d, &st->m_bust) != SAGE_OK ||
        create_shader_ball_torus_mesh(st->r3d, &st->m_torus) != SAGE_OK ||
        sage_r3d_mesh_create_sphere(st->r3d, 0.72f, 28u, 44u, &st->m_sphere) != SAGE_OK ||
        sage_r3d_mesh_create_plane(st->r3d, 18.0f, 18.0f, &st->m_plinth) != SAGE_OK ||
        sage_r3d_mesh_create_box(st->r3d, 0.9f, 2.2f, 0.25f, &st->m_backdrop) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }

    /* Populate unified M14/M15 Material Library with all 20 presets + live editable hero */
    SageMaterialLibConfig lcfg = sage_material_lib_config_default();
    lcfg.preload_presets = 1;
    st->mat_lib = sage_material_lib_create(&lcfg, NULL);
    if (!st->mat_lib) return SAGE_ERR_NOMEM;
    for (int p = 0; p < (int)SAGE_MAT_PRESET_COUNT; ++p) {
        st->preset_handles[p] = sage_material_lib_find(
            st->mat_lib, sage_material_preset_name(static_cast<SageMaterialPreset>(p)));
    }
    st->hero_desc = sage_material_preset(SAGE_MAT_PRESET_HUMAN_SKIN);
    std::snprintf(st->hero_desc.name, sizeof(st->hero_desc.name), "m17_hero_live");
    (void)sage_material_lib_add(st->mat_lib, &st->hero_desc, &st->h_hero_live);
    st->active_preset = (int)SAGE_MAT_PRESET_HUMAN_SKIN;

    SageMaterialDesc plinth = sage_material_preset(SAGE_MAT_PRESET_COBBLESTONE);
    std::snprintf(plinth.name, sizeof(plinth.name), "m17_studio_plinth");
    plinth.base_color[0] = 0.22f; plinth.base_color[1] = 0.23f; plinth.base_color[2] = 0.25f;
    plinth.roughness = 0.42f;
    (void)sage_material_lib_add(st->mat_lib, &plinth, &st->h_plinth);

    SageMaterialDesc pillar = sage_material_desc_default();
    std::snprintf(pillar.name, sizeof(pillar.name), "m17_refract_pillar");
    pillar.base_color[0] = 0.14f; pillar.base_color[1] = 0.56f; pillar.base_color[2] = 0.88f;
    pillar.emissive_color[0] = 0.12f; pillar.emissive_color[1] = 0.48f; pillar.emissive_color[2] = 0.82f;
    pillar.emissive_strength = 1.1f;
    (void)sage_material_lib_add(st->mat_lib, &pillar, &st->h_backdrop);

    sage_r3d_set_material_lib(st->r3d, st->mat_lib);

    /* Build sage_ui Live Material Inspector Panel */
    st->ui = sage_ui_create(NULL);
    if (st->ui) {
        const float bg[4]     = { 0.05f, 0.06f, 0.09f, 0.80f };
        const float border[4] = { 0.30f, 0.55f, 0.85f, 0.85f };
        const float white[4]  = { 0.96f, 0.97f, 0.99f, 1.00f };
        const float cyan[4]   = { 0.52f, 0.86f, 1.00f, 1.00f };
        const float gold[4]   = { 1.00f, 0.85f, 0.42f, 1.00f };
        const float bar_bg[4] = { 0.14f, 0.16f, 0.20f, 0.90f };
        const float btn_bg[4] = { 0.16f, 0.22f, 0.32f, 0.92f };
        const float btn_hv[4] = { 0.28f, 0.42f, 0.62f, 0.96f };

        st->ui_panel      = sage_ui_add_panel(st->ui, { 16.0f, 16.0f, 380.0f, 332.0f }, bg, border);
        st->ui_title      = sage_ui_add_label(st->ui, 28.0f, 26.0f, 1.5f, "SAGE M17 MATERIAL LAB", cyan);
        st->ui_preset_lbl = sage_ui_add_label(st->ui, 28.0f, 52.0f, 1.25f, "PRESET: human_skin", gold);
        st->ui_perf_lbl   = sage_ui_add_label(st->ui, 28.0f, 74.0f, 1.15f, "FPS: --  VRAM: --", white);
        st->ui_mode_lbl   = sage_ui_add_label(st->ui, 28.0f, 94.0f, 1.15f, "SSS: DESKTOP SEPARABLE", cyan);

        st->ui_rough_lbl = sage_ui_add_label(st->ui, 28.0f, 120.0f, 1.05f, "ROUGHNESS [1/2]", white);
        st->ui_rough_bar = sage_ui_add_progress_bar(st->ui, { 188.0f, 120.0f, 192.0f, 14.0f }, 0.4f, bar_bg, cyan);
        st->ui_metal_lbl = sage_ui_add_label(st->ui, 28.0f, 142.0f, 1.05f, "METALLIC  [3/4]", white);
        st->ui_metal_bar = sage_ui_add_progress_bar(st->ui, { 188.0f, 142.0f, 192.0f, 14.0f }, 0.0f, bar_bg, gold);
        const float sss_col[4]   = { 1.0f, 0.45f, 0.35f, 1.0f };
        const float trans_col[4] = { 0.45f, 0.95f, 0.85f, 1.0f };
        st->ui_sss_lbl   = sage_ui_add_label(st->ui, 28.0f, 164.0f, 1.05f, "SSS WGHT  [5/6]", white);
        st->ui_sss_bar   = sage_ui_add_progress_bar(st->ui, { 188.0f, 164.0f, 192.0f, 14.0f }, 0.8f, bar_bg, sss_col);
        st->ui_trans_lbl = sage_ui_add_label(st->ui, 28.0f, 186.0f, 1.05f, "TRANSMIT  [7/8]", white);
        st->ui_trans_bar = sage_ui_add_progress_bar(st->ui, { 188.0f, 186.0f, 192.0f, 14.0f }, 0.0f, bar_bg, trans_col);

        st->ui_btn_prev    = sage_ui_add_button(st->ui, { 28.0f,  214.0f, 170.0f, 28.0f }, "< PREV PRESET", btn_bg, btn_hv);
        st->ui_btn_next    = sage_ui_add_button(st->ui, { 210.0f, 214.0f, 170.0f, 28.0f }, "NEXT PRESET >", btn_bg, btn_hv);
        st->ui_btn_tier    = sage_ui_add_button(st->ui, { 28.0f,  250.0f, 170.0f, 28.0f }, "TOGGLE SSS TIER", btn_bg, btn_hv);
        st->ui_btn_furnace = sage_ui_add_button(st->ui, { 210.0f, 250.0f, 170.0f, 28.0f }, "WHITE FURNACE", btn_bg, btn_hv);
        st->ui_btn_gallery = sage_ui_add_button(st->ui, { 28.0f,  286.0f, 170.0f, 28.0f }, "20-PRESET GRID", btn_bg, btn_hv);
        st->ui_btn_backlit = sage_ui_add_button(st->ui, { 210.0f, 286.0f, 170.0f, 28.0f }, "BACKLIT RIM", btn_bg, btn_hv);
        st->ui_hint        = sage_ui_add_label(st->ui, 28.0f, 322.0f, 0.95f, "M:Mesh G:Grid S:SSS W:Furnace T:ACES/AgX", white);
    }

    sage_r3d_set_overlay_callback(st->r3d, demo_overlay_cb, st);
    if (sage_app_gpu(app)) {
        sage_app_set_gpu_render(app, demo_gpu_render, st);
    } else if (sage_app_renderer(app)) {
        sage_renderer_set_shader(sage_app_renderer(app), demo_ink_blit, st);
    }
    return SAGE_OK;
}

extern "C" void demo_frame(SageApp* app, float dt, void* ud) {
    MaterialDemoState* st = static_cast<MaterialDemoState*>(ud);
    const SageInput* in = sage_app_input(app);
    float fdt = (dt > 0.0f && dt <= 0.25f) ? dt : 0.016f;

    int32_t w = 1280, h = 720;
    sage_platform_output_size(st->platform, &w, &h, NULL);

    if (st->ui && in) sage_ui_update(st->ui, in, w, h, fdt);

    if (in) {
        if (key_just_pressed(st, 0, sage_input_key_down(in, SAGE_KEY_LEFT)) ||
            (st->ui && sage_ui_button_clicked(st->ui, st->ui_btn_prev))) {
            select_preset(st, st->active_preset - 1);
            if (st->white_furnace) apply_white_furnace_env(st);
        }
        if (key_just_pressed(st, 1, sage_input_key_down(in, SAGE_KEY_RIGHT)) ||
            (st->ui && sage_ui_button_clicked(st->ui, st->ui_btn_next))) {
            select_preset(st, st->active_preset + 1);
            if (st->white_furnace) apply_white_furnace_env(st);
        }
        if (key_just_pressed(st, 2, sage_input_key_down(in, SAGE_KEY_G)) ||
            (st->ui && sage_ui_button_clicked(st->ui, st->ui_btn_gallery))) {
            st->gallery_mode = !st->gallery_mode;
            st->cam_dist = st->gallery_mode ? 7.8f : 3.2f;
        }
        if (key_just_pressed(st, 3, sage_input_key_down(in, SAGE_KEY_M))) {
            st->hero_mesh_mode = (st->hero_mesh_mode + 1) % 3;
        }
        if (key_just_pressed(st, 4, sage_input_key_down(in, SAGE_KEY_S)) ||
            (st->ui && sage_ui_button_clicked(st->ui, st->ui_btn_tier))) {
            st->sss_tier_toggle = !st->sss_tier_toggle;
            sage_r3d_set_sss_tier(st->r3d, st->sss_tier_toggle
                                               ? SAGE_SSS_TIER_MOBILE_ONTILE
                                               : SAGE_SSS_TIER_DESKTOP_SEPARABLE);
        }
        if (key_just_pressed(st, 5, sage_input_key_down(in, SAGE_KEY_W)) ||
            (st->ui && sage_ui_button_clicked(st->ui, st->ui_btn_furnace))) {
            st->white_furnace = !st->white_furnace;
            apply_white_furnace_env(st);
        }
        if (key_just_pressed(st, 6, sage_input_key_down(in, SAGE_KEY_B)) ||
            (st->ui && sage_ui_button_clicked(st->ui, st->ui_btn_backlit))) {
            st->backlit_mode = !st->backlit_mode;
        }
        if (key_just_pressed(st, 7, sage_input_key_down(in, SAGE_KEY_T))) {
            st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        }
        if (key_just_pressed(st, 8, sage_input_key_down(in, SAGE_KEY_N))) {
            st->time_mode = (st->time_mode + 1) % 3;
            apply_time_of_day(st);
        }
        if (key_just_pressed(st, 9, sage_input_key_down(in, SAGE_KEY_R))) {
            st->wetness = (st->wetness > 0.5f) ? 0.0f : 0.85f;
            if (st->sky) {
                sage_sky_set_weather(st->sky, st->wetness > 0.5f ? SAGE_WEATHER_RAIN : SAGE_WEATHER_CLEAR);
                for (int k = 0; k < 20; ++k) sage_sky_update(st->sky, 0.2f);
            }
        }
        if (key_just_pressed(st, 10, sage_input_key_down(in, SAGE_KEY_F1))) {
            st->show_hud = !st->show_hud;
        }

        bool dirty_mat = false;
        auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
        if (sage_input_key_down(in, SAGE_KEY_1)) { st->hero_desc.roughness = clamp01(st->hero_desc.roughness - 0.5f * fdt); dirty_mat = true; }
        if (sage_input_key_down(in, SAGE_KEY_2)) { st->hero_desc.roughness = clamp01(st->hero_desc.roughness + 0.5f * fdt); dirty_mat = true; }
        if (sage_input_key_down(in, SAGE_KEY_3)) { st->hero_desc.metallic  = clamp01(st->hero_desc.metallic  - 0.5f * fdt); dirty_mat = true; }
        if (sage_input_key_down(in, SAGE_KEY_4)) { st->hero_desc.metallic  = clamp01(st->hero_desc.metallic  + 0.5f * fdt); dirty_mat = true; }
        if (sage_input_key_down(in, SAGE_KEY_5)) { st->hero_desc.subsurface_weight = clamp01(st->hero_desc.subsurface_weight - 0.5f * fdt); dirty_mat = true; }
        if (sage_input_key_down(in, SAGE_KEY_6)) { st->hero_desc.subsurface_weight = clamp01(st->hero_desc.subsurface_weight + 0.5f * fdt); dirty_mat = true; }
        if (sage_input_key_down(in, SAGE_KEY_7)) { st->hero_desc.transmission = clamp01(st->hero_desc.transmission - 0.5f * fdt); dirty_mat = true; }
        if (sage_input_key_down(in, SAGE_KEY_8)) { st->hero_desc.transmission = clamp01(st->hero_desc.transmission + 0.5f * fdt); dirty_mat = true; }
        if (dirty_mat) {
            sage_material_sanitize(&st->hero_desc);
            if (st->white_furnace) apply_white_furnace_env(st);
            else (void)sage_material_lib_update(st->mat_lib, st->h_hero_live, &st->hero_desc);
        }

        if (sage_input_key_down(in, SAGE_KEY_A)) st->cam_yaw -= 1.4f * fdt;
        if (sage_input_key_down(in, SAGE_KEY_D)) st->cam_yaw += 1.4f * fdt;
        if (sage_input_key_down(in, SAGE_KEY_UP)) st->cam_pitch += 1.0f * fdt;
        if (sage_input_key_down(in, SAGE_KEY_DOWN)) st->cam_pitch -= 1.0f * fdt;
        if (sage_input_key_down(in, SAGE_KEY_Q)) st->cam_dist -= 2.2f * fdt;
        if (sage_input_key_down(in, SAGE_KEY_E)) st->cam_dist += 2.2f * fdt;
    }

    if (st->cam_pitch < -0.35f) st->cam_pitch = -0.35f;
    if (st->cam_pitch >  0.85f) st->cam_pitch =  0.85f;
    if (st->cam_dist  <  1.8f)  st->cam_dist  =  1.8f;
    if (st->cam_dist  > 12.0f)  st->cam_dist  = 12.0f;
    st->spin_angle += 0.35f * fdt;

    if (st->sky) sage_sky_update(st->sky, fdt);

    double fms = (double)fdt * 1000.0;
    st->sum_frame_ms += fms;
    st->hud_accum_s += (double)fdt;
    if (st->hud_accum_s >= 0.20 || st->frames_rendered <= 2u) {
        st->hud_frame_ms = fms;
        st->hud_fps = (fms > 0.001) ? (1000.0 / fms) : 0.0;
        st->hud_accum_s = 0.0;
    }

    if (st->ui) {
        SageRender3DStats stats = {};
        sage_r3d_get_stats(st->r3d, &stats);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "PRESET [%02d/20]: %s",
                      st->active_preset + 1,
                      sage_material_preset_name(static_cast<SageMaterialPreset>(st->active_preset)));
        sage_ui_set_text(st->ui, st->ui_preset_lbl, buf);

        std::snprintf(buf, sizeof(buf), "FPS:%5.1f  DRAW:%u  VRAM:%.1f MiB",
                      st->hud_fps, stats.draw_calls,
                      (double)stats.vram_used_bytes / (1024.0 * 1024.0));
        sage_ui_set_text(st->ui, st->ui_perf_lbl, buf);

        SageSssTier active_tier = sage_r3d_get_sss_tier(st->r3d);
        std::snprintf(buf, sizeof(buf), "SSS:%s | %s%s",
                      active_tier == SAGE_SSS_TIER_DESKTOP_SEPARABLE ? "SEPARABLE" : "MOBILE",
                      st->tonemap == SAGE_TONEMAP_ACES ? "ACES-AP1" : "AgX",
                      st->white_furnace ? " [FURNACE]" : "");
        sage_ui_set_text(st->ui, st->ui_mode_lbl, buf);

        sage_ui_set_progress(st->ui, st->ui_rough_bar, st->hero_desc.roughness);
        sage_ui_set_progress(st->ui, st->ui_metal_bar, st->hero_desc.metallic);
        sage_ui_set_progress(st->ui, st->ui_sss_bar, st->hero_desc.subsurface_weight);
        sage_ui_set_progress(st->ui, st->ui_trans_bar, st->hero_desc.transmission);
    }

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_material_scene(st);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            if (st->show_hud && st->ui) {
                sage_ui_rasterize_rgba8(st->ui, st->ink_readback, st->ink_w, st->ink_h, st->ink_w * 4);
            }
            st->frames_rendered++;
        }
    }
}

extern "C" void demo_shutdown(SageApp* app, void* ud) {
    MaterialDemoState* st = static_cast<MaterialDemoState*>(ud);
    (void)app;
    if (st->bench_mode && st->frames_rendered > 0u) {
        SageRender3DStats stats = {};
        if (st->r3d) sage_r3d_get_stats(st->r3d, &stats);
        double avg_ms = st->sum_frame_ms / (double)st->frames_rendered;
        std::printf("sage_material_demo benchmark: %llu frames, avg %.2f ms (%.1f fps), VRAM %.2f MiB, draws=%u\n",
                    (unsigned long long)st->frames_rendered, avg_ms,
                    avg_ms > 0.001 ? 1000.0 / avg_ms : 0.0,
                    (double)stats.vram_used_bytes / (1024.0 * 1024.0),
                    stats.draw_calls);
    }
    if (st->ui) sage_ui_destroy(st->ui);
    if (st->r3d) sage_r3d_destroy(st->r3d);
    if (st->sky) sage_sky_destroy(st->sky);
    if (st->mat_lib) sage_material_lib_destroy(st->mat_lib);
    if (st->assets) sage_asset_manager_destroy(st->assets);
    if (st->ink_gpu) sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_free(NULL, st->white_furnace_env);
}

} // namespace

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    app_cfg.width = 1280;
    app_cfg.height = 720;
    app_cfg.vsync = SAGE_VSYNC_ON;
    app_cfg.gpu_memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;

    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;
    int vsync_explicit = 0;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) {
            app_cfg.vsync = SAGE_VSYNC_OFF; vsync_explicit = 1;
        } else if (std::strcmp(argv[i], "--vsync") == 0) {
            app_cfg.vsync = SAGE_VSYNC_ON; vsync_explicit = 1;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) {
            pack_dir = argv[i] + 11;
        } else if (std::strncmp(argv[i], "--width=", 8) == 0) {
            app_cfg.width = std::atoi(argv[i] + 8);
        } else if (std::strncmp(argv[i], "--height=", 9) == 0) {
            app_cfg.height = std::atoi(argv[i] + 9);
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
        app_cfg.vsync = SAGE_VSYNC_OFF;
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
        std::snprintf(title_buf, sizeof(title_buf), "SAGE · %s · M17 Material & BSSRDF Showcase",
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
    std::printf("Controls: Left/Right preset, G 20-grid, M mesh, S SSS-tier, W white-furnace, B backlit, 1-8 sliders, T tonemap, F1 HUD, Esc quit\n");

    MaterialDemoState state = {};
    state.pack_dir = pack_dir;
    state.bench_mode = (app_cfg.bench_seconds > 0.0) ? 1 : 0;

    const SageResult r = sage_app_run(app, demo_init, demo_frame, demo_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
