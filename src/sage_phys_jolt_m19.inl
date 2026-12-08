/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAGE M19 Jolt 5.7.0 Integration (included by src/sage_phys_jolt.cpp):
 *   - Per-triangle SagePhysicsMaterial (friction, restitution, wetness, audio tag)
 *   - Exact Mirtich inertia + OffsetCenterOfMassShape + MassAndInertiaProvided
 *   - SAGEPHY1 v2 compound hull baking & zero-build restore
 *   - Tier C1: SageSdfMeshShape (EShapeSubType::User1) — shared SAGESDF1 + vert/edge narrowphase
 *   - Tier C2: SageTriBvhMeshShape (EShapeSubType::User2) — direct 32B linear BVH narrowphase
 *   - Shared immutable SagePhysMeshArchetype + sleeping/stats/deterministic pose hash
 */

namespace {

/* =========================================================================
 * M19 Shared Manifold Contact Reducer (stable 4-8 point support manifold)
 * =========================================================================*/
struct M19ContactCand {
    JPH::Vec3 p1;
    JPH::Vec3 p2;
    JPH::Vec3 axis; /* Move shape 2 out of shape 1 (unit) */
    float depth;
};

static void m19_emit_reduced_contacts(const M19ContactCand* cands,
                                      uint32_t count,
                                      const JPH::SubShapeID& sub1,
                                      const JPH::SubShapeID& sub2,
                                      JPH::CollideShapeCollector& ioCollector) {
    if (count == 0u) return;
    if (count <= 8u) {
        for (uint32_t i = 0u; i < count; ++i) {
            ioCollector.AddHit(JPH::CollideShapeResult(
                cands[i].p1, cands[i].p2, cands[i].axis, cands[i].depth,
                sub1, sub2, (ioCollector.GetContext() ? ioCollector.GetContext()->mBodyID : JPH::BodyID())));
        }
        return;
    }

    uint32_t sel[8];
    uint8_t used[128];
    uint32_t cap = count < 128u ? count : 128u;
    std::memset(used, 0, cap);

    /* 0. Deepest contact */
    uint32_t best = 0u;
    for (uint32_t i = 1u; i < cap; ++i)
        if (cands[i].depth > cands[best].depth) best = i;
    sel[0] = best; used[best] = 1u;
    uint32_t nsel = 1u;

    /* 1. Farthest contact from #0 */
    float best_score = -1.0f;
    uint32_t idx1 = UINT32_MAX;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (used[i]) continue;
        float d2 = (cands[i].p1 - cands[sel[0]].p1).LengthSq();
        float sc = d2 * (0.25f + cands[i].depth);
        if (sc > best_score) { best_score = sc; idx1 = i; }
    }
    if (idx1 != UINT32_MAX) { sel[nsel++] = idx1; used[idx1] = 1u; }

    /* 2. Max triangle area with (#0, #1) */
    if (nsel == 2u) {
        best_score = -1.0f;
        uint32_t idx2 = UINT32_MAX;
        JPH::Vec3 e01 = cands[sel[1]].p1 - cands[sel[0]].p1;
        for (uint32_t i = 0u; i < cap; ++i) {
            if (used[i]) continue;
            float area2 = e01.Cross(cands[i].p1 - cands[sel[0]].p1).LengthSq();
            float sc = area2 * (0.25f + cands[i].depth);
            if (sc > best_score) { best_score = sc; idx2 = i; }
        }
        if (idx2 != UINT32_MAX) { sel[nsel++] = idx2; used[idx2] = 1u; }
    }

    /* 3. Farthest spatial point from existing set */
    while (nsel < 4u) {
        best_score = -1.0f;
        uint32_t nxt = UINT32_MAX;
        for (uint32_t i = 0u; i < cap; ++i) {
            if (used[i]) continue;
            float min_d2 = 1e30f;
            for (uint32_t k = 0u; k < nsel; ++k) {
                float d2 = (cands[i].p1 - cands[sel[k]].p1).LengthSq();
                if (d2 < min_d2) min_d2 = d2;
            }
            float sc = min_d2 * (0.25f + cands[i].depth);
            if (sc > best_score) { best_score = sc; nxt = i; }
        }
        if (nxt == UINT32_MAX || best_score < 1e-8f) break;
        sel[nsel++] = nxt; used[nxt] = 1u;
    }

    /* 4..7. Distinct normal directions (critical for concave bowls/ears/tori!) */
    while (nsel < 8u) {
        best_score = -1.0f;
        uint32_t nxt = UINT32_MAX;
        for (uint32_t i = 0u; i < cap; ++i) {
            if (used[i]) continue;
            float max_dot = -1.0f;
            for (uint32_t k = 0u; k < nsel; ++k) {
                float dp = cands[i].axis.Dot(cands[sel[k]].axis);
                if (dp > max_dot) max_dot = dp;
            }
            if (max_dot < 0.75f) {
                float sc = (1.0f - max_dot) * (0.05f + cands[i].depth);
                if (sc > best_score) { best_score = sc; nxt = i; }
            }
        }
        if (nxt == UINT32_MAX) break;
        sel[nsel++] = nxt; used[nxt] = 1u;
    }

    for (uint32_t k = 0u; k < nsel; ++k) {
        const M19ContactCand& c = cands[sel[k]];
        ioCollector.AddHit(JPH::CollideShapeResult(
            c.p1, c.p2, c.axis, c.depth,
            sub1, sub2, (ioCollector.GetContext() ? ioCollector.GetContext()->mBodyID : JPH::BodyID())));
    }
}

/* =========================================================================
 * Helper: Build JPH::MassProperties from Mirtich SagePhysMeshMassProperties
 * =========================================================================*/
static JPH::MassProperties to_jolt_mass_props(const SagePhysMeshMassProperties& mp, float override_mass) {
    JPH::MassProperties jmp;
    float mass = (override_mass > 0.0f) ? override_mass : (mp.mass_kg > 0.001f ? mp.mass_kg : 1.0f);
    float scale = (mp.mass_kg > 1e-6f) ? (mass / mp.mass_kg) : 1.0f;
    jmp.mMass = mass;
    jmp.mInertia = JPH::Mat44::sZero();
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            jmp.mInertia(r, c) = mp.inertia_tensor_kg_m2[r * 3 + c] * scale;
    jmp.mInertia(3, 3) = 1.0f;
    return jmp;
}

/* =========================================================================
 * Helper: Deduplicated surface sample points (vertices + long edge midpoints
 * + face centroids) centered around COM for Tier C1 SDF narrowphase
 * =========================================================================*/
struct M19SamplePt {
    float pos[3]; /* COM-centered local position */
    float nrm[3]; /* Outward unit normal */
};

static void build_com_centered_samples(const float* positions_xyz,
                                       uint32_t vertex_count,
                                       const uint32_t* indices,
                                       uint32_t index_count,
                                       const float com[3],
                                       float max_edge_len,
                                       JPH::Array<M19SamplePt>& out_pts) {
    out_pts.clear();
    JPH::Array<float> vnrm(vertex_count * 3u, 0.0f);
    uint32_t tri_count = index_count / 3u;
    for (uint32_t t = 0u; t < tri_count; ++t) {
        uint32_t i0 = indices[t * 3u + 0u], i1 = indices[t * 3u + 1u], i2 = indices[t * 3u + 2u];
        JPH::Vec3 p0(positions_xyz[i0 * 3u], positions_xyz[i0 * 3u + 1u], positions_xyz[i0 * 3u + 2u]);
        JPH::Vec3 p1(positions_xyz[i1 * 3u], positions_xyz[i1 * 3u + 1u], positions_xyz[i1 * 3u + 2u]);
        JPH::Vec3 p2(positions_xyz[i2 * 3u], positions_xyz[i2 * 3u + 1u], positions_xyz[i2 * 3u + 2u]);
        JPH::Vec3 fn = (p1 - p0).Cross(p2 - p0);
        uint32_t vi[3] = { i0, i1, i2 };
        for (int k = 0; k < 3; ++k) {
            vnrm[vi[k] * 3u + 0u] += fn.GetX();
            vnrm[vi[k] * 3u + 1u] += fn.GetY();
            vnrm[vi[k] * 3u + 2u] += fn.GetZ();
        }
    }
    /* All mesh vertices */
    out_pts.reserve(vertex_count + tri_count);
    for (uint32_t i = 0u; i < vertex_count; ++i) {
        M19SamplePt sp;
        sp.pos[0] = positions_xyz[i * 3u + 0u] - com[0];
        sp.pos[1] = positions_xyz[i * 3u + 1u] - com[1];
        sp.pos[2] = positions_xyz[i * 3u + 2u] - com[2];
        JPH::Vec3 n(vnrm[i * 3u], vnrm[i * 3u + 1u], vnrm[i * 3u + 2u]);
        float nl = n.Length();
        if (nl > 1e-6f) n /= nl; else n = JPH::Vec3::sAxisY();
        sp.nrm[0] = n.GetX(); sp.nrm[1] = n.GetY(); sp.nrm[2] = n.GetZ();
        out_pts.push_back(sp);
    }
    /* Add edge midpoints / face centroids on coarse triangles (e.g. L-brackets / boxes) */
    float thresh2 = max_edge_len * max_edge_len;
    for (uint32_t t = 0u; t < tri_count && out_pts.size() < 2048u; ++t) {
        uint32_t i0 = indices[t * 3u + 0u], i1 = indices[t * 3u + 1u], i2 = indices[t * 3u + 2u];
        JPH::Vec3 p[3] = {
            JPH::Vec3(positions_xyz[i0*3u]-com[0], positions_xyz[i0*3u+1u]-com[1], positions_xyz[i0*3u+2u]-com[2]),
            JPH::Vec3(positions_xyz[i1*3u]-com[0], positions_xyz[i1*3u+1u]-com[1], positions_xyz[i1*3u+2u]-com[2]),
            JPH::Vec3(positions_xyz[i2*3u]-com[0], positions_xyz[i2*3u+1u]-com[1], positions_xyz[i2*3u+2u]-com[2])
        };
        JPH::Vec3 fn = (p[1] - p[0]).Cross(p[2] - p[0]);
        float fl = fn.Length();
        if (fl < 1e-8f) continue;
        fn /= fl;
        bool long_tri = false;
        for (int e = 0; e < 3; ++e) {
            JPH::Vec3 d = p[(e + 1) % 3] - p[e];
            if (d.LengthSq() > thresh2) {
                long_tri = true;
                int segs = (int)std::ceil(d.Length() / max_edge_len);
                if (segs > 6) segs = 6;
                for (int s = 1; s < segs && out_pts.size() < 2048u; ++s) {
                    JPH::Vec3 m = p[e] + d * ((float)s / (float)segs);
                    M19SamplePt sp = {{m.GetX(), m.GetY(), m.GetZ()}, {fn.GetX(), fn.GetY(), fn.GetZ()}};
                    out_pts.push_back(sp);
                }
            }
        }
        if (long_tri && out_pts.size() < 2048u) {
            JPH::Vec3 c = (p[0] + p[1] + p[2]) * (1.0f / 3.0f);
            M19SamplePt sp = {{c.GetX(), c.GetY(), c.GetZ()}, {fn.GetX(), fn.GetY(), fn.GetZ()}};
            out_pts.push_back(sp);
        }
    }
}

