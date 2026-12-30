#include "physics3d/scene.h"

#include "core/det_math.h"
#include "physics3d/worker_pool.h"

#include <PxPhysicsAPI.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace radical::physics3d {
using namespace physx;

namespace {
struct Sdk;
struct Release {
    template<class T> void operator()(T* p) const { p->release(); }
};
template<class T> using Owned = std::unique_ptr<T, Release>;
}  // namespace

struct ConvexHull {
    std::shared_ptr<Sdk> sdk;  // the mesh can outlive the scene that cooked it
    Owned<PxConvexMesh> mesh;
};

struct CookedTriangleMesh {
    std::shared_ptr<Sdk> sdk;  // the mesh can outlive the scene that cooked it
    Owned<PxTriangleMesh> mesh;
};

PxTransform exact_shape_world_pose(const PxShape& shape, const PxRigidActor& actor);

namespace {

static_assert(PX_PHYSICS_VERSION == 0x04010200, "Physics3D needs the pinned PhysX 4.1.2 headers");
#if PX_INTEL_FAMILY && !defined(PX_SIMD_DISABLED)
static_assert(supports_fast_midphase(), "supports_fast_midphase() must match PhysX BVH34 support");
#else
static_assert(!supports_fast_midphase(), "supports_fast_midphase() must match PhysX BVH34 support");
#endif

PxVec3 px(Vector3 v) { return {v.x, v.y, v.z}; }
Vector3 vec(PxVec3 v) { return {v.x, v.y, v.z}; }
PxTransform px(Pose p) {
    const auto q = p.rotation;
    return {px(p.position), PxQuat(q.x, q.y, q.z, q.w)};
}

unsigned collision_mode(const Dynamics& d) {
    // PhysX kinematics only support speculative CCD. Use the same mode in the pair filter.
    return d.kinematic && (d.collision_mode == 1 || d.collision_mode == 2) ? 3 : d.collision_mode;
}

void configure_motion(PxRigidDynamic& rb, const Dynamics& d) {
    // Swap the mode and both CCD flags together. Sweep CCD cannot coexist with
    // either kinematic motion or speculative CCD, even between two SDK calls.
    auto flags = rb.getRigidBodyFlags();
    flags.clear(PxRigidBodyFlag::eKINEMATIC);
    flags.clear(PxRigidBodyFlag::eENABLE_CCD);
    flags.clear(PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD);
    const unsigned ccd = collision_mode(d);
    if (d.kinematic) flags |= PxRigidBodyFlag::eKINEMATIC;
    if (ccd == 1 || ccd == 2) flags |= PxRigidBodyFlag::eENABLE_CCD;
    if (ccd == 3) flags |= PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD;
    rb.setRigidBodyFlags(flags);

    // PhysX restores mass properties on release. Zero the locked principal
    // moments for dynamic contacts, joints and torques. SDK angular locks
    // alone mask world-space velocity without changing inertia.
    if (!d.kinematic && (d.constraints & Dynamics::freeze_rotation))
        rb.setMassSpaceInertiaTensor(px(d.unlocked_rotation(vec(rb.getMassSpaceInertiaTensor()))));
    rb.setRigidDynamicLockFlags(PxRigidDynamicLockFlags((d.constraints >> 1) & (d.kinematic ? 63 : 7)));
    rb.setSleepThreshold(d.sleep_threshold);
    rb.setSolverIterationCounts(std::clamp(d.iterations, 1, 255), std::clamp(d.velocity_iterations, 1, 255));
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
        } else if (auto* c = std::get_if<Capsule>(&shape)) {
            PxCapsuleGeometry capsule(c->radius, c->half_segment);
            if (!capsule.isValid()) return false;
            value.storeAny(capsule);
            // PhysX capsules run along X. Rotate the shape, keeping the body frame intact.
            local.q = PxQuat(PxHalfPi, PxVec3(0, 0, 1));
        } else if (auto* mesh = std::get_if<Convex>(&shape)) {
            if (!mesh->valid()) return false;
            value.storeAny(PxConvexMeshGeometry(mesh->hull->mesh.get(), PxMeshScale(px(mesh->scale))));
        } else {
            return false;
        }
        return true;
    }
};

struct Dispatcher final : PxCpuDispatcher {
    WorkerPool pool;
    bool inline_step = false;

    static void run_task(void* ptr) {
        auto* task = static_cast<PxBaseTask*>(ptr);
        task->run();
        task->release();
    }

    uint32_t start(int requested_workers) {
        return pool.start(WorkerPool::resolve_worker_count(requested_workers));
    }

    void submitTask(PxBaseTask& task) override {
        if (inline_step) {
            task.run();
            task.release();
            return;
        }
        pool.submit(&task, &Dispatcher::run_task);
    }

    // Report total participating threads (background workers + cooperative main thread) during
    // parallel steps so a 1-worker Vita pool (Core 2 + Core 0) still partitions broadphase,
    // narrowphase, and solver work across 2 threads. Return 0 during inline steps so PhysX skips
    // multi-threaded task splitting overhead completely.
    uint32_t getWorkerCount() const override {
        if (inline_step) return 0;
        const uint32_t workers = pool.worker_count();
        return workers > 0 ? workers + 1 : 0;
    }
};

// Completion task chained onto PxScene::simulate() so the main thread can cooperatively
// drain queued tasks alongside background workers until mSceneCompletion finishes.
struct StepWaiter final : PxLightCpuTask {
    WorkerPool* pool = nullptr;

    void run() override {}
    void release() override {
        // mCont is always null; cache pool locally and never touch `this` after signal_step_done().
        WorkerPool* p = pool;
        p->signal_step_done();
    }
    const char* getName() const override { return "RadicalStepWaiter"; }
};

constexpr uint32_t kFilterHasIgnored = 1u << 10;
constexpr uint32_t kFilterTriggerListen = 1u << 11;

BodyId body_id(const PxRigidActor& actor) { return BodyId(reinterpret_cast<uintptr_t>(actor.userData)); }
uint32_t collider_id(const PxShape& shape) { return uint32_t(reinterpret_cast<uintptr_t>(shape.userData)); }

struct IgnoredPairs {
    std::unordered_set<uint64_t> pairs;
    std::unordered_map<uint32_t, uint32_t> counts;

    static uint64_t key(uint32_t a, uint32_t b) {
        return a < b ? (uint64_t(a) << 32) | b : (uint64_t(b) << 32) | a;
    }

    bool has_any(uint32_t c) const { return c != 0 && counts.find(c) != counts.end(); }

    bool is_ignored(uint32_t a, uint32_t b) const {
        return a && b && a != b && !pairs.empty() && pairs.find(key(a, b)) != pairs.end();
    }

    bool set(uint32_t a, uint32_t b, bool ignore) {
        if (!a || !b || a == b) return false;
        const uint64_t k = key(a, b);
        if (ignore) {
            if (!pairs.insert(k).second) return false;
            ++counts[a];
            ++counts[b];
            return true;
        }
        if (!pairs.erase(k)) return false;
        decrement(a);
        decrement(b);
        return true;
    }

    void decrement(uint32_t c) {
        auto it = counts.find(c);
        if (it != counts.end() && --it->second == 0) counts.erase(it);
    }

    bool clear_for(uint32_t c, std::vector<uint32_t>& partners) {
        if (!c || counts.find(c) == counts.end()) return false;
        for (auto it = pairs.begin(); it != pairs.end();) {
            const uint32_t lo = uint32_t(*it >> 32);
            const uint32_t hi = uint32_t(*it);
            if (lo == c || hi == c) {
                const uint32_t other = (lo == c) ? hi : lo;
                decrement(other);
                partners.push_back(other);
                it = pairs.erase(it);
            } else {
                ++it;
            }
        }
        counts.erase(c);
        return true;
    }
};

struct FilterCallback final : PxSimulationFilterCallback {
    const IgnoredPairs* ignored = nullptr;

    PxFilterFlags pairFound(PxU32, PxFilterObjectAttributes, PxFilterData, const PxActor*, const PxShape* s0,
                            PxFilterObjectAttributes, PxFilterData, const PxActor*, const PxShape* s1,
                            PxPairFlags&) override {
        const uint32_t a = s0 ? collider_id(*s0) : 0;
        const uint32_t b = s1 ? collider_id(*s1) : 0;
        if (a && b && ignored && ignored->is_ignored(a, b)) return PxFilterFlag::eSUPPRESS;
        return PxFilterFlag::eDEFAULT;
    }
    void pairLost(PxU32, PxFilterObjectAttributes, PxFilterData, PxFilterObjectAttributes, PxFilterData, bool) override {}
    bool statusChange(PxU32&, PxPairFlags&, PxFilterFlags&) override { return false; }
};

bool collide(PxFilterData a, PxFilterData b) {
    return (a.word0 & b.word1) && (b.word0 & a.word1);
}

bool shapes_collide(PxFilterData a, uint32_t ca, PxFilterData b, uint32_t cb, const IgnoredPairs& ignored) {
    if (!collide(a, b)) return false;
    if (((a.word2 & b.word2) & kFilterHasIgnored) && ignored.is_ignored(ca, cb)) return false;
    return true;
}

PxFilterFlags filter(PxFilterObjectAttributes attr_a, PxFilterData a, PxFilterObjectAttributes attr_b, PxFilterData b,
                     PxPairFlags& pair, const void*, PxU32) {
    if (!collide(a, b)) return PxFilterFlag::eSUPPRESS;
    pair = PxPairFlag::eCONTACT_DEFAULT;
    const unsigned ccd_a = a.word2 & 0xFFu;
    const unsigned ccd_b = b.word2 & 0xFFu;
    const unsigned listen = ((a.word2 | b.word2) >> 8) & 3u;
    // Only identified solid shapes participate in the player's collision messages.
    // Controller proxies have no body ID and take part in simulation only.
    // Always track TOUCH_FOUND and TOUCH_LOST so world.touching remains accurate if a listener is
    // attached mid-contact, but skip per-step TOUCH_PERSISTS and contact-point extraction when
    // neither side listens for them.
    if (a.word3 && b.word3) {
        pair |= PxPairFlag::eNOTIFY_TOUCH_FOUND | PxPairFlag::eNOTIFY_TOUCH_LOST;
        if (listen != 0) pair |= PxPairFlag::eNOTIFY_CONTACT_POINTS;
        if (listen & kContactListenStay) pair |= PxPairFlag::eNOTIFY_TOUCH_PERSISTS;
    }
    // Unity's ContinuousDynamic sweeps even against a discrete Rigidbody. Continuous
    // also sweeps against speculative bodies, including kinematic ones, and statics.
    auto sweeps = [](unsigned mode, unsigned other, PxFilterObjectAttributes attr) {
        return mode == 2 || (mode == 1 && (other == 3 ||
                                           PxGetFilterObjectType(attr) == PxFilterObjectType::eRIGID_STATIC));
    };
    if (sweeps(ccd_a, ccd_b, attr_b) || sweeps(ccd_b, ccd_a, attr_a))
        pair |= PxPairFlag::eDETECT_CCD_CONTACT;
    if ((a.word2 & b.word2) & kFilterHasIgnored) return PxFilterFlag::eCALLBACK;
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
    uint32_t self_collider;
    const IgnoredPairs* ignored;
    const uint32_t* extra_ignored;
    size_t extra_ignored_count;
    ControllerFilter(const PxController& c, const IgnoredPairs& ignored,
                     const uint32_t* extra_ignored = nullptr, size_t extra_ignored_count = 0)
        : self(proxy(c).getSimulationFilterData()),
          self_collider(collider_id(proxy(c))),
          ignored(&ignored),
          extra_ignored(extra_ignored),
          extra_ignored_count(extra_ignored_count) {}

    bool is_extra_ignored(uint32_t cid) const {
        if (!cid) return false;
        for (size_t i = 0; i < extra_ignored_count; ++i)
            if (extra_ignored[i] == cid) return true;
        return false;
    }

    PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape* shape, const PxRigidActor*,
                                   PxHitFlags&) override {
        if (shape->getQueryFilterData().word1) return PxQueryHitType::eNONE;
        const uint32_t other = collider_id(*shape);
        if (other && extra_ignored_count && is_extra_ignored(other)) return PxQueryHitType::eNONE;
        return shapes_collide(self, self_collider, shape->getSimulationFilterData(), other, *ignored)
                   ? PxQueryHitType::eBLOCK
                   : PxQueryHitType::eNONE;
    }
    PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit&) override {
        return PxQueryHitType::eBLOCK;  // only pre-filtering is enabled
    }
    // PhysX tests controller pairs separately from its scene queries; Unity still collides
    // a CharacterController with descendant CharacterControllers unless explicitly ignored.
    bool filter(const PxController& a, const PxController& b) override {
        const auto& sa = proxy(a);
        const auto& sb = proxy(b);
        return shapes_collide(sa.getSimulationFilterData(), collider_id(sa), sb.getSimulationFilterData(),
                              collider_id(sb), *ignored);
    }
};

Vector3 centre(const PxController& c) { return vec(toVec3(c.getPosition())); }

struct Errors final : PxErrorCallback {
    void reportError(PxErrorCode::Enum code, const char* msg, const char* file, int line) override {
        std::fprintf(stderr, "PhysX (%d) %s:%d %s\n", int(code), file, line, msg);
    }
};

// One foundation per process. Keep it alive until the last scene has released all its objects.
struct Sdk {
    PxDefaultAllocator allocator;
    Errors errors;
    Owned<PxFoundation> foundation{PxCreateFoundation(PX_PHYSICS_VERSION, allocator, errors)};
    Owned<PxPhysics> physics{foundation ? PxCreateBasePhysics(PX_PHYSICS_VERSION, *foundation, PxTolerancesScale())
                                        : nullptr};
    Owned<PxMaterial> material{physics ? physics->createMaterial(0.6f, 0.6f, 0) : nullptr};
    // One lazy cooker per midphase, released before physics and foundation.
    Owned<PxCooking> cookers[2];
    PxCooking* cooker(bool fast_midphase = false) {
        const bool use_bvh34 = fast_midphase && supports_fast_midphase();
        auto& cooking = cookers[use_bvh34];
        if (!cooking) {
            PxCookingParams params(physics->getTolerancesScale());
            // Radical never queries triangle face remap indices; omitting the table saves RAM and cooking time.
            params.suppressTriangleMeshRemapTable = true;
            if (use_bvh34) params.midphaseDesc.setToDefault(PxMeshMidPhase::eBVH34);
            cooking.reset(PxCreateCooking(PX_PHYSICS_VERSION, *foundation, params));
        }
        return cooking.get();
    }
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

// PhysX owns the streams until onContact returns. Copy values only and leave
// managed dispatch until after fetchResults and Rigidbody write-back.
struct ContactListener final : PxSimulationEventCallback {
    std::vector<ContactReport> reports;
    std::vector<PxContactPairPoint> points;

    void onContact(const PxContactPairHeader& header, const PxContactPair* pairs, PxU32 count) override {
        if (header.flags & (PxContactPairHeaderFlag::eREMOVED_ACTOR_0 | PxContactPairHeaderFlag::eREMOVED_ACTOR_1))
            return;
        const auto a = body_id(*header.actors[0]), b = body_id(*header.actors[1]);
        // onContact runs before fetchResults swaps the public body state. Unity
        // reports these step-entry velocities, excluding pending forces and
        // kinematic targets. PhysX 4.1's pre-solver stream can be zero for CCD.
        auto velocity = [](const PxRigidActor* actor) {
            const auto* body = actor->is<PxRigidDynamic>();
            return body ? body->getLinearVelocity() : PxVec3(0);
        };
        const auto relative = velocity(header.actors[1]) - velocity(header.actors[0]);
        for (PxU32 i = 0; i < count; ++i) {
            const auto& pair = pairs[i];
            if (pair.flags & (PxContactPairFlag::eREMOVED_SHAPE_0 | PxContactPairFlag::eREMOVED_SHAPE_1)) continue;
            ContactReport report{collider_id(*pair.shapes[0]), collider_id(*pair.shapes[1]), a, b,
                                 pair.events.isSet(PxPairFlag::eNOTIFY_TOUCH_LOST), vec(relative), {}, {}};
            if (!report.lost && pair.contactCount > 0) {
                points.resize(pair.contactCount);
                const auto n = pair.extractContacts(points.data(), pair.contactCount);
                report.contacts.reserve(n);
                PxVec3 impulse(0);
                for (PxU32 j = 0; j < n; ++j) {
                    const auto& p = points[j];
                    impulse += p.impulse;
                    report.contacts.push_back({vec(p.position), vec(p.normal), p.separation});
                }
                report.impulse = vec(impulse);
            }
            reports.push_back(std::move(report));
        }
    }
    void onConstraintBreak(PxConstraintInfo*, PxU32) override {}
    void onWake(PxActor**, PxU32) override {}
    void onSleep(PxActor**, PxU32) override {}
    void onTrigger(PxTriggerPair*, PxU32) override {}
    void onAdvance(const PxRigidBody* const*, const PxTransform*, PxU32) override {}
};

PxQueryFilterData query_filter(QueryMask mask, InitialOverlap initial = InitialOverlap::Include) {
    PxQueryFilterData data;
    data.data.word0 = mask.solids;
    data.data.word1 = mask.triggers;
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

bool valid_cast(PxVec3& dir, float distance, QueryMask mask) {
    // PhysX treats all-zero query data as no filter, while an empty layer mask selects nothing.
    if (!(mask.solids | mask.triggers) || !(distance > 0) || !std::isfinite(distance) || !dir.isFinite()) return false;
    dir.normalize();
    return dir.isNormalized();
}

Hit convert_hit(const PxLocationHit& h) {
    // A sweep starting in penetration can omit the contact point.
    return {body_id(*h.actor), h.distance, h.flags & PxHitFlag::ePOSITION ? vec(h.position) : Vector3{},
            vec(h.normal), collider_id(*h.shape)};
}

Hit convert_hit(const PxOverlapHit& h) {
    return {body_id(*h.actor), 0, {}, {}, collider_id(*h.shape)};
}

struct TriggerHits final : PxOverlapCallback {
    PxOverlapHit buffer[16];
    const PxShape& source;
    const IgnoredPairs& ignored;
    std::vector<TriggerPair>& pairs;

    TriggerHits(const PxShape& source, const IgnoredPairs& ignored, std::vector<TriggerPair>& pairs)
        : PxOverlapCallback(buffer, 16), source(source), ignored(ignored), pairs(pairs) {}

    PxAgain processTouches(const PxOverlapHit* hits, PxU32 count) override {
        const auto a = collider_id(source);
        const auto src_filter = source.getSimulationFilterData();
        for (PxU32 i = 0; i < count; ++i) {
            const auto& other = *hits[i].shape;
            const auto b = collider_id(other);
            if (hits[i].actor == source.getActor() ||
                !shapes_collide(src_filter, a, other.getSimulationFilterData(), b, ignored)) continue;
            pairs.emplace_back(std::min(a, b), std::max(a, b));
        }
        return true;
    }
};

struct DynTriggerPair {
    BodyId other_body = no_body;
    TriggerPair pair{};
};

struct DynTriggerHits final : PxOverlapCallback, PxQueryFilterCallback {
    PxOverlapHit buffer[16];
    const PxRigidDynamic* source;
    const PxFilterData& src_filter;
    uint32_t a;
    const IgnoredPairs& ignored;
    std::vector<DynTriggerPair>& statics;
    std::vector<DynTriggerPair>& dynamics;

    DynTriggerHits(const PxRigidDynamic* actor, const PxFilterData& filter, uint32_t collider,
                   const IgnoredPairs& ignored, std::vector<DynTriggerPair>& statics,
                   std::vector<DynTriggerPair>& dynamics)
        : PxOverlapCallback(buffer, 16), source(actor), src_filter(filter), a(collider),
          ignored(ignored), statics(statics), dynamics(dynamics) {}

    // PhysX has already checked the source mask against the target layer. Reject
    // siblings, silent pairs and reverse-mask/ignore failures before narrow phase.
    PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape* shape, const PxRigidActor* actor,
                                   PxHitFlags&) override {
        if (actor == source) return PxQueryHitType::eNONE;
        const auto filter = shape->getSimulationFilterData();
        if (!((src_filter.word2 | filter.word2) & kFilterTriggerListen) ||
            !shapes_collide(src_filter, a, filter, collider_id(*shape), ignored))
            return PxQueryHitType::eNONE;
        return PxQueryHitType::eTOUCH;
    }
    PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit&) override {
        return PxQueryHitType::eTOUCH;
    }

    PxAgain processTouches(const PxOverlapHit* hits, PxU32 count) override {
        for (PxU32 i = 0; i < count; ++i) {
            const auto b = collider_id(*hits[i].shape);
            auto& pairs = hits[i].actor->is<PxRigidStatic>() ? statics : dynamics;
            pairs.push_back({body_id(*hits[i].actor), {std::min(a, b), std::max(a, b)}});
        }
        return true;
    }
};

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

// Generation-stamped flat open-addressed set of uint32_t BodyIds.
// O(1) insert/contains/clear without freeing buckets.
struct BodyIdSet {
    struct Slot {
        uint32_t key = 0;
        uint32_t gen = 0;
    };
    std::vector<Slot> slots;
    uint32_t gen = 1;
    size_t count = 0;

    bool empty() const { return count == 0; }
    void clear() {
        count = 0;
        if (++gen == 0) {
            for (Slot& s : slots) s.gen = 0;
            gen = 1;
        }
    }
    void grow() {
        const size_t cap = slots.empty() ? 64 : slots.size() * 2;
        std::vector<Slot> next(cap);
        const size_t mask = cap - 1;
        for (const Slot& s : slots) {
            if (s.gen != gen) continue;
            size_t i = (s.key * 2654435761u) & mask;
            while (next[i].gen == gen) i = (i + 1) & mask;
            next[i] = s;
        }
        slots.swap(next);
    }
    bool contains(uint32_t key) const {
        if (count == 0) return false;
        const size_t mask = slots.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (slots[i].gen == gen) {
            if (slots[i].key == key) return true;
            i = (i + 1) & mask;
        }
        return false;
    }
    bool insert(uint32_t key) {
        if (count * 2 >= slots.size()) grow();
        const size_t mask = slots.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (slots[i].gen == gen) {
            if (slots[i].key == key) return false;
            i = (i + 1) & mask;
        }
        slots[i] = {key, gen};
        ++count;
        return true;
    }
};

// Flat open-addressed map from BodyId -> uint32_t index in dynamic_actors (or static_trigger_actors).
struct BodyIndexMap {
    struct Slot {
        uint32_t key = 0;
        uint32_t val = 0;
    };
    std::vector<Slot> slots;
    size_t count = 0;

    void grow() {
        const size_t cap = slots.empty() ? 64 : slots.size() * 2;
        std::vector<Slot> next(cap);
        const size_t mask = cap - 1;
        for (const Slot& s : slots) {
            if (s.key == 0) continue;
            size_t i = (s.key * 2654435761u) & mask;
            while (next[i].key != 0) i = (i + 1) & mask;
            next[i] = s;
        }
        slots.swap(next);
    }
    bool find(uint32_t key, uint32_t& out) const {
        if (count == 0 || key == 0) return false;
        const size_t mask = slots.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (slots[i].key != 0) {
            if (slots[i].key == key) {
                out = slots[i].val;
                return true;
            }
            i = (i + 1) & mask;
        }
        return false;
    }
    void set(uint32_t key, uint32_t val) {
        if (key == 0) return;
        if (count * 2 >= slots.size()) grow();
        const size_t mask = slots.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (slots[i].key != 0) {
            if (slots[i].key == key) {
                slots[i].val = val;
                return;
            }
            i = (i + 1) & mask;
        }
        slots[i] = {key, val};
        ++count;
    }
    void erase(uint32_t key) {
        if (count == 0 || key == 0) return;
        const size_t mask = slots.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (slots[i].key != 0) {
            if (slots[i].key == key) {
                size_t hole = i;
                size_t cur = (hole + 1) & mask;
                while (slots[cur].key != 0) {
                    const size_t home = (slots[cur].key * 2654435761u) & mask;
                    if (((cur - home) & mask) >= ((cur - hole) & mask)) {
                        slots[hole] = slots[cur];
                        hole = cur;
                    }
                    cur = (cur + 1) & mask;
                }
                slots[hole].key = 0;
                --count;
                return;
            }
            i = (i + 1) & mask;
        }
    }
};

static bool is_center_inside_geom(PxGeometryType::Enum type) {
    return type == PxGeometryType::eBOX || type == PxGeometryType::eSPHERE || type == PxGeometryType::eCAPSULE;
}

static bool is_identity_quat(const PxQuat& q) {
    return q.x == 0.f && q.y == 0.f && q.z == 0.f;
}

static PxBounds3 fast_world_bounds(const PxGeometryHolder& gh, const PxTransform& pose) {
    switch (gh.getType()) {
        case PxGeometryType::eBOX: {
            const PxVec3 h = gh.box().halfExtents;
            if (is_identity_quat(pose.q)) {
                return PxBounds3(pose.p - h, pose.p + h);
            }
            const PxMat33 rot(pose.q);
            const PxVec3 ex(
                std::abs(rot.column0.x) * h.x + std::abs(rot.column1.x) * h.y + std::abs(rot.column2.x) * h.z,
                std::abs(rot.column0.y) * h.x + std::abs(rot.column1.y) * h.y + std::abs(rot.column2.y) * h.z,
                std::abs(rot.column0.z) * h.x + std::abs(rot.column1.z) * h.y + std::abs(rot.column2.z) * h.z);
            return PxBounds3(pose.p - ex, pose.p + ex);
        }
        case PxGeometryType::eSPHERE: {
            const float r = gh.sphere().radius;
            const PxVec3 e(r, r, r);
            return PxBounds3(pose.p - e, pose.p + e);
        }
        case PxGeometryType::eCAPSULE: {
            const auto& cap = gh.capsule();
            const PxVec3 ax = pose.q.getBasisVector0() * cap.halfHeight;
            const PxVec3 e(std::abs(ax.x) + cap.radius, std::abs(ax.y) + cap.radius, std::abs(ax.z) + cap.radius);
            return PxBounds3(pose.p - e, pose.p + e);
        }
        default:
            return PxGeometryQuery::getWorldBounds(gh.any(), pose, 1.0f);
    }
}

static bool point_strictly_inside_bounds(const PxVec3& p, const PxBounds3& b) {
    return p.x > b.minimum.x && p.x < b.maximum.x &&
           p.y > b.minimum.y && p.y < b.maximum.y &&
           p.z > b.minimum.z && p.z < b.maximum.z;
}

static bool sphere_box_overlap(const PxVec3& sphere_center, float sphere_r2,
                               const PxTransform& box_pose, const PxVec3& half, bool box_is_aabb) {
    const PxVec3 lp = box_is_aabb ? (sphere_center - box_pose.p) : box_pose.transformInv(sphere_center);
    const float dx = std::max(0.f, std::abs(lp.x) - half.x);
    const float dy = std::max(0.f, std::abs(lp.y) - half.y);
    const float dz = std::max(0.f, std::abs(lp.z) - half.z);
    return dx * dx + dy * dy + dz * dz <= sphere_r2;
}

static float point_segment_dist_sq(const PxVec3& p, const PxVec3& a, const PxVec3& b) {
    const PxVec3 ab = b - a;
    const PxVec3 ap = p - a;
    const float ab2 = ab.magnitudeSquared();
    if (ab2 <= 1e-12f) return ap.magnitudeSquared();
    const float t = std::clamp(ap.dot(ab) / ab2, 0.f, 1.f);
    return (ap - ab * t).magnitudeSquared();
}

// Conservative 6-face-axis OBB-vs-OBB separating-axis reject with a small safety margin so grazing
// edge cases always fall through to PhysX::overlap for bit-identical tie-breaking.
static bool obb_face_axes_separated(const PxVec3& rel, float lx, float ly, float lz,
                                    const PxVec3& tb, const PxVec3& u0, const PxVec3& u1, const PxVec3& u2,
                                    bool trig_is_aabb, const PxQuat& dq, const PxVec3& db) {
    constexpr float kMargin = 1e-4f;
    const PxMat33 vm(dq);
    const PxVec3& v0 = vm.column0;
    const PxVec3& v1 = vm.column1;
    const PxVec3& v2 = vm.column2;
    float r00, r01, r02, r10, r11, r12, r20, r21, r22;
    if (trig_is_aabb) {
        r00 = v0.x; r01 = v1.x; r02 = v2.x;
        r10 = v0.y; r11 = v1.y; r12 = v2.y;
        r20 = v0.z; r21 = v1.z; r22 = v2.z;
    } else {
        r00 = u0.dot(v0); r01 = u0.dot(v1); r02 = u0.dot(v2);
        r10 = u1.dot(v0); r11 = u1.dot(v1); r12 = u1.dot(v2);
        r20 = u2.dot(v0); r21 = u2.dot(v1); r22 = u2.dot(v2);
    }
    const float a00 = std::abs(r00), a01 = std::abs(r01), a02 = std::abs(r02);
    if (std::abs(lx) > tb.x + db.x * a00 + db.y * a01 + db.z * a02 + kMargin) return true;
    const float a10 = std::abs(r10), a11 = std::abs(r11), a12 = std::abs(r12);
    if (std::abs(ly) > tb.y + db.x * a10 + db.y * a11 + db.z * a12 + kMargin) return true;
    const float a20 = std::abs(r20), a21 = std::abs(r21), a22 = std::abs(r22);
    if (std::abs(lz) > tb.z + db.x * a20 + db.y * a21 + db.z * a22 + kMargin) return true;
    if (std::abs(rel.dot(v0)) > db.x + tb.x * a00 + tb.y * a10 + tb.z * a20 + kMargin) return true;
    if (std::abs(rel.dot(v1)) > db.y + tb.x * a01 + tb.y * a11 + tb.z * a21 + kMargin) return true;
    if (std::abs(rel.dot(v2)) > db.z + tb.x * a02 + tb.y * a12 + tb.z * a22 + kMargin) return true;
    return false;
}

static bool fast_shape_overlap(const PxGeometryHolder& ga, const PxTransform& pa, const PxBounds3& ba,
                               bool a_aabb_box, bool a_center_inside,
                               const PxGeometryHolder& gb, const PxTransform& pb, const PxBounds3& bb,
                               bool b_aabb_box, bool b_center_inside) {
    // Callers already verified ba.intersects(bb); two axis-aligned boxes with intersecting AABBs always overlap.
    if (a_aabb_box && b_aabb_box) return true;
    if (b_aabb_box && a_center_inside && point_strictly_inside_bounds(pa.p, bb)) return true;
    if (a_aabb_box && b_center_inside && point_strictly_inside_bounds(pb.p, ba)) return true;
    const auto ta = ga.getType();
    const auto tb = gb.getType();
    if (ta == PxGeometryType::eSPHERE && tb == PxGeometryType::eSPHERE) {
        const float r = ga.sphere().radius + gb.sphere().radius;
        return (pa.p - pb.p).magnitudeSquared() <= r * r;
    }
    if (ta == PxGeometryType::eSPHERE && tb == PxGeometryType::eBOX) {
        const float r = ga.sphere().radius;
        return sphere_box_overlap(pa.p, r * r, pb, gb.box().halfExtents, b_aabb_box);
    }
    if (tb == PxGeometryType::eSPHERE && ta == PxGeometryType::eBOX) {
        const float r = gb.sphere().radius;
        return sphere_box_overlap(pb.p, r * r, pa, ga.box().halfExtents, a_aabb_box);
    }
    if (tb == PxGeometryType::eBOX && a_center_inside) {
        const PxVec3 lp = pb.transformInv(pa.p);
        const PxVec3 h = gb.box().halfExtents;
        if (std::abs(lp.x) < h.x && std::abs(lp.y) < h.y && std::abs(lp.z) < h.z) return true;
    }
    if (ta == PxGeometryType::eBOX && b_center_inside) {
        const PxVec3 lp = pa.transformInv(pb.p);
        const PxVec3 h = ga.box().halfExtents;
        if (std::abs(lp.x) < h.x && std::abs(lp.y) < h.y && std::abs(lp.z) < h.z) return true;
    }
    if (tb == PxGeometryType::eSPHERE && a_center_inside) {
        const float r = gb.sphere().radius;
        if ((pa.p - pb.p).magnitudeSquared() < r * r) return true;
    }
    if (ta == PxGeometryType::eSPHERE && b_center_inside) {
        const float r = ga.sphere().radius;
        if ((pa.p - pb.p).magnitudeSquared() < r * r) return true;
    }
    return PxGeometryQuery::overlap(ga.any(), pa, gb.any(), pb);
}

