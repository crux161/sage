/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Shared three-tier shader bundle for the SAGE reference scene:
 *   - Grade 3 · Brush: Vulkan 1.1/1.2 SPIR-V (kumo_pong_spv.h)
 *   - Grade 2 · Paper: GLSL 330 Core and ESSL 310 (#version 310 es)
 *   - Grade 1 · Ink:   CPU software fragment callback (1-LSB golden oracle)
 *
 * All three tiers consume the exact same 112-byte SagePongPush payload.
 */
#ifndef SAGE_PONG_SHADERS_H
#define SAGE_PONG_SHADERS_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "kumo_pong_spv.h"
#include "sage_ecs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SagePongPush {
    float res_x;
    float res_y;
    float time_s;
    uint32_t count_and_mats; /* bits [0..3]: count; bits [4+4*i..7+4*i]: material_id */
    float geom[6][4];        /* (pos_x, pos_y, signed_half_x [+box / -circle], half_y) */
} SagePongPush;

static inline void sage_pong_pack_scene(const SageWorld* world,
                                        float res_x,
                                        float res_y,
                                        float time_s,
                                        int interpolate,
                                        SagePongPush* out_pc) {
    SageTransformView transforms;
    SageTransformView previous;
    SageRenderBindingView bindings;
    int has_prev = 0;
    float alpha = 1.0f;
    uint32_t count = 0u;
    uint32_t mats = 0u;
    uint32_t i;

    memset(out_pc, 0, sizeof(*out_pc));
    out_pc->res_x = res_x;
    out_pc->res_y = res_y;
    out_pc->time_s = time_s;

    if (!world) return;
    if (sage_ecs_transform_view((SageWorld*)world, &transforms) != SAGE_OK ||
        sage_ecs_render_binding_view((SageWorld*)world, &bindings) != SAGE_OK) {
        return;
    }
    if (interpolate &&
        sage_ecs_transform_previous_view((SageWorld*)world, &previous) == SAGE_OK &&
        previous.count == transforms.count && previous.components) {
        has_prev = 1;
        alpha = sage_ecs_interpolation(world);
    }

    for (i = 0u; i < transforms.count && count < 6u; ++i) {
        SageEntity e = transforms.entities[i];
        const SageRenderBinding* b = NULL;
        SageTransform t = transforms.components[i];
        float half_x;
        float half_y;
        uint32_t j;

        for (j = 0u; j < bindings.count; ++j) {
            if (bindings.entities[j] == e) {
                b = &bindings.components[j];
                break;
            }
        }
        if (!b) continue;
        if (has_prev) {
            sage_transform_lerp(&previous.components[i], &transforms.components[i], alpha, &t);
        }

        half_x = 0.5f * fabsf(t.scale[0]);
        half_y = 0.5f * fabsf(t.scale[1]);
        out_pc->geom[count][0] = t.position_m[0];
        out_pc->geom[count][1] = t.position_m[1];
        out_pc->geom[count][2] = (b->shader_id == 1u) ? half_x : -half_x;
        out_pc->geom[count][3] = half_y;
        mats |= ((b->material_id & 0xFu) << (4u + 4u * count));
        count++;
    }
    out_pc->count_and_mats = (count & 0xFu) | mats;
}

