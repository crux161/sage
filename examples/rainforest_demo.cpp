/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE Explorable Rainforest Demo (sage_rainforest_demo).
 *
 * Mounts the host-baked `rainforest.sagepack` (sage_rainforest_bake) exclusively
 * through SageVfs and explores the deterministic eshi rainforest as a permanent
 * streamed world:
 *   - sage_stream async cell streaming (baked-data provider seam) with nested
 *     cell sub-packs, LRU eviction and SAGETEX1 mip-bias budgeting
 *   - 65x65 baked heightfield Jolt/Bullet colliders per streamed cell
 *   - M6 kinematic character walking + toggleable free-fly camera
 *   - M5 volumetric sky driven by the baked timecycle (fixed kSunDir, 900 m
 *     cloud layer, chromatic exponential fog) with clear/rain weather toggle
 *   - Hybrid canopy: near-field GPU-instanced tree variants (3 draw groups
 *     per cell, baked terrain-blended normals + vertex AO, wrap/backlit
 *     foliage) crossfading into a far-field raymarch of the streamed per-cell
 *     SAGESDF1 bricks (M20 depth-composite pattern) with soft sun shadows
 *
 * Controls:
 *   WASD / Arrows : walk (Shift run, Space jump) / fly (Space/Ctrl up/down)
 *   Mouse         : look
 *   F             : toggle walk / free-fly
 *   R             : bookmark — original rainforest.cpp vantage (0,401.5,6)
 *   Q             : weather toggle (clear / rain)
 *   T             : ACES / AgX tonemap, G stats overlay, Esc quit
 *
 * CLI: --backend=vulkan|gl|ink|auto  --bench-seconds=N  --pack=<file>
 *      --pack-dir=<dir>  --no-vsync
 */
#include "sage/sage_asset.h"
#include "sage/sage_audio.h"
#include "sage/sage_build_info.h"
#include "sage/sage_platform.h"
#include "sage/sage_platform_sdl3.h"
#include "sage/sage_gpu.h"
#include "sage/sage_render3d.h"
#include "sage/sage_rt.h"
#include "sage/sage_sky.h"
#include "sage/sage_stream.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

constexpr int kHGrid = 65;

struct RFManifestCell {
    int cx, cz;
    uint32_t tree_count;
    float min_h, max_h, mid_h;
};

/* Runtime tree instance (mirrors the baked SAGEBIN1 TreeInstance row). */
struct RFTree {
    float x, z, y, w, h, tint, yaw;
    uint32_t variant;
};

struct RFCellRT {
    int cx = 0, cz = 0;
    SageAssetHandle h_hf = 0, h_inst = 0, h_splat = 0, h_terrain = 0, h_sdf = 0;
    SageEntity collider = SAGE_NULL_ENTITY;
    std::vector<float> heights; /* kHGrid*kHGrid absolute world Y */
    float min_h = 0, max_h = 0;
    uint32_t tree_count = 0;
    std::vector<RFTree> trees;
    /* Per-variant instanced draw group scratch (rebuilt each frame). */
    std::vector<SageTransform> xf[3];
    std::vector<SageMaterial3D> mt[3];
};

struct RFState {
    const char* pack_dir = ".";
    const char* pack_name = "rainforest.sagepack";
    int bench = 0;
    SageAssetManager* assets = nullptr;
    SageSky* sky = nullptr;
    SageRender3D* r3d = nullptr;
    SageStreamWorld* stream = nullptr;
    SagePlatform* platform = nullptr;
    SageWorld* world = nullptr;
    SagePhysicsWorld* phys = nullptr;
    SageAudioMixer* audio = nullptr;
    SageGpuDevice* ink_gpu = nullptr;
    uint8_t* ink_readback = nullptr;
    int32_t ink_w = 0, ink_h = 0;

    /* Manifest */
    float cell_size = 128.0f, region_origin = -512.0f, region_size = 1024.0f;
    int cells_per_axis = 8;
    std::vector<RFManifestCell> manifest;
    uint32_t total_trees = 0;

    /* Resident cell registry (demo-owned colliders + canopy meshes) */
    std::vector<RFCellRT> cells;

    /* Exploration */
    SageCharacterController* character = nullptr;
    int free_fly = 0;
    float fly_pos[3] = { 0, 401.5f, 6 };
    float look_yaw = 0, look_pitch = -0.02f;
    float bookmark_eye[3] = { 0, 401.5f, 6 };
    float bookmark_target[3] = { 0, 403.5f, -84 };
    float spawn[3] = { 0, 400, 6 };
    float prev_focus[3] = { 0, 400, 6 };

    /* Sky / audio */
    int weather_rain = 0;
    SageAudioStem wind_stem = 0, rain_stem = 0;
    SageAudioParameter storm_param = 0;
    SageAudioEvent thunder_event = 0;
    float* wind_pcm = nullptr;
    float* rain_pcm = nullptr;
    float* thunder_pcm = nullptr;

    SageTexture3D palette_tex = 0;
    SageMesh3D hlod_mesh = 0;
    SageMesh3D horizon_mesh = 0;
    SageMesh3D horizon_canopy = 0;
    SageTonemapMode tonemap = SAGE_TONEMAP_ACES;
    uint64_t frames_rendered = 0;
    float sim_time = 0;
    uint64_t cells_loaded = 0, cells_evicted = 0;
    const char* screenshot_path = nullptr; /* offscreen readback -> PPM, then quit */
    int offscreen = 0;
    int walk_shot = 0; /* screenshot from the walking spawn instead of bookmark */
    SageMesh3D variant_mesh[3] = { 0, 0, 0 };
    int backend_ink = 0;
    float stylized = 0.0f;
    struct SdfPass* sdf = nullptr;
};

/* ---- Far-field SAGESDF1 march pass (M20 depth-composite pattern) ---------- */
constexpr int kSdfSlots = 25;         /* 5x5 resident window */
constexpr int kSdfDim = 32;           /* brick resolution per cell */
constexpr int kAtlasW = 5 * kSdfDim;  /* 160 */
constexpr int kAtlasH = 5 * kSdfDim * kSdfDim; /* 5120 */
constexpr float kFadeStart = 130.0f;
constexpr float kFadeEnd = 170.0f;

struct SdfMarchPush {
    float cam_pos[4], fwd[4], right[4], up[4], sun[4], sun_col[4];
};
struct SdfCompPush {
    float fade[4], res[4];
};
struct SdfBandsUbo {
    float bands[kSdfSlots][4];
    float fog_ext[4], fog_col[4], atlas[4], res[4];
};

struct SdfPass {
    SageGpuShader sh_vs = 0, sh_march = 0, sh_comp = 0;
    SageGpuRenderPass rp_march = 0, rp_comp = 0;
    SageGpuPipeline pipe_march = 0, pipe_comp = 0;
    SageGpuTexture atlas = 0, march = 0;
    SageGpuSampler samp = 0;
    SageGpuBuffer ubo = 0;
    int32_t march_w = 0, march_h = 0;
    int focus_x = INT32_MIN, focus_z = INT32_MIN;
    int slot_cx[kSdfSlots], slot_cz[kSdfSlots];
    std::vector<uint16_t> atlas_cpu;
    SdfBandsUbo ubo_cpu;
    int ready = 0;
};

uint16_t float_to_half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4u);
    const uint32_t sign = (x >> 16u) & 0x8000u;
    int32_t exp = (int32_t)((x >> 23u) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return (uint16_t)sign;
    if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    return (uint16_t)(sign | (uint32_t)(exp << 10u) | (mant >> 13u));
}

void sdf_pass_destroy(RFState* st, SageGpuDevice* gpu) {
    SdfPass* p = st->sdf;
    if (!p) return;
    if (gpu) {
        sage_gpu_texture_destroy(gpu, p->atlas);
        sage_gpu_texture_destroy(gpu, p->march);
        sage_gpu_sampler_destroy(gpu, p->samp);
        sage_gpu_buffer_destroy(gpu, p->ubo);
        sage_gpu_pipeline_destroy(gpu, p->pipe_march);
        sage_gpu_pipeline_destroy(gpu, p->pipe_comp);
        sage_gpu_render_pass_destroy(gpu, p->rp_march);
        sage_gpu_render_pass_destroy(gpu, p->rp_comp);
        sage_gpu_shader_destroy(gpu, p->sh_vs);
        sage_gpu_shader_destroy(gpu, p->sh_march);
        sage_gpu_shader_destroy(gpu, p->sh_comp);
    }
    st->sdf = nullptr;
    delete p;
}

