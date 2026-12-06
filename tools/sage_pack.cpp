/*
 * SAGE M3.5 Offline Asset Compiler, SAGEPAK2 Archive Builder & VRAM Budgeter.
 *
 * Host-only C++17 tool (never linked into runtime or KUMO targets):
 *   - Compiles GLSL 450 -> SPIR-V via glslc (--target-env=vulkan1.1 -O -DSAGE_FP16=1)
 *     and pairs GLSL 330 + ESSL 310 sources.
 *   - Decodes PNGs (stb_image) -> box-filtered mip chains split into resident
 *     mip-tail (w,h <= 64, virtual) + streamed high mips (physical, 4 KiB aligned),
 *     encoded to real ASTC 4x4 LDR (astc-encoder) + RDO BC7 (bc7enc_rdo) + RGBA8.
 *   - Optimizes glTF 2.0 meshes (cgltf + meshoptimizer): vcache/overdraw/vfetch,
 *     auto LOD0..LOD2 simplification, meshlet counts, and encoded physical buffers.
 *   - Packs multi-stream seekable QOA audio banks (SAGEAUD1) via miniaudio + qoa.h
 *     with peak envelopes and beat markers.
 *   - Compiles typed INI configs into self-describing IFF binary schemas (SAGEBIN1).
 *   - Writes SAGEPAK2 archives (sorted XXH64 Hot TOC, 64 KiB LZ4-HC / Zstd chunks,
 *     4 KiB physical alignment, zero-copy nested sub-packs, hash-guarded patches,
 *     cold debug string trailer) and audits VRAM mip budgets (--budget).
 */
#include "sage/sage_asset.h"
#include "sage/sage_bistro_format.h"
#include "sage/sage_ecs.h"
#include "sage/sage_phys.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define XXH_INLINE_ALL
#include "xxhash.h"

#include "lz4.h"
#include "lz4hc.h"
#include "zstd.h"
#include "meshoptimizer.h"

#define QOA_NO_STDIO
#include "qoa.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_FAILURE_STRINGS
#include "stb_image.h"

#define CGLTF_IMPLEMENTATION
#include "cgltf.h"

#include "miniaudio.h"
#include "astcenc.h"
#include "bc7enc.h"

