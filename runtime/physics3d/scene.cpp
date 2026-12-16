#include "physics3d/scene.h"

#include <PxPhysicsAPI.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace radical::physics3d {
using namespace physx;
namespace {

static_assert(PX_PHYSICS_VERSION == 0x04010200, "Physics3D needs the pinned PhysX 4.1.2 headers");

PxVec3 px(Vector3 v) { return {v.x, v.y, v.z}; }
Vector3 vec(PxVec3 v) { return {v.x, v.y, v.z}; }
PxTransform px(Pose p) {
    const auto q = p.rotation;
    return {px(p.position), PxQuat(q.x, q.y, q.z, q.w)};
}

struct Geometry {
    PxGeometryHolder value;
    PxTransform local{PxIdentity};

    bool init(const Shape& shape) {
        if (auto* b = std::get_if<Box>(&shape)) {
            PxBoxGeometry box(px(b->half_extents));
            if (!box.isValid()) return false;
            value.storeAny(box);
        } else if (auto* s = std::get_if<Sphere>(&shape)) {
            PxSphereGeometry sphere(s->radius);
            if (!sphere.isValid()) return false;
            value.storeAny(sphere);
        } else {
            const auto c = std::get<Capsule>(shape);
            PxCapsuleGeometry capsule(c.radius, c.half_segment);
            if (!capsule.isValid()) return false;
            value.storeAny(capsule);
            // PhysX capsules run along X. Rotate the shape, keeping the body frame intact.
            local.q = PxQuat(PxHalfPi, PxVec3(0, 0, 1));
        }
        return true;
    }
};

struct Dispatcher final : PxCpuDispatcher {
    void submitTask(PxBaseTask& task) override {
        task.run();
        task.release();
    }
    uint32_t getWorkerCount() const override { return 0; }
};

bool collide(PxFilterData a, PxFilterData b) {
    return (a.word0 & b.word1) && (b.word0 & a.word1);
}

PxFilterFlags filter(PxFilterObjectAttributes attr_a, PxFilterData a, PxFilterObjectAttributes attr_b, PxFilterData b,
                     PxPairFlags& pair, const void*, PxU32) {
    if (!collide(a, b)) return PxFilterFlag::eSUPPRESS;
    pair = PxPairFlag::eCONTACT_DEFAULT;
    // Continuous bodies sweep against statics. A continuous-dynamic body also sweeps
    // against other bodies that opted into sweep-based CCD.
    if ((a.word2 && PxGetFilterObjectType(attr_b) == PxFilterObjectType::eRIGID_STATIC) ||
        (b.word2 && PxGetFilterObjectType(attr_a) == PxFilterObjectType::eRIGID_STATIC) ||
        (a.word2 && b.word2 && (a.word2 == 2 || b.word2 == 2)))
        pair |= PxPairFlag::eDETECT_CCD_CONTACT;
    return PxFilterFlag::eDEFAULT;
}

PxShape& proxy(const PxController& controller) {
    // Each capsule controller creates one kinematic actor with a single exclusive shape.
    PxShape* shape = nullptr;
    controller.getActor()->getShapes(&shape, 1);
    return *shape;
}

struct ControllerFilter final : PxQueryFilterCallback, PxControllerFilterCallback {
    PxFilterData self;
    explicit ControllerFilter(const PxController& c) : self(proxy(c).getSimulationFilterData()) {}

    PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape* shape, const PxRigidActor*,
                                   PxHitFlags&) override {
        return collide(self, shape->getSimulationFilterData()) ? PxQueryHitType::eBLOCK : PxQueryHitType::eNONE;
    }
    PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit&) override {
        return PxQueryHitType::eBLOCK;  // only pre-filtering is enabled
    }
    // PhysX tests controller pairs separately from its scene queries.
    bool filter(const PxController& a, const PxController& b) override {
        return collide(proxy(a).getSimulationFilterData(), proxy(b).getSimulationFilterData());
    }
};

Vector3 centre(const PxController& c) { return vec(toVec3(c.getPosition())); }

struct Errors final : PxErrorCallback {
    void reportError(PxErrorCode::Enum code, const char* msg, const char* file, int line) override {
        std::fprintf(stderr, "PhysX (%d) %s:%d %s\n", int(code), file, line, msg);
    }
};

struct Release {
    template<class T> void operator()(T* p) const { p->release(); }
};
template<class T> using Owned = std::unique_ptr<T, Release>;

