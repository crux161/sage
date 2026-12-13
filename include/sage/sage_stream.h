/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M9 Open-World Streaming, LOD/HLOD, MLO Interiors & Terrain (sage_stream).
 *
 * Pure C99. Zero OS/stdio dependencies, KUMO/relibc safe:
 *   - Spatial multi-kilometer world grid streaming nested SAGEPAK2 sub-packs
 *     asynchronously via SageVfs + SageJobPool within strict RAM/VRAM caps
 *     (4 GB RK3588 / 128 MiB KUMO GPU session, auto SAGETEX1 mip_bias control)
 *   - SAGEMSH2 multi-tier LOD0..LOD2 + HLOD/imposter hierarchy with hysteresis
 *   - Per-cell SAGESDF1 coarse RT proxy chunks mounted/evicted with each cell
 *   - MLO-style interior rooms & portal occlusion volumes (exterior & room culling)
 *   - 6-plane frustum + 64x36 software Hi-Z occlusion culling
 *   - Heightfield terrain tiles with elevation/slope splat weights & matching
 *     Jolt/Bullet static heightfield physics colliders (sage_phys_body_add_heightfield)
 */
#ifndef SAGE_STREAM_H
#define SAGE_STREAM_H

#include <stddef.h>
#include <stdint.h>

#include "sage_asset.h"
#include "sage_ecs.h"
#include "sage_jobs.h"
#include "sage_phys.h"
#include "sage_platform.h"
#include "sage_render3d.h"
#include "sage_rt.h"
#include "sage_swe.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_STREAM_MAX_CELL_PROPS 16u      /* Inline SageWorldCell.props capacity */
#define SAGE_STREAM_MAX_RESIDENT_CELLS 49u  /* Pre-M32 resident ceiling (legacy) */
/* M32: resident cells are allocated per stream world up to this limit, the
 * load radius up to SAGE_STREAM_LOAD_RADIUS_LIMIT, and props per cell up to
 * SAGE_STREAM_CELL_PROPS_LIMIT through sage_stream_cell_append_prop(). */
#define SAGE_STREAM_ABI_VERSION 2u
#define SAGE_STREAM_RESIDENT_CELLS_LIMIT 4096u
#define SAGE_STREAM_LOAD_RADIUS_LIMIT 31
#define SAGE_STREAM_CELL_PROPS_LIMIT 65536u
#define SAGE_STREAM_MAX_MLO_ROOMS 16u
#define SAGE_STREAM_MAX_MLO_PORTALS 32u
#define SAGE_STREAM_TERRAIN_GRID 17u /* 17x17 samples per heightfield tile */

typedef enum SageCellState {
    SAGE_CELL_UNLOADED = 0,
    SAGE_CELL_LOADING = 1,
    SAGE_CELL_RESIDENT = 2
} SageCellState;

typedef enum SageLodTier {
    SAGE_LOD_0 = 0,             /* Near high-detail SAGEMSH2 LOD0 */
    SAGE_LOD_1 = 1,             /* Mid simplified SAGEMSH2 LOD1 */
    SAGE_LOD_2 = 2,             /* Far coarse SAGEMSH2 LOD2 */
    SAGE_LOD_HLOD_IMPOSTER = 3, /* Distant HLOD cluster / imposter */
    SAGE_LOD_CULLED = 4
} SageLodTier;

/* =========================================================================
 * MLO Interior Rooms & Portal Occlusion Volumes
 * =========================================================================*/
#define SAGE_MLO_EXTERIOR (-1)

typedef struct SageMloRoom {
    char name[32];
    float aabb_min[3];
    float aabb_max[3];
    uint32_t flags;
} SageMloRoom;

typedef struct SageMloPortal {
    int32_t room_a;       /* SAGE_MLO_EXTERIOR (-1) or room index 0..room_count-1 */
    int32_t room_b;       /* Adjacent room index */
    float corners[4][3];  /* Quad corners in world space */
    float normal[3];      /* Portal plane normal pointing from A -> B */
    float open_fraction;  /* 0 = closed door (fully occludes), 1 = fully open */
} SageMloPortal;

