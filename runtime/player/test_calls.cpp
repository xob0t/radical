// TEST-ONLY harness: an opt-in allowlist of the game's own static methods at given frames; see test_calls.h.
#include "player/test_calls.h"

#if defined(_WIN32) || defined(__vita__)
constexpr wchar_t kCanonicalSep = L'\\';
#else
constexpr wchar_t kCanonicalSep = L'/';
#endif

#ifdef _WIN32
#include <windows.h>
#endif

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "core/log.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::player::test_calls {

namespace {

// The only methods the harness will call: RADICAL_TEST_CALLS_ALLOW's entries (set_allowlist). Empty
// until set, so a run that names no allowlist calls nothing.
std::vector<Allowed> g_allowed;

struct Arg {
    char kind = 'i';
    int32_t i = 0;
    uint8_t b = 0;  // System.Boolean is one byte
};

struct Call {
    int line = 0;
    std::string klass;
    std::string method;
    std::string kinds;  // one char per arg, as Allowed::args
    std::vector<Arg> args;
    std::string source;
};

std::multimap<int, Call> g_calls;
bool g_failed = false;

bool tokenize(const std::string& line, std::vector<std::string>& out) {
    size_t i = 0;
    while (i < line.size()) {
        char c = line[i];
        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            continue;
        }
        if (c == '#') break;
        if (c == '"') return false;  // no string arguments
        std::string tok;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '#') tok += line[i++];
        out.push_back(tok);
    }
    return true;
}

// A whole decimal token in [lo, hi]: optional '-', digits only, no overflow.
bool parse_int(const std::string& t, long lo, long hi, long& out) {
    if (t.empty()) return false;
    size_t start = t[0] == '-' ? 1 : 0;
    if (start == t.size()) return false;
    for (size_t k = start; k < t.size(); k++)
        if (t[k] < '0' || t[k] > '9') return false;
    errno = 0;
    char* end = nullptr;
    long v = std::strtol(t.c_str(), &end, 10);
    if (errno == ERANGE || !end || *end || v < lo || v > hi) return false;
    out = v;
    return true;
}

bool parse_arg(const std::string& t, Arg& a) {
    if (t == "true" || t == "false") {
        a.kind = 'b';
        a.b = t == "true";
        return true;
    }
    long v = 0;
    if (!parse_int(t, INT32_MIN, INT32_MAX, v)) return false;
    a.kind = 'i';
    a.i = int32_t(v);
    return true;
}

int type_kind(const Il2CppType* t) {
    if (il2cpp::il2cpp_type_is_byref(t)) return 0;
    switch (il2cpp::il2cpp_type_get_type(t)) {
        case IL2CPP_TYPE_I4: return 'i';
        case IL2CPP_TYPE_BOOLEAN: return 'b';
    }
    return 0;
}

// The one static method declared on `k` (not a parent) named `name` whose parameters are exactly
// `kinds`. Null if there is none, or more than one (ambiguous), with `why` set.
const MethodInfo* find_exact(Il2CppClass* k, const std::string& name, const std::string& kinds, std::string& why) {
    const MethodInfo* found = nullptr;
    int matches = 0;
    void* iter = nullptr;
    while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
        if (name != il2cpp::il2cpp_method_get_name(m) || il2cpp::il2cpp_method_is_instance(m)) continue;
        uint32_t n = il2cpp::il2cpp_method_get_param_count(m);
        if (n != kinds.size()) continue;
        bool ok = true;
        for (uint32_t i = 0; ok && i < n; i++) ok = type_kind(il2cpp::il2cpp_method_get_param(m, i)) == kinds[i];
        if (managed::takes_byref(m)) ok = false;  // the arguments are values, never slots
        if (!ok) continue;
        found = m;
        matches++;
    }
    if (matches == 1) return found;
    why = matches == 0 ? "no static method with exactly these parameter types" : "ambiguous: several methods match";
    return nullptr;
}

