// Native Linux host for Radical (headless first; see docs/linux.md).
//
// Shares the CLI and exit-code contract of hosts/pc/main.cpp:
//   radical --game <game dir> [--frames N] [--dump-icalls <file>] [--work <dir>] [--ignore-quit]
//           [--schemas <dir>] [--probe <names>]
//           [--game-assembly <so> [--il2cpp-data <dir>]] [--plugins <dir>]
//           [--steam-appid <id>] [--texture-pack <manifest> [--texture-budget <MiB>]] [--cg-programs <manifest>]
//           [--texture-subst <manifest>|none] [--export-cg-jobs <dir>]
//           [-- ...]
#include <dlfcn.h>
#include <dirent.h>
#include <execinfo.h>
#include <limits.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "assets/assets.h"
#include "assets/scene.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/sha256.h"
#include "gfx/gxm/shader_cache.h"
#include "player/bench.h"
#include "player/player.h"
#include "player/report.h"
#include "player/timing.h"
#include "render/objects.h"
#include "render/program_source.h"
#include "render/renderer.h"
#include "render/texture_budget.h"
#include "render/texture_pack.h"
#include "render/texture_subst.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"

using namespace radical;

namespace {

bool exists(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0;
}

bool is_dir(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Resolves `p` against the current working directory without requiring the target to exist yet.
bool full_path(const std::string& p, std::string& out) {
    if (p.empty()) return false;
    std::string combined;
    if (p[0] == '/') {
        combined = p;
    } else {
        char cwd[PATH_MAX];
        if (!::getcwd(cwd, sizeof cwd)) return false;
        combined = std::string(cwd) + "/" + p;
    }
    // Lexically normalize '.' and '..' components so non-existent output paths work cleanly.
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < combined.size()) {
        while (i < combined.size() && combined[i] == '/') i++;
        size_t j = i;
        while (j < combined.size() && combined[j] != '/') j++;
        if (j > i) {
            std::string seg = combined.substr(i, j - i);
            if (seg == ".") {
                // skip
            } else if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
            } else {
                parts.push_back(std::move(seg));
            }
        }
        i = j;
    }
    std::string res = "/";
    for (size_t k = 0; k < parts.size(); k++) {
        if (k > 0) res += '/';
        res += parts[k];
    }
    out = std::move(res);
    return true;
}

bool parse_mib(const char* v, int64_t& out) {
    uint64_t n = 0;
    std::string why;
    if (!render::texture_budget::parse_mib(v ? v : "", render::texture_budget::max_mib(), n, why)) {
        std::fprintf(stderr, "%s\n", why.c_str());
        return false;
    }
    out = int64_t(n);
    return true;
}

bool parse_steam_appid(const std::string& s, uint32_t& out) {
    if (s.empty()) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + uint64_t(c - '0');
        if (v > UINT32_MAX) return false;
    }
    if (v == 0) return false;
    out = uint32_t(v);
    return true;
}

std::string sha256_file(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return std::string();
    Sha256 h;
    std::vector<uint8_t> buf(1 << 20);
    size_t n = 0;
    while ((n = std::fread(buf.data(), 1, buf.size(), f)) > 0) h.update(buf.data(), n);
    const bool ok = !std::ferror(f);
    std::fclose(f);
    if (!ok) return std::string();
    uint8_t digest[32];
    h.finish(digest);
    return hex(digest, sizeof digest);
}

struct GameAssemblyManifest {
    std::string backend = "il2cpp";
    std::string lib_sha256;
    std::string metadata_sha256;
};

