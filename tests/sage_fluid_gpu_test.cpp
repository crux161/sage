/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_fluid.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                      \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
static SageResult tick(SageGpuDevice *gpu, SageFluidWorld *fluid, float dt,
                       const SageFluidCollider *colliders = nullptr, uint32_t count = 0) {
    SageResult r = sage_gpu_frame_begin(gpu);
    if (r != SAGE_OK)
        return r;
    r = sage_fluid_advance(fluid, dt, nullptr, colliders, count);
    SageResult end = sage_gpu_frame_end(gpu);
    return r == SAGE_OK ? end : r;
}
static int run(SageGpuDevice *gpu) {
    SageFluidConfig cfg = sage_fluid_config_default();
    cfg.backend = SAGE_FLUID_VK_PBF;
    cfg.gpu = gpu;
    cfg.capacity = 512;
    cfg.gpu_sdf_voxel_capacity = 8;
    SageFluidWorld *w = sage_fluid_create(&cfg, nullptr);
    CHECK(w);
    CHECK(sage_fluid_gpu_particles(w));
    SageFluidParticle p = {};
    p.position[1] = 1;
    p.temperature_k = 293;
    CHECK(sage_fluid_emit(w, &p, 1) == SAGE_OK);
    SageFluidConfig cpu_cfg = cfg;
    cpu_cfg.backend = SAGE_FLUID_CPU_PBF;
    SageFluidWorld *cpu = sage_fluid_create(&cpu_cfg, nullptr);
    CHECK(cpu);
    CHECK(sage_fluid_emit(cpu, &p, 1) == SAGE_OK);
    CHECK(sage_fluid_advance(w, cfg.fixed_dt, nullptr, nullptr, 0) == SAGE_ERR_ARGUMENT);
    for (int i = 0; i < 30; ++i) {
        CHECK(tick(gpu, w, cfg.fixed_dt) == SAGE_OK);
        CHECK(sage_fluid_advance(cpu, cfg.fixed_dt, nullptr, nullptr, 0) == SAGE_OK);
    }
    SageFluidParticle out = {};
    CHECK(sage_fluid_readback(w, &out, 1) == SAGE_OK);
    uint32_t count;
    const auto *reference = sage_fluid_particles(cpu, &count);
    CHECK(std::fabs(out.position[1] - reference[0].position[1]) < 1e-4f);
    CHECK(sage_fluid_particles(w, &count) == nullptr && count == 1);
    sage_fluid_destroy(cpu);
    sage_fluid_destroy(w);
    cfg.gravity[1] = 0;
    w = sage_fluid_create(&cfg, nullptr);
    CHECK(w);
    std::vector<SageFluidParticle> particles(512);
    for (uint32_t i = 0; i < 512; ++i) {
        auto &item = particles[i];
        item.position[0] = ((int)(i % 8) - 4) * cfg.spacing_m * .8f;
        item.position[1] = (i / 8 % 8) * cfg.spacing_m * .8f;
        item.position[2] = ((int)(i / 64) - 4) * cfg.spacing_m * .8f;
    }
    CHECK(sage_fluid_emit(w, particles.data(), 512) == SAGE_OK);
    CHECK(tick(gpu, w, cfg.fixed_dt) == SAGE_OK);
    CHECK(sage_fluid_readback(w, particles.data(), 512) == SAGE_OK);
    float first = 0;
    for (auto &item : particles)
        first = std::max(first, item.density / cfg.material.density_kg_m3 - 1);
    for (int i = 0; i < 20; ++i)
        CHECK(tick(gpu, w, cfg.fixed_dt) == SAGE_OK);
    CHECK(sage_fluid_readback(w, particles.data(), 512) == SAGE_OK);
    float residual = 0;
    for (auto &item : particles) {
        residual = std::max(residual, item.density / cfg.material.density_kg_m3 - 1);
        for (float value : item.position)
            CHECK(std::isfinite(value));
    }
    CHECK(residual < .08f && residual < first);
    std::printf("Vulkan PBF density residual %.6f -> %.6f\n", first, residual);
    sage_fluid_destroy(w);
    /* M19-format SDF sampled and collided on GPU, without CPU particle readback per tick. */
    float distances[8] = {-1, -1, 1, 1, -1, -1, 1, 1};
    SagePhysMeshSdf sdf = {};
    sdf.dim_x = sdf.dim_y = sdf.dim_z = 2;
    sdf.voxel_size_m = 2;
    sdf.distances = distances;
    for (int k = 0; k < 3; ++k) {
        sdf.aabb_min[k] = -1;
        sdf.aabb_max[k] = 1;
    }
    SageFluidSdfCollider sc = {};
    sc.sdf = &sdf;
    sc.scale = 1;
    SageFluidCollider collider = {&sc, sage_fluid_mesh_distance, nullptr};
    cfg.gravity[1] = -9.81f;
    w = sage_fluid_create(&cfg, nullptr);
    CHECK(w);
    p.position[1] = .3f;
    CHECK(sage_fluid_emit(w, &p, 1) == SAGE_OK);
    for (int i = 0; i < 90; ++i)
        CHECK(tick(gpu, w, cfg.fixed_dt, &collider, 1) == SAGE_OK);
    CHECK(sage_fluid_readback(w, &out, 1) == SAGE_OK);
    CHECK(out.position[1] >= cfg.spacing_m * .45f - 1e-4f && out.position[1] < .1f);
    sage_fluid_destroy(w);
    /* Actual 4k..32k GPU allocations and dispatches, capped at 8 MiB. */
    for (uint32_t n : {4096u, 16384u, 32768u}) {
        cfg = sage_fluid_config_default();
        cfg.backend = SAGE_FLUID_VK_PBF;
        cfg.gpu = gpu;
        cfg.capacity = n;
        cfg.gravity[1] = 0;
        cfg.spacing_m = .035f;
        w = sage_fluid_create(&cfg, nullptr);
        CHECK(w);
        particles.assign(n, {});
        uint32_t edge = n == 4096 ? 16 : 32;
        for (uint32_t i = 0; i < n; ++i) {
            particles[i].position[0] = ((int)(i % edge) - (int)edge / 2) * cfg.spacing_m;
            particles[i].position[1] = ((int)(i / edge % edge) - (int)edge / 2) * cfg.spacing_m;
            particles[i].position[2] = ((int)(i / (edge * edge)) - (int)edge / 2) * cfg.spacing_m;
        }
        CHECK(sage_fluid_emit(w, particles.data(), n) == SAGE_OK);
        CHECK(tick(gpu, w, cfg.fixed_dt) == SAGE_OK);
        std::vector<double> timings;
        for (int i = 0; i < 5; ++i) {
            auto t = std::chrono::steady_clock::now();
            CHECK(tick(gpu, w, cfg.fixed_dt) == SAGE_OK);
            CHECK(sage_gpu_device_wait_idle(gpu) == SAGE_OK);
            timings.push_back(
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t)
                    .count());
        }
        SageFluidStats stats;
        sage_fluid_stats(w, &stats);
        CHECK(stats.gpu_bytes <= SAGE_FLUID_MEMORY_LIMIT && stats.particle_count == n);
        std::sort(timings.begin(), timings.end());
        CHECK(sage_fluid_readback(w, particles.data(), n) == SAGE_OK);
        for (auto &item : particles)
            for (float value : item.position)
                CHECK(std::isfinite(value));
        std::printf("Vulkan PBF %u: %llu GPU bytes, %llu host bytes, median %.3f ms/step (5 "
                    "measured samples)\n",
                    n, (unsigned long long)stats.gpu_bytes,
                    (unsigned long long)stats.allocated_bytes, timings[2]);
        sage_fluid_destroy(w);
    }
    return 0;
}
int main() {
    SageGpuDeviceConfig c = sage_gpu_device_config_default();
    c.preferred_backend = SAGE_GPU_BACKEND_VULKAN;
    c.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    SageGpuDevice *gpu = sage_gpu_device_create(&c);
    if (!gpu) {
        puts("SKIP: Vulkan ICD unavailable");
        return 77;
    }
    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    std::printf("GPU: %s\n", info.device_name);
    int result = run(gpu);
    sage_gpu_device_destroy(gpu);
    return result;
}
