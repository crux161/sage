/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M24 Baked Probe GI & Local Reflection Probes (sage_probe.c, pure C99).
 *
 * - SAGEPRB1 volume creation, L1 SH evaluation/rotation, octahedral depth
 *   visibility, time-of-day relighting and CPU reference sampling.
 * - Offline bake through sage_rt's trace_frame (CPU reference / Vulkan Compute
 *   / HW plug-ins): six cube faces x {full, sky-only, emitter-only} passes,
 *   projected onto L1 SH, plus octahedral radial-depth maps traced directly.
 * - Box-projected reflection probes convolved through the M16 SAGEIBL1 baker.
 * - Deterministic virtual/physical serialization for SAGEPAK2.
 * - DDGI-style bounded dynamic updates through an existing SageRayTracer.
 */
#include "sage/sage_probe.h"

#include <math.h>
#include <string.h>

#include "sage/sage_material.h"

#define P_PI 3.14159265358979323846f
#define P_TWO_PI 6.28318530717958647692f

static float p_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float p_dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void p_cross3(const float a[3], const float b[3], float out[3]) {
    float x = a[1] * b[2] - a[2] * b[1];
    float y = a[2] * b[0] - a[0] * b[2];
    float z = a[0] * b[1] - a[1] * b[0];
    out[0] = x; out[1] = y; out[2] = z;
}

static int p_norm3(float v[3]) {
    float len = sqrtf(p_dot3(v, v));
    if (!(len > 1e-12f)) return 0;
    v[0] /= len; v[1] /= len; v[2] /= len;
    return 1;
}

static float p_finite_or_zero(float v) {
    if (!(v == v)) return 0.0f; /* NaN */
    if (v > 1e20f) return 1e20f;
    if (v < -1e20f) return -1e20f;
    return v;
}

/* =========================================================================
 * L1 Spherical Harmonics
 * =========================================================================*/
void sage_probe_sh_eval_l1(const float coeffs[4][3], const float dir[3], float out_rgb[3]) {
    if (!coeffs || !dir || !out_rgb) return;
    for (int k = 0; k < 3; ++k) {
        out_rgb[k] = SAGE_PROBE_SH_Y00 * coeffs[0][k] +
                     SAGE_PROBE_SH_Y1 * (coeffs[1][k] * dir[1] +
                                         coeffs[2][k] * dir[2] +
                                         coeffs[3][k] * dir[0]);
    }
}

void sage_probe_sh_irradiance_l1(const float coeffs[4][3], const float normal[3], float out_rgb[3]) {
    if (!coeffs || !normal || !out_rgb) return;
    for (int k = 0; k < 3; ++k) {
        float e = SAGE_PROBE_SH_E0 * coeffs[0][k] +
                  SAGE_PROBE_SH_E1 * (coeffs[1][k] * normal[1] +
                                      coeffs[2][k] * normal[2] +
                                      coeffs[3][k] * normal[0]);
        out_rgb[k] = e > 0.0f ? e : 0.0f;
    }
}

void sage_probe_sh_rotate_l1(const float coeffs[4][3],
                             const float baked_dir[3],
                             const float current_dir[3],
                             float out_coeffs[4][3]) {
    float a[3], b[3], v[3];
    float c, s, k;
    if (!coeffs || !out_coeffs) return;
    if (!baked_dir || !current_dir) {
        memcpy(out_coeffs, coeffs, sizeof(float) * 12u);
        return;
    }
    a[0] = baked_dir[0]; a[1] = baked_dir[1]; a[2] = baked_dir[2];
    b[0] = current_dir[0]; b[1] = current_dir[1]; b[2] = current_dir[2];
    if (!p_norm3(a) || !p_norm3(b)) {
        memcpy(out_coeffs, coeffs, sizeof(float) * 12u);
        return;
    }
    c = p_clampf(p_dot3(a, b), -1.0f, 1.0f);
    p_cross3(a, b, v);
    s = sqrtf(p_dot3(v, v));
    memcpy(out_coeffs, coeffs, sizeof(float) * 12u);
    if (s < 1e-6f) {
        if (c > 0.0f) return; /* same direction */
        /* Antipodal: rotate 180 degrees about an arbitrary perpendicular axis. */
        float axis[3] = { 1.0f, 0.0f, 0.0f };
        if (fabsf(a[0]) > 0.9f) { axis[0] = 0.0f; axis[1] = 1.0f; }
        p_cross3(a, axis, v);
        if (!p_norm3(v)) return;
        s = 0.0f;
        c = -1.0f;
        k = 2.0f; /* Rodrigues with theta = pi: R = 2 vv^T - I */
        (void)k;
    }
    /* Rodrigues: R = I + [v]x + [v]x^2 * (1-c)/s^2. The l=1 basis stores
     * (y, z, x) coefficients, so rotate the matching (x, y, z) vector. */
    {
        float R[3][3];
        float vx[3][3];
        float t;
        vx[0][0] = 0.0f;   vx[0][1] = -v[2]; vx[0][2] = v[1];
        vx[1][0] = v[2];   vx[1][1] = 0.0f;  vx[1][2] = -v[0];
        vx[2][0] = -v[1];  vx[2][1] = v[0];  vx[2][2] = 0.0f;
        if (s < 1e-6f) {
            /* 180 degrees: R = 2 vv^T - I */
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 3; ++j) {
                    R[i][j] = 2.0f * v[i] * v[j] - (i == j ? 1.0f : 0.0f);
                }
            }
        } else {
            t = (1.0f - c) / (s * s);
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 3; ++j) {
                    float vx2 = vx[i][0] * vx[0][j] + vx[i][1] * vx[1][j] + vx[i][2] * vx[2][j];
                    R[i][j] = (i == j ? 1.0f : 0.0f) + vx[i][j] + vx2 * t;
                }
            }
        }
        for (int kc = 0; kc < 3; ++kc) {
            float in[3] = { coeffs[3][kc], coeffs[1][kc], coeffs[2][kc] };
            float out[3];
            out[0] = R[0][0] * in[0] + R[0][1] * in[1] + R[0][2] * in[2];
            out[1] = R[1][0] * in[0] + R[1][1] * in[1] + R[1][2] * in[2];
            out[2] = R[2][0] * in[0] + R[2][1] * in[1] + R[2][2] * in[2];
            out_coeffs[0][kc] = coeffs[0][kc];
            out_coeffs[1][kc] = out[1];
            out_coeffs[2][kc] = out[2];
            out_coeffs[3][kc] = out[0];
        }
    }
}

static float p_sign_not_zero(float v) {
    return v >= 0.0f ? 1.0f : -1.0f;
}

void sage_probe_oct_encode(const float dir[3], float out_uv[2]) {
    float ax, ay, az, sum;
    float px, py;
    if (!dir || !out_uv) return;
    ax = fabsf(dir[0]); ay = fabsf(dir[1]); az = fabsf(dir[2]);
    sum = ax + ay + az;
    if (!(sum > 1e-12f)) {
        out_uv[0] = 0.5f; out_uv[1] = 0.5f;
        return;
    }
    px = dir[0] / sum;
    py = dir[1] / sum;
    if (dir[2] < 0.0f) {
        float ox = (1.0f - fabsf(py)) * p_sign_not_zero(px);
        float oy = (1.0f - fabsf(px)) * p_sign_not_zero(py);
        px = ox;
        py = oy;
    }
    out_uv[0] = px * 0.5f + 0.5f;
    out_uv[1] = py * 0.5f + 0.5f;
}

void sage_probe_oct_decode(float u, float v, float out_dir[3]) {
    float ex, ey, ez;
    if (!out_dir) return;
    ex = u * 2.0f - 1.0f;
    ey = v * 2.0f - 1.0f;
    ez = 1.0f - fabsf(ex) - fabsf(ey);
    if (ez < 0.0f) {
        float ox = (1.0f - fabsf(ey)) * p_sign_not_zero(ex);
        float oy = (1.0f - fabsf(ex)) * p_sign_not_zero(ey);
        ex = ox;
        ey = oy;
    }
    out_dir[0] = ex;
    out_dir[1] = ey;
    out_dir[2] = ez;
    if (!p_norm3(out_dir)) {
        out_dir[0] = 0.0f; out_dir[1] = 0.0f; out_dir[2] = 1.0f;
    }
}

/* =========================================================================
 * Volume Lifecycle & Accessors
 * =========================================================================*/
static uint32_t probe_oct_depth_valid(uint32_t oct) {
    if (oct == 0u) return SAGE_PROBE_OCT_DEFAULT;
    return oct > SAGE_PROBE_OCT_MAX ? SAGE_PROBE_OCT_MAX : oct;
}

static uint64_t probe_grid_count(uint32_t dx, uint32_t dy, uint32_t dz,
                                 uint32_t oct, uint32_t* out_ok) {
    uint64_t n = (uint64_t)(dx ? dx : 1u) * (uint64_t)(dy ? dy : 1u) * (uint64_t)(dz ? dz : 1u);
    uint64_t d = (uint64_t)oct * (uint64_t)oct;
    if (out_ok) *out_ok = (n > 0u && n <= 65536u) ? 1u : 0u;
    (void)d;
    return n;
}

SageResult sage_probe_volume_create(uint32_t dim_x,
                                    uint32_t dim_y,
                                    uint32_t dim_z,
                                    uint32_t oct_depth,
                                    const float origin[3],
                                    const float spacing[3],
                                    const SageAllocator* allocator,
                                    SageProbeVolume** out_volume) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageProbeVolume* vol;
    uint32_t ok = 0u;
    uint64_t count, sh_count, depth_count, oct;
    if (!out_volume || !origin || !spacing) return SAGE_ERR_ARGUMENT;
    *out_volume = NULL;
    if (dim_x == 0u || dim_y == 0u || dim_z == 0u) return SAGE_ERR_ARGUMENT;
    count = probe_grid_count(dim_x, dim_y, dim_z, 1u, &ok);
    if (!ok) return SAGE_ERR_LIMIT;
    oct = probe_oct_depth_valid(oct_depth);
    sh_count = count * (uint64_t)SAGE_PROBE_SH_SPECIES * (uint64_t)SAGE_PROBE_SH_COEFFS * 3u;
    depth_count = count * oct * oct * 2u;

    vol = (SageProbeVolume*)sage_calloc(&alloc, 1u, sizeof(*vol));
    if (!vol) return SAGE_ERR_NOMEM;
    vol->allocator = alloc;
    memcpy(vol->header.magic, SAGE_PRBE1_MAGIC, 8u);
    vol->header.version = SAGE_PRBE1_VERSION;
    vol->header.dim_x = dim_x;
    vol->header.dim_y = dim_y;
    vol->header.dim_z = dim_z;
    vol->header.oct_depth = (uint32_t)oct;
    vol->header.probe_count = (uint32_t)count;
    vol->header.spacing[0] = spacing[0] > 1e-6f ? spacing[0] : 1.0f;
    vol->header.spacing[1] = spacing[1] > 1e-6f ? spacing[1] : 1.0f;
    vol->header.spacing[2] = spacing[2] > 1e-6f ? spacing[2] : 1.0f;
    vol->header.origin[0] = origin[0];
    vol->header.origin[1] = origin[1];
    vol->header.origin[2] = origin[2];
    vol->header.sh_stride = (uint32_t)(SAGE_PROBE_SH_SPECIES * SAGE_PROBE_SH_COEFFS * 3u * sizeof(uint16_t));
    vol->header.depth_stride = (uint32_t)(oct * oct * 2u * sizeof(uint16_t));
    vol->header.bake_sun_intensity = 1.0f;

    vol->records = (SageProbeRecord*)sage_calloc(&alloc, (size_t)count, sizeof(SageProbeRecord));
    vol->sh = (float*)sage_calloc(&alloc, (size_t)sh_count, sizeof(float));
    vol->depth = (float*)sage_calloc(&alloc, (size_t)depth_count, sizeof(float));
    if (!vol->records || !vol->sh || !vol->depth) {
        sage_probe_volume_destroy(vol);
        return SAGE_ERR_NOMEM;
    }
    *out_volume = vol;
    return SAGE_OK;
}