void run(const Call& c) {
    if (c.klass.empty() && c.method == "gc-collect") {
        RWARN("test-calls", "TEST-ONLY collection (RADICAL_TEST_CALLS): %s", c.source.c_str());
        il2cpp::il2cpp_gc_collect(1);
        return;
    }
    if (c.klass.empty() && c.method == "load-scene") {
        RWARN("test-calls", "TEST-ONLY scene load (RADICAL_TEST_CALLS): %s", c.source.c_str());
        player::load_scene_runtime(std::string(), c.args[0].i, 0);
        return;
    }
    size_t dot = c.klass.rfind('.');
    std::string ns = c.klass.substr(0, dot), name = c.klass.substr(dot + 1);
    Il2CppClass* k = managed::find_class(ns.c_str(), name.c_str());
    std::string why = "class not found";
    const MethodInfo* m = k ? find_exact(k, c.method, c.kinds, why) : nullptr;
    if (!m) {
        RERROR("test-calls", "line %d: %s.%s: %s; not called", c.line, c.klass.c_str(), c.method.c_str(), why.c_str());
        return;
    }
    std::vector<Arg> args = c.args;  // runtime_invoke wants pointers to the values
    std::vector<void*> params;
    for (Arg& a : args) params.push_back(a.kind == 'i' ? static_cast<void*>(&a.i) : static_cast<void*>(&a.b));
    RWARN("test-calls", "TEST-ONLY call (RADICAL_TEST_CALLS): %s", c.source.c_str());
    std::string phase = icalls::current_phase();
    icalls::set_phase("test call " + c.klass + "." + c.method);
    il2cpp::il2cpp_runtime_class_init(k);
    bool ok = managed::invoke(m, nullptr, params.empty() ? nullptr : params.data(), ("test call " + c.source).c_str());
    icalls::set_phase(phase);
    if (!ok) RWARN("test-calls", "line %d threw (see the managed exception above)", c.line);
}

#if defined(_WIN32) || defined(__vita__)
constexpr wchar_t kCanonicalSep = L'\\';
#else
constexpr wchar_t kCanonicalSep = L'/';
#endif

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &w[0], n);
    return w;
}

// Absolute, '\' separators, lower case, no trailing separator; empty if it can't be resolved.
std::wstring canonical(const std::string& p) {
    std::wstring w = widen(p);
    for (wchar_t& c : w)
        if (c == L'/') c = L'\\';
    DWORD need = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
    if (!need) return std::wstring();
    std::vector<wchar_t> buf(need);
    DWORD n = GetFullPathNameW(w.c_str(), need, buf.data(), nullptr);
    if (!n || n >= need) return std::wstring();
    std::wstring r(buf.data(), n);
    while (r.size() > 3 && r.back() == L'\\') r.pop_back();
    for (wchar_t& c : r) c = wchar_t(std::towlower(c));
    return r;
}

#elif defined(__vita__)
// The Vita's paths are always absolute ("ux0:data/..."): '\' separators, lower case (its file
// systems ignore case), "." and ".." resolved lexically, no trailing separator; empty for a
// relative path or a ".." above the device.
std::wstring canonical(const std::string& p) {
    size_t colon = p.find(':');
    if (colon == std::string::npos || colon == 0) return std::wstring();
    std::vector<std::string> parts;
    std::string part;
    auto flush = [&]() {
        if (part == "..") {
            if (parts.empty()) return false;
            parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        part.clear();
        return true;
    };
    for (size_t i = colon + 1; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/' || p[i] == '\\') {
            if (!flush()) return std::wstring();
        } else {
            part += p[i];
        }
    }
    std::wstring r;
    for (size_t i = 0; i <= colon; i++) r += wchar_t(std::towlower(wchar_t(uint8_t(p[i]))));
    for (size_t i = 0; i < parts.size(); i++) {
        if (i) r += L'\\';
        for (char c : parts[i]) r += wchar_t(std::towlower(wchar_t(uint8_t(c))));
    }
    return r;
}
#else
// POSIX paths (Linux): absolute "/...", case-sensitive, "." and ".." resolved lexically,
// joined with '/'. Components containing '\' are rejected so a legal Linux filename containing
// a backslash can never masquerade as a path separator.
std::wstring canonical(const std::string& p) {
    if (p.empty() || p[0] != '/') return std::wstring();
    std::vector<std::string> parts;
    std::string part;
    auto flush = [&]() {
        if (part == "..") {
            if (parts.empty()) return false;
            parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        part.clear();
        return true;
    };
    for (size_t i = 1; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') {
            if (!flush()) return std::wstring();
        } else if (p[i] == '\\') {
            return std::wstring();
        } else {
            part += p[i];
        }
    }
    std::wstring r(1, kCanonicalSep);
    for (size_t i = 0; i < parts.size(); i++) {
        if (i) r += kCanonicalSep;
        for (char c : parts[i]) r += wchar_t(uint8_t(c));
    }
    return r;
}
#endif

}  // namespace

