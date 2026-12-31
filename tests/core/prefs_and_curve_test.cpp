// Headless tests of PlayerPrefs, AnimationCurve and MaterialPropertyBlock:
// - PlayerPrefs (runtime/bindings/prefs.cpp): Set/Get Int/Float/String, HasKey, type mismatch defaults,
//   percent-encoding of control chars/whitespace/newlines/'%'/0x7f, UTF-8, empty keys & values, disk persistence
//   across Save() + reload_player_prefs() and unsaved-mutation discard, save_player_prefs() flush;
// - AnimationCurve (runtime/core/object.cpp, runtime/bindings/core.cpp): unweighted cubic Hermite evaluation,
//   weighted Bezier evaluation, stepped infinity tangents, ClampForever/Loop/PingPong PreWrapMode & PostWrapMode,
//   AddKey/RemoveKey/MoveKey (including Unity's duplicate-time fallback), CopyFrom/Equals/ClearKeys, and full
//   BlittableArrayWrapper / BindingsAllocator::FreeNativeOwnedMemory / ManagedSpanWrapper round-trip;
// - MaterialPropertyBlock (runtime/bindings/material.cpp, runtime/render/properties.cpp): scalar/vector/color/
//   matrix/texture icalls, forget_texture safety across Texture2D and RenderTexture destruction + graveyard flush,
//   Clear, and DestroyImpl stale-pointer safety.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "bindings/marshal.h"
#include "core/animation_curve.h"
#include "core/gradient.h"
#include "core/object.h"
#include "core/profile.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "text/font.h"
#include "test_runner.h"

