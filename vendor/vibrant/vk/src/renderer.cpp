// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/vk/renderer.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

#ifndef VIBRANT_EMBEDDED_ONLY
#include <fstream>
#endif

namespace vibrant::vk {
namespace {

#ifndef VIBRANT_EMBEDDED_ONLY
std::vector<uint32_t> loadSpirv(const char* path) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) return {};
  const auto size = f.tellg();
  f.seekg(0);
  std::vector<uint32_t> code(static_cast<size_t>(size) / 4);
  f.read(reinterpret_cast<char*>(code.data()), size);
  return code;
}
#endif

void computeBarrier(VkCommandBuffer cmd) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void hostToComputeBarrier(VkCommandBuffer cmd) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

uint32_t ceilDiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

// Accumulates descriptor writes for one set; infos must outlive flush().
struct DescWriter {
  VkWriteDescriptorSet w[8]{};
  uint32_t n = 0;
  VkDescriptorSet set = VK_NULL_HANDLE;
  void buf(uint32_t binding, const VkDescriptorBufferInfo* info) {
    auto& x = w[n++];
    x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    x.dstSet = set; x.dstBinding = binding; x.descriptorCount = 1;
    x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; x.pBufferInfo = info;
  }
  void img(uint32_t binding, VkDescriptorType type, const VkDescriptorImageInfo* info) {
    auto& x = w[n++];
    x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    x.dstSet = set; x.dstBinding = binding; x.descriptorCount = 1;
    x.descriptorType = type; x.pImageInfo = info;
  }
  void flush(VkDevice dev) { vkUpdateDescriptorSets(dev, n, w, 0, nullptr); }
};

}  // namespace

bool Renderer::createImage(RImage& img, uint32_t w, uint32_t h, uint32_t d, VkFormat fmt,
                           VkImageUsageFlags usage) {
  auto dev = ctx_->device();
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = d > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, d};
  ci.mipLevels = 1;
  ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(dev, &ci, nullptr, &img.image) != VK_SUCCESS) return false;

  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev, img.image, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = ctx_->findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (vkAllocateMemory(dev, &ai, nullptr, &img.mem) != VK_SUCCESS) return false;
  if (vkBindImageMemory(dev, img.image, img.mem, 0) != VK_SUCCESS) return false;

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = img.image;
  vi.viewType = d > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  return vkCreateImageView(dev, &vi, nullptr, &img.view) == VK_SUCCESS;
}

void Renderer::destroyImage(RImage& img) {
  auto dev = ctx_->device();
  if (img.view) vkDestroyImageView(dev, img.view, nullptr);
  if (img.image) vkDestroyImage(dev, img.image, nullptr);
  if (img.mem) vkFreeMemory(dev, img.mem, nullptr);
  img = RImage{};
}

bool Renderer::createPassCode(Pass& p, const uint32_t* code, uint32_t wordCount,
                              const VkDescriptorSetLayoutBinding* bindings,
                              uint32_t bindingCount, uint32_t pushBytes) {
  auto dev = ctx_->device();
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.bindingCount = bindingCount;
  dci.pBindings = bindings;
  if (vkCreateDescriptorSetLayout(dev, &dci, nullptr, &p.dsl) != VK_SUCCESS) return false;

  VkPipelineLayoutCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pci.setLayoutCount = 1;
  pci.pSetLayouts = &p.dsl;
  VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
  pci.pushConstantRangeCount = pushBytes ? 1 : 0;
  pci.pPushConstantRanges = pushBytes ? &pc : nullptr;
  if (vkCreatePipelineLayout(dev, &pci, nullptr, &p.pl) != VK_SUCCESS) return false;

  if (!code || wordCount == 0) {
    std::fprintf(stderr, "vibrant: missing embedded SPIR-V\n");
    return false;
  }
  VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  smci.codeSize = uint64_t(wordCount) * 4;
  smci.pCode = code;
  VkShaderModule mod;
  if (vkCreateShaderModule(dev, &smci, nullptr, &mod) != VK_SUCCESS) return false;
  VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
  stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  stage.module = mod;
  stage.pName = "main";
  VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cpci.stage = stage;
  cpci.layout = p.pl;
  const VkResult pr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &p.pipe);
  vkDestroyShaderModule(dev, mod, nullptr);
  if (pr != VK_SUCCESS) return false;

  VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsai.descriptorPool = pool_;
  dsai.descriptorSetCount = 1;
  dsai.pSetLayouts = &p.dsl;
  p.pushBytes = pushBytes;
  return vkAllocateDescriptorSets(dev, &dsai, &p.set) == VK_SUCCESS;
}