/* =========================================================================
 * M19.3 Tier C1: Custom Dynamic Shared SAGESDF1 + Render Vert/Edge Shape
 * =========================================================================*/
class SageSdfMeshShape final : public JPH::Shape {
public:
    JPH_OVERRIDE_NEW_DELETE

    SagePhysMeshSdf sdf;           /* COM-centered local SAGESDF1 grid */
    SagePhysTriBvh bvh;            /* COM-centered linear BVH for raycasts */
    JPH::Array<M19SamplePt> samples;
    SagePhysMeshMassProperties mass_props;
    JPH::Vec3 com;
    JPH::AABox local_bounds;
    float inner_radius;
    size_t mem_bytes;

    SageSdfMeshShape()
        : JPH::Shape(JPH::EShapeType::User1, JPH::EShapeSubType::User1),
          com(JPH::Vec3::sZero()), inner_radius(0.05f), mem_bytes(0u) {
        std::memset(&sdf, 0, sizeof(sdf));
        std::memset(&bvh, 0, sizeof(bvh));
        std::memset(&mass_props, 0, sizeof(mass_props));
    }

    ~SageSdfMeshShape() override {
        sage_phys_mesh_sdf_free(&sdf);
        sage_phys_tri_bvh_free(&bvh);
    }

    bool Init(const float* positions_xyz, uint32_t vertex_count,
              const uint32_t* indices, uint32_t index_count,
              uint32_t sdf_res, float density_kg_m3) {
        if (sage_phys_compute_mesh_mass_properties(positions_xyz, vertex_count, indices, index_count,
                                                   density_kg_m3, &mass_props) != SAGE_OK) {
            return false;
        }
        com = JPH::Vec3(mass_props.center_of_mass_m[0],
                        mass_props.center_of_mass_m[1],
                        mass_props.center_of_mass_m[2]);

        /* Pre-center mesh vertices around COM so Jolt COM-local == SDF/BVH local */
        JPH::Array<float> centered((size_t)vertex_count * 3u);
        JPH::Vec3 bmin(1e30f, 1e30f, 1e30f), bmax(-1e30f, -1e30f, -1e30f);
        for (uint32_t i = 0u; i < vertex_count; ++i) {
            float x = positions_xyz[i * 3u + 0u] - mass_props.center_of_mass_m[0];
            float y = positions_xyz[i * 3u + 1u] - mass_props.center_of_mass_m[1];
            float z = positions_xyz[i * 3u + 2u] - mass_props.center_of_mass_m[2];
            centered[i * 3u + 0u] = x; centered[i * 3u + 1u] = y; centered[i * 3u + 2u] = z;
            bmin = JPH::Vec3::sMin(bmin, JPH::Vec3(x, y, z));
            bmax = JPH::Vec3::sMax(bmax, JPH::Vec3(x, y, z));
        }
        local_bounds = JPH::AABox(bmin, bmax);

        if (sage_phys_build_mesh_sdf(centered.data(), vertex_count, indices, index_count,
                                     sdf_res ? sdf_res : 28u, &sdf) != SAGE_OK) {
            return false;
        }
        if (sage_phys_tri_bvh_build(centered.data(), vertex_count, indices, index_count, &bvh) != SAGE_OK) {
            return false;
        }
        build_com_centered_samples(positions_xyz, vertex_count, indices, index_count,
                                   mass_props.center_of_mass_m, sdf.voxel_size_m * 1.4f, samples);
        JPH::Vec3 ext = local_bounds.GetExtent();
        inner_radius = std::fmax(0.02f, std::fmin(ext.GetX(), std::fmin(ext.GetY(), ext.GetZ())) * 0.25f);
        mem_bytes = sizeof(*this) + sdf.memory_bytes + bvh.memory_bytes + samples.size() * sizeof(M19SamplePt);
        return true;
    }

    bool MustBeStatic() const override { return false; }
    JPH::Vec3 GetCenterOfMass() const override { return com; }
    JPH::AABox GetLocalBounds() const override { return local_bounds; }
    JPH::uint GetSubShapeIDBitsRecursive() const override { return 0u; }
    float GetInnerRadius() const override { return inner_radius; }
    JPH::MassProperties GetMassProperties() const override { return to_jolt_mass_props(mass_props, 0.0f); }
    const JPH::PhysicsMaterial* GetMaterial(const JPH::SubShapeID&) const override {
        return JPH::PhysicsMaterial::sDefault;
    }

    JPH::Vec3 GetSurfaceNormal(const JPH::SubShapeID&, JPH::Vec3Arg inLocalSurfacePosition) const override {
        float p[3] = { inLocalSurfacePosition.GetX(), inLocalSurfacePosition.GetY(), inLocalSurfacePosition.GetZ() };
        float g[3] = { 0, 1, 0 };
        sage_phys_mesh_sdf_sample(&sdf, p, g);
        return JPH::Vec3(g[0], g[1], g[2]);
    }

    void GetSubmergedVolume(JPH::Mat44Arg inCenterOfMassTransform, JPH::Vec3Arg inScale,
                            const JPH::Plane& inSurface, float& outTotalVolume,
                            float& outSubmergedVolume, JPH::Vec3& outCenterOfBuoyancy
#ifdef JPH_DEBUG_RENDERER
                            , JPH::RVec3Arg
#endif
                            ) const override {
        outTotalVolume = mass_props.signed_volume_m3 * std::fabs(inScale.GetX() * inScale.GetY() * inScale.GetZ());
        JPH::Vec3 c = inCenterOfMassTransform.GetTranslation();
        float d = inSurface.SignedDistance(c);
        outSubmergedVolume = d < 0.0f ? outTotalVolume : 0.0f;
        outCenterOfBuoyancy = c;
    }

#ifdef JPH_DEBUG_RENDERER
    void Draw(JPH::DebugRenderer*, JPH::RMat44Arg, JPH::Vec3Arg, JPH::ColorArg, bool, bool) const override {}
#endif

    bool CastRay(const JPH::RayCast& inRay, const JPH::SubShapeIDCreator& inSubShapeIDCreator,
                 JPH::RayCastResult& ioHit) const override {
        float dir_len = inRay.mDirection.Length();
        if (dir_len < 1e-8f) return false;
        float ro[3] = { inRay.mOrigin.GetX(), inRay.mOrigin.GetY(), inRay.mOrigin.GetZ() };
        float rd[3] = { inRay.mDirection.GetX() / dir_len, inRay.mDirection.GetY() / dir_len, inRay.mDirection.GetZ() / dir_len };
        float hit_t = 0.0f;
        if (sage_phys_tri_bvh_raycast(&bvh, ro, rd, 0.0f, ioHit.mFraction * dir_len, &hit_t, nullptr, nullptr)) {
            float frac = hit_t / dir_len;
            if (frac < ioHit.mFraction) {
                ioHit.mFraction = frac;
                ioHit.mSubShapeID2 = inSubShapeIDCreator.GetID();
                return true;
            }
        }
        return false;
    }

    void CastRay(const JPH::RayCast& inRay, const JPH::RayCastSettings&,
                 const JPH::SubShapeIDCreator& inSubShapeIDCreator,
                 JPH::CastRayCollector& ioCollector, const JPH::ShapeFilter&) const override {
        JPH::RayCastResult hit;
        hit.mFraction = ioCollector.GetEarlyOutFraction();
        if (CastRay(inRay, inSubShapeIDCreator, hit)) {
            hit.mBodyID = (ioCollector.GetContext() ? ioCollector.GetContext()->mBodyID : JPH::BodyID());
            ioCollector.AddHit(hit);
        }
    }

    void CollidePoint(JPH::Vec3Arg inPoint, const JPH::SubShapeIDCreator& inSubShapeIDCreator,
                      JPH::CollidePointCollector& ioCollector, const JPH::ShapeFilter&) const override {
        float p[3] = { inPoint.GetX(), inPoint.GetY(), inPoint.GetZ() };
        if (sage_phys_mesh_sdf_sample(&sdf, p, nullptr) <= 0.0f) {
            ioCollector.AddHit(JPH::CollidePointResult{(ioCollector.GetContext() ? ioCollector.GetContext()->mBodyID : JPH::BodyID()), inSubShapeIDCreator.GetID()});
        }
    }

    void CollideSoftBodyVertices(JPH::Mat44Arg, JPH::Vec3Arg, const JPH::CollideSoftBodyVertexIterator&,
                                 JPH::uint, int) const override {}

    void GetTrianglesStart(GetTrianglesContext& ioContext, const JPH::AABox&, JPH::Vec3Arg inPositionCOM,
                           JPH::QuatArg inRotation, JPH::Vec3Arg inScale) const override {
        struct TriCtx { uint32_t cursor; JPH::Mat44 xform; };
        TriCtx* ctx = reinterpret_cast<TriCtx*>(ioContext.mData);
        ctx->cursor = 0u;
        ctx->xform = JPH::Mat44::sRotationTranslation(inRotation, inPositionCOM) * JPH::Mat44::sScale(inScale);
    }

    int GetTrianglesNext(GetTrianglesContext& ioContext, int inMaxTrianglesRequested,
                         JPH::Float3* outTriangleVertices, const JPH::PhysicsMaterial** outMaterials) const override {
        struct TriCtx { uint32_t cursor; JPH::Mat44 xform; };
        TriCtx* ctx = reinterpret_cast<TriCtx*>(ioContext.mData);
        int written = 0;
        while (written < inMaxTrianglesRequested && ctx->cursor < bvh.tri_count) {
            const SagePhysBvhTri& tr = bvh.tris[ctx->cursor++];
            JPH::Vec3 v0 = ctx->xform * JPH::Vec3(tr.v0[0], tr.v0[1], tr.v0[2]);
            JPH::Vec3 v1 = ctx->xform * JPH::Vec3(tr.v1[0], tr.v1[1], tr.v1[2]);
            JPH::Vec3 v2 = ctx->xform * JPH::Vec3(tr.v2[0], tr.v2[1], tr.v2[2]);
            v0.StoreFloat3(&outTriangleVertices[written * 3 + 0]);
            v1.StoreFloat3(&outTriangleVertices[written * 3 + 1]);
            v2.StoreFloat3(&outTriangleVertices[written * 3 + 2]);
            if (outMaterials) outMaterials[written] = JPH::PhysicsMaterial::sDefault;
            written++;
        }
        return written;
    }