bool path_inside(const std::string& path, const std::string& dir) {
    std::wstring p = canonical(path), d = canonical(dir);
    if (p.empty() || d.empty()) return false;
    if (p == d) return true;
    if (d.back() != kCanonicalSep) d += kCanonicalSep;
    return p.compare(0, d.size(), d) == 0;
}

std::string sandbox_problem(const std::string& work_dir, const std::string& sandbox_dir, const std::string& persistent,
                            const std::string& prefs, const std::string& temp) {
    if (canonical(sandbox_dir).empty() || canonical(sandbox_dir) != canonical(work_dir + "/sandbox"))
        return "the sandbox " + sandbox_dir + " is not <--work>/sandbox (" + work_dir + "/sandbox)";
    const std::pair<const char*, const std::string*> paths[] = {
        {"persistentDataPath", &persistent}, {"the PlayerPrefs file", &prefs}, {"temporaryCachePath", &temp}};
    for (const auto& [what, p] : paths)
        if (p->empty() || !path_inside(*p, sandbox_dir)) return std::string(what) + " " + *p + " is outside the sandbox " + sandbox_dir;
    return std::string();
}

std::string parse_allowlist(const std::string& text, std::vector<Allowed>& out) {
    out.clear();
    size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == ';') {
            i++;
            continue;
        }
        if (c == '#') {  // a comment, to the end of the line
            while (i < text.size() && text[i] != '\n') i++;
            continue;
        }
        size_t end = i;  // the entry runs to the next separator
        while (end < text.size() && !std::strchr(" \t\r\n,;#", text[end])) end++;
        const std::string entry = text.substr(i, end - i);
        i = end;
        const std::string bad = "entry '" + entry + "': expected Namespace.Class.method(<kinds>)";
        const size_t open = entry.find('(');
        if (open == std::string::npos || entry.back() != ')' || entry.find(')') != entry.size() - 1) return bad;
        const std::string name = entry.substr(0, open), kinds = entry.substr(open + 1, entry.size() - open - 2);
        const size_t dot = name.rfind('.');
        // A namespace, a class and a method: at least two dots, no empty part.
        if (dot == std::string::npos || dot == 0 || dot + 1 == name.size() || name.find("..") != std::string::npos ||
            name.front() == '.' || name.rfind('.', dot - 1) == std::string::npos)
            return bad;
        for (char ch : name)
            if (!std::isalnum(uint8_t(ch)) && ch != '_' && ch != '.' && ch != '`') return bad;
        for (char k : kinds)
            if (k != 'i' && k != 'b') return "entry '" + entry + "': parameter kinds are 'i' (int32) or 'b' (bool)";
        out.push_back({name.substr(0, dot), name.substr(dot + 1), kinds});
    }
    return std::string();
}

void set_allowlist(std::vector<Allowed> allowed) { g_allowed = std::move(allowed); }

std::string allowlist_problem(const std::string& klass, const std::string& method, const std::string& arg_kinds) {
    if (g_allowed.empty()) return klass + "." + method + " is not allowed: RADICAL_TEST_CALLS_ALLOW names no methods";
    bool name_known = false;
    for (const Allowed& a : g_allowed) {
        if (klass != a.klass || method != a.method) continue;
        name_known = true;
        if (arg_kinds == a.args) return std::string();
    }
    if (!name_known) return klass + "." + method + " is not on the harness's allowlist (RADICAL_TEST_CALLS_ALLOW)";
    return klass + "." + method + ": the arguments don't match its allowlisted signature";
}

