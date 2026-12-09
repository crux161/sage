/* SPDX-License-Identifier: Apache-2.0 */
/* Private little-endian SAGEVDB1 wire helpers shared by compiler and reader. */
#ifndef SAGE_VOLUME_FORMAT_H
#define SAGE_VOLUME_FORMAT_H
#include <stdint.h>
#include <string.h>
#define SV_HEADER 80u
#define SV_DIRECTORY 32u
#define SV_BRICK 1032u
#define SV_BRICK_FP16 2056u
#define SV_MAX_DIM 256u
#define SV_MAX_FRAMES 65536u
#define SV_MAX_MIPS 9u
/* Nonnegative finite binary16. Callers validate sign/range before conversion.
 */
static inline float sv_half_read(const uint8_t *p) {
    uint32_t h = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    uint32_t exponent = (h >> 10) & 31, mantissa = h & 1023;
    if (!exponent)
        return (float)mantissa * 0x1p-24f;
    uint32_t bits = ((exponent + 112) << 23) | (mantissa << 13);
    float value;
    memcpy(&value, &bits, 4);
    return value;
}
static inline void sv_half_write(uint8_t *p, float value) {
    uint32_t bits;
    memcpy(&bits, &value, 4);
    uint32_t exponent = (bits >> 23) & 255, mantissa = bits & 0x7fffff, h = 0;
    if (exponent >= 113) {
        h = ((exponent - 112) << 10) | (mantissa >> 13);
        uint32_t remainder = mantissa & 8191;
        if (remainder > 4096 || (remainder == 4096 && (h & 1)))
            ++h;
    } else if (exponent >= 102) {
        uint32_t shift = 126 - exponent;
        mantissa |= 0x800000;
        h = mantissa >> shift;
        uint32_t remainder = mantissa & ((1u << shift) - 1);
        uint32_t halfway = 1u << (shift - 1);
        if (remainder > halfway || (remainder == halfway && (h & 1)))
            ++h;
    }
    p[0] = (uint8_t)h;
    p[1] = (uint8_t)(h >> 8);
}
static inline uint32_t sv_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t sv_u64(const uint8_t *p) {
    return sv_u32(p) | ((uint64_t)sv_u32(p + 4) << 32);
}
static inline float sv_f32(const uint8_t *p) {
    uint32_t u = sv_u32(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static inline void sv_w32(uint8_t *p, uint32_t u) {
    for (int k = 0; k < 4; ++k)
        p[k] = (uint8_t)(u >> (8 * k));
}
static inline void sv_w64(uint8_t *p, uint64_t u) {
    sv_w32(p, (uint32_t)u);
    sv_w32(p + 4, (uint32_t)(u >> 32));
}
static inline void sv_wf(uint8_t *p, float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    sv_w32(p, u);
}
static inline uint32_t sv_dim(uint32_t d, uint32_t mip) { return (d + ((1u << mip) - 1u)) >> mip; }
static inline uint32_t sv_bricks(const uint32_t d[3], uint32_t mip) {
    return ((sv_dim(d[0], mip) + 7) / 8) * ((sv_dim(d[1], mip) + 7) / 8) *
           ((sv_dim(d[2], mip) + 7) / 8);
}
#endif
