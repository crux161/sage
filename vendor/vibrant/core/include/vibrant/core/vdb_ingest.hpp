// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// OpenVDB -> NanoVDB ingestion (Phase 1a). Only compiled when VIBRANT_HAVE_OPENVDB.
#pragma once

#ifdef VIBRANT_HAVE_OPENVDB

#include <cstdint>
#include <string>
#include <vector>

namespace vibrant::core {

// A linearized, pointer-free NanoVDB grid buffer (FP16), ready to upload to the GPU.
struct NanoVDBBuffer {
  std::vector<uint8_t> data;
  int dim = 0;
};

// Read the first FloatGrid from a .vdb file and convert to an FP16 NanoVDB grid.
NanoVDBBuffer ingestVdbToFp16NanoVDB(const std::string& path);

// Synthetic spherical density grid -> FP16 NanoVDB, for headless bring-up without a file.
NanoVDBBuffer makeSyntheticFp16NanoVDB(int dim = 64);

}  // namespace vibrant::core

#endif  // VIBRANT_HAVE_OPENVDB