bool read_manifest(const std::string& lib, GameAssemblyManifest& out, std::string& why) {
    const size_t slash = lib.find_last_of('/');
    const std::string manifest = (slash == std::string::npos ? "" : lib.substr(0, slash + 1)) + "radical-manifest.txt";
    std::FILE* f = std::fopen(manifest.c_str(), "rb");
    if (!f) {
        why = "no radical-manifest.txt next to it (the package stage of tools/recovered/build.py writes one)";
        return false;
    }
    out = GameAssemblyManifest{};
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        char name[128], value[128];
        if (std::sscanf(line, "%127s %127s", name, value) != 2) continue;
        if (std::strcmp(name, "backend") == 0) out.backend = value;
        else if (std::strcmp(name, "GameAssembly.so") == 0 || std::strcmp(name, "GameAssembly.dll") == 0)
            out.lib_sha256 = value;
        else if (std::strcmp(name, "global-metadata.dat") == 0) out.metadata_sha256 = value;
    }
    std::fclose(f);
    if (out.backend != "il2cpp" && out.backend != "dn2cpp") {
        why = "radical-manifest.txt names unknown backend '" + out.backend + "'";
        return false;
    }
    if (out.lib_sha256.empty()) {
        why = "radical-manifest.txt lacks a GameAssembly.so / GameAssembly.dll hash";
        return false;
    }
    if (out.backend == "il2cpp" && out.metadata_sha256.empty()) {
        why = "radical-manifest.txt lacks a global-metadata.dat hash";
        return false;
    }
    return true;
}

bool check_manifest(const std::string& lib, const std::string& il2cpp_data_dir, std::string& backend_out,
                    std::string& why) {
    GameAssemblyManifest m;
    if (!read_manifest(lib, m, why)) return false;
    if (sha256_file(lib) != m.lib_sha256) {
        why = "the shared library's SHA-256 is not the manifest's: it isn't the build the manifest describes";
        return false;
    }
    if (m.backend == "dn2cpp") {
        if (!il2cpp_data_dir.empty()) {
            why = "--il2cpp-data is not used with a dn2cpp GameAssembly";
            return false;
        }
        backend_out = m.backend;
        return true;
    }
    if (il2cpp_data_dir.empty()) {
        why = "IL2CPP --game-assembly requires --il2cpp-data";
        return false;
    }
    const std::string metadata = il2cpp_data_dir + "/Metadata/global-metadata.dat";
    if (!exists(metadata)) {
        why = "no Metadata/global-metadata.dat in --il2cpp-data " + il2cpp_data_dir;
        return false;
    }
    if (sha256_file(metadata) != m.metadata_sha256) {
        why = "--il2cpp-data's global-metadata.dat is not the one built with this library (SHA-256 differs from the manifest)";
        return false;
    }
    backend_out = m.backend;
    return true;
}

void make_dirs(const std::string& p) {
    for (size_t i = 1; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') ::mkdir(p.substr(0, i).c_str(), 0755);
    }
}

std::string safe_component(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (static_cast<unsigned char>(c) < 32 || std::strchr("<>:\"/\\|?*", c)) c = '_';
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out.empty() ? "_" : out;
}

std::string exe_dir() {
    char buf[PATH_MAX];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    std::string s(buf);
    const size_t slash = s.find_last_of('/');
    return slash == std::string::npos ? "." : s.substr(0, slash);
}

bool absolutize_env(const char* name, const char* prefix = "") {
    const char* v = std::getenv(name);
    if (!v || !*v) return true;
    std::string value = v;
    const size_t n = std::strlen(prefix);
    if (value.compare(0, n, prefix) != 0 || value.size() == n) return true;
    std::string path;
    if (!full_path(value.substr(n), path)) {
        std::fprintf(stderr, "cannot resolve %s=%s\n", name, value.c_str());
        return false;
    }
    const std::string resolved = std::string(prefix) + path;
    if (resolved == value) return true;
    if (::setenv(name, resolved.c_str(), 1) != 0) {
        std::fprintf(stderr, "cannot set %s=%s: %s\n", name, resolved.c_str(), std::strerror(errno));
        return false;
    }
    return true;
}

// --- GameAssembly and plugins -----------------------------------------------------------------

void* g_game_assembly = nullptr;
std::string g_plugins_dir;
std::mutex g_plugin_paths_mutex;
std::deque<std::string> g_plugin_paths;
std::string g_report_path;
std::atomic<bool> g_in_crash{false};

void* resolve_export(const char* name, void*) {
    return ::dlsym(g_game_assembly, name);
}

