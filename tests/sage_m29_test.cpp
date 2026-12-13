/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_swe.h"
#include "sage/sage_fluid.h"
#include "sage/sage_stream.h"
#include "sage/sage_vfx.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

static int failures = 0;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static SageSweStats stats(SageSweWorld *w) {
    SageSweStats s{};
    CHECK(sage_swe_get_stats(w, &s) == SAGE_OK);
    return s;
}
static SageSweTileView view(SageSweWorld *w, int x = 0, int z = 0) {
    SageSweTileView v{};
    CHECK(sage_swe_tile_view(w, x, z, &v) == SAGE_OK);
    return v;
}
static std::vector<unsigned char> save(SageSweWorld *w) {
    std::vector<unsigned char> bytes(sage_swe_checkpoint_size(w));
    CHECK(sage_swe_checkpoint_write(w, bytes.data(), bytes.size()) == SAGE_OK);
    return bytes;
}
static void valid(SageSweWorld *w) {
    SageSweTileView v;
    for (unsigned t = 0; sage_swe_tile_at(w, t, &v) == SAGE_OK; ++t)
        for (size_t i = 0; i < (size_t)v.dims[0] * v.dims[1]; ++i) {
            CHECK(std::isfinite(v.depth_m[i]) && v.depth_m[i] >= 0);
            CHECK(std::isfinite(v.discharge_x[i]) && std::isfinite(v.discharge_z[i]));
        }
    auto s = stats(w);
    CHECK(std::abs(s.balance_error_m3) <
          1e-10 * std::max(1.0, s.initial_volume_m3 + s.rain_m3 + std::abs(s.boundary_net_m3)));
}
static void test_validation() {
    auto c = sage_swe_config_default();
    CHECK(sage_swe_config_validate(&c) == SAGE_OK);
    c.cfl = 0.5;
    CHECK(!sage_swe_create(&c, nullptr));
    c = sage_swe_config_default();
    c.dims[0] = 0;
    CHECK(sage_swe_config_validate(&c) == SAGE_ERR_LIMIT);
    c = sage_swe_config_default();
    c.boundary[0].mode = (SageSweBoundaryMode)99;
    CHECK(!sage_swe_create(&c, nullptr));
    c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 1;
    c.max_substeps = 1;
    auto *w = sage_swe_create(&c, nullptr);
    CHECK(w);
    double h = 1, v[2] = {2, 0}, bad = -1;
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, &bad, nullptr) == SAGE_ERR_ARGUMENT);
    CHECK(stats(w).retained_tiles == 0);
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, &h, v) == SAGE_OK);
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, &h, nullptr) == SAGE_ERR_BUSY);
    CHECK(sage_swe_step(w, -1) == SAGE_ERR_ARGUMENT);
    CHECK(sage_swe_step(w, std::numeric_limits<double>::quiet_NaN()) == SAGE_ERR_ARGUMENT);
    CHECK(sage_swe_step(w, 1) == SAGE_ERR_LIMIT);
    auto s = stats(w);
    CHECK(s.last_substeps == 1 && s.last_advanced_s > 0 && s.last_advanced_s < 1);
    CHECK(sage_swe_step(w, 0) == SAGE_OK && stats(w).last_advanced_s == 0);
    CHECK(sage_swe_set_sources(w, -1, 0, 0) == SAGE_ERR_ARGUMENT);
    CHECK(sage_swe_set_sources(w, 0, 10, 1) == SAGE_OK);
    for (int i = 0; i < 100; ++i)
        CHECK(sage_swe_step(w, 0.001) == SAGE_OK);
    valid(w);
    sage_swe_destroy(w);
    c.dims[0] = c.dims[1] = 1;
    w = sage_swe_create(&c, nullptr);
    h = 1e-12;
    CHECK(sage_swe_tile_add(w, -1, -1, nullptr, &h, nullptr) == SAGE_OK);
    CHECK(sage_swe_step(w, 1) == SAGE_OK);
    CHECK(view(w, -1, -1).depth_m[0] == h); // thin water survives
    SageSweSample sample;
    CHECK(sage_swe_sample(w, -0.5, -0.5, &sample) == SAGE_ERR_NOT_FOUND);
    valid(w);
    sage_swe_destroy(w);
}
static void test_export_overflow_is_atomic() {
    auto c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 1;
    c.density_kg_m3 = 1e308;
    auto *w = sage_swe_create(&c, nullptr);
    double depth = 2;
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, &depth, nullptr) == SAGE_OK);
    auto before = save(w);
    SageSweTransfer out{};
    CHECK(sage_swe_export(w, 0, 0, 0, 0, 2, &out) == SAGE_ERR_LIMIT);
    CHECK(out.id == 0 && save(w) == before);
    sage_swe_destroy(w);
}
static void test_rough_wet_dry() {
    auto c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 16;
    c.cell_size_m = 0.2;
    unsigned seed = 147;
    auto random = [&]() {
        seed = 1664525u * seed + 1013904223u;
        return (seed >> 8) / 16777216.0;
    };
    std::vector<double> b(256), h(256), v(512);
    for (int i = 0; i < 256; ++i) {
        b[i] = random();
        h[i] = random() < 0.5 ? 0 : random();
        v[2 * i] = 2 * random() - 1;
        v[2 * i + 1] = 2 * random() - 1;
    }
    auto *w = sage_swe_create(&c, nullptr);
    CHECK(sage_swe_tile_add(w, 0, 0, b.data(), h.data(), v.data()) == SAGE_OK);
    double initial = stats(w).volume_m3;
    for (int i = 0; i < 1000; ++i)
        CHECK(sage_swe_step(w, 0.01) == SAGE_OK);
    CHECK(std::abs(stats(w).volume_m3 - initial) / initial < 1e-4);
    valid(w);
    sage_swe_destroy(w);
    c.dims[0] = c.dims[1] = 1;
    c.rainfall_mps = 0.01;
    c.drainage_mps = 0.005;
    w = sage_swe_create(&c, nullptr);
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, nullptr, nullptr) == SAGE_OK);
    for (int i = 0; i < 100; ++i)
        CHECK(sage_swe_step(w, 0.01) == SAGE_OK);
    CHECK(std::abs(view(w).depth_m[0] - 0.005) < 1e-13);
    valid(w);
    sage_swe_destroy(w);
}
static void test_lake() {
    auto c = sage_swe_config_default();
    c.dims[0] = 32;
    c.dims[1] = 24;
    c.cell_size_m = 0.2;
    size_t n = c.dims[0] * c.dims[1];
    std::vector<double> b(n), h(n);
    for (unsigned z = 0; z < c.dims[1]; ++z)
        for (unsigned x = 0; x < c.dims[0]; ++x) {
            size_t i = x + c.dims[0] * z;
            b[i] = 0.4 * std::sin(x * 0.25) * std::cos(z * 0.3) +
                   1.4 * std::exp(-0.1 *
                                  ((int(x) - 16) * (int(x) - 16) + (int(z) - 12) * (int(z) - 12)));
            h[i] = std::max(0.0, 1 - b[i]);
        }
    auto *w = sage_swe_create(&c, nullptr);
    CHECK(sage_swe_tile_add(w, 0, 0, b.data(), h.data(), nullptr) == SAGE_OK);
    for (int i = 0; i < 1000; ++i)
        CHECK(sage_swe_step(w, 0.01) == SAGE_OK);
    auto v = view(w);
    double error = 0, speed = 0;
    for (size_t i = 0; i < n; ++i) {
        error = std::max(error, std::abs(v.depth_m[i] - h[i]));
        speed = std::max(speed, std::hypot(v.discharge_x[i], v.discharge_z[i]));
    }
    std::printf("lake: 1000 steps / 10 s, max depth error %.3g m, max discharge %.3g m2/s\n", error,
                speed);
    CHECK(error < 1e-4);
    CHECK(speed < 1e-10);
    valid(w);
    sage_swe_destroy(w);
}
static void test_dam_break() {
    auto c = sage_swe_config_default();
    c.dims[0] = 2000;
    c.dims[1] = 1;
    c.cell_size_m = 0.005;
    constexpr double cutoff = 1e-4; // 0.1 mm wetting front, applied to both solutions
    std::vector<double> h(c.dims[0]);
    for (unsigned i = 0; i < c.dims[0] / 2; ++i)
        h[i] = 1;
    auto *w = sage_swe_create(&c, nullptr);
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, h.data(), nullptr) == SAGE_OK);
    CHECK(sage_swe_step(w, 0.5) == SAGE_OK);
    auto v = view(w);
    double front = 5, l1 = 0, cref = std::sqrt(c.gravity_m_s2);
    for (unsigned x = 0; x < c.dims[0]; ++x) {
        if (v.depth_m[x] > cutoff)
            front = (x + 0.5) * c.cell_size_m;
        double xi = ((x + 0.5) * c.cell_size_m - 5) / 0.5;
        double exact =
            xi < -cref ? 1
                       : (xi > 2 * cref ? 0 : std::pow(2 * cref - xi, 2) / (9 * c.gravity_m_s2));
        l1 += std::abs(v.depth_m[x] - exact) * c.cell_size_m;
    }
    double reference = 5 + (2 * cref - 3 * std::sqrt(c.gravity_m_s2 * cutoff)) * 0.5;
    double relative = std::abs(front - reference) / (reference - 5);
    std::printf("Ritter dry dam: dx=%.3g m, t=0.5 s, h>%.1g m front %.5f / %.5f m, propagation "
                "error %.3f%%, L1 %.5g m2\n",
                c.cell_size_m, cutoff, front, reference, 100 * relative, l1);
    CHECK(relative < 0.05);
    CHECK(l1 < 0.03);
    valid(w);
    sage_swe_destroy(w);
}
static void test_tiling_and_budgets() {
    auto c = sage_swe_config_default();
    c.dims[0] = 16;
    c.dims[1] = 12;
    c.cell_size_m = 0.25;
    c.rainfall_mps = 0.002;
    c.drainage_mps = 0.0005;
    c.friction_per_s = 0.03;
    std::vector<double> b(32 * 12), h(32 * 12), vel(2 * 32 * 12), bt(16 * 12), ht(16 * 12),
        vt(2 * 16 * 12);
    for (int z = 0; z < 12; ++z)
        for (int x = 0; x < 32; ++x) {
            int i = x + 32 * z;
            b[i] = -0.01 * x + 0.025 * std::abs(z - 6);
            h[i] = x < 8 ? 0.8 : 0;
            vel[2 * i] = 0.2;
            vel[2 * i + 1] = 0;
        }
    auto *tiled = sage_swe_create(&c, nullptr);
    c.dims[0] = 32;
    auto *mono = sage_swe_create(&c, nullptr);
    CHECK(sage_swe_tile_add(mono, 0, 0, b.data(), h.data(), vel.data()) == SAGE_OK);
    for (int t = 0; t < 2; ++t) {
        for (int z = 0; z < 12; ++z)
            for (int x = 0; x < 16; ++x) {
                int i = x + 16 * z, j = x + 16 * t + 32 * z;
                bt[i] = b[j];
                ht[i] = h[j];
                vt[2 * i] = vel[2 * j];
                vt[2 * i + 1] = vel[2 * j + 1];
            }
        CHECK(sage_swe_tile_add(tiled, t, 0, bt.data(), ht.data(), vt.data()) == SAGE_OK);
    }
    for (int step = 0; step < 200; ++step) {
        CHECK(sage_swe_step(mono, 0.01) == SAGE_OK);
        CHECK(sage_swe_step(tiled, 0.01) == SAGE_OK);
    }
    double maxerr = 0;
    auto m = view(mono);
    for (int t = 0; t < 2; ++t) {
        auto v = view(tiled, t);
        for (int z = 0; z < 12; ++z)
            for (int x = 0; x < 16; ++x) {
                int i = x + 16 * z, j = x + 16 * t + 32 * z;
                maxerr = std::max(maxerr, std::abs(v.depth_m[i] - m.depth_m[j]));
                maxerr = std::max(maxerr, std::abs(v.discharge_x[i] - m.discharge_x[j]));
            }
    }
    std::printf("tile seam: monolithic/tiled max error %.3g, exchanged %.5g m3\n", maxerr,
                stats(tiled).tile_exchange_m3);
    CHECK(maxerr < 1e-12);
    CHECK(stats(tiled).tile_exchange_m3 > 0);
    auto s = stats(tiled);
    CHECK(std::abs(s.rain_m3 - 32 * 12 * 0.25 * 0.25 * 0.002 * 2) < 1e-11);
    CHECK(s.drained_m3 > 0);
    valid(mono);
    valid(tiled);
    // Unloading preserves the exact retained state; resume and save/load are deterministic.
    CHECK(sage_swe_tile_set_active(tiled, 1, 0, 0) == SAGE_OK);
    auto frozen = view(tiled, 1);
    std::vector<double> before(frozen.depth_m, frozen.depth_m + 16 * 12);
    for (int i = 0; i < 30; ++i)
        CHECK(sage_swe_step(tiled, 0.01) == SAGE_OK);
    CHECK(std::memcmp(before.data(), view(tiled, 1).depth_m, before.size() * sizeof(double)) == 0);
    auto bytes = save(tiled);
    auto *loaded = sage_swe_checkpoint_read(bytes.data(), bytes.size(), nullptr);
    CHECK(loaded);
    if (loaded) {
        CHECK(save(loaded) == bytes);
        CHECK(view(loaded, 1).active == 0);
        CHECK(sage_swe_tile_set_active(tiled, 1, 0, 1) == SAGE_OK);
        CHECK(sage_swe_tile_set_active(loaded, 1, 0, 1) == SAGE_OK);
        for (int i = 0; i < 50; ++i) {
            CHECK(sage_swe_step(tiled, 0.01) == SAGE_OK);
            CHECK(sage_swe_step(loaded, 0.01) == SAGE_OK);
        }
        CHECK(save(loaded) == save(tiled));
        valid(loaded);
        sage_swe_destroy(loaded);
    }
    bytes[bytes.size() / 2] ^= 1;
    CHECK(!sage_swe_checkpoint_read(bytes.data(), bytes.size(), nullptr));
    CHECK(!sage_swe_checkpoint_read(bytes.data(), bytes.size() - 1, nullptr));
    valid(tiled);
    sage_swe_destroy(tiled);
    sage_swe_destroy(mono);
}
static void test_sources_boundaries_and_transfer() {
    auto c = sage_swe_config_default();
    c.dims[0] = 24;
    c.dims[1] = 4;
    c.cell_size_m = 0.5;
    c.boundary[SAGE_SWE_WEST].mode = SAGE_SWE_STAGE;
    c.boundary[SAGE_SWE_WEST].surface_m = 0.5;
    c.boundary[SAGE_SWE_WEST].velocity_mps[0] = 0.6;
    c.boundary[SAGE_SWE_EAST].mode = SAGE_SWE_OUTFLOW;
    std::vector<double> bed(96), h(96, 0.1);
    for (int z = 0; z < 4; ++z)
        for (int x = 0; x < 24; ++x)
            bed[x + 24 * z] = -0.01 * x;
    auto *w = sage_swe_create(&c, nullptr);
    CHECK(sage_swe_tile_add(w, 0, 0, bed.data(), h.data(), nullptr) == SAGE_OK);
    for (int i = 0; i < 200; ++i)
        CHECK(sage_swe_step(w, 0.02) == SAGE_OK);
    CHECK(stats(w).boundary_net_m3 > 0);
    CHECK(view(w).discharge_x[12] > 0);
    valid(w);
    SageSweTransfer ticket{};
    double volume_before = stats(w).volume_m3;
    CHECK(sage_swe_export(w, 0, 0, 5, 1, 0.005, &ticket) == SAGE_OK);
    CHECK(ticket.id && ticket.mass_kg == 5);
    CHECK(std::abs(stats(w).volume_m3 - volume_before + 0.005) < 1e-12);
    auto bytes = save(w);
    auto *loaded = sage_swe_checkpoint_read(bytes.data(), bytes.size(), nullptr);
    CHECK(loaded);
    CHECK(sage_swe_return(w, ticket.id, 0, 0, 5, 1, nullptr) == SAGE_OK);
    CHECK(sage_swe_return(w, ticket.id, 0, 0, 5, 1, nullptr) == SAGE_ERR_NOT_FOUND);
    CHECK(std::abs(stats(w).volume_m3 - volume_before) < 1e-12);
    if (loaded) {
        CHECK(sage_swe_return(loaded, ticket.id, 0, 0, 5, 1, nullptr) == SAGE_OK);
        CHECK(save(w) == save(loaded));
        sage_swe_destroy(loaded);
    }
    CHECK(sage_swe_set_sources(w, 0, 100, 0) == SAGE_OK);
    CHECK(sage_swe_step(w, 0.01) == SAGE_OK);
    valid(w);
    sage_swe_destroy(w);
    // Complete drainage is bounded by available water, without negative depths.
    c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 1;
    c.drainage_mps = 100;
    w = sage_swe_create(&c, nullptr);
    double one = 1;
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, &one, nullptr) == SAGE_OK);
    CHECK(sage_swe_step(w, 0.1) == SAGE_OK);
    CHECK(stats(w).volume_m3 == 0 && stats(w).drained_m3 == 1);
    valid(w);
    sage_swe_destroy(w);
}
static void test_engine_adapters() {
    auto c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 16;
    c.cell_size_m = 0.5;
    auto *w = sage_swe_create(&c, nullptr);
    SageTerrainTile terrain{};
    terrain.grid_size = 17;
    terrain.cell_size_m = 8;
    for (int z = 0; z < 17; ++z)
        for (int x = 0; x < 17; ++x)
            terrain.heights[x + 17 * z] = 0.01f * x;
    CHECK(sage_terrain_seed_water(&terrain, w, 1) == SAGE_OK);
    auto v = view(w);
    CHECK(std::abs(v.bed_m[0] - 0.005) < 1e-8);
    CHECK(sage_terrain_seed_water(&terrain, w, 1) == SAGE_ERR_BUSY);
    SageSweSample sample;
    CHECK(sage_swe_sample(w, 0.25, 0.25, &sample) == SAGE_OK);
    CHECK(std::abs(sample.surface_m - 1) < 1e-12 && sample.velocity_mps[0] == 0);
    auto wc = sage_water_config_default();
    auto *vfx = sage_vfx_create(&wc, nullptr);
    CHECK(vfx);
    sage_vfx_bind_shallow_water(vfx, w, nullptr);
    CHECK(sage_vfx_in_water_bounds(vfx, 0.25f, 0.25f));
    CHECK(sage_vfx_water_height(vfx, 0.25f, 0.25f) == 1);
    CHECK(!sage_vfx_in_water_bounds(vfx, -1, -1));
    float normal[3];
    sage_vfx_water_normal(vfx, 1, 1, normal);
    CHECK(std::abs(normal[1] - 1) < 1e-6);
    sage_vfx_water_normal(vfx, std::numeric_limits<float>::quiet_NaN(), 1, normal);
    CHECK(normal[0] == 0 && normal[1] == 1 && normal[2] == 0);
    CHECK(sage_swe_tile_set_active(w, 0, 0, 0) == SAGE_OK);
    CHECK(!sage_vfx_in_water_bounds(vfx, 1, 1));
    sage_vfx_bind_shallow_water(vfx, nullptr, nullptr);
    sage_vfx_destroy(vfx);
    sage_swe_destroy(w);
}
static void test_stream_lifecycle() {
    auto c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 16;
    c.cell_size_m = 1;
    auto *w = sage_swe_create(&c, nullptr);
    auto sc = sage_stream_config_default();
    sc.cell_size_m = 16;
    sc.load_radius_cells = 0;
    sc.max_resident_cells = 1;
    sc.max_commits_per_frame = 1;
    sc.enable_physics_tiles = 0;
    sc.enable_cell_sdf = 0;
    sc.lookahead_seconds = 0;
    auto *stream = sage_stream_create(&sc, nullptr);
    CHECK(stream);
    float focus[3] = {8, 0, 8}, velocity[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i)
        sage_stream_update(stream, focus, velocity, 0.016f);
    CHECK(sage_stream_sync_water(stream, w, 10) == SAGE_OK);
    auto t = view(w);
    std::vector<double> before(t.depth_m, t.depth_m + 256);
    focus[0] = 56;
    for (int i = 0; i < 3; ++i)
        sage_stream_update(stream, focus, velocity, 0.016f);
    CHECK(sage_stream_sync_water(stream, w, 10) == SAGE_OK);
    CHECK(view(w).active == 0);
    CHECK(sage_swe_step(w, 0.01) == SAGE_OK);
    focus[0] = 8;
    for (int i = 0; i < 3; ++i)
        sage_stream_update(stream, focus, velocity, 0.016f);
    CHECK(sage_stream_sync_water(stream, w, 10) == SAGE_OK);
    CHECK(view(w).active == 1);
    CHECK(std::memcmp(before.data(), view(w).depth_m, 256 * sizeof(double)) == 0);
    valid(w);
    sage_stream_destroy(stream);
    sage_swe_destroy(w);
}
static void test_buoyancy_and_rendering() {
    auto c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 4;
    c.cell_size_m = 1;
    std::vector<double> depth(16, 1), velocity(32, 0);
    for (int i = 0; i < 16; ++i)
        velocity[2 * i] = 1;
    auto *w = sage_swe_create(&c, nullptr);
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, depth.data(), velocity.data()) == SAGE_OK);
    auto wc = sage_water_config_default();
    wc.enabled = 0;
    auto *vfx = sage_vfx_create(&wc, nullptr);
    sage_vfx_bind_shallow_water(vfx, w, nullptr);
    auto *ecs = sage_ecs_world_create(nullptr);
    auto pc = sage_phys_config_default();
    pc.gravity_mps2[1] = 0;
    auto *physics = sage_phys_world_create(&pc);
    CHECK(sage_phys_world_bind(physics, ecs) == SAGE_OK);
    auto body = sage_ecs_entity_create(ecs);
    SageTransform tf;
    sage_transform_identity(&tf);
    tf.position_m[0] = tf.position_m[2] = 1.5f;
    tf.position_m[1] = 0.5f;
    SagePhysicsBody pb{};
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.mass_kg = 100;
    pb.dimensions_m[0] = pb.dimensions_m[1] = pb.dimensions_m[2] = 0.25f;
    pb.collision_layer = SAGE_PHYS_LAYER_DEFAULT;
    pb.collision_mask = SAGE_PHYS_MASK_ALL;
    CHECK(sage_ecs_transform_set(ecs, body, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(ecs, body, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add(physics, body) == SAGE_OK);
    CHECK(sage_vfx_apply_buoyancy(vfx, ecs, physics, body, 0.125f, 0.01f) == 1);
    float lv[3];
    CHECK(sage_phys_body_get_velocity(physics, body, lv, nullptr) == SAGE_OK);
    CHECK(lv[0] > 0 && lv[1] > 0); // buoyancy plus drag toward flowing water
    auto gc = sage_gpu_device_config_default();
    gc.preferred_backend = SAGE_GPU_BACKEND_INK;
    gc.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    gc.surface_width = 64;
    gc.surface_height = 48;
    auto *gpu = sage_gpu_device_create(&gc);
    CHECK(gpu);
    auto rc = sage_r3d_config_default();
    rc.width = 64;
    rc.height = 48;
    rc.use_swapchain = 0;
    SageRender3DShaders shaders{};
    auto *r = sage_r3d_create(gpu, &rc, &shaders, nullptr);
    CHECK(r);
    if (r) {
        SageMesh3D box = 0;
        CHECK(sage_r3d_mesh_create_box(r, 1, 1, 1, &box) == SAGE_OK);
        auto cam = sage_r3d_camera_default();
        auto sun = sage_r3d_sun_default();
        auto post = sage_r3d_post_default();
        sage_r3d_begin_scene(r, &cam, &sun, &post);
        sage_vfx_submit_render3d(vfx, ecs, r, box);
        CHECK(sage_r3d_render(r) == SAGE_OK);
        SageRender3DStats rs{};
        sage_r3d_get_stats(r, &rs);
        CHECK(rs.instances_submitted == 16);
        CHECK(sage_swe_tile_set_active(w, 0, 0, 0) == SAGE_OK);
        sage_r3d_begin_scene(r, &cam, &sun, &post);
        sage_vfx_submit_render3d(vfx, ecs, r, box);
        CHECK(sage_r3d_render(r) == SAGE_OK);
        sage_r3d_get_stats(r, &rs);
        CHECK(rs.instances_submitted == 0);
        sage_r3d_destroy(r);
    }
    sage_gpu_device_destroy(gpu);
    sage_phys_world_destroy(physics);
    sage_ecs_world_destroy(ecs);
    sage_vfx_destroy(vfx);
    sage_swe_destroy(w);
}
static void test_particle_handoff() {
    auto c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 1;
    double h = 1, velocity[2] = {2, 1};
    auto *w = sage_swe_create(&c, nullptr);
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, &h, velocity) == SAGE_OK);
    auto before = stats(w);
    auto f = sage_fluid_config_default();
    f.capacity = 8;
    f.dimensions = 3;
    f.spacing_m = 0.2f;
    f.material.density_kg_m3 = (float)c.density_kg_m3;
    // Quantize the transferred volume to the particle solver's volume unit.
    double volume = 4.0 * f.spacing_m * f.spacing_m * f.spacing_m;
    SageSweTransfer receipt{};
    CHECK(sage_swe_export(w, 0, 0, 0, 0, volume, &receipt) == SAGE_OK);
    auto *particles = sage_fluid_create(&f, nullptr);
    CHECK(particles);
    SageFluidParticle batch[4]{};
    for (int i = 0; i < 4; ++i) {
        batch[i].position[0] = 0.5f + i * 0.2f;
        batch[i].position[1] = batch[i].position[2] = 0.5f;
        batch[i].velocity[0] = (float)(receipt.momentum_kg_mps[0] / receipt.mass_kg);
        batch[i].velocity[2] = (float)(receipt.momentum_kg_mps[1] / receipt.mass_kg);
        batch[i].density = f.material.density_kg_m3;
    }
    CHECK(sage_fluid_emit(particles, batch, 4) == SAGE_OK);
    SageFluidStats fs{};
    sage_fluid_stats(particles, &fs);
    CHECK(std::abs((double)fs.displaced_volume_m3 * f.material.density_kg_m3 - receipt.mass_kg) <
          1e-5);
    CHECK(std::abs(stats(w).volume_m3 * c.density_kg_m3 +
                   (double)fs.displaced_volume_m3 * f.material.density_kg_m3 -
                   before.volume_m3 * c.density_kg_m3) < 1e-5);
    sage_fluid_destroy(particles); // relinquish particle ownership before crediting the grid
    CHECK(sage_swe_return(w, receipt.id, 0, 0, 0, 0, nullptr) == SAGE_OK);
    CHECK(std::abs(stats(w).momentum_kg_mps[0] - before.momentum_kg_mps[0]) < 1e-10);
    CHECK(sage_swe_return(w, receipt.id, 0, 0, 0, 0, nullptr) == SAGE_ERR_NOT_FOUND);
    valid(w);
    sage_swe_destroy(w);
}
struct Allocation {
    size_t used = 0, peak = 0;
};
static void *allocate(size_t n, void *ctx) {
    auto *a = (Allocation *)ctx;
    auto *p = (size_t *)std::malloc(n + sizeof(size_t));
    if (!p)
        return nullptr;
    *p = n;
    a->used += n;
    a->peak = std::max(a->peak, a->used);
    return p + 1;
}
static void release(void *p, void *ctx) {
    if (!p)
        return;
    auto *a = (Allocation *)ctx;
    auto *q = (size_t *)p - 1;
    a->used -= *q;
    std::free(q);
}
static void *reallocate(void *p, size_t n, void *ctx) {
    if (!p)
        return allocate(n, ctx);
    auto *q = (size_t *)p - 1;
    size_t old = *q;
    void *r = allocate(n, ctx);
    if (r) {
        std::memcpy(r, p, std::min(old, n));
        release(p, ctx);
    }
    return r;
}
static void test_allocator() {
    Allocation a;
    SageAllocator alloc{allocate, reallocate, release, &a};
    auto c = sage_swe_config_default();
    auto *w = sage_swe_create(&c, &alloc);
    CHECK(w);
    CHECK(sage_swe_tile_add(w, 0, 0, nullptr, nullptr, nullptr) == SAGE_OK);
    CHECK(stats(w).allocated_bytes == a.used);
    auto bytes = save(w);
    auto *l = sage_swe_checkpoint_read(bytes.data(), bytes.size(), &alloc);
    CHECK(l);
    sage_swe_destroy(l);
    sage_swe_destroy(w);
    CHECK(a.used == 0);
}
int main() {
    test_validation();
    test_export_overflow_is_atomic();
    test_rough_wet_dry();
    test_lake();
    test_dam_break();
    test_tiling_and_budgets();
    test_sources_boundaries_and_transfer();
    test_engine_adapters();
    test_stream_lifecycle();
    test_buoyancy_and_rendering();
    test_particle_handoff();
    test_allocator();
    std::printf("M29: %d failures\n", failures);
    return failures ? 1 : 0;
}
