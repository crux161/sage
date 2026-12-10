// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/core/frame_encoder.hpp"

#ifdef VIBRANT_HAVE_OPENVDB

#include <algorithm>
#include <array>
#include <limits>

#include "vibrant/core/codec.hpp"
#include "vibrant/core/topology.hpp"

namespace vibrant::core {

FramePacketData encodeFrame(const openvdb::FloatGrid& grid, uint32_t frameIndex, int budgetBytes) {
  const auto topo = buildTopologyBlob(grid);
  const uint32_t n = static_cast<uint32_t>(topo.leafOrigins.size());

  FramePacketData out;
  out.topology = topo.data;
  out.topologyHash = topo.hash;
  out.leafDescs.resize(n);
  out.brickOffsets.resize(n);
  out.payload.reserve(uint64_t(n) * budgetBytes);

  const auto& tree = grid.tree();
  const float background = grid.background();
  std::array<int32_t, 3> bbMin{std::numeric_limits<int32_t>::max(),
                               std::numeric_limits<int32_t>::max(),
                               std::numeric_limits<int32_t>::max()};
  std::array<int32_t, 3> bbMax{std::numeric_limits<int32_t>::min(),
                               std::numeric_limits<int32_t>::min(),
                               std::numeric_limits<int32_t>::min()};
  bool anyActive = false;

  float values[kBrickVoxels];
  for (uint32_t b = 0; b < n; ++b) {
    const auto& org = topo.leafOrigins[b];
    const openvdb::Coord c(org[0], org[1], org[2]);
    const auto* leaf = tree.probeLeaf(c);

    uint32_t subOcc = 0;
    if (leaf) {
      for (int i = 0; i < kBrickVoxels; ++i) values[i] = leaf->getValueUnsafe(i);
      if (leaf->onVoxelCount() > 0) {
        anyActive = true;
        for (int k = 0; k < 3; ++k) {
          bbMin[k] = std::min(bbMin[k], org[k]);
          bbMax[k] = std::max(bbMax[k], org[k] + kBrickDim - 1);
        }
        for (int sz = 0; sz < 2; ++sz)
          for (int sy = 0; sy < 2; ++sy)
            for (int sx = 0; sx < 2; ++sx) {
              bool on = false;
              for (int z = 4 * sz; z < 4 * sz + 4 && !on; ++z)
                for (int y = 4 * sy; y < 4 * sy + 4 && !on; ++y)
                  for (int x = 4 * sx; x < 4 * sx + 4; ++x)
                    if (leaf->isValueOn(x + 8 * (y + 8 * z))) { on = true; break; }
              if (on) subOcc |= 1u << (sx + 2 * sy + 4 * sz);
            }
      }
    } else {
      std::fill(values, values + kBrickVoxels, background);
    }

    const auto enc = encodeHaarQ8(values, budgetBytes);
    LeafDesc& ld = out.leafDescs[b];
    ld.brickSlot = kNotResident;
    ld.payloadOffset = static_cast<uint32_t>(out.payload.size());
    ld.codecFlags = makeCodecFlags(CodecId::HaarQ8, kQuantTypeQ8, 1);
    ld.subOccupancy = subOcc;
    ld.quantMin[0] = enc.quant.min;
    ld.quantScale[0] = enc.quant.scale;
    out.brickOffsets[b] = ld.payloadOffset;
    out.payload.insert(out.payload.end(), enc.payload.begin(), enc.payload.end());
  }

  FrameHeader& h = out.header;
  h.activeLeafCount[0] = n;
  h.frameIndex = frameIndex;
  h.frameType = static_cast<uint32_t>(FrameType::Keyframe);
  h.lodLevel = 0;
  h.channelMask = kDensity;
  h.codecId = static_cast<uint32_t>(CodecId::HaarQ8);
  h.brickBytes = static_cast<uint32_t>(budgetBytes);
  if (!anyActive) {
    bbMin = {0, 0, 0};
    bbMax = {0, 0, 0};
  }
  for (int k = 0; k < 3; ++k) {
    h.indexBBoxMin[k] = bbMin[k];
    h.indexBBoxMax[k] = bbMax[k];
  }
  // Uniform-scale transform (NanoVDB requirement): world AABB from index corners.
  const openvdb::Vec3d wMin = grid.transform().indexToWorld(
      openvdb::Vec3d(bbMin[0], bbMin[1], bbMin[2]));
  const openvdb::Vec3d wMax = grid.transform().indexToWorld(
      openvdb::Vec3d(bbMax[0] + 1.0, bbMax[1] + 1.0, bbMax[2] + 1.0));
  for (int k = 0; k < 3; ++k) {
    h.worldBBoxMin[k] = static_cast<float>(wMin[k]);
    h.worldBBoxMax[k] = static_cast<float>(wMax[k]);
  }
  return out;
}

}  // namespace vibrant::core

#endif  // VIBRANT_HAVE_OPENVDB