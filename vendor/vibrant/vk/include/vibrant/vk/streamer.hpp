// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// Phase 3 streaming runtime (DESIGN.md §5/§6): double-buffered compressed ring
// (host staging -> device-local SSBO via transfer ops + fences), per-slot LeafDesc
// tables, decode request lists, and a hash-cached topology SSBO (§3.4 reuse).
// The queue supports compute + transfer; on MoltenVK it is one unified queue, so
// overlap comes from double buffering + fences (CPU never blocks on upload) rather
// than a dedicated transfer queue. A dedicated transfer family is a future fast path.
#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include "vibrant/core/frame_header.hpp"
#include "vibrant/vk/atlas.hpp"
#include "vibrant/vk/context.hpp"
#include "vibrant/vk/haar_decoder.hpp"

namespace vibrant::vk {

class FrameStreamer {
 public:
  bool init(Context& ctx, Atlas& atlas, uint32_t maxBricks, VkDeviceSize payloadSlotBytes,
            uint32_t ringSlots = 2);
  // SAGE M20.5: embedded SPIR-V decoder (no shader file I/O in the runtime).
  bool initFromSpirv(Context& ctx, Atlas& atlas, uint32_t maxBricks,
                     VkDeviceSize payloadSlotBytes, const uint32_t* decoderSpv,
                     size_t decoderWords, uint32_t ringSlots = 2);
  void destroy();

  // Copy payload + GPU-ready LeafDesc table (brickSlot assigned by the caller's LRU)
  // into staging and submit the transfer asynchronously.
  void uploadFrame(uint32_t ringSlot, const uint8_t* payload, uint32_t payloadBytes,
                   const core::LeafDesc* descs, uint32_t numBricks);
  bool waitUpload(uint32_t ringSlot);

  // Decode requested leaf ordinals from a ring slot into the atlas (async).
  void decode(uint32_t ringSlot, const uint32_t* requests, uint32_t numBricks);
  bool waitDecode();

  // SAGE M20.5 interop: record the staging upload and the atlas decode into an
  // external command buffer (the host frame owns submission/synchronization), so
  // no private queue submission or fence is involved. The atlas must already be in
  // GENERAL layout; a compute-read barrier is recorded after the decode.
  void recordUpload(VkCommandBuffer cmd, uint32_t ringSlot, const uint8_t* payload,
                    uint32_t payloadBytes, const core::LeafDesc* descs, uint32_t numBricks);
  void recordDecode(VkCommandBuffer cmd, uint32_t ringSlot, const uint32_t* requests,
                    uint32_t numBricks);

  // Topology SSBO with hash-based reuse; returns true when an upload happened.
  // Synchronous: topology is small, temporally coherent, and uploaded only on change.
  bool uploadTopology(const uint8_t* data, uint32_t bytes, uint64_t hash);

  VkBuffer topologyBuffer() const { return topoBuf_.handle; }
  const Buffer& topology() const { return topoBuf_; }
  // GPU-ready LeafDesc SSBO for a ring slot (brickSlot assigned by the caller's LRU).
  const Buffer& ringDescs(uint32_t ringSlot) const { return ring_[ringSlot].descs; }
  uint32_t topologyUploads() const { return topoUploads_; }
  uint64_t topologyBytesUploaded() const { return topoBytesUploaded_; }
  uint32_t ringSlotCount() const { return static_cast<uint32_t>(ring_.size()); }

 private:
  struct RingSlot {
    Buffer stagingPayload, stagingDescs;  // host-visible transfer sources
    Buffer payload, descs;                // device-local SSBOs (the compressed ring)
    Buffer requests;                      // host-visible; 4 B/brick, read once per workgroup
    VkFence uploadFence = VK_NULL_HANDLE;
    VkCommandBuffer uploadCmd = VK_NULL_HANDLE;
  };

  void finishUpload(uint32_t ringSlot);
  bool ensureTopologyCapacity(VkDeviceSize bytes);

  Context* ctx_ = nullptr;
  Atlas* atlas_ = nullptr;
  bool atlasReady_ = false;
  HaarDecoder decoder_;
  std::vector<RingSlot> ring_;
  Buffer topoStaging_, topoBuf_;
  uint64_t topoHash_ = 0;
  bool topoValid_ = false;
  uint32_t topoUploads_ = 0;
  uint64_t topoBytesUploaded_ = 0;
  VkFence decodeFence_ = VK_NULL_HANDLE;
  VkCommandBuffer decodeCmd_ = VK_NULL_HANDLE;
};

}  // namespace vibrant::vk