namespace {

using namespace radical;
using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;
using radical::test::test_icall;

// Converts UTF-8 to UTF-16 and exposes a ManagedSpanWrapper view.
struct Utf16Span {
    std::u16string buf;
    ManagedSpanWrapper span{};
    explicit Utf16Span(const std::string& utf8) : buf(managed::utf8_to_utf16(utf8)) {
        span.begin = buf.empty() ? reinterpret_cast<void*>(uintptr_t(1)) : static_cast<void*>(buf.data());
        span.length = int32_t(buf.size());
    }
};

std::string consume_out_string(ManagedSpanWrapper& out) {
    std::string s = managed::to_utf8(&out);
    if (out.length > 0 && out.begin) managed::bindings_free(out.begin);
    out.begin = nullptr;
    out.length = 0;
    return s;
}

// ---- Test 1: PlayerPrefs escaping and persistence ----

void test_player_prefs() {
    auto set_int = test_icall<bool (*)(ManagedSpanWrapper*, int32_t)>(
        "UnityEngine.PlayerPrefs::TrySetInt_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)");
    auto set_float = test_icall<bool (*)(ManagedSpanWrapper*, float)>(
        "UnityEngine.PlayerPrefs::TrySetFloat_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Single)");
    auto set_str = test_icall<bool (*)(ManagedSpanWrapper*, ManagedSpanWrapper*)>(
        "UnityEngine.PlayerPrefs::TrySetSetString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto get_int = test_icall<int32_t (*)(ManagedSpanWrapper*, int32_t)>(
        "UnityEngine.PlayerPrefs::GetInt_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)");
    auto get_float = test_icall<float (*)(ManagedSpanWrapper*, float)>(
        "UnityEngine.PlayerPrefs::GetFloat_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Single)");
    auto get_str = test_icall<void (*)(ManagedSpanWrapper*, ManagedSpanWrapper*, ManagedSpanWrapper*)>(
        "UnityEngine.PlayerPrefs::GetString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto has_key = test_icall<bool (*)(ManagedSpanWrapper*)>(
        "UnityEngine.PlayerPrefs::HasKey_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto delete_key = test_icall<void (*)(ManagedSpanWrapper*)>(
        "UnityEngine.PlayerPrefs::DeleteKey_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto delete_all = test_icall<void (*)()>("UnityEngine.PlayerPrefs::DeleteAll()");
    auto save = test_icall<void (*)()>("UnityEngine.PlayerPrefs::Save()");
    if (!set_int || !set_float || !set_str || !get_int || !get_float || !get_str || !has_key || !delete_key ||
        !delete_all || !save)
        return;

    auto put_i = [&](const std::string& k, int32_t v) {
        Utf16Span ks(k);
        return set_int(&ks.span, v);
    };
    auto put_f = [&](const std::string& k, float v) {
        Utf16Span ks(k);
        return set_float(&ks.span, v);
    };
    auto put_s = [&](const std::string& k, const std::string& v) {
        Utf16Span ks(k), vs(v);
        return set_str(&ks.span, &vs.span);
    };
    auto read_i = [&](const std::string& k, int32_t def) {
        Utf16Span ks(k);
        return get_int(&ks.span, def);
    };
    auto read_f = [&](const std::string& k, float def) {
        Utf16Span ks(k);
        return get_float(&ks.span, def);
    };
    auto read_s = [&](const std::string& k, const std::string& def) {
        Utf16Span ks(k), ds(def);
        ManagedSpanWrapper ret{};
        get_str(&ks.span, &ds.span, &ret);
        return consume_out_string(ret);
    };
    auto exists = [&](const std::string& k) {
        Utf16Span ks(k);
        return has_key(&ks.span);
    };
    auto del = [&](const std::string& k) {
        Utf16Span ks(k);
        delete_key(&ks.span);
    };

    radical::test::TempDir tmp("prefs_test");
    const std::string prefs_file = (tmp.path() / "playerprefs.txt").string();
    player::state.prefs_path = prefs_file;
    player::reload_player_prefs();

    // Missing keys return defaults and HasKey == false.
    expect(!exists("missing"), "HasKey false for absent key");
    expect_eq(read_i("missing", -42), -42, "GetInt returns default when missing");
    expect_near(read_f("missing", 1.25f), 1.25f, 1e-6f, "GetFloat returns default when missing");
    expect_eq(read_s("missing", "fallback"), std::string("fallback"), "GetString returns default when missing");

    // Tricky keys and values: spaces, tabs, CR/LF, percent literals, '=', '\\', 0x7f, UTF-8, empty key/value.
    const std::string k_special = "key with spaces\t\r\n%25=\\\x7f";
    const std::string v_special = "line1\nline2\r\n100% done = C:\\save\t\x7f";
    const std::string k_utf8 = "score_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    const std::string v_utf8 = "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88_100%";

    expect(put_i("int_max", INT32_MAX), "SetInt INT32_MAX");
    expect(put_i("int_min", INT32_MIN), "SetInt INT32_MIN");
    expect(put_i("int_zero", 0), "SetInt 0");
    expect(put_f("pi", 3.1415927f), "SetFloat pi");
    expect(put_f("tiny", -1.25e-20f), "SetFloat tiny negative");
    expect(put_s(k_special, v_special), "SetString with special/control/percent chars");
    expect(put_s(k_utf8, v_utf8), "SetString with UTF-8 key and value");
    expect(put_s("empty_val", ""), "SetString empty value");
    expect(put_s("", "empty_key_val"), "SetString empty key");

    // Unity on Windows: getting a key with a mismatched type returns the default.
    expect(exists("int_max"), "HasKey true for stored int");
    expect_eq(read_s("int_max", "def"), std::string("def"), "GetString on int key returns default");
    expect_near(read_f("int_max", 9.5f), 9.5f, 1e-6f, "GetFloat on int key returns default");
    expect_eq(read_i(k_special, 77), 77, "GetInt on string key returns default");

    // Overwriting a key with a different type replaces its type.
    expect(put_i("morph", 10), "SetInt morph=10");
    expect_eq(read_i("morph", 0), 10, "GetInt morph==10");
    expect(put_s("morph", "now_string"), "overwrite morph as string");
    expect_eq(read_i("morph", -1), -1, "old int type no longer matches after overwrite");
    expect_eq(read_s("morph", ""), std::string("now_string"), "new string value readable");

    // Save to disk, mutate in memory WITHOUT saving, then reload from disk!
    save();
    // Verify file exists and has properly escaped single-line records (no unescaped CR inside keys/values).
    {
        std::ifstream in(prefs_file, std::ios::binary);
        expect(in.good(), "PlayerPrefs.Save wrote prefs file to disk");
        std::stringstream ss;
        ss << in.rdbuf();
        std::string raw = ss.str();
        expect(raw.find("%0A") != std::string::npos && raw.find("%25") != std::string::npos &&
                   raw.find("%20") != std::string::npos && raw.find("%7F") != std::string::npos,
               "saved prefs file percent-encodes newline, '%', space and 0x7F");
    }

    expect(put_i("int_max", 123), "unsaved overwrite in memory");
    expect(put_i("unsaved_only", 999), "unsaved new key in memory");
    player::reload_player_prefs();

    expect_eq(read_i("int_max", 0), INT32_MAX, "reload restores persisted INT32_MAX");
    expect_eq(read_i("int_min", 0), INT32_MIN, "reload restores persisted INT32_MIN");
    expect_eq(read_i("int_zero", -1), 0, "reload restores persisted 0");
    expect_near(read_f("pi", 0.0f), 3.1415927f, 1e-6f, "reload restores exact float pi");
    expect_near(read_f("tiny", 0.0f), -1.25e-20f, 1e-26f, "reload restores tiny negative float");
    expect_eq(read_s(k_special, ""), v_special, "reload round-trips special/newline/percent/0x7F key & value");
    expect_eq(read_s(k_utf8, ""), v_utf8, "reload round-trips UTF-8 key & value");
    expect_eq(read_s("empty_val", "nope"), std::string(""), "reload round-trips empty string value");
    expect_eq(read_s("", "nope"), std::string("empty_key_val"), "reload round-trips empty string key");
    expect_eq(read_s("morph", ""), std::string("now_string"), "reload preserves overwritten type");
    expect(!exists("unsaved_only"), "unsaved key is discarded on reload");

    // player::save_player_prefs() flushes dirty state on shutdown.
    expect(put_i("flushed_on_shutdown", 555), "dirty key before save_player_prefs");
    player::save_player_prefs();
    player::reload_player_prefs();
    expect_eq(read_i("flushed_on_shutdown", 0), 555, "save_player_prefs persisted dirty key");

    // DeleteKey: missing key is a no-op; unsaved deletion is discarded on reload; saved deletion persists.
    del("does_not_exist");
    expect(exists("int_max") && exists(k_special) && exists(""), "DeleteKey(missing) leaves existing keys intact");
    del("int_max");
    expect(!exists("int_max"), "DeleteKey removes key from in-memory table");
    expect_eq(read_i("int_max", -1), -1, "GetInt after DeleteKey returns default");
    expect(exists("int_min"), "DeleteKey leaves sibling keys intact");
    player::reload_player_prefs();
    expect(exists("int_max") && read_i("int_max", 0) == INT32_MAX, "unsaved DeleteKey is discarded on reload");

    del("int_max");
    del(k_special);
    del("");
    save();
    player::reload_player_prefs();
    expect(!exists("int_max"), "saved DeleteKey('int_max') persists across reload");
    expect(!exists(k_special), "saved DeleteKey(special key) persists across reload");
    expect(!exists(""), "saved DeleteKey('') persists across reload");
    expect(exists("int_min") && read_i("int_min", 0) == INT32_MIN, "un-deleted sibling persists across reload");

    // DeleteKey marks dirty so shutdown flush (save_player_prefs) persists without explicit Save().
    del("flushed_on_shutdown");
    player::save_player_prefs();
    player::reload_player_prefs();
    expect(!exists("flushed_on_shutdown"), "DeleteKey persisted by save_player_prefs() dirty flush");

    // DeleteAll: unsaved clear discarded on reload; saved clear persists empty store; subsequent SetInt persists.
    delete_all();
    expect(!exists("int_min") && !exists("morph"), "DeleteAll clears all in-memory keys");
    player::reload_player_prefs();
    expect(exists("int_min") && exists("morph"), "unsaved DeleteAll is discarded on reload");

    delete_all();
    save();
    player::reload_player_prefs();
    expect(!exists("int_min") && !exists("morph") && !exists(k_utf8),
           "saved DeleteAll persists empty store across reload");
    expect_eq(read_s("morph", "gone"), std::string("gone"), "GetString after saved DeleteAll returns default");

    expect(put_i("after_clear", 99), "SetInt after DeleteAll");
    player::save_player_prefs();
    player::reload_player_prefs();
    expect(exists("after_clear") && read_i("after_clear", 0) == 99,
           "new key set after DeleteAll persists via save_player_prefs");

    player::state.prefs_path.clear();
    player::reload_player_prefs();
}

// ---- Test 2: AnimationCurve Hermite, Weighted, Stepped, WrapModes & BlittableArrayWrapper ----

NativeKeyframe make_kf(float t, float v, float in_tan = 0.0f, float out_tan = 0.0f, int32_t wmode = 0,
                       float in_w = 0.0f, float out_w = 0.0f) {
    NativeKeyframe k{};
    k.time = t;
    k.value = v;
    k.in_tangent = in_tan;
    k.out_tangent = out_tan;
    k.weighted_mode = wmode;
    k.in_weight = in_w;
    k.out_weight = out_w;
    return k;
}

void test_animation_curve() {
    auto create = test_icall<intptr_t (*)(ManagedSpanWrapper*)>(
        "UnityEngine.AnimationCurve::Internal_Create_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto destroy =
        test_icall<void (*)(intptr_t)>("UnityEngine.AnimationCurve::Internal_Destroy(System.IntPtr)");
    auto equals = test_icall<bool (*)(intptr_t, intptr_t)>(
        "UnityEngine.AnimationCurve::Internal_Equals_Injected(System.IntPtr,System.IntPtr)");
    auto copy_from = test_icall<void (*)(intptr_t, intptr_t)>(
        "UnityEngine.AnimationCurve::Internal_CopyFrom_Injected(System.IntPtr,System.IntPtr)");
    auto evaluate = test_icall<float (*)(intptr_t, float)>(
        "UnityEngine.AnimationCurve::Evaluate_Injected(System.IntPtr,System.Single)");
    auto get_len =
        test_icall<int32_t (*)(intptr_t)>("UnityEngine.AnimationCurve::get_length_Injected(System.IntPtr)");
    auto get_key = test_icall<void (*)(intptr_t, int32_t, NativeKeyframe*)>(
        "UnityEngine.AnimationCurve::GetKey_Injected(System.IntPtr,System.Int32,UnityEngine.Keyframe&)");
    auto add_key_tv = test_icall<int32_t (*)(intptr_t, float, float)>(
        "UnityEngine.AnimationCurve::AddKey_Injected(System.IntPtr,System.Single,System.Single)");
    auto add_key_kf = test_icall<int32_t (*)(intptr_t, const NativeKeyframe*)>(
        "UnityEngine.AnimationCurve::AddKey_Internal_Injected(System.IntPtr,UnityEngine.Keyframe&)");
    auto move_key = test_icall<int32_t (*)(intptr_t, int32_t, const NativeKeyframe*)>(
        "UnityEngine.AnimationCurve::MoveKey_Injected(System.IntPtr,System.Int32,UnityEngine.Keyframe&)");
    auto clear_keys =
        test_icall<void (*)(intptr_t)>("UnityEngine.AnimationCurve::ClearKeys_Injected(System.IntPtr)");
    auto remove_key =
        test_icall<void (*)(intptr_t, int32_t)>("UnityEngine.AnimationCurve::RemoveKey_Injected(System.IntPtr,System.Int32)");
    auto get_keys = test_icall<void (*)(intptr_t, BlittableArrayWrapper*)>(
        "UnityEngine.AnimationCurve::get_keys_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto get_keys_span = test_icall<void (*)(intptr_t, ManagedSpanWrapper*)>(
        "UnityEngine.AnimationCurve::GetKeysWithSpan_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto set_keys = test_icall<void (*)(intptr_t, ManagedSpanWrapper*)>(
        "UnityEngine.AnimationCurve::set_keys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto get_pre_wrap =
        test_icall<int32_t (*)(intptr_t)>("UnityEngine.AnimationCurve::get_preWrapMode_Injected(System.IntPtr)");
    auto set_pre_wrap = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.AnimationCurve::set_preWrapMode_Injected(System.IntPtr,UnityEngine.WrapMode)");
    auto get_post_wrap =
        test_icall<int32_t (*)(intptr_t)>("UnityEngine.AnimationCurve::get_postWrapMode_Injected(System.IntPtr)");
    auto set_post_wrap = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.AnimationCurve::set_postWrapMode_Injected(System.IntPtr,UnityEngine.WrapMode)");
    auto smooth_tangents = test_icall<void (*)(intptr_t, int32_t, float)>(
        "UnityEngine.AnimationCurve::SmoothTangents_Injected(System.IntPtr,System.Int32,System.Single)");
    auto free_native = test_icall<void (*)(void*)>(
        "UnityEngine.Bindings.BindingsAllocator::FreeNativeOwnedMemory(System.Void*)");
    if (!create || !destroy || !equals || !copy_from || !evaluate || !get_len || !get_key || !add_key_tv ||
        !add_key_kf || !move_key || !clear_keys || !remove_key || !get_keys || !get_keys_span || !set_keys ||
        !get_pre_wrap || !set_pre_wrap || !get_post_wrap || !set_post_wrap || !smooth_tangents || !free_native)
        return;

    // 1. Empty and single-key curves
    {
        ManagedSpanWrapper empty_span{nullptr, 0};
        intptr_t c = create(&empty_span);
        expect(c != 0, "Internal_Create(empty) returns handle");
        expect_eq(get_len(c), 0, "empty curve has length 0");
        expect_near(evaluate(c, 0.5f), 0.0f, 1e-6f, "empty curve evaluates to 0");
        expect_eq(get_pre_wrap(c), 8, "default preWrapMode is ClampForever (8)");
        expect_eq(get_post_wrap(c), 8, "default postWrapMode is ClampForever (8)");

        // BlittableArrayWrapper for empty curve returns kDataIsEmpty (4)
        BlittableArrayWrapper baw{};
        get_keys(c, &baw);
        expect(baw.data == nullptr && baw.size == 0 &&
                   baw.update_flags == bindings::BlittableUpdateFlags::kDataIsEmpty,
               "get_keys on empty curve sets kDataIsEmpty");

        expect_eq(add_key_tv(c, 2.0f, 7.5f), 0, "AddKey on empty curve returns index 0");
        expect_near(evaluate(c, -10.0f), 7.5f, 1e-6f, "1-key curve constant before key");
        expect_near(evaluate(c, 10.0f), 7.5f, 1e-6f, "1-key curve constant after key");
        destroy(c);
    }

    // 2. Unweighted Hermite interpolation (linear, smooth S-curve, asymmetric tangents)
    {
        // Smooth S-curve: (0, 0, out=0) -> (2, 10, in=0) => 10 * (3u^2 - 2u^3)
        std::vector<NativeKeyframe> s_keys = {make_kf(0.0f, 0.0f, 0.0f, 0.0f), make_kf(2.0f, 10.0f, 0.0f, 0.0f)};
        ManagedSpanWrapper sp{s_keys.data(), int32_t(s_keys.size())};
        intptr_t c = create(&sp);
        expect_near(evaluate(c, 0.0f), 0.0f, 1e-6f, "S-curve at t=0");
        expect_near(evaluate(c, 0.5f), 1.5625f, 1e-5f, "S-curve at u=0.25 -> 1.5625");
        expect_near(evaluate(c, 1.0f), 5.0f, 1e-5f, "S-curve at u=0.5 -> 5.0");
        expect_near(evaluate(c, 1.5f), 8.4375f, 1e-5f, "S-curve at u=0.75 -> 8.4375");
        expect_near(evaluate(c, 2.0f), 10.0f, 1e-6f, "S-curve at t=2");
        destroy(c);

        // Asymmetric tangents: (1, 2, out=4) -> (3, 6, in=-2), dt=2
        // At t=2 (u=0.5): h00=0.5, h10=0.125, h01=0.5, h11=-0.125
        // y = 0.5*2 + 0.125*2*4 + 0.5*6 + (-0.125)*2*(-2) = 1 + 1 + 3 + 0.5 = 5.5
        // At t=1.5 (u=0.25): h00=27/32, h10=9/64, h01=5/32, h11=-3/64
        // y = (27/32)*2 + (9/64)*8 + (5/32)*6 + (-3/64)*(-4) = 54/32 + 36/32 + 30/32 + 6/32 = 126/32 = 3.9375
        std::vector<NativeKeyframe> asym = {make_kf(1.0f, 2.0f, 0.0f, 4.0f), make_kf(3.0f, 6.0f, -2.0f, 0.0f)};
        ManagedSpanWrapper asp{asym.data(), int32_t(asym.size())};
        intptr_t ca = create(&asp);
        expect_near(evaluate(ca, 1.5f), 3.9375f, 1e-5f, "Hermite asymmetric tangents at u=0.25 -> 3.9375");
        expect_near(evaluate(ca, 2.0f), 5.5f, 1e-5f, "Hermite asymmetric tangents at u=0.5 -> 5.5");

        // WrapMode.ClampForever (8): clamps outside [1, 3]
        expect_near(evaluate(ca, -5.0f), 2.0f, 1e-5f, "ClampForever pre-clamps to first key value");
        expect_near(evaluate(ca, 9.0f), 6.0f, 1e-5f, "ClampForever post-clamps to last key value");

        // WrapMode.Loop (2): period span = 2.0 -> t=5.5 wraps to 1.5; t=-0.5 wraps to 1.5; t=3.0 (== t1) wraps to t0
        set_pre_wrap(ca, 2);
        set_post_wrap(ca, 2);
        expect_eq(get_pre_wrap(ca), 2, "preWrapMode set to Loop (2)");
        expect_eq(get_post_wrap(ca), 2, "postWrapMode set to Loop (2)");
        expect_near(evaluate(ca, 5.5f), 3.9375f, 1e-5f, "PostWrapMode.Loop wraps t=5.5 -> 1.5");
        expect_near(evaluate(ca, -0.5f), 3.9375f, 1e-5f, "PreWrapMode.Loop wraps t=-0.5 -> 1.5");
        expect_near(evaluate(ca, 3.0f), 2.0f, 1e-5f, "PostWrapMode.Loop wraps exact end time t1 -> t0");

        // WrapMode.Default (0) behaves identically to WrapMode.Loop (2) in Unity.
        set_pre_wrap(ca, 0);
        set_post_wrap(ca, 0);
        expect_near(evaluate(ca, 5.5f), 3.9375f, 1e-5f, "PostWrapMode.Default wraps like Loop");
        expect_near(evaluate(ca, -0.5f), 3.9375f, 1e-5f, "PreWrapMode.Default wraps like Loop");
        expect_near(evaluate(ca, 3.0f), 2.0f, 1e-5f, "PostWrapMode.Default wraps exact end time t1 -> t0");

        // WrapMode.PingPong (4): period 2*span = 4.0
        // t=4.5 -> r = 3.5 -> reflected to t0 + (4 - 3.5) = 1.5 -> 3.9375
        // t=0.5 -> r = (-0.5 mod 4) = 3.5 -> reflected to 1.5 -> 3.9375
        set_pre_wrap(ca, 4);
        set_post_wrap(ca, 4);
        expect_near(evaluate(ca, 4.5f), 3.9375f, 1e-5f, "PostWrapMode.PingPong reflects t=4.5 -> 1.5");
        expect_near(evaluate(ca, 0.5f), 3.9375f, 1e-5f, "PreWrapMode.PingPong reflects t=0.5 -> 1.5");
        expect_near(evaluate(ca, 3.0f), 6.0f, 1e-5f, "PingPong hits peak at t=3.0");
        destroy(ca);
    }

    // 3. Weighted Bezier keyframes & Stepped (infinity tangent) segments
    {
        // Weighted with default weights (1/3, 1/3) must match unweighted Hermite (5.5 at t=2.0).
        std::vector<NativeKeyframe> w_def = {
            make_kf(1.0f, 2.0f, 0.0f, 4.0f, 3, 1.0f / 3.0f, 1.0f / 3.0f),
            make_kf(3.0f, 6.0f, -2.0f, 0.0f, 3, 1.0f / 3.0f, 1.0f / 3.0f),
        };
        ManagedSpanWrapper wsp{w_def.data(), int32_t(w_def.size())};
        intptr_t cw = create(&wsp);
        expect_near(evaluate(cw, 2.0f), 5.5f, 1e-4f, "weighted Bezier with 1/3 weights matches unweighted Hermite");
        expect_near(evaluate(cw, 1.5f), 3.9375f, 1e-4f, "weighted Bezier with 1/3 weights matches at u=0.25");
        destroy(cw);

        // Weighted with strong out_weight=0.8 pulls curve higher early when out_tangent > 0.
        std::vector<NativeKeyframe> w_heavy = {
            make_kf(0.0f, 0.0f, 0.0f, 2.0f, 2, 0.0f, 0.8f),
            make_kf(1.0f, 1.0f, 0.0f, 0.0f, 1, 0.2f, 0.0f),
        };
        ManagedSpanWrapper whsp{w_heavy.data(), int32_t(w_heavy.size())};
        intptr_t ch = create(&whsp);
        const float mid = evaluate(ch, 0.5f);
        expect(mid > 0.7f && mid < 1.2f, "asymmetric weighted Bezier evaluates smoothly in expected range");
        destroy(ch);

        // Stepped segment: +inf out_tangent holds k0.value until exact k1.time.
        const float inf = std::numeric_limits<float>::infinity();
        std::vector<NativeKeyframe> step_keys = {make_kf(0.0f, 3.0f, 0.0f, inf), make_kf(1.0f, 9.0f, 0.0f, 0.0f)};
        ManagedSpanWrapper stsp{step_keys.data(), int32_t(step_keys.size())};
        intptr_t cs = create(&stsp);
        expect_near(evaluate(cs, 0.0f), 3.0f, 1e-6f, "stepped curve at t=0");
        expect_near(evaluate(cs, 0.999f), 3.0f, 1e-6f, "stepped curve holds k0.value up to t1");
        expect_near(evaluate(cs, 1.0f), 9.0f, 1e-6f, "stepped curve jumps to k1.value at t=1");
        destroy(cs);
    }

    // 4. Key mutations (unsorted creation, duplicate rejection, MoveKey, CopyFrom, Equals, RemoveKey, ClearKeys)
    //    and BlittableArrayWrapper round-trip!
    {
        // Create from UNSORTED keys -> Internal_Create must sort by time.
        std::vector<NativeKeyframe> unsorted = {
            make_kf(2.0f, 20.0f, 1.0f, 2.0f),
            make_kf(0.0f, 0.0f, 0.0f, 1.0f),
            make_kf(1.0f, 10.0f, 0.5f, 0.5f),
        };
        ManagedSpanWrapper usp{unsorted.data(), int32_t(unsorted.size())};
        intptr_t c = create(&usp);
        expect_eq(get_len(c), 3, "unsorted create has 3 keys");
        NativeKeyframe k0{}, k1{}, k2{};
        get_key(c, 0, &k0);
        get_key(c, 1, &k1);
        get_key(c, 2, &k2);
        expect(k0.time == 0.0f && k1.time == 1.0f && k2.time == 2.0f, "Internal_Create sorts keys by time");

        // Duplicate time rejected by AddKey.
        const NativeKeyframe dup = make_kf(1.0f, 99.0f);
        expect_eq(add_key_kf(c, &dup), -1, "AddKey rejects duplicate key time");
        expect_eq(get_len(c), 3, "length unchanged after duplicate AddKey");

        // MoveKey to a new time re-sorts and returns new index.
        const NativeKeyframe moved_free = make_kf(3.0f, 30.0f, -1.0f, -2.0f);
        expect_eq(move_key(c, 0, &moved_free), 2, "MoveKey(0 -> t=3.0) moves to index 2");
        get_key(c, 2, &k2);
        expect_near(k2.time, 3.0f, 1e-6f, "moved key time updated");
        expect_near(k2.value, 30.0f, 1e-6f, "moved key value updated");

        // MoveKey onto an EXISTING key's time: Unity removes the moved key, rejects the colliding insert, and returns -1.
        // Currently keys are at times [1.0, 2.0, 3.0]; move index 0 (t=1.0) to colliding t=2.0.
        const NativeKeyframe moved_collide = make_kf(2.0f, 55.0f);
        const int32_t collide_idx = move_key(c, 0, &moved_collide);
        expect_eq(collide_idx, -1, "MoveKey onto colliding time returns -1");
        expect_eq(get_len(c), 2, "MoveKey onto colliding time drops the moved key");
        // Re-insert key at t=1.0, v=55.0 before verifying BlittableArrayWrapper round-trip of 3 keys.
        const NativeKeyframe reinserted = make_kf(1.0f, 55.0f);
        expect_eq(add_key_kf(c, &reinserted), 0, "re-insert key at t=1.0");
        get_key(c, 0, &k0);
        expect_near(k0.time, 1.0f, 1e-6f, "re-inserted key time is 1.0");
        expect_near(k0.value, 55.0f, 1e-6f, "re-inserted key value is 55.0");

        // SmoothTangents and AddKey(time, value) auto-smoothing
        {
            ManagedSpanWrapper empty_sp{nullptr, 0};
            intptr_t cs = create(&empty_sp);
            expect_eq(add_key_tv(cs, 0.0f, 0.0f), 0, "AddKey(0,0)");
            expect_eq(add_key_tv(cs, 2.0f, 4.0f), 1, "AddKey(2,4)");
            expect_eq(add_key_tv(cs, 1.0f, 3.0f), 1, "AddKey(1,3)");
            NativeKeyframe sk0{}, sk1{}, sk2{};
            get_key(cs, 0, &sk0);
            get_key(cs, 1, &sk1);
            get_key(cs, 2, &sk2);
            expect_near(sk0.out_tangent, 3.0f, 1e-5f, "AddKey auto-smooths neighbor k0 tangent");
            expect_near(sk1.in_tangent, 2.0f, 1e-5f, "AddKey auto-smooths inserted k1 tangent");
            expect_near(sk2.in_tangent, 1.0f, 1e-5f, "AddKey auto-smooths neighbor k2 tangent");
            expect_near(sk1.in_weight, 1.0f / 3.0f, 1e-5f, "AddKey sets default 1/3 weights");
            smooth_tangents(cs, 1, 0.5f);
            get_key(cs, 1, &sk1);
            expect_near(sk1.in_tangent, 2.5f, 1e-5f, "SmoothTangents(1, 0.5) biases toward left slope");
            smooth_tangents(cs, 1, -1.0f);
            get_key(cs, 1, &sk1);
            expect_near(sk1.out_tangent, 1.0f, 1e-5f, "SmoothTangents(1, -1) matches right slope");
            destroy(cs);

            // SmoothTangents on a < 2 key curve is a no-op (matches Unity RecalculateSplineSlope).
            NativeKeyframe single_kf = make_kf(1.0f, 2.0f, 5.0f, -3.0f);
            ManagedSpanWrapper single_sp{&single_kf, 1};
            intptr_t c1 = create(&single_sp);
            smooth_tangents(c1, 0, 0.0f);
            NativeKeyframe sk_one{};
            get_key(c1, 0, &sk_one);
            expect_near(sk_one.in_tangent, 5.0f, 1e-6f, "SmoothTangents on 1-key curve preserves in_tangent");
            expect_near(sk_one.out_tangent, -3.0f, 1e-6f, "SmoothTangents on 1-key curve preserves out_tangent");
            destroy(c1);
        }

        // NativeGradient: 16-bit key time quantization, NaN clamping, 1-key minimum 2 keys, PerceptualBlend (Oklab)
        {
            NativeGradient g;
            GradientColorKey one_c{{0.25f, 0.5f, 0.75f, 1.0f}, 0.5f};
            GradientAlphaKey one_a{0.4f, 0.25f};
            g.set_color_keys(&one_c, 1);
            g.set_alpha_keys(&one_a, 1);
            std::vector<GradientColorKey> cks;
            std::vector<GradientAlphaKey> aks;
            g.get_color_keys(cks);
            g.get_alpha_keys(aks);
            expect_eq(int32_t(cks.size()), 2, "1-key Gradient keeps minimum 2 color keys");
            expect_eq(int32_t(aks.size()), 2, "1-key Gradient keeps minimum 2 alpha keys");
            expect_near(aks[0].time, 16384.0f / 65535.0f, 1e-7f, "Gradient quantizes key times to 16-bit");

            // NaN key times must safely clamp to 0.0f without float-to-uint16 UB.
            const float nan_t = std::numeric_limits<float>::quiet_NaN();
            GradientColorKey nan_c[2] = {{{1.0f, 0.0f, 0.0f, 1.0f}, nan_t}, {{0.0f, 1.0f, 0.0f, 1.0f}, 1.0f}};
            GradientAlphaKey nan_a[2] = {{0.2f, nan_t}, {0.8f, 1.0f}};
            g.set_color_keys(nan_c, 2);
            g.set_alpha_keys(nan_a, 2);
            g.get_color_keys(cks);
            g.get_alpha_keys(aks);
            expect_near(cks[0].time, 0.0f, 1e-7f, "NaN color key time clamps to 0.0f");
            expect_near(aks[0].time, 0.0f, 1e-7f, "NaN alpha key time clamps to 0.0f");

            g.mode = 2;  // GradientMode.PerceptualBlend
            GradientColorKey perc_c[2] = {{{1.0f, 0.0f, 0.0f, 1.0f}, 0.0f}, {{0.0f, 0.0f, 1.0f, 1.0f}, 1.0f}};
            g.set_color_keys(perc_c, 2);
            Color mid = g.evaluate(0.5f);
            expect_near(mid.r, 140.0f / 255.0f, 1e-5f, "PerceptualBlend R-B midpoint r == 140/255");
            expect_near(mid.g, 83.0f / 255.0f, 1e-5f, "PerceptualBlend R-B midpoint g == 83/255");
            expect_near(mid.b, 162.0f / 255.0f, 1e-5f, "PerceptualBlend R-B midpoint b == 162/255");
        }

        // BlittableArrayWrapper round-trip via get_keys_Injected -> inspect NativeOwnedMemory -> FreeNativeOwnedMemory!
        BlittableArrayWrapper baw{};
        get_keys(c, &baw);
        expect_eq(baw.update_flags, bindings::BlittableUpdateFlags::kDataIsNativeOwnedMemory,
                  "get_keys returns kDataIsNativeOwnedMemory");
        expect_eq(baw.size, 3, "BlittableArrayWrapper.size == 3");
        expect(baw.data != nullptr, "BlittableArrayWrapper.data non-null");
        auto* owned = static_cast<bindings::NativeOwnedMemory*>(baw.data);
        auto* roundtrip_keys = static_cast<const NativeKeyframe*>(owned->data);
        expect_near(roundtrip_keys[0].value, 55.0f, 1e-6f, "BlittableArrayWrapper key[0] value matches");
        expect_near(roundtrip_keys[1].time, 2.0f, 1e-6f, "BlittableArrayWrapper key[1] time matches");
        expect_near(roundtrip_keys[2].time, 3.0f, 1e-6f, "BlittableArrayWrapper key[2] time matches");
        expect_near(roundtrip_keys[2].out_tangent, -2.0f, 1e-6f, "BlittableArrayWrapper key[2] tangent matches");

        // Push those keys (shuffled) into a second curve via set_keys_Injected, verify Internal_Equals & GetKeysWithSpan!
        std::vector<NativeKeyframe> shuffled = {roundtrip_keys[2], roundtrip_keys[0], roundtrip_keys[1]};
        free_native(baw.data);  // matches Unity's BlittableArrayWrapper.Unmarshal cleanup

        ManagedSpanWrapper empty_sp{nullptr, 0};
        intptr_t c2 = create(&empty_sp);
        ManagedSpanWrapper sh_sp{shuffled.data(), int32_t(shuffled.size())};
        set_keys(c2, &sh_sp);
        expect(equals(c, c2), "set_keys round-trip produces curve equal to original");

        NativeKeyframe span_buf[3]{};
        ManagedSpanWrapper dst_sp{span_buf, 3};
        get_keys_span(c2, &dst_sp);
        expect(span_buf[0].time == 1.0f && span_buf[1].time == 2.0f && span_buf[2].time == 3.0f,
               "GetKeysWithSpan copies sorted keys");

        // CopyFrom, RemoveKey, ClearKeys
        intptr_t c3 = create(&empty_sp);
        set_pre_wrap(c, 2);
        copy_from(c3, c);
        expect(equals(c3, c), "Internal_CopyFrom copies keys and wrap modes");
        remove_key(c3, 1);
        expect_eq(get_len(c3), 2, "RemoveKey shrinks length to 2");
        expect(!equals(c3, c), "Internal_Equals false after RemoveKey");
        clear_keys(c3);
        expect_eq(get_len(c3), 0, "ClearKeys empties curve");

        destroy(c3);
        destroy(c2);
        destroy(c);
    }
}

// Unity 2020 calls these directly with a managed array and wrapper. The conformance
// player uses Unity 6, so it cannot exercise this calling convention.
void test_direct_animation_curve() {
    auto create = test_icall<intptr_t (*)(Il2CppArray*)>(
        "UnityEngine.AnimationCurve::Internal_Create(UnityEngine.Keyframe[])");
    auto evaluate = test_icall<float (*)(Il2CppObject*, float)>("UnityEngine.AnimationCurve::Evaluate(System.Single)");
    auto length = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.AnimationCurve::get_length()");
    auto key = test_icall<void (*)(Il2CppObject*, int32_t, NativeKeyframe*)>(
        "UnityEngine.AnimationCurve::GetKey_Injected(System.Int32,UnityEngine.Keyframe&)");
    auto destroy = test_icall<void (*)(intptr_t)>("UnityEngine.AnimationCurve::Internal_Destroy(System.IntPtr)");
    auto all = test_icall<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.AnimationCurve::GetKeys()");
    if (!create || !evaluate || !destroy || !length || !key || !all) return;

    using Keys = std::vector<NativeKeyframe>;
    static Keys output;
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* size) {
        static const Il2CppAssembly* assembly = nullptr;
        *size = 1;
        return &assembly;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "UnityEngine.CoreModule.dll"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) {
        return !std::strcmp(ns, "UnityEngine") && !std::strcmp(name, "Keyframe")
                   ? reinterpret_cast<Il2CppClass*>(&output) : nullptr;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass*, uintptr_t size) {
        output.resize(size);
        return reinterpret_cast<Il2CppArray*>(&output);
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return uint32_t(reinterpret_cast<Keys*>(a)->size()); };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<Keys*>(a)->data(); };
    struct Wrapper {
        intptr_t ptr;
    } wrapper{};
    auto* self = reinterpret_cast<Il2CppObject*>(&wrapper);
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) { return reinterpret_cast<Il2CppClass*>(obj); };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* cls, const char* name) {
        return std::strcmp(name, "m_Ptr") == 0 ? reinterpret_cast<FieldInfo*>(cls) : nullptr;
    };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* obj, FieldInfo*, void* out) {
        *static_cast<intptr_t*>(out) = reinterpret_cast<Wrapper*>(obj)->ptr;
    };

    expect(evaluate(nullptr, 0.5f) == 0 && evaluate(self, 0.5f) == 0, "null wrapper or zero m_Ptr");
    expect(length(nullptr) == 0 && length(self) == 0, "missing handles report zero keys");
    Keys keys;
    auto* array = reinterpret_cast<Il2CppArray*>(&keys);
    for (auto* input : {static_cast<Il2CppArray*>(nullptr), array}) {
        wrapper.ptr = create(input);
        expect(acquire_animation_curve(wrapper.ptr) && evaluate(self, 0.5f) == 0, "null or empty keys create a curve");
        expect(all(self) && output.empty(), "direct empty keys return a non-null array");
        destroy(wrapper.ptr);
        expect(!acquire_animation_curve(wrapper.ptr), "empty curve released by Internal_Destroy");
    }

    keys = {make_kf(1, 6), make_kf(0, 2, 0, 4)};
    wrapper.ptr = create(array);
    keys[0].value = 100;
    expect(evaluate(self, 0.5f) == 4.5f && evaluate(self, 1) == 6, "direct curve copies and sorts Keyframe[]");
    expect(all(self) && output.size() == 2 && output[0].out_tangent == 4 && output[1].value == 6,
           "direct GetKeys copies every sorted key including tangents");
    if (!output.empty()) output.back().value = 100;
    expect(evaluate(self, 1) == 6, "mutating returned keys leaves the curve unchanged");
    NativeKeyframe result{};
    key(self, length(self) - 1, &result);
    expect(length(self) == 2 && result.time == 1 && result.value == 6, "direct last key after sorting and copying");
    key(self, 2, &result);
    expect(result.time == 0 && result.value == 0, "out-of-range direct read clears output");
    destroy(wrapper.ptr);
    expect(length(self) == 0, "released direct curve has no keys");
    expect(all(self) && output.empty(), "released direct curve returns an empty array");
    expect(!acquire_animation_curve(wrapper.ptr) && evaluate(self, 0.5f) == 0, "destroy invalidates direct evaluation");

    // The field reader can populate m_Ptr without calling the managed constructor.
    const NativeKeyframe saved[] = {make_kf(0, 1, 4, 4), make_kf(1, 5, 4, 4)};
    wrapper.ptr = create_animation_curve(saved, 2, 8, 2);
    expect(evaluate(self, 1.5f) == 3, "direct evaluation follows a deserialized handle and its post-wrap mode");
    key(self, 0, &result);
    expect(length(self) == 2 && result.value == 1 && result.out_tangent == 4, "direct read of a serialized key");
    destroy(wrapper.ptr);
}