typedef struct SageMloInterior {
    char name[32];
    float outer_min[3];
    float outer_max[3];
    uint32_t room_count;
    SageMloRoom rooms[SAGE_STREAM_MAX_MLO_ROOMS];
    uint32_t portal_count;
    SageMloPortal portals[SAGE_STREAM_MAX_MLO_PORTALS];
    /* M24: optional probe volume travelling with this interior (borrowed). */
    SageProbeVolume* probe_volume;
} SageMloInterior;

typedef struct SageMloVisibility {
    int32_t camera_room;       /* SAGE_MLO_EXTERIOR (-1) if outdoors */
    int32_t exterior_visible;  /* 1 if exterior sky/world is visible from camera */
    uint32_t visible_room_mask;/* Bitmask of visible rooms (bit i = room i) */
    uint32_t portals_traversed;
} SageMloVisibility;

void sage_mlo_init(SageMloInterior* mlo, const char* name);
int32_t sage_mlo_add_room(SageMloInterior* mlo,
                          const char* name,
                          const float aabb_min[3],
                          const float aabb_max[3]);
int32_t sage_mlo_add_portal(SageMloInterior* mlo,
                            int32_t room_a,
                            int32_t room_b,
                            const float corners[4][3],
                            float open_fraction);
int32_t sage_mlo_find_room(const SageMloInterior* mlo, const float world_pos[3]);
/* M24: binds a borrowed SAGEPRB1 volume to an MLO interior; it is selected
 * while the camera is inside a room (sage_stream_bind_probe_gi). NULL clears. */
void sage_mlo_bind_probe(SageMloInterior* mlo, SageProbeVolume* volume);
void sage_mlo_evaluate_visibility(const SageMloInterior* mlo,
                                  const float cam_pos[3],
                                  const float frustum_planes[6][4],
                                  SageMloVisibility* out_vis);

/* =========================================================================
 * Frustum + 64x36 Software Hi-Z Occlusion Culler
 * =========================================================================*/
typedef struct SageStreamCuller {
    float view_proj[16];
    float frustum_planes[6][4];
    float cam_pos[3];
    float fov_y_rad;
    float depth_buf[64u * 36u]; /* Low-res software Hi-Z depth buffer (in [0, 1]) */
    uint32_t tested;
    uint32_t frustum_culled;
    uint32_t occlusion_culled;
    uint32_t portal_culled;
    uint32_t visible;
} SageStreamCuller;

void sage_culler_begin(SageStreamCuller* culler,
                       const SageCamera3D* cam,
                       float aspect);
/* Rasterizes an opaque occluder AABB (building/ridge) into the 64x36 depth buffer. */
void sage_culler_add_occluder_aabb(SageStreamCuller* culler,
                                   const float aabb_min[3],
                                   const float aabb_max[3]);
/* Returns 1 if AABB is visible (passes 6-plane frustum + Hi-Z occlusion), 0 if culled. */
int32_t sage_culler_test_aabb(SageStreamCuller* culler,
                              const float aabb_min[3],
                              const float aabb_max[3]);

/* Selects SAGEMSH2 LOD tier from camera distance & bounding radius with hysteresis. */
SageLodTier sage_stream_select_lod(float dist_m,
                                   float bounding_radius_m,
                                   SageLodTier prev_tier);

/* =========================================================================
 * Heightfield Terrain Tile & Splat Weights
 * =========================================================================*/
typedef struct SageTerrainTile {
    int32_t cell_x;
    int32_t cell_z;
    uint32_t grid_size; /* SAGE_STREAM_TERRAIN_GRID (17) */
    float cell_size_m;
    float origin_x;
    float origin_z;
    float min_height_m;
    float max_height_m;
    float heights[SAGE_STREAM_TERRAIN_GRID * SAGE_STREAM_TERRAIN_GRID];
    uint8_t splat_rgba[SAGE_STREAM_TERRAIN_GRID * SAGE_STREAM_TERRAIN_GRID * 4u]; /* grass,rock,sand,snow */
    SageEntity physics_entity;
    SageMesh3D render_mesh;
    /* Optional baked cell material (installed by a cell provider). When
     * albedo_tex != 0 the terrain is submitted textured with base_color as a
     * multiplicative tint; otherwise base_color is the flat tint (0 = auto).
     * The stream owns albedo_tex and destroys it on eviction. */
    SageTexture3D albedo_tex;
    float base_color[3];
} SageTerrainTile;

