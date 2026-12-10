// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/core/quantize.hpp"

#include <algorithm>
#include <cmath>

namespace vibrant::core {

QuantParams computeQuantParams(const float* v, int n, int levels) {
  QuantParams p;
  if (n <= 0) return p;
  float lo = v[0], hi = v[0];
  for (int i = 1; i < n; ++i) {
    lo = std::min(lo, v[i]);
    hi = std::max(hi, v[i]);
  }
  p.min = lo;
  const float range = hi - lo;
  p.scale = range > 0.0f ? range / static_cast<float>(levels - 1) : 1.0f;
  return p;
}

void quantizeQ8(const float* v, uint8_t* q, int n, QuantParams p) {
  const float inv = 1.0f / p.scale;
  for (int i = 0; i < n; ++i) {
    const float t = std::round((v[i] - p.min) * inv);
    q[i] = static_cast<uint8_t>(std::clamp(t, 0.0f, 255.0f));
  }
}

void dequantizeQ8(const uint8_t* q, float* v, int n, QuantParams p) {
  for (int i = 0; i < n; ++i) v[i] = p.min + static_cast<float>(q[i]) * p.scale;
}

void quantizeQ16(const float* v, uint16_t* q, int n, QuantParams p) {
  const float inv = 1.0f / p.scale;
  for (int i = 0; i < n; ++i) {
    const float t = std::round((v[i] - p.min) * inv);
    q[i] = static_cast<uint16_t>(std::clamp(t, 0.0f, 65535.0f));
  }
}

void dequantizeQ16(const uint16_t* q, float* v, int n, QuantParams p) {
  for (int i = 0; i < n; ++i) v[i] = p.min + static_cast<float>(q[i]) * p.scale;
}

}  // namespace vibrant::core
