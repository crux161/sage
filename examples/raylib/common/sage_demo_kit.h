/*
 * SAGE demo harness: shared CC0 / public-domain demo kit (examples only).
 *
 * demo_kit.sagepack (built by the sage_demo_kit_pack target) carries the
 * reference models every demo can share instead of procedural stand-ins:
 *   meshes/suzanne  Blender Suzanne (CC0)            resources/models/suzanne
 *   meshes/spot     Spot the cow (Keenan Crane, PD)   resources/models/spot
 *   textures/spot   Spot albedo
 * A CC0 shader ball is not in the kit yet (see ROADMAP "Shared demo harness").
 */
#ifndef SAGE_DEMO_KIT_H
#define SAGE_DEMO_KIT_H

#include "sage/sage_asset.h"
#include "sage/sage_platform.h"
#include "sage/sage_render3d.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAGE_DEMO_KIT_PACK_FILE "demo_kit.sagepack"
#define SAGE_DEMO_KIT_SUZANNE "meshes/suzanne"
#define SAGE_DEMO_KIT_SPOT "meshes/spot"
#define SAGE_DEMO_KIT_SPOT_TEXTURE "textures/spot"

/* Mounts demo_kit.sagepack from `vfs` into `assets`. */
SageResult sage_demo_kit_mount(SageAssetManager* assets, SageVfs* vfs);

/* Loads a packed mesh into a GPU mesh. With fit_half_extent > 0 the vertices
 * are recentred on the AABB centre and uniformly scaled so the largest
 * half-extent equals fit_half_extent (so every demo frames the kit the same
 * way); <= 0 keeps the authored transform. */
SageResult sage_demo_kit_load_mesh(SageAssetManager* assets,
                                   SageRender3D* r3d,
                                   const char* name,
                                   float fit_half_extent,
                                   SageMesh3D* out_mesh);

#ifdef __cplusplus
}
#endif

#endif /* SAGE_DEMO_KIT_H */
