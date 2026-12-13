/* SPDX-License-Identifier: Apache-2.0 */
#include "sage/sage_field.h"
#include <limits.h>
#include <math.h>
#include <string.h>

SageFieldQuality sage_field_quality_default(void) {
    SageFieldQuality q;
    memset(&q, 0, sizeof(q));
    q.abi_version = SAGE_FIELD_ABI_VERSION;
    q.recipe = SAGE_FIELD_VALUE_WORLEY_V1;
    q.collision_error_voxels = 1;
    q.memory_budget_bytes = 128u * 1024u * 1024u;
    q.noise_scale_m = 1;
    q.noise_time_scale_s = 1;
    return q;
}
SageResult sage_field_quality_validate(const SageFieldQuality *q) {
    if (!q || q->abi_version != SAGE_FIELD_ABI_VERSION || (uint32_t)q->interpolation > 1 ||
        q->recipe < SAGE_FIELD_VALUE_WORLEY_V1 || q->recipe > SAGE_FIELD_GRADIENT_PERLIN_V2 ||
        !isfinite(q->collision_error_voxels) || q->collision_error_voxels < 0 ||
        !q->memory_budget_bytes || !isfinite(q->noise_amplitude) || q->noise_amplitude < 0 ||
        !isfinite(q->noise_scale_m) || q->noise_scale_m < 1e-5f ||
        !isfinite(q->noise_time_scale_s) || q->noise_time_scale_s < 1e-5f || q->noise_period > 4096)
        return SAGE_ERR_ARGUMENT;
    return SAGE_OK;
}
static void fld_put32(unsigned char *p, uint32_t x) {
    int i;
    for (i = 0; i < 4; ++i)
        p[i] = (unsigned char)(x >> (8 * i));
}
static uint32_t fld_get32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void fld_putf(unsigned char *p, float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    fld_put32(p, x);
}
static float fld_getf(const unsigned char *p) {
    uint32_t x = fld_get32(p);
    float f;
    memcpy(&f, &x, 4);
    return f;
}
SageResult sage_field_settings_write(const SageFieldQuality *q, void *bytes, size_t n) {
    unsigned char *p = (unsigned char *)bytes;
    if (!p || n != SAGE_FIELD_SETTINGS_BYTES || sage_field_quality_validate(q) != SAGE_OK)
        return SAGE_ERR_ARGUMENT;
    memset(p, 0, n);
    memcpy(p, "SAGEFLD1", 8);
    fld_put32(p + 8, q->abi_version);
    fld_put32(p + 12, q->interpolation);
    fld_put32(p + 16, q->recipe);
    fld_put32(p + 20, q->seed);
    fld_putf(p + 24, q->collision_error_voxels);
    fld_put32(p + 32, (uint32_t)q->memory_budget_bytes);
    fld_put32(p + 36, (uint32_t)(q->memory_budget_bytes >> 32));
    fld_putf(p + 40, q->noise_amplitude);
    fld_putf(p + 44, q->noise_scale_m);
    fld_putf(p + 48, q->noise_time_scale_s);
    fld_put32(p + 52, q->noise_period);
    return SAGE_OK;
}
SageResult sage_field_settings_read(const void *bytes, size_t n, SageFieldQuality *out) {
    const unsigned char *p = (const unsigned char *)bytes;
    SageFieldQuality q = sage_field_quality_default();
    if (!p || !out || n != SAGE_FIELD_SETTINGS_BYTES || memcmp(p, "SAGEFLD1", 8) ||
        fld_get32(p + 28))
        return SAGE_ERR_ARGUMENT;
    q.abi_version = fld_get32(p + 8);
    q.interpolation = (SageFieldInterpolation)fld_get32(p + 12);
    q.recipe = (SageFieldRecipe)fld_get32(p + 16);
    q.seed = fld_get32(p + 20);
    q.collision_error_voxels = fld_getf(p + 24);
    q.memory_budget_bytes = fld_get32(p + 32) | ((uint64_t)fld_get32(p + 36) << 32);
    q.noise_amplitude = fld_getf(p + 40);
    q.noise_scale_m = fld_getf(p + 44);
    q.noise_time_scale_s = fld_getf(p + 48);
    q.noise_period = fld_get32(p + 52);
    if (sage_field_quality_validate(&q) != SAGE_OK)
        return SAGE_ERR_ARGUMENT;
    *out = q;
    return SAGE_OK;
}
uint32_t sage_field_halo_radius(SageFieldInterpolation mode) {
    return mode == SAGE_FIELD_TRILINEAR ? 1 : (mode == SAGE_FIELD_TRICUBIC_LIMITED ? 2 : 0);
}
SageResult sage_field_view_validate(const SageFieldView *v) {
    int a;
    if (!v || (!v->data && !v->fetch) || v->components < 1 || v->components > 4 ||
        (uint32_t)v->boundary > 2)
        return SAGE_ERR_ARGUMENT;
    for (a = 0; a < 3; ++a)
        if (!v->dims[a] || v->dims[a] > 4096 || !isfinite(v->origin[a]) ||
            !isfinite(v->spacing[a]) || v->spacing[a] <= 0 || !isfinite(1.0f / v->spacing[a]))
            return SAGE_ERR_ARGUMENT;
    return SAGE_OK;
}
static float fld_tap(const SageFieldView *v, int x, int y, int z, uint32_t comp) {
    int p[3] = {x, y, z}, a;
    for (a = 0; a < 3; ++a)
        if (p[a] < 0 || p[a] >= (int)v->dims[a]) {
            if (v->boundary == SAGE_FIELD_ZERO)
                return 0;
            if (v->boundary == SAGE_FIELD_CLAMP)
                p[a] = p[a] < 0 ? 0 : (int)v->dims[a] - 1;
            else {
                p[a] %= (int)v->dims[a];
                if (p[a] < 0)
                    p[a] += (int)v->dims[a];
            }
        }
    if (v->fetch)
        return v->fetch(v->context, p[0], p[1], p[2], comp);
    return v->data[((size_t)p[0] + (size_t)v->dims[0] * (p[1] + (size_t)v->dims[1] * p[2])) *
                       v->components +
                   comp];
}
static void fld_weights(float t, int cubic, float w[4], float d[4]) {
    if (!cubic) {
        w[0] = 1 - t;
        w[1] = t;
        d[0] = -1;
        d[1] = 1;
        return;
    }
    w[0] = -.5f * t + t * t - .5f * t * t * t;
    w[1] = 1 - 2.5f * t * t + 1.5f * t * t * t;
    w[2] = .5f * t + 2 * t * t - 1.5f * t * t * t;
    w[3] = -.5f * t * t + .5f * t * t * t;
    d[0] = -.5f + 2 * t - 1.5f * t * t;
    d[1] = -5 * t + 4.5f * t * t;
    d[2] = .5f + 4 * t - 4.5f * t * t;
    d[3] = -t + 1.5f * t * t;
}
SageResult sage_field_sample(const SageFieldView *v, const float p[3], SageFieldInterpolation mode,
                             int32_t nonnegative, float *out, float *grad) {
    int a, x, y, z, b[3], cubic = mode == SAGE_FIELD_TRICUBIC_LIMITED, n = cubic ? 4 : 2;
    uint32_t c;
    float w[3][4] = {{0}}, d[3][4] = {{0}}, derivative_scale[3];
    if (!p || !out || (uint32_t)mode > 1 || sage_field_view_validate(v) != SAGE_OK)
        return SAGE_ERR_ARGUMENT;
    for (a = 0; a < 3; ++a) {
        double f = ((double)p[a] - v->origin[a]) / v->spacing[a];
        if (!isfinite(f))
            return SAGE_ERR_ARGUMENT;
        derivative_scale[a] = 1 / v->spacing[a];
        if (v->boundary == SAGE_FIELD_PERIODIC) {
            f = fmod(f, v->dims[a]);
            if (f < 0)
                f += v->dims[a];
        } else if (v->boundary == SAGE_FIELD_CLAMP) {
            if (f < 0) {
                f = 0;
                derivative_scale[a] = 0;
            }
            if (f > v->dims[a] - 1) {
                f = v->dims[a] - 1;
                derivative_scale[a] = 0;
            }
        } else if (f < -2 || f > (double)v->dims[a] + 1) {
            memset(out, 0, v->components * sizeof(float));
            if (grad)
                memset(grad, 0, 3 * v->components * sizeof(float));
            return SAGE_OK;
        }
        b[a] = (int)floor(f);
        fld_weights((float)(f - b[a]), cubic, w[a], d[a]);
    }
    for (c = 0; c < v->components; ++c) {
        double value = 0, g[3] = {0, 0, 0};
        float lo = INFINITY, hi = -INFINITY;
        if (cubic || nonnegative)
            for (z = 0; z < 2; ++z)
                for (y = 0; y < 2; ++y)
                    for (x = 0; x < 2; ++x) {
                        float tap = fld_tap(v, b[0] + x, b[1] + y, b[2] + z, c);
                        lo = fminf(lo, tap);
                        hi = fmaxf(hi, tap);
                    }
        for (z = 0; z < n; ++z)
            for (y = 0; y < n; ++y)
                for (x = 0; x < n; ++x) {
                    float tap = fld_tap(v, b[0] + x - cubic, b[1] + y - cubic, b[2] + z - cubic, c);
                    value += (double)tap * w[0][x] * w[1][y] * w[2][z];
                    if (grad) {
                        g[0] += (double)tap * d[0][x] * w[1][y] * w[2][z];
                        g[1] += (double)tap * w[0][x] * d[1][y] * w[2][z];
                        g[2] += (double)tap * w[0][x] * w[1][y] * d[2][z];
                    }
                }
        if (nonnegative) {
            lo = fmaxf(0, lo);
            hi = fmaxf(0, hi);
        }
        if ((cubic || nonnegative) && (value < lo || value > hi)) {
            value = fmax(lo, fmin(hi, value));
            g[0] = g[1] = g[2] = 0;
        }
        out[c] = (float)value;
        if (grad)
            for (a = 0; a < 3; ++a)
                grad[3 * c + a] = (float)g[a] * derivative_scale[a];
    }
    return SAGE_OK;
}
size_t sage_field_halo_floats(const uint32_t n[3], uint32_t radius, uint32_t comps) {
    size_t total = comps;
    int a;
    if (!n || radius < 1 || radius > 2 || !comps || comps > 4)
        return 0;
    for (a = 0; a < 3; ++a) {
        if (!n[a] || n[a] > 4096 || total > SIZE_MAX / (n[a] + 2 * radius))
            return 0;
        total *= n[a] + 2 * radius;
    }
    return total;
}
SageResult sage_field_build_halo(const SageFieldView *v, const int32_t start[3],
                                 const uint32_t n[3], uint32_t r, float *data, size_t capacity,
                                 SageFieldView *out) {
    uint32_t x, y, z, c;
    size_t needed = sage_field_halo_floats(n, r, v ? v->components : 0), i = 0;
    if (!start || !data || !out || !needed || capacity < needed ||
        sage_field_view_validate(v) != SAGE_OK)
        return SAGE_ERR_ARGUMENT;
    for (c = 0; c < 3; ++c)
        if (start[c] < -8192 || start[c] > 8192)
            return SAGE_ERR_ARGUMENT;
    for (z = 0; z < n[2] + 2 * r; ++z)
        for (y = 0; y < n[1] + 2 * r; ++y)
            for (x = 0; x < n[0] + 2 * r; ++x)
                for (c = 0; c < v->components; ++c)
                    data[i++] = fld_tap(v, start[0] + (int)x - (int)r, start[1] + (int)y - (int)r,
                                        start[2] + (int)z - (int)r, c);
    *out = *v;
    out->data = data;
    out->fetch = NULL;
    out->context = NULL;
    out->boundary = SAGE_FIELD_CLAMP;
    for (c = 0; c < 3; ++c) {
        out->dims[c] = n[c] + 2 * r;
        out->origin[c] = v->origin[c] + (start[c] - (int)r) * v->spacing[c];
    }
    return SAGE_OK;
}
static uint32_t fld_hash(int x, int y, int z, uint32_t seed) {
    uint32_t h = (uint32_t)x * UINT32_C(0x8da6b343) ^ (uint32_t)y * UINT32_C(0xd8163841) ^
                 (uint32_t)z * UINT32_C(0xcb1ab31f) ^ seed;
    h ^= h >> 16;
    h *= UINT32_C(0x7feb352d);
    h ^= h >> 15;
    h *= UINT32_C(0x846ca68b);
    return h ^ (h >> 16);
}
SageResult sage_field_perlin(uint32_t seed, uint32_t period, const float p[3], float *value,
                             float grad[3]) {
    static const int8_t gradients[12][3] = {{1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0},
                                            {1, 0, 1}, {-1, 0, 1}, {1, 0, -1}, {-1, 0, -1},
                                            {0, 1, 1}, {0, -1, 1}, {0, 1, -1}, {0, -1, -1}};
    int b[3], a, x, y, z;
    double t[3], f[3], df[3], sum = 0, g[3] = {0, 0, 0};
    if (!p || !value || period > 4096)
        return SAGE_ERR_ARGUMENT;
    for (a = 0; a < 3; ++a) {
        double v = p[a];
        if (!isfinite(v) || fabs(v) > 1e7)
            return SAGE_ERR_ARGUMENT;
        b[a] = (int)floor(v);
        t[a] = v - b[a];
        f[a] = t[a] * t[a] * t[a] * (t[a] * (t[a] * 6 - 15) + 10);
        df[a] = 30 * t[a] * t[a] * (t[a] - 1) * (t[a] - 1);
    }
    for (z = 0; z < 2; ++z)
        for (y = 0; y < 2; ++y)
            for (x = 0; x < 2; ++x) {
                int bit[3] = {x, y, z}, hashp[3];
                double w[3], dw[3], dot = 0, gg[3];
                uint32_t h;
                for (a = 0; a < 3; ++a) {
                    hashp[a] = b[a] + bit[a];
                    if (period) {
                        hashp[a] %= (int)period;
                        if (hashp[a] < 0)
                            hashp[a] += (int)period;
                    }
                    w[a] = bit[a] ? f[a] : 1 - f[a];
                    dw[a] = (bit[a] ? 1 : -1) * df[a];
                }
                h = fld_hash(hashp[0], hashp[1], hashp[2], seed) % 12;
                for (a = 0; a < 3; ++a) {
                    gg[a] = gradients[h][a] * 0.7071067811865475244;
                    dot += gg[a] * (t[a] - bit[a]);
                }
                sum += dot * w[0] * w[1] * w[2];
                for (a = 0; a < 3; ++a) {
                    double weight = dw[a];
                    int k;
                    for (k = 0; k < 3; ++k)
                        if (k != a)
                            weight *= w[k];
                    g[a] += gg[a] * w[0] * w[1] * w[2] + dot * weight;
                }
            }
    *value = (float)sum;
    if (grad)
        for (a = 0; a < 3; ++a)
            grad[a] = (float)g[a];
    return SAGE_OK;
}
static SageResult fld_potential(const SageFieldQuality *q, const float p[3], float seconds,
                                float out[3], float derivative[9]) {
    float lattice[3], phase;
    int a, c;
    if (sage_field_quality_validate(q) != SAGE_OK || !p || !out || !isfinite(seconds))
        return SAGE_ERR_ARGUMENT;
    if (q->noise_amplitude == 0) {
        memset(out, 0, 3 * sizeof(float));
        if (derivative)
            memset(derivative, 0, 9 * sizeof(float));
        return SAGE_OK;
    }
    if (q->recipe != SAGE_FIELD_GRADIENT_PERLIN_V2)
        return SAGE_ERR_UNSUPPORTED;
    phase = seconds / q->noise_time_scale_s;
    for (a = 0; a < 3; ++a) {
        if (!isfinite(p[a]))
            return SAGE_ERR_ARGUMENT;
        lattice[a] = p[a] / q->noise_scale_m + phase * (a == 0 ? .31f : (a == 1 ? .47f : .23f));
    }
    for (c = 0; c < 3; ++c) {
        float v, d[3];
        SageResult r = sage_field_perlin(q->seed + (uint32_t)c * UINT32_C(0x9e3779b9),
                                         q->noise_period, lattice, &v, d);
        if (r != SAGE_OK)
            return r;
        out[c] = v * q->noise_amplitude * q->noise_scale_m;
        if (derivative)
            for (a = 0; a < 3; ++a)
                derivative[3 * c + a] = d[a] * q->noise_amplitude;
    }
    return SAGE_OK;
}
SageResult sage_field_vector_potential(const SageFieldQuality *q, const float p[3], float time,
                                       float out[3]) {
    return fld_potential(q, p, time, out, NULL);
}
SageResult sage_field_curl_noise(const SageFieldQuality *q, const float p[3], float time,
                                 float out[3]) {
    float a[3], g[9];
    SageResult r;
    if (!out)
        return SAGE_ERR_ARGUMENT;
    r = fld_potential(q, p, time, a, g);
    if (r == SAGE_OK) {
        out[0] = g[7] - g[5];
        out[1] = g[2] - g[6];
        out[2] = g[3] - g[1];
    }
    return r;
}
SageResult sage_field_curl_mac(const uint32_t n[3], float dx, const SageFieldQuality *q, float time,
                               float *u, float *v, float *w) {
    uint32_t x, y, z, axis;
    float *dst[3] = {u, v, w};
    if (!n || !u || !v || !w || !isfinite(dx) || dx <= 0 ||
        sage_field_quality_validate(q) != SAGE_OK)
        return SAGE_ERR_ARGUMENT;
    for (axis = 0; axis < 3; ++axis)
        if (!n[axis] || n[axis] > 4096)
            return SAGE_ERR_ARGUMENT;
    for (axis = 0; axis < 3; ++axis) {
        uint32_t a = (axis + 1) % 3, b = (axis + 2) % 3;
        uint32_t dims[3] = {n[0] + (axis == 0), n[1] + (axis == 1), n[2] + (axis == 2)};
        for (z = 0; z < dims[2]; ++z)
            for (y = 0; y < dims[1]; ++y)
                for (x = 0; x < dims[0]; ++x) {
                    uint32_t coord[3] = {x, y, z};
                    float p[3], plus[3], minus[3], curl = 0;
                    int k;
                    for (k = 0; k < 3; ++k)
                        p[k] = (coord[k] + (k == (int)b ? .5f : 0)) * dx;
                    if (sage_field_vector_potential(q, p, time, minus) != SAGE_OK)
                        return SAGE_ERR_ARGUMENT;
                    p[a] += dx;
                    if (sage_field_vector_potential(q, p, time, plus) != SAGE_OK)
                        return SAGE_ERR_ARGUMENT;
                    curl = (plus[b] - minus[b]) / dx;
                    for (k = 0; k < 3; ++k)
                        p[k] = (coord[k] + (k == (int)a ? .5f : 0)) * dx;
                    if (sage_field_vector_potential(q, p, time, minus) != SAGE_OK)
                        return SAGE_ERR_ARGUMENT;
                    p[b] += dx;
                    if (sage_field_vector_potential(q, p, time, plus) != SAGE_OK)
                        return SAGE_ERR_ARGUMENT;
                    curl -= (plus[a] - minus[a]) / dx;
                    dst[axis][x + (size_t)dims[0] * (y + (size_t)dims[1] * z)] = curl;
                }
    }
    return SAGE_OK;
}