    Stats GetStats() const override { return Stats(mem_bytes, bvh.tri_count); }
    float GetVolume() const override { return mass_props.signed_volume_m3; }
};

/* =========================================================================
 * M19.3 Tier C2: Custom Dynamic Direct 32B Linear Triangle-BVH Shape
 * =========================================================================*/
class SageTriBvhMeshShape final : public JPH::Shape {
public:
    JPH_OVERRIDE_NEW_DELETE

    SagePhysTriBvh bvh;
    SagePhysMeshMassProperties mass_props;
    JPH::Vec3 com;
    JPH::AABox local_bounds;
    float inner_radius;
    size_t mem_bytes;

    SageTriBvhMeshShape()
        : JPH::Shape(JPH::EShapeType::User2, JPH::EShapeSubType::User2),
          com(JPH::Vec3::sZero()), inner_radius(0.05f), mem_bytes(0u) {
        std::memset(&bvh, 0, sizeof(bvh));
        std::memset(&mass_props, 0, sizeof(mass_props));
    }

    ~SageTriBvhMeshShape() override {
        sage_phys_tri_bvh_free(&bvh);
    }

    bool Init(const float* positions_xyz, uint32_t vertex_count,
              const uint32_t* indices, uint32_t index_count,
              float density_kg_m3) {
        if (sage_phys_compute_mesh_mass_properties(positions_xyz, vertex_count, indices, index_count,
                                                   density_kg_m3, &mass_props) != SAGE_OK) {
            return false;
        }
        com = JPH::Vec3(mass_props.center_of_mass_m[0],
                        mass_props.center_of_mass_m[1],
                        mass_props.center_of_mass_m[2]);

        JPH::Array<float> centered((size_t)vertex_count * 3u);
        JPH::Vec3 bmin(1e30f, 1e30f, 1e30f), bmax(-1e30f, -1e30f, -1e30f);
        for (uint32_t i = 0u; i < vertex_count; ++i) {
            float x = positions_xyz[i * 3u + 0u] - mass_props.center_of_mass_m[0];
            float y = positions_xyz[i * 3u + 1u] - mass_props.center_of_mass_m[1];
            float z = positions_xyz[i * 3u + 2u] - mass_props.center_of_mass_m[2];
            centered[i * 3u + 0u] = x; centered[i * 3u + 1u] = y; centered[i * 3u + 2u] = z;
            bmin = JPH::Vec3::sMin(bmin, JPH::Vec3(x, y, z));
            bmax = JPH::Vec3::sMax(bmax, JPH::Vec3(x, y, z));
        }
        local_bounds = JPH::AABox(bmin, bmax);

        if (sage_phys_tri_bvh_build(centered.data(), vertex_count, indices, index_count, &bvh) != SAGE_OK) {
            return false;
        }
        JPH::Vec3 ext = local_bounds.GetExtent();
        inner_radius = std::fmax(0.02f, std::fmin(ext.GetX(), std::fmin(ext.GetY(), ext.GetZ())) * 0.25f);
        mem_bytes = sizeof(*this) + bvh.memory_bytes;
        return true;
    }

    bool MustBeStatic() const override { return false; }
    JPH::Vec3 GetCenterOfMass() const override { return com; }
    JPH::AABox GetLocalBounds() const override { return local_bounds; }
    JPH::uint GetSubShapeIDBitsRecursive() const override { return 0u; }
    float GetInnerRadius() const override { return inner_radius; }
    JPH::MassProperties GetMassProperties() const override { return to_jolt_mass_props(mass_props, 0.0f); }
    const JPH::PhysicsMaterial* GetMaterial(const JPH::SubShapeID&) const override {
        return JPH::PhysicsMaterial::sDefault;
    }

    JPH::Vec3 GetSurfaceNormal(const JPH::SubShapeID&, JPH::Vec3Arg inLocalSurfacePosition) const override {
        float p[3] = { inLocalSurfacePosition.GetX(), inLocalSurfacePosition.GetY(), inLocalSurfacePosition.GetZ() };
        float n[3] = { 0, 1, 0 };
        sage_phys_tri_bvh_closest_point(&bvh, p, nullptr, n);
        return JPH::Vec3(n[0], n[1], n[2]);
    }

    void GetSubmergedVolume(JPH::Mat44Arg inCenterOfMassTransform, JPH::Vec3Arg inScale,
                            const JPH::Plane& inSurface, float& outTotalVolume,
                            float& outSubmergedVolume, JPH::Vec3& outCenterOfBuoyancy
#ifdef JPH_DEBUG_RENDERER
                            , JPH::RVec3Arg
#endif
                            ) const override {
        outTotalVolume = mass_props.signed_volume_m3 * std::fabs(inScale.GetX() * inScale.GetY() * inScale.GetZ());
        JPH::Vec3 c = inCenterOfMassTransform.GetTranslation();
        outSubmergedVolume = inSurface.SignedDistance(c) < 0.0f ? outTotalVolume : 0.0f;
        outCenterOfBuoyancy = c;
    }

#ifdef JPH_DEBUG_RENDERER
    void Draw(JPH::DebugRenderer*, JPH::RMat44Arg, JPH::Vec3Arg, JPH::ColorArg, bool, bool) const override {}
#endif

    bool CastRay(const JPH::RayCast& inRay, const JPH::SubShapeIDCreator& inSubShapeIDCreator,
                 JPH::RayCastResult& ioHit) const override {
        float dir_len = inRay.mDirection.Length();
        if (dir_len < 1e-8f) return false;
        float ro[3] = { inRay.mOrigin.GetX(), inRay.mOrigin.GetY(), inRay.mOrigin.GetZ() };
        float rd[3] = { inRay.mDirection.GetX() / dir_len, inRay.mDirection.GetY() / dir_len, inRay.mDirection.GetZ() / dir_len };
        float hit_t = 0.0f;
        if (sage_phys_tri_bvh_raycast(&bvh, ro, rd, 0.0f, ioHit.mFraction * dir_len, &hit_t, nullptr, nullptr)) {
            float frac = hit_t / dir_len;
            if (frac < ioHit.mFraction) {
                ioHit.mFraction = frac;
                ioHit.mSubShapeID2 = inSubShapeIDCreator.GetID();
                return true;
            }
        }
        return false;
    }

    void CastRay(const JPH::RayCast& inRay, const JPH::RayCastSettings&,
                 const JPH::SubShapeIDCreator& inSubShapeIDCreator,
                 JPH::CastRayCollector& ioCollector, const JPH::ShapeFilter&) const override {
        JPH::RayCastResult hit;
        hit.mFraction = ioCollector.GetEarlyOutFraction();
        if (CastRay(inRay, inSubShapeIDCreator, hit)) {
            hit.mBodyID = (ioCollector.GetContext() ? ioCollector.GetContext()->mBodyID : JPH::BodyID());
            ioCollector.AddHit(hit);
        }
    }

    void CollidePoint(JPH::Vec3Arg inPoint, const JPH::SubShapeIDCreator& inSubShapeIDCreator,
                      JPH::CollidePointCollector& ioCollector, const JPH::ShapeFilter&) const override {
        float p[3] = { inPoint.GetX(), inPoint.GetY(), inPoint.GetZ() };
        if (sage_phys_tri_bvh_is_inside(&bvh, p)) {
            ioCollector.AddHit(JPH::CollidePointResult{(ioCollector.GetContext() ? ioCollector.GetContext()->mBodyID : JPH::BodyID()), inSubShapeIDCreator.GetID()});
        }
    }

    void CollideSoftBodyVertices(JPH::Mat44Arg, JPH::Vec3Arg, const JPH::CollideSoftBodyVertexIterator&,
                                 JPH::uint, int) const override {}

    void GetTrianglesStart(GetTrianglesContext& ioContext, const JPH::AABox&, JPH::Vec3Arg inPositionCOM,
                           JPH::QuatArg inRotation, JPH::Vec3Arg inScale) const override {
        struct TriCtx { uint32_t cursor; JPH::Mat44 xform; };
        TriCtx* ctx = reinterpret_cast<TriCtx*>(ioContext.mData);
        ctx->cursor = 0u;
        ctx->xform = JPH::Mat44::sRotationTranslation(inRotation, inPositionCOM) * JPH::Mat44::sScale(inScale);
    }

    int GetTrianglesNext(GetTrianglesContext& ioContext, int inMaxTrianglesRequested,
                         JPH::Float3* outTriangleVertices, const JPH::PhysicsMaterial** outMaterials) const override {
        struct TriCtx { uint32_t cursor; JPH::Mat44 xform; };
        TriCtx* ctx = reinterpret_cast<TriCtx*>(ioContext.mData);
        int written = 0;
        while (written < inMaxTrianglesRequested && ctx->cursor < bvh.tri_count) {
            const SagePhysBvhTri& tr = bvh.tris[ctx->cursor++];
            JPH::Vec3 v0 = ctx->xform * JPH::Vec3(tr.v0[0], tr.v0[1], tr.v0[2]);
            JPH::Vec3 v1 = ctx->xform * JPH::Vec3(tr.v1[0], tr.v1[1], tr.v1[2]);
            JPH::Vec3 v2 = ctx->xform * JPH::Vec3(tr.v2[0], tr.v2[1], tr.v2[2]);
            v0.StoreFloat3(&outTriangleVertices[written * 3 + 0]);
            v1.StoreFloat3(&outTriangleVertices[written * 3 + 1]);
            v2.StoreFloat3(&outTriangleVertices[written * 3 + 2]);
            if (outMaterials) outMaterials[written] = JPH::PhysicsMaterial::sDefault;
            written++;
        }
        return written;
    }

    Stats GetStats() const override { return Stats(mem_bytes, bvh.tri_count); }
    float GetVolume() const override { return mass_props.signed_volume_m3; }
};

/* =========================================================================
 * M19.3 Narrowphase Dispatch Functions (Tier C1 SDF + Tier C2 Linear BVH)
 * =========================================================================*/

/* Helper: transform AABB from space A into space B and test overlap */
static inline bool m19_aabb_overlap(const JPH::AABox& a, const JPH::AABox& b, float pad) {
    return (a.mMax.GetX() + pad >= b.mMin.GetX() && a.mMin.GetX() - pad <= b.mMax.GetX() &&
            a.mMax.GetY() + pad >= b.mMin.GetY() && a.mMin.GetY() - pad <= b.mMax.GetY() &&
            a.mMax.GetZ() + pad >= b.mMin.GetZ() && a.mMin.GetZ() - pad <= b.mMax.GetZ());
}

