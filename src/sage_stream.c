/*
 * SAGE M9 Open-World Cell Streaming Manager (sage_stream.c, pure C99).
 *
 * Streams spatial world cells asynchronously via SageJobPool, mounts optional
 * nested SAGEPAK2 cell sub-packs via SageAssetManager, manages matching
 * Jolt/Bullet heightfield physics tiles and per-cell SAGESDF1 RT proxies,
 * enforces flat RAM/VRAM budgets via LRU eviction & automatic SAGETEX1
 * mip_bias scaling, and submits LOD0..LOD2 + HLOD/imposter geometry through
 * SageStreamCuller and optional SageMloVisibility.
 */
#include "sage/sage_stream.h"
#include "sage/sage_probe.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t sw_now_ns(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
#endif
    return 0u;
}

static uint32_t cell_hash(int32_t cx, int32_t cz, uint32_t seed, uint32_t salt) {
    uint32_t h = (uint32_t)cx * 374761393u ^ (uint32_t)cz * 668265263u ^
                 seed * 1442695041u ^ salt * 2246822519u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return h ^ (h >> 16u);
}

static float hash_u01(int32_t cx, int32_t cz, uint32_t seed, uint32_t salt) {
    return (float)(cell_hash(cx, cz, seed, salt) & 0xFFFFu) * (1.0f / 65536.0f);
}

/* =========================================================================
 * Asynchronous Cell Preparation Job (runs off main thread on SageJobPool)
 * =========================================================================*/
typedef struct CellPrepJob {
    int32_t cell_x;
    int32_t cell_z;
    float cell_size_m;
    uint32_t world_seed;
    int32_t build_sdf;
    int32_t use_provider;
    SageAllocator allocator;
    SageWorldCell prepared;
    SageMeshVertex* mesh_verts;
    uint32_t mesh_vcount;
    uint32_t* mesh_inds;
    uint32_t mesh_icount;
    int valid;
} CellPrepJob;

static void prepare_cell_data(CellPrepJob* job) {
    SageWorldCell* cell = &job->prepared;
    memset(cell, 0, sizeof(*cell));
    cell->cell_x = job->cell_x;
    cell->cell_z = job->cell_z;
    cell->state = SAGE_CELL_LOADING;

    /* Baked-data worlds: the cell provider fills everything at commit time. */
    if (job->use_provider) {
        cell->ram_bytes = sizeof(SageWorldCell);
        job->valid = 1;
        return;
    }

    sage_terrain_build_tile(job->cell_x, job->cell_z, job->cell_size_m,
                            job->world_seed, &cell->terrain);

    /* Generate deterministic world props (buildings, towers, boulders) outside highway lane */
    uint32_t pcount = 6u + (cell_hash(job->cell_x, job->cell_z, job->world_seed, 1u) % 5u);
    if (pcount > SAGE_STREAM_MAX_CELL_PROPS) pcount = SAGE_STREAM_MAX_CELL_PROPS;
    cell->prop_count = 0u;
    for (uint32_t i = 0u; i < pcount; ++i) {
        float ux = hash_u01(job->cell_x, job->cell_z, job->world_seed, 10u + i * 7u);
        float uz = hash_u01(job->cell_x, job->cell_z, job->world_seed, 11u + i * 7u);
        float wx = cell->terrain.origin_x + ux * job->cell_size_m;
        float wz = cell->terrain.origin_z + uz * job->cell_size_m;
        /* Keep central highway clear (|X| > 12m) so vehicles can cruise unobstructed */
        if (fabsf(wx) < 12.0f) wx += (wx >= 0.0f ? 15.0f : -15.0f);
        float wy = sage_terrain_sample_height(wx, wz, job->world_seed);

        SageCellProp* pr = &cell->props[cell->prop_count++];
        memset(pr, 0, sizeof(*pr));
        float sx = 3.5f + hash_u01(job->cell_x, job->cell_z, job->world_seed, 12u + i * 7u) * 8.0f;
        float sy = 4.5f + hash_u01(job->cell_x, job->cell_z, job->world_seed, 13u + i * 7u) * 16.0f;
        float sz = 3.5f + hash_u01(job->cell_x, job->cell_z, job->world_seed, 14u + i * 7u) * 8.0f;
        pr->pos[0] = wx;
        pr->pos[1] = wy + sy * 0.5f - 0.5f;
        pr->pos[2] = wz;
        pr->scale[0] = sx; pr->scale[1] = sy; pr->scale[2] = sz;
        pr->yaw_rad = hash_u01(job->cell_x, job->cell_z, job->world_seed, 15u + i * 7u) * 6.283185f;
        pr->bounding_radius_m = 0.5f * sqrtf(sx * sx + sy * sy + sz * sz);
        pr->last_lod = SAGE_LOD_1;
        pr->is_occluder = (sx >= 6.0f && sy >= 8.0f) ? 1 : 0;

        /* District color palette */
        float tint = hash_u01(job->cell_x, job->cell_z, job->world_seed, 16u + i * 7u);
        if (tint < 0.33f) {
            pr->color_rgb[0] = 0.72f; pr->color_rgb[1] = 0.58f; pr->color_rgb[2] = 0.46f;
        } else if (tint < 0.66f) {
            pr->color_rgb[0] = 0.44f; pr->color_rgb[1] = 0.52f; pr->color_rgb[2] = 0.62f;
        } else {
            pr->color_rgb[0] = 0.34f; pr->color_rgb[1] = 0.56f; pr->color_rgb[2] = 0.36f;
        }
    }

    /* Cell-wide HLOD cluster proxy */
    float mid_x = cell->terrain.origin_x + job->cell_size_m * 0.5f;
    float mid_z = cell->terrain.origin_z + job->cell_size_m * 0.5f;
    float mid_h = 0.5f * (cell->terrain.min_height_m + cell->terrain.max_height_m);
    cell->hlod_center[0] = mid_x;
    cell->hlod_center[1] = mid_h;
    cell->hlod_center[2] = mid_z;
    cell->hlod_scale[0] = job->cell_size_m * 0.96f;
    cell->hlod_scale[1] = fmaxf(4.0f, cell->terrain.max_height_m - cell->terrain.min_height_m + 3.0f);
    cell->hlod_scale[2] = job->cell_size_m * 0.96f;
    cell->hlod_color[0] = 0.38f;
    cell->hlod_color[1] = 0.48f;
    cell->hlod_color[2] = 0.38f;

    /* Build renderable terrain vertex/index buffers off main thread */
    (void)sage_terrain_build_mesh_data(&cell->terrain, &job->allocator,
                                       &job->mesh_verts, &job->mesh_vcount,
                                       &job->mesh_inds, &job->mesh_icount);

    /* Optional per-cell SAGESDF1 coarse RT proxy (8x4x8 = 256 floats = 1 KiB) */
    if (job->build_sdf) {
        SageRtScene* tmp_sc = sage_rt_scene_create(cell->prop_count + 2u, &job->allocator);
        if (tmp_sc) {
            for (uint32_t i = 0u; i < cell->prop_count; ++i) {
                const SageCellProp* pr = &cell->props[i];
                float mn[3] = { pr->pos[0] - pr->scale[0]*0.5f, pr->pos[1] - pr->scale[1]*0.5f, pr->pos[2] - pr->scale[2]*0.5f };
                float mx[3] = { pr->pos[0] + pr->scale[0]*0.5f, pr->pos[1] + pr->scale[1]*0.5f, pr->pos[2] + pr->scale[2]*0.5f };
                sage_rt_scene_add_box(tmp_sc, mn, mx, pr->color_rgb, 0.7f, 0.0f, NULL);
            }
            float smin[3] = { cell->terrain.origin_x, cell->terrain.min_height_m - 2.0f, cell->terrain.origin_z };
            float smax[3] = { cell->terrain.origin_x + job->cell_size_m,
                              cell->terrain.max_height_m + 18.0f,
                              cell->terrain.origin_z + job->cell_size_m };
            if (sage_rt_scene_bake_sdf(tmp_sc, smin, smax, 8u, 4u, 8u) == SAGE_OK) {
                const SageRtSdfBrick* b = sage_rt_scene_sdf(tmp_sc);
                if (b && b->distances) {
                    cell->sdf.allocator = job->allocator;
                    cell->sdf.header = b->header;
                    cell->sdf.distances = (float*)sage_alloc(&job->allocator, b->header.physical_bytes);
                    if (cell->sdf.distances) {
                        memcpy(cell->sdf.distances, b->distances, b->header.physical_bytes);
                        cell->has_sdf = 1;
                    }
                }
            }
            sage_rt_scene_destroy(tmp_sc);
        }
    }

    cell->ram_bytes = sizeof(SageWorldCell) +
                      (cell->has_sdf ? (uint64_t)cell->sdf.header.physical_bytes : 0u);
    cell->vram_bytes = (uint64_t)job->mesh_vcount * sizeof(SageMeshVertex) +
                       (uint64_t)job->mesh_icount * sizeof(uint32_t);
    job->valid = 1;
}