static constexpr float kStrictOverlapEps = 1e-4f;
static constexpr float kDirectSweepTieEps = 1e-5f;
static constexpr float kDirectSweepMaxDist = 256.0f;

// Returns true ONLY when box A (at pa) and geometry B (at pb) are mathematically
// guaranteed to share an interior region with scale-aware clearance from both
// boundaries. Subtracts world translations before rotating to avoid catastrophic
// float cancellation at large world coordinates; grazing/uncertain cases return
// false so PxGeometryQuery::sweep decides with exact PhysX parity.
static bool strict_initial_overlap(const PxBoxGeometry& box_a, const PxTransform& pa, bool a_aabb_box,
                                   const PxGeometryHolder& gb, const PxTransform& pb,
                                   bool b_aabb_box, bool b_center_inside) {
    const PxVec3 ah = box_a.halfExtents;
    const PxVec3 rel = pb.p - pa.p;
    const float coord_scale = std::max({1.0f, std::abs(pa.p.x), std::abs(pa.p.y), std::abs(pa.p.z),
                                        std::abs(pb.p.x), std::abs(pb.p.y), std::abs(pb.p.z)});
    const float rel_scale = std::max({std::abs(rel.x), std::abs(rel.y), std::abs(rel.z)});
    const float eps = std::max(kStrictOverlapEps, coord_scale * 1e-5f + rel_scale * 1e-4f);

    const auto tb = gb.getType();
    if (a_aabb_box && b_aabb_box) {
        const PxVec3 sum_h = ah + gb.box().halfExtents;
        return std::abs(rel.x) < sum_h.x - eps &&
               std::abs(rel.y) < sum_h.y - eps &&
               std::abs(rel.z) < sum_h.z - eps;
    }

    const PxVec3 lp = a_aabb_box ? rel : pa.q.rotateInv(rel);
    if (b_center_inside &&
        std::abs(lp.x) < ah.x - eps &&
        std::abs(lp.y) < ah.y - eps &&
        std::abs(lp.z) < ah.z - eps) {
        return true;
    }
    if (tb == PxGeometryType::eBOX) {
        const PxVec3 bh = gb.box().halfExtents;
        const PxMat33 rot(a_aabb_box ? pb.q : (pa.q.getConjugate() * pb.q));
        const PxVec3 e0 = rot.column0 * bh.x;
        const PxVec3 e1 = rot.column1 * bh.y;
        const PxVec3 e2 = rot.column2 * bh.z;
        const float box_eps = std::max(eps, (bh.x + bh.y + bh.z) * 1e-4f);
        PxVec3 v = lp;
        v += (e0.dot(v) > 0.f ? -e0 : e0);
        v += (e1.dot(v) > 0.f ? -e1 : e1);
        v += (e2.dot(v) > 0.f ? -e2 : e2);
        if (std::abs(v.x) < ah.x - box_eps &&
            std::abs(v.y) < ah.y - box_eps &&
            std::abs(v.z) < ah.z - box_eps) {
            return true;
        }
        // Check closest point of shrunk box A to B's center against B's interior.
        const PxVec3 sh_a(ah.x - box_eps, ah.y - box_eps, ah.z - box_eps);
        if (sh_a.x > 0.f && sh_a.y > 0.f && sh_a.z > 0.f) {
            const PxVec3 c(std::clamp(lp.x, -sh_a.x, sh_a.x),
                           std::clamp(lp.y, -sh_a.y, sh_a.y),
                           std::clamp(lp.z, -sh_a.z, sh_a.z));
            const PxVec3 d = c - lp;
            if (std::abs(d.dot(rot.column0)) < bh.x - box_eps &&
                std::abs(d.dot(rot.column1)) < bh.y - box_eps &&
                std::abs(d.dot(rot.column2)) < bh.z - box_eps) {
                return true;
            }
        }
        // Check A's center strictly inside B (subtract world translation before rotating).
        const PxVec3 lp_a = b_aabb_box ? -rel : pb.q.rotateInv(-rel);
        if (std::abs(lp_a.x) < bh.x - box_eps &&
            std::abs(lp_a.y) < bh.y - box_eps &&
            std::abs(lp_a.z) < bh.z - box_eps) {
            return true;
        }
    } else if (tb == PxGeometryType::eSPHERE) {
        const float r = gb.sphere().radius - eps;
        if (r > 0.f) {
            const float dx = std::max(0.f, std::abs(lp.x) - ah.x);
            const float dy = std::max(0.f, std::abs(lp.y) - ah.y);
            const float dz = std::max(0.f, std::abs(lp.z) - ah.z);
            if (dx * dx + dy * dy + dz * dz < r * r) return true;
        }
    } else if (tb == PxGeometryType::eCAPSULE) {
        const auto& cap = gb.capsule();
        const float cap_eps = std::max(eps, (cap.halfHeight + cap.radius) * 1e-4f);
        const float r = cap.radius - cap_eps;
        if (r > 0.f) {
            const PxQuat rq = a_aabb_box ? pb.q : (pa.q.getConjugate() * pb.q);
            const PxVec3 ax = rq.getBasisVector0() * cap.halfHeight;
            const PxVec3 end = lp + (ax.dot(lp) > 0.f ? -ax : ax);
            const float dx = std::max(0.f, std::abs(end.x) - ah.x);
            const float dy = std::max(0.f, std::abs(end.y) - ah.y);
            const float dz = std::max(0.f, std::abs(end.z) - ah.z);
            if (dx * dx + dy * dy + dz * dz < r * r) return true;
        }
    } else if (tb == PxGeometryType::eCONVEXMESH) {
        const auto& cm = gb.convexMesh();
        if (cm.convexMesh) {
            const PxU32 nv = cm.convexMesh->getNbVertices();
            const PxVec3* verts = cm.convexMesh->getVertices();
            if (nv > 0 && verts) {
                const PxU32 check_n = std::min(nv, PxU32(32));
                for (PxU32 i = 0; i < check_n; ++i) {
                    const PxVec3 v_local = pb.q.rotate(cm.scale.transform(verts[i]));
                    const PxVec3 v_rel = rel + v_local;
                    const PxVec3 lv = a_aabb_box ? v_rel : pa.q.rotateInv(v_rel);
                    const float v_eps = std::max(eps, v_rel.magnitude() * 1e-4f);
                    if (std::abs(lv.x) < ah.x - v_eps &&
                        std::abs(lv.y) < ah.y - v_eps &&
                        std::abs(lv.z) < ah.z - v_eps) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

// Exact slab ray-vs-centered-AABB clip matching PhysX GuIntersectionRayBox.cpp:371-423 and
// NpSceneQueries.cpp:231-232 (RAYAABB_EPSILON = 1e-5f, dEpsilon = 1e-9f).
static bool clip_sweep_to_combined_bounds(const PxVec3& comb_ext, const PxVec3& origin, const PxVec3& dir,
                                          float max_dist, float& out_tnear, float& out_tfar) {
    static constexpr float kDirEps = 1e-9f;
    static constexpr float kRayAabbEps = 1e-5f;
    auto axis_slab = [](float ext, float o, float d, float& tmin, float& tmax) {
        const float s = (d < 0.0f) ? -1.0f : 1.0f;
        const float inv = 1.0f / (std::max(std::abs(d), kDirEps) * s);
        const float t0 = (-ext - kRayAabbEps - o) * inv;
        const float t1 = (ext + kRayAabbEps - o) * inv;
        tmin = std::min(t0, t1);
        tmax = std::max(t0, t1);
    };
    float tx_min, tx_max, ty_min, ty_max, tz_min, tz_max;
    axis_slab(comb_ext.x, origin.x, dir.x, tx_min, tx_max);
    axis_slab(comb_ext.y, origin.y, dir.y, ty_min, ty_max);
    axis_slab(comb_ext.z, origin.z, dir.z, tz_min, tz_max);
    const float max_of_nears = std::max(std::max(tx_min, ty_min), tz_min);
    const float min_of_fars = std::min(std::min(tx_max, ty_max), tz_max);
    out_tnear = std::max(max_of_nears, 0.0f);
    out_tfar = std::min(min_of_fars, max_dist);
    return out_tnear <= out_tfar;
}

static PxCombineMode::Enum combine(Combine mode) {
    switch (mode) {
        case Combine::Minimum: return PxCombineMode::eMIN;
        case Combine::Multiply: return PxCombineMode::eMULTIPLY;
        case Combine::Maximum: return PxCombineMode::eMAX;
        default: return PxCombineMode::eAVERAGE;
    }
}

struct ShapeMassTerm {
    PxMat33 mI{PxZero};
    PxVec3 mG{0.f, 0.f, 0.f};
    PxReal mMass = 0.f;
    PxVec3 local_diag_I{0.f, 0.f, 0.f};  // cached shape-local diagonal inertia (zero local CoM)
    bool sim = false;
    bool has_local_diag = false;
};

struct Scene::Impl {
    std::shared_ptr<Sdk> sdk = acquire_sdk();
    float contact_offset = kDefaultContactOffset;
    SolverType solver_type = SolverType::PGS;
    Dispatcher dispatcher;
    IgnoredPairs ignored;
    FilterCallback filter_callback;
    ContactListener contacts;
    Owned<PxScene> scene;
    struct ColliderShapes {
        PxShape* first = nullptr;
        PxShape* second = nullptr;
    };
    std::unordered_map<uint32_t, ColliderShapes> collider_shapes;
    std::map<Surface, Owned<PxMaterial>> materials;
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
    struct ControllerEntry {
        Owned<PxController> controller;
        // Cached static-trigger overlap state for stationary CharacterControllers:
        mutable PxVec3 last_cp{0.f, 0.f, 0.f};
        mutable float last_cr = 0.f;
        mutable float last_chh = 0.f;
        mutable PxBounds3 last_bounds = PxBounds3::empty();
        mutable PxFilterData last_filter{0, 0, 0, 0};
        mutable uint32_t last_collider = 0;
        mutable uint64_t last_st_change_epoch = 0;
        mutable uint64_t last_st_bulk_epoch = 0;
        mutable bool st_cache_valid = false;
        mutable std::vector<DynTriggerPair> st_trig_pairs;
        // Last non-zero extra-ignored collider list passed to move_controller(); changing it
        // invalidates PhysX's internal static-geometry cache so reparented static colliders
        // take effect immediately even when their world pose did not change.
        std::vector<uint32_t> last_extra_ignored;
    };
    std::unordered_map<ControllerId, ControllerEntry> controllers;
    uint32_t next_controller = 1;
    // PhysX's eDYNAMIC_AABB_TREE places actors added after the first query commit into a flat
    // bucket pruner until 100 simulation steps finish an incremental rebuild. Keep the mid-query
    // threshold high enough that combat spawns / shatter bursts avoid synchronous full-tree rebuilds
    // inside mid-frame RaycastAll / CharacterController.Move, while still rebuilding bulk level
    // spawns immediately and flushing smaller accumulations cleanly at step() boundaries.
    static constexpr uint32_t kQueryStaticRebuildThreshold = 32;
    static constexpr uint32_t kQueryDynamicRebuildThreshold = 48;
    static constexpr uint32_t kStepStaticRebuildThreshold = 16;
    static constexpr uint32_t kStepDynamicRebuildThreshold = 16;
    // Below this many awake non-kinematic dynamic bodies, running PhysX tasks inline on the main
    // thread avoids mutex + kernel condvar wakeups for light or mostly-sleeping steps while keeping
    // full worker parallelism for active multi-body / ragdoll / combat scenes.
    static constexpr uint32_t kParallelDynamicThreshold = 12;
    StepWaiter async_waiter;
    bool async_step_in_flight = false;
    bool finish_step_results() {
        PxU32 error = 0;
        const bool ok = scene->fetchResults(true, &error) && !error;
        if (ok) {
            PxU32 nb_active = 0;
            if (PxActor** active = scene->getActiveActors(nb_active)) {
                step_active_ids.reserve(nb_active);
                for (PxU32 i = 0; i < nb_active; ++i) {
                    if (auto* dy = active[i]->is<PxRigidDynamic>()) {
                        const BodyId id = body_id(*dy);
                        step_active_ids.push_back(id);
                        mark_dynamic_moved(id);
                        uint32_t didx = 0;
                        if (dyn_index_map.find(id, didx) && didx < dynamic_actors.size()) {
                            dynamic_actors[didx].last_sim_pose = dy->getGlobalPose();
                            dynamic_actors[didx].sim_pose_dirty = false;
                        }
                    }
                }
            }
            for (BodyId id : sim_pose_dirty_ids) {
                uint32_t didx = 0;
                if (dyn_index_map.find(id, didx) && didx < dynamic_actors.size() &&
                    dynamic_actors[didx].sim_pose_dirty) {
                    dynamic_actors[didx].last_sim_pose = dynamic_actors[didx].actor->getGlobalPose();
                    dynamic_actors[didx].sim_pose_dirty = false;
                }
            }
            sim_pose_dirty_ids.clear();
            // Rebuild pruners cleanly at step boundaries once moderate spawns have accumulated so
            // mid-frame queries don't pay synchronous tree rebuild stalls while keeping trees balanced.
            const bool rebuild_static = unindexed_static_adds >= kStepStaticRebuildThreshold;
            const bool rebuild_dynamic = unindexed_dynamic_adds >= kStepDynamicRebuildThreshold;
            if (rebuild_static || rebuild_dynamic) {
                scene->forceDynamicTreeRebuild(rebuild_static, rebuild_dynamic);
                ++pruner_rebuild_count;
                if (rebuild_static) unindexed_static_adds = 0;
                if (rebuild_dynamic) unindexed_dynamic_adds = 0;
            }
        }
        const bool had_kin_target = kinematic_target_pending;
        kinematic_target_pending = false;
        kinematic_velocity_pending_clear = had_kin_target;
        removal_pending_step = false;
        return ok;
    }
    mutable uint32_t unindexed_static_adds = 0;
    mutable uint32_t unindexed_dynamic_adds = 0;
    mutable bool query_committed = false;
    mutable uint64_t pruner_rebuild_count = 0;
    uint64_t dynamic_pose_writes = 0;
    mutable uint64_t moved_dynamic_marks = 0;
    uint64_t triangle_mesh_cook_count = 0;
    uint64_t inline_step_count = 0;
    uint64_t parallel_step_count = 0;
    mutable uint64_t controller_static_trigger_tests = 0;
    mutable uint64_t dynamic_trigger_full_evals = 0;
    mutable uint64_t direct_dynamic_sweeps = 0;
    uint64_t mass_solve_count = 0;
    uint64_t shape_pose_update_count = 0;
    bool batch_compound_mass = []() {
        if (const char* env = std::getenv("RADICAL_BATCH_COMPOUND_MASS")) {
            return env[0] != '\0' && !(env[0] == '0' && env[1] == '\0');
        }
        return false;
    }();
    std::vector<BodyId> step_active_ids;

    // Per-layer active query shape counts and bitmasks, split by static vs dynamic pruner.
    // Lets scene queries skip pruners (or the entire PhysX call) when no matching layer exists.
    uint32_t static_solid_counts[32]{};
    uint32_t static_trigger_counts[32]{};
    uint32_t dynamic_solid_counts[32]{};
    uint32_t dynamic_trigger_counts[32]{};
    uint32_t static_listen_counts[32]{};
    uint32_t dynamic_listen_counts[32]{};
    uint32_t static_solid_mask = 0;
    uint32_t static_trigger_mask = 0;
    uint32_t dynamic_solid_mask = 0;
    uint32_t dynamic_trigger_mask = 0;
    uint32_t static_listen_mask = 0;
    uint32_t dynamic_listen_mask = 0;
    // Actors currently owning at least one active trigger query shape (maintained by track_actor_query_layers).
    struct CachedDynShape {
        PxGeometryHolder geom;
        PxTransform world_pose{PxIdentity};
        PxBounds3 bounds;
        PxFilterData sim_filter;
        uint32_t collider = 0;
        bool is_aabb_box = false;
        bool center_inside = false;
        bool trigger_listen = true;
    };
    struct CachedShapeMeta {
        const PxShape* shape = nullptr;
        PxGeometryHolder geom;
        PxTransform local_pose{PxIdentity};
        PxBounds3 local_bounds = PxBounds3::empty();
        PxVec3 local_sphere_center{0.f, 0.f, 0.f};
        float local_sphere_radius = 0.f;
        PxFilterData sim_filter;
        uint32_t query_solid = 0;
        uint32_t query_trigger = 0;
        uint32_t collider = 0;
        bool is_solid = false;
        bool is_tri = false;
        bool center_inside = false;
        bool local_pose_ident = false;
        bool local_rot_ident = false;
        bool local_center_zero = false;
        bool trigger_listen = true;
    };
    struct DynamicActorCache {
        const PxRigidDynamic* actor = nullptr;
        BodyId id = no_body;
        uint64_t shape_epoch = 1;
        uint64_t struct_epoch = 1;
        uint64_t meta_shape_epoch = 0;
        uint64_t meta_struct_epoch = 0;
        bool meta_geom_dirty = false;
        uint32_t solid_layer_union = 0;
        uint32_t solid_mask_union = 0;
        uint32_t all_layer_union = 0;
        uint32_t all_mask_union = 0;
        uint32_t query_solid_union = 0;
        uint32_t query_trigger_union = 0;
        bool has_query_only_shapes = false;
        bool solid_any_trigger_listen = false;
        bool all_any_trigger_listen = false;
        PxVec3 solid_sphere_center{0.f, 0.f, 0.f};
        float solid_sphere_radius = -1.f;
        bool solid_center_zero = false;
        PxVec3 all_sphere_center{0.f, 0.f, 0.f};
        float all_sphere_radius = -1.f;
        bool all_center_zero = false;
        std::vector<CachedShapeMeta> shape_meta;
        uint32_t step_pose_id = 0;
        PxTransform step_pose{PxIdentity};
        PxVec3 step_all_center{0.f, 0.f, 0.f};
        PxTransform last_st_pose{PxIdentity};
        PxVec3 last_st_acenter{0.f, 0.f, 0.f};
        uint64_t last_st_shape_epoch = 0;
        uint64_t last_st_trig_change_epoch = 0;
        uint64_t last_st_trig_bulk_epoch = 0;
        bool st_cache_valid = false;
        std::vector<DynTriggerPair> st_trig_pairs;
        uint32_t st_pair_slot = ~0u;
        // Incremental dynamic-vs-dynamic trigger change tracking:
        PxTransform last_dyn_pose{PxIdentity};
        uint64_t last_dyn_shape_epoch = 0;
        bool dyn_pose_valid = false;
        // Actor world pose as of the last simulation step (or creation / solid local-pose sync),
        // used to compute accurate pre-sync world bounds when parent and child move together.
        PxTransform last_sim_pose{PxIdentity};
        bool sim_pose_dirty = false;
        mutable bool mass_properties_stale = false;
        std::vector<ShapeMassTerm> cached_mass_terms;
        bool mass_terms_valid = false;
    };
    struct DynamicTriggerShape : CachedDynShape {
        PxTransform local_pose;
    };
    struct DynamicTriggerCache {
        const PxRigidDynamic* actor = nullptr;
        BodyId id = no_body;
        bool shapes_dirty = true;
        PxTransform last_pose{PxIdentity};
        uint64_t last_static_epoch = 0;
        uint64_t last_static_bulk_epoch = 0;
        std::vector<DynTriggerPair> static_pairs;
        PxBounds3 bounds = PxBounds3::empty();
        uint32_t layer_union = 0;
        uint32_t mask_union = 0;
        bool any_trigger_listen = false;
        std::vector<DynamicTriggerShape> trigger_shapes;
        std::vector<DynTriggerPair> dyn_pairs;
    };
    struct StaticTriggerShape {
        const PxRigidStatic* actor = nullptr;
        const PxShape* shape = nullptr;
        PxGeometryHolder geom;
        PxTransform world_pose{PxIdentity};
        PxBounds3 bounds;
        PxFilterData sim_filter;
        uint32_t collider = 0;
        PxVec3 box_half{0.f, 0.f, 0.f};
        PxVec3 rot_c0{1.f, 0.f, 0.f};
        PxVec3 rot_c1{0.f, 1.f, 0.f};
        PxVec3 rot_c2{0.f, 0.f, 1.f};
        PxVec3 cap_p0{0.f, 0.f, 0.f};
        PxVec3 cap_p1{0.f, 0.f, 0.f};
        float sphere_r = 0.f;
        float sphere_r2 = 0.f;
        bool is_box = false;
        bool is_aabb_box = false;
        bool is_sphere = false;
        bool is_capsule = false;
        bool center_inside = false;
        bool trigger_listen = true;
    };
    struct StaticTriggerCache {
        PxBounds3 bounds = PxBounds3::empty();
        uint32_t layer_union = 0;
        uint32_t mask_union = 0;
        bool any_trigger_listen = false;
        bool dirty = true;
        BodyId id = no_body;
        const PxRigidStatic* actor = nullptr;
        std::vector<StaticTriggerShape> shapes;
    };
    struct DirtyDynEntry {
        const PxRigidDynamic* actor = nullptr;
        BodyId id = no_body;
        PxBounds3 bounds = PxBounds3::empty();
        uint32_t layer_union = 0;
        uint32_t mask_union = 0;
        uint32_t first_shape = 0;
        uint32_t shape_count = 0;
        bool any_trigger_listen = false;
    };
    struct DirtyStaticEntry {
        BodyId id = no_body;
        PxBounds3 bounds = PxBounds3::empty();
        uint32_t layer_union = 0;
        uint32_t mask_union = 0;
        uint32_t first_shape = 0;
        uint32_t shape_count = 0;
        bool any_trigger_listen = false;
    };
    struct DynTrigEval {
        bool need_full_static = false;
        bool need_inc_static = false;
        bool need_full_dyn = false;
    };
    struct StatDynTrigHot {
        const PxRigidDynamic* actor = nullptr;
        PxBounds3 bounds;
        uint32_t layer_union = 0;
        uint32_t mask_union = 0;
        bool any_trigger_listen = false;
    };
    mutable std::vector<StaticTriggerCache> static_trigger_actors;
    mutable std::vector<uint32_t> static_trigger_listen_indices;
    // Creation order need not be spatial. Group nearby triggers without moving
    // actor records (their indices are also used by the incremental update).
    static constexpr size_t kTriggerBlock = 8;
    mutable std::vector<uint32_t> trigger_order;
    mutable size_t trigger_additions = 0;
    mutable std::vector<PxBounds3> trigger_blocks, listening_blocks;

    void partition_triggers(uint32_t* first, size_t count) const {
        if (count <= kTriggerBlock) return;
        PxBounds3 centers = PxBounds3::empty();
        for (size_t i = 0; i < count; ++i)
            centers.include(static_trigger_actors[first[i]].bounds.getCenter());
        const auto span = centers.getDimensions();
        unsigned axis = span.y > span.x ? 1 : 0;
        if (span.z > span[axis]) axis = 2;
        // Keep each split on a block boundary, including the final partial block.
        const size_t mid = ((count / kTriggerBlock + 1) / 2) * kTriggerBlock;
        std::nth_element(first, first + mid, first + count, [&](uint32_t a, uint32_t b) {
            return static_trigger_actors[a].bounds.getCenter(axis) < static_trigger_actors[b].bounds.getCenter(axis);
        });
        partition_triggers(first, mid);
        partition_triggers(first + mid, count - mid);
    }

    template<class Test>
    void visit_static_triggers(const PxBounds3& bounds, bool all, Test test) const {
        const auto& blocks = all ? trigger_blocks : listening_blocks;
        const auto& indices = all ? trigger_order : static_trigger_listen_indices;
        const size_t count = indices.size();
        for (size_t base = 0; base < count; base += kTriggerBlock) {
            if (!blocks.empty() && !blocks[base / kTriggerBlock].intersects(bounds)) continue;
            const size_t end = std::min(base + kTriggerBlock, count);
            for (size_t i = base; i < end; ++i)
                test(static_trigger_actors[indices[i]]);
        }
    }

    BodyIndexMap static_trigger_index;
    mutable std::vector<BodyId> removed_static_trigger_bodies;
    mutable std::vector<uint32_t> trig_dirty_st_indices;
    mutable BodyIdSet trig_dirty_or_removed_st_trig_set;
    mutable uint32_t static_trigger_layer_union = 0;
    mutable uint32_t static_trigger_mask_union = 0;
    mutable uint32_t static_trigger_listen_layer_union = 0;
    mutable uint32_t static_trigger_listen_mask_union = 0;
    mutable bool static_trigger_any_listen = false;
    mutable PxBounds3 static_trigger_union_bounds = PxBounds3::empty();
    mutable PxBounds3 static_trigger_listen_union_bounds = PxBounds3::empty();
    mutable size_t static_trigger_total_shapes = 0;
    mutable std::vector<StatDynTrigHot> trig_stat_dyn_hot;
    mutable std::vector<DynamicTriggerCache> dynamic_trigger_actors;
    mutable std::vector<DynamicActorCache> dynamic_actors;
    BodyIndexMap dyn_index_map;
    std::vector<BodyId> sim_pose_dirty_ids;
    mutable bool st_need_full_dyn_scan = true;
    mutable bool dt_need_full_dyn_scan = true;
    mutable bool dt_skipped_track = false;
    // Dense subset of dynamic_actors with cached static trigger pairs.
    mutable std::vector<uint32_t> st_paired_actors;
    mutable uint64_t last_st_bulk_seen = 0;
    mutable std::vector<uint32_t> moved_dynamic_stamp;
    mutable uint32_t moved_stamp = 1;
    mutable std::vector<BodyId> moved_dynamic_ids;
    mutable std::vector<BodyId> removed_dynamic_bodies;
    mutable BodyIdSet dirty_static_set;
    mutable std::vector<BodyId> dirty_static_bodies;
    mutable BodyIdSet removed_static_set;
    mutable std::vector<BodyId> removed_static_bodies;
    // Persistent flat scratch buffers for trigger_pairs() (zero steady-state per-step heap allocations).
    mutable std::vector<PxShape*> trig_heap_shapes;
    mutable std::vector<DirtyDynEntry> trig_dirty_dyn;
    mutable std::vector<CachedDynShape> trig_dirty_shapes;
    mutable std::vector<BodyId> trig_dirty_or_removed_ids;
    mutable BodyIdSet trig_dirty_or_removed_set;
    mutable std::vector<DirtyStaticEntry> trig_dirty_static;
    mutable std::vector<CachedDynShape> trig_dirty_static_shapes;
    mutable BodyIdSet trig_dirty_or_removed_static_set;
    mutable std::vector<DynTrigEval> trig_dyn_eval;
    mutable std::vector<uint32_t> trig_st_work;
    mutable std::vector<uint32_t> trig_meta_work;
    mutable std::vector<uint32_t> trig_dt_work;
    mutable std::vector<uint64_t> trig_pair_keys;
    mutable uint32_t trig_step_id = 0;
    Scene::ParallelDispatch parallel_dispatch = nullptr;
    uint32_t parallel_workers = 0;
    bool force_parallel_triggers_for_test = false;
    mutable uint64_t parallel_trigger_dispatches = 0;
    mutable uint64_t sq_flushes_before_parallel = 0;
    static void ensure_dyn_meta(DynamicActorCache& da);
    bool try_direct_dynamic_sweep(const PxGeometry& geometry, const PxTransform& transform, const PxVec3& dir,
                                  float distance, QueryMask mask, InitialOverlap initial, PxHitFlags hit_flags,
                                  std::optional<Hit>& out_hit) const;
    mutable std::vector<TriggerPair> sampled_pairs;
    mutable bool pairs_current = false;
    mutable uint64_t sampled_static_trigger_epoch = 0;

    // Independent exact single-hit caches, including misses. Never retain PhysX pointers.
    struct CastCache {
        PxTransform pose{PxIdentity};
        PxVec3 half{0}, direction{0};
        float distance = 0;
        QueryMask mask;
        InitialOverlap initial{};
        bool hit_backfaces = false;
        std::optional<Hit> result;
        bool valid = false;

        bool matches(const PxTransform& start, PxVec3 extents, PxVec3 dir, float length,
                     QueryMask layers, InitialOverlap overlap, bool backfaces) const {
            return valid && same_px_transform(pose, start) && half == extents && direction == dir &&
                   distance == length && mask.solids == layers.solids && mask.triggers == layers.triggers &&
                   initial == overlap && hit_backfaces == backfaces;
        }
    };
    mutable CastCache box_sweep, ray;

    void invalidate_casts() const {
        box_sweep.valid = false;
        ray.valid = false;
    }

    void invalidate_spatial_queries() const {
        pairs_current = false;
        invalidate_casts();
    }

    uint64_t static_actor_epoch = 1;
    uint64_t static_bulk_epoch = 1;
    uint64_t static_trigger_change_epoch = 1;
    uint64_t static_trigger_bulk_epoch = 1;
    uint64_t removal_epoch = 1;
    uint32_t non_kinematic_dynamic_count = 0;
    // Both the dispatcher and sleeping contact search need only simulated dynamics.
    // Rebuild after membership/order changes so wakeups retain dynamic_actors order.
    bool dynamics_dirty = true;
    std::vector<PxRigidDynamic*> dynamics;
    const std::vector<PxRigidDynamic*>& simulated_dynamics() {
        if (dynamics_dirty) {
            dynamics.clear();
            dynamics.reserve(non_kinematic_dynamic_count);
            for (const auto& da : dynamic_actors) {
                if (!da.actor->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC))
                    dynamics.push_back(const_cast<PxRigidDynamic*>(da.actor));
            }
            dynamics_dirty = false;
        }
        return dynamics;
    }

    bool kinematic_target_pending = false;
    bool kinematic_velocity_pending_clear = false;
    bool removal_pending_step = false;

    void clear_static_trigger_summary() const {
        static_trigger_layer_union = 0;
        static_trigger_mask_union = 0;
        static_trigger_listen_layer_union = 0;
        static_trigger_listen_mask_union = 0;
        static_trigger_any_listen = false;
        static_trigger_union_bounds = PxBounds3::empty();
        static_trigger_listen_union_bounds = PxBounds3::empty();
        static_trigger_listen_indices.clear();
        trigger_blocks.clear();
        listening_blocks.clear();
        static_trigger_total_shapes = 0;
    }

    static bool sphere_intersects_bounds(const PxVec3& c, float r, const PxBounds3& b) {
        return c.x + r >= b.minimum.x && c.x - r <= b.maximum.x &&
               c.y + r >= b.minimum.y && c.y - r <= b.maximum.y &&
               c.z + r >= b.minimum.z && c.z - r <= b.maximum.z;
    }

    void mark_dynamic_moved(BodyId id) const {
        invalidate_spatial_queries();
        if (!id || (static_trigger_actors.empty() && dynamic_trigger_actors.empty())) return;
        if (id >= moved_dynamic_stamp.size()) moved_dynamic_stamp.resize(size_t(id) + 128, 0);
        if (moved_dynamic_stamp[id] != moved_stamp) {
            moved_dynamic_stamp[id] = moved_stamp;
            moved_dynamic_ids.push_back(id);
            ++moved_dynamic_marks;
        }
    }
    bool is_dynamic_moved(BodyId id) const {
        return id < moved_dynamic_stamp.size() && moved_dynamic_stamp[id] == moved_stamp;
    }
    void clear_moved_dynamic() const {
        moved_dynamic_ids.clear();
        if (++moved_stamp == 0) {
            std::fill(moved_dynamic_stamp.begin(), moved_dynamic_stamp.end(), 0u);
            moved_stamp = 1;
        }
    }

    void mark_static_trigger_dirty(BodyId id, bool bulk = false) {
        uint32_t idx = 0;
        if (static_trigger_index.find(id, idx) && idx < static_trigger_actors.size()) {
            static_trigger_actors[idx].dirty = true;
            ++static_trigger_change_epoch;
            if (bulk) ++static_trigger_bulk_epoch;
        } else if (bulk) {
            ++static_trigger_change_epoch;
            ++static_trigger_bulk_epoch;
        }
    }

    void note_static_dirty(BodyId id, bool removed) {
        invalidate_spatial_queries();
        ++static_actor_epoch;
        if (dynamic_trigger_actors.empty()) return;
        if (removed) {
            if (!removed_static_set.insert(id)) return;
            if (removed_static_bodies.size() >= 256) {
                ++static_bulk_epoch;
                dirty_static_bodies.clear();
                dirty_static_set.clear();
                removed_static_bodies.clear();
                removed_static_set.clear();
            } else {
                removed_static_bodies.push_back(id);
            }
        } else {
            if (!dirty_static_set.insert(id)) return;
            if (dirty_static_bodies.size() >= 256) {
                ++static_bulk_epoch;
                dirty_static_bodies.clear();
                dirty_static_set.clear();
                removed_static_bodies.clear();
                removed_static_set.clear();
            } else {
                dirty_static_bodies.push_back(id);
            }
        }
    }

    static bool same_px_transform(const PxTransform& a, const PxTransform& b) {
        return a.p.x == b.p.x && a.p.y == b.p.y && a.p.z == b.p.z &&
               a.q.x == b.q.x && a.q.y == b.q.y && a.q.z == b.q.z && a.q.w == b.q.w;
    }

    static void adjust_layer_mask(uint32_t (&counts)[32], uint32_t& mask, uint32_t bits, int delta) {
        while (bits) {
            const unsigned layer = unsigned(__builtin_ctz(bits));
            bits &= bits - 1;
            if (delta > 0) {
                if (++counts[layer] == 1) mask |= (1u << layer);
            } else if (counts[layer] > 0) {
                if (--counts[layer] == 0) mask &= ~(1u << layer);
            }
        }
    }

    void track_static_trigger_actor(const PxRigidStatic* actor, int delta) {
        const BodyId id = body_id(*actor);
        uint32_t idx = 0;
        const bool found = static_trigger_index.find(id, idx) && idx < static_trigger_actors.size();
        if (delta > 0) {
            if (!found) {
                const bool was_empty = static_trigger_actors.empty();
                StaticTriggerCache e;
                e.actor = actor;
                e.id = id;
                e.dirty = true;
                static_trigger_index.set(id, uint32_t(static_trigger_actors.size()));
                static_trigger_actors.push_back(std::move(e));
                ++trigger_additions;
                ++static_trigger_change_epoch;
                if (was_empty) {
                    ++static_trigger_bulk_epoch;
                    st_need_full_dyn_scan = true;
                }
            }
        } else if (found) {
            const uint32_t last_idx = uint32_t(static_trigger_actors.size() - 1);
            if (idx != last_idx) {
                static_trigger_actors[idx] = std::move(static_trigger_actors[last_idx]);
                static_trigger_index.set(static_trigger_actors[idx].id, idx);
            }
            static_trigger_actors.pop_back();
            static_trigger_index.erase(id);
            removed_static_trigger_bodies.push_back(id);
            ++static_trigger_change_epoch;
        }
    }

    void note_sim_pose_dirty(BodyId id) {
        uint32_t idx = 0;
        if (dyn_index_map.find(id, idx) && idx < dynamic_actors.size() && !dynamic_actors[idx].sim_pose_dirty) {
            dynamic_actors[idx].sim_pose_dirty = true;
            sim_pose_dirty_ids.push_back(id);
        }
    }

    void update_static_pair_slot(DynamicActorCache& entry) {
        auto& slot = entry.st_pair_slot;
        if (entry.st_trig_pairs.empty()) {
            if (slot == ~0u) return;
            const uint32_t last = st_paired_actors.back();
            st_paired_actors[slot] = last;
            dynamic_actors[last].st_pair_slot = slot;
            st_paired_actors.pop_back();
            slot = ~0u;
        } else if (slot == ~0u) {
            slot = uint32_t(st_paired_actors.size());
            st_paired_actors.push_back(uint32_t(&entry - dynamic_actors.data()));
        }
    }

    void track_dynamic_actor(const PxRigidDynamic* actor, int delta) {
        const BodyId id = body_id(*actor);
        uint32_t idx = 0;
        const bool found = dyn_index_map.find(id, idx) && idx < dynamic_actors.size();
        if (delta > 0) {
            if (!found) {
                DynamicActorCache e;
                e.actor = actor;
                e.id = id;
                e.last_sim_pose = actor->getGlobalPose();
                e.sim_pose_dirty = false;
                dyn_index_map.set(id, uint32_t(dynamic_actors.size()));
                dynamic_actors.push_back(std::move(e));
                mark_dynamic_moved(id);
            }
        } else if (found) {
            auto& victim = dynamic_actors[idx];
            victim.st_trig_pairs.clear();
            update_static_pair_slot(victim);
            const uint32_t last_idx = uint32_t(dynamic_actors.size() - 1);
            if (idx != last_idx) {
                dynamic_actors[idx] = std::move(dynamic_actors[last_idx]);
                dyn_index_map.set(dynamic_actors[idx].id, idx);
                const auto slot = dynamic_actors[idx].st_pair_slot;
                if (slot != ~0u) st_paired_actors[slot] = idx;
            }
            dynamic_actors.pop_back();
            dyn_index_map.erase(id);
        }
    }

    template<class Entry>
    static void track_cached_actor(std::vector<Entry>& list, const PxRigidDynamic* actor, int delta) {
        auto it = std::find_if(list.begin(), list.end(),
                               [actor](const Entry& e) { return e.actor == actor; });
        if (delta > 0) {
            if (it == list.end()) {
                Entry e;
                e.actor = actor;
                e.id = body_id(*actor);
                list.push_back(std::move(e));
            }
        } else if (it != list.end()) {
            *it = std::move(list.back());
            list.pop_back();
        }
    }

    void invalidate_dynamic_actor(const PxRigidDynamic* dy, bool invalidate_own_triggers = true,
                                  bool in_place = false, bool geom_changed = false) {
        const BodyId id = body_id(*dy);
        uint32_t idx = 0;
        if (dyn_index_map.find(id, idx) && idx < dynamic_actors.size()) {
            auto& da = dynamic_actors[idx];
            ++da.shape_epoch;
            if (!in_place) {
                ++da.struct_epoch;
                da.meta_geom_dirty = false;
            } else if (geom_changed) {
                da.meta_geom_dirty = true;
            }
        }
        if (invalidate_own_triggers) {
            for (auto& e : dynamic_trigger_actors) {
                if (e.actor == dy) {
                    e.shapes_dirty = true;
                    break;
                }
            }
        }
        mark_dynamic_moved(id);
    }

    void track_actor_query_layers(const PxRigidActor& actor, int delta, bool update_trigger_cache = true) {
        invalidate_spatial_queries();
        const PxU32 total = actor.getNbShapes();
        if (!total) return;
        const auto* st = actor.is<PxRigidStatic>();
        const bool is_static = st != nullptr;
        auto& solid_counts = is_static ? static_solid_counts : dynamic_solid_counts;
        auto& trigger_counts = is_static ? static_trigger_counts : dynamic_trigger_counts;
        auto& listen_counts = is_static ? static_listen_counts : dynamic_listen_counts;
        uint32_t& solid_mask = is_static ? static_solid_mask : dynamic_solid_mask;
        uint32_t& trigger_mask = is_static ? static_trigger_mask : dynamic_trigger_mask;
        uint32_t& listen_mask = is_static ? static_listen_mask : dynamic_listen_mask;
        bool has_trigger_shape = false;
        PxShape* stack_buf[16];
        for (PxU32 offset = 0; offset < total; offset += 16) {
            const PxU32 n = actor.getShapes(stack_buf, 16, offset);
            for (PxU32 i = 0; i < n; ++i) {
                const PxShape* shape = stack_buf[i];
                if (!shape || !shape->getFlags().isSet(PxShapeFlag::eSCENE_QUERY_SHAPE)) continue;
                const auto qfd = shape->getQueryFilterData();
                if (qfd.word0) adjust_layer_mask(solid_counts, solid_mask, qfd.word0, delta);
                if (qfd.word1) {
                    adjust_layer_mask(trigger_counts, trigger_mask, qfd.word1, delta);
                    has_trigger_shape = true;
                }
                const uint32_t layer_bits = qfd.word0 | qfd.word1;
                if (layer_bits && (shape->getSimulationFilterData().word2 & kFilterTriggerListen)) {
                    adjust_layer_mask(listen_counts, listen_mask, layer_bits, delta);
                }
            }
        }
        if (update_trigger_cache && has_trigger_shape) {
            if (st) {
                track_static_trigger_actor(st, delta);
            } else if (const auto* dy = actor.is<PxRigidDynamic>()) {
                const bool was_empty = dynamic_trigger_actors.empty();
                track_cached_actor(dynamic_trigger_actors, dy, delta);
                if (was_empty && !dynamic_trigger_actors.empty()) {
                    dt_need_full_dyn_scan = true;
                    for (auto& da : dynamic_actors) da.dyn_pose_valid = false;
                }
            }
        }
    }

    bool refresh_mass_if_needed(BodyId id, PxRigidDynamic& rb) const {
        uint32_t didx = 0;
        if (!dyn_index_map.find(id, didx) || didx >= dynamic_actors.size() ||
            !dynamic_actors[didx].mass_properties_stale) {
            return true;
        }
        if (!PxRigidBodyExt::setMassAndUpdateInertia(rb, rb.getMass())) return false;
        dynamic_actors[didx].mass_properties_stale = false;
        return true;
    }

    void ensure_pruners_built(bool want_static = true, bool want_dynamic = true) const {
        const bool rebuild_static = want_static && unindexed_static_adds >= kQueryStaticRebuildThreshold;
        const bool rebuild_dynamic = want_dynamic && unindexed_dynamic_adds >= kQueryDynamicRebuildThreshold;
        if (rebuild_static || rebuild_dynamic) {
            scene->forceDynamicTreeRebuild(rebuild_static, rebuild_dynamic);
            ++pruner_rebuild_count;
            if (rebuild_static) unindexed_static_adds = 0;
            if (rebuild_dynamic) unindexed_dynamic_adds = 0;
        }
        query_committed = true;
    }

    bool prepare_query(QueryMask mask, PxQueryFilterData& data) const {
        const bool want_static = ((static_solid_mask & mask.solids) | (static_trigger_mask & mask.triggers)) != 0;
        const bool want_dynamic = ((dynamic_solid_mask & mask.solids) | (dynamic_trigger_mask & mask.triggers)) != 0;
        if (!want_static && !want_dynamic) return false;
        if (!want_static) data.flags &= ~PxQueryFlag::eSTATIC;
        if (!want_dynamic) data.flags &= ~PxQueryFlag::eDYNAMIC;
        ensure_pruners_built(want_static, want_dynamic);
        return true;
    }

    PxMaterial* material(const Surface& s) {
        if (s == Surface{}) return sdk->material.get();
        if (!std::isfinite(s.static_friction) || !std::isfinite(s.dynamic_friction) || !std::isfinite(s.bounciness) ||
            s.static_friction < 0 || s.dynamic_friction < 0 || s.bounciness < 0 || s.bounciness > 1) return nullptr;
        auto& m = materials[s];
        if (!m) {
            m.reset(sdk->physics->createMaterial(s.static_friction, s.dynamic_friction, s.bounciness));
            if (!m) return nullptr;
            m->setFrictionCombineMode(combine(s.friction_combine));
            m->setRestitutionCombineMode(combine(s.bounce_combine));
        }
        return m.get();
    }

    bool attach(PxRigidActor& actor, const PxGeometry& geometry, const PxTransform& local, unsigned layer,
                uint32_t mask, uint32_t collider, bool trigger, unsigned ccd, const Surface& surface,
                uint8_t contact_listen = kContactListenAll, bool trigger_listen = true) {
        auto* m = material(surface);
        if (!m) return false;
        Owned<PxShape> shape{sdk->physics->createShape(geometry, *m, true)};
        if (!shape) return false;
        shape->setLocalPose(local);
        shape->setContactOffset(contact_offset);
        shape->userData = reinterpret_cast<void*>(uintptr_t(collider));
        const uint32_t bit = 1u << layer;
        // Triggers participate in queries only. The fixed step samples overlaps explicitly,
        // including trigger/trigger pairs that PhysX 4.1 native trigger notifications omit.
        if (trigger) shape->setFlag(PxShapeFlag::eSIMULATION_SHAPE, false);
        shape->setQueryFilterData(PxFilterData(trigger ? 0 : bit, trigger ? bit : 0, 0, 0));
        uint32_t word2 = (ccd & 0xFFu) | (uint32_t(contact_listen & 3u) << 8);
        if (trigger_listen) word2 |= kFilterTriggerListen;
        if (collider && ignored.has_any(collider)) word2 |= kFilterHasIgnored;
        shape->setSimulationFilterData(PxFilterData(bit, mask, word2, collider));
        return actor.attachShape(*shape);
    }

    void register_collider_shape(uint32_t collider, PxShape* shape) {
        if (!collider || !shape) return;
        auto& slot = collider_shapes[collider];
        if (!slot.first) slot.first = shape;
        else if (slot.first != shape && !slot.second) slot.second = shape;
    }

    void unregister_collider_shape(uint32_t collider, const PxShape* shape) {
        if (!collider || !shape) return;
        auto it = collider_shapes.find(collider);
        if (it == collider_shapes.end()) return;
        if (it->second.first == shape) it->second.first = nullptr;
        if (it->second.second == shape) it->second.second = nullptr;
        if (!it->second.first && !it->second.second) collider_shapes.erase(it);
    }

    void register_actor_shapes(const PxRigidActor& actor) {
        const PxU32 total = actor.getNbShapes();
        PxShape* stack_buf[16];
        for (PxU32 offset = 0; offset < total; offset += 16) {
            const PxU32 n = actor.getShapes(stack_buf, 16, offset);
            for (PxU32 i = 0; i < n; ++i)
                if (PxShape* shape = stack_buf[i]) register_collider_shape(collider_id(*shape), shape);
        }
    }

    void unregister_actor_shapes(const PxRigidActor& actor) {
        const PxU32 total = actor.getNbShapes();
        PxShape* stack_buf[16];
        for (PxU32 offset = 0; offset < total; offset += 16) {
            const PxU32 n = actor.getShapes(stack_buf, 16, offset);
            for (PxU32 i = 0; i < n; ++i)
                if (PxShape* shape = stack_buf[i]) unregister_collider_shape(collider_id(*shape), shape);
        }
    }

    void refresh_collider_filter(uint32_t collider) {
        auto it = collider_shapes.find(collider);
        if (it == collider_shapes.end()) return;
        const bool has = ignored.has_any(collider);
        PxShape* list[2] = {it->second.first, it->second.second};
        for (PxShape* shape : list) {
            if (!shape) continue;
            PxRigidActor* actor = shape->getActor();
            if (!actor || actor->getScene() != scene.get()) continue;
            auto fd = shape->getSimulationFilterData();
            const uint32_t next_w2 = has ? (fd.word2 | kFilterHasIgnored) : (fd.word2 & ~kFilterHasIgnored);
            if (fd.word2 != next_w2) {
                fd.word2 = next_w2;
                shape->setSimulationFilterData(fd);
            }
            if (shape->getFlags().isSet(PxShapeFlag::eSIMULATION_SHAPE))
                scene->resetFiltering(*actor, &shape, 1);
            if (const auto* dy = actor->is<PxRigidDynamic>()) {
                invalidate_dynamic_actor(dy);
            } else if (const auto* st = actor->is<PxRigidStatic>()) {
                note_static_dirty(body_id(*st), false);
                if (shape->getQueryFilterData().word1) mark_static_trigger_dirty(body_id(*st), true);
            }
        }
    }

    BodyId insert(Owned<PxRigidActor> actor) {
        const BodyId id = next++;
        actor->userData = reinterpret_cast<void*>(uintptr_t(id));
        scene->addActor(*actor);
        if (!actor->getScene()) return no_body;
        register_actor_shapes(*actor);
        track_actor_query_layers(*actor, +1);
        if (const auto* dy = actor->is<PxRigidDynamic>()) {
            track_dynamic_actor(dy, +1);
            if (!dy->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC)) {
                ++non_kinematic_dynamic_count;
                dynamics_dirty = true;
            }
        } else {
            note_static_dirty(id, false);
        }
        if (query_committed && actor->getNbShapes() > 0) {
            if (actor->is<PxRigidStatic>()) ++unindexed_static_adds;
            else ++unindexed_dynamic_adds;
        }
        actors.emplace(id, std::move(actor));
        return id;
    }

    PxRigidDynamic* moving(BodyId id, bool kinematic) const {
        auto it = actors.find(id);
        if (it == actors.end()) return nullptr;
        auto* rb = it->second->is<PxRigidDynamic>();
        return rb && rb->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC) == kinematic ? rb : nullptr;
    }
};

Scene::Scene() : impl_(std::make_unique<Impl>()) {}
Scene::~Scene() {
    if (impl_ && impl_->async_step_in_flight) {
        impl_->dispatcher.pool.help_until_step_done();
        impl_->async_step_in_flight = false;
        if (impl_->scene) impl_->scene->fetchResults(true);
    }
}

std::unique_ptr<Scene> Scene::create(Vector3 gravity, float contact_offset, float bounce_threshold,
                                     int worker_count, SceneOptions options) {
    if (!px(gravity).isFinite() || !std::isfinite(contact_offset) || contact_offset <= 0 ||
        !std::isfinite(bounce_threshold) || bounce_threshold < 0) return {};
    std::unique_ptr<Scene> result(new Scene);
    auto& w = *result->impl_;
    w.contact_offset = contact_offset;
    if (!w.sdk->material) return {};
    w.dispatcher.start(worker_count);
    w.filter_callback.ignored = &w.ignored;
    PxSceneDesc desc(w.sdk->physics->getTolerancesScale());
    desc.cpuDispatcher = &w.dispatcher;
    desc.filterShader = filter;
    desc.filterCallback = &w.filter_callback;
    desc.simulationEventCallback = &w.contacts;
    desc.gravity = px(gravity);
    desc.bounceThresholdVelocity = bounce_threshold;
    desc.flags |= PxSceneFlag::eENABLE_CCD | PxSceneFlag::eENABLE_ACTIVE_ACTORS;
    if (!options.enable_pcm) desc.flags.clear(PxSceneFlag::eENABLE_PCM);
    if (options.enable_adaptive_force) desc.flags |= PxSceneFlag::eADAPTIVE_FORCE;
    if (options.enable_enhanced_determinism) desc.flags |= PxSceneFlag::eENABLE_ENHANCED_DETERMINISM;
    switch (options.friction_type) {
        case FrictionType::OneDirectional: desc.frictionType = PxFrictionType::eONE_DIRECTIONAL; break;
        case FrictionType::TwoDirectional: desc.frictionType = PxFrictionType::eTWO_DIRECTIONAL; break;
        default: desc.frictionType = PxFrictionType::ePATCH; break;
    }
    desc.solverType = options.solver_type == SolverType::TGS ? PxSolverType::eTGS : PxSolverType::ePGS;
    w.solver_type = options.solver_type == SolverType::TGS ? SolverType::TGS : SolverType::PGS;
    w.scene.reset(w.sdk->physics->createScene(desc));
    if (!w.scene) return {};
    return result;
}

uint32_t Scene::worker_count() const { return impl_->dispatcher.pool.worker_count(); }
const std::vector<BodyId>& Scene::step_active_bodies() const { return impl_->step_active_ids; }
uint64_t Scene::pruner_rebuild_count_for_test() const { return impl_->pruner_rebuild_count; }
uint64_t Scene::dynamic_pose_writes_for_test() const { return impl_->dynamic_pose_writes; }
uint64_t Scene::moved_dynamic_marks_for_test() const { return impl_->moved_dynamic_marks; }
uint64_t Scene::triangle_mesh_cook_count_for_test() const { return impl_->triangle_mesh_cook_count; }
bool Scene::triangle_mesh_fast_midphase_for_test(BodyId id) const {
    auto it = impl_->actors.find(id);
    PxShape* shape = nullptr;
    PxTriangleMeshGeometry geom;
    return it != impl_->actors.end() && it->second->getShapes(&shape, 1) && shape->getTriangleMeshGeometry(geom) &&
           geom.triangleMesh->getConcreteType() == PxConcreteType::eTRIANGLE_MESH_BVH34;
}
uint64_t Scene::inline_step_count_for_test() const { return impl_->inline_step_count; }
uint64_t Scene::parallel_step_count_for_test() const { return impl_->parallel_step_count; }
uint64_t Scene::controller_static_trigger_tests_for_test() const { return impl_->controller_static_trigger_tests; }
uint64_t Scene::dynamic_trigger_full_evals_for_test() const { return impl_->dynamic_trigger_full_evals; }
uint64_t Scene::direct_dynamic_sweeps_for_test() const { return impl_->direct_dynamic_sweeps; }
SceneOptions Scene::options_for_test() const {
    SceneOptions opts{};
    const auto flags = impl_->scene->getFlags();
    opts.enable_pcm = flags.isSet(PxSceneFlag::eENABLE_PCM);
    opts.enable_adaptive_force = flags.isSet(PxSceneFlag::eADAPTIVE_FORCE);
    opts.enable_enhanced_determinism = flags.isSet(PxSceneFlag::eENABLE_ENHANCED_DETERMINISM);
    switch (impl_->scene->getFrictionType()) {
        case PxFrictionType::eONE_DIRECTIONAL: opts.friction_type = FrictionType::OneDirectional; break;
        case PxFrictionType::eTWO_DIRECTIONAL: opts.friction_type = FrictionType::TwoDirectional; break;
        default: opts.friction_type = FrictionType::Patch; break;
    }
    opts.solver_type = impl_->solver_type;
    return opts;
}
uint64_t Scene::mass_solves_for_test() const { return impl_->mass_solve_count; }
uint64_t Scene::shape_pose_updates_for_test() const { return impl_->shape_pose_update_count; }
void Scene::set_batch_compound_mass_for_test(bool enabled) { impl_->batch_compound_mass = enabled; }

bool Scene::empty() const { return impl_->actors.empty() && impl_->controllers.empty(); }

bool Scene::needs_simulation_step() const {
    const auto& w = *impl_;
    return w.non_kinematic_dynamic_count != 0 ||
           !w.controllers.empty() ||
           !w.joints.empty() ||
           w.kinematic_target_pending ||
           w.kinematic_velocity_pending_clear ||
           w.removal_pending_step;
}

size_t Scene::actor_count() const { return impl_->actors.size(); }

bool Scene::has_moving_actors() const {
    return !impl_->dynamic_actors.empty() || !impl_->controllers.empty();
}

BodyId Scene::add(const Body& body) {
    const Attachment shape{body.shape, {}, body.layer, body.collision_mask, body.collider, body.trigger,
                           body.surface, body.contact_listen, body.trigger_listen};
    Dynamics d;
    d.kinematic = body.motion == Motion::Kinematic;
    if (body.motion == Motion::Dynamic) d.mass = body.mass;
    return add_actor(body.pose, body.motion == Motion::Static ? nullptr : &d, &shape, 1);
}

BodyId Scene::add_moving(Pose pose, const Dynamics& d, const std::vector<Attachment>& shapes) {
    return add_actor(pose, &d, shapes.data(), shapes.size());
}

bool Convex::valid() const {
    return hull && PxConvexMeshGeometry(hull->mesh.get(), PxMeshScale(px(scale))).isValid();
}

std::shared_ptr<const ConvexHull> Scene::cook_convex(const std::vector<Vector3>& points) {
    if (points.size() < 3 || points.size() > UINT32_MAX) return {};
    for (auto v : points)
        if (!px(v).isFinite()) return {};
    PxConvexMeshDesc desc;
    desc.points.count = PxU32(points.size());
    desc.points.stride = sizeof(Vector3);
    desc.points.data = points.data();
    desc.flags = PxConvexFlag::eCOMPUTE_CONVEX | PxConvexFlag::eSHIFT_VERTICES;
    auto sdk = impl_->sdk;
    auto* cooking = sdk->cooker();
    if (!cooking) return {};
    auto hull = std::make_shared<ConvexHull>();
    hull->sdk = sdk;
    hull->mesh.reset(cooking->createConvexMesh(desc, sdk->physics->getPhysicsInsertionCallback()));
    if (!hull->mesh) return {};
    return hull;
}

std::shared_ptr<const CookedTriangleMesh> Scene::cook_triangle_mesh(const TriangleMesh& mesh) {
    if (mesh.vertices.size() < 3 || mesh.vertices.size() > UINT32_MAX ||
        mesh.indices.empty() || mesh.indices.size() % 3 || mesh.indices.size() > UINT32_MAX) return {};
    for (auto v : mesh.vertices)
        if (!px(v).isFinite()) return {};
    // Cooking can clean individual degenerate faces, but reports an internal error if none survive.
    bool has_area = false;
    for (size_t i = 0; i < mesh.indices.size(); i += 3) {
        const auto a = mesh.indices[i], b = mesh.indices[i + 1], c = mesh.indices[i + 2];
        if (a >= mesh.vertices.size() || b >= mesh.vertices.size() || c >= mesh.vertices.size()) return {};
        const auto origin = px(mesh.vertices[a]);
        const float area2 = (px(mesh.vertices[b]) - origin).cross(px(mesh.vertices[c]) - origin).magnitudeSquared();
        if (!std::isfinite(area2)) return {};
        if (area2 > 0) has_area = true;
    }
    if (!has_area) return {};

    PxTriangleMeshDesc desc;
    desc.points.count = PxU32(mesh.vertices.size());
    desc.points.stride = sizeof(Vector3);
    desc.points.data = mesh.vertices.data();
    desc.triangles.count = PxU32(mesh.indices.size() / 3);
    desc.triangles.stride = 3 * sizeof(uint32_t);
    desc.triangles.data = mesh.indices.data();

    auto sdk = impl_->sdk;
    auto* cooking = sdk->cooker(mesh.fast_midphase);
    if (!cooking) return {};
    auto cooked = std::make_shared<CookedTriangleMesh>();
    cooked->sdk = sdk;
    cooked->mesh.reset(cooking->createTriangleMesh(desc, sdk->physics->getPhysicsInsertionCallback()));
    if (!cooked->mesh) return {};
    ++impl_->triangle_mesh_cook_count;
    return cooked;
}

BodyId Scene::add_static_mesh(const std::shared_ptr<const CookedTriangleMesh>& cooked, Vector3 scale, Pose pose,
                              unsigned layer, uint32_t collision_mask, uint32_t collider,
                              const Surface& surface, uint8_t contact_listen, bool trigger_listen) {
    auto& w = *impl_;
    const auto transform = px(pose);
    if (!w.next || !cooked || !cooked->mesh || !transform.isValid() || layer >= 32) return no_body;
    const PxTriangleMeshGeometry geom(cooked->mesh.get(), PxMeshScale(px(scale)));
    if (!geom.isValid()) return no_body;
    auto& physics = *w.sdk->physics;
    // The attached shape retains its own mesh reference until actor removal.
    Owned<PxRigidActor> actor{physics.createRigidStatic(transform)};
    if (!actor || !w.attach(*actor, geom, PxTransform(PxIdentity),
                            layer, collision_mask, collider, false, 0, surface, contact_listen, trigger_listen))
        return no_body;
    return w.insert(std::move(actor));
}

BodyId Scene::add_static_mesh(const TriangleMesh& mesh, Pose pose, unsigned layer, uint32_t collision_mask,
                              uint32_t collider, const Surface& surface, uint8_t contact_listen,
                              bool trigger_listen) {
    auto& w = *impl_;
    if (!w.next || !px(pose).isValid() || layer >= 32) return no_body;
    auto cooked = cook_triangle_mesh(mesh);
    if (!cooked) return no_body;
    return add_static_mesh(cooked, {1, 1, 1}, pose, layer, collision_mask, collider,
                           surface, contact_listen, trigger_listen);
}

BodyId Scene::add_actor(Pose pose, const Dynamics* d, const Attachment* shapes, size_t count) {
    auto& w = *impl_;
    const auto transform = px(pose);
    if (!w.next || !transform.isValid()) return no_body;
    auto valid = [](float value) { return value >= 0 && std::isfinite(value); };
    if (d && (!valid(d->mass) || d->mass == 0 || !valid(d->drag) || !valid(d->angular_drag) ||
              !valid(d->max_angular_velocity) || !valid(d->sleep_threshold) ||
              !valid(d->max_depenetration_velocity) || d->max_depenetration_velocity == 0)) return no_body;

    auto& physics = *w.sdk->physics;
    Owned<PxRigidActor> actor;
    if (d) actor.reset(physics.createRigidDynamic(transform));
    else actor.reset(physics.createRigidStatic(transform));
    if (!actor) return no_body;
    const unsigned ccd = d ? collision_mode(*d) : 0;
    bool has_solid = false;
    for (size_t i = 0; i < count; ++i) {
        const auto& part = shapes[i];
        Geometry geom;
        if (part.layer >= 32 || !px(part.local).isValid() || !geom.init(part.shape)) return no_body;
        if (!w.attach(*actor, geom.value.any(), px(part.local) * geom.local, part.layer,
                      part.collision_mask, part.collider, part.trigger, ccd, part.surface, part.contact_listen,
                      part.trigger_listen))
            return no_body;
        if (!part.trigger) has_solid = true;
    }
    if (d) {
        auto* rb = actor->is<PxRigidDynamic>();
        if (!has_solid) rb->setMass(d->mass);
        else if (!PxRigidBodyExt::setMassAndUpdateInertia(*rb, d->mass)) return no_body;
        configure_motion(*rb, *d);
        rb->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, !d->use_gravity);
        rb->setLinearDamping(d->drag);
        rb->setAngularDamping(d->angular_drag);
        rb->setMaxAngularVelocity(d->max_angular_velocity);
        rb->setMaxDepenetrationVelocity(d->max_depenetration_velocity);
    }
    return w.insert(std::move(actor));
}

bool Scene::remove(BodyId id) {
    auto& w = *impl_;
    auto actor = w.actors.find(id);
    if (actor == w.actors.end()) return false;
    if (const auto* dy = actor->second->is<PxRigidDynamic>()) {
        for (auto it = w.joints.begin(); it != w.joints.end();) {
            if (it->second.owner == id || it->second.connected == id) {
                it = w.joints.erase(it);
            } else ++it;
        }
        if (!dy->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC) && w.non_kinematic_dynamic_count > 0)
            --w.non_kinematic_dynamic_count;
        w.track_dynamic_actor(dy, -1);
        w.dynamics_dirty = true;
        if (!w.dynamic_trigger_actors.empty()) w.removed_dynamic_bodies.push_back(id);
    } else {
        w.note_static_dirty(id, true);
    }
    w.track_actor_query_layers(*actor->second, -1);
    w.unregister_actor_shapes(*actor->second);
    w.actors.erase(actor);
    w.removal_pending_step = true;
    ++w.removal_epoch;
    return true;
}