extern "C" uint32_t sage_crc32(const void* data, size_t size) {
    const uint8_t* p = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFu;
    if (!p && size > 0u) return 0u;
    for (size_t i = 0u; i < size; ++i) {
        crc ^= (uint32_t)p[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

namespace {

/* Host-side helpers (sage_pack avoids linking sage_asset so sage_zstd and
 * sage_zstd_dec never collide in one binary). */
static uint64_t pack_xxh64(const void* data, size_t size) {
    return (uint64_t)XXH64(data ? data : "", size, 0u);
}

static uint64_t pack_xxh64_str(const std::string& s) {
    return pack_xxh64(s.data(), s.size());
}

static uint32_t pack_xxh32(const void* data, size_t size) {
    return (uint32_t)XXH32(data ? data : "", size, 0u);
}

static bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    if (sz < 0) { std::fclose(f); return false; }
    std::fseek(f, 0, SEEK_SET);
    out.resize((size_t)sz);
    if (sz > 0 && std::fread(out.data(), 1, (size_t)sz, f) != (size_t)sz) {
        std::fclose(f);
        return false;
    }
    std::fclose(f);
    return true;
}

static void append_bytes(std::vector<uint8_t>& dst, const void* src, size_t n) {
    if (n == 0u) return;
    size_t old = dst.size();
    dst.resize(old + n);
    std::memcpy(dst.data() + old, src, n);
}

static void pad_align(std::vector<uint8_t>& buf, size_t align) {
    size_t rem = buf.size() % align;
    if (rem != 0u) buf.resize(buf.size() + (align - rem), 0u);
}

static std::string normalize_vpath(const std::string& in) {
    size_t pos = 0u;
    while (pos < in.size() && (in[pos] == '/' || (in[pos] == '.' && pos + 1u < in.size() && in[pos + 1u] == '/'))) {
        pos += (in[pos] == '/') ? 1u : 2u;
    }
    return in.substr(pos);
}

/* =========================================================================
 * 1. Shader compiler (glslc SPIR-V + GLSL 330 + ESSL 310)
 * =========================================================================*/
static bool pack_shader(const char* stage_str,
                        const std::string& glsl450_path,
                        const std::string& glsl330_path,
                        const std::string& essl310_path,
                        std::vector<uint8_t>& out_virt) {
    uint32_t stage = SAGE_GPU_STAGE_FRAGMENT;
    const char* glslc_stage = "frag";
    const char* target_env = "--target-env=vulkan1.1";
    if (std::strcmp(stage_str, "vert") == 0) {
        stage = SAGE_GPU_STAGE_VERTEX; glslc_stage = "vert";
    } else if (std::strcmp(stage_str, "frag") == 0) {
        stage = SAGE_GPU_STAGE_FRAGMENT; glslc_stage = "frag";
    } else if (std::strcmp(stage_str, "comp") == 0) {
        stage = SAGE_GPU_STAGE_COMPUTE; glslc_stage = "comp";
    } else if (std::strcmp(stage_str, "comp_rq") == 0) {
        stage = SAGE_GPU_STAGE_COMPUTE; glslc_stage = "comp";
        target_env = "--target-env=vulkan1.2 --target-spv=spv1.4";
    } else {
        std::fprintf(stderr, "sage_pack: unknown shader stage '%s'\n", stage_str);
        return false;
    }

    std::string spv_tmp = "/tmp/sage_pack_shader_" +
                          std::to_string((unsigned long long)pack_xxh64_str(glsl450_path)) + ".spv";
    std::string cmd = std::string("glslc ") + target_env + " -O -DSAGE_FP16=1 -fshader-stage=" +
                      std::string(glslc_stage) + " \"" + glsl450_path + "\" -o \"" + spv_tmp + "\"";
    if (std::system(cmd.c_str()) != 0) {
        std::fprintf(stderr, "sage_pack: glslc failed for %s\n", glsl450_path.c_str());
        return false;
    }

    std::vector<uint8_t> spv, g330, e310;
    if (!read_file_bytes(spv_tmp, spv)) return false;
    std::remove(spv_tmp.c_str());
    if (spv.empty() || (spv.size() % 4u) != 0u) return false;

    if (!glsl330_path.empty() && glsl330_path != "-") {
        if (!read_file_bytes(glsl330_path, g330)) return false;
        g330.push_back(0u);
    }
    if (!essl310_path.empty() && essl310_path != "-") {
        if (!read_file_bytes(essl310_path, e310)) return false;
        e310.push_back(0u);
    }

    SageShaderAssetHeader hdr = {};
    hdr.stage = stage;
    hdr.flags = 1u;
    hdr.spirv_bytes = (uint32_t)spv.size();
    hdr.glsl330_bytes = (uint32_t)g330.size();
    hdr.essl310_bytes = (uint32_t)e310.size();

    out_virt.clear();
    append_bytes(out_virt, &hdr, sizeof(hdr));
    append_bytes(out_virt, spv.data(), spv.size());
    append_bytes(out_virt, g330.data(), g330.size());
    append_bytes(out_virt, e310.data(), e310.size());
    return true;
}

/* =========================================================================
 * 2. Texture compiler (SAGETEX1: mip-tail virtual + physical high mips,
 *    real ASTC 4x4 via astc-encoder + BC7 via bc7enc_rdo + RGBA8)
 * =========================================================================*/
static bool encode_astc_4x4(const uint8_t* rgba, uint32_t w, uint32_t h,
                            std::vector<uint8_t>& out) {
    astcenc_config cfg;
    if (astcenc_config_init(ASTCENC_PRF_LDR, 4u, 4u, 1u, ASTCENC_PRE_FAST, 0u, &cfg) != ASTCENC_SUCCESS) {
        return false;
    }
    astcenc_context* ctx = nullptr;
    if (astcenc_context_alloc(&cfg, 1u, &ctx, nullptr) != ASTCENC_SUCCESS || !ctx) {
        return false;
    }
    uint32_t bx = (w + 3u) / 4u;
    uint32_t by = (h + 3u) / 4u;
    out.resize((size_t)bx * (size_t)by * 16u);

    std::vector<uint8_t> rgba_copy(rgba, rgba + (size_t)w * (size_t)h * 4u);
    void* slice = rgba_copy.data();
    astcenc_image img = {};
    img.dim_x = w;
    img.dim_y = h;
    img.dim_z = 1u;
    img.data_type = ASTCENC_TYPE_U8;
    img.data = &slice;

    const astcenc_swizzle swz = { ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A };
    astcenc_error err = astcenc_compress_image(ctx, &img, &swz, out.data(), out.size(), 0u);
    astcenc_context_free(ctx);
    return err == ASTCENC_SUCCESS;
}

static bool g_bc7_inited = false;
static void encode_bc7_rgba(const uint8_t* rgba, uint32_t w, uint32_t h,
                            std::vector<uint8_t>& out) {
    if (!g_bc7_inited) {
        bc7enc_compress_block_init();
        g_bc7_inited = true;
    }
    bc7enc_compress_block_params params;
    bc7enc_compress_block_params_init(&params);
    params.m_max_partitions = 16u;
    params.m_uber_level = 0u; /* Fast high-quality mode for offline pack builds */

    uint32_t bx = (w + 3u) / 4u;
    uint32_t by = (h + 3u) / 4u;
    out.resize((size_t)bx * (size_t)by * 16u);

    for (uint32_t ty = 0u; ty < by; ++ty) {
        for (uint32_t tx = 0u; tx < bx; ++tx) {
            uint8_t block_px[64];
            for (uint32_t dy = 0u; dy < 4u; ++dy) {
                uint32_t py = std::min(ty * 4u + dy, h - 1u);
                for (uint32_t dx = 0u; dx < 4u; ++dx) {
                    uint32_t px = std::min(tx * 4u + dx, w - 1u);
                    const uint8_t* p = rgba + ((size_t)py * w + px) * 4u;
                    uint8_t* dst = block_px + (dy * 4u + dx) * 4u;
                    dst[0] = p[0]; dst[1] = p[1]; dst[2] = p[2]; dst[3] = p[3];
                }
            }
            bc7enc_compress_block(out.data() + ((size_t)ty * bx + tx) * 16u, block_px, &params);
        }
    }
}

static void downsample_box(const uint8_t* src, uint32_t sw, uint32_t sh,
                           std::vector<uint8_t>& dst, uint32_t& dw, uint32_t& dh) {
    dw = sw > 1u ? (sw >> 1) : 1u;
    dh = sh > 1u ? (sh >> 1) : 1u;
    dst.resize((size_t)dw * (size_t)dh * 4u);
    for (uint32_t y = 0u; y < dh; ++y) {
        uint32_t sy0 = (y * 2u < sh) ? (y * 2u) : (sh - 1u);
        uint32_t sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : sy0;
        for (uint32_t x = 0u; x < dw; ++x) {
            uint32_t sx0 = (x * 2u < sw) ? (x * 2u) : (sw - 1u);
            uint32_t sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : sx0;
            const uint8_t* p00 = src + ((size_t)sy0 * sw + sx0) * 4u;
            const uint8_t* p10 = src + ((size_t)sy0 * sw + sx1) * 4u;
            const uint8_t* p01 = src + ((size_t)sy1 * sw + sx0) * 4u;
            const uint8_t* p11 = src + ((size_t)sy1 * sw + sx1) * 4u;
            uint8_t* o = dst.data() + ((size_t)y * dw + x) * 4u;
            for (int c = 0; c < 4; ++c) {
                o[c] = (uint8_t)(((uint32_t)p00[c] + p10[c] + p01[c] + p11[c] + 2u) >> 2);
            }
        }
    }
}

static bool pack_texture_v2(const std::string& png_path,
                            std::vector<uint8_t>& out_virt,
                            std::vector<uint8_t>& out_phys) {
    int iw = 0, ih = 0, ic = 0;
    stbi_uc* pixels = stbi_load(png_path.c_str(), &iw, &ih, &ic, 4);
    if (!pixels || iw <= 0 || ih <= 0) {
        std::fprintf(stderr, "sage_pack: failed to load PNG '%s'\n", png_path.c_str());
        return false;
    }

    struct MipLevel {
        uint32_t w, h;
        std::vector<uint8_t> rgba;
        std::vector<uint8_t> astc;
        std::vector<uint8_t> bc7;
    };
    std::vector<MipLevel> levels;
    {
        MipLevel m0;
        m0.w = (uint32_t)iw;
        m0.h = (uint32_t)ih;
        m0.rgba.assign(pixels, pixels + (size_t)iw * (size_t)ih * 4u);
        levels.push_back(std::move(m0));
    }
    stbi_image_free(pixels);

    while ((levels.back().w > 1u || levels.back().h > 1u) && levels.size() < SAGE_ASSET_MAX_MIPS) {
        MipLevel next;
        downsample_box(levels.back().rgba.data(), levels.back().w, levels.back().h,
                       next.rgba, next.w, next.h);
        levels.push_back(std::move(next));
    }

    /* Split point: mips with max(w, h) <= 64 live in the resident virtual tail;
     * larger mips live in the 4 KiB-aligned physical page so they can stream/evict. */
    uint32_t tail_first = (uint32_t)levels.size() - 1u;
    for (uint32_t i = 0u; i < (uint32_t)levels.size(); ++i) {
        if (levels[i].w <= 64u && levels[i].h <= 64u) {
            tail_first = i;
            break;
        }
    }

    for (auto& lv : levels) {
        if (!encode_astc_4x4(lv.rgba.data(), lv.w, lv.h, lv.astc)) {
            std::fprintf(stderr, "sage_pack: astcenc failed on %s (%ux%u)\n",
                         png_path.c_str(), lv.w, lv.h);
            return false;
        }
        encode_bc7_rgba(lv.rgba.data(), lv.w, lv.h, lv.bc7);
    }

    SageTexture2Header hdr = {};
    std::memcpy(hdr.magic, SAGE_TEX2_MAGIC, 8u);
    hdr.width = levels[0].w;
    hdr.height = levels[0].h;
    hdr.mip_count = (uint32_t)levels.size();
    hdr.tail_first_mip = tail_first;
    hdr.rgba_format = SAGE_GPU_FORMAT_RGBA8_UNORM;
    hdr.astc_format = SAGE_GPU_FORMAT_ASTC_4x4_UNORM;
    hdr.bcn_format = SAGE_GPU_FORMAT_BC7_UNORM;
    hdr.flags = 1u;

    std::vector<SageTexture2Mip> mip_table(levels.size());
    out_virt.clear();
    out_phys.clear();
    out_virt.resize(sizeof(hdr) + levels.size() * sizeof(SageTexture2Mip), 0u);

    for (uint32_t i = 0u; i < (uint32_t)levels.size(); ++i) {
        const auto& lv = levels[i];
        bool in_phys = (i < tail_first);
        std::vector<uint8_t>& target = in_phys ? out_phys : out_virt;

        SageTexture2Mip m = {};
        m.width = lv.w;
        m.height = lv.h;
        m.in_physical = in_phys ? 1u : 0u;

        pad_align(target, 16u);
        m.rgba_offset = (uint32_t)target.size();
        m.rgba_size = (uint32_t)lv.rgba.size();
        append_bytes(target, lv.rgba.data(), lv.rgba.size());

        pad_align(target, 16u);
        m.astc_offset = (uint32_t)target.size();
        m.astc_size = (uint32_t)lv.astc.size();
        append_bytes(target, lv.astc.data(), lv.astc.size());

        pad_align(target, 16u);
        m.bcn_offset = (uint32_t)target.size();
        m.bcn_size = (uint32_t)lv.bc7.size();
        append_bytes(target, lv.bc7.data(), lv.bc7.size());

        mip_table[i] = m;
    }

    std::memcpy(out_virt.data(), &hdr, sizeof(hdr));
    std::memcpy(out_virt.data() + sizeof(hdr), mip_table.data(),
                mip_table.size() * sizeof(SageTexture2Mip));
    return true;
}

/* =========================================================================
 * 3. Mesh compiler (cgltf + meshoptimizer -> SAGEMSH2 with LODs & meshlets)
 * =========================================================================*/
static bool pack_mesh_v2(const std::string& gltf_path,
                         std::vector<uint8_t>& out_virt,
                         std::vector<uint8_t>& out_phys) {
    cgltf_options opts = {};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&opts, gltf_path.c_str(), &data) != cgltf_result_success || !data) {
        std::fprintf(stderr, "sage_pack: cgltf_parse_file failed for '%s'\n", gltf_path.c_str());
        return false;
    }
    if (cgltf_load_buffers(&opts, data, gltf_path.c_str()) != cgltf_result_success) {
        cgltf_free(data);
        return false;
    }

    std::vector<SageMeshVertex> raw_verts;
    std::vector<uint32_t> raw_indices;
    SageMesh2Header hdr = {};
    std::memcpy(hdr.magic, SAGE_MSH2_MAGIC, 8u);
    hdr.vertex_stride = sizeof(SageMeshVertex);
    hdr.base_color_rgba[0] = 1.0f; hdr.base_color_rgba[1] = 1.0f;
    hdr.base_color_rgba[2] = 1.0f; hdr.base_color_rgba[3] = 1.0f;
    hdr.roughness = 0.5f;
    bool have_aabb = false;

    for (cgltf_size m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh& mesh = data->meshes[m];
        for (cgltf_size p = 0; p < mesh.primitives_count; ++p) {
            const cgltf_primitive& prim = mesh.primitives[p];
            if (prim.type != cgltf_primitive_type_triangles) continue;
            const cgltf_accessor* pos_acc = nullptr;
            const cgltf_accessor* norm_acc = nullptr;
            const cgltf_accessor* uv_acc = nullptr;
            for (cgltf_size a = 0; a < prim.attributes_count; ++a) {
                if (prim.attributes[a].type == cgltf_attribute_type_position) pos_acc = prim.attributes[a].data;
                else if (prim.attributes[a].type == cgltf_attribute_type_normal) norm_acc = prim.attributes[a].data;
                else if (prim.attributes[a].type == cgltf_attribute_type_texcoord && prim.attributes[a].index == 0)
                    uv_acc = prim.attributes[a].data;
            }
            if (!pos_acc) continue;
            if (prim.material && prim.material->has_pbr_metallic_roughness) {
                const auto& pbr = prim.material->pbr_metallic_roughness;
                for (int k = 0; k < 4; ++k) hdr.base_color_rgba[k] = pbr.base_color_factor[k];
                hdr.metallic = pbr.metallic_factor;
                hdr.roughness = pbr.roughness_factor;
            }
            uint32_t base_v = (uint32_t)raw_verts.size();
            for (cgltf_size i = 0; i < pos_acc->count; ++i) {
                SageMeshVertex v = {};
                cgltf_accessor_read_float(pos_acc, i, v.position, 3);
                if (norm_acc && i < norm_acc->count) cgltf_accessor_read_float(norm_acc, i, v.normal, 3);
                else v.normal[2] = 1.0f;
                if (uv_acc && i < uv_acc->count) cgltf_accessor_read_float(uv_acc, i, v.uv, 2);
                if (!have_aabb) {
                    for (int k = 0; k < 3; ++k) hdr.aabb_min[k] = hdr.aabb_max[k] = v.position[k];
                    have_aabb = true;
                } else {
                    for (int k = 0; k < 3; ++k) {
                        if (v.position[k] < hdr.aabb_min[k]) hdr.aabb_min[k] = v.position[k];
                        if (v.position[k] > hdr.aabb_max[k]) hdr.aabb_max[k] = v.position[k];
                    }
                }
                raw_verts.push_back(v);
            }
            if (prim.indices) {
                for (cgltf_size i = 0; i < prim.indices->count; ++i) {
                    raw_indices.push_back(base_v + (uint32_t)cgltf_accessor_read_index(prim.indices, i));
                }
            } else {
                for (cgltf_size i = 0; i < pos_acc->count; ++i) {
                    raw_indices.push_back(base_v + (uint32_t)i);
                }
            }
        }
    }
    cgltf_free(data);
    if (raw_verts.empty() || raw_indices.empty()) return false;

    /* Optimize base LOD0 with meshoptimizer. */
    std::vector<uint32_t> remap(raw_verts.size());
    size_t unique_v = meshopt_generateVertexRemap(
        remap.data(), raw_indices.data(), raw_indices.size(),
        raw_verts.data(), raw_verts.size(), sizeof(SageMeshVertex));

    std::vector<SageMeshVertex> opt_verts(unique_v);
    std::vector<uint32_t> opt_indices(raw_indices.size());
    meshopt_remapVertexBuffer(opt_verts.data(), raw_verts.data(), raw_verts.size(),
                              sizeof(SageMeshVertex), remap.data());
    meshopt_remapIndexBuffer(opt_indices.data(), raw_indices.data(), raw_indices.size(),
                             remap.data());
    meshopt_optimizeVertexCache(opt_indices.data(), opt_indices.data(), opt_indices.size(), unique_v);
    meshopt_optimizeOverdraw(opt_indices.data(), opt_indices.data(), opt_indices.size(),
                             &opt_verts[0].position[0], unique_v, sizeof(SageMeshVertex), 1.05f);
    meshopt_optimizeVertexFetch(opt_verts.data(), opt_indices.data(), opt_indices.size(),
                                opt_verts.data(), unique_v, sizeof(SageMeshVertex));

    /* Build LOD0 + simplified LOD1 (if mesh has enough triangles). */
    out_virt.clear();
    out_phys.clear();
    const float lod_ratios[2] = { 1.0f, 0.5f };
    uint32_t lod_count = 0u;

    for (uint32_t li = 0u; li < 2u; ++li) {
        std::vector<uint32_t> lod_idx = opt_indices;
        std::vector<SageMeshVertex> lod_vtx = opt_verts;
        float err = 0.0f;

        if (li > 0u) {
            size_t target = (size_t)(opt_indices.size() * lod_ratios[li]);
            target = (target / 3u) * 3u;
            if (target < 12u) break;
            std::vector<uint32_t> simp(opt_indices.size());
            size_t got = meshopt_simplify(simp.data(), opt_indices.data(), opt_indices.size(),
                                          &opt_verts[0].position[0], opt_verts.size(),
                                          sizeof(SageMeshVertex), target, 0.05f, 0u, &err);
            if (got == 0u || got == opt_indices.size()) break;
            simp.resize(got);
            std::vector<uint32_t> lremap(opt_verts.size());
            size_t lv = meshopt_generateVertexRemap(lremap.data(), simp.data(), simp.size(),
                                                    opt_verts.data(), opt_verts.size(),
                                                    sizeof(SageMeshVertex));
            lod_vtx.resize(lv);
            lod_idx.resize(simp.size());
            meshopt_remapVertexBuffer(lod_vtx.data(), opt_verts.data(), opt_verts.size(),
                                      sizeof(SageMeshVertex), lremap.data());
            meshopt_remapIndexBuffer(lod_idx.data(), simp.data(), simp.size(), lremap.data());
            meshopt_optimizeVertexCache(lod_idx.data(), lod_idx.data(), lod_idx.size(), lv);
            meshopt_optimizeVertexFetch(lod_vtx.data(), lod_idx.data(), lod_idx.size(),
                                        lod_vtx.data(), lv, sizeof(SageMeshVertex));
        }

        /* Compute meshlet cluster count (max 64 verts / 124 tris per meshlet). */
        size_t max_meshlets = meshopt_buildMeshletsBound(lod_idx.size(), 64u, 124u);
        std::vector<meshopt_Meshlet> meshlets(max_meshlets);
        std::vector<unsigned int> m_verts(max_meshlets * 64u);
        std::vector<unsigned char> m_tris(max_meshlets * 124u * 3u);
        size_t mcount = meshopt_buildMeshlets(meshlets.data(), m_verts.data(), m_tris.data(),
                                              lod_idx.data(), lod_idx.size(),
                                              &lod_vtx[0].position[0], lod_vtx.size(),
                                              sizeof(SageMeshVertex), 64u, 124u, 0.0f);

        /* Encode physical vertex & index buffers via meshoptimizer codec. */
        std::vector<uint8_t> vb_enc(meshopt_encodeVertexBufferBound(lod_vtx.size(), sizeof(SageMeshVertex)));
        size_t vb_sz = meshopt_encodeVertexBuffer(vb_enc.data(), vb_enc.size(),
                                                  lod_vtx.data(), lod_vtx.size(), sizeof(SageMeshVertex));
        std::vector<uint8_t> ib_enc(meshopt_encodeIndexBufferBound(lod_idx.size(), lod_vtx.size()));
        size_t ib_sz = meshopt_encodeIndexBuffer(ib_enc.data(), ib_enc.size(),
                                                 lod_idx.data(), lod_idx.size());
        if (vb_sz == 0u || ib_sz == 0u) return false;

        SageMesh2Lod linfo = {};
        linfo.vertex_count = (uint32_t)lod_vtx.size();
        linfo.index_count = (uint32_t)lod_idx.size();
        linfo.meshlet_count = (uint32_t)mcount;
        linfo.error_metric = err;

        pad_align(out_phys, 16u);
        linfo.vb_offset = (uint32_t)out_phys.size();
        linfo.vb_comp_size = (uint32_t)vb_sz;
        append_bytes(out_phys, vb_enc.data(), vb_sz);

        pad_align(out_phys, 16u);
        linfo.ib_offset = (uint32_t)out_phys.size();
        linfo.ib_comp_size = (uint32_t)ib_sz;
        append_bytes(out_phys, ib_enc.data(), ib_sz);

        hdr.lods[lod_count++] = linfo;
    }

    hdr.lod_count = lod_count;
    append_bytes(out_virt, &hdr, sizeof(hdr));
    return lod_count > 0u;
}

/* =========================================================================
 * 3b. Offline Jolt Physics Collider Baker (SAGEPHY1 -> SAGEPAK2)
 * =========================================================================*/
static bool collider_name_contains_ci(const char* hay, const char* needle) {
    size_t nlen = std::strlen(needle);
    if (nlen == 0u) return true;
    for (size_t i = 0u; hay[i] != '\0'; ++i) {
        size_t j = 0u;
        while (j < nlen && hay[i + j] != '\0') {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            ++j;
        }
        if (j == nlen) return true;
    }
    return false;
}

static bool is_non_solid_bistro_mesh(const char* name) {
    return collider_name_contains_ci(name, "foliage") ||
           collider_name_contains_ci(name, "leaves") ||
           collider_name_contains_ci(name, "flower") ||
           collider_name_contains_ci(name, "ivy") ||
           collider_name_contains_ci(name, "stringlight") ||
           collider_name_contains_ci(name, "emissive") ||
           collider_name_contains_ci(name, "bulb") ||
           collider_name_contains_ci(name, "chains") ||
           collider_name_contains_ci(name, "curtain") ||
           collider_name_contains_ci(name, "cutlery") ||
           collider_name_contains_ci(name, "ashtray");
}

static bool load_gltf_collider_geom(const std::string& gltf_path,
                                    std::vector<float>& out_xyz,
                                    std::vector<uint32_t>& out_indices) {
    cgltf_options opts = {};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&opts, gltf_path.c_str(), &data) != cgltf_result_success) {
        std::fprintf(stderr, "sage_pack: failed to parse glTF '%s' for collider\n", gltf_path.c_str());
        return false;
    }
    if (cgltf_load_buffers(&opts, data, gltf_path.c_str()) != cgltf_result_success) {
        cgltf_free(data);
        return false;
    }

    out_xyz.clear();
    out_indices.clear();
    for (cgltf_size m = 0; m < data->meshes_count; ++m) {
        const cgltf_mesh& mesh = data->meshes[m];
        for (cgltf_size p = 0; p < mesh.primitives_count; ++p) {
            const cgltf_primitive& prim = mesh.primitives[p];
            if (prim.type != cgltf_primitive_type_triangles) continue;
            const cgltf_accessor* pos_acc = nullptr;
            for (cgltf_size a = 0; a < prim.attributes_count; ++a) {
                if (prim.attributes[a].type == cgltf_attribute_type_position) {
                    pos_acc = prim.attributes[a].data;
                    break;
                }
            }
            if (!pos_acc) continue;
            uint32_t base_v = (uint32_t)(out_xyz.size() / 3u);
            for (cgltf_size i = 0; i < pos_acc->count; ++i) {
                float pos[3] = { 0.0f, 0.0f, 0.0f };
                cgltf_accessor_read_float(pos_acc, i, pos, 3);
                out_xyz.push_back(pos[0]);
                out_xyz.push_back(pos[1]);
                out_xyz.push_back(pos[2]);
            }
            if (prim.indices) {
                for (cgltf_size i = 0; i + 2 < prim.indices->count; i += 3) {
                    uint32_t i0 = (uint32_t)cgltf_accessor_read_index(prim.indices, i + 0);
                    uint32_t i1 = (uint32_t)cgltf_accessor_read_index(prim.indices, i + 1);
                    uint32_t i2 = (uint32_t)cgltf_accessor_read_index(prim.indices, i + 2);
                    if (i0 == i1 || i1 == i2 || i2 == i0) continue;
                    out_indices.push_back(base_v + i0);
                    out_indices.push_back(base_v + i1);
                    out_indices.push_back(base_v + i2);
                }
            } else {
                for (cgltf_size i = 0; i + 2 < pos_acc->count; i += 3) {
                    out_indices.push_back(base_v + (uint32_t)i + 0u);
                    out_indices.push_back(base_v + (uint32_t)i + 1u);
                    out_indices.push_back(base_v + (uint32_t)i + 2u);
                }
            }
        }
    }
    cgltf_free(data);
    return !out_xyz.empty() && out_indices.size() >= 3u;
}