bool sdf_pass_create(RFState* st, SageGpuDevice* gpu) {
    SdfPass* p = new SdfPass();
    st->sdf = p;
    std::memset(&p->ubo_cpu, 0, sizeof(p->ubo_cpu));
    for (int i = 0; i < kSdfSlots; ++i) { p->slot_cx[i] = INT32_MIN; p->slot_cz[i] = INT32_MIN; }
    p->atlas_cpu.resize((size_t)kAtlasW * kAtlasH * 4u, 0);

    SageAssetHandle h = 0;
    SageShaderAssetView vv = {}, mv = {}, cv = {};
    SageGpuShaderDesc d;
    if (sage_asset_load(st->assets, "shaders/rainforest_fs.vert", SAGE_ASSET_SHADER, &h) != SAGE_OK ||
        sage_asset_get_shader(st->assets, h, &vv) != SAGE_OK ||
        sage_asset_fill_gpu_shader_desc(&vv, nullptr, nullptr, &d) != SAGE_OK ||
        sage_gpu_shader_create(gpu, &d, &p->sh_vs) != SAGE_OK) return false;
    h = 0;
    if (sage_asset_load(st->assets, "shaders/rainforest_sdf.frag", SAGE_ASSET_SHADER, &h) != SAGE_OK ||
        sage_asset_get_shader(st->assets, h, &mv) != SAGE_OK ||
        sage_asset_fill_gpu_shader_desc(&mv, nullptr, nullptr, &d) != SAGE_OK ||
        sage_gpu_shader_create(gpu, &d, &p->sh_march) != SAGE_OK) return false;
    h = 0;
    if (sage_asset_load(st->assets, "shaders/rainforest_sdf_comp.frag", SAGE_ASSET_SHADER, &h) != SAGE_OK ||
        sage_asset_get_shader(st->assets, h, &cv) != SAGE_OK ||
        sage_asset_fill_gpu_shader_desc(&cv, nullptr, nullptr, &d) != SAGE_OK ||
        sage_gpu_shader_create(gpu, &d, &p->sh_comp) != SAGE_OK) return false;

    SageGpuRenderPassDesc rp;
    std::memset(&rp, 0, sizeof(rp));
    rp.color_attachment_count = 1u;
    rp.color_attachments[0].format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    rp.color_attachments[0].load_op = SAGE_GPU_LOAD_OP_DONT_CARE;
    rp.color_attachments[0].store_op = SAGE_GPU_STORE_OP_STORE;
    if (sage_gpu_render_pass_create(gpu, &rp, &p->rp_march) != SAGE_OK ||
        sage_gpu_render_pass_create(gpu, &rp, &p->rp_comp) != SAGE_OK) return false;

    SageGpuGraphicsPipelineDesc pd;
    std::memset(&pd, 0, sizeof(pd));
    pd.vertex_shader = p->sh_vs;
    pd.fragment_shader = p->sh_march;
    pd.render_pass = p->rp_march;
    pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
    pd.cull_mode = SAGE_GPU_CULL_NONE;
    pd.depth_test = 0; pd.depth_write = 0; pd.blend_enable = 0;
    pd.uniform_buffer_count = 1;
    pd.sampled_texture_count = 2;
    pd.push_constant_size = sizeof(SdfMarchPush);
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &p->pipe_march) != SAGE_OK) return false;
    std::memset(&pd, 0, sizeof(pd));
    pd.vertex_shader = p->sh_vs;
    pd.fragment_shader = p->sh_comp;
    pd.render_pass = p->rp_comp;
    pd.topology = SAGE_GPU_TOPOLOGY_TRIANGLE_LIST;
    pd.cull_mode = SAGE_GPU_CULL_NONE;
    pd.depth_test = 0; pd.depth_write = 0; pd.blend_enable = 0;
    pd.sampled_texture_count = 3;
    pd.push_constant_size = sizeof(SdfCompPush);
    if (sage_gpu_graphics_pipeline_create(gpu, &pd, &p->pipe_comp) != SAGE_OK) return false;

    SageGpuSamplerDesc sd;
    std::memset(&sd, 0, sizeof(sd));
    sd.min_filter = sd.mag_filter = sd.mip_filter = SAGE_GPU_FILTER_LINEAR;
    sd.address_u = sd.address_v = sd.address_w = SAGE_GPU_ADDRESS_CLAMP_TO_EDGE;
    if (sage_gpu_sampler_create(gpu, &sd, &p->samp) != SAGE_OK) return false;

    SageGpuBufferDesc bd;
    std::memset(&bd, 0, sizeof(bd));
    bd.size_bytes = sizeof(SdfBandsUbo);
    bd.usage = SAGE_GPU_BUFFER_UNIFORM;
    bd.memory = SAGE_GPU_MEMORY_HOST_VISIBLE;
    if (sage_gpu_buffer_create(gpu, &bd, &p->ubo) != SAGE_OK) return false;

    SageGpuTextureDesc td;
    std::memset(&td, 0, sizeof(td));
    td.width = kAtlasW; td.height = kAtlasH;
    td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
    td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_TRANSFER_DST;
    if (sage_gpu_texture_create(gpu, &td, &p->atlas) != SAGE_OK) return false;
    if (sage_gpu_texture_upload(gpu, p->atlas, p->atlas_cpu.data(),
                                p->atlas_cpu.size() * sizeof(uint16_t)) != SAGE_OK) return false;
    p->ready = 1;
    return true;
}

/* Rebuild the 5x5 brick atlas whenever the resident window changes. */
void sdf_rebuild(RFState* st, SageGpuDevice* gpu) {
    SdfPass* p = st->sdf;
    SageStreamStats ss;
    sage_stream_get_stats(st->stream, &ss);
    const int fx = ss.focus_cell_x, fz = ss.focus_cell_z;
    bool dirty = (fx != p->focus_x || fz != p->focus_z);
    int ncx[kSdfSlots], ncz[kSdfSlots];
    for (int s = 0; s < kSdfSlots; ++s) {
        ncx[s] = fx - 2 + (s % 5);
        ncz[s] = fz - 2 + (s / 5);
        if (ncx[s] != p->slot_cx[s] || ncz[s] != p->slot_cz[s]) dirty = true;
    }
    if (!dirty) return;
    p->focus_x = fx; p->focus_z = fz;
    std::memset(p->atlas_cpu.data(), 0, p->atlas_cpu.size() * sizeof(uint16_t));
    for (int s = 0; s < kSdfSlots; ++s) {
        p->slot_cx[s] = ncx[s]; p->slot_cz[s] = ncz[s];
        p->ubo_cpu.bands[s][0] = 0; p->ubo_cpu.bands[s][1] = 1;
        p->ubo_cpu.bands[s][2] = 0; p->ubo_cpu.bands[s][3] = 0;
        const SageWorldCell* c = sage_stream_find_cell(st->stream, ncx[s], ncz[s]);
        if (!c || !c->has_sdf || !c->sdf.distances) continue;
        const SageRtSdfHeader& hd = c->sdf.header;
        if (hd.dim_x != kSdfDim || hd.dim_y != kSdfDim || hd.dim_z != kSdfDim) continue;
        p->ubo_cpu.bands[s][0] = hd.aabb_min[1];
        p->ubo_cpu.bands[s][1] = hd.aabb_max[1];
        p->ubo_cpu.bands[s][3] = 1;
        const int tilex = (s % 5) * kSdfDim;
        const int tiley = (s / 5) * kSdfDim * kSdfDim;
        for (int z = 0; z < kSdfDim; ++z) {
            for (int y = 0; y < kSdfDim; ++y) {
                for (int x = 0; x < kSdfDim; ++x) {
                    const float d = c->sdf.distances[((size_t)z * kSdfDim + y) * kSdfDim + x];
                    uint16_t* px = &p->atlas_cpu[((size_t)(tiley + z * kSdfDim + y) * kAtlasW +
                                                 tilex + x) * 4u];
                    px[0] = float_to_half(d);
                }
            }
        }
    }
    (void)sage_gpu_texture_upload(gpu, p->atlas, p->atlas_cpu.data(),
                                  p->atlas_cpu.size() * sizeof(uint16_t));
    (void)sage_gpu_buffer_upload(gpu, p->ubo, 0u, &p->ubo_cpu, sizeof(p->ubo_cpu));
}

extern "C" SageResult rf_sdf_volumetric(SageGpuDevice* gpu,
                                       SageGpuTexture scene_color,
                                       SageGpuTexture scene_depth,
                                       SageGpuTexture out_color,
                                       const SageR3DVolumetricView* view,
                                       void* ud) {
    RFState* st = static_cast<RFState*>(ud);
    SdfPass* p = st ? st->sdf : nullptr;
    if (!p || !p->ready || !view) return SAGE_ERR_UNSUPPORTED;
    sdf_rebuild(st, gpu);

    const int32_t mw = view->width / 2 > 0 ? view->width / 2 : 1;
    const int32_t mh = view->height / 2 > 0 ? view->height / 2 : 1;
    if (mw != p->march_w || mh != p->march_h) {
        if (p->march) sage_gpu_texture_destroy(gpu, p->march);
        SageGpuTextureDesc td;
        std::memset(&td, 0, sizeof(td));
        td.width = mw; td.height = mh;
        td.format = SAGE_GPU_FORMAT_RGBA16_FLOAT;
        td.usage = SAGE_GPU_TEXTURE_SAMPLED | SAGE_GPU_TEXTURE_COLOR_ATTACHMENT;
        if (sage_gpu_texture_create(gpu, &td, &p->march) != SAGE_OK) return SAGE_ERR_RENDER;
        p->march_w = mw; p->march_h = mh;
    }

    p->ubo_cpu.fog_ext[0] = 0.00025f * 0.693147f;
    p->ubo_cpu.fog_ext[1] = 0.000375f * 0.693147f;
    p->ubo_cpu.fog_ext[2] = 0.001f * 0.693147f;
    p->ubo_cpu.fog_col[0] = 0.55f; p->ubo_cpu.fog_col[1] = 0.55f; p->ubo_cpu.fog_col[2] = 0.58f;
    p->ubo_cpu.atlas[0] = (float)p->focus_x; p->ubo_cpu.atlas[1] = (float)p->focus_z;
    p->ubo_cpu.atlas[2] = st->cell_size; p->ubo_cpu.atlas[3] = (float)kAtlasW;
    p->ubo_cpu.res[0] = (float)mw; p->ubo_cpu.res[1] = (float)mh;
    p->ubo_cpu.res[2] = view->near_plane; p->ubo_cpu.res[3] = view->far_plane;
    (void)sage_gpu_buffer_upload(gpu, p->ubo, 0u, &p->ubo_cpu, sizeof(p->ubo_cpu));

    SdfMarchPush mp;
    std::memset(&mp, 0, sizeof(mp));
    std::memcpy(mp.cam_pos, view->camera_position, sizeof(float) * 3u);
    mp.cam_pos[3] = kFadeStart - 10.0f;
    std::memcpy(mp.fwd, view->camera_forward, sizeof(float) * 3u);
    mp.fwd[3] = 2000.0f;
    std::memcpy(mp.right, view->camera_right, sizeof(float) * 3u);
    mp.right[3] = view->aspect;
    std::memcpy(mp.up, view->camera_up, sizeof(float) * 3u);
    mp.up[3] = view->fov_y_radians;
    std::memcpy(mp.sun, view->sun_direction, sizeof(float) * 3u);
    mp.sun[3] = view->sun_intensity;
    std::memcpy(mp.sun_col, view->sun_color, sizeof(float) * 3u);
    mp.sun_col[3] = 0.5f;

    SageGpuRenderPassBegin rpb;
    std::memset(&rpb, 0, sizeof(rpb));
    rpb.render_pass = p->rp_march;
    rpb.color_texture_count = 1u;
    rpb.color_textures[0] = p->march;
    rpb.width = mw; rpb.height = mh;
    if (sage_gpu_cmd_begin_render_pass(gpu, &rpb) != SAGE_OK ||
        sage_gpu_cmd_bind_pipeline(gpu, p->pipe_march) != SAGE_OK ||
        sage_gpu_cmd_bind_uniform_buffer(gpu, 0u, p->ubo) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(gpu, 0u, p->atlas, p->samp) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(gpu, 1u, scene_depth, p->samp) != SAGE_OK ||
        sage_gpu_cmd_push_constants(gpu, &mp, sizeof(mp)) != SAGE_OK ||
        sage_gpu_cmd_draw(gpu, 3u, 1u, 0u, 0u) != SAGE_OK) {
        (void)sage_gpu_cmd_end_render_pass(gpu);
        return SAGE_ERR_RENDER;
    }
    (void)sage_gpu_cmd_end_render_pass(gpu);

    SdfCompPush cp;
    std::memset(&cp, 0, sizeof(cp));
    cp.fade[0] = kFadeStart; cp.fade[1] = kFadeEnd;
    cp.fade[2] = view->near_plane; cp.fade[3] = view->far_plane;
    cp.res[0] = (float)view->width; cp.res[1] = (float)view->height;
    std::memset(&rpb, 0, sizeof(rpb));
    rpb.render_pass = p->rp_comp;
    rpb.color_texture_count = 1u;
    rpb.color_textures[0] = out_color;
    rpb.width = view->width; rpb.height = view->height;
    if (sage_gpu_cmd_begin_render_pass(gpu, &rpb) != SAGE_OK ||
        sage_gpu_cmd_bind_pipeline(gpu, p->pipe_comp) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(gpu, 0u, scene_color, p->samp) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(gpu, 1u, scene_depth, p->samp) != SAGE_OK ||
        sage_gpu_cmd_bind_texture(gpu, 2u, p->march, p->samp) != SAGE_OK ||
        sage_gpu_cmd_push_constants(gpu, &cp, sizeof(cp)) != SAGE_OK ||
        sage_gpu_cmd_draw(gpu, 3u, 1u, 0u, 0u) != SAGE_OK) {
        (void)sage_gpu_cmd_end_render_pass(gpu);
        return SAGE_ERR_RENDER;
    }
    (void)sage_gpu_cmd_end_render_pass(gpu);
    return SAGE_OK;
}

