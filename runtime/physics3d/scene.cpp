#include "physics3d/scene.h"

#include <PxPhysicsAPI.h>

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

PxFilterFlags filter(PxFilterObjectAttributes, PxFilterData a, PxFilterObjectAttributes, PxFilterData b,
                     PxPairFlags& pair, const void*, PxU32) {
    if (!collide(a, b)) return PxFilterFlag::eSUPPRESS;
    pair = PxPairFlag::eCONTACT_DEFAULT;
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
    PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape*, const PxRigidActor*, PxHitFlags&) override {
        return PxQueryHitType::eBLOCK;
    }
    PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit& hit) override {
        return static_cast<const PxLocationHit&>(hit).hadInitialOverlap() ? PxQueryHitType::eNONE
                                                                         : PxQueryHitType::eBLOCK;
    }
};

bool valid_cast(PxVec3& dir, float distance, uint32_t mask) {
    // PhysX treats all-zero query data as no filter, while an empty layer mask selects nothing.
    if (!mask || !(distance > 0) || !std::isfinite(distance) || !dir.isFinite()) return false;
    dir.normalize();
    return dir.isNormalized();
}

Hit closest(const PxLocationHit& h) {
    // A sweep starting in penetration can omit the contact point.
    return {body_id(*h.actor), h.distance, h.flags & PxHitFlag::ePOSITION ? vec(h.position) : Vector3{}, vec(h.normal)};
}

struct Overlaps final : PxOverlapCallback {
    PxOverlapHit buffer[16];
    std::vector<BodyId> ids;
    Overlaps() : PxOverlapCallback(buffer, 16) {}
    PxAgain processTouches(const PxOverlapHit* hits, PxU32 count) override {
        for (PxU32 i = 0; i < count; ++i) ids.push_back(body_id(*hits[i].actor));
        return true;
    }
};

}  // namespace

struct Scene::Impl {
    std::shared_ptr<Sdk> sdk = acquire_sdk();
    Dispatcher dispatcher;
    Owned<PxScene> scene;
    std::unordered_map<BodyId, Owned<PxRigidActor>> actors;
    BodyId next = 1;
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
    w.scene.reset(w.sdk->physics->createScene(desc));
    if (!w.scene) return {};
    return result;
}

bool Scene::empty() const { return impl_->actors.empty() && impl_->controllers.empty(); }

BodyId Scene::add(const Body& body) {
    auto& w = *impl_;
    Geometry geom;
    const auto transform = px(body.pose);
    if (!w.next || body.layer >= 32 || !transform.isValid() || !geom.init(body.shape)) return no_body;
    if (body.motion == Motion::Dynamic && (!(body.mass > 0) || !std::isfinite(body.mass))) return no_body;

    auto& physics = *w.sdk->physics;
    Owned<PxRigidActor> actor;
    if (body.motion == Motion::Static) actor.reset(physics.createRigidStatic(transform));
    else actor.reset(physics.createRigidDynamic(transform));
    if (!actor) return no_body;
    Owned<PxShape> shape{physics.createShape(geom.value.any(), *w.sdk->material, true)};
    if (!shape) return no_body;
    shape->setLocalPose(geom.local);
    const uint32_t layer = 1u << body.layer;
    shape->setQueryFilterData(PxFilterData(layer, 0, 0, 0));
    shape->setSimulationFilterData(PxFilterData(layer, body.collision_mask, 0, 0));
    if (!actor->attachShape(*shape)) return no_body;
    if (auto* rb = actor->is<PxRigidDynamic>()) {
        if (body.motion == Motion::Kinematic) rb->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, true);
        else if (!PxRigidBodyExt::setMassAndUpdateInertia(*rb, body.mass)) return no_body;
    }
    const BodyId id = w.next++;
    actor->userData = reinterpret_cast<void*>(uintptr_t(id));
    w.scene->addActor(*actor);
    if (!actor->getScene()) return no_body;
    w.actors.emplace(id, std::move(actor));
    return id;
}

bool Scene::remove(BodyId id) { return impl_->actors.erase(id) != 0; }

std::optional<Pose> Scene::pose(BodyId id) const {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return {};
    const auto p = it->second->getGlobalPose();
    return Pose{vec(p.p), {p.q.x, p.q.y, p.q.z, p.q.w}};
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
    return closest(hits.block);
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
    return closest(hits.block);
}

std::vector<BodyId> Scene::overlap(const Shape& shape, Pose pose, uint32_t mask) const {
    Geometry geom;
    if (!mask || !px(pose).isValid() || !geom.init(shape)) return {};
    Overlaps hits;
    auto data = query_filter(mask);
    data.flags |= PxQueryFlag::eNO_BLOCK;
    impl_->scene->overlap(geom.value.any(), px(pose) * geom.local, hits, data);
    return std::move(hits.ids);
}

}  // namespace radical::physics3d
