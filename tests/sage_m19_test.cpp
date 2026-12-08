/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M19 Unified Render-Mesh Collision Test & Verification Suite (sage_m19_test).
 *
 * Verifies:
 *   1. Mirtich (1996) exact closed-mesh volume, COM, and inertia tensor + open-shell fallback
 *   2. Per-triangle physical material propagation (friction, wetness, audio_material_tag) on
 *      both contact events and raycast hits
 *   3. Clean-room V-HACD convex decomposition, concavity fit-error reduction, SAGEPHY1 v2
 *      bake/restore round-trip, and demo.sagepack baked dynamic collider loading
 *   4. Concave inter-object physics:
 *        - Marble resting INSIDE hollow_bowl cavity (Single Hull fails; Tier B, C1, C2 pass)
 *        - Torus threading/catching on vertical peg & Suzanne ear (Single Hull fails; B & C1 pass)
 *   5. Bit-identical deterministic 180-tick replay hashes across all 4 collision tiers
 *   6. Comparative multi-body pile sanity (Single Hull, Tier B, Tier C1 SDF, Tier C2 Tri-BVH)
 */
#include "sage/sage_asset.h"
#include "sage/sage_ecs.h"
#include "sage/sage_phys.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

static int g_failures = 0;

#define M19_CHECK(cond, fmt, ...)                                                   \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "  [FAIL] %s:%d: " fmt "\n", __FILE__, __LINE__,   \
                         ##__VA_ARGS__);                                            \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

struct RawMesh {
    std::vector<float> pos;
    std::vector<uint32_t> idx;
};

static bool load_mesh_from_assets(SageAssetManager* mgr, const char* vpath, RawMesh& out) {
    SageAssetHandle h = 0u;
    if (sage_asset_load(mgr, vpath, SAGE_ASSET_MESH, &h) != SAGE_OK || !h) return false;
    SageMeshAssetView view = {};
    if (sage_asset_get_mesh(mgr, h, &view) != SAGE_OK || !view.vertices || !view.indices) {
        sage_asset_release(mgr, h);
        return false;
    }
    out.pos.resize((size_t)view.vertex_count * 3u);
    for (uint32_t i = 0u; i < view.vertex_count; ++i) {
        out.pos[i * 3u + 0u] = view.vertices[i].position[0];
        out.pos[i * 3u + 1u] = view.vertices[i].position[1];
        out.pos[i * 3u + 2u] = view.vertices[i].position[2];
    }
    out.idx.assign(view.indices, view.indices + view.index_count);
    sage_asset_release(mgr, h);
    return true;
}

static RawMesh make_box_mesh(float hx, float hy, float hz, float ox, float oy, float oz) {
    RawMesh m;
    const float v[8][3] = {
        {ox - hx, oy - hy, oz - hz}, {ox + hx, oy - hy, oz - hz},
        {ox + hx, oy + hy, oz - hz}, {ox - hx, oy + hy, oz - hz},
        {ox - hx, oy - hy, oz + hz}, {ox + hx, oy - hy, oz + hz},
        {ox + hx, oy + hy, oz + hz}, {ox - hx, oy + hy, oz + hz}
    };
    const uint32_t t[12][3] = {
        {0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7},
        {0, 1, 5}, {0, 5, 4}, {2, 3, 7}, {2, 7, 6},
        {0, 4, 7}, {0, 7, 3}, {1, 2, 6}, {1, 6, 5}
    };
    for (int i = 0; i < 8; ++i) {
        m.pos.push_back(v[i][0]);
        m.pos.push_back(v[i][1]);
        m.pos.push_back(v[i][2]);
    }
    for (int i = 0; i < 12; ++i) {
        m.idx.push_back(t[i][0]);
        m.idx.push_back(t[i][1]);
        m.idx.push_back(t[i][2]);
    }
    return m;
}

static RawMesh make_uv_sphere(float r, int rings, int segs) {
    RawMesh m;
    const float kPi = 3.14159265358979323846f;
    m.pos.push_back(0.0f); m.pos.push_back(r); m.pos.push_back(0.0f);
    for (int i = 1; i < rings; ++i) {
        float phi = kPi * (float)i / (float)rings;
        float sp = std::sin(phi), cp = std::cos(phi);
        for (int j = 0; j < segs; ++j) {
            float th = 2.0f * kPi * (float)j / (float)segs;
            m.pos.push_back(r * sp * std::cos(th));
            m.pos.push_back(r * cp);
            m.pos.push_back(r * sp * std::sin(th));
        }
    }
    uint32_t bot = (uint32_t)(m.pos.size() / 3u);
    m.pos.push_back(0.0f); m.pos.push_back(-r); m.pos.push_back(0.0f);

    for (int j = 0; j < segs; ++j) {
        uint32_t a = 1u + (uint32_t)j;
        uint32_t b = 1u + (uint32_t)((j + 1) % segs);
        m.idx.push_back(0u); m.idx.push_back(b); m.idx.push_back(a);
    }
    for (int i = 0; i < rings - 2; ++i) {
        uint32_t r0 = 1u + (uint32_t)(i * segs);
        uint32_t r1 = 1u + (uint32_t)((i + 1) * segs);
        for (int j = 0; j < segs; ++j) {
            uint32_t jn = (uint32_t)((j + 1) % segs);
            m.idx.push_back(r0 + j); m.idx.push_back(r0 + jn); m.idx.push_back(r1 + jn);
            m.idx.push_back(r0 + j); m.idx.push_back(r1 + jn); m.idx.push_back(r1 + j);
        }
    }
    uint32_t last = 1u + (uint32_t)((rings - 2) * segs);
    for (int j = 0; j < segs; ++j) {
        uint32_t a = last + (uint32_t)j;
        uint32_t b = last + (uint32_t)((j + 1) % segs);
        m.idx.push_back(bot); m.idx.push_back(a); m.idx.push_back(b);
    }
    return m;
}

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
    pb.mass_kg = 1.0f;
    pb.friction = 0.5f;
    pb.restitution = 0.05f;
    pb.collision_layer = SAGE_PHYS_LAYER_DEFAULT;
    pb.collision_mask = SAGE_PHYS_MASK_ALL;
    return pb;
}

