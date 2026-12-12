// The Vita GPU time of each frame, estimated from a PC run; see gpu_cost.h and docs/gpu-cost.md.
#include "gfx/gpu_cost.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>
#include <utility>

#include "core/log.h"
#include "gfx/device.h"
#include "gfx/gxm/shader_cache.h"

namespace radical::gfx::gpu_cost {

namespace {

constexpr double kVitaScreenPixels = 960.0 * 544.0;
// A fragment program whose GXP isn't known weighs as a plain textured sprite's does (Sprites/Default: 4 instructions
// of its primary program, one sampler).
constexpr double kDefaultInstructions = 4;
constexpr double kDefaultSamplers = 1;
constexpr double kDefaultDependent = 0;
constexpr int kTopGroups = 3;

// The model's coefficients (docs/gpu-cost.md, "The model"): ms of Vita GPU time per unit of each feature. Fitted with
// tools/gpu_cost_fit.py on four Rubinite routes profiled on a console (2026-12-12): of every feature tried, only pixels
// times instructions carried weight; the others stay in gpu-cost.tsv, at 0 here, for later fits.
constexpr double kMsPerMpx = 0.0;          // a million pixels shaded, whatever the program
constexpr double kMsPerMpxBlend = 0.0;     // ... that blend (the patched fragment program reads the target)
constexpr double kMsPerMpxInstr = 0.28;    // a million pixels times the program's primary instructions
constexpr double kMsPerMpxTex = 0.0;       // a million pixels times the program's samplers
constexpr double kMsPerMpxDep = 0.0;       // a million pixels times the program's dependent texture reads
constexpr double kMsPerDraw = 0.0;
constexpr double kMsPerKvert = 0.0;        // a thousand vertices (the vertex program, and tiling the triangles)
constexpr double kMsPerPass = 0.0;         // a scene: its begin, end and tile stores
constexpr double kMsPerMpass = 0.0;        // a million pixels of a scene's target
constexpr double kMsPerMpxClear = 0.0;
constexpr double kMsPerMpxCopy = 0.0;

bool g_read = false;
bool g_enabled = false;
int g_frame = -1;
uint16_t g_label = 0;
std::vector<std::string> g_labels{"(none)"};
std::unordered_map<std::string, uint16_t> g_label_ids;
// RADICAL_GPU_COST_TARGET_SCALE, by label: the Vita's size of the pass's target (w, h), or with h 0 a linear factor.
struct TargetScale {
    std::string label;
    double w = 0, h = 0;
};
std::vector<TargetScale> g_target_scale;
int g_dump_lo = 1, g_dump_hi = 0;

// Every pixel shader seen, by index (program_index): it outlives the Program, whose frames are estimated later.
struct ProgramInfo {
    std::string name;
    bool known = false;  // set_fragment_key or set_fragment_none was called
    bool none = false;   // no Cg program: the Vita draws nothing
    uint64_t key = 0;
};
std::vector<ProgramInfo> g_program_info;
std::unordered_map<const Program*, int> g_programs;

int index_of(const Program* ps) {
    auto it = g_programs.find(ps);
    if (it != g_programs.end()) return it->second;
    const int i = int(g_program_info.size());
    g_program_info.push_back({ps->debug_name, false, false, 0});
    g_programs.emplace(ps, i);
    return i;
}

bool g_shaders_tried = false;
std::unordered_map<uint64_t, GxpCost> g_gxp;  // by GXP cache key

std::string g_folder;
std::FILE* g_file = nullptr;
std::FILE* g_dump = nullptr;
bool g_file_tried = false;

// The run's summary.
std::vector<float> g_est;
int g_worst_frame = -1;
float g_worst_ms = -1;
uint64_t g_px_known = 0, g_px_default = 0, g_px_none = 0;

void read_env() {
    if (g_read) return;
    g_read = true;
    const char* e = std::getenv("RADICAL_GPU_COST");
    g_enabled = e && std::strcmp(e, "1") == 0;
    if (!g_enabled) return;
    if (const char* s = std::getenv("RADICAL_GPU_COST_TARGET_SCALE"); s && *s) {
        std::string all(s);
        size_t at = 0;
        while (at <= all.size()) {
            size_t comma = all.find(',', at);
            if (comma == std::string::npos) comma = all.size();
            const std::string item = all.substr(at, comma - at);
            const size_t eq = item.rfind('=');
            int w = 0, h = 0;
            double f = 0;
            const bool named = eq != std::string::npos && eq > 0;
            if (named && std::sscanf(item.c_str() + eq + 1, "%dx%d", &w, &h) == 2 && w > 0 && h > 0 && w <= 4096 &&
                h <= 4096) {
                g_target_scale.push_back({item.substr(0, eq), double(w), double(h)});
            } else if (named && (f = std::atof(item.c_str() + eq + 1)) > 0 && f <= 16) {
                g_target_scale.push_back({item.substr(0, eq), f, 0});
            } else if (!item.empty()) {
                RWARN("gpu-cost", "RADICAL_GPU_COST_TARGET_SCALE: %s is not <label>=<w>x<h> or <label>=<factor>",
                      item.c_str());
            }
            at = comma + 1;
        }
    }
    if (const char* d = std::getenv("RADICAL_GPU_COST_DUMP"); d && *d) {
        int lo = 0, hi = 0;
        if (std::sscanf(d, "%d-%d", &lo, &hi) == 2 && hi >= lo) {
            g_dump_lo = lo;
            g_dump_hi = hi;
        } else if (std::sscanf(d, "%d", &lo) == 1) {
            g_dump_lo = g_dump_hi = lo;
        }
    }
    RLOG("gpu-cost", "estimating the Vita GPU time of each frame (RADICAL_GPU_COST=1)%s",
         g_target_scale.empty() ? "" : ", with per-pass target scales");
}

void load_shaders() {
    if (g_shaders_tried) return;
    g_shaders_tried = true;
    const char* path = std::getenv("RADICAL_GPU_COST_SHADERS");
    if (!path || !*path) {
        RLOG("gpu-cost", "no RADICAL_GPU_COST_SHADERS: every fragment program weighs as a plain sprite's");
        return;
    }
    std::FILE* f = std::fopen(path, "rb");
    if (!f) {
        RWARN("gpu-cost", "RADICAL_GPU_COST_SHADERS: can't open %s", path);
        return;
    }
    std::vector<uint8_t> data;
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
    std::fclose(f);
    std::vector<gxm::CachePackEntry> index;
    std::string why;
    if (!gxm::parse_cache_pack_index(data.data(), data.size(), data.size(), index, why)) {
        RWARN("gpu-cost", "RADICAL_GPU_COST_SHADERS: %s: %s", path, why.c_str());
        return;
    }
    size_t bad = 0;
    for (const gxm::CachePackEntry& e : index) {
        std::vector<uint8_t> entry(data.begin() + ptrdiff_t(e.offset), data.begin() + ptrdiff_t(e.offset + e.size));
        std::vector<uint8_t> gxp;
        GxpCost c;
        if (!gxm::unwrap_entry(entry, e.key, std::string(), false, gxp, why) || !gxp_cost(gxp.data(), gxp.size(), c)) {
            bad++;
            continue;
        }
        g_gxp[e.key] = c;
    }
    RLOG("gpu-cost", "%u GXP programs from %s%s", unsigned(g_gxp.size()), path, bad ? " (some entries unreadable)" : "");
}

// How many Vita pixels one PC pixel of a pass's target (target_w x target_h) stands for: the Vita's screen over the
// PC's, or for a labelled pass the Vita's size of its target over the PC's (or the factor's square).
double vita_scale(uint16_t label, int target_w, int target_h, int screen_w, int screen_h) {
    double s = (screen_w > 0 && screen_h > 0) ? kVitaScreenPixels / (double(screen_w) * double(screen_h)) : 1.0;
    if (!g_target_scale.empty() && label < g_labels.size()) {
        const std::string& name = g_labels[label];
        for (const TargetScale& t : g_target_scale) {
            if (t.label != name) continue;
            if (t.h == 0) return s * t.w * t.w;
            if (target_w > 0 && target_h > 0) return t.w * t.h / (double(target_w) * double(target_h));
        }
    }
    return s;
}

struct Weight {
    double instr = kDefaultInstructions, tex = kDefaultSamplers, dep = kDefaultDependent;
    bool none = false, known = false;
    uint64_t key = 0;
};

Weight weight_of(int program) {
    Weight w;
    if (program < 0 || program >= int(g_program_info.size()) || !g_program_info[size_t(program)].known) return w;
    const ProgramInfo& p = g_program_info[size_t(program)];
    if (p.none) {
        w.none = true;
        return w;
    }
    w.key = p.key;
    load_shaders();
    auto g = g_gxp.find(p.key);
    if (g == g_gxp.end()) return w;
    w.known = true;
    w.instr = g->second.instructions;
    w.tex = g->second.samplers;
    w.dep = g->second.dependent_reads;
    return w;
}

void open_files() {
    if (g_file_tried) return;
    g_file_tried = true;
    std::string folder = g_folder;
    if (!folder.empty() && folder.back() != '/' && folder.back() != '\\') folder += '/';
    const std::string path = folder + "gpu-cost.tsv";
    g_file = std::fopen(path.c_str(), "wb");
    if (!g_file) {
        RWARN("gpu-cost", "couldn't open %s", path.c_str());
    } else {
        std::fputs("frame\test_ms\tdraws\tpasses\tkvert\tmpx\tmpx_blend\tmpx_instr\tmpx_tex\tmpx_dep\tmpass\tmpx_clear\t"
                   "mpx_copy\t"
                   "mpx_default\tmpx_skipped\ttop\n",
                   g_file);
    }
    if (g_dump_hi >= g_dump_lo) {
        const std::string dpath = folder + "gpu-cost-draws.tsv";
        g_dump = std::fopen(dpath.c_str(), "wb");
        if (g_dump)
            std::fputs("frame\tindex\tkind\tlabel\ttarget\tprogram\tgxp_key\tinstructions\tsamplers\tblend\tcolor\t"
                       "vertices\tpc_pixels\tvita_pixels\test_ms\n",
                       g_dump);
    }
}

const char* program_name(int program) {
    return program >= 0 && program < int(g_program_info.size()) ? g_program_info[size_t(program)].name.c_str() : "-";
}

const char* op_kind(OpKind k) { return k == OpKind::Draw ? "draw" : k == OpKind::Clear ? "clear" : "copy"; }

}  // namespace

bool enabled() {
    read_env();
    return g_enabled;
}

void begin_frame(int frame) { g_frame = frame; }

void set_label(const char* label) {
    if (!label || !*label) {
        g_label = 0;
        return;
    }
    auto it = g_label_ids.find(label);
    if (it != g_label_ids.end()) {
        g_label = it->second;
        return;
    }
    if (g_labels.size() >= 65535) {
        g_label = 0;
        return;
    }
    const uint16_t id = uint16_t(g_labels.size());
    g_labels.emplace_back(label);
    g_label_ids.emplace(label, id);
    g_label = id;
}

int current_frame() { return g_frame; }
uint16_t current_label() { return g_label; }

const std::string& label_name(uint16_t id) { return id < g_labels.size() ? g_labels[id] : g_labels[0]; }

void set_fragment_key(const Program* ps, uint64_t gxp_key) {
    if (!ps) return;
    ProgramInfo& p = g_program_info[size_t(index_of(ps))];
    if (p.known) return;
    p.known = true;
    p.key = gxp_key;
}
void set_fragment_none(const Program* ps) {
    if (!ps) return;
    ProgramInfo& p = g_program_info[size_t(index_of(ps))];
    if (p.known) return;
    p.known = true;
    p.none = true;
}
bool fragment_known(const Program* ps) {
    auto it = g_programs.find(ps);
    return it != g_programs.end() && g_program_info[size_t(it->second)].known;
}
void forget(const Program* ps) { g_programs.erase(ps); }
int program_index(const Program* ps) { return ps ? index_of(ps) : -1; }

double estimate_ms(const Features& f) {
    return kMsPerMpx * f.mpx + kMsPerMpxBlend * f.mpx_blend + kMsPerMpxInstr * f.mpx_instr + kMsPerMpxTex * f.mpx_tex +
           kMsPerMpxDep * f.mpx_dep + kMsPerDraw * f.draws + kMsPerKvert * f.kvert + kMsPerPass * f.passes +
           kMsPerMpass * f.mpass + kMsPerMpxClear * f.mpx_clear + kMsPerMpxCopy * f.mpx_copy;
}

bool gxp_cost(const uint8_t* d, size_t n, GxpCost& out) {
    if (!gxm::validate_gxp(d, n)) return false;
    auto at = [&](size_t off) {
        return uint32_t(d[off]) | uint32_t(d[off + 1]) << 8 | uint32_t(d[off + 2]) << 16 | uint32_t(d[off + 3]) << 24;
    };
    out = GxpCost{};
    out.instructions = at(60);  // the primary program's instructions, run for every pixel (vertex)
    out.dependent_reads = at(128);
    const uint32_t params = at(36);
    const size_t table = 40 + size_t(at(40));
    for (uint32_t i = 0; i < params; i++) {
        const size_t p = table + size_t(i) * 16;
        const uint32_t category = (uint32_t(d[p + 4]) | uint32_t(d[p + 5]) << 8) & 15;
        if (category == 2) out.samplers++;  // SCE_GXM_PARAMETER_CATEGORY_SAMPLER
    }
    return true;
}

void set_output_folder(const std::string& folder) { g_folder = folder; }

void frame_done(int frame, const std::vector<Op>& ops, int screen_w, int screen_h) {
    if (!enabled()) return;
    open_files();
    Features f;
    double mpx_default = 0, mpx_skipped = 0;
    uint64_t last_target = UINT64_MAX;
    struct Group {
        double mpx = 0, mpx_blend = 0, mpx_instr = 0, mpx_tex = 0, mpx_dep = 0, draws = 0, kvert = 0;
    };
    std::map<std::pair<int, uint16_t>, Group> groups;
    for (size_t i = 0; i < ops.size(); i++) {
        const Op& op = ops[i];
        const double scale = vita_scale(op.label, op.target_w, op.target_h, screen_w, screen_h);
        const double mpx = double(op.pixels) * scale * 1e-6;
        if (op.kind != OpKind::Copy && op.target != last_target) {
            last_target = op.target;
            f.passes++;
            f.mpass += double(op.target_w) * double(op.target_h) * scale * 1e-6;
        }
        double est = 0;
        Weight w;
        if (op.kind == OpKind::Clear) {
            f.mpx_clear += mpx;
            est = kMsPerMpxClear * mpx;
        } else if (op.kind == OpKind::Copy) {
            f.mpx_copy += mpx;
            est = kMsPerMpxCopy * mpx;
        } else {
            f.draws++;
            w = weight_of(op.program);
            if (w.none) {
                mpx_skipped += mpx;
                g_px_none += op.pixels;
            } else {
                if (w.known) g_px_known += op.pixels;
                else {
                    mpx_default += mpx;
                    g_px_default += op.pixels;
                }
                Features d;
                d.draws = 1;
                d.kvert = op.vertices * 1e-3;
                d.mpx = mpx;
                d.mpx_blend = op.blend ? mpx : 0;
                d.mpx_instr = mpx * w.instr;
                d.mpx_tex = mpx * w.tex;
                d.mpx_dep = mpx * w.dep;
                f.mpx += d.mpx;
                f.kvert += d.kvert;
                f.mpx_dep += d.mpx_dep;
                f.mpx_blend += d.mpx_blend;
                f.mpx_instr += d.mpx_instr;
                f.mpx_tex += d.mpx_tex;
                est = estimate_ms(d);
                Group& g = groups[{op.program, op.label}];
                g.mpx += d.mpx;
                g.mpx_blend += d.mpx_blend;
                g.mpx_instr += d.mpx_instr;
                g.mpx_tex += d.mpx_tex;
                g.mpx_dep += d.mpx_dep;
                g.draws += 1;
                g.kvert += d.kvert;
            }
        }
        if (g_dump && frame >= g_dump_lo && frame <= g_dump_hi) {
            std::fprintf(g_dump, "%d\t%u\t%s\t%s\t%dx%d\t%s\t%016llx\t%.0f\t%.0f\t%d\t%d\t%u\t%llu\t%.0f\t%.4f\n",
                         frame, unsigned(i),
                         op_kind(op.kind), label_name(op.label).c_str(), op.target_w, op.target_h,
                         program_name(op.program), (unsigned long long)w.key,
                         op.kind == OpKind::Draw ? w.instr : 0.0, op.kind == OpKind::Draw ? w.tex : 0.0,
                         op.blend ? 1 : 0, op.color ? 1 : 0, op.vertices, (unsigned long long)op.pixels, mpx * 1e6,
                         est);
        }
    }
    const double est = estimate_ms(f);
    // The frame's largest contributors: (program, pass) groups by their estimated time.
    std::vector<std::pair<double, std::string>> top;
    for (const auto& [k, g] : groups) {
        Features d;
        d.draws = g.draws;
        d.kvert = g.kvert;
        d.mpx = g.mpx;
        d.mpx_blend = g.mpx_blend;
        d.mpx_instr = g.mpx_instr;
        d.mpx_tex = g.mpx_tex;
        d.mpx_dep = g.mpx_dep;
        const double ms = estimate_ms(d);
        char buf[320];
        std::snprintf(buf, sizeof buf, "%s @%s %.0fkpx %.2fms", program_name(k.first),
                      label_name(k.second).c_str(), g.mpx * 1e3, ms);
        top.emplace_back(ms, buf);
    }
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string tops;
    for (size_t i = 0; i < top.size() && int(i) < kTopGroups; i++) {
        if (i) tops += "; ";
        tops += top[i].second;
    }
    for (char& c : tops)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    if (g_file)
        std::fprintf(g_file,
                     "%d\t%.3f\t%.0f\t%.0f\t%.3f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%s\n", frame,
                     est, f.draws, f.passes, f.kvert, f.mpx, f.mpx_blend, f.mpx_instr, f.mpx_tex, f.mpx_dep, f.mpass,
                     f.mpx_clear, f.mpx_copy,
                     mpx_default, mpx_skipped, tops.c_str());
    g_est.push_back(float(est));
    if (est > g_worst_ms) {
        g_worst_ms = float(est);
        g_worst_frame = frame;
    }
}

void finish() {
    if (!g_enabled) return;
    if (g_file) {
        std::fclose(g_file);
        g_file = nullptr;
    }
    if (g_dump) {
        std::fclose(g_dump);
        g_dump = nullptr;
    }
    if (g_est.empty()) return;
    std::vector<float> v = g_est;
    auto q = [&](double p) {
        const size_t k = size_t(p * double(v.size() - 1) + 0.5);
        std::nth_element(v.begin(), v.begin() + ptrdiff_t(k), v.end());
        return v[k];
    };
    const uint64_t px = g_px_known + g_px_default + g_px_none;
    const double share = px ? 100.0 * double(g_px_known) / double(px) : 0.0;
    RLOG("gpu-cost",
         "%u frames: estimated Vita GPU ms p50 %.2f, p99 %.2f, max %.2f (frame %d); %.1f%% of PC pixels weighed by "
         "their GXP, %.1f%% by the default, %.1f%% not drawn on the Vita (no Cg program)",
         unsigned(v.size()), q(0.5), q(0.99), g_worst_ms, g_worst_frame, share,
         px ? 100.0 * double(g_px_default) / double(px) : 0.0, px ? 100.0 * double(g_px_none) / double(px) : 0.0);
}

}  // namespace radical::gfx::gpu_cost
