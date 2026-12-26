// Opt-in x64 microbenchmark for the tick_dispatch fake managed runtime.
// Run radical_tick_dispatch_test with --dispatch, --waits, --icalls or --mixed.
// Time whole deterministic frames between successive first FixedUpdate callbacks.
constexpr int kBenchFrames = 1101;
constexpr int kActive = 600;
FakeClass bench_clock, bench_script, bench_iterator, bench_seconds, bench_end, bench_handle;
using Clock = std::chrono::steady_clock;
std::vector<double> samples;
bool bench_waits, bench_icalls;
int updates, moves, matches;

void setup_benchmark(const std::string& mode) {
    bench_waits = mode == "--waits" || mode == "--mixed";
    bench_icalls = mode == "--icalls" || mode == "--mixed";
    expect(bench_waits || bench_icalls || mode == "--dispatch", "valid benchmark mode");
    samples.reserve(kBenchFrames);
    register_class(bench_clock, "Bench", "Clock", g_game_img.name, &g_ue_mono_behaviour);
    register_class(bench_script, "Bench", "Tick", g_game_img.name, &g_ue_mono_behaviour);
    register_class(bench_iterator, "Bench", "Iterator", g_game_img.name, &g_sys_object);
    register_class(bench_seconds, "UnityEngine", "WaitForSeconds", g_unity_img.name, &g_sys_object);
    register_class(bench_end, "UnityEngine", "WaitForEndOfFrame", g_unity_img.name, &g_sys_object);
    register_class(bench_handle, "UnityEngine", "Coroutine", g_unity_img.name, &g_sys_object);
    bench_seconds.fields.push_back({"m_Seconds", 16});
    bench_handle.fields.push_back({"m_Ptr", 16});
    add_method(bench_clock, "FixedUpdate", [](void*, void**) -> Il2CppObject* {
        static auto last = Clock::now();
        const auto now = Clock::now();
        if (player::state.frame_count > 101)
            samples.push_back(std::chrono::duration<double, std::micro>(now - last).count());
        last = now;
        return nullptr;
    });
    add_method(bench_iterator, "MoveNext", [](void*, void**) -> Il2CppObject* {
        static uint8_t boxed[64]{};
        boxed[managed::object_header_size()] = 1;
        ++moves;
        return reinterpret_cast<Il2CppObject*>(boxed);
    });
    add_method(bench_iterator, "get_Current", [](void* self, void**) {
        Il2CppObject* wait;
        std::memcpy(&wait, static_cast<char*>(self) + 16, sizeof wait);
        return wait;
    });
    for (const char* msg : {"FixedUpdate", "LateUpdate"})
        add_method(bench_script, msg, [](void*, void**) -> Il2CppObject* { return nullptr; });
    add_method(bench_script, "Update", [](void* self, void**) -> Il2CppObject* {
        ++updates;
        if (!bench_icalls) return nullptr;
        using Point = void (*)(intptr_t, const Vector3*, Vector3*);
        static const auto position = test::test_icall<void (*)(intptr_t, Vector3*)>(
            "UnityEngine.Transform::get_position_Injected(System.IntPtr,UnityEngine.Vector3&)");
        static const auto rotation = test::test_icall<void (*)(intptr_t, Quaternion*)>(
            "UnityEngine.Transform::get_rotation_Injected(System.IntPtr,UnityEngine.Quaternion&)");
        static const auto transform = test::test_icall<Point>(
            "UnityEngine.Transform::TransformPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)");
        static const auto inverse = test::test_icall<Point>(
            "UnityEngine.Transform::InverseTransformPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)");
        static const auto active = test::test_icall<bool (*)(intptr_t)>(
            "UnityEngine.GameObject::get_activeInHierarchy_Injected(System.IntPtr)");
        static const auto tag = test::test_icall<bool (*)(intptr_t, managed::ManagedSpanWrapper*)>(
            "UnityEngine.GameObject::CompareTag_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
        auto* go = reinterpret_cast<MonoBehaviour*>(managed::cached_ptr(static_cast<Il2CppObject*>(self)))->game_object;
        const auto t = reinterpret_cast<intptr_t>(go->transform());
        char16_t name[] = u"Target";
        managed::ManagedSpanWrapper span{name, 6};
        for (int i = 0; i < 3; ++i) {
            Vector3 p, q;
            Quaternion r;
            position(t, &p);
            rotation(t, &r);
            transform(t, &p, &q);
            inverse(t, &q, &p);
            matches += active(reinterpret_cast<intptr_t>(go)) && tag(reinterpret_cast<intptr_t>(go), &span);
        }
        return nullptr;
    });
    for (auto& m : bench_script.methods) m.direct_void0 = true;
}

void load_benchmark(int32_t) {
    attach_ticker("Clock", bench_clock);
    auto* parent = make_go("Root")->transform();
    parent->set_local_rotation({0, 0, 0.6f, 0.8f});
    for (int i = 0; i < 800; ++i) {
        auto* mb = attach_ticker("Tick", bench_script, i < kActive);
        auto* go = mb->game_object;
        go->set_tag("Target");
        go->transform()->set_parent(parent, false);
        go->transform()->set_local_position({float(i), 1, 2});
        if (bench_waits && i < kActive) {
            auto* en = il2cpp::il2cpp_object_new(as_il2cpp(&bench_iterator));
            auto* wait = il2cpp::il2cpp_object_new(as_il2cpp(i % 8 ? &bench_seconds : &bench_end));
            const float seconds = 1000.f + float(i % 11);
            std::memcpy(reinterpret_cast<char*>(wait) + 16, &seconds, sizeof seconds);
            std::memcpy(reinterpret_cast<char*>(en) + 16, &wait, sizeof wait);
            player::start_coroutine(mb, en, "Wait");
        }
    }
}

int report_benchmark(const char* mode) {
    expect_eq(updates, kActive * kBenchFrames, "only active behaviours updated");
    expect_eq(matches, bench_icalls ? 3 * updates : 0, "icalls returned expected results");
    expect_eq(moves, bench_waits ? kActive + kActive / 8 * kBenchFrames : 0, "only end-of-frame waiters resumed");
    expect_eq(int(samples.size()), 1000, "one fixed step per measured frame");
    std::sort(samples.begin(), samples.end());
    if (!samples.empty())
        std::printf("%s median %.2f us/frame (%zu frames)\n", mode, samples[samples.size() / 2], samples.size());
    return test::summary("tick dispatch benchmark");
}
