// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
#pragma once

namespace vibrant::core {

// Separable 3D Haar transform on an 8^3 = 512 brick, in-place.
// Voxel index = x + 8*(y + 8*z). Forward compacts energy toward low indices;
// inverse is the exact reverse. Used by the HAAR_Q8/Q16 brick codecs.
void haarForward8(float* v);
void haarInverse8(float* v);

}  // namespace vibrant::core
