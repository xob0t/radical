// object_cast / fast_object_cast: every class_id trait agrees with RTTI on every kind of object, and a micro-benchmark of
// Behaviour.enabled's read path before (#491: an RTTI dynamic_cast<Placeholder*> per call) and after (class_id tests).
// The benchmark only prints; set RADICAL_CAST_BENCH_ITERS to change its length (0 skips it).
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "animation/objects.h"
#include "core/object.h"
#include "core/profile.h"
#include "render/camera.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
        std::fflush(stdout);
    }
}

template <class T>
void expect_cast_matches_rtti(Object* o, const char* what) {
    expect(fast_object_cast<T>(o) == dynamic_cast<T*>(o), what);
    const Object* c = o;
    expect(fast_object_cast<T>(c) == dynamic_cast<const T*>(c), what);
    expect(object_cast<T>(reinterpret_cast<intptr_t>(o)) == dynamic_cast<T*>(o), what);
}

void expect_all_casts(Object* o, const char* what) {
    expect_cast_matches_rtti<Object>(o, what);
    expect_cast_matches_rtti<GameObject>(o, what);
    expect_cast_matches_rtti<Component>(o, what);
    expect_cast_matches_rtti<Transform>(o, what);
    expect_cast_matches_rtti<RectTransform>(o, what);
    expect_cast_matches_rtti<Behaviour>(o, what);
    expect_cast_matches_rtti<MonoBehaviour>(o, what);
    expect_cast_matches_rtti<Placeholder>(o, what);
    expect_cast_matches_rtti<Camera>(o, what);
    expect_cast_matches_rtti<Animator>(o, what);
    expect_cast_matches_rtti<AnimationClip>(o, what);
    expect_cast_matches_rtti<RuntimeAnimatorController>(o, what);
}

// Behaviour.enabled's read before this change (bindings/core.cpp after #491): RTTI for the placeholder, then a second
// lookup and the Behaviour class_id test.
__attribute__((noinline)) bool enabled_rtti(intptr_t self) {
    auto* p = dynamic_cast<Placeholder*>(object_from_ptr(self));
    if (p && p->enabled >= 0) return p->enabled != 0;
    Behaviour* b = object_cast<Behaviour>(self);
    return b && b->enabled;
}

// ...and now: one lookup, class_id tests only.
__attribute__((noinline)) bool enabled_class_id(intptr_t self) {
    Object* o = object_from_ptr(self);
    if (Placeholder* p = fast_object_cast<Placeholder>(o)) return p->enabled > 0;
    Behaviour* b = fast_object_cast<Behaviour>(o);
    return b && b->enabled;
}

template <class F>
double ns_per_call(F f, const std::vector<intptr_t>& objs, long iters, long& sink) {
    const auto t0 = std::chrono::steady_clock::now();
    const size_t n = objs.size();
    for (long i = 0; i < iters; i++) sink += f(objs[size_t(i) % n]);
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / double(iters);
}

}  // namespace

RADICAL_TEST_MAIN() {
    profile::set_main_thread();  // object_from_ptr's main-thread cache, as in the player

    auto* go = new GameObject();
    auto* tr = new Transform();
    auto* rt = new RectTransform();
    auto* mb = new MonoBehaviour();
    auto* cam = new Camera();
    auto* anim = new Animator();
    auto* clip = new AnimationClip();
    auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    auto* over = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    auto* ph_on = new Placeholder();
    ph_on->component = true;
    ph_on->enabled = 1;
    auto* ph_off = new Placeholder();
    ph_off->component = true;
    ph_off->enabled = 0;
    auto* ph_plain = new Placeholder();  // not a Behaviour: enabled stays -1

    struct Case {
        Object* o;
        const char* what;
    };
    const Case cases[] = {
        {go, "casts of a GameObject match RTTI"},
        {tr, "casts of a Transform match RTTI"},
        {rt, "casts of a RectTransform match RTTI"},
        {mb, "casts of a MonoBehaviour match RTTI"},
        {cam, "casts of a Camera match RTTI"},
        {anim, "casts of an Animator match RTTI"},
        {clip, "casts of an AnimationClip match RTTI"},
        {ctrl, "casts of an AnimatorController match RTTI"},
        {over, "casts of an AnimatorOverrideController match RTTI"},
        {ph_on, "casts of an enabled Behaviour Placeholder match RTTI"},
        {ph_off, "casts of a disabled Behaviour Placeholder match RTTI"},
        {ph_plain, "casts of a non-Behaviour Placeholder match RTTI"},
    };
    for (const Case& c : cases) expect_all_casts(c.o, c.what);
    expect(fast_object_cast<Placeholder>(static_cast<Object*>(nullptr)) == nullptr, "a null Object casts to null");
    expect(object_cast<Behaviour>(0) == nullptr, "a null pointer casts to null");

    // Both enabled paths agree on every object, including placeholders and objects that aren't Behaviours.
    mb->enabled = true;
    cam->enabled = false;
    for (const Case& c : cases)
        expect(enabled_rtti(reinterpret_cast<intptr_t>(c.o)) == enabled_class_id(reinterpret_cast<intptr_t>(c.o)),
               "enabled reads the same through RTTI and class_id");
    expect(enabled_class_id(reinterpret_cast<intptr_t>(ph_on)), "an enabled placeholder reads enabled");
    expect(!enabled_class_id(reinterpret_cast<intptr_t>(ph_off)), "a disabled placeholder reads disabled");
    expect(!enabled_class_id(reinterpret_cast<intptr_t>(ph_plain)), "a non-Behaviour placeholder reads disabled");
    expect(enabled_class_id(reinterpret_cast<intptr_t>(mb)), "an enabled MonoBehaviour reads enabled");
    expect(!enabled_class_id(reinterpret_cast<intptr_t>(cam)), "a disabled Camera reads disabled");

    // Micro-benchmark: scripts mostly read MonoBehaviours' enabled, with the odd engine Behaviour and placeholder.
    long iters = 20'000'000;
    if (const char* e = std::getenv("RADICAL_CAST_BENCH_ITERS")) iters = std::atol(e);
    if (iters > 0) {
        std::vector<intptr_t> objs;
        for (int i = 0; i < 14; i++) objs.push_back(reinterpret_cast<intptr_t>(mb));
        objs.push_back(reinterpret_cast<intptr_t>(cam));
        objs.push_back(reinterpret_cast<intptr_t>(ph_on));
        long sink = 0;
        ns_per_call(enabled_rtti, objs, iters / 10, sink);  // warm up
        const double before = ns_per_call(enabled_rtti, objs, iters, sink);
        const double after = ns_per_call(enabled_class_id, objs, iters, sink);
        std::printf("Behaviour.enabled read: RTTI %.2f ns/call, class_id %.2f ns/call (%.2fx), %ld calls (sink %ld)\n",
                    before, after, after > 0 ? before / after : 0.0, iters, sink);
    }

    for (Object* o : {static_cast<Object*>(ph_plain), static_cast<Object*>(ph_off), static_cast<Object*>(ph_on),
                      static_cast<Object*>(over), static_cast<Object*>(ctrl), static_cast<Object*>(clip),
                      static_cast<Object*>(anim), static_cast<Object*>(cam), static_cast<Object*>(mb),
                      static_cast<Object*>(rt), static_cast<Object*>(tr), static_cast<Object*>(go)})
        delete o;

    std::printf("object_cast: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