void sage_reflection_probe_free(SageReflectionProbe* probe) {
    if (!probe) return;
    if (probe->irr_rgba16f) sage_free(&probe->allocator, probe->irr_rgba16f);
    if (probe->rad_data) sage_free(&probe->allocator, probe->rad_data);
    memset(probe, 0, sizeof(*probe));
}

void sage_probe_volume_destroy(SageProbeVolume* vol) {
    if (!vol) return;
    if (vol->reflections) {
        for (uint32_t i = 0; i < vol->reflection_count; ++i) {
            sage_reflection_probe_free(&vol->reflections[i]);
        }
        sage_free(&vol->allocator, vol->reflections);
    }
    if (vol->records) sage_free(&vol->allocator, vol->records);
    if (vol->sh) sage_free(&vol->allocator, vol->sh);
    if (vol->depth) sage_free(&vol->allocator, vol->depth);
    sage_free(&vol->allocator, vol);
}

const SageProbeVolumeHeader* sage_probe_volume_header(const SageProbeVolume* vol) {
    return vol ? &vol->header : NULL;
}

uint32_t sage_probe_volume_probe_count(const SageProbeVolume* vol) {
    return vol ? vol->header.probe_count : 0u;
}

uint32_t sage_probe_volume_valid_count(const SageProbeVolume* vol) {
    return vol ? vol->header.valid_count : 0u;
}

const float* sage_probe_volume_sh(const SageProbeVolume* vol) {
    return vol ? vol->sh : NULL;
}

const float* sage_probe_volume_depth(const SageProbeVolume* vol) {
    return vol ? vol->depth : NULL;
}

static uint32_t probe_index(const SageProbeVolume* vol, uint32_t x, uint32_t y, uint32_t z) {
    return x + vol->header.dim_x * (y + vol->header.dim_y * z);
}

SageResult sage_probe_volume_set_probe(SageProbeVolume* vol,
                                       uint32_t x,
                                       uint32_t y,
                                       uint32_t z,
                                       const float sky_sh[4][3],
                                       const float sun_sh[4][3],
                                       const float static_sh[4][3],
                                       const float* oct_depth_mean_var,
                                       int32_t valid,
                                       float sky_visibility) {
    uint32_t idx, oct;
    float* sh;
    if (!vol || x >= vol->header.dim_x || y >= vol->header.dim_y || z >= vol->header.dim_z) {
        return SAGE_ERR_ARGUMENT;
    }
    idx = probe_index(vol, x, y, z);
    sh = vol->sh + (size_t)idx * SAGE_PROBE_SH_SPECIES * SAGE_PROBE_SH_COEFFS * 3u;
    if (sky_sh) memcpy(sh + 0u * SAGE_PROBE_SH_COEFFS * 3u, sky_sh, sizeof(float) * 12u);
    else memset(sh, 0, sizeof(float) * 12u);
    if (sun_sh) memcpy(sh + 1u * SAGE_PROBE_SH_COEFFS * 3u, sun_sh, sizeof(float) * 12u);
    else memset(sh + 12u, 0, sizeof(float) * 12u);
    if (static_sh) memcpy(sh + 2u * SAGE_PROBE_SH_COEFFS * 3u, static_sh, sizeof(float) * 12u);
    else memset(sh + 24u, 0, sizeof(float) * 12u);
    oct = vol->header.oct_depth;
    if (oct_depth_mean_var &&
        oct_depth_mean_var != vol->depth + (size_t)idx * oct * oct * 2u) {
        memcpy(vol->depth + (size_t)idx * oct * oct * 2u, oct_depth_mean_var,
               sizeof(float) * (size_t)oct * oct * 2u);
    } else if (!oct_depth_mean_var) {
        memset(vol->depth + (size_t)idx * oct * oct * 2u, 0,
               sizeof(float) * (size_t)oct * oct * 2u);
    }
    {
        int32_t was_valid = (vol->records[idx].flags & 1u) != 0u;
        vol->records[idx].flags = valid ? 1u : 0u;
        vol->records[idx].sky_visibility = p_clampf(sky_visibility, 0.0f, 1.0f);
        if (valid && !was_valid && vol->header.valid_count < vol->header.probe_count) {
            vol->header.valid_count++;
        } else if (!valid && was_valid && vol->header.valid_count > 0u) {
            vol->header.valid_count--;
        }
    }
    return SAGE_OK;
}

SageResult sage_probe_volume_set_lighting_reference(SageProbeVolume* vol,
                                                    const float sky_zenith[3],
                                                    const float sky_horizon[3],
                                                    const float sun_direction[3],
                                                    const float sun_color[3],
                                                    float sun_intensity) {
    float dir[3];
    if (!vol) return SAGE_ERR_ARGUMENT;
    if (sky_zenith) memcpy(vol->header.bake_sky_zenith, sky_zenith, sizeof(float) * 3u);
    if (sky_horizon) memcpy(vol->header.bake_sky_horizon, sky_horizon, sizeof(float) * 3u);
    if (sun_direction) {
        dir[0] = sun_direction[0]; dir[1] = sun_direction[1]; dir[2] = sun_direction[2];
        if (!p_norm3(dir)) { dir[0] = 0.0f; dir[1] = 1.0f; dir[2] = 0.0f; }
        memcpy(vol->header.bake_sun_direction, dir, sizeof(float) * 3u);
    }
    if (sun_color) {
        if (sun_intensity <= 0.0f) sun_intensity = 1.0f;
        for (int k = 0; k < 3; ++k) vol->header.bake_sun_color[k] = sun_color[k] * sun_intensity;
        vol->header.bake_sun_intensity = sun_intensity;
    }
    return SAGE_OK;
}

/* =========================================================================
 * Runtime Sampling
 * =========================================================================*/
float sage_probe_volume_visibility(const SageProbeVolume* vol,
                                   uint32_t probe_index_in,
                                   const float pos[3],
                                   const float dir[3]) {
    uint32_t oct, tx, ty, n;
    float uv[2];
    float d[3];
    float dist, mean, mean2, var, weight;
    const float* texel;
    if (!vol || probe_index_in >= vol->header.probe_count || !pos) return 0.0f;
    if ((vol->records[probe_index_in].flags & 1u) == 0u) return 0.0f;
    d[0] = pos[0] - (vol->header.origin[0] + (float)(probe_index_in % vol->header.dim_x) * vol->header.spacing[0]);
    {
        uint32_t rem = probe_index_in / vol->header.dim_x;
        uint32_t y = rem % vol->header.dim_y;
        uint32_t z = rem / vol->header.dim_y;
        d[1] = pos[1] - (vol->header.origin[1] + (float)y * vol->header.spacing[1]);
        d[2] = pos[2] - (vol->header.origin[2] + (float)z * vol->header.spacing[2]);
    }
    dist = sqrtf(p_dot3(d, d));
    if (!(dist > 1e-6f)) return 1.0f;
    (void)dir;
    /* The visibility direction is the probe -> surface direction. */
    for (int k = 0; k < 3; ++k) d[k] /= dist;
    oct = vol->header.oct_depth;
    if (oct < 1u) return 1.0f;
    sage_probe_oct_encode(d, uv);
    n = oct;
    tx = (uint32_t)p_clampf(floorf(uv[0] * (float)n), 0.0f, (float)(n - 1u));
    ty = (uint32_t)p_clampf(floorf(uv[1] * (float)n), 0.0f, (float)(n - 1u));
    texel = vol->depth + ((size_t)probe_index_in * (size_t)n * n + (size_t)ty * n + tx) * 2u;
    mean = texel[0];
    mean2 = texel[1];
    if (!(mean > 0.0f)) return 1.0f; /* No depth information: unoccluded. */
    if (dist <= mean) return 1.0f;
    var = mean2 - mean * mean;
    if (!(var > 1e-6f)) var = 1e-6f;
    weight = var / (var + (dist - mean) * (dist - mean));
    return p_clampf(weight, 0.0f, 1.0f);
}

static void probe_sh_coeffs(const SageProbeVolume* vol, uint32_t idx, uint32_t species, float out[4][3]) {
    const float* sh = vol->sh + ((size_t)idx * SAGE_PROBE_SH_SPECIES + species) *
                               SAGE_PROBE_SH_COEFFS * 3u;
    memcpy(out, sh, sizeof(float) * 12u);
}

typedef struct ProbeGridWeights {
    uint32_t index[8];
    float weight[8];
    uint32_t count;
    int inside;
} ProbeGridWeights;

static void probe_grid_weights(const SageProbeVolume* vol, const float pos[3], ProbeGridWeights* out) {
    float g[3], f[3];
    int32_t i0[3], i1[3];
    uint32_t dims[3];
    dims[0] = vol->header.dim_x;
    dims[1] = vol->header.dim_y;
    dims[2] = vol->header.dim_z;
    memset(out, 0, sizeof(*out));
    for (int k = 0; k < 3; ++k) {
        g[k] = (pos[k] - vol->header.origin[k]) / vol->header.spacing[k];
        if (!(g[k] >= -0.001f && g[k] <= (float)dims[k] - 1.0f + 0.001f)) {
            return; /* Outside the probe grid. */
        }
    }
    out->inside = 1;
    for (int k = 0; k < 3; ++k) {
        float v = p_clampf(g[k], 0.0f, (float)dims[k] - 1.0f);
        i0[k] = (int32_t)floorf(v);
        if (i0[k] > (int32_t)dims[k] - 1) i0[k] = (int32_t)dims[k] - 1;
        i1[k] = i0[k] + 1;
        if (i1[k] > (int32_t)dims[k] - 1) i1[k] = i0[k];
        f[k] = p_clampf(v - (float)i0[k], 0.0f, 1.0f);
    }
    for (uint32_t c = 0; c < 8u; ++c) {
        int32_t ix = (c & 1u) ? i1[0] : i0[0];
        int32_t iy = (c & 2u) ? i1[1] : i0[1];
        int32_t iz = (c & 4u) ? i1[2] : i0[2];
        float wx = (c & 1u) ? f[0] : (1.0f - f[0]);
        float wy = (c & 2u) ? f[1] : (1.0f - f[1]);
        float wz = (c & 4u) ? f[2] : (1.0f - f[2]);
        float w = wx * wy * wz;
        if (w <= 1e-6f) continue;
        out->index[out->count] = (uint32_t)ix + dims[0] * ((uint32_t)iy + dims[1] * (uint32_t)iz);
        out->weight[out->count] = w;
        out->count++;
    }
}

static int32_t probe_probe_position(const SageProbeVolume* vol, uint32_t idx, float out[3]) {
    uint32_t x = idx % vol->header.dim_x;
    uint32_t rem = idx / vol->header.dim_x;
    uint32_t y = rem % vol->header.dim_y;
    uint32_t z = rem / vol->header.dim_y;
    out[0] = vol->header.origin[0] + (float)x * vol->header.spacing[0];
    out[1] = vol->header.origin[1] + (float)y * vol->header.spacing[1];
    out[2] = vol->header.origin[2] + (float)z * vol->header.spacing[2];
    return 1;
}

