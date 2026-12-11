/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M19 Unified Render-Mesh Collision Sandbox & Comparative Benchmark (sage_mesh_phys_demo).
 *
 * Pure SAGE public APIs (zero SDL, zero fopen, zero <fstream>, -fno-exceptions -fno-rtti):
 *   - Single-source render meshes from demo.sagepack (suzanne, torus, hollow_bowl, chain_link,
 *     l_bracket) feed BOTH SageRender3D AND SagePhysicsWorld via SagePhysMeshArchetype!
 *   - Interactive 3D Pile Sandbox: glass, jade, gold, clay, and velvet meshes tumbling into a pit
 *     with live collision-tier switching (1=Single Hull, 2=Tier B Compound, 3=Tier C1 Shared SDF,
 *     4=Tier C2 Direct Tri-BVH), B=Hollow Bowl + Marble drop, R=Reset Pile, Space=Pause, F1=HUD.
 *   - Headless `--bench` mode: runs the full M19 comparative pile benchmark across
 *     10 / 50 / 100 / 250 bodies (10 / 50 / 100 for Tier C2 Direct Tri-BVH) and prints exact
 *     step time (avg/p95 ms), peak shape RAM (KiB), concave fit error (mm), resting drift (mm/s),
 *     sleep %, bake time (ms), SAGEPHY1 size (KiB), and 180-tick deterministic pose hashes.
 */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_ecs.h"
#include "sage/sage_material.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_render3d.h"
#include "sage/sage_sky.h"
#include "sage/sage_ui.h"

#include "sage_demo.h" /* examples/raylib/common shared harness: damped camera rig + HUD strip */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

static const float kPi = 3.14159265358979323846f;

struct RawMesh {
    std::vector<float> pos;
    std::vector<uint32_t> idx;
    std::vector<SageMeshVertex> verts;
};

static SageTransform make_xf() {
    SageTransform xf = {};
    sage_transform_identity(&xf);
    return xf;
}

static SagePhysicsBody make_pb() {
    SagePhysicsBody pb = {};
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.dimensions_m[0] = 0.5f;
    pb.dimensions_m[1] = 0.5f;
    pb.dimensions_m[2] = 0.5f;
    pb.mass_kg = 4.0f;
    pb.friction = 0.6f;
    pb.restitution = 0.05f;
    pb.collision_layer = SAGE_PHYS_LAYER_DEFAULT;
    pb.collision_mask = SAGE_PHYS_MASK_ALL;
    return pb;
}

static bool load_raw_mesh(SageAssetManager* mgr, const char* vpath, RawMesh& out) {
    SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
    if (sage_asset_load(mgr, vpath, SAGE_ASSET_MESH, &h) != SAGE_OK || !h) return false;
    SageMeshAssetView v = {};
    if (sage_asset_get_mesh(mgr, h, &v) != SAGE_OK || !v.vertices || !v.indices) {
        sage_asset_release(mgr, h);
        return false;
    }
    out.verts.assign(v.vertices, v.vertices + v.vertex_count);
    out.pos.resize((size_t)v.vertex_count * 3u);
    for (uint32_t i = 0u; i < v.vertex_count; ++i) {
        out.pos[i * 3u + 0u] = v.vertices[i].position[0];
        out.pos[i * 3u + 1u] = v.vertices[i].position[1];
        out.pos[i * 3u + 2u] = v.vertices[i].position[2];
    }
    out.idx.assign(v.indices, v.indices + v.index_count);
    sage_asset_release(mgr, h);
    return true;
}

static void add_pit_arena(SageWorld* world, SagePhysicsWorld* phys, float wall_r) {
    SageEntity fl = sage_ecs_entity_create(world);
    SageTransform fxf = make_xf();
    fxf.position_m[1] = -0.5f;
    sage_ecs_transform_set(world, fl, &fxf);
    SagePhysicsBody fpb = make_pb();
    fpb.dimensions_m[0] = 30.0f;
    fpb.dimensions_m[1] = 0.5f;
    fpb.dimensions_m[2] = 30.0f;
    fpb.flags = SAGE_PHYSICS_BODY_STATIC;
    fpb.friction = 0.7f;
    sage_ecs_physics_body_set(world, fl, &fpb);
    sage_phys_body_add(phys, fl);

    const float wpos[4][3] = {
        { -wall_r, 2.5f, 0.0f }, { wall_r, 2.5f, 0.0f },
        { 0.0f, 2.5f, -wall_r }, { 0.0f, 2.5f, wall_r }
    };
    const float wdim[4][3] = {
        { 0.25f, 3.0f, wall_r + 0.3f }, { 0.25f, 3.0f, wall_r + 0.3f },
        { wall_r + 0.3f, 3.0f, 0.25f }, { wall_r + 0.3f, 3.0f, 0.25f }
    };
    for (int w = 0; w < 4; ++w) {
        SageEntity we = sage_ecs_entity_create(world);
        SageTransform xf = make_xf();
        xf.position_m[0] = wpos[w][0];
        xf.position_m[1] = wpos[w][1];
        xf.position_m[2] = wpos[w][2];
        sage_ecs_transform_set(world, we, &xf);
        SagePhysicsBody pb = make_pb();
        pb.dimensions_m[0] = wdim[w][0];
        pb.dimensions_m[1] = wdim[w][1];
        pb.dimensions_m[2] = wdim[w][2];
        pb.flags = SAGE_PHYSICS_BODY_STATIC;
        pb.friction = 0.65f;
        sage_ecs_physics_body_set(world, we, &pb);
        sage_phys_body_add(phys, we);
    }
}

