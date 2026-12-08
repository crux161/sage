#include "sage/sage_phys.h"

#include "btBulletDynamicsCommon.h"
#include "BulletCollision/CollisionShapes/btHeightfieldTerrainShape.h"
#include "BulletCollision/Gimpact/btGImpactCollisionAlgorithm.h"
#include "BulletCollision/Gimpact/btGImpactShape.h"
#include "BulletDynamics/ConstraintSolver/btGeneric6DofSpring2Constraint.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>

namespace {

template <typename T>
void bt_delete(T* ptr) {
    if (!ptr) return;
    ptr->~T();
    btAlignedFree(ptr);
}

#define SAGE_BT_ALLOC(Type) static_cast<Type*>(btAlignedAlloc(sizeof(Type), 16))

struct BodyRecord {
    SageEntity entity;
    uint64_t handle;
    uint32_t slot;
    uint32_t flags;
    uint32_t material_tag;
    uint32_t collision_layer;
    uint32_t collision_mask;
    btCollisionShape* shape;
    btTriangleIndexVertexArray* mesh_iface;
    float* aux_floats;
    int* aux_ints;
    btCollisionShape** child_shapes;
    uint32_t child_shape_count;
    btDefaultMotionState* motion_state;
    btRigidBody* rigid_body;
};

struct ConstraintRecord {
    uint64_t handle;
    SagePhysicsConstraintType type;
    btTypedConstraint* constraint;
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

btTransform to_bullet_transform(const SageTransform& transform) {
    btQuaternion rotation(transform.rotation_xyzw[0],
                          transform.rotation_xyzw[1],
                          transform.rotation_xyzw[2],
                          transform.rotation_xyzw[3]);
    if (rotation.length2() < SIMD_EPSILON) {
        rotation.setValue(0, 0, 0, 1);
    } else {
        rotation.normalize();
    }
    return btTransform(rotation,
                       btVector3(transform.position_m[0],
                                 transform.position_m[1],
                                 transform.position_m[2]));
}

void from_bullet_transform(const btTransform& source, SageTransform* destination) {
    const btVector3& position = source.getOrigin();
    const btQuaternion& rotation = source.getRotation();
    destination->position_m[0] = (float)position.x();
    destination->position_m[1] = (float)position.y();
    destination->position_m[2] = (float)position.z();
    destination->rotation_xyzw[0] = (float)rotation.x();
    destination->rotation_xyzw[1] = (float)rotation.y();
    destination->rotation_xyzw[2] = (float)rotation.z();
    destination->rotation_xyzw[3] = (float)rotation.w();
}

SageTransform* find_transform(SageTransformView* view, SageEntity entity) {
    for (uint32_t i = 0; i < view->count; ++i) {
        if (view->entities[i] == entity) return &view->components[i];
    }
    return NULL;
}

} // namespace

struct SagePhysicsWorld {
    btDefaultCollisionConfiguration* collision_configuration;
    btCollisionDispatcher* dispatcher;
    btDbvtBroadphase* broadphase;
    btSequentialImpulseConstraintSolver* solver;
    btDiscreteDynamicsWorld* dynamics_world;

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

    SageContactEvent* contacts;
    size_t contact_count;
    size_t contact_capacity;
    size_t contact_cursor;