SageResult sage_probe_volume_sample(const SageProbeVolume* vol,
                                    const float pos[3],
                                    const float normal[3],
                                    SageProbeIrradiance* out_irr) {
    ProbeGridWeights gw;
    float N[3];
    float acc_sky[3] = { 0, 0, 0 }, acc_sun[3] = { 0, 0, 0 }, acc_static[3] = { 0, 0, 0 };
    float wsum = 0.0f;
    if (!vol || !pos || !normal || !out_irr) return SAGE_ERR_ARGUMENT;
    memset(out_irr, 0, sizeof(*out_irr));
    N[0] = normal[0]; N[1] = normal[1]; N[2] = normal[2];
    if (!p_norm3(N)) return SAGE_ERR_ARGUMENT;
    probe_grid_weights(vol, pos, &gw);
    if (!gw.inside || gw.count == 0u) return SAGE_ERR_NOT_FOUND;
    for (uint32_t i = 0; i < gw.count; ++i) {
        uint32_t idx = gw.index[i];
        float probe_pos[3];
        float vis, w;
        float sky[4][3], sun[4][3], st[4][3];
        float irr[3];
        if ((vol->records[idx].flags & 1u) == 0u) continue;
        probe_probe_position(vol, idx, probe_pos);
        vis = sage_probe_volume_visibility(vol, idx, pos, NULL);
        if (!(vis > 0.0f)) continue;
        w = gw.weight[i] * vis;
        probe_sh_coeffs(vol, idx, SAGE_PROBE_SPECIES_SKY, sky);
        probe_sh_coeffs(vol, idx, SAGE_PROBE_SPECIES_SUN, sun);
        probe_sh_coeffs(vol, idx, SAGE_PROBE_SPECIES_STATIC, st);
        sage_probe_sh_irradiance_l1(sky, N, irr);
        for (int k = 0; k < 3; ++k) acc_sky[k] += irr[k] * w;
        sage_probe_sh_irradiance_l1(sun, N, irr);
        for (int k = 0; k < 3; ++k) acc_sun[k] += irr[k] * w;
        sage_probe_sh_irradiance_l1(st, N, irr);
        for (int k = 0; k < 3; ++k) acc_static[k] += irr[k] * w;
        wsum += w;
    }
    if (!(wsum > 1e-5f)) return SAGE_ERR_NOT_FOUND;
    for (int k = 0; k < 3; ++k) {
        out_irr->sky[k] = acc_sky[k] / wsum;
        out_irr->sun[k] = acc_sun[k] / wsum;
        out_irr->static_term[k] = acc_static[k] / wsum;
        out_irr->total[k] = out_irr->sky[k] + out_irr->sun[k] + out_irr->static_term[k];
    }
    return SAGE_OK;
}

SageResult sage_probe_volume_sample_relit(const SageProbeVolume* vol,
                                          const float pos[3],
                                          const float normal[3],
                                          const float sun_direction[3],
                                          const float sun_color[3],
                                          float sun_intensity,
                                          const float sky_zenith[3],
                                          const float sky_horizon[3],
                                          SageProbeIrradiance* out_irr) {
    ProbeGridWeights gw;
    float N[3], sun_dir[3];
    float acc_sky[3] = { 0, 0, 0 }, acc_sun[3] = { 0, 0, 0 }, acc_static[3] = { 0, 0, 0 };
    float sky_scale[3] = { 1, 1, 1 }, sun_scale[3] = { 1, 1, 1 };
    float sky_cur[3], sky_ref[3], sun_cur[3], sun_ref[3];
    float wsum = 0.0f;
    if (!vol || !pos || !normal || !out_irr) return SAGE_ERR_ARGUMENT;
    memset(out_irr, 0, sizeof(*out_irr));
    N[0] = normal[0]; N[1] = normal[1]; N[2] = normal[2];
    if (!p_norm3(N)) return SAGE_ERR_ARGUMENT;
    sun_dir[0] = sun_direction ? sun_direction[0] : 0.0f;
    sun_dir[1] = sun_direction ? sun_direction[1] : 1.0f;
    sun_dir[2] = sun_direction ? sun_direction[2] : 0.0f;
    if (!p_norm3(sun_dir)) { sun_dir[0] = 0.0f; sun_dir[1] = 1.0f; sun_dir[2] = 0.0f; }
    for (int k = 0; k < 3; ++k) {
        sky_cur[k] = 0.5f * ((sky_zenith ? sky_zenith[k] : 0.0f) + (sky_horizon ? sky_horizon[k] : 0.0f));
        sky_ref[k] = 0.5f * (vol->header.bake_sky_zenith[k] + vol->header.bake_sky_horizon[k]);
        sun_cur[k] = (sun_color ? sun_color[k] : 0.0f) * (sun_intensity > 0.0f ? sun_intensity : 1.0f);
        sun_ref[k] = vol->header.bake_sun_color[k];
        if (sky_ref[k] > 1e-6f && sky_cur[k] >= 0.0f) sky_scale[k] = p_clampf(sky_cur[k] / sky_ref[k], 0.0f, 16.0f);
        else if (sky_cur[k] <= 1e-6f && sky_ref[k] <= 1e-6f) sky_scale[k] = 1.0f;
        else sky_scale[k] = 0.0f;
        if (sun_ref[k] > 1e-6f && sun_cur[k] >= 0.0f) sun_scale[k] = p_clampf(sun_cur[k] / sun_ref[k], 0.0f, 64.0f);
        else if (sun_cur[k] <= 1e-6f && sun_ref[k] <= 1e-6f) sun_scale[k] = 1.0f;
        else sun_scale[k] = 0.0f;
    }
    probe_grid_weights(vol, pos, &gw);
    if (!gw.inside || gw.count == 0u) return SAGE_ERR_NOT_FOUND;
    for (uint32_t i = 0; i < gw.count; ++i) {
        uint32_t idx = gw.index[i];
        float vis, w;
        float sky[4][3], sun[4][3], st[4][3], sun_rot[4][3];
        float irr[3];
        if ((vol->records[idx].flags & 1u) == 0u) continue;
        vis = sage_probe_volume_visibility(vol, idx, pos, NULL);
        if (!(vis > 0.0f)) continue;
        w = gw.weight[i] * vis;
        probe_sh_coeffs(vol, idx, SAGE_PROBE_SPECIES_SKY, sky);
        probe_sh_coeffs(vol, idx, SAGE_PROBE_SPECIES_SUN, sun);
        probe_sh_coeffs(vol, idx, SAGE_PROBE_SPECIES_STATIC, st);
        sage_probe_sh_rotate_l1(sun, vol->header.bake_sun_direction, sun_dir, sun_rot);
        sage_probe_sh_irradiance_l1(sky, N, irr);
        for (int k = 0; k < 3; ++k) acc_sky[k] += irr[k] * w * sky_scale[k];
        sage_probe_sh_irradiance_l1(sun_rot, N, irr);
        for (int k = 0; k < 3; ++k) acc_sun[k] += irr[k] * w * sun_scale[k];
        sage_probe_sh_irradiance_l1(st, N, irr);
        for (int k = 0; k < 3; ++k) acc_static[k] += irr[k] * w;
        wsum += w;
    }
    if (!(wsum > 1e-5f)) return SAGE_ERR_NOT_FOUND;
    for (int k = 0; k < 3; ++k) {
        out_irr->sky[k] = acc_sky[k] / wsum;
        out_irr->sun[k] = acc_sun[k] / wsum;
        out_irr->static_term[k] = acc_static[k] / wsum;
        out_irr->total[k] = out_irr->sky[k] + out_irr->sun[k] + out_irr->static_term[k];
    }
    return SAGE_OK;
}

/* =========================================================================
 * Reflection Probes
 * =========================================================================*/
static int probe_ray_box_exit(const float origin[3], const float dir[3],
                              const float mn[3], const float mx[3], float* out_t) {
    float tmin = -1e30f, tmax = 1e30f;
    for (int k = 0; k < 3; ++k) {
        if (fabsf(dir[k]) < 1e-8f) {
            if (origin[k] < mn[k] || origin[k] > mx[k]) return 0;
            continue;
        }
        float t1 = (mn[k] - origin[k]) / dir[k];
        float t2 = (mx[k] - origin[k]) / dir[k];
        if (t1 > t2) { float t = t1; t1 = t2; t2 = t; }
        if (t1 > tmin) tmin = t1;
        if (t2 < tmax) tmax = t2;
        if (tmin > tmax) return 0;
    }
    if (tmax < 0.0f) return 0;
    *out_t = tmax;
    return 1;
}

static void probe_reflect_dir(const float d_in[3], const float n[3], float out[3]) {
    float dn = p_dot3(d_in, n);
    for (int k = 0; k < 3; ++k) out[k] = d_in[k] - 2.0f * dn * n[k];
    (void)p_norm3(out);
}

static void probe_refl_equirect_uv(const float dir[3], float* out_u, float* out_v) {
    float d[3] = { dir[0], dir[1], dir[2] };
    if (!p_norm3(d)) { d[0] = 0.0f; d[1] = 0.0f; d[2] = 1.0f; }
    *out_u = atan2f(d[2], d[0]) / P_TWO_PI + 0.5f;
    *out_v = acosf(p_clampf(d[1], -1.0f, 1.0f)) / P_PI;
}

static void probe_refl_sample_equirect(const SageReflectionProbe* probe,
                                       const float dir[3],
                                       float roughness,
                                       float out_rgb[3]) {
    uint32_t mip_count = probe->rad_mip_count;
    uint32_t mip;
    float u, v;
    const SageIblMipDesc* md;
    float x, y, fx, fy;
    int32_t x0, y0, x1, y1;
    int32_t w, h;
    float c00[3] = {0,0,0}, c10[3] = {0,0,0}, c01[3] = {0,0,0}, c11[3] = {0,0,0};
    if (!probe || !probe->rad_data || !dir || !out_rgb || mip_count == 0u) {
        if (out_rgb) { out_rgb[0] = out_rgb[1] = out_rgb[2] = 0.0f; }
        return;
    }
    if (mip_count > SAGE_IBL1_MAX_MIPS) mip_count = SAGE_IBL1_MAX_MIPS;
    mip = (uint32_t)p_clampf(floorf(p_clampf(roughness, 0.0f, 1.0f) * (float)(mip_count - 1u) + 0.5f),
                             0.0f, (float)(mip_count - 1u));
    md = &probe->rad_mips[mip];
    probe_refl_equirect_uv(dir, &u, &v);
    u -= floorf(u);
    v = p_clampf(v, 0.0f, 1.0f);
    w = (int32_t)md->width;
    h = (int32_t)md->height;
    if (w <= 0 || h <= 0) { out_rgb[0] = out_rgb[1] = out_rgb[2] = 0.0f; return; }
    x = u * (float)w - 0.5f;
    y = v * (float)h - 0.5f;
    x0 = (int32_t)floorf(x);
    y0 = (int32_t)floorf(y);
    fx = x - (float)x0;
    fy = y - (float)y0;
    x1 = x0 + 1;
    y1 = y0 + 1;
    x0 %= w; if (x0 < 0) x0 += w;
    x1 %= w; if (x1 < 0) x1 += w;
    if (y0 < 0) y0 = 0; if (y0 > h - 1) y0 = h - 1;
    if (y1 < 0) y1 = 0; if (y1 > h - 1) y1 = h - 1;
#define PROBE_REFL_TEXEL(px_, py_, dst_)                                                   \
    do {                                                                                   \
        size_t off_ = (size_t)md->data_offset +                                              \
                      ((size_t)(py_) * (size_t)w + (size_t)(px_)) * 4u * sizeof(uint16_t);   \
        const uint16_t* tp_ = (const uint16_t*)(probe->rad_data + off_);                     \
        (dst_)[0] = sage_f16_to_f32(tp_[0]);                                                 \
        (dst_)[1] = sage_f16_to_f32(tp_[1]);                                                 \
        (dst_)[2] = sage_f16_to_f32(tp_[2]);                                                 \
    } while (0)
    PROBE_REFL_TEXEL(x0, y0, c00);
    PROBE_REFL_TEXEL(x1, y0, c10);
    PROBE_REFL_TEXEL(x0, y1, c01);
    PROBE_REFL_TEXEL(x1, y1, c11);
#undef PROBE_REFL_TEXEL
    for (int k = 0; k < 3; ++k) {
        float top = c00[k] + (c10[k] - c00[k]) * fx;
        float bottom = c01[k] + (c11[k] - c01[k]) * fx;
        out_rgb[k] = top + (bottom - top) * fy;
    }
}

