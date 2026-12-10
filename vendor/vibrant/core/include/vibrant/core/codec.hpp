// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#pragma once

#include <cstdint>
#include <vector>

#include "vibrant/core/frame_header.hpp"
#include "vibrant/core/quantize.hpp"

namespace vibrant::core {

// A compressed 8^3 brick plus the params needed to decode it.
struct EncodedBrick {
  CodecId codec = CodecId::HaarQ8;
  QuantParams quant;
  std::vector<uint8_t> payload;
};

// Deterministic HAAR_Q8 brick codec (DESIGN.md §4.2), CPU reference implementation.
// budgetBytes fixes the payload size (fixed-rate); top-k wavelet coefficients are kept.
// Use budgetBytes = 4 + 4*512 for a full (near-lossless modulo Q8) round trip.
EncodedBrick encodeHaarQ8(const float* brick512, int budgetBytes);
void decodeHaarQ8(const EncodedBrick& brick, float* out512);

// RAW_FP16 (codecId 0): pack 512 floats into 256 uint32 FP16 pairs for the M1 GPU
// decode path (matches packHalf2x16; guardrail G1 — no 16-bit SSBO access).
std::vector<uint32_t> packBrickFp16(const float* brick512);

}  // namespace vibrant::core
