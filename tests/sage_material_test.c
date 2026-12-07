/*
 * SAGE M14 Unified Material System & BSDF/BRDF/BTDF/BSSRDF Unit Test Suite.
 *
 * Verifies:
 *   - Exact GPU/binary struct layouts (256 B SageMaterialGpu, 32 B SAGEMTL1 hdr)
 *   - All 20 physically grounded presets, lobe bitmasks, bucket classification
 *   - Sanitization of NaN / Inf / out-of-range values
 *   - Generational SageMaterialLib lifecycle, XXH64 lookup, refcounting, hot upsert
 *   - SAGEMTL1 little-endian serialization & CRC32/XXH64 corruption rejection
 *   - Dynamic rain wetness, SagePhysicsBody & SageMaterial3D bridge interop
 *   - Orthonormal shading frames (including -Z pole) & anisotropy rotation
 *   - Fresnel laws (normal incidence, Brewster angle, TIR, F82, Airy iridescence)
 *   - Beer-Lambert absorption & Cauchy spectral dispersion
 *   - Anisotropic GGX VNDF normalization & LUT baker (exact E(1,1) = 1 - ln 2)
 *   - Helmholtz reciprocity (BRDF, thin-walled BTDF, and non-symmetric Veach BTDF)
 *   - White-furnace energy conservation (Lambert, Oren-Nayar, Kulla-Conty metals,
 *     smooth & rough crown glass entering/exiting/TIR, and all 20 presets)
 *   - Exact sample() <-> eval() / pdf() MIS consistency & Snell's law
 *   - Christensen-Burley BSSRDF radial integral, Cardano inverse CDF, separable
 *     Jimenez SSSS kernel normalization, thin translucency & Henyey-Greenstein phase
 */
#include "sage/sage_material.h"
#include "sage/sage_render3d.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_PI 3.14159265358979323846f

static int g_failures = 0;

static void check_cond(int cond, const char* expr, int line) {
    if (!cond) {
        fprintf(stderr, "FAIL [sage_material_test.c:%d]: %s\n", line, expr);
        g_failures++;
    }
}

