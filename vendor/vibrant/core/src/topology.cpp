// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/core/topology.hpp"

#ifdef VIBRANT_HAVE_OPENVDB

#include <nanovdb/NanoVDB.h>
#include <nanovdb/tools/CreateNanoGrid.h>

#include <cstring>
#include <stdexcept>

#include "vibrant/core/container.hpp"

namespace vibrant::core {
namespace {

using LeafDataFp16 = nanovdb::LeafData<nanovdb::Fp16, nanovdb::Coord, nanovdb::Mask, 3>;
using LowerDataFp16 = nanovdb::InternalData<nanovdb::LeafNode<nanovdb::Fp16>, 4>;

static_assert(sizeof(LeafDataFp16) == kTopoLeafStrideBytes, "FP16 leaf stride mismatch");
// mCode is the trailing member; sizeof-difference avoids offsetof on a non-standard-layout type.
static_assert(sizeof(LeafDataFp16) - sizeof(LeafDataFp16::mCode) == kTopoLeafHeaderBytes,
              "FP16 leaf header mismatch");
static_assert(sizeof(LowerDataFp16) == kTopoLowerStrideBytes, "FP16 lower stride mismatch");
static_assert(offsetof(LowerDataFp16, mTable) == kTopoLowerTableOffset, "lower table offset mismatch");
static_assert(offsetof(LowerDataFp16, mChildMask) == kTopoLowerChildMaskOffset, "lower child mask mismatch");
static_assert(sizeof(nanovdb::GridData) == 672, "GridData layout mismatch");

}  // namespace

TopologyBlob buildTopologyBlob(const openvdb::FloatGrid& grid) {
  auto handle = nanovdb::tools::createNanoGrid<openvdb::FloatGrid, nanovdb::Fp16>(grid);
  const uint8_t* src = static_cast<const uint8_t*>(handle.buffer().data());
  const auto* g = handle.grid<nanovdb::Fp16>();
  if (g->gridType() != nanovdb::GridType::Fp16)
    throw std::runtime_error("topology: expected FP16 NanoVDB grid");
  if (g->mBlindMetadataCount != 0)
    throw std::runtime_error("topology: blind metadata not supported");

  const auto* td = g->tree().data();
  const uint32_t leafCount = td->mNodeCount[0];
  const uint32_t lowerCount = td->mNodeCount[1];
  const uint8_t* treeBase = reinterpret_cast<const uint8_t*>(td);
  const uint8_t* leafStart = treeBase + td->mNodeOffset[0];
  const uint8_t* lowerStart = treeBase + td->mNodeOffset[1];

  TopologyBlob out;
  const uint64_t leafBytes = uint64_t(leafStart - src);
  if (leafCount == 0) {
    out.data.assign(src, src + g->gridSize());
  } else {
    out.data.resize(leafBytes + uint64_t(leafCount) * kTopoLeafHeaderBytes);
    std::memcpy(out.data.data(), src, leafBytes);
    out.leafOrigins.resize(leafCount);
    for (uint32_t i = 0; i < leafCount; ++i) {
      const uint8_t* leaf = leafStart + uint64_t(i) * kTopoLeafStrideBytes;
      std::memcpy(out.data.data() + leafBytes + uint64_t(i) * kTopoLeafHeaderBytes,
                  leaf, kTopoLeafHeaderBytes);
      // bbox_min is the tight ACTIVE bbox (PNanoVDB HDDA); the 8^3 leaf origin is
      // its floor to a multiple of 8 (works for negative coordinates too).
      int32_t bmin[3];
      std::memcpy(bmin, leaf, 12);
      for (int k = 0; k < 3; ++k) out.leafOrigins[i][k] = bmin[k] & ~7;
    }

    // Leaf child offsets are node-relative int64 (NanoVDB InternalData::Tile).
    // Everything before the leaves is copied verbatim, so only lower->leaf entries move.
    for (uint32_t j = 0; j < lowerCount; ++j) {
      const uint8_t* srcLower = lowerStart + uint64_t(j) * kTopoLowerStrideBytes;
      uint8_t* blobLower = out.data.data() + (srcLower - src);
      const uint32_t* mask =
          reinterpret_cast<const uint32_t*>(srcLower + kTopoLowerChildMaskOffset);
      for (uint32_t n = 0; n < 4096; ++n) {
        if (!((mask[n >> 5] >> (n & 31)) & 1u)) continue;
        int64_t oldRel;
        std::memcpy(&oldRel, srcLower + kTopoLowerTableOffset + 8 * n, 8);
        const uint8_t* oldAbs = srcLower + oldRel;
        if (oldAbs < leafStart)
          throw std::runtime_error("topology: lower child is not a leaf");
        const uint64_t d = uint64_t(oldAbs - leafStart);
        if (d % kTopoLeafStrideBytes != 0)
          throw std::runtime_error("topology: misaligned leaf child offset");
        const uint32_t ordinal = static_cast<uint32_t>(d / kTopoLeafStrideBytes);
        if (ordinal >= leafCount)
          throw std::runtime_error("topology: leaf ordinal out of range");
        const int64_t newRel =
            int64_t(leafBytes + uint64_t(ordinal) * kTopoLeafHeaderBytes) - int64_t(srcLower - src);
        std::memcpy(blobLower + kTopoLowerTableOffset + 8 * n, &newRel, 8);
      }
    }
  }

  // The blob is a derived artifact: resize the grid, drop the (now invalid) checksum,
  // and point blind metadata past the end (there is none).
  uint8_t* gd = out.data.data();
  const uint64_t newSize = out.data.size();
  const uint64_t checksumDisabled = ~uint64_t(0);
  const int64_t blindOff = int64_t(newSize);
  std::memcpy(gd + offsetof(nanovdb::GridData, mGridSize), &newSize, 8);
  std::memcpy(gd + offsetof(nanovdb::GridData, mChecksum), &checksumDisabled, 8);
  std::memcpy(gd + offsetof(nanovdb::GridData, mBlindMetadataOffset), &blindOff, 8);

  out.hash = fnv1a64(out.data.data(), out.data.size());
  return out;
}

}  // namespace vibrant::core

#endif  // VIBRANT_HAVE_OPENVDB