// ---- Test 3: MaterialPropertyBlock icalls and forget_texture safety ----

void test_material_property_block() {
    // Allow managed::return_object / release_wrapper to work cleanly with synthetic wrapper handles.
    il2cpp::il2cpp_gchandle_free = [](void*) {};

    auto create = test_icall<intptr_t (*)()>("UnityEngine.MaterialPropertyBlock::CreateImpl()");
    auto destroy = test_icall<void (*)(intptr_t)>("UnityEngine.MaterialPropertyBlock::DestroyImpl(System.IntPtr)");
    auto clear = test_icall<void (*)(intptr_t, bool)>(
        "UnityEngine.MaterialPropertyBlock::Clear_Injected(System.IntPtr,System.Boolean)");
    auto set_float = test_icall<void (*)(intptr_t, int32_t, float)>(
        "UnityEngine.MaterialPropertyBlock::SetFloatImpl_Injected(System.IntPtr,System.Int32,System.Single)");
    auto get_float = test_icall<float (*)(intptr_t, int32_t)>(
        "UnityEngine.MaterialPropertyBlock::GetFloatImpl_Injected(System.IntPtr,System.Int32)");
    auto set_vec = test_icall<void (*)(intptr_t, int32_t, const Vector4*)>(
        "UnityEngine.MaterialPropertyBlock::SetVectorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector4&)");
    auto get_vec = test_icall<void (*)(intptr_t, int32_t, Vector4*)>(
        "UnityEngine.MaterialPropertyBlock::GetVectorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector4&)");
    auto set_tex = test_icall<void (*)(intptr_t, int32_t, intptr_t)>(
        "UnityEngine.MaterialPropertyBlock::SetTextureImpl_Injected(System.IntPtr,System.Int32,System.IntPtr)");
    auto get_tex = test_icall<intptr_t (*)(intptr_t, int32_t)>(
        "UnityEngine.MaterialPropertyBlock::GetTextureImpl_Injected(System.IntPtr,System.Int32)");
    auto has_prop = test_icall<bool (*)(intptr_t, int32_t)>(
        "UnityEngine.MaterialPropertyBlock::HasPropertyImpl_Injected(System.IntPtr,System.Int32)");
    auto has_float = test_icall<bool (*)(intptr_t, int32_t)>(
        "UnityEngine.MaterialPropertyBlock::HasFloatImpl_Injected(System.IntPtr,System.Int32)");
    auto has_tex = test_icall<bool (*)(intptr_t, int32_t)>(
        "UnityEngine.MaterialPropertyBlock::HasTextureImpl_Injected(System.IntPtr,System.Int32)");
    auto is_empty = test_icall<bool (*)(intptr_t)>(
        "UnityEngine.MaterialPropertyBlock::get_isEmpty_Injected(System.IntPtr)");
    if (!create || !destroy || !clear || !set_float || !get_float || !set_vec || !get_vec || !set_tex || !get_tex ||
        !has_prop || !has_float || !has_tex || !is_empty)
        return;

    const int32_t kMainTex = render::property_id("_MainTex");
    const int32_t kMaskTex = render::property_id("_PrefsCurveTestMask");
    const int32_t kAlpha = render::property_id("_PrefsCurveTestAlpha");
    const int32_t kTint = render::property_id("_PrefsCurveTestTint");

    intptr_t b1 = create();
    intptr_t b2 = create();
    expect(b1 != 0 && b2 != 0 && b1 != b2, "MaterialPropertyBlock::CreateImpl creates distinct blocks");
    expect(is_empty(b1), "new MaterialPropertyBlock is empty");

    // Set scalar & vector properties.
    set_float(b1, kAlpha, 0.75f);
    Vector4 tint{0.2f, 0.4f, 0.6f, 0.8f};
    set_vec(b1, kTint, &tint);
    expect(!is_empty(b1) && has_prop(b1, kAlpha) && has_float(b1, kAlpha), "SetFloat populates property");
    expect_near(get_float(b1, kAlpha), 0.75f, 1e-6f, "GetFloat round-trips");
    Vector4 got_tint{};
    get_vec(b1, kTint, &got_tint);
    expect(std::fabs(got_tint.x - 0.2f) < 1e-6f && std::fabs(got_tint.w - 0.8f) < 1e-6f, "GetVector round-trips");

    // Bind Texture2D (doomed), RenderTexture (doomed), and Texture2D (survivor) across b1 and b2.
    auto* doomed_tex = new render::Texture2D();
    auto* doomed_rt = new render::RenderTexture();
    auto* alive_tex = new render::Texture2D();
    void* const kHandleDoomed = reinterpret_cast<void*>(uintptr_t(0x101));
    void* const kHandleRt = reinterpret_cast<void*>(uintptr_t(0x102));
    void* const kHandleAlive = reinterpret_cast<void*>(uintptr_t(0x103));
    doomed_tex->wrapper_handle.store(kHandleDoomed);
    doomed_rt->wrapper_handle.store(kHandleRt);
    alive_tex->wrapper_handle.store(kHandleAlive);

    set_tex(b1, kMainTex, reinterpret_cast<intptr_t>(doomed_tex));
    set_tex(b1, kMaskTex, reinterpret_cast<intptr_t>(alive_tex));
    set_tex(b2, kMainTex, reinterpret_cast<intptr_t>(doomed_tex));
    set_tex(b2, kMaskTex, reinterpret_cast<intptr_t>(doomed_rt));

    expect(has_tex(b1, kMainTex), "HasTexture true after SetTexture");
    expect_eq(get_tex(b1, kMainTex), reinterpret_cast<intptr_t>(kHandleDoomed), "b1 GetTexture returns doomed_tex");
    expect_eq(get_tex(b1, kMaskTex), reinterpret_cast<intptr_t>(kHandleAlive), "b1 GetTexture returns alive_tex");
    expect_eq(get_tex(b2, kMainTex), reinterpret_cast<intptr_t>(kHandleDoomed), "b2 GetTexture returns doomed_tex");
    expect_eq(get_tex(b2, kMaskTex), reinterpret_cast<intptr_t>(kHandleRt), "b2 GetTexture returns doomed_rt");

    // Destroy doomed_tex and doomed_rt and flush graveyard so any dangling pointer would be freed memory!
    player::destroy_immediate(doomed_tex);
    player::destroy_immediate(doomed_rt);
    flush_graveyard();

    expect_eq(get_tex(b1, kMainTex), intptr_t(0), "b1 GetTexture returns null after Texture2D destroyed");
    expect_eq(get_tex(b2, kMainTex), intptr_t(0), "b2 GetTexture returns null after shared Texture2D destroyed");
    expect_eq(get_tex(b2, kMaskTex), intptr_t(0), "b2 GetTexture returns null after RenderTexture destroyed");
    expect_eq(get_tex(b1, kMaskTex), reinterpret_cast<intptr_t>(kHandleAlive),
              "b1 surviving Texture2D unaffected by forget_texture");

    // Verify native PropertySheet pointers were nulled and for_each_property_block_texture skips them.
    {
        auto* nb1 = render::property_block(b1);
        auto* nb2 = render::property_block(b2);
        expect(nb1 && nb1->props.find(kMainTex) && nb1->props.find(kMainTex)->texture() == nullptr,
               "native b1 property sheet nulled doomed Texture2D pointer");
        expect(nb2 && nb2->props.find(kMaskTex) && nb2->props.find(kMaskTex)->texture() == nullptr,
               "native b2 property sheet nulled doomed RenderTexture pointer");

        std::vector<render::Texture*> visited;
        render::for_each_property_block_texture(
            [](render::Texture* t, void* ctx) { static_cast<std::vector<render::Texture*>*>(ctx)->push_back(t); },
            &visited);
        expect(visited.size() == 1 && visited[0] == alive_tex,
               "for_each_property_block_texture visits only surviving texture");
    }

    // Clear empties properties; DestroyImpl unregisters block so stale handle queries return safe defaults.
    clear(b1, false);
    expect(is_empty(b1) && !has_prop(b1, kAlpha) && !has_prop(b1, kMaskTex),
           "Clear_Injected removes all properties");

    destroy(b1);
    destroy(b2);
    expect(is_empty(b2) && !has_prop(b2, kMainTex) && get_float(b2, kAlpha) == 0.0f && get_tex(b2, kMainTex) == 0,
           "queries on destroyed MaterialPropertyBlock handle return safe defaults without UAF");

    alive_tex->wrapper_handle.store(nullptr);
    player::destroy_immediate(alive_tex);
    flush_graveyard();

    // Null-pointer safety for Color* / Vector4* setters on Material and MaterialPropertyBlock.
    {
        auto mat_set_color = test_icall<void (*)(intptr_t, int32_t, const Color*)>(
            "UnityEngine.Material::SetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)");
        auto mpb_set_color = test_icall<void (*)(intptr_t, int32_t, const Color*)>(
            "UnityEngine.MaterialPropertyBlock::SetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)");
        if (mat_set_color && mpb_set_color) {
            auto* mat = new render::Material();
            intptr_t b_null = create();
            mat_set_color(reinterpret_cast<intptr_t>(mat), kTint, nullptr);
            mpb_set_color(b_null, kTint, nullptr);
            set_vec(b_null, kTint, nullptr);
            expect(!has_prop(b_null, kTint), "null Color*/Vector4* setters safely no-op");
            destroy(b_null);
            player::destroy_immediate(mat);
            flush_graveyard();
        }
    }

    // Finalizer-thread DestroyImpl defers deletion until flush_graveyard() so a held main-thread pointer stays valid.
    {
        profile::set_main_thread();
        flush_graveyard();
        const size_t base_live = render::property_block_live_count_for_test();
        intptr_t b_fin = create();
        set_float(b_fin, kAlpha, 3.25f);
        auto* held = render::property_block(b_fin);
        expect(held != nullptr && render::property_block_live_count_for_test() == base_live + 1 &&
                   get_float(b_fin, kAlpha) == 3.25f,
               "MaterialPropertyBlock resolves via main-thread cache");
        std::thread fin([destroy, b_fin]() { destroy(b_fin); });
        fin.join();
        expect(render::property_block_live_count_for_test() == base_live &&
                   render::property_block_graveyard_size_for_test() >= 1,
               "MaterialPropertyBlock finalizer destroy removes from live set and queues graveyard");
        expect(is_empty(b_fin) && get_float(b_fin, kAlpha) == 0.0f,
               "MaterialPropertyBlock lookup returns null immediately after finalizer destroy");
        expect(held->props.find(kAlpha) && held->props.find(kAlpha)->as_float() == 3.25f,
               "held MaterialPropertyBlock* remains valid memory until flush_graveyard()");
        flush_graveyard();
        expect(render::property_block_graveyard_size_for_test() == 0,
               "MaterialPropertyBlock graveyard drains to 0 on flush_graveyard()");
        // Reusing the slot after reclamation must mint a new handle so stale b_fin never aliases b_new.
        intptr_t b_new = create();
        set_float(b_new, kAlpha, 9.5f);
        expect(b_new != b_fin && get_float(b_fin, kAlpha) == 0.0f && get_float(b_new, kAlpha) == 9.5f,
               "stale MaterialPropertyBlock handle never aliases reused slot after reclamation");
    destroy(b_new);
    flush_graveyard();
    }
}

