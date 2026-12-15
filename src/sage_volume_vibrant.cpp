/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M20.5 tier-3 cinematic volume backend: Vibrant (.vbr / VBR1).
 *
 * Two layers share this translation unit because they share the container
 * directory and the frame slot cache:
 *
 *   1. A SageVolumePlaybackOps backend (SAGE_VOLUME_VIBRANT) that parses the
 *      VBR1 container through SageVolumeSource ranged reads only (zero stdio at
 *      runtime) and answers CPU trilinear sample/seek/info queries through the
 *      compacted PNanoVDB topology + HAAR_Q8 brick codec.
 *
 *   2. A Vulkan GPU renderer adapter that borrows SAGE's device (initExternal),
 *      streams frame payloads from the same slot cache into Vibrant's
 *      double-buffered ring, and records the M5 transmittance/march/temporal/
 *      upsample passes into the active SAGE frame command buffer. The scene
 *      depth buffer clips rays at opaque geometry, and the upsample writes a
 *      full-res RGBA16F premultiplied color + (1-T) image that SAGE's compose
 *      shader blends over the scene color.
 *
 * A separate stub TU replaces this file on KUMO / non-Vulkan builds.
 */
#include "sage_volume_vibrant.h"

#include "sage_volume_internal.h"

#define PNANOVDB_C
#include "PNanoVDB.h"

#include "vibrant/core/frame_header.hpp"
#include "vibrant/core/haar.hpp"
#include "vibrant/core/quantize.hpp"
#include "vibrant/core/slot_cache.hpp"
#include "vibrant/vk/atlas.hpp"
#include "vibrant/vk/context.hpp"
#include "vibrant/vk/renderer.hpp"
#include "vibrant/vk/streamer.hpp"

#include "generated/sage_vibrant_spv.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>
#include <unordered_map>
#include <vector>