uint64_t Scene::removal_epoch() const { return impl_->removal_epoch; }

bool Scene::remove_joint(JointId id) {
    if (impl_->joints.erase(id) != 0) {
        impl_->removal_pending_step = true;
        return true;
    }
    return false;
}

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

bool Scene::has_joint(BodyId id) const {
    auto it = impl_->actors.find(id);
    // PhysX counts attached constraint shaders at both endpoints, excluding contacts.
    return it != impl_->actors.end() && it->second->getNbConstraints() != 0;
}

bool Scene::set_motion(BodyId id, const Dynamics& d) {
    if (!std::isfinite(d.sleep_threshold) || d.sleep_threshold < 0) return false;
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return false;
    auto* rb = it->second->is<PxRigidDynamic>();
    if (!rb) return false;
    const bool was_kinematic = rb->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC);
    if (was_kinematic && !d.kinematic) {
        if (!impl_->refresh_mass_if_needed(id, *rb)) return false;
    }
    configure_motion(*rb, d);
    if (was_kinematic != d.kinematic) {
        impl_->dynamics_dirty = true;
        uint32_t didx = 0;
        if (impl_->dyn_index_map.find(id, didx) && didx < impl_->dynamic_actors.size())
            impl_->dynamic_actors[didx].mass_terms_valid = false;
        if (d.kinematic) {
            if (impl_->non_kinematic_dynamic_count > 0) --impl_->non_kinematic_dynamic_count;
        } else {
            ++impl_->non_kinematic_dynamic_count;
        }
    }
    const auto mode = collision_mode(d);
    const auto count = rb->getNbShapes();
    for (PxU32 i = 0; i < count; ++i) {
        PxShape* shape = nullptr;
        if (!rb->getShapes(&shape, 1, i)) continue;
        auto filter = shape->getSimulationFilterData();
        const uint32_t next_w2 = (filter.word2 & ~0xFFu) | (mode & 0xFFu);
        if (filter.word2 == next_w2) continue;
        filter.word2 = next_w2;
        shape->setSimulationFilterData(filter);
    }
    return true;
}

