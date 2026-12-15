#include "sage/sage_phys.h"
#include "sage_phys_mesh.h"

#include <Jolt/Jolt.h>

#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/StreamIn.h>
#include <Jolt/Core/StreamOut.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Core/UnorderedSet.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/CollidePointResult.h>
#include <Jolt/Physics/Collision/CollisionDispatch.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/EstimateCollisionResponse.h>
#include <Jolt/Physics/Collision/PhysicsMaterial.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Collision/Shape/TriangleShape.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Constraints/HingeConstraint.h>
#include <Jolt/Physics/Constraints/SixDOFConstraint.h>
#include <Jolt/Physics/Constraints/SliderConstraint.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>

namespace {

constexpr JPH::uint kMaxBodies = 8192u;
constexpr JPH::uint kNumBodyMutexes = 0u;
constexpr JPH::uint kMaxBodyPairs = 32768u;
constexpr JPH::uint kMaxContactConstraints = 16384u;
constexpr size_t kTempAllocatorBytes = 8u * 1024u * 1024u;
constexpr float kMinVelocityForRestitution = 0.2f;

std::mutex g_jolt_runtime_mutex;
uint32_t g_jolt_runtime_refs = 0u;

void jolt_trace_noop(const char*, ...) {}

#ifdef JPH_ENABLE_ASSERTS
bool jolt_assert_failed(const char* expression,
                        const char* message,
                        const char* file,
                        JPH::uint line) {
    std::fprintf(stderr, "Jolt assert failed at %s:%u: (%s) %s\n",
                 file ? file : "?", (unsigned)line,
                 expression ? expression : "",
                 message ? message : "");
    return true;
}
#endif

static void m19_register_jolt_custom_shapes();

static constexpr const char* kSageTriMatDebugName = "SAGE_TRI_MAT";

class SagePhysicsMaterial final : public JPH::PhysicsMaterial {
public:
    SagePhysTriangleMaterial props;
    explicit SagePhysicsMaterial(const SagePhysTriangleMaterial& p) : props(p) {}
    const char* GetDebugName() const override { return kSageTriMatDebugName; }
    JPH::Color GetDebugColor() const override { return JPH::Color::sCyan; }
};

static inline const SagePhysicsMaterial* as_sage_tri_material(const JPH::PhysicsMaterial* mat) {
    if (!mat) return nullptr;
    const char* name = mat->GetDebugName();
    if (name && name[0] == 'S' && std::strcmp(name, kSageTriMatDebugName) == 0) {
        return static_cast<const SagePhysicsMaterial*>(mat);
    }
    return nullptr;
}

static inline float effective_tri_friction(const SagePhysTriangleMaterial& m) {
    float wet = m.wetness < 0.0f ? 0.0f : (m.wetness > 1.0f ? 1.0f : m.wetness);
    float f = m.friction * (1.0f - 0.55f * wet);
    return f < 0.01f ? 0.01f : f;
}

bool jolt_runtime_acquire() {
    std::lock_guard<std::mutex> lock(g_jolt_runtime_mutex);
    if (g_jolt_runtime_refs == 0u) {
        JPH::RegisterDefaultAllocator();
        JPH::Trace = jolt_trace_noop;
#ifdef JPH_ENABLE_ASSERTS
        JPH::AssertFailed = jolt_assert_failed;
#endif
        JPH::Factory* factory = new JPH::Factory();
        if (!factory) return false;
        JPH::Factory::sInstance = factory;
        JPH::RegisterTypes();
        m19_register_jolt_custom_shapes();
    }
    g_jolt_runtime_refs++;
    return true;
}

void jolt_runtime_release() {
    std::lock_guard<std::mutex> lock(g_jolt_runtime_mutex);
    if (g_jolt_runtime_refs == 0u) return;
    g_jolt_runtime_refs--;
    if (g_jolt_runtime_refs == 0u) {
        JPH::UnregisterTypes();
        delete JPH::Factory::sInstance;
        JPH::Factory::sInstance = nullptr;
    }
}

namespace Layers {
static constexpr JPH::ObjectLayer NON_MOVING = 0;
static constexpr JPH::ObjectLayer MOVING = 1;
static constexpr JPH::ObjectLayer NUM_LAYERS = 2;
} // namespace Layers

namespace BroadPhaseLayers {
static constexpr JPH::BroadPhaseLayer NON_MOVING(0);
static constexpr JPH::BroadPhaseLayer MOVING(1);
static constexpr JPH::uint NUM_LAYERS(2);
} // namespace BroadPhaseLayers

class SageObjectLayerPairFilter final : public JPH::ObjectLayerPairFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer inObject1,
                       JPH::ObjectLayer inObject2) const override {
        switch (inObject1) {
            case Layers::NON_MOVING:
                return inObject2 == Layers::MOVING;
            case Layers::MOVING:
                return true;
            default:
                return false;
        }
    }
};

class SageBroadPhaseLayerInterface final : public JPH::BroadPhaseLayerInterface {
public:
    SageBroadPhaseLayerInterface() {
        mObjectToBroadPhase[Layers::NON_MOVING] = BroadPhaseLayers::NON_MOVING;
        mObjectToBroadPhase[Layers::MOVING] = BroadPhaseLayers::MOVING;
    }

    JPH::uint GetNumBroadPhaseLayers() const override {
        return BroadPhaseLayers::NUM_LAYERS;
    }

    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer inLayer) const override {
        return inLayer < Layers::NUM_LAYERS ? mObjectToBroadPhase[inLayer]
                                            : BroadPhaseLayers::MOVING;
    }

#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer inLayer) const override {
        switch ((JPH::BroadPhaseLayer::Type)inLayer) {
            case (JPH::BroadPhaseLayer::Type)BroadPhaseLayers::NON_MOVING:
                return "NON_MOVING";
            case (JPH::BroadPhaseLayer::Type)BroadPhaseLayers::MOVING:
                return "MOVING";
            default:
                return "INVALID";
        }
    }
#endif

private:
    JPH::BroadPhaseLayer mObjectToBroadPhase[Layers::NUM_LAYERS];
};

class SageObjectVsBroadPhaseLayerFilter final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer inLayer1,
                       JPH::BroadPhaseLayer inLayer2) const override {
        switch (inLayer1) {
            case Layers::NON_MOVING:
                return inLayer2 == BroadPhaseLayers::MOVING;
            case Layers::MOVING:
                return true;
            default:
                return false;
        }
    }
};

struct BodyRecord {
    SageEntity entity;
    uint64_t handle;
    uint32_t slot;
    uint32_t flags;
    uint32_t material_tag;
    uint32_t collision_layer;
    uint32_t collision_mask;
    JPH::BodyID body_id;
    bool is_dynamic;
    bool is_kinematic;
};

struct ConstraintRecord {
    uint64_t handle;
    SagePhysicsConstraintType type;
    bool anchored_to_world;
    JPH::Ref<JPH::TwoBodyConstraint> constraint;
};

uint64_t make_body_handle(uint32_t slot, uint32_t generation) {
    return ((uint64_t)generation << 32) | (uint64_t)(slot + 1u);
}

uint32_t body_handle_slot(uint64_t handle) {
    const uint32_t encoded = (uint32_t)(handle & 0xFFFFFFFFu);
    return encoded ? encoded - 1u : UINT32_MAX;
}

uint32_t body_handle_generation(uint64_t handle) {
    return (uint32_t)(handle >> 32);
}

bool finite_transform(const SageTransform& transform) {
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(transform.position_m[i]) ||
            !std::isfinite(transform.scale[i])) return false;
    }
    for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(transform.rotation_xyzw[i])) return false;
    }
    return true;
}

bool valid_body_desc(const SagePhysicsBody& body) {
    if (!std::isfinite(body.mass_kg) || body.mass_kg < 0.0f) return false;
    if (!std::isfinite(body.friction) || body.friction < 0.0f || body.friction > 10.0f ||
        !std::isfinite(body.restitution) || body.restitution < 0.0f ||
        body.restitution > 1.0f) return false;
    if ((body.flags & SAGE_PHYSICS_BODY_STATIC) &&
        (body.flags & SAGE_PHYSICS_BODY_KINEMATIC)) return false;
    switch (body.shape) {
        case SAGE_PHYSICS_SHAPE_BOX:
            return std::isfinite(body.dimensions_m[0]) &&
                   std::isfinite(body.dimensions_m[1]) &&
                   std::isfinite(body.dimensions_m[2]) &&
                   body.dimensions_m[0] > 0.0f &&
                   body.dimensions_m[1] > 0.0f &&
                   body.dimensions_m[2] > 0.0f;
        case SAGE_PHYSICS_SHAPE_SPHERE:
            return std::isfinite(body.dimensions_m[0]) && body.dimensions_m[0] > 0.0f;
        case SAGE_PHYSICS_SHAPE_CAPSULE:
            return std::isfinite(body.dimensions_m[0]) &&
                   std::isfinite(body.dimensions_m[1]) &&
                   body.dimensions_m[0] > 0.0f && body.dimensions_m[1] >= 0.0f;
        default:
            return false;
    }
}

void to_jolt_pose(const SageTransform& transform,
                  JPH::RVec3* out_pos,
                  JPH::Quat* out_rot) {
    *out_pos = JPH::RVec3(transform.position_m[0],
                          transform.position_m[1],
                          transform.position_m[2]);
    JPH::Quat q(transform.rotation_xyzw[0],
                transform.rotation_xyzw[1],
                transform.rotation_xyzw[2],
                transform.rotation_xyzw[3]);
    const float len_sq = q.LengthSq();
    if (len_sq < 1e-12f) {
        *out_rot = JPH::Quat::sIdentity();
    } else {
        *out_rot = q.Normalized();
    }
}

void from_jolt_pose(JPH::RVec3Arg pos,
                    JPH::QuatArg rot,
                    SageTransform* destination) {
    destination->position_m[0] = (float)pos.GetX();
    destination->position_m[1] = (float)pos.GetY();
    destination->position_m[2] = (float)pos.GetZ();
    destination->rotation_xyzw[0] = rot.GetX();
    destination->rotation_xyzw[1] = rot.GetY();
    destination->rotation_xyzw[2] = rot.GetZ();
    destination->rotation_xyzw[3] = rot.GetW();
}

SageTransform* find_transform(SageTransformView* view, SageEntity entity) {
    for (uint32_t i = 0; i < view->count; ++i) {
        if (view->entities[i] == entity) return &view->components[i];
    }
    return NULL;
}

class SageContactListener final : public JPH::ContactListener {
public:
    explicit SageContactListener(SagePhysicsWorld* owner) : m_owner(owner) {}

    JPH::ValidateResult OnContactValidate(const JPH::Body& inBody1,
                                          const JPH::Body& inBody2,
                                          JPH::RVec3Arg /*inBaseOffset*/,
                                          const JPH::CollideShapeResult& /*inCollisionResult*/) override {
        const BodyRecord* r1 =
            reinterpret_cast<const BodyRecord*>(static_cast<uintptr_t>(inBody1.GetUserData()));
        const BodyRecord* r2 =
            reinterpret_cast<const BodyRecord*>(static_cast<uintptr_t>(inBody2.GetUserData()));
        if (r1 && r2) {
            if (((r1->collision_layer & r2->collision_mask) == 0u) ||
                ((r2->collision_layer & r1->collision_mask) == 0u)) {
                return JPH::ValidateResult::RejectAllContactsForThisBodyPair;
            }
        }
        return JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
    }

    void OnContactAdded(const JPH::Body& inBody1,
                        const JPH::Body& inBody2,
                        const JPH::ContactManifold& inManifold,
                        JPH::ContactSettings& ioSettings) override;

    void OnContactPersisted(const JPH::Body& inBody1,
                            const JPH::Body& inBody2,
                            const JPH::ContactManifold& inManifold,
                            JPH::ContactSettings& ioSettings) override;

private:
    void record_manifold(const JPH::Body& inBody1,
                         const JPH::Body& inBody2,
                         const JPH::ContactManifold& inManifold,
                         const JPH::ContactSettings& inSettings);

