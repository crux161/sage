/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_volume_pack.h"
#include "lz4.h"
#include "sage_volume_format.h"
#define XXH_INLINE_ALL
#include "xxhash.h"
#include <limits.h>
#include <math.h>
#define MAX_OUTPUT ((size_t)1024u * 1024u * 1024u)
static uint8_t quantize(float value, float maximum) {
    return (uint8_t)floorf(fminf(value / maximum, 1) * 255 + .5f);
}
SageResult sage_volume_compile(const SageVolumeBuildDesc *d, const SageAllocator *allocator,
                               uint8_t **out, size_t *size) {
    if (out)
        *out = NULL;
    if (size)
        *size = 0;
    if (!d || !out || !size || !d->read_frame || !d->frame_count ||
        (d->encoding != SAGE_VOLUME_ENCODING_UINT8 && d->encoding != SAGE_VOLUME_ENCODING_FP16) ||
        (d->encoding == SAGE_VOLUME_ENCODING_FP16 &&
         (d->density_max > 65504 || d->temperature_max_k > 65504)) ||
        d->frame_count > SV_MAX_FRAMES || !d->mip_levels || d->mip_levels > SV_MAX_MIPS ||
        !isfinite(d->frames_per_second) || d->frames_per_second <= 0 ||
        d->frames_per_second > 1000 || !isfinite(d->voxel_size_m) || d->voxel_size_m < 1e-6f ||
        d->voxel_size_m > 1e4f || !isfinite(d->density_max) || d->density_max < 1e-6f ||
        d->density_max > 1e6f || !isfinite(d->temperature_max_k) || d->temperature_max_k < 1e-6f ||
        d->temperature_max_k > 1e6f)
        return SAGE_ERR_ARGUMENT;
    uint32_t brick_size = d->encoding == SAGE_VOLUME_ENCODING_FP16 ? SV_BRICK_FP16 : SV_BRICK;
    size_t cells = 1;
    uint32_t max_dim = 0, max_bricks = 0;
    for (int k = 0; k < 3; ++k) {
        if (!d->dimensions[k] || d->dimensions[k] > SV_MAX_DIM || !isfinite(d->origin[k]) ||
            fabsf(d->origin[k]) > 1e6f)
            return SAGE_ERR_ARGUMENT;
        cells *= d->dimensions[k];
        if (d->dimensions[k] > max_dim)
            max_dim = d->dimensions[k];
    }
    uint32_t max_mips = 1;
    while (max_dim > 1) {
        max_dim = (max_dim + 1) / 2;
        ++max_mips;
    }
    if (d->mip_levels > max_mips)
        return SAGE_ERR_ARGUMENT;
    for (uint32_t m = 0; m < d->mip_levels; ++m)
        max_bricks += sv_bricks(d->dimensions, m);
    SageAllocator a = allocator ? *allocator : sage_allocator_default();
    SageResult result = SAGE_ERR_NOMEM;
    SageVolumeSample *dense = sage_alloc(&a, cells * sizeof(*dense));
    SageVolumeSample *down = sage_alloc(&a, cells * sizeof(*down));
    uint8_t *raw = sage_alloc(&a, (size_t)max_bricks * brick_size);
    size_t metadata = SV_HEADER + (size_t)d->frame_count * SV_DIRECTORY, capacity = metadata,
           used = metadata;
    uint8_t *bytes = sage_calloc(&a, capacity, 1);
    if (!dense || !down || !raw || !bytes)
        goto done;
    for (uint32_t frame = 0; frame < d->frame_count; ++frame) {
        result = d->read_frame(d->context, frame, dense, cells);
        if (result != SAGE_OK)
            goto done;
        for (size_t i = 0; i < cells; ++i)
            if (!isfinite(dense[i].density) || dense[i].density < 0 ||
                !isfinite(dense[i].temperature_k) || dense[i].temperature_k < 0) {
                result = SAGE_ERR_ARGUMENT;
                goto done;
            }
        SageVolumeSample *current = dense;
        SageVolumeSample *next = down;
        uint32_t dims[3];
        memcpy(dims, d->dimensions, sizeof(dims));
        uint32_t bricks = 0;
        for (uint32_t mip = 0; mip < d->mip_levels; ++mip) {
            uint32_t nx = (dims[0] + 7) / 8, ny = (dims[1] + 7) / 8, nz = (dims[2] + 7) / 8;
            for (uint32_t bz = 0; bz < nz; ++bz)
                for (uint32_t by = 0; by < ny; ++by)
                    for (uint32_t bx = 0; bx < nx; ++bx) {
                        uint8_t *b = raw + (size_t)bricks * brick_size;
                        memset(b, 0, brick_size);
                        sv_w32(b, (mip << 24) | ((bz * ny + by) * nx + bx));
                        int active = 0;
                        for (uint32_t z = 0; z < 8; ++z)
                            for (uint32_t y = 0; y < 8; ++y)
                                for (uint32_t x = 0; x < 8; ++x) {
                                    uint32_t xx = bx * 8 + x, yy = by * 8 + y, zz = bz * 8 + z;
                                    if (xx >= dims[0] || yy >= dims[1] || zz >= dims[2])
                                        continue;
                                    SageVolumeSample s =
                                        current[((size_t)zz * dims[1] + yy) * dims[0] + xx];
                                    uint32_t cell = z * 64 + y * 8 + x;
                                    if (d->encoding == SAGE_VOLUME_ENCODING_FP16) {
                                        uint8_t *dst = b + 8 + cell * 4;
                                        sv_half_write(dst, fminf(s.density, d->density_max));
                                        sv_half_write(dst + 2,
                                                      fminf(s.temperature_k, d->temperature_max_k));
                                        active |= dst[0] | dst[1] | dst[2] | dst[3];
                                    } else {
                                        b[8 + cell * 2] = quantize(s.density, d->density_max);
                                        b[9 + cell * 2] =
                                            quantize(s.temperature_k, d->temperature_max_k);
                                        active |= b[8 + cell * 2] | b[9 + cell * 2];
                                    }
                                }
                        if (active)
                            ++bricks;
                    }
            if (mip + 1 < d->mip_levels) {
                uint32_t nd[3];
                for (int k = 0; k < 3; ++k)
                    nd[k] = (dims[k] + 1) / 2;
                for (uint32_t z = 0; z < nd[2]; ++z)
                    for (uint32_t y = 0; y < nd[1]; ++y)
                        for (uint32_t x = 0; x < nd[0]; ++x) {
                            double density = 0, energy = 0, temp = 0;
                            for (uint32_t dz = 0; dz < 2; ++dz)
                                for (uint32_t dy = 0; dy < 2; ++dy)
                                    for (uint32_t dx = 0; dx < 2; ++dx) {
                                        uint32_t xx = 2 * x + dx, yy = 2 * y + dy, zz = 2 * z + dz;
                                        if (xx >= dims[0] || yy >= dims[1] || zz >= dims[2])
                                            continue;
                                        SageVolumeSample s =
                                            current[((size_t)zz * dims[1] + yy) * dims[0] + xx];
                                        density += s.density;
                                        energy += (double)s.density * s.temperature_k;
                                        temp += s.temperature_k;
                                    }
                            SageVolumeSample *s = next + ((size_t)z * nd[1] + y) * nd[0] + x;
                            s->density = (float)(density / 8);
                            s->temperature_k = (float)(density > 0 ? energy / density : temp / 8);
                        }
                SageVolumeSample *swap = current;
                current = next;
                next = swap;
                memcpy(dims, nd, sizeof(dims));
            }
        }
        uint32_t raw_size = bricks * brick_size;
        int bound = raw_size ? LZ4_compressBound((int)raw_size) : 0;
        if ((size_t)bound > MAX_OUTPUT - used) {
            result = SAGE_ERR_LIMIT;
            goto done;
        }
        if (used + (size_t)bound > capacity) {
            size_t grown = capacity;
            while (grown < used + (size_t)bound) {
                if (grown > MAX_OUTPUT / 2) {
                    grown = MAX_OUTPUT;
                    break;
                }
                grown *= 2;
            }
            void *p = sage_realloc(&a, bytes, grown);
            if (!p) {
                result = SAGE_ERR_NOMEM;
                goto done;
            }
            bytes = p;
            capacity = grown;
        }
        int packed = raw_size ? LZ4_compress_default((const char *)raw, (char *)bytes + used,
                                                     (int)raw_size, bound)
                              : 0;
        if (raw_size && !packed) {
            result = SAGE_ERR_LIMIT;
            goto done;
        }
        uint8_t *entry = bytes + SV_HEADER + (size_t)frame * SV_DIRECTORY;
        sv_w64(entry, used);
        sv_w32(entry + 8, (uint32_t)packed);
        sv_w32(entry + 12, raw_size);
        sv_w32(entry + 16, bricks);
        sv_w32(entry + 20, XXH32(raw, raw_size, 0));
        used += (size_t)packed;
    }
    memcpy(bytes, "SAGEVDB1", 8);
    sv_w32(bytes + 8, 1);
    sv_w32(bytes + 12, d->encoding == SAGE_VOLUME_ENCODING_FP16 ? 2 : 1);
    for (int k = 0; k < 3; ++k) {
        sv_w32(bytes + 16 + 4 * k, d->dimensions[k]);
        sv_wf(bytes + 44 + 4 * k, d->origin[k]);
    }
    sv_w32(bytes + 28, d->frame_count);
    sv_wf(bytes + 32, d->frames_per_second);
    sv_wf(bytes + 36, d->encoding == SAGE_VOLUME_ENCODING_FP16 ? 1 : d->density_max / 255);
    sv_wf(bytes + 40, d->encoding == SAGE_VOLUME_ENCODING_FP16 ? 1 : d->temperature_max_k / 255);
    sv_wf(bytes + 56, d->voxel_size_m);
    sv_w32(bytes + 60, d->mip_levels);
    sv_w32(bytes + 64, XXH32(bytes + SV_HEADER, metadata - SV_HEADER, 0));
    sv_w32(bytes + 68, XXH32(bytes, SV_HEADER, 0));
    *out = bytes;
    *size = used;
    bytes = NULL;
    result = SAGE_OK;
done:
    sage_free(&a, dense);
    sage_free(&a, down);
    sage_free(&a, raw);
    sage_free(&a, bytes);
    return result;
}