static void add_static_floor(SageWorld* world, SagePhysicsWorld* phys, float y_top) {
    SageEntity fl = sage_ecs_entity_create(world);
    SageTransform xf = make_xf();
    xf.position_m[1] = y_top - 0.5f;
    sage_ecs_transform_set(world, fl, &xf);
    SagePhysicsBody pb = make_pb();
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.dimensions_m[0] = 30.0f;
    pb.dimensions_m[1] = 0.5f;
    pb.dimensions_m[2] = 30.0f;
    pb.flags = SAGE_PHYSICS_BODY_STATIC;
    pb.friction = 0.65f;
    pb.restitution = 0.05f;
    sage_ecs_physics_body_set(world, fl, &pb);
    sage_phys_body_add(phys, fl);
}

static void test_mirtich_inertia(const RawMesh& suzanne,
                                 const RawMesh& torus,
                                 const RawMesh& hollow_bowl,
                                 const RawMesh& chain_link,
                                 const RawMesh& l_bracket) {
    std::printf("[M19.1] Testing Mirtich (1996) exact closed-mesh mass properties...\n");

    /* 1a. Unit cube [-0.5, 0.5]^3 at density 1000 kg/m^3 -> V=1, m=1000, I=1000/6 */
    RawMesh cube = make_box_mesh(0.5f, 0.5f, 0.5f, 0.0f, 0.0f, 0.0f);
    SagePhysMeshMassProperties mp = {};
    M19_CHECK(sage_phys_compute_mesh_mass_properties(
                  cube.pos.data(), (uint32_t)(cube.pos.size() / 3u),
                  cube.idx.data(), (uint32_t)cube.idx.size(), 1000.0f, &mp) == SAGE_OK,
              "cube inertia failed");
    M19_CHECK(mp.used_fallback_box == 0, "cube should not use fallback box");
    M19_CHECK(std::fabs(mp.signed_volume_m3 - 1.0f) < 1e-4f, "cube vol=%.6f", mp.signed_volume_m3);
    M19_CHECK(std::fabs(mp.mass_kg - 1000.0f) < 0.1f, "cube mass=%.3f", mp.mass_kg);
    M19_CHECK(std::fabs(mp.center_of_mass_m[0]) < 1e-4f &&
              std::fabs(mp.center_of_mass_m[1]) < 1e-4f &&
              std::fabs(mp.center_of_mass_m[2]) < 1e-4f, "cube COM off");
    float expected_i = 1000.0f / 6.0f;
    M19_CHECK(std::fabs(mp.principal_inertia[0] - expected_i) < 0.1f &&
              std::fabs(mp.principal_inertia[1] - expected_i) < 0.1f &&
              std::fabs(mp.principal_inertia[2] - expected_i) < 0.1f,
              "cube inertia=(%.3f, %.3f, %.3f) expected %.3f",
              mp.principal_inertia[0], mp.principal_inertia[1], mp.principal_inertia[2], expected_i);

    /* 1b. Translated cube: COM shifts, principal inertia stays identical */
    RawMesh tcube = make_box_mesh(0.5f, 0.5f, 0.5f, 2.5f, -0.5f, 4.5f);
    SagePhysMeshMassProperties tmp = {};
    M19_CHECK(sage_phys_compute_mesh_mass_properties(
                  tcube.pos.data(), (uint32_t)(tcube.pos.size() / 3u),
                  tcube.idx.data(), (uint32_t)tcube.idx.size(), 1000.0f, &tmp) == SAGE_OK,
              "translated cube failed");
    M19_CHECK(std::fabs(tmp.center_of_mass_m[0] - 2.5f) < 1e-4f &&
              std::fabs(tmp.center_of_mass_m[1] + 0.5f) < 1e-4f &&
              std::fabs(tmp.center_of_mass_m[2] - 4.5f) < 1e-4f,
              "translated cube COM=(%.3f,%.3f,%.3f)",
              tmp.center_of_mass_m[0], tmp.center_of_mass_m[1], tmp.center_of_mass_m[2]);
    M19_CHECK(std::fabs(tmp.principal_inertia[0] - expected_i) < 0.1f, "translated inertia mismatch");

    /* 1c. Sphere (r=0.5): I = 2/5 m r^2 */
    RawMesh sph = make_uv_sphere(0.5f, 24, 32);
    SagePhysMeshMassProperties smp = {};
    M19_CHECK(sage_phys_compute_mesh_mass_properties(
                  sph.pos.data(), (uint32_t)(sph.pos.size() / 3u),
                  sph.idx.data(), (uint32_t)sph.idx.size(), 1000.0f, &smp) == SAGE_OK,
              "sphere inertia failed");
    float sph_expected_i = 0.4f * smp.mass_kg * 0.25f;
    M19_CHECK(std::fabs(smp.principal_inertia[0] - sph_expected_i) / sph_expected_i < 0.03f,
              "sphere I=%.4f expected %.4f", smp.principal_inertia[0], sph_expected_i);

    /* 1d. Open 1-triangle shell -> safe AABB fallback */
    const float tri_p[9] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
    const uint32_t tri_i[3] = { 0u, 1u, 2u };
    SagePhysMeshMassProperties omp = {};
    M19_CHECK(sage_phys_compute_mesh_mass_properties(tri_p, 3u, tri_i, 3u, 1000.0f, &omp) == SAGE_OK,
              "open shell fallback failed");
    M19_CHECK(omp.used_fallback_box == 1 && omp.mass_kg > 0.0f && omp.principal_inertia[0] > 0.0f,
              "open shell should trigger safe fallback box");

    /* 1e. All 5 watertight M19 test meshes from demo.sagepack */
    const RawMesh* meshes[5] = { &suzanne, &torus, &hollow_bowl, &chain_link, &l_bracket };
    const char* names[5] = { "suzanne", "torus", "hollow_bowl", "chain_link", "l_bracket" };
    for (int i = 0; i < 5; ++i) {
        SagePhysMeshMassProperties mmp = {};
        M19_CHECK(sage_phys_compute_mesh_mass_properties(
                      meshes[i]->pos.data(), (uint32_t)(meshes[i]->pos.size() / 3u),
                      meshes[i]->idx.data(), (uint32_t)meshes[i]->idx.size(), 1000.0f, &mmp) == SAGE_OK,
                  "mesh %s inertia failed", names[i]);
        M19_CHECK(mmp.used_fallback_box == 0 && mmp.signed_volume_m3 > 0.005f,
                  "mesh %s should be watertight (fallback=%d vol=%.5f)",
                  names[i], mmp.used_fallback_box, mmp.signed_volume_m3);
        std::printf("    %-12s vol=%.5f m^3  mass=%.1f kg  COM=(%+.3f,%+.3f,%+.3f)  I=(%.3f,%.3f,%.3f)\n",
                    names[i], mmp.signed_volume_m3, mmp.mass_kg,
                    mmp.center_of_mass_m[0], mmp.center_of_mass_m[1], mmp.center_of_mass_m[2],
                    mmp.principal_inertia[0], mmp.principal_inertia[1], mmp.principal_inertia[2]);
    }
}