void test_direct_material_property_block() {
    auto create = test_icall<intptr_t (*)()>("UnityEngine.MaterialPropertyBlock::CreateImpl()");
    auto destroy = test_icall<void (*)(intptr_t)>("UnityEngine.MaterialPropertyBlock::DestroyImpl(System.IntPtr)");
    auto clear = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.MaterialPropertyBlock::Clear(System.Boolean)");
    auto is_empty = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.MaterialPropertyBlock::get_isEmpty()");
    auto set_float = test_icall<void (*)(Il2CppObject*, int32_t, float)>(
        "UnityEngine.MaterialPropertyBlock::SetFloatImpl(System.Int32,System.Single)");
    auto get_float = test_icall<float (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.MaterialPropertyBlock::GetFloatImpl(System.Int32)");
    auto set_vec = test_icall<void (*)(Il2CppObject*, int32_t, const Vector4*)>(
        "UnityEngine.MaterialPropertyBlock::SetVectorImpl_Injected(System.Int32,UnityEngine.Vector4&)");
    auto get_vec = test_icall<void (*)(Il2CppObject*, int32_t, Vector4*)>(
        "UnityEngine.MaterialPropertyBlock::GetVectorImpl_Injected(System.Int32,UnityEngine.Vector4&)");
    auto set_color = test_icall<void (*)(Il2CppObject*, int32_t, const Color*)>(
        "UnityEngine.MaterialPropertyBlock::SetColorImpl_Injected(System.Int32,UnityEngine.Color&)");
    auto get_color = test_icall<void (*)(Il2CppObject*, int32_t, Color*)>(
        "UnityEngine.MaterialPropertyBlock::GetColorImpl_Injected(System.Int32,UnityEngine.Color&)");
    auto set_mat = test_icall<void (*)(Il2CppObject*, int32_t, const render::Matrix4*)>(
        "UnityEngine.MaterialPropertyBlock::SetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)");
    auto get_mat = test_icall<void (*)(Il2CppObject*, int32_t, render::Matrix4*)>(
        "UnityEngine.MaterialPropertyBlock::GetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)");
    auto set_tex = test_icall<void (*)(Il2CppObject*, int32_t, Il2CppObject*)>(
        "UnityEngine.MaterialPropertyBlock::SetTextureImpl(System.Int32,UnityEngine.Texture)");
    auto set_vec_arr = test_icall<void (*)(Il2CppObject*, int32_t, Il2CppArray*, int32_t)>(
        "UnityEngine.MaterialPropertyBlock::SetVectorArrayImpl(System.Int32,UnityEngine.Vector4[],System.Int32)");
    auto r_set = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Renderer::Internal_SetPropertyBlock(UnityEngine.MaterialPropertyBlock)");
    auto r_get = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Renderer::Internal_GetPropertyBlock(UnityEngine.MaterialPropertyBlock)");
    auto r_set_idx = test_icall<void (*)(Il2CppObject*, Il2CppObject*, int32_t)>(
        "UnityEngine.Renderer::Internal_SetPropertyBlockMaterialIndex(UnityEngine.MaterialPropertyBlock,System.Int32)");
    auto r_get_idx = test_icall<void (*)(Il2CppObject*, Il2CppObject*, int32_t)>(
        "UnityEngine.Renderer::Internal_GetPropertyBlockMaterialIndex(UnityEngine.MaterialPropertyBlock,System.Int32)");
    auto r_has = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Renderer::HasPropertyBlock()");
    if (!create || !destroy || !clear || !is_empty || !set_float || !get_float || !set_vec || !get_vec || !set_color ||
        !get_color || !set_mat || !get_mat || !set_tex || !set_vec_arr || !r_set || !r_get || !r_set_idx ||
        !r_get_idx || !r_has)
        return;

    struct MpbWrapper {
        intptr_t ptr;
    } w1{}, w2{};
    auto* mpb1 = reinterpret_cast<Il2CppObject*>(&w1);
    auto* mpb2 = reinterpret_cast<Il2CppObject*>(&w2);
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) { return reinterpret_cast<Il2CppClass*>(obj); };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* cls, const char* name) {
        return std::strcmp(name, "m_Ptr") == 0 ? reinterpret_cast<FieldInfo*>(cls) : nullptr;
    };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* obj, FieldInfo*, void* out) {
        *static_cast<intptr_t*>(out) = reinterpret_cast<MpbWrapper*>(obj)->ptr;
    };
    using Vec4List = std::vector<Vector4>;
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return uint32_t(reinterpret_cast<Vec4List*>(a)->size()); };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<Vec4List*>(a)->data(); };

    const int32_t kSwap = render::property_id("_ColorSwap");
    const int32_t kFlag = render::property_id("_ColorSwapFlag");
    const int32_t kTint = render::property_id("_DirectTint");
    const int32_t kVec = render::property_id("_DirectVec");
    const int32_t kMat = render::property_id("_DirectMat");
    const int32_t kTex = render::property_id("_DirectTex");
    const int32_t kArr = render::property_id("_DirectArr");

    expect(is_empty(nullptr) && is_empty(mpb1), "null or zero-m_Ptr direct MPB reports empty");

    w1.ptr = create();
    w2.ptr = create();
    set_float(mpb1, kSwap, 0.35f);
    set_float(mpb1, kFlag, 1.0f);
    Color c{0.1f, 0.2f, 0.3f, 0.4f};
    set_color(mpb1, kTint, &c);
    Vector4 v{1.0f, 2.0f, 3.0f, 4.0f};
    set_vec(mpb1, kVec, &v);
    render::Matrix4 m = render::Matrix4::identity();
    m.m[12] = 7.0f;
    set_mat(mpb1, kMat, &m);
    auto* tex = new render::Texture2D();
    struct ObjWrapper {
        intptr_t cached_ptr;
    } tex_w{reinterpret_cast<intptr_t>(tex)};
    set_tex(mpb1, kTex, reinterpret_cast<Il2CppObject*>(&tex_w));
    Vec4List arr{{1, 2, 3, 4}, {5, 6, 7, 8}};
    set_vec_arr(mpb1, kArr, reinterpret_cast<Il2CppArray*>(&arr), 2);

    expect(!is_empty(mpb1), "direct SetFloat/Vector/Color/Matrix/Texture marks MPB non-empty");
    expect_near(get_float(mpb1, kSwap), 0.35f, 1e-6f, "direct GetFloat round-trips");
    Color got_c{};
    get_color(mpb1, kTint, &got_c);
    expect(std::fabs(got_c.r - 0.1f) < 1e-6f && std::fabs(got_c.a - 0.4f) < 1e-6f, "direct GetColor round-trips");
    Vector4 got_v{};
    get_vec(mpb1, kVec, &got_v);
    expect(std::fabs(got_v.x - 1.0f) < 1e-6f && std::fabs(got_v.w - 4.0f) < 1e-6f, "direct GetVector round-trips");
    render::Matrix4 got_m{};
    get_mat(mpb1, kMat, &got_m);
    expect_near(got_m.m[12], 7.0f, 1e-6f, "direct GetMatrix round-trips");
    auto* native_b1 = render::property_block(w1.ptr);
    expect(native_b1 && native_b1->props.find(kTex) && native_b1->props.find(kTex)->texture() == tex,
           "direct SetTexture binds native Texture*");
    expect(native_b1 && native_b1->props.find(kArr) && native_b1->props.find(kArr)->array_size() == 8 &&
               std::fabs(native_b1->props.find(kArr)->array_data()[7] - 8.0f) < 1e-6f,
           "direct SetVectorArray stores 2x4 floats");

    // Renderer direct PropertyBlock icalls: Set, Has, Get, indexed Set/Get, and Set(null) clear.
    auto* mr = new render::MeshRenderer();
    ObjWrapper mr_w{reinterpret_cast<intptr_t>(mr)};
    auto* mr_obj = reinterpret_cast<Il2CppObject*>(&mr_w);
    expect(!r_has(mr_obj), "Renderer starts without PropertyBlock");
    r_set(mr_obj, mpb1);
    expect(r_has(mr_obj) && mr->property_block_if_any() != nullptr, "direct Internal_SetPropertyBlock binds sheet");
    r_get(mr_obj, mpb2);
    expect_near(get_float(mpb2, kSwap), 0.35f, 1e-6f, "direct Internal_GetPropertyBlock copies floats");
    expect_near(get_float(mpb2, kFlag), 1.0f, 1e-6f, "direct Internal_GetPropertyBlock copies _ColorSwapFlag");

    r_set(mr_obj, nullptr);
    expect(!r_has(mr_obj) && mr->property_block_if_any() == nullptr,
           "direct Internal_SetPropertyBlock(null) clears PropertyBlock");

    clear(mpb1, false);
    expect(is_empty(mpb1), "direct Clear empties MaterialPropertyBlock");
    set_float(mpb1, kSwap, 0.8f);
    r_set_idx(mr_obj, mpb1, 0);
    clear(mpb2, false);
    r_get_idx(mr_obj, mpb2, 0);
    expect(r_has(mr_obj) && std::fabs(get_float(mpb2, kSwap) - 0.8f) < 1e-6f,
           "direct indexed Set/GetPropertyBlockMaterialIndex round-trip");

    destroy(w1.ptr);
    destroy(w2.ptr);
    player::destroy_immediate(mr);
    player::destroy_immediate(tex);
    flush_graveyard();
}