static void prepare_jobs_parallel(uint32_t begin_i, uint32_t end_i, uint32_t tid, void* raw) {
    CellPrepJob* jobs = (CellPrepJob*)raw;
    (void)tid;
    for (uint32_t i = begin_i; i < end_i; ++i) {
        prepare_cell_data(&jobs[i]);
    }
}

/* =========================================================================
 * SageStreamWorld Lifecycle & Streaming Update
 * =========================================================================*/
typedef struct PendingCoord { int32_t cx, cz, dist2; } PendingCoord;

/* M32 props beyond the inline SageWorldCell.props array */
typedef struct SlotProps {
    SageCellProp* props; /* All props of the cell once it overflows */
    uint32_t count, capacity;
} SlotProps;

/* M32 asynchronous preparation slot */
enum { ASYNC_FREE = 0, ASYNC_IN_FLIGHT, ASYNC_READY };
typedef struct AsyncPrep {
    CellPrepJob job;
    SageTaskHandle task;
    int32_t dist2;
    int state;
} AsyncPrep;

struct SageStreamWorld {
    SageAllocator allocator;
    SageStreamConfig cfg;
    SageWorldCell* slots;   /* slot_capacity entries */
    int* slot_used;
    SlotProps* slot_props;
    uint32_t slot_capacity;
    PendingCoord* missing;  /* (2 * load_radius + 1)^2 entries */
    uint32_t missing_capacity;
    CellPrepJob* sync_jobs; /* max_commits_per_frame entries */
    AsyncPrep* async;
    uint32_t async_capacity;
    SageStreamAsyncConfig async_cfg;
    SageStreamAsyncStats async_stats;
    uint64_t frame_counter;
    SageStreamStats stats;
    SageStreamCellProviderFn cell_provider;
    void* cell_provider_ud;
    SageStreamHlodHeightFn hlod_height_fn;
    void* hlod_height_ud;
};

SageStreamConfig sage_stream_config_default(void) {
    SageStreamConfig c;
    memset(&c, 0, sizeof(c));
    c.cell_size_m = 128.0f;
    c.load_radius_cells = 2;
    c.hlod_radius_cells = 5;
    c.max_resident_cells = 25u;
    c.max_commits_per_frame = 2u;
    c.lookahead_seconds = 1.25f;
    c.ram_budget_bytes = 16u * 1024u * 1024u;
    c.vram_budget_bytes = 64u * 1024u * 1024u;
    c.world_seed = 1337u;
    c.enable_physics_tiles = 1;
    c.enable_cell_sdf = 1;
    return c;
}

SageStreamWorld* sage_stream_create(const SageStreamConfig* config,
                                    const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageStreamWorld* sw = (SageStreamWorld*)sage_calloc(&alloc, 1u, sizeof(*sw));
    if (!sw) return NULL;
    sw->allocator = alloc;
    sw->cfg = config ? *config : sage_stream_config_default();
    if (sw->cfg.cell_size_m < 16.0f) sw->cfg.cell_size_m = 128.0f;
    if (sw->cfg.max_resident_cells == 0u ||
        sw->cfg.max_resident_cells > SAGE_STREAM_RESIDENT_CELLS_LIMIT) {
        sw->cfg.max_resident_cells = 25u;
    }
    if (sw->cfg.load_radius_cells < 0) sw->cfg.load_radius_cells = 0;
    if (sw->cfg.load_radius_cells > SAGE_STREAM_LOAD_RADIUS_LIMIT)
        sw->cfg.load_radius_cells = SAGE_STREAM_LOAD_RADIUS_LIMIT;
    if (sw->cfg.max_commits_per_frame == 0u) sw->cfg.max_commits_per_frame = 1u;
    if (sw->cfg.max_commits_per_frame > sw->cfg.max_resident_cells)
        sw->cfg.max_commits_per_frame = sw->cfg.max_resident_cells;
    {
        uint32_t side = 2u * (uint32_t)sw->cfg.load_radius_cells + 1u;
        sw->slot_capacity = sw->cfg.max_resident_cells;
        sw->missing_capacity = side * side;
        sw->slots = (SageWorldCell*)sage_calloc(&alloc, sw->slot_capacity, sizeof(*sw->slots));
        sw->slot_used = (int*)sage_calloc(&alloc, sw->slot_capacity, sizeof(*sw->slot_used));
        sw->slot_props = (SlotProps*)sage_calloc(&alloc, sw->slot_capacity, sizeof(*sw->slot_props));
        sw->missing = (PendingCoord*)sage_calloc(&alloc, sw->missing_capacity, sizeof(*sw->missing));
        sw->sync_jobs = (CellPrepJob*)sage_calloc(&alloc, sw->cfg.max_commits_per_frame,
                                                  sizeof(*sw->sync_jobs));
        if (!sw->slots || !sw->slot_used || !sw->slot_props || !sw->missing || !sw->sync_jobs) {
            sage_stream_destroy(sw);
            return NULL;
        }
    }
    return sw;
}


static uint64_t probe_volume_ram_bytes(const SageProbeVolume* vol) {
    uint64_t count, oct, per;
    if (!vol) return 0u;
    count = vol->header.probe_count;
    oct = vol->header.oct_depth;
    per = (uint64_t)SAGE_PROBE_SH_SPECIES * SAGE_PROBE_SH_COEFFS * 3u * sizeof(float) +
          (uint64_t)oct * oct * 2u * sizeof(float);
    return sizeof(*vol) + count * (sizeof(SageProbeRecord) + per);
}