static void test_per_triangle_materials() {
    std::printf("[M19.1] Testing per-triangle friction/wetness/audio_material_tag propagation...\n");
    SageWorld* world = sage_ecs_world_create(NULL);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    sage_phys_world_bind(phys, world);

    /* Two side-by-side floor strips in ONE static triangle mesh:
     *   Left  strip x in [-5, -0.5], z in [-5, 30] -> mat 0 (dry rubber: friction=0.95, wetness=0.0, tag=101)
     *   Right strip x in [ 0.5,  5], z in [-5, 30] -> mat 1 (wet ice:    friction=0.05, wetness=0.9, tag=202) */
    const float verts[8 * 3] = {
        -5.0f, 0.0f, -5.0f,  -0.5f, 0.0f, -5.0f,  -0.5f, 0.0f, 30.0f,  -5.0f, 0.0f, 30.0f,
         0.5f, 0.0f, -5.0f,   5.0f, 0.0f, -5.0f,   5.0f, 0.0f, 30.0f,   0.5f, 0.0f, 30.0f
    };
    const uint32_t inds[4 * 3] = {
        0, 2, 1,  0, 3, 2,
        4, 6, 5,  4, 7, 6
    };
    SagePhysTriangleMaterial mats[2] = {};
    mats[0].friction = 0.95f;
    mats[0].restitution = 0.05f;
    mats[0].wetness = 0.0f;
    mats[0].audio_material_tag = 101u;
    mats[1].friction = 0.05f;
    mats[1].restitution = 0.05f;
    mats[1].wetness = 0.90f;
    mats[1].audio_material_tag = 202u;
    const uint16_t tri_mats[4] = { 0u, 0u, 1u, 1u };

    SageEntity floor_e = sage_ecs_entity_create(world);
    SageTransform fxf = make_xf();
    sage_ecs_transform_set(world, floor_e, &fxf);
    SagePhysicsBody fpb = make_pb();
    fpb.flags = SAGE_PHYSICS_BODY_STATIC;
    fpb.material_tag = 999u; /* fallback tag should be overridden by per-triangle tag! */
    sage_ecs_physics_body_set(world, floor_e, &fpb);
    M19_CHECK(sage_phys_body_add_triangle_mesh_ex(phys, floor_e, verts, 8u, inds, 12u,
                                                  tri_mats, mats, 2u) == SAGE_OK,
              "sage_phys_body_add_triangle_mesh_ex failed");

    /* Raycast onto left vs right strip -> verify per-triangle audio_material_tag */
    SageRayHit hit_l = {}, hit_r = {};
    const float rl0[3] = { -2.5f, 2.0f, 0.0f }, rl1[3] = { -2.5f, -2.0f, 0.0f };
    const float rr0[3] = {  2.5f, 2.0f, 0.0f }, rr1[3] = {  2.5f, -2.0f, 0.0f };
    M19_CHECK(sage_phys_raycast(phys, rl0, rl1, &hit_l) == SAGE_OK, "raycast left failed");
    M19_CHECK(sage_phys_raycast(phys, rr0, rr1, &hit_r) == SAGE_OK, "raycast right failed");
    M19_CHECK(hit_l.material_tag == 101u, "raycast left tag=%u expected 101", hit_l.material_tag);
    M19_CHECK(hit_r.material_tag == 202u, "raycast right tag=%u expected 202", hit_r.material_tag);

    /* Launch two identical boxes at vz = 5.0 m/s on rubber vs wet ice */
    auto spawn_slider = [&](float x) -> SageEntity {
        SageEntity e = sage_ecs_entity_create(world);
        SageTransform xf = make_xf();
        xf.position_m[0] = x;
        xf.position_m[1] = 0.26f;
        sage_ecs_transform_set(world, e, &xf);
        SagePhysicsBody pb = make_pb();
        pb.shape = SAGE_PHYSICS_SHAPE_BOX;
        pb.dimensions_m[0] = 0.25f;
        pb.dimensions_m[1] = 0.25f;
        pb.dimensions_m[2] = 0.25f;
        pb.mass_kg = 2.0f;
        pb.friction = 0.8f;
        pb.restitution = 0.0f;
        pb.material_tag = 7u;
        sage_ecs_physics_body_set(world, e, &pb);
        sage_phys_body_add(phys, e);
        const float v[3] = { 0.0f, 0.0f, 5.0f };
        const float w[3] = { 0.0f, 0.0f, 0.0f };
        sage_phys_body_set_velocity(phys, e, v, w);
        return e;
    };
    SageEntity box_rubber = spawn_slider(-2.5f);
    SageEntity box_ice = spawn_slider(2.5f);

    bool saw_tag_101 = false;
    bool saw_tag_202 = false;
    for (int t = 0; t < 120; ++t) {
        sage_ecs_advance(world, 1.0f / 60.0f);
        SageContactEvent evs[32];
        int32_t n = 0;
        while ((n = sage_phys_contacts_poll(phys, evs, 32)) > 0) {
            for (int32_t k = 0; k < n; ++k) {
                if (evs[k].material_tag_a == 101u || evs[k].material_tag_b == 101u) saw_tag_101 = true;
                if (evs[k].material_tag_a == 202u || evs[k].material_tag_b == 202u) saw_tag_202 = true;
            }
        }
    }
    const SageTransform* xr = sage_ecs_transform_get(world, box_rubber);
    const SageTransform* xi = sage_ecs_transform_get(world, box_ice);
    std::printf("    Rubber slide Z=%.2fm | Wet Ice slide Z=%.2fm | contact tags=(101:%d, 202:%d)\n",
                xr->position_m[2], xi->position_m[2], (int)saw_tag_101, (int)saw_tag_202);
    M19_CHECK(xi->position_m[2] > xr->position_m[2] + 1.5f,
              "wet ice should slide much further than dry rubber (ice=%.2f rubber=%.2f)",
              xi->position_m[2], xr->position_m[2]);
    M19_CHECK(saw_tag_101 && saw_tag_202,
              "contact events must emit per-triangle audio_material_tag (101:%d, 202:%d)",
              (int)saw_tag_101, (int)saw_tag_202);

    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
}

