/* SPDX-License-Identifier: Apache-2.0 */
/*
 * M15 verification test (C++17):
 *   1. Loads demo.sagepack via SageVfs (zero fopen in libsage_asset) and verifies:
 *        - materials/demo_materials (SAGE_ASSET_MATERIAL, .mat.ini -> SAGEMTL1)
 *        - materials/pbr_showcase   (SAGE_ASSET_MATERIAL, glTF 2.0 KHR_materials_* -> SAGEMTL1,
 *                                    verifying ALL 11 KHR_materials_* extensions!)
 *        - meshes/pbr_showcase      (SAGEMSH2 with SAGE_MSH2_FLAG_HAS_SUBMESHES |
 *                                    SAGE_MSH2_FLAG_HAS_TRI_MAT_IDS, 3 submeshes, exact tri IDs)
 *        - luts/bsdf_ggx_sheen      (32x32 RGBA16F SAGETEX1 virtual LUT, 8 KiB, zero phys bytes)
 *   2. Verifies live hot reload of a tweaked .mat.ini material both via:
 *        - dev-host SageVfs hot_vfs + sage_asset_check_hot_reload()
 *        - incremental libsage_pack delta patch + sage_asset_mount_patch() + sage_asset_reload()
 *      and verifies SageMaterialLib upserts preserve handles & bump revision.
 *   3. Verifies sage_pack_audit_budget() reports SAGEMTL1 material counts/bytes and BSDF LUT bytes.
 */
#include "sage/sage_asset.h"
#include "sage/sage_material.h"
#include "sage/sage_pack.h"
#include "sage/sage_platform.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "M15 FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                             \
        }                                                                         \
    } while (0)

#define CHECK_NEAR(a, b, eps) CHECK(std::fabs((double)(a) - (double)(b)) <= (double)(eps))

static float f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            float v = (float)mant * (1.0f / 1024.0f) * (1.0f / 16384.0f);
            return sign ? -v : v;
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