// ---- Test 4: TextGeneratorHandle finalizer-thread deferred lifetime ----

void test_text_generator_lifetime() {
    auto create = test_icall<intptr_t (*)()>("UnityEngine.TextGenerator::Internal_Create()");
    auto destroy = test_icall<void (*)(intptr_t)>("UnityEngine.TextGenerator::Internal_Destroy(System.IntPtr)");
    auto populate = test_icall<bool (*)(intptr_t, ManagedSpanWrapper*, intptr_t, const Color*, int32_t, float, float,
                                        int32_t, bool, bool, int32_t, int32_t, int32_t, int32_t, bool, int32_t, float,
                                        float, float, float, bool, bool, uint32_t*)>(
        "UnityEngine.TextGenerator::Populate_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,"
        "System.IntPtr,UnityEngine.Color&,System.Int32,System.Single,System.Single,UnityEngine.FontStyle,"
        "System.Boolean,System.Boolean,System.Int32,System.Int32,System.Int32,System.Int32,System.Boolean,"
        "UnityEngine.TextAnchor,System.Single,System.Single,System.Single,System.Single,System.Boolean,System.Boolean,"
        "System.UInt32&)");
    auto vcount =
        test_icall<int32_t (*)(intptr_t)>("UnityEngine.TextGenerator::get_vertexCount_Injected(System.IntPtr)");
    auto ccount =
        test_icall<int32_t (*)(intptr_t)>("UnityEngine.TextGenerator::get_characterCount_Injected(System.IntPtr)");
    auto lcount =
        test_icall<int32_t (*)(intptr_t)>("UnityEngine.TextGenerator::get_lineCount_Injected(System.IntPtr)");
    auto extents = test_icall<void (*)(intptr_t, Rect*)>(
        "UnityEngine.TextGenerator::get_rectExtents_Injected(System.IntPtr,UnityEngine.Rect&)");
    expect(create && destroy && populate && vcount && ccount && lcount && extents,
           "TextGenerator icalls are registered");
    if (!create || !destroy || !populate || !vcount || !ccount || !lcount || !extents) return;

    profile::set_main_thread();
    flush_graveyard();
    const size_t base_live = text::text_generator_live_count_for_test();
    intptr_t tg = create();
    expect(tg != 0 && text::text_generator_live_count_for_test() == base_live + 1,
           "TextGenerator::Internal_Create registers live handle");

    // Populate with a custom non-dynamic Font so live queries produce non-zero verts/chars/lines/extents,
    // making live vs destroyed behavior genuinely distinguishable.
    auto* font = new text::Font();
    font->font_size = 16.0f;
    font->line_spacing = 20.0f;
    font->ascent = 14.0f;
    std::vector<text::Font::CharacterRect> rects;
    for (uint32_t cp : {'A', 'B'}) {
        text::Font::CharacterRect r;
        r.index = cp;
        r.uv[0] = 0.0f;
        r.uv[1] = 0.0f;
        r.uv[2] = 0.5f;
        r.uv[3] = 0.5f;
        r.vert[0] = 0.0f;
        r.vert[1] = 12.0f;
        r.vert[2] = 10.0f;
        r.vert[3] = -12.0f;
        r.advance = 12.0f;
        rects.push_back(r);
    }
    font->set_character_rects(std::move(rects));
    Utf16Span msg("AB");
    Color white{1, 1, 1, 1};
    uint32_t err = 0;
    const bool pop_ok = populate(tg, &msg.span, reinterpret_cast<intptr_t>(font), &white, 0, 1.0f, 1.0f, 0, false,
                                 false, 10, 40, 1, 1, false, 0, 200.0f, 50.0f, 0.5f, 0.5f, false, false, &err);
    Rect live_rect{};
    extents(tg, &live_rect);
    expect(pop_ok && vcount(tg) == 8 && ccount(tg) >= 2 && lcount(tg) == 1 && live_rect.width > 0.0f,
           "populated TextGenerator reports non-zero vertices, characters, lines, and extents");

    std::thread fin([destroy, tg]() { destroy(tg); });
    fin.join();
    expect(text::text_generator_live_count_for_test() == base_live &&
               text::text_generator_graveyard_size_for_test() >= 1,
           "TextGenerator finalizer destroy unregisters immediately and defers deletion to graveyard");
    Rect r{1, 2, 3, 4};
    extents(tg, &r);
    expect(vcount(tg) == 0 && ccount(tg) == 0 && lcount(tg) == 0 && r.x == 0 && r.y == 0 && r.width == 0 &&
               r.height == 0,
           "queries on destroyed populated TextGenerator return safe empty defaults without UAF");
    // Double-destroy on stale handle is a safe no-op.
    destroy(tg);
    flush_graveyard();
    expect(text::text_generator_graveyard_size_for_test() == 0,
           "TextGenerator graveyard drains to 0 on flush_graveyard()");

    // Reusing the slot after reclamation must mint a new handle so stale tg never aliases tg2.
    intptr_t tg2 = create();
    populate(tg2, &msg.span, reinterpret_cast<intptr_t>(font), &white, 0, 1.0f, 1.0f, 0, false, false, 10, 40, 1, 1,
             false, 0, 200.0f, 50.0f, 0.5f, 0.5f, false, false, &err);
    expect(tg2 != tg && vcount(tg) == 0 && vcount(tg2) == 8,
           "stale TextGenerator handle never aliases reused slot after reclamation");
    destroy(tg2);
    player::destroy_immediate(font);
    flush_graveyard();
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_player_prefs();
    test_animation_curve();
    test_material_property_block();
    test_direct_material_property_block();
    test_text_generator_lifetime();
    test_direct_animation_curve();
    return radical::test::summary("prefs_and_curve");
}
