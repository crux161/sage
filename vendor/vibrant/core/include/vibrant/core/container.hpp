// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// .vbr container (DESIGN.md §3.3/§3.4). Plain data + file I/O: no Vulkan, no OpenVDB.
//
// File layout:
//   ContainerHeader (64 B)
//   CodecRegistry[codecCount] (32 B each)
//   FramePacket[frameCount]  (each: FrameHeader 128 B + topology + LeafDesc[] +
//                             brickOffset[] + payload, §3.3)
//   FrameTable[frameCount] (64 B each)
//
// Offset conventions (documented refinement of §3.3):
//   - FrameHeader.*Offset are byte offsets from the start of the FramePacket.
//   - LeafDesc.payloadOffset and brickOffset[] are byte offsets relative to the
//     PayloadBlock start, so the streaming ring (which holds exactly the payload
//     block) can use them without rebasing. The GPU decoder converts to uint32
//     word indices with >>2 (guardrail G1: no 16-bit SSBO access).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "vibrant/core/frame_header.hpp"

namespace vibrant::core {

struct ContainerHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t frameCount;
  float fps;
  uint32_t domainDim;
  uint32_t channelMask;
  uint64_t frameTableOffset;
  uint64_t codecRegistryOffset;
  uint32_t codecCount;
  uint32_t reserved[5];
};
static_assert(sizeof(ContainerHeader) == 64, "ContainerHeader must be 64 bytes");

struct FrameTableEntry {
  uint64_t packetOffset;
  uint64_t packetBytes;
  uint32_t frameType;
  uint32_t lodLevel;
  int32_t indexBBoxMin[3];
  int32_t indexBBoxMax[3];
  uint64_t topologyHash;
  uint32_t reserved[2];
};
static_assert(sizeof(FrameTableEntry) == 64, "FrameTableEntry must be 64 bytes");

struct CodecRegistryEntry {
  uint32_t codecId;
  uint32_t brickBytes;
  char name[16];
  uint64_t decodeShaderHash;
};
static_assert(sizeof(CodecRegistryEntry) == 32, "CodecRegistryEntry must be 32 bytes");

// codecFlags byte 1: quantization bit depth of the brick payload (8 or 16).
inline constexpr uint32_t kQuantTypeQ8 = 8u;
inline constexpr uint32_t kQuantTypeQ16 = 16u;

inline uint32_t makeCodecFlags(CodecId codec, uint32_t quantBits, uint32_t channels) {
  return static_cast<uint32_t>(codec) | (quantBits << 8) | (channels << 16);
}

// FNV-1a 64-bit; used for topologyHash (streamer cache reuse, §3.4).
inline uint64_t fnv1a64(const uint8_t* data, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= data[i];
    h *= 0x100000001b3ull;
  }
  return h;
}

// Everything needed to serialize one FramePacket. Produced by the frame encoder
// (OpenVDB-gated) or by tests directly; the container itself stays dependency-free.
struct FramePacketData {
  FrameHeader header{};
  std::vector<uint8_t> topology;
  std::vector<LeafDesc> leafDescs;
  std::vector<uint32_t> brickOffsets;  // byte offsets into payload
  std::vector<uint8_t> payload;
  uint64_t topologyHash = 0;
};

class VbrWriter {
 public:
  bool open(const std::string& path, float fps, uint32_t domainDim, uint32_t channelMask);
  void addCodec(const CodecRegistryEntry& entry);
  // Serializes the packet (§3.3), filling the header's section offsets itself.
  void addFrame(const FramePacketData& frame);
  bool finalize();  // writes FrameTable + ContainerHeader
  void close();
  uint32_t frameCount() const { return static_cast<uint32_t>(entries_.size()); }

 private:
  std::string path_;
  FILE* f_ = nullptr;
  std::vector<FrameTableEntry> entries_;
  std::vector<CodecRegistryEntry> codecs_;
  float fps_ = 30.0f;
  uint32_t domainDim_ = 0;
  uint32_t channelMask_ = 0;
};

// Bounds-checked read-only view of a .vbr file (memory-mapped on POSIX).
class VbrReader {
 public:
  struct PacketView {
    const FrameHeader* header = nullptr;
    const uint8_t* topology = nullptr;
    uint32_t topologyBytes = 0;
    const LeafDesc* leafDescs = nullptr;
    uint32_t leafCount = 0;
    const uint32_t* brickOffsets = nullptr;
    const uint8_t* payload = nullptr;
    uint32_t payloadBytes = 0;
  };

  ~VbrReader() { close(); }
  VbrReader() = default;
  VbrReader(const VbrReader&) = delete;
  VbrReader& operator=(const VbrReader&) = delete;

  // Throws std::runtime_error on malformed/out-of-bounds content.
  bool open(const std::string& path);
  void close();

  const ContainerHeader& header() const { return *header_; }
  uint32_t frameCount() const { return header_->frameCount; }
  const FrameTableEntry& frameEntry(uint32_t i) const { return frameTable_[i]; }
  const CodecRegistryEntry& codec(uint32_t i) const { return codecs_[i]; }
  uint32_t codecCount() const { return header_->codecCount; }
  PacketView packet(uint32_t i) const;

 private:
  std::vector<uint8_t> owned_;  // fallback when mmap is unavailable
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  void* mapping_ = nullptr;
  const ContainerHeader* header_ = nullptr;
  const FrameTableEntry* frameTable_ = nullptr;
  const CodecRegistryEntry* codecs_ = nullptr;
};

}  // namespace vibrant::core