void Scene::set_contact_listen(BodyId id, uint8_t contact_listen) {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return;
    auto& actor = *it->second;
    const auto count = actor.getNbShapes();
    const uint32_t listen_bits = uint32_t(contact_listen & 3u) << 8;
    bool changed = false;
    for (PxU32 i = 0; i < count; ++i) {
        PxShape* shape = nullptr;
        if (!actor.getShapes(&shape, 1, i)) continue;
        auto filter = shape->getSimulationFilterData();
        const uint32_t next_w2 = (filter.word2 & ~(3u << 8)) | listen_bits;
        if (filter.word2 == next_w2) continue;
        filter.word2 = next_w2;
        shape->setSimulationFilterData(filter);
        changed = true;
    }
    if (changed) impl_->scene->resetFiltering(actor);
}

void Scene::set_trigger_listen(BodyId id, bool trigger_listen) {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return;
    auto& actor = *it->second;
    const auto count = actor.getNbShapes();
    const uint32_t bit = trigger_listen ? kFilterTriggerListen : 0u;
    bool changed = false;
    for (PxU32 i = 0; i < count; ++i) {
        PxShape* shape = nullptr;
        if (!actor.getShapes(&shape, 1, i)) continue;
        auto filter = shape->getSimulationFilterData();
        if ((filter.word2 & kFilterTriggerListen) == bit) continue;
        changed = true;
        break;
    }
    if (!changed) return;
    impl_->track_actor_query_layers(actor, -1);
    for (PxU32 i = 0; i < count; ++i) {
        PxShape* shape = nullptr;
        if (!actor.getShapes(&shape, 1, i)) continue;
        auto filter = shape->getSimulationFilterData();
        filter.word2 = (filter.word2 & ~kFilterTriggerListen) | bit;
        shape->setSimulationFilterData(filter);
    }
    impl_->track_actor_query_layers(actor, +1);
    if (const auto* dy = actor.is<PxRigidDynamic>()) {
        impl_->invalidate_dynamic_actor(dy);
    } else if (actor.is<PxRigidStatic>()) {
        impl_->note_static_dirty(id, false);
        impl_->mark_static_trigger_dirty(id, false);
    }
}

void Scene::set_trigger_listen_shape(BodyId id, uint32_t collider, bool trigger_listen) {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return;
    auto& actor = *it->second;
    const auto count = actor.getNbShapes();
    const uint32_t bit = trigger_listen ? kFilterTriggerListen : 0u;
    bool changed = false;
    for (PxU32 i = 0; i < count; ++i) {
        PxShape* shape = nullptr;
        if (!actor.getShapes(&shape, 1, i) || collider_id(*shape) != collider) continue;
        auto filter = shape->getSimulationFilterData();
        if ((filter.word2 & kFilterTriggerListen) == bit) continue;
        changed = true;
        break;
    }
    if (!changed) return;
    impl_->track_actor_query_layers(actor, -1);
    for (PxU32 i = 0; i < count; ++i) {
        PxShape* shape = nullptr;
        if (!actor.getShapes(&shape, 1, i) || collider_id(*shape) != collider) continue;
        auto filter = shape->getSimulationFilterData();
        filter.word2 = (filter.word2 & ~kFilterTriggerListen) | bit;
        shape->setSimulationFilterData(filter);
    }
    impl_->track_actor_query_layers(actor, +1);
    if (const auto* dy = actor.is<PxRigidDynamic>()) {
        impl_->invalidate_dynamic_actor(dy);
    } else if (actor.is<PxRigidStatic>()) {
        impl_->note_static_dirty(id, false);
        impl_->mark_static_trigger_dirty(id, false);
    }
}

void Scene::set_controller_trigger_listen(ControllerId id, bool trigger_listen) {
    auto it = impl_->controllers.find(id);
    if (it == impl_->controllers.end()) return;
    auto& shape = proxy(*it->second.controller);
    auto filter = shape.getSimulationFilterData();
    const uint32_t bit = trigger_listen ? kFilterTriggerListen : 0u;
    if ((filter.word2 & kFilterTriggerListen) == bit) return;
    filter.word2 = (filter.word2 & ~kFilterTriggerListen) | bit;
    shape.setSimulationFilterData(filter);
    it->second.st_cache_valid = false;
    impl_->pairs_current = false;
}

std::vector<TriggerPair> Scene::trigger_pairs_for_actor(BodyId id) const {
    std::vector<TriggerPair> pairs;
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return pairs;
    const auto& actor = *it->second;
    const bool is_static = actor.is<PxRigidStatic>() != nullptr;
    const PxU32 n = actor.getNbShapes();
    if (!n) return pairs;
    std::vector<PxShape*> shapes(n);
    actor.getShapes(shapes.data(), n);
    const PxTransform ap = actor.getGlobalPose();
    for (PxShape* shape : shapes) {
        if (!shape || !shape->getFlags().isSet(PxShapeFlag::eSCENE_QUERY_SHAPE)) continue;
        const auto qfd = shape->getQueryFilterData();
        const bool is_trig = qfd.word1 != 0;
        if (!is_trig && !qfd.word0) continue;
        const auto sim = shape->getSimulationFilterData();
        if (!sim.word0 || !sim.word1) continue;
        const auto gh = shape->getGeometry();
        if (is_trig && gh.getType() == PxGeometryType::eTRIANGLEMESH) continue;
        const PxTransform wp = ap * shape->getLocalPose();
        const QueryMask qmask = is_trig ? QueryMask{sim.word1, sim.word1} : QueryMask{0u, sim.word1};
        PxQueryFilterData data = query_filter(qmask);
        if (is_static) data.flags &= ~PxQueryFlag::eSTATIC;
        if (impl_->prepare_query(qmask, data)) {
            if (is_static) data.flags &= ~PxQueryFlag::eSTATIC;
            if (data.flags & (PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC)) {
                data.flags |= PxQueryFlag::eNO_BLOCK;
                TriggerHits hits(*shape, impl_->ignored, pairs);
                impl_->scene->overlap(gh.any(), wp, hits, data);
            }
        }
        if (is_trig && !impl_->controllers.empty()) {
            const uint32_t ta = collider_id(*shape);
            const PxBounds3 tb = fast_world_bounds(gh, wp);
            const bool t_aabb = gh.getType() == PxGeometryType::eBOX && is_identity_quat(wp.q);
            const bool t_center = is_center_inside_geom(gh.getType());
            for (const auto& [cid, centry] : impl_->controllers) {
                auto& c = static_cast<const PxCapsuleController&>(*centry.controller);
                const PxShape& cshape = proxy(c);
                const uint32_t cb = collider_id(cshape);
                if (!shapes_collide(sim, ta, cshape.getSimulationFilterData(), cb, impl_->ignored)) continue;
                const float cr = c.getRadius();
                const float chh = c.getHeight() * 0.5f;
                const PxVec3 cp = px(centre(c));
                const PxBounds3 cbounds(PxVec3(cp.x - cr, cp.y - chh - cr, cp.z - cr),
                                        PxVec3(cp.x + cr, cp.y + chh + cr, cp.z + cr));
                if (!tb.intersects(cbounds)) continue;
                PxGeometryHolder cgeom;
                cgeom.storeAny(PxCapsuleGeometry(cr, chh));
                const PxTransform cpose(cp, PxQuat(PxHalfPi, PxVec3(0, 0, 1)));
                if (fast_shape_overlap(gh, wp, tb, t_aabb, t_center, cgeom, cpose, cbounds, false, true)) {
                    pairs.emplace_back(std::min(ta, cb), std::max(ta, cb));
                }
            }
        }
    }
    if (pairs.size() > 1) {
        std::sort(pairs.begin(), pairs.end());
        pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
    }
    return pairs;
}

std::vector<TriggerPair> Scene::trigger_pairs_for_controller(ControllerId id) const {
    std::vector<TriggerPair> pairs;
    auto it = impl_->controllers.find(id);
    if (it == impl_->controllers.end()) return pairs;
    auto& c = static_cast<const PxCapsuleController&>(*it->second.controller);
    const PxShape& source = proxy(c);
    const auto mask = source.getSimulationFilterData().word1;
    if (!mask) return pairs;
    PxQueryFilterData data = query_filter({0, mask});
    if (!impl_->prepare_query({0, mask}, data)) return pairs;
    data.flags |= PxQueryFlag::eNO_BLOCK;
    TriggerHits hits(source, impl_->ignored, pairs);
    impl_->scene->overlap(PxCapsuleGeometry(c.getRadius(), c.getHeight() * 0.5f),
                          PxTransform(px(centre(c)), PxQuat(PxHalfPi, PxVec3(0, 0, 1))), hits, data);
    if (pairs.size() > 1) {
        std::sort(pairs.begin(), pairs.end());
        pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
    }
    return pairs;
}

bool Scene::set_layers(BodyId id, const std::vector<Attachment>& shapes, bool enabled) {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return false;
    auto* rb = it->second->is<PxRigidDynamic>();
    const PxU32 count = rb ? rb->getNbShapes() : 0;
    if (!rb || shapes.size() != count) return false;
    PxShape* stack_shapes[16];
    std::vector<PxShape*> heap_shapes;
    PxShape** px_shapes = stack_shapes;
    if (count > 16) {
        heap_shapes.resize(count);
        px_shapes = heap_shapes.data();
    }
    if (count > 0 && rb->getShapes(px_shapes, count) != count) return false;
    // Validate the entire compound before publishing any new masks.
    bool any_changed = false;
    bool trigger_changed = false;
    for (PxU32 i = 0; i < count; ++i) {
        const auto& part = shapes[i];
        PxShape* shape = px_shapes[i];
        if (part.layer >= 32 || !shape || collider_id(*shape) != part.collider) return false;
        const uint32_t bit = 1u << part.layer;
        const auto filter = shape->getSimulationFilterData();
        const uint32_t next_w0 = enabled ? bit : 0;
        const uint32_t next_w1 = part.collision_mask;
        const uint32_t next_w2 =
            (filter.word2 & ~kFilterTriggerListen) | (part.trigger_listen ? kFilterTriggerListen : 0u);
        const auto old_qfd = shape->getQueryFilterData();
        const PxFilterData next_qfd(part.trigger ? 0 : bit, part.trigger ? bit : 0, 0, 0);
        if (filter.word0 != next_w0 || filter.word1 != next_w1 || filter.word2 != next_w2 ||
            old_qfd.word0 != next_qfd.word0 || old_qfd.word1 != next_qfd.word1) {
            any_changed = true;
            if (part.trigger || old_qfd.word1 != 0) trigger_changed = true;
        }
    }
    if (!any_changed) return true;
    impl_->track_actor_query_layers(*rb, -1, trigger_changed);
    for (PxU32 i = 0; i < count; ++i) {
        const auto& part = shapes[i];
        PxShape* shape = px_shapes[i];
        const uint32_t bit = 1u << part.layer;
        auto filter = shape->getSimulationFilterData();
        filter.word0 = enabled ? bit : 0;
        filter.word1 = part.collision_mask;
        filter.word2 = (filter.word2 & ~kFilterTriggerListen) | (part.trigger_listen ? kFilterTriggerListen : 0u);
        shape->setSimulationFilterData(filter);
        shape->setQueryFilterData(PxFilterData(part.trigger ? 0 : bit, part.trigger ? bit : 0, 0, 0));
    }
    impl_->track_actor_query_layers(*rb, +1, trigger_changed);
    impl_->invalidate_dynamic_actor(rb, trigger_changed);
    return true;
}

static bool same_px_geometry(const PxGeometryHolder& a, const PxGeometryHolder& b) {
    if (a.getType() != b.getType()) return false;
    switch (a.getType()) {
        case PxGeometryType::eBOX: {
            const PxVec3 ea = a.box().halfExtents, eb = b.box().halfExtents;
            return std::abs(ea.x - eb.x) < 1e-5f && std::abs(ea.y - eb.y) < 1e-5f && std::abs(ea.z - eb.z) < 1e-5f;
        }
        case PxGeometryType::eSPHERE:
            return std::abs(a.sphere().radius - b.sphere().radius) < 1e-5f;
        case PxGeometryType::eCAPSULE:
            return std::abs(a.capsule().radius - b.capsule().radius) < 1e-5f &&
                   std::abs(a.capsule().halfHeight - b.capsule().halfHeight) < 1e-5f;
        case PxGeometryType::eCONVEXMESH: {
            const auto& ca = a.convexMesh();
            const auto& cb = b.convexMesh();
            if (ca.convexMesh != cb.convexMesh) return false;
            const PxVec3 sa = ca.scale.scale, sb = cb.scale.scale;
            return std::abs(sa.x - sb.x) < 1e-5f && std::abs(sa.y - sb.y) < 1e-5f && std::abs(sa.z - sb.z) < 1e-5f;
        }
        default:
            return false;
    }
}

namespace {

// Bit-exact mirror of PhysX 4.1 Ext::InertiaTensorComputer + ExtRigidBodyExt::setMassAndUpdateInertia
// so compound set_shape_local_poses updates mass properties in O(N) instead of O(N^2),
// skips recomputing inertia on trigger-only edits, and batches actor setGlobalPose/setCMassLocalPose
// to a single PhysX SQ-pruner update per compound flush.
void mass_term_translate(PxMat33& mI, PxVec3& mG, PxReal mMass, const PxVec3& t) {
    if (t.isZero()) return;
    PxMat33 t1;
    t1.column0 = PxVec3(0.f, mG.z, -mG.y);
    t1.column1 = PxVec3(-mG.z, 0.f, mG.x);
    t1.column2 = PxVec3(mG.y, -mG.x, 0.f);
    const PxVec3 sum = mG + t;
    if (sum.isZero()) {
        mI += (t1 * t1) * mMass;
    } else {
        PxMat33 t2;
        t2.column0 = PxVec3(0.f, sum.z, -sum.y);
        t2.column1 = PxVec3(-sum.z, 0.f, sum.x);
        t2.column2 = PxVec3(sum.y, -sum.x, 0.f);
        mI += (t1 * t1 - t2 * t2) * mMass;
    }
    mG += t;
}

void mass_term_transform(PxMat33& mI, PxVec3& mG, PxReal mMass, const PxTransform& tf) {
    const PxMat33 rot(tf.q);
    mI = rot * mI * rot.getTranspose();
    mG = rot * mG;
    mass_term_translate(mI, mG, mMass, tf.p);
}

// Exact equivalent of mass_term_transform for zero-CoM diagonal inertia shapes (Box/Sphere/Capsule):
// computes rot * diag(local_diag_I) * rot^T + parallel-axis shift for tf.p without zero-entry products.
void mass_term_transform_diag(const PxVec3& diag, PxReal mMass, const PxTransform& tf,
                              PxMat33& out_I, PxVec3& out_G) {
    const PxMat33 rot(tf.q);
    const PxVec3 c0 = rot.column0 * diag.x;
    const PxVec3 c1 = rot.column1 * diag.y;
    const PxVec3 c2 = rot.column2 * diag.z;
    out_I.column0 = c0 * rot.column0.x + c1 * rot.column1.x + c2 * rot.column2.x;
    out_I.column1 = c0 * rot.column0.y + c1 * rot.column1.y + c2 * rot.column2.y;
    out_I.column2 = c0 * rot.column0.z + c1 * rot.column1.z + c2 * rot.column2.z;
    out_G = tf.p;
    if (!tf.p.isZero()) {
        const PxReal px = tf.p.x, py = tf.p.y, pz = tf.p.z;
        const PxReal xx = px * px, yy = py * py, zz = pz * pz;
        const PxReal xy = px * py, xz = px * pz, yz = py * pz;
        out_I.column0.x += (yy + zz) * mMass;
        out_I.column0.y += (-xy) * mMass;
        out_I.column0.z += (-xz) * mMass;
        out_I.column1.x += (-xy) * mMass;
        out_I.column1.y += (xx + zz) * mMass;
        out_I.column1.z += (-yz) * mMass;
        out_I.column2.x += (-xz) * mMass;
        out_I.column2.y += (-yz) * mMass;
        out_I.column2.z += (xx + yy) * mMass;
    }
}

bool compute_shape_mass_term(const PxShape* shape, const PxTransform& local_pose, ShapeMassTerm& out) {
    out = {};
    if (!shape || !shape->getFlags().isSet(PxShapeFlag::eSIMULATION_SHAPE)) return true;
    out.sim = true;
    switch (shape->getGeometryType()) {
        case PxGeometryType::eBOX: {
            PxBoxGeometry g;
            if (!shape->getBoxGeometry(g)) return false;
            PxReal v = 1.0f;
            if (g.halfExtents.x != 0.0f) v *= g.halfExtents.x;
            if (g.halfExtents.y != 0.0f) v *= g.halfExtents.y;
            if (g.halfExtents.z != 0.0f) v *= g.halfExtents.z;
            const PxReal mass = 8.0f * v;
            const PxReal s = (1.0f / 3.0f) * mass;
            const PxReal x = g.halfExtents.x * g.halfExtents.x;
            const PxReal y = g.halfExtents.y * g.halfExtents.y;
            const PxReal z = g.halfExtents.z * g.halfExtents.z;
            out.mMass = mass;
            out.local_diag_I = PxVec3(y + z, z + x, x + y) * s;
            out.has_local_diag = true;
            mass_term_transform_diag(out.local_diag_I, out.mMass, local_pose, out.mI, out.mG);
            return true;
        }
        case PxGeometryType::eSPHERE: {
            PxSphereGeometry g;
            if (!shape->getSphereGeometry(g)) return false;
            const PxReal r = g.radius;
            const PxReal m = (4.0f / 3.0f) * PxPi * r * r * r;
            const PxReal s = m * r * r * (2.0f / 5.0f);
            out.mMass = m;
            out.local_diag_I = PxVec3(s, s, s);
            out.has_local_diag = true;
            mass_term_transform_diag(out.local_diag_I, out.mMass, local_pose, out.mI, out.mG);
            return true;
        }
        case PxGeometryType::eCAPSULE: {
            PxCapsuleGeometry g;
            if (!shape->getCapsuleGeometry(g)) return false;
            const PxReal r = g.radius;
            const PxReal l = g.halfHeight;
            const PxReal m = (4.0f / 3.0f) * PxPi * r * r * r + PxPi * r * r * (2.0f * l);
            const PxReal t = PxPi * r * r;
            const PxReal i1 = t * ((r * r * r * 8.0f / 15.0f) + (l * r * r));
            const PxReal i2 =
                t * ((r * r * r * 8.0f / 15.0f) + (l * r * r * 3.0f / 2.0f) + (l * l * r * 4.0f / 3.0f) +
                     (l * l * l * 2.0f / 3.0f));
            out.mMass = m;
            out.local_diag_I = PxVec3(i1, i2, i2);
            out.has_local_diag = true;
            mass_term_transform_diag(out.local_diag_I, out.mMass, local_pose, out.mI, out.mG);
            return true;
        }
        case PxGeometryType::eCONVEXMESH: {
            PxConvexMeshGeometry g;
            if (!shape->getConvexMeshGeometry(g) || !g.convexMesh) return false;
            PxReal convMass = 0.f;
            PxMat33 convInertia;
            PxVec3 convCoM;
            g.convexMesh->getMassInformation(convMass, convInertia, convCoM);
            if (!g.scale.isIdentity()) {
                convMass *= (g.scale.scale.x * g.scale.scale.y * g.scale.scale.z);
                convCoM = g.scale.rotation.rotateInv(g.scale.scale.multiply(g.scale.rotation.rotate(convCoM)));
                convInertia = PxMassProperties::scaleInertia(convInertia, g.scale.rotation, g.scale.scale);
            }
            out.mMass = convMass;
            out.mI = convInertia;
            out.mG = convCoM;
            mass_term_transform(out.mI, out.mG, out.mMass, local_pose);
            return true;
        }
        default:
            return false;
    }
}

inline bool px_mat33_finite(const PxMat33& m) {
    return m.column0.isFinite() && m.column1.isFinite() && m.column2.isFinite();
}

// Inline exact match to physx::PxDiagonalize (PsMathUtils.cpp): skips iter-0 identity matrix
// multiply, computes only the 7 entries of d = (axes^T * m) * axes read by the Jacobi loop,
// and specializes the single-axis quaternion product q * r.
PxVec3 px_diagonalize_exact(const PxMat33& m, PxQuat& massFrame) {
    if (!px_mat33_finite(m)) {
        massFrame = PxQuat(PxIdentity);
        return PxVec3(0.0f);
    }
    PxQuat q(PxIdentity);
    PxReal d00 = m.column0.x, d11 = m.column1.y, d22 = m.column2.z;
    PxReal d12 = m.column1.z, d02 = m.column0.z, d20 = m.column2.x, d01 = m.column0.y;
    for (PxU32 i = 0; i < 24u; ++i) {
        if (i > 0u) {
            const PxMat33 axes(q);
            const PxVec3& a0 = axes.column0;
            const PxVec3& a1v = axes.column1;
            const PxVec3& a2v = axes.column2;
            const PxVec3 t0(a0.dot(m.column0), a1v.dot(m.column0), a2v.dot(m.column0));
            const PxVec3 t1(a0.dot(m.column1), a1v.dot(m.column1), a2v.dot(m.column1));
            const PxVec3 t2(a0.dot(m.column2), a1v.dot(m.column2), a2v.dot(m.column2));
            d00 = t0.x * a0.x + t1.x * a0.y + t2.x * a0.z;
            d01 = t0.y * a0.x + t1.y * a0.y + t2.y * a0.z;
            d02 = t0.z * a0.x + t1.z * a0.y + t2.z * a0.z;
            d11 = t0.y * a1v.x + t1.y * a1v.y + t2.y * a1v.z;
            d12 = t0.z * a1v.x + t1.z * a1v.y + t2.z * a1v.z;
            d20 = t0.x * a2v.x + t1.x * a2v.y + t2.x * a2v.z;
            d22 = t0.z * a2v.x + t1.z * a2v.y + t2.z * a2v.z;
        }
        const PxReal ad0 = PxAbs(d12), ad1 = PxAbs(d02), ad2 = PxAbs(d01);
        const PxU32 a = PxU32(ad0 > ad1 && ad0 > ad2 ? 0u : ad1 > ad2 ? 1u : 2u);
        PxReal da1a1, da2a2, da1a2;
        if (a == 0u) {
            da1a1 = d11; da2a2 = d22; da1a2 = d12;
        } else if (a == 1u) {
            da1a1 = d22; da2a2 = d00; da1a2 = d20;
        } else {
            da1a1 = d00; da2a2 = d11; da1a2 = d01;
        }
        if (da1a2 == 0.0f || PxAbs(da1a1 - da2a2) > 2e6f * PxAbs(2.0f * da1a2)) break;

        const PxReal w = (da1a1 - da2a2) / (2.0f * da1a2);
        if (!PxIsFinite(w)) {
            massFrame = PxQuat(PxIdentity);
            return PxVec3(0.0f);
        }
        const PxReal absw = PxAbs(w);
        PxReal s, c;
        if (absw > 1000.0f) {
            s = 1.0f / (4.0f * w);
            c = 1.0f;
        } else {
            const PxReal t = 1.0f / (absw + PxSqrt(w * w + 1.0f));
            const PxReal h = 1.0f / PxSqrt(t * t + 1.0f);
            s = PxSqrt((1.0f - h) / 2.0f) * PxSign(w);
            c = PxSqrt((1.0f + h) / 2.0f);
        }
        PxQuat next;
        if (a == 0u) {
            next = PxQuat(q.w * s + q.x * c, q.y * c + q.z * s, q.z * c - q.y * s, q.w * c - q.x * s);
        } else if (a == 1u) {
            next = PxQuat(q.x * c - q.z * s, q.w * s + q.y * c, q.z * c + q.x * s, q.w * c - q.y * s);
        } else {
            next = PxQuat(q.x * c + q.y * s, q.y * c - q.x * s, q.w * s + q.z * c, q.w * c - q.z * s);
        }
        const PxQuat norm = next.getNormalized();
        if (!norm.isFinite()) {
            massFrame = PxQuat(PxIdentity);
            return PxVec3(0.0f);
        }
        q = norm;
    }
    const PxVec3 diag(d00, d11, d22);
    if (!q.isFinite() || !diag.isFinite()) {
        massFrame = PxQuat(PxIdentity);
        return PxVec3(0.0f);
    }
    massFrame = q;
    return diag;
}

struct CompoundMassPrefix {
    PxReal mMass = 0.f;
    PxVec3 mG{0.f, 0.f, 0.f};
    PxMat33 mI{PxZero};
    PxU32 valid = 0;
    bool ok = true;

    bool add(const ShapeMassTerm& term) {
        if (!term.sim) return ok;
        if (!ok || !(term.mMass > 0.f) || !PxIsFinite(term.mMass) || !term.mG.isFinite() || !px_mat33_finite(term.mI)) {
            ok = false;
            return false;
        }
        const PxReal total = mMass + term.mMass;
        if (!(total > 0.f) || !PxIsFinite(total)) {
            ok = false;
            return false;
        }
        const PxVec3 next_g = (mG * mMass + term.mG * term.mMass) / total;
        const PxMat33 next_i = mI + term.mI;
        if (!next_g.isFinite() || !px_mat33_finite(next_i)) {
            ok = false;
            return false;
        }
        mG = next_g;
        mMass = total;
        mI = next_i;
        ++valid;
        return true;
    }
};

bool solve_compound_mass_from_prefix(const CompoundMassPrefix& pref, const ShapeMassTerm* tail, PxU32 tail_count,
                                     PxReal target_mass, PxVec3& out_com, PxQuat& out_orient, PxVec3& out_diag) {
    if (!pref.ok || !(target_mass > 0.f) || !PxIsFinite(target_mass)) return false;
    PxReal mMass = pref.mMass;
    PxVec3 mG = pref.mG;
    PxMat33 mI = pref.mI;
    PxU32 valid = pref.valid;
    for (PxU32 i = 0; i < tail_count; ++i) {
        if (!tail[i].sim) continue;
        if (!(tail[i].mMass > 0.f) || !PxIsFinite(tail[i].mMass) || !tail[i].mG.isFinite() ||
            !px_mat33_finite(tail[i].mI))
            return false;
        const PxReal total = mMass + tail[i].mMass;
        if (!(total > 0.f) || !PxIsFinite(total)) return false;
        mG = (mG * mMass + tail[i].mG * tail[i].mMass) / total;
        mMass = total;
        mI += tail[i].mI;
        if (!mG.isFinite() || !px_mat33_finite(mI)) return false;
        ++valid;
    }
    if (valid == 0 || mMass == 0.f) {
        out_com = PxVec3(0.f);
        out_orient = PxQuat(PxIdentity);
        out_diag = PxVec3(1.f, 1.f, 1.f);
        return true;
    }
    const PxReal scale = target_mass / mMass;
    if (!(scale > 0.f) || !PxIsFinite(scale)) return false;
    mI *= scale;
    mMass *= scale;
    if (!PxIsFinite(mMass) || !px_mat33_finite(mI)) return false;
    const PxVec3 com = mG;
    const PxVec3 neg_com = -mG;
    mass_term_translate(mI, mG, mMass, neg_com);
    if (!px_mat33_finite(mI)) return false;
    PxQuat orient(PxIdentity);
    const PxVec3 diag = px_diagonalize_exact(mI, orient);
    if (!(diag.x > 0.0f) || !(diag.y > 0.0f) || !(diag.z > 0.0f) || !diag.isFinite() ||
        !orient.isFinite() || !com.isFinite()) {
        return false;
    }
    out_com = com;
    out_orient = orient;
    out_diag = diag;
    return true;
}

}  // namespace