namespace {

namespace core = vibrant::core;

constexpr uint32_t kInvalidFrame = 0xffffffffu;
constexpr uint32_t kSampleSlots = 4; /* two published + two staging (builtin scheme) */
constexpr uint32_t kSlotGpu = 4;
constexpr uint32_t kSlotCount = 5;
constexpr uint32_t kBrickVoxels = core::kBrickVoxels;

inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t rd64(const uint8_t *p) { return rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

/* One loaded frame packet (raw bytes) plus parsed section pointers. */
struct FrameSlot {
    std::vector<uint8_t> packet;
    const core::FrameHeader *header = nullptr;
    const uint8_t *topology = nullptr;
    uint32_t topology_bytes = 0;
    core::LeafDesc *descs = nullptr; /* mutable: the GPU adapter stamps brickSlot */
    uint32_t leaf_count = 0;
    const uint32_t *offsets = nullptr;
    const uint8_t *payload = nullptr;
    uint32_t payload_bytes = 0;
    uint32_t frame = kInvalidFrame;
};

struct BrickEntry {
    uint32_t frame = kInvalidFrame;
    uint32_t ordinal = kInvalidFrame;
    uint64_t stamp = 0;
    float values[kBrickVoxels];
};

struct VbrFrameInfo {
    uint64_t offset;
    uint64_t bytes;
    uint64_t topology_hash;
    uint32_t frame_type;
    uint32_t leaf_count;    /* from the packet header, read once at open */
    uint32_t brick_bytes;
    int32_t index_min[3];
    int32_t index_max[3];
};

struct VibrantVolume {
    SageAllocator alloc;
    SageVolumeSource source;
    SageVolumeInfo info;
    VbrFrameInfo *frames = nullptr;
    uint32_t frame_count = 0;
    uint32_t channel_mask = 0;
    float fps = 0.0f;
    uint64_t budget = 0;
    uint64_t base_bytes = 0;
    /* Affine index<->world reference derived from frame 0 (uniform scale). */
    float index_ref[3] = {0, 0, 0};
    float world_ref[3] = {0, 0, 0};
    float voxel = 1.0f;
    uint32_t dims[3] = {1, 1, 1};
    FrameSlot slots[kSlotCount];
    BrickEntry bricks[128];
    uint64_t brick_stamp = 0;
    uint32_t active[2] = {kInvalidFrame, kInvalidFrame};
    uint32_t pending_active[2] = {kInvalidFrame, kInvalidFrame};
    SageVolumeInfo pending_info{};
};

SageResult read_exact(VibrantVolume *v, uint64_t offset, void *dst, size_t n) {
    if (offset > v->source.size || n > v->source.size - offset)
        return SAGE_ERR_ARGUMENT;
    SageResult r = v->source.read(v->source.context, offset, dst, n);
    if (r == SAGE_OK)
        v->info.source_bytes_read += n;
    return r;
}

void vibrante_close(void *raw) {
    VibrantVolume *v = static_cast<VibrantVolume *>(raw);
    if (!v)
        return;
    SageAllocator a = v->alloc;
    v->~VibrantVolume();
    sage_free(&a, v);
}

/* Parses and validates one packet buffer. Sizes are bounded by the container
 * directory entry the caller validated. */
bool parse_packet(VibrantVolume *v, FrameSlot *slot, uint32_t frame) {
    const uint8_t *p = slot->packet.data();
    const uint64_t n = slot->packet.size();
    if (n < sizeof(core::FrameHeader))
        return false;
    core::FrameHeader h;
    memcpy(&h, p, sizeof(h));
    if (h.magic != core::kMagic || h.frameIndex != frame)
        return false;
    const uint32_t leaves = h.activeLeafCount[0];
    if (h.brickBytes < 4 || h.brickBytes > 4096)
        return false;
    if (h.topologyOffset != sizeof(core::FrameHeader))
        return false;
    if (h.leafDescOffset < h.topologyOffset || h.leafDescOffset > n)
        return false;
    if (h.brickOffsetOffset != h.leafDescOffset + 48u * leaves ||
        h.payloadOffset > n || h.payloadOffset < h.brickOffsetOffset)
        return false;
    if (48ull * leaves > n || 4ull * leaves > n)
        return false;
    const uint64_t payload_bytes = n - h.payloadOffset;
    if (payload_bytes < (uint64_t)h.brickBytes * leaves)
        return false;
    for (uint32_t i = 0; i < leaves; ++i) {
        core::LeafDesc d;
        memcpy(&d, p + h.leafDescOffset + 48u * i, sizeof(d));
        const uint32_t codec = d.codecFlags & 0xffu;
        const uint32_t quant = (d.codecFlags >> 8) & 0xffu;
        if (codec != static_cast<uint32_t>(core::CodecId::HaarQ8) &&
            codec != static_cast<uint32_t>(core::CodecId::RawFp16))
            return false;
        if (codec == static_cast<uint32_t>(core::CodecId::HaarQ8) && quant != 8u)
            return false;
        const uint32_t off = rd32(p + h.brickOffsetOffset + 4u * i);
        if (off != 0 && (off % 4u)) return false;
        if ((uint64_t)off + h.brickBytes > payload_bytes)
            return false;
    }
    slot->header = reinterpret_cast<const core::FrameHeader *>(p);
    slot->topology = p + h.topologyOffset;
    slot->topology_bytes = h.leafDescOffset - h.topologyOffset;
    slot->descs = reinterpret_cast<core::LeafDesc *>(const_cast<uint8_t *>(p + h.leafDescOffset));
    slot->leaf_count = leaves;
    slot->offsets = reinterpret_cast<const uint32_t *>(p + h.brickOffsetOffset);
    slot->payload = p + h.payloadOffset;
    slot->payload_bytes = static_cast<uint32_t>(payload_bytes);
    slot->frame = frame;
    return true;
}

SageResult load_frame(VibrantVolume *v, uint32_t frame, uint32_t slot_index) {
    if (frame >= v->frame_count)
        return SAGE_ERR_ARGUMENT;
    const VbrFrameInfo *f = v->frames + frame;
    FrameSlot *slot = v->slots + slot_index;
    slot->frame = kInvalidFrame;
    uint64_t live = v->base_bytes;
    for (uint32_t i = 0; i < kSlotCount; ++i)
        if (i != slot_index)
            live += v->slots[i].packet.size();
    if (live + f->bytes > v->budget)
        return SAGE_ERR_LIMIT;
    if (slot->packet.size() < f->bytes)
        slot->packet.resize((size_t)f->bytes);
    SageResult r = read_exact(v, f->offset, slot->packet.data(), (size_t)f->bytes);
    if (r != SAGE_OK)
        return r;
    if (!parse_packet(v, slot, frame))
        return SAGE_ERR_ARGUMENT;
    ++v->info.frame_loads;
    return SAGE_OK;
}

const float *decode_brick(VibrantVolume *v, FrameSlot *slot, uint32_t ordinal) {
    for (BrickEntry &b : v->bricks) {
        if (b.frame == slot->frame && b.ordinal == ordinal) {
            b.stamp = ++v->brick_stamp;
            return b.values;
        }
    }
    BrickEntry *victim = &v->bricks[0];
    for (BrickEntry &b : v->bricks)
        if (b.frame == kInvalidFrame || b.stamp < victim->stamp)
            victim = &b;
    const core::LeafDesc &d = slot->descs[ordinal];
    const uint8_t *src = slot->payload + slot->offsets[ordinal];
    const uint32_t codec = d.codecFlags & 0xffu;
    float *out = victim->values;
    if (codec == static_cast<uint32_t>(core::CodecId::RawFp16)) {
        const uint16_t *h = reinterpret_cast<const uint16_t *>(src);
        for (uint32_t i = 0; i < kBrickVoxels; ++i) {
            uint32_t bits = h[i];
            uint32_t e = (bits >> 10) & 31u, m = bits & 1023u, fbits;
            float value;
            if (!e)
                value = (float)m * 0x1p-24f;
            else {
                fbits = ((e + 112u) << 23) | (m << 13);
                memcpy(&value, &fbits, 4);
            }
            out[i] = value;
        }
    } else {
        float coeff[kBrickVoxels];
        memset(coeff, 0, sizeof(coeff));
        const uint32_t k = (uint32_t)src[0] | ((uint32_t)src[1] << 8);
        const uint32_t stored = (slot->header->brickBytes - 4) / 4;
        const uint32_t count = k < stored ? k : stored;
        for (uint32_t j = 0; j < count; ++j) {
            const uint8_t *e = src + 4 + 4 * j;
            const uint32_t pos = (uint32_t)e[0] | ((uint32_t)e[1] << 8);
            const int16_t val = (int16_t)((uint32_t)e[2] | ((uint32_t)e[3] << 8));
            if (pos < kBrickVoxels)
                coeff[pos] = (float)val / 8.0f;
        }
        core::haarInverse8(coeff);
        core::QuantParams qp;
        qp.min = d.quantMin[0];
        qp.scale = d.quantScale[0];
        for (uint32_t i = 0; i < kBrickVoxels; ++i)
            out[i] = qp.min + coeff[i] * qp.scale;
    }
    victim->frame = slot->frame;
    victim->ordinal = ordinal;
    victim->stamp = ++v->brick_stamp;
    return out;
}

/* Trilinear density in index space, mirroring vibrant_sampleSlot's UV clamp. */
float sample_slot_index(VibrantVolume *v, uint32_t slot_index, const float p[3]) {
    FrameSlot *slot = v->slots + slot_index;
    if (slot->frame == kInvalidFrame || !slot->topology || slot->topology_bytes < 4u ||
        (slot->topology_bytes & 3u))
        return 0.0f;
    float ixf = floorf(p[0]), iyf = floorf(p[1]), izf = floorf(p[2]);
    if (ixf < -1.0f || iyf < -1.0f || izf < -1.0f)
        return 0.0f;
    pnanovdb_buf_t buf = pnanovdb_make_buf(reinterpret_cast<uint32_t *>(const_cast<uint8_t *>(slot->topology)),
                                           slot->topology_bytes / 4u);
    pnanovdb_grid_handle_t grid;
    grid.address.byte_offset = 0;
    pnanovdb_tree_handle_t tree = pnanovdb_grid_get_tree(buf, grid);
    pnanovdb_root_handle_t root = pnanovdb_tree_get_root(buf, tree);
    const uint32_t leaf_base =
        (uint32_t)(tree.address.byte_offset + pnanovdb_tree_get_node_offset_leaf(buf, tree));
    pnanovdb_readaccessor_t acc;
    pnanovdb_readaccessor_init(&acc, root);
    pnanovdb_coord_t ijk;
    ijk.x = (pnanovdb_int32_t)ixf;
    ijk.y = (pnanovdb_int32_t)iyf;
    ijk.z = (pnanovdb_int32_t)izf;
    const uint32_t dim = pnanovdb_readaccessor_get_dim(PNANOVDB_GRID_TYPE_FP16, buf, &acc, &ijk);
    if (dim > 1u ||
        !pnanovdb_readaccessor_is_active(PNANOVDB_GRID_TYPE_FP16, buf, &acc, &ijk))
        return 0.0f;
    const uint32_t ordinal = (uint32_t)((acc.leaf.address.byte_offset - leaf_base) / 96u);
    if (ordinal >= slot->leaf_count)
        return 0.0f;
    pnanovdb_coord_t bmin = pnanovdb_leaf_get_bbox_min(buf, acc.leaf);
    const float origin[3] = {(float)(bmin.x & ~7), (float)(bmin.y & ~7), (float)(bmin.z & ~7)};
    float local[3];
    for (int k = 0; k < 3; ++k) {
        float t = (p[k] - origin[k]) / 8.0f;
        local[k] = t < 0.0625f ? 0.0625f : (t > 0.9375f ? 0.9375f : t);
    }
    const float *brick = decode_brick(v, slot, ordinal);
    float tx = local[0] * 8.0f - 0.5f, ty = local[1] * 8.0f - 0.5f, tz = local[2] * 8.0f - 0.5f;
    float fx = floorf(tx), fy = floorf(ty), fz = floorf(tz);
    int x0 = (int)fx < 0 ? 0 : ((int)fx > 7 ? 7 : (int)fx);
    int y0 = (int)fy < 0 ? 0 : ((int)fy > 7 ? 7 : (int)fy);
    int z0 = (int)fz < 0 ? 0 : ((int)fz > 7 ? 7 : (int)fz);
    int x1 = x0 < 7 ? x0 + 1 : 7, y1 = y0 < 7 ? y0 + 1 : 7, z1 = z0 < 7 ? z0 + 1 : 7;
    float ax = tx - fx, ay = ty - fy, az = tz - fz;
    ax = ax < 0 ? 0 : (ax > 1 ? 1 : ax);
    ay = ay < 0 ? 0 : (ay > 1 ? 1 : ay);
    az = az < 0 ? 0 : (az > 1 ? 1 : az);
    const float *b = brick;
    float c00 = b[x0 + 8 * (y0 + 8 * z0)] * (1 - ax) + b[x1 + 8 * (y0 + 8 * z0)] * ax;
    float c10 = b[x0 + 8 * (y1 + 8 * z0)] * (1 - ax) + b[x1 + 8 * (y1 + 8 * z0)] * ax;
    float c01 = b[x0 + 8 * (y0 + 8 * z1)] * (1 - ax) + b[x1 + 8 * (y0 + 8 * z1)] * ax;
    float c11 = b[x0 + 8 * (y1 + 8 * z1)] * (1 - ax) + b[x1 + 8 * (y1 + 8 * z1)] * ax;
    float c0 = c00 * (1 - ay) + c10 * ay;
    float c1 = c01 * (1 - ay) + c11 * ay;
    return c0 * (1 - az) + c1 * az;
}

void world_to_index(const VibrantVolume *v, const float world[3], float out[3]) {
    for (int k = 0; k < 3; ++k)
        out[k] = v->index_ref[k] + (world[k] - v->world_ref[k]) / v->voxel;
}

void index_to_world(const VibrantVolume *v, const float index[3], float out[3]) {
    for (int k = 0; k < 3; ++k)
        out[k] = v->world_ref[k] + (index[k] - v->index_ref[k]) * v->voxel;
}

SageResult vibrante_prepare(void *raw, double seconds, int32_t loop) {
    VibrantVolume *v = static_cast<VibrantVolume *>(raw);
    double frame = seconds * v->fps;
    uint32_t ids[2], selected[2] = {kInvalidFrame, kInvalidFrame};
    float blend;
    if (loop)
        frame = fmod(frame, (double)v->frame_count);
    else
        frame = fmin(frame, (double)(v->frame_count - 1));
    ids[0] = (uint32_t)floor(frame);
    ids[1] = ids[0] + 1;
    if (ids[1] >= v->frame_count)
        ids[1] = loop ? 0 : ids[0];
    blend = (float)(frame - ids[0]);
    if (blend == 0)
        ids[1] = ids[0];
    /* Stage into any slot outside the currently published pair so a failed or
     * in-flight prepare never disturbs sampling (the builtin 4-slot scheme). */
    for (int k = 0; k < 2; ++k) {
        if (k == 1 && ids[1] == ids[0]) {
            selected[1] = selected[0];
            continue;
        }
        for (uint32_t j = 0; j < kSampleSlots; ++j)
            if (v->slots[j].frame == ids[k]) {
                selected[k] = j;
                break;
            }
        if (selected[k] != kInvalidFrame)
            continue;
        for (uint32_t j = 0; j < kSampleSlots; ++j) {
            if (v->info.ready && (j == v->active[0] || j == v->active[1]))
                continue;
            if (j == selected[0] || j == selected[1])
                continue;
            selected[k] = j;
            break;
        }
        if (selected[k] == kInvalidFrame)
            return SAGE_ERR_BUSY;
        SageResult r = load_frame(v, ids[k], selected[k]);
        if (r != SAGE_OK)
            return r;
    }
    v->pending_active[0] = selected[0];
    v->pending_active[1] = selected[1];
    v->pending_info = v->info;
    v->pending_info.frame_a = ids[0];
    v->pending_info.frame_b = ids[1];
    v->pending_info.frame_blend = blend;
    v->pending_info.ready = 1;
    return SAGE_OK;
}

SageResult vibrante_commit(void *raw) {
    VibrantVolume *v = static_cast<VibrantVolume *>(raw);
    v->active[0] = v->pending_active[0];
    v->active[1] = v->pending_active[1];
    v->info = v->pending_info;
    return SAGE_OK;
}

SageResult vibrante_seek(void *raw, double seconds, int32_t loop) {
    SageResult r = vibrante_prepare(raw, seconds, loop);
    if (r == SAGE_OK)
        r = vibrante_commit(raw);
    return r;
}

SageResult vibrante_sample(const void *raw, const float pos[3], uint32_t mip,
                           SageVolumeSample *out) {
    const VibrantVolume *cv = static_cast<const VibrantVolume *>(raw);
    VibrantVolume *v = const_cast<VibrantVolume *>(cv);
    if (!v->info.ready)
        return SAGE_ERR_BUSY;
    if (mip != 0)
        return SAGE_ERR_ARGUMENT;
    float p[3];
    world_to_index(v, pos, p);
    float b = v->info.frame_blend;
    float density = 0.0f;
    if (b < 1.0f)
        density += (1.0f - b) * sample_slot_index(v, v->active[0], p);
    if (b > 0.0f)
        density += b * sample_slot_index(v, v->active[1], p);
    out->density = density;
    out->temperature_k = 0.0f;
    return SAGE_OK;
}

void vibrante_info(const void *raw, SageVolumeInfo *out) {
    *out = static_cast<const VibrantVolume *>(raw)->info;
}

}  // namespace

/* =========================================================================
 * Backend registration
 * =========================================================================*/

namespace {

void *vibrante_open(const SageVolumeConfig *cfg, const SageVolumeSource *source,
                    const SageAllocator *a) {
    uint8_t h[64];
    if (!source || source->size < 64 ||
        source->read(source->context, 0, h, sizeof(h)) != SAGE_OK)
        return NULL;
    if (memcmp(h, "VBR1", 4) != 0) {
        /* Little-endian kMagic 0x31524256 spells VBR1 in the wire bytes. */
        uint32_t magic = rd32(h);
        if (magic != core::kMagic)
            return NULL;
    }
    const uint32_t frame_count = rd32(h + 8);
    float fps;
    memcpy(&fps, h + 12, 4);
    uint64_t frame_table_offset = rd64(h + 24);
    uint64_t codec_registry_offset = rd64(h + 32);
    const uint32_t codec_count = rd32(h + 40);
    const uint32_t channel_mask = rd32(h + 20);
    if (!frame_count || frame_count > 65536 || !std::isfinite(fps) || fps <= 0 || fps > 1000 ||
        codec_count > 64 || frame_table_offset < 64 ||
        frame_table_offset > source->size ||
        frame_count > (source->size - frame_table_offset) / 64 ||
        (codec_count && (codec_registry_offset < 64 ||
                         codec_registry_offset > source->size ||
                         codec_count > (source->size - codec_registry_offset) / 32)))
        return NULL;

    SageAllocator alloc = a ? *a : sage_allocator_default();
    void *mem = sage_alloc(&alloc, sizeof(VibrantVolume));
    if (!mem)
        return NULL;
    VibrantVolume *v = new (mem) VibrantVolume();
    v->alloc = alloc;
    v->source = *source;
    v->frame_count = frame_count;
    v->fps = fps;
    v->channel_mask = channel_mask;
    v->budget = cfg && cfg->memory_budget_bytes ? cfg->memory_budget_bytes : 32u * 1024u * 1024u;
    v->info.source_bytes_read = 64;
    v->info.frame_count = frame_count;
    v->info.frames_per_second = fps;

    std::vector<uint8_t> table((size_t)frame_count * 64u);
    if (read_exact(v, frame_table_offset, table.data(), table.size()) != SAGE_OK) {
        vibrante_close(v);
        return NULL;
    }
    v->frames = static_cast<VbrFrameInfo *>(sage_calloc(&alloc, frame_count, sizeof(VbrFrameInfo)));
    if (!v->frames) {
        vibrante_close(v);
        return NULL;
    }
    uint64_t packet_bytes_total = 0;
    /* Real sequences (e.g. EmberGen explosions) start empty and grow, so the
     * world<->index reference comes from the first non-empty frame while the
     * reported domain is the union of all frame bounds. */
    int32_t union_min[3] = {0, 0, 0}, union_max[3] = {0, 0, 0};
    int32_t ref_imin[3] = {0, 0, 0}, ref_imax[3] = {0, 0, 0};
    float ref_wmin[3] = {0, 0, 0}, ref_wmax[3] = {0, 0, 0};
    int32_t have_ref = 0;
    for (uint32_t i = 0; i < frame_count; ++i) {
        const uint8_t *e = table.data() + (size_t)i * 64u;
        VbrFrameInfo &f = v->frames[i];
        f.offset = rd64(e);
        f.bytes = rd64(e + 8);
        f.frame_type = rd32(e + 16);
        memcpy(f.index_min, e + 24, 12);
        memcpy(f.index_max, e + 36, 12);
        f.topology_hash = rd64(e + 48);
        if (f.offset > source->size || f.bytes > source->size - f.offset || f.bytes < 128) {
            vibrante_close(v);
            return NULL;
        }
        packet_bytes_total += f.bytes;
        /* Packet header (metadata): leaf count / brick bytes / world bbox. */
        core::FrameHeader fh;
        if (read_exact(v, f.offset, &fh, sizeof(fh)) != SAGE_OK ||
            fh.magic != core::kMagic || fh.frameIndex != i) {
            vibrante_close(v);
            return NULL;
        }
        f.leaf_count = fh.activeLeafCount[0];
        f.brick_bytes = fh.brickBytes;
        f.index_min[0] = fh.indexBBoxMin[0];
        f.index_min[1] = fh.indexBBoxMin[1];
        f.index_min[2] = fh.indexBBoxMin[2];
        f.index_max[0] = fh.indexBBoxMax[0];
        f.index_max[1] = fh.indexBBoxMax[1];
        f.index_max[2] = fh.indexBBoxMax[2];
        if (f.leaf_count) {
            if (!have_ref) {
                have_ref = 1;
                for (int k = 0; k < 3; ++k) {
                    ref_imin[k] = fh.indexBBoxMin[k];
                    ref_imax[k] = fh.indexBBoxMax[k];
                    ref_wmin[k] = fh.worldBBoxMin[k];
                    ref_wmax[k] = fh.worldBBoxMax[k];
                    union_min[k] = fh.indexBBoxMin[k];
                    union_max[k] = fh.indexBBoxMax[k];
                }
            } else {
                for (int k = 0; k < 3; ++k) {
                    if (fh.indexBBoxMin[k] < union_min[k]) union_min[k] = fh.indexBBoxMin[k];
                    if (fh.indexBBoxMax[k] > union_max[k]) union_max[k] = fh.indexBBoxMax[k];
                }
            }
        }
    }
    if (!have_ref) {
        vibrante_close(v);
        return NULL;
    }
    {
        double scale_sum = 0.0;
        for (int k = 0; k < 3; ++k) {
            const uint32_t ref_dim = (uint32_t)(ref_imax[k] - ref_imin[k] + 1);
            const float ext = ref_wmax[k] - ref_wmin[k];
            const uint32_t udim = (uint32_t)(union_max[k] - union_min[k] + 1);
            if (ref_dim == 0 || !std::isfinite(ext) || ext <= 0 || udim == 0 || udim > 8192) {
                vibrante_close(v);
                return NULL;
            }
            v->dims[k] = udim;
            v->index_ref[k] = (float)ref_imin[k];
            v->world_ref[k] = ref_wmin[k];
            scale_sum += (double)ext / ref_dim;
        }
        v->voxel = (float)(scale_sum / 3.0);
        if (!std::isfinite(v->voxel) || v->voxel < 1e-6f || v->voxel > 1e4f) {
            vibrante_close(v);
            return NULL;
        }
        for (int k = 0; k < 3; ++k) {
            v->info.dimensions[k] = v->dims[k];
            /* SAGE domain low corner; voxel centres sit at origin + (i + .5) * voxel. */
            v->info.origin[k] = v->world_ref[k] +
                                ((float)union_min[k] - v->index_ref[k]) * v->voxel -
                                0.5f * v->voxel;
        }
        v->info.voxel_size_m = v->voxel;
        v->info.mip_levels = 1;
    }
    uint64_t base = sizeof(VibrantVolume) + (uint64_t)frame_count * (sizeof(VbrFrameInfo) + 64u);
    v->base_bytes = base;
    v->info.allocated_bytes = base;
    if (base > v->budget) {
        vibrante_close(v);
        return NULL;
    }
    (void)packet_bytes_total;
    return v;
}

}  // namespace

extern "C" int32_t sage_volume_vibrant_available(void) { return 1; }

extern "C" const SageVolumePlaybackOps *sage_volume_vibrant_ops(void) {
    static const SageVolumePlaybackOps ops = {1,
                                              sizeof(SageVolumePlaybackOps),
                                              SAGE_VOLUME_VIBRANT,
                                              vibrante_open,
                                              vibrante_close,
                                              vibrante_seek,
                                              vibrante_sample,
                                              vibrante_info,
                                              vibrante_prepare,
                                              vibrante_commit};
    return &ops;
}

/* =========================================================================
 * Vulkan GPU renderer adapter (borrowed SageGpuDevice via sage_gpu_vk)
 * =========================================================================*/

struct SageVolumeVibrantGpu {
    SageGpuDevice *gpu = nullptr;
    SageVolumeVibrantGpuConfig cfg{};
    vibrant::vk::Context *ctx = nullptr;
    vibrant::vk::Atlas *atlas = nullptr;
    vibrant::vk::FrameStreamer *streamer = nullptr;
    vibrant::vk::Renderer *renderer = nullptr;
    core::SlotCache *cache = nullptr;
    uint32_t max_bricks = 0;
    uint32_t max_payload = 0;
    uint32_t full_w = 0, full_h = 0;
    uint32_t last_frame_index = 0;
    uint32_t last_volume_frame = kInvalidFrame;
    uint32_t uploads = 0, decodes = 0, frames_drawn = 0;
    uint64_t payload_counter = 0;
    uint64_t gpu_bytes = 0;
    SageVolumeVibrantGpuStats stats{};
    VkImage target_image = VK_NULL_HANDLE;
    bool target_inited = false;
};

namespace {

VibrantVolume *volume_impl(const SageVolumePlayer *player) {
    return static_cast<VibrantVolume *>(sage_volume_player_impl(player));
}

/* Ensures the player frame `frame` is parsed in the GPU slot; returns it. */
FrameSlot *gpu_frame_slot(const SageVolumePlayer *player, uint32_t frame) {
    VibrantVolume *v = volume_impl(player);
    if (!v || frame >= v->frame_count)
        return nullptr;
    FrameSlot *slot = v->slots + kSlotGpu;
    if (slot->frame != frame && load_frame(v, frame, kSlotGpu) != SAGE_OK)
        return nullptr;
    return slot;
}

void destroy_gpu_layers(SageVolumeVibrantGpu *g) {
    if (g->renderer) {
        g->renderer->destroy();
        g->renderer->~Renderer();
        sage_free(nullptr, g->renderer);
        g->renderer = nullptr;
    }
    if (g->streamer) {
        g->streamer->destroy();
        g->streamer->~FrameStreamer();
        sage_free(nullptr, g->streamer);
        g->streamer = nullptr;
    }
    if (g->atlas) {
        g->atlas->destroy();
        g->atlas->~Atlas();
        sage_free(nullptr, g->atlas);
        g->atlas = nullptr;
    }
    if (g->ctx) {
        g->ctx->~Context();
        sage_free(nullptr, g->ctx);
        g->ctx = nullptr;
    }
    if (g->cache) {
        g->cache->~SlotCache();
        sage_free(nullptr, g->cache);
        g->cache = nullptr;
    }
}

bool ensure_size(SageVolumeVibrantGpu *g, uint32_t w, uint32_t h) {
    if (g->renderer && g->full_w == w && g->full_h == h)
        return true;
    if (g->renderer) {
        g->renderer->destroy();
        g->renderer->~Renderer();
        sage_free(nullptr, g->renderer);
        g->renderer = nullptr;
    }
    g->full_w = w;
    g->full_h = h;
    vibrant::vk::RendererSpirv spv;
    spv.transmittance = sage_vibrant_transmittance_spv;
    spv.transmittanceWords = sizeof(sage_vibrant_transmittance_spv) / 4u;
    spv.raymarch = sage_vibrant_raymarch_spv;
    spv.raymarchWords = sizeof(sage_vibrant_raymarch_spv) / 4u;
    spv.temporal = sage_vibrant_temporal_spv;
    spv.temporalWords = sizeof(sage_vibrant_temporal_spv) / 4u;
    spv.upsample = sage_vibrant_upsample_spv;
    spv.upsampleWords = sizeof(sage_vibrant_upsample_spv) / 4u;
    g->renderer = new (sage_alloc(nullptr, sizeof(vibrant::vk::Renderer))) vibrant::vk::Renderer();
    if (!g->renderer->init(*g->ctx, *g->atlas, w, h, w / 2, h / 2, g->cfg.shadow_dim, &spv)) {
        g->renderer->~Renderer();
        sage_free(nullptr, g->renderer);
        g->renderer = nullptr;
        return false;
    }
    return true;
}

}  // namespace

extern "C" SageResult sage_volume_vibrant_gpu_config_default(SageVolumeVibrantGpuConfig *out,
                                                             const SageVolumePlayer *player) {
    if (!out)
        return SAGE_ERR_ARGUMENT;
    VibrantVolume *v = player ? volume_impl(player) : nullptr;
    *out = SageVolumeVibrantGpuConfig{};
    out->atlas_slots = 0;
    out->ring_payload_bytes = 0;
    out->shadow_dim = 64;
    out->sigma_scale = 0.12f;
    out->albedo = 0.9f;
    out->ambient = 0.12f;
    out->history_blend = 0.9f;
    out->memory_budget_bytes = v && v->budget ? v->budget : 64ull * 1024ull * 1024ull;
    return SAGE_OK;
}

extern "C" SageVolumeVibrantGpu *sage_volume_vibrant_gpu_create(
    SageGpuDevice *gpu, const SageVolumePlayer *player, const SageVolumeVibrantGpuConfig *config) {
    if (!gpu || !player || !volume_impl(player))
        return NULL;
    SageGpuInfo info;
    sage_gpu_device_info(gpu, &info);
    if (info.backend != SAGE_GPU_BACKEND_VULKAN)
        return NULL;
    SageVolumeVibrantGpuConfig cfg;
    if (config)
        cfg = *config;
    else if (sage_volume_vibrant_gpu_config_default(&cfg, player) != SAGE_OK)
        return NULL;
    if (!cfg.shadow_dim || cfg.shadow_dim > 256)
        cfg.shadow_dim = 64;
    if (!(cfg.sigma_scale > 0))
        cfg.sigma_scale = 0.12f;

    VibrantVolume *v = volume_impl(player);
    uint32_t max_bricks = 1, max_payload = 4;
    for (uint32_t i = 0; i < v->frame_count; ++i) {
        if (v->frames[i].leaf_count > max_bricks)
            max_bricks = v->frames[i].leaf_count;
        const uint32_t bytes = v->frames[i].leaf_count * v->frames[i].brick_bytes;
        if (bytes > max_payload)
            max_payload = bytes;
    }
    uint32_t slots = cfg.atlas_slots ? cfg.atlas_slots : max_bricks * 2u;
    if (slots > (1u << 20)) slots = 1u << 20;
    if ((uint64_t)slots * 512u * 2u > cfg.memory_budget_bytes && cfg.memory_budget_bytes)
        return NULL;

    void *mem = sage_calloc(nullptr, 1, sizeof(SageVolumeVibrantGpu));
    if (!mem)
        return NULL;
    SageVolumeVibrantGpu *g = new (mem) SageVolumeVibrantGpu();
    g->gpu = gpu;
    g->cfg = cfg;
    g->max_bricks = max_bricks;
    g->max_payload = cfg.ring_payload_bytes ? (uint32_t)(cfg.ring_payload_bytes > max_payload
                                                             ? cfg.ring_payload_bytes
                                                             : max_payload)
                                            : max_payload;

    SageGpuVkInteropInfo interop;
    if (sage_gpu_vk_get_interop_info(gpu, &interop) != SAGE_OK || !interop.instance ||
        !interop.physical_device || !interop.device || !interop.graphics_queue) {
        destroy_gpu_layers(g);
        sage_free(nullptr, g);
        return NULL;
    }
    g->ctx = new (sage_alloc(nullptr, sizeof(vibrant::vk::Context))) vibrant::vk::Context();
    if (!g->ctx->initExternal((VkInstance)interop.instance, (VkPhysicalDevice)interop.physical_device,
                              (VkDevice)interop.device, interop.queue_family_index,
                              (VkQueue)interop.graphics_queue)) {
        destroy_gpu_layers(g);
        sage_free(nullptr, g);
        return NULL;
    }
    g->atlas = new (sage_alloc(nullptr, sizeof(vibrant::vk::Atlas))) vibrant::vk::Atlas();
    if (!g->atlas->init(*g->ctx, slots)) {
        destroy_gpu_layers(g);
        sage_free(nullptr, g);
        return NULL;
    }
    g->streamer = new (sage_alloc(nullptr, sizeof(vibrant::vk::FrameStreamer))) vibrant::vk::FrameStreamer();
    /* One ring slot is enough: uploads and the march share SAGE's frame cmd. */
    if (!g->streamer->initFromSpirv(*g->ctx, *g->atlas, max_bricks, g->max_payload,
                                    sage_vibrant_haar_decode_spv,
                                    sizeof(sage_vibrant_haar_decode_spv) / 4u, 1)) {
        destroy_gpu_layers(g);
        sage_free(nullptr, g);
        return NULL;
    }
    g->cache = new (sage_alloc(nullptr, sizeof(core::SlotCache))) core::SlotCache(slots);
    {
        const VkDeviceSize atlas_bytes =
            (VkDeviceSize)g->atlas->dim() * g->atlas->dim() * g->atlas->dim() * 2u;
        g->gpu_bytes = atlas_bytes + (uint64_t)g->max_payload * 2u +
                       (uint64_t)max_bricks * (48u * 2u + 4u);
    }
    g->stats.atlas_slots = slots;
    g->stats.gpu_bytes = g->gpu_bytes;
    return g;
}

extern "C" void sage_volume_vibrant_gpu_destroy(SageVolumeVibrantGpu *g) {
    if (!g)
        return;
    destroy_gpu_layers(g);
    g->~SageVolumeVibrantGpu();
    sage_free(nullptr, g);
}

extern "C" SageResult sage_volume_vibrant_gpu_draw(SageVolumeVibrantGpu *g,
                                                   const SageVolumePlayer *player,
                                                   SageGpuTexture scene_depth, SageGpuTexture target,
                                                   const SageFluidRenderView *view) {
    if (!g || !player || !view || !target)
        return SAGE_ERR_ARGUMENT;
    VibrantVolume *v = volume_impl(player);
    if (!v || !v->info.ready)
        return SAGE_ERR_NOT_FOUND;
    if (view->width <= 0 || view->height <= 0)
        return SAGE_ERR_ARGUMENT;
    const uint32_t w = (uint32_t)view->width, h = (uint32_t)view->height;
    if (!ensure_size(g, w, h))
        return SAGE_ERR_RENDER;

    SageGpuVkInteropInfo interop;
    if (sage_gpu_vk_get_interop_info(g->gpu, &interop) != SAGE_OK || !interop.active_command_buffer)
        return SAGE_ERR_BUSY;
    VkCommandBuffer cmd = (VkCommandBuffer)interop.active_command_buffer;

    SageGpuVkTextureInteropInfo target_info;
    if (sage_gpu_vk_get_texture_interop(g->gpu, target, &target_info) != SAGE_OK ||
        target_info.vk_format != VK_FORMAT_R16G16B16A16_SFLOAT)
        return SAGE_ERR_ARGUMENT;

    /* Opaque scene depth clipping. */
    vibrant::vk::SceneDepthInput depth_in;
    const vibrant::vk::SceneDepthInput *depth_ptr = nullptr;
    if (scene_depth) {
        if (sage_gpu_texture_transition_for_sampling(g->gpu, scene_depth) != SAGE_OK)
            return SAGE_ERR_RENDER;
        SageGpuVkTextureInteropInfo depth_info;
        if (sage_gpu_vk_get_texture_interop(g->gpu, scene_depth, &depth_info) != SAGE_OK)
            return SAGE_ERR_RENDER;
        depth_in.view = (VkImageView)depth_info.image_view;
        depth_in.layout = (VkImageLayout)depth_info.current_layout;
        depth_ptr = &depth_in;
    }

    const uint32_t frame_index =
        v->info.frame_blend < 0.5f ? v->info.frame_a : v->info.frame_b;
    FrameSlot *slot = gpu_frame_slot(player, frame_index);
    if (!slot)
        return SAGE_ERR_RENDER;

    const VkImageLayout initial = g->target_inited ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                   : VK_IMAGE_LAYOUT_UNDEFINED;
    if (!slot->leaf_count) {
        /* Empty frame (fully faded volume): clear the composite target. */
        g->ctx->recordImageBarrier(cmd, (VkImage)target_info.image, initial,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   g->target_inited ? VK_ACCESS_SHADER_READ_BIT : 0,
                                   VK_ACCESS_TRANSFER_WRITE_BIT,
                                   g->target_inited ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                    : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkClearColorValue clear{};
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, (VkImage)target_info.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
        g->ctx->recordImageBarrier(cmd, (VkImage)target_info.image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        g->target_inited = true;
        g->target_image = (VkImage)target_info.image;
        g->last_volume_frame = frame_index;
        ++g->frames_drawn;
        g->stats.frame_index = frame_index;
        g->stats.leaf_count = 0;
        g->stats.frames_drawn = g->frames_drawn;
        return SAGE_OK;
    }

    /* --- stream upload + atlas decode into SAGE's frame command buffer --- */
    const uint32_t ring = 0;
    for (uint32_t b = 0; b < slot->leaf_count; ++b) {
        const uint64_t key = core::SlotCache::key(frame_index, b);
        slot->descs[b].brickSlot = g->cache->acquire(key);
    }
    std::vector<uint32_t> requests(slot->leaf_count);
    for (uint32_t b = 0; b < slot->leaf_count; ++b)
        requests[b] = b;
    g->streamer->recordUpload(cmd, ring, slot->payload, slot->payload_bytes, slot->descs,
                              slot->leaf_count);
    g->streamer->recordDecode(cmd, ring, requests.data(), slot->leaf_count);
    /* Hash-identical topology (temporally coherent frames) is reused without upload. */
    (void)g->streamer->uploadTopology(slot->topology, slot->topology_bytes,
                                      v->frames[frame_index].topology_hash);
    ++g->uploads;
    ++g->decodes;
    g->payload_counter += slot->payload_bytes;

    /* --- render params (index space; world->index is a uniform affine map) --- */
    vibrant::vk::RenderParams p{};
    float cam_index[3];
    world_to_index(v, view->camera_position, cam_index);
    auto fill_cam = [&](vibrant::vk::RenderCamera &c, const float pos[3]) {
        c.origin[0] = pos[0]; c.origin[1] = pos[1]; c.origin[2] = pos[2];
        c.tanFov = tanf(view->fov_y_radians * 0.5f);
        c.right[0] = view->camera_right[0];
        c.right[1] = view->camera_right[1];
        c.right[2] = view->camera_right[2];
        c.aspect = view->aspect > 0 ? view->aspect : (float)w / (float)h;
        c.up[0] = view->camera_up[0]; c.up[1] = view->camera_up[1]; c.up[2] = view->camera_up[2];
        c.jitterX = 0.0f; c.jitterY = 0.0f;
        c.forward[0] = view->camera_forward[0];
        c.forward[1] = view->camera_forward[1];
        c.forward[2] = view->camera_forward[2];
    };
    fill_cam(p.cur, cam_index);
    fill_cam(p.prev, cam_index);
    const core::FrameHeader *fh = slot->header;
    p.aabbMin[0] = (float)fh->indexBBoxMin[0];
    p.aabbMin[1] = (float)fh->indexBBoxMin[1];
    p.aabbMin[2] = (float)fh->indexBBoxMin[2];
    p.aabbMax[0] = (float)fh->indexBBoxMax[0];
    p.aabbMax[1] = (float)fh->indexBBoxMax[1];
    p.aabbMax[2] = (float)fh->indexBBoxMax[2];
    p.sigmaScale = g->cfg.sigma_scale * v->voxel;
    p.albedo = g->cfg.albedo;
    float ld[3] = {-view->sun_direction[0], -view->sun_direction[1], -view->sun_direction[2]};
    float ll = sqrtf(ld[0] * ld[0] + ld[1] * ld[1] + ld[2] * ld[2]);
    if (ll > 1e-6f) { ld[0] /= ll; ld[1] /= ll; ld[2] /= ll; } else { ld[1] = 1; }
    p.lightDir[0] = ld[0]; p.lightDir[1] = ld[1]; p.lightDir[2] = ld[2];
    p.ambient = g->cfg.ambient;
    for (int k = 0; k < 3; ++k)
        p.lightColor[k] = view->sun_color[k] * (view->sun_intensity > 0 ? view->sun_intensity : 1.0f);
    /* Deterministic export: reset history on discontinuous scrubs. */
    const bool history_ok = g->frames_drawn > 0 && g->last_volume_frame != kInvalidFrame &&
                            (g->last_volume_frame + 1 == frame_index ||
                             g->last_volume_frame == frame_index);
    p.historyBlend = history_ok ? g->cfg.history_blend : 0.0f;
    const float se[3] = {(float)(fh->indexBBoxMax[0] - fh->indexBBoxMin[0] + 2),
                         (float)(fh->indexBBoxMax[1] - fh->indexBBoxMin[1] + 2),
                         (float)(fh->indexBBoxMax[2] - fh->indexBBoxMin[2] + 2)};
    p.shadowOrigin[0] = p.aabbMin[0];
    p.shadowOrigin[1] = p.aabbMin[1];
    p.shadowOrigin[2] = p.aabbMin[2];
    p.shadowExtent = se[0] > se[1] ? (se[0] > se[2] ? se[0] : se[2]) : (se[1] > se[2] ? se[1] : se[2]);
    p.halfRes[0] = w / 2; p.halfRes[1] = h / 2;
    p.fullRes[0] = w; p.fullRes[1] = h;
    p.shadowDim = g->cfg.shadow_dim;
    p.historyValid = history_ok ? 1u : 0u;
    p.frameIndex = g->last_frame_index;
    p.shadowMaxDist = p.shadowExtent;
    p.ds = 1.0f;
    p.tHitEps = 1e-4f;
    p.maxDist = 8192.0f;
    p.sceneDepthEnabled = scene_depth ? 1.0f : 0.0f;
    p.sceneNear = view->near_plane * 1.0f / v->voxel;
    p.sceneFar = view->far_plane * 1.0f / v->voxel;

    /* Target layout: SAGE treats its sampled textures as SHADER_READ_ONLY; on the
     * first write the freshly created image is still UNDEFINED. */
    g->ctx->recordImageBarrier(cmd, (VkImage)target_info.image, initial, VK_IMAGE_LAYOUT_GENERAL,
                               g->target_inited ? VK_ACCESS_SHADER_READ_BIT : 0,
                               VK_ACCESS_SHADER_WRITE_BIT,
                               g->target_inited ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    g->renderer->recordFrame(cmd, g->streamer->topology(), g->streamer->ringDescs(ring), p,
                             depth_ptr, (VkImageView)target_info.image_view);
    g->ctx->recordImageBarrier(cmd, (VkImage)target_info.image, VK_IMAGE_LAYOUT_GENERAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    g->target_inited = true;
    g->target_image = (VkImage)target_info.image;
    g->last_frame_index += 1;
    g->last_volume_frame = frame_index;
    ++g->frames_drawn;
    g->stats.frame_index = frame_index;
    g->stats.leaf_count = slot->leaf_count;
    g->stats.uploads = g->uploads;
    g->stats.decodes = g->decodes;
    g->stats.frames_drawn = g->frames_drawn;
    g->stats.payload_bytes = g->payload_counter;
    g->stats.gpu_bytes = g->gpu_bytes;
    return SAGE_OK;
}

extern "C" void sage_volume_vibrant_gpu_get_stats(const SageVolumeVibrantGpu *g,
                                                  SageVolumeVibrantGpuStats *out) {
    if (!out)
        return;
    *out = g ? g->stats : SageVolumeVibrantGpuStats{};
}
