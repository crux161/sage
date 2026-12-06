#include "sage/sage_asset.h"
#include "sage/sage_audio.h"
#include "sage/sage_gpu.h"
#include "sage/sage_jobs.h"
#include "sage/sage_phys.h"
#include "sage/sage_platform.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            return 1;                                                            \
        }                                                                        \
    } while (0)

static int test_lz4_and_hashes(void) {
    uint8_t src[4096];
    uint8_t comp[5120];
    uint8_t dst[4096];
    size_t i;
    size_t csz;
    size_t dsz;

    for (i = 0u; i < sizeof(src); ++i) {
        src[i] = (uint8_t)(((i / 17u) * 31u + (i % 7u)) & 0xFFu);
    }

    CHECK(sage_xxh64_str("textures/neko") != 0u);
    CHECK(sage_xxh64_str("textures/neko") != sage_xxh64_str("textures/cheese"));
    CHECK(sage_xxh32(src, sizeof(src), 0u) != 0u);

    csz = sage_lz4_compress(src, sizeof(src), comp, sizeof(comp));
    CHECK(csz > 0u && csz < sizeof(src));

    memset(dst, 0, sizeof(dst));
    dsz = sage_lz4_decompress(comp, csz, dst, sizeof(dst));
    CHECK(dsz == sizeof(src));
    CHECK(memcmp(src, dst, sizeof(src)) == 0);
    return 0;
}

static int test_scene_roundtrip(void) {
    SageWorldConfig wcfg = { 16u, 1.0f / 60.0f, 8u };
    SageWorld* w1 = sage_ecs_world_create(&wcfg);
    SageWorld* w2 = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = { {0.0f, 0.0f, 0.0f}, 16u };
    SagePhysicsWorld* p2 = sage_phys_world_create(&pcfg);
    SageEntity e1, e2;
    SageTransform t1, t2;
    SageRenderBinding r1 = {1u, 1u, 0u}, r2 = {2u, 2u, 0u};
    SagePhysicsBody b1, b2;
    uint8_t* bytes1 = NULL;
    uint8_t* bytes2 = NULL;
    size_t sz1 = 0u, sz2 = 0u;
    uint32_t restored = 0u;
    float vel[3] = {3.0f, 0.0f, 0.0f}, avel[3] = {0.0f, 0.0f, 0.0f};
    SageTransformView tv;

    CHECK(w1 && w2 && p2);
    e1 = sage_ecs_entity_create(w1);
    e2 = sage_ecs_entity_create(w1);
    sage_transform_identity(&t1);
    sage_transform_identity(&t2);
    t1.position_m[0] = -4.0f; t1.scale[0] = 0.5f; t1.scale[1] = 2.0f;
    t2.position_m[0] = 0.0f;  t2.scale[0] = 0.7f; t2.scale[1] = 0.7f;
    memset(&b1, 0, sizeof(b1));
    memset(&b2, 0, sizeof(b2));
    b1.shape = SAGE_PHYSICS_SHAPE_BOX; b1.flags = SAGE_PHYSICS_BODY_STATIC;
    b1.dimensions_m[0] = 0.25f; b1.dimensions_m[1] = 1.0f; b1.dimensions_m[2] = 0.5f;
    b2.shape = SAGE_PHYSICS_SHAPE_SPHERE; b2.mass_kg = 1.0f; b2.dimensions_m[0] = 0.35f;

    CHECK(sage_ecs_transform_set(w1, e1, &t1) == SAGE_OK);
    CHECK(sage_ecs_render_binding_set(w1, e1, &r1) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w1, e1, &b1) == SAGE_OK);
    CHECK(sage_ecs_transform_set(w1, e2, &t2) == SAGE_OK);
    CHECK(sage_ecs_render_binding_set(w1, e2, &r2) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(w1, e2, &b2) == SAGE_OK);

    CHECK(sage_phys_world_bind(p2, w2) == SAGE_OK);
    CHECK(sage_scene_serialize(w1, NULL, &bytes1, &sz1) == SAGE_OK);
    CHECK(sage_scene_deserialize(bytes1, sz1, w2, p2, &restored) == SAGE_OK);
    CHECK(restored == 2u);

    CHECK(sage_scene_serialize(w2, NULL, &bytes2, &sz2) == SAGE_OK);
    CHECK(sz1 == sz2 && memcmp(bytes1, bytes2, sz1) == 0);

    CHECK(sage_ecs_transform_view(w2, &tv) == SAGE_OK && tv.count == 2u);
    CHECK(sage_phys_body_set_velocity(p2, tv.entities[1], vel, avel) == SAGE_OK);
    CHECK(sage_ecs_advance(w2, 0.1f) == SAGE_OK);
    CHECK(sage_ecs_transform_view(w2, &tv) == SAGE_OK);
    CHECK(tv.components[1].position_m[0] > 0.1f);

    sage_free(NULL, bytes1);
    sage_free(NULL, bytes2);
    sage_phys_world_destroy(p2);
    sage_ecs_world_destroy(w1);
    sage_ecs_world_destroy(w2);
    return 0;
}