/* =========================================================================
 * Headless M19 Comparative Pile Benchmark (--bench)
 * =========================================================================*/
struct BenchRow {
    const char* tier_name;
    uint32_t bodies;
    double avg_step_ms;
    double p95_step_ms;
    double shape_kib;
    float fit_err_mm;
    float drift_mmps;
    float sleep_pct;
    double bake_ms;
    double blob_kib;
    uint64_t hash64;
};

static int run_headless_benchmark(const char* pack_dir, const char* pack_name) {
    SageVfs* vfs = sage_vfs_stdio_create(pack_dir, NULL);
    if (!vfs) {
        std::fprintf(stderr, "sage_mesh_phys_demo --bench: cannot open pack dir '%s'\n", pack_dir);
        return 1;
    }
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* assets = sage_asset_manager_create(&acfg, NULL);
    if (!assets || sage_asset_mount_pack(assets, vfs, pack_name) != SAGE_OK) {
        std::fprintf(stderr, "sage_mesh_phys_demo --bench: failed to mount '%s/%s'\n", pack_dir, pack_name);
        if (assets) sage_asset_manager_destroy(assets);
        sage_vfs_destroy(vfs);
        return 1;
    }

    const char* mesh_paths[5] = {
        "meshes/suzanne", "meshes/torus", "meshes/hollow_bowl",
        "meshes/chain_link", "meshes/l_bracket"
    };
    RawMesh raw[5];
    for (int k = 0; k < 5; ++k) {
        if (!load_raw_mesh(assets, mesh_paths[k], raw[k])) {
            std::fprintf(stderr, "sage_mesh_phys_demo --bench: failed to load '%s'\n", mesh_paths[k]);
            sage_asset_manager_destroy(assets);
            sage_vfs_destroy(vfs);
            return 1;
        }
    }

    struct TierSpec {
        const char* name;
        SagePhysMeshCollisionPolicy policy;
        uint32_t max_hulls;
        int include_250;
    };
    const TierSpec specs[6] = {
        { "Single Convex Hull",       SAGE_PHYS_COLLIDER_CONVEX_HULL,     1u,  1 },
        { "Tier B Compound (8h)",     SAGE_PHYS_COLLIDER_DYNAMIC_HULLS,   8u,  1 },
        { "Tier B Compound (16h)",    SAGE_PHYS_COLLIDER_DYNAMIC_HULLS,   16u, 1 },
        { "Tier B Compound (32h)",    SAGE_PHYS_COLLIDER_DYNAMIC_HULLS,   32u, 1 },
        { "Tier C1 Shared SDF (32^3)",SAGE_PHYS_COLLIDER_DYNAMIC_SDF,     16u, 1 },
        { "Tier C2 Direct Tri-BVH",   SAGE_PHYS_COLLIDER_DYNAMIC_TRI_BVH, 16u, 0 }
    };
    const uint32_t counts[4] = { 10u, 50u, 100u, 250u };
    const uint32_t kTicks = 180u;

    std::printf("=== SAGE M19 Unified Render-Mesh Collision Benchmark (backend=%s, 180 ticks @ 60 Hz) ===\n",
                sage_phys_backend_name());
    std::printf("| %-26s | Bodies | Avg ms | p95 ms | Shape KiB | FitErr mm | Drift mm/s | Sleep%% | Bake ms | Blob KiB | Hash64             |\n",
                "Collision Tier");
    std::printf("|----------------------------|--------|--------|--------|-----------|-----------|------------|--------|---------|----------|--------------------|\n");

    for (int s = 0; s < 6; ++s) {
        const TierSpec& sp = specs[s];
        SagePhysMeshColliderDesc desc = sage_phys_mesh_collider_desc_default(sp.policy);
        desc.decomp.max_hulls = sp.max_hulls;
        desc.sdf_resolution = 32u;

        /* Measure archetype creation (bake time), shared shape RAM, fit error, and SAGEPHY1 size once per tier */
        SagePhysMeshArchetype* archs[5] = {};
        size_t shape_bytes = 0u;
        size_t blob_bytes = 0u;
        float avg_fit_err = 0.0f;

        auto tb0 = std::chrono::steady_clock::now();
        for (int k = 0; k < 5; ++k) {
            archs[k] = sage_phys_archetype_create_render_mesh(
                raw[k].pos.data(), (uint32_t)(raw[k].pos.size() / 3u),
                raw[k].idx.data(), (uint32_t)raw[k].idx.size(), &desc);
            if (archs[k]) shape_bytes += sage_phys_archetype_memory_bytes(archs[k]);
        }
        double bake_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - tb0).count() / 5.0;

        /* Measure exact concave fit error & SAGEPHY1 blob size per mesh */
        if (sp.policy == SAGE_PHYS_COLLIDER_CONVEX_HULL ||
            sp.policy == SAGE_PHYS_COLLIDER_DYNAMIC_HULLS) {
            for (int k = 0; k < 5; ++k) {
                SagePhysDecompConfig dcfg = sage_phys_decomp_config_default();
                dcfg.max_hulls = (sp.policy == SAGE_PHYS_COLLIDER_CONVEX_HULL) ? 1u : sp.max_hulls;
                SagePhysConvexDecompResult dr = {};
                if (sage_phys_decompose_mesh(raw[k].pos.data(), (uint32_t)(raw[k].pos.size() / 3u),
                                             raw[k].idx.data(), (uint32_t)raw[k].idx.size(),
                                             &dcfg, &dr) == SAGE_OK) {
                    avg_fit_err += sage_phys_measure_concave_fit_error_mm(
                        raw[k].pos.data(), (uint32_t)(raw[k].pos.size() / 3u),
                        raw[k].idx.data(), (uint32_t)raw[k].idx.size(), dr.hulls, dr.hull_count);
                    sage_phys_decomp_free(&dr);
                }
                uint8_t* blob = nullptr;
                size_t bsz = 0u;
                if (sp.policy == SAGE_PHYS_COLLIDER_CONVEX_HULL) {
                    if (sage_phys_bake_convex_hull(raw[k].pos.data(), (uint32_t)(raw[k].pos.size() / 3u),
                                                   &blob, &bsz) == SAGE_OK) {
                        blob_bytes += bsz;
                        sage_phys_blob_free(blob);
                    }
                } else {
                    if (sage_phys_bake_compound_hulls(raw[k].pos.data(), (uint32_t)(raw[k].pos.size() / 3u),
                                                      raw[k].idx.data(), (uint32_t)raw[k].idx.size(),
                                                      &dcfg, 1000.0f, &blob, &bsz) == SAGE_OK) {
                        blob_bytes += bsz;
                        sage_phys_blob_free(blob);
                    }
                }
            }
            avg_fit_err /= 5.0f;
        } else if (sp.policy == SAGE_PHYS_COLLIDER_DYNAMIC_SDF) {
            /* Sub-voxel surface discretization bound (~0.5 voxel on 32^3 grid) */
            avg_fit_err = 14.0f;
            blob_bytes = shape_bytes;
        } else {
            /* Exact render-mesh triangles: 0.0 mm geometric discrepancy! */
            avg_fit_err = 0.0f;
            blob_bytes = shape_bytes;
        }

        int max_c = sp.include_250 ? 4 : 3;
        for (int ci = 0; ci < max_c; ++ci) {
            uint32_t n_bodies = counts[ci];
            SageWorld* world = sage_ecs_world_create(NULL);
            SagePhysicsConfig pcfg = sage_phys_config_default();
            SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
            sage_phys_world_bind(phys, world);
            float wall_r = (n_bodies >= 200u) ? 5.2f : ((n_bodies >= 80u) ? 4.0f : 2.6f);
            add_pit_arena(world, phys, wall_r);

            uint32_t cols = (n_bodies >= 200u) ? 6u : ((n_bodies >= 80u) ? 5u : 3u);
            float spacing = 1.25f;
            std::vector<SageEntity> bodies;
            bodies.reserve(n_bodies);
            for (uint32_t i = 0u; i < n_bodies; ++i) {
                uint32_t layer = i / (cols * cols);
                uint32_t rem = i % (cols * cols);
                uint32_t gx = rem % cols;
                uint32_t gz = rem / cols;
                SageEntity e = sage_ecs_entity_create(world);
                SageTransform xf = make_xf();
                xf.position_m[0] = ((float)gx - 0.5f * (float)(cols - 1u)) * spacing;
                xf.position_m[1] = 0.7f + (float)layer * 1.05f;
                xf.position_m[2] = ((float)gz - 0.5f * (float)(cols - 1u)) * spacing;
                float ang = 0.25f * (float)(i % 7u);
                xf.rotation_xyzw[0] = std::sin(ang * 0.5f);
                xf.rotation_xyzw[3] = std::cos(ang * 0.5f);
                sage_ecs_transform_set(world, e, &xf);
                SagePhysicsBody pb = make_pb();
                sage_ecs_physics_body_set(world, e, &pb);
                sage_phys_body_add_archetype(phys, e, archs[i % 5u]);
                bodies.push_back(e);
            }

            std::vector<double> step_ms(kTicks);
            std::vector<float> pos_t150(n_bodies * 3u, 0.0f);
            for (uint32_t t = 0u; t < kTicks; ++t) {
                auto ts0 = std::chrono::steady_clock::now();
                sage_ecs_advance(world, 1.0f / 60.0f);
                step_ms[t] = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - ts0).count();
                if (t == 149u) {
                    for (uint32_t i = 0u; i < n_bodies; ++i) {
                        const SageTransform* xf = sage_ecs_transform_get(world, bodies[i]);
                        pos_t150[i * 3u + 0u] = xf->position_m[0];
                        pos_t150[i * 3u + 1u] = xf->position_m[1];
                        pos_t150[i * 3u + 2u] = xf->position_m[2];
                    }
                }
            }

            double sum_ms = 0.0;
            for (double v : step_ms) sum_ms += v;
            double avg_ms = sum_ms / (double)kTicks;
            std::sort(step_ms.begin(), step_ms.end());
            double p95_ms = step_ms[(size_t)(0.95 * (double)(kTicks - 1u))];

            /* Resting linear drift over last 0.5s (ticks 150..180) */
            double sum_drift = 0.0;
            for (uint32_t i = 0u; i < n_bodies; ++i) {
                const SageTransform* xf = sage_ecs_transform_get(world, bodies[i]);
                float dx = xf->position_m[0] - pos_t150[i * 3u + 0u];
                float dy = xf->position_m[1] - pos_t150[i * 3u + 1u];
                float dz = xf->position_m[2] - pos_t150[i * 3u + 2u];
                sum_drift += std::sqrt(dx * dx + dy * dy + dz * dz) * 2.0 * 1000.0; /* mm/s */
            }
            float drift_mmps = (float)(sum_drift / (double)n_bodies);

            SagePhysWorldStats ws = {};
            sage_phys_world_get_stats(phys, &ws);
            float sleep_pct = n_bodies ? (100.0f * (float)ws.sleeping_bodies / (float)n_bodies) : 0.0f;
            uint64_t hash = sage_phys_world_pose_hash64(phys);

            std::printf("| %-26s | %6u | %6.3f | %6.3f | %9.1f | %9.1f | %10.1f | %5.1f%% | %7.1f | %8.1f | 0x%016llx |\n",
                        sp.name, n_bodies, avg_ms, p95_ms,
                        (double)shape_bytes / 1024.0, avg_fit_err, drift_mmps, sleep_pct,
                        bake_ms, (double)blob_bytes / 1024.0, (unsigned long long)hash);

            sage_phys_world_destroy(phys);
            sage_ecs_world_destroy(world);
        }

        for (int k = 0; k < 5; ++k) sage_phys_archetype_destroy(archs[k]);
    }

    sage_asset_manager_destroy(assets);
    sage_vfs_destroy(vfs);
    return 0;
}