/* Tier C1: SDF-Mesh vs SDF-Mesh (symmetric dual vertex/edge -> trilinear SDF) */
static void collide_sdf_vs_sdf(const JPH::Shape* inShape1, const JPH::Shape* inShape2,
                               JPH::Vec3Arg, JPH::Vec3Arg,
                               JPH::Mat44Arg inT1, JPH::Mat44Arg inT2,
                               const JPH::SubShapeIDCreator& sub1, const JPH::SubShapeIDCreator& sub2,
                               const JPH::CollideShapeSettings& settings,
                               JPH::CollideShapeCollector& ioCollector, const JPH::ShapeFilter&) {
    const auto* s1 = static_cast<const SageSdfMeshShape*>(inShape1);
    const auto* s2 = static_cast<const SageSdfMeshShape*>(inShape2);
    const float max_sep = settings.mMaxSeparationDistance;

    JPH::Mat44 invT2 = inT2.InversedRotationTranslation();
    JPH::Mat44 invT1 = inT1.InversedRotationTranslation();
    JPH::Mat44 T1to2 = invT2 * inT1;
    JPH::Mat44 T2to1 = invT1 * inT2;

    /* Quick OBB-AABB culling */
    JPH::AABox b1_in_2 = s1->local_bounds.Transformed(T1to2);
    if (!m19_aabb_overlap(b1_in_2, s2->local_bounds, max_sep + 0.01f)) return;

    M19ContactCand cands[128];
    uint32_t ccount = 0u;
    const float max_pen_clamp = 0.25f;

    /* Pass A: samples of Shape 1 tested against SDF of Shape 2 */
    for (size_t i = 0; i < s1->samples.size() && ccount < 128u; ++i) {
        const M19SamplePt& sp = s1->samples[i];
        JPH::Vec3 p2 = T1to2 * JPH::Vec3(sp.pos[0], sp.pos[1], sp.pos[2]);
        if (p2.GetX() < s2->sdf.aabb_min[0] || p2.GetX() > s2->sdf.aabb_max[0] ||
            p2.GetY() < s2->sdf.aabb_min[1] || p2.GetY() > s2->sdf.aabb_max[1] ||
            p2.GetZ() < s2->sdf.aabb_min[2] || p2.GetZ() > s2->sdf.aabb_max[2]) continue;
        float q[3] = { p2.GetX(), p2.GetY(), p2.GetZ() };
        float g[3];
        float d = sage_phys_mesh_sdf_sample(&s2->sdf, q, g);
        if (d < max_sep) {
            float depth = -d;
            if (depth > max_pen_clamp) continue;
            JPH::Vec3 n2_local(g[0], g[1], g[2]);
            JPH::Vec3 n1_in_2 = T1to2.Multiply3x3(JPH::Vec3(sp.nrm[0], sp.nrm[1], sp.nrm[2]));
            if (n1_in_2.Dot(n2_local) > 0.35f) continue; /* Reject opposite-wall false penetration */
            JPH::Vec3 n2_w = inT2.Multiply3x3(n2_local).Normalized();
            JPH::Vec3 p1_w = inT1 * JPH::Vec3(sp.pos[0], sp.pos[1], sp.pos[2]);
            JPH::Vec3 p2_w = p1_w + n2_w * depth;
            /* Moving shape 2 out of shape 1 moves along -n2_w */
            cands[ccount++] = { p1_w, p2_w, -n2_w, depth };
        }
    }

    /* Pass B: samples of Shape 2 tested against SDF of Shape 1 */
    for (size_t i = 0; i < s2->samples.size() && ccount < 128u; ++i) {
        const M19SamplePt& sp = s2->samples[i];
        JPH::Vec3 p1 = T2to1 * JPH::Vec3(sp.pos[0], sp.pos[1], sp.pos[2]);
        if (p1.GetX() < s1->sdf.aabb_min[0] || p1.GetX() > s1->sdf.aabb_max[0] ||
            p1.GetY() < s1->sdf.aabb_min[1] || p1.GetY() > s1->sdf.aabb_max[1] ||
            p1.GetZ() < s1->sdf.aabb_min[2] || p1.GetZ() > s1->sdf.aabb_max[2]) continue;
        float q[3] = { p1.GetX(), p1.GetY(), p1.GetZ() };
        float g[3];
        float d = sage_phys_mesh_sdf_sample(&s1->sdf, q, g);
        if (d < max_sep) {
            float depth = -d;
            if (depth > max_pen_clamp) continue;
            JPH::Vec3 n1_local(g[0], g[1], g[2]);
            JPH::Vec3 n2_in_1 = T2to1.Multiply3x3(JPH::Vec3(sp.nrm[0], sp.nrm[1], sp.nrm[2]));
            if (n2_in_1.Dot(n1_local) > 0.35f) continue;
            JPH::Vec3 n1_w = inT1.Multiply3x3(n1_local).Normalized();
            JPH::Vec3 p2_w = inT2 * JPH::Vec3(sp.pos[0], sp.pos[1], sp.pos[2]);
            JPH::Vec3 p1_w = p2_w + n1_w * depth;
            /* Moving shape 2 out of shape 1 moves along +n1_w */
            cands[ccount++] = { p1_w, p2_w, n1_w, depth };
        }
    }

    m19_emit_reduced_contacts(cands, ccount, sub1.GetID(), sub2.GetID(), ioCollector);
}

