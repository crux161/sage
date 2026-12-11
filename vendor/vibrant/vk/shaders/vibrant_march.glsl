// SPDX-License-Identifier: Apache-2.0
// Copyright Contributors to the Vibrant Project
//
// Shared HDDA traversal + atlas-indirection sampling for the M5 render passes.
// The includer must, BEFORE this file:
//   - declare the PNanoVDB SSBO `uint pnanovdb_buf_data[]` and #include PNanoVDB.h
//     in GLSL mode (PNANOVDB_GLSL),
//   - declare `ld` (LeafDesc descs[]), `atlas` (sampler3D), and push constants
//     `pc { uint slotsPerAxis; uint atlasDim; }`.
// Values are resolved through LeafDesc.brickSlot -> atlas (DESIGN.md §3.2); the
// topology blob carries headers only. Brick-local UVs clamp to [0.5/8, 7.5/8] so
// hardware trilinear never bleeds across atlas slots (M1 decision, no apron).
#ifndef VIBRANT_MARCH_GLSL
#define VIBRANT_MARCH_GLSL

pnanovdb_buf_t vibrant_buf() {
  pnanovdb_buf_t b;
  b.unused = 0u;
  return b;
}

// Slab clip; tightens [tmin, tmax] to the box. Returns false on a miss.
bool vibrant_rayClip(vec3 bmin, vec3 bmax, vec3 origin, vec3 dir,
                     inout float tmin, inout float tmax) {
  vec3 inv = 1.0 / dir;
  vec3 t0 = (bmin - origin) * inv;
  vec3 t1 = (bmax - origin) * inv;
  vec3 tn = min(t0, t1);
  vec3 tf = max(t0, t1);
  float near = max(max(tn.x, tn.y), tn.z);
  float far = min(min(tf.x, tf.y), tf.z);
  if (near > far || far < 0.0) return false;
  tmin = max(tmin, near);
  tmax = min(tmax, far);
  return tmax >= tmin;
}

// Trilinear density at a continuous index-space position inside a decoded brick.
float vibrant_sampleSlot(uint slot, vec3 leafOrigin, vec3 pos) {
  if (slot == 0xFFFFFFFFu) return 0.0;
  vec3 p = clamp((pos - leafOrigin) / 8.0, vec3(0.5 / 8.0), vec3(7.5 / 8.0));
  uint spa = pc.slotsPerAxis;
  vec3 base = vec3(slot % spa, (slot / spa) % spa, slot / (spa * spa)) * 8.0;
  vec3 uvw = (base + p * 8.0) / vec3(pc.atlasDim);
  return texture(atlas, uvw).r;
}

// Initialize HDDA + read accessor at the ray entry (after clipping to the active AABB).
void vibrant_marchInit(out pnanovdb_hdda_t hdda, out pnanovdb_readaccessor_t acc,
                       out uint leafBase, vec3 origin, vec3 dir, float tmin, float tmax) {
  pnanovdb_buf_t buf = vibrant_buf();
  pnanovdb_grid_handle_t grid;
  grid.address.byte_offset = 0u;
  pnanovdb_tree_handle_t tree = pnanovdb_grid_get_tree(buf, grid);
  pnanovdb_root_handle_t root = pnanovdb_tree_get_root(buf, tree);
  leafBase = tree.address.byte_offset + uint(pnanovdb_tree_get_node_offset_leaf(buf, tree));
  pnanovdb_readaccessor_init(acc, root);
  ivec3 ijk = ivec3(floor(origin + dir * tmin));
  uint dim = pnanovdb_readaccessor_get_dim(PNANOVDB_GRID_TYPE_FP16, buf, acc, ijk);
  pnanovdb_hdda_init(hdda, origin, tmin, dir, tmax, int(dim));
}

// Advance the HDDA past a marched leaf to its exit t1 WITHOUT re-initializing:
// set tmin = t1 and re-sync voxel/next via hdda_update. hdda_step's forward-stepping
// guard then guarantees monotonic progress (a re-init at a leaf-exit fp boundary can
// otherwise re-enter the same leaf and stall the dispatch).
void vibrant_marchSkipLeaf(inout pnanovdb_hdda_t hdda, inout pnanovdb_readaccessor_t acc,
                           vec3 origin, vec3 dir, float t1) {
  pnanovdb_buf_t buf = vibrant_buf();
  hdda.tmin = t1;
  ivec3 ijk = ivec3(floor(origin + dir * (t1 + 1e-4)));
  uint dim = pnanovdb_readaccessor_get_dim(PNANOVDB_GRID_TYPE_FP16, buf, acc, ijk);
  pnanovdb_hdda_update(hdda, origin, dir, int(dim));
}