typedef struct AsyncState {
    int called;
    SageResult status;
} AsyncState;

static void on_async_done(SageAssetManager* mgr, SageAssetHandle h, SageResult st, void* ud) {
    AsyncState* a = (AsyncState*)ud;
    (void)mgr; (void)h;
    a->called++;
    a->status = st;
}

/* Helper: builds a minimal single-entry SAGEPAK2 buffer in memory for patch/guard tests. */
static size_t build_mem_pack2(uint8_t* out, size_t cap,
                              const char* vpath,
                              const void* payload, size_t payload_sz,
                              uint64_t base_guard_xxh64) {
    SagePack2Header hdr;
    uint64_t phash = sage_xxh64_str(vpath);
    SagePack2Entry e;
    SagePack2Chunk ch;
    size_t toc_bytes = sizeof(uint64_t) + sizeof(SagePack2Entry) + sizeof(SagePack2Chunk);
    size_t data_off = (sizeof(hdr) + toc_bytes + 15u) & ~(size_t)15u;
    size_t total = data_off + payload_sz;
    if (total > cap) return 0u;

    memset(out, 0, total);
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SAGE_PACK2_MAGIC, 8u);
    hdr.version = SAGE_PACK2_VERSION;
    hdr.flags = base_guard_xxh64 ? SAGE_PACK2_FLAG_IS_PATCH : 0u;
    hdr.toc_offset = (uint32_t)sizeof(hdr);
    hdr.toc_bytes = (uint32_t)toc_bytes;
    hdr.entry_count = 1u;
    hdr.chunk_count = 1u;
    hdr.page_alignment = SAGE_PACK2_PAGE_ALIGN;
    hdr.total_size = (uint64_t)total;

    memset(&e, 0, sizeof(e));
    e.asset_type = SAGE_ASSET_BLOB;
    e.flags = base_guard_xxh64 ? SAGE_PACK2_ENTRY_HAS_BASE_GUARD : 0u;
    e.first_virt_chunk = 0u;
    e.virt_chunk_count = 1u;
    e.virt_size = (uint32_t)payload_sz;
    e.content_xxh64 = sage_xxh64(payload, payload_sz, 0u);
    e.base_xxh64 = base_guard_xxh64;

    memset(&ch, 0, sizeof(ch));
    ch.file_offset = (uint64_t)data_off;
    ch.compressed_size = (uint32_t)payload_sz;
    ch.uncompressed_size = (uint32_t)payload_sz;
    ch.codec = SAGE_PACK_COMP_NONE;
    ch.xxh32 = sage_xxh32(payload, payload_sz, 0u);

    memcpy(out, &hdr, sizeof(hdr));
    memcpy(out + sizeof(hdr), &phash, sizeof(phash));
    memcpy(out + sizeof(hdr) + sizeof(phash), &e, sizeof(e));
    memcpy(out + sizeof(hdr) + sizeof(phash) + sizeof(e), &ch, sizeof(ch));
    memcpy(out + data_off, payload, payload_sz);
    return total;
}