static int probe_volume_contains_pos(const SageProbeVolume* vol, const float pos[3], float* out_dist2) {
    const SageProbeVolumeHeader* h;
    float d2 = 0.0f;
    int inside = 1;
    if (!vol) return 0;
    h = &vol->header;
    {
        uint32_t dims[3] = { h->dim_x, h->dim_y, h->dim_z };
        for (int k = 0; k < 3; ++k) {
            float a = h->origin[k];
            float b = h->origin[k] + (float)(dims[k] > 0u ? dims[k] - 1u : 0u) * h->spacing[k];
            float mn = a < b ? a : b;
            float mx = a < b ? b : a;
            if (pos[k] < mn - 0.001f) { float d = mn - pos[k]; d2 += d * d; inside = 0; }
            else if (pos[k] > mx + 0.001f) { float d = pos[k] - mx; d2 += d * d; inside = 0; }
        }
    }
    if (out_dist2) *out_dist2 = d2;
    return inside;
}

static void evict_slot(SageStreamWorld* sw, uint32_t idx) {
    if (!sw->slot_used[idx]) return;
    SageWorldCell* c = &sw->slots[idx];

    if (sw->cfg.physics && sw->cfg.ecs_world && c->terrain.physics_entity != SAGE_NULL_ENTITY) {
        (void)sage_phys_body_remove(sw->cfg.physics, c->terrain.physics_entity);
        (void)sage_ecs_entity_destroy(sw->cfg.ecs_world, c->terrain.physics_entity);
        c->terrain.physics_entity = SAGE_NULL_ENTITY;
        if (sw->stats.physics_tiles_active > 0u) sw->stats.physics_tiles_active--;
    }
    if (sw->cfg.render3d && c->terrain.render_mesh != 0u) {
        sage_r3d_mesh_destroy(sw->cfg.render3d, c->terrain.render_mesh);
        c->terrain.render_mesh = 0u;
    }
    if (sw->cfg.render3d && c->terrain.albedo_tex != 0u) {
        sage_r3d_texture_destroy(sw->cfg.render3d, c->terrain.albedo_tex);
        c->terrain.albedo_tex = 0u;
    }
    if (c->has_sdf) {
        sage_rt_sdf_destroy(&c->sdf);
        c->has_sdf = 0;
        if (sw->stats.sdf_bricks_active > 0u) sw->stats.sdf_bricks_active--;
    }
    if (c->probe_volume) {
        if (c->owns_probe) {
            uint64_t pb = probe_volume_ram_bytes(c->probe_volume);
            sage_probe_volume_destroy(c->probe_volume);
            if (sw->stats.ram_used_bytes >= pb) sw->stats.ram_used_bytes -= pb;
            else sw->stats.ram_used_bytes = 0u;
        }
        c->probe_volume = NULL;
        c->owns_probe = 0;
        if (sw->stats.probe_volumes_active > 0u) sw->stats.probe_volumes_active--;
    }
    if (sw->stats.ram_used_bytes >= c->ram_bytes) sw->stats.ram_used_bytes -= c->ram_bytes;
    else sw->stats.ram_used_bytes = 0u;
    if (sw->stats.vram_used_bytes >= c->vram_bytes) sw->stats.vram_used_bytes -= c->vram_bytes;
    else sw->stats.vram_used_bytes = 0u;

    /* Release the nested cell sub-pack so mount count & TOC RAM stay flat.
     * Loaded asset payloads are manager-owned copies and remain valid. */
    if (c->subpack_mounted && sw->cfg.assets) {
        char spath[64];
        snprintf(spath, sizeof(spath), "subpacks/cell_%d_%d.sagepack", c->cell_x, c->cell_z);
        (void)sage_asset_unmount_subpack(sw->cfg.assets, spath);
        c->subpack_mounted = 0;
    }

    sage_free(&sw->allocator, sw->slot_props[idx].props);
    memset(&sw->slot_props[idx], 0, sizeof(sw->slot_props[idx]));
    memset(c, 0, sizeof(*c));
    sw->slot_used[idx] = 0;
    if (sw->stats.resident_cells > 0u) sw->stats.resident_cells--;
    sw->stats.total_evictions++;
}

static void discard_job(SageStreamWorld* sw, CellPrepJob* job) {
    if (job->prepared.has_sdf) sage_rt_sdf_destroy(&job->prepared.sdf);
    job->prepared.has_sdf = 0;
    sage_free(&sw->allocator, job->mesh_verts);
    sage_free(&sw->allocator, job->mesh_inds);
    job->mesh_verts = NULL;
    job->mesh_inds = NULL;
    job->valid = 0;
}

void sage_stream_destroy(SageStreamWorld* sw) {
    if (!sw) return;
    /* Shutdown: cancel queued preparation and wait for running preparation
     * before releasing anything it writes. */
    for (uint32_t i = 0u; i < sw->async_capacity; ++i) {
        AsyncPrep* a = &sw->async[i];
        if (a->state == ASYNC_IN_FLIGHT) {
            (void)sage_jobs_task_cancel(sw->cfg.job_pool, a->task);
            (void)sage_jobs_task_wait(sw->cfg.job_pool, a->task, NULL);
        }
        if (a->state != ASYNC_FREE) discard_job(sw, &a->job);
        a->state = ASYNC_FREE;
    }
    for (uint32_t i = 0u; sw->slot_used && i < sw->slot_capacity; ++i) {
        if (sw->slot_used[i]) evict_slot(sw, i);
    }
    SageAllocator alloc = sw->allocator;
    sage_free(&alloc, sw->async);
    sage_free(&alloc, sw->sync_jobs);
    sage_free(&alloc, sw->missing);
    sage_free(&alloc, sw->slot_props);
    sage_free(&alloc, sw->slot_used);
    sage_free(&alloc, sw->slots);
    sage_free(&alloc, sw);
}

static int find_slot_index(const SageStreamWorld* sw, int32_t cx, int32_t cz) {
    for (uint32_t i = 0u; i < sw->slot_capacity; ++i) {
        if (sw->slot_used[i] && sw->slots[i].cell_x == cx && sw->slots[i].cell_z == cz) {
            return (int)i;
        }
    }
    return -1;
}

static int find_free_or_lru_slot(SageStreamWorld* sw, int32_t fcx, int32_t fcz) {
    for (uint32_t i = 0u; i < sw->cfg.max_resident_cells; ++i) {
        if (!sw->slot_used[i]) return (int)i;
    }
    /* Evict farthest / oldest resident cell */
    int best = -1;
    int32_t best_dist2 = -1;
    uint64_t best_frame = UINT64_MAX;
    for (uint32_t i = 0u; i < sw->cfg.max_resident_cells; ++i) {
        int32_t dx = sw->slots[i].cell_x - fcx;
        int32_t dz = sw->slots[i].cell_z - fcz;
        int32_t d2 = dx * dx + dz * dz;
        if (d2 > best_dist2 || (d2 == best_dist2 && sw->slots[i].last_used_frame < best_frame)) {
            best_dist2 = d2;
            best_frame = sw->slots[i].last_used_frame;
            best = (int)i;
        }
    }
    if (best >= 0) evict_slot(sw, (uint32_t)best);
    return best;
}