    SagePhysicsWorld* m_owner;
};

} // namespace

struct SagePhysicsWorld {
    JPH::TempAllocatorImplWithMallocFallback temp_allocator;
    JPH::JobSystemSingleThreaded job_system;
    SageBroadPhaseLayerInterface broad_phase_layer_interface;
    SageObjectVsBroadPhaseLayerFilter object_vs_broadphase_layer_filter;
    SageObjectLayerPairFilter object_vs_object_layer_filter;
    JPH::PhysicsSystem physics_system;
    SageContactListener contact_listener;

    /* Generational slot table pointing into the dense records array. */
    uint32_t* slot_to_dense;
    uint32_t* slot_generations;
    uint32_t* free_slots;
    uint32_t slot_capacity;
    uint32_t slot_used;
    uint32_t free_slot_count;

    BodyRecord** records;
    uint32_t record_count;
    uint32_t record_capacity;

    ConstraintRecord** constraints;
    uint32_t constraint_count;
    uint32_t constraint_capacity;
    uint64_t next_constraint_id;

    std::mutex contact_mutex;
    SageContactEvent* contacts;
    size_t contact_count;
    size_t contact_capacity;
    size_t contact_cursor;

    SageWorld* ecs_world;
    SageResult last_error;
    bool contact_oom;
    bool in_step; /* true while the physics fixed system is executing */

    SagePhysicsWorld()
        : temp_allocator(kTempAllocatorBytes),
          job_system(JPH::cMaxPhysicsJobs),
          contact_listener(this),
          slot_to_dense(NULL),
          slot_generations(NULL),
          free_slots(NULL),
          slot_capacity(0),
          slot_used(0),
          free_slot_count(0),
          records(NULL),
          record_count(0),
          record_capacity(0),
          constraints(NULL),
          constraint_count(0),
          constraint_capacity(0),
          next_constraint_id(1u),
          contacts(NULL),
          contact_count(0),
          contact_capacity(0),
          contact_cursor(0),
          ecs_world(NULL),
          last_error(SAGE_OK),
          contact_oom(false),
          in_step(false) {}
};

namespace {

/* Marks the physics fixed system as executing so body-state calls made from
 * inside a contact callback / solver update return SAGE_ERR_BUSY. */
struct InStepScope {
    explicit InStepScope(SagePhysicsWorld* physics) : physics_(physics) {
        physics_->in_step = true;
    }
    ~InStepScope() { physics_->in_step = false; }
    SagePhysicsWorld* physics_;
};

bool push_contact_locked(SagePhysicsWorld* physics, const SageContactEvent& event) {
    if (physics->contact_count == physics->contact_capacity) {
        const size_t next_cap = physics->contact_capacity ? physics->contact_capacity * 2u : 64u;
        if (next_cap < physics->contact_capacity ||
            next_cap > ((size_t)-1) / sizeof(SageContactEvent)) {
            return false;
        }
        SageContactEvent* next = static_cast<SageContactEvent*>(
            std::realloc(physics->contacts, next_cap * sizeof(SageContactEvent)));
        if (!next) return false;
        physics->contacts = next;
        physics->contact_capacity = next_cap;
    }
    physics->contacts[physics->contact_count++] = event;
    return true;
}

static void apply_per_triangle_materials(const JPH::Body& inBody1,
                                         const JPH::Body& inBody2,
                                         const JPH::ContactManifold& inManifold,
                                         JPH::ContactSettings& ioSettings) {
    const SagePhysicsMaterial* m1 = as_sage_tri_material(inBody1.GetShape()->GetMaterial(inManifold.mSubShapeID1));
    const SagePhysicsMaterial* m2 = as_sage_tri_material(inBody2.GetShape()->GetMaterial(inManifold.mSubShapeID2));
    if (m1 || m2) {
        float f1 = m1 ? effective_tri_friction(m1->props) : inBody1.GetFriction();
        float f2 = m2 ? effective_tri_friction(m2->props) : inBody2.GetFriction();
        float r1 = m1 ? m1->props.restitution : inBody1.GetRestitution();
        float r2 = m2 ? m2->props.restitution : inBody2.GetRestitution();
        ioSettings.mCombinedFriction = std::sqrt(std::fmax(0.0f, f1 * f2));
        ioSettings.mCombinedRestitution = std::fmax(r1, r2);
    }
}

void SageContactListener::OnContactAdded(const JPH::Body& inBody1,
                                         const JPH::Body& inBody2,
                                         const JPH::ContactManifold& inManifold,
                                         JPH::ContactSettings& ioSettings) {
    apply_per_triangle_materials(inBody1, inBody2, inManifold, ioSettings);
    record_manifold(inBody1, inBody2, inManifold, ioSettings);
}

void SageContactListener::OnContactPersisted(const JPH::Body& inBody1,
                                             const JPH::Body& inBody2,
                                             const JPH::ContactManifold& inManifold,
                                             JPH::ContactSettings& ioSettings) {
    apply_per_triangle_materials(inBody1, inBody2, inManifold, ioSettings);
    record_manifold(inBody1, inBody2, inManifold, ioSettings);
}

void SageContactListener::record_manifold(const JPH::Body& inBody1,
                                          const JPH::Body& inBody2,
                                          const JPH::ContactManifold& inManifold,
                                          const JPH::ContactSettings& inSettings) {
    if (!m_owner) return;

    const BodyRecord* record_a =
        reinterpret_cast<const BodyRecord*>(static_cast<uintptr_t>(inBody1.GetUserData()));
    const BodyRecord* record_b =
        reinterpret_cast<const BodyRecord*>(static_cast<uintptr_t>(inBody2.GetUserData()));
    if (!record_a || !record_b) return;

    const JPH::uint point_count = (JPH::uint)inManifold.mRelativeContactPointsOn1.size();
    if (point_count == 0u) return;

    /* Speculative contacts (negative penetration depth) are real narrow-phase
     * hits within the solver's speculative margin: a fast impact can be fully
     * resolved by one (the body bounces before ever penetrating), so they are
     * reported too. Their separation_m is positive (gap in metres); impulse
     * estimation is only meaningful for penetrating manifolds. */
    const bool penetrating = inManifold.mPenetrationDepth >= 0.0f;

    JPH::CollisionEstimationResult estimation;
    const bool estimate_impulse = penetrating && !inSettings.mIsSensor;
    if (estimate_impulse) {
        JPH::EstimateCollisionResponse(inBody1, inBody2, inManifold, estimation,
                                       inSettings, kMinVelocityForRestitution, 4u);
    }

    /* Jolt's mWorldSpaceNormal points from body 1 toward body 2; negate to match
     * SageContactEvent::normal_world_on_b (pointing from B toward A). */
    const JPH::Vec3 normal_on_b = -inManifold.mWorldSpaceNormal;

    std::lock_guard<std::mutex> lock(m_owner->contact_mutex);
    for (JPH::uint i = 0u; i < point_count; ++i) {
        const JPH::RVec3 point_a = inManifold.GetWorldSpaceContactPointOn1(i);
        const JPH::RVec3 point_b = inManifold.GetWorldSpaceContactPointOn2(i);
        const JPH::Vec3 vel_a = inBody1.GetPointVelocity(point_a);
        const JPH::Vec3 vel_b = inBody2.GetPointVelocity(point_b);

        SageContactEvent event;
        event.entity_a = record_a->entity;
        event.entity_b = record_b->entity;
        event.point_a_m[0] = (float)point_a.GetX();
        event.point_a_m[1] = (float)point_a.GetY();
        event.point_a_m[2] = (float)point_a.GetZ();
        event.point_b_m[0] = (float)point_b.GetX();
        event.point_b_m[1] = (float)point_b.GetY();
        event.point_b_m[2] = (float)point_b.GetZ();
        event.normal_world_on_b[0] = normal_on_b.GetX();
        event.normal_world_on_b[1] = normal_on_b.GetY();
        event.normal_world_on_b[2] = normal_on_b.GetZ();
        event.relative_speed_mps = (vel_a - vel_b).Length();
        event.applied_impulse_ns =
            (estimate_impulse && i < estimation.mContactImpulse.size())
                ? std::fabs(estimation.mContactImpulse[i])
                : 0.0f;
        event.separation_m = -inManifold.mPenetrationDepth;
        const SagePhysicsMaterial* m1 = as_sage_tri_material(inBody1.GetShape()->GetMaterial(inManifold.mSubShapeID1));
        const SagePhysicsMaterial* m2 = as_sage_tri_material(inBody2.GetShape()->GetMaterial(inManifold.mSubShapeID2));
        event.material_tag_a = m1 ? m1->props.audio_material_tag : record_a->material_tag;
        event.material_tag_b = m2 ? m2->props.audio_material_tag : record_b->material_tag;

        if (!push_contact_locked(m_owner, event)) {
            m_owner->contact_oom = true;
            return;
        }
    }
}

void destroy_record(SagePhysicsWorld* physics, BodyRecord* record) {
    if (!record) return;
    if (physics && !record->body_id.IsInvalid()) {
        JPH::BodyInterface& body_interface = physics->physics_system.GetBodyInterface();
        if (body_interface.IsAdded(record->body_id)) {
            body_interface.RemoveBody(record->body_id);
        }
        body_interface.DestroyBody(record->body_id);
        record->body_id = JPH::BodyID();
    }
    std::free(record);
}

bool ensure_slot_capacity(SagePhysicsWorld* physics) {
    if (physics->free_slot_count > 0 || physics->slot_used < physics->slot_capacity)
        return true;

    const uint32_t next_cap = physics->slot_capacity ? physics->slot_capacity * 2u : 64u;
    if (next_cap < physics->slot_capacity) return false;

    uint32_t* next_dense = static_cast<uint32_t*>(
        std::realloc(physics->slot_to_dense, (size_t)next_cap * sizeof(uint32_t)));
    if (!next_dense) return false;
    physics->slot_to_dense = next_dense;

    uint32_t* next_gens = static_cast<uint32_t*>(
        std::realloc(physics->slot_generations, (size_t)next_cap * sizeof(uint32_t)));
    if (!next_gens) return false;
    physics->slot_generations = next_gens;

    uint32_t* next_free = static_cast<uint32_t*>(
        std::realloc(physics->free_slots, (size_t)next_cap * sizeof(uint32_t)));
    if (!next_free) return false;
    physics->free_slots = next_free;

    for (uint32_t i = physics->slot_capacity; i < next_cap; ++i) {
        physics->slot_to_dense[i] = UINT32_MAX;
        physics->slot_generations[i] = 1u;
    }
    physics->slot_capacity = next_cap;
    return true;
}

bool ensure_record_capacity(SagePhysicsWorld* physics) {
    if (physics->record_count < physics->record_capacity) return true;
    const uint32_t next_cap = physics->record_capacity ? physics->record_capacity * 2u : 64u;
    if (next_cap < physics->record_capacity) return false;

    BodyRecord** next_records = static_cast<BodyRecord**>(
        std::realloc(physics->records, (size_t)next_cap * sizeof(BodyRecord*)));
    if (!next_records) return false;
    physics->records = next_records;
    physics->record_capacity = next_cap;
    return true;
}

BodyRecord* lookup_record(const SagePhysicsWorld* physics, uint64_t handle) {
    const uint32_t slot = body_handle_slot(handle);
    const uint32_t gen = body_handle_generation(handle);
    if (slot == UINT32_MAX || gen == 0 || slot >= physics->slot_used) return NULL;
    if (physics->slot_generations[slot] != gen) return NULL;
    const uint32_t dense = physics->slot_to_dense[slot];
    if (dense >= physics->record_count) return NULL;
    return physics->records[dense];
}

void erase_record_at(SagePhysicsWorld* physics, uint32_t dense) {
    BodyRecord* target = physics->records[dense];
    const uint32_t slot = target->slot;
    const uint32_t last = physics->record_count - 1u;

    physics->slot_to_dense[slot] = UINT32_MAX;
    uint32_t next_gen = physics->slot_generations[slot] + 1u;
    if (next_gen == 0u) next_gen = 1u;
    physics->slot_generations[slot] = next_gen;
    physics->free_slots[physics->free_slot_count++] = slot;

    if (dense != last) {
        BodyRecord* moved = physics->records[last];
        physics->records[dense] = moved;
        physics->slot_to_dense[moved->slot] = dense;
    }
    physics->record_count--;
    destroy_record(physics, target);
}

BodyRecord* find_live_record(const SagePhysicsWorld* physics, SageEntity entity) {
    if (!physics || !physics->ecs_world) return NULL;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return NULL;
    const SagePhysicsBody* component = sage_ecs_physics_body_get(physics->ecs_world, entity);
    if (!component || !component->backend_handle) return NULL;
    BodyRecord* record = lookup_record(physics, component->backend_handle);
    if (!record || record->entity != entity) return NULL;
    return record;
}

void fixed_update_impl(SageWorld* world, const SageSystemContext* context, void* user_data) {
    SagePhysicsWorld* physics = static_cast<SagePhysicsWorld*>(user_data);
    if (!physics || !context || physics->last_error != SAGE_OK) return;
    InStepScope in_step(physics);

    SageTransformView transforms;
    if (sage_ecs_transform_view(world, &transforms) != SAGE_OK) {
        physics->last_error = SAGE_ERR_PHYSICS;
        return;
    }

    JPH::BodyInterface& body_interface = physics->physics_system.GetBodyInterface();

    for (uint32_t i = 0; i < physics->record_count;) {
        BodyRecord* record = physics->records[i];
        const SagePhysicsBody* component =
            sage_ecs_physics_body_get(world, record->entity);
        SageTransform* transform = find_transform(&transforms, record->entity);
        if (!sage_ecs_entity_alive(world, record->entity) || !component ||
            !transform || component->backend_handle != record->handle) {
            if (component && component->backend_handle == record->handle && !transform) {
                SagePhysicsBody detached = *component;
                detached.backend_handle = 0;
                sage_ecs_physics_body_set(world, record->entity, &detached);
            }
            erase_record_at(physics, i);
            continue;
        }

        if (!record->is_dynamic) {
            JPH::RVec3 pos;
            JPH::Quat rot;
            to_jolt_pose(*transform, &pos, &rot);
            if (record->is_kinematic && context->delta_seconds > 0.0f) {
                body_interface.MoveKinematic(record->body_id, pos, rot, context->delta_seconds);
            } else {
                body_interface.SetPositionAndRotationWhenChanged(
                    record->body_id, pos, rot, JPH::EActivation::DontActivate);
            }
        }
        ++i;
    }

    physics->contact_oom = false;
    physics->physics_system.Update(context->delta_seconds,
                                   1,
                                   &physics->temp_allocator,
                                   &physics->job_system);
    if (physics->contact_oom) {
        physics->last_error = SAGE_ERR_NOMEM;
        return;
    }

    for (uint32_t i = 0; i < physics->record_count; ++i) {
        BodyRecord* record = physics->records[i];
        if (!record->is_dynamic) continue;
        SageTransform* transform = find_transform(&transforms, record->entity);
        if (!transform) continue;
        JPH::RVec3 pos;
        JPH::Quat rot;
        body_interface.GetPositionAndRotation(record->body_id, pos, rot);
        from_jolt_pose(pos, rot, transform);
    }
}

void free_world_storage(SagePhysicsWorld* physics) {
    if (!physics) return;
    physics->physics_system.SetContactListener(nullptr);
    for (uint32_t i = 0; i < physics->constraint_count; ++i) {
        ConstraintRecord* cr = physics->constraints[i];
        if (cr) {
            if (cr->constraint != nullptr) {
                physics->physics_system.RemoveConstraint(cr->constraint.GetPtr());
            }
            delete cr;
        }
    }
    std::free(physics->constraints);
    for (uint32_t i = 0; i < physics->record_count; ++i) {
        destroy_record(physics, physics->records[i]);
    }
    std::free(physics->records);
    std::free(physics->slot_to_dense);
    std::free(physics->slot_generations);
    std::free(physics->free_slots);
    std::free(physics->contacts);

    delete physics;
    jolt_runtime_release();
}

} // namespace