static bool load_sagebistro_collider_geom(const std::string& bistro_path,
                                          std::vector<float>& out_xyz,
                                          std::vector<uint32_t>& out_indices) {
    std::vector<uint8_t> file;
    if (!read_file_bytes(bistro_path, file) || file.size() < sizeof(SageBistroHeader)) {
        std::fprintf(stderr, "sage_pack: failed to read '%s'\n", bistro_path.c_str());
        return false;
    }
    SageBistroHeader hdr = {};
    std::memcpy(&hdr, file.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, SAGE_BISTRO_MAGIC, 8u) != 0 || hdr.version != SAGE_BISTRO_VERSION) {
        std::fprintf(stderr, "sage_pack: unsupported SAGEBST1 version in '%s'\n", bistro_path.c_str());
        return false;
    }
    size_t tex_off = sizeof(SageBistroHeader);
    size_t mesh_off = tex_off + (size_t)hdr.texture_count * sizeof(SageBistroTextureEntry);
    size_t table_end = mesh_off + (size_t)hdr.mesh_count * sizeof(SageBistroMeshEntry);
    if (table_end > file.size()) return false;

    const SageBistroMeshEntry* meshes =
        reinterpret_cast<const SageBistroMeshEntry*>(file.data() + mesh_off);

    out_xyz.clear();
    out_indices.clear();
    std::vector<uint8_t> vb_buf;
    std::vector<uint8_t> ib_buf;
    uint32_t included_meshes = 0u;

    for (uint32_t i = 0u; i < hdr.mesh_count; ++i) {
        const SageBistroMeshEntry& me = meshes[i];
        if (me.vertex_count < 3u || me.index_count < 3u) continue;
        if (me.aabb_min[1] >= 5.5f || is_non_solid_bistro_mesh(me.name)) continue;
        if (me.vb_offset + me.vb_compressed_size > file.size() ||
            me.ib_offset + me.ib_compressed_size > file.size()) continue;

        vb_buf.resize(me.vb_uncompressed_size);
        ib_buf.resize(me.ib_uncompressed_size);
        int got_vb = LZ4_decompress_safe((const char*)(file.data() + me.vb_offset),
                                         (char*)vb_buf.data(),
                                         (int)me.vb_compressed_size,
                                         (int)me.vb_uncompressed_size);
        int got_ib = LZ4_decompress_safe((const char*)(file.data() + me.ib_offset),
                                         (char*)ib_buf.data(),
                                         (int)me.ib_compressed_size,
                                         (int)me.ib_uncompressed_size);
        if (got_vb != (int)me.vb_uncompressed_size || got_ib != (int)me.ib_uncompressed_size) {
            continue;
        }
        const SageMeshVertex* verts = reinterpret_cast<const SageMeshVertex*>(vb_buf.data());
        const uint32_t* indices = reinterpret_cast<const uint32_t*>(ib_buf.data());

        uint32_t base_v = (uint32_t)(out_xyz.size() / 3u);
        out_xyz.reserve(out_xyz.size() + (size_t)me.vertex_count * 3u);
        for (uint32_t v = 0u; v < me.vertex_count; ++v) {
            out_xyz.push_back(verts[v].position[0]);
            out_xyz.push_back(verts[v].position[1]);
            out_xyz.push_back(verts[v].position[2]);
        }
        out_indices.reserve(out_indices.size() + me.index_count);
        for (uint32_t k = 0u; k + 2u < me.index_count; k += 3u) {
            uint32_t i0 = indices[k + 0u];
            uint32_t i1 = indices[k + 1u];
            uint32_t i2 = indices[k + 2u];
            if (i0 >= me.vertex_count || i1 >= me.vertex_count || i2 >= me.vertex_count) continue;
            if (i0 == i1 || i1 == i2 || i2 == i0) continue;
            out_indices.push_back(base_v + i0);
            out_indices.push_back(base_v + i1);
            out_indices.push_back(base_v + i2);
        }
        included_meshes++;
    }

    std::printf("sage_pack [collider]: merged %u/%u solid meshes from '%s' (%zu verts, %zu tris)\n",
                included_meshes, hdr.mesh_count, bistro_path.c_str(),
                out_xyz.size() / 3u, out_indices.size() / 3u);
    return !out_xyz.empty() && out_indices.size() >= 3u;
}