// One foundation per process. Keep it alive until the last scene has released all its objects.
struct Sdk {
    PxDefaultAllocator allocator;
    Errors errors;
    Owned<PxFoundation> foundation{PxCreateFoundation(PX_PHYSICS_VERSION, allocator, errors)};
    Owned<PxPhysics> physics{foundation ? PxCreateBasePhysics(PX_PHYSICS_VERSION, *foundation, PxTolerancesScale())
                                        : nullptr};
    Owned<PxMaterial> material{physics ? physics->createMaterial(0.6f, 0.6f, 0) : nullptr};
};

std::shared_ptr<Sdk> acquire_sdk() {
    static std::weak_ptr<Sdk> instance;
    auto sdk = instance.lock();
    if (!sdk) {
        sdk = std::make_shared<Sdk>();
        instance = sdk;
    }
    return sdk;
}

BodyId body_id(const PxRigidActor& actor) { return BodyId(reinterpret_cast<uintptr_t>(actor.userData)); }

PxQueryFilterData query_filter(uint32_t mask, InitialOverlap initial = InitialOverlap::Include) {
    PxQueryFilterData data;
    data.data.word0 = mask;
    if (initial == InitialOverlap::Exclude) data.flags |= PxQueryFlag::ePOSTFILTER;
    return data;
}

// Reject initial overlaps before PhysX chooses the closest block. Discarding the
// result afterwards would hide any other collider farther along the cast.
struct CastFilter final : PxQueryFilterCallback {
    explicit CastFilter(PxQueryHitType::Enum accept = PxQueryHitType::eBLOCK) : accepted(accept) {}
    PxQueryHitType::Enum accepted;
    PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape*, const PxRigidActor*, PxHitFlags&) override {
        return PxQueryHitType::eBLOCK;
    }
    PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit& hit) override {
        return static_cast<const PxLocationHit&>(hit).hadInitialOverlap() ? PxQueryHitType::eNONE
                                                                         : accepted;
    }
};

bool valid_cast(PxVec3& dir, float distance, uint32_t mask) {
    // PhysX treats all-zero query data as no filter, while an empty layer mask selects nothing.
    if (!mask || !(distance > 0) || !std::isfinite(distance) || !dir.isFinite()) return false;
    dir.normalize();
    return dir.isNormalized();
}

Hit convert_hit(const PxLocationHit& h) {
    // A sweep starting in penetration can omit the contact point.
    return {body_id(*h.actor), h.distance, h.flags & PxHitFlag::ePOSITION ? vec(h.position) : Vector3{},
            vec(h.normal), uint32_t(reinterpret_cast<uintptr_t>(h.shape->userData))};
}

Hit convert_hit(const PxOverlapHit& h) {
    return {body_id(*h.actor), 0, {}, {}, uint32_t(reinterpret_cast<uintptr_t>(h.shape->userData))};
}

template<class T>
struct AllHits final : PxHitCallback<T> {
    T buffer[16];
    Scene::Visitor visit;
    void* context;
    bool stopped = false;
    AllHits(Scene::Visitor fn, void* ctx) : PxHitCallback<T>(buffer, 16), visit(fn), context(ctx) {}
    PxAgain processTouches(const T* hits, PxU32 count) override {
        // A final flush may follow an early exit during traversal.
        for (PxU32 i = 0; !stopped && i < count; ++i)
            stopped = !visit(context, convert_hit(hits[i]));
        return !stopped;
    }
};

}  // namespace

struct Scene::Impl {
    std::shared_ptr<Sdk> sdk = acquire_sdk();
    Dispatcher dispatcher;
    Owned<PxScene> scene;
    std::unordered_map<BodyId, Owned<PxRigidActor>> actors;
    BodyId next = 1;
    struct Joint {
        BodyId owner, connected;
        Owned<PxD6Joint> constraint;
    };
    std::unordered_map<JointId, Joint> joints;
    uint32_t next_joint = 1;
    // Reverse destruction order releases controllers before their manager, actors and scene.
    Owned<PxControllerManager> manager;
    std::unordered_map<ControllerId, Owned<PxController>> controllers;
    uint32_t next_controller = 1;

    PxRigidDynamic* moving(BodyId id, bool kinematic) const {
        auto it = actors.find(id);
        if (it == actors.end()) return nullptr;
        auto* rb = it->second->is<PxRigidDynamic>();
        return rb && rb->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC) == kinematic ? rb : nullptr;
    }
};

Scene::Scene() : impl_(std::make_unique<Impl>()) {}
Scene::~Scene() = default;