static void commit_prepared_cell(SageStreamWorld* sw, CellPrepJob* job, uint32_t slot_idx) {
    SageWorldCell* dst = &sw->slots[slot_idx];
    *dst = job->prepared;
    dst->state = SAGE_CELL_RESIDENT;
    dst->last_used_frame = sw->frame_counter;
    sw->slot_used[slot_idx] = 1;

    /* Mount optional nested SAGEPAK2 sub-pack if present in mounted pack (e.g. subpacks/cell_0_0.sagepack) */
    if (sw->cfg.assets) {
        char spath[64];
        snprintf(spath, sizeof(spath), "subpacks/cell_%d_%d.sagepack", dst->cell_x, dst->cell_z);
        if (sage_asset_mount_subpack(sw->cfg.assets, spath) == SAGE_OK) {
            dst->subpack_mounted = 1;
            sw->stats.subpacks_mounted++;
        }
    }

    /* M24: mount a probe brick travelling in the cell sub-pack. */
    if (sw->cfg.assets && dst->subpack_mounted) {
        char ppath[64];
        SageAssetHandle ph = 0;
        snprintf(ppath, sizeof(ppath), "probes/cell_%d_%d", dst->cell_x, dst->cell_z);
        if (sage_asset_load(sw->cfg.assets, ppath, SAGE_ASSET_PROBE, &ph) == SAGE_OK) {
            SageProbeAssetView pv;
            if (sage_asset_get_probe(sw->cfg.assets, ph, &pv) == SAGE_OK) {
                SageProbeVolume* vol = NULL;
                if (sage_probe_volume_from_asset(&pv, &sw->allocator, &vol) == SAGE_OK) {
                    uint64_t pb = probe_volume_ram_bytes(vol);
                    dst->probe_volume = vol;
                    dst->owns_probe = 1;
                    dst->ram_bytes += pb;
                    sw->stats.ram_used_bytes += pb;
                    if (sw->stats.ram_used_bytes > sw->stats.ram_peak_bytes) {
                        sw->stats.ram_peak_bytes = sw->stats.ram_used_bytes;
                    }
                    sw->stats.probe_volumes_active++;
                }
            }
            sage_asset_release(sw->cfg.assets, ph);
        }
    }

    /* Upload terrain mesh to sage_render3d if active */
    if (sw->cfg.render3d && job->mesh_verts && job->mesh_inds) {
        SageMeshAssetView mv;
        memset(&mv, 0, sizeof(mv));
        mv.vertex_count = job->mesh_vcount;
        mv.index_count = job->mesh_icount;
        mv.vertices = job->mesh_verts;
        mv.indices = job->mesh_inds;
        float half = sw->cfg.cell_size_m * 0.5f;
        mv.aabb_min[0] = -half; mv.aabb_min[1] = dst->terrain.min_height_m; mv.aabb_min[2] = -half;
        mv.aabb_max[0] =  half; mv.aabb_max[1] = dst->terrain.max_height_m; mv.aabb_max[2] =  half;
        (void)sage_r3d_mesh_create_from_view(sw->cfg.render3d, &mv, &dst->terrain.render_mesh);
    }

    /* Baked-data provider fills the cell from its mounted sub-pack (main thread). */
    if (sw->cell_provider) {
        (void)sw->cell_provider(sw, dst, sw->cell_provider_ud);
    }

    /* Spawn matching Jolt / Bullet3 static heightfield physics tile */
    if (sw->cfg.enable_physics_tiles && sw->cfg.physics && sw->cfg.ecs_world &&
        dst->terrain.grid_size >= 2u) {
        SageEntity e = sage_ecs_entity_create(sw->cfg.ecs_world);
        if (e != SAGE_NULL_ENTITY) {
            SageTransform tf;
            sage_transform_identity(&tf);
            tf.position_m[0] = dst->terrain.origin_x + sw->cfg.cell_size_m * 0.5f;
            tf.position_m[1] = 0.0f;
            tf.position_m[2] = dst->terrain.origin_z + sw->cfg.cell_size_m * 0.5f;
            SagePhysicsBody pb;
            memset(&pb, 0, sizeof(pb));
            pb.shape = SAGE_PHYSICS_SHAPE_HEIGHTFIELD;
            pb.flags = SAGE_PHYSICS_BODY_STATIC;
            pb.collision_layer = SAGE_PHYS_LAYER_STATIC;
            pb.collision_mask = SAGE_PHYS_MASK_ALL;
            pb.friction = 0.88f;
            pb.material_tag = 10u;
            (void)sage_ecs_transform_set(sw->cfg.ecs_world, e, &tf);
            (void)sage_ecs_physics_body_set(sw->cfg.ecs_world, e, &pb);
            float sample_step = sw->cfg.cell_size_m / (float)(dst->terrain.grid_size - 1u);
            if (sage_phys_body_add_heightfield(sw->cfg.physics, e,
                                               dst->terrain.heights,
                                               dst->terrain.grid_size,
                                               sample_step, 1.0f) == SAGE_OK) {
                dst->terrain.physics_entity = e;
                sw->stats.physics_tiles_active++;
            } else {
                (void)sage_ecs_entity_destroy(sw->cfg.ecs_world, e);
            }
        }
    }

    sw->stats.resident_cells++;
    sw->stats.total_loads_completed++;
    if (dst->has_sdf) sw->stats.sdf_bricks_active++;
    sw->stats.ram_used_bytes += dst->ram_bytes;
    sw->stats.vram_used_bytes += dst->vram_bytes;
    if (sw->stats.ram_used_bytes > sw->stats.ram_peak_bytes) {
        sw->stats.ram_peak_bytes = sw->stats.ram_used_bytes;
    }
    if (sw->stats.vram_used_bytes > sw->stats.vram_peak_bytes) {
        sw->stats.vram_peak_bytes = sw->stats.vram_used_bytes;
    }
}

static void init_job(SageStreamWorld* sw, CellPrepJob* job, int32_t cx, int32_t cz) {
    memset(job, 0, sizeof(*job));
    job->cell_x = cx;
    job->cell_z = cz;
    job->cell_size_m = sw->cfg.cell_size_m;
    job->world_seed = sw->cfg.world_seed;
    job->build_sdf = sw->cfg.enable_cell_sdf;
    job->use_provider = (sw->cell_provider != NULL) ? 1 : 0;
    job->allocator = sw->allocator;
}

static SageCellProp* slot_props(SageStreamWorld* sw, uint32_t idx, uint32_t* out_count) {
    SlotProps* sp = &sw->slot_props[idx];
    if (sp->props) {
        *out_count = sp->count;
        return sp->props;
    }
    *out_count = sw->slots[idx].prop_count;
    return sw->slots[idx].props;
}

static SageResult prepare_task(const SageTaskContext* ctx, void* user) {
    AsyncPrep* a = (AsyncPrep*)user;
    if (sage_jobs_task_cancelled(ctx)) return SAGE_ERR_CANCELLED;
    prepare_cell_data(&a->job);
    return SAGE_OK;
}