static void write_text_file(const fs::path& p, const std::string& content) {
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), (std::streamsize)content.size());
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: sage_m15_test <source_dir> <build_dir> <demo.sagepack>\n");
        return 1;
    }
    fs::path src_dir(argv[1]);
    fs::path bld_dir(argv[2]);
    std::string demo_pack_name(argv[3]);
    fs::path demo_pack_full = bld_dir / demo_pack_name;

    /* 1. Verify sage_pack_audit_budget includes M15 materials & BSDF LUT */
    {
        SagePackBudgetReport rep = {};
        CHECK(sage_pack_audit_budget(demo_pack_full.string().c_str(), &rep) == SAGE_OK);
        CHECK(rep.material_asset_count >= 2u);
        CHECK(rep.material_record_count >= 11u); /* 8 demo_materials + 3 pbr_showcase */
        CHECK(rep.material_bytes >= 11u * 300u);
        CHECK(rep.lut_count >= 1u);
        CHECK(rep.lut_bytes >= 32u * 32u * 8u);
        std::printf("sage_m15_test: budget audit OK (%u SAGEMTL1 packs, %u records, %llu B; %u LUT, %llu B)\n",
                    rep.material_asset_count, rep.material_record_count,
                    (unsigned long long)rep.material_bytes,
                    rep.lut_count, (unsigned long long)rep.lut_bytes);
    }

    /* 2. Verify runtime loading from demo.sagepack via SageVfs */
    {
        SageVfs* vfs = sage_vfs_stdio_create(bld_dir.string().c_str(), nullptr);
        SageAssetManagerConfig ac = sage_asset_manager_config_default();
        SageAssetManager* mgr = sage_asset_manager_create(&ac, nullptr);
        CHECK(vfs && mgr);
        CHECK(sage_asset_mount_pack(mgr, vfs, demo_pack_name.c_str()) == SAGE_OK);

        /* 2a. .mat.ini SAGEMTL1 library */
        SageAssetHandle h_demo_mat = SAGE_ASSET_INVALID_HANDLE;
        SageMaterialAssetView mv = {};
        CHECK(sage_asset_load(mgr, "materials/demo_materials", SAGE_ASSET_MATERIAL, &h_demo_mat) == SAGE_OK);
        CHECK(sage_asset_type(mgr, h_demo_mat) == SAGE_ASSET_MATERIAL);
        CHECK(std::strcmp(sage_asset_type_name(SAGE_ASSET_MATERIAL), "material") == 0);
        CHECK(sage_asset_get_material(mgr, h_demo_mat, &mv) == SAGE_OK);
        CHECK(mv.material_count == 8u);

        SageMaterialLibConfig lcfg = sage_material_lib_config_default();
        lcfg.preload_presets = 0;
        SageMaterialLib* lib = sage_material_lib_create(&lcfg, nullptr);
        CHECK(lib != nullptr);
        uint32_t loaded_n = 0u;
        CHECK(sage_asset_load_materials_into_lib(mgr, h_demo_mat, lib, &loaded_n) == SAGE_OK);
        CHECK(loaded_n == 8u);

        SageMaterialHandle h_wine = sage_material_lib_find(lib, "BistroWineGlass");
        SageMaterialHandle h_awning = sage_material_lib_find(lib, "BistroFabricAwning");
        SageMaterialHandle h_leaf = sage_material_lib_find(lib, "BistroFoliageLeaf");
        SageMaterialHandle h_wax = sage_material_lib_find(lib, "BistroWaxCandle");
        SageMaterialHandle h_cobble = sage_material_lib_find(lib, "BistroCobblestone");
        CHECK(h_wine && h_awning && h_leaf && h_wax && h_cobble);

        const SageMaterialDesc* d_wine = sage_material_lib_get(lib, h_wine);
        const SageMaterialDesc* d_awning = sage_material_lib_get(lib, h_awning);
        const SageMaterialDesc* d_leaf = sage_material_lib_get(lib, h_leaf);
        const SageMaterialDesc* d_wax = sage_material_lib_get(lib, h_wax);
        const SageMaterialDesc* d_cobble = sage_material_lib_get(lib, h_cobble);
        CHECK(d_wine && d_awning && d_leaf && d_wax && d_cobble);
        CHECK_NEAR(d_wine->ior, 1.53f, 1e-4f);
        CHECK_NEAR(d_wine->transmission, 0.96f, 1e-4f);
        CHECK_NEAR(d_wine->dispersion, 0.042f, 1e-4f);
        CHECK((d_wine->shading_flags & SAGE_MAT_FLAG_THIN_WALLED) == 0u);
        CHECK_NEAR(d_awning->sheen_weight, 0.90f, 1e-4f);
        CHECK_NEAR(d_awning->sheen_roughness, 0.40f, 1e-4f);
        CHECK((d_leaf->shading_flags & SAGE_MAT_FLAG_THIN_WALLED) != 0u);
        CHECK((d_leaf->shading_flags & SAGE_MAT_FLAG_DOUBLE_SIDED) != 0u);
        CHECK((d_leaf->shading_flags & SAGE_MAT_FLAG_ALPHA_CUTOUT) != 0u);
        CHECK_NEAR(d_leaf->subsurface_weight, 0.60f, 1e-4f);
        CHECK_NEAR(d_wax->subsurface_weight, 0.88f, 1e-4f);
        CHECK_NEAR(d_cobble->wetness_porosity, 0.90f, 1e-4f);
        CHECK_NEAR(d_cobble->density_kg_m3, 2600.0f, 1e-2f);

        /* 2b. glTF 2.0 all 11 KHR_materials_* extensions */
        SageAssetHandle h_gltf_mat = SAGE_ASSET_INVALID_HANDLE;
        SageMaterialAssetView gmv = {};
        CHECK(sage_asset_load(mgr, "materials/pbr_showcase", SAGE_ASSET_MATERIAL, &h_gltf_mat) == SAGE_OK);
        CHECK(sage_asset_get_material(mgr, h_gltf_mat, &gmv) == SAGE_OK);
        CHECK(gmv.material_count == 3u);

        const SageMaterialDesc& m0 = gmv.materials[0]; /* ShowcaseGlassPrism */
        CHECK(std::strcmp(m0.name, "ShowcaseGlassPrism") == 0);
        CHECK_NEAR(m0.ior, 1.55f, 1e-4f);                         /* KHR_materials_ior */
        CHECK_NEAR(m0.specular_ior_level, 0.90f, 1e-4f);          /* KHR_materials_specular */
        CHECK_NEAR(m0.specular_tint[0], 0.95f, 1e-4f);
        CHECK_NEAR(m0.transmission, 0.94f, 1e-4f);                /* KHR_materials_transmission */
        CHECK((m0.shading_flags & SAGE_MAT_FLAG_THIN_WALLED) == 0u); /* KHR_materials_volume thickness=0.4 */
        CHECK_NEAR(m0.attenuation_color[0], 0.85f, 1e-4f);
        CHECK_NEAR(m0.attenuation_distance_m, 0.50f, 1e-4f);
        CHECK_NEAR(m0.coat_weight, 0.50f, 1e-4f);                 /* KHR_materials_clearcoat */
        CHECK_NEAR(m0.coat_roughness, 0.08f, 1e-4f);
        CHECK_NEAR(m0.iridescence, 0.65f, 1e-4f);                 /* KHR_materials_iridescence */
        CHECK_NEAR(m0.iridescence_ior, 1.38f, 1e-4f);
        CHECK_NEAR(m0.iridescence_thickness_nm, 520.0f, 1e-2f);
        CHECK_NEAR(m0.dispersion, 0.045f, 1e-4f);                 /* KHR_materials_dispersion */

        const SageMaterialDesc& m1 = gmv.materials[1]; /* ShowcaseVelvetAniso */
        CHECK(std::strcmp(m1.name, "ShowcaseVelvetAniso") == 0);
        CHECK_NEAR(m1.sheen_weight, 1.0f, 1e-4f);                 /* KHR_materials_sheen */
        CHECK_NEAR(m1.sheen_color[0], 0.82f, 1e-4f);
        CHECK_NEAR(m1.sheen_roughness, 0.38f, 1e-4f);
        CHECK_NEAR(m1.anisotropy, 0.72f, 1e-4f);                  /* KHR_materials_anisotropy */
        CHECK_NEAR(m1.anisotropy_rotation, 0.50f, 1e-4f);
        CHECK_NEAR(m1.emissive_strength, 3.5f, 1e-4f);            /* KHR_materials_emissive_strength */
        CHECK_NEAR(m1.emissive_color[2], 1.0f, 1e-4f);

        const SageMaterialDesc& m2 = gmv.materials[2]; /* ShowcaseUnlitSign */
        CHECK(std::strcmp(m2.name, "ShowcaseUnlitSign") == 0);
        CHECK((m2.shading_flags & SAGE_MAT_FLAG_UNLIT) != 0u);    /* KHR_materials_unlit */
        CHECK((m2.shading_flags & SAGE_MAT_FLAG_DOUBLE_SIDED) != 0u);
        CHECK((m2.shading_flags & SAGE_MAT_FLAG_ALPHA_CUTOUT) != 0u);
        CHECK_NEAR(m2.alpha_cutoff, 0.45f, 1e-4f);

        /* 2c. SAGEMSH2 per-submesh & per-triangle material_id stream */
        SageAssetHandle h_mesh = SAGE_ASSET_INVALID_HANDLE;
        SageMeshAssetView mesh_v = {};
        CHECK(sage_asset_load(mgr, "meshes/pbr_showcase", SAGE_ASSET_MESH, &h_mesh) == SAGE_OK);
        CHECK(sage_asset_get_mesh(mgr, h_mesh, &mesh_v) == SAGE_OK);
        CHECK((mesh_v.flags & SAGE_MSH2_FLAG_HAS_SUBMESHES) != 0u);
        CHECK((mesh_v.flags & SAGE_MSH2_FLAG_HAS_TRI_MAT_IDS) != 0u);
        CHECK(mesh_v.submesh_count == 3u && mesh_v.submeshes != nullptr);
        CHECK(mesh_v.material_count == 3u);
        CHECK(mesh_v.index_count == 36u);
        CHECK(mesh_v.tri_material_id_count == 12u && mesh_v.tri_material_ids != nullptr);
        for (uint32_t s = 0u; s < 3u; ++s) {
            CHECK(mesh_v.submeshes[s].first_index == s * 12u);
            CHECK(mesh_v.submeshes[s].index_count == 12u);
            CHECK(mesh_v.submeshes[s].material_id == s);
        }
        for (uint32_t t = 0u; t < 12u; ++t) {
            CHECK(mesh_v.tri_material_ids[t] == (uint16_t)(t / 4u));
        }

        /* 2d. Precomputed 32x32 RGBA16F GGX DFG + Sheen LUT (virtual-resident SAGETEX1) */
        SageAssetHandle h_lut = SAGE_ASSET_INVALID_HANDLE;
        SageTextureAssetView lut_v = {};
        const uint8_t* lut_bytes = nullptr;
        size_t lut_sz = 0u;
        CHECK(sage_asset_load(mgr, "luts/bsdf_ggx_sheen", SAGE_ASSET_TEXTURE, &h_lut) == SAGE_OK);
        CHECK(sage_asset_get_texture(mgr, h_lut, &lut_v) == SAGE_OK);
        CHECK(lut_v.width == 32u && lut_v.height == 32u && lut_v.mip_count == 1u);
        CHECK(lut_v.rgba_format == SAGE_GPU_FORMAT_RGBA16_FLOAT);
        CHECK(lut_v.physical_size == 0u); /* 100% resident in virtual page */
        CHECK(sage_asset_texture_get_mip(&lut_v, 0u, SAGE_GPU_FORMAT_RGBA16_FLOAT,
                                         &lut_bytes, &lut_sz) == SAGE_OK);
        CHECK(lut_sz == 32u * 32u * 8u);
        const uint16_t* hpx = reinterpret_cast<const uint16_t*>(lut_bytes);
        /* Verify normal-incidence smooth mirror (x=31, y=0): DFG_A + DFG_B ~= 1.0 */
        {
            const uint16_t* p = hpx + (0u * 32u + 31u) * 4u;
            float r = f16_to_f32(p[0]);
            float g = f16_to_f32(p[1]);
            float b = f16_to_f32(p[2]);
            float a = f16_to_f32(p[3]);
            CHECK_NEAR(r + g, 1.0f, 0.02f);
            CHECK_NEAR(b, 1.0f, 0.02f);
            CHECK(a >= 0.0f && a <= 1.0f);
        }
        /* Verify rough surface (x=16, y=31): E_ggx = R+G matches CPU oracle within tolerance */
        {
            const uint16_t* p = hpx + (31u * 32u + 16u) * 4u;
            float r = f16_to_f32(p[0]);
            float g = f16_to_f32(p[1]);
            float b = f16_to_f32(p[2]);
            float a = f16_to_f32(p[3]);
            float mu = 16.0f / 31.0f;
            CHECK_NEAR(r + g, sage_bsdf_ggx_directional_albedo(mu, 1.0f), 0.06f);
            CHECK_NEAR(b, sage_bsdf_ggx_average_albedo(1.0f), 0.06f);
            CHECK(a > 0.05f && a <= 1.0f);
        }

        sage_material_lib_destroy(lib);
        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(vfs);
        std::printf("sage_m15_test: demo.sagepack SAGEMTL1 (11 glTF KHR_* + .mat.ini), SAGEMSH2 mat IDs & 32x32 LUT OK\n");
    }

    /* 3. Live hot-reload test of a tweaked material (both hot_vfs & delta .sagepack patch) */
    {
        fs::path work = bld_dir / "sage_m15_test_work";
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        fs::path mat_ini = work / "hero.mat.ini";
        fs::path base_pack = work / "base.sagepack";
        fs::path delta_pack = work / "delta.sagepack";
        fs::path cache_dir = work / "cache";

        write_text_file(mat_ini,
                        "[HeroAlloy]\npreset = polished_gold\nroughness = 0.25\ncoat_weight = 0.0\n");

        SagePackConfig pcfg = sage_pack_config_default();
        std::string cache_str = cache_dir.string();
        pcfg.cache_dir = cache_str.c_str();
        SagePackContext* ctx = sage_pack_context_create(&pcfg);
        CHECK(ctx != nullptr);
        CHECK(sage_pack_add_material(ctx, "materials/hero", mat_ini.string().c_str()) == SAGE_OK);
        CHECK(sage_pack_add_bsdf_lut(ctx, "luts/bsdf_ggx_sheen") == SAGE_OK);

        SagePackBuildStats st1 = {};
        CHECK(sage_pack_build(ctx, base_pack.string().c_str(), nullptr, &st1) == SAGE_OK);
        CHECK(st1.rebuilt_entries == 2u);

        SageVfs* vfs = sage_vfs_stdio_create(work.string().c_str(), nullptr);
        SageVfs* hot_vfs = sage_vfs_memory_create(nullptr);
        SageAssetManagerConfig ac = sage_asset_manager_config_default();
        SageAssetManager* mgr = sage_asset_manager_create(&ac, nullptr);
        SageMaterialLibConfig lcfg = sage_material_lib_config_default();
        lcfg.preload_presets = 0;
        SageMaterialLib* lib = sage_material_lib_create(&lcfg, nullptr);
        CHECK(vfs && hot_vfs && mgr && lib);

        CHECK(sage_asset_mount_pack(mgr, vfs, "base.sagepack") == SAGE_OK);
        SageAssetHandle h_mat = SAGE_ASSET_INVALID_HANDLE;
        CHECK(sage_asset_load(mgr, "materials/hero", SAGE_ASSET_MATERIAL, &h_mat) == SAGE_OK);
        CHECK(sage_asset_load_materials_into_lib(mgr, h_mat, lib, nullptr) == SAGE_OK);

        SageMaterialHandle mh = sage_material_lib_find(lib, "HeroAlloy");
        CHECK(mh != SAGE_MATERIAL_INVALID_HANDLE);
        CHECK_NEAR(sage_material_lib_get(lib, mh)->roughness, 0.25f, 1e-4f);
        uint64_t rev1 = sage_material_lib_revision(lib);

        /* Tweak hero.mat.ini -> incremental delta patch rebuilds ONLY materials/hero (LUT stays cached!) */
        write_text_file(mat_ini,
                        "[HeroAlloy]\npreset = polished_gold\nroughness = 0.08\ncoat_weight = 0.75\n");
        SagePackBuildStats st2 = {};
        CHECK(sage_pack_build_delta_patch(ctx, base_pack.string().c_str(),
                                          delta_pack.string().c_str(), &st2) == SAGE_OK);
        CHECK(st2.rebuilt_entries == 1u && st2.cached_entries == 1u && st2.emitted_entries == 1u);

        CHECK(sage_asset_mount_patch(mgr, vfs, "delta.sagepack") == SAGE_OK);
        CHECK(sage_asset_reload(mgr, h_mat) == SAGE_OK);
        CHECK(sage_asset_load_materials_into_lib(mgr, h_mat, lib, nullptr) == SAGE_OK);
        CHECK(sage_material_lib_revision(lib) > rev1);
        CHECK_NEAR(sage_material_lib_get(lib, mh)->roughness, 0.08f, 1e-4f);
        CHECK_NEAR(sage_material_lib_get(lib, mh)->coat_weight, 0.75f, 1e-4f);

        /* Also verify direct SageVfs hot_vfs reload via sage_asset_check_hot_reload() */
        SageMaterialDesc hot_desc = *sage_material_lib_get(lib, mh);
        hot_desc.roughness = 0.62f;
        uint8_t* hot_blob = nullptr;
        size_t hot_sz = 0u;
        CHECK(sage_material_serialize(&hot_desc, 1u, nullptr, &hot_blob, &hot_sz) == SAGE_OK);
        CHECK(sage_vfs_memory_mount(hot_vfs, "materials/hero", hot_blob, hot_sz) == SAGE_OK);
        sage_asset_set_hot_reload_vfs(mgr, hot_vfs);
        CHECK(sage_asset_check_hot_reload(mgr) == 1u);
        CHECK(sage_asset_load_materials_into_lib(mgr, h_mat, lib, nullptr) == SAGE_OK);
        CHECK_NEAR(sage_material_lib_get(lib, mh)->roughness, 0.62f, 1e-4f);

        sage_free(nullptr, hot_blob);
        sage_pack_context_destroy(ctx);
        sage_material_lib_destroy(lib);
        sage_asset_manager_destroy(mgr);
        sage_vfs_destroy(hot_vfs);
        sage_vfs_destroy(vfs);
        fs::remove_all(work, ec);
        std::printf("sage_m15_test: live material hot reload (delta patch + hot_vfs) OK\n");
    }

    (void)src_dir;
    std::printf("sage_m15_test PASSED\n");
    return 0;
}