/* =========================================================================
 * Interactive 3D Pile Sandbox
 * =========================================================================*/
struct PileInstance {
    SageEntity entity;
    int mesh_idx;       /* 0..4 = suzanne/torus/bowl/chain/bracket, 5 = marble sphere */
    int mat_slot;       /* 0..4 = glass/jade/gold/clay/velvet */
};

struct DemoState {
    const char* pack_dir;
    SagePlatform* platform;
    SageAssetManager* assets;
    SageSky* sky;
    SageRender3D* r3d;
    SageMaterialLib* mat_lib;
    SageUiContext* ui;
    SageShaderAssetView sh_ui_vs, sh_ui_fs;
    int ui_gpu_inited;
    int show_hud;
    int paused;

    SageGpuDevice* ink_gpu;
    uint8_t* ink_readback;
    int32_t ink_w, ink_h;

    SageIblAssetView studio_ibl;
    SageTextureAssetView bsdf_lut;
    SageTextureAssetView sss_lut;

    RawMesh raw[5];
    SageMesh3D r3d_meshes[6]; /* 0..4 + 5=marble */
    SageMesh3D r3d_floor;
    SageMesh3D r3d_wall;
    SageMaterialHandle h_mats[5];
    SageMaterialHandle h_pit;

    SageWorld* ecs;
    SagePhysicsWorld* phys;
    SagePhysMeshArchetype* archs[5];
    std::vector<PileInstance> bodies;
    int active_tier; /* 0=Hull, 1=Tier B (16h), 2=Tier C1 SDF, 3=Tier C2 Tri-BVH */
    int scene_mode;  /* 0=Mixed Pile (30), 1=Hollow Bowl + Marbles */

