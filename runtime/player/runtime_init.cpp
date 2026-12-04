#include "player/runtime_init.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/profile.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::runtime_init {

namespace {

struct Entry {
    std::string assembly, ns, klass, method;
    int load_type = -1;
    bool unity_class = false;
};

std::vector<Entry> g_entries;
bool g_loaded = false;
bool g_ran[5] = {};

// A small JSON reader for the file's shape: {"root":[{"key": "string" | number | bool, ...}, ...]}. Values of other
// keys may be any JSON value; they are skipped.
class Reader {
public:
    explicit Reader(const std::string& s) : s_(s) {}

    bool root(std::vector<Entry>& out) {
        if (!expect('{')) return false;
        if (peek('}')) return true;
        do {
            std::string key;
            if (!string(key) || !expect(':')) return false;
            if (key == "root") {
                if (!entries(out)) return false;
            } else if (!skip()) {
                return false;
            }
        } while (accept(','));
        return expect('}');
    }

private:
    const std::string& s_;
    size_t p_ = 0;

    void ws() {
        while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\n' || s_[p_] == '\r')) p_++;
    }
    bool peek(char c) {
        ws();
        if (p_ < s_.size() && s_[p_] == c) {
            p_++;
            return true;
        }
        return false;
    }
    bool accept(char c) { return peek(c); }
    bool expect(char c) { return peek(c); }

    bool string(std::string& out) {
        ws();
        if (p_ >= s_.size() || s_[p_] != '"') return false;
        p_++;
        while (p_ < s_.size() && s_[p_] != '"') {
            char c = s_[p_++];
            if (c != '\\') {
                out += c;
                continue;
            }
            if (p_ >= s_.size()) return false;
            char e = s_[p_++];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    if (p_ + 4 > s_.size()) return false;
                    unsigned v = unsigned(std::strtoul(s_.substr(p_, 4).c_str(), nullptr, 16));
                    p_ += 4;
                    if (v < 0x80) {
                        out += char(v);
                    } else if (v < 0x800) {
                        out += char(0xC0 | (v >> 6));
                        out += char(0x80 | (v & 0x3F));
                    } else {
                        out += char(0xE0 | (v >> 12));
                        out += char(0x80 | ((v >> 6) & 0x3F));
                        out += char(0x80 | (v & 0x3F));
                    }
                    break;
                }
                default: out += e; break;
            }
        }
        if (p_ >= s_.size()) return false;
        p_++;
        return true;
    }

    bool number(double& out) {
        ws();
        const char* begin = s_.c_str() + p_;
        char* end = nullptr;
        out = std::strtod(begin, &end);
        if (end == begin) return false;
        p_ += size_t(end - begin);
        return true;
    }

    bool literal(const char* word) {
        ws();
        size_t n = std::char_traits<char>::length(word);
        if (s_.compare(p_, n, word) != 0) return false;
        p_ += n;
        return true;
    }

    bool skip() {
        ws();
        if (p_ >= s_.size()) return false;
        char c = s_[p_];
        if (c == '"') {
            std::string ignored;
            return string(ignored);
        }
        if (c == '{' || c == '[') {
            const char close = c == '{' ? '}' : ']';
            p_++;
            if (peek(close)) return true;
            do {
                if (c == '{') {
                    std::string key;
                    if (!string(key) || !expect(':')) return false;
                }
                if (!skip()) return false;
            } while (accept(','));
            return expect(close);
        }
        if (literal("true") || literal("false") || literal("null")) return true;
        double ignored;
        return number(ignored);
    }

    bool entries(std::vector<Entry>& out) {
        if (!expect('[')) return false;
        if (peek(']')) return true;
        do {
            Entry e;
            if (!expect('{')) return false;
            if (!peek('}')) {
                do {
                    std::string key;
                    if (!string(key) || !expect(':')) return false;
                    bool ok = true;
                    if (key == "assemblyName") ok = string(e.assembly);
                    else if (key == "nameSpace") ok = string(e.ns);
                    else if (key == "className") ok = string(e.klass);
                    else if (key == "methodName") ok = string(e.method);
                    else if (key == "loadTypes") {
                        double v = -1;
                        ok = number(v);
                        e.load_type = int(v);
                    } else if (key == "isUnityClass") {
                        if (literal("true")) e.unity_class = true;
                        else ok = literal("false");
                    } else {
                        ok = skip();
                    }
                    if (!ok) return false;
                } while (accept(','));
                if (!expect('}')) return false;
            }
            out.push_back(std::move(e));
        } while (accept(','));
        return expect(']');
    }
};

bool parse(const std::string& json, std::vector<Entry>& out) {
    Reader r(json);
    return r.root(out);
}

// The entries of one load type in the order they run: Unity's classes, then the game's, each in file order.
std::vector<const Entry*> ordered(const std::vector<Entry>& entries, int type) {
    std::vector<const Entry*> out;
    for (int pass = 0; pass < 2; pass++)
        for (const Entry& e : entries)
            if (e.load_type == type && e.unity_class == (pass == 0)) out.push_back(&e);
    return out;
}

const int kOrder[] = {SubsystemRegistration, AfterAssembliesLoaded, BeforeSplashScreen, BeforeSceneLoad,
                      AfterSceneLoad};

