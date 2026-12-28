#include "render/program_source.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <set>
#include <unordered_map>

#include "core/log.h"
#include "core/sha256.h"
#include "serialize/io.h"

#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif

namespace radical::render {

const char* const kCgCompileOptions = "entry=main fx=1 O3 fastmath=0 fastprecision=0 fastint=0 W1 locale=en";

namespace {

std::vector<CgProgram>& game_programs() {
    static std::vector<CgProgram> programs;
    return programs;
}

// The best of `list` for a variant: every keyword of the program in the variant's (and every variant keyword in
// `allowed_keywords` when non-empty), the most keywords, the first listed.
const CgProgram* best_of(const std::vector<CgProgram>& list, const std::string& shader, int pass,
                         const std::vector<std::string>& keywords) {
    const CgProgram* best = nullptr;
    for (const CgProgram& p : list) {
        if (p.pass != pass || p.shader != shader) continue;
        bool all = true;
        for (const std::string& k : p.keywords)
            if (std::find(keywords.begin(), keywords.end(), k) == keywords.end()) {
                all = false;
                break;
            }
        if (all && !p.allowed_keywords.empty()) {
            for (const std::string& k : keywords)
                if (std::find(p.allowed_keywords.begin(), p.allowed_keywords.end(), k) == p.allowed_keywords.end()) {
                    all = false;
                    break;
                }
        }
        if (all && (!best || p.keywords.size() > best->keywords.size())) best = &p;
    }
    return best;
}

// --- the manifest (docs/vita-shaders.md, "The manifest") ---------------------------------------------------------

constexpr size_t kMaxManifest = 1 << 20;   // bytes
constexpr size_t kMaxSource = 256 << 10;   // bytes of one Cg file
constexpr size_t kMaxPrograms = 4096;
const char* const kManifestHeader = "radical-cg-programs 1";

bool word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// A file the manifest names: a relative path of '/'-separated parts, each letters, digits, '_', '-' and '.', and
// neither "." nor "..".
bool plain_name(const std::string& n) {
    if (n.empty() || n.size() > 200) return false;
    size_t start = 0;
    while (true) {
        size_t end = n.find('/', start);
        std::string part = n.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (part.empty() || part == "." || part == "..") return false;
        for (char c : part)
            if (!word_char(c) && c != '-' && c != '.') return false;
        if (end == std::string::npos) return true;
        start = end + 1;
    }
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        size_t end = s.find(sep, start);
        out.push_back(s.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos) return out;
        start = end + 1;
    }
}

// CRLF to LF, so a checkout that converts line ends gives the same source (and digest) as one that doesn't.
std::string normalized(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++)
        if (!(s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n')) out += s[i];
    return out;
}

bool read_file(const std::string& path, size_t limit, std::string& out) {
    auto f = serialize::default_file_system().open(path);
    if (!f || f->size() > limit) return false;
    out.assign(size_t(f->size()), '\0');
    return out.empty() || f->read(0, &out[0], out.size());
}

struct Folder {
    std::string dir;  // with its trailing '/', or empty
    size_t files_read = 0;
    size_t bytes_read = 0;
};

bool read_in_folder(void* ctx, const std::string& name, std::string& out) {
    Folder* folder = static_cast<Folder*>(ctx);
    if (!read_file(folder->dir + name, kMaxSource, out)) return false;
    folder->files_read++;
    folder->bytes_read += out.size();
    return true;
}

}  // namespace

const CgProgram* find_cg_program(const std::string& shader, int pass, const std::vector<std::string>& keywords) {
    if (const CgProgram* p = best_of(game_programs(), shader, pass, keywords)) return p;
    return best_of(builtin_cg_programs(), shader, pass, keywords);
}

const CgProgram* find_cg_pair_program(const std::string& shader, int pass, const std::vector<std::string>& vertex_keywords,
                                      const std::vector<std::string>& fragment_keywords) {
    std::vector<std::string> keywords = vertex_keywords;
    for (const std::string& k : fragment_keywords)
        if (std::find(keywords.begin(), keywords.end(), k) == keywords.end()) keywords.push_back(k);
    return find_cg_program(shader, pass, keywords);
}

const CgProgram* pick_cg_pair_program(const CgProgram* vertex_own, const CgProgram* fragment_own,
                                      const std::string& shader, int pass, const std::vector<std::string>& vertex_keywords,
                                      const std::vector<std::string>& fragment_keywords) {
    if (vertex_own == fragment_own && vertex_keywords == fragment_keywords) return vertex_own;
    return find_cg_pair_program(shader, pass, vertex_keywords, fragment_keywords);
}

const std::vector<CgProgram>& game_cg_programs() { return game_programs(); }

bool has_cg_program_for_shader(const std::string& shader) {
    for (const CgProgram& p : game_programs())
        if (p.shader == shader) return true;
    for (const CgProgram& p : builtin_cg_programs())
        if (p.shader == shader) return true;
    return false;
}

void collect_cg_programs_for_shader(const std::string& shader, std::vector<const CgProgram*>& out) {
    for (const CgProgram& p : game_programs())
        if (p.shader == shader) out.push_back(&p);
    for (const CgProgram& p : builtin_cg_programs())
        if (p.shader == shader) out.push_back(&p);
}

void clear_game_cg_programs() { game_programs().clear(); }

bool parse_cg_blend(const std::string& field, CgProgram& out, std::string& error) {
    static const char* const factors[] = {"Zero",     "One",      "DstColor",         "SrcColor",
                                          "OneMinusDstColor", "SrcAlpha", "OneMinusSrcColor", "DstAlpha",
                                          "OneMinusDstAlpha", "SrcAlphaSaturate", "OneMinusSrcAlpha"};
    static const char* const ops[] = {"Add", "Subtract", "ReverseSubtract", "Min", "Max"};
    auto index = [](const char* const* names, size_t n, const std::string& v) -> int {
        for (size_t i = 0; i < n; i++)
            if (v == names[i]) return int(i);
        return -1;
    };
    auto pair = [&](const std::string& v, uint8_t& src, uint8_t& dst) {
        const size_t colon = v.find(':');
        if (colon == std::string::npos) return false;
        const int s = index(factors, std::size(factors), v.substr(0, colon));
        const int d = index(factors, std::size(factors), v.substr(colon + 1));
        if (s < 0 || d < 0) return false;
        src = uint8_t(s);
        dst = uint8_t(d);
        return true;
    };
    gfx::BlendState b;
    bool seen[4] = {};
    for (const std::string& item : split(field, ' ')) {
        const size_t eq = item.find('=');
        const std::string k = eq == std::string::npos ? item : item.substr(0, eq);
        const std::string v = eq == std::string::npos ? std::string() : item.substr(eq + 1);
        const int which = k == "blend" ? 0 : k == "blend_alpha" ? 1 : k == "op" ? 2 : k == "op_alpha" ? 3 : -1;
        if (which < 0 || eq == std::string::npos) {
            error = "bad blend item '" + item + "' (blend=, blend_alpha=, op= or op_alpha=)";
            return false;
        }
        if (seen[which]) {
            error = k + " given twice";
            return false;
        }
        seen[which] = true;
        bool ok = true;
        if (which == 0) ok = pair(v, b.src, b.dst);
        else if (which == 1) ok = pair(v, b.src_alpha, b.dst_alpha);
        else {
            const int o = index(ops, std::size(ops), v);
            ok = o >= 0;
            (which == 2 ? b.op : b.op_alpha) = uint8_t(o < 0 ? 0 : o);
        }
        if (!ok) {
            error = "bad " + k + " '" + v + "'";
            return false;
        }
    }
    if (!seen[0]) {
        error = "a blend field needs blend=<src>:<dst>";
        return false;
    }
    if (!seen[1]) {
        b.src_alpha = b.src;
        b.dst_alpha = b.dst;
    }
    if (!seen[3]) b.op_alpha = b.op;
    out.has_blend = true;
    out.blend = b;
    return true;
}

bool parse_cg_programs(const std::string& text_in, bool (*read)(void* ctx, const std::string& name, std::string& out),
                       void* ctx, std::vector<CgProgram>& result, std::string& error) {
    result.clear();
    std::vector<CgProgram> out;  // given to `result` only whole
    const std::string text = normalized(text_in);
    std::vector<std::string> lines = split(text, '\n');
    bool header = false;
    std::set<std::string> seen;
    struct CachedSource {
        size_t program_index = 0;
        int stage = 0;  // 0 = vertex, 1 = fragment
    };
    // Cache successful validated reads for this call only, referencing the first normalized string in `out`
    // (or `p.vertex` when the same file is used for both stages of the current row) to avoid duplicating every
    // unique source in memory while parsing.
    std::unordered_map<std::string, CachedSource> source_cache;
    for (size_t i = 0; i < lines.size(); i++) {
        const std::string& line = lines[i];
        const std::string at = "line " + std::to_string(i + 1) + ": ";
        if (line.empty() || line[0] == '#') continue;
        for (char c : line)
            if ((unsigned char)c < 0x20 && c != '\t') {
                error = at + "a control character";
                return false;
            }
        if (!header) {
            if (line != kManifestHeader) {
                error = at + "expected \"" + std::string(kManifestHeader) + "\"";
                return false;
            }
            header = true;
            continue;
        }
        std::vector<std::string> f = split(line, '\t');
        if ((f.size() != 6 && f.size() != 7) || f[0] != "program") {
            error = at + "expected program<TAB>shader<TAB>pass<TAB>keywords<TAB>vertex file<TAB>fragment file[<TAB>blend]";
            return false;
        }
        CgProgram p;
        p.game = true;
        p.shader = f[1];
        if (p.shader.empty() || p.shader.size() > 256 || p.shader.front() == ' ' || p.shader.back() == ' ') {
            error = at + "bad shader name '" + p.shader + "'";
            return false;
        }
        if (f[2].empty() || f[2].size() > 3 || !std::all_of(f[2].begin(), f[2].end(), [](char c) { return c >= '0' && c <= '9'; }) ||
            (f[2].size() > 1 && f[2][0] == '0') || std::stoi(f[2]) > 255) {
            error = at + "pass '" + f[2] + "' is not a number from 0 to 255";
            return false;
        }
        p.pass = std::stoi(f[2]);
        if (f[3] != "-") {
            for (const std::string& k : split(f[3], ' ')) {
                if (k.empty() || k.size() > 128 || !std::all_of(k.begin(), k.end(), word_char)) {
                    error = at + "bad keyword list '" + f[3] + "' (names separated by one space, or -)";
                    return false;
                }
                if (std::find(p.keywords.begin(), p.keywords.end(), k) != p.keywords.end()) {
                    error = at + "keyword " + k + " given twice";
                    return false;
                }
                p.keywords.push_back(k);
            }
        }
        std::vector<std::string> sorted = p.keywords;
        std::sort(sorted.begin(), sorted.end());
        std::string id = p.shader + '\t' + std::to_string(p.pass);
        for (const std::string& k : sorted) id += '\t' + k;
        if (!seen.insert(id).second) {
            error = at + "a second program for " + p.shader + " pass " + f[2] + " with the same keywords";
            return false;
        }
        for (int s = 0; s < 2; s++) {
            const std::string& name = f[4 + s];
            std::string& dst = s == 0 ? p.vertex : p.fragment;
            if (!plain_name(name)) {
                error = at + "'" + name + "' is not a plain relative file name";
                return false;
            }
            if (const auto it = source_cache.find(name); it != source_cache.end()) {
                const CachedSource& cached = it->second;
                if (cached.program_index == out.size()) {
                    dst = p.vertex;
                } else {
                    const CgProgram& src_prog = out[cached.program_index];
                    dst = cached.stage == 0 ? src_prog.vertex : src_prog.fragment;
                }
                continue;
            }
            std::string bytes;
            if (!read(ctx, name, bytes)) {
                error = at + name + " can't be read (or is over " + std::to_string(kMaxSource >> 10) + " KiB)";
                return false;
            }
            if (bytes.find('\0') != std::string::npos) {
                error = at + name + " holds a NUL byte";
                return false;
            }
            dst = normalized(bytes);
            if (dst.find_first_not_of(" \t\n") == std::string::npos) {
                error = at + name + " is empty";
                return false;
            }
            source_cache.emplace(name, CachedSource{out.size(), s});
        }
        if (f.size() == 7) {
            std::string why;
            if (!parse_cg_blend(f[6], p, why)) {
                error = at + why;
                return false;
            }
        }
        if (out.size() >= kMaxPrograms) {
            error = "more than " + std::to_string(kMaxPrograms) + " programs";
            return false;
        }
        out.push_back(std::move(p));
    }
    if (!header) {
        error = "no \"" + std::string(kManifestHeader) + "\" line";
        return false;
    }
    result = std::move(out);
    return true;
}

bool load_cg_programs(const std::string& manifest, std::string& error) {
    const auto t0 = std::chrono::steady_clock::now();
    std::string text;
    if (!read_file(manifest, kMaxManifest, text)) {
        error = manifest + " can't be read (or is over 1 MiB)";
        return false;
    }
    Folder folder;
    size_t slash = manifest.find_last_of("/\\");
    if (slash != std::string::npos) folder.dir = manifest.substr(0, slash + 1);
    else if (size_t colon = manifest.find(':'); colon != std::string::npos) folder.dir = manifest.substr(0, colon + 1);
    std::vector<CgProgram> programs;
    if (!parse_cg_programs(text, read_in_folder, &folder, programs, error)) {
        error = manifest + ": " + error;
        return false;
    }
    game_programs() = std::move(programs);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    RLOG("shader", "%zu Cg programs of the game from %s (%zu source files read, %zu bytes in %.1f ms)",
         game_programs().size(), manifest.c_str(), folder.files_read, folder.bytes_read, ms);
    return true;
}

std::vector<std::string> cg_defines(const ProgramKey& key, const gfx::ProgramLayout& layout,
                                    const std::vector<std::string>& extra) {
    std::vector<std::string> defines = key.keywords;
    std::set<std::string> seen(defines.begin(), defines.end());
    for (const auto& c : layout.constants) {
        std::string d = "HAS_" + c.name;
        for (char& ch : d)
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_')) ch = '_';
        if (seen.insert(d).second) defines.push_back(d);
    }
    for (const std::string& d : extra) {
        if (!d.empty() && seen.insert(d).second) defines.push_back(d);
    }
    return defines;
}

std::vector<std::string> cg_defines(const CgProgram& program, const ProgramKey& key, const gfx::ProgramLayout& layout,
                                    const std::vector<std::string>& extra) {
    if (program.match_pass_alpha_mode && key.stage == gfx::Stage::Fragment && key.pass_straight_alpha) {
        std::vector<std::string> merged = extra;
        merged.emplace_back("RADICAL_UI_STRAIGHT");
        return cg_defines(key, layout, merged);
    }
    return cg_defines(key, layout, extra);
}

std::vector<std::string> forward_add_vs_extra_defines(const ProgramKey& vs_key, const gfx::ProgramLayout& vs_layout,
                                                      const ProgramKey& ps_key, const gfx::ProgramLayout& ps_layout) {
    std::vector<std::string> extra;
    static const char* const kLightKeywords[] = {"DIRECTIONAL", "POINT", "SPOT", "POINT_COOKIE", "DIRECTIONAL_COOKIE"};
    auto has_kw = [](const std::vector<std::string>& kws, const char* name) {
        return std::find(kws.begin(), kws.end(), name) != kws.end();
    };
    for (const char* kw : kLightKeywords) {
        if (has_kw(ps_key.keywords, kw) && !has_kw(vs_key.keywords, kw)) extra.emplace_back(kw);
    }
    auto has_const = [](const gfx::ProgramLayout& l, const char* name) {
        for (const auto& c : l.constants)
            if (c.name == name) return true;
        return false;
    };
    if (has_const(ps_layout, "_LightMatrix0") && !has_const(vs_layout, "_LightMatrix0")) {
        extra.emplace_back("HAS__LightMatrix0");
    }
    return extra;
}

void cg_program_digest(const CgProgram& program, const ProgramKey& key, const gfx::ProgramLayout& layout, uint8_t out[32],
                       const std::vector<std::string>& extra) {
    const bool vertex = key.stage == gfx::Stage::Vertex;
    Sha256 h;
    // Each field ends with a NUL, and numbers are written as text, so no two inputs share bytes.
    auto field = [&](const std::string& v) { h.update(v.c_str(), v.size() + 1); };
    field("radical-cg-program-1");
    field(vertex ? "sce_vp_psp2" : "sce_fp_psp2");
    field(kCgCompileOptions);
    field(vertex ? program.vertex : program.fragment);
    const std::vector<std::string> defines = cg_defines(program, key, layout, extra);
    field(std::to_string(defines.size()));
    for (const std::string& d : defines) field(d);
    field(std::to_string(layout.constants.size()));
    for (const auto& c : layout.constants) {
        field(c.name);
        field(std::to_string(c.slot) + " " + std::to_string(c.offset) + " " + std::to_string(c.bytes));
    }
    field(std::to_string(layout.textures.size()));
    for (const auto& t : layout.textures) {
        field(t.name);
        field(std::to_string(t.slot) + " " + std::to_string(t.sampler_slot));
    }
    h.finish(out);
}

bool cg_program_digest(const ProgramKey& key, const gfx::ProgramLayout& layout, uint8_t out[32]) {
    const CgProgram* program = find_cg_program(key);
    if (!program) return false;
    cg_program_digest(*program, key, layout, out);
    return true;
}

bool try_attach_precompiled_rigid_vertex_program(gfx::Device* dev, gfx::Program* base_vs, const CgProgram& program,
                                                 const ProgramKey& key, const gfx::ProgramLayout& layout,
                                                 const std::vector<std::string>& extra, PrecompiledCgLoader loader,
                                                 void* loader_ctx) {
    if (!dev || !base_vs || !loader || key.stage != gfx::Stage::Vertex) return false;
    if (program.vertex.find("RADICAL_RIGID_VS") == std::string::npos) return false;
    if (std::find(extra.begin(), extra.end(), "RADICAL_RIGID_VS") != extra.end()) return false;
    const char* rigid_env = std::getenv("RADICAL_RIGID_VS");
    if (rigid_env && std::strcmp(rigid_env, "0") == 0) return false;

    std::vector<std::string> rextra = extra;
    rextra.emplace_back("RADICAL_RIGID_VS");
    const std::vector<std::string> rdefs = cg_defines(program, key, layout, rextra);
    const std::string label = key.shader + "#" + std::to_string(key.pass) + " rigid vertex";
    std::vector<uint8_t> gxp;
    if (!loader(loader_ctx, label, program.vertex, rdefs, gxp) || gxp.empty()) return false;
    auto rp = dev->create_program(gfx::Stage::Vertex, gxp.data(), gxp.size(), &layout);
    if (!rp) {
        RWARN("shader", "%s pass %d rigid vertex: device rejected optional precompiled program; skipping",
              key.shader.c_str(), key.pass);
        return false;
    }
    rp->debug_name = key.shader + "#" + std::to_string(key.pass) + ":rigid";
    dev->attach_rigid_vertex_program(base_vs, std::move(rp));
    return true;
}

#ifndef __vita__

std::unique_ptr<gfx::Program> make_program(gfx::Device* dev, const ProgramKey& key, const uint8_t* dxbc, size_t dxbc_size,
                                           const gfx::ProgramLayout& layout) {
    auto p = dev ? dev->create_program(key.stage, dxbc, dxbc_size, &layout) : nullptr;
    if (p) p->debug_name = key.shader + "#" + std::to_string(key.pass);
    return p;
}

std::unique_ptr<gfx::Program> make_cg_program(gfx::Device*, const CgProgram&, const ProgramKey&, const gfx::ProgramLayout&,
                                              const std::vector<std::string>&) {
    return nullptr;
}

#else

std::unique_ptr<gfx::Program> make_cg_program(gfx::Device* dev, const CgProgram& program, const ProgramKey& key,
                                              const gfx::ProgramLayout& layout, const std::vector<std::string>& extra) {
    if (!dev) return nullptr;
    const std::vector<std::string> defines = cg_defines(program, key, layout, extra);
    const bool vertex = key.stage == gfx::Stage::Vertex;
    std::string list;
    for (const std::string& d : defines) list += (list.empty() ? "" : " ") + d;
    std::string origin = program.game ? "the game's" : "built-in";
    if (!program.keywords.empty()) {
        origin += ", for";
        for (const std::string& k : program.keywords) origin += " " + k;
    }
    // A cached program the device rejects is compiled again, once.
    for (int attempt = 0; attempt < 2; attempt++) {
        gfx::gxm::CompileResult r;
        const std::string& src = vertex ? program.vertex : program.fragment;
        if (!gfx::gxm::compile(key.stage, src, defines, r, attempt > 0)) {
            RERROR("shader", "%s pass %d %s program (%s): Cg to GXP failed: %s", key.shader.c_str(), key.pass,
                   vertex ? "vertex" : "fragment", origin.c_str(), r.log.c_str());
            return nullptr;
        }
        if (!r.from_cache) {
            const uint64_t ckey = gfx::gxm::cache_key(key.stage, src, defines);
            RWARN("shader", "shader cache miss (%016llx): %s pass %d %s (%s) compiled at run time in %.1f ms (defines: %s)",
                  (unsigned long long)ckey, key.shader.c_str(), key.pass, vertex ? "vertex" : "fragment", origin.c_str(),
                  r.seconds * 1000, list.empty() ? "none" : list.c_str());
        } else {
            RLOG("shader", "%s pass %d %s program (%s): %zu bytes of GXP, %s in %.1f ms (defines: %s)", key.shader.c_str(),
                 key.pass, vertex ? "vertex" : "fragment", origin.c_str(), r.gxp.size(),
                 r.from_precompiled ? "from pre-compiled cache" : "from runtime cache", r.seconds * 1000,
                 list.empty() ? "none" : list.c_str());
        }
        if (!r.log.empty()) RLOG("shader", "compiler: %s", r.log.c_str());
        if (auto p = dev->create_program(key.stage, r.gxp.data(), r.gxp.size(), &layout)) {
            p->debug_name = key.shader + "#" + std::to_string(key.pass);
            if (!vertex && program.has_blend) {
                p->blend_override = true;
                p->blend = program.blend;
            }
            if (vertex) {
                try_attach_precompiled_rigid_vertex_program(
                    dev, p.get(), program, key, layout, extra,
                    [](void*, const std::string& label, const std::string& source,
                       const std::vector<std::string>& defines, std::vector<uint8_t>& out_gxp) -> bool {
                        if (!gfx::gxm::has_precompiled_entry(gfx::Stage::Vertex, source, defines)) return false;
                        gfx::gxm::CgCompileJob job;
                        job.stage = gfx::Stage::Vertex;
                        job.key = gfx::gxm::cache_key(gfx::Stage::Vertex, source, defines);
                        job.label = label;
                        job.source = source;
                        job.defines = defines;
                        return gfx::gxm::load_precompiled(job, out_gxp);
                    });
            }
            return p;
        }
        if (!r.from_cache) return nullptr;
        RWARN("shader", "%s pass %d: the device rejected the cached program; compiling it again", key.shader.c_str(), key.pass);
    }
    return nullptr;
}

std::unique_ptr<gfx::Program> make_program(gfx::Device* dev, const ProgramKey& key, const uint8_t*, size_t,
                                           const gfx::ProgramLayout& layout) {
    if (!dev) return nullptr;
    const CgProgram* program = find_cg_program(key);
    if (!program) {
        RWARN_ONCE_KEY("shader", key.shader.c_str(),
                       "%s: no Cg program of pass %d for the Vita (built-in or the game's): it draws nothing",
                       key.shader.c_str(), key.pass);
        return nullptr;
    }
    return make_cg_program(dev, *program, key, layout);
}

#endif

}  // namespace radical::render