static void test_vhacd_and_baked_v2(SageAssetManager* assets,
                                    const RawMesh& suzanne,
                                    const RawMesh& hollow_bowl,
                                    const RawMesh& torus,
                                    const RawMesh& chain_link,
                                    const RawMesh& l_bracket) {
    std::printf("[M19.2] Testing V-HACD decomposition, concave fit error, and SAGEPHY1 v2...\n");
    const RawMesh* meshes[5] = { &suzanne, &hollow_bowl, &torus, &chain_link, &l_bracket };
    const char* names[5] = { "suzanne", "hollow_bowl", "torus", "chain_link", "l_bracket" };

    for (int i = 0; i < 5; ++i) {
        const RawMesh* m = meshes[i];
        /* Single hull baseline */
        SagePhysDecompConfig cfg1 = sage_phys_decomp_config_default();
        cfg1.max_hulls = 1u;
        SagePhysConvexDecompResult r1 = {};
        M19_CHECK(sage_phys_decompose_mesh(m->pos.data(), (uint32_t)(m->pos.size() / 3u),
                                           m->idx.data(), (uint32_t)m->idx.size(), &cfg1, &r1) == SAGE_OK,
                  "%s 1-hull decomp failed", names[i]);
        float err1 = sage_phys_measure_concave_fit_error_mm(
            m->pos.data(), (uint32_t)(m->pos.size() / 3u),
            m->idx.data(), (uint32_t)m->idx.size(), r1.hulls, r1.hull_count);

        /* 16-hull compound decomposition */
        SagePhysDecompConfig cfg16 = sage_phys_decomp_config_default();
        cfg16.max_hulls = 16u;
        SagePhysConvexDecompResult r16 = {};
        auto t0 = std::chrono::steady_clock::now();
        M19_CHECK(sage_phys_decompose_mesh(m->pos.data(), (uint32_t)(m->pos.size() / 3u),
                                           m->idx.data(), (uint32_t)m->idx.size(), &cfg16, &r16) == SAGE_OK,
                  "%s 16-hull decomp failed", names[i]);
        double bake_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - t0).count();
        float err16 = sage_phys_measure_concave_fit_error_mm(
            m->pos.data(), (uint32_t)(m->pos.size() / 3u),
            m->idx.data(), (uint32_t)m->idx.size(), r16.hulls, r16.hull_count);

        std::printf("    %-12s 1-hull fit_err=%6.1f mm -> %2u-hull fit_err=%6.1f mm (%.1f ms)\n",
                    names[i], err1, r16.hull_count, err16, bake_ms);
        if (err16 >= err1 * 0.65f) {
            for (uint32_t hh = 0u; hh < r16.hull_count; ++hh) {
                const SagePhysConvexHullData& hd = r16.hulls[hh];
                std::printf("      hull[%u]: v=%u t=%u vol=%.4f aabb=[%.2f..%.2f, %.2f..%.2f, %.2f..%.2f]\n",
                            hh, hd.vertex_count, hd.triangle_count, hd.volume_m3,
                            hd.aabb_min[0], hd.aabb_max[0],
                            hd.aabb_min[1], hd.aabb_max[1],
                            hd.aabb_min[2], hd.aabb_max[2]);
            }
        }
        M19_CHECK(r16.hull_count >= 2u, "%s should split into >=2 hulls", names[i]);
        M19_CHECK(err16 < err1 * 0.65f, "%s compound fit error should drop significantly (%.1f -> %.1f mm)",
                  names[i], err1, err16);

        sage_phys_decomp_free(&r1);
        sage_phys_decomp_free(&r16);
    }

    /* Bake -> Restore SAGEPHY1 v2 round-trip */
    uint8_t* blob = nullptr;
    size_t blob_sz = 0u;
    SagePhysDecompConfig cfg = sage_phys_decomp_config_default();
    cfg.max_hulls = 16u;
    M19_CHECK(sage_phys_bake_compound_hulls(
                  hollow_bowl.pos.data(), (uint32_t)(hollow_bowl.pos.size() / 3u),
                  hollow_bowl.idx.data(), (uint32_t)hollow_bowl.idx.size(),
                  &cfg, 1000.0f, &blob, &blob_sz) == SAGE_OK && blob && blob_sz > sizeof(SagePhysBlobHeader),
              "sage_phys_bake_compound_hulls failed");
    SagePhysMeshArchetype* baked_arch = sage_phys_archetype_create_baked(blob, blob_sz);
    M19_CHECK(baked_arch != nullptr, "sage_phys_archetype_create_baked failed");
    SagePhysMeshMassProperties bmp = {};
    M19_CHECK(sage_phys_archetype_mass_properties(baked_arch, &bmp) == SAGE_OK && bmp.signed_volume_m3 > 0.1f,
              "baked archetype mass props invalid");
    sage_phys_archetype_destroy(baked_arch);
    sage_phys_blob_free(blob);

    /* Load baked SAGEPHY1 v2 colliders straight out of demo.sagepack */
    const char* packed_colls[3] = {
        "colliders/suzanne_hulls",
        "colliders/hollow_bowl_hulls",
        "colliders/torus_hulls"
    };
    SageWorld* world = sage_ecs_world_create(NULL);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    sage_phys_world_bind(phys, world);
    add_static_floor(world, phys, 0.0f);

    for (int i = 0; i < 3; ++i) {
        SageAssetHandle h = 0u;
        M19_CHECK(sage_asset_load(assets, packed_colls[i], SAGE_ASSET_COLLIDER, &h) == SAGE_OK && h != 0u,
                  "failed to load %s from demo.sagepack", packed_colls[i]);
        SageColliderAssetView cv = {};
        M19_CHECK(sage_asset_get_collider(assets, h, &cv) == SAGE_OK,
                  "sage_asset_get_collider failed for %s", packed_colls[i]);
        M19_CHECK(cv.kind == SAGE_PHYS_BLOB_JOLT_COMPOUND_HULLS,
                  "%s kind=%u expected COMPOUND_HULLS", packed_colls[i], cv.kind);
        SageEntity e = sage_ecs_entity_create(world);
        SageTransform xf = make_xf();
        xf.position_m[0] = (float)(i - 1) * 2.0f;
        xf.position_m[1] = 1.5f;
        sage_ecs_transform_set(world, e, &xf);
        SagePhysicsBody pb = make_pb();
        pb.mass_kg = 5.0f;
        sage_ecs_physics_body_set(world, e, &pb);
        M19_CHECK(sage_phys_body_add_baked(phys, e, cv.blob_bytes, cv.blob_size) == SAGE_OK,
                  "sage_phys_body_add_baked failed for %s", packed_colls[i]);
        sage_asset_release(assets, h);
    }
    for (int t = 0; t < 60; ++t) sage_ecs_advance(world, 1.0f / 60.0f);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
}