extern "C" void sage_phys_fixed_system(SageWorld* world,
                                       const SageSystemContext* context,
                                       void* user_data) {
    fixed_update_impl(world, context, user_data);
}

extern "C" const char* sage_phys_backend_name(void) {
    return "jolt";
}

extern "C" SagePhysicsConfig sage_phys_config_default(void) {
    SagePhysicsConfig config;
    config.gravity_mps2[0] = 0.0f;
    config.gravity_mps2[1] = -9.81f;
    config.gravity_mps2[2] = 0.0f;
    config.solver_iterations = 10;
    return config;
}

extern "C" SagePhysicsWorld* sage_phys_world_create(const SagePhysicsConfig* input_config) {
    SagePhysicsConfig config = input_config ? *input_config : sage_phys_config_default();
    if (config.solver_iterations == 0) config.solver_iterations = 10;
    if (config.solver_iterations > 128 ||
        !std::isfinite(config.gravity_mps2[0]) ||
        !std::isfinite(config.gravity_mps2[1]) ||
        !std::isfinite(config.gravity_mps2[2])) return NULL;

    if (!jolt_runtime_acquire()) return NULL;

    SagePhysicsWorld* physics = new (std::nothrow) SagePhysicsWorld();
    if (!physics) {
        jolt_runtime_release();
        return NULL;
    }

    physics->physics_system.Init(kMaxBodies,
                                 kNumBodyMutexes,
                                 kMaxBodyPairs,
                                 kMaxContactConstraints,
                                 physics->broad_phase_layer_interface,
                                 physics->object_vs_broadphase_layer_filter,
                                 physics->object_vs_object_layer_filter);

    physics->physics_system.SetGravity(JPH::Vec3(config.gravity_mps2[0],
                                                 config.gravity_mps2[1],
                                                 config.gravity_mps2[2]));

    JPH::PhysicsSettings settings = physics->physics_system.GetPhysicsSettings();
    settings.mNumVelocitySteps = config.solver_iterations;
    settings.mMinVelocityForRestitution = kMinVelocityForRestitution;
    physics->physics_system.SetPhysicsSettings(settings);
    physics->physics_system.SetContactListener(&physics->contact_listener);

    return physics;
}

extern "C" SageResult sage_phys_world_bind(SagePhysicsWorld* physics, SageWorld* world) {
    if (!physics || !world) return SAGE_ERR_ARGUMENT;
    if (physics->ecs_world == world) return SAGE_OK;
    if (physics->ecs_world || physics->record_count != 0) return SAGE_ERR_BUSY;
    const SageResult result = sage_ecs_system_register(world, SAGE_PHASE_FIXED_UPDATE,
                                                       sage_phys_fixed_system, physics);
    if (result != SAGE_OK) return result;
    physics->ecs_world = world;
    physics->last_error = SAGE_OK;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_world_unbind(SagePhysicsWorld* physics) {
    if (!physics) return SAGE_ERR_ARGUMENT;
    if (!physics->ecs_world) return SAGE_OK;
    if (physics->record_count != 0) return SAGE_ERR_BUSY;
    const SageResult result = sage_ecs_system_unregister(
        physics->ecs_world, SAGE_PHASE_FIXED_UPDATE, sage_phys_fixed_system, physics);
    if (result != SAGE_OK && result != SAGE_ERR_NOT_FOUND) return result;
    physics->ecs_world = NULL;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_world_destroy(SagePhysicsWorld* physics) {
    if (!physics) return SAGE_OK;
    if (physics->ecs_world && sage_ecs_world_is_advancing(physics->ecs_world))
        return SAGE_ERR_BUSY;

    if (physics->ecs_world) {
        sage_ecs_system_unregister(physics->ecs_world, SAGE_PHASE_FIXED_UPDATE,
                                   sage_phys_fixed_system, physics);
        for (uint32_t i = 0; i < physics->record_count; ++i) {
            BodyRecord* record = physics->records[i];
            const SagePhysicsBody* component =
                sage_ecs_physics_body_get(physics->ecs_world, record->entity);
            if (component && component->backend_handle == record->handle) {
                SagePhysicsBody updated = *component;
                updated.backend_handle = 0;
                sage_ecs_physics_body_set(physics->ecs_world, record->entity, &updated);
            }
        }
    }
    free_world_storage(physics);
    return SAGE_OK;
}

static JPH::ShapeSettings::ShapeResult make_primitive_shape(SagePhysicsShape shape,
                                                            const float dims[3]) {
    switch (shape) {
        case SAGE_PHYSICS_SHAPE_BOX: {
            const float hx = dims[0], hy = dims[1], hz = dims[2];
            const float min_half = std::fmin(hx, std::fmin(hy, hz));
            const float convex_radius = std::fmin(JPH::cDefaultConvexRadius, min_half * 0.5f);
            JPH::BoxShapeSettings settings(JPH::Vec3(hx, hy, hz), convex_radius);
            return settings.Create();
        }
        case SAGE_PHYSICS_SHAPE_SPHERE: {
            JPH::SphereShapeSettings settings(dims[0]);
            return settings.Create();
        }
        case SAGE_PHYSICS_SHAPE_CAPSULE: {
            JPH::CapsuleShapeSettings settings(dims[1], dims[0]);
            return settings.Create();
        }
        default:
            return JPH::ShapeSettings::ShapeResult();
    }
}

static bool valid_body_scalars(const SagePhysicsBody& body) {
    if (!std::isfinite(body.mass_kg) || body.mass_kg < 0.0f) return false;
    if (!std::isfinite(body.friction) || body.friction < 0.0f || body.friction > 10.0f ||
        !std::isfinite(body.restitution) || body.restitution < 0.0f ||
        body.restitution > 1.0f) return false;
    if ((body.flags & SAGE_PHYSICS_BODY_STATIC) &&
        (body.flags & SAGE_PHYSICS_BODY_KINEMATIC)) return false;
    return true;
}

static SageResult add_body_with_shape(SagePhysicsWorld* physics,
                                      SageEntity entity,
                                      const SagePhysicsBody* body,
                                      const SageTransform* transform,
                                      JPH::ShapeRefC shape_ref) {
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
    settings.mLinearDamping = 0.0f;
    settings.mAngularDamping = 0.0f;
    settings.mIsSensor = is_sensor;
    if (is_sensor && !is_dynamic) {
        settings.mCollideKinematicVsNonDynamic = true;
    }
    if (is_dynamic) {
        settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
        settings.mMassPropertiesOverride.mMass = body->mass_kg;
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

extern "C" SageResult sage_phys_body_add(SagePhysicsWorld* physics, SageEntity entity) {
    if (!physics || !physics->ecs_world) return SAGE_ERR_ARGUMENT;
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform) return SAGE_ERR_NOT_FOUND;
    if (body->backend_handle != 0 || !valid_body_desc(*body) || !finite_transform(*transform))
        return SAGE_ERR_ARGUMENT;

    JPH::ShapeSettings::ShapeResult shape_result = make_primitive_shape(body->shape, body->dimensions_m);
    if (shape_result.HasError() || shape_result.Get() == nullptr) {
        return SAGE_ERR_PHYSICS;
    }
    return add_body_with_shape(physics, entity, body, transform, shape_result.Get());
}

extern "C" SageResult sage_phys_body_add_compound(SagePhysicsWorld* physics,
                                                  SageEntity entity,
                                                  const SageCompoundSubShape* sub_shapes,
                                                  uint32_t sub_shape_count) {
    if (!physics || !physics->ecs_world || !sub_shapes || sub_shape_count == 0u) return SAGE_ERR_ARGUMENT;
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform) return SAGE_ERR_NOT_FOUND;
    if (body->backend_handle != 0 || !valid_body_scalars(*body) || !finite_transform(*transform))
        return SAGE_ERR_ARGUMENT;

    JPH::StaticCompoundShapeSettings compound;
    for (uint32_t i = 0u; i < sub_shape_count; ++i) {
        const SageCompoundSubShape& sub = sub_shapes[i];
        JPH::ShapeSettings::ShapeResult sr = make_primitive_shape(sub.shape, sub.dimensions_m);
        if (sr.HasError() || sr.Get() == nullptr) return SAGE_ERR_ARGUMENT;
        JPH::Quat q(sub.local_rot_xyzw[0], sub.local_rot_xyzw[1],
                    sub.local_rot_xyzw[2], sub.local_rot_xyzw[3]);
        if (q.LengthSq() < 1e-12f) q = JPH::Quat::sIdentity();
        else q = q.Normalized();
        compound.AddShape(JPH::Vec3(sub.local_pos_m[0], sub.local_pos_m[1], sub.local_pos_m[2]),
                          q, sr.Get());
    }
    JPH::ShapeSettings::ShapeResult res = compound.Create();
    if (res.HasError() || res.Get() == nullptr) return SAGE_ERR_PHYSICS;
    return add_body_with_shape(physics, entity, body, transform, res.Get());
}

extern "C" SageResult sage_phys_body_add_convex_hull(SagePhysicsWorld* physics,
                                                     SageEntity entity,
                                                     const float* points_xyz,
                                                     uint32_t point_count) {
    if (!physics || !physics->ecs_world || !points_xyz || point_count < 4u) return SAGE_ERR_ARGUMENT;
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform) return SAGE_ERR_NOT_FOUND;
    if (body->backend_handle != 0 || !valid_body_scalars(*body) || !finite_transform(*transform))
        return SAGE_ERR_ARGUMENT;

    JPH::Array<JPH::Vec3> pts;
    pts.reserve(point_count);
    for (uint32_t i = 0u; i < point_count; ++i) {
        pts.push_back(JPH::Vec3(points_xyz[i * 3u + 0u],
                                points_xyz[i * 3u + 1u],
                                points_xyz[i * 3u + 2u]));
    }
    JPH::ConvexHullShapeSettings hull(pts, JPH::cDefaultConvexRadius);
    JPH::ShapeSettings::ShapeResult res = hull.Create();
    if (res.HasError() || res.Get() == nullptr) return SAGE_ERR_PHYSICS;
    return add_body_with_shape(physics, entity, body, transform, res.Get());
}

extern "C" SageResult sage_phys_body_add_triangle_mesh(SagePhysicsWorld* physics,
                                                       SageEntity entity,
                                                       const float* positions_xyz,
                                                       uint32_t vertex_count,
                                                       const uint32_t* indices,
                                                       uint32_t index_count) {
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
        verts.push_back(JPH::Float3(positions_xyz[i * 3u + 0u],
                                    positions_xyz[i * 3u + 1u],
                                    positions_xyz[i * 3u + 2u]));
    }
    JPH::IndexedTriangleList tris;
    tris.reserve(index_count / 3u);
    for (uint32_t i = 0u; i < index_count; i += 3u) {
        if (indices[i] >= vertex_count || indices[i + 1u] >= vertex_count || indices[i + 2u] >= vertex_count)
            return SAGE_ERR_ARGUMENT;
        tris.push_back(JPH::IndexedTriangle(indices[i], indices[i + 1u], indices[i + 2u]));
    }
    JPH::MeshShapeSettings mesh_settings(verts, tris);
    JPH::ShapeSettings::ShapeResult res = mesh_settings.Create();
    if (res.HasError() || res.Get() == nullptr) return SAGE_ERR_PHYSICS;

    SagePhysicsBody static_body = *body;
    static_body.flags |= SAGE_PHYSICS_BODY_STATIC;
    static_body.mass_kg = 0.0f;
    return add_body_with_shape(physics, entity, &static_body, transform, res.Get());
}