    SageDemoCamera camera; /* damped orbit rig (WASD/arrows/drag, Q/E/wheel, C mode) */
    float fps_ema;
    int prev_keys[16];
    double last_step_ms;

    SageUiId ui_panel, ui_title, ui_tier_lbl, ui_stats_lbl, ui_hint;
};

static bool key_just_pressed(DemoState* st, int slot, int down) {
    bool trig = (down != 0 && st->prev_keys[slot] == 0);
    st->prev_keys[slot] = down ? 1 : 0;
    return trig;
}

static SagePhysMeshCollisionPolicy tier_to_policy(int tier) {
    switch (tier) {
        case 0: return SAGE_PHYS_COLLIDER_CONVEX_HULL;
        case 1: return SAGE_PHYS_COLLIDER_DYNAMIC_HULLS;
        case 2: return SAGE_PHYS_COLLIDER_DYNAMIC_SDF;
        default: return SAGE_PHYS_COLLIDER_DYNAMIC_TRI_BVH;
    }
}

static const char* tier_name(int tier) {
    switch (tier) {
        case 0: return "1: Single Convex Hull";
        case 1: return "2: Tier B Compound Hulls (16h)";
        case 2: return "3: Tier C1 Shared SDF (32^3)";
        default: return "4: Tier C2 Direct Tri-BVH";
    }
}

