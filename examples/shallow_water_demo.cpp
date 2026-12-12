/* SPDX-License-Identifier: Apache-2.0 */
/* M29 deterministic river -> floodplain reference. No window or assets needed.
 * --output=map.ppm writes an X/Z depth map (north up), white dashed tile seams.
 * --seconds=60 runs 3600 host ticks; --bench prints reproducible timing tiers.
 * Interactive games can bind this same world through sage_vfx_bind_shallow_water.
 */
#include "sage/sage_stream.h"
#include "sage/sage_swe.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static double bathymetry(double x, double z) {
    double bank = std::min(1.0, std::abs(z - 16) / 2);
    double spread = std::clamp((x - 12) / 8, 0.0, 1.0);
    return bank * (0.9 - 0.75 * spread) - 0.01 * x;
}
static bool write_map(SageSweWorld *w, const char *path) {
    constexpr int side = 512, scale = 8;
    auto *f = std::fopen(path, "wb");
    if (!f)
        return false;
    std::fprintf(f, "P6\n# M29 X/Z depth map, north up, 32 x 32 metres\n%d %d\n255\n", side, side);
    for (int py = 0; py < side; ++py)
        for (int px = 0; px < side; ++px) {
            double x = (px + 0.5) * 32 / side, z = 32 - (py + 0.5) * 32 / side;
            SageSweSample sample{};
            unsigned char rgb[3];
            if (sage_swe_sample(w, x, z, &sample) == SAGE_OK) {
                double h = std::clamp(sample.depth_m, 0.0, 1.0);
                rgb[0] = (unsigned char)(25 + 20 * h);
                rgb[1] = (unsigned char)(150 - 60 * h);
                rgb[2] = (unsigned char)(200 + 45 * h);
            } else {
                double shade = std::clamp((bathymetry(x, z) + 0.5) / 1.5, 0.0, 1.0);
                rgb[0] = (unsigned char)(100 + 65 * shade);
                rgb[1] = (unsigned char)(105 + 65 * shade);
                rgb[2] = (unsigned char)(60 + 55 * shade);
            }
            if ((px == side / 2 || py == side / 2) && ((px + py) / scale) % 2 == 0)
                rgb[0] = rgb[1] = rgb[2] = 235;
            if (std::fwrite(rgb, 1, 3, f) != 3) {
                std::fclose(f);
                return false;
            }
        }
    return std::fclose(f) == 0;
}
static int bench() {
    std::puts("cells,step_p50_ms,step_p95_ms,substeps,solver_requested_bytes,checkpoint_bytes,"
              "balance_error_m3");
    for (unsigned dim : {32u, 64u, 128u, 256u}) {
        auto c = sage_swe_config_default();
        c.dims[0] = c.dims[1] = dim;
        c.cell_size_m = 32.0 / dim;
        auto *w = sage_swe_create(&c, nullptr);
        if (!w)
            return 1;
        std::vector<double> h((size_t)dim * dim), b(h.size());
        for (unsigned t = 0; t < 2; ++t) {
            for (unsigned z = 0; z < dim; ++z)
                for (unsigned x = 0; x < dim; ++x) {
                    size_t i = x + (size_t)dim * z;
                    double xx = (x + 0.5) * c.cell_size_m + 32 * t;
                    b[i] = 0.1 * std::sin(xx * 0.2) * std::sin((z + 0.5) * c.cell_size_m * 0.2);
                    h[i] = std::max(0.0, (xx < 20 ? 0.5 : 0.02) - b[i]);
                }
            if (sage_swe_tile_add(w, t, 0, b.data(), h.data(), nullptr) != SAGE_OK)
                return 1;
        }
        std::vector<double> times;
        for (int i = 0; i < 26; ++i) {
            auto start = std::chrono::steady_clock::now();
            if (sage_swe_step(w, 1.0 / 60) != SAGE_OK)
                return 1;
            double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                    .count();
            if (i >= 5)
                times.push_back(ms);
        }
        std::sort(times.begin(), times.end());
        SageSweStats s{};
        sage_swe_get_stats(w, &s);
        std::printf("%u,%.5f,%.5f,%u,%zu,%zu,%.6g\n", 2 * dim * dim, times[10], times[19],
                    s.last_substeps, s.allocated_bytes, sage_swe_checkpoint_size(w),
                    s.balance_error_m3);
        sage_swe_destroy(w);
    }
    return 0;
}
int main(int argc, char **argv) {
    double seconds = 60;
    const char *output = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--bench"))
            return bench();
        if (!std::strncmp(argv[i], "--seconds=", 10)) {
            char *end = nullptr;
            seconds = std::strtod(argv[i] + 10, &end);
            if (!end || *end)
                return 1;
        } else if (!std::strncmp(argv[i], "--output=", 9))
            output = argv[i] + 9;
        else {
            std::fprintf(stderr,
                         "Usage: sage_swe_demo [--seconds=60] [--output=map.ppm] [--bench]\n");
            return 1;
        }
    }
    if (!std::isfinite(seconds) || seconds <= 0 || seconds > 600)
        return 1;
    auto c = sage_swe_config_default();
    c.dims[0] = c.dims[1] = 32;
    c.cell_size_m = 0.5;
    c.friction_per_s = 0.04;
    c.boundary[SAGE_SWE_WEST].mode = SAGE_SWE_STAGE;
    c.boundary[SAGE_SWE_WEST].surface_m = 0.55;
    c.boundary[SAGE_SWE_WEST].velocity_mps[0] = 1;
    c.boundary[SAGE_SWE_EAST].mode = SAGE_SWE_OUTFLOW;
    auto *w = sage_swe_create(&c, nullptr);
    if (!w)
        return 1;
    for (int tz = 0; tz < 2; ++tz)
        for (int tx = 0; tx < 2; ++tx) {
            SageTerrainTile terrain{};
            terrain.cell_x = tx;
            terrain.cell_z = tz;
            terrain.grid_size = 17;
            terrain.cell_size_m = 16;
            terrain.origin_x = 16.f * tx;
            terrain.origin_z = 16.f * tz;
            for (int z = 0; z < 17; ++z)
                for (int x = 0; x < 17; ++x)
                    terrain.heights[x + 17 * z] = (float)bathymetry(16 * tx + x, 16 * tz + z);
            if (sage_terrain_seed_water(&terrain, w, -0.5) != SAGE_OK) {
                sage_swe_destroy(w);
                return 1;
            }
        }
    auto start = std::chrono::steady_clock::now();
    for (double elapsed = 0; elapsed < seconds;) {
        double dt = std::min(1.0 / 60, seconds - elapsed);
        if (sage_swe_step(w, dt) != SAGE_OK) {
            sage_swe_destroy(w);
            return 1;
        }
        elapsed += dt;
    }
    SageSweStats s{};
    sage_swe_get_stats(w, &s);
    unsigned wet = 0, floodplain = 0;
    SageSweTileView tile{};
    for (unsigned t = 0; sage_swe_tile_at(w, t, &tile) == SAGE_OK; ++t)
        for (unsigned z = 0; z < 32; ++z)
            for (unsigned x = 0; x < 32; ++x) {
                double wx = tile.origin_xz[0] + (x + 0.5) * 0.5,
                       wz = tile.origin_xz[1] + (z + 0.5) * 0.5;
                if (tile.depth_m[x + 32 * z] > 1e-4) {
                    ++wet;
                    if (wx > 20 && std::abs(wz - 16) > 3)
                        ++floodplain;
                }
            }
    std::printf(
        "river/floodplain: %.3f s, 4 tiles / 4096 cells, %.2f ms total, wet cells %u, floodplain "
        "cells %u\n",
        s.time_s,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
        wet, floodplain);
    std::printf("volume %.9g m3, boundary net %.9g m3, balance error %.3g m3, exchanged %.9g m3, "
                "solver %zu bytes\n",
                s.volume_m3, s.boundary_net_m3, s.balance_error_m3, s.tile_exchange_m3,
                s.allocated_bytes);
    bool ok = std::abs(s.balance_error_m3) < 1e-8 && (!output || write_map(w, output));
    if (seconds >= 60 && floodplain == 0)
        ok = false;
    sage_swe_destroy(w);
    return ok ? 0 : 1;
}