static bool load_collider_input(const std::string& input_path,
                                std::vector<float>& out_xyz,
                                std::vector<uint32_t>& out_indices) {
    bool is_bistro = false;
    FILE* f = std::fopen(input_path.c_str(), "rb");
    if (f) {
        char magic[8] = {};
        if (std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, SAGE_BISTRO_MAGIC, 8) == 0) {
            is_bistro = true;
        }
        std::fclose(f);
    }
    if (is_bistro) {
        return load_sagebistro_collider_geom(input_path, out_xyz, out_indices);
    }
    return load_gltf_collider_geom(input_path, out_xyz, out_indices);
}

static bool pack_collider_mesh(const std::string& input_path, std::vector<uint8_t>& out_virt) {
    std::vector<float> xyz;
    std::vector<uint32_t> indices;
    if (!load_collider_input(input_path, xyz, indices)) return false;

    uint8_t* blob = nullptr;
    size_t blob_size = 0u;
    SageResult res = sage_phys_bake_triangle_mesh(
        xyz.data(), (uint32_t)(xyz.size() / 3u),
        indices.data(), (uint32_t)indices.size(),
        &blob, &blob_size);
    if (res != SAGE_OK || !blob || blob_size == 0u) {
        std::fprintf(stderr, "sage_pack: sage_phys_bake_triangle_mesh failed (%d) for '%s'\n",
                     (int)res, input_path.c_str());
        sage_phys_blob_free(blob);
        return false;
    }
    out_virt.assign(blob, blob + blob_size);
    sage_phys_blob_free(blob);
    std::printf("sage_pack [SAGEPHY1 mesh]: baked '%s' -> %zu B Jolt BVH (%zu verts, %zu tris)\n",
                input_path.c_str(), blob_size, xyz.size() / 3u, indices.size() / 3u);
    return true;
}