const Il2CppNativeChar* find_plugin(const Il2CppNativeChar* name) {
    if (!name || !*name) return name;
    std::string n = name;
    if (n.find('/') == std::string::npos && n.find('\\') == std::string::npos) {
        for (const std::string& candidate : {g_plugins_dir + "/" + n, g_plugins_dir + "/" + n + ".so",
                                             g_plugins_dir + "/lib" + n + ".so"}) {
            if (exists(candidate)) {
                const char* stored = nullptr;
                {
                    std::lock_guard<std::mutex> lock(g_plugin_paths_mutex);
                    for (const std::string& existing : g_plugin_paths) {
                        if (existing == candidate) {
                            stored = existing.c_str();
                            break;
                        }
                    }
                    if (!stored) {
                        g_plugin_paths.push_back(candidate);
                        stored = g_plugin_paths.back().c_str();
                    }
                }
                RLOG("plugin", "P/Invoke library '%s' -> %s", n.c_str(), candidate.c_str());
                return stored;
            }
        }
    }
    RLOG("plugin", "P/Invoke library '%s' (not in Plugins, left to the system search)", n.c_str());
    return name;
}

void on_crash_signal(int sig) {
    if (g_in_crash.exchange(true)) ::_exit(3);
    log_enter_emergency();
    char phase[256];
    icalls::current_phase_copy(phase, sizeof phase);
    RERROR("native", "signal %d [%s]", sig, phase);
    void* bt[32];
    const int n = ::backtrace(bt, 32);
    for (int i = 0; i < n; i++) {
        Dl_info info{};
        if (::dladdr(bt[i], &info) && info.dli_fname) {
            const uintptr_t off = uintptr_t(bt[i]) - uintptr_t(info.dli_fbase);
            RERROR("native", "    %s+0x%llx (%s)", info.dli_fname, (unsigned long long)off,
                   info.dli_sname ? info.dli_sname : "?");
        } else {
            RERROR("native", "    0x%llx", (unsigned long long)uintptr_t(bt[i]));
        }
    }
    ::_exit(3);
}

