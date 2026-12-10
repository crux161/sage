// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// M5 render runtime (DESIGN.md §6, Phase 4): four compute passes over the streamed
// topology + decoded atlas — transmittance volume, HDDA raymarch (half-res), temporal
// reprojection/resolve, and half->full-res upsample. Also records a full-res reference
// march for quality comparison. All images stay in GENERAL; passes are separated by
// compute->compute memory barriers (single unified queue on MoltenVK).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

#include "vibrant/vk/atlas.hpp"
#include "vibrant/vk/context.hpp"

namespace vibrant::vk {

// std430 mirror of shaders/vibrant_types.glsl (256 bytes).
struct alignas(16) RenderCamera {
  float origin[3];  float tanFov;
  float right[3];   float aspect;
  float up[3];      float jitterX;
  float forward[3]; float jitterY;
};
static_assert(sizeof(RenderCamera) == 64, "RenderCamera must be 64 bytes");

struct alignas(16) RenderParams {
  RenderCamera cur, prev;                    // 128
  float aabbMin[3];      float sigmaScale;   // 16
  float aabbMax[3];      float albedo;       // 16
  float lightDir[3];     float ambient;      // 16
  float lightColor[3];   float historyBlend; // 16
  float shadowOrigin[3]; float shadowExtent; // 16
  uint32_t halfRes[2];   uint32_t fullRes[2];// 16
  uint32_t shadowDim;    uint32_t historyValid; // 16
  uint32_t frameIndex;   float shadowMaxDist;   // 16
  float ds;              float tHitEps;         // 16
  float maxDist;         float sceneDepthEnabled; // 16
  float sceneNear;       float sceneFar;          // 16 (SAGE M20.5 depth clip)
};
static_assert(sizeof(RenderParams) == 272, "RenderParams must be 272 bytes");

// SAGE M20.5: embedded SPIR-V so the engine runtime never reads shader files.
struct RendererSpirv {
  const uint32_t* transmittance = nullptr;
  uint32_t transmittanceWords = 0;
  const uint32_t* raymarch = nullptr;
  uint32_t raymarchWords = 0;
  const uint32_t* temporal = nullptr;
  uint32_t temporalWords = 0;
  const uint32_t* upsample = nullptr;
  uint32_t upsampleWords = 0;
};

// SAGE M20.5: opaque scene depth (DEPTH_STENCIL_READ_ONLY_OPTIMAL by default) used to
// clip the march against opaque geometry.
struct SceneDepthInput {
  VkImageView view = VK_NULL_HANDLE;
  VkImageLayout layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
};

class Renderer {
 public:
  // spv == nullptr falls back to VIBRANT_SHADER_DIR file loading (standalone apps).
  bool init(Context& ctx, Atlas& atlas, uint32_t fullW, uint32_t fullH,
            uint32_t halfW, uint32_t halfH, uint32_t shadowDim,
            const RendererSpirv* spv = nullptr);
  void destroy();

  // Records transmittance -> march -> temporal -> upsample into cmd. `topo` is the
  // streamer topology SSBO, `descs` the current frame's ring-slot LeafDesc SSBO.
  // Atlas must be in GENERAL. params is copied to a host-visible SSBO; the caller
  // must wait for the submit to finish before reusing params (single buffer).
  // `sceneDepth` (optional) clips rays at opaque geometry; `compositeOut` (optional,
  // RGBA16F, GENERAL layout) receives full-res premultiplied color + (1 - T) alpha.
  void recordFrame(VkCommandBuffer cmd, const Buffer& topo, const Buffer& descs,
                   const RenderParams& params, const SceneDepthInput* sceneDepth = nullptr,
                   VkImageView compositeOut = VK_NULL_HANDLE);

  // Full-res reference march (jitter handled by caller via params) into ref images.
  // Uses a separate params buffer so it can share a command buffer with recordFrame.
  void recordReference(VkCommandBuffer cmd, const Buffer& topo, const Buffer& descs,
                       const RenderParams& params);

  VkImage outputImage() const { return output_.image; }
  VkImage refColorImage() const { return refColor_.image; }
  VkImage shadowImage() const { return shadow_.image; }
  VkImage colorHalfImage() const { return colorHalf_.image; }
  uint32_t fullWidth() const { return fullW_; }
  uint32_t fullHeight() const { return fullH_; }

 private:
  struct RImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };
  struct Pass {
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t pushBytes = 0;
  };

  bool createImage(RImage& img, uint32_t w, uint32_t h, uint32_t d, VkFormat fmt,
                   VkImageUsageFlags usage);
  void destroyImage(RImage& img);
  bool createPass(Pass& p, const char* spv, const VkDescriptorSetLayoutBinding* bindings,
                  uint32_t bindingCount, uint32_t pushBytes);
  bool createPassCode(Pass& p, const uint32_t* code, uint32_t wordCount,
                      const VkDescriptorSetLayoutBinding* bindings, uint32_t bindingCount,
                      uint32_t pushBytes);
  void destroyPass(Pass& p);
  void recordMarch(VkCommandBuffer cmd, Pass& p, const Buffer& topo, const Buffer& descs,
                   const Buffer& params, const RImage& color, const RImage& depth,
                   uint32_t w, uint32_t h, VkImageView sceneDepthView, VkImageLayout sceneDepthLayout);

  Context* ctx_ = nullptr;
  Atlas* atlas_ = nullptr;
  uint32_t fullW_ = 0, fullH_ = 0, halfW_ = 0, halfH_ = 0, shadowDim_ = 0;
  bool imagesReady_ = false;

  RImage colorHalf_, depthHalf_, resolved_[2], shadow_, output_, refColor_, refDepth_;
  RImage dummyDepth_, dummyComposite_;
  VkSampler sampler_ = VK_NULL_HANDLE;
  Buffer params_, paramsRef_;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  Pass transmittance_, march_, marchRef_, temporal_, upsample_;
};

}  // namespace vibrant::vk
