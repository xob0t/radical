// Unit tests of the Vita's Cg program registry (render/program_source.h, docs/vita-shaders.md): a port's manifest
// parsed and refused as documented, the choice of program for a variant (the game's over the built-ins, the most
// keywords), the built-ins' shape, and the sources whose digests ports have pinned.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/sha256.h"
#include "render/program_source.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::render;

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

std::map<std::string, std::string> g_files;

bool read_map(void*, const std::string& name, std::string& out) {
    auto it = g_files.find(name);
    if (it == g_files.end()) return false;
    out = it->second;
    return true;
}

bool parse(const std::string& text, std::vector<CgProgram>& out, std::string& error) {
    return parse_cg_programs(text, read_map, nullptr, out, error);
}

std::string hex_sha256(const std::string& s) {
    uint8_t d[32];
    sha256(s.data(), s.size(), d);
    static const char* digits = "0123456789abcdef";
    std::string h;
    for (uint8_t b : d) h += std::string(1, digits[b >> 4]) + digits[b & 15];
    return h;
}

const std::string kHeader = "radical-cg-programs 1\n";

}  // namespace

RADICAL_TEST_MAIN() {
    g_files = {{"a.vert.cg", "\nvoid main() {}\n"}, {"a.frag.cg", "float4 main() : COLOR { return 1; }\r\n"},
               {"sub/b.frag.cg", "float4 main() : COLOR { return 0; }\n"}, {"empty.cg", " \n\t\n"},
               {"nul.cg", std::string("x\0y", 3)}};

    // --- parsing ---
    std::vector<CgProgram> p;
    std::string why;
    expect(parse("# comment\n\n" + kHeader + "program\tGame/A\t0\t-\ta.vert.cg\ta.frag.cg\n"
                 "program\tGame/A\t1\tK1 K2\ta.vert.cg\tsub/b.frag.cg\n", p, why) && p.size() == 2,
           "a manifest with two programs parses: " + why);
    if (p.size() == 2) {
        expect(p[0].shader == "Game/A" && p[0].pass == 0 && p[0].keywords.empty() && p[0].game, "first program's fields");
        expect(p[0].vertex == "\nvoid main() {}\n", "a file's bytes are the source, leading newline kept");
        expect(p[0].fragment == "float4 main() : COLOR { return 1; }\n", "CRLF becomes LF");
        expect(p[1].pass == 1 && p[1].keywords == std::vector<std::string>({"K1", "K2"}), "keywords and pass");
    }
    expect(parse("radical-cg-programs 1\r\nprogram\tX\t0\t-\ta.vert.cg\ta.frag.cg\r\n", p, why) && p.size() == 1,
           "a CRLF manifest parses");
    expect(parse(kHeader, p, why) && p.empty(), "a manifest with no programs parses");

    // The optional blend field (docs/vita-shaders.md, "Blend modes without GrabPass").
    expect(parse(kHeader + "program\tX\t0\tBMOverlay\ta.vert.cg\ta.frag.cg\tblend=DstColor:SrcColor blend_alpha=Zero:One\n"
                           "program\tX\t0\tBMDarken\ta.vert.cg\ta.frag.cg\tblend=One:One op=Min op_alpha=Add\n"
                           "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\n", p, why) && p.size() == 3,
           "programs with blends parse: " + why);
    if (p.size() == 3) {
        const gfx::BlendState& o = p[0].blend;
        expect(p[0].has_blend && o.src == 2 && o.dst == 3 && o.src_alpha == 0 && o.dst_alpha == 1 && o.op == 0 &&
                   o.op_alpha == 0, "blend= and blend_alpha= give the factors");
        const gfx::BlendState& d = p[1].blend;
        expect(p[1].has_blend && d.src == 1 && d.dst == 1 && d.src_alpha == 1 && d.dst_alpha == 1 && d.op == 3 &&
                   d.op_alpha == 0, "without blend_alpha the alpha factors are the colour's; op and op_alpha");
        expect(!p[2].has_blend, "a six-field program keeps its pass's blend");
    }
    {
        CgProgram q;
        expect(parse_cg_blend("blend=OneMinusDstColor:One op=Max", q, why) && q.blend.src == 4 && q.blend.dst == 1 &&
                   q.blend.op == 4 && q.blend.op_alpha == 4,
               "without op_alpha the alpha op is op's");
        gfx::Program prog;
        prog.blend_override = true;
        prog.blend = q.blend;
        gfx::BlendState pass;
        pass.src = 5;
        pass.dst = 10;
        pass.write_mask = 7;
        const gfx::BlendState drawn = gfx::draw_blend(&prog, pass);
        expect(drawn.src == 4 && drawn.dst == 1 && drawn.op == 4 && drawn.write_mask == 7,
               "a program's blend replaces the pass's factors and ops, and keeps its write mask");
        expect(gfx::draw_blend(nullptr, pass).src == 5, "no program: the pass's blend");
    }

    struct Bad {
        std::string text, what;
    };
    const std::vector<Bad> bad = {
        {"", "no header"},
        {"radical-cg-programs 2\n", "another format"},
        {"program\tX\t0\t-\ta.vert.cg\ta.frag.cg\n", "a program before the header"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\n", "five fields"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\textra\n", "a seventh field that isn't a blend"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:One\tx\n", "eight fields"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\top=Min\n", "a blend without blend="},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One\n", "blend= with one factor"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:Two\n", "an unknown factor"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:One op=Mul\n", "an unknown op"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:One blend=Zero:One\n", "blend= twice"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:One  op=Min\n", "two spaces in a blend"},
        {kHeader + "programs\tX\t0\t-\ta.vert.cg\ta.frag.cg\n", "not 'program'"},
        {kHeader + "program\t\t0\t-\ta.vert.cg\ta.frag.cg\n", "an empty shader name"},
        {kHeader + "program\t X\t0\t-\ta.vert.cg\ta.frag.cg\n", "a shader name with a leading space"},
        {kHeader + "program\tX\t256\t-\ta.vert.cg\ta.frag.cg\n", "pass 256"},
        {kHeader + "program\tX\t01\t-\ta.vert.cg\ta.frag.cg\n", "pass with a leading zero"},
        {kHeader + "program\tX\t-1\t-\ta.vert.cg\ta.frag.cg\n", "a negative pass"},
        {kHeader + "program\tX\t0\t\ta.vert.cg\ta.frag.cg\n", "an empty keyword list"},
        {kHeader + "program\tX\t0\tA  B\ta.vert.cg\ta.frag.cg\n", "two spaces between keywords"},
        {kHeader + "program\tX\t0\tA-B\ta.vert.cg\ta.frag.cg\n", "a keyword with '-'"},
        {kHeader + "program\tX\t0\tA A\ta.vert.cg\ta.frag.cg\n", "a keyword twice"},
        {kHeader + "program\tX\t0\t-\t../a.vert.cg\ta.frag.cg\n", "a file outside the folder"},
        {kHeader + "program\tX\t0\t-\t/a.vert.cg\ta.frag.cg\n", "an absolute file"},
        {kHeader + "program\tX\t0\t-\tux0:a.vert.cg\ta.frag.cg\n", "a device path"},
        {kHeader + "program\tX\t0\t-\tsub\\b.frag.cg\ta.frag.cg\n", "a backslash"},
        {kHeader + "program\tX\t0\t-\tmissing.cg\ta.frag.cg\n", "a missing file"},
        {kHeader + "program\tX\t0\t-\tempty.cg\ta.frag.cg\n", "an empty file"},
        {kHeader + "program\tX\t0\t-\tnul.cg\ta.frag.cg\n", "a file with a NUL"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\nprogram\tX\t0\t-\ta.vert.cg\tsub/b.frag.cg\n",
         "two programs for one variant set"},
        {kHeader + "program\tX\t0\tB A\ta.vert.cg\ta.frag.cg\nprogram\tX\t0\tA B\ta.vert.cg\ta.frag.cg\n",
         "the same keywords in another order"},
        {kHeader + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\x01\n", "a control character"},
    };
    for (const Bad& b : bad) {
        why.clear();
        expect(!parse(b.text, p, why) && !why.empty() && p.empty(), "refused: " + b.what);
    }

    // --- choosing a program ---
    clear_game_cg_programs();
    const CgProgram* blit = find_cg_program("Hidden/BlitCopy", 0, {});
    expect(blit && !blit->game, "Hidden/BlitCopy is built in");
    expect(!find_cg_program("Hidden/BlitCopy", 1, {}), "no program for a pass that has none");
    expect(!find_cg_program("Unlit/NormalShader", 0, {}), "no game's program is built in (T2D's are its port's)");
    expect(find_cg_program("UI/Default", 0, {"UNITY_UI_CLIP_RECT", "UNITY_UI_ALPHACLIP"}) != nullptr,
           "a built-in program without keywords takes every variant");

    g_files["blit.frag.cg"] = "float4 main() : COLOR { return 0.5; }\n";
    std::vector<CgProgram> game;
    expect(parse(kHeader + "program\tHidden/BlitCopy\t0\t-\ta.vert.cg\tblit.frag.cg\n"
                 "program\tGame/S\t0\t-\ta.vert.cg\ta.frag.cg\n"
                 "program\tGame/S\t0\tFAST\ta.vert.cg\tsub/b.frag.cg\n"
                 "program\tGame/S\t0\tFAST HQ\ta.vert.cg\tblit.frag.cg\n", game, why),
           "the game's manifest parses: " + why);
    {
        // load_cg_programs: the manifest and its files written to a folder of the working directory.
        const std::string dir = "cg_programs_test";
        std::FILE* f;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::map<std::string, std::string> files = {
            {"cg-programs.txt", kHeader + "program\tHidden/BlitCopy\t0\t-\ta.vert.cg\tblit.frag.cg\n"
                                          "program\tGame/S\t0\t-\ta.vert.cg\ta.frag.cg\n"
                                          "program\tGame/S\t0\tFAST\ta.vert.cg\tb.frag.cg\n"
                                          "program\tGame/S\t0\tFAST HQ\ta.vert.cg\tblit.frag.cg\n"
                                          "program\tGame/S\t0\tHQ WAVE\ta.vert.cg\tb.frag.cg\n"},
            {"a.vert.cg", g_files["a.vert.cg"]},
            {"a.frag.cg", g_files["a.frag.cg"]},
            {"b.frag.cg", g_files["sub/b.frag.cg"]},
            {"blit.frag.cg", g_files["blit.frag.cg"]}};
        for (const auto& [name, bytes] : files) {
            f = std::fopen((dir + "/" + name).c_str(), "wb");
            if (f) {
                std::fwrite(bytes.data(), 1, bytes.size(), f);
                std::fclose(f);
            }
        }
        why.clear();
        expect(load_cg_programs(dir + "/cg-programs.txt", why) && game_cg_programs().size() == 5,
               "load_cg_programs reads the manifest and its folder's files: " + why);
        const CgProgram* g = find_cg_program("Hidden/BlitCopy", 0, {});
        expect(g && g->game && g->fragment == g_files["blit.frag.cg"], "the game's program wins over the built-in one");
        const CgProgram* s0 = find_cg_program("Game/S", 0, {});
        const CgProgram* s1 = find_cg_program("Game/S", 0, {"FAST"});
        const CgProgram* s2 = find_cg_program("Game/S", 0, {"OTHER", "HQ", "FAST"});
        const CgProgram* s3 = find_cg_program("Game/S", 0, {"HQ"});
        expect(s0 && s0->keywords.empty(), "no keywords: the program for any variant");
        expect(s1 && s1->keywords == std::vector<std::string>({"FAST"}), "FAST: the FAST program");
        expect(s2 && s2->keywords.size() == 2, "FAST HQ and another: the program with the most keywords it has");
        expect(s3 && s3->keywords.empty(), "HQ alone: no keyword program fits, the general one");

        // A pair whose fragment variant has a stage-specific keyword the vertex variant lacks: both stages run the
        // program for their keywords together, not each its own (the FAST fragment with the general vertex).
        const CgProgram* pair = find_cg_pair_program("Game/S", 0, {}, {"FAST"});
        expect(pair && pair == s1, "vertex {} + fragment {FAST}: both run the FAST program");
        expect(find_cg_pair_program("Game/S", 0, {"HQ"}, {"FAST"}) == s2, "vertex {HQ} + fragment {FAST}: FAST HQ");
        expect(find_cg_pair_program("Game/S", 0, {}, {}) == s0, "no keywords: the general program");
        // A vertex-only and a fragment-only keyword: each stage alone falls back to the general program, the two
        // together have their own.
        const CgProgram* hq_wave = find_cg_program("Game/S", 0, {"HQ", "WAVE"});
        const CgProgram* wave = find_cg_program("Game/S", 0, {"WAVE"});
        expect(hq_wave && hq_wave->keywords.size() == 2 && s3 == s0 && wave == s0, "HQ WAVE: only for both together");
        expect(pick_cg_pair_program(s3, wave, "Game/S", 0, {"HQ"}, {"WAVE"}) == hq_wave,
               "vertex {HQ} + fragment {WAVE}, both own the general program: both run HQ WAVE");
        expect(pick_cg_pair_program(s1, s1, "Game/S", 0, {"FAST"}, {"FAST"}) == s1, "same keywords: their own program");
        {
            gfx::ProgramLayout none;
            ProgramKey vkey{"Game/S", 0, gfx::Stage::Vertex, {}};
            uint8_t own[32], paired[32];
            cg_program_digest(vkey, none, own);
            cg_program_digest(*pair, vkey, none, paired);
            expect(std::memcmp(own, paired, 32) == 0, "same vertex source: the pair's vertex digest is the variant's");
            ProgramKey fkey{"Game/S", 0, gfx::Stage::Fragment, {}};
            cg_program_digest(fkey, none, own);
            cg_program_digest(*pair, fkey, none, paired);
            expect(std::memcmp(own, paired, 32) != 0, "another fragment source: another digest");
        }

        // A manifest that fails changes nothing.
        std::FILE* bad_manifest = std::fopen((dir + "/bad.txt").c_str(), "wb");
        if (bad_manifest) {
            const std::string text = kHeader + "program\tGame/T\t0\t-\ta.vert.cg\tmissing.cg\n";
            std::fwrite(text.data(), 1, text.size(), bad_manifest);
            std::fclose(bad_manifest);
        }
        why.clear();
        expect(!load_cg_programs(dir + "/bad.txt", why) && why.find("missing.cg") != std::string::npos &&
                   game_cg_programs().size() == 5,
               "a manifest that fails leaves the loaded programs: " + why);
        expect(!load_cg_programs(dir + "/none.txt", why), "a missing manifest fails");
        clear_game_cg_programs();
        expect(!find_cg_program("Game/S", 0, {}) && find_cg_program("Hidden/BlitCopy", 0, {}) &&
                   !find_cg_program("Hidden/BlitCopy", 0, {})->game,
               "cleared: the built-ins again");

        // --- per-load source read cache ---
        struct CountingReader {
            std::map<std::string, std::string> files;
            std::map<std::string, int> reads;
            int total_reads = 0;
            static bool read(void* ctx, const std::string& name, std::string& out) {
                auto* self = static_cast<CountingReader*>(ctx);
                self->total_reads++;
                self->reads[name]++;
                auto it = self->files.find(name);
                if (it == self->files.end()) return false;
                out = it->second;
                return true;
            }
        };

        // Shared filenames across multiple programs, different keywords, cross-stage (VS->FS and FS->VS),
        // and same-row VS+FS reuse: each distinct filename is read once per manifest load.
        {
            CountingReader reader;
            reader.files = {
                {"shared.vert.cg", "void main() { /* v */\r\n}\r\n"},
                {"shared.frag.cg", "float4 main() : COLOR { return 1; }\r\n"},
                {"dual.cg", "float4 main() : COLOR { return 0.25; }\r\n"},
                {"flip.cg", "void main() { /* flip */\r\n}\r\n"},
            };
            const std::string manifest =
                kHeader +
                "program\tGame/M\t0\t-\tshared.vert.cg\tshared.frag.cg\n"
                "program\tGame/M\t0\tKW_A\tshared.vert.cg\tshared.frag.cg\n"
                "program\tGame/M\t0\tKW_A KW_B\tshared.vert.cg\tflip.cg\n"
                // Cross-stage: flip.cg first read as fragment above, now reused as vertex;
                // shared.vert.cg first read as vertex above, now reused as fragment.
                "program\tGame/Cross\t0\t-\tflip.cg\tshared.vert.cg\n"
                // Same-row VS and FS using the exact same filename (not yet pushed to `out`).
                "program\tGame/SameRow\t0\t-\tdual.cg\tdual.cg\n"
                // Reuse of same-row entry on a subsequent row.
                "program\tGame/SameRow\t1\tKW_C\tdual.cg\tshared.frag.cg\n";
            std::vector<CgProgram> parsed;
            why.clear();
            expect(parse_cg_programs(manifest, CountingReader::read, &reader, parsed, why) && parsed.size() == 6,
                   "shared/cross-stage/same-row manifest parses: " + why);
            expect(reader.total_reads == 4 && reader.reads["shared.vert.cg"] == 1 &&
                       reader.reads["shared.frag.cg"] == 1 && reader.reads["dual.cg"] == 1 &&
                       reader.reads["flip.cg"] == 1,
                   "each distinct source filename is read exactly once per manifest load");
            if (parsed.size() == 6) {
                const std::string want_vert = "void main() { /* v */\n}\n";
                const std::string want_frag = "float4 main() : COLOR { return 1; }\n";
                const std::string want_dual = "float4 main() : COLOR { return 0.25; }\n";
                const std::string want_flip = "void main() { /* flip */\n}\n";
                expect(parsed[0].vertex == want_vert && parsed[0].fragment == want_frag, "row 0 normalized");
                expect(parsed[1].vertex == want_vert && parsed[1].fragment == want_frag, "row 1 reused normalized");
                expect(parsed[2].vertex == want_vert && parsed[2].fragment == want_flip, "row 2 reused vert + new frag");
                expect(parsed[3].vertex == want_flip && parsed[3].fragment == want_vert,
                       "row 3 cross-stage reuse (FS->VS and VS->FS)");
                expect(parsed[4].vertex == want_dual && parsed[4].fragment == want_dual,
                       "row 4 same-row VS+FS reuse");
                expect(parsed[5].vertex == want_dual && parsed[5].fragment == want_frag,
                       "row 5 reuses same-row entry after push");
            }
        }

        // Large synthetic manifest (366 programs sharing 10 files) exercises vector reallocation and verifies
        // normalized sources, program order, and digests match independent single-program parses.
        {
            CountingReader reader;
            for (int i = 0; i < 10; i++) {
                reader.files["s" + std::to_string(i) + ".cg"] =
                    "// shader " + std::to_string(i) + "\r\nvoid main() {}\r\n";
            }
            std::string manifest = kHeader;
            for (int i = 0; i < 366; i++) {
                const std::string vs = "s" + std::to_string(i % 5) + ".cg";
                const std::string fs = "s" + std::to_string(5 + (i % 5)) + ".cg";
                manifest += "program\tGame/Big" + std::to_string(i / 6) + "\t" + std::to_string(i % 3) + "\tKW_" +
                            std::to_string(i) + "\t" + vs + "\t" + fs + "\n";
            }
            std::vector<CgProgram> parsed;
            why.clear();
            expect(parse_cg_programs(manifest, CountingReader::read, &reader, parsed, why) && parsed.size() == 366,
                   "366-program manifest parses: " + why);
            expect(reader.total_reads == 10, "366-program manifest reads 10 unique source files once each");
            bool all_match = parsed.size() == 366;
            gfx::ProgramLayout layout;
            layout.constants.push_back({"_Color", 0, 0, 16});
            for (int i = 0; i < 366 && all_match; i++) {
                const std::string want_vs = "// shader " + std::to_string(i % 5) + "\nvoid main() {}\n";
                const std::string want_fs = "// shader " + std::to_string(5 + (i % 5)) + "\nvoid main() {}\n";
                if (parsed[size_t(i)].vertex != want_vs || parsed[size_t(i)].fragment != want_fs ||
                    parsed[size_t(i)].shader != "Game/Big" + std::to_string(i / 6) ||
                    parsed[size_t(i)].pass != (i % 3)) {
                    all_match = false;
                    break;
                }
                if (i == 0 || i == 180 || i == 365) {
                    // Compare digest against a fresh single-row parse.
                    CountingReader single;
                    single.files = reader.files;
                    std::vector<CgProgram> one;
                    const std::string one_manifest =
                        kHeader + "program\t" + parsed[size_t(i)].shader + "\t" + std::to_string(i % 3) + "\tKW_" +
                        std::to_string(i) + "\ts" + std::to_string(i % 5) + ".cg\ts" +
                        std::to_string(5 + (i % 5)) + ".cg\n";
                    if (!parse_cg_programs(one_manifest, CountingReader::read, &single, one, why) || one.size() != 1) {
                        all_match = false;
                        break;
                    }
                    ProgramKey vk{parsed[size_t(i)].shader, i % 3, gfx::Stage::Vertex, {"KW_" + std::to_string(i)}};
                    ProgramKey fk{parsed[size_t(i)].shader, i % 3, gfx::Stage::Fragment, {"KW_" + std::to_string(i)}};
                    uint8_t d0[32], d1[32];
                    cg_program_digest(parsed[size_t(i)], vk, layout, d0);
                    cg_program_digest(one[0], vk, layout, d1);
                    if (std::memcmp(d0, d1, 32) != 0) all_match = false;
                    cg_program_digest(parsed[size_t(i)], fk, layout, d0);
                    cg_program_digest(one[0], fk, layout, d1);
                    if (std::memcmp(d0, d1, 32) != 0) all_match = false;
                }
            }
            expect(all_match, "366-program manifest preserves sources, order, and digests across reallocations");
        }

        // Two manifests with the same filenames but different contents do not share cache across calls.
        {
            CountingReader r1, r2;
            r1.files = {{"same.vert.cg", "void main() { /* v1 */ }\n"},
                        {"same.frag.cg", "float4 main() : COLOR { return 1; }\n"}};
            r2.files = {{"same.vert.cg", "void main() { /* v2 */ }\n"},
                        {"same.frag.cg", "float4 main() : COLOR { return 2; }\n"}};
            const std::string manifest = kHeader + "program\tGame/Two\t0\t-\tsame.vert.cg\tsame.frag.cg\n"
                                                   "program\tGame/Two\t1\t-\tsame.vert.cg\tsame.frag.cg\n";
            std::vector<CgProgram> p1, p2;
            expect(parse_cg_programs(manifest, CountingReader::read, &r1, p1, why) &&
                       parse_cg_programs(manifest, CountingReader::read, &r2, p2, why),
                   "two manifests with identical filenames both parse");
            expect(r1.total_reads == 2 && r2.total_reads == 2, "each manifest reads its own files once");
            expect(p1.size() == 2 && p2.size() == 2 && p1[0].vertex != p2[0].vertex &&
                       p1[1].fragment != p2[1].fragment && p2[1].vertex == r2.files["same.vert.cg"],
                   "second manifest sees its own contents, not cached from the first");
        }

        // Failed reads are not cached, preserve exact line/filename error context, and a later load retries.
        {
            CountingReader reader;
            reader.files = {{"ok.vert.cg", "void main() {}\n"}};
            const std::string manifest = kHeader +
                                         "program\tGame/F\t0\t-\tok.vert.cg\tok.vert.cg\n"
                                         "program\tGame/F\t1\t-\tok.vert.cg\tflaky.frag.cg\n";
            std::vector<CgProgram> parsed;
            why.clear();
            expect(!parse_cg_programs(manifest, CountingReader::read, &reader, parsed, why) && parsed.empty(),
                   "manifest fails when later source cannot be read");
            expect(why.find("line 3:") != std::string::npos && why.find("flaky.frag.cg") != std::string::npos,
                   "failed read preserves exact line number and filename: " + why);
            expect(reader.reads["ok.vert.cg"] == 1 && reader.reads["flaky.frag.cg"] == 1,
                   "cached file read once before failure, missing file attempted once");

            // Make the missing file available and parse again: failed read was not cached, both files read fresh.
            reader.files["flaky.frag.cg"] = "float4 main() : COLOR { return 1; }\n";
            why.clear();
            expect(parse_cg_programs(manifest, CountingReader::read, &reader, parsed, why) && parsed.size() == 2,
                   "retry succeeds once failed file becomes readable: " + why);
            expect(reader.reads["ok.vert.cg"] == 2 && reader.reads["flaky.frag.cg"] == 2,
                   "second parse reads each file fresh (no cross-call cache of successes or failures)");
        }

        // Disk-backed load_cg_programs: two different manifest folders with the same filenames, plus a changed
        // file on reload (verifying new contents and digest are picked up).
        {
            auto write_text = [](const std::string& path, const std::string& bytes) {
                std::FILE* fp = std::fopen(path.c_str(), "wb");
                if (!fp) return false;
                const bool wrote = std::fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size();
                const bool closed = std::fclose(fp) == 0;
                return wrote && closed;
            };
            const std::string dir_a = dir + "/manifest_a";
            const std::string dir_b = dir + "/manifest_b";
            std::error_code ec_a, ec_b;
            std::filesystem::create_directories(dir_a, ec_a);
            std::filesystem::create_directories(dir_b, ec_b);
            expect(!ec_a && !ec_b, "create manifest_a and manifest_b fixture directories");
            const std::string mtext = kHeader + "program\tGame/Reload\t0\t-\tcommon.vert.cg\tcommon.frag.cg\n"
                                                "program\tGame/Reload\t0\tALT\tcommon.vert.cg\tcommon.frag.cg\n";
            expect(write_text(dir_a + "/cg-programs.txt", mtext) &&
                       write_text(dir_a + "/common.vert.cg", "void main() { /* A-v1 */ }\r\n") &&
                       write_text(dir_a + "/common.frag.cg", "float4 main() : COLOR { return 0.1; }\r\n") &&
                       write_text(dir_b + "/cg-programs.txt", mtext) &&
                       write_text(dir_b + "/common.vert.cg", "void main() { /* B */ }\n") &&
                       write_text(dir_b + "/common.frag.cg", "float4 main() : COLOR { return 0.9; }\n"),
                   "write manifest_a and manifest_b fixture files");

            why.clear();
            expect(load_cg_programs(dir_a + "/cg-programs.txt", why) && game_cg_programs().size() == 2,
                   "load_cg_programs loads manifest A: " + why);
            const CgProgram* pa0 = find_cg_program("Game/Reload", 0, {});
            const CgProgram* pa1 = find_cg_program("Game/Reload", 0, {"ALT"});
            expect(pa0 && pa1 && pa0->vertex == "void main() { /* A-v1 */ }\n" && pa1->vertex == pa0->vertex &&
                       pa0->fragment == "float4 main() : COLOR { return 0.1; }\n" && pa1->fragment == pa0->fragment,
                   "manifest A shares normalized sources across variants");
            gfx::ProgramLayout none;
            ProgramKey rkey{"Game/Reload", 0, gfx::Stage::Vertex, {"ALT"}};
            uint8_t dig_a1[32] = {}, dig_b[32] = {}, dig_a2[32] = {};
            const bool have_dig_a1 = cg_program_digest(rkey, none, dig_a1);
            expect(have_dig_a1, "digest for manifest A v1");

            // Load manifest B with the same relative filenames but different contents.
            why.clear();
            expect(load_cg_programs(dir_b + "/cg-programs.txt", why), "load_cg_programs loads manifest B: " + why);
            const CgProgram* pb = find_cg_program("Game/Reload", 0, {"ALT"});
            expect(pb && pb->vertex == "void main() { /* B */ }\n" &&
                       pb->fragment == "float4 main() : COLOR { return 0.9; }\n",
                   "manifest B gets its own contents despite identical filenames");
            const bool have_dig_b = cg_program_digest(rkey, none, dig_b);
            expect(have_dig_a1 && have_dig_b && std::memcmp(dig_a1, dig_b, 32) != 0,
                   "manifest B produces a distinct digest");

            // Modify manifest A's vertex file on disk and reload manifest A.
            expect(write_text(dir_a + "/common.vert.cg", "void main() { /* A-v2 */ }\n"),
                   "update manifest A vertex fixture for reload");
            why.clear();
            expect(load_cg_programs(dir_a + "/cg-programs.txt", why), "reload manifest A after edit: " + why);
            const CgProgram* pa2 = find_cg_program("Game/Reload", 0, {"ALT"});
            expect(pa2 && pa2->vertex == "void main() { /* A-v2 */ }\n", "reload picks up changed file contents");
            const bool have_dig_a2 = cg_program_digest(rkey, none, dig_a2);
            expect(have_dig_a1 && have_dig_a2 && std::memcmp(dig_a1, dig_a2, 32) != 0,
                   "reload updates program digest after file edit");

            clear_game_cg_programs();
        }
    }

    // --- the built-ins ---
    std::set<std::string> names;
    for (const CgProgram& b : builtin_cg_programs()) {
        expect(names.insert(b.shader + "\t" + std::to_string(b.pass)).second, "one built-in per pass: " + b.shader);
        expect(!b.game && b.keywords.empty(), b.shader + ": built in, for every variant");
        for (const std::string* src : {&b.vertex, &b.fragment}) {
            expect(src->find("main(") != std::string::npos, b.shader + ": a main()");
            int depth = 0;
            bool ok = true;
            size_t at = 0;
            while (at < src->size()) {
                size_t end = src->find('\n', at);
                std::string line = src->substr(at, end == std::string::npos ? std::string::npos : end - at);
                if (line.rfind("#if", 0) == 0) depth++;
                if (line.rfind("#endif", 0) == 0 && --depth < 0) ok = false;
                at = end == std::string::npos ? src->size() : end + 1;
            }
            expect(ok && depth == 0, b.shader + ": #if and #endif balance");
            expect(src->find('\r') == std::string::npos, b.shader + ": LF only");
        }
    }
    for (const char* want : {"Hidden/BlitCopy", "Hidden/Internal-Colored", "Hidden/PostProcessing/Uber",
                             "Sprites/Default", "Sprites/Diffuse", "Legacy Shaders/Diffuse", "UI/Default",
                             "TextMeshPro/Distance Field", "TextMeshPro/Mobile/Distance Field",
                             "TextMeshPro/Distance Field SSD", "TextMeshPro/Mobile/Distance Field SSD",
                             "Legacy Shaders/Particles/Alpha Blended", "Legacy Shaders/Particles/Additive",
                             "Legacy Shaders/Particles/Additive (Soft)",
                             "Particles/Alpha Blended", "Particles/Additive", "Particles/Additive (Soft)"})
        expect(names.count(std::string(want) + "\t0") == 1, std::string("built in: ") + want);
    for (const char* want_add : {"Sprites/Diffuse", "Legacy Shaders/Diffuse", "Legacy Shaders/Transparent/Cutout/Diffuse"})
        expect(names.count(std::string(want_add) + "\t1") == 1, std::string("built in pass 1: ") + want_add);
    for (const char* want_prepass : {"Legacy Shaders/Diffuse", "Legacy Shaders/Transparent/Cutout/Diffuse"}) {
        expect(names.count(std::string(want_prepass) + "\t2") == 1, std::string("built in pass 2: ") + want_prepass);
        expect(names.count(std::string(want_prepass) + "\t3") == 1, std::string("built in pass 3: ") + want_prepass);
    }
    expect(names.count("Unlit/Transparent ZWrite\t0") == 1, "built in: Unlit/Transparent ZWrite");

    // Legacy Deferred PrePassBase (pass 2), PrePassFinal (pass 3), and Cutout/Diffuse built-ins.
    {
        const CgProgram* ld2 = find_cg_program("Legacy Shaders/Diffuse", 2, {});
        const CgProgram* ld3 = find_cg_program("Legacy Shaders/Diffuse", 3, {"LIGHTMAP_ON", "UNITY_HDR_ON"});
        const CgProgram* cd0 = find_cg_program("Legacy Shaders/Transparent/Cutout/Diffuse", 0, {"DIRECTIONAL"});
        const CgProgram* cd1 = find_cg_program("Legacy Shaders/Transparent/Cutout/Diffuse", 1, {"SPOT"});
        const CgProgram* cd2 = find_cg_program("Legacy Shaders/Transparent/Cutout/Diffuse", 2, {});
        const CgProgram* cd3 = find_cg_program("Legacy Shaders/Transparent/Cutout/Diffuse", 3, {"LIGHTPROBE_SH"});
        expect(ld2 && ld2->fragment.find("normalize(") == std::string::npos &&
                   ld2->fragment.find("wn * half(0.5) + half(0.5)") != std::string::npos &&
                   ld2->fragment.find("half3 world_normal") != std::string::npos,
               "Legacy Shaders/Diffuse pass 2 encodes world normal safely in half3");
        expect(ld3 && ld3->vertex.find("out float3 o_screen : TEXCOORD1") != std::string::npos &&
                   ld3->fragment.find("_LightBuffer") != std::string::npos &&
                   ld3->fragment.find("tex2Dproj(_LightBuffer, screen)") != std::string::npos &&
                   ld3->fragment.find("UNITY_HDR_ON") != std::string::npos &&
                   ld3->fragment.find("unity_Lightmap") != std::string::npos &&
                   ld3->fragment.find("half3 ambient") != std::string::npos,
               "Legacy Shaders/Diffuse pass 3 decodes _LightBuffer via float3 tex2Dproj and half3 math");
        expect(cd0 && cd0->fragment.find("_Cutoff") != std::string::npos &&
                   cd0->fragment.find("normalize(") == std::string::npos,
               "Cutout/Diffuse pass 0 clips _Cutoff without bare normalize()");
        expect(cd1 && cd1->has_spot_cookie_variant && cd1->cross_stage_light_defines &&
                   cd1->fragment.find("_Cutoff") != std::string::npos,
               "Cutout/Diffuse pass 1 enables spot cookie, cross-stage defines, and _Cutoff clip");
        expect(cd2 && cd2->fragment.find("RADICAL_PREPASS_CUTOUT") != std::string::npos &&
                   cd3 && cd3->fragment.find("RADICAL_PREPASS_CUTOUT") != std::string::npos,
               "Cutout/Diffuse pass 2 and 3 enable RADICAL_PREPASS_CUTOUT");
    }

    // Diffuse built-ins clamp pow() base away from 0, guard normal/light normalize(), and gate SH bands separately.
    {
        const CgProgram* sd0 = find_cg_program("Sprites/Diffuse", 0, {});
        const CgProgram* sd1 = find_cg_program("Sprites/Diffuse", 1, {});
        expect(sd0 && sd0->vertex.find("HAS_unity_SHBr") != std::string::npos &&
                   sd0->vertex.find("HAS_unity_SHC") != std::string::npos &&
                   sd0->vertex.find("float3(1e-6, 1e-6, 1e-6)") != std::string::npos,
               "Sprites/Diffuse pass 0 guards L2 SH bands separately and clamps pow base");
        expect(sd1 && sd1->fragment.find("normalize(") == std::string::npos &&
                   sd1->fragment.find("rsqrt(max(dot(world_normal, world_normal), 1e-12))") != std::string::npos,
               "Sprites/Diffuse pass 1 guards normalize() against zero-length vectors");
        const CgProgram* tmp = find_cg_program("TextMeshPro/Distance Field", 0, {});
        expect(tmp && tmp->vertex.find("defined(HAS_glstate_matrix_mvp) && defined(HAS_unity_ObjectToWorld)") !=
                          std::string::npos &&
                   tmp->fragment.find("half4 main(half4 color : COLOR0") != std::string::npos &&
                   tmp->fragment.find("defined(HAS__FaceUVSpeedX) || defined(HAS__FaceUVSpeedY)") !=
                       std::string::npos &&
                   tmp->fragment.find("float ppu =") != std::string::npos,
               "TMP SDF keeps perspective slant softening, float SDF/ppu math, half4 color math, and guarded UV scroll");
        const CgProgram* unlit_tex = find_cg_program("Unlit/Texture", 0, {});
        const CgProgram* unlit_col = find_cg_program("Unlit/Color", 0, {});
        expect(unlit_tex && unlit_tex->fragment.find("half4 main(") != std::string::npos &&
                   unlit_tex->fragment.find("(half4)tex2D(") != std::string::npos &&
                   unlit_col && unlit_col->fragment.find("half4 main(") != std::string::npos,
               "Unlit/Texture and Unlit/Color fragments unpack/output half4");
    }

    // Hidden/PostProcessing/Uber restricts allowed_keywords to lightweight Vita variants (VIGNETTE, FINALPASS).
    {
        const CgProgram* u0 = find_cg_program("Hidden/PostProcessing/Uber", 0, {});
        const CgProgram* uv = find_cg_program("Hidden/PostProcessing/Uber", 0, {"VIGNETTE"});
        const CgProgram* uf = find_cg_program("Hidden/PostProcessing/Uber", 0, {"FINALPASS"});
        const CgProgram* uvf = find_cg_program("Hidden/PostProcessing/Uber", 0, {"VIGNETTE", "FINALPASS"});
        expect(u0 && uv == u0 && uf == u0 && uvf == u0,
               "Hidden/PostProcessing/Uber matches passthrough, VIGNETTE, and FINALPASS");
        expect(u0 && u0->fragment.find("half4 main(") != std::string::npos &&
                   u0->fragment.find("(half4)tex2D(_MainTex, uv_stereo)") != std::string::npos &&
                   u0->fragment.find("float aspectScale =") != std::string::npos &&
                   u0->fragment.find("min(m * half(152.0),") != std::string::npos,
               "Hidden/PostProcessing/Uber uses half4 color path, hoists aspectScale, and preserves exact black at m=0");
        expect(!find_cg_program("Hidden/PostProcessing/Uber", 0, {"BLOOM"}),
               "Hidden/PostProcessing/Uber rejects BLOOM");
        expect(!find_cg_program("Hidden/PostProcessing/Uber", 0, {"VIGNETTE", "BLOOM"}),
               "Hidden/PostProcessing/Uber rejects VIGNETTE + BLOOM");
        expect(!find_cg_program("Hidden/PostProcessing/Uber", 0, {"COLOR_GRADING_HDR_2D"}),
               "Hidden/PostProcessing/Uber rejects COLOR_GRADING_HDR_2D");
        expect(find_cg_pair_program("Hidden/PostProcessing/Uber", 0, {}, {"VIGNETTE"}) == u0,
               "Uber pair {} + {VIGNETTE} matches");
        expect(!find_cg_pair_program("Hidden/PostProcessing/Uber", 0, {}, {"VIGNETTE", "BLOOM"}),
               "Uber pair {} + {VIGNETTE, BLOOM} rejected");
    }

    // Sprites/Diffuse & Legacy Shaders/Diffuse pass 0 & 1: pass 0 marks lit sprite batching + range-faded
    // VERTEXLIGHT_ON; pass 1 computes light_coord in VS, analytic attenuation with FP32 d2/ndotl guards in FS,
    // RADICAL_SPOT_COOKIE custom-cookie opt-in, and cross-stage VS light defines for pre-5.4 shaders.
    {
        const CgProgram* d0 = find_cg_program("Sprites/Diffuse", 0, {"DIRECTIONAL"});
        const CgProgram* d1 = find_cg_program("Sprites/Diffuse", 1, {"SPOT"});
        const CgProgram* ld1 = find_cg_program("Legacy Shaders/Diffuse", 1, {"SPOT"});
        expect(d0 && d0->allows_lit_sprite_batch && d0->vertex.find("2.7777778") != std::string::npos,
               "Sprites/Diffuse pass 0 allows lit sprite batching and fades VERTEXLIGHT_ON at range");
        expect(d1 && d1->has_spot_cookie_variant && d1->cross_stage_light_defines &&
                   d1->vertex.find("o_light_coord") != std::string::npos &&
                   d1->fragment.find("analytic_atten((half)min(d2f, 1.0))") != std::string::npos &&
                   d1->fragment.find("RADICAL_SPOT_COOKIE") != std::string::npos &&
                   d1->fragment.find("defined(SPOT_COOKIE)") == std::string::npos &&
                   d1->fragment.find("rsqrt(max(d2f, 1e-12))") != std::string::npos,
               "Sprites/Diffuse pass 1 uses float d2/ndotl guards and RADICAL_SPOT_COOKIE");
        expect(ld1 && ld1->has_spot_cookie_variant && ld1->cross_stage_light_defines,
               "Legacy Shaders/Diffuse pass 1 enables spot cookie variant and cross-stage VS light defines");

        // cg_defines extra defines deduplicate and change cg_program_digest.
        gfx::ProgramLayout l0;
        ProgramKey skey{"Sprites/Diffuse", 1, gfx::Stage::Fragment, {"SPOT"}};
        const auto defs_base = cg_defines(skey, l0);
        const auto defs_cookie = cg_defines(skey, l0, {"RADICAL_SPOT_COOKIE", "SPOT"});
        expect(defs_cookie.size() == defs_base.size() + 1 && defs_cookie.back() == "RADICAL_SPOT_COOKIE",
               "cg_defines appends deduplicated extra defines");
        uint8_t dig_base[32], dig_cookie[32];
        cg_program_digest(*d1, skey, l0, dig_base);
        cg_program_digest(*d1, skey, l0, dig_cookie, {"RADICAL_SPOT_COOKIE"});
        expect(std::memcmp(dig_base, dig_cookie, 32) != 0,
               "cg_program_digest distinguishes RADICAL_SPOT_COOKIE from default SPOT");

        // forward_add_vs_extra_defines: empty for modern Unity 5.4+/6000.x; fills missing keyword + HAS__LightMatrix0
        // for pre-5.4 shaders where _LightMatrix0 or light keywords appear only in the fragment stage.
        gfx::ProgramLayout vs_modern, ps_modern;
        vs_modern.constants.push_back({"unity_WorldToLight", 0, 0, 64});
        ps_modern.constants.push_back({"unity_WorldToLight", 0, 0, 64});
        ProgramKey vs_mkey{"Sprites/Diffuse", 1, gfx::Stage::Vertex, {"SPOT"}};
        ProgramKey ps_mkey{"Sprites/Diffuse", 1, gfx::Stage::Fragment, {"SPOT"}};
        expect(forward_add_vs_extra_defines(vs_mkey, vs_modern, ps_mkey, ps_modern).empty(),
               "forward_add_vs_extra_defines: empty when VS and PS match");

        gfx::ProgramLayout vs_old, ps_old;
        ps_old.constants.push_back({"_LightMatrix0", 0, 0, 64});
        ProgramKey vs_okey{"Sprites/Diffuse", 1, gfx::Stage::Vertex, {}};
        ProgramKey ps_okey{"Sprites/Diffuse", 1, gfx::Stage::Fragment, {"SPOT"}};
        const auto extra_old = forward_add_vs_extra_defines(vs_okey, vs_old, ps_okey, ps_old);
        expect(extra_old == std::vector<std::string>({"SPOT", "HAS__LightMatrix0"}),
               "forward_add_vs_extra_defines: mirrors missing SPOT and HAS__LightMatrix0 from PS to VS");
    }
    for (const char* game_shader : {"Unlit/NormalShader", "Unlit/ColorTransformShader", "Unlit/CRTShader"})
        expect(names.count(std::string(game_shader) + "\t0") == 0, std::string("not built in: ") + game_shader);

    // Sources a port pinned digests of (t2d-radical tools/atlas-repack/programs.py: Hidden/BlitCopy), and
    // Internal-Colored, as they were before the registry: a change here changes every port's pinned digest.
    const CgProgram* bc = find_cg_program("Hidden/BlitCopy", 0, {});
    const CgProgram* ic = find_cg_program("Hidden/Internal-Colored", 0, {});
    expect(bc && hex_sha256(bc->vertex) == "309ce50a56ef4771512568c6f3cfdc2f1aa8da5a1b98ed919a4f08ebfe3c4451",
           "Hidden/BlitCopy's vertex source is unchanged");
    expect(bc && hex_sha256(bc->fragment) == "397e7b3aed391806a49369e55a88fccedb2f59a2f1ee4bb1993fc69162efdb3f",
           "Hidden/BlitCopy's fragment source is unchanged");
    expect(ic && hex_sha256(ic->vertex) == "a45574344f9c7aafe99815f18e343ad4357f4f636486176c95cad919511ff869",
           "Hidden/Internal-Colored's vertex source is unchanged");
    expect(ic && hex_sha256(ic->fragment) == "8e3bcbe1c64273643a70af7baa2e9f69ebd3679f75ad70629c295c9d532ad274",
           "Hidden/Internal-Colored's fragment source is unchanged");

    // The digest: the program's source, not where it came from.
    gfx::ProgramLayout layout;
    ProgramKey key{"Hidden/BlitCopy", 0, gfx::Stage::Fragment, {}};
    uint8_t a[32], b2[32];
    expect(cg_program_digest(key, layout, a), "a digest for a built-in");
    key.shader = "Unlit/Transparent";  // its fragment program is another
    expect(cg_program_digest(key, layout, b2) && std::memcmp(a, b2, 32) != 0, "another source, another digest");
    key.shader = "Nothing/Here";
    expect(!cg_program_digest(key, layout, a), "no digest without a program");

    // Built-in UI/Default and UI/DefaultETC1 match pass alpha mode: Unity 2020+ (Blend One OneMinusSrcAlpha) keeps
    // premultiplied output, while Unity 5.x-2019.x (Blend SrcAlpha OneMinusSrcAlpha) adds RADICAL_UI_STRAIGHT on FS.
    {
        const CgProgram* ui_def = find_cg_program("UI/Default", 0, {});
        const CgProgram* ui_etc1 = find_cg_program("UI/DefaultETC1", 0, {});
        const CgProgram* sp_def = find_cg_program("Sprites/Default", 0, {});
        expect(ui_def && ui_def->match_pass_alpha_mode, "UI/Default enables match_pass_alpha_mode");
        expect(ui_etc1 && ui_etc1->match_pass_alpha_mode, "UI/DefaultETC1 enables match_pass_alpha_mode");
        expect(sp_def && !sp_def->match_pass_alpha_mode, "Sprites/Default does not enable match_pass_alpha_mode");

        gfx::ProgramLayout ul;
        ProgramKey u6_fs{"UI/Default", 0, gfx::Stage::Fragment, {}, false};
        ProgramKey u5_fs{"UI/Default", 0, gfx::Stage::Fragment, {}, true};
        ProgramKey u5_vs{"UI/Default", 0, gfx::Stage::Vertex, {}, true};
        const auto d_u6 = cg_defines(*ui_def, u6_fs, ul);
        const auto d_u5 = cg_defines(*ui_def, u5_fs, ul);
        const auto d_vs = cg_defines(*ui_def, u5_vs, ul);
        expect(std::find(d_u6.begin(), d_u6.end(), "RADICAL_UI_STRAIGHT") == d_u6.end(),
               "UI/Default premultiplied pass omits RADICAL_UI_STRAIGHT");
        expect(std::find(d_u5.begin(), d_u5.end(), "RADICAL_UI_STRAIGHT") != d_u5.end(),
               "UI/Default straight-alpha pass defines RADICAL_UI_STRAIGHT on fragment stage");
        expect(std::find(d_vs.begin(), d_vs.end(), "RADICAL_UI_STRAIGHT") == d_vs.end(),
               "UI/Default straight-alpha pass omits RADICAL_UI_STRAIGHT on vertex stage");

        uint8_t dig_u6[32], dig_u5[32];
        cg_program_digest(*ui_def, u6_fs, ul, dig_u6);
        cg_program_digest(*ui_def, u5_fs, ul, dig_u5);
        expect(std::memcmp(dig_u6, dig_u5, 32) != 0,
               "UI/Default cg_program_digest distinguishes straight-alpha vs premultiplied pass");

        ProgramKey etc_u5{"UI/DefaultETC1", 0, gfx::Stage::Fragment, {}, true};
        const auto d_etc = cg_defines(*ui_etc1, etc_u5, ul);
        expect(std::find(d_etc.begin(), d_etc.end(), "RADICAL_UI_STRAIGHT") != d_etc.end(),
               "UI/DefaultETC1 straight-alpha pass defines RADICAL_UI_STRAIGHT");

        ProgramKey sp_u5{"Sprites/Default", 0, gfx::Stage::Fragment, {}, true};
        const auto d_sp = cg_defines(*sp_def, sp_u5, ul);
        expect(std::find(d_sp.begin(), d_sp.end(), "RADICAL_UI_STRAIGHT") == d_sp.end(),
               "Non-UI built-ins ignore pass_straight_alpha");
    }

    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