SageResult sage_reflection_probe_sample(const SageReflectionProbe* probe,
                                        const float camera_pos[3],
                                        const float reflect_dir[3],
                                        float roughness,
                                        float out_rgb[3]) {
    float d[3], sample_dir[3];
    if (!probe || !camera_pos || !reflect_dir || !out_rgb) return SAGE_ERR_ARGUMENT;
    d[0] = reflect_dir[0]; d[1] = reflect_dir[1]; d[2] = reflect_dir[2];
    if (!p_norm3(d)) { out_rgb[0] = out_rgb[1] = out_rgb[2] = 0.0f; return SAGE_ERR_ARGUMENT; }
    {
        float t;
        if (probe_ray_box_exit(camera_pos, d, probe->box_min, probe->box_max, &t) && t > 0.0f) {
            float exitp[3];
            for (int k = 0; k < 3; ++k) exitp[k] = camera_pos[k] + d[k] * t;
            for (int k = 0; k < 3; ++k) sample_dir[k] = exitp[k] - probe->capture_position[k];
            if (!p_norm3(sample_dir)) {
                sample_dir[0] = d[0]; sample_dir[1] = d[1]; sample_dir[2] = d[2];
            }
        } else {
            sample_dir[0] = d[0]; sample_dir[1] = d[1]; sample_dir[2] = d[2];
        }
    }
    probe_refl_sample_equirect(probe, sample_dir, roughness, out_rgb);
    for (int k = 0; k < 3; ++k) out_rgb[k] *= probe->intensity;
    return SAGE_OK;
}

int32_t sage_reflection_probe_contains(const SageReflectionProbe* probe, const float pos[3]) {
    if (!probe || !pos) return 0;
    return pos[0] >= probe->box_min[0] && pos[0] <= probe->box_max[0] &&
           pos[1] >= probe->box_min[1] && pos[1] <= probe->box_max[1] &&
           pos[2] >= probe->box_min[2] && pos[2] <= probe->box_max[2];
}

float sage_reflection_probe_box_weight(const SageReflectionProbe* probe,
                                       const float pos[3],
                                       float fade_meters) {
    float dist2 = 0.0f;
    if (!probe || !pos) return 0.0f;
    if (sage_reflection_probe_contains(probe, pos)) return 1.0f;
    if (!(fade_meters > 1e-4f)) return 0.0f;
    for (int k = 0; k < 3; ++k) {
        float v = pos[k];
        if (v < probe->box_min[k]) { float d = probe->box_min[k] - v; dist2 += d * d; }
        else if (v > probe->box_max[k]) { float d = v - probe->box_max[k]; dist2 += d * d; }
    }
    {
        float w = 1.0f - sqrtf(dist2) / fade_meters;
        return p_clampf(w, 0.0f, 1.0f);
    }
}

static SageResult probe_reflection_copy(SageReflectionProbe* dst,
                                        const SageReflectionProbe* src,
                                        const SageAllocator* allocator) {
    if (!dst || !src || !allocator) return SAGE_ERR_ARGUMENT;
    memset(dst, 0, sizeof(*dst));
    dst->allocator = *allocator;
    memcpy(dst->box_min, src->box_min, sizeof(dst->box_min));
    memcpy(dst->box_max, src->box_max, sizeof(dst->box_max));
    memcpy(dst->capture_position, src->capture_position, sizeof(dst->capture_position));
    dst->intensity = src->intensity;
    dst->irr_width = src->irr_width;
    dst->irr_height = src->irr_height;
    dst->irr_bytes = src->irr_bytes;
    dst->rad_width = src->rad_width;
    dst->rad_height = src->rad_height;
    dst->rad_mip_count = src->rad_mip_count;
    memcpy(dst->rad_mips, src->rad_mips, sizeof(dst->rad_mips));
    dst->rad_bytes = src->rad_bytes;
    if (src->irr_bytes > 0u) {
        dst->irr_rgba16f = (uint16_t*)sage_alloc(allocator, src->irr_bytes);
        if (!dst->irr_rgba16f) goto fail;
        memcpy(dst->irr_rgba16f, src->irr_rgba16f, src->irr_bytes);
    }
    if (src->rad_bytes > 0u) {
        dst->rad_data = (uint8_t*)sage_alloc(allocator, src->rad_bytes);
        if (!dst->rad_data) goto fail;
        memcpy(dst->rad_data, src->rad_data, src->rad_bytes);
    }
    return SAGE_OK;
fail:
    sage_reflection_probe_free(dst);
    return SAGE_ERR_NOMEM;
}

SageResult sage_probe_volume_add_reflection(SageProbeVolume* vol,
                                            const SageReflectionProbe* probe) {
    SageReflectionProbe* grown;
    uint32_t n;
    if (!vol || !probe) return SAGE_ERR_ARGUMENT;
    if (vol->reflection_count >= SAGE_PROBE_MAX_REFLECTIONS) return SAGE_ERR_LIMIT;
    n = vol->reflection_count + 1u;
    grown = (SageReflectionProbe*)sage_calloc(&vol->allocator, n, sizeof(*grown));
    if (!grown) return SAGE_ERR_NOMEM;
    for (uint32_t i = 0; i < vol->reflection_count; ++i) {
        if (probe_reflection_copy(&grown[i], &vol->reflections[i], &vol->allocator) != SAGE_OK) {
            for (uint32_t j = 0; j < i; ++j) sage_reflection_probe_free(&grown[j]);
            sage_free(&vol->allocator, grown);
            return SAGE_ERR_NOMEM;
        }
    }
    if (probe_reflection_copy(&grown[vol->reflection_count], probe, &vol->allocator) != SAGE_OK) {
        for (uint32_t j = 0; j < vol->reflection_count; ++j) sage_reflection_probe_free(&grown[j]);
        sage_free(&vol->allocator, grown);
        return SAGE_ERR_NOMEM;
    }
    if (vol->reflections) {
        for (uint32_t i = 0; i < vol->reflection_count; ++i) sage_reflection_probe_free(&vol->reflections[i]);
        sage_free(&vol->allocator, vol->reflections);
    }
    vol->reflections = grown;
    vol->reflection_count = n;
    vol->header.reflection_count = n;
    return SAGE_OK;
}

/* =========================================================================
 * SAGEPRB1 Serialization
 * =========================================================================*/
static size_t probe_align16(size_t v) {
    return (v + 15u) & ~(size_t)15u;
}

SageResult sage_probe_volume_serialize(const SageProbeVolume* vol,
                                       const SageAllocator* allocator,
                                       uint8_t** out_virtual,
                                       size_t* out_virtual_size,
                                       uint8_t** out_physical,
                                       size_t* out_physical_size) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    uint32_t count, oct;
    size_t records_bytes, sh_bytes, depth_bytes;
    size_t phys = 0u, virt = 0u;
    size_t reflection_records_bytes = 0u;
    SageProbeVolumeHeader hdr;
    uint8_t* vbuf;
    uint8_t* pbuf;
    if (!vol || !out_virtual || !out_virtual_size || !out_physical || !out_physical_size) {
        return SAGE_ERR_ARGUMENT;
    }
    *out_virtual = NULL; *out_virtual_size = 0u;
    *out_physical = NULL; *out_physical_size = 0u;
    count = vol->header.probe_count;
    oct = vol->header.oct_depth;
    if (count == 0u || count != vol->header.dim_x * vol->header.dim_y * vol->header.dim_z) {
        return SAGE_ERR_ARGUMENT;
    }
    if (oct == 0u || oct > SAGE_PROBE_OCT_MAX) return SAGE_ERR_ARGUMENT;
    records_bytes = (size_t)count * sizeof(SageProbeRecord);
    sh_bytes = (size_t)count * SAGE_PROBE_SH_SPECIES * SAGE_PROBE_SH_COEFFS * 3u * sizeof(uint16_t);
    depth_bytes = (size_t)count * oct * oct * 2u * sizeof(uint16_t);
    virt = probe_align16(sizeof(SageProbeVolumeHeader));
    hdr = vol->header;
    hdr.record_offset = (uint32_t)virt;
    virt += records_bytes;

    hdr.sh_data_offset = 0u;
    phys = probe_align16(phys + sh_bytes);
    hdr.depth_data_offset = (uint32_t)phys;
    phys = probe_align16(phys + depth_bytes);
    hdr.reflection_offset = 0u;
    if (vol->reflection_count > 0u) {
        hdr.reflection_offset = (uint32_t)phys;
        reflection_records_bytes = (size_t)vol->reflection_count * sizeof(SageProbeReflectionRecord);
        phys = probe_align16(phys + reflection_records_bytes);
        for (uint32_t i = 0; i < vol->reflection_count; ++i) {
            const SageReflectionProbe* rp = &vol->reflections[i];
            phys = probe_align16(phys + rp->irr_bytes);
            phys = probe_align16(phys + rp->rad_bytes);
        }
    }
    hdr.reflection_count = vol->reflection_count;
    hdr.probe_count = count;
    hdr.oct_depth = oct;
    hdr.sh_stride = (uint32_t)(SAGE_PROBE_SH_SPECIES * SAGE_PROBE_SH_COEFFS * 3u * sizeof(uint16_t));
    hdr.depth_stride = (uint32_t)(oct * oct * 2u * sizeof(uint16_t));
    memcpy(hdr.magic, SAGE_PRBE1_MAGIC, 8u);
    hdr.version = SAGE_PRBE1_VERSION;

    vbuf = (uint8_t*)sage_calloc(&alloc, 1u, virt);
    pbuf = (uint8_t*)sage_calloc(&alloc, 1u, phys ? phys : 1u);
    if (!vbuf || !pbuf) {
        if (vbuf) sage_free(&alloc, vbuf);
        if (pbuf) sage_free(&alloc, pbuf);
        return SAGE_ERR_NOMEM;
    }
    memcpy(vbuf, &hdr, sizeof(hdr));
    memcpy(vbuf + hdr.record_offset, vol->records, records_bytes);
    {
        uint16_t* sh16 = (uint16_t*)(pbuf + hdr.sh_data_offset);
        uint16_t* d16 = (uint16_t*)(pbuf + hdr.depth_data_offset);
        for (size_t i = 0; i < (size_t)count * SAGE_PROBE_SH_SPECIES * SAGE_PROBE_SH_COEFFS * 3u; ++i) {
            sh16[i] = sage_f32_to_f16(p_finite_or_zero(vol->sh[i]));
        }
        for (size_t i = 0; i < (size_t)count * oct * oct * 2u; ++i) {
            d16[i] = sage_f32_to_f16(p_finite_or_zero(vol->depth[i]));
        }
    }
    if (vol->reflection_count > 0u) {
        size_t data_cursor = (size_t)hdr.reflection_offset + reflection_records_bytes;
        for (uint32_t i = 0; i < vol->reflection_count; ++i) {
            const SageReflectionProbe* rp = &vol->reflections[i];
            SageProbeReflectionRecord rec;
            memset(&rec, 0, sizeof(rec));
            memcpy(rec.box_min, rp->box_min, sizeof(rec.box_min));
            memcpy(rec.box_max, rp->box_max, sizeof(rec.box_max));
            memcpy(rec.capture_position, rp->capture_position, sizeof(rec.capture_position));
            rec.intensity = rp->intensity;
            rec.irr_width = rp->irr_width;
            rec.irr_height = rp->irr_height;
            rec.rad_width = rp->rad_width;
            rec.rad_height = rp->rad_height;
            rec.rad_mip_count = rp->rad_mip_count;
            data_cursor = probe_align16(data_cursor);
            rec.irr_offset = (uint32_t)data_cursor;
            rec.irr_size = (uint32_t)rp->irr_bytes;
            memcpy(pbuf + data_cursor, rp->irr_rgba16f, rp->irr_bytes);
            data_cursor = probe_align16(data_cursor + rp->irr_bytes);
            rec.rad_offset = (uint32_t)data_cursor;
            rec.rad_size = (uint32_t)rp->rad_bytes;
            memcpy(pbuf + data_cursor, rp->rad_data, rp->rad_bytes);
            memcpy(rec.rad_mips, rp->rad_mips, sizeof(rec.rad_mips));
            data_cursor = probe_align16(data_cursor + rp->rad_bytes);
            memcpy(pbuf + hdr.reflection_offset + (size_t)i * sizeof(rec), &rec, sizeof(rec));
        }
    }
    /* Re-check that the reflection data fit (defensive for hand-built volumes). */
    if (phys > 0u && vol->reflection_count > 0u) {
        const SageProbeReflectionRecord* recs =
            (const SageProbeReflectionRecord*)(pbuf + hdr.reflection_offset);
        for (uint32_t i = 0; i < vol->reflection_count; ++i) {
            if ((size_t)recs[i].irr_offset + recs[i].irr_size > phys ||
                (size_t)recs[i].rad_offset + recs[i].rad_size > phys) {
                sage_free(&alloc, vbuf);
                sage_free(&alloc, pbuf);
                return SAGE_ERR_ARGUMENT;
            }
        }
    }
    *out_virtual = vbuf;
    *out_virtual_size = virt;
    *out_physical = pbuf;
    *out_physical_size = phys;
    return SAGE_OK;
}

