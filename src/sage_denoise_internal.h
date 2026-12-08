/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SAGE_DENOISE_INTERNAL_H
#define SAGE_DENOISE_INTERNAL_H
#include "sage/sage_denoise.h"
#include <math.h>
static int dn_valid_separated_guides(const SageRtFrameBuffers* input) {
    size_t n = (size_t)input->width * input->height;
    const float* guides[3] = {input->diffuse_radiance_rgba, input->specular_radiance_rgba,
                              input->transmission_radiance_rgba};
    int use_sep = guides[0] && guides[1] && guides[2];
    /* Alpha marks valid guides, including black and pure green/blue frames. */
    for (size_t i = 0; use_sep && i < n; ++i) {
        for (int c = 0; c < 3; ++c)
            if (guides[c][4 * i + 3] != 1.0f)
                use_sep = 0;
        for (int k = 0; k < 3; ++k) {
            float total = guides[0][4 * i + k] + guides[1][4 * i + k] + guides[2][4 * i + k];
            float noisy = input->noisy_radiance_rgba[4 * i + k];
            if (!isfinite(total) || fabsf(total - noisy) > 1e-4f * (1.0f + fabsf(noisy)))
                use_sep = 0;
        }
    }
    return use_sep;
}

static void dn_get_demod_factor(const SageRtFrameBuffers* input,
                                int channel,
                                int separated,
                                int enable_demod,
                                float floor_val,
                                size_t idx,
                                float out_f[3]) {
    out_f[0] = out_f[1] = out_f[2] = 1.0f;
    if (!enable_demod || !input) return;
    if (input->gbuf_albedo_depth[4u * idx + 3u] <= 0.0f) return; /* sky */
    const float* guide = NULL;
    if (channel == 0) {
        if (input->diffuse_albedo_rgba && input->diffuse_albedo_rgba[4u * idx + 3u] == 1.0f) {
            guide = &input->diffuse_albedo_rgba[4u * idx];
        } else {
            float s = input->gbuf_albedo_depth[4u * idx] +
                      input->gbuf_albedo_depth[4u * idx + 1u] +
                      input->gbuf_albedo_depth[4u * idx + 2u];
            if (s > 1e-4f) guide = &input->gbuf_albedo_depth[4u * idx];
        }
    } else if (channel == 1 && separated) {
        if (input->specular_albedo_rgba && input->specular_albedo_rgba[4u * idx + 3u] == 1.0f) {
            guide = &input->specular_albedo_rgba[4u * idx];
        }
    }
    if (!guide) return;
    for (int k = 0; k < 3; ++k) {
        float v = guide[k];
        if (!isfinite(v) || v < floor_val) v = floor_val;
        else if (v > 1.0f) v = 1.0f;
        out_f[k] = v;
    }
}

#endif