bool Scene::set_shape_local_poses(BodyId id, const std::vector<Attachment>& shapes, const Dynamics& d,
                                  bool* solid_changed_out, const Pose* prev_actor_pose,
                                  const Pose* next_actor_pose, bool update_geometry,
                                  DynamicHandle handle, uint64_t dirty_shape_mask) {
    if (solid_changed_out) *solid_changed_out = false;
    PxRigidDynamic* rb = static_cast<PxRigidDynamic*>(handle.ptr);
    if (!rb) {
        auto it = impl_->actors.find(id);
        if (it == impl_->actors.end()) return false;
        rb = it->second->is<PxRigidDynamic>();
    }
    const PxU32 count = rb ? rb->getNbShapes() : 0;
    if (!rb || shapes.size() != count) return false;
    if (prev_actor_pose && !px(*prev_actor_pose).isValid()) return false;
    if (next_actor_pose && !px(*next_actor_pose).isValid()) return false;
    PxShape* stack_shapes[16];
    std::vector<PxShape*> heap_shapes;
    PxShape** px_shapes = stack_shapes;
    if (count > 16) {
        heap_shapes.resize(count);
        px_shapes = heap_shapes.data();
    }
    if (count > 0 && rb->getShapes(px_shapes, count) != count) return false;
    // Validate the entire compound before mutating any shape pose.
    const bool use_dirty_mask = (count <= 64 && dirty_shape_mask != ~uint64_t(0));
    bool has_solid = false;
    Geometry stack_geom[16];
    std::vector<Geometry> heap_geom;
    Geometry* next_geoms = nullptr;
    if (update_geometry) {
        if (count > 16) {
            heap_geom.resize(count);
            next_geoms = heap_geom.data();
        } else {
            next_geoms = stack_geom;
        }
    }
    for (PxU32 i = 0; i < count; ++i) {
        has_solid |= !shapes[i].trigger;
        if (!px_shapes[i] || collider_id(*px_shapes[i]) != shapes[i].collider) return false;
        if (use_dirty_mask && !((dirty_shape_mask >> i) & 1ull)) continue;
        if (!px(shapes[i].local).isValid()) return false;
        if (update_geometry) {
            if (!next_geoms[i].init(shapes[i].shape)) return false;
            if (next_geoms[i].value.getType() != px_shapes[i]->getGeometryType()) return false;
        }
    }
    uint32_t self_didx = 0;
    Impl::DynamicActorCache* self_da =
        (impl_->dyn_index_map.find(id, self_didx) && self_didx < impl_->dynamic_actors.size())
            ? &impl_->dynamic_actors[self_didx]
            : nullptr;
    const bool is_kinematic = rb->getRigidBodyFlags().isSet(PxRigidBodyFlag::eKINEMATIC);
    bool has_sleeping_other = false;
    if (impl_->non_kinematic_dynamic_count > (is_kinematic ? 0u : 1u)) {
        for (auto* other : impl_->simulated_dynamics()) {
            if (other != rb && other->isSleeping()) {
                has_sleeping_other = true;
                break;
            }
        }
    }
    const bool may_have_sleeping_others = has_sleeping_other;
    const PxTransform current_pose = rb->getGlobalPose();
    const PxTransform old_actor_pose =
        prev_actor_pose ? px(*prev_actor_pose).getNormalized() : (self_da ? self_da->last_sim_pose : current_pose);
    const PxTransform new_actor_pose = next_actor_pose ? px(*next_actor_pose).getNormalized() : current_pose;
    const bool actor_pose_moved = !Impl::same_px_transform(old_actor_pose, new_actor_pose);
    const PxVec3 wake_pad(impl_->contact_offset * 2.0f + 0.01f);
    struct WakeShape {
        PxBounds3 old_bounds;
        PxBounds3 new_bounds;
        PxFilterData filter;
        uint32_t collider;
        PxU32 shape_idx;
    };
    WakeShape stack_wake[16];
    uint32_t wake_count = 0;
    std::vector<WakeShape> heap_wake;
    auto push_wake_shape = [&](PxBounds3 old_b, PxBounds3 new_b, PxFilterData filter, uint32_t collider,
                               PxU32 shape_idx) {
        old_b.minimum -= wake_pad;
        old_b.maximum += wake_pad;
        new_b.minimum -= wake_pad;
        new_b.maximum += wake_pad;
        const WakeShape entry{old_b, new_b, filter, collider, shape_idx};
        if (!heap_wake.empty()) {
            heap_wake.push_back(entry);
        } else if (wake_count < 16) {
            stack_wake[wake_count++] = entry;
        } else {
            heap_wake.assign(stack_wake, stack_wake + wake_count);
            heap_wake.push_back(entry);
        }
    };
    constexpr int freeze_position = 2 | 4 | 8;
    const bool freeze_pos = (d.constraints & freeze_position) != 0;
    const bool has_constraints = (d.constraints & (freeze_position | Dynamics::freeze_rotation)) != 0;
    // Unconstrained dynamic compounds (and freeze_rotation-only compounds when batch_compound_mass
    // is enabled) keep actor pose invariant under shape edits and solve mass once in a batch
    // (and zero times on trigger-only edits). Otherwise constrained compounds follow Unity 2020's
    // per-shape mass-frame edit order using cached ShapeMassTerms.
    const bool use_batch_for_body = !has_constraints || (impl_->batch_compound_mass && !freeze_pos);
    const bool batch_mass = !is_kinematic && has_solid && use_batch_for_body && count > 0;
    const bool use_inc_mass = !is_kinematic && has_solid && !use_batch_for_body && count > 0;
    ShapeMassTerm stack_terms[16];
    std::vector<ShapeMassTerm> heap_terms;
    ShapeMassTerm* mass_terms = nullptr;
    PxTransform stack_locals[16];
    std::vector<PxTransform> heap_locals;
    PxTransform* locals_buf = nullptr;
    if (count > 16) {
        heap_locals.resize(count);
        locals_buf = heap_locals.data();
    } else {
        locals_buf = stack_locals;
    }
    bool all_old_locals_loaded = false;
    bool inc_pose_init = false;
    bool inc_mass_ready = false;
    bool inc_mass_fallback = false;
    bool inc_mass_dirty = false;
    bool inc_pose_dirty = false;
    CompoundMassPrefix mass_prefix;
    PxU32 mass_prefix_len = 0;
    PxTransform cur_b2a(PxIdentity);
    PxTransform raw_b2a(PxIdentity);
    PxTransform cur_actor_pose = current_pose;
    PxTransform raw_new_pose = current_pose;
    PxVec3 last_diag(1.f, 1.f, 1.f);
    auto ensure_inc_pose = [&]() {
        if (inc_pose_init) return;
        inc_pose_init = true;
        cur_b2a = rb->getCMassLocalPose();
        raw_b2a = cur_b2a;
        cur_actor_pose = current_pose;
    };
    auto init_inc_mass = [&](PxU32 loaded_inclusive) -> bool {
        if (inc_mass_ready) return !inc_mass_fallback;
        inc_mass_ready = true;
        ensure_inc_pose();
        if (self_da && self_da->mass_terms_valid && self_da->cached_mass_terms.size() == count) {
            mass_terms = self_da->cached_mass_terms.data();
        } else {
            if (self_da) {
                self_da->cached_mass_terms.resize(count);
                mass_terms = self_da->cached_mass_terms.data();
            } else if (count > 16) {
                heap_terms.resize(count);
                mass_terms = heap_terms.data();
            } else {
                mass_terms = stack_terms;
            }
            for (PxU32 j = 0; j < count; ++j) {
                if (j != loaded_inclusive) locals_buf[j] = px_shapes[j]->getLocalPose();
            }
            all_old_locals_loaded = true;
            for (PxU32 j = 0; j < count; ++j) {
                if (!compute_shape_mass_term(px_shapes[j], locals_buf[j], mass_terms[j])) {
                    if (self_da) self_da->mass_terms_valid = false;
                    inc_mass_fallback = true;
                    return false;
                }
            }
            if (self_da) self_da->mass_terms_valid = true;
        }
        mass_prefix = {};
        for (PxU32 j = 0; j < loaded_inclusive; ++j) {
            if (!mass_prefix.add(mass_terms[j])) {
                if (self_da) self_da->mass_terms_valid = false;
                inc_mass_fallback = true;
                return false;
            }
        }
        mass_prefix_len = loaded_inclusive;
        return true;
    };
    auto flush_inc_mass = [&]() {
        if (inc_mass_dirty) {
            rb->setMass(d.mass);
            rb->setMassSpaceInertiaTensor(last_diag);
            rb->setCMassLocalPose(raw_b2a);
            inc_mass_dirty = false;
        }
        if (inc_pose_dirty) {
            if (!Impl::same_px_transform(current_pose, raw_new_pose.getNormalized()))
                rb->setGlobalPose(raw_new_pose, false);
            inc_pose_dirty = false;
        }
    };

    bool any_changed = false;
    bool solid_changed = false;
    bool trigger_changed = false;
    bool any_unchanged_solid = false;
    bool any_geom_changed = false;
    uint64_t changed_solid_mask = 0;
    uint64_t changed_geom_mask = 0;
    std::vector<uint8_t> changed_solid_flags;
    if (batch_mass && count > 64) changed_solid_flags.assign(count, 0);
    for (PxU32 i = 0; i < count; ++i) {
        const auto& part = shapes[i];
        if (use_dirty_mask && !((dirty_shape_mask >> i) & 1ull)) {
            if (!part.trigger) any_unchanged_solid = true;
            if (use_inc_mass && inc_mass_ready && !inc_mass_fallback && mass_prefix_len == i) {
                mass_prefix.add(mass_terms[i]);
                ++mass_prefix_len;
            }
            continue;
        }
        PxTransform next = px(part.local);
        if (std::holds_alternative<Capsule>(part.shape)) {
            next.q = next.q * PxQuat(PxHalfPi, PxVec3(0, 0, 1));
        }
        const PxTransform old_local =
            (use_inc_mass && all_old_locals_loaded) ? locals_buf[i] : px_shapes[i]->getLocalPose();
        if (use_inc_mass && !all_old_locals_loaded) locals_buf[i] = old_local;
        const PxTransform next_norm = next.getNormalized();
        const bool pose_changed = !Impl::same_px_transform(old_local, next_norm);
        bool geom_changed = false;
        PxGeometryHolder old_gh;
        if (update_geometry) {
            old_gh = px_shapes[i]->getGeometry();
            geom_changed = !same_px_geometry(old_gh, next_geoms[i].value);
        }
        // NpShape::setLocalPose() stores next.getNormalized(), so compare against the
        // normalized transform to avoid 1-ULP false positives on unchanged capsule/rotated shapes.
        if (!pose_changed && !geom_changed) {
            if (!part.trigger) any_unchanged_solid = true;
            if (use_inc_mass && inc_mass_ready && !inc_mass_fallback && mass_prefix_len == i) {
                mass_prefix.add(mass_terms[i]);
                ++mass_prefix_len;
            }
            continue;
        }
        if (use_inc_mass) {
            if (!part.trigger) {
                if (!inc_mass_ready) init_inc_mass(i);
            } else {
                ensure_inc_pose();
            }
        }
        if (!part.trigger && may_have_sleeping_others &&
            px_shapes[i]->getFlags().isSet(PxShapeFlag::eSIMULATION_SHAPE)) {
            const PxFilterData mfd = px_shapes[i]->getSimulationFilterData();
            if (mfd.word0 && mfd.word1) {
                const PxGeometryHolder& gh_old = update_geometry ? old_gh : px_shapes[i]->getGeometry();
                const PxGeometryHolder& gh_new = geom_changed ? next_geoms[i].value : gh_old;
                push_wake_shape(fast_world_bounds(gh_old, old_actor_pose * old_local),
                                fast_world_bounds(gh_new, new_actor_pose * next_norm), mfd, part.collider, i);
            }
        }
        if (geom_changed) {
            px_shapes[i]->setGeometry(next_geoms[i].value.any());
            any_geom_changed = true;
        }
        if (pose_changed) px_shapes[i]->setLocalPose(next);
        ++impl_->shape_pose_update_count;
        any_changed = true;
        if (part.trigger) {
            trigger_changed = true;
        } else {
            solid_changed = true;
            if (batch_mass) {
                locals_buf[i] = next_norm;
                if (count <= 64) {
                    changed_solid_mask |= (uint64_t(1) << i);
                    if (geom_changed) changed_geom_mask |= (uint64_t(1) << i);
                } else {
                    changed_solid_flags[i] = geom_changed ? 2u : 1u;
                }
            }
        }
        if (use_inc_mass) {
            bool solved = !inc_mass_fallback;
            if (solved && !part.trigger && mass_terms[i].sim) {
                PxVec3 com;
                PxQuat orient;
                PxVec3 diag;
                if (!geom_changed && mass_terms[i].has_local_diag) {
                    mass_term_transform_diag(mass_terms[i].local_diag_I, mass_terms[i].mMass, next_norm,
                                             mass_terms[i].mI, mass_terms[i].mG);
                    solved = true;
                } else {
                    solved = compute_shape_mass_term(px_shapes[i], next_norm, mass_terms[i]);
                }
                if (solved) {
                    ++impl_->mass_solve_count;
                    solved = solve_compound_mass_from_prefix(mass_prefix, mass_terms + i, count - i,
                                                             d.mass, com, orient, diag);
                }
                if (solved) {
                    raw_b2a = PxTransform(com, orient);
                    const PxTransform p = raw_b2a.getNormalized();
                    const PxTransform b2w = cur_actor_pose * p;
                    cur_b2a = p;
                    cur_actor_pose = b2w * cur_b2a.getInverse();
                    last_diag = diag;
                    inc_mass_dirty = true;
                }
            } else if (solved) {
                // Trigger shape: mass frame (com, orient) is unchanged, so cur_b2a is already
                // PxTransform(com, orient).getNormalized(). Apply the identical setCMassLocalPose
                // body2World round-trip without re-normalizing cur_b2a or solving inertia.
                const PxTransform b2w = cur_actor_pose * cur_b2a;
                cur_actor_pose = b2w * cur_b2a.getInverse();
            }
            if (solved) {
                if (inc_mass_ready && mass_prefix_len == i) {
                    mass_prefix.add(mass_terms[i]);
                    ++mass_prefix_len;
                }
                PxTransform world = cur_actor_pose * cur_b2a;
                if (d.constraints & freeze_position) {
                    const PxVec3 center = new_actor_pose.transform(cur_b2a.p);
                    if (d.constraints & 2) world.p.x = center.x;
                    if (d.constraints & 4) world.p.y = center.y;
                    if (d.constraints & 8) world.p.z = center.z;
                }
                raw_new_pose = world * cur_b2a.getInverse();
                const PxTransform norm_new_pose = raw_new_pose.getNormalized();
                const PxTransform b2w = norm_new_pose * cur_b2a;
                cur_actor_pose = b2w * cur_b2a.getInverse();
                inc_pose_dirty = true;
            } else {
                if (self_da) self_da->mass_terms_valid = false;
                inc_mass_fallback = true;
                flush_inc_mass();
                ++impl_->mass_solve_count;
                if (!PxRigidBodyExt::setMassAndUpdateInertia(*rb, d.mass)) return false;
                const PxTransform mass = rb->getCMassLocalPose();
                PxTransform world = rb->getGlobalPose() * mass;
                if (d.constraints & freeze_position) {
                    const PxVec3 center = new_actor_pose.transform(mass.p);
                    if (d.constraints & 2) world.p.x = center.x;
                    if (d.constraints & 4) world.p.y = center.y;
                    if (d.constraints & 8) world.p.z = center.z;
                }
                rb->setGlobalPose(world * mass.getInverse(), false);
            }
        }
    }
    if (!any_changed) return true;
    if (batch_mass) {
        if (solid_changed) {
            bool terms_ok = true;
            if (self_da && self_da->mass_terms_valid && self_da->cached_mass_terms.size() == count) {
                mass_terms = self_da->cached_mass_terms.data();
                for (PxU32 j = 0; j < count; ++j) {
                    const bool j_changed = (count <= 64) ? (((changed_solid_mask >> j) & 1ull) != 0)
                                                         : (changed_solid_flags[j] != 0);
                    if (!j_changed) continue;
                    const bool j_geom = (count <= 64) ? (((changed_geom_mask >> j) & 1ull) != 0)
                                                      : (changed_solid_flags[j] == 2u);
                    if (!j_geom && mass_terms[j].sim && mass_terms[j].has_local_diag) {
                        mass_term_transform_diag(mass_terms[j].local_diag_I, mass_terms[j].mMass, locals_buf[j],
                                                 mass_terms[j].mI, mass_terms[j].mG);
                    } else if (!compute_shape_mass_term(px_shapes[j], locals_buf[j], mass_terms[j])) {
                        terms_ok = false;
                        break;
                    }
                }
            } else {
                if (self_da) {
                    self_da->cached_mass_terms.resize(count);
                    mass_terms = self_da->cached_mass_terms.data();
                } else if (count > 16) {
                    heap_terms.resize(count);
                    mass_terms = heap_terms.data();
                } else {
                    mass_terms = stack_terms;
                }
                for (PxU32 j = 0; j < count; ++j) {
                    const bool j_changed = (count <= 64) ? (((changed_solid_mask >> j) & 1ull) != 0)
                                                         : (changed_solid_flags[j] != 0);
                    const PxTransform lp = j_changed ? locals_buf[j] : px_shapes[j]->getLocalPose();
                    if (!compute_shape_mass_term(px_shapes[j], lp, mass_terms[j])) {
                        terms_ok = false;
                        break;
                    }
                }
                if (self_da) self_da->mass_terms_valid = terms_ok;
            }
            PxVec3 com;
            PxQuat orient;
            PxVec3 diag;
            ++impl_->mass_solve_count;
            if (terms_ok &&
                solve_compound_mass_from_prefix(CompoundMassPrefix{}, mass_terms, count, d.mass, com, orient, diag)) {
                rb->setMass(d.mass);
                rb->setMassSpaceInertiaTensor(diag);
                rb->setCMassLocalPose(PxTransform(com, orient));
            } else {
                if (self_da) self_da->mass_terms_valid = false;
                if (!PxRigidBodyExt::setMassAndUpdateInertia(*rb, d.mass)) return false;
            }
            // Restore the normalized pre-edit actor pose once after updating the mass frame so
            // repeated local collider edits without a simulation step cannot accumulate
            // quaternion magnitude drift inside PhysX's body2World * cMassLocalPose^-1 round-trip.
            rb->setGlobalPose(current_pose.getNormalized(), false);
        }
    } else if (use_inc_mass) {
        flush_inc_mass();
        if (inc_mass_fallback && self_da) self_da->mass_terms_valid = false;
    } else if (is_kinematic && self_da) {
        self_da->mass_terms_valid = false;
    }
    impl_->invalidate_dynamic_actor(rb, trigger_changed, true, any_geom_changed);
    if (solid_changed && !is_kinematic && has_solid && (d.constraints & Dynamics::freeze_rotation))
        rb->setMassSpaceInertiaTensor(px(d.unlocked_rotation(vec(rb->getMassSpaceInertiaTensor()))));
    if (solid_changed) {
        if (solid_changed_out) *solid_changed_out = true;
        if (!is_kinematic) {
            if (self_da) self_da->mass_properties_stale = false;
            rb->wakeUp();
        } else if (self_da) {
            self_da->mass_properties_stale = true;
        }
    }
    // If any local solid moved, OR the parent actor pose shifted while unchanged solid shapes exist
    // (e.g. mixed compound where the parent moves and only a trigger changes locally), wake eligible
    // sleeping contact partners against pre-sync and post-sync world bounds.
    if (may_have_sleeping_others && (solid_changed || (actor_pose_moved && any_unchanged_solid))) {
        if (actor_pose_moved && any_unchanged_solid) {
            const size_t initial_wake_len = heap_wake.empty() ? size_t(wake_count) : heap_wake.size();
            for (PxU32 i = 0; i < count; ++i) {
                const auto& part = shapes[i];
                if (part.trigger || !px_shapes[i]->getFlags().isSet(PxShapeFlag::eSIMULATION_SHAPE)) continue;
                const PxFilterData mfd = px_shapes[i]->getSimulationFilterData();
                if (!mfd.word0 || !mfd.word1) continue;
                const WakeShape* wp = heap_wake.empty() ? stack_wake : heap_wake.data();
                bool already = false;
                for (size_t wi = 0; wi < initial_wake_len; ++wi) {
                    if (wp[wi].shape_idx == i) {
                        already = true;
                        break;
                    }
                }
                if (already) continue;
                const PxTransform local = px_shapes[i]->getLocalPose();
                const PxGeometryHolder gh = px_shapes[i]->getGeometry();
                push_wake_shape(fast_world_bounds(gh, old_actor_pose * local),
                                fast_world_bounds(gh, new_actor_pose * local), mfd, part.collider, i);
            }
        }
        const WakeShape* wake_ptr = heap_wake.empty() ? stack_wake : heap_wake.data();
        const size_t wake_len = heap_wake.empty() ? size_t(wake_count) : heap_wake.size();
        if (wake_len > 0) {
            uint32_t moved_layers = 0;
            uint32_t moved_masks = 0;
            for (size_t wi = 0; wi < wake_len; ++wi) {
                moved_layers |= wake_ptr[wi].filter.word0;
                moved_masks |= wake_ptr[wi].filter.word1;
            }
            PxShape* cand_stack[16];
            std::vector<PxShape*> cand_heap;
            // PxShape::setLocalPose() does not automatically wake sleeping contact partners.
            // Wake only sleeping non-kinematic dynamic actors with at least one eligible solid
            // simulation shape (detectCollisions enabled, layer-matrix colliding, not ignored)
            // overlapping a moved solid shape's pre-sync or post-sync padded world AABB.
            for (auto* other : impl_->simulated_dynamics()) {
                if (other == rb) continue;
                if (!other->isSleeping()) continue;
                const PxU32 cand_count = other->getNbShapes();
                if (cand_count == 0) continue;
                const PxBounds3 ob = other->getWorldBounds(1.0f);
                bool actor_overlaps = false;
                for (size_t wi = 0; wi < wake_len; ++wi) {
                    if (ob.intersects(wake_ptr[wi].old_bounds) || ob.intersects(wake_ptr[wi].new_bounds)) {
                        actor_overlaps = true;
                        break;
                    }
                }
                if (!actor_overlaps) continue;
                PxShape** cand_shapes = cand_stack;
                if (cand_count > 16) {
                    cand_heap.resize(cand_count);
                    cand_shapes = cand_heap.data();
                }
                if (other->getShapes(cand_shapes, cand_count) != cand_count) continue;
                bool should_wake = false;
                for (PxU32 ci = 0; ci < cand_count && !should_wake; ++ci) {
                    PxShape* cshape = cand_shapes[ci];
                    if (!cshape || !cshape->getFlags().isSet(PxShapeFlag::eSIMULATION_SHAPE)) continue;
                    const PxFilterData cfd = cshape->getSimulationFilterData();
                    // detectCollisions == false clears word0 to 0.
                    if (!cfd.word0 || !cfd.word1) continue;
                    if ((cfd.word0 & moved_masks) == 0 || (cfd.word1 & moved_layers) == 0) continue;
                    const uint32_t ccol = collider_id(*cshape);
                    const PxBounds3 cb = PxShapeExt::getWorldBounds(*cshape, *other, 1.0f);
                    for (size_t wi = 0; wi < wake_len; ++wi) {
                        const auto& w = wake_ptr[wi];
                        if (!shapes_collide(w.filter, w.collider, cfd, ccol, impl_->ignored)) continue;
                        if (cb.intersects(w.old_bounds) || cb.intersects(w.new_bounds)) {
                            should_wake = true;
                            break;
                        }
                    }
                }
                if (should_wake) other->wakeUp();
            }
        }
    }
    if (solid_changed || (actor_pose_moved && any_unchanged_solid)) {
        if (self_da) self_da->last_sim_pose = new_actor_pose;
    }
    return true;
}

void Scene::set_detect_collisions(BodyId id, bool enabled) {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return;
    auto* rb = it->second->is<PxRigidDynamic>();
    if (!rb) return;
    const auto count = rb->getNbShapes();
    impl_->track_actor_query_layers(*rb, -1);
    for (PxU32 i = 0; i < count; ++i) {
        PxShape* shape = nullptr;
        if (!rb->getShapes(&shape, 1, i)) continue;
        // Refilter existing contacts while retaining the simulation shapes used for inertia.
        // Query words 0 and 1 store the original layer bit for solids and triggers respectively.
        const auto query = shape->getQueryFilterData();
        auto filter = shape->getSimulationFilterData();
        filter.word0 = enabled ? query.word0 | query.word1 : 0;
        shape->setSimulationFilterData(filter);
        shape->setFlag(PxShapeFlag::eSCENE_QUERY_SHAPE, enabled);
    }
    impl_->track_actor_query_layers(*rb, +1);
    impl_->invalidate_dynamic_actor(rb);
    uint32_t didx = 0;
    if (impl_->dyn_index_map.find(id, didx) && didx < impl_->dynamic_actors.size())
        impl_->dynamic_actors[didx].mass_terms_valid = false;
}

bool Scene::set_pose(BodyId id, Pose pose) {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end() || !it->second->is<PxRigidDynamic>() || !px(pose).isValid()) return false;
    it->second->setGlobalPose(px(pose));
    ++impl_->dynamic_pose_writes;
    impl_->note_sim_pose_dirty(id);
    impl_->mark_dynamic_moved(id);
    return true;
}

bool Scene::set_static_pose(BodyId id, Pose pose) {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return false;
    auto* st = it->second->is<PxRigidStatic>();
    if (!st) return false;
    const PxTransform next = px(pose);
    if (!next.isValid()) return false;
    if (Impl::same_px_transform(st->getGlobalPose(), next)) return true;
    st->setGlobalPose(next);
    impl_->note_static_dirty(id, false);
    if (!impl_->static_trigger_actors.empty()) impl_->mark_static_trigger_dirty(id, false);
    return true;
}

StaticHandle Scene::static_handle(BodyId id) const {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return {};
    return {it->second->is<PxRigidStatic>()};
}

bool Scene::set_static_pose_fast(StaticHandle handle, BodyId id, Pose pose, bool is_trigger) {
    auto* st = static_cast<PxRigidStatic*>(handle.ptr);
    if (!st) return false;
    const PxTransform next = px(pose);
    if (!next.isValid()) return false;
    if (Impl::same_px_transform(st->getGlobalPose(), next)) return true;
    st->setGlobalPose(next);
    impl_->note_static_dirty(id, false);
    if (is_trigger) impl_->mark_static_trigger_dirty(id, false);
    return true;
}

DynamicHandle Scene::dynamic_handle(BodyId id) const {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return {};
    return {it->second->is<PxRigidDynamic>()};
}

bool Scene::set_pose_fast(DynamicHandle handle, Pose pose, bool autowake) {
    auto* rb = static_cast<PxRigidDynamic*>(handle.ptr);
    if (!rb || !px(pose).isValid()) return false;
    rb->setGlobalPose(px(pose), autowake);
    ++impl_->dynamic_pose_writes;
    const BodyId id = body_id(*rb);
    impl_->note_sim_pose_dirty(id);
    impl_->mark_dynamic_moved(id);
    return true;
}

Pose Scene::pose_fast(DynamicHandle handle) const {
    const auto* rb = static_cast<const PxRigidDynamic*>(handle.ptr);
    const auto p = rb->getGlobalPose();
    return {vec(p.p), {p.q.x, p.q.y, p.q.z, p.q.w}};
}

Velocity Scene::velocity_fast(DynamicHandle handle) const {
    const auto* rb = static_cast<const PxRigidDynamic*>(handle.ptr);
    return {vec(rb->getLinearVelocity()), vec(rb->getAngularVelocity())};
}

bool Scene::sleeping_fast(DynamicHandle handle) const {
    auto* rb = static_cast<const PxRigidDynamic*>(handle.ptr);
    return rb && rb->isSleeping();
}

std::optional<Velocity> Scene::velocity(BodyId id) const {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return {};
    auto* rb = it->second->is<PxRigidDynamic>();
    if (!rb) return {};
    return Velocity{vec(rb->getLinearVelocity()), vec(rb->getAngularVelocity())};
}

std::optional<MassProperties> Scene::mass_properties(BodyId id) const {
    auto it = impl_->actors.find(id);
    if (it == impl_->actors.end()) return {};
    auto* rb = it->second->is<PxRigidDynamic>();
    if (!rb) return {};
    if (!impl_->refresh_mass_if_needed(id, *rb)) return {};
    const auto pose = rb->getCMassLocalPose();
    return MassProperties{vec(pose.p), vec(rb->getMassSpaceInertiaTensor()),
                          {pose.q.x, pose.q.y, pose.q.z, pose.q.w}};
}