SageResult sage_probe_volume_deserialize(const uint8_t* virtual_bytes,
                                         size_t virtual_size,
                                         const uint8_t* physical_bytes,
                                         size_t physical_size,
                                         const SageAllocator* allocator,
                                         SageProbeVolume** out_volume) {
    const SageProbeVolumeHeader* hdr;
    SageProbeVolume* vol = NULL;
    uint32_t count, oct;
    size_t records_bytes, sh_count, depth_count;
    if (!virtual_bytes || !out_volume || virtual_size < sizeof(SageProbeVolumeHeader)) {
        return SAGE_ERR_ARGUMENT;
    }
    *out_volume = NULL;
    hdr = (const SageProbeVolumeHeader*)virtual_bytes;
    if (memcmp(hdr->magic, SAGE_PRBE1_MAGIC, 8u) != 0 || hdr->version != SAGE_PRBE1_VERSION) {
        return SAGE_ERR_ARGUMENT;
    }
    count = hdr->probe_count;
    if (count == 0u || count != hdr->dim_x * hdr->dim_y * hdr->dim_z) return SAGE_ERR_ARGUMENT;
    if (count > 65536u) return SAGE_ERR_LIMIT;
    oct = hdr->oct_depth;
    if (oct == 0u || oct > SAGE_PROBE_OCT_MAX) return SAGE_ERR_ARGUMENT;
    if (hdr->sh_stride != SAGE_PROBE_SH_SPECIES * SAGE_PROBE_SH_COEFFS * 3u * sizeof(uint16_t) ||
        hdr->depth_stride != oct * oct * 2u * sizeof(uint16_t)) {
        return SAGE_ERR_ARGUMENT;
    }
    records_bytes = (size_t)count * sizeof(SageProbeRecord);
    if ((size_t)hdr->record_offset + records_bytes > virtual_size) return SAGE_ERR_ARGUMENT;
    sh_count = (size_t)count * SAGE_PROBE_SH_SPECIES * SAGE_PROBE_SH_COEFFS * 3u;
    depth_count = (size_t)count * oct * oct * 2u;
    if (!physical_bytes ||
        (size_t)hdr->sh_data_offset + sh_count * sizeof(uint16_t) > physical_size ||
        (size_t)hdr->depth_data_offset + depth_count * sizeof(uint16_t) > physical_size) {
        return SAGE_ERR_ARGUMENT;
    }
    if (sage_probe_volume_create(hdr->dim_x, hdr->dim_y, hdr->dim_z, oct,
                                 hdr->origin, hdr->spacing, allocator, &vol) != SAGE_OK) {
        return SAGE_ERR_NOMEM;
    }
    vol->header.flags = hdr->flags;
    vol->header.bake_sun_intensity = hdr->bake_sun_intensity;
    memcpy(vol->header.bake_sky_zenith, hdr->bake_sky_zenith, sizeof(vol->header.bake_sky_zenith));
    memcpy(vol->header.bake_sky_horizon, hdr->bake_sky_horizon, sizeof(vol->header.bake_sky_horizon));
    memcpy(vol->header.bake_sun_direction, hdr->bake_sun_direction, sizeof(vol->header.bake_sun_direction));
    memcpy(vol->header.bake_sun_color, hdr->bake_sun_color, sizeof(vol->header.bake_sun_color));
    memcpy(vol->records, virtual_bytes + hdr->record_offset, records_bytes);
    {
        const uint16_t* sh16 = (const uint16_t*)(physical_bytes + hdr->sh_data_offset);
        const uint16_t* d16 = (const uint16_t*)(physical_bytes + hdr->depth_data_offset);
        vol->header.valid_count = 0u;
        for (uint32_t p = 0; p < count; ++p) {
            if (vol->records[p].flags & 1u) vol->header.valid_count++;
        }
        for (size_t i = 0; i < sh_count; ++i) vol->sh[i] = sage_f16_to_f32(sh16[i]);
        for (size_t i = 0; i < depth_count; ++i) vol->depth[i] = sage_f16_to_f32(d16[i]);
    }
    if (hdr->reflection_count > 0u) {
        if (hdr->reflection_count > SAGE_PROBE_MAX_REFLECTIONS) {
            sage_probe_volume_destroy(vol);
            return SAGE_ERR_ARGUMENT;
        }
        if ((size_t)hdr->reflection_offset +
            (size_t)hdr->reflection_count * sizeof(SageProbeReflectionRecord) > physical_size) {
            sage_probe_volume_destroy(vol);
            return SAGE_ERR_ARGUMENT;
        }
        for (uint32_t i = 0; i < hdr->reflection_count; ++i) {
            const SageProbeReflectionRecord* rec =
                (const SageProbeReflectionRecord*)(physical_bytes + hdr->reflection_offset) + i;
            SageReflectionProbe probe;
            memset(&probe, 0, sizeof(probe));
            probe.allocator = vol->allocator;
            memcpy(probe.box_min, rec->box_min, sizeof(probe.box_min));
            memcpy(probe.box_max, rec->box_max, sizeof(probe.box_max));
            memcpy(probe.capture_position, rec->capture_position, sizeof(probe.capture_position));
            probe.intensity = rec->intensity;
            probe.irr_width = rec->irr_width;
            probe.irr_height = rec->irr_height;
            probe.irr_bytes = rec->irr_size;
            probe.rad_width = rec->rad_width;
            probe.rad_height = rec->rad_height;
            probe.rad_mip_count = rec->rad_mip_count;
            memcpy(probe.rad_mips, rec->rad_mips, sizeof(probe.rad_mips));
            probe.rad_bytes = rec->rad_size;
            if ((size_t)rec->irr_offset + rec->irr_size > physical_size ||
                (size_t)rec->rad_offset + rec->rad_size > physical_size) {
                sage_probe_volume_destroy(vol);
                return SAGE_ERR_ARGUMENT;
            }
            if (probe.irr_bytes > 0u) {
                probe.irr_rgba16f = (uint16_t*)sage_alloc(&vol->allocator, probe.irr_bytes);
                if (!probe.irr_rgba16f) { sage_probe_volume_destroy(vol); return SAGE_ERR_NOMEM; }
                memcpy(probe.irr_rgba16f, physical_bytes + rec->irr_offset, probe.irr_bytes);
            }
            if (probe.rad_bytes > 0u) {
                probe.rad_data = (uint8_t*)sage_alloc(&vol->allocator, probe.rad_bytes);
                if (!probe.rad_data) {
                    if (probe.irr_rgba16f) sage_free(&vol->allocator, probe.irr_rgba16f);
                    sage_probe_volume_destroy(vol);
                    return SAGE_ERR_NOMEM;
                }
                memcpy(probe.rad_data, physical_bytes + rec->rad_offset, probe.rad_bytes);
            }
            if (sage_probe_volume_add_reflection(vol, &probe) != SAGE_OK) {
                sage_reflection_probe_free(&probe);
                sage_probe_volume_destroy(vol);
                return SAGE_ERR_NOMEM;
            }
            sage_reflection_probe_free(&probe);
        }
    }
    *out_volume = vol;
    return SAGE_OK;
}

SageResult sage_probe_volume_from_asset(const SageProbeAssetView* view,
                                        const SageAllocator* allocator,
                                        SageProbeVolume** out_volume) {
    if (!view) return SAGE_ERR_ARGUMENT;
    return sage_probe_volume_deserialize(view->virtual_bytes, view->virtual_size,
                                         view->physical_bytes, view->physical_size,
                                         allocator, out_volume);
}

/* =========================================================================
 * Offline Bake
 * =========================================================================*/
SageProbeBakeConfig sage_probe_bake_config_default(void) {
    SageProbeBakeConfig c;
    memset(&c, 0, sizeof(c));
    c.struct_version = SAGE_PRBE1_VERSION;
    c.bounds_min[0] = -4.0f; c.bounds_min[1] = 0.0f; c.bounds_min[2] = -4.0f;
    c.bounds_max[0] = 4.0f;  c.bounds_max[1] = 3.0f; c.bounds_max[2] = 4.0f;
    c.dim_x = 4u; c.dim_y = 3u; c.dim_z = 4u;
    c.oct_depth = SAGE_PROBE_OCT_DEFAULT;
    c.face_resolution = 8u;
    c.samples_per_pixel = 32u;
    c.max_bounces = 4u;
    c.depth_rays = 4u;
    c.sky_zenith[0] = 0.28f; c.sky_zenith[1] = 0.48f; c.sky_zenith[2] = 0.90f;
    c.sky_horizon[0] = 0.70f; c.sky_horizon[1] = 0.78f; c.sky_horizon[2] = 0.90f;
    c.sun_direction[0] = 0.35f; c.sun_direction[1] = 0.80f; c.sun_direction[2] = 0.48f;
    c.sun_color[0] = 1.00f; c.sun_color[1] = 0.94f; c.sun_color[2] = 0.82f;
    c.sun_intensity = 1.0f;
    c.flags = SAGE_PROBE_BAKE_SKIP_INVALID;
    return c;
}

typedef struct ProbeResolvedBake {
    uint32_t dim[3];
    uint32_t oct;
    uint32_t face_res;
    uint32_t spp;
    uint32_t bounces;
    uint32_t depth_rays;
    float spacing[3];
    float origin[3];
    float clearance;
    float far_distance;
    float sky_zenith[3];
    float sky_horizon[3];
    float sun_direction[3];
    float sun_color[3];
    uint32_t flags;
} ProbeResolvedBake;

