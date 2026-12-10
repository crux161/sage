// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/vk/atlas.hpp"

namespace vibrant::vk {

bool Atlas::init(Context& ctx, uint32_t numSlots, VkFormat format) {
  ctx_ = &ctx;
  slotsPerAxis_ = 1;
  while (slotsPerAxis_ * slotsPerAxis_ * slotsPerAxis_ < numSlots) ++slotsPerAxis_;
  dim_ = slotsPerAxis_ * 8;

  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_3D;
  ici.format = format;
  ici.extent = {dim_, dim_, dim_};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(ctx.device(), &ici, nullptr, &image_) != VK_SUCCESS) return false;

  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(ctx.device(), image_, &req);
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = ctx.findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mai.memoryTypeIndex == UINT32_MAX ||
      vkAllocateMemory(ctx.device(), &mai, nullptr, &memory_) != VK_SUCCESS) return false;
  vkBindImageMemory(ctx.device(), image_, memory_, 0);

  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = image_;
  vci.viewType = VK_IMAGE_VIEW_TYPE_3D;
  vci.format = format;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (vkCreateImageView(ctx.device(), &vci, nullptr, &view_) != VK_SUCCESS) return false;
  return true;
}

void Atlas::destroy() {
  if (!ctx_) return;
  auto d = ctx_->device();
  if (view_ != VK_NULL_HANDLE) vkDestroyImageView(d, view_, nullptr);
  if (image_ != VK_NULL_HANDLE) vkDestroyImage(d, image_, nullptr);
  if (memory_ != VK_NULL_HANDLE) vkFreeMemory(d, memory_, nullptr);
  view_ = VK_NULL_HANDLE;
  image_ = VK_NULL_HANDLE;
  memory_ = VK_NULL_HANDLE;
}

}  // namespace vibrant::vk