std::unique_ptr<Scene> Scene::create(Vector3 gravity) {
    if (!px(gravity).isFinite()) return {};
    std::unique_ptr<Scene> result(new Scene);
    auto& w = *result->impl_;
    if (!w.sdk->material) return {};
    PxSceneDesc desc(w.sdk->physics->getTolerancesScale());
    desc.cpuDispatcher = &w.dispatcher;
    desc.filterShader = filter;
    desc.gravity = px(gravity);
    desc.flags |= PxSceneFlag::eENABLE_CCD;
    w.scene.reset(w.sdk->physics->createScene(desc));
    if (!w.scene) return {};
    return result;
}

bool Scene::empty() const { return impl_->actors.empty() && impl_->controllers.empty(); }

BodyId Scene::add(const Body& body) {
    const Attachment shape{body.shape, {}, body.layer, body.collision_mask, body.collider};
    Dynamics d;
    d.kinematic = body.motion == Motion::Kinematic;
    if (body.motion == Motion::Dynamic) d.mass = body.mass;
    return add_actor(body.pose, body.motion == Motion::Static ? nullptr : &d, &shape, 1);
}

BodyId Scene::add_moving(Pose pose, const Dynamics& d, const std::vector<Attachment>& shapes) {
    return add_actor(pose, &d, shapes.data(), shapes.size());
}

BodyId Scene::add_actor(Pose pose, const Dynamics* d, const Attachment* shapes, size_t count) {
    auto& w = *impl_;
    const auto transform = px(pose);
    if (!w.next || !transform.isValid()) return no_body;
    auto valid = [](float value) { return value >= 0 && std::isfinite(value); };
    if (d && (!valid(d->mass) || d->mass == 0 || !valid(d->drag) || !valid(d->angular_drag) ||
              !valid(d->max_angular_velocity) || !valid(d->sleep_threshold))) return no_body;

    auto& physics = *w.sdk->physics;
    Owned<PxRigidActor> actor;
    if (d) actor.reset(physics.createRigidDynamic(transform));
    else actor.reset(physics.createRigidStatic(transform));
    if (!actor) return no_body;
    const bool sweep = d && !d->kinematic && (d->collision_mode == 1 || d->collision_mode == 2);
    const unsigned ccd = sweep ? d->collision_mode : 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& part = shapes[i];
        Geometry geom;
        if (part.layer >= 32 || !px(part.local).isValid() || !geom.init(part.shape)) return no_body;
        Owned<PxShape> shape{physics.createShape(geom.value.any(), *w.sdk->material, true)};
        if (!shape) return no_body;
        shape->setLocalPose(px(part.local) * geom.local);
        shape->userData = reinterpret_cast<void*>(uintptr_t(part.collider));
        const uint32_t layer = 1u << part.layer;
        shape->setQueryFilterData(PxFilterData(layer, 0, 0, 0));
        shape->setSimulationFilterData(PxFilterData(layer, part.collision_mask, ccd, 0));
        if (!actor->attachShape(*shape)) return no_body;
    }
    if (d) {
        auto* rb = actor->is<PxRigidDynamic>();
        if (!count) rb->setMass(d->mass);
        else if (!PxRigidBodyExt::setMassAndUpdateInertia(*rb, d->mass)) return no_body;
        rb->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, d->kinematic);
        rb->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_CCD, sweep);
        rb->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD, d->collision_mode == 3);
        rb->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, !d->use_gravity);
        rb->setLinearDamping(d->drag);
        rb->setAngularDamping(d->angular_drag);
        rb->setMaxAngularVelocity(d->max_angular_velocity);
        rb->setSleepThreshold(d->sleep_threshold);
        rb->setSolverIterationCounts(std::clamp(d->iterations, 1, 255), std::clamp(d->velocity_iterations, 1, 255));
        rb->setRigidDynamicLockFlags(PxRigidDynamicLockFlags((d->constraints >> 1) & 63));
    }
    const BodyId id = w.next++;
    actor->userData = reinterpret_cast<void*>(uintptr_t(id));
    w.scene->addActor(*actor);
    if (!actor->getScene()) return no_body;
    w.actors.emplace(id, std::move(actor));
    return id;
}

bool Scene::remove(BodyId id) {
    auto& w = *impl_;
    auto actor = w.actors.find(id);
    if (actor == w.actors.end()) return false;
    if (actor->second->is<PxRigidDynamic>()) {
        for (auto it = w.joints.begin(); it != w.joints.end();) {
            if (it->second.owner == id || it->second.connected == id) it = w.joints.erase(it);
            else ++it;
        }
    }
    w.actors.erase(actor);
    return true;
}