static int probe_resolve_bake(const SageProbeBakeConfig* cfg, ProbeResolvedBake* rb) {
    float diag;
    if (!cfg || !rb) return 0;
    memset(rb, 0, sizeof(*rb));
    rb->dim[0] = cfg->dim_x ? cfg->dim_x : 1u;
    rb->dim[1] = cfg->dim_y ? cfg->dim_y : 1u;
    rb->dim[2] = cfg->dim_z ? cfg->dim_z : 1u;
    if (rb->dim[0] > 64u || rb->dim[1] > 64u || rb->dim[2] > 64u) return 0;
    rb->oct = probe_oct_depth_valid(cfg->oct_depth);
    rb->face_res = cfg->face_resolution ? cfg->face_resolution : 8u;
    if (rb->face_res < 2u) rb->face_res = 2u;
    if (rb->face_res > 128u) rb->face_res = 128u;
    rb->spp = cfg->samples_per_pixel ? cfg->samples_per_pixel : 32u;
    if (rb->spp > 1024u) rb->spp = 1024u;
    rb->bounces = cfg->max_bounces ? cfg->max_bounces : 4u;
    if (rb->bounces > 16u) rb->bounces = 16u;
    rb->depth_rays = cfg->depth_rays ? cfg->depth_rays : 4u;
    if (rb->depth_rays > 16u) rb->depth_rays = 16u;
    rb->flags = cfg->flags;
    for (int k = 0; k < 3; ++k) {
        float span = cfg->bounds_max[k] - cfg->bounds_min[k];
        if (span < 1e-4f) span = 1e-4f;
        rb->spacing[k] = rb->dim[k] > 1u ? span / (float)(rb->dim[k] - 1u) : span;
        if (rb->spacing[k] < 1e-4f) rb->spacing[k] = 1e-4f;
        rb->origin[k] = rb->dim[k] > 1u ? cfg->bounds_min[k]
                                        : 0.5f * (cfg->bounds_min[k] + cfg->bounds_max[k]);
        rb->sky_zenith[k] = cfg->sky_zenith[k];
        rb->sky_horizon[k] = cfg->sky_horizon[k];
        rb->sun_direction[k] = cfg->sun_direction[k];
        rb->sun_color[k] = cfg->sun_color[k] * (cfg->sun_intensity > 0.0f ? cfg->sun_intensity : 1.0f);
        diag = cfg->bounds_max[k] - cfg->bounds_min[k];
        (void)diag;
    }
    if (!p_norm3(rb->sun_direction)) { rb->sun_direction[0] = 0.0f; rb->sun_direction[1] = 1.0f; rb->sun_direction[2] = 0.0f; }
    {
        float dx = cfg->bounds_max[0] - cfg->bounds_min[0];
        float dy = cfg->bounds_max[1] - cfg->bounds_min[1];
        float dz = cfg->bounds_max[2] - cfg->bounds_min[2];
        float diagonal = sqrtf(dx * dx + dy * dy + dz * dz);
        rb->far_distance = 4.0f * diagonal + 100.0f;
        rb->clearance = cfg->probe_clearance > 0.0f ? cfg->probe_clearance
                                                    : 0.25f * fminf(rb->spacing[0], fminf(rb->spacing[1], rb->spacing[2]));
        if (rb->clearance < 1e-3f) rb->clearance = 1e-3f;
    }
    return 1;
}

static void probe_cube_face_basis(uint32_t face, float fwd[3], float right[3], float up[3]) {
    static const float f[6][3] = {
        {  1,  0,  0 }, { -1,  0,  0 }, {  0,  1,  0 },
        {  0, -1,  0 }, {  0,  0,  1 }, {  0,  0, -1 }
    };
    static const float r[6][3] = {
        {  0,  0, -1 }, {  0,  0,  1 }, {  1,  0,  0 },
        {  1,  0,  0 }, {  1,  0,  0 }, { -1,  0,  0 }
    };
    static const float u[6][3] = {
        {  0,  1,  0 }, {  0,  1,  0 }, {  0,  0,  1 },
        {  0,  0, -1 }, {  0,  1,  0 }, {  0,  1,  0 }
    };
    memcpy(fwd, f[face % 6u], sizeof(float) * 3u);
    memcpy(right, r[face % 6u], sizeof(float) * 3u);
    memcpy(up, u[face % 6u], sizeof(float) * 3u);
}

static void probe_accumulate_face_sh(const float* radiance,
                                     uint32_t R,
                                     const float fwd[3],
                                     const float right[3],
                                     const float up[3],
                                     float acc[4][3]) {
    const float tan_half = 1.0f; /* 90 degree vertical FOV */
    const float dxy = 2.0f * tan_half / (float)R;
    for (uint32_t y = 0; y < R; ++y) {
        float ndc_y = 1.0f - 2.0f * (((float)y + 0.5f) / (float)R);
        for (uint32_t x = 0; x < R; ++x) {
            float ndc_x = 2.0f * (((float)x + 0.5f) / (float)R) - 1.0f;
            float u = ndc_x * tan_half;
            float v = ndc_y * tan_half;
            float dir[3];
            float solid;
            const float* pix = radiance + ((size_t)y * R + x) * 4u;
            dir[0] = fwd[0] + right[0] * u + up[0] * v;
            dir[1] = fwd[1] + right[1] * u + up[1] * v;
            dir[2] = fwd[2] + right[2] * u + up[2] * v;
            if (!p_norm3(dir)) continue;
            /* Exact solid angle of a tangent-plane pixel for a 90 deg camera. */
            solid = (dxy * dxy) / powf(1.0f + u * u + v * v, 1.5f);
            for (int k = 0; k < 3; ++k) {
                float L = p_finite_or_zero(pix[k]);
                if (L < 0.0f) L = 0.0f;
                acc[0][k] += L * SAGE_PROBE_SH_Y00 * solid;
                acc[1][k] += L * SAGE_PROBE_SH_Y1 * dir[1] * solid;
                acc[2][k] += L * SAGE_PROBE_SH_Y1 * dir[2] * solid;
                acc[3][k] += L * SAGE_PROBE_SH_Y1 * dir[0] * solid;
            }
        }
    }
}

static SageResult probe_trace_pass(SageRayTracer* rt,
                                   const SageRtScene* scene,
                                   SageRtFrameBuffers* bufs,
                                   const float pos[3],
                                   const ProbeResolvedBake* rb,
                                   const float sun_color[3],
                                   const float sky_zenith[3],
                                   const float sky_horizon[3],
                                   uint32_t seed,
                                   float acc[4][3]) {
    memset(acc, 0, sizeof(float) * 12u);
    for (uint32_t face = 0; face < 6u; ++face) {
        float fwd[3], right[3], up[3];
        SageRtFrameParams params;
        memset(&params, 0, sizeof(params));
        probe_cube_face_basis(face, fwd, right, up);
        memcpy(params.cam_pos, pos, sizeof(float) * 3u);
        memcpy(params.cam_forward, fwd, sizeof(float) * 3u);
        memcpy(params.cam_right, right, sizeof(float) * 3u);
        memcpy(params.cam_up, up, sizeof(float) * 3u);
        params.fov_y_rad = 0.5f * P_PI;
        memcpy(params.sun_dir, rb->sun_direction, sizeof(float) * 3u);
        memcpy(params.sun_color, sun_color, sizeof(float) * 3u);
        memcpy(params.sky_zenith, sky_zenith, sizeof(float) * 3u);
        memcpy(params.sky_horizon, sky_horizon, sizeof(float) * 3u);
        params.frame_index = seed + face * 7u;
        params.enable_ssr = 0;
        params.enable_sdf_gi = 0;
        params.sparse_quarter = 0;
        params.samples_per_pixel = rb->spp;
        params.max_bounces = rb->bounces;
        params.enable_random_walk_sss = -1;
        params.enable_dispersion = -1;
        {
            SageResult tr = sage_rt_trace_frame(rt, scene, &params, bufs);
            if (tr != SAGE_OK) return tr;
        }
        probe_accumulate_face_sh(bufs->noisy_radiance_rgba, rb->face_res, fwd, right, up, acc);
    }
    return SAGE_OK;
}

static void probe_bake_oct_depth(const SageRtScene* scene,
                                 const ProbeResolvedBake* rb,
                                 const float pos[3],
                                 uint32_t seed,
                                 float* out_mean_var,
                                 float* out_sky_visibility,
                                 uint32_t* out_close_texels,
                                 SageProbeBakeStats* stats) {
    uint32_t n = rb->oct;
    uint32_t rays = rb->depth_rays;
    uint32_t unoccluded = 0u, total = 0u, close = 0u;
    uint32_t sqrt_rays = 1u;
    while (sqrt_rays * sqrt_rays < rays) sqrt_rays++;
    for (uint32_t ty = 0; ty < n; ++ty) {
        for (uint32_t tx = 0; tx < n; ++tx) {
            double sum = 0.0, sum2 = 0.0;
            uint32_t close_here = 0u;
            for (uint32_t s = 0; s < rays; ++s) {
                uint32_t sx = s % sqrt_rays;
                uint32_t sy = (s / sqrt_rays) % sqrt_rays;
                float u = ((float)tx + ((float)sx + 0.5f) / (float)sqrt_rays) / (float)n;
                float v = ((float)ty + ((float)sy + 0.5f) / (float)sqrt_rays) / (float)n;
                float dir[3];
                SageRtHit hit;
                float dist;
                sage_probe_oct_decode(u, v, dir);
                if (sage_rt_scene_trace_ray(scene, pos, dir, 1e-4f, rb->far_distance, &hit) && hit.hit) {
                    dist = hit.t;
                    if (dist < rb->clearance) close_here++;
                } else {
                    dist = rb->far_distance;
                    unoccluded++;
                }
                sum += (double)dist;
                sum2 += (double)dist * (double)dist;
                total++;
                if (stats) stats->depth_rays++;
            }
            out_mean_var[((size_t)ty * n + tx) * 2u + 0u] = (float)(sum / (double)rays);
            out_mean_var[((size_t)ty * n + tx) * 2u + 1u] = (float)(sum2 / (double)rays);
            if (close_here * 2u >= rays) close++;
        }
    }
    (void)seed;
    if (out_sky_visibility) {
        *out_sky_visibility = total ? (float)unoccluded / (float)total : 0.0f;
    }
    if (out_close_texels) *out_close_texels = close;
}