extern "C" SageResult sage_phys_body_add_heightfield(SagePhysicsWorld* physics,
                                                     SageEntity entity,
                                                     const float* heights_y,
                                                     uint32_t grid_size,
                                                     float cell_size_m,
                                                     float height_scale) {
    if (!physics || !physics->ecs_world || !heights_y || grid_size < 2u ||
        !std::isfinite(cell_size_m) || cell_size_m <= 0.0f ||
        !std::isfinite(height_scale) || height_scale <= 0.0f) return SAGE_ERR_ARGUMENT;
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform) return SAGE_ERR_NOT_FOUND;
    if (body->backend_handle != 0 || !valid_body_scalars(*body) || !finite_transform(*transform))
        return SAGE_ERR_ARGUMENT;

    const float half_span = 0.5f * (float)(grid_size - 1u) * cell_size_m;
    JPH::HeightFieldShapeSettings hf(
        heights_y,
        JPH::Vec3(-half_span, 0.0f, -half_span),
        JPH::Vec3(cell_size_m, height_scale, cell_size_m),
        grid_size);
    JPH::ShapeSettings::ShapeResult res = hf.Create();
    if (res.HasError() || res.Get() == nullptr) return SAGE_ERR_PHYSICS;

    SagePhysicsBody static_body = *body;
    static_body.flags |= SAGE_PHYSICS_BODY_STATIC;
    static_body.mass_kg = 0.0f;
    return add_body_with_shape(physics, entity, &static_body, transform, res.Get());
}

namespace {

static_assert(sizeof(SagePhysBlobHeader) == 56u, "SagePhysBlobHeader must be tightly packed (56 bytes)");

uint32_t sage_phys_crc32(const uint8_t* data, size_t len) {
    static uint32_t t[4][256];
    static std::once_flag once;
    std::call_once(once, []() {
        for (uint32_t i = 0u; i < 256u; ++i) {
            uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c >> 1u) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
            }
            t[0][i] = c;
        }
        for (uint32_t i = 0u; i < 256u; ++i) {
            t[1][i] = (t[0][i] >> 8u) ^ t[0][t[0][i] & 0xFFu];
            t[2][i] = (t[1][i] >> 8u) ^ t[0][t[1][i] & 0xFFu];
            t[3][i] = (t[2][i] >> 8u) ^ t[0][t[2][i] & 0xFFu];
        }
    });
    uint32_t crc = 0xFFFFFFFFu;
    size_t i = 0u;
    while (i + 4u <= len) {
        uint32_t w = (uint32_t)data[i] |
                     ((uint32_t)data[i + 1u] << 8u) |
                     ((uint32_t)data[i + 2u] << 16u) |
                     ((uint32_t)data[i + 3u] << 24u);
        crc ^= w;
        crc = t[3][crc & 0xFFu] ^
              t[2][(crc >> 8u) & 0xFFu] ^
              t[1][(crc >> 16u) & 0xFFu] ^
              t[0][(crc >> 24u) & 0xFFu];
        i += 4u;
    }
    while (i < len) {
        crc = t[0][(crc ^ data[i++]) & 0xFFu] ^ (crc >> 8u);
    }
    return ~crc;
}

class SageMemStreamOut final : public JPH::StreamOut {
public:
    uint8_t* data = nullptr;
    size_t size = 0u;
    size_t capacity = 0u;
    bool failed = false;

    explicit SageMemStreamOut(size_t initial_capacity) {
        if (initial_capacity > 0u) {
            data = static_cast<uint8_t*>(std::malloc(initial_capacity));
            if (data) {
                capacity = initial_capacity;
            } else {
                failed = true;
            }
        }
    }

    ~SageMemStreamOut() override {
        std::free(data);
    }

    void WriteBytes(const void* inData, size_t inNumBytes) override {
        if (failed || inNumBytes == 0u) return;
        if (!inData) {
            failed = true;
            return;
        }
        if (inNumBytes > (size_t)(-1) - size) {
            failed = true;
            return;
        }
        const size_t needed = size + inNumBytes;
        if (needed > capacity) {
            size_t next_cap = capacity ? capacity * 2u : 4096u;
            while (next_cap < needed) {
                if (next_cap > ((size_t)(-1) >> 1u)) {
                    next_cap = needed;
                    break;
                }
                next_cap *= 2u;
            }
            uint8_t* next = static_cast<uint8_t*>(std::realloc(data, next_cap));
            if (!next) {
                failed = true;
                return;
            }
            data = next;
            capacity = next_cap;
        }
        std::memcpy(data + size, inData, inNumBytes);
        size += inNumBytes;
    }

    bool IsFailed() const override { return failed; }

    uint8_t* release(size_t* out_size) {
        uint8_t* ptr = data;
        if (out_size) *out_size = size;
        data = nullptr;
        size = 0u;
        capacity = 0u;
        return ptr;
    }
};

class SageMemStreamIn final : public JPH::StreamIn {
public:
    const uint8_t* data = nullptr;
    size_t size = 0u;
    size_t cursor = 0u;
    bool eof = false;
    bool failed = false;

    SageMemStreamIn(const uint8_t* ptr, size_t len)
        : data(ptr), size(len) {}

    void ReadBytes(void* outData, size_t inNumBytes) override {
        if (failed || eof || inNumBytes == 0u) return;
        if (!outData) {
            failed = true;
            return;
        }
        if (inNumBytes > size - cursor) {
            eof = true;
            failed = true;
            std::memset(outData, 0, inNumBytes);
            return;
        }
        std::memcpy(outData, data + cursor, inNumBytes);
        cursor += inNumBytes;
    }

    bool IsEOF() const override { return eof; }
    bool IsFailed() const override { return failed; }
};

SageResult serialize_jolt_shape_blob(const JPH::Shape* shape,
                                     SagePhysBlobKind kind,
                                     uint32_t vertex_count,
                                     uint32_t triangle_count,
                                     uint8_t** out_blob,
                                     size_t* out_size) {
    if (!shape || !out_blob || !out_size) return SAGE_ERR_ARGUMENT;
    *out_blob = nullptr;
    *out_size = 0u;

    SageMemStreamOut stream(sizeof(SagePhysBlobHeader) + 4096u);
    if (stream.IsFailed()) return SAGE_ERR_NOMEM;

    SagePhysBlobHeader hdr;
    std::memset(&hdr, 0, sizeof(hdr));
    stream.WriteBytes(&hdr, sizeof(hdr));

    JPH::Shape::ShapeToIDMap shape_map;
    JPH::Shape::MaterialToIDMap material_map;
    shape->SaveWithChildren(stream, shape_map, material_map);
    if (stream.IsFailed() || stream.size <= sizeof(SagePhysBlobHeader)) {
        return SAGE_ERR_PHYSICS;
    }

    const size_t payload_bytes = stream.size - sizeof(SagePhysBlobHeader);
    if (payload_bytes > 0xFFFFFFFFu) {
        return SAGE_ERR_LIMIT;
    }

    const JPH::AABox bounds = shape->GetLocalBounds();
    std::memcpy(hdr.magic, SAGE_PHYS_BLOB_MAGIC, 8u);
    hdr.version = SAGE_PHYS_BLOB_VERSION;
    hdr.kind = (uint32_t)kind;
    hdr.vertex_count = vertex_count;
    hdr.triangle_count = triangle_count;
    hdr.aabb_min[0] = bounds.mMin.GetX();
    hdr.aabb_min[1] = bounds.mMin.GetY();
    hdr.aabb_min[2] = bounds.mMin.GetZ();
    hdr.aabb_max[0] = bounds.mMax.GetX();
    hdr.aabb_max[1] = bounds.mMax.GetY();
    hdr.aabb_max[2] = bounds.mMax.GetZ();
    hdr.payload_bytes = (uint32_t)payload_bytes;
    hdr.payload_crc32 = sage_phys_crc32(stream.data + sizeof(SagePhysBlobHeader), payload_bytes);
    std::memcpy(stream.data, &hdr, sizeof(hdr));

    *out_blob = stream.release(out_size);
    return SAGE_OK;
}

} // namespace