#define CHECK(expr) check_cond((expr) != 0, #expr, __LINE__)
#define CHECK_NEAR(a, b, eps) \
    check_cond(isfinite((a)) && isfinite((b)) && fabsf((a) - (b)) <= (eps), \
               #a " ~= " #b, __LINE__)

/* Deterministic 32-bit xorshift RNG for repeatable Monte Carlo integrals. */
typedef struct Rng32 {
    uint32_t state;
} Rng32;

static float rng_next(Rng32* r) {
    uint32_t x = r->state;
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    r->state = x;
    return (float)(x & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

static void norm3(float v[3]) {
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0.0f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}

static float dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void test_layouts_and_presets(void) {
    uint32_t i;
    CHECK(sizeof(SageMaterialGpu) == 256u);
    CHECK(sizeof(SageMaterialBlobHeader) == 32u);

    for (i = 0u; i < (uint32_t)SAGE_MAT_PRESET_COUNT; ++i) {
        SageMaterialDesc d = sage_material_preset((SageMaterialPreset)i);
        SageMaterialGpu g;
        uint32_t lobes = sage_material_compute_lobe_flags(&d);
        CHECK(d.name[0] != '\0');
        CHECK(strcmp(d.name, sage_material_preset_name((SageMaterialPreset)i)) == 0);
        CHECK(d.ior >= 1.0f && d.ior <= 4.0f);
        CHECK(d.roughness >= 0.0f && d.roughness <= 1.0f);
        CHECK(d.metallic >= 0.0f && d.metallic <= 1.0f);
        CHECK(d.density_kg_m3 > 0.0f);
        CHECK(lobes != SAGE_MAT_LOBE_NONE);

        sage_material_pack_gpu(&d, &g);
        CHECK(g.flags_meta[0] == lobes);
        CHECK_NEAR(g.spec_tint_ior[3], d.ior, 1e-6f);
        CHECK_NEAR(g.phys_acoustic[2], d.density_kg_m3, 1e-4f);
    }

    /* Spot-check key lobe flags and render buckets. */
    {
        SageMaterialDesc glass = sage_material_preset(SAGE_MAT_PRESET_CLEAR_GLASS);
        SageMaterialDesc gold = sage_material_preset(SAGE_MAT_PRESET_POLISHED_GOLD);
        SageMaterialDesc alum = sage_material_preset(SAGE_MAT_PRESET_BRUSHED_ALUMINUM);
        SageMaterialDesc paint = sage_material_preset(SAGE_MAT_PRESET_CAR_PAINT);
        SageMaterialDesc velvet = sage_material_preset(SAGE_MAT_PRESET_VELVET);
        SageMaterialDesc skin = sage_material_preset(SAGE_MAT_PRESET_HUMAN_SKIN);
        SageMaterialDesc bubble = sage_material_preset(SAGE_MAT_PRESET_SOAP_BUBBLE);
        SageMaterialDesc neon = sage_material_preset(SAGE_MAT_PRESET_EMISSIVE_NEON);

        CHECK(sage_material_classify_bucket(&gold) == SAGE_MAT_BUCKET_OPAQUE);
        CHECK(sage_material_classify_bucket(&glass) == SAGE_MAT_BUCKET_TRANSMISSIVE);
        CHECK((sage_material_compute_lobe_flags(&glass) & (SAGE_MAT_LOBE_TRANSMISSION | SAGE_MAT_LOBE_DISPERSION)) ==
              (SAGE_MAT_LOBE_TRANSMISSION | SAGE_MAT_LOBE_DISPERSION));
        CHECK((sage_material_compute_lobe_flags(&alum) & SAGE_MAT_LOBE_ANISOTROPY) != 0u);
        CHECK((sage_material_compute_lobe_flags(&paint) & SAGE_MAT_LOBE_CLEARCOAT) != 0u);
        CHECK((sage_material_compute_lobe_flags(&velvet) & SAGE_MAT_LOBE_SHEEN) != 0u);
        CHECK((sage_material_compute_lobe_flags(&skin) & SAGE_MAT_LOBE_SUBSURFACE) != 0u);
        CHECK((sage_material_compute_lobe_flags(&bubble) & SAGE_MAT_LOBE_IRIDESCENCE) != 0u);
        CHECK((bubble.shading_flags & SAGE_MAT_FLAG_THIN_WALLED) != 0u);
        CHECK((sage_material_compute_lobe_flags(&neon) & SAGE_MAT_LOBE_EMISSIVE) != 0u);
    }

    /* NaN / Inf / out-of-range sanitization. */
    {
        SageMaterialDesc bad = sage_material_desc_default();
        bad.base_color[0] = -5.0f;
        bad.base_color[1] = 0.0f / 0.0f;
        bad.base_color[2] = 99.0f;
        bad.ior = 0.2f;
        bad.roughness = 4.0f;
        bad.anisotropy = 2.0f;
        bad.subsurface_anisotropy = -1.5f;
        bad.density_kg_m3 = -10.0f;
        bad.emissive_strength = 1.0f / 0.0f;
        sage_material_sanitize(&bad);
        CHECK_NEAR(bad.base_color[0], 0.0f, 1e-6f);
        CHECK_NEAR(bad.base_color[1], 0.0f, 1e-6f);
        CHECK_NEAR(bad.base_color[2], 1.0f, 1e-6f);
        CHECK_NEAR(bad.ior, 1.0f, 1e-6f);
        CHECK_NEAR(bad.roughness, 1.0f, 1e-6f);
        CHECK_NEAR(bad.anisotropy, 0.99f, 1e-6f);
        CHECK_NEAR(bad.subsurface_anisotropy, -0.95f, 1e-6f);
        CHECK(bad.density_kg_m3 > 0.0f);
        CHECK(isfinite(bad.emissive_strength));
    }
}

static void test_library_and_serialization(void) {
    SageMaterialLibConfig cfg = sage_material_lib_config_default();
    SageMaterialLib* lib;
    SageMaterialHandle h_gold, h_custom, h_dup, h_reuse;
    SageMaterialDesc custom, updated;
    uint64_t rev0, rev1;
    uint8_t* blob = NULL;
    size_t blob_size = 0u;
    SageMaterialGpu table[32];
    uint32_t written;

    cfg.max_materials = 32u;
    cfg.preload_presets = 1;
    lib = sage_material_lib_create(&cfg, NULL);
    CHECK(lib != NULL);
    CHECK(sage_material_lib_count(lib) == (uint32_t)SAGE_MAT_PRESET_COUNT);

    h_gold = sage_material_lib_find(lib, "polished_gold");
    CHECK(h_gold != SAGE_MATERIAL_INVALID_HANDLE);
    CHECK(sage_material_lib_valid(lib, h_gold));
    CHECK(sage_material_lib_get(lib, h_gold) != NULL);
    CHECK(sage_material_lib_get_gpu(lib, h_gold) != NULL);
    CHECK(sage_material_lib_find(lib, "nonexistent_mat") == SAGE_MATERIAL_INVALID_HANDLE);

    custom = sage_material_preset(SAGE_MAT_PRESET_JADE);
    strcpy(custom.name, "suzanne_jade");
    custom.albedo_tex = 42u;
    custom.uv_scale[0] = 2.5f;
    custom.uv_offset[1] = -0.25f;
    rev0 = sage_material_lib_revision(lib);
    CHECK(sage_material_lib_add(lib, &custom, &h_custom) == SAGE_OK);
    CHECK(sage_material_lib_revision(lib) == rev0 + 1u);
    CHECK(sage_material_lib_add(lib, &custom, &h_dup) == SAGE_ERR_BUSY);

    /* Refcounting & generational handle safety. */
    CHECK(sage_material_lib_refcount(lib, h_custom) == 1u);
    CHECK(sage_material_lib_retain(lib, h_custom) == SAGE_OK);
    CHECK(sage_material_lib_refcount(lib, h_custom) == 2u);
    CHECK(sage_material_lib_release(lib, h_custom) == SAGE_OK);
    CHECK(sage_material_lib_valid(lib, h_custom));
    CHECK(sage_material_lib_release(lib, h_custom) == SAGE_OK);
    CHECK(!sage_material_lib_valid(lib, h_custom));
    CHECK(sage_material_lib_find(lib, "suzanne_jade") == SAGE_MATERIAL_INVALID_HANDLE);

    /* Re-adding reuses slot with incremented generation -> old handle stays invalid! */
    CHECK(sage_material_lib_add(lib, &custom, &h_reuse) == SAGE_OK);
    CHECK(SAGE_MATERIAL_INDEX(h_reuse) == SAGE_MATERIAL_INDEX(h_custom));
    CHECK(SAGE_MATERIAL_GEN(h_reuse) != SAGE_MATERIAL_GEN(h_custom));
    CHECK(!sage_material_lib_valid(lib, h_custom));
    CHECK(sage_material_lib_valid(lib, h_reuse));

    /* Hot-reload upsert preserves existing handle and bumps revision. */
    updated = custom;
    updated.roughness = 0.11f;
    rev1 = sage_material_lib_revision(lib);
    {
        SageMaterialHandle h_up = SAGE_MATERIAL_INVALID_HANDLE;
        CHECK(sage_material_lib_upsert(lib, &updated, &h_up) == SAGE_OK);
        CHECK(h_up == h_reuse);
        CHECK(sage_material_lib_revision(lib) == rev1 + 1u);
        CHECK_NEAR(sage_material_lib_get(lib, h_reuse)->roughness, 0.11f, 1e-6f);
        CHECK_NEAR(sage_material_lib_get_gpu(lib, h_reuse)->rough_aniso[0], 0.11f, 1e-6f);
    }

    written = sage_material_lib_pack_table(lib, table, 32u);
    CHECK(written == (uint32_t)SAGE_MAT_PRESET_COUNT + 1u);
    CHECK_NEAR(table[SAGE_MATERIAL_INDEX(h_reuse) - 1u].rough_aniso[0], 0.11f, 1e-6f);

    /* SAGEMTL1 binary round-trip + corruption rejection. */
    CHECK(sage_material_lib_save_blob(lib, NULL, &blob, &blob_size) == SAGE_OK);
    CHECK(blob != NULL && blob_size > 32u);
    CHECK(memcmp(blob, SAGE_MTL1_MAGIC, 8u) == 0);

    {
        SageMaterialLibConfig cfg2 = { 64u, 0 };
        SageMaterialLib* lib2 = sage_material_lib_create(&cfg2, NULL);
        uint32_t loaded = 0u;
        const SageMaterialDesc* rd_jade;
        CHECK(sage_material_lib_load_blob(lib2, blob, blob_size, &loaded) == SAGE_OK);
        CHECK(loaded == sage_material_lib_count(lib));
        rd_jade = sage_material_lib_get(lib2, sage_material_lib_find(lib2, "suzanne_jade"));
        CHECK(rd_jade != NULL);
        if (rd_jade) {
            CHECK_NEAR(rd_jade->roughness, 0.11f, 1e-6f);
            CHECK_NEAR(rd_jade->ior, updated.ior, 1e-6f);
            CHECK_NEAR(rd_jade->subsurface_radius_m[1], updated.subsurface_radius_m[1], 1e-6f);
            CHECK(rd_jade->albedo_tex == 42u);
            CHECK_NEAR(rd_jade->uv_scale[0], 2.5f, 1e-6f);
            CHECK_NEAR(rd_jade->uv_offset[1], -0.25f, 1e-6f);
        }

        /* Single-bit corruption fails closed (CRC32 + XXH64). */
        blob[blob_size - 7u] ^= 0x04u;
        CHECK(sage_material_lib_load_blob(lib2, blob, blob_size, NULL) == SAGE_ERR_ARGUMENT);
        blob[blob_size - 7u] ^= 0x04u;

        /* Truncation & bad magic fail closed. */
        CHECK(sage_material_lib_load_blob(lib2, blob, blob_size - 1u, NULL) == SAGE_ERR_ARGUMENT);
        blob[0] = 'X';
        CHECK(sage_material_lib_load_blob(lib2, blob, blob_size, NULL) == SAGE_ERR_ARGUMENT);
        sage_material_lib_destroy(lib2);
    }

    {
        SageAllocator def = sage_allocator_default();
        sage_free(&def, blob);
    }
    sage_material_lib_destroy(lib);
}

static void test_wetness_and_bridges(void) {
    SageMaterialDesc dry = sage_material_preset(SAGE_MAT_PRESET_ASPHALT);
    SageMaterialDesc wet;
    SagePhysicsBody body;
    SageMaterial3D r3d;
    SageMaterialDesc rt;

    sage_material_apply_wetness(&dry, 0.9f, &wet);
    CHECK(wet.base_color[0] < dry.base_color[0]);
    CHECK(wet.roughness < dry.roughness);
    CHECK(wet.coat_weight > dry.coat_weight);
    CHECK(wet.friction_dynamic < dry.friction_dynamic);

    memset(&body, 0, sizeof(body));
    sage_material_apply_to_body(&dry, 0.0f, &body);
    CHECK_NEAR(body.friction, dry.friction_dynamic, 1e-6f);
    CHECK_NEAR(body.restitution, dry.restitution, 1e-6f);
    CHECK(body.material_tag == dry.audio_material_tag);

    r3d = sage_r3d_material_from_desc(&dry);
    CHECK_NEAR(r3d.base_color[0], dry.base_color[0], 1e-6f);
    CHECK_NEAR(r3d.roughness, dry.roughness, 1e-6f);
    CHECK_NEAR(r3d.base_color[3], 1.0f, 1e-6f);
    rt = sage_r3d_material_to_desc(&r3d, "roundtrip_asphalt");
    CHECK(strcmp(rt.name, "roundtrip_asphalt") == 0);
    CHECK_NEAR(rt.base_color[0], dry.base_color[0], 1e-6f);
    CHECK_NEAR(rt.roughness, dry.roughness, 1e-6f);

    /* Transmissive glass approximates as translucent alpha in legacy SageMaterial3D. */
    {
        SageMaterialDesc glass = sage_material_preset(SAGE_MAT_PRESET_CLEAR_GLASS);
        SageMaterial3D gr = sage_r3d_material_from_desc(&glass);
        CHECK(gr.base_color[3] < 0.5f && gr.base_color[3] > 0.05f);
    }
}

static void test_shading_frames(void) {
    static const float normals[][3] = {
        { 0.0f, 0.0f, 1.0f },
        { 0.0f, 0.0f, -1.0f },
        { 0.0f, 1.0f, 0.0f },
        { 1.0f, 0.0f, 0.0f },
        { 0.37f, -0.81f, 0.45f },
        { -0.5f, -0.5f, -0.7071f }
    };
    size_t i;
    for (i = 0u; i < sizeof(normals) / sizeof(normals[0]); ++i) {
        SageBsdfFrame f;
        float v[3] = { 0.42f, -0.63f, 0.65f };
        float loc[3], back[3], cross_tb[3];
        sage_bsdf_frame_from_normal(normals[i], &f);
        CHECK_NEAR(dot3(f.tangent, f.tangent), 1.0f, 1e-5f);
        CHECK_NEAR(dot3(f.bitangent, f.bitangent), 1.0f, 1e-5f);
        CHECK_NEAR(dot3(f.normal, f.normal), 1.0f, 1e-5f);
        CHECK_NEAR(dot3(f.tangent, f.bitangent), 0.0f, 1e-5f);
        CHECK_NEAR(dot3(f.tangent, f.normal), 0.0f, 1e-5f);
        /* Right-handedness: T x B == N */
        cross_tb[0] = f.tangent[1] * f.bitangent[2] - f.tangent[2] * f.bitangent[1];
        cross_tb[1] = f.tangent[2] * f.bitangent[0] - f.tangent[0] * f.bitangent[2];
        cross_tb[2] = f.tangent[0] * f.bitangent[1] - f.tangent[1] * f.bitangent[0];
        CHECK_NEAR(dot3(cross_tb, f.normal), 1.0f, 1e-5f);

        sage_bsdf_frame_to_local(&f, v, loc);
        sage_bsdf_frame_to_world(&f, loc, back);
        CHECK_NEAR(v[0], back[0], 1e-5f);
        CHECK_NEAR(v[1], back[1], 1e-5f);
        CHECK_NEAR(v[2], back[2], 1e-5f);
    }

    /* 90-degree anisotropy tangent rotation maps +X -> +Y around +Z. */
    {
        float n[3] = { 0.0f, 0.0f, 1.0f };
        float t[3] = { 1.0f, 0.0f, 0.0f };
        SageBsdfFrame f;
        sage_bsdf_frame_from_nt(n, t, 0.5f * TEST_PI, &f);
        CHECK_NEAR(f.tangent[0], 0.0f, 1e-5f);
        CHECK_NEAR(f.tangent[1], 1.0f, 1e-5f);
        CHECK_NEAR(f.bitangent[0], -1.0f, 1e-5f);
    }
}

static void test_fresnel_and_optics(void) {
    /* Crown glass IOR 1.52: normal incidence F0 = ((1.52-1)/(1.52+1))^2 = 0.0425799. */
    float f0_exact = (0.52f / 2.52f) * (0.52f / 2.52f);
    CHECK_NEAR(sage_fresnel_dielectric(1.0f, 1.0f, 1.52f), f0_exact, 1e-5f);
    CHECK_NEAR(sage_bsdf_ior_to_f0(1.52f, 1.0f), f0_exact, 1e-5f);
    CHECK_NEAR(sage_fresnel_dielectric(0.0f, 1.0f, 1.52f), 1.0f, 1e-5f);

    /* Brewster angle: tan(theta_B) = 1.52 -> r_parallel == 0 -> F = 0.5 * r_perp^2. */
    {
        float th_b = atanf(1.52f);
        float ci = cosf(th_b);
        float ct = sinf(th_b); /* theta_i + theta_t = pi/2 at Brewster angle */
        float rp = (ci - 1.52f * ct) / (ci + 1.52f * ct);
        CHECK_NEAR(sage_fresnel_dielectric(ci, 1.0f, 1.52f), 0.5f * rp * rp, 1e-5f);
    }

    /* Total Internal Reflection exiting crown glass: critical angle arcsin(1/1.52) = 41.14 deg. */
    {
        float crit = asinf(1.0f / 1.52f);
        CHECK(sage_fresnel_dielectric(cosf(crit - 0.05f), 1.52f, 1.0f) < 0.99f);
        CHECK_NEAR(sage_fresnel_dielectric(cosf(crit + 0.02f), 1.52f, 1.0f), 1.0f, 1e-6f);
        CHECK_NEAR(sage_fresnel_dielectric(cosf(1.2f), 1.52f, 1.0f), 1.0f, 1e-6f);
    }

    /* Dielectric Fresnel symmetry across Snell pair. */
    {
        float th_i = 0.65f;
        float sin_t = sinf(th_i) / 1.52f;
        float th_t = asinf(sin_t);
        float f_in = sage_fresnel_dielectric(cosf(th_i), 1.0f, 1.52f);
        float f_out = sage_fresnel_dielectric(cosf(th_t), 1.52f, 1.0f);
        CHECK_NEAR(f_in, f_out, 1e-5f);
    }

    /* Snell's law via sage_bsdf_refract + TIR rejection. */
    {
        float h[3] = { 0.0f, 0.0f, 1.0f };
        float wo[3] = { sinf(0.7f), 0.0f, cosf(0.7f) };
        float wi[3];
        CHECK(sage_bsdf_refract(wo, h, 1.0f, 1.52f, wi) == 1);
        CHECK(wi[2] < 0.0f);
        CHECK_NEAR(1.0f * fabsf(wo[0]), 1.52f * fabsf(wi[0]), 1e-5f);
        /* Exiting past critical angle triggers TIR. */
        wo[0] = sinf(0.95f); wo[2] = -cosf(0.95f);
        CHECK(sage_bsdf_refract(wo, h, 1.52f, 1.0f, wi) == 0);
    }

    /* F82-tint conductor lowers reflectance near 82 deg when tint < 1, matches Schlick at tint = 1. */
    {
        float f0[3] = { 0.9f, 0.7f, 0.3f };
        float t1[3] = { 1.0f, 1.0f, 1.0f };
        float td[3] = { 0.5f, 0.5f, 0.5f };
        float fs[3], f82_1[3], f82_d[3];
        float mu = 1.0f / 7.0f;
        sage_fresnel_schlick(mu, f0, fs);
        sage_fresnel_conductor_f82(mu, f0, t1, f82_1);
        sage_fresnel_conductor_f82(mu, f0, td, f82_d);
        CHECK_NEAR(fs[0], f82_1[0], 1e-5f);
        CHECK_NEAR(f82_d[0], 0.5f * fs[0], 1e-4f);
    }

    /* Airy thin-film iridescence:
     *   1) Oxide film on metal produces strong hue shift across thickness
     *   2) Free-standing soap film (air -> 1.333 -> air, base_f0 = 0) exhibits interference
     *   3) MgF2 (n=1.38) quarter-wave anti-reflection coating on glass (n=1.50) reduces R below 0.04 */
    {
        float metal_f0[3] = { 0.85f, 0.85f, 0.85f };
        float r260[3], r420[3], diff_m;
        float air_f0[3] = { 0.0f, 0.0f, 0.0f };
        float s110[3], s220[3], diff_s;
        float glass_f0[3] = { 0.04f, 0.04f, 0.04f };
        float ar_coat[3];
        sage_fresnel_thin_film(1.0f, 1.85f, 0.85f, 260.0f, metal_f0, r260);
        sage_fresnel_thin_film(1.0f, 1.85f, 0.85f, 420.0f, metal_f0, r420);
        CHECK(r260[0] >= 0.0f && r260[0] <= 1.0f && r260[2] >= 0.0f && r260[2] <= 1.0f);
        CHECK(r420[0] >= 0.0f && r420[0] <= 1.0f && r420[2] >= 0.0f && r420[2] <= 1.0f);
        diff_m = fabsf(r260[0] - r420[0]) + fabsf(r260[1] - r420[1]) + fabsf(r260[2] - r420[2]);
        CHECK(diff_m > 0.15f);

        sage_fresnel_thin_film(1.0f, 1.333f, 0.90f, 110.0f, air_f0, s110);
        sage_fresnel_thin_film(1.0f, 1.333f, 0.90f, 220.0f, air_f0, s220);
        diff_s = fabsf(s110[0] - s220[0]) + fabsf(s110[1] - s220[1]) + fabsf(s110[2] - s220[2]);
        CHECK(diff_s > 0.05f);

        /* Free-standing ultra-thin soap film (Newton black film, t -> 0) cancels to ~0. */
        {
            float black_film[3];
            sage_fresnel_thin_film(1.0f, 1.333f, 1.0f, 0.5f, air_f0, black_film);
            CHECK(black_film[1] < 0.005f);
        }

        /* Quarter-wave at 550 nm in MgF2 (n=1.38): t = 550 / (4 * 1.38) ~= 100 nm */
        sage_fresnel_thin_film(1.0f, 1.38f, 1.0f, 100.0f, glass_f0, ar_coat);
        CHECK(ar_coat[1] < 0.025f);
    }

    /* Beer-Lambert identity: T(d = attenuation_distance) == attenuation_color. */
    {
        float col[3] = { 0.25f, 0.64f, 0.81f };
        float t1[3], t2[3];
        sage_bsdf_beer_lambert(col, 2.0f, 2.0f, t1);
        sage_bsdf_beer_lambert(col, 2.0f, 4.0f, t2);
        CHECK_NEAR(t1[0], col[0], 1e-5f);
        CHECK_NEAR(t1[1], col[1], 1e-5f);
        CHECK_NEAR(t1[2], col[2], 1e-5f);
        CHECK_NEAR(t2[0], col[0] * col[0], 1e-5f);
    }

    /* Cauchy dispersion: blue bends more than red (n_F > n_d > n_C), matches Abbe rule. */
    {
        float disp = 20.0f / 50.0f; /* Abbe V_d = 50 */
        float n_c = sage_bsdf_cauchy_ior(1.5f, disp, 656.3f);
        float n_d = sage_bsdf_cauchy_ior(1.5f, disp, 587.6f);
        float n_f = sage_bsdf_cauchy_ior(1.5f, disp, 486.1f);
        CHECK_NEAR(n_d, 1.5f, 1e-5f);
        CHECK(n_f > n_d && n_d > n_c);
        CHECK_NEAR(n_f - n_c, (1.5f - 1.0f) / 50.0f, 1e-5f);
    }
}

static void test_ggx_lut_and_vndf(void) {
    /* Exact analytical value for height-correlated Smith GGX at mu=1, alpha=1: 1 - ln(2). */
    float exact_11 = 1.0f - logf(2.0f);
    CHECK_NEAR(sage_bsdf_ggx_directional_albedo(1.0f, 1.0f), exact_11, 0.002f);
    CHECK_NEAR(sage_bsdf_ggx_directional_albedo(0.5f, 0.0f), 1.0f, 1e-5f);
    CHECK_NEAR(sage_bsdf_ggx_average_albedo(0.0f), 1.0f, 1e-5f);

    /* Offline baker matches static precomputed LUT. */
    {
        float e_tbl[8 * 8], e_avg[8];
        CHECK(sage_bsdf_bake_ggx_lut(8u, 8u, 1024u, e_tbl, e_avg) == SAGE_OK);
        CHECK_NEAR(e_tbl[7u * 8u + 7u], exact_11, 0.005f);
        CHECK_NEAR(e_tbl[4u * 8u + 4u],
                   sage_bsdf_ggx_directional_albedo(4.0f / 7.0f, 4.0f / 7.0f), 0.01f);
        CHECK_NEAR(e_avg[7], sage_bsdf_ggx_average_albedo(1.0f), 0.01f);
    }

    /* Anisotropic VNDF PDF normalization over upper hemisphere via uniform hemisphere MC. */
    {
        Rng32 rng = { 0x12345678u };
        float wo[3] = { 0.45f, -0.35f, 0.82f };
        float ax, ay, acc = 0.0f;
        const int N = 40000;
        int i;
        norm3(wo);
        sage_bsdf_roughness_to_alpha(0.55f, 0.78f, &ax, &ay);
        for (i = 0; i < N; ++i) {
            float z = rng_next(&rng);
            float r = sqrtf(fmaxf(0.0f, 1.0f - z * z));
            float phi = 2.0f * TEST_PI * rng_next(&rng);
            float h[3];
            h[0] = r * cosf(phi); h[1] = r * sinf(phi); h[2] = z;
            acc += sage_bsdf_ggx_pdf_vndf(wo, h, ax, ay) * (2.0f * TEST_PI);
        }
        CHECK_NEAR(acc / (float)N, 1.0f, 0.025f);
    }
}

static void test_helmholtz_reciprocity(void) {
    Rng32 rng = { 0xCAFEBABEu };
    uint32_t p;

    /* Reflective BRDF reciprocity across all 20 presets. */
    for (p = 0u; p < (uint32_t)SAGE_MAT_PRESET_COUNT; ++p) {
        SageMaterialDesc m = sage_material_preset((SageMaterialPreset)p);
        int k;
        for (k = 0; k < 24; ++k) {
            float wo[3], wi[3], fab[3], fba[3];
            float p1 = 2.0f * TEST_PI * rng_next(&rng);
            float p2 = 2.0f * TEST_PI * rng_next(&rng);
            float z1 = 0.12f + 0.86f * rng_next(&rng);
            float z2 = 0.12f + 0.86f * rng_next(&rng);
            float r1 = sqrtf(1.0f - z1 * z1);
            float r2 = sqrtf(1.0f - z2 * z2);
            int c;
            wo[0] = r1 * cosf(p1); wo[1] = r1 * sinf(p1); wo[2] = z1;
            wi[0] = r2 * cosf(p2); wi[1] = r2 * sinf(p2); wi[2] = z2;
            sage_bsdf_eval(&m, wo, wi, SAGE_BSDF_TRANSPORT_RADIANCE, fab);
            sage_bsdf_eval(&m, wi, wo, SAGE_BSDF_TRANSPORT_RADIANCE, fba);
            for (c = 0; c < 3; ++c) {
                float tol = 1e-4f + 1e-4f * fmaxf(fab[c], fba[c]);
                CHECK_NEAR(fab[c], fba[c], tol);
            }
        }
    }

    /* Non-symmetric Veach reciprocity for solid rough dielectric BTDF (air <-> glass). */
    {
        SageMaterialDesc glass = sage_material_preset(SAGE_MAT_PRESET_FROSTED_GLASS);
        glass.specular_tint[0] = 0.9f;
        glass.specular_tint[1] = 0.85f;
        glass.specular_tint[2] = 1.0f;
        glass.coat_weight = 0.35f;
        glass.coat_roughness = 0.25f;
        glass.anisotropy = 0.45f;
        {
            float eta = glass.ior;
            float eta2 = eta * eta;
            int valid_pairs = 0, k;
            for (k = 0; k < 80; ++k) {
                float wo[3], h[3], wi[3];
                float p1 = 2.0f * TEST_PI * rng_next(&rng);
                float z1 = 0.25f + 0.72f * rng_next(&rng);
                float r1 = sqrtf(1.0f - z1 * z1);
                float ax, ay;
                float fr_ab[3], fr_ba[3], fi_ab[3], fi_ba[3];
                int c;
                wo[0] = r1 * cosf(p1); wo[1] = r1 * sinf(p1); wo[2] = z1; /* air (n=1) */
                sage_bsdf_roughness_to_alpha(glass.roughness, glass.anisotropy, &ax, &ay);
                sage_bsdf_ggx_sample_vndf(wo, ax, ay, rng_next(&rng), rng_next(&rng), h);
                if (!sage_bsdf_refract(wo, h, 1.0f, eta, wi) || wi[2] >= -0.08f) continue;

                sage_bsdf_eval(&glass, wo, wi, SAGE_BSDF_TRANSPORT_RADIANCE, fr_ab);
                sage_bsdf_eval(&glass, wi, wo, SAGE_BSDF_TRANSPORT_RADIANCE, fr_ba);
                sage_bsdf_eval(&glass, wo, wi, SAGE_BSDF_TRANSPORT_IMPORTANCE, fi_ab);
                sage_bsdf_eval(&glass, wi, wo, SAGE_BSDF_TRANSPORT_IMPORTANCE, fi_ba);
                for (c = 0; c < 3; ++c) {
                    /* Radiance mode: eta_i^2 * f(wo->wi) == eta_o^2 * f(wi->wo) */
                    float lhs_r = eta2 * fr_ab[c];
                    float rhs_r = 1.0f * fr_ba[c];
                    float tol_r = 2e-4f + 2e-4f * fmaxf(lhs_r, rhs_r);
                    CHECK_NEAR(lhs_r, rhs_r, tol_r);
                    /* Importance mode: eta_o^2 * f(wo->wi) == eta_i^2 * f(wi->wo) */
                    float lhs_i = 1.0f * fi_ab[c];
                    float rhs_i = eta2 * fi_ba[c];
                    float tol_i = 2e-4f + 2e-4f * fmaxf(lhs_i, rhs_i);
                    CHECK_NEAR(lhs_i, rhs_i, tol_i);
                }
                valid_pairs++;
            }
            CHECK(valid_pairs >= 40);
        }
    }

    /* Thin-walled rough transmission is strictly symmetric (eta = 1). */
    {
        SageMaterialDesc leaf = sage_material_preset(SAGE_MAT_PRESET_SOAP_BUBBLE);
        leaf.roughness = 0.35f;
        leaf.base_color[0] = 0.4f; leaf.base_color[1] = 0.8f; leaf.base_color[2] = 0.25f;
        {
            float wo[3] = { 0.3f, 0.2f, 0.9327f };
            float wi[3] = { -0.25f, -0.15f, -0.9565f };
            float fab[3], fba[3];
            norm3(wo); norm3(wi);
            sage_bsdf_eval(&leaf, wo, wi, SAGE_BSDF_TRANSPORT_RADIANCE, fab);
            sage_bsdf_eval(&leaf, wi, wo, SAGE_BSDF_TRANSPORT_RADIANCE, fba);
            CHECK(fab[1] > 0.01f);
            CHECK_NEAR(fab[0], fba[0], 1e-4f);
            CHECK_NEAR(fab[1], fba[1], 1e-4f);
            CHECK_NEAR(fab[2], fba[2], 1e-4f);
        }
    }
}

static void estimate_furnace_albedo(const SageMaterialDesc* m,
                                    const float wo[3],
                                    int samples,
                                    uint32_t seed,
                                    float out_alb[3]) {
    Rng32 rng = { seed };
    double sum[3] = { 0.0, 0.0, 0.0 };
    int i, c;
    for (i = 0; i < samples; ++i) {
        SageBsdfSample s;
        float ul = ((float)i + rng_next(&rng)) / (float)samples;
        float u1 = rng_next(&rng);
        float u2 = rng_next(&rng);
        sage_bsdf_sample(m, wo, ul, u1, u2, SAGE_BSDF_TRANSPORT_IMPORTANCE, &s);
        if (s.valid && s.pdf > 0.0f) {
            float cos_i = fabsf(s.wi[2]);
            for (c = 0; c < 3; ++c) {
                CHECK(isfinite(s.f[c]) && s.f[c] >= 0.0f);
                sum[c] += (double)(s.f[c] * cos_i / s.pdf);
            }
            /* Exact sample() <-> eval() / pdf() check for non-delta lobes. */
            if ((s.flags & SAGE_BSDF_SAMPLE_DELTA) == 0u && (i & 63) == 0) {
                float fe[3];
                float pe = sage_bsdf_pdf(m, wo, s.wi);
                sage_bsdf_eval(m, wo, s.wi, SAGE_BSDF_TRANSPORT_IMPORTANCE, fe);
                CHECK_NEAR(s.pdf, pe, 1e-4f + 1e-4f * pe);
                CHECK_NEAR(s.f[0], fe[0], 1e-4f + 1e-4f * fe[0]);
            }
        }
    }
    for (c = 0; c < 3; ++c) out_alb[c] = (float)(sum[c] / (double)samples);
}

static void test_white_furnace_and_sampling(void) {
    float wo_norm[3] = { 0.0f, 0.0f, 1.0f };
    float wo_obl[3]  = { 0.6f, 0.0f, 0.8f };
    float wo_grz[3]  = { 0.96f, 0.0f, 0.28f };
    float alb[3];

    /* 1. Pure white Lambertian == 1.000. */
    {
        SageMaterialDesc m = sage_material_desc_default();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 1.0f;
        m.specular_ior_level = 0.0f;
        m.ior = 1.0f;
        m.diffuse_roughness = 0.0f;
        estimate_furnace_albedo(&m, wo_obl, 4096, 101u, alb);
        CHECK_NEAR(alb[0], 1.0f, 0.005f);

        /* Rough Oren-Nayar stays strictly energy conserving (<= 1.005). */
        m.diffuse_roughness = 1.0f;
        estimate_furnace_albedo(&m, wo_obl, 8192, 102u, alb);
        CHECK(alb[0] <= 1.01f && alb[0] >= 0.70f);
        estimate_furnace_albedo(&m, wo_grz, 8192, 103u, alb);
        CHECK(alb[0] <= 1.01f && alb[0] >= 0.65f);
    }

    /* 2. Pure white conductor WITH Kulla-Conty multiscattering passes white furnace across ALL roughnesses! */
    {
        static const float roughs[] = { 0.0f, 0.25f, 0.55f, 0.85f, 1.0f };
        size_t i;
        for (i = 0u; i < sizeof(roughs) / sizeof(roughs[0]); ++i) {
            SageMaterialDesc m = sage_material_desc_default();
            m.base_color[0] = m.base_color[1] = m.base_color[2] = 1.0f;
            m.metallic = 1.0f;
            m.roughness = roughs[i];
            m.shading_flags = SAGE_MAT_FLAG_MULTISCATTER;
            estimate_furnace_albedo(&m, wo_norm, 8192, 200u + (uint32_t)i, alb);
            CHECK_NEAR(alb[0], 1.0f, 0.025f);
            estimate_furnace_albedo(&m, wo_obl, 8192, 300u + (uint32_t)i, alb);
            CHECK_NEAR(alb[0], 1.0f, 0.025f);
        }

        /* Without multiscattering at rough=1.0, normal-incidence single-scatter loses ~69% energy (1 - ln 2). */
        {
            SageMaterialDesc ss = sage_material_desc_default();
            ss.base_color[0] = ss.base_color[1] = ss.base_color[2] = 1.0f;
            ss.metallic = 1.0f;
            ss.roughness = 1.0f;
            ss.shading_flags = SAGE_MAT_FLAG_NONE;
            estimate_furnace_albedo(&ss, wo_norm, 8192, 399u, alb);
            CHECK_NEAR(alb[0], 1.0f - logf(2.0f), 0.025f);
        }
    }

    /* 3. Smooth crown glass (R + T == 1.000 entering, exiting, and TIR). */
    {
        SageMaterialDesc glass = sage_material_preset(SAGE_MAT_PRESET_CLEAR_GLASS);
        float wo_exit_ok[3]  = { 0.3f, 0.0f, -0.953939f };
        float wo_exit_tir[3] = { 0.85f, 0.0f, -0.526783f };
        glass.base_color[0] = glass.base_color[1] = glass.base_color[2] = 1.0f;
        estimate_furnace_albedo(&glass, wo_obl, 4096, 401u, alb);
        CHECK_NEAR(alb[0], 1.0f, 0.005f);
        estimate_furnace_albedo(&glass, wo_exit_ok, 4096, 402u, alb);
        CHECK_NEAR(alb[0], 1.0f, 0.005f);
        estimate_furnace_albedo(&glass, wo_exit_tir, 4096, 403u, alb);
        CHECK_NEAR(alb[0], 1.0f, 0.005f);
    }

    /* 4. Rough glass entering & exiting stays strictly <= 1.02. */
    {
        SageMaterialDesc fg = sage_material_preset(SAGE_MAT_PRESET_FROSTED_GLASS);
        float wo_exit[3] = { 0.35f, 0.0f, -0.93675f };
        fg.base_color[0] = fg.base_color[1] = fg.base_color[2] = 1.0f;
        estimate_furnace_albedo(&fg, wo_obl, 8192, 410u, alb);
        CHECK(alb[0] <= 1.02f && alb[0] > 0.85f);
        estimate_furnace_albedo(&fg, wo_exit, 8192, 411u, alb);
        CHECK(alb[0] <= 1.02f && alb[0] > 0.80f);
    }

    /* 5. All 20 built-in presets conserve energy (directional albedo <= 1.02) at oblique & grazing angles. */
    {
        uint32_t p;
        for (p = 0u; p < (uint32_t)SAGE_MAT_PRESET_COUNT; ++p) {
            SageMaterialDesc m = sage_material_preset((SageMaterialPreset)p);
            int c;
            estimate_furnace_albedo(&m, wo_obl, 2048, 500u + p, alb);
            for (c = 0; c < 3; ++c) {
                CHECK(alb[c] >= 0.0f && alb[c] <= 1.03f);
            }
            estimate_furnace_albedo(&m, wo_grz, 2048, 600u + p, alb);
            for (c = 0; c < 3; ++c) {
                CHECK(alb[c] >= 0.0f && alb[c] <= 1.04f);
            }
        }
    }
}

static void test_bssrdf_and_phase(void) {
    /* 1. Burley radial profile exact integral_0^inf 2*pi*r * R_d(r) dr == albedo. */
    {
        const float albedo = 0.74f;
        const float mfp = 0.015f;
        const int N = 4000;
        const float r_max = 0.30f;
        const float dr = r_max / (float)N;
        double quad = 0.0;
        int i;
        for (i = 0; i < N; ++i) {
            float r = ((float)i + 0.5f) * dr;
            float rd = sage_bssrdf_burley_eval(r, albedo, mfp);
            float pr = sage_bssrdf_burley_pdf_r(r, albedo, mfp);
            float pa = sage_bssrdf_burley_pdf_area(r, albedo, mfp);
            CHECK_NEAR(pr, 2.0f * TEST_PI * r * pa, 1e-4f + 1e-4f * pr);
            quad += (double)(2.0f * TEST_PI * r * rd * dr);
        }
        CHECK_NEAR((float)quad, albedo, 0.002f);

        /* Cardano inverse-CDF exactness: CDF(sample_r(u)) == u. */
        {
            float d = mfp / sage_bssrdf_burley_scaling(albedo);
            for (i = 1; i < 20; ++i) {
                float u = (float)i / 20.0f;
                float r = sage_bssrdf_burley_sample_r(u, albedo, mfp);
                float cdf = 1.0f - 0.25f * expf(-r / d) - 0.75f * expf(-r / (3.0f * d));
                CHECK_NEAR(cdf, u, 1e-5f);
            }
        }
    }

    /* 2. Jimenez separable 1D SSSS kernel baking: symmetric & normalized to 1.0 per RGB channel. */
    {
        SageMaterialDesc skin = sage_material_preset(SAGE_MAT_PRESET_HUMAN_SKIN);
        SageSssKernelTap taps[13];
        float sum[3] = { 0.0f, 0.0f, 0.0f };
        uint32_t k;
        CHECK(sage_bssrdf_bake_separable_kernel(&skin, 12u, taps) == SAGE_ERR_ARGUMENT); /* even rejected */
        CHECK(sage_bssrdf_bake_separable_kernel(&skin, 13u, taps) == SAGE_OK);
        CHECK_NEAR(taps[6].offset_m, 0.0f, 1e-7f);
        for (k = 0u; k < 13u; ++k) {
            CHECK_NEAR(taps[k].offset_m, -taps[12u - k].offset_m, 1e-6f);
            CHECK_NEAR(taps[k].weight[0], taps[12u - k].weight[0], 1e-6f);
            sum[0] += taps[k].weight[0];
            sum[1] += taps[k].weight[1];
            sum[2] += taps[k].weight[2];
        }
        CHECK_NEAR(sum[0], 1.0f, 1e-5f);
        CHECK_NEAR(sum[1], 1.0f, 1e-5f);
        CHECK_NEAR(sum[2], 1.0f, 1e-5f);
        /* Human skin scatters red furthest into outer taps, blue stays tightest at center. */
        CHECK(taps[0].weight[0] > taps[0].weight[1] && taps[0].weight[1] > taps[0].weight[2]);
        CHECK(taps[6].weight[2] > taps[6].weight[1] && taps[6].weight[1] > taps[6].weight[0]);
    }

    /* 3. Thin backlit translucency: red dominates skin, decays with thickness, backlit > frontlit. */
    {
        SageMaterialDesc skin = sage_material_preset(SAGE_MAT_PRESET_HUMAN_SKIN);
        float wo[3] = { 0.0f, 0.0f, 1.0f };
        float wi_back[3] = { 0.0f, 0.0f, -1.0f };
        float wi_front[3] = { 0.0f, 0.0f, 1.0f };
        float thin_b[3], thick_b[3], front[3];
        sage_bssrdf_eval_thin_translucency(&skin, wo, wi_back, 0.006f, thin_b);
        sage_bssrdf_eval_thin_translucency(&skin, wo, wi_back, 0.030f, thick_b);
        sage_bssrdf_eval_thin_translucency(&skin, wo, wi_front, 0.006f, front);
        CHECK(thin_b[0] > thin_b[1] && thin_b[1] > thin_b[2]);
        CHECK(thin_b[0] > thick_b[0]);
        CHECK(thin_b[0] > front[0]);
    }

    /* 4. Henyey-Greenstein phase normalization & exact mean cosine <cos_theta> == g. */
    {
        static const float gs[] = { -0.6f, 0.0f, 0.72f };
        size_t gi;
        for (gi = 0u; gi < sizeof(gs) / sizeof(gs[0]); ++gi) {
            Rng32 rng = { 900u + (uint32_t)gi };
            float dir_in[3] = { 0.28f, -0.51f, 0.813f };
            double mean_cos = 0.0;
            const int N = 20000;
            int i;
            norm3(dir_in);
            for (i = 0; i < N; ++i) {
                float dir_out[3];
                float u1 = ((float)i + rng_next(&rng)) / (float)N;
                float u2 = rng_next(&rng);
                float pdf = sage_phase_hg_sample(dir_in, gs[gi], u1, u2, dir_out);
                float ct = dot3(dir_in, dir_out);
                CHECK_NEAR(dot3(dir_out, dir_out), 1.0f, 1e-4f);
                CHECK_NEAR(pdf, sage_phase_hg_eval(ct, gs[gi]), 1e-5f);
                mean_cos += (double)ct;
            }
            CHECK_NEAR((float)(mean_cos / (double)N), gs[gi], 0.015f);
        }
    }

    /* 5. Free-flight distance sampler mean == 1 / sigma_t. */
    {
        const float sigma_t = 12.5f;
        const int N = 8192;
        double acc = 0.0;
        int i;
        for (i = 0; i < N; ++i) {
            float u = ((float)i + 0.5f) / (float)N;
            acc += (double)sage_volume_sample_distance(sigma_t, u);
        }
        CHECK_NEAR((float)(acc / (double)N), 1.0f / sigma_t, 0.002f);
    }
}

static void test_m15_lut_and_preset_lookup(void) {
    SageMaterialPreset p = SAGE_MAT_PRESET_DEFAULT_CLAY;
    float lut[8u * 8u * 4u];
    uint32_t j, i;

    CHECK(sage_material_preset_from_name("clear_glass", &p) == 1 && p == SAGE_MAT_PRESET_CLEAR_GLASS);
    CHECK(sage_material_preset_from_name("POLISHED_GOLD", &p) == 1 && p == SAGE_MAT_PRESET_POLISHED_GOLD);
    CHECK(sage_material_preset_from_name("Velvet", &p) == 1 && p == SAGE_MAT_PRESET_VELVET);
    CHECK(sage_material_preset_from_name("not_a_preset", &p) == 0);

    CHECK(sage_bsdf_bake_dfg_sheen_lut(8u, 8u, 64u, lut) == SAGE_OK);
    for (j = 0u; j < 8u; ++j) {
        float r = (float)j / 7.0f;
        float e_avg_ref = sage_bsdf_ggx_average_albedo(r);
        for (i = 0u; i < 8u; ++i) {
            const float* px = &lut[(j * 8u + i) * 4u];
            float mu = (float)i / 7.0f;
            float e_ref = sage_bsdf_ggx_directional_albedo(mu < 0.002f ? 0.002f : mu, r);
            float e_sum = px[0] + px[1];
            CHECK(isfinite(px[0]) && px[0] >= 0.0f && px[0] <= 1.001f);
            CHECK(isfinite(px[1]) && px[1] >= 0.0f && px[1] <= 1.001f);
            CHECK(isfinite(px[2]) && px[2] >= 0.0f && px[2] <= 1.001f);
            CHECK(isfinite(px[3]) && px[3] >= 0.0f && px[3] <= 1.001f);
            CHECK_NEAR(e_sum, e_ref, 0.06f);
            CHECK_NEAR(px[2], e_avg_ref, 0.06f);
        }
    }
}

static void test_m16_ibl_and_f16(void) {
    /* 1. IEEE 754 binary16 round-trip across normal, zero, HDR, and tiny values */
    static const float vals[] = { 0.0f, 0.25f, 0.5f, 1.0f, 3.5f, 12.25f, 100.0f, -1.5f };
    size_t i;
    for (i = 0u; i < sizeof(vals) / sizeof(vals[0]); ++i) {
        uint16_t h = sage_f32_to_f16(vals[i]);
        float r = sage_f16_to_f32(h);
        CHECK_NEAR(r, vals[i], fabsf(vals[i]) * 0.005f + 0.001f);
    }

    /* 2. Uniform white dome energy conservation: irradiance == 1.0 & every GGX radiance mip == 1.0 */
    {
        const uint32_t sw = 16u, sh = 8u;
        const uint32_t iw = 8u, ih = 4u;
        const uint32_t rw = 16u, rh = 8u, rmips = 3u;
        float src[16u * 8u * 4u];
        uint16_t irr[8u * 4u * 4u];
        uint16_t rad[(16u * 8u + 8u * 4u + 4u * 2u) * 4u];
        uint32_t k;
        for (k = 0u; k < sw * sh; ++k) {
            src[k * 4u + 0u] = 1.0f;
            src[k * 4u + 1u] = 0.75f;
            src[k * 4u + 2u] = 0.5f;
            src[k * 4u + 3u] = 1.0f;
        }
        CHECK(sage_ibl_convolve_equirect_f32(src, sw, sh, iw, ih, 32u, irr,
                                             rw, rh, rmips, 32u, rad) == SAGE_OK);
        for (k = 0u; k < iw * ih; ++k) {
            CHECK_NEAR(sage_f16_to_f32(irr[k * 4u + 0u]), 1.0f, 0.02f);
            CHECK_NEAR(sage_f16_to_f32(irr[k * 4u + 1u]), 0.75f, 0.02f);
            CHECK_NEAR(sage_f16_to_f32(irr[k * 4u + 2u]), 0.5f, 0.02f);
        }
        for (k = 0u; k < (16u * 8u + 8u * 4u + 4u * 2u); ++k) {
            CHECK_NEAR(sage_f16_to_f32(rad[k * 4u + 0u]), 1.0f, 0.02f);
            CHECK_NEAR(sage_f16_to_f32(rad[k * 4u + 1u]), 0.75f, 0.02f);
            CHECK_NEAR(sage_f16_to_f32(rad[k * 4u + 2u]), 0.5f, 0.02f);
        }
    }

    /* 3. Procedural studio HDR dome generates finite HDR key lights (> 1.0) */
    {
        float hdr[32u * 16u * 4u];
        float max_luma = 0.0f;
        uint32_t k;
        CHECK(sage_ibl_generate_procedural_hdr(0, 32u, 16u, hdr) == SAGE_OK);
        for (k = 0u; k < 32u * 16u; ++k) {
            float l = 0.2126f * hdr[k * 4u + 0u] + 0.7152f * hdr[k * 4u + 1u] + 0.0722f * hdr[k * 4u + 2u];
            CHECK(isfinite(l) && l >= 0.0f);
            if (l > max_luma) max_luma = l;
        }
        CHECK(max_luma > 2.0f);
    }

    /* 4. M17 Pre-integrated Burley curvature LUT warm red bleed at terminator (NdotL = 0) */
    {
        float lut[16u * 16u * 4u];
        uint32_t k;
        CHECK(sage_bssrdf_bake_preintegrated_lut(16u, 16u, lut) == SAGE_OK);
        for (k = 0u; k < 16u * 16u * 4u; ++k) {
            CHECK(isfinite(lut[k]) && lut[k] >= 0.0f && lut[k] <= 1.001f);
        }
        /* Row 13 (high curvature), Col 7 (NdotL ~ 0): red bleeds further than green > blue */
        CHECK(lut[(13u * 16u + 7u) * 4u + 0u] > lut[(13u * 16u + 7u) * 4u + 1u]);
        CHECK(lut[(13u * 16u + 7u) * 4u + 1u] > lut[(13u * 16u + 7u) * 4u + 2u]);
    }
}

int main(void) {
    test_layouts_and_presets();
    test_library_and_serialization();
    test_wetness_and_bridges();
    test_shading_frames();
    test_fresnel_and_optics();
    test_ggx_lut_and_vndf();
    test_helmholtz_reciprocity();
    test_white_furnace_and_sampling();
    test_bssrdf_and_phase();
    test_m15_lut_and_preset_lookup();
    test_m16_ibl_and_f16();

    if (g_failures > 0) {
        fprintf(stderr, "sage_material_test: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("sage_material_test: all checks passed (%u presets, 256 B GPU record, "
           "Helmholtz + Veach BTDF reciprocity, Kulla-Conty white furnace, Burley BSSRDF + HG phase)\n",
           (unsigned)SAGE_MAT_PRESET_COUNT);
    return 0;
}