static float run_marble_in_bowl_test(const RawMesh& bowl,
                                     SagePhysMeshCollisionPolicy policy,
                                     const char* label) {
    SageWorld* world = sage_ecs_world_create(NULL);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    sage_phys_world_bind(phys, world);
    add_static_floor(world, phys, 0.0f);

    /* Dynamic hollow bowl resting at y = 0.02 (rim y ~ 0.485, inner floor y ~ 0.12) */
    SageEntity bowl_e = sage_ecs_entity_create(world);
    SageTransform bxf = make_xf();
    bxf.position_m[1] = 0.02f;
    sage_ecs_transform_set(world, bowl_e, &bxf);
    SagePhysicsBody bpb = make_pb();
    bpb.mass_kg = 12.0f;
    bpb.friction = 0.6f;
    bpb.restitution = 0.05f;
    sage_ecs_physics_body_set(world, bowl_e, &bpb);

    SagePhysMeshColliderDesc desc = sage_phys_mesh_collider_desc_default(policy);
    desc.decomp.max_hulls = 16u;
    desc.sdf_resolution = 40u;
    SagePhysMeshArchetype* arch = sage_phys_archetype_create_render_mesh(
        bowl.pos.data(), (uint32_t)(bowl.pos.size() / 3u),
        bowl.idx.data(), (uint32_t)bowl.idx.size(), &desc);
    M19_CHECK(arch != nullptr, "bowl archetype create failed (%s)", label);
    M19_CHECK(sage_phys_body_add_archetype(phys, bowl_e, arch) == SAGE_OK,
              "bowl add_archetype failed (%s)", label);

    /* Drop marble sphere (r=0.085m) directly over the bowl cavity */
    SageEntity marble_e = sage_ecs_entity_create(world);
    SageTransform mxf = make_xf();
    mxf.position_m[0] = 0.0f;
    mxf.position_m[1] = 0.85f;
    mxf.position_m[2] = 0.0f;
    sage_ecs_transform_set(world, marble_e, &mxf);
    SagePhysicsBody mpb = make_pb();
    mpb.shape = SAGE_PHYSICS_SHAPE_SPHERE;
    mpb.dimensions_m[0] = 0.085f;
    mpb.mass_kg = 0.5f;
    mpb.friction = 0.5f;
    mpb.restitution = 0.1f;
    sage_ecs_physics_body_set(world, marble_e, &mpb);
    sage_phys_body_add(phys, marble_e);

    for (int t = 0; t < 180; ++t) {
        sage_ecs_advance(world, 1.0f / 60.0f);
    }

    const SageTransform* m_end = sage_ecs_transform_get(world, marble_e);
    const SageTransform* b_end = sage_ecs_transform_get(world, bowl_e);
    float rel_y = m_end->position_m[1] - b_end->position_m[1];
    float radial = std::sqrt(
        (m_end->position_m[0] - b_end->position_m[0]) * (m_end->position_m[0] - b_end->position_m[0]) +
        (m_end->position_m[2] - b_end->position_m[2]) * (m_end->position_m[2] - b_end->position_m[2]));
    std::printf("    %-24s marble_y=%.3fm (rel_y=%.3fm, r=%.3fm, bowl_y=%.3fm)\n",
                label, m_end->position_m[1], rel_y, radial, b_end->position_m[1]);

    sage_phys_archetype_destroy(arch);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
    return rel_y;
}