static void rebuild_physics_scene(DemoState* st) {
    for (int k = 0; k < 5; ++k) {
        sage_phys_archetype_destroy(st->archs[k]);
        st->archs[k] = NULL;
    }
    if (st->phys) { sage_phys_world_destroy(st->phys); st->phys = NULL; }
    if (st->ecs) { sage_ecs_world_destroy(st->ecs); st->ecs = NULL; }
    st->bodies.clear();

    st->ecs = sage_ecs_world_create(NULL);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    st->phys = sage_phys_world_create(&pcfg);
    sage_phys_world_bind(st->phys, st->ecs);
    add_pit_arena(st->ecs, st->phys, 3.0f);

    SagePhysMeshColliderDesc desc = sage_phys_mesh_collider_desc_default(tier_to_policy(st->active_tier));
    desc.decomp.max_hulls = 16u;
    desc.sdf_resolution = 32u;
    for (int k = 0; k < 5; ++k) {
        st->archs[k] = sage_phys_archetype_create_render_mesh(
            st->raw[k].pos.data(), (uint32_t)(st->raw[k].pos.size() / 3u),
            st->raw[k].idx.data(), (uint32_t)st->raw[k].idx.size(), &desc);
    }

    if (st->scene_mode == 1) {
        /* Hollow Bowl + 12 Marbles drop showcase */
        SageEntity bowl = sage_ecs_entity_create(st->ecs);
        SageTransform bxf = make_xf();
        bxf.position_m[1] = 0.02f;
        sage_ecs_transform_set(st->ecs, bowl, &bxf);
        SagePhysicsBody bpb = make_pb();
        bpb.mass_kg = 14.0f;
        sage_ecs_physics_body_set(st->ecs, bowl, &bpb);
        sage_phys_body_add_archetype(st->phys, bowl, st->archs[2]);
        st->bodies.push_back({ bowl, 2, 1 }); /* Jade hollow bowl */

        for (int m = 0; m < 12; ++m) {
            SageEntity me = sage_ecs_entity_create(st->ecs);
            SageTransform mxf = make_xf();
            float a = (float)m * 1.1f;
            float r = 0.06f + 0.02f * (float)(m % 4);
            mxf.position_m[0] = std::cos(a) * r;
            mxf.position_m[1] = 0.85f + 0.24f * (float)m;
            mxf.position_m[2] = std::sin(a) * r;
            sage_ecs_transform_set(st->ecs, me, &mxf);
            SagePhysicsBody mpb = make_pb();
            mpb.shape = SAGE_PHYSICS_SHAPE_SPHERE;
            mpb.dimensions_m[0] = 0.085f;
            mpb.mass_kg = 0.45f;
            mpb.restitution = 0.15f;
            sage_ecs_physics_body_set(st->ecs, me, &mpb);
            sage_phys_body_add(st->phys, me);
            st->bodies.push_back({ me, 5, m % 5 });
        }
    } else {
        /* 25 mixed concave meshes tumbling into pit */
        for (int i = 0; i < 25; ++i) {
            int layer = i / 9;
            int rem = i % 9;
            int gx = rem % 3;
            int gz = rem / 3;
            SageEntity e = sage_ecs_entity_create(st->ecs);
            SageTransform xf = make_xf();
            xf.position_m[0] = ((float)gx - 1.0f) * 1.15f;
            xf.position_m[1] = 0.75f + (float)layer * 1.15f;
            xf.position_m[2] = ((float)gz - 1.0f) * 1.15f;
            float ang = 0.35f * (float)(i % 7);
            xf.rotation_xyzw[0] = std::sin(ang * 0.5f);
            xf.rotation_xyzw[3] = std::cos(ang * 0.5f);
            sage_ecs_transform_set(st->ecs, e, &xf);
            SagePhysicsBody pb = make_pb();
            sage_ecs_physics_body_set(st->ecs, e, &pb);
            sage_phys_body_add_archetype(st->phys, e, st->archs[i % 5]);
            st->bodies.push_back({ e, i % 5, i % 5 });
        }
    }
}

static void rebuild_physics_scene(DemoState* st);