/* Deterministic world height query (continuous across cell borders, multi-km). */
float sage_terrain_sample_height(float world_x, float world_z, uint32_t world_seed);
/* Populates heightfield & elevation/slope splat weights for cell (cx, cz). */
void sage_terrain_build_tile(int32_t cell_x,
                             int32_t cell_z,
                             float cell_size_m,
                             uint32_t world_seed,
                             SageTerrainTile* out_tile);
/* M29: sample this M9 heightfield at SWE cell centers and seed a still lake.
 * SWE tile extent/origin must match the terrain tile. Caller controls residency
 * via sage_swe_tile_set_active when world cells stream in/out. */
SageResult sage_terrain_seed_water(const SageTerrainTile *tile, SageSweWorld *water,
                                   double surface_m);

/* Builds a renderable vertex/index mesh for `tile` (caller frees via sage_free). */
SageResult sage_terrain_build_mesh_data(const SageTerrainTile* tile,
                                        const SageAllocator* allocator,
                                        SageMeshVertex** out_vertices,
                                        uint32_t* out_vertex_count,
                                        uint32_t** out_indices,
                                        uint32_t* out_index_count);

/* =========================================================================
 * Open-World Streaming Grid (SageStreamWorld)
 * =========================================================================*/
typedef struct SageCellProp {
    float pos[3];
    float scale[3];
    float yaw_rad;
    float color_rgb[3];
    float bounding_radius_m;
    SageLodTier last_lod;
    int32_t is_occluder;
} SageCellProp;

typedef struct SageWorldCell {
    int32_t cell_x;
    int32_t cell_z;
    SageCellState state;
    uint64_t last_used_frame;
    uint64_t ram_bytes;
    uint64_t vram_bytes;
    int32_t subpack_mounted;
    SageTerrainTile terrain;
    uint32_t prop_count;
    SageCellProp props[SAGE_STREAM_MAX_CELL_PROPS];
    /* HLOD cluster proxy representing the entire cell at long range */
    float hlod_center[3];
    float hlod_scale[3];
    float hlod_color[3];
    /* Per-cell SAGESDF1 coarse RT proxy (mounted/evicted with cell) */
    int32_t has_sdf;
    SageRtSdfBrick sdf;
    /* M24: SAGEPRB1 probe brick travelling with the cell. Loaded from
     * "probes/cell_<x>_<z>" in the cell sub-pack or attached by the host.
     * `owns_probe` is 1 when the stream world owns the CPU volume. */
    SageProbeVolume* probe_volume;
    int32_t owns_probe;
} SageWorldCell;

typedef struct SageStreamConfig {
    float cell_size_m;            /* Default 128.0 m (16x16 = 2.05 km, 32x32 = 4.1 km) */
    int32_t load_radius_cells;    /* Default 2 (5x5 = 25 active cells around camera) */
    int32_t hlod_radius_cells;    /* Default 5 (distant HLOD ring beyond active cells) */
    uint32_t max_resident_cells;  /* Default 25; up to SAGE_STREAM_RESIDENT_CELLS_LIMIT (M32) */
    uint32_t max_commits_per_frame; /* Default 1 (eliminates frame-time hitches) */
    float lookahead_seconds;      /* Predictive velocity bias, default 1.25 s */
    uint64_t ram_budget_bytes;    /* Default 16 MiB cell data ceiling */
    uint64_t vram_budget_bytes;   /* Default 64 MiB streaming slice of 128 MiB session */
    uint32_t world_seed;
    int32_t enable_physics_tiles; /* 1 = attach/detach Jolt/Bullet heightfield tiles */
    int32_t enable_cell_sdf;      /* 1 = generate per-cell SAGESDF1 RT proxy */
    SageJobPool* job_pool;
    SageAssetManager* assets;     /* Optional: auto-mounts nested cell sub-packs & mip_bias */
    SageWorld* ecs_world;         /* Optional: required when enable_physics_tiles=1 */
    SagePhysicsWorld* physics;    /* Optional: required when enable_physics_tiles=1 */
    SageRender3D* render3d;       /* Optional: uploads/destroys terrain meshes */
} SageStreamConfig;