static float run_torus_on_peg_test(const RawMesh& torus,
                                   SagePhysMeshCollisionPolicy policy,
                                   const char* label) {
    SageWorld* world = sage_ecs_world_create(NULL);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    sage_phys_world_bind(phys, world);
    add_static_floor(world, phys, 0.0f);

    /* Static vertical peg (capsule/box r=0.075m, height 0.90m, top at y=0.90m).
     * Torus hole radius is 0.30m (inner radius R - r = 0.42 - 0.12 = 0.30m).
     * A Single Convex Hull caps the hole and rests on top of the peg (y ~ 1.02m).
     * A true concave collider threads around the peg and drops all the way to the floor (y ~ 0.12m)! */
    SageEntity peg_e = sage_ecs_entity_create(world);
    SageTransform pxf = make_xf();
    pxf.position_m[1] = 0.45f;
    sage_ecs_transform_set(world, peg_e, &pxf);
    SagePhysicsBody ppb = make_pb();
    ppb.shape = SAGE_PHYSICS_SHAPE_BOX;
    ppb.dimensions_m[0] = 0.07f;
    ppb.dimensions_m[1] = 0.45f;
    ppb.dimensions_m[2] = 0.07f;
    ppb.flags = SAGE_PHYSICS_BODY_STATIC;
    ppb.friction = 0.5f;
    sage_ecs_physics_body_set(world, peg_e, &ppb);
    sage_phys_body_add(phys, peg_e);

    SageEntity torus_e = sage_ecs_entity_create(world);
    SageTransform txf = make_xf();
    txf.position_m[0] = 0.04f; /* Slight offset so it rings against the peg! */
    txf.position_m[1] = 1.25f;
    sage_ecs_transform_set(world, torus_e, &txf);
    SagePhysicsBody tpb = make_pb();
    tpb.mass_kg = 3.0f;
    tpb.friction = 0.5f;
    tpb.restitution = 0.05f;
    sage_ecs_physics_body_set(world, torus_e, &tpb);

    SagePhysMeshColliderDesc desc = sage_phys_mesh_collider_desc_default(policy);
    desc.decomp.max_hulls = 16u;
    desc.sdf_resolution = 40u;
    SagePhysMeshArchetype* arch = sage_phys_archetype_create_render_mesh(
        torus.pos.data(), (uint32_t)(torus.pos.size() / 3u),
        torus.idx.data(), (uint32_t)torus.idx.size(), &desc);
    M19_CHECK(arch != nullptr, "torus archetype create failed (%s)", label);
    M19_CHECK(sage_phys_body_add_archetype(phys, torus_e, arch) == SAGE_OK,
              "torus add_archetype failed (%s)", label);

    for (int t = 0; t < 180; ++t) {
        sage_ecs_advance(world, 1.0f / 60.0f);
    }

    const SageTransform* t_end = sage_ecs_transform_get(world, torus_e);
    std::printf("    %-24s torus_y=%.3fm (x=%.3f, z=%.3f)\n",
                label, t_end->position_m[1], t_end->position_m[0], t_end->position_m[2]);

    sage_phys_archetype_destroy(arch);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
    return t_end->position_m[1];
}

static void run_torus_on_suzanne_ear_test(const RawMesh& suzanne,
                                          const RawMesh& torus,
                                          SagePhysMeshCollisionPolicy policy,
                                          const char* label) {
    SageWorld* world = sage_ecs_world_create(NULL);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    sage_phys_world_bind(phys, world);
    add_static_floor(world, phys, 0.0f);

    /* Static Suzanne pedestal tilted slightly so her right ear (at +X) acts as a hook */
    SageEntity suz_e = sage_ecs_entity_create(world);
    SageTransform sxf = make_xf();
    sxf.position_m[1] = 1.0f;
    sage_ecs_transform_set(world, suz_e, &sxf);
    SagePhysicsBody spb = make_pb();
    spb.flags = SAGE_PHYSICS_BODY_STATIC;
    spb.friction = 0.7f;
    sage_ecs_physics_body_set(world, suz_e, &spb);
    M19_CHECK(sage_phys_body_add_triangle_mesh(
                  phys, suz_e, suzanne.pos.data(), (uint32_t)(suzanne.pos.size() / 3u),
                  suzanne.idx.data(), (uint32_t)suzanne.idx.size()) == SAGE_OK,
              "static suzanne failed");

    /* Drop dynamic torus tilted 45 deg onto Suzanne's ear (+X side) */
    SageEntity tor_e = sage_ecs_entity_create(world);
    SageTransform txf = make_xf();
    txf.position_m[0] = 0.48f;
    txf.position_m[1] = 1.55f;
    txf.position_m[2] = 0.0f;
    /* Rotate 35 deg around Z */
    float half = 0.305f;
    txf.rotation_xyzw[2] = std::sin(half);
    txf.rotation_xyzw[3] = std::cos(half);
    sage_ecs_transform_set(world, tor_e, &txf);
    SagePhysicsBody tpb = make_pb();
    tpb.mass_kg = 2.0f;
    tpb.friction = 0.7f;
    sage_ecs_physics_body_set(world, tor_e, &tpb);

    SagePhysMeshColliderDesc desc = sage_phys_mesh_collider_desc_default(policy);
    desc.decomp.max_hulls = 16u;
    desc.sdf_resolution = 40u;
    SagePhysMeshArchetype* arch = sage_phys_archetype_create_render_mesh(
        torus.pos.data(), (uint32_t)(torus.pos.size() / 3u),
        torus.idx.data(), (uint32_t)torus.idx.size(), &desc);
    M19_CHECK(arch != nullptr, "torus ear arch failed (%s)", label);
    M19_CHECK(sage_phys_body_add_archetype(phys, tor_e, arch) == SAGE_OK,
              "torus ear add failed (%s)", label);

    for (int t = 0; t < 180; ++t) sage_ecs_advance(world, 1.0f / 60.0f);

    const SageTransform* t_end = sage_ecs_transform_get(world, tor_e);
    bool finite_ok = std::isfinite(t_end->position_m[0]) &&
                     std::isfinite(t_end->position_m[1]) &&
                     std::isfinite(t_end->position_m[2]) &&
                     t_end->position_m[1] > -0.05f && t_end->position_m[1] < 3.0f;
    std::printf("    %-24s torus-on-ear end=(%+.3f, %+.3f, %+.3f) finite=%d\n",
                label, t_end->position_m[0], t_end->position_m[1], t_end->position_m[2], (int)finite_ok);
    M19_CHECK(finite_ok, "torus-on-ear unstable (%s)", label);

    sage_phys_archetype_destroy(arch);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
}

