// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/vk/streamer.hpp"

#include <cstring>

namespace vibrant::vk {
namespace {

constexpr VkMemoryPropertyFlags kHost =
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
constexpr VkMemoryPropertyFlags kDevice = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

void bufferBarrier(VkCommandBuffer cmd, VkAccessFlags src, VkAccessFlags dst,
                   VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = src;
  mb.dstAccessMask = dst;
  vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

}  // namespace

bool FrameStreamer::init(Context& ctx, Atlas& atlas, uint32_t maxBricks,
                         VkDeviceSize payloadSlotBytes, uint32_t ringSlots) {
  ctx_ = &ctx;
  atlas_ = &atlas;
  if (!decoder_.init(ctx, atlas)) return false;
  ring_.resize(ringSlots);
  for (auto& s : ring_) {
    s.stagingPayload = ctx.createBuffer(payloadSlotBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, kHost);
    s.stagingDescs = ctx.createBuffer(VkDeviceSize(maxBricks) * 48, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, kHost);
    s.payload = ctx.createBuffer(payloadSlotBytes,
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, kDevice);
    s.descs = ctx.createBuffer(VkDeviceSize(maxBricks) * 48,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, kDevice);
    s.requests = ctx.createBuffer(VkDeviceSize(maxBricks) * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kHost);
    s.uploadFence = ctx.createFence();
    if (!s.stagingPayload.handle || !s.stagingDescs.handle || !s.payload.handle ||
        !s.descs.handle || !s.requests.handle || !s.uploadFence)
      return false;
  }
  decodeFence_ = ctx.createFence();
  return decodeFence_ != VK_NULL_HANDLE;
}

bool FrameStreamer::initFromSpirv(Context& ctx, Atlas& atlas, uint32_t maxBricks,
                                  VkDeviceSize payloadSlotBytes, const uint32_t* decoderSpv,
                                  size_t decoderWords, uint32_t ringSlots) {
  ctx_ = &ctx;
  atlas_ = &atlas;
  if (!decoder_.initFromSpirv(ctx, atlas, decoderSpv, decoderWords)) return false;
  ring_.resize(ringSlots);
  for (auto& s : ring_) {
    s.stagingPayload = ctx.createBuffer(payloadSlotBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, kHost);
    s.stagingDescs = ctx.createBuffer(VkDeviceSize(maxBricks) * 48, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, kHost);
    s.payload = ctx.createBuffer(payloadSlotBytes,
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, kDevice);
    s.descs = ctx.createBuffer(VkDeviceSize(maxBricks) * 48,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, kDevice);
    s.requests = ctx.createBuffer(VkDeviceSize(maxBricks) * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kHost);
    s.uploadFence = ctx.createFence();
    if (!s.stagingPayload.handle || !s.stagingDescs.handle || !s.payload.handle ||
        !s.descs.handle || !s.requests.handle || !s.uploadFence)
      return false;
  }
  decodeFence_ = ctx.createFence();
  return decodeFence_ != VK_NULL_HANDLE;
}

void FrameStreamer::finishUpload(uint32_t ringSlot) {
  auto& s = ring_[ringSlot];
  if (s.uploadCmd != VK_NULL_HANDLE) {
    ctx_->waitFence(s.uploadFence);
    ctx_->resetFence(s.uploadFence);
    ctx_->freeOneTimeCommands(s.uploadCmd);
    s.uploadCmd = VK_NULL_HANDLE;
  }
}

void FrameStreamer::uploadFrame(uint32_t ringSlot, const uint8_t* payload, uint32_t payloadBytes,
                                const core::LeafDesc* descs, uint32_t numBricks) {
  auto& s = ring_[ringSlot];
  finishUpload(ringSlot);  // staging reuse is safe only after the previous transfer
  std::memcpy(s.stagingPayload.mapped, payload, payloadBytes);
  std::memcpy(s.stagingDescs.mapped, descs, uint64_t(numBricks) * 48);

  auto cmd = ctx_->allocOneTimeCommands();
  VkBufferCopy payloadRegion{0, 0, payloadBytes};
  vkCmdCopyBuffer(cmd, s.stagingPayload.handle, s.payload.handle, 1, &payloadRegion);
  VkBufferCopy descRegion{0, 0, VkDeviceSize(numBricks) * 48};
  vkCmdCopyBuffer(cmd, s.stagingDescs.handle, s.descs.handle, 1, &descRegion);
  bufferBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  ctx_->submitCommands(cmd, s.uploadFence);
  s.uploadCmd = cmd;
}

bool FrameStreamer::waitUpload(uint32_t ringSlot) {
  auto& s = ring_[ringSlot];
  if (s.uploadCmd == VK_NULL_HANDLE) return true;
  const bool ok = ctx_->waitFence(s.uploadFence);
  finishUpload(ringSlot);
  return ok;
}

void FrameStreamer::decode(uint32_t ringSlot, const uint32_t* requests, uint32_t numBricks) {
  if (decodeCmd_ != VK_NULL_HANDLE) waitDecode();
  auto& s = ring_[ringSlot];
  std::memcpy(s.requests.mapped, requests, uint64_t(numBricks) * 4);
  auto cmd = ctx_->allocOneTimeCommands();
  if (!atlasReady_) {
    ctx_->recordImageBarrier(cmd, atlas_->image(), VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    atlasReady_ = true;
  }
  // Upload's transfer->shader-read barrier plus same-queue submit order makes the
  // ring contents visible; no extra barrier needed here.
  decoder_.recordDecode(cmd, s.payload, s.descs, s.requests, numBricks);
  ctx_->submitCommands(cmd, decodeFence_);
  decodeCmd_ = cmd;
}

bool FrameStreamer::waitDecode() {
  if (decodeCmd_ == VK_NULL_HANDLE) return true;
  const bool ok = ctx_->waitFence(decodeFence_);
  ctx_->resetFence(decodeFence_);
  ctx_->freeOneTimeCommands(decodeCmd_);
  decodeCmd_ = VK_NULL_HANDLE;
  return ok;
}

void FrameStreamer::recordUpload(VkCommandBuffer cmd, uint32_t ringSlot, const uint8_t* payload,
                                 uint32_t payloadBytes, const core::LeafDesc* descs,
                                 uint32_t numBricks) {
  auto& s = ring_[ringSlot];
  if (payloadBytes) std::memcpy(s.stagingPayload.mapped, payload, payloadBytes);
  if (numBricks) std::memcpy(s.stagingDescs.mapped, descs, uint64_t(numBricks) * 48);
  if (payloadBytes) {
    VkBufferCopy region{0, 0, payloadBytes};
    vkCmdCopyBuffer(cmd, s.stagingPayload.handle, s.payload.handle, 1, &region);
  }
  if (numBricks) {
    VkBufferCopy region{0, 0, VkDeviceSize(numBricks) * 48};
    vkCmdCopyBuffer(cmd, s.stagingDescs.handle, s.descs.handle, 1, &region);
  }
  bufferBarrier(cmd, VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
}

void FrameStreamer::recordDecode(VkCommandBuffer cmd, uint32_t ringSlot,
                                 const uint32_t* requests, uint32_t numBricks) {
  auto& s = ring_[ringSlot];
  if (numBricks) std::memcpy(s.requests.mapped, requests, uint64_t(numBricks) * 4);
  if (!atlasReady_) {
    ctx_->recordImageBarrier(cmd, atlas_->image(), VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    atlasReady_ = true;
  }
  decoder_.recordDecode(cmd, s.payload, s.descs, s.requests, numBricks);
  bufferBarrier(cmd, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
}

bool FrameStreamer::ensureTopologyCapacity(VkDeviceSize bytes) {
  if (topoBuf_.handle && topoBuf_.size >= bytes) return true;
  if (topoBuf_.handle) {
    ctx_->destroyBuffer(topoBuf_);
    ctx_->destroyBuffer(topoStaging_);
  }
  topoBuf_ = ctx_->createBuffer(bytes,
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, kDevice);
  topoStaging_ = ctx_->createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, kHost);
  return topoBuf_.handle && topoStaging_.handle;
}

bool FrameStreamer::uploadTopology(const uint8_t* data, uint32_t bytes, uint64_t hash) {
  if (topoValid_ && hash == topoHash_) return false;
  if (bytes == 0) {
    topoValid_ = true;
    topoHash_ = hash;
    return false;
  }
  if (!ensureTopologyCapacity(bytes)) return false;
  std::memcpy(topoStaging_.mapped, data, bytes);
  auto cmd = ctx_->beginOneTimeCommands();
  VkBufferCopy region{0, 0, bytes};
  vkCmdCopyBuffer(cmd, topoStaging_.handle, topoBuf_.handle, 1, &region);
  bufferBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  ctx_->endOneTimeCommands(cmd);
  topoValid_ = true;
  topoHash_ = hash;
  ++topoUploads_;
  topoBytesUploaded_ += bytes;
  return true;
}

void FrameStreamer::destroy() {
  if (!ctx_) return;
  waitDecode();
  for (uint32_t i = 0; i < ring_.size(); ++i) finishUpload(i);
  for (auto& s : ring_) {
    ctx_->destroyBuffer(s.stagingPayload);
    ctx_->destroyBuffer(s.stagingDescs);
    ctx_->destroyBuffer(s.payload);
    ctx_->destroyBuffer(s.descs);
    ctx_->destroyBuffer(s.requests);
    ctx_->destroyFence(s.uploadFence);
  }
  ring_.clear();
  ctx_->destroyBuffer(topoBuf_);
  ctx_->destroyBuffer(topoStaging_);
  ctx_->destroyFence(decodeFence_);
  decodeFence_ = VK_NULL_HANDLE;
  decoder_.destroy();
  ctx_ = nullptr;
}

}  // namespace vibrant::vk