static int in_flight_index(const SageStreamWorld* sw, int32_t cx, int32_t cz) {
    for (uint32_t i = 0u; i < sw->async_capacity; ++i) {
        const AsyncPrep* a = &sw->async[i];
        if (a->state != ASYNC_FREE && a->job.cell_x == cx && a->job.cell_z == cz) return (int)i;
    }
    return -1;
}

/*
 * M32 asynchronous streaming: cancel preparation the focus has moved away
 * from, collect finished preparation, commit at most max_commits_per_frame
 * cells on this (main) thread nearest first, then submit missing cells as
 * background tasks nearest first until the in-flight budget or the
 * scheduler's task table is full.
 */
static void stream_update_async(SageStreamWorld* sw, int32_t fcx, int32_t fcz,
                                const PendingCoord* missing, uint32_t missing_count) {
    SageJobPool* pool = sw->cfg.job_pool;
    int32_t evict_r = sw->cfg.load_radius_cells + 1;
    int32_t near_r = (int32_t)sw->async_cfg.near_radius_cells;
    uint32_t committed = 0u, pending = 0u;

    for (uint32_t i = 0u; i < sw->async_capacity; ++i) {
        AsyncPrep* a = &sw->async[i];
        int32_t dx, dz;
        if (a->state == ASYNC_FREE) continue;
        dx = a->job.cell_x - fcx;
        dz = a->job.cell_z - fcz;
        a->dist2 = dx * dx + dz * dz;
        if (abs(dx) > evict_r || abs(dz) > evict_r) {
            if (a->state == ASYNC_IN_FLIGHT) {
                (void)sage_jobs_task_cancel(pool, a->task);
                sw->async_stats.cancel_requests++;
            } else {
                discard_job(sw, &a->job);
                a->state = ASYNC_FREE;
                sw->async_stats.discarded++;
                continue;
            }
        }
        if (a->state == ASYNC_IN_FLIGHT) {
            SageResult result = SAGE_OK;
            if (sage_jobs_task_poll(pool, a->task, &result) == SAGE_OK) {
                if (result == SAGE_OK && a->job.valid && abs(dx) <= evict_r && abs(dz) <= evict_r) {
                    a->state = ASYNC_READY;
                } else {
                    discard_job(sw, &a->job);
                    a->state = ASYNC_FREE;
                    if (result == SAGE_ERR_CANCELLED) sw->async_stats.cancelled++;
                    else sw->async_stats.discarded++;
                }
            }
        }
    }

    while (committed < sw->cfg.max_commits_per_frame) {
        int best = -1;
        for (uint32_t i = 0u; i < sw->async_capacity; ++i) {
            if (sw->async[i].state == ASYNC_READY &&
                (best < 0 || sw->async[i].dist2 < sw->async[best].dist2))
                best = (int)i;
        }
        if (best < 0) break;
        {
            AsyncPrep* a = &sw->async[best];
            if (find_slot_index(sw, a->job.cell_x, a->job.cell_z) < 0) {
                int slot = find_free_or_lru_slot(sw, fcx, fcz);
                if (slot >= 0) {
                    commit_prepared_cell(sw, &a->job, (uint32_t)slot);
                    a->job.prepared.has_sdf = 0; /* Ownership moved to the slot */
                    committed++;
                    sw->async_stats.committed++;
                } else {
                    sw->async_stats.discarded++;
                }
            } else {
                sw->async_stats.discarded++;
            }
            discard_job(sw, &a->job);
            a->state = ASYNC_FREE;
        }
    }

    for (uint32_t m = 0u; m < missing_count; ++m) {
        const PendingCoord* c = &missing[m];
        int free_index = -1;
        SageTaskDesc d;
        AsyncPrep* a;
        if (find_slot_index(sw, c->cx, c->cz) >= 0 || in_flight_index(sw, c->cx, c->cz) >= 0) {
            pending++;
            continue;
        }
        for (uint32_t i = 0u; i < sw->async_capacity; ++i) {
            if (sw->async[i].state == ASYNC_FREE) {
                free_index = (int)i;
                break;
            }
        }
        if (free_index < 0) {
            pending++;
            continue;
        }
        a = &sw->async[free_index];
        init_job(sw, &a->job, c->cx, c->cz);
        memset(&d, 0, sizeof(d));
        d.struct_size = (uint32_t)sizeof(d);
        d.priority = (abs(c->cx - fcx) <= near_r && abs(c->cz - fcz) <= near_r)
                         ? sw->async_cfg.near_priority : sw->async_cfg.far_priority;
        d.function = prepare_task;
        d.user_data = a;
        d.name = "stream.prepare";
        if (sage_jobs_submit(pool, &d, &a->task) != SAGE_OK) {
            sw->async_stats.rejected++;
            pending++;
            break; /* Scheduler full: back off until next update */
        }
        a->state = ASYNC_IN_FLIGHT;
        a->dist2 = c->dist2;
        sw->async_stats.submitted++;
        pending++;
    }
    sw->stats.loading_cells = pending;
}

SageResult sage_stream_enable_async(SageStreamWorld* sw, const SageStreamAsyncConfig* config) {
    SageStreamAsyncConfig c;
    if (!sw || !sw->cfg.job_pool) return SAGE_ERR_ARGUMENT;
    if (sw->async) return SAGE_ERR_BUSY;
    memset(&c, 0, sizeof(c));
    c.struct_size = (uint32_t)sizeof(c);
    c.near_radius_cells = 1u;
    c.near_priority = SAGE_TASK_PRIORITY_NORMAL;
    c.far_priority = SAGE_TASK_PRIORITY_LOW;
    if (config) {
        if (config->struct_size < sizeof(SageStreamAsyncConfig) ||
            config->near_priority >= SAGE_TASK_PRIORITY_COUNT ||
            config->far_priority >= SAGE_TASK_PRIORITY_COUNT)
            return SAGE_ERR_ARGUMENT;
        c = *config;
    }
    if (!c.max_in_flight) c.max_in_flight = 4u * sw->cfg.max_commits_per_frame;
    if (c.max_in_flight > sw->missing_capacity) c.max_in_flight = sw->missing_capacity;
    sw->async = (AsyncPrep*)sage_calloc(&sw->allocator, c.max_in_flight, sizeof(*sw->async));
    if (!sw->async) return SAGE_ERR_NOMEM;
    sw->async_capacity = c.max_in_flight;
    sw->async_cfg = c;
    memset(&sw->async_stats, 0, sizeof(sw->async_stats));
    sw->async_stats.struct_size = (uint32_t)sizeof(sw->async_stats);
    return SAGE_OK;
}

SageResult sage_stream_get_async_stats(const SageStreamWorld* sw, SageStreamAsyncStats* out) {
    SageStreamAsyncStats st;
    uint32_t size;
    if (!sw || !out || out->struct_size < sizeof(uint32_t)) return SAGE_ERR_ARGUMENT;
    st = sw->async_stats;
    st.struct_size = (uint32_t)sizeof(st);
    st.in_flight = 0u;
    st.ready = 0u;
    for (uint32_t i = 0u; i < sw->async_capacity; ++i) {
        if (sw->async[i].state == ASYNC_IN_FLIGHT) st.in_flight++;
        else if (sw->async[i].state == ASYNC_READY) st.ready++;
    }
    size = out->struct_size < sizeof(st) ? out->struct_size : (uint32_t)sizeof(st);
    memcpy(out, &st, size);
    out->struct_size = size;
    return SAGE_OK;
}