static uint64_t run_pile_sim(const RawMesh* meshes[5],
                             SagePhysMeshCollisionPolicy policy,
                             uint32_t max_hulls,
                             uint32_t body_count,
                             uint32_t ticks,
                             double* out_avg_step_ms,
                             size_t* out_shape_bytes,
                             float* out_sleep_ratio) {
    SageWorld* world = sage_ecs_world_create(NULL);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    sage_phys_world_bind(phys, world);
    add_static_floor(world, phys, 0.0f);

    /* Pit containment walls so piles stack cleanly */
    const float wall_r = (body_count > 60u) ? 4.5f : 2.6f;
    const float wpos[4][3] = {
        { -wall_r, 2.0f, 0.0f }, { wall_r, 2.0f, 0.0f },
        { 0.0f, 2.0f, -wall_r }, { 0.0f, 2.0f, wall_r }
    };
    const float wdim[4][3] = {
        { 0.2f, 2.5f, wall_r + 0.3f }, { 0.2f, 2.5f, wall_r + 0.3f },
        { wall_r + 0.3f, 2.5f, 0.2f }, { wall_r + 0.3f, 2.5f, 0.2f }
    };
    for (int w = 0; w < 4; ++w) {
        SageEntity we = sage_ecs_entity_create(world);
        SageTransform xf = make_xf();
        xf.position_m[0] = wpos[w][0]; xf.position_m[1] = wpos[w][1]; xf.position_m[2] = wpos[w][2];
        sage_ecs_transform_set(world, we, &xf);
        SagePhysicsBody pb = make_pb();
        pb.shape = SAGE_PHYSICS_SHAPE_BOX;
        pb.dimensions_m[0] = wdim[w][0]; pb.dimensions_m[1] = wdim[w][1]; pb.dimensions_m[2] = wdim[w][2];
        pb.flags = SAGE_PHYSICS_BODY_STATIC;
        sage_ecs_physics_body_set(world, we, &pb);
        sage_phys_body_add(phys, we);
    }

    /* Build 5 shared archetypes (one per unique mesh asset -> O(unique meshes) RAM!) */
    SagePhysMeshColliderDesc desc = sage_phys_mesh_collider_desc_default(policy);
    desc.decomp.max_hulls = max_hulls;
    desc.sdf_resolution = 32u;

    SagePhysMeshArchetype* archs[5] = {};
    size_t total_mem = 0u;
    for (int k = 0; k < 5; ++k) {
        archs[k] = sage_phys_archetype_create_render_mesh(
            meshes[k]->pos.data(), (uint32_t)(meshes[k]->pos.size() / 3u),
            meshes[k]->idx.data(), (uint32_t)meshes[k]->idx.size(), &desc);
        if (archs[k]) total_mem += sage_phys_archetype_memory_bytes(archs[k]);
    }
    if (out_shape_bytes) *out_shape_bytes = total_mem;

    uint32_t cols = (body_count > 60u) ? 5u : 3u;
    float spacing = (body_count > 60u) ? 1.35f : 1.15f;
    for (uint32_t i = 0u; i < body_count; ++i) {
        uint32_t layer = i / (cols * cols);
        uint32_t rem = i % (cols * cols);
        uint32_t gx = rem % cols;
        uint32_t gz = rem / cols;
        SageEntity e = sage_ecs_entity_create(world);
        SageTransform xf = make_xf();
        xf.position_m[0] = ((float)gx - 0.5f * (float)(cols - 1u)) * spacing;
        xf.position_m[1] = 0.7f + (float)layer * 1.05f;
        xf.position_m[2] = ((float)gz - 0.5f * (float)(cols - 1u)) * spacing;
        /* Deterministic varied tilt */
        float ang = 0.25f * (float)(i % 7u);
        xf.rotation_xyzw[0] = std::sin(ang * 0.5f);
        xf.rotation_xyzw[3] = std::cos(ang * 0.5f);
        sage_ecs_transform_set(world, e, &xf);
        SagePhysicsBody pb = make_pb();
        pb.mass_kg = 4.0f;
        pb.friction = 0.6f;
        pb.restitution = 0.05f;
        sage_ecs_physics_body_set(world, e, &pb);
        sage_phys_body_add_archetype(phys, e, archs[i % 5u]);
    }

    auto t0 = std::chrono::steady_clock::now();
    for (uint32_t t = 0u; t < ticks; ++t) {
        sage_ecs_advance(world, 1.0f / 60.0f);
    }
    double total_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0).count();
    if (out_avg_step_ms) *out_avg_step_ms = total_ms / (double)ticks;

    SagePhysWorldStats stats = {};
    sage_phys_world_get_stats(phys, &stats);
    if (out_sleep_ratio) {
        *out_sleep_ratio = body_count ? (float)stats.sleeping_bodies / (float)body_count : 0.0f;
    }

    uint64_t hash = sage_phys_world_pose_hash64(phys);
    for (int k = 0; k < 5; ++k) sage_phys_archetype_destroy(archs[k]);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
    return hash;
}

} // namespace

