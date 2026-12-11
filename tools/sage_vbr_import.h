// SPDX-License-Identifier: Apache-2.0
// Host-only Vibrant .vbr cooking. OpenVDB/NanoVDB stay out of runtime archives;
// this header is included by sage_vdb_import (--volume-format=vbr), the
// synthetic fixture generator and the M20.5 tests.
#ifndef SAGE_VBR_IMPORT_H
#define SAGE_VBR_IMPORT_H

#include <openvdb/openvdb.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "vibrant/core/container.hpp"
#include "vibrant/core/frame_encoder.hpp"
#include "vibrant/core/frame_header.hpp"

namespace sage_vbr {

struct CookOptions {
    float fps = 24.0f;
    int budget_bytes = 4 + 4 * 512; /* full HAAR_Q8 payload: near lossless */
    std::string density_grid = "density";
};

/* Builds an OpenVDB FloatGrid from a dense density field on an isotropic,
 * translated index domain: world = origin + (index + 0.5) * voxel (centres). */
inline openvdb::FloatGrid::Ptr grid_from_density(const float* density, uint32_t dim,
                                                 const float origin[3], float voxel,
                                                 float active_threshold = 1e-4f) {
    openvdb::FloatGrid::Ptr grid = openvdb::FloatGrid::create(0.0f);
    openvdb::math::Transform::Ptr transform =
        openvdb::math::Transform::createLinearTransform((double)voxel);
    transform->postTranslate(openvdb::Vec3d(origin[0], origin[1], origin[2]));
    grid->setTransform(transform);
    grid->setGridClass(openvdb::GRID_FOG_VOLUME);
    auto accessor = grid->getAccessor();
    for (uint32_t z = 0; z < dim; ++z)
        for (uint32_t y = 0; y < dim; ++y)
            for (uint32_t x = 0; x < dim; ++x) {
                const float v = density[(size_t)x + dim * (y + (size_t)dim * z)];
                if (v > active_threshold)
                    accessor.setValue(openvdb::Coord((int)x, (int)y, (int)z), v);
            }
    return grid;
}

inline openvdb::FloatGrid::Ptr read_density_grid(const std::string& path,
                                                 const std::string& name,
                                                 std::string* error) {
    try {
        openvdb::io::File file(path);
        file.open();
        openvdb::FloatGrid::Ptr grid =
            openvdb::gridPtrCast<openvdb::FloatGrid>(file.readGrid(name));
        file.close();
        if (!grid && error)
            *error = path + ": grid '" + name + "' is missing or not a scalar FloatGrid";
        return grid;
    } catch (const std::exception& e) {
        if (error)
            *error = path + ": " + e.what();
        return nullptr;
    }
}

/* Serializes the grids as one keyframe per frame into a VBR1 container. */
inline bool write_container(const std::vector<openvdb::FloatGrid::Ptr>& grids,
                            const std::string& out_path, const CookOptions& opt,
                            std::string* error) {
    if (grids.empty()) {
        if (error) *error = "vbr cook: no frames";
        return false;
    }
    vibrant::core::VbrWriter writer;
    if (!writer.open(out_path, opt.fps, 0u, vibrant::core::kDensity)) {
        if (error) *error = "vbr cook: cannot create " + out_path;
        return false;
    }
    vibrant::core::CodecRegistryEntry codec{};
    codec.codecId = static_cast<uint32_t>(vibrant::core::CodecId::HaarQ8);
    codec.brickBytes = (uint32_t)opt.budget_bytes;
    std::snprintf(codec.name, sizeof(codec.name), "HAAR_Q8");
    codec.decodeShaderHash = 0;
    writer.addCodec(codec);
    try {
        for (size_t i = 0; i < grids.size(); ++i) {
            if (!grids[i]) {
                if (error) *error = "vbr cook: null grid";
                writer.close();
                return false;
            }
            vibrant::core::FramePacketData packet =
                vibrant::core::encodeFrame(*grids[i], (uint32_t)i, opt.budget_bytes);
            writer.addFrame(packet);
        }
        if (!writer.finalize()) {
            if (error) *error = "vbr cook: finalize failed";
            return false;
        }
    } catch (const std::exception& e) {
        writer.close();
        if (error) *error = std::string("vbr cook: ") + e.what();
        return false;
    }
    return true;
}

/* Reads each .vdb file's density grid in order and cooks a .vbr. */
inline bool cook_vdb_files(const std::vector<std::string>& frames, const std::string& out_path,
                           const CookOptions& opt, std::string* error) {
    std::vector<openvdb::FloatGrid::Ptr> grids;
    grids.reserve(frames.size());
    for (const std::string& path : frames) {
        openvdb::FloatGrid::Ptr grid = read_density_grid(path, opt.density_grid, error);
        if (!grid)
            return false;
        grids.push_back(grid);
    }
    return write_container(grids, out_path, opt, error);
}

}  // namespace sage_vbr

#endif
