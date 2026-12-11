// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

namespace vibrant::vk {

// A simple buffer + its device memory (no VMA in the M1 scaffold).
struct Buffer {
  VkBuffer handle = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  void* mapped = nullptr;
  VkDeviceSize size = 0;
};

class Context {
public:
  Context() = default;
  ~Context();
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;

  // Creates instance/device/queue. Handles the MoltenVK portability enumeration bits.
  bool init(bool validation = false);

  // SAGE M20.5 interop: adopt an existing device (SageGpuDevice) instead of creating
  // a second Vulkan device. The instance, physical device, device and queue stay
  // borrowed; destroy() never tears them down. A private command pool is still
  // created on the borrowed device/queue family for one-time upload helpers.
  bool initExternal(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                    uint32_t queueFamily, VkQueue queue);

  VkInstance instance() const { return instance_; }
  VkPhysicalDevice physical() const { return physical_; }
  VkDevice device() const { return device_; }
  uint32_t queueFamily() const { return queueFamily_; }
  VkQueue queue() const { return queue_; }

  uint32_t findMemoryType(uint32_t bits, VkMemoryPropertyFlags props) const;
  Buffer createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props) const;
  void destroyBuffer(Buffer& b) const;

  VkCommandBuffer beginOneTimeCommands() const;
  void endOneTimeCommands(VkCommandBuffer cmd) const;

  // Async path (Phase 3 streaming): submit without waiting, synchronize via fence.
  // The queue supports compute + transfer; on MoltenVK it is a single unified queue,
  // so overlap comes from double buffering + fences rather than a separate queue.
  VkFence createFence() const;
  void destroyFence(VkFence fence) const;
  bool waitFence(VkFence fence, uint64_t timeoutNs = UINT64_MAX) const;
  void resetFence(VkFence fence) const;
  VkCommandBuffer allocOneTimeCommands() const;
  void submitCommands(VkCommandBuffer cmd, VkFence fence) const;  // end + submit, no wait
  void freeOneTimeCommands(VkCommandBuffer cmd) const;
  void recordImageBarrier(VkCommandBuffer cmd, VkImage image,
                          VkImageLayout oldL, VkImageLayout newL,
                          VkAccessFlags srcA, VkAccessFlags dstA,
                          VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) const;

private:
  VkInstance instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  uint32_t queueFamily_ = UINT32_MAX;
  VkQueue queue_ = VK_NULL_HANDLE;
  VkCommandPool cmdPool_ = VK_NULL_HANDLE;
  bool ownsInstance_ = true;
  bool ownsDevice_ = true;
};

}  // namespace vibrant::vk
