// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/core/slot_cache.hpp"

namespace vibrant::core {

SlotCache::SlotCache(uint32_t numSlots) : entries_(numSlots) {
  free_.reserve(numSlots);
  for (uint32_t s = numSlots; s > 0; --s) free_.push_back(s - 1);
  map_.reserve(numSlots);
}

uint32_t SlotCache::lookup(uint64_t k) const {
  const auto it = map_.find(k);
  return it == map_.end() ? kNotResident : it->second;
}

void SlotCache::unlink(uint32_t slot) {
  const Entry& e = entries_[slot];
  if (e.prev != kNone) entries_[e.prev].next = e.next;
  else head_ = e.next;
  if (e.next != kNone) entries_[e.next].prev = e.prev;
  else tail_ = e.prev;
}

void SlotCache::pushFront(uint32_t slot) {
  Entry& e = entries_[slot];
  e.prev = kNone;
  e.next = head_;
  if (head_ != kNone) entries_[head_].prev = slot;
  head_ = slot;
  if (tail_ == kNone) tail_ = slot;
}

uint32_t SlotCache::acquire(uint64_t k) {
  const auto it = map_.find(k);
  if (it != map_.end()) {
    ++hits_;
    unlink(it->second);
    pushFront(it->second);
    return it->second;
  }
  ++misses_;
  uint32_t slot;
  if (!free_.empty()) {
    slot = free_.back();
    free_.pop_back();
  } else {
    slot = tail_;
    unlink(slot);
    map_.erase(entries_[slot].key);
    ++evictions_;
  }
  entries_[slot].key = k;
  pushFront(slot);
  map_[k] = slot;
  return slot;
}

void SlotCache::evictFrame(uint32_t frame) {
  std::vector<uint64_t> drop;
  for (const auto& [k, slot] : map_)
    if (frameOf(k) == frame) drop.push_back(k);
  for (uint64_t k : drop) {
    const uint32_t slot = map_[k];
    unlink(slot);
    map_.erase(k);
    free_.push_back(slot);
  }
}

}  // namespace vibrant::core