SageResult sage_stream_cell_append_prop(SageStreamWorld* sw, SageWorldCell* cell,
                                        const SageCellProp* prop) {
    uint32_t idx;
    SlotProps* sp;
    if (!sw || !cell || !prop || cell < sw->slots || cell >= sw->slots + sw->slot_capacity)
        return SAGE_ERR_ARGUMENT;
    idx = (uint32_t)(cell - sw->slots);
    sp = &sw->slot_props[idx];
    if (!sp->props && cell->prop_count < SAGE_STREAM_MAX_CELL_PROPS) {
        cell->props[cell->prop_count++] = *prop;
        return SAGE_OK;
    }
    if (sp->count >= SAGE_STREAM_CELL_PROPS_LIMIT) return SAGE_ERR_LIMIT;
    if (!sp->props || sp->count == sp->capacity) {
        uint32_t cap = sp->capacity ? sp->capacity * 2u : 2u * SAGE_STREAM_MAX_CELL_PROPS;
        SageCellProp* grown = (SageCellProp*)sage_realloc(&sw->allocator, sp->props,
                                                          (size_t)cap * sizeof(*grown));
        if (!grown) return SAGE_ERR_NOMEM;
        if (!sp->props) {
            memcpy(grown, cell->props, (size_t)cell->prop_count * sizeof(*grown));
            sp->count = cell->prop_count;
        }
        sp->props = grown;
        sp->capacity = cap;
    }
    sp->props[sp->count++] = *prop;
    return SAGE_OK;
}

const SageCellProp* sage_stream_cell_props(const SageStreamWorld* sw, const SageWorldCell* cell,
                                           uint32_t* out_count) {
    uint32_t idx;
    if (out_count) *out_count = 0u;
    if (!sw || !cell || !out_count || cell < sw->slots || cell >= sw->slots + sw->slot_capacity)
        return NULL;
    idx = (uint32_t)(cell - sw->slots);
    return slot_props((SageStreamWorld*)sw, idx, out_count);
}

void sage_stream_update(SageStreamWorld* sw,
                        const float focus_pos[3],
                        const float focus_vel[3],
                        float dt_seconds) {
    uint64_t t0 = sw_now_ns();
    (void)dt_seconds;
    if (!sw || !focus_pos) return;
    sw->frame_counter++;

    /* Predictive focus point along camera/vehicle velocity */
    float px = focus_pos[0] + (focus_vel ? focus_vel[0] * sw->cfg.lookahead_seconds : 0.0f);
    float pz = focus_pos[2] + (focus_vel ? focus_vel[2] * sw->cfg.lookahead_seconds : 0.0f);
    int32_t fcx = (int32_t)floorf(px / sw->cfg.cell_size_m);
    int32_t fcz = (int32_t)floorf(pz / sw->cfg.cell_size_m);
    sw->stats.focus_cell_x = fcx;
    sw->stats.focus_cell_z = fcz;

    /* 1. Evict out-of-range cells (beyond load_radius + 1) to keep memory flat! */
    int32_t evict_r = sw->cfg.load_radius_cells + 1;
    for (uint32_t i = 0u; i < sw->slot_capacity; ++i) {
        if (!sw->slot_used[i]) continue;
        int32_t dx = abs(sw->slots[i].cell_x - fcx);
        int32_t dz = abs(sw->slots[i].cell_z - fcz);
        if (dx > evict_r || dz > evict_r) {
            evict_slot(sw, i);
        }
    }

    /* 2. Collect missing cells inside load_radius, sorted closest-first */
    int32_t r = sw->cfg.load_radius_cells;
    PendingCoord* missing = sw->missing;
    uint32_t missing_count = 0u;

    for (int32_t dz = -r; dz <= r; ++dz) {
        for (int32_t dx = -r; dx <= r; ++dx) {
            int32_t cx = fcx + dx;
            int32_t cz = fcz + dz;
            int slot = find_slot_index(sw, cx, cz);
            if (slot >= 0) {
                sw->slots[slot].last_used_frame = sw->frame_counter;
            } else if (missing_count < sw->missing_capacity) {
                missing[missing_count].cx = cx;
                missing[missing_count].cz = cz;
                missing[missing_count].dist2 = dx * dx + dz * dz;
                missing_count++;
            }
        }
    }

    /* Insertion sort by dist2; stable, so ties keep scan order */
    for (uint32_t i = 1u; i < missing_count; ++i) {
        PendingCoord key = missing[i];
        int j = (int)i - 1;
        while (j >= 0 && missing[j].dist2 > key.dist2) {
            missing[j + 1] = missing[j];
            j--;
        }
        missing[j + 1] = key;
    }

    /* 3. Prepare cells: background tasks when async is enabled, otherwise up
     *    to max_commits_per_frame cells in parallel within this call. */
    if (sw->async) {
        stream_update_async(sw, fcx, fcz, missing, missing_count);
    } else {
        uint32_t to_load = missing_count;
        if (to_load > sw->cfg.max_commits_per_frame) to_load = sw->cfg.max_commits_per_frame;
        sw->stats.loading_cells = (missing_count > to_load) ? (missing_count - to_load) : 0u;

        if (to_load > 0u) {
            CellPrepJob* jobs = sw->sync_jobs;
            for (uint32_t i = 0u; i < to_load; ++i) init_job(sw, &jobs[i], missing[i].cx, missing[i].cz);
            if (sw->cfg.job_pool && to_load > 1u) {
                sage_jobs_parallel_for(sw->cfg.job_pool, to_load, 1u, prepare_jobs_parallel, jobs);
            } else {
                prepare_jobs_parallel(0u, to_load, 0u, jobs);
            }

            for (uint32_t i = 0u; i < to_load; ++i) {
                if (jobs[i].valid) {
                    int slot = find_free_or_lru_slot(sw, fcx, fcz);
                    if (slot >= 0) {
                        commit_prepared_cell(sw, &jobs[i], (uint32_t)slot);
                    } else if (jobs[i].prepared.has_sdf) {
                        sage_rt_sdf_destroy(&jobs[i].prepared.sdf);
                    }
                }
                sage_free(&sw->allocator, jobs[i].mesh_verts);
                sage_free(&sw->allocator, jobs[i].mesh_inds);
                jobs[i].mesh_verts = NULL;
                jobs[i].mesh_inds = NULL;
            }
        }
    }

    /* 4. Enforce strict RAM/VRAM ceilings & auto-step SAGETEX1 mip_bias */
    while ((sw->stats.ram_used_bytes > sw->cfg.ram_budget_bytes ||
            sw->stats.vram_used_bytes > sw->cfg.vram_budget_bytes) &&
           sw->stats.resident_cells > 1u) {
        int lru = find_free_or_lru_slot(sw, fcx, fcz);
        if (lru < 0) break;
        if (sw->slot_used[lru]) evict_slot(sw, (uint32_t)lru);
        else break;
    }

    if (sw->cfg.assets && sw->cfg.vram_budget_bytes > 0u) {
        float util = (float)sw->stats.vram_used_bytes / (float)sw->cfg.vram_budget_bytes;
        uint32_t bias = (util > 0.90f) ? 2u : ((util > 0.70f) ? 1u : 0u);
        sage_asset_set_texture_mip_bias(sw->cfg.assets, bias);
        sw->stats.asset_mip_bias = bias;
    }

    uint64_t t1 = sw_now_ns();
    double ms = (double)(t1 - t0) / 1e6;
    sw->stats.last_update_ms = ms;
    if (ms > sw->stats.max_update_ms) sw->stats.max_update_ms = ms;
}