static int32_t probe_check_solid(const SageRtScene* scene,
                                 const ProbeResolvedBake* rb,
                                 const float pos[3]) {
    static const float axes[6][3] = {
        { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
    };
    uint32_t inside = 0u;
    uint32_t prim_count = sage_rt_scene_primitive_count(scene);
    const SageRtPrimitive* prims = sage_rt_scene_primitives(scene);
    /* Analytic primitives report entry intersections only, so rays cast from
     * inside a solid box/sphere miss it. Test containment explicitly. */
    for (uint32_t i = 0; i < prim_count; ++i) {
        int32_t type = (int32_t)prims[i].emissive_meta[3];
        if (type == (int32_t)SAGE_RT_PRIM_SPHERE) {
            float d[3] = { pos[0] - prims[i].v0[0], pos[1] - prims[i].v0[1], pos[2] - prims[i].v0[2] };
            float r = prims[i].v0[3];
            if (p_dot3(d, d) < (r - 1e-3f) * (r - 1e-3f)) return 0;
        } else if (type == (int32_t)SAGE_RT_PRIM_BOX) {
            if (pos[0] > prims[i].v0[0] + 1e-3f && pos[0] < prims[i].v1[0] - 1e-3f &&
                pos[1] > prims[i].v0[1] + 1e-3f && pos[1] < prims[i].v1[1] - 1e-3f &&
                pos[2] > prims[i].v0[2] + 1e-3f && pos[2] < prims[i].v1[2] - 1e-3f) {
                return 0;
            }
        }
    }
    for (uint32_t a = 0; a < 6u; ++a) {
        SageRtHit hit;
        if (sage_rt_scene_trace_ray(scene, pos, axes[a], 1e-5f, rb->clearance, &hit) && hit.hit) {
            /* A surface whose outward face matches the ray direction means the
             * probe is embedded in solid geometry. */
            if (p_dot3(hit.normal, axes[a]) > 0.2f) inside++;
        }
    }
    return inside >= 3u ? 0 : 1;
}

static SageResult probe_bake_one(const SageRtScene* scene,
                                 SageRayTracer* rt,
                                 SageRtFrameBuffers* bufs,
                                 const ProbeResolvedBake* rb,
                                 const float pos[3],
                                 uint32_t seed,
                                 float sky_sh[4][3],
                                 float sun_sh[4][3],
                                 float static_sh[4][3],
                                 float* depth_mean_var,
                                 int32_t* out_valid,
                                 float* out_sky_vis,
                                 SageProbeBakeStats* stats) {
    float full[4][3], sky_only[4][3], emitter[4][3];
    float zero3[3] = { 0.0f, 0.0f, 0.0f };
    uint32_t close_texels = 0u;
    int32_t solid = probe_check_solid(scene, rb, pos);
    SageResult res;
    memset(sky_sh, 0, sizeof(float) * 12u);
    memset(sun_sh, 0, sizeof(float) * 12u);
    memset(static_sh, 0, sizeof(float) * 12u);
    memset(depth_mean_var, 0, sizeof(float) * (size_t)rb->oct * rb->oct * 2u);
    if (!solid) {
        *out_valid = 0;
        if (out_sky_vis) *out_sky_vis = 0.0f;
        return SAGE_OK;
    }
    if ((rb->flags & SAGE_PROBE_BAKE_EMITTERS_ONLY) != 0u) {
        res = probe_trace_pass(rt, scene, bufs, pos, rb, zero3, zero3, zero3,
                               seed, emitter);
        if (res != SAGE_OK) return res;
        memcpy(full, emitter, sizeof(full));
        memcpy(sky_only, emitter, sizeof(sky_only));
    } else {
        res = probe_trace_pass(rt, scene, bufs, pos, rb, rb->sun_color,
                               rb->sky_zenith, rb->sky_horizon, seed, full);
        if (res != SAGE_OK) return res;
        res = probe_trace_pass(rt, scene, bufs, pos, rb, zero3,
                               rb->sky_zenith, rb->sky_horizon, seed, sky_only);
        if (res != SAGE_OK) return res;
        res = probe_trace_pass(rt, scene, bufs, pos, rb, zero3, zero3, zero3,
                               seed, emitter);
        if (res != SAGE_OK) return res;
    }
    for (int c = 0; c < 4; ++c) {
        for (int k = 0; k < 3; ++k) {
            sky_sh[c][k] = sky_only[c][k] - emitter[c][k];
            sun_sh[c][k] = full[c][k] - sky_only[c][k];
            static_sh[c][k] = emitter[c][k];
        }
    }
    probe_bake_oct_depth(scene, rb, pos, seed + 307u, depth_mean_var, out_sky_vis,
                         &close_texels, stats);
    {
        uint32_t n2 = rb->oct * rb->oct;
        int32_t valid = (close_texels * 4u < n2 * 3u) ? 1 : 0;
        *out_valid = valid;
        if (!valid && (stats != NULL)) stats->probes_rejected++;
    }
    if (stats) {
        uint32_t passes = ((rb->flags & SAGE_PROBE_BAKE_EMITTERS_ONLY) != 0u) ? 1u : 3u;
        stats->face_rays += (uint64_t)6u * rb->face_res * rb->face_res * rb->spp * passes;
    }
    return SAGE_OK;
}

SageResult sage_probe_bake_volume_traced(const SageRtScene* scene,
                                         SageRayTracer* tracer,
                                         const SageProbeBakeConfig* config,
                                         const SageAllocator* allocator,
                                         SageProbeVolume** out_volume,
                                         SageProbeBakeStats* out_stats) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    ProbeResolvedBake rb;
    SageProbeVolume* vol = NULL;
    SageRtFrameBuffers bufs;
    uint32_t count;
    SageResult res;
    if (!scene || !tracer || !config || !out_volume) return SAGE_ERR_ARGUMENT;
    *out_volume = NULL;
    if (!probe_resolve_bake(config, &rb)) return SAGE_ERR_ARGUMENT;
    count = rb.dim[0] * rb.dim[1] * rb.dim[2];
    if (sage_probe_volume_create(rb.dim[0], rb.dim[1], rb.dim[2], rb.oct,
                                 rb.origin, rb.spacing, &alloc, &vol) != SAGE_OK) {
        return SAGE_ERR_NOMEM;
    }
    memcpy(vol->header.bake_sky_zenith, rb.sky_zenith, sizeof(rb.sky_zenith));
    memcpy(vol->header.bake_sky_horizon, rb.sky_horizon, sizeof(rb.sky_horizon));
    memcpy(vol->header.bake_sun_direction, rb.sun_direction, sizeof(rb.sun_direction));
    memcpy(vol->header.bake_sun_color, rb.sun_color, sizeof(rb.sun_color));
    vol->header.bake_sun_intensity = config->sun_intensity > 0.0f ? config->sun_intensity : 1.0f;
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));

    memset(&bufs, 0, sizeof(bufs));
    if (sage_rt_buffers_alloc(rb.face_res, rb.face_res, &alloc, &bufs) != SAGE_OK) {
        sage_probe_volume_destroy(vol);
        return SAGE_ERR_NOMEM;
    }
    for (uint32_t z = 0; z < rb.dim[2]; ++z) {
        for (uint32_t y = 0; y < rb.dim[1]; ++y) {
            for (uint32_t x = 0; x < rb.dim[0]; ++x) {
                float pos[3];
                float sky_sh[4][3], sun_sh[4][3], static_sh[4][3];
                float sky_vis = 0.0f;
                int32_t valid = 0;
                float* depth = NULL;
                uint32_t idx = x + rb.dim[0] * (y + rb.dim[1] * z);
                size_t oct_elems = (size_t)rb.oct * rb.oct * 2u;
                pos[0] = rb.origin[0] + (float)x * rb.spacing[0];
                pos[1] = rb.origin[1] + (float)y * rb.spacing[1];
                pos[2] = rb.origin[2] + (float)z * rb.spacing[2];
                depth = vol->depth + (size_t)idx * oct_elems; /* bake directly in place */
                res = probe_bake_one(scene, tracer, &bufs, &rb, pos,
                                     idx * 977u + 1u, sky_sh, sun_sh, static_sh,
                                     depth, &valid, &sky_vis, out_stats);
                if (res != SAGE_OK) {
                    sage_rt_buffers_free(&bufs, &alloc);
                    sage_probe_volume_destroy(vol);
                    return res;
                }
                if (!valid && (config->flags & SAGE_PROBE_BAKE_SKIP_INVALID)) {
                    memset(depth, 0, sizeof(float) * oct_elems);
                    memset(sky_sh, 0, sizeof(sky_sh));
                    memset(sun_sh, 0, sizeof(sun_sh));
                    memset(static_sh, 0, sizeof(static_sh));
                }
                res = sage_probe_volume_set_probe(vol, x, y, z, sky_sh, sun_sh, static_sh,
                                                  depth, valid, sky_vis);
                if (res != SAGE_OK) {
                    sage_rt_buffers_free(&bufs, &alloc);
                    sage_probe_volume_destroy(vol);
                    return res;
                }
                if (out_stats) {
                    out_stats->probes_total++;
                    if (valid) out_stats->probes_valid++;
                }
            }
        }
    }
    if (out_stats) {
        out_stats->max_bounces = rb.bounces;
    }
    sage_rt_buffers_free(&bufs, &alloc);
    *out_volume = vol;
    return SAGE_OK;
}

SageResult sage_probe_bake_volume(const SageRtScene* scene,
                                  const SageProbeBakeConfig* config,
                                  const SageAllocator* allocator,
                                  SageProbeVolume** out_volume,
                                  SageProbeBakeStats* out_stats) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    ProbeResolvedBake rb;
    SageRtConfig tcfg;
    SageRayTracer* rt;
    SageResult res;
    if (!scene || !config) return SAGE_ERR_ARGUMENT;
    if (!probe_resolve_bake(config, &rb)) return SAGE_ERR_ARGUMENT;
    memset(&tcfg, 0, sizeof(tcfg));
    tcfg = sage_rt_config_default();
    tcfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    tcfg.width = rb.face_res;
    tcfg.height = rb.face_res;
    rt = sage_rt_create(&tcfg, &alloc);
    if (!rt) return SAGE_ERR_UNSUPPORTED;
    res = sage_probe_bake_volume_traced(scene, rt, config, &alloc, out_volume, out_stats);
    sage_rt_destroy(rt);
    return res;
}

/* =========================================================================
 * Local Reflection Probe Bake
 * =========================================================================*/
static void probe_equirect_direction(uint32_t x, uint32_t y, uint32_t w, uint32_t h, float out[3]) {
    float u = ((float)x + 0.5f) / (float)w;
    float v = ((float)y + 0.5f) / (float)h;
    float phi = (u - 0.5f) * P_TWO_PI;
    float theta = v * P_PI;
    float st = sinf(theta);
    out[0] = st * cosf(phi);
    out[1] = cosf(theta);
    out[2] = st * sinf(phi);
}

static void probe_cube_lookup(const float dir[3], uint32_t R, uint32_t* out_face,
                              uint32_t* out_x, uint32_t* out_y) {
    float ax = fabsf(dir[0]), ay = fabsf(dir[1]), az = fabsf(dir[2]);
    uint32_t face;
    float sc, tc;
    if (ax >= ay && ax >= az) face = dir[0] >= 0.0f ? 0u : 1u;
    else if (ay >= az) face = dir[1] >= 0.0f ? 2u : 3u;
    else face = dir[2] >= 0.0f ? 4u : 5u;
    switch (face) {
    case 0: sc = -dir[2] / ax; tc = dir[1] / ax; break;
    case 1: sc = dir[2] / ax;  tc = dir[1] / ax; break;
    case 2: sc = dir[0] / ay;  tc = dir[2] / ay; break;
    case 3: sc = dir[0] / ay;  tc = -dir[2] / ay; break;
    case 4: sc = dir[0] / az;  tc = dir[1] / az; break;
    default: sc = -dir[0] / az; tc = dir[1] / az; break;
    }
    {
        float fx = (sc * 0.5f + 0.5f) * (float)R;
        float fy = (1.0f - (tc * 0.5f + 0.5f)) * (float)R;
        int32_t ix = (int32_t)fx;
        int32_t iy = (int32_t)fy;
        if (ix < 0) ix = 0; if (ix > (int32_t)R - 1) ix = (int32_t)R - 1;
        if (iy < 0) iy = 0; if (iy > (int32_t)R - 1) iy = (int32_t)R - 1;
        *out_face = face;
        *out_x = (uint32_t)ix;
        *out_y = (uint32_t)iy;
    }
}

