// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/core/container.hpp"

#include <cstdio>
#include <cstring>
#include <stdexcept>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vibrant::core {
namespace {

constexpr uint64_t align16(uint64_t v) { return (v + 15u) & ~uint64_t(15u); }

void writeZeros(FILE* f, uint64_t n) {
  static const uint8_t zeros[16] = {};
  while (n) {
    const size_t k = static_cast<size_t>(n < 16 ? n : 16);
    std::fwrite(zeros, 1, k, f);
    n -= k;
  }
}

}  // namespace

bool VbrWriter::open(const std::string& path, float fps, uint32_t domainDim, uint32_t channelMask) {
  close();
  path_ = path;
  fps_ = fps;
  domainDim_ = domainDim;
  channelMask_ = channelMask;
  f_ = std::fopen(path.c_str(), "wb");
  if (!f_) return false;
  const uint8_t placeholder[64] = {};
  return std::fwrite(placeholder, 1, 64, f_) == 64;
}

void VbrWriter::addCodec(const CodecRegistryEntry& entry) { codecs_.push_back(entry); }

void VbrWriter::addFrame(const FramePacketData& frame) {
  if (!f_) throw std::runtime_error("VbrWriter: not open");
  const uint32_t n = static_cast<uint32_t>(frame.leafDescs.size());
  if (frame.brickOffsets.size() != n)
    throw std::runtime_error("VbrWriter: brickOffsets/leafDescs count mismatch");
  if (frame.header.brickBytes && frame.payload.size() != uint64_t(frame.header.brickBytes) * n)
    throw std::runtime_error("VbrWriter: payload size != brickBytes * leafCount");

  FrameHeader h = frame.header;
  h.magic = kMagic;
  h.version = kVersion;
  h.activeLeafCount[0] = n;
  h.topologyOffset = 128;
  h.leafDescOffset = static_cast<uint32_t>(align16(128 + frame.topology.size()));
  h.brickOffsetOffset = h.leafDescOffset + 48u * n;
  h.payloadOffset = static_cast<uint32_t>(align16(h.brickOffsetOffset + 4u * n));
  h.quantParamOffset = 0;  // quant params live in LeafDesc (§3.2)

  const uint64_t packetOffset = static_cast<uint64_t>(std::ftell(f_));
  std::fwrite(&h, 1, 128, f_);
  std::fwrite(frame.topology.data(), 1, frame.topology.size(), f_);
  writeZeros(f_, h.leafDescOffset - 128 - frame.topology.size());
  std::fwrite(frame.leafDescs.data(), 1, uint64_t(48) * n, f_);
  std::fwrite(frame.brickOffsets.data(), 1, uint64_t(4) * n, f_);
  writeZeros(f_, h.payloadOffset - h.brickOffsetOffset - uint64_t(4) * n);
  std::fwrite(frame.payload.data(), 1, frame.payload.size(), f_);
  const uint64_t packetBytes = h.payloadOffset + frame.payload.size();
  writeZeros(f_, align16(packetBytes) - packetBytes);

  FrameTableEntry e{};
  e.packetOffset = packetOffset;
  e.packetBytes = packetBytes;
  e.frameType = h.frameType;
  e.lodLevel = h.lodLevel;
  for (int i = 0; i < 3; ++i) {
    e.indexBBoxMin[i] = h.indexBBoxMin[i];
    e.indexBBoxMax[i] = h.indexBBoxMax[i];
  }
  e.topologyHash = frame.topologyHash;
  entries_.push_back(e);
}

bool VbrWriter::finalize() {
  if (!f_) return false;
  ContainerHeader hdr{};
  hdr.magic = kMagic;
  hdr.version = kVersion;
  hdr.frameCount = static_cast<uint32_t>(entries_.size());
  hdr.fps = fps_;
  hdr.domainDim = domainDim_;
  hdr.channelMask = channelMask_;
  hdr.codecCount = static_cast<uint32_t>(codecs_.size());
  hdr.codecRegistryOffset = static_cast<uint64_t>(std::ftell(f_));
  if (!codecs_.empty())
    std::fwrite(codecs_.data(), 1, uint64_t(32) * codecs_.size(), f_);
  hdr.frameTableOffset = static_cast<uint64_t>(std::ftell(f_));
  if (!entries_.empty())
    std::fwrite(entries_.data(), 1, uint64_t(64) * entries_.size(), f_);
  std::rewind(f_);
  const bool ok = std::fwrite(&hdr, 1, 64, f_) == 64;
  std::fclose(f_);
  f_ = nullptr;
  return ok;
}

void VbrWriter::close() {
  if (f_) {
    std::fclose(f_);
    f_ = nullptr;
  }
  entries_.clear();
  codecs_.clear();
}