extern "C" SageResult sage_phys_bake_triangle_mesh(const float* positions_xyz,
                                                   uint32_t vertex_count,
                                                   const uint32_t* indices,
                                                   uint32_t index_count,
                                                   uint8_t** out_blob,
                                                   size_t* out_size) {
    if (!positions_xyz || !indices || !out_blob || !out_size ||
        vertex_count < 3u || index_count < 3u || (index_count % 3u) != 0u) {
        return SAGE_ERR_ARGUMENT;
    }
    *out_blob = nullptr;
    *out_size = 0u;

    if (!jolt_runtime_acquire()) return SAGE_ERR_NOMEM;
    SageResult result = SAGE_OK;
    {
        JPH::VertexList verts;
        verts.reserve(vertex_count);
        for (uint32_t i = 0u; i < vertex_count; ++i) {
            const float x = positions_xyz[i * 3u + 0u];
            const float y = positions_xyz[i * 3u + 1u];
            const float z = positions_xyz[i * 3u + 2u];
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
                result = SAGE_ERR_ARGUMENT;
                break;
            }
            verts.push_back(JPH::Float3(x, y, z));
        }

        if (result == SAGE_OK) {
            JPH::IndexedTriangleList tris;
            tris.reserve(index_count / 3u);
            for (uint32_t i = 0u; i < index_count; i += 3u) {
                if (indices[i] >= vertex_count ||
                    indices[i + 1u] >= vertex_count ||
                    indices[i + 2u] >= vertex_count) {
                    result = SAGE_ERR_ARGUMENT;
                    break;
                }
                tris.push_back(JPH::IndexedTriangle(indices[i], indices[i + 1u], indices[i + 2u]));
            }

            if (result == SAGE_OK) {
                JPH::MeshShapeSettings mesh_settings(verts, tris);
                JPH::ShapeSettings::ShapeResult sr = mesh_settings.Create();
                if (sr.HasError() || sr.Get() == nullptr) {
                    result = SAGE_ERR_PHYSICS;
                } else {
                    result = serialize_jolt_shape_blob(sr.Get(),
                                                       SAGE_PHYS_BLOB_JOLT_MESH,
                                                       vertex_count,
                                                       index_count / 3u,
                                                       out_blob,
                                                       out_size);
                }
            }
        }
    }
    jolt_runtime_release();
    return result;
}

extern "C" SageResult sage_phys_bake_convex_hull(const float* points_xyz,
                                                 uint32_t point_count,
                                                 uint8_t** out_blob,
                                                 size_t* out_size) {
    if (!points_xyz || !out_blob || !out_size || point_count < 4u) {
        return SAGE_ERR_ARGUMENT;
    }
    *out_blob = nullptr;
    *out_size = 0u;

    if (!jolt_runtime_acquire()) return SAGE_ERR_NOMEM;
    SageResult result = SAGE_OK;
    {
        JPH::Array<JPH::Vec3> pts;
        pts.reserve(point_count);
        for (uint32_t i = 0u; i < point_count; ++i) {
            const float x = points_xyz[i * 3u + 0u];
            const float y = points_xyz[i * 3u + 1u];
            const float z = points_xyz[i * 3u + 2u];
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
                result = SAGE_ERR_ARGUMENT;
                break;
            }
            pts.push_back(JPH::Vec3(x, y, z));
        }

        if (result == SAGE_OK) {
            JPH::ConvexHullShapeSettings hull_settings(pts, JPH::cDefaultConvexRadius);
            JPH::ShapeSettings::ShapeResult sr = hull_settings.Create();
            if (sr.HasError() || sr.Get() == nullptr) {
                result = SAGE_ERR_PHYSICS;
            } else {
                const JPH::Shape::Stats stats = sr.Get()->GetStats();
                result = serialize_jolt_shape_blob(sr.Get(),
                                                   SAGE_PHYS_BLOB_JOLT_CONVEX_HULL,
                                                   point_count,
                                                   (uint32_t)stats.mNumTriangles,
                                                   out_blob,
                                                   out_size);
            }
        }
    }
    jolt_runtime_release();
    return result;
}

extern "C" void sage_phys_blob_free(void* blob) {
    std::free(blob);
}

extern "C" SageResult sage_phys_body_add_baked(SagePhysicsWorld* physics,
                                               SageEntity entity,
                                               const void* blob,
                                               size_t blob_size) {
    if (!physics || !physics->ecs_world || !blob || blob_size <= sizeof(SagePhysBlobHeader)) {
        return SAGE_ERR_ARGUMENT;
    }
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform) return SAGE_ERR_NOT_FOUND;
    if (body->backend_handle != 0 || !valid_body_scalars(*body) || !finite_transform(*transform)) {
        return SAGE_ERR_ARGUMENT;
    }

    SagePhysMeshArchetype* arch = sage_phys_archetype_create_baked(blob, blob_size);
    if (!arch) return SAGE_ERR_ARGUMENT;
    SageResult r = sage_phys_body_add_archetype(physics, entity, arch);
    sage_phys_archetype_destroy(arch);
    return r;
}

extern "C" SageResult sage_phys_body_remove(SagePhysicsWorld* physics, SageEntity entity) {
    if (!physics || !physics->ecs_world) return SAGE_ERR_ARGUMENT;
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    if (!body || body->backend_handle == 0) return SAGE_ERR_NOT_FOUND;

    BodyRecord* record = lookup_record(physics, body->backend_handle);
    if (!record || record->entity != entity) return SAGE_ERR_PHYSICS;

    const uint32_t dense = physics->slot_to_dense[record->slot];
    erase_record_at(physics, dense);

    SagePhysicsBody updated = *body;
    updated.backend_handle = 0;
    return sage_ecs_physics_body_set(physics->ecs_world, entity, &updated);
}