Quaternion Scene::inertia_rotation(BodyId id) const {
    auto* rb = impl_->moving(id, false);
    if (!rb) return {0, 0, 0, 1};
    const auto q = rb->getCMassLocalPose().q;
    return {q.x, q.y, q.z, q.w};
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

bool Scene::accumulate(BodyId id, Forces& forces, ForceMode mode, Vector3 force, Vector3 torque,
                       const Vector3* position) const {
    auto* rb = impl_->moving(id, false);
    if (!rb) return false;
    auto f = px(force), t = px(torque);
    const bool independent = mode == ForceMode::Acceleration || mode == ForceMode::VelocityChange;
    if (!independent && mode != ForceMode::Force && mode != ForceMode::Impulse) return false;
    if (position) {
        // Unity converts mass-independent point forces to equivalent forces/impulses.
        // Their moment still acts through the inertia tensor, unlike a direct angular acceleration.
        if (independent) f *= rb->getMass();
        const auto center = rb->getGlobalPose().transform(rb->getCMassLocalPose().p);
        t = (px(*position) - center).cross(f);
    }
    if (!f.isFinite() || !t.isFinite() || (f.isZero() && t.isZero())) return false;
    PxVec3 linear = f, angular = t;
    if (position || !independent)
        PxRigidBodyExt::computeVelocityDeltaFromImpulse(*rb, f, t, linear, angular);
    auto& sum = mode == ForceMode::Force || mode == ForceMode::Acceleration
                    ? forces.acceleration : forces.velocity_change;
    linear += px(sum.linear);
    angular += px(sum.angular);
    if (!linear.isFinite() || !angular.isFinite()) return false;
    sum = {vec(linear), vec(angular)};
    forces.pending = true;
    return true;
}

bool Scene::accumulate_explosion(BodyId id, Forces& forces, float explosion_force, Vector3 explosion_position,
                                 float explosion_radius, float upwards_modifier, ForceMode mode) const {
    auto* rb = impl_->moving(id, false);
    const PxVec3 origin = px(explosion_position);
    if (!rb || !std::isfinite(explosion_force) || !origin.isFinite() ||
        !std::isfinite(explosion_radius) || !std::isfinite(upwards_modifier))
        return false;

    const PxTransform actor_pose = rb->getGlobalPose();
    const PxVec3 world_com = actor_pose.transform(rb->getCMassLocalPose().p);
    const PxU32 shape_count = rb->getNbShapes();
    PxShape* stack_shapes[16];
    std::vector<PxShape*> heap_shapes;
    PxShape** shapes = stack_shapes;
    if (shape_count > 16) {
        heap_shapes.resize(shape_count);
        shapes = heap_shapes.data();
    }
    if (shape_count > 0) rb->getShapes(shapes, shape_count);

    auto closest_on_body = [&](const PxVec3& query) -> PxVec3 {
        bool found = false;
        float best_d2 = std::numeric_limits<float>::infinity();
        PxVec3 best_p = world_com;
        for (PxU32 i = 0; i < shape_count; ++i) {
            PxShape* s = shapes[i];
            if (!s || !s->getFlags().isSet(PxShapeFlag::eSIMULATION_SHAPE)) continue;
            const auto gh = s->getGeometry();
            if (gh.getType() == PxGeometryType::eTRIANGLEMESH) continue;
            PxVec3 p = query;
            const float d2 = PxGeometryQuery::pointDistance(query, gh.any(), actor_pose * s->getLocalPose(), &p);
            if (d2 == 0.0f) return query;
            if (d2 > 0.f && d2 < best_d2) {
                best_d2 = d2;
                best_p = p;
                found = true;
            }
        }
        return found ? best_p : world_com;
    };

    const PxVec3 closest = closest_on_body(origin);
    const float dist = (closest - origin).magnitude();
    float falloff = 1.0f;
    if (explosion_radius > 0.0f) {
        if (dist >= explosion_radius) return false;
        falloff = 1.0f - dist / explosion_radius;
    }

    PxVec3 force_origin = origin;
    PxVec3 apply_point = closest;
    if (upwards_modifier != 0.0f) {
        force_origin.y -= upwards_modifier;
        apply_point = closest_on_body(force_origin);
    }

    PxVec3 delta = apply_point - force_origin;
    float len = delta.magnitude();
    if (len <= 1e-6f) {
        delta = world_com - force_origin;
        len = delta.magnitude();
    }
    PxVec3 dir;
    if (len > 1e-6f) dir = delta / len;
    else if (upwards_modifier != 0.0f) dir = PxVec3(0.0f, upwards_modifier > 0.0f ? 1.0f : -1.0f, 0.0f);
    else return false;

    const Vector3 f = vec(dir * (explosion_force * falloff));
    const Vector3 pt = vec(apply_point);
    return accumulate(id, forces, mode, f, {}, &pt);
}

void Scene::apply(BodyId id, const Forces& forces) {
    auto* rb = impl_->moving(id, false);
    if (!rb) return;
    auto submit = [rb](const Velocity& v, PxForceMode::Enum mode) {
        if (!px(v.linear).isZero()) rb->addForce(px(v.linear), mode);
        if (!px(v.angular).isZero()) rb->addTorque(px(v.angular), mode);
    };
    submit(forces.acceleration, PxForceMode::eACCELERATION);
    submit(forces.velocity_change, PxForceMode::eVELOCITY_CHANGE);
}

bool Scene::sleeping(BodyId id) const {
    auto it = impl_->actors.find(id);
    auto* rb = it == impl_->actors.end() ? nullptr : it->second->is<PxRigidDynamic>();
    return rb && rb->isSleeping();
}

void Scene::set_sleeping(BodyId id, bool sleep) {
    if (auto* rb = impl_->moving(id, false)) {
        if (sleep) rb->putToSleep();
        else rb->wakeUp();
    }
}

bool Scene::move_kinematic(BodyId id, Pose target) {
    auto* rb = impl_->moving(id, true);
    if (!rb || !px(target).isValid()) return false;
    if (!impl_->refresh_mass_if_needed(id, *rb)) return false;
    rb->setKinematicTarget(px(target));
    impl_->kinematic_target_pending = true;
    impl_->note_sim_pose_dirty(id);
    impl_->mark_dynamic_moved(id);
    return true;
}

bool Scene::set_gravity(Vector3 gravity) {
    if (!px(gravity).isFinite()) return false;
    impl_->scene->setGravity(px(gravity));
    return true;
}

bool Scene::set_bounce_threshold(float threshold) {
    if (!std::isfinite(threshold) || threshold < 0) return false;
    impl_->scene->setBounceThresholdVelocity(threshold);
    return true;
}

void Scene::set_ignore_collision(uint32_t a, uint32_t b, bool ignore) {
    auto& w = *impl_;
    if (!w.ignored.set(a, b, ignore)) return;
    w.pairs_current = false;
    w.refresh_collider_filter(a);
    w.refresh_collider_filter(b);
    for (auto& [_, centry] : w.controllers) {
        centry.controller->invalidateCache();
        centry.st_cache_valid = false;
    }
}

bool Scene::is_collision_ignored(uint32_t a, uint32_t b) const {
    return impl_->ignored.is_ignored(a, b);
}

void Scene::clear_ignored_collisions(uint32_t collider) {
    auto& w = *impl_;
    std::vector<uint32_t> partners;
    if (!w.ignored.clear_for(collider, partners)) return;
    w.pairs_current = false;
    w.refresh_collider_filter(collider);
    for (uint32_t p : partners) w.refresh_collider_filter(p);
    for (auto& [_, centry] : w.controllers) {
        centry.controller->invalidateCache();
        centry.st_cache_valid = false;
    }
}

bool Scene::step_begin(float seconds) {
    if (impl_->async_step_in_flight || impl_->dispatcher.pool.worker_count() == 0) return false;
    if (!(seconds > 0) || !std::isfinite(seconds)) return false;
    impl_->invalidate_casts();
    impl_->contacts.reports.clear();
    impl_->step_active_ids.clear();
    ++impl_->parallel_step_count;
    impl_->async_waiter.pool = &impl_->dispatcher.pool;
    impl_->dispatcher.inline_step = false;
    impl_->dispatcher.pool.begin_step();
    impl_->async_waiter.setContinuation(*impl_->scene->getTaskManager(), nullptr);
    impl_->scene->simulate(seconds, &impl_->async_waiter);
    impl_->async_waiter.removeReference();
    impl_->async_step_in_flight = true;
    return true;
}

bool Scene::step_finish() {
    if (!impl_->async_step_in_flight) return false;
    impl_->dispatcher.pool.help_until_step_done();
    impl_->async_step_in_flight = false;
    return impl_->finish_step_results();
}

bool Scene::step_in_flight() const { return impl_->async_step_in_flight; }

bool Scene::step(float seconds) {
    if (impl_->async_step_in_flight) {
        if (!step_finish()) return false;
    }
    impl_->invalidate_casts();
    impl_->contacts.reports.clear();
    impl_->step_active_ids.clear();
    if (!(seconds > 0) || !std::isfinite(seconds)) return false;
    bool use_parallel = false;
    if (impl_->dispatcher.pool.worker_count() > 0 &&
        impl_->non_kinematic_dynamic_count >= Impl::kParallelDynamicThreshold) {
        uint32_t awake_dynamics = 0;
        for (const auto* dy : impl_->simulated_dynamics()) {
            if (!dy->isSleeping()) {
                if (++awake_dynamics >= Impl::kParallelDynamicThreshold) {
                    use_parallel = true;
                    break;
                }
            }
        }
    }
    if (use_parallel) {
        ++impl_->parallel_step_count;
        StepWaiter waiter;
        waiter.pool = &impl_->dispatcher.pool;
        impl_->dispatcher.inline_step = false;
        impl_->dispatcher.pool.begin_step();
        waiter.setContinuation(*impl_->scene->getTaskManager(), nullptr);
        impl_->scene->simulate(seconds, &waiter);
        waiter.removeReference();
        impl_->dispatcher.pool.help_until_step_done();
    } else {
        ++impl_->inline_step_count;
        impl_->dispatcher.inline_step = true;
        impl_->scene->simulate(seconds);
        impl_->dispatcher.inline_step = false;
    }
    return impl_->finish_step_results();
}

std::vector<ContactReport> Scene::take_contacts() { return std::move(impl_->contacts.reports); }

void Scene::take_contacts(std::vector<ContactReport>& out) {
    out.clear();
    out.swap(impl_->contacts.reports);
}

bool Scene::has_body(BodyId id) const { return impl_->actors.count(id) != 0; }

void Scene::set_parallel_dispatch(ParallelDispatch dispatch, uint32_t worker_count) {
    impl_->parallel_dispatch = (dispatch && worker_count > 0) ? dispatch : nullptr;
    impl_->parallel_workers = impl_->parallel_dispatch ? worker_count : 0;
}

void Scene::set_force_parallel_triggers_for_test(bool force) {
    impl_->force_parallel_triggers_for_test = force;
}

uint64_t Scene::parallel_trigger_dispatches_for_test() const {
    return impl_->parallel_trigger_dispatches;
}

uint64_t Scene::sq_flushes_before_parallel_for_test() const {
    return impl_->sq_flushes_before_parallel;
}

// Thread-safe per-actor metadata refresh (uses local shape buffer and mutates only `da`).
void Scene::Impl::ensure_dyn_meta(DynamicActorCache& da) {
    if (da.meta_shape_epoch == da.shape_epoch) return;
    PxBounds3 solid_local_bounds = PxBounds3::empty();
    PxBounds3 all_local_bounds = PxBounds3::empty();
    if (da.meta_struct_epoch == da.struct_epoch) {
        // In-place pose/geometry update from set_shape_local_poses(): shape pointers, filters,
        // flags and collider IDs are unchanged, avoiding getShapes()/filter queries/reallocation.
        const bool check_geom = da.meta_geom_dirty;
        for (auto& sm : da.shape_meta) {
            const PxTransform lp = sm.shape->getLocalPose();
            bool changed = !Impl::same_px_transform(sm.local_pose, lp);
            if (check_geom) {
                sm.geom = sm.shape->getGeometry();
                sm.is_tri = sm.geom.getType() == PxGeometryType::eTRIANGLEMESH;
                sm.center_inside = is_center_inside_geom(sm.geom.getType());
                changed = true;
            }
            if (changed) {
                sm.local_pose = lp;
                sm.local_bounds = fast_world_bounds(sm.geom, lp);
                const PxVec3 lc = sm.local_bounds.getCenter();
                sm.local_sphere_center = lc;
                sm.local_sphere_radius = sm.local_bounds.getExtents().magnitude();
                const bool lq_ident = lp.q.x == 0.f && lp.q.y == 0.f && lp.q.z == 0.f &&
                                      (lp.q.w == 1.f || lp.q.w == -1.f);
                sm.local_rot_ident = lq_ident;
                sm.local_pose_ident = lq_ident && lp.p.x == 0.f && lp.p.y == 0.f && lp.p.z == 0.f;
                sm.local_center_zero = lc.x == 0.f && lc.y == 0.f && lc.z == 0.f;
            }
            if (sm.is_solid && !sm.is_tri) solid_local_bounds.include(sm.local_bounds);
            all_local_bounds.include(sm.local_bounds);
        }
        da.meta_geom_dirty = false;
    } else {
        da.shape_meta.clear();
        da.solid_layer_union = 0;
        da.solid_mask_union = 0;
        da.all_layer_union = 0;
        da.all_mask_union = 0;
        da.query_solid_union = 0;
        da.query_trigger_union = 0;
        da.has_query_only_shapes = false;
        da.solid_any_trigger_listen = false;
        da.all_any_trigger_listen = false;
        const PxU32 n = da.actor->getNbShapes();
        if (n > 0) {
            PxShape* local_stack[32];
            std::vector<PxShape*> local_heap;
            PxShape** shapes_ptr = local_stack;
            if (n > 32) {
                local_heap.resize(n);
                shapes_ptr = local_heap.data();
            }
            da.actor->getShapes(shapes_ptr, n);
            da.shape_meta.reserve(n);
            for (PxU32 i = 0; i < n; ++i) {
                PxShape* shape = shapes_ptr[i];
                if (!shape->getFlags().isSet(PxShapeFlag::eSCENE_QUERY_SHAPE)) continue;
                const auto qfd = shape->getQueryFilterData();
                if (!(qfd.word0 | qfd.word1)) continue;
                const auto sim = shape->getSimulationFilterData();
                if (!sim.word0 || !sim.word1) {
                    da.has_query_only_shapes = true;
                    continue;
                }
                const auto gh = shape->getGeometry();
                const PxTransform lp = shape->getLocalPose();
                const PxBounds3 lb = fast_world_bounds(gh, lp);
                const PxVec3 lc = lb.getCenter();
                const float lr = lb.getExtents().magnitude();
                const bool is_solid = qfd.word0 != 0;
                const bool is_tri = gh.getType() == PxGeometryType::eTRIANGLEMESH;
                const bool center_in = is_center_inside_geom(gh.getType());
                const bool lq_ident = lp.q.x == 0.f && lp.q.y == 0.f && lp.q.z == 0.f &&
                                      (lp.q.w == 1.f || lp.q.w == -1.f);
                const bool lp_ident = lq_ident && lp.p.x == 0.f && lp.p.y == 0.f && lp.p.z == 0.f;
                const bool lc_zero = lc.x == 0.f && lc.y == 0.f && lc.z == 0.f;
                const bool trig_listen = (sim.word2 & kFilterTriggerListen) != 0;
                if (is_solid && !is_tri) {
                    da.solid_layer_union |= sim.word0;
                    da.solid_mask_union |= sim.word1;
                    da.solid_any_trigger_listen |= trig_listen;
                    solid_local_bounds.include(lb);
                }
                da.all_layer_union |= sim.word0;
                da.all_mask_union |= sim.word1;
                da.query_solid_union |= qfd.word0;
                da.query_trigger_union |= qfd.word1;
                da.all_any_trigger_listen |= trig_listen;
                all_local_bounds.include(lb);
                da.shape_meta.push_back(
                    {shape, gh, lp, lb, lc, lr, sim, qfd.word0, qfd.word1, collider_id(*shape), is_solid, is_tri,
                     center_in, lp_ident, lq_ident, lc_zero, trig_listen});
            }
        }
        da.meta_struct_epoch = da.struct_epoch;
        da.meta_geom_dirty = false;
    }
    if (!solid_local_bounds.isEmpty()) {
        da.solid_sphere_center = solid_local_bounds.getCenter();
        da.solid_sphere_radius = solid_local_bounds.getExtents().magnitude();
        da.solid_center_zero = da.solid_sphere_center.x == 0.f && da.solid_sphere_center.y == 0.f &&
                               da.solid_sphere_center.z == 0.f;
    } else {
        da.solid_sphere_radius = -1.f;
        da.solid_center_zero = false;
    }
    if (!all_local_bounds.isEmpty()) {
        da.all_sphere_center = all_local_bounds.getCenter();
        da.all_sphere_radius = all_local_bounds.getExtents().magnitude();
        da.all_center_zero = da.all_sphere_center.x == 0.f && da.all_sphere_center.y == 0.f &&
                             da.all_sphere_center.z == 0.f;
    } else {
        da.all_sphere_radius = -1.f;
        da.all_center_zero = false;
    }
    da.meta_shape_epoch = da.shape_epoch;
}

bool Scene::Impl::try_direct_dynamic_sweep(const PxGeometry& geometry, const PxTransform& transform,
                                           const PxVec3& dir, float distance, QueryMask mask,
                                           InitialOverlap initial, PxHitFlags hit_flags,
                                           std::optional<Hit>& out_hit) const {
    static constexpr size_t kDirectDynSweepActorLimit = 64;
    static constexpr float kRaySurfaceOffset = 10.0f;  // PhysX GU_RAY_SURFACE_OFFSET (GuIntersectionRay.h:36)
    if (initial != InitialOverlap::Exclude || geometry.getType() != PxGeometryType::eBOX ||
        dynamic_actors.size() > kDirectDynSweepActorLimit ||
        !(distance > 0.f) || distance > kDirectSweepMaxDist ||
        !transform.p.isFinite() || !dir.isFinite() ||
        (!is_identity_quat(transform.q) && std::abs(transform.q.w) >= 0.999999f)) {
        return false;
    }
    // Preflight all dynamic actors before returning any direct result so a later actor with
    // query-only shapes (collision_mask == 0) always triggers a clean PxScene::sweep fallback.
    for (auto& da : dynamic_actors) {
        ensure_dyn_meta(da);
        if (da.has_query_only_shapes) return false;
    }

    const auto& box_geom = static_cast<const PxBoxGeometry&>(geometry);
    const PxGeometryHolder qgh(geometry);
    const PxBounds3 start_bounds = fast_world_bounds(qgh, transform);
    if (!start_bounds.isFinite()) return false;
    // Match PhysX GuBounds.cpp:527-543 (ShapeData::mPrunerInflatedAABB): inflate rotated geometric
    // extents by SQ_PRUNER_INFLATION (1.01f) BEFORE adding/subtracting world translation.
    const PxBounds3 q_inflated_bounds = PxGeometryQuery::getWorldBounds(geometry, transform, 1.01f);
    if (!q_inflated_bounds.isFinite()) return false;
    const PxVec3 q_center = q_inflated_bounds.getCenter();
    const PxVec3 q_ext = q_inflated_bounds.getExtents();
    // Conservative outer culling pad strictly dominates PhysX NpSceneQueries' 1.01f combined-extent
    // inflation and GJK 0.05*minExtent box sweep margin across all broadphase & reduced-distance stages.
    const PxVec3 q_cull_pad(q_ext.x * 0.06f + 0.01f, q_ext.y * 0.06f + 0.01f, q_ext.z * 0.06f + 0.01f);
    auto make_swept_bounds = [&](float d) -> PxBounds3 {
        const PxVec3 delta = dir * d;
        PxBounds3 b = start_bounds;
        b.include(PxBounds3(start_bounds.minimum + delta, start_bounds.maximum + delta));
        b.minimum -= q_cull_pad;
        b.maximum += q_cull_pad;
        return b;
    };
    PxBounds3 swept_bounds = make_swept_bounds(distance);
    if (!swept_bounds.isFinite()) return false;

    const bool q_aabb_box = is_identity_quat(transform.q);

    bool has_hit = false;
    bool has_tie = false;
    float best_dist = distance;
    Hit best_hit{};

    for (auto& da : dynamic_actors) {
        if (((da.query_solid_union & mask.solids) | (da.query_trigger_union & mask.triggers)) == 0) continue;
        if (da.all_sphere_radius < 0.f) continue;
        const PxTransform pose = da.actor->getGlobalPose();
        const float pose_max = pose.p.abs().maxElement();
        const float com_max = da.actor->getCMassLocalPose().p.abs().maxElement();
        const PxVec3 acenter = da.all_center_zero ? pose.p : pose.transform(da.all_sphere_center);
        const float actor_coord_err =
            (pose_max + com_max + da.all_sphere_center.abs().maxElement() + da.all_sphere_radius) * 1e-5f;
        const float actor_cull_r = da.all_sphere_radius * 1.06f + 0.01f + actor_coord_err;
        if (!sphere_intersects_bounds(acenter, actor_cull_r, swept_bounds)) continue;
        const bool single_shape = da.shape_meta.size() == 1;
        for (const auto& sm : da.shape_meta) {
            if (((sm.query_solid & mask.solids) | (sm.query_trigger & mask.triggers)) == 0) continue;
            if (!single_shape) {
                const PxVec3 scenter = sm.local_center_zero ? pose.p : pose.transform(sm.local_sphere_center);
                const float shape_coord_err =
                    (pose_max + com_max + sm.local_pose.p.abs().maxElement() + sm.local_sphere_center.abs().maxElement() +
                     sm.local_sphere_radius) *
                    1e-5f;
                const float shape_cull_r = sm.local_sphere_radius * 1.06f + 0.01f + shape_coord_err;
                if (!sphere_intersects_bounds(scenter, shape_cull_r, swept_bounds)) continue;
            }
            // Match PhysX NpSceneQueries.cpp:415 bit-for-bit using stored mBody2World / mBody2Actor.
            const PxTransform wp = exact_shape_world_pose(*sm.shape, *da.actor);
            const PxBounds3 sb = fast_world_bounds(sm.geom, wp);
            if (start_bounds.intersects(sb)) {
                const bool t_aabb_box = sm.geom.getType() == PxGeometryType::eBOX && is_identity_quat(wp.q);
                if (strict_initial_overlap(box_geom, transform, q_aabb_box, sm.geom, wp, t_aabb_box, sm.center_inside)) {
                    continue;
                }
            }
            const float cur_tie_eps = has_hit ? std::max(kDirectSweepTieEps, best_dist * 1e-6f) : 0.f;
            const float query_dist = has_hit ? std::min(distance, best_dist + cur_tie_eps) : distance;
            float tnear = 0.f, tfar = 0.f;
            const PxVec3 comb_ext = (q_ext + sb.getExtents()) * 1.01f;
            if (!clip_sweep_to_combined_bounds(comb_ext, q_center - sb.getCenter(), dir, query_dist, tnear, tfar)) {
                continue;
            }
            const bool offset_pos = tnear > kRaySurfaceOffset;
            const float offset = offset_pos ? (tnear - kRaySurfaceOffset) : 0.f;
            const PxVec3 offset_vec = offset_pos ? (dir * offset) : PxVec3(0.f);
            const PxTransform pose1_offset(wp.p - offset_vec, wp.q);
            const float clipped_dist = std::min(tfar, query_dist) - offset;
            if (!(clipped_dist > 0.f)) continue;

            PxSweepHit sweep_hit;
            if (!PxGeometryQuery::sweep(dir, clipped_dist, geometry, transform, sm.geom.any(), pose1_offset,
                                        sweep_hit, hit_flags)) {
                continue;
            }
            sweep_hit.distance += offset;
            sweep_hit.position += offset_vec;
            if (sweep_hit.hadInitialOverlap() || sweep_hit.distance > distance) continue;
            if (sweep_hit.distance <= kDirectSweepTieEps) {
                // Near-zero grazing hit: defer to PxScene::sweep for exact tie/boundary handling.
                out_hit.reset();
                return false;
            }
            if (!has_hit) {
                has_hit = true;
                has_tie = false;
                best_dist = sweep_hit.distance;
                best_hit = Hit{da.id, sweep_hit.distance,
                               (sweep_hit.flags & PxHitFlag::ePOSITION) ? vec(sweep_hit.position) : Vector3{},
                               vec(sweep_hit.normal), sm.collider};
                const float next_eps = std::max(kDirectSweepTieEps, best_dist * 1e-6f);
                swept_bounds = make_swept_bounds(std::min(distance, best_dist + next_eps));
            } else {
                const float tie_eps = std::max(kDirectSweepTieEps, best_dist * 1e-6f);
                const float diff = sweep_hit.distance - best_dist;
                if (std::abs(diff) <= tie_eps) {
                    has_tie = true;
                } else if (diff < 0.0f) {
                    has_tie = false;
                    best_dist = sweep_hit.distance;
                    best_hit = Hit{da.id, sweep_hit.distance,
                                   (sweep_hit.flags & PxHitFlag::ePOSITION) ? vec(sweep_hit.position) : Vector3{},
                                   vec(sweep_hit.normal), sm.collider};
                    const float next_eps = std::max(kDirectSweepTieEps, best_dist * 1e-6f);
                    swept_bounds = make_swept_bounds(std::min(distance, best_dist + next_eps));
                }
            }
        }
    }
    if (has_tie) {
        // Equal-distance tie across distinct shapes: fall back so PhysX pruner tie-breaking matches 100%.
        out_hit.reset();
        return false;
    }
    if (has_hit) out_hit = best_hit;
    else out_hit.reset();
    ++direct_dynamic_sweeps;
    return true;
}

const std::vector<TriggerPair>& Scene::sample_trigger_pairs() const {
    auto& pairs = impl_->sampled_pairs;
    if (impl_->pairs_current) return pairs;
    pairs.clear();
    if (impl_->static_trigger_actors.empty() && impl_->dynamic_trigger_actors.empty()) {
        if (impl_->static_trigger_total_shapes != 0) impl_->clear_static_trigger_summary();
        for (const auto& [_, centry] : impl_->controllers) {
            if (centry.st_cache_valid) {
                centry.st_trig_pairs.clear();
                centry.st_cache_valid = false;
            }
        }
        impl_->removed_dynamic_bodies.clear();
        impl_->dirty_static_bodies.clear();
        impl_->dirty_static_set.clear();
        impl_->removed_static_bodies.clear();
        impl_->removed_static_set.clear();
        impl_->removed_static_trigger_bodies.clear();
        impl_->clear_moved_dynamic();
        impl_->pairs_current = true;
        return pairs;
    }

    // Incremental trigger-centric overlap sampling:
    // Every valid trigger pair has at least one trigger shape and at least one moving participant
    // (PxRigidDynamic or PxController; static/static pairs are excluded).
    // 1. Static triggers vs dynamic solid shapes: per-static-trigger dirty tracking plus
    //    moved-dynamic-actor tracking (via eENABLE_ACTIVE_ACTORS + explicit pose setters) ensures
    //    moving a single static trigger never invalidates unrelated static triggers or forces
    //    untouched dynamic actors to re-test static triggers.
    // 2. Dynamic triggers vs static & dynamic actors: deduplicated dirty-static and moved-dynamic
    //    sets update stationary dynamic triggers in O(moved) without bulk pruner fallbacks.
    PxShape* stack_shapes[16];
    auto get_shapes = [&](const PxRigidActor& actor, PxU32& out_n) -> PxShape** {
        out_n = actor.getNbShapes();
        if (!out_n) return nullptr;
        PxShape** ptr = stack_shapes;
        if (out_n > 16) {
            impl_->trig_heap_shapes.resize(out_n);
            ptr = impl_->trig_heap_shapes.data();
        }
        actor.getShapes(ptr, out_n);
        return ptr;
    };

    if (++impl_->trig_step_id == 0) {
        for (auto& da : impl_->dynamic_actors) da.step_pose_id = 0;
        impl_->trig_step_id = 1;
    }
    const uint32_t step_id = impl_->trig_step_id;

    // Thread-safe per-actor metadata refresh (uses local shape buffer and mutates only `da`).
    auto ensure_dyn_meta = [](Impl::DynamicActorCache& da) { Impl::ensure_dyn_meta(da); };

    auto get_dyn_pose = [&](Impl::DynamicActorCache& da) -> const PxTransform& {
        if (da.step_pose_id != step_id) {
            da.step_pose = da.actor->getGlobalPose();
            da.step_pose_id = step_id;
        }
        return da.step_pose;
    };

    bool st_active = false;
    uint64_t st_change_epoch = 0;
    uint64_t st_bulk_epoch = 0;
    uint32_t dirty_st_layers = 0;
    uint32_t dirty_st_masks = 0;
    bool dirty_st_any_listen = false;
    PxBounds3 dirty_st_union_bounds = PxBounds3::empty();
    bool any_st_struct_change = false;
    auto& dirty_st_indices = impl_->trig_dirty_st_indices;
    auto& dirty_or_removed_st_set = impl_->trig_dirty_or_removed_st_trig_set;

    if (!impl_->static_trigger_actors.empty() && impl_->static_trigger_mask != 0) {
        st_active = true;
        st_change_epoch = impl_->static_trigger_change_epoch;
        st_bulk_epoch = impl_->static_trigger_bulk_epoch;
        dirty_st_indices.clear();
        dirty_or_removed_st_set.clear();
        any_st_struct_change = !impl_->removed_static_trigger_bodies.empty();

        for (BodyId rid : impl_->removed_static_trigger_bodies) dirty_or_removed_st_set.insert(rid);
        impl_->removed_static_trigger_bodies.clear();

        // Dynamic movement alone never dirties static trigger geometry.
        const uint32_t scan_count = impl_->sampled_static_trigger_epoch == st_change_epoch
            ? 0 : uint32_t(impl_->static_trigger_actors.size());
        impl_->sampled_static_trigger_epoch = st_change_epoch;
        for (uint32_t si = 0; si < scan_count; ++si) {
            auto& stc = impl_->static_trigger_actors[si];
            if (!stc.dirty) continue;
            stc.dirty = false;
            any_st_struct_change = true;
            stc.shapes.clear();
            stc.bounds = PxBounds3::empty();
            stc.layer_union = 0;
            stc.mask_union = 0;
            stc.any_trigger_listen = false;
            PxU32 n = 0;
            if (PxShape** shapes_ptr = get_shapes(*stc.actor, n)) {
                const PxTransform ap = stc.actor->getGlobalPose();
                stc.shapes.reserve(n);
                for (PxU32 i = 0; i < n; ++i) {
                    PxShape* shape = shapes_ptr[i];
                    if (!shape->getFlags().isSet(PxShapeFlag::eSCENE_QUERY_SHAPE)) continue;
                    if (!shape->getQueryFilterData().word1) continue;
                    const auto sim = shape->getSimulationFilterData();
                    if (!sim.word0 || !sim.word1) continue;
                    const auto gh = shape->getGeometry();
                    if (gh.getType() == PxGeometryType::eTRIANGLEMESH) continue;
                    const PxTransform wp = ap * shape->getLocalPose();
                    const PxBounds3 sb = fast_world_bounds(gh, wp);
                    const bool is_box = gh.getType() == PxGeometryType::eBOX;
                    const bool aabb_box = is_box && is_identity_quat(wp.q);
                    const bool is_sph = gh.getType() == PxGeometryType::eSPHERE;
                    const bool is_cap = gh.getType() == PxGeometryType::eCAPSULE;
                    const float sph_r = is_sph ? gh.sphere().radius : (is_cap ? gh.capsule().radius : 0.f);
                    const float sph_r2 = sph_r * sph_r;
                    const bool center_in = is_center_inside_geom(gh.getType());
                    const bool trig_listen = (sim.word2 & kFilterTriggerListen) != 0;
                    PxVec3 box_half(0.f, 0.f, 0.f);
                    PxVec3 rc0(1.f, 0.f, 0.f), rc1(0.f, 1.f, 0.f), rc2(0.f, 0.f, 1.f);
                    PxVec3 cap_p0(0.f, 0.f, 0.f), cap_p1(0.f, 0.f, 0.f);
                    if (is_box) {
                        box_half = gh.box().halfExtents;
                        if (!aabb_box) {
                            const PxMat33 rot(wp.q);
                            rc0 = rot.column0;
                            rc1 = rot.column1;
                            rc2 = rot.column2;
                        }
                    } else if (is_cap) {
                        const PxVec3 axis = wp.q.getBasisVector0() * gh.capsule().halfHeight;
                        cap_p0 = wp.p - axis;
                        cap_p1 = wp.p + axis;
                    }
                    stc.bounds.include(sb);
                    stc.layer_union |= sim.word0;
                    stc.mask_union |= sim.word1;
                    stc.any_trigger_listen |= trig_listen;
                    stc.shapes.push_back(
                        {stc.actor, shape, gh, wp, sb, sim, collider_id(*shape), box_half, rc0, rc1, rc2,
                         cap_p0, cap_p1, sph_r, sph_r2, is_box, aabb_box, is_sph, is_cap, center_in, trig_listen});
                }
            }
            dirty_or_removed_st_set.insert(stc.id);
            if (!stc.shapes.empty()) {
                dirty_st_indices.push_back(si);
                dirty_st_layers |= stc.layer_union;
                dirty_st_masks |= stc.mask_union;
                dirty_st_any_listen |= stc.any_trigger_listen;
                dirty_st_union_bounds.include(stc.bounds);
            }
        }

        if (any_st_struct_change) {
            impl_->clear_static_trigger_summary();
            const size_t count = impl_->static_trigger_actors.size();
            // Pose and listener edits only refit bounds. Swap removals keep
            // indices dense, so just trim the permutation or append new slots.
            auto& order = impl_->trigger_order;
            if (count < order.size())
                order.erase(std::remove_if(order.begin(), order.end(), [count](uint32_t i) { return i >= count; }),
                            order.end());
            while (order.size() < count) order.push_back(uint32_t(order.size()));
            if (count >= 4 * Impl::kTriggerBlock) {
                // Amortize repartitioning across incremental spawns.
                if (impl_->trigger_additions >= count / 4) {
                    impl_->partition_triggers(order.data(), count);
                    impl_->trigger_additions = 0;
                }
                impl_->trigger_blocks.resize((count + Impl::kTriggerBlock - 1) / Impl::kTriggerBlock,
                                             PxBounds3::empty());
            }
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t si = order[i];
                const auto& stc = impl_->static_trigger_actors[si];
                if (stc.shapes.empty()) continue;
                if (!impl_->trigger_blocks.empty()) {
                    impl_->trigger_blocks[i / Impl::kTriggerBlock].include(stc.bounds);
                    if (stc.any_trigger_listen) {
                        if (impl_->static_trigger_listen_indices.size() % Impl::kTriggerBlock == 0)
                            impl_->listening_blocks.push_back(PxBounds3::empty());
                        impl_->listening_blocks.back().include(stc.bounds);
                    }
                }
                impl_->static_trigger_layer_union |= stc.layer_union;
                impl_->static_trigger_mask_union |= stc.mask_union;
                if (stc.any_trigger_listen) {
                    impl_->static_trigger_any_listen = true;
                    impl_->static_trigger_listen_layer_union |= stc.layer_union;
                    impl_->static_trigger_listen_mask_union |= stc.mask_union;
                    impl_->static_trigger_listen_union_bounds.include(stc.bounds);
                    impl_->static_trigger_listen_indices.push_back(si);
                }
                impl_->static_trigger_union_bounds.include(stc.bounds);
                impl_->static_trigger_total_shapes += stc.shapes.size();
            }
        }

        if (impl_->static_trigger_total_shapes > 0 && !impl_->dynamic_actors.empty()) {
            const uint32_t st_layers = impl_->static_trigger_layer_union;
            const uint32_t st_masks = impl_->static_trigger_mask_union;
            const uint32_t st_listen_layers = impl_->static_trigger_listen_layer_union;
            const uint32_t st_listen_masks = impl_->static_trigger_listen_mask_union;
            const PxBounds3& st_union_bounds = impl_->static_trigger_union_bounds;
            const PxBounds3& st_listen_union_bounds = impl_->static_trigger_listen_union_bounds;

            auto shape_hits_static_trigger = [&](const Impl::CachedShapeMeta& sm, const PxTransform& dpose,
                                                 const PxVec3& scenter, bool& have_dbounds, PxBounds3& dbounds,
                                                 bool& d_aabb_box, const Impl::StaticTriggerShape& ts) -> bool {
                if (have_dbounds && !dbounds.intersects(ts.bounds)) return false;
                if (ts.is_box) {
                    if (ts.is_aabb_box) {
                        if (sm.center_inside && point_strictly_inside_bounds(dpose.p, ts.bounds)) return true;
                        if (!Impl::sphere_intersects_bounds(scenter, sm.local_sphere_radius, ts.bounds)) return false;
                        const auto sm_type = sm.geom.getType();
                        if (sm_type == PxGeometryType::eSPHERE) {
                            const float r = sm.geom.sphere().radius;
                            return sphere_box_overlap(dpose.p, r * r, ts.world_pose, ts.box_half, true);
                        }
                        if (sm_type == PxGeometryType::eBOX && !is_identity_quat(dpose.q)) {
                            const PxVec3 rel = dpose.p - ts.world_pose.p;
                            if (obb_face_axes_separated(rel, rel.x, rel.y, rel.z, ts.box_half,
                                                        ts.rot_c0, ts.rot_c1, ts.rot_c2, true,
                                                        dpose.q, sm.geom.box().halfExtents)) {
                                return false;
                            }
                        }
                    } else {
                        if (!Impl::sphere_intersects_bounds(scenter, sm.local_sphere_radius, ts.bounds)) return false;
                        // Local-space sphere-vs-OBB reject and interior-point accept using precomputed OBB axes.
                        const PxVec3 rel = scenter - ts.world_pose.p;
                        const float lx = rel.dot(ts.rot_c0);
                        const float ly = rel.dot(ts.rot_c1);
                        const float lz = rel.dot(ts.rot_c2);
                        const float alx = std::abs(lx), aly = std::abs(ly), alz = std::abs(lz);
                        const float r = sm.local_sphere_radius;
                        if (alx > ts.box_half.x + r || aly > ts.box_half.y + r || alz > ts.box_half.z + r)
                            return false;
                        const auto sm_type = sm.geom.getType();
                        if (sm_type == PxGeometryType::eSPHERE) {
                            const float dx = std::max(0.f, alx - ts.box_half.x);
                            const float dy = std::max(0.f, aly - ts.box_half.y);
                            const float dz = std::max(0.f, alz - ts.box_half.z);
                            const float sr = sm.geom.sphere().radius;
                            return dx * dx + dy * dy + dz * dz <= sr * sr;
                        }
                        // For Box/Sphere/Capsule (sm.center_inside), scenter == dpose.p even when local center != 0.
                        if (sm.center_inside &&
                            alx < ts.box_half.x && aly < ts.box_half.y && alz < ts.box_half.z) {
                            return true;
                        }
                        if (sm_type == PxGeometryType::eBOX) {
                            if (obb_face_axes_separated(rel, lx, ly, lz, ts.box_half,
                                                        ts.rot_c0, ts.rot_c1, ts.rot_c2, false,
                                                        dpose.q, sm.geom.box().halfExtents)) {
                                return false;
                            }
                        }
                    }
                } else if (ts.is_sphere) {
                    const float d2 = (scenter - ts.world_pose.p).magnitudeSquared();
                    const float rsum = ts.sphere_r + sm.local_sphere_radius;
                    if (d2 > rsum * rsum) return false;
                    if (sm.geom.getType() == PxGeometryType::eSPHERE) return true;
                    if (sm.center_inside && d2 < ts.sphere_r2) return true;
                    if (sm.geom.getType() == PxGeometryType::eBOX) {
                        return sphere_box_overlap(ts.world_pose.p, ts.sphere_r2, dpose, sm.geom.box().halfExtents,
                                                  is_identity_quat(dpose.q));
                    }
                } else if (ts.is_capsule) {
                    const float d2 = point_segment_dist_sq(scenter, ts.cap_p0, ts.cap_p1);
                    const float rsum = ts.sphere_r + sm.local_sphere_radius;
                    if (d2 > rsum * rsum) return false;
                    if (sm.geom.getType() == PxGeometryType::eSPHERE) return true;
                    if (sm.center_inside && d2 < ts.sphere_r2) return true;
                } else {
                    if (!Impl::sphere_intersects_bounds(scenter, sm.local_sphere_radius, ts.bounds)) return false;
                }
                if (!have_dbounds) {
                    dbounds = fast_world_bounds(sm.geom, dpose);
                    d_aabb_box = sm.geom.getType() == PxGeometryType::eBOX && is_identity_quat(dpose.q);
                    have_dbounds = true;
                }
                if (!dbounds.intersects(ts.bounds)) return false;
                return fast_shape_overlap(sm.geom, dpose, dbounds, d_aabb_box, sm.center_inside,
                                          ts.geom, ts.world_pose, ts.bounds, ts.is_aabb_box, ts.center_inside);
            };

            auto test_dyn_against_stc = [&](Impl::DynamicActorCache& entry, const PxTransform& pose,
                                            const PxVec3& acenter, const Impl::StaticTriggerCache& stc) {
                if (!entry.solid_any_trigger_listen && !stc.any_trigger_listen) return;
                if ((entry.solid_layer_union & stc.mask_union) == 0 ||
                    (entry.solid_mask_union & stc.layer_union) == 0)
                    return;
                if (entry.solid_sphere_radius < 0.f ||
                    !Impl::sphere_intersects_bounds(acenter, entry.solid_sphere_radius, stc.bounds))
                    return;
                const bool single_shape = entry.shape_meta.size() == 1;
                for (const auto& sm : entry.shape_meta) {
                    if (!sm.is_solid || sm.is_tri) continue;
                    if (!sm.trigger_listen && !stc.any_trigger_listen) continue;
                    if ((sm.sim_filter.word0 & stc.mask_union) == 0 ||
                        (sm.sim_filter.word1 & stc.layer_union) == 0)
                        continue;
                    const PxVec3 scenter =
                        single_shape ? acenter : (sm.local_center_zero ? pose.p : pose.transform(sm.local_sphere_center));
                    if (!single_shape &&
                        !Impl::sphere_intersects_bounds(scenter, sm.local_sphere_radius, stc.bounds))
                        continue;
                    const PxTransform dpose =
                        sm.local_pose_ident
                            ? pose
                            : (sm.local_rot_ident && sm.center_inside ? PxTransform(scenter, pose.q)
                                                                      : (pose * sm.local_pose));
                    bool have_dbounds = false;
                    PxBounds3 dbounds;
                    bool d_aabb_box = false;
                    const uint32_t da = sm.collider;
                    for (const auto& ts : stc.shapes) {
                        if (!sm.trigger_listen && !ts.trigger_listen) continue;
                        if (!shapes_collide(sm.sim_filter, da, ts.sim_filter, ts.collider, impl_->ignored)) continue;
                        if (shape_hits_static_trigger(sm, dpose, scenter, have_dbounds, dbounds, d_aabb_box, ts)) {
                            const uint32_t tb = ts.collider;
                            entry.st_trig_pairs.push_back({stc.id, {std::min(da, tb), std::max(da, tb)}});
                        }
                    }
                }
            };

            auto update_dyn_full_st = [&](Impl::DynamicActorCache& entry, const PxTransform& pose) {
                entry.st_trig_pairs.clear();
                const PxVec3 acenter =
                    entry.solid_center_zero ? pose.p : pose.transform(entry.solid_sphere_center);
                entry.last_st_acenter = acenter;
                const PxBounds3& eff_actor_bounds =
                    entry.solid_any_trigger_listen ? st_union_bounds : st_listen_union_bounds;
                const bool actor_may_hit =
                    entry.solid_sphere_radius >= 0.f &&
                    Impl::sphere_intersects_bounds(acenter, entry.solid_sphere_radius, eff_actor_bounds);
                if (actor_may_hit) {
                    const bool single_shape = entry.shape_meta.size() == 1;
                    for (const auto& sm : entry.shape_meta) {
                        if (!sm.is_solid || sm.is_tri) continue;
                        const uint32_t eff_masks = sm.trigger_listen ? st_masks : st_listen_masks;
                        const uint32_t eff_layers = sm.trigger_listen ? st_layers : st_listen_layers;
                        if ((sm.sim_filter.word0 & eff_masks) == 0 || (sm.sim_filter.word1 & eff_layers) == 0)
                            continue;
                        const PxVec3 scenter =
                            single_shape ? acenter
                                         : (sm.local_center_zero ? pose.p : pose.transform(sm.local_sphere_center));
                        const PxBounds3& sm_bounds = sm.trigger_listen ? st_union_bounds : st_listen_union_bounds;
                        if (!single_shape &&
                            !Impl::sphere_intersects_bounds(scenter, sm.local_sphere_radius, sm_bounds))
                            continue;
                        const PxTransform dpose =
                            sm.local_pose_ident
                                ? pose
                                : (sm.local_rot_ident && sm.center_inside ? PxTransform(scenter, pose.q)
                                                                          : (pose * sm.local_pose));
                        PxBounds3 dbounds = fast_world_bounds(sm.geom, dpose);
                        if (!dbounds.intersects(sm_bounds)) continue;
                        bool have_dbounds = true;
                        bool d_aabb_box = sm.geom.getType() == PxGeometryType::eBOX && is_identity_quat(dpose.q);
                        const uint32_t da = sm.collider;
                        auto test_stc = [&](const Impl::StaticTriggerCache& stc) {
                            if ((sm.sim_filter.word0 & stc.mask_union) == 0 ||
                                (sm.sim_filter.word1 & stc.layer_union) == 0)
                                return;
                            if (!sm.trigger_listen && !stc.any_trigger_listen) return;
                            if (!dbounds.intersects(stc.bounds)) return;
                            for (const auto& ts : stc.shapes) {
                                if (!sm.trigger_listen && !ts.trigger_listen) continue;
                                if (!shapes_collide(sm.sim_filter, da, ts.sim_filter, ts.collider, impl_->ignored))
                                    continue;
                                if (shape_hits_static_trigger(sm, dpose, scenter, have_dbounds, dbounds, d_aabb_box,
                                                              ts)) {
                                    const uint32_t tb = ts.collider;
                                    entry.st_trig_pairs.push_back({stc.id, {std::min(da, tb), std::max(da, tb)}});
                                }
                            }
                        };
                        impl_->visit_static_triggers(dbounds, sm.trigger_listen, test_stc);
                    }
                }
                entry.last_st_pose = pose;
                entry.last_st_shape_epoch = entry.shape_epoch;
                entry.last_st_trig_change_epoch = st_change_epoch;
                entry.last_st_trig_bulk_epoch = st_bulk_epoch;
                entry.st_cache_valid = true;
            };

            const bool fast_moved_only = !any_st_struct_change && !impl_->st_need_full_dyn_scan &&
                                         impl_->last_st_bulk_seen == st_bulk_epoch;
            if (fast_moved_only) {
                auto& st_work = impl_->trig_st_work;
                st_work.clear();
                for (BodyId mid : impl_->moved_dynamic_ids) {
                    uint32_t didx = 0;
                    if (!impl_->dyn_index_map.find(mid, didx) || didx >= impl_->dynamic_actors.size()) continue;
                    auto& entry = impl_->dynamic_actors[didx];
                    ensure_dyn_meta(entry);
                    const uint32_t eff_masks = entry.solid_any_trigger_listen ? st_masks : st_listen_masks;
                    const uint32_t eff_layers = entry.solid_any_trigger_listen ? st_layers : st_listen_layers;
                    if ((entry.solid_layer_union & eff_masks) == 0 || (entry.solid_mask_union & eff_layers) == 0) {
                        if (!entry.st_trig_pairs.empty()) {
                            entry.st_trig_pairs.clear();
                            impl_->update_static_pair_slot(entry);
                        }
                        entry.last_st_shape_epoch = entry.shape_epoch;
                        entry.last_st_trig_change_epoch = st_change_epoch;
                        entry.last_st_trig_bulk_epoch = st_bulk_epoch;
                        entry.st_cache_valid = false;
                        continue;
                    }
                    const PxTransform& pose = get_dyn_pose(entry);
                    if (!entry.st_cache_valid || entry.last_st_shape_epoch != entry.shape_epoch ||
                        !Impl::same_px_transform(entry.last_st_pose, pose)) {
                        st_work.push_back(didx);
                    }
                }
                const bool run_st_par = impl_->parallel_dispatch && !st_work.empty() &&
                                        (impl_->force_parallel_triggers_for_test || st_work.size() >= 4 ||
                                         (st_work.size() >= 2 && impl_->static_trigger_total_shapes >= 16));
                if (run_st_par) {
                    ++impl_->parallel_trigger_dispatches;
                    struct StWorkCtx {
                        Impl* impl;
                        const uint32_t* indices;
                        decltype(update_dyn_full_st)* fn;
                    } ctx{impl_.get(), st_work.data(), &update_dyn_full_st};
                    impl_->parallel_dispatch(&ctx, st_work.size(), [](void* raw, size_t i, uint32_t) {
                        auto& c = *static_cast<StWorkCtx*>(raw);
                        auto& entry = c.impl->dynamic_actors[c.indices[i]];
                        (*c.fn)(entry, entry.step_pose);
                    });
                } else {
                    for (uint32_t didx : st_work) {
                        auto& entry = impl_->dynamic_actors[didx];
                        update_dyn_full_st(entry, entry.step_pose);
                    }
                }
                for (uint32_t didx : st_work) impl_->update_static_pair_slot(impl_->dynamic_actors[didx]);
                for (uint32_t idx : impl_->st_paired_actors) {
                    for (const auto& p : impl_->dynamic_actors[idx].st_trig_pairs) pairs.push_back(p.pair);
                }
            } else {
                for (auto& entry : impl_->dynamic_actors) {
                    ensure_dyn_meta(entry);
                    const uint32_t eff_masks = entry.solid_any_trigger_listen ? st_masks : st_listen_masks;
                    const uint32_t eff_layers = entry.solid_any_trigger_listen ? st_layers : st_listen_layers;
                    if ((entry.solid_layer_union & eff_masks) == 0 || (entry.solid_mask_union & eff_layers) == 0) {
                        if (!entry.st_trig_pairs.empty()) {
                            entry.st_trig_pairs.clear();
                            impl_->update_static_pair_slot(entry);
                        }
                        entry.last_st_shape_epoch = entry.shape_epoch;
                        entry.last_st_trig_change_epoch = st_change_epoch;
                        entry.last_st_trig_bulk_epoch = st_bulk_epoch;
                        entry.st_cache_valid = false;
                        continue;
                    }
                    const bool need_full = !entry.st_cache_valid ||
                                           entry.last_st_trig_bulk_epoch != st_bulk_epoch ||
                                           entry.last_st_shape_epoch != entry.shape_epoch;
                    const bool may_have_moved = need_full || impl_->is_dynamic_moved(entry.id);
                    if (may_have_moved) {
                        const PxTransform& pose = get_dyn_pose(entry);
                        if (need_full || !Impl::same_px_transform(entry.last_st_pose, pose)) {
                            update_dyn_full_st(entry, pose);
                            impl_->update_static_pair_slot(entry);
                            for (const auto& p : entry.st_trig_pairs) pairs.push_back(p.pair);
                            continue;
                        }
                    }
                    // Stationary dynamic actor with valid static-trigger cache: update incrementally
                    // only against static triggers that actually moved/added/removed this step.
                    if (entry.last_st_trig_change_epoch != st_change_epoch && !dirty_or_removed_st_set.empty()) {
                        const bool was_nonempty = !entry.st_trig_pairs.empty();
                        if (was_nonempty) {
                            entry.st_trig_pairs.erase(
                                std::remove_if(entry.st_trig_pairs.begin(), entry.st_trig_pairs.end(),
                                               [&](const DynTriggerPair& dp) {
                                                   return dirty_or_removed_st_set.contains(dp.other_body);
                                               }),
                                entry.st_trig_pairs.end());
                        }
                        if (!dirty_st_indices.empty() &&
                            (entry.solid_any_trigger_listen || dirty_st_any_listen) &&
                            (entry.solid_layer_union & dirty_st_masks) != 0 &&
                            (entry.solid_mask_union & dirty_st_layers) != 0 &&
                            entry.solid_sphere_radius >= 0.f) {
                            if (Impl::sphere_intersects_bounds(entry.last_st_acenter, entry.solid_sphere_radius,
                                                               dirty_st_union_bounds)) {
                                for (uint32_t si : dirty_st_indices) {
                                    test_dyn_against_stc(entry, entry.last_st_pose, entry.last_st_acenter,
                                                         impl_->static_trigger_actors[si]);
                                }
                            }
                        }
                        impl_->update_static_pair_slot(entry);
                        entry.last_st_trig_change_epoch = st_change_epoch;
                    }
                    for (const auto& p : entry.st_trig_pairs) pairs.push_back(p.pair);
                }
                impl_->st_need_full_dyn_scan = false;
                impl_->last_st_bulk_seen = st_bulk_epoch;
            }
        }
    } else {
        if (impl_->static_trigger_total_shapes != 0) impl_->clear_static_trigger_summary();
        if (!impl_->removed_static_trigger_bodies.empty()) impl_->removed_static_trigger_bodies.clear();
    }

    if (!impl_->dynamic_trigger_actors.empty()) {
        const uint64_t sa_epoch = impl_->static_actor_epoch;
        const uint64_t sb_epoch = impl_->static_bulk_epoch;
        bool static_pruner_ready = false;
        bool dynamic_pruner_ready = false;
        const uint32_t any_static = impl_->static_solid_mask | impl_->static_trigger_mask;
        const uint32_t any_dynamic = impl_->dynamic_solid_mask | impl_->dynamic_trigger_mask;
        const uint32_t st_listen_mask = impl_->static_listen_mask;
        const uint32_t dyn_listen_mask = impl_->dynamic_listen_mask;

        // First evaluate dynamic triggers (skipping getGlobalPose() when stationary)
        // to compute exact layer/mask/AABB unions before scanning moved dynamic/static actors.
        auto& evals = impl_->trig_dyn_eval;
        evals.resize(impl_->dynamic_trigger_actors.size());
        auto& stat_hot = impl_->trig_stat_dyn_hot;
        stat_hot.clear();
        uint32_t stat_dyn_trig_layers = 0;
        uint32_t stat_dyn_trig_masks = 0;
        uint32_t stat_dyn_trig_listen_layers = 0;
        uint32_t stat_dyn_trig_listen_masks = 0;
        PxBounds3 stat_dyn_trig_union_bounds = PxBounds3::empty();
        PxBounds3 stat_dyn_trig_listen_union_bounds = PxBounds3::empty();
        bool any_stationary_dyn_trig = false;
        bool any_stat_dyn_trig_has_pairs = false;
        uint32_t inc_st_trig_layers = 0;
        uint32_t inc_st_trig_masks = 0;
        bool inc_st_any_listen = false;
        PxBounds3 inc_st_trig_union_bounds = PxBounds3::empty();
        bool any_inc_static_trig = false;

        for (size_t idx = 0; idx < impl_->dynamic_trigger_actors.size(); ++idx) {
            auto& entry = impl_->dynamic_trigger_actors[idx];
            const PxRigidDynamic* dy = entry.actor;
            // Both pruners use the same source geometry. Only a bulk change on the
            // static side can require a full query without a change to the source.
            bool need_full_dyn = entry.shapes_dirty;
            if (entry.shapes_dirty || impl_->is_dynamic_moved(entry.id)) {
                const auto pose = dy->getGlobalPose();
                need_full_dyn |= !Impl::same_px_transform(entry.last_pose, pose);
                entry.last_pose = pose;
            }
            const bool need_full_static = need_full_dyn || entry.last_static_bulk_epoch != sb_epoch;
            const bool need_inc_static = !need_full_static && entry.last_static_epoch != sa_epoch;
            evals[idx] = {need_full_static, need_inc_static, need_full_dyn};

            if (need_full_static) ++impl_->dynamic_trigger_full_evals;
            // A rigid move preserves local poses, filters and geometry. Avoid
            // walking the compound (including its solids) on every such move.
            if (entry.shapes_dirty) {
                entry.trigger_shapes.clear();
                entry.layer_union = 0;
                entry.mask_union = 0;
                entry.any_trigger_listen = false;
                PxU32 n = 0;
                if (PxShape** shapes_ptr = get_shapes(*dy, n)) {
                    for (PxU32 i = 0; i < n; ++i) {
                        PxShape* shape = shapes_ptr[i];
                        if (!shape->getFlags().isSet(PxShapeFlag::eSCENE_QUERY_SHAPE)) continue;
                        if (!shape->getQueryFilterData().word1) continue;
                        const auto sim = shape->getSimulationFilterData();
                        if (!sim.word0 || !sim.word1) continue;
                        const auto gh = shape->getGeometry();
                        if (gh.getType() == PxGeometryType::eTRIANGLEMESH) continue;
                        const bool trig_listen = (sim.word2 & kFilterTriggerListen) != 0;
                        entry.layer_union |= sim.word0;
                        entry.mask_union |= sim.word1;
                        entry.any_trigger_listen |= trig_listen;
                        auto& ts = entry.trigger_shapes.emplace_back();
                        ts.geom = gh;
                        ts.local_pose = shape->getLocalPose();
                        ts.sim_filter = sim;
                        ts.collider = collider_id(*shape);
                        ts.center_inside = is_center_inside_geom(gh.getType());
                        ts.trigger_listen = trig_listen;
                    }
                }
                entry.shapes_dirty = false;
            }
            if (need_full_dyn) {
                entry.bounds = PxBounds3::empty();
                for (auto& ts : entry.trigger_shapes) {
                    ts.world_pose = entry.last_pose * ts.local_pose;
                    ts.bounds = fast_world_bounds(ts.geom, ts.world_pose);
                    ts.is_aabb_box = ts.geom.getType() == PxGeometryType::eBOX && is_identity_quat(ts.world_pose.q);
                    entry.bounds.include(ts.bounds);
                }
            }
            if (!need_full_dyn && !entry.trigger_shapes.empty()) {
                stat_dyn_trig_layers |= entry.layer_union;
                stat_dyn_trig_masks |= entry.mask_union;
                if (entry.any_trigger_listen) {
                    stat_dyn_trig_listen_layers |= entry.layer_union;
                    stat_dyn_trig_listen_masks |= entry.mask_union;
                    stat_dyn_trig_listen_union_bounds.include(entry.bounds);
                }
                stat_dyn_trig_union_bounds.include(entry.bounds);
                stat_hot.push_back({entry.actor, entry.bounds, entry.layer_union, entry.mask_union,
                                    entry.any_trigger_listen});
                any_stationary_dyn_trig = true;
                if (!entry.dyn_pairs.empty()) any_stat_dyn_trig_has_pairs = true;
            }
            if (need_inc_static && !entry.trigger_shapes.empty()) {
                inc_st_trig_layers |= entry.layer_union;
                inc_st_trig_masks |= entry.mask_union;
                inc_st_any_listen |= entry.any_trigger_listen;
                inc_st_trig_union_bounds.include(entry.bounds);
                any_inc_static_trig = true;
            }
        }

        // Collect incrementally added/moved/removed static actors once for stationary dynamic triggers.
        auto& dirty_st = impl_->trig_dirty_static;
        auto& dirty_st_shapes = impl_->trig_dirty_static_shapes;
        auto& dirty_or_removed_st_set = impl_->trig_dirty_or_removed_static_set;
        dirty_st.clear();
        dirty_st_shapes.clear();
        dirty_or_removed_st_set.clear();
        if (!impl_->removed_static_bodies.empty() || !impl_->dirty_static_bodies.empty()) {
            for (BodyId bid : impl_->removed_static_bodies) dirty_or_removed_st_set.insert(bid);
            if (any_inc_static_trig && !impl_->dirty_static_bodies.empty()) {
                for (BodyId bid : impl_->dirty_static_bodies) {
                    auto ait = impl_->actors.find(bid);
                    if (ait == impl_->actors.end()) continue;
                    const PxRigidStatic* st = ait->second->is<PxRigidStatic>();
                    if (!st) continue;
                    PxU32 n = 0;
                    PxShape** shapes_ptr = get_shapes(*st, n);
                    if (!shapes_ptr) continue;
                    bool have_spose = false;
                    PxTransform spose(PxIdentity);
                    const uint32_t first_shape = uint32_t(dirty_st_shapes.size());
                    PxBounds3 s_bounds = PxBounds3::empty();
                    uint32_t s_layers = 0;
                    uint32_t s_masks = 0;
                    bool s_any_listen = false;
                    for (PxU32 i = 0; i < n; ++i) {
                        PxShape* shape = shapes_ptr[i];
                        if (!shape->getFlags().isSet(PxShapeFlag::eSCENE_QUERY_SHAPE)) continue;
                        const auto qfd = shape->getQueryFilterData();
                        if (!(qfd.word0 | qfd.word1)) continue;
                        const auto sim = shape->getSimulationFilterData();
                        const bool trig_listen = (sim.word2 & kFilterTriggerListen) != 0;
                        if (!inc_st_any_listen && !trig_listen) continue;
                        if ((sim.word0 & inc_st_trig_masks) == 0 || (sim.word1 & inc_st_trig_layers) == 0) continue;
                        if (!have_spose) {
                            dirty_or_removed_st_set.insert(bid);
                            spose = st->getGlobalPose();
                            have_spose = true;
                        }
                        const auto gh = shape->getGeometry();
                        const PxTransform wp = spose * shape->getLocalPose();
                        const PxBounds3 sb = fast_world_bounds(gh, wp);
                        if (!sb.intersects(inc_st_trig_union_bounds)) continue;
                        const bool aabb_box = gh.getType() == PxGeometryType::eBOX && is_identity_quat(wp.q);
                        const bool center_in = is_center_inside_geom(gh.getType());
                        s_bounds.include(sb);
                        s_layers |= sim.word0;
                        s_masks |= sim.word1;
                        s_any_listen |= trig_listen;
                        dirty_st_shapes.push_back(
                            {gh, wp, sb, sim, collider_id(*shape), aabb_box, center_in, trig_listen});
                    }
                    const uint32_t shape_count = uint32_t(dirty_st_shapes.size()) - first_shape;
                    if (shape_count > 0) {
                        dirty_st.push_back({bid, s_bounds, s_layers, s_masks, first_shape, shape_count, s_any_listen});
                    }
                }
            }
            impl_->dirty_static_bodies.clear();
            impl_->dirty_static_set.clear();
            impl_->removed_static_bodies.clear();
            impl_->removed_static_set.clear();
        }

        // Collect only dynamic actors whose pose or shapes changed AND that can interact with at least
        // one stationary dynamic trigger, using persistent flat scratch buffers (zero per-step allocations).
        auto& dirty_dyn = impl_->trig_dirty_dyn;
        auto& dirty_shapes = impl_->trig_dirty_shapes;
        auto& dirty_or_removed_set = impl_->trig_dirty_or_removed_set;
        dirty_dyn.clear();
        dirty_shapes.clear();
        dirty_or_removed_set.clear();
        for (BodyId rid : impl_->removed_dynamic_bodies) dirty_or_removed_set.insert(rid);
        impl_->removed_dynamic_bodies.clear();

        const bool force_pose_refresh = impl_->dt_skipped_track;
        if (!any_stationary_dyn_trig) {
            impl_->dt_skipped_track = true;
        } else {
            impl_->dt_skipped_track = false;
            // Partition stationary dynamic triggers so listening triggers are contiguous at [0..stat_listen_count).
            size_t stat_listen_count = 0;
            for (size_t i = 0; i < stat_hot.size(); ++i) {
                if (stat_hot[i].any_trigger_listen) {
                    if (i != stat_listen_count) std::swap(stat_hot[i], stat_hot[stat_listen_count]);
                    ++stat_listen_count;
                }
            }
            const bool use_hot_reject = stat_hot.size() <= 64;
            auto process_dyn_for_trigs = [&](Impl::DynamicActorCache& da) {
                ensure_dyn_meta(da);
                const uint32_t eff_masks = da.all_any_trigger_listen ? stat_dyn_trig_masks : stat_dyn_trig_listen_masks;
                const uint32_t eff_layers =
                    da.all_any_trigger_listen ? stat_dyn_trig_layers : stat_dyn_trig_listen_layers;
                const bool matches_stat =
                    (da.all_layer_union & eff_masks) != 0 && (da.all_mask_union & eff_layers) != 0;
                if (!matches_stat) {
                    if (da.last_dyn_shape_epoch != da.shape_epoch) {
                        if (any_stat_dyn_trig_has_pairs) dirty_or_removed_set.insert(da.id);
                        da.last_dyn_shape_epoch = da.shape_epoch;
                    }
                    if (!da.dyn_pose_valid) {
                        da.dyn_pose_valid = true;
                        da.last_dyn_pose = PxTransform(PxVec3(std::numeric_limits<float>::quiet_NaN()));
                    }
                    return;
                }
                const PxTransform& pose = get_dyn_pose(da);
                if (!force_pose_refresh && da.dyn_pose_valid && da.last_dyn_shape_epoch == da.shape_epoch &&
                    Impl::same_px_transform(da.last_dyn_pose, pose)) {
                    return;
                }
                da.last_dyn_pose = pose;
                da.last_dyn_shape_epoch = da.shape_epoch;
                da.dyn_pose_valid = true;
                if (any_stat_dyn_trig_has_pairs) dirty_or_removed_set.insert(da.id);

                const PxVec3 acenter = da.all_center_zero ? pose.p : pose.transform(da.all_sphere_center);
                const PxBounds3& eff_union_bounds =
                    da.all_any_trigger_listen ? stat_dyn_trig_union_bounds : stat_dyn_trig_listen_union_bounds;
                if (da.all_sphere_radius < 0.f ||
                    !Impl::sphere_intersects_bounds(acenter, da.all_sphere_radius, eff_union_bounds)) {
                    return;
                }
                // Reject actors that fall in the empty space between stationary dynamic triggers
                // before computing oriented world AABBs and CachedDynShape entries.
                if (use_hot_reject) {
                    const size_t limit = da.all_any_trigger_listen ? stat_hot.size() : stat_listen_count;
                    bool hits_any = false;
                    for (size_t si = 0; si < limit; ++si) {
                        const auto& st = stat_hot[si];
                        if (st.actor == da.actor) continue;
                        if ((da.all_layer_union & st.mask_union) == 0 || (da.all_mask_union & st.layer_union) == 0)
                            continue;
                        if (Impl::sphere_intersects_bounds(acenter, da.all_sphere_radius, st.bounds)) {
                            hits_any = true;
                            break;
                        }
                    }
                    if (!hits_any) return;
                }

                const uint32_t first_shape = uint32_t(dirty_shapes.size());
                PxBounds3 d_bounds = PxBounds3::empty();
                uint32_t d_layers = 0;
                uint32_t d_masks = 0;
                bool d_any_listen = false;
                const bool single_shape = da.shape_meta.size() == 1;
                for (const auto& sm : da.shape_meta) {
                    const uint32_t sm_masks = sm.trigger_listen ? stat_dyn_trig_masks : stat_dyn_trig_listen_masks;
                    const uint32_t sm_layers = sm.trigger_listen ? stat_dyn_trig_layers : stat_dyn_trig_listen_layers;
                    if ((sm.sim_filter.word0 & sm_masks) == 0 || (sm.sim_filter.word1 & sm_layers) == 0) {
                        continue;
                    }
                    const PxVec3 scenter =
                        single_shape ? acenter
                                     : (sm.local_center_zero ? pose.p : pose.transform(sm.local_sphere_center));
                    const PxBounds3& sm_union_bounds =
                        sm.trigger_listen ? stat_dyn_trig_union_bounds : stat_dyn_trig_listen_union_bounds;
                    if (!single_shape &&
                        !Impl::sphere_intersects_bounds(scenter, sm.local_sphere_radius, sm_union_bounds)) {
                        continue;
                    }
                    const PxTransform wp =
                        sm.local_pose_ident
                            ? pose
                            : (sm.local_rot_ident && sm.center_inside ? PxTransform(scenter, pose.q)
                                                                      : (pose * sm.local_pose));
                    const PxBounds3 sb = fast_world_bounds(sm.geom, wp);
                    if (!sb.intersects(sm_union_bounds)) continue;
                    const bool aabb_box = sm.geom.getType() == PxGeometryType::eBOX && is_identity_quat(wp.q);
                    d_bounds.include(sb);
                    d_layers |= sm.sim_filter.word0;
                    d_masks |= sm.sim_filter.word1;
                    d_any_listen |= sm.trigger_listen;
                    dirty_shapes.push_back(
                        {sm.geom, wp, sb, sm.sim_filter, sm.collider, aabb_box, sm.center_inside,
                         sm.trigger_listen});
                }
                const uint32_t shape_count = uint32_t(dirty_shapes.size()) - first_shape;
                if (shape_count > 0) {
                    dirty_dyn.push_back(
                        {da.actor, da.id, d_bounds, d_layers, d_masks, first_shape, shape_count, d_any_listen});
                }
            };

            if (stat_dyn_trig_layers != 0 && stat_dyn_trig_masks != 0) {
                if (!impl_->dt_need_full_dyn_scan) {
                    for (BodyId mid : impl_->moved_dynamic_ids) {
                        uint32_t didx = 0;
                        if (!impl_->dyn_index_map.find(mid, didx) || didx >= impl_->dynamic_actors.size()) continue;
                        process_dyn_for_trigs(impl_->dynamic_actors[didx]);
                    }
                } else {
                    for (auto& da : impl_->dynamic_actors) process_dyn_for_trigs(da);
                    impl_->dt_need_full_dyn_scan = false;
                }
            }
        }

        // When a dynamic trigger only collides with dynamic actors and the scene has few dynamic
        // actors, testing the cached DynamicActorCache flat array directly avoids PhysX dynamic SQ
        // pruner traversal and virtual filter callbacks while staying 100% read-only for workers.
        static constexpr size_t kDirectDynActorLimit = 32;
        const bool can_direct_dyn = impl_->dynamic_actors.size() <= kDirectDynActorLimit;
        bool need_st_pruner = false;
        bool need_dyn_pruner = false;
        bool need_direct_dyn_prep = false;
        size_t pxov_entries = 0;
        auto& dt_work = impl_->trig_dt_work;
        dt_work.clear();
        const bool have_inc_dyn_work = !dirty_or_removed_set.empty() || !dirty_dyn.empty();
        for (size_t idx = 0; idx < impl_->dynamic_trigger_actors.size(); ++idx) {
            const auto& ev = evals[idx];
            const bool do_inc_dyn = !ev.need_full_dyn && have_inc_dyn_work;
            if (!ev.need_full_static && !ev.need_inc_static && !do_inc_dyn) continue;
            dt_work.push_back(uint32_t(idx));
            if (ev.need_full_static) {
                const auto& entry = impl_->dynamic_trigger_actors[idx];
                bool entry_uses_pxov = false;
                for (const auto& ts : entry.trigger_shapes) {
                    const uint32_t mask = ts.sim_filter.word1;
                    const bool st = (mask & (ts.trigger_listen ? any_static : st_listen_mask)) != 0;
                    const bool dyn = ev.need_full_dyn && (mask & (ts.trigger_listen ? any_dynamic : dyn_listen_mask));
                    if (!st && !dyn) continue;
                    if (!st && dyn && can_direct_dyn) {
                        need_direct_dyn_prep = true;
                    } else {
                        need_st_pruner |= st;
                        need_dyn_pruner |= dyn;
                        entry_uses_pxov = true;
                    }
                }
                if (entry_uses_pxov) ++pxov_entries;
            }
        }

        // Pre-prepare cached dynamic-actor metadata/poses and commit SQ pruners ONCE on the main
        // thread before dispatching parallel worker tasks so every worker reads strictly immutable state.
        if (need_direct_dyn_prep) {
            auto& meta_work = impl_->trig_meta_work;
            meta_work.clear();
            size_t full_rebuilds = 0;
            for (size_t di = 0; di < impl_->dynamic_actors.size(); ++di) {
                auto& da = impl_->dynamic_actors[di];
                if (da.meta_shape_epoch != da.shape_epoch) {
                    meta_work.push_back(uint32_t(di));
                    if (da.meta_struct_epoch != da.struct_epoch) ++full_rebuilds;
                }
            }
            if (impl_->parallel_dispatch && !meta_work.empty() &&
                (impl_->force_parallel_triggers_for_test || meta_work.size() >= 8 || full_rebuilds >= 4)) {
                ++impl_->parallel_trigger_dispatches;
                struct MetaCtx {
                    Impl* impl;
                    const uint32_t* indices;
                    decltype(ensure_dyn_meta)* fn;
                } mctx{impl_.get(), meta_work.data(), &ensure_dyn_meta};
                impl_->parallel_dispatch(&mctx, meta_work.size(), [](void* raw, size_t i, uint32_t) {
                    auto& c = *static_cast<MetaCtx*>(raw);
                    (*c.fn)(c.impl->dynamic_actors[c.indices[i]]);
                });
            } else {
                for (uint32_t di : meta_work) ensure_dyn_meta(impl_->dynamic_actors[di]);
            }
            for (auto& da : impl_->dynamic_actors) {
                const PxTransform& pose = get_dyn_pose(da);
                da.step_all_center = da.all_center_zero ? pose.p : pose.transform(da.all_sphere_center);
            }
        }
        if ((need_st_pruner && !static_pruner_ready) || (need_dyn_pruner && !dynamic_pruner_ready)) {
            impl_->ensure_pruners_built(need_st_pruner, need_dyn_pruner);
            static_pruner_ready |= need_st_pruner;
            dynamic_pruner_ready |= need_dyn_pruner;
        }

        auto eval_dyn_trigger_entry = [&](size_t idx) {
            auto& entry = impl_->dynamic_trigger_actors[idx];
            const auto& ev = evals[idx];
            const PxRigidDynamic* dy = entry.actor;

            // A moved trigger usually needs both pruners. Submit its geometry once,
            // retaining separate pair lists for incremental updates of either side.
            if (ev.need_full_static) {
                entry.static_pairs.clear();
                if (ev.need_full_dyn) entry.dyn_pairs.clear();
                for (const auto& ts : entry.trigger_shapes) {
                    const uint32_t mask = ts.sim_filter.word1;
                    const bool st = (mask & (ts.trigger_listen ? any_static : st_listen_mask)) != 0;
                    const bool dyn = ev.need_full_dyn && (mask & (ts.trigger_listen ? any_dynamic : dyn_listen_mask));
                    if (!st && !dyn) continue;
                    if (!st && dyn && can_direct_dyn) {
                        const bool ts_is_sphere = ts.geom.getType() == PxGeometryType::eSPHERE;
                        const float ts_sphere_r = ts_is_sphere ? ts.geom.sphere().radius : 0.f;
                        for (const auto& da : impl_->dynamic_actors) {
                            if (da.actor == dy) continue;
                            if (!ts.trigger_listen && !da.all_any_trigger_listen) continue;
                            if ((mask & da.all_layer_union) == 0 || (ts.sim_filter.word0 & da.all_mask_union) == 0)
                                continue;
                            if (da.all_sphere_radius < 0.f) continue;
                            if (ts_is_sphere) {
                                const float rsum = ts_sphere_r + da.all_sphere_radius;
                                if ((da.step_all_center - ts.world_pose.p).magnitudeSquared() > rsum * rsum) continue;
                            } else if (!Impl::sphere_intersects_bounds(da.step_all_center, da.all_sphere_radius,
                                                                       ts.bounds)) {
                                continue;
                            }
                            const PxTransform& dpose = da.step_pose;
                            const bool single_shape = da.shape_meta.size() == 1;
                            for (const auto& sm : da.shape_meta) {
                                if (!ts.trigger_listen && !sm.trigger_listen) continue;
                                if (!shapes_collide(ts.sim_filter, ts.collider, sm.sim_filter, sm.collider,
                                                    impl_->ignored))
                                    continue;
                                const PxVec3 scenter =
                                    single_shape
                                        ? da.step_all_center
                                        : (sm.local_center_zero ? dpose.p : dpose.transform(sm.local_sphere_center));
                                if (!single_shape) {
                                    if (ts_is_sphere) {
                                        const float rsum = ts_sphere_r + sm.local_sphere_radius;
                                        if ((scenter - ts.world_pose.p).magnitudeSquared() > rsum * rsum) continue;
                                    } else if (!Impl::sphere_intersects_bounds(scenter, sm.local_sphere_radius,
                                                                               ts.bounds)) {
                                        continue;
                                    }
                                }
                                const PxTransform wp =
                                    sm.local_pose_ident
                                        ? dpose
                                        : (sm.local_rot_ident && sm.center_inside ? PxTransform(scenter, dpose.q)
                                                                                  : (dpose * sm.local_pose));
                                const PxBounds3 sb = fast_world_bounds(sm.geom, wp);
                                if (!ts.bounds.intersects(sb)) continue;
                                const bool aabb_box = sm.geom.getType() == PxGeometryType::eBOX && is_identity_quat(wp.q);
                                if (fast_shape_overlap(ts.geom, ts.world_pose, ts.bounds, ts.is_aabb_box,
                                                       ts.center_inside, sm.geom, wp, sb, aabb_box,
                                                       sm.center_inside)) {
                                    entry.dyn_pairs.push_back(
                                        {da.id,
                                         {std::min(ts.collider, sm.collider), std::max(ts.collider, sm.collider)}});
                                }
                            }
                        }
                        continue;
                    }
                    auto data = query_filter({mask, mask});
                    data.flags = PxQueryFlag::eNO_BLOCK | PxQueryFlag::ePREFILTER;
                    if (st) data.flags |= PxQueryFlag::eSTATIC;
                    if (dyn) data.flags |= PxQueryFlag::eDYNAMIC;
                    DynTriggerHits hits(dy, ts.sim_filter, ts.collider, impl_->ignored,
                                        entry.static_pairs, entry.dyn_pairs);
                    impl_->scene->overlap(ts.geom.any(), ts.world_pose, hits, data, &hits);
                }
                entry.last_static_epoch = sa_epoch;
                entry.last_static_bulk_epoch = sb_epoch;
            } else if (ev.need_inc_static) {
                if (!entry.static_pairs.empty() && !dirty_or_removed_st_set.empty()) {
                    entry.static_pairs.erase(
                        std::remove_if(entry.static_pairs.begin(), entry.static_pairs.end(),
                                       [&](const DynTriggerPair& sp) {
                                           return dirty_or_removed_st_set.contains(sp.other_body);
                                       }),
                        entry.static_pairs.end());
                }
                const uint32_t eff_static_actor = entry.any_trigger_listen ? any_static : st_listen_mask;
                if ((eff_static_actor & entry.mask_union) != 0 && !entry.trigger_shapes.empty() && !dirty_st.empty()) {
                    for (const auto& ds : dirty_st) {
                        if (!entry.any_trigger_listen && !ds.any_trigger_listen) continue;
                        if ((entry.mask_union & ds.layer_union) == 0 || (entry.layer_union & ds.mask_union) == 0)
                            continue;
                        if (!entry.bounds.intersects(ds.bounds)) continue;
                        const Impl::CachedDynShape* sshapes = dirty_st_shapes.data() + ds.first_shape;
                        for (const auto& ts : entry.trigger_shapes) {
                            if (!ts.trigger_listen && !ds.any_trigger_listen) continue;
                            if ((ts.sim_filter.word1 & ds.layer_union) == 0 ||
                                (ts.sim_filter.word0 & ds.mask_union) == 0)
                                continue;
                            if (!ts.bounds.intersects(ds.bounds)) continue;
                            for (uint32_t si = 0; si < ds.shape_count; ++si) {
                                const auto& ss = sshapes[si];
                                if (!ts.trigger_listen && !ss.trigger_listen) continue;
                                if (!shapes_collide(ts.sim_filter, ts.collider, ss.sim_filter, ss.collider,
                                                    impl_->ignored))
                                    continue;
                                if (!ts.bounds.intersects(ss.bounds)) continue;
                                if (fast_shape_overlap(ts.geom, ts.world_pose, ts.bounds, ts.is_aabb_box,
                                                       ts.center_inside, ss.geom, ss.world_pose, ss.bounds,
                                                       ss.is_aabb_box, ss.center_inside)) {
                                    entry.static_pairs.push_back(
                                        {ds.id,
                                         {std::min(ts.collider, ss.collider), std::max(ts.collider, ss.collider)}});
                                }
                            }
                        }
                    }
                }
                entry.last_static_epoch = sa_epoch;
            }

            if (!ev.need_full_dyn && have_inc_dyn_work) {
                if (!entry.dyn_pairs.empty() && !dirty_or_removed_set.empty()) {
                    entry.dyn_pairs.erase(
                        std::remove_if(entry.dyn_pairs.begin(), entry.dyn_pairs.end(),
                                       [&](const DynTriggerPair& dp) {
                                           return dirty_or_removed_set.contains(dp.other_body);
                                       }),
                        entry.dyn_pairs.end());
                }
                const uint32_t eff_dyn_actor = entry.any_trigger_listen ? any_dynamic : dyn_listen_mask;
                if ((eff_dyn_actor & entry.mask_union) != 0 && !entry.trigger_shapes.empty() && !dirty_dyn.empty()) {
                    for (const auto& d : dirty_dyn) {
                        if (d.actor == dy) continue;
                        if (!entry.any_trigger_listen && !d.any_trigger_listen) continue;
                        if ((entry.mask_union & d.layer_union) == 0 || (entry.layer_union & d.mask_union) == 0)
                            continue;
                        if (!entry.bounds.intersects(d.bounds)) continue;
                        const Impl::CachedDynShape* dshapes = dirty_shapes.data() + d.first_shape;
                        for (const auto& ts : entry.trigger_shapes) {
                            if (!ts.trigger_listen && !d.any_trigger_listen) continue;
                            if ((ts.sim_filter.word1 & d.layer_union) == 0 ||
                                (ts.sim_filter.word0 & d.mask_union) == 0)
                                continue;
                            if (!ts.bounds.intersects(d.bounds)) continue;
                            for (uint32_t si = 0; si < d.shape_count; ++si) {
                                const auto& ds = dshapes[si];
                                if (!ts.trigger_listen && !ds.trigger_listen) continue;
                                if (!shapes_collide(ts.sim_filter, ts.collider, ds.sim_filter, ds.collider,
                                                    impl_->ignored))
                                    continue;
                                if (!ts.bounds.intersects(ds.bounds)) continue;
                                if (fast_shape_overlap(ts.geom, ts.world_pose, ts.bounds, ts.is_aabb_box,
                                                       ts.center_inside, ds.geom, ds.world_pose, ds.bounds,
                                                       ds.is_aabb_box, ds.center_inside)) {
                                    entry.dyn_pairs.push_back(
                                        {d.id,
                                         {std::min(ts.collider, ds.collider), std::max(ts.collider, ds.collider)}});
                                }
                            }
                        }
                    }
                }
            }
        };

#ifdef __vita__
        static constexpr size_t kMinParallelDtWork = 6;
#else
        static constexpr size_t kMinParallelDtWork = 12;
#endif
        const bool run_dt_par = impl_->parallel_dispatch && !dt_work.empty() &&
                                (impl_->force_parallel_triggers_for_test || pxov_entries >= 2 ||
                                 dt_work.size() >= kMinParallelDtWork);
        if (run_dt_par) {
            if (pxov_entries > 0) {
                // Commit pending PhysX SQ pruner updates ONCE on the main thread before any worker
                // calls scene->overlap(). ensure_pruners_built() only forces full tree rebuilds above
                // kQuery*RebuildThreshold; without flushQueryUpdates(), mSQManager.mPrunerNeedsUpdating
                // stays true and concurrent overlap() workers race inside SqSceneQueryManager::flushUpdates()
                // (which reads mPrunerNeedsUpdating without an acquire barrier on weakly-ordered ARMv7
                // while flushShapes()/pruner->commit() mutates SQ tree pools).
                impl_->scene->flushQueryUpdates();
                ++impl_->sq_flushes_before_parallel;
            }
            ++impl_->parallel_trigger_dispatches;
            struct DtWorkCtx {
                const uint32_t* indices;
                decltype(eval_dyn_trigger_entry)* fn;
            } dctx{dt_work.data(), &eval_dyn_trigger_entry};
            impl_->parallel_dispatch(&dctx, dt_work.size(), [](void* raw, size_t i, uint32_t) {
                auto& c = *static_cast<DtWorkCtx*>(raw);
                (*c.fn)(c.indices[i]);
            });
        } else {
            for (uint32_t idx : dt_work) eval_dyn_trigger_entry(idx);
        }

        // Gather in exact deterministic index order on the main thread.
        for (const auto& entry : impl_->dynamic_trigger_actors) {
            for (const auto& sp : entry.static_pairs) pairs.push_back(sp.pair);
            for (const auto& dp : entry.dyn_pairs) pairs.push_back(dp.pair);
        }
    } else {
        impl_->removed_dynamic_bodies.clear();
        impl_->dirty_static_bodies.clear();
        impl_->dirty_static_set.clear();
        impl_->removed_static_bodies.clear();
        impl_->removed_static_set.clear();
    }

    impl_->clear_moved_dynamic();

    // CharacterController proxies have eSCENE_QUERY_SHAPE cleared so dynamic queries never see them;
    // test each upright controller capsule directly against our cached static & dynamic trigger shapes,
    // caching per-controller static-trigger overlaps across steps when the controller is stationary.
    for (const auto& [id, centry] : impl_->controllers) {
        auto& c = static_cast<const PxCapsuleController&>(*centry.controller);
        const PxShape& source = proxy(c);
        const auto c_filter = source.getSimulationFilterData();
        const uint32_t c_layer = c_filter.word0;
        const uint32_t c_mask = c_filter.word1;
        if (!c_layer || !c_mask) {
            if (centry.st_cache_valid) {
                centry.st_trig_pairs.clear();
                centry.st_cache_valid = false;
            }
            continue;
        }
        const bool ctrl_listen = (c_filter.word2 & kFilterTriggerListen) != 0;
        const uint32_t ca = collider_id(source);
        const float cr = c.getRadius();
        const float chh = c.getHeight() * 0.5f;
        const PxVec3 cp = px(centre(c));
        const bool same_ctrl =
            centry.st_cache_valid &&
            centry.last_cp.x == cp.x && centry.last_cp.y == cp.y && centry.last_cp.z == cp.z &&
            centry.last_cr == cr && centry.last_chh == chh &&
            centry.last_collider == ca &&
            centry.last_filter.word0 == c_filter.word0 &&
            centry.last_filter.word1 == c_filter.word1 &&
            centry.last_filter.word2 == c_filter.word2;
        const PxBounds3 cb = same_ctrl
            ? centry.last_bounds
            : PxBounds3(PxVec3(cp.x - cr, cp.y - chh - cr, cp.z - cr),
                        PxVec3(cp.x + cr, cp.y + chh + cr, cp.z + cr));
        bool have_cgeom = false;
        PxTransform cpose(PxIdentity);
        PxGeometryHolder cgeom;
        auto ensure_cgeom = [&]() {
            if (!have_cgeom) {
                cpose = PxTransform(cp, PxQuat(PxHalfPi, PxVec3(0, 0, 1)));
                cgeom.storeAny(PxCapsuleGeometry(cr, chh));
                have_cgeom = true;
            }
        };

        if (!st_active || impl_->static_trigger_total_shapes == 0) {
            if (centry.st_cache_valid) {
                centry.st_trig_pairs.clear();
                centry.st_cache_valid = false;
            }
        } else {
            auto test_ctrl_stc = [&](const Impl::StaticTriggerCache& stc) {
                ++impl_->controller_static_trigger_tests;
                if ((c_mask & stc.layer_union) == 0 || (c_layer & stc.mask_union) == 0) return;
                if (!ctrl_listen && !stc.any_trigger_listen) return;
                if (!cb.intersects(stc.bounds)) return;
                for (const auto& ts : stc.shapes) {
                    if (!ctrl_listen && !ts.trigger_listen) continue;
                    if (!shapes_collide(c_filter, ca, ts.sim_filter, ts.collider, impl_->ignored)) continue;
                    if (!cb.intersects(ts.bounds)) continue;
                    ensure_cgeom();
                    if (fast_shape_overlap(cgeom, cpose, cb, false, true, ts.geom, ts.world_pose, ts.bounds,
                                           ts.is_aabb_box, ts.center_inside)) {
                        centry.st_trig_pairs.push_back({stc.id, {std::min(ca, ts.collider), std::max(ca, ts.collider)}});
                    }
                }
            };

            if (same_ctrl && centry.last_st_bulk_epoch == st_bulk_epoch) {
                // Stationary controller with valid static-trigger cache: skip scanning completely when
                // no static triggers changed, or incrementally update only against dirty/removed ones.
                if (any_st_struct_change || centry.last_st_change_epoch != st_change_epoch) {
                    if (!centry.st_trig_pairs.empty() && !dirty_or_removed_st_set.empty()) {
                        centry.st_trig_pairs.erase(
                            std::remove_if(centry.st_trig_pairs.begin(), centry.st_trig_pairs.end(),
                                           [&](const DynTriggerPair& dp) {
                                               return dirty_or_removed_st_set.contains(dp.other_body);
                                           }),
                            centry.st_trig_pairs.end());
                    }
                    if (!dirty_st_indices.empty() &&
                        (ctrl_listen || dirty_st_any_listen) &&
                        (c_mask & dirty_st_layers) != 0 &&
                        (c_layer & dirty_st_masks) != 0 &&
                        cb.intersects(dirty_st_union_bounds)) {
                        for (uint32_t si : dirty_st_indices) {
                            test_ctrl_stc(impl_->static_trigger_actors[si]);
                        }
                    }
                    centry.last_st_change_epoch = st_change_epoch;
                }
            } else {
                centry.st_trig_pairs.clear();
                const uint32_t st_eff_l = ctrl_listen ? impl_->static_trigger_layer_union
                                                      : impl_->static_trigger_listen_layer_union;
                const uint32_t st_eff_m = ctrl_listen ? impl_->static_trigger_mask_union
                                                      : impl_->static_trigger_listen_mask_union;
                const PxBounds3& st_eff_b = ctrl_listen ? impl_->static_trigger_union_bounds
                                                        : impl_->static_trigger_listen_union_bounds;
                if ((c_mask & st_eff_l) != 0 && (c_layer & st_eff_m) != 0 && cb.intersects(st_eff_b)) {
                    impl_->visit_static_triggers(cb, ctrl_listen, test_ctrl_stc);
                }
                centry.last_cp = cp;
                centry.last_cr = cr;
                centry.last_chh = chh;
                centry.last_bounds = cb;
                centry.last_filter = c_filter;
                centry.last_collider = ca;
                centry.last_st_change_epoch = st_change_epoch;
                centry.last_st_bulk_epoch = st_bulk_epoch;
                centry.st_cache_valid = true;
            }
            for (const auto& p : centry.st_trig_pairs) pairs.push_back(p.pair);
        }

        for (const auto& entry : impl_->dynamic_trigger_actors) {
            if (entry.trigger_shapes.empty()) continue;
            if (!ctrl_listen && !entry.any_trigger_listen) continue;
            if ((c_mask & entry.layer_union) == 0 || (c_layer & entry.mask_union) == 0) continue;
            if (!cb.intersects(entry.bounds)) continue;
            for (const auto& ts : entry.trigger_shapes) {
                if (!ctrl_listen && !ts.trigger_listen) continue;
                if (!shapes_collide(c_filter, ca, ts.sim_filter, ts.collider, impl_->ignored)) continue;
                if (!cb.intersects(ts.bounds)) continue;
                ensure_cgeom();
                if (fast_shape_overlap(cgeom, cpose, cb, false, true, ts.geom, ts.world_pose, ts.bounds,
                                       ts.is_aabb_box, ts.center_inside)) {
                    pairs.emplace_back(std::min(ca, ts.collider), std::max(ca, ts.collider));
                }
            }
        }
    }
    if (pairs.size() > 1) {
        auto& keys = impl_->trig_pair_keys;
        keys.resize(pairs.size());
        for (size_t i = 0; i < pairs.size(); ++i)
            keys[i] = (uint64_t(pairs[i].first) << 32) | uint64_t(pairs[i].second);
        std::sort(keys.begin(), keys.end());
        size_t out = 0;
        uint64_t prev = ~uint64_t(0);
        for (uint64_t k : keys) {
            if (k != prev) {
                pairs[out++] = {uint32_t(k >> 32), uint32_t(k)};
                prev = k;
            }
        }
        pairs.resize(out);
    }
    impl_->pairs_current = true;
    return pairs;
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
    desc.slopeLimit = c.slope_limit_degrees == 90 ? 0 : detmath::cos(c.slope_limit_degrees * (PxPi / 180));
    if (!desc.isValid()) return no_controller;

    if (!w.manager) w.manager.reset(PxCreateControllerManager(*w.scene));
    if (!w.manager) return no_controller;
    Owned<PxController> controller{w.manager->createController(desc)};
    if (!controller) return no_controller;
    auto& shape = proxy(*controller);
    // The smaller simulation proxy has no BodyId and trails immediate motion until step().
    shape.setFlag(PxShapeFlag::eSCENE_QUERY_SHAPE, false);
    shape.userData = reinterpret_cast<void*>(uintptr_t(c.collider));
    uint32_t word2 = (c.collider && w.ignored.has_any(c.collider)) ? kFilterHasIgnored : 0;
    if (c.trigger_listen) word2 |= kFilterTriggerListen;
    shape.setSimulationFilterData(PxFilterData(1u << c.layer, c.collision_mask, word2, 0));
    w.register_collider_shape(c.collider, &shape);
    const auto id = ControllerId(w.next_controller++);
    Impl::ControllerEntry centry;
    centry.controller = std::move(controller);
    w.controllers.emplace(id, std::move(centry));
    w.pairs_current = false;
    return id;
}