/* Grade 1 · Ink CPU fragment shader matching shaders/kumo_pong.frag bit-for-bit. */
static inline void sage_pong_ink_fragment(float out_rgba[4],
                                          float frag_x,
                                          float frag_y,
                                          float resolution_x,
                                          float resolution_y,
                                          const void* push_constants,
                                          uint32_t push_constant_size,
                                          const void* user_data) {
    const SagePongPush* pc = (const SagePongPush*)push_constants;
    float ppm_x, ppm_y, ppm, x_m, y_m, ny_bg;
    float r, g, b;
    uint32_t count, i;
    (void)user_data;

    if (!pc || push_constant_size < sizeof(SagePongPush)) {
        out_rgba[0] = 0.0f; out_rgba[1] = 0.0f; out_rgba[2] = 0.0f; out_rgba[3] = 1.0f;
        return;
    }

    ppm_x = resolution_x / 16.0f;
    ppm_y = resolution_y / 9.0f;
    ppm = ppm_x < ppm_y ? ppm_x : ppm_y;
    x_m = (frag_x - 0.5f * resolution_x) / ppm;
    y_m = (frag_y - 0.5f * resolution_y) / ppm;
    ny_bg = frag_y / resolution_y;

    r = 0.84f - 0.04f * ny_bg;
    g = 0.86f - 0.02f * ny_bg;
    b = 0.83f + 0.01f * ny_bg;

    if (fabsf(x_m) < 0.04f && fabsf(y_m) < 4.1f) {
        float t = y_m + 4.5f;
        float m = t - 0.6f * floorf(t / 0.6f);
        if (m < 0.35f) {
            r = 0.70f; g = 0.74f; b = 0.71f;
        }
    }

    count = pc->count_and_mats & 0xFu;
    for (i = 0u; i < 6u && i < count; ++i) {
        float gx = pc->geom[i][0];
        float gy = pc->geom[i][1];
        float gz = pc->geom[i][2];
        float gw = pc->geom[i][3];
        float half_x = fabsf(gz);
        float half_y = fabsf(gw);
        float dx, dy;
        int hit = 0;
        uint32_t mat;

        if (half_x <= 0.0f || half_y <= 0.0f) continue;
        dx = x_m - gx;
        dy = y_m - gy;
        if (gz > 0.0f) {
            hit = (fabsf(dx) <= half_x && fabsf(dy) <= half_y);
        } else {
            float nx = dx / half_x;
            float ny = dy / half_y;
            hit = (nx * nx + ny * ny) <= 1.0f;
        }
        if (!hit) continue;

        mat = (pc->count_and_mats >> (4u + 4u * i)) & 0xFu;
        if (mat == 2u) {
            r = 0.92f; g = 0.34f; b = 0.14f;
        } else if (mat == 3u) {
            r = 0.36f; g = 0.45f; b = 0.48f;
        } else {
            r = 0.12f; g = 0.54f; b = 0.66f;
        }
    }

    out_rgba[0] = r;
    out_rgba[1] = g;
    out_rgba[2] = b;
    out_rgba[3] = 1.0f;
}

/* Grade 2 · Paper: Desktop OpenGL 3.3 Core shaders. */
static const char kSagePongVertGlsl330[] =
    "#version 330 core\n"
    "void main() {\n"
    "    vec2 corner = vec2(float((gl_VertexID & 1) * 4) - 1.0,\n"
    "                       float((gl_VertexID & 2) * 2) - 1.0);\n"
    "    gl_Position = vec4(corner, 0.0, 1.0);\n"
    "}\n";