bool Scene::remove_joint(JointId id) { return impl_->joints.erase(id) != 0; }

JointId Scene::add_character_joint(BodyId owner, BodyId connected, Quaternion rest, const CharacterConstraint& c) {
    auto& w = *impl_;
    auto actor = [&](BodyId id) -> PxRigidDynamic* {
        auto it = w.actors.find(id);
        return it == w.actors.end() ? nullptr : it->second->is<PxRigidDynamic>();
    };
    auto* a = actor(owner);
    auto* b = actor(connected);
    if (!w.next_joint || !a || a == b || (connected && !b)) return no_joint;

    // X is twist. Orthogonalize swing 1 against it, including degenerate authoring axes.
    PxVec3 x = px(c.axis).getNormalized();
    if (!x.isNormalized()) x = PxVec3(1, 0, 0);
    PxVec3 z = x.cross(px(c.swing_axis)).getNormalized();
    if (!z.isNormalized())
        z = x.cross(PxAbs(x.y) < 0.9f ? PxVec3(0, 1, 0) : PxVec3(0, 0, 1)).getNormalized();
    const PxQuat basis(PxMat33(x, z.cross(x), z));
    const PxTransform local(px(c.anchor), basis);
    const PxTransform other(px(c.connected_anchor), PxQuat(rest.x, rest.y, rest.z, rest.w) * basis);
    if (!local.isValid() || !other.isValid()) return no_joint;

    // D6 measures actor 1 relative to 0. Positive owner spin hits Unity's low twist limit.
    Owned<PxD6Joint> joint(PxD6JointCreate(*w.sdk->physics, a, local, b, other));
    if (!joint) return no_joint;
    const float rad = PxPi / 180.f;
    auto tune = [rad](PxJointLimitParameters& p, LimitSpring spring, JointLimit l, JointLimit h) {
        p.stiffness = std::max(0.f, spring.spring);
        p.damping = std::max(0.f, spring.damper);
        // PhysX shares these parameters across both ends of a pair / axes of a cone.
        p.restitution = std::clamp(std::max(l.bounciness, h.bounciness), 0.f, 1.f);
        // With no authored margin use PhysX's range-dependent default. A literal zero
        // activates the hard stop only after a fast body has crossed the limit.
        const float distance = std::max(l.contact_distance, h.contact_distance);
        if (distance > 0) p.contactDistance = distance * rad;
    };
    // D6 starts with all six axes locked. A zero swing range locks only that axis.
    const float low = std::clamp(c.low.limit, -180.f, 180.f);
    const float high = std::clamp(c.high.limit, -180.f, 180.f);
    if (low < high) {
        PxJointAngularLimitPair twist(low * rad, high * rad);
        tune(twist, c.twist_spring, c.low, c.high);
        if (!twist.isValid()) return no_joint;
        joint->setTwistLimit(twist);
        joint->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLIMITED);
    }
    if (c.swing1.limit > 0 || c.swing2.limit > 0) {
        // Both cone radii must be strictly between zero and pi, even for a locked axis.
        auto radius = [rad](float degrees) { return std::clamp(degrees, 0.01f, 179.99f) * rad; };
        const float y = c.swing1.limit > 0 ? c.swing1.limit : c.swing2.limit;
        const float z = c.swing2.limit > 0 ? c.swing2.limit : c.swing1.limit;
        PxJointLimitCone swing(radius(y), radius(z));
        tune(swing, c.swing_spring, c.swing1, c.swing2);
        if (!swing.isValid()) return no_joint;
        joint->setSwingLimit(swing);
        if (c.swing1.limit > 0) joint->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLIMITED);
        if (c.swing2.limit > 0) joint->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLIMITED);
    }
    joint->setConstraintFlag(PxConstraintFlag::eCOLLISION_ENABLED, c.collision);
    joint->setConstraintFlag(PxConstraintFlag::eDISABLE_PREPROCESSING, !c.preprocessing);
    if (c.projection) {
        joint->setProjectionLinearTolerance(std::max(0.f, c.projection_distance));
        joint->setProjectionAngularTolerance(std::clamp(c.projection_angle, 0.f, 180.f) * rad);
        joint->setConstraintFlag(PxConstraintFlag::ePROJECTION, true);
    }
    joint->setInvMassScale0(std::max(0.f, c.mass_scale));
    joint->setInvInertiaScale0(std::max(0.f, c.mass_scale));
    joint->setInvMassScale1(std::max(0.f, c.connected_mass_scale));
    joint->setInvInertiaScale1(std::max(0.f, c.connected_mass_scale));
    const JointId id{w.next_joint++};
    w.joints.emplace(id, Impl::Joint{owner, connected, std::move(joint)});
    return id;
}

