// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// GPU/host-shared packet structures. Layout mirrors DESIGN.md §3.2 (v0.2).
// These are plain data: no Vulkan, no OpenVDB. Keep them std430-friendly.
#pragma once

#include <cstdint>

namespace vibrant::core {

inline constexpr uint32_t kMagic = 0x31524256u;  // 'VBR1' (little-endian)
inline constexpr uint32_t kVersion = (0u << 21) | (1u << 10) | 0u;  // 0.1.0

inline constexpr int kBrickDim = 8;
inline constexpr int kBrickVoxels = kBrickDim * kBrickDim * kBrickDim;  // 512

// Hybrid codec registry (DESIGN.md §4.1). The packet format is codec-agnostic.
enum class CodecId : uint32_t {
  RawFp16 = 0,
  Q8 = 1,
  Q16 = 2,
  HaarQ8 = 3,
  HaarQ16 = 4,
  NeuralHash = 5,  // reserved plug-in slot
};

enum ChannelMask : uint32_t {
  kDensity = 1u << 0,
  kTemperature = 1u << 1,
  kVelocity = 1u << 2,
};

enum class FrameType : uint32_t { Keyframe = 0, Delta = 1 };

// 128 bytes, 16B-aligned. G2 (tight active AABB) + G3 (temporal/LOD/channel) locked in.
struct FrameHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t frameIndex;
  uint32_t frameType;      // G3: FrameType
  uint32_t lodLevel;       // G3: default 0
  uint32_t channelMask;    // G3: ChannelMask bits
  uint32_t codecId;        // default brick codec for this frame
  uint32_t brickBytes;     // fixed payload size (0 => use brickOffset table)
  uint32_t activeLeafCount[2];
  int32_t indexBBoxMin[3];   // G2: tight active bounds, index space
  int32_t indexBBoxMax[3];
  float worldBBoxMin[3];     // G2: tight active bounds, world space
  float worldBBoxMax[3];
  uint32_t topologyOffset;
  uint32_t leafDescOffset;
  uint32_t brickOffsetOffset;
  uint32_t payloadOffset;
  uint32_t quantParamOffset;
  uint32_t prevFrameHeaderOffset;
  uint32_t reserved[4];      // G3: growth room, zero-filled
};
static_assert(sizeof(FrameHeader) == 128, "FrameHeader must be 128 bytes");

// Brick-indirection layer: one per active leaf. FP32 quant params (48 bytes).
struct LeafDesc {
  uint32_t brickSlot;       // atlas ring slot; 0xFFFFFFFF = not resident
  uint32_t payloadOffset;   // byte offset of this brick's payload
  uint32_t codecFlags;      // codecId(8) | quantType(8) | channelCount(8) | flags(8)
  uint32_t subOccupancy;    // 8 bits: which 4^3 sub-cells are non-empty
  float quantMin[4];        // per-channel dequant min
  float quantScale[4];      // per-channel dequant scale
};
static_assert(sizeof(LeafDesc) == 48, "LeafDesc must be 48 bytes");

inline constexpr uint32_t kNotResident = 0xFFFFFFFFu;

}  // namespace vibrant::core
