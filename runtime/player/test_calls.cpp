// TEST-ONLY harness: the game's own static methods at given frames; see test_calls.h.
#include "player/test_calls.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "core/log.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::player::test_calls {

namespace {

enum class ArgKind { Int, Bool, Double, String };

struct Arg {
    ArgKind kind = ArgKind::Int;
    int32_t i = 0;
    bool b = false;
    double d = 0;
    std::string s;
};

struct Call {
    int line = 0;
    std::string klass;  // Namespace.Class
    std::string method;
    std::vector<Arg> args;
    std::string source;
};

std::multimap<int, Call> g_calls;
bool g_failed = false;

bool tokenize(const std::string& line, std::vector<std::pair<std::string, bool>>& out) {
    size_t i = 0;
    while (i < line.size()) {
        char c = line[i];
        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            continue;
        }
        if (c == '#') break;
        std::string tok;
        if (c == '"') {
            size_t end = line.find('"', i + 1);
            if (end == std::string::npos) return false;
            out.emplace_back(line.substr(i + 1, end - i - 1), true);
            i = end + 1;
            continue;
        }
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '#') tok += line[i++];
        out.emplace_back(tok, false);
    }
    return true;
}

bool parse_arg(const std::string& t, bool quoted, Arg& a) {
    if (quoted) {
        a.kind = ArgKind::String;
        a.s = t;
        return true;
    }
    if (t == "true" || t == "false") {
        a.kind = ArgKind::Bool;
        a.b = t == "true";
        return true;
    }
    errno = 0;
    char* end = nullptr;
    if (t.find_first_of(".eE") == std::string::npos) {
        long v = std::strtol(t.c_str(), &end, 10);
        if (errno || *end || t.empty() || v < INT32_MIN || v > INT32_MAX) return false;
        a.kind = ArgKind::Int;
        a.i = int32_t(v);
        return true;
    }
    double v = std::strtod(t.c_str(), &end);
    if (errno || *end || !std::isfinite(v)) return false;
    a.kind = ArgKind::Double;
    a.d = v;
    return true;
}

bool param_accepts(int type, ArgKind k) {
    switch (k) {
        case ArgKind::Int: return type == IL2CPP_TYPE_I4 || type == IL2CPP_TYPE_R4 || type == IL2CPP_TYPE_R8;
        case ArgKind::Bool: return type == IL2CPP_TYPE_BOOLEAN;
        case ArgKind::Double: return type == IL2CPP_TYPE_R4 || type == IL2CPP_TYPE_R8;
        case ArgKind::String: return type == IL2CPP_TYPE_STRING;
    }
    return false;
}

const MethodInfo* find_method(Il2CppClass* k, const Call& c) {
    for (; k; k = il2cpp::il2cpp_class_get_parent(k)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (c.method != il2cpp::il2cpp_method_get_name(m) || il2cpp::il2cpp_method_is_instance(m)) continue;
            if (il2cpp::il2cpp_method_get_param_count(m) != c.args.size()) continue;
            bool ok = true;
            for (uint32_t i = 0; ok && i < c.args.size(); i++) {
                const Il2CppType* p = il2cpp::il2cpp_method_get_param(m, i);
                ok = !il2cpp::il2cpp_type_is_byref(p) && param_accepts(il2cpp::il2cpp_type_get_type(p), c.args[i].kind);
            }
            if (ok) return m;
        }
    }
    return nullptr;
}

void run(const Call& c) {
    size_t dot = c.klass.rfind('.');
    std::string ns = dot == std::string::npos ? "" : c.klass.substr(0, dot);
    std::string name = dot == std::string::npos ? c.klass : c.klass.substr(dot + 1);
    Il2CppClass* k = managed::find_class(ns.c_str(), name.c_str());
    const MethodInfo* m = k ? find_method(k, c) : nullptr;
    if (!m) {
        RERROR("test-calls", "line %d: no static %s.%s taking these %zu argument(s)", c.line, c.klass.c_str(),
               c.method.c_str(), c.args.size());
        return;
    }
    // Values in the parameters' own types, boxed the way runtime_invoke wants them (pointers to
    // the value for value types, the object for strings).
    std::vector<int32_t> ints(c.args.size());
    std::vector<uint8_t> bools(c.args.size());
    std::vector<float> floats(c.args.size());
    std::vector<double> doubles(c.args.size());
    std::vector<void*> params(c.args.size());
    for (size_t i = 0; i < c.args.size(); i++) {
        const Arg& a = c.args[i];
        int type = il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_method_get_param(m, uint32_t(i)));
        double num = a.kind == ArgKind::Int ? double(a.i) : a.d;
        switch (type) {
            case IL2CPP_TYPE_I4: ints[i] = a.i; params[i] = &ints[i]; break;
            case IL2CPP_TYPE_BOOLEAN: bools[i] = a.b; params[i] = &bools[i]; break;
            case IL2CPP_TYPE_R4: floats[i] = float(num); params[i] = &floats[i]; break;
            case IL2CPP_TYPE_R8: doubles[i] = num; params[i] = &doubles[i]; break;
            case IL2CPP_TYPE_STRING: params[i] = il2cpp::il2cpp_string_new(a.s.c_str()); break;
        }
    }
    RWARN("test-calls", "TEST-ONLY call (RADICAL_TEST_CALLS): %s", c.source.c_str());
    std::string phase = icalls::current_phase();
    icalls::set_phase("test call " + c.klass + "." + c.method);
    il2cpp::il2cpp_runtime_class_init(k);
    bool ok = managed::invoke(m, nullptr, params.empty() ? nullptr : params.data(), ("test call " + c.source).c_str());
    icalls::set_phase(phase);
    if (!ok) RWARN("test-calls", "line %d threw (see the managed exception above)", c.line);
}

}  // namespace

void init() {
    const char* path = std::getenv("RADICAL_TEST_CALLS");
    if (!path || !*path) return;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        RERROR("test-calls", "cannot open %s", path);
        g_failed = true;
        return;
    }
    std::string text;
    int line_no = 0, errors = 0;
    while (std::getline(in, text)) {
        line_no++;
        std::vector<std::pair<std::string, bool>> tok;
        if (!tokenize(text, tok)) {
            RERROR("test-calls", "%s:%d: unterminated quote", path, line_no);
            errors++;
            continue;
        }
        if (tok.empty()) continue;
        Call c;
        c.line = line_no;
        int frame = -1;
        char* end = nullptr;
        if (tok.size() >= 5 && tok[0].first == "frame" && tok[2].first == "call") frame = int(std::strtol(tok[1].first.c_str(), &end, 10));
        if (frame < 0 || !end || *end) {
            RERROR("test-calls", "%s:%d: expected 'frame <n> call <Namespace.Class> <method> [args...]'", path, line_no);
            errors++;
            continue;
        }
        c.klass = tok[3].first;
        c.method = tok[4].first;
        c.source = c.klass + "." + c.method + "(";
        bool bad = false;
        for (size_t i = 5; i < tok.size(); i++) {
            Arg a;
            if (!parse_arg(tok[i].first, tok[i].second, a)) {
                RERROR("test-calls", "%s:%d: bad argument '%s'", path, line_no, tok[i].first.c_str());
                bad = true;
            }
            c.args.push_back(a);
            c.source += (i > 5 ? ", " : "") + (tok[i].second ? "\"" + tok[i].first + "\"" : tok[i].first);
        }
        c.source += ") at frame " + tok[1].first;
        if (bad) {
            errors++;
            continue;
        }
        g_calls.emplace(frame, c);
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
