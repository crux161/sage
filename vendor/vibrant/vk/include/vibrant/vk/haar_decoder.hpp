// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>

#include "vibrant/vk/atlas.hpp"
#include "vibrant/vk/context.hpp"

namespace vibrant::vk {

// GPU HAAR_Q8 frame decoder: one workgroup per brick, inverse Haar + dequant + imageStore.
// Brick indirection (DESIGN.md §3.2): requests carry leaf ordinals; the LeafDesc SSBO
// supplies atlas slot, ring-relative payload offset, and dequant params per brick.
class HaarDecoder {
public:
  bool init(Context& ctx, Atlas& atlas);
  // SAGE M20.5: build from embedded SPIR-V (no file I/O in the runtime).
  bool initFromSpirv(Context& ctx, Atlas& atlas, const uint32_t* words, size_t wordCount);
  void destroy();

  // Atlas must be in VK_IMAGE_LAYOUT_GENERAL. Binds, pushes constants, dispatches numBricks.
  void recordDecode(VkCommandBuffer cmd, const Buffer& compressed, const Buffer& leafDescs,
                    const Buffer& requests, uint32_t numBricks);

private:
  Context* ctx_ = nullptr;
  Atlas* atlas_ = nullptr;
  VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
  VkPipelineLayout pl_ = VK_NULL_HANDLE;
  VkPipeline pipe_ = VK_NULL_HANDLE;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  VkDescriptorSet set_ = VK_NULL_HANDLE;
};

}  // namespace vibrant::vk