// Emission-absorption march with transmittance-volume self-shadowing. Single continuous
// HDDA loop: node-granularity empty-space skips, fixed substeps inside active leaves.
// Returns color; outT = remaining transmittance, outTHit = first-hit t (-1 miss).
vec3 vibrant_marchColor(vec3 origin, vec3 dir, float tmin, float tmax,
                        float sigmaScale, float ds, float tHitEps,
                        sampler3D shadowVol, vec3 shadowOrigin, float shadowExtent,
                        float albedo, vec3 lightColor, float ambient,
                        out float outT, out float outTHit) {
  pnanovdb_buf_t buf = vibrant_buf();
  pnanovdb_hdda_t hdda;
  pnanovdb_readaccessor_t acc;
  uint leafBase;
  vibrant_marchInit(hdda, acc, leafBase, origin, dir, tmin, tmax);
  vec3 C = vec3(0.0);
  float T = 1.0;
  float tHit = -1.0;
  while (pnanovdb_hdda_step(hdda)) {
    vec3 p = origin + dir * (hdda.tmin + 1e-4);
    ivec3 ijk = ivec3(floor(p));
    uint dim = pnanovdb_readaccessor_get_dim(PNANOVDB_GRID_TYPE_FP16, buf, acc, ijk);
    pnanovdb_hdda_update(hdda, origin, dir, int(dim));
    if (dim > 1u) continue;
    if (!pnanovdb_readaccessor_is_active(PNANOVDB_GRID_TYPE_FP16, buf, acc, ijk)) continue;
    uint ordinal = (acc.leaf.address.byte_offset - leafBase) / 96u;
    uint slot = ld.descs[ordinal].brickSlot;
    ivec3 bmin = pnanovdb_leaf_get_bbox_min(buf, acc.leaf);
    vec3 leafOrigin = vec3(bmin & ivec3(~7));
    float t0 = hdda.tmin, t1 = tmax;
    vibrant_rayClip(leafOrigin, leafOrigin + vec3(8.0), origin, dir, t0, t1);
    for (float t = t0; t < t1 && T > 0.01; t += ds) {
      float te = min(t + ds, t1);
      vec3 mid = origin + dir * (0.5 * (t + te));
      float dens = vibrant_sampleSlot(slot, leafOrigin, mid);
      float dt = te - t;
      float sigma = dens * sigmaScale;
      if (dens > tHitEps && tHit < 0.0) tHit = 0.5 * (t + te);
      float shadow = texture(shadowVol, (mid - shadowOrigin) / shadowExtent).r;
      vec3 S = albedo * lightColor * shadow + vec3(ambient);
      float a = 1.0 - exp(-sigma * dt);
      C += T * a * S;
      T *= 1.0 - a;
    }
    if (T <= 0.01) break;
    vibrant_marchSkipLeaf(hdda, acc, origin, dir, t1);
  }
  outT = T;
  outTHit = tHit;
  return C;
}

// Optical-depth march toward the light (transmittance volume build). No shadowing.
float vibrant_marchTau(vec3 origin, vec3 dir, float tmin, float tmax,
                       float sigmaScale, float ds, float maxTau) {
  pnanovdb_buf_t buf = vibrant_buf();
  pnanovdb_hdda_t hdda;
  pnanovdb_readaccessor_t acc;
  uint leafBase;
  vibrant_marchInit(hdda, acc, leafBase, origin, dir, tmin, tmax);
  float tau = 0.0;
  while (pnanovdb_hdda_step(hdda)) {
    vec3 p = origin + dir * (hdda.tmin + 1e-4);
    ivec3 ijk = ivec3(floor(p));
    uint dim = pnanovdb_readaccessor_get_dim(PNANOVDB_GRID_TYPE_FP16, buf, acc, ijk);
    pnanovdb_hdda_update(hdda, origin, dir, int(dim));
    if (dim > 1u) continue;
    if (!pnanovdb_readaccessor_is_active(PNANOVDB_GRID_TYPE_FP16, buf, acc, ijk)) continue;
    uint ordinal = (acc.leaf.address.byte_offset - leafBase) / 96u;
    uint slot = ld.descs[ordinal].brickSlot;
    ivec3 bmin = pnanovdb_leaf_get_bbox_min(buf, acc.leaf);
    vec3 leafOrigin = vec3(bmin & ivec3(~7));
    float t0 = hdda.tmin, t1 = tmax;
    vibrant_rayClip(leafOrigin, leafOrigin + vec3(8.0), origin, dir, t0, t1);
    for (float t = t0; t < t1 && tau < maxTau; t += ds) {
      float te = min(t + ds, t1);
      vec3 mid = origin + dir * (0.5 * (t + te));
      tau += vibrant_sampleSlot(slot, leafOrigin, mid) * sigmaScale * (te - t);
    }
    if (tau >= maxTau) break;
    vibrant_marchSkipLeaf(hdda, acc, origin, dir, t1);
  }
  return tau;
}

#endif  // VIBRANT_MARCH_GLSL