static bool pack_collider_hull(const std::string& input_path, std::vector<uint8_t>& out_virt) {
    std::vector<float> xyz;
    std::vector<uint32_t> indices;
    if (!load_collider_input(input_path, xyz, indices)) return false;

    uint8_t* blob = nullptr;
    size_t blob_size = 0u;
    SageResult res = sage_phys_bake_convex_hull(
        xyz.data(), (uint32_t)(xyz.size() / 3u), &blob, &blob_size);
    if (res != SAGE_OK || !blob || blob_size == 0u) {
        std::fprintf(stderr, "sage_pack: sage_phys_bake_convex_hull failed (%d) for '%s'\n",
                     (int)res, input_path.c_str());
        sage_phys_blob_free(blob);
        return false;
    }
    out_virt.assign(blob, blob + blob_size);
    sage_phys_blob_free(blob);
    std::printf("sage_pack [SAGEPHY1 hull]: baked '%s' -> %zu B Jolt ConvexHull (%zu pts)\n",
                input_path.c_str(), blob_size, xyz.size() / 3u);
    return true;
}

/* =========================================================================
 * 4. Multi-stream QOA Audio Bank compiler (SAGEAUD1)
 * =========================================================================*/
static bool pack_audio_bank(const std::vector<std::pair<std::string, std::string>>& items,
                            std::vector<uint8_t>& out_virt,
                            std::vector<uint8_t>& out_phys) {
    std::vector<SageAudioStreamEntry> streams;
    std::vector<uint16_t> peaks;
    std::vector<SageAudioMarker> markers;
    out_virt.clear();
    out_phys.clear();

    for (const auto& kv : items) {
        ma_decoder_config dcfg = ma_decoder_config_init(ma_format_s16, 0, 48000);
        ma_decoder dec;
        if (ma_decoder_init_file(kv.second.c_str(), &dcfg, &dec) != MA_SUCCESS) {
            std::fprintf(stderr, "sage_pack: failed to decode audio '%s'\n", kv.second.c_str());
            return false;
        }
        ma_uint64 total_frames = 0;
        ma_decoder_get_length_in_pcm_frames(&dec, &total_frames);
        uint32_t ch = dec.outputChannels ? dec.outputChannels : 1u;
        uint32_t sr = dec.outputSampleRate ? dec.outputSampleRate : 48000u;

        std::vector<int16_t> pcm;
        if (total_frames > 0) {
            pcm.resize((size_t)total_frames * ch);
            ma_uint64 got = 0;
            ma_decoder_read_pcm_frames(&dec, pcm.data(), total_frames, &got);
            pcm.resize((size_t)got * ch);
            total_frames = got;
        }
        ma_decoder_uninit(&dec);
        if (total_frames == 0) return false;

        /* Compute peak headroom & 1024-frame peak envelope. */
        uint32_t first_peak = (uint32_t)peaks.size();
        uint16_t global_peak = 1u;
        for (uint64_t f = 0; f < total_frames; f += 1024u) {
            uint16_t win_peak = 0u;
            uint64_t end = std::min<uint64_t>(f + 1024u, total_frames);
            for (uint64_t k = f; k < end; ++k) {
                for (uint32_t c = 0u; c < ch; ++c) {
                    int v = std::abs((int)pcm[(size_t)k * ch + c]);
                    if (v > (int)win_peak) win_peak = (uint16_t)std::min(v, 32767);
                }
            }
            if (win_peak > global_peak) global_peak = win_peak;
            peaks.push_back(win_peak);
        }

        /* Add start & midpoint beat/cue markers. */
        uint32_t first_marker = (uint32_t)markers.size();
        SageAudioMarker m0 = { 0u, 0u, pack_xxh64_str("cue_start") };
        SageAudioMarker m1 = { (uint32_t)(total_frames / 2u), 1u, pack_xxh64_str("cue_mid") };
        markers.push_back(m0);
        markers.push_back(m1);

        /* Encode to QOA (3.2 bits/sample, O(1) slice seeking!). */
        qoa_desc qoa = {};
        qoa.channels = ch;
        qoa.samplerate = sr;
        qoa.samples = (unsigned int)total_frames;
        unsigned int qoa_bytes = 0u;
        void* encoded = qoa_encode(pcm.data(), &qoa, &qoa_bytes);
        if (!encoded || qoa_bytes == 0u) return false;

        pad_align(out_phys, 16u);
        SageAudioStreamEntry se = {};
        se.name_hash = pack_xxh64_str(kv.first);
        se.codec = SAGE_AUDIO_CODEC_QOA;
        se.sample_rate_hz = sr;
        se.channels = ch;
        se.frame_count = (uint32_t)total_frames;
        se.loop_begin = 0u;
        se.loop_end = (uint32_t)total_frames;
        se.headroom_db = 20.0f * std::log10((float)global_peak / 32767.0f);
        se.data_offset = (uint32_t)out_phys.size();
        se.data_size = qoa_bytes;
        se.first_peak = first_peak;
        se.peak_count = (uint32_t)peaks.size() - first_peak;
        se.first_marker = first_marker;
        se.marker_count = (uint32_t)markers.size() - first_marker;

        append_bytes(out_phys, encoded, qoa_bytes);
        std::free(encoded);
        streams.push_back(se);
    }

    SageAudioBankHeader hdr = {};
    std::memcpy(hdr.magic, SAGE_AUD1_MAGIC, 8u);
    hdr.stream_count = (uint32_t)streams.size();
    hdr.flags = 1u;
    hdr.peak_table_offset = (uint32_t)(sizeof(hdr) + streams.size() * sizeof(SageAudioStreamEntry));
    hdr.marker_table_offset = hdr.peak_table_offset + (uint32_t)(peaks.size() * sizeof(uint16_t));

    append_bytes(out_virt, &hdr, sizeof(hdr));
    append_bytes(out_virt, streams.data(), streams.size() * sizeof(SageAudioStreamEntry));
    append_bytes(out_virt, peaks.data(), peaks.size() * sizeof(uint16_t));
    append_bytes(out_virt, markers.data(), markers.size() * sizeof(SageAudioMarker));
    return true;
}

/* =========================================================================
 * 5. Self-describing IFF Binary Schema compiler (SAGEBIN1 from typed INI)
 * =========================================================================*/
static std::string trim_str(const std::string& s) {
    size_t a = 0u, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r' || s[b - 1u] == '\n')) --b;
    return s.substr(a, b - a);
}

