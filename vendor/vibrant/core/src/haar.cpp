// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#include "vibrant/core/haar.hpp"

#include <algorithm>

namespace vibrant::core {
namespace {

constexpr int kN = 8;

// 1D Haar forward on a strided line of 8 elements (Mallat ordering).
void haar1dForward(float* line, int stride) {
  float a[kN], b[kN];
  for (int i = 0; i < kN; ++i) a[i] = line[i * stride];
  float* src = a;
  float* dst = b;
  for (int len = kN; len > 1; len /= 2) {
    const int half = len / 2;
    for (int i = 0; i < half; ++i) {
      const float s = src[2 * i], t = src[2 * i + 1];
      dst[i] = (s + t) * 0.5f;
      dst[half + i] = (s - t) * 0.5f;
    }
    for (int i = len; i < kN; ++i) dst[i] = src[i];
    std::swap(src, dst);
  }
  for (int i = 0; i < kN; ++i) line[i * stride] = src[i];
}

void haar1dInverse(float* line, int stride) {
  float a[kN], b[kN];
  for (int i = 0; i < kN; ++i) a[i] = line[i * stride];
  float* src = a;
  float* dst = b;
  for (int len = 2; len <= kN; len *= 2) {
    const int half = len / 2;
    for (int i = 0; i < half; ++i) {
      const float avg = src[i], det = src[half + i];
      dst[2 * i] = avg + det;
      dst[2 * i + 1] = avg - det;
    }
    for (int i = len; i < kN; ++i) dst[i] = src[i];
    std::swap(src, dst);
  }
  for (int i = 0; i < kN; ++i) line[i * stride] = src[i];
}

}  // namespace

void haarForward8(float* v) {
  for (int z = 0; z < kN; ++z)
    for (int y = 0; y < kN; ++y) haar1dForward(v + (z * kN + y) * kN, 1);
  for (int z = 0; z < kN; ++z)
    for (int x = 0; x < kN; ++x) haar1dForward(v + z * kN * kN + x, kN);
  for (int y = 0; y < kN; ++y)
    for (int x = 0; x < kN; ++x) haar1dForward(v + y * kN + x, kN * kN);
}

void haarInverse8(float* v) {
  for (int y = 0; y < kN; ++y)
    for (int x = 0; x < kN; ++x) haar1dInverse(v + y * kN + x, kN * kN);
  for (int z = 0; z < kN; ++z)
    for (int x = 0; x < kN; ++x) haar1dInverse(v + z * kN * kN + x, kN);
  for (int z = 0; z < kN; ++z)
    for (int y = 0; y < kN; ++y) haar1dInverse(v + (z * kN + y) * kN, 1);
}

}  // namespace vibrant::core