    SageWorld* ecs_world;
    SageResult last_error;
};

namespace {

void destroy_record(SagePhysicsWorld* physics, BodyRecord* record) {
    if (!record) return;
    if (physics && physics->dynamics_world && record->rigid_body) {
        physics->dynamics_world->removeRigidBody(record->rigid_body);
    }
    bt_delete(record->rigid_body);
    bt_delete(record->motion_state);
    bt_delete(record->shape);
    if (record->child_shapes) {
        for (uint32_t i = 0u; i < record->child_shape_count; ++i) {
            bt_delete(record->child_shapes[i]);
        }
        std::free(record->child_shapes);
    }
    bt_delete(record->mesh_iface);
    std::free(record->aux_floats);
    std::free(record->aux_ints);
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

bool push_contact(SagePhysicsWorld* physics, const SageContactEvent& event) {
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

bool collect_contacts(SagePhysicsWorld* physics) {
    const int manifold_count = physics->dispatcher->getNumManifolds();
    for (int manifold_index = 0; manifold_index < manifold_count; ++manifold_index) {
        btPersistentManifold* manifold =
            physics->dispatcher->getManifoldByIndexInternal(manifold_index);
        const btCollisionObject* object_a =
            static_cast<const btCollisionObject*>(manifold->getBody0());
        const btCollisionObject* object_b =
            static_cast<const btCollisionObject*>(manifold->getBody1());
        const BodyRecord* record_a =
            static_cast<const BodyRecord*>(object_a->getUserPointer());
        const BodyRecord* record_b =
            static_cast<const BodyRecord*>(object_b->getUserPointer());
        if (!record_a || !record_b) continue;

        const btRigidBody* body_a = btRigidBody::upcast(object_a);
        const btRigidBody* body_b = btRigidBody::upcast(object_b);
        for (int point_index = 0; point_index < manifold->getNumContacts(); ++point_index) {
            const btManifoldPoint& point = manifold->getContactPoint(point_index);
            if (point.getDistance() > 0.0f) continue;

            SageContactEvent event;
            const btVector3& point_a = point.getPositionWorldOnA();
            const btVector3& point_b = point.getPositionWorldOnB();
            const btVector3& normal = point.m_normalWorldOnB;
            btVector3 velocity_a(0, 0, 0);
            btVector3 velocity_b(0, 0, 0);
            if (body_a) {
                velocity_a = body_a->getVelocityInLocalPoint(
                    point_a - body_a->getWorldTransform().getOrigin());
            }
            if (body_b) {
                velocity_b = body_b->getVelocityInLocalPoint(
                    point_b - body_b->getWorldTransform().getOrigin());
            }

            event.entity_a = record_a->entity;
            event.entity_b = record_b->entity;
            event.point_a_m[0] = (float)point_a.x();
            event.point_a_m[1] = (float)point_a.y();
            event.point_a_m[2] = (float)point_a.z();
            event.point_b_m[0] = (float)point_b.x();
            event.point_b_m[1] = (float)point_b.y();
            event.point_b_m[2] = (float)point_b.z();
            event.normal_world_on_b[0] = (float)normal.x();
            event.normal_world_on_b[1] = (float)normal.y();
            event.normal_world_on_b[2] = (float)normal.z();
            event.relative_speed_mps = (float)(velocity_a - velocity_b).length();
            event.applied_impulse_ns = (float)point.getAppliedImpulse();
            event.separation_m = (float)point.getDistance();
            event.material_tag_a = record_a->material_tag;
            event.material_tag_b = record_b->material_tag;
            if (!push_contact(physics, event)) return false;
        }
    }
    return true;
}

void fixed_update_impl(SageWorld* world, const SageSystemContext* context, void* user_data) {
    SagePhysicsWorld* physics = static_cast<SagePhysicsWorld*>(user_data);
    if (!physics || !context || physics->last_error != SAGE_OK) return;

    SageTransformView transforms;
    if (sage_ecs_transform_view(world, &transforms) != SAGE_OK) {
        physics->last_error = SAGE_ERR_PHYSICS;
        return;
    }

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

        const bool dynamic = record->rigid_body->getInvMass() > 0.0f;
        if (!dynamic) {
            const btTransform bullet_transform = to_bullet_transform(*transform);
            record->rigid_body->setWorldTransform(bullet_transform);
            record->motion_state->setWorldTransform(bullet_transform);
            physics->dynamics_world->updateSingleAabb(record->rigid_body);
        }
        ++i;
    }

    physics->dynamics_world->stepSimulation(context->delta_seconds, 0,
                                             context->delta_seconds);
    if (!collect_contacts(physics)) {
        physics->last_error = SAGE_ERR_NOMEM;
        return;
    }

    for (uint32_t i = 0; i < physics->record_count; ++i) {
        BodyRecord* record = physics->records[i];
        if (record->rigid_body->getInvMass() <= 0.0f) continue;
        SageTransform* transform = find_transform(&transforms, record->entity);
        if (!transform) continue;
        btTransform bullet_transform;
        record->motion_state->getWorldTransform(bullet_transform);
        from_bullet_transform(bullet_transform, transform);
    }
}

void free_world_storage(SagePhysicsWorld* physics) {
    if (!physics) return;
    if (physics->dynamics_world) {
        for (uint32_t i = 0u; i < physics->constraint_count; ++i) {
            if (physics->constraints[i]) {
                if (physics->constraints[i]->constraint) {
                    physics->dynamics_world->removeConstraint(physics->constraints[i]->constraint);
                    bt_delete(physics->constraints[i]->constraint);
                }
                std::free(physics->constraints[i]);
            }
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

    bt_delete(physics->dynamics_world);
    bt_delete(physics->solver);
    bt_delete(physics->broadphase);
    bt_delete(physics->dispatcher);
    bt_delete(physics->collision_configuration);
    std::free(physics);
}

btRigidBody* find_live_body(const SagePhysicsWorld* physics, SageEntity entity) {
    if (!physics || !physics->ecs_world) return NULL;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return NULL;
    const SagePhysicsBody* component = sage_ecs_physics_body_get(physics->ecs_world, entity);
    if (!component || !component->backend_handle) return NULL;
    BodyRecord* record = lookup_record(physics, component->backend_handle);
    if (!record || record->entity != entity) return NULL;
    return record->rigid_body;
}

} // namespace

extern "C" void sage_phys_fixed_system(SageWorld* world,
                                       const SageSystemContext* context,
                                       void* user_data) {
    fixed_update_impl(world, context, user_data);
}

extern "C" const char* sage_phys_backend_name(void) {
    return "bullet";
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

    SagePhysicsWorld* physics = static_cast<SagePhysicsWorld*>(
        std::calloc(1, sizeof(SagePhysicsWorld)));
    if (!physics) return NULL;
    physics->last_error = SAGE_OK;

    void* cfg_mem = SAGE_BT_ALLOC(btDefaultCollisionConfiguration);
    if (cfg_mem) {
        physics->collision_configuration = new (cfg_mem) btDefaultCollisionConfiguration();
    }
    void* disp_mem = physics->collision_configuration
                         ? SAGE_BT_ALLOC(btCollisionDispatcher)
                         : NULL;
    if (disp_mem) {
        physics->dispatcher =
            new (disp_mem) btCollisionDispatcher(physics->collision_configuration);
        btGImpactCollisionAlgorithm::registerAlgorithm(physics->dispatcher);
    }
    void* bp_mem = physics->dispatcher ? SAGE_BT_ALLOC(btDbvtBroadphase) : NULL;
    if (bp_mem) {
        physics->broadphase = new (bp_mem) btDbvtBroadphase();
    }
    void* solver_mem = physics->broadphase
                           ? SAGE_BT_ALLOC(btSequentialImpulseConstraintSolver)
                           : NULL;
    if (solver_mem) {
        physics->solver = new (solver_mem) btSequentialImpulseConstraintSolver();
    }
    void* world_mem = physics->solver ? SAGE_BT_ALLOC(btDiscreteDynamicsWorld) : NULL;
    if (world_mem) {
        physics->dynamics_world = new (world_mem) btDiscreteDynamicsWorld(
            physics->dispatcher, physics->broadphase,
            physics->solver, physics->collision_configuration);
    }
    if (!physics->dynamics_world) {
        free_world_storage(physics);
        return NULL;
    }

    physics->dynamics_world->setGravity(btVector3(config.gravity_mps2[0],
                                                   config.gravity_mps2[1],
                                                   config.gravity_mps2[2]));
    physics->dynamics_world->getSolverInfo().m_numIterations =
        (int)config.solver_iterations;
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

extern "C" SageResult sage_phys_body_add(SagePhysicsWorld* physics, SageEntity entity) {
    if (!physics || !physics->ecs_world) return SAGE_ERR_ARGUMENT;
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform) return SAGE_ERR_NOT_FOUND;
    if (body->backend_handle != 0 || !valid_body_desc(*body) || !finite_transform(*transform))
        return SAGE_ERR_ARGUMENT;

    if (!ensure_slot_capacity(physics) || !ensure_record_capacity(physics))
        return SAGE_ERR_NOMEM;

    BodyRecord* record = static_cast<BodyRecord*>(std::calloc(1, sizeof(BodyRecord)));
    if (!record) return SAGE_ERR_NOMEM;

    switch (body->shape) {
        case SAGE_PHYSICS_SHAPE_BOX: {
            void* mem = SAGE_BT_ALLOC(btBoxShape);
            if (mem) {
                record->shape = new (mem) btBoxShape(btVector3(body->dimensions_m[0],
                                                               body->dimensions_m[1],
                                                               body->dimensions_m[2]));
            }
            break;
        }
        case SAGE_PHYSICS_SHAPE_SPHERE: {
            void* mem = SAGE_BT_ALLOC(btSphereShape);
            if (mem) record->shape = new (mem) btSphereShape(body->dimensions_m[0]);
            break;
        }
        case SAGE_PHYSICS_SHAPE_CAPSULE: {
            void* mem = SAGE_BT_ALLOC(btCapsuleShape);
            if (mem) {
                record->shape = new (mem) btCapsuleShape(body->dimensions_m[0],
                                                         body->dimensions_m[1] * 2.0f);
            }
            break;
        }
        default:
            destroy_record(NULL, record);
            return SAGE_ERR_ARGUMENT;
    }
    if (!record->shape) {
        destroy_record(NULL, record);
        return SAGE_ERR_NOMEM;
    }

    const bool kinematic = (body->flags & SAGE_PHYSICS_BODY_KINEMATIC) != 0;
    const bool is_static = (body->flags & SAGE_PHYSICS_BODY_STATIC) != 0 ||
                           body->mass_kg <= 0.0f;
    const btScalar mass = (kinematic || is_static) ? 0.0f : body->mass_kg;
    const btTransform initial_transform = to_bullet_transform(*transform);

    void* ms_mem = SAGE_BT_ALLOC(btDefaultMotionState);
    if (ms_mem) record->motion_state = new (ms_mem) btDefaultMotionState(initial_transform);
    if (!record->motion_state) {
        destroy_record(NULL, record);
        return SAGE_ERR_NOMEM;
    }

    btVector3 inertia(0, 0, 0);
    if (mass > 0.0f) record->shape->calculateLocalInertia(mass, inertia);
    btRigidBody::btRigidBodyConstructionInfo construction(
        mass, record->motion_state, record->shape, inertia);
    void* rb_mem = SAGE_BT_ALLOC(btRigidBody);
    if (rb_mem) record->rigid_body = new (rb_mem) btRigidBody(construction);
    if (!record->rigid_body) {
        destroy_record(NULL, record);
        return SAGE_ERR_NOMEM;
    }

    record->rigid_body->setFriction(body->friction);
    record->rigid_body->setRestitution(body->restitution);
    if (kinematic) {
        record->rigid_body->setCollisionFlags(
            record->rigid_body->getCollisionFlags() | btCollisionObject::CF_KINEMATIC_OBJECT);
        record->rigid_body->setActivationState(DISABLE_DEACTIVATION);
    }
    if (body->flags & SAGE_PHYSICS_BODY_TRIGGER) {
        record->rigid_body->setCollisionFlags(
            record->rigid_body->getCollisionFlags() |
            btCollisionObject::CF_NO_CONTACT_RESPONSE);
    }

    uint32_t slot;
    if (physics->free_slot_count > 0) {
        slot = physics->free_slots[--physics->free_slot_count];
    } else {
        if (physics->slot_used == UINT32_MAX) {
            destroy_record(NULL, record);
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

    physics->records[dense] = record;
    physics->slot_to_dense[slot] = dense;
    record->rigid_body->setUserPointer(record);
    physics->dynamics_world->addRigidBody(record->rigid_body,
                                          (int)(record->collision_layer & 0x7FFFu),
                                          (int)(record->collision_mask & 0x7FFFu));

    SagePhysicsBody updated = *body;
    updated.backend_handle = handle;
    const SageResult result = sage_ecs_physics_body_set(physics->ecs_world, entity, &updated);
    if (result != SAGE_OK) {
        erase_record_at(physics, dense);
        return result;
    }
    return SAGE_OK;
}

static SageResult finalize_custom_bullet_body(SagePhysicsWorld* physics,
                                              SageEntity entity,
                                              const SagePhysicsBody* body,
                                              const SageTransform* transform,
                                              BodyRecord* record,
                                              bool force_static) {
    const bool kinematic = !force_static && ((body->flags & SAGE_PHYSICS_BODY_KINEMATIC) != 0);
    const bool is_static = force_static || (body->flags & SAGE_PHYSICS_BODY_STATIC) != 0 || body->mass_kg <= 0.0f;
    const btScalar mass = (kinematic || is_static) ? 0.0f : body->mass_kg;
    const btTransform initial_transform = to_bullet_transform(*transform);

    void* ms_mem = SAGE_BT_ALLOC(btDefaultMotionState);
    if (ms_mem) record->motion_state = new (ms_mem) btDefaultMotionState(initial_transform);
    if (!record->motion_state) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }

    btVector3 inertia(0, 0, 0);
    if (mass > 0.0f) record->shape->calculateLocalInertia(mass, inertia);
    btRigidBody::btRigidBodyConstructionInfo ci(mass, record->motion_state, record->shape, inertia);
    void* rb_mem = SAGE_BT_ALLOC(btRigidBody);
    if (rb_mem) record->rigid_body = new (rb_mem) btRigidBody(ci);
    if (!record->rigid_body) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }

    record->rigid_body->setFriction(body->friction);
    record->rigid_body->setRestitution(body->restitution);
    if (kinematic) {
        record->rigid_body->setCollisionFlags(record->rigid_body->getCollisionFlags() | btCollisionObject::CF_KINEMATIC_OBJECT);
        record->rigid_body->setActivationState(DISABLE_DEACTIVATION);
    }

    uint32_t slot = (physics->free_slot_count > 0) ? physics->free_slots[--physics->free_slot_count] : physics->slot_used++;
    const uint32_t dense = physics->record_count++;
    const uint64_t handle = make_body_handle(slot, physics->slot_generations[slot]);

    record->entity = entity;
    record->handle = handle;
    record->slot = slot;
    record->flags = body->flags | (force_static ? SAGE_PHYSICS_BODY_STATIC : 0u);
    record->material_tag = body->material_tag;
    record->collision_layer = body->collision_layer ? body->collision_layer : SAGE_PHYS_LAYER_DEFAULT;
    record->collision_mask = body->collision_mask ? body->collision_mask : SAGE_PHYS_MASK_ALL;

    physics->records[dense] = record;
    physics->slot_to_dense[slot] = dense;
    record->rigid_body->setUserPointer(record);
    physics->dynamics_world->addRigidBody(record->rigid_body,
                                          (int)(record->collision_layer & 0x7FFFu),
                                          (int)(record->collision_mask & 0x7FFFu));

    SagePhysicsBody updated = *body;
    updated.backend_handle = handle;
    const SageResult res = sage_ecs_physics_body_set(physics->ecs_world, entity, &updated);
    if (res != SAGE_OK) { erase_record_at(physics, dense); return res; }
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_add_compound(SagePhysicsWorld* physics,
                                                  SageEntity entity,
                                                  const SageCompoundSubShape* sub_shapes,
                                                  uint32_t sub_shape_count) {
    if (!physics || !physics->ecs_world || !sub_shapes || sub_shape_count == 0u) return SAGE_ERR_ARGUMENT;
    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform || body->backend_handle != 0) return SAGE_ERR_ARGUMENT;
    if (!ensure_slot_capacity(physics) || !ensure_record_capacity(physics)) return SAGE_ERR_NOMEM;

    BodyRecord* record = static_cast<BodyRecord*>(std::calloc(1, sizeof(BodyRecord)));
    if (!record) return SAGE_ERR_NOMEM;
    void* cmem = SAGE_BT_ALLOC(btCompoundShape);
    if (!cmem) { std::free(record); return SAGE_ERR_NOMEM; }
    btCompoundShape* comp = new (cmem) btCompoundShape();
    record->shape = comp;
    record->child_shapes = static_cast<btCollisionShape**>(std::calloc(sub_shape_count, sizeof(btCollisionShape*)));
    if (!record->child_shapes) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }

    for (uint32_t i = 0u; i < sub_shape_count; ++i) {
        const SageCompoundSubShape& sub = sub_shapes[i];
        btCollisionShape* ch = NULL;
        if (sub.shape == SAGE_PHYSICS_SHAPE_BOX) {
            void* m = SAGE_BT_ALLOC(btBoxShape);
            if (m) ch = new (m) btBoxShape(btVector3(sub.dimensions_m[0], sub.dimensions_m[1], sub.dimensions_m[2]));
        } else if (sub.shape == SAGE_PHYSICS_SHAPE_SPHERE) {
            void* m = SAGE_BT_ALLOC(btSphereShape);
            if (m) ch = new (m) btSphereShape(sub.dimensions_m[0]);
        } else if (sub.shape == SAGE_PHYSICS_SHAPE_CAPSULE) {
            void* m = SAGE_BT_ALLOC(btCapsuleShape);
            if (m) ch = new (m) btCapsuleShape(sub.dimensions_m[0], sub.dimensions_m[1] * 2.0f);
        }
        if (!ch) { destroy_record(NULL, record); return SAGE_ERR_ARGUMENT; }
        record->child_shapes[record->child_shape_count++] = ch;
        btQuaternion q(sub.local_rot_xyzw[0], sub.local_rot_xyzw[1], sub.local_rot_xyzw[2], sub.local_rot_xyzw[3]);
        if (q.length2() < SIMD_EPSILON) q.setValue(0, 0, 0, 1); else q.normalize();
        comp->addChildShape(btTransform(q, btVector3(sub.local_pos_m[0], sub.local_pos_m[1], sub.local_pos_m[2])), ch);
    }
    return finalize_custom_bullet_body(physics, entity, body, transform, record, false);
}

extern "C" SageResult sage_phys_body_add_convex_hull(SagePhysicsWorld* physics,
                                                     SageEntity entity,
                                                     const float* points_xyz,
                                                     uint32_t point_count) {
    if (!physics || !physics->ecs_world || !points_xyz || point_count < 4u) return SAGE_ERR_ARGUMENT;
    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform || body->backend_handle != 0) return SAGE_ERR_ARGUMENT;
    if (!ensure_slot_capacity(physics) || !ensure_record_capacity(physics)) return SAGE_ERR_NOMEM;

    BodyRecord* record = static_cast<BodyRecord*>(std::calloc(1, sizeof(BodyRecord)));
    if (!record) return SAGE_ERR_NOMEM;
    void* hmem = SAGE_BT_ALLOC(btConvexHullShape);
    if (!hmem) { std::free(record); return SAGE_ERR_NOMEM; }
    btConvexHullShape* hull = new (hmem) btConvexHullShape();
    for (uint32_t i = 0u; i < point_count; ++i) {
        hull->addPoint(btVector3(points_xyz[i * 3u], points_xyz[i * 3u + 1u], points_xyz[i * 3u + 2u]), false);
    }
    hull->recalcLocalAabb();
    record->shape = hull;
    return finalize_custom_bullet_body(physics, entity, body, transform, record, false);
}

extern "C" SageResult sage_phys_body_add_triangle_mesh(SagePhysicsWorld* physics,
                                                       SageEntity entity,
                                                       const float* positions_xyz,
                                                       uint32_t vertex_count,
                                                       const uint32_t* indices,
                                                       uint32_t index_count) {
    if (!physics || !physics->ecs_world || !positions_xyz || !indices || vertex_count < 3u || index_count < 3u)
        return SAGE_ERR_ARGUMENT;
    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform || body->backend_handle != 0) return SAGE_ERR_ARGUMENT;
    if (!ensure_slot_capacity(physics) || !ensure_record_capacity(physics)) return SAGE_ERR_NOMEM;