static bool pack_schema_ini(const std::string& ini_path, std::vector<uint8_t>& out_virt) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(ini_path, raw)) return false;
    std::string text((const char*)raw.data(), raw.size());

    std::vector<SageSchemaStructDesc> structs;
    std::vector<SageSchemaFieldDesc> fields;
    std::vector<uint8_t> data_sec;
    std::vector<char> strs_sec;
    strs_sec.push_back('\0');

    int cur_struct = -1;
    size_t pos = 0u;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = trim_str(nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos));
        pos = (nl == std::string::npos) ? text.size() : (nl + 1u);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        if (line.front() == '[' && line.back() == ']') {
            std::string sname = trim_str(line.substr(1u, line.size() - 2u));
            SageSchemaStructDesc sd = {};
            sd.name_hash = pack_xxh64_str(sname);
            sd.instance_count = 1u;
            sd.data_offset = (uint32_t)data_sec.size();
            sd.first_field = (uint32_t)fields.size();
            structs.push_back(sd);
            cur_struct = (int)structs.size() - 1;
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos || cur_struct < 0) continue;
        std::string k = trim_str(line.substr(0u, eq));
        std::string v = trim_str(line.substr(eq + 1u));
        if (k.empty() || v.empty()) continue;

        SageSchemaStructDesc& sd = structs[(size_t)cur_struct];
        SageSchemaFieldDesc fd = {};
        fd.name_hash = pack_xxh64_str(k);
        fd.offset = sd.stride;

        if (v.size() >= 2u && v.front() == '"' && v.back() == '"') {
            std::string str_val = v.substr(1u, v.size() - 2u);
            uint32_t str_off = (uint32_t)strs_sec.size();
            strs_sec.insert(strs_sec.end(), str_val.begin(), str_val.end());
            strs_sec.push_back('\0');
            fd.field_type = SAGE_SCHEMA_FIELD_STR;
            append_bytes(data_sec, &str_off, sizeof(uint32_t));
        } else if (v.back() == 'u' || v.back() == 'U') {
            uint32_t uval = (uint32_t)std::strtoul(v.c_str(), nullptr, 0);
            fd.field_type = SAGE_SCHEMA_FIELD_U32;
            append_bytes(data_sec, &uval, sizeof(uint32_t));
        } else {
            float fval = (float)std::strtod(v.c_str(), nullptr);
            fd.field_type = SAGE_SCHEMA_FIELD_F32;
            append_bytes(data_sec, &fval, sizeof(float));
        }
        sd.stride += 4u;
        sd.field_count++;
        fields.push_back(fd);
    }

    if (structs.empty()) return false;
    for (auto& sd : structs) {
        sd.layout_sig = pack_xxh64(fields.data() + sd.first_field,
                                   (size_t)sd.field_count * sizeof(SageSchemaFieldDesc));
    }

    auto emit_chunk = [&](const char tag[4], const void* payload, uint32_t len) {
        SageSchemaIffChunk ch;
        std::memcpy(ch.tag, tag, 4u);
        ch.byte_size = len;
        append_bytes(out_virt, &ch, sizeof(ch));
        append_bytes(out_virt, payload, len);
    };

    out_virt.clear();
    append_bytes(out_virt, SAGE_BIN1_MAGIC, 8u);

    std::vector<uint8_t> schm;
    uint32_t sc = (uint32_t)structs.size();
    uint32_t fc = (uint32_t)fields.size();
    append_bytes(schm, &sc, 4u);
    append_bytes(schm, &fc, 4u);
    append_bytes(schm, structs.data(), structs.size() * sizeof(SageSchemaStructDesc));
    append_bytes(schm, fields.data(), fields.size() * sizeof(SageSchemaFieldDesc));
    emit_chunk("SCHM", schm.data(), (uint32_t)schm.size());
    emit_chunk("DATA", data_sec.data(), (uint32_t)data_sec.size());
    emit_chunk("STRS", strs_sec.data(), (uint32_t)strs_sec.size());

    uint64_t chks = pack_xxh64(out_virt.data(), out_virt.size());
    emit_chunk("CHKS", &chks, sizeof(chks));
    return true;
}

/* =========================================================================
 * 6. Deterministic half-pong scene builder
 * =========================================================================*/
static bool build_pong_scene(std::vector<uint8_t>& out_virt) {
    SageWorldConfig wcfg = {};
    wcfg.max_entities = 16u;
    wcfg.fixed_step_seconds = 1.0f / 60.0f;
    wcfg.max_fixed_steps_per_frame = 8u;
    SageWorld* world = sage_ecs_world_create(&wcfg);
    if (!world) return false;

    SageEntity paddle = sage_ecs_entity_create(world);
    SageEntity ball = sage_ecs_entity_create(world);
    SageEntity walls[4];
    for (int i = 0; i < 4; ++i) walls[i] = sage_ecs_entity_create(world);

    SageTransform tr[6];
    SageRenderBinding rb[6];
    SagePhysicsBody pb[6];
    for (int i = 0; i < 6; ++i) {
        sage_transform_identity(&tr[i]);
        rb[i] = { 1u, 3u, 0u };
        pb[i] = {};
    }

    tr[0].position_m[0] = -6.5f; tr[0].scale[0] = 0.38f; tr[0].scale[1] = 1.8f;
    rb[0].material_id = 1u;
    pb[0].shape = SAGE_PHYSICS_SHAPE_BOX; pb[0].flags = SAGE_PHYSICS_BODY_KINEMATIC;
    pb[0].material_tag = 3u; pb[0].friction = 0.5f; pb[0].restitution = 0.85f;
    pb[0].dimensions_m[0] = 0.19f; pb[0].dimensions_m[1] = 0.9f; pb[0].dimensions_m[2] = 0.3f;

    tr[1].scale[0] = 0.72f; tr[1].scale[1] = 0.72f;
    rb[1].shader_id = 2u; rb[1].material_id = 2u;
    pb[1].shape = SAGE_PHYSICS_SHAPE_SPHERE; pb[1].material_tag = 2u;
    pb[1].mass_kg = 1.0f; pb[1].friction = 0.12f; pb[1].restitution = 0.96f;
    pb[1].dimensions_m[0] = 0.36f;

    const float wx[4] = {-7.8f, 7.8f, 0.0f, 0.0f};
    const float wy[4] = {0.0f, 0.0f, -4.3f, 4.3f};
    const float hx[4] = {0.2f, 0.2f, 7.6f, 7.6f};
    const float hy[4] = {4.5f, 4.5f, 0.2f, 0.2f};
    for (int i = 0; i < 4; ++i) {
        int k = i + 2;
        tr[k].position_m[0] = wx[i]; tr[k].position_m[1] = wy[i];
        tr[k].scale[0] = hx[i] * 2.0f; tr[k].scale[1] = hy[i] * 2.0f;
        pb[k].shape = SAGE_PHYSICS_SHAPE_BOX; pb[k].flags = SAGE_PHYSICS_BODY_STATIC;
        pb[k].material_tag = 1u; pb[k].friction = 0.4f; pb[k].restitution = 0.9f;
        pb[k].dimensions_m[0] = hx[i]; pb[k].dimensions_m[1] = hy[i]; pb[k].dimensions_m[2] = 0.5f;
    }

    SageEntity ents[6] = { paddle, ball, walls[0], walls[1], walls[2], walls[3] };
    for (int i = 0; i < 6; ++i) {
        sage_ecs_transform_set(world, ents[i], &tr[i]);
        sage_ecs_render_binding_set(world, ents[i], &rb[i]);
        sage_ecs_physics_body_set(world, ents[i], &pb[i]);
    }

    uint8_t* bytes = nullptr;
    size_t sz = 0u;
    SageResult res = sage_scene_serialize(world, nullptr, &bytes, &sz);
    sage_ecs_world_destroy(world);
    if (res != SAGE_OK || !bytes) return false;
    out_virt.assign(bytes, bytes + sz);
    sage_free(nullptr, bytes);
    return true;
}

/* =========================================================================
 * 7. VRAM Budget Auditor (--budget <file.sagepack>)
 * =========================================================================*/
static int run_budget_audit(const std::string& pack_path) {
    std::vector<uint8_t> file;
    if (!read_file_bytes(pack_path, file) || file.size() < sizeof(SagePack2Header)) {
        std::fprintf(stderr, "sage_pack --budget: cannot read '%s'\n", pack_path.c_str());
        return 1;
    }

    uint64_t rgba_bias[4] = {};
    uint64_t astc_bias[4] = {};
    uint64_t bc7_bias[4] = {};
    uint32_t tex_count = 0u;
    uint32_t subpack_count = 0u;

    auto audit_slice = [&](auto& self, size_t base_off, size_t slice_len) -> bool {
        if (base_off + sizeof(SagePack2Header) > file.size()) return false;
        SagePack2Header hdr;
        std::memcpy(&hdr, file.data() + base_off, sizeof(hdr));
        if (std::memcmp(hdr.magic, SAGE_PACK2_MAGIC, 8u) != 0) return false;

        const uint8_t* toc = file.data() + base_off + hdr.toc_offset;
        const SagePack2Entry* entries = (const SagePack2Entry*)(toc + hdr.entry_count * sizeof(uint64_t));
        const SagePack2Chunk* chunks = (const SagePack2Chunk*)((const uint8_t*)entries + hdr.entry_count * sizeof(SagePack2Entry));
        (void)slice_len;

        for (uint32_t i = 0u; i < hdr.entry_count; ++i) {
            const SagePack2Entry& e = entries[i];
            if (e.asset_type == SAGE_ASSET_SUBPACK && e.phys_chunk_count == 1u) {
                const SagePack2Chunk& ch = chunks[e.first_phys_chunk];
                if (ch.codec == SAGE_PACK_COMP_NONE) {
                    subpack_count++;
                    self(self, base_off + (size_t)ch.file_offset, (size_t)ch.uncompressed_size);
                }
            } else if (e.asset_type == SAGE_ASSET_TEXTURE && e.virt_chunk_count > 0u) {
                /* Inflate virtual chunks to read SageTexture2Header + mip table. */
                std::vector<uint8_t> vbuf(e.virt_size);
                size_t cur = 0u;
                for (uint32_t c = 0u; c < e.virt_chunk_count; ++c) {
                    const SagePack2Chunk& ch = chunks[e.first_virt_chunk + c];
                    const uint8_t* src = file.data() + base_off + ch.file_offset;
                    if (ch.codec == SAGE_PACK_COMP_NONE) {
                        std::memcpy(vbuf.data() + cur, src, ch.uncompressed_size);
                    } else if (ch.codec == SAGE_PACK_COMP_LZ4) {
                        LZ4_decompress_safe((const char*)src, (char*)(vbuf.data() + cur),
                                            (int)ch.compressed_size, (int)ch.uncompressed_size);
                    } else if (ch.codec == SAGE_PACK_COMP_ZSTD) {
                        ZSTD_decompress(vbuf.data() + cur, ch.uncompressed_size, src, ch.compressed_size);
                    }
                    cur += ch.uncompressed_size;
                }
                if (vbuf.size() >= sizeof(SageTexture2Header) &&
                    std::memcmp(vbuf.data(), SAGE_TEX2_MAGIC, 8u) == 0) {
                    SageTexture2Header th;
                    std::memcpy(&th, vbuf.data(), sizeof(th));
                    const SageTexture2Mip* mips = (const SageTexture2Mip*)(vbuf.data() + sizeof(th));
                    tex_count++;
                    for (uint32_t bias = 0u; bias < 4u; ++bias) {
                        uint32_t start = std::min(bias, th.mip_count - 1u);
                        for (uint32_t m = start; m < th.mip_count; ++m) {
                            rgba_bias[bias] += mips[m].rgba_size;
                            astc_bias[bias] += mips[m].astc_size;
                            bc7_bias[bias]  += mips[m].bcn_size;
                        }
                    }
                }
            }
        }
        return true;
    };

    if (!audit_slice(audit_slice, 0u, file.size())) {
        std::fprintf(stderr, "sage_pack --budget: '%s' is not a valid SAGEPAK2 archive\n", pack_path.c_str());
        return 1;
    }

    const uint64_t kumo_budget = 128ull * 1024ull * 1024ull;
    std::printf("SAGE Texture Budget Report (%s): %u textures (%u nested subpacks), KUMO ceiling = 128.0 MiB\n",
                pack_path.c_str(), tex_count, subpack_count);
    for (uint32_t b = 0u; b < 4u; ++b) {
        std::printf("  mip_bias=%u: ASTC4x4=%8llu B (%.3f%% of 128MiB) | BC7=%8llu B | RGBA8=%8llu B\n",
                    b,
                    (unsigned long long)astc_bias[b],
                    100.0 * (double)astc_bias[b] / (double)kumo_budget,
                    (unsigned long long)bc7_bias[b],
                    (unsigned long long)rgba_bias[b]);
    }
    return 0;
}