/* Tier C1: SDF-Mesh vs Sphere (exact O(1) SDF query — ideal for marbles in hollow bowl!) */
static void collide_sdf_vs_sphere(const JPH::Shape* inShape1, const JPH::Shape* inShape2,
                                  JPH::Vec3Arg, JPH::Vec3Arg,
                                  JPH::Mat44Arg inT1, JPH::Mat44Arg inT2,
                                  const JPH::SubShapeIDCreator& sub1, const JPH::SubShapeIDCreator& sub2,
                                  const JPH::CollideShapeSettings& settings,
                                  JPH::CollideShapeCollector& ioCollector, const JPH::ShapeFilter&) {
    const auto* s1 = static_cast<const SageSdfMeshShape*>(inShape1);
    const auto* sph = static_cast<const JPH::SphereShape*>(inShape2);
    float rad = sph->GetRadius();
    JPH::Mat44 invT1 = inT1.InversedRotationTranslation();
    JPH::Vec3 c_w = inT2.GetTranslation();
    JPH::Vec3 c1 = invT1 * c_w;

    /* Primary center query + 6 surface probes around sphere to catch curved concave rims cleanly */
    M19ContactCand cands[16];
    uint32_t ccount = 0u;
    {
        float p[3] = { c1.GetX(), c1.GetY(), c1.GetZ() };
        float g[3];
        float d = sage_phys_mesh_sdf_sample(&s1->sdf, p, g);
        if (d < rad + settings.mMaxSeparationDistance) {
            float depth = rad - d;
            JPH::Vec3 n1_w = inT1.Multiply3x3(JPH::Vec3(g[0], g[1], g[2])).Normalized();
            JPH::Vec3 p1_w = c_w - n1_w * d;
            JPH::Vec3 p2_w = c_w - n1_w * rad;
            cands[ccount++] = { p1_w, p2_w, n1_w, depth };
        }
    }
    static const float kDirs[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
    for (int k = 0; k < 6 && ccount < 16u; ++k) {
        JPH::Vec3 sp_local = c1 + JPH::Vec3(kDirs[k][0] * rad, kDirs[k][1] * rad, kDirs[k][2] * rad);
        float p[3] = { sp_local.GetX(), sp_local.GetY(), sp_local.GetZ() };
        float g[3];
        float d = sage_phys_mesh_sdf_sample(&s1->sdf, p, g);
        if (d < settings.mMaxSeparationDistance) {
            float depth = -d;
            JPH::Vec3 n1_w = inT1.Multiply3x3(JPH::Vec3(g[0], g[1], g[2])).Normalized();
            JPH::Vec3 p2_w = inT1 * sp_local;
            JPH::Vec3 p1_w = p2_w + n1_w * depth;
            cands[ccount++] = { p1_w, p2_w, n1_w, depth };
        }
    }
    m19_emit_reduced_contacts(cands, ccount, sub1.GetID(), sub2.GetID(), ioCollector);
}

/* Tier C1: SDF-Mesh vs Box (dual analytic box SDF + box corners/edges vs mesh SDF) */
static void collide_sdf_vs_box(const JPH::Shape* inShape1, const JPH::Shape* inShape2,
                               JPH::Vec3Arg, JPH::Vec3Arg,
                               JPH::Mat44Arg inT1, JPH::Mat44Arg inT2,
                               const JPH::SubShapeIDCreator& sub1, const JPH::SubShapeIDCreator& sub2,
                               const JPH::CollideShapeSettings& settings,
                               JPH::CollideShapeCollector& ioCollector, const JPH::ShapeFilter&) {
    const auto* s1 = static_cast<const SageSdfMeshShape*>(inShape1);
    const auto* box = static_cast<const JPH::BoxShape*>(inShape2);
    JPH::Vec3 he = box->GetHalfExtent();
    const float max_sep = settings.mMaxSeparationDistance;

    JPH::Mat44 invT2 = inT2.InversedRotationTranslation();
    JPH::Mat44 invT1 = inT1.InversedRotationTranslation();
    JPH::Mat44 T1to2 = invT2 * inT1;
    JPH::Mat44 T2to1 = invT1 * inT2;

    JPH::AABox b1_in_2 = s1->local_bounds.Transformed(T1to2);
    if (!m19_aabb_overlap(b1_in_2, JPH::AABox(-he, he), max_sep + 0.01f)) return;

    M19ContactCand cands[128];
    uint32_t ccount = 0u;

    /* Pass A: Mesh 1 sample points against analytic Box 2 SDF */
    for (size_t i = 0; i < s1->samples.size() && ccount < 110u; ++i) {
        const M19SamplePt& sp = s1->samples[i];
        JPH::Vec3 p2 = T1to2 * JPH::Vec3(sp.pos[0], sp.pos[1], sp.pos[2]);
        float dx = std::fabs(p2.GetX()) - he.GetX();
        float dy = std::fabs(p2.GetY()) - he.GetY();
        float dz = std::fabs(p2.GetZ()) - he.GetZ();
        float max_d = std::fmax(dx, std::fmax(dy, dz));
        if (max_d < max_sep) {
            float depth = -max_d;
            JPH::Vec3 n2_local;
            if (dx >= dy && dx >= dz) n2_local = JPH::Vec3(p2.GetX() >= 0.0f ? 1.0f : -1.0f, 0.0f, 0.0f);
            else if (dy >= dx && dy >= dz) n2_local = JPH::Vec3(0.0f, p2.GetY() >= 0.0f ? 1.0f : -1.0f, 0.0f);
            else n2_local = JPH::Vec3(0.0f, 0.0f, p2.GetZ() >= 0.0f ? 1.0f : -1.0f);

            JPH::Vec3 n2_w = inT2.Multiply3x3(n2_local).Normalized();
            JPH::Vec3 p1_w = inT1 * JPH::Vec3(sp.pos[0], sp.pos[1], sp.pos[2]);
            JPH::Vec3 p2_w = p1_w + n2_w * depth;
            cands[ccount++] = { p1_w, p2_w, -n2_w, depth };
        }
    }

    /* Pass B: Box 2 corners & face centers against Mesh 1 SDF (catches small boxes/pegs inside concave meshes) */
    for (int c = 0; c < 8 && ccount < 128u; ++c) {
        JPH::Vec3 bp((c & 1) ? he.GetX() : -he.GetX(),
                     (c & 2) ? he.GetY() : -he.GetY(),
                     (c & 4) ? he.GetZ() : -he.GetZ());
        JPH::Vec3 p1 = T2to1 * bp;
        float q[3] = { p1.GetX(), p1.GetY(), p1.GetZ() };
        float g[3];
        float d = sage_phys_mesh_sdf_sample(&s1->sdf, q, g);
        if (d < max_sep) {
            float depth = -d;
            JPH::Vec3 n1_w = inT1.Multiply3x3(JPH::Vec3(g[0], g[1], g[2])).Normalized();
            JPH::Vec3 p2_w = inT2 * bp;
            JPH::Vec3 p1_w = p2_w + n1_w * depth;
            cands[ccount++] = { p1_w, p2_w, n1_w, depth };
        }
    }

    m19_emit_reduced_contacts(cands, ccount, sub1.GetID(), sub2.GetID(), ioCollector);
}

/* Tier C1/C2 generic helper: collide a linear BVH against any Jolt shape using TriangleShape dispatch! */
static void collide_bvh_vs_jolt_shape(const SagePhysTriBvh& bvh,
                                      const JPH::Shape* inShape2,
                                      JPH::Vec3Arg inScale2,
                                      JPH::Mat44Arg inT1, JPH::Mat44Arg inT2,
                                      const JPH::SubShapeIDCreator& sub1, const JPH::SubShapeIDCreator& sub2,
                                      const JPH::CollideShapeSettings& settings,
                                      JPH::CollideShapeCollector& ioCollector,
                                      const JPH::ShapeFilter& inShapeFilter) {
    if (bvh.node_count == 0u) return;
    JPH::Mat44 invT1 = inT1.InversedRotationTranslation();
    JPH::Mat44 T2to1 = invT1 * inT2;
    JPH::AABox b2_in_1 = inShape2->GetWorldSpaceBounds(T2to1, inScale2);
    float pad = settings.mMaxSeparationDistance + 0.01f;

    uint32_t stack[64];
    int sp = 0;
    stack[sp++] = 0u;
    while (sp > 0) {
        const SagePhysBvhNode& nd = bvh.nodes[stack[--sp]];
        JPH::AABox nbox(JPH::Vec3(nd.aabb_min[0], nd.aabb_min[1], nd.aabb_min[2]),
                        JPH::Vec3(nd.aabb_max[0], nd.aabb_max[1], nd.aabb_max[2]));
        if (!m19_aabb_overlap(nbox, b2_in_1, pad)) continue;
        if (nd.count > 0u) {
            for (uint32_t i = 0u; i < nd.count; ++i) {
                const SagePhysBvhTri& tr = bvh.tris[nd.left_or_first + i];
                JPH::TriangleShape tri_shape(
                    JPH::Vec3(tr.v0[0], tr.v0[1], tr.v0[2]),
                    JPH::Vec3(tr.v1[0], tr.v1[1], tr.v1[2]),
                    JPH::Vec3(tr.v2[0], tr.v2[1], tr.v2[2]), 0.0f);
                JPH::CollisionDispatch::sCollideShapeVsShape(
                    &tri_shape, inShape2, JPH::Vec3::sOne(), inScale2,
                    inT1, inT2, sub1, sub2, settings, ioCollector, inShapeFilter);
            }
        } else if (sp + 2 <= 64) {
            stack[sp++] = nd.left_or_first + 1u;
            stack[sp++] = nd.left_or_first;
        }
    }
}

static void collide_sdf_vs_generic(const JPH::Shape* inShape1, const JPH::Shape* inShape2,
                                   JPH::Vec3Arg, JPH::Vec3Arg inScale2,
                                   JPH::Mat44Arg inT1, JPH::Mat44Arg inT2,
                                   const JPH::SubShapeIDCreator& sub1, const JPH::SubShapeIDCreator& sub2,
                                   const JPH::CollideShapeSettings& settings,
                                   JPH::CollideShapeCollector& ioCollector, const JPH::ShapeFilter& filter) {
    const auto* s1 = static_cast<const SageSdfMeshShape*>(inShape1);
    collide_bvh_vs_jolt_shape(s1->bvh, inShape2, inScale2, inT1, inT2, sub1, sub2, settings, ioCollector, filter);
}

static void collide_tribvh_vs_generic(const JPH::Shape* inShape1, const JPH::Shape* inShape2,
                                      JPH::Vec3Arg, JPH::Vec3Arg inScale2,
                                      JPH::Mat44Arg inT1, JPH::Mat44Arg inT2,
                                      const JPH::SubShapeIDCreator& sub1, const JPH::SubShapeIDCreator& sub2,
                                      const JPH::CollideShapeSettings& settings,
                                      JPH::CollideShapeCollector& ioCollector, const JPH::ShapeFilter& filter) {
    const auto* s1 = static_cast<const SageTriBvhMeshShape*>(inShape1);
    collide_bvh_vs_jolt_shape(s1->bvh, inShape2, inScale2, inT1, inT2, sub1, sub2, settings, ioCollector, filter);
}

/* Tier C2: Direct Dual-Tree Linear BVH vs Linear BVH (Möller tri-tri + penetration estimate) */
static void collide_tribvh_vs_tribvh(const JPH::Shape* inShape1, const JPH::Shape* inShape2,
                                     JPH::Vec3Arg, JPH::Vec3Arg,
                                     JPH::Mat44Arg inT1, JPH::Mat44Arg inT2,
                                     const JPH::SubShapeIDCreator& sub1, const JPH::SubShapeIDCreator& sub2,
                                     const JPH::CollideShapeSettings& settings,
                                     JPH::CollideShapeCollector& ioCollector, const JPH::ShapeFilter&) {
    const auto* s1 = static_cast<const SageTriBvhMeshShape*>(inShape1);
    const auto* s2 = static_cast<const SageTriBvhMeshShape*>(inShape2);
    if (s1->bvh.node_count == 0u || s2->bvh.node_count == 0u) return;

    JPH::Mat44 invT1 = inT1.InversedRotationTranslation();
    JPH::Mat44 T2to1 = invT1 * inT2;
    const float pad = settings.mMaxSeparationDistance + 0.005f;

    struct NodePair { uint32_t a; uint32_t b; };
    NodePair stack[256];
    int sp = 0;
    stack[sp++] = { 0u, 0u };

    M19ContactCand cands[128];
    uint32_t ccount = 0u;

    while (sp > 0 && ccount < 128u) {
        NodePair np = stack[--sp];
        const SagePhysBvhNode& na = s1->bvh.nodes[np.a];
        const SagePhysBvhNode& nb = s2->bvh.nodes[np.b];

        JPH::AABox box_a(JPH::Vec3(na.aabb_min[0], na.aabb_min[1], na.aabb_min[2]),
                         JPH::Vec3(na.aabb_max[0], na.aabb_max[1], na.aabb_max[2]));
        JPH::AABox box_b_in_a = JPH::AABox(JPH::Vec3(nb.aabb_min[0], nb.aabb_min[1], nb.aabb_min[2]),
                                           JPH::Vec3(nb.aabb_max[0], nb.aabb_max[1], nb.aabb_max[2])).Transformed(T2to1);
        if (!m19_aabb_overlap(box_a, box_b_in_a, pad)) continue;

        if (na.count > 0u && nb.count > 0u) {
            for (uint32_t ia = 0u; ia < na.count && ccount < 128u; ++ia) {
                const SagePhysBvhTri& ta = s1->bvh.tris[na.left_or_first + ia];
                for (uint32_t ib = 0u; ib < nb.count && ccount < 128u; ++ib) {
                    const SagePhysBvhTri& tb = s2->bvh.tris[nb.left_or_first + ib];
                    /* Transform tri B into A's local space */
                    JPH::Vec3 b0 = T2to1 * JPH::Vec3(tb.v0[0], tb.v0[1], tb.v0[2]);
                    JPH::Vec3 b1 = T2to1 * JPH::Vec3(tb.v1[0], tb.v1[1], tb.v1[2]);
                    JPH::Vec3 b2 = T2to1 * JPH::Vec3(tb.v2[0], tb.v2[1], tb.v2[2]);
                    float b0f[3] = { b0.GetX(), b0.GetY(), b0.GetZ() };
                    float b1f[3] = { b1.GetX(), b1.GetY(), b1.GetZ() };
                    float b2f[3] = { b2.GetX(), b2.GetY(), b2.GetZ() };
                    float ipt[3];
                    if (sage_phys_tri_tri_intersect(ta.v0, ta.v1, ta.v2, b0f, b1f, b2f, ipt)) {
                        JPH::Vec3 na_v(ta.normal[0], ta.normal[1], ta.normal[2]);
                        JPH::Vec3 nb_in_a = T2to1.Multiply3x3(JPH::Vec3(tb.normal[0], tb.normal[1], tb.normal[2]));
                        /* Separating direction moving shape 2 out of shape 1 */
                        JPH::Vec3 sep = na_v - nb_in_a;
                        float sl = sep.Length();
                        if (sl < 1e-4f) sep = na_v;
                        else sep /= sl;
                        /* Penetration depth estimated from deepest vertex behind opposite triangle plane */
                        JPH::Vec3 a_v[3] = {
                            JPH::Vec3(ta.v0[0], ta.v0[1], ta.v0[2]),
                            JPH::Vec3(ta.v1[0], ta.v1[1], ta.v1[2]),
                            JPH::Vec3(ta.v2[0], ta.v2[1], ta.v2[2])
                        };
                        JPH::Vec3 b_v[3] = { b0, b1, b2 };
                        float max_p = 0.002f;
                        for (int k = 0; k < 3; ++k) {
                            float pa = -(b_v[k] - a_v[0]).Dot(na_v);
                            float pb = -(a_v[k] - b_v[0]).Dot(nb_in_a);
                            if (pa > max_p && pa < 0.08f) max_p = pa;
                            if (pb > max_p && pb < 0.08f) max_p = pb;
                        }
                        JPH::Vec3 ip_w = inT1 * JPH::Vec3(ipt[0], ipt[1], ipt[2]);
                        JPH::Vec3 axis_w = inT1.Multiply3x3(sep).Normalized();
                        cands[ccount++] = { ip_w + axis_w * (0.5f * max_p), ip_w - axis_w * (0.5f * max_p), axis_w, max_p };
                    }
                }
            }
        } else if (na.count == 0u && (nb.count > 0u || box_a.GetSize().LengthSq() >= box_b_in_a.GetSize().LengthSq())) {
            if (sp + 2 <= 256) {
                stack[sp++] = { na.left_or_first + 1u, np.b };
                stack[sp++] = { na.left_or_first, np.b };
            }
        } else {
            if (sp + 2 <= 256) {
                stack[sp++] = { np.a, nb.left_or_first + 1u };
                stack[sp++] = { np.a, nb.left_or_first };
            }
        }
    }

    m19_emit_reduced_contacts(cands, ccount, sub1.GetID(), sub2.GetID(), ioCollector);
}

static void m19_register_jolt_custom_shapes() {
    /* Register Tier C1 (User1 = Shared SDF) & Tier C2 (User2 = Direct Linear Tri-BVH) */
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User1, JPH::EShapeSubType::User1, collide_sdf_vs_sdf);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User1, JPH::EShapeSubType::Sphere, collide_sdf_vs_sphere);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::Sphere, JPH::EShapeSubType::User1, JPH::CollisionDispatch::sReversedCollideShape);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User1, JPH::EShapeSubType::Box, collide_sdf_vs_box);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::Box, JPH::EShapeSubType::User1, JPH::CollisionDispatch::sReversedCollideShape);

    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User2, JPH::EShapeSubType::User2, collide_tribvh_vs_tribvh);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User1, JPH::EShapeSubType::User2, collide_sdf_vs_generic);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User2, JPH::EShapeSubType::User1, JPH::CollisionDispatch::sReversedCollideShape);

    /* Register remaining convexes & static mesh/heightfield against both User1 and User2 */
    for (JPH::EShapeSubType st : JPH::sConvexSubShapeTypes) {
        if (st != JPH::EShapeSubType::Sphere && st != JPH::EShapeSubType::Box) {
            JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User1, st, collide_sdf_vs_generic);
            JPH::CollisionDispatch::sRegisterCollideShape(st, JPH::EShapeSubType::User1, JPH::CollisionDispatch::sReversedCollideShape);
        }
        JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User2, st, collide_tribvh_vs_generic);
        JPH::CollisionDispatch::sRegisterCollideShape(st, JPH::EShapeSubType::User2, JPH::CollisionDispatch::sReversedCollideShape);
    }
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User1, JPH::EShapeSubType::Mesh, collide_sdf_vs_generic);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::Mesh, JPH::EShapeSubType::User1, JPH::CollisionDispatch::sReversedCollideShape);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::User2, JPH::EShapeSubType::Mesh, collide_tribvh_vs_generic);
    JPH::CollisionDispatch::sRegisterCollideShape(JPH::EShapeSubType::Mesh, JPH::EShapeSubType::User2, JPH::CollisionDispatch::sReversedCollideShape);
}

