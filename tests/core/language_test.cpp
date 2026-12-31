// Tests of core/language.cpp: the user's language as Unity's SystemLanguage, from a Windows LANGID and from the
// Vita's system language parameter. Built on PC with the engine (radical_language_test); run with
// `ctest --test-dir build` or directly. Exit 0 when every check passes.
#include <cstdio>
#include <cstring>

#include "core/language.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

using namespace radical::language;

namespace {

void check(const char* what, int got, int want) { TEST_EQ(got, want, what); }

}  // namespace

RADICAL_TEST_MAIN() {
    // Unity's numbering (UnityEngine.CoreModule 6000.0.60f1), which the game compares against.
    check("English", English, 10);
    check("German", German, 15);
    check("Russian", Russian, 30);
    check("ChineseSimplified", ChineseSimplified, 40);
    check("Unknown", Unknown, 43);

    // Windows: GetUserDefaultUILanguage's LANGID.
    check("en-US 0x0409", from_windows_langid(0x0409), English);
    check("en-GB 0x0809", from_windows_langid(0x0809), English);
    check("de-DE 0x0407", from_windows_langid(0x0407), German);
    check("de-AT 0x0c07", from_windows_langid(0x0c07), German);
    check("fr-FR 0x040c", from_windows_langid(0x040c), French);
    check("fr-CA 0x0c0c", from_windows_langid(0x0c0c), French);
    check("es-ES 0x0c0a", from_windows_langid(0x0c0a), Spanish);
    check("es-MX 0x080a", from_windows_langid(0x080a), Spanish);
    check("it-IT 0x0410", from_windows_langid(0x0410), Italian);
    check("ja-JP 0x0411", from_windows_langid(0x0411), Japanese);
    check("ko-KR 0x0412", from_windows_langid(0x0412), Korean);
    check("ru-RU 0x0419", from_windows_langid(0x0419), Russian);
    check("pl-PL 0x0415", from_windows_langid(0x0415), Polish);
    check("pt-BR 0x0416", from_windows_langid(0x0416), Portuguese);
    check("pt-PT 0x0816", from_windows_langid(0x0816), Portuguese);
    check("nb-NO 0x0414", from_windows_langid(0x0414), Norwegian);
    check("nn-NO 0x0814", from_windows_langid(0x0814), Norwegian);
    check("hr-HR 0x041a", from_windows_langid(0x041a), SerboCroatian);
    check("sr-Latn-RS 0x241a", from_windows_langid(0x241a), SerboCroatian);
    check("uk-UA 0x0422", from_windows_langid(0x0422), Ukrainian);
    check("tr-TR 0x041f", from_windows_langid(0x041f), Turkish);
    check("hi-IN 0x0439", from_windows_langid(0x0439), Hindi);
    check("zh-CN 0x0804", from_windows_langid(0x0804), ChineseSimplified);
    check("zh-SG 0x1004", from_windows_langid(0x1004), ChineseSimplified);
    check("zh-Hans 0x0004", from_windows_langid(0x0004), ChineseSimplified);
    check("zh-TW 0x0404", from_windows_langid(0x0404), ChineseTraditional);
    check("zh-HK 0x0c04", from_windows_langid(0x0c04), ChineseTraditional);
    check("zh-MO 0x1404", from_windows_langid(0x1404), ChineseTraditional);
    check("zh-Hant 0x7c04", from_windows_langid(0x7c04), ChineseTraditional);
    check("neutral 0x0000", from_windows_langid(0x0000), Unknown);
    check("sw-KE 0x0441", from_windows_langid(0x0441), Unknown);

    // Vita: SCE_SYSTEM_PARAM_ID_LANG.
    check("vita JAPANESE 0", from_vita_lang(0), Japanese);
    check("vita ENGLISH_US 1", from_vita_lang(1), English);
    check("vita FRENCH 2", from_vita_lang(2), French);
    check("vita GERMAN 4", from_vita_lang(4), German);
    check("vita PORTUGUESE_PT 7", from_vita_lang(7), Portuguese);
    check("vita RUSSIAN 8", from_vita_lang(8), Russian);
    check("vita CHINESE_T 10", from_vita_lang(10), ChineseTraditional);
    check("vita CHINESE_S 11", from_vita_lang(11), ChineseSimplified);
    check("vita PORTUGUESE_BR 17", from_vita_lang(17), Portuguese);
    check("vita ENGLISH_GB 18", from_vita_lang(18), English);
    check("vita TURKISH 19", from_vita_lang(19), Turkish);
    check("vita 20", from_vita_lang(20), Unknown);
    check("vita -1", from_vita_lang(-1), Unknown);

    // POSIX locales (LC_ALL / LC_MESSAGES / LANG).
    check("posix C", from_posix_locale("C"), English);
    check("posix C.UTF-8", from_posix_locale("C.UTF-8"), English);
    check("posix POSIX", from_posix_locale("POSIX"), English);
    check("posix en_US.UTF-8", from_posix_locale("en_US.UTF-8"), English);
    check("posix ja_JP.UTF-8", from_posix_locale("ja_JP.UTF-8"), Japanese);
    check("posix de_DE@euro", from_posix_locale("de_DE@euro"), German);
    check("posix zh_TW.UTF-8", from_posix_locale("zh_TW.UTF-8"), ChineseTraditional);
    check("posix zh_HK", from_posix_locale("zh_HK"), ChineseTraditional);
    check("posix zh-Hant", from_posix_locale("zh-Hant"), ChineseTraditional);
    check("posix zh_CN.UTF-8", from_posix_locale("zh_CN.UTF-8"), ChineseSimplified);
    check("posix zh", from_posix_locale("zh"), ChineseSimplified);
    check("posix pt_BR", from_posix_locale("pt_BR"), Portuguese);
    check("posix empty", from_posix_locale(""), Unknown);
    check("posix null", from_posix_locale(nullptr), Unknown);
    check("posix unknown", from_posix_locale("zz_ZZ"), Unknown);

    // Name table round-trip for every Unity SystemLanguage value (0..Unknown).
    for (int i = 0; i <= int(Unknown); i++) {
        const auto lang = static_cast<SystemLanguage>(i);
        const char* nm = name(lang);
        TEST_CHECK(nm && *nm, "name(lang) is non-empty");
        SystemLanguage parsed = Unknown;
        TEST_CHECK(from_name(nm, parsed), "from_name(name(lang)) succeeds");
        check(nm, parsed, lang);
    }
    TEST_CHECK(std::strcmp(name(English), "English") == 0, "name(English)");
    TEST_CHECK(std::strcmp(name(Russian), "Russian") == 0, "name(Russian)");
    TEST_CHECK(std::strcmp(name(ChineseSimplified), "ChineseSimplified") == 0, "name(ChineseSimplified)");
    TEST_CHECK(std::strcmp(name(static_cast<SystemLanguage>(-1)), "Unknown") == 0, "name(-1) is Unknown");
    TEST_CHECK(std::strcmp(name(static_cast<SystemLanguage>(99)), "Unknown") == 0, "name(99) is Unknown");

    // Case-insensitive and trimmed parsing.
    SystemLanguage parsed = Unknown;
    TEST_CHECK(from_name("english", parsed) && parsed == English, "from_name lowercase english");
    TEST_CHECK(from_name("RUSSIAN", parsed) && parsed == Russian, "from_name uppercase RUSSIAN");
    TEST_CHECK(from_name("  ChineseTraditional\t ", parsed) && parsed == ChineseTraditional, "from_name trimmed");
    TEST_CHECK(from_name("unknown", parsed) && parsed == Unknown, "from_name Unknown");

    // Invalid names are rejected without modifying out.
    parsed = Japanese;
    for (const char* bad : {static_cast<const char*>(nullptr), "", "   ", "en", "en_US", "10", "none", "system",
                            "Klingon", "English UK"}) {
        TEST_CHECK(!from_name(bad, parsed), "from_name rejects invalid input");
        check("out preserved on failure", parsed, Japanese);
    }

    // Pure override resolution.
    bool overridden = false, invalid = false;
    check("override null -> platform", resolve_override(nullptr, Russian, &overridden, &invalid), Russian);
    TEST_CHECK(!overridden && !invalid, "override null flags");
    check("override empty -> platform", resolve_override("", Russian, &overridden, &invalid), Russian);
    TEST_CHECK(!overridden && !invalid, "override empty flags");
    check("override whitespace -> platform", resolve_override(" \t ", Russian, &overridden, &invalid), Russian);
    TEST_CHECK(!overridden && !invalid, "override whitespace flags");
    check("override English over Russian", resolve_override("English", Russian, &overridden, &invalid), English);
    TEST_CHECK(overridden && !invalid, "override valid flags");
    check("override Unknown over English", resolve_override("Unknown", English, &overridden, &invalid), Unknown);
    TEST_CHECK(overridden && !invalid, "override Unknown flags");
    check("override invalid -> platform", resolve_override("Klingon", Russian, &overridden, &invalid), Russian);
    TEST_CHECK(!overridden && invalid, "override invalid flags");

    // Environment-variable resolution (RADICAL_SYSTEM_LANGUAGE).
    radical::test::set_env("RADICAL_SYSTEM_LANGUAGE", "");
    check("env unset -> platform", resolve_system_language(Russian, &overridden, &invalid), Russian);
    TEST_CHECK(!overridden && !invalid, "env unset flags");

    radical::test::set_env("RADICAL_SYSTEM_LANGUAGE", "English");
    check("env English -> English", resolve_system_language(Russian, &overridden, &invalid), English);
    TEST_CHECK(overridden && !invalid, "env English flags");

    radical::test::set_env("RADICAL_SYSTEM_LANGUAGE", "japanese");
    check("env japanese -> Japanese", resolve_system_language(English, &overridden, &invalid), Japanese);
    TEST_CHECK(overridden && !invalid, "env japanese flags");

    radical::test::set_env("RADICAL_SYSTEM_LANGUAGE", "NotALanguage");
    check("env invalid -> platform", resolve_system_language(German, &overridden, &invalid), German);
    TEST_CHECK(!overridden && invalid, "env invalid flags");

    radical::test::set_env("RADICAL_SYSTEM_LANGUAGE", "");
    check("env cleared -> platform", resolve_system_language(Russian, &overridden, &invalid), Russian);
    TEST_CHECK(!overridden && !invalid, "env cleared flags");

    return radical::test::summary("language");
}
