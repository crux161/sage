/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_volume.h"
#include "sage/sage_field.h"
#include "lz4.h"
#include "sage_volume_format.h"
#include "sage_volume_internal.h"
#include "sage_volume_vibrant.h"
#define XXH_INLINE_ALL
#include "xxhash.h"
#include <limits.h>
#include <math.h>
#include <stddef.h>
#define INVALID_FRAME UINT32_MAX
typedef struct Frame {
    uint64_t offset;
    uint32_t packed, raw, bricks, hash;
    uint64_t reserved;
} Frame;
typedef struct Slot {
    uint8_t *bytes;
    uint32_t frame;
} Slot;
typedef struct OpenVolume {
    SageAllocator alloc;
    SageVolumeSource source;
    SageVolumeInfo info;
    SageFieldQuality quality;
    Frame *directory;
    Slot slots[4];
    uint8_t *packed;
    uint32_t active[2], pending_active[2];
    SageVolumeInfo pending_info;
    float density_step, temp_step;
    uint32_t brick_size;
} OpenVolume;
static void open_close(void *raw) {
    OpenVolume *v = raw;
    if (!v)
        return;
    SageAllocator a = v->alloc;
    for (int i = 0; i < 4; ++i)
        sage_free(&a, v->slots[i].bytes);
    sage_free(&a, v->packed);
    sage_free(&a, v->directory);
    sage_free(&a, v);
}
static SageResult read_exact(OpenVolume *v, uint64_t offset, void *dst, size_t n) {
    if (offset > v->source.size || n > v->source.size - offset)
        return SAGE_ERR_ARGUMENT;
    SageResult r = v->source.read(v->source.context, offset, dst, n);
    if (r == SAGE_OK)
        v->info.source_bytes_read += n;
    return r;
}
static void *open_create(const SageVolumeConfig *cfg, const SageVolumeSource *source,
                         const SageAllocator *a) {
    uint8_t h[SV_HEADER];
    if (source->size < SV_HEADER || source->read(source->context, 0, h, sizeof(h)) != SAGE_OK ||
        memcmp(h, "SAGEVDB1", 8) || sv_u32(h + 8) != 1 ||
        (sv_u32(h + 12) != 1 && sv_u32(h + 12) != 2) || sv_u64(h + 72) != 0)
        return NULL;
    uint32_t header_hash = sv_u32(h + 68);
    sv_w32(h + 68, 0);
    if (XXH32(h, sizeof(h), 0) != header_hash)
        return NULL;
    SageVolumeInfo info = {0};
    for (int k = 0; k < 3; ++k) {
        info.dimensions[k] = sv_u32(h + 16 + 4 * k);
        info.origin[k] = sv_f32(h + 44 + 4 * k);
        if (!info.dimensions[k] || info.dimensions[k] > SV_MAX_DIM || !isfinite(info.origin[k]) ||
            fabsf(info.origin[k]) > 1e6f)
            return NULL;
    }
    info.frame_count = sv_u32(h + 28);
    info.frames_per_second = sv_f32(h + 32);
    info.voxel_size_m = sv_f32(h + 56);
    info.mip_levels = sv_u32(h + 60);
    float ds = sv_f32(h + 36), ts = sv_f32(h + 40);
    if (sv_u32(h + 12) == 2 && (ds != 1 || ts != 1))
        return NULL;
    if (!info.frame_count || info.frame_count > SV_MAX_FRAMES || !info.mip_levels ||
        info.mip_levels > SV_MAX_MIPS || !isfinite(info.frames_per_second) ||
        info.frames_per_second <= 0 || info.frames_per_second > 1000 ||
        !isfinite(info.voxel_size_m) || info.voxel_size_m < 1e-6f || info.voxel_size_m > 1e4f ||
        !isfinite(ds) || ds <= 0 || ds > 1e6f || !isfinite(ts) || ts <= 0 || ts > 1e6f)
        return NULL;
    uint32_t max_dim = info.dimensions[0];
    for (int k = 1; k < 3; ++k)
        if (info.dimensions[k] > max_dim)
            max_dim = info.dimensions[k];
    uint32_t max_mips = 1;
    while (max_dim > 1) {
        max_dim = (max_dim + 1) / 2;
        ++max_mips;
    }
    if (info.mip_levels > max_mips)
        return NULL;
    uint64_t directory_bytes = (uint64_t)info.frame_count * SV_DIRECTORY;
    uint64_t base_bytes = sizeof(OpenVolume) + (uint64_t)info.frame_count * sizeof(Frame);
    /* The wire directory uses the persistent frame allocation as staging. */
    if (sizeof(Frame) < SV_DIRECTORY || directory_bytes > source->size - SV_HEADER ||
        base_bytes > cfg->memory_budget_bytes)
        return NULL;
    OpenVolume *v = sage_calloc(a, 1, sizeof(*v));
    if (!v)
        return NULL;
    v->alloc = *a;
    v->quality = sage_field_quality_default();
    v->source = *source;
    v->info = info;
    v->info.source_bytes_read = SV_HEADER;
    v->brick_size = sv_u32(h + 12) == 2 ? SV_BRICK_FP16 : SV_BRICK;
    v->density_step = ds;
    v->temp_step = ts;
    v->directory = sage_alloc(a, (size_t)info.frame_count * sizeof(Frame));
    if (!v->directory) {
        open_close(v);
        return NULL;
    }
    uint8_t *directory = (uint8_t *)v->directory;
    if (read_exact(v, SV_HEADER, directory, (size_t)directory_bytes) != SAGE_OK ||
        XXH32(directory, (size_t)directory_bytes, 0) != sv_u32(h + 64)) {
        open_close(v);
        return NULL;
    }
    uint32_t max_raw = 1, max_packed = 1, max_bricks = 0;
    for (uint32_t m = 0; m < info.mip_levels; ++m)
        max_bricks += sv_bricks(info.dimensions, m);
    uint64_t end = SV_HEADER + directory_bytes;
    /* Decode backwards because the in-memory record may have trailing padding. */
    for (uint32_t i = info.frame_count; i > 0; --i) {
        const uint8_t *p = directory + (i - 1) * SV_DIRECTORY;
        Frame f = {0};
        f.offset = sv_u64(p);
        f.packed = sv_u32(p + 8);
        f.raw = sv_u32(p + 12);
        f.bricks = sv_u32(p + 16);
        f.hash = sv_u32(p + 20);
        if (sv_u64(p + 24) || f.offset > source->size || f.packed > source->size - f.offset ||
            f.bricks > max_bricks || f.raw != (uint64_t)f.bricks * v->brick_size ||
            f.packed > (uint32_t)LZ4_compressBound((int)f.raw) || (!f.packed && f.raw)) {
            open_close(v);
            return NULL;
        }
        if (f.raw > max_raw)
            max_raw = f.raw;
        if (f.packed > max_packed)
            max_packed = f.packed;
        v->directory[i - 1] = f;
    }
    for (uint32_t i = 0; i < info.frame_count; ++i) {
        Frame *f = v->directory + i;
        if (f->offset != end) {
            open_close(v);
            return NULL;
        }
        end = f->offset + f->packed;
    }
    if (end != source->size) {
        open_close(v);
        return NULL;
    }
    uint64_t bytes = base_bytes + (uint64_t)max_raw * 4 + max_packed;
    if (bytes > cfg->memory_budget_bytes) {
        open_close(v);
        return NULL;
    }
    v->info.allocated_bytes = bytes;
    v->packed = sage_alloc(a, max_packed);
    for (int i = 0; i < 4; ++i) {
        v->slots[i].bytes = sage_alloc(a, max_raw);
        v->slots[i].frame = INVALID_FRAME;
    }
    if (!v->packed || !v->slots[0].bytes || !v->slots[1].bytes || !v->slots[2].bytes ||
        !v->slots[3].bytes) {
        open_close(v);
        return NULL;
    }
    return v;
}
static SageResult load_frame(OpenVolume *v, uint32_t slot, uint32_t frame) {
    Frame *f = v->directory + frame;
    Slot *s = v->slots + slot;
    s->frame = INVALID_FRAME;
    if (f->packed) {
        SageResult r = read_exact(v, f->offset, v->packed, f->packed);
        if (r != SAGE_OK)
            return r;
        if (LZ4_decompress_safe((const char *)v->packed, (char *)s->bytes, (int)f->packed,
                                (int)f->raw) != (int)f->raw)
            return SAGE_ERR_ARGUMENT;
    }
    if (XXH32(s->bytes, f->raw, 0) != f->hash)
        return SAGE_ERR_ARGUMENT;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < f->bricks; ++i) {
        uint8_t *b = s->bytes + (size_t)i * v->brick_size;
        uint32_t key = sv_u32(b), mip = key >> 24, idx = key & 0xffffffu;
        if (sv_u32(b + 4) || mip >= v->info.mip_levels ||
            idx >= sv_bricks(v->info.dimensions, mip) || (i && key <= previous))
            return SAGE_ERR_ARGUMENT;
        if (v->brick_size == SV_BRICK_FP16) {
            for (uint32_t j = 8; j < SV_BRICK_FP16; j += 2) {
                uint32_t h = b[j] | ((uint32_t)b[j + 1] << 8);
                if ((h & 0x8000u) || (h & 0x7c00u) == 0x7c00u)
                    return SAGE_ERR_ARGUMENT;
            }
        }
        previous = key;
    }
    s->frame = frame;
    ++v->info.frame_loads;
    return SAGE_OK;
}
static SageResult prepare_seek(void *raw, double seconds, int32_t loop) {
    OpenVolume *v = raw;
    double frame = seconds * v->info.frames_per_second;
    uint32_t ids[2], selected[2] = {INVALID_FRAME, INVALID_FRAME};
    float blend;
    if (loop) {
        frame = fmod(frame, (double)v->info.frame_count);
    } else
        frame = fmin(frame, (double)(v->info.frame_count - 1));
    ids[0] = (uint32_t)floor(frame);
    ids[1] = ids[0] + 1;
    if (ids[1] >= v->info.frame_count)
        ids[1] = loop ? 0 : ids[0];
    blend = (float)(frame - ids[0]);
    if (blend == 0)
        ids[1] = ids[0];
    for (int k = 0; k < 2; ++k)
        for (uint32_t j = 0; j < 4; ++j)
            if (v->slots[j].frame == ids[k]) {
                selected[k] = j;
                break;
            }
    for (int k = 0; k < 2; ++k) {
        if (selected[k] != INVALID_FRAME)
            continue;
        if (k == 1 && ids[1] == ids[0]) {
            selected[1] = selected[0];
            continue;
        }
        for (uint32_t j = 0; j < 4; ++j) {
            if (v->info.ready && (j == v->active[0] || j == v->active[1]))
                continue;
            if (j == selected[0] || j == selected[1])
                continue;
            selected[k] = j;
            break;
        }
        if (selected[k] == INVALID_FRAME)
            return SAGE_ERR_BUSY;
        SageResult r = load_frame(v, selected[k], ids[k]);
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
static void commit_seek(OpenVolume *v) {
    v->active[0] = v->pending_active[0];
    v->active[1] = v->pending_active[1];
    v->info = v->pending_info;
}
static SageResult open_seek(void *raw, double seconds, int32_t loop) {
    SageResult r = prepare_seek(raw, seconds, loop);
    if (r == SAGE_OK)
        commit_seek(raw);
    return r;
}

static SageVolumeSample voxel(const OpenVolume *v, uint32_t slot, uint32_t mip, int x, int y,
                              int z) {
    SageVolumeSample result = {0};
    uint32_t dims[3];
    for (int k = 0; k < 3; ++k)
        dims[k] = sv_dim(v->info.dimensions[k], mip);
    if (x < 0 || y < 0 || z < 0 || (uint32_t)x >= dims[0] || (uint32_t)y >= dims[1] ||
        (uint32_t)z >= dims[2])
        return result;
    uint32_t key = (mip << 24) | (((uint32_t)z / 8 * ((dims[1] + 7) / 8) + (uint32_t)y / 8) *
                                      ((dims[0] + 7) / 8) +
                                  (uint32_t)x / 8);
    const Slot *s = v->slots + slot;
    uint32_t lo = 0, hi = v->directory[s->frame].bricks;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t found = sv_u32(s->bytes + (size_t)mid * v->brick_size);
        if (found < key)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == v->directory[s->frame].bricks)
        return result;
    const uint8_t *b = s->bytes + (size_t)lo * v->brick_size;
    if (sv_u32(b) != key)
        return result;
    uint32_t cell = ((uint32_t)z % 8 * 64 + (uint32_t)y % 8 * 8 + (uint32_t)x % 8);
    if (v->brick_size == SV_BRICK_FP16) {
        result.density = sv_half_read(b + 8 + 4 * cell);
        result.temperature_k = sv_half_read(b + 10 + 4 * cell);
    } else {
        result.density = b[8 + 2 * cell] * v->density_step;
        result.temperature_k = b[9 + 2 * cell] * v->temp_step;
    }
    return result;
}
typedef struct VolumeFieldFetch { const OpenVolume *volume; uint32_t mip; } VolumeFieldFetch;
static float volume_field_fetch(void *context,int32_t x,int32_t y,int32_t z,uint32_t c) {
    const VolumeFieldFetch *f=(const VolumeFieldFetch*)context;
    const OpenVolume *v=f->volume;
    SageVolumeSample a=voxel(v,v->active[0],f->mip,x,y,z),b=voxel(v,v->active[1],f->mip,x,y,z);
    float av=c?a.temperature_k:a.density,bv=c?b.temperature_k:b.density;
    return av+(bv-av)*v->info.frame_blend;
}
static SageResult open_sample(const void *raw,const float pos[3],uint32_t mip,SageVolumeSample *out) {
    const OpenVolume *v=(const OpenVolume*)raw;
    SageFieldView field; VolumeFieldFetch fetch; float sampled[2]; SageResult result;
    if(!v->info.ready)return SAGE_ERR_BUSY;
    if(mip>=v->info.mip_levels)return SAGE_ERR_ARGUMENT;
    memset(&field,0,sizeof(field)); field.components=2; field.fetch=volume_field_fetch;
    fetch.volume=v; fetch.mip=mip; field.context=&fetch; field.boundary=SAGE_FIELD_ZERO;
    for(int k=0;k<3;++k) {
        field.dims[k]=sv_dim(v->info.dimensions[k],mip);
        field.spacing[k]=v->info.voxel_size_m*(float)(1u<<mip);
        field.origin[k]=v->info.origin[k]+.5f*field.spacing[k];
    }
    result=sage_field_sample(&field,pos,v->quality.interpolation,1,sampled,NULL);
    if(result==SAGE_OK) { out->density=sampled[0]; out->temperature_k=sampled[1]; }
    return result;
}
static void open_info(const void *raw, SageVolumeInfo *out) {
    *out = ((const OpenVolume *)raw)->info;
}
/* Dense voxel-centre export: walks active bricks directly (no per-voxel
 * binary search) and applies the same temporal blend as open_sample. */
static SageResult open_copy_dense(const OpenVolume *v, uint32_t mip, SageVolumeSample *out,
                                  size_t count) {
    uint32_t dims[3], grid[3], total = 1;
    if (!v->info.ready)
        return SAGE_ERR_BUSY;
    if (mip >= v->info.mip_levels)
        return SAGE_ERR_ARGUMENT;
    for (int k = 0; k < 3; ++k) {
        dims[k] = sv_dim(v->info.dimensions[k], mip);
        grid[k] = (dims[k] + 7) / 8;
        total *= dims[k];
    }
    if (count < total)
        return SAGE_ERR_LIMIT;
    memset(out, 0, (size_t)total * sizeof(*out));
    for (int frame = 0; frame < 2; ++frame) {
        float temporal = frame ? v->info.frame_blend : 1 - v->info.frame_blend;
        if (temporal == 0)
            continue;
        const Slot *s = v->slots + v->active[frame];
        const uint8_t *bytes = s->bytes;
        uint32_t bricks = v->directory[s->frame].bricks;
        for (uint32_t i = 0; i < bricks; ++i) {
            const uint8_t *b = bytes + (size_t)i * v->brick_size;
            uint32_t key = sv_u32(b), key_mip = key >> 24, idx = key & 0xffffffu;
            uint32_t bx, by, bz;
            if (key_mip != mip)
                continue;
            bx = idx % grid[0];
            by = (idx / grid[0]) % grid[1];
            bz = idx / (grid[0] * grid[1]);
            for (uint32_t z = 0; z < 8; ++z) {
                uint32_t zz = bz * 8 + z;
                if (zz >= dims[2])
                    break;
                for (uint32_t y = 0; y < 8; ++y) {
                    uint32_t yy = by * 8 + y;
                    if (yy >= dims[1])
                        break;
                    for (uint32_t x = 0; x < 8; ++x) {
                        uint32_t xx = bx * 8 + x, cell = z * 64 + y * 8 + x;
                        float density, temperature;
                        if (xx >= dims[0])
                            break;
                        if (v->brick_size == SV_BRICK_FP16) {
                            density = sv_half_read(b + 8 + 4 * cell);
                            temperature = sv_half_read(b + 10 + 4 * cell);
                        } else {
                            density = b[8 + 2 * cell] * v->density_step;
                            temperature = b[9 + 2 * cell] * v->temp_step;
                        }
                        {
                            SageVolumeSample *dst =
                                out + ((size_t)zz * dims[1] + yy) * dims[0] + xx;
                            dst->density += temporal * density;
                            dst->temperature_k += temporal * temperature;
                        }
                    }
                }
            }
        }
    }
    return SAGE_OK;
}
static const SageVolumePlaybackOps builtin = {1,
                                              sizeof(SageVolumePlaybackOps),
                                              SAGE_VOLUME_OPEN,
                                              open_create,
                                              open_close,
                                              open_seek,
                                              open_sample,
                                              open_info,
                                              NULL,
                                              NULL};
static SageVolumePlaybackOps plugins[8];
static uint32_t plugin_count;
struct SageVolumePlayer {
    SageAllocator alloc;
    SageVolumePlaybackOps ops;
    void *impl;
    const SageVfs *vfs;
    uint64_t offset, size;
    char path[512];
    SageJobPool *jobs;
    uint64_t token;
    double request_time;
    int32_t pending, request_loop;
    SageResult request_result;
    SageVolumeInfo snapshot;
};
static const SageVolumePlaybackOps *find_ops(SageVolumeBackend backend) {
    if (backend == SAGE_VOLUME_OPEN)
        return &builtin;
    if (backend == SAGE_VOLUME_VIBRANT)
        return sage_volume_vibrant_ops();
    for (uint32_t i = 0; i < plugin_count; ++i)
        if (plugins[i].backend == backend)
            return plugins + i;
    return NULL;
}
SageResult sage_volume_register_backend(const SageVolumePlaybackOps *o) {
    size_t base = offsetof(SageVolumePlaybackOps, prepare);
    if (!o || o->abi_version != 1 || o->struct_size < base || o->struct_size > sizeof(*o) ||
        o->backend <= SAGE_VOLUME_OPEN || !o->open || !o->close || !o->seek || !o->sample ||
        !o->info)
        return SAGE_ERR_ARGUMENT;
    if (find_ops(o->backend))
        return SAGE_ERR_BUSY;
    if (plugin_count == 8)
        return SAGE_ERR_LIMIT;
    memset(&plugins[plugin_count], 0, sizeof(plugins[plugin_count]));
    memcpy(&plugins[plugin_count], o, o->struct_size);
    ++plugin_count;
    return SAGE_OK;
}
int32_t sage_volume_backend_available(SageVolumeBackend b) { return find_ops(b) != NULL; }
/* Auto selection retries only after the builtin SAGEVDB1 open has rejected the
 * source, so portable caches keep the exact metadata-only read contract. */
static int32_t source_is_vbr(SageVolumeSource *source) {
    uint8_t magic[4];
    if (!sage_volume_vibrant_available() || source->size < 4)
        return 0;
    return source->read(source->context, 0, magic, sizeof(magic)) == SAGE_OK &&
           !memcmp(magic, "VBR1", 4);
}
static int32_t vfs_is_vbr(const SageVfs *vfs, const char *path, uint64_t offset, uint64_t size) {
    uint8_t magic[4];
    size_t got = 0;
    if (!sage_volume_vibrant_available() || size < 4)
        return 0;
    return sage_vfs_read_range(vfs, path, (size_t)offset, magic, sizeof(magic), &got) == SAGE_OK &&
           got == sizeof(magic) && !memcmp(magic, "VBR1", 4);
}
SageVolumeConfig sage_volume_config_default(void) {
    SageVolumeConfig c = {SAGE_VOLUME_OPEN, 32u * 1024u * 1024u};
    return c;
}
static SageVolumePlayer *player_create(const SageVolumeConfig *config, const SageAllocator *alloc,
                                       SageVolumeConfig *out) {
    *out = config ? *config : sage_volume_config_default();
    const SageVolumePlaybackOps *o = find_ops(out->backend);
    if (!o || out->memory_budget_bytes <= sizeof(SageVolumePlayer))
        return NULL;
    SageAllocator a = alloc ? *alloc : sage_allocator_default();
    SageVolumePlayer *p = sage_calloc(&a, 1, sizeof(*p));
    if (!p)
        return NULL;
    p->alloc = a;
    p->ops = *o;
    out->memory_budget_bytes -= sizeof(*p);
    return p;
}
static SageVolumePlayer *open_with_backend(const SageVolumeConfig *requested,
                                           SageVolumeBackend backend, const SageAllocator *a,
                                           const SageVolumeSource *source) {
    SageVolumeConfig cfg = requested ? *requested : sage_volume_config_default();
    SageVolumePlayer *p;
    cfg.backend = backend;
    p = player_create(&cfg, a, &cfg);
    if (!p)
        return NULL;
    p->impl = p->ops.open(&cfg, source, &p->alloc);
    if (!p->impl) {
        sage_free(&p->alloc, p);
        return NULL;
    }
    return p;
}
SageVolumePlayer *sage_volume_open(const SageVolumeConfig *c, const SageVolumeSource *s,
                                   const SageAllocator *a) {
    SageVolumeBackend requested;
    SageVolumePlayer *p;
    if (!s || !s->read)
        return NULL;
    requested = c ? c->backend : SAGE_VOLUME_OPEN;
    p = open_with_backend(c, requested, a, s);
    if (!p && requested == SAGE_VOLUME_OPEN && source_is_vbr((SageVolumeSource *)s))
        p = open_with_backend(c, SAGE_VOLUME_VIBRANT, a, s);
    return p;
}
static SageResult vfs_read(void *raw, uint64_t off, void *dst, size_t n) {
    SageVolumePlayer *p = raw;
    if (off > p->size || n > p->size - off)
        return SAGE_ERR_ARGUMENT;
    size_t got = 0;
    SageResult r = sage_vfs_read_range(p->vfs, p->path, (size_t)(p->offset + off), dst, n, &got);
    return r == SAGE_OK && got != n ? SAGE_ERR_ARGUMENT : r;
}
SageVolumePlayer *sage_volume_open_vfs(const SageVolumeConfig *c, const SageVfs *vfs,
                                       const char *path, uint64_t off, uint64_t size,
                                       const SageAllocator *a) {
    SageVolumeConfig cfg;
    SageVolumePlayer *p;
    SageVolumeSource source;
    size_t file_size = 0;
    if (!vfs || !path || strlen(path) >= 512)
        return NULL;
    if (sage_vfs_size(vfs, path, &file_size) != SAGE_OK || off > file_size)
        return NULL;
    if (!size)
        size = file_size - off;
    if (size > file_size - off)
        return NULL;
    cfg = c ? *c : sage_volume_config_default();
    p = player_create(&cfg, a, &cfg);
    if (!p)
        return NULL;
    p->vfs = vfs;
    p->offset = off;
    p->size = size;
    memcpy(p->path, path, strlen(path) + 1);
    source.context = p;
    source.size = size;
    source.read = vfs_read;
    p->impl = p->ops.open(&cfg, &source, &p->alloc);
    if (!p->impl) {
        sage_free(&p->alloc, p);
        if (cfg.backend == SAGE_VOLUME_OPEN && vfs_is_vbr(vfs, path, off, size)) {
            SageVolumeConfig retry = c ? *c : sage_volume_config_default();
            retry.backend = SAGE_VOLUME_VIBRANT;
            return sage_volume_open_vfs(&retry, vfs, path, off, size, a);
        }
        return NULL;
    }
    return p;
}
SageVolumePlayer *sage_volume_open_asset(const SageVolumeConfig *c, const SageAssetManager *assets,
                                         const char *path, const SageAllocator *a) {
    SageAssetVolumeLocation loc;
    if (sage_asset_volume_location(assets, path, &loc) != SAGE_OK)
        return NULL;
    return sage_volume_open_vfs(c, loc.vfs, loc.path, loc.offset, loc.size, a);
}
void sage_volume_close(SageVolumePlayer *p) {
    if (p) {
        if (p->pending)
            sage_jobs_wait(p->jobs, p->token);
        p->ops.close(p->impl);
        SageAllocator a = p->alloc;
        sage_free(&a, p);
    }
}
SageResult sage_volume_seek(SageVolumePlayer *p, double seconds, int32_t loop) {
    if (!p || !isfinite(seconds) || seconds < 0 || seconds > 1e12)
        return SAGE_ERR_ARGUMENT;
    if (p->pending)
        return SAGE_ERR_BUSY;
    return p->ops.seek(p->impl, seconds, loop);
}
static void seek_worker(uint32_t begin, uint32_t end, uint32_t worker, void *raw) {
    (void)begin;
    (void)end;
    (void)worker;
    SageVolumePlayer *p = raw;
    if (p->ops.backend == SAGE_VOLUME_OPEN)
        p->request_result = prepare_seek(p->impl, p->request_time, p->request_loop);
    else
        p->request_result = p->ops.prepare(p->impl, p->request_time, p->request_loop);
}
SageResult sage_volume_seek_async(SageVolumePlayer *p, double seconds, int32_t loop,
                                  SageJobPool *jobs) {
    if (!p || !jobs || !isfinite(seconds) || seconds < 0 || seconds > 1e12)
        return SAGE_ERR_ARGUMENT;
    if (p->ops.backend != SAGE_VOLUME_OPEN && !(p->ops.prepare && p->ops.commit))
        return SAGE_ERR_NOT_FOUND;
    if (p->pending)
        return SAGE_ERR_BUSY;
    sage_volume_info(p, &p->snapshot);
    p->request_time = seconds;
    p->request_loop = loop;
    p->jobs = jobs;
    p->pending = 1;
    SageResult r = sage_jobs_dispatch(jobs, seek_worker, p, &p->token);
    if (r != SAGE_OK)
        p->pending = 0;
    return r;
}
SageResult sage_volume_poll(SageVolumePlayer *p) {
    if (!p)
        return SAGE_ERR_ARGUMENT;
    if (!p->pending)
        return SAGE_OK;
    SageResult r = sage_jobs_poll(p->jobs, p->token);
    if (r != SAGE_OK)
        return r;
    p->pending = 0;
    if (p->request_result == SAGE_OK) {
        if (p->ops.backend == SAGE_VOLUME_OPEN)
            commit_seek(p->impl);
        else
            (void)p->ops.commit(p->impl);
    }
    return p->request_result;
}
SageResult sage_volume_wait(SageVolumePlayer *p) {
    if (!p)
        return SAGE_ERR_ARGUMENT;
    if (!p->pending)
        return SAGE_OK;
    SageResult r = sage_jobs_wait(p->jobs, p->token);
    if (r != SAGE_OK)
        return r;
    p->pending = 0;
    if (p->request_result == SAGE_OK) {
        if (p->ops.backend == SAGE_VOLUME_OPEN)
            commit_seek(p->impl);
        else
            (void)p->ops.commit(p->impl);
    }
    return p->request_result;
}
SageResult sage_volume_sample(const SageVolumePlayer *p, const float pos[3], uint32_t mip,
                              SageVolumeSample *out) {
    if (!p || !pos || !out || !isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]))
        return SAGE_ERR_ARGUMENT;
    return p->ops.sample(p->impl, pos, mip, out);
}
SageResult sage_volume_copy_dense(const SageVolumePlayer *p, uint32_t mip, SageVolumeSample *out,
                                  size_t count) {
    SageVolumeInfo info;
    uint32_t dims[3], total = 1, z, y, x;
    if (!p || !out)
        return SAGE_ERR_ARGUMENT;
    p->ops.info(p->impl, &info);
    if (!info.ready)
        return SAGE_ERR_BUSY;
    if (mip >= info.mip_levels)
        return SAGE_ERR_ARGUMENT;
    for (int k = 0; k < 3; ++k) {
        dims[k] = sv_dim(info.dimensions[k], mip);
        total *= dims[k];
    }
    if (count < total)
        return SAGE_ERR_LIMIT;
    if (p->ops.backend == SAGE_VOLUME_OPEN)
        return open_copy_dense(p->impl, mip, out, count);
    /* Plugin backends expose only point sampling; export at voxel centres. */
    memset(out, 0, (size_t)total * sizeof(*out));
    for (z = 0; z < dims[2]; ++z)
        for (y = 0; y < dims[1]; ++y)
            for (x = 0; x < dims[0]; ++x) {
                float pos[3];
                SageVolumeSample sample;
                SageResult r;
                for (int k = 0; k < 3; ++k) {
                    float index = (k == 0 ? x : k == 1 ? y : z) + .5f;
                    pos[k] = info.origin[k] + index * info.voxel_size_m * (float)(1u << mip);
                }
                r = p->ops.sample(p->impl, pos, mip, &sample);
                if (r != SAGE_OK)
                    return r;
                out[((size_t)z * dims[1] + y) * dims[0] + x] = sample;
            }
    return SAGE_OK;
}
void sage_volume_info(const SageVolumePlayer *p, SageVolumeInfo *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
        if (p) {
            if (p->pending) {
                *out = p->snapshot;
                return;
            }
            p->ops.info(p->impl, out);
            out->allocated_bytes += sizeof(*p);
        }
    }
}
SageVolumeBackend sage_volume_player_backend(const SageVolumePlayer *p) {
    return p ? p->ops.backend : SAGE_VOLUME_OPEN;
}
void *sage_volume_player_impl(const SageVolumePlayer *p) { return p ? p->impl : NULL; }

/* M30 streamed field metadata. Old plugin backends retain their own sampling. */
SageResult sage_volume_set_field_quality(SageVolumePlayer *p,const SageFieldQuality *q) {
    if(!p || sage_field_quality_validate(q)!=SAGE_OK)return SAGE_ERR_ARGUMENT;
    if(p->pending)return SAGE_ERR_BUSY;
    if(p->ops.backend!=SAGE_VOLUME_OPEN)return SAGE_ERR_UNSUPPORTED;
    ((OpenVolume*)p->impl)->quality=*q; return SAGE_OK;
}
SageResult sage_volume_get_field_quality(const SageVolumePlayer *p,SageFieldQuality *out) {
    if(!p || !out)return SAGE_ERR_ARGUMENT;
    if(p->ops.backend!=SAGE_VOLUME_OPEN)return SAGE_ERR_UNSUPPORTED;
    *out=((const OpenVolume*)p->impl)->quality; return SAGE_OK;
}