const RFManifestCell* find_manifest(const RFState* st, int cx, int cz) {
    for (const RFManifestCell& m : st->manifest) {
        if (m.cx == cx && m.cz == cz) return &m;
    }
    return nullptr;
}

RFCellRT* find_rt(RFState* st, int cx, int cz) {
    for (RFCellRT& c : st->cells) {
        if (c.cx == cx && c.cz == cz) return &c;
    }
    return nullptr;
}

/* Bilinear ground height from a resident cell's baked 65x65 grid. */
float sample_ground(const RFState* st, float x, float z) {
    const int cx = (int)std::floor(x / st->cell_size);
    const int cz = (int)std::floor(z / st->cell_size);
    for (const RFCellRT& c : st->cells) {
        if (c.cx != cx || c.cz != cz || c.heights.empty()) continue;
        const float ox = (float)cx * st->cell_size, oz = (float)cz * st->cell_size;
        const float step = st->cell_size / (float)(kHGrid - 1);
        float fx = (x - ox) / step, fz = (z - oz) / step;
        if (fx < 0) fx = 0; if (fx > kHGrid - 1.0f) fx = kHGrid - 1.0f;
        if (fz < 0) fz = 0; if (fz > kHGrid - 1.0f) fz = kHGrid - 1.0f;
        const int i0 = (int)fx, j0 = (int)fz;
        const int i1 = i0 + 1 < kHGrid ? i0 + 1 : i0;
        const int j1 = j0 + 1 < kHGrid ? j0 + 1 : j0;
        const float tx = fx - (float)i0, tz = fz - (float)j0;
        const float h00 = c.heights[(size_t)j0 * kHGrid + i0];
        const float h10 = c.heights[(size_t)j0 * kHGrid + i1];
        const float h01 = c.heights[(size_t)j1 * kHGrid + i0];
        const float h11 = c.heights[(size_t)j1 * kHGrid + i1];
        return (h00 * (1 - tx) + h10 * tx) * (1 - tz) + (h01 * (1 - tx) + h11 * tx) * tz;
    }
    const RFManifestCell* m = find_manifest(st, cx, cz);
    return m ? m->mid_h : 400.0f;
}

void clamp_to_region(RFState* st, float p[3]) {
    const float lo = st->region_origin + 4.0f;
    const float hi = st->region_origin + st->region_size - 4.0f;
    if (p[0] < lo) p[0] = lo; if (p[0] > hi) p[0] = hi;
    if (p[2] < lo) p[2] = lo; if (p[2] > hi) p[2] = hi;
}