std::optional<Pose> Scene::pose(BodyId id) const {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return {};
    const auto p = it->second->getGlobalPose();
    return Pose{vec(p.p), {p.q.x, p.q.y, p.q.z, p.q.w}};
}

bool Scene::set_pose(BodyId id, Pose pose) {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end() || !it->second->is<PxRigidDynamic>() || !px(pose).isValid()) return false;
    it->second->setGlobalPose(px(pose));
    return true;
}

std::optional<Velocity> Scene::velocity(BodyId id) const {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return {};
    auto* rb = it->second->is<PxRigidDynamic>();
    if (!rb) return {};
    return Velocity{vec(rb->getLinearVelocity()), vec(rb->getAngularVelocity())};
}

bool Scene::set_angular_velocity(BodyId id, Vector3 velocity) {
    auto* rb = impl_->moving(id, false);
    if (!rb || !px(velocity).isFinite()) return false;
    rb->setAngularVelocity(px(velocity));
    return true;
}

bool Scene::set_velocity(BodyId id, Vector3 velocity) {
    auto* rb = impl_->moving(id, false);
    if (!rb || !px(velocity).isFinite()) return false;
    rb->setLinearVelocity(px(velocity));
    return true;
}

bool Scene::move_kinematic(BodyId id, Pose target) {
    auto* rb = impl_->moving(id, true);
    if (!rb || !px(target).isValid()) return false;
    rb->setKinematicTarget(px(target));
    return true;
}

bool Scene::set_gravity(Vector3 gravity) {
    if (!px(gravity).isFinite()) return false;
    impl_->scene->setGravity(px(gravity));
    return true;
}

bool Scene::step(float seconds) {
    if (!(seconds > 0) || !std::isfinite(seconds)) return false;
    impl_->scene->simulate(seconds);
    PxU32 error = 0;
    return impl_->scene->fetchResults(true, &error) && !error;
}

ControllerId Scene::add_controller(const CapsuleController& c) {
    auto& w = *impl_;
    if (!w.next_controller || c.layer >= 32 || !px(c.position).isFinite() ||
        !std::isfinite(c.height) || !std::isfinite(c.radius) || !std::isfinite(c.skin_width) ||
        !std::isfinite(c.step_offset) || !(c.slope_limit_degrees >= 0 && c.slope_limit_degrees <= 90))
        return no_controller;

    PxCapsuleControllerDesc desc;
    desc.material = w.sdk->material.get();
    desc.position = PxExtendedVec3(c.position.x, c.position.y, c.position.z);
    desc.radius = c.radius;
    desc.height = c.height - 2 * c.radius;  // PhysX measures between cap centres
    desc.contactOffset = c.skin_width;
    desc.stepOffset = c.step_offset;
    desc.climbingMode = PxCapsuleClimbingMode::eCONSTRAINED;
    // PhysX uses the cosine, with exactly zero disabling slope checks.
    desc.slopeLimit = c.slope_limit_degrees == 90 ? 0 : std::cos(c.slope_limit_degrees * (PxPi / 180));
    if (!desc.isValid()) return no_controller;

    if (!w.manager) w.manager.reset(PxCreateControllerManager(*w.scene));
    if (!w.manager) return no_controller;
    Owned<PxController> controller{w.manager->createController(desc)};
    if (!controller) return no_controller;
    auto& shape = proxy(*controller);
    // The smaller simulation proxy has no BodyId and trails immediate motion until step().
    shape.setFlag(PxShapeFlag::eSCENE_QUERY_SHAPE, false);
    shape.setSimulationFilterData(PxFilterData(1u << c.layer, c.collision_mask, 0, 0));
    const auto id = ControllerId(w.next_controller++);
    w.controllers.emplace(id, std::move(controller));
    return id;
}

bool Scene::remove_controller(ControllerId id) { return impl_->controllers.erase(id) != 0; }

std::optional<Vector3> Scene::controller_position(ControllerId id) const {
    auto it = impl_->controllers.find(id);
    if (it == impl_->controllers.end()) return {};
    return centre(*it->second);
}

