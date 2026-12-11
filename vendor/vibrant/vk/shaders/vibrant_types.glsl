// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// Shared GPU/host structures for the M5 render passes (DESIGN.md §3.2/§6).
// Included after PNanoVDB.h; the includer declares the SSBOs that use these.
#ifndef VIBRANT_TYPES_GLSL
#define VIBRANT_TYPES_GLSL

// Brick-indirection layer (mirrors core::LeafDesc, 48 bytes, std430).
struct LeafDesc {
  uint brickSlot;       // atlas ring slot; 0xFFFFFFFF = not resident
  uint payloadOffset;
  uint codecFlags;
  uint subOccupancy;
  vec4 quantMin;
  vec4 quantScale;
};

// Perspective camera basis (index space). 64 bytes, std430.
struct Camera {
  vec3 origin;  float tanFov;
  vec3 right;   float aspect;
  vec3 up;      float jitterX;
  vec3 forward; float jitterY;
};

// Per-frame render parameters (host-written SSBO, 256 bytes, std430).
struct FrameParams {
  Camera cur;                          // 64
  Camera prev;                         // 64
  vec3 aabbMin;      float sigmaScale; // 16  G2 tight active bounds (index space)
  vec3 aabbMax;      float albedo;     // 16
  vec3 lightDir;     float ambient;    // 16  lightDir points TOWARD the light
  vec3 lightColor;   float historyBlend; // 16
  vec3 shadowOrigin; float shadowExtent;  // 16  transmittance volume world box
  uvec2 halfRes;     uvec2 fullRes;    // 16
  uint shadowDim;    uint historyValid;   // 16
  uint frameIndex;   float shadowMaxDist; // 16
  float ds;          float tHitEps;       // 16
  float maxDist;     float sceneDepthEnabled; // 16 (SAGE M20.5 scene depth clip)
  float sceneNear;   float sceneFar;      // 16
};

#endif  // VIBRANT_TYPES_GLSL