/* ---- Baked-data cell provider (main thread, at cell commit) --------------- */
int32_t rf_cell_provider(SageStreamWorld* sw, SageWorldCell* cell, void* ud) {
    RFState* st = static_cast<RFState*>(ud);
    (void)sw;
    const int cx = cell->cell_x, cz = cell->cell_z;
    const RFManifestCell* mc = find_manifest(st, cx, cz);
    if (!mc) return 0; /* outside baked region: leave empty */

    char path[160];
    const float ox = (float)cx * st->cell_size, oz = (float)cz * st->cell_size;
    const float ccx = ox + st->cell_size * 0.5f, ccz = oz + st->cell_size * 0.5f;

    RFCellRT rt;
    rt.cx = cx; rt.cz = cz;
    rt.min_h = mc->min_h; rt.max_h = mc->max_h;
    rt.tree_count = mc->tree_count;

    /* 1. Heightfield (65x65 samples + analytical normals). */
    std::snprintf(path, sizeof(path), "cells/%d_%d/heightfield", cx, cz);
    SageSchemaView hf = {};
    if (sage_asset_load(st->assets, path, SAGE_ASSET_SCHEMA, &rt.h_hf) != SAGE_OK ||
        sage_asset_get_schema(st->assets, rt.h_hf, &hf) != SAGE_OK) return 0;
    uint32_t si = 0;
    if (sage_schema_find_struct(&hf, "HeightSample", &si) != SAGE_OK) return 0;
    const uint32_t n = hf.structs[si].instance_count;
    if (n != (uint32_t)(kHGrid * kHGrid)) return 0;
    rt.heights.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        float y = 0;
        (void)sage_schema_read_f32(&hf, si, i, "y", &y);
        rt.heights[i] = y;
    }

    /* 2. Stream terrain tile: 17x17 stride-4 subset (culling + fallback). */
    SageTerrainTile& tile = cell->terrain;
    tile.cell_x = cx; tile.cell_z = cz;
    tile.grid_size = SAGE_STREAM_TERRAIN_GRID;
    tile.cell_size_m = st->cell_size;
    tile.origin_x = ox; tile.origin_z = oz;
    tile.min_height_m = mc->min_h; tile.max_height_m = mc->max_h;
    for (uint32_t j = 0; j < SAGE_STREAM_TERRAIN_GRID; ++j) {
        for (uint32_t i = 0; i < SAGE_STREAM_TERRAIN_GRID; ++i) {
            const uint32_t src = (j * 4u) * kHGrid + (i * 4u);
            tile.heights[j * SAGE_STREAM_TERRAIN_GRID + i] = rt.heights[src];
            uint8_t* sp = &tile.splat_rgba[(j * SAGE_STREAM_TERRAIN_GRID + i) * 4u];
            sp[0] = 90u; sp[1] = 40u; sp[2] = 20u; sp[3] = 255u; /* moss/rock/dirt */
        }
    }

    /* 3. Baked 65x65 terrain render mesh (exact analytical normals). */
    std::snprintf(path, sizeof(path), "cells/%d_%d/terrain", cx, cz);
    SageMeshAssetView mv = {};
    if (sage_asset_load(st->assets, path, SAGE_ASSET_MESH, &rt.h_terrain) == SAGE_OK &&
        sage_asset_get_mesh(st->assets, rt.h_terrain, &mv) == SAGE_OK) {
        (void)sage_r3d_mesh_create_from_view(st->r3d, &mv, &tile.render_mesh);
    }

    /* 4. Splat/albedo SAGETEX1 (RGBA8 tail at current mip bias). */
    std::snprintf(path, sizeof(path), "cells/%d_%d/splat", cx, cz);
    SageTextureAssetView tv = {};
    if (sage_asset_load(st->assets, path, SAGE_ASSET_TEXTURE, &rt.h_splat) == SAGE_OK &&
        sage_asset_get_texture(st->assets, rt.h_splat, &tv) == SAGE_OK) {
        const uint8_t* px = nullptr;
        size_t px_size = 0;
        const uint32_t bias = sage_asset_get_texture_mip_bias(st->assets);
        const uint32_t mip = bias < tv.mip_count ? bias : 0u;
        if (sage_asset_texture_get_mip(&tv, mip, SAGE_GPU_FORMAT_RGBA8_UNORM, &px, &px_size) == SAGE_OK) {
            const uint32_t mw = (tv.width >> mip) ? (tv.width >> mip) : 1u;
            const uint32_t mh = (tv.height >> mip) ? (tv.height >> mip) : 1u;
            (void)sage_r3d_texture_create_rgba8(st->r3d, mw, mh, px, &tile.albedo_tex);
        }
    }
    tile.base_color[0] = 1.0f; tile.base_color[1] = 1.0f; tile.base_color[2] = 1.0f;

    /* 5. Instance table: near-field GPU-instanced trees (3 draw groups/cell). */
    std::snprintf(path, sizeof(path), "cells/%d_%d/instances", cx, cz);
    SageSchemaView iv = {};
    if (sage_asset_load(st->assets, path, SAGE_ASSET_SCHEMA, &rt.h_inst) == SAGE_OK &&
        sage_asset_get_schema(st->assets, rt.h_inst, &iv) == SAGE_OK) {
        uint32_t ti = 0;
        if (sage_schema_find_struct(&iv, "TreeInstance", &ti) == SAGE_OK) {
            const uint32_t n = iv.structs[ti].instance_count;
            rt.tree_count = n;
            rt.trees.resize(n);
            for (uint32_t i = 0; i < n; ++i) {
                RFTree& t = rt.trees[i];
                (void)sage_schema_read_f32(&iv, ti, i, "x", &t.x);
                (void)sage_schema_read_f32(&iv, ti, i, "z", &t.z);
                (void)sage_schema_read_f32(&iv, ti, i, "y", &t.y);
                (void)sage_schema_read_f32(&iv, ti, i, "width", &t.w);
                (void)sage_schema_read_f32(&iv, ti, i, "height", &t.h);
                (void)sage_schema_read_f32(&iv, ti, i, "tint", &t.tint);
                (void)sage_schema_read_f32(&iv, ti, i, "yaw", &t.yaw);
                (void)sage_schema_read_u32(&iv, ti, i, "variant", &t.variant);
                if (t.variant > 2u) t.variant = 2u;
            }
        }
    }

    /* 5b. Far-field SAGESDF1 brick: deserialize into the stream cell (the
     * stream owns/destroys it on eviction; the SDF march pass reads it). */
    std::snprintf(path, sizeof(path), "cells/%d_%d/sdf", cx, cz);
    const uint8_t* sblob = nullptr;
    size_t sblob_size = 0;
    if (sage_asset_load(st->assets, path, SAGE_ASSET_BLOB, &rt.h_sdf) == SAGE_OK &&
        sage_asset_get_blob(st->assets, rt.h_sdf, &sblob, &sblob_size) == SAGE_OK &&
        sblob_size > 4u) {
        uint32_t vs = 0;
        std::memcpy(&vs, sblob, 4u);
        if ((size_t)vs + 4u <= sblob_size) {
            SageRtSdfBrick brick;
            std::memset(&brick, 0, sizeof(brick));
            if (sage_rt_sdf_deserialize(sblob + 4u, vs, sblob + 4u + vs,
                                        sblob_size - 4u - vs, nullptr, &brick) == SAGE_OK) {
                cell->sdf = brick;
                cell->has_sdf = 1;
            }
        }
    }

    /* 6. No shared-mesh props; HLOD canopy proxy for the distant ring. */
    cell->prop_count = 0u;
    cell->hlod_center[0] = ccx;
    cell->hlod_center[1] = mc->mid_h + 2.0f;
    cell->hlod_center[2] = ccz;
    cell->hlod_scale[0] = st->cell_size * 0.98f;
    cell->hlod_scale[1] = 6.0f;
    cell->hlod_scale[2] = st->cell_size * 0.98f;
    cell->hlod_color[0] = 0.16f; cell->hlod_color[1] = 0.22f; cell->hlod_color[2] = 0.08f;

    /* 7. Full-resolution 65x65 static heightfield collider (demo-owned). */
    if (st->world && st->phys) {
        SageEntity e = sage_ecs_entity_create(st->world);
        if (e != SAGE_NULL_ENTITY) {
            SageTransform tf;
            sage_transform_identity(&tf);
            tf.position_m[0] = ccx; tf.position_m[1] = 0.0f; tf.position_m[2] = ccz;
            SagePhysicsBody pb;
            std::memset(&pb, 0, sizeof(pb));
            pb.shape = SAGE_PHYSICS_SHAPE_HEIGHTFIELD;
            pb.flags = SAGE_PHYSICS_BODY_STATIC;
            pb.collision_layer = SAGE_PHYS_LAYER_STATIC;
            pb.collision_mask = SAGE_PHYS_MASK_ALL;
            pb.friction = 0.88f;
            pb.material_tag = 10u;
            (void)sage_ecs_transform_set(st->world, e, &tf);
            (void)sage_ecs_physics_body_set(st->world, e, &pb);
            if (sage_phys_body_add_heightfield(st->phys, e, rt.heights.data(), kHGrid,
                                               st->cell_size / (float)(kHGrid - 1), 1.0f) == SAGE_OK) {
                rt.collider = e;
            } else {
                (void)sage_ecs_entity_destroy(st->world, e);
            }
        }
    }

    /* Budget accounting: real loaded payload sizes + a conservative canopy
     * reservation (worst-case LOD0, loaded on demand by update_canopy). */
    uint64_t ram = sizeof(SageWorldCell) + (uint64_t)rt.heights.size() * sizeof(float);
    uint64_t vram = (uint64_t)mv.vertex_count * sizeof(SageMeshVertex) +
                    (uint64_t)mv.index_count * sizeof(uint32_t);
    const char* paths[4] = { nullptr, nullptr, nullptr, nullptr };
    char p0[160], p1[160], p2[160], p3[160];
    std::snprintf(p0, sizeof(p0), "cells/%d_%d/heightfield", cx, cz);
    std::snprintf(p1, sizeof(p1), "cells/%d_%d/instances", cx, cz);
    std::snprintf(p2, sizeof(p2), "cells/%d_%d/splat", cx, cz);
    std::snprintf(p3, sizeof(p3), "cells/%d_%d/terrain", cx, cz);
    paths[0] = p0; paths[1] = p1; paths[2] = p2; paths[3] = p3;
    for (const char* p : paths) {
        SageAssetPackEntryInfo ei;
        if (sage_asset_entry_info(st->assets, p, &ei) == SAGE_OK) {
            ram += ei.virt_size + ei.phys_size;
        }
    }
    ram += 1258291u;   /* ~1.2 MiB canopy LOD0 payload reservation */
    vram += 1572864u;  /* ~1.5 MiB decoded canopy vertex/index reservation */
    cell->ram_bytes = ram;
    cell->vram_bytes = vram;

    st->cells.push_back(std::move(rt));
    st->cells_loaded++;
    return 1;
}

/* HLOD ring height for baked cells; NAN omits cells outside the region. */
float rf_hlod_height(int32_t cx, int32_t cz, void* ud) {
    const RFState* st = static_cast<const RFState*>(ud);
    const int c0 = (int)std::round(st->region_origin / st->cell_size);
    const int c1 = c0 + st->cells_per_axis - 1;
    if (cx < c0 || cx > c1 || cz < c0 || cz > c1) return std::nanf("");
    const RFManifestCell* m = find_manifest(st, cx, cz);
    return m ? m->mid_h : std::nanf("");
}

/* ---- Resident-cell teardown & canopy LOD management ----------------------- */
void teardown_cell(RFState* st, RFCellRT& c) {
    if (c.collider != SAGE_NULL_ENTITY && st->phys && st->world) {
        (void)sage_phys_body_remove(st->phys, c.collider);
        (void)sage_ecs_entity_destroy(st->world, c.collider);
    }
    if (st->assets) {
        if (c.h_sdf) sage_asset_release(st->assets, c.h_sdf);
        if (c.h_hf) sage_asset_release(st->assets, c.h_hf);
        if (c.h_inst) sage_asset_release(st->assets, c.h_inst);
        if (c.h_splat) sage_asset_release(st->assets, c.h_splat);
        if (c.h_terrain) sage_asset_release(st->assets, c.h_terrain);
    }
    st->cells_evicted++;
}

void sync_resident_cells(RFState* st) {
    for (size_t i = 0; i < st->cells.size();) {
        RFCellRT& c = st->cells[i];
        if (!sage_stream_find_cell(st->stream, c.cx, c.cz)) {
            teardown_cell(st, c);
            st->cells.erase(st->cells.begin() + (ptrdiff_t)i);
        } else {
            ++i;
        }
    }
}

/* ---- Camera & scene submission -------------------------------------------- */
void look_dir(const RFState* st, float out[3]) {
    const float cp = std::cos(st->look_pitch);
    out[0] = -std::sin(st->look_yaw) * cp;
    out[1] = std::sin(st->look_pitch);
    out[2] = -std::cos(st->look_yaw) * cp;
}

void camera_pos(const RFState* st, float out[3]) {
    if (st->free_fly || !st->character) {
        out[0] = st->fly_pos[0]; out[1] = st->fly_pos[1]; out[2] = st->fly_pos[2];
        return;
    }
    const SageCharacterState* cs = sage_char_state(st->character);
    out[0] = cs->position_m[0];
    out[1] = cs->position_m[1] + 0.75f;
    out[2] = cs->position_m[2];
}

void submit_scene(RFState* st) {
    SageCamera3D cam = sage_r3d_camera_default();
    camera_pos(st, cam.position);
    float dir[3];
    look_dir(st, dir);
    cam.target[0] = cam.position[0] + dir[0];
    cam.target[1] = cam.position[1] + dir[1];
    cam.target[2] = cam.position[2] + dir[2];
    cam.fov_y_degrees = 60.0f;
    cam.far_plane = 1600.0f;

    SageSunLight3D sun;
    sage_r3d_sun_from_sky(st->sky, &sun);
    sun.shadow_extent = 64.0f;
    SagePostConfig3D post = sage_r3d_post_default();
    post.tonemap = st->tonemap;
    post.exposure = 1.2f;
    post.stylized_grade = st->stylized;
    sage_r3d_begin_scene(st->r3d, &cam, &sun, &post);

    SageStreamCuller culler;
    sage_culler_begin(&culler, &cam, 16.0f / 9.0f);
    SageMesh3D props[3] = { 0, 0, 0 };
    sage_stream_submit_render3d(st->stream, st->r3d, props, st->hlod_mesh, &culler, nullptr);

    /* Near field: 3 instanced draw groups per cell (one per tree variant),
     * distance-gated into the SDF crossfade band (M9 prop-budget friendly). */
    SageMaterial3D mat = sage_r3d_material_default();
    mat.albedo_tex = st->palette_tex;
    mat.base_color[0] = 1.0f; mat.base_color[1] = 1.0f; mat.base_color[2] = 1.0f;
    mat.roughness = 0.72f;
    const float fade_end = 170.0f;
    for (RFCellRT& c : st->cells) {
        for (int v = 0; v < 3; ++v) { c.xf[v].clear(); c.mt[v].clear(); }
        for (const RFTree& t : c.trees) {
            const float dx = t.x - cam.position[0], dz = t.z - cam.position[2];
            if (dx * dx + dz * dz > fade_end * fade_end) continue;
            SageTransform tf;
            sage_transform_identity(&tf);
            tf.position_m[0] = t.x; tf.position_m[1] = t.y; tf.position_m[2] = t.z;
            tf.scale[0] = t.w; tf.scale[1] = t.h; tf.scale[2] = t.w;
            tf.rotation_xyzw[1] = std::sin(t.yaw * 0.5f);
            tf.rotation_xyzw[3] = std::cos(t.yaw * 0.5f);
            c.xf[t.variant].push_back(tf);
            c.mt[t.variant].push_back(mat);
        }
        for (int v = 0; v < 3; ++v) {
            if (c.xf[v].empty() || !st->variant_mesh[v]) continue;
            (void)sage_r3d_submit_mesh_instanced(st->r3d, st->variant_mesh[v],
                                                 c.xf[v].data(), c.mt[v].data(),
                                                 (uint32_t)c.xf[v].size(), 1);
        }
    }

    /* CPU Ink fallback far field: baked horizon meshes (GPU backends march
     * the streamed SAGESDF1 bricks in the volumetric composite instead). */
    if (st->backend_ink) {
        if (st->horizon_mesh) {
            SageTransform tf;
            sage_transform_identity(&tf);
            tf.position_m[0] = st->region_origin + st->region_size * 0.5f;
            tf.position_m[1] = -0.3f;
            tf.position_m[2] = st->region_origin + st->region_size * 0.5f;
            SageMaterial3D hm = sage_r3d_material_default();
            hm.base_color[0] = 0.13f; hm.base_color[1] = 0.17f; hm.base_color[2] = 0.08f;
            hm.roughness = 0.9f;
            (void)sage_r3d_submit_mesh(st->r3d, st->horizon_mesh, &tf, &hm, 0);
        }
        if (st->horizon_canopy) {
            SageTransform tf;
            sage_transform_identity(&tf);
            tf.position_m[0] = st->region_origin + st->region_size * 0.5f;
            tf.position_m[1] = 0.0f;
            tf.position_m[2] = st->region_origin + st->region_size * 0.5f;
            (void)sage_r3d_submit_mesh(st->r3d, st->horizon_canopy, &tf, &mat, 0);
        }
    }
}