/* =========================================================================
 * SAGEPHY1 v2 Mass Trailer (fixed 64 bytes right before Jolt shape stream)
 * =========================================================================*/
typedef struct SagePhysBlobV2HeaderExt {
    float signed_volume_m3;
    float mass_kg;
    float center_of_mass_m[3];
    float inertia_tensor_kg_m2[9];
    uint32_t hull_count;
    uint32_t flags;
} SagePhysBlobV2HeaderExt;

static JPH::ShapeSettings::ShapeResult build_compound_hulls_shape(
    const float* positions_xyz, uint32_t vertex_count,
    const uint32_t* indices, uint32_t index_count,
    const SagePhysDecompConfig* config, float density_kg_m3,
    SagePhysMeshMassProperties* out_mp, uint32_t* out_hull_count)
{
    SagePhysMeshMassProperties mp;
    if (sage_phys_compute_mesh_mass_properties(positions_xyz, vertex_count, indices, index_count,
                                               density_kg_m3 > 0.0f ? density_kg_m3 : 1000.0f, &mp) != SAGE_OK) {
        return JPH::ShapeSettings::ShapeResult();
    }
    if (out_mp) *out_mp = mp;

    SagePhysConvexDecompResult decomp;
    if (sage_phys_decompose_mesh(positions_xyz, vertex_count, indices, index_count, config, &decomp) != SAGE_OK) {
        return JPH::ShapeSettings::ShapeResult();
    }

    JPH::StaticCompoundShapeSettings compound;
    uint32_t added = 0u;
    for (uint32_t h = 0u; h < decomp.hull_count; ++h) {
        const SagePhysConvexHullData& hd = decomp.hulls[h];
        if (hd.vertex_count < 4u) continue;
        JPH::Array<JPH::Vec3> pts;
        pts.reserve(hd.vertex_count);
        for (uint32_t i = 0u; i < hd.vertex_count; ++i) {
            pts.push_back(JPH::Vec3(hd.vertices_xyz[i * 3u + 0u],
                                    hd.vertices_xyz[i * 3u + 1u],
                                    hd.vertices_xyz[i * 3u + 2u]));
        }
        float min_ext = std::fmin(hd.aabb_max[0] - hd.aabb_min[0],
                        std::fmin(hd.aabb_max[1] - hd.aabb_min[1], hd.aabb_max[2] - hd.aabb_min[2]));
        float cr = std::fmin(JPH::cDefaultConvexRadius, std::fmax(0.002f, min_ext * 0.25f));
        JPH::ConvexHullShapeSettings hset(pts, cr);
        JPH::ShapeSettings::ShapeResult hr = hset.Create();
        if (!hr.HasError() && hr.Get() != nullptr) {
            compound.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), hr.Get());
            added++;
        }
    }
    sage_phys_decomp_free(&decomp);
    if (out_hull_count) *out_hull_count = added;
    if (added == 0u) return JPH::ShapeSettings::ShapeResult();

    JPH::ShapeSettings::ShapeResult cr = compound.Create();
    if (cr.HasError() || cr.Get() == nullptr) return cr;

    /* Align compound center of mass to exact Mirtich closed-mesh COM */
    JPH::Vec3 desired_com(mp.center_of_mass_m[0], mp.center_of_mass_m[1], mp.center_of_mass_m[2]);
    JPH::Vec3 delta = desired_com - cr.Get()->GetCenterOfMass();
    if (delta.LengthSq() > 1e-10f) {
        JPH::OffsetCenterOfMassShapeSettings ocom(delta, cr.Get());
        return ocom.Create();
    }
    return cr;
}

} // namespace

struct SagePhysMeshArchetype {
    SagePhysMeshCollisionPolicy policy;
    JPH::ShapeRefC shape;
    SagePhysMeshMassProperties mass_props;
    int has_exact_mass_props;
    size_t memory_bytes;
};

/* Helper: add body with optional exact Mirtich inertia override */
static SageResult add_body_with_shape_ex(SagePhysicsWorld* physics,
                                         SageEntity entity,
                                         const SagePhysicsBody* body,
                                         const SageTransform* transform,
                                         JPH::ShapeRefC shape_ref,
                                         const SagePhysMeshMassProperties* exact_mp) {
    if (!ensure_slot_capacity(physics) || !ensure_record_capacity(physics))
        return SAGE_ERR_NOMEM;
    if (shape_ref == nullptr) return SAGE_ERR_PHYSICS;

    BodyRecord* record = static_cast<BodyRecord*>(std::calloc(1, sizeof(BodyRecord)));
    if (!record) return SAGE_ERR_NOMEM;

    const bool kinematic = (body->flags & SAGE_PHYSICS_BODY_KINEMATIC) != 0;
    const bool is_static = !kinematic &&
                           ((body->flags & SAGE_PHYSICS_BODY_STATIC) != 0 ||
                            body->mass_kg <= 0.0f);
    const bool is_dynamic = !kinematic && !is_static;
    const bool is_sensor = (body->flags & SAGE_PHYSICS_BODY_TRIGGER) != 0;

    const JPH::EMotionType motion_type =
        is_static ? JPH::EMotionType::Static
                  : (kinematic ? JPH::EMotionType::Kinematic : JPH::EMotionType::Dynamic);
    const JPH::ObjectLayer layer = is_static ? Layers::NON_MOVING : Layers::MOVING;
    const JPH::EActivation activation =
        is_static ? JPH::EActivation::DontActivate : JPH::EActivation::Activate;

    JPH::RVec3 pos;
    JPH::Quat rot;
    to_jolt_pose(*transform, &pos, &rot);

    JPH::BodyCreationSettings settings(shape_ref, pos, rot, motion_type, layer);
    settings.mFriction = body->friction;
    settings.mRestitution = body->restitution;
    settings.mLinearDamping = 0.05f;
    settings.mAngularDamping = 0.05f;
    settings.mIsSensor = is_sensor;
    if (is_sensor && !is_dynamic) {
        settings.mCollideKinematicVsNonDynamic = true;
    }
    if (is_dynamic) {
        if (exact_mp) {
            settings.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
            settings.mMassPropertiesOverride = to_jolt_mass_props(*exact_mp, body->mass_kg);
        } else {
            settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
            settings.mMassPropertiesOverride.mMass = body->mass_kg;
        }
    }
    settings.mUserData = static_cast<JPH::uint64>(reinterpret_cast<uintptr_t>(record));

    JPH::BodyInterface& body_interface = physics->physics_system.GetBodyInterface();
    const JPH::BodyID body_id = body_interface.CreateAndAddBody(settings, activation);
    if (body_id.IsInvalid()) {
        std::free(record);
        return SAGE_ERR_LIMIT;
    }

    uint32_t slot;
    if (physics->free_slot_count > 0) {
        slot = physics->free_slots[--physics->free_slot_count];
    } else {
        if (physics->slot_used == UINT32_MAX) {
            body_interface.RemoveBody(body_id);
            body_interface.DestroyBody(body_id);
            std::free(record);
            return SAGE_ERR_LIMIT;
        }
        slot = physics->slot_used++;
    }
    const uint32_t dense = physics->record_count++;
    const uint64_t handle = make_body_handle(slot, physics->slot_generations[slot]);

    record->entity = entity;
    record->handle = handle;
    record->slot = slot;
    record->flags = body->flags;
    record->material_tag = body->material_tag;
    record->collision_layer = body->collision_layer ? body->collision_layer : SAGE_PHYS_LAYER_DEFAULT;
    record->collision_mask = body->collision_mask ? body->collision_mask : SAGE_PHYS_MASK_ALL;
    record->body_id = body_id;
    record->is_dynamic = is_dynamic;
    record->is_kinematic = kinematic;

    physics->records[dense] = record;
    physics->slot_to_dense[slot] = dense;

    SagePhysicsBody updated = *body;
    updated.backend_handle = handle;
    const SageResult result = sage_ecs_physics_body_set(physics->ecs_world, entity, &updated);
    if (result != SAGE_OK) {
        erase_record_at(physics, dense);
        return result;
    }
    return SAGE_OK;
}