static int test_in_memory_pack2_async_hot_reload_and_patch(void) {
    uint8_t base_buf[512], good_patch_buf[512], bad_patch_buf[512];
    const char* v1_text = "SAGEPAK2_BASE_CONTENT";
    const char* v2_text = "SAGEPAK2_PATCHED_CONTENT";
    const char* hot_text = "SAGEPAK2_HOT_RELOADED_V3";
    size_t base_sz, good_sz, bad_sz;
    uint64_t base_hash = sage_xxh64(v1_text, strlen(v1_text), 0u);

    SageJobPoolConfig jcfg = { 2u };
    SageJobPool* pool = sage_jobs_create(&jcfg);
    SageVfs* vfs = sage_vfs_memory_create(NULL);
    SageVfs* hot_vfs = sage_vfs_memory_create(NULL);
    SageAssetManagerConfig mcfg = sage_asset_manager_config_default();
    SageAssetManager* mgr;
    SageAssetHandle h1 = 0u, h2 = 0u;
    AsyncState astate = { 0, SAGE_ERR_BUSY };
    const uint8_t* ptr = NULL;
    size_t sz = 0u;

    CHECK(pool && vfs && hot_vfs);
    base_sz = build_mem_pack2(base_buf, sizeof(base_buf), "blobs/test.txt",
                              v1_text, strlen(v1_text), 0u);
    good_sz = build_mem_pack2(good_patch_buf, sizeof(good_patch_buf), "blobs/test.txt",
                              v2_text, strlen(v2_text), base_hash);
    bad_sz  = build_mem_pack2(bad_patch_buf, sizeof(bad_patch_buf), "blobs/test.txt",
                              v2_text, strlen(v2_text), base_hash ^ 0x1234ull);
    CHECK(base_sz > 0u && good_sz > 0u && bad_sz > 0u);

    CHECK(sage_vfs_memory_mount(vfs, "base.sagepack", base_buf, base_sz) == SAGE_OK);
    CHECK(sage_vfs_memory_mount(vfs, "good_patch.sagepack", good_patch_buf, good_sz) == SAGE_OK);
    CHECK(sage_vfs_memory_mount(vfs, "bad_patch.sagepack", bad_patch_buf, bad_sz) == SAGE_OK);

    mcfg.job_pool = pool;
    mgr = sage_asset_manager_create(&mcfg, NULL);
    CHECK(mgr != NULL);
    CHECK(sage_asset_mount_pack(mgr, vfs, "base.sagepack") == SAGE_OK);

    /* Hash-guarded patch with wrong base_xxh64 must FAIL CLOSED. */
    CHECK(sage_asset_mount_patch(mgr, vfs, "bad_patch.sagepack") != SAGE_OK);
    /* Hash-guarded patch with matching base_xxh64 must SUCCEED. */
    CHECK(sage_asset_mount_patch(mgr, vfs, "good_patch.sagepack") == SAGE_OK);

    /* Async load via SageJobPool should read the patched content! */
    CHECK(sage_asset_load_async(mgr, "blobs/test.txt", SAGE_ASSET_BLOB,
                                on_async_done, &astate, &h1) == SAGE_OK);
    CHECK(sage_asset_poll_async(mgr) == 1u);
    CHECK(astate.called == 1 && astate.status == SAGE_OK);
    CHECK(sage_asset_state(mgr, h1) == SAGE_ASSET_STATE_READY);
    CHECK(sage_asset_get_blob(mgr, h1, &ptr, &sz) == SAGE_OK);
    CHECK(sz == strlen(v2_text) && memcmp(ptr, v2_text, sz) == 0);

    /* Deduplication & refcounting */
    CHECK(sage_asset_load(mgr, "blobs/test.txt", SAGE_ASSET_BLOB, &h2) == SAGE_OK);
    CHECK(h2 == h1 && sage_asset_refcount(mgr, h1) == 2u);
    CHECK(sage_asset_release(mgr, h2) == SAGE_OK);
    CHECK(sage_asset_refcount(mgr, h1) == 1u);

    /* Dev-host hot reload */
    CHECK(sage_vfs_memory_mount(hot_vfs, "blobs/test.txt", hot_text, strlen(hot_text)) == SAGE_OK);
    sage_asset_set_hot_reload_vfs(mgr, hot_vfs);
    CHECK(sage_asset_check_hot_reload(mgr) == 1u);
    CHECK(sage_asset_reload_generation(mgr, h1) == 1u);
    CHECK(sage_asset_get_blob(mgr, h1, &ptr, &sz) == SAGE_OK);
    CHECK(sz == strlen(hot_text) && memcmp(ptr, hot_text, sz) == 0);

    /* Release & stale handle rejection */
    CHECK(sage_asset_release(mgr, h1) == SAGE_OK);
    CHECK(sage_asset_state(mgr, h1) == SAGE_ASSET_STATE_INVALID);
    CHECK(sage_asset_get_blob(mgr, h1, &ptr, &sz) != SAGE_OK);

    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(hot_vfs);
    sage_vfs_destroy(vfs);
    sage_jobs_destroy(pool);
    return 0;
}

