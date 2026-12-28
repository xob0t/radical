// Shared desktop host logic for Windows (hosts/pc/main.cpp) and Linux (hosts/linux/main.cpp).
#include "common/host_common.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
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
#ifdef RADICAL_READ_ORDER_TRACE
#include "serialize/io.h"
#include "serialize/pooled_fs.h"
#include "serialize/serialized_file.h"
#endif
#include "shader_sources_digest.h"

namespace radical::host {

namespace {

#ifdef RADICAL_READ_ORDER_TRACE
thread_local std::FILE* read_order = nullptr;

void record_range(const char* kind, const std::string& path, uint64_t offset, size_t len) {
    if (!read_order) return;  // worker thread
    const auto name = serialize::base_name(path);
    std::fprintf(read_order, "%s\t%d\t%s\t%llu\t%zu\n", kind, player::state.frame_count, name.c_str(),
                 static_cast<unsigned long long>(offset), len);
}
#endif

std::string join_path(const std::string& a, const std::string& b, char sep) {
    if (a.empty()) return b;
    if (a.back() == '/' || a.back() == '\\') return a + b;
    return a + sep + b;
}

// A size in whole MiB (render/texture_budget.h): digits only, range-checked before it becomes bytes.
bool parse_mib(const std::string& v, int64_t& out) {
    uint64_t n = 0;
    std::string why;
    if (!render::texture_budget::parse_mib(v, render::texture_budget::max_mib(), n, why)) {
        std::fprintf(stderr, "%s\n", why.c_str());
        return false;
    }
    out = int64_t(n);
    return true;
}

// Non-zero unsigned 32-bit decimal integer (1..UINT32_MAX).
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

// Positive 32-bit signed decimal integer (1..INT_MAX).
bool parse_frames(const std::string& s, int& out) {
    if (s.empty()) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + uint64_t(c - '0');
        if (v > uint64_t(INT_MAX)) return false;
    }
    if (v == 0) return false;
    out = int(v);
    return true;
}

// A file-name component: Unity replaces characters Windows doesn't allow with '_'.
std::string safe_component(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (static_cast<unsigned char>(c) < 32 || std::strchr("<>:\"/\\|?*", c)) c = '_';
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out.empty() ? "_" : out;
}

// radical-manifest.txt next to a --game-assembly library, written by tools/recovered/build.py's package stage.
// IL2CPP builds record "GameAssembly.<dll|so> <sha256>" and "global-metadata.dat <sha256>" (backend defaults to "il2cpp").
// dn2cpp builds record "backend dn2cpp" and "GameAssembly.<dll|so> <sha256>" (no global-metadata.dat required).
struct GameAssemblyManifest {
    std::string backend = "il2cpp";
    std::string lib_sha256;
    std::string metadata_sha256;
};

bool read_manifest(const std::string& lib, const Platform& os, GameAssemblyManifest& out, std::string& why) {
    const size_t slash = lib.find_last_of("\\/");
    const std::string manifest = (slash == std::string::npos ? "" : lib.substr(0, slash + 1)) + "radical-manifest.txt";
    std::FILE* f = os.fopen_rb(manifest);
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
        else if (std::strcmp(name, "GameAssembly.dll") == 0 || std::strcmp(name, "GameAssembly.so") == 0)
            out.lib_sha256 = value;
        else if (std::strcmp(name, "global-metadata.dat") == 0) out.metadata_sha256 = value;
    }
    std::fclose(f);
    if (out.backend != "il2cpp" && out.backend != "dn2cpp") {
        why = "radical-manifest.txt names unknown backend '" + out.backend + "'";
        return false;
    }
    if (out.lib_sha256.empty()) {
        why = std::string("radical-manifest.txt lacks a ") + os.default_game_assembly + " hash";
        return false;
    }
    if (out.backend == "il2cpp" && out.metadata_sha256.empty()) {
        why = std::string("radical-manifest.txt lacks a ") + os.default_game_assembly + " or global-metadata.dat hash";
        return false;
    }
    return true;
}

bool check_manifest(const std::string& lib, const std::string& il2cpp_data_dir, const Platform& os,
                    std::string& backend_out, std::string& why) {
    GameAssemblyManifest m;
    if (!read_manifest(lib, os, m, why)) return false;
    if (os.sha256_file(lib) != m.lib_sha256) {
        why = std::string("the ") + os.default_game_assembly +
              "'s SHA-256 is not the manifest's: it isn't the build the manifest describes";
        return false;
    }
    if (m.backend == "dn2cpp") {
        if (!il2cpp_data_dir.empty()) {
            why = std::string("--il2cpp-data is not used with a dn2cpp ") + os.default_game_assembly;
            return false;
        }
        backend_out = m.backend;
        return true;
    }
    if (il2cpp_data_dir.empty()) {
        why = "IL2CPP --game-assembly requires --il2cpp-data";
        return false;
    }
    const std::string metadata = join_path(join_path(il2cpp_data_dir, "Metadata", os.path_sep),
                                           "global-metadata.dat", os.path_sep);
    if (!os.exists(metadata)) {
        why = std::string("no Metadata") + os.path_sep + "global-metadata.dat in --il2cpp-data " + il2cpp_data_dir;
        return false;
    }
    if (os.sha256_file(metadata) != m.metadata_sha256) {
        why = std::string("--il2cpp-data's global-metadata.dat is not the one built with this ") +
              os.default_game_assembly + " (SHA-256 differs from the manifest)";
        return false;
    }
    backend_out = m.backend;
    return true;
}

