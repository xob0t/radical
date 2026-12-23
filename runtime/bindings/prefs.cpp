// PlayerPrefs, kept in a text file in the sandbox (player::state.prefs_path) instead of the
// registry. Loaded on first use, written by PlayerPrefs.Save and at the end of a run.
//
// File: one entry per line, "<type> <key> <value>", type i (int32), f (float, %.9g, exact)
// or s (string); key and string values percent-encode bytes below 0x21, '%' and 0x7f.
// Like Unity on Windows, a Get of another type than the key holds returns the default.
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

extern "C" uint64_t radical_vita_stat_cache_invalidate(const char* path) __attribute__((weak));
#endif

#include "core/log.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

struct Pref {
    char type = 'i';
    int32_t i = 0;
    float f = 0;
    std::string s;
};
std::map<std::string, Pref> g_prefs;
bool g_loaded = false;
bool g_dirty = false;

std::string encode(const std::string& in) {
    std::string out;
    for (unsigned char c : in) {
        if (c <= 0x20 || c == '%' || c == 0x7f) {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        } else {
            out += char(c);
        }
    }
    return out;
}

std::string decode(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] == '%' && i + 2 < in.size()) {
            out += char(std::strtol(in.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

void load() {
    if (g_loaded) return;
    g_loaded = true;
    g_prefs.clear();
    const std::string& path = player::state.prefs_path;
    if (path.empty()) return;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return;
    std::string data;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
    std::fclose(f);
    size_t pos = 0, count = 0;
    while (pos < data.size()) {
        size_t end = data.find('\n', pos);
        if (end == std::string::npos) end = data.size();
        std::string line = data.substr(pos, end - pos);
        pos = end + 1;
        if (line.size() < 3 || line[1] != ' ') continue;
        size_t sp = line.find(' ', 2);
        if (sp == std::string::npos) continue;
        Pref p;
        p.type = line[0];
        std::string key = decode(line.substr(2, sp - 2));
        std::string value = line.substr(sp + 1);
        if (p.type == 'i') p.i = int32_t(std::strtol(value.c_str(), nullptr, 10));
        else if (p.type == 'f') p.f = std::strtof(value.c_str(), nullptr);
        else if (p.type == 's') p.s = decode(value);
        else continue;
        g_prefs[key] = p;
        count++;
    }
    RLOG("prefs", "loaded %zu PlayerPrefs from %s", count, path.c_str());
}

bool save() {
    load();
    const std::string& path = player::state.prefs_path;
    if (path.empty()) return false;
    std::string tmp = path + ".tmp";
    std::string out;
    out.reserve(g_prefs.size() * 32);
    char num[64];
    for (const auto& kv : g_prefs) {
        const Pref& p = kv.second;
        std::string key = encode(kv.first);
        if (p.type == 'i') {
            int n = std::snprintf(num, sizeof num, "%d\n", p.i);
            out += "i ";
            out += key;
            out += ' ';
            if (n > 0) out.append(num, size_t(n));
        } else if (p.type == 'f') {
            int n = std::snprintf(num, sizeof num, "%.9g\n", double(p.f));
            out += "f ";
            out += key;
            out += ' ';
            if (n > 0) out.append(num, size_t(n));
        } else {
            out += "s ";
            out += key;
            out += ' ';
            out += encode(p.s);
            out += '\n';
        }
    }
#ifdef __vita__
    if (radical_vita_stat_cache_invalidate) {
        radical_vita_stat_cache_invalidate(tmp.c_str());
        radical_vita_stat_cache_invalidate(path.c_str());
    }
    SceUID fd = sceIoOpen(tmp.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) {
        RERROR("prefs", "cannot write %s", tmp.c_str());
        return false;
    }
    size_t pos = 0;
    bool write_ok = true;
    while (pos < out.size()) {
        int rc = sceIoWrite(fd, out.data() + pos, SceSize(out.size() - pos));
        if (rc <= 0) {
            write_ok = false;
            break;
        }
        pos += size_t(rc);
    }
    int close_rc = sceIoClose(fd);
    if (!write_ok || close_rc < 0) {
        sceIoRemove(tmp.c_str());
        if (radical_vita_stat_cache_invalidate) radical_vita_stat_cache_invalidate(tmp.c_str());
        RERROR("prefs", "cannot write %s", tmp.c_str());
        return false;
    }
    sceIoRemove(path.c_str());
    if (sceIoRename(tmp.c_str(), path.c_str()) < 0) {
        if (radical_vita_stat_cache_invalidate) {
            radical_vita_stat_cache_invalidate(tmp.c_str());
            radical_vita_stat_cache_invalidate(path.c_str());
        }
        RERROR("prefs", "cannot replace %s", path.c_str());
        return false;
    }
    if (radical_vita_stat_cache_invalidate) {
        radical_vita_stat_cache_invalidate(tmp.c_str());
        radical_vita_stat_cache_invalidate(path.c_str());
    }
#else
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        RERROR("prefs", "cannot write %s", tmp.c_str());
        return false;
    }
    bool write_ok = out.empty() || std::fwrite(out.data(), 1, out.size(), f) == out.size();
    bool close_ok = std::fclose(f) == 0;
    if (!write_ok || !close_ok) {
        std::remove(tmp.c_str());
        RERROR("prefs", "cannot write %s", tmp.c_str());
        return false;
    }
    std::remove(path.c_str());
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        RERROR("prefs", "cannot replace %s", path.c_str());
        return false;
    }
#endif
    g_dirty = false;
    return true;
}

const Pref* find(const std::string& key, char type) {
    load();
    auto it = g_prefs.find(key);
    return it != g_prefs.end() && it->second.type == type ? &it->second : nullptr;
}

void set(const std::string& key, const Pref& p) {
    load();
    g_prefs[key] = p;
    g_dirty = true;
}

}  // namespace