bool Renderer::createPass(Pass& p, const char* spv, const VkDescriptorSetLayoutBinding* bindings,
                          uint32_t bindingCount, uint32_t pushBytes) {
#ifdef VIBRANT_EMBEDDED_ONLY
  (void)p;
  (void)spv;
  (void)bindings;
  (void)bindingCount;
  (void)pushBytes;
  return false;  // Embedded SPIR-V only; file loading is compiled out of the engine.
#else
  const auto code = loadSpirv(spv);
  if (code.empty()) {
    std::fprintf(stderr, "vibrant: failed to load %s\n", spv);
    return false;
  }
  return createPassCode(p, code.data(), static_cast<uint32_t>(code.size()), bindings,
                        bindingCount, pushBytes);
#endif
}

void Renderer::destroyPass(Pass& p) {
  auto dev = ctx_->device();
  if (p.pipe) vkDestroyPipeline(dev, p.pipe, nullptr);
  if (p.pl) vkDestroyPipelineLayout(dev, p.pl, nullptr);
  if (p.dsl) vkDestroyDescriptorSetLayout(dev, p.dsl, nullptr);
  p = Pass{};
}

bool Renderer::init(Context& ctx, Atlas& atlas, uint32_t fullW, uint32_t fullH,
                    uint32_t halfW, uint32_t halfH, uint32_t shadowDim,
                    const RendererSpirv* spv) {
  ctx_ = &ctx;
  atlas_ = &atlas;
  fullW_ = fullW; fullH_ = fullH; halfW_ = halfW; halfH_ = halfH; shadowDim_ = shadowDim;
  auto dev = ctx.device();

  const VkImageUsageFlags storeSample = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  const VkImageUsageFlags storeSampleXfer = storeSample | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  if (!createImage(colorHalf_, halfW, halfH, 1, VK_FORMAT_R16G16B16A16_SFLOAT, storeSample)) return false;
  if (!createImage(depthHalf_, halfW, halfH, 1, VK_FORMAT_R32_SFLOAT, storeSample)) return false;
  for (int i = 0; i < 2; ++i)
    if (!createImage(resolved_[i], halfW, halfH, 1, VK_FORMAT_R16G16B16A16_SFLOAT, storeSample)) return false;
  if (!createImage(shadow_, shadowDim, shadowDim, shadowDim, VK_FORMAT_R16_SFLOAT, storeSample)) return false;
  if (!createImage(output_, fullW, fullH, 1, VK_FORMAT_R8G8B8A8_UNORM, storeSampleXfer)) return false;
  if (!createImage(refColor_, fullW, fullH, 1, VK_FORMAT_R16G16B16A16_SFLOAT, storeSampleXfer)) return false;
  if (!createImage(refDepth_, fullW, fullH, 1, VK_FORMAT_R32_SFLOAT, storeSample)) return false;
  if (!createImage(dummyDepth_, 1, 1, 1, VK_FORMAT_R32_SFLOAT, storeSample)) return false;
  if (!createImage(dummyComposite_, 1, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, storeSample)) return false;

  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  si.magFilter = VK_FILTER_LINEAR;
  si.minFilter = VK_FILTER_LINEAR;
  si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.maxLod = 0.0;
  if (vkCreateSampler(dev, &si, nullptr, &sampler_) != VK_SUCCESS) return false;

  const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  params_ = ctx.createBuffer(sizeof(RenderParams), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host);
  paramsRef_ = ctx.createBuffer(sizeof(RenderParams), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host);
  if (!params_.handle || !paramsRef_.handle) return false;

  VkDescriptorPoolSize sizes[3] = {
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 12},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16}};
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpci.maxSets = 5;
  dpci.poolSizeCount = 3;
  dpci.pPoolSizes = sizes;
  if (vkCreateDescriptorPool(dev, &dpci, nullptr, &pool_) != VK_SUCCESS) return false;

  const VkShaderStageFlags C = VK_SHADER_STAGE_COMPUTE_BIT;
  auto sb = [&](uint32_t b) { return VkDescriptorSetLayoutBinding{b, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, C, nullptr}; };
  auto cis = [&](uint32_t b) { return VkDescriptorSetLayoutBinding{b, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, C, nullptr}; };
  auto sti = [&](uint32_t b) { return VkDescriptorSetLayoutBinding{b, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, C, nullptr}; };

  auto pass = [&](Pass& p, const uint32_t* code, uint32_t words, const char* path,
                  const VkDescriptorSetLayoutBinding* b, uint32_t n, uint32_t push) {
    if (code && words) return createPassCode(p, code, words, b, n, push);
    return createPass(p, path, b, n, push);
  };
  const uint32_t* trans = spv ? spv->transmittance : nullptr;
  const uint32_t* march = spv ? spv->raymarch : nullptr;
  const uint32_t* temporal = spv ? spv->temporal : nullptr;
  const uint32_t* upsample = spv ? spv->upsample : nullptr;
  {
    VkDescriptorSetLayoutBinding b[] = {sb(0), sb(1), cis(2), sb(3), sti(4)};
    if (!pass(transmittance_, trans, spv ? spv->transmittanceWords : 0,
              VIBRANT_SHADER_DIR "/transmittance.comp.spv", b, 5, 8)) return false;
  }
  {
    VkDescriptorSetLayoutBinding b[] = {sb(0), sb(1), cis(2), sb(3), cis(4), sti(5), sti(6), cis(7)};
    if (!pass(march_, march, spv ? spv->raymarchWords : 0,
              VIBRANT_SHADER_DIR "/raymarch.comp.spv", b, 8, 8)) return false;
    if (!pass(marchRef_, march, spv ? spv->raymarchWords : 0,
              VIBRANT_SHADER_DIR "/raymarch.comp.spv", b, 8, 8)) return false;
  }
  {
    VkDescriptorSetLayoutBinding b[] = {sb(0), sti(1), sti(2), cis(3), sti(4)};
    if (!pass(temporal_, temporal, spv ? spv->temporalWords : 0,
              VIBRANT_SHADER_DIR "/temporal.comp.spv", b, 5, 0)) return false;
  }
  {
    VkDescriptorSetLayoutBinding b[] = {sb(0), cis(1), sti(2), sti(3)};
    if (!pass(upsample_, upsample, spv ? spv->upsampleWords : 0,
              VIBRANT_SHADER_DIR "/upsample.comp.spv", b, 4, 4)) return false;
  }
  return true;
}