    BodyRecord* record = static_cast<BodyRecord*>(std::calloc(1, sizeof(BodyRecord)));
    if (!record) return SAGE_ERR_NOMEM;
    record->aux_floats = static_cast<float*>(std::malloc((size_t)vertex_count * 3u * sizeof(float)));
    record->aux_ints = static_cast<int*>(std::malloc((size_t)index_count * sizeof(int)));
    if (!record->aux_floats || !record->aux_ints) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }
    std::memcpy(record->aux_floats, positions_xyz, (size_t)vertex_count * 3u * sizeof(float));
    for (uint32_t i = 0u; i < index_count; ++i) record->aux_ints[i] = (int)indices[i];

    void* imem = SAGE_BT_ALLOC(btTriangleIndexVertexArray);
    if (imem) {
        record->mesh_iface = new (imem) btTriangleIndexVertexArray(
            (int)(index_count / 3u), record->aux_ints, 3 * (int)sizeof(int),
            (int)vertex_count, record->aux_floats, 3 * (int)sizeof(float));
    }
    void* smem = SAGE_BT_ALLOC(btBvhTriangleMeshShape);
    if (smem && record->mesh_iface) {
        record->shape = new (smem) btBvhTriangleMeshShape(record->mesh_iface, true);
    }
    if (!record->shape) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }
    return finalize_custom_bullet_body(physics, entity, body, transform, record, true);
}