// Makes a path-valued environment variable absolute against the current (launch) directory, so it
// still names the same file after the host enters <work>/run. `prefix` is a value prefix that is
// not part of the path ("wav:" in RADICAL_AUDIO); values without it are left alone. Returns false,
// after saying why on stderr, if the path can't be resolved or the variable can't be set.
bool absolutize_env(const Platform& os, const char* name, const char* prefix = "") {
    std::string value;
    if (!os.get_env(name, value) || value.empty()) return true;
    const size_t n = std::strlen(prefix);
    if (value.compare(0, n, prefix) != 0 || value.size() == n) return true;
    std::string path, err;
    if (!os.full_path(value.substr(n), path, err)) {
        if (!err.empty()) std::fprintf(stderr, "cannot resolve %s=%s: %s\n", name, value.c_str(), err.c_str());
        else std::fprintf(stderr, "cannot resolve %s=%s\n", name, value.c_str());
        return false;
    }
    const std::string resolved = std::string(prefix) + path;
    if (resolved == value) return true;
    if (!os.set_env(name, resolved, err)) {
        std::fprintf(stderr, "cannot set %s=%s: %s\n", name, resolved.c_str(), err.c_str());
        return false;
    }
    return true;
}

void add_cg_job(std::map<uint64_t, gfx::gxm::CgCompileJob>& jobs, gfx::Stage stage, const std::string& label,
                const std::string& source, const std::vector<std::string>& defines) {
    const uint64_t key = gfx::gxm::cache_key(stage, source, defines);
    if (jobs.count(key)) return;
    gfx::gxm::CgCompileJob j;
    j.key = key;
    j.stage = stage;
    j.label = label;
    j.source = source;
    j.defines = defines;
    jobs.emplace(key, std::move(j));
}

// Exports every Vita Cg -> GXP compile job needed by the game's serialized shaders (all variants of every
// shader that matches a built-in or game Cg program, all vertex/fragment cross-variant pair alternates, plus
// GXM's internal programs) without loading GameAssembly or creating a GPU device.
int export_cg_jobs(const std::string& out_dir, const Platform& os) {
    os.make_dirs(out_dir);
    serialize::AssetDatabase& db = assets::db();
    // assets::open() opens files lazily; exporting every shader's Cg jobs needs every serialized file in the data dir.
    db.discover();

    std::map<uint64_t, gfx::gxm::CgCompileJob> jobs;

    // Always include GXM's two internal clear programs so runtime never needs SceShaccCg on device init.
    add_cg_job(jobs, gfx::Stage::Vertex, "<gxm-clear> vertex", gfx::gxm::kClearVertexCg, {});
    add_cg_job(jobs, gfx::Stage::Fragment, "<gxm-clear> fragment", gfx::gxm::kClearFragmentCg, {});

    size_t shaders_seen = 0, shaders_with_cg = 0;
    bool any_legacy_prepass = false;
    for (serialize::SerializedFile* f : db.files()) {
        for (const serialize::ObjectInfo& info : f->objects()) {
            if (f->object_class_id(info) != 48) continue;
            auto sd = render::load_shader(db, serialize::ObjectHandle{f, &info});
            if (!sd) continue;
            shaders_seen++;
            if (collect_shader_cg_jobs(*sd, jobs, any_legacy_prepass)) shaders_with_cg++;
        }
    }

    if (any_legacy_prepass) {
        // Include internal Legacy Deferred lighting resolve & shadow caster programs so Vita never needs SceShaccCg.
        for (const gfx::gxm::CgCompileJob* j :
             {&gfx::gxm::legacy_prepass_vertex_job(), &gfx::gxm::legacy_prepass_fragment_job(),
              &gfx::gxm::legacy_prepass_copy_fragment_job(), &gfx::gxm::legacy_prepass_unshadowed_fragment_job(),
              &gfx::gxm::legacy_shadow_caster_vertex_job(), &gfx::gxm::legacy_shadow_depth_fragment_job(),
              &gfx::gxm::legacy_shadow_cutout_vertex_job(), &gfx::gxm::legacy_shadow_cutout_fragment_job()}) {
            jobs.try_emplace(j->key, *j);
        }
    }

    std::vector<gfx::gxm::CgCompileJob> ordered;
    ordered.reserve(jobs.size());
    for (auto& kv : jobs) ordered.push_back(std::move(kv.second));
    const std::vector<uint8_t> bin = gfx::gxm::encode_cg_jobs(ordered);

    const std::string bin_path = join_path(out_dir, "cg-jobs.bin", os.path_sep);
    const std::string tsv_path = join_path(out_dir, "cg-jobs.tsv", os.path_sep);
    {
        std::FILE* bf = os.fopen_wb(bin_path);
        bool ok = false;
        if (bf) {
            ok = (bin.empty() || std::fwrite(bin.data(), 1, bin.size(), bf) == bin.size()) && std::fflush(bf) == 0;
            if (std::fclose(bf) != 0) ok = false;
        }
        if (!ok) {
            RERROR("host", "--export-cg-jobs: failed to write %s", bin_path.c_str());
            return 1;
        }
    }
    {
        std::FILE* tf = os.fopen_wb(tsv_path);
        bool ok = false;
        if (tf) {
            ok = std::fprintf(tf, "key\tstage\tlabel\tdefines\n") >= 0;
            for (const gfx::gxm::CgCompileJob& j : ordered) {
                if (!ok) break;
                std::string defs;
                for (size_t i = 0; i < j.defines.size(); i++) defs += (i ? " " : "") + j.defines[i];
                ok = std::fprintf(tf, "%016llx\t%s\t%s\t%s\n", (unsigned long long)j.key,
                                  j.stage == gfx::Stage::Vertex ? "vs" : "fs", j.label.c_str(), defs.c_str()) >= 0;
            }
            if (ok && (std::ferror(tf) || std::fflush(tf) != 0)) ok = false;
            if (std::fclose(tf) != 0) ok = false;
        }
        if (!ok) {
            RERROR("host", "--export-cg-jobs: failed to write %s", tsv_path.c_str());
            return 1;
        }
    }
    RLOG("host", "--export-cg-jobs: %zu unique GXP compile jobs from %zu shaders (%zu with Cg programs) -> %s (%zu bytes)",
         ordered.size(), shaders_seen, shaders_with_cg, bin_path.c_str(), bin.size());
    std::fprintf(stdout, "cg-jobs: %zu unique jobs from %zu shaders (%zu with Cg programs) -> %s\n", ordered.size(),
                 shaders_seen, shaders_with_cg, bin_path.c_str());
    return 0;
}