void init(const std::string& work_dir, const std::string& sandbox_dir) {
    const char* path = std::getenv("RADICAL_TEST_CALLS");
    if (!path || !*path) return;
    RWARN("test-calls", "TEST-ONLY harness requested: %s", path);
    // The sandbox check first: the allowlisted calls write the game's save, which must land in
    // this run's own --work folder.
    std::string problem = sandbox_problem(work_dir, sandbox_dir, state.persistent_data_path, state.prefs_path,
                                          state.temporary_cache_path);
    if (!problem.empty()) {
        RERROR("test-calls", "sandbox check failed: %s; not running", problem.c_str());
        g_failed = true;
        return;
    }
    RLOG("test-calls", "sandbox check passed: persistentDataPath %s, PlayerPrefs %s and temporaryCachePath %s are inside %s",
         state.persistent_data_path.c_str(), state.prefs_path.c_str(), state.temporary_cache_path.c_str(), sandbox_dir.c_str());

    // The allowlist: RADICAL_TEST_CALLS_ALLOW, inline or "@<file>". Unset or empty allows nothing.
    std::string allow_text;
    if (const char* allow = std::getenv("RADICAL_TEST_CALLS_ALLOW"); allow && *allow) {
        if (allow[0] == '@') {
            std::ifstream af(allow + 1, std::ios::binary);
            if (!af) {
                RERROR("test-calls", "RADICAL_TEST_CALLS_ALLOW: cannot open %s; not running", allow + 1);
                g_failed = true;
                return;
            }
            allow_text.assign(std::istreambuf_iterator<char>(af), std::istreambuf_iterator<char>());
        } else {
            allow_text = allow;
        }
    }
    std::vector<Allowed> allowed;
    if (std::string why = parse_allowlist(allow_text, allowed); !why.empty()) {
        RERROR("test-calls", "RADICAL_TEST_CALLS_ALLOW: %s; not running", why.c_str());
        g_failed = true;
        return;
    }
    if (allowed.empty()) RWARN("test-calls", "RADICAL_TEST_CALLS_ALLOW is unset or empty: every call is refused");
    for (const Allowed& a : allowed)
        RWARN("test-calls", "TEST-ONLY allowlist: %s.%s(%s)", a.klass.c_str(), a.method.c_str(), a.args.c_str());
    set_allowlist(std::move(allowed));

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        RERROR("test-calls", "cannot open %s", path);
        g_failed = true;
        return;
    }
    std::string text;
    int line_no = 0, errors = 0;
    auto fail = [&](const std::string& why) {
        errors++;
        RERROR("test-calls", "%s:%d: %s", path, line_no, why.c_str());
    };
    while (std::getline(in, text)) {
        line_no++;
        std::vector<std::string> tok;
        if (!tokenize(text, tok)) {
            fail("string arguments are not supported");
            continue;
        }
        if (tok.empty()) continue;
        long frame = -1;
        if (tok.size() == 4 && tok[0] == "frame" && tok[2] == "load-scene" && parse_int(tok[1], 0, 1L << 30, frame)) {
            // The engine's own scene load (LoadSceneMode.Single) of a build scene, not a game method: no allowlist.
            long index = -1;
            if (!parse_int(tok[3], 0, 1L << 16, index)) {
                fail("expected 'frame <n> load-scene <build index>'");
                continue;
            }
            Call c;
            c.line = line_no;
            c.method = "load-scene";
            c.args.push_back({'i', int32_t(index), 0});
            c.source = "load-scene " + tok[3] + " at frame " + tok[1];
            g_calls.emplace(int(frame), c);
            continue;
        }
        if (tok.size() == 3 && tok[0] == "frame" && tok[2] == "gc-collect" && parse_int(tok[1], 0, 1L << 30, frame)) {
            // A full collection by the engine, not a game method: no allowlist.
            Call c;
            c.line = line_no;
            c.method = "gc-collect";
            c.source = "gc-collect at frame " + tok[1];
            g_calls.emplace(int(frame), c);
            continue;
        }
        if (tok.size() < 5 || tok[0] != "frame" || tok[2] != "call" || !parse_int(tok[1], 0, 1L << 30, frame)) {
            fail("expected 'frame <0..2^30> call <Namespace.Class> <method> [args...]'");
            continue;
        }
        Call c;
        c.line = line_no;
        c.klass = tok[3];
        c.method = tok[4];
        c.source = c.klass + "." + c.method + "(";
        bool bad = false;
        for (size_t i = 5; i < tok.size(); i++) {
            Arg a;
            if (!parse_arg(tok[i], a)) {
                fail("bad argument '" + tok[i] + "': int32 (decimal, in range) or true/false");
                bad = true;
                break;
            }
            c.args.push_back(a);
            c.kinds += a.kind;
            c.source += (i > 5 ? ", " : "") + tok[i];
        }
        if (bad) continue;
        c.source += ") at frame " + tok[1];
        if (std::string why = allowlist_problem(c.klass, c.method, c.kinds); !why.empty()) {
            fail(why);
            continue;
        }
        g_calls.emplace(int(frame), c);
    }
    if (errors) {
        RERROR("test-calls", "%s: %d bad line(s); not running", path, errors);
        g_failed = true;
        return;
    }
    RWARN("test-calls", "TEST-ONLY harness on: %s, %zu call(s)", path, g_calls.size());
}

bool failed() { return g_failed; }

void run_frame(int frame) {
    auto range = g_calls.equal_range(frame);
    for (auto it = range.first; it != range.second; ++it) run(it->second);
}

}  // namespace radical::player::test_calls