int export_cg_jobs(const std::string& out_dir) {
    make_dirs(out_dir);
    serialize::AssetDatabase& db = assets::db();
    std::map<uint64_t, gfx::gxm::CgCompileJob> jobs;
    auto add_job = [&](gfx::Stage stage, const std::string& label, const std::string& source,
                       const std::vector<std::string>& defines) {
        const uint64_t key = gfx::gxm::cache_key(stage, source, defines);
        if (jobs.count(key)) return;
        gfx::gxm::CgCompileJob j;
        j.key = key;
        j.stage = stage;
        j.label = label;
        j.source = source;
        j.defines = defines;
        jobs.emplace(key, std::move(j));
    };
    add_job(gfx::Stage::Vertex, "<gxm-clear> vertex", gfx::gxm::kClearVertexCg, {});
    add_job(gfx::Stage::Fragment, "<gxm-clear> fragment", gfx::gxm::kClearFragmentCg, {});

    size_t shaders_seen = 0, shaders_with_cg = 0;
    for (serialize::SerializedFile* f : db.files()) {
        for (const serialize::ObjectInfo& info : f->objects()) {
            if (f->object_class_id(info) != 48) continue;
            auto sd = render::load_shader(db, serialize::ObjectHandle{f, &info});
            if (!sd) continue;
            shaders_seen++;
            bool had_cg = false;
            for (const render::SubShader& sub : sd->subshaders) {
                for (size_t pi = 0; pi < sub.passes.size(); pi++) {
                    const render::ShaderPass& pass = sub.passes[pi];
                    auto has_pass_cg = [&](const std::vector<render::CgProgram>& list) {
                        for (const render::CgProgram& p : list)
                            if (p.pass == int(pi) && p.shader == sd->name) return true;
                        return false;
                    };
                    if (!has_pass_cg(render::game_cg_programs()) && !has_pass_cg(render::builtin_cg_programs()))
                        continue;
                    auto emit_variant = [&](const render::ProgramVariant& v, const render::CgProgram* cg) {
                        if (!cg) return;
                        had_cg = true;
                        const bool vert = v.key.stage == gfx::Stage::Vertex;
                        const std::vector<std::string> defs = render::cg_defines(v.key, v.layout);
                        std::string label = sd->name + " pass " + std::to_string(pi) + (vert ? " vs" : " fs");
                        if (!v.key.keywords.empty()) {
                            label += " [";
                            for (size_t k = 0; k < v.key.keywords.size(); k++)
                                label += (k ? " " : "") + v.key.keywords[k];
                            label += "]";
                        }
                        add_job(v.key.stage, label, vert ? cg->vertex : cg->fragment, defs);
                    };
                    for (const render::ProgramVariant& vs : pass.vs.variants) {
                        render::ensure_variant_ready(vs);
                        emit_variant(vs, vs.cg);
                    }
                    for (const render::ProgramVariant& ps : pass.ps.variants) {
                        render::ensure_variant_ready(ps);
                        emit_variant(ps, ps.cg);
                    }
                    for (const render::ProgramVariant& vs : pass.vs.variants) {
                        for (const render::ProgramVariant& ps : pass.ps.variants) {
                            const render::CgProgram* pair_cg = render::pick_cg_pair_program(
                                vs.cg, ps.cg, vs.key.shader, vs.key.pass, vs.key.keywords, ps.key.keywords);
                            if (!pair_cg) continue;
                            if (pair_cg != vs.cg) emit_variant(vs, pair_cg);
                            if (pair_cg != ps.cg) emit_variant(ps, pair_cg);
                        }
                    }
                }
            }
            if (had_cg) shaders_with_cg++;
        }
    }

    std::vector<gfx::gxm::CgCompileJob> ordered;
    ordered.reserve(jobs.size());
    for (auto& kv : jobs) ordered.push_back(std::move(kv.second));
    const std::vector<uint8_t> bin = gfx::gxm::encode_cg_jobs(ordered);

    const std::string bin_path = out_dir + "/cg-jobs.bin";
    const std::string tsv_path = out_dir + "/cg-jobs.tsv";
    {
        std::FILE* bf = std::fopen(bin_path.c_str(), "wb");
        if (!bf || (!bin.empty() && std::fwrite(bin.data(), 1, bin.size(), bf) != bin.size())) {
            if (bf) std::fclose(bf);
            RERROR("host", "--export-cg-jobs: failed to write %s", bin_path.c_str());
            return 1;
        }
        std::fclose(bf);
    }
    {
        std::FILE* tf = std::fopen(tsv_path.c_str(), "wb");
        if (!tf) {
            RERROR("host", "--export-cg-jobs: failed to write %s", tsv_path.c_str());
            return 1;
        }
        std::fprintf(tf, "key\tstage\tlabel\tdefines\n");
        for (const gfx::gxm::CgCompileJob& j : ordered) {
            std::string defs;
            for (size_t i = 0; i < j.defines.size(); i++) defs += (i ? " " : "") + j.defines[i];
            std::fprintf(tf, "%016llx\t%s\t%s\t%s\n", (unsigned long long)j.key,
                         j.stage == gfx::Stage::Vertex ? "vs" : "fs", j.label.c_str(), defs.c_str());
        }
        std::fclose(tf);
    }
    RLOG("host", "--export-cg-jobs: %zu unique GXP compile jobs from %zu shaders (%zu with Cg programs) -> %s (%zu bytes)",
         ordered.size(), shaders_seen, shaders_with_cg, bin_path.c_str(), bin.size());
    std::fprintf(stdout, "cg-jobs: %zu unique jobs from %zu shaders (%zu with Cg programs) -> %s\n", ordered.size(),
                 shaders_seen, shaders_with_cg, bin_path.c_str());
    return 0;
}

