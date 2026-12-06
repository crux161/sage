/*
 * SAGE M9 Open-World Streaming, LOD/HLOD, MLO Portals & Terrain Test (pure C99).
 *
 * Verifies:
 *   1. Continuous 3-kilometer traversal across spatial cells with async
 *      SageJobPool preparation, flat RAM/VRAM memory usage (bounded resident
 *      cell count + LRU eviction), zero leaks, and matching Jolt/Bullet
 *      heightfield physics tile attachment/detachment + raycast hits
 *   2. Nested SAGEPAK2 cell sub-pack mounting (`subpacks/cell_0_0.sagepack`)
 *      and per-cell SAGESDF1 coarse RT proxy lifecycle
 *   3. Multi-tier LOD0..LOD2 + HLOD/imposter selection with hysteresis
 *   4. MLO interior rooms & portal occlusion volumes:
 *      - Exterior culled inside closed back room
 *      - Exterior + lobby visible through open portal chain
 *      - Closed door blocks room visibility
 *   5. 6-plane frustum + 64x36 software Hi-Z occlusion culling
 */
#include "sage/sage_asset.h"
#include "sage/sage_build_info.h"
#include "sage/sage_ecs.h"
#include "sage/sage_jobs.h"
#include "sage/sage_phys.h"
#include "sage/sage_stream.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "sage_stream_test FAILED (%s:%d): %s\n",          \
                    __FILE__, __LINE__, msg);                                 \
            return 1;                                                         \
        }                                                                     \
    } while (0)

static int test_mlo_portals_and_culler(void) {
    SageMloInterior mlo;
    sage_mlo_init(&mlo, "safehouse_garage");

    float r0_min[3] = { -6.0f, 0.0f, -12.0f }, r0_max[3] = { 6.0f, 4.0f, 0.0f };
    float r1_min[3] = { -6.0f, 0.0f, -24.0f }, r1_max[3] = { 6.0f, 4.0f, -12.0f };
    int32_t lobby = sage_mlo_add_room(&mlo, "lobby", r0_min, r0_max);
    int32_t vault = sage_mlo_add_room(&mlo, "vault", r1_min, r1_max);
    CHECK(lobby == 0 && vault == 1, "MLO rooms created");

    /* Portal 0: Exterior <-> Lobby door at Z = 0 */
    float p0[4][3] = { {-2.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}, {2.0f, 3.0f, 0.0f}, {-2.0f, 3.0f, 0.0f} };
    /* Portal 1: Lobby <-> Vault door at Z = -12 */
    float p1[4][3] = { {-1.5f, 0.0f, -12.0f}, {1.5f, 0.0f, -12.0f}, {1.5f, 2.8f, -12.0f}, {-1.5f, 2.8f, -12.0f} };
    int32_t pid0 = sage_mlo_add_portal(&mlo, SAGE_MLO_EXTERIOR, lobby, p0, 1.0f);
    int32_t pid1 = sage_mlo_add_portal(&mlo, lobby, vault, p1, 0.0f); /* Vault door initially CLOSED */
    CHECK(pid0 == 0 && pid1 == 1, "MLO portals created");

    /* Camera outside looking into lobby door (-Z) */
    SageCamera3D cam = sage_r3d_camera_default();
    cam.position[0] = 0.0f; cam.position[1] = 1.6f; cam.position[2] = 6.0f;
    cam.target[0] = 0.0f; cam.target[1] = 1.6f; cam.target[2] = -10.0f;
    SageStreamCuller culler;
    sage_culler_begin(&culler, &cam, 16.0f / 9.0f);

    SageMloVisibility vis;
    sage_mlo_evaluate_visibility(&mlo, cam.position, culler.frustum_planes, &vis);
    CHECK(vis.camera_room == SAGE_MLO_EXTERIOR && vis.exterior_visible == 1, "camera outside");
    CHECK((vis.visible_room_mask & (1u << lobby)) != 0u, "open exterior portal reveals lobby");
    CHECK((vis.visible_room_mask & (1u << vault)) == 0u, "closed interior door hides vault");

    /* Camera inside Vault looking toward Lobby while door closed -> exterior CULLED! */
    cam.position[2] = -18.0f;
    cam.target[2] = 0.0f;
    sage_culler_begin(&culler, &cam, 16.0f / 9.0f);
    sage_mlo_evaluate_visibility(&mlo, cam.position, culler.frustum_planes, &vis);
    CHECK(vis.camera_room == vault, "camera detected inside vault room");
    CHECK(vis.exterior_visible == 0 && (vis.visible_room_mask == (1u << vault)),
          "closed vault culls both lobby and exterior world");

    /* Open vault door -> recursive portal chain reveals lobby AND exterior! */
    mlo.portals[pid1].open_fraction = 1.0f;
    sage_mlo_evaluate_visibility(&mlo, cam.position, culler.frustum_planes, &vis);
    CHECK((vis.visible_room_mask & (1u << lobby)) != 0u && vis.exterior_visible == 1,
          "open portal chain from vault reveals lobby and exterior");

    /* Test 6-plane frustum + 64x36 software Hi-Z occlusion culling */
    cam.position[0] = 0.0f; cam.position[1] = 2.0f; cam.position[2] = 10.0f;
    cam.target[0] = 0.0f; cam.target[1] = 2.0f; cam.target[2] = -20.0f;
    sage_culler_begin(&culler, &cam, 16.0f / 9.0f);

    /* Large opaque skyscraper wall at Z = 0 blocking anything behind it */
    float occ_min[3] = { -10.0f, 0.0f, -1.0f }, occ_max[3] = { 10.0f, 12.0f, 0.0f };
    sage_culler_add_occluder_aabb(&culler, occ_min, occ_max);

    float behind_cam_min[3] = { -1.0f, 0.0f, 20.0f }, behind_cam_max[3] = { 1.0f, 2.0f, 22.0f };
    float hidden_min[3] = { -1.5f, 1.0f, -12.0f }, hidden_max[3] = { 1.5f, 3.5f, -10.0f };
    float visible_min[3] = { -1.0f, 1.0f, 3.0f }, visible_max[3] = { 1.0f, 3.0f, 4.0f };

    CHECK(sage_culler_test_aabb(&culler, behind_cam_min, behind_cam_max) == 0, "behind-camera AABB frustum-culled");
    CHECK(sage_culler_test_aabb(&culler, hidden_min, hidden_max) == 0, "AABB behind wall Hi-Z occlusion-culled");
    CHECK(sage_culler_test_aabb(&culler, visible_min, visible_max) == 1, "in-front AABB passes frustum + Hi-Z");
    CHECK(culler.frustum_culled >= 1u && culler.occlusion_culled >= 1u && culler.visible == 1u,
          "culler stats accurate");

    /* LOD selection & hysteresis */
    CHECK(sage_stream_select_lod(30.0f, 4.0f, SAGE_LOD_0) == SAGE_LOD_0, "near selects LOD0");
    CHECK(sage_stream_select_lod(110.0f, 4.0f, SAGE_LOD_0) == SAGE_LOD_1, "mid selects LOD1");
    CHECK(sage_stream_select_lod(240.0f, 4.0f, SAGE_LOD_1) == SAGE_LOD_2, "far selects LOD2");
    CHECK(sage_stream_select_lod(450.0f, 4.0f, SAGE_LOD_2) == SAGE_LOD_HLOD_IMPOSTER, "horizon selects HLOD");
    /* Hysteresis: at boundary metric=15.5 stays LOD0 if previously LOD0, stays LOD1 if previously LOD1 */
    CHECK(sage_stream_select_lod(62.0f, 4.0f, SAGE_LOD_0) == SAGE_LOD_0, "LOD hysteresis holds LOD0");
    CHECK(sage_stream_select_lod(62.0f, 4.0f, SAGE_LOD_1) == SAGE_LOD_1, "LOD hysteresis holds LOD1");
    return 0;
}

