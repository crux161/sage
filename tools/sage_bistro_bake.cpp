/*
 * Offline Amazon Lumberyard Bistro v5.2 -> SAGEBST1 Baker (host tool).
 *
 * Imports BistroExterior.fbx / BistroInterior.fbx via Assimp, merges instanced
 * sub-meshes by material into GPU-optimized buckets (meshoptimizer vertex-cache
 * optimization), decodes DXT1/DXT5 DDS textures directly from pre-baked mip
 * levels into RGBA8, extracts streetlamp lights and curated camera presets,
 * and packs all geometry + textures with LZ4-HC compression for fast runtime
 * loading through SageVfs.
 *
 * Usage:
 *   sage_bistro_bake <input.fbx> <output.sagebistro> [--max-tex=512] [--scale=0]
 */
#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <lz4.h>
#include <lz4hc.h>
#include <meshoptimizer.h>

#include "sage/sage_asset.h"
#include "sage/sage_bistro_format.h"
#include "sage/sage_material.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

static std::string to_lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

static bool contains_ci(const std::string& haystack, const char* needle) {
    return to_lower(haystack).find(to_lower(needle)) != std::string::npos;
}

static std::string basename_any_slash(const std::string& p) {
    size_t pos = p.find_last_of("/\\");
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

static uint16_t rd_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

static uint32_t rd_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static void rgb565_to_rgb8(uint16_t c, uint8_t out[3]) {
    uint8_t r = static_cast<uint8_t>((c >> 11) & 31u);
    uint8_t g = static_cast<uint8_t>((c >> 5) & 63u);
    uint8_t b = static_cast<uint8_t>(c & 31u);
    out[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
    out[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
    out[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
}

struct DecodedImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba;
    uint8_t min_alpha = 255;
    uint8_t max_alpha = 255;
    float avg_alpha = 1.0f;
    float avg_rgb[3] = {1.0f, 1.0f, 1.0f};
};

static void downsample_2x(DecodedImage& img) {
    uint32_t nw = img.width > 1u ? img.width / 2u : 1u;
    uint32_t nh = img.height > 1u ? img.height / 2u : 1u;
    std::vector<uint8_t> dst(static_cast<size_t>(nw) * nh * 4u);
    for (uint32_t y = 0; y < nh; ++y) {
        uint32_t y0 = std::min(y * 2u, img.height - 1u);
        uint32_t y1 = std::min(y * 2u + 1u, img.height - 1u);
        for (uint32_t x = 0; x < nw; ++x) {
            uint32_t x0 = std::min(x * 2u, img.width - 1u);
            uint32_t x1 = std::min(x * 2u + 1u, img.width - 1u);
            const uint8_t* p00 = &img.rgba[(static_cast<size_t>(y0) * img.width + x0) * 4u];
            const uint8_t* p10 = &img.rgba[(static_cast<size_t>(y0) * img.width + x1) * 4u];
            const uint8_t* p01 = &img.rgba[(static_cast<size_t>(y1) * img.width + x0) * 4u];
            const uint8_t* p11 = &img.rgba[(static_cast<size_t>(y1) * img.width + x1) * 4u];
            uint8_t* o = &dst[(static_cast<size_t>(y) * nw + x) * 4u];
            for (int c = 0; c < 4; ++c) {
                o[c] = static_cast<uint8_t>((p00[c] + p10[c] + p01[c] + p11[c] + 2u) / 4u);
            }
        }
    }
    img.width = nw;
    img.height = nh;
    img.rgba.swap(dst);
}

static void decode_bc4_block(const uint8_t* blk, uint8_t out16[16]) {
    uint8_t a0 = blk[0];
    uint8_t a1 = blk[1];
    uint8_t lut[8];
    lut[0] = a0;
    lut[1] = a1;
    if (a0 > a1) {
        lut[2] = static_cast<uint8_t>((6u * a0 + 1u * a1 + 3u) / 7u);
        lut[3] = static_cast<uint8_t>((5u * a0 + 2u * a1 + 3u) / 7u);
        lut[4] = static_cast<uint8_t>((4u * a0 + 3u * a1 + 3u) / 7u);
        lut[5] = static_cast<uint8_t>((3u * a0 + 4u * a1 + 3u) / 7u);
        lut[6] = static_cast<uint8_t>((2u * a0 + 5u * a1 + 3u) / 7u);
        lut[7] = static_cast<uint8_t>((1u * a0 + 6u * a1 + 3u) / 7u);
    } else {
        lut[2] = static_cast<uint8_t>((4u * a0 + 1u * a1 + 2u) / 5u);
        lut[3] = static_cast<uint8_t>((3u * a0 + 2u * a1 + 2u) / 5u);
        lut[4] = static_cast<uint8_t>((2u * a0 + 3u * a1 + 2u) / 5u);
        lut[5] = static_cast<uint8_t>((1u * a0 + 4u * a1 + 2u) / 5u);
        lut[6] = 0u;
        lut[7] = 255u;
    }
    uint64_t bits = 0;
    for (int k = 0; k < 6; ++k) {
        bits |= (static_cast<uint64_t>(blk[2 + k]) << (8 * k));
    }
    for (int p = 0; p < 16; ++p) {
        out16[p] = lut[(bits >> (p * 3)) & 7u];
    }
}

static bool decode_dds_file(const fs::path& path, uint32_t max_dim, DecodedImage& out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    std::streamsize fsize = f.tellg();
    if (fsize < 128) return false;
    std::vector<uint8_t> bytes(static_cast<size_t>(fsize));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(bytes.data()), fsize)) return false;

    if (std::memcmp(bytes.data(), "DDS ", 4) != 0) return false;
    uint32_t height = rd_u32(bytes.data() + 12);
    uint32_t width = rd_u32(bytes.data() + 16);
    uint32_t mip_count = rd_u32(bytes.data() + 28);
    if (mip_count == 0) mip_count = 1;
    char fourcc[5] = {0, 0, 0, 0, 0};
    std::memcpy(fourcc, bytes.data() + 84, 4);

    bool is_dxt1 = (std::strcmp(fourcc, "DXT1") == 0);
    bool is_dxt5 = (std::strcmp(fourcc, "DXT5") == 0);
    bool is_ati2 = (std::strcmp(fourcc, "ATI2") == 0 || std::strcmp(fourcc, "BC5U") == 0);
    if (!is_dxt1 && !is_dxt5 && !is_ati2) {
        return false;
    }
    size_t block_bytes = is_dxt1 ? 8u : 16u;

    /* Skip directly to the first pre-baked mip level <= max_dim. */
    size_t offset = 128u;
    uint32_t mw = width;
    uint32_t mh = height;
    for (uint32_t m = 0; m + 1u < mip_count && (mw > max_dim || mh > max_dim); ++m) {
        size_t bw = (mw + 3u) / 4u;
        size_t bh = (mh + 3u) / 4u;
        size_t level_bytes = bw * bh * block_bytes;
        if (offset + level_bytes >= bytes.size()) break;
        offset += level_bytes;
        mw = mw > 1u ? mw / 2u : 1u;
        mh = mh > 1u ? mh / 2u : 1u;
    }

    size_t bw = (mw + 3u) / 4u;
    size_t bh = (mh + 3u) / 4u;
    if (offset + bw * bh * block_bytes > bytes.size()) return false;

    out.width = mw;
    out.height = mh;
    out.rgba.assign(static_cast<size_t>(mw) * mh * 4u, 255u);

    const uint8_t* src = bytes.data() + offset;
    for (size_t by = 0; by < bh; ++by) {
        for (size_t bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = src + (by * bw + bx) * block_bytes;
            if (is_ati2) {
                uint8_t rx[16], ry[16];
                decode_bc4_block(blk + 0, rx);
                decode_bc4_block(blk + 8, ry);
                for (uint32_t py = 0; py < 4u; ++py) {
                    uint32_t y = static_cast<uint32_t>(by * 4u + py);
                    if (y >= mh) continue;
                    for (uint32_t px = 0; px < 4u; ++px) {
                        uint32_t x = static_cast<uint32_t>(bx * 4u + px);
                        if (x >= mw) continue;
                        uint32_t pidx = py * 4u + px;
                        float fx = (static_cast<float>(rx[pidx]) / 255.0f) * 2.0f - 1.0f;
                        float fy = (static_cast<float>(ry[pidx]) / 255.0f) * 2.0f - 1.0f;
                        float fz = std::sqrt(std::max(0.0f, 1.0f - fx * fx - fy * fy));
                        uint8_t nz = static_cast<uint8_t>(std::clamp(fz * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                        uint8_t* dst = &out.rgba[(static_cast<size_t>(y) * mw + x) * 4u];
                        dst[0] = rx[pidx];
                        dst[1] = ry[pidx];
                        dst[2] = nz;
                        dst[3] = 255u;
                    }
                }
                continue;
            }

            uint8_t a_vals[16];
            const uint8_t* cblk = blk;
            if (is_dxt5) {
                decode_bc4_block(blk, a_vals);
                cblk = blk + 8;
            }

            uint16_t c0 = rd_u16(cblk + 0);
            uint16_t c1 = rd_u16(cblk + 2);
            uint32_t c_bits = rd_u32(cblk + 4);
            uint8_t pal[4][4];
            rgb565_to_rgb8(c0, pal[0]); pal[0][3] = 255u;
            rgb565_to_rgb8(c1, pal[1]); pal[1][3] = 255u;
            if (is_dxt5 || c0 > c1) {
                for (int c = 0; c < 3; ++c) {
                    pal[2][c] = static_cast<uint8_t>((2u * pal[0][c] + pal[1][c] + 1u) / 3u);
                    pal[3][c] = static_cast<uint8_t>((pal[0][c] + 2u * pal[1][c] + 1u) / 3u);
                }
                pal[2][3] = 255u;
                pal[3][3] = 255u;
            } else {
                for (int c = 0; c < 3; ++c) {
                    pal[2][c] = static_cast<uint8_t>((pal[0][c] + pal[1][c]) / 2u);
                    pal[3][c] = 0u;
                }
                pal[2][3] = 255u;
                pal[3][3] = 0u;
            }

            for (uint32_t py = 0; py < 4u; ++py) {
                uint32_t y = static_cast<uint32_t>(by * 4u + py);
                if (y >= mh) continue;
                for (uint32_t px = 0; px < 4u; ++px) {
                    uint32_t x = static_cast<uint32_t>(bx * 4u + px);
                    if (x >= mw) continue;
                    uint32_t pidx = py * 4u + px;
                    uint32_t ci = (c_bits >> (pidx * 2u)) & 3u;
                    uint8_t* dst = &out.rgba[(static_cast<size_t>(y) * mw + x) * 4u];
                    dst[0] = pal[ci][0];
                    dst[1] = pal[ci][1];
                    dst[2] = pal[ci][2];
                    dst[3] = is_dxt5 ? a_vals[pidx] : pal[ci][3];
                }
            }
        }
    }

    while (out.width > max_dim || out.height > max_dim) {
        downsample_2x(out);
    }

    /* Compute alpha and average color diagnostics. */
    uint8_t min_a = 255u, max_a = 0u;
    double sum_a = 0.0, sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
    size_t npix = static_cast<size_t>(out.width) * out.height;
    for (size_t i = 0; i < npix; ++i) {
        uint8_t r = out.rgba[i * 4u + 0u];
        uint8_t g = out.rgba[i * 4u + 1u];
        uint8_t b = out.rgba[i * 4u + 2u];
        uint8_t a = out.rgba[i * 4u + 3u];
        if (a < min_a) min_a = a;
        if (a > max_a) max_a = a;
        sum_r += r;
        sum_g += g;
        sum_b += b;
        sum_a += a;
    }
    out.min_alpha = min_a;
    out.max_alpha = max_a;
    if (npix > 0) {
        double inv = 1.0 / (255.0 * static_cast<double>(npix));
        out.avg_rgb[0] = static_cast<float>(sum_r * inv);
        out.avg_rgb[1] = static_cast<float>(sum_g * inv);
        out.avg_rgb[2] = static_cast<float>(sum_b * inv);
        out.avg_alpha = static_cast<float>(sum_a * inv);
    }
    return true;
}

struct MeshBucket {
    std::string name;
    uint32_t material_index = 0;
    std::vector<SageMeshVertex> vertices;
    std::vector<uint32_t> indices;
    float aabb_min[3] = {1e30f, 1e30f, 1e30f};
    float aabb_max[3] = {-1e30f, -1e30f, -1e30f};
    /* For automatic streetlamp point light extraction */
    std::vector<std::pair<aiVector3D, uint32_t>> emitter_clusters;
};

struct TextureLibrary {
    std::unordered_map<std::string, fs::path> disk_index;
    std::unordered_map<std::string, int32_t> loaded_map;
    std::vector<DecodedImage> images;
    std::vector<uint32_t> flags;
    uint32_t max_dim = 512;

    void index_dir(const fs::path& dir) {
        if (!fs::exists(dir)) return;
        for (const auto& entry : fs::recursive_directory_iterator(dir)) {
            if (!entry.is_regular_file()) continue;
            std::string ext = to_lower(entry.path().extension().string());
            if (ext == ".dds") {
                disk_index[to_lower(entry.path().filename().string())] = entry.path();
            }
        }
    }

    fs::path find_dds(const std::string& hint) const {
        if (hint.empty()) return {};
        std::string bn = to_lower(basename_any_slash(hint));
        auto it = disk_index.find(bn);
        if (it != disk_index.end()) return it->second;
        /* Swap extension to .dds if FBX referenced .png / .tga / .tif */
        size_t dot = bn.find_last_of('.');
        if (dot != std::string::npos) {
            std::string swapped = bn.substr(0, dot) + ".dds";
            it = disk_index.find(swapped);
            if (it != disk_index.end()) return it->second;
        }
        return {};
    }

    int32_t load_texture(const fs::path& p, uint32_t tex_flags) {
        if (p.empty()) return -1;
        std::string key = to_lower(p.filename().string());
        auto it = loaded_map.find(key);
        if (it != loaded_map.end()) return it->second;

        DecodedImage img;
        if (!decode_dds_file(p, max_dim, img)) return -1;
        if ((tex_flags & SAGE_BISTRO_TEX_FLAG_ORM) && img.avg_rgb[0] < 0.05f) {
            /* ORCA Bistro *_Specular.dds leaves R (AO) at 0; restore neutral AO=1.0 so sky ambient works! */
            size_t npix = static_cast<size_t>(img.width) * img.height;
            for (size_t i = 0; i < npix; ++i) {
                img.rgba[i * 4u + 0u] = 255u;
            }
            img.avg_rgb[0] = 1.0f;
        }
        if (img.min_alpha < 220u && img.max_alpha > 200u) {
            tex_flags |= SAGE_BISTRO_TEX_FLAG_ALPHA_CUTOUT;
        }
        int32_t idx = static_cast<int32_t>(images.size());
        images.push_back(std::move(img));
        flags.push_back(tex_flags);
        loaded_map[key] = idx;
        return idx;
    }
};

static std::string query_material_tex(const aiMaterial* mat,
                                      const std::vector<aiTextureType>& types) {
    for (aiTextureType t : types) {
        if (mat->GetTextureCount(t) > 0) {
            aiString s;
            if (mat->GetTexture(t, 0, &s) == AI_SUCCESS && s.length > 0) {
                return std::string(s.C_Str());
            }
        }
    }
    return {};
}

static bool is_lamp_material(const std::string& name) {
    if (contains_ci(name, "metal") ||
        contains_ci(name, "support") ||
        contains_ci(name, "chain") ||
        contains_ci(name, "post") ||
        contains_ci(name, "frame")) {
        return false;
    }
    return contains_ci(name, "emissive") ||
           contains_ci(name, "bulb") ||
           contains_ci(name, "headlight");
}

static bool is_foliage_or_cutout_material(const std::string& name) {
    return contains_ci(name, "doublesided") ||
           contains_ci(name, "masked") ||
           contains_ci(name, "foliage") ||
           contains_ci(name, "leaves") ||
           contains_ci(name, "leaf") ||
           contains_ci(name, "ivy") ||
           contains_ci(name, "flower") ||
           contains_ci(name, "plant") ||
           contains_ci(name, "hedge") ||
           contains_ci(name, "cypress") ||
           contains_ci(name, "bush") ||
           contains_ci(name, "vine") ||
           contains_ci(name, "curtain") ||
           contains_ci(name, "lace") ||
           contains_ci(name, "fence") ||
           contains_ci(name, "ornament");
}

static bool is_clear_glass_material(const std::string& name) {
    return (contains_ci(name, "glass") && !contains_ci(name, "stained")) ||
           contains_ci(name, "bottle_clear") ||
           contains_ci(name, "window_glass");
}

static void collect_node_bounds(const aiScene* scene,
                                const aiNode* node,
                                const aiMatrix4x4& parent_xf,
                                aiVector3D& mn,
                                aiVector3D& mx) {
    aiMatrix4x4 xf = parent_xf * node->mTransformation;
    for (unsigned i = 0; i < node->mNumMeshes; ++i) {
        const aiMesh* m = scene->mMeshes[node->mMeshes[i]];
        for (unsigned v = 0; v < m->mNumVertices; ++v) {
            aiVector3D p = xf * m->mVertices[v];
            if (p.x < mn.x) mn.x = p.x;
            if (p.y < mn.y) mn.y = p.y;
            if (p.z < mn.z) mn.z = p.z;
            if (p.x > mx.x) mx.x = p.x;
            if (p.y > mx.y) mx.y = p.y;
            if (p.z > mx.z) mx.z = p.z;
        }
    }
    for (unsigned c = 0; c < node->mNumChildren; ++c) {
        collect_node_bounds(scene, node->mChildren[c], xf, mn, mx);
    }
}

static void emit_node_geometry(const aiScene* scene,
                               const aiNode* node,
                               const aiMatrix4x4& parent_xf,
                               float unit_scale,
                               const aiVector3D& center_offset,
                               std::vector<MeshBucket>& buckets,
                               std::vector<aiVector3D>& lamp_positions) {
    aiMatrix4x4 xf = parent_xf * node->mTransformation;
    aiMatrix3x3 nmat(xf);
    nmat.Inverse();
    nmat.Transpose();

    std::string node_name = node->mName.C_Str();
    bool node_is_lamp = contains_ci(node_name, "lantern") ||
                        contains_ci(node_name, "stringlight") ||
                        contains_ci(node_name, "streetlamp") ||
                        contains_ci(node_name, "spotlight") ||
                        contains_ci(node_name, "lamp");

    for (unsigned i = 0; i < node->mNumMeshes; ++i) {
        const aiMesh* m = scene->mMeshes[node->mMeshes[i]];
        if (m->mMaterialIndex >= buckets.size() || m->mNumVertices == 0 || m->mNumFaces == 0) {
            continue;
        }
        MeshBucket& b = buckets[m->mMaterialIndex];
        uint32_t base_v = static_cast<uint32_t>(b.vertices.size());
        b.vertices.reserve(b.vertices.size() + m->mNumVertices);
        b.indices.reserve(b.indices.size() + m->mNumFaces * 3u);

        aiVector3D sub_sum(0, 0, 0);
        for (unsigned v = 0; v < m->mNumVertices; ++v) {
            aiVector3D wp = (xf * m->mVertices[v] - center_offset) * unit_scale;
            aiVector3D wn(0.0f, 1.0f, 0.0f);
            if (m->HasNormals()) {
                wn = nmat * m->mNormals[v];
                float len = wn.Length();
                if (len > 1e-6f) wn /= len;
                else wn = aiVector3D(0.0f, 1.0f, 0.0f);
            }
            SageMeshVertex sv{};
            sv.position[0] = wp.x;
            sv.position[1] = wp.y;
            sv.position[2] = wp.z;
            sv.normal[0] = wn.x;
            sv.normal[1] = wn.y;
            sv.normal[2] = wn.z;
            if (m->HasTextureCoords(0)) {
                sv.uv[0] = m->mTextureCoords[0][v].x;
                sv.uv[1] = m->mTextureCoords[0][v].y;
            } else {
                sv.uv[0] = 0.0f;
                sv.uv[1] = 0.0f;
            }
            b.vertices.push_back(sv);
            for (int k = 0; k < 3; ++k) {
                if (sv.position[k] < b.aabb_min[k]) b.aabb_min[k] = sv.position[k];
                if (sv.position[k] > b.aabb_max[k]) b.aabb_max[k] = sv.position[k];
            }
            sub_sum += wp;
        }
        for (unsigned f = 0; f < m->mNumFaces; ++f) {
            const aiFace& face = m->mFaces[f];
            if (face.mNumIndices != 3u) continue;
            b.indices.push_back(base_v + face.mIndices[0]);
            b.indices.push_back(base_v + face.mIndices[1]);
            b.indices.push_back(base_v + face.mIndices[2]);
        }

        if ((node_is_lamp || contains_ci(b.name, "emissive") || contains_ci(b.name, "bulb")) &&
            m->mNumVertices > 0) {
            aiVector3D centroid = sub_sum / static_cast<float>(m->mNumVertices);
            if (centroid.y > 1.2f && centroid.y < 10.0f) {
                lamp_positions.push_back(centroid);
            }
        }
    }

    for (unsigned c = 0; c < node->mNumChildren; ++c) {
        emit_node_geometry(scene, node->mChildren[c], xf, unit_scale, center_offset,
                           buckets, lamp_positions);
    }
}

static bool find_node_transform(const aiNode* node,
                                const std::string& target_name,
                                const aiMatrix4x4& parent_xf,
                                aiMatrix4x4& out_xf) {
    aiMatrix4x4 xf = parent_xf * node->mTransformation;
    if (target_name == node->mName.C_Str()) {
        out_xf = xf;
        return true;
    }
    for (unsigned c = 0; c < node->mNumChildren; ++c) {
        if (find_node_transform(node->mChildren[c], target_name, xf, out_xf)) return true;
    }
    return false;
}

static uint16_t float_to_f16(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x00800000u;
        return static_cast<uint16_t>(sign | (mant >> (14 - exp)));
    }
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7BFFu);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

/* Minimal Radiance .hdr (RGBE + adaptive RLE) loader -> downsampled RGBA16F equirectangular map */
static bool load_radiance_hdr_rgba16f(const fs::path& path,
                                      uint32_t dst_w,
                                      uint32_t dst_h,
                                      std::vector<uint16_t>& out_rgba16f) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string line;
    int src_w = 0, src_h = 0;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
    }
    if (!std::getline(f, line)) return false;
    if (std::sscanf(line.c_str(), "-Y %d +X %d", &src_h, &src_w) != 2 || src_w <= 0 || src_h <= 0) {
        return false;
    }

    std::vector<float> rgb(static_cast<size_t>(src_w) * src_h * 3u, 0.0f);
    std::vector<uint8_t> scanline(static_cast<size_t>(src_w) * 4u);
    for (int y = 0; y < src_h; ++y) {
        uint8_t hdr4[4];
        if (!f.read(reinterpret_cast<char*>(hdr4), 4)) return false;
        if (hdr4[0] == 2 && hdr4[1] == 2 && ((hdr4[2] << 8) | hdr4[3]) == src_w) {
            /* New-style RLE: 4 separate channels */
            for (int ch = 0; ch < 4; ++ch) {
                int x = 0;
                while (x < src_w) {
                    uint8_t code = 0;
                    if (!f.read(reinterpret_cast<char*>(&code), 1)) return false;
                    if (code > 128) {
                        int count = code - 128;
                        uint8_t val = 0;
                        if (!f.read(reinterpret_cast<char*>(&val), 1)) return false;
                        for (int k = 0; k < count && x < src_w; ++k, ++x) {
                            scanline[static_cast<size_t>(x) * 4u + ch] = val;
                        }
                    } else {
                        int count = code;
                        for (int k = 0; k < count && x < src_w; ++k, ++x) {
                            uint8_t val = 0;
                            if (!f.read(reinterpret_cast<char*>(&val), 1)) return false;
                            scanline[static_cast<size_t>(x) * 4u + ch] = val;
                        }
                    }
                }
            }
        } else {
            /* Uncompressed scanline */
            std::memcpy(scanline.data(), hdr4, 4);
            if (src_w > 1 && !f.read(reinterpret_cast<char*>(scanline.data() + 4), (src_w - 1) * 4)) {
                return false;
            }
        }
        float* row = &rgb[static_cast<size_t>(y) * src_w * 3u];
        for (int x = 0; x < src_w; ++x) {
            const uint8_t* p = &scanline[static_cast<size_t>(x) * 4u];
            if (p[3] > 0) {
                float e = std::ldexp(1.0f, static_cast<int>(p[3]) - (128 + 8));
                row[x * 3 + 0] = std::min(p[0] * e, 24.0f);
                row[x * 3 + 1] = std::min(p[1] * e, 24.0f);
                row[x * 3 + 2] = std::min(p[2] * e, 24.0f);
            }
        }
    }

    /* Area-averaged downsample to dst_w x dst_h RGBA16F */
    out_rgba16f.assign(static_cast<size_t>(dst_w) * dst_h * 4u, 0u);
    uint16_t one_f16 = float_to_f16(1.0f);
    for (uint32_t y = 0; y < dst_h; ++y) {
        int y0 = static_cast<int>((static_cast<uint64_t>(y) * src_h) / dst_h);
        int y1 = std::max(y0 + 1, static_cast<int>((static_cast<uint64_t>(y + 1u) * src_h) / dst_h));
        y1 = std::min(y1, src_h);
        for (uint32_t x = 0; x < dst_w; ++x) {
            int x0 = static_cast<int>((static_cast<uint64_t>(x) * src_w) / dst_w);
            int x1 = std::max(x0 + 1, static_cast<int>((static_cast<uint64_t>(x + 1u) * src_w) / dst_w));
            x1 = std::min(x1, src_w);
            double sr = 0.0, sg = 0.0, sb = 0.0;
            int cnt = 0;
            for (int sy = y0; sy < y1; ++sy) {
                const float* row = &rgb[static_cast<size_t>(sy) * src_w * 3u];
                for (int sx = x0; sx < x1; ++sx) {
                    sr += row[sx * 3 + 0];
                    sg += row[sx * 3 + 1];
                    sb += row[sx * 3 + 2];
                    cnt++;
                }
            }
            float inv = cnt > 0 ? (1.0f / static_cast<float>(cnt)) : 0.0f;
            uint16_t* dst = &out_rgba16f[(static_cast<size_t>(y) * dst_w + x) * 4u];
            dst[0] = float_to_f16(static_cast<float>(sr) * inv);
            dst[1] = float_to_f16(static_cast<float>(sg) * inv);
            dst[2] = float_to_f16(static_cast<float>(sb) * inv);
            dst[3] = one_f16;
        }
    }
    return true;
}