void write_screenshot(RFState* st, SageApp* app) {
    FILE* f = std::fopen(st->screenshot_path, "wb");
    if (f) {
        std::fprintf(f, "P6\n%d %d\n255\n", st->ink_w, st->ink_h);
        std::vector<uint8_t> row((size_t)st->ink_w * 3u);
        for (int y = 0; y < st->ink_h; ++y) {
            for (int x = 0; x < st->ink_w; ++x) {
                const uint8_t* px = &st->ink_readback[((size_t)y * st->ink_w + x) * 4u];
                row[(size_t)x * 3u + 0u] = px[0];
                row[(size_t)x * 3u + 1u] = px[1];
                row[(size_t)x * 3u + 2u] = px[2];
            }
            std::fwrite(row.data(), 1, row.size(), f);
        }
        std::fclose(f);
        std::printf("screenshot: %s\n", st->screenshot_path);
    }
    sage_app_request_quit(app);
}

extern "C" SageResult rf_gpu_render(SageApp* app, SageGpuDevice*,
                                    int32_t w, int32_t h, float, void* ud) {
    RFState* st = static_cast<RFState*>(ud);
    if (!st || !st->r3d) return SAGE_ERR_RENDER;
    (void)sage_r3d_resize(st->r3d, w, h);
    submit_scene(st);
    const SageResult r = sage_r3d_render(st->r3d);
    if (r == SAGE_OK) {
        sage_r3d_update_residency(st->r3d, st->assets);
        st->frames_rendered++;
        if (st->offscreen && st->ink_readback &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK &&
            st->screenshot_path && st->frames_rendered == 120u) {
            write_screenshot(st, app);
        }
    }
    return r;
}

extern "C" void rf_ink_blit(float out_rgba[4], float fx, float fy,
                            float rx, float ry, float, const SageRenderScene*, const void* ud) {
    const RFState* st = static_cast<const RFState*>(ud);
    if (!st || !st->ink_readback || st->ink_w <= 0 || st->ink_h <= 0) {
        out_rgba[0] = 0.4f; out_rgba[1] = 0.55f; out_rgba[2] = 0.5f; out_rgba[3] = 1.0f;
        return;
    }
    int sx = (int)((fx / (rx > 0.0f ? rx : 1.0f)) * (float)st->ink_w);
    int sy = (int)((1.0f - (fy / (ry > 0.0f ? ry : 1.0f))) * (float)st->ink_h);
    if (sx < 0) sx = 0; else if (sx >= st->ink_w) sx = st->ink_w - 1;
    if (sy < 0) sy = 0; else if (sy >= st->ink_h) sy = st->ink_h - 1;
    const uint8_t* px = &st->ink_readback[((size_t)sy * (size_t)st->ink_w + (size_t)sx) * 4u];
    out_rgba[0] = px[0] * (1.0f / 255.0f); out_rgba[1] = px[1] * (1.0f / 255.0f);
    out_rgba[2] = px[2] * (1.0f / 255.0f); out_rgba[3] = 1.0f;
}

/* ---- Frame ---------------------------------------------------------------- */
extern "C" void rf_frame(SageApp* app, float dt, void* ud) {
    RFState* st = static_cast<RFState*>(ud);
    const SageInput* in = sage_app_input(app);
    st->sim_time += dt;

    if (in && !st->bench) {
        if (sage_input_key_pressed(in, SAGE_KEY_F)) {
            st->free_fly = !st->free_fly;
            if (st->free_fly) {
                camera_pos(st, st->fly_pos);
            } else if (st->character) {
                float p[3] = { st->fly_pos[0], 0.0f, st->fly_pos[2] };
                clamp_to_region(st, p);
                p[1] = sample_ground(st, p[0], p[2]) + 1.0f;
                sage_char_set_position(st->character, p);
            }
        }
        if (sage_input_key_pressed(in, SAGE_KEY_R)) {
            st->free_fly = 1;
            st->fly_pos[0] = st->bookmark_eye[0];
            st->fly_pos[1] = st->bookmark_eye[1];
            st->fly_pos[2] = st->bookmark_eye[2];
            const float dx = st->bookmark_target[0] - st->bookmark_eye[0];
            const float dy = st->bookmark_target[1] - st->bookmark_eye[1];
            const float dz = st->bookmark_target[2] - st->bookmark_eye[2];
            const float hl = std::sqrt(dx * dx + dz * dz);
            st->look_yaw = std::atan2(-dx, -dz);
            st->look_pitch = std::atan2(dy, hl);
        }
        if (sage_input_key_pressed(in, SAGE_KEY_Q)) {
            st->weather_rain = !st->weather_rain;
            sage_sky_transition_to(st->sky, st->weather_rain ? SAGE_WEATHER_RAIN : SAGE_WEATHER_CLEAR, 3.0f);
        }
        if (sage_input_key_pressed(in, SAGE_KEY_T)) {
            st->tonemap = (st->tonemap == SAGE_TONEMAP_ACES) ? SAGE_TONEMAP_AGX : SAGE_TONEMAP_ACES;
        }
        if (sage_input_key_pressed(in, SAGE_KEY_G)) {
            st->stylized = st->stylized > 0.5f ? 0.0f : 1.0f;
        }

        const float sens = 0.0022f;
        st->look_yaw -= in->mouse_dx * sens;
        st->look_pitch -= in->mouse_dy * sens;
        if (st->look_pitch > 1.5f) st->look_pitch = 1.5f;
        if (st->look_pitch < -1.5f) st->look_pitch = -1.5f;
    }

    const float fwd = (in && (sage_input_key_down(in, SAGE_KEY_W) || sage_input_key_down(in, SAGE_KEY_UP))) ? 1.0f : 0.0f;
    const float back = (in && (sage_input_key_down(in, SAGE_KEY_S) || sage_input_key_down(in, SAGE_KEY_DOWN))) ? 1.0f : 0.0f;
    const float right = (in && (sage_input_key_down(in, SAGE_KEY_D) || sage_input_key_down(in, SAGE_KEY_RIGHT))) ? 1.0f : 0.0f;
    const float left = (in && (sage_input_key_down(in, SAGE_KEY_A) || sage_input_key_down(in, SAGE_KEY_LEFT))) ? 1.0f : 0.0f;
    const int run = in && sage_input_key_down(in, SAGE_KEY_LSHIFT);
    const int jump = in && sage_input_key_pressed(in, SAGE_KEY_SPACE);

    if (st->bench && !st->screenshot_path) {
        /* Deterministic free-fly traversal exercising load / evict / HLOD. */
        const float t = st->sim_time;
        const float ang = t * 0.12f;
        float p[3] = { 380.0f * std::sin(ang), 0.0f, 6.0f + 380.0f * std::sin(ang * 0.71f + 1.3f) };
        clamp_to_region(st, p);
        const int mcx = (int)std::floor(p[0] / st->cell_size);
        const int mcz = (int)std::floor(p[2] / st->cell_size);
        const RFManifestCell* m = find_manifest(st, mcx, mcz);
        p[1] = (m ? m->mid_h : 400.0f) + 25.0f;
        st->fly_pos[0] = p[0]; st->fly_pos[1] = p[1]; st->fly_pos[2] = p[2];
        const float vx = std::cos(ang), vz = 0.71f * std::cos(ang * 0.71f + 1.3f);
        st->look_yaw = std::atan2(-vx, -vz);
        st->look_pitch = -0.12f;
    } else if (st->free_fly || !st->character) {
        const float speed = run ? 30.0f : 12.0f;
        float dir[3];
        look_dir(st, dir);
        const float rx = std::cos(st->look_yaw), rz = -std::sin(st->look_yaw);
        const float up = (in && sage_input_key_down(in, SAGE_KEY_SPACE) ? 1.0f : 0.0f) -
                         (in && sage_input_key_down(in, SAGE_KEY_LCTRL) ? 1.0f : 0.0f);
        st->fly_pos[0] += (dir[0] * (fwd - back) + rx * (right - left)) * speed * dt;
        st->fly_pos[1] += (dir[1] * (fwd - back) + up) * speed * dt;
        st->fly_pos[2] += (dir[2] * (fwd - back) + rz * (right - left)) * speed * dt;
        clamp_to_region(st, st->fly_pos);
        const float g = sample_ground(st, st->fly_pos[0], st->fly_pos[2]);
        if (st->fly_pos[1] < g + 1.0f) st->fly_pos[1] = g + 1.0f;
    } else {
        const float speed = run ? 8.0f : 4.5f;
        const float sy = std::sin(st->look_yaw), cy = std::cos(st->look_yaw);
        /* horizontal forward = (-sin yaw, -cos yaw); right = (cos yaw, -sin yaw) */
        const float wish[2] = {
            (-sy * (fwd - back) + cy * (right - left)) * speed,
            (-cy * (fwd - back) - sy * (right - left)) * speed
        };
        sage_char_update(st->character, st->phys, wish, jump, dt);
        const SageCharacterState* cs = sage_char_state(st->character);
        float p[3] = { cs->position_m[0], cs->position_m[1], cs->position_m[2] };
        clamp_to_region(st, p);
        if (p[0] != cs->position_m[0] || p[2] != cs->position_m[2]) {
            sage_char_set_position(st->character, p);
        }
    }

    sage_sky_update(st->sky, dt);
    if (st->audio && st->platform && sage_platform_audio_lock(st->platform) == SAGE_OK) {
        sage_sky_apply_audio(st->sky, st->audio, st->wind_stem, st->rain_stem,
                             st->storm_param, st->thunder_event);
        sage_platform_audio_unlock(st->platform);
    }

    float focus[3];
    camera_pos(st, focus);
    float vel[3] = { 0, 0, 0 };
    if (dt > 1e-5f) {
        vel[0] = (focus[0] - st->prev_focus[0]) / dt;
        vel[1] = (focus[1] - st->prev_focus[1]) / dt;
        vel[2] = (focus[2] - st->prev_focus[2]) / dt;
    }
    st->prev_focus[0] = focus[0]; st->prev_focus[1] = focus[1]; st->prev_focus[2] = focus[2];
    sage_stream_update(st->stream, focus, vel, dt);
    sync_resident_cells(st);

    if (!sage_app_gpu(app) && st->r3d && st->ink_readback) {
        submit_scene(st);
        if (sage_r3d_render(st->r3d) == SAGE_OK &&
            sage_r3d_readback_rgba8(st->r3d, st->ink_readback, st->ink_w * 4) == SAGE_OK) {
            sage_r3d_update_residency(st->r3d, st->assets);
            st->frames_rendered++;
            if (st->screenshot_path && st->frames_rendered == 120u) {
                write_screenshot(st, app);
            }
        }
    }
}