const char* type_name(int type) {
    switch (type) {
        case AfterSceneLoad: return "AfterSceneLoad";
        case BeforeSceneLoad: return "BeforeSceneLoad";
        case AfterAssembliesLoaded: return "AfterAssembliesLoaded";
        case BeforeSplashScreen: return "BeforeSplashScreen";
        case SubsystemRegistration: return "SubsystemRegistration";
        default: return "?";
    }
}

std::string full_name(const Entry& e) {
    return (e.ns.empty() ? std::string() : e.ns + ".") + e.klass + "." + e.method;
}

// The class named by an entry. A nested class is written Outer/Inner or Outer+Inner.
Il2CppClass* find_entry_class(const Entry& e) {
    const std::string image = e.assembly + ".dll";
    size_t sep = e.klass.find_first_of("/+");
    if (sep == std::string::npos) return managed::find_class(image.c_str(), e.ns.c_str(), e.klass.c_str());
    Il2CppClass* k = managed::find_class(image.c_str(), e.ns.c_str(), e.klass.substr(0, sep).c_str());
    while (k && sep != std::string::npos) {
        const size_t next = e.klass.find_first_of("/+", sep + 1);
        const std::string inner = e.klass.substr(sep + 1, next == std::string::npos ? std::string::npos : next - sep - 1);
        const Il2CppImage* img = il2cpp::il2cpp_class_get_image(k);
        Il2CppClass* found = nullptr;
        const size_t n = img ? il2cpp::il2cpp_image_get_class_count(img) : 0;
        for (size_t i = 0; i < n && !found; i++) {
            auto* c = const_cast<Il2CppClass*>(il2cpp::il2cpp_image_get_class(img, i));
            if (c && il2cpp::il2cpp_class_get_declaring_type(c) == k && inner == il2cpp::il2cpp_class_get_name(c))
                found = c;
        }
        k = found;
        sep = next;
    }
    return k;
}

}  // namespace

void load(const std::string& data_dir) {
    if (g_loaded) return;
    g_loaded = true;
    const std::string path = data_dir + "/RuntimeInitializeOnLoads.json";
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        RLOG("runtimeinit", "%s: not found; no [RuntimeInitializeOnLoadMethod] methods", path.c_str());
        return;
    }
    std::string json;
    char buf[16384];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) json.append(buf, n);
    std::fclose(f);
    if (!parse(json, g_entries)) {
        RWARN("runtimeinit", "%s: malformed JSON; no [RuntimeInitializeOnLoadMethod] methods", path.c_str());
        g_entries.clear();
        return;
    }
    int counts[5] = {};
    for (const Entry& e : g_entries)
        if (e.load_type >= 0 && e.load_type < 5) counts[e.load_type]++;
    RLOG("runtimeinit", "RuntimeInitializeOnLoads.json: %zu methods (SubsystemRegistration %d, AfterAssembliesLoaded %d, "
         "BeforeSplashScreen %d, BeforeSceneLoad %d, AfterSceneLoad %d)",
         g_entries.size(), counts[SubsystemRegistration], counts[AfterAssembliesLoaded], counts[BeforeSplashScreen],
         counts[BeforeSceneLoad], counts[AfterSceneLoad]);
}

void run(LoadType type) {
    if (type < 0 || type > 4 || g_ran[type]) return;
    g_ran[type] = true;
    std::vector<const Entry*> list = ordered(g_entries, type);
    if (list.empty()) return;
    static profile::Counter* const counter = profile::counter("player: RuntimeInitializeOnLoad");
    profile::Scope timed(counter);
    const std::string saved = icalls::current_phase();
    int called = 0, missing = 0, threw = 0;
    for (const Entry* e : list) {
        const std::string name = full_name(*e);
        Il2CppClass* k = find_entry_class(*e);
        const MethodInfo* m = k ? il2cpp::il2cpp_class_get_method_from_name(k, e->method.c_str(), 0) : nullptr;
        if (!m) {
            missing++;
            RLOG("runtimeinit", "%s: %s (%s) is not in this build: skipped", type_name(type), name.c_str(),
                 e->assembly.c_str());
            continue;
        }
        const std::string what = "RuntimeInitializeOnLoad " + name;
        icalls::set_phase(std::string(type_name(type)) + " " + name);
        RLOG("runtimeinit", "%s: %s", type_name(type), name.c_str());
        called++;
        if (!managed::invoke(m, nullptr, nullptr, what.c_str())) threw++;
    }
    icalls::set_phase(saved);
    RLOG("runtimeinit", "%s: %d called (%d threw), %d not in this build", type_name(type), called, threw, missing);
}

bool parse_for_test(const std::string& json, std::string* out) {
    std::vector<Entry> entries;
    if (!parse(json, entries)) return false;
    out->clear();
    for (int type : kOrder)
        for (const Entry* e : ordered(entries, type))
            *out += std::to_string(e->load_type) + " " + (e->unity_class ? "1" : "0") + " " + e->assembly + " " + e->ns +
                    " " + e->klass + " " + e->method + "\n";
    return true;
}

}  // namespace radical::runtime_init
