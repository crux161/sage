/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Host-only rainforest field evaluation & bake helpers.
 *
 * Wraps the vendored eshi sample `examples/rainforest.cpp` (libsumi CPU math)
 * and adds the deterministic tree-placement extraction, terrain albedo model,
 * procedural tree geometry and a SAGEBIN1 writer used by sage_rainforest_bake
 * and sage_rainforest_test.
 *
 * BOUNDARY: this header (and everything it includes) is HOST-ONLY. It must
 * never be compiled into a runtime core archive; the runtime consumes only
 * the cooked SAGEPAK2 data through SageVfs.
 */
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "sage/sage_asset.h"

/* Pull libsumi's GLSL-compat math in at global scope first; rainforest.cpp's
 * own `#include "../glsl_core.h"` then becomes a no-op (#pragma once), so the
 * sample can be nested inside a namespace without re-nesting sumi. */
#include "glsl_core.h"

namespace rf {
#include "examples/rainforest.cpp"
} /* namespace rf */

namespace rfpack {

using rf::vec2;
using rf::vec3;
using rf::vec4;

/* ---- Scene constants (mirrors rainforest.cpp) --------------------------- */
constexpr float kSunDir[3] = { -0.624695f, 0.468521f, -0.624695f };
constexpr float kFogExtinction[3] = { 0.00025f, 0.000375f, 0.001f }; /* 0.00025*(1,1.5,4) */
constexpr float kFogInscatter[3] = { 0.55f, 0.55f, 0.58f };
constexpr float kCloudAltitudeM = 900.0f;
constexpr float kBookmarkEye[3] = { 0.0f, 401.5f, 6.0f };
constexpr float kBookmarkTarget[3] = { 0.0f, 403.5f, -84.0f };

/* ---- Bake configuration -------------------------------------------------- */
constexpr float kDefaultSizeM = 1024.0f;
constexpr float kDefaultCellSizeM = 128.0f;
constexpr int   kHeightGrid = 65;          /* 65x65 samples per cell (2 m step) */
constexpr int   kSplatRes = 128;           /* per-cell SAGETEX1 splat/albedo */
constexpr float kTreeGridStep = 2.0f;      /* treesMap placement grid */
constexpr float kMinTreeSlopeY = 0.60f;    /* drop trees on cliff faces */
constexpr float kTreeKeepProb = 1.00f;     /* dense canopy; cliffs only filter */
constexpr int   kTreeVariants = 3;
constexpr int   kPaletteSize = 16;         /* 4 trunk browns + 12 canopy tints */
constexpr int   kCanopyTintBuckets = 12;

/* ---- Deterministic tree instance extraction ------------------------------ */
struct TreeInstance {
    float x, z, y;         /* world position; y = terrainMap ground height */
    float width, height;   /* original (width, height) scales from treesMap */
    float tint;            /* oMat foliage tint [0,1] */
    float yaw;             /* deterministic yaw (radians) */
    uint32_t variant;      /* 0..kTreeVariants-1 */
};

/*
 * Extracts every treesMap 2 m grid placement whose center falls inside
 * [origin, origin+size) on both axes. Mirrors the shader math exactly:
 *   n = floor(p.xz/2), o = hash2(n), v = hash2(n+(13.1,71.7)),
 *   center = 2*(n+o), height = 4.8*(0.4+0.8*v.x), width = 0.5+0.2*v.x+0.3*v.y,
 *   biome bb = fbm_4(center*0.075)  (evaluated at the tree center — the
 *   shader evaluates it at the shading point; the center is the deterministic
 *   representative), width*=0.5 when bb<0 else height*=0.7,
 *   oMat = 0.5*hash1(n+111) + (bb>0 ? 0.5 : 0).
 * Filters: terrainNormal(center).y < kMinTreeSlopeY (cliffs) and a
 * deterministic keep-hash thinning so the forest is traversable on foot.
 */
static inline void extract_trees(float origin_x, float origin_z, float size_m,
                                 std::vector<TreeInstance>& out) {
    const int n0x = (int)std::floor(origin_x / kTreeGridStep);
    const int n0z = (int)std::floor(origin_z / kTreeGridStep);
    const int n1x = (int)std::floor((origin_x + size_m) / kTreeGridStep);
    const int n1z = (int)std::floor((origin_z + size_m) / kTreeGridStep);
    for (int j = n0z; j < n1z; ++j) {
        for (int i = n0x; i < n1x; ++i) {
            const vec2 n((float)i, (float)j);
            const vec2 o = rf::hash2(n);
            const vec2 c = (n + o) * kTreeGridStep;
            if (c.x < origin_x || c.x >= origin_x + size_m ||
                c.y < origin_z || c.y >= origin_z + size_m) continue;

            const vec2 v = rf::hash2(n + vec2(13.1f, 71.7f));
            float height = rf::kMaxTreeHeight * (0.4f + 0.8f * v.x);
            float width = 0.5f + 0.2f * v.x + 0.3f * v.y;
            const float bb = rf::fbm_4(c * 0.075f);
            if (bb < 0.0f) width *= 0.5f; else height *= 0.7f;
            const float tint = 0.5f * rf::hash1(n + vec2(111.0f)) + (bb > 0.0f ? 0.5f : 0.0f);

            /* Cliff filter + traversability thinning (deterministic hashes). */
            const vec4 hd = rf::terrainMapD(c);
            if (hd.z < kMinTreeSlopeY) continue;
            if (rf::hash1(n + vec2(311.7f)) >= kTreeKeepProb) continue;

            TreeInstance t;
            t.x = c.x; t.z = c.y;
            t.y = rf::terrainMap(c).x;
            t.width = width; t.height = height; t.tint = tint;
            t.yaw = rf::hash1(n + vec2(91.7f)) * 6.28318530718f;
            uint32_t var = (uint32_t)(rf::hash1(n + vec2(57.3f)) * (float)kTreeVariants);
            t.variant = var < (uint32_t)kTreeVariants ? var : (uint32_t)kTreeVariants - 1u;
            out.push_back(t);
        }
    }
}

/* ---- Terrain albedo model (slope / elevation / fbmd_7 rock-moss weights) -- */
/*
 * Bakes the rainforest.cpp terrain shading intent into a linear albedo:
 * dirt base modulated by fbm_9, moss on gentle low slopes, rock on steep
 * faces weighted by the fbmd_7 bump field. out_rock_w is the splat weight
 * stored in the texture alpha channel.
 */
static inline void terrain_albedo(float wx, float wz,
                                  float out_linear[3], float* out_rock_w) {
    const vec2 p(wx, wz);
    const vec4 hd = rf::terrainMapD(p);
    const float h = hd.x;
    const float ny = hd.z;
    const float bump = rf::fbmd_7(vec3(p * 0.35f, h * 0.1f)).x;

    float rock_w = 1.0f - rf::smoothstep(0.45f, 0.78f, ny);
    rock_w = rf::clamp(rock_w + 0.18f * bump, 0.0f, 1.0f);
    const float moss_w = rf::smoothstep(0.62f, 0.92f, ny) *
                         (1.0f - rf::smoothstep(430.0f, 580.0f, h));

    const vec3 dirt = vec3(0.18f, 0.12f, 0.10f) * (0.85f + 0.15f * rf::fbm_9(p * 3.0f));
    const vec3 moss = vec3(0.10f, 0.10f, 0.0f) * (0.2f + rf::abs(rf::fbm_9(p * 30.0f)));
    const vec3 rock = vec3(0.16f, 0.15f, 0.14f) *
                      (0.7f + 0.3f * rf::clamp(bump + 0.5f, 0.0f, 1.0f));
    vec3 col = rf::mix(dirt, moss, moss_w);
    col = rf::mix(col, rock, rock_w);
    /* Dark mossy undergrowth: ground between trunks reads as canopy shadow. */
    col = rf::mix(col, moss * 0.6f, 0.25f) * 0.8f;
    out_linear[0] = col.x; out_linear[1] = col.y; out_linear[2] = col.z;
    if (out_rock_w) *out_rock_w = rock_w;
}

/* ---- Foliage palette (quantized oMat tints + trunk browns) ---------------- */
static inline float linear_to_srgb8(float c) {
    /* The PBR shader decodes albedo with pow(2.2); encode with the inverse. */
    float e = std::pow(rf::clamp(c, 0.0f, 1.0f), 1.0f / 2.2f);
    int v = (int)(e * 255.0f + 0.5f);
    return (float)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline void build_palette(uint8_t out_rgba[kPaletteSize * 4]) {
    for (int t = 0; t < 4; ++t) {
        const float k = 0.75f + 0.5f * ((float)t / 3.0f);
        const vec3 trunk = vec3(0.12f, 0.08f, 0.05f) * k;
        out_rgba[t * 4 + 0] = (uint8_t)linear_to_srgb8(trunk.x);
        out_rgba[t * 4 + 1] = (uint8_t)linear_to_srgb8(trunk.y);
        out_rgba[t * 4 + 2] = (uint8_t)linear_to_srgb8(trunk.z);
        out_rgba[t * 4 + 3] = 255u;
    }
    for (int b = 0; b < kCanopyTintBuckets; ++b) {
        const float oMat = ((float)b + 0.5f) / (float)kCanopyTintBuckets;
        /* treesMap foliage albedo, scaled into a PBR-friendly range. */
        vec3 col = vec3(0.25f, 0.45f, 0.12f) * (0.3f + oMat * 0.7f) +
                   vec3(0.1f, 0.12f, 0.04f) * oMat;
        col = col * 0.65f;
        uint8_t* px = &out_rgba[(4 + b) * 4];
        px[0] = (uint8_t)linear_to_srgb8(col.x);
        px[1] = (uint8_t)linear_to_srgb8(col.y);
        px[2] = (uint8_t)linear_to_srgb8(col.z);
        px[3] = 255u;
    }
}

static inline int canopy_palette_index(float tint) {
    int b = (int)(rf::clamp(tint, 0.0f, 0.999f) * (float)kCanopyTintBuckets);
    return 4 + b;
}

/* ---- Procedural tree geometry (unit tree: height 1, canopy radius 1) ------ */
struct MeshBuf {
    std::vector<SageMeshVertex> v;
    std::vector<uint32_t> i;
};

struct CanopyCluster {
    float cy;   /* center height, fraction of tree height */
    float rx;   /* horizontal radius, fraction of width */
    float ry;   /* vertical radius, fraction of height */
    float ox;   /* xz offset, fraction of width */
    float oz;
    float k;    /* outerness 0..1 (1 = sunlit outer crown, low = shaded interior) */
};

struct TreeVariant {
    float trunk_radius;   /* fraction of width */
    float trunk_top;      /* fraction of height */
    CanopyCluster clusters[2];
};

static inline const TreeVariant& tree_variant(uint32_t v) {
    static const TreeVariant kVariants[kTreeVariants] = {
        { 0.14f, 0.55f, { { 0.72f, 0.85f, 0.30f, 0.10f, -0.06f, 1.00f },
                          { 0.50f, 1.00f, 0.26f, -0.08f, 0.10f, 0.45f } } },
        { 0.10f, 0.68f, { { 0.82f, 0.90f, 0.20f, 0.06f, 0.08f, 1.00f },
                          { 0.66f, 0.70f, 0.16f, -0.10f, -0.06f, 0.50f } } },
        { 0.22f, 0.35f, { { 0.55f, 1.00f, 0.34f, 0.05f, 0.05f, 0.80f },
                          { 0.34f, 0.85f, 0.26f, -0.10f, -0.08f, 0.35f } } },
    };
    return kVariants[v < (uint32_t)kTreeVariants ? v : 0u];
}

static inline void push_vert(MeshBuf& m, const float p[3], const float n[3],
                             float u, float vv) {
    SageMeshVertex sv;
    sv.position[0] = p[0]; sv.position[1] = p[1]; sv.position[2] = p[2];
    sv.normal[0] = n[0]; sv.normal[1] = n[1]; sv.normal[2] = n[2];
    sv.uv[0] = u; sv.uv[1] = vv;
    m.v.push_back(sv);
}

static inline void push_tri(MeshBuf& m, uint32_t a, uint32_t b, uint32_t c) {
    if (a == b || b == c || a == c) return;
    m.i.push_back(a); m.i.push_back(b); m.i.push_back(c);
}

/*
 * Appends one tree (cell-local coordinates) at the given LOD, baking the
 * Shadertoy shading cues into the vertices:
 *   - normals: nor = normalize(gnor + 2.0 * tnor)  (rainforest.cpp line 629)
 *   - uv.x: palette tint texel; uv.y: vertex AO
 *     occ = clamp(hei,0,1) * pow(1 - 2*dis, 3)   (rainforest.cpp line 631)
 *     with hei = height-above-ground fraction x radial factor and dis the
 *     canopy-interior depth (lower/inner clusters + inner radial position).
 * lod 0: 3-seg trunk + two 4x2 lat-long canopy clusters (18 verts);
 * lod 1: two octahedron clusters; lod 2: single tetrahedron blob.
 * The uv palette convention lets one instanced draw carry per-tree tints.
 */
static inline void append_tree(MeshBuf& m, const TreeInstance& t, int lod,
                               float cell_cx, float cell_cz, const float tnor[3]) {
    const TreeVariant& var = tree_variant(t.variant);
    const float cx = t.x - cell_cx, cz = t.z - cell_cz;
    const float cy = t.y;
    const float w = t.width, h = t.height;
    const float cosy = std::cos(t.yaw), siny = std::sin(t.yaw);

    const int canopy_pal = canopy_palette_index(t.tint);
    const int trunk_pal = (int)(t.variant % 4u);
    const float uvx_canopy = ((float)canopy_pal + 0.5f) / (float)kPaletteSize;
    const float uvx_trunk = ((float)trunk_pal + 0.5f) / (float)kPaletteSize;

    /* Shadertoy normal blend: canopy gradient normal pulled toward terrain. */
    auto blend_nor = [&](float gx, float gy, float gz, float out[3]) {
        vec3 n = rf::normalize(vec3(gx, gy, gz) + vec3(tnor[0], tnor[1], tnor[2]) * 2.0f);
        out[0] = n.x; out[1] = n.y; out[2] = n.z;
    };
    auto occ_at = [&](float vy, float radial_norm, float k) {
        const float hei = rf::clamp((vy - cy) / h, 0.0f, 1.0f) * (0.5f + 0.5f * radial_norm);
        const float dis = 0.35f * (1.0f - k) + 0.15f * (1.0f - radial_norm);
        const float o = rf::clamp(hei, 0.0f, 1.0f) *
                        std::pow(rf::clamp(1.0f - 2.0f * dis, 0.0f, 1.0f), 3.0f);
        return rf::clamp(o, 0.05f, 1.0f);
    };

    /* Trunk: open prism from ground to trunk_top (LOD0 only). */
    if (lod == 0) {
        const int seg = 3;
        const float r = var.trunk_radius * w;
        const float y1 = cy + var.trunk_top * h;
        const uint32_t base = (uint32_t)m.v.size();
        for (int s = 0; s < seg; ++s) {
            const float a = 6.28318530718f * (float)s / (float)seg;
            const float dx = std::cos(a), dz = std::sin(a);
            const float rx = dx * cosy - dz * siny;
            const float rz = dx * siny + dz * cosy;
            const float p0[3] = { cx + rx * r, cy, cz + rz * r };
            const float p1[3] = { cx + rx * r, y1, cz + rz * r };
            float nrm[3];
            blend_nor(rx, 0.0f, rz, nrm);
            push_vert(m, p0, nrm, uvx_trunk, 0.22f);
            push_vert(m, p1, nrm, uvx_trunk, 0.30f);
        }
        for (int s = 0; s < seg; ++s) {
            const uint32_t a = base + (uint32_t)(2 * s);
            const uint32_t b = base + (uint32_t)(2 * ((s + 1) % seg));
            push_tri(m, a, b, b + 1u);
            push_tri(m, a, b + 1u, a + 1u);
        }
    }

    const int nclusters = (lod == 2) ? 1 : 2;
    for (int c = 0; c < nclusters; ++c) {
        CanopyCluster cl = var.clusters[c];
        if (lod == 2) { /* single merged blob */
            cl.cy = 0.55f; cl.rx = 1.0f; cl.ry = 0.45f; cl.ox = 0.0f; cl.oz = 0.0f; cl.k = 0.7f;
        }
        const float ey = cy + cl.cy * h;
        const float ox = cx + (cl.ox * cosy - cl.oz * siny) * w;
        const float oz = cz + (cl.ox * siny + cl.oz * cosy) * w;
        const float rx = cl.rx * w, ry = cl.ry * h, rz = cl.rx * w;
        const uint32_t base = (uint32_t)m.v.size();

        auto emit = [&](float lx, float ly, float lz) {
            const float p[3] = { ox + lx * rx, ey + ly * ry, oz + lz * rz };
            float nrm[3];
            blend_nor(lx / rx, ly / ry, lz / rz, nrm);
            const float radial = rf::clamp(std::sqrt(lx * lx + lz * lz + ly * ly), 0.0f, 1.0f);
            push_vert(m, p, nrm, uvx_canopy, occ_at(p[1], radial, cl.k));
        };

        if (lod == 0) {
            const int slices = 4, stacks = 2;
            for (int r = 0; r <= stacks; ++r) {
                const float phi = 3.14159265359f * (float)r / (float)stacks;
                const float sp = std::sin(phi), cp = std::cos(phi);
                for (int s = 0; s <= slices; ++s) {
                    const float th = 6.28318530718f * (float)s / (float)slices;
                    emit(sp * std::cos(th), cp, sp * std::sin(th));
                }
            }
            for (int r = 0; r < stacks; ++r) {
                for (int s = 0; s < slices; ++s) {
                    const uint32_t a = base + (uint32_t)(r * (slices + 1) + s);
                    const uint32_t b = a + (uint32_t)(slices + 1);
                    push_tri(m, a, b, a + 1u);
                    push_tri(m, a + 1u, b, b + 1u);
                }
            }
        } else if (lod == 1) {
            const float pts[6][3] = {
                { 0, 1, 0 }, { 0, -1, 0 }, { 1, 0, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
            };
            for (int k = 0; k < 6; ++k) emit(pts[k][0], pts[k][1], pts[k][2]);
            static const uint32_t kOct[24] = {
                0, 4, 2,  0, 2, 5,  0, 5, 3,  0, 3, 4,
                1, 2, 4,  1, 5, 2,  1, 3, 5,  1, 4, 3
            };
            for (int k = 0; k < 24; k += 3) push_tri(m, base + kOct[k], base + kOct[k + 1], base + kOct[k + 2]);
        } else {
            const float pts[4][3] = {
                { 0, 1, 0 }, { 0.943f, -0.333f, 0 }, { -0.471f, -0.333f, 0.816f }, { -0.471f, -0.333f, -0.816f }
            };
            for (int k = 0; k < 4; ++k) emit(pts[k][0], pts[k][1], pts[k][2]);
            static const uint32_t kTet[12] = { 0, 2, 1, 0, 3, 2, 0, 1, 3, 1, 2, 3 };
            for (int k = 0; k < 12; k += 3) push_tri(m, base + kTet[k], base + kTet[k + 1], base + kTet[k + 2]);
        }
    }
}

/* ---- SAGEBIN1 writer (SCHM / DATA / STRS / CHKS) -------------------------- */
static inline void bin_put_u16(std::vector<uint8_t>& v, uint16_t x) {
    const size_t o = v.size(); v.resize(o + 2); std::memcpy(v.data() + o, &x, 2);
}
static inline void bin_put_u32(std::vector<uint8_t>& v, uint32_t x) {
    const size_t o = v.size(); v.resize(o + 4); std::memcpy(v.data() + o, &x, 4);
}
static inline void bin_put_u64(std::vector<uint8_t>& v, uint64_t x) {
    const size_t o = v.size(); v.resize(o + 8); std::memcpy(v.data() + o, &x, 8);
}
static inline void bin_put_f32(std::vector<uint8_t>& v, float x) {
    uint32_t u; std::memcpy(&u, &x, 4); bin_put_u32(v, u);
}

struct BinField {
    const char* name;
    uint16_t type;
    uint32_t offset;
};

struct BinStruct {
    std::string name;
    std::vector<BinField> fields;
    uint32_t stride = 0;
    std::vector<uint8_t> rows;
    uint32_t instance_count() const {
        return stride ? (uint32_t)(rows.size() / stride) : 0u;
    }
};

struct BinWriter {
    std::vector<BinStruct> structs;

    size_t add_struct(const char* name, const std::vector<BinField>& fields) {
        BinStruct s;
        s.name = name;
        uint32_t off = 0;
        for (BinField f : fields) {
            f.offset = off;
            off += sage_schema_field_size((SageSchemaFieldType)f.type);
            s.fields.push_back(f);
        }
        s.stride = off;
        structs.push_back(std::move(s));
        return structs.size() - 1u;
    }

    void finalize(std::vector<uint8_t>& out) const {
        std::vector<uint8_t> schm, data;
        uint32_t scount = (uint32_t)structs.size();
        uint32_t fcount = 0;
        for (const BinStruct& s : structs) fcount += (uint32_t)s.fields.size();
        bin_put_u32(schm, scount);
        bin_put_u32(schm, fcount);

        uint32_t data_off = 0, first_field = 0;
        for (const BinStruct& s : structs) {
            /* Field descriptors (also hashed into layout_sig). */
            std::vector<uint8_t> fds;
            for (const BinField& f : s.fields) {
                bin_put_u64(fds, sage_xxh64_str(f.name));
                bin_put_u32(fds, f.offset);
                bin_put_u16(fds, f.type);
                bin_put_u16(fds, 0u);
            }
            bin_put_u64(schm, sage_xxh64_str(s.name.c_str()));
            bin_put_u64(schm, sage_xxh64(fds.data(), fds.size(), 0u));
            bin_put_u32(schm, s.stride);
            bin_put_u32(schm, s.instance_count());
            bin_put_u32(schm, data_off);
            bin_put_u32(schm, first_field);
            bin_put_u32(schm, (uint32_t)s.fields.size());
            bin_put_u32(schm, 0u); /* reserved */
            data_off += (uint32_t)s.rows.size();
            first_field += (uint32_t)s.fields.size();
        }
        for (const BinStruct& s : structs) {
            for (const BinField& f : s.fields) {
                bin_put_u64(schm, sage_xxh64_str(f.name));
                bin_put_u32(schm, f.offset);
                bin_put_u16(schm, f.type);
                bin_put_u16(schm, 0u);
            }
        }
        for (const BinStruct& s : structs) {
            data.insert(data.end(), s.rows.begin(), s.rows.end());
        }

        out.clear();
        out.insert(out.end(), &SAGE_BIN1_MAGIC[0], &SAGE_BIN1_MAGIC[0] + 8);
        auto chunk = [&out](const char tag[4], const std::vector<uint8_t>& body) {
            out.insert(out.end(), tag, tag + 4);
            bin_put_u32(out, (uint32_t)body.size());
            out.insert(out.end(), body.begin(), body.end());
        };
        chunk("SCHM", schm);
        chunk("DATA", data);
        const std::vector<uint8_t> strs = { 0 };
        chunk("STRS", strs);
        const uint64_t hash = sage_xxh64(out.data(), out.size(), 0u);
        static const char kChks[4] = { 'C', 'H', 'K', 'S' };
        out.insert(out.end(), &kChks[0], &kChks[0] + 4);
        bin_put_u32(out, 8u);
        bin_put_u64(out, hash);
    }
};

/* ---- Asset path helpers --------------------------------------------------- */
static inline std::string cell_prefix(int cx, int cz) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "cells/%d_%d", cx, cz);
    return std::string(buf);
}

} /* namespace rfpack */