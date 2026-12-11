// SPDX-License-Identifier: Apache-2.0
// Host-only synthetic VBR1 fixture generator for the M20.5 demo and tests.
// Mirrors examples/raylib/fluid_demo.cpp's procedural explosion in the native index
// topology so no input .vdb files are required at build time.
#include "sage_vbr_import.h"

#include <openvdb/io/File.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

void explosion_density(uint32_t frame, uint32_t dim, std::vector<float>& out) {
    const float fps = 24.0f;
    const float t = (float)frame / fps;
    const float phase = fmodf(t, 2.0f);
    out.resize((size_t)dim * dim * dim);
    for (uint32_t z = 0; z < dim; ++z)
        for (uint32_t y = 0; y < dim; ++y)
            for (uint32_t x = 0; x < dim; ++x) {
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
                float fade = 1.0f - phase * .7f;
                fade = fade < 0 ? 0 : (fade > 1 ? 1 : fade);
                out[(size_t)x + dim * (y + (size_t)dim * z)] = (core + shell) * 9.0f * fade;
            }
}

}  // namespace

int main(int argc, char** argv) {
    const char* output = nullptr;
    const char* emit_vdb = nullptr; /* optional: first frame as OpenVDB for CLI cook tests */
    uint32_t frames = 48, dim = 32;
    float fps = 24.0f;
    int budget = 4 + 4 * 512;
    float origin[3] = {-1.5f, -1.5f, -1.5f};
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--output") && i + 1 < argc)
            output = argv[++i];
        else if (!std::strcmp(argv[i], "--emit-vdb") && i + 1 < argc)
            emit_vdb = argv[++i];
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc)
            frames = (uint32_t)std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--dim") && i + 1 < argc)
            dim = (uint32_t)std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--fps") && i + 1 < argc)
            fps = (float)std::atof(argv[++i]);
        else if (!std::strcmp(argv[i], "--budget") && i + 1 < argc)
            budget = std::atoi(argv[++i]);
        else {
            std::fprintf(stderr,
                         "usage: sage_vbr_fixture --output FILE.vbr [--frames N] [--dim N] "
                         "[--fps F] [--budget BYTES] [--emit-vdb FRAME0.vdb]\n");
            return 2;
        }
    }
    if (!output)
        return 2;
    if (dim < 8 || dim > 256 || dim % 8 || frames == 0 || frames > 1024 ||
        budget < 4 || budget > 4 + 4 * 512)
        return 2;
    const float voxel = 3.0f / (float)dim;
    openvdb::initialize();
    std::vector<openvdb::FloatGrid::Ptr> grids;
    std::vector<float> density;
    for (uint32_t f = 0; f < frames; ++f) {
        explosion_density(f, dim, density);
        grids.push_back(sage_vbr::grid_from_density(density.data(), dim, origin, voxel));
    }
    if (emit_vdb) {
        grids[0]->setName("density");
        openvdb::io::File file(emit_vdb);
        openvdb::GridPtrVec vec;
        vec.push_back(grids[0]);
        file.write(vec);
        file.close();
        std::printf("wrote frame 0 (%u^3) to %s\n", dim, emit_vdb);
    }
    sage_vbr::CookOptions opt;
    opt.fps = fps;
    opt.budget_bytes = budget;
    std::string error;
    if (!sage_vbr::write_container(grids, output, opt, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    std::printf("wrote %u frames (%u^3) to %s\n", frames, dim, output);
    return 0;
}