extern "C" SageResult sage_phys_body_add_heightfield(SagePhysicsWorld* physics,
                                                     SageEntity entity,
                                                     const float* heights_y,
                                                     uint32_t grid_size,
                                                     float cell_size_m,
                                                     float height_scale) {
    if (!physics || !physics->ecs_world || !heights_y || grid_size < 2u || cell_size_m <= 0.0f || height_scale <= 0.0f)
        return SAGE_ERR_ARGUMENT;
    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform || body->backend_handle != 0) return SAGE_ERR_ARGUMENT;
    if (!ensure_slot_capacity(physics) || !ensure_record_capacity(physics)) return SAGE_ERR_NOMEM;

    BodyRecord* record = static_cast<BodyRecord*>(std::calloc(1, sizeof(BodyRecord)));
    if (!record) return SAGE_ERR_NOMEM;
    size_t n = (size_t)grid_size * (size_t)grid_size;
    record->aux_floats = static_cast<float*>(std::malloc(n * sizeof(float)));
    if (!record->aux_floats) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }
    float mn = heights_y[0] * height_scale, mx = mn;
    for (size_t i = 0; i < n; ++i) {
        float v = heights_y[i] * height_scale;
        record->aux_floats[i] = v;
        if (v < mn) mn = v;
        if (v > mx) mx = v;
    }
    if (mx - mn < 0.01f) mx = mn + 0.01f;
    void* smem = SAGE_BT_ALLOC(btHeightfieldTerrainShape);
    if (!smem) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }
    btHeightfieldTerrainShape* hf = new (smem) btHeightfieldTerrainShape(
        (int)grid_size, (int)grid_size, record->aux_floats, 1.0f, mn, mx, 1, PHY_FLOAT, false);
    hf->setLocalScaling(btVector3(cell_size_m, 1.0f, cell_size_m));
    record->shape = hf;
    SageTransform adj = *transform;
    adj.position_m[1] += (mn + mx) * 0.5f;
    return finalize_custom_bullet_body(physics, entity, body, &adj, record, true);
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
    if (sage_ecs_world_is_advancing(physics->ecs_world)) return SAGE_ERR_BUSY;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(linear_velocity_mps[i]) ||
            !std::isfinite(angular_velocity_rps[i])) return SAGE_ERR_ARGUMENT;
    }

    const SagePhysicsBody* component = sage_ecs_physics_body_get(physics->ecs_world, entity);
    if (!component || !component->backend_handle) return SAGE_ERR_NOT_FOUND;
    BodyRecord* record = lookup_record(physics, component->backend_handle);
    if (!record || record->entity != entity) return SAGE_ERR_PHYSICS;

    btRigidBody* body = record->rigid_body;
    if (!body || body->getInvMass() <= 0.0f) return SAGE_ERR_ARGUMENT;
    body->setLinearVelocity(btVector3(linear_velocity_mps[0],
                                      linear_velocity_mps[1],
                                      linear_velocity_mps[2]));
    body->setAngularVelocity(btVector3(angular_velocity_rps[0],
                                       angular_velocity_rps[1],
                                       angular_velocity_rps[2]));
    body->activate(true);
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_get_velocity(
    const SagePhysicsWorld* physics,
    SageEntity entity,
    float out_linear_velocity_mps[3],
    float out_angular_velocity_rps[3]) {
    if (!physics || !physics->ecs_world) return SAGE_ERR_ARGUMENT;
    if (!sage_ecs_entity_alive(physics->ecs_world, entity)) return SAGE_ERR_INVALID_ENTITY;

    btRigidBody* body = find_live_body(physics, entity);
    if (!body) return SAGE_ERR_NOT_FOUND;

    if (out_linear_velocity_mps) {
        const btVector3& v = body->getLinearVelocity();
        out_linear_velocity_mps[0] = (float)v.x();
        out_linear_velocity_mps[1] = (float)v.y();
        out_linear_velocity_mps[2] = (float)v.z();
    }
    if (out_angular_velocity_rps) {
        const btVector3& w = body->getAngularVelocity();
        out_angular_velocity_rps[0] = (float)w.x();
        out_angular_velocity_rps[1] = (float)w.y();
        out_angular_velocity_rps[2] = (float)w.z();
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

    btRigidBody* body = find_live_body(physics, entity);
    if (!body) return SAGE_ERR_NOT_FOUND;
    if (body->getInvMass() <= 0.0f) return SAGE_ERR_ARGUMENT;

    body->activate(true);
    body->applyCentralImpulse(btVector3(impulse_ns[0], impulse_ns[1], impulse_ns[2]));
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_apply_impulse_at_point(
    SagePhysicsWorld* physics, SageEntity entity,
    const float impulse_ns[3], const float world_point_m[3]) {
    if (!physics || !impulse_ns || !world_point_m) return SAGE_ERR_ARGUMENT;
    btRigidBody* body = find_live_body(physics, entity);
    if (!body || body->getInvMass() <= 0.0f) return SAGE_ERR_ARGUMENT;
    body->activate(true);
    btVector3 rel = btVector3(world_point_m[0], world_point_m[1], world_point_m[2]) - body->getCenterOfMassPosition();
    body->applyImpulse(btVector3(impulse_ns[0], impulse_ns[1], impulse_ns[2]), rel);
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_apply_force_at_point(
    SagePhysicsWorld* physics, SageEntity entity,
    const float force_n[3], const float world_point_m[3]) {
    if (!physics || !force_n || !world_point_m) return SAGE_ERR_ARGUMENT;
    btRigidBody* body = find_live_body(physics, entity);
    if (!body || body->getInvMass() <= 0.0f) return SAGE_ERR_ARGUMENT;
    body->activate(true);
    btVector3 rel = btVector3(world_point_m[0], world_point_m[1], world_point_m[2]) - body->getCenterOfMassPosition();
    body->applyForce(btVector3(force_n[0], force_n[1], force_n[2]), rel);
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_apply_torque(
    SagePhysicsWorld* physics, SageEntity entity, const float torque_nm[3]) {
    if (!physics || !torque_nm) return SAGE_ERR_ARGUMENT;
    btRigidBody* body = find_live_body(physics, entity);
    if (!body || body->getInvMass() <= 0.0f) return SAGE_ERR_ARGUMENT;
    body->activate(true);
    body->applyTorque(btVector3(torque_nm[0], torque_nm[1], torque_nm[2]));
    return SAGE_OK;
}

extern "C" SageResult sage_phys_body_set_friction(
    SagePhysicsWorld* physics, SageEntity entity, float friction) {
    if (!physics || !std::isfinite(friction) || friction < 0.0f) return SAGE_ERR_ARGUMENT;
    btRigidBody* body = find_live_body(physics, entity);
    if (!body) return SAGE_ERR_NOT_FOUND;
    body->setFriction(friction);
    return SAGE_OK;
}

extern "C" SageResult sage_phys_constraint_create(SagePhysicsWorld* physics,
                                                  const SagePhysicsConstraintDesc* desc,
                                                  SagePhysicsConstraint* out_constraint) {
    if (!physics || !physics->dynamics_world || !desc || !out_constraint) return SAGE_ERR_ARGUMENT;
    btRigidBody* ba = find_live_body(physics, desc->entity_a);
    btRigidBody* bb = (desc->entity_b != SAGE_NULL_ENTITY) ? find_live_body(physics, desc->entity_b) : NULL;
    if (!ba) return SAGE_ERR_NOT_FOUND;
    if (desc->entity_b != SAGE_NULL_ENTITY && !bb) return SAGE_ERR_NOT_FOUND;

    btVector3 anchor(desc->anchor_world_m[0], desc->anchor_world_m[1], desc->anchor_world_m[2]);
    btVector3 axis(desc->axis_world[0], desc->axis_world[1], desc->axis_world[2]);
    if (axis.length2() < 1e-8f) axis.setValue(0, 1, 0); else axis.normalize();
    btTransform world_frame(btQuaternion::getIdentity(), anchor);
    btTransform fa = ba->getCenterOfMassTransform().inverse() * world_frame;
    btTransform fb = bb ? (bb->getCenterOfMassTransform().inverse() * world_frame) : world_frame;
    btTypedConstraint* c = NULL;

    if (desc->type == SAGE_CONSTRAINT_HINGE) {
        btVector3 local_axis_a = ba->getCenterOfMassTransform().getBasis().transpose() * axis;
        void* mem = SAGE_BT_ALLOC(btHingeConstraint);
        if (mem) {
            if (bb) {
                btVector3 local_axis_b = bb->getCenterOfMassTransform().getBasis().transpose() * axis;
                auto* hc = new (mem) btHingeConstraint(*ba, *bb, fa.getOrigin(), fb.getOrigin(), local_axis_a, local_axis_b);
                if (desc->limit_min <= desc->limit_max) hc->setLimit(desc->limit_min, desc->limit_max);
                c = hc;
            } else {
                auto* hc = new (mem) btHingeConstraint(*ba, fa.getOrigin(), local_axis_a);
                if (desc->limit_min <= desc->limit_max) hc->setLimit(desc->limit_min, desc->limit_max);
                c = hc;
            }
        }
    } else if (desc->type == SAGE_CONSTRAINT_SLIDER) {
        void* mem = SAGE_BT_ALLOC(btSliderConstraint);
        if (mem) {
            btRigidBody& other = bb ? *bb : btTypedConstraint::getFixedBody();
            auto* sc = new (mem) btSliderConstraint(*ba, other, fa, fb, true);
            if (desc->limit_min <= desc->limit_max) {
                sc->setLowerLinLimit(desc->limit_min);
                sc->setUpperLinLimit(desc->limit_max);
            }
            c = sc;
        }
    } else if (desc->type == SAGE_CONSTRAINT_CONE_TWIST) {
        void* mem = SAGE_BT_ALLOC(btConeTwistConstraint);
        if (mem) {
            btRigidBody& other = bb ? *bb : btTypedConstraint::getFixedBody();
            auto* ct = new (mem) btConeTwistConstraint(*ba, other, fa, fb);
            float cone = desc->cone_half_angle_rad > 0.0f ? desc->cone_half_angle_rad : 0.7f;
            float tw = desc->twist_half_angle_rad > 0.0f ? desc->twist_half_angle_rad : 0.5f;
            ct->setLimit(cone, cone, tw);
            c = ct;
        }
    } else if (desc->type == SAGE_CONSTRAINT_SIX_DOF_SPRING) {
        void* mem = SAGE_BT_ALLOC(btGeneric6DofSpring2Constraint);
        if (mem) {
            btRigidBody& other = bb ? *bb : btTypedConstraint::getFixedBody();
            auto* s6 = new (mem) btGeneric6DofSpring2Constraint(*ba, other, fa, fb);
            s6->setLinearLowerLimit(btVector3(desc->linear_limit_min[0], desc->linear_limit_min[1], desc->linear_limit_min[2]));
            s6->setLinearUpperLimit(btVector3(desc->linear_limit_max[0], desc->linear_limit_max[1], desc->linear_limit_max[2]));
            if (desc->spring_frequency_hz > 0.0f) {
                for (int k = 0; k < 3; ++k) {
                    if (desc->linear_limit_min[k] < desc->linear_limit_max[k]) {
                        s6->enableSpring(k, true);
                        s6->setStiffness(k, desc->spring_frequency_hz * desc->spring_frequency_hz * 10.0f);
                        s6->setDamping(k, desc->spring_damping);
                    }
                }
            }
            c = s6;
        }
    }
    if (!c) return SAGE_ERR_PHYSICS;

    if (physics->constraint_count == physics->constraint_capacity) {
        uint32_t nc = physics->constraint_capacity ? physics->constraint_capacity * 2u : 16u;
        ConstraintRecord** next = static_cast<ConstraintRecord**>(std::realloc(physics->constraints, nc * sizeof(ConstraintRecord*)));
        if (!next) { bt_delete(c); return SAGE_ERR_NOMEM; }
        physics->constraints = next;
        physics->constraint_capacity = nc;
    }
    ConstraintRecord* cr = static_cast<ConstraintRecord*>(std::calloc(1, sizeof(ConstraintRecord)));
    if (!cr) { bt_delete(c); return SAGE_ERR_NOMEM; }
    if (physics->next_constraint_id == 0u) physics->next_constraint_id = 1u;
    cr->handle = physics->next_constraint_id++;
    cr->type = desc->type;
    cr->constraint = c;
    physics->constraints[physics->constraint_count++] = cr;
    physics->dynamics_world->addConstraint(c, true);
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
            static_cast<btHingeConstraint*>(cr->constraint)->enableAngularMotor(max_effort > 0.0f, target_velocity, max_effort);
        } else if (cr->type == SAGE_CONSTRAINT_SLIDER) {
            auto* sc = static_cast<btSliderConstraint*>(cr->constraint);
            sc->setPoweredLinMotor(max_effort > 0.0f);
            sc->setTargetLinMotorVelocity(-target_velocity);
            sc->setMaxLinMotorForce(max_effort);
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
        physics->dynamics_world->removeConstraint(cr->constraint);
        bt_delete(cr->constraint);
        std::free(cr);
        physics->constraints[i] = physics->constraints[--physics->constraint_count];
        return SAGE_OK;
    }
    return SAGE_ERR_NOT_FOUND;
}

extern "C" int32_t sage_phys_contacts_poll(SagePhysicsWorld* physics,
                                           SageContactEvent* output,
                                           int32_t capacity) {
    if (!physics || capacity < 0 || (capacity > 0 && !output)) return -1;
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

struct SageBtFilteredRayCallback : public btCollisionWorld::ClosestRayResultCallback {
    uint32_t mask;
    SageEntity ignore;
    SageBtFilteredRayCallback(const btVector3& from, const btVector3& to, uint32_t m, SageEntity ig)
        : ClosestRayResultCallback(from, to), mask(m ? m : SAGE_PHYS_MASK_ALL), ignore(ig) {}
    bool needsCollision(btBroadphaseProxy* proxy0) const override {
        const btCollisionObject* co = static_cast<const btCollisionObject*>(proxy0->m_clientObject);
        const BodyRecord* r = co ? static_cast<const BodyRecord*>(co->getUserPointer()) : NULL;
        if (r) {
            if (ignore != SAGE_NULL_ENTITY && r->entity == ignore) return false;
            if ((r->collision_layer & mask) == 0u) return false;
        }
        return true;
    }
};

struct SageBtFilteredConvexCallback : public btCollisionWorld::ClosestConvexResultCallback {
    uint32_t mask;
    SageEntity ignore;
    SageBtFilteredConvexCallback(const btVector3& from, const btVector3& to, uint32_t m, SageEntity ig)
        : ClosestConvexResultCallback(from, to), mask(m ? m : SAGE_PHYS_MASK_ALL), ignore(ig) {}
    bool needsCollision(btBroadphaseProxy* proxy0) const override {
        const btCollisionObject* co = static_cast<const btCollisionObject*>(proxy0->m_clientObject);
        const BodyRecord* r = co ? static_cast<const BodyRecord*>(co->getUserPointer()) : NULL;
        if (r) {
            if (ignore != SAGE_NULL_ENTITY && r->entity == ignore) return false;
            if ((r->collision_layer & mask) == 0u) return false;
        }
        return true;
    }
};

struct SageBtOverlapCallback : public btCollisionWorld::ContactResultCallback {
    uint32_t mask;
    SageEntity ignore;
    SageEntity* out;
    int32_t max_n;
    int32_t count;
    SageBtOverlapCallback(uint32_t m, SageEntity ig, SageEntity* o, int32_t mx)
        : mask(m ? m : SAGE_PHYS_MASK_ALL), ignore(ig), out(o), max_n(mx), count(0) {
        m_collisionFilterGroup = -1;
        m_collisionFilterMask = -1;
    }
    btScalar addSingleResult(btManifoldPoint&, const btCollisionObjectWrapper* col0, int, int,
                             const btCollisionObjectWrapper* col1, int, int) override {
        const BodyRecord* r = static_cast<const BodyRecord*>(col1->getCollisionObject()->getUserPointer());
        if (!r) r = static_cast<const BodyRecord*>(col0->getCollisionObject()->getUserPointer());
        if (!r || (ignore != SAGE_NULL_ENTITY && r->entity == ignore) || (r->collision_layer & mask) == 0u) return 0;
        for (int32_t i = 0; i < count; ++i) if (out[i] == r->entity) return 0;
        if (count < max_n) out[count++] = r->entity;
        return 0;
    }
};

extern "C" SageResult sage_phys_raycast_filtered(const SagePhysicsWorld* physics,
                                                 const float from_m[3],
                                                 const float to_m[3],
                                                 uint32_t layer_mask,
                                                 SageEntity ignore_entity,
                                                 SageRayHit* out_hit) {
    if (!physics || !physics->dynamics_world || !from_m || !to_m || !out_hit)
        return SAGE_ERR_ARGUMENT;
    const btVector3 from(from_m[0], from_m[1], from_m[2]);
    const btVector3 to(to_m[0], to_m[1], to_m[2]);
    SageBtFilteredRayCallback cb(from, to, layer_mask, ignore_entity);
    physics->dynamics_world->rayTest(from, to, cb);
    if (!cb.hasHit()) return SAGE_ERR_NOT_FOUND;
    const BodyRecord* record = static_cast<const BodyRecord*>(cb.m_collisionObject->getUserPointer());
    if (!record) return SAGE_ERR_PHYSICS;
    out_hit->entity = record->entity;
    out_hit->point_m[0] = (float)cb.m_hitPointWorld.x();
    out_hit->point_m[1] = (float)cb.m_hitPointWorld.y();
    out_hit->point_m[2] = (float)cb.m_hitPointWorld.z();
    out_hit->normal[0] = (float)cb.m_hitNormalWorld.x();
    out_hit->normal[1] = (float)cb.m_hitNormalWorld.y();
    out_hit->normal[2] = (float)cb.m_hitNormalWorld.z();
    out_hit->fraction = (float)cb.m_closestHitFraction;
    out_hit->material_tag = record->material_tag;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_raycast(const SagePhysicsWorld* physics,
                                        const float from_m[3],
                                        const float to_m[3],
                                        SageRayHit* out_hit) {
    return sage_phys_raycast_filtered(physics, from_m, to_m, SAGE_PHYS_MASK_ALL, SAGE_NULL_ENTITY, out_hit);
}

static SageResult bt_sweep_impl(const SagePhysicsWorld* physics,
                                const btConvexShape* shape,
                                const float from_m[3], const float to_m[3],
                                uint32_t layer_mask, SageEntity ignore_entity,
                                SageSweepHit* out_hit) {
    if (!physics || !physics->dynamics_world || !from_m || !to_m || !out_hit) return SAGE_ERR_ARGUMENT;
    btVector3 f(from_m[0], from_m[1], from_m[2]), t(to_m[0], to_m[1], to_m[2]);
    if ((t - f).length2() <= 1e-12f) return SAGE_ERR_NOT_FOUND;
    SageBtFilteredConvexCallback cb(f, t, layer_mask, ignore_entity);
    physics->dynamics_world->convexSweepTest(shape, btTransform(btQuaternion::getIdentity(), f),
                                             btTransform(btQuaternion::getIdentity(), t), cb);
    if (!cb.hasHit()) return SAGE_ERR_NOT_FOUND;
    const BodyRecord* r = static_cast<const BodyRecord*>(cb.m_hitCollisionObject->getUserPointer());
    if (!r) return SAGE_ERR_PHYSICS;
    out_hit->entity = r->entity;
    out_hit->point_m[0] = (float)cb.m_hitPointWorld.x();
    out_hit->point_m[1] = (float)cb.m_hitPointWorld.y();
    out_hit->point_m[2] = (float)cb.m_hitPointWorld.z();
    out_hit->normal[0] = (float)cb.m_hitNormalWorld.x();
    out_hit->normal[1] = (float)cb.m_hitNormalWorld.y();
    out_hit->normal[2] = (float)cb.m_hitNormalWorld.z();
    out_hit->fraction = (float)cb.m_closestHitFraction;
    out_hit->material_tag = r->material_tag;
    return SAGE_OK;
}

extern "C" SageResult sage_phys_sweep_sphere(const SagePhysicsWorld* physics,
                                             float radius_m, const float from_m[3], const float to_m[3],
                                             uint32_t layer_mask, SageEntity ignore_entity, SageSweepHit* out_hit) {
    if (radius_m <= 0.0f) return SAGE_ERR_ARGUMENT;
    btSphereShape s(radius_m);
    return bt_sweep_impl(physics, &s, from_m, to_m, layer_mask, ignore_entity, out_hit);
}

extern "C" SageResult sage_phys_sweep_capsule(const SagePhysicsWorld* physics,
                                              float radius_m, float half_height_m,
                                              const float from_m[3], const float to_m[3],
                                              uint32_t layer_mask, SageEntity ignore_entity, SageSweepHit* out_hit) {
    if (radius_m <= 0.0f || half_height_m < 0.0f) return SAGE_ERR_ARGUMENT;
    btCapsuleShape s(radius_m, half_height_m * 2.0f);
    return bt_sweep_impl(physics, &s, from_m, to_m, layer_mask, ignore_entity, out_hit);
}

extern "C" int32_t sage_phys_overlap_sphere(const SagePhysicsWorld* physics,
                                            const float center_m[3], float radius_m,
                                            uint32_t layer_mask, SageEntity ignore_entity,
                                            SageEntity* out_entities, int32_t max_entities) {
    if (!physics || !physics->dynamics_world || !center_m || radius_m <= 0.0f || max_entities < 0) return -1;
    btSphereShape s(radius_m);
    btCollisionObject co;
    co.setCollisionShape(&s);
    co.setWorldTransform(btTransform(btQuaternion::getIdentity(), btVector3(center_m[0], center_m[1], center_m[2])));
    SageBtOverlapCallback cb(layer_mask, ignore_entity, out_entities, max_entities);
    physics->dynamics_world->contactTest(&co, cb);
    return cb.count;
}

extern "C" int32_t sage_phys_overlap_aabb(const SagePhysicsWorld* physics,
                                          const float min_m[3], const float max_m[3],
                                          uint32_t layer_mask, SageEntity ignore_entity,
                                          SageEntity* out_entities, int32_t max_entities) {
    if (!physics || !physics->dynamics_world || !min_m || !max_m || max_entities < 0) return -1;
    btVector3 he((max_m[0] - min_m[0]) * 0.5f, (max_m[1] - min_m[1]) * 0.5f, (max_m[2] - min_m[2]) * 0.5f);
    if (he.x() <= 0 || he.y() <= 0 || he.z() <= 0) return -1;
    btBoxShape s(he);
    btCollisionObject co;
    co.setCollisionShape(&s);
    co.setWorldTransform(btTransform(btQuaternion::getIdentity(),
                                     btVector3((min_m[0] + max_m[0]) * 0.5f,
                                               (min_m[1] + max_m[1]) * 0.5f,
                                               (min_m[2] + max_m[2]) * 0.5f)));
    SageBtOverlapCallback cb(layer_mask, ignore_entity, out_entities, max_entities);
    physics->dynamics_world->contactTest(&co, cb);
    return cb.count;
}

extern "C" SageResult sage_phys_bake_triangle_mesh(const float* positions_xyz,
                                                   uint32_t vertex_count,
                                                   const uint32_t* indices,
                                                   uint32_t index_count,
                                                   uint8_t** out_blob,
                                                   size_t* out_size) {
    (void)positions_xyz; (void)vertex_count; (void)indices; (void)index_count;
    if (out_blob) *out_blob = nullptr;
    if (out_size) *out_size = 0u;
    return SAGE_ERR_PHYSICS;
}

extern "C" SageResult sage_phys_bake_convex_hull(const float* points_xyz,
                                                 uint32_t point_count,
                                                 uint8_t** out_blob,
                                                 size_t* out_size) {
    (void)points_xyz; (void)point_count;
    if (out_blob) *out_blob = nullptr;
    if (out_size) *out_size = 0u;
    return SAGE_ERR_PHYSICS;
}

extern "C" void sage_phys_blob_free(void* blob) {
    std::free(blob);
}

extern "C" SageResult sage_phys_body_add_baked(SagePhysicsWorld* physics,
                                               SageEntity entity,
                                               const void* blob,
                                               size_t blob_size) {
    (void)physics; (void)entity; (void)blob; (void)blob_size;
    return SAGE_ERR_PHYSICS;
}

extern "C" SageResult sage_phys_body_add_triangle_mesh_ex(SagePhysicsWorld* physics,
                                                          SageEntity entity,
                                                          const float* positions_xyz,
                                                          uint32_t vertex_count,
                                                          const uint32_t* indices,
                                                          uint32_t index_count,
                                                          const uint16_t* tri_material_ids,
                                                          const SagePhysTriangleMaterial* materials,
                                                          uint32_t material_count) {
    (void)tri_material_ids; (void)materials; (void)material_count;
    return sage_phys_body_add_triangle_mesh(physics, entity, positions_xyz, vertex_count,
                                            indices, index_count);
}

extern "C" SageResult sage_phys_bake_compound_hulls(const float* positions_xyz,
                                                    uint32_t vertex_count,
                                                    const uint32_t* indices,
                                                    uint32_t index_count,
                                                    const SagePhysDecompConfig* config,
                                                    float density_kg_m3,
                                                    uint8_t** out_blob,
                                                    size_t* out_size) {
    (void)positions_xyz; (void)vertex_count; (void)indices; (void)index_count;
    (void)config; (void)density_kg_m3;
    if (out_blob) *out_blob = nullptr;
    if (out_size) *out_size = 0u;
    return SAGE_ERR_PHYSICS;
}

struct SagePhysMeshArchetype {
    SagePhysMeshColliderDesc desc;
    SagePhysMeshMassProperties mass_props;
    float* positions;
    uint32_t vertex_count;
    uint32_t* indices;
    uint32_t index_count;
    SagePhysConvexDecompResult decomp;
    int has_decomp;
    size_t mem_bytes;
};

extern "C" SagePhysMeshArchetype* sage_phys_archetype_create_render_mesh(
    const float* positions_xyz,
    uint32_t vertex_count,
    const uint32_t* indices,
    uint32_t index_count,
    const SagePhysMeshColliderDesc* desc_opt) {
    if (!positions_xyz || !indices || vertex_count < 3u || index_count < 3u) return nullptr;
    SagePhysMeshArchetype* arch = static_cast<SagePhysMeshArchetype*>(
        std::calloc(1, sizeof(SagePhysMeshArchetype)));
    if (!arch) return nullptr;
    arch->desc = desc_opt ? *desc_opt : sage_phys_mesh_collider_desc_default(SAGE_PHYS_COLLIDER_DYNAMIC_HULLS);
    arch->positions = static_cast<float*>(std::malloc((size_t)vertex_count * 3u * sizeof(float)));
    arch->indices = static_cast<uint32_t*>(std::malloc((size_t)index_count * sizeof(uint32_t)));
    if (!arch->positions || !arch->indices) {
        std::free(arch->positions);
        std::free(arch->indices);
        std::free(arch);
        return nullptr;
    }
    std::memcpy(arch->positions, positions_xyz, (size_t)vertex_count * 3u * sizeof(float));
    std::memcpy(arch->indices, indices, (size_t)index_count * sizeof(uint32_t));
    arch->vertex_count = vertex_count;
    arch->index_count = index_count;
    float density = arch->desc.density_kg_m3 > 0.0f ? arch->desc.density_kg_m3 : 1000.0f;
    sage_phys_compute_mesh_mass_properties(positions_xyz, vertex_count, indices, index_count,
                                           density, &arch->mass_props);
    arch->mem_bytes = sizeof(SagePhysMeshArchetype) +
                      (size_t)vertex_count * 3u * sizeof(float) +
                      (size_t)index_count * sizeof(uint32_t);
    if (arch->desc.policy == SAGE_PHYS_COLLIDER_DYNAMIC_HULLS) {
        if (sage_phys_decompose_mesh(positions_xyz, vertex_count, indices, index_count,
                                     &arch->desc.decomp, &arch->decomp) == SAGE_OK) {
            arch->has_decomp = 1;
            for (uint32_t h = 0u; h < arch->decomp.hull_count; ++h) {
                arch->mem_bytes += (size_t)arch->decomp.hulls[h].vertex_count * 3u * sizeof(float);
            }
        }
    }
    return arch;
}

extern "C" SagePhysMeshArchetype* sage_phys_archetype_create_baked(const void* blob,
                                                                   size_t blob_size) {
    (void)blob; (void)blob_size;
    return nullptr;
}

extern "C" void sage_phys_archetype_destroy(SagePhysMeshArchetype* archetype) {
    if (!archetype) return;
    if (archetype->has_decomp) sage_phys_decomp_free(&archetype->decomp);
    std::free(archetype->positions);
    std::free(archetype->indices);
    std::free(archetype);
}

extern "C" size_t sage_phys_archetype_memory_bytes(const SagePhysMeshArchetype* archetype) {
    return archetype ? archetype->mem_bytes : 0u;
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
    if (!physics || !physics->ecs_world || !archetype) return SAGE_ERR_ARGUMENT;
    const SagePhysicsBody* body = sage_ecs_physics_body_get(physics->ecs_world, entity);
    const SageTransform* transform = sage_ecs_transform_get(physics->ecs_world, entity);
    if (!body || !transform || body->backend_handle != 0) return SAGE_ERR_ARGUMENT;

    if (archetype->desc.policy == SAGE_PHYS_COLLIDER_STATIC_EXACT ||
        (body->flags & SAGE_PHYSICS_BODY_STATIC)) {
        return sage_phys_body_add_triangle_mesh(physics, entity, archetype->positions,
                                                archetype->vertex_count, archetype->indices,
                                                archetype->index_count);
    }
    if (archetype->desc.policy == SAGE_PHYS_COLLIDER_CONVEX_HULL) {
        return sage_phys_body_add_convex_hull(physics, entity, archetype->positions,
                                              archetype->vertex_count);
    }
    if (archetype->desc.policy == SAGE_PHYS_COLLIDER_DYNAMIC_HULLS &&
        archetype->has_decomp && archetype->decomp.hull_count > 0u) {
        if (!ensure_slot_capacity(physics) || !ensure_record_capacity(physics)) return SAGE_ERR_NOMEM;
        BodyRecord* record = static_cast<BodyRecord*>(std::calloc(1, sizeof(BodyRecord)));
        if (!record) return SAGE_ERR_NOMEM;
        void* cmem = SAGE_BT_ALLOC(btCompoundShape);
        if (!cmem) { std::free(record); return SAGE_ERR_NOMEM; }
        btCompoundShape* comp = new (cmem) btCompoundShape();
        record->shape = comp;
        record->child_shapes = static_cast<btCollisionShape**>(
            std::calloc(archetype->decomp.hull_count, sizeof(btCollisionShape*)));
        for (uint32_t h = 0u; h < archetype->decomp.hull_count; ++h) {
            const SagePhysConvexHullData& hd = archetype->decomp.hulls[h];
            void* hmem = SAGE_BT_ALLOC(btConvexHullShape);
            if (!hmem) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }
            btConvexHullShape* hull = new (hmem) btConvexHullShape();
            for (uint32_t v = 0u; v < hd.vertex_count; ++v) {
                hull->addPoint(btVector3(hd.vertices_xyz[v * 3u],
                                         hd.vertices_xyz[v * 3u + 1u],
                                         hd.vertices_xyz[v * 3u + 2u]), false);
            }
            hull->recalcLocalAabb();
            record->child_shapes[record->child_shape_count++] = hull;
            comp->addChildShape(btTransform::getIdentity(), hull);
        }
        return finalize_custom_bullet_body(physics, entity, body, transform, record, false);
    }
    /* Tier C2 Bullet3 parity: dynamic btGImpactMeshShape */
    if (!ensure_slot_capacity(physics) || !ensure_record_capacity(physics)) return SAGE_ERR_NOMEM;
    BodyRecord* record = static_cast<BodyRecord*>(std::calloc(1, sizeof(BodyRecord)));
    if (!record) return SAGE_ERR_NOMEM;
    record->aux_floats = static_cast<float*>(std::malloc((size_t)archetype->vertex_count * 3u * sizeof(float)));
    record->aux_ints = static_cast<int*>(std::malloc((size_t)archetype->index_count * sizeof(int)));
    if (!record->aux_floats || !record->aux_ints) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }
    std::memcpy(record->aux_floats, archetype->positions, (size_t)archetype->vertex_count * 3u * sizeof(float));
    for (uint32_t i = 0u; i < archetype->index_count; ++i) record->aux_ints[i] = (int)archetype->indices[i];
    void* imem = SAGE_BT_ALLOC(btTriangleIndexVertexArray);
    if (imem) {
        record->mesh_iface = new (imem) btTriangleIndexVertexArray(
            (int)(archetype->index_count / 3u), record->aux_ints, 3 * (int)sizeof(int),
            (int)archetype->vertex_count, record->aux_floats, 3 * (int)sizeof(float));
    }
    void* gmem = SAGE_BT_ALLOC(btGImpactMeshShape);
    if (gmem && record->mesh_iface) {
        btGImpactMeshShape* gshape = new (gmem) btGImpactMeshShape(record->mesh_iface);
        gshape->updateBound();
        record->shape = gshape;
    }
    if (!record->shape) { destroy_record(NULL, record); return SAGE_ERR_NOMEM; }
    return finalize_custom_bullet_body(physics, entity, body, transform, record, false);
}

extern "C" SageResult sage_phys_body_add_render_mesh(SagePhysicsWorld* physics,
                                                     SageEntity entity,
                                                     const float* positions_xyz,
                                                     uint32_t vertex_count,
                                                     const uint32_t* indices,
                                                     uint32_t index_count,
                                                     const SagePhysMeshColliderDesc* desc_opt) {
    SagePhysMeshArchetype* arch = sage_phys_archetype_create_render_mesh(
        positions_xyz, vertex_count, indices, index_count, desc_opt);
    if (!arch) return SAGE_ERR_ARGUMENT;
    SageResult r = sage_phys_body_add_archetype(physics, entity, arch);
    sage_phys_archetype_destroy(arch);
    return r;
}

extern "C" int32_t sage_phys_body_is_sleeping(const SagePhysicsWorld* physics, SageEntity entity) {
    btRigidBody* rb = find_live_body(physics, entity);
    if (!rb) return 0;
    return !rb->isActive() ? 1 : 0;
}

extern "C" SageResult sage_phys_world_get_stats(const SagePhysicsWorld* physics,
                                                SagePhysWorldStats* out_stats) {
    if (!physics || !out_stats) return SAGE_ERR_ARGUMENT;
    std::memset(out_stats, 0, sizeof(*out_stats));
    out_stats->total_bodies = physics->record_count;
    for (uint32_t i = 0u; i < physics->record_count; ++i) {
        const BodyRecord* r = physics->records[i];
        if (!r || !r->rigid_body) continue;
        if (r->flags & SAGE_PHYSICS_BODY_STATIC) continue;
        out_stats->dynamic_bodies++;
        if (r->rigid_body->isActive()) out_stats->active_bodies++;
        else out_stats->sleeping_bodies++;
    }
    return SAGE_OK;
}

extern "C" uint64_t sage_phys_world_pose_hash64(const SagePhysicsWorld* physics) {
    if (!physics) return 0u;
    uint64_t h = 14695981039346656037ull;
    for (uint32_t i = 0u; i < physics->record_count; ++i) {
        const BodyRecord* r = physics->records[i];
        if (!r || !r->rigid_body) continue;
        btTransform xf = r->rigid_body->getWorldTransform();
        btVector3 p = xf.getOrigin();
        btQuaternion q = xf.getRotation();
        float vals[7] = { (float)p.x(), (float)p.y(), (float)p.z(),
                          (float)q.x(), (float)q.y(), (float)q.z(), (float)q.w() };
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(vals);
        for (size_t b = 0u; b < sizeof(vals); ++b) {
            h ^= (uint64_t)bytes[b];
            h *= 1099511628211ull;
        }
    }
    return h;
}

extern "C" SageResult sage_phys_last_error(const SagePhysicsWorld* physics) {
    return physics ? physics->last_error : SAGE_ERR_ARGUMENT;
}