SageResult sage_reflection_probe_bake(const SageRtScene* scene,
                                      const SageProbeBakeConfig* config,
                                      const float box_min[3],
                                      const float box_max[3],
                                      const float capture_pos[3],
                                      uint32_t equirect_width,
                                      uint32_t equirect_height,
                                      const SageAllocator* allocator,
                                      SageReflectionProbe* out_probe,
                                      SageProbeBakeStats* out_stats) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    ProbeResolvedBake rb;
    SageRtConfig tcfg;
    SageRayTracer* rt = NULL;
    SageRtFrameBuffers bufs;
    float* faces[6] = { NULL, NULL, NULL, NULL, NULL, NULL };
    float* hdr = NULL;
    uint32_t R;
    uint32_t eq_w, eq_h;
    uint16_t* irr = NULL;
    uint16_t* rad = NULL;
    size_t rad_bytes;
    SageIblMipDesc mips[SAGE_IBL1_MAX_MIPS];
    size_t total_rad_texels = 0u;
    uint32_t rad_mips = 5u;
    uint32_t rad_w = 128u, rad_h = 64u;
    uint32_t irr_w = 64u, irr_h = 32u;
    SageResult res = SAGE_ERR_ARGUMENT;
    if (!scene || !config || !box_min || !box_max || !capture_pos || !out_probe) return SAGE_ERR_ARGUMENT;
    memset(out_probe, 0, sizeof(*out_probe));
    memset(&bufs, 0, sizeof(bufs));
    if (!probe_resolve_bake(config, &rb)) return SAGE_ERR_ARGUMENT;
    R = rb.face_res;
    eq_w = equirect_width ? equirect_width : 128u;
    eq_h = equirect_height ? equirect_height : 64u;
    if (eq_w < 8u) eq_w = 8u;
    if (eq_h < 4u) eq_h = 4u;
    if (eq_w > 1024u) eq_w = 1024u;
    if (eq_h > 512u) eq_h = 512u;

    memset(&tcfg, 0, sizeof(tcfg));
    tcfg = sage_rt_config_default();
    tcfg.preferred_backend = SAGE_RT_BACKEND_CPU_REF;
    tcfg.width = R;
    tcfg.height = R;
    rt = sage_rt_create(&tcfg, &alloc);
    if (!rt) return SAGE_ERR_UNSUPPORTED;
    if (sage_rt_buffers_alloc(R, R, &alloc, &bufs) != SAGE_OK) {
        sage_rt_destroy(rt);
        return SAGE_ERR_NOMEM;
    }
    for (uint32_t face = 0; face < 6u; ++face) {
        float fwd[3], right[3], up[3];
        SageRtFrameParams params;
        faces[face] = (float*)sage_alloc(&alloc, (size_t)R * R * 4u * sizeof(float));
        if (!faces[face]) { res = SAGE_ERR_NOMEM; goto cleanup; }
        probe_cube_face_basis(face, fwd, right, up);
        memset(&params, 0, sizeof(params));
        memcpy(params.cam_pos, capture_pos, sizeof(float) * 3u);
        memcpy(params.cam_forward, fwd, sizeof(float) * 3u);
        memcpy(params.cam_right, right, sizeof(float) * 3u);
        memcpy(params.cam_up, up, sizeof(float) * 3u);
        params.fov_y_rad = 0.5f * P_PI;
        memcpy(params.sun_dir, rb.sun_direction, sizeof(float) * 3u);
        memcpy(params.sun_color, rb.sun_color, sizeof(float) * 3u);
        memcpy(params.sky_zenith, rb.sky_zenith, sizeof(float) * 3u);
        memcpy(params.sky_horizon, rb.sky_horizon, sizeof(float) * 3u);
        params.frame_index = 9001u + face * 13u;
        params.samples_per_pixel = rb.spp;
        params.max_bounces = rb.bounces;
        params.enable_random_walk_sss = -1;
        params.enable_dispersion = -1;
        if (sage_rt_trace_frame(rt, scene, &params, &bufs) != SAGE_OK) {
            res = SAGE_ERR_RENDER;
            goto cleanup;
        }
        memcpy(faces[face], bufs.noisy_radiance_rgba, (size_t)R * R * 4u * sizeof(float));
        if (out_stats) out_stats->face_rays += (uint64_t)R * R * rb.spp;
    }
    hdr = (float*)sage_alloc(&alloc, (size_t)eq_w * eq_h * 4u * sizeof(float));
    if (!hdr) { res = SAGE_ERR_NOMEM; goto cleanup; }
    for (uint32_t y = 0; y < eq_h; ++y) {
        for (uint32_t x = 0; x < eq_w; ++x) {
            float dir[3];
            uint32_t face, cx, cy;
            float* dst = hdr + ((size_t)y * eq_w + x) * 4u;
            probe_equirect_direction(x, y, eq_w, eq_h, dir);
            probe_cube_lookup(dir, R, &face, &cx, &cy);
            {
                const float* src = faces[face] + ((size_t)cy * R + cx) * 4u;
                dst[0] = p_finite_or_zero(src[0] > 0.0f ? src[0] : 0.0f);
                dst[1] = p_finite_or_zero(src[1] > 0.0f ? src[1] : 0.0f);
                dst[2] = p_finite_or_zero(src[2] > 0.0f ? src[2] : 0.0f);
                dst[3] = 1.0f;
            }
        }
    }
    irr = (uint16_t*)sage_calloc(&alloc, (size_t)irr_w * irr_h * 4u, sizeof(uint16_t));
    if (!irr) { res = SAGE_ERR_NOMEM; goto cleanup; }
    {
        uint32_t mw = rad_w, mh = rad_h;
        for (uint32_t m = 0; m < rad_mips; ++m) {
            total_rad_texels += (size_t)mw * mh;
            mw = mw > 1u ? mw / 2u : 1u;
            mh = mh > 1u ? mh / 2u : 1u;
        }
    }
    rad = (uint16_t*)sage_calloc(&alloc, total_rad_texels * 4u, sizeof(uint16_t));
    if (!rad) { res = SAGE_ERR_NOMEM; goto cleanup; }
    if (sage_ibl_convolve_equirect_f32(hdr, eq_w, eq_h, irr_w, irr_h, 64u, irr,
                                       rad_w, rad_h, rad_mips, 48u, rad) != SAGE_OK) {
        res = SAGE_ERR_RENDER;
        goto cleanup;
    }
    rad_bytes = 0u;
    {
        uint32_t mw = rad_w, mh = rad_h;
        size_t texel_off = 0u;
        for (uint32_t m = 0; m < rad_mips; ++m) {
            size_t sz = (size_t)mw * mh * 8u;
            rad_bytes = probe_align16(rad_bytes);
            mips[m].width = mw;
            mips[m].height = mh;
            mips[m].data_offset = (uint32_t)rad_bytes;
            mips[m].data_size = (uint32_t)sz;
            mips[m].roughness = (rad_mips > 1u) ? ((float)m / (float)(rad_mips - 1u)) : 0.0f;
            mips[m].reserved = 0u;
            rad_bytes += sz;
            texel_off += (size_t)mw * mh;
            mw = mw > 1u ? mw / 2u : 1u;
            mh = mh > 1u ? mh / 2u : 1u;
        }
        (void)texel_off;
    }
    out_probe->allocator = alloc;
    memcpy(out_probe->box_min, box_min, sizeof(out_probe->box_min));
    memcpy(out_probe->box_max, box_max, sizeof(out_probe->box_max));
    memcpy(out_probe->capture_position, capture_pos, sizeof(out_probe->capture_position));
    out_probe->intensity = 1.0f;
    out_probe->irr_width = irr_w;
    out_probe->irr_height = irr_h;
    out_probe->irr_bytes = (size_t)irr_w * irr_h * 4u * sizeof(uint16_t);
    out_probe->irr_rgba16f = (uint16_t*)sage_alloc(&alloc, out_probe->irr_bytes);
    if (!out_probe->irr_rgba16f) { res = SAGE_ERR_NOMEM; goto cleanup; }
    memcpy(out_probe->irr_rgba16f, irr, out_probe->irr_bytes);
    out_probe->rad_width = rad_w;
    out_probe->rad_height = rad_h;
    out_probe->rad_mip_count = rad_mips;
    memcpy(out_probe->rad_mips, mips, sizeof(mips));
    out_probe->rad_bytes = rad_bytes;
    out_probe->rad_data = (uint8_t*)sage_alloc(&alloc, rad_bytes ? rad_bytes : 1u);
    if (!out_probe->rad_data) { res = SAGE_ERR_NOMEM; goto cleanup; }
    {
        /* Repack the tightly packed convolution output into the aligned mip layout. */
        uint32_t mw = rad_w, mh = rad_h;
        size_t texel_off = 0u;
        memset(out_probe->rad_data, 0, rad_bytes);
        for (uint32_t m = 0; m < rad_mips; ++m) {
            size_t sz = (size_t)mw * mh * 8u;
            memcpy(out_probe->rad_data + mips[m].data_offset, rad + texel_off * 4u, sz);
            texel_off += (size_t)mw * mh;
            mw = mw > 1u ? mw / 2u : 1u;
            mh = mh > 1u ? mh / 2u : 1u;
        }
    }
    res = SAGE_OK;

cleanup:
    for (int i = 0; i < 6; ++i) { if (faces[i]) sage_free(&alloc, faces[i]); }
    if (hdr) sage_free(&alloc, hdr);
    if (irr) sage_free(&alloc, irr);
    if (rad) sage_free(&alloc, rad);
    if (rt) sage_rt_destroy(rt);
    sage_rt_buffers_free(&bufs, &alloc);
    if (res != SAGE_OK) sage_reflection_probe_free(out_probe);
    return res;
}

/* =========================================================================
 * Dynamic (DDGI-style) Probe Update
 * =========================================================================*/
SageResult sage_probe_dynamic_init(SageProbeDynamic* dyn,
                                   SageProbeVolume* volume,
                                   SageRayTracer* tracer,
                                   const SageRtScene* scene,
                                   const SageProbeBakeConfig* config) {
    if (!dyn || !volume || !tracer || !scene || !config) return SAGE_ERR_ARGUMENT;
    memset(dyn, 0, sizeof(*dyn));
    dyn->volume = volume;
    dyn->tracer = tracer;
    dyn->scene = scene;
    dyn->config = *config;
    dyn->cursor = 0u;
    return SAGE_OK;
}

uint32_t sage_probe_dynamic_update(SageProbeDynamic* dyn, uint32_t probes_per_frame) {
    ProbeResolvedBake rb;
    SageRtFrameBuffers bufs;
    SageAllocator alloc;
    uint32_t done = 0u;
    if (!dyn || !dyn->volume || !dyn->tracer || !dyn->scene) return 0u;
    if (!probe_resolve_bake(&dyn->config, &rb)) return 0u;
    if (dyn->volume->header.dim_x != rb.dim[0] ||
        dyn->volume->header.dim_y != rb.dim[1] ||
        dyn->volume->header.dim_z != rb.dim[2] ||
        dyn->volume->header.oct_depth != rb.oct) {
        return 0u;
    }
    alloc = dyn->volume->allocator;
    memset(&bufs, 0, sizeof(bufs));
    if (sage_rt_buffers_alloc(rb.face_res, rb.face_res, &alloc, &bufs) != SAGE_OK) return 0u;
    for (uint32_t n = 0; n < probes_per_frame; ++n) {
        uint32_t idx = (dyn->cursor + n) % dyn->volume->header.probe_count;
        uint32_t x = idx % rb.dim[0];
        uint32_t rem = idx / rb.dim[0];
        uint32_t y = rem % rb.dim[1];
        uint32_t z = rem / rb.dim[1];
        float pos[3];
        float sky_sh[4][3], sun_sh[4][3], static_sh[4][3], sky_vis = 0.0f;
        int32_t valid = 0;
        float depth_scratch[SAGE_PROBE_OCT_MAX * SAGE_PROBE_OCT_MAX * 2];
        SageResult res;
        pos[0] = rb.origin[0] + (float)x * rb.spacing[0];
        pos[1] = rb.origin[1] + (float)y * rb.spacing[1];
        pos[2] = rb.origin[2] + (float)z * rb.spacing[2];
        res = probe_bake_one(dyn->scene, dyn->tracer, &bufs, &rb, pos,
                             (dyn->frames * 131u + idx) * 977u + 1u,
                             sky_sh, sun_sh, static_sh, depth_scratch, &valid, &sky_vis, NULL);
        if (res == SAGE_OK) {
            (void)sage_probe_volume_set_probe(dyn->volume, x, y, z, sky_sh, sun_sh,
                                              static_sh, depth_scratch, valid, sky_vis);
            done++;
        }
    }
    sage_rt_buffers_free(&bufs, &alloc);
    dyn->cursor = (dyn->cursor + done) % (dyn->volume->header.probe_count ? dyn->volume->header.probe_count : 1u);
    dyn->probes_updated += done;
    dyn->frames++;
    return done;
}
