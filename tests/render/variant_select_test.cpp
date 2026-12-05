// Shader variant selection (render::select_variant): exact matches as before, and variants that carry a keyword no
// material enables, the first of a multi_compile set ("multi_compile DUMMY PIXELSNAP_ON"), which must not make every
// variant miss and the selection fall back to the first one (BlendModes' Overlay drew as Darken).
#include <cstdio>
#include <string>
#include <vector>

#include "render/shader.h"

namespace {

using namespace radical::render;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

std::string names(const ShaderData& sd, const ProgramVariant* v) {
    std::string out;
    if (!v) return "(none)";
    for (uint16_t k : v->keywords) out += (out.empty() ? "" : " ") + sd.keyword_names[k];
    return out.empty() ? "(no keywords)" : out;
}

const ProgramVariant* pick(const ShaderData& sd, const StageProgram& p, std::vector<std::string> kw) {
    return select_variant(sd, p, kw);
}

}  // namespace

int main() {
    // BlendModes' sprite grab shader: a blend mode keyword times "multi_compile DUMMY PIXELSNAP_ON".
    ShaderData bm;
    bm.keyword_names = {"BMDarken", "BMMultiply", "BMOverlay", "BMSoftLight", "DUMMY", "PIXELSNAP_ON"};
    StageProgram ps;
    for (uint16_t mode : {0, 1, 2, 3})
        for (uint16_t snap : {4, 5}) {
            ProgramVariant v;
            v.keywords = {mode, snap};
            ps.variants.push_back(v);
        }
    expect(names(bm, pick(bm, ps, {"BMOverlay"})) == "BMOverlay DUMMY", "Overlay picks Overlay, the set's default (DUMMY)");
    expect(names(bm, pick(bm, ps, {"BMSoftLight"})) == "BMSoftLight DUMMY", "SoftLight picks SoftLight");
    expect(names(bm, pick(bm, ps, {"BMOverlay", "PIXELSNAP_ON"})) == "BMOverlay PIXELSNAP_ON", "with PIXELSNAP_ON, that one");
    expect(names(bm, pick(bm, ps, {})) == "BMDarken DUMMY", "no keywords: the defaults (the first of each set)");

    // A shader with a no-keyword variant ("multi_compile _ FOO", "multi_compile _ BAR"): exact matches, as before.
    ShaderData plain;
    plain.keyword_names = {"FOO", "BAR"};
    StageProgram p2;
    for (std::vector<uint16_t> k : {std::vector<uint16_t>{}, {0}, {1}, {0, 1}}) {
        ProgramVariant v;
        v.keywords = k;
        p2.variants.push_back(v);
    }
    expect(names(plain, pick(plain, p2, {})) == "(no keywords)", "nothing enabled: the variant without keywords");
    expect(names(plain, pick(plain, p2, {"FOO"})) == "FOO", "FOO: exactly FOO");
    expect(names(plain, pick(plain, p2, {"BAR", "FOO"})) == "FOO BAR", "both: both");
    expect(names(plain, pick(plain, p2, {"OTHER"})) == "(no keywords)", "a keyword the shader doesn't have changes nothing");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
