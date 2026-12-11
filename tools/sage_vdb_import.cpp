// SPDX-License-Identifier: Apache-2.0
// Host-only OpenVDB boundary. No OpenVDB symbols enter runtime or pack archives.
#include "sage/sage_volume_pack.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <openvdb/openvdb.h>
#include <openvdb/tools/Interpolation.h>
#include <string>
#include <vector>

#ifdef SAGE_VIBRANT_VBR_COOK
#include "sage_vbr_import.h"
#endif

struct VdbInput {
    std::vector<std::string> frames;
    std::string density = "density", temperature = "temperature";
    SageVolumeBuildDesc desc{};
};
static SageResult read_vdb_frame(void *raw, uint32_t frame, SageVolumeSample *out, size_t count) {
    auto &input = *static_cast<VdbInput *>(raw);
    try {
        openvdb::io::File file(input.frames.at(frame));
        file.open();
        auto density = openvdb::gridPtrCast<openvdb::FloatGrid>(file.readGrid(input.density));
        openvdb::FloatGrid::Ptr temperature;
        if (input.temperature != "-")
            temperature =
                openvdb::gridPtrCast<openvdb::FloatGrid>(file.readGrid(input.temperature));
        file.close();
        if (!density || (input.temperature != "-" && !temperature)) {
            std::fprintf(stderr, "Frame %u: selected grids must be scalar float grids\n", frame);
            return SAGE_ERR_ARGUMENT;
        }
        // Both channels use their own transforms, including translated/rotated grids.
        openvdb::tools::GridSampler<openvdb::FloatGrid, openvdb::tools::BoxSampler> ds(*density);
        const auto &d = input.desc;
        for (size_t i = 0; i < count; ++i) {
            openvdb::Vec3d p(d.origin[0] + (i % d.dimensions[0] + .5) * d.voxel_size_m,
                             d.origin[1] +
                                 (i / d.dimensions[0] % d.dimensions[1] + .5) * d.voxel_size_m,
                             d.origin[2] + (i / ((size_t)d.dimensions[0] * d.dimensions[1]) + .5) *
                                               d.voxel_size_m);
            out[i].density = ds.wsSample(p);
            out[i].temperature_k = 0;
            if (temperature) {
                openvdb::tools::GridSampler<openvdb::FloatGrid, openvdb::tools::BoxSampler> ts(
                    *temperature);
                out[i].temperature_k = ts.wsSample(p);
            }
        }
        return SAGE_OK;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "Frame %u: %s\n", frame, e.what());
        return SAGE_ERR_ARGUMENT;
    }
}
#ifndef SAGE_VDB_IMPORT_TEST
static float number(const char *s) {
    char *end = nullptr;
    float n = std::strtof(s, &end);
    if (!s[0] || *end || !std::isfinite(n))
        throw std::invalid_argument("invalid numeric argument");
    return n;
}
int main(int argc, char **argv) {
    try {
        VdbInput input;
        auto &d = input.desc;
        d.frames_per_second = 24;
        d.voxel_size_m = 1;
        d.mip_levels = 1;
        d.density_max = 1;
        d.temperature_max_k = 6500;
        d.encoding = SAGE_VOLUME_ENCODING_FP16;
        std::string output;
        std::string volume_format = "vdb1";
        int brick_budget = 4 + 4 * 512;
        for (int i = 1; i < argc; ++i) {
            std::string key = argv[i];
            auto next = [&]() {
                if (++i >= argc)
                    throw std::invalid_argument("missing option value");
                return argv[i];
            };
            if (key == "--output")
                output = next();
            else if (key == "--dims")
                for (auto &v : d.dimensions) {
                    float n = number(next());
                    if (n < 1 || n > 256 || n != std::floor(n))
                        throw std::invalid_argument("dimensions must be integers in [1,256]");
                    v = (uint32_t)n;
                }
            else if (key == "--origin")
                for (auto &v : d.origin)
                    v = number(next());
            else if (key == "--voxel-size")
                d.voxel_size_m = number(next());
            else if (key == "--fps")
                d.frames_per_second = number(next());
            else if (key == "--density-max")
                d.density_max = number(next());
            else if (key == "--temperature-max")
                d.temperature_max_k = number(next());
            else if (key == "--density-grid")
                input.density = next();
            else if (key == "--temperature-grid")
                input.temperature = next();
            else if (key == "--encoding") {
                std::string e = next();
                if (e != "fp16" && e != "u8")
                    throw std::invalid_argument("encoding must be fp16 or u8");
                d.encoding = e == "fp16" ? SAGE_VOLUME_ENCODING_FP16 : SAGE_VOLUME_ENCODING_UINT8;
            } else if (key == "--volume-format" || key.rfind("--volume-format=", 0) == 0) {
                volume_format = key == "--volume-format" ? next() : key.substr(16);
                if (volume_format != "vdb1" && volume_format != "vbr")
                    throw std::invalid_argument("volume-format must be vdb1 or vbr");
            } else if (key == "--brick-budget" || key.rfind("--brick-budget=", 0) == 0) {
                brick_budget = std::atoi(key == "--brick-budget" ? next() : key.substr(15).c_str());
                if (brick_budget < 4 || brick_budget > 4 + 4 * 512 || (brick_budget % 4) != 0)
                    throw std::invalid_argument(
                        "brick-budget must be a multiple of 4 in [4, 2052] bytes");
            } else if (key == "--help") {
                std::puts(
                    "sage_vdb_import --output CACHE --dims X Y Z [--origin X Y Z] [--voxel-size "
                    "METERS]\n"
                    "  [--fps N] [--density-max N] [--temperature-max K] [--encoding fp16|u8]\n"
                    "  [--density-grid NAME] [--temperature-grid NAME|-]\n"
                    "  [--volume-format vdb1|vbr] [--brick-budget BYTES] FRAME.vdb ...\n"
                    "vdb1 (default) writes a portable SAGEVDB1 cache; explicit bounds crop/resample "
                    "input grids.\n"
                    "vbr writes a Vibrant VBR1 HAAR_Q8 container (M20.5 tier 3; density-only, "
                    "native grid topology).\n"
                    "Temperature values must be kelvin. Defaults: origin 0, voxel 1m, fps 24, "
                    "maxima 1/6500K, fp16.");
                return 0;
            } else if (key.rfind("--", 0) == 0)
                throw std::invalid_argument("unknown option " + key);
            else
                input.frames.push_back(key);
        }
        if (output.empty() || input.frames.empty() || input.frames.size() > 65536)
            throw std::invalid_argument(
                "provide --output, --dims and an ordered list of .vdb frames; see --help");
        uint32_t dim = std::max(d.dimensions[0], std::max(d.dimensions[1], d.dimensions[2]));
        while (dim > 1) {
            dim = (dim + 1) / 2;
            ++d.mip_levels;
        }
        d.frame_count = (uint32_t)input.frames.size();
        d.context = &input;
        d.read_frame = read_vdb_frame;
        openvdb::initialize();
        if (volume_format == "vbr") {
#ifdef SAGE_VIBRANT_VBR_COOK
            /* Exclusive creation avoids silently replacing an existing cache. */
            FILE *existing = std::fopen(output.c_str(), "rb");
            if (existing) {
                std::fclose(existing);
                throw std::runtime_error("cannot create output (must not exist)");
            }
            sage_vbr::CookOptions opt;
            opt.fps = d.frames_per_second;
            opt.density_grid = input.density;
            opt.budget_bytes = brick_budget;
            std::string error;
            if (!sage_vbr::cook_vdb_files(input.frames, output, opt, &error))
                throw std::runtime_error(error);
            std::printf("Cooked %zu frames to VBR1 (HAAR_Q8): %s\n", input.frames.size(),
                        output.c_str());
            return 0;
#else
            throw std::runtime_error(
                "--volume-format=vbr requires SAGE_ENABLE_VIBRANT=ON and NanoVDB (host cook)");
#endif
        }
        uint8_t *bytes = nullptr;
        size_t size = 0;
        SageResult result = sage_volume_compile(&d, nullptr, &bytes, &size);
        if (result != SAGE_OK) {
            std::fprintf(stderr, "Volume compilation failed: %d\n", result);
            return 1;
        }
        // Exclusive creation avoids silently replacing an existing cache.
        FILE *file = std::fopen(output.c_str(), "wbx");
        if (!file) {
            sage_free(nullptr, bytes);
            throw std::runtime_error("cannot create output (must not exist)");
        }
        bool ok = std::fwrite(bytes, 1, size, file) == size;
        ok = std::fclose(file) == 0 && ok;
        sage_free(nullptr, bytes);
        if (!ok) {
            std::remove(output.c_str());
            throw std::runtime_error("output write failed");
        }
        std::printf("Compiled %u frames, %zu bytes: %s\n", d.frame_count, size, output.c_str());
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
#endif