/* ---- Init ------------------------------------------------------------------ */
bool load_manifest(RFState* st) {
    SageAssetHandle h = 0;
    SageSchemaView v = {};
    if (sage_asset_load(st->assets, "config/manifest", SAGE_ASSET_SCHEMA, &h) != SAGE_OK ||
        sage_asset_get_schema(st->assets, h, &v) != SAGE_OK) return false;
    uint32_t ri = 0;
    if (sage_schema_find_struct(&v, "RegionInfo", &ri) == SAGE_OK) {
        (void)sage_schema_read_f32(&v, ri, 0u, "size_m", &st->region_size);
        (void)sage_schema_read_f32(&v, ri, 0u, "cell_size_m", &st->cell_size);
        (void)sage_schema_read_f32(&v, ri, 0u, "origin_x", &st->region_origin);
        uint32_t cpa = 8u, tt = 0u;
        (void)sage_schema_read_u32(&v, ri, 0u, "cells_per_axis", &cpa);
        (void)sage_schema_read_u32(&v, ri, 0u, "total_trees", &tt);
        st->cells_per_axis = (int)cpa;
        st->total_trees = tt;
    }
    uint32_t ci = 0;
    if (sage_schema_find_struct(&v, "CellEntry", &ci) != SAGE_OK) return false;
    const uint32_t n = v.structs[ci].instance_count;
    for (uint32_t i = 0; i < n; ++i) {
        RFManifestCell m;
        int32_t cx = 0, cz = 0;
        uint32_t tc = 0;
        const uint8_t* fp = nullptr;
        uint32_t fsz = 0;
        if (sage_schema_field_ptr(&v, ci, i, "cell_x", &fp, &fsz) == SAGE_OK && fsz == 4u) {
            std::memcpy(&cx, fp, 4);
        }
        if (sage_schema_field_ptr(&v, ci, i, "cell_z", &fp, &fsz) == SAGE_OK && fsz == 4u) {
            std::memcpy(&cz, fp, 4);
        }
        (void)sage_schema_read_u32(&v, ci, i, "tree_count", &tc);
        m.cx = cx; m.cz = cz; m.tree_count = tc;
        (void)sage_schema_read_f32(&v, ci, i, "min_height_m", &m.min_h);
        (void)sage_schema_read_f32(&v, ci, i, "max_height_m", &m.max_h);
        (void)sage_schema_read_f32(&v, ci, i, "mid_height_m", &m.mid_h);
        st->manifest.push_back(m);
    }
    return !st->manifest.empty();
}

void load_scene_markers(RFState* st) {
    SageAssetHandle h = 0;
    const uint8_t* bytes = nullptr;
    size_t size = 0;
    if (sage_asset_load(st->assets, "scenes/rainforest", SAGE_ASSET_SCENE, &h) != SAGE_OK ||
        sage_asset_get_blob(st->assets, h, &bytes, &size) != SAGE_OK) return;
    SageWorldConfig wc = sage_ecs_config_default();
    SageWorld* tmp = sage_ecs_world_create(&wc);
    if (!tmp) return;
    uint32_t count = 0;
    if (sage_scene_deserialize(bytes, size, tmp, nullptr, &count) == SAGE_OK && count >= 3u) {
        SageEntity ents[8];
        const uint32_t got = sage_ecs_entity_snapshot(tmp, ents, 8u);
        if (got >= 3u) {
            const SageTransform* t0 = sage_ecs_transform_get(tmp, ents[0]);
            const SageTransform* t1 = sage_ecs_transform_get(tmp, ents[1]);
            const SageTransform* t2 = sage_ecs_transform_get(tmp, ents[2]);
            if (t0) { st->spawn[0] = t0->position_m[0]; st->spawn[2] = t0->position_m[2]; }
            if (t1) std::memcpy(st->bookmark_eye, t1->position_m, sizeof(float) * 3u);
            if (t2) std::memcpy(st->bookmark_target, t2->position_m, sizeof(float) * 3u);
        }
    }
    sage_ecs_world_destroy(tmp);
}

void setup_audio(RFState* st) {
    if (!st->audio) return;
    SageAssetHandle h_bank = 0;
    SageAudioBankView bv = {};
    if (sage_asset_load(st->assets, "audio/rainforest_bank", SAGE_ASSET_AUDIO_BANK, &h_bank) != SAGE_OK ||
        sage_asset_get_audio_bank(st->assets, h_bank, &bv) != SAGE_OK) return;

    auto decode = [&](const char* name, float** out_buf, uint32_t* out_fr, uint32_t* out_ch) {
        uint32_t idx = 0u;
        if (sage_audio_bank_find_stream(&bv, name, &idx) != SAGE_OK) return;
        const SageAudioStreamEntry& se = bv.streams[idx];
        float* buf = static_cast<float*>(sage_alloc(NULL, (size_t)se.frame_count * se.channels * sizeof(float)));
        if (!buf) return;
        uint32_t got = 0u;
        if (sage_audio_bank_decode_f32(&bv, idx, 0u, se.frame_count, buf, &got) == SAGE_OK && got > 0u) {
            *out_buf = buf; *out_fr = got; *out_ch = se.channels;
        } else {
            sage_free(NULL, buf);
        }
    };
    uint32_t wf = 0u, wc = 1u, rf = 0u, rc = 1u, tf = 0u, tc = 1u;
    decode("wind", &st->wind_pcm, &wf, &wc);
    decode("rain", &st->rain_pcm, &rf, &rc);
    decode("thunder", &st->thunder_pcm, &tf, &tc);

    if (sage_platform_audio_lock(st->platform) == SAGE_OK) {
        SageAudioBus wbus = 0u;
        if (sage_audio_bus_create(st->audio, "weather", &wbus) == SAGE_OK) {
            (void)sage_audio_parameter_create(st->audio, "storm", 0.0f, &st->storm_param);
            if (st->wind_pcm && wf > 0u) {
                SageAudioClip c = 0u;
                if (sage_audio_clip_register(st->audio, st->wind_pcm, wf, wc, &c) == SAGE_OK) {
                    (void)sage_audio_stem_create(st->audio, "wind", c, wbus, &st->wind_stem);
                }
            }
            if (st->rain_pcm && rf > 0u) {
                SageAudioClip c = 0u;
                if (sage_audio_clip_register(st->audio, st->rain_pcm, rf, rc, &c) == SAGE_OK) {
                    (void)sage_audio_stem_create(st->audio, "rain", c, wbus, &st->rain_stem);
                }
            }
            if (st->thunder_pcm && tf > 0u) {
                SageAudioClip c = 0u;
                if (sage_audio_clip_register(st->audio, st->thunder_pcm, tf, tc, &c) == SAGE_OK) {
                    (void)sage_audio_event_create(st->audio, "thunder", c, wbus,
                                                  0.1f, 1.0f, 0.85f, 0.88f, 1.12f, 3u,
                                                  &st->thunder_event);
                }
            }
        }
        sage_platform_audio_unlock(st->platform);
    }
}