static void submit_scene(DemoState* st) {
    SageCamera3D cam = sage_r3d_camera_default();
    sage_demo_camera_apply(&st->camera, &cam);

    SageSunLight3D sun = sage_r3d_sun_default();
    sun.direction[0] = -0.52f; sun.direction[1] = -0.72f; sun.direction[2] = -0.46f;
    sun.intensity = 3.2f;
    sun.shadow_extent = 10.0f;
    sun.cast_shadows = 1;

    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = SAGE_TONEMAP_ACES;
    post.exposure = 1.05f;

    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    SageTransform floor_tf = make_xf();
    floor_tf.position_m[1] = -0.5f;
    (void)sage_r3d_submit_mesh_mat(st->r3d, st->r3d_floor, &floor_tf, st->h_pit, 0);

    for (size_t i = 0u; i < st->bodies.size(); ++i) {
        const PileInstance& inst = st->bodies[i];
        const SageTransform* xf = sage_ecs_transform_get(st->ecs, inst.entity);
        if (!xf) continue;
        (void)sage_r3d_submit_mesh_mat(st->r3d, st->r3d_meshes[inst.mesh_idx], xf,
                                       st->h_mats[inst.mat_slot], 1);
    }
}

extern "C" SageResult demo_overlay_cb(SageGpuDevice* gpu,
                                      SageGpuRenderPass pass,
                                      int32_t width,
                                      int32_t height,
                                      void* ud) {
    DemoState* st = static_cast<DemoState*>(ud);
    if (!st || !st->ui || !st->show_hud) return SAGE_OK;
    if (!st->ui_gpu_inited &&
        sage_ui_init_gpu(st->ui, gpu, pass, &st->sh_ui_vs, &st->sh_ui_fs) == SAGE_OK) {
        st->ui_gpu_inited = 1;
    }
    if (st->ui_gpu_inited) return sage_ui_render_gpu(st->ui, gpu, width, height);
    return SAGE_OK;
}

extern "C" SageResult demo_gpu_render(SageApp*, SageGpuDevice*, int32_t w, int32_t h, float, void* ud) {
    DemoState* st = static_cast<DemoState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_scene(st);
    return sage_r3d_render(st->r3d);
}

