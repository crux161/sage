/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/pack.h"
#include <string.h>

static uint16_t rd16(const unsigned char* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8u);
}
static uint32_t rd32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}
static uint64_t rd64(const unsigned char* p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i) v |= (uint64_t)p[i] << (8u * i);
    return v;
}
static void wr16(unsigned char* p, uint16_t v) {
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8u) & 0xFFu);
}
static void wr32(unsigned char* p, uint32_t v) {
    for (unsigned i = 0; i < 4u; ++i) p[i] = (unsigned char)((v >> (8u * i)) & 0xFFu);
}
static void wr64(unsigned char* p, uint64_t v) {
    for (unsigned i = 0; i < 8u; ++i) p[i] = (unsigned char)((v >> (8u * i)) & 0xFFu);
}

static uint64_t fnv1a_bytes(const void* data, size_t len) {
    const unsigned char* b = (const unsigned char*)data;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < len; ++i) {
        h ^= b[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

uint32_t waka_crc32(const void* data, size_t size) {
    const unsigned char* b = (const unsigned char*)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= b[i];
        for (int bit = 0; bit < 8; ++bit) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1u) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

/* Exact byte sizes matching SagePack2Header (64), SagePack2Entry (48), SagePack2Chunk (24). */
#define PACK2_HEADER_SIZE 64u
#define PACK2_ENTRY_SIZE 48u
#define PACK2_CHUNK_SIZE 24u

int waka_pack_view_open(const void* data, size_t size, WakaPackView* out) {
    if (!data || !out || size < PACK2_HEADER_SIZE) return 1;
    const unsigned char* b = (const unsigned char*)data;
    if (memcmp(b, WAKA_PACK2_MAGIC, 8u) != 0) return 1;
    uint32_t version = rd32(b + 8u);
    uint32_t flags = rd32(b + 12u);
    uint64_t archive_id = rd64(b + 16u);
    uint32_t toc_offset = rd32(b + 24u);
    uint32_t toc_bytes = rd32(b + 28u);
    uint64_t trailer_offset = rd64(b + 32u);
    uint32_t trailer_bytes = rd32(b + 40u);
    uint32_t entry_count = rd32(b + 44u);
    uint32_t chunk_count = rd32(b + 48u);
    uint64_t total_size = rd64(b + 56u);

    if (version != WAKA_PACK2_VERSION || total_size > size) return 1;
    uint64_t expected_toc = (uint64_t)entry_count * 8u + (uint64_t)entry_count * PACK2_ENTRY_SIZE +
                            (uint64_t)chunk_count * PACK2_CHUNK_SIZE;
    if (toc_offset < PACK2_HEADER_SIZE || toc_bytes < expected_toc ||
        (uint64_t)toc_offset + toc_bytes > size) return 1;
    if ((flags & WAKA_PACK2_FLAG_HAS_TRAILER) != 0u && trailer_bytes > 0u) {
        if (trailer_offset > size || trailer_bytes > size - trailer_offset) return 1;
    }

    out->base = b;
    out->size = size;
    out->entry_count = entry_count;
    out->chunk_count = chunk_count;
    out->toc_offset = toc_offset;
    out->trailer_offset = trailer_offset;
    out->trailer_bytes = trailer_bytes;
    out->flags = flags;
    out->archive_id = archive_id;
    return 0;
}

uint32_t waka_pack_view_count(const WakaPackView* view) {
    return view ? view->entry_count : 0u;
}

static void read_trailer_info(const WakaPackView* v, uint32_t index,
                              const char** out_path, uint64_t* out_lo, uint64_t* out_hi) {
    *out_path = NULL;
    *out_lo = 0u;
    *out_hi = 0u;
    if (!(v->flags & WAKA_PACK2_FLAG_HAS_TRAILER) || v->trailer_bytes < 12u) return;
    const unsigned char* tr = v->base + v->trailer_offset;
    size_t tr_sz = v->trailer_bytes;
    uint32_t magic = rd32(tr);
    if (magic != WAKA_PACK2_TRAILER_MAGIC) return;
    uint32_t count = rd32(tr + 4u);
    if (count != v->entry_count || index >= count) return;
    size_t offs_end = 8u + (size_t)count * 4u;
    if (offs_end + 4u > tr_sz) return;
    uint32_t guid_off = rd32(tr + offs_end);
    size_t pool_start = offs_end + 4u;
    if (guid_off < pool_start || guid_off > tr_sz) return;
    size_t pool_len = (size_t)guid_off - pool_start;

    uint32_t str_off = rd32(tr + 8u + (size_t)index * 4u);
    if (str_off < pool_len) {
        /* Confirm NUL termination within pool bounds. */
        const char* s = (const char*)(tr + pool_start + str_off);
        size_t rem = pool_len - str_off;
        if (memchr(s, '\0', rem) != NULL) *out_path = s;
    }
    size_t gpos = (size_t)guid_off + (size_t)index * 16u;
    if (gpos + 16u <= tr_sz) {
        *out_lo = rd64(tr + gpos);
        *out_hi = rd64(tr + gpos + 8u);
    }
}

int waka_pack_view_entry(const WakaPackView* v, uint32_t index, WakaPackEntryView* out) {
    if (!v || !out || index >= v->entry_count) return 1;
    memset(out, 0, sizeof(*out));
    const unsigned char* hashes = v->base + v->toc_offset;
    const unsigned char* entries = hashes + (size_t)v->entry_count * 8u;
    const unsigned char* chunks = entries + (size_t)v->entry_count * PACK2_ENTRY_SIZE;

    out->path_hash = rd64(hashes + (size_t)index * 8u);
    const unsigned char* e = entries + (size_t)index * PACK2_ENTRY_SIZE;
    out->asset_type = rd32(e + 0u);
    uint32_t first_chunk = rd32(e + 8u);
    uint32_t chunk_count = rd32(e + 12u);
    uint32_t virt_size = rd32(e + 24u);

    if (chunk_count > 0u) {
        if (chunk_count != 1u || first_chunk >= v->chunk_count) return 1;
        const unsigned char* ch = chunks + (size_t)first_chunk * PACK2_CHUNK_SIZE;
        uint64_t file_off = rd64(ch + 0u);
        uint32_t comp_sz = rd32(ch + 8u);
        uint32_t uncomp_sz = rd32(ch + 12u);
        uint16_t codec = rd16(ch + 16u);
        if (codec != 0u || comp_sz != uncomp_sz || uncomp_sz != virt_size) return 1;
        if (file_off > v->size || comp_sz > v->size - file_off) return 1;
        out->payload = v->base + file_off;
        out->payload_size = uncomp_sz;
    }

    read_trailer_info(v, index, &out->virtual_path, &out->guid_lo, &out->guid_hi);
    return 0;
}

int waka_pack_view_find_path(const WakaPackView* v, const char* vpath, WakaPackEntryView* out) {
    if (!v || !vpath || !out) return 1;
    for (uint32_t i = 0; i < v->entry_count; ++i) {
        WakaPackEntryView ev;
        if (waka_pack_view_entry(v, i, &ev) == 0 && ev.virtual_path && strcmp(ev.virtual_path, vpath) == 0) {
            *out = ev;
            return 0;
        }
    }
    return 1;
}

int waka_pack_view_find_guid(const WakaPackView* v, uint64_t guid_lo, uint64_t guid_hi, WakaPackEntryView* out) {
    if (!v || !out) return 1;
    for (uint32_t i = 0; i < v->entry_count; ++i) {
        WakaPackEntryView ev;
        if (waka_pack_view_entry(v, i, &ev) == 0 && ev.guid_lo == guid_lo && ev.guid_hi == guid_hi) {
            *out = ev;
            return 0;
        }
    }
    return 1;
}

static size_t align_up_sz(size_t v, size_t a) { return (v + a - 1u) & ~(a - 1u); }

int waka_pack_build_memory(
    const WakaHostOps* host,
    const WakaPackBuildItem* items,
    size_t item_count,
    int write_trailer,
    unsigned char** out_bytes,
    size_t* out_size)
{
    if (!host || !host->alloc || !host->free || !out_bytes || !out_size) return 1;
    if (item_count > 0u && !items) return 1;
    *out_bytes = NULL;
    *out_size = 0u;

    /* Canonical ordering by path_hash (tie-break by virtual_path) for byte-identical builds. */
    size_t* order = NULL;
    uint64_t* hashes = NULL;
    if (item_count > 0u) {
        order = (size_t*)host->alloc(item_count * sizeof(size_t), host->user);
        hashes = (uint64_t*)host->alloc(item_count * sizeof(uint64_t), host->user);
        if (!order || !hashes) {
            if (order) host->free(order, host->user);
            if (hashes) host->free(hashes, host->user);
            return 1;
        }
        for (size_t i = 0; i < item_count; ++i) {
            if (!items[i].virtual_path || !items[i].virtual_path[0]) {
                host->free(order, host->user); host->free(hashes, host->user);
                return 1;
            }
            order[i] = i;
            hashes[i] = fnv1a_bytes(items[i].virtual_path, strlen(items[i].virtual_path));
        }
        for (size_t i = 1; i < item_count; ++i) {
            size_t key = order[i], j = i;
            while (j > 0 && (hashes[order[j - 1]] > hashes[key] ||
                             (hashes[order[j - 1]] == hashes[key] &&
                              strcmp(items[order[j - 1]].virtual_path, items[key].virtual_path) > 0))) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = key;
        }
    }

    size_t chunk_count = 0u;
    size_t data_bytes = 0u;
    size_t str_pool_bytes = 0u;
    for (size_t i = 0; i < item_count; ++i) {
        const WakaPackBuildItem* it = &items[order[i]];
        if (it->payload_size > 0u) {
            chunk_count++;
            data_bytes += it->payload_size;
        }
        str_pool_bytes += strlen(it->virtual_path) + 1u;
    }

    uint32_t toc_offset = PACK2_HEADER_SIZE;
    uint32_t toc_bytes = (uint32_t)(item_count * 8u + item_count * PACK2_ENTRY_SIZE + chunk_count * PACK2_CHUNK_SIZE);
    size_t data_base = align_up_sz((size_t)toc_offset + toc_bytes, WAKA_PACK2_PAGE_ALIGN);
    size_t after_data = align_up_sz(data_base + data_bytes, 16u);

    size_t trailer_bytes = 0u;
    uint32_t guid_table_off = 0u;
    if (write_trailer && item_count > 0u) {
        guid_table_off = (uint32_t)(8u + item_count * 4u + 4u + str_pool_bytes);
        trailer_bytes = (size_t)guid_table_off + item_count * 16u;
    }
    size_t total_size = after_data + trailer_bytes;

    unsigned char* buf = (unsigned char*)host->alloc(total_size, host->user);
    if (!buf) {
        if (order) host->free(order, host->user);
        if (hashes) host->free(hashes, host->user);
        return 1;
    }
    memset(buf, 0, total_size);

    unsigned char* hptr = buf + toc_offset;
    unsigned char* eptr = hptr + item_count * 8u;
    unsigned char* cptr = eptr + item_count * PACK2_ENTRY_SIZE;
    size_t dcur = data_base;
    uint32_t cidx = 0u;

    for (size_t i = 0; i < item_count; ++i) {
        const WakaPackBuildItem* it = &items[order[i]];
        wr64(hptr + i * 8u, hashes[order[i]]);
        unsigned char* e = eptr + i * PACK2_ENTRY_SIZE;
        wr32(e + 0u, it->asset_type);
        wr32(e + 4u, 0u);
        if (it->payload_size > 0u) {
            wr32(e + 8u, cidx);
            wr32(e + 12u, 1u);
            wr32(e + 24u, (uint32_t)it->payload_size);
            wr64(e + 32u, fnv1a_bytes(it->payload, it->payload_size));
            unsigned char* ch = cptr + (size_t)cidx * PACK2_CHUNK_SIZE;
            wr64(ch + 0u, (uint64_t)dcur);
            wr32(ch + 8u, (uint32_t)it->payload_size);
            wr32(ch + 12u, (uint32_t)it->payload_size);
            wr16(ch + 16u, 0u); /* COMP_NONE */
            wr16(ch + 18u, 0u);
            wr32(ch + 20u, waka_crc32(it->payload, it->payload_size));
            memcpy(buf + dcur, it->payload, it->payload_size);
            dcur += it->payload_size;
            cidx++;
        }
    }

    if (trailer_bytes > 0u) {
        unsigned char* tr = buf + after_data;
        wr32(tr + 0u, WAKA_PACK2_TRAILER_MAGIC);
        wr32(tr + 4u, (uint32_t)item_count);
        size_t pool_start = 8u + item_count * 4u + 4u;
        wr32(tr + 8u + item_count * 4u, guid_table_off);
        size_t pcur = 0u;
        for (size_t i = 0; i < item_count; ++i) {
            const WakaPackBuildItem* it = &items[order[i]];
            size_t len = strlen(it->virtual_path) + 1u;
            wr32(tr + 8u + i * 4u, (uint32_t)pcur);
            memcpy(tr + pool_start + pcur, it->virtual_path, len);
            pcur += len;
            wr64(tr + guid_table_off + i * 16u, it->guid_lo);
            wr64(tr + guid_table_off + i * 16u + 8u, it->guid_hi);
        }
    }

    uint64_t archive_id = item_count ? fnv1a_bytes(eptr, item_count * PACK2_ENTRY_SIZE) : 0u;
    memcpy(buf + 0u, WAKA_PACK2_MAGIC, 8u);
    wr32(buf + 8u, WAKA_PACK2_VERSION);
    wr32(buf + 12u, trailer_bytes ? WAKA_PACK2_FLAG_HAS_TRAILER : 0u);
    wr64(buf + 16u, archive_id);
    wr32(buf + 24u, toc_offset);
    wr32(buf + 28u, toc_bytes);
    wr64(buf + 32u, trailer_bytes ? (uint64_t)after_data : 0u);
    wr32(buf + 40u, (uint32_t)trailer_bytes);
    wr32(buf + 44u, (uint32_t)item_count);
    wr32(buf + 48u, (uint32_t)chunk_count);
    wr32(buf + 52u, WAKA_PACK2_PAGE_ALIGN);
    wr64(buf + 56u, (uint64_t)total_size);

    if (order) host->free(order, host->user);
    if (hashes) host->free(hashes, host->user);
    *out_bytes = buf;
    *out_size = total_size;
    return 0;
}