void usage(const Platform& os) {
    std::fprintf(stderr,
                 "usage: radical --game <game dir> [--frames N] [--dump-icalls <file>] [--work <dir>] [--ignore-quit]\n"
                 "               [--schemas <dir>] [--probe all|scene,find,resources,audio,settings,prefs,fields,input,testcalls]\n"
                 "               [--game-assembly <%s> [--il2cpp-data <dir>]] [--plugins <dir>]\n"
                 "               [--steam-appid <id>] [--texture-pack <manifest> [--texture-budget <MiB>]]\n"
                 "               [--cg-programs <manifest>] [--texture-subst <manifest>|none]\n"
                 "               [--export-cg-jobs <dir>] [--shader-sources-digest]\n"
                 "  --frames N         stop after N frames (positive integer; omit to run until the game quits or the window is closed)\n"
                 "  --steam-appid <id>  optional: write steam_appid.txt (1..4294967295) in <work>/run for un-stubbed\n"
                 "                      Steam binaries; when omitted, any existing steam_appid.txt is removed\n"
                 "exit codes: 0 normal end; 1 runtime error (no game data or scene, a failed probe, suspended with\n"
                 "            nothing able to give focus back); 2 bad arguments or input script; 3 native crash\n",
                 os.default_game_assembly);
}

struct CliOptions {
    std::string game_dir, dump_path, work_dir, schema_dir, probe, game_assembly, il2cpp_data_dir, plugins_dir,
        pack_manifest, cg_manifest, subst_manifest, export_cg_jobs_dir;
    uint32_t steam_appid = 0;
    int64_t pack_budget_mib = -1;  // -1: none given (no cap)
    int frames = 0;                // no limit
    bool ignore_quit = false;
    bool print_shader_digest = false;
};

int parse_cli(const std::vector<std::string>& args, const Platform& os, CliOptions& opt) {
    const size_t argc = args.size();
    for (size_t i = 0; i < argc; i++) {
        const std::string& a = args[i];
        if (a == "--game" && i + 1 < argc) opt.game_dir = args[++i];
        else if (a == "--frames" && i + 1 < argc) {
            if (!parse_frames(args[++i], opt.frames)) {
                std::fprintf(stderr, "--frames takes a positive integer (1..%d)\n", INT_MAX);
                return 2;
            }
        }
        else if (a == "--dump-icalls" && i + 1 < argc) opt.dump_path = args[++i];
        else if (a == "--work" && i + 1 < argc) opt.work_dir = args[++i];
        else if (a == "--ignore-quit") opt.ignore_quit = true;
        else if (a == "--schemas" && i + 1 < argc) opt.schema_dir = args[++i];
        else if (a == "--probe" && i + 1 < argc) opt.probe = args[++i];
        else if (a == "--game-assembly" && i + 1 < argc) opt.game_assembly = args[++i];
        else if (a == "--il2cpp-data" && i + 1 < argc) opt.il2cpp_data_dir = args[++i];
        else if (a == "--plugins" && i + 1 < argc) opt.plugins_dir = args[++i];
        else if (a == "--steam-appid" && i + 1 < argc) {
            if (!parse_steam_appid(args[++i], opt.steam_appid)) {
                std::fprintf(stderr, "--steam-appid takes a non-zero unsigned 32-bit integer (1..4294967295)\n");
                return 2;
            }
        }
        else if (a == "--texture-pack" && i + 1 < argc) opt.pack_manifest = args[++i];
        else if (a == "--cg-programs" && i + 1 < argc) opt.cg_manifest = args[++i];
        else if (a == "--texture-subst" && i + 1 < argc) opt.subst_manifest = args[++i];
        else if (a == "--export-cg-jobs" && i + 1 < argc) opt.export_cg_jobs_dir = args[++i];
        else if (a == "--shader-sources-digest") {
            opt.print_shader_digest = true;
            return 0;
        }
        else if (a == "--texture-budget" && i + 1 < argc) {
            if (!parse_mib(args[++i], opt.pack_budget_mib)) {
                std::fprintf(stderr, "--texture-budget takes a size in MiB\n");
                return 2;
            }
        }
        else if (a == "--") break;  // the rest is ignored (e.g. Steam's %command%)
        else {
            usage(os);
            return 2;
        }
    }
    return -1;  // continue normal execution
}

}  // namespace