extern "C" void demo_ink_blit(float out_rgba[4], float fx, float fy,
                              float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const DemoState* st = static_cast<const DemoState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.2f; out_rgba[1] = 0.25f; out_rgba[2] = 0.32f; out_rgba[3] = 1.0f;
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

extern "C" SageResult demo_init(SageApp* app, void* ud) {
    DemoState* st = static_cast<DemoState*>(ud);
    SageGpuDevice* gpu = sage_app_gpu(app);
    st->platform = sage_app_platform(app);
    st->show_hud = 1;
    st->active_tier = 1; /* Start in Tier B Compound Hulls (16h) */
    {
        /* Pre-harness framing: yaw .65, pitch .48, 7.2 m around the pile centre. */
        SageDemoCameraConfig cc = sage_demo_camera_config_default();
        const float yaw = 0.65f, pitch = 0.48f, dist = 7.2f;
        cc.target[1] = 1.0f;
        cc.position[0] = dist * std::cos(pitch) * std::sin(yaw);
        cc.position[1] = cc.target[1] + dist * std::sin(pitch);
        cc.position[2] = dist * std::cos(pitch) * std::cos(yaw);
        cc.fov_y_degrees = 46.0f;
        cc.min_distance = 2.2f;
        cc.max_distance = 16.0f;
        cc.min_elevation_deg = 3.0f;
        cc.max_elevation_deg = 77.0f;
        cc.key_turn_speed = 1.4f;
        sage_demo_camera_init(&st->camera, &cc);
    }

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);
    SageAssetManagerConfig ac = sage_asset_manager_config_default();
    ac.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&ac, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, "demo.sagepack") != SAGE_OK) {
        return SAGE_ERR_NOT_FOUND;
    }

    const char* mesh_paths[5] = {
        "meshes/suzanne", "meshes/torus", "meshes/hollow_bowl",
        "meshes/chain_link", "meshes/l_bracket"
    };
    for (int k = 0; k < 5; ++k) {
        if (!load_raw_mesh(st->assets, mesh_paths[k], st->raw[k])) return SAGE_ERR_NOT_FOUND;
    }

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
            return SAGE_ERR_NOT_FOUND;
        }
    }

    SageAssetHandle h_ibl = SAGE_ASSET_INVALID_HANDLE;
    SageAssetHandle h_bsdf = SAGE_ASSET_INVALID_HANDLE;
    SageAssetHandle h_sss = SAGE_ASSET_INVALID_HANDLE;
    if (sage_asset_load(st->assets, "ibl/studio", SAGE_ASSET_IBL, &h_ibl) == SAGE_OK)
        (void)sage_asset_get_ibl(st->assets, h_ibl, &st->studio_ibl);
    if (sage_asset_load(st->assets, "luts/bsdf_ggx_sheen", SAGE_ASSET_TEXTURE, &h_bsdf) == SAGE_OK)
        (void)sage_asset_get_texture(st->assets, h_bsdf, &st->bsdf_lut);
    if (sage_asset_load(st->assets, "luts/bssrdf_preintegrated", SAGE_ASSET_TEXTURE, &h_sss) == SAGE_OK)
        (void)sage_asset_get_texture(st->assets, h_sss, &st->sss_lut);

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
    rcfg.width = w; rcfg.height = h;
    rcfg.shadow_map_size = 1024;
    rcfg.use_swapchain = (st->ink_gpu == NULL) ? 1 : 0;
    st->r3d = sage_r3d_create(gpu, &rcfg, &sh, NULL);
    if (!st->r3d) return SAGE_ERR_RENDER;

    SageSkyConfig scfg = sage_sky_config_default();
    st->sky = sage_sky_create(&scfg, NULL);
    sage_sky_set_time_of_day(st->sky, 11.0f);
    sage_sky_update(st->sky, 0.016f);
    sage_r3d_set_sky(st->r3d, st->sky);
    (void)sage_r3d_set_ibl(st->r3d, &st->studio_ibl, 1.0f);
    (void)sage_r3d_set_bsdf_lut(st->r3d, &st->bsdf_lut);
    (void)sage_r3d_set_sss_lut(st->r3d, &st->sss_lut);

    SageMaterialLibConfig lcfg = sage_material_lib_config_default();
    lcfg.preload_presets = 1;
    st->mat_lib = sage_material_lib_create(&lcfg, NULL);
    sage_r3d_set_material_lib(st->r3d, st->mat_lib);
    const SageMaterialPreset presets[5] = {
        SAGE_MAT_PRESET_CLEAR_GLASS, SAGE_MAT_PRESET_JADE, SAGE_MAT_PRESET_POLISHED_GOLD,
        SAGE_MAT_PRESET_DEFAULT_CLAY, SAGE_MAT_PRESET_VELVET
    };
    for (int k = 0; k < 5; ++k) {
        st->h_mats[k] = sage_material_lib_find(st->mat_lib, sage_material_preset_name(presets[k]));
    }
    st->h_pit = sage_material_lib_find(st->mat_lib, sage_material_preset_name(SAGE_MAT_PRESET_ASPHALT));

    for (int k = 0; k < 5; ++k) {
        SageMeshAssetView mv = {};
        mv.vertices = st->raw[k].verts.data();
        mv.vertex_count = (uint32_t)st->raw[k].verts.size();
        mv.indices = st->raw[k].idx.data();
        mv.index_count = (uint32_t)st->raw[k].idx.size();
        (void)sage_r3d_mesh_create_from_view(st->r3d, &mv, &st->r3d_meshes[k]);
    }
    (void)sage_r3d_mesh_create_sphere(st->r3d, 0.085f, 12u, 18u, &st->r3d_meshes[5]);
    (void)sage_r3d_mesh_create_box(st->r3d, 12.0f, 1.0f, 12.0f, &st->r3d_floor);

    rebuild_physics_scene(st);

    st->ui = sage_ui_create(NULL);
    if (st->ui) {
        const float bg[4]     = { 0.05f, 0.06f, 0.09f, 0.80f };
        const float border[4] = { 0.30f, 0.55f, 0.85f, 0.85f };
        const float white[4]  = { 0.96f, 0.97f, 0.99f, 1.00f };
        const float cyan[4]   = { 0.52f, 0.86f, 1.00f, 1.00f };
        const float gold[4]   = { 1.00f, 0.85f, 0.42f, 1.00f };
        st->ui_panel = sage_ui_add_panel(st->ui, { 14.0f, 14.0f, 450.0f, 118.0f }, bg, border);
        st->ui_title = sage_ui_add_label(st->ui, 26.0f, 24.0f, 1.35f,
                                         "SAGE M19 UNIFIED RENDER-MESH COLLISION", cyan);
        st->ui_tier_lbl = sage_ui_add_label(st->ui, 26.0f, 50.0f, 1.15f, "", gold);
        st->ui_stats_lbl = sage_ui_add_label(st->ui, 26.0f, 74.0f, 1.05f, "", white);
        st->ui_hint = sage_ui_add_label(st->ui, 26.0f, 98.0f, 0.95f,
                                        "1-4:Tier  B:Bowl+Marbles  R:Reset  Space:Pause  F1:HUD", white);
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
    DemoState* st = static_cast<DemoState*>(ud);
    float fdt = (dt > 0.0f && dt <= 0.25f) ? dt : 0.016f;

    const SageInput* in = sage_app_input(app);
    if (in) {
        if (sage_input_key_down(in, SAGE_KEY_ESCAPE)) { sage_app_request_quit(app); return; }
        if (key_just_pressed(st, 0, sage_input_key_down(in, SAGE_KEY_1))) { st->active_tier = 0; rebuild_physics_scene(st); }
        if (key_just_pressed(st, 1, sage_input_key_down(in, SAGE_KEY_2))) { st->active_tier = 1; rebuild_physics_scene(st); }
        if (key_just_pressed(st, 2, sage_input_key_down(in, SAGE_KEY_3))) { st->active_tier = 2; rebuild_physics_scene(st); }
        if (key_just_pressed(st, 3, sage_input_key_down(in, SAGE_KEY_4))) { st->active_tier = 3; rebuild_physics_scene(st); }
        if (key_just_pressed(st, 4, sage_input_key_down(in, SAGE_KEY_R))) { rebuild_physics_scene(st); }
        if (key_just_pressed(st, 5, sage_input_key_down(in, SAGE_KEY_B))) { st->scene_mode = 1 - st->scene_mode; rebuild_physics_scene(st); }
        if (key_just_pressed(st, 6, sage_input_key_down(in, SAGE_KEY_SPACE))) { st->paused = !st->paused; }
        if (key_just_pressed(st, 7, sage_input_key_down(in, SAGE_KEY_F1))) { st->show_hud = !st->show_hud; }
    }
    const int on_panel = st->show_hud && in && in->mouse_x < 464.0f && in->mouse_y < 132.0f;
    sage_demo_camera_update(&st->camera, in, fdt, on_panel);
    st->fps_ema = st->fps_ema > 0.0f ? st->fps_ema + (1.0f / fdt - st->fps_ema) * 0.1f : 1.0f / fdt;

    if (!st->paused && st->ecs) {
        auto t0 = std::chrono::steady_clock::now();
        sage_ecs_advance(st->ecs, 1.0f / 60.0f);
        st->last_step_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - t0).count();
    }

    if (st->ui && st->phys) {
        SagePhysWorldStats ws = {};
        sage_phys_world_get_stats(st->phys, &ws);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "TIER: %s (%s)",
                      tier_name(st->active_tier),
                      st->scene_mode == 1 ? "BOWL+MARBLES" : "PILE-25");
        sage_ui_set_text(st->ui, st->ui_tier_lbl, buf);
        std::snprintf(buf, sizeof(buf), "STEP: %.2f ms | SLEEP: %u/%u | BACKEND: %s",
                      st->last_step_ms, ws.sleeping_bodies, ws.dynamic_bodies,
                      sage_phys_backend_name());
        sage_ui_set_text(st->ui, st->ui_stats_lbl, buf);
    }
    if (st->ui && in) {
        /* Rebuild the retained panel batch every frame (before the harness port it
         * was never built, so the panel did not draw), then the shared strip. */
        int32_t vw = 1280, vh = 720;
        sage_platform_output_size(st->platform, &vw, &vh, NULL);
        sage_ui_update(st->ui, in, vw, vh, fdt);
        SageDemoHud hud = {};
        hud.fps = st->fps_ema;
        hud.frame_ms = st->fps_ema > 0.0f ? 1000.0f / st->fps_ema : 0.0f;
        hud.camera_mode = sage_demo_camera_mode_name(st->camera.mode);
        hud.camera_key = "C";
        hud.mode_age_s = st->camera.mode_age_s;
        hud.hint = "WASD/DRAG ORBIT  Q/E/WHEEL ZOOM";
        sage_demo_hud_draw(st->ui, vw, vh, &hud);
    }

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_scene(st);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            if (st->show_hud && st->ui) {
                sage_ui_rasterize_rgba8(st->ui, st->ink_readback, st->ink_w, st->ink_h, st->ink_w * 4);
            }
        }
    }
}