std::optional<ControllerMove> Scene::move_controller(ControllerId id, Vector3 displacement, float seconds,
                                                     float min_distance) {
    auto it = impl_->controllers.find(id);
    if (it == impl_->controllers.end() || !px(displacement).isFinite() ||
        !(seconds > 0) || !std::isfinite(seconds) || min_distance < 0 || !std::isfinite(min_distance))
        return {};

    auto& c = *it->second;
    ControllerFilter filter(c);
    const auto hits = c.move(px(displacement), min_distance, seconds, PxControllerFilters(nullptr, &filter, &filter));
    ControllerMove result{centre(c), 0};
    if (hits & PxControllerCollisionFlag::eCOLLISION_SIDES) result.flags |= ControllerMove::Sides;
    if (hits & PxControllerCollisionFlag::eCOLLISION_UP) result.flags |= ControllerMove::Above;
    if (hits & PxControllerCollisionFlag::eCOLLISION_DOWN) result.flags |= ControllerMove::Below;
    return result;
}

std::optional<Hit> Scene::raycast(Vector3 origin, Vector3 direction, float distance, uint32_t mask,
                                  InitialOverlap initial) const {
    auto dir = px(direction);
    if (!px(origin).isFinite() || !valid_cast(dir, distance, mask)) return {};
    PxRaycastBuffer hits;
    CastFilter filter;
    if (!impl_->scene->raycast(px(origin), dir, distance, hits, PxHitFlag::eDEFAULT, query_filter(mask, initial),
                               &filter)) return {};
    return convert_hit(hits.block);
}

std::optional<Hit> Scene::sweep(const Shape& shape, Pose start, Vector3 direction, float distance, uint32_t mask,
                                InitialOverlap initial) const {
    Geometry geom;
    auto dir = px(direction);
    if (!px(start).isValid() || !valid_cast(dir, distance, mask) || !geom.init(shape)) return {};
    PxSweepBuffer hits;
    CastFilter filter;
    if (!impl_->scene->sweep(geom.value.any(), px(start) * geom.local, dir, distance, hits,
                             PxHitFlag::eDEFAULT, query_filter(mask, initial), &filter)) return {};
    return convert_hit(hits.block);
}

void Scene::raycast_all(Vector3 origin, Vector3 direction, float distance, uint32_t mask,
                        InitialOverlap initial, Visitor visit, void* context) const {
    auto dir = px(direction);
    if (!visit || !px(origin).isFinite() || !valid_cast(dir, distance, mask)) return;
    AllHits<PxRaycastHit> hits(visit, context);
    // PhysX 4.1 eNO_BLOCK also turns post-filter rejections into touches.
    // Return touches directly to keep initially overlapping shapes excluded.
    CastFilter filter(PxQueryHitType::eTOUCH);
    auto data = query_filter(mask, initial);
    impl_->scene->raycast(px(origin), dir, distance, hits, PxHitFlag::eDEFAULT, data, &filter);
}

void Scene::sweep_all(const Shape& shape, Pose start, Vector3 direction, float distance, uint32_t mask,
                      InitialOverlap initial, Visitor visit, void* context) const {
    Geometry geom;
    auto dir = px(direction);
    if (!visit || !px(start).isValid() || !valid_cast(dir, distance, mask) || !geom.init(shape)) return;
    AllHits<PxSweepHit> hits(visit, context);
    CastFilter filter(PxQueryHitType::eTOUCH);
    auto data = query_filter(mask, initial);
    impl_->scene->sweep(geom.value.any(), px(start) * geom.local, dir, distance, hits, PxHitFlag::eDEFAULT, data, &filter);
}

void Scene::overlap_all(const Shape& shape, Pose pose, uint32_t mask, Visitor visit, void* context) const {
    Geometry geom;
    if (!visit || !mask || !px(pose).isValid() || !geom.init(shape)) return;
    AllHits<PxOverlapHit> hits(visit, context);
    auto data = query_filter(mask);
    data.flags |= PxQueryFlag::eNO_BLOCK;
    impl_->scene->overlap(geom.value.any(), px(pose) * geom.local, hits, data);
}

std::vector<BodyId> Scene::overlap(const Shape& shape, Pose pose, uint32_t mask) const {
    std::vector<BodyId> ids;
    overlap_all(shape, pose, mask, [](void* ctx, const Hit& hit) {
        static_cast<std::vector<BodyId>*>(ctx)->push_back(hit.body);
        return true;
    }, &ids);
    return ids;
}

}  // namespace radical::physics3d