typedef struct SageStreamStats {
    int32_t focus_cell_x;
    int32_t focus_cell_z;
    uint32_t resident_cells;
    uint32_t loading_cells;
    uint32_t hlod_cells_drawn;
    uint32_t total_loads_completed;
    uint32_t total_evictions;
    uint32_t subpacks_mounted;
    uint32_t physics_tiles_active;
    uint32_t sdf_bricks_active;
    uint32_t probe_volumes_active;
    uint32_t asset_mip_bias;
    uint64_t ram_used_bytes;
    uint64_t ram_peak_bytes;
    uint64_t vram_used_bytes;
    uint64_t vram_peak_bytes;
    double last_update_ms;
    double max_update_ms;
} SageStreamStats;

typedef struct SageStreamWorld SageStreamWorld;

SageStreamConfig sage_stream_config_default(void);
SageStreamWorld* sage_stream_create(const SageStreamConfig* config,
                                    const SageAllocator* allocator);
void sage_stream_destroy(SageStreamWorld* sw);

/* =========================================================================
 * M32 asynchronous preparation and unbounded cell props
 * =========================================================================*/
typedef struct SageStreamAsyncConfig {
    uint32_t struct_size;       /* sizeof(SageStreamAsyncConfig) */
    uint32_t max_in_flight;     /* Cells preparing or awaiting commit; 0 = 4 x max_commits */
    uint32_t near_radius_cells; /* Chebyshev radius that uses near_priority */
    uint32_t near_priority;     /* SageTaskPriority, default NORMAL */
    uint32_t far_priority;      /* Default LOW */
    uint32_t reserved;
} SageStreamAsyncConfig;

/*
 * Moves cell preparation onto config.job_pool as background tasks. Each
 * sage_stream_update() then cancels preparation the focus has left, commits
 * at most max_commits_per_frame finished cells on the calling thread (the
 * main-thread budget), nearest first, and submits missing cells nearest first
 * with near/far priorities until max_in_flight or the scheduler's task table
 * is reached (backpressure: the rest wait for a later update). Without it,
 * update prepares and commits synchronously as before. A cell provider still
 * runs on the calling thread at commit. Destroying the stream cancels and
 * waits for its preparation. Call once, before the first update.
 */
SageResult sage_stream_enable_async(SageStreamWorld* sw, const SageStreamAsyncConfig* config);

typedef struct SageStreamAsyncStats {
    uint32_t struct_size;
    uint32_t in_flight;     /* Preparing now */
    uint32_t ready;         /* Prepared, waiting for a commit budget */
    uint32_t reserved;
    uint64_t submitted;
    uint64_t committed;
    uint64_t cancel_requests;
    uint64_t cancelled;     /* Finished cancelled, without being committed */
    uint64_t discarded;     /* Prepared but out of range by commit time */
    uint64_t rejected;      /* Submissions refused by a full scheduler */
} SageStreamAsyncStats;
SageResult sage_stream_get_async_stats(const SageStreamWorld* sw, SageStreamAsyncStats* out);

/*
 * Appends a prop to a resident cell (normally from a cell provider). The first
 * SAGE_STREAM_MAX_CELL_PROPS props fill the inline array, so pre-M32 readers
 * of SageWorldCell.props keep working; later ones go to stream-owned storage
 * released with the cell. sage_stream_cell_props() returns every prop of the
 * cell (the inline array until it overflows).
 */
SageResult sage_stream_cell_append_prop(SageStreamWorld* sw, SageWorldCell* cell,
                                        const SageCellProp* prop);
const SageCellProp* sage_stream_cell_props(const SageStreamWorld* sw, const SageWorldCell* cell,
                                           uint32_t* out_count);

/* M29: call after stream_update to seed new terrain water, resume retained
 * tiles and suspend evicted cells. Never reseeds a retained tile. Solver tiles
 * must span one world cell with origin (0,0). Retained water is budgeted by
 * SageSweStats, separately from streaming render/physics residency. A full
 * retained-tile budget returns ERR_LIMIT after syncing the completed prefix;
 * the caller must provision a larger retained budget or partition the world.
 * No water or pending transfer is silently evicted. The host steps water. */
