/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_field.h"
#include "sage/sage_distance.h"
#include "sage/sage_flow.h"
#include "sage/sage_fluid.h"
#include "sage/sage_sky.h"
#include "sage/sage_volume_pack.h"
#include "sage/sage_render3d.h"
#include "../src/sage_phys_mesh.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>
static int failures = 0;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static uint32_t rng = 42;
static float random01() {
    rng = 1664525 * rng + 1013904223;
    return (rng >> 8) / 16777216.f;
}
static uint64_t hash_bytes(const void *ptr, size_t n) {
    auto *p = (const unsigned char *)ptr;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}
static SageFieldView dense(const float *data, unsigned n, unsigned comps = 1) {
    SageFieldView v{};
    v.data = data;
    v.components = comps;
    v.boundary = SAGE_FIELD_PERIODIC;
    for (int a = 0; a < 3; ++a) {
        v.dims[a] = n;
        v.spacing[a] = 1;
    }
    return v;
}
static void test_interpolation() {
    constexpr int n = 24;
    std::vector<float> data(n * n * n), step(data.size() * 2);
    auto field = dense(data.data(), n);
    field.boundary = SAGE_FIELD_CLAMP;
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
                data[x + n * (y + n * z)] = 5 + .3f * x - .2f * y + .7f * z;
    for (int mode = 0; mode < 2; ++mode)
        for (int i = 0; i < 100; ++i) {
            float p[3] = {2 + 19 * random01(), 2 + 19 * random01(), 2 + 19 * random01()}, v, g[3];
            CHECK(sage_field_sample(&field, p, (SageFieldInterpolation)mode, 0, &v, g) == SAGE_OK);
            CHECK(std::abs(v - (5 + .3f * p[0] - .2f * p[1] + .7f * p[2])) < 5e-6);
            CHECK(std::abs(g[0] - .3f) < 5e-6 && std::abs(g[1] + .2f) < 5e-6 &&
                  std::abs(g[2] - .7f) < 5e-6);
        }
    std::fill(data.begin(), data.end(), 3.25f);
    for (int mode = 0; mode < 2; ++mode) {
        float p[3] = {7.3f, 5.6f, 8.7f}, out, g[3];
        CHECK(sage_field_sample(&field, p, (SageFieldInterpolation)mode, 0, &out, g) == SAGE_OK);
        CHECK(std::abs(out - 3.25f) < 1e-6 &&
              std::abs(g[0]) + std::abs(g[1]) + std::abs(g[2]) < 1e-6);
    }
    double e[2] = {0, 0};
    float k = 6.28318530718f / n;
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
                data[x + n * (y + n * z)] = 2 + std::sin(k * x) * std::cos(k * y) * std::sin(k * z);
    field.boundary = SAGE_FIELD_PERIODIC;
    for (int i = 0; i < 3000; ++i) {
        float p[3] = {n * random01(), n * random01(), n * random01()};
        float exact = 2 + std::sin(k * p[0]) * std::cos(k * p[1]) * std::sin(k * p[2]);
        for (int mode = 0; mode < 2; ++mode) {
            float out;
            CHECK(sage_field_sample(&field, p, (SageFieldInterpolation)mode, 1, &out, nullptr) ==
                  SAGE_OK);
            e[mode] += (out - exact) * (out - exact);
        }
    }
    std::printf("[m30] smooth sampler L2: linear %.6g, limited cubic %.6g\n",
                std::sqrt(e[0] / 3000), std::sqrt(e[1] / 3000));
    CHECK(e[1] < .2 * e[0]);
    for (int z = 0; z < n; ++z)
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                size_t i = x + n * (y + n * z);
                step[2 * i] = x < n / 2 ? 0 : 1;
                step[2 * i + 1] = 200 + 100 * step[2 * i];
            }
    auto s = dense(step.data(), n, 2);
    for (int i = 0; i < 1000; ++i) {
        float p[3] = {n * random01(), n * random01(), n * random01()}, out[2];
        CHECK(sage_field_sample(&s, p, SAGE_FIELD_TRICUBIC_LIMITED, 1, out, nullptr) == SAGE_OK);
        CHECK(out[0] >= 0 && out[0] <= 1 && out[1] >= 200 && out[1] <= 300);
    }
    uint32_t brick[3] = {8, 8, 8};
    int32_t start[3] = {0, 0, 0};
    size_t count = sage_field_halo_floats(brick, 2, 1);
    std::vector<float> halo(count);
    SageFieldView tile{};
    CHECK(sage_field_build_halo(&field, start, brick, 2, halo.data(), halo.size(), &tile) ==
          SAGE_OK);
    for (float x : {-.25f, .2f, 7.25f, 7.7f}) {
        float p[3] = {x, 4.2f, 3.8f}, a, b, ga[3], gb[3];
        CHECK(sage_field_sample(&field, p, SAGE_FIELD_TRICUBIC_LIMITED, 1, &a, ga) == SAGE_OK);
        CHECK(sage_field_sample(&tile, p, SAGE_FIELD_TRICUBIC_LIMITED, 1, &b, gb) == SAGE_OK);
        CHECK(std::abs(a - b) < 2e-6);
        for (int k = 0; k < 3; ++k)
            CHECK(std::abs(ga[k] - gb[k]) < 2e-6);
    }
    CHECK(count == 12 * 12 * 12);
    CHECK(sage_field_halo_floats(brick, 0, 1) == 0);
}
static void test_noise_and_settings() {
    auto q = sage_field_quality_default();
    unsigned char bytes[SAGE_FIELD_SETTINGS_BYTES], again[SAGE_FIELD_SETTINGS_BYTES];
    q.recipe = SAGE_FIELD_GRADIENT_PERLIN_V2;
    q.seed = 123;
    q.noise_period = 4;
    q.noise_amplitude = 2;
    CHECK(sage_field_settings_write(&q, bytes, sizeof(bytes)) == SAGE_OK);
    SageFieldQuality loaded{};
    CHECK(sage_field_settings_read(bytes, sizeof(bytes), &loaded) == SAGE_OK);
    CHECK(sage_field_settings_write(&loaded, again, sizeof(again)) == SAGE_OK &&
          !std::memcmp(bytes, again, sizeof(bytes)));
    bytes[28] = 1;
    CHECK(sage_field_settings_read(bytes, sizeof(bytes), &loaded) == SAGE_ERR_ARGUMENT);
    for (int i = 0; i < 100; ++i) {
        float p[3] = {8 * random01() - 4, 8 * random01() - 4, 8 * random01() - 4}, v, g[3], other;
        CHECK(sage_field_perlin(q.seed, 4, p, &v, g) == SAGE_OK);
        for (int a = 0; a < 3; ++a) {
            float plus[3] = {p[0], p[1], p[2]}, minus[3] = {p[0], p[1], p[2]}, vp, vm;
            plus[a] += .001f;
            minus[a] -= .001f;
            sage_field_perlin(q.seed, 4, plus, &vp, nullptr);
            sage_field_perlin(q.seed, 4, minus, &vm, nullptr);
            CHECK(std::abs(g[a] - (vp - vm) / .002f) < 3e-4);
        }
        float wrapped[3] = {p[0] + 4, p[1], p[2]};
        sage_field_perlin(q.seed, 4, wrapped, &other, nullptr);
        CHECK(std::abs(v - other) < 2e-6);
        float velocity[3], second[3];
        CHECK(sage_field_curl_noise(&q, p, .5f, velocity) == SAGE_OK);
        CHECK(sage_field_curl_noise(&q, p, .5f, second) == SAGE_OK &&
              !std::memcmp(velocity, second, sizeof(second)));
    }
    std::vector<uint8_t> old(256 * 256 * 4), v1(old.size()), v2(old.size()), repeat(old.size());
    sage_sky_bake_noise_atlas(old.data(), 42);
    CHECK(hash_bytes(old.data(), old.size()) == UINT64_C(0x5a01878dec609ff1));
    CHECK(sage_sky_bake_noise_atlas_recipe(v1.data(), 42, SAGE_FIELD_VALUE_WORLEY_V1) == SAGE_OK &&
          old == v1);
    CHECK(sage_sky_bake_noise_atlas_recipe(v2.data(), 42, SAGE_FIELD_GRADIENT_PERLIN_V2) ==
              SAGE_OK &&
          old != v2);
    CHECK(sage_sky_bake_noise_atlas_recipe(repeat.data(), 42, SAGE_FIELD_GRADIENT_PERLIN_V2) ==
              SAGE_OK &&
          repeat == v2);
    for (size_t i = 0; i < old.size(); ++i)
        if (i % 4)
            CHECK(old[i] == v2[i]);
}
static void test_flow_cubic() {
    auto c = sage_flow_config_default();
    c.dims[0] = c.dims[1] = c.dims[2] = 8;
    c.gravity_m_s2[1] = 0;
    auto *g = sage_flow_create(&c, nullptr);
    CHECK(g);
    SageFlowView v{};
    CHECK(sage_flow_view(g, &v) == SAGE_OK);
    auto q = sage_field_quality_default();
    q.interpolation = SAGE_FIELD_TRICUBIC_LIMITED;
    CHECK(sage_flow_set_field_quality(g, &q) == SAGE_OK);
    SageFieldQuality copy{};
    CHECK(sage_flow_get_field_quality(g, &copy) == SAGE_OK &&
          copy.interpolation == q.interpolation);
    std::fill(v.u, v.u + 9 * 8 * 8, 1);
    std::fill(v.v, v.v + 8 * 9 * 8, 2);
    std::fill(v.w, v.w + 8 * 8 * 9, 3);
    float p[3] = {.35f, .35f, .35f}, velocity[3];
    CHECK(sage_flow_sample_velocity(g, p, velocity) == SAGE_OK);
    CHECK(velocity[0] == 1 && velocity[1] == 2 && velocity[2] == 3);
    CHECK(sage_flow_step(g, .001f) == SAGE_OK);
    sage_flow_destroy(g);
}
static void test_curl_and_projection() {
    uint32_t n[3] = {16, 16, 16};
    float dx = .25f;
    std::vector<float> u(17 * 16 * 16), v(16 * 17 * 16), w(16 * 16 * 17);
    auto q = sage_field_quality_default();
    q.recipe = SAGE_FIELD_GRADIENT_PERLIN_V2;
    q.seed = 77;
    q.noise_period = 4;
    q.noise_scale_m = 1;
    q.noise_amplitude = 1;
    CHECK(sage_field_curl_mac(n, dx, &q, .7f, u.data(), v.data(), w.data()) == SAGE_OK);
    // Enforce the periodic alias contract before measuring seam divergence.
    for (unsigned z = 0; z < 16; ++z)
        for (unsigned y = 0; y < 16; ++y) {
            CHECK(std::abs(u[16 + 17 * (y + 16 * z)] - u[17 * (y + 16 * z)]) < 1e-5f);
            u[16 + 17 * (y + 16 * z)] = u[17 * (y + 16 * z)];
        }
    for (unsigned z = 0; z < 16; ++z)
        for (unsigned x = 0; x < 16; ++x)
            v[x + 16 * (16 + 17 * z)] = v[x + 16 * 17 * z];
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x)
            w[x + 16 * (y + 16 * 16)] = w[x + 16 * y];
    double d2 = 0, vel2 = 0;
    for (unsigned z = 0; z < 16; ++z)
        for (unsigned y = 0; y < 16; ++y)
            for (unsigned x = 0; x < 16; ++x) {
                double d = (double)u[x + 1 + 17 * (y + 16 * z)] - u[x + 17 * (y + 16 * z)] +
                           (double)v[x + 16 * (y + 1 + 17 * z)] - v[x + 16 * (y + 17 * z)] +
                           (double)w[x + 16 * (y + 16 * (z + 1))] - w[x + 16 * (y + 16 * z)];
                d2 += d * d;
                vel2 += (double)u[x + 17 * (y + 16 * z)] * u[x + 17 * (y + 16 * z)];
            }
    double normalized = std::sqrt(d2 / vel2);
    std::printf("[m30] compatible div(curl) normalized %.6g\n", normalized);
    CHECK(normalized < 1e-5);
    auto c = sage_flow_config_default();
    c.dims[0] = c.dims[1] = c.dims[2] = 16;
    c.cell_size_m = dx;
    c.pressure_solver = SAGE_PRESSURE_SOLVER_PCG_MG;
    c.pressure_tolerance = 1e-7f;
    c.pressure_iterations = 2000;
    c.gravity_m_s2[1] = 0;
    c.vorticity_strength = 0;
    auto *g = sage_flow_create(&c, nullptr);
    CHECK(g);
    for (unsigned z = 5; z < 10; ++z)
        for (unsigned y = 5; y < 10; ++y)
            for (unsigned x = 5; x < 10; ++x)
                CHECK(sage_flow_set_solid_cell(g, x, y, z, 1) == SAGE_OK);
    SageFieldProjectionReport report{};
    CHECK(sage_flow_inject_curl_noise(g, &q, .7f, 1, 1, &report) == SAGE_OK);
    std::printf("[m30] shaped curl projection: %.6g -> %.6g 1/s\n", report.divergence_before,
                report.divergence_after);
    CHECK(report.converged && report.divergence_before > .1f && report.divergence_after < 1e-4f);
    SageFlowView fv{};
    CHECK(sage_flow_view(g, &fv) == SAGE_OK);
    for (unsigned z = 0; z < 16; ++z)
        for (unsigned y = 0; y < 16; ++y) {
            CHECK(fv.u[17 * (y + 16 * z)] == 0);
            CHECK(fv.u[16 + 17 * (y + 16 * z)] == 0);
        }
    CHECK(fv.u[5 + 17 * (6 + 16 * 6)] == 0);
    sage_flow_destroy(g);
    c.pressure_solver = SAGE_PRESSURE_SOLVER_CG;
    c.pressure_iterations = 1;
    c.pressure_tolerance = 1e-8f;
    g = sage_flow_create(&c, nullptr);
    CHECK(g);
    CHECK(sage_flow_inject_curl_noise(g, &q, .7f, 1, 1, &report) == SAGE_ERR_LIMIT);
    CHECK(!report.converged);
    CHECK(sage_flow_view(g, &fv) == SAGE_OK);
    for (size_t i = 0; i < 17 * 16 * 16; ++i)
        CHECK(fv.u[i] == 0 && fv.v[i] == 0 && fv.w[i] == 0); // rollback all face arrays
    sage_flow_destroy(g);
}
struct Mesh {
    SagePhysTriBvh bvh{};
    explicit Mesh(float cx = 0, float halfx = .6f) {
        float p[] = {cx - halfx, -.6f, -.6f, cx + halfx, -.6f, -.6f, cx + halfx, .6f,  -.6f,
                     cx - halfx, .6f,  -.6f, cx - halfx, -.6f, .6f,  cx + halfx, -.6f, .6f,
                     cx + halfx, .6f,  .6f,  cx - halfx, .6f,  .6f};
        uint32_t tri[] = {0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                          3, 7, 6, 3, 6, 2, 0, 4, 7, 0, 7, 3, 1, 2, 6, 1, 6, 5};
        CHECK(sage_phys_tri_bvh_build(p, 8, tri, 36, &bvh) == SAGE_OK);
    }
    ~Mesh() { sage_phys_tri_bvh_free(&bvh); }
    static float distance(void *context, const float p[3], float grad[3]) {
        auto *m = (Mesh *)context;
        float cp[3], normal[3];
        float d = sage_phys_tri_bvh_closest_point(&m->bvh, p, cp, normal);
        bool inside = sage_phys_tri_bvh_is_inside(&m->bvh, p) != 0;
        if (grad)
            for (int a = 0; a < 3; ++a)
                grad[a] = d > 1e-8f ? (p[a] - cp[a]) / (inside ? -d : d) : normal[a];
        return inside ? -d : d;
    }
};
struct Input {
    std::vector<uint8_t> seed, inside;
    std::vector<float> ref;
    SageDistanceInput input{};
    Input(const SageDistanceConfig &c, Mesh &mesh, uint64_t version, float feature = 1.2f) {
        size_t n = (size_t)c.dims[0] * c.dims[1] * c.dims[2];
        seed.resize(n);
        inside.resize(n);
        ref.resize(n);
        for (unsigned z = 0; z < c.dims[2]; ++z)
            for (unsigned y = 0; y < c.dims[1]; ++y)
                for (unsigned x = 0; x < c.dims[0]; ++x) {
                    float p[3] = {c.origin[0] + x * c.voxel_size_m,
                                  c.origin[1] + y * c.voxel_size_m,
                                  c.origin[2] + z * c.voxel_size_m};
                    size_t i = x + (size_t)c.dims[0] * (y + (size_t)c.dims[1] * z);
                    ref[i] = Mesh::distance(&mesh, p, nullptr);
                    inside[i] = ref[i] < 0;
                    seed[i] = std::abs(ref[i]) <= .866026f * c.voxel_size_m;
                }
        input.surface_seeds = seed.data();
        input.inside = inside.data();
        input.reference_distance = ref.data();
        input.reference = Mesh::distance;
        input.reference_context = &mesh;
        input.geometry_version = version;
        input.minimum_feature_m = feature;
    }
};
static SageDistanceConfig distance_config(unsigned n = 24, SageGpuDevice *gpu = nullptr) {
    auto c = sage_distance_config_default();
    c.dims[0] = c.dims[1] = c.dims[2] = n;
    c.voxel_size_m = 2.4f / (n - 1);
    c.origin[0] = c.origin[1] = c.origin[2] = -1.2f;
    c.collision_error_voxels = 2;
    if (gpu) {
        c.backend = SAGE_DISTANCE_VULKAN;
        c.gpu = gpu;
    }
    return c;
}
static bool complete(SageDistanceBuilder *b, SageDistanceFence &f, size_t cells) {
    unsigned loops = 0;
    while (!f.complete && loops++ < 10000) {
        auto old = f;
        SageResult r = sage_distance_advance(b, 1, 137, &f);
        CHECK(r == SAGE_OK || r == SAGE_ERR_BUSY);
        if (r != SAGE_OK && r != SAGE_ERR_BUSY)
            return false;
        CHECK(f.passes_completed - old.passes_completed <= 1 &&
              f.voxels_validated - old.voxels_validated <= 137);
    }
    CHECK(f.complete && f.voxels_validated == cells);
    return f.complete;
}
static void test_distance(SageGpuDevice *gpu) {
    Mesh mesh, moved(.2f), thin(.013f, .005f);
    auto c = distance_config();
    Input in(c, mesh, 1), moving(c, moved, 2), wall(c, thin, 3, .01f);
    auto *b = sage_distance_create(&c, nullptr);
    CHECK(b);
    SageDistanceFence f{};
    SageDistanceLease first{}, second{}, third{};
    CHECK(sage_distance_acquire(b, &first) == SAGE_ERR_NOT_FOUND);
    CHECK(sage_distance_begin(b, &in.input, &f) == SAGE_OK);
    CHECK(sage_distance_publish(b, f.request) == SAGE_ERR_BUSY);
    CHECK(complete(b, f, in.ref.size()));
    CHECK(sage_distance_publish(b, f.request) == SAGE_OK);
    CHECK(sage_distance_acquire(b, &first) == SAGE_OK);
    std::printf("[m30] M19 cube voxel error %.6g voxels, bound %.6g, fallback %d\n",
                first.max_seed_error_m / c.voxel_size_m,
                first.certified_error_bound_m / c.voxel_size_m, first.uses_reference);
    CHECK(first.max_seed_error_m <= c.voxel_size_m);
    CHECK(!first.uses_reference && !first.sign_mismatches);
    uint64_t oldhash = hash_bytes(first.field.data, in.ref.size() * sizeof(float));
    CHECK(sage_distance_begin(b, &moving.input, &f) == SAGE_OK);
    CHECK(complete(b, f, in.ref.size()));
    CHECK(hash_bytes(first.field.data, in.ref.size() * sizeof(float)) == oldhash);
    CHECK(sage_distance_publish(b, f.request) == SAGE_OK);
    CHECK(sage_distance_acquire(b, &second) == SAGE_OK);
    CHECK(first.version != second.version && second.geometry_version == 2);
    CHECK(sage_distance_begin(b, &wall.input, &f) == SAGE_OK);
    CHECK(complete(b, f, in.ref.size()));
    CHECK(sage_distance_publish(b, f.request) == SAGE_OK);
    CHECK(sage_distance_acquire(b, &third) == SAGE_OK && third.uses_reference &&
          third.thin_feature_fallback);
    float p[3] = {.013f, 0, 0}, d;
    CHECK(sage_distance_sample(&third, p, &d, nullptr) == SAGE_OK && d < -.004f);
    SageDistanceFluidCollider solid{&third, {.25f, 0, 0}};
    float normal[3], velocity[3];
    CHECK(sage_distance_fluid_distance(&solid, p, normal, velocity) < 0);
    CHECK(velocity[0] == .25f && std::isfinite(normal[0]));
    in.input.geometry_version = 4;
    CHECK(sage_distance_begin(b, &in.input, &f) == SAGE_ERR_BUSY);
    CHECK(sage_distance_destroy(b) == SAGE_ERR_BUSY);
    CHECK(sage_distance_release(b, first.version) == SAGE_OK);
    CHECK(sage_distance_begin(b, &in.input, &f) == SAGE_OK);
    CHECK(sage_distance_cancel(b, f.request) == SAGE_OK);
    CHECK(sage_distance_release(b, second.version) == SAGE_OK);
    CHECK(sage_distance_release(b, third.version) == SAGE_OK);
    CHECK(sage_distance_destroy(b) == SAGE_OK);
    if (gpu) {
        auto gc = distance_config(24, gpu);
        auto *g = sage_distance_create(&gc, nullptr);
        CHECK(g);
        CHECK(sage_distance_begin(g, &in.input, &f) == SAGE_OK);
        CHECK(sage_gpu_frame_begin(gpu) == SAGE_OK);
        CHECK(sage_distance_advance(g, 1, 137, &f) == SAGE_ERR_BUSY);
        CHECK(sage_gpu_frame_end(gpu) == SAGE_OK);
        CHECK(complete(g, f, in.ref.size()));
        CHECK(sage_distance_publish(g, f.request) == SAGE_OK);
        CHECK(sage_distance_acquire(g, &first) == SAGE_OK);
        auto *cpu = sage_distance_create(&c, nullptr);
        CHECK(sage_distance_begin(cpu, &in.input, &f) == SAGE_OK);
        CHECK(complete(cpu, f, in.ref.size()));
        CHECK(sage_distance_publish(cpu, f.request) == SAGE_OK);
        CHECK(sage_distance_acquire(cpu, &second) == SAGE_OK);
        float error = 0;
        for (size_t i = 0; i < in.ref.size(); ++i)
            error = std::max(error, std::abs(first.field.data[i] - second.field.data[i]));
        std::printf("[m30] Vulkan/CPU JFA max distance delta %.8g m\n", error);
        CHECK(error <= 1e-6f * c.voxel_size_m);
        sage_distance_release(g, first.version);
        sage_distance_release(cpu, second.version);
        CHECK(sage_distance_destroy(g) == SAGE_OK);
        CHECK(sage_distance_destroy(cpu) == SAGE_OK);
    }
    // Sign is independent of unsigned seed propagation; disagreements force reference fallback.
    in.input.geometry_version = 5;
    in.inside[in.inside.size() / 2] ^= 1;
    b = sage_distance_create(&c, nullptr);
    CHECK(sage_distance_begin(b, &in.input, &f) == SAGE_OK);
    CHECK(complete(b, f, in.ref.size()));
    CHECK(sage_distance_publish(b, f.request) == SAGE_OK);
    CHECK(sage_distance_acquire(b, &first) == SAGE_OK && first.sign_mismatches &&
          first.uses_reference);
    sage_distance_release(b, first.version);
    CHECK(sage_distance_destroy(b) == SAGE_OK);
    c.memory_budget_bytes = 100;
    CHECK(!sage_distance_create(&c, nullptr));
}
struct VolumeBytes {
    uint8_t *bytes = nullptr;
    size_t size = 0;
};
static SageResult volume_read(void *raw, uint64_t offset, void *out, size_t n) {
    auto *source = (VolumeBytes *)raw;
    if (offset > source->size || n > source->size - offset)
        return SAGE_ERR_ARGUMENT;
    std::memcpy(out, source->bytes + offset, n);
    return SAGE_OK;
}
static SageResult volume_frame(void *, uint32_t frame, SageVolumeSample *out, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned x = i % 16, y = (i / 16) % 8, z = i / 128;
        out[i].density = 2 + .1f * x + .05f * y + .02f * z + frame;
        out[i].temperature_k = 300 + 2 * x + frame * 10;
    }
    return SAGE_OK;
}
static void test_streamed_sampling() {
    SageVolumeBuildDesc build{};
    build.dimensions[0] = 16;
    build.dimensions[1] = build.dimensions[2] = 8;
    build.frame_count = 2;
    build.mip_levels = 1;
    build.frames_per_second = 1;
    build.voxel_size_m = .25f;
    build.encoding = SAGE_VOLUME_ENCODING_FP16;
    build.density_max = 16;
    build.temperature_max_k = 1000;
    build.read_frame = volume_frame;
    VolumeBytes bytes;
    CHECK(sage_volume_compile(&build, nullptr, &bytes.bytes, &bytes.size) == SAGE_OK);
    SageVolumeSource source{&bytes, bytes.size, volume_read};
    auto *p = sage_volume_open(nullptr, &source, nullptr);
    CHECK(p);
    CHECK(sage_volume_seek(p, .5, 0) == SAGE_OK);
    auto q = sage_field_quality_default();
    q.interpolation = SAGE_FIELD_TRICUBIC_LIMITED;
    q.seed = 147;
    CHECK(sage_volume_set_field_quality(p, &q) == SAGE_OK);
    SageFieldQuality metadata{};
    CHECK(sage_volume_get_field_quality(p, &metadata) == SAGE_OK);
    CHECK(metadata.seed == 147 && sage_field_halo_radius(metadata.interpolation) == 2);
    SageVolumeInfo before{}, after{};
    sage_volume_info(p, &before);
    // Cross the sparse 8-voxel brick seam; compare with the known linear field.
    for (float x : {7.7f, 7.99f, 8.01f, 8.3f}) {
        float pos[3] = {(x + .5f) * .25f, 3.5f * .25f, 3.5f * .25f};
        SageVolumeSample sample{};
        CHECK(sage_volume_sample(p, pos, 0, &sample) == SAGE_OK);
        CHECK(std::abs(sample.density - (2 + .1f * x + .05f * 3 + .02f * 3 + .5f)) < .005f);
        CHECK(std::abs(sample.temperature_k - (300 + 2 * x + 5)) < .01f);
    }
    sage_volume_info(p, &after);
    CHECK(before.allocated_bytes == after.allocated_bytes &&
          before.source_bytes_read == after.source_bytes_read);
    sage_volume_close(p);
    sage_free(nullptr, bytes.bytes);
}
static void test_integration() {
    for (unsigned preset = 0; preset < 4; ++preset) {
        SageR3dQualityProfile profile{};
        SageFieldQuality q{};
        CHECK(sage_r3d_quality_preset((SageR3dQualityPreset)preset, &profile) == SAGE_OK);
        CHECK(sage_r3d_field_quality(&profile, &q) == SAGE_OK);
        CHECK(q.interpolation ==
              (preset >= 2 ? SAGE_FIELD_TRICUBIC_LIMITED : SAGE_FIELD_TRILINEAR));
        CHECK(q.recipe == SAGE_FIELD_VALUE_WORLEY_V1);
    }
    auto q = sage_field_quality_default();
    q.interpolation = SAGE_FIELD_TRICUBIC_LIMITED;
    auto c = sage_fluid_config_default();
    c.backend = SAGE_FLUID_CPU_GAS;
    c.capacity = 4;
    c.gas_dimensions[0] = c.gas_dimensions[1] = c.gas_dimensions[2] = 8;
    c.gas_vorticity = 0;
    auto *gas = sage_fluid_create(&c, nullptr);
    CHECK(gas);
    CHECK(sage_fluid_gas_set_field_quality(gas, &q) == SAGE_OK);
    SageFieldQuality copy{};
    CHECK(sage_fluid_gas_get_field_quality(gas, &copy) == SAGE_OK &&
          copy.interpolation == q.interpolation);
    SageFluidParticle particle{};
    particle.temperature_k = 500;
    particle.density = 10;
    CHECK(sage_fluid_emit(gas, &particle, 1) == SAGE_OK);
    CHECK(sage_fluid_advance(gas, .1f, nullptr, nullptr, 0) == SAGE_OK);
    SageFluidGasSample sample{};
    float p[3] = {0, 0, 0};
    CHECK(sage_fluid_gas_sample(gas, p, &sample) == SAGE_OK);
    CHECK(sample.density >= 0 && sample.temperature_k >= 0);
    sage_fluid_destroy(gas);
    c = sage_fluid_config_default();
    c.capacity = 2;
    auto *liquid = sage_fluid_create(&c, nullptr);
    CHECK(liquid);
    q.recipe = SAGE_FIELD_GRADIENT_PERLIN_V2;
    q.noise_amplitude = 1;
    CHECK(sage_fluid_emit_curl(liquid, &particle, 1, &q, .2f) == SAGE_OK);
    uint32_t count = 0;
    const auto *points = sage_fluid_particles(liquid, &count);
    float noise[3];
    sage_field_curl_noise(&q, particle.position, .2f, noise);
    CHECK(count == 1);
    if (points)
        for (int a = 0; a < 3; ++a)
            CHECK(points[0].velocity[a] == noise[a]);
    CHECK(sage_fluid_gas_set_field_quality(liquid, &q) == SAGE_ERR_UNSUPPORTED);
    sage_fluid_destroy(liquid);
}
struct Allocation {
    size_t live = 0, peak = 0, calls = 0, fail = 0;
};
union AllocHeader {
    size_t bytes;
    long double alignment;
};
static void *tracked_alloc(size_t n, void *raw) {
    auto *a = (Allocation *)raw;
    if (++a->calls == a->fail)
        return nullptr;
    auto *h = (AllocHeader *)std::malloc(sizeof(AllocHeader) + n);
    if (!h)
        return nullptr;
    h->bytes = n;
    a->live += n;
    a->peak = std::max(a->peak, a->live);
    return h + 1;
}
static void tracked_free(void *ptr, void *raw) {
    if (!ptr)
        return;
    auto *h = (AllocHeader *)ptr - 1;
    ((Allocation *)raw)->live -= h->bytes;
    std::free(h);
}
static void *tracked_realloc(void *ptr, size_t n, void *raw) {
    if (!ptr)
        return tracked_alloc(n, raw);
    size_t old = ((AllocHeader *)ptr - 1)->bytes;
    void *out = tracked_alloc(n, raw);
    if (out) {
        std::memcpy(out, ptr, std::min(n, old));
        tracked_free(ptr, raw);
    }
    return out;
}
static void test_memory_and_failures() {
    auto c = distance_config(8);
    Allocation a;
    SageAllocator alloc{tracked_alloc, tracked_realloc, tracked_free, &a};
    auto *builder = sage_distance_create(&c, &alloc);
    CHECK(builder);
    SageDistanceStats stats{};
    CHECK(sage_distance_stats(builder, &stats) == SAGE_OK && stats.host_bytes == a.live);
    CHECK(sage_distance_destroy(builder) == SAGE_OK && a.live == 0);
    for (size_t fail = 1; fail <= 4; ++fail) {
        a.calls = 0;
        a.fail = fail;
        builder = sage_distance_create(&c, &alloc);
        CHECK(!builder && a.live == 0);
    }
    a.fail = 0;
    Mesh mesh;
    Input input(c, mesh, 1);
    builder = sage_distance_create(&c, &alloc);
    CHECK(builder);
    SageDistanceFence fence{};
    auto no_reference = input.input;
    no_reference.reference = nullptr;
    no_reference.minimum_feature_m = 0;
    CHECK(sage_distance_begin(builder, &no_reference, &fence) == SAGE_ERR_UNSUPPORTED);
    input.inside[0] = 2;
    CHECK(sage_distance_begin(builder, &input.input, &fence) == SAGE_ERR_ARGUMENT);
    input.inside[0] = 0;
    std::fill(input.seed.begin(), input.seed.end(), 0);
    CHECK(sage_distance_begin(builder, &input.input, &fence) == SAGE_OK);
    CHECK(sage_distance_advance(builder, 32, input.ref.size(), &fence) == SAGE_OK &&
          fence.complete);
    CHECK(sage_distance_publish(builder, fence.request) == SAGE_OK);
    SageDistanceLease lease{};
    CHECK(sage_distance_acquire(builder, &lease) == SAGE_OK && lease.uses_reference);
    CHECK(sage_distance_release(builder, lease.version) == SAGE_OK);
    CHECK(sage_distance_release(builder, lease.version) == SAGE_ERR_NOT_FOUND);
    CHECK(sage_distance_destroy(builder) == SAGE_OK && a.live == 0);
}
static int benchmark(SageGpuDevice *gpu) {
    std::puts("[m30] distance timings: "
              "N^3,backend,p50_ms,p95_ms,host_bytes,gpu_bytes,max_seed_error_voxels");
    for (unsigned n : {16u, 32u, 64u})
        for (int mode = 0; mode < (gpu ? 2 : 1); ++mode) {
            auto c = distance_config(n, mode ? gpu : nullptr);
            Mesh mesh;
            Input input(c, mesh, 1);
            auto *b = sage_distance_create(&c, nullptr);
            CHECK(b);
            std::vector<double> timings;
            for (unsigned sample = 0; sample < 7; ++sample) {
                input.input.geometry_version = sample + 1;
                SageDistanceFence f{};
                auto start = std::chrono::steady_clock::now();
                CHECK(sage_distance_begin(b, &input.input, &f) == SAGE_OK);
                CHECK(sage_distance_advance(b, 32, input.ref.size(), &f) == SAGE_OK && f.complete);
                CHECK(sage_distance_publish(b, f.request) == SAGE_OK);
                if (sample >= 2)
                    timings.push_back(std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - start)
                                          .count());
            }
            std::sort(timings.begin(), timings.end());
            SageDistanceStats s{};
            SageDistanceLease lease{};
            sage_distance_stats(b, &s);
            sage_distance_acquire(b, &lease);
            std::printf("%u,%s,%.5f,%.5f,%zu,%llu,%.6g\n", n, mode ? "vulkan" : "cpu", timings[2],
                        timings[4], s.host_bytes, (unsigned long long)s.gpu_bytes,
                        lease.max_seed_error_m / c.voxel_size_m);
            sage_distance_release(b, lease.version);
            sage_distance_destroy(b);
        }
    std::vector<float> field(32 * 32 * 32);
    for (auto &f : field)
        f = random01();
    auto v = dense(field.data(), 32);
    for (int mode = 0; mode < 2; ++mode) {
        auto start = std::chrono::steady_clock::now();
        double checksum = 0;
        for (int i = 0; i < 100000; ++i) {
            float p[3] = {32 * random01(), 32 * random01(), 32 * random01()}, out;
            sage_field_sample(&v, p, (SageFieldInterpolation)mode, 1, &out, nullptr);
            checksum += out;
        }
        uint32_t dims[3] = {8, 8, 8};
        unsigned radius = sage_field_halo_radius((SageFieldInterpolation)mode);
        std::printf(
            "[m30] sampler %s: 100k %.3f ms, 8^3 halo %zu bytes, checksum %.7g\n",
            mode ? "cubic" : "linear",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count(),
            sage_field_halo_floats(dims, radius, 1) * sizeof(float), checksum);
    }
    return failures ? 1 : 0;
}
int main(int argc, char **argv) {
    auto gc = sage_gpu_device_config_default();
    gc.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    auto *gpu = sage_gpu_device_create(&gc);
    SageGpuInfo info{};
    if (gpu)
        sage_gpu_device_info(gpu, &info);
    if (gpu && (info.backend != SAGE_GPU_BACKEND_VULKAN || !info.has_compute)) {
        sage_gpu_device_destroy(gpu);
        gpu = nullptr;
    }
    std::printf("[m30] Vulkan: %s (%s)\n", gpu ? info.device_name : "unavailable", gpu ? info.api_version : "none");
    if (argc > 1 && !std::strcmp(argv[1], "--bench")) {
        int r = benchmark(gpu);
        if (gpu)
            sage_gpu_device_destroy(gpu);
        return r;
    }
    test_interpolation();
    test_noise_and_settings();
    test_flow_cubic();
    test_curl_and_projection();
    test_distance(gpu);
    test_integration();
    test_streamed_sampling();
    test_memory_and_failures();
    if (gpu)
        sage_gpu_device_destroy(gpu);
    std::printf("M30: %d failures\n", failures);
    return failures ? 1 : 0;
}