namespace radical::player {

void save_player_prefs() {
    if (g_loaded && g_dirty) save();
}

void reload_player_prefs() {
    g_loaded = false;
    g_dirty = false;
    load();
}

}  // namespace radical::player

RADICAL_ICALL("UnityEngine.PlayerPrefs::TrySetInt_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)", bool,
              prefs_set_int, (ManagedSpanWrapper* key, int32_t value)) {
    Pref p;
    p.type = 'i';
    p.i = value;
    set(managed::to_utf8(key), p);
    return true;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::TrySetFloat_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Single)", bool,
              prefs_set_float, (ManagedSpanWrapper* key, float value)) {
    Pref p;
    p.type = 'f';
    p.f = value;
    set(managed::to_utf8(key), p);
    return true;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::TrySetSetString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, prefs_set_string, (ManagedSpanWrapper* key, ManagedSpanWrapper* value)) {
    Pref p;
    p.type = 's';
    p.s = managed::to_utf8(value);
    set(managed::to_utf8(key), p);
    return true;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::TrySetInt(System.String,System.Int32)", bool, prefs_set_int_direct,
              (Il2CppString* key, int32_t value)) {
    Pref p;
    p.type = 'i';
    p.i = value;
    set(managed::to_utf8(key), p);
    return true;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::TrySetFloat(System.String,System.Single)", bool, prefs_set_float_direct,
              (Il2CppString* key, float value)) {
    Pref p;
    p.type = 'f';
    p.f = value;
    set(managed::to_utf8(key), p);
    return true;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::TrySetSetString(System.String,System.String)", bool, prefs_set_string_direct,
              (Il2CppString* key, Il2CppString* value)) {
    Pref p;
    p.type = 's';
    p.s = managed::to_utf8(value);
    set(managed::to_utf8(key), p);
    return true;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::GetInt(System.String,System.Int32)", int32_t, prefs_get_int_direct,
              (Il2CppString* key, int32_t default_value)) {
    const Pref* p = find(managed::to_utf8(key), 'i');
    return p ? p->i : default_value;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::GetFloat(System.String,System.Single)", float, prefs_get_float_direct,
              (Il2CppString* key, float default_value)) {
    const Pref* p = find(managed::to_utf8(key), 'f');
    return p ? p->f : default_value;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::GetString(System.String,System.String)", Il2CppString*, prefs_get_string_direct,
              (Il2CppString* key, Il2CppString* default_value)) {
    const Pref* p = find(managed::to_utf8(key), 's');
    return p ? il2cpp::il2cpp_string_new(p->s.c_str())
             : (default_value ? default_value : il2cpp::il2cpp_string_new(""));
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::HasKey(System.String)", bool, prefs_has_key_direct, (Il2CppString* key)) {
    load();
    return g_prefs.count(managed::to_utf8(key)) != 0;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::DeleteKey(System.String)", void, prefs_delete_key_direct, (Il2CppString* key)) {
    load();
    if (g_prefs.erase(managed::to_utf8(key)) > 0) g_dirty = true;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::GetInt_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)", int32_t,
              prefs_get_int, (ManagedSpanWrapper* key, int32_t default_value)) {
    const Pref* p = find(managed::to_utf8(key), 'i');
    return p ? p->i : default_value;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::GetFloat_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Single)", float,
              prefs_get_float, (ManagedSpanWrapper* key, float default_value)) {
    const Pref* p = find(managed::to_utf8(key), 'f');
    return p ? p->f : default_value;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::GetString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, prefs_get_string, (ManagedSpanWrapper* key, ManagedSpanWrapper* default_value, ManagedSpanWrapper* ret)) {
    const Pref* p = find(managed::to_utf8(key), 's');
    managed::set_out_string(ret, p ? p->s : managed::to_utf8(default_value));
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::HasKey_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", bool, prefs_has_key,
              (ManagedSpanWrapper* key)) {
    load();
    return g_prefs.count(managed::to_utf8(key)) != 0;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::DeleteKey_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              prefs_delete_key, (ManagedSpanWrapper* key)) {
    load();
    if (g_prefs.erase(managed::to_utf8(key)) > 0) g_dirty = true;
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::DeleteAll()", void, prefs_delete_all, ()) {
    load();
    if (!g_prefs.empty()) {
        g_prefs.clear();
        g_dirty = true;
    }
}

RADICAL_ICALL("UnityEngine.PlayerPrefs::Save()", void, prefs_save, ()) {
    if (save()) RLOG("prefs", "PlayerPrefs.Save: %zu keys -> %s", g_prefs.size(), player::state.prefs_path.c_str());
}