void sage_stream_submit_render3d(SageStreamWorld* sw,
                                 SageRender3D* r3d,
                                 SageMesh3D prop_lod_meshes[3],
                                 SageMesh3D hlod_mesh,
                                 SageStreamCuller* culler,
                                 const SageMloVisibility* mlo_vis) {
    if (!sw || !r3d || !culler) return;
    sw->stats.hlod_cells_drawn = 0u;

    /* If camera is inside a windowless MLO room with exterior hidden, skip exterior world! */
    if (mlo_vis && !mlo_vis->exterior_visible) {
        culler->portal_culled += sw->stats.resident_cells;
        return;
    }

    /* Pass 1: Register large nearby building props as software Hi-Z occluders */
    for (uint32_t i = 0u; i < sw->slot_capacity; ++i) {
        if (!sw->slot_used[i]) continue;
        uint32_t prop_count = 0u;
        const SageCellProp* props = slot_props(sw, i, &prop_count);
        for (uint32_t p = 0u; p < prop_count; ++p) {
            const SageCellProp* pr = &props[p];
            if (!pr->is_occluder) continue;
            float mn[3] = { pr->pos[0] - pr->scale[0]*0.5f, pr->pos[1] - pr->scale[1]*0.5f, pr->pos[2] - pr->scale[2]*0.5f };
            float mx[3] = { pr->pos[0] + pr->scale[0]*0.5f, pr->pos[1] + pr->scale[1]*0.5f, pr->pos[2] + pr->scale[2]*0.5f };
            sage_culler_add_occluder_aabb(culler, mn, mx);
        }
    }

    /* Pass 2: Submit visible resident terrain tiles & LOD0..LOD2 props */
    for (uint32_t i = 0u; i < sw->slot_capacity; ++i) {
        if (!sw->slot_used[i]) continue;
        SageWorldCell* cell = &sw->slots[i];
        float cmin[3] = { cell->terrain.origin_x, cell->terrain.min_height_m - 1.0f, cell->terrain.origin_z };
        float cmax[3] = { cell->terrain.origin_x + sw->cfg.cell_size_m,
                          cell->terrain.max_height_m + 24.0f,
                          cell->terrain.origin_z + sw->cfg.cell_size_m };
        if (!sage_culler_test_aabb(culler, cmin, cmax)) continue;

        if (cell->terrain.render_mesh != 0u) {
            SageTransform tf;
            sage_transform_identity(&tf);
            tf.position_m[0] = cell->terrain.origin_x + sw->cfg.cell_size_m * 0.5f;
            tf.position_m[2] = cell->terrain.origin_z + sw->cfg.cell_size_m * 0.5f;
            SageMaterial3D mat = sage_r3d_material_default();
            if (cell->terrain.albedo_tex != 0u) {
                /* Baked cell splat/albedo texture (provider-installed). */
                mat.albedo_tex = cell->terrain.albedo_tex;
                mat.base_color[0] = cell->terrain.base_color[0];
                mat.base_color[1] = cell->terrain.base_color[1];
                mat.base_color[2] = cell->terrain.base_color[2];
            } else {
                /* Tint terrain subtly by dominant cell elevation/splat blend */
                float avg_h = 0.5f * (cell->terrain.min_height_m + cell->terrain.max_height_m);
                float snow = avg_h > 12.0f ? 0.35f : 0.0f;
                mat.base_color[0] = 0.34f + snow;
                mat.base_color[1] = 0.48f + snow * 0.8f;
                mat.base_color[2] = 0.28f + snow * 1.1f;
            }
            mat.roughness = 0.86f;
            (void)sage_r3d_submit_mesh(r3d, cell->terrain.render_mesh, &tf, &mat, 0);
        }

        uint32_t prop_count = 0u;
        SageCellProp* props = slot_props(sw, i, &prop_count);
        for (uint32_t p = 0u; p < prop_count; ++p) {
            SageCellProp* pr = &props[p];
            float mn[3] = { pr->pos[0] - pr->scale[0]*0.5f, pr->pos[1] - pr->scale[1]*0.5f, pr->pos[2] - pr->scale[2]*0.5f };
            float mx[3] = { pr->pos[0] + pr->scale[0]*0.5f, pr->pos[1] + pr->scale[1]*0.5f, pr->pos[2] + pr->scale[2]*0.5f };
            if (!sage_culler_test_aabb(culler, mn, mx)) continue;

            float dx = pr->pos[0] - culler->cam_pos[0];
            float dy = pr->pos[1] - culler->cam_pos[1];
            float dz = pr->pos[2] - culler->cam_pos[2];
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            SageLodTier tier = sage_stream_select_lod(dist, pr->bounding_radius_m, pr->last_lod);
            pr->last_lod = tier;
            if (tier >= SAGE_LOD_HLOD_IMPOSTER) continue;

            SageMesh3D mesh = prop_lod_meshes[tier] ? prop_lod_meshes[tier] : prop_lod_meshes[0];
            if (mesh == 0u) continue;
            SageTransform tf;
            sage_transform_identity(&tf);
            memcpy(tf.position_m, pr->pos, sizeof(float) * 3u);
            memcpy(tf.scale, pr->scale, sizeof(float) * 3u);
            tf.rotation_xyzw[1] = sinf(pr->yaw_rad * 0.5f);
            tf.rotation_xyzw[3] = cosf(pr->yaw_rad * 0.5f);
            SageMaterial3D mat = sage_r3d_material_default();
            memcpy(mat.base_color, pr->color_rgb, sizeof(float) * 3u);
            mat.roughness = 0.72f;
            (void)sage_r3d_submit_mesh(r3d, mesh, &tf, &mat, (tier == SAGE_LOD_0) ? 1 : 0);
        }
    }

    /* Pass 3: Submit distant HLOD/imposter clusters for the unloaded horizon ring */
    if (hlod_mesh != 0u && sw->cfg.hlod_radius_cells > sw->cfg.load_radius_cells) {
        int32_t hr = sw->cfg.hlod_radius_cells;
        int32_t fcx = sw->stats.focus_cell_x;
        int32_t fcz = sw->stats.focus_cell_z;
        for (int32_t dz = -hr; dz <= hr; ++dz) {
            for (int32_t dx = -hr; dx <= hr; ++dx) {
                int32_t cx = fcx + dx;
                int32_t cz = fcz + dz;
                if (find_slot_index(sw, cx, cz) >= 0) continue; /* already resident! */
                float ox = (float)cx * sw->cfg.cell_size_m;
                float oz = (float)cz * sw->cfg.cell_size_m;
                float h_mid = sw->hlod_height_fn
                                  ? sw->hlod_height_fn(cx, cz, sw->hlod_height_ud)
                                  : sage_terrain_sample_height(ox + sw->cfg.cell_size_m * 0.5f,
                                                               oz + sw->cfg.cell_size_m * 0.5f,
                                                               sw->cfg.world_seed);
                if (isnan(h_mid)) continue; /* baked world: no data for this cell */
                float mn[3] = { ox, h_mid - 6.0f, oz };
                float mx[3] = { ox + sw->cfg.cell_size_m, h_mid + 10.0f, oz + sw->cfg.cell_size_m };
                if (!sage_culler_test_aabb(culler, mn, mx)) continue;

                SageTransform tf;
                sage_transform_identity(&tf);
                tf.position_m[0] = ox + sw->cfg.cell_size_m * 0.5f;
                tf.position_m[1] = h_mid - 2.0f;
                tf.position_m[2] = oz + sw->cfg.cell_size_m * 0.5f;
                tf.scale[0] = sw->cfg.cell_size_m * 0.98f;
                tf.scale[1] = 8.0f;
                tf.scale[2] = sw->cfg.cell_size_m * 0.98f;
                SageMaterial3D mat = sage_r3d_material_default();
                mat.base_color[0] = 0.42f; mat.base_color[1] = 0.50f; mat.base_color[2] = 0.44f;
                mat.roughness = 0.92f;
                (void)sage_r3d_submit_mesh(r3d, hlod_mesh, &tf, &mat, 0);
                sw->stats.hlod_cells_drawn++;
            }
        }
    }
}