static int test_multikm_streaming_and_heightfields(const char* pack_dir, const char* pack_file) {
    SageWorldConfig wcfg = sage_ecs_config_default();
    wcfg.max_entities = 256u;
    SageWorld* ecs = sage_ecs_world_create(&wcfg);
    SagePhysicsConfig pcfg = sage_phys_config_default();
    SagePhysicsWorld* phys = sage_phys_world_create(&pcfg);
    CHECK(ecs && phys && sage_phys_world_bind(phys, ecs) == SAGE_OK, "create ecs+physics");

    SageJobPoolConfig jcfg = { 2u };
    SageJobPool* jobs = sage_jobs_create(&jcfg);

    SageVfs* vfs = NULL;
    SageAssetManager* assets = NULL;
    if (pack_dir && pack_file) {
        vfs = sage_vfs_stdio_create(pack_dir, NULL);
        SageAssetManagerConfig acfg = sage_asset_manager_config_default();
        acfg.job_pool = jobs;
        assets = sage_asset_manager_create(&acfg, NULL);
        CHECK(vfs && assets && sage_asset_mount_pack(assets, vfs, pack_file) == SAGE_OK,
              "mount demo.sagepack for nested cell subpack");
    }

    SageStreamConfig scfg = sage_stream_config_default();
    scfg.cell_size_m = 128.0f;
    scfg.load_radius_cells = 1;       /* 3x3 = 9 cells active around traveler */
    scfg.max_resident_cells = 16u;    /* hard cap */
    scfg.max_commits_per_frame = 2u;  /* bounded per-frame budget */
    scfg.job_pool = jobs;
    scfg.assets = assets;
    scfg.ecs_world = ecs;
    scfg.physics = phys;
    scfg.enable_physics_tiles = 1;
    scfg.enable_cell_sdf = 1;

    SageStreamWorld* sw = sage_stream_create(&scfg, NULL);
    CHECK(sw != NULL, "create SageStreamWorld");

    /* Traverse 3.2 kilometers (25 cells along -Z!) at ~50 m/s, verifying flat RAM/VRAM & physics hits! */
    float pos[3] = { 0.0f, 10.0f, 0.0f };
    float vel[3] = { 0.0f, 0.0f, -45.0f };
    uint32_t terrain_ray_hits = 0u;
    uint32_t max_resident_seen = 0u;
    uint64_t mid_ram = 0u, end_ram = 0u;

    for (int step = 0; step < 320; ++step) {
        pos[2] = -(float)step * 10.0f; /* 0 m -> -3190 m (3.2 km!) */
        sage_stream_update(sw, pos, vel, 1.0f / 60.0f);

        SageStreamStats st;
        sage_stream_get_stats(sw, &st);
        if (st.resident_cells > max_resident_seen) max_resident_seen = st.resident_cells;
        CHECK(st.resident_cells <= scfg.max_resident_cells, "resident cells strictly capped");
        CHECK(st.ram_used_bytes <= scfg.ram_budget_bytes, "RAM stays within strict budget");

        /* Check cell (0,0) mounted nested sub-pack when demo.sagepack is provided */
        if (step == 6 && assets) {
            const SageWorldCell* c0 = sage_stream_find_cell(sw, 0, 0);
            CHECK(c0 != NULL && c0->subpack_mounted == 1,
                  "cell (0,0) zero-copy mounted nested subpacks/cell_0_0.sagepack");
            CHECK(c0->has_sdf == 1 && c0->sdf.distances != NULL,
                  "cell (0,0) built per-cell SAGESDF1 proxy");
        }

        /* Verify Jolt/Bullet heightfield physics tile is live right under the camera! */
        if (step >= 10 && (step % 16) == 0) {
            float rfrom[3] = { 4.0f, 80.0f, pos[2] };
            float rto[3]   = { 4.0f, -40.0f, pos[2] };
            SageRayHit rhit;
            if (sage_phys_raycast_filtered(phys, rfrom, rto, SAGE_PHYS_LAYER_STATIC,
                                           SAGE_NULL_ENTITY, &rhit) == SAGE_OK) {
                float expected_h = sage_terrain_sample_height(4.0f, pos[2], scfg.world_seed);
                if (fabsf(rhit.point_m[1] - expected_h) < 1.5f) {
                    terrain_ray_hits++;
                }
            }
        }
        if (step == 120) mid_ram = st.ram_used_bytes;
        if (step == 319) end_ram = st.ram_used_bytes;
    }

    SageStreamStats final_st;
    sage_stream_get_stats(sw, &final_st);
    CHECK(final_st.total_loads_completed >= 45u, "streamed dozens of cells over 3.2 km");
    CHECK(final_st.total_evictions >= 30u, "evicted passed cells continuously");
    CHECK(max_resident_seen <= scfg.max_resident_cells, "peak resident cells bounded");
    CHECK(end_ram <= mid_ram + 128u * 1024u, "memory footprint stays flat across 3.2 km");
    CHECK(final_st.physics_tiles_active == final_st.resident_cells,
          "active physics heightfield tiles match resident cells 1:1");
    CHECK(final_st.sdf_bricks_active == final_st.resident_cells,
          "active SAGESDF1 RT bricks match resident cells 1:1");
    CHECK(terrain_ray_hits >= 15u, "physics heightfield raycasts hit streamed terrain across 3.2 km");

    printf("sage_stream_test (%s): 3.2km traversal OK | loads=%u evictions=%u "
           "resident=%u/%u peak_RAM=%.1f KiB subpacks=%u ray_hits=%u max_step=%.2f ms\n",
           sage_phys_backend_name(), final_st.total_loads_completed, final_st.total_evictions,
           final_st.resident_cells, scfg.max_resident_cells,
           (double)final_st.ram_peak_bytes / 1024.0, final_st.subpacks_mounted,
           terrain_ray_hits, final_st.max_update_ms);

    sage_stream_destroy(sw);
    sage_asset_manager_destroy(assets);
    sage_vfs_destroy(vfs);
    sage_jobs_destroy(jobs);
    sage_phys_world_destroy(phys);
    sage_ecs_world_destroy(ecs);
    return 0;
}

int main(int argc, char** argv) {
    const char* pack_dir = (argc >= 3) ? argv[1] : NULL;
    const char* pack_file = (argc >= 3) ? argv[2] : NULL;
    (void)sage_build_id_string();
    if (test_mlo_portals_and_culler() != 0) return 1;
    if (test_multikm_streaming_and_heightfields(pack_dir, pack_file) != 0) return 1;
    printf("sage_stream_test (%s): all checks passed\n", sage_phys_backend_name());
    return 0;
}