static const char kSagePongFragGlsl330[] =
    "#version 330 core\n"
    "layout(std140) uniform SagePushConstants {\n"
    "    float res_x;\n"
    "    float res_y;\n"
    "    float time_s;\n"
    "    uint count_and_mats;\n"
    "    vec4 geom[6];\n"
    "} pc;\n"
    "out vec4 out_rgba;\n"
    "void main() {\n"
    "    float ppm = min(pc.res_x / 16.0, pc.res_y / 9.0);\n"
    "    float x_m = (gl_FragCoord.x - 0.5 * pc.res_x) / ppm;\n"
    "    float y_m = (gl_FragCoord.y - 0.5 * pc.res_y) / ppm;\n"
    "    float ny_bg = gl_FragCoord.y / pc.res_y;\n"
    "    vec3 color = vec3(0.84 - 0.04 * ny_bg, 0.86 - 0.02 * ny_bg, 0.83 + 0.01 * ny_bg);\n"
    "    if (abs(x_m) < 0.04 && abs(y_m) < 4.1 && mod(y_m + 4.5, 0.6) < 0.35) {\n"
    "        color = vec3(0.70, 0.74, 0.71);\n"
    "    }\n"
    "    uint count = pc.count_and_mats & 0xFu;\n"
    "    for (uint i = 0u; i < 6u; ++i) {\n"
    "        if (i >= count) break;\n"
    "        vec4 g = pc.geom[i];\n"
    "        float half_x = abs(g.z);\n"
    "        float half_y = abs(g.w);\n"
    "        if (half_x <= 0.0 || half_y <= 0.0) continue;\n"
    "        float dx = x_m - g.x;\n"
    "        float dy = y_m - g.y;\n"
    "        bool hit = (g.z > 0.0)\n"
    "            ? (abs(dx) <= half_x && abs(dy) <= half_y)\n"
    "            : ((dx / half_x) * (dx / half_x) + (dy / half_y) * (dy / half_y) <= 1.0);\n"
    "        if (!hit) continue;\n"
    "        uint mat = (pc.count_and_mats >> (4u + 4u * i)) & 0xFu;\n"
    "        if (mat == 2u) color = vec3(0.92, 0.34, 0.14);\n"
    "        else if (mat == 3u) color = vec3(0.36, 0.45, 0.48);\n"
    "        else color = vec3(0.12, 0.54, 0.66);\n"
    "    }\n"
    "    out_rgba = vec4(color, 1.0);\n"
    "}\n";

/* Grade 2 · Paper: OpenGL ES 3.1 (ESSL 310) shaders for KUMO Panfrost / Mali-G610. */
static const char kSagePongVertEssl310[] =
    "#version 310 es\n"
    "void main() {\n"
    "    vec2 corner = vec2(float((gl_VertexID & 1) * 4) - 1.0,\n"
    "                       float((gl_VertexID & 2) * 2) - 1.0);\n"
    "    gl_Position = vec4(corner, 0.0, 1.0);\n"
    "}\n";