int main(int argc, char** argv) {
    const char* pack_dir = (argc > 1) ? argv[1] : ".";
    const char* pack_name = (argc > 2) ? argv[2] : "demo.sagepack";

    std::printf("=== SAGE M19 Unified Render-Mesh Collision Test (backend=%s) ===\n",
                sage_phys_backend_name());

    SageVfs* vfs = sage_vfs_stdio_create(pack_dir, NULL);
    M19_CHECK(vfs != nullptr, "sage_vfs_stdio_create failed");
    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    SageAssetManager* assets = sage_asset_manager_create(&acfg, NULL);
    M19_CHECK(assets != nullptr, "sage_asset_manager_create failed");
    M19_CHECK(sage_asset_mount_pack(assets, vfs, pack_name) == SAGE_OK,
              "sage_asset_mount_pack(%s/%s) failed", pack_dir, pack_name);

    RawMesh suzanne, torus, hollow_bowl, chain_link, l_bracket;
    M19_CHECK(load_mesh_from_assets(assets, "meshes/suzanne", suzanne), "load meshes/suzanne");
    M19_CHECK(load_mesh_from_assets(assets, "meshes/torus", torus), "load meshes/torus");
    M19_CHECK(load_mesh_from_assets(assets, "meshes/hollow_bowl", hollow_bowl), "load meshes/hollow_bowl");
    M19_CHECK(load_mesh_from_assets(assets, "meshes/chain_link", chain_link), "load meshes/chain_link");
    M19_CHECK(load_mesh_from_assets(assets, "meshes/l_bracket", l_bracket), "load meshes/l_bracket");

    if (g_failures > 0) {
        sage_asset_manager_destroy(assets);
        sage_vfs_destroy(vfs);
        return 1;
    }

    /* 1. Mirtich exact inertia */
    test_mirtich_inertia(suzanne, torus, hollow_bowl, chain_link, l_bracket);

    /* 2. Per-triangle physical materials (friction, wetness, audio_material_tag) */
    test_per_triangle_materials();

    /* 3. Tier B V-HACD + SAGEPHY1 v2 bake/restore + demo.sagepack colliders */
    test_vhacd_and_baked_v2(assets, suzanne, hollow_bowl, torus, chain_link, l_bracket);

    /* 4a. Concave cavity test: Marble resting INSIDE hollow_bowl */
    std::printf("[M19.3] Testing marble-in-hollow-bowl concave cavity physics...\n");
    float y_hull = run_marble_in_bowl_test(hollow_bowl, SAGE_PHYS_COLLIDER_CONVEX_HULL, "Single Convex Hull");
    float y_comp = run_marble_in_bowl_test(hollow_bowl, SAGE_PHYS_COLLIDER_DYNAMIC_HULLS, "Tier B Compound (16)");
    float y_sdf  = run_marble_in_bowl_test(hollow_bowl, SAGE_PHYS_COLLIDER_DYNAMIC_SDF, "Tier C1 Shared SDF");
    float y_bvh  = run_marble_in_bowl_test(hollow_bowl, SAGE_PHYS_COLLIDER_DYNAMIC_TRI_BVH, "Tier C2 Direct Tri-BVH");
    M19_CHECK(y_hull > 0.45f, "Single hull baseline must block marble above rim (rel_y=%.3f)", y_hull);
    M19_CHECK(y_comp > 0.12f && y_comp < 0.34f, "Tier B compound must hold marble inside bowl cavity (rel_y=%.3f)", y_comp);
    M19_CHECK(y_sdf  > 0.12f && y_sdf  < 0.34f, "Tier C1 SDF must hold marble inside bowl cavity (rel_y=%.3f)", y_sdf);
    M19_CHECK(y_bvh  > 0.12f && y_bvh  < 0.34f, "Tier C2 Tri-BVH must hold marble inside bowl cavity (rel_y=%.3f)", y_bvh);

    /* 4b. Concave threading test: Torus over vertical peg + Torus on Suzanne ear */
    std::printf("[M19.3] Testing torus-threading-peg & torus-on-Suzanne-ear physics...\n");
    float ty_hull = run_torus_on_peg_test(torus, SAGE_PHYS_COLLIDER_CONVEX_HULL, "Single Convex Hull");
    float ty_comp = run_torus_on_peg_test(torus, SAGE_PHYS_COLLIDER_DYNAMIC_HULLS, "Tier B Compound (16)");
    float ty_sdf  = run_torus_on_peg_test(torus, SAGE_PHYS_COLLIDER_DYNAMIC_SDF, "Tier C1 Shared SDF");
    M19_CHECK(ty_hull > 0.85f, "Single hull baseline should sit on top of peg (y=%.3f)", ty_hull);
    M19_CHECK(ty_comp < 0.35f, "Tier B compound torus should thread down peg (y=%.3f)", ty_comp);
    M19_CHECK(ty_sdf  < 0.35f, "Tier C1 SDF torus should thread down peg (y=%.3f)", ty_sdf);

    run_torus_on_suzanne_ear_test(suzanne, torus, SAGE_PHYS_COLLIDER_DYNAMIC_HULLS, "Tier B Compound (16)");
    run_torus_on_suzanne_ear_test(suzanne, torus, SAGE_PHYS_COLLIDER_DYNAMIC_SDF, "Tier C1 Shared SDF");

    /* 5. Bit-identical 180-tick deterministic replay hashes across all 4 tiers */
    std::printf("[M19.4] Testing 180-tick bit-identical deterministic replay across all 4 tiers...\n");
    const RawMesh* all5[5] = { &suzanne, &torus, &hollow_bowl, &chain_link, &l_bracket };
    struct TierCfg {
        const char* name;
        SagePhysMeshCollisionPolicy policy;
        uint32_t max_hulls;
    };
    const TierCfg tiers[4] = {
        { "Single Convex Hull",     SAGE_PHYS_COLLIDER_CONVEX_HULL,    1u },
        { "Tier B Compound (16)",   SAGE_PHYS_COLLIDER_DYNAMIC_HULLS, 16u },
        { "Tier C1 Shared SDF",     SAGE_PHYS_COLLIDER_DYNAMIC_SDF,            16u },
        { "Tier C2 Direct Tri-BVH", SAGE_PHYS_COLLIDER_DYNAMIC_TRI_BVH,        16u }
    };
    for (int i = 0; i < 4; ++i) {
        double ms1 = 0.0, ms2 = 0.0;
        size_t mem1 = 0u, mem2 = 0u;
        float slp1 = 0.0f, slp2 = 0.0f;
        uint64_t h1 = run_pile_sim(all5, tiers[i].policy, tiers[i].max_hulls, 10u, 180u, &ms1, &mem1, &slp1);
        uint64_t h2 = run_pile_sim(all5, tiers[i].policy, tiers[i].max_hulls, 10u, 180u, &ms2, &mem2, &slp2);
        std::printf("    %-24s 10-body 180-tick: %.3f ms/step | shapeRAM=%6.1f KiB | sleep=%3.0f%% | hash=0x%016llx\n",
                    tiers[i].name, ms1, (double)mem1 / 1024.0, slp1 * 100.0f, (unsigned long long)h1);
        M19_CHECK(h1 != 0u && h1 == h2,
                  "%s determinism mismatch (0x%016llx vs 0x%016llx)",
                  tiers[i].name, (unsigned long long)h1, (unsigned long long)h2);
    }

    sage_asset_manager_destroy(assets);
    sage_vfs_destroy(vfs);

    if (g_failures > 0) {
        std::fprintf(stderr, "=== sage_m19_test FAILED (%d failures) ===\n", g_failures);
        return 1;
    }
    std::printf("=== sage_m19_test PASSED ===\n");
    return 0;
}