bool collect_shader_cg_jobs(const render::ShaderData& sd, std::map<uint64_t, gfx::gxm::CgCompileJob>& jobs,
                            bool& any_legacy_prepass) {
    bool had_cg = false;
    for (const render::SubShader& sub : sd.subshaders) {
        for (size_t pi = 0; pi < sub.passes.size(); pi++) {
            const render::ShaderPass& pass = sub.passes[pi];
            // Only materialize variants for passes with a built-in or game Cg program;
            // unported shaders have no Vita Cg jobs to export, and passes whose programs
            // restrict allowed_keywords skip disallowed variants without decompressing them.
            auto has_pass_cg = [&](const std::vector<render::CgProgram>& list) {
                for (const render::CgProgram& p : list)
                    if (p.pass == int(pi) && p.shader == sd.name) return true;
                return false;
            };
            if (!has_pass_cg(render::game_cg_programs()) && !has_pass_cg(render::builtin_cg_programs())) continue;
            if (!any_legacy_prepass && pass.type == 0) {
                for (const auto& [tk, tv] : pass.tags) {
                    if (strcasecmp(tk.c_str(), "LIGHTMODE") == 0 &&
                        (strcasecmp(tv.c_str(), "PrePassBase") == 0 || strcasecmp(tv.c_str(), "PrePassFinal") == 0)) {
                        any_legacy_prepass = true;
                        break;
                    }
                }
            }
            auto variant_kws = [](const render::ProgramVariant& v) -> const std::vector<std::string>& {
                static const std::vector<std::string> empty;
                if (v.materialized) return v.key.keywords;
                return v.deferred ? v.deferred->keyword_names : empty;
            };
            auto variant_allowed = [&](const std::vector<std::string>& kws) {
                auto check = [&](const std::vector<render::CgProgram>& list) {
                    for (const render::CgProgram& p : list) {
                        if (p.pass != int(pi) || p.shader != sd.name) continue;
                        if (p.allowed_keywords.empty()) return true;
                        bool ok = true;
                        for (const std::string& k : kws)
                            if (std::find(p.allowed_keywords.begin(), p.allowed_keywords.end(), k) ==
                                p.allowed_keywords.end()) {
                                ok = false;
                                break;
                            }
                        if (ok) return true;
                    }
                    return false;
                };
                return check(render::game_cg_programs()) || check(render::builtin_cg_programs());
            };
            auto emit_variant = [&](const render::ProgramVariant& v, const render::CgProgram* cg,
                                    const std::vector<std::string>& extra = {}) {
                if (!cg) return;
                had_cg = true;
                if (cg->sprite_spot_scissor && !cg->game && cg->pass == 0) {
                    const auto& grid = gfx::gxm::sprite_grid_job();
                    jobs.try_emplace(grid.key, grid);
                    const auto& grid_base = gfx::gxm::sprite_grid_base_job();
                    jobs.try_emplace(grid_base.key, grid_base);
                    const auto& replay = gfx::gxm::sprite_alpha_job();
                    jobs.try_emplace(replay.key, replay);
                    if (v.key.stage == gfx::Stage::Vertex && extra.empty()) {
                        const std::vector<std::string> gdefs =
                            render::cg_defines(*cg, v.key, v.layout, {"RADICAL_SPRITE_GRID"});
                        std::string glabel = sd.name + " pass " + std::to_string(pi) + " vs [";
                        for (const std::string& kw : v.key.keywords) glabel += kw + " ";
                        glabel += "RADICAL_SPRITE_GRID]";
                        add_cg_job(jobs, gfx::Stage::Vertex, glabel, cg->vertex, gdefs);
                    }
                }
                const bool vert = v.key.stage == gfx::Stage::Vertex;
                const std::vector<std::string> defs = render::cg_defines(*cg, v.key, v.layout, extra);
                std::string label = sd.name + " pass " + std::to_string(pi) + (vert ? " vs" : " fs");
                const bool auto_straight = !vert && cg->match_pass_alpha_mode && v.key.pass_straight_alpha;
                if (!v.key.keywords.empty() || !extra.empty() || auto_straight) {
                    label += " [";
                    bool first = true;
                    for (const std::string& kw : v.key.keywords) {
                        label += (first ? "" : " ") + kw;
                        first = false;
                    }
                    for (const std::string& kw : extra) {
                        label += (first ? "" : " ") + kw;
                        first = false;
                    }
                    if (auto_straight) label += (first ? "" : " ") + std::string("RADICAL_UI_STRAIGHT");
                    label += "]";
                }
                add_cg_job(jobs, v.key.stage, label, vert ? cg->vertex : cg->fragment, defs);
                if (vert && cg->vertex.find("RADICAL_RIGID_VS") != std::string::npos &&
                    std::find(extra.begin(), extra.end(), "RADICAL_RIGID_VS") == extra.end()) {
                    std::vector<std::string> rextra = extra;
                    rextra.emplace_back("RADICAL_RIGID_VS");
                    const std::vector<std::string> rdefs = render::cg_defines(*cg, v.key, v.layout, rextra);
                    add_cg_job(jobs, gfx::Stage::Vertex, label + " [RADICAL_RIGID_VS]", cg->vertex, rdefs);
                }
            };
            auto maybe_emit_spot_cookie = [&](const render::ProgramVariant& ps, const render::CgProgram* cg) {
                if (!cg || !cg->has_spot_cookie_variant) return;
                if (std::find(ps.key.keywords.begin(), ps.key.keywords.end(), "SPOT") != ps.key.keywords.end()) {
                    emit_variant(ps, cg, {"RADICAL_SPOT_COOKIE"});
                }
            };
            // Expand compact/raw lazy subprogram tables (Unity 2019.3/2020.x and Vita lazy loads)
            // before enumerating pass variants.
            render::expand_lazy_variants(sd, pass.vs);
            render::expand_lazy_variants(sd, pass.ps);
            std::vector<const render::ProgramVariant*> active_vs, active_ps;
            for (const render::ProgramVariant& vs : pass.vs.variants) {
                if (!variant_allowed(variant_kws(vs))) continue;
                render::ensure_variant_ready(vs);
                active_vs.push_back(&vs);
                emit_variant(vs, vs.cg);
            }
            for (const render::ProgramVariant& ps : pass.ps.variants) {
                if (!variant_allowed(variant_kws(ps))) continue;
                render::ensure_variant_ready(ps);
                active_ps.push_back(&ps);
                emit_variant(ps, ps.cg);
                maybe_emit_spot_cookie(ps, ps.cg);
            }
            for (const render::ProgramVariant* vs : active_vs) {
                for (const render::ProgramVariant* ps : active_ps) {
                    const render::CgProgram* pair_cg = render::pick_cg_pair_program(
                        vs->cg, ps->cg, vs->key.shader, vs->key.pass, vs->key.keywords, ps->key.keywords);
                    if (!pair_cg) continue;
                    std::vector<std::string> vs_extra;
                    if (pair_cg->cross_stage_light_defines) {
                        vs_extra = render::forward_add_vs_extra_defines(vs->key, vs->layout, ps->key, ps->layout);
                    }
                    if (pair_cg != vs->cg || !vs_extra.empty()) emit_variant(*vs, pair_cg, vs_extra);
                    if (pair_cg != ps->cg) {
                        emit_variant(*ps, pair_cg);
                        maybe_emit_spot_cookie(*ps, pair_cg);
                    }
                }
            }
        }
    }
    return had_cg;
}

