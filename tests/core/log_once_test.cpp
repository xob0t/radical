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

#include "animation/objects.h"
#include "core/log.h"
#include "core/object.h"
#include "render/tilemap.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_seams.h"
#include "test_runner.h"

namespace {

using namespace radical;
using radical::test::expect;

template <class F>
F icall(const char* name) {
    return radical::test::test_icall<F>(name);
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

RADICAL_TEST_MAIN() {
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
        if (radical::test::g_failures) return 1;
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

        // Resettable for tests: after log_reset_once_for_test(), each migrated site logs once more.
        log_reset_once_for_test();
        for (int i = 0; i < 4; i++) {
            unload(reinterpret_cast<intptr_t>(asset));
            get_touch(3, touch);
            const render::Vector3Int cell{i, 0, 0};
            set_tile(reinterpret_cast<intptr_t>(tm), &cell, reinterpret_cast<intptr_t>(tile));
        }
        expect(lines_with("Resources.UnloadAsset") == 2, "Resources.UnloadAsset logs once more after reset");
        expect(lines_with("Input.GetTouch(") == 2, "Input.GetTouch logs once more after reset");
        expect(lines_with("TileBase.GetTileData can't be called") == 2, "SetTile logs once more after reset");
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

    // 4. RLOG_ONCE / RWARN_ONCE / RERROR_ONCE: thread-safe and resettable.
    {
        auto emit_once_macros = [] {
            RLOG_ONCE("once-test", "macro-info-once");
            RWARN_ONCE("once-test", "macro-warn-once");
            RERROR_ONCE("once-test", "macro-error-once");
        };
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; t++)
            workers.emplace_back([&] {
                for (int i = 0; i < 100; i++) emit_once_macros();
            });
        for (std::thread& w : workers) w.join();
        expect(lines_with("macro-info-once") == 1, "RLOG_ONCE under 8-thread contention: one line");
        expect(lines_with("macro-warn-once") == 1, "RWARN_ONCE under 8-thread contention: one line");
        expect(lines_with("macro-error-once") == 1, "RERROR_ONCE under 8-thread contention: one line");

        log_reset_once_for_test();
        emit_once_macros();
        emit_once_macros();
        expect(lines_with("macro-info-once") == 2, "RLOG_ONCE logs once more after reset");
        expect(lines_with("macro-warn-once") == 2, "RWARN_ONCE logs once more after reset");
        expect(lines_with("macro-error-once") == 2, "RERROR_ONCE logs once more after reset");
    }

    // 5. log_once_key() / R*_ONCE_KEY: thread-safe, per-site isolated, bounded at kLogOnceKeyCap (512), and resettable.
    {
        static LogOnceKeySite site_str, site_u64, site_other;
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; t++)
            workers.emplace_back([&] {
                for (int i = 0; i < 50; i++) {
                    log_once_key(site_str, LogLevel::Warn, "once-test", "shared-str-key", "keyed-str-line %s", "A");
                    log_once_key(site_u64, LogLevel::Info, "once-test", uint64_t(42), "keyed-u64-line %d", 42);
                }
            });
        for (std::thread& w : workers) w.join();
        // Same key at a separate site is independent.
        log_once_key(site_other, LogLevel::Warn, "once-test", "shared-str-key", "keyed-other-site");
        expect(lines_with("keyed-str-line A") == 1, "log_once_key(const char*) under 8-thread contention: one line");
        expect(lines_with("keyed-u64-line 42") == 1, "log_once_key(uint64_t) under 8-thread contention: one line");
        expect(lines_with("keyed-other-site") == 1, "separate LogOnceKeySite with same key logs independently");

        // Per-site cap (kLogOnceKeyCap == 512): first 512 keys emit without a cap notice;
        // keys past 512 emit strictly one cap notice per site per epoch.
        static LogOnceKeySite cap_site;
        int emitted = 0;
        for (size_t i = 0; i < kLogOnceKeyCap; i++) {
            if (log_once_key(cap_site, LogLevel::Info, "cap-tag", uint64_t(i + 1), "cap-entry-%zu", i)) emitted++;
        }
        // Re-logging an already-seen key at cap must not trigger the cap notice.
        expect(!log_once_key(cap_site, LogLevel::Info, "cap-tag", uint64_t(1), "cap-entry-dup"),
               "re-hitting an existing key at cap returns false");
        expect(lines_with("W cap-tag  more than 512 distinct keys at this site") == 0,
               "no cap notice before an unseen key exceeds 512");
        for (size_t i = kLogOnceKeyCap; i < kLogOnceKeyCap + 88; i++) {
            if (log_once_key(cap_site, LogLevel::Info, "cap-tag", uint64_t(i + 1), "cap-entry-%zu", i)) emitted++;
        }
        expect(emitted == int(kLogOnceKeyCap), "log_once_key enforces kLogOnceKeyCap (512) per site");
        expect(lines_with("cap-entry-") == int(kLogOnceKeyCap), "cap site wrote exactly 512 lines");
        expect(lines_with("W cap-tag  more than 512 distinct keys at this site; further ones not logged") == 1,
               "hitting the 512-key cap emits strictly one notice line without duplicated tag prefix");
        expect(lines_with("cap-tag: more than") == 0, "cap notice does not duplicate the tag prefix");

        // String-key cap notice works identically.
        static LogOnceKeySite str_cap_site;
        for (size_t i = 0; i < kLogOnceKeyCap + 10; i++) {
            const std::string k = "str-cap-k-" + std::to_string(i);
            log_once_key(str_cap_site, LogLevel::Warn, "str-cap", k.c_str(), "str-cap-line-%zu", i);
        }
        expect(lines_with("W str-cap  more than 512 distinct keys at this site; further ones not logged") == 1,
               "string-key site emits strictly one cap notice line");

        // Reset clears seen keys, cap, and cap-notified flag.
        log_reset_once_for_test();
        expect(log_once_key(cap_site, LogLevel::Info, "cap-tag", uint64_t(1), "cap-after-reset"),
               "log_once_key logs again after log_reset_once_for_test()");
        expect(lines_with("cap-after-reset") == 1, "cap-after-reset line written");
        for (size_t i = 1; i < kLogOnceKeyCap + 5; i++) {
            log_once_key(cap_site, LogLevel::Info, "cap-tag", uint64_t(i + 1), "cap-after-reset-%zu", i);
        }
        expect(lines_with("W cap-tag  more than 512 distinct keys at this site; further ones not logged") == 2,
               "cap notice fires once more after log_reset_once_for_test()");
    }

    // 6. LogOnceLimit / log_once_take: thread-safe and resettable.
    {
        static LogOnceLimit limit_site;
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; t++)
            workers.emplace_back([&] {
                for (int i = 0; i < 50; i++) {
                    if (log_once_take(limit_site, 5) < 5) RLOG("once-test", "limit-line");
                }
            });
        for (std::thread& w : workers) w.join();
        expect(lines_with("limit-line") == 5, "LogOnceLimit under 8-thread contention emits exactly limit lines");
        log_reset_once_for_test();
        for (int i = 0; i < 10; i++) {
            if (log_once_take(limit_site, 3) < 3) RLOG("once-test", "limit-line");
        }
        expect(lines_with("limit-line") == 8, "LogOnceLimit resets cleanly with log_reset_once_for_test()");
    }

    flush_graveyard();
    int rc = radical::test::summary();
    log_close();
    return rc;
}
