// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// Atlas brick-ring residency (DESIGN.md §6, Phase 3): LRU cache keyed by
// (frame, leafOrdinal) -> atlas slot. Pure bookkeeping, no Vulkan; the streamer
// writes the assigned slot into LeafDesc.brickSlot before decode.
// Single-threaded by design (the play loop owns it).
#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "vibrant/core/frame_header.hpp"

namespace vibrant::core {

class SlotCache {
 public:
  static constexpr uint32_t kNone = 0xFFFFFFFFu;

  explicit SlotCache(uint32_t numSlots);

  static uint64_t key(uint32_t frame, uint32_t leaf) {
    return (uint64_t(frame) << 32) | leaf;
  }
  static uint32_t frameOf(uint64_t k) { return static_cast<uint32_t>(k >> 32); }

  uint32_t capacity() const { return static_cast<uint32_t>(entries_.size()); }
  uint32_t residentCount() const { return static_cast<uint32_t>(map_.size()); }

  // kNotResident when absent. Does not affect LRU order.
  uint32_t lookup(uint64_t k) const;

  // Hit: touch (move to MRU). Miss: allocate a free slot, evicting the LRU slot
  // when full. Returns the resident slot for k.
  uint32_t acquire(uint64_t k);

  // Drop every resident brick of `frame` (ring eviction after the frame retires).
  void evictFrame(uint32_t frame);

  uint64_t hits() const { return hits_; }
  uint64_t misses() const { return misses_; }
  uint64_t evictions() const { return evictions_; }

 private:
  struct Entry {
    uint64_t key = 0;
    uint32_t prev = kNone;
    uint32_t next = kNone;
  };

  void unlink(uint32_t slot);
  void pushFront(uint32_t slot);

  std::vector<Entry> entries_;
  std::unordered_map<uint64_t, uint32_t> map_;
  std::vector<uint32_t> free_;
  uint32_t head_ = kNone;  // most recently used
  uint32_t tail_ = kNone;  // least recently used
  uint64_t hits_ = 0, misses_ = 0, evictions_ = 0;
};

}  // namespace vibrant::core