/* =========================================================================
 * 8. SAGEPAK2 Writer (chunked LZ4-HC / Zstd, 4 KiB physical alignment)
 * =========================================================================*/
struct PendingAsset {
    std::string vpath;
    uint64_t path_hash;
    SageAssetType type;
    SagePackCompression preferred_codec;
    std::vector<uint8_t> virt;
    std::vector<uint8_t> phys;
    bool phys_raw_no_compress;
    uint64_t base_xxh64;
};

static void emit_chunked_stream(const std::vector<uint8_t>& raw,
                                SagePackCompression codec,
                                bool is_physical,
                                bool force_raw_single_chunk,
                                std::vector<SagePack2Chunk>& chunks,
                                std::vector<uint8_t>& data_blob,
                                uint32_t& out_first,
                                uint32_t& out_count) {
    out_first = (uint32_t)chunks.size();
    out_count = 0u;
    if (raw.empty()) return;

    if (force_raw_single_chunk) {
        pad_align(data_blob, SAGE_PACK2_PAGE_ALIGN);
        SagePack2Chunk ch = {};
        ch.file_offset = (uint64_t)data_blob.size();
        ch.compressed_size = (uint32_t)raw.size();
        ch.uncompressed_size = (uint32_t)raw.size();
        ch.codec = SAGE_PACK_COMP_NONE;
        ch.flags = is_physical ? SAGE_PACK2_CHUNK_PHYSICAL : 0u;
        ch.xxh32 = pack_xxh32(raw.data(), raw.size());
        append_bytes(data_blob, raw.data(), raw.size());
        chunks.push_back(ch);
        out_count = 1u;
        return;
    }

    for (size_t off = 0u; off < raw.size(); off += SAGE_PACK2_CHUNK_SIZE) {
        size_t len = std::min<size_t>(SAGE_PACK2_CHUNK_SIZE, raw.size() - off);
        const uint8_t* ptr = raw.data() + off;

        if (is_physical) pad_align(data_blob, SAGE_PACK2_PAGE_ALIGN);
        else pad_align(data_blob, 16u);

        SagePack2Chunk ch = {};
        ch.file_offset = (uint64_t)data_blob.size();
        ch.uncompressed_size = (uint32_t)len;
        ch.flags = is_physical ? SAGE_PACK2_CHUNK_PHYSICAL : 0u;
        ch.xxh32 = pack_xxh32(ptr, len);

        std::vector<uint8_t> comp;
        uint16_t chosen = SAGE_PACK_COMP_NONE;
        if (codec == SAGE_PACK_COMP_ZSTD && len >= 64u) {
            comp.resize(ZSTD_compressBound(len));
            size_t csz = ZSTD_compress(comp.data(), comp.size(), ptr, len, 6);
            if (!ZSTD_isError(csz) && csz < len) {
                comp.resize(csz);
                chosen = SAGE_PACK_COMP_ZSTD;
            }
        } else if (codec == SAGE_PACK_COMP_LZ4 && len >= 64u) {
            comp.resize((size_t)LZ4_compressBound((int)len));
            int csz = LZ4_compress_HC((const char*)ptr, (char*)comp.data(),
                                      (int)len, (int)comp.size(), LZ4HC_CLEVEL_DEFAULT);
            if (csz > 0 && (size_t)csz < len) {
                comp.resize((size_t)csz);
                chosen = SAGE_PACK_COMP_LZ4;
            }
        }

        if (chosen != SAGE_PACK_COMP_NONE) {
            ch.codec = chosen;
            ch.compressed_size = (uint32_t)comp.size();
            append_bytes(data_blob, comp.data(), comp.size());
        } else {
            ch.codec = SAGE_PACK_COMP_NONE;
            ch.compressed_size = (uint32_t)len;
            append_bytes(data_blob, ptr, len);
        }
        chunks.push_back(ch);
        out_count++;
    }
}