void Renderer::recordMarch(VkCommandBuffer cmd, Pass& p, const Buffer& topo, const Buffer& descs,
                           const Buffer& params, const RImage& color, const RImage& depth,
                           uint32_t w, uint32_t h, VkImageView sceneDepthView,
                           VkImageLayout sceneDepthLayout) {
  VkDescriptorBufferInfo topoI{topo.handle, 0, topo.size};
  VkDescriptorBufferInfo descI{descs.handle, 0, descs.size};
  VkDescriptorBufferInfo paramI{params.handle, 0, params.size};
  VkDescriptorImageInfo atlasI{sampler_, atlas_->view(), VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo shadowI{sampler_, shadow_.view, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo colorI{VK_NULL_HANDLE, color.view, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo depthI{VK_NULL_HANDLE, depth.view, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo sceneI{sampler_, sceneDepthView ? sceneDepthView : dummyDepth_.view,
                               sceneDepthLayout};
  DescWriter dw;
  dw.set = p.set;
  dw.buf(0, &topoI);
  dw.buf(1, &descI);
  dw.img(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &atlasI);
  dw.buf(3, &paramI);
  dw.img(4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &shadowI);
  dw.img(5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &colorI);
  dw.img(6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &depthI);
  dw.img(7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sceneI);
  dw.flush(ctx_->device());

  struct Push { uint32_t spa; uint32_t dim; } push{atlas_->slotsPerAxis(), atlas_->dim()};
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipe);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pl, 0, 1, &p.set, 0, nullptr);
  vkCmdPushConstants(cmd, p.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &push);
  vkCmdDispatch(cmd, ceilDiv(w, 8), ceilDiv(h, 8), 1);
}

void Renderer::recordFrame(VkCommandBuffer cmd, const Buffer& topo, const Buffer& descs,
                           const RenderParams& params, const SceneDepthInput* sceneDepth,
                           VkImageView compositeOut) {
  auto dev = ctx_->device();
  std::memcpy(params_.mapped, &params, sizeof(params));
  const uint32_t hist = params.frameIndex % 2;
  const uint32_t prev = (params.frameIndex + 1) % 2;  // resolved_[prev] holds frame N-1

  if (!imagesReady_) {
    RImage* all[] = {&colorHalf_, &depthHalf_, &resolved_[0], &resolved_[1], &shadow_,
                     &output_, &refColor_, &refDepth_, &dummyDepth_, &dummyComposite_};
    for (RImage* im : all)
      ctx_->recordImageBarrier(cmd, im->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                               0, VK_ACCESS_SHADER_WRITE_BIT,
                               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    imagesReady_ = true;
  }
  hostToComputeBarrier(cmd);
  const VkImageView depthView =
      sceneDepth && sceneDepth->view ? sceneDepth->view : dummyDepth_.view;
  const VkImageLayout depthLayout =
      sceneDepth && sceneDepth->view ? sceneDepth->layout : VK_IMAGE_LAYOUT_GENERAL;

  // --- transmittance volume ---
  {
    VkDescriptorBufferInfo topoI{topo.handle, 0, topo.size};
    VkDescriptorBufferInfo descI{descs.handle, 0, descs.size};
    VkDescriptorBufferInfo paramI{params_.handle, 0, params_.size};
    VkDescriptorImageInfo atlasI{sampler_, atlas_->view(), VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo shadowI{VK_NULL_HANDLE, shadow_.view, VK_IMAGE_LAYOUT_GENERAL};
    DescWriter dw;
    dw.set = transmittance_.set;
    dw.buf(0, &topoI);
    dw.buf(1, &descI);
    dw.img(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &atlasI);
    dw.buf(3, &paramI);
    dw.img(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &shadowI);
    dw.flush(dev);
    struct Push { uint32_t spa; uint32_t dim; } push{atlas_->slotsPerAxis(), atlas_->dim()};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, transmittance_.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, transmittance_.pl, 0, 1, &transmittance_.set, 0, nullptr);
    vkCmdPushConstants(cmd, transmittance_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &push);
    const uint32_t g = ceilDiv(shadowDim_, 8);
    vkCmdDispatch(cmd, g, g, g);
  }
  computeBarrier(cmd);

  // --- HDDA march (half-res) ---
  recordMarch(cmd, march_, topo, descs, params_, colorHalf_, depthHalf_, halfW_, halfH_,
              depthView, depthLayout);
  computeBarrier(cmd);

  // --- temporal resolve ---
  {
    VkDescriptorBufferInfo paramI{params_.handle, 0, params_.size};
    VkDescriptorImageInfo colorI{VK_NULL_HANDLE, colorHalf_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo depthI{VK_NULL_HANDLE, depthHalf_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo histI{sampler_, resolved_[prev].view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo resI{VK_NULL_HANDLE, resolved_[hist].view, VK_IMAGE_LAYOUT_GENERAL};
    DescWriter dw;
    dw.set = temporal_.set;
    dw.buf(0, &paramI);
    dw.img(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &colorI);
    dw.img(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &depthI);
    dw.img(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histI);
    dw.img(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &resI);
    dw.flush(dev);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, temporal_.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, temporal_.pl, 0, 1, &temporal_.set, 0, nullptr);
    vkCmdDispatch(cmd, ceilDiv(halfW_, 8), ceilDiv(halfH_, 8), 1);
  }
  computeBarrier(cmd);

  // --- upsample (full-res) + optional premultiplied HDR/alpha composite output ---
  {
    VkDescriptorBufferInfo paramI{params_.handle, 0, params_.size};
    VkDescriptorImageInfo resI{sampler_, resolved_[hist].view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo outI{VK_NULL_HANDLE, output_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo compI{VK_NULL_HANDLE,
                                compositeOut ? compositeOut : dummyComposite_.view,
                                VK_IMAGE_LAYOUT_GENERAL};
    DescWriter dw;
    dw.set = upsample_.set;
    dw.buf(0, &paramI);
    dw.img(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &resI);
    dw.img(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outI);
    dw.img(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &compI);
    dw.flush(dev);
    const uint32_t writeComposite = compositeOut ? 1u : 0u;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, upsample_.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, upsample_.pl, 0, 1, &upsample_.set, 0, nullptr);
    vkCmdPushConstants(cmd, upsample_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &writeComposite);
    vkCmdDispatch(cmd, ceilDiv(fullW_, 8), ceilDiv(fullH_, 8), 1);
  }
}

void Renderer::recordReference(VkCommandBuffer cmd, const Buffer& topo, const Buffer& descs,
                               const RenderParams& params) {
  std::memcpy(paramsRef_.mapped, &params, sizeof(params));
  hostToComputeBarrier(cmd);
  recordMarch(cmd, marchRef_, topo, descs, paramsRef_, refColor_, refDepth_, fullW_, fullH_,
              dummyDepth_.view, VK_IMAGE_LAYOUT_GENERAL);
}

void Renderer::destroy() {
  if (!ctx_) return;
  auto dev = ctx_->device();
  destroyPass(transmittance_);
  destroyPass(march_);
  destroyPass(marchRef_);
  destroyPass(temporal_);
  destroyPass(upsample_);
  if (pool_) vkDestroyDescriptorPool(dev, pool_, nullptr);
  pool_ = VK_NULL_HANDLE;
  ctx_->destroyBuffer(params_);
  ctx_->destroyBuffer(paramsRef_);
  if (sampler_) vkDestroySampler(dev, sampler_, nullptr);
  sampler_ = VK_NULL_HANDLE;
  destroyImage(colorHalf_);
  destroyImage(depthHalf_);
  destroyImage(resolved_[0]);
  destroyImage(resolved_[1]);
  destroyImage(shadow_);
  destroyImage(output_);
  destroyImage(refColor_);
  destroyImage(refDepth_);
  destroyImage(dummyDepth_);
  destroyImage(dummyComposite_);
  imagesReady_ = false;
  ctx_ = nullptr;
}

}  // namespace vibrant::vk