/* =========================================================================
 * M19 Public C99 API Implementations
 * =========================================================================*/
extern "C" SageResult sage_phys_body_add_triangle_mesh_ex(SagePhysicsWorld* physics,
                                                          SageEntity entity,
                                                          const float* positions_xyz,
                                                          uint32_t vertex_count,
                                                          const uint32_t* indices,
                                                          uint32_t index_count,
                                                          const uint16_t* tri_material_ids,
                                                          const SagePhysTriangleMaterial* materials,
                                                          uint32_t material_count) {
    if (!physics || !physics->ecs_world || !positions_xyz || !indices ||
        vertex_count < 3u || index_count < 3u || (index_count % 3u) != 0u) return SAGE_ERR_ARGUMENT;
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform) return SAGE_ERR_NOT_FOUND;
    if (body->backend_handle != 0 || !valid_body_scalars(*body) || !finite_transform(*transform))
        return SAGE_ERR_ARGUMENT;

    JPH::VertexList verts;
    verts.reserve(vertex_count);
    for (uint32_t i = 0u; i < vertex_count; ++i) {
        verts.push_back(JPH::Float3(positions_xyz[i * 3u], positions_xyz[i * 3u + 1u], positions_xyz[i * 3u + 2u]));
    }
    JPH::PhysicsMaterialList mat_list;
    if (materials && material_count > 0u) {
        mat_list.reserve(material_count);
        for (uint32_t m = 0u; m < material_count; ++m) {
            mat_list.push_back(new SagePhysicsMaterial(materials[m]));
        }
    }
    JPH::IndexedTriangleList tris;
    uint32_t tri_count = index_count / 3u;
    tris.reserve(tri_count);
    for (uint32_t t = 0u; t < tri_count; ++t) {
        uint32_t i0 = indices[t * 3u + 0u], i1 = indices[t * 3u + 1u], i2 = indices[t * 3u + 2u];
        if (i0 >= vertex_count || i1 >= vertex_count || i2 >= vertex_count) return SAGE_ERR_ARGUMENT;
        uint32_t mid = (tri_material_ids && material_count > 0u)
            ? (uint32_t)(tri_material_ids[t] < material_count ? tri_material_ids[t] : 0u)
            : 0u;
        tris.push_back(JPH::IndexedTriangle(i0, i1, i2, mid));
    }
    JPH::MeshShapeSettings mesh_settings(verts, tris, mat_list);
    JPH::ShapeSettings::ShapeResult res = mesh_settings.Create();
    if (res.HasError() || res.Get() == nullptr) return SAGE_ERR_PHYSICS;

    SagePhysicsBody static_body = *body;
    static_body.flags |= SAGE_PHYSICS_BODY_STATIC;
    static_body.mass_kg = 0.0f;
    return add_body_with_shape(physics, entity, &static_body, transform, res.Get());
}

