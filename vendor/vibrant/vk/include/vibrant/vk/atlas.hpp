// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

#include "vibrant/vk/context.hpp"

namespace vibrant::vk {

// Decoded brick atlas: a 3D texture of 8^3 slots on an 8-voxel grid (DESIGN.md §6, M1).
// Sampling uses hardware trilinear; brick-local UVs are clamped to [0.5/8, 7.5/8] in the
// marcher to avoid cross-slot bleed (no apron at M1).
class Atlas {
public:
  bool init(Context& ctx, uint32_t numSlots, VkFormat format = VK_FORMAT_R16_SFLOAT);
  void destroy();

  VkImage image() const { return image_; }
  VkImageView view() const { return view_; }
  uint32_t slotsPerAxis() const { return slotsPerAxis_; }
  uint32_t dim() const { return dim_; }

private:
  Context* ctx_ = nullptr;
  VkImage image_ = VK_NULL_HANDLE;
  VkImageView view_ = VK_NULL_HANDLE;
  VkDeviceMemory memory_ = VK_NULL_HANDLE;
  uint32_t slotsPerAxis_ = 1;
  uint32_t dim_ = 8;
};

}  // namespace vibrant::vk