static int test_demo_sagepack2(const char* pack_dir, const char* pack_name) {
    SageVfs* stdio_vfs = sage_vfs_stdio_create(pack_dir, NULL);
    uint8_t* pack_bytes = NULL;
    size_t pack_size = 0u;
    SageVfs* mem_vfs = NULL;
    SageAssetManager* mgr = NULL;
    SageAssetHandle h_vs, h_fs, h_svs, h_sfs, h_neko, h_cheese, h_mesh, h_bank, h_schema, h_scene;
    SageShaderAssetView vs_v, fs_v, svs_v, sfs_v;
    SageTextureAssetView tv_neko, tv_cheese;
    SageMeshAssetView mv;
    SageAudioBankView bv;
    SageSchemaView sv;
    const uint8_t* mip_ptr = NULL;
    size_t mip_sz = 0u;
    const uint8_t* scene_bytes = NULL;
    size_t scene_size = 0u;
    size_t phys_before = 0u, phys_after = 0u;
    uint32_t sidx = 0u, st_idx = 0u, decoded_full = 0u, decoded_seek = 0u;
    float mouse_speed = 0.0f, cat_speed = 0.0f;
    uint32_t varieties = 0u;
    const char* mode_name = NULL;
    float* full_pcm = NULL;
    float seek_pcm[512];
    uint32_t i;

    CHECK(stdio_vfs != NULL);
    CHECK(sage_vfs_read_all(stdio_vfs, pack_name, NULL, &pack_bytes, &pack_size) == SAGE_OK);
    sage_vfs_destroy(stdio_vfs);
    CHECK(pack_bytes != NULL && pack_size > sizeof(SagePack2Header));
    CHECK(memcmp(pack_bytes, SAGE_PACK2_MAGIC, 8u) == 0);

    /* Mount via pure memory SageVfs (proving zero runtime fopen / VMO compatibility). */
    mem_vfs = sage_vfs_memory_create(NULL);
    CHECK(mem_vfs != NULL);
    CHECK(sage_vfs_memory_mount(mem_vfs, "demo.sagepack", pack_bytes, pack_size) == SAGE_OK);

    mgr = sage_asset_manager_create(NULL, NULL);
    CHECK(mgr != NULL);
    CHECK(sage_asset_mount_pack(mgr, mem_vfs, "demo.sagepack") == SAGE_OK);

    /* Zero-copy nested sub-pack mount! */
    CHECK(sage_asset_mount_subpack(mgr, "subpacks/sprites.sagepack") == SAGE_OK);

    /* 1. Multi-target shaders (pong + sprite) */
    CHECK(sage_asset_load(mgr, "shaders/pong.vert", SAGE_ASSET_SHADER, &h_vs) == SAGE_OK);
    CHECK(sage_asset_load(mgr, "shaders/pong.frag", SAGE_ASSET_SHADER, &h_fs) == SAGE_OK);
    CHECK(sage_asset_load(mgr, "shaders/sprite.vert", SAGE_ASSET_SHADER, &h_svs) == SAGE_OK);
    CHECK(sage_asset_load(mgr, "shaders/sprite.frag", SAGE_ASSET_SHADER, &h_sfs) == SAGE_OK);
    CHECK(sage_asset_get_shader(mgr, h_vs, &vs_v) == SAGE_OK);
    CHECK(sage_asset_get_shader(mgr, h_fs, &fs_v) == SAGE_OK);
    CHECK(sage_asset_get_shader(mgr, h_svs, &svs_v) == SAGE_OK);
    CHECK(sage_asset_get_shader(mgr, h_sfs, &sfs_v) == SAGE_OK);
    CHECK(vs_v.spirv_word_count > 16u && vs_v.spirv_words[0] == 0x07230203u);
    CHECK(fs_v.spirv_word_count > 16u && fs_v.spirv_words[0] == 0x07230203u);
    CHECK(svs_v.spirv_word_count > 16u && svs_v.spirv_words[0] == 0x07230203u);
    CHECK(sfs_v.spirv_word_count > 16u && sfs_v.spirv_words[0] == 0x07230203u);
    CHECK(sfs_v.glsl330_source && strstr(sfs_v.glsl330_source, "#version 330") != NULL);
    CHECK(sfs_v.essl310_source && strstr(sfs_v.essl310_source, "#version 310 es") != NULL);

    /* Verify shaders load directly into SageGpuDevice (Ink backend). */
    {
        SageGpuDeviceConfig gcfg = sage_gpu_device_config_default();
        gcfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        gcfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        gcfg.surface_width = 64;
        gcfg.surface_height = 64;
        SageGpuDevice* gpu = sage_gpu_device_create(&gcfg);
        SageGpuShaderDesc sd;
        SageGpuShader gsh = 0u;
        CHECK(gpu != NULL);
        CHECK(sage_asset_fill_gpu_shader_desc(&sfs_v, NULL, NULL, &sd) == SAGE_OK);
        CHECK(sage_gpu_shader_create(gpu, &sd, &gsh) == SAGE_OK);
        sage_gpu_shader_destroy(gpu, gsh);
        sage_gpu_device_destroy(gpu);
    }

    /* 2. SAGETEX1 textures from nested subpack: real ASTC 4x4 + BC7 + RGBA8 + physical eviction */
    CHECK(sage_asset_load(mgr, "textures/neko", SAGE_ASSET_TEXTURE, &h_neko) == SAGE_OK);
    CHECK(sage_asset_load(mgr, "textures/cheese", SAGE_ASSET_TEXTURE, &h_cheese) == SAGE_OK);
    CHECK(sage_asset_get_texture(mgr, h_neko, &tv_neko) == SAGE_OK);
    CHECK(sage_asset_get_texture(mgr, h_cheese, &tv_cheese) == SAGE_OK);
    CHECK(tv_neko.width == 1152u && tv_neko.height == 32u && tv_neko.mip_count == 11u);
    CHECK(tv_cheese.width == 104u && tv_cheese.height == 104u && tv_cheese.mip_count == 7u);
    CHECK(tv_neko.astc_format == SAGE_GPU_FORMAT_ASTC_4x4_UNORM);
    CHECK(tv_neko.bcn_format == SAGE_GPU_FORMAT_BC7_UNORM);
    CHECK(tv_neko.tail_first_mip > 0u && tv_neko.tail_first_mip < tv_neko.mip_count);

    /* Mip 0 in all 3 formats (RGBA8, ASTC 4x4, BC7) */
    CHECK(sage_asset_texture_get_mip(&tv_neko, 0u, SAGE_GPU_FORMAT_RGBA8_UNORM, &mip_ptr, &mip_sz) == SAGE_OK);
    CHECK(mip_sz == 1152u * 32u * 4u);
    CHECK(sage_asset_texture_get_mip(&tv_neko, 0u, SAGE_GPU_FORMAT_ASTC_4x4_UNORM, &mip_ptr, &mip_sz) == SAGE_OK);
    CHECK(mip_sz == (1152u / 4u) * (32u / 4u) * 16u);
    CHECK(sage_asset_texture_get_mip(&tv_neko, 0u, SAGE_GPU_FORMAT_BC7_UNORM, &mip_ptr, &mip_sz) == SAGE_OK);
    CHECK(mip_sz == (1152u / 4u) * (32u / 4u) * 16u);

    /* Evict physical pages -> resident mip-tail stays live! */
    phys_before = sage_asset_physical_bytes_resident(mgr);
    CHECK(phys_before > 0u);
    CHECK(sage_asset_evict_physical(mgr, h_neko) == SAGE_OK);
    phys_after = sage_asset_physical_bytes_resident(mgr);
    CHECK(phys_after < phys_before);
    CHECK(sage_asset_get_texture(mgr, h_neko, &tv_neko) == SAGE_OK);
    CHECK(tv_neko.active_min_mip == tv_neko.tail_first_mip);
    CHECK(sage_asset_texture_get_mip(&tv_neko, tv_neko.tail_first_mip,
                                     SAGE_GPU_FORMAT_ASTC_4x4_UNORM, &mip_ptr, &mip_sz) == SAGE_OK && mip_sz > 0u);
    CHECK(sage_asset_ensure_physical(mgr, h_neko) == SAGE_OK);
    CHECK(sage_asset_get_texture(mgr, h_neko, &tv_neko) == SAGE_OK);
    CHECK(tv_neko.active_min_mip == 0u);

    /* Global mip_bias knob */
    sage_asset_set_texture_mip_bias(mgr, 2u);
    CHECK(sage_asset_get_texture(mgr, h_neko, &tv_neko) == SAGE_OK);
    CHECK(tv_neko.active_min_mip == 2u);
    sage_asset_set_texture_mip_bias(mgr, 0u);

    /* 3. SAGEMSH2 meshoptimizer mesh (vertices, indices, LODs, meshlets) */
    CHECK(sage_asset_load(mgr, "meshes/arena_cube", SAGE_ASSET_MESH, &h_mesh) == SAGE_OK);
    CHECK(sage_asset_get_mesh(mgr, h_mesh, &mv) == SAGE_OK);
    CHECK(mv.vertex_count >= 8u && mv.index_count == 36u);
    CHECK(mv.lod_count >= 1u && mv.meshlet_count >= 1u);
    CHECK(mv.vertices != NULL && mv.indices != NULL);

    /* 4. SAGEAUD1 QOA multi-stream audio bank + O(1) exact slice seek + SageAudioMixer */
    CHECK(sage_asset_load(mgr, "audio/demo_bank", SAGE_ASSET_AUDIO_BANK, &h_bank) == SAGE_OK);
    CHECK(sage_asset_get_audio_bank(mgr, h_bank, &bv) == SAGE_OK);
    CHECK(bv.stream_count >= 3u && bv.peak_total > 0u && bv.marker_total >= 6u);
    CHECK(sage_audio_bank_find_stream(&bv, "impact", &st_idx) == SAGE_OK);
    CHECK(sage_audio_bank_find_stream(&bv, "munch", &sidx) == SAGE_OK);
    CHECK(sage_audio_bank_find_stream(&bv, "pounce", &sidx) == SAGE_OK);
    CHECK(bv.streams[st_idx].codec == SAGE_AUDIO_CODEC_QOA);
    CHECK(bv.streams[st_idx].frame_count == 6000u && bv.streams[st_idx].sample_rate_hz == 48000u);

    full_pcm = (float*)sage_alloc(NULL, (size_t)bv.streams[st_idx].frame_count * sizeof(float));
    CHECK(full_pcm != NULL);
    CHECK(sage_audio_bank_decode_f32(&bv, st_idx, 0u, bv.streams[st_idx].frame_count,
                                     full_pcm, &decoded_full) == SAGE_OK);
    CHECK(decoded_full == 6000u);

    /* O(1) seek to frame 2048 must match full decode bit-for-bit! */
    CHECK(sage_audio_bank_decode_f32(&bv, st_idx, 2048u, 512u, seek_pcm, &decoded_seek) == SAGE_OK);
    CHECK(decoded_seek == 512u);
    for (i = 0u; i < 512u; ++i) {
        CHECK(fabsf(seek_pcm[i] - full_pcm[2048u + i]) < 1e-6f);
    }

    {
        SageAudioConfig acfg = { 48000u, 2u, 8u };
        SageAudioMixer* mixer = sage_audio_mixer_create(&acfg);
        SageAudioClip clip = 0u;
        CHECK(mixer != NULL);
        CHECK(sage_audio_clip_register(mixer, full_pcm, decoded_full,
                                       bv.streams[st_idx].channels, &clip) == SAGE_OK);
        sage_audio_mixer_destroy(mixer);
    }
    sage_free(NULL, full_pcm);

    /* 5. SAGEBIN1 self-describing binary schema */
    CHECK(sage_asset_load(mgr, "config/demo_chase", SAGE_ASSET_SCHEMA, &h_schema) == SAGE_OK);
    CHECK(sage_asset_get_schema(mgr, h_schema, &sv) == SAGE_OK);
    CHECK(sage_schema_find_struct(&sv, "ChaseConfig", &sidx) == SAGE_OK);
    CHECK(sage_schema_read_f32(&sv, sidx, 0u, "mouse_speed_mps", &mouse_speed) == SAGE_OK);
    CHECK(sage_schema_read_f32(&sv, sidx, 0u, "cat_speed_mps", &cat_speed) == SAGE_OK);
    CHECK(sage_schema_read_u32(&sv, sidx, 0u, "cheese_varieties", &varieties) == SAGE_OK);
    CHECK(sage_schema_read_str(&sv, sidx, 0u, "mode_name", &mode_name) == SAGE_OK);
    CHECK(mouse_speed > 4.0f && cat_speed > 3.0f && varieties == 15u);
    CHECK(mode_name != NULL && strcmp(mode_name, "Neko & Mouse Chase") == 0);

    /* 6. Binary scene -> SageWorld + Jolt physics step */
    CHECK(sage_asset_load(mgr, "scenes/pong", SAGE_ASSET_SCENE, &h_scene) == SAGE_OK);
    CHECK(sage_asset_get_blob(mgr, h_scene, &scene_bytes, &scene_size) == SAGE_OK);
    {
        SageWorldConfig wcfg = { 16u, 1.0f / 60.0f, 8u };
        SagePhysicsConfig pcfg = { {0.0f, 0.0f, 0.0f}, 16u };
        SageWorld* world = sage_ecs_world_create(&wcfg);
        SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
        uint32_t restored = 0u;
        CHECK(world && phys);
        CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);
        CHECK(sage_scene_deserialize(scene_bytes, scene_size, world, phys, &restored) == SAGE_OK);
        CHECK(restored == 6u);
        sage_phys_world_destroy(phys);
        sage_ecs_world_destroy(world);
    }

    /* 7. Pre-baked SAGEPHY1 Jolt colliders (mesh BVH + convex hull) */
    if (strcmp(sage_phys_backend_name(), "jolt") == 0) {
        SageAssetHandle h_col_mesh = SAGE_ASSET_INVALID_HANDLE;
        SageAssetHandle h_col_hull = SAGE_ASSET_INVALID_HANDLE;
        SageColliderAssetView cv_mesh, cv_hull;
        SageWorldConfig wcfg = { 16u, 1.0f / 60.0f, 8u };
        SagePhysicsConfig pcfg = { {0.0f, -9.81f, 0.0f}, 16u };
        SageWorld* world = sage_ecs_world_create(&wcfg);
        SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
        SageEntity e_mesh, e_hull;
        SageTransform tf;
        SagePhysicsBody pb;
        SageRayHit hit;
        float from_a[3] = { 0.0f, 5.0f, 0.0f }, to_a[3] = { 0.0f, -5.0f, 0.0f };
        float from_b[3] = { 5.0f, 5.0f, 0.0f }, to_b[3] = { 5.0f, -5.0f, 0.0f };

        CHECK(world && phys);
        CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);
        CHECK(sage_asset_load(mgr, "colliders/arena_cube", SAGE_ASSET_COLLIDER, &h_col_mesh) == SAGE_OK);
        CHECK(sage_asset_get_collider(mgr, h_col_mesh, &cv_mesh) == SAGE_OK);
        CHECK(cv_mesh.kind == SAGE_PHYS_BLOB_JOLT_MESH && cv_mesh.triangle_count == 12u);
        CHECK(cv_mesh.blob_bytes != NULL && cv_mesh.blob_size > sizeof(SagePhysBlobHeader));

        CHECK(sage_asset_load(mgr, "colliders/arena_cube_hull", SAGE_ASSET_COLLIDER, &h_col_hull) == SAGE_OK);
        CHECK(sage_asset_get_collider(mgr, h_col_hull, &cv_hull) == SAGE_OK);
        CHECK(cv_hull.kind == SAGE_PHYS_BLOB_JOLT_CONVEX_HULL && cv_hull.vertex_count >= 8u);

        e_mesh = sage_ecs_entity_create(world);
        sage_transform_identity(&tf);
        memset(&pb, 0, sizeof(pb));
        pb.shape = SAGE_PHYSICS_SHAPE_MESH;
        pb.flags = SAGE_PHYSICS_BODY_STATIC;
        pb.friction = 0.7f;
        CHECK(sage_ecs_transform_set(world, e_mesh, &tf) == SAGE_OK);
        CHECK(sage_ecs_physics_body_set(world, e_mesh, &pb) == SAGE_OK);
        CHECK(sage_phys_body_add_baked(phys, e_mesh, cv_mesh.blob_bytes, cv_mesh.blob_size) == SAGE_OK);

        e_hull = sage_ecs_entity_create(world);
        sage_transform_identity(&tf);
        tf.position_m[0] = 5.0f;
        memset(&pb, 0, sizeof(pb));
        pb.shape = SAGE_PHYSICS_SHAPE_BOX;
        pb.flags = SAGE_PHYSICS_BODY_STATIC;
        pb.friction = 0.7f;
        CHECK(sage_ecs_transform_set(world, e_hull, &tf) == SAGE_OK);
        CHECK(sage_ecs_physics_body_set(world, e_hull, &pb) == SAGE_OK);
        CHECK(sage_phys_body_add_baked(phys, e_hull, cv_hull.blob_bytes, cv_hull.blob_size) == SAGE_OK);

        CHECK(sage_phys_raycast(phys, from_a, to_a, &hit) == SAGE_OK && hit.entity == e_mesh);
        CHECK(sage_phys_raycast(phys, from_b, to_b, &hit) == SAGE_OK && hit.entity == e_hull);

        sage_phys_world_destroy(phys);
        sage_ecs_world_destroy(world);
    }

    printf("sage_asset_test: demo.sagepack [SAGEPAK2] verified (%zu bytes, nested subpack, "
           "%ux%u+%ux%u ASTC+BC7+mip-tail, SAGEMSH2 %u verts/%u meshlets, "
           "SAGEAUD1 QOA %u streams+O(1) seek, SAGEBIN1 '%s', 6 scene entities)\n",
           pack_size,
           (unsigned)tv_neko.width, (unsigned)tv_neko.height,
           (unsigned)tv_cheese.width, (unsigned)tv_cheese.height,
           (unsigned)mv.vertex_count, (unsigned)mv.meshlet_count,
           (unsigned)bv.stream_count, mode_name);

    sage_asset_manager_destroy(mgr);
    sage_vfs_destroy(mem_vfs);
    sage_free(NULL, pack_bytes);
    return 0;
}

