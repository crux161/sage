// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/vk/context.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace vibrant::vk {

Context::~Context() {
  if (device_ != VK_NULL_HANDLE) {
    if (ownsDevice_) vkDeviceWaitIdle(device_);
    if (cmdPool_ != VK_NULL_HANDLE) vkDestroyCommandPool(device_, cmdPool_, nullptr);
    if (ownsDevice_) vkDestroyDevice(device_, nullptr);
  }
  if (ownsInstance_ && instance_ != VK_NULL_HANDLE) vkDestroyInstance(instance_, nullptr);
}

bool Context::initExternal(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                           uint32_t queueFamily, VkQueue queue) {
  if (!instance || !physical || !device || !queue) return false;
  instance_ = instance;
  physical_ = physical;
  device_ = device;
  queueFamily_ = queueFamily;
  queue_ = queue;
  ownsInstance_ = false;
  ownsDevice_ = false;
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.queueFamilyIndex = queueFamily_;
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  return vkCreateCommandPool(device_, &pci, nullptr, &cmdPool_) == VK_SUCCESS;
}

bool Context::init(bool validation) {
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "vibrant-m1";
  app.apiVersion = VK_API_VERSION_1_2;

  uint32_t n = 0;
  vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
  std::vector<VkExtensionProperties> avail(n);
  if (n) vkEnumerateInstanceExtensionProperties(nullptr, &n, avail.data());
  bool portability = false;
  for (const auto& e : avail)
    if (std::strcmp(e.extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0)
      portability = true;

  std::vector<const char*> exts;
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &app;
  if (portability) {
    exts.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    ci.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
  }
  const char* layers[] = {"VK_LAYER_KHRONOS_validation"};
  if (validation) {
    exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    ci.enabledLayerCount = 1;
    ci.ppEnabledLayerNames = layers;
  }
  ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
  ci.ppEnabledExtensionNames = exts.data();
  if (vkCreateInstance(&ci, nullptr, &instance_) != VK_SUCCESS) return false;

  uint32_t cnt = 0;
  vkEnumeratePhysicalDevices(instance_, &cnt, nullptr);
  if (cnt == 0) return false;
  std::vector<VkPhysicalDevice> devs(cnt);
  vkEnumeratePhysicalDevices(instance_, &cnt, devs.data());
  physical_ = devs[0];

  uint32_t qn = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(physical_, &qn, nullptr);
  std::vector<VkQueueFamilyProperties> qprops(qn);
  vkGetPhysicalDeviceQueueFamilyProperties(physical_, &qn, qprops.data());
  for (uint32_t i = 0; i < qn; ++i) {
    if (qprops[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { queueFamily_ = i; break; }
  }
  if (queueFamily_ == UINT32_MAX) return false;

  const float prio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = queueFamily_;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;

  uint32_t dn = 0;
  vkEnumerateDeviceExtensionProperties(physical_, nullptr, &dn, nullptr);
  std::vector<VkExtensionProperties> davail(dn);
  if (dn) vkEnumerateDeviceExtensionProperties(physical_, nullptr, &dn, davail.data());
  std::vector<const char*> dexts;
  for (const auto& e : davail)
    if (std::strcmp(e.extensionName, "VK_KHR_portability_subset") == 0)
      dexts.push_back("VK_KHR_portability_subset");

  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = static_cast<uint32_t>(dexts.size());
  dci.ppEnabledExtensionNames = dexts.data();
  if (vkCreateDevice(physical_, &dci, nullptr, &device_) != VK_SUCCESS) return false;
  vkGetDeviceQueue(device_, queueFamily_, 0, &queue_);

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.queueFamilyIndex = queueFamily_;
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  if (vkCreateCommandPool(device_, &pci, nullptr, &cmdPool_) != VK_SUCCESS) return false;
  return true;
}

uint32_t Context::findMemoryType(uint32_t bits, VkMemoryPropertyFlags props) const {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(physical_, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
  return UINT32_MAX;
}

Buffer Context::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props) const {
  Buffer b;
  b.size = size;
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = size;
  bi.usage = usage;
  bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(device_, &bi, nullptr, &b.handle) != VK_SUCCESS) return Buffer{};
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(device_, b.handle, &req);
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = findMemoryType(req.memoryTypeBits, props);
  if (mai.memoryTypeIndex == UINT32_MAX ||
      vkAllocateMemory(device_, &mai, nullptr, &b.memory) != VK_SUCCESS) {
    vkDestroyBuffer(device_, b.handle, nullptr);
    return Buffer{};
  }
  vkBindBufferMemory(device_, b.handle, b.memory, 0);
  if (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
    vkMapMemory(device_, b.memory, 0, size, 0, &b.mapped);
  return b;
}

void Context::destroyBuffer(Buffer& b) const {
  if (b.mapped) vkUnmapMemory(device_, b.memory);
  if (b.handle != VK_NULL_HANDLE) vkDestroyBuffer(device_, b.handle, nullptr);
  if (b.memory != VK_NULL_HANDLE) vkFreeMemory(device_, b.memory, nullptr);
  b = Buffer{};
}

VkCommandBuffer Context::beginOneTimeCommands() const {
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = cmdPool_;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  VkCommandBuffer cmd;
  vkAllocateCommandBuffers(device_, &ai, &cmd);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd, &bi);
  return cmd;
}

void Context::endOneTimeCommands(VkCommandBuffer cmd) const {
  vkEndCommandBuffer(cmd);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE);
  vkQueueWaitIdle(queue_);
  vkFreeCommandBuffers(device_, cmdPool_, 1, &cmd);
}

VkFence Context::createFence() const {
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence = VK_NULL_HANDLE;
  vkCreateFence(device_, &fi, nullptr, &fence);
  return fence;
}

void Context::destroyFence(VkFence fence) const {
  if (fence != VK_NULL_HANDLE) vkDestroyFence(device_, fence, nullptr);
}

bool Context::waitFence(VkFence fence, uint64_t timeoutNs) const {
  return vkWaitForFences(device_, 1, &fence, VK_TRUE, timeoutNs) == VK_SUCCESS;
}

void Context::resetFence(VkFence fence) const { vkResetFences(device_, 1, &fence); }

VkCommandBuffer Context::allocOneTimeCommands() const {
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = cmdPool_;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  VkCommandBuffer cmd;
  vkAllocateCommandBuffers(device_, &ai, &cmd);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd, &bi);
  return cmd;
}

void Context::submitCommands(VkCommandBuffer cmd, VkFence fence) const {
  vkEndCommandBuffer(cmd);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  vkQueueSubmit(queue_, 1, &si, fence);
}

void Context::freeOneTimeCommands(VkCommandBuffer cmd) const {
  vkFreeCommandBuffers(device_, cmdPool_, 1, &cmd);
}

void Context::recordImageBarrier(VkCommandBuffer cmd, VkImage image,
                                 VkImageLayout oldL, VkImageLayout newL,
                                 VkAccessFlags srcA, VkAccessFlags dstA,
                                 VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) const {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = srcA;
  b.dstAccessMask = dstA;
  b.oldLayout = oldL;
  b.newLayout = newL;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
}

}  // namespace vibrant::vk