std::string sha256_file_software(const std::string& path, const Platform& os) {
    std::FILE* f = os.fopen_rb(path);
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

int run(const std::vector<std::string>& args, const Platform& os) {
    CliOptions opt;
    const int cli_rc = parse_cli(args, os, opt);
    if (opt.print_shader_digest) {
        std::printf("%s\n", RADICAL_SHADER_SOURCES_DIGEST);
        return 0;
    }
    if (cli_rc >= 0) return cli_rc;

    const char* bench = player::bench_entry();
    if (opt.game_dir.empty() && !(bench && !opt.game_assembly.empty())) {
        usage(os);
        return 2;
    }

    // Every path is resolved against the launch directory before the chdir below. One that can't be
    // resolved stops the run here (exit 2) rather than meaning something else after the chdir.
    auto resolve = [&](const char* what, std::string& p) {
        std::string err;
        if (os.full_path(p, p, err)) return true;
        if (!err.empty()) std::fprintf(stderr, "cannot resolve %s %s: %s\n", what, p.c_str(), err.c_str());
        else std::fprintf(stderr, "cannot resolve %s %s\n", what, p.c_str());
        return false;
    };
    auto get_env_nonempty = [&](const char* name, std::string& out) {
        return os.get_env(name, out) && !out.empty();
    };

    if (!opt.game_dir.empty() && !resolve("--game", opt.game_dir)) return 2;
    if (!opt.dump_path.empty() && !resolve("--dump-icalls", opt.dump_path)) return 2;
    if (!opt.game_assembly.empty() && !resolve("--game-assembly", opt.game_assembly)) return 2;
    if (!opt.il2cpp_data_dir.empty() && !resolve("--il2cpp-data", opt.il2cpp_data_dir)) return 2;
    if (!opt.plugins_dir.empty() && !resolve("--plugins", opt.plugins_dir)) return 2;
    if (opt.pack_manifest.empty()) {
        std::string e;
        if (os.get_env("RADICAL_TEXTURE_PACK", e)) opt.pack_manifest = std::move(e);
    }
    if (opt.pack_budget_mib < 0) {
        std::string e;
        if (get_env_nonempty("RADICAL_TEXTURE_BUDGET", e)) {
            if (!parse_mib(e, opt.pack_budget_mib)) {
                std::fprintf(stderr, "RADICAL_TEXTURE_BUDGET takes a size in MiB\n");
                return 2;
            }
        }
    }
    if (!opt.export_cg_jobs_dir.empty() && !resolve("--export-cg-jobs", opt.export_cg_jobs_dir)) return 2;
    if (!opt.pack_manifest.empty() && !resolve("--texture-pack", opt.pack_manifest)) return 2;
    if (!opt.pack_manifest.empty() && !os.exists(opt.pack_manifest)) {
        std::fprintf(stderr, "no texture pack manifest %s\n", opt.pack_manifest.c_str());
        return 2;
    }
    if (opt.cg_manifest.empty()) {
        std::string e;
        if (os.get_env("RADICAL_CG_PROGRAMS", e)) opt.cg_manifest = std::move(e);
    }
    if (opt.subst_manifest.empty()) {
        std::string e;
        if (os.get_env("RADICAL_TEXTURE_SUBST", e)) opt.subst_manifest = std::move(e);
    }
    if (!opt.subst_manifest.empty() && opt.subst_manifest != "none") {
        if (!resolve("--texture-subst", opt.subst_manifest)) return 2;
        if (!os.exists(opt.subst_manifest)) {
            std::fprintf(stderr, "no texture substitution manifest %s\n", opt.subst_manifest.c_str());
            return 2;
        }
    }
    if (!opt.cg_manifest.empty() && !resolve("--cg-programs", opt.cg_manifest)) return 2;
    int64_t preload_mib = -1;
    {
        std::string e;
        if (get_env_nonempty("RADICAL_TEXTURE_PRELOAD", e)) {
            if (!parse_mib(e, preload_mib)) {
                std::fprintf(stderr, "RADICAL_TEXTURE_PRELOAD takes a size in MiB\n");
                return 2;
            }
        }
    }
    if (opt.pack_budget_mib >= 0 && opt.pack_manifest.empty()) {
        std::fprintf(stderr, "--texture-budget needs --texture-pack\n");
        return 2;
    }

    // Code built from other IL needs its manifest checked; IL2CPP builds require --il2cpp-data, while
    // dn2cpp builds carry all metadata inside the library and take no --il2cpp-data.
    std::string game_assembly_backend = "il2cpp";
    if (opt.game_assembly.empty() && !opt.il2cpp_data_dir.empty()) {
        std::fprintf(stderr, "--il2cpp-data requires --game-assembly\n");
        return 2;
    }
    if (!opt.game_assembly.empty()) {
        std::string why;
        if (!check_manifest(opt.game_assembly, opt.il2cpp_data_dir, os, game_assembly_backend, why)) {
            std::fprintf(stderr, "--game-assembly %s: %s\n", opt.game_assembly.c_str(), why.c_str());
            return 2;
        }
    }
    if (!opt.plugins_dir.empty() && !os.is_dir(opt.plugins_dir)) {
        std::fprintf(stderr, "--plugins %s is not a folder\n", opt.plugins_dir.c_str());
        return 2;
    }
    if (opt.work_dir.empty()) {
        opt.work_dir = join_path(join_path(os.exe_dir(), "..", os.path_sep), "work", os.path_sep);
    }
    if (!resolve("--work", opt.work_dir)) return 2;
    if (opt.schema_dir.empty()) opt.schema_dir = join_path(opt.work_dir, "typetrees", os.path_sep);
    if (!resolve("--schemas", opt.schema_dir)) return 2;
    const std::string run_dir = join_path(opt.work_dir, "run", os.path_sep);
    const std::string sandbox_dir = join_path(opt.work_dir, "sandbox", os.path_sep);
    if (!absolutize_env(os, "RADICAL_INPUT_SCRIPT") || !absolutize_env(os, "RADICAL_RENDER_PROBE_DIR") ||
        !absolutize_env(os, "RADICAL_AUDIO", "wav:") || !absolutize_env(os, "RADICAL_TEST_CALLS") ||
        !absolutize_env(os, "RADICAL_TEST_CALLS_ALLOW", "@") || !absolutize_env(os, "RADICAL_ICALL_TRACE")) {
        return 2;
    }

    os.make_dirs(opt.work_dir);
    os.make_dirs(run_dir);
    os.make_dirs(sandbox_dir);
    os.make_dirs(join_path(sandbox_dir, "temp", os.path_sep));
    {
        std::string err;
        if (!os.chdir_to(run_dir, err)) {
            if (!err.empty()) std::fprintf(stderr, "cannot enter %s: %s\n", run_dir.c_str(), err.c_str());
            else std::fprintf(stderr, "cannot enter %s\n", run_dir.c_str());
            return 1;
        }
    }
    log_open(join_path(run_dir, "radical.log", os.path_sep).c_str());

    // Optional: when running an un-stubbed Steam binary, --steam-appid writes steam_appid.txt in the
    // working directory so steam_api finds it without relaunching through Steam. When omitted,
    // remove any stale steam_appid.txt so an ID from an earlier run does not stay in effect.
    const std::string appid_path = join_path(run_dir, "steam_appid.txt", os.path_sep);
    if (opt.steam_appid != 0) {
        const std::string text = std::to_string(opt.steam_appid);
        std::FILE* f = os.fopen_wb(appid_path);
        bool ok = false;
        int err = errno;
        if (f) {
            ok = std::fwrite(text.data(), 1, text.size(), f) == text.size() && std::fflush(f) == 0;
            if (!ok) err = errno;
            if (std::fclose(f) != 0 && ok) {
                ok = false;
                err = errno;
            }
        }
        if (!ok) {
            RERROR("host", "cannot write %s: %s", appid_path.c_str(), std::strerror(err));
            std::fprintf(stderr, "cannot write %s: %s\n", appid_path.c_str(), std::strerror(err));
            log_close();
            return 1;
        }
    } else {
        std::string err;
        if (!os.remove_file_if_exists(appid_path, err)) {
            RERROR("host", "cannot remove stale %s: %s", appid_path.c_str(), err.c_str());
            std::fprintf(stderr, "cannot remove stale %s: %s\n", appid_path.c_str(), err.c_str());
            log_close();
            return 1;
        }
    }

    if (!opt.cg_manifest.empty()) {
        // Before anything loads a shader: a pass's Cg digest is made when its shader loads.
        std::string why;
        if (!render::load_cg_programs(opt.cg_manifest, why)) {
            RERROR("host", "--cg-programs: %s", why.c_str());
            std::fprintf(stderr, "--cg-programs: %s\n", why.c_str());
            log_close();
            return 2;
        }
    }
    if (!opt.pack_manifest.empty()) {
        render::texture_pack::OpenOptions options;
        if (preload_mib >= 0) options.preload_bytes = size_t(uint64_t(preload_mib) << 20);
        options.cache_dir = run_dir;
        if (!render::texture_pack::open(opt.pack_manifest,
                                        opt.pack_budget_mib < 0 ? render::texture_pack::kNoBudget
                                                                : size_t(uint64_t(opt.pack_budget_mib) << 20),
                                        options)) {
            log_close();
            return 2;
        }
    }

    const std::string report_path = join_path(run_dir, "icall-report.txt", os.path_sep);
    os.install_crash_handlers();

    std::string data_dir, exe_path;
    if (!opt.game_dir.empty()) {
        if (!os.find_data_dir(opt.game_dir, data_dir, exe_path) || data_dir.empty()) {
            RERROR("host", "no *_Data folder in %s", opt.game_dir.c_str());
            log_close();
            return 1;
        }
    } else {
        data_dir = run_dir;
        exe_path = opt.game_assembly;
    }

    const std::string game_plugins = join_path(join_path(data_dir, "Plugins", os.path_sep), "x86_64", os.path_sep);
    const std::string resolved_plugins_dir = opt.plugins_dir.empty() ? game_plugins : opt.plugins_dir;
    os.set_plugins_dir(resolved_plugins_dir);
    if (!opt.plugins_dir.empty() && !opt.game_dir.empty()) {
        std::vector<std::string> missing;
        for (const std::string& plugin : os.list_plugins(game_plugins)) {
            if (!os.exists(join_path(resolved_plugins_dir, plugin, os.path_sep))) missing.push_back(plugin);
        }
        if (!missing.empty()) {
            std::string list;
            for (const std::string& m : missing) list += " " + m;
            RERROR("host", "--plugins %s lacks the game's plugins:%s", resolved_plugins_dir.c_str(), list.c_str());
            std::fprintf(stderr, "--plugins %s lacks the game's plugins:%s\n", resolved_plugins_dir.c_str(), list.c_str());
            log_close();
            return 2;
        }
    }

    RLOG("host", "game %s", opt.game_dir.empty() ? "(none - bench mode)" : opt.game_dir.c_str());
    RLOG("host", "data %s", data_dir.c_str());
    RLOG("host", "work %s", opt.work_dir.c_str());
    RLOG("host", "plugins %s", resolved_plugins_dir.c_str());

    profile::set_main_thread();
#ifdef RADICAL_READ_ORDER_TRACE
    bool installed_io_observer = false;
    if (std::string path; get_env_nonempty("RADICAL_READ_ORDER_TRACE", path)) {
        read_order = os.fopen_wb(path);
        if (!read_order) {
            const int err = errno;
            RERROR("host", "cannot write RADICAL_READ_ORDER_TRACE=%s: %s", path.c_str(), std::strerror(err));
            std::fprintf(stderr, "cannot write RADICAL_READ_ORDER_TRACE=%s: %s\n", path.c_str(), std::strerror(err));
            log_close();
            return 2;
        }
        std::fputs("# kind\tframe\tfile\toffset\tlength\n", read_order);
        serialize::read_order_observer = [](const std::string& name, uint64_t offset, size_t len) {
            record_range("range", name, offset, len);
        };
        // The first-use trace owns the single below-cache observer when enabled.
        if (std::string first; !get_env_nonempty("RADICAL_FIRST_USE_TRACE", first)) {
            serialize::set_read_observer([](const std::string& name, uint64_t offset, size_t len, uint64_t) {
                record_range("io", name, offset, len);
            });
            installed_io_observer = true;
        }
    }
#endif
    const std::string unity_data_dir = os.to_unity_path(data_dir);
    const std::string unity_schema_dir = os.to_unity_path(opt.schema_dir);
    if (bench) {
        RLOG("host", "bench mode (%s): skipping game data open", bench);
    } else {
        if (!assets::open(unity_data_dir, unity_schema_dir))
            RERROR("host", "game data not readable: the player will stop before the first scene");
        // Before any texture loads: a listed texture is read from the pack, never from its own data.
        if (!render::texture_subst::open_for_data(unity_data_dir,
                                                  opt.subst_manifest == "none" ? "none" : opt.subst_manifest)) {
            std::fprintf(stderr, "the texture substitution pack can't be opened (radical.log has why)\n");
            log_close();
            return 2;
        }
    }
    const assets::Settings& settings = assets::settings();

    if (!opt.export_cg_jobs_dir.empty()) {
        const int rc = export_cg_jobs(opt.export_cg_jobs_dir, os);
        log_close();
        os.fast_exit(rc);
    }

    const std::string ga_path =
        opt.game_assembly.empty() ? join_path(opt.game_dir, os.default_game_assembly, os.path_sep) : opt.game_assembly;
    if (!os.load_game_assembly(ga_path)) {
        log_close();
        os.fast_exit(1);
    }

    if (game_assembly_backend == "dn2cpp") {
        RLOG("host", "GameAssembly %s (backend dn2cpp)", ga_path.c_str());
        il2cpp::il2cpp_set_data_dir(data_dir.c_str());
        il2cpp::il2cpp_set_config_dir(join_path(data_dir, "etc", os.path_sep).c_str());
    } else {
        const std::string il2cpp_data =
            opt.il2cpp_data_dir.empty() ? join_path(data_dir, "il2cpp_data", os.path_sep) : opt.il2cpp_data_dir;
        RLOG("host", "GameAssembly %s; il2cpp_data %s", ga_path.c_str(), il2cpp_data.c_str());
        il2cpp::il2cpp_set_data_dir(il2cpp_data.c_str());
        il2cpp::il2cpp_set_config_dir(join_path(il2cpp_data, "etc", os.path_sep).c_str());
    }
    const char* game_argv[] = {exe_path.c_str()};
    il2cpp::il2cpp_set_commandline_arguments(1, game_argv, nullptr);
    if (il2cpp::il2cpp_set_find_plugin_callback && os.find_plugin_callback) {
        il2cpp::il2cpp_set_find_plugin_callback(os.find_plugin_callback);
    }

    icalls::set_phase("il2cpp_init");
    RLOG("host", "il2cpp_init");
    if (!il2cpp::il2cpp_init("IL2CPP Root Domain")) {
        RERROR("host", "il2cpp_init failed");
        log_close();
        os.fast_exit(1);
    }
    RLOG("host", "il2cpp_init done");
    // Needs the domain, so after init: the AppDomain base becomes the game folder instead of ours.
    il2cpp::il2cpp_set_config(exe_path.c_str());
    if (!managed::init()) {
        log_close();
        os.fast_exit(1);
    }
    if (!icalls::bind_all()) {
        RERROR("host", "no engine icalls found");
        log_close();
        os.fast_exit(1);
    }
    if (!opt.dump_path.empty()) icalls::dump_names(opt.dump_path.c_str());
    icalls::trace_init();

    player::state.data_path = unity_data_dir;
    {
        // Unity: <LocalLow>/<company>/<product>; ours: the same under the sandbox.
        const std::string company = safe_component(settings.company_name);
        const std::string product = safe_component(settings.product_name);
        const std::string persistent = join_path(join_path(sandbox_dir, company, os.path_sep), product, os.path_sep);
        const std::string prefs_dir =
            join_path(join_path(sandbox_dir, "PlayerPrefs", os.path_sep), company, os.path_sep);
        os.make_dirs(persistent);
        os.make_dirs(prefs_dir);
        player::state.persistent_data_path = os.to_unity_path(persistent);
        player::state.prefs_path = os.to_unity_path(join_path(prefs_dir, product + ".txt", os.path_sep));
        RLOG("host", "persistentDataPath %s; PlayerPrefs %s", player::state.persistent_data_path.c_str(),
             player::state.prefs_path.c_str());
    }
    player::state.temporary_cache_path = os.to_unity_path(join_path(sandbox_dir, "temp", os.path_sep));
    player::state.streaming_assets_path = unity_data_dir + "/StreamingAssets";

    if (!opt.probe.empty()) assets::set_keep_field_results(true);
    player::set_probe_runner(&player::run_probes);
    render::set_render_probe_hooks({&render::probe_before_cameras, &render::probe_after_cameras});
    player::engine_managed_init();

    int rc = 0;
    if (bench) {
        rc = player::run_bench(bench, report_path);
    } else {
        player::Options options;
        options.frames = opt.frames;
        options.ignore_quit = opt.ignore_quit;
        options.probe = opt.probe;
        options.game_dir = opt.game_dir;
        options.data_dir = data_dir;
        options.work_dir = opt.work_dir;
        options.sandbox_dir = sandbox_dir;
        options.report_path = report_path;
        rc = player::run(options);
    }
    icalls::trace_close();
#ifdef RADICAL_READ_ORDER_TRACE
    if (read_order) {
        serialize::read_order_observer = nullptr;
        if (installed_io_observer) serialize::set_read_observer(nullptr);
        const bool failed = std::ferror(read_order) != 0;
        if (std::fclose(read_order) != 0 || failed) {
            RERROR("host", "incomplete read-order trace");
            rc = 1;
        }
        read_order = nullptr;
    }
#endif
    if (!log_close()) {
        RERROR("host", "the log file is incomplete: a write to it failed (exit 1)");
        if (rc == 0) rc = 1;
    }
    os.fast_exit(rc);
}

}  // namespace radical::host