bool Scene::remove_controller(ControllerId id) {
    auto it = impl_->controllers.find(id);
    if (it == impl_->controllers.end()) return false;
    auto& shape = proxy(*it->second.controller);
    impl_->unregister_collider_shape(collider_id(shape), &shape);
    impl_->controllers.erase(it);
    impl_->pairs_current = false;
    return true;
}

std::optional<Vector3> Scene::controller_position(ControllerId id) const {
    auto it = impl_->controllers.find(id);
    if (it == impl_->controllers.end()) return {};
    return centre(*it->second.controller);
}

std::optional<ControllerMove> Scene::move_controller(ControllerId id, Vector3 displacement, float seconds,
                                                     float min_distance, const uint32_t* ignored_colliders,
                                                     size_t ignored_collider_count) {
    auto it = impl_->controllers.find(id);
    if (it == impl_->controllers.end() || !px(displacement).isFinite() ||
        !(seconds > 0) || !std::isfinite(seconds) || min_distance < 0 || !std::isfinite(min_distance))
        return {};

    auto& centry = it->second;
    auto& c = *centry.controller;
    size_t nz_count = 0;
    for (size_t i = 0; i < ignored_collider_count; ++i)
        if (ignored_colliders && ignored_colliders[i] != 0) ++nz_count;
    bool extra_changed = (nz_count != centry.last_extra_ignored.size());
    if (!extra_changed && nz_count != 0) {
        size_t k = 0;
        for (size_t i = 0; i < ignored_collider_count; ++i) {
            const uint32_t cid = ignored_colliders[i];
            if (!cid) continue;
            if (centry.last_extra_ignored[k++] != cid) {
                extra_changed = true;
                break;
            }
        }
    }
    if (extra_changed) {
        c.invalidateCache();
        centry.last_extra_ignored.clear();
        for (size_t i = 0; i < ignored_collider_count; ++i) {
            const uint32_t cid = ignored_colliders ? ignored_colliders[i] : 0;
            if (cid) centry.last_extra_ignored.push_back(cid);
        }
    }
    ControllerFilter filter(c, impl_->ignored, centry.last_extra_ignored.data(),
                            centry.last_extra_ignored.size());
    const uint32_t solid_mask = filter.self.word1;
    impl_->ensure_pruners_built((impl_->static_solid_mask & solid_mask) != 0,
                                (impl_->dynamic_solid_mask & solid_mask) != 0);
    // Reject triggers and layers excluded by the controller's own mask in PhysX's fast filter equation
    // before invoking ControllerFilter::preFilter (which still enforces symmetric layer collision).
    const PxFilterData query_data(filter.self.word1, 0, 0, 0);
    const PxFilterData* qfd = filter.self.word1 ? &query_data : nullptr;
    impl_->pairs_current = false;
    const auto hits = c.move(px(displacement), min_distance, seconds, PxControllerFilters(qfd, &filter, &filter));
    ControllerMove result{centre(c), 0};
    if (hits & PxControllerCollisionFlag::eCOLLISION_SIDES) result.flags |= ControllerMove::Sides;
    if (hits & PxControllerCollisionFlag::eCOLLISION_UP) result.flags |= ControllerMove::Above;
    if (hits & PxControllerCollisionFlag::eCOLLISION_DOWN) result.flags |= ControllerMove::Below;
    return result;
}

