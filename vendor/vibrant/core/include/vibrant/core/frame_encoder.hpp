// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// Offline frame encoder (DESIGN.md §3.1/§4.3): OpenVDB grid -> topology blob +
// per-leaf HAAR_Q8 bricks + LeafDesc table + FrameHeader (G2 tight AABB, G3 fields).
#pragma once

#ifdef VIBRANT_HAVE_OPENVDB

#include <cstdint>

#include <openvdb/openvdb.h>

#include "vibrant/core/container.hpp"

namespace vibrant::core {

// Encodes the density channel of `grid` as one keyframe packet. Leaf ordinals match
// the topology blob's leaf offset order; brick values come from the original FP32
// OpenVDB leaves (not the FP16 topology build), so codec error stays Q8+Haar-only.
FramePacketData encodeFrame(const openvdb::FloatGrid& grid, uint32_t frameIndex, int budgetBytes);

}  // namespace vibrant::core

#endif  // VIBRANT_HAVE_OPENVDB