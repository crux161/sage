/* SAGE demo harness: demo-kit pack mounting and fitted mesh loading. */
#include "sage_demo_kit.h"

#include <string.h>

SageResult sage_demo_kit_mount(SageAssetManager* assets, SageVfs* vfs) {
    if (!assets || !vfs) return SAGE_ERR_ARGUMENT;
    return sage_asset_mount_pack(assets, vfs, SAGE_DEMO_KIT_PACK_FILE);
}

SageResult sage_demo_kit_load_mesh(SageAssetManager* assets,
                                   SageRender3D* r3d,
                                   const char* name,
                                   float fit_half_extent,
                                   SageMesh3D* out_mesh) {
    if (!assets || !r3d || !name || !out_mesh) return SAGE_ERR_ARGUMENT;
    SageAssetHandle h = SAGE_ASSET_INVALID_HANDLE;
    SageMeshAssetView view;
    memset(&view, 0, sizeof(view));
    SageResult res = sage_asset_load(assets, name, SAGE_ASSET_MESH, &h);
    if (res == SAGE_OK) res = sage_asset_get_mesh(assets, h, &view);
    if (res == SAGE_OK && view.vertex_count == 0u) res = SAGE_ERR_NOT_FOUND;
    if (res != SAGE_OK) {
        if (h != SAGE_ASSET_INVALID_HANDLE) sage_asset_release(assets, h);
        return res;
    }
    if (fit_half_extent <= 0.0f) {
        res = sage_r3d_mesh_create_from_view(r3d, &view, out_mesh);
        sage_asset_release(assets, h);
        return res;
    }

    const size_t bytes = (size_t)view.vertex_count * sizeof(SageMeshVertex);
    SageMeshVertex* verts = (SageMeshVertex*)sage_alloc(NULL, bytes);
    if (!verts) {
        sage_asset_release(assets, h);
        return SAGE_ERR_NOMEM;
    }
    memcpy(verts, view.vertices, bytes);
    float center[3], half = 0.0f;
    for (int c = 0; c < 3; ++c) {
        center[c] = 0.5f * (view.aabb_min[c] + view.aabb_max[c]);
        float e = 0.5f * (view.aabb_max[c] - view.aabb_min[c]);
        if (e > half) half = e;
    }
    const float scale = half > 1e-6f ? fit_half_extent / half : 1.0f;
    float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
    for (uint32_t i = 0u; i < view.vertex_count; ++i) {
        for (int c = 0; c < 3; ++c) {
            float p = (verts[i].position[c] - center[c]) * scale;
            verts[i].position[c] = p;
            if (p < mn[c]) mn[c] = p;
            if (p > mx[c]) mx[c] = p;
        }
    }
    SageMeshAssetView fitted = view;
    fitted.vertices = verts;
    memcpy(fitted.aabb_min, mn, sizeof(mn));
    memcpy(fitted.aabb_max, mx, sizeof(mx));
    /* Uniform scale + translation leaves normals / tangents valid. Packed LOD
     * and meshlet bounds are in the authored space, so drop them here. */
    fitted.lod_count = 0u;
    fitted.meshlet_count = 0u;
    res = sage_r3d_mesh_create_from_view(r3d, &fitted, out_mesh);
    sage_free(NULL, verts);
    sage_asset_release(assets, h);
    return res;
}