static const char kSagePongFragEssl310[] =
    "#version 310 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "layout(std140, binding = 7) uniform SagePushConstants {\n"
    "    float res_x;\n"
    "    float res_y;\n"
    "    float time_s;\n"
    "    uint count_and_mats;\n"
    "    vec4 geom[6];\n"
    "} pc;\n"
    "layout(location = 0) out vec4 out_rgba;\n"
    "void main() {\n"
    "    float ppm = min(pc.res_x / 16.0, pc.res_y / 9.0);\n"
    "    float x_m = (gl_FragCoord.x - 0.5 * pc.res_x) / ppm;\n"
    "    float y_m = (gl_FragCoord.y - 0.5 * pc.res_y) / ppm;\n"
    "    float ny_bg = gl_FragCoord.y / pc.res_y;\n"
    "    vec3 color = vec3(0.84 - 0.04 * ny_bg, 0.86 - 0.02 * ny_bg, 0.83 + 0.01 * ny_bg);\n"
    "    if (abs(x_m) < 0.04 && abs(y_m) < 4.1 && mod(y_m + 4.5, 0.6) < 0.35) {\n"
    "        color = vec3(0.70, 0.74, 0.71);\n"
    "    }\n"
    "    uint count = pc.count_and_mats & 0xFu;\n"
    "    for (uint i = 0u; i < 6u; ++i) {\n"
    "        if (i >= count) break;\n"
    "        vec4 g = pc.geom[i];\n"
    "        float half_x = abs(g.z);\n"
    "        float half_y = abs(g.w);\n"
    "        if (half_x <= 0.0 || half_y <= 0.0) continue;\n"
    "        float dx = x_m - g.x;\n"
    "        float dy = y_m - g.y;\n"
    "        bool hit = (g.z > 0.0)\n"
    "            ? (abs(dx) <= half_x && abs(dy) <= half_y)\n"
    "            : ((dx / half_x) * (dx / half_x) + (dy / half_y) * (dy / half_y) <= 1.0);\n"
    "        if (!hit) continue;\n"
    "        uint mat = (pc.count_and_mats >> (4u + 4u * i)) & 0xFu;\n"
    "        if (mat == 2u) color = vec3(0.92, 0.34, 0.14);\n"
    "        else if (mat == 3u) color = vec3(0.36, 0.45, 0.48);\n"
    "        else color = vec3(0.12, 0.54, 0.66);\n"
    "    }\n"
    "    out_rgba = vec4(color, 1.0);\n"
    "}\n";

/* Offline-compiled Vulkan 1.1 SPIR-V for shaders/sage_test_compute.comp (393 words). */
static const uint32_t kSageTestComputeSpv[] = {
    0x07230203u, 0x00010300u, 0x000d000bu, 0x00000034u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0006000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000bu, 0x00060010u, 0x00000004u,
    0x00000011u, 0x00000010u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x000a0004u,
    0x475f4c47u, 0x4c474f4fu, 0x70635f45u, 0x74735f70u, 0x5f656c79u, 0x656e696cu, 0x7269645fu, 0x69746365u,
    0x00006576u, 0x00080004u, 0x475f4c47u, 0x4c474f4fu, 0x6e695f45u, 0x64756c63u, 0x69645f65u, 0x74636572u,
    0x00657669u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00030005u, 0x00000008u, 0x00000069u,
    0x00080005u, 0x0000000bu, 0x475f6c67u, 0x61626f6cu, 0x766e496cu, 0x7461636fu, 0x496e6f69u, 0x00000044u,
    0x00040005u, 0x00000011u, 0x68737550u, 0x00000000u, 0x00050006u, 0x00000011u, 0x00000000u, 0x6e756f63u,
    0x00000074u, 0x00050006u, 0x00000011u, 0x00000001u, 0x65646461u, 0x0000646eu, 0x00030005u, 0x00000013u,
    0x00006370u, 0x00040005u, 0x0000001eu, 0x4274754fu, 0x00006675u, 0x00040006u, 0x0000001eu, 0x00000000u,
    0x00747364u, 0x00030005u, 0x00000020u, 0x00000000u, 0x00040005u, 0x00000023u, 0x75426e49u, 0x00000066u,
    0x00040006u, 0x00000023u, 0x00000000u, 0x00637273u, 0x00030005u, 0x00000025u, 0x00000000u, 0x00040047u,
    0x0000000bu, 0x0000000bu, 0x0000001cu, 0x00030047u, 0x00000011u, 0x00000002u, 0x00050048u, 0x00000011u,
    0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x00000011u, 0x00000001u, 0x00000023u, 0x00000004u,
    0x00040047u, 0x0000001du, 0x00000006u, 0x00000004u, 0x00030047u, 0x0000001eu, 0x00000002u, 0x00040048u,
    0x0000001eu, 0x00000000u, 0x00000019u, 0x00050048u, 0x0000001eu, 0x00000000u, 0x00000023u, 0x00000000u,
    0x00030047u, 0x00000020u, 0x00000019u, 0x00040047u, 0x00000020u, 0x00000021u, 0x00000001u, 0x00040047u,
    0x00000020u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000022u, 0x00000006u, 0x00000004u, 0x00030047u,
    0x00000023u, 0x00000002u, 0x00040048u, 0x00000023u, 0x00000000u, 0x00000018u, 0x00050048u, 0x00000023u,
    0x00000000u, 0x00000023u, 0x00000000u, 0x00030047u, 0x00000025u, 0x00000018u, 0x00040047u, 0x00000025u,
    0x00000021u, 0x00000000u, 0x00040047u, 0x00000025u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000033u,
    0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u,
    0x00000006u, 0x00000020u, 0x00000000u, 0x00040020u, 0x00000007u, 0x00000007u, 0x00000006u, 0x00040017u,
    0x00000009u, 0x00000006u, 0x00000003u, 0x00040020u, 0x0000000au, 0x00000001u, 0x00000009u, 0x0004003bu,
    0x0000000au, 0x0000000bu, 0x00000001u, 0x0004002bu, 0x00000006u, 0x0000000cu, 0x00000000u, 0x00040020u,
    0x0000000du, 0x00000001u, 0x00000006u, 0x0004001eu, 0x00000011u, 0x00000006u, 0x00000006u, 0x00040020u,
    0x00000012u, 0x00000009u, 0x00000011u, 0x0004003bu, 0x00000012u, 0x00000013u, 0x00000009u, 0x00040015u,
    0x00000014u, 0x00000020u, 0x00000001u, 0x0004002bu, 0x00000014u, 0x00000015u, 0x00000000u, 0x00040020u,
    0x00000016u, 0x00000009u, 0x00000006u, 0x00020014u, 0x00000019u, 0x0003001du, 0x0000001du, 0x00000006u,
    0x0003001eu, 0x0000001eu, 0x0000001du, 0x00040020u, 0x0000001fu, 0x0000000cu, 0x0000001eu, 0x0004003bu,
    0x0000001fu, 0x00000020u, 0x0000000cu, 0x0003001du, 0x00000022u, 0x00000006u, 0x0003001eu, 0x00000023u,
    0x00000022u, 0x00040020u, 0x00000024u, 0x0000000cu, 0x00000023u, 0x0004003bu, 0x00000024u, 0x00000025u,
    0x0000000cu, 0x00040020u, 0x00000027u, 0x0000000cu, 0x00000006u, 0x0004002bu, 0x00000006u, 0x0000002au,
    0x00000002u, 0x0004002bu, 0x00000014u, 0x0000002cu, 0x00000001u, 0x0004002bu, 0x00000006u, 0x00000031u,
    0x00000010u, 0x0004002bu, 0x00000006u, 0x00000032u, 0x00000001u, 0x0006002cu, 0x00000009u, 0x00000033u,
    0x00000031u, 0x00000032u, 0x00000032u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
    0x000200f8u, 0x00000005u, 0x0004003bu, 0x00000007u, 0x00000008u, 0x00000007u, 0x00050041u, 0x0000000du,
    0x0000000eu, 0x0000000bu, 0x0000000cu, 0x0004003du, 0x00000006u, 0x0000000fu, 0x0000000eu, 0x0003003eu,
    0x00000008u, 0x0000000fu, 0x0004003du, 0x00000006u, 0x00000010u, 0x00000008u, 0x00050041u, 0x00000016u,
    0x00000017u, 0x00000013u, 0x00000015u, 0x0004003du, 0x00000006u, 0x00000018u, 0x00000017u, 0x000500b0u,
    0x00000019u, 0x0000001au, 0x00000010u, 0x00000018u, 0x000300f7u, 0x0000001cu, 0x00000000u, 0x000400fau,
    0x0000001au, 0x0000001bu, 0x0000001cu, 0x000200f8u, 0x0000001bu, 0x0004003du, 0x00000006u, 0x00000021u,
    0x00000008u, 0x0004003du, 0x00000006u, 0x00000026u, 0x00000008u, 0x00060041u, 0x00000027u, 0x00000028u,
    0x00000025u, 0x00000015u, 0x00000026u, 0x0004003du, 0x00000006u, 0x00000029u, 0x00000028u, 0x00050084u,
    0x00000006u, 0x0000002bu, 0x00000029u, 0x0000002au, 0x00050041u, 0x00000016u, 0x0000002du, 0x00000013u,
    0x0000002cu, 0x0004003du, 0x00000006u, 0x0000002eu, 0x0000002du, 0x00050080u, 0x00000006u, 0x0000002fu,
    0x0000002bu, 0x0000002eu, 0x00060041u, 0x00000027u, 0x00000030u, 0x00000020u, 0x00000015u, 0x00000021u,
    0x0003003eu, 0x00000030u, 0x0000002fu, 0x000200f9u, 0x0000001cu, 0x000200f8u, 0x0000001cu, 0x000100fdu,
    0x00010038u
};

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_PONG_SHADERS_H */
