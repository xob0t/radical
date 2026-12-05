// Contract tests of how unsupported paths log, read back from the log file: a run that calls one every frame must not
// write a line every frame. Headless, with no managed runtime:
// - an icall Radical doesn't implement (a logging stub, scripting/icalls.cpp): its first call logs one "STUB" line,
//   naming that first call's site, and the report records it; that is the policy, one line per icall: calls from
//   other sites, over hundreds of frames, add none (the report counts them all); each stub gets its own line;
// - unsupported features with a logged-once fallback: Resources.UnloadAsset (assets stay loaded), Input.GetTouch past
//   the touch count, and a Tilemap.SetTile whose tile's GetTileData can't be called (no managed runtime here, as in a
//   dn2cpp build without the hooks' invokers; tests/dn2cpp/native_invokers_test.py) log one line each.
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/log.h"
#include "core/object.h"
#include "render/tilemap.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_seams.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) std::printf("FAIL: no icall %s\n", name), g_failures++;
    return reinterpret_cast<F>(fn);
}

const char* kLog = "log_once_test.log";

// Lines of the log so far that contain `needle`.
int lines_with(const std::string& needle) {
    log_flush();
    std::ifstream f(kLog, std::ios::binary);
    std::string line;
    int n = 0;
    while (std::getline(f, line)) n += line.find(needle) != std::string::npos;
    return n;
}

constexpr int kFrames = 600;

}  // namespace

int main() {
    std::remove(kLog);
    log_open(kLog);

    // 1. Logging stubs.
    {
        const std::string missing = "UnityEngine.Fake::Missing()";
        const std::string other = "UnityEngine.Fake::Other(System.Int32)";
        test_seams::set_stub_icalls({missing, other});
        const uint64_t site_a = 0x1000, site_b = 0x2000;  // two call sites (return addresses)
        for (int frame = 0; frame < kFrames; frame++) {
            icalls::set_phase("frame " + std::to_string(frame) + " Update");
            radical_stub_called(0, 0, site_a);
            radical_stub_called(0, 0, site_a);
            if (frame % 2) radical_stub_called(0, 0, site_b);
            if (frame % 100 == 0) radical_stub_called(1, 0, site_a);
        }
        const int missing_lines = lines_with("STUB " + missing);
        char msg[200];
        std::snprintf(msg, sizeof msg, "a stub called %d times from 2 call sites over %d frames logs one line (%d)",
                      kFrames * 2 + kFrames / 2, kFrames, missing_lines);
        expect(missing_lines == 1, msg);
        expect(lines_with("STUB " + other) == 1, "another stub gets its own line, once");
        uint64_t calls = 0;
        int first_order = -1;
        for (const icalls::Icall& ic : icalls::called_in_order())
            if (ic.name == missing) calls = ic.calls, first_order = ic.first_order;
        expect(calls == uint64_t(kFrames * 2 + kFrames / 2) && first_order == 0,
               "the report still counts every call, and the first call's order");
        test_seams::set_stub_icalls({});
    }

    // 2. Unsupported features that fall back and say so once.
    {
        using UnloadAsset = void (*)(intptr_t);
        using GetTouch = void (*)(int32_t, void*);
        using SetTileAsset = void (*)(intptr_t, const render::Vector3Int*, intptr_t);
        auto unload = icall<UnloadAsset>("UnityEngine.ResourcesAPIInternal::UnloadAsset_Injected(System.IntPtr)");
        auto get_touch = icall<GetTouch>("UnityEngine.Input::GetTouch_Injected(System.Int32,UnityEngine.Touch&)");
        auto set_tile = icall<SetTileAsset>(
            "UnityEngine.Tilemaps.Tilemap::SetTileAsset_Injected(System.IntPtr,UnityEngine.Vector3Int&,System.IntPtr)");
        if (g_failures) return 1;
        auto* asset = new AnimationClip();
        asset->name = "SomeAsset";
        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new render::Tilemap();
        go->add_component(tm);
        auto* tile = new AnimationClip();  // any asset: with no managed runtime, its GetTileData can't be called
        tile->name = "GrassTile";
        unsigned char touch[68];
        for (int frame = 0; frame < kFrames; frame++) {
            unload(reinterpret_cast<intptr_t>(asset));
            get_touch(3, touch);
            const render::Vector3Int cell{frame % 7, frame % 5, 0};
            set_tile(reinterpret_cast<intptr_t>(tm), &cell, reinterpret_cast<intptr_t>(tile));
        }
        expect(lines_with("Resources.UnloadAsset") == 1, "Resources.UnloadAsset every frame: one line");
        expect(lines_with("Input.GetTouch(") == 1, "Input.GetTouch past the touch count every frame: one line");
        expect(lines_with("TileBase.GetTileData can't be called") == 1,
               "SetTile with no way to call GetTileData, every frame and on many cells: one line");
    }

    // 3. A managed exception recorded from many threads at once (a callback on a worker, a finalizer): one record, every
    // occurrence counted, one log line.
    {
        const std::string text = "System.Exception: thrown on every worker";
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; t++)
            workers.emplace_back([&] {
                for (int i = 0; i < 200; i++) managed::record_exception("worker callback", text);
            });
        for (std::thread& w : workers) w.join();
        int records = 0, count = 0;
        for (const managed::ExceptionRecord& r : managed::exceptions())
            if (r.text == text) records++, count = r.count;
        expect(records == 1 && count == 1600, "8 threads x 200 of one exception: one record counting all 1600");
        expect(lines_with("thrown on every worker") == 1, "and one log line");
    }

    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    log_close();
    return g_failures ? 1 : 0;
}
