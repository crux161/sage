// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// PNanoVDB topology blob (DESIGN.md §3.3): root/upper/lower nodes verbatim + leaf
// headers, leaf value arrays omitted. Values are resolved at runtime via
// LeafDesc.brickSlot -> atlas; the blob drives traversal/HDDA only (M5).
#pragma once

#ifdef VIBRANT_HAVE_OPENVDB

#include <array>
#include <cstdint>
#include <vector>

#include <openvdb/openvdb.h>

namespace vibrant::core {

// Layout constants for the FP16 NanoVDB grid type (PNanoVDB grid type 15).
// Verified by static_assert in topology.cpp against NanoVDB's own types.
inline constexpr uint32_t kTopoLeafHeaderBytes = 96;   // bbox + value_mask + min/max/avg/stddev
inline constexpr uint32_t kTopoLeafStrideBytes = 1120; // header + 512 * FP16 (source stride)
inline constexpr uint32_t kTopoLowerStrideBytes = 33856;
inline constexpr uint32_t kTopoLowerTableOffset = 1088;
inline constexpr uint32_t kTopoLowerChildMaskOffset = 544;

struct TopologyBlob {
  std::vector<uint8_t> data;
  std::vector<std::array<int32_t, 3>> leafOrigins;  // per leaf ordinal (offset order)
  uint64_t hash = 0;                                // FNV-1a of data (streamer cache key)
};

// Build a compacted topology blob from an OpenVDB float grid. Leaf headers keep the
// full 96 B block (including the stats fields) so every PNanoVDB leaf accessor except
// value reads stays valid; lower-node child offsets (node-relative int64) are patched
// to the compacted leaf stride. Throws on unsupported grids (blind metadata, wrong type).
TopologyBlob buildTopologyBlob(const openvdb::FloatGrid& grid);

}  // namespace vibrant::core

#endif  // VIBRANT_HAVE_OPENVDB