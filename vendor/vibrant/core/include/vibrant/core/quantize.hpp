// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#pragma once

#include <cstdint>

namespace vibrant::core {

// Per-leaf min/scale quantization (NanoVDB leaf minimum/quantum convention).
struct QuantParams {
  float min = 0.0f;
  float scale = 1.0f;
};

// Compute min/scale over n values for the given number of quantization levels
// (256 for Q8, 65536 for Q16). Degenerate (constant) bricks get scale=1.
QuantParams computeQuantParams(const float* v, int n, int levels);

void quantizeQ8(const float* v, uint8_t* q, int n, QuantParams p);
void dequantizeQ8(const uint8_t* q, float* v, int n, QuantParams p);
void quantizeQ16(const float* v, uint16_t* q, int n, QuantParams p);
void dequantizeQ16(const uint16_t* q, float* v, int n, QuantParams p);

}  // namespace vibrant::core
