/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Isolated host-only Zstd compressor/decompressor wrapper for libsage_pack.
 * Built with symbol localization so its internal ZSTD/FSE/HUF/ERR symbols
 * never collide with runtime libsage_zstd_dec.a when both libsage_asset and
 * libsage_pack are linked into the same process.
 */
#include <stddef.h>

#define ZSTD_DISABLE_ASM 1
#include "zstd.c"

size_t sage_zstd_host_compress_bound(size_t src_size) {
    return ZSTD_compressBound(src_size);
}

size_t sage_zstd_host_compress(void* dst, size_t dst_cap,
                               const void* src, size_t src_size,
                               int level) {
    return ZSTD_compress(dst, dst_cap, src, src_size, level);
}

size_t sage_zstd_host_decompress(void* dst, size_t dst_cap,
                                 const void* src, size_t src_size) {
    return ZSTD_decompress(dst, dst_cap, src, src_size);
}

unsigned sage_zstd_host_is_error(size_t code) {
    return ZSTD_isError(code);
}
