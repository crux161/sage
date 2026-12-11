// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/vk/haar_decoder.hpp"

#include <cstdio>

#ifndef VIBRANT_EMBEDDED_ONLY
#include <fstream>
#include <vector>
#endif

namespace vibrant::vk {
#ifndef VIBRANT_EMBEDDED_ONLY
namespace {

std::vector<uint32_t> loadSpirv(const char* path) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) return {};
  const auto size = f.tellg();
  f.seekg(0);
  std::vector<uint32_t> code(static_cast<size_t>(size) / 4);
  f.read(reinterpret_cast<char*>(code.data()), size);
  return code;
}

}  // namespace
#endif

bool HaarDecoder::init(Context& ctx, Atlas& atlas) {
#ifdef VIBRANT_EMBEDDED_ONLY
  (void)ctx;
  (void)atlas;
  return false;  // Embedded SPIR-V only.
#else
  const auto code = loadSpirv(VIBRANT_SHADER_DIR "/haar_decode.comp.spv");
  if (code.empty()) {
    std::fprintf(stderr, "vibrant: failed to load haar_decode.comp.spv\n");
    return false;
  }
  return initFromSpirv(ctx, atlas, code.data(), code.size());
#endif
}

bool HaarDecoder::initFromSpirv(Context& ctx, Atlas& atlas, const uint32_t* words,
                                size_t wordCount) {
  ctx_ = &ctx;
  atlas_ = &atlas;
  auto d = ctx.device();

  VkDescriptorSetLayoutBinding bindings[4] = {};
  for (int i = 0; i < 3; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  bindings[3].binding = 3;
  bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  bindings[3].descriptorCount = 1;
  bindings[3].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.bindingCount = 4;
  dci.pBindings = bindings;
  if (vkCreateDescriptorSetLayout(d, &dci, nullptr, &dsl_) != VK_SUCCESS) return false;

  VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
  VkPipelineLayoutCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pci.setLayoutCount = 1;
  pci.pSetLayouts = &dsl_;
  pci.pushConstantRangeCount = 1;
  pci.pPushConstantRanges = &pc;
  if (vkCreatePipelineLayout(d, &pci, nullptr, &pl_) != VK_SUCCESS) return false;

  if (!words || wordCount == 0) return false;
  VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  smci.codeSize = wordCount * 4;
  smci.pCode = words;
  VkShaderModule mod;
  if (vkCreateShaderModule(d, &smci, nullptr, &mod) != VK_SUCCESS) return false;

  VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
  stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  stage.module = mod;
  stage.pName = "main";
  VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cpci.stage = stage;
  cpci.layout = pl_;
  const VkResult pr = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipe_);
  vkDestroyShaderModule(d, mod, nullptr);
  if (pr != VK_SUCCESS) return false;

  VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpci.maxSets = 1;
  dpci.poolSizeCount = 2;
  dpci.pPoolSizes = sizes;
  if (vkCreateDescriptorPool(d, &dpci, nullptr, &pool_) != VK_SUCCESS) return false;

  VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsai.descriptorPool = pool_;
  dsai.descriptorSetCount = 1;
  dsai.pSetLayouts = &dsl_;
  if (vkAllocateDescriptorSets(d, &dsai, &set_) != VK_SUCCESS) return false;
  return true;
}

void HaarDecoder::recordDecode(VkCommandBuffer cmd, const Buffer& compressed, const Buffer& leafDescs,
                               const Buffer& requests, uint32_t numBricks) {
  VkDescriptorBufferInfo bufs[3] = {{compressed.handle, 0, compressed.size},
                                    {leafDescs.handle, 0, leafDescs.size},
                                    {requests.handle, 0, requests.size}};
  VkDescriptorImageInfo img{VK_NULL_HANDLE, atlas_->view(), VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet writes[4] = {};
  for (int i = 0; i < 3; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = set_;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[i].pBufferInfo = &bufs[i];
  }
  writes[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[3].dstSet = set_;
  writes[3].dstBinding = 3;
  writes[3].descriptorCount = 1;
  writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  writes[3].pImageInfo = &img;
  vkUpdateDescriptorSets(ctx_->device(), 4, writes, 0, nullptr);

  struct PushConstants { uint32_t slotsPerAxis; uint32_t brickDim; } pc{atlas_->slotsPerAxis(), 8};
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_, 0, 1, &set_, 0, nullptr);
  vkCmdPushConstants(cmd, pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &pc);
  vkCmdDispatch(cmd, numBricks, 1, 1);
}

void HaarDecoder::destroy() {
  if (!ctx_) return;
  auto d = ctx_->device();
  if (pool_ != VK_NULL_HANDLE) vkDestroyDescriptorPool(d, pool_, nullptr);
  if (pipe_ != VK_NULL_HANDLE) vkDestroyPipeline(d, pipe_, nullptr);
  if (pl_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(d, pl_, nullptr);
  if (dsl_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(d, dsl_, nullptr);
  pool_ = VK_NULL_HANDLE;
  pipe_ = VK_NULL_HANDLE;
  pl_ = VK_NULL_HANDLE;
  dsl_ = VK_NULL_HANDLE;
}

}  // namespace vibrant::vk