static bool load_base_hashes(const std::string& base_pack_path,
                             std::vector<std::pair<uint64_t, uint64_t>>& out_map) {
    std::vector<uint8_t> file;
    if (!read_file_bytes(base_pack_path, file) || file.size() < sizeof(SagePack2Header)) return false;
    SagePack2Header hdr;
    std::memcpy(&hdr, file.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, SAGE_PACK2_MAGIC, 8u) != 0) return false;
    const uint8_t* toc = file.data() + hdr.toc_offset;
    const uint64_t* hashes = (const uint64_t*)toc;
    const SagePack2Entry* entries = (const SagePack2Entry*)(toc + hdr.entry_count * sizeof(uint64_t));
    for (uint32_t i = 0u; i < hdr.entry_count; ++i) {
        out_map.push_back({ hashes[i], entries[i].content_xxh64 });
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--budget") == 0) {
        return run_budget_audit(argv[2]);
    }

    std::string output_path;
    std::string patch_base_path;
    bool write_trailer = true;
    std::vector<PendingAsset> items;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            output_path = argv[++i];
        } else if (std::strcmp(argv[i], "--no-trailer") == 0) {
            write_trailer = false;
        } else if (std::strcmp(argv[i], "--patch-base") == 0 && i + 1 < argc) {
            patch_base_path = argv[++i];
        } else if (std::strcmp(argv[i], "--shader") == 0 && i + 5 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            const char* stage = argv[++i];
            std::string g450 = argv[++i];
            std::string g330 = argv[++i];
            std::string e310 = argv[++i];
            a.type = SAGE_ASSET_SHADER;
            a.preferred_codec = SAGE_PACK_COMP_ZSTD;
            if (!pack_shader(stage, g450, g330, e310, a.virt)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--texture") == 0 && i + 2 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            std::string png = argv[++i];
            a.type = SAGE_ASSET_TEXTURE;
            a.preferred_codec = SAGE_PACK_COMP_ZSTD;
            if (!pack_texture_v2(png, a.virt, a.phys)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--mesh") == 0 && i + 2 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            std::string gltf = argv[++i];
            a.type = SAGE_ASSET_MESH;
            a.preferred_codec = SAGE_PACK_COMP_LZ4;
            if (!pack_mesh_v2(gltf, a.virt, a.phys)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--collider-mesh") == 0 && i + 2 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            std::string src = argv[++i];
            a.type = SAGE_ASSET_COLLIDER;
            a.preferred_codec = SAGE_PACK_COMP_LZ4;
            if (!pack_collider_mesh(src, a.virt)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--collider-hull") == 0 && i + 2 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            std::string src = argv[++i];
            a.type = SAGE_ASSET_COLLIDER;
            a.preferred_codec = SAGE_PACK_COMP_LZ4;
            if (!pack_collider_hull(src, a.virt)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--audio-bank") == 0 && i + 2 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            a.type = SAGE_ASSET_AUDIO_BANK;
            a.preferred_codec = SAGE_PACK_COMP_LZ4;
            std::vector<std::pair<std::string, std::string>> streams;
            while (i + 1 < argc && std::strncmp(argv[i + 1], "--", 2) != 0) {
                std::string spec = argv[++i];
                size_t eq = spec.find('=');
                if (eq == std::string::npos) {
                    std::fprintf(stderr, "sage_pack: --audio-bank item must be name=path.wav\n");
                    return 1;
                }
                streams.push_back({ spec.substr(0u, eq), spec.substr(eq + 1u) });
            }
            if (streams.empty() || !pack_audio_bank(streams, a.virt, a.phys)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--schema") == 0 && i + 2 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            std::string ini = argv[++i];
            a.type = SAGE_ASSET_SCHEMA;
            a.preferred_codec = SAGE_PACK_COMP_ZSTD;
            if (!pack_schema_ini(ini, a.virt)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--blob") == 0 && i + 2 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            std::string fp = argv[++i];
            a.type = SAGE_ASSET_BLOB;
            a.preferred_codec = SAGE_PACK_COMP_ZSTD;
            if (!read_file_bytes(fp, a.virt)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--pong-scene") == 0 && i + 1 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            a.type = SAGE_ASSET_SCENE;
            a.preferred_codec = SAGE_PACK_COMP_LZ4;
            if (!build_pong_scene(a.virt)) return 1;
            items.push_back(std::move(a));
        } else if (std::strcmp(argv[i], "--subpack") == 0 && i + 2 < argc) {
            PendingAsset a = {};
            a.vpath = normalize_vpath(argv[++i]);
            std::string sp = argv[++i];
            a.type = SAGE_ASSET_SUBPACK;
            a.preferred_codec = SAGE_PACK_COMP_NONE;
            a.phys_raw_no_compress = true;
            if (!read_file_bytes(sp, a.phys)) return 1;
            items.push_back(std::move(a));
        } else {
            std::fprintf(stderr, "sage_pack: unknown or incomplete arg '%s'\n", argv[i]);
            return 1;
        }
    }

    if (output_path.empty() || items.empty()) {
        std::fprintf(stderr, "Usage: sage_pack --output <out.sagepack> [--shader|--texture|--mesh|--collider-mesh|--collider-hull|--audio-bank|--schema|--blob|--pong-scene|--subpack|--patch-base|--budget]\n");
        return 1;
    }

    std::vector<std::pair<uint64_t, uint64_t>> base_map;
    if (!patch_base_path.empty() && !load_base_hashes(patch_base_path, base_map)) {
        std::fprintf(stderr, "sage_pack: failed to load --patch-base '%s'\n", patch_base_path.c_str());
        return 1;
    }

    for (auto& it : items) {
        it.path_hash = pack_xxh64_str(it.vpath);
        for (const auto& kv : base_map) {
            if (kv.first == it.path_hash) {
                it.base_xxh64 = kv.second;
                break;
            }
        }
    }
    std::sort(items.begin(), items.end(),
              [](const PendingAsset& a, const PendingAsset& b) { return a.path_hash < b.path_hash; });

    /* Compress all chunks into data_blob (offsets initially relative to data_blob start). */
    std::vector<SagePack2Entry> entries(items.size());
    std::vector<SagePack2Chunk> chunks;
    std::vector<uint8_t> data_blob;
    uint64_t raw_total = 0u;
    uint64_t comp_total = 0u;

    for (size_t i = 0u; i < items.size(); ++i) {
        const auto& it = items[i];
        SagePack2Entry e = {};
        e.asset_type = (uint32_t)it.type;
        if (!it.phys.empty()) e.flags |= SAGE_PACK2_ENTRY_HAS_PHYSICAL;
        if (it.base_xxh64 != 0u) e.flags |= SAGE_PACK2_ENTRY_HAS_BASE_GUARD;
        e.virt_size = (uint32_t)it.virt.size();
        e.phys_size = (uint32_t)it.phys.size();
        e.base_xxh64 = it.base_xxh64;

        /* Content hash covers virtual + physical bytes deterministically. */
        XXH64_state_t* st = XXH64_createState();
        XXH64_reset(st, 0u);
        if (!it.virt.empty()) XXH64_update(st, it.virt.data(), it.virt.size());
        if (!it.phys.empty()) XXH64_update(st, it.phys.data(), it.phys.size());
        e.content_xxh64 = (uint64_t)XXH64_digest(st);
        XXH64_freeState(st);

        emit_chunked_stream(it.virt, it.preferred_codec, false, false,
                            chunks, data_blob, e.first_virt_chunk, e.virt_chunk_count);
        emit_chunked_stream(it.phys, it.preferred_codec, true, it.phys_raw_no_compress,
                            chunks, data_blob, e.first_phys_chunk, e.phys_chunk_count);

        raw_total += it.virt.size() + it.phys.size();
        entries[i] = e;
    }

    for (const auto& ch : chunks) comp_total += ch.compressed_size;

    uint32_t toc_offset = (uint32_t)sizeof(SagePack2Header);
    uint32_t toc_bytes = (uint32_t)(items.size() * (sizeof(uint64_t) + sizeof(SagePack2Entry)) +
                                    chunks.size() * sizeof(SagePack2Chunk));
    size_t data_base = ((size_t)toc_offset + (size_t)toc_bytes + SAGE_PACK2_PAGE_ALIGN - 1u) &
                       ~(size_t)(SAGE_PACK2_PAGE_ALIGN - 1u);
    for (auto& ch : chunks) ch.file_offset += (uint64_t)data_base;

    /* Optional cold debug string trailer. */
    std::vector<uint8_t> trailer;
    if (write_trailer) {
        std::vector<uint32_t> str_offs(items.size());
        std::vector<char> pool;
        for (size_t i = 0u; i < items.size(); ++i) {
            str_offs[i] = (uint32_t)pool.size();
            pool.insert(pool.end(), items[i].vpath.begin(), items[i].vpath.end());
            pool.push_back('\0');
        }
        append_bytes(trailer, str_offs.data(), str_offs.size() * sizeof(uint32_t));
        append_bytes(trailer, pool.data(), pool.size());
    }

    std::vector<uint8_t> out;
    out.resize(data_base, 0u);
    append_bytes(out, data_blob.data(), data_blob.size());
    pad_align(out, 16u);

    uint64_t trailer_off = trailer.empty() ? 0u : (uint64_t)out.size();
    append_bytes(out, trailer.data(), trailer.size());

    SagePack2Header hdr = {};
    std::memcpy(hdr.magic, SAGE_PACK2_MAGIC, 8u);
    hdr.version = SAGE_PACK2_VERSION;
    hdr.flags = (trailer.empty() ? 0u : SAGE_PACK2_FLAG_HAS_TRAILER) |
                (patch_base_path.empty() ? 0u : SAGE_PACK2_FLAG_IS_PATCH);
    hdr.toc_offset = toc_offset;
    hdr.toc_bytes = toc_bytes;
    hdr.trailer_offset = trailer_off;
    hdr.trailer_bytes = (uint32_t)trailer.size();
    hdr.entry_count = (uint32_t)items.size();
    hdr.chunk_count = (uint32_t)chunks.size();
    hdr.page_alignment = SAGE_PACK2_PAGE_ALIGN;
    hdr.total_size = (uint64_t)out.size();
    hdr.archive_id = pack_xxh64(entries.data(), entries.size() * sizeof(SagePack2Entry));

    std::memcpy(out.data(), &hdr, sizeof(hdr));
    size_t tcur = toc_offset;
    for (const auto& it : items) {
        std::memcpy(out.data() + tcur, &it.path_hash, sizeof(uint64_t));
        tcur += sizeof(uint64_t);
    }
    std::memcpy(out.data() + tcur, entries.data(), entries.size() * sizeof(SagePack2Entry));
    tcur += entries.size() * sizeof(SagePack2Entry);
    std::memcpy(out.data() + tcur, chunks.data(), chunks.size() * sizeof(SagePack2Chunk));

    FILE* fp = std::fopen(output_path.c_str(), "wb");
    if (!fp || std::fwrite(out.data(), 1, out.size(), fp) != out.size()) {
        if (fp) std::fclose(fp);
        std::fprintf(stderr, "sage_pack: failed to write '%s'\n", output_path.c_str());
        return 1;
    }
    std::fclose(fp);

    double ratio = raw_total ? (100.0 * (double)comp_total / (double)raw_total) : 100.0;
    std::printf("sage_pack [SAGEPAK2]: wrote '%s' (%zu assets, %zu chunks, %llu -> %llu B payload, %.1f%%, %zu B file)\n",
                output_path.c_str(), items.size(), chunks.size(),
                (unsigned long long)raw_total, (unsigned long long)comp_total,
                ratio, out.size());
    return 0;
}