std::optional<Hit> Scene::raycast(Vector3 origin, Vector3 direction, float distance, QueryMask mask,
                                  InitialOverlap initial, bool hit_backfaces) const {
    auto& cached = impl_->ray;
    const PxTransform start(px(origin));
    const auto raw_dir = px(direction);
    if (cached.matches(start, PxVec3(0), raw_dir, distance, mask, initial, hit_backfaces)) return cached.result;
    auto dir = raw_dir;
    if (!start.p.isFinite() || !valid_cast(dir, distance, mask)) return {};
    auto data = query_filter(mask, initial);
    std::optional<Hit> result;
    if (impl_->prepare_query(mask, data)) {
        PxRaycastBuffer hits;
        CastFilter filter;
        PxHitFlags hit_flags = PxHitFlag::ePOSITION | PxHitFlag::eNORMAL;
        if (hit_backfaces) hit_flags |= PxHitFlag::eMESH_BOTH_SIDES;
        if (impl_->scene->raycast(start.p, dir, distance, hits, hit_flags, data, &filter))
            result = convert_hit(hits.block);
    }
    cached = {start, PxVec3(0), raw_dir, distance, mask, initial, hit_backfaces, result, true};
    return result;
}

bool Scene::raycast_any(Vector3 origin, Vector3 direction, float distance, QueryMask mask,
                        InitialOverlap initial, bool hit_backfaces) const {
    auto dir = px(direction);
    if (!px(origin).isFinite() || !valid_cast(dir, distance, mask)) return false;
    auto data = query_filter(mask, initial);
    if (!impl_->prepare_query(mask, data)) return false;
    PxRaycastBuffer hits;
    CastFilter filter;
    data.flags |= PxQueryFlag::eANY_HIT;
    const PxHitFlags hit_flags = hit_backfaces ? PxHitFlags(PxHitFlag::eMESH_BOTH_SIDES) : PxHitFlags(0);
    return impl_->scene->raycast(px(origin), dir, distance, hits, hit_flags, data, &filter);
}

std::optional<Hit> Scene::sweep(const Shape& shape, Pose start, Vector3 direction, float distance, QueryMask mask,
                                InitialOverlap initial, bool hit_backfaces) const {
    const auto* box = std::get_if<Box>(&shape);
    auto& cached = impl_->box_sweep;
    const auto pose = px(start);
    const auto raw_dir = px(direction);
    if (box && cached.matches(pose, px(box->half_extents), raw_dir, distance, mask, initial, hit_backfaces))
        return cached.result;

    auto dir = raw_dir;
    if (!pose.isValid() || !valid_cast(dir, distance, mask)) return {};
    auto cast = [&](const PxGeometry& geometry, const PxTransform& transform) -> std::optional<Hit> {
        const bool want_static =
            ((impl_->static_solid_mask & mask.solids) | (impl_->static_trigger_mask & mask.triggers)) != 0;
        const bool want_dynamic =
            ((impl_->dynamic_solid_mask & mask.solids) | (impl_->dynamic_trigger_mask & mask.triggers)) != 0;
        if (!want_static && !want_dynamic) return {};
        PxHitFlags hit_flags = PxHitFlag::ePOSITION | PxHitFlag::eNORMAL;
        if (hit_backfaces) hit_flags |= PxHitFlag::eMESH_BOTH_SIDES;
        if (!want_static && want_dynamic) {
            std::optional<Hit> direct_hit;
            if (impl_->try_direct_dynamic_sweep(geometry, transform, dir, distance, mask, initial, hit_flags,
                                                direct_hit)) {
                return direct_hit;
            }
        }
        auto data = query_filter(mask, initial);
        if (!impl_->prepare_query(mask, data)) return {};
        PxSweepBuffer hits;
        CastFilter filter;
        if (!impl_->scene->sweep(geometry, transform, dir, distance, hits, hit_flags, data, &filter))
            return {};
        return convert_hit(hits.block);
    };
    if (box) {
        const PxBoxGeometry geometry(px(box->half_extents));
        if (!geometry.isValid()) return {};
        cached = {pose, geometry.halfExtents, raw_dir, distance, mask, initial, hit_backfaces, cast(geometry, pose), true};
        return cached.result;
    }
    Geometry geom;
    if (!geom.init(shape)) return {};
    return cast(geom.value.any(), pose * geom.local);
}

void Scene::raycast_all(Vector3 origin, Vector3 direction, float distance, QueryMask mask,
                        InitialOverlap initial, Visitor visit, void* context, bool hit_backfaces) const {
    auto dir = px(direction);
    if (!visit || !px(origin).isFinite() || !valid_cast(dir, distance, mask)) return;
    auto data = query_filter(mask, initial);
    if (!impl_->prepare_query(mask, data)) return;
    AllHits<PxRaycastHit> hits(visit, context);
    // PhysX 4.1 eNO_BLOCK also turns post-filter rejections into touches.
    // Return touches directly to keep initially overlapping shapes excluded.
    CastFilter filter(PxQueryHitType::eTOUCH);
    PxHitFlags hit_flags = PxHitFlag::ePOSITION | PxHitFlag::eNORMAL;
    if (hit_backfaces) hit_flags |= PxHitFlag::eMESH_BOTH_SIDES;
    impl_->scene->raycast(px(origin), dir, distance, hits, hit_flags, data, &filter);
}

void Scene::sweep_all(const Shape& shape, Pose start, Vector3 direction, float distance, QueryMask mask,
                      InitialOverlap initial, Visitor visit, void* context, bool hit_backfaces) const {
    Geometry geom;
    auto dir = px(direction);
    if (!visit || !px(start).isValid() || !valid_cast(dir, distance, mask) || !geom.init(shape)) return;
    auto data = query_filter(mask, initial);
    if (!impl_->prepare_query(mask, data)) return;
    AllHits<PxSweepHit> hits(visit, context);
    CastFilter filter(PxQueryHitType::eTOUCH);
    PxHitFlags hit_flags = PxHitFlag::ePOSITION | PxHitFlag::eNORMAL;
    if (hit_backfaces) hit_flags |= PxHitFlag::eMESH_BOTH_SIDES;
    impl_->scene->sweep(geom.value.any(), px(start) * geom.local, dir, distance, hits, hit_flags, data, &filter);
}

void Scene::overlap_all(const Shape& shape, Pose pose, QueryMask mask, Visitor visit, void* context) const {
    Geometry geom;
    if (!visit || !(mask.solids | mask.triggers) || !px(pose).isValid() || !geom.init(shape)) return;
    auto data = query_filter(mask);
    if (!impl_->prepare_query(mask, data)) return;
    AllHits<PxOverlapHit> hits(visit, context);
    data.flags |= PxQueryFlag::eNO_BLOCK;
    impl_->scene->overlap(geom.value.any(), px(pose) * geom.local, hits, data);
}

std::vector<BodyId> Scene::overlap(const Shape& shape, Pose pose, QueryMask mask) const {
    std::vector<BodyId> ids;
    overlap_all(shape, pose, mask, [](void* ctx, const Hit& hit) {
        static_cast<std::vector<BodyId>*>(ctx)->push_back(hit.body);
        return true;
    }, &ids);
    return ids;
}

}  // namespace radical::physics3d