static bool is_tiny_non_shadow_caster(const std::string& name) {
    return contains_ci(name, "paris_flowers") ||
           contains_ci(name, "liquorbottle") ||
           contains_ci(name, "cutlery") ||
           contains_ci(name, "ashtray") ||
           contains_ci(name, "odometer") ||
           (contains_ci(name, "glass") && !contains_ci(name, "stained"));
}

static std::vector<uint8_t> lz4_compress_buf(const void* data, size_t size) {
    int bound = LZ4_compressBound(static_cast<int>(size));
    std::vector<uint8_t> out(static_cast<size_t>(bound));
    int csize = LZ4_compress_HC(reinterpret_cast<const char*>(data),
                                reinterpret_cast<char*>(out.data()),
                                static_cast<int>(size),
                                bound,
                                6);
    if (csize <= 0) {
        std::fprintf(stderr, "LZ4 compression failed for %zu bytes\n", size);
        std::exit(1);
    }
    out.resize(static_cast<size_t>(csize));
    return out;
}

} /* namespace */

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
                     "Usage: %s <input.fbx> <output.sagebistro> [--max-tex=512] [--scale=0]\n",
                     argv[0]);
        return 1;
    }

    fs::path input_path = argv[1];
    fs::path output_path = argv[2];
    fs::path materials_out_path;
    uint32_t max_tex_dim = 512u;
    float forced_scale = 0.0f;

    for (int i = 3; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.rfind("--max-tex=", 0) == 0) {
            max_tex_dim = static_cast<uint32_t>(std::strtoul(arg.c_str() + 10, nullptr, 10));
            if (max_tex_dim < 32u) max_tex_dim = 32u;
            if (max_tex_dim > 2048u) max_tex_dim = 2048u;
        } else if (arg.rfind("--scale=", 0) == 0) {
            forced_scale = static_cast<float>(std::strtod(arg.c_str() + 8, nullptr));
        } else if (arg.rfind("--materials-out=", 0) == 0) {
            materials_out_path = arg.substr(16);
        }
    }

    std::printf("[sage_bistro_bake] Importing %s ...\n", input_path.c_str());
    Assimp::Importer importer;
    unsigned flags = aiProcess_Triangulate |
                     aiProcess_GenSmoothNormals |
                     aiProcess_JoinIdenticalVertices |
                     aiProcess_FlipUVs |
                     aiProcess_SortByPType;
    const aiScene* scene = importer.ReadFile(input_path.string(), flags);
    if (!scene || !scene->mRootNode) {
        std::fprintf(stderr, "Assimp import failed: %s\n", importer.GetErrorString());
        return 1;
    }

    /* Inspect full transformed bounds to normalize to real-world meters (street at Y ~= 0). */
    aiVector3D raw_min(1e30f, 1e30f, 1e30f), raw_max(-1e30f, -1e30f, -1e30f);
    collect_node_bounds(scene, scene->mRootNode, aiMatrix4x4(), raw_min, raw_max);
    aiVector3D raw_ext = raw_max - raw_min;
    float max_axis = std::max({raw_ext.x, raw_ext.y, raw_ext.z});
    /* BistroExterior exports ~1.67 units/meter (Vespa ~2.06 units, chair ~1.64 units); 0.6 -> true meters. */
    float unit_scale = forced_scale > 0.0f
                           ? forced_scale
                           : (max_axis > 400.0f ? 0.01f : (max_axis > 120.0f ? 0.60f : 1.0f));
    /* Center XZ around origin and keep raw Y=0 as street ground plane! */
    aiVector3D center_offset(0.5f * (raw_min.x + raw_max.x),
                             0.0f,
                             0.5f * (raw_min.z + raw_max.z));

    std::printf("[sage_bistro_bake] Raw bounds: (%.1f, %.1f, %.1f) .. (%.1f, %.1f, %.1f) -> scale=%.4f\n",
                raw_min.x, raw_min.y, raw_min.z, raw_max.x, raw_max.y, raw_max.z, unit_scale);
    std::printf("[sage_bistro_bake] Scene: %u meshes, %u materials, %u cameras, %u lights\n",
                scene->mNumMeshes, scene->mNumMaterials, scene->mNumCameras, scene->mNumLights);

    /* Index Textures/ directory next to the FBX file. */
    TextureLibrary texlib;
    texlib.max_dim = max_tex_dim;
    texlib.index_dir(input_path.parent_path() / "Textures");
    std::printf("[sage_bistro_bake] Indexed %zu DDS files in Textures/\n", texlib.disk_index.size());

    /* Collect and merge all instanced sub-meshes by material bucket. */
    std::vector<MeshBucket> buckets(scene->mNumMaterials);
    for (unsigned m = 0; m < scene->mNumMaterials; ++m) {
        aiString name;
        scene->mMaterials[m]->Get(AI_MATKEY_NAME, name);
        buckets[m].name = name.length > 0 ? name.C_Str() : ("material_" + std::to_string(m));
        buckets[m].material_index = m;
    }

    std::vector<aiVector3D> lamp_positions;
    emit_node_geometry(scene, scene->mRootNode, aiMatrix4x4(),
                       unit_scale, center_offset, buckets, lamp_positions);

    /* Prepare header & material/mesh metadata. */
    SageBistroHeader hdr{};
    std::memcpy(hdr.magic, SAGE_BISTRO_MAGIC, 8);
    hdr.version = SAGE_BISTRO_VERSION;
    hdr.aabb_min[0] = hdr.aabb_min[1] = hdr.aabb_min[2] = 1e30f;
    hdr.aabb_max[0] = hdr.aabb_max[1] = hdr.aabb_max[2] = -1e30f;

    std::vector<SageBistroMeshEntry> mesh_entries;
    std::vector<SageMaterialDesc> phys_materials;
    std::vector<std::vector<uint8_t>> mesh_vb_blobs;
    uint32_t tag_glass = 0u, tag_metal = 0u, tag_fabric = 0u, tag_foliage = 0u;
    uint32_t tag_wax = 0u, tag_stone = 0u, tag_wood = 0u, tag_emissive = 0u;
    std::vector<std::vector<uint8_t>> mesh_ib_blobs;

    uint32_t mapped_albedo_count = 0u;
    uint32_t mapped_orm_count = 0u;
    uint32_t mapped_normal_count = 0u;
    uint32_t alpha_cutout_count = 0u;

    for (unsigned m = 0; m < scene->mNumMaterials; ++m) {
        MeshBucket& b = buckets[m];
        if (b.vertices.empty() || b.indices.empty()) continue;

        /* Skip invisible/clear glass shells covering streetlamp bulbs so opaque PBR stays crisp. */
        if (is_clear_glass_material(b.name) && contains_ci(b.name, "bulb")) {
            continue;
        }

        const aiMaterial* mat = scene->mMaterials[m];
        std::string base_hint = query_material_tex(mat, {aiTextureType_BASE_COLOR, aiTextureType_DIFFUSE});
        std::string spec_hint = query_material_tex(mat, {aiTextureType_SPECULAR, aiTextureType_METALNESS,
                                                         aiTextureType_DIFFUSE_ROUGHNESS, aiTextureType_SHININESS,
                                                         aiTextureType_UNKNOWN});
        std::string norm_hint = query_material_tex(mat, {aiTextureType_NORMALS, aiTextureType_HEIGHT});
        std::string emis_hint = query_material_tex(mat, {aiTextureType_EMISSIVE});

        fs::path base_path = texlib.find_dds(base_hint);
        if (base_path.empty()) {
            base_path = texlib.find_dds(b.name + "_BaseColor.dds");
        }
        if (base_path.empty() && b.name.rfind("MASTER_", 0) == 0) {
            base_path = texlib.find_dds(b.name.substr(7) + "_BaseColor.dds");
        }

        fs::path orm_path = texlib.find_dds(spec_hint);
        if (orm_path.empty() && !base_path.empty()) {
            std::string stem = base_path.filename().string();
            size_t pos = to_lower(stem).rfind("_basecolor.dds");
            if (pos != std::string::npos) {
                orm_path = texlib.find_dds(stem.substr(0, pos) + "_Specular.dds");
            }
        }
        if (orm_path.empty()) {
            orm_path = texlib.find_dds(b.name + "_Specular.dds");
        }

        fs::path norm_path = texlib.find_dds(norm_hint);
        if (norm_path.empty() && !base_path.empty()) {
            std::string stem = base_path.filename().string();
            size_t pos = to_lower(stem).rfind("_basecolor.dds");
            if (pos != std::string::npos) {
                norm_path = texlib.find_dds(stem.substr(0, pos) + "_Normal.dds");
            }
        }
        if (norm_path.empty()) {
            norm_path = texlib.find_dds(b.name + "_Normal.dds");
        }

        fs::path emis_path = texlib.find_dds(emis_hint);
        if (emis_path.empty() && !base_path.empty()) {
            std::string stem = base_path.filename().string();
            size_t pos = to_lower(stem).rfind("_basecolor.dds");
            if (pos != std::string::npos) {
                emis_path = texlib.find_dds(stem.substr(0, pos) + "_Emissive.dds");
            }
        }

        int32_t albedo_idx = texlib.load_texture(base_path, 0u);
        int32_t orm_idx = texlib.load_texture(orm_path, SAGE_BISTRO_TEX_FLAG_ORM);
        int32_t norm_idx = texlib.load_texture(norm_path, SAGE_BISTRO_TEX_FLAG_NORMAL);
        if (albedo_idx >= 0) mapped_albedo_count++;
        if (orm_idx >= 0) mapped_orm_count++;
        if (norm_idx >= 0) mapped_normal_count++;

        /* Optimize vertex cache + vertex fetch via meshoptimizer for max GPU throughput! */
        std::vector<uint32_t> opt_idx(b.indices.size());
        meshopt_optimizeVertexCache(opt_idx.data(), b.indices.data(), b.indices.size(), b.vertices.size());
        std::vector<SageMeshVertex> opt_verts(b.vertices.size());
        size_t unique_v = meshopt_optimizeVertexFetch(opt_verts.data(), opt_idx.data(), opt_idx.size(),
                                                      b.vertices.data(), b.vertices.size(),
                                                      sizeof(SageMeshVertex));
        opt_verts.resize(unique_v);

        SageBistroMeshEntry me{};
        std::snprintf(me.name, sizeof(me.name), "%s", b.name.c_str());
        me.vertex_count = static_cast<uint32_t>(opt_verts.size());
        me.index_count = static_cast<uint32_t>(opt_idx.size());
        me.albedo_tex_index = albedo_idx;
        me.orm_tex_index = orm_idx;
        me.normal_tex_index = norm_idx;

        aiColor4D diff(1.0f, 1.0f, 1.0f, 1.0f);
        if (albedo_idx < 0) {
            if (mat->Get(AI_MATKEY_COLOR_DIFFUSE, diff) != AI_SUCCESS) {
                diff = aiColor4D(0.72f, 0.70f, 0.66f, 1.0f);
            }
            /* Convert approximate sRGB diffuse color to linear if untextured. */
            me.base_color[0] = std::pow(std::clamp(diff.r, 0.0f, 1.0f), 2.2f);
            me.base_color[1] = std::pow(std::clamp(diff.g, 0.0f, 1.0f), 2.2f);
            me.base_color[2] = std::pow(std::clamp(diff.b, 0.0f, 1.0f), 2.2f);
            me.base_color[3] = 1.0f;
        } else {
            /* White multiplier so the BaseColor texture carries full PBR albedo. */
            me.base_color[0] = 1.0f;
            me.base_color[1] = 1.0f;
            me.base_color[2] = 1.0f;
            me.base_color[3] = 1.0f;
        }

        if (orm_idx >= 0) {
            /* ORM texture holds R=AO, G=Roughness, B=Metalness -> set scalar factors to 1.0! */
            me.ao = 1.0f;
            me.roughness = 1.0f;
            me.metallic = 1.0f;
        } else {
            me.ao = 1.0f;
            me.roughness = 0.65f;
            me.metallic = contains_ci(b.name, "metal") || contains_ci(b.name, "iron") ||
                          contains_ci(b.name, "brass") || contains_ci(b.name, "copper") ||
                          contains_ci(b.name, "chrome")
                              ? 0.85f
                              : 0.0f;
        }

        if (is_clear_glass_material(b.name) && !is_lamp_material(b.name)) {
            /* Crisp reflective dark tinted glass windows */
            me.base_color[0] *= 0.22f;
            me.base_color[1] *= 0.28f;
            me.base_color[2] *= 0.34f;
            me.roughness = 0.08f;
            me.metallic = 0.15f;
        }

        me.emissive = 0.0f;
        if (!emis_path.empty() || is_lamp_material(b.name)) {
            me.emissive = contains_ci(b.name, "bulb") || contains_ci(b.name, "emissive") ? 4.8f : 1.6f;
            if (contains_ci(b.name, "streetlight") || contains_ci(b.name, "lantern") || contains_ci(b.name, "spotlight")) {
                /* Warm glowing Parisian streetlamp glass (override dark unlit glass texture) */
                me.albedo_tex_index = -1;
                me.base_color[0] = 1.00f;
                me.base_color[1] = 0.84f;
                me.base_color[2] = 0.54f;
                me.emissive = 4.2f;
            } else if (albedo_idx < 0 && me.base_color[0] < 0.2f && me.base_color[1] < 0.2f) {
                me.base_color[0] = 1.0f;
                me.base_color[1] = 0.84f;
                me.base_color[2] = 0.56f;
            }
        }

        bool has_cutout = (albedo_idx >= 0 && (texlib.flags[static_cast<size_t>(albedo_idx)] & SAGE_BISTRO_TEX_FLAG_ALPHA_CUTOUT));
        if (has_cutout || (albedo_idx >= 0 && is_foliage_or_cutout_material(b.name) &&
                           texlib.images[static_cast<size_t>(albedo_idx)].min_alpha < 250u)) {
            me.alpha_cutoff = 0.45f;
            alpha_cutout_count++;
        } else {
            me.alpha_cutoff = 0.0f;
        }
        me.cast_shadow = is_tiny_non_shadow_caster(b.name) ? 0 : 1;

        for (int k = 0; k < 3; ++k) {
            me.aabb_min[k] = b.aabb_min[k];
            me.aabb_max[k] = b.aabb_max[k];
            if (b.aabb_min[k] < hdr.aabb_min[k]) hdr.aabb_min[k] = b.aabb_min[k];
            if (b.aabb_max[k] > hdr.aabb_max[k]) hdr.aabb_max[k] = b.aabb_max[k];
        }

        size_t vb_bytes = opt_verts.size() * sizeof(SageMeshVertex);
        size_t ib_bytes = opt_idx.size() * sizeof(uint32_t);
        me.vb_uncompressed_size = static_cast<uint32_t>(vb_bytes);
        me.ib_uncompressed_size = static_cast<uint32_t>(ib_bytes);

        mesh_vb_blobs.push_back(lz4_compress_buf(opt_verts.data(), vb_bytes));
        mesh_ib_blobs.push_back(lz4_compress_buf(opt_idx.data(), ib_bytes));
        me.vb_compressed_size = static_cast<uint32_t>(mesh_vb_blobs.back().size());
        me.ib_compressed_size = static_cast<uint32_t>(mesh_ib_blobs.back().size());

        hdr.total_vertices += me.vertex_count;
        hdr.total_triangles += me.index_count / 3u;

        /* M15: Build physically tagged SAGEMTL1 descriptor for this Bistro material bucket */
        {
            SageMaterialDesc md = sage_material_desc_default();
            if (contains_ci(b.name, "wax") || contains_ci(b.name, "candle")) {
                md = sage_material_preset(SAGE_MAT_PRESET_WAX);
                tag_wax++;
            } else if ((is_clear_glass_material(b.name) || contains_ci(b.name, "wine") ||
                        contains_ci(b.name, "window") || contains_ci(b.name, "bottle")) &&
                       !is_lamp_material(b.name)) {
                md = sage_material_preset(SAGE_MAT_PRESET_CLEAR_GLASS);
                if (contains_ci(b.name, "wine") || contains_ci(b.name, "bottle") ||
                    contains_ci(b.name, "glassware") || contains_ci(b.name, "goblet")) {
                    md.dispersion = 0.04f;
                    md.attenuation_distance_m = 0.25f;
                    md.shading_flags &= ~SAGE_MAT_FLAG_THIN_WALLED;
                } else {
                    /* Architectural storefront window glass */
                    md.shading_flags |= SAGE_MAT_FLAG_THIN_WALLED;
                    md.attenuation_color[0] = 0.86f;
                    md.attenuation_color[1] = 0.94f;
                    md.attenuation_color[2] = 0.92f;
                }
                tag_glass++;
            } else if (is_foliage_or_cutout_material(b.name) || contains_ci(b.name, "plant") ||
                       contains_ci(b.name, "shrub") || contains_ci(b.name, "hedge") ||
                       contains_ci(b.name, "tree")) {
                md = sage_material_desc_default();
                md.shading_flags |= SAGE_MAT_FLAG_THIN_WALLED | SAGE_MAT_FLAG_DOUBLE_SIDED;
                md.subsurface_weight = 0.55f;
                md.subsurface_color[0] = 0.42f;
                md.subsurface_color[1] = 0.68f;
                md.subsurface_color[2] = 0.18f;
                md.subsurface_radius_m[0] = 0.008f;
                md.subsurface_radius_m[1] = 0.015f;
                md.subsurface_radius_m[2] = 0.004f;
                md.diffuse_roughness = 0.45f;
                md.wetness_porosity = 0.35f;
                tag_foliage++;
            } else if (contains_ci(b.name, "awning") || contains_ci(b.name, "fabric") ||
                       contains_ci(b.name, "cloth") || contains_ci(b.name, "curtain") ||
                       contains_ci(b.name, "napkin") || contains_ci(b.name, "linen") ||
                       contains_ci(b.name, "umbrella") || contains_ci(b.name, "banner") ||
                       contains_ci(b.name, "cushion") || contains_ci(b.name, "velvet")) {
                md = sage_material_preset(SAGE_MAT_PRESET_VELVET);
                md.sheen_weight = 0.85f;
                md.sheen_roughness = 0.42f;
                md.diffuse_roughness = 0.72f;
                md.wetness_porosity = 0.80f;
                tag_fabric++;
            } else if (contains_ci(b.name, "brass") || contains_ci(b.name, "gold")) {
                md = sage_material_preset(SAGE_MAT_PRESET_POLISHED_GOLD);
                md.anisotropy = 0.25f;
                tag_metal++;
            } else if (contains_ci(b.name, "copper") || contains_ci(b.name, "bronze")) {
                md = sage_material_preset(SAGE_MAT_PRESET_COPPER);
                md.anisotropy = 0.20f;
                tag_metal++;
            } else if (contains_ci(b.name, "chrome") || contains_ci(b.name, "steel") ||
                       contains_ci(b.name, "silver") || contains_ci(b.name, "cutlery")) {
                md = sage_material_preset(SAGE_MAT_PRESET_CHROME);
                md.anisotropy = 0.15f;
                tag_metal++;
            } else if (contains_ci(b.name, "metal") || contains_ci(b.name, "iron") ||
                       contains_ci(b.name, "aluminum") || contains_ci(b.name, "tin")) {
                md = sage_material_preset(SAGE_MAT_PRESET_BRUSHED_ALUMINUM);
                tag_metal++;
            } else if (contains_ci(b.name, "vespa") || contains_ci(b.name, "car_paint") ||
                       contains_ci(b.name, "lacquer")) {
                md = sage_material_preset(SAGE_MAT_PRESET_CAR_PAINT);
                tag_metal++;
            } else if (contains_ci(b.name, "cobblestone") || contains_ci(b.name, "pavement") ||
                       contains_ci(b.name, "curb") || contains_ci(b.name, "road") ||
                       contains_ci(b.name, "asphalt")) {
                md = sage_material_preset(SAGE_MAT_PRESET_COBBLESTONE);
                md.wetness_porosity = 0.90f;
                tag_stone++;
            } else if (contains_ci(b.name, "plaster") || contains_ci(b.name, "stucco") ||
                       contains_ci(b.name, "brick") || contains_ci(b.name, "stone") ||
                       contains_ci(b.name, "concrete") || contains_ci(b.name, "wall") ||
                       contains_ci(b.name, "facade") || contains_ci(b.name, "terracotta")) {
                md = sage_material_preset(SAGE_MAT_PRESET_PLASTER);
                md.wetness_porosity = 0.78f;
                tag_stone++;
            } else if (contains_ci(b.name, "wood") || contains_ci(b.name, "oak") ||
                       contains_ci(b.name, "barrel") || contains_ci(b.name, "door") ||
                       contains_ci(b.name, "table") || contains_ci(b.name, "chair") ||
                       contains_ci(b.name, "bar") || contains_ci(b.name, "floor")) {
                md = sage_material_preset(SAGE_MAT_PRESET_OAK_WOOD);
                if (contains_ci(b.name, "table") || contains_ci(b.name, "bar")) {
                    md.coat_weight = 0.45f;
                    md.coat_roughness = 0.14f;
                }
                tag_wood++;
            }

            std::snprintf(md.name, sizeof(md.name), "%s", me.name);
            md.base_color[0] = me.base_color[0];
            md.base_color[1] = me.base_color[1];
            md.base_color[2] = me.base_color[2];
            md.opacity = me.base_color[3];
            if (orm_idx >= 0) {
                md.metallic = me.metallic;
                md.roughness = me.roughness;
            }
            md.ao = me.ao;
            if (me.alpha_cutoff > 0.01f) {
                md.alpha_cutoff = me.alpha_cutoff;
                md.shading_flags |= SAGE_MAT_FLAG_ALPHA_CUTOUT;
            }
            if (me.emissive > 0.01f) {
                md.emissive_color[0] = me.base_color[0];
                md.emissive_color[1] = me.base_color[1];
                md.emissive_color[2] = me.base_color[2];
                md.emissive_strength = me.emissive;
                tag_emissive++;
            }
            /* Store 1-based texture indices so runtime maps directly to loaded textures[]. */
            md.albedo_tex = (albedo_idx >= 0) ? static_cast<uint32_t>(albedo_idx + 1) : 0u;
            md.orm_tex = (orm_idx >= 0) ? static_cast<uint32_t>(orm_idx + 1) : 0u;
            md.normal_tex = (norm_idx >= 0) ? static_cast<uint32_t>(norm_idx + 1) : 0u;
            sage_material_sanitize(&md);
            phys_materials.push_back(md);
        }

        mesh_entries.push_back(me);
    }

    /* Find exact street-level ground height and iconic Bistro focal point (Bistro sign / terrace). */
    float ground_y = 0.2f;
    float focal[3] = {0.0f, 2.5f, 0.0f};
    bool found_focal = false;
    for (const auto& me : mesh_entries) {
        std::string low = to_lower(me.name);
        if (low.find("pavement_cobblestone_wet_blendshader") != std::string::npos ||
            low.find("pavement_cobblestone_01") != std::string::npos) {
            ground_y = 0.5f * (me.aabb_min[1] + me.aabb_max[1]);
        }
        if (low.find("bistro_sign_main") != std::string::npos) {
            focal[0] = 0.5f * (me.aabb_min[0] + me.aabb_max[0]);
            focal[1] = 0.5f * (me.aabb_min[1] + me.aabb_max[1]) - 0.8f;
            focal[2] = 0.5f * (me.aabb_min[2] + me.aabb_max[2]);
            found_focal = true;
        }
    }

    /* Populate curated camera presets (including FBX's embedded camera if present!). */
    uint32_t cam_n = 0u;
    if (scene->mNumCameras > 0) {
        const aiCamera* c = scene->mCameras[0];
        aiMatrix4x4 cxf;
        if (find_node_transform(scene->mRootNode, c->mName.C_Str(), aiMatrix4x4(), cxf)) {
            aiVector3D pos = (cxf * c->mPosition - center_offset) * unit_scale;
            aiMatrix3x3 rot(cxf);
            aiVector3D look = rot * c->mLookAt;
            if (look.Length() < 1e-4f) look = aiVector3D(0.0f, 0.0f, -1.0f);
            look.Normalize();
            aiVector3D target = pos + look * 18.0f;
            SageBistroCameraDesc cd{};
            std::snprintf(cd.name, sizeof(cd.name), "Bistro Hero Street");
            cd.position[0] = pos.x; cd.position[1] = pos.y; cd.position[2] = pos.z;
            cd.target[0] = target.x; cd.target[1] = target.y; cd.target[2] = target.z;
            cd.up[0] = 0.0f; cd.up[1] = 1.0f; cd.up[2] = 0.0f;
            cd.fov_y_degrees = 52.0f;
            hdr.cameras[cam_n++] = cd;
            std::printf("[sage_bistro_bake] Extracted FBX camera '%s' pos=(%.2f, %.2f, %.2f) look=(%.2f, %.2f, %.2f)\n",
                        c->mName.C_Str(), pos.x, pos.y, pos.z, look.x, look.y, look.z);
        }
    }

    /* Compute street-level architectural overview presets anchored to true cobblestone ground_y & Bistro focal point. */
    float cx = found_focal ? focal[0] : 0.5f * (hdr.aabb_min[0] + hdr.aabb_max[0]);
    float cz = found_focal ? focal[2] : 0.5f * (hdr.aabb_min[2] + hdr.aabb_max[2]);
    float sx = hdr.aabb_max[0] - hdr.aabb_min[0];
    float sy = hdr.aabb_max[1] - hdr.aabb_min[1];
    float sz = hdr.aabb_max[2] - hdr.aabb_min[2];
    std::printf("[sage_bistro_bake] Scaled bounds (meters): (%.2f, %.2f, %.2f) .. (%.2f, %.2f, %.2f) [%.1fm x %.1fm x %.1fm], street_y=%.2fm\n",
                hdr.aabb_min[0], hdr.aabb_min[1], hdr.aabb_min[2],
                hdr.aabb_max[0], hdr.aabb_max[1], hdr.aabb_max[2], sx, sy, sz, ground_y);

    auto add_cam = [&](const char* name, float px, float py, float pz,
                       float tx, float ty, float tz, float fov) {
        if (cam_n >= SAGE_BISTRO_MAX_CAMERAS) return;
        SageBistroCameraDesc cd{};
        std::snprintf(cd.name, sizeof(cd.name), "%s", name);
        cd.position[0] = px; cd.position[1] = py; cd.position[2] = pz;
        cd.target[0] = tx; cd.target[1] = ty; cd.target[2] = tz;
        cd.up[0] = 0.0f; cd.up[1] = 1.0f; cd.up[2] = 0.0f;
        cd.fov_y_degrees = fov;
        hdr.cameras[cam_n++] = cd;
    };
    if (found_focal) {
        /* Exact unobstructed street-level & aerial presets framing Le Petit Coin, Vespa & Parisian boulevard */
        add_cam("Boulevard Cafe Curve", cx + 11.8f, ground_y + 2.40f, cz + 14.2f, cx - 2.0f, ground_y + 2.8f, cz - 4.0f, 52.0f);
        add_cam("Le Petit Coin Terrace", cx + 3.2f, ground_y + 1.80f, cz + 4.8f, cx - 3.5f, ground_y + 2.5f, cz - 3.0f, 54.0f);
        add_cam("Parisian Street Aerial", cx + 10.0f, ground_y + 23.0f, cz + 25.0f, cx - 5.0f, ground_y + 2.5f, cz - 14.0f, 50.0f);
    } else {
        add_cam("Cafe Corner",    cx - sx * 0.18f, ground_y + 1.9f, cz + sz * 0.12f, cx, ground_y + 2.2f, cz, 54.0f);
        add_cam("Main Boulevard", cx + sx * 0.18f, ground_y + 2.2f, cz - sz * 0.14f, cx, ground_y + 2.2f, cz, 52.0f);
        add_cam("Aerial Vista",   cx - sx * 0.30f, ground_y + std::max(12.0f, sy * 0.65f), cz + sz * 0.28f, cx, ground_y + 2.0f, cz, 50.0f);
    }
    hdr.camera_count = cam_n;

    /* Sort streetlamps closest to the Bistro hero focal area first, then cluster >= 4.5m apart. */
    std::sort(lamp_positions.begin(), lamp_positions.end(), [&](const aiVector3D& a, const aiVector3D& b) {
        float da = (a.x - cx) * (a.x - cx) + (a.z - cz) * (a.z - cz);
        float db = (b.x - cx) * (b.x - cx) + (b.z - cz) * (b.z - cz);
        return da < db;
    });
    std::vector<aiVector3D> chosen_lights;
    for (const aiVector3D& lp : lamp_positions) {
        bool too_close = false;
        for (const aiVector3D& ex : chosen_lights) {
            if ((lp - ex).SquareLength() < 20.25f) { /* >= 4.5m spacing */
                too_close = true;
                break;
            }
        }
        if (!too_close) {
            chosen_lights.push_back(lp);
            if (chosen_lights.size() >= SAGE_BISTRO_MAX_LIGHTS) break;
        }
    }
    for (size_t i = 0; i < chosen_lights.size(); ++i) {
        SageBistroLightDesc ld{};
        ld.position[0] = chosen_lights[i].x;
        ld.position[1] = chosen_lights[i].y;
        ld.position[2] = chosen_lights[i].z;
        ld.radius = 12.0f;
        ld.color[0] = 1.00f;
        ld.color[1] = 0.76f;
        ld.color[2] = 0.44f;
        ld.intensity = 11.0f;
        hdr.lights[i] = ld;
    }
    hdr.light_count = static_cast<uint32_t>(chosen_lights.size());

    /* Compress all decoded RGBA8 textures with LZ4-HC. */
    std::vector<SageBistroTextureEntry> tex_entries(texlib.images.size());
    std::vector<std::vector<uint8_t>> tex_blobs(texlib.images.size());
    size_t total_tex_raw = 0u, total_tex_comp = 0u;
    for (size_t i = 0; i < texlib.images.size(); ++i) {
        const DecodedImage& img = texlib.images[i];
        tex_entries[i].width = img.width;
        tex_entries[i].height = img.height;
        tex_entries[i].flags = texlib.flags[i];
        tex_entries[i].uncompressed_size = static_cast<uint32_t>(img.rgba.size());
        tex_blobs[i] = lz4_compress_buf(img.rgba.data(), img.rgba.size());
        tex_entries[i].compressed_size = static_cast<uint32_t>(tex_blobs[i].size());
        total_tex_raw += img.rgba.size();
        total_tex_comp += tex_blobs[i].size();
    }

    hdr.texture_count = static_cast<uint32_t>(tex_entries.size());
    hdr.mesh_count = static_cast<uint32_t>(mesh_entries.size());

    /* Bake bundled HDR environment map (san_giuseppe_bridge_4k.hdr -> 512x256 RGBA16F LZ4) if present. */
    std::vector<uint8_t> env_blob;
    {
        fs::path hdr_path = input_path.parent_path() / "san_giuseppe_bridge_4k.hdr";
        if (!fs::exists(hdr_path)) {
            for (const auto& e : fs::directory_iterator(input_path.parent_path())) {
                if (e.is_regular_file() && to_lower(e.path().extension().string()) == ".hdr") {
                    hdr_path = e.path();
                    break;
                }
            }
        }
        std::vector<uint16_t> env_f16;
        if (fs::exists(hdr_path) && load_radiance_hdr_rgba16f(hdr_path, 512u, 256u, env_f16)) {
            hdr.env_width = 512u;
            hdr.env_height = 256u;
            hdr.env_uncompressed_size = static_cast<uint32_t>(env_f16.size() * sizeof(uint16_t));
            env_blob = lz4_compress_buf(env_f16.data(), hdr.env_uncompressed_size);
            hdr.env_compressed_size = static_cast<uint32_t>(env_blob.size());
            std::printf("[sage_bistro_bake] Baked HDR IBL '%s' -> 512x256 RGBA16F (%.1f KiB LZ4)\n",
                        hdr_path.filename().c_str(), static_cast<double>(env_blob.size()) / 1024.0);
        }
    }

    /* M15: Serialize physically tagged SAGEMTL1 table and compress with LZ4-HC. */
    std::vector<uint8_t> mat_blob_comp;
    if (!phys_materials.empty()) {
        uint8_t* raw_mtl = nullptr;
        size_t raw_mtl_sz = 0u;
        if (sage_material_serialize(phys_materials.data(),
                                    static_cast<uint32_t>(phys_materials.size()),
                                    nullptr, &raw_mtl, &raw_mtl_sz) == SAGE_OK && raw_mtl) {
            hdr.mat_count = static_cast<uint32_t>(phys_materials.size());
            hdr.mat_uncompressed_size = static_cast<uint32_t>(raw_mtl_sz);
            mat_blob_comp = lz4_compress_buf(raw_mtl, raw_mtl_sz);
            hdr.mat_compressed_size = static_cast<uint32_t>(mat_blob_comp.size());
            if (!materials_out_path.empty()) {
                if (materials_out_path.has_parent_path()) {
                    fs::create_directories(materials_out_path.parent_path());
                }
                std::ofstream mout(materials_out_path, std::ios::binary);
                if (mout) {
                    mout.write(reinterpret_cast<const char*>(raw_mtl),
                               static_cast<std::streamsize>(raw_mtl_sz));
                    std::printf("[sage_bistro_bake] Wrote standalone SAGEMTL1 '%s' (%u materials, %zu B)\n",
                                materials_out_path.c_str(), hdr.mat_count, raw_mtl_sz);
                }
            }
            sage_free(nullptr, raw_mtl);
        }
    }

    /* Compute data offsets and serialize binary SAGEBST1 (v3) file. */
    uint64_t cursor = sizeof(SageBistroHeader) +
                      static_cast<uint64_t>(tex_entries.size()) * sizeof(SageBistroTextureEntry) +
                      static_cast<uint64_t>(mesh_entries.size()) * sizeof(SageBistroMeshEntry);
    if (!env_blob.empty()) {
        hdr.env_data_offset = cursor;
        cursor += env_blob.size();
    }
    if (!mat_blob_comp.empty()) {
        hdr.mat_data_offset = cursor;
        cursor += mat_blob_comp.size();
    }
    for (size_t i = 0; i < tex_entries.size(); ++i) {
        tex_entries[i].data_offset = cursor;
        cursor += tex_blobs[i].size();
    }
    size_t total_geo_raw = 0u, total_geo_comp = 0u;
    for (size_t i = 0; i < mesh_entries.size(); ++i) {
        mesh_entries[i].vb_offset = cursor;
        cursor += mesh_vb_blobs[i].size();
        mesh_entries[i].ib_offset = cursor;
        cursor += mesh_ib_blobs[i].size();
        total_geo_raw += mesh_entries[i].vb_uncompressed_size + mesh_entries[i].ib_uncompressed_size;
        total_geo_comp += mesh_vb_blobs[i].size() + mesh_ib_blobs[i].size();
    }

    fs::create_directories(output_path.parent_path());
    std::ofstream out(output_path, std::ios::binary);
    if (!out) {
        std::fprintf(stderr, "Failed to open %s for writing\n", output_path.c_str());
        return 1;
    }
    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    if (!tex_entries.empty()) {
        out.write(reinterpret_cast<const char*>(tex_entries.data()),
                  static_cast<std::streamsize>(tex_entries.size() * sizeof(SageBistroTextureEntry)));
    }
    if (!mesh_entries.empty()) {
        out.write(reinterpret_cast<const char*>(mesh_entries.data()),
                  static_cast<std::streamsize>(mesh_entries.size() * sizeof(SageBistroMeshEntry)));
    }
    if (!env_blob.empty()) {
        out.write(reinterpret_cast<const char*>(env_blob.data()), static_cast<std::streamsize>(env_blob.size()));
    }
    if (!mat_blob_comp.empty()) {
        out.write(reinterpret_cast<const char*>(mat_blob_comp.data()), static_cast<std::streamsize>(mat_blob_comp.size()));
    }
    for (const auto& tb : tex_blobs) {
        out.write(reinterpret_cast<const char*>(tb.data()), static_cast<std::streamsize>(tb.size()));
    }
    for (size_t i = 0; i < mesh_entries.size(); ++i) {
        out.write(reinterpret_cast<const char*>(mesh_vb_blobs[i].data()),
                  static_cast<std::streamsize>(mesh_vb_blobs[i].size()));
        out.write(reinterpret_cast<const char*>(mesh_ib_blobs[i].data()),
                  static_cast<std::streamsize>(mesh_ib_blobs[i].size()));
    }
    out.close();

    std::printf("[sage_bistro_bake] Wrote %s (%.1f MiB)\n",
                output_path.c_str(), static_cast<double>(cursor) / (1024.0 * 1024.0));
    std::printf("  Meshes:    %u material buckets | %u verts | %u tris (%.1f MiB raw -> %.1f MiB LZ4)\n",
                hdr.mesh_count, hdr.total_vertices, hdr.total_triangles,
                static_cast<double>(total_geo_raw) / (1024.0 * 1024.0),
                static_cast<double>(total_geo_comp) / (1024.0 * 1024.0));
    std::printf("  Textures:  %u unique RGBA8 (<= %ux%u) | albedo=%u orm=%u normal=%u cutout=%u (%.1f MiB raw -> %.1f MiB LZ4)\n",
                hdr.texture_count, max_tex_dim, max_tex_dim,
                mapped_albedo_count, mapped_orm_count, mapped_normal_count, alpha_cutout_count,
                static_cast<double>(total_tex_raw) / (1024.0 * 1024.0),
                static_cast<double>(total_tex_comp) / (1024.0 * 1024.0));
    std::printf("  Lights:    %u extracted streetlamp point lights | %u cameras\n",
                hdr.light_count, hdr.camera_count);
    std::printf("  SAGEMTL1:  %u materials (%.1f KiB raw -> %.1f KiB LZ4) [glass=%u metal=%u fabric/sheen=%u foliage/thin=%u wax/sss=%u stone=%u wood=%u emissive=%u]\n",
                hdr.mat_count,
                static_cast<double>(hdr.mat_uncompressed_size) / 1024.0,
                static_cast<double>(hdr.mat_compressed_size) / 1024.0,
                tag_glass, tag_metal, tag_fabric, tag_foliage, tag_wax, tag_stone, tag_wood, tag_emissive);
    return 0;
}
