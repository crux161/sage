// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/core/codec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numeric>

#include "vibrant/core/half.hpp"
#include "vibrant/core/haar.hpp"

namespace vibrant::core {
namespace {

// 3-level Haar of integer-quantized values yields exact multiples of 1/8, so we
// store coefficients as fixed-point i16 with 3 fractional bits (lossless at full budget).
constexpr float kCoeffScale = 8.0f;

void writeU16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
uint16_t readU16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
void writeI16(uint8_t* p, int16_t v) { std::memcpy(p, &v, 2); }
int16_t readI16(const uint8_t* p) { int16_t v; std::memcpy(&v, p, 2); return v; }

}  // namespace

EncodedBrick encodeHaarQ8(const float* brick512, int budgetBytes) {
  EncodedBrick e;
  e.codec = CodecId::HaarQ8;
  e.quant = computeQuantParams(brick512, kBrickVoxels, 256);

  float q[kBrickVoxels];
  const float inv = 1.0f / e.quant.scale;
  for (int i = 0; i < kBrickVoxels; ++i)
    q[i] = std::clamp(std::round((brick512[i] - e.quant.min) * inv), 0.0f, 255.0f);
  haarForward8(q);

  int k = (budgetBytes - 4) / 4;
  k = std::clamp(k, 0, kBrickVoxels);

  std::array<int, kBrickVoxels> idx;
  std::iota(idx.begin(), idx.end(), 0);
  const auto cmp = [&](int a, int b) {
    const float ma = std::fabs(q[a]), mb = std::fabs(q[b]);
    if (ma != mb) return ma > mb;
    return a < b;
  };
  // Only the top-k coefficients are kept; partial selection avoids a full 512-sort.
  if (k < kBrickVoxels) {
    std::nth_element(idx.begin(), idx.begin() + k, idx.end(), cmp);
    std::sort(idx.begin(), idx.begin() + k, cmp);
  } else {
    std::sort(idx.begin(), idx.end(), cmp);
  }

  e.payload.assign(static_cast<size_t>(std::max(budgetBytes, 4)), 0);
  writeU16(e.payload.data(), static_cast<uint16_t>(k));
  writeU16(e.payload.data() + 2, 0);
  for (int j = 0; j < k; ++j) {
    const int pos = idx[j];
    const int16_t val = static_cast<int16_t>(
        std::clamp(std::round(q[pos] * kCoeffScale), -32768.0f, 32767.0f));
    writeU16(e.payload.data() + 4 + 4 * j, static_cast<uint16_t>(pos));
    writeI16(e.payload.data() + 4 + 4 * j + 2, val);
  }
  return e;
}

void decodeHaarQ8(const EncodedBrick& brick, float* out512) {
  float coeff[kBrickVoxels] = {0.0f};
  const uint8_t* p = brick.payload.data();
  const int k = readU16(p);
  for (int j = 0; j < k; ++j) {
    const int pos = readU16(p + 4 + 4 * j);
    const int16_t val = readI16(p + 4 + 4 * j + 2);
    if (pos < kBrickVoxels) coeff[pos] = static_cast<float>(val) / kCoeffScale;
  }
  haarInverse8(coeff);
  for (int i = 0; i < kBrickVoxels; ++i)
    out512[i] = brick.quant.min + coeff[i] * brick.quant.scale;
}

std::vector<uint32_t> packBrickFp16(const float* brick512) {
  std::vector<uint32_t> out(kBrickVoxels / 2);
  for (int i = 0; i < kBrickVoxels / 2; ++i) {
    const uint32_t lo = floatToHalf(brick512[2 * i]);
    const uint32_t hi = floatToHalf(brick512[2 * i + 1]);
    out[i] = lo | (hi << 16);
  }
  return out;
}

}  // namespace vibrant::core
