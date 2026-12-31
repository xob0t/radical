// Headless tests of PlayerPrefs.DeleteKey and PlayerPrefs.DeleteAll (runtime/bindings/prefs.cpp):
// - DeleteKey removes a single key (including escaped/UTF-8/empty keys), leaves siblings intact,
//   ignores absent keys, marks dirty and persists removal on Save() / save_player_prefs();
// - DeleteAll clears all keys (including when called before any read, loading disk first),
//   marks dirty and persists the empty store on Save() / save_player_prefs();
// - Unsaved DeleteKey / DeleteAll mutations are discarded on reload_player_prefs().
#include <cstdint>
#include <string>

#include "player/player.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using managed::ManagedSpanWrapper;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::test_icall;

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

}  // namespace

RADICAL_TEST_MAIN() {
    auto set_int = test_icall<bool (*)(ManagedSpanWrapper*, int32_t)>(
        "UnityEngine.PlayerPrefs::TrySetInt_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)");
    auto set_str = test_icall<bool (*)(ManagedSpanWrapper*, ManagedSpanWrapper*)>(
        "UnityEngine.PlayerPrefs::TrySetSetString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto get_int = test_icall<int32_t (*)(ManagedSpanWrapper*, int32_t)>(
        "UnityEngine.PlayerPrefs::GetInt_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)");
    auto get_str = test_icall<void (*)(ManagedSpanWrapper*, ManagedSpanWrapper*, ManagedSpanWrapper*)>(
        "UnityEngine.PlayerPrefs::GetString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto has_key = test_icall<bool (*)(ManagedSpanWrapper*)>(
        "UnityEngine.PlayerPrefs::HasKey_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto delete_key = test_icall<void (*)(ManagedSpanWrapper*)>(
        "UnityEngine.PlayerPrefs::DeleteKey_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto delete_all = test_icall<void (*)()>("UnityEngine.PlayerPrefs::DeleteAll()");
    auto save = test_icall<void (*)()>("UnityEngine.PlayerPrefs::Save()");
    if (!set_int || !set_str || !get_int || !get_str || !has_key || !delete_key || !delete_all || !save) return 1;

    auto put_i = [&](const std::string& k, int32_t v) {
        Utf16Span ks(k);
        return set_int(&ks.span, v);
    };
    auto put_s = [&](const std::string& k, const std::string& v) {
        Utf16Span ks(k), vs(v);
        return set_str(&ks.span, &vs.span);
    };
    auto read_i = [&](const std::string& k, int32_t def) {
        Utf16Span ks(k);
        return get_int(&ks.span, def);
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

    radical::test::TempDir tmp("prefs_delete_test");
    player::state.prefs_path = (tmp.path() / "playerprefs.txt").string();
    player::reload_player_prefs();

    const std::string k_special = "space\n%key";
    expect(put_i("alpha", 1), "SetInt alpha=1");
    expect(put_i("beta", 2), "SetInt beta=2");
    expect(put_s(k_special, "hello"), "SetString special key");
    expect(put_s("", "empty_key"), "SetString empty key");
    save();

    // 1. DeleteKey on missing key is a safe no-op.
    del("does_not_exist");
    expect(exists("alpha") && exists("beta") && exists(k_special) && exists(""),
           "DeleteKey(missing) leaves existing keys untouched");

    // 2. Unsaved DeleteKey removes from memory, but reload restores from disk.
    del("alpha");
    expect(!exists("alpha"), "DeleteKey removes key from in-memory table");
    expect_eq(read_i("alpha", -1), -1, "GetInt after DeleteKey returns default");
    expect(exists("beta"), "DeleteKey leaves sibling key intact");
    player::reload_player_prefs();
    expect(exists("alpha") && read_i("alpha", -1) == 1, "unsaved DeleteKey is discarded on reload");

    // 3. DeleteKey followed by Save() persists across reload (including escaped & empty keys).
    del("alpha");
    del(k_special);
    del("");
    save();
    player::reload_player_prefs();
    expect(!exists("alpha"), "saved DeleteKey('alpha') persists across reload");
    expect(!exists(k_special), "saved DeleteKey(special key) persists across reload");
    expect(!exists(""), "saved DeleteKey('') persists across reload");
    expect(exists("beta") && read_i("beta", -1) == 2, "un-deleted sibling 'beta' persists across reload");

    // 4. DeleteKey marks dirty so shutdown flush (save_player_prefs) persists without explicit Save().
    expect(put_i("gamma", 3), "SetInt gamma=3");
    save();
    player::reload_player_prefs();
    del("gamma");
    player::save_player_prefs();
    player::reload_player_prefs();
    expect(!exists("gamma"), "DeleteKey persisted by save_player_prefs() dirty flush");
    expect(exists("beta"), "beta still present");

    // 5. Unsaved DeleteAll clears memory, but reload restores from disk.
    delete_all();
    expect(!exists("beta"), "DeleteAll clears in-memory keys");
    player::reload_player_prefs();
    expect(exists("beta") && read_i("beta", -1) == 2, "unsaved DeleteAll is discarded on reload");

    // 6. DeleteAll followed by Save() persists empty store across reload.
    expect(put_s("delta", "keep?"), "SetString delta");
    save();
    player::reload_player_prefs();
    delete_all();
    expect(!exists("beta") && !exists("delta"), "DeleteAll removes all keys loaded from disk");
    save();
    player::reload_player_prefs();
    expect(!exists("beta") && !exists("delta"), "saved DeleteAll persists empty store across reload");
    expect_eq(read_s("delta", "gone"), std::string("gone"), "GetString after saved DeleteAll returns default");

    // 7. DeleteAll followed by new SetInt + save_player_prefs() keeps only the new key.
    expect(put_i("fresh", 42), "SetInt fresh=42");
    save();
    player::reload_player_prefs();
    delete_all();
    expect(put_i("after_clear", 99), "SetInt after_clear=99");
    player::save_player_prefs();
    player::reload_player_prefs();
    expect(!exists("fresh"), "old key gone after DeleteAll + save_player_prefs");
    expect(exists("after_clear") && read_i("after_clear", 0) == 99,
           "new key set after DeleteAll persists via save_player_prefs");

    player::state.prefs_path.clear();
    player::reload_player_prefs();
    return radical::test::summary("prefs_delete");
}
