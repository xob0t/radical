// Unit tests for the Vita GPU time estimate (gfx/gpu_cost.h, docs/gpu-cost.md): reading a GXP's cost, scaling a PC
// frame's pixels to the Vita's screen and its smaller targets, weighing them by program, and the per-frame record.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "gfx/device.h"
#include "gfx/gpu_cost.h"
#include "test_runner.h"

namespace {

using namespace radical::gfx;

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void put32(std::vector<uint8_t>& b, size_t at, uint32_t v) { std::memcpy(b.data() + at, &v, 4); }

// A GXP with `instr` primary instructions and the given parameters (category 2: a sampler), laid out as
// gxm::validate_gxp checks it: every offset is from its own field.
std::vector<uint8_t> gxp(uint32_t instr, const std::vector<std::pair<const char*, int>>& params, uint32_t dependent) {
    const size_t header = 156, table = 160;
    const size_t names = table + params.size() * 16;
    size_t name_bytes = 0;
    for (const auto& p : params) name_bytes += std::strlen(p.first) + 1;
    const size_t code = (names + name_bytes + 7) & ~size_t(7);
    const size_t dep = code + instr * 8;
    const size_t size = dep + dependent * 4;
    std::vector<uint8_t> b(size, 0);
    std::memcpy(b.data(), "GXP\0", 4);
    put32(b, 8, uint32_t(size));
    put32(b, 36, uint32_t(params.size()));
    put32(b, 40, uint32_t(table - 40));
    size_t at = names;
    for (size_t i = 0; i < params.size(); i++) {
        const size_t p = table + i * 16;
        put32(b, p, uint32_t(at - p));
        b[p + 4] = uint8_t(params[i].second);
        std::memcpy(b.data() + at, params[i].first, std::strlen(params[i].first) + 1);
        at += std::strlen(params[i].first) + 1;
    }
    put32(b, 60, instr);
    put32(b, 64, uint32_t(code - 64));
    put32(b, 128, dependent);
    put32(b, 132, uint32_t(dep - 132));
    (void)header;
    return b;
}

void test_gxp_cost() {
    gpu_cost::GxpCost c;
    const auto two = gxp(12, {{"_MainTex", 2}, {"_Color", 0}, {"_NoiseTex", 2}}, 1);
    expect(gpu_cost::gxp_cost(two.data(), two.size(), c), "a well-formed GXP is read");
    expect(c.instructions == 12, "instructions: the primary program's count");
    expect(c.samplers == 2, "samplers: the sampler parameters only");
    expect(c.dependent_reads == 1, "dependent reads: the dependent sampler table's count");
    std::vector<uint8_t> bad = two;
    bad[0] = 'X';
    expect(!gpu_cost::gxp_cost(bad.data(), bad.size(), c), "a blob without the GXP magic is refused");
    expect(!gpu_cost::gxp_cost(two.data(), 100, c), "a truncated GXP is refused");
}

void test_estimate_is_linear() {
    gpu_cost::Features a, b, ab;
    a.mpx = 1;
    a.mpx_blend = 0.5;
    a.draws = 10;
    b.mpx_instr = 4;
    b.passes = 2;
    b.mpass = 1;
    ab.mpx = 1;
    ab.mpx_blend = 0.5;
    ab.draws = 10;
    ab.mpx_instr = 4;
    ab.passes = 2;
    ab.mpass = 1;
    expect(std::fabs(gpu_cost::estimate_ms(a) + gpu_cost::estimate_ms(b) - gpu_cost::estimate_ms(ab)) < 1e-9,
           "the estimate is a sum over the features (so a frame's is the sum of its draws')");
    expect(gpu_cost::estimate_ms(gpu_cost::Features{}) == 0, "nothing drawn costs nothing");
}

std::vector<std::vector<std::string>> read_rows(const std::string& path) {
    std::ifstream in(path);
    std::vector<std::vector<std::string>> rows;
    std::string line;
    while (std::getline(in, line)) {
        std::vector<std::string> cols;
        std::stringstream ss(line);
        std::string c;
        while (std::getline(ss, c, '\t')) cols.push_back(c);
        rows.push_back(cols);
    }
    return rows;
}

int col(const std::vector<std::string>& header, const char* name) {
    for (size_t i = 0; i < header.size(); i++)
        if (header[i] == name) return int(i);
    return -1;
}

void test_frame_record(const std::string& dir) {
    expect(gpu_cost::enabled(), "RADICAL_GPU_COST=1 turns it on");
    gpu_cost::set_output_folder(dir);
    Program sprite, unported, mask;
    sprite.debug_name = "Sprites/Default#0";
    unported.debug_name = "Hidden/Unported#0";
    mask.debug_name = "Sprites/Mask#0";
    gpu_cost::set_fragment_key(&sprite, 0x1234);  // not in any shader cache: the default weight
    gpu_cost::set_fragment_none(&unported);       // the Vita draws nothing
    gpu_cost::set_fragment_key(&mask, 0x5678);
    expect(gpu_cost::fragment_known(&sprite) && gpu_cost::fragment_known(&unported), "programs are remembered");

    gpu_cost::set_label("Main Camera");
    const uint16_t main_cam = gpu_cost::current_label();
    gpu_cost::set_label("MaskCamera");
    const uint16_t mask_cam = gpu_cost::current_label();
    expect(gpu_cost::label_name(main_cam) == "Main Camera" && gpu_cost::label_name(mask_cam) == "MaskCamera",
           "labels keep their names");

    std::vector<gpu_cost::Op> ops;
    gpu_cost::Op clear;
    clear.kind = gpu_cost::OpKind::Clear;
    clear.label = main_cam;
    clear.target = 7;
    clear.target_w = 1920;
    clear.target_h = 1080;
    clear.pixels = 1920 * 1080;
    ops.push_back(clear);
    gpu_cost::Op d = clear;
    d.kind = gpu_cost::OpKind::Draw;
    d.program = gpu_cost::program_index(&sprite);
    d.blend = true;
    d.pixels = 1920 * 1080;  // the whole PC screen: the whole Vita screen
    ops.push_back(d);
    d.program = gpu_cost::program_index(&unported);  // left out
    ops.push_back(d);
    gpu_cost::Op m = d;
    m.label = mask_cam;
    m.target = 8;
    m.program = gpu_cost::program_index(&mask);
    m.blend = false;
    ops.push_back(m);  // the whole PC screen into the mask target, 240x136 on the Vita (TARGET_SCALE)
    gpu_cost::forget(&sprite);  // destroyed before its frame is estimated: the frame still knows it
    gpu_cost::frame_done(42, ops, 1920, 1080);
    gpu_cost::finish();

    const auto rows = read_rows(dir + "/gpu-cost.tsv");
    expect(rows.size() == 2, "a header and one row");
    if (rows.size() != 2) return;
    const auto& h = rows[0];
    const auto& r = rows[1];
    auto num = [&](const char* name) {
        const int c = col(h, name);
        return c >= 0 && c < int(r.size()) ? std::atof(r[size_t(c)].c_str()) : -1.0;
    };
    const double vita = 960.0 * 544.0 / 1e6;
    expect(num("frame") == 42, "the frame number");
    expect(num("draws") == 3, "every draw counts, the unported one too");
    expect(num("passes") == 2, "two targets: two passes");
    expect(std::fabs(num("mpx") - vita * (1 + 1.0 / 16)) < 1e-3,
           "the PC screen is the Vita's; the mask target is a quarter a side");
    expect(std::fabs(num("mpx_blend") - vita) < 1e-3, "only the blending draw's pixels are blended pixels");
    expect(std::fabs(num("mpx_skipped") - vita) < 1e-3, "the unported program's pixels are skipped");
    expect(std::fabs(num("mpx_default") - vita * (1 + 1.0 / 16)) < 1e-3,
           "programs without a GXP get the default weight");
    expect(std::fabs(num("mpx_clear") - vita) < 1e-3, "clears count by their area");
    expect(std::fabs(num("mpx_instr") - vita * (1 + 1.0 / 16) * 4) < 1e-3, "the default weight is 4 instructions");
    const int top = col(h, "top");
    const std::string tops = top >= 0 && r.size() > size_t(top) ? r[size_t(top)] : std::string();
    expect(tops.find("Sprites/Default#0 @Main Camera") != std::string::npos,
           "the top contributors name the program and the pass");
    expect(!tops.empty() && tops.find("Unported") == std::string::npos,
           "what the Vita doesn't draw isn't a contributor");
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    // Its own folder in the working directory (ctest: the build folder).
    const std::string dir = argc > 1 ? argv[1] : "gpu_cost_test_out";
    std::filesystem::create_directories(dir);
#ifdef _WIN32
    _putenv("RADICAL_GPU_COST=1");
    _putenv("RADICAL_GPU_COST_TARGET_SCALE=MaskCamera=240x136,Other=0.5");
#else
    setenv("RADICAL_GPU_COST", "1", 1);
    setenv("RADICAL_GPU_COST_TARGET_SCALE", "MaskCamera=240x136,Other=0.5", 1);
#endif
    test_gxp_cost();
    test_estimate_is_linear();
    test_frame_record(dir);
    std::printf("gpu_cost: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