SageResult sage_stream_attach_cell_probe(SageStreamWorld* sw,
                                         int32_t cell_x,
                                         int32_t cell_z,
                                         SageProbeVolume* volume,
                                         int32_t take_ownership) {
    int slot;
    SageWorldCell* c;
    if (!sw || !volume) return SAGE_ERR_ARGUMENT;
    slot = find_slot_index(sw, cell_x, cell_z);
    if (slot < 0) return SAGE_ERR_NOT_FOUND;
    c = &sw->slots[slot];
    if (c->probe_volume) {
        if (c->owns_probe) {
            uint64_t pb = probe_volume_ram_bytes(c->probe_volume);
            sage_probe_volume_destroy(c->probe_volume);
            if (sw->stats.ram_used_bytes >= pb) sw->stats.ram_used_bytes -= pb;
            else sw->stats.ram_used_bytes = 0u;
        }
        c->probe_volume = NULL;
        c->owns_probe = 0;
        if (sw->stats.probe_volumes_active > 0u) sw->stats.probe_volumes_active--;
    }
    c->probe_volume = volume;
    c->owns_probe = take_ownership ? 1 : 0;
    if (take_ownership) {
        uint64_t pb = probe_volume_ram_bytes(volume);
        c->ram_bytes += pb;
        sw->stats.ram_used_bytes += pb;
        if (sw->stats.ram_used_bytes > sw->stats.ram_peak_bytes) {
            sw->stats.ram_peak_bytes = sw->stats.ram_used_bytes;
        }
    }
    sw->stats.probe_volumes_active++;
    return SAGE_OK;
}

const SageProbeVolume* sage_stream_find_probe_volume(const SageStreamWorld* sw,
                                                     const float pos[3]) {
    const SageProbeVolume* best = NULL;
    float best_d2 = 1e30f;
    if (!sw || !pos) return NULL;
    for (uint32_t i = 0u; i < sw->slot_capacity; ++i) {
        float d2 = 0.0f;
        if (!sw->slot_used[i] || !sw->slots[i].probe_volume) continue;
        if (probe_volume_contains_pos(sw->slots[i].probe_volume, pos, &d2)) {
            return sw->slots[i].probe_volume;
        }
        if (d2 < best_d2) {
            best_d2 = d2;
            best = sw->slots[i].probe_volume;
        }
    }
    if (best) {
        float r = sw->cfg.cell_size_m > 32.0f ? sw->cfg.cell_size_m : 32.0f;
        if (best_d2 <= r * r) return best;
    }
    return NULL;
}

void sage_stream_bind_probe_gi(SageStreamWorld* sw,
                               SageRender3D* r3d,
                               const float camera_pos[3],
                               const SageMloInterior* mlo,
                               const SageMloVisibility* mlo_vis) {
    const SageProbeVolume* vol = NULL;
    if (!sw || !r3d || !camera_pos) return;
    if (mlo && mlo_vis && mlo_vis->camera_room >= 0 && mlo->probe_volume) {
        vol = mlo->probe_volume;
    }
    if (!vol) vol = sage_stream_find_probe_volume(sw, camera_pos);
    if (vol) (void)sage_r3d_set_probe_volume(r3d, vol);
}

const SageWorldCell* sage_stream_find_cell(const SageStreamWorld* sw,
                                           int32_t cell_x,
                                           int32_t cell_z) {
    if (!sw) return NULL;
    int idx = find_slot_index(sw, cell_x, cell_z);
    return (idx >= 0) ? &sw->slots[idx] : NULL;
}

void sage_stream_get_stats(const SageStreamWorld* sw, SageStreamStats* out_stats) {
    if (!sw || !out_stats) return;
    *out_stats = sw->stats;
}

void sage_stream_set_cell_provider(SageStreamWorld* sw,
                                   SageStreamCellProviderFn provider,
                                   void* user_data) {
    if (!sw) return;
    sw->cell_provider = provider;
    sw->cell_provider_ud = user_data;
}

void sage_stream_set_hlod_height_fn(SageStreamWorld* sw,
                                    SageStreamHlodHeightFn fn,
                                    void* user_data) {
    if (!sw) return;
    sw->hlod_height_fn = fn;
    sw->hlod_height_ud = user_data;
}

/* M29 explicit main-thread lifecycle synchronization, after cell commits. */
SageResult sage_stream_sync_water(SageStreamWorld *sw,SageSweWorld *water,double surface) {
    SageSweConfig cfg;
    SageSweTileView tile;
    uint32_t i;
    if(!sw || !water || !isfinite(surface)) return SAGE_ERR_ARGUMENT;
    sage_swe_get_config(water,&cfg);
    if(fabs(cfg.dims[0]*cfg.cell_size_m-sw->cfg.cell_size_m)>1e-5 ||
       fabs(cfg.dims[1]*cfg.cell_size_m-sw->cfg.cell_size_m)>1e-5 ||
       cfg.origin_xz[0]!=0 || cfg.origin_xz[1]!=0) return SAGE_ERR_ARGUMENT;
    for(i=0;sage_swe_tile_at(water,i,&tile)==SAGE_OK;++i) {
        const SageWorldCell *cell=sage_stream_find_cell(sw,tile.tile_x,tile.tile_z);
        sage_swe_tile_set_active(water,tile.tile_x,tile.tile_z,cell && cell->state==SAGE_CELL_RESIDENT);
    }
    for(i=0;i<sw->slot_capacity;++i) if(sw->slot_used[i]) {
        const SageWorldCell *cell=&sw->slots[i];
        if(sage_swe_tile_view(water,cell->cell_x,cell->cell_z,&tile)==SAGE_ERR_NOT_FOUND) {
            SageResult result=sage_terrain_seed_water(&cell->terrain,water,surface);
            if(result!=SAGE_OK) return result;
        }
    }
    return SAGE_OK;
}