void usage() {
    std::fprintf(stderr,
                 "usage: radical --game <game dir> [--frames N] [--dump-icalls <file>] [--work <dir>] [--ignore-quit]\n"
                 "               [--schemas <dir>] [--probe all|scene,find,resources,audio,settings,prefs,fields,input,testcalls]\n"
                 "               [--game-assembly <so> [--il2cpp-data <dir>]] [--plugins <dir>]\n"
                 "               [--steam-appid <id>] [--texture-pack <manifest> [--texture-budget <MiB>]]\n"
                 "               [--cg-programs <manifest>] [--texture-subst <manifest>|none]\n"
                 "               [--export-cg-jobs <dir>]\n"
                 "exit codes: 0 normal end; 1 runtime error; 2 bad arguments or input script; 3 native crash\n");
}

}  // namespace

int main(int argc, char** argv) {
    std::string game_dir, dump_path, work_dir, schema_dir, probe, game_assembly, il2cpp_data_dir, plugins_dir,
        pack_manifest, cg_manifest, subst_manifest, export_cg_jobs_dir;
    uint32_t steam_appid = 0;
    int64_t pack_budget_mib = -1;
    int frames = 0;
    bool ignore_quit = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--game" && i + 1 < argc) game_dir = argv[++i];
        else if (a == "--frames" && i + 1 < argc) frames = std::atoi(argv[++i]);
        else if (a == "--dump-icalls" && i + 1 < argc) dump_path = argv[++i];
        else if (a == "--work" && i + 1 < argc) work_dir = argv[++i];
        else if (a == "--ignore-quit") ignore_quit = true;
        else if (a == "--schemas" && i + 1 < argc) schema_dir = argv[++i];
        else if (a == "--probe" && i + 1 < argc) probe = argv[++i];
        else if (a == "--game-assembly" && i + 1 < argc) game_assembly = argv[++i];
        else if (a == "--il2cpp-data" && i + 1 < argc) il2cpp_data_dir = argv[++i];
        else if (a == "--plugins" && i + 1 < argc) plugins_dir = argv[++i];
        else if (a == "--steam-appid" && i + 1 < argc) {
            if (!parse_steam_appid(argv[++i], steam_appid)) {
                std::fprintf(stderr, "--steam-appid takes a non-zero unsigned 32-bit integer (1..4294967295)\n");
                return 2;
            }
        }
        else if (a == "--texture-pack" && i + 1 < argc) pack_manifest = argv[++i];
        else if (a == "--cg-programs" && i + 1 < argc) cg_manifest = argv[++i];
        else if (a == "--texture-subst" && i + 1 < argc) subst_manifest = argv[++i];
        else if (a == "--export-cg-jobs" && i + 1 < argc) export_cg_jobs_dir = argv[++i];
        else if (a == "--texture-budget" && i + 1 < argc) {
            if (!parse_mib(argv[++i], pack_budget_mib)) {
                std::fprintf(stderr, "--texture-budget takes a size in MiB\n");
                return 2;
            }
        }
        else if (a == "--") break;
        else {
            usage();
            return 2;
        }
    }

    const char* bench = player::bench_entry();
    if (game_dir.empty() && !(bench && !game_assembly.empty())) {
        usage();
        return 2;
    }

    auto resolve = [](const char* what, std::string& p) {
        if (full_path(p, p)) return true;
        std::fprintf(stderr, "cannot resolve %s %s\n", what, p.c_str());
        return false;
    };
    if (!game_dir.empty() && !resolve("--game", game_dir)) return 2;
    if (!dump_path.empty() && !resolve("--dump-icalls", dump_path)) return 2;
    if (!game_assembly.empty() && !resolve("--game-assembly", game_assembly)) return 2;
    if (!il2cpp_data_dir.empty() && !resolve("--il2cpp-data", il2cpp_data_dir)) return 2;
    if (!plugins_dir.empty() && !resolve("--plugins", plugins_dir)) return 2;
    if (pack_manifest.empty())
        if (const char* e = std::getenv("RADICAL_TEXTURE_PACK")) pack_manifest = e;
    if (pack_budget_mib < 0)
        if (const char* e = std::getenv("RADICAL_TEXTURE_BUDGET"); e && *e)
            if (!parse_mib(e, pack_budget_mib)) {
                std::fprintf(stderr, "RADICAL_TEXTURE_BUDGET takes a size in MiB\n");
                return 2;
            }
    if (!export_cg_jobs_dir.empty() && !resolve("--export-cg-jobs", export_cg_jobs_dir)) return 2;
    if (!pack_manifest.empty() && !resolve("--texture-pack", pack_manifest)) return 2;
    if (!pack_manifest.empty() && !exists(pack_manifest)) {
        std::fprintf(stderr, "no texture pack manifest %s\n", pack_manifest.c_str());
        return 2;
    }
    if (cg_manifest.empty())
        if (const char* e = std::getenv("RADICAL_CG_PROGRAMS")) cg_manifest = e;
    if (subst_manifest.empty())
        if (const char* e = std::getenv("RADICAL_TEXTURE_SUBST")) subst_manifest = e;
    if (!subst_manifest.empty() && subst_manifest != "none") {
        if (!resolve("--texture-subst", subst_manifest)) return 2;
        if (!exists(subst_manifest)) {
            std::fprintf(stderr, "no texture substitution manifest %s\n", subst_manifest.c_str());
            return 2;
        }
    }
    if (!cg_manifest.empty() && !resolve("--cg-programs", cg_manifest)) return 2;
    int64_t preload_mib = -1;
    if (const char* e = std::getenv("RADICAL_TEXTURE_PRELOAD"); e && *e)
        if (!parse_mib(e, preload_mib)) {
            std::fprintf(stderr, "RADICAL_TEXTURE_PRELOAD takes a size in MiB\n");
            return 2;
        }
    if (pack_budget_mib >= 0 && pack_manifest.empty()) {
        std::fprintf(stderr, "--texture-budget needs --texture-pack\n");
        return 2;
    }

    std::string game_assembly_backend = "il2cpp";
    if (game_assembly.empty() && !il2cpp_data_dir.empty()) {
        std::fprintf(stderr, "--il2cpp-data requires --game-assembly\n");
        return 2;
    }
    if (!game_assembly.empty()) {
        std::string why;
        if (!check_manifest(game_assembly, il2cpp_data_dir, game_assembly_backend, why)) {
            std::fprintf(stderr, "--game-assembly %s: %s\n", game_assembly.c_str(), why.c_str());
            return 2;
        }
    }
    if (!plugins_dir.empty() && !is_dir(plugins_dir)) {
        std::fprintf(stderr, "--plugins %s is not a folder\n", plugins_dir.c_str());
        return 2;
    }
    if (work_dir.empty()) work_dir = exe_dir() + "/../work";
    if (!resolve("--work", work_dir)) return 2;
    if (schema_dir.empty()) schema_dir = work_dir + "/typetrees";
    if (!resolve("--schemas", schema_dir)) return 2;
    const std::string run_dir = work_dir + "/run";
    const std::string sandbox_dir = work_dir + "/sandbox";

    if (!absolutize_env("RADICAL_INPUT_SCRIPT") || !absolutize_env("RADICAL_RENDER_PROBE_DIR") ||
        !absolutize_env("RADICAL_AUDIO", "wav:") || !absolutize_env("RADICAL_TEST_CALLS") ||
        !absolutize_env("RADICAL_TEST_CALLS_ALLOW", "@") || !absolutize_env("RADICAL_ICALL_TRACE")) {
        return 2;
    }

    make_dirs(work_dir);
    make_dirs(run_dir);
    make_dirs(sandbox_dir);
    make_dirs(sandbox_dir + "/temp");
    if (::chdir(run_dir.c_str()) != 0) {
        std::fprintf(stderr, "cannot enter %s: %s\n", run_dir.c_str(), std::strerror(errno));
        return 1;
    }
    log_open((run_dir + "/radical.log").c_str());

    const std::string appid_path = run_dir + "/steam_appid.txt";
    if (steam_appid != 0) {
        const std::string text = std::to_string(steam_appid);
        std::FILE* f = std::fopen(appid_path.c_str(), "wb");
        const bool ok = f && std::fwrite(text.data(), 1, text.size(), f) == text.size() && std::fflush(f) == 0 &&
                        std::fclose(f) == 0;
        if (!ok) {
            RERROR("host", "cannot write %s", appid_path.c_str());
            log_close();
            return 1;
        }
    } else if (::unlink(appid_path.c_str()) != 0 && errno != ENOENT) {
        RERROR("host", "cannot remove stale %s: %s", appid_path.c_str(), std::strerror(errno));
        log_close();
        return 1;
    }

    if (!cg_manifest.empty()) {
        std::string why;
        if (!render::load_cg_programs(cg_manifest, why)) {
            RERROR("host", "--cg-programs: %s", why.c_str());
            std::fprintf(stderr, "--cg-programs: %s\n", why.c_str());
            log_close();
            return 2;
        }
    }
    if (!pack_manifest.empty()) {
        render::texture_pack::OpenOptions options;
        if (preload_mib >= 0) options.preload_bytes = size_t(uint64_t(preload_mib) << 20);
        options.cache_dir = run_dir;
        if (!render::texture_pack::open(pack_manifest,
                                        pack_budget_mib < 0 ? render::texture_pack::kNoBudget
                                                            : size_t(uint64_t(pack_budget_mib) << 20),
                                        options)) {
            return 2;
        }
    }
    g_report_path = run_dir + "/icall-report.txt";

    struct sigaction sa {};
    sa.sa_handler = on_crash_signal;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGSEGV, &sa, nullptr);
    ::sigaction(SIGILL, &sa, nullptr);
    ::sigaction(SIGBUS, &sa, nullptr);
    ::sigaction(SIGFPE, &sa, nullptr);
    ::sigaction(SIGABRT, &sa, nullptr);

    std::string data_dir, exe_path;
    if (!game_dir.empty()) {
        if (DIR* d = ::opendir(game_dir.c_str())) {
            while (struct dirent* ent = ::readdir(d)) {
                std::string name = ent->d_name;
                if (name.size() > 5 && name.compare(name.size() - 5, 5, "_Data") == 0 &&
                    is_dir(game_dir + "/" + name)) {
                    data_dir = game_dir + "/" + name;
                    exe_path = game_dir + "/" + name.substr(0, name.size() - 5);
                    break;
                }
            }
            ::closedir(d);
        }
        if (data_dir.empty()) {
            RERROR("host", "no *_Data folder in %s", game_dir.c_str());
            return 1;
        }
    } else {
        data_dir = run_dir;
        exe_path = game_assembly;
    }

    const std::string game_plugins = data_dir + "/Plugins/x86_64";
    g_plugins_dir = plugins_dir.empty() ? game_plugins : plugins_dir;
    RLOG("host", "game %s", game_dir.empty() ? "(none - bench mode)" : game_dir.c_str());
    RLOG("host", "data %s", data_dir.c_str());
    RLOG("host", "work %s", work_dir.c_str());
    RLOG("host", "plugins %s", g_plugins_dir.c_str());

    profile::set_main_thread();
    if (bench) {
        RLOG("host", "bench mode (%s): skipping game data open", bench);
    } else {
        if (!assets::open(data_dir, schema_dir))
            RERROR("host", "game data not readable: the player will stop before the first scene");
        if (!render::texture_subst::open_for_data(data_dir, subst_manifest == "none" ? "none" : subst_manifest)) {
            std::fprintf(stderr, "the texture substitution pack can't be opened (radical.log has why)\n");
            log_close();
            return 2;
        }
    }
    const assets::Settings& settings = assets::settings();

    if (!export_cg_jobs_dir.empty()) {
        const int rc = export_cg_jobs(export_cg_jobs_dir);
        log_close();
        std::fflush(stdout);
        ::_exit(rc);
    }

    const std::string ga_path = game_assembly.empty() ? game_dir + "/GameAssembly.so" : game_assembly;
    g_game_assembly = ::dlopen(ga_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!g_game_assembly) {
        RERROR("host", "dlopen %s failed: %s", ga_path.c_str(), ::dlerror());
        return 1;
    }
    if (void* sym = ::dlsym(g_game_assembly, "il2cpp_init")) {
        Dl_info info{};
        if (::dladdr(sym, &info) && info.dli_fbase) {
            icalls::set_game_module(uintptr_t(info.dli_fbase), 0);
        }
    }
    RLOG("host", "loaded %s", ga_path.c_str());
    player::timing::init();
    if (!il2cpp::load(resolve_export, nullptr)) return 1;

    if (game_assembly_backend == "dn2cpp") {
        RLOG("host", "GameAssembly %s (backend dn2cpp)", ga_path.c_str());
        il2cpp::il2cpp_set_data_dir(data_dir.c_str());
        il2cpp::il2cpp_set_config_dir((data_dir + "/etc").c_str());
    } else {
        const std::string il2cpp_data = il2cpp_data_dir.empty() ? data_dir + "/il2cpp_data" : il2cpp_data_dir;
        RLOG("host", "GameAssembly %s; il2cpp_data %s", ga_path.c_str(), il2cpp_data.c_str());
        il2cpp::il2cpp_set_data_dir(il2cpp_data.c_str());
        il2cpp::il2cpp_set_config_dir((il2cpp_data + "/etc").c_str());
    }
    const char* game_argv[] = {exe_path.c_str()};
    il2cpp::il2cpp_set_commandline_arguments(1, game_argv, nullptr);
    if (il2cpp::il2cpp_set_find_plugin_callback) il2cpp::il2cpp_set_find_plugin_callback(find_plugin);

    icalls::set_phase("il2cpp_init");
    RLOG("host", "il2cpp_init");
    if (!il2cpp::il2cpp_init("IL2CPP Root Domain")) {
        RERROR("host", "il2cpp_init failed");
        return 1;
    }
    RLOG("host", "il2cpp_init done");
    il2cpp::il2cpp_set_config(exe_path.c_str());
    if (!managed::init()) return 1;
    if (!icalls::bind_all()) {
        RERROR("host", "no engine icalls found");
        return 1;
    }
    if (!dump_path.empty()) icalls::dump_names(dump_path.c_str());
    icalls::trace_init();

    player::state.data_path = data_dir;
    {
        const std::string company = safe_component(settings.company_name);
        const std::string product = safe_component(settings.product_name);
        const std::string persistent = sandbox_dir + "/" + company + "/" + product;
        const std::string prefs_dir = sandbox_dir + "/PlayerPrefs/" + company;
        make_dirs(persistent);
        make_dirs(prefs_dir);
        player::state.persistent_data_path = persistent;
        player::state.prefs_path = prefs_dir + "/" + product + ".txt";
        RLOG("host", "persistentDataPath %s; PlayerPrefs %s", player::state.persistent_data_path.c_str(),
             player::state.prefs_path.c_str());
    }
    player::state.temporary_cache_path = sandbox_dir + "/temp";
    player::state.streaming_assets_path = data_dir + "/StreamingAssets";

    if (!probe.empty()) assets::set_keep_field_results(true);
    player::set_probe_runner(&player::run_probes);
    render::set_render_probe_hooks({&render::probe_before_cameras, &render::probe_after_cameras});
    player::engine_managed_init();

    int rc = 0;
    if (bench) {
        rc = player::run_bench(bench, g_report_path);
    } else {
        player::Options options;
        options.frames = frames;
        options.ignore_quit = ignore_quit;
        options.probe = probe;
        options.game_dir = game_dir;
        options.data_dir = data_dir;
        options.work_dir = work_dir;
        options.sandbox_dir = sandbox_dir;
        options.report_path = g_report_path;
        rc = player::run(options);
    }
    icalls::trace_close();
    if (!log_close()) {
        RERROR("host", "the log file is incomplete: a write to it failed (exit 1)");
        if (rc == 0) rc = 1;
    }
    std::fflush(stdout);
    ::_exit(rc);
}