static int test_baked_collider_roundtrip(void) {
    static const float floor_verts[12] = {
        -10.0f, 0.0f, -10.0f,
         10.0f, 0.0f, -10.0f,
         10.0f, 0.0f,  10.0f,
        -10.0f, 0.0f,  10.0f
    };
    static const uint32_t floor_idx[6] = { 0u, 2u, 1u, 0u, 3u, 2u };
    static const float hull_pts[24] = {
        -0.5f, -0.5f, -0.5f,  0.5f, -0.5f, -0.5f,  0.5f,  0.5f, -0.5f, -0.5f,  0.5f, -0.5f,
        -0.5f, -0.5f,  0.5f,  0.5f, -0.5f,  0.5f,  0.5f,  0.5f,  0.5f, -0.5f,  0.5f,  0.5f
    };
    uint8_t* mesh_blob = NULL;
    uint8_t* hull_blob = NULL;
    size_t mesh_sz = 0u, hull_sz = 0u;
    SageWorldConfig wcfg = { 16u, 1.0f / 60.0f, 8u };
    SagePhysicsConfig pcfg = { {0.0f, -9.81f, 0.0f}, 16u };
    SageWorld* world;
    SagePhysicsWorld* phys;
    SageEntity e_floor, e_box;
    SageTransform tf;
    SagePhysicsBody pb;
    SageRayHit hit;
    const SageTransform* after_tf;
    float ray_from[3] = { 0.0f, 3.0f, 0.0f }, ray_to[3] = { 0.0f, -3.0f, 0.0f };
    int step;

    if (strcmp(sage_phys_backend_name(), "jolt") != 0) return 0;

    CHECK(sage_phys_bake_triangle_mesh(floor_verts, 4u, floor_idx, 6u, &mesh_blob, &mesh_sz) == SAGE_OK);
    CHECK(mesh_blob != NULL && mesh_sz > sizeof(SagePhysBlobHeader));
    CHECK(sage_phys_bake_convex_hull(hull_pts, 8u, &hull_blob, &hull_sz) == SAGE_OK);
    CHECK(hull_blob != NULL && hull_sz > sizeof(SagePhysBlobHeader));

    world = sage_ecs_world_create(&wcfg);
    phys = sage_phys_world_create(&pcfg);
    CHECK(world && phys);
    CHECK(sage_phys_world_bind(phys, world) == SAGE_OK);

    /* Corrupt a payload byte and verify CRC32 fails closed. */
    e_floor = sage_ecs_entity_create(world);
    sage_transform_identity(&tf);
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_MESH;
    pb.flags = SAGE_PHYSICS_BODY_STATIC;
    pb.friction = 0.8f;
    CHECK(sage_ecs_transform_set(world, e_floor, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(world, e_floor, &pb) == SAGE_OK);
    mesh_blob[sizeof(SagePhysBlobHeader)] ^= 0xFFu;
    CHECK(sage_phys_body_add_baked(phys, e_floor, mesh_blob, mesh_sz) == SAGE_ERR_ARGUMENT);
    mesh_blob[sizeof(SagePhysBlobHeader)] ^= 0xFFu;
    CHECK(sage_phys_body_add_baked(phys, e_floor, mesh_blob, mesh_sz) == SAGE_OK);

    CHECK(sage_phys_raycast(phys, ray_from, ray_to, &hit) == SAGE_OK);
    CHECK(hit.entity == e_floor && fabsf(hit.point_m[1]) < 0.05f);

    /* Dynamic convex hull drops onto baked static floor mesh and rests cleanly. */
    e_box = sage_ecs_entity_create(world);
    sage_transform_identity(&tf);
    tf.position_m[1] = 2.0f;
    memset(&pb, 0, sizeof(pb));
    pb.shape = SAGE_PHYSICS_SHAPE_BOX;
    pb.mass_kg = 2.0f;
    pb.friction = 0.7f;
    pb.restitution = 0.05f;
    CHECK(sage_ecs_transform_set(world, e_box, &tf) == SAGE_OK);
    CHECK(sage_ecs_physics_body_set(world, e_box, &pb) == SAGE_OK);
    CHECK(sage_phys_body_add_baked(phys, e_box, hull_blob, hull_sz) == SAGE_OK);

    for (step = 0; step < 90; ++step) {
        CHECK(sage_ecs_advance(world, 1.0f / 60.0f) == SAGE_OK);
    }
    after_tf = sage_ecs_transform_get(world, e_box);
    CHECK(after_tf != NULL && after_tf->position_m[1] > 0.35f && after_tf->position_m[1] < 0.75f);

    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(world);
    sage_phys_blob_free(mesh_blob);
    sage_phys_blob_free(hull_blob);
    return 0;
}

int main(int argc, char** argv) {
    if (test_lz4_and_hashes() != 0) return 1;
    if (test_scene_roundtrip() != 0) return 1;
    if (test_in_memory_pack2_async_hot_reload_and_patch() != 0) return 1;
    if (test_baked_collider_roundtrip() != 0) return 1;
    if (argc >= 3) {
        if (test_demo_sagepack2(argv[1], argv[2]) != 0) return 1;
    }
    printf("sage_asset_test: all checks passed\n");
    return 0;
}