extern "C" SageResult rf_init(SageApp* app, void* ud) {
    RFState* st = static_cast<RFState*>(ud);
    st->world = sage_app_world(app);
    st->phys = sage_app_physics(app);
    st->audio = sage_app_audio(app);
    st->platform = sage_app_platform(app);
    SageGpuDevice* gpu = sage_app_gpu(app);

    SageVfs* vfs = sage_vfs_stdio_create(st->pack_dir, NULL);
    if (!vfs) return SAGE_ERR_NOT_FOUND;
    sage_app_set_vfs(app, vfs);

    SageAssetManagerConfig acfg = sage_asset_manager_config_default();
    acfg.job_pool = sage_app_jobs(app);
    st->assets = sage_asset_manager_create(&acfg, NULL);
    if (!st->assets || sage_asset_mount_pack(st->assets, vfs, st->pack_name) != SAGE_OK) {
        std::fprintf(stderr, "Failed to mount %s/%s\n", st->pack_dir, st->pack_name);
        return SAGE_ERR_NOT_FOUND;
    }
    if (!load_manifest(st)) {
        std::fprintf(stderr, "rainforest.sagepack: missing config/manifest\n");
        return SAGE_ERR_NOT_FOUND;
    }
    load_scene_markers(st);

    /* Sky: baked timecycle (fixed kSunDir, fog, 900 m cloud layer). */
    SageSkyConfig scfg = sage_sky_config_default();
    scfg.initial_hour = 16.0f;
    scfg.time_scale_hours_per_sec = 0.0f; /* static sun for shader parity */
    scfg.initial_preset = SAGE_WEATHER_CLEAR;
    st->sky = sage_sky_create(&scfg, NULL);
    if (!st->sky) return SAGE_ERR_NOMEM;
    SageAssetHandle h_tc = 0;
    SageSchemaView tc = {};
    if (sage_asset_load(st->assets, "config/timecycle", SAGE_ASSET_SCHEMA, &h_tc) == SAGE_OK &&
        sage_asset_get_schema(st->assets, h_tc, &tc) == SAGE_OK) {
        (void)sage_sky_load_schema(st->sky, &tc);
    }

    /* Shaders */
    static const char* kNames[12] = {
        "shaders/r3d_shadow.vert", "shaders/r3d_shadow.frag",
        "shaders/r3d_pbr.vert",    "shaders/r3d_pbr.frag",
        "shaders/r3d_debug.vert",  "shaders/r3d_debug.frag",
        "shaders/r3d_post.vert",   "shaders/r3d_post.frag",
        "shaders/sky_vol.vert",    "shaders/sky_vol.frag",
        "shaders/sky_comp.vert",   "shaders/sky_comp.frag"
    };
    SageRender3DShaders sh = {};
    SageShaderAssetView* dst[12] = {
        &sh.shadow_vs,  &sh.shadow_fs,  &sh.pbr_vs,      &sh.pbr_fs,
        &sh.debug_vs,   &sh.debug_fs,   &sh.post_vs,     &sh.post_fs,
        &sh.sky_vol_vs, &sh.sky_vol_fs, &sh.sky_comp_vs, &sh.sky_comp_fs
    };
    for (int i = 0; i < 12; ++i) {
        SageAssetHandle h = 0u;
        if (sage_asset_load(st->assets, kNames[i], SAGE_ASSET_SHADER, &h) != SAGE_OK ||
            sage_asset_get_shader(st->assets, h, dst[i]) != SAGE_OK) {
            std::fprintf(stderr, "Missing shader asset: %s\n", kNames[i]);
            return SAGE_ERR_NOT_FOUND;
        }
    }

    int32_t out_w = 960, out_h = 540; float scale = 1.0f;
    sage_platform_output_size(st->platform, &out_w, &out_h, &scale);
    SageRender3DConfig rcfg = sage_r3d_config_default();
    rcfg.width = out_w > 0 ? out_w : 960; rcfg.height = out_h > 0 ? out_h : 540;
    rcfg.shadow_map_size = 1024; rcfg.enable_shadows = 1; rcfg.enable_hdr_post = 1;

    SageGpuDevice* r3d_gpu = gpu;
    if (!r3d_gpu) {
        SageGpuDeviceConfig icfg = sage_gpu_device_config_default();
        icfg.preferred_backend = SAGE_GPU_BACKEND_INK;
        icfg.present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        icfg.surface_width = 480; icfg.surface_height = 270;
        st->ink_gpu = sage_gpu_device_create(&icfg);
        r3d_gpu = st->ink_gpu;
        rcfg.width = 480; rcfg.height = 270; rcfg.use_swapchain = 0;
        st->ink_w = 480; st->ink_h = 270;
        st->ink_readback = static_cast<uint8_t*>(sage_alloc(NULL, (size_t)480 * 270u * 4u));
    } else {
        rcfg.use_swapchain = st->offscreen ? 0 : 1;
        if (st->offscreen) {
            st->ink_w = rcfg.width; st->ink_h = rcfg.height;
            st->ink_readback = static_cast<uint8_t*>(
                sage_alloc(NULL, (size_t)rcfg.width * (size_t)rcfg.height * 4u));
        }
    }
    st->r3d = sage_r3d_create(r3d_gpu, &rcfg, &sh, NULL);
    if (!st->r3d) return SAGE_ERR_RENDER;
    sage_r3d_set_sky(st->r3d, st->sky);

    /* Foliage palette + HLOD proxy box. */
    {
        SageAssetHandle h = 0;
        SageTextureAssetView tv = {};
        if (sage_asset_load(st->assets, "textures/foliage_palette", SAGE_ASSET_TEXTURE, &h) == SAGE_OK &&
            sage_asset_get_texture(st->assets, h, &tv) == SAGE_OK) {
            const uint8_t* px = nullptr; size_t px_size = 0;
            if (sage_asset_texture_get_mip(&tv, 0u, SAGE_GPU_FORMAT_RGBA8_UNORM, &px, &px_size) == SAGE_OK) {
                (void)sage_r3d_texture_create_rgba8(st->r3d, tv.width, tv.height, px, &st->palette_tex);
            }
        }
    }
    if (sage_r3d_mesh_create_box(st->r3d, 1.0f, 1.0f, 1.0f, &st->hlod_mesh) != SAGE_OK) {
        return SAGE_ERR_RENDER;
    }
    {
        SageAssetHandle h = 0;
        SageMeshAssetView mv = {};
        if (sage_asset_load(st->assets, "meshes/horizon_terrain", SAGE_ASSET_MESH, &h) == SAGE_OK &&
            sage_asset_get_mesh(st->assets, h, &mv) == SAGE_OK) {
            (void)sage_r3d_mesh_create_from_view(st->r3d, &mv, &st->horizon_mesh);
        }
        h = 0;
        std::memset(&mv, 0, sizeof(mv));
        if (sage_asset_load(st->assets, "meshes/horizon_canopy", SAGE_ASSET_MESH, &h) == SAGE_OK &&
            sage_asset_get_mesh(st->assets, h, &mv) == SAGE_OK) {
            (void)sage_r3d_mesh_create_from_view(st->r3d, &mv, &st->horizon_canopy);
        }
    }
    /* Near-field instanced tree variants (trunks + layered canopy clusters,
     * terrain-blended normals + vertex AO baked by the host baker). */
    {
        static const char* kVarPaths[3] = {
            "meshes/tree_a_lod0", "meshes/tree_b_lod0", "meshes/tree_c_lod0"
        };
        for (int v = 0; v < 3; ++v) {
            SageAssetHandle h = 0;
            SageMeshAssetView mv = {};
            if (sage_asset_load(st->assets, kVarPaths[v], SAGE_ASSET_MESH, &h) == SAGE_OK &&
                sage_asset_get_mesh(st->assets, h, &mv) == SAGE_OK) {
                (void)sage_r3d_mesh_create_from_view(st->r3d, &mv, &st->variant_mesh[v]);
            }
        }
    }
    st->backend_ink = (gpu == nullptr) ? 1 : 0;
    if (gpu) {
        if (sdf_pass_create(st, gpu)) {
            sage_r3d_set_volumetric_pass(st->r3d, rf_sdf_volumetric, st);
        }
    }
    /* Shadertoy chromatic humid fog: exp2(-t * 0.00025 * (1, 1.5, 4)). */
    {
        const float ln2 = 0.6931472f;
        const float ext[3] = { 0.00025f * ln2, 0.000375f * ln2, 0.001f * ln2 };
        sage_r3d_set_fog_extinction(st->r3d, ext);
    }
    sage_r3d_set_foliage_fade(st->r3d, kFadeStart, kFadeEnd);

    /* Stream world: baked-data provider, demo-owned 65x65 physics tiles. */
    SageStreamConfig swcfg = sage_stream_config_default();
    swcfg.cell_size_m = st->cell_size;
    swcfg.load_radius_cells = 2;
    /* Far field is real baked horizon geometry, not box proxies: ring off. */
    swcfg.hlod_radius_cells = 2;
    swcfg.max_resident_cells = 25u;
    swcfg.max_commits_per_frame = 2u;
    /* Baked forest cells carry real geometry (~2 MiB each); size the RAM slice
     * for 25 residents while VRAM stays inside the 64 MiB streaming slice of
     * the KUMO_128M session (mip-bias + LRU still enforce both ceilings). */
    swcfg.ram_budget_bytes = 64u * 1024u * 1024u;
    swcfg.enable_physics_tiles = 0;
    swcfg.enable_cell_sdf = 0;
    swcfg.job_pool = sage_app_jobs(app);
    swcfg.assets = st->assets;
    swcfg.ecs_world = st->world;
    swcfg.physics = st->phys;
    swcfg.render3d = st->r3d;
    st->stream = sage_stream_create(&swcfg, NULL);
    if (!st->stream) return SAGE_ERR_NOMEM;
    sage_stream_set_cell_provider(st->stream, rf_cell_provider, st);
    sage_stream_set_hlod_height_fn(st->stream, rf_hlod_height, st);

    /* Pre-warm the spawn neighborhood before creating the character. */
    float focus[3] = { st->spawn[0], 400.0f, st->spawn[2] };
    float zero_v[3] = { 0, 0, 0 };
    for (int i = 0; i < 20; ++i) sage_stream_update(st->stream, focus, zero_v, 1.0f / 60.0f);
    sync_resident_cells(st);

    const float ground = sample_ground(st, st->spawn[0], st->spawn[2]);
    st->spawn[1] = ground;
    SageCharacterConfig ccfg = sage_char_config_default();
    const float start[3] = { st->spawn[0], ground + ccfg.half_height_m + ccfg.radius_m + 0.05f, st->spawn[2] };
    st->character = sage_char_create(&ccfg, start);
    if (!st->character) return SAGE_ERR_NOMEM;

    st->fly_pos[0] = st->bookmark_eye[0];
    st->fly_pos[1] = st->bookmark_eye[1];
    st->fly_pos[2] = st->bookmark_eye[2];
    st->prev_focus[0] = focus[0]; st->prev_focus[1] = focus[1]; st->prev_focus[2] = focus[2];
    if (st->bench) st->free_fly = 1;
    if (st->screenshot_path && !st->walk_shot) {
        /* Parity vantage: original rainforest.cpp camera, looking -Z. */
        st->free_fly = 1;
        const float dx = st->bookmark_target[0] - st->bookmark_eye[0];
        const float dy = st->bookmark_target[1] - st->bookmark_eye[1];
        const float dz = st->bookmark_target[2] - st->bookmark_eye[2];
        st->look_yaw = std::atan2(-dx, -dz);
        st->look_pitch = std::atan2(dy, std::sqrt(dx * dx + dz * dz));
    } else if (st->screenshot_path) {
        st->free_fly = 0;
        st->look_yaw = 0.0f;
        st->look_pitch = -0.06f;
    }

    setup_audio(st);

    if (gpu) sage_app_set_gpu_render(app, rf_gpu_render, st);
    else (void)sage_renderer_set_shader(sage_app_renderer(app), rf_ink_blit, st);
    return SAGE_OK;
}

