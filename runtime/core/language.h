// The user's language as Unity's SystemLanguage (Application.systemLanguage), from what each platform reports:
// Windows' user UI language (a LANGID) and the Vita's system language parameter. Pure functions, so the PC tests
// cover both (tests/core/language_test.cpp); platform::system_language() reads the value and calls them.
#pragma once

#include <cstdint>

namespace radical::language {

// UnityEngine.SystemLanguage, as UnityEngine.CoreModule 6000.0.60f1 numbers it.
enum SystemLanguage : int32_t {
    Afrikaans = 0, Arabic = 1, Basque = 2, Belarusian = 3, Bulgarian = 4, Catalan = 5, Chinese = 6, Czech = 7,
    Danish = 8, Dutch = 9, English = 10, Estonian = 11, Faroese = 12, Finnish = 13, French = 14, German = 15,
    Greek = 16, Hebrew = 17, Hungarian = 18, Icelandic = 19, Indonesian = 20, Italian = 21, Japanese = 22,
    Korean = 23, Latvian = 24, Lithuanian = 25, Norwegian = 26, Polish = 27, Portuguese = 28, Romanian = 29,
    Russian = 30, SerboCroatian = 31, Slovak = 32, Slovenian = 33, Spanish = 34, Swedish = 35, Thai = 36,
    Turkish = 37, Ukrainian = 38, Vietnamese = 39, ChineseSimplified = 40, ChineseTraditional = 41, Hindi = 42,
    Unknown = 43,
};

// A Windows LANGID (GetUserDefaultUILanguage): its primary language, and for Chinese its sublanguage
// (Taiwan, Hong Kong, Macao and zh-Hant are Traditional; the rest Simplified). Unknown for anything else.
SystemLanguage from_windows_langid(uint16_t langid);

// The Vita's SCE_SYSTEM_PARAM_ID_LANG (SceSystemParamLang, 0 Japanese to 19 Turkish). Unknown out of range.
SystemLanguage from_vita_lang(int32_t lang);

// A POSIX locale name (LC_ALL / LC_MESSAGES / LANG, e.g. "en_US.UTF-8", "zh_TW", "ja_JP.UTF-8").
// "C" and "POSIX" map to English; unrecognized or empty strings map to Unknown.
SystemLanguage from_posix_locale(const char* locale);

// Canonical UnityEngine.SystemLanguage enum name (e.g. "English", "Russian", "ChineseSimplified", "Unknown").
const char* name(SystemLanguage lang);

// Parses a UnityEngine.SystemLanguage enum name (case-insensitive, surrounding ASCII whitespace ignored).
// Returns false on null, empty, or unrecognized strings.
bool from_name(const char* s, SystemLanguage& out);

// Applies an optional RADICAL_SYSTEM_LANGUAGE value on top of the platform language:
//   - null / empty / whitespace-only -> platform_lang (overridden=false, invalid=false)
//   - valid SystemLanguage name -> parsed language (overridden=true, invalid=false)
//   - unrecognized non-empty value -> platform_lang (overridden=false, invalid=true)
SystemLanguage resolve_override(const char* env_value, SystemLanguage platform_lang,
                                bool* overridden = nullptr, bool* invalid = nullptr);

// Reads RADICAL_SYSTEM_LANGUAGE from the environment and calls resolve_override().
SystemLanguage resolve_system_language(SystemLanguage platform_lang,
                                       bool* overridden = nullptr, bool* invalid = nullptr);

}  // namespace radical::language