bool VbrReader::open(const std::string& path) {
  close();
#ifndef _WIN32
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) throw std::runtime_error("VbrReader: cannot open " + path);
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
    ::close(fd);
    throw std::runtime_error("VbrReader: empty or unreadable " + path);
  }
  void* m = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
  ::close(fd);
  if (m == MAP_FAILED) throw std::runtime_error("VbrReader: mmap failed for " + path);
  mapping_ = m;
  data_ = static_cast<const uint8_t*>(m);
  size_ = static_cast<size_t>(st.st_size);
#else
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) throw std::runtime_error("VbrReader: cannot open " + path);
  std::fseek(f, 0, SEEK_END);
  const long sz = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (sz <= 0) {
    std::fclose(f);
    throw std::runtime_error("VbrReader: empty " + path);
  }
  owned_.resize(static_cast<size_t>(sz));
  const bool ok = std::fread(owned_.data(), 1, owned_.size(), f) == owned_.size();
  std::fclose(f);
  if (!ok) throw std::runtime_error("VbrReader: short read " + path);
  data_ = owned_.data();
  size_ = owned_.size();
#endif

  auto inBounds = [&](uint64_t off, uint64_t bytes) {
    return off <= size_ && bytes <= size_ - off;
  };
  auto fail = [&](const char* what) {
    close();
    throw std::runtime_error(std::string("VbrReader: ") + what);
  };

  if (!inBounds(0, 64)) fail("truncated header");
  header_ = reinterpret_cast<const ContainerHeader*>(data_);
  if (header_->magic != kMagic) fail("bad magic");
  if (header_->version != kVersion) fail("unsupported version");
  if (!inBounds(header_->codecRegistryOffset, uint64_t(32) * header_->codecCount))
    fail("codec registry out of bounds");
  if (!inBounds(header_->frameTableOffset, uint64_t(64) * header_->frameCount))
    fail("frame table out of bounds");
  codecs_ = reinterpret_cast<const CodecRegistryEntry*>(data_ + header_->codecRegistryOffset);
  frameTable_ = reinterpret_cast<const FrameTableEntry*>(data_ + header_->frameTableOffset);

  for (uint32_t i = 0; i < header_->frameCount; ++i) {
    const FrameTableEntry& e = frameTable_[i];
    if (!inBounds(e.packetOffset, e.packetBytes) || e.packetBytes < 128)
      fail("packet out of bounds");
    const auto* h = reinterpret_cast<const FrameHeader*>(data_ + e.packetOffset);
    if (h->magic != kMagic || h->version != kVersion) fail("bad packet header");
    const uint32_t n = h->activeLeafCount[0];
    if (h->topologyOffset < 128 || h->leafDescOffset < h->topologyOffset ||
        h->brickOffsetOffset < h->leafDescOffset || h->payloadOffset < h->brickOffsetOffset ||
        uint64_t(h->payloadOffset) > e.packetBytes)
      fail("packet section offsets not monotonic");
    if (uint64_t(h->leafDescOffset) + uint64_t(48) * n > h->brickOffsetOffset ||
        uint64_t(h->brickOffsetOffset) + uint64_t(4) * n > h->payloadOffset)
      fail("leaf tables out of bounds");
    const uint64_t payloadBytes = e.packetBytes - h->payloadOffset;
    if (h->brickBytes && payloadBytes != uint64_t(h->brickBytes) * n)
      fail("payload size mismatch");
    const auto* offs = reinterpret_cast<const uint32_t*>(data_ + e.packetOffset + h->brickOffsetOffset);
    for (uint32_t b = 0; b < n; ++b)
      if (uint64_t(offs[b]) + h->brickBytes > payloadBytes) fail("brick offset out of bounds");
  }
  return true;
}

VbrReader::PacketView VbrReader::packet(uint32_t i) const {
  const FrameTableEntry& e = frameTable_[i];
  const uint8_t* p = data_ + e.packetOffset;
  const auto* h = reinterpret_cast<const FrameHeader*>(p);
  PacketView v;
  v.header = h;
  v.topology = p + h->topologyOffset;
  v.topologyBytes = h->leafDescOffset - h->topologyOffset;
  v.leafCount = h->activeLeafCount[0];
  v.leafDescs = reinterpret_cast<const LeafDesc*>(p + h->leafDescOffset);
  v.brickOffsets = reinterpret_cast<const uint32_t*>(p + h->brickOffsetOffset);
  v.payload = p + h->payloadOffset;
  v.payloadBytes = static_cast<uint32_t>(e.packetBytes - h->payloadOffset);
  return v;
}

void VbrReader::close() {
#ifndef _WIN32
  if (mapping_) {
    ::munmap(mapping_, size_);
    mapping_ = nullptr;
  }
#endif
  owned_.clear();
  data_ = nullptr;
  size_ = 0;
  header_ = nullptr;
  frameTable_ = nullptr;
  codecs_ = nullptr;
}

}  // namespace vibrant::core