extern "C" SageResult sage_phys_body_set_velocity(
    SagePhysicsWorld* physics,
    SageEntity entity,
    const float linear_velocity_mps[3],
    const float angular_velocity_rps[3]) {
    if (!physics || !physics->ecs_world || !linear_velocity_mps || !angular_velocity_rps)
        return SAGE_ERR_ARGUMENT;
    /* Allowed during SAGE_PHASE_FIXED_UPDATE script intents; only the solver's
     * own fixed-system execution (and its contact callbacks) is rejected. */
    if (physics->in_step) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(linear_velocity_mps[i]) ||
            !std::isfinite(angular_velocity_rps[i])) return SAGE_ERR_ARGUMENT;
    }

    const SagePhysicsBody* component = sage_ecs_physics_body_get(physics->ecs_world, entity);
    if (!component || !component->backend_handle) return SAGE_ERR_NOT_FOUND;
    BodyRecord* record = lookup_record(physics, component->backend_handle);
    if (!record || record->entity != entity) return SAGE_ERR_PHYSICS;
    if (!record->is_dynamic) return SAGE_ERR_ARGUMENT;

    JPH::BodyInterface& body_interface = physics->physics_system.GetBodyInterface();
    body_interface.SetLinearAndAngularVelocity(
        record->body_id,
        JPH::Vec3(linear_velocity_mps[0], linear_velocity_mps[1], linear_velocity_mps[2]),
        JPH::Vec3(angular_velocity_rps[0], angular_velocity_rps[1], angular_velocity_rps[2]));
    body_interface.ActivateBody(record->body_id);
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_get_velocity(
    const SagePhysicsWorld* physics,
    SageEntity entity,
    float out_linear_velocity_mps[3],
    float out_angular_velocity_rps[3]) {
    if (!physics || !physics->ecs_world) return SAGE_ERR_ARGUMENT;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const BodyRecord* record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;

    const JPH::BodyInterface& body_interface = physics->physics_system.GetBodyInterface();
    if (out_linear_velocity_mps) {
        const JPH::Vec3 v = body_interface.GetLinearVelocity(record->body_id);
        out_linear_velocity_mps[0] = v.GetX();
        out_linear_velocity_mps[1] = v.GetY();
        out_linear_velocity_mps[2] = v.GetZ();
    }
    if (out_angular_velocity_rps) {
        const JPH::Vec3 w = body_interface.GetAngularVelocity(record->body_id);
        out_angular_velocity_rps[0] = w.GetX();
        out_angular_velocity_rps[1] = w.GetY();
        out_angular_velocity_rps[2] = w.GetZ();
    }
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_apply_impulse(
    SagePhysicsWorld* physics,
    SageEntity entity,
    const float impulse_ns[3]) {
    if (!physics || !physics->ecs_world || !impulse_ns) return SAGE_ERR_ARGUMENT;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(impulse_ns[i])) return SAGE_ERR_ARGUMENT;
    }

    BodyRecord* record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    if (!record->is_dynamic) return SAGE_ERR_ARGUMENT;

    JPH::BodyInterface& body_interface = physics->physics_system.GetBodyInterface();
    body_interface.AddImpulse(record->body_id,
                              JPH::Vec3(impulse_ns[0], impulse_ns[1], impulse_ns[2]));
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_apply_impulse_at_point(
    SagePhysicsWorld* physics,
    SageEntity entity,
    const float impulse_ns[3],
    const float world_point_m[3]) {
    if (!physics || !physics->ecs_world || !impulse_ns || !world_point_m) return SAGE_ERR_ARGUMENT;
    BodyRecord* record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    if (!record->is_dynamic) return SAGE_ERR_ARGUMENT;
    JPH::BodyInterface& bi = physics->physics_system.GetBodyInterface();
    bi.AddImpulse(record->body_id,
                  JPH::Vec3(impulse_ns[0], impulse_ns[1], impulse_ns[2]),
                  JPH::RVec3(world_point_m[0], world_point_m[1], world_point_m[2]));
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_apply_force_at_point(
    SagePhysicsWorld* physics,
    SageEntity entity,
    const float force_n[3],
    const float world_point_m[3]) {
    if (!physics || !physics->ecs_world || !force_n || !world_point_m) return SAGE_ERR_ARGUMENT;
    BodyRecord* record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    if (!record->is_dynamic) return SAGE_ERR_ARGUMENT;
    JPH::BodyInterface& bi = physics->physics_system.GetBodyInterface();
    bi.AddForce(record->body_id,
                JPH::Vec3(force_n[0], force_n[1], force_n[2]),
                JPH::RVec3(world_point_m[0], world_point_m[1], world_point_m[2]),
                JPH::EActivation::Activate);
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_apply_torque(
    SagePhysicsWorld* physics,
    SageEntity entity,
    const float torque_nm[3]) {
    if (!physics || !physics->ecs_world || !torque_nm) return SAGE_ERR_ARGUMENT;
    BodyRecord* record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    if (!record->is_dynamic) return SAGE_ERR_ARGUMENT;
    JPH::BodyInterface& bi = physics->physics_system.GetBodyInterface();
    bi.AddTorque(record->body_id,
                 JPH::Vec3(torque_nm[0], torque_nm[1], torque_nm[2]),
                 JPH::EActivation::Activate);
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_set_friction(
    SagePhysicsWorld* physics,
    SageEntity entity,
    float friction) {
    if (!physics || !physics->ecs_world || !std::isfinite(friction) || friction < 0.0f)
        return SAGE_ERR_ARGUMENT;
    BodyRecord* record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    physics->physics_system.GetBodyInterface().SetFriction(record->body_id, friction);
    return SAGE_OK;
}

/* =========================================================================
 * M37: live body-state control (get/reset state + damping)
 * =========================================================================*/
static void capture_body_state(const JPH::BodyInterface& body_interface,
                               const BodyRecord* record,
                               SagePhysBodyState* out_state) {
    JPH::RVec3 pos;
    JPH::Quat rot;
    JPH::Vec3 lin = JPH::Vec3::sZero();
    JPH::Vec3 ang = JPH::Vec3::sZero();
    body_interface.GetPositionAndRotation(record->body_id, pos, rot);
    if (record->is_dynamic) {
        lin = body_interface.GetLinearVelocity(record->body_id);
        ang = body_interface.GetAngularVelocity(record->body_id);
    }
    out_state->position_m[0] = (float)pos.GetX();
    out_state->position_m[1] = (float)pos.GetY();
    out_state->position_m[2] = (float)pos.GetZ();
    out_state->rotation_xyzw[0] = rot.GetX();
    out_state->rotation_xyzw[1] = rot.GetY();
    out_state->rotation_xyzw[2] = rot.GetZ();
    out_state->rotation_xyzw[3] = rot.GetW();
    out_state->linear_velocity_mps[0] = lin.GetX();
    out_state->linear_velocity_mps[1] = lin.GetY();
    out_state->linear_velocity_mps[2] = lin.GetZ();
    out_state->angular_velocity_rps[0] = ang.GetX();
    out_state->angular_velocity_rps[1] = ang.GetY();
    out_state->angular_velocity_rps[2] = ang.GetZ();
}

extern "C" SageResult sage_phys_body_get_state(const SagePhysicsWorld* physics,
                                               SageEntity entity,
                                               SagePhysBodyState* out_state) {
    const BodyRecord* record;
    if (!physics || !physics->ecs_world || !out_state) return SAGE_ERR_ARGUMENT;
    if (physics->in_step) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;
    record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    capture_body_state(physics->physics_system.GetBodyInterface(), record, out_state);
    return SAGE_OK;
}

/* Drops not-yet-polled contact events involving `entity` from the contact
 * buffer. Already-polled events [0, contact_cursor) are left alone. */
static size_t discard_pending_contacts_locked(SagePhysicsWorld* physics, SageEntity entity) {
    size_t write = physics->contact_cursor;
    size_t removed = 0u;
    size_t i;
    for (i = physics->contact_cursor; i < physics->contact_count; ++i) {
        const SageContactEvent ev = physics->contacts[i];
        if (ev.entity_a == entity || ev.entity_b == entity) {
            removed++;
            continue;
        }
        if (write != i) physics->contacts[write] = ev;
        write++;
    }
    physics->contact_count = write;
    if (physics->contact_cursor == physics->contact_count) {
        physics->contact_cursor = 0u;
        physics->contact_count = 0u;
    }
    return removed;
}

extern "C" SageResult sage_phys_body_reset(SagePhysicsWorld* physics,
                                           SageEntity entity,
                                           const SagePhysBodyState* state,
                                           SagePhysBodyState* out_previous) {
    BodyRecord* record;
    SageTransform* transform;
    SageTransform next;
    JPH::Quat rot;
    float len_sq;
    int i;

    if (!physics || !physics->ecs_world || !state) return SAGE_ERR_ARGUMENT;
    if (physics->in_step) return SAGE_ERR_BUSY;

    /* 1. Validate everything before any mutation. */
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;
    for (i = 0; i < 3; ++i) {
        if (!std::isfinite(state->position_m[i]) ||
            !std::isfinite(state->linear_velocity_mps[i]) ||
            !std::isfinite(state->angular_velocity_rps[i])) {
            return SAGE_ERR_ARGUMENT;
        }
    }
    for (i = 0; i < 4; ++i) {
        if (!std::isfinite(state->rotation_xyzw[i])) return SAGE_ERR_ARGUMENT;
    }
    len_sq = state->rotation_xyzw[0] * state->rotation_xyzw[0] +
             state->rotation_xyzw[1] * state->rotation_xyzw[1] +
             state->rotation_xyzw[2] * state->rotation_xyzw[2] +
             state->rotation_xyzw[3] * state->rotation_xyzw[3];
    if (!(len_sq > 1e-8f)) return SAGE_ERR_ARGUMENT;

    record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    if (!record->is_dynamic) return SAGE_ERR_ARGUMENT;
    transform = const_cast<SageTransform*>(sage_ecs_transform_get(physics->ecs_world, entity));
    if (!transform) return SAGE_ERR_NOT_FOUND;

    /* 2. Capture whatever the rollback policy promises (the caller passes a
     *    pointer when it needs to restore the prior state). */
    if (out_previous) {
        capture_body_state(physics->physics_system.GetBodyInterface(), record, out_previous);
    }

    /* 3. Write the real backend pose and both velocities, then wake. */
    rot = JPH::Quat(state->rotation_xyzw[0], state->rotation_xyzw[1],
                    state->rotation_xyzw[2], state->rotation_xyzw[3]).Normalized();
    {
        JPH::BodyInterface& body_interface = physics->physics_system.GetBodyInterface();
        const JPH::RVec3 pos(state->position_m[0], state->position_m[1], state->position_m[2]);
        body_interface.SetPositionAndRotation(record->body_id, pos, rot, JPH::EActivation::Activate);
        body_interface.SetLinearAndAngularVelocity(
            record->body_id,
            JPH::Vec3(state->linear_velocity_mps[0], state->linear_velocity_mps[1],
                      state->linear_velocity_mps[2]),
            JPH::Vec3(state->angular_velocity_rps[0], state->angular_velocity_rps[1],
                      state->angular_velocity_rps[2]));
        body_interface.ActivateBody(record->body_id);
    }

    /* 4. Synchronize the ECS transform in the same call, without a simulation
     *    step. Outside a fixed phase the pool setter also snaps the render
     *    interpolation shadow (teleport); during a fixed phase the caller's
     *    intent is applied before the solver runs. */
    next = *transform;
    for (i = 0; i < 3; ++i) next.position_m[i] = state->position_m[i];
    next.rotation_xyzw[0] = rot.GetX();
    next.rotation_xyzw[1] = rot.GetY();
    next.rotation_xyzw[2] = rot.GetZ();
    next.rotation_xyzw[3] = rot.GetW();
    if (sage_ecs_transform_set(physics->ecs_world, entity, &next) != SAGE_OK) {
        /* The transform existed when validated; a concurrent structural change
         * cannot happen on the single owner thread, so undo the backend write
         * defensively if the ECS rejects the sync. */
        if (out_previous) {
            const SagePhysBodyState prev = *out_previous;
            JPH::BodyInterface& body_interface = physics->physics_system.GetBodyInterface();
            const JPH::Quat prev_rot(prev.rotation_xyzw[0], prev.rotation_xyzw[1],
                                     prev.rotation_xyzw[2], prev.rotation_xyzw[3]);
            body_interface.SetPositionAndRotation(
                record->body_id,
                JPH::RVec3(prev.position_m[0], prev.position_m[1], prev.position_m[2]),
                prev_rot, JPH::EActivation::Activate);
            body_interface.SetLinearAndAngularVelocity(
                record->body_id,
                JPH::Vec3(prev.linear_velocity_mps[0], prev.linear_velocity_mps[1],
                          prev.linear_velocity_mps[2]),
                JPH::Vec3(prev.angular_velocity_rps[0], prev.angular_velocity_rps[1],
                          prev.angular_velocity_rps[2]));
        }
        return SAGE_ERR_BUSY;
    }

    /* 5. Invalidate stale queued contact observations involving this body. */
    {
        std::lock_guard<std::mutex> lock(physics->contact_mutex);
        (void)discard_pending_contacts_locked(physics, entity);
    }
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_set_damping(SagePhysicsWorld* physics,
                                                 SageEntity entity,
                                                 float linear_damping,
                                                 float angular_damping) {
    BodyRecord* record;
    if (!physics || !physics->ecs_world) return SAGE_ERR_ARGUMENT;
    if (physics->in_step) return SAGE_ERR_BUSY;
    if (!std::isfinite(linear_damping) || !std::isfinite(angular_damping) ||
        linear_damping < 0.0f || linear_damping > 10.0f ||
        angular_damping < 0.0f || angular_damping > 10.0f) {
        return SAGE_ERR_ARGUMENT;
    }
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;
    record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    {
        JPH::BodyLockWrite lock(physics->physics_system.GetBodyLockInterface(), record->body_id);
        JPH::MotionProperties* mp;
        if (!lock.Succeeded()) return SAGE_ERR_NOT_FOUND;
        mp = lock.GetBody().GetMotionProperties();
        if (!mp) return SAGE_ERR_ARGUMENT;
        mp->SetLinearDamping(linear_damping);
        mp->SetAngularDamping(angular_damping);
    }
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_get_damping(const SagePhysicsWorld* physics,
                                                 SageEntity entity,
                                                 float* out_linear_damping,
                                                 float* out_angular_damping) {
    const BodyRecord* record;
    const JPH::Body* body;
    const JPH::MotionProperties* mp;
    if (!physics || !physics->ecs_world) return SAGE_ERR_ARGUMENT;
    if (!out_linear_damping && !out_angular_damping) return SAGE_ERR_ARGUMENT;
    if (physics->in_step) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;
    record = find_live_record(physics, entity);
    if (!record) return SAGE_ERR_NOT_FOUND;
    body = physics->physics_system.GetBodyLockInterfaceNoLock().TryGetBody(record->body_id);
    if (!body) return SAGE_ERR_NOT_FOUND;
    mp = body->GetMotionProperties();
    if (out_linear_damping) *out_linear_damping = mp ? mp->GetLinearDamping() : 0.0f;
    if (out_angular_damping) *out_angular_damping = mp ? mp->GetAngularDamping() : 0.0f;
    return SAGE_OK;
}

static JPH::Vec3 normalize_or_default(const float v[3], JPH::Vec3 fallback) {
    JPH::Vec3 r(v[0], v[1], v[2]);
    float l = r.Length();
    return l > 1e-5f ? (r / l) : fallback;
}

static JPH::Vec3 ortho_normal(JPH::Vec3 axis, const float hint[3]) {
    JPH::Vec3 n(hint[0], hint[1], hint[2]);
    if (n.LengthSq() > 1e-6f) {
        n = n - axis * n.Dot(axis);
        if (n.LengthSq() > 1e-6f) return n.Normalized();
    }
    return axis.GetNormalizedPerpendicular();
}

extern "C" SageResult sage_phys_constraint_create(SagePhysicsWorld* physics,
                                                  const SagePhysicsConstraintDesc* desc,
                                                  SagePhysicsConstraint* out_constraint) {
    if (!physics || !desc || !out_constraint) return SAGE_ERR_ARGUMENT;
    BodyRecord* rec_a = find_live_record(physics, desc->entity_a);
    BodyRecord* rec_b = (desc->entity_b != SAGE_NULL_ENTITY) ? find_live_record(physics, desc->entity_b) : NULL;
    if (!rec_a) return SAGE_ERR_NOT_FOUND;
    if (desc->entity_b != SAGE_NULL_ENTITY && !rec_b) return SAGE_ERR_NOT_FOUND;

    const JPH::BodyLockInterfaceNoLock& bli = physics->physics_system.GetBodyLockInterfaceNoLock();
    JPH::Body* body_a = bli.TryGetBody(rec_a->body_id);
    JPH::Body* body_b = rec_b ? bli.TryGetBody(rec_b->body_id) : &JPH::Body::sFixedToWorld;
    if (!body_a || !body_b) return SAGE_ERR_PHYSICS;

    const JPH::RVec3 anchor(desc->anchor_world_m[0], desc->anchor_world_m[1], desc->anchor_world_m[2]);
    const JPH::Vec3 axis = normalize_or_default(desc->axis_world, JPH::Vec3::sAxisY());
    const JPH::Vec3 normal = ortho_normal(axis, desc->normal_world);
    JPH::TwoBodyConstraint* created = nullptr;

    switch (desc->type) {
        case SAGE_CONSTRAINT_HINGE: {
            JPH::HingeConstraintSettings s;
            s.mSpace = JPH::EConstraintSpace::WorldSpace;
            s.mPoint1 = s.mPoint2 = anchor;
            s.mHingeAxis1 = s.mHingeAxis2 = axis;
            s.mNormalAxis1 = s.mNormalAxis2 = normal;
            if (desc->limit_min <= desc->limit_max) {
                s.mLimitsMin = desc->limit_min;
                s.mLimitsMax = desc->limit_max;
            }
            created = s.Create(*body_a, *body_b);
            break;
        }
        case SAGE_CONSTRAINT_SLIDER: {
            JPH::SliderConstraintSettings s;
            s.mSpace = JPH::EConstraintSpace::WorldSpace;
            s.mPoint1 = s.mPoint2 = anchor;
            s.mSliderAxis1 = s.mSliderAxis2 = axis;
            s.mNormalAxis1 = s.mNormalAxis2 = normal;
            if (desc->limit_min <= desc->limit_max) {
                s.mLimitsMin = desc->limit_min;
                s.mLimitsMax = desc->limit_max;
            }
            if (desc->spring_frequency_hz > 0.0f) {
                s.mLimitsSpringSettings.mMode = JPH::ESpringMode::FrequencyAndDamping;
                s.mLimitsSpringSettings.mFrequency = desc->spring_frequency_hz;
                s.mLimitsSpringSettings.mDamping = desc->spring_damping;
            }
            created = s.Create(*body_a, *body_b);
            break;
        }
        case SAGE_CONSTRAINT_CONE_TWIST: {
            JPH::SwingTwistConstraintSettings s;
            s.mSpace = JPH::EConstraintSpace::WorldSpace;
            s.mPosition1 = s.mPosition2 = anchor;
            s.mTwistAxis1 = s.mTwistAxis2 = axis;
            s.mPlaneAxis1 = s.mPlaneAxis2 = normal;
            s.mNormalHalfConeAngle = desc->cone_half_angle_rad > 0.0f ? desc->cone_half_angle_rad : 0.7f;
            s.mPlaneHalfConeAngle = s.mNormalHalfConeAngle;
            float tw = desc->twist_half_angle_rad > 0.0f ? desc->twist_half_angle_rad : 0.5f;
            s.mTwistMinAngle = -tw;
            s.mTwistMaxAngle = tw;
            created = s.Create(*body_a, *body_b);
            break;
        }
        case SAGE_CONSTRAINT_SIX_DOF_SPRING: {
            JPH::SixDOFConstraintSettings s;
            s.mSpace = JPH::EConstraintSpace::WorldSpace;
            s.mPosition1 = s.mPosition2 = anchor;
            s.mAxisX1 = s.mAxisX2 = axis;
            s.mAxisY1 = s.mAxisY2 = normal;
            for (int k = 0; k < 3; ++k) {
                if (desc->linear_limit_min[k] < desc->linear_limit_max[k]) {
                    s.SetLimitedAxis((JPH::SixDOFConstraintSettings::EAxis)k,
                                     desc->linear_limit_min[k], desc->linear_limit_max[k]);
                    if (desc->spring_frequency_hz > 0.0f) {
                        s.mLimitsSpringSettings[k].mMode = JPH::ESpringMode::FrequencyAndDamping;
                        s.mLimitsSpringSettings[k].mFrequency = desc->spring_frequency_hz;
                        s.mLimitsSpringSettings[k].mDamping = desc->spring_damping;
                    }
                } else {
                    s.MakeFixedAxis((JPH::SixDOFConstraintSettings::EAxis)k);
                }
            }
            created = s.Create(*body_a, *body_b);
            break;
        }
        default:
            return SAGE_ERR_ARGUMENT;
    }

    if (!created) return SAGE_ERR_PHYSICS;

    if (physics->constraint_count == physics->constraint_capacity) {
        uint32_t next_cap = physics->constraint_capacity ? physics->constraint_capacity * 2u : 16u;
        ConstraintRecord** next = static_cast<ConstraintRecord**>(
            std::realloc(physics->constraints, (size_t)next_cap * sizeof(ConstraintRecord*)));
        if (!next) {
            delete created;
            return SAGE_ERR_NOMEM;
        }
        physics->constraints = next;
        physics->constraint_capacity = next_cap;
    }

    ConstraintRecord* cr = new (std::nothrow) ConstraintRecord();
    if (!cr) {
        delete created;
        return SAGE_ERR_NOMEM;
    }
    cr->handle = physics->next_constraint_id++;
    cr->type = desc->type;
    cr->anchored_to_world = (desc->entity_b == SAGE_NULL_ENTITY);
    cr->constraint = created;
    physics->constraints[physics->constraint_count++] = cr;
    physics->physics_system.AddConstraint(created);
    *out_constraint = cr->handle;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_constraint_set_motor(SagePhysicsWorld* physics,
                                                     SagePhysicsConstraint handle,
                                                     float target_velocity,
                                                     float max_effort) {
    if (!physics || handle == 0u) return SAGE_ERR_ARGUMENT;
    for (uint32_t i = 0u; i < physics->constraint_count; ++i) {
        ConstraintRecord* cr = physics->constraints[i];
        if (!cr || cr->handle != handle) continue;
        if (cr->type == SAGE_CONSTRAINT_HINGE) {
            auto* h = static_cast<JPH::HingeConstraint*>(cr->constraint.GetPtr());
            h->SetMotorState(max_effort > 0.0f ? JPH::EMotorState::Velocity : JPH::EMotorState::Off);
            h->SetTargetAngularVelocity(target_velocity);
            h->SetMaxFrictionTorque(0.0f);
            h->GetMotorSettings().SetTorqueLimit(max_effort);
            return SAGE_OK;
        } else if (cr->type == SAGE_CONSTRAINT_SLIDER) {
            auto* s = static_cast<JPH::SliderConstraint*>(cr->constraint.GetPtr());
            s->SetMotorState(max_effort > 0.0f ? JPH::EMotorState::Velocity : JPH::EMotorState::Off);
            /* Jolt drives body2 relative to body1 along +axis; invert when body2 is world. */
            s->SetTargetVelocity(cr->anchored_to_world ? -target_velocity : target_velocity);
            s->GetMotorSettings().SetForceLimit(max_effort);
            return SAGE_OK;
        }
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

extern "C" SageResult sage_phys_constraint_destroy(SagePhysicsWorld* physics,
                                                   SagePhysicsConstraint handle) {
    if (!physics || handle == 0u) return SAGE_ERR_ARGUMENT;
    for (uint32_t i = 0u; i < physics->constraint_count; ++i) {
        ConstraintRecord* cr = physics->constraints[i];
        if (!cr || cr->handle != handle) continue;
        if (cr->constraint != nullptr) {
            physics->physics_system.RemoveConstraint(cr->constraint.GetPtr());
        }
        delete cr;
        physics->constraints[i] = physics->constraints[--physics->constraint_count];
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

extern "C" int32_t sage_phys_contacts_poll(SagePhysicsWorld* physics,
                                           SageContactEvent* output,
                                           int32_t capacity) {
    if (!physics || capacity < 0 || (capacity > 0 && !output)) return -1;
    std::lock_guard<std::mutex> lock(physics->contact_mutex);
    const size_t available = physics->contact_count - physics->contact_cursor;
    const size_t count = available < (size_t)capacity ? available : (size_t)capacity;
    if (count) {
        std::memcpy(output, &physics->contacts[physics->contact_cursor],
                    count * sizeof(*output));
        physics->contact_cursor += count;
    }
    if (physics->contact_cursor == physics->contact_count) {
        physics->contact_count = 0;
        physics->contact_cursor = 0;
    }
    return (int32_t)count;
}

class SageQueryBodyFilter final : public JPH::BodyFilter {
public:
    SageQueryBodyFilter(uint32_t mask, SageEntity ignore)
        : m_mask(mask ? mask : SAGE_PHYS_MASK_ALL), m_ignore(ignore) {}

    bool ShouldCollideLocked(const JPH::Body& inBody) const override {
        const BodyRecord* r =
            reinterpret_cast<const BodyRecord*>(static_cast<uintptr_t>(inBody.GetUserData()));
        if (!r) return true;
        if (m_ignore != SAGE_NULL_ENTITY && r->entity == m_ignore) return false;
        return (r->collision_layer & m_mask) != 0u;
    }

private:
    uint32_t m_mask;
    SageEntity m_ignore;
};

extern "C" SageResult sage_phys_raycast_filtered(const SagePhysicsWorld* physics,
                                                 const float from_m[3],
                                                 const float to_m[3],
                                                 uint32_t layer_mask,
                                                 SageEntity ignore_entity,
                                                 SageRayHit* out_hit) {
    if (!physics || !from_m || !to_m || !out_hit) return SAGE_ERR_ARGUMENT;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(from_m[i]) || !std::isfinite(to_m[i]))
            return SAGE_ERR_ARGUMENT;
    }

    const JPH::RVec3 from(from_m[0], from_m[1], from_m[2]);
    const JPH::Vec3 direction(to_m[0] - from_m[0],
                              to_m[1] - from_m[1],
                              to_m[2] - from_m[2]);
    if (direction.LengthSq() <= 0.0f) return SAGE_ERR_NOT_FOUND;

    const JPH::RRayCast ray(from, direction);
    JPH::RayCastResult hit;
    SageQueryBodyFilter bfilter(layer_mask, ignore_entity);
    if (!physics->physics_system.GetNarrowPhaseQuery().CastRay(
            ray, hit, JPH::BroadPhaseLayerFilter(), JPH::ObjectLayerFilter(), bfilter)) {
        return SAGE_ERR_NOT_FOUND;
    }

    JPH::BodyLockRead lock(physics->physics_system.GetBodyLockInterface(), hit.mBodyID);
    if (!lock.Succeeded()) return SAGE_ERR_PHYSICS;

    const JPH::Body& body = lock.GetBody();
    const BodyRecord* record =
        reinterpret_cast<const BodyRecord*>(static_cast<uintptr_t>(body.GetUserData()));
    if (!record) return SAGE_ERR_PHYSICS;

    const JPH::RVec3 hit_point = ray.GetPointOnRay(hit.mFraction);
    const JPH::Vec3 normal = body.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, hit_point);

    out_hit->entity = record->entity;
    out_hit->point_m[0] = (float)hit_point.GetX();
    out_hit->point_m[1] = (float)hit_point.GetY();
    out_hit->point_m[2] = (float)hit_point.GetZ();
    out_hit->normal[0] = normal.GetX();
    out_hit->normal[1] = normal.GetY();
    out_hit->normal[2] = normal.GetZ();
    out_hit->fraction = hit.mFraction;
    const SagePhysicsMaterial* tmat = as_sage_tri_material(body.GetShape()->GetMaterial(hit.mSubShapeID2));
    out_hit->material_tag = tmat ? tmat->props.audio_material_tag : record->material_tag;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_raycast(const SagePhysicsWorld* physics,
                                        const float from_m[3],
                                        const float to_m[3],
                                        SageRayHit* out_hit) {
    return sage_phys_raycast_filtered(physics, from_m, to_m, SAGE_PHYS_MASK_ALL,
                                      SAGE_NULL_ENTITY, out_hit);
}

static SageResult sweep_shape_impl(const SagePhysicsWorld* physics,
                                   const JPH::Shape* shape,
                                   const float from_m[3],
                                   const float to_m[3],
                                   uint32_t layer_mask,
                                   SageEntity ignore_entity,
                                   SageSweepHit* out_hit) {
    if (!physics || !shape || !from_m || !to_m || !out_hit) return SAGE_ERR_ARGUMENT;
    const JPH::Vec3 disp(to_m[0] - from_m[0], to_m[1] - from_m[1], to_m[2] - from_m[2]);
    if (disp.LengthSq() <= 1e-12f) return SAGE_ERR_NOT_FOUND;

    const JPH::RMat44 start = JPH::RMat44::sTranslation(JPH::RVec3(from_m[0], from_m[1], from_m[2]));
    const JPH::RShapeCast sc(shape, JPH::Vec3::sOne(), start, disp);
    JPH::ShapeCastSettings settings;
    JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> collector;
    SageQueryBodyFilter bfilter(layer_mask, ignore_entity);

    physics->physics_system.GetNarrowPhaseQuery().CastShape(
        sc, settings, JPH::RVec3::sZero(), collector,
        JPH::BroadPhaseLayerFilter(), JPH::ObjectLayerFilter(), bfilter);

    if (!collector.HadHit()) return SAGE_ERR_NOT_FOUND;

    const JPH::ShapeCastResult& h = collector.mHit;
    JPH::BodyLockRead lock(physics->physics_system.GetBodyLockInterface(), h.mBodyID2);
    if (!lock.Succeeded()) return SAGE_ERR_PHYSICS;
    const BodyRecord* record =
        reinterpret_cast<const BodyRecord*>(static_cast<uintptr_t>(lock.GetBody().GetUserData()));
    if (!record) return SAGE_ERR_PHYSICS;

    JPH::Vec3 n = -h.mPenetrationAxis;
    float nl = n.Length();
    n = nl > 1e-5f ? (n / nl) : JPH::Vec3::sAxisY();

    out_hit->entity = record->entity;
    out_hit->point_m[0] = (float)h.mContactPointOn2.GetX();
    out_hit->point_m[1] = (float)h.mContactPointOn2.GetY();
    out_hit->point_m[2] = (float)h.mContactPointOn2.GetZ();
    out_hit->normal[0] = n.GetX();
    out_hit->normal[1] = n.GetY();
    out_hit->normal[2] = n.GetZ();
    out_hit->fraction = h.mFraction;
    out_hit->material_tag = record->material_tag;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_sweep_sphere(const SagePhysicsWorld* physics,
                                             float radius_m,
                                             const float from_m[3],
                                             const float to_m[3],
                                             uint32_t layer_mask,
                                             SageEntity ignore_entity,
                                             SageSweepHit* out_hit) {
    if (radius_m <= 0.0f) return SAGE_ERR_ARGUMENT;
    JPH::SphereShape shape(radius_m);
    return sweep_shape_impl(physics, &shape, from_m, to_m, layer_mask, ignore_entity, out_hit);
}

extern "C" SageResult sage_phys_sweep_capsule(const SagePhysicsWorld* physics,
                                              float radius_m,
                                              float half_height_m,
                                              const float from_m[3],
                                              const float to_m[3],
                                              uint32_t layer_mask,
                                              SageEntity ignore_entity,
                                              SageSweepHit* out_hit) {
    if (radius_m <= 0.0f || half_height_m < 0.0f) return SAGE_ERR_ARGUMENT;
    JPH::CapsuleShape shape(half_height_m, radius_m);
    return sweep_shape_impl(physics, &shape, from_m, to_m, layer_mask, ignore_entity, out_hit);
}

static int32_t overlap_shape_impl(const SagePhysicsWorld* physics,
                                  const JPH::Shape* shape,
                                  const float center_m[3],
                                  uint32_t layer_mask,
                                  SageEntity ignore_entity,
                                  SageEntity* out_entities,
                                  int32_t max_entities) {
    if (!physics || !shape || !center_m || max_entities < 0 || (max_entities > 0 && !out_entities))
        return -1;
    const JPH::RMat44 xform = JPH::RMat44::sTranslation(JPH::RVec3(center_m[0], center_m[1], center_m[2]));
    JPH::CollideShapeSettings settings;
    JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;
    SageQueryBodyFilter bfilter(layer_mask, ignore_entity);

    physics->physics_system.GetNarrowPhaseQuery().CollideShape(
        shape, JPH::Vec3::sOne(), xform, settings, JPH::RVec3::sZero(), collector,
        JPH::BroadPhaseLayerFilter(), JPH::ObjectLayerFilter(), bfilter);

    int32_t written = 0;
    for (size_t i = 0; i < collector.mHits.size() && written < max_entities; ++i) {
        JPH::BodyLockRead lock(physics->physics_system.GetBodyLockInterface(), collector.mHits[i].mBodyID2);
        if (!lock.Succeeded()) continue;
        const BodyRecord* r =
            reinterpret_cast<const BodyRecord*>(static_cast<uintptr_t>(lock.GetBody().GetUserData()));
        if (!r) continue;
        bool dup = false;
        for (int32_t j = 0; j < written; ++j) {
            if (out_entities[j] == r->entity) { dup = true; break; }
        }
        if (!dup) out_entities[written++] = r->entity;
    }
    return written;
}

extern "C" int32_t sage_phys_overlap_sphere(const SagePhysicsWorld* physics,
                                            const float center_m[3],
                                            float radius_m,
                                            uint32_t layer_mask,
                                            SageEntity ignore_entity,
                                            SageEntity* out_entities,
                                            int32_t max_entities) {
    if (radius_m <= 0.0f) return -1;
    JPH::SphereShape shape(radius_m);
    return overlap_shape_impl(physics, &shape, center_m, layer_mask, ignore_entity, out_entities, max_entities);
}

extern "C" int32_t sage_phys_overlap_aabb(const SagePhysicsWorld* physics,
                                          const float min_m[3],
                                          const float max_m[3],
                                          uint32_t layer_mask,
                                          SageEntity ignore_entity,
                                          SageEntity* out_entities,
                                          int32_t max_entities) {
    if (!min_m || !max_m) return -1;
    const float hx = (max_m[0] - min_m[0]) * 0.5f;
    const float hy = (max_m[1] - min_m[1]) * 0.5f;
    const float hz = (max_m[2] - min_m[2]) * 0.5f;
    if (hx <= 0.0f || hy <= 0.0f || hz <= 0.0f) return -1;
    const float center[3] = { (min_m[0] + max_m[0]) * 0.5f,
                              (min_m[1] + max_m[1]) * 0.5f,
                              (min_m[2] + max_m[2]) * 0.5f };
    JPH::BoxShape shape(JPH::Vec3(hx, hy, hz), std::fmin(JPH::cDefaultConvexRadius, std::fmin(hx, std::fmin(hy, hz)) * 0.5f));
    return overlap_shape_impl(physics, &shape, center, layer_mask, ignore_entity, out_entities, max_entities);
}

extern "C" SageResult sage_phys_last_error(const SagePhysicsWorld* physics) {
    return physics ? physics->last_error : SAGE_ERR_ARGUMENT;
}

/* =========================================================================
 * S5 deterministic tick snapshots (Jolt: full PhysicsSystem state)
 * =========================================================================*/
#include "sage/sage_platform.h"
#include <Jolt/Physics/StateRecorder.h>
#include <vector>

namespace {

class SageStateStream final : public JPH::StateRecorder {
public:
    std::vector<uint8_t> data;
    size_t read_pos = 0u;
    bool failed = false;

    void WriteBytes(const void* inData, size_t inNumBytes) override {
        const uint8_t* p = static_cast<const uint8_t*>(inData);
        data.insert(data.end(), p, p + inNumBytes);
    }
    void ReadBytes(void* outData, size_t inNumBytes) override {
        if (read_pos + inNumBytes > data.size()) { failed = true; return; }
        std::memcpy(outData, data.data() + read_pos, inNumBytes);
        read_pos += inNumBytes;
    }
    bool IsEOF() const override { return read_pos >= data.size(); }
    bool IsFailed() const override { return failed; }
};

uint64_t snap_fnv1a(const void* data, size_t size, uint64_t seed) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 0xcbf29ce484222325ull ^ seed;
    for (size_t i = 0u; i < size; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

/* Fingerprint of the live body set (dense order): restore requires an exact
 * match so Jolt BodyIDs and constraint references stay valid. */
uint64_t jolt_body_fingerprint(const SagePhysicsWorld* physics) {
    uint64_t h = 0u;
    for (uint32_t i = 0u; i < physics->record_count; ++i) {
        const BodyRecord* r = physics->records[i];
        h = snap_fnv1a(&r->entity, sizeof(r->entity), h);
        h = snap_fnv1a(&r->handle, sizeof(r->handle), h);
    }
    return h;
}

void* jolt_snap_alloc(const SageAllocator* a, size_t n) {
    if (a && a->alloc) return a->alloc(n, a->user_data);
    return std::malloc(n ? n : 1u);
}

void jolt_snap_free(const SageAllocator* a, void* p) {
    if (!p) return;
    if (a && a->free) a->free(p, a->user_data);
    else std::free(p);
}

void jolt_put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4u); }
void jolt_put64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8u); }
uint32_t jolt_get32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4u); return v; }
uint64_t jolt_get64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8u); return v; }

} // namespace

extern "C" SageResult sage_phys_snapshot(const SagePhysicsWorld* physics,
                                         const SageAllocator* allocator,
                                         uint8_t** out_bytes, size_t* out_size) {
    if (!physics || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = nullptr;
    *out_size = 0u;

    SageStateStream stream;
    physics->physics_system.SaveState(stream, JPH::EStateRecorderState::All);
    if (stream.IsFailed()) return SAGE_ERR_PHYSICS;

    const uint32_t body_count = physics->record_count;
    const size_t header_bytes = 8u + 4u + 4u + 8u + (size_t)body_count * 12u;
    const size_t total = header_bytes + 8u + stream.data.size();
    uint8_t* buf = static_cast<uint8_t*>(jolt_snap_alloc(allocator, total));
    if (!buf) return SAGE_ERR_NOMEM;

    std::memcpy(buf, "SAGEPHJ1", 8u);
    jolt_put32(buf + 8, 1u);
    jolt_put32(buf + 12, body_count);
    jolt_put64(buf + 16, jolt_body_fingerprint(physics));
    {
        const JPH::BodyLockInterfaceNoLock& bli =
            physics->physics_system.GetBodyLockInterfaceNoLock();
        size_t off = 24u;
        for (uint32_t i = 0u; i < body_count; ++i) {
            const BodyRecord* r = physics->records[i];
            const JPH::Body* body = bli.TryGetBody(r->body_id);
            float friction = body ? body->GetFriction() : 0.5f;
            float restitution = body ? body->GetRestitution() : 0.0f;
            jolt_put32(buf + off, r->entity);
            std::memcpy(buf + off + 4, &friction, 4u);
            std::memcpy(buf + off + 8, &restitution, 4u);
            off += 12u;
        }
    }
    jolt_put64(buf + header_bytes, (uint64_t)stream.data.size());
    if (!stream.data.empty())
        std::memcpy(buf + header_bytes + 8u, stream.data.data(), stream.data.size());

    *out_bytes = buf;
    *out_size = total;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_restore(SagePhysicsWorld* physics,
                                        const uint8_t* bytes, size_t size) {
    if (!physics || !bytes) return SAGE_ERR_ARGUMENT;
    if (size < 32u || std::memcmp(bytes, "SAGEPHJ1", 8u) != 0) return SAGE_ERR_ARGUMENT;
    if (jolt_get32(bytes + 8) != 1u) return SAGE_ERR_ARGUMENT;
    const uint32_t body_count = jolt_get32(bytes + 12);
    if (body_count != physics->record_count ||
        jolt_get64(bytes + 16) != jolt_body_fingerprint(physics))
        return SAGE_ERR_ARGUMENT;
    const size_t header_bytes = 24u + (size_t)body_count * 12u;
    if (size < header_bytes + 8u) return SAGE_ERR_ARGUMENT;
    const uint64_t state_bytes = jolt_get64(bytes + header_bytes);
    if (state_bytes != size - header_bytes - 8u) return SAGE_ERR_ARGUMENT;

    {
        JPH::BodyInterface& bi = physics->physics_system.GetBodyInterface();
        size_t off = 24u;
        for (uint32_t i = 0u; i < body_count; ++i) {
            const BodyRecord* r = physics->records[i];
            float friction, restitution;
            if (jolt_get32(bytes + off) != r->entity) return SAGE_ERR_ARGUMENT;
            std::memcpy(&friction, bytes + off + 4, 4u);
            std::memcpy(&restitution, bytes + off + 8, 4u);
            bi.SetFriction(r->body_id, friction);
            bi.SetRestitution(r->body_id, restitution);
            off += 12u;
        }
    }

    SageStateStream stream;
    stream.data.assign(bytes + header_bytes + 8u, bytes + size);
    if (!physics->physics_system.RestoreState(stream) || stream.IsFailed())
        return SAGE_ERR_PHYSICS;

    /* Buffered contact events are audio-side effects, not simulation state. */
    {
        std::lock_guard<std::mutex> lock(physics->contact_mutex);
        physics->contact_count = 0u;
        physics->contact_cursor = 0u;
    }
    return SAGE_OK;
}

#include "sage_phys_jolt_m19.inl"
