// See language.h.
#include "core/language.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

namespace radical::language {

namespace {

const char* const kNames[] = {
    "Afrikaans", "Arabic", "Basque", "Belarusian", "Bulgarian", "Catalan", "Chinese", "Czech",
    "Danish", "Dutch", "English", "Estonian", "Faroese", "Finnish", "French", "German",
    "Greek", "Hebrew", "Hungarian", "Icelandic", "Indonesian", "Italian", "Japanese",
    "Korean", "Latvian", "Lithuanian", "Norwegian", "Polish", "Portuguese", "Romanian",
    "Russian", "SerboCroatian", "Slovak", "Slovenian", "Spanish", "Swedish", "Thai",
    "Turkish", "Ukrainian", "Vietnamese", "ChineseSimplified", "ChineseTraditional", "Hindi",
    "Unknown",
};

static_assert(sizeof(kNames) / sizeof(kNames[0]) == size_t(Unknown) + 1,
              "kNames out of sync with SystemLanguage");

bool iequals_ascii(const char* a, size_t n, const char* b) {
    if (std::strlen(b) != n) return false;
    for (size_t i = 0; i < n; i++) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

}  // namespace

SystemLanguage from_windows_langid(uint16_t langid) {
    const unsigned primary = langid & 0x3ff, sub = langid >> 10;
    switch (primary) {  // LANG_* (winnt.h)
        case 0x36: return Afrikaans;
        case 0x01: return Arabic;
        case 0x2d: return Basque;
        case 0x23: return Belarusian;
        case 0x02: return Bulgarian;
        case 0x03: return Catalan;
        case 0x04:  // SUBLANG_CHINESE_TRADITIONAL (zh-TW), _HONGKONG, _MACAU, and zh-Hant (0x7c04)
            return sub == 0x01 || sub == 0x03 || sub == 0x05 || sub == 0x1f ? ChineseTraditional : ChineseSimplified;
        case 0x05: return Czech;
        case 0x06: return Danish;
        case 0x13: return Dutch;
        case 0x09: return English;
        case 0x25: return Estonian;
        case 0x38: return Faroese;
        case 0x0b: return Finnish;
        case 0x0c: return French;
        case 0x07: return German;
        case 0x08: return Greek;
        case 0x0d: return Hebrew;
        case 0x0e: return Hungarian;
        case 0x0f: return Icelandic;
        case 0x21: return Indonesian;
        case 0x10: return Italian;
        case 0x11: return Japanese;
        case 0x12: return Korean;
        case 0x26: return Latvian;
        case 0x27: return Lithuanian;
        case 0x14: return Norwegian;  // Bokmål and Nynorsk
        case 0x15: return Polish;
        case 0x16: return Portuguese;
        case 0x18: return Romanian;
        case 0x19: return Russian;
        case 0x1a: return SerboCroatian;  // Croatian, Serbian and Bosnian share it
        case 0x1b: return Slovak;
        case 0x24: return Slovenian;
        case 0x0a: return Spanish;
        case 0x1d: return Swedish;
        case 0x1e: return Thai;
        case 0x1f: return Turkish;
        case 0x22: return Ukrainian;
        case 0x2a: return Vietnamese;
        case 0x39: return Hindi;
        default: return Unknown;
    }
}

SystemLanguage from_vita_lang(int32_t lang) {
    // SCE_SYSTEM_PARAM_LANG_* (psp2/system_param.h), in order.
    static const SystemLanguage table[] = {
        Japanese,    // 0 JAPANESE
        English,     // 1 ENGLISH_US
        French,      // 2 FRENCH
        Spanish,     // 3 SPANISH
        German,      // 4 GERMAN
        Italian,     // 5 ITALIAN
        Dutch,       // 6 DUTCH
        Portuguese,  // 7 PORTUGUESE_PT
        Russian,     // 8 RUSSIAN
        Korean,      // 9 KOREAN
        ChineseTraditional,  // 10 CHINESE_T
        ChineseSimplified,   // 11 CHINESE_S
        Finnish,     // 12 FINNISH
        Swedish,     // 13 SWEDISH
        Danish,      // 14 DANISH
        Norwegian,   // 15 NORWEGIAN
        Polish,      // 16 POLISH
        Portuguese,  // 17 PORTUGUESE_BR
        English,     // 18 ENGLISH_GB
        Turkish,     // 19 TURKISH
    };
    if (lang < 0 || lang >= int32_t(sizeof table / sizeof table[0])) return Unknown;
    return table[lang];
}

SystemLanguage from_posix_locale(const char* locale) {
    if (!locale || !*locale) return Unknown;
    // Strip encoding (".UTF-8") and modifier ("@euro").
    std::string s(locale);
    const size_t cut = s.find_first_of(".@");
    if (cut != std::string::npos) s.resize(cut);
    if (s.empty()) return Unknown;
    if (s == "C" || s == "POSIX") return English;

    std::string lang = s;
    std::string region;
    const size_t sep = s.find_first_of("_-");
    if (sep != std::string::npos) {
        lang = s.substr(0, sep);
        region = s.substr(sep + 1);
    }
    for (char& c : lang) c = char(std::tolower(static_cast<unsigned char>(c)));
    for (char& c : region) c = char(std::tolower(static_cast<unsigned char>(c)));

    if (lang == "zh") {
        if (region.rfind("tw", 0) == 0 || region.rfind("hk", 0) == 0 || region.rfind("mo", 0) == 0 ||
            region.rfind("hant", 0) == 0) {
            return ChineseTraditional;
        }
        return ChineseSimplified;
    }
    struct Entry {
        const char* code;
        SystemLanguage lang;
    };
    static const Entry kTable[] = {
        {"af", Afrikaans},   {"ar", Arabic},     {"eu", Basque},     {"be", Belarusian}, {"bg", Bulgarian},
        {"ca", Catalan},     {"cs", Czech},      {"da", Danish},     {"nl", Dutch},      {"en", English},
        {"et", Estonian},    {"fo", Faroese},    {"fi", Finnish},    {"fr", French},     {"de", German},
        {"el", Greek},       {"he", Hebrew},     {"iw", Hebrew},     {"hu", Hungarian},  {"is", Icelandic},
        {"id", Indonesian},  {"in", Indonesian}, {"it", Italian},    {"ja", Japanese},   {"ko", Korean},
        {"lv", Latvian},     {"lt", Lithuanian}, {"no", Norwegian},  {"nb", Norwegian},  {"nn", Norwegian},
        {"pl", Polish},      {"pt", Portuguese}, {"ro", Romanian},   {"ru", Russian},    {"sh", SerboCroatian},
        {"hr", SerboCroatian}, {"sr", SerboCroatian}, {"bs", SerboCroatian}, {"sk", Slovak}, {"sl", Slovenian},
        {"es", Spanish},     {"sv", Swedish},    {"th", Thai},       {"tr", Turkish},    {"uk", Ukrainian},
        {"vi", Vietnamese},  {"hi", Hindi},
    };
    for (const Entry& e : kTable) {
        if (lang == e.code) return e.lang;
    }
    return Unknown;
}

const char* name(SystemLanguage lang) {
    const int32_t idx = int32_t(lang);
    if (idx < 0 || idx > int32_t(Unknown)) return kNames[Unknown];
    return kNames[idx];
}

bool from_name(const char* s, SystemLanguage& out) {
    if (!s) return false;
    while (*s && std::isspace(static_cast<unsigned char>(*s))) s++;
    size_t len = std::strlen(s);
    while (len > 0 && std::isspace(static_cast<unsigned char>(s[len - 1]))) len--;
    if (len == 0) return false;
    for (int32_t i = 0; i <= int32_t(Unknown); i++) {
        if (iequals_ascii(s, len, kNames[i])) {
            out = static_cast<SystemLanguage>(i);
            return true;
        }
    }
    return false;
}

SystemLanguage resolve_override(const char* env_value, SystemLanguage platform_lang, bool* overridden, bool* invalid) {
    if (overridden) *overridden = false;
    if (invalid) *invalid = false;
    if (!env_value) return platform_lang;
    const char* p = env_value;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) p++;
    if (!*p) return platform_lang;
    SystemLanguage parsed = Unknown;
    if (from_name(p, parsed)) {
        if (overridden) *overridden = true;
        return parsed;
    }
    if (invalid) *invalid = true;
    return platform_lang;
}

SystemLanguage resolve_system_language(SystemLanguage platform_lang, bool* overridden, bool* invalid) {
    return resolve_override(std::getenv("RADICAL_SYSTEM_LANGUAGE"), platform_lang, overridden, invalid);
}

}  // namespace radical::language