extern "C" SageResult sage_phys_bake_compound_hulls(const float* positions_xyz,
                                                    uint32_t vertex_count,
                                                    const uint32_t* indices,
                                                    uint32_t index_count,
                                                    const SagePhysDecompConfig* config,
                                                    float density_kg_m3,
                                                    uint8_t** out_blob,
                                                    size_t* out_size) {
    if (!positions_xyz || !indices || !out_blob || !out_size ||
        vertex_count < 4u || index_count < 12u || (index_count % 3u) != 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    *out_blob = nullptr;
    *out_size = 0u;
    if (!jolt_runtime_acquire()) return SAGE_ERR_NOMEM;

    SageResult result = SAGE_OK;
    {
        SagePhysMeshMassProperties mp;
        uint32_t hull_count = 0u;
        JPH::ShapeSettings::ShapeResult sr = build_compound_hulls_shape(
            positions_xyz, vertex_count, indices, index_count,
            config, density_kg_m3 > 0.0f ? density_kg_m3 : 1000.0f, &mp, &hull_count);
        if (sr.HasError() || sr.Get() == nullptr) {
            result = SAGE_ERR_PHYSICS;
        } else {
            SageMemStreamOut stream(sizeof(SagePhysBlobHeader) + sizeof(SagePhysBlobV2HeaderExt) + 4096u);
            if (stream.IsFailed()) {
                result = SAGE_ERR_NOMEM;
            } else {
                SagePhysBlobHeader hdr;
                std::memset(&hdr, 0, sizeof(hdr));
                stream.WriteBytes(&hdr, sizeof(hdr));

                SagePhysBlobV2HeaderExt ext;
                std::memset(&ext, 0, sizeof(ext));
                ext.signed_volume_m3 = mp.signed_volume_m3;
                ext.mass_kg = mp.mass_kg;
                std::memcpy(ext.center_of_mass_m, mp.center_of_mass_m, sizeof(ext.center_of_mass_m));
                std::memcpy(ext.inertia_tensor_kg_m2, mp.inertia_tensor_kg_m2, sizeof(ext.inertia_tensor_kg_m2));
                ext.hull_count = hull_count;
                ext.flags = mp.is_watertight ? 1u : 0u;
                stream.WriteBytes(&ext, sizeof(ext));

                JPH::Shape::ShapeToIDMap shape_map;
                JPH::Shape::MaterialToIDMap material_map;
                sr.Get()->SaveWithChildren(stream, shape_map, material_map);
                if (stream.IsFailed() || stream.size <= sizeof(SagePhysBlobHeader) + sizeof(SagePhysBlobV2HeaderExt)) {
                    result = SAGE_ERR_PHYSICS;
                } else {
                    const size_t payload_bytes = stream.size - sizeof(SagePhysBlobHeader);
                    const JPH::AABox bounds = sr.Get()->GetLocalBounds();
                    std::memcpy(hdr.magic, SAGE_PHYS_BLOB_MAGIC, 8u);
                    hdr.version = SAGE_PHYS_BLOB_VERSION_V2;
                    hdr.kind = (uint32_t)SAGE_PHYS_BLOB_JOLT_COMPOUND_HULLS;
                    hdr.vertex_count = vertex_count;
                    hdr.triangle_count = index_count / 3u;
                    hdr.aabb_min[0] = bounds.mMin.GetX(); hdr.aabb_min[1] = bounds.mMin.GetY(); hdr.aabb_min[2] = bounds.mMin.GetZ();
                    hdr.aabb_max[0] = bounds.mMax.GetX(); hdr.aabb_max[1] = bounds.mMax.GetY(); hdr.aabb_max[2] = bounds.mMax.GetZ();
                    hdr.payload_bytes = (uint32_t)payload_bytes;
                    hdr.payload_crc32 = sage_phys_crc32(stream.data + sizeof(SagePhysBlobHeader), payload_bytes);
                    std::memcpy(stream.data, &hdr, sizeof(hdr));
                    *out_blob = stream.release(out_size);
                }
            }
        }
    }
    jolt_runtime_release();
    return result;
}

extern "C" SagePhysMeshArchetype* sage_phys_archetype_create_render_mesh(
    const float* positions_xyz, uint32_t vertex_count,
    const uint32_t* indices, uint32_t index_count,
    const SagePhysMeshColliderDesc* in_desc)
{
    if (!positions_xyz || !indices || vertex_count < 3u || index_count < 3u || (index_count % 3u) != 0u)
        return nullptr;
    if (!jolt_runtime_acquire()) return nullptr;

    SagePhysMeshColliderDesc desc = in_desc
        ? *in_desc
        : sage_phys_mesh_collider_desc_default(SAGE_PHYS_COLLIDER_DYNAMIC_HULLS);
    float density = desc.density_kg_m3 > 0.0f ? desc.density_kg_m3 : 1000.0f;

    auto* arch = new (std::nothrow) SagePhysMeshArchetype();
    if (!arch) { jolt_runtime_release(); return nullptr; }
    arch->policy = desc.policy;
    arch->has_exact_mass_props = 0;
    arch->memory_bytes = 0u;
    std::memset(&arch->mass_props, 0, sizeof(arch->mass_props));

    bool ok = false;
    switch (desc.policy) {
        case SAGE_PHYS_COLLIDER_STATIC_EXACT: {
            JPH::VertexList verts;
            verts.reserve(vertex_count);
            for (uint32_t i = 0u; i < vertex_count; ++i)
                verts.push_back(JPH::Float3(positions_xyz[i*3u], positions_xyz[i*3u+1u], positions_xyz[i*3u+2u]));
            JPH::PhysicsMaterialList mat_list;
            if (desc.materials && desc.material_count > 0u) {
                for (uint32_t m = 0u; m < desc.material_count; ++m)
                    mat_list.push_back(new SagePhysicsMaterial(desc.materials[m]));
            }
            JPH::IndexedTriangleList tris;
            uint32_t tc = index_count / 3u;
            tris.reserve(tc);
            for (uint32_t t = 0u; t < tc; ++t) {
                uint32_t mid = (desc.tri_material_ids && desc.material_count > 0u)
                    ? (uint32_t)(desc.tri_material_ids[t] < desc.material_count ? desc.tri_material_ids[t] : 0u) : 0u;
                tris.push_back(JPH::IndexedTriangle(indices[t*3u], indices[t*3u+1u], indices[t*3u+2u], mid));
            }
            JPH::MeshShapeSettings ms(verts, tris, mat_list);
            JPH::ShapeSettings::ShapeResult sr = ms.Create();
            if (!sr.HasError() && sr.Get()) {
                arch->shape = sr.Get();
                arch->memory_bytes = sr.Get()->GetStats().mSizeBytes;
                ok = true;
            }
            break;
        }
        case SAGE_PHYS_COLLIDER_CONVEX_HULL: {
            sage_phys_compute_mesh_mass_properties(positions_xyz, vertex_count, indices, index_count, density, &arch->mass_props);
            arch->has_exact_mass_props = 1;
            JPH::Array<JPH::Vec3> pts;
            pts.reserve(vertex_count);
            for (uint32_t i = 0u; i < vertex_count; ++i)
                pts.push_back(JPH::Vec3(positions_xyz[i*3u], positions_xyz[i*3u+1u], positions_xyz[i*3u+2u]));
            JPH::ConvexHullShapeSettings hs(pts, JPH::cDefaultConvexRadius);
            JPH::ShapeSettings::ShapeResult sr = hs.Create();
            if (!sr.HasError() && sr.Get()) {
                JPH::Vec3 dcom = JPH::Vec3(arch->mass_props.center_of_mass_m[0],
                                           arch->mass_props.center_of_mass_m[1],
                                           arch->mass_props.center_of_mass_m[2]) - sr.Get()->GetCenterOfMass();
                if (dcom.LengthSq() > 1e-10f) {
                    JPH::OffsetCenterOfMassShapeSettings ocom(dcom, sr.Get());
                    auto or_ = ocom.Create();
                    arch->shape = (!or_.HasError() && or_.Get()) ? or_.Get() : sr.Get();
                } else {
                    arch->shape = sr.Get();
                }
                JPH::Shape::VisitedShapes vis;
                arch->memory_bytes = arch->shape->GetStatsRecursive(vis).mSizeBytes;
                ok = true;
            }
            break;
        }
        case SAGE_PHYS_COLLIDER_DYNAMIC_HULLS: {
            uint32_t hc = 0u;
            JPH::ShapeSettings::ShapeResult sr = build_compound_hulls_shape(
                positions_xyz, vertex_count, indices, index_count, &desc.decomp, density, &arch->mass_props, &hc);
            if (!sr.HasError() && sr.Get()) {
                arch->shape = sr.Get();
                arch->has_exact_mass_props = 1;
                JPH::Shape::VisitedShapes vis;
                arch->memory_bytes = arch->shape->GetStatsRecursive(vis).mSizeBytes;
                ok = true;
            }
            break;
        }
        case SAGE_PHYS_COLLIDER_DYNAMIC_SDF: {
            JPH::Ref<SageSdfMeshShape> s = new SageSdfMeshShape();
            if (s->Init(positions_xyz, vertex_count, indices, index_count, desc.sdf_resolution, density)) {
                arch->shape = s.GetPtr();
                arch->mass_props = s->mass_props;
                arch->has_exact_mass_props = 1;
                arch->memory_bytes = s->mem_bytes;
                ok = true;
            }
            break;
        }
        case SAGE_PHYS_COLLIDER_DYNAMIC_TRI_BVH: {
            JPH::Ref<SageTriBvhMeshShape> s = new SageTriBvhMeshShape();
            if (s->Init(positions_xyz, vertex_count, indices, index_count, density)) {
                arch->shape = s.GetPtr();
                arch->mass_props = s->mass_props;
                arch->has_exact_mass_props = 1;
                arch->memory_bytes = s->mem_bytes;
                ok = true;
            }
            break;
        }
    }

    if (!ok) {
        delete arch;
        jolt_runtime_release();
        return nullptr;
    }
    return arch;
}

extern "C" SagePhysMeshArchetype* sage_phys_archetype_create_baked(const void* blob, size_t blob_size) {
    if (!blob || blob_size <= sizeof(SagePhysBlobHeader)) return nullptr;
    SagePhysBlobHeader hdr;
    std::memcpy(&hdr, blob, sizeof(hdr));
    if (std::memcmp(hdr.magic, SAGE_PHYS_BLOB_MAGIC, 8u) != 0 ||
        (hdr.version != SAGE_PHYS_BLOB_VERSION && hdr.version != SAGE_PHYS_BLOB_VERSION_V2) ||
        hdr.payload_bytes == 0u ||
        sizeof(SagePhysBlobHeader) + (size_t)hdr.payload_bytes != blob_size) {
        return nullptr;
    }
    const uint8_t* payload = static_cast<const uint8_t*>(blob) + sizeof(SagePhysBlobHeader);
    if (sage_phys_crc32(payload, (size_t)hdr.payload_bytes) != hdr.payload_crc32) return nullptr;

    if (!jolt_runtime_acquire()) return nullptr;
    auto* arch = new (std::nothrow) SagePhysMeshArchetype();
    if (!arch) { jolt_runtime_release(); return nullptr; }
    std::memset(&arch->mass_props, 0, sizeof(arch->mass_props));
    arch->has_exact_mass_props = 0;

    const uint8_t* stream_ptr = payload;
    size_t stream_len = (size_t)hdr.payload_bytes;
    if (hdr.version == SAGE_PHYS_BLOB_VERSION_V2 && hdr.kind == SAGE_PHYS_BLOB_JOLT_COMPOUND_HULLS) {
        if (stream_len <= sizeof(SagePhysBlobV2HeaderExt)) {
            delete arch; jolt_runtime_release(); return nullptr;
        }
        SagePhysBlobV2HeaderExt ext;
        std::memcpy(&ext, stream_ptr, sizeof(ext));
        stream_ptr += sizeof(ext);
        stream_len -= sizeof(ext);
        arch->mass_props.signed_volume_m3 = ext.signed_volume_m3;
        arch->mass_props.mass_kg = ext.mass_kg;
        std::memcpy(arch->mass_props.center_of_mass_m, ext.center_of_mass_m, sizeof(ext.center_of_mass_m));
        std::memcpy(arch->mass_props.inertia_tensor_kg_m2, ext.inertia_tensor_kg_m2, sizeof(ext.inertia_tensor_kg_m2));
        arch->mass_props.is_watertight = (ext.flags & 1u) ? 1 : 0;
        arch->has_exact_mass_props = 1;
        arch->policy = SAGE_PHYS_COLLIDER_DYNAMIC_HULLS;
    } else if (hdr.kind == SAGE_PHYS_BLOB_JOLT_MESH) {
        arch->policy = SAGE_PHYS_COLLIDER_STATIC_EXACT;
    } else {
        arch->policy = SAGE_PHYS_COLLIDER_CONVEX_HULL;
    }

    SageMemStreamIn stream_in(stream_ptr, stream_len);
    JPH::Shape::IDToShapeMap shape_map;
    JPH::Shape::IDToMaterialMap material_map;
    JPH::Shape::ShapeResult sr = JPH::Shape::sRestoreWithChildren(stream_in, shape_map, material_map);
    if (stream_in.IsFailed() || stream_in.IsEOF() || sr.HasError() || sr.Get() == nullptr) {
        delete arch;
        jolt_runtime_release();
        return nullptr;
    }
    arch->shape = sr.Get();
    JPH::Shape::VisitedShapes vis;
    arch->memory_bytes = arch->shape->GetStatsRecursive(vis).mSizeBytes;
    return arch;
}

extern "C" void sage_phys_archetype_destroy(SagePhysMeshArchetype* archetype) {
    if (!archetype) return;
    archetype->shape = nullptr;
    delete archetype;
    jolt_runtime_release();
}

extern "C" size_t sage_phys_archetype_memory_bytes(const SagePhysMeshArchetype* archetype) {
    return archetype ? archetype->memory_bytes : 0u;
}

extern "C" SageResult sage_phys_archetype_mass_properties(const SagePhysMeshArchetype* archetype,
                                                          SagePhysMeshMassProperties* out_props) {
    if (!archetype || !out_props) return SAGE_ERR_ARGUMENT;
    *out_props = archetype->mass_props;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_add_archetype(SagePhysicsWorld* physics,
                                                   SageEntity entity,
                                                   const SagePhysMeshArchetype* archetype) {
    if (!physics || !physics->ecs_world || !archetype || archetype->shape == nullptr)
        return SAGE_ERR_ARGUMENT;
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform) return SAGE_ERR_NOT_FOUND;
    if (body->backend_handle != 0 || !valid_body_scalars(*body) || !finite_transform(*transform))
        return SAGE_ERR_ARGUMENT;

    if (archetype->policy == SAGE_PHYS_COLLIDER_STATIC_EXACT || archetype->shape->MustBeStatic()) {
        SagePhysicsBody sb = *body;
        sb.flags |= SAGE_PHYSICS_BODY_STATIC;
        sb.mass_kg = 0.0f;
        return add_body_with_shape_ex(physics, entity, &sb, transform, archetype->shape, nullptr);
    }
    return add_body_with_shape_ex(physics, entity, body, transform, archetype->shape,
                                  archetype->has_exact_mass_props ? &archetype->mass_props : nullptr);
}

extern "C" SageResult sage_phys_body_add_render_mesh(SagePhysicsWorld* physics,
                                                     SageEntity entity,
                                                     const float* positions_xyz,
                                                     uint32_t vertex_count,
                                                     const uint32_t* indices,
                                                     uint32_t index_count,
                                                     const SagePhysMeshColliderDesc* desc) {
    SagePhysMeshArchetype* arch = sage_phys_archetype_create_render_mesh(
        positions_xyz, vertex_count, indices, index_count, desc);
    if (!arch) return SAGE_ERR_PHYSICS;
    SageResult r = sage_phys_body_add_archetype(physics, entity, arch);
    sage_phys_archetype_destroy(arch);
    return r;
}

extern "C" int32_t sage_phys_body_is_sleeping(const SagePhysicsWorld* physics, SageEntity entity) {
    if (!physics || !physics->ecs_world) return 0;
    const BodyRecord* r = find_live_record(physics, entity);
    if (!r || !r->is_dynamic) return 1;
    return physics->physics_system.GetBodyInterface().IsActive(r->body_id) ? 0 : 1;
}

extern "C" SageResult sage_phys_world_get_stats(const SagePhysicsWorld* physics,
                                                SagePhysWorldStats* out_stats) {
    if (!physics || !out_stats) return SAGE_ERR_ARGUMENT;
    std::memset(out_stats, 0, sizeof(*out_stats));
    out_stats->total_bodies = physics->record_count;
    const JPH::BodyInterface& bi = physics->physics_system.GetBodyInterface();
    JPH::Shape::VisitedShapes vis;
    uint64_t bytes = 0u;
    for (uint32_t i = 0u; i < physics->record_count; ++i) {
        const BodyRecord* r = physics->records[i];
        if (!r) continue;
        if (r->is_dynamic) {
            out_stats->dynamic_bodies++;
            if (bi.IsActive(r->body_id)) out_stats->active_bodies++;
            else out_stats->sleeping_bodies++;
        }
        JPH::ShapeRefC sh = bi.GetShape(r->body_id);
        if (sh != nullptr) {
            bytes += sh->GetStatsRecursive(vis).mSizeBytes;
        }
    }
    out_stats->estimated_shape_bytes = bytes;
    return SAGE_OK;
}

extern "C" uint64_t sage_phys_world_pose_hash64(const SagePhysicsWorld* physics) {
    if (!physics) return 0u;
    uint64_t h = 14695981039346656037ull;
    const JPH::BodyInterface& bi = physics->physics_system.GetBodyInterface();
    for (uint32_t i = 0u; i < physics->record_count; ++i) {
        const BodyRecord* r = physics->records[i];
        if (!r || !r->is_dynamic) continue;
        JPH::RVec3 p;
        JPH::Quat q;
        bi.GetPositionAndRotation(r->body_id, p, q);
        float vals[7] = {
            (float)p.GetX(), (float)p.GetY(), (float)p.GetZ(),
            q.GetX(), q.GetY(), q.GetZ(), q.GetW()
        };
        const uint8_t* b = reinterpret_cast<const uint8_t*>(vals);
        for (size_t k = 0u; k < sizeof(vals); ++k) {
            h ^= (uint64_t)b[k];
            h *= 1099511628211ull;
        }
    }
    return h;
}
