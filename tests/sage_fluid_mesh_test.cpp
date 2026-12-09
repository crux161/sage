/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_asset.h"
#include "sage/sage_fluid.h"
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
int main(int argc, char **argv) {
    CHECK(argc == 2);
    SageVfs *vfs = sage_vfs_stdio_create(argv[1], nullptr);
    CHECK(vfs);
    SageAssetManager *assets = sage_asset_manager_create(nullptr, nullptr);
    CHECK(assets);
    CHECK(sage_asset_mount_pack(assets, vfs, "demo.sagepack") == SAGE_OK);
    SageAssetHandle h = 0;
    CHECK(sage_asset_load(assets, "meshes/hollow_bowl", SAGE_ASSET_MESH, &h) == SAGE_OK);
    SageMeshAssetView mesh = {};
    CHECK(sage_asset_get_mesh(assets, h, &mesh) == SAGE_OK);
    std::vector<float> positions(mesh.vertex_count * 3);
    for (uint32_t i = 0; i < mesh.vertex_count; ++i)
        for (int k = 0; k < 3; ++k)
            positions[3 * i + k] = mesh.vertices[i].position[k];
    SagePhysMeshSdf sdf = {};
    CHECK(sage_phys_build_mesh_sdf(positions.data(), mesh.vertex_count, mesh.indices,
                                   mesh.index_count, 80, &sdf) == SAGE_OK);
    sage_asset_release(assets, h);
    sage_asset_manager_destroy(assets);
    sage_vfs_destroy(vfs);
    SageFluidSdfCollider body = {};
    body.sdf = &sdf;
    body.scale = 1;
    SageFluidCollider collider = {&body, sage_fluid_mesh_distance, nullptr};
    SageFluidConfig cfg = sage_fluid_config_default();
    cfg.capacity = 512;
    cfg.spacing_m = .035f;
    cfg.iterations = 6;
    SageFluidWorld *fluid = sage_fluid_create(&cfg, nullptr);
    CHECK(fluid);
    std::vector<SageFluidParticle> drops(216);
    for (uint32_t i = 0; i < drops.size(); ++i) {
        auto &p = drops[i];
        p.position[0] = ((int)(i % 6) - 3) * cfg.spacing_m;
        p.position[1] = .7f + (i / 6 % 6) * cfg.spacing_m;
        p.position[2] = ((int)(i / 36) - 3) * cfg.spacing_m;
        p.temperature_k = 293;
    }
    CHECK(sage_fluid_emit(fluid, drops.data(), (uint32_t)drops.size()) == SAGE_OK);
    auto start = std::chrono::steady_clock::now();
    float worst = 0;
    for (int tick = 0; tick < 360; ++tick) {
        CHECK(sage_fluid_advance(fluid, cfg.fixed_dt, nullptr, &collider, 1) == SAGE_OK);
        uint32_t count;
        const auto *p = sage_fluid_particles(fluid, &count);
        for (uint32_t i = 0; i < count; ++i) {
            float distance = sage_phys_mesh_sdf_sample(&sdf, p[i].position, nullptr);
            worst = fmaxf(worst, cfg.spacing_m * .45f - distance);
            CHECK(std::isfinite(p[i].position[1]));
        }
    }
    uint32_t count;
    const auto *p = sage_fluid_particles(fluid, &count);
    uint32_t inside = 0;
    float min_y = 100, max_y = -100;
    for (uint32_t i = 0; i < count; ++i) {
        float y = p[i].position[1];
        min_y = fminf(y, min_y);
        max_y = fmaxf(y, max_y);
        if (y > .1f && y < .465f)
            ++inside;
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                    .count() /
                360;
    std::printf("M19 render-mesh hollow bowl: %u/%u particles inside; y=[%.4f,%.4f], worst SDF "
                "penetration %.6f m, %.3f ms/step\n",
                inside, count, min_y, max_y, worst, ms);
    CHECK(inside == count);
    CHECK(worst < .002f);
    sage_fluid_destroy(fluid);
    sage_phys_mesh_sdf_free(&sdf);
    return 0;
}