SageResult sage_stream_sync_water(SageStreamWorld *sw, SageSweWorld *water,
                                   double initial_surface_m);


/*
 * Streams cells around `focus_pos` (with predictive `focus_vel`), commits up to
 * `max_commits_per_frame` async-prepared cells, evicts distant cells to stay
 * flat within RAM/VRAM budgets, and updates SAGETEX1 mip_bias.
 */
void sage_stream_update(SageStreamWorld* sw,
                        const float focus_pos[3],
                        const float focus_vel[3],
                        float dt_seconds);

/*
 * Submits visible resident terrain tiles, LOD0..LOD2 props, and distant HLOD
 * cell proxies into `r3d` using `culler` (and optional `mlo_vis`).
 */
void sage_stream_submit_render3d(SageStreamWorld* sw,
                                 SageRender3D* r3d,
                                 SageMesh3D prop_lod_meshes[3],
                                 SageMesh3D hlod_mesh,
                                 SageStreamCuller* culler,
                                 const SageMloVisibility* mlo_vis);

/* M24: attaches a SAGEPRB1 volume to a resident cell. The volume (and its
 * GPU-side renderer upload) is released/evicted with the cell; take_ownership
 * transfers the CPU volume to the stream world. Replaces any existing volume. */
SageResult sage_stream_attach_cell_probe(SageStreamWorld* sw,
                                         int32_t cell_x,
                                         int32_t cell_z,
                                         SageProbeVolume* volume,
                                         int32_t take_ownership);
/* Nearest/containing resident probe volume for `pos` (borrowed), or NULL. */
const SageProbeVolume* sage_stream_find_probe_volume(const SageStreamWorld* sw,
                                                     const float pos[3]);
/* Binds the best probe volume for the camera: the MLO interior's volume when
 * indoors, else the nearest resident cell brick. Leaves the renderer unchanged
 * when no volume is resident. */
void sage_stream_bind_probe_gi(SageStreamWorld* sw,
                               SageRender3D* r3d,
                               const float camera_pos[3],
                               const SageMloInterior* mlo,
                               const SageMloVisibility* mlo_vis);

/* Returns borrowed pointer to resident cell (cx, cz), or NULL if not resident. */
const SageWorldCell* sage_stream_find_cell(const SageStreamWorld* sw,
                                           int32_t cell_x,
                                           int32_t cell_z);
void sage_stream_get_stats(const SageStreamWorld* sw, SageStreamStats* out_stats);

/* =========================================================================
 * Baked Cell Data Seams (data-driven worlds baked by host tools)
 * =========================================================================*/
/*
 * Optional per-cell baked-data provider. When set, procedural terrain/prop/
 * SDF generation is skipped and the provider is called on the main thread
 * during cell commit (after the nested `subpacks/cell_X_Z.sagepack` sub-pack
 * is mounted) to fill the cell from baked assets: terrain heights/splat,
 * render_mesh, albedo_tex, props and the HLOD proxy. The stream owns any
 * render_mesh / albedo_tex the provider installs and destroys them on
 * eviction; a provider replacing an existing handle must destroy the old one
 * itself. Returning 0 leaves the zero-initialized cell empty (no terrain).
 */
typedef int32_t (*SageStreamCellProviderFn)(SageStreamWorld* sw,
                                            SageWorldCell* cell,
                                            void* user_data);
void sage_stream_set_cell_provider(SageStreamWorld* sw,
                                   SageStreamCellProviderFn provider,
                                   void* user_data);

/*
 * Optional HLOD ring height source for baked worlds: replaces the procedural
 * sage_terrain_sample_height() query for non-resident cells in the HLOD pass.
 * Return NAN to omit a cell from the ring (e.g. outside the baked region).
 */
typedef float (*SageStreamHlodHeightFn)(int32_t cell_x, int32_t cell_z,
                                        void* user_data);
void sage_stream_set_hlod_height_fn(SageStreamWorld* sw,
                                    SageStreamHlodHeightFn fn,
                                    void* user_data);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SAGE_STREAM_H */
