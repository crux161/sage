// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

#include "vibrant/vk/atlas.hpp"
#include "vibrant/vk/context.hpp"

namespace vibrant::vk {

// GPU brick decoder (DESIGN.md §4.4, v0.2): one workgroup per brick, imageStore directly
// into the atlas (no per-brick copy). M1 decodes RAW_FP16; HAAR_Q8 GPU decode lands at M3.
class BrickDecoder {
public:
  bool init(Context& ctx, Atlas& atlas);
  void destroy();

  // Atlas must be in VK_IMAGE_LAYOUT_GENERAL. Records bind + push constants + dispatch.
  void recordDecode(VkCommandBuffer cmd, const Buffer& compressed, const Buffer& requests,
                    const Buffer& brickOffsets, uint32_t numBricks);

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