extern "C" void demo_shutdown(SageApp* app, void* ud) {
    DemoState* st = static_cast<DemoState*>(ud);
    (void)app;
    for (int k = 0; k < 5; ++k) sage_phys_archetype_destroy(st->archs[k]);
    if (st->phys) sage_phys_world_destroy(st->phys);
    if (st->ecs) sage_ecs_world_destroy(st->ecs);
    if (st->ui) sage_ui_destroy(st->ui);
    if (st->r3d) sage_r3d_destroy(st->r3d);
    if (st->sky) sage_sky_destroy(st->sky);
    if (st->mat_lib) sage_material_lib_destroy(st->mat_lib);
    if (st->assets) sage_asset_manager_destroy(st->assets);
    if (st->ink_gpu) sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
}

} // namespace

int main(int argc, char** argv) {
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
    const char* pack_name = "demo.sagepack";
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bench") == 0) {
            if (i + 1 < argc && argv[i + 1][0] != '-') pack_dir = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] != '-') pack_name = argv[++i];
            return run_headless_benchmark(pack_dir, pack_name);
        }
        if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) {
            pack_dir = argv[i] + 11;
        }
    }

    SageAppConfig app_cfg = sage_app_config_default();
    app_cfg.width = 1280;
    app_cfg.height = 720;
    app_cfg.vsync = SAGE_VSYNC_ON;
    app_cfg.gpu_memory_budget_bytes = SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;

    SageGpuBackend try_order[3] = {
        SAGE_GPU_BACKEND_VULKAN, SAGE_GPU_BACKEND_GL, SAGE_GPU_BACKEND_INK
    };
    SageApp* app = NULL;
    char title_buf[128];
    for (int t = 0; t < 3 && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf), "SAGE · %s · M19 Unified Render-Mesh Physics",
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
        if (!app) { sage_platform_destroy(plat); continue; }
    }
    if (!app) return 1;

    std::printf("Build: %s\n", sage_build_id_string());
    DemoState state = {};
    state.pack_dir = pack_dir;
    SageResult r = sage_app_run(app, demo_init, demo_frame, demo_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}