extern "C" void rf_shutdown(SageApp* app, void* ud) {
    RFState* st = static_cast<RFState*>(ud);
    if (st->stream) {
        SageStreamStats ss;
        SageRender3DStats rs;
        sage_stream_get_stats(st->stream, &ss);
        if (st->r3d) sage_r3d_get_stats(st->r3d, &rs);
        std::printf("Rainforest Summary: frames=%llu trees=%u cells_loaded=%llu cells_evicted=%llu "
                    "subpacks=%u resident=%u peak_RAM=%.1f MiB VRAM=%.2f/%.0f MiB "
                    "stream_update_max=%.2f ms draws=%u/%u culled=%u\n",
                    (unsigned long long)st->frames_rendered, st->total_trees,
                    (unsigned long long)st->cells_loaded, (unsigned long long)st->cells_evicted,
                    ss.subpacks_mounted, ss.resident_cells,
                    (double)ss.ram_peak_bytes / (1024.0 * 1024.0),
                    (double)rs.vram_used_bytes / (1024.0 * 1024.0),
                    (double)rs.vram_budget_bytes / (1024.0 * 1024.0),
                    ss.max_update_ms, rs.instances_drawn, rs.instances_submitted,
                    rs.instances_culled);
    }
    /* Stream eviction destroys terrain meshes/textures and unmounts subpacks. */
    sage_stream_destroy(st->stream);
    st->stream = nullptr;
    for (RFCellRT& c : st->cells) teardown_cell(st, c);
    st->cells.clear();
    sage_char_destroy(st->character);
    if (st->r3d) {
        if (st->palette_tex) sage_r3d_texture_destroy(st->r3d, st->palette_tex);
        if (st->hlod_mesh) sage_r3d_mesh_destroy(st->r3d, st->hlod_mesh);
        if (st->horizon_mesh) sage_r3d_mesh_destroy(st->r3d, st->horizon_mesh);
        if (st->horizon_canopy) sage_r3d_mesh_destroy(st->r3d, st->horizon_canopy);
        for (int v = 0; v < 3; ++v) {
            if (st->variant_mesh[v]) sage_r3d_mesh_destroy(st->r3d, st->variant_mesh[v]);
        }
    }
    sdf_pass_destroy(st, sage_app_gpu(app));
    sage_r3d_destroy(st->r3d);
    sage_sky_destroy(st->sky);
    sage_gpu_device_destroy(st->ink_gpu);
    sage_free(NULL, st->ink_readback);
    sage_free(NULL, st->wind_pcm);
    sage_free(NULL, st->rain_pcm);
    sage_free(NULL, st->thunder_pcm);
    sage_asset_manager_destroy(st->assets);
}

} /* namespace */

int main(int argc, char** argv) {
    SageAppConfig app_cfg = sage_app_config_default();
    SageGpuBackend requested_gpu = SAGE_GPU_BACKEND_AUTO;
#ifdef SAGE_DEFAULT_PACK_DIR
    const char* pack_dir = SAGE_DEFAULT_PACK_DIR;
#else
    const char* pack_dir = ".";
#endif
    const char* pack_name = "rainforest.sagepack";
    const char* screenshot_path = nullptr;
    int walk_shot = 0;
    float stylized = 0.0f;
    static char pack_dir_buf[512];
    static char pack_name_buf[256];

    app_cfg.ecs.max_entities = 512u;
    app_cfg.physics.gravity_mps2[1] = -9.81f;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-vsync") == 0) app_cfg.vsync = SAGE_VSYNC_OFF;
        else if (std::strncmp(argv[i], "--backend=", 10) == 0) {
            const char* v = argv[i] + 10;
            if (std::strcmp(v, "vulkan") == 0 || std::strcmp(v, "vk") == 0) requested_gpu = SAGE_GPU_BACKEND_VULKAN;
            else if (std::strcmp(v, "gl") == 0 || std::strcmp(v, "gles") == 0) requested_gpu = SAGE_GPU_BACKEND_GL;
            else if (std::strcmp(v, "ink") == 0) requested_gpu = SAGE_GPU_BACKEND_INK;
            else if (std::strcmp(v, "auto") == 0) requested_gpu = SAGE_GPU_BACKEND_AUTO;
            else return 1;
        } else if (std::strncmp(argv[i], "--pack-dir=", 11) == 0) pack_dir = argv[i] + 11;
        else if (std::strncmp(argv[i], "--pack=", 7) == 0) {
            const char* p = argv[i] + 7;
            const char* slash = std::strrchr(p, '/');
            if (slash) {
                const size_t dlen = (size_t)(slash - p);
                if (dlen >= sizeof(pack_dir_buf)) return 1;
                std::memcpy(pack_dir_buf, p, dlen);
                pack_dir_buf[dlen] = '\0';
                pack_dir = pack_dir_buf;
                pack_name = slash + 1;
            } else {
                pack_name = p;
            }
            if (std::strlen(pack_name) >= sizeof(pack_name_buf)) return 1;
            std::snprintf(pack_name_buf, sizeof(pack_name_buf), "%s", pack_name);
            pack_name = pack_name_buf;
        } else if (std::strncmp(argv[i], "--bench-seconds=", 16) == 0) {
            app_cfg.bench_seconds = std::atof(argv[i] + 16);
        } else if (std::strncmp(argv[i], "--screenshot=", 13) == 0) {
            screenshot_path = argv[i] + 13;
            if (app_cfg.bench_seconds <= 0.0) app_cfg.bench_seconds = 10.0;
        } else if (std::strcmp(argv[i], "--walk-shot") == 0) {
            walk_shot = 1;
        } else if (std::strcmp(argv[i], "--stylized-grade") == 0) {
            stylized = 1.0f;
        }
    }
    const int offscreen = (screenshot_path != nullptr) ? 1 : 0;

    SageGpuBackend try_order[3];
    int try_count = 0;
    if (requested_gpu == SAGE_GPU_BACKEND_AUTO) {
        try_order[try_count++] = SAGE_GPU_BACKEND_VULKAN;
        try_order[try_count++] = SAGE_GPU_BACKEND_GL;
        try_order[try_count++] = SAGE_GPU_BACKEND_INK;
    } else {
        try_order[try_count++] = requested_gpu;
    }

    SageApp* app = NULL;
    char title_buf[128];
    for (int t = 0; t < try_count && !app; ++t) {
        SageGpuBackend cand = try_order[t];
        std::snprintf(title_buf, sizeof(title_buf), "SAGE · %s + %s (Explorable Rainforest)",
                      sage_gpu_backend_name(cand), sage_phys_backend_name());
        app_cfg.title = title_buf;
        SageSdl3Config sdl_cfg = sage_platform_sdl3_config_default();
        sdl_cfg.title = app_cfg.title; sdl_cfg.width = app_cfg.width;
        sdl_cfg.height = app_cfg.height; sdl_cfg.vsync = app_cfg.vsync;
        if (cand == SAGE_GPU_BACKEND_VULKAN) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_VULKAN;
            app_cfg.enable_gpu = 1; app_cfg.gpu_backend = SAGE_GPU_BACKEND_VULKAN;
            app_cfg.gpu_present_mode = offscreen ? SAGE_GPU_PRESENT_OFFSCREEN : SAGE_GPU_PRESENT_SWAPCHAIN;
        } else if (cand == SAGE_GPU_BACKEND_GL) {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_OPENGL;
            app_cfg.enable_gpu = 1; app_cfg.gpu_backend = SAGE_GPU_BACKEND_GL;
            app_cfg.gpu_present_mode = offscreen ? SAGE_GPU_PRESENT_OFFSCREEN : SAGE_GPU_PRESENT_SWAPCHAIN;
        } else {
            sdl_cfg.video_mode = SAGE_SDL3_VIDEO_RENDERER;
            app_cfg.enable_gpu = 0; app_cfg.gpu_backend = SAGE_GPU_BACKEND_INK;
            app_cfg.gpu_present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        }
        SagePlatform* plat = sage_platform_sdl3_create(&sdl_cfg, NULL);
        if (!plat) continue;
        app = sage_app_create(plat, &app_cfg, NULL);
        if (!app) { sage_platform_destroy(plat); continue; }
    }
    if (!app) {
        /* Explicit backend unavailable: skip (77) so CI can distinguish. */
        return requested_gpu == SAGE_GPU_BACKEND_AUTO ? 1 : 77;
    }

    std::printf("Build: %s\n", sage_build_id_string());
    std::printf("Controls: WASD walk, mouse look, F fly, R bookmark vantage, Q weather, "
                "T tonemap, G stylized grade, Esc quit\n");

    RFState state;
    state.pack_dir = pack_dir;
    state.pack_name = pack_name;
    state.bench = (app_cfg.bench_seconds > 0.0) ? 1 : 0;
    state.screenshot_path = screenshot_path;
    state.offscreen = offscreen;
    state.walk_shot = walk_shot;
    state.stylized = stylized;
    const SageResult r = sage_app_run(app, rf_init, rf_frame, rf_shutdown, &state);
    sage_app_destroy(app);
    return (r == SAGE_OK) ? 0